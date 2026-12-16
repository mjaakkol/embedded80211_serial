# Zephyr subsystem for the project

## Required NCS SDK patch (Zephyr CDC ACM TX drain)

The app relies on `uart_fifo_fill()` (see `src/serial/serial.c:serial_data_tx()`),
which for the USB CDC ACM backend maps to `cdc_acm_fifo_fill()`. The stock NCS
v3.4.3 driver sets the `tx_fifo.altered` flag but does **not** schedule the
`tx_fifo_work` drain work item, so data written from a work context (after the
USB completion that triggered the response) is never enqueued to the bulk IN
endpoint and sits in the TX ring forever. The device then appears to boot and
enumerate but never answers the serial link protocol.

Patch applied to the installed SDK (2026-12-03); saved as
`nrf7002dk/patches/usbd_cdc_acm-tx-drain.patch`:

- File: `zephyr/subsys/usb/device_next/class/usbd_cdc_acm.c` (Zephyr submodule
  of the NCS west workspace, e.g. `/home/mikko/ncs/v3.4.3/zephyr/...`)
- Change: in `cdc_acm_fifo_fill()`, after `data->tx_fifo.altered = true;`,
  add `cdc_acm_work_schedule(&data->tx_fifo_work, K_NO_WAIT);` — the same
  scheduling `cdc_acm_poll_out()` already performs.

After any SDK upgrade/`west update`, re-apply this patch or the scan
link will go silent again. Apply with:

    git -C <ncs>/v3.4.3/zephyr apply /path/to/nrf7002dk/patches/usbd_cdc_acm-tx-drain.patch

Verify with:

    git -C <ncs>/v3.4.3/zephyr diff subsys/usb/device_next/class/usbd_cdc_acm.c

## Required NCS SDK patch (wpa_supplicant PSK quoting — PMK offload)

WPA2-PSK join from the Linux host uses 4-way handshake offload (ADR 0014):
the host wpa_supplicant derives the PMK and hands it over via
`NL80211_ATTR_PMK`; the driver hex-encodes the 32-byte PMK into 64 chars in
`WifiConnectRequest.psk`. The firmware's wpa_supplicant must consume that as
a **precomputed PMK**, not a passphrase.

The stock NCS v3.4.3 glue (`zephyr/modules/hostap/src/supp_api.c`) always
quotes the PSK when it issues `set_network` (`psk "<value>"`). The Zephyr
wpa_cli tokenizer does not strip quotes, and `wpa_config_parse_psk()` takes
the PMK path only for **unquoted** values — a quoted value parses as a
passphrase and is rejected at 64 chars (max 63). The failure is silent: the
glue jumps to its `out` label with `ret` still 0, so `net_mgmt()` returns
success without any network configured — no association, no result event.

Patch applied to the installed SDK (2026-12-09); saved as
`nrf7002dk/patches/supp_api-psk-pmk.patch`:

- File: `zephyr/modules/hostap/src/supp_api.c` (NCS west workspace, e.g.
  `/home/mikko/ncs/v3.4.3/zephyr/...`)
- Change: in `wpas_add_and_config_network()`, send the PSK **unquoted** when
  `psk_length == 64` (a 64-char PSK can only be a PMK — the longest
  passphrase is 63 chars); otherwise keep the quoted passphrase form.

After any SDK upgrade/`west update`, re-apply this patch or WPA2-PSK joins
will silently do nothing again. Apply with:

    git -C <ncs>/v3.4.3/zephyr apply /path/to/nrf7002dk/patches/supp_api-psk-pmk.patch

Verify with:

    git -C <ncs>/v3.4.3/zephyr diff modules/hostap/src/supp_api.c

The silent-success-on-failed-command behavior (`goto out` with `ret == 0`)
is also worth reporting upstream to Nordic.
