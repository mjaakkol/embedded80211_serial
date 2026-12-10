// SPDX-License-Identifier: GPL-2.0 */
/*
 * M5 transport-model self-test — one identical scenario suite over the SDIO
 * and SPI host-transaction models.
 *
 * Both models wrap the same bus-agnostic device peer (e80211_simdev) and
 * expose the same link-engine surface, so the scenarios are written once
 * against a small backend abstraction and run unchanged per model. They prove
 * the M5 portability contract: the link core stays transport-agnostic, a model
 * delivers RX — including unsolicited frames — with no application TX pending,
 * reassembles frames that span block boundaries, and handles device removal.
 *
 * Runs from the module load hook (`insmod e80211.ko selftest=1`) after the M1
 * mock self-test. Returns the failure count.
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/string.h>

#include "e80211_link.h"
#include "e80211_bus.h"
#include "e80211_simdev.h"
#include "e80211_sdio_model.h"
#include "e80211_spi_model.h"
#include "e80211_model_test.h"

/* Expected PROTOCOL_INFO answer from the simdev peer (mirrors firmware). */
#define MODEL_PI_VER		1
#define MODEL_PI_MASK		0x019f

static int model_fails;

#define MODEL_EXPECT(cond, fmt, ...)					\
	do {								\
		if (!(cond)) {						\
			model_fails++;				\
			pr_err("e80211 model selftest FAIL: " fmt "\n",	\
			       ##__VA_ARGS__);				\
		}							\
	} while (0)

/* Backend abstraction: the suite below runs over SDIO and SPI unchanged. */
struct e80211_model_backend {
	const char *name;
	void *(*create)(void);
	void (*destroy)(void *);
	struct e80211_transport *(*transport)(void *);
	struct e80211_simdev *(*dev)(void *);
	void (*remove)(void *);
};

/* --- SDIO backend (the SPI backend slots in identically later) --- */
static void *sdio_create(void) { return e80211_sdio_model_create(); }
static void sdio_destroy(void *m) { e80211_sdio_model_destroy(m); }
static struct e80211_transport *sdio_transport(void *m)
{
	return e80211_sdio_model_transport(m);
}
static struct e80211_simdev *sdio_dev(void *m)
{
	return e80211_sdio_model_dev(m);
}
static void sdio_remove(void *m) { e80211_sdio_model_remove(m); }

static const struct e80211_model_backend sdio_backend = {
	.name		= "sdio",
	.create		= sdio_create,
	.destroy	= sdio_destroy,
	.transport	= sdio_transport,
	.dev		= sdio_dev,
	.remove		= sdio_remove,
};

/* --- SPI backend (identical suite) --- */
static void *spi_create(void) { return e80211_spi_model_create(); }
static void spi_destroy(void *m) { e80211_spi_model_destroy(m); }
static struct e80211_transport *spi_transport(void *m)
{
	return e80211_spi_model_transport(m);
}
static struct e80211_simdev *spi_dev(void *m)
{
	return e80211_spi_model_dev(m);
}
static void spi_remove(void *m) { e80211_spi_model_remove(m); }

static const struct e80211_model_backend spi_backend = {
	.name		= "spi",
	.create		= spi_create,
	.destroy	= spi_destroy,
	.transport	= spi_transport,
	.dev		= spi_dev,
	.remove		= spi_remove,
};

static void notif_cb(const u8 *payload, size_t len, void *user)
{
	unsigned int *count = user;

	(void)payload;
	(void)len;
	(*count)++;
}

/* Open a bus over a fresh model; returns the model, NULL on failure (the
 * failure is already recorded). Caller destroys bus then model. */
static void *model_open(const struct e80211_model_backend *be,
			struct e80211_bus **busp,
			struct e80211_simdev **devp)
{
	void *model = be->create();
	struct e80211_bus *bus;

	if (!model) {
		MODEL_EXPECT(0, "%s create", be->name);
		return NULL;
	}
	bus = e80211_bus_create(be->transport(model));
	if (IS_ERR(bus)) {
		MODEL_EXPECT(0, "%s bus_create", be->name);
		be->destroy(model);
		return NULL;
	}
	if (e80211_bus_open(bus) != 0) {
		MODEL_EXPECT(0, "%s bus_open", be->name);
		e80211_bus_destroy(bus);
		be->destroy(model);
		return NULL;
	}
	*busp = bus;
	*devp = be->dev(model);
	return model;
}

static void test_handshake(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	MODEL_EXPECT(e80211_bus_protocol_version(bus) == MODEL_PI_VER,
		    "%s proto ver %u", be->name,
		    e80211_bus_protocol_version(bus));
	MODEL_EXPECT(e80211_bus_supported_types(bus) == MODEL_PI_MASK,
		    "%s mask 0x%04x", be->name,
		    e80211_bus_supported_types(bus));
	/* The handshake PI query is the only host frame so far. */
	MODEL_EXPECT(e80211_simdev_tx_count(dev) == 1, "%s tx count %zu",
		    be->name, e80211_simdev_tx_count(dev));
	e80211_bus_destroy(bus);
	be->destroy(model);
}

static void test_request_response(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 1000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s request rc=%d", be->name, rc);
	MODEL_EXPECT(resp_len == 2 && resp[0] == 0x08 && resp[1] == 0x01,
		    "%s resp mismatch", be->name);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* The M5 core contract: an unsolicited device frame is delivered with no
 * application TX pending — the host-read poll picks it up off the data-ready
 * line, exactly as an SDIO host services the data-ready IRQ. */
static void test_unsolicited_no_tx(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 note[2] = { 0x10, 0x01 };
	unsigned int notified = 0;
	int i, rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	rc = e80211_bus_register_handler(bus, E80211_WIFI_MGMT, notif_cb,
					 &notified);
	MODEL_EXPECT(rc == 0, "%s register rc=%d", be->name, rc);
	e80211_simdev_inject_unsolicited(dev, E80211_WIFI_MGMT, 1, note,
					 sizeof(note));
	for (i = 0; i < 300 && !notified; i++)
		msleep(1);
	MODEL_EXPECT(notified == 1, "%s unsolicited not delivered (%u)",
		    be->name, notified);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

static void test_removal(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	be->remove(model);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 100, NULL, NULL);
	MODEL_EXPECT(rc != 0, "%s request after removal rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* --- SDIO-specific: a frame larger than one block window reassembles
 * byte-exact across multiple host reads. --- */
struct bb_ctx {
	unsigned int notified;
	size_t got_len;
	u8 got[80];
};

static void bb_cb(const u8 *payload, size_t len, void *user)
{
	struct bb_ctx *ctx = user;

	ctx->notified++;
	if (len <= sizeof(ctx->got)) {
		ctx->got_len = len;
		memcpy(ctx->got, payload, len);
	}
}

static void test_sdio_block_boundary(void)
{
	struct e80211_sdio_model *m = e80211_sdio_model_create();
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	struct bb_ctx ctx = { 0 };
	u8 payload[40];
	int i, rc;

	if (!m) {
		MODEL_EXPECT(0, "sdio bb create");
		return;
	}
	/* 8-byte blocks: the 44-byte frame (4 hdr + 40 payload) spans six
	 * host reads and must reassemble exactly. */
	e80211_sdio_model_set_block_size(m, 8);
	dev = e80211_sdio_model_dev(m);
	bus = e80211_bus_create(e80211_sdio_model_transport(m));
	if (IS_ERR(bus)) {
		MODEL_EXPECT(0, "sdio bb bus_create");
		e80211_sdio_model_destroy(m);
		return;
	}
	if (e80211_bus_open(bus) != 0) {
		MODEL_EXPECT(0, "sdio bb bus_open");
		e80211_bus_destroy(bus);
		e80211_sdio_model_destroy(m);
		return;
	}
	for (i = 0; i < (int)sizeof(payload); i++)
		payload[i] = (u8)(0xa0 + i);
	rc = e80211_bus_register_handler(bus, E80211_WIFI_DATA, bb_cb, &ctx);
	MODEL_EXPECT(rc == 0, "sdio bb register rc=%d", rc);
	e80211_simdev_inject_unsolicited(dev, E80211_WIFI_DATA, 1, payload,
					 sizeof(payload));
	for (i = 0; i < 300 && !ctx.notified; i++)
		msleep(1);
	MODEL_EXPECT(ctx.notified == 1, "sdio bb not delivered (%u)",
		    ctx.notified);
	MODEL_EXPECT(ctx.got_len == sizeof(payload), "sdio bb len %zu",
		    ctx.got_len);
	MODEL_EXPECT(ctx.got_len == sizeof(payload) &&
		     memcmp(ctx.got, payload, sizeof(payload)) == 0,
		    "sdio bb payload mismatch");
	e80211_bus_destroy(bus);
	e80211_sdio_model_destroy(m);
}

/* WIFI_DATA payload round-trip: the "data" leg of the identical suite over
 * every backend — an unsolicited data frame must arrive byte-exact with no
 * application TX pending. */
static void test_data(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	struct bb_ctx ctx = { 0 };
	u8 payload[48];
	int i;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	for (i = 0; i < (int)sizeof(payload); i++)
		payload[i] = (u8)(0x30 + i);
	MODEL_EXPECT(e80211_bus_register_handler(bus, E80211_WIFI_DATA,
						 bb_cb, &ctx) == 0,
		    "%s data register", be->name);
	e80211_simdev_inject_unsolicited(dev, E80211_WIFI_DATA, 1, payload,
					 sizeof(payload));
	for (i = 0; i < 300 && !ctx.notified; i++)
		msleep(1);
	MODEL_EXPECT(ctx.notified == 1, "%s data not delivered (%u)",
		    be->name, ctx.notified);
	MODEL_EXPECT(ctx.got_len == sizeof(payload) &&
		     memcmp(ctx.got, payload, sizeof(payload)) == 0,
		    "%s data payload mismatch", be->name);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* Re-run the M3/M4 wire fixtures (wildcard SCAN and SET_PS_CONFIG — no
 * SSID/PSK material) over every backend: the link engine must frame and
 * carry them identically on any transport. */
static void test_m34_fixtures(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 scan_req[] = { 0x08, 0x04, 0x22, 0x02, 0x08, 0x01 };
	static const u8 ps_req[] = { 0x08, 0x08, 0x42, 0x0D, 0x08, 0x01,
				     0x12, 0x09, 0x0A, 0x05, 0x08, 0x01,
				     0x20, 0xF4, 0x03, 0x10, 0x01 };
	static const u8 canned[2] = { 0x08, 0x01 };
	static const struct { const u8 *req; size_t len; } fx[] = {
		{ scan_req, sizeof(scan_req) },
		{ ps_req, sizeof(ps_req) },
	};
	u8 resp[64];
	size_t resp_len;
	int i, rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	for (i = 0; i < 2; i++) {
		resp_len = sizeof(resp);
		rc = e80211_bus_request(bus, E80211_WIFI_MGMT, fx[i].req,
					fx[i].len, resp, &resp_len, 1000,
					NULL, NULL);
		MODEL_EXPECT(rc == 0, "%s M3/M4 fixture %d rc=%d", be->name,
			    i, rc);
	}
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* ---- M6 recovery scenarios ---- */

/* Minimal field-1 varint request-id filter (single-byte values) — the same
 * discrimination the driver uses, so a test can tell the wanted response
 * apart from a stale same-type frame. */
static int req_id_filter(const u8 *payload, size_t len, void *user)
{
	return len >= 2 && payload[0] == 0x08 &&
	       payload[1] == *(const u8 *)user;
}

/* M6: a stale same-type frame queued ahead of a request must not corrupt
 * the correlation (the filter rejects it -> notification, request proceeds);
 * a duplicate frame arriving late — with nothing pending — must be safe,
 * and the link must keep serving requests afterwards. */
static void test_stale_and_late_frames(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x01, 0x12, 0x04 };
	static const u8 canned[2] = { 0x08, 0x01 };	/* request_id 1 */
	static const u8 stale[2] = { 0x08, 0x63 };	/* request_id 99 */
	u8 id = 1;
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	unsigned int notified = 0;
	int rc, i;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	MODEL_EXPECT(e80211_bus_register_handler(bus, E80211_WIFI_MGMT,
						notif_cb, &notified) == 0,
		    "%s register rc", be->name);
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	rc = e80211_simdev_inject_unsolicited(dev, E80211_WIFI_MGMT, 1,
						stale, sizeof(stale));
	MODEL_EXPECT(rc == 0, "%s inject stale rc=%d", be->name, rc);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 2000, req_id_filter, &id);
	MODEL_EXPECT(rc == 0, "%s request with stale queued rc=%d",
		    be->name, rc);
	for (i = 0; i < 300 && !notified; i++)
		msleep(1);
	MODEL_EXPECT(notified == 1, "%s stale not dispatched (%u)",
		    be->name, notified);

	/* Late duplicate: same payload, nothing pending -> notification,
	 * no state damage; the next request still works. */
	rc = e80211_simdev_inject_unsolicited(dev, E80211_WIFI_MGMT, 1,
						canned, sizeof(canned));
	MODEL_EXPECT(rc == 0, "%s inject late rc=%d", be->name, rc);
	for (i = 0; i < 300 && notified < 2; i++)
		msleep(1);
	MODEL_EXPECT(notified == 2, "%s late not dispatched (%u)",
		    be->name, notified);
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 2000, req_id_filter, &id);
	MODEL_EXPECT(rc == 0, "%s request after late rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* M6: a deaf device times out the request without hurting the link; after
 * it recovers, the next request succeeds. */
static void test_silent_timeout_recovery(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x05, 0x00, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	e80211_simdev_set_silent(dev, true);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 50, NULL, NULL);
	MODEL_EXPECT(rc == -ETIMEDOUT, "%s silent request rc=%d", be->name, rc);
	e80211_simdev_set_silent(dev, false);
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 2000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s recovery request rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* M6: peer reboot — after real traffic advanced the host seq, the device
 * rejects it (INCORRECT_SEQUENCE); the bus must re-handshake (resync) and
 * the retried request must succeed, link healthy afterwards. */
static void test_peer_reboot_resync(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x07, 0x3a, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc, i;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	for (i = 0; i < 3; i++) {
		resp_len = sizeof(resp);
		rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req,
					sizeof(req), resp, &resp_len,
					1000, NULL, NULL);
		MODEL_EXPECT(rc == 0, "%s warmup %d rc=%d", be->name, i, rc);
	}
	e80211_simdev_inject_incorrect_seq(dev);
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 2000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s resync+retry rc=%d", be->name, rc);
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 2000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s post-resync rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* M6: OUT_OF_BUFFERS saturation — within the retry budget the request
 * recovers; beyond it the bus reports -EBUSY and the link stays healthy
 * for the next request. */
static void test_out_of_buffers_saturation(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x03, 0x00, 0x00 };
	static const u8 canned[2] = { 0x08, 0x01 };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	int rc;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	e80211_simdev_set_response(dev, canned, sizeof(canned));
	e80211_simdev_inject_out_of_buffers(dev, 3);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 5000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s within budget rc=%d", be->name, rc);
	e80211_simdev_inject_out_of_buffers(dev, 9);
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 5000, NULL, NULL);
	MODEL_EXPECT(rc == -EBUSY, "%s exhausted rc=%d", be->name, rc);
	/* Three drops remain queued — still within budget. */
	resp_len = sizeof(resp);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 5000, NULL, NULL);
	MODEL_EXPECT(rc == 0, "%s after exhaustion rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

/* M6: teardown under load — remove the backend while device frames are
 * queued; the request must fail cleanly and destroy must not crash. */
static void test_teardown_with_pending_frames(const struct e80211_model_backend *be)
{
	void *model;
	struct e80211_bus *bus;
	struct e80211_simdev *dev;
	static const u8 req[4] = { 0x08, 0x07, 0x00, 0x00 };
	static const u8 data[4] = { 0xde, 0xad, 0xbe, 0xef };
	u8 resp[64];
	size_t resp_len = sizeof(resp);
	unsigned int notified = 0;
	int rc, i;

	model = model_open(be, &bus, &dev);
	if (!model)
		return;
	MODEL_EXPECT(e80211_bus_register_handler(bus, E80211_WIFI_DATA,
						notif_cb, &notified) == 0,
		    "%s register rc", be->name);
	for (i = 0; i < 8; i++)
		e80211_simdev_inject_unsolicited(dev, E80211_WIFI_DATA, 0,
						 data, sizeof(data));
	/* Removal races the host-read delivery of the queued frames. */
	be->remove(model);
	rc = e80211_bus_request(bus, E80211_WIFI_MGMT, req, sizeof(req),
				resp, &resp_len, 100, NULL, NULL);
	MODEL_EXPECT(rc != 0, "%s request after removal rc=%d", be->name, rc);
	e80211_bus_destroy(bus);
	be->destroy(model);
}

int e80211_model_selftest(void)
{
	model_fails = 0;

	/* Identical suite over every backend. */
	test_handshake(&sdio_backend);
	test_request_response(&sdio_backend);
	test_unsolicited_no_tx(&sdio_backend);
	test_data(&sdio_backend);
	test_m34_fixtures(&sdio_backend);
	test_removal(&sdio_backend);
	test_stale_and_late_frames(&sdio_backend);
	test_silent_timeout_recovery(&sdio_backend);
	test_peer_reboot_resync(&sdio_backend);
	test_out_of_buffers_saturation(&sdio_backend);
	test_teardown_with_pending_frames(&sdio_backend);
	/* The identical suite over the SPI backend. */
	test_handshake(&spi_backend);
	test_request_response(&spi_backend);
	test_unsolicited_no_tx(&spi_backend);
	test_data(&spi_backend);
	test_m34_fixtures(&spi_backend);
	test_removal(&spi_backend);
	test_stale_and_late_frames(&spi_backend);
	test_silent_timeout_recovery(&spi_backend);
	test_peer_reboot_resync(&spi_backend);
	test_out_of_buffers_saturation(&spi_backend);
	test_teardown_with_pending_frames(&spi_backend);
	/* SDIO-specific geometry test. */
	test_sdio_block_boundary();

	if (model_fails)
		pr_err("e80211 model selftest: %d failure(s)\n", model_fails);
	else
		pr_info("e80211 model selftest: all PASS\n");
	return model_fails;
}
