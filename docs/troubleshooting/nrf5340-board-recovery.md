# nRF5340 Board Freeze / Lock — Diagnosis & Recovery

**Applies to:** nRF7002 DK (nRF5340 app core + nRF70), onboard J-Link (SN `1050793521`).
**Last verified:** 2026-11-30 — recovered a locked board, re-flashed `usb_acm_test`,
USB enumerated (`2fe3:0001`), 300 s ACM stability test PASS.

> **Working-setup reference:** [`../usb-baseline.md`](../usb-baseline.md) is the
> known-good USB configuration (NCS version, required SDK patch, working J-Link
> SN, flash procedure). If USB is silent but the board *does* enumerate, check
> the baseline's "five pillars" before assuming a board lock.

## TL;DR — symptom → cause

Board **stops enumerating USB** (no `2fe3`), the CPU is **alive** (SWD reaches a
running core), the firmware **panics at boot** (parked in `arch_system_halt`), and
flash reads look **corrupted/shifted** → the board is **APPROTECT-locked**.

A reset re-locks both cores. Flashing to locked cores writes a **corrupted image**,
which then panics at boot. **Recover with a per-core CTRL-AP ERASEALL, then
reprogram.** Do NOT keep re-flashing — that is what created the bad state.

## Symptoms (observed together)

| Symptom | Observation |
|---------|-------------|
| USB gone | `2fe3:0001` absent from `lsusb`; no new `/dev/ttyACM*` |
| CPU alive | J-Link SWD connects; core halts; RAM readable; `CycleCnt` advancing |
| Boot panic | PC parked in `arch_system_halt` (`zephyr/kernel/fatal.c:30`); `CFSR`=0, `HFSR`=0x40000000 (FORCED bit) |
| RTT dead | RTT control block (VA `0x20000000`) all zeros — firmware never reached RTT init |
| Peripherals unreadable | `CLOCK` (0x40005000), `USBD` (0x40036000), `usbreg` (0x40037000) → `Could not read memory` |
| Flash corrupted | Flash readback is **shifted** vs the ELF (e.g. board word at `X+8` == ELF word at `X`); not a byte match |
| UICR erased | UICR @ `0x000F0000` reads all `0xFFFFFFFF` (locked cores give erased/unreliable reads) |

> The "peripherals unreadable" + "UICR all 0xFF" pair is the fastest tell: a healthy
> running board reads those fine. It means the cores are locked, not that the HW is
> dead. **Do not conclude a dead VBUS/cable from these symptoms.**

## Root cause

The nRF5340 uses **APPROTECT** (Access Port Protection): after any power-on,
brown-out, watchdog, or pin reset, **both cores** (app + network) lock against the
debugger until an **ERASEALL via the CTRL-AP** is performed (or unlock-firmware runs
`system_nrf53_approtect.h`). This is true even on a blank chip.

**Failure mode that creates the bad state:** a flash command file that issues `r`
(reset) *between* `connect` and `loadfile` re-locks the cores mid-flash. The image is
then written to locked cores → shifted/corrupted flash → firmware HardFaults/panics at
boot → USB never comes up. Subsequent re-flashes repeat the same mistake.

Reference: Nordic blog *"Allowing debugger access to nRF5340"*
(devzone.nordicsemi.com). `nrfjprog --recover -f nrf53 --coprocessor <application|network>`
automates the ERASEALL; the manual J-Link procedure below is equivalent (use it when
`nrfjprog` is unavailable — only the Windows DLL ships in the NCS toolchain).

## Diagnosis (confirm before recovering)

```bash
JL=/home/mikko/local/jlink/JLink_Linux_V982_x86_64/JLinkExe
SN=1050793521
```

1. **PC + fault state** — is it parked in the fatal handler?
   ```
   si SWD / speed 4000 / connect / device NRF5340_XXAA_APP / h
   mem32 0xE000ED28 1   # CFSR (expect 0)
   mem32 0xE000ED2C 1   # HFSR (expect 0x40000000 = FORCED)
   go / exit
   ```
   `PC = 0x...` in the halt banner → `addr2line -e <ELF> -f -C <pc>`; `arch_system_halt`
   confirms a boot panic.
2. **Flash integrity** — read a known code address and compare to the ELF
   (`file_offset = 0x120 + VA` for the first LOAD segment). A shift = locked-core flash.
3. **UICR** — `mem32 0x000F0000 8`; all `0xFFFFFFFF` = locked/erased reads.

## Recovery (per-core ERASEALL, then reprogram)

Do the cores **separately**: app core first, then net core. Each ERASEALL must be
polled to completion before moving on.

### 1. Recover app core (APSEL=0)
```
SWDSelect
SWDWriteDP 1 0x50000000        # power up debug (CSYSPWRUPREQ|CDBGPWRUPREQ)
SWDWriteDP 2 0x020000F0        # select app-core CTRL-AP, addr IDR
SWDReadAP 3                    # (stale)
SWDReadAP 3                    # expect 0x12880000 (Nordic CTRL-AP IDR)
SWDWriteDP 2 0x02000000        # select app-core CTRL-AP, addr ERASEALL (reg 1)
SWDWriteAP 1 1                 # trigger ERASEALL
# poll until 0:
SWDReadAP 2                    # ERASEALLSTATUS; 1=busy, 0=done
```

### 2. Recover net core (APSEL=1)
```
SWDSelect
SWDWriteDP 1 0x50000000
SWDWriteDP 2 0x03000000        # select net-core CTRL-AP, addr ERASEALL (reg 1)
SWDWriteAP 1 1                 # trigger ERASEALL
SWDReadAP 2                    # poll until 0
```

> `SWDReadAP` returns stale data on the first call — always read twice. The erase runs
> in hardware and continues across J-Link sessions (no reset), so polling in a loop of
> short `JLinkExe` invocations is safe.

### 3. Erase + reprogram (unlocked cores)
```
si SWD
device NRF5340_XXAA_APP
speed 4000
connect
loadfile <path/to/zephyr.hex>   # erases target sectors, programs, verifies
r
g
exit
```
`loadfile` reports `Program & Verify` + `O.K.` on success.

### 4. Verify
- Read back a code address; must now **byte-match** the ELF (no shift).
- `lsusb | grep 2fe3` → `2fe3:0001 NordicSemiconductor My Zephyr CDC-ACM Device`.
- Find the port (VID `2fe3`, **not** the J-Link's `1366`):
  ```bash
  for d in /sys/bus/usb/devices/*/; do
    [ "$(cat $d/idVendor 2>/dev/null)" = "2fe3" ] && echo "USB: $d"
  done
  ```
  The matching `/dev/ttyACM*` is the newest node; confirm with an echo round-trip
  (`tools/acm-stability-test.py` warm-up does this).

## Prevention

- **Never put `r` (reset) between `connect` and `loadfile`** in a flash command file.
  The `r`+`g` at the *end* (to run the new firmware) is fine — the freshly programmed
  NCS firmware re-unlocks the cores on boot via `system_nrf53_approtect.h`.
- If a flash looks wrong (shifted readback, boot panic, USB gone), **stop re-flashing**
  and run the per-core ERASEALL recover first.
- A J-Link reset alone does not clear the lock; only the CTRL-AP ERASEALL (or
  `nrfjprog --recover`) does.

## Environment

- JLinkExe: `/home/mikko/local/jlink/JLink_Linux_V982_x86_64/JLinkExe`
- Onboard probe SN: `1050793521` (a second probe `852000646` may also be attached —
  use the onboard one).
- **Always pipe empty stdin:** `echo "" | JLinkExe -SelectEmuBySN $SN -CommandFile <f>`.
- `usb_acm_test` is a non-TFM, non-secure build (`nrf7002dk/nrf5340/cpuapp`); flash
  `zephyr.hex`, not `tfm_merged.hex`.
