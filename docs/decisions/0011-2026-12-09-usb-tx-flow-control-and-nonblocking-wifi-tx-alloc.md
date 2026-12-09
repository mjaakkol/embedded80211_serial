# ADR 0011: USB CDC-ACM TX flow control and non-blocking Wi-Fi TX allocation

- **Date**: 2026-12-09
- **Status**: accepted

## Context

The 2026-12-09 end-to-end session (board attached to a Raspberry Pi and
reached through a `socat` serial-over-TCP bridge) wedged the nRF7002 DK link
under zperf TCP upload load, and the wedge survived every recovery attempt
except a physical power cycle. Forensics (tunnel byte captures, frame-level
parsing of the bus stream) established the failure chain:

1. The device CDC-ACM backend (`usbd_cdc_acm.c`, `cdc_acm_poll_out`)
   **silently discards bytes when the TX ring (`tx-fifo-size = 4096`) is
   full**, unless the UART device has flow control enabled. The project's
   `serial_poll_write()` loops `uart_poll_out()` (void return) and always
   reports success, so `serial_data_tx()`'s timeout/backpressure logic never
   observes the loss.
2. Direct USB delivery (host polls the IN endpoint every microframe) drains
   the ring smoothly; a network serial bridge adds latency/jitter and batches
   arrivals, so the IN drain stalls intermittently. Under load the TX ring
   overflows and **bytes are dropped mid-frame**, corrupting the device→host
   stream.
3. The host-side parser desyncs on the corrupted stream (invalid frame types
   / lengths, sequence gaps). Neither the guest bus driver nor the device
   serial parser has a stream-resynchronization mechanism, so both ends stay
   desynchronized permanently: the guest went deaf (its TCP upload died with
   `-ENOBUFS` after the retransmit storm) and the device stopped answering
   commands.
4. Compounding factor: `wifi_data_message_complete()` allocated the TX
   net_pkt with `K_FOREVER`. When the Wi-Fi air TX backed up under load, the
   allocation blocked the device's serial RX thread permanently, freezing all
   host→device command processing.

The board's hardware watchdog does not recover this state: it is serviced by
an independent thread that keeps running while the link is wedged.

## Decision

- Enable `hw-flow-control` on the board's `cdc_serial_uart` node
  (`nrf7002dk/app.overlay`). The CDC-ACM driver then blocks the writer
  (`k_msleep` retry) when the TX ring is full instead of discarding bytes, so
  a slow host drain applies backpressure instead of corrupting the stream.
  Senders that block (Wi-Fi RX forwarding, command responses) degrade cleanly:
  air frames are dropped at the packet-socket layer, and the host's transport
  retransmits.
- Change the Wi-Fi TX allocation in
  `embedded80211/zephyr/device/wifi_data.c` from `K_FOREVER` to `K_NO_WAIT`.
  Under memory pressure the frame is dropped and logged instead of stalling
  the serial RX thread forever.

## Consequences

- Overload becomes slow-but-coherent instead of fast-but-corrupting; the link
  no longer wedges from TX-ring overflow or air-TX backpressure.
- The fixes only take effect after a reflash. Boards running firmware without
  them remain vulnerable: any bursty/jittery host drain (notably serial-over-
  TCP bridges) can still desync the link. Until reflashed, rate-limit
  throughput tests (`--rate-kbps`) and treat seq gaps / invalid-frame storms
  in the bus stream as an early wedge signature.
- Blocking writers mean a stalled host can now stall device threads (by
  design, bounded by host recovery). The device RX ring can still overflow if
  the host floods commands while the RX thread is blocked on a full TX ring;
  that loss is clean (whole frames) rather than corrupting.
- Host/guest-side stream resynchronization (frame hunting after repeated
  invalid frames) is not implemented; with flow control the corruption source
  is gone, so it is deferred as defense-in-depth.