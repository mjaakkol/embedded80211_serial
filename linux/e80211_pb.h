/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Minimal protobuf wire-format primitives for the embedded80211 Linux host.
 *
 * Handwritten kernel-native codec (handoff R11): the build target cannot run
 * the nanopb generator (no google.protobuf / pip / go on the Pi), so the two
 * schemas (protos/wifi.proto, protos/network_interface.proto) are encoded and
 * decoded here with pure, portable primitives — no libc, no kernel APIs beyond
 * e80211_types.h, validated against protoc-encoded fixtures.
 *
 * Proto3 semantics: scalar fields equal to their default (0/empty/false) are
 * omitted from the wire by the field helpers below; oneof members and embedded
 * messages are written explicitly by the message codecs.
 */
#ifndef E80211_PB_H
#define E80211_PB_H

#include "e80211_types.h"

#define PB_WIRE_VARINT	0u
#define PB_WIRE_FIXED64	1u
#define PB_WIRE_LEN	2u
#define PB_WIRE_FIXED32	5u

struct pb_writer {
	u8	*buf;
	size_t	cap;
	size_t	len;
	int	overflow;	/* set on buffer overrun; writes then fail */
};

struct pb_reader {
	const u8 *data;
	size_t	len;
	size_t	pos;
};

void pb_winit(struct pb_writer *w, u8 *buf, size_t cap);
int  pb_wvarint(struct pb_writer *w, u64 v);
int  pb_wtag(struct pb_writer *w, u32 field, u32 wire);
int  pb_wraw(struct pb_writer *w, const u8 *d, size_t n);
/* tag(VARINT) + varint, always written. */
int  pb_wfield_varint(struct pb_writer *w, u32 field, u64 v);
/* tag(VARINT) + varint, omitted when v == 0 (proto3 default elision). */
int  pb_wfield_u32(struct pb_writer *w, u32 field, u32 v);
/* tag(LEN) + varint length + bytes (strings, bytes, embedded messages). */
int  pb_wfield_len(struct pb_writer *w, u32 field, const u8 *d, size_t n);
/* tag(LEN) + varint 0 — an empty embedded message that is "present"
 * (oneof member set to an empty submessage, e.g. get_version_req {}). */
int  pb_wfield_empty(struct pb_writer *w, u32 field);

void pb_rinit(struct pb_reader *r, const u8 *data, size_t len);
int  pb_reof(struct pb_reader *r);		/* 1 when fully consumed */
int  pb_rvarint(struct pb_reader *r, u64 *v);
int  pb_rtag(struct pb_reader *r, u32 *field, u32 *wire);
int  pb_rbytes(struct pb_reader *r, const u8 **d, size_t *n);
int  pb_rskip(struct pb_reader *r, u32 wire);	/* skip an unknown field */

#endif /* E80211_PB_H */