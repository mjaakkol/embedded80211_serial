# 01 — Present non-PSK secured BSS in scan results (beacon/security IE passthrough)

Status: ready-for-human
Type: task
Severity: Medium

Tracks the scan-security limitation documented in ADR 0014
(`docs/decisions/0014-2026-12-09-wpa2-psk-credential-path.md`).
Related: ADR 0006 (crypto in firmware), ADR 0005 (Linux full-MAC cfg80211 driver).

## Problem

The Linux host cannot match or join **non-PSK** secured Wi-Fi networks —
WPA3-SAE, PSK-SHA256, and WPA2/WPA3-mixed (the common "personal" AP mode).
Only WPA2-PSK (AES/CCMP) joins today (ADR 0014 option A, hardware-verified).

The root cause is at the scan→BSS boundary:

- The firmware scan result reduces security to a **single** `WifiSecurityType`
  enum and carries no beacon/probe-response security IEs
  (`protos/wifi.proto` `WifiScanResult`). The driver header says so outright:
  "cfg80211 BSS entries (minimal — no beacon/RSN IEs exist in the schema)"
  (`linux/e80211_cfg80211.c:6`).
- The cfg80211 driver fabricates a minimal RSN element **only** when
  `r->security == E80211_SEC_PSK` (`linux/e80211_cfg80211.c:222`, fabrication
  comment at `:214`). Every other secured type — including `PSK_SHA256`
  (field 6) and `SAE` (field 7) — gets **no RSN**, so the BSS is presented as
  **open** (privacy bit clear). Host wpa_supplicant then sees an open BSS, never
  matches a WPA2/WPA3/SAE network, and the join stalls in SCANNING. A code
  comment already ties this to the ADR: "only AKM the scan-summary fabrication
  can express (ADR 0014)" (`linux/e80211_cfg80211.c:1023`).

ADR 0014 states the limitation verbatim: *"Cipher detail is fabricated: scan
results carry no beacon IEs, so a secured BSS is presented as CCMP/PSK only.
PSK-SHA256 (field 6) and SAE (field 7) stay unmatched (no PMK path) until
beacon-IE support exists."*

Note that `WifiScanResult` already carries some WPA3-era fields —
`wpa3_enterprise_type` (6), `mfp` (7), `band` (8) — and the `WifiSecurityType`
enum already defines SAE variants (7, 9, 12, 13, 14) and OWE (8). What is
missing is the ability to express a BSS's **full** security set: a single
`security` enum cannot represent WPA2/WPA3-mixed (PSK **and** SAE at once), and
there is no field for the raw RSN IE / AKM list / cipher-suite list.

## Evidence

- **WPA2/WPA3-mixed AP join failure (2026-12-11 session)**: firmware reports the
  BSS as SAE (field 7) → driver fabricates no RSN (PSK-only gate at
  `e80211_cfg80211.c:222`) → BSS presented as open (`[ESS]`, no privacy) → host
  wpa logs `skip - no WPA/RSN proto match` and loops in SCANNING indefinitely.
  Pure WPA2-PSK APs **do** get fabrication (20-byte RSN IE, `:224`) and join.
- **Schema** (`protos/wifi.proto`): `WifiScanResult` = ssid(1), bssid(2),
  channel(3), rssi(4), `security`(5, single enum), wpa3_enterprise_type(6),
  mfp(7), band(8). No RSN/WPA IE bytes, no AKM or cipher-suite list.
  `WifiSecurityType`: UNKNOWN=0, NONE=1, WEP=2, PSK=3, EAP=4, WAPI=5,
  PSK_SHA256=6, SAE=7, OWE=8, SAE_EXT_KEY=9, WPA3_EAP_SUITE_B=10, OSEN=11,
  SAE_HNP=12, SAE_H2E=13, SAE_AUTO=14, EAP_TLS=15.
- **Driver** (`linux/e80211_cfg80211.c`): scan→BSS conversion at `:194-249`
  gates RSN fabrication on `E80211_SEC_PSK` (`:222`); the connect path sets
  `p.security_type = E80211_SEC_PSK` for the privacy credential path
  (`:520-528`) — PSK/PMK only, no SAE.
- ADR 0014, "Documented limitations".

## Desired change

Carry the BSS's real security through the scan path so the host can present it
to cfg80211/wpa_supplicant:

- **Schema**: extend `WifiScanResult` with the full security set using **new
  field numbers** (never renumber; wire-compatible per AGENTS.md). Candidates:
  a repeated AKM-suite list, a cipher-suite list, and/or the raw RSN (and WPA)
  IE bytes. Reuse the existing `mfp` (7) field rather than hardcoding MFP.
- **Firmware**: populate the new field(s) from the scan's beacon/probe-response
  security IEs (the nRF7002 scan carries them).
- **Driver** (`e80211_cfg80211.c`): build the BSS RSN/privacy from the reported
  security info (AKM list + ciphers + MFP) instead of the PSK-only fabricated
  element, and advertise the correct cipher/AKM/MFP capabilities so nl80211 and
  wpa_supplicant can match.

WPA2/WPA3-**mixed** becomes joinable via its PSK side once the BSS presents both
AKMs. WPA3-**SAE**-only additionally needs an SAE credential path (the firmware
supplicant runs SAE; the host supplies the password) — the current connect path
is PSK/PMK-only (`:520-528`). That is a related follow-on, not a prerequisite
for mixed-mode matching.

## Acceptance

- A WPA2/WPA3-mixed or WPA3-SAE AP is presented with its real RSN IE (correct
  AKMs, ciphers, MFP) in `iw` / wpa scan output — not as open.
- Host wpa_supplicant matches a configured network against it (no
  `skip - no WPA/RSN proto match` loop).
- WPA2/WPA3-mixed join completes (via PSK) and carries data; a WPA3-SAE-only AP
  is either supported or fails cleanly with `-EOPNOTSUPP` and a documented
  reason — never a silent SCANNING loop.
- No regression: open and WPA2-PSK joins still work; the wire protocol stays
  version-compatible (additive schema fields only, no renumbering).
- A focused test for the scan→BSS security conversion (AGENTS.md requires tests
  for schema/transport behavior changes).

## Notes

- A design decision is required before implementation (how much of the IE to
  carry; schema shape) — hence `needs-triage`. Settle the schema/firmware
  contract first, then the driver mapping; do not guess field mappings (ADR 0014
  precedent).
- ADR 0006 holds: no long-term key on the host; any SAE password handling must
  respect the crypto-in-firmware boundary.
- Verification APs/credentials must be transient and never committed (repo
  PII/secrets policy).

## Comments

- 2026-12-11: filed from the nRF54LM20 DK throughput session. That session had
  to use a remote **open** AP precisely because secured (WPA2/WPA3-mixed) APs
  cannot be joined under this limitation. See
  `docs/wifi_performance_results.md`.
- 2026-12-13: **design decided + implemented; end-to-end verification pending.**
  ADR 0017 (`docs/decisions/0017-2026-12-13-wpa3-sae-credential-path.md`)
  supersedes this issue's "SAE unmatched" limitation via a pragmatic path
  rather than the full beacon-IE passthrough proposed above:
  - Scan: the driver fabricates an RSN element for SAE-class BSSes from the
    firmware's single security enum (SAE AKM `00-0f-ac:8`, CCMP, MFPC — not
    MFPR, which would trip `wpas_is_sae_avoided()`); `.connect` gains a
    WPA3-SAE branch offloading `crypto.sae_pwd` as
    `WifiConnectRequest.sae_password` (field 6) + `mfp` (field 12), forcing
    `mfp=REQUIRED` on the wire.
  - Device: `wifi_mgmt_proxy.c` maps SAE/SAE_H2E/SAE_AUTO + MFP; board
    `prj.conf` enables `CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_IMPLEMENTATION_EXT`
    (PSA; INT collides with NCS `wpa3_psa.c`).
  - Host wpa_supplicant must be **≥ 2.11** (only 2.11 parses
    `NL80211_EXT_FEATURE_SAE_OFFLOAD` and sends `crypto.sae_pwd`).
  - Unit tests pass (`test_req_connect_sae` asserts the exact SAE request
    bytes); the SAE path reached firmware association
    (`ConnectResultEvent status=0`).

  **Remaining:** end-to-end join (DHCP + data) is blocked — the board firmware
  wedged (USB handshake `-110`) after the first successful association and a
  J-Link SYSRESETREQ did not recover it; a physical power-cycle is needed.
  Full beacon-IE passthrough (per-AKM fidelity for WPA2/WPA3-mixed) remains
  the long-term follow-up if single-enum fabrication proves insufficient.