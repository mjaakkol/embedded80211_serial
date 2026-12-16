#ifndef _DATAPATH_TRACE_H_
#define _DATAPATH_TRACE_H_

#include <zephyr/kernel.h>
#include <zephyr/types.h>

#include <embedded80211/serial.h>

/*
 * Datapath performance tracing (CONFIG_EMBEDDED80211_DATAPATH_TRACE).
 *
 * Lightweight, Kconfig-gated instrumentation of the device-side Wi-Fi data
 * path. When disabled, every hook below compiles to nothing (zero overhead,
 * no code). When enabled, per-stage event counters, byte counts, and cycle
 * timings are accumulated, and a summary is logged to the console every
 * CONFIG_EMBEDDED80211_DATAPATH_TRACE_INTERVAL_S seconds.
 *
 * Stages (data flow):
 *
 *   RX (air -> host):  nrf_wifi -> L2 RX tap (wifi_data.c)
 *                       [tap: filter, queue; rx thread: DP_R_RXF_SEND]
 *                       -> multiplexer -> CDC TX ring -> host
 *   TX (host -> air):  host -> CDC RX ring
 *                       [serial.c rx thread: parse, DP_R_LRX_DISPATCH]
 *                       -> wifi_data_message_complete -> L2 -> nrf_wifi
 *
 * DP_R_LTX_WRITE (serial_data_tx) is nested inside DP_R_RXF_SEND for RX
 * egress and inside DP_R_LTX_ACK for acknowledgements; the region totals
 * overlap by design (each answers a different question).
 *
 * Thread safety: hook writers run only in thread context (Wi-Fi RX tap on
 * the net_tc RX thread, Wi-Fi RX forward thread, serial RX thread,
 * net-mgmt thread). The dump thread snapshots all
 * counters under k_sched_lock(), which excludes every thread writer. Do not
 * call the hooks from an ISR that can interrupt another hook mid-update.
 */

/* Per-traffic-type dispatch slots (SerialType is a 4-bit wire field). */
#define DP_TYPE_SLOTS SERIAL_TYPE_UNKNOWN

enum dp_event {
	DP_EV_RXF_RECV,        /* L2 frame offered to the RX tap (host-bound candidate) */
	DP_EV_RXF_DROP_EAPOL,  /* filtered: EAPOL (wpa_supplicant needs it locally) */
	DP_EV_RXF_DROP_MCAST,  /* filtered: multicast */
	DP_EV_RXF_DROP_BCAST,  /* filtered: broadcast non-ARP/IP */
	DP_EV_RXF_DROP_NOCAR,  /* filtered: carrier off (not associated) */
	DP_EV_RXF_SENT,        /* RX frame handed to the multiplexer successfully */
	DP_EV_RXF_SEND_FAIL,   /* serial_mux_send error on the RX forward path */
	DP_EV_LRX_SLEEP,       /* link RX thread hit an empty FIFO (1 ms sleep) */
	DP_EV_LRX_CRC_ERR,     /* CRC32C trailer mismatch on a host frame */
	DP_EV_LRX_SEQ_ERR,     /* sequence number mismatch on a host frame */
	DP_EV_LRX_BUF_FAIL,    /* client buffer acquisition failed */
	DP_EV_LRX_BADTYPE,     /* frame dropped: unregistered traffic type */
	DP_EV_LTX_ACK,         /* ACK frame sent towards the host */
	DP_EV_TXF_ALLOC_FAIL,  /* net_pkt alloc failure on the TX-to-radio path */
	DP_EV_TXF_L2_FAIL,     /* L2 send failure on the TX-to-radio path */
	DP_EV_COUNT
};

enum dp_bytes {
	DP_B_RXF, /* bytes forwarded towards the host (Wi-Fi RX path) */
	DP_B_LRX, /* bytes read from the host (link RX: header + payload) */
	DP_B_LTX, /* bytes written towards the host (link TX, incl. ACKs) */
	DP_B_COUNT
};

enum dp_region {
	DP_R_RXF_SEND,     /* serial_mux_send: one RX frame -> TX ring accepted */
	DP_R_LRX_DISPATCH, /* proxy message_complete: one host frame -> L2 submit */
	DP_R_LTX_WRITE,    /* serial_data_tx: one egress write chunk (per frame:
			    * header + payload + CRC are separate chunks) */
	DP_R_LTX_ACK,      /* send_ack: one ACK frame (both writes combined) */
	DP_R_COUNT
};

struct dp_region_cookie {
	uint32_t start; /* k_cycle_get_32() at region begin */
};

#if defined(CONFIG_EMBEDDED80211_DATAPATH_TRACE)

void dp_count(enum dp_event ev);
void dp_count_bytes(enum dp_bytes b, uint64_t n);
void dp_count_type(uint8_t type);
void dp_region_begin(struct dp_region_cookie *cookie);
void dp_region_end(enum dp_region region, const struct dp_region_cookie *cookie);

#else /* !CONFIG_EMBEDDED80211_DATAPATH_TRACE */

static inline void dp_count(enum dp_event ev)
{
	ARG_UNUSED(ev);
}

static inline void dp_count_bytes(enum dp_bytes b, uint64_t n)
{
	ARG_UNUSED(b);
	ARG_UNUSED(n);
}

static inline void dp_count_type(uint8_t type)
{
	ARG_UNUSED(type);
}

static inline void dp_region_begin(struct dp_region_cookie *cookie)
{
	cookie->start = 0;
}

static inline void dp_region_end(enum dp_region region,
				 const struct dp_region_cookie *cookie)
{
	ARG_UNUSED(region);
	ARG_UNUSED(cookie);
}

#endif /* CONFIG_EMBEDDED80211_DATAPATH_TRACE */

#endif /* _DATAPATH_TRACE_H_ */