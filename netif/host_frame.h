/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Ethernet frames, which OWL speaks, to and from the bare IPv6 packets a Wintun
 * adapter carries. After winawdl's awdl/win/host_frame.c (raph559/winawdl). */
#ifndef HOST_FRAME_H
#define HOST_FRAME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_FRAME_HEADER_LEN 14
#define HOST_PEERS_MAX 32

/* MACs of peers whose link-local address does not name the MAC they send from.
 * Without an entry the MAC comes from the address (RFC 4291 modified EUI-64). */
struct host_peers {
	struct {
		uint8_t ip6[16];
		uint8_t mac[6];
	} row[HOST_PEERS_MAX];
	int count, next;
};

/* The IPv6 packet inside a frame, without any trailing bytes, or NULL if the
 * frame is not a whole IPv6 packet. */
const uint8_t *host_frame_ip6(const uint8_t *frame, int frame_len, int *packet_len);

/* Remembers the MAC a received frame's link-local source really uses. */
void host_peers_learn(struct host_peers *peers, const uint8_t *frame, int frame_len);

/* Writes the Ethernet frame for a packet Windows sent. Returns its length, or
 * -1 for a packet that is not IPv6, does not fit, or names no AWDL peer. */
int host_frame_from_ip6(const struct host_peers *peers, const uint8_t *packet, int packet_len,
                        const uint8_t self[6], uint8_t *frame, int frame_cap);

#ifdef __cplusplus
}
#endif

#endif
