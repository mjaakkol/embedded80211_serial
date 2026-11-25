#!/usr/bin/env bash
#
# rp4-troubleshoot.sh — remote troubleshooting for the RP4simless dev device.
#
# The RP4 (Raspberry Pi 4, USB-boot) hosts the Linux driver development
# environment and the cli_test harness for the embedded80211_serial project.
# It is expected to crash during kernel driver development. This script
# provides crash capture setup and remote diagnostics:
#
#   setup    Idempotently configure crash capture on the RP4:
#              - kdump: vmcore + dmesg saved to /var/crash on kernel panic
#              - netconsole: live kernel log streamed to this machine over
#                UDP (works while SSH is down, including during a panic)
#              - hardware watchdog (bcm2708_wdt + softdog): auto-reboot on
#                hard hang
#              - persistent journal (survives reboot)
#            Requires a reboot after first run (crashkernel reservation).
#   status   Quick health check: reachability, uptime, kdump armed,
#            netconsole/watchdog state, crash artifacts, Nordic USB device.
#   collect  Gather a diagnostic bundle (dmesg, journals, /var/crash logs,
#            USB state, modules, cmdlines) into ./rp4-diag-<ts>.tar.gz
#   watch    Live-tail the RP4 kernel log (journalctl -k -f)
#   recover  Post-crash: collect artifacts; with --reboot, reboot the RP4.
#            If the RP4 is unreachable, print recovery guidance.
#   listen   Run the netconsole UDP listener on THIS machine, writing to
#            ./netconsole-<ts>.log. Start it before work that may crash the
#            RP4; it captures the panic trace even when SSH is dead.
#
# Environment:
#   RP4_HOST         ssh target (default: mikko@RP4simless.local)
#   NC_PORT          netconsole UDP port (default: 9999)
#   CRASHKERNEL_SIZE crashkernel reservation (default: 256M)
#
set -euo pipefail

RP4_HOST="${RP4_HOST:-mikko@RP4simless.local}"
NC_PORT="${NC_PORT:-9999}"
CRASHKERNEL_SIZE="${CRASHKERNEL_SIZE:-256M}"
NORDIC_USB_ID="2fe3" # Nordic Semiconductor VID

ssh_rp4() { ssh -o ConnectTimeout=8 -o BatchMode=yes "$RP4_HOST" "$@"; }

# Run a bash snippet as root on the RP4 (snippet on stdin, no quoting issues).
run_on_rp4() { ssh_rp4 "sudo -n bash -s" <<<"$1"; }

reachable() { ssh_rp4 true 2>/dev/null; }

cmd_setup() {
	local dev_ip
	dev_ip=$(ssh_rp4 'echo $SSH_CLIENT' | awk '{print $1}')
	[[ "$dev_ip" =~ ^[0-9.]+$ ]] || {
		echo "ERROR: could not determine this machine's IP as seen by the RP4" >&2
		return 1
	}
	echo "Configuring crash capture on $RP4_HOST (netconsole -> $dev_ip:$NC_PORT)..."
	run_on_rp4 "
set -e
# 1. crashkernel reservation (takes effect after reboot)
grep -q 'crashkernel=' /boot/cmdline.txt || echo 'crashkernel=$CRASHKERNEL_SIZE' >> /boot/cmdline.txt

# 2. kdump
mkdir -p /var/crash
grep -q '^path' /etc/kdump.conf 2>/dev/null || echo 'path /var/crash' > /etc/kdump.conf
systemctl enable kdump 2>/dev/null || systemctl enable kdump-tools
systemctl start kdump 2>/dev/null || systemctl start kdump-tools || true

# 3. netconsole (kernel module: streams log to dev machine, survives panic)
# Format (kernel >= 6.13 rewrite): [src-port]@[src-ip]/[dev],[tgt-port]@<tgt-ip>/[tgt-mac]
# The module must load AFTER the network is up: the 6.13+ netconsole gives up
# permanently if the device has no carrier/IP at load time (netpoll fails
# setup once, do not try again). A systemd service gated on network-online
# target handles this; modules-load.d is too early.
echo \"options netconsole netconsole=@/eth0,$NC_PORT@$dev_ip/\" \
	> /etc/modprobe.d/90-netconsole.conf
rm -f /etc/modules-load.d/90-netconsole.conf
printf '%s\\n' \
	'[Unit]' \
	'Description=Load netconsole kernel module (after network is up)' \
	'Wants=network-online.target' \
	'After=network-online.target' \
	'' \
	'[Service]' \
	'Type=oneshot' \
	'RemainAfterExit=yes' \
	'ExecStart=/sbin/modprobe netconsole' \
	'' \
	'[Install]' \
	'WantedBy=multi-user.target' \
	> /etc/systemd/system/netconsole.service
systemctl daemon-reload
systemctl enable netconsole.service
modprobe -r netconsole 2>/dev/null || true
systemctl restart netconsole.service

# 4. hardware watchdog (auto-reboot on hard hang)
#    Pi 5 kernel: bcm2835-wdt is built-in; systemd (PID 1) opens /dev/watchdog
#    at boot (WATCHDOG_HANDLE_BOOT_ENABLED). Enable RuntimeWatchdogSec so
#    systemd pokes it every 15s for the system's lifetime; on a hard hang the
#    60s HW timeout fires and reboots. (softdog is not compiled; a separate
#    keeper can't open the device while systemd holds it.)
mkdir -p /etc/systemd/system.conf.d
printf '[Manager]\nRuntimeWatchdogSec=30\n' > /etc/systemd/system.conf.d/90-watchdog.conf

# 5. persistent journal
mkdir -p /etc/systemd/journald.conf.d
printf '[Journal]\nStorage=persistent\n' > /etc/systemd/journald.conf.d/90-persistent.conf
systemctl restart systemd-journald

# 6. console log level (netconsole streams only messages <= this level;
#    distro default 3 drops INFO/DEBUG — raise to 7 for full capture).
#    Named 99- so it sorts AFTER /etc/sysctl.d/98-rpi.conf (which resets
#    kernel.printk to 3 4 1 3) and wins.
printf 'kernel.printk = 7 4 1 7\n' > /etc/sysctl.d/99-console-loglevel.conf
rm -f /etc/sysctl.d/90-console-loglevel.conf
sysctl -w kernel.printk=\"7 4 1 7\"
"
	echo "setup complete."
	echo "NOTE: reboot the RP4 for the watchdog + netconsole boot-load to take effect."
	echo "      kdump is UNAVAILABLE on the stock Pi kernel (no CONFIG_KEXEC);"
	echo "      crash capture relies on netconsole (panic trace) + watchdog (auto-reboot)."
	echo "      Verify later with: $0 status"
}

cmd_status() {
	if ! reachable; then
		echo "RP4 UNREACHABLE — check power/network; look at ./netconsole-*.log"
		return 1
	fi
	ssh_rp4 "
echo '== uptime ==';        uptime
echo '== kernel ==';        uname -r
echo '== kdump ==';        if [ -f /sys/kernel/kexec_crash_image ]; then echo armed; elif [ -e /sys/kernel/kexec_crash_loaded ]; then echo 'supported, not armed'; else echo 'UNAVAILABLE (kernel lacks CONFIG_KEXEC)'; fi
echo '== netconsole ==';    lsmod | grep -q '^netconsole' && echo loaded || echo not-loaded
echo '== watchdog ==';      ls /sys/class/watchdog/ 2>/dev/null || echo none
echo '== crash artifacts =='; ls -t /var/crash/ 2>/dev/null | head -5 || echo none
echo '== nordic usb ==';    lsusb | grep -i '$NORDIC_USB_ID' || echo 'Nordic device NOT present'
echo '== recent oops ==';   dmesg 2>/dev/null | grep -iE 'oops|panic|BUG:' | tail -3 || true
"
}

cmd_collect() {
	local ts out tmp
	ts=$(date +%Y%m%d-%H%M%S)
	out="rp4-diag-$ts.tar.gz"
	tmp=$(mktemp)
	if ! reachable; then
		echo "RP4 UNREACHABLE — cannot collect. Power-cycle, then retry." >&2
		rm -f "$tmp"
		return 1
	fi
	ssh_rp4 "bash -s" >"$tmp" <<'REMOTE'
set -e
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
{
	echo "# collected: $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
	echo "# host: $(hostname)  kernel: $(uname -r)"
	uptime; free -h; df -h /
} > meta.txt
sudo -n dmesg > dmesg-full.txt 2>/dev/null || dmesg > dmesg-full.txt || true
journalctl -k --no-pager > journal-current.txt 2>/dev/null || true
journalctl -b -1 -k --no-pager > journal-previous.txt 2>/dev/null || true
lsusb -t > usb-tree.txt 2>/dev/null || true
lsmod > modules.txt
cat /proc/cmdline > proc-cmdline.txt
cat /boot/cmdline.txt > boot-cmdline.txt 2>/dev/null || true
sudo -n ls -laR /var/crash > crash-listing.txt 2>/dev/null || true
# crash dmesg logs are small; vmcores are not included by default
find /var/crash \( -name 'dmesg.txt' -o -name 'kexec-dmesg.log' \) 2>/dev/null |
	while read -r f; do
		rel=${f#/var/crash/}
		mkdir -p "crash/$(dirname "$rel")"
		cp "$f" "crash/$rel" 2>/dev/null || true
	done
tar czf - .
REMOTE
	mv "$tmp" "$out"
	echo "diagnostic bundle: $out"
}

cmd_watch() {
	reachable || { echo "RP4 UNREACHABLE" >&2; return 1; }
	echo "Live kernel log from $RP4_HOST (Ctrl-C to stop)..."
	ssh_rp4 "journalctl -k -f -n 100"
}

cmd_recover() {
	local reboot=0
	[[ "${1:-}" == "--reboot" ]] && reboot=1
	if reachable; then
		cmd_collect
		if [[ $reboot == 1 ]]; then
			ssh_rp4 "sudo -n reboot" </dev/null >/dev/null 2>&1 &
			echo "reboot issued; RP4 will be back in ~1 min"
		fi
	else
		cat <<EOF
RP4 is UNREACHABLE.
  1. Check ./netconsole-*.log for the panic/oops trace (if a listener ran).
  2. Power-cycle the RP4 (no remote power control available).
  3. Once back:  $0 collect
  4. If it keeps crashing:  $0 status   (kdump artifacts land in /var/crash)
EOF
	fi
}

cmd_listen() {
	local out
	out="netconsole-$(date +%Y%m%d-%H%M%S).log"
	echo "netconsole listener: 0.0.0.0:$NC_PORT -> $out (Ctrl-C to stop)"
python3 - "$NC_PORT" "$out" <<'PY'
import socket, sys
port, out = int(sys.argv[1]), sys.argv[2]
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("0.0.0.0", port))
with open(out, "ab") as f:
    while True:
        data, (ip, sport) = s.recvfrom(65536)
        # netconsole sends plain text from source port 6665; ignore other traffic
        if sport != 6665:
            continue
        f.write(data)
        f.flush()
PY
}

usage() {
	sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
}

case "${1:-}" in
setup)   cmd_setup ;;
status)  cmd_status ;;
collect) cmd_collect ;;
watch)   cmd_watch ;;
recover) cmd_recover "${2:-}" ;;
listen)  cmd_listen ;;
*)       usage; exit 2 ;;
esac
