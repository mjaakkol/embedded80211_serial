// SPDX-License-Identifier: GPL-2.0
/*
 * embedded80211 Linux host — driver core / module skeleton.
 *
 * CRC-32C self-check, the native USB CDC-ACM transport registration (M2),
 * and the M1 link-engine self-test over the in-memory mock (`selftest=1`).
 * Grows into the cfg80211 driver core (wiphy/netdev ownership) in M3.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>

#include "e80211_crc.h"
#include "e80211_mock.h"
#include "e80211_model_test.h"
#include "e80211_usb.h"
#include "e80211_stats.h"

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
	int rc;

	pr_info("embedded80211 linux host: CRC32C(\"123456789\")=0x%08x (%s)\n",
		crc, crc == E80211_CRC_CHECK_WANT ? "match" : "MISMATCH");
	if (crc != E80211_CRC_CHECK_WANT)
		return -EINVAL;

	e80211_stats_init();

	/* Self-tests run before the USB transport registers: they use the
	 * mock / model peers only, and a failing self-test must not leave
	 * the driver registered while the board is probing (module
	 * rollback would race the async probe). */
	if (selftest) {
		rc = e80211_mock_selftest();
		if (rc) {
			e80211_stats_exit();
			/* Module init must return 0 or a negative errno;
			 * a positive failure count would read as success
			 * and leave a half-torn-down module loaded. */
			return -EINVAL;
		}
		rc = e80211_model_selftest();
		if (rc) {
			e80211_stats_exit();
			return -EINVAL;
		}
	}

	rc = e80211_usb_init();
	if (rc) {
		pr_err("embedded80211: USB transport registration failed %d\n",
		       rc);
		e80211_stats_exit();
		return rc;
	}
	return 0;
}

static void __exit e80211_exit(void)
{
	e80211_usb_exit();
	e80211_stats_exit();
	pr_info("embedded80211 linux host: unloaded\n");
}

module_init(e80211_init);
module_exit(e80211_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("embedded80211 contributors");
MODULE_DESCRIPTION("cfg80211_serial Linux host for the embedded80211 radio co-processor");
MODULE_VERSION("0.2");