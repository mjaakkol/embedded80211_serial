#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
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
 * stack (net_recv_data), where the local stack drops them. The stack's
 * packet-socket input (CONFIG_NET_SOCKETS_PACKET) is the sanctioned
 * interception point: every RX frame is offered to AF_PACKET sockets
 * before L2 processing. This thread receives those frames, bound to the
 * Wi-Fi interface, and forwards each one over the bus as a WIFI_DATA
 * frame.
 */

#if defined(CONFIG_NET_SOCKETS_PACKET)

#define WIFI_RX_FWD_STACK_SIZE 2048
#define WIFI_RX_FWD_BUF_SIZE 1600

static K_THREAD_STACK_DEFINE(wifi_rx_fwd_stack, WIFI_RX_FWD_STACK_SIZE);
static struct k_thread wifi_rx_fwd_thread;
static uint8_t wifi_rx_fwd_buffer[WIFI_RX_FWD_BUF_SIZE];

static void wifi_rx_forward_thread_fn(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    struct net_sockaddr_ll dst = { 0 };
    int sock;
    int ret;

    if (wifi_iface == NULL) {
        LOG_ERR("wifi rx: no Wi-Fi interface, forwarding not started");
        return;
    }

    sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL));
    if (sock < 0) {
        LOG_ERR("wifi rx: packet socket create failed: %d", errno);
        return;
    }

    /* Enlarge the receive buffer: when the host drain stalls the
     * forwarding thread blocks on the device TX ring (flow control,
     * ADR 0011) and inbound air RX frames queue here. The default
     * buffer overflows on the first burst and drops frames — including
     * the TCP FIN that ends an RX session, leaving the guest's zperf
     * receiver waiting forever (no ZPERF_SESSION_FINISHED). */
    {
        int rcvbuf = 32768;
        zsock_setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf,
                         sizeof(rcvbuf));
    }

    dst.sll_family = NET_AF_PACKET;
    dst.sll_ifindex = net_if_get_by_iface(wifi_iface);

    ret = zsock_bind(sock, (const struct net_sockaddr *)&dst, sizeof(dst));
    if (ret < 0) {
        LOG_ERR("wifi rx: packet socket bind failed: %d", errno);
        zsock_close(sock);
        return;
    }

    LOG_DBG("wifi rx: forwarding iface %d to host", dst.sll_ifindex);

    for (;;) {
        ssize_t len = zsock_recv(sock, wifi_rx_fwd_buffer,
                     sizeof(wifi_rx_fwd_buffer), 0);

        if (len < 0) {
            if (errno == EAGAIN) {
                continue;
            }
            LOG_WRN("wifi rx: recv failed: %d", errno);
            k_sleep(K_MSEC(100));
            continue;
        }

        if ((size_t)len < sizeof(struct net_eth_hdr)) {
            continue;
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
            continue;
        }

        struct net_eth_hdr *eth = (struct net_eth_hdr *)wifi_rx_fwd_buffer;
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
            continue;
        }

        if ((eth->dst.addr[0] & 0x01U) &&
            !net_eth_is_addr_broadcast(&eth->dst)) {
            dp_count(DP_EV_RXF_DROP_MCAST);
            continue;
        }

        if (net_eth_is_addr_broadcast(&eth->dst) &&
            ethertype != NET_ETH_PTYPE_ARP &&
            ethertype != NET_ETH_PTYPE_IP) {
            dp_count(DP_EV_RXF_DROP_BCAST);
            continue;
        }

        dp_count_bytes(DP_B_RXF, (uint64_t)len);

        struct dp_region_cookie dp_cookie;

        dp_region_begin(&dp_cookie);
        int rc = serial_mux_send(SERIAL_TYPE_WIFI_DATA,
                     wifi_rx_fwd_buffer, (size_t)len);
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
    k_thread_create(&wifi_rx_fwd_thread, wifi_rx_fwd_stack,
            WIFI_RX_FWD_STACK_SIZE,
            (k_thread_entry_t)wifi_rx_forward_thread_fn,
            NULL, NULL, NULL, WIFI_DATA_THREAD_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(&wifi_rx_fwd_thread, "wifi_rx_fwd");
}

#else /* CONFIG_NET_SOCKETS_PACKET */

static void wifi_rx_forward_start(void)
{
    LOG_WRN("CONFIG_NET_SOCKETS_PACKET not set: Wi-Fi RX not forwarded to host");
}

#endif /* CONFIG_NET_SOCKETS_PACKET */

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
    wifi_rx_forward_start();
    return 0;
}

SYS_INIT(init_wifi_data, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);