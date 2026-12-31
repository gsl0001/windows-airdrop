/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rx_join.h"

#include <string.h>

static void write_frame(struct rx_join *join, const uint8_t *frame, int len) {
	if (join->write(join->ctx, frame, len) < 0)
		join->write_errors++;
}

void rx_join_flush(struct rx_join *join) {
	int segments = join->held.segments;
	int len = tcp_merge_take(&join->held, join->out + HOST_FRAME_HEADER_LEN);
	if (!len)
		return;
	memcpy(join->out, join->header, HOST_FRAME_HEADER_LEN);
	if (segments > 1) {
		join->packets++;
		join->segments += segments;
	}
	write_frame(join, join->out, HOST_FRAME_HEADER_LEN + len);
}

int rx_join_poll(struct rx_join *join, uint64_t now_us) {
	if (!join->held.length)
		return 0;
	if (now_us - join->last_us < RX_JOIN_QUIET_US && now_us - join->since_us < RX_JOIN_HOLD_US)
		return 1;
	rx_join_flush(join);
	return 0;
}

void rx_join_frame(struct rx_join *join, const uint8_t *frame, int len, uint64_t now_us) {
	int packet_len;
	const uint8_t *packet = join->limit > 1 ? host_frame_ip6(frame, len, &packet_len) : NULL;
	int taken = packet && tcp_merge_offer(&join->held, packet, packet_len, (int) join->limit);
	if (!taken) {
		rx_join_flush(join);
		taken = packet && tcp_merge_offer(&join->held, packet, packet_len, (int) join->limit);
	}
	if (!taken) {
		write_frame(join, frame, len);
		return;
	}
	if (join->held.segments == 1) {
		memcpy(join->header, frame, HOST_FRAME_HEADER_LEN);
		join->since_us = now_us;
	}
	join->last_us = now_us;
	if (join->held.closed || join->held.segments >= (int) join->limit ||
	    now_us - join->since_us >= RX_JOIN_HOLD_US)
		rx_join_flush(join);
}
