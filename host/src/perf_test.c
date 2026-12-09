/*
 * Wi-Fi performance (throughput) test for the host app.
 *
 * Self-contained: brings up Wi-Fi (connect + DHCP) itself, runs a ping
 * pre-check against the iperf server, then measures TX (upload) and RX
 * (download) throughput with zperf (iperf2-compatible) and logs structured
 * "PERF:" markers for scripts/run_e2e_wifi_perf.sh.
 *
 * The bring-up mirrors e2e_test.c steps 2-4 but is deliberately standalone so
 * a perf run needs neither the functional E2E test nor any Bluetooth activity
 * (BT scanning would perturb radio coexistence during measurement).
 *
 * Throughput is computed exactly as zperf's own shell does:
 *   kbps = total_len * 8 * USEC_PER_SEC / (time_in_us * 1000)
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/zperf.h>
#include <string.h>

LOG_MODULE_REGISTER(e80211_perf, LOG_LEVEL_INF);

#define CONNECT_TIMEOUT_MS  30000U
#define DHCP_TIMEOUT_S      30U
#define PING_TIMEOUT_S      3U
#define PING_COUNT          4
/* Upper bound on the whole RX session (client connect + transfer + finish).
 * The runner connects right after it sees the LISTENING marker; the transfer
 * itself runs for DURATION_S, so this only has to absorb log-polling lag. */
#define RX_WAIT_TIMEOUT_S   90U
/* Keep TX packets below the 1500-byte MTU so they are not IP-fragmented
 * across the serial link; zperf clamps to its configured maximum. */
#define PERF_PACKET_SIZE    1400U

static struct net_if *wifi_iface;
static struct net_mgmt_event_callback mgmt_cb_wifi;
static struct net_mgmt_event_callback mgmt_cb_ipv4;
static K_SEM_DEFINE(connect_sem, 0, 1);
static K_SEM_DEFINE(dhcp_sem, 0, 1);
static int connect_status = -1;

static void perf_fail(const char *reason, int rc)
{
	LOG_ERR("PERF: FAIL reason=%s (%d)", reason, rc);
}

/* ---- Wi-Fi bring-up (connect + DHCP), mirrors e2e_test.c ---- */

static void find_wifi_iface_cb(struct net_if *iface, void *user)
{
	struct net_if **found = user;

	if (*found == NULL && net_if_is_wifi(iface)) {
		*found = iface;
	}
}

static void net_mgmt_handler(struct net_mgmt_event_callback *cb,
			     uint64_t mgmt_event, struct net_if *iface)
{
	if (iface != NULL && iface != wifi_iface) {
		return;
	}

	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const int *status = cb->info;

		connect_status = (status != NULL) ? *status : -1;
		k_sem_give(&connect_sem);
		break;
	}
	case NET_EVENT_IPV4_DHCP_BOUND:
	case NET_EVENT_IPV4_CMD_DHCP_BOUND:
		k_sem_give(&dhcp_sem);
		break;
	default:
		break;
	}
}

static int wifi_bringup(void)
{
	struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)CONFIG_HOST_TEST_WIFI_SSID,
		.ssid_length = sizeof(CONFIG_HOST_TEST_WIFI_SSID) - 1,
		.psk = (const uint8_t *)CONFIG_HOST_TEST_WIFI_PSK,
		.psk_length = sizeof(CONFIG_HOST_TEST_WIFI_PSK) - 1,
		.security = (CONFIG_HOST_TEST_WIFI_PSK[0] == '\0') ?
				WIFI_SECURITY_TYPE_NONE : WIFI_SECURITY_TYPE_PSK,
		.channel = WIFI_CHANNEL_ANY,
		.band = WIFI_FREQ_BAND_2_4_GHZ,
	};
	int rc;

	net_if_foreach(find_wifi_iface_cb, &wifi_iface);
	if (wifi_iface == NULL) {
		perf_fail("no wifi interface", -ENOENT);
		return -ENOENT;
	}

	rc = net_mgmt(NET_REQUEST_WIFI_CONNECT, wifi_iface, &params,
		      sizeof(params));
	if (rc != 0) {
		perf_fail("connect start", rc);
		return rc;
	}
	if (k_sem_take(&connect_sem, K_MSEC(CONNECT_TIMEOUT_MS)) != 0) {
		perf_fail("connect timeout", -ETIMEDOUT);
		return -ETIMEDOUT;
	}
	if (connect_status != 0) {
		perf_fail("connect rejected", connect_status);
		return connect_status;
	}

	/* net_if_up() is broken for Wi-Fi offload devices; set the flags
	 * directly (same workaround as e2e_test.c step 3). */
	net_if_flag_set(wifi_iface, NET_IF_UP);
	net_if_flag_set(wifi_iface, NET_IF_RUNNING);
	net_dhcpv4_start(wifi_iface);
	if (k_sem_take(&dhcp_sem, K_SECONDS(DHCP_TIMEOUT_S)) != 0) {
		perf_fail("dhcp timeout", -ETIMEDOUT);
		return -ETIMEDOUT;
	}

	return 0;
}

static int get_local_ip(char *buf, size_t size)
{
	struct net_in_addr *addr;

	addr = net_if_ipv4_get_global_addr(wifi_iface, NET_ADDR_PREFERRED);
	if (addr == NULL) {
		return -ENOENT;
	}
	snprintf(buf, size, "%u.%u.%u.%u",
		 addr->s4_addr[0], addr->s4_addr[1],
		 addr->s4_addr[2], addr->s4_addr[3]);
	return 0;
}

/* ---- Ping pre-check: reachability + loss to the iperf server ---- */

static K_SEM_DEFINE(ping_sem, 0, 1);
static struct net_icmp_ctx ping_ctx;

static enum net_verdict ping_reply_handler(struct net_icmp_ctx *ctx,
					   struct net_pkt *pkt,
					   struct net_icmp_ip_hdr *ip_hdr,
					   struct net_icmp_hdr *icmp_hdr,
					   void *user_data)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pkt);
	ARG_UNUSED(ip_hdr);
	ARG_UNUSED(icmp_hdr);
	ARG_UNUSED(user_data);
	k_sem_give(&ping_sem);
	return NET_OK;
}

/* Returns 0 unless the server is completely unreachable (100% loss). */
static int ping_precheck(const char *server_ip)
{
	union {
		struct net_sockaddr_in dst4;
		struct net_sockaddr dst;
	} daddr;
	int sent = 0;
	int recv = 0;
	int rc;

	daddr.dst4.sin_family = AF_INET;
	if (net_addr_pton(AF_INET, server_ip, &daddr.dst4.sin_addr) < 0) {
		perf_fail("bad server ip", -EINVAL);
		return -EINVAL;
	}

	net_icmp_init_ctx(&ping_ctx, AF_INET, NET_ICMPV4_ECHO_REPLY, 0,
			  ping_reply_handler);

	for (int i = 0; i < PING_COUNT; i++) {
		rc = net_icmp_send_echo_request(&ping_ctx, wifi_iface,
						&daddr.dst, NULL, NULL);
		if (rc != 0) {
			break;
		}
		sent++;
		if (k_sem_take(&ping_sem, K_SECONDS(PING_TIMEOUT_S)) == 0) {
			recv++;
		}
	}

	net_icmp_cleanup_ctx(&ping_ctx);

	int loss = sent ? (sent - recv) * 100 / sent : 100;

	LOG_INF("PERF: PRECHECK PING sent=%d recv=%d loss=%d%%", sent, recv,
		loss);
	if (recv == 0) {
		perf_fail("server unreachable (ping loss=100%)",
			  -EHOSTUNREACH);
		return -EHOSTUNREACH;
	}
	return 0;
}

/* ---- Throughput sessions ---- */

static uint32_t results_kbps(const struct zperf_results *r)
{
	if (r->time_in_us == 0U) {
		return 0U;
	}
	return (uint32_t)((r->total_len * 8ULL * USEC_PER_SEC) /
			  (r->time_in_us * 1000ULL));
}

static int perf_tx(const char *proto)
{
	struct zperf_upload_params param;
	struct zperf_results result;
	struct net_sockaddr_in *dst;
	int rc;

	memset(&param, 0, sizeof(param));
	memset(&result, 0, sizeof(result));

	dst = (struct net_sockaddr_in *)&param.peer_addr;
	dst->sin_family = NET_AF_INET;
	if (net_addr_pton(NET_AF_INET, CONFIG_HOST_TEST_PERF_SERVER_IP,
			  &dst->sin_addr) < 0) {
		perf_fail("bad server ip", -EINVAL);
		return -EINVAL;
	}
	dst->sin_port = net_htons(CONFIG_HOST_TEST_PERF_PORT);
	param.duration_ms = CONFIG_HOST_TEST_PERF_DURATION_S * MSEC_PER_SEC;
	param.packet_size = MIN(PERF_PACKET_SIZE,
				(uint32_t)CONFIG_NET_ZPERF_MAX_PACKET_SIZE);
	param.rate_kbps = CONFIG_HOST_TEST_PERF_RATE_KBPS; /* 0 = unlimited */

	LOG_INF("PERF: TX PROTOCOL=%s SERVER=%s:%d DURATION=%d", proto,
		CONFIG_HOST_TEST_PERF_SERVER_IP, CONFIG_HOST_TEST_PERF_PORT,
		CONFIG_HOST_TEST_PERF_DURATION_S);

	int64_t t_start = k_uptime_get();
	if (strcmp(proto, "tcp") == 0) {
		rc = zperf_tcp_upload(&param, &result);
	} else {
		rc = zperf_udp_upload(&param, &result);
	}
	if (rc != 0) {
		perf_fail("tx upload", rc);
		return rc;
	}
	/* zperf's TCP/UDP uploaders leave time_in_us at 0 (only the raw uploader
	 * and the receiver fill it); fall back to the wall-clock the synchronous
	 * upload consumed so the rate is reported instead of 0. */
	if (result.time_in_us == 0) {
		result.time_in_us = (uint64_t)((k_uptime_get() - t_start) * 1000);
	}

	LOG_INF("PERF: TX PROTOCOL=%s KBPS=%u BYTES=%llu PACKETS=%u", proto,
		results_kbps(&result), (unsigned long long)result.total_len,
		result.nb_packets_sent);
	return 0;
}

static K_SEM_DEFINE(rx_done_sem, 0, 1);
static struct zperf_results rx_result;
static int rx_rc = -1;

static void rx_session_cb(enum zperf_status status,
			  struct zperf_results *result, void *user_data)
{
	ARG_UNUSED(user_data);

	switch (status) {
	case ZPERF_SESSION_STARTED:
		LOG_INF("PERF: RX client connected");
		break;
	case ZPERF_SESSION_FINISHED:
		if (result != NULL) {
			rx_result = *result;
		}
		rx_rc = 0;
		k_sem_give(&rx_done_sem);
		break;
	case ZPERF_SESSION_ERROR:
		rx_rc = -EIO;
		k_sem_give(&rx_done_sem);
		break;
	default:
		break;
	}
}

static int perf_rx(const char *proto)
{
	struct zperf_download_params param;
	bool tcp = (strcmp(proto, "tcp") == 0);
	int rc;

	memset(&param, 0, sizeof(param));
	rx_rc = -1;
	param.port = CONFIG_HOST_TEST_PERF_RX_PORT;
	/* param.addr left zeroed: the receiver binds to the wildcard address. */

	if (tcp) {
		rc = zperf_tcp_download(&param, rx_session_cb, NULL);
	} else {
		rc = zperf_udp_download(&param, rx_session_cb, NULL);
	}
	if (rc != 0) {
		perf_fail("rx server start", rc);
		return rc;
	}
	/* Logged only once the server is actually listening: the runner waits
	 * for this marker before connecting its iperf2 client.
	 */
	LOG_INF("PERF: RX PROTOCOL=%s PORT=%d LISTENING", proto,
		CONFIG_HOST_TEST_PERF_RX_PORT);

	if (k_sem_take(&rx_done_sem, K_SECONDS(RX_WAIT_TIMEOUT_S)) != 0) {
		if (tcp) {
			zperf_tcp_download_stop();
		} else {
			zperf_udp_download_stop();
		}
		perf_fail("rx timeout (no client?)", -ETIMEDOUT);
		return -ETIMEDOUT;
	}

	/* Clean up the listener (no-op / -EALREADY if it already exited). */
	if (tcp) {
		zperf_tcp_download_stop();
	} else {
		zperf_udp_download_stop();
	}

	if (rx_rc != 0) {
		perf_fail("rx session", rx_rc);
		return rx_rc;
	}

	LOG_INF("PERF: RX PROTOCOL=%s KBPS=%u BYTES=%llu PACKETS=%u", proto,
		results_kbps(&rx_result), (unsigned long long)rx_result.total_len,
		rx_result.nb_packets_rcvd);
	return 0;
}

static void perf_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	char ip[16];
	const char *proto = CONFIG_HOST_TEST_PERF_PROTO;
	bool tcp = (strcmp(proto, "tcp") == 0 || strcmp(proto, "both") == 0);
	bool udp = (strcmp(proto, "udp") == 0 || strcmp(proto, "both") == 0);

	if (CONFIG_HOST_TEST_WIFI_SSID[0] == '\0') {
		LOG_INF("PERF: SKIPPED (no SSID configured)");
		return;
	}
	if (!tcp && !udp) {
		perf_fail("bad protocol", -EINVAL);
		return;
	}

	if (wifi_bringup() != 0) {
		return;
	}
	if (get_local_ip(ip, sizeof(ip)) != 0) {
		perf_fail("no local ip", -ENOENT);
		return;
	}
	LOG_INF("PERF: READY ip=%s", ip);

	/* Reachability pre-check before measuring (skip if no TX server set). */
	if (CONFIG_HOST_TEST_PERF_SERVER_IP[0] != '\0' &&
	    ping_precheck(CONFIG_HOST_TEST_PERF_SERVER_IP) != 0) {
		return;
	}

	if (tcp && CONFIG_HOST_TEST_PERF_SERVER_IP[0] != '\0') {
		if (perf_tx("tcp") != 0) {
			return;
		}
	}
	if (tcp) {
		if (perf_rx("tcp") != 0) {
			return;
		}
	}
	if (udp && CONFIG_HOST_TEST_PERF_SERVER_IP[0] != '\0') {
		if (perf_tx("udp") != 0) {
			return;
		}
	}
	if (udp) {
		if (perf_rx("udp") != 0) {
			return;
		}
	}

	LOG_INF("PERF: OK");
}

K_THREAD_STACK_DEFINE(perf_stack, 6144);
static struct k_thread perf_thread_obj;

void perf_test_start(void)
{
	/* One net_mgmt callback per LAYER+LAYER_CODE group (see e2e_test.c). */
	net_mgmt_init_event_callback(&mgmt_cb_wifi, net_mgmt_handler,
				    NET_EVENT_WIFI_CONNECT_RESULT);
	net_mgmt_add_event_callback(&mgmt_cb_wifi);
	net_mgmt_init_event_callback(&mgmt_cb_ipv4, net_mgmt_handler,
				    NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&mgmt_cb_ipv4);

	k_thread_create(&perf_thread_obj, perf_stack,
			K_THREAD_STACK_SIZEOF(perf_stack),
			perf_thread, NULL, NULL, NULL,
			K_PRIO_COOP(7), 0, K_NO_WAIT);
	k_thread_name_set(&perf_thread_obj, "wifi_perf");
}