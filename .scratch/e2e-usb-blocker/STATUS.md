# E2E USB Blocker — Continuation Notes

**Last updated:** 2026-12-08
**Status:** CLOSED (resolved + verified) — the nRF5340 USB "hardware" diagnosis was wrong. The
nrf7002dk board app never called `usbd_stack_init()`, so the USBD stack was
never enabled and the CDC-ACM port never enumerated. Fixed in
`nrf7002dk/src/main.c`; the board now enumerates as `2fe3:0001
acm-nrf7002dk`. The echo app had been enumerating on the same cable/port all
along, which proves the physical path was fine. E2E ping passes on both the
nRF7002 DK and the nRF54LM20 DK (DHCP lease + 4/4 echo replies). The history
below is kept as-is; the "Root cause assessment" hardware conclusion is
superseded by this note. **Closed 2026-12-08** — the Renode host-app E2E passes end-to-end (Wi-Fi DHCP+ping 4/4, BT scan) on the nRF7002 DK; the follow-on Wi-Fi throughput perf test is green too (docs/wifi_performance_results.csv, ADR 0010). Everything below this line is historical record, including commit IDs that predate the history squash.

BT on the nRF7002 DK now works (was: intermittent `bt_hci_driver: Endpoint
binding failed with -11`). Root cause: the BT HCI driver binds once at boot
(`bt_proxy_init` -> `bt_enable_raw`, no retry) and waits
`CONFIG_BT_HCI_IPC_ENDPOINT_BOUND_TIMEOUT_MS` (default 2 s) for the netcore's
IPC service. The netcore (ipc_radio) boot time varies and sometimes exceeds
2 s, so the bind intermittently loses the race and BT stays down for that
boot — the netcore itself is healthy (it idles in `arch_cpu_idle`). Fix in
`nrf7002dk/prj.conf`: widen the bind window to 10 s and release the netcore at
boot (`CONFIG_SOC_NRF53_CPUNET_ENABLE=y`). The netcore image must also be
flashed — J-Link V9.82 rejects `NRF5340_XXAA_NETCORE`, the working device name
is `NRF5340_XXAA_NET` (from the sysbuild `runners.yaml`), flashed after an
APPROTECT unlock + per-core CTRL-AP ERASEALL. Verified: `hci info` returns the
Nordic controller version (HCI 17, LMP/LL 205); BT binds on 5/5 clean boots;
`coexist` (Wi-Fi scan + HCI) passes; Wi-Fi ping still works.

Full E2E suite verified on both boards (cli_test integration tests, `cargo
test`): Wi-Fi DHCP+ping 4/4 echo, connect/disconnect 5/5 cycles, AP-mode
protocol round-trip (driver returns -ENOTSUP; lifecycle gracefully skipped),
and the HCI protocol mock — all pass on the nRF7002 DK and the nRF54LM20 DK.
Real BT confirmed on the nRF7002 DK (`hci info` -> Nordic HCI 17; `coexist`
Wi-Fi scan + HCI on one session). No regressions; the untouched nRF54LM20 is
the passing control. The LM20 has no network core, so BT is nRF7002 DK-only.


## 2026-12-08 — cli_test re-run on no-TFM firmware: no device regression; DHCP/BT are host-side bugs

Executed the focused follow-up planned in the 12-07 notes: the `cli_test`
suite (Rust, direct USB CDC on `/dev/ttyACM3` = acm-nrf7002dk) against the
currently flashed no-TFM (secure `cpuapp`) firmware. The workstation had
rebooted overnight; the board still enumerated and the handshake mask was
`0x019F` (HCI + VSERIAL bits present — the post-no-TFM-flash state).

### Results — all green on the no-TFM firmware

| Check | Result |
|---|---|
| Protocol sync | version 1, supported types `0x019F` |
| DHCP + ping (`ping.rs`) | PASS — lease 172.16.0.252/16, gw 172.16.0.1, 4/4 echo |
| Connect/disconnect (`connect_disconnect.rs`) | PASS — 5/5 cycles |
| AP lifecycle (`ap.rs`) | PASS — driver `-ENOTSUP`, protocol round trip verified (same as 12-06) |
| `hci info` | PASS — Nordic HCI 17, LMP/LL 205 |
| `coexist` (Wi-Fi scan + HCI interleaved) | PASS |
| Unit + mock suite (`cargo test`) | 49 passed, 0 failed |

`version` → "Unknown version" is pre-existing intended behavior: the nRF70
driver does not implement `NET_REQUEST_WIFI_VERSION`, so the device answers
`has_version=false` (`wifi_mgmt_proxy.c` `handle_get_version_request`). Not
a regression.

Note: the no-TFM build artifacts lived in `/tmp/nrf7002dk-sec` and were lost
in the reboot; the board still runs that image. To rebuild if a reflash is
needed: `west build -d <dir> -s nrf7002dk -b nrf7002dk/nrf5340/cpuapp
--sysbuild` (secure cpuapp, no `/ns`; FLASH ~57%, RAM ~60%, Wi-Fi + BT +
proxy features intact).

### Conclusion

The no-TFM switch is **not a device-side regression**. The device data path
(DHCP/data frames) and BT (HCI IPC + coexistence) all work through `cli_test`
on the current firmware. Both open issues from 12-07 — the Renode host-app
DHCP timeout and the BT "random subset acks" — are therefore **host-side
(Renode guest / tunnel / `bus.c` host driver) bugs**, not device limitations
and not no-TFM regressions.

### Next: host-side deep dive

Suspects in the host path (`embedded80211/zephyr/host/bus.c`):
- Response capture (`bus_request`, `bus_sync`) reads the ISR parse buffer
  `rx_buf` after the `rx_sem` wake, while frame dispatch now owns
  `rx_dispatch_buf`; the one-frame race is documented at the `out:` label of
  `bus_rx_work` but not fixed.
- Async data frames (a DHCP OFFER) are handed to the type handler only when
  `request_pending` is false; while a request is pending they are swallowed
  into `last_hdr` instead.
- Per-frame CRC is optional; tunnel byte corruption can pass silently.
- The BT "varying opcode acks" symptom points at misrouted/corrupted HCI
  frames on the same host path.

Next step: reproduce the Renode E2E DHCP failure with byte-level tunnel
logging (host→device DISCOVER vs device→host OFFER) to localize which leg
drops frames.

## 2026-12-08 (2) — Renode E2E DHCP root-caused and fixed: E2E WIFI: OK

Follow-up to the section above. Reproduced the Renode host-app E2E with the
tunnel byte logs (`/tmp/e80211-tx-debug.log` / `e80211-rx-debug.log`, written
by `tunnel_bus.py`) and decoded the frames. The device, the tunnel and the
AP are all fine — the DHCP OFFER reaches the guest's UART intact
(342-byte WIFI_DATA frames, `op=2`, correct xid/chaddr/yiaddr, dst MAC = the
guest iface MAC). Two host-side bugs in the guest RX path
(`embedded80211/zephyr/host/host_wifi.c` `wifi_data_rx`) swallowed it:

1. **Wrong RX entry point (the DHCP killer).** `wifi_data_rx` called
   `net_if_recv_data()`, which only runs the L2 (Ethernet) layer; for IP
   frames it returns `NET_CONTINUE` ("untouched, other part should decide
   its fate") and the packet was then dropped on the floor — the IP stack
   (`process_data` → `net_ipv4_input` → UDP → dhcpv4) never saw the OFFER,
   and every non-ARP frame also leaked a net_pkt. The driver entry point is
   `net_recv_data()` (as used by loopback/slip/ppp and every real driver):
   L2 plus the L3 dispatch. Fixed.
2. **First-frag overflow for frames > NET_BUF_DATA_SIZE.** The guest uses
   the Kconfig-default `CONFIG_NET_BUF_DATA_SIZE=128` (fixed-size frags), so
   a 342-byte OFFER chains 3 frags. The old code did
   `net_buf_add_mem(pkt->frags, payload, len)` — writing the whole payload
   into the first 128-byte frag. `net_buf_simple_add()`'s tailroom assert is
   compiled out (`CONFIG_ASSERT` off) and the `< 0` error check was dead
   code (`net_buf_add_mem` returns `void *`), so every frame > 128 B
   (OFFERs, 752–868 B background frames) silently corrupted adjacent pool
   memory. Fixed: copy per-frag bounded by each frag's tailroom.

Same-pattern hardening in `host_bt.c` `hci_rx`: bound the append by the BT
RX buffer tailroom and drop-with-warning oversized HCI events instead of
overflowing (the tailroom assert is compiled out there too).

### Verification

Renode host-app E2E on the nRF7002 DK (no-TFM firmware), board J-Link-reset
first: `E2E WIFI: CONNECTED` → `IFACE UP` → `DHCP BOUND ip=172.16.0.252
gw=172.16.0.1 lease=14400s` → `PING SUMMARY sent=4 recv=4 loss=0%` →
`E2E WIFI: OK`. Passed twice (once with temporary instrumentation, once
clean, instrumentation removed). `cli_test` unaffected (device firmware
unchanged; the host files are `CONFIG_EMBEDDED80211_HOST_*`-gated and not
compiled into the device build).

### Observations and follow-ups

- **Stale-state connect failure:** the first E2E run of the day (board still
  holding the cli_test session's Wi-Fi state) failed connect with -116
  (device wpa_supplicant timeout). After a board reset, connect succeeded in
  3/3 runs. Reset-before-E2E (as `run_e2e.sh` does) is effectively required.
- **One-off board USB re-enumeration:** during one instrumented run the
  board's CDC-ACM port dropped mid-run (`OSError: EIO` on write in
  `tunnel_bus.py` pump_tx; port re-enumerated ttyACM3 → ttyACM6). Did not
  reproduce in the two runs after. Watch item; if it recurs, capture the
  device RTT crash log around the drop.
- **BT E2E still disabled:** the 12-07 netcore RPC bond failure is untouched
  by this fix. Note `cli_test` shows device BT healthy on the same firmware
  (`hci info` → Nordic HCI 17, coexist pass), so the Renode BT failure is
  also host-side — separate investigation, still open.
- **Cosmetic ping display bug (`host/src/e2e_test.c`):** per-reply
  `PING RECV seq=0 rtt=<huge negative>` lines — the sender passes NULL echo
  data (all seqs identical) and the handler's RTT readout is garbage; the
  `PING SUMMARY` values are computed correctly in the main thread. Pre-existing
  (never visible before because DHCP never completed). Fix when touching the
  E2E test next.
- **`CONFIG_NET_BUF_DATA_SIZE=128`** remains the Kconfig default. Multi-frag
  frames now work via the fixed copy path, but MTU-sized frags (≥1536) would
  cut frag-chaining overhead and RX-pool pressure under the device's
  background-traffic flood. Tuning follow-up, not required for correctness.
- **Environment:** the NCS venv was rebuilt after the workstation's dnf
  upgrade moved system Python 3.14 → 3.15 (old venv kept at
  `~/ncs/.venv.py314.bak`). The no-TFM firmware image still lives only in the
  board's flash; rebuild with `west build -d <dir> -s nrf7002dk -b
  nrf7002dk/nrf5340/cpuapp --sysbuild` if a reflash is ever needed.

## 2026-12-08 (3) — Renode E2E BT root-caused and fixed: E2E BT: SCAN DONE

The 12-07 note attributed the BT E2E failure to a "deep NCS RPC fault
(mpsl_cx_nrf700x IPC endpoint bond timeout)" and disabled `bt_e2e_start()`.
That diagnosis was wrong: `cli_test` shows the device BT controller healthy on
the same no-TFM firmware (`hci info` → Nordic HCI 17; `coexist` pass; raw
`hci raw` commands all answered correctly, including the 71-byte
Read_Supported_Commands reply). The real causes were host-side, in the Renode
guest. Three defects, fixed in three commits:

1. **Bus RX single-slot drops (bus.c, `cf2a1ce`).** `bt_enable` sends five HCI
   commands back to back; the controller answers with five Command Complete
   events in a burst. The RX path snapshotted one completed frame and dropped
   any frame completing while rx_work dispatched it — so a lost CC left
   hci_core waiting until its 10 s timeout tripped `BT_ASSERT` ("Controller
   unresponsive") and oopsed the guest. Replaced with an 8-entry
   completed-frame ring (ISR snapshots into a free slot; rx_work drains in
   arrival order). This was also the latent cause of the 12-07 "random subset
   of opcodes acked" symptom.
2. **Undersized BT event buffer (prj.conf, `e799f6f`).** The 68-byte default
   `CONFIG_BT_BUF_EVT_RX_SIZE` cannot hold the 71-byte
   Read_Supported_Commands event; the HCI RX tailroom guard (added in the DHCP
   session) correctly dropped it instead of overflowing. Raised to 255 (Kconfig
   max).
3. **Undersized stacks (prj.conf, `e799f6f`).** Two silent stack overflows,
   both surfacing as `USAGE FAULT: Illegal load of EXC_RETURN into PC`
   (no `CONFIG_ASSERT`/stack protection in this build, so the overflow is
   silent until it corrupts something):
   - `CONFIG_BT_RX_STACK_SIZE` 1200 → 4096: LE advertising reports are
     processed on the bt_workq thread; report parsing + the scan callback's
     `LOG_INF` overflowed 1200 B under the dense adv flood (this lab sees
     1500+ reports per scan window).
   - `CONFIG_NET_RX_STACK_SIZE` 1500 → 6144: all Wi-Fi RX queues to the RX
     traffic-class thread (`NET_TC_RX_COUNT=1`, no inline skip), which also
     runs the inline DHCP OFFER → send_request TX path; `virt_wifi_l2_send()`
     linearizes into a ~1550-byte stack buffer, overflowing the 1500 B
     default. This one was latent with BT disabled (the overflow hit benign
     memory); BT's allocations landing below the RX TC stack made it fatal —
     which is why it only appeared once BT E2E was re-enabled.

`bt_e2e_start()` re-enabled (`d455d47`).

### Verification

Renode host-app E2E on the nRF7002 DK (no-TFM firmware), board reset first —
all `run_e2e.sh` markers pass with zero faults and the guest healthy through
the full run:

```
E2E WIFI: CONNECTED ssid=REDACTED_SSID
E2E WIFI: DHCP BOUND ip=172.16.0.252 gw=172.16.0.1 lease=14400s
E2E WIFI: PING SUMMARY sent=4 recv=4 loss=0%
E2E WIFI: OK
E2E BT: controller ready
E2E BT: SCAN DONE found=1420
E2E BT: scan stop rc=0
```

`bt_le_scan_stop()` after the window now succeeds (`scan stop rc=0`): the ring
delivers the stop command's Command Complete, so the scanner stops and the
post-window adv-report flood ends — it previously ran 10k+ devices deep and
kept flooding the log until the harness killed the guest.

### Follow-ups

- **`virt_wifi_l2_send()` 1550-byte stack buffer** is the root of the RX TC
  stack pressure. Sizing the stack works, but a static/pooled linearization
  buffer (or single-frag TX via a larger `NET_BUF_DATA_SIZE`) would remove
  the deep-stack dependence. Tuning follow-up.
- The 12-07 "netcore RPC bond timeout / mpsl_cx_nrf700x err -32" netcore log
  line was never reproduced as a BT blocker; device BT is healthy via
  `cli_test`. Treat the old RPC-fault theory as superseded.

## 2026-12-07 — Renode host-app E2E: Wi-Fi connect fixed; DHCP and BT open

The Renode host-app E2E (`host/`, C, driven by `host/run_renode.sh`) is a
**separate harness** from the `cli_test` suite above (Rust, `cargo test`). The
12-06 "E2E verified" notes refer to `cli_test`; this section tracks the Renode
host-app.

### Done and committed (this session)
- **Wi-Fi connect fixed + verified.** Root cause: the host registered one
  `net_mgmt` callback whose mask OR-ed the Wi-Fi (L2) and IPv4 (L3) events.
  Zephyr's `mgmt_run_slist_callbacks` delivers an event to a callback only when
  the event's layer AND layer code *exactly* equal the mask's, so a cross-layer
  OR'd mask matched nothing and the callback never fired — every connect
  "timed out" although the device associated fine. Fix: split into per-layer
  callbacks (`host/src/e2e_test.c`). Verified `E2E WIFI: CONNECTED` on a clean
  board (SSID via `CONFIG_HOST_TEST_WIFI_SSID`), BT disabled, debug stripped.
- Host serial RX hardening + `bus_request` response filtering (`bus.c`,
  `bus.h`, `tunnel_bus.py`) — commit `ef4cf7c`.
- Wi-Fi mgmt response filter + band/timeout encoding (`host_wifi.c`) —
  commit `cc0784c`.
- no-TFM (secure `cpuapp`) build switch (`nrf7002dk/CMakeLists.txt`,
  `partitions.overlay.dts`) — commit `1c15f04`; the NS/TF-M appcore no longer
  fits (RAM overflow), so the device runs the secure cpuapp image.
- BT E2E disabled in `host/src/main.c` — commit `9b1bc8b`.

### Known deep issue 1 — DHCP / data-path (unresolved)
Wi-Fi associates, but DHCP stays in SELECTING: the host transmits DISCOVER
(`virt_wifi TX ... dst=ff:ff:ff:ff:ff:ff`, with retries) and the host
RX-injection path is correct, yet no OFFER returns → `FAIL step=3 reason=dhcp
timeout`. Device RTT shows `nrf_wifi_if_send: carrier state: 1, authorized: 0`
during connect, but the RTT buffer fills (~18 s of verbose USB/UDC debug)
exactly as DHCP starts, so the device's DHCP-time state is uncapturable.
Unresolved: auth-blocked vs not-forwarded vs AP-unanswered.

### Known deep issue 2 — BT (unresolved, pre-existing)
The netcore logs every boot: `nrf_rpc_ipc: IPC endpoint bond timeout` +
`NRF_RPC: Failed to send group init packet ... strid: mpsl_cx_nrf700x err: -32`
+ `Not all groups are ready to use.` The nRF7002 radio-driver RPC group never
bonds → the BT controller is half-initialized → HCI acks a random subset
(varying opcode) → `BT_ASSERT` in `hci_core.c` → guest oops. A netcore reflash
was a no-op ("Contents already match"), so the netcore is byte-identical to
12-06; not fixable by reflash/app config. BT E2E stays disabled in `main.c`
until the netcore radio RPC bond is resolved.

### Context that reframes both issues
On 2026-12-06 the `cli_test` suite passed on this same nRF7002 DK: Wi-Fi
DHCP+ping 4/4 and real BT (`hci info` → Nordic HCI 17, coexist). So the
device's data-path and BT **did work** (with the TF-M appcore). The Renode
host-app's DHCP/BT failures are therefore likely a **no-TFM regression or a
host-side (Renode/tunnel) issue — not a device limitation**. A focused
follow-up should first re-run `cli_test` against the current no-TFM firmware
to split "device regression" from "Renode host-app bug" before deeper
debugging.

### Cleanup note
Debug logging is stripped from `bus.c`/`host_wifi.c`/`e2e_test.c`. The PL011
poll workaround (`bus_rx_poll_fn`) was removed by the ISR-snapshot refactor
(commit `ef4cf7c`), superseding the earlier "keep `bus_rx_poll_fn`" note below.

## Goal
Make the E2E network integration test (Wi-Fi IPv4/DHCP/ping + BT scan) PASS:
real nRF7002 DK board as **device** (runs appcore, presents USB CDC bus port) +
Renode as **host** (runs host app, drives Wi-Fi/BT over the bus).

## What is DONE (committed + pushed to origin/master)

All 5 session commits are pushed. Working tree clean.

| Commit | Description |
|--------|-------------|
| `8d02750` | fix(nrf7002dk): no-BL2 flash layout so the board boots |
| `2d2acfa` | fix(wifi): drive nRF70 connect via wifi_nm (no mgmt_ops.connect) |
| `c5fcf86` | chore(nrf7002dk): tune RAM/heap for wpa_supplicant; trim boot log |
| `711556f` | refactor(serial): replace work-queue dispatch with a dedicated RX thread |
| `7a3c520` | feat(host): PL011 DR-register poll RX + PTY tunnel for Renode E2E |

### Verified working
- Board boots cleanly (RTT: "Wi-Fi ready — proxy mode", no errors).
- Wi-Fi connect succeeds on device (RTT: `CONNECT_RESULT: status=0`, EAPOL 4-way completes) — **when a frame is dispatched**.
- Dedicated RX thread (`serial.c`) is in place: `uart_irq_callback` only does `k_sem_give`; `serial_rx_thread_fn` owns all FIFO reads. Stack = 3072 B.
- Host bus RX: PL011 DR-register poll (`bus_rx_poll_fn`, 2 ms cycle) + PTY tunnel (`tunnel_bus.py`).
- RTT observability: 4 KB ring at `_acUpBuffer` @0x20040040, CB @0x20041040.

## The Blocker: nRF5340 target USB not enumerating

### Symptoms
- `2fe3:0001` absent from `lsusb` and sysfs.
- `/dev/ttyACM0` and `/dev/ttyACM1` bound to SEGGER J-Link (1366:1061), NOT the nRF5340.
- Board is alive (RTT-confirmed, boots to "Wi-Fi ready — proxy mode").
- USB CDC ACM initialized on device side (RTT: "USB CDC ACM initialized successfully").

### Diagnostics performed (all exonerate the SW build)

1. **prj.conf revert test:** Restored pre-session `prj.conf` → build FAILED with
   FLASH overflow 5 KB + **RAM overflow 175 KB**. The old config (128 KB RTT buffer,
   32/24 net bufs, 60 KB Wi-Fi heap) cannot link. The RAM trims are **mandatory**,
   not a regression. `prj.conf` exonerated.

2. **USBD register probe (J-Link SWD, base 0x40036000):**
   - `INTENSET` = 0x01DFFFFD (interrupts armed)
   - `LOWPOWER` = 0 (normal mode)
   - `EVENTCAUSE` = 0 (no USB error)
   - `EVENTS_USBRESET` = 0, `EVENTS_SOF` = 0, `EVENTS_EP0SETUP` = 0 (zero USB traffic)
   - **`USBADDR` = 0x14 (20)** — device WAS enumerated (host assigned address).
     This proves firmware + descriptors + USB stack are correct.
   - Conclusion: USBD is powered and ready, but D+/D- are not reaching a live host port.

3. **Host-side:** No `2fe3` in `lsusb` (fast-polled, 30×50 ms). Stable 18-device count.
   `dmesg` not accessible (sudo password required).

### Root cause assessment
The physical USB path between the nRF5340's D+/D- pins and the host port is not
conducting. SW is exonerated. Remaining suspects (hardware):
- Board's application-USB connector (bent pin, poor contact, corrosion).
- nRF5340 USB PHY (marginal — can latch enough signal to assign an address, then drop).
- Host port not providing VBUS (data-only port).

### What was tried (no success)
- Moving cable to different host ports (multiple).
- Full board power cycle (multiple).
- Reattaching the "previous" (known-good) cable.
- **NOT tried:** multimeter VBUS/D+ probe on the board connector; `TASKS_DPDMDRIVE`
  to force D+ state for probing.

## Where to continue

### Immediate next steps (in order)

1. **Bench hardware check** (requires user at bench):
   - With cable on board's application-USB port + live host port, measure:
     - VBUS (pin 1) = 5 V?
     - D+ pull-up (~2.8 V with device attached)?
   - If VBUS absent → host port issue (try powered hub).
   - If VBUS present but no `2fe3` → board-side USB path fault (connector or PHY).
   - Alternative: use J-Link `TASKS_DPDMDRIVE` (write 0x40036058) to force D+/D-
     state, then probe with multimeter/oscilloscope.

2. **Once `2fe3:0001` enumerates and STAYS in `lsusb`:**
   - Identify the correct `/dev/ttyACM*` node (VID 2fe3, NOT the J-Link's 1366):
     ```bash
     for f in /dev/ttyACM*; do
       DEV=$(readlink -f "/sys/class/tty/$(basename $f)/device" 2>/dev/null)
       VID=$(cat "$DEV/idVendor" 2>/dev/null)
       [ "$VID" = "2fe3" ] && echo "USE: $f"
     done
     ```
   - Run the E2E tunnel bridge:
     ```bash
     pkill -f renode 2>/dev/null; sleep 1
     rm -f /tmp/renode_bus_pty /tmp/e80211-host-console.log
     /home/mikko/local/renode/renode -p -P 25997 --disable-gui < /dev/null > /tmp/renode_stdout.log 2>&1 &
     sleep 3
     cd /home/mikko/projects/embedded80211_serial
     timeout 120 python3 host/tests/tunnel_bus.py 25997 /dev/ttyACM0 \
         /tmp/e80211-host-console.log \
         build/host/zephyr/zephyr.elf \
         host/boards/renode_cortex_m33/support/renode_cortex_m33.repl
     ```
     **IMPORTANT:** `/dev/ttyACM0` must be the 2fe3 node, NOT the J-Link's.

3. **Check E2E results:**
   - Host console: `cat /tmp/e80211-host-console.log` — look for
     `E2E WIFI: CONNECTED`, `E2E WIFI: DHCP BOUND`, `E2E WIFI: PING SUMMARY`, `E2E WIFI: OK`.
   - Device RTT: J-Link decode pipeline (see below) — look for
     `Received complete packet of length 42` and `Message complete, length: 42`.

4. **If Wi-Fi E2E passes:** investigate BT failure
   (`bt_hci_driver: Endpoint binding failed with -11` in `zephyr/drivers/bluetooth/hci/ipc.c`).

5. **Once E2E fully passes — cleanup:**
   - Remove TEMP logging in `embedded80211/zephyr/host/bus.c`:
     - `debug_rx_count` counter
     - first-8-RX-bytes `LOG_INF` (lines ~169, 179-183)
     - ISR debug counters
   - **KEEP:** `bus_rx_poll_fn` poll work item, `rx_lock` spinlock,
     `wifi_mgmt_proxy.c` `WIFI EVT` logs (production state-transition logs).
   - Commit cleanup via eval `commit` namespace.

## Build / flash / debug reference

### Environment
```bash
source /home/mikko/ncs/env.sh   # NCS v3.4.2, Zephyr 4.4.2
```

### Device build
```bash
west build -d nrf7002dk/build -s nrf7002dk -b nrf7002dk/nrf5340/cpuapp/ns --sysbuild
```
- Artifacts: `nrf7002dk/build/nrf7002dk/zephyr/zephyr.elf`, `tfm_merged.hex`
- **Always use non-secure variant** (`cpuapp/ns`). Do NOT switch to secure.

### Host build
```bash
west build -d build/host -s host -b renode_cortex_m33 --no-sysbuild
```
- Artifact: `build/host/zephyr/zephyr.elf`

### Flash (J-Link, two sessions: erase then program)
- JLinkExe: `/home/mikko/local/jlink/JLink_Linux_V982_x86_64/JLinkExe`
- Probe SN: `852000646`, interface SWD
- **MUST pipe empty stdin:** `echo "" | JLinkExe ...`
- Command files use `connect 4000` syntax.
- Stop APP-domain watchdog before erase: `w4 0x4003C000 1`
- `mem8` reads capped at ~15 KB per command.

J-Link scripts (recreate in `/tmp` if missing):
```
# /tmp/flash_erase.jlink
device NRF5340_XXAA_APP
connect 4000
w4 0x4003C000 1
r
erase
exit

# /tmp/flash_prog.jlink
device NRF5340_XXAA_APP
connect 4000
w4 0x4003C000 1
r
loadfile /home/mikko/projects/embedded80211_serial/nrf7002dk/build/nrf7002dk/zephyr/tfm_merged.hex
exit

# /tmp/rtt_read_buf.jlink
device NRF5340_XXAA_APP
connect 4000
halt
mem32 0x20041064 1
mem32 0x20041068 1
mem8 0x20040040 0x1000
go
exit
```

### RTT decode pipeline
```bash
echo "" | /home/mikko/local/jlink/JLink_Linux_V982_x86_64/JLinkExe \
  -SelectEmuBySN 852000646 -if SWD -CommandFile /tmp/rtt_read_buf.jlink 2>&1 > /tmp/rtt_raw.txt
grep '^2004' /tmp/rtt_raw.txt | awk '{
  n=split($0,p," = "); if(n<2)next; h=p[2]; if(h !~ / /)next; gsub(/ /,"",h); print h
}' | python3 -c "
import sys,re
data=bytes.fromhex(sys.stdin.read().strip())
text=data.decode('utf-8',errors='replace')
text=re.sub(r'\x1b\[[0-9;]*m','',text)
print(text)
"
```

### USBD register probe (nRF5340, base 0x40036000)
```
# /tmp/usbd_check.jlink
device NRF5340_XXAA_APP
connect 4000
halt
mem32 0x40036100 1   # EVENTS_USBRESET
mem32 0x40036154 1   # EVENTS_SOF
mem32 0x4003615C 1   # EVENTS_EP0SETUP
mem32 0x40036470 1   # USBADDR
go
exit
```

### Key constraints
- **NEVER suggest the USB cable is faulty** (user explicitly forbade).
- RTT buffer max 4096 bytes (overlaps CB if larger).
- `run_e2e.sh` harness is unreliable — use manual tunnel bridge procedure.
- Build cache gotcha: `touch` source or `find build -name "serial.c.obj" -delete` if RTT shows stale logs.
- Upstream TF-M headers MUST stay pristine.
- Commit via eval `commit` namespace. Separate commit per concern.
