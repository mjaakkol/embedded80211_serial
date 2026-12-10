# nrf7002dk board project

## Scope

These rules apply to the nrf7002dk board application, which is the
device-side (co-processor) Zephyr app consuming the `embedded80211` module.
Shared product and wire-protocol requirements are in
[../AGENTS.md](../AGENTS.md); module rules are in
[../embedded80211/AGENTS.md](../embedded80211/AGENTS.md).

## Architecture

- Keep the common link protocol independent of UART, USB, SPI, and SDIO
  drivers. Transport adapters belong below the multiplexer.
- Keep Wi-Fi management, Wi-Fi data, Bluetooth HCI, OpenThread Spinel, virtual
  serial, and network-interface management paths separated by domain.
- Wi-Fi management requests decode protobuf messages, call Zephyr management
  APIs, and encode responses or asynchronous events.
- Wi-Fi data should use the Zephyr networking path directly rather than the
  management proxy.
- Keep blocking work out of interrupt context; use a thread or workqueue when
  an operation can block.

## Zephyr and configuration

- Follow Zephyr C style, API ownership rules, logging conventions, and
  `__ASSERT`/error-code conventions.
- Use nanopb for protobuf-generated device code and keep generated artifacts
  reproducible from the source schemas.
- Gate optional host/device behavior with Kconfig. Every new option needs a
  useful default, help text, dependency conditions, and build coverage.
- Preserve correct buffer ownership and alignment across net_buf, DMA, and
  transport boundaries.
- Do not change protobuf schemas casually; coordinate schema changes with all
  generated host and device bindings.

## Verification

- Build the active board configuration after C or Kconfig changes.
- Run the protocol tests under
  [../embedded80211/tests/](../embedded80211/tests/) for framing, sequencing,
  and error-handling changes.
- For transport changes, test the affected backend and at least one
  transport-independent protocol path.
- Check length validation, buffer exhaustion, reset/reinitialization, and
  concurrent RX/TX behavior.
- Record the board, toolchain, and tests used when hardware validation is
  unavailable.

## Flashing: two-core matched pair

The nRF7002 DK runs a two-core sysbuild; both cores must be flashed together
and kept in sync:

| Core | Flash address | Flash tool |
|---|---|---|
| Application (`cpuapp`) | `0x00000000` | JLinkExe (`NRF5340_XXAA_APP`) or nrfutil |
| Network (`cpunet`; ipc_radio/SDC) | `0x01000000` | **nrfutil only** |

**Hard rule: always flash BOTH cores as a matched pair.** Flashing one core
alone leaves the pair out of sync; a stale network core has made the BLE radio
accept advertising commands (status 0) while transmitting nothing.

Application core — JLinkExe (see [`docs/usb-baseline.md`](../docs/usb-baseline.md)
and [`docs/troubleshooting/nrf5340-board-recovery.md`](../docs/troubleshooting/nrf5340-board-recovery.md);
never `r` between `connect` and `loadfile`) or:

```sh
nrfutil device program --firmware nrf7002dk/build-notfm/nrf7002dk/zephyr/zephyr.hex \
  --serial-number 852000646 --traits jlink --core application
```

Network core — JLinkExe **cannot** write `0x01000000`; use nrfutil:

```sh
export NRF_JLINK_DLL_PATH=/home/mikko/local/jlink/JLink_Linux_V982_x86_64/libjlinkarm.so
nrfutil device program --firmware nrf7002dk/build-notfm/ipc_radio/zephyr/zephyr.hex \
  --serial-number 852000646 --traits jlink --core network
```

`--core` values are lowercase (`application` / `network`); the J-Link serial is
`852000646` (no leading zeros).

Do **not** flash a merged image through one core. `mergehex.py`
(`$ZEPHYR_BASE/scripts/build/mergehex.py -o merged.hex <app.hex> <net.hex>`)
can combine the two images, but nrfutil rejects the network-core address range
and its `erase_all` bricks the application core. Flash each core separately;
for a locked/bricked board see
[`docs/troubleshooting/nrf5340-board-recovery.md`](../docs/troubleshooting/nrf5340-board-recovery.md).

