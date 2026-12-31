/* Bounded native AWDL link runner, optionally connected to a Windows TAP or Wintun adapter. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rx.h"
#include "awdl_sched.h"
#include "pipe_radio.h"
#include "pipe_protocol.h"
#include "peers.h"
#include "tx.h"
#include "awdl_netif.h"
#include "rx_join.h"

struct network_context {
    struct awdl_netif *nif;
    uint8_t mac[6];
    int wintun;
    struct rx_join join;
    unsigned delivered, queued, dropped, neighbor_errors;
    int failed;
    /* One incoming bulk run (large frames less than 500 ms apart), for an exact rate. */
    uint64_t bulk_first, bulk_last, bulk_bytes;
};

/* Experiment knobs re-read every metrics tick from %LOCALAPPDATA%\PulseIt\tune.txt
 * (key=value lines: ack_merge_limit, tx_burst, rx_streams, follow, ack_amsdu,
 * ampdu_exp; see awdl_sched.h, and with --wintun join_limit; see rx_join.h), so a
 * setting can change between two transfers without restarting the radio. Absent
 * file: nothing changes. */
static void read_tuning(struct awdl_sched *s, struct network_context *net) {
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", path, sizeof path);
    if (!n || n > sizeof path - 24) return;
    strcat(path, "\\PulseIt\\tune.txt");
    FILE *f = fopen(path, "r");
    if (!f) return;
    char key[32]; unsigned v;
    while (fscanf(f, " %31[a-z_]=%u", key, &v) == 2) {
        unsigned *target = !strcmp(key, "ack_merge_limit") ? &s->ack_merge_limit :
                           !strcmp(key, "tx_burst") ? &s->tx_burst :
                           !strcmp(key, "rx_streams") ? &s->rx_streams :
                           !strcmp(key, "follow") ? &s->follow :
                           !strcmp(key, "ack_amsdu") ? &s->ack_amsdu :
                           !strcmp(key, "ampdu_exp") ? &s->ampdu_exp :
                           !strcmp(key, "join_limit") && net->wintun ? &net->join.limit : NULL;
        if (!target || v > 64 || (target == &s->rx_streams && v != 1 && v != 2) ||
            (target == &s->ampdu_exp && v != 0 && (v < 3 || v > 7)) || *target == v) continue;
        *target = v;
        printf("tune: %s=%u\n", key, v);
    }
    fclose(f);
}

static void bulk_report(struct network_context *net, uint64_t now) {
    if (!net->bulk_bytes || now - net->bulk_last < 1000000) return;
    uint64_t us = net->bulk_last - net->bulk_first;
    if (net->bulk_bytes >= 1000000 && us)
        printf("bulk run: bytes=%llu ms=%llu rate=%.2f MB/s\n", (unsigned long long)net->bulk_bytes,
            (unsigned long long)(us / 1000), net->bulk_bytes / 1e6 / (us / 1e6));
    net->bulk_bytes = 0;
}

/* Only IPv6 addressed to us or to IPv6 multicast reaches Windows; OWL sends IPv6 only too. */
static int wanted(const struct network_context *net, const uint8_t *frame, int len) {
    if (len < 14 || frame[12] != 0x86 || frame[13] != 0xdd) return 0;
    return !memcmp(frame, net->mac, 6) || (frame[0] == 0x33 && frame[1] == 0x33);
}

static int write_host(void *ctx, const uint8_t *frame, int len) {
    struct network_context *net = ctx;
    return awdl_netif_write(net->nif, frame, len);
}

static void deliver(void *ctx, const uint8_t *frame, int len) {
    struct network_context *net = ctx;
    if (!wanted(net, frame, len)) net->dropped++;
    else {
        uint64_t now = clock_time_us();
        /* One rejected frame (e.g. oversized) must not end the session; it only counts. */
        unsigned errors = net->join.write_errors;
        rx_join_frame(&net->join, frame, len, now);
        if (net->join.write_errors != errors) return;
        net->delivered++;
        if (len > 1000) {
            if (!net->bulk_bytes || now - net->bulk_last > 500000) { bulk_report(net, now + 1000000); net->bulk_first = now; net->bulk_bytes = 0; }
            /* 85 MB on the wire is an 80 MB file plus TCP/IP/TLS overhead (the 107.5 MB test
             * file measures 114.1 MB here), so this line times "the first 80 MB". */
            if (net->bulk_bytes < 85000000 && net->bulk_bytes + len >= 85000000) {
                printf("bulk mark: first 80 MB of file data after %llu ms\n", (unsigned long long)((now - net->bulk_first) / 1000));
                fflush(stdout);
            }
            net->bulk_last = now; net->bulk_bytes += len;
        }
    }
}

/* Peer names come from the air: keep them on one printable line. */
static const char *printable(const char *name, char *out, size_t cap) {
    size_t i = 0;
    for (; name[i] && i + 1 < cap; i++) out[i] = (unsigned char)name[i] < 0x20 || name[i] == 0x7f ? '?' : name[i];
    out[i] = 0;
    return out;
}

static void peer_added(struct awdl_peer *peer, void *ctx) {
    struct network_context *net = ctx;
    char name[sizeof peer->name];
    printf("peer added %s name=%s device_class=%u version=0x%02x valid=%u\n",
        ether_ntoa(&peer->addr), printable(peer->name, name, sizeof name), peer->devclass, peer->version, peer->is_valid);
    printf("peer channels:");
    for (int i = 0; i < AWDL_CHANSEQ_LENGTH; ++i)
        printf(" %u", awdl_chan_num(peer->sequence[i], peer->sequence_enc));
    printf("\n");
    fflush(stdout);
    if (!net->nif) return;
    if (awdl_netif_neighbor_add(net->nif, &peer->addr) < 0) { net->neighbor_errors++; return; }
    uint8_t ip[16];
    awdl_rfc4291_addr(&peer->addr, ip);
    printf("peer IPv6 ");
    for (int i = 0; i < 16; i += 2) printf("%s%x", i ? ":" : "", ip[i] * 256 + ip[i+1]);
    printf("%%%lu\n", awdl_netif_ifindex(net->nif));
    fflush(stdout);
}

static void peer_removed(struct awdl_peer *peer, void *ctx) {
    struct network_context *net = ctx;
    char name[sizeof peer->name];
    printf("peer removed %s name=%s device_class=%u\n", ether_ntoa(&peer->addr), printable(peer->name, name, sizeof name), peer->devclass);
    fflush(stdout);
    if (net->nif && awdl_netif_neighbor_remove(net->nif, &peer->addr) < 0) net->neighbor_errors++;
}


int main(int argc, char **argv) {
    int probe = 0, listen = 0, fixed = 0, match = 0, rx_aggregation = 1, ack_merge = 1, tx_burst = 4, rx_streams = 2, follow = 1, ack_amsdu = 4;
    unsigned service_port = 0;
    /* Unicast data rate. While receiving, almost every unicast is a TCP ACK; at 12 Mbit/s
     * they took most of the phone's on-channel airtime. 54 cut an 80 MB receive from
     * ~27-35 s to ~20-25 s (2026-10-21, two runs); 12 stays as the compatible fallback. */
    unsigned data_rate = 54;
    const char *stop_file = NULL;
    const char *tap_name = NULL, *wintun_name = NULL;
    /* Larger packets save ACKs, but the sender's TCP is clocked by them: on 2026-12-30/31
     * 16 averaged 25.6 MB/s in 12 receives, 8 24.6 in six, 4 21.1 and 64 19.7 in three
     * each, against 22.5 in 17 without joining. */
    int join = 16, join_set = 0, mac_set = 0;
    struct ether_addr own_mac;
    if (argc < 4) goto usage;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--probe")) probe = 1;
        else if (!strcmp(argv[i], "--listen")) listen = 1;
        else if (!strcmp(argv[i], "--fixed")) fixed = 1;
        else if (!strcmp(argv[i], "--match-channel")) match = 1;
        else if (!strcmp(argv[i], "--rx-aggregation")) rx_aggregation = 1; /* the default; kept for old callers */
        else if (!strcmp(argv[i], "--no-rx-aggregation")) rx_aggregation = 0;
        else if (!strcmp(argv[i], "--no-ack-merge")) ack_merge = 0;
        else if (!strcmp(argv[i], "--tx-burst")) tx_burst = 4; /* the default */
        else if (!strcmp(argv[i], "--no-tx-burst")) tx_burst = 0;
        else if (!strcmp(argv[i], "--rx-streams-2")) rx_streams = 2; /* the default */
        else if (!strcmp(argv[i], "--rx-streams-1")) rx_streams = 1;
        else if (!strcmp(argv[i], "--no-follow")) follow = 0;
        else if (!strcmp(argv[i], "--no-ack-amsdu")) ack_amsdu = 0;
        else if (!strcmp(argv[i], "--data-rate") && i + 1 < argc) {
            const char *rate = argv[++i];
            char *rend;
            unsigned long v = strtoul(rate, &rend, 10);
            if (*rend || !(v == 12 || v == 18 || v == 24 || v == 36 || v == 48 || v == 54)) goto usage;
            data_rate = (unsigned) v;
        }
        else if (!strcmp(argv[i], "--stop-file") && i + 1 < argc) stop_file = argv[++i];
        else if (!strcmp(argv[i], "--tap") && i + 1 < argc) tap_name = argv[++i];
        else if (!strcmp(argv[i], "--wintun") && i + 1 < argc) wintun_name = argv[++i];
        else if (!strcmp(argv[i], "--join") && i + 1 < argc) {
            char *jend; unsigned long v = strtoul(argv[++i], &jend, 10);
            if (jend == argv[i] || *jend || v > TCP_MERGE_MAX_SEGMENTS) goto usage;
            join = (int) v; join_set = 1;
        }
        else if (!strcmp(argv[i], "--mac") && i + 1 < argc) {
            unsigned m[6]; int used = 0;
            if (sscanf(argv[++i], "%2x:%2x:%2x:%2x:%2x:%2x%n", m, m + 1, m + 2, m + 3, m + 4, m + 5, &used) != 6 ||
                argv[i][used] || (m[0] & 1)) goto usage;
            for (int b = 0; b < 6; b++) own_mac.ether_addr_octet[b] = (uint8_t) m[b];
            mac_set = 1;
        }
        else if (!strcmp(argv[i], "--service-port") && i + 1 < argc) {
            char *tail; unsigned long port = strtoul(argv[++i], &tail, 10);
            if (*tail || !port || port > 65535) goto usage;
            service_port = port;
        } else goto usage;
    }
    if (probe && listen) goto usage;
    if (match && !fixed) goto usage; /* matching moves the one fixed channel */
    if (wintun_name ? tap_name != NULL : join_set || mac_set) goto usage; /* TAP takes neither */
    awdl_data_tx_rate = (struct ieee80211_tx_rate){ .legacy = data_rate, .mcs = -1, .sgi = 0 };
    char *end;
    unsigned channel = strtoul(argv[2], &end, 10);
    if (*end || !radio_channel_valid(channel)) return 2;
    unsigned seconds = strtoul(argv[3], &end, 10);
    if (*end || seconds < 1 || seconds > 3600) return 2;
    struct pipe_radio r = {0};
    r.name = argv[1]; r.channel = channel; r.fixed_channel = fixed;
    static struct network_context net; /* too large for the stack */
    net.join.write = write_host; net.join.ctx = &net;
    if (tap_name) {
        if (awdl_netif_open(&net.nif, tap_name) < 0 || awdl_netif_up(net.nif) < 0) {
            fprintf(stderr, "TAP setup failed: install TAP-Windows6 and run as administrator (docs/build.md)\n");
            awdl_netif_close(net.nif);
            return 1;
        }
        struct ether_addr mac;
        awdl_netif_mac(net.nif, &mac);
        memcpy(r.mac, &mac, 6);
    } else if (mac_set) {
        memcpy(r.mac, &own_mac, 6);
    } else {
    /* Random local unicast address per run, shared with the hardware ACK identity. */
    HCRYPTPROV provider;
    if (!CryptAcquireContextA(&provider, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) return 1;
    BOOL random_ok = CryptGenRandom(provider, 6, r.mac);
    CryptReleaseContext(provider, 0);
    if (!random_ok) return 1;
    r.mac[0] = (r.mac[0] | 2) & 0xfe;
    }
    if (wintun_name) {
        struct ether_addr mac;
        memcpy(&mac, r.mac, 6);
        if (awdl_netif_open_wintun(&net.nif, wintun_name, &mac) < 0 || awdl_netif_up(net.nif) < 0) {
            fprintf(stderr, "Wintun setup failed: put wintun.dll beside awdl_link.exe and run as administrator (docs/build.md)\n");
            awdl_netif_close(net.nif);
            return 1;
        }
        net.wintun = 1;
        net.join.limit = join;
    }
    memcpy(net.mac, r.mac, 6);
    if (pipe_radio_backend.open(&r) < 0) { fprintf(stderr, "radio bridge open/handshake failed\n"); awdl_netif_close(net.nif); return 1; }
    struct ether_addr self;
    memcpy(&self, r.mac, 6);
    struct awdl_chan chan = {{{(uint8_t)channel, channel > 14 ? 0x80 : 0x51}}};
    char hostname[32] = "Windows-AWDL";
    if (service_port) snprintf(hostname, sizeof hostname, "%02x%02x%02x%02x%02x%02x", r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5]);
    struct awdl_sched s;
    awdl_sched_init(&s, hostname, &self, chan, &pipe_radio_backend, &r, net.nif ? deliver : NULL, &net);
    s.service_port = service_port;
    /* Accept the phone's Block Ack agreements and reorder its A-MPDU retransmissions
     * before TCP sees them; every measured 80 MB receive since 2026-10-20 ran with it.
     * Listen-only mode never answers ADDBA, so it has no agreement to honour. */
    rx_aggregation = rx_aggregation && !listen;
    s.rx_aggregation = rx_aggregation;
    s.listen_only = listen;
    s.vht80 = r.wide80 && !listen; /* only advertise what the radio is actually tuned to */
    /* While receiving, almost every unicast we send is a TCP ACK, about one per
     * received MPDU, and they take most of the phone's time on our channel.
     * Letting a queued ACK absorb one newer ACK cut ACKs ~45% and an 80 MB
     * receive from ~20-25 s to ~14-18 s (2026-10-21); unbounded merging was
     * slower, because the sender's TCP is clocked by ACKs. */
    s.ack_merge = ack_merge && !listen;
    /* 2026-12-11, 107.5 MB file, phone on Wi-Fi channel 36, adapter on a quiet USB 2 port:
     * limit 1 took 20.9 s, limit 3 16.3 s, bursts at limit 6 ran 7-7.9 MB/s, and limits 12
     * and unbounded fell back to 4.4-5.3 MB/s. With burst 4, limit 4 and two receive
     * streams the same file took 5.65 s (19.0 MB/s) once the phone was off Wi-Fi, i.e.
     * on our channel in every slot. */
    s.ack_merge_limit = 4;
    s.tx_burst = listen ? 0 : tx_burst;
    s.ack_amsdu = listen ? 0 : ack_amsdu;
    s.rx_streams = rx_streams;
    /* Hop to the sender's Wi-Fi channel (36) in the slots it spends there. Same 107.5 MB
     * file, phone on Wi-Fi, 2026-12-11: 26.2 s without following, 6.67 s and 5.57 s with
     * it (16.1 and 19.3 MB/s); each hop cost about 19 ms. Needs --fixed's home channel. */
    s.follow = follow && fixed && !listen;
    r.fixed_channel = fixed && !s.follow;
    printf("rx_aggregation=%d tx_burst=%d rx_streams=%d follow=%u\n", rx_aggregation, tx_burst, rx_streams, s.follow);
    s.awdl_state.election.metric_first = 1;
    if (fixed) s.awdl_state.channel.strategy = AWDL_CHANSEQ_INTERSECT;
    /* Keep fixed_radio clear: that upstream option requests TX_NOACK for unicast. */
    s.awdl_state.peer_cb = peer_added; s.awdl_state.peer_cb_data = &net;
    s.awdl_state.peer_remove_cb = peer_removed; s.awdl_state.peer_remove_cb_data = &net;
    if (net.nif) {
        printf("%s connected; interface index=%lu join_limit=%u\n", net.wintun ? "Wintun" : "TAP",
            awdl_netif_ifindex(net.nif), net.join.limit);
    }
    s.awdl_state.filter_rssi = 0;
    unsigned received = 0, accepted = 0, ack_to_self = 0, peak_peers = 0;
    int failed = 0;
    unsigned probes = 0;
    uint64_t last_probe = 0;
    /* The radio path is timing-critical and uses little CPU. At normal priority a busy PC
     * (measured 2026-12-11: a video render holding all 12 cores at 93-100%) stretched each
     * USB send and register read from under 1 ms to 50-120 ms and a 107.5 MB receive from
     * ~6.5 s to 13-16 s; these were the long-unexplained "USB send stall" episodes. */
    if (!SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS))
        fprintf(stderr, "could not raise process priority (error %lu)\n", GetLastError());
    if (timeBeginPeriod(1) != TIMERR_NOERROR) {
        fprintf(stderr, "could not request 1 ms scheduling resolution\n");
        awdl_sched_free(&s); pipe_radio_backend.close(&r); awdl_netif_close(net.nif); return 1;
    }
    uint64_t deadline = clock_time_us() + (uint64_t)seconds * 1000000;
    unsigned char frame[RADIO_PIPE_MAX], host_frame[2048];
    int host_pending = 0;
    static const unsigned match_channels[AWDL_MATCH_CHANNELS] = {149, 36};
    struct awdl_chan_match matcher = {channel, channel, 0, 0, 0};
    if (match && channel != 149 && channel != 36) match = 0;
    uint64_t next_match = 0;
    uint64_t last_loop = clock_time_us(), metrics_at = last_loop + 5000000;
    uint64_t loop_us = 0, max_loop_us = 0, tx_late_us = 0;
    unsigned loops = 0, queue_peak = 0;
    printf("local MAC %02x:%02x:%02x:%02x:%02x:%02x; ACK armed=%d; radio 80 MHz=%d; on-air unverified\n",
        r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5], r.ack_armed, r.wide80);
    printf("service_port=%u channel=%u fixed=%d data_rate=%u match_channel=%d; TX reports require destination correlation in radio log\n", service_port, channel, fixed, data_rate, match);
    fflush(stdout);
    while (clock_time_us() < deadline && (!stop_file || GetFileAttributesA(stop_file) == INVALID_FILE_ATTRIBUTES)) {
        uint64_t loop_now = clock_time_us(), loop_delta = loop_now - last_loop;
        last_loop = loop_now; loops++; loop_us += loop_delta;
        if (loop_delta > max_loop_us) max_loop_us = loop_delta;
        if (s.due_unicast != AWDL_SCHED_IDLE && loop_now > s.due_unicast && loop_now - s.due_unicast > tx_late_us)
            tx_late_us = loop_now - s.due_unicast;
        uint64_t next = listen ? clock_time_us() + 10000 : awdl_sched_tick(&s);
        if (r.pipe == INVALID_HANDLE_VALUE) { failed = 1; break; }
        unsigned drained = 0;
        /* Bound each drain so busy ambient traffic cannot starve the scheduler. A
         * 1.4 MB/s receive is ~1,000 frames/s in ~2 frame/ms bursts; 32 per ~1 ms
         * loop let the bridge queue overflow (2026-10-19), 256 keeps headroom. */
        for (int i = 0; i < 256; i++) {
            int n = pipe_radio_backend.capture(&r, frame, sizeof frame);
            if (n < 0) { failed = 1; break; }
            if (!n) break;
            received++;
            if (n >= 18 && frame[8] == 0xd4 && !memcmp(frame + 12, r.mac, 6)) ack_to_self++;
            int result = awdl_sched_radio_rx(&s, frame, n);
            if (result == RX_OK) {
                accepted++;
                /* Respond only to a freshly received AWDL action, at most once a second. */
                if (probe && n >= 40 && frame[8] == 0xd0 && clock_time_us() - last_probe >= 1000000) {
                    struct ether_addr peer;
                    memcpy(&peer, frame + 18, 6);
                    /* A failed send is retried next second; a dead bridge is caught by the pipe check. */
                    if (awdl_sched_probe(&s, &peer) == 0) probes++;
                    last_probe = clock_time_us();
                }
            }
            unsigned peers = awdl_peers_length(s.awdl_state.peers.peers);
            if (peers > peak_peers) peak_peers = peers;
            drained++;
            /* During a transfer a unicast (TCP ACK) is due almost always, so breaking
             * on `next` after one frame capped RX at ~1 frame per loop (~1,000/s) and
             * the bridge queue backed up ~1,000 frames (2026-10-19). Take at least 16. */
            if (i >= 15 && clock_time_us() >= next) break;
        }
        if (failed || net.failed) { failed = 1; break; }
        /* Before reading the stack's frames, so the ACKs this causes leave in the same pass. */
        rx_join_poll(&net.join, clock_time_us());
        if (match && clock_time_us() >= next_match) {
            int slots[AWDL_MATCH_CHANNELS];
            int peers = awdl_sched_count_slots(&s, match_channels, AWDL_MATCH_CHANNELS, slots);
            unsigned to = awdl_chan_match_step(&matcher, match_channels, slots, AWDL_MATCH_CHANNELS, peers, clock_time_us());
            next_match = clock_time_us() + 1000000;
            if (to) {
                r.fixed_channel = 0; /* the only sanctioned move of the fixed channel */
                int moved = pipe_radio_backend.set_channel(&r, to) == 0;
                r.fixed_channel = !s.follow;
                if (r.pipe == INVALID_HANDLE_VALUE) { failed = 1; break; }
                if (moved) {
                    printf("channel %s %u -> %u (peer slots: 149=%d 36=%d, peers=%d)\n",
                        matcher.gave_up ? "match reverted" : "matched", matcher.current, to, slots[0], slots[1], peers);
                    matcher.current = to;
                    awdl_sched_set_channel(&s, to);
                } else {
                    printf("channel match to %u refused by radio; staying on %u\n", to, matcher.current);
                    next_match = clock_time_us() + 30000000; /* back off rather than retry every few seconds */
                }
                fflush(stdout);
            }
        }
        if (net.nif && !listen) {
            for (int i = 0; i < 32; i++) {
                if (!host_pending) {
                    host_pending = awdl_netif_read(net.nif, host_frame, sizeof host_frame);
                    if (host_pending < 0) { failed = 1; break; }
                    if (!host_pending) break;
                    if (host_pending < 14 || host_pending > ETHER_MAX_LEN || host_frame[12] != 0x86 || host_frame[13] != 0xdd) {
                        host_pending = 0; continue; /* OWL carries IPv6 only. */
                    }
                }
                /* Keep the frame until the scheduler has space, rather than dropping it. */
                if (awdl_sched_host_tx(&s, host_frame, host_pending) < 0) break;
                host_pending = 0; net.queued++;
            }
        }
        if (s.unicast_count > queue_peak) queue_peak = s.unicast_count;
        if (clock_time_us() >= metrics_at) {
            bulk_report(&net, clock_time_us());
            if (!listen) read_tuning(&s, &net);
            /* Following moves the radio per slot; without it --fixed keeps the radio pinned.
             * Pin again only once the radio is back home, or the return hop is refused. */
            r.fixed_channel = fixed && !s.follow && !s.following && r.channel == matcher.current;
            printf("metrics tick_ms=%llu loops=%u loop_us=%llu max_loop_us=%llu tx_due_late_us=%llu queue=%u queue_peak=%u tx_unicast=%u rx=%u acks_merged=%u\n",
                (unsigned long long)GetTickCount64(), loops, (unsigned long long)loop_us,
                (unsigned long long)max_loop_us, (unsigned long long)tx_late_us,
                s.unicast_count, queue_peak, s.awdl_state.stats.tx_data_unicast, received, s.acks_merged);
            if (s.amsdu_frames) {
                printf("amsdu: frames=%u msdus=%u\n", s.amsdu_frames, s.amsdu_msdus);
                s.amsdu_frames = s.amsdu_msdus = 0;
            }
            if (net.join.packets) {
                printf("join: limit=%u packets=%u segments=%u\n", net.join.limit, net.join.packets, net.join.segments);
                net.join.packets = net.join.segments = 0;
            }
            if (s.chan_switches || s.chan_switch_failed) {
                printf("hops: switches=%u failed=%u avg_us=%llu max_us=%llu following=%d\n", s.chan_switches, s.chan_switch_failed,
                    (unsigned long long)(s.chan_switches ? s.chan_switch_us / s.chan_switches : 0),
                    (unsigned long long)s.chan_switch_max_us, s.following);
                s.chan_switches = s.chan_switch_failed = 0; s.chan_switch_us = s.chan_switch_max_us = 0;
            }
            if (s.ba.active || s.bar_seen || s.delba_seen)
                printf("ba active=%d in_order=%u reordered=%u duplicates=%u holes_skipped=%u held=%u bar=%u delba=%u\n",
                    s.ba.active, s.ba.in_order, s.ba.reordered, s.ba.duplicates, s.ba.holes_skipped,
                    s.ba.stored, s.bar_seen, s.delba_seen);
            fflush(stdout);
            metrics_at = clock_time_us() + 5000000;
            loops = queue_peak = 0; loop_us = max_loop_us = tx_late_us = 0;
        }
        if (failed) break;
        /* Sleep only when idle: a loop that moved frames goes straight back for
         * more, and so does one with a unicast due now. A unicast waiting for
         * the peer's next availability window is not work: spinning on it
         * would issue empty RX pipe requests until the window opens. Held data
         * waits less than the shortest sleep. */
        if (!drained && !net.join.held.length && !(s.unicast_count && s.due_unicast <= clock_time_us())) Sleep(1);
    }
    printf("RX=%u OWL_OK=%u peers=%d peak_peers=%u ACK_to_local=%u action_attempts=%u directed_probes=%u bridge_failed=%d\n",
        received, accepted, awdl_peers_length(s.awdl_state.peers.peers), peak_peers, ack_to_self,
        s.awdl_state.stats.tx_action, probes, failed);
    if (net.nif) {
        rx_join_flush(&net.join);
        struct awdl_peer *peer;
        awdl_peers_it_t it = awdl_peers_it_new(s.awdl_state.peers.peers);
        while (awdl_peers_it_next(it, &peer) == PEERS_OK) peer_removed(peer, &net);
        awdl_peers_it_free(it);
        printf("%s host_to_awdl=%u awdl_to_host=%u dropped=%u write_errors=%u neighbor_errors=%u failed=%d\n",
            net.wintun ? "Wintun" : "TAP", net.queued, net.delivered, net.dropped, net.join.write_errors, net.neighbor_errors, net.failed);
        if (net.failed) failed = 1;
    }
    timeEndPeriod(1);
    awdl_sched_free(&s);
    pipe_radio_backend.close(&r);
    awdl_netif_close(net.nif);
    return failed;
usage:
    fprintf(stderr, "usage: awdl_link <pipe> <6|36|44|149> <seconds 1..3600> [--probe|--listen] [--fixed [--match-channel]] [--data-rate 12|18|24|36|48|54 (default 54)] [--no-rx-aggregation] [--no-ack-merge] [--no-tx-burst] [--rx-streams-1] [--no-follow] [--no-ack-amsdu] [--tap NAME | --wintun NAME [--mac MAC] [--join 0..64 (default 16)]] [--service-port PORT] [--stop-file PATH]\n");
    return 2;
}
