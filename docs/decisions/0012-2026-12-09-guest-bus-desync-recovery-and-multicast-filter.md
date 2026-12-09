# ADR 0012: Guest bus desync recovery and device multicast-forward filter

- **Date**: 2026-12-09
- **Status**: accepted

## Context

The 2026-12-09 bridge-topology perf runs (board on a Raspberry Pi, reached
through `socat` serial-over-TCP) showed the device→host bus stream losing
bytes under load: the device CDC-ACM TX ring (4 KiB) overflows when the host
IN drain stalls, and `cdc_acm_poll_out` silently discards the overflow
(ADR 0011). Tunnelling captures showed a near-clean stream at the bridge
with small periodic anomalies, while the guest's frame parser produced
sustained invalid-frame storms ("type 10/15 len 0") and went permanently
deaf — the TCP upload then died with `-ENOBUFS` once retransmits exhausted
the buffers.

Two gaps made a transient corruption fatal:

1. **The guest bus had no desync recovery.** `bus_rx_work` drops invalid
   frames but the ISR parser keeps consuming payload bytes as headers; with
   no resynchronization mechanism, one corrupted region desynchronizes the
   parser for the rest of the session.
2. **The device forwarded LAN multicast to the host.** The forwarding
   filter in `wifi_data.c` excluded EAPOL and broadcast-non-ARP/IP, but
   multicast frames (SSDP/mDNS/IGMP — e.g. periodic ~1.5 KiB Sonos UpNP
   notifications on the test LAN) fell through: they are neither broadcast
   nor unicast. This chatty noise is the dominant device→host load and the
   main overflow trigger through the bursty bridge path.

The host→device sequence state is unaffected by device→host stream
corruption (the guest's TX path is clean), so a receive-side resynchronization
does not need a sequence re-handshake.

## Decision

- **Guest bus PI-hunt recovery** (`embedded80211/zephyr/host/bus.c`): after
  `BUS_HUNT_STREAK` (4) consecutive invalid frames, `bus_rx_work` arms a
  hunt and sends a sequence-exempt PROTOCOL_INFO query. While armed, the ISR
  scans raw bytes for the PI response signature (`27 ?? 00 04 01`), skips
  the remainder of that frame (3 payload bytes + CRC trailer when flagged),
  and resumes normal parsing at the known frame boundary. A delayable work
  item re-queries every 300 ms and aborts after 5 s; a still-desynced stream
  re-arms on the next invalid-frame streak. The PI response is consumed by
  the hunt, not dispatched; no sequence resynchronization is performed
  (host→device sequencing is untouched by device→host corruption).
- **Device multicast-forward filter** (`embedded80211/zephyr/device/wifi_data.c`):
  drop multicast (dst MAC LSB set, excluding broadcast) from RX forwarding.
  Unicast and broadcast ARP/IP (DHCP) forwarding is unchanged.

## Consequences

- The guest survives transient device→host stream corruption instead of
  going permanently deaf; TCP retransmits across hunt windows and the
  session can complete with degraded throughput.
- Device→host forwarding load drops dramatically on noisy LANs (the multicast
  noise source is removed), reducing TX-ring overflow pressure.
- The device-side fix requires a reflash; firmware without it keeps the
  overflow trigger active (guest recovery mitigates but cannot eliminate the
  device-side wedge, see ADR 0011).
- The hunt consumes frames while armed (a short deaf window per desync);
  false-positive resyncs are bounded by the 5-byte signature check.
- `--rate-kbps` in `run_e2e_wifi_perf.sh` remains a no-op (NCS zperf's
  TCP/UDP uploaders ignore `rate_kbps`); it is not a load-limiting tool.