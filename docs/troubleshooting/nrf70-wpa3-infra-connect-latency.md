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

> **Update (2026-12-14):** a project-code fix is now in place and verified —
> the host sends a channel+band scan *hint* (pre-existing proto fields 8/13)
> that restricts the firmware's connect-time scan to the selected BSS's
> channel (measured 0.109 s vs a full-band sweep). See
> [Resolution](#resolution-2026-12-14-channelband-scan-hint) and
> [ADR 0018](../decisions/0018-2026-12-14-wifi-connect-scan-hint.md). The
> residual variance is firmware-internal SAE/assoc/4-way timing; the 10 s
> straddle is reduced but not provably eliminated (worst observed margin
> 0.5 s).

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

## Resolution (2026-12-14): channel+band scan hint

**What was done.** The Linux host caches the firmware-reported
(BSSID → band, channel) of every completed scan and, on `.connect`, fills the
already-defined `WifiConnectRequest.channel` (field 8) and `.band` (field 13)
from the cache when the supplicant's selected BSS is known. The firmware's
supp_api turns these into a `scan_freq` network parameter, so the connect-time
scan is restricted to the selected BSS's channel instead of a full-band sweep.
The BSSID (field 9) remains deliberately omitted — the hint keeps
"any BSSID on this channel" semantics, which multi-BSS networks (the test
network has 3+ BSSes across ch 1/11) require. Cache miss or unknown BSSID → fields
omitted → byte-identical to pre-hint behavior. ADR 0018 records the decision;
implementation: `linux/e80211_cfg80211.c` (scan cache + `.connect` lookup),
`linux/e80211_proto.{h,c}` (field encoding), `linux/tests/test_proto.c`
(`test_req_connect_scan_hint`).

**Measured** (nRF54LM20 DK + a WPA3-SAE home network, 2026-12-14, firmware DBG logs via
RTT ring; firmware log clock verified 1:1 with kernel within a session):

| Quantity | Pre-hint | Post-hint |
|----------|----------|-----------|
| Firmware connect scan | full-band sweep (not directly measured) | **0.109 s**, single BSS (`last_scan_res_used=1/32`, BSSID unpinned) |
| Firmware `sme-connect` radio work | — | 4.8–5.8 s (SAE ≈ 1.3 s, assoc-response wait up to ≈ 1.6 s, 4-way ≈ 1.9 s incl. one M1 retransmit — RF/BSS-dependent) |
| Host ACK→result gap | 9.65 s, 10.70 s (one straddled 10 s) | **6.8 / 7.8 / 9.5 / 9.5 s** (all under 10 s) |
| End-to-end | flaky join | `COMPLETED` + DHCP lease + ping 0 % loss for minutes |

**Residual risk.** The gap still approaches the hardcoded 10 s `ap_scan=1`
auth timeout on RF-unlucky runs (worst observed margin 0.5 s). The remaining
variance is firmware-internal SAE/assoc/4-way timing — vendor territory. The
hint removes the scan component; it does not bound the total.

**New finding — post-disconnect degradation.** Any connect *after* a
disconnect cycle (roam, supplicant restart, auth-timeout retry) can stack:
the first post-boot connect is clean, later ones get ACKed without a result
or no ACK at all, and the firmware's connect work stalls after `scan_freq`.
Diagnosed with firmware RTT-ring evidence: host-side bus seq-rollback/resync
weaknesses (`linux/e80211_bus.c`), firmware-side serial/proxy buffer-state
leaks (`embedded80211/zephyr/device/serial/serial.c` reject paths never reset
the proxy's `message_length`), and an nrf_wifi stall (vendor). Tracked in
`.scratch/link-reliability/issues/01-postconnect-wire-degradation.md`.
Workaround: board reset — the first connect after boot is always clean.

## Implication for throughput A/B

Infrastructure WPA3-SAE was **not a viable medium for throughput A/B** on this
stack (as of 2026-12-13): the connect was firmware-latency-bound and unstable,
so a stable data path could not be guaranteed for a measurement run.
Throughput A/B of the device-side changes therefore used the **softAP /
open-AP rig** (see [`docs/wifi_performance_results.md`](../wifi_performance_results.md)),
where the association is local, instant, and repeatable.

> **Update (2026-12-14):** with the scan hint (ADR 0018), a WPA3-SAE join +
> DHCP + data path was verified end-to-end (ping 0 % loss over minutes).
> WPA3-SAE is viable again for *short* A/B runs, with two caveats: the join
> margin against the 10 s auth timeout is thin on RF-unlucky runs, and any
> mid-run disconnect/roam can trigger the post-disconnect degradation (see
> Resolution above) — prefer fresh-boot joins for measurement runs.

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
- ~~**Reduce firmware scan latency:**~~ vendor-internal scan mechanics remain
  out of reach, but the connect scan's *scope* is now host-controlled via the
  pre-existing `WifiConnectRequest.channel`/`.band` fields (ADR 0018,
  Resolution above): verified 0.109 s on-device. No vendor patch needed.

The board reboot seen after a successful connect (trial 1) is a separate,
non-deterministic firmware event (trial 2 did not reboot) and is likewise
vendor territory.