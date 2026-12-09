/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cfg80211 station interface for the embedded80211 radio co-processor (M3).
 *
 * One full-MAC cfg80211 wiphy + one station Ethernet netdev (MTU 1500, the
 * peer's enumerated MAC). The wildcard scan (.scan -> WifiScanRequest with
 * params absent) reports BSS entries from the batched scan_done notification
 * via cfg80211_inform_bss(), then finishes with cfg80211_scan_done() exactly
 * once (success, timeout, or teardown). Firmware owns scan/assoc/crypto; the
 * driver only ferries management and fabricates minimal BSS entries (no IEs).
 */
#ifndef E80211_CFG80211_H
#define E80211_CFG80211_H

#include "e80211_types.h"

struct e80211_bus;
struct e80211_cfg80211;

/* Register the station wiphy + Ethernet netdev for the peer Wi-Fi interface.
 * `mac` is the 6-byte peer MAC, `peer_ifindex` the 1-based peer index. Returns
 * the context or an ERR_PTR. Call on link-up after NET_IF enumeration. */
struct e80211_cfg80211 *e80211_cfg80211_register(struct e80211_bus *bus,
						 const u8 *mac,
						 u32 peer_ifindex);
/* Unregister: aborts any in-flight scan (cfg80211_scan_done once), tears down
 * the netdev + wiphy, releases the WIFI_MGMT port. */
void e80211_cfg80211_unregister(struct e80211_cfg80211 *cfg);

#endif /* E80211_CFG80211_H */