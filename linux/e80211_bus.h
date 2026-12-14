/* SPDX-License-Identifier: GPL-2.0 */
/*
 * embedded80211 Linux link engine (bus client).
 *
 * Kernel-side equivalent of the Zephyr reference host (embedded80211/zephyr/
 * host/bus.c): PROTOCOL_INFO handshake, host TX sequencing, ACK of device
 * data frames, request/response correlation, bounded retry/resync, and
 * per-type port dispatch. Sits on the transport abstraction (transport.h)
 * and reassembles RX with the incremental stream assembler (e80211_stream).
 *
 * Sequencing / ACK / recovery semantics mirror the firmware peer exactly
 * (device/serial/serial.c) and the handoff §3 rules:
 *   - PROTOCOL_INFO query consumes no host TX slot.
 *   - host TX seq advances mod 16; host frames use no_ack=1 (the device RX
 *     thread must not block on ACKs under backpressure — ADR 0013).
 *   - INCORRECT_SEQUENCE / LENGTH_TOO_LONG ACK -> re-handshake + retry once.
 *   - OUT_OF_BUFFERS ACK -> resend same seq, <=5 retries @20ms, then -EBUSY.
 *   - device->host frames are not sequence-checked by the host (the device
 *     owns host->device sequencing); an inbound data frame is ACKed unless
 *     its no_ack bit is set.
 */
#ifndef E80211_BUS_H
#define E80211_BUS_H

#include "e80211_types.h"
#include "e80211_transport.h"
#include "e80211_link.h"

struct e80211_bus;

/* Per-traffic-type receive handler (a "port"). Invoked from the bus RX
 * worker context with the frame payload. */
typedef void (*e80211_rx_handler_t)(const u8 *payload, size_t len, void *user);

/* Response discriminator for e80211_bus_request: return nonzero when a
 * same-type inbound frame is this request's response (else it is treated as
 * an asynchronous notification, dispatched to the port, and waiting
 * continues). NULL accepts the first same-type non-ACK frame. */
typedef int (*e80211_response_filter_t)(const u8 *payload, size_t len,
					void *user);

struct e80211_bus *e80211_bus_create(struct e80211_transport *t);
void e80211_bus_destroy(struct e80211_bus *bus);

/* Start the transport and run the PROTOCOL_INFO handshake: verify version,
 * learn the supported-types mask and the device's next expected host TX seq.
 * Returns 0 on success, negative errno otherwise. */
int e80211_bus_open(struct e80211_bus *bus);
void e80211_bus_close(struct e80211_bus *bus);

/* Register a receive handler (port) for a traffic type. Types are exclusive:
 * once claimed (e.g. Wi-Fi claims WIFI_MGMT/WIFI_DATA/NET_IF_MGMT), a second
 * claim fails -EBUSY. Returns 0 or negative errno. */
int e80211_bus_register_handler(struct e80211_bus *bus, int type,
				e80211_rx_handler_t cb, void *user);
void e80211_bus_release_handler(struct e80211_bus *bus, int type);

/* Fire-and-forget data frame (no_ack=1). Returns 0 or negative errno. */
int e80211_bus_send(struct e80211_bus *bus, int type, const u8 *payload,
		    size_t len);

/* Request/response roundtrip with bounded retry/resync (mirrors bus_request).
 * Single-flight: concurrent callers serialize on the request slot (the wire
 * carries no request ID); an interrupted wait returns -EINTR.
 * `resp`/`resp_len` receive the matching device->host payload. Returns 0,
 * -ETIMEDOUT, -EBUSY (out-of-buffers retries exhausted, or the seq slot was
 * taken by a concurrent sender while the device held the frame unconsumed),
 * -EIO (the device still rejects the seq/length after the resync) or
 * -EINVAL. */
int e80211_bus_request(struct e80211_bus *bus, int type, const u8 *req,
		       size_t req_len, u8 *resp, size_t *resp_len,
		       u32 timeout_ms, e80211_response_filter_t matches,
		       void *filter_user);

/* Negotiated link state (valid after e80211_bus_open). */
uint16_t e80211_bus_supported_types(struct e80211_bus *bus);
u8	e80211_bus_protocol_version(struct e80211_bus *bus);

#endif /* E80211_BUS_H */