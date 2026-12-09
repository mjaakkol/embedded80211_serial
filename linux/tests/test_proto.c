// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests for the message-level protobuf codec (e80211_proto).
 * Request builders are checked byte-for-byte against the handoff §3 protoc
 * fixtures and the cli_test enumeration reference; response decoders are
 * checked by building nested messages with the pb primitives and decoding
 * them back (round-trip), plus the protocol-version fixture.
 */
#include <stdio.h>
#include <string.h>

#include "e80211_pb.h"
#include "e80211_proto.h"

static int checks;
static int failures;

#define CHECK(cond, msg) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		printf("  FAIL %s:%d: %s\n", __func__, __LINE__, msg);	\
	}								\
} while (0)

#define CHECK_EQ(got, want, msg) CHECK((got) == (want), msg)
#define CHECK_BUF(g, w, n, msg) CHECK(memcmp((g), (w), (n)) == 0, msg)

static void test_req_get_wifi_version(void)
{
	u8 buf[16];
	size_t len;
	static const u8 want[4] = { 0x08, 0x07, 0x3a, 0x00 };

	CHECK_EQ(e80211_req_get_wifi_version(buf, sizeof(buf), &len), 0, "enc");
	CHECK_EQ(len, 4, "len 4");
	CHECK_BUF(buf, want, 4, "== 08 07 3a 00");
}

static void test_req_get_protocol_version(void)
{
	u8 buf[16];
	size_t len;
	static const u8 want[2] = { 0x08, 0x0d };

	CHECK_EQ(e80211_req_get_protocol_version(buf, sizeof(buf), &len), 0,
		 "enc");
	CHECK_EQ(len, 2, "len 2");
	CHECK_BUF(buf, want, 2, "== 08 0d");
}

static void test_req_netif_interfaces(void)
{
	u8 buf[16];
	size_t len;
	/* wifi filter, index 0: request_id=1, get_interfaces{net_if_type=1} */
	static const u8 want_wifi[6] = { 0x08, 0x01, 0x12, 0x02, 0x08, 0x01 };

	CHECK_EQ(e80211_req_netif_get_interfaces(buf, sizeof(buf), &len,
			E80211_NETIF_WIFI, 0), 0, "enc wifi");
	CHECK_EQ(len, 6, "wifi len 6");
	CHECK_BUF(buf, want_wifi, 6, "== 08 01 12 02 08 01");

	/* all types / all index (0,0): empty RequestInterfaces -> 12 00 */
	static const u8 want_all[4] = { 0x08, 0x01, 0x12, 0x00 };

	CHECK_EQ(e80211_req_netif_get_interfaces(buf, sizeof(buf), &len,
			E80211_NETIF_UNKNOWN, 0), 0, "enc all");
	CHECK_EQ(len, 4, "all len 4");
	CHECK_BUF(buf, want_all, 4, "== 08 01 12 00");
}

static void test_decode_protocol_version_fixture(void)
{
	static const u8 fix[8] = {
		0x08, 0x0d, 0x4a, 0x04, 0x08, 0x01, 0x10, 0x02
	};
	struct e80211_wifi_response r;

	CHECK_EQ(e80211_decode_wifi_response(fix, sizeof(fix), &r), 0,
		 "decode");
	CHECK_EQ(r.request_id, 13, "request_id 13");
	CHECK_EQ(r.payload_field, E80211_WRESP_GET_PROTOCOL_VERSION, "field 9");
	CHECK(r.proto_version_present, "proto present");
	CHECK_EQ(r.proto_major, 1, "major 1");
	CHECK_EQ(r.proto_minor, 2, "minor 2");
}

static void test_roundtrip_get_version(void)
{
	u8 vbuf[64], gbuf[96], rbuf[128];
	struct pb_writer vw, gw, rw;
	struct e80211_wifi_response resp;

	pb_winit(&vw, vbuf, sizeof(vbuf));
	pb_wfield_u32(&vw, 1, 1);		/* driver_major */
	pb_wfield_u32(&vw, 2, 2);		/* driver_minor */
	pb_wfield_u32(&vw, 3, 3);		/* driver_patch */
	pb_wfield_len(&vw, 4, (const u8 *)"nRF70", 5);	/* firmware_version */

	pb_winit(&gw, gbuf, sizeof(gbuf));
	pb_wfield_len(&gw, 1, vbuf, vw.len);	/* GetWifiVersionResponse.version */

	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 7);		/* request_id */
	pb_wfield_len(&rw, 3, gbuf, gw.len);	/* get_version_resp */

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0, "decode");
	CHECK_EQ(resp.request_id, 7, "request_id 7");
	CHECK_EQ(resp.payload_field, E80211_WRESP_GET_VERSION, "field 3");
	CHECK(resp.version_present, "version present");
	CHECK_EQ(resp.version.driver_major, 1, "major");
	CHECK_EQ(resp.version.driver_minor, 2, "minor");
	CHECK_EQ(resp.version.driver_patch, 3, "patch");
	CHECK_EQ(resp.version.firmware_len, 5, "fw len");
	CHECK(memcmp(resp.version.firmware_version, "nRF70", 5) == 0, "fw str");
}

static void test_roundtrip_netif(void)
{
	u8 nibuf[64], ribuf[96], rnbuf[128];
	struct pb_writer niw, riw, rwn;
	struct e80211_netif_response resp;
	static const u8 mac[6] = { 0x00, 0x0e, 0xde, 0xad, 0xbe, 0xef };

	pb_winit(&niw, nibuf, sizeof(nibuf));
	pb_wfield_u32(&niw, 1, 1);		/* index */
	pb_wfield_u32(&niw, 2, 1);		/* net_if_type = WIFI */
	pb_wfield_len(&niw, 3, mac, 6);		/* mac_address */
	pb_wfield_u32(&niw, 5, 1500);		/* mtu */
	pb_wfield_len(&niw, 6, (const u8 *)"wlan0", 5);	/* name */
	pb_wfield_u32(&niw, 7, 6);		/* oper_state = UP */
	pb_wfield_u32(&niw, 8, 1);		/* admin_up */
	pb_wfield_u32(&niw, 9, 1);		/* carrier_ok */
	pb_wfield_u32(&niw, 10, 1);		/* dormant */

	pb_winit(&riw, ribuf, sizeof(ribuf));
	pb_wfield_len(&riw, 1, nibuf, niw.len);	/* net_ifs (repeated) */

	pb_winit(&rwn, rnbuf, sizeof(rnbuf));
	pb_wfield_varint(&rwn, 1, 1);		/* request_id */
	pb_wfield_len(&rwn, 3, ribuf, riw.len);	/* interfaces (status=0 elided) */

	CHECK_EQ(e80211_decode_netif_response(rnbuf, rwn.len, &resp), 0,
		 "decode");
	CHECK_EQ(resp.request_id, 1, "request_id 1");
	CHECK_EQ(resp.status, 0, "status 0");
	CHECK_EQ(resp.n_ifaces, 1, "1 iface");
	CHECK_EQ(resp.ifaces[0].index, 1, "index 1");
	CHECK_EQ(resp.ifaces[0].net_if_type, E80211_NETIF_WIFI, "type wifi");
	CHECK_EQ(resp.ifaces[0].mac_len, 6, "mac len 6");
	CHECK(memcmp(resp.ifaces[0].mac_address, mac, 6) == 0, "mac bytes");
	CHECK_EQ(resp.ifaces[0].mtu, 1500, "mtu 1500");
	CHECK_EQ(resp.ifaces[0].name_len, 5, "name len 5");
	CHECK(memcmp(resp.ifaces[0].name, "wlan0", 5) == 0, "name wlan0");
	CHECK_EQ(resp.ifaces[0].oper_state, 6, "oper UP");
	CHECK(resp.ifaces[0].admin_up, "admin_up");
	CHECK(resp.ifaces[0].carrier_ok, "carrier_ok");
	CHECK(resp.ifaces[0].dormant, "dormant");
}

static void test_roundtrip_status(void)
{
	u8 sbuf[32], rbuf[48];
	struct pb_writer sw, rw;
	struct e80211_wifi_response resp;

	/* WifiStatusResponse{ success=true } ; error_code=0 elided */
	pb_winit(&sw, sbuf, sizeof(sbuf));
	pb_wfield_u32(&sw, 1, 1);
	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 4);		/* request_id = SCAN */
	pb_wfield_len(&rw, 2, sbuf, sw.len);	/* status_resp */

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0, "decode");
	CHECK_EQ(resp.request_id, 4, "request_id 4");
	CHECK_EQ(resp.payload_field, E80211_WRESP_STATUS, "field 2");
	CHECK(resp.status_present, "status present");
	CHECK(resp.status_success, "success true");
	CHECK_EQ(resp.status_error_code, 0, "error_code 0");
}

static void test_decode_status_negative(void)
{
	u8 sbuf[32], rbuf[48];
	struct pb_writer sw, rw;
	struct e80211_wifi_response resp;

	/* success=false elided; error_code = -22 (int32 -> sign-extended
	 * 64-bit varint), as protobuf encodes negative int32. */
	pb_winit(&sw, sbuf, sizeof(sbuf));
	pb_wfield_varint(&sw, 2, 0xFFFFFFFFFFFFFFEAull);
	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 2);		/* request_id = CONNECT */
	pb_wfield_len(&rw, 2, sbuf, sw.len);

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0, "decode");
	CHECK_EQ(resp.status_error_code, -22, "error_code -22");
	CHECK(!resp.status_success, "success false");
}

static void test_unknown_field_skipped(void)
{
	u8 sub[16], rbuf[64];
	struct pb_writer sw, rw;
	struct e80211_wifi_response resp;

	pb_winit(&sw, sub, sizeof(sub));
	pb_wfield_u32(&sw, 1, 1);
	pb_wfield_u32(&sw, 2, 2);

	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 13);		/* request_id */
	pb_wfield_varint(&rw, 50, 12345);	/* unknown varint field */
	pb_wfield_len(&rw, 51, (const u8 *)"xx", 2);	/* unknown LEN field */
	pb_wfield_len(&rw, 9, sub, sw.len);	/* get_protocol_version_resp */

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0,
		 "decode with unknown fields");
	CHECK_EQ(resp.request_id, 13, "request_id 13");
	CHECK_EQ(resp.proto_major, 1, "major 1");
	CHECK_EQ(resp.proto_minor, 2, "minor 2");
}

static void test_req_scan(void)
{
	u8 buf[16];
	size_t len;
	/* WifiMgmtRequest{request_id=SCAN(4), scan=WifiScanRequest{iface_index=1}}
	 * wildcard (params absent) == 08 04 22 02 08 01. */
	static const u8 want[6] = { 0x08, 0x04, 0x22, 0x02, 0x08, 0x01 };

	CHECK_EQ(e80211_req_scan(buf, sizeof(buf), &len, 1), 0, "enc");
	CHECK_EQ(len, 6, "len 6");
	CHECK_BUF(buf, want, 6, "== 08 04 22 02 08 01");
}

static void test_roundtrip_scan_done(void)
{
	u8 res[64], done[128], done_ns[128], ev[256], ev_ns[256], notif[320];
	struct pb_writer rw, dw, dwns, ew, ewns, nw;
	struct e80211_scan_done sd;
	static const u8 bssid[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };

	/* WifiScanResult{ssid=1:"lab", bssid=2, channel=3:6, rssi=4:-50,
	 * security=5:PSK(3), band=8:2.4G(1)}. */
	pb_winit(&rw, res, sizeof(res));
	pb_wfield_len(&rw, 1, (const u8 *)"lab", 3);
	pb_wfield_len(&rw, 2, bssid, 6);
	pb_wfield_u32(&rw, 3, 6);			/* channel */
	pb_wfield_varint(&rw, 4, (u64)(s32)-50);	/* rssi sign-extended */
	pb_wfield_u32(&rw, 5, 3);			/* security PSK */
	pb_wfield_u32(&rw, 8, 1);			/* band 2.4G */

	/* ScanDoneEvent{status=1:0, all_results=2} (status explicit). */
	pb_winit(&dw, done, sizeof(done));
	pb_wfield_varint(&dw, 1, 0);
	pb_wfield_len(&dw, 2, res, rw.len);

	/* ScanDoneEvent{all_results=2} — status=0 omitted (proto3 default
	 * elision), exactly as the firmware sends a successful scan. */
	pb_winit(&dwns, done_ns, sizeof(done_ns));
	pb_wfield_len(&dwns, 2, res, rw.len);

	/* WifiEvent{iface_index=1, scan_done_event=2}. */
	pb_winit(&ew, ev, sizeof(ev));
	pb_wfield_u32(&ew, 1, 1);
	pb_wfield_len(&ew, 2, done, dw.len);

	pb_winit(&ewns, ev_ns, sizeof(ev_ns));
	pb_wfield_u32(&ewns, 1, 1);
	pb_wfield_len(&ewns, 2, done_ns, dwns.len);

	/* WifiMgmtNotification{event=1: WifiEvent} — the real wire payload. */
	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev, ew.len);
	CHECK_EQ(e80211_decode_scan_done(notif, nw.len, &sd), 0, "decode");
	CHECK(sd.status_present, "status present");
	CHECK_EQ(sd.status, 0, "status 0");
	CHECK_EQ(sd.n_results, 1, "1 result");
	CHECK_EQ(sd.results[0].ssid_len, 3, "ssid len 3");
	CHECK(memcmp(sd.results[0].ssid, "lab", 3) == 0, "ssid lab");
	CHECK_EQ(sd.results[0].bssid_len, 6, "bssid len 6");
	CHECK_BUF(sd.results[0].bssid, bssid, 6, "bssid bytes");
	CHECK_EQ(sd.results[0].channel, 6, "channel 6");
	CHECK_EQ(sd.results[0].rssi, -50, "rssi -50");
	CHECK_EQ(sd.results[0].security, 3, "security PSK");
	CHECK_EQ(sd.results[0].band, 1, "band 2.4G");

	/* status omitted (firmware success path): still a scan_done event. */
	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev_ns, ewns.len);
	CHECK_EQ(e80211_decode_scan_done(notif, nw.len, &sd), 0, "decode omit");
	CHECK(sd.status_present, "status present when omitted");
	CHECK_EQ(sd.status, 0, "status 0 when omitted");
	CHECK_EQ(sd.n_results, 1, "1 result when omitted");
}

static void test_req_connect(void)
{
	u8 buf[128];
	size_t len;
	struct e80211_connect_params p;
	/* WifiMgmtRequest{request_id=CONNECT(2), connect_req=WifiConnectRequest
	 * {iface_index=1, ssid="lab", security_type=NONE(1)}} — open join:
	 * 08 02 12 09 08 01 12 03 6c 61 62 18 01. */
	static const u8 want[] = {
		0x08, 0x02,				/* request_id = CONNECT */
		0x12, 0x09,				/* connect_req (f2), len 9 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x03, 'l', 'a', 'b',		/*  ssid = "lab" */
		0x18, 0x01,				/*  security_type = NONE */
	};

	memset(&p, 0, sizeof(p));
	p.iface_index = 1;
	p.ssid = (const u8 *)"lab";
	p.ssid_len = 3;
	p.security_type = E80211_SEC_NONE;

	CHECK_EQ(e80211_req_connect(buf, sizeof(buf), &len, &p), 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 13");
	CHECK_BUF(buf, want, sizeof(want), "== open connect bytes");
}

static void test_req_disconnect(void)
{
	u8 buf[16];
	size_t len;
	/* WifiMgmtRequest{request_id=DISCONNECT(3),
	 * disconnect_req=WifiDisconnectRequest{iface_index=1}}
	 * == 08 03 1a 02 08 01. */
	static const u8 want[6] = { 0x08, 0x03, 0x1a, 0x02, 0x08, 0x01 };

	CHECK_EQ(e80211_req_disconnect(buf, sizeof(buf), &len, 1), 0, "enc");
	CHECK_EQ(len, 6, "len 6");
	CHECK_BUF(buf, want, 6, "== 08 03 1a 02 08 01");
}

static void test_roundtrip_connect_result(void)
{
	u8 cr[16], cr0[16], ev[32], ev0[32], notif[64];
	struct pb_writer cw, cw0, ew, ew0, nw;
	struct e80211_connect_result res;

	/* ConnectResultEvent{status=-22}: int32 -> sign-extended varint. */
	pb_winit(&cw, cr, sizeof(cr));
	pb_wfield_varint(&cw, 1, (u64)(s32)-22);

	/* ConnectResultEvent{} — status=0 elided (proto3 success path). */
	pb_winit(&cw0, cr0, sizeof(cr0));

	/* WifiEvent{iface_index=1, connect_result_event=3}. */
	pb_winit(&ew, ev, sizeof(ev));
	pb_wfield_u32(&ew, 1, 1);
	pb_wfield_len(&ew, 3, cr, cw.len);

	pb_winit(&ew0, ev0, sizeof(ev0));
	pb_wfield_u32(&ew0, 1, 1);
	pb_wfield_len(&ew0, 3, cr0, cw0.len);

	/* WifiMgmtNotification{event=1: WifiEvent}. */
	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev, ew.len);
	CHECK_EQ(e80211_decode_connect_result(notif, nw.len, &res), 0, "decode");
	CHECK(res.present, "present");
	CHECK_EQ(res.status, -22, "status -22");

	/* status omitted (success): still a connect_result event. */
	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev0, ew0.len);
	CHECK_EQ(e80211_decode_connect_result(notif, nw.len, &res), 0,
		 "decode omit");
	CHECK(res.present, "present when status omitted");
	CHECK_EQ(res.status, 0, "status 0 when omitted");
}

static void test_roundtrip_disconnect_result(void)
{
	u8 dr[16], dr2[16], ev[32], ev2[32], notif[64];
	struct pb_writer dw, dw2, ew, ew2, nw;
	struct e80211_disconnect_result res;

	/* DisconnectResultEvent{initiated_by_user=true, reason_code=1}. */
	pb_winit(&dw, dr, sizeof(dr));
	pb_wfield_u32(&dw, 1, 1);
	pb_wfield_u32(&dw, 2, 1);

	/* DisconnectResultEvent{initiated_by_user=true} — reason elided. */
	pb_winit(&dw2, dr2, sizeof(dr2));
	pb_wfield_u32(&dw2, 1, 1);

	/* WifiEvent{iface_index=1, disconnect_result_event=4}. */
	pb_winit(&ew, ev, sizeof(ev));
	pb_wfield_u32(&ew, 1, 1);
	pb_wfield_len(&ew, 4, dr, dw.len);

	pb_winit(&ew2, ev2, sizeof(ev2));
	pb_wfield_u32(&ew2, 1, 1);
	pb_wfield_len(&ew2, 4, dr2, dw2.len);

	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev, ew.len);
	CHECK_EQ(e80211_decode_disconnect_result(notif, nw.len, &res), 0,
		 "decode");
	CHECK(res.present, "present");
	CHECK(res.initiated_by_user, "initiated_by_user");
	CHECK(res.reason_code_present, "reason present");
	CHECK_EQ(res.reason_code, 1, "reason 1");

	pb_winit(&nw, notif, sizeof(notif));
	pb_wfield_len(&nw, 1, ev2, ew2.len);
	CHECK_EQ(e80211_decode_disconnect_result(notif, nw.len, &res), 0,
		 "decode omit");
	CHECK(res.present, "present when reason omitted");
	CHECK(res.initiated_by_user, "initiated_by_user when omitted");
	CHECK(!res.reason_code_present, "reason absent when omitted");
}

static void test_req_set_ps_config(void)
{
	u8 buf[96];
	size_t len;
	/* WifiMgmtRequest{request_id=SET_PS_CONFIG(8), set_ps_config_req=8:
	 * SetPowerSaveConfigRequest{iface_index=1, config: WifiPowerSaveConfig
	 * {ps_settings: WifiPsSettings{enabled=ENABLE(1), timeout_ms=500},
	 * type=MODEM(1)}}} == 17 bytes. */
	static const u8 want[17] = {
		0x08, 0x08,				/* request_id = 8 */
		0x42, 0x0D,				/* set_ps_config_req (f8) len 13 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x09,				/*  config (f2) len 9 */
		0x0A, 0x05,				/*   ps_settings (f1) len 5 */
		0x08, 0x01,				/*    enabled = ENABLE (1) */
		0x20, 0xF4, 0x03,			/*    timeout_ms = 500 */
		0x10, 0x01,				/*   type = MODEM (1) */
	};

	CHECK_EQ(e80211_req_set_ps_config(buf, sizeof(buf), &len, 1, 1, 500),
		 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 17");
	CHECK_BUF(buf, want, sizeof(want), "== PS config bytes");
}

int main(void)
{
	test_req_get_wifi_version();
	test_req_get_protocol_version();
	test_req_netif_interfaces();
	test_decode_protocol_version_fixture();
	test_roundtrip_get_version();
	test_roundtrip_netif();
	test_roundtrip_status();
	test_decode_status_negative();
	test_unknown_field_skipped();
	test_req_scan();
	test_roundtrip_scan_done();
	test_req_connect();
	test_req_disconnect();
	test_roundtrip_connect_result();
	test_roundtrip_disconnect_result();
	test_req_set_ps_config();
	printf("test_proto: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}