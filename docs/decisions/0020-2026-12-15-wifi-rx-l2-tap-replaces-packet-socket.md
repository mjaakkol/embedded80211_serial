# ADR 0020: Wi-Fi RX host forwarding via L2 receive tap, not AF_PACKET socket

- **Date**: 2026-12-15
- **Status**: accepted (runtime validation pending hardware; see Consequences)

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
- **Rollback**: revert the code change; re-add `CONFIG_NET_SOCKETS_PACKET=y`
  to both `prj.conf` files. The original design is recorded verbatim above.
  ADR 0013's `SO_RCVBUF` bullet is superseded by this ADR (the setting was
  inert); ADR 0011/0012/0013 remain valid for the bus/flow-control decisions
  they record.
