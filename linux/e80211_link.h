/* SPDX-License-Identifier: GPL-2.0 */
/*
 * embedded80211 v1 link framing — pure primitives.
 *
 * Shared by the kernel module and the userspace test harness (no kernel or
 * libc dependencies beyond the integer/errno types in e80211_types.h).
 *
 * Wire contract (mirrors embedded80211/zephyr/include/embedded80211/
 * {serial,bus}.h and cli_test/src/protocol.rs; see handoff §3):
 *
 *   byte0: type(0..3) | no_ack(4) | host(5) | error(6..7)
 *   byte1: crc(0) | reserved(1..3, zero) | seq(4..7)
 *   byte2..3: payload length, big-endian (0..4096)
 *   payload, then when crc is set a 4-byte big-endian CRC32C over the four
 *   raw header bytes and the payload. Maximum encoded frame = 4104 bytes.
 *
 * The serial wire carries exactly the declared payload bytes — no on-wire
 * alignment padding. V1 has no sync delimiter.
 */
#ifndef E80211_LINK_H
#define E80211_LINK_H

#include "e80211_types.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

#define E80211_PROTOCOL_VERSION	1u
#define E80211_MAX_PAYLOAD	4096u
#define E80211_SEQ_MAX		15u
#define E80211_HEADER_LEN	4u
#define E80211_CRC_LEN		4u
#define E80211_MAX_FRAME	(E80211_HEADER_LEN + E80211_MAX_PAYLOAD + \
				 E80211_CRC_LEN)

/* Traffic types (serial.h SerialType). 5/6 are reserved; the sentinel is
 * one past the highest assigned type. */
enum e80211_serial_type {
	E80211_WIFI_MGMT	= 0,
	E80211_WIFI_DATA	= 1,
	E80211_NET_IF_MGMT	= 2,
	E80211_HCI		= 3,
	E80211_THREAD		= 4,
	E80211_NET_OFFLOADING	= 5,
	E80211_AT_CMD		= 6,
	E80211_PROTOCOL_INFO	= 7,
	E80211_VSERIAL		= 8,
	E80211_TYPE_COUNT	= 9
};

/* Link error codes (serial.h ErrorType), 2-bit field. */
enum e80211_link_error {
	E80211_NO_ERROR		= 0,
	E80211_INCORRECT_SEQUENCE	= 1,
	E80211_OUT_OF_BUFFERS	= 2,
	E80211_LENGTH_TOO_LONG	= 3	/* also: unknown command, CRC failure */
};

struct e80211_header {
	u8	type;
	u8	no_ack;
	u8	host;		/* 1 = device->host */
	u8	error;
	u8	crc;
	u8	reserved;
	u8	seq;
	u16	length;		/* payload length, host byte order */
};

static inline void e80211_header_encode(const struct e80211_header *h,
					u8 out[4])
{
	out[0] = (u8)((h->error << 6) | (h->host << 5) |
		      (h->no_ack << 4) | (h->type & 0x0Fu));
	out[1] = (u8)((h->seq << 4) | (h->reserved & 0x0Eu) | (h->crc & 0x01u));
	out[2] = (u8)(h->length >> 8);
	out[3] = (u8)(h->length & 0xFFu);
}

static inline void e80211_header_decode(const u8 in[4],
					struct e80211_header *h)
{
	h->type		= in[0] & 0x0Fu;
	h->no_ack	= (in[0] >> 4) & 0x1u;
	h->host		= (in[0] >> 5) & 0x1u;
	h->error	= (in[0] >> 6) & 0x3u;
	h->crc		= in[1] & 0x01u;
	h->reserved	= (in[1] >> 1) & 0x07u;
	h->seq		= (in[1] >> 4) & 0x0Fu;
	h->length	= (u16)(((u16)in[2] << 8) | in[3]);
}

static inline u8 e80211_seq_next(u8 seq)
{
	return (seq >= E80211_SEQ_MAX) ? 0u : (u8)(seq + 1u);
}

static inline u8 e80211_seq_prev(u8 seq)
{
	return (seq == 0u) ? (u8)E80211_SEQ_MAX : (u8)(seq - 1u);
}

/* Host->device (TX) validation. Length 0 is legal only for a PROTOCOL_INFO
 * query. Returns 0 or a negative errno. */
static inline int e80211_validate_tx(u8 type, u16 len)
{
	if (len > E80211_MAX_PAYLOAD)
		return -EMSGSIZE;
	if (len == 0u && type != E80211_PROTOCOL_INFO)
		return -EINVAL;
	return 0;
}

/* Device->host (RX) header validation: reserved bits zero, known type,
 * length in range. Returns 0 or a negative errno. */
static inline int e80211_validate_rx(const struct e80211_header *h)
{
	if (h->reserved != 0u)
		return -EINVAL;
	if (h->type >= E80211_TYPE_COUNT)
		return -EINVAL;
	if (h->length > E80211_MAX_PAYLOAD)
		return -EMSGSIZE;
	return 0;
}

#endif /* E80211_LINK_H */