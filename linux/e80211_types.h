/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Common integer types for the embedded80211 Linux host.
 *
 * The framing / CRC / codec primitives are pure logic shared between the
 * kernel module and the userspace test harness, so the type includes are
 * split on __KERNEL__ (defined for every kernel build).
 */
#ifndef E80211_TYPES_H
#define E80211_TYPES_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#include <stddef.h>
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;
#endif

#endif /* E80211_TYPES_H */