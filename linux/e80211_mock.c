// SPDX-License-Identifier: GPL-2.0
/*
 * In-memory mock transport + link-engine self-tests (M1).
 * See e80211_mock.h for the design notes.
 */
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/kernel.h>
#include <linux/printk.h>

#include "e80211_mock.h"
#include "e80211_bus.h"
#include "e80211_link.h"

#define MOCK_TX_MAX		32
#define MOCK_TX_FRAME_MAX	128
#define MOCK_RESP_MAX		256

/* Mock PI handshake answer: protocol v1, mask 0x019F, next host seq 5. */
#define MOCK_PI_VER	1
#define MOCK_PI_MASK	0x019f
#define MOCK_PI_NEXT_SEQ	5

struct e80211_mock {
	struct e80211_transport t;
	const struct e80211_sink *sink;
	struct e80211_bus *bus;
	struct mutex lock;

	u8	resp[MOCK_RESP_MAX];
	size_t	resp_len;
	int	inject_oob;
	bool	inject_incorrect_seq;
	u8	dev_seq;		/* device->host TX seq (unchecked by host) */

	u8	tx[MOCK_TX_MAX][MOCK_TX_FRAME_MAX];
	size_t	tx_len[MOCK_TX_MAX];
	size_t	tx_count;
};

static int mock_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink);
static int mock_stop(struct e80211_transport *t);
static int mock_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms);

static const struct e80211_transport_ops mock_ops = {
	.name		= "mock",
	.start		= mock_start,
	.stop		= mock_stop,
	.send_frame	= mock_send_frame,
};

struct e80211_mock *e80211_mock_create(void)
{
	struct e80211_mock *m = kzalloc(sizeof(*m), GFP_KERNEL);

	if (!m)
		return NULL;
	mutex_init(&m->lock);
	m->t.ops = &mock_ops;
	m->t.priv = m;
	m->t.max_frame = E80211_MAX_FRAME;
	m->t.max_transaction = E80211_MAX_FRAME;
	return m;
}

void e80211_mock_destroy(struct e80211_mock *m)
{
	if (!m)
		return;
	mutex_destroy(&m->lock);
	kfree(m);
}

struct e80211_transport *e80211_mock_transport(struct e80211_mock *m)
{
	return &m->t;
}

void e80211_mock_set_response(struct e80211_mock *m, const u8 *payload,
			      size_t len)
{
	mutex_lock(&m->lock);
	len = min_t(size_t, len, MOCK_RESP_MAX);
	if (len && payload)
		memcpy(m->resp, payload, len);
	m->resp_len = len;
	mutex_unlock(&m->lock);
}

void e80211_mock_inject_out_of_buffers(struct e80211_mock *m, int n)
{
	mutex_lock(&m->lock);
	m->inject_oob = n;
	mutex_unlock(&m->lock);
}

void e80211_mock_inject_incorrect_seq(struct e80211_mock *m)
{
	mutex_lock(&m->lock);
	m->inject_incorrect_seq = true;
	mutex_unlock(&m->lock);
}

size_t e80211_mock_tx_count(struct e80211_mock *m)
{
	return m->tx_count;
}

int e80211_mock_tx_get(struct e80211_mock *m, size_t i, u8 *out, size_t cap)
{
	int n;

	if (i >= m->tx_count)
		return -EINVAL;
	n = (int)min_t(size_t, m->tx_len[i], cap);
	memcpy(out, m->tx[i], n);
	return n;
}

/* Build a device->host frame into `out`; returns total length (0 on overflow). */
static size_t mock_build_frame(u8 *out, size_t cap, u8 type, int no_ack,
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

	if (cap < n)
		return 0;
	e80211_header_encode(&h, out);
	if (len)
		memcpy(out + E80211_HEADER_LEN, payload, len);
	return n;
}

/* Deliver a device->host frame to the attached bus (synchronous). Mock frames
 * are small, so a bounded stack buffer avoids the kernel frame-size warning. */
static int mock_deliver_frame(struct e80211_mock *m, u8 type, int no_ack,
			      u8 seq, u8 error, const u8 *payload, size_t len)
{
	u8	frame[512];
	size_t n;

	if (!m->sink || !m->bus)
		return -ENODEV;
	n = mock_build_frame(frame, sizeof(frame), type, no_ack, seq, error,
			     payload, len);
	if (!n)
		return -EINVAL;
	return m->sink->rx_frame(m->bus, frame, n);
}

int e80211_mock_deliver(struct e80211_mock *m, int type, int no_ack,
			const u8 *payload, size_t len)
{
	u8	seq;

	/* Take the device TX seq under the lock, but deliver OUTSIDE it: a
	 * no_ack=0 frame makes the engine ACK via mock_send_frame(), which
	 * re-acquires m->lock (non-recursive). */
	mutex_lock(&m->lock);
	seq = m->dev_seq++;
	mutex_unlock(&m->lock);

	return mock_deliver_frame(m, (u8)type, no_ack, seq, E80211_NO_ERROR,
				  payload, len);
}

static int mock_start(struct e80211_transport *t, struct e80211_bus *bus,
		      const struct e80211_sink *sink)
{
	struct e80211_mock *m = t->priv;

	m->bus = bus;
	m->sink = sink;
	return 0;
}

static int mock_stop(struct e80211_transport *t)
{
	struct e80211_mock *m = t->priv;

	m->sink = NULL;
	m->bus = NULL;
	return 0;
}

static int mock_send_frame(struct e80211_transport *t, const u8 *buf,
			   size_t len, u64 deadline_ms)
{
	struct e80211_mock *m = t->priv;
	struct e80211_header hdr;
	int rc = 0;

	(void)deadline_ms;
	if (len < E80211_HEADER_LEN)
		return -EINVAL;

	mutex_lock(&m->lock);

	/* Capture the host TX frame. */
	if (m->tx_count < MOCK_TX_MAX) {
		size_t n = min_t(size_t, len, MOCK_TX_FRAME_MAX);

		memcpy(m->tx[m->tx_count], buf, n);
		m->tx_len[m->tx_count] = n;
		m->tx_count++;
	}

	e80211_header_decode(buf, &hdr);

	if (hdr.type == E80211_PROTOCOL_INFO && hdr.length == 0) {
		u8 pi[4] = { MOCK_PI_VER,
			     (u8)(MOCK_PI_MASK & 0xFF),
			     (u8)(MOCK_PI_MASK >> 8),
			     MOCK_PI_NEXT_SEQ };

		rc = mock_deliver_frame(m, E80211_PROTOCOL_INFO, 1,
					m->dev_seq++, E80211_NO_ERROR, pi, 4);
	} else if (hdr.length == 0) {
		/* Host ACK of a device frame: captured, nothing to answer. */
	} else if (m->inject_oob > 0) {
		m->inject_oob--;
		rc = mock_deliver_frame(m, hdr.type, 1, hdr.seq,
					E80211_OUT_OF_BUFFERS, NULL, 0);
	} else if (m->inject_incorrect_seq) {
		m->inject_incorrect_seq = false;
		rc = mock_deliver_frame(m, hdr.type, 1, hdr.seq,
					E80211_INCORRECT_SEQUENCE, NULL, 0);
	} else {
		rc = mock_deliver_frame(m, hdr.type, 1, m->dev_seq++,
					E80211_NO_ERROR, m->resp, m->resp_len);
	}

	mutex_unlock(&m->lock);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Self-tests                                                          */
/* ------------------------------------------------------------------ */

static int selftest_fails;

#define MOCK_EXPECT(cond, fmt, ...)					\
	do {								\
		if (!(cond)) {						\
			selftest_fails++;				\
			pr_err("e80211 selftest FAIL: " fmt "\n",	\
			       ##__VA_ARGS__);				\
		}							\
	} while (0)

static void notif_cb(const u8 *payload, size_t len, void *user)
{
	unsigned int *count = user;

	(void)payload;
	(void)len;
	(*count)++;
}

/* Open a bus over a fresh mock; returns NULL on failure (fails the test). */
static struct e80211_bus *selftest_open(struct e80211_mock **mp)
{
	struct e80211_bus *bus;

	*mp = e80211_mock_create();
	if (!*mp) {
		selftest_fails++;
		return NULL;
	}
	bus = e80211_bus_create(e80211_mock_transport(*mp));
	if (IS_ERR(bus)) {
		MOCK_EXPECT(0, "bus_create");
		e80211_mock_destroy(*mp);
		*mp = NULL;
		return NULL;
	}
	if (e80211_bus_open(bus) != 0) {
		MOCK_EXPECT(0, "bus_open");
		e80211_bus_destroy(bus);
		e80211_mock_destroy(*mp);
		*mp = NULL;
		return NULL;
	}
	return bus;
}

static void selftest_handshake(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);

	if (!bus)
		return;
	MOCK_EXPECT(e80211_bus_protocol_version(bus) == MOCK_PI_VER,
		    "proto ver %u", e80211_bus_protocol_version(bus));
	MOCK_EXPECT(e80211_bus_supported_types(bus) == MOCK_PI_MASK,
		    "mask 0x%04x", e80211_bus_supported_types(bus));
	/* The handshake PI query is the only frame so far. */
	MOCK_EXPECT(e80211_mock_tx_count(m) == 1, "tx count %zu",
		    e80211_mock_tx_count(m));
	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

static void selftest_request_response(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc;

	if (!bus)
		return;
	e80211_mock_set_response(m, canned, sizeof(canned));
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 1000, NULL, NULL);
	MOCK_EXPECT(rc == 0, "request rc=%d", rc);
	MOCK_EXPECT(resp_len == 2, "resp_len=%zu", resp_len);
	MOCK_EXPECT(resp_len == 2 && resp[0] == 0x08 && resp[1] == 0x01,
		    "resp bytes %02x %02x",
		    resp_len > 0 ? resp[0] : 0, resp_len > 1 ? resp[1] : 0);
	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

static void selftest_out_of_buffers(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	u8 frame[16];
	struct e80211_header hdr;
	int rc, i, same_seq = 1;

	if (!bus)
		return;
	e80211_mock_set_response(m, canned, sizeof(canned));
	e80211_mock_inject_out_of_buffers(m, 2);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 1000, NULL, NULL);
	MOCK_EXPECT(rc == 0, "oob request rc=%d", rc);
	/* PI query + 3 request sends (2 OUT_OF_BUFFERS resends + success). */
	MOCK_EXPECT(e80211_mock_tx_count(m) == 4, "tx count %zu",
		    e80211_mock_tx_count(m));
	/* All three request frames carry the same seq (rolled back each
	 * time the device did not consume it). */
	for (i = 1; i < 4; i++) {
		if (e80211_mock_tx_get(m, i, frame, sizeof(frame)) < 0) {
			same_seq = 0;
			break;
		}
		e80211_header_decode(frame, &hdr);
		if (hdr.seq != MOCK_PI_NEXT_SEQ)
			same_seq = 0;
	}
	MOCK_EXPECT(same_seq, "out-of-buffers resend keeps seq %d",
		    MOCK_PI_NEXT_SEQ);
	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

static void selftest_incorrect_seq_resync(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	u8 frame[16];
	struct e80211_header hdr;
	int rc, resynced_pi = 0;

	if (!bus)
		return;
	e80211_mock_set_response(m, canned, sizeof(canned));
	e80211_mock_inject_incorrect_seq(m);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 1000, NULL, NULL);
	MOCK_EXPECT(rc == 0, "resync request rc=%d", rc);
	/* PI(query) + request + PI(resync) + request(resend) = 4 frames, and
	 * the 3rd frame is the resync PROTOCOL_INFO query. */
	MOCK_EXPECT(e80211_mock_tx_count(m) == 4, "tx count %zu",
		    e80211_mock_tx_count(m));
	if (e80211_mock_tx_get(m, 2, frame, sizeof(frame)) >= 0) {
		e80211_header_decode(frame, &hdr);
		resynced_pi = (hdr.type == E80211_PROTOCOL_INFO);
	}
	MOCK_EXPECT(resynced_pi, "resync issued a PI query");
	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

static void selftest_notification_and_ack(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);
	static const u8 note[2] = { 0x10, 0x01 };
	unsigned int notified = 0;
	u8 frame[16];
	struct e80211_header hdr;
	int rc;

	if (!bus)
		return;
	rc = e80211_bus_register_handler(bus, E80211_WIFI_MGMT, notif_cb,
					 &notified);
	MOCK_EXPECT(rc == 0, "register handler rc=%d", rc);
	/* Exclusive: a second claim of the same type fails -EBUSY. */
	MOCK_EXPECT(e80211_bus_register_handler(bus, E80211_WIFI_MGMT,
						notif_cb, &notified) == -EBUSY,
		    "double claim rejected");

	/* Unsolicited notification (no request pending) dispatches to the
	 * port handler. */
	e80211_mock_deliver(m, E80211_WIFI_MGMT, 1, note, sizeof(note));
	MOCK_EXPECT(notified == 1, "notification dispatched (%u)", notified);

	/* A device data frame with no_ack=0 is ACKed by the host: the ACK is
	 * a zero-length host->device frame echoing the seq. */
	{
		size_t before = e80211_mock_tx_count(m);

		e80211_mock_deliver(m, E80211_NET_IF_MGMT, 0, note,
				    sizeof(note));
		MOCK_EXPECT(e80211_mock_tx_count(m) == before + 1,
			    "host ACKed device frame");
		if (e80211_mock_tx_get(m, before, frame, sizeof(frame)) >= 0) {
			e80211_header_decode(frame, &hdr);
			MOCK_EXPECT(hdr.length == 0 && hdr.host == 0,
				    "ACK is zero-length host->device");
		}
	}

	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

static void selftest_seq_wrap(void)
{
	struct e80211_mock *m;
	struct e80211_bus *bus = selftest_open(&m);
	static const u8 payload[1] = { 0xaa };
	u8 frame[16];
	struct e80211_header hdr;
	int i;

	if (!bus)
		return;
	/* After handshake tx_seq == MOCK_PI_NEXT_SEQ (5). Fire 16 data
	 * frames; the seq must wrap 15 -> 0 and stay in range. */
	for (i = 0; i < 16; i++)
		e80211_bus_send(bus, E80211_WIFI_DATA, payload, sizeof(payload));

	MOCK_EXPECT(e80211_mock_tx_count(m) == 17, "tx count %zu",
		    e80211_mock_tx_count(m));
	for (i = 1; i < 17; i++) {
		if (e80211_mock_tx_get(m, i, frame, sizeof(frame)) < 0)
			break;
		e80211_header_decode(frame, &hdr);
		MOCK_EXPECT(hdr.seq <= E80211_SEQ_MAX, "seq %u in range",
			    hdr.seq);
	}
	/* The 16th send after seq 5 wraps: 5,6,...,15,0,1,...  frame index 16
	 * is the 16th send = seq (5 + 15) mod 16 = 4. */
	if (e80211_mock_tx_get(m, 16, frame, sizeof(frame)) >= 0) {
		e80211_header_decode(frame, &hdr);
		MOCK_EXPECT(hdr.seq == 4, "wrapped seq %u == 4", hdr.seq);
	}
	e80211_bus_destroy(bus);
	e80211_mock_destroy(m);
}

int e80211_mock_selftest(void)
{
	int before = selftest_fails;

	pr_info("e80211: running link-engine self-tests over mock transport\n");
	selftest_handshake();
	selftest_request_response();
	selftest_out_of_buffers();
	selftest_incorrect_seq_resync();
	selftest_notification_and_ack();
	selftest_seq_wrap();

	if (selftest_fails == before)
		pr_info("e80211: self-tests PASS\n");
	else
		pr_err("e80211: self-tests FAIL (%d)\n",
			selftest_fails - before);
	return selftest_fails == before ? 0 : -EINVAL;
}