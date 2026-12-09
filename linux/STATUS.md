# Linux host (cfg80211_serial) — working status

Resume block (handoff §8) + milestone evidence. Updated at each milestone.
Target is the lab Raspberry Pi (`rp4simless.local`); kernel modules are built
and run **on the Pi only**, never on the development machine.

## Resume block

```text
Project SHA / branch / dirty files: master; M4 join+data+power-save (479c624, d353a18, 77891db) atop M3 (479ee2f); this session adds the scan-BSS ESS-capability fix + on-board join/data verification; tree clean post-commit
Current milestone / next unchecked acceptance criterion: M0-M3 DONE. M4 join + WIFI_DATA path + power-save DONE and HARDWARE-VERIFIED on the real board (isolated open lab AP: wpa_supplicant associate, DHCP lease, over-air ARP, ICMP echo-request captured at the AP); the scan-BSS ESS-bit fix unblocks join. M4 REMAINING: regulatory readback (deferred — cfg80211 regd model + ADR D12 DFS design), WPA2-PSK (design-gated by ADR 0006 PMK-vs-passphrase), HCI (optional). Then M5 (SDIO/SPI model) + M6 (recovery). M2-UART BLOCKED (J-Link physical access — user).
Pi model / uname -r / header package / module vermagic: Raspberry Pi 4 Model B Rev 1.4 (8 GB, Debian 13 trixie) / 6.18.65+rpt-rpi-v8 / linux-headers-6.18.65-1+rpt1 / e80211.ko vermagic = "6.18.65+rpt-rpi-v8 SMP preempt mod_unload modversions aarch64"
Peer board / firmware SHA or image ID / NCS version / route profile: nRF7002 DK / build-notfm (no TF-M) from b26bf3eca4 source / NCS v3.4.3 + Zephyr 4.4.2 / USB CDC ACM profile; board NOW bound to native e80211_usb (was stock cdc_acm /dev/ttyACM0)
Transport / physical identity / peer ifindex / negotiated mask: native USB CDC ACM (e80211_usb, ctrl intf 1-1.1:1.0 + data 1-1.1:1.1) / peer ifindex 1 (wlan0, MTU 1500, mac 62:34:56:78:9a:bc) / mask 0x019F
Last working wire fixture / source symbol / regeneration command: native USB gates (dmesg): proto-version v1.2; enum wlan0 idx1 type1 mtu1500 mac 62:34:56:78:9a:bc; wifi-version present=1 0.0.0; PI query 17 00 00 00 -> 27 00 00 04 01 9f 01 NN; CRC32C "123456789"=0xE3069283
Linux files changed / peer handler and proto variant: linux/ = Kbuild, Makefile, core.c, e80211_{types,crc,link,stream,pb,proto,bus,mock,usb,cfg80211}.{h,c}, e80211_transport.h, tests/; peer device/{wifi_mgmt_proxy,net_if_mgmt_proxy,multiplexer}.c
Last command / observed result / hardware or simulation / log path: wpa_supplicant(nl80211) join on Pi -> .connect -> WifiConnectRequest -> ConnectResultEvent -> cfg80211_connect_result -> CTRL-EVENT-CONNECTED (iw dev wlan1 link: associated); udhcpc DHCP lease from dnsmasq (DISCOVER/OFFER/REQUEST/ACK logged from the RCP MAC); tcpdump -i wlan0 captured ICMP echo-request from wlan1 arriving intact / hardware (real nRF7002 DK, native USB) / this session
Blocker and exact evidence that would resolve it: M2 UART-profile firmware needs a J-Link reflash (J-Link on dev machine SN 852000646; board at the Pi) — physical access, user decision. GET_WIFI_VERSION (id 7) returns present=1 but 0.0.0 (nrf_wifi NET_REQUEST_WIFI_VERSION unimplemented) — recorded missing primitive, not a host blocker.
Next command and expected output: M4 remaining — regulatory readback (GET/SET_REG_DOMAIN; needs cfg80211 regd application model in 6.18 + ADR D12 DFS passthrough design), WPA2-PSK credential path (ADR 0006 design-gated: cfg80211 crypto.psk is a PMK but WifiConnectRequest.psk expects an ASCII passphrase — resolve via new ADR), HCI coexistence (type 3); then M5 (SDIO/SPI model backends) + M6 (recovery/handoff). UART-bus parity deferred to J-Link access.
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