#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi.h>

#include "wifi_data.h"
#include "thread_priorities.h"

#include <embedded80211/multiplexer.h>
#include <embedded80211/serial.h>

#include "datapath_trace.h"


LOG_MODULE_REGISTER(wifi_data, LOG_LEVEL_INF);

#define WIFI_MGMT_EVENTS (NET_EVENT_WIFI_CONNECT_RESULT |		\
				NET_EVENT_WIFI_DISCONNECT_RESULT | \
                NET_EVENT_WIFI_AP_STA_DISCONNECTED | \
                NET_EVENT_WIFI_AP_STA_CONNECTED | \
            	NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE)

static struct net_if *wifi_iface;
static struct net_if_dev *wifi_dev;

static struct net_mgmt_event_callback wifi_mgmt_cb;

static size_t message_length;
static uint8_t wifi_data_tx_buffer[1600];

/*
 * RX forwarding to the host.
 *
 * The device runs without an IP stack (NET_IPV4/UDP/TCP/DHCPV4 are all
 * disabled); every L2 frame received on the radio belongs to the host.
 * The nrf_wifi driver delivers RX frames straight into the local net
 * stack (net_recv_data), where the local stack would drop them.
 *
 * Interception is an L2 receive tap installed on the Wi-Fi interface's
 * L2 layer (wifi_rx_tap_install()). The tap runs in the net_tc RX
 * thread, before any L2 processing:
 *
 *   - Host-bound frames (filter rules in wifi_rx_tap_consume(), unchanged
 *     from the old AF_PACKET socket design) are consumed: the tap takes
 *     a net_pkt reference, queues the frame on wifi_rx_fwd_q, and
 *     returns NET_DROP so the stack releases its reference. The frame
 *     never reaches ethernet_recv(), which would only drop it (no IP
 *     stack) -- and because the queue carries the original frame, no
 *     per-frame clone, data copy, or extra net_pkt allocation is needed.
 *
 *   - Everything else (EAPOL, multicast, non-ARP/IP broadcast, carrier
 *     off, runt/oversized frames) is passed to the original L2 recv
 *     hook, exactly as before.
 *
 * The forwarding thread drains wifi_rx_fwd_q, copies each frame into
 * wifi_rx_fwd_buffer, and sends it over the bus as a WIFI_DATA frame.
 * serial_mux_send() can block (CDC-ACM TX ring backpressure, ADR 0011),
 * so the blocking part stays in this thread; the tap itself never blocks.
 *
 * Why not the AF_PACKET socket (the previous design): the socket path
 * cloned every frame (net_pkt_clone(): a full data copy plus a net_pkt
 * allocation from the same pool, bounded by
 * CONFIG_NET_CONN_PACKET_CLONE_TIMEOUT), walked the connection list
 * under a mutex, took the context lock and a semaphore, and paid
 * fdtable/syscall/k_poll cost per recv() -- four full-frame copies per
 * RX frame end to end. The 32 KiB SO_RCVBUF that design set (ADR 0013)
 * was inert: packet sockets queue net_pkt references with no
 * receive-buffer accounting. See ADR 0020.
 */

#define WIFI_RX_FWD_STACK_SIZE 2048
#define WIFI_RX_FWD_BUF_SIZE 1600

static K_THREAD_STACK_DEFINE(wifi_rx_fwd_stack, WIFI_RX_FWD_STACK_SIZE);
static struct k_thread wifi_rx_fwd_thread;
static uint8_t wifi_rx_fwd_buffer[WIFI_RX_FWD_BUF_SIZE];

/* Consumed RX frames awaiting forwarding (net_pkt references). */
static struct k_fifo wifi_rx_fwd_q;

/* Original L2 recv hook, saved when the tap is installed. */
static enum net_verdict (*wifi_rx_orig_recv)(struct net_if *iface,
					     struct net_pkt *pkt);

/*
 * Decide whether a frame received on wifi_iface belongs to the host
 * and, if so, consume it (queue it for forwarding). Returns true when
 * the caller must NOT pass the frame to the original L2 recv hook.
 *
 * Runs in the net_tc RX thread; must not block.
 */
static bool wifi_rx_tap_consume(struct net_pkt *pkt)
{
	size_t len = net_pkt_get_len(pkt);

	if (len < sizeof(struct net_eth_hdr) ||
	    len > sizeof(wifi_rx_fwd_buffer)) {
		/* Runt or oversized: nothing the host can use; let the
		 * stack drop it as before. Oversized cannot happen with
		 * the 1500-byte Wi-Fi MTU; the old socket design would
		 * have silently truncated such a frame to the buffer
		 * size instead of dropping it.
		 */
		return false;
	}

	dp_count(DP_EV_RXF_RECV);

	/*
	 * Only forward frames once associated. When the carrier is off
	 * the FMAC still delivers beacons and probe responses, which
	 * would otherwise flood the host's small RX net_buf pool. The
	 * host only needs data-path frames, which exist only after
	 * association.
	 */
	if (!net_if_is_carrier_ok(wifi_iface)) {
		dp_count(DP_EV_RXF_DROP_NOCAR);
		return false;
	}

	struct net_eth_hdr *eth = NET_ETH_HDR(pkt);
	uint16_t ethertype = net_ntohs(eth->type);

	/*
	 * Filter frames for the host:
	 * - EAPOL (0x888E): wpa_supp needs them locally; do not forward.
	 * - Multicast (SSDP/mDNS/IGMP — e.g. periodic Sonos UpNP
	 *   notifications): the host consumes none of it, and the large
	 *   periodic bursts overflow the device CDC-ACM TX ring under
	 *   load, corrupting the bus stream (ADR 0012). Do not forward.
	 * - Broadcast non-ARP/IP: beacons, DTIM, etc. — the host does
	 *   not need them and they flood the host's small net_buf pool.
	 *   Forward only unicast frames and broadcast ARP/IP (DHCP
	 *   offers are IP).
	 */
	if (ethertype == NET_ETH_PTYPE_EAPOL) {
		dp_count(DP_EV_RXF_DROP_EAPOL);
		return false;
	}

	if ((eth->dst.addr[0] & 0x01U) &&
	    !net_eth_is_addr_broadcast(&eth->dst)) {
		dp_count(DP_EV_RXF_DROP_MCAST);
		return false;
	}

	if (net_eth_is_addr_broadcast(&eth->dst) &&
	    ethertype != NET_ETH_PTYPE_ARP &&
	    ethertype != NET_ETH_PTYPE_IP) {
		dp_count(DP_EV_RXF_DROP_BCAST);
		return false;
	}

	dp_count_bytes(DP_B_RXF, (uint64_t)len);

	net_pkt_ref(pkt);
	k_fifo_put(&wifi_rx_fwd_q, pkt);
	return true;
}

static enum net_verdict wifi_rx_tap_recv(struct net_if *iface,
					 struct net_pkt *pkt)
{
	if (iface == wifi_iface && wifi_rx_tap_consume(pkt)) {
		/*
		 * Consumed: NET_DROP makes the stack release its
		 * reference (processing_data() unrefs on NET_DROP);
		 * the tap's own reference keeps the frame alive until
		 * the forwarding thread has copied it out.
		 */
		return NET_DROP;
	}

	return wifi_rx_orig_recv(iface, pkt);
}

static void wifi_rx_forward_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		struct net_pkt *pkt = k_fifo_get(&wifi_rx_fwd_q, K_FOREVER);
		size_t len = net_pkt_get_len(pkt);

		if (len == 0 || len > sizeof(wifi_rx_fwd_buffer)) {
			/* Queue invariant violated (the tap bounds-checks
			 * lengths); drop rather than overflow the buffer.
			 */
			LOG_WRN("wifi rx: dropping unexpected %zu-byte frame",
				len);
			net_pkt_unref(pkt);
			continue;
		}

		if (net_pkt_read(pkt, wifi_rx_fwd_buffer, len)) {
			LOG_WRN("wifi rx: frame read failed");
			net_pkt_unref(pkt);
			continue;
		}

		/* Release the net_pkt back to the pool before the bus
		 * write: serial_mux_send() can block for up to
		 * SERIAL_TX_TIMEOUT_MS while the CDC-ACM TX ring drains,
		 * and a queued frame must not hold a pool slot that long.
		 */
		net_pkt_unref(pkt);

		struct dp_region_cookie dp_cookie;

		dp_region_begin(&dp_cookie);
		int rc = serial_mux_send(SERIAL_TYPE_WIFI_DATA,
					 wifi_rx_fwd_buffer, len);
		dp_region_end(DP_R_RXF_SEND, &dp_cookie);

		if (rc < 0) {
			dp_count(DP_EV_RXF_SEND_FAIL);
			LOG_WRN("wifi rx: host forward failed: %d", rc);
		} else {
			dp_count(DP_EV_RXF_SENT);
		}
	}
}

static void wifi_rx_forward_start(void)
{
	k_fifo_init(&wifi_rx_fwd_q);

	k_thread_create(&wifi_rx_fwd_thread, wifi_rx_fwd_stack,
			WIFI_RX_FWD_STACK_SIZE,
			(k_thread_entry_t)wifi_rx_forward_thread_fn,
			NULL, NULL, NULL, WIFI_DATA_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&wifi_rx_fwd_thread, "wifi_rx_fwd");
}

/*
 * Install the RX tap on the Wi-Fi interface's L2 receive hook.
 *
 * The L2 pointer itself (net_if_dev.l2) is const and fixed at interface
 * registration (NET_IF_INIT); swapping it would also break every
 * net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) identity check in the
 * stack (net_if_is_wifi(), net_if_get_first_by_type(), ...). Instead the
 * recv member of the registered L2 struct is patched in place: the
 * struct lives in RAM (net_l2_area section, load-once from flash at
 * boot -- verified in the link map), the write happens once at init
 * before RX flows, and the identity of the L2 object is preserved, so
 * all stack checks keep working. The wrapper only replaces recv();
 * send(), enable(), get_flags() and alloc() stay the stack's own.
 */
static bool wifi_rx_tap_install(void)
{
	struct net_l2 *l2 = (struct net_l2 *)net_if_l2(wifi_iface);

	if (l2 == NULL || l2->recv == NULL) {
		LOG_ERR("wifi rx: interface has no L2 recv hook");
		return false;
	}

	wifi_rx_orig_recv = l2->recv;
	l2->recv = wifi_rx_tap_recv;

	LOG_DBG("wifi rx: L2 tap installed on iface %d",
		net_if_get_by_iface(wifi_iface));
	return true;
}

static void wifi_mgmt_event_handler(struct net_mgmt_event_callback *cb,
				     uint64_t mgmt_event, struct net_if *iface)
{
	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT:
		// Open data gates
		break;
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		// Stop data transmission
		break;
    case NET_EVENT_WIFI_AP_STA_DISCONNECTED:
        LOG_DBG("A station disconnected from the AP");
        break;
    case NET_EVENT_WIFI_AP_STA_CONNECTED:
        LOG_DBG("A station connected to the AP");
        break;
    case NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE:
        LOG_DBG("Wi-Fi disconnect command completed");
        // Handle disconnect completion, e.g., reset state or notify user
        break;
	default:
        LOG_WRN("Unhandled Wi-Fi management event: %llu", mgmt_event);
		break;
	}
}

static void wifi_iface_enumeration_cb(struct net_if *iface, void *user_data)
{
    if (net_if_is_wifi(iface)) {
        LOG_DBG("Found Wi-Fi interface: %p", iface);
        // store only the first one - implement later how to narrow is down to a specific device.
        // multi-device support comes even later.

        if (wifi_dev == NULL) {
            wifi_iface = iface;
            wifi_dev = iface->if_dev;
            LOG_DBG("Storing Wi-Fi device: %p", wifi_dev);

            /* Register link layer status callback for this interface */
            net_mgmt_init_event_callback(&wifi_mgmt_cb, wifi_mgmt_event_handler, WIFI_MGMT_EVENTS);
        	net_mgmt_add_event_callback(&wifi_mgmt_cb);
        } else {
            LOG_WRN("Multiple Wi-Fi interfaces found, only the first will be used.");
        }
    }
}

bool wifi_data_acquire_buffer(uint8_t **data, size_t len)
{
    // Check if the ring buffer has enough space
    if (len > (sizeof(wifi_data_tx_buffer) - message_length)) {
        LOG_WRN("Not enough space in buffer for %zu bytes, Abort", len);
        // TODO: This is severe error condition and should happen. Reseting things would be an appropriate action.
        return false;
    }
    *data = &wifi_data_tx_buffer[message_length];
    return true; // Indicate that the buffer is available
}


void wifi_data_commit_data(size_t len)
{
    message_length += len; // Update the total message length
}

void wifi_data_message_abort(void)
{
    /* The serial layer abandoned an in-progress frame after committing
     * bytes (seq mismatch / CRC failure / buffer exhaustion / read
     * error): drop the partial length so the next frame starts at
     * offset 0 — otherwise the stale offset eventually exceeds the
     * buffer capacity and acquire_buffer() fails forever. */
    message_length = 0;
}

void wifi_data_message_complete(size_t len)
{
    ARG_UNUSED(len);

    struct net_if *iface = wifi_iface;
    if (iface == NULL) {
        LOG_ERR("No Wi-Fi interface for TX");
        message_length = 0;
        return;
    }

    if (message_length < 14) {
        LOG_ERR("Frame too short (%zu bytes), need >= 14 for Ethernet header",
                message_length);
        message_length = 0;
        return;
    }
    
    
    /*
    12/13/26: This padding should not be needed as WiFi doesn't have the same minimum frame size as Ethernet. However, the host's AF_PACKET socket expects a minimum of 64 bytes (Ethernet minimum frame size excluding FCS). Therefore, we pad short frames to meet this requirement before sending them to the host.

    Pad short frames to the 64-byte Ethernet minimum (excluding FCS). 
    
    if (message_length < 64) {
        memset(&wifi_data_tx_buffer[message_length], 0, 64 - message_length);
        message_length = 64;
    }
    */

    /* K_NO_WAIT: a K_FOREVER alloc here blocks the serial RX thread
     * permanently when the Wi-Fi TX path backs up (air congestion under
     * load), wedging the whole link. Fail fast and drop the frame
     * instead; the host's transport retransmits. */
    struct net_pkt *pkt = net_pkt_alloc_with_buffer(iface, message_length - 14,
                                                    AF_UNSPEC, 0, K_NO_WAIT);
    if (pkt == NULL) {
        dp_count(DP_EV_TXF_ALLOC_FAIL);
        LOG_ERR("Failed to alloc pkt buffer of size %zu", message_length);
        message_length = 0;
        return;
    }

    /* Extract ethertype from the frame header (bytes 12-13, big-endian). */
    uint16_t ethertype = (uint16_t)((wifi_data_tx_buffer[12] << 8) |
                                    wifi_data_tx_buffer[13]);
    net_pkt_set_ll_proto_type(pkt, ethertype);

    /*
     * The host frame carries its own Ethernet header. ethernet_send()
     * prepends a header built from the packet's link addresses, so hand
     * the L2 only the payload and set dst/src from the host frame: the
     * frame then goes out byte-identical to what the host sent.
     */
    net_linkaddr_set(net_pkt_lladdr_dst(pkt), wifi_data_tx_buffer,
		     sizeof(struct net_eth_addr));
    net_linkaddr_set(net_pkt_lladdr_src(pkt), &wifi_data_tx_buffer[6],
		     sizeof(struct net_eth_addr));

    if (net_pkt_write(pkt, &wifi_data_tx_buffer[14], message_length - 14) < 0) {
        LOG_ERR("Failed to write Wi-Fi data packet");
        net_pkt_unref(pkt);
        message_length = 0;
        return;
    }

    message_length = 0;

    net_pkt_cursor_init(pkt);

    /* Send directly to the L2 driver, bypassing the network stack TX queue.
     * This ensures the packet length is preserved end-to-end.
     */
    const struct net_l2 *l2 = net_if_l2(iface);
    if (l2 == NULL || l2->send == NULL) {
        LOG_ERR("wifi_data: no L2 send for iface");
        net_pkt_unref(pkt);
        return;
    }

    int rc = l2->send(iface, pkt);

    if (rc < 0) {
        dp_count(DP_EV_TXF_L2_FAIL);
        LOG_ERR("wifi_data: l2->send failed: %d", rc);
    }
    /* Driver does not take ownership of net_pkt; caller always frees. */
    net_pkt_unref(pkt);
}


static int init_wifi_data(void)
{
	net_if_foreach(wifi_iface_enumeration_cb, NULL);

	if (wifi_iface == NULL) {
		LOG_ERR("wifi rx: no Wi-Fi interface, forwarding not started");
		return 0;
	}

	if (!wifi_rx_tap_install()) {
		LOG_ERR("wifi rx: L2 tap install failed, RX not forwarded");
		return 0;
	}

	wifi_rx_forward_start();
	return 0;
}

SYS_INIT(init_wifi_data, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);