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
	printf("test_proto: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}