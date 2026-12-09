/* SPDX-License-Identifier: GPL-2.0 */
/*
 * embedded80211 transport abstraction (handoff §5).
 *
 * The unit between the link core (e80211_bus.c) and the transport is one
 * complete serialized v1 frame (header || payload || optional CRC). The link
 * core owns header validation, sequence allocation, ACKs, retries and port
 * dispatch; the transport owns putting frames on the wire and delivering
 * received frames.
 *
 * Byte-stream transports (physical UART, USB CDC ACM) run the incremental
 * stream assembler (e80211_stream.c) internally to reassemble frames from
 * arbitrary byte splits before delivering them via sink->rx_frame.
 * Host-transaction transports (SDIO, SPI) obtain complete frames from their
 * transfers and strip their own bus padding. The same link core and port code
 * run above all four; there are no transport-type branches above this layer.
 */
#ifndef E80211_TRANSPORT_H
#define E80211_TRANSPORT_H

#include "e80211_types.h"

struct e80211_bus;
struct e80211_transport;
struct e80211_transport_ops;

/* Transport -> link-core callbacks (the "sink"). */
struct e80211_sink {
	/* One complete frame received; `frame` is valid only for the call
	 * (copy if retained). Return 0 to accept, or -EAGAIN for
	 * backpressure — the transport retains the frame and calls
	 * resume_rx when the consumer is ready. */
	int  (*rx_frame)(struct e80211_bus *bus, const u8 *frame, size_t len);
	/* Backpressure relieved; the transport may deliver again. */
	void (*resume_rx)(struct e80211_bus *bus);
	/* Fatal, unrecoverable transport failure — signalled once. */
	void (*link_down)(struct e80211_bus *bus, int cause);
};

struct e80211_transport {
	const struct e80211_transport_ops *ops;
	void	*priv;
	size_t	max_frame;		/* max protocol frame (4104) */
	size_t	max_transaction;	/* max single bus transaction */
};

struct e80211_transport_ops {
	const char *name;
	/* Initialize and install the sink before enabling input; unwind any
	 * partial probe on failure. */
	int  (*start)(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink);
	/* Tear down: gate submissions, wake waiters, cancel I/O and timers,
	 * drain callbacks, release claims, free in reverse order. Late
	 * completions from a former attachment must not touch the next one. */
	int  (*stop)(struct e80211_transport *t);
	/* Send one complete serialized frame. `deadline_ms` is an absolute
	 * monotonic (CLOCK_BOOTTIME) deadline. Return 0 once the full frame
	 * has completed its local transfer; -EAGAIN for retryable
	 * backpressure (zero bytes consumed — the caller resends); another
	 * negative on unrecoverable error (fails the session). Short serial
	 * writes resume from the saved offset inside the transport. */
	int  (*send_frame)(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms);
};

#endif /* E80211_TRANSPORT_H */