# ADR 0010: Process Wi-Fi RX inline for the perf E2E guest

- **Date**: 2026-12-08
- **Status**: accepted

## Context

The end-to-end Wi-Fi throughput test (`host/tests/run_e2e_wifi_perf.sh`) runs a
zperf guest under Renode, bridged to a real nRF7002 DK over the serial bus.
Under zperf TCP upload load the guest halted with a USAGE FAULT ("Illegal load
of EXC_RETURN into PC", PC=`0x7a`). The GDB-over-Renode hook
(`host/tests/tunnel_bus.py`, `E80211_GDB_PORT`) showed the net_tc RX
traffic-class thread being resumed from a corrupted context: its TCB saved-SP
pointed at untouched `0x7a` RAM, so the context restore loaded `0x7a` into the
program counter. That is upstream `net_tc`/scheduler behavior, which project
code must not patch (AGENTS.md).

Constraint: the guest must survive sustained TCP load by dropping packets, not
faulting, and its RX path must never enter the faulting deferred-thread resume.

## Decision

Process Wi-Fi RX inline on the dispatching context (the system workqueue that
runs `bus_rx_work`) instead of deferring to a net_tc RX traffic-class thread:
`CONFIG_NET_TC_RX_COUNT=0` in `host/prj.conf`. `net_tc_rx_is_immediate()` is
then true for every frame, so the whole L2->L4->DHCP chain and the inline TX
reply path — including `virt_wifi_l2_send()`'s ~1550-byte linearization buffer
(`CONFIG_VIRT_WIFI_MTU` 1536 + Ethernet header) — run on the workqueue. Size
every stack that can run that buffer above it:
`CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=16384`, `CONFIG_NET_TCP_WORKQ_STACK_SIZE=6144`.

## Consequences

- The perf E2E guest completes TX+RX under zperf TCP load without faulting.
- RX is inline on the workqueue; that stack must fit the full RX+TX chain
  (rationale recorded inline in `host/prj.conf`).
- The deferred net_tc RX TC-thread path is bypassed for this guest. Revisit if
  a future Zephyr/NCS fixes the context-restore fault.
- `CONFIG_NET_RX_STACK_SIZE` is retained but unused: no rx_stack is allocated
  when `NET_TC_RX_COUNT=0`.