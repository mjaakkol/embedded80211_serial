// SPDX-License-Identifier: GPL-2.0 */
/*
 * SPI host-transaction model backend — see e80211_spi_model.h.
 *
 * The device side (e80211_simdev) produces complete v1 frames into an output
 * FIFO; `data_ready` is that FIFO's non-emptiness — the model's stand-in for
 * the SPI data-ready IRQ line (or the status register a master would poll).
 * This model stages device frames in a length-prefixed byte FIFO: each frame
 * is preceded by a 2-byte big-endian length, the way an SPI slave would frame
 * its payload for a master to discover.
 *
 * The host-read work item runs one SPI read transaction per device frame:
 *   phase 1 — length discovery: clock out the 2-byte length prefix;
 *   phase 2 — clocked data read: clock out that many payload bytes;
 * with CS held across both phases. An incomplete frame stalls the read and
 * the next poll retries (bounded polling of the data-ready line). The length
 * prefix yields whole frames, so — unlike the block-window SDIO path — no
 * stream reassembly is needed here.
 *
 * Locking: `lock` guards the FIFO and geometry. The host-read work item
 * extracts a frame under `lock`, then calls sink->rx_frame OUTSIDE `lock` —
 * rx_frame may ACK (bus_send_ack -> tx_lock), and a requester holds neither
 * lock while it waits on rx_wq, so no cycle is possible. The rxbuf staging
 * buffer is touched only by the single host-read work item.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/errno.h>

#include "e80211_link.h"
#include "e80211_spi_model.h"

#define SPI_FIFO_CAP		4096
#define SPI_LEN_BYTES		2	/* length-discovery prefix */
/* Host-read poll interval: the model watches the peer's data-ready line on a
 * short interval, the way an SPI master services the data-ready IRQ. */
#define SPI_POLL_MS		4

struct e80211_spi_model {
	struct e80211_transport	 t;
	struct e80211_simdev	*dev;
	const struct e80211_sink	*sink;
	struct e80211_bus	*bus;
	struct delayed_work	 read_work;
	struct mutex		 lock;

	bool			 removed;

	u8			*fifo;		/* length-prefixed device FIFO */
	size_t			 fifo_valid;	/* bytes pending host read */

	u8			*rxbuf;		/* extracted frame staging */
};

static int spi_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink);
static int spi_stop(struct e80211_transport *t);
static int spi_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms);
static void spi_read_work_fn(struct work_struct *work);

static const struct e80211_transport_ops spi_ops = {
	.name		= "spi-model",
	.start		= spi_start,
	.stop		= spi_stop,
	.send_frame	= spi_send_frame,
};

static void spi_read_work_fn(struct work_struct *work)
{
	struct e80211_spi_model *m =
		container_of(work, struct e80211_spi_model, read_work.work);
	u8 popbuf[E80211_SIMDEV_FRAME_MAX];
	size_t have = 0;
	bool more;

	mutex_lock(&m->lock);
	if (m->removed) {
		mutex_unlock(&m->lock);
		return;
	}
	/* Device side: stage ready peer frames, length-prefixed, into the FIFO. */
	while (e80211_simdev_data_ready(m->dev)) {
		size_t n = e80211_simdev_pop(m->dev, popbuf, sizeof(popbuf));

		if (!n)
			break;
		if (m->fifo_valid + n + SPI_LEN_BYTES > SPI_FIFO_CAP) {
			pr_warn_ratelimited("e80211 spi-model: device FIFO "
					    "full, dropping device frame\n");
			break;
		}
		m->fifo[m->fifo_valid++] = (u8)(n >> 8);
		m->fifo[m->fifo_valid++] = (u8)(n & 0xff);
		memcpy(m->fifo + m->fifo_valid, popbuf, n);
		m->fifo_valid += n;
	}
	/* Host read transaction (CS across both phases): length discovery, then
	 * a clocked data read. An incomplete frame stalls; the next poll retries. */
	if (m->fifo_valid >= SPI_LEN_BYTES) {
		u16 flen = ((u16)m->fifo[0] << 8) | m->fifo[1];

		if (flen > 0 && flen <= E80211_MAX_FRAME &&
		    m->fifo_valid >= (size_t)flen + SPI_LEN_BYTES) {
			have = flen;
			memcpy(m->rxbuf, m->fifo + SPI_LEN_BYTES, flen);
			memmove(m->fifo, m->fifo + flen + SPI_LEN_BYTES,
				m->fifo_valid - flen - SPI_LEN_BYTES);
			m->fifo_valid -= flen + SPI_LEN_BYTES;
		}
	}
	mutex_unlock(&m->lock);

	/* Deliver outside the lock (rx_frame may ACK -> tx_lock). */
	if (have && m->sink && m->bus)
		m->sink->rx_frame(m->bus, m->rxbuf, have);

	/* Keep watching the data-ready line unless the device is gone. */
	mutex_lock(&m->lock);
	more = !m->removed;
	mutex_unlock(&m->lock);
	if (more)
		schedule_delayed_work(&m->read_work,
				      msecs_to_jiffies(SPI_POLL_MS));
}

struct e80211_spi_model *e80211_spi_model_create(void)
{
	struct e80211_spi_model *m;

	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	m->dev = e80211_simdev_create();
	m->fifo = kmalloc(SPI_FIFO_CAP, GFP_KERNEL);
	m->rxbuf = kmalloc(E80211_MAX_FRAME, GFP_KERNEL);
	if (!m->dev || !m->fifo || !m->rxbuf)
		goto err;

	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->read_work, spi_read_work_fn);
	m->t.ops = &spi_ops;
	m->t.priv = m;
	m->t.max_frame = E80211_MAX_FRAME;
	m->t.max_transaction = SPI_FIFO_CAP;
	return m;

err:
	e80211_simdev_destroy(m->dev);
	kfree(m->fifo);
	kfree(m->rxbuf);
	kfree(m);
	return NULL;
}

void e80211_spi_model_destroy(struct e80211_spi_model *m)
{
	if (!m)
		return;
	cancel_delayed_work_sync(&m->read_work);
	e80211_simdev_destroy(m->dev);
	mutex_destroy(&m->lock);
	kfree(m->fifo);
	kfree(m->rxbuf);
	kfree(m);
}

struct e80211_transport *
e80211_spi_model_transport(struct e80211_spi_model *m)
{
	return &m->t;
}

struct e80211_simdev *e80211_spi_model_dev(struct e80211_spi_model *m)
{
	return m->dev;
}

void e80211_spi_model_remove(struct e80211_spi_model *m)
{
	mutex_lock(&m->lock);
	m->removed = true;
	mutex_unlock(&m->lock);
	cancel_delayed_work_sync(&m->read_work);
	if (m->sink && m->bus)
		m->sink->link_down(m->bus, -ENODEV);
}

static int spi_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink)
{
	struct e80211_spi_model *m = t->priv;

	m->bus = bus;
	m->sink = sink;
	return 0;
}

static int spi_stop(struct e80211_transport *t)
{
	struct e80211_spi_model *m = t->priv;

	cancel_delayed_work_sync(&m->read_work);
	m->sink = NULL;
	m->bus = NULL;
	return 0;
}

static int spi_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms)
{
	struct e80211_spi_model *m = t->priv;

	(void)deadline_ms;
	if (m->removed)
		return -ENODEV;
	/* Clocked host-write transfer: hand the frame to the device peer. Its
	 * answer (if any) now awaits a host read, which the poll picks up. */
	if (e80211_simdev_rx(m->dev, buf, len))
		return -EINVAL;
	schedule_delayed_work(&m->read_work, 0);
	return 0;
}
