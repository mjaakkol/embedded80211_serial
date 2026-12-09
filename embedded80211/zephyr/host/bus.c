/*
 * Host-side link-protocol bus client.
 *
 * Async mirror of the device-side serial.c. The host is the client: frames it
 * transmits clear the `host` bit (host->device), frames it receives set it
 * (device->host). The RX ISR parses the header and drains the payload out of
 * the UART FIFO; a single bus work item then validates and dispatches the
 * frame to a per-type handler or wakes a pending bus_request().
 *
 * Request/response semantics mirror cli_test/src/protocol.rs (Session::request):
 * drain-before-send, PROTOCOL_INFO resync consumes no sequence slot, and an
 * INCORRECT_SEQUENCE_NUMBER or LENGTH_TOO_LONG (CRC mismatch) error ACK
 * triggers exactly one resync+retry.
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

#include <embedded80211/serial.h>
#include <embedded80211/bus.h>

LOG_MODULE_REGISTER(bus, LOG_LEVEL_INF);

#define BUS_TX_TIMEOUT_MS 500
#define BUS_SYNC_RETRIES 30
#define BUS_SYNC_TIMEOUT_MS 500

#if DT_NODE_EXISTS(DT_CHOSEN(embedded80211_bus))
#define BUS_UART DT_CHOSEN(embedded80211_bus)
#else
#define BUS_UART -1
#endif

/* Completed-frame ring slots between the RX ISR and the RX work item.
 * The ISR snapshots each completed frame into a free slot; rx_work
 * drains the slots in arrival order. A ring (not a single slot) lets
 * frames that complete while rx_work dispatches an earlier frame queue
 * up instead of being dropped: HCI command bursts (bt_enable) and
 * concurrent Wi-Fi data frames otherwise overrun a single slot and the
 * lost HCI Command Complete trips a fatal hci_core timeout assert.
 */
#define BUS_RX_RING_SLOTS 8U

/* Desync recovery (ADR 0012): the device->host stream can lose bytes when
 * the device CDC-ACM TX ring overflows under load; the frame parser then
 * consumes payload as headers and never recovers on its own. After
 * BUS_HUNT_STREAK consecutive invalid frames, rx_work arms a hunt: the ISR
 * scans raw bytes for a PROTOCOL_INFO response signature (the query is
 * sequence-exempt and the response has a fixed format) and resynchronizes
 * the parser to the frame boundary that follows it. */
#define BUS_HUNT_STREAK 4U
#define BUS_HUNT_RETRY_MS 300
#define BUS_HUNT_DEADLINE_MS 5000

struct bus_rx_slot {
	uint8_t buf[E80211_BUS_RX_BUF_SIZE];
	struct bus_header hdr;
	uint8_t hdr_wire[4];
	uint8_t trailer[SERIAL_CRC_LEN];
};

struct bus_state {
	const struct device *uart;
	/* RX state machine (header + payload drained in ISR context). */
	enum ParsingState state;
	struct bus_header hdr;
	size_t bytes_read;
	/* Raw 4 header wire bytes + CRC32C trailer of the frame being parsed. */
	uint8_t hdr_wire[4];
	uint8_t trailer[SERIAL_CRC_LEN];
	size_t trailer_read;
	uint8_t rx_buf[E80211_BUS_RX_BUF_SIZE];
	/* Completed-frame ring (see bus_rx_slot). The ISR writes
	 * ring[rx_ring_head] then advances head; rx_work consumes
	 * ring[rx_ring_tail] then advances tail. Full when
	 * ((head + 1) & (BUS_RX_RING_SLOTS - 1)) == tail.
	 */
	struct bus_rx_slot rx_ring[BUS_RX_RING_SLOTS];
	uint32_t rx_ring_head;
	uint32_t rx_ring_tail;
	/* Frames dropped because the ring was full when one completed. */
	uint32_t rx_dropped;
	/* Desync recovery state (see BUS_HUNT_* above). invalid_streak is
	 * owned by rx_work; the hunt_* scan fields by the ISR; hunt and
	 * hunt_deadline by rx_work/hunt_work. */
	uint32_t invalid_streak;
	volatile bool hunt;
	uint8_t hunt_state;
	uint8_t hunt_b1;
	uint16_t hunt_skip;
	int64_t hunt_deadline;
	struct k_work_delayable hunt_work;
	struct k_work rx_work;
	/* Spinlock guarding the RX parse state machine against concurrent
	 * access from the UART ISR and the RX work item.
	 */
	struct k_spinlock rx_lock;
	/* Sequence counters. tx_seq: host->device. rx_seq: device->host (the
	 * host does not sequence-check device->host frames; see note below). */
	uint8_t tx_seq;
	uint8_t rx_seq;
	/* Request/response handshake. */
	struct k_sem rx_sem;
	struct k_mutex tx_mutex;
	volatile bool request_pending;
	struct bus_header last_hdr;
	/* Learned at bus_open(). */
	uint16_t supported_types;
	bus_rx_handler_t handler[SERIAL_TYPE_UNKNOWN];
	void *handler_user[SERIAL_TYPE_UNKNOWN];
	bool opened;
	/* Runtime per-frame CRC32C feature (off by default). */
	bool crc_enabled;
};

static struct bus_state bus = {
	.rx_sem = Z_SEM_INITIALIZER(bus.rx_sem, 0, 1),
	.tx_mutex = Z_MUTEX_INITIALIZER(bus.tx_mutex),
};

/*
 * Write a block to the UART with backpressure. Mirrors serial_data_tx(). A
 * healthy device drains the pipe fast; the bound guards against a wedged
 * device, where the FIFO never drains.
 */
static int bus_data_tx(const struct device *dev, const uint8_t *data, size_t len)
{
	size_t written = 0;
	int64_t start = k_uptime_get();

	while (written < len) {
		int n = uart_fifo_fill(dev, data + written, len - written);

		if (n < 0) {
			return n;
		}
		if (n > 0) {
			written += (size_t)n;
			continue;
		}
		if (k_uptime_get() - start > BUS_TX_TIMEOUT_MS) {
			LOG_ERR("%u of %u TX bytes unsent (TX FIFO full %d ms)",
				(unsigned int)written, (unsigned int)len, BUS_TX_TIMEOUT_MS);
			return -ENOSPC;
		}
		k_busy_wait(10);
	}
	return 0;
}

static void bus_send_raw(const struct bus_header *hdr, const uint8_t *payload,
			 size_t len)
{
	struct bus_header h = *hdr;
	uint8_t wire[4];

	if (bus.crc_enabled) {
		h.crc = 1;
	}
	bus_header_encode(&h, wire);
	k_mutex_lock(&bus.tx_mutex, K_FOREVER);
	bus_data_tx(bus.uart, wire, sizeof(wire));
	if (payload != NULL && len > 0U) {
		bus_data_tx(bus.uart, payload, len);
	}
	if (bus.crc_enabled) {
		uint32_t crc = serial_frame_crc(wire, payload, len);
		uint8_t trailer[SERIAL_CRC_LEN] = {
			(uint8_t)(crc >> 24), (uint8_t)(crc >> 16),
			(uint8_t)(crc >> 8),  (uint8_t)(crc),
		};

		bus_data_tx(bus.uart, trailer, sizeof(trailer));
	}
	k_mutex_unlock(&bus.tx_mutex);
}

static void bus_send_ack(enum SerialType type, uint8_t seq, enum ErrorType error)
{
	struct bus_header ack = {
		.type = type,
		.no_ack = false,
		.host = false,
		.error = error,
		.reserved = 0,
		.seq = seq,
		.length = 0,
	};

	bus_send_raw(&ack, NULL, 0);
}


static void bus_send_pi_query(void)
{
	struct bus_header query = {
		.type = SERIAL_TYPE_PROTOCOL_INFO,
		.no_ack = true,
		.host = false,
		.error = 0,
		.reserved = 0,
		.seq = bus.tx_seq,
		.length = 0,
	};

	/* PROTOCOL_INFO consumes no sequence slot: tx_seq unchanged. */
	bus_send_raw(&query, NULL, 0);
}

/*
 * Desync recovery scan (ISR context, rx_lock held): consume bytes looking
 * for a PROTOCOL_INFO response signature — 0x27 (type 7 | host), any
 * seq/crc byte, big-endian length 4, protocol version — then skip the
 * remainder of that frame (3 payload bytes + CRC trailer when flagged) so
 * the parser resumes at a known frame boundary. The host->device sequence
 * state is unaffected by the desync (only the device->host stream is
 * corrupted), so no sequence resynchronization is needed afterwards.
 */
static void bus_hunt_scan(const struct device *dev)
{
	uint8_t b;

	while (bus.hunt && uart_fifo_read(dev, &b, 1) == 1) {
		if (bus.hunt_skip > 0U) {
			bus.hunt_skip--;
			if (bus.hunt_skip == 0U) {
				bus.hunt = false;
				bus.hunt_state = 0;
				bus.state = PARSING_STATE_TYPE;
				bus.bytes_read = 0;
				bus.trailer_read = 0;
				bus.invalid_streak = 0;
				LOG_WRN("Bus RX resynchronized (PI hunt)");
			}
			continue;
		}

		switch (bus.hunt_state) {
		case 0:
			if (b == 0x27U) {
				bus.hunt_state = 1;
			}
			break;
		case 1:
			bus.hunt_b1 = b;
			bus.hunt_state = 2;
			break;
		case 2:
			bus.hunt_state = (b == 0x00U) ? 3 : 0;
			break;
		case 3:
			bus.hunt_state = (b == 0x04U) ? 4 : 0;
			break;
		case 4:
			if (b == SERIAL_PROTOCOL_VERSION) {
				bus.hunt_skip = (uint16_t)(3U +
					((bus.hunt_b1 & 0x01U) ? SERIAL_CRC_LEN
							      : 0U));
				bus.hunt_state = 0;
			} else {
				bus.hunt_state = 0;
			}
			break;
		default:
			bus.hunt_state = 0;
			break;
		}
	}
}

static void bus_hunt_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!bus.hunt) {
		return;
	}
	if (k_uptime_get() >= bus.hunt_deadline) {
		bus.hunt = false;
		bus.hunt_state = 0;
		bus.hunt_skip = 0;
		bus.invalid_streak = 0;
		LOG_ERR("PI hunt timed out; RX stream still desynchronized");
		return;
	}
	bus_send_pi_query();
	k_work_schedule(&bus.hunt_work, K_MSEC(BUS_HUNT_RETRY_MS));
}

static void bus_arm_hunt(void)
{
	LOG_WRN("RX stream desync suspected (%u invalid frames); "
		"arming PROTOCOL_INFO hunt", bus.invalid_streak);
	bus.hunt = true;
	bus.hunt_state = 0;
	bus.hunt_skip = 0;
	bus.hunt_deadline = k_uptime_get() + BUS_HUNT_DEADLINE_MS;
	bus_send_pi_query();
	k_work_schedule(&bus.hunt_work, K_MSEC(BUS_HUNT_RETRY_MS));
}

/*
 * UART RX interrupt callback. Reads header bytes (4) one at a time from the
 * FIFO and advances the parse state machine, then drains the payload (and
 * CRC32C trailer, if requested) out of the FIFO as well.
 *
 * Draining happens here, in ISR context, and not in the work item: the RX
 * interrupt is level-triggered on the FIFO level. If the ISR left a full
 * payload in the FIFO, the interrupt would stay asserted and re-enter this
 * handler forever, starving the system workqueue that is supposed to drain
 * the FIFO — a hard wedge. Byte-at-a-time serial hardware hides this (the
 * FIFO level falls between byte arrivals); emulators that deliver a whole
 * frame at once expose it.
 */
static void bus_rx_isr(const struct device *dev, void *user_data)
{
	ARG_UNUSED(user_data);
	uint8_t b;
	k_spinlock_key_t key;

	key = k_spin_lock(&bus.rx_lock);


	if (bus.hunt) {
		bus_hunt_scan(dev);
		k_spin_unlock(&bus.rx_lock, key);
		return;
	}
	while (bus.state != PARSING_STATE_DATA) {
		if (uart_fifo_read(dev, &b, 1) != 1) {
			break;
		}

		switch (bus.state) {
		case PARSING_STATE_TYPE:
			bus.hdr.type = b & 0x0F;
			bus.hdr.no_ack = (b >> 4) & 0x1;
			bus.hdr.host = (b >> 5) & 0x1;
			bus.hdr.error = (b >> 6) & 0x3;
			bus.hdr_wire[0] = b;
			bus.bytes_read = 0;
			bus.state = PARSING_STATE_SEQUENCE_NUMBER;
			break;
		case PARSING_STATE_SEQUENCE_NUMBER:
			bus.hdr.crc = b & 0x01;
			bus.hdr.reserved = (b >> 1) & 0x07;
			bus.hdr.seq = (b >> 4) & 0x0F;
			bus.hdr_wire[1] = b;
			bus.state = PARSING_STATE_LENGTH1;
			break;
		case PARSING_STATE_LENGTH1:
			bus.hdr.length = (uint16_t)(b << 8);
			bus.hdr_wire[2] = b;
			bus.state = PARSING_STATE_LENGTH2;
			break;
		case PARSING_STATE_LENGTH2:
			bus.hdr.length |= b;
			bus.hdr_wire[3] = b;
			bus.trailer_read = 0;
			if (bus.hdr.length == 0U) {
				/*
				 * Length 0: an ACK (any type) or a PROTOCOL_INFO
				 * query. Both complete the header; the payload
				 * stage is a no-op.
				 */
				bus.state = PARSING_STATE_DATA;
			} else if (bus.hdr.length > SERIAL_MAX_PAYLOAD_LEN) {
				/* Garbage or a desynced stream: drop and resync.
				 * No error ACK here: this runs in the ISR under
				 * rx_lock, and bus_send_ack() takes tx_mutex —
				 * mutexes must not be taken from ISR context.
				 */
				LOG_ERR("Payload too long: %u > %u", bus.hdr.length,
					SERIAL_MAX_PAYLOAD_LEN);
				bus.state = PARSING_STATE_TYPE;
			} else {
				bus.state = PARSING_STATE_DATA;
			}
			break;
		default:
			bus.state = PARSING_STATE_TYPE;
			break;
		}
	}

	if (bus.state != PARSING_STATE_DATA) {
		k_spin_unlock(&bus.rx_lock, key);
		return;
	}

	/* Drain payload + trailer until the FIFO is empty or the frame is
	 * complete.
	 */
	const size_t total = bus.hdr.length +
		((size_t)bus.hdr.crc * SERIAL_CRC_LEN);

	while (bus.bytes_read + bus.trailer_read < total) {
		uint8_t *dst;
		size_t remaining;
		int n;

		if (bus.bytes_read < bus.hdr.length) {
			dst = bus.rx_buf + bus.bytes_read;
			remaining = bus.hdr.length - bus.bytes_read;
		} else {
			dst = bus.trailer + bus.trailer_read;
			remaining = SERIAL_CRC_LEN - bus.trailer_read;
		}

		n = uart_fifo_read(dev, dst, remaining);
		if (n <= 0) {
			/* FIFO empty: frame continues on the next RX event. */
			LOG_DBG("RX FIFO empty mid-frame: %u/%u",
				(unsigned)(bus.bytes_read + bus.trailer_read),
				(unsigned)total);
			break;
		}
		if (bus.bytes_read < bus.hdr.length) {
			bus.bytes_read += (size_t)n;
		} else {
			bus.trailer_read += (size_t)n;
		}
	}

	if (bus.bytes_read + bus.trailer_read == total) {
		uint32_t next = (bus.rx_ring_head + 1) & (BUS_RX_RING_SLOTS - 1);

		if (next != bus.rx_ring_tail) {
			/* Snapshot the completed frame into a free ring
			 * slot and reset the parse state. The RX interrupt
			 * is still asserted while bytes remain in the FIFO,
			 * so a re-entered ISR must parse the NEXT frame —
			 * without the reset it would re-submit this
			 * completed frame forever, starving rx_work and
			 * every other interrupt (the guest wedges at 100%
			 * CPU).
			 */
			struct bus_rx_slot *slot = &bus.rx_ring[bus.rx_ring_head];

			slot->hdr = bus.hdr;
			memcpy(slot->hdr_wire, bus.hdr_wire,
			       sizeof(slot->hdr_wire));
			memcpy(slot->trailer, bus.trailer,
			       sizeof(slot->trailer));
			memcpy(slot->buf, bus.rx_buf, bus.hdr.length);
			bus.rx_ring_head = next;
		} else {
			/* Ring full: rx_work is more than
			 * BUS_RX_RING_SLOTS-1 frames behind. Drop; async
			 * data is transient and mgmt frames are re-sent by
			 * the device while unacked. */
			bus.rx_dropped++;
		}
		bus.state = PARSING_STATE_TYPE;
		bus.bytes_read = 0;
		bus.trailer_read = 0;
		k_spin_unlock(&bus.rx_lock, key);
		(void)k_work_submit(&bus.rx_work);
		return;
	}

	k_spin_unlock(&bus.rx_lock, key);
}

/*
 * Dispatch one validated device->host frame: acknowledge data frames,
 * hand a frame to a pending requester, or deliver async data to the
 * registered type handler. The payload points at the ring slot buffer,
 * which stays stable until rx_work consumes the slot.
 */
static void bus_rx_dispatch(struct bus_header hdr, const uint8_t *payload,
			    size_t length)
{
	if (length == 0U) {
		/* ACK from the device. */
		if (bus.request_pending) {
			bus.last_hdr = hdr;
			k_sem_give(&bus.rx_sem);
		}
		return;
	}

	/* Data frame from the device. Acknowledge it (the device discards
	 * host ACKs; this keeps the link symmetric). */
	if (!hdr.no_ack) {
		bus_send_ack(hdr.type, hdr.seq, ERROR_TYPE_NO_ERROR);
	}
	if (bus.request_pending) {
		bus.last_hdr = hdr;
		k_sem_give(&bus.rx_sem);
	} else {
		bus_rx_handler_t cb = bus.handler[hdr.type];

		if (cb != NULL) {
			cb(payload, length, bus.handler_user[hdr.type]);
		}
	}
}

/*
 * Bus work item: drain the completed-frame ring, validating and
 * dispatching (or capturing for a pending requester) each frame in
 * arrival order. The ISR has already moved the header, payload, and
 * trailer out of the UART FIFO into ring slots (see bus_rx_isr); this
 * runs in thread context and only validates and dispatches.
 *
 * The host does NOT sequence-check device->host frames. The device is the
 * authority for host->device sequencing; the device->host stream is read in
 * order. (Sequence-checking here would desync after the PROTOCOL_INFO
 * handshake, whose response advances the device's TX counter. This matches
 * the reference host in cli_test/src/protocol.rs, which never checks the
 * device->host sequence.)
 */
static void bus_rx_work(struct k_work *work)
{
	ARG_UNUSED(work);
	uint32_t dropped;
	k_spinlock_key_t key;

	/* Drain the ring in arrival order. A slot is consumed (tail
	 * advanced) only after its frame has been dispatched, so the ISR
	 * cannot overwrite a slot buffer while a handler still reads it;
	 * the tail advance is taken under rx_lock so the ISR's full check
	 * observes it. The payload is never copied to the stack: the
	 * workqueue stack is only 4 KiB.
	 */
	while (bus.rx_ring_tail != bus.rx_ring_head) {
		uint32_t idx = bus.rx_ring_tail;
		struct bus_rx_slot *slot = &bus.rx_ring[idx];
		struct bus_header hdr = slot->hdr;
		uint8_t hdr_wire[4];
		uint8_t trailer[SERIAL_CRC_LEN];
		size_t length = hdr.length;

		memcpy(hdr_wire, slot->hdr_wire, sizeof(hdr_wire));
		memcpy(trailer, slot->trailer, sizeof(trailer));

		if (bus_validate_rx(&hdr) != 0) {
			LOG_ERR("Dropping invalid frame (type %u len %u)",
				hdr.type, hdr.length);
			if (++bus.invalid_streak >= BUS_HUNT_STREAK &&
			    !bus.hunt) {
				bus_arm_hunt();
			}
		} else if (hdr.crc != 0U) {
			bus.invalid_streak = 0;
			/* Verify the CRC32C trailer when requested. A
			 * mismatch drops the frame without dispatching or
			 * acknowledging it. */
			uint32_t expected = ((uint32_t)trailer[0] << 24) |
					    ((uint32_t)trailer[1] << 16) |
					    ((uint32_t)trailer[2] << 8) |
					    (uint32_t)trailer[3];
			uint32_t actual = serial_frame_crc(hdr_wire,
							   slot->buf,
							   length);

			if (actual != expected) {
				LOG_ERR("CRC32C mismatch (type %u len %u): "
					"expected 0x%08x, got 0x%08x",
					hdr.type, (unsigned int)length,
					(unsigned int)expected,
					(unsigned int)actual);
			} else {
				bus_rx_dispatch(hdr, slot->buf, length);
			}
		} else {
			bus.invalid_streak = 0;
			bus_rx_dispatch(hdr, slot->buf, length);
		}

		key = k_spin_lock(&bus.rx_lock);
		bus.rx_ring_tail = (idx + 1) & (BUS_RX_RING_SLOTS - 1);
		k_spin_unlock(&bus.rx_lock, key);
	}

	key = k_spin_lock(&bus.rx_lock);
	dropped = bus.rx_dropped;
	bus.rx_dropped = 0;
	k_spin_unlock(&bus.rx_lock, key);

	if (dropped != 0U) {
		LOG_WRN("Dropped %u RX frame(s): RX ring full",
			(unsigned int)dropped);
	}
}

static int bus_sync(void)
{
	for (int attempt = 0; attempt < BUS_SYNC_RETRIES; attempt++) {
		struct bus_header query = {
			.type = SERIAL_TYPE_PROTOCOL_INFO,
			.no_ack = true,
			.host = false,
			.error = 0,
			.reserved = 0,
			.seq = bus.tx_seq,
			.length = 0,
		};

		/* Discard any stale frame so the handshake reads a fresh
		 * response. */
		while (k_sem_take(&bus.rx_sem, K_NO_WAIT) == 0) {
			;
		}

		bus.request_pending = true;
		bus_send_raw(&query, NULL, 0);
		/* PROTOCOL_INFO consumes no sequence slot: tx_seq unchanged. */

		if (k_sem_take(&bus.rx_sem, K_MSEC(BUS_SYNC_TIMEOUT_MS)) != 0) {
			bus.request_pending = false;
			continue;
		}

		if (bus.last_hdr.type == SERIAL_TYPE_PROTOCOL_INFO &&
		    bus.last_hdr.length == 4U) {
			const uint8_t *p = bus.rx_buf;

			bus.request_pending = false;
			if (p[0] != SERIAL_PROTOCOL_VERSION) {
				LOG_ERR("Protocol version mismatch: %u (want %u)",
					p[0], SERIAL_PROTOCOL_VERSION);
				return -ENOTSUP;
			}
			bus.supported_types = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
			bus.tx_seq = p[3];
			LOG_INF("Bus synced: version %u, types 0x%04x, next seq %u",
				p[0], bus.supported_types, p[3]);
			return 0;
		}
		bus.request_pending = false;
	}
	return -ETIMEDOUT;
}

int bus_open(void)
{
	if (bus.opened) {
		return 0;
	}

#if DT_NODE_EXISTS(DT_CHOSEN(embedded80211_bus))
	bus.uart = DEVICE_DT_GET(BUS_UART);
#else
	LOG_ERR("No embedded80211-bus UART chosen in device tree");
	return -ENODEV;
#endif

	if (!device_is_ready(bus.uart)) {
		LOG_ERR("Bus UART not ready");
		return -ENODEV;
	}

	bus.state = PARSING_STATE_TYPE;
	bus.bytes_read = 0;
	bus.rx_seq = 0;
	bus.tx_seq = 0;
	k_work_init(&bus.rx_work, bus_rx_work);
	k_work_init_delayable(&bus.hunt_work, bus_hunt_work_fn);
	bus.hunt = false;
	bus.hunt_state = 0;
	bus.hunt_skip = 0;
	bus.invalid_streak = 0;
	/* rx_sem / tx_mutex are statically initialized. */

	uart_irq_callback_user_data_set(bus.uart, bus_rx_isr, NULL);
	uart_irq_rx_enable(bus.uart);

	int rc = bus_sync();


	/*
	 * Mark opened only on a completed handshake. virt_wifi / virt_bt call
	 * bus_open() from device init, before main(); if that first sync fails
	 * (device not up yet), a later bus_open() must retry the handshake
	 * instead of returning a cached success with supported_types == 0.
	 */
	if (rc == 0) {
		bus.opened = true;
	}
	return rc;
}

int bus_register_handler(int type, bus_rx_handler_t cb)
{
	if (type < 0 || type >= SERIAL_TYPE_UNKNOWN) {
		return -EINVAL;
	}
	bus.handler[type] = cb;
	return 0;
}

void bus_set_handler_user(int type, void *user)
{
	if (type >= 0 && type < SERIAL_TYPE_UNKNOWN) {
		bus.handler_user[type] = user;
	}
}

int bus_send(int type, const uint8_t *payload, size_t len)
{
	if (!bus.opened) {
		return -ENODEV;
	}
	if (type < 0 || type >= SERIAL_TYPE_UNKNOWN) {
		return -EINVAL;
	}
	if (bus_validate_tx((enum SerialType)type, (uint16_t)len) != 0) {
		return -EINVAL;
	}

	struct bus_header hdr = {
		.type = (enum SerialType)type,
		/* no_ack: the device's ACK of a host frame is sent by its
		 * serial RX thread; if the host drain stalls (TX ring
		 * backpressure, ADR 0011) that ACK blocks the RX thread,
		 * the device RX ring overflows and host->device bytes are
		 * lost, desyncing the device parser. The host never waits
		 * for these ACKs (data is fire-and-forget; requests wait
		 * for the response frame), and device error ACKs are sent
		 * unconditionally, so suppress them. */
		.no_ack = true,
		.host = false,
		.error = 0,
		.reserved = 0,
		.seq = bus.tx_seq,
		.length = (uint16_t)len,
	};

	bus.tx_seq = bus_seq_next(bus.tx_seq);
	bus_send_raw(&hdr, payload, len);
	return 0;
}

int bus_request(int type, const uint8_t *req, size_t req_len,
		uint8_t *resp, size_t *resp_len, uint32_t timeout_ms,
		bus_response_filter_t matches)
{
	if (!bus.opened) {
		return -ENODEV;
	}
	if (type < 0 || type >= SERIAL_TYPE_UNKNOWN) {
		return -EINVAL;
	}
	if (bus_validate_tx((enum SerialType)type, (uint16_t)req_len) != 0) {
		return -EINVAL;
	}

	bool resynced = false;
	int buf_retries = 0;

	/* Outer: resend after a resync (at most once) and after each
	 * OUT_OF_BUFFERS drop (bounded by buf_retries). */
	while (true) {
		struct bus_header hdr = {
			.type = (enum SerialType)type,
			/* no_ack: see bus_send() — suppress the device's
			 * RX-thread ACK, which can block under TX
			 * backpressure and lose host->device bytes. */
			.no_ack = true,
			.host = false,
			.error = 0,
			.reserved = 0,
			.seq = bus.tx_seq,
			.length = (uint16_t)req_len,
		};

		bus.tx_seq = bus_seq_next(bus.tx_seq);
		bus.request_pending = true;
		bus_send_raw(&hdr, req, req_len);

		while (true) {
			if (k_sem_take(&bus.rx_sem, K_MSEC(timeout_ms)) != 0) {
				bus.request_pending = false;
				return -ETIMEDOUT;
			}

			struct bus_header last = bus.last_hdr;

			if (last.length == 0U) {
				/* ACK. */
				if ((last.error == ERROR_TYPE_INCORRECT_SEQUENCE_NUMBER ||
				     last.error == ERROR_TYPE_LENGTH_TOO_LONG) &&
				    !resynced) {
					/* Resync and resend exactly once. */
					bus.request_pending = false;
					if (bus_sync() != 0) {
						return -ETIMEDOUT;
					}
					resynced = true;
					break;
				}
				if (last.error == ERROR_TYPE_OUT_OF_BUFFERS) {
					/* The device dropped the frame: its client
					 * buffer was busy. It did not consume the
					 * sequence number, so back off and resend
					 * with the same seq. */
					if (buf_retries >= 5) {
						bus.request_pending = false;
						return -EBUSY;
					}
					buf_retries++;
					bus.tx_seq = bus_seq_prev(bus.tx_seq);
					bus.request_pending = false;
					k_msleep(20);
					break;
				}
				/* Success ACK: the response follows. */
				continue;
			}

			/* Data frame. */
			if (last.type == (enum SerialType)type) {
				if (matches != NULL &&
				    !matches(bus.rx_buf, last.length)) {
					/* Same type, but not this request's
					 * response (e.g. an asynchronous
					 * notification): dispatch it to the
					 * type's handler and keep waiting.
					 */
					bus_rx_handler_t nb = bus.handler[last.type];

					if (nb != NULL) {
						nb(bus.rx_buf, last.length,
						   bus.handler_user[last.type]);
					}
					continue;
				}
				if (resp != NULL && resp_len != NULL) {
					size_t n = MIN(last.length,
							E80211_BUS_RX_BUF_SIZE);

					memcpy(resp, bus.rx_buf, n);
					*resp_len = n;
				}
				bus.request_pending = false;
				return 0;
			}

			/* Asynchronous frame of another type: dispatch and
			 * keep waiting for the matching response. */
			bus_rx_handler_t cb = bus.handler[last.type];

			if (cb != NULL) {
				cb(bus.rx_buf, last.length, bus.handler_user[last.type]);
			}
		}
	}
}

uint16_t bus_supported_types(void)
{
	return bus.supported_types;
}

void bus_set_crc_enabled(bool enabled)
{
	bus.crc_enabled = enabled;
	LOG_INF("Per-frame CRC32C %s", enabled ? "enabled" : "disabled");
}
