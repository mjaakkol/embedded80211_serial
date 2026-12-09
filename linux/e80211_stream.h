/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Incremental v1 frame assembler for byte-stream transports (UART, USB CDC
 * ACM). Pure logic — no kernel or libc dependency beyond e80211_types.h —
 * so it is unit-tested in userspace (linux/tests) and shared by the kernel
 * module.
 *
 * The transport unit between the link core and the transport is one complete
 * serialized v1 frame (header || payload || optional CRC), per handoff §5.
 * UART reads and USB transfers can split a frame at any byte; this parser
 * reassembles boundaries and never needs a re-feed. It does NOT validate
 * sequence, ACK, or CRC — the link core does that on the delivered frame.
 * An over-long length declaration means the stream is desynchronized (V1 has
 * no sync delimiter): the parser latches ERROR and the link engine must
 * quiesce and re-handshake, then call e80211_stream_reset().
 */
#ifndef E80211_STREAM_H
#define E80211_STREAM_H

#include "e80211_link.h"

enum e80211_stream_state {
	E80211_STREAM_TYPE = 0,
	E80211_STREAM_SEQ,
	E80211_STREAM_LEN_HI,
	E80211_STREAM_LEN_LO,
	E80211_STREAM_BODY,
	E80211_STREAM_ERROR	/* desynchronized; awaiting link resync */
};

struct e80211_stream {
	enum e80211_stream_state state;
	u8			 hdr_wire[E80211_HEADER_LEN];
	struct e80211_header	 hdr;	/* valid once LEN_LO completes */
	size_t			 body_need;	/* payload + (crc ? 4 : 0) */
	size_t			 body_got;
	u64			 frames;		/* complete frames delivered */
	u64			 oversize;		/* length > max latched ERROR */
};

/* Delivered-frame callback: `frame` is the complete serialized frame
 * (header||payload||crc), `len` its length, `hdr` the decoded header.
 * Return 0 to accept; the link core/transport own backpressure policy. */
typedef int (*e80211_frame_cb)(const struct e80211_header *hdr,
			       const u8 *frame, size_t len, void *user);

void e80211_stream_init(struct e80211_stream *s);

/* Return the parser to the frame-start state after a link resync. */
void e80211_stream_reset(struct e80211_stream *s);

/* Feed `len` bytes; emit each complete frame via `cb` into `frame_buf`
 * (>= E80211_MAX_FRAME). Consumes all input (incremental; never re-feeds).
 * Returns the number of input bytes consumed (== len). */
size_t e80211_stream_feed(struct e80211_stream *s, const u8 *data, size_t len,
			  e80211_frame_cb cb, void *user,
			  u8 *frame_buf, size_t frame_cap);

#endif /* E80211_STREAM_H */