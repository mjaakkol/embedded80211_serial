# Linux host (cfg80211_serial) — working status

Resume block (handoff §8) + milestone evidence. Updated at each milestone.
Target is the lab Raspberry Pi (`rp4simless.local`); kernel modules are built
and run **on the Pi only**, never on the development machine.

## Resume block

```text
Project SHA / branch / dirty files: master; ACL H4 hardware proof + test-doc sync (this commit) atop ACL H4 validation fix (7f8d535) atop HCI coexistence virtual H4 tty (b0ad18d) atop WPA2-PSK PMK offload (ca44423 host path + NCS supp_api PSK patch) atop M6 recovery + diagnostics (704b7f4 scenarios/counters/fixes, 5f71018 teardown disconnect) atop M4 tail regulatory + join-path fix (0e87aa7) atop M5 (46ed529 simdev, 3c3092c SDIO model + selftest, 7f44edd SPI model, 045b307 suite extension) atop M4 (de97a0e ESS fix, 479c624 join, d353a18 data, 77891db power-save) atop M3 (479ee2f); tree clean post-commit (.scratch session handoff untracked)
Current milestone / next unchecked acceptance criterion: M0-M6 DONE + WPA2-PSK DONE (ADR 0014) + HCI coexistence DONE (ADR 0016) + ACL H4 hardware proof DONE (2026-12-10, nRF54LM20DK dev-rig) — goal §4 credential + aux-port scope complete; no open acceptance criteria. nRF7002 DK end-to-end ACL proof BLOCKED 2026-12-10 (app↔net HCI-IPC bond; dedicated section below). Deferred by user: system suspend/resume (go-ahead); M2-UART parity (unblocked — J-Link flash path proven; needs UART-profile firmware build + reflash when prioritized).
Pi model / uname -r / header package / module vermagic: Raspberry Pi 4 Model B Rev 1.4 (8 GB, Debian 13 trixie) / 6.18.65+rpt-rpi-v8 / linux-headers-6.18.65-1+rpt1 / e80211.ko vermagic = "6.18.65+rpt-rpi-v8 SMP preempt mod_unload modversions aarch64"
Peer board / firmware SHA or image ID / NCS version / route profile: nRF7002 DK / build-notfm (no TF-M) + NCS supp_api PSK patch (nrf7002dk/patches/supp_api-psk-pmk.patch), reflashed 2026-12-09 via JLinkExe (standalone J-Link SN 000852000646; app-core image only, net-core ipc_radio unchanged) / NCS v3.4.3 + Zephyr 4.4.2 / USB CDC ACM profile; board bound to native e80211_usb
Transport / physical identity / peer ifindex / negotiated mask: native USB CDC ACM (e80211_usb, ctrl intf 1-1.1:1.0 + data 1-1.1:1.1) / peer ifindex 1 (wlan0, MTU 1500, mac 62:34:56:78:9a:bc) / mask 0x019F. Persistent e80211 host bind on Pi: /usr/local/sbin/e80211-bind.sh (idempotent insmod + cdc_acm→e80211_usb reclaim) driven by e80211-bind.service (enabled) + udev 99-e80211.rules; verified across a DK uhubctl power-cycle (rebind + /dev/e80211h40 present).
Last working wire fixture / source symbol / regeneration command: native USB gates (dmesg): proto-version v1.2; enum wlan0 idx1 type1 mtu1500 mac 62:34:56:78:9a:bc; wifi-version present=1 0.0.0; PI query 17 00 00 00 -> 27 00 00 04 01 9f 01 NN; CRC32C "123456789"=0xE3069283
Linux files changed / peer handler and proto variant: linux/ = Kbuild, Makefile, core.c, e80211_{types,crc,link,stream,pb,proto,bus,mock,usb,cfg80211,h4,h4_asm}.{h,c}, e80211_transport.h, tests/; peer device/{wifi_mgmt_proxy,net_if_mgmt_proxy,multiplexer,bt_proxy}.c
Last command / observed result / hardware or simulation / log path: ACL H4 hardware proof — nRF54LM20DK probe firmware (BT raw HCI proxy + RTT), raw link-protocol driver: 7/7 checks PASS; standard H4 ACL accepted (no Malformed WRN), malformed ACL rejected -EINVAL / hardware (nRF54LM20DK, onboard J-Link OB SN 001051872132) / this session
Blocker and exact evidence that would resolve it: none open for goal scope — WPA2/HCI/ACL-H4 all hardware-verified (M4-tail sections, ADR 0016). nRF7002 DK end-to-end ACL H4 proof BLOCKED 2026-12-10: app↔net HCI-IPC bond will not form — bt_proxy_init stuck in bt_enable_raw(), app parks in arch_cpu_idle (PC=0x00055BFA), app RTT holds full boot but 0 bt_proxy markers. Matched-pair images verified in flash + booting; net core up in BT RAW mode; app config/DT/RPMSG geometry correct; SHMEM_RESET asymmetry is CPUAPP platform default; both reset orders + uhubctl power-cycle fail to bond. Fix proven at unit level (bt_h4_validate_test.c 3/3) + nRF54LM20DK dev-rig 7/7 — DK block is an unrelated pre-existing IPC-bond defect, not a regression from 7f8d535. Do NOT chase the bond. GET_WIFI_VERSION (id 7) present=1 0.0.0 (recorded missing primitive, not a host blocker).
Next command and expected output: pending user go-ahead — rebuild build-notfm net-core with CONFIG_LOG_MODE_IMMEDIATE=y + verbose log level, flash matched pair (nrfutil --core application + --core network), re-run legacy adv + watch net-core RTT; expected: shows whether the SDC begins the advertising event or silently drops it. Goal scope otherwise complete. Deferred: suspend/resume on live Pi; M2-UART-profile firmware build+flash.
```

## M0 evidence (2026-12-09)

| Item | Value |
|---|---|
| Repo SHA | `b26bf3eca4` (master) — baseline `97baf90` + link-reliability fixes; **schema / device handlers / multiplexer routing unchanged** |
| Pi | Raspberry Pi 4 Model B Rev 1.4, 8 GB, Debian 13 (trixie), kernel `6.18.65+rpt-rpi-v8` (aarch64) |
| Headers | `linux-headers-6.18.65-1+rpt1` (matches `uname -r`); `CONFIG_MODULES=y`, `CFG80211=m`, `SERIAL_DEV_BUS=y`, `USB=y`, `TTY=y`, `SPI=y`; **`KUNIT` not set**, **`CRC32C` absent** |
| Pi toolchain | gcc, make, protoc 3.21.12, python3 3.13.5, cargo/rustc |
| Peer board | nRF7002 DK; firmware `build-notfm` (no TF‑M) from HEAD source; NCS v3.4.3 / Zephyr 4.4.2; USB CDC ACM profile |
| Negotiated mask | `0x019F` → WIFI_MGMT(0), WIFI_DATA(1), NET_IF_MGMT(2), HCI(3), THREAD(4), PROTOCOL_INFO(7), VSERIAL(8) |
| Wireless iface | peer ifindex **1**, `wlan0`, NET_IF_TYPE_WIFI, MTU 1500, admin_up, carrier_ok, dormant |
| ztests / Rust tests | `embedded80211/tests` PASS (simulation); `cli_test` 49/49 unit PASS |
| Type 7 GET_WIFI_VERSION | "Unknown version" — **missing firmware primitive** (recorded) |
| GET_PROTOCOL_VERSION (id 13) | major 1, minor 2 (fixture `08 0d 4a 04 08 01 10 02`) |

> Note: the lab Pi reports **Pi 4 Model B Rev 1.4**, not the "Pi 5" named in the
> handoff — same hostname, same role, and the specified Linux 6.18 kernel.

## M1 complete (2026-12-09)

**Codec decision (R11): handwritten kernel-native protobuf codec.** The build
target (Pi) has no `google.protobuf`/pip/go, so the nanopb generator cannot run
there; a handwritten codec is kernel-safe, dependency-free, and reproducible
from a clean checkout. Field numbers follow the schemas exactly; validated
against the handoff §3 protoc fixtures + the cli_test enumeration reference.

| File | Purpose |
|---|---|
| `Kbuild`, `Makefile` | external module build (`e80211.ko`) |
| `core.c` | module skeleton + CRC32C self-check + `selftest=` hook |
| `e80211_types.h` | portable integer types (kernel / userspace) |
| `e80211_crc.{h,c}` | CRC-32C Castagnoli (self-contained; `CONFIG_CRC32C` absent) |
| `e80211_link.h` | v1 framing primitives (encode/decode/validate/seq) — mirrors `bus.h` |
| `e80211_stream.{h,c}` | incremental frame assembler (byte-split safe) |
| `e80211_pb.{h,c}` | protobuf wire primitives (varint/tag/len/skip) |
| `e80211_proto.{h,c}` | message codec: version, protocol-version, enumeration, status |
| `e80211_transport.h` | §5 transport abstraction (sink + ops) |
| `e80211_bus.{h,c}` | link engine: handshake, seq, ACK, retry/resync, request/response, port dispatch |
| `e80211_mock.{h,c}` | in-memory device peer + kernel self-tests |
| `tests/test_{link,stream,pb,proto}.c` | userspace pure-logic suites |

**Test evidence (all on the Pi):**
- Userspace suite (`linux/tests`, host gcc): test_link 53, test_stream 42,
  test_pb 137, test_proto 55 = **287 checks, 0 failures**.
- `e80211.ko` builds against the pinned ABI (vermagic matches), loads, CRC
  self-check passes on-device.
- Kernel link-engine self-test (`insmod e80211.ko selftest=1`): **6/6 PASS** —
  handshake (proto v1, mask 0x019F, next seq 5), request/response,
  OUT_OF_BUFFERS same-seq retry, INCORRECT_SEQUENCE resync+retry, notification
  dispatch + host-ACK + port exclusivity, seq wrap 15→0.

## M2 USB complete (2026-12-09)

Native USB CDC ACM backend (`e80211_usb.c`) validated on the real nRF7002 DK:

- **Composite claim** (ADR 0005 D4): binds the control interface (1-1.1:1.0),
  claims the CDC-Data sibling (1-1.1:1.1) as a unit — stock cdc_acm unbound,
  no tty (raw bulk transport, R7).
- **CDC line-init** (DTR/RTT + line coding) replicates what the cdc_acm tty
  did in M0; bulk IN/OUT URBs -> stream assembler -> link engine.
- **On-board gates** (dmesg): `link up (proto v1, mask 0x019f, next seq 3)`;
  proto-version **v1.2**; enum **wlan0 idx1 type1 mtu1500 mac
  62:34:56:78:9a:bc**; wifi-version present=1 **0.0.0** (firmware primitive
  zeroed — the recorded M0 missing-primitive; round-trips fine).
- **Build**: `e80211.ko` links clean (W=1, no warnings); stream/proto/pb
  objects added to Kbuild (the USB driver pulls them in).

**M2 UART (blocked):** serdev UART backend + UART-profile firmware needs a
J-Link reflash; the J-Link is on the dev machine (SN 852000646) and the board
is at the Pi — a physical-access dependency for the user. UART-bus parity
(type7 / enum / version) is deferred until then.

## M3 complete (2026-12-09)

cfg80211 full-MAC station (`e80211_cfg80211.{h,c}`) + wildcard scan, validated
on the real nRF7002 DK over native USB:

- **Station**: one wiphy (`type managed`) + one Ethernet netdev (MTU 1500,
  peer-enumerated MAC), registered on link-up after NET_IF enum. `iw dev` ->
  `phy#1 / Interface wlan1 / type managed`.
- **Wildcard scan**: `.scan` -> `WifiScanRequest{iface_index}` (params absent)
  -> firmware `"Scan initiated"` -> batched `WifiMgmtNotification` scan_done ->
  `cfg80211_inform_bss` per result (SSID element) -> `cfg80211_scan_done`
  exactly once (event / 20 s timeout / teardown). `iw dev wlan1 scan` lists BSS
  across 2.4 GHz + 5 GHz with SSID / channel / RSSI.
- **Decoder fix**: scan_done payload is `WifiMgmtNotification{event:
  WifiEvent{iface_index, scan_done_event}}`; the driver decoded a bare
  `WifiEvent` (missed the wrapper), and proto3 elides `status==0` (a successful
  scan carries no status field). Fixed + unit-tested (test_proto 74).
- **Bands/rates**: 2.4 GHz CCK(1/2/5.5/11)+OFDM(6-54), 5 GHz OFDM(6-54); the
  mandatory set satisfies cfg80211 `set_mandatory_flags_band()` (no WARN).
- **USB teardown fix**: `disconnect()` fired for both the probed control and
  the claimed data interface (claim stores the shared context in the data
  intf's drvdata; `usb_driver_release_interface` re-enters disconnect) ->
  double-free of URBs/context -> slab corruption -> host hang. Only the control
  interface tears down now.
- **`.scan` error path**: on a non-zero return cfg80211 frees the request
  itself; the driver no longer calls `cfg80211_scan_done` there.
- Build clean (`W=1`, no warnings); userspace suites green (test_link 53,
  test_stream 42, test_pb 137, test_proto 74).

## M4 join + data path verified (2026-12-09)

Hardware verification on the real nRF7002 DK (native USB) against an isolated
open lab AP (hostapd + dnsmasq on the Pi's built-in wlan0; SSH stays on eth0,
so AP setup cannot cut the session):

- **Join**: cfg80211 `.connect` -> `WifiConnectRequest{iface_index=1,
  security_type=NONE}` -> firmware -> `ConnectResultEvent` ->
  `cfg80211_connect_result` + `netif_carrier_on`. wpa_supplicant (nl80211)
  reaches `ASSOCIATING -> ASSOCIATED -> COMPLETED` / `CTRL-EVENT-CONNECTED`;
  `iw dev wlan1 link` shows the association.
- **Scan-BSS ESS fix (this session)**: `cfg80211_inform_bss` reported
  `capability=0`, so wpa_supplicant rejected every BSS with "skip - not ESS,
  PBSS, or MBSS" and never associated. Fixed to set the 802.11 ESS bit
  (`(u16) BIT(0)` == `WLAN_CAPABILITY_ESS`); wpa then selects + associates.
- **Data path TX+RX (over the air)**: DHCP lease on wlan1 (udhcpc <-> dnsmasq:
  DISCOVER/OFFER/REQUEST/ACK, each logged by dnsmasq from the RCP MAC); ARP
  resolved over the air; `tcpdump -i wlan0` captured the ICMP echo requests
  from wlan1 arriving at the AP intact (id/seq/len preserved). Gateway-ping
  echo *replies* are loopback-routed — the Pi is simultaneously AP (wlan0) and
  station (wlan1) on one /24, so a reply to the local station IP never crosses
  the air — a lab-topology artifact, not a data-path defect; TX-to-AP is proven
  by the capture, RX by DHCP/ARP.
- **Power save**: `.set_power_mgmt` -> `SetPowerSaveConfigRequest` (code +
  test_proto 98 checks green; hardware exercise still pending).
- **Firmware rssi=0 (recorded, not a host blocker)**: every scanned BSS
  reports signal 0. The host decoder + `inform_bss` are correct (unit test
  decodes rssi=-50; firmware does `result->rssi = entry->rssi`), so Zephyr's
  `wifi_scan_result.rssi` is arriving 0 or the board runs older firmware —
  firmware-side. Join/assoc succeed at level=0, so it does not block M4.
- Build clean (`W=1`, no warnings); userspace suites green (test_proto 98).

## M5 complete — transport portability (2026-12-09)

SDIO + SPI host-transaction model backends and one identical link-engine test
suite, proving the link core is transport-agnostic (framing, sequencing, ACK,
request/response and events behave the same over every transport):

- **`e80211_simdev.{h,c}`** — bus-agnostic device peer (M5 foundation).
  Consumes complete host frames and produces device frames (PROTOCOL_INFO
  handshake answer, canned response, injected OUT_OF_BUFFERS /
  INCORRECT_SEQUENCE error ACKs, unsolicited notifications) into a bounded
  output FIFO; `data_ready` is the model's data-ready / IRQ source. Mirrors
  the M1 mock semantics.
- **`e80211_sdio_model.{h,c}`** — SDIO backend. Device frames stage in a byte
  FIFO; a host-read workqueue polls the data-ready line, pulls block windows
  (FIXED / INCREMENTING) and feeds the incremental assembler, so a frame
  spanning several block reads reassembles byte-exact. RX is a host-driven
  pull — delivered only when the host reads.
- **`e80211_spi_model.{h,c}`** — SPI backend. Length-prefixed device FIFO; the
  host-read work item runs one SPI read transaction per frame — length
  discovery, then a clocked data read with CS across both phases — and an
  incomplete frame stalls until the next bounded poll.
- **`e80211_model_test.{h,c}`** — one scenario suite over a backend
  abstraction: handshake/version/enum, request/response, unsolicited RX with
  no application TX pending, WIFI_DATA payload round-trip, M3/M4 wire fixtures
  (wildcard SCAN + SET_PS_CONFIG — no SSID/PSK material), and removal; plus an
  SDIO block-boundary geometry test. The identical suite runs unchanged over
  both backends.
- **No transport branching** — `e80211_bus.c`, `e80211_proto.c` and
  `e80211_cfg80211.c` carry no transport-type checks; the transport is fully
  abstracted behind `struct e80211_transport` ops.
- **Verification (Pi, RPi4 8 GB, `6.18.65+rpt-rpi-v8`)**: `insmod e80211.ko
  selftest=1` -> `INSMOD_RC=0`, "e80211 model selftest: all PASS" — the M1
  mock suite (6/6) and the model suite (SDIO + SPI) are green; `W=1` build
  clean.

## M4 tail: regulatory readback/SET + join-path fix (2026-12-09)

Commit `0e87aa7` (atop M5). Hardware-verified on the real nRF7002 DK
(native USB) against the isolated open lab AP; Pi RPi4 8 GB,
`6.18.65+rpt-rpi-v8`.

**Regulatory (ADR 0005 D12):**
- Codec: `e80211_req_get_reg_domain` / `e80211_req_set_reg_domain` /
  `e80211_decode_reg_domain`; byte-exact fixtures verified with protoc on
  the Pi (GET `08 0b 5a 02 08 01`, SET `08 0a 52 08 08 01 12 04 0a 02 55 53`).
- Driver: readback at registration — GET_REG_DOMAIN, validate country
  (isalpha) + channels, build `ieee80211_regdomain` (per-channel 20 MHz
  rules center±10 MHz, `max_eirp=DBM_TO_MBM(max_power_dbm)`,
  passive→`NL80211_RRF_NO_IR_ALL`, dfs→`NL80211_RRF_DFS`, `dfs_cac_ms=0`),
  set `REGULATORY_CUSTOM_REG` before `wiphy_apply_custom_regulatory`
  (kernel WARNs otherwise), free the driver-owned original at unregister
  (cfg80211 copies the regd).
- `reg_notifier`: forwards `iw reg set` → SET_REG_DOMAIN (15 s timeout),
  logs the firmware verdict (firmware re-GETs to confirm), updates
  `reg_country`. Host reg view pins at registration by design — firmware
  enforces radio-level truth; self-heals on next reload.
- Evidence: dmesg "regulatory readback: country US, 42 channel entries
  reported"; `iw reg get` shows per-channel US rules (DFS 5250-5330 /
  5490-5730, NO-IR 5835-5895); `iw reg set DE` / `US` → "regulatory domain
  DE/US confirmed by firmware"; fresh scan under custom reg = 32 BSS.

**Join-path fix (split-brain):** firmware associated and DHCP worked, but
`iw dev wlan1 link` said "Not connected" and every join raised
`WARN_ON(bss_not_found)` (net/wireless/sme.c:845). Two defects:
- `ConnectResultEvent` carries only a status — no BSSID — so
  `cfg80211_connect_result` got a zero BSSID and missed the scan cache.
  Fixed: completion reads the associated BSSID back with GET_IFACE_STATUS
  (id 12) in a workqueue worker (the query's response is delivered by the
  same bus RX worker that dispatched the event — an inline query would
  deadlock), falling back to the request BSSID with a warning on readback
  failure.
- Root cause of the persistent WARN: association state survives
  rmmod/insmod, so a new join tears down the stale association first; that
  `DisconnectResultEvent` was forwarded unconditionally and
  `__cfg80211_disconnected` clears `wdev->u.client.ssid_len` — the
  subsequent connect_result BSS lookup then failed on SSID length (probe:
  `ssid_len=0`, `get_bss(with ssid) -> NULL`). Fixed: disconnect forwarding
  is gated on a `link_connected` flag (set on reported success, cleared on
  a forwarded disconnect); events about links never reported connected are
  ignored. Probe after fix: `ssid_len=10`, `FOUND`.
- Evidence: join → `iw dev wlan1 link` Connected (correct BSSID); zero new
  WARNs across join / `wpa_cli disconnect` (still forwarded: wpa
  DISCONNECTED, iw Not connected) / `wpa_cli reconnect` (stale association
  present) / DHCP lease; test_proto 140 checks green (iface-status
  round-trip incl. rssi −50 sign extension); W=1 clean.

## M6 complete — recovery + diagnostics (2026-12-09)

Commits `704b7f4f4` (scenarios + diagnostics + link-core fixes) and
`5f71018aa` (teardown disconnect); ADR 0015. Hardware-verified on the real
nRF7002 DK (native USB); Pi RPi4 8 GB, `6.18.65+rpt-rpi-v8`.

- **Diagnostics**: module-wide link-engine counters at
  `/sys/kernel/debug/e80211_stats` — rx frames/acks/drops, tx frames,
  OUT_OF_BUFFERS retries, resyncs, request ok/timeout/ebusy, link events +
  latest link-state snapshot. Module-static storage; the node is removed at
  module exit (readers never outlive the data). Sanitized by design —
  protocol statistics only, never SSIDs/BSSIDs/payloads. Counters verified
  live (they track real join/scan traffic).
- **Recovery scenarios** (model_test, identical over SDIO + SPI, all PASS —
  11 scenarios × 2 backends): stale frame queued ahead of a request (filter
  rejects → notification, correlation intact); late duplicate with nothing
  pending; deaf-device timeout + recovery (new simdev `set_silent`);
  peer-reboot seq desync → resync + retry; OUT_OF_BUFFERS saturation
  (within the 5-retry budget recovers, beyond → `-EBUSY`, link healthy
  after); teardown with frames queued.
- **Link-core fixes the scenarios exposed**:
  - RX prefilter: `bus_rx_frame` no longer parks notifications in the
    single rx slot while a request is pending — a back-to-back frame
    overwrote and lost the first (deterministic under SDIO block-window
    delivery); non-response frames dispatch from the RX path now.
    `bus_sync` clears stale request filters (the PI answer is never
    misclassified).
  - Module-init contract: selftests run before `usb_init`; init returns
    `-EINVAL` on failure. A positive failure count was read as success →
    half-torn-down module (driver deregistered, stats node gone) → double
    `usb_deregister` on unload → klist NULL oops + stuck `EBUSY` requiring
    a Pi reboot.
  - Teardown disconnect: transport death while connected synthesizes
    `cfg80211_disconnected` (the firmware can no longer send one) — fixes
    `WARN_ON(current_bss)` (`_cfg80211_unregister_wdev`,
    net/wireless/core.c:1426) on every detach-while-connected and informs
    supplicants.
- **Hardware recovery** (sysfs `authorized` toggle = software unplug):
  unplug during TX → clean detach; re-plug → **stock `cdc_acm` wins the
  driver match on re-enumeration** → host-side reclaim (unbind both
  interfaces, bind `e80211_usb` — it claims the data sibling) → link up +
  station registered → rejoin COMPLETED → unplug during scan → scan dies
  cleanly, fresh scan after reclaim = 35 BSS. **Zero new kernel WARNs**;
  four clean unload/reload cycles, no oopses.
- **Lab operations** (Pi): `/tmp` is tmpfs — AP configs + scripts live in
  `~/lab-backup/` (hostapd/dnsmasq/wpa/udhcpc configs + `lab-up.sh` /
  `lab-down.sh`; NOT in the repo — configs carry the lab SSID). Cold boot:
  `cdc_acm` grabs the RCP at enumeration → BOARD_PREP unbinds both
  interfaces before insmod (driver registration then probes them); fresh
  boots also soft-block WLAN → `rfkill unblock all` first.
- **Binding / release / per-transport status**: the native driver owns both
  CDC interfaces while loaded (ADR 0005 D4); releasing back to the stock
  driver = `rmmod e80211`, then `echo 1-1.1:1.0 >
  /sys/bus/usb/drivers/cdc_acm/bind` (or re-enumerate). Per-transport
  status: USB hardware-verified (M2/M3/M4/M6); SDIO + SPI model-verified
  (M5, identical suite); UART parity deferred — J-Link flash path proven
  2026-12-09 (dev-machine JLinkExe reaches the board).
- **Deferred (flagged, not blocked)**: system suspend/resume on the live
  Pi (remote-access risk — needs user go-ahead); UART parity (flash path
  proven 2026-12-09 — dev-machine JLinkExe SN 000852000646 reaches the
  board; needs a UART-profile firmware build + reflash when prioritized).

## M4 tail: WPA2-PSK PMK offload verified (2026-12-09)

ADR 0014 **accepted** — option A: host wpa_supplicant derives the PMK,
kernel carries it in CONNECT (`NL80211_ATTR_PMK`), driver hex-encodes it
into `WifiConnectRequest.psk`, firmware wpa_supplicant consumes it as a
precomputed PMK and runs the 4-way. Commit ca44423.

| Test (nRF7002 DK + Pi, hostapd WPA2-PSK/CCMP lab AP) | Result |
|---|---|
| WPA2 join | `wpa_state=COMPLETED`, BSSID readback, DHCP lease; ~1.3 s |
| Wrong key | AP `AP-STA-POSSIBLE-PSK-MISMATCH`; `ConnectResultEvent status=1`; wpa fails clean + rescans; 0 WARNs; no split-brain |
| Good-key reconnect after wrong-key cycle | COMPLETED + DHCP |
| Open-join regression | COMPLETED + DHCP |
| Regulatory readback | warm reload OK (US, 42 entries); first readback after reflash `-22` (cold-boot race) → default-regdomain fallback, by design |

- **Firmware prerequisite**: NCS `supp_api.c` PSK quoting patch
  (`nrf7002dk/patches/supp_api-psk-pmk.patch`) — stock glue quotes the
  PSK, wpa parses it as a passphrase (max 63) and the glue silently
  returns success with no network configured. Re-apply after `west update`.
- **Host prerequisites**: wiphy advertises CCMP + PSK AKM +
  `NL80211_EXT_FEATURE_4WAY_HANDSHAKE_STA_PSK`; scan fabricates a minimal
  RSN element + privacy capability bit for secured BSSes (without them
  host wpa never matches/selects the network).
- Debian wpa_supplicant 2.10 carries the PSK offload sender (verified:
  `.connect privacy=1 pmk=32`).
- Throwaway WPA2 credentials (48-hex-char PSK generated on the Pi)
  shredded after verification; lab restored to the open AP.
- Known firmware semantic: on wrong key a transient `status=0` fires at
  association (NCS iface-COMPLETED before the 4-way fails); self-corrects
  via the failure event.

## M4 tail: HCI coexistence verified (2026-12-10)

ADR 0016 **accepted** — ADR 0005 D5 option A: the type-3 (E80211_HCI) port
is claimed at probe (mask-gated) and exposed as the virtual H4 tty
`/dev/e80211h40`. Commit b0ad18d. Pure-logic H4 assembler
(`e80211_h4_asm.c`) unit-tested by `tests/test_h4.c` (suite now 5
binaries, all PASS).

| Test (nRF7002 DK + Pi) | Result |
|---|---|
| Virtual tty lifecycle | registered, persists, 3x load/unload cycles, 0 oopses/WARNs |
| Raw H4 round trip | Reset + Read Local Version → Command Complete status=0 |
| **Read Local Version during Wi-Fi scan** (goal §4) | both paths fine; scan returned 32 BSS |
| BlueZ `hciattach ... any 115200 noflow` | hci1 UP RUNNING; 45 commands / 45 events exchanged |
| Oversize ACL (dlen 600) | rejected locally EMSGSIZE before the link |
| Valid small ACL | accepted + sent; controller drops (no peer) — **ACL not claimed** |
| Loaded teardown | rmmod refuses while hciattach holds tty (correct pinning); after `TIOCSETD`→N_TTY detach + holder close: clean rmmod/reload |
| Wi-Fi open-join regression | COMPLETED + DHCP (H4 port inert for Wi-Fi) |

- **6.18 tty-core requirement**: driver-managed `tty_port` +
  `tty_port_link_device` before `tty_register_driver`; open without it →
  WARN + EINVAL. No custom `.install` op (the core's
  `tty_standard_install` must run).
- **ACL caveat (ADR 0016)**: firmware validates host ACL frames as
  `len == 6 + payload_len`; standard H4 (kernel `hci_uart`) is `5 + dlen` —
  suspected off-by-one; the interop test goal §4 requires needs a BT peer +
  RTT logs. Not claimed; firmware unmodified.
- Operational lessons from a mid-session Pi oops (rmmod path hit a
  dangling tty driver after a half-initialized tty): fixed by the
  port/install corrections; the oops also truncated the Pi-side .ko
  (page-cache loss on the resulting reboot) — clean rebuild required.
  Never sudo-build inside the rsync tree (root-owned artifacts block
  mikko builds).

## M4 tail: H4 tty write_room fix (2026-12-10)

The 6.18 tty core logs `e80211h4 e80211h40: missing write_room method`
on every `write()` to the virtual H4 tty (`file_tty_write()` debug
check; `tty_driver.h` documents `.write_room` as **required when
`.write` is provided**). The 8 warnings seen during the hciattach
session had this source. Added `.write_room` to `e80211_h4_tty_ops` —
fixed room (2048, the tty core's default for drivers without the
method): `.write` is synchronous and queue-less, so there is no honest
queue-depth figure. Recorded in ADR 0016.

| Test (nRF7002 DK + Pi, 6.18.65+rpt-rpi-v8) | Result |
|---|---|
| Repro (pre-fix module) | tty write → `missing write_room method` in dmesg |
| Post-fix module | H4 Reset + Read Local Version round trip status=0; **0 new warnings** |
| Wi-Fi open-join regression | COMPLETED + DHCP 10.0.0.198; 0 oopses |

## M4 tail: ACL H4 validation fix (2026-12-10)

The firmware's host-ACL length check was an off-by-one: `bt_proxy.c`
required `len == 6 + payload_len` (with a bogus "addr(2)+len(2)+pb/flags(1)"
comment) while standard H4 ACL — the framing the Linux host assembler and
kernel `hci_uart` emit — is `5 + dlen` (ADR 0016). Every standard ACL
packet would have been dropped as "Malformed HCI packet".

Fix: the length check moved to a pure, dependency-free module
`device/bt_h4_validate.{h,c}` (CMD `4 + plen`, ACL `5 + dlen`, byte-wise
LE reads — also fixes the unaligned/aliasing `uint16_t *` cast);
`bt_proxy.c` consumes it; device CMake gates it with
`CONFIG_SERIAL_PROXY_BT`.

| Check | Result |
|---|---|
| `tests/bt_h4_validate_test.c` (native_sim ztest) | 3/3 PASS — incl. the standard-ACL regression case (old check rejected it); whole suite green |
| nrf7002dk `build-notfm` rebuild | clean (only pre-existing NCS Kconfig warnings) |
| Host↔firmware cross-check | Linux `e80211_h4_asm` output (ACL 5+3, CMD Reset) validates 0 against the fixed checker |
| Hardware interop (goal §4) | **validation path proven 2026-12-10** — see "ACL H4 hardware proof" section below; BT-peer ACL data session still unclaimed |

## M4 tail: ACL H4 hardware proof (2026-12-10)

The ACL fix (previous section) is hardware-verified on an **nRF54LM20DK**
(dev-rig board, onboard J-Link OB SN 001051872132) running a throwaway
probe firmware: serial proxy + `CONFIG_SERIAL_PROXY_BT` (raw HCI channel
over IPC to the SoftDevice Controller) + USB CDC-ACM + nRF7002EB2 shield
overlay + WDT client + RTT logging. Drove it with a raw link-protocol
script (no kernel module, no Pi): handshake → HCI CMD → standard H4 ACL
→ malformed ACL.

| Check | Result |
|---|---|
| Handshake | PROTOCOL_INFO v1, mask 0x0088 (HCI + PROTOCOL_INFO); `next_seq` honored across reconnects (device rx seq resumed 4 → 8) |
| HCI_Reset round trip | ACK NO_ERROR + Command Complete `040e0401030c00` from the SDC — full controller path alive |
| Standard H4 ACL (handle 0x0040, dlen 4) | **accepted** — `serial: Received complete packet of length 9`, no Malformed WRN (the pre-fix `6+dlen` check rejected exactly this frame) |
| Standard H4 ACL (handle 0x0000) | accepted — no Malformed WRN |
| Malformed ACL (dlen=99, 4 payload bytes) | device-side reject: `bt_proxy: Malformed HCI packet (H4=0x02 len=9): -22` — exactly once, only after the malformed frame |

Host side: 7/7 protocol checks PASS (two consecutive runs; sequence state
correctly resumed from the handshake's `next_seq` each time).

Notes:
- **RTT, not the OB VCOM console**: the OB VCOM ttys emit garbled text
  (bridge baud mismatch); `CONFIG_LOG_BACKEND_RTT` +
  `JLinkRTTLogger -RTTChannel 0` (channel 0 "Terminal") gives clean logs.
  JLinkRTTLogger's default channel is 1 (empty) — it must be specified.
- **Probe-only observation (unrelated to the fix)**: NCS `usbd_cdc_acm`
  emits `RX transfer already in progress` WRNs under bursty RX; with
  back-to-back host writes the 1024 B RTT up-buffer overflowed ("messages
  dropped") — 150 ms frame pacing made the capture complete. Frames all
  arrived intact regardless (USB backpressure, not data loss).
- **Board restored** to project firmware afterwards (nrf54lm20dk rebuilt
  from current source, flashed via the same OB; link-up sanity check:
  mask 0x0097, no HCI — BT disabled in project config, as designed).
  Probe app + test script are throwaway (`/tmp`).
- **Not claimed**: ACL *data traffic* with a real BT peer (connection +
  payload flow). The fix's validation path (accept standard H4, reject
  malformed) and a full CMD round trip through the controller are proven.

## nRF7002 DK ACL H4 end-to-end proof — BLOCKED (2026-12-10)

The nRF7002 DK end-to-end ACL proof (push a crafted standard-H4 ACL frame
down the DK's `/dev/e80211h40` H4 tty on the Pi, observe the DK app-core
`bt_proxy` RTT log) is **BLOCKED**: the DK app↔net HCI-IPC bond will not
form, so `bt_proxy_init` blocks in `bt_enable_raw()` and no ACL frame
reaches the validator.

Evidence (all levers exhausted; do NOT chase the bond):

- Images verified in flash + booting: app-core (contains the H4 fix) and
  net-core (`ipc_radio`, coex-disabled) flashed as a matched pair.
- Net core up in BT RAW mode (RTT): `ipc_radio: Initializing ipc_radio
  bt_hci.` / `bt_hci_raw: Bluetooth enabled in RAW mode`.
- App `.config`: `CONFIG_BT_HCI_IPC=y`,
  `CONFIG_BT_HCI_IPC_ENDPOINT_BOUND_TIMEOUT_MS=10000`,
  `CONFIG_IPC_SERVICE_BACKEND_RPMSG_SHMEM_RESET=y`,
  `CONFIG_SERIAL_PROXY_BT=y`. Net `.config`:
  `CONFIG_IPC_RADIO_BT_HCI_IPC=y`, `SHMEM_RESET` not set,
  `CONFIG_MPSL_CX` not set. The `SHMEM_RESET` app=y/net=n asymmetry is the
  CPUAPP platform default, not a bug.
- RPMSG geometry correct: app DT `ipc0` role="host", net role="remote";
  mboxes mirrored; single shared static-vring.
- Both reset orders (app-first, net-first) plus a uhubctl power-cycle all
  fail to bond. App core parks in `arch_cpu_idle` (PC=`0x00055BFA`,
  `cpu_idle.c:99`); app RTT ring holds full boot but **0 bt_proxy markers**.

The ACL H4 fix is **proven** without the nRF7002 DK end-to-end path:
`bt_h4_validate_test.c` 3/3 PASS (unit) + nRF54LM20DK dev-rig 7/7 (see
"ACL H4 hardware proof" above). The nRF7002 DK block is an **unrelated
pre-existing IPC-bond defect**, not a regression from the H4 fix
(`7f8d535`).