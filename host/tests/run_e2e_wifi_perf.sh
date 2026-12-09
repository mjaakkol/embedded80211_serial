#!/usr/bin/env bash
# Wi-Fi performance (throughput) E2E harness.
#
# Builds the host app with the zperf perf test (CONFIG_HOST_TEST_PERF_ENABLED),
# launches Renode + the bus bridge against the real nRF7002 DK, runs an iperf2
# server on the host development machine, and measures TX (upload) / RX
# (download) throughput over the Wi-Fi data path. Appends a row to
# docs/wifi_performance_results.{md,csv} and applies a rolling-average
# regression gate (>15% drop vs. the last 5 runs for the board+protocol).
#
# zperf implements the iperf **v2** protocol, so the host must run `iperf`
# (v2), NOT `iperf3` (they are not wire-compatible).
#
# Usage:
#   E2E_SSID=... E2E_PSK=... ./tests/run_e2e_wifi_perf.sh [options] [board_port]
#
# Options:
#   --server-ip IP      host LAN IP the board reaches (default: auto-detect)
#   --board NAME        board label for reporting (default: nrf7002dk)
#   --duration SEC      per-test duration (default: 10)
#   --protocol P        tcp | udp | both (default: tcp)
#   --enable-perf       required: run the iPerf TX/RX throughput measurement
#   --reset             also reset the board over J-Link SWD before running
#                       (off by default — the SWD reset leaves the nRF7002
#                       data path unresponsive for minutes; prefer a power
#                       cycle for stale state)
#   --rate-kbps N       cap the guest TX rate (default 0 = unlimited). The
#                       device CDC-ACM TX ring (4 KiB) silently drops bytes
#                       when full on firmware without the ADR 0011 flow-control
#                       fix; bursty host drains (serial-over-TCP bridges, busy
#                       LANs) then corrupt the bus stream and wedge the link.
#                       Rate-limit (e.g. 50) until the board is reflashed with
#                       the fix. See docs/troubleshooting/nrf7002dk-link-wedge.md
#   board_port          board bus port (default: auto-detect via PROTOCOL_INFO)
#
# Credentials are build-time only (E2E_SSID / E2E_PSK); never committed.
set -uo pipefail

TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRIPT_DIR="$(cd "$TESTS_DIR/.." && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
DOCS_DIR="$REPO_DIR/docs"
CSV="$DOCS_DIR/wifi_performance_results.csv"
MD="$DOCS_DIR/wifi_performance_results.md"
BUILD_DIR="$REPO_DIR/build/host-perf"
CONSOLE_LOG=/tmp/e80211-host-perf-console.log

TX_PORT=5001
RX_PORT=5002

# --- defaults ---
SERVER_IP=""
BOARD="nrf7002dk"
DURATION=10
PROTO="tcp"
RATE_KBPS=0
ENABLE_PERF=0
DO_RESET=0
BOARD_PORT=""

# --- parse arguments ---
while [ $# -gt 0 ]; do
	case "$1" in
		--server-ip)  SERVER_IP="$2"; shift 2 ;;
		--board)      BOARD="$2"; shift 2 ;;
		--duration)   DURATION="$2"; shift 2 ;;
		--protocol)   PROTO="$2"; shift 2 ;;
		--rate-kbps)  RATE_KBPS="$2"; shift 2 ;;
		--enable-perf) ENABLE_PERF=1; shift ;;
		--reset)      DO_RESET=1; shift ;;
		-h|--help)    awk 'NR>1 && /^#/ {sub(/^#[ ]?/, ""); print; next} NR>1 {exit}' "${BASH_SOURCE[0]}"; exit 0 ;;
		*)            BOARD_PORT="$1"; shift ;;
	esac
done

case "$PROTO" in
	tcp|udp|both) ;;
	*) echo "ERROR: --protocol must be tcp, udp, or both (got '$PROTO')" >&2; exit 1 ;;
esac

# Active protocol list (the guest runs them in this order: tcp then udp).
PROTO_LIST=""
[ "$PROTO" = "tcp" ] || [ "$PROTO" = "both" ] && PROTO_LIST="$PROTO_LIST tcp"
[ "$PROTO" = "udp" ] || [ "$PROTO" = "both" ] && PROTO_LIST="$PROTO_LIST udp"

# The throughput measurement generates real network traffic and builds test
# firmware, so gate it behind an explicit opt-in.
if [ "$ENABLE_PERF" -ne 1 ]; then
	echo "run_e2e_wifi_perf.sh measures Wi-Fi TX/RX throughput (iperf2 + zperf)." >&2
	echo "Pass --enable-perf to run it, e.g.:" >&2
	echo "  E2E_SSID=... E2E_PSK=... ./tests/run_e2e_wifi_perf.sh --enable-perf --protocol tcp" >&2
	echo "See --help for all flags." >&2
	exit 1
fi

# --- NCS environment ---
if [ -f /home/mikko/ncs/env.sh ]; then
	source /home/mikko/ncs/env.sh
elif [ -f /opt/nordic/ncs/v3.4.1/zephyr/zephyr-env.sh ]; then
	source /opt/nordic/ncs/v3.4.1/zephyr/zephyr-env.sh
else
	echo "ERROR: NCS environment not found" >&2
	exit 1
fi

# --- credentials (build-time only) ---
SSID="${E2E_SSID:-}"
PSK="${E2E_PSK:-}"
if [ -z "$SSID" ]; then
	echo "ERROR: E2E_SSID not set; Wi-Fi credentials are build-time only." >&2
	exit 1
fi

# --- iperf v2 check (zperf is not iperf3-compatible) ---
if ! command -v iperf >/dev/null 2>&1; then
	echo "ERROR: iperf (v2) not found. zperf speaks the iperf2 protocol;" >&2
	echo "       iperf3 is NOT wire-compatible. Install iperf v2, e.g.:" >&2
	echo "         Fedora:           sudo dnf install -y iperf" >&2
	echo "         Debian/Ubuntu:    sudo apt-get install -y iperf" >&2
	echo "         macOS (Homebrew): brew install iperf2" >&2
	exit 1
fi

# --- server IP (host LAN address the board's AP can reach) ---
if [ -z "$SERVER_IP" ]; then
	SERVER_IP="$(ip -4 route get 1.1.1.1 2>/dev/null \
		| awk '{for(i=1;i<=NF;i++) if($i=="src"){print $(i+1); exit}}')"
	[ -z "$SERVER_IP" ] && SERVER_IP="$(ipconfig getifaddr en0 2>/dev/null)"
fi
if [ -z "$SERVER_IP" ]; then
	echo "ERROR: could not auto-detect the host IP; pass --server-ip" >&2
	exit 1
fi

# --- board bus port ---
if [ -z "$BOARD_PORT" ]; then
	BOARD_PORT="$(python3 "$TESTS_DIR/find_bus_port.py" 2>/dev/null)"
fi
if [ -z "$BOARD_PORT" ]; then
	echo "ERROR: no board bus port found; pass it as the last argument" >&2
	exit 1
fi

# --- teardown: always reap iperf servers + the Renode harness ---
IPERF_PIDS=""
HARNESS_PID=""
cleanup() {
	for pid in $IPERF_PIDS; do kill "$pid" 2>/dev/null || true; done
	[ -n "$HARNESS_PID" ] && kill "$HARNESS_PID" 2>/dev/null || true
}
trap cleanup EXIT

# --- Optional board reset via J-Link SWD (--reset). Off by default: an SWD
# reset leaves the nRF7002 data path unresponsive for minutes (Wi-Fi connect
# is rejected, and DHCP times out even after the supported-types mask has
# recovered), while the board works fine without it. For stale state prefer a
# physical power cycle over an SWD reset. ---
if [ "$DO_RESET" -eq 1 ] && command -v JLinkExe &>/dev/null; then
	cat > /tmp/e80211-reset.jlink <<'JL'
si SWD
speed 1000
connect
r
g
exit
JL
	for attempt in 1 2 3; do
		timeout 30 JLinkExe -device nRF5340 -SelectEmuBySN 852000646 \
			-CommandFile /tmp/e80211-reset.jlink >/dev/null 2>&1 || true
		for _ in $(seq 1 9); do [ -e "$BOARD_PORT" ] && break; sleep 5; done
		[ -e "$BOARD_PORT" ] && break
	done
	[ -e "$BOARD_PORT" ] || echo "WARNING: board port $BOARD_PORT missing" >&2
fi

# --- build the perf app ---
cd "$SCRIPT_DIR"
rm -f "$CONSOLE_LOG"
echo "== Building host app (perf) for protocol=$PROTO duration=${DURATION}s =="
west build -d "$BUILD_DIR" -s . -b renode_cortex_m33 --no-sysbuild -- \
	-DCONFIG_HOST_TEST_PERF_ENABLED=y \
	-DCONFIG_HOST_TEST_WIFI_SSID="\"$SSID\"" \
	-DCONFIG_HOST_TEST_WIFI_PSK="\"$PSK\"" \
	-DCONFIG_HOST_TEST_PERF_SERVER_IP="\"$SERVER_IP\"" \
	-DCONFIG_HOST_TEST_PERF_PORT="$TX_PORT" \
	-DCONFIG_HOST_TEST_PERF_RX_PORT="$RX_PORT" \
	-DCONFIG_HOST_TEST_PERF_DURATION_S="$DURATION" \
	-DCONFIG_HOST_TEST_PERF_PROTO="\"$PROTO\"" \
	-DCONFIG_HOST_TEST_PERF_RATE_KBPS="$RATE_KBPS" \
	-DCONFIG_NET_ZPERF_MAX_PACKET_SIZE=1500 || { echo "BUILD FAIL"; exit 1; }

# --- wait helpers ---
wait_for() { # <marker> <timeout_s>
	local marker="$1" timeout="${2:-150}" elapsed=0
	while [ "$elapsed" -lt "$timeout" ]; do
		grep -q "$marker" "$CONSOLE_LOG" 2>/dev/null && return 0
		# A guest crash or explicit failure means the marker will never
		# arrive; stop early so the caller reports the real reason instead
		# of idling out the full timeout.
		grep -qE "PERF: FAIL|Halting system|ZEPHYR FATAL" "$CONSOLE_LOG" 2>/dev/null && return 1
		sleep 1
		elapsed=$((elapsed + 1))
	done
	return 1
}

# --- start the iperf2 server(s) for TX (the guest uploads to us) ---
for p in $PROTO_LIST; do
	if [ "$p" = "udp" ]; then
		iperf -s -p "$TX_PORT" -u > "/tmp/iperf_server_${p}.log" 2>&1 &
	else
		iperf -s -p "$TX_PORT" > "/tmp/iperf_server_${p}.log" 2>&1 &
	fi
	IPERF_PIDS="$IPERF_PIDS $!"
done
echo "== iperf2 server(s) up on port $TX_PORT (pids:$IPERF_PIDS) =="
sleep 1

# --- launch Renode + the bus bridge ---
E80211_HOST_ELF="$BUILD_DIR/zephyr/zephyr.elf" \
E80211_CONSOLE_LOG="$CONSOLE_LOG" \
	./run_renode.sh "$BOARD_PORT" > /dev/null 2>&1 &
HARNESS_PID=$!
echo "== Renode launched (harness pid $HARNESS_PID); waiting for guest =="

# Wait for the guest to be ready; abort early if it reports PERF: FAIL
# (e.g. connect rejected) instead of idling out the full READY timeout.
guest_ready=0
for _ in $(seq 1 180); do
	if grep -q "PERF: READY" "$CONSOLE_LOG" 2>/dev/null; then
		guest_ready=1
		break
	fi
	if grep -q "PERF: FAIL" "$CONSOLE_LOG" 2>/dev/null; then
		break
	fi
	sleep 1
done
if [ "$guest_ready" -ne 1 ]; then
	echo "FAIL: guest did not reach PERF: READY (see $CONSOLE_LOG)"
	grep "PERF: FAIL" "$CONSOLE_LOG" 2>/dev/null | tail -1
	exit 1
fi
GUEST_IP="$(grep 'PERF: READY ip=' "$CONSOLE_LOG" | tail -1 \
	| sed 's/.*READY ip=\([0-9.]*\).*/\1/')"
echo "== Guest ready: ip=$GUEST_IP server=$SERVER_IP =="

# --- coordinate the RX (download) sessions: the guest is the iperf server ---
for p in $PROTO_LIST; do
	if ! wait_for "PERF: RX PROTOCOL=$p PORT=$RX_PORT LISTENING" 120; then
		echo "FAIL: guest RX ($p) server never came up:"
		grep -E "PERF: FAIL|Halting system|ZEPHYR FATAL" "$CONSOLE_LOG" 2>/dev/null | tail -1
		exit 1
	fi
	echo "== RX $p: host iperf client -> $GUEST_IP:$RX_PORT for ${DURATION}s =="
	if [ "$p" = "udp" ]; then
		timeout 120 iperf -u -c "$GUEST_IP" -p "$RX_PORT" -t "$DURATION" -b 100M \
			> "/tmp/iperf_client_${p}.log" 2>&1
	else
		timeout 120 iperf -c "$GUEST_IP" -p "$RX_PORT" -t "$DURATION" \
			> "/tmp/iperf_client_${p}.log" 2>&1
	fi
done

# --- The guest's zperf RX session completes only on a clean client EOF;
# over the bridge that FIN can be lost, leaving the session hanging and the
# guest's final "PERF: OK" marker absent. The RX rate is therefore taken from
# the iperf client (which always finishes) below, preferring the guest's own
# report when it does arrive. Renode is torn down after recording, so the
# hung guest session is harmless. ---

# --- extract throughput (kbps) per protocol ---
extract_kbps() { # <direction> <proto>
	grep "PERF: $1 PROTOCOL=$2 KBPS=" "$CONSOLE_LOG" | tail -1 \
		| sed 's/.*KBPS=\([0-9]*\).*/\1/'
}

# Parse the RX rate from the iperf client log (the reliable fallback when the
# guest's zperf RX session hangs). Matches the final summary line, e.g.:
#   [  1] 0.00-20.34 sec   148 KBytes  59.8 Kbits/sec
extract_rx_client_kbps() { # <proto>
	local log="/tmp/iperf_client_$1.log"
	[ -f "$log" ] || { echo ""; return; }
	local line val unit mult
	line="$(grep -E 'sec .*[KMG]bits/sec' "$log" | tail -1)"
	[ -z "$line" ] && { echo ""; return; }
	val="$(echo "$line" | grep -oE '[0-9.]+ [KMG]bits/sec' | tail -1 | awk '{print $1}')"
	unit="$(echo "$line" | grep -oE '[0-9.]+ [KMG]bits/sec' | tail -1 | awk '{print $2}')"
	case "$unit" in
		Mbits/sec) mult=1000 ;;
		Kbits/sec) mult=1 ;;
		Gbits/sec) mult=1000000 ;;
		*) echo ""; return ;;
	esac
	awk "BEGIN{printf \"%d\", $val*$mult}"
}

TIMESTAMP="$(date '+%Y-%m-%d %H:%M:%S %Z')"
STATUS="PASS"
mkdir -p "$DOCS_DIR"

# Initialize the CSV header if this is the first run.
if [ ! -f "$CSV" ]; then
	echo "timestamp,board,protocol,tx_kbps,rx_kbps,status" > "$CSV"
fi

REGRESSION_WARN=""
for p in $PROTO_LIST; do
	TX_KBPS="$(extract_kbps TX "$p")"
	RX_KBPS="$(extract_kbps RX "$p")"
	# Prefer the guest's zperf RX report; fall back to the iperf client's
	# measurement when the guest session hung (client FIN lost over bridge).
	[ -z "$RX_KBPS" ] && RX_KBPS="$(extract_rx_client_kbps "$p")"
	[ -z "$TX_KBPS" ] && TX_KBPS=0
	[ -z "$RX_KBPS" ] && RX_KBPS=0
	if [ "$TX_KBPS" -eq 0 ] || [ "$RX_KBPS" -eq 0 ]; then
		echo "FAIL: no throughput measured (TX=$TX_KBPS RX=$RX_KBPS kbps)"
		exit 1
	fi

	# Regression gate: rolling average of the last 5 prior runs (board+proto).
	BASELINE="$(awk -F, -v board="$BOARD" -v proto="$(echo "$p" | tr a-z A-Z)" '
		NR > 1 && $2 == board && $3 == proto { printf "%s,%s\n", $4, $5 }' "$CSV" \
		| tail -5 \
		| awk -F, '{ tx += $1; rx += $2; n++ }
			  END { if (n > 0) printf "%.0f,%.0f", tx/n, rx/n; else print "" }')"

	echo "$TIMESTAMP,$BOARD,$(echo "$p" | tr a-z A-Z),$TX_KBPS,$RX_KBPS,$STATUS" >> "$CSV"

	# Markdown table row.
	if [ ! -f "$MD" ]; then
		{
			echo "# Wi-Fi Performance Results"
			echo
			echo "Auto-generated by \`host/tests/run_e2e_wifi_perf.sh\`. Newest runs appended last."
			echo
			echo "| Timestamp | Board | TX (kbps) | RX (kbps) | Protocol / Status |"
			echo "|-----------|-------|-----------|-----------|-------------------|"
		} > "$MD"
	fi
	PROTO_LABEL="$(echo "$p" | tr a-z A-Z)"
	echo "| $TIMESTAMP | $BOARD | $TX_KBPS | $RX_KBPS | $PROTO_LABEL - $STATUS |" >> "$MD"

	# Compare against the baseline (if we have one).
	if [ -n "$BASELINE" ]; then
		B_TX="${BASELINE%,*}"
		B_RX="${BASELINE#*,}"
		WARN=""
		if [ "$B_TX" -gt 0 ] && [ "$TX_KBPS" -lt $((B_TX * 85 / 100)) ]; then
			WARN="$WARN TX ${B_TX}->${TX_KBPS} kbps"
		fi
		if [ "$B_RX" -gt 0 ] && [ "$RX_KBPS" -lt $((B_RX * 85 / 100)) ]; then
			WARN="$WARN RX ${B_RX}->${RX_KBPS} kbps"
		fi
		[ -n "$WARN" ] && REGRESSION_WARN="$REGRESSION_WARN
  [$p]$WARN (>15% below the 5-run average)"
	fi
done

echo
echo "================ PERFORMANCE RESULTS ================"
for p in $PROTO_LIST; do
	echo "  $p: TX=$(extract_kbps TX "$p") kbps  RX=$(extract_kbps RX "$p") kbps"
done
echo "======================================================"
echo "Appended to: $CSV"
echo "           $MD"
if [ -n "$REGRESSION_WARN" ]; then
	echo "WARNING: throughput regression detected:$REGRESSION_WARN"
fi

# Clean up the Renode harness now that the run is complete.
kill "$HARNESS_PID" 2>/dev/null || true
HARNESS_PID=""
for pid in $IPERF_PIDS; do kill "$pid" 2>/dev/null || true; done
IPERF_PIDS=""

echo "PERF E2E PASS"