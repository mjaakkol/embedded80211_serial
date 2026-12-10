# ADR 0014: WPA2-PSK credential path for the Linux full-MAC host

- **Date**: 2026-12-09
- **Status**: accepted

## Context

ADR 0006 places all Wi-Fi crypto in firmware: the cfg80211 driver never
installs keys (`add_key`/`set_key`/`get_key` terminate in the driver), and the
nRF7002 firmware runs the 4-way handshake and CCMP/TKIP. The connect schema
reflects that — `WifiConnectRequest.psk` (field 4) is documented "8-63 ASCII
for PSK", i.e. a **passphrase**, and `wifi_mgmt_proxy.c` forwards those bytes
straight into Zephyr `wifi_conn_params.psk`, so firmware does the PBKDF2 and
the 4-way itself.

The host cannot feed that field through the standard stack. In the nl80211
flow wpa_supplicant derives the PMK from the passphrase (PBKDF2) and only
derived key material — never the passphrase — ever reaches the driver; ADR 0006
leaves `set_key` unimplemented regardless. So the one credential the firmware
accepts (a passphrase) is exactly what the standard host flow cannot supply,
and PBKDF2 is one-way (a PMK cannot be turned back into a passphrase).

This is handled conservatively today: `.connect` returns `-EOPNOTSUPP` for
`sme->privacy` (`e80211_cfg80211.c`). Open networks join and carry data (M4,
hardware-verified); WPA2-PSK from Linux is simply not offered.

## Decision

**Proposed — this needs a product/architecture decision before the credential
path can be built or tested.** Three viable paths:

- **A — firmware accepts a PMK.** Add a PMK field to the connect schema (a new
  field number, wire-compatible per AGENTS.md) and have firmware hand the PMK
  to nrf_wifi for PMK-based association. The host forwards the PMK from the
  connect path. Keeps the standard wpa_supplicant flow and ADR 0006 (no
  long-term key on the host; the PMK is per-session). **Gate:** nrf_wifi must
  accept a raw PMK; if its supplicant insists on running PBKDF2 from a
  passphrase, this path closes.
- **B — out-of-band provisioning.** Credentials are provisioned to the firmware
  (cli_test / a config partition); the host's `.connect` carries only the SSID
  and firmware joins the provisioned network. Keeps the host credential-free
  (purest ADR 0006) but moves WPA2 setup off Linux and needs a firmware
  "join provisioned network" path.
- **C — keep the limitation (status quo).** WPA2-PSK from the Linux host stays
  `-EOPNOTSUPP`; WPA2 is reached via firmware-side provisioning or open
  networks. Zero code, honest, a documented gap.

**Recommendation:** settle the gate first — confirm whether nrf_wifi accepts
PMK-based association. If it does, take **A** (dynamic WPA2 over the standard
stack). If it is passphrase-only, take **C** as the honest interim contract and
plan **B** as the follow-up if dynamic Linux WPA2 is a product requirement. Do
not guess a field mapping until the nrf_wifi behaviour and the product choice
are settled.

## Consequences

- **A** enables dynamic WPA2 from Linux but couples the host to a schema
  extension, a firmware change and a board reflash, and is contingent on nrf_wifi
  PMK support.
- **B** keeps the host credential-free but moves WPA2 configuration into a
  provisioning step (worse Linux UX).
- **C** defers the feature; `.connect` returning `-EOPNOTSUPP` on
  `sme->privacy` remains the documented contract.
- Until this is decided the "WPA2-PSK credential path test" cannot be a feature
  test; the only assertion testable today is ADR 0006 compliance (cipher
  suites advertised as capability, `-EOPNOTSUPP` on privacy), which this ADR
  does not replace.

## Investigation addendum (2026-12-09)

Source investigation of the option-A gate (NCS v3.4.3 + the live proxy):

- `wifi_mgmt_proxy.c::handle_connect_request` passes `WifiConnectRequest.psk`
  **verbatim** into `wifi_connect_req_params.psk` (bounds checks only) for
  the PSK/WPA_PSK/PSK_SHA256 security types.
- Zephyr `wifi_mgmt.c` forwards the params verbatim to the driver connect
  op; `wifi_connect_req_params.psk_length` is documented "Min 8 -
  **Max 64**" — a 64-char hex PMK fits, a passphrase cannot (max 63). The
  API contract accommodates a hex PMK.
- The device runs a **real wpa_supplicant** (NCS
  `modules/lib/hostap/wpa_supplicant` + `wifi_nm` integration; the proxy
  requires `wifi_nm_register_mgd_type_iface` registration for `.connect`
  to exist). Upstream wpa_supplicant treats a 64-hex-char `psk` as a
  precomputed PMK and skips PBKDF2 — standard, documented behavior.
- No alternative PMK injection point exists: the UMAC firmware interface
  (`host_rpu_umac_if.h`) carries only the PMKID cache count, no PMK input.

**Revised assessment of A**: it likely needs **no schema extension, no
firmware change, no reflash** — the original A text assumed a new PMK
field, but the hex-PMK convention rides the existing `psk` field: the host
hex-encodes the 32-byte PMK from `sme->crypto.psk` into
`WifiConnectRequest.psk`, and the device-side wpa_supplicant consumes it as
a PMK. Still open: (1) the exact nrf71-driver → wpa_supplicant `wpa_ssid`
glue (string pass-through likely, not source-verified), (2) the hardware
PoC per goal §4 (WPA2 AP + real supplicant join + wrong-key failure) —
needs a secured test AP and transient test credentials (never committed).

The gate is therefore *partially* resolved: the mechanism exists in the
stack; what remains is verification, not design. The A/B/C choice still
awaits the user; under A the next step is the PoC, and field-mapping
guessing stays prohibited until the PoC passes.

## Resolution (2026-12-09): option A implemented and hardware-verified

The user chose **A** (run the PoC, then build the full path). Outcome:

**Host side (`linux/e80211_cfg80211.c`):**

- `.connect` with `sme->privacy`: hex-encode the 32-byte `crypto.psk` (PMK)
  into `WifiConnectRequest.psk` (64 chars, `E80211_SEC_PSK`); transient
  buffers erased with `memzero_explicit`; key material never logged
  (metadata only). Without a PMK (SAE/EAP): `-EOPNOTSUPP`.
- Scan results fabricate a minimal RSN element (version 1, CCMP
  group/pairwise, PSK AKM, MFP not capable) and set the privacy capability
  bit for secured BSSes — without them host wpa_supplicant sees an open BSS
  and never matches a WPA2 network (join stalled in SCANNING, then
  "skip - privacy mismatch").
- The wiphy advertises CCMP (`cipher_suites`) and PSK (`akm_suites`);
  nl80211 rejects a WPA2 CONNECT with `-EINVAL` otherwise
  (`cfg80211_supported_cipher_suite`, AKM count check in
  `nl80211_crypto_settings`).
- The wiphy advertises `NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK` so the
  kernel accepts `NL80211_ATTR_PMK` in CONNECT. Debian's wpa_supplicant 2.10
  carries the PSK offload sender and sends the derived PMK (verified:
  `.connect privacy=1 pmk=32`).

**Firmware side — the addendum's "likely no firmware change" was wrong:**

The NCS supplicant glue (`supp_api.c`) issues `set_network ... psk
"<value>"` — quoted. The Zephyr wpa_cli tokenizer does not strip quotes, and
`wpa_config_parse_psk()` takes the PMK path only for unquoted values; a
quoted 64-hex-char value parses as a passphrase and is rejected (max 63).
The glue then jumps to `out` with `ret == 0` — **silent success with no
network configured** (no association, no `ConnectResultEvent`, host wpa
retries forever). Fix: send the PSK unquoted when `psk_length == 64` (a
64-char PSK can only be a PMK; longest passphrase is 63). Saved as
`nrf7002dk/patches/supp_api-psk-pmk.patch`, documented in
`nrf7002dk/README.md`, re-apply after `west update`. The
silent-success-on-failed-command behavior is worth an upstream report.

**Hardware verification** (nRF7002 DK + Pi; hostapd WPA2-PSK/CCMP lab AP;
throwaway 48-hex-char passphrase generated on the Pi, never committed,
shredded after):

- Join: host PMK → `ATTR_PMK` → `.connect pmk=32` → firmware
  `ConnectResultEvent status=0` → `wpa_state=COMPLETED` → DHCP lease;
  join completes in ~1.3 s.
- Wrong key: AP logs `AP-STA-POSSIBLE-PSK-MISMATCH`; firmware reports
  `ConnectResultEvent status=1`; host wpa fails cleanly and rescans; zero
  kernel WARNs; no split-brain. A transient `status=0` fires at association
  (NCS emits iface-COMPLETED before the 4-way fails); self-corrects via the
  failure event.
- Good-key reconnect after a wrong-key cycle: COMPLETED + DHCP.
- Open-network join regression: COMPLETED + DHCP.
- First regulatory readback right after a reflash returns `-22` (firmware
  regdomain not ready at cold boot); the documented fallback keeps the
  default regdomain; warm reloads read back fine. Transient by design.

**Documented limitations:**

- Cipher detail is fabricated: scan results carry no beacon IEs, so a
  secured BSS is presented as CCMP/PSK only. PSK-SHA256 (field 6) and SAE
  (field 7) stay unmatched (no PMK path) until beacon-IE support exists.
- The host wpa_supplicant must carry the 4-way PSK offload sender (Debian
  2.10 does).
- ADR 0006 holds: the host never sees the passphrase, the PMK is
  per-session material, and no `set_key` surface exists.
