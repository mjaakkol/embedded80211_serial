// SPDX-License-Identifier: GPL-2.0
/*
 * H4 packet assembler — see e80211_h4_asm.h for the contract.
 */
#ifdef __KERNEL__
#include <linux/string.h>
#include <linux/errno.h>
#else
#include <string.h>
#include <errno.h>
#endif

#include "e80211_h4_asm.h"

void e80211_h4_asm_reset(struct e80211_h4_asm *a)
{
	a->len = 0;
	a->total = 0;
}

int e80211_h4_asm_feed(struct e80211_h4_asm *a, const u8 *data, size_t len,
		       void (*cb)(const u8 *pkt, size_t pkt_len, void *user),
		       void *user)
{
	while (len > 0) {
		size_t take;

		if (a->total == 0) {
			/* Header phase: type byte first, then the
			 * type-specific length field (CMD header 4 bytes,
			 * ACL header 5 bytes). A partial header simply
			 * waits for more bytes. */
			if (a->len == 0 && data[0] != E80211_H4_CMD &&
			    data[0] != E80211_H4_ACL) {
				e80211_h4_asm_reset(a);
				return -EINVAL;
			}
			a->buf[a->len++] = *data++;
			len--;
			if (a->buf[0] == E80211_H4_CMD) {
				if (a->len < 4)
					continue;
				a->total = 4u + a->buf[3];
			} else {
				if (a->len < 5)
					continue;
				a->total = 5u + (u16)a->buf[3] +
					   ((u16)a->buf[4] << 8);
			}
			if (a->total > E80211_H4_MAX_PKT) {
				e80211_h4_asm_reset(a);
				return -EMSGSIZE;
			}
			/* Fall through: total is now known. */
		}

		take = a->total - a->len;
		if (take > len)
			take = len;
		memcpy(a->buf + a->len, data, take);
		a->len += take;
		data += take;
		len -= take;

		if (a->len == a->total) {
			cb(a->buf, a->total, user);
			e80211_h4_asm_reset(a);
		}
	}
	return 0;
}
