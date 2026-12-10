# ADR 0014: WPA2-PSK credential path for the Linux full-MAC host

- **Date**: 2026-12-09
- **Status**: proposed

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
