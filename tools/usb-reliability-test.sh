#!/usr/bin/env bash
# USB CDC-ACM reliability test for the nRF7002 DK echo app.
#
# Usage:
#   tools/usb-reliability-test.sh <port> [iterations]
#
#   <port>        Serial device path (e.g. /dev/ttyACM2)
#   [iterations]  Number of times to run the full block-size sweep (default 1)
#
# Runs cli_test serial-test for 128/512/1024/2048-byte blocks.
# Exits 0 only if every iteration of every block size passes.
# Output is timestamped for trace analysis by agentic harnesses.

set -euo pipefail

if [ $# -lt 1 ]; then
    echo "Usage: $0 <port> [iterations]" >&2
    exit 2
fi

PORT="$1"
ITERATIONS="${2:-1}"
BLOCK_SIZES=(128 512 1024 2048)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CLI_TEST_BIN="$SCRIPT_DIR/../cli_test/target/release/cli_test"

if [ ! -x "$CLI_TEST_BIN" ]; then
    echo "ERROR: cli_test binary not found at $CLI_TEST_BIN" >&2
    echo "Build it with: cd cli_test && cargo build --release" >&2
    exit 2
fi

if [ ! -e "$PORT" ]; then
    echo "ERROR: port $PORT does not exist" >&2
    exit 2
fi

timestamp() {
    date '+%Y-%m-%dT%H:%M:%S.%3N%z'
}

TOTAL=0
PASSED=0
FAILED=0

echo "=== USB Reliability Test ==="
echo "Port:       $PORT"
echo "Iterations: $ITERATIONS"
echo "Blocks:     ${BLOCK_SIZES[*]}"
echo "Started:    $(timestamp)"
echo ""

for iter in $(seq 1 "$ITERATIONS"); do
    echo "--- Iteration $iter/$ITERATIONS ---"
    for size in "${BLOCK_SIZES[@]}"; do
        TOTAL=$((TOTAL + 1))
        TS_START=$(timestamp)
        if "$CLI_TEST_BIN" --port "$PORT" serial-test --length "$size" 2>&1; then
            TS_END=$(timestamp)
            echo "[$TS_START] PASS  ${size}B  (iter $iter)  [$TS_END]"
            PASSED=$((PASSED + 1))
        else
            RC=$?
            TS_END=$(timestamp)
            echo "[$TS_START] FAIL  ${size}B  (iter $iter)  rc=$RC  [$TS_END]"
            FAILED=$((FAILED + 1))
        fi
    done
done

echo ""
echo "=== Summary ==="
echo "Total:   $TOTAL"
echo "Passed:  $PASSED"
echo "Failed:  $FAILED"
echo "Ended:   $(timestamp)"

if [ "$FAILED" -gt 0 ]; then
    echo "RESULT: FAIL"
    exit 1
fi

echo "RESULT: PASS"
exit 0
