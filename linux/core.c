// SPDX-License-Identifier: GPL-2.0
/*
 * embedded80211 Linux host — driver core / module skeleton (M1).
 *
 * Build-and-load skeleton + CRC-32C self-check, plus the M1 link-engine
 * self-test over the in-memory mock transport (enabled with `selftest=1`;
 * insmod fails if any check fails). It grows into the driver core (transport
 * lifecycle, port claims, cfg80211/netdev ownership) in M2/M3.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>

#include "e80211_crc.h"
#include "e80211_mock.h"

#define E80211_CRC_CHECK_WANT 0xE3069283u

static bool selftest;
module_param(selftest, bool, 0444);
MODULE_PARM_DESC(selftest,
		 "run link-engine self-tests over the mock transport at load");

static int __init e80211_init(void)
{
	static const u8 check[9] = {
		'1', '2', '3', '4', '5', '6', '7', '8', '9'
	};
	u32 crc = e80211_crc32c(check, sizeof(check));

	pr_info("embedded80211 linux host: skeleton loaded; CRC32C(\"123456789\")=0x%08x (%s)\n",
		crc, crc == E80211_CRC_CHECK_WANT ? "match" : "MISMATCH");
	if (crc != E80211_CRC_CHECK_WANT)
		return -EINVAL;

	if (selftest)
		return e80211_mock_selftest();

	return 0;
}

static void __exit e80211_exit(void)
{
	pr_info("embedded80211 linux host: skeleton unloaded\n");
}

module_init(e80211_init);
module_exit(e80211_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("embedded80211 contributors");
MODULE_DESCRIPTION("cfg80211_serial Linux host for the embedded80211 radio co-processor");
MODULE_VERSION("0.1");