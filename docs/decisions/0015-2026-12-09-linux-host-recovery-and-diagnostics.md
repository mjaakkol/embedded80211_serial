# ADR 0015: Linux host recovery and diagnostics (M6)

- **Date**: 2026-12-09
- **Status**: accepted

## Context

M0–M5 delivered the hardware-verified cfg80211 full-MAC station driver
(join, data path, regulatory readback/SET, power save, transport
portability over the USB/SDIO/SPI models). M6's acceptance criteria are
recovery behavior under fault conditions, sanitized diagnostics, and a
reproducible clean-checkout build.

The link engine already carried bounded recovery: `bus_request` resyncs once
(PROTOCOL_INFO re-handshake) on INCORRECT_SEQUENCE / LENGTH_TOO_LONG and
retries the same seq up to 5× @20 ms on OUT_OF_BUFFERS before returning
`-EBUSY`; per-request timeouts and link-down wakeups existed. Missing were
observability (no counters anywhere), scenario coverage of the recovery paths
on the transport models, and — as it turned out — three latent defects that
only surface under fault injection or abnormal teardown.

## Decision

1. **Diagnostics: module-wide link-engine counters, exposed read-only via
   debugfs at `/sys/kernel/debug/e80211_stats`.** Counters: rx frames/acks/
   drops, tx frames, OUT_OF_BUFFERS retries, resyncs, request outcomes
   (ok/timeout/ebusy), link events, plus a latest-link-state snapshot.
   Storage is module-static and the node is removed at module exit, so a
   reader never outlives the data. Sanitized by design: wire-protocol
   statistics only — never SSIDs, BSSIDs, addresses, or payload content.
   Several buses would aggregate; one device per host is the product case.

2. **Recovery scenarios are verified on the M5 model backends** — one
   identical suite over SDIO + SPI (simdev injection): stale frame queued
   ahead of a request, late/duplicate frame with nothing pending,
   deaf-device timeout + recovery (new `set_silent`), peer-reboot seq desync
   → resync + retry, OUT_OF_BUFFERS saturation (within budget recovers,
   beyond → `-EBUSY`, link healthy after), teardown with frames queued.

3. **RX prefilter (bug fix).** `bus_rx_frame` parked a frame in the single
   rx slot while a request was pending; a back-to-back frame overwrote and
   lost the first (deterministic under SDIO block-window delivery). Frames
   that are not the pending response (different type, or rejected by the
   requester's filter) now dispatch to their port directly from the RX
   path. `bus_sync` clears any stale request filter so the PROTOCOL_INFO
   answer is never misclassified.

4. **Module-init contract (bug fix).** Self-tests run before transport
   registration, and init returns 0 or a negative errno. A positive selftest
   failure count was read as success by the loader, leaving a half-torn-down
   module loaded (driver already deregistered, stats node removed); the
   later unload double-deregistered the USB driver → klist NULL oops +
   stuck `EBUSY` on every subsequent load (required a reboot to clear).

5. **Synthesized disconnect on transport teardown.** When the transport goes
   away (USB detach / rmmod) the firmware can no longer deliver a disconnect
   event; the driver synthesizes `cfg80211_disconnected` (reason 3, local)
   under the `link_connected` gate while the netdev is still registered.
   Otherwise the station wdev holds `current_bss` through unregister →
   `WARN_ON` in `_cfg80211_unregister_wdev` (net/wireless/core.c:1426), and
   supplicants never learn the link died.

6. **Re-claim after re-enumeration is a host-side concern (lab).** The
   device presents as CDC-ACM, so on cold boot and on any re-enumeration
   (including a sysfs `authorized` toggle) stock `cdc_acm` wins the driver
   match and `e80211_usb` only probes freed interfaces. The lab recovery
   scripts unbind the interfaces and hand the control interface back to
   `e80211_usb` (it claims the data sibling as a unit). Production should
   pair with a udev rule (bind by VID/PID or `driver_override`) or a
   non-CDC descriptor; the driver does not fight for the match itself.

## Consequences

- Verified on the Pi (RPi4 8 GB, `6.18.65+rpt-rpi-v8`): model selftest all
  PASS (11 scenarios × 2 backends); the stats node is live and its counters
  track real join/scan traffic; unplug during TX and during an active scan →
  clean detach, reclaim, rejoin (COMPLETED), fresh scan (35 BSS), **zero new
  kernel WARNs**; four clean unload/reload cycles with no oopses.
- Bus-level recovery becomes observable (retry/resync/timeout counts)
  without touching the wire protocol.
- Lab operations depend on persistent copies of the lab configs: the Pi's
  `/tmp` is tmpfs, so the AP configs and `lab-up.sh`/`lab-down.sh` live in
  `~/lab-backup/` — deliberately not in the repo (the configs carry the lab
  SSID). Cold boot also soft-blocks WLAN (`rfkill unblock all` first).
- Deferred, flagged not blocked: system suspend/resume on the live Pi
  (remote-access risk — needs user go-ahead) and physical J-Link UART
  parity (board at the Pi, J-Link on the dev machine).