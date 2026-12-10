// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests for the H4 packet assembler (e80211_h4_asm.c).
 *
 * Covers: single-packet CMD/ACL, byte-at-a-time partial writes, multiple
 * packets per write, a packet split across writes, host-disallowed type
 * bytes (-EINVAL), over-size ACL (-EMSGSIZE), the 512-byte boundary, and
 * accumulator reset semantics after errors.
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>

#include "e80211_h4_asm.h"

#define MAX_PKTS 8

struct collector {
	u8	 pkts[MAX_PKTS][E80211_H4_MAX_PKT];
	size_t len[MAX_PKTS];
	int	 n;
};

static void collect_cb(const u8 *pkt, size_t pkt_len, void *user)
{
	struct collector *c = user;

	if (c->n >= MAX_PKTS) {
		fprintf(stderr, "test: packet overflow\n");
		exit(1);
	}
	memcpy(c->pkts[c->n], pkt, pkt_len);
	c->len[c->n] = pkt_len;
	c->n++;
}

static int failures;

#define CHECK(cond, ...) do {						\
	if (!(cond)) {							\
		failures++;						\
		printf("FAIL %s:%d: ", __FILE__, __LINE__);		\
		printf(__VA_ARGS__);					\
		printf("\n");						\
	}								\
} while (0)

static void test_cmd_single(void)
{
	/* HCI Reset: CMD, opcode 0x1003 (LE: 03 10), plen 0. */
	static const u8 req[] = { 0x01, 0x03, 0x10, 0x00 };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	rc = e80211_h4_asm_feed(&a, req, sizeof(req), collect_cb, &c);
	CHECK(rc == 0, "cmd feed rc=%d", rc);
	CHECK(c.n == 1, "cmd packets=%d", c.n);
	CHECK(c.n == 1 && c.len[0] == sizeof(req) &&
	      memcmp(c.pkts[0], req, sizeof(req)) == 0, "cmd bytes mismatch");
}

static void test_acl_single(void)
{
	/* ACL: handle/flags 0x0000, dlen 2, payload AA BB. */
	static const u8 req[] = { 0x02, 0x00, 0x00, 0x02, 0x00, 0xAA, 0xBB };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	rc = e80211_h4_asm_feed(&a, req, sizeof(req), collect_cb, &c);
	CHECK(rc == 0, "acl feed rc=%d", rc);
	CHECK(c.n == 1, "acl packets=%d", c.n);
	CHECK(c.n == 1 && c.len[0] == sizeof(req) &&
	      memcmp(c.pkts[0], req, sizeof(req)) == 0, "acl bytes mismatch");
}

static void test_partial_writes(void)
{
	/* Read Local Version (opcode 0x1001, plen 0) fed byte at a time:
	 * exactly one packet, emitted on the final byte. */
	static const u8 req[] = { 0x01, 0x01, 0x10, 0x00 };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	size_t i;
	int rc;

	for (i = 0; i < sizeof(req); i++) {
		rc = e80211_h4_asm_feed(&a, &req[i], 1, collect_cb, &c);
		CHECK(rc == 0, "partial[%zu] rc=%d", i, rc);
		if (i + 1 < sizeof(req))
			CHECK(c.n == 0, "partial[%zu] emitted early (n=%d)",
			      i, c.n);
	}
	CHECK(c.n == 1, "partial packets=%d", c.n);
	CHECK(c.n == 1 && memcmp(c.pkts[0], req, sizeof(req)) == 0,
	      "partial bytes mismatch");
	CHECK(a.len == 0 && a.total == 0, "partial accumulator not reset");
}

static void test_split_packet(void)
{
	/* One ACL packet split 3 + rest across two writes. */
	static const u8 req[] = { 0x02, 0x01, 0x00, 0x03, 0x00, 1, 2, 3 };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	rc = e80211_h4_asm_feed(&a, req, 3, collect_cb, &c);
	CHECK(rc == 0 && c.n == 0, "split first half rc=%d n=%d", rc, c.n);
	rc = e80211_h4_asm_feed(&a, req + 3, sizeof(req) - 3, collect_cb, &c);
	CHECK(rc == 0, "split second half rc=%d", rc);
	CHECK(c.n == 1 && c.len[0] == sizeof(req) &&
	      memcmp(c.pkts[0], req, sizeof(req)) == 0, "split bytes mismatch");
}

static void test_multi_packet_write(void)
{
	/* CMD + ACL in a single write -> two packets, in order. */
	static const u8 cmd[] = { 0x01, 0x03, 0x10, 0x00 };
	static const u8 acl[] = { 0x02, 0x00, 0x00, 0x01, 0x00, 0x42 };
	u8 both[sizeof(cmd) + sizeof(acl)];
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	memcpy(both, cmd, sizeof(cmd));
	memcpy(both + sizeof(cmd), acl, sizeof(acl));
	rc = e80211_h4_asm_feed(&a, both, sizeof(both), collect_cb, &c);
	CHECK(rc == 0, "multi rc=%d", rc);
	CHECK(c.n == 2, "multi packets=%d", c.n);
	CHECK(c.n == 2 && c.len[0] == sizeof(cmd) &&
	      memcmp(c.pkts[0], cmd, sizeof(cmd)) == 0, "multi pkt0 mismatch");
	CHECK(c.n == 2 && c.len[1] == sizeof(acl) &&
	      memcmp(c.pkts[1], acl, sizeof(acl)) == 0, "multi pkt1 mismatch");
}

static void test_bad_type(void)
{
	/* Host may not send EVT (0x04): -EINVAL, accumulator reset, and a
	 * following valid packet still assembles. */
	static const u8 evt[] = { 0x04, 0x0e, 0x04, 0x01, 0x02, 0x03 };
	static const u8 cmd[] = { 0x01, 0x03, 0x10, 0x00 };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	rc = e80211_h4_asm_feed(&a, evt, sizeof(evt), collect_cb, &c);
	CHECK(rc == -EINVAL, "bad type rc=%d (want -EINVAL)", rc);
	CHECK(c.n == 0, "bad type emitted %d", c.n);
	CHECK(a.len == 0 && a.total == 0, "bad type accumulator not reset");

	rc = e80211_h4_asm_feed(&a, cmd, sizeof(cmd), collect_cb, &c);
	CHECK(rc == 0 && c.n == 1, "post-bad-type rc=%d n=%d", rc, c.n);
}

static void test_oversize_and_boundary(void)
{
	u8 big[5 + 600];
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	/* dlen 600 -> 605 total > 512: -EMSGSIZE + reset. */
	big[0] = 0x02;
	big[1] = 0x00;
	big[2] = 0x00;
	big[3] = 600 & 0xff;
	big[4] = 600 >> 8;
	memset(big + 5, 0x5A, 600);
	rc = e80211_h4_asm_feed(&a, big, 5, collect_cb, &c);
	CHECK(rc == -EMSGSIZE, "oversize header rc=%d (want -EMSGSIZE)", rc);
	CHECK(a.len == 0 && a.total == 0, "oversize accumulator not reset");

	/* Boundary: dlen 507 -> exactly 512 total: accepted. */
	struct e80211_h4_asm b = {0};
	struct collector d = {0};
	u8 edge[5 + 507];

	edge[0] = 0x02;
	edge[1] = 0x00;
	edge[2] = 0x00;
	edge[3] = 507 & 0xff;
	edge[4] = 507 >> 8;
	memset(edge + 5, 0xA5, 507);
	rc = e80211_h4_asm_feed(&b, edge, sizeof(edge), collect_cb, &d);
	CHECK(rc == 0, "boundary rc=%d", rc);
	CHECK(d.n == 1 && d.len[0] == E80211_H4_MAX_PKT,
	      "boundary packets=%d len=%zu (want 1/512)", d.n,
	      d.n ? d.len[0] : 0);

	/* dlen 508 -> 513: rejected. */
	edge[3] = 508 & 0xff;
	edge[4] = 508 >> 8;
	struct e80211_h4_asm e = {0};
	struct collector f = {0};

	rc = e80211_h4_asm_feed(&e, edge, 5, collect_cb, &f);
	CHECK(rc == -EMSGSIZE, "over-boundary rc=%d (want -EMSGSIZE)", rc);
}

static void test_reset_mid_packet(void)
{
	/* A partial packet discarded by reset must not corrupt the next. */
	static const u8 partial[] = { 0x02, 0x01, 0x00 };
	static const u8 cmd[] = { 0x01, 0x03, 0x10, 0x00 };
	struct e80211_h4_asm a = {0};
	struct collector c = {0};
	int rc;

	rc = e80211_h4_asm_feed(&a, partial, sizeof(partial), collect_cb, &c);
	CHECK(rc == 0 && c.n == 0, "mid-packet rc=%d n=%d", rc, c.n);
	e80211_h4_asm_reset(&a);
	rc = e80211_h4_asm_feed(&a, cmd, sizeof(cmd), collect_cb, &c);
	CHECK(rc == 0 && c.n == 1, "post-reset rc=%d n=%d", rc, c.n);
	CHECK(c.n == 1 && memcmp(c.pkts[0], cmd, sizeof(cmd)) == 0,
	      "post-reset bytes mismatch");
}

int main(void)
{
	test_cmd_single();
	test_acl_single();
	test_partial_writes();
	test_split_packet();
	test_multi_packet_write();
	test_bad_type();
	test_oversize_and_boundary();
	test_reset_mid_packet();

	if (failures) {
		printf("test_h4: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_h4: all PASS\n");
	return 0;
}
