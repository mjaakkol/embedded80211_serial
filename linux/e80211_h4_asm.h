/* SPDX-License-Identifier: GPL-2.0 */
/*
 * H4 (HCI serial) packet assembler for the embedded80211 HCI port.
 *
 * The tty write path receives arbitrary byte chunks (partial H4 packets,
 * several packets per write, a packet split across writes). This reassembles
 * exactly one H4 packet per emitted link frame, for the two packet types the
 * firmware accepts from the host (bt_proxy.c rejects everything else):
 *
 *   CMD (0x01): type | opcode(2 LE) | plen(1) | params     -> 4 + plen bytes
 *   ACL (0x02): type | handle/flags(2 LE) | dlen(2 LE) | payload -> 5 + dlen
 *
 * A packet larger than E80211_H4_MAX_PKT could never be delivered (the
 * firmware's bt_proxy buffer is 512 bytes and answers over-long host frames
 * with OUT_OF_BUFFERS), so it is rejected here and the accumulator resets —
 * the caller must resynchronise, same policy as the stream assembler on
 * desync.
 *
 * Pure logic (no kernel dependencies): shared by the kernel module and the
 * userspace test harness (tests/test_h4.c).
 */
#ifndef E80211_H4_ASM_H
#define E80211_H4_ASM_H

#include "e80211_types.h"

/* Firmware host->device HCI frame cap (bt_proxy.c BT_PROXY_BUFFER_SIZE). */
#define E80211_H4_MAX_PKT 512

#define E80211_H4_CMD 0x01
#define E80211_H4_ACL 0x02

struct e80211_h4_asm {
	u8	buf[E80211_H4_MAX_PKT];
	size_t len;	/* bytes accumulated for the current packet */
	size_t total;	/* 0 until the header is complete; then full size */
};

void e80211_h4_asm_reset(struct e80211_h4_asm *a);

/*
 * Feed `len` bytes; invoke cb(pkt, pkt_len, user) for every complete H4
 * packet. Returns 0 when all bytes were consumed (packets emitted and/or
 * held in the accumulator). Returns negative on malformed input: -EINVAL
 * (type byte the host may not send), -EMSGSIZE (declared packet exceeds
 * E80211_H4_MAX_PKT). Both error paths reset the accumulator.
 */
int e80211_h4_asm_feed(struct e80211_h4_asm *a, const u8 *data, size_t len,
		       void (*cb)(const u8 *pkt, size_t pkt_len, void *user),
		       void *user);

#endif /* E80211_H4_ASM_H */
