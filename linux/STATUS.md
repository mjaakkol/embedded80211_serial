# Linux host (cfg80211_serial) — working status

Resume block (handoff §8) + milestone evidence. Updated at each milestone.
Target is the lab Raspberry Pi (`rp4simless.local`); kernel modules are built
and run **on the Pi only**, never on the development machine.

## Resume block

```text
Project SHA / branch / dirty files: b26bf3eca4 (master) + uncommitted linux/ host work
Current milestone / next unchecked acceptance criterion: M0 DONE, M1 DONE (link engine + codecs + mock; 287 userspace checks + 6/6 kernel self-tests PASS on Pi). M2 NEXT — native USB CDC ACM backend + serdev UART backend on the nRF7002 DK; per-bus gates: type 7 handshake + type 2 enumeration + type 0 version on EACH bus.
Pi model / uname -r / header package / module vermagic: Raspberry Pi 4 Model B Rev 1.4 (8 GB, Debian 13 trixie) / 6.18.65+rpt-rpi-v8 / linux-headers-6.18.65-1+rpt1 / e80211.ko vermagic = "6.18.65+rpt-rpi-v8 SMP preempt mod_unload modversions aarch64"
Peer board / firmware SHA or image ID / NCS version / route profile: nRF7002 DK / build-notfm (no TF-M) from b26bf3eca4 source / NCS v3.4.3 + Zephyr 4.4.2 / USB CDC ACM profile, /dev/ttyACM0
Transport / physical identity / peer ifindex / negotiated mask: M0 reference = USB CDC ACM / peer ifindex 1 (wlan0, MTU 1500) / mask 0x019F
Last working wire fixture / source symbol / regeneration command: PI query 17 00 00 00 -> 27 00 00 04 01 9f 01 NN; GET_WIFI_VERSION req 08 07 3a 00; netif enum req 08 01 12 02 08 01; CRC32C "123456789"=0xE3069283
Linux files changed / peer handler and proto variant: linux/ = Kbuild, Makefile, core.c, e80211_{types,crc,link,stream,pb,proto,bus,mock}.{h,c}, e80211_transport.h, tests/; peer device/{wifi_mgmt_proxy,net_if_mgmt_proxy,multiplexer}.c
Last command / observed result / hardware or simulation / log path: `insmod e80211.ko selftest=1` on Pi -> 6/6 link-engine self-tests PASS (handshake, request/response, OUT_OF_BUFFERS same-seq retry, INCORRECT_SEQUENCE resync, notification+ACK+port-exclusivity, seq wrap); userspace suite 287 checks PASS / hardware (Pi) over mock transport / this session
Blocker and exact evidence that would resolve it: M2 UART-profile firmware needs a J-Link reflash (J-Link on dev machine SN 852000646; board is at the Pi) — physical-access dependency to flag. GET_WIFI_VERSION (id 7) returns empty on firmware (nrf_wifi NET_REQUEST_WIFI_VERSION unimplemented) — recorded missing primitive, not a host blocker.
Next command and expected output: M2 — read ADR 0004 + architecture.md, write e80211_usb.c (USB CDC ACM transport on the transport API), build on Pi, unbind stock cdc_acm + bind native driver, run type7/enum/version gates.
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

## M2 (next)

Native USB CDC ACM backend (composite-aware; claims the protocol function as a
unit per ADR 0005 D4, stock cdc_acm for CLI preflight then handoff) + serdev
UART backend + UART-profile firmware. Per-bus gates: type 7 handshake + type 2
enumeration + type 0 version on EACH bus.