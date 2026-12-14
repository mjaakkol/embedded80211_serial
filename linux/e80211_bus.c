// SPDX-License-Identifier: GPL-2.0
/*
 * embedded80211 Linux link engine (bus client).
 *
 * Kernel-side equivalent of the Zephyr reference host
 * (embedded80211/zephyr/host/bus.c), re-based on the transport abstraction
 * (transport.h) so UART, USB CDC ACM, SDIO and SPI all share one link core.
 *
 * Semantics mirrored from the reference (and required by the firmware peer):
 *  - PROTOCOL_INFO handshake on open; the query consumes no host TX slot and
 *    the response carries protocol version, supported-types mask and the
 *    device's expected next host TX sequence.
 *  - Host->device frames use no_ack=1 (the device must not block its RX
 *    thread on ACKs under TX backpressure — ADR 0011/0013), but device error
 *    ACKs are sent unconditionally, so the host still sees
 *    INCORRECT_SEQUENCE / OUT_OF_BUFFERS / LENGTH_TOO_LONG.
 *  - The host ACKs device->host data frames (zero-length, echoing the
 *    received seq) unless their no_ack bit is set.
 *  - bus_request: single-flight — the wire carries no request ID, so one
 *    requester owns the request slot at a time (req_lock; a concurrent
 *    caller waits interruptibly instead of clobbering the slot).
 *    INCORRECT_SEQUENCE / LENGTH_TOO_LONG -> one resync (re-handshake) +
 *    retry; if the device still rejects after the resync, fail fast
 *    (-EIO) instead of waiting out the timeout, with a best-effort resync
 *    so the caller's retry starts aligned. OUT_OF_BUFFERS -> the device
 *    did not consume the seq, so resend the same seq after a short backoff
 *    (<=5 retries @20ms, then -EBUSY). The resend runs under tx_lock and
 *    only while no other sender advanced tx_seq past this request's
 *    allocation; if the slot was taken meanwhile the device's expected seq
 *    is uncertain, so fail -EBUSY (+ best-effort resync) rather than resend
 *    onto a stolen slot.
 *  - The host does NOT sequence-check device->host frames (the device owns
 *    host->device sequencing; the device->host stream is read in order).
 *
 * Locking: `tx_lock` serialises frame build + transport->send_frame and is
 * never held together with `lock` (the state/RX-handoff lock), so there is
 * no lock-order cycle. RX frames are delivered by the transport in worker
 * context; the payload is copied into the stable rx_buf under `lock` before
 * the requester or a port handler reads it.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/printk.h>

#include "e80211_bus.h"
#include "e80211_link.h"
#include "e80211_crc.h"
#include "e80211_stats.h"

#define E80211_BUS_SYNC_RETRIES		3
#define E80211_BUS_SYNC_TIMEOUT_MS	200U
#define E80211_BUS_BUF_RETRIES		5
#define E80211_BUS_BUF_BACKOFF_MS	20U
#define E80211_BUS_TX_DEADLINE_MS	1000U
/* Management responses are small; the bounded local copy avoids holding the
 * state lock across the response filter / port callbacks. */
#define E80211_BUS_MGMT_MAX		1024U

#define E80211_BUS_RX_BUF_SIZE	E80211_MAX_PAYLOAD

static u64 e80211_boot_ms(void)
{
	return div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
}

struct e80211_bus {
	struct e80211_transport *t;

	/* Negotiated link state (valid after open). */
	u16	supported_types;
	u8	protocol_version;
	u8	tx_seq;		/* host TX sequence allocation (mod 16) */

	struct mutex tx_lock;	/* serialises TX: seq alloc + build + send */
	struct mutex lock;	/* guards RX handoff + request state */
	struct mutex req_lock;	/* single-flight: one bus_request at a time —
				 * the wire carries no request ID, so the
				 * request slot below must not be shared by
				 * concurrent requesters.
				 */

	/* Request/response handoff. */
	bool	request_pending;
	int	req_type;
	e80211_response_filter_t req_matches;
	void	*req_user;
	u8	*resp;		/* caller response buffer */
	size_t	resp_cap;
	size_t	resp_len;	/* filled on success */

	/* Stable copy of the most recent received frame. */
	struct e80211_header last_hdr;
	u8	*rx_buf;		/* E80211_BUS_RX_BUF_SIZE bytes */
	u8	*tx_buf;		/* HEADER_LEN + MAX_PAYLOAD TX staging */
	size_t	last_len;
	bool	rx_available;	/* a frame is ready for the requester */
	wait_queue_head_t rx_wq;

	/* Per-type exclusive ports. */
	struct {
		e80211_rx_handler_t cb;
		void	*user;
		bool	claimed;
	} port[E80211_TYPE_COUNT];

	struct e80211_sink sink;
	bool	opened;
	bool	link_up;
};

/* ---- TX helpers (callers hold tx_lock) ---- */

/* Build hdr || payload into tx_buf and hand the complete frame to the
 * transport. TX frames carry no CRC trailer in M1 (the device accepts
 * crc=0); the crc bit stays 0. Returns the transport's send_frame result. */
static int bus_send_raw_locked(struct e80211_bus *bus,
			       const struct e80211_header *hdr,
			       const u8 *payload, size_t len)
{
	u8 *frame = bus->tx_buf;
	u64 deadline = e80211_boot_ms() + E80211_BUS_TX_DEADLINE_MS;
	int rc;

	e80211_header_encode(hdr, frame);
	if (len > 0)
		memcpy(frame + E80211_HEADER_LEN, payload, len);

	rc = bus->t->ops->send_frame(bus->t, frame, E80211_HEADER_LEN + len,
				      deadline);
	if (rc == 0)
		atomic_inc(&e80211_stats.tx_frames);
	return rc;
}

/* Host ACK of a device->host data frame: zero-length, echoing the received
 * seq, no_ack=0, no error. Does not consume a host TX slot. */
static void bus_send_ack(struct e80211_bus *bus, u8 type, u8 seq)
{
	struct e80211_header ack = {
		.type		= type,
		.no_ack	= 0,
		.host		= 0,
		.error		= E80211_NO_ERROR,
		.crc		= 0,
		.reserved	= 0,
		.seq		= seq,
		.length	= 0,
	};

	mutex_lock(&bus->tx_lock);
	bus_send_raw_locked(bus, &ack, NULL, 0);
	mutex_unlock(&bus->tx_lock);
}

/* ---- RX path (transport worker context) ---- */

static int bus_rx_frame(struct e80211_bus *bus, const u8 *frame, size_t len)
{
	struct e80211_header hdr;
	const u8 *payload;
	size_t plen, n;
	e80211_rx_handler_t cb;
	void *user;
	bool pending;

	if (len < E80211_HEADER_LEN) {
		atomic_inc(&e80211_stats.rx_drops);
		return -EINVAL;
	}

	e80211_header_decode(frame, &hdr);
	if (hdr.type >= E80211_TYPE_COUNT) {
		atomic_inc(&e80211_stats.rx_drops);
		return -EINVAL;
	}
	if (e80211_validate_rx(&hdr) != 0) {
		atomic_inc(&e80211_stats.rx_drops);
		return -EINVAL;
	}

	payload = frame + E80211_HEADER_LEN;
	plen = hdr.length;

	if (hdr.crc) {
		u32 expected, actual;

		if (len < E80211_HEADER_LEN + plen + E80211_CRC_LEN) {
			atomic_inc(&e80211_stats.rx_drops);
			return -EINVAL;
		}
		expected = ((u32)frame[E80211_HEADER_LEN + plen] << 24) |
			   ((u32)frame[E80211_HEADER_LEN + plen + 1] << 16) |
			   ((u32)frame[E80211_HEADER_LEN + plen + 2] << 8) |
			    (u32)frame[E80211_HEADER_LEN + plen + 3];
		actual = e80211_frame_crc(frame, payload, plen);
		if (expected != actual) {
			atomic_inc(&e80211_stats.rx_drops);
			return -EINVAL;	/* drop: no dispatch, no ACK */
		}
	} else if (len < E80211_HEADER_LEN + plen) {
		atomic_inc(&e80211_stats.rx_drops);
		return -EINVAL;
	}

	if (plen == 0)
		atomic_inc(&e80211_stats.rx_acks);
	else
		atomic_inc(&e80211_stats.rx_frames);

	/* ACK of a device data frame (keep the link symmetric). */
	if (plen > 0 && !hdr.no_ack)
		bus_send_ack(bus, hdr.type, hdr.seq);

	mutex_lock(&bus->lock);
	pending = bus->request_pending;
	n = min_t(size_t, plen, E80211_BUS_RX_BUF_SIZE);
	if (n > 0)
		memcpy(bus->rx_buf, payload, n);
	bus->last_hdr = hdr;
	bus->last_len = plen;

	/* Prefilter notifications: while a request is pending, any frame
	 * that is not its response (a different type, or the same type
	 * rejected by the requester's filter) is dispatched to its port
	 * right here instead of occupying the single rx slot — a
	 * back-to-back frame would otherwise overwrite and lose it before
	 * the requester consumes it (M6 stale-frame scenario; SDIO
	 * block-window delivery makes the race easy to hit). The filter
	 * must be a pure, non-blocking discriminator. */
	if (plen > 0 && pending &&
	    ((int)hdr.type != bus->req_type ||
	     (bus->req_matches &&
	      !bus->req_matches(bus->rx_buf, n, bus->req_user)))) {
		cb = bus->port[hdr.type].cb;
		user = bus->port[hdr.type].user;
		mutex_unlock(&bus->lock);
		if (cb)
			cb(bus->rx_buf, n, user);
		return 0;
	}

	if (plen == 0) {
		/* Zero-length ACK: only a pending requester cares. */
		if (pending) {
			bus->rx_available = true;
			mutex_unlock(&bus->lock);
			wake_up(&bus->rx_wq);
		} else {
			mutex_unlock(&bus->lock);
		}
		return 0;
	}

	if (pending) {
		bus->rx_available = true;
		mutex_unlock(&bus->lock);
		wake_up(&bus->rx_wq);
	} else {
		cb = bus->port[hdr.type].cb;
		user = bus->port[hdr.type].user;
		mutex_unlock(&bus->lock);
		if (cb)
			cb(bus->rx_buf, n, user);
	}
	return 0;
}

static void bus_resume_rx(struct e80211_bus *bus)
{
	(void)bus;	/* single-worker delivery; nothing to re-arm in M1 */
}

static void bus_link_down(struct e80211_bus *bus, int cause)
{
	bus->link_up = false;
	e80211_stats.link_up = false;
	atomic_inc(&e80211_stats.link_events);
	pr_err("e80211: link down (cause %d)\n", cause);
	/* Wake any pending requester so it observes the failure. */
	mutex_lock(&bus->lock);
	bus->rx_available = true;	/* requester re-checks link_up */
	mutex_unlock(&bus->lock);
	wake_up_all(&bus->rx_wq);
}

/* ---- Handshake ---- */

static int bus_sync(struct e80211_bus *bus)
{
	int attempt;

	for (attempt = 0; attempt < E80211_BUS_SYNC_RETRIES; attempt++) {
		struct e80211_header q = {
			.type		= E80211_PROTOCOL_INFO,
			.no_ack		= 1,
			.host		= 0,
			.error		= E80211_NO_ERROR,
			.crc		= 0,
			.reserved	= 0,
			.length	= 0,
		};
		u8 ver_buf[4];
		struct e80211_header hdr;
		size_t len;

		/* Discard any stale frame so the handshake reads a fresh
		 * response, then arm the capture. */
		mutex_lock(&bus->lock);
		bus->rx_available = false;
		bus->request_pending = true;
		bus->req_type = E80211_PROTOCOL_INFO;
		/* The handshake carries no response filter: clear any
		 * stale one from a prior request so the RX-path prefilter
		 * does not misclassify the PI answer as a notification. */
		bus->req_matches = NULL;
		bus->req_user = NULL;
		mutex_unlock(&bus->lock);

		mutex_lock(&bus->tx_lock);
		q.seq = bus->tx_seq;	/* PROTOCOL_INFO consumes no slot */
		bus_send_raw_locked(bus, &q, NULL, 0);
		mutex_unlock(&bus->tx_lock);

		if (!wait_event_timeout(bus->rx_wq, bus->rx_available,
					msecs_to_jiffies(E80211_BUS_SYNC_TIMEOUT_MS))) {
			mutex_lock(&bus->lock);
			bus->request_pending = false;
			mutex_unlock(&bus->lock);
			continue;
		}

		mutex_lock(&bus->lock);
		hdr = bus->last_hdr;
		len = bus->last_len;
		if (len <= sizeof(ver_buf))
			memcpy(ver_buf, bus->rx_buf, len);
		bus->rx_available = false;
		bus->request_pending = false;
		mutex_unlock(&bus->lock);

		if (hdr.type == E80211_PROTOCOL_INFO && len == 4) {
			bus->protocol_version = ver_buf[0];
			bus->supported_types = (u16)(ver_buf[1] |
						     (ver_buf[2] << 8));
			bus->tx_seq = ver_buf[3];	/* device's next seq */
			return 0;
		}
		/* Unexpected response: retry. */
	}
	return -ETIMEDOUT;
}

/* ---- Public API ---- */

struct e80211_bus *e80211_bus_create(struct e80211_transport *t)
{
	struct e80211_bus *bus;

	if (!t || !t->ops || !t->ops->start || !t->ops->stop ||
	    !t->ops->send_frame)
		return ERR_PTR(-EINVAL);

	bus = kzalloc(sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return ERR_PTR(-ENOMEM);

	bus->t = t;
	bus->rx_buf = kmalloc(E80211_BUS_RX_BUF_SIZE, GFP_KERNEL);
	bus->tx_buf = kmalloc(E80211_HEADER_LEN + E80211_MAX_PAYLOAD,
			      GFP_KERNEL);
	if (!bus->rx_buf || !bus->tx_buf) {
		kfree(bus->rx_buf);
		kfree(bus->tx_buf);
		kfree(bus);
		return ERR_PTR(-ENOMEM);
	}

	mutex_init(&bus->tx_lock);
	mutex_init(&bus->lock);
	mutex_init(&bus->req_lock);
	init_waitqueue_head(&bus->rx_wq);

	bus->sink.rx_frame = bus_rx_frame;
	bus->sink.resume_rx = bus_resume_rx;
	bus->sink.link_down = bus_link_down;
	return bus;
}
void e80211_bus_destroy(struct e80211_bus *bus)
{
	if (!bus)
		return;
	if (bus->opened)
		e80211_bus_close(bus);
	kfree(bus->rx_buf);
	kfree(bus->tx_buf);
	mutex_destroy(&bus->tx_lock);
	mutex_destroy(&bus->lock);
	mutex_destroy(&bus->req_lock);
	kfree(bus);
}

int e80211_bus_open(struct e80211_bus *bus)
{
	int rc;

	if (bus->opened)
		return -EBUSY;

	rc = bus->t->ops->start(bus->t, bus, &bus->sink);
	if (rc)
		return rc;

	bus->link_up = true;
	rc = bus_sync(bus);
	if (rc) {
		bus->link_up = false;
		bus->t->ops->stop(bus->t);
		return rc;
	}

	bus->opened = true;
	e80211_stats.link_up = true;
	e80211_stats.proto_ver = bus->protocol_version;
	e80211_stats.supported_mask = bus->supported_types;
	e80211_stats.next_seq = bus->tx_seq;
	atomic_inc(&e80211_stats.link_events);
	pr_info("e80211: link up (proto v%u, mask 0x%04x, next seq %u)\n",
		bus->protocol_version, bus->supported_types, bus->tx_seq);
	return 0;
}
void e80211_bus_close(struct e80211_bus *bus)
{
	if (!bus->opened)
		return;
	bus->opened = false;
	bus->link_up = false;
	e80211_stats.link_up = false;
	atomic_inc(&e80211_stats.link_events);
	/* Wake any waiter, then stop the transport. */
	mutex_lock(&bus->lock);
	bus->rx_available = true;
	mutex_unlock(&bus->lock);
	wake_up_all(&bus->rx_wq);
	bus->t->ops->stop(bus->t);
}

int e80211_bus_register_handler(struct e80211_bus *bus, int type,
				e80211_rx_handler_t cb, void *user)
{
	if (type < 0 || type >= E80211_TYPE_COUNT)
		return -EINVAL;
	if (!cb)
		return -EINVAL;

	mutex_lock(&bus->lock);
	if (bus->port[type].claimed) {
		mutex_unlock(&bus->lock);
		return -EBUSY;
	}
	bus->port[type].cb = cb;
	bus->port[type].user = user;
	bus->port[type].claimed = true;
	mutex_unlock(&bus->lock);
	return 0;
}

void e80211_bus_release_handler(struct e80211_bus *bus, int type)
{
	if (type < 0 || type >= E80211_TYPE_COUNT)
		return;
	mutex_lock(&bus->lock);
	bus->port[type].cb = NULL;
	bus->port[type].user = NULL;
	bus->port[type].claimed = false;
	mutex_unlock(&bus->lock);
}

int e80211_bus_send(struct e80211_bus *bus, int type, const u8 *payload,
		    size_t len)
{
	struct e80211_header hdr = {
		.no_ack		= 1,
		.host		= 0,
		.error		= E80211_NO_ERROR,
		.crc		= 0,
		.reserved	= 0,
		.length	= (u16)len,
	};
	int rc;

	if (!bus->opened)
		return -ENODEV;
	if (type < 0 || type >= E80211_TYPE_COUNT)
		return -EINVAL;
	if (e80211_validate_tx((u8)type, (u16)len) != 0)
		return -EINVAL;

	mutex_lock(&bus->tx_lock);
	hdr.type = (u8)type;
	hdr.seq = bus->tx_seq;
	bus->tx_seq = e80211_seq_next(bus->tx_seq);
	rc = bus_send_raw_locked(bus, &hdr, payload, len);
	mutex_unlock(&bus->tx_lock);

	return rc ? rc : 0;
}

int e80211_bus_request(struct e80211_bus *bus, int type, const u8 *req,
		       size_t req_len, u8 *resp, size_t *resp_len,
		       u32 timeout_ms, e80211_response_filter_t matches,
		       void *filter_user)
{
	struct e80211_header hdr = {
		.no_ack		= 1,
		.host		= 0,
		.error		= E80211_NO_ERROR,
		.crc		= 0,
		.reserved	= 0,
		.length	= (u16)req_len,
	};
	u8 local[E80211_BUS_MGMT_MAX];
	u8 my_seq;		/* seq this request last went out with: an
				 * OUT_OF_BUFFERS resend must reuse exactly
				 * this slot, never a rolled-back shared
				 * counter. */
	bool resynced = false;
	int buf_retries = 0;
	int rc;

	if (!bus->opened)
		return -ENODEV;
	if (type < 0 || type >= E80211_TYPE_COUNT)
		return -EINVAL;
	if (e80211_validate_tx((u8)type, (u16)req_len) != 0)
		return -EINVAL;

	/* Single-flight: the wire carries no request ID, so the request
	 * slot must not be shared. A concurrent caller waits
	 * (interruptibly) instead of clobbering the first requester's
	 * slot — the first requester's response would be misrouted to
	 * this caller (or dropped as a notification). */
	rc = mutex_lock_interruptible(&bus->req_lock);
	if (rc)
		return rc;

	/* Outer: (re)send the request, then wait for the response.
	 * OUT_OF_BUFFERS resends happen inline in the inner loop (same
	 * seq, under tx_lock); the resync path re-allocates here. */
	for (;;) {
		struct e80211_header last;
		size_t last_len;
		size_t n;

		mutex_lock(&bus->lock);
		bus->request_pending = true;
		bus->req_type = type;
		bus->req_matches = matches;
		bus->req_user = filter_user;
		bus->resp = resp;
		bus->resp_cap = resp_len ? *resp_len : 0;
		bus->resp_len = 0;
		bus->rx_available = false;
		mutex_unlock(&bus->lock);

		mutex_lock(&bus->tx_lock);
		hdr.type = (u8)type;
		hdr.seq = bus->tx_seq;
		bus->tx_seq = e80211_seq_next(bus->tx_seq);
		my_seq = hdr.seq;
		rc = bus_send_raw_locked(bus, &hdr, req, req_len);
		mutex_unlock(&bus->tx_lock);
		if (rc)
			goto out;

		/* Inner: consume frames until the matching response, a
		 * terminal error, or timeout. */
		for (;;) {
			if (!bus->link_up) {
				rc = -ENODEV;
				goto out;
			}
			if (!wait_event_timeout(bus->rx_wq, bus->rx_available,
						msecs_to_jiffies(timeout_ms))) {
				atomic_inc(&e80211_stats.req_timeout);
				rc = -ETIMEDOUT;
				goto out;
			}

			mutex_lock(&bus->lock);
			if (!bus->rx_available) {
				mutex_unlock(&bus->lock);
				continue;	/* spurious / link_down wake */
			}
			last = bus->last_hdr;
			last_len = bus->last_len;
			n = min_t(size_t, last_len, sizeof(local));
			if (n > 0)
				memcpy(local, bus->rx_buf, n);
			bus->rx_available = false;
			mutex_unlock(&bus->lock);

			if (last_len == 0) {
				/* ACK from the device. */
				if ((last.error == E80211_INCORRECT_SEQUENCE ||
				     last.error == E80211_LENGTH_TOO_LONG) &&
				    !resynced) {
					/* Resync and resend exactly once. */
					mutex_lock(&bus->lock);
					bus->request_pending = false;
					mutex_unlock(&bus->lock);
					if (bus_sync(bus) != 0) {
						rc = -ETIMEDOUT;
						goto out;
					}
					resynced = true;
					atomic_inc(&e80211_stats.resyncs);
					break;	/* resend */
				}
				if (last.error == E80211_INCORRECT_SEQUENCE ||
				    last.error == E80211_LENGTH_TOO_LONG) {
					/* Still rejected after the resync:
					 * the seq views keep diverging (or
					 * the frame is genuinely
					 * unacceptable). Waiting out the
					 * full timeout would stall the
					 * caller with no recovery — fail
					 * fast, and re-sync best-effort so
					 * the caller's retry starts from
					 * an aligned counter. */
					atomic_inc(&e80211_stats.req_seq_err);
					(void)bus_sync(bus);
					rc = -EIO;
					goto out;
				}
				if (last.error == E80211_OUT_OF_BUFFERS) {
					/* Device dropped the frame; it did not
					 * consume the seq — resend the same
					 * seq after a short backoff. The
					 * resend must not race another
					 * sender's slot allocation: if
					 * tx_seq advanced past this
					 * request's allocation meanwhile
					 * (e.g. a data frame from the TX
					 * worker), the device's expected
					 * seq is no longer ours and a
					 * resend could collide — fail so
					 * the caller retries with a fresh
					 * seq; the best-effort resync
					 * realigns the shared counter. */
					if (buf_retries >= E80211_BUS_BUF_RETRIES) {
						atomic_inc(&e80211_stats.req_ebusy);
						rc = -EBUSY;
						goto out;
					}
					msleep(E80211_BUS_BUF_BACKOFF_MS);
					mutex_lock(&bus->tx_lock);
					if (bus->tx_seq != e80211_seq_next(my_seq)) {
						mutex_unlock(&bus->tx_lock);
						atomic_inc(&e80211_stats.req_clobber);
						(void)bus_sync(bus);
						rc = -EBUSY;
						goto out;
					}
					hdr.seq = my_seq;
					rc = bus_send_raw_locked(bus, &hdr, req,
								req_len);
					mutex_unlock(&bus->tx_lock);
					if (rc)
						goto out;
					buf_retries++;
					atomic_inc(&e80211_stats.tx_retries);
					continue;	/* await the resend */
				}
				/* Success ACK: the response follows. */
				continue;
			}

			/* Data frame. */
			if ((int)last.type == type) {
				if (matches &&
				    !matches(local, last_len, filter_user)) {
					/* Async notification of this type:
					 * dispatch and keep waiting. */
					e80211_rx_handler_t nb;
					void	*nb_user;

					mutex_lock(&bus->lock);
					nb = bus->port[last.type].cb;
					nb_user = bus->port[last.type].user;
					mutex_unlock(&bus->lock);
					if (nb)
						nb(local, min_t(size_t, last_len,
							       sizeof(local)),
						  nb_user);
					continue;
				}
				if (resp && resp_len) {
					n = min_t(size_t, last_len,
						  sizeof(local));
					if (n > bus->resp_cap)
						n = bus->resp_cap;
					memcpy(resp, local, n);
					*resp_len = n;
				}
				atomic_inc(&e80211_stats.req_ok);
				rc = 0;
				goto out;
			}

			/* Async frame of another type: dispatch, keep
			 * waiting. */
			{
				e80211_rx_handler_t cb;
				void	*cb_user;

				mutex_lock(&bus->lock);
				cb = bus->port[last.type].cb;
				cb_user = bus->port[last.type].user;
				mutex_unlock(&bus->lock);
				if (cb)
					cb(local, min_t(size_t, last_len,
						       sizeof(local)), cb_user);
			}
		}
	}

out:
	mutex_lock(&bus->lock);
	bus->request_pending = false;
	mutex_unlock(&bus->lock);
	mutex_unlock(&bus->req_lock);
	return rc;
}

uint16_t e80211_bus_supported_types(struct e80211_bus *bus)
{
	return bus->supported_types;
}

u8 e80211_bus_protocol_version(struct e80211_bus *bus)
{
	return bus->protocol_version;
}