// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests for the incremental v1 frame assembler (e80211_stream).
 * Covers handoff M1 "every byte split, concatenation, max/oversize" for the
 * serial reassembly path. Built with host gcc; run on the Pi or dev machine.
 */
#include <stdio.h>
#include <string.h>

#include "e80211_link.h"
#include "e80211_crc.h"
#include "e80211_stream.h"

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

/* Frame collector. */
#define MAX_COLLECTED 8
static u8  col_frame[MAX_COLLECTED][E80211_MAX_FRAME];
static size_t col_len[MAX_COLLECTED];
static struct e80211_header col_hdr[MAX_COLLECTED];
static int col_n;

static int cb_collect(const struct e80211_header *hdr, const u8 *frame,
		      size_t len, void *user)
{
	(void)user;
	if (col_n < MAX_COLLECTED) {
		col_hdr[col_n] = *hdr;
		col_len[col_n] = len;
		memcpy(col_frame[col_n], frame, len);
		col_n++;
	}
	return 0;
}

static void collect_reset(void) { col_n = 0; }

static u8 fbuf[E80211_MAX_FRAME];

/* Feed a whole buffer, optionally one byte at a time. */
static void feed_all(struct e80211_stream *s, const u8 *data, size_t len,
		     int one_byte_at_a_time)
{
	if (!one_byte_at_a_time) {
		e80211_stream_feed(s, data, len, cb_collect, NULL, fbuf,
				   sizeof(fbuf));
	} else {
		for (size_t i = 0; i < len; i++)
			e80211_stream_feed(s, data + i, 1, cb_collect, NULL,
					   fbuf, sizeof(fbuf));
	}
}

static void test_single_frame(void)
{
	struct e80211_stream s;
	/* Device->host PROTOCOL_INFO response: header + 4-byte payload. */
	const u8 f[8] = { 0x27, 0x00, 0x00, 0x04, 0x01, 0x9f, 0x01, 0x05 };

	e80211_stream_init(&s);
	collect_reset();
	feed_all(&s, f, sizeof(f), 0);
	CHECK_EQ(col_n, 1, "one frame delivered");
	CHECK_EQ(col_len[0], 8, "frame len 8");
	CHECK_EQ(col_hdr[0].type, E80211_PROTOCOL_INFO, "type PI");
	CHECK_EQ(col_hdr[0].host, 1, "host bit set");
	CHECK_EQ(col_hdr[0].length, 4, "payload len 4");
	CHECK_EQ(s.frames, 1, "parser frames counter");
	/* Serialized frame must equal the input bytes. */
	CHECK(memcmp(col_frame[0], f, 8) == 0, "frame bytes preserved");
}

static void test_byte_split(void)
{
	struct e80211_stream s;
	const u8 f[8] = { 0x27, 0x00, 0x00, 0x04, 0x01, 0x9f, 0x01, 0x05 };

	/* Every possible single split point must reassemble identically. */
	for (size_t split = 1; split < sizeof(f); split++) {
		e80211_stream_init(&s);
		collect_reset();
		e80211_stream_feed(&s, f, split, cb_collect, NULL, fbuf,
				   sizeof(fbuf));
		e80211_stream_feed(&s, f + split, sizeof(f) - split,
				   cb_collect, NULL, fbuf, sizeof(fbuf));
		CHECK_EQ(col_n, 1, "one frame after split");
		CHECK(col_len[0] == 8 && memcmp(col_frame[0], f, 8) == 0,
		      "split frame bytes preserved");
	}
	/* Also one byte at a time. */
	e80211_stream_init(&s);
	collect_reset();
	feed_all(&s, f, sizeof(f), 1);
	CHECK_EQ(col_n, 1, "one frame byte-at-a-time");
	CHECK_EQ(col_len[0], 8, "byte-split len 8");
}

static void test_concatenation(void)
{
	struct e80211_stream s;
	const u8 a[8] = { 0x27, 0x00, 0x00, 0x04, 0x01, 0x9f, 0x01, 0x05 };
	const u8 b[4] = { 0x20, 0x50, 0x00, 0x00 }; /* zero-length ACK */
	u8 buf[12];

	memcpy(buf, a, sizeof(a));
	memcpy(buf + sizeof(a), b, sizeof(b));
	e80211_stream_init(&s);
	collect_reset();
	e80211_stream_feed(&s, buf, sizeof(buf), cb_collect, NULL, fbuf,
			   sizeof(fbuf));
	CHECK_EQ(col_n, 2, "two frames from one feed");
	CHECK_EQ(col_len[0], 8, "first frame len");
	CHECK_EQ(col_hdr[0].type, E80211_PROTOCOL_INFO, "first type");
	CHECK_EQ(col_len[1], 4, "second frame len (zero payload)");
	CHECK_EQ(col_hdr[1].type, E80211_WIFI_MGMT, "second type");
	CHECK_EQ(col_hdr[1].length, 0, "second zero length");
}

static void test_crc_frame(void)
{
	struct e80211_stream s;
	struct e80211_header h = {
		.type = E80211_WIFI_MGMT, .no_ack = 1, .host = 0,
		.error = 0, .crc = 1, .reserved = 0, .seq = 5, .length = 4,
	};
	u8 wire[4];
	u8 payload[4] = { 0x08, 0x07, 0x3a, 0x00 };
	u8 frame[4 + 4 + 4];
	u32 crc;

	e80211_header_encode(&h, wire);
	crc = e80211_frame_crc(wire, payload, 4);
	frame[0] = wire[0]; frame[1] = wire[1];
	frame[2] = wire[2]; frame[3] = wire[3];
	memcpy(frame + 4, payload, 4);
	frame[8] = (u8)(crc >> 24); frame[9] = (u8)(crc >> 16);
	frame[10] = (u8)(crc >> 8); frame[11] = (u8)crc;

	e80211_stream_init(&s);
	collect_reset();
	e80211_stream_feed(&s, frame, sizeof(frame), cb_collect, NULL, fbuf,
			   sizeof(fbuf));
	CHECK_EQ(col_n, 1, "crc frame delivered");
	CHECK_EQ(col_len[0], 12, "crc frame len = 4+4+4");
	CHECK_EQ(col_hdr[0].crc, 1, "crc bit seen");
	CHECK(memcmp(col_frame[0], frame, 12) == 0, "crc frame bytes intact");
}

static void test_max_payload(void)
{
	struct e80211_stream s;
	struct e80211_header h = {
		.type = E80211_WIFI_DATA, .host = 0, .seq = 3,
		.length = E80211_MAX_PAYLOAD,
	};
	u8 wire[4];
	static u8 payload[E80211_MAX_PAYLOAD];
	u8 *frame;

	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = (u8)(i & 0xFF);
	e80211_header_encode(&h, wire);
	frame = fbuf; /* reuse a big buffer for input */
	frame[0] = wire[0]; frame[1] = wire[1];
	frame[2] = wire[2]; frame[3] = wire[3];
	memcpy(frame + 4, payload, E80211_MAX_PAYLOAD);

	e80211_stream_init(&s);
	collect_reset();
	e80211_stream_feed(&s, frame, 4 + E80211_MAX_PAYLOAD, cb_collect,
			   NULL, col_frame[0], E80211_MAX_FRAME);
	CHECK_EQ(col_n, 1, "max-payload frame delivered");
	CHECK_EQ(col_len[0], 4 + E80211_MAX_PAYLOAD, "max frame len");
	CHECK_EQ(col_hdr[0].length, E80211_MAX_PAYLOAD, "max length field");
}

static void test_oversize_resync(void)
{
	struct e80211_stream s;
	/* length = 4097 (0x1001) > max: desync. Header bytes only. */
	const u8 bad[4] = { 0x01, 0x00, 0x10, 0x01 };
	const u8 good[4] = { 0x20, 0x50, 0x00, 0x00 }; /* zero-len ACK */

	e80211_stream_init(&s);
	collect_reset();
	e80211_stream_feed(&s, bad, sizeof(bad), cb_collect, NULL, fbuf,
			   sizeof(fbuf));
	CHECK_EQ(s.state, E80211_STREAM_ERROR, "oversize latches ERROR");
	CHECK_EQ(s.oversize, 1, "oversize counted");
	CHECK_EQ(col_n, 0, "no frame delivered for oversize");
	/* Bytes after ERROR are discarded until reset. */
	e80211_stream_feed(&s, good, sizeof(good), cb_collect, NULL, fbuf,
			   sizeof(fbuf));
	CHECK_EQ(col_n, 0, "discarded while ERROR");
	e80211_stream_reset(&s);
	e80211_stream_feed(&s, good, sizeof(good), cb_collect, NULL, fbuf,
			   sizeof(fbuf));
	CHECK_EQ(col_n, 1, "recovers after reset");
	CHECK_EQ(col_hdr[0].type, E80211_WIFI_MGMT, "recovered frame type");
}

int main(void)
{
	test_single_frame();
	test_byte_split();
	test_concatenation();
	test_crc_frame();
	test_max_payload();
	test_oversize_resync();
	printf("test_stream: %d checks, %d failures -> %s\n",
	       checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}