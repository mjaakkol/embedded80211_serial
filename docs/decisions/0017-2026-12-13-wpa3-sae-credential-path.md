# ADR 0017: WPA3-SAE credential path via SAE authentication offload

- **Date**: 2026-12-13
- **Status**: accepted
- **Supersedes**: the "SAE unmatched" documented limitation of ADR 0014
  (0014 itself — the WPA2-PSK credential path — is unchanged and still valid).

## Context

ADR 0014 implemented the WPA2-PSK credential path (option A): the host
wpa_supplicant derives the PMK, the driver hex-encodes it into
`WifiConnectRequest.psk`, and the firmware-side wpa_supplicant runs the 4-way.
Its documented limitations left SAE explicitly unmatched: *"PSK-SHA256 (field
6) and SAE (field 7) stay unmatched (no PMK path) until beacon-IE support
exists."*

Issue `.scratch/wifi-scan-security/issues/01-nonpsk-secure-bss-join.md` tracked
the gap: scan results carry no beacon security IEs, so a secured BSS cannot be
presented to host wpa_supplicant, and there is no SAE credential path. This
blocked joining WPA2/WPA3-mixed networks (e.g. "Koti") from the Linux host —
the nRF54LM20 DK throughput session had to fall back to a remote **open** AP.

WPA3-SAE cannot reuse the ADR 0014 PSK mechanism. PSK offload works because the
host can derive key material (the PMK) and hand that over; SAE has no
derivable key material — the passphrase *is* the credential, and SAE's
zero-knowledge proof must run against it. So SAE needs its own path: the host
forwards the passphrase and firmware runs SAE itself.

## Decision

**Implement WPA3-SAE via SAE authentication offload, and present SAE-class
BSSes in scan results by fabricating an RSN element from the firmware's single
per-BSS security enum** (rather than waiting on full beacon-IE passthrough).

### Wire schema (wire-compatible; existing field numbers untouched)

`WifiConnectRequest` gains two fields (proto3; per AGENTS.md, removed/renumbered
fields are never reused):

- **field 6 `sae_password`** (bytes) — the SAE passphrase.
- **field 12 `mfp`** (enum `WifiMfpOptions`) — PMF requirement.

`linux/e80211_proto.c` writes field 6 only when `sae_password_len` is non-zero
and field 12 only when non-zero, so open/PSK requests are byte-identical to
before. `E80211_SAE_PWD_MAX` is 128.

### Host side (`linux/`)

- `e80211_proto.h`: `E80211_SEC_SAE 7`, `E80211_SEC_SAE_AUTO 14`,
  `E80211_MFP_REQUIRED 1`, `E80211_SAE_PWD_MAX 128`; `connect_params` gains
  `sae_password`/`sae_password_len`/`mfp`.
- `e80211_cfg80211.c`:
  - `.connect` SAE branch: when `sme->crypto.sae_pwd` is present, send
    `security_type = E80211_SEC_SAE_AUTO`, carry `sae_password`, and **force
    `mfp = E80211_MFP_REQUIRED`**. WPA3 mandates PMF; the host supplicant
    delegates MFP to firmware under SAE offload (its `sme->mfp` is not the
    authority here), so the driver sets the wire value itself. The passphrase
    is validated `<= E80211_SAE_PWD_MAX` and never logged (metadata only).
  - Scan results: fabricate a minimal RSN element for an SAE-class BSS —
    version 1, group CCMP, pairwise CCMP, one AKM `00-0f-ac:8` (SAE), and
    **MFPC (0x0080), not MFPR**. Koti is MFP-capable-only; advertising MFPR
    trips `wpas_is_sae_avoided()` in wpa_supplicant and strips SAE from the
    BSS, so MFPC is the correct, joinable advertisement.
  - wiphy advertises `NL80211_EXT_FEATURE_SAE_OFFLOAD` and
    `akm_suites = {PSK, SAE}`; `max_scan_ie_len = 256`.
  - The **legacy `NL80211_FEATURE_SAE` wiphy bit is deliberately NOT set**: it
    implies SAE via a user-space SME/MLME, but this ops table has no
    `.authenticate` and the link protocol carries no auth-frame channel. Only
    the ext feature is advertised.

### Device side (`embedded80211/zephyr/device/wifi_mgmt_proxy.c`)

- Map proto security `SAE`→`WIFI_SECURITY_TYPE_SAE`, `SAE_H2E`→`SAE_H2E`,
  `SAE_AUTO`→`SAE_AUTO`; frequency band ANY→`WIFI_FREQ_BAND_UNKNOWN`.
- `proto_to_zephyr_mfp`: REQUIRED→REQUIRED, DISABLE→DISABLE, default→OPTIONAL.
- The SAE branch validates `sae_password.size` in `(0, 128]`. AP-mode
  validation is separate and untouched.

### Firmware (NCS)

- Board `prj.conf`: `CONFIG_WIFI_NM_WPA_SUPPLICANT_WPA3_IMPLEMENTATION_EXT=y`
  (PSA crypto). The INT implementation fails to link — `sae.c` collides with
  NCS `hostap_crypto/wpa3_psa.c`. `HOSTAP_CRYPTO_WPA3_PSA` defaults to `y`.
- NCS `supp_api.c` is **not modified**: for SAE/HNP/H2E/AUTO it already sets
  `sae_password`, `sae_pwe`, and `key_mgmt SAE`; AUTO sets `sae_pwe = 2`
  (H2E-capable). The existing `supp_api-psk-pmk.patch` is unaffected.

## Consequences

- **WPA3-SAE and WPA2/WPA3-mixed (via the SAE side) become joinable** from the
  Linux host. Verified against Koti's real RSN (AKM PSK, FT/PSK, SAE, FT/SAE;
  MFPC) — the fabricated RSN matches.
- **Host wpa_supplicant must be ≥ 2.11.** 2.10 never parses
  `NL80211_EXT_FEATURE_SAE_OFFLOAD` and never sends `crypto.sae_pwd`, so the
  SAE branch is dead code there. The Pi runs a rebuilt 2.11 at
  `/usr/local/sbin/wpa_supplicant-2.11`. This is a hard deployment
  requirement, recorded in `linux/README.md`.
- **Scan results still fabricate RSN from a single security enum.** A
  WPA2/WPA3-mixed BSS cannot advertise both PSK and SAE AKMs; the firmware
  classifies it as SAE and the host joins via SAE. Full beacon-IE passthrough
  (issue 01's original proposal) remains the long-term option if per-AKM
  fidelity is ever required.
- **ADR 0006 nuance.** Unlike the PSK path (which offloads only the derived
  PMK), SAE offload puts the *passphrase* on the wire (field 6). The host
  wpa_supplicant already holds the passphrase as the configured credential; the
  driver forwards it to firmware, which runs SAE. All crypto still terminates
  in firmware and no `set_key` surface is added, so ADR 0006's "crypto in
  firmware" holds — but the narrower "the driver never carries a passphrase"
  property that ADR 0014 recorded for PSK does **not** extend to SAE. This is
  an accepted, deliberate trade-off.
- **Verification status.** Unit-tested: `linux/tests/test_proto.c`
  `test_req_connect_sae` asserts the exact SAE request bytes; the full
  `linux/tests` suite passes (143 proto checks). The SAE path reached firmware
  association (`ConnectResultEvent status=0`). **End-to-end join (DHCP +
  data) is pending**: the board firmware wedged (USB handshake `-110`) after
  the first successful association, and a J-Link SYSRESETREQ did not recover
  it. That wedge is under investigation and is not yet attributed to this
  change.

## Rejected alternatives

- **Full beacon-IE passthrough (issue 01's proposal).** Carries the BSS's real
  security IEs end-to-end. Rejected for now: it needs a schema extension, a
  firmware change, and a reflash, and the single-enum fabrication already
  joins the target network. Kept as the follow-up if per-AKM fidelity is
  required.
- **Legacy `NL80211_FEATURE_SAE` (user-space SME).** Rejected: requires an
  `.authenticate` op and an auth-frame channel the link protocol does not have.
- **WPA3 INT implementation.** Rejected: link-time symbol collision with
  NCS `wpa3_psa.c`.