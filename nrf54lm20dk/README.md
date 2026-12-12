# nrf54lm20dk board project

Device-side (co-processor) Zephyr app for the **nRF54LM20 DK** with the
**nRF7002 EB II** expansion board, consuming the `embedded80211` common link
protocol module. This is the parallel of [../nrf7002dk/](../nrf7002dk/) for the
nRF54L series.

## Hardware

- Host SoC: nRF54LM20 (application core = Cortex-M33, `cpuapp`).
- Wi-Fi: nRF7002 companion IC on the nRF7002 EB II shield (SPI host interface),
  plugged into the DK expansion header (P17).
- Serial transport: the DK USB (`usbhs` controller, dwc2 UDC) exposes the common
  link protocol bus as USB CDC-ACM (VID 0x2FE3, `CDC_ACM_0`).
- Console: app-core UART30 (VCOM0). The shield moves the console from UART20 to
  UART30 because the UART20 pins conflict with the shield.

## Differences from nrf7002dk

The nRF54LM20 has **no dedicated network core** (the nRF5340 does). Consequences:

- No netcore `ipc_radio` image: the Bluetooth controller (if enabled) runs on the
  app core, not a separate core. `Kconfig.sysbuild` therefore builds only the main
  app + the nRF7002 RPU firmware.
- No `gpio_fwd` coexistence forwarding to a netcore image.
- Wi-Fi is over **SPI** (shield) rather than QSPI (on-board nRF7002 DK), so the
  QSPI-encryption path in `main.c` is not used.
- USB uses the `udc_dwc2` driver (nRF54L `usbhs`) rather than `udc_nrf`.

Bluetooth is left disabled for this Wi-Fi co-processor bring-up; the Wi-Fi
management/data and net_if management proxies over USB CDC-ACM are the active
paths.

## Build

```console
west build -b nrf54lm20dk/nrf54lm20a/cpuapp -s nrf54lm20dk -d nrf54lm20dk/build
```

The `SHIELD=nrf7002eb2` is set in `CMakeLists.txt`. Fetch the nRF7002 firmware
blobs first if not already present:

```console
west blobs fetch nrf_wifi
```

## Flash

The nRF54LM20 DK has an onboard CMS-DAP debugger; it can also be flashed over an
external J-Link (SWD). See [../secrets/AGENTS.md](../secrets/AGENTS.md) for the
probe serial number.

```console
west flash -r jlink          # external J-Link (SWD)
# or, via the onboard CMS-DAP debugger:
west flash -r pyocd
```

## Required NCS SDK patch (Zephyr CDC ACM TX drain)

Same as [../nrf7002dk/README.md](../nrf7002dk/README.md): the stock NCS v3.4.2
`cdc_acm_fifo_fill()` does not schedule the `tx_fifo_work` drain, so data written
from a work context is never enqueued to the bulk IN endpoint. Re-apply the patch
after any SDK upgrade / `west update`.

## Datapath performance tracing

This app enables `CONFIG_EMBEDDED80211_DATAPATH_TRACE` (5 s window). The
co-processor logs a three-line summary of the Wi-Fi data path to the
SEGGER RTT console (up channel 0) every window:

- `rxf`: frames received from the radio RX socket, forwarded/dropped counts
  (by filter reason), forwarded bytes, and the time spent handing each frame
  to the multiplexer/CDC TX ring (includes host-drain backpressure).
- `lrx`: bytes read from the host, link RX thread empty-FIFO sleeps, CRC /
  sequence / buffer errors, per-traffic-type dispatch counts, and the time
  from frame completion to the L2 submit (`dispatch`).
- `ltx`: bytes written towards the host, ACK count + ACK write time, and the
  raw egress write time; plus TX-to-radio packet alloc / L2 send failures.

Cycle timings are per-window maxima and totals in microseconds. The
instrumentation is Kconfig-gated module code
(`../embedded80211/zephyr/device/datapath_trace.{h,c}`); with the option
disabled every hook compiles to nothing. Set
`CONFIG_EMBEDDED80211_DATAPATH_TRACE_INTERVAL_S` to change the window.

Data transfers stay silent: the USB stack log levels (USBD, UDC driver,
CDC-ACM) are ERR in `prj.conf`, and the per-frame RX log in `serial.c` is
DBG (compiled out at the module's INF registration). During throughput runs
only errors log, alongside the periodic trace windows.

Capturing: with no reader attached the RTT up-buffer is a skip-mode ring —
once it fills, every write is skipped and the ring freezes, and the RAM
section survives soft resets (a reboot does not clear it). During throughput
runs the log volume (nRF Wi-Fi DBG plus `usbd_cdc_acm` resubmit warnings) can
fill even the enlarged 128 KB ring. For reliable capture, read the counters
straight from RAM instead: halt over J-Link and `mem32` the `dp_events`,
`dp_type_counts`, `dp_regions`, and `dp_byte_counts` symbols from
`build/nrf54lm20dk/zephyr/zephyr.elf` (addresses shift with each build);
deltas across a run give exact totals, and each region's `max` field is
per-window (the dump thread resets it).
