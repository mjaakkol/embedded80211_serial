/* SPDX-License-Identifier: GPL-2.0 */
/*
 * In-memory mock transport + link-engine self-tests (M1).
 *
 * The mock emulates a device peer over the transport abstraction so the link
 * engine (e80211_bus.c) is exercised without hardware or a second board:
 *   - PROTOCOL_INFO handshakes are answered automatically.
 *   - Other requests get a canned response, or an injected error ACK
 *     (OUT_OF_BUFFERS / INCORRECT_SEQUENCE) to drive the retry/resync paths.
 *   - Host TX frames are captured for assertions.
 *   - Unsolicited device->host frames can be delivered to test notification
 *     dispatch and the host-ACK path.
 *
 * Responses are delivered synchronously from send_frame with no_ack=1, so the
 * engine never re-enters tx_lock (via bus_send_ack) while a requester holds
 * it. The host-ACK path is exercised separately via e80211_mock_deliver()
 * with no_ack=0 from a context that holds no engine locks.
 */
#ifndef E80211_MOCK_H
#define E80211_MOCK_H

#include "e80211_types.h"
#include "e80211_transport.h"

struct e80211_mock;

struct e80211_mock *e80211_mock_create(void);
void e80211_mock_destroy(struct e80211_mock *m);
struct e80211_transport *e80211_mock_transport(struct e80211_mock *m);

/* Payload returned for the next non-PI request (the success response). */
void e80211_mock_set_response(struct e80211_mock *m, const u8 *payload,
			      size_t len);
/* Inject `n` OUT_OF_BUFFERS error ACKs before the next success response. */
void e80211_mock_inject_out_of_buffers(struct e80211_mock *m, int n);
/* Inject one INCORRECT_SEQUENCE error ACK on the next request. */
void e80211_mock_inject_incorrect_seq(struct e80211_mock *m);
/* Inject `n` INCORRECT_SEQUENCE error ACKs before the next success response. */
void e80211_mock_inject_incorrect_seq_n(struct e80211_mock *m, int n);
/* Defer mode: hold canned responses so a test can deliver them on demand
 * (PI queries are still answered inline — the engine re-syncs through
 * them). */
void e80211_mock_set_defer(struct e80211_mock *m, bool defer);
/* Deliver the canned response for the most recent captured data request
 * (defer mode). */
void e80211_mock_deliver_response(struct e80211_mock *m);
/* Deliver an unsolicited device->host frame (notification / ACK-path test).
 * Returns the sink->rx_frame result. */
int e80211_mock_deliver(struct e80211_mock *m, int type, int no_ack,
			const u8 *payload, size_t len);

/* Captured host TX frames (complete serialized frames), for assertions. */
size_t e80211_mock_tx_count(struct e80211_mock *m);
int e80211_mock_tx_get(struct e80211_mock *m, size_t i, u8 *out, size_t cap);

/* Run the link-engine self-test suite over fresh mocks. Returns 0 when every
 * check passed, negative otherwise. Invoked at module load with `selftest=1`. */
int e80211_mock_selftest(void);

#endif /* E80211_MOCK_H */