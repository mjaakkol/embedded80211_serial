# ADR 0020: Wi-Fi RX host forwarding via L2 receive tap, not AF_PACKET socket

- **Date**: 2026-12-15
- **Status**: accepted 2026-12-15; 2026-12-18 hardware validation FAILED —
  the tap firmware kills the Wi-Fi datapath under sustained load while the
  pre-rework build passes the identical battery clean on the same rig.
  Trigger identified (this rework's app-core change → RPU data-path death).
  **Reverted 2026-12-18** (user decision: reliability over the 1.6–1.8 Mbps
  win; the forensic experiments in
  `.scratch/link-reliability/issues/06-tap-rework-datapath-wedge-verdict.md`
  may continue on a branch to re-land the design). Rollback path below.

## Context

The device forwards every host-bound Wi-Fi RX frame to the host over the
common link bus. Until now this used the Zephyr packet-socket input
(`CONFIG_NET_SOCKETS_PACKET`) as the interception point: the stack offers
every RX frame to AF_PACKET sockets before L2 processing
(`net_packet_socket_input()` in `process_data()`, NCS 3.4.x
`subsys/net/ip/net_core.c`), and a dedicated forwarding thread received
from a socket bound to the Wi-Fi interface and sent each frame via
`serial_mux_send()`.

Source-level cost analysis of that design (NCS v3.4.3):

1. **Per-frame clone.** `net_conn_packet_input()` → `conn_raw_socket_deliver()`
   (`subsys/net/ip/connection.c`) calls `net_pkt_clone()`: a full data copy
   plus a second `net_pkt` allocation from the same 16-entry pool as the
   original, bounded by `CONFIG_NET_CONN_PACKET_CLONE_TIMEOUT`. The clone
   exists because `ethernet_recv()` consumes the original (pulls the Ethernet
   header off the fragment chain); a socket reader of the original would see
   a mutated, length-reduced frame.
2. **Per-frame socket machinery in RX context.** Connection-list walk under
   `conn_lock`, context mutex + `k_sem_give` (`net_context_packet_received()`,
   `CONFIG_NET_CONTEXT_SYNC_RECV=y`), `k_fifo_put` + wakeup.
3. **Per-frame syscall cost on the reader side.** `zsock_recv()` → fdtable
   lookup → vtable dispatch → `k_poll` FIFO wait → `net_pkt_read()` copy.
4. **Four full-frame copies end to end**: driver shim (`net_pkt_from_nbuf()`:
   nbuf → net_pkt), socket clone, `recv()` copy into the forwarding buffer,
   and the TX-ring write in `serial_data_tx()`.
5. **The ADR 0013 `SO_RCVBUF` = 32 KiB was inert.** Packet sockets queue
   `net_pkt` references with no receive-buffer accounting anywhere in
   `sockets_packet.c`; the effective queue bound is the net_buf pool, and
   under sustained bus backpressure frames drop at the shim's
   `K_MSEC(100)` allocation — the ADR 0011 failure mode. The intended burst
   buffer never existed.

Constraints:

- No public pre-L2 RX tap API exists in Zephyr/NCS (`net_if.h` exposes only
  multicast/address callbacks; the L2 pointer `net_if_dev.l2` is
  `const struct net_l2 * const`, fixed at interface registration by
  `NET_IF_INIT`). The packet socket is the only sanctioned catch-all, so a
  "direct" interception requires patching the L2 hook, not swapping an API.
- Swapping `net_if_dev.l2` to a wrapper struct would break every
  `net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)` identity check in the
  stack (`net_if_is_wifi()`, `net_if_get_first_by_type()`, ...).
- The registered L2 struct itself lives in RAM: `_net_l2_ETHERNET` at
  `0x20013760` in the `net_l2_area` section (load-once from flash at boot,
  verified in the nrf7002dk link map).
- EAPOL RX for wpa_supplicant is independent of this path: the supplicant
  glue registers an L3 handler (`ETH_NET_L3_REGISTER(EAPOL, ...)` →
  `eapol_recv()`, `zephyr/modules/hostap/src/supp_main.c`) that runs inside
  `ethernet_recv()`'s L3 dispatch. Frames the device keeps for itself must
  still reach that dispatch.
- The device runs no IP stack (`CONFIG_NET_IPV4/UDP/TCP/DHCPV4=n`): the
  stack drops every forwarded frame at L2/L3 anyway.

## Decision

Replace the socket-based RX forwarding in
`embedded80211/zephyr/device/wifi_data.c` with an **L2 receive tap**:

- **Install** (`wifi_rx_tap_install()`, `SYS_INIT(APPLICATION)`, after
  interface enumeration): patch the `recv` member of the Wi-Fi interface's
  registered L2 struct **in place** — one write at init, before RX flows.
  In-place patching preserves the L2 object's identity (all stack identity
  checks keep working) and replaces only `recv()`; `send()`, `enable()`,
  `get_flags()`, `alloc()` stay the stack's own. The original `recv` is saved
  in `wifi_rx_orig_recv`.
- **Tap** (`wifi_rx_tap_recv()`, runs in the net_tc RX thread before L2
  processing): for frames on `wifi_iface`, `wifi_rx_tap_consume()` applies
  the **unchanged** filter rules — runt/oversized length, carrier off, EAPOL,
  multicast, broadcast non-ARP/IP — with the same `DP_EV_RXF_*` counters in
  the same order. Host-bound frames are **consumed**: `net_pkt_ref()` +
  `k_fifo_put(&wifi_rx_fwd_q)` + return `NET_DROP` (the stack releases its
  reference via `processing_data()`'s unref; the frame never reaches
  `ethernet_recv()`, which would drop it anyway). Everything else is passed
  to `wifi_rx_orig_recv()` exactly as before — EAPOL still reaches
  wpa_supplicant through `ethernet_recv()`'s L3 dispatch.
- **Forwarding thread** (same thread, priority, and stack as before): drain
  `wifi_rx_fwd_q`, `net_pkt_read()` the frame into `wifi_rx_fwd_buffer`,
  `net_pkt_unref()` **before** the bus write (the write can block up to
  `SERIAL_TX_TIMEOUT_MS` under CDC-ACM backpressure; a queued frame must not
  hold a pool slot that long), then `serial_mux_send(SERIAL_TYPE_WIFI_DATA,
  ...)`.
- **Config**: drop `CONFIG_NET_SOCKETS_PACKET=y` from `nrf7002dk/prj.conf`
  and `nrf54lm20dk/prj.conf`; keep `CONFIG_NET_SOCKETS=y` (wpa_supplicant).
  The packet-socket code stays in the image regardless: `modules/hostap/Kconfig`
  selects `NET_SOCKETS_PACKET` for the hostapd `l2_packet` path (unused in
  station mode). The per-frame connection walk therefore remains (over an
  empty list) — removing it would require patching the hostap module and is
  not worth it.

### Original design (record for rollback)

The replaced implementation, in `wifi_data.c` (git history: the commit
before this ADR's code change):

- Gated by `#if defined(CONFIG_NET_SOCKETS_PACKET)` (a `#else` stub logged
  "Wi-Fi RX not forwarded" when unset).
- `wifi_rx_forward_thread_fn()` created a socket:
  `zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(ETH_P_ALL))`,
  `zsock_setsockopt(SO_RCVBUF, 32768)` (inert — see Context), bound
  `struct net_sockaddr_ll { .sll_family = NET_AF_PACKET, .sll_ifindex =
  net_if_get_by_iface(wifi_iface) }`.
- Loop: `zsock_recv()` into `wifi_rx_fwd_buffer` (EAGAIN → continue; other
  errors → `LOG_WRN` + `k_sleep(100 ms)`), silent skip for `len <
  sizeof(struct net_eth_hdr)`, then `DP_EV_RXF_RECV`, carrier check
  (`DP_EV_RXF_DROP_NOCAR`), and the EAPOL/multicast/broadcast filters
  (parsing the Ethernet header **from the copied buffer**, after recv),
  `DP_B_RXF`, then the `dp_region` + `serial_mux_send()` block identical to
  the new thread.
- `init_wifi_data()` started the thread unconditionally (the thread itself
  bailed out with `LOG_ERR` when `wifi_iface == NULL`).
- Board configs carried `CONFIG_NET_SOCKETS_PACKET=y` with the comment
  "Packet sockets: tap every Wi-Fi RX frame for host forwarding".

## Consequences

- **Per RX frame**: three full-frame copies instead of four (driver shim,
  forwarding-buffer read, TX-ring write); no per-frame clone allocation and
  no clone-timeout stall; no context lock/semaphore/syscall/`k_poll` cost on
  the device's forwarding path. Image size is essentially flat (+4 B flash,
  +32 B RAM on nrf7002dk) because the generic packet-socket code remains
  linked via the hostap select — the win is runtime, not footprint.
- **Reference contract**: the tap's `net_pkt_ref()` is released by the
  forwarding thread after the copy; the stack's reference is released by
  `processing_data()`'s `NET_DROP` unref. The queued frame is the original,
  unmutated (no L2 header pull), so the reader sees the complete frame.
- **Unchanged by design**: filter rules and counters, wire format, host
  side, thread model (the tap never blocks; the blocking bus write stays in
  the forwarding thread per `thread_priorities.h`).
- **Behavior deltas** (all intentional):
  - Carrier check happens at RX time instead of forward time (more accurate;
    same drop counters).
  - Frames larger than `WIFI_RX_FWD_BUF_SIZE` (1600 B) are dropped and
    logged instead of silently truncated to the buffer size (cannot occur
    with the 1500-byte Wi-Fi MTU).
  - Forwarded frames skip `ethernet_recv()`, so they no longer increment its
    RX error/unknown-protocol statistics; frames kept for the stack (EAPOL,
    multicast, ...) are unaffected.
- **Unchanged risk**: the queue bound is still the net_buf pool
  (`CONFIG_NET_PKT_RX_COUNT=16`, `CONFIG_NET_BUF_RX_COUNT=32`); sustained
  bus backpressure still drops frames at the shim allocation (ADR 0011
  mode) and the host transport retransmits. A dedicated staging queue that
  releases pool references at tap time (the burst absorption ADR 0013
  intended) remains future work if E2E numbers justify it — it requires the
  driver-level hook (option C in the 2026-12-15 analysis), i.e. an SDK
  patch.
- **SDK-upgrade watch item**: the in-place patch assumes the registered L2
  structs live in RAM (`net_l2_area`). If a future Zephyr/NCS moves them to
  a read-only section, the init write faults at boot — immediately visible,
  and the fix is to revisit the install mechanism (or roll back).
- **Validation status (2026-12-15)**: nrf7002dk (sysbuild, app + ipc_radio)
  and nrf54lm20dk build green on NCS v3.4.3 with Kconfig warnings identical
  to the pre-change baseline; tap symbols present in the link map. The
  protocol test suite does not compile `wifi_data.c` (it builds the
  multiplexer directly) and cannot run on macOS (POSIX arch is Linux-only),
  so it is unaffected. **No hardware validation yet** — on HW: WPA2 join
  (4-way handshake proves EAPOL still reaches wpa_supplicant), zperf E2E
  TX+RX, `DP_EV_RXF_*` counter sanity (RECV ≈ SENT + drops), multicast
  filter behavior, and bus-backpressure behavior under load.
- **Hardware validation (2026-12-16/17, nrf54lm20dk/nrf54lm20a + nRF7002
  EB II, trace fw, open test AP `E80211-DK-TEST` ch1)**:
  - **Join + E2E data ✓**: open-AP join (status=0, multiple sessions,
    including firmware auto-association at boot); downlink RX clean at
    1.65–1.79 Mbps sustained, up to 3.37 MB single runs, and a 1899-frame /
    2.80 MB run at full rate; uplink TX 322 Kbps (silent-fw baseline).
    Zero forwarded-frame drops in every healthy session.
  - **Counter sanity ✓**: identity `RECV = SENT + Σdrops` held on every
    read (Δ727=727+0; 1899=1899+0; 33=33+0; 30=30+0); byte counters
    consistent with forwarded payload (RXF 2.80 MB vs LTX 2.82 MB, delta =
    ACKs); CRC/SEQ/BUF/BADTYPE/SEND_FAIL all zero.
  - **Type slots ✓ cross-checked (2026-12-17)**: `dp_type_counts` @
    `0x2002b748` = `[WIFI_MGMT, WIFI_DATA, NET_IF_MGMT, HCI, THREAD,
    NET_OFFLOADING, AT_CMD, PROTOCOL_INFO, VSERIAL]` (serial.h enum,
    `DP_TYPE_SLOTS` = 9 sentinel); single call site `serial.c:503` counts
    host→radio frames (sequence-OK branch). 2026-12-17 session: MGMT=7,
    DATA=1170 (~81 B/frame = the host TCP-ACK channel — the host driver
    sends netdev TX as `E80211_WIFI_DATA`), NETIF=1. (The 2026-12-16
    note "slot 7 = wifi-data 1893" was a token-count mislabel: slot 1 =
    WIFI_DATA = 1893.)
  - **Bus backpressure under load ✓ quantified**: healthy full-RX windows
    show serial-write duty 44–54 % (`send_us` 2.2–2.7 s per 5 s,
    `write_max` 5.7–6.4 ms, 1276–1602 writes/window) with zero drops — the
    ADR 0011 pool-exhaustion mode did not trigger at 1.75 Mbps; the buffer
    A/B (counts ×2 vs +128 K heap) is the follow-up lever.
  - **EAPOL/WPA2 path — not exercised**: the test AP is open (no 4-way
    handshake; `DROP_EAPOL` = 0 throughout). WPA2-join validation remains
    open until a WPA2 network is used.
  - **Multicast filter — inconclusive (two attempts)**: (1) 2026-12-16
    dev-box `ping 224.0.0.1` produced no frames visible to the board (the
    AP does not appear to flood its own host's multicast back to stations);
    (2) 2026-12-17 passive watch (avahi-daemon running on the dev box,
    150 s) — `DROP_MCAST` stayed 0, but the board's radio was in the
    mode-E half-dead state (zero unicast delivery in the same window), so
    the probe is inconclusive rather than negative. Re-probe on a healthy
    radio: passive avahi watch first, third host if needed.
- **VALIDATION FAILED (2026-12-18)** — verdict superseding the acceptance:
  a same-rig A/B (`evidence-2026-12-18-pretap-battery-clean.txt`,
  `issues/06-tap-rework-datapath-wedge-verdict.md`) showed the tap fw kills
  the Wi-Fi datapath under sustained load (degraded first bulk → L2 silence
  while associated → occasional fw self-reset; 8–10 of 10 observed long
  runs dead), while pre-rework f3a3296 passed the FULL battery clean on the
  same rig ~19 h later (RX 926 Kbps @ 1.05× inflation, TX 332 Kbps, ping
  30/30, RX15 retry clean, 60 s idle survival, zero USB disconnects). The
  builds are config-identical (`.config` diff = 4 path-comment lines); the
  only functional delta is this rework (wifi_data.c). Ring forensics
  (boot #4) localize the wedge to RPU/companion data-path death — frames
  stop reaching the L2 tap (recv=0, all drop counters 0) while the app core
  is provably healthy at the transition (fwd thread 3.6 % send duty, no
  send fails, no TX-ring overflow logged, no exception, bus + association
  alive); the mode-A RPU error clusters are the same death with logging.
  The ✓ items above remain true for healthy windows — the tap fw reached
  1.62–1.79 Mbps before dying — but acceptance is rescinded pending
  mechanism resolution (forensic experiment in issues/06). The rollback
  path below is the conservative option; hardening items (flow control on
  nrf54lm20dk, serial_data_tx dead backpressure code, bounded tap queue)
  are tracked in issues/06 regardless of the revert decision.
- **Rollback**: revert the code change; re-add `CONFIG_NET_SOCKETS_PACKET=y`
  to both `prj.conf` files. The original design is recorded verbatim above.
  ADR 0013's `SO_RCVBUF` bullet is superseded by this ADR (the setting was
  inert); ADR 0011/0012/0013 remain valid for the bus/flow-control decisions
  they record.
