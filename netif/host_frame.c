/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "host_frame.h"

#include <string.h>

#define MAC_LEN 6
#define IP6_HEADER_LEN 40
#define IP6_SRC 8
#define IP6_DST 24

static int link_local(const uint8_t *ip6) {
	static const uint8_t prefix[8] = {0xfe, 0x80};
	return !memcmp(ip6, prefix, sizeof prefix);
}

/* Inverse of awdl_rfc4291_addr(); -1 if the address is not EUI-64. */
static int eui64_mac(const uint8_t *ip6, uint8_t *mac) {
	if (ip6[11] != 0xff || ip6[12] != 0xfe)
		return -1;
	mac[0] = ip6[8] ^ 0x02;
	mac[1] = ip6[9];
	mac[2] = ip6[10];
	memcpy(mac + 3, ip6 + 13, 3);
	return 0;
}

static int find(const struct host_peers *peers, const uint8_t *ip6) {
	for (int i = 0; i < peers->count; i++)
		if (!memcmp(peers->row[i].ip6, ip6, 16))
			return i;
	return -1;
}

const uint8_t *host_frame_ip6(const uint8_t *frame, int frame_len, int *packet_len) {
	if (frame_len < HOST_FRAME_HEADER_LEN + IP6_HEADER_LEN || frame[12] != 0x86 || frame[13] != 0xdd)
		return NULL;
	const uint8_t *packet = frame + HOST_FRAME_HEADER_LEN;
	int length = IP6_HEADER_LEN + (packet[4] << 8 | packet[5]);
	if (packet[0] >> 4 != 6 || length > frame_len - HOST_FRAME_HEADER_LEN)
		return NULL;
	*packet_len = length;
	return packet;
}

void host_peers_learn(struct host_peers *peers, const uint8_t *frame, int frame_len) {
	int packet_len;
	const uint8_t *packet = host_frame_ip6(frame, frame_len, &packet_len);
	const uint8_t *mac = frame + MAC_LEN;
	if (!packet || !link_local(packet + IP6_SRC) || (mac[0] & 1))
		return;
	const uint8_t *ip6 = packet + IP6_SRC;
	int i = find(peers, ip6);
	if (i < 0) {
		uint8_t named[MAC_LEN];
		if (eui64_mac(ip6, named) == 0 && !memcmp(named, mac, MAC_LEN))
			return;
		i = peers->count < HOST_PEERS_MAX ? peers->count++ : peers->next++ % HOST_PEERS_MAX;
		memcpy(peers->row[i].ip6, ip6, 16);
	}
	memcpy(peers->row[i].mac, mac, MAC_LEN);
}

static int destination_mac(const struct host_peers *peers, const uint8_t *ip6, uint8_t *mac) {
	if (ip6[0] == 0xff) { /* RFC 2464: 33:33 and the last four address bytes */
		mac[0] = mac[1] = 0x33;
		memcpy(mac + 2, ip6 + 12, 4);
		return 0;
	}
	if (!link_local(ip6))
		return -1;
	int i = find(peers, ip6);
	if (i < 0)
		return eui64_mac(ip6, mac);
	memcpy(mac, peers->row[i].mac, MAC_LEN);
	return 0;
}

int host_frame_from_ip6(const struct host_peers *peers, const uint8_t *packet, int packet_len,
                        const uint8_t self[6], uint8_t *frame, int frame_cap) {
	if (packet_len < IP6_HEADER_LEN || packet[0] >> 4 != 6 ||
	    packet_len > frame_cap - HOST_FRAME_HEADER_LEN ||
	    destination_mac(peers, packet + IP6_DST, frame) < 0)
		return -1;
	memcpy(frame + MAC_LEN, self, MAC_LEN);
	frame[12] = 0x86;
	frame[13] = 0xdd;
	memcpy(frame + HOST_FRAME_HEADER_LEN, packet, (size_t) packet_len);
	return HOST_FRAME_HEADER_LEN + packet_len;
}
