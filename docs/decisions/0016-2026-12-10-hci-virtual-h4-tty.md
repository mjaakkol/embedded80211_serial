# ADR 0016: HCI coexistence — virtual H4 tty (option A) and the ACL framing caveat

- **Date**: 2026-12-10
- **Status**: accepted

## Context

Goal §4 (auxiliary ports): type 3 carries Bluetooth LE H4 to the nRF5340
network core; expose the exclusive virtual H4 tty per ADR 0005 D5 for a
BlueZ H4 attach tool; test Read Local Version during a Wi-Fi scan; the
firmware's ACL length check needs its own interoperability test before
claiming ACL traffic. ADR 0005 D5 left the choice open between option A
(hciattach on a tty) and option B (in-kernel HCI registration), with A as
the MVP.

The device side already exists: `bt_proxy.c` bridges raw H4 to the
SoftDevice Controller over the IPC raw channel (`CONFIG_BT_HCI_RAW=y`),
host→device limited to CMD (0x01) and ACL (0x02) packets of at most 512
bytes (`BT_PROXY_BUFFER_SIZE`; over-long frames draw OUT_OF_BUFFERS). The
peer mask carries type 3 (0x019f).

## Decision

**Option A**, implemented in `linux/e80211_h4.c` (+ pure-logic assembler
`e80211_h4_asm.c`, unit-tested by `linux/tests/test_h4.c`):

- The type-3 port is claimed exclusively at USB probe, gated on the
  negotiated mask (ports gate on mask and demonstrated behaviour). A
  registration failure never fails the Wi-Fi probe.
- Exposure is a virtual serial tty (`e80211h4`, node `/dev/e80211h40`):
  tty writes are reassembled into exactly one H4 packet per link frame
  (partial writes accumulate); inbound type-3 frames go to the tty flip
  buffer. With no tty open, inbound frames are counted and dropped.
- **The tty core requires a driver-managed `tty_port`**: on 6.18
  `tty_init_dev` warns "driver does not set tty->port" and refuses open
  (EINVAL) otherwise. The port is `tty_port_init`ed and
  `tty_port_link_device`d before `tty_register_driver`.
- No custom `.install` op: the core's `tty_standard_install` must run
  (a no-op override leaves the tty half-initialised and open fails).
- The tty core also documents `.write_room` as **required when `.write`
  is provided**, and 6.18 logs `missing write_room method` on every
  write otherwise (seen during the hciattach runs). The port reports a
  fixed room: `.write` is synchronous and queue-less (complete packets
  go straight to the link layer; the assembler holds at most one partial
  packet).

**ACL traffic is deliberately not claimed.** Source inspection shows the
firmware validates host ACL frames as `len == 6 + payload_len` (comment:
"addr(2) + len(2) + pb/flags(1)"), while standard H4 ACL — the framing the
kernel `hci_uart` emits — is `5 + dlen` (handle(2) + dlen(2)). That is a
suspected off-by-one: standard-fragmented ACL data from a real host stack
would be dropped as "Malformed HCI packet". Confirming or fixing it needs
a BT peer plus RTT logs (the DK console is unreachable without J-Link
RTT); per goal §4 the length check gets its own interop test before any
ACL claim, so the firmware is left unmodified and the finding recorded
here. CMD/event paths are unaffected and verified.

**Update (2026-12-10, later session)**: the off-by-one is fixed in
source. The length check moved to a pure module,
`device/bt_h4_validate.{h,c}` (standard H4: CMD `4 + plen`, ACL
`5 + dlen`; byte-wise LE reads), consumed by `bt_proxy.c` and covered
by `tests/bt_h4_validate_test.c` (native_sim, 3/3 PASS) — including
the exact standard-ACL regression case. A host-side cross-check
confirms the Linux assembler's emitted ACL/CMD packets validate. The
hardware interop test goal §4 requires (BT peer + J-Link RTT logs) is
still pending, so ACL data traffic remains **not claimed**.

**Teardown semantics**: an open tty pins the module (owner refcount), so
`rmmod` refuses cleanly while `hciattach`/N_HCI holds the tty — correct
kernel behaviour, not a leak. Detach with `TIOCSETD` → N_TTY (6.18 takes
the ldisc number as a pointer argument), close the holder, then unload.

## Consequences

- Verified on the nRF7002 DK + Pi (Raspberry Pi 4, 6.18.65+rpt-rpi-v8):
  raw H4 Reset + Read Local Version round trip (status 0); Read Local
  Version **during an active Wi-Fi scan** (scan returned 32 BSS, HCI
  responses unaffected); `hciattach ... any 115200 noflow` → `hci1` UP
  RUNNING with 45 commands / 45 events exchanged; over-long ACL writes
  rejected locally (EMSGSIZE); loaded-teardown refusal and post-detach
  clean rmmod/reload; zero kernel oopses/WARNs. Wi-Fi open join regression
  unaffected (COMPLETED + DHCP).
- Follow-up (2026-12-10): added the required `.write_room` op after the
  6.18 tty core's `missing write_room method` warning surfaced during
  hciattach testing; write path re-verified warning-free on hardware.
- Option B (in-kernel `hci_dev` registration) remains the upstream target;
  the port/transport abstraction makes A → B a swap, not a rewrite
  (ADR 0005).
- The ACL caveat is a firmware follow-up: fix `bt_proxy` host-ACL
  validation to standard H4 (`5 + dlen`) and prove it with a peer-side
  interop test before claiming ACL data traffic.
- ACL follow-up (2026-12-10): `bt_proxy` host-ACL validation fixed to
  standard H4 (`5 + dlen`) via the pure `bt_h4_validate` module +
  regression tests; firmware builds; hardware interop proof (BT peer +
  RTT) outstanding — ACL claim still withheld until then.
- The MVP is single-instance (one board); a second registration fails
  -EBUSY.
