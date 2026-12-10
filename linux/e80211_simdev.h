/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Simulated device peer for the M5 transport-portability models (SDIO/SPI).
 * See e80211_simdev.c for the design notes.
 *
 * e80211_simdev is the bus-agnostic device side of the link. It consumes
 * complete host->device frames (a model hands it one per send_frame) and
 * produces complete device->host frames — the PROTOCOL_INFO handshake
 * answer, a canned response, an injected error ACK, or an unsolicited
 * notification — into a bounded output FIFO. The model's host-read path
 * drains that FIFO (simdev_pop) and delivers each frame to the link core via
 * sink->rx_frame, which is what makes RX a host-initiated pull rather than a
 * push from the device.
 *
 * The peer mirrors the firmware semantics the link core was validated
 * against in M1 (see e80211_mock.c): PROTOCOL_INFO answer, response echo,
 * OUT_OF_BUFFERS / INCORRECT_SEQUENCE error ACKs, device TX sequencing and
 * host TX capture. It knows nothing about SDIO or SPI framing; each model
 * wraps it with its own bus transaction semantics (FIFO window and block
 * padding for SDIO, length discovery and clocked transfers for SPI) so the
 * same link-engine test suite runs unchanged over both.
 */
#ifndef E80211_SIMDEV_H
#define E80211_SIMDEV_H

#include "e80211_types.h"

struct e80211_simdev;

/* Output FIFO of device->host frames awaiting a host read. */
#define E80211_SIMDEV_OUT_MAX		16
#define E80211_SIMDEV_FRAME_MAX		512
/* Captured host->device frames (test assertions). */
#define E80211_SIMDEV_TX_MAX		24
#define E80211_SIMDEV_TX_FRAME_MAX	256
/* Canned response payload. */
#define E80211_SIMDEV_RESP_MAX		256

struct e80211_simdev *e80211_simdev_create(void);
void e80211_simdev_destroy(struct e80211_simdev *d);

/* Host->device: consume one complete serialized host frame. The peer
 * captures it and may enqueue a device->host answer (handshake, canned
 * response, or injected error ACK) into the output FIFO. Returns 0, or
 * negative errno on a malformed frame. */
int e80211_simdev_rx(struct e80211_simdev *d, const u8 *frame, size_t len);

/* Host read: dequeue the next complete device->host frame into `out`
 * (cap bytes). Returns the frame length, or 0 when the FIFO is empty. */
size_t e80211_simdev_pop(struct e80211_simdev *d, u8 *out, size_t cap);

/* True when at least one device->host frame awaits a host read — the
 * model's data-ready / IRQ source. */
bool e80211_simdev_data_ready(struct e80211_simdev *d);

/* Test control (mirror the e80211_mock API). */
void e80211_simdev_set_response(struct e80211_simdev *d, const u8 *payload,
				size_t len);
void e80211_simdev_inject_out_of_buffers(struct e80211_simdev *d, int n);
void e80211_simdev_inject_incorrect_seq(struct e80211_simdev *d);

/* Deaf mode (M6 timeout scenarios): consume host frames but answer nothing
 * (the PROTOCOL_INFO handshake still answers, so open / resync proceed). */
void e80211_simdev_set_silent(struct e80211_simdev *d, bool silent);

/* Queue an unsolicited device->host frame (notification / data) with no
 * host frame required. This is how the "RX with no application TX pending"
 * tests feed a model: inject, then let the host read deliver it. */
int e80211_simdev_inject_unsolicited(struct e80211_simdev *d, int type,
				     int no_ack, const u8 *payload, size_t len);

size_t e80211_simdev_tx_count(struct e80211_simdev *d);
int e80211_simdev_tx_get(struct e80211_simdev *d, size_t i, u8 *out,
			 size_t cap);

#endif /* E80211_SIMDEV_H */
