/* What Windows is handed when received TCP segments are joined, and the
 * Ethernet/IPv6 conversion a Wintun adapter needs. No adapter is involved. */
extern "C" {
#include "awdl_netif.h"
#include "host_frame.h"
#include "rx_join.h"
}

#include <cstring>
#include <memory>
#include <vector>
#include "gtest/gtest.h"

using Bytes = std::vector<uint8_t>;

static const ether_addr phone = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}};
static const ether_addr pc = {{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
enum { FIN = 0x01, PSH = 0x08, ACK = 0x10 };
static const int HEADERS = 14 + 40 + 32;

/* Written apart from the code under test: 0 when the segment's own field is right. */
static uint16_t tcp_checksum(const uint8_t *ip, size_t len) {
	uint32_t sum = (uint32_t) (len - 40) + 6;
	for (size_t i = 8; i < len; i++)
		sum += i % 2 ? ip[i] : ip[i] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t) ~sum;
}

static void put32(uint8_t *p, uint32_t v) {
	for (int i = 0; i < 4; i++)
		p[i] = (uint8_t) (v >> (24 - 8 * i));
}

/* A TCP segment with timestamps from the phone, as an Ethernet frame. */
static Bytes segment(uint32_t seq, int data, uint8_t fill, uint8_t flags = ACK, uint16_t port = 50000) {
	Bytes f(HEADERS + data, fill);
	std::fill(f.begin(), f.begin() + HEADERS, 0);
	memcpy(&f[0], &pc, 6);
	memcpy(&f[6], &phone, 6);
	f[12] = 0x86;
	f[13] = 0xdd;
	uint8_t *ip = &f[14], *tcp = ip + 40;
	ip[0] = 0x60;
	ip[4] = (uint8_t) ((32 + data) >> 8);
	ip[5] = (uint8_t) (32 + data);
	ip[6] = 6;
	ip[7] = 64;
	awdl_rfc4291_addr(&phone, ip + 8);
	awdl_rfc4291_addr(&pc, ip + 24);
	tcp[0] = port >> 8;
	tcp[1] = port & 0xff;
	tcp[2] = 0x22;
	tcp[3] = 0x43;
	put32(tcp + 4, seq);
	put32(tcp + 8, 77);
	tcp[12] = 8 << 4;
	tcp[13] = flags;
	tcp[14] = 0x10;
	tcp[20] = tcp[21] = 1;
	tcp[22] = 8;
	tcp[23] = 10;
	uint16_t ck = tcp_checksum(ip, 72 + data);
	tcp[16] = ck >> 8;
	tcp[17] = ck & 0xff;
	return f;
}

struct Joiner {
	std::unique_ptr<rx_join> join{new rx_join()};
	std::vector<Bytes> out;
	int result = 0;

	explicit Joiner(unsigned limit) {
		join->limit = limit;
		join->ctx = this;
		join->write = [](void *ctx, const uint8_t *frame, int len) {
			auto *self = static_cast<Joiner *>(ctx);
			self->out.emplace_back(frame, frame + len);
			return self->result;
		};
	}
	void frame(const Bytes &f, uint64_t now = 1000) { rx_join_frame(join.get(), f.data(), (int) f.size(), now); }
};

/* The TCP data of every packet written, checking each packet is well formed. */
static Bytes data_of(const std::vector<Bytes> &frames) {
	Bytes data;
	for (const Bytes &f : frames) {
		EXPECT_EQ((size_t) (f[18] << 8 | f[19]), f.size() - 54);
		EXPECT_EQ(tcp_checksum(&f[14], f.size() - 14), 0);
		data.insert(data.end(), f.begin() + HEADERS, f.end());
	}
	return data;
}

TEST(rx_join, off_passes_every_frame_through_unchanged) {
	for (unsigned limit : {0u, 1u}) {
		Joiner j(limit);
		Bytes a = segment(0, 1400, 1), b = segment(1400, 1400, 2);
		a.push_back(0x5a); /* trailing bytes too: exactly what the TAP adapter gets today */
		j.frame(a);
		ASSERT_EQ(j.out.size(), 1u);
		j.frame(b);
		EXPECT_EQ(j.out, (std::vector<Bytes>{a, b}));
		EXPECT_EQ(rx_join_poll(j.join.get(), 1000), 0);
	}
}

TEST(rx_join, joins_up_to_the_limit) {
	for (int limit : {2, 4, 8, 16, 64}) {
		Joiner j(limit);
		Bytes sent;
		for (int i = 0; i < 2 * limit; i++) {
			j.frame(segment(i * 1000, 1000, (uint8_t) i));
			sent.insert(sent.end(), 1000, (uint8_t) i);
		}
		EXPECT_EQ(j.out.size(), 2u) << "limit " << limit;
		EXPECT_EQ(data_of(j.out), sent) << "limit " << limit;
	}
}

TEST(rx_join, never_exceeds_an_ip_packet) {
	Joiner j(64);
	Bytes sent;
	for (int i = 0; i < 130; i++) {
		j.frame(segment(i * 1428, 1428, (uint8_t) i));
		sent.insert(sent.end(), 1428, (uint8_t) i);
	}
	rx_join_flush(j.join.get());
	for (const Bytes &f : j.out)
		EXPECT_LE(f.size(), 14u + 65535u);
	EXPECT_EQ(data_of(j.out), sent);
}

TEST(rx_join, sequence_numbers_may_wrap) {
	Joiner j(8);
	j.frame(segment(0xfffffff0u, 100, 1));
	j.frame(segment(84, 100, 2, ACK | PSH));
	ASSERT_EQ(j.out.size(), 1u);
	EXPECT_EQ(data_of(j.out).size(), 200u);
}

TEST(rx_join, pushed_data_is_not_held) {
	Joiner j(64);
	j.frame(segment(0, 500, 1, ACK | PSH));
	EXPECT_EQ(j.out.size(), 1u);
}

TEST(rx_join, held_data_goes_out_after_a_quiet_gap) {
	Joiner j(64);
	EXPECT_EQ(rx_join_poll(j.join.get(), 1000), 0);
	j.frame(segment(0, 500, 1), 1000);
	EXPECT_EQ(rx_join_poll(j.join.get(), 1000 + RX_JOIN_QUIET_US - 1), 1);
	EXPECT_TRUE(j.out.empty());
	EXPECT_EQ(rx_join_poll(j.join.get(), 1000 + RX_JOIN_QUIET_US), 0);
	EXPECT_EQ(j.out.size(), 1u);
}

TEST(rx_join, a_steady_stream_cannot_hold_data_forever) {
	Joiner j(64);
	uint64_t now = 1000;
	for (int i = 0; j.out.empty() && i < 64; i++, now += 300) {
		j.frame(segment(i * 100, 100, 1), now);
		rx_join_poll(j.join.get(), now);
	}
	EXPECT_EQ(j.out.size(), 1u);
	EXPECT_LE(now - 1000, (uint64_t) RX_JOIN_HOLD_US + 300);
}

TEST(rx_join, order_is_kept_around_what_cannot_be_joined) {
	Bytes bad = segment(1000, 1000, 9);
	bad[HEADERS] ^= 1;
	Bytes ndp = segment(1000, 1000, 9);
	ndp[14 + 6] = 58;
	for (const Bytes &odd : {segment(5000, 1000, 9), segment(1000, 1000, 9, ACK, 50001), segment(1000, 0, 0),
	                         segment(1000, 10, 9, ACK | FIN), segment(0, 1000, 1), bad, ndp}) {
		Joiner j(64);
		Bytes first = segment(0, 1000, 1);
		j.frame(first);
		j.frame(odd);
		rx_join_flush(j.join.get());
		EXPECT_EQ(j.out, (std::vector<Bytes>{first, odd}));
	}
}

TEST(rx_join, a_refused_write_is_counted_and_forgotten) {
	Joiner j(2);
	j.result = -1;
	j.frame(segment(0, 100, 1));
	j.frame(segment(100, 100, 2));
	EXPECT_EQ(j.join->write_errors, 1u);
	j.result = 0;
	j.frame(segment(200, 100, 3, ACK | PSH));
	EXPECT_EQ(data_of({j.out.back()}), Bytes(100, 3));
}

TEST(rx_join, turning_it_off_midway_loses_nothing) {
	Joiner j(8);
	Bytes a = segment(0, 100, 1), b = segment(100, 100, 2);
	j.frame(a);
	j.join->limit = 0;
	j.frame(b);
	EXPECT_EQ(j.out, (std::vector<Bytes>{a, b}));
}

static Bytes reply_to(const Bytes &frame) {
	Bytes ip(frame.begin() + 14, frame.end());
	std::swap_ranges(ip.begin() + 8, ip.begin() + 24, ip.begin() + 24);
	return ip;
}

TEST(host_frame, reply_goes_to_the_mac_in_the_address) {
	host_peers peers{};
	Bytes ip = reply_to(segment(0, 10, 1));
	uint8_t out[2048];
	int len = host_frame_from_ip6(&peers, ip.data(), (int) ip.size(), pc.ether_addr_octet, out, sizeof out);
	ASSERT_EQ(len, (int) ip.size() + 14);
	EXPECT_EQ(memcmp(out, &phone, 6), 0);
	EXPECT_EQ(memcmp(out + 6, &pc, 6), 0);
	EXPECT_EQ(memcmp(out + 14, ip.data(), ip.size()), 0);
	int packet_len = 0;
	EXPECT_EQ(host_frame_ip6(out, len + 4, &packet_len), out + 14); /* trailing bytes are cut */
	EXPECT_EQ(packet_len, (int) ip.size());
}

TEST(host_frame, reply_goes_to_the_mac_a_peer_really_uses) {
	host_peers peers{};
	uint8_t out[2048];
	Bytes f = segment(0, 10, 1);
	for (uint8_t last : {0x99, 0x9a}) { /* and follows it when it changes */
		f[11] = last;
		host_peers_learn(&peers, f.data(), (int) f.size());
		Bytes ip = reply_to(f);
		ASSERT_GT(host_frame_from_ip6(&peers, ip.data(), (int) ip.size(), pc.ether_addr_octet, out, sizeof out), 0);
		EXPECT_EQ(out[5], last);
	}
}

TEST(host_frame, many_odd_peers_do_not_overflow_the_table) {
	host_peers peers{};
	uint8_t out[2048];
	Bytes f = segment(0, 10, 1);
	for (int i = 0; i < 3 * HOST_PEERS_MAX; i++) {
		f[14 + 8 + 11] = 0; /* not EUI-64 */
		f[14 + 8 + 15] = f[11] = (uint8_t) i;
		host_peers_learn(&peers, f.data(), (int) f.size());
		Bytes ip = reply_to(f);
		ASSERT_GT(host_frame_from_ip6(&peers, ip.data(), (int) ip.size(), pc.ether_addr_octet, out, sizeof out), 0);
		ASSERT_EQ(out[5], (uint8_t) i);
	}
}

TEST(host_frame, multicast_and_unreachable_destinations) {
	host_peers peers{};
	uint8_t out[2048];
	Bytes ip = reply_to(segment(0, 10, 1));
	auto send = [&](int cap = 2048) {
		return host_frame_from_ip6(&peers, ip.data(), (int) ip.size(), pc.ether_addr_octet, out, cap);
	};
	EXPECT_EQ(send((int) ip.size() + 13), -1);
	const uint8_t mdns[16] = {0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
	memcpy(&ip[24], mdns, 16);
	ASSERT_GT(send(), 0);
	EXPECT_EQ(memcmp(out, "\x33\x33\0\0\0\xfb", 6), 0);
	ip[24] = 0x20; /* a global address: no AWDL peer */
	EXPECT_EQ(send(), -1);
	ip[0] = 0x45;
	EXPECT_EQ(send(), -1);
}

TEST(host_frame, malformed_frames_are_not_packets) {
	int n;
	Bytes f = segment(0, 10, 1);
	EXPECT_EQ(host_frame_ip6(f.data(), 53, &n), nullptr);
	EXPECT_EQ(host_frame_ip6(f.data(), (int) f.size() - 1, &n), nullptr); /* cut short */
	f[13] = 0;
	EXPECT_EQ(host_frame_ip6(f.data(), (int) f.size(), &n), nullptr);
}
