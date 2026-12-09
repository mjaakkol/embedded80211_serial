// SPDX-License-Identifier: GPL-2.0 */
/*
 * SDIO host-transaction model backend — see e80211_sdio_model.h.
 *
 * The device side (e80211_simdev) produces complete v1 frames into an output
 * FIFO; `data_ready` is that FIFO's non-emptiness — the model's stand-in for
 * the SDIO data-ready IRQ line. This model stages device frames in a byte
 * FIFO that stands in for the SDIO function's data FIFO, and a host-read
 * workqueue pulls block-window chunks out of it and feeds them to the
 * incremental assembler, which re-emits whole frames: a frame spanning several
 * block reads is reassembled byte-exact. RX is therefore host-driven (pull) —
 * nothing reaches the link core until the host reads — and an unsolicited
 * frame is delivered with no application TX in flight, because the host-read
 * work keeps polling the data-ready line.
 *
 * Locking: `lock` guards the FIFO and geometry. The host-read work item
 * moves frames from the peer into the FIFO and copies a window out under
 * `lock`, then feeds the assembler and calls sink->rx_frame OUTSIDE `lock` —
 * rx_frame may ACK (bus_send_ack -> tx_lock), and a requester holds neither
 * lock while it waits on rx_wq, so no cycle is possible. The assembler and
 * scratch buffer are touched only by the single host-read work item.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/errno.h>

#include "e80211_link.h"
#include "e80211_stream.h"
#include "e80211_sdio_model.h"

#define SDIO_FIFO_CAP		4096
#define SDIO_DEFAULT_BLOCK	64
/* Host-read poll interval: the model watches the peer's data-ready line on a
 * short interval, the way an SDIO host watches the data-ready IRQ. */
#define SDIO_POLL_MS		4

struct e80211_sdio_model {
	struct e80211_transport	 t;
	struct e80211_simdev	*dev;
	const struct e80211_sink	*sink;
	struct e80211_bus	*bus;
	struct delayed_work	 read_work;
	struct mutex		 lock;

	size_t			 block_size;
	enum e80211_sdio_window window;
	bool			 removed;

	u8			*fifo;		/* device data FIFO */
	size_t			 fifo_valid;	/* bytes pending host read */

	struct e80211_stream	 assembler;	/* host-read context only */
	u8			*scratch;	/* host-read staging */
	u8			*frame_buf;	/* assembler frame output */
};

static int sdio_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink);
static int sdio_stop(struct e80211_transport *t);
static int sdio_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms);
static void sdio_read_work_fn(struct work_struct *work);

static const struct e80211_transport_ops sdio_ops = {
	.name		= "sdio-model",
	.start		= sdio_start,
	.stop		= sdio_stop,
	.send_frame	= sdio_send_frame,
};

/* Assembler frame callback: hand a whole frame to the link core. Runs in
 * host-read work context with `lock` NOT held (rx_frame may ACK). */
static int sdio_frame_cb(const struct e80211_header *hdr, const u8 *frame,
			 size_t len, void *user)
{
	struct e80211_sdio_model *m = user;

	if (!m->sink || !m->bus)
		return -ENODEV;
	return m->sink->rx_frame(m->bus, frame, len);
}

static void sdio_read_work_fn(struct work_struct *work)
{
	struct e80211_sdio_model *m =
		container_of(work, struct e80211_sdio_model, read_work.work);
	u8 popbuf[E80211_SIMDEV_FRAME_MAX];
	size_t limit = 0;
	bool more;

	mutex_lock(&m->lock);
	if (m->removed) {
		mutex_unlock(&m->lock);
		return;
	}
	/* Host-read phase 1: move ready device frames into the data FIFO. */
	while (e80211_simdev_data_ready(m->dev)) {
		size_t n = e80211_simdev_pop(m->dev, popbuf, sizeof(popbuf));

		if (!n)
			break;
		if (m->fifo_valid + n > SDIO_FIFO_CAP) {
			pr_warn_ratelimited("e80211 sdio-model: device FIFO "
					    "full, dropping device frame\n");
			break;
		}
		memcpy(m->fifo + m->fifo_valid, popbuf, n);
		m->fifo_valid += n;
	}
	/* Host-read phase 2: pull one window from the FIFO for the assembler.
	 * FIXED moves one block per transaction; INCREMENTING takes everything
	 * currently valid. */
	limit = (m->window == E80211_SDIO_WIN_FIXED) ? m->block_size
						     : m->fifo_valid;
	if (limit > m->fifo_valid)
		limit = m->fifo_valid;
	if (limit) {
		memcpy(m->scratch, m->fifo, limit);
		if (m->fifo_valid > limit)
			memmove(m->fifo, m->fifo + limit, m->fifo_valid - limit);
		m->fifo_valid -= limit;
	}
	mutex_unlock(&m->lock);

	/* Reassemble + deliver outside the lock (rx_frame may ACK). */
	if (limit)
		e80211_stream_feed(&m->assembler, m->scratch, limit,
				   sdio_frame_cb, m, m->frame_buf,
				   E80211_MAX_FRAME);

	/* Keep watching the data-ready line unless the device is gone. */
	mutex_lock(&m->lock);
	more = !m->removed;
	mutex_unlock(&m->lock);
	if (more)
		schedule_delayed_work(&m->read_work,
				      msecs_to_jiffies(SDIO_POLL_MS));
}

struct e80211_sdio_model *e80211_sdio_model_create(void)
{
	struct e80211_sdio_model *m;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	m->dev = e80211_simdev_create();
	m->fifo = kmalloc(SDIO_FIFO_CAP, GFP_KERNEL);
	m->scratch = kmalloc(SDIO_FIFO_CAP, GFP_KERNEL);
	m->frame_buf = kmalloc(E80211_MAX_FRAME, GFP_KERNEL);
	if (!m->dev || !m->fifo || !m->scratch || !m->frame_buf)
		goto err;

	mutex_init(&m->lock);
	m->block_size = SDIO_DEFAULT_BLOCK;
	m->window = E80211_SDIO_WIN_FIXED;
	e80211_stream_init(&m->assembler);
	INIT_DELAYED_WORK(&m->read_work, sdio_read_work_fn);
	m->t.ops = &sdio_ops;
	m->t.priv = m;
	m->t.max_frame = E80211_MAX_FRAME;
	m->t.max_transaction = SDIO_FIFO_CAP;
	return m;

err:
	e80211_simdev_destroy(m->dev);
	kfree(m->fifo);
	kfree(m->scratch);
	kfree(m->frame_buf);
	kfree(m);
	return NULL;
}

void e80211_sdio_model_destroy(struct e80211_sdio_model *m)
{
	if (!m)
		return;
	cancel_delayed_work_sync(&m->read_work);
	e80211_simdev_destroy(m->dev);
	mutex_destroy(&m->lock);
	kfree(m->fifo);
	kfree(m->scratch);
	kfree(m->frame_buf);
	kfree(m);
}

struct e80211_transport *
e80211_sdio_model_transport(struct e80211_sdio_model *m)
{
	return &m->t;
}

struct e80211_simdev *e80211_sdio_model_dev(struct e80211_sdio_model *m)
{
	return m->dev;
}

void e80211_sdio_model_set_block_size(struct e80211_sdio_model *m, size_t blk)
{
	mutex_lock(&m->lock);
	if (blk)
		m->block_size = blk;
	mutex_unlock(&m->lock);
}

void e80211_sdio_model_set_window(struct e80211_sdio_model *m,
				  enum e80211_sdio_window w)
{
	mutex_lock(&m->lock);
	m->window = w;
	mutex_unlock(&m->lock);
}

void e80211_sdio_model_remove(struct e80211_sdio_model *m)
{
	mutex_lock(&m->lock);
	m->removed = true;
	mutex_unlock(&m->lock);
	cancel_delayed_work_sync(&m->read_work);
	if (m->sink && m->bus)
		m->sink->link_down(m->bus, -ENODEV);
}

static int sdio_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink)
{
	struct e80211_sdio_model *m = t->priv;

	m->bus = bus;
	m->sink = sink;
	return 0;
}

static int sdio_stop(struct e80211_transport *t)
{
	struct e80211_sdio_model *m = t->priv;

	cancel_delayed_work_sync(&m->read_work);
	m->sink = NULL;
	m->bus = NULL;
	return 0;
}

static int sdio_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms)
{
	struct e80211_sdio_model *m = t->priv;

	(void)deadline_ms;
	if (m->removed)
		return -ENODEV;
	/* Host-write transaction: hand the frame to the device peer. Its answer
	 * (if any) now awaits a host read, which the poll picks up. */
	if (e80211_simdev_rx(m->dev, buf, len))
		return -EINVAL;
	schedule_delayed_work(&m->read_work, 0);
	return 0;
}
