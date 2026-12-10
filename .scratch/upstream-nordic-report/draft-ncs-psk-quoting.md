# Draft upstream report — NCS wpa_supplicant glue: PSK quoting breaks PMK offload; failed `set_network` reported as success

> Paste-ready draft for the Nordic Developer Zone (devzone.nordicsemi.com).
> Prepared 2026-12-10 from source verification against the exact trees
> below. No credentials, SSIDs, or key material appear in this text.

---

**Title:** WPA2-PSK with a 64-char PMK (4-way handshake offload): `supp_api`
quotes the PSK so the PMK can never be configured, and failed `set_network`
commands are reported as success

**Affected versions / components (NCS v3.4.3, Zephyr 4.4.2):**

- `zephyr/modules/hostap/src/supp_api.c` — sdk-zephyr, NCS glue
  (base commit `01c728d4aca`, 2026-05-19)
- `modules/lib/hostap/wpa_supplicant/wpa_cli_zephyr.c` — sdk-hostap
  (commit `dc22e8cf8`, 2026-06-12)

## Summary

When an external host drives the device's wpa_supplicant through the Zephyr
Wi-Fi management API using 4-way handshake / PMK offload (host derives the
PMK, device receives it as a 64-hex-char `psk` with `psk_length == 64`), the
join silently never happens:

- `supplicant_connect()` returns success,
- but no usable network is configured, the station never associates, and no
  error ever reaches the caller.

Four source-level defects combine into this behavior. Two are the direct
cause (quoted PSK → PMK misparsed as passphrase → rejected; failure not
propagated), two hide it (the ctrl-interface `FAIL` reply is never checked
on the command path; the token copy keeps quote characters in the value).

## Environment

- nRF7002 DK (nRF5340 NSP), app core, build without TF-M.
- NCS v3.4.3 / Zephyr 4.4.2; wpa_supplicant from sdk-hostap `dc22e8cf8`.
- Discovered while integrating NCS as a radio co-processor target: a Linux
  host derives the PMK and forwards it over a serial link; the device
  firmware passes it to `wifi_conn_request()` / `.connect` as a 64-hex-char
  PSK (`psk_length == 64`, `WIFI_SECURITY_TYPE_PSK`).

## Observed behavior

- Host sends a WPA2-PSK connect with a 64-hex-char PMK.
- `supplicant_connect()` returns 0 (success).
- No association is ever attempted; no connect result / failure event is
  produced; the host side retries the join forever.
- The only trace is a wpa_supplicant parse error for the network's PSK
  (passphrase path), which nothing propagates.
- The standard device-side passphrase flow (8..63-char ASCII PSK, as used
  by the NCS Wi-Fi samples) is unaffected; only the 64-char PMK form fails.

## Root cause

### 1. The PSK is always quoted — a 64-char PMK can never be configured

`wpas_add_and_config_network()` (`supp_api.c:638`), `WIFI_SECURITY_TYPE_PSK`
/ `WIFI_SECURITY_TYPE_WPA_PSK` branch (`supp_api.c:831`):

```c
if (!wpa_cli_cmd_v("set_network %d psk \"%s\"",
                   resp.network_id, psk_null_terminated)) {
```

wpa_supplicant treats a *quoted* value as an ASCII passphrase
(`wpa_config_parse_psk()`, sdk-hostap `wpa_supplicant/config.c:557`):
quotes are stripped, the inner length must be 8..63, and the value is stored
as a passphrase for PBKDF2. A *64-char* value can only be a precomputed PMK
(the longest passphrase is 63 chars), and `wpa_config_parse_psk()` takes the
PMK path (`hexstr2bin`, no quotes) **only for unquoted values**. The
quoted 64-hex PMK is therefore rejected:

```
Line 0: Invalid passphrase length 64 (expected: 8..63) '<64 hex>'.
```

Note the API contract invites exactly this input: Zephyr documents
`psk_length` as "Min 8 - Max 64" (`zephyr/include/zephyr/net/wifi_mgmt.h:630`)
with `WIFI_PSK_MAX_LEN 64` (`zephyr/include/zephyr/net/wifi.h:322`), and
`supp_api.c:725-726` validates `psk_length` against that maximum — a 64-char
PMK is accepted at the API boundary and then cannot be configured.

### 2. Failed commands return success: `ret` stays 0 at `goto out`

`wpas_add_and_config_network()` initializes `int ret = 0;`
(`supp_api.c:645`). Every `wpa_cli_cmd_v()` failure path jumps to `out`
**without setting `ret`**:

```c
if (!wpa_cli_cmd_v(...)) {
        goto out;      /* ret is still 0 */
}
...
out:
        return ret;    /* 0 == success */
```

The callers (`supp_api.c:1395` STA connect, `supp_api.c:2350` AP mode)
propagate `ret` correctly — they simply receive 0. The function reports
success for a connect whose network configuration failed.

### 3. The ctrl-interface `FAIL` reply is never checked on the command path

Defect 2 is often not even reached, because `wpa_cli_cmd_v()` itself rarely
fails:

- `wpa_cli_cmd_set_network()` → `wpa_cli_cmd()` → `wpa_ctrl_command()` →
  `_wpa_ctrl_command(ctrl, cmd, 0, NULL)` (`wpa_cli_zephyr.c:42`).
- `_wpa_ctrl_command()` checks the reply for `"FAIL"` **only when a `resp`
  buffer is passed** (`if (resp && len > 0)`). The plain command path passes
  `NULL`, so a server-side `FAIL\n` is returned as success.
- The Zephyr FIFO transport (`wpa_ctrl_request()`,
  `src/common/wpa_ctrl.c`, `CTRL_IFACE_FIFO`) returns 0 for any non-empty
  reply, `FAIL\n` included.

Net effect: a rejected `set_network` (invalid passphrase, unknown field,
bad value) is reported as success up the stack. Only transport-level errors
(timeout, send failure) make `wpa_cli_cmd_v()` return false — and then
defect 2 swallows it anyway.

### 4. The token copy keeps quote characters in the value

`zephyr_wpa_cli_cmd_v()` (`wpa_cli_zephyr.c:343`) tokenizes the formatted
command with `supp_make_argv()` / `make_argv()` (`wpa_cli_zephyr.c:260`,
`:170`) — a copy of the Zephyr shell tokenizer — and the copy is missing
the opening-quote handling that upstream `z_shell_make_argv()` has
(`zephyr/subsys/shell/shell_utils.c`):

```c
if (!quote) {
        switch (c) {
        case '\\':  /* strip backslash */
        case '\'':
        case '\"':  /* strip the quote, remember it: quote = c */
        ...
```

Without that block, `quote` is never set and the `"` characters stay
embedded in the tokens. `write_cmd()` (`src/common/cli.c:211`) then
re-joins the tokens with single spaces, so
`set_network 0 psk "my passphrase"` happens to survive as
`SET_NETWORK 0 psk "my passphrase"` — the quoted-passphrase case works
*by accident* (the stray quotes land back around the value). A PMK, which
must arrive **unquoted**, can never be expressed through this path, and
any value containing a quote character is corrupted.

## Impact

- WPA2-PSK / PMK offload (4-way handshake offload from an external host,
  WPA3-SAE transition via host-derived PMK, Wi-Fi Easy Connect / DPP with
  host-derived keys) is **silently broken**: the API reports success, no
  network is configured, and the caller has no way to detect the failure.
- Any `set_network` field rejection inside `wpas_add_and_config_network()`
  (not just `psk`) is reported as success — misconfiguration surfaces much
  later, if at all.
- The same unconditional quoting appears in the `WIFI_SECURITY_TYPE_PSK_SHA256`
  branch (`supp_api.c:812`) and the `WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL`
  branch (`supp_api.c:856`, `sae_password` also quoted) — a 64-char PSK is
  equally impossible there.

## Proposed fix

1. **`supp_api.c`, PSK branch** — send the PSK unquoted when it can only be
   a PMK (a 64-char value cannot be a passphrase; the longest is 63):

   ```c
   if (params->psk_length == 64) {
           if (!wpa_cli_cmd_v("set_network %d psk %s",
                              resp.network_id, psk_null_terminated)) {
                   goto out;
           }
   } else if (!wpa_cli_cmd_v("set_network %d psk \"%s\"",
                             resp.network_id, psk_null_terminated)) {
           goto out;
   }
   ```

   (Same treatment for the `PSK_SHA256` and `WPA_AUTO_PERSONAL` branches if
   64-char PSKs are meant to be supported there.)

2. **`supp_api.c`, error propagation** — set `ret` on every `wpa_cli_cmd_v`
   failure path (e.g. `ret = -EIO;` before `goto out`), or have the
   `wpa_cli_cmd_v` macro record the failure, so `wpas_add_and_config_network()`
   returns non-zero when configuration failed.

3. **`wpa_cli_zephyr.c`** — either restore the opening-quote handling in
   `make_argv()` (sync the copy with upstream `z_shell_make_argv()`), or
   stop tokenizing: pass the command string through and let the
   supplicant-side `tokenize_cmd()` parse it, as the socket/FIFO ctrl
   interfaces do on other platforms.

4. **`_wpa_ctrl_command()`** — check the reply for `FAIL` on the plain
   command path as well (pass a scratch response buffer), so command-level
   failures surface as errors.

## Local workaround (applied in this project)

`nrf7002dk/patches/supp_api-psk-pmk.patch` implements fix 1 only, against
the unpatched v3.4.3 tree; re-applied after every `west update`. Fixes 2-4
are not applied locally — until they are, other silent-failure paths remain.

## Evidence / reproduction

- Hardware: nRF7002 DK + Raspberry Pi 4 host (Debian 13, kernel
  6.18.65), wpa_supplicant 2.10 on the host sending `NL80211_ATTR_PMK`
  (4-way handshake offload), throwaway credentials generated on the test
  machine and shredded afterwards (none retained).
- With the stock glue: host join never completes; device reports success;
  no association on a WPA2-PSK lab AP; host wpa_supplicant retries.
- With fix 1 applied: join completes (4-way handshake with the forwarded
  PMK), DHCP lease obtained; a wrong key produces a clean
  `AP-STA-POSSIBLE-PSK-MISMATCH` + failure event on both sides.
- The parse rejection is visible in the device's wpa_supplicant log as
  `Invalid passphrase length 64 (expected: 8..63)` while the Zephyr-side
  API call still returned success.
