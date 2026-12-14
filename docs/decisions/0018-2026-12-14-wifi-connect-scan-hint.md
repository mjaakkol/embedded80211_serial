# ADR 0018: Host-sent channel+band scan hint for Wi-Fi connects

- **Date**: 2026-12-14
- **Status**: accepted

## Context

WPA3-SAE (and any infrastructure) connects on the Linux host were flaky
against the 10 s hardcoded `ap_scan=1` auth timeout in `wpa_supplicant`:
measured ACK→result gaps of 9.65 s and 10.70 s straddled the timeout
(`docs/troubleshooting/nrf70-wpa3-infra-connect-latency.md`, 2026-12-13).
The driver deliberately omits `WifiConnectRequest.bssid` (the BSSID-pin fix),
so the firmware must scan to locate a BSS before it can associate; the
connect-time scan was a full-band sweep.

The wire protocol already defined the needed fields: `WifiConnectRequest.channel`
(8) and `.band` (13) in `protos/wifi.proto`, mapped by the device proxy
(`embedded80211/zephyr/device/wifi_mgmt_proxy.c`) into the supplicant's
`scan_freq` network parameter, which NCS hostap merges into the connect scan
and nrf_wifi applies as `center_frequency[]`. The chain existed since the
initial baseline; no host ever populated the fields.

BSSID pinning (field 9) had been removed because it broke joins on multi-BSS
networks (firmware "BSSID mismatch" → `AP_NOT_FOUND`); the home test network
confirmed multi-BSS (3+ BSSes across ch 1 and ch 11).

## Decision

The Linux host now sends a **channel+band scan hint** on connect:

- `linux/e80211_cfg80211.c` caches the firmware-reported (BSSID → band,
  channel) of every completed scan (bounded by `E80211_SCAN_MAX`, swapped
  wholesale under `cfg->lock`, built from the same results that fill the BSS
  list).
- `.connect` looks up `sme->bssid` in the cache; on an exact match it fills
  `e80211_connect_params.channel`/`.band`, which `e80211_req_connect` encodes
  as fields 8 and 13. Band is sent together with channel because the
  firmware's supp_api resolves `wpa_supp_band_chan_compat(band, channel)` to
  an exact frequency via the driver-enumerated hardware modes; channel-only
  would hit a global-table ambiguity.
- The BSSID (field 9) stays omitted: the hint preserves "any BSSID on this
  channel" semantics, which multi-BSS networks require.
- Cache miss or NULL BSSID → fields omitted (channel 0 = ANY) → the request is
  byte-identical to pre-hint behavior. Host-initiated scans stay full-channel
  (they feed the cache and cfg80211's BSS list).

Wire compatibility: additive only — fields 8/13 were already defined and zero
values are omitted, so no protocol-version bump is required.

## Consequences

- **Verified on-device** (nRF54LM20 DK + a WPA3-SAE home network, 2026-12-14, firmware
  DBG logs via RTT ring): connect scan **9.5 s → 0.109 s** (single BSS result,
  `last_scan_res_used=1/32`, BSSID unpinned); firmware `sme-connect` radio
  work 4.8–5.8 s (SAE ≈ 1.3 s, association-response wait up to ≈ 1.6 s, 4-way
  ≈ 1.9 s including one M1 retransmit — RF/BSS-dependent). Host ACK→result
  gap across four connects: **6.8 / 7.8 / 9.5 / 9.5 s** (pre-hint: 9.65 /
  10.70 s, one straddled the timeout). Join reached `COMPLETED` + DHCP lease +
  ping 0 % loss for minutes (data plane verified).
- **Residual risk**: the gap still approaches the 10 s auth timeout on
  RF-unlucky runs (worst observed margin 0.5 s). The remaining variance is
  firmware-internal SAE/assoc/4-way timing (vendor). The hint removes the scan
  component; it does not bound the total.
- **Follow-up (separate issue)**: post-disconnect degradation — any connect
  after a disconnect cycle (roam, supplicant restart, timeout retry) can
  stack: firmware wire-layer buffer/sequence state diverges and nrf_wifi
  stalls. Diagnosed with firmware RTT-ring evidence; host-side contributors
  (`linux/e80211_bus.c` seq rollback/resync semantics) and firmware-side
  contributors (`embedded80211/zephyr/device/serial/serial.c` reject paths
  leak committed bytes into the proxy's `message_length`) are project code,
  the stall is vendor. Tracked in
  `.scratch/link-reliability/issues/01-postconnect-wire-degradation.md`.
- Alternatives rejected: BSSID pinning (breaks multi-BSS joins); `ap_scan=0`
  (no driver-side scanning support); patching the `wpa_supplicant` 10 s
  timeout (vendor, out of scope); full beacon-IE passthrough (issue 01
  long-term follow-up, not a latency fix).