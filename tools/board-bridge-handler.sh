#!/bin/bash
# Per-connection handler for the nRF7002 DK serial bridge (Pi side).
#
# Exec'd by `socat TCP-LISTEN:<port>,reuseaddr,fork EXEC:<this script>`;
# stdin/stdout are the TCP connection. Finds the board's CDC-ACM port by
# USB VID (2fe3) at connect time and bridges it.
#
# The port must never be hardcoded: after a board reset or power cycle the
# kernel may assign a different ttyACM name (observed: a stale process
# holding the old node made the re-enumerated board appear as ttyACM1).
#
# Usage (on the machine the board is attached to):
#   socat TCP-LISTEN:4820,reuseaddr,fork EXEC:$HOME/bin/board-bridge-handler
# Then from the test machine:
#   socat PTY,raw,echo=0,link=/tmp/e80211-board TCP:<host>:4820
# See docs/troubleshooting/nrf7002dk-link-wedge.md for the full recipe.
for t in /sys/class/tty/ttyACM*; do
    [ -e "$t" ] || continue
    name=${t##*/}
    udev=$(readlink -f "$t/device" 2>/dev/null) || continue
    udev=$(dirname "$udev")
    vid=$(cat "$udev/idVendor" 2>/dev/null)
    if [ "$vid" = "2fe3" ]; then
        exec socat - "/dev/$name,raw,echo=0,b115200"
    fi
done
exit 1