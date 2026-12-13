#ifndef _THREAD_PRIORITIES_H_
#define _THREAD_PRIORITIES_H_

#include <zephyr/kernel.h>

/*
 * Device-side thread priorities for the link-protocol threads.
 *
 * Zephyr schedules by numeric priority: the lower value runs first.
 * Preemptive priorities are 0 .. CONFIG_NUM_PREEMPT_PRIORITIES-1;
 * cooperative threads (negative) always outrun every preemptive thread.
 *
 * Split: the data path (moving frames between the radio and the host) runs
 * ahead of the control plane (host-driven management request/response
 * handlers).
 *
 * Air RX frames are time critical — the host's RX net_buf pool and the
 * CDC-ACM TX ring back up within milliseconds — while management requests
 * are host driven and may wait for the data path to drain. One step of
 * separation means a scan/connect/EAPOL burst can never delay frame
 * forwarding to the host.
 *
 * Two threads deliberately stay with the data path instead of dropping to
 * the control-plane priority:
 *
 *  - the serial bus RX thread. serial_data_tx() busy-waits with
 *    k_busy_wait() — no yield — while the CDC-ACM TX ring is full, for up
 *    to SERIAL_TX_TIMEOUT_MS. A forwarding thread that strictly outranked
 *    the bus RX thread would starve host commands and ACKs for that whole
 *    window; at equal priority the kernel timeslices them
 *    (CONFIG_TIMESLICE_SIZE).
 *
 *  - the Bluetooth HCI egress thread. It is the controller -> host data
 *    path (events, ACL data, command completions), not a management
 *    handler; below the Wi-Fi data path it would stall HCI completions
 *    whenever the Wi-Fi path saturates the egress.
 *
 * The ordering is asserted at compile time so a later edit cannot invert it
 * silently.
 */

/* --- Data path --- */

/* Wi-Fi data: radio RX -> AF_PACKET socket -> host forwarding thread. */
#define WIFI_DATA_THREAD_PRIORITY K_PRIO_PREEMPT(7)

/* Serial bus RX: transport ingress for every traffic type. */
#define SERIAL_RX_THREAD_PRIORITY K_PRIO_PREEMPT(7)

/* Bluetooth HCI egress: controller -> host events, ACL data, completions. */
#define BT_HCI_EVENT_TX_THREAD_PRIORITY K_PRIO_PREEMPT(7)

/* --- Control plane: host-driven management handlers --- */

/* Wi-Fi management proxy: host requests plus Wi-Fi event reports. */
#define WIFI_MGMT_THREAD_PRIORITY K_PRIO_PREEMPT(8)

/* net_if management proxy: interface enumeration and configuration. */
#define NET_IF_MGMT_THREAD_PRIORITY K_PRIO_PREEMPT(8)

/* The data path must preempt every control-plane handler. */
_Static_assert(WIFI_DATA_THREAD_PRIORITY < WIFI_MGMT_THREAD_PRIORITY,
	       "Wi-Fi data thread must have a higher priority than the Wi-Fi management thread");
_Static_assert(WIFI_DATA_THREAD_PRIORITY < NET_IF_MGMT_THREAD_PRIORITY,
	       "Wi-Fi data thread must have a higher priority than the net_if management thread");

/* The bus RX thread must not be outranked by the data path: both share the
 * serial TX mutex and the busy-wait window described above. */
_Static_assert(SERIAL_RX_THREAD_PRIORITY >= WIFI_DATA_THREAD_PRIORITY,
	       "Serial bus RX thread must not be outranked by the Wi-Fi data thread");

#endif /* _THREAD_PRIORITIES_H_ */