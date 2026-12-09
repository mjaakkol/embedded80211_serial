# Linux host (cfg80211_serial) — working status

Resume block (handoff §8) + milestone evidence. Updated at each milestone.
Target is the lab Raspberry Pi (`rp4simless.local`); kernel modules are built
and run **on the Pi only**, never on the development machine.

## Resume block

```text
Project SHA / branch / dirty files: 5889b7d90d (master: M0+M1) + M2 USB native driver committed this session
Current milestone / next unchecked acceptance criterion: M0 DONE, M1 DONE, M2-USB DONE (native USB CDC ACM driver on the real board: handshake + type7/enum/version gates PASS). M2-UART BLOCKED (J-Link physical access — user). M3 NEXT: cfg80211 wiphy/netdev + wildcard scan (USB bus actionable now; UART bus parity when J-Link is available).
Pi model / uname -r / header package / module vermagic: Raspberry Pi 4 Model B Rev 1.4 (8 GB, Debian 13 trixie) / 6.18.65+rpt-rpi-v8 / linux-headers-6.18.65-1+rpt1 / e80211.ko vermagic = "6.18.65+rpt-rpi-v8 SMP preempt mod_unload modversions aarch64"
Peer board / firmware SHA or image ID / NCS version / route profile: nRF7002 DK / build-notfm (no TF-M) from b26bf3eca4 source / NCS v3.4.3 + Zephyr 4.4.2 / USB CDC ACM profile; board NOW bound to native e80211_usb (was stock cdc_acm /dev/ttyACM0)
Transport / physical identity / peer ifindex / negotiated mask: native USB CDC ACM (e80211_usb, ctrl intf 1-1.1:1.0 + data 1-1.1:1.1) / peer ifindex 1 (wlan0, MTU 1500, mac 62:34:56:78:9a:bc) / mask 0x019F
Last working wire fixture / source symbol / regeneration command: native USB gates (dmesg): proto-version v1.2; enum wlan0 idx1 type1 mtu1500 mac 62:34:56:78:9a:bc; wifi-version present=1 0.0.0; PI query 17 00 00 00 -> 27 00 00 04 01 9f 01 NN; CRC32C "123456789"=0xE3069283
Linux files changed / peer handler and proto variant: linux/ = Kbuild, Makefile, core.c, e80211_{types,crc,link,stream,pb,proto,bus,mock,usb}.{h,c}, e80211_transport.h, tests/; peer device/{wifi_mgmt_proxy,net_if_mgmt_proxy,multiplexer}.c
Last command / observed result / hardware or simulation / log path: unbind cdc_acm + bind e80211_usb on Pi -> "link up (proto v1 mask 0x019f next seq 3)" + gates proto-version v1.2 / enum wlan0 / wifi-version 0.0.0 PASS / hardware (real nRF7002 DK, native USB) / this session
Blocker and exact evidence that would resolve it: M2 UART-profile firmware needs a J-Link reflash (J-Link on dev machine SN 852000646; board at the Pi) — physical access, user decision. GET_WIFI_VERSION (id 7) returns present=1 but 0.0.0 (nrf_wifi NET_REQUEST_WIFI_VERSION unimplemented) — recorded missing primitive, not a host blocker.
Next command and expected output: M3 — cfg80211 wiphy/netdev registration + wildcard scan over the native USB transport (register wiphy, netdev MTU 1500, scan_start -> cfg80211_scan_done with fabricated bss); UART bus parity deferred to J-Link access.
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