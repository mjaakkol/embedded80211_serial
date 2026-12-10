/*
 * Test cases for the pure H4 packet validator (device/bt_h4_validate.c).
 *
 * Regression cover for the ACL off-by-one: the firmware used to require
 * len == 6 + dlen for H4 ACL packets; standard H4 (Bluetooth Core Vol 2,
 * Part D/H, and what the Linux host assembler linux/e80211_h4_asm.c
 * emits) is len == 5 + dlen. Every standard ACL packet would have been
 * rejected as "Malformed HCI packet".
 */

#include <zephyr/ztest.h>
#include <errno.h>
#include <string.h>

#include "bt_h4_validate.h"

ZTEST_SUITE(bt_h4_validate, NULL, NULL, NULL, NULL, NULL);

/* HCI_Reset: type | opcode 0x0C03 LE | plen 0 */
static const uint8_t cmd_reset[] = { 0x01, 0x03, 0x0C, 0x00 };

/* ACL: type | handle 0x0001 LE | dlen 3 LE | 3 payload bytes */
static const uint8_t acl_dlen3[] = { 0x02, 0x01, 0x00, 0x03, 0x00,
				     0xAA, 0xBB, 0xCC };

/**
 * @brief CMD packets: total length must equal 4 + plen.
 */
ZTEST(bt_h4_validate, test_cmd)
{
	zassert_equal(bt_h4_validate(cmd_reset, sizeof(cmd_reset)), 0);

	/* plen says 2 but only 1 param byte present -> truncated */
	static const uint8_t cmd_short[] = { 0x01, 0x01, 0x0C, 0x02, 0xAA };

	zassert_equal(bt_h4_validate(cmd_short, sizeof(cmd_short)), -EINVAL);

	/* plen says 1 but 2 param bytes present -> over-long */
	static const uint8_t cmd_long[] = { 0x01, 0x01, 0x0C, 0x01,
					    0xAA, 0xBB };

	zassert_equal(bt_h4_validate(cmd_long, sizeof(cmd_long)), -EINVAL);

	/* header truncated before plen */
	static const uint8_t cmd_tiny[] = { 0x01, 0x03, 0x0C };

	zassert_equal(bt_h4_validate(cmd_tiny, sizeof(cmd_tiny)), -EINVAL);
}

/**
 * @brief ACL packets: standard H4 total length must equal 5 + dlen.
 *
 * Regression: the pre-fix firmware required 6 + dlen, rejecting every
 * standard-H4 ACL packet (the framing the Linux host and kernel
 * hci_uart emit).
 */
ZTEST(bt_h4_validate, test_acl_standard_length)
{
	/* dlen 3, total 8 = 5 + 3: standard H4 — must pass */
	zassert_equal(bt_h4_validate(acl_dlen3, sizeof(acl_dlen3)), 0);

	/* one byte short of 5 + dlen */
	zassert_equal(bt_h4_validate(acl_dlen3, sizeof(acl_dlen3) - 1),
		      -EINVAL);

	/* one byte over 5 + dlen */
	static const uint8_t acl_over[] = { 0x02, 0x01, 0x00, 0x03, 0x00,
					    0xAA, 0xBB, 0xCC, 0xDD };

	zassert_equal(bt_h4_validate(acl_over, sizeof(acl_over)), -EINVAL);

	/* header truncated before dlen */
	static const uint8_t acl_tiny[] = { 0x02, 0x01, 0x00 };

	zassert_equal(bt_h4_validate(acl_tiny, sizeof(acl_tiny)), -EINVAL);

	/* max dlen (0xFFFF) can never fit a real packet */
	static const uint8_t acl_maxdlen[] = { 0x02, 0x01, 0x00,
						0xFF, 0xFF, 0x00 };

	zassert_equal(bt_h4_validate(acl_maxdlen, sizeof(acl_maxdlen)),
		      -EINVAL);
}

/**
 * @brief Only CMD and ACL are accepted on the host -> device path.
 */
ZTEST(bt_h4_validate, test_unsupported_types)
{
	/* SCO (0x03), EVT (0x04), ISO (0x05), unknown (0x00, 0x06) */
	static const uint8_t pkt[] = { 0x03, 0x00, 0x00, 0x00, 0x00 };

	for (uint8_t type = 0; type <= 6; type++) {
		if (type == BT_H4_CMD || type == BT_H4_ACL) {
			continue;
		}
		uint8_t buf[sizeof(pkt)];

		memcpy(buf, pkt, sizeof(buf));
		buf[0] = type;
		zassert_equal(bt_h4_validate(buf, sizeof(buf)), -EINVAL,
			      "type 0x%02x must be rejected", type);
	}
}