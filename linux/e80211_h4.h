/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HCI (Bluetooth H4) port — link traffic type E80211_HCI (3) exposed as an
 * exclusive virtual H4 tty for the BlueZ H4 attach tooling (ADR 0005 D3/D5,
 * option A). See e80211_h4.c for the data-path design.
 */
#ifndef E80211_H4_H
#define E80211_H4_H

#include "e80211_types.h"

struct e80211_bus;
struct device;
struct e80211_h4;

/*
 * Claim the HCI port and register the virtual H4 tty. Gated on the
 * negotiated PROTOCOL_INFO mask: without the E80211_HCI bit no port is
 * exposed (ports gate on mask and demonstrated behaviour). Returns the
 * instance, or an ERR_PTR: -ENOENT (mask lacks the HCI type), -EBUSY (type
 * already claimed, or a second instance — the MVP supports one board), or
 * another negative errno from bus/tty registration. `parent` is the sysfs
 * parent for the tty device (may be NULL).
 */
struct e80211_h4 *e80211_h4_register(struct e80211_bus *bus,
				     struct device *parent);

/* Release the port and the tty. Safe with NULL. */
void e80211_h4_unregister(struct e80211_h4 *h4);

#endif /* E80211_H4_H */
