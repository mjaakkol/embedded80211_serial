/* SPDX-License-Identifier: GPL-2.0 */
/*
 * CRC-32C (Castagnoli) for the embedded80211 v1 link frame trailer.
 *
 * Parameters: poly 0x1EDC6F41 (reflected 0x82F63B78), init 0xFFFFFFFF,
 * refin/refout true, final XOR 0xFFFFFFFF (iSCSI Castagnoli). Check value:
 * "123456789" -> 0xE3069283. This matches Zephyr crc32_c() / serial_frame_crc()
 * (device/serial/serial.c, host/bus.c) and the Rust crc32c crate used by
 * cli_test, so a flagged frame encoded here is accepted by the firmware peer.
 *
 * Implemented self-contained (no CONFIG_CRC32C dependency) and portable
 * (kernel module and userspace test harness).
 */
#ifndef E80211_CRC_H
#define E80211_CRC_H

#include "e80211_types.h"

/* CRC-32C over `len` bytes (init/final XOR applied). */
u32 e80211_crc32c(const u8 *data, size_t len);

/* CRC-32C over the 4 raw header bytes followed by the payload — the value
 * carried in the frame's big-endian trailer. `payload` may be NULL when
 * `len` is 0 (zero-length ACK / PROTOCOL_INFO frames). */
u32 e80211_frame_crc(const u8 hdr[4], const u8 *payload, size_t len);

#endif /* E80211_CRC_H */