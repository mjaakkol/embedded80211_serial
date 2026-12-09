# 01 — sysbuild (TF-M) image overflows the NS RAM/FLASH regions

Status: needs-triage
Type: bug
Severity: High

## Problem

`west build -d nrf7002dk/build -s nrf7002dk -b nrf7002dk/nrf5340/cpuapp/ns
--sysbuild` (the configuration recorded in `nrf7002dk/build/build_info.yml`)
fails to link on the current tree (verified 2026-12-09, NCS v3.4.3, with a
clean `git stash` of all local modifications — the overflow is baseline):

```
region `FLASH' overflowed by 280 bytes
region `RAM' overflowed by 62052 bytes   (section `noinit')
```

The `noinit` overflow matches the system heap pools:
`CONFIG_HEAP_MEM_POOL_SIZE=32000` (`nrf7002dk/prj.conf:53`) plus
`CONFIG_HEAP_MEM_POOL_ADD_SIZE_HOSTAP=30000` (hostap module, added on top per
the prj.conf comment) plus smaller add-ends ≈ 66 KiB — more than the
TF-M **non-secure** RAM slice of `nrf5340/cpuapp/ns` can hold.

## Context

- The firmware currently on the nRF7002 DK is a **no-TFM** build (see
  `.scratch/SESSION-HANDOFF-2026-12-08.md`: "Do NOT reflash the device
  (no-TFM firmware; build artifacts are lost …)"). A no-TFM `cpuapp` build
  gets the full RAM and presumably links; the repo's sysbuild/TF-M
  configuration does not.
- Consequence: the repo cannot currently produce a flashable image for the
  board as configured, which blocks deploying fixes that need a reflash
  (e.g. ADR 0011 USB TX flow control).
- No build artifacts exist in `nrf7002dk/build/` from a prior successful
  image build (consistent with "artifacts are lost").

## Options (needs a product decision)

1. Re-introduce a no-TFM build path (matches the firmware currently in the
   field; loses TF-M isolation).
2. Shrink the NS image: drop the hostap heap add-end (AP mode is unimplemented
   in the nrf70 driver per cli_test README), reduce `HEAP_MEM_POOL_SIZE`,
   and/or re-tune the TF-M RAM partitioning.
3. Pin the build to the NCS/toolchain version that produced the fielded image
   and record it in `docs/usb-baseline.md`.

## Verification

Reproduce: `source ~/ncs/env.sh && west build -d nrf7002dk/build -s nrf7002dk
-b nrf7002dk/nrf5340/cpuapp/ns --sysbuild` → link errors above.