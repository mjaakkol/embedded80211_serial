// SPDX-License-Identifier: GPL-2.0 */
/*
 * Simulated device peer — see e80211_simdev.h.
 *
 * Mirrors the firmware peer semantics the link core was validated against
 * in M1 (e80211_mock.c), but decouples frame generation from delivery: the
 * peer queues device->host frames into a bounded FIFO that the wrapping
 * transport model drains on a host-read transaction. All state transitions
 * happen under `lock`; a model must call simdev_pop()/data_ready() outside
 * any bus lock it holds and deliver to sink->rx_frame only after the pop
 * returned, so an ACK (bus_send_ack -> tx_lock) can never deadlock against
 * a requester that has already released tx_lock and is waiting on rx_wq.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/errno.h>

#include "e80211_link.h"
#include "e80211_simdev.h"

/* PROTOCOL_INFO handshake answer: protocol v1, mask 0x019F, next host seq
 * 5 — identical to the M1 mock so the same fixtures apply. */
#define SIMDEV_PI_VER		1
#define SIMDEV_PI_MASK		0x019f
#define SIMDEV_PI_NEXT_SEQ	5

struct e80211_simdev {
	struct mutex	lock;

	u8	resp[E80211_SIMDEV_RESP_MAX];
	size_t	resp_len;
	int	inject_oob;
	bool	inject_incorrect_seq;
	bool		silent;	/* deaf mode: consume, answer nothing (M6) */
	u8	dev_seq;		/* device->host TX seq (unchecked by host) */

	/* Captured host->device frames (complete serialized frames). */
	u8	tx[E80211_SIMDEV_TX_MAX][E80211_SIMDEV_TX_FRAME_MAX];
	size_t	tx_len[E80211_SIMDEV_TX_MAX];
	size_t	tx_count;

	/* device->host output FIFO drained by the model's host read. */
	u8	out[E80211_SIMDEV_OUT_MAX][E80211_SIMDEV_FRAME_MAX];
	size_t	out_len[E80211_SIMDEV_OUT_MAX];
	size_t	out_head;	/* index of the next frame to read */
	size_t	out_count;	/* frames pending */
};

struct e80211_simdev *e80211_simdev_create(void)
{
	struct e80211_simdev *d;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return NULL;
	mutex_init(&d->lock);
	return d;
}

void e80211_simdev_destroy(struct e80211_simdev *d)
{
	if (!d)
		return;
	mutex_destroy(&d->lock);
	kfree(d);
}

/* Enqueue a complete device->host frame. Caller holds `lock`. Returns the
 * frame length, -EINVAL if it would exceed the FIFO entry, or -ENOSPC when
 * the FIFO is full (host is not reading — backpressure). */
static int simdev_enqueue(struct e80211_simdev *d, u8 type, int no_ack,
			  u8 seq, u8 error, const u8 *payload, size_t len)
{
	struct e80211_header h = {
		.type		= type,
		.no_ack	= no_ack ? 1 : 0,
		.host		= 1,	/* device->host */
		.error		= error,
		.crc		= 0,
		.reserved	= 0,
		.seq		= seq,
		.length	= (u16)len,
	};
	size_t n = E80211_HEADER_LEN + len;
	size_t slot;

	if (n > E80211_SIMDEV_FRAME_MAX)
		return -EINVAL;
	if (d->out_count >= E80211_SIMDEV_OUT_MAX)
		return -ENOSPC;

	slot = (d->out_head + d->out_count) % E80211_SIMDEV_OUT_MAX;
	e80211_header_encode(&h, d->out[slot]);
	if (len)
		memcpy(d->out[slot] + E80211_HEADER_LEN, payload, len);
	d->out_len[slot] = n;
	d->out_count++;
	return (int)n;
}

int e80211_simdev_rx(struct e80211_simdev *d, const u8 *frame, size_t len)
{
	struct e80211_header hdr;
	int rc;

	if (len < E80211_HEADER_LEN)
		return -EINVAL;

	mutex_lock(&d->lock);

	/* Capture the host frame for test assertions. */
	if (d->tx_count < E80211_SIMDEV_TX_MAX) {
		size_t n = min_t(size_t, len, E80211_SIMDEV_TX_FRAME_MAX);

		memcpy(d->tx[d->tx_count], frame, n);
		d->tx_len[d->tx_count] = n;
		d->tx_count++;
	}

	e80211_header_decode(frame, &hdr);

	if (hdr.type == E80211_PROTOCOL_INFO && hdr.length == 0) {
		u8 pi[4] = { SIMDEV_PI_VER,
			     (u8)(SIMDEV_PI_MASK & 0xFF),
			     (u8)(SIMDEV_PI_MASK >> 8),
			     SIMDEV_PI_NEXT_SEQ };

		rc = simdev_enqueue(d, E80211_PROTOCOL_INFO, 1, d->dev_seq++,
				    E80211_NO_ERROR, pi, sizeof(pi));
	} else if (hdr.length == 0) {
		/* Host ACK of a device frame: captured, nothing to answer. */
		rc = 0;
	} else if (d->silent) {
		/* Deaf mode (M6): consume, answer nothing — the host must
		 * time out. The handshake still answers (checked above). */
		rc = 0;
	} else if (d->inject_oob > 0) {
		d->inject_oob--;
		rc = simdev_enqueue(d, hdr.type, 1, hdr.seq,
				    E80211_OUT_OF_BUFFERS, NULL, 0);
	} else if (d->inject_incorrect_seq) {
		d->inject_incorrect_seq = false;
		rc = simdev_enqueue(d, hdr.type, 1, hdr.seq,
				    E80211_INCORRECT_SEQUENCE, NULL, 0);
	} else {
		rc = simdev_enqueue(d, hdr.type, 1, d->dev_seq++,
				    E80211_NO_ERROR, d->resp, d->resp_len);
	}

	/* A full output FIFO means the host stopped reading; the answer is
	 * dropped rather than blocking the (possibly atomic) TX caller. The
	 * host-read workqueue drains it in normal operation. */
	if (rc == -ENOSPC) {
		mutex_unlock(&d->lock);
		pr_warn_ratelimited("e80211 simdev: output FIFO full, "
				    "dropped device frame\n");
		return 0;
	}

	mutex_unlock(&d->lock);
	return rc < 0 ? rc : 0;
}

size_t e80211_simdev_pop(struct e80211_simdev *d, u8 *out, size_t cap)
{
	size_t slot, n;

	mutex_lock(&d->lock);
	if (d->out_count == 0) {
		mutex_unlock(&d->lock);
		return 0;
	}
	slot = d->out_head;
	n = d->out_len[slot];
	if (n > cap) {
		mutex_unlock(&d->lock);
		return 0;	/* caller buffer too small; frame retained */
	}
	memcpy(out, d->out[slot], n);
	d->out_head = (d->out_head + 1) % E80211_SIMDEV_OUT_MAX;
	d->out_count--;
	mutex_unlock(&d->lock);
	return n;
}

bool e80211_simdev_data_ready(struct e80211_simdev *d)
{
	bool ready;

	mutex_lock(&d->lock);
	ready = d->out_count > 0;
	mutex_unlock(&d->lock);
	return ready;
}

void e80211_simdev_set_response(struct e80211_simdev *d, const u8 *payload,
				size_t len)
{
	mutex_lock(&d->lock);
	if (len > E80211_SIMDEV_RESP_MAX)
		len = E80211_SIMDEV_RESP_MAX;
	if (len)
		memcpy(d->resp, payload, len);
	d->resp_len = len;
	mutex_unlock(&d->lock);
}

void e80211_simdev_inject_out_of_buffers(struct e80211_simdev *d, int n)
{
	mutex_lock(&d->lock);
	d->inject_oob = n;
	mutex_unlock(&d->lock);
}

void e80211_simdev_inject_incorrect_seq(struct e80211_simdev *d)
{
	mutex_lock(&d->lock);
	d->inject_incorrect_seq = true;
	mutex_unlock(&d->lock);
}

void e80211_simdev_set_silent(struct e80211_simdev *d, bool silent)
{
	mutex_lock(&d->lock);
	d->silent = silent;
	mutex_unlock(&d->lock);
}

int e80211_simdev_inject_unsolicited(struct e80211_simdev *d, int type,
				     int no_ack, const u8 *payload, size_t len)
{
	int rc;

	if (type < 0 || type >= E80211_TYPE_COUNT)
		return -EINVAL;

	mutex_lock(&d->lock);
	rc = simdev_enqueue(d, (u8)type, no_ack, d->dev_seq++,
			    E80211_NO_ERROR, payload, len);
	mutex_unlock(&d->lock);
	return rc < 0 ? rc : 0;
}

size_t e80211_simdev_tx_count(struct e80211_simdev *d)
{
	size_t c;

	mutex_lock(&d->lock);
	c = d->tx_count;
	mutex_unlock(&d->lock);
	return c;
}

int e80211_simdev_tx_get(struct e80211_simdev *d, size_t i, u8 *out,
			 size_t cap)
{
	int rc = -EINVAL;

	mutex_lock(&d->lock);
	if (i < d->tx_count) {
		size_t n = min_t(size_t, d->tx_len[i], cap);

		memcpy(out, d->tx[i], n);
		rc = (int)n;
	}
	mutex_unlock(&d->lock);
	return rc;
}
