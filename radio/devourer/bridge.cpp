// SPDX-License-Identifier: GPL-2.0-only
// Standalone radio service. Never link this executable to OWL.
#include <windows.h>
#include <libusb.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include "../pipe_protocol.h"
#include "../frame_filter.h"
#include <stdexcept>
#include "DeviceSession.h"
#include "RxPacket.h"
#include "WiFiDriver.h"
#include "IRtlRadio.h"
#include "SignalStop.h"

// Realtek RX descriptor rate code (hal_com.h DESC_RATE*) to a short name.
static const char *rate_name(unsigned code, char *buf, size_t len) {
    static const char *legacy[] = {"CCK1", "CCK2", "CCK5.5", "CCK11", "OFDM6", "OFDM9", "OFDM12", "OFDM18", "OFDM24", "OFDM36", "OFDM48", "OFDM54"};
    if (code < 12) return legacy[code];
    if (code < 0x2c) snprintf(buf, len, "MCS%u", code - 0x0c);
    else snprintf(buf, len, "VHT%uSS-MCS%u", (code - 0x2c) / 10 + 1, (code - 0x2c) % 10);
    return buf;
}

// Realtek vendor register access on the default control pipe (no interface claim needed).
static bool reg_read(libusb_device_handle *h, uint16_t addr, void *out, uint16_t len) {
    return libusb_control_transfer(h, 0xc0, 5, addr, 0, (unsigned char *)out, len, 500) == len;
}
static bool reg_write(libusb_device_handle *h, uint16_t addr, uint32_t value, uint16_t len) {
    return libusb_control_transfer(h, 0x40, 5, addr, 0, (unsigned char *)&value, len, 500) == len;
}

// The 8822BU powers up as a USB 2.0 device even in a USB 3 port; the vendor driver and
// Linux rtw88 (rtw_usb_switch_mode_new) switch it with this REG_PAD_CTRL2 sequence, after
// which it drops off the bus and comes back at SuperSpeed. At 480 Mbit/s the chip's 24 KB
// receive FIFO cannot be drained as fast as an 80 MHz VHT burst (390 Mbit/s) fills it.
// Returns true when the switch was started and the device is about to re-enumerate. The
// mode field stays at U3 afterwards, so a USB 2 port is tried once per power-up only.
// Opt-in (--usb3), measured 2026-12-11 on a T3U: the SuperSpeed link raised the receiver's
// false-alarm count 4-5x on channel 149 (about 130 vs 30 per 100 ms on the same port), it
// dropped off the bus every few seconds until Windows "USB 3 Link Power Management" was
// turned off, and Windows re-selects the vendor Wi-Fi driver on re-enumeration unless the
// WinUSB package outranks it (FeatureScore, tools/build-usb-helper.ps1).
static bool start_usb3_switch(libusb_device_handle *h) {
    uint8_t cfg = 0; uint32_t pad = 0; uint8_t mdio = 0; uint16_t pw = 0;
    if (!reg_read(h, 0x00ff, &cfg, 1) || cfg == 0x20) return false;          // REG_SYS_CFG2+3: already USB 3
    if (!reg_read(h, 0x00c4, &pad, 4)) return false;                         // REG_PAD_CTRL2
    if (!(pad & (0x000c0000u | 0x00100000u))) return false;                  // no USB 2/3 switch on this chip
    if ((pad & 0x000c0000u) == 0x00080000u) return false;                    // already tried: this is a USB 2 port
    if (!reg_read(h, 0x10c3, &mdio, 1) || !reg_write(h, 0x10c3, mdio & ~1u, 1)) return false; // IO wrapper timeout on
    pad = (pad & ~0x000c0000u) | 0x00080000u | 0x00010000u;                  // mode U3, BIT_RSM_EN_V1
    if (!reg_write(h, 0x00c4, pad, 4) || !reg_write(h, 0x00c5, 4, 1)) return false;
    if (!reg_read(h, 0x0004, &pw, 2) || !reg_write(h, 0x0004, pw | 0x0200u, 2)) return false; // BIT_APFM_OFFMAC
    Sleep(1);
    if (reg_read(h, 0x00c4, &pad, 4)) reg_write(h, 0x00c4, pad | 0x00020000u, 4); // BIT_NO_PDN_CHIPOFF_V1; may already be gone
    return true;
}

// Experiment knob shared with the link: edcca_off=1 in %LOCALAPPDATA%\PulseIt\tune.txt.
// Returns -1 when the file or key is absent.
static int tune_value(const char *key) {
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", path, sizeof path);
    if (!n || n > sizeof path - 24) return -1;
    strcat(path, "\\PulseIt\\tune.txt");
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char k[32]; unsigned v; int found = -1;
    while (fscanf(f, " %31[a-z_]=%u", k, &v) == 2) if (!strcmp(k, key)) found = (int)v;
    fclose(f);
    return found;
}

static const char *usb_speed_name(int speed) {
    return speed >= LIBUSB_SPEED_SUPER ? "USB 3 (5 Gbit/s or faster)" : speed == LIBUSB_SPEED_HIGH ? "USB 2.0 (480 Mbit/s)" : "USB 1.x or unknown";
}

int main(int argc, char **argv) {
    bool trace = false, no_ack = false, width20 = false, usb3 = false;
    if (argc < 2 || argc > 6) { fprintf(stderr, "usage: devourer-bridge <local-pipe-name> [--no-ack] [--trace] [--width20] [--usb3]\n"); return 2; }
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--trace")) trace = true;
        else if (!strcmp(argv[i], "--no-ack")) no_ack = true;
        else if (!strcmp(argv[i], "--width20")) width20 = true;
        else if (!strcmp(argv[i], "--usb3")) usb3 = true;
        else return 2;
    }
    if (strncmp(argv[1], "\\\\.\\pipe\\", 9)) return 2;
    // The radio path is timing-critical and uses little CPU. At normal priority a busy PC
    // (measured 2026-12-11: a video render holding all 12 cores at 93-100%) stretched each
    // USB send and register read from under 1 ms to 50-120 ms and a 107.5 MB receive from
    // ~6.5 s to 13-16 s; these were the long-unexplained "USB send stall" episodes.
    if (!SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS))
        fprintf(stderr, "could not raise process priority (error %lu)\n", GetLastError());
    HANDLE pipe = CreateNamedPipeA(argv[1], PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, RADIO_PIPE_MAX + 16, RADIO_PIPE_MAX + 16, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 1;
    fprintf(stderr, "radio bridge waiting on %s\n", argv[1]);
    if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(pipe); return 1; }
    auto logger = std::make_shared<Logger>();
    // Per-frame logging blocks the bridge: devourer writes a "bulk_send ... OK" info line and a
    // tx.report JSON event for every frame sent (~245k lines / 26 MB per transfer session),
    // and the desktop reads this pipe line by line, so the bridge stalled on writes and the
    // phone's TCP ACKs queued for 25-80 ms. Quiet by default; --trace keeps everything.
    // Events go to NUL rather than events().disable(): the earlier quieting that disabled
    // them coincided with the radio receiving nothing (2026-10-19, not isolated).
    if (!trace) {
        logger->set_level(Logger::Level::Warn);
        if (FILE *nul = fopen("NUL", "w"))
            logger->events().configure(nul, devourer::EventSink::FlushPolicy::Never);
    }
    devourer::DeviceSession session{logger};
    std::thread rx;
    std::atomic<bool> rx_failed{false};
    std::mutex mu;
    std::deque<std::vector<uint8_t>> queue;
    unsigned long received = 0, dropped = 0, tx_ok = 0, tx_failed = 0;
    unsigned char self[6]{};
    std::atomic<unsigned> normal_received{0};
    std::atomic<unsigned> reports{0}, unicast_ok{0}, unicast_drop{0};
    std::atomic<unsigned long long> unicast_retries{0};
    unsigned unicast_submitted = 0;
    // Per-interval RX link stats for frames addressed to us: what rate the
    // peer actually chooses toward this adapter, whether it aggregates, and
    // how strong it is. Rate codes are Realtek DESC_RATE values (see rate_name).
    struct RxLink { unsigned frames = 0, ampdu = 0, sgi = 0, bw40 = 0, action_ba = 0, action_other = 0;
                    unsigned bar = 0, retry = 0, amsdu = 0, seq_jumps = 0, last_seq = 0; bool have_seq = false;
                    unsigned long long rssi = 0; unsigned rates[0x54]{}; unsigned never_arrived = 0; } rx_link;
    // Sequence numbers of QoS data to us that never reached this process within 512
    // later ones: lost between the air and the host, whatever the reorder buffer does.
    static bool seq_seen[4096];
    unsigned seq_hi = 0, seq_span = 0; bool seq_started = false;
    auto metrics_at = GetTickCount64() + 5000;
    // Channel activity per 100 ms DIG window (CCA = channel-busy detections), from the
    // DIG thread's cached snapshot; a new window is counted when the snapshot changes.
    unsigned env_windows = 0, env_cca_max = 0, env_fa_max = 0;
    unsigned long long env_cca_sum = 0, env_fa_sum = 0;
    RxEnergy env_last{};
    unsigned long long tx_us = 0, max_tx_us = 0;
    bool ready = false;
    libusb_device_handle *usb_handle = nullptr;
    uint32_t rx_full_last = 0;
    int exit_code = 0;
    std::vector<uint8_t> buffer(RADIO_PIPE_MAX + sizeof(radio_message));
    try {
        for (;;) {
            DWORD n;
            if (!ReadFile(pipe, buffer.data(), buffer.size(), &n, nullptr)) break;
            if (n < sizeof(radio_message)) break;
            radio_message h;
            memcpy(&h, buffer.data(), sizeof h);
            if (h.version != RADIO_PIPE_VERSION || h.length > RADIO_PIPE_MAX || n != sizeof h + h.length) break;
            if (ready && rx_failed) throw std::runtime_error("USB receive loop ended; reconnect the adapter and start a new session");
            const uint8_t *data = buffer.data() + sizeof h;
            radio_message reply{RADIO_PIPE_VERSION, h.command, 0, UINT32_MAX};
            std::vector<uint8_t> frame;
            if (h.command == RADIO_HELLO && !ready && h.length == 6 && !(data[0] & 1) && radio_channel_valid(h.argument)) {
                fprintf(stderr, "startup step=usb-open tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                libusb_context *ctx = nullptr;
                if (libusb_init(&ctx) < 0) throw std::runtime_error("libusb init failed");
                session.adopt_context(ctx);
                auto handle = libusb_open_device_with_vid_pid(ctx, 0x2357, 0x012d);
                if (!handle) throw std::runtime_error("no T3U 2357:012d on WinUSB");
                int speed = libusb_get_device_speed(libusb_get_device(handle));
                // USB 3 PHY parameter for the D-cut 8822B (rtw88 usb3_param_8822b: PHY register
                // 0x01 = 0xA841), written on every start as rtw88's probe does. Without it the
                // SuperSpeed link dropped off the bus seconds after reception began (2026-12-11).
                uint32_t sys_cfg1 = 0;
                if (usb3 && reg_read(handle, 0x00f0, &sys_cfg1, 4) && ((sys_cfg1 >> 12) & 0xf) == 3) {
                    reg_write(handle, 0xff0d, 0x41, 1);
                    reg_write(handle, 0xff0e, 0xa8, 1);
                    reg_write(handle, 0xff0c, 0x81, 1);
                }
                if (speed == LIBUSB_SPEED_HIGH && usb3 && start_usb3_switch(handle)) {
                    fprintf(stderr, "startup step=usb3-switch tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                    libusb_close(handle);
                    handle = nullptr;
                    // The chip leaves the bus after its 4 x 64 ms countdown and re-enumerates;
                    // on a USB 2 port it simply comes back at 480 Mbit/s.
                    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                    for (int i = 0; i < 40 && !handle; i++) {
                        handle = libusb_open_device_with_vid_pid(ctx, 0x2357, 0x012d);
                        if (!handle) std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    }
                    if (!handle) throw std::runtime_error("T3U did not return after the USB 3 switch; replug the adapter");
                    speed = libusb_get_device_speed(libusb_get_device(handle));
                }
                fprintf(stderr, "usb link: %s\n", usb_speed_name(speed));
                std::shared_ptr<devourer::UsbDeviceLock> lock;
                fprintf(stderr, "startup step=usb-claim tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                int result = devourer::claim_interface_reset_reopen(ctx, handle, logger, true, lock);
                session.adopt_handle(handle);
                usb_handle = handle; // the claim may have reopened it
                if (result) throw std::runtime_error("USB claim failed");
                session.adopt_lock(lock);
                WiFiDriver driver(logger);
                devourer::DeviceConfig cfg;
                cfg.tx.report = 1;
                // Hardware retries per unacknowledged unicast (8812BU honours this per frame).
                // 2026-10-19: raising this to 10 tripled retries, left the ~9% drop rate
                // unchanged and slowed a 53 MB receive from 81 s to 111 s; the drops are
                // the phone being off-channel, not transient loss.
                cfg.tx.retry_limit = 3;
                fprintf(stderr, "startup step=driver-init tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                auto device = driver.CreateRadio(handle, ctx, lock, cfg);
                if (!device) throw std::runtime_error("unsupported radio");
                session.adopt_device(std::move(device));
                session.device()->SetTxReportSink([&](const devourer::TxReport &r) {
                    if (!r.valid) return;
                    reports++;
                    if (!r.bmc) {
                        if (r.state == 0) unicast_ok++; else unicast_drop++;
                        unicast_retries += r.data_retries;
                        unsigned count = unicast_ok + unicast_drop;
                        if (trace || count <= 8 || count % 1024 == 0)
                        fprintf(stderr, "unicast TX report: state=%u retries=%u rate=%u tag=%u\n",
                            r.state, r.data_retries, r.final_rate, r.sw_define);
                    }
                });
                fprintf(stderr, "startup step=radio-init tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                // 80 MHz with the AWDL channel as primary, as native Apple peers use it
                // (channel sequence operating class 128). devourer ChannelOffset 1..4 is the
                // lowest..highest 20 MHz slice; 20 MHz AWDL frames still go out on the primary.
                // Needs devourer patches 02 (primary sub-channel code, MAC response slice/width)
                // and 03 (RX digital filter per width). --width20 keeps the old 20 MHz tune.
                unsigned ch = h.argument;
                uint8_t primary = ch == 149 || ch == 36 ? 1 : ch == 44 ? 3 : 0;
                bool wide = primary && !width20;
                session.device()->InitWrite(SelectedChannel{.Channel = (uint8_t)ch,
                    .ChannelOffset = (uint8_t)(wide ? primary : 0),
                    .ChannelWidth = wide ? CHANNEL_WIDTH_80 : CHANNEL_WIDTH_20});
                fprintf(stderr, "radio width=%d MHz primary_index=%u\n", wide ? 80 : 20, wide ? primary : 0);
                fprintf(stderr, "startup step=radio-initialized tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                devourer::MacAddr mac;
                memcpy(mac.bytes.data(), data, 6);
                memcpy(self, data, 6);
                bool armed = !no_ack && session.device()->SetAckResponder(mac);
                fprintf(stderr, "ACK responder register verification: %s (on-air ACKs unverified)\n", armed ? "armed" : no_ack ? "disabled for diagnosis" : "FAILED");
                rx = std::thread([&] {
                    try {
                        session.device()->StartRxLoop([&](const Packet &p) {
                            if (p.RxAtrib.pkt_rpt_type != RX_PACKET_TYPE::NORMAL_RX) return;
                            normal_received++;
                            if (p.RxAtrib.crc_err) return;
                            size_t len = p.Data.size();
                            if (p.RxAtrib.fcs_present) { if (len < 4) return; len -= 4; }
                            if (len < 10 || len > RADIO_PIPE_MAX - 8) return;
                            std::lock_guard<std::mutex> g(mu);
                            // Counted before the filter, so frames the link never sees still show.
                            if (len >= 16 && !(p.Data[4] & 1) && !memcmp(p.Data.data() + 4, self, 6)) {
                                if (p.Data[0] == 0x84) rx_link.bar++;
                                if (p.Data[0] == 0x88 && len >= 26) {
                                    unsigned seq = (p.Data[22] | p.Data[23] << 8) >> 4;
                                    if (p.Data[1] & 0x08) rx_link.retry++;
                                    if (p.Data[24] & 0x80) rx_link.amsdu++;
                                    if (rx_link.have_seq && seq != ((rx_link.last_seq + 1) & 0xfff)) rx_link.seq_jumps++;
                                    rx_link.last_seq = seq; rx_link.have_seq = true;
                                    if (!seq_started) { seq_started = true; seq_hi = seq; seq_span = 0; memset(seq_seen, 0, sizeof seq_seen); }
                                    unsigned ahead = (seq - seq_hi) & 0xfff;
                                    if (ahead && ahead < 2048) {
                                        for (unsigned k = 1; k <= ahead; k++) {
                                            unsigned leaving = (seq_hi + k - 512) & 0xfff;
                                            if (seq_span >= 512 && !seq_seen[leaving]) rx_link.never_arrived++;
                                            if (seq_span < 512) seq_span++;
                                            seq_seen[leaving] = false;
                                        }
                                        seq_hi = seq;
                                    }
                                    seq_seen[seq] = true;
                                }
                            }
                            if (!radio_frame_wanted(p.Data.data(), len, self)) return;
                            std::vector<uint8_t> f(8 + len, 0);
                            f[2] = 8; // empty radiotap; OWL currently uses its monotonic clock, not chip TSF
                            memcpy(f.data() + 8, p.Data.data(), len);
                            received++;
                            if (!(p.Data[4] & 1) && !memcmp(p.Data.data() + 4, self, 6)) {
                                rx_link.frames++;
                                if (p.RxAtrib.paggr) rx_link.ampdu++;
                                if (p.RxAtrib.sgi) rx_link.sgi++;
                                if (p.RxAtrib.bw) rx_link.bw40++;
                                if (p.RxAtrib.physt) rx_link.rssi += p.RxAtrib.rssi[0];
                                if (p.RxAtrib.data_rate < 0x54) rx_link.rates[p.RxAtrib.data_rate]++;
                                // Management action frames to us: category 3 is Block Ack (ADDBA/DELBA).
                                if (p.Data[0] == 0xd0 && len >= 26) { if (p.Data[24] == 3) rx_link.action_ba++; else rx_link.action_other++; }
                            }
                            // 256 overflowed 201 times during a 1.4 MB/s receive (2026-10-19); each
                            // dropped frame is a TCP loss. 4096 x ~1.5 KB bounds memory at ~6 MB.
                            if (queue.size() == 4096) { queue.pop_front(); dropped++; }
                            queue.push_back(std::move(f));
                        });
                    } catch (const std::exception &e) { fprintf(stderr, "RX: %s\n", e.what()); }
                    rx_failed = true;
                });
                // Give the asynchronous RX ring time to arm before the scheduler's first TX.
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                fprintf(stderr, "RX warmup normal_frames=%u\n", normal_received.load());
                fprintf(stderr, "startup step=ready tick_ms=%llu\n", (unsigned long long)GetTickCount64());
                ready = true;
                reply.argument = (armed ? 1u : 0u) | (wide ? 2u : 0u);
            } else if (ready && !rx_failed) {
                if (h.command == RADIO_RX && !h.length) {
                    std::lock_guard<std::mutex> g(mu);
                    if (!queue.empty()) { frame = std::move(queue.front()); queue.pop_front(); }
                    reply.argument = 0;
                } else if (h.command == RADIO_TX && h.length >= 18) {
                    unsigned rt = data[2] | data[3] << 8;
                    if (data[0] == 0 && rt >= 8 && rt <= h.length - 10) {
                        if (!(data[rt + 4] & 1)) {
                            unicast_submitted++;
                            if (trace || unicast_submitted <= 8 || unicast_submitted % 1024 == 0) {
                            auto rtl = dynamic_cast<IRtlRadio *>(session.device());
                            auto tag = rtl ? rtl->NextTxReportTag() : std::nullopt;
                            fprintf(stderr, "TX submit tag=%d dst=%02x:%02x:%02x:%02x:%02x:%02x type=0x%02x\n",
                                tag ? int(*tag) : -1, data[rt+4], data[rt+5], data[rt+6],
                                data[rt+7], data[rt+8], data[rt+9], data[rt]);
                            }
                        }
                        auto tx_start = std::chrono::steady_clock::now();
                        bool ok = session.device()->send_packet(data, h.length);
                        auto elapsed = (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tx_start).count();
                        tx_us += elapsed; if (elapsed > max_tx_us) max_tx_us = elapsed;
                        if (ok) tx_ok++; else tx_failed++;
                        reply.argument = ok ? 0 : UINT32_MAX;
                    }
                } else if (h.command == RADIO_CHANNEL && !h.length && radio_channel_valid(h.argument)) {
                    session.device()->FastRetune((uint8_t)h.argument);
                    reply.argument = session.device()->GetSelectedChannel().Channel == h.argument ? 0 : UINT32_MAX;
                } else if (h.command == RADIO_CLOSE && !h.length) break;
            }
            if (ready) {
                if (auto rtl_env = dynamic_cast<IRtlRadio *>(session.device())) {
                    RxEnergy e = rtl_env->GetRxEnergy(false);
                    if (e.valid_fa && (e.cca_ofdm != env_last.cca_ofdm || e.cca_cck != env_last.cca_cck ||
                                       e.fa_ofdm != env_last.fa_ofdm || e.fa_cck != env_last.fa_cck)) {
                        unsigned cca = e.cca_ofdm + e.cca_cck, fa = e.fa_ofdm + e.fa_cck;
                        env_windows++; env_cca_sum += cca; env_fa_sum += fa;
                        env_cca_max = std::max(env_cca_max, cca); env_fa_max = std::max(env_fa_max, fa);
                        env_last = e;
                    }
                }
            }
            if (ready && GetTickCount64() >= metrics_at) {
                if (env_windows)
                    fprintf(stderr, "rx env: windows=%u cca_avg=%llu cca_max=%u fa_avg=%llu fa_max=%u (per 100 ms)\n",
                        env_windows, env_cca_sum / env_windows, env_cca_max, env_fa_sum / env_windows, env_fa_max);
                env_windows = env_cca_max = env_fa_max = 0; env_cca_sum = env_fa_sum = 0;
                unsigned long rx_count, lost; size_t depth; RxLink link;
                { std::lock_guard<std::mutex> guard(mu); rx_count = received; lost = dropped; depth = queue.size(); link = rx_link; rx_link = RxLink{}; rx_link.last_seq = link.last_seq; rx_link.have_seq = link.have_seq; }
                fprintf(stderr, "metrics tick_ms=%llu RX=%lu queue=%zu queue_dropped=%lu TX_submitted=%lu TX_failed=%lu unicast_ok=%u unicast_drop=%u retries=%llu tx_usb_us=%llu max_tx_usb_us=%llu\n",
                    (unsigned long long)GetTickCount64(), rx_count, depth, lost, tx_ok, tx_failed,
                    unicast_ok.load(), unicast_drop.load(), unicast_retries.load(), tx_us, max_tx_us);
                // Energy-detect carrier sense (REG_TX_PTCL_CTRL 0x520 bit 15 = off). Tuned to
                // 80 MHz, energy anywhere in the block can hold our 20 MHz frames back; the
                // preamble carrier sense (bit 14) is left alone.
                uint16_t ptcl = 0;
                int want = tune_value("edcca_off");
                if (usb_handle && reg_read(usb_handle, 0x0520, &ptcl, 2)) {
                    bool off = ptcl & 0x8000;
                    if (want >= 0 && (want != 0) != off) {
                        reg_write(usb_handle, 0x0520, want ? (ptcl | 0x8000) : (ptcl & 0x7fff), 2);
                        reg_read(usb_handle, 0x0520, &ptcl, 2);
                    }
                    fprintf(stderr, "cca gates: reg520=0x%04x edcca_off=%d primary_off=%d\n", ptcl, !!(ptcl & 0x8000), !!(ptcl & 0x4000));
                }
                // Chip state beside the transmit timing above: during the unexplained stall
                // episodes (USB sends and register reads taking 50-120 ms) this shows whether
                // power, clock, MAC enable, TX pause or firmware state differ from a good window.
                if (usb_handle) {
                    static const uint16_t snap[] = {0x0004, 0x0008, 0x0080, 0x0100, 0x0522, 0x0550, 0x01c4, 0x0420, 0x0284, 0x0288};
                    fprintf(stderr, "chip regs:");
                    unsigned long long worst = 0, total = 0;
                    for (uint16_t a : snap) {
                        uint32_t v = 0;
                        auto t0 = std::chrono::steady_clock::now();
                        bool ok = reg_read(usb_handle, a, &v, 4);
                        auto us = (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
                        total += us; worst = std::max(worst, us);
                        if (ok) fprintf(stderr, " %04x=%08x", a, v); else fprintf(stderr, " %04x=FAIL", a);
                    }
                    fprintf(stderr, " read_avg_us=%llu read_max_us=%llu\n", total / (sizeof snap / sizeof snap[0]), worst);
                }
                // REG_RXERR_RPT type 15: frames the chip received but dropped because its receive
                // FIFO was full (USB not draining fast enough). Under Block Ack those can already
                // be acknowledged on air, so the sender never retransmits them and TCP sees loss.
                uint32_t rx_full = 0;
                if (usb_handle && reg_write(usb_handle, 0x0664, 15u << 28, 4) && reg_read(usb_handle, 0x0664, &rx_full, 4)) {
                    rx_full &= 0xfffff;
                    fprintf(stderr, "rx fifo: full_drop=%u total=%u\n", (rx_full - rx_full_last) & 0xfffff, rx_full);
                    rx_full_last = rx_full;
                }
                if (link.frames) {
                    fprintf(stderr, "rx link: frames=%u ampdu=%u sgi=%u bw40=%u action_ba=%u action_other=%u bar=%u retry=%u amsdu=%u seq_jumps=%u never_arrived=%u rssi_avg=%llu rates=",
                        link.frames, link.ampdu, link.sgi, link.bw40, link.action_ba, link.action_other,
                        link.bar, link.retry, link.amsdu, link.seq_jumps, link.never_arrived, link.rssi / link.frames);
                    const char *sep = "";
                    char name[24];
                    for (unsigned r = 0; r < 0x54; r++) if (link.rates[r]) {
                        fprintf(stderr, "%s%s:%u", sep, rate_name(r, name, sizeof name), link.rates[r]); sep = ",";
                    }
                    fputc('\n', stderr);
                }
                metrics_at = GetTickCount64() + 5000; tx_us = max_tx_us = 0;
            }
            reply.length = frame.size();
            memcpy(buffer.data(), &reply, sizeof reply);
            if (!frame.empty()) memcpy(buffer.data() + sizeof reply, frame.data(), frame.size());
            if (!WriteFile(pipe, buffer.data(), sizeof reply + frame.size(), &n, nullptr)) break;
        }
    } catch (const std::exception &e) { fprintf(stderr, "bridge: %s\n", e.what()); exit_code = 1; }
    if (session.device()) {
        g_devourer_should_stop = true;
        session.device()->StopRxLoop();
        if (rx.joinable()) rx.join();
        session.device()->SetTxReportSink({});
        session.device()->ClearAckResponder();
        session.device()->Stop();
    }
    CloseHandle(pipe);
    fprintf(stderr, "radio: RX=%lu queue_dropped=%lu TX_submitted=%lu TX_failed=%lu; submission is not on-air proof\n",
            received, dropped, tx_ok, tx_failed);
    fprintf(stderr, "normal_RX=%u TX_reports=%u unicast_completed=%u unicast_dropped=%u\n",
            normal_received.load(), reports.load(), unicast_ok.load(), unicast_drop.load());
    fprintf(stderr, "unicast_submitted=%u unicast_retries=%llu trace=%d\n", unicast_submitted, unicast_retries.load(), trace);
    return exit_code;
}
