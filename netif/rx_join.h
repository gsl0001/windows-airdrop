/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Holds received TCP segments briefly and hands Windows one large packet instead
 * of many, so it answers with fewer ACKs. Needs a writer that accepts frames
 * larger than the MTU: Wintun does, TAP-Windows6 does not. */
#ifndef RX_JOIN_H
#define RX_JOIN_H

#include <stdint.h>
#include "host_frame.h"
#include "tcp_merge.h"

#ifdef __cplusplus
extern "C" {
#endif

/* winawdl's values: deliver after this long without another segment, and never
 * hold data longer than the second. */
#define RX_JOIN_QUIET_US 400
#define RX_JOIN_HOLD_US 3000

struct rx_join {
	/* Returns 0, or -1 if the frame was not accepted. */
	int (*write)(void *ctx, const uint8_t *frame, int len);
	void *ctx;
	unsigned limit; /* most segments per packet; 0 or 1 passes every frame straight through */
	unsigned write_errors;
	unsigned packets, segments; /* joined packets written, and the segments in them */
	uint64_t since_us, last_us;
	struct tcp_merge held;
	uint8_t header[HOST_FRAME_HEADER_LEN];
	uint8_t out[HOST_FRAME_HEADER_LEN + TCP_MERGE_MAX_PACKET];
};

/* Takes one Ethernet frame. Order is kept: whatever cannot be joined goes out
 * after the held data. */
void rx_join_frame(struct rx_join *join, const uint8_t *frame, int len, uint64_t now_us);

/* Writes held data that has waited long enough. Returns 1 while some is still held. */
int rx_join_poll(struct rx_join *join, uint64_t now_us);

void rx_join_flush(struct rx_join *join);

#ifdef __cplusplus
}
#endif

#endif
