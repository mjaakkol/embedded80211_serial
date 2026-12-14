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

static void test_req_connect_sae(void)
{
	u8 buf[128];
	size_t len;
	struct e80211_connect_params p;
	/* WifiConnectRequest{iface_index=1, ssid="lab",
	 * security_type=SAE_AUTO(14), sae_password="secret", mfp=REQUIRED}
	 * -- WPA3-SAE carries the passphrase (field 6) and MFP (field 12),
	 * never a PMK. */
	static const u8 want[] = {
		0x08, 0x02,				/* request_id = CONNECT */
		0x12, 0x13,				/* connect_req (f2), len 19 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x03, 'l', 'a', 'b',		/*  ssid = "lab" */
		0x18, 0x0E,				/*  security_type = SAE_AUTO */
		0x32, 0x06, 's', 'e', 'c', 'r', 'e', 't',	/*  sae_password */
		0x60, 0x01,				/*  mfp = REQUIRED */
	};

	memset(&p, 0, sizeof(p));
	p.iface_index = 1;
	p.ssid = (const u8 *)"lab";
	p.ssid_len = 3;
	p.security_type = E80211_SEC_SAE_AUTO;
	p.sae_password = (const u8 *)"secret";
	p.sae_password_len = 6;
	p.mfp = E80211_MFP_REQUIRED;

	CHECK_EQ(e80211_req_connect(buf, sizeof(buf), &len, &p), 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 23");
	CHECK_BUF(buf, want, sizeof(want), "== WPA3-SAE connect bytes");
}

static void test_req_connect_scan_hint(void)
{
	u8 buf[128];
	size_t len;
	struct e80211_connect_params p;
	/* WifiConnectRequest{iface_index=1, ssid="lab",
	 * security_type=SAE_AUTO(14), sae_password="secret", channel=6,
	 * mfp=REQUIRED, band=WIFI_BAND_2_4_GHZ(1)} -- the connect scan
	 * hint bounds the firmware's connect-time scan to one channel:
	 * channel is field 8 (varint), band field 13 (varint). Both are
	 * omitted when zero, so hint-less requests stay byte-identical
	 * (covered by the tests above). */
	static const u8 want[] = {
		0x08, 0x02,				/* request_id = CONNECT */
		0x12, 0x17,				/* connect_req (f2), len 23 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x03, 'l', 'a', 'b',		/*  ssid = "lab" */
		0x18, 0x0E,				/*  security_type = SAE_AUTO */
		0x32, 0x06, 's', 'e', 'c', 'r', 'e', 't',	/*  sae_password */
		0x40, 0x06,				/*  channel = 6 */
		0x60, 0x01,				/*  mfp = REQUIRED */
		0x68, 0x01,				/*  band = 2.4 GHz */
	};

	memset(&p, 0, sizeof(p));
	p.iface_index = 1;
	p.ssid = (const u8 *)"lab";
	p.ssid_len = 3;
	p.security_type = E80211_SEC_SAE_AUTO;
	p.sae_password = (const u8 *)"secret";
	p.sae_password_len = 6;
	p.channel = 6;
	p.mfp = E80211_MFP_REQUIRED;
	p.band = 1;

	CHECK_EQ(e80211_req_connect(buf, sizeof(buf), &len, &p), 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 27");
	CHECK_BUF(buf, want, sizeof(want), "== SAE connect with scan hint");
}

static void test_req_connect_timeout(void)
{
	u8 buf[128];
	size_t len;
	struct e80211_connect_params p;
	/* WifiConnectRequest{iface_index=1, ssid="lab",
	 * security_type=NONE(1), timeout_ms=30000} -- field 11 varint;
	 * 30000 -> B0 EA 01. The firmware connect watchdog is only armed
	 * when this field is present (0 is omitted = wait forever). */
	static const u8 want[] = {
		0x08, 0x02,				/* request_id = CONNECT */
		0x12, 0x0D,				/* connect_req (f2), len 13 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x03, 'l', 'a', 'b',		/*  ssid = "lab" */
		0x18, 0x01,				/*  security_type = NONE */
		0x58, 0xB0, 0xEA, 0x01,		/*  timeout_ms = 30000 */
	};

	memset(&p, 0, sizeof(p));
	p.iface_index = 1;
	p.ssid = (const u8 *)"lab";
	p.ssid_len = 3;
	p.security_type = E80211_SEC_NONE;
	p.timeout_ms = 30000;

	CHECK_EQ(e80211_req_connect(buf, sizeof(buf), &len, &p), 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 17");
	CHECK_BUF(buf, want, sizeof(want), "== connect with timeout bytes");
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

static void test_req_get_reg_domain(void)
{
	u8 buf[16];
	size_t len;
	/* WifiMgmtRequest{request_id=GET_REG_DOMAIN(11),
	 * get_reg_domain_req=11: GetRegulatoryDomainRequest{iface_index=1}} */
	static const u8 want[6] = {
		0x08, 0x0B,				/* request_id = 11 */
		0x5A, 0x02,				/* get_reg_domain_req (f11) len 2 */
		0x08, 0x01,				/*  iface_index = 1 */
	};

	CHECK_EQ(e80211_req_get_reg_domain(buf, sizeof(buf), &len, 1), 0,
		 "enc");
	CHECK_EQ(len, sizeof(want), "len 6");
	CHECK_BUF(buf, want, sizeof(want), "== get reg domain bytes");
}

static void test_req_set_reg_domain(void)
{
	u8 buf[32];
	size_t len;
	static const u8 us[2] = { 'U', 'S' };
	/* WifiMgmtRequest{request_id=SET_REG_DOMAIN(10),
	 * set_reg_domain_req=10: SetRegulatoryDomainRequest{iface_index=1,
	 * reg_domain=2: WifiRegDomain{country_code=1 "US"}}} == 12 bytes. */
	static const u8 want[12] = {
		0x08, 0x0A,				/* request_id = 10 */
		0x52, 0x08,				/* set_reg_domain_req (f10) len 8 */
		0x08, 0x01,				/*  iface_index = 1 */
		0x12, 0x04,				/*  reg_domain (f2) len 4 */
		0x0A, 0x02, 0x55, 0x53,		/*   country_code = "US" */
	};

	CHECK_EQ(e80211_req_set_reg_domain(buf, sizeof(buf), &len, 1, us, 0),
		 0, "enc");
	CHECK_EQ(len, sizeof(want), "len 12");
	CHECK_BUF(buf, want, sizeof(want), "== set reg domain bytes");

	/* force_update=1 appends WifiRegDomain.force_update (f2 varint). */
	static const u8 want_force[14] = {
		0x08, 0x0A,
		0x52, 0x0A,
		0x08, 0x01,
		0x12, 0x06,
		0x0A, 0x02, 0x55, 0x53,
		0x10, 0x01,				/*  force_update = true */
	};

	CHECK_EQ(e80211_req_set_reg_domain(buf, sizeof(buf), &len, 1, us, 1),
		 0, "enc force");
	CHECK_EQ(len, sizeof(want_force), "len 14");
	CHECK_BUF(buf, want_force, sizeof(want_force), "== force bytes");
}

static void test_roundtrip_reg_domain(void)
{
	u8 ci1[16], ci2[16], rd[96], gr[128], rbuf[160];
	struct pb_writer c1, c2, dw, gw, rw;
	struct e80211_wifi_response resp;
	struct e80211_reg_domain dom;

	/* WifiRegChanInfo{center=2412, power=20, supported=1} */
	pb_winit(&c1, ci1, sizeof(ci1));
	pb_wfield_u32(&c1, 1, 2412);
	pb_wfield_u32(&c1, 2, 20);
	pb_wfield_varint(&c1, 3, 1);
	/* WifiRegChanInfo{center=5180, power=23, supported=1, dfs=1} */
	pb_winit(&c2, ci2, sizeof(ci2));
	pb_wfield_u32(&c2, 1, 5180);
	pb_wfield_u32(&c2, 2, 23);
	pb_wfield_varint(&c2, 3, 1);
	pb_wfield_varint(&c2, 5, 1);

	/* WifiRegDomain{country_code="DE", channel_info[2]}; the false
	 * force_update is elided by proto3. */
	pb_winit(&dw, rd, sizeof(rd));
	pb_wfield_len(&dw, 1, (const u8 *)"DE", 2);
	pb_wfield_len(&dw, 3, ci1, c1.len);
	pb_wfield_len(&dw, 3, ci2, c2.len);

	/* GetRegulatoryDomainResponse{reg_domain=1} inside
	 * WifiMgmtResponse{request_id=11, get_reg_domain_resp=5}. */
	pb_winit(&gw, gr, sizeof(gr));
	pb_wfield_len(&gw, 1, rd, dw.len);
	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 11);
	pb_wfield_len(&rw, E80211_WRESP_GET_REG, gr, gw.len);

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0,
		 "envelope");
	CHECK_EQ(resp.payload_field, E80211_WRESP_GET_REG, "field 5");
	CHECK(resp.reg_domain_payload != NULL, "payload captured");
	CHECK_EQ(e80211_decode_reg_domain(resp.reg_domain_payload,
					  resp.reg_domain_payload_len,
					  &dom), 0, "decode");
	CHECK_EQ(strcmp(dom.country_code, "DE"), 0, "country DE");
	CHECK_EQ(dom.n_channels, 2, "2 channels");
	CHECK_EQ(dom.channels[0].center_freq_mhz, 2412, "ch0 freq");
	CHECK_EQ(dom.channels[0].max_power_dbm, 20, "ch0 power");
	CHECK(dom.channels[0].supported, "ch0 supported");
	CHECK(!dom.channels[0].dfs, "ch0 no dfs");
	CHECK_EQ(dom.channels[1].center_freq_mhz, 5180, "ch1 freq");
	CHECK(dom.channels[1].dfs, "ch1 dfs");
	CHECK(!dom.force_update, "force elided");
}

static void test_decode_reg_domain_malformed(void)
{
	u8 rd[32], gr[48], rbuf[64];
	struct pb_writer dw, gw, rw;
	struct e80211_wifi_response resp;
	struct e80211_reg_domain dom;

	/* country_code with the wrong length is rejected (.options
	 * fixed_length:2). */
	pb_winit(&dw, rd, sizeof(rd));
	pb_wfield_len(&dw, 1, (const u8 *)"D", 1);
	pb_winit(&gw, gr, sizeof(gw));
	pb_wfield_len(&gw, 1, rd, dw.len);
	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 11);
	pb_wfield_len(&rw, E80211_WRESP_GET_REG, gr, gw.len);
	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0,
		 "envelope");
	CHECK_EQ(e80211_decode_reg_domain(resp.reg_domain_payload,
					  resp.reg_domain_payload_len,
					  &dom), -1, "bad country len");

	/* A truncated reg_domain submessage is rejected. */
	CHECK_EQ(e80211_decode_reg_domain(gr, gw.len - 1, &dom), -1,
		 "truncated");

	/* reg_domain with the wrong wire type is rejected. */
	{
		u8 bad[8];
		struct pb_writer bw;

		pb_winit(&bw, bad, sizeof(bad));
		pb_wfield_varint(&bw, 1, 7);
		CHECK_EQ(e80211_decode_reg_domain(bad, bw.len, &dom), -1,
			 "wrong wire type");
	}

	/* More channel_info entries than the schema max_count clamp at 64
	 * without failing the decode. */
	{
		u8 inner[512], wrapped[560], ci[16];
		struct pb_writer iw, ow, cw;
		u8 i;

		pb_winit(&iw, inner, sizeof(inner));
		pb_wfield_len(&iw, 1, (const u8 *)"US", 2);
		for (i = 0; i < 65; i++) {
			pb_winit(&cw, ci, sizeof(ci));
			pb_wfield_u32(&cw, 1, 2400 + i);
			pb_wfield_len(&iw, 3, ci, cw.len);
		}
		/* GetRegulatoryDomainResponse{reg_domain=1}. */
		pb_winit(&ow, wrapped, sizeof(wrapped));
		pb_wfield_len(&ow, 1, inner, iw.len);
		CHECK_EQ(e80211_decode_reg_domain(wrapped, ow.len, &dom), 0,
			 "overflow decode");
		CHECK_EQ(dom.n_channels, E80211_REG_CHANNEL_MAX, "clamped 64");
	}
}

static void test_req_get_iface_status(void)
{
	u8 buf[16];
	size_t len;
	/* WifiMgmtRequest{request_id=GET_IFACE_STATUS(12),
	 * get_iface_status_req=12: GetInterfaceStatusRequest{iface_index=1}} */
	static const u8 want[6] = {
		0x08, 0x0C,				/* request_id = 12 */
		0x62, 0x02,				/* get_iface_status_req (f12) len 2 */
		0x08, 0x01,				/*  iface_index = 1 */
	};

	CHECK_EQ(e80211_req_get_iface_status(buf, sizeof(buf), &len, 1), 0,
		 "enc");
	CHECK_EQ(len, sizeof(want), "len 6");
	CHECK_BUF(buf, want, sizeof(want), "== get iface status bytes");
}

static void test_roundtrip_iface_status(void)
{
	static const u8 bssid[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
	u8 st_buf[48], gr[64], rbuf[96];
	struct pb_writer sw, gw, rw;
	struct e80211_wifi_response resp;
	struct e80211_iface_status st;

	/* WifiInterfaceStatus{state=CONNECTED(7), bssid, channel=6,
	 * rssi=-50, band=5GHz(2)}; rssi is int32 -> sign-extended 64-bit
	 * varint. */
	pb_winit(&sw, st_buf, sizeof(st_buf));
	pb_wfield_varint(&sw, 1, 7);
	pb_wfield_len(&sw, 4, bssid, sizeof(bssid));
	pb_wfield_u32(&sw, 5, 6);
	pb_wfield_varint(&sw, 8, 0xFFFFFFFFFFFFFFCEull);
	pb_wfield_u32(&sw, 15, 2);

	/* GetInterfaceStatusResponse{status=1} inside
	 * WifiMgmtResponse{request_id=12, get_iface_status_resp=6}. */
	pb_winit(&gw, gr, sizeof(gr));
	pb_wfield_len(&gw, 1, st_buf, sw.len);
	pb_winit(&rw, rbuf, sizeof(rbuf));
	pb_wfield_varint(&rw, 1, 12);
	pb_wfield_len(&rw, E80211_WRESP_GET_IFACE_STATUS, gr, gw.len);

	CHECK_EQ(e80211_decode_wifi_response(rbuf, rw.len, &resp), 0,
		 "envelope");
	CHECK_EQ(resp.payload_field, E80211_WRESP_GET_IFACE_STATUS, "field 6");
	CHECK(resp.iface_status_payload != NULL, "payload captured");
	CHECK_EQ(e80211_decode_iface_status(resp.iface_status_payload,
					    resp.iface_status_payload_len,
					    &st), 0, "decode");
	CHECK_EQ(st.state, 7, "state CONNECTED");
	CHECK(st.bssid_present, "bssid present");
	CHECK_BUF(st.bssid, bssid, sizeof(bssid), "bssid bytes");
	CHECK_EQ(st.channel, 6, "channel 6");
	CHECK_EQ(st.rssi, -50, "rssi -50");
	CHECK_EQ(st.band, 2, "band 5GHz");

	/* A status without bssid leaves bssid_present clear. */
	pb_winit(&sw, st_buf, sizeof(st_buf));
	pb_wfield_varint(&sw, 1, 7);
	pb_winit(&gw, gr, sizeof(gr));
	pb_wfield_len(&gw, 1, st_buf, sw.len);
	CHECK_EQ(e80211_decode_iface_status(gr, gw.len, &st), 0, "decode 2");
	CHECK(!st.bssid_present, "no bssid");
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
	test_req_connect_sae();
	test_req_connect_scan_hint();
	test_req_connect_timeout();
	test_req_disconnect();
	test_roundtrip_connect_result();
	test_roundtrip_disconnect_result();
	test_req_set_ps_config();
	test_req_get_reg_domain();
	test_req_set_reg_domain();
	test_roundtrip_reg_domain();
	test_decode_reg_domain_malformed();
	test_req_get_iface_status();
	test_roundtrip_iface_status();
	printf("test_proto: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}