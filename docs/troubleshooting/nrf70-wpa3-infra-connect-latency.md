# nRF70 WPA3-SAE Infrastructure Connect Latency — Firmware Re-scan vs. the 10 s wpa_supplicant Auth Timeout

**Applies to:** `embedded80211` device firmware (nRF70 Wi-Fi, `CONFIG_WIFI_NRF70`)
joining a **WPA3-SAE (SAE) infrastructure** network through the Linux `e80211`
cfg80211 driver + `wpa_supplicant` (nl80211, `ap_scan=1`). Observed on the
nRF54LM20 DK target during WPA3 bring-up; the latency lives in the nRF70
firmware (NCS / nrf_wifi).
**First recorded:** 2026-12-13 — WPA3-SAE connect bring-up against a home
WPA3 network, for a throughput A/B that could not be completed.

> Related: [ADR 0017](../decisions/0017-2026-12-13-wpa3-sae-credential-path.md)
> covers the WPA3-SAE *credential / crypto* path. This document covers connect
> *timing*: the association does complete in firmware, but too slowly for the
> supplicant's fixed authentication timeout.

## TL;DR — symptom → cause

WPA3-SAE infrastructure connects are **flaky**: sometimes the link completes,
sometimes `wpa_supplicant` tears it down before the firmware finishes. The
nRF70 firmware takes **~9.6–10.7 s** from acknowledging the connect request to
reporting the result — it is not handed a target BSSID, so it must scan to
locate one before it can associate. `wpa_supplicant`'s authentication timeout
for `ap_scan=1` is a **hardcoded 10 s** with no configuration knob, so the
firmware's latency *straddles* the timeout: a connect that lands under 10 s
succeeds, one that lands over it is deauthenticated mid-flight. This is
firmware/vendor behaviour; it cannot be fixed in project code without patching
the firmware, the kernel, or `wpa_supplicant` (all out of scope).

## Symptoms

| Symptom | Observation |
|---------|-------------|
| Connect sometimes completes, sometimes not | Two clean trials: one reached `COMPLETED` + EAPOL success, one hit the auth timeout |
| Daemon gives up mid-connect | `Setting authentication timeout: 10 sec`, then `Request to deauthenticate … reason=3 (DEAUTH_LEAVING)` before any connect result |
| Kernel WARN cascade after a timeout | `WARNING … sme.c:845` / `sme.c:1301`, `MLME command failed … ret=-110`, then retries fail `-16 (EBUSY)` |
| Board reboots after a *successful* connect (non-deterministic) | ~21 s after `COMPLETED`: `usb …: USB disconnect` → re-enumerate → udev `probe failed -110` |

## Root cause

1. **The driver deliberately does not forward the requested BSSID** (the
   BSSID-pin fix in `linux/e80211_cfg80211.c`): `WifiConnectRequest.bssid` is
   omitted so the firmware joins "any BSSID." That made connects reliable
   against multi-BSS networks, but it means the firmware must **scan** to find
   a BSS before it can associate.
2. **The firmware's connect latency is ~10 s.** Measured ACK →
   `ConnectResultEvent` (kernel timestamps): **9.65 s** and **10.70 s** across
   two clean trials. The latency is dominated by the firmware's scan (internal
   to nrf_wifi; not directly observable without vendor logs).
3. **`wpa_supplicant`'s auth timeout is a fixed 10 s** for `ap_scan=1`
   (`wpa_supplicant.c`, auth-timeout setup: `ap_scan == 1` →
   `timeout = ssid->mode == WPAS_MODE_IBSS ? 20 : 10`; also re-armed from
   `events.c`). There is **no config knob**. When the firmware lands over 10 s
   the daemon deauthenticates and the connect is torn down.

The ~1 s of spread across trials is what makes this *flaky* rather than
consistently broken: the outcome depends on whether that trial's firmware scan
+ SAE + 4-way happens to fit inside the 10 s window.

## Timing evidence

Clock-aligned from kernel `dmesg` (`.connect` → `connect response` →
`ConnectResultEvent`) and `wpa_supplicant -dd -t` logs:

| Trial | Firmware ACK→result | Daemon 10 s timeout | Outcome |
|-------|--------------------|--------------------|---------|
| 1 | ~9.6 s | inside | `COMPLETED` + EAPOL SUCCESS — then the board rebooted ~21 s later |
| 2 | ~10.7 s | exceeded | daemon deauth (`reason=3`) → `ret=-110` → `sme.c` WARNs → `-16 EBUSY` retries |

## What is NOT the cause (ruled out)

- **Host-side driver delay.** An earlier `e80211_connect_worker` spent ~1.1 s
  in a blocking `GET_IFACE_STATUS` readback *before* reporting the connect
  result, pushing otherwise-in-time connects over the limit. The worker was
  restructured to report `connect_result` immediately and defer the readback +
  BSS re-inform until after `port_authorized`; it now reports ~18 ms after the
  firmware event. That removed the host-side delay but **cannot** recover
  firmware time.
- **The `sme.c:845` / `sme.c:1301` WARNs.** A *cascade* of the daemon's timeout
  teardown: the deferred `__cfg80211_connect_result` runs late on
  `cfg80211_event_work` after `wdev->u.client` was cleared. Not an independent
  driver defect — do not chase them separately.
- **The `-16 EBUSY` retries.** The firmware is still tearing down the previous
  attempt. A board reset plus `rmmod`/rebind clears it (rebinding *without*
  `rmmod` after a crashed connect leaves stale cfg80211 scan state that fails
  every scan `-16 EBUSY`).

## Implication for throughput A/B

Infrastructure WPA3-SAE is **not a viable medium for throughput A/B** on this
stack: the connect is firmware-latency-bound and unstable, so a stable data
path cannot be guaranteed for a measurement run. Throughput A/B of the
device-side changes uses the **softAP / open-AP rig** instead (see
[`docs/wifi_performance_results.md`](../wifi_performance_results.md)), where
the association is local, instant, and repeatable.

A secondary reason the WPA3 A/B was abandoned: the device-side thread-priority
change under test predates the WPA3-SAE credential work, so no image exists
that has WPA3 but lacks the priority change — a clean A/B pair was never
available, and the softAP rig had already shown the change to be within noise.

## Why there is no clean fix in scope

- **Raise the daemon timeout:** `ap_scan=1`'s 10 s is hardcoded in
  `wpa_supplicant`; changing it means patching/rebuilding `wpa_supplicant`
  (upstream — out of scope).
- **`ap_scan=0` (60 s timeout):** would give headroom, but `e80211` is a
  cfg80211 driver with no autonomous driver-side scanning, so the daemon-side
  BSS selection that `ap_scan=0` relies on is unavailable. Dead end.
- **Forward the BSSID again (skip the firmware scan):** removed deliberately by
  the BSSID-pin fix; re-adding it reintroduces the connect failures that fix
  addressed.
- **Reduce firmware scan latency:** vendor-internal (NCS / nrf_wifi); not
  project code.

The board reboot seen after a successful connect (trial 1) is a separate,
non-deterministic firmware event (trial 2 did not reboot) and is likewise
vendor territory.