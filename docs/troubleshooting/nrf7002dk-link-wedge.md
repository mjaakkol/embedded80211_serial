# nRF7002 DK Link Wedge — USB Alive, Protocol Dead: Diagnosis & Recovery

**Applies to:** nRF7002 DK running the `embedded80211` device firmware,
attached directly over USB or through a serial-over-TCP bridge (e.g. board on
a Raspberry Pi, host reaching it via `socat`).
**First recorded:** 2026-12-09 — link wedged under zperf TCP upload load;
recovered only by a physical power cycle.

> Related: [`nrf5340-board-recovery.md`](nrf5340-board-recovery.md) covers the
> different failure where USB enumeration itself is lost (APPROTECT lock).
> Here the board **enumerates fine** but stops speaking the link protocol.

## TL;DR — symptom → cause

Board enumerates (`2fe3:0001`, `/dev/ttyACM*` present), the air-RX→bus
forwarding thread keeps emitting frames, but the board **never answers
PROTOCOL_INFO** and command frames are not processed → the device serial RX
path is desynchronized or stalled. The wedge **does not clear** with hub-level
USB power cycles and the hardware watchdog never fires (it is serviced by an
independent thread). Only a **real chip power cycle** recovers it.

Root cause of the wedge itself: the CDC-ACM TX ring (4 KiB) silently drops
bytes when full (no flow control), and the Wi-Fi TX path could block the
serial RX thread (`K_FOREVER` alloc). See
[ADR 0011](../decisions/0011-2026-12-09-usb-tx-flow-control-and-nonblocking-wifi-tx-alloc.md)
for the fix (reflash required) — firmware without it stays vulnerable.

## Symptoms

| Symptom | Observation |
|---------|-------------|
| No PROTOCOL_INFO answer | PI query (`17 00 00 00`) never answered; `cli_test` times out |
| Commands ignored | e.g. `disconnect` sent (all 16 seq values cycled) is not processed — the air-RX forwarding stream does not stop |
| Forwarding stream alive | WIFI_DATA frames keep flowing (LAN broadcast ARP/IP is forwarded by design) |
| Corrupted stream | sequence gaps in forwarded frames; occasional invalid frame headers (bad type/length) when byte drops corrupt the stream |
| USB healthy | `2fe3:0001` enumerates; `/dev/ttyACM*` present; TX direction partially works |

## Diagnosing

1. **Probe single-owner.** Open the port once and keep it open for the whole
   diagnosis. Competing readers (a stale `socat` child, a leftover sniffer,
   two probe processes) *steal each other's responses* and produce false
   "no answer" results. Check with `fuser /dev/ttyACM0` (or `lsof`) first.
2. **PI probe:** send `17 00 00 00`, expect `27 00 00 04 …` within a couple
   of seconds (`host/tests/find_bus_port.py` logic). No answer after several
   tries → continue.
3. **Check the forwarding stream:** passively read for ~20 s.
   - Frames flowing with *consistent* seq increments → board TX broadly OK;
     suspect the host side.
   - Seq gaps / garbage headers → device TX ring is dropping bytes; the stream
     is corrupting (see ADR 0011).
4. **Command-processed test:** send a `disconnect` (WIFI_MGMT, protobuf
   `08 03 1A 00`) cycling seq 0..15 (the device resets its expected seq to 0
   on the first mismatch, so a seq-0 frame always lands if RX is alive).
   If the forwarding stream does **not** stop shortly after, the device RX
   path is dead → wedged.

## Recovery

**Physical power cycle is required** (unplug the board's USB cable — at the
board or the hub end — wait ≥10 s, reconnect).

What does *not* work:

- **Hub-port power cycling** (`uhubctl -a cycle`): the chip retains state
  across it (observed: the Wi-Fi association and the wedged RX state survived;
  USB re-enumerated but the firmware never restarted — likely VBUS hold-up /
  parasitic powering). Verify a real reset by the TX sequence counter
  restarting at 0 after a fresh boot, or by the board losing its association.
- **SWD reset:** only possible with a probe physically attached. When the
  board is attached to another machine (e.g. the Pi) and only reachable
  through a serial bridge, SWD is out of reach.
- **Waiting:** the hardware WDT (3 min) is fed by an independent "Wi-Fi ready"
  thread that keeps running while the link is wedged; it will never fire.
- **USB-level reset from the host** (`authorized` toggle, driver unbind):
  resets the USB link, not the chip — same as the hub cycle.

After recovery, verify with `cli_test … version` / `interfaces` before
resuming tests.

## Board behind a network serial bridge (Pi topology)

Recipe used 2026-12-09 (board on `rp4simless.local`, tests run on the dev
machine). **Never hardcode the `ttyACM` node name**: after a board reset or
power cycle the kernel may assign a different name (observed: a stale
process holding the old node made the re-enumerated board reappear as
`ttyACM1`, and a listener pinned to `ttyACM0 silently bridged a ghost
node). Use the VID-matching handler instead:

```sh
# On the Pi: install tools/board-bridge-handler.sh (e.g. ~/bin/) and expose
# the board's CDC-ACM port on TCP 4820; the handler re-detects the port
# (USB VID 2fe3) per connection.
socat TCP-LISTEN:4820,reuseaddr,fork EXEC:$HOME/bin/board-bridge-handler

# On the dev machine: local PTY endpoint for the test tools
socat PTY,raw,echo=0,link=/tmp/e80211-board TCP:rp4simless.local:4820
# point cli_test / run_e2e*.sh at /tmp/e80211-board
```

Caveats:

- The bridge makes device→host delivery **bursty** (TCP batching + jitter)
  versus smooth USB-paced delivery. Firmware without the ADR 0011 flow
  control fix overflows its 4 KiB TX ring during bursts and corrupts the
  stream; the guest's PI-hunt recovery (ADR 0012) re-syncs the host parser
  after corruption, but the device-side wedge (RX thread stalled in a
  `K_FOREVER` net_pkt alloc) is firmware-only and re-enumeration-proof —
  recover with the SWD reset above. Watch for seq gaps / invalid-frame
  storms as the early wedge signature.
- **Sustained load is the weak point.** Short bursts (cli_test, connect,
  DHCP, gateway ping) survive the bridge, but multi-minute zperf/iperf runs
  often do not: one session logged 62 link drops, and the Pi `dmesg` shows
  the board USB disconnecting/re-enumerating (triggered by SWD resets and,
  likely, board resets under load). A drop landing mid-run makes the guest
  `bus_open` fail (`-116`), or stalls the data path so the TX upload dies
  with `ENOBUFS`/`-105` once retransmits exhaust the buffers (precheck ping
  loss likewise). For reliable perf numbers prefer a direct USB attach or a
  powered, stable hub, and re-check the bridge (`/tmp/e80211-link.log`)
  between runs.
- `--rate-kbps` in `run_e2e_wifi_perf.sh` is a **no-op**: NCS zperf's
  TCP/UDP uploaders ignore `rate_kbps` (only the raw uploader uses it).
  Do not rely on it for load limiting.
- `tunnel_bus.py` (`E80211_TUNNEL_TRACE=1`) logs arrival timestamps/sizes —
  use it to correlate burst deliveries with guest-side log timestamps.
- Keep exactly one consumer of the bridge endpoint at a time. If the local
  PTY open fails with `EBUSY` after a link break, cycle the local `socat`
  (kill and let the wrapper loop respawn it); a half-torn-down PTY state
  blocks opens until then.