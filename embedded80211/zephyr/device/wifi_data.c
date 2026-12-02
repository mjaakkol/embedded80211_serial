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

#include <embedded80211/multiplexer.h>
#include <embedded80211/serial.h>


LOG_MODULE_REGISTER(wifi_data, LOG_LEVEL_INF);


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
static struct net_if_dev *wifi_dev;

static struct net_mgmt_event_callback wifi_mgmt_cb;
static size_t message_length;
static uint8_t wifi_data_tx_buffer[1600];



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

    struct net_pkt *pkt = net_pkt_alloc_with_buffer(iface, message_length,
                                                    AF_UNSPEC, 0, K_FOREVER);
    if (pkt == NULL) {
        LOG_ERR("Failed to alloc pkt buffer of size %zu", message_length);
        message_length = 0;
        return;
    }

    /* Extract ethertype from the frame header (bytes 12-13, big-endian). */
    uint16_t ethertype = (uint16_t)((wifi_data_tx_buffer[12] << 8) |
                                    wifi_data_tx_buffer[13]);
    net_pkt_set_ll_proto_type(pkt, ethertype);

    if (net_pkt_write(pkt, wifi_data_tx_buffer, message_length) < 0) {
        LOG_ERR("Failed to write Wi-Fi data packet");
        net_pkt_unref(pkt);
        message_length = 0;
        return;
    }
    LOG_INF("wifi_data: pkt=%p frags=%p frags_len=%u data[0..3]=%02x%02x%02x%02x",
            (void *)pkt, (void *)pkt->frags,
            (unsigned int)pkt->frags->len,
            pkt->frags->data[0], pkt->frags->data[1],
            pkt->frags->data[2], pkt->frags->data[3]);

    size_t tx_len = message_length;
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
    LOG_INF("wifi_data: l2->send rc=%d len=%zu type=0x%04x",
            rc, tx_len, ethertype);

    /* Send result back to host as a debug WIFI_DATA frame:
     * [0xDEADBEEF magic (4B LE)][rc (4B LE)] = 8 bytes.
     */
    {
        int32_t v = (int32_t)rc;
        uint8_t dbg[8];
        dbg[0] = 0xEF; dbg[1] = 0xBE; dbg[2] = 0xAD; dbg[3] = 0xDE;
        dbg[4] = (uint8_t)(v & 0xFF);
        dbg[5] = (uint8_t)((v >> 8) & 0xFF);
        dbg[6] = (uint8_t)((v >> 16) & 0xFF);
        dbg[7] = (uint8_t)((v >> 24) & 0xFF);
        serial_mux_send(SERIAL_TYPE_WIFI_DATA, dbg, sizeof(dbg));
    }

    if (rc < 0) {
        LOG_ERR("wifi_data: l2->send failed: %d", rc);
    }
    /* Driver does not take ownership of net_pkt; caller always frees. */
    net_pkt_unref(pkt);
}


static int init_wifi_data(void)
{
    net_if_foreach(wifi_iface_enumeration_cb, NULL);
    return 0;
}

SYS_INIT(init_wifi_data, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);