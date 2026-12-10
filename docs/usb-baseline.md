# Known-Good USB Configuration (nRF7002 DK)

**Status: VALIDATED 2026-12-03 on NCS v3.4.3 (Zephyr 4.4.2).**

This is the single source of truth for a working USB CDC-ACM setup on the
nRF7002 DK. If USB ever stops enumerating or stops carrying data, **compare the
live system against this baseline first** — every item below was verified
working end-to-end (build → flash → enumerate → echo round-trip) on the date
above. Do not re-derive any of it from scratch.

The reference app is [`usb_acm_test/`](../usb_acm_test/): a minimal
length-prefixed echo device used only to prove the USB hardware path is alive.

## The five pillars

A working USB link requires **all five** of these. A silent link (enumerates
but never answers) is almost always a missing pillar, not a code bug.

### 1. NCS version

- NCS **v3.4.3**, Zephyr **4.4.2**.
- Toolchain bundle **`197d1ad490`** (shared with v3.4.2; see
  `/home/mikko/ncs/toolchains/toolchains.json`).
- Environment: `source /home/mikko/ncs/env.sh` (sets `ZEPHYR_BASE`,
  `ZEPHYR_SDK_INSTALL_DIR`, `NCS_TC`). **`unset` any stale `ZEPHYR_BASE` /
  `ZEPHYR_SDK_INSTALL_DIR` / `NCS_TC` first** — `env.sh` uses `${VAR:-default}`,
  so a stale export silently wins and the build uses the wrong SDK.

### 2. Required SDK patch (CDC-ACM TX drain) — MUST be present

The stock NCS `cdc_acm_fifo_fill()` sets `tx_fifo.altered` but never schedules
the `tx_fifo_work` drain, so TX data written from a work context sits in the
ring forever. **Symptom: the device boots, enumerates, receives, but never
answers.** This is the #1 cause of a "silent" USB link.

- File: `<ZEPHYR_BASE>/subsys/usb/device_next/class/usbd_cdc_acm.c`
- In `cdc_acm_fifo_fill()`, after `data->tx_fifo.altered = true;`, add:
  `cdc_acm_work_schedule(&data->tx_fifo_work, K_NO_WAIT);`
- **Re-apply after every `west update` / SDK upgrade.** Verify with:
  `git -C <ZEPHYR_BASE> diff subsys/usb/device_next/class/usbd_cdc_acm.c`
- Full rationale: [`nrf7002dk/README.md`](../nrf7002dk/README.md).

### 3. Debug probe

- **Use the standalone J-Link, SN `000852000646` (J-Link V12).** It reaches a
  live nRF5340 (SW-DP `0x6BA02477`, Cortex-M33 CPUID `0x410FD214`).
- The **on-board J-Link OB, SN `001050793521`, is DEAD** — it connects but every
  SWD transaction fails with `***ERROR`. Do not waste time on it.
- `JLinkExe`: `/home/mikko/local/jlink/JLink_Linux_V982_x86_64/JLinkExe`
  (V9.82). Always pipe empty stdin: `echo "" | JLinkExe …`.
- Note: `docs/troubleshooting/nrf5340-board-recovery.md` says "use the onboard
  one" — that was true when the on-board probe was the live one. It is not now.

### 4. Flash procedure

Flash via **direct `JLinkExe`**, not `west flash` (west 1.5.0 does not strip the
`--runner-jlink-<arg>` prefix and rejects `--runner-jlink-dev-id`).

**Hard rule: never put `r` (reset) between `connect` and `loadfile`.** It
re-locks the APPROTECT cores mid-flash and corrupts the image. See
[`docs/troubleshooting/nrf5340-board-recovery.md`](troubleshooting/nrf5340-board-recovery.md).

```
SelectEmuBySN 000852000646
si SWD
device NRF5340_XXAA_APP
speed 4000
connect
loadfile "<abs path>/usb_acm_test/build/usb_acm_test/zephyr/zephyr.hex"
r
g
exit
```

Run: `echo "" | JLinkExe -SelectEmuBySN 000852000646 -CommandFile <file>`

Success looks like: `Flash download: Bank 2 @ 0x00000000 … Program & Verify … O.K.`

> **Two-core RCP builds:** this baseline is the single-core echo app. The
> multi-core RCP image (`build-notfm`: app + network cores) must be flashed as
> a **matched pair** — never one core alone — see
> [`nrf7002dk/AGENTS.md`](../nrf7002dk/AGENTS.md).

### 5. Validation

After flash the board re-enumerates as `2fe3:0001` "My Zephyr CDC-ACM Device".
The echo app's port is the `2fe3:0001` tty (map it, don't assume a fixed
number — see topology below).

- **Quick echo:** send 4-byte big-endian length + payload; the device echoes the
  same frame back. Any size up to 2048 B round-trips.
- **Stability:** `tools/acm-stability-test.py <port> --duration 30` → expect
  `RESULT: PASS` with 0 resets.

## USB topology (host-side)

All three devices are siblings under hub `3-2.4`:

| USB path | Device | Host node |
|---|---|---|
| `3-2.4.1` | `2fe3:0001` board (echo app) | **`/dev/ttyACM?`** (the one to test) |
| `3-2.4.2` | J-Link `000852000646` (standalone, WORKS) | — |
| `3-2.4.4` | J-Link `001050793521` (on-board, DEAD) | `/dev/ttyACM0`, `/dev/ttyACM1` |

The board also exposes a `2fe3:0004` "CDC ACM serial backend" interface; the
echo app is the `2fe3:0001` one. Map the port by product ID, not by index:

```sh
for t in /sys/class/tty/ttyACM*; do
  p=$(readlink -f "$t/device"); for i in 1 2 3 4 5; do [ -e "$p/idVendor" ] && break; p=$(dirname "$p"); done
  echo "/dev/$(basename $t) -> $(cat $p/idVendor):$(cat $p/idProduct)"
done
# use the /dev/ttyACM? that prints 2fe3:0001
```

## Known limits (not bugs)

- **Max echo payload is 2048 B in practice.** `usb_acm_test/app.overlay` sets
  `tx-fifo-size = <4096>`; a 4096 B payload makes a 4100 B frame (4 B header +
  4096 B) that overflows the 4096 B TX FIFO and drops the last 4 bytes. The app
  is designed for ≤2048 B test payloads. Do not "fix" this by chasing a 4096 B
  echo — it is out of the app's intended range.

## Quick validation recipe (copy-paste)

```sh
cd /home/mikko/projects/embedded80211_serial
unset ZEPHYR_BASE ZEPHYR_SDK_INSTALL_DIR ZEPHYR_TOOLCHAIN_VARIANT NCS_TC
source /home/mikko/ncs/env.sh

# 1. confirm the SDK patch is present (must show the cdc_acm_work_schedule line)
git -C "$ZEPHYR_BASE" diff subsys/usb/device_next/class/usbd_cdc_acm.c

# 2. build
west build -p always -d usb_acm_test/build \
  -b nrf7002dk/nrf5340/cpuapp/nrf7001 usb_acm_test

# 3. flash (see pillar 4 for the command file; no `r` before loadfile)
#    echo "" | JLinkExe -SelectEmuBySN 000852000646 -CommandFile /tmp/flash_acm.jlink

# 4. find the port (2fe3:0001) and validate
#    tools/acm-stability-test.py /dev/ttyACM? --duration 30
```

## nRF54LM20 DK

**Status: VALIDATED 2026-12-03 on NCS v3.4.3 (Zephyr 4.4.2).**

The nRF54LM20 DK uses a USB HS controller (DWC2 variant) with VBUS detection.
The setup differs from the nRF7002 DK in several ways:

### Board target

```
nrf54lm20dk/nrf54lm20a/cpuapp
```

### J-Link

- On-board J-Link OB, SN `001051872132`.
- Device: `NRF54LM20A_M33`.
- Same flash procedure as nRF7002 DK (no `r` between `connect` and `loadfile`).

### USBD initialization requirements

The nRF54LM20's DWC2 driver selects `UDC_DRIVER_HAS_HIGH_SPEED_SUPPORT`, which
sets `USBD_SUPPORTS_HIGH_SPEED=1`. This means:

1. **HS configuration must be registered.** Without it, the USBD stack fails
   silently and the device does not enumerate.
2. **`usbd_self_powered()` must be called** before `usbd_init()`.
3. **`usbd_enable()` must be called** after `usbd_init()`. The stock Zephyr
   sample's `usbd_can_detect_vbus()` guard is misleading — the USBD thread's
   VBUS_READY handler only publishes a message, it does not enable the UDC.

The reference implementation is
[`embedded80211/zephyr/device/serial/usbd_init.c`](../embedded80211/zephyr/device/serial/usbd_init.c).

### No SDK patch needed

The CDC-ACM TX drain patch (pillar 2 above) is not required on nRF54LM20.

### Validation

After flash the board enumerates as `2fe3:0001` "acm-nrf54lm20dk".

```sh
lsusb | grep 2fe3
# Bus 001 Device 096: ID 2fe3:0001 NordicSemiconductor acm-nrf54lm20dk

tools/acm-stability-test.py /dev/ttyACM? --duration 30
# RESULT: PASS
```

If step 1 shows no diff, apply the patch (pillar 2) and rebuild — that is the
most common reason a freshly-upgraded SDK goes silent.
