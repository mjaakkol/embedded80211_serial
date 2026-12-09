# nrf54lm20dk board project

## Scope

These rules apply to the nrf54lm20dk board application, which is the
device-side (co-processor) Zephyr app consuming the `embedded80211` module on
the nRF54LM20 DK + nRF7002 EB II. It is the nRF54L-series parallel of
[../nrf7002dk/](../nrf7002dk/). Shared product and wire-protocol requirements
are in [../AGENTS.md](../AGENTS.md); module rules are in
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
- The nRF54LM20 has no network core: do not introduce a netcore `ipc_radio`
  image or `gpio_fwd` coexistence forwarding (those are nRF5340-specific). The
  Wi-Fi radio is owned by the app core over SPI.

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

- Build the active board configuration after C or Kconfig changes:
  `west build -b nrf54lm20dk/nrf54lm20a/cpuapp -s nrf54lm20dk -d nrf54lm20dk/build`.
- Run the protocol tests under
  [../embedded80211/tests/](../embedded80211/tests/) for framing, sequencing,
  and error-handling changes.
- For transport changes, test the affected backend and at least one
  transport-independent protocol path.
- Check length validation, buffer exhaustion, reset/reinitialization, and
  concurrent RX/TX behavior.
- Record the board, toolchain, and tests used when hardware validation is
  unavailable.
