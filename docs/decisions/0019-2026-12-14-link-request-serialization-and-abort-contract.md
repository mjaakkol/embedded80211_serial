# ADR 0019: Single-flight link requests and abandoned-frame abort contract

- **Date**: 2026-12-14
- **Status**: accepted

## Context

The common link-protocol frames carry no request-correlation identifier: a
response is matched to its request by traffic type and sequence number only,
and the host link engine (`linux/e80211_bus.c`) keeps exactly one outstanding
request slot. Several kernel callers issue `e80211_bus_request`
concurrently (connect worker BSS readback, `.scan`, `set_power_mgmt`,
regulatory readback). Concurrent requests clobber the shared slot and
misroute responses. On OUT_OF_BUFFERS busy-rejects the host must resend the
same sequence number; the previous rollback-and-reallocate of the shared
`tx_seq` could clobber a concurrent sender's allocation, producing two
in-flight frames on one sequence and firmware-side sequence divergence
(`Incorrect sequence number` ACKs, expected-state resets).

On the firmware side, the serial RX loop commits payload bytes into client
buffers before dispatch, but every abandon path (mid-frame buffer-acquire
failure, CRC32C mismatch, sequence mismatch, rx-thread read error) dropped
the frame without telling the client. Clients with cumulative RX state
(wifi-mgmt `message_length`, bt-proxy `hci_rx_buffer_len`, vserial
`tx_offset`) leaked the rejected frame's bytes; a later acquire failing at
the stale offset can wedge the wire-RX path permanently. Abandoned frames
were also dispatched anyway (double dispatch): either a truncated request
was processed or a second error ACK was emitted, resetting the firmware's
RX sequence state — a second divergence source.

Constraints: the wire protocol is invariant (no framing, sequence, or ACK
semantics changes); vendor code (nrf_wifi/NCS) is document-only.

## Decision

1. **Host — `bus_request` is single-flight.** A new `req_lock`
   (interruptible mutex) serializes requesters; every exit path clears
   `request_pending` and unlocks. Callers must not assume concurrent
   requests. Port callbacks (mgmt events, wifi data RX, H4 RX) must not
   re-enter `bus_request`; they do not — events and data ride dedicated
   paths that never take the lock.
2. **Host — scoped OUT_OF_BUFFERS recovery.** Each request remembers its own
   sequence (`my_seq`). On a busy-reject the bus backs off, then under a
   single `tx_lock` hold resends the *same* sequence inline. If a concurrent
   sender advanced `tx_seq` (the request's slot was clobbered), the request
   fails with `-EBUSY` after a best-effort resync instead of corrupting the
   shared counter. A sequence/length error that persists after one resync
   fails fast with `-EIO` (best-effort resync) instead of waiting out the
   full request timeout. New debugfs counters: `req_clobber`, `req_seq_err`.
3. **Firmware — `message_abort` callback.** `struct client_callbacks` gains
   an optional `message_abort` hook
   (`embedded80211/zephyr/include/embedded80211/serial.h`). The serial layer
   (`device/serial/serial.c`) calls it on every path that abandons a frame
   after bytes were committed, and never dispatches an abandoned frame
   (internal `SERIAL_FRAME_ABANDONED` sentinel). Clients with cumulative RX
   state implement it (wifi-mgmt, net-if mgmt, wifi data, bt proxy,
   vserial); the OpenThread proxy does not (no cumulative state). The
   multiplexer table wires all five.
4. **Wire protocol unchanged.** All fixes are internal behavior; on-wire
   framing, sequence, and ACK semantics are untouched.

## Consequences

- Connect-path bursts (readback + scan + power management) queue behind the
  single request slot instead of racing; added latency is negligible
  (requests complete in milliseconds; firmware processing dominates).
- Failure modes become explicit and bounded: `-EINTR` (signal while
  waiting), `-EBUSY` (slot clobbered — caller may retry), `-EIO`
  (sequence divergence — link resynced, caller may retry). Operators can
  watch `req_clobber`/`req_seq_err` in `/sys/kernel/debug/e80211_stats`.
- Firmware clients added later that accumulate RX state must wire
  `message_abort`; the multiplexer table makes the requirement visible and
  the compile gate enforces wired entries.
- The single-static-buffer busy-reject window per client remains by design.
  A copy-out queue / N-buffer scheme (fix direction "H4") is deferred until
  field evidence shows busy-rejects biting; hardware verification on
  2026-12-14 recorded zero new `tx_retries`/`req_ebusy` across disconnect
  cycles, confirming the deferral.
- Risk: serialization means one slow firmware request blocks other
  callers; the request timeout plus fail-fast paths bound the wait.