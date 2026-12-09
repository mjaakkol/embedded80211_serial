// SPDX-License-Identifier: GPL-2.0
#include "e80211_pb.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

void pb_winit(struct pb_writer *w, u8 *buf, size_t cap)
{
	w->buf = buf;
	w->cap = cap;
	w->len = 0;
	w->overflow = 0;
}

int pb_wvarint(struct pb_writer *w, u64 v)
{
	u8 tmp[10];
	size_t n = 0;

	while (v > 0x7Fu) {
		tmp[n++] = (u8)(v | 0x80u);
		v >>= 7;
	}
	tmp[n++] = (u8)v;
	if (w->len + n > w->cap) {
		w->overflow = 1;
		return -1;
	}
	memcpy(w->buf + w->len, tmp, n);
	w->len += n;
	return 0;
}

int pb_wtag(struct pb_writer *w, u32 field, u32 wire)
{
	return pb_wvarint(w, ((u64)field << 3) | wire);
}

int pb_wraw(struct pb_writer *w, const u8 *d, size_t n)
{
	if (n == 0)
		return 0;
	if (w->len + n > w->cap) {
		w->overflow = 1;
		return -1;
	}
	memcpy(w->buf + w->len, d, n);
	w->len += n;
	return 0;
}

int pb_wfield_varint(struct pb_writer *w, u32 field, u64 v)
{
	int rc = pb_wtag(w, field, PB_WIRE_VARINT);

	return rc ? rc : pb_wvarint(w, v);
}

int pb_wfield_u32(struct pb_writer *w, u32 field, u32 v)
{
	if (v == 0)
		return 0;	/* proto3: elide default */
	return pb_wfield_varint(w, field, v);
}

int pb_wfield_len(struct pb_writer *w, u32 field, const u8 *d, size_t n)
{
	int rc = pb_wtag(w, field, PB_WIRE_LEN);

	if (rc)
		return rc;
	rc = pb_wvarint(w, n);
	if (rc)
		return rc;
	return pb_wraw(w, d, n);
}

int pb_wfield_empty(struct pb_writer *w, u32 field)
{
	int rc = pb_wtag(w, field, PB_WIRE_LEN);

	return rc ? rc : pb_wvarint(w, 0);
}

void pb_rinit(struct pb_reader *r, const u8 *data, size_t len)
{
	r->data = data;
	r->len = len;
	r->pos = 0;
}

int pb_reof(struct pb_reader *r)
{
	return r->pos >= r->len;
}

int pb_rvarint(struct pb_reader *r, u64 *v)
{
	u64 result = 0;
	int shift = 0;

	while (r->pos < r->len) {
		u8 b = r->data[r->pos++];

		result |= (u64)(b & 0x7Fu) << shift;
		if (!(b & 0x80u)) {
			*v = result;
			return 0;
		}
		shift += 7;
		if (shift >= 70)
			return -1;	/* malformed: > 10 bytes */
	}
	return -1;		/* truncated */
}

int pb_rtag(struct pb_reader *r, u32 *field, u32 *wire)
{
	u64 t;
	int rc = pb_rvarint(r, &t);

	if (rc)
		return rc;
	*wire = (u32)(t & 0x7u);
	*field = (u32)(t >> 3);
	return 0;
}

int pb_rbytes(struct pb_reader *r, const u8 **d, size_t *n)
{
	u64 len;
	int rc = pb_rvarint(r, &len);

	if (rc)
		return rc;
	if (len > (u64)(r->len - r->pos))
		return -1;	/* truncated */
	*d = r->data + r->pos;
	*n = (size_t)len;
	r->pos += (size_t)len;
	return 0;
}

int pb_rskip(struct pb_reader *r, u32 wire)
{
	switch (wire) {
	case PB_WIRE_VARINT: {
		u64 v;
		return pb_rvarint(r, &v);
	}
	case PB_WIRE_FIXED64:
		if (r->pos + 8 > r->len)
			return -1;
		r->pos += 8;
		return 0;
	case PB_WIRE_LEN: {
		const u8 *d;
		size_t n;
		return pb_rbytes(r, &d, &n);
	}
	case PB_WIRE_FIXED32:
		if (r->pos + 4 > r->len)
			return -1;
		r->pos += 4;
		return 0;
	default:
		return -1;
	}
}