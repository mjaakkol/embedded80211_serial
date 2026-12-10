/*
 * bt_h4_validate.c - see bt_h4_validate.h for the contract.
 */
#include <errno.h>

#include "bt_h4_validate.h"

/* Little-endian 16-bit read; byte-wise so the pure module stays
 * dependency-free and alignment-safe (the dlen field offset within the
 * frame buffer is not guaranteed to be 2-byte aligned). */
static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[1] << 8 | p[0]);
}

int bt_h4_validate(const uint8_t *pkt, size_t len)
{
	switch (pkt[0]) {
	case BT_H4_CMD: {
		/* type(1) + opcode(2) + plen(1) + plen params */
		if (len < 4) {
			return -EINVAL;
		}
		return (len == 4U + pkt[3]) ? 0 : -EINVAL;
	}
	case BT_H4_ACL: {
		/* type(1) + handle/flags(2) + dlen(2) + dlen payload.
		 * The pre-fix firmware checked 6 + dlen here — an
		 * off-by-one that rejected every standard-H4 ACL packet
		 * the Linux host assembler emits. */
		if (len < 5) {
			return -EINVAL;
		}
		return (len == 5U + get_le16(&pkt[3])) ? 0 : -EINVAL;
	}
	default:
		/* SCO / EVT / ISO / unknown: host->device path carries
		 * CMD and ACL only. */
		return -EINVAL;
	}
}