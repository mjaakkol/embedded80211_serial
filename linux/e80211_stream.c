// SPDX-License-Identifier: GPL-2.0
#include "e80211_stream.h"

void e80211_stream_init(struct e80211_stream *s)
{
	s->state = E80211_STREAM_TYPE;
	s->body_need = 0;
	s->body_got = 0;
	s->frames = 0;
	s->oversize = 0;
	s->hdr.length = 0;
}

void e80211_stream_reset(struct e80211_stream *s)
{
	s->state = E80211_STREAM_TYPE;
	s->body_need = 0;
	s->body_got = 0;
}

size_t e80211_stream_feed(struct e80211_stream *s, const u8 *data, size_t len,
			  e80211_frame_cb cb, void *user,
			  u8 *frame_buf, size_t frame_cap)
{
	size_t i;

	for (i = 0; i < len; i++) {
		u8 b = data[i];

		switch (s->state) {
		case E80211_STREAM_TYPE:
			s->hdr_wire[0] = b;
			frame_buf[0] = b;
			s->state = E80211_STREAM_SEQ;
			break;
		case E80211_STREAM_SEQ:
			s->hdr_wire[1] = b;
			frame_buf[1] = b;
			s->state = E80211_STREAM_LEN_HI;
			break;
		case E80211_STREAM_LEN_HI:
			s->hdr_wire[2] = b;
			frame_buf[2] = b;
			s->state = E80211_STREAM_LEN_LO;
			break;
		case E80211_STREAM_LEN_LO: {
			size_t total;

			s->hdr_wire[3] = b;
			frame_buf[3] = b;
			e80211_header_decode(s->hdr_wire, &s->hdr);
			if (s->hdr.length > E80211_MAX_PAYLOAD) {
				s->oversize++;
				s->state = E80211_STREAM_ERROR;
				break;
			}
			s->body_need = (size_t)s->hdr.length +
				       (s->hdr.crc ? E80211_CRC_LEN : 0);
			s->body_got = 0;
			total = E80211_HEADER_LEN + s->body_need;
			if (total > frame_cap) {
				/* Caller buffer too small for a valid frame. */
				s->oversize++;
				s->state = E80211_STREAM_ERROR;
				break;
			}
			if (s->body_need == 0) {
				/* Zero-length frame: ACK or PROTOCOL_INFO query. */
				s->frames++;
				if (cb)
					cb(&s->hdr, frame_buf,
					   E80211_HEADER_LEN, user);
				s->state = E80211_STREAM_TYPE;
			} else {
				s->state = E80211_STREAM_BODY;
			}
			break;
		}
		case E80211_STREAM_BODY:
			frame_buf[E80211_HEADER_LEN + s->body_got] = b;
			s->body_got++;
			if (s->body_got >= s->body_need) {
				s->frames++;
				if (cb)
					cb(&s->hdr, frame_buf,
					   E80211_HEADER_LEN + s->body_need,
					   user);
				s->state = E80211_STREAM_TYPE;
			}
			break;
		case E80211_STREAM_ERROR:
		default:
			/* Desynchronized: discard until the link engine
			 * resyncs and calls e80211_stream_reset(). */
			break;
		}
	}
	return len;
}