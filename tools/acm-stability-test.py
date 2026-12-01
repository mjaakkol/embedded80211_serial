#!/usr/bin/env python3
"""USB CDC-ACM stability test for the usb_acm_test echo app.

Purpose: determine whether the echo app survives past the ~4-minute
hardware-watchdog window that resets the main nrf7002dk app.

Method: keep ONE persistent serial connection open for the full duration
and exchange length-prefixed echo frames at a fixed interval. A device
reset (WDT fire, crash, USB re-enumeration) breaks the persistent fd
(EIO) and/or removes the /dev/ttyACM* node; the test detects this,
timestamps it, re-opens the port when it comes back, and continues so
the full timeline is captured.

Protocol (must match usb_acm_test/src/main.c):
  host -> device: 4-byte big-endian length + payload
  device -> host: same 4-byte length + payload (echo)
  device RX timeout (500 ms) -> literal "ERROR" (5 bytes, no header)

Usage:
  tools/acm-stability-test.py <port> [--duration 300] [--size 128]
                              [--interval 1.0] [--timeout 2.0]

  <port>        Serial device path (e.g. /dev/ttyACM2)
  --duration    Test length in seconds (default 300 = 5 minutes)
  --size        Echo payload size in bytes (default 128)
  --interval    Seconds between frames (default 1.0)
  --timeout     Per-frame response timeout in seconds (default 2.0)

Exit codes:
  0  stable for the full duration (every frame echoed correctly)
  1  instability detected (frame failures and/or device resets)
  2  usage / setup error (port missing, not openable, warm-up failed)
"""

import argparse
import os
import sys
import time

try:
    import serial
except ImportError:
    print("ERROR: pyserial not installed (pip install pyserial)", file=sys.stderr)
    sys.exit(2)

BAUD = 115200  # preserved for readback only; does not control CDC-ACM
REOPEN_POLL_S = 0.5
REOPEN_DEADLINE_S = 15.0
# Device RX timeout is 500 ms; wait longer than that after a failed frame
# so the device is back in IDLE, then drain its "ERROR" response.
RESYNC_SETTLE_S = 0.6
RESYNC_DRAIN_S = 0.2
PROGRESS_EVERY_S = 30.0


def ts() -> str:
    return time.strftime("%H:%M:%S.") + f"{int(time.time() * 1000) % 1000:03d}"


def make_payload(size: int) -> bytes:
    return bytes(i % 256 for i in range(size))


def read_exact(ser: serial.Serial, n: int, deadline: float) -> bytes:
    """Read exactly n bytes before deadline. Raises TimeoutError / OSError."""
    buf = bytearray()
    while len(buf) < n:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"only {len(buf)}/{n} bytes")
        ser.timeout = remaining
        chunk = ser.read(n - len(buf))
        if not chunk:
            continue
        buf.extend(chunk)
    return bytes(buf)


def open_port(port: str) -> serial.Serial:
    ser = serial.Serial(port, BAUD, timeout=2.0)
    ser.reset_input_buffer()
    return ser


def wait_for_port(port: str, deadline: float) -> serial.Serial | None:
    """Poll until the port node exists and opens; None if deadline passes."""
    while time.monotonic() < deadline:
        if os.path.exists(port):
            try:
                return open_port(port)
            except (serial.SerialException, OSError):
                pass
        time.sleep(REOPEN_POLL_S)
    return None


def exchange(ser: serial.Serial, payload: bytes, timeout_s: float) -> str:
    """Send one echo frame and verify the response.

    Returns "ok" or a failure reason string. Raises OSError on I/O error
    (the signature of a device reset / USB re-enumeration).
    """
    frame = len(payload).to_bytes(4, "big") + payload
    ser.write(frame)
    deadline = time.monotonic() + timeout_s
    resp_len = int.from_bytes(read_exact(ser, 4, deadline), "big")
    if resp_len == 5:
        body = read_exact(ser, 5, deadline)
        return "device-error" if body == b"ERROR" else f"unexpected-5-byte:{body!r}"
    if resp_len != len(payload):
        # Consume the stray payload so the next frame starts clean.
        try:
            read_exact(ser, resp_len, deadline)
        except (TimeoutError, OSError):
            pass
        return f"length-mismatch:{resp_len}"
    resp = read_exact(ser, resp_len, deadline)
    if resp != payload:
        for i, (a, b) in enumerate(zip(resp, payload)):
            if a != b:
                return f"payload-mismatch@{i}"
        return "payload-mismatch"
    return "ok"


def resync(ser: serial.Serial) -> None:
    """Let the device's 500 ms RX timeout expire, then drain its reply."""
    time.sleep(RESYNC_SETTLE_S)
    ser.timeout = RESYNC_DRAIN_S
    while ser.read(4096):
        pass
    ser.timeout = 2.0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("port")
    ap.add_argument("--duration", type=float, default=300.0)
    ap.add_argument("--size", type=int, default=128)
    ap.add_argument("--interval", type=float, default=1.0)
    ap.add_argument("--timeout", type=float, default=2.0)
    args = ap.parse_args()

    if not os.path.exists(args.port):
        print(f"ERROR: port {args.port} does not exist", file=sys.stderr)
        return 2

    payload = make_payload(args.size)
    print(f"=== ACM Stability Test ===")
    print(f"Port:       {args.port}")
    print(f"Duration:   {args.duration:.0f} s")
    print(f"Frame:      {args.size} B every {args.interval:.1f} s "
          f"(timeout {args.timeout:.1f} s)")
    print(f"Started:    {ts()}")
    print()

    try:
        ser = open_port(args.port)
    except (serial.SerialException, OSError) as e:
        print(f"ERROR: cannot open {args.port}: {e}", file=sys.stderr)
        return 2

    # Warm-up: confirm the device is up and answering before timing starts.
    try:
        result = exchange(ser, payload, args.timeout)
    except (OSError, TimeoutError) as e:
        print(f"ERROR: warm-up echo failed: {e}", file=sys.stderr)
        ser.close()
        return 2
    if result != "ok":
        print(f"ERROR: warm-up echo failed: {result}", file=sys.stderr)
        ser.close()
        return 2
    print(f"[{ts()}] warm-up echo OK")
    print()

    sent = 0
    ok = 0
    failures: list[tuple[float, str]] = []
    resets = 0
    start = time.monotonic()
    next_at = start
    last_progress = start
    interrupted = False

    try:
        while True:
            now = time.monotonic()
            if now - start >= args.duration:
                break
            if now >= last_progress:
                print(f"[{ts()}] t={now - start:6.1f} s  "
                      f"frames {ok}/{sent} ok  resets {resets}")
                last_progress = now + PROGRESS_EVERY_S

            if ser is None:
                # Port gone (device reset, not yet re-enumerated).
                ser = wait_for_port(args.port, time.monotonic() + REOPEN_DEADLINE_S)
                if ser is not None:
                    resets += 1
                    print(f"[{ts()}] t={time.monotonic() - start:6.1f} s  "
                          f"PORT RE-OPENED after reset #{resets}")
                next_at = time.monotonic() + args.interval
                continue

            try:
                result = exchange(ser, payload, args.timeout)
            except TimeoutError as e:
                # TimeoutError is an OSError subclass — must be caught first.
                # Device is alive but not answering: resync, keep the link.
                t = time.monotonic() - start
                failures.append((t, f"timeout:{e}"))
                sent += 1
                print(f"[{ts()}] t={t:6.1f} s  TIMEOUT: {e}")
                resync(ser)
                next_at = time.monotonic() + args.interval
                continue
            except (OSError, serial.SerialException) as e:
                t = time.monotonic() - start
                failures.append((t, f"io-error:{e}"))
                sent += 1
                print(f"[{ts()}] t={t:6.1f} s  IO ERROR: {e} "
                      f"(device reset?) — waiting for port")
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
                next_at = time.monotonic() + args.interval
                continue

            sent += 1
            if result == "ok":
                ok += 1
            else:
                t = time.monotonic() - start
                failures.append((t, result))
                print(f"[{ts()}] t={t:6.1f} s  FAIL: {result}")
                resync(ser)

            next_at += args.interval
            sleep_s = next_at - time.monotonic()
            if sleep_s > 0:
                time.sleep(sleep_s)
    except KeyboardInterrupt:
        interrupted = True
        print()
        print("Interrupted — partial results")
    finally:
        if ser is not None:
            ser.close()

    elapsed = time.monotonic() - start
    print()
    print("=== Summary ===")
    print(f"Elapsed:   {elapsed:.1f} s (requested {args.duration:.0f} s)")
    print(f"Frames:    {sent} sent, {ok} ok, {len(failures)} failed")
    print(f"Resets:    {resets}")
    if failures:
        print(f"First failure: t={failures[0][0]:.1f} s ({failures[0][1]})")
        print("Failure timeline:")
        for t, reason in failures[:20]:
            print(f"  t={t:7.1f} s  {reason}")
        if len(failures) > 20:
            print(f"  ... and {len(failures) - 20} more")
    print()

    if interrupted:
        print("RESULT: INCOMPLETE (interrupted)")
        return 1
    if failures or resets:
        note = ""
        first = failures[0][0] if failures else 0.0
        if first >= 200:
            note = " — first failure near the ~4-min HW WDT window"
        print(f"RESULT: FAIL — instability detected{note}")
        return 1
    print(f"RESULT: PASS — stable for {elapsed:.0f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
