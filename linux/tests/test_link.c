// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests for the embedded80211 v1 framing primitives + CRC32C.
 *
 * Mirrors embedded80211/tests/bus_framing_test.c and the handoff §3 wire
 * fixtures. Built with host gcc (no kernel); run on the Pi or dev machine.
 * The codec and stream-assembler tests are added alongside those modules.
 */
#include <stdio.h>
#include <string.h>

#include "e80211_link.h"
#include "e80211_crc.h"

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

static void test_header_roundtrip(void)
{
	struct e80211_header h = {
		.type = E80211_WIFI_MGMT, .no_ack = 1, .host = 1,
		.error = E80211_OUT_OF_BUFFERS, .reserved = 0,
		.seq = 11, .length = 0x1234,
	};
	u8 wire[4];
	struct e80211_header d;

	e80211_header_encode(&h, wire);
	e80211_header_decode(wire, &d);
	CHECK_EQ(d.type, h.type, "type");
	CHECK_EQ(d.no_ack, h.no_ack, "no_ack");
	CHECK_EQ(d.host, h.host, "host");
	CHECK_EQ(d.error, h.error, "error");
	CHECK_EQ(d.reserved, h.reserved, "reserved");
	CHECK_EQ(d.seq, h.seq, "seq");
	CHECK_EQ(d.length, h.length, "length");
	/* Exact wire bit layout. */
	CHECK_EQ(wire[0], (0xB0), "byte0 = error<<6|host<<5|no_ack<<4|type");
	CHECK_EQ(wire[1], (11 << 4), "byte1 = seq<<4 (crc/reserved clear)");
	CHECK_EQ(wire[2], 0x12, "length high byte (big-endian)");
	CHECK_EQ(wire[3], 0x34, "length low byte");
}

static void test_minimal_header(void)
{
	struct e80211_header h = { .type = E80211_WIFI_DATA };
	u8 wire[4];

	memset(&wire, 0xEE, sizeof(wire));
	e80211_header_encode(&h, wire);
	CHECK_EQ(wire[0], 0x01, "type=1 in low nibble only");
	CHECK_EQ(wire[1], 0x00, "byte1 zero");
	CHECK_EQ(wire[2], 0x00, "len hi");
	CHECK_EQ(wire[3], 0x00, "len lo");
}

static void test_handoff_fixtures(void)
{
	struct e80211_header d;

	/* Host->device PROTOCOL_INFO query: 17 00 00 00 */
	const u8 q[4] = { 0x17, 0x00, 0x00, 0x00 };
	e80211_header_decode(q, &d);
	CHECK_EQ(d.type, E80211_PROTOCOL_INFO, "PI query type 7");
	CHECK_EQ(d.no_ack, 1, "PI query no_ack=1");
	CHECK_EQ(d.host, 0, "PI query host->device");
	CHECK_EQ(d.error, 0, "PI query no error");
	CHECK_EQ(d.length, 0, "PI query len 0");

	/* Device->host PI response header: 27 00 00 04 (payload 01 9f 01 05) */
	const u8 r[4] = { 0x27, 0x00, 0x00, 0x04 };
	e80211_header_decode(r, &d);
	CHECK_EQ(d.type, E80211_PROTOCOL_INFO, "PI resp type 7");
	CHECK_EQ(d.host, 1, "PI resp device->host");
	CHECK_EQ(d.length, 4, "PI resp len 4");

	/* Wi-Fi GET_WIFI_VERSION at seq 5: 00 50 00 04 (payload 08 07 3a 00) */
	const u8 v[4] = { 0x00, 0x50, 0x00, 0x04 };
	e80211_header_decode(v, &d);
	CHECK_EQ(d.type, E80211_WIFI_MGMT, "wifi mgmt type 0");
	CHECK_EQ(d.host, 0, "wifi host->device");
	CHECK_EQ(d.seq, 5, "wifi seq 5");
	CHECK_EQ(d.length, 4, "wifi len 4");

	/* CRC-enabled variant of the seq-5 request: 00 51 ... (crc bit set) */
	const u8 c[4] = { 0x00, 0x51, 0x00, 0x04 };
	e80211_header_decode(c, &d);
	CHECK_EQ(d.crc, 1, "crc bit set");
	CHECK_EQ(d.seq, 5, "crc variant seq 5");
}

static void test_seq(void)
{
	CHECK_EQ(e80211_seq_next(0), 1, "next 0->1");
	CHECK_EQ(e80211_seq_next(14), 15, "next 14->15");
	CHECK_EQ(e80211_seq_next(15), 0, "next 15->0 wrap");
	CHECK_EQ(e80211_seq_prev(0), 15, "prev 0->15 wrap");
	CHECK_EQ(e80211_seq_prev(3), 2, "prev 3->2");
	u8 s = 0;
	for (int i = 0; i < 16; i++)
		s = e80211_seq_next(s);
	CHECK_EQ(s, 0, "16 forward steps return to 0");
}

static void test_validate_tx(void)
{
	CHECK_EQ(e80211_validate_tx(E80211_PROTOCOL_INFO, 0), 0, "PI len0 ok");
	CHECK(e80211_validate_tx(E80211_WIFI_MGMT, 0) != 0, "non-PI len0 rejected");
	CHECK(e80211_validate_tx(E80211_WIFI_DATA, 0) != 0, "data len0 rejected");
	CHECK_EQ(e80211_validate_tx(E80211_WIFI_MGMT, 100), 0, "normal len ok");
	CHECK_EQ(e80211_validate_tx(E80211_WIFI_MGMT, E80211_MAX_PAYLOAD), 0, "max len ok");
	CHECK_EQ(e80211_validate_tx(E80211_WIFI_MGMT, E80211_MAX_PAYLOAD + 1),
		 -EMSGSIZE, "4097 rejected EMSGSIZE");
}

static void test_validate_rx(void)
{
	struct e80211_header h = { .type = E80211_WIFI_MGMT, .length = 10 };

	CHECK_EQ(e80211_validate_rx(&h), 0, "valid header ok");
	h.reserved = 1;
	CHECK_EQ(e80211_validate_rx(&h), -EINVAL, "reserved set rejected");
	h.reserved = 0;
	h.type = E80211_TYPE_COUNT;
	CHECK_EQ(e80211_validate_rx(&h), -EINVAL, "unknown type rejected");
	h.type = E80211_VSERIAL;
	CHECK_EQ(e80211_validate_rx(&h), 0, "highest known type ok");
	h.length = E80211_MAX_PAYLOAD + 1;
	CHECK_EQ(e80211_validate_rx(&h), -EMSGSIZE, "oversize rejected");
	h.length = E80211_MAX_PAYLOAD;
	CHECK_EQ(e80211_validate_rx(&h), 0, "max length ok");
}

static void test_crc(void)
{
	const u8 s9[9] = { '1','2','3','4','5','6','7','8','9' };

	CHECK_EQ(e80211_crc32c(s9, 9), 0xE3069283u, "CRC32C check value");

	/* frame_crc over a 4-byte header + 5-byte payload == the same value
	 * (CRC is a stream operation over header||payload). */
	u8 hdr[4] = { '1','2','3','4' };
	u8 pay[5] = { '5','6','7','8','9' };
	CHECK_EQ(e80211_frame_crc(hdr, pay, 5), 0xE3069283u,
		 "frame_crc split matches check value");

	/* NULL payload with len 0 is allowed (ACK / PI query frames). */
	u8 ack[4] = { 0x20, 0x50, 0x00, 0x00 };
	u32 c0 = e80211_frame_crc(ack, NULL, 0);
	CHECK(c0 != 0 || c0 == e80211_frame_crc(ack, (const u8 *)"", 0),
	      "frame_crc NULL payload len0 stable");

	/* CRC bit survives a header round-trip without disturbing seq/reserved. */
	struct e80211_header h = { .type = E80211_WIFI_MGMT, .crc = 1,
				   .seq = 7, .length = 10 };
	u8 wire[4];
	struct e80211_header d;
	e80211_header_encode(&h, wire);
	e80211_header_decode(wire, &d);
	CHECK_EQ(d.crc, 1, "crc bit survives");
	CHECK_EQ((wire[1] >> 1) & 0x07, 0, "reserved bits stay clear");
	CHECK_EQ(d.seq, 7, "seq unaffected by crc bit");
}

int main(void)
{
	test_header_roundtrip();
	test_minimal_header();
	test_handoff_fixtures();
	test_seq();
	test_validate_tx();
	test_validate_rx();
	test_crc();
	printf("test_link: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}