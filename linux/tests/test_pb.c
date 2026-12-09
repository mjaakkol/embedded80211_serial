// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests for the handwritten protobuf wire primitives. Pinned to the
 * handoff §3 protoc-encoded fixtures:
 *   GET_WIFI_VERSION request payload      -> 08 07 3a 00
 *   GET_PROTOCOL_VERSION reply (1.2)      -> 08 0d 4a 04 08 01 10 02
 * Built with host gcc; run on the Pi or dev machine.
 */
#include <stdio.h>
#include <string.h>

#include "e80211_pb.h"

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

static void test_varint_roundtrip(void)
{
	static const u64 vals[] = {
		0, 1, 127, 128, 300, 16383, 16384,
		0xFFFFFFFFull, 0x123456789ull, 0xFFFFFFFFFFFFFFFFull
	};
	u8 buf[16];

	for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
		struct pb_writer w;
		struct pb_reader r;
		u64 out;

		pb_winit(&w, buf, sizeof(buf));
		CHECK_EQ(pb_wvarint(&w, vals[i]), 0, "encode ok");
		CHECK_EQ(w.overflow, 0, "no overflow");
		pb_rinit(&r, buf, w.len);
		CHECK_EQ(pb_rvarint(&r, &out), 0, "decode ok");
		CHECK_EQ(out, vals[i], "roundtrip");
		CHECK(pb_reof(&r), "fully consumed");
	}
	/* Encoded sizes (LEB128). */
	struct pb_writer w;
	u8 b[16];
	pb_winit(&w, b, sizeof(b)); pb_wvarint(&w, 0);   CHECK_EQ(w.len, 1, "0->1B");
	pb_winit(&w, b, sizeof(b)); pb_wvarint(&w, 127); CHECK_EQ(w.len, 1, "127->1B");
	pb_winit(&w, b, sizeof(b)); pb_wvarint(&w, 128); CHECK_EQ(w.len, 2, "128->2B");
	pb_winit(&w, b, sizeof(b)); pb_wvarint(&w, 300); CHECK_EQ(w.len, 2, "300->2B");
}

static void test_tags(void)
{
	u8 buf[4];
	struct pb_writer w;

	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 1, PB_WIRE_VARINT);
	CHECK_EQ(buf[0], 0x08, "tag(1,varint)=0x08");
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 2, PB_WIRE_VARINT);
	CHECK_EQ(buf[0], 0x10, "tag(2,varint)=0x10");
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 2, PB_WIRE_LEN);
	CHECK_EQ(buf[0], 0x12, "tag(2,len)=0x12");
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 7, PB_WIRE_LEN);
	CHECK_EQ(buf[0], 0x3a, "tag(7,len)=0x3a");
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 9, PB_WIRE_LEN);
	CHECK_EQ(buf[0], 0x4a, "tag(9,len)=0x4a");
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 12, PB_WIRE_LEN);
	CHECK_EQ(buf[0], 0x62, "tag(12,len)=0x62");

	/* Multi-byte tag: field 16 varint -> (16<<3)=128 -> LEB128 0x80 0x01. */
	pb_winit(&w, buf, sizeof(buf)); pb_wtag(&w, 16, PB_WIRE_VARINT);
	CHECK_EQ(w.len, 2, "field16 tag is 2 bytes");
	CHECK_EQ(buf[0], 0x80, "mb tag b0");
	CHECK_EQ(buf[1], 0x01, "mb tag b1");
	struct pb_reader r;
	u32 f, wt;
	pb_rinit(&r, buf, w.len);
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "mb decode");
	CHECK_EQ(f, 16, "mb field");
	CHECK_EQ(wt, PB_WIRE_VARINT, "mb wire");
}

static void test_fixture_get_version_req(void)
{
	u8 buf[16];
	struct pb_writer w;

	pb_winit(&w, buf, sizeof(buf));
	/* WifiMgmtRequest{ request_id=7, get_version_req={} } */
	CHECK_EQ(pb_wfield_varint(&w, 1, 7), 0, "request_id");
	CHECK_EQ(pb_wfield_empty(&w, 7), 0, "get_version_req empty");
	CHECK_EQ(w.len, 4, "payload len 4");
	CHECK(buf[0] == 0x08 && buf[1] == 0x07 && buf[2] == 0x3a &&
	      buf[3] == 0x00, "bytes == 08 07 3a 00");

	/* Decode the fixture back. */
	static const u8 fix[4] = { 0x08, 0x07, 0x3a, 0x00 };
	struct pb_reader r;
	u32 f, wt;
	u64 v;
	const u8 *d;
	size_t n;

	pb_rinit(&r, fix, sizeof(fix));
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "tag1");
	CHECK_EQ(f, 1, "f1");
	CHECK_EQ(wt, PB_WIRE_VARINT, "wt1");
	CHECK_EQ(pb_rvarint(&r, &v), 0, "v1");
	CHECK_EQ(v, 7, "request_id 7");
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "tag2");
	CHECK_EQ(f, 7, "f7");
	CHECK_EQ(wt, PB_WIRE_LEN, "wt2");
	CHECK_EQ(pb_rbytes(&r, &d, &n), 0, "submsg");
	CHECK_EQ(n, 0, "empty submessage");
	CHECK(pb_reof(&r), "consumed");
}

static void test_fixture_protocol_version_resp(void)
{
	static const u8 fix[8] = {
		0x08, 0x0d, 0x4a, 0x04, 0x08, 0x01, 0x10, 0x02
	};
	struct pb_reader r, sub;
	u32 f, wt;
	u64 v;
	const u8 *d;
	size_t n;

	pb_rinit(&r, fix, sizeof(fix));
	/* WifiMgmtResponse.request_id = 13 */
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "req tag");
	CHECK_EQ(f, 1, "req field");
	CHECK_EQ(wt, PB_WIRE_VARINT, "req wire");
	CHECK_EQ(pb_rvarint(&r, &v), 0, "req varint");
	CHECK_EQ(v, 13, "request_id 13");
	/* get_protocol_version_resp = field 9, LEN, 4 bytes */
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "resp tag");
	CHECK_EQ(f, 9, "resp field 9");
	CHECK_EQ(wt, PB_WIRE_LEN, "resp wire");
	CHECK_EQ(pb_rbytes(&r, &d, &n), 0, "resp bytes");
	CHECK_EQ(n, 4, "resp len 4");
	CHECK(pb_reof(&r), "outer consumed");
	/* ProtocolVersionResponse{ major=1 (f1), minor=2 (f2) } */
	pb_rinit(&sub, d, n);
	CHECK_EQ(pb_rtag(&sub, &f, &wt), 0, "sub t1");
	CHECK_EQ(f, 1, "sub f1");
	CHECK_EQ(pb_rvarint(&sub, &v), 0, "sub major");
	CHECK_EQ(v, 1, "major 1");
	CHECK_EQ(pb_rtag(&sub, &f, &wt), 0, "sub t2");
	CHECK_EQ(f, 2, "sub f2");
	CHECK_EQ(pb_rvarint(&sub, &v), 0, "sub minor");
	CHECK_EQ(v, 2, "minor 2");
	CHECK(pb_reof(&sub), "sub consumed");
}

static void test_field_helpers(void)
{
	u8 buf[16];
	struct pb_writer w;
	struct pb_reader r;
	u32 f, wt;
	const u8 *d;
	size_t n;

	/* proto3 elision: u32 == 0 writes nothing. */
	pb_winit(&w, buf, sizeof(buf));
	CHECK_EQ(pb_wfield_u32(&w, 1, 0), 0, "u32 zero ok");
	CHECK_EQ(w.len, 0, "u32 zero elided");
	CHECK_EQ(pb_wfield_u32(&w, 1, 5), 0, "u32 five ok");
	CHECK_EQ(w.len, 2, "u32 five 2 bytes");
	CHECK_EQ(buf[0], 0x08, "u32 five tag");
	CHECK_EQ(buf[1], 5, "u32 five value");

	/* Length-delimited round-trip. */
	pb_winit(&w, buf, sizeof(buf));
	CHECK_EQ(pb_wfield_len(&w, 2, (const u8 *)"Hi", 2), 0, "len field");
	CHECK_EQ(w.len, 4, "len field 4 bytes");
	CHECK(buf[0] == 0x12 && buf[1] == 2 && buf[2] == 'H' && buf[3] == 'i',
	      "len field bytes 12 02 48 69");
	pb_rinit(&r, buf, w.len);
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "rt tag");
	CHECK_EQ(f, 2, "rt f2");
	CHECK_EQ(wt, PB_WIRE_LEN, "rt wt");
	CHECK_EQ(pb_rbytes(&r, &d, &n), 0, "rt bytes");
	CHECK_EQ(n, 2, "rt n");
	CHECK(memcmp(d, "Hi", 2) == 0, "rt content");

	/* Empty embedded message (oneof presence). */
	pb_winit(&w, buf, sizeof(buf));
	CHECK_EQ(pb_wfield_empty(&w, 7), 0, "empty field");
	CHECK_EQ(w.len, 2, "empty 2 bytes");
	CHECK_EQ(buf[0], 0x3a, "empty tag");
	CHECK_EQ(buf[1], 0, "empty len0");
}

static void test_rskip(void)
{
	u8 buf[32];
	struct pb_writer w;

	pb_winit(&w, buf, sizeof(buf));
	pb_wfield_varint(&w, 1, 300);
	pb_wfield_len(&w, 2, (const u8 *)"ab", 2);
	pb_wtag(&w, 3, PB_WIRE_FIXED32);
	pb_wraw(&w, (const u8 *)"\x01\x02\x03\x04", 4);
	pb_wfield_varint(&w, 4, 1);

	struct pb_reader r;
	u32 f, wt;
	u64 v;

	pb_rinit(&r, buf, w.len);
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "s1 tag");
	CHECK_EQ(f, 1, "s1 f");
	CHECK_EQ(pb_rskip(&r, wt), 0, "skip varint");
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "s2 tag");
	CHECK_EQ(f, 2, "s2 f");
	CHECK_EQ(pb_rskip(&r, wt), 0, "skip len");
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "s3 tag");
	CHECK_EQ(f, 3, "s3 f");
	CHECK_EQ(wt, PB_WIRE_FIXED32, "s3 wt");
	CHECK_EQ(pb_rskip(&r, wt), 0, "skip fixed32");
	CHECK_EQ(pb_rtag(&r, &f, &wt), 0, "s4 tag");
	CHECK_EQ(f, 4, "s4 f");
	CHECK_EQ(pb_rvarint(&r, &v), 0, "s4 varint");
	CHECK_EQ(v, 1, "s4 value");
	CHECK(pb_reof(&r), "all consumed");
}

static void test_overflow(void)
{
	u8 buf[2];
	struct pb_writer w;

	pb_winit(&w, buf, sizeof(buf));
	/* tag(1)=1B + varint(300)=2B needs 3B > cap 2. */
	CHECK(pb_wfield_varint(&w, 1, 300) != 0, "overflow reported");
	CHECK_EQ(w.overflow, 1, "overflow flag set");
}

int main(void)
{
	test_varint_roundtrip();
	test_tags();
	test_fixture_get_version_req();
	test_fixture_protocol_version_resp();
	test_field_helpers();
	test_rskip();
	test_overflow();
	printf("test_pb: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}