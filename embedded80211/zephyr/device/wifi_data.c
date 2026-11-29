#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi.h>

#include "wifi_data.h"

#include <embedded80211/multiplexer.h>
#include <embedded80211/serial.h>


LOG_MODULE_REGISTER(wifi_data, LOG_LEVEL_INF);
/* Temporary TX MAC diagnostics (embedded80211) */
static volatile uint8_t tx_macdbg_linkaddr[6];
static volatile uint8_t tx_macdbg_frame_src[6];
static volatile uint32_t tx_macdbg_count;

/*
 * RX forwarding to the host: strong implementation of the nrf_wifi
 * driver's weak RX hook (nrf_wifi_if_rx_frm in the NCS driver).
 *
 * The device runs without an IP stack (NET_IPV4/UDP/TCP/DHCPV4 are all
 * disabled); every L2 frame received on the radio belongs to the host.
 * Forward it over the bus as a WIFI_DATA frame and consume it so the
 * local stack does not process it.
 */
bool nrf_wifi_if_rx_frm_hook(struct net_if *iface, struct net_pkt *pkt)
{
	if (!net_if_is_wifi(iface)) {
		LOG_ERR("RX: iface %p is not a Wi-Fi interface", iface);
		return false;
	}

	/*
	 * Only forward frames once associated. When the carrier is off the
	 * FMAC still delivers beacons and probe responses (broadcast), which
	 * would otherwise flood the host's small RX net_buf pool. The host only
	 * needs data-path frames, which exist only after association.
	 */
	if (!net_if_is_carrier_ok(iface)) {
		LOG_WRN("RX: iface %p carrier not OK, dropping frame", iface);
		return false;
	}

	const uint8_t *data = net_pkt_data(pkt);
	size_t len = net_pkt_get_len(pkt);

	if (data == NULL || len == 0) {
		LOG_WRN("RX: iface %p got empty frame", iface);
		return false;
	}

	/*
	 * Filter frames for the host:
	 * - EAPOL (0x888E): wpa_supp needs them locally; do not forward.
	 * - Broadcast/multicast non-ARP: beacons, DTIM, etc. — the host
	 *   does not need them and they flood the host's small net_buf pool.
	 *   Forward only unicast frames and broadcast ARP (0x0806).
	 */
	if (len >= 14) {
		struct net_eth_hdr *eth = NET_ETH_HDR(pkt);
		uint16_t ethertype = net_ntohs(eth->type);
		if (ethertype == NET_ETH_PTYPE_EAPOL) {
			LOG_WRN("RX: iface %p got EAPOL frame, dropping", iface);
			return false;
		}

		if (net_eth_is_addr_broadcast(&eth->dst) &&
		    ethertype != NET_ETH_PTYPE_ARP &&
		    ethertype != NET_ETH_PTYPE_IP) {
			LOG_WRN("RX: iface %p got broadcast frame, dropping", iface);
			return false;
		}
	}

	int rc = serial_mux_send(SERIAL_TYPE_WIFI_DATA, data, len);

	if (rc < 0) {
		LOG_WRN("data rx: host forward failed: %d", rc);
		return false; /* fall through to the local stack */
	}
	return true;
}

#define WIFI_MGMT_EVENTS (NET_EVENT_WIFI_CONNECT_RESULT |		\
				NET_EVENT_WIFI_DISCONNECT_RESULT | \
                NET_EVENT_WIFI_AP_STA_DISCONNECTED | \
                NET_EVENT_WIFI_AP_STA_CONNECTED | \
            	NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE)

static struct net_if *wifi_iface;
static struct net_if_dev* wifi_dev;
static struct net_mgmt_event_callback wifi_mgmt_cb;
static size_t message_length;
static uint8_t wifi_data_tx_buffer[1600];
static uint32_t wifi_data_tx_count;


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
        LOG_INF("A station disconnected from the AP");
        break;
    case NET_EVENT_WIFI_AP_STA_CONNECTED:
        LOG_INF("A station connected to the AP");
        break;
    case NET_EVENT_WIFI_CMD_DISCONNECT_COMPLETE:
        LOG_INF("Wi-Fi disconnect command completed");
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
        LOG_INF("Found Wi-Fi interface: %p", iface);
        // store only the first one - implement later how to narrow is down to a specific device.
        // multi-device support comes even later.

        if (wifi_dev == NULL) {
            wifi_iface = iface;
            wifi_dev = iface->if_dev;
            LOG_INF("Storing Wi-Fi device: %p", wifi_dev);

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

void wifi_data_message_complete(size_t len)
{
    /* Debug: volatile counter readable via J-Link to verify frames arrive */
    static volatile uint32_t dbg_msg_count;
    static volatile uint32_t dbg_l2_rc;
    dbg_msg_count++;
    ARG_UNUSED(len);

    struct net_if *iface = wifi_iface;
    if (iface == NULL) {
        LOG_ERR("Failed to get network interface for Wi-Fi device");
        message_length = 0;
        return;
    }

    struct net_pkt *pkt = net_pkt_alloc_with_buffer(iface, message_length, AF_UNSPEC, 0, K_FOREVER);

    if (pkt == NULL) {
        LOG_ERR("Failed to acquire packet & buffer of size %zu", message_length);
        message_length = 0;
        return;
    }
	net_pkt_set_ll_proto_type(pkt, NET_ETH_PTYPE_IP);

    if (net_pkt_write(pkt, wifi_data_tx_buffer, message_length) < 0) {
        LOG_ERR("Failed to write Wi-Fi data packet");
        net_pkt_unref(pkt);
        message_length = 0;
        return;
    }

	/* Log raw buffer before MAC rewrite */
	{
		LOG_INF("RAW: len=%zu first14=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
			message_length,
			wifi_data_tx_buffer[0], wifi_data_tx_buffer[1], wifi_data_tx_buffer[2],
			wifi_data_tx_buffer[3], wifi_data_tx_buffer[4], wifi_data_tx_buffer[5],
			wifi_data_tx_buffer[6], wifi_data_tx_buffer[7], wifi_data_tx_buffer[8],
			wifi_data_tx_buffer[9], wifi_data_tx_buffer[10], wifi_data_tx_buffer[11],
			wifi_data_tx_buffer[12], wifi_data_tx_buffer[13]);
	}
	/* Debug: print DHCP header bytes to verify payload transfer */
	{
		if (message_length >= 24) {
			LOG_INF("DHCP: op=%u hwtype=%u hlen=%u xid=%02x%02x%02x%02x msgtype=%u",
				wifi_data_tx_buffer[14], wifi_data_tx_buffer[15],
				wifi_data_tx_buffer[16],
				wifi_data_tx_buffer[18], wifi_data_tx_buffer[19],
				wifi_data_tx_buffer[20], wifi_data_tx_buffer[21],
				(message_length >= 67) ? wifi_data_tx_buffer[14+53] : 0);
		}
	}
	/* Debug: print actual DHCP header at correct offset (14+20+8=42) */
	{
		if (message_length >= 46) {
			LOG_INF("DHCP42: op=%u hwtype=%u hlen=%u hops=%u",
				wifi_data_tx_buffer[42], wifi_data_tx_buffer[43],
				wifi_data_tx_buffer[44], wifi_data_tx_buffer[45]);
		}
	}

	/* Debug: print FMAC vif state pointer for pylink inspection */
	{
		const struct device *wdev = net_if_get_device(iface);
		LOG_INF("FMAC dev=%p vif_ctx=%p", (void *)wdev,
			wdev ? (void *)wdev->data : NULL);
	}

	/* Bypass net_send_data(): the NET_IF_LOWER_UP flag is set but
	 * net_if_send() still drops with -ENETDOWN. Call the L2 send
	 * directly to reach nrf_wifi_if_send().
	 */
	size_t tx_len = message_length;
	message_length = 0;

	/* Log Ethernet header for debugging */
	{
		uint8_t *frame = net_pkt_data(pkt);
		if (frame != NULL && tx_len >= 14) {
			LOG_INF("ETH: dst=%02x:%02x:%02x:%02x:%02x:%02x src=%02x:%02x:%02x:%02x:%02x:%02x type=0x%04x",
				frame[0], frame[1], frame[2], frame[3], frame[4], frame[5],
				frame[6], frame[7], frame[8], frame[9], frame[10], frame[11],
				(frame[12] << 8) | frame[13]);
		}
	}

	const struct net_l2 *l2 = net_if_l2(iface);
	if (l2 == NULL || l2->send == NULL) {
		LOG_ERR("No L2 send function for WiFi iface");
		net_pkt_unref(pkt);
		return;
	}
	int l2_rc = l2->send(iface, pkt);
	dbg_l2_rc = (uint32_t)l2_rc;
	LOG_INF("wifi_data: L2 send rc=%d len=%zu count=%u", l2_rc, tx_len, (unsigned)wifi_data_tx_count);
	if (l2_rc < 0) {
		LOG_ERR("wifi_data: L2 send failed: %d", l2_rc);
		net_pkt_unref(pkt);
	}
}


static int init_wifi_data(void)
{
    net_if_foreach(wifi_iface_enumeration_cb, NULL);
    return 0;
}

SYS_INIT(init_wifi_data, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);