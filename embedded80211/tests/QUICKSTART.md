# Quick Start — Common Link Protocol Tests

## One-Minute Setup

```bash
cd embedded80211/tests   # from the repo root

# Build and run all tests (native_sim/native/64 — no QEMU needed)
./run_tests.sh
```

## What Gets Tested

✅ **Protocol Constants** (11 tests)
- Protocol version constant = 1
- Max payload = 4096 bytes
- Sequence numbers 0-15 (4-bit)
- 10 traffic types
- 4 error codes

✅ **Frame Structure** (13 tests)
- Frame header construction
- Sequence number encoding
- ACK frames (with/without errors)
- Payload length validation
- Endianness handling

✅ **Sequence Management** (3 tests)
- Wraparound at boundary (15→0)
- Header sequence field encode/decode
- Per-config independence

✅ **Error Handling** (16 tests)
- All 4 error codes
- Length validation (max 4096)
- Error ACK generation
- No-ACK flag behavior
- Error preservation across types

✅ **Bus Framing** (13 tests)
- Header encode/decode round-trip (exact wire layout)
- Sequence wrap and ACK/PROTOCOL_INFO layout
- TX/RX validation (length bounds, reserved bits, unknown type)
- CRC bit placement and CRC32C check value

✅ **BT H4 Validation** (3 tests)
- CMD length rule (4 + plen)
- ACL standard H4 length rule (5 + dlen) — regression cover
- CMD/ACL-only type filter

## Test Statistics

- **Total Tests:** 60 (7 suites)
- **Test Code:** ~1,319 lines
- **Assertions:** ~155
- **Time to Run:** <1 second

## Files Created

```
tests/
├── CMakeLists.txt              # Build configuration
├── prj.conf                    # Zephyr config (minimal)
├── app.overlay                 # Device tree (empty)
├── protocol_test.c             # Protocol constants (11 tests)
├── frame_parser_test.c         # Frame structure (13 tests)
├── sequence_number_test.c      # Sequence management (3 tests)
├── error_handling_test.c       # Error conditions (16 tests)
├── multiplexer_link_protocol_test.c  # Multiplexer routing (1 test)
├── bus_framing_test.c          # Bus framing primitives (13 tests)
├── bt_h4_validate_test.c       # H4 HCI validation (3 tests)
├── build_tests.sh              # Build helper script
├── run_tests.sh                # Run helper script
├── README.md                   # Full documentation
├── TEST_REFERENCE.md           # Test case reference
└── QUICKSTART.md               # This file
```

## Running Tests

### Option 1: Automated Script (Easiest)
```bash
cd tests
./run_tests.sh
```

### Option 2: Manual Build
```bash
source /path/to/ncs/env.sh
cd embedded80211/tests

west build -p always -d build -b native_sim/native/64 .
cd build/tests && west build -t run
```

### Option 3: Run Specific Suite
```bash
./build/tests/zephyr/zephyr.exe -test=bus_framing
./build/tests/zephyr/zephyr.exe -test=bt_h4_validate::test_acl_standard_length
./build/tests/zephyr/zephyr.exe -list
```

## Expected Output

```
SUITE PASS - 100.00% [protocol_core]: pass = 11, fail = 0, skip = 0, total = 11 duration = 0.000 seconds
... (one line per suite) ...
SUITE PASS - 100.00% [bt_h4_validate]: pass = 3, fail = 0, skip = 0, total = 3 duration = 0.000 seconds

PROJECT EXECUTION SUCCESSFUL
```

## Test Results Interpretation

| Result | Meaning | Action |
|--------|---------|--------|
| ✓ Passed | All assertions passed | None — protocol compliant |
| ✗ Failed | One+ assertions failed | Check AGENTS.md compliance |
| ⚠ Skipped | Test not run | Check dependencies |

## Debugging Failed Tests

### List Test Cases
```bash
./build/tests/zephyr/zephyr.exe -list
```

### Run Single Test
```bash
./build/tests/zephyr/zephyr.exe -test=frame_parsing::test_frame_endianness
```

### Enable Logging
```bash
cmake -B build -DCONFIG_LOG=y -DCONFIG_ZTEST_ASSERT_VERBOSE=y ...
```

## Troubleshooting

### Build Error: "serial/serial.h: No such file"
**Fix:** Build from the `embedded80211/tests` directory (the module include
paths are set by its CMakeLists):
```bash
pwd  # Should end in /embedded80211_serial/embedded80211/tests
```

### Build Error: "zephyr not found"
**Fix:** Set Zephyr environment
```bash
export ZEPHYR_BASE=/home/mikko/ncs/v3.4.3/zephyr
export ZEPHYR_SDK_INSTALL_DIR=/home/mikko/ncs/toolchains/197d1ad490/opt/zephyr-sdk
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
```

### Test Fails: "Sequence should wrap to 0 after max"
**Issue:** TX sequence counter not wrapping correctly
**Check:** sequence wrap logic and header sequence field handling in `sequence_number_test.c` and `serial.h`

## What Each Test File Tests

### protocol_test.c (11 tests)
Tests protocol-level constants and structures defined in `serial.h`:
- SERIAL_PROTOCOL_VERSION = 1
- SERIAL_MAX_PAYLOAD_LEN = 4096
- SEQUENCE_NUMBER_MAX = 15
- SerialType enum (10 types)
- ErrorType enum (4 types)
- SerialHeader bitfield structure

### frame_parser_test.c (13 tests)
Tests frame construction and wire format:
- Typical frame construction
- Min/max payload sizes
- Sequence encoding
- ACK frame generation
- No-ACK flag
- Direction bit (host/device)
- Reserved bit compliance
- Endianness

### sequence_number_test.c (3 tests)
Tests sequence number behavior invariants:
- Wraparound at 15
- Header sequence encode/decode
- Per-config independence

### error_handling_test.c (16 tests)
Tests error handling and validation:
- All 4 error codes
- Length boundary (4096 max)
- Error ACK generation
- Error preservation
- No-ACK flag preventing responses
- Errors for all traffic types

### bus_framing_test.c (13 tests)
Tests the host-side framing primitives in `bus.h`:
- Header round-trip and wire layout
- Sequence wrap, ACK/PROTOCOL_INFO layout
- TX/RX validation bounds
- CRC bit and CRC32C check value

### bt_h4_validate_test.c (3 tests)
Tests the device-side H4 packet validator:
- CMD 4+plen rule
- ACL standard H4 5+dlen rule (regression)
- CMD/ACL-only type filter

## Advanced Usage

### Custom Configuration
```bash
cd tests
cmake -B build \
  -DCONFIG_VSERIAL_RX_BUF_SIZE=512 \
  -DCONFIG_VSERIAL_TX_BUF_SIZE=512 \
  ...
```

### Filter Tests by Pattern
```bash
./build/tests/zephyr/zephyr.exe -test=sequence_numbers   # All sequence tests
./build/tests/zephyr/zephyr.exe -test=bus_framing::test_seq_wrap
```

## AGENTS.md Compliance

These tests verify compliance with embedded 802.11 serial requirements:

✅ Common Link Protocol
- Frame header ≤64 bits (32-bit tested)
- Traffic type field (4-bit)
- Payload length (≤4096 bytes)
- Sequence number (0-15, wrapping)
- Error codes (4 types, 2-bit field)

✅ Error Handling
- Incorrect sequence number
- Out of buffers
- Length too long
- Unrecognized command (→ LENGTH_TOO_LONG)

✅ Sequencing
- Sequence starts at 0
- Separate TX/RX counters (tested TX)
- Monotonic increment with wraparound
- Per AGENTS.md section: "Sequence Numbering"

## Next Steps

1. **Extend Protocol Tests:** Add RX sequence, frame parsing state machine
2. **Integration Tests:** Test with actual serial transport
3. **Performance Tests:** Measure throughput, latency
4. **Stress Tests:** Long-running with pattern variations

## Reference

- [README.md](README.md) — Full documentation
- [TEST_REFERENCE.md](TEST_REFERENCE.md) — All 60 test cases
- [AGENTS.md](../AGENTS.md) — Product requirements
- [serial.h](../zephyr/include/embedded80211/serial.h) — Protocol definitions

## Support

For issues or questions:
1. Check [TEST_REFERENCE.md](TEST_REFERENCE.md) for test details
2. Review [README.md](README.md) for advanced options
3. Verify [AGENTS.md](../AGENTS.md) compliance

---

**Happy Testing!** 🧪
