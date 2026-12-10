# Upstream report to Nordic — NCS wpa_supplicant glue defects

Track the draft (and later submission) of the vendor report(s) arising from
the WPA2-PSK PMK-offload work (ADR 0014) and HCI coexistence (ADR 0016).

## Findings in scope

1. **NCS wpa_supplicant glue: PSK quoting + silent success** (report to
   Nordic — NCS-owned code):
   - `supp_api.c` always quotes the PSK in `set_network`, so a 64-char PMK
     (4-way handshake offload) can never be configured; rejected as an
     invalid passphrase.
   - `wpas_add_and_config_network()` returns success on failed
     `wpa_cli_cmd_v` commands (`ret` stays 0 at `goto out`).
   - `wpa_cli_zephyr.c` never checks the ctrl-interface `FAIL` reply on the
     `wpa_ctrl_command()` path, and its `make_argv` tokenizer copy is
     missing the opening-quote handling of upstream Zephyr's shell
     tokenizer.
   - Draft: `draft-ncs-psk-quoting.md` (paste-ready for the Nordic
   Developer Zone). Status: **drafted, not submitted** (submission is a
   user action — devzone account required).

2. **`bt_proxy` host-ACL length check** (`6 + payload_len` vs standard H4
   `5 + dlen`) — **not a Nordic report**: `bt_proxy.c` is project firmware
   (`embedded80211/zephyr/device/bt_proxy.c`). Tracked as the firmware
   follow-up in ADR 0016 (fix + interop proof with a BT peer + RTT logs);
   nothing to upstream.

## Status

- [x] Root cause verified end-to-end in NCS v3.4.3 sources (2026-12-10).
- [x] Draft report written (`draft-ncs-psk-quoting.md`).
- [ ] Submit to Nordic Developer Zone (user action).
- [ ] Follow up on Nordic response; drop
      `nrf7002dk/patches/supp_api-psk-pmk.patch` once fixed upstream.

## Comments