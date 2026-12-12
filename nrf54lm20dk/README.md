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

## Quiet datapath (successful run logs nothing)

The co-processor is configured so a successful boot -> connect -> transfer run
produces no log output on the SEGGER RTT console (up channel 0), keeping log
volume from perturbing connect / datapath timing. A verified full run logged
only the single benign boot line below plus genuine `Connection failed` errors
when a connect actually failed; the iperf transfer itself (RX ~974 kbps /
TX ~308 kbps on this rig) and every `status=0` connect success logged nothing.

What was silenced (see `prj.conf` and the module sources):

- **SDK / driver levels -> ERR**: `CONFIG_WIFI_NRF70_LOG_LEVEL`,
  `CONFIG_WIFI_NRF70_BUSLIB_LOG_LEVEL`,
  `CONFIG_WIFI_NM_WPA_SUPPLICANT_LOG_LEVEL` and the USB stack (USBD / UDC /
  CDC-ACM). nRF Wi-Fi DBG alone filled the 128 KB ring in under five minutes.
- **Project modules INF -> DBG**: `wifi_mgmt_proxy`, `net_if_mgmt_proxy`,
  `wifi_data`, `serial`, `serial_usb`, `multiplexer`, `usbd_init`, `vserial`,
  `bt_proxy`, `uart` — per-request / per-event / boot banners move to DBG
  (compiled out at the INF registration). ERR / WRN stay.
- **Scan-buffer WRN -> DBG**: the 32-result cap is a protobuf schema limit, so
  excess results in dense RF are expected, not errors; a target AP missed by
  truncation still fails the connect loudly.
- **Dropped the failing version probe**: `handle_get_version_request` no longer
  calls `NET_REQUEST_WIFI_VERSION` (the nRF stack has no `get_version` op; the
  call always returned `-ENOTSUP` and logged two ERR lines). It reports
  `has_version=false` directly, which the host gate already tolerates.
- **Boot banners off**: `CONFIG_NCS_BOOT_BANNER=n` and `CONFIG_BOOT_BANNER=n`
  (the Zephyr banner takes the NCS one's place, so both must be off).
- **Removed** the periodic `sys_wq_probe` INF diagnostic.

The one line that remains on every boot is benign and SDK-internal:
`<err> usbd_cdc_acm: IRQ callback is not set` — the CDC-ACM IRQ work runs
before `data->cb` is registered (no data consumer yet, nothing is lost). It can
only be hidden by setting `CONFIG_USBD_CDC_ACM_LOG_LEVEL` to OFF, which would
also suppress real USB-transport errors (`Failed to enqueue`, ...), so it is
kept deliberately.

### Re-enabling logs for debugging

Flip the SDK levels back in `prj.conf` (e.g. `CONFIG_WIFI_NRF70_LOG_LEVEL_DBG`),
re-enable a boot banner for version visibility, and/or re-enable tracing below.
The module INF->DBG demotions live in source; raise the relevant
`LOG_MODULE_REGISTER` level temporarily to bring them back.

### Connect race and bring-up recipe

On a **cold boot** the first `iw connect` frequently fails with `status=4`
(AP_NOT_FOUND): the device picks a BSS from its *last scan results* and never
scans on its own, so a cold / stale cache finds nothing. The host's
`connect_worker` completes on the first `ConnectResultEvent` and drops the late
`status=0`, so the host shows "Not connected" even though the device
auto-reconnects seconds later (AP station table `associated: yes`, `carrier=1`,
datapath works). The robust fix is host-side (`.connect` scan-before-connect;
tolerate the late `status=0`) and is tracked separately. Working recipe:

1. Flash + reset; wait for USB enumeration; `e80211-bind.sh` until
   `/sys/class/net/wlan1` appears; `ip link set wlan1 up`.
2. `iw dev wlan1 scan`, then wait ~6-7 s for it to finish.
3. `iw dev wlan1 connect E80211-DK-TEST`.
4. If the first attempt returns `status=4`, wait a few seconds for the
   auto-reconnect (late `status=0`), confirm association from the AP host
   (`iw dev <ap-iface> station dump`), then re-run the connect on the now-warm
   device.
5. `ip addr replace 10.42.0.216/24 dev wlan1` (no DHCP on the Pi).

### RTT capture

`CONFIG_SEGGER_RTT_INIT_MODE_ALWAYS=y` resets the up-ring on every boot (the
control block persists but the write offset restarts), so the ring holds only
the current boot; with logging silenced it no longer fills during a transfer.
To read it: halt over J-Link, `mem32` the `_SEGGER_RTT` control block for the
up-buffer pointer / size / `WrOff`, then `mem8` the buffer in <=0x1000 chunks
and decode bytes `[0, WrOff)` — reading the whole buffer also surfaces stale
pre-reset bytes. (JLinkExe V9.82: every numeric arg is hex; a single `mem8`
above ~16 KB fails silently.)

## Datapath performance tracing

`CONFIG_EMBEDDED80211_DATAPATH_TRACE` is **off by default**: the periodic 5 s
summary window is itself logging during transfers, which defeats the quiet
datapath. Enable it selectively for performance debugging. It logs a three-line
summary of the Wi-Fi data path to the RTT console (up channel 0) every window:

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
`CONFIG_EMBEDDED80211_DATAPATH_TRACE_INTERVAL_S` to change the window (it only
applies when tracing is enabled).

With tracing enabled the periodic windows log during transfers. For exact
totals independent of ring capture, read the counters straight from RAM: halt
over J-Link and `mem32` the `dp_events`, `dp_type_counts`, `dp_regions`, and
`dp_byte_counts` symbols from `build/nrf54lm20dk/zephyr/zephyr.elf` (addresses
shift with each build); deltas across a run give exact totals, and each region's
`max` field is per-window (the dump thread resets it).
