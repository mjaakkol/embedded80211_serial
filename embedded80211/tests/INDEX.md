# Common Link Protocol Test Suite — Complete Index

## Overview

Comprehensive Zephyr unit test suite for the embedded 802.11 serial (cfg80211) common link protocol implementation. **60 test cases** across 7 suites covering protocol constants, frame structure, sequence behavior, error handling, multiplexer routing, bus framing primitives, and H4 HCI packet validation.

## Quick Links

- **[QUICKSTART.md](QUICKSTART.md)** — 1-minute setup, run tests now
- **[README.md](README.md)** — Full documentation, all details
- **[TEST_REFERENCE.md](TEST_REFERENCE.md)** — Complete test case catalog

## Test Suite Summary

```
Total Tests:        60 (7 suites)
Test Code:          1,319 lines
Expected Runtime:   <1 second
```

## Test Organization

### 1. Protocol Core Tests (11 tests)
**File:** `protocol_test.c`

Validates protocol-level constants and definitions:
- Protocol version 1 (4-bit sequence support)
- Max payload: 4096 bytes
- Sequence numbers: 0-15 with wraparound
- Traffic types: 10 total (7 supported)
- Error codes: 4 types (2-bit field)
- SerialHeader bitfield structure

**Key Tests:**
- `test_protocol_version` — Version constant check
- `test_max_payload_length` — 4096 bytes limit
- `test_sequence_number_max` — Wraps at 15
- `test_serial_type_enum_values` — All 10 types defined

---

### 2. Frame Parsing Tests (13 tests)
**File:** `frame_parser_test.c`

Tests frame construction, serialization, and validation:
- Frame header construction for all traffic types
- Payload length encoding (1, 64, 256, 512, 1024, 2048, 4096 bytes)
- Sequence number in frame headers
- ACK frame generation (with/without errors)
- No-ACK flag behavior
- Direction bit (host ↔ device)
- Reserved bits compliance
- Frame endianness (big-endian length field)

**Key Tests:**
- `test_construct_frame_header` — Typical frame
- `test_frame_max_payload` — 4096-byte limit
- `test_frame_typical_payloads` — Common sizes
- `test_construct_ack_frame` — Error-free ACK
- `test_ack_with_error` — ACK with error code

---

### 3. Sequence Number Tests (3 tests)
**File:** `sequence_number_test.c`

Tests sequence behavior invariants:
- Range enforcement (0-15, 4-bit field)
- Wraparound at boundary (15 → 0)
- Header field encode/decode
- Per-config independence

**Key Tests:**
- `test_sequence_wrap_math` — 15 → 0
- `test_sequence_field_encode_decode` — Header sequence field check
- `test_sequence_per_config_independence` — Independent config state

---

### 4. Multiplexer Link Protocol (1 test)
**File:** `multiplexer_link_protocol_test.c`

Single integrated test case for multiplexer behavior:
- Supported type mask includes protocol-info bit
- Unconfigured route fails with expected error
- Mock interface registration succeeds
- Routed send succeeds with payload/type/config integrity

---

### 5. Error Handling Tests (16 tests)
**File:** `error_handling_test.c`

---

Tests error codes, error responses, and error conditions:
- All error types (NO_ERROR=0, INCORRECT_SEQUENCE=1, OUT_OF_BUFFERS=2, LENGTH_TOO_LONG=3)
- 2-bit field enforcement
- Payload length boundary conditions (4096 max)
- Zero-length payload handling (ACKs only)
- Error ACK generation
- Error ACK sequence preservation
- No-ACK flag preventing responses
- Unrecognized command mapping (→ LENGTH_TOO_LONG)
- Errors for all traffic types

**Key Tests:**
- `test_error_types_defined` — 4 types exist
- `test_payload_length_boundary` — 4096 limit
- `test_ack_contains_error` — Error in ACK
- `test_error_ack_preserves_sequence` — Sequence preserved
- `test_error_all_types` — All types support errors

---

### 6. Bus Framing Tests (13 tests)
**File:** `bus_framing_test.c`

Tests the host-side link-protocol framing primitives in `<embedded80211/bus.h>` (pure functions, no hardware; mirrors the cli_test MockPort unit tests):
- Header encode/decode round-trip with exact wire bit layout (big-endian length)
- Sequence wrap (15 → 0) via `bus_seq_next`
- ACK frame and PROTOCOL_INFO response layout
- TX validation: zero length only for PROTOCOL_INFO; oversize rejected (-EMSGSIZE)
- RX validation: reserved bits, unknown type, oversize length
- Host/device header agreement (encoded frame accepted by the device validator)
- CRC bit placement (byte1 bit 0) and CRC32C check value (0xE3069283)

**Key Tests:**
- `test_header_roundtrip` — All fields survive encode→decode
- `test_frame_crc_check_value` — CRC32C pinned check value
- `test_host_device_header_agreement` — Encoded frame accepted by device validator

---

### 7. BT H4 Validation Tests (3 tests)
**File:** `bt_h4_validate_test.c`

Tests the device-side H4 packet validator (`device/bt_h4_validate.c`):
- CMD packets: length must equal `4 + plen`
- ACL packets: standard H4 length `5 + dlen` — regression cover for the ACL off-by-one (the pre-fix firmware required `6 + dlen` and rejected every standard ACL packet)
- Only CMD and ACL accepted on the host→device path

**Key Tests:**
- `test_acl_standard_length` — 5+dlen accepted, ±1 byte rejected
- `test_unsupported_types` — SCO/EVT/ISO/unknown rejected

## File Structure

```
tests/
├── SOURCE FILES (1,319 lines of test code)
│   ├── protocol_test.c              (191 lines, 11 tests)
│   ├── frame_parser_test.c          (250 lines, 13 tests)
│   ├── sequence_number_test.c       (56 lines, 3 tests)
│   ├── error_handling_test.c        (301 lines, 16 tests)
│   ├── multiplexer_link_protocol_test.c (121 lines, 1 test)
│   ├── bus_framing_test.c           (297 lines, 13 tests)
│   └── bt_h4_validate_test.c        (103 lines, 3 tests)
│
├── BUILD CONFIGURATION
│   ├── CMakeLists.txt               Zephyr build system
│   ├── prj.conf                     Minimal Zephyr config
│   ├── app.overlay                  Device tree (empty)
│   ├── build_tests.sh               Build helper script
│   └── run_tests.sh                 Build + run helper (native_sim/native/64)
│
└── DOCUMENTATION
    ├── INDEX.md                     This file
    ├── QUICKSTART.md                → Start here
    ├── README.md                    → Full details
    └── TEST_REFERENCE.md            → Test catalog
```

---

## Getting Started

### 1-Minute Setup
```bash
cd embedded80211/tests   # from the repo root
./run_tests.sh
```

### Manual Setup
```bash
source /path/to/ncs/env.sh   # NCS v3.4.3 (sets ZEPHYR_BASE etc.)
cd embedded80211/tests
west build -p always -d build -b native_sim/native/64 .
cd build/tests && west build -t run
```

### Run Specific Tests
```bash
# One suite
./build/tests/zephyr/zephyr.exe -test=bus_framing

# One test case
./build/tests/zephyr/zephyr.exe -test=bt_h4_validate::test_acl_standard_length

# List all test cases
./build/tests/zephyr/zephyr.exe -list
```

---

## Test Coverage Map

### By AGENTS.md Requirement

| Requirement | Protocol | Frames | Seq | Error | Status |
|---|---|---|---|---|---|
| Frame header ≤64 bits | ✓ | ✓ | — | — | ✅ |
| Traffic types (10) | ✓ | ✓ | ✓ | ✓ | ✅ |
| Payload max 4096 | ✓ | ✓ | — | ✓ | ✅ |
| Sequence 0-15 wrap | ✓ | ✓ | ✓ | — | ✅ |
| Error codes (4, 2-bit) | ✓ | ✓ | — | ✓ | ✅ |
| ACK with error | — | ✓ | — | ✓ | ✅ |
| No-ACK flag | — | ✓ | — | ✓ | ✅ |
| Direction bit | — | ✓ | — | — | ✅ |
| Reserved = 0 | — | ✓ | — | — | ✅ |
| Protocol info | ✓ | — | — | — | 🟡 Partial |
| RX sequence | — | — | 🟡 TX only | — | 🟡 Partial |

**Legend:** ✅ Tested | 🟡 Partial | ❌ Not tested

---

## Documentation Hierarchy

### For Quick Start (5 min)
→ [QUICKSTART.md](QUICKSTART.md)
- Run tests immediately
- Understand output
- Debug common issues

### For Full Understanding (15 min)
→ [README.md](README.md)
- Test organization
- All test files explained
- Build instructions
- Advanced options

### For Reference (lookup)
→ [TEST_REFERENCE.md](TEST_REFERENCE.md)
- All 60 test cases cataloged
- Test IDs (PRO-001, etc.)
- Assertions in each test
- Coverage matrix

---

## Test Statistics

### Code Volume
```
Source Code:        1,319 lines (7 test files)
Configuration:       ~50 lines (CMakeLists, prj.conf, app.overlay)
```

### Test Breakdown
```
Protocol Core:       11 tests (18%)
Frame Parsing:       13 tests (22%)
Sequence:             3 tests ( 5%)
Multiplexer:          1 test  ( 2%)
Error Handling:      16 tests (27%)
Bus Framing:         13 tests (21%)
BT H4 Validation:     3 tests ( 5%)
                  ─────────────
Total:               60 tests (100%)
```

### Assertions per Suite
```
Protocol Core:       36 assertions
Frame Parsing:       16 assertions
Sequence:             4 assertions
Multiplexer:         17 assertions
Error Handling:      17 assertions
Bus Framing:         55 assertions
BT H4 Validation:    10 assertions
                  ─────────────
Total:              155 assertions
```

---

## Supported Boards

- ✅ **native_sim/native/64** (default via `run_tests.sh`; runs on the host, no QEMU or 32-bit multilib needed)
- ✅ **QEMU boards** (e.g. `qemu_cortex_m3`, if Zephyr is configured for them)
- ✅ **Hardware boards** (nrf7002dk, nrf52840dk, etc.)

Note: Tests only use Zephyr core APIs and pure protocol functions, no hardware drivers needed.

---

## Dependencies

- **NCS v3.4.3** (Zephyr 4.4.2, or compatible)
- **CMake 3.20+**
- **Zephyr SDK**
- **ztest** (built into Zephyr)

Set environment:
```bash
export ZEPHYR_BASE=/home/mikko/ncs/v3.4.3/zephyr
export ZEPHYR_SDK_INSTALL_DIR=/home/mikko/ncs/toolchains/197d1ad490/opt/zephyr-sdk
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
```

---

## Expected Output

### Successful Run
```
SUITE PASS - 100.00% [protocol_core]: pass = 11, fail = 0, skip = 0, total = 11 duration = 0.000 seconds
SUITE PASS - 100.00% [frame_parsing]: pass = 13, fail = 0, skip = 0, total = 13 duration = 0.000 seconds
SUITE PASS - 100.00% [sequence_numbers]: pass = 3, fail = 0, skip = 0, total = 3 duration = 0.000 seconds
SUITE PASS - 100.00% [multiplexer_link_protocol]: pass = 1, fail = 0, skip = 0, total = 1 duration = 0.000 seconds
SUITE PASS - 100.00% [error_handling]: pass = 16, fail = 0, skip = 0, total = 16 duration = 0.000 seconds
SUITE PASS - 100.00% [bus_framing]: pass = 13, fail = 0, skip = 0, total = 13 duration = 0.000 seconds
SUITE PASS - 100.00% [bt_h4_validate]: pass = 3, fail = 0, skip = 0, total = 3 duration = 0.000 seconds

PROJECT EXECUTION SUCCESSFUL
```

### Filtering Output
```bash
# Suite summary only
./build/tests/zephyr/zephyr.exe | grep SUITE
```

---

## Common Issues & Solutions

| Issue | Cause | Solution |
|---|---|---|
| "serial/serial.h not found" | Wrong directory | Build from `embedded80211/tests` (`./run_tests.sh`) |
| "zephyr not found" | Missing env | Set `ZEPHYR_BASE` |
| "cmake not found" | NCS not in PATH | Use full paths in scripts |
| Tests fail | Protocol change | Check [AGENTS.md](../AGENTS.md) |
| Slow build | First build | Incremental builds are fast |

See [QUICKSTART.md](QUICKSTART.md) for detailed troubleshooting.

---

## Next Steps

After running tests successfully:

1. **Explore Test Details** → [TEST_REFERENCE.md](TEST_REFERENCE.md)
2. **Understand Protocol** → [../AGENTS.md](../AGENTS.md)
3. **Extend Tests** → Add integration/performance tests
4. **Integration Testing** → Test with actual serial transport

---

## Test Case IDs Reference

### Protocol Core (11 tests)
PRO-001 through PRO-011

### Frame Parsing (13 tests)
FRM-001 through FRM-013

### Sequence Numbers (3 tests)
SEQ-001 through SEQ-003

### Error Handling (16 tests)
ERR-001 through ERR-016

### Multiplexer Link Protocol (1 test)
MUX-001

### Bus Framing (13 tests)
BF-001 through BF-013

### BT H4 Validation (3 tests)
H4V-001 through H4V-003

Full details → [TEST_REFERENCE.md](TEST_REFERENCE.md)

---

## Version Information

- **Test Suite Version:** 1.1
- **Protocol Version Tested:** 1
- **AGENTS.md Version:** Current (as of project start)
- **Zephyr Version:** 4.4.2 (NCS v3.4.3)
- **Last Updated:** December 10, 2026

---

## Contributing

To add new tests:

1. Choose appropriate test file (or create new one)
2. Add ZTEST(suite_name, test_function_name) macro
3. Use zassert_* macros for assertions
4. Update [TEST_REFERENCE.md](TEST_REFERENCE.md) with new test ID
5. Run full test suite to verify

See [README.md](README.md) for detailed guidelines.

---

## License

Tests follow the same license as the main project (see parent LICENSE file).

---

## Support & Documentation

- **Quick Start:** [QUICKSTART.md](QUICKSTART.md)
- **Full Docs:** [README.md](README.md)
- **Test Reference:** [TEST_REFERENCE.md](TEST_REFERENCE.md)
- **Protocol Spec:** [../AGENTS.md](../AGENTS.md)
- **Protocol Implementation:** [../zephyr/include/embedded80211/serial.h](../zephyr/include/embedded80211/serial.h)

---

**Last Updated:** December 10, 2026
**Status:** ✅ Ready for use
**Test Count:** 60 tests (7 suites)
**Expected Runtime:** <1 second
