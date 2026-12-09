// SPDX-License-Identifier: GPL-2.0
#include "e80211_crc.h"

/* Reflected CRC-32C (Castagnoli) polynomial. */
#define CRC32C_POLY_REFLECTED 0x82F63B78u

/* Running CRC over `len` bytes starting from `crc` (no init/final XOR).
 * Splitting the header and payload through one state avoids a concatenation
 * copy on the 4 KiB data path. */
static u32 crc32c_step(u32 crc, const u8 *data, size_t len)
{
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1u)
				crc = (crc >> 1) ^ CRC32C_POLY_REFLECTED;
			else
				crc >>= 1;
		}
	}
	return crc;
}

u32 e80211_crc32c(const u8 *data, size_t len)
{
	return crc32c_step(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}

u32 e80211_frame_crc(const u8 hdr[4], const u8 *payload, size_t len)
{
	u32 crc = 0xFFFFFFFFu;

	crc = crc32c_step(crc, hdr, 4);
	if (len > 0)
		crc = crc32c_step(crc, payload, len);
	return crc ^ 0xFFFFFFFFu;
}