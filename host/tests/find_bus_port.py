#!/usr/bin/env python3
"""Find the port carrying the common link protocol bus.

On the nRF7002 DK the bus is the target USB connector's CDC-ACM protocol
port (CDC_ACM_0). Probe each /dev/cu.usbmodem* port with a PROTOCOL_INFO
query and print the one that answers (the J-Link virtual ports and the
unbound CDC-ACM console port do not answer).

PROTOCOL_INFO query (no_ack=1, host=0, type=7, seq=0, len=0): 17 00 00 00
Expected answer header: 27 10 00 04 (type=7, host=1, len=4).

Usage: find_bus_port.py [timeout_s]
Prints the port path on success, exits 1 if none responds.
"""
import glob
import os
import sys
import termios
import tty

QUERY = bytes([0x17, 0x00, 0x00, 0x00])


def probe(port: str, timeout: float) -> bool:
    try:
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    except OSError:
        return False
    try:
        tty.setraw(fd)
        attrs = termios.tcgetattr(fd)
        attrs[3] &= ~0x100  # HUPCL: closing must not toggle DTR
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        os.set_blocking(fd, False)

        # Drain pending data.
        import time
        while True:
            try:
                if not os.read(fd, 4096):
                    break
            except BlockingIOError:
                break

        os.write(fd, QUERY)

        buf = b""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                d = os.read(fd, 256)
            except BlockingIOError:
                time.sleep(0.02)
                continue
            if not d:
                break
            buf += d
            if len(buf) >= 8:
                break
        # type=7 (0x0F), host bit set (0x20), length bytes at [2:4]
        return len(buf) >= 4 and buf[0] == 0x27 and buf[2] == 0x00 and buf[3] == 0x04
    finally:
        os.close(fd)


def usb_product(port: str) -> str:
    """Best-effort USB product name for a Linux serial port ('' if unknown).

    Resolves /sys/class/tty/<name>/device (the CDC-ACM interface) to its
    parent USB device directory and reads its ``product`` string. Returns ''
    on non-Linux hosts or for non-USB-CDC ports.
    """
    name = os.path.basename(port)
    dev = f"/sys/class/tty/{name}/device"
    if not os.path.exists(dev):
        return ""
    try:
        iface = os.path.realpath(dev)      # .../usb3/3-2/.../3-2.4.1:1.0
        usb_dev = os.path.dirname(iface)   # .../3-2.4.1
        with open(os.path.join(usb_dev, "product")) as f:
            return f.read().strip()
    except OSError:
        return ""


def main() -> None:
    # The nRF7002 DK can take ~1-2 s to answer a fresh PROTOCOL_INFO query
    # (its bus handler is slower than the LM20 control board's), so the old
    # 0.5 s default made it look absent and fall back to whichever board
    # answered first. Give every candidate a generous window.
    timeout = float(sys.argv[1]) if len(sys.argv) > 1 else 3.0
    ports = sorted(glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*"))
    # The nRF7002 DK is the device under test. More than one board can run the
    # link protocol (the nRF54LM20DK control board sits alongside it and also
    # answers PROTOCOL_INFO), so when a DK is present it must be the only port
    # we consider: silently falling back to the control board is the wrong-board
    # trap that made the harness sync to a device that rejects connections.
    dk = [p for p in ports if "nrf7002" in usb_product(p).lower()]
    if dk:
        for port in dk:
            if probe(port, timeout):
                print(port)
                return
        print("nRF7002 DK detected but not answering the link-protocol bus; "
              "the board may need a power cycle", file=sys.stderr)
        sys.exit(2)
    # No DK present: fall back to the first port that answers the bus query.
    for port in ports:
        if probe(port, timeout):
            print(port)
            return
    sys.exit(1)


if __name__ == "__main__":
    main()
