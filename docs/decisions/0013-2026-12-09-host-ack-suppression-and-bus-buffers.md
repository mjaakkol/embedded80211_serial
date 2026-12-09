# ADR 0013: Host-frame ACK suppression and bus burst buffers

- **Date**: 2026-12-09
- **Status**: accepted

## Context

With ADR 0011 (CDC-ACM TX flow control + non-blocking Wi-Fi TX alloc) and
ADR 0012 (guest PI-hunt desync recovery + device multicast-forward filter)
in place, the bridge-topology perf runs still showed three problems:

1. **Host→device byte loss / device-parser desync.** The device serial RX
   thread acknowledged *every* host frame (`send_ack` after dispatch). When
   the host IN drain stalled (bridge jitter), the TX ring filled and flow
   control blocked that ACK write — blocking the RX thread. The device RX
   ring then overflowed and host→device bytes were lost, desyncing the
   device parser (the mirror image of the ADR 0012 guest-side problem).
2. **Device→host throughput throttled to the drain rate.** The 4 KiB
   CDC-ACM TX ring plus a small AF_PACKET socket buffer overflowed on
   bursts: the forwarding thread blocked on flow control, so device→host
   delivery was paced by the (bursty) bridge drain instead of the Wi-Fi
   rate, and bursts were dropped.
3. **RX sessions never completed.** zperf's TCP receiver completes a
   session only on a clean client EOF (`recv()==0`). Over the bridge the
   client's FIN can be lost (or dropped with the RX-terminating burst), so
   the guest RX server hung and never reported.

## Decision

- **Suppress ACKs for host frames** (`embedded80211/zephyr/host/bus.c`):
  `bus_send()` and `bus_request()` set `no_ack = true`. The host never
  waits for these ACKs — WIFI_DATA is fire-and-forget and request/response
  callers wait for the response frame — and device *error* ACKs
  (incorrect-sequence, length, out-of-buffers) are sent unconditionally, so
  failure signalling is unchanged. The device RX thread no longer blocks on
  an ACK write under backpressure.
- **Enlarge burst buffers**: CDC-ACM TX ring 4 KiB → 32 KiB
  (`nrf7002dk/app.overlay`, requires `CONFIG_RING_BUFFER_LARGE=y` in
  `nrf7002dk/prj.conf`) and the Wi-Fi RX forwarding AF_PACKET socket
  `SO_RCVBUF` → 32 KiB (`embedded80211/zephyr/device/wifi_data.c`). Bursts
  are absorbed instead of blocking the forwarding thread or dropping frames.
- **RX measurement from the iperf client** (`host/tests/run_e2e_wifi_perf.sh`):
  the RX rate is taken from the iperf client log (which always finishes),
  preferring the guest's own zperf report when it does arrive. The script no
  longer hard-requires the guest's final `PERF: OK` for the RX phase.

## Consequences

- The device RX thread keeps draining under TX backpressure; host→device
  loss and device-parser desync are eliminated.
- Device→host throughput improves and is no longer paced by bridge drain
  stalls; observed guest TX rose 93 → 118 kbps between the pre-buffer and
  post-buffer runs.
- ~64 KiB added device RAM (the no-TFM NS image RAM usage went 60.6% →
  66.9%; ample headroom on the 448 KiB region).
- RX session completion still depends on the client FIN reaching the guest;
  zperf remains EOF-only. The client-side measurement makes the perf harness
  robust to that, but the guest's own RX report is absent when the FIN is
  lost (documented in `docs/troubleshooting/nrf7002dk-link-wedge.md`).
- Device-side changes require a reflash (applied to the test board
  2026-12-09); guest/harness changes take effect on the next host-app build.