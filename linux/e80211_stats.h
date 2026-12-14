/* SPDX-License-Identifier: GPL-2.0 */
/*
 * embedded80211 M6 diagnostics — module-wide link-engine counters.
 *
 * Exposed read-only at /sys/kernel/debug/e80211_stats. Sanitized by design:
 * wire-protocol statistics only — never SSIDs, BSSIDs, addresses or payload
 * content. One device per host is the product case; with several buses the
 * counters aggregate and the link-state line reflects the most recent
 * transition (a diagnostics snapshot — benign races are acceptable).
 */
#ifndef E80211_STATS_H
#define E80211_STATS_H

#include <linux/atomic.h>
#include <linux/types.h>

struct e80211_stats {
	/* RX (device -> host). */
	atomic_t	rx_frames;	/* data frames received (delivered) */
	atomic_t	rx_acks;		/* zero-length ACKs received */
	atomic_t	rx_drops;	/* validation / CRC failures dropped */
	/* TX (host -> device): every frame — requests, data, ACKs,
	 * handshake queries. */
	atomic_t	tx_frames;
	/* Link recovery. */
	atomic_t	tx_retries;	/* OUT_OF_BUFFERS same-seq resends */
	atomic_t	resyncs;	/* INCORRECT_SEQ / LENGTH_TOO_LONG re-handshakes */
	/* bus_request outcomes. */
	atomic_t	req_ok;
	atomic_t	req_timeout;
	atomic_t	req_ebusy;	/* OUT_OF_BUFFERS retry budget exhausted */
	atomic_t	req_clobber;	/* OUT_OF_BUFFERS: slot stolen during backoff */
	atomic_t	req_seq_err;	/* seq/length error persisting after resync */
	/* Link transitions (up and down). */
	atomic_t	link_events;
	/* Most recent link state snapshot (diagnostics only). */
	bool		link_up;
	u8		proto_ver;
	u16		supported_mask;
	u8		next_seq;
};

extern struct e80211_stats e80211_stats;

/* Create / remove the debugfs node (module init / exit). */
void e80211_stats_init(void);
void e80211_stats_exit(void);

#endif /* E80211_STATS_H */