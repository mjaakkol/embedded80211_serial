# Development tools

## RP4simless — Linux development device

Raspberry Pi 5 (8 GB) used as the Linux host for:

- **Linux cfg80211 driver development** (see [../linux/](../linux/))
- **`cli_test`** hardware validation against the nRF7002 DK

### Hardware

| Item | Detail |
|------|--------|
| Board | Raspberry Pi 5, 8 GB RAM (replacement for a dead Pi 4, 2026-11-24) |
| Boot | SD card (128 GB) in the Pi's SD slot |
| Network | wired Ethernet (`eth0`), mDNS name `rp4simless.local`, Tailscale |
| USB | external hub: nRF7002 DK (VID `0x2FE3`, CDC-ACM) + storage |
| Serial console | UART0 on GPIO14/15 (TXD/RXD), 115200 8N1 — `enable_uart=1` in `config.txt`; attach a USB-UART adapter for hardware-level crash observation |

### OS

64-bit Raspberry Pi OS (trixie), kernel 6.18, reimaged 2026-11-24 (previous
system was a 32-bit userspace on an untracked 6.1 kernel with no matching
headers). First-boot config applied directly to the filesystem (not
cloud-init): hostname `rp4simless`, user `mikko` (passwordless sudo,
`dialout` group for `/dev/ttyACM*`), SSH key auth, default `pi` user locked.

Pre-reimage backup of the old system lives on the dev machine at
`~/rp4-backup-20261124/` (dotfiles, old projects, `config.txt`).

### Tooling (installed by `rp4-troubleshoot.sh setup` + manual steps)

- Rust (rustup), `protoc`, `libudev-dev` — `cli_test` build
- `linux-headers-$(uname -r)`, `build-essential`, `dkms`, `kmod` — driver development
- `kexec-tools`, `kdump-tools`, `crash` — kernel crash capture/analysis
- `netconsole` (kernel module) — live kernel log over UDP
- `iw`, `wpasupplicant`, `strace` — wireless testing/debugging

### Troubleshooting script

`rp4-troubleshoot.sh` runs **on the dev machine** and operates the RP4 over
SSH. The RP4 is expected to crash during driver development; the script
covers crash capture and remote diagnostics.

```text
RP4_HOST=mikko@RP4simless.local NC_PORT=9999 ./rp4-troubleshoot.sh <command>

setup     configure crash capture on the RP4 (idempotent; reboot after first run)
status    health check: reachability, kdump armed, netconsole/watchdog,
          crash artifacts, Nordic USB device present
collect   diagnostic bundle -> ./rp4-diag-<ts>.tar.gz
          (dmesg, current+previous kernel journals, /var/crash logs,
           USB tree, modules, cmdlines)
watch     live-tail the RP4 kernel log
recover   post-crash: collect; with --reboot, reboot the RP4.
          Unreachable RP4 -> prints power-cycle guidance
listen    netconsole UDP listener on the dev machine -> ./netconsole-<ts>.log
```

### Crash capture architecture

| Layer | Mechanism | Captures |
|-------|-----------|----------|
| Panic | netconsole kernel module → dev machine UDP 9999 | every kernel log line, **including the panic/oops trace**, while SSH is down |
| Hard hang | hardware watchdog (`bcm2835-wdt`, built-in) + `RuntimeWatchdogSec=30` (systemd pokes it) | auto-reboot after the 60 s HW timeout |
| History | persistent journal (`Storage=persistent`) | previous-boot kernel log via `journalctl -b -1 -k` |
| Last resort | UART0 serial console (GPIO14/15) | everything, needs a USB-UART adapter |

> **kdump is unavailable** on the stock Raspberry Pi kernel: it is built
> without `CONFIG_KEXEC`, so no crash kernel can be kexec-loaded and no full
> `vmcore` can be captured. The netconsole panic trace + persistent journal
> cover driver-development debugging; a full memory dump would require a
> custom kernel build.

> **Two netconsole pitfalls on this kernel (6.18):**
> 1. The module must load **after the network is up**. The 6.13+ netconsole
>    gives up permanently if the device has no carrier/IP at load time
>    ("netpoll fails setup once, do not try again"). `setup` installs a
>    `netconsole.service` gated on `network-online.target` for this reason —
>    do not replace it with a `modules-load.d` entry (too early).
> 2. `kernel.printk` must be `7 4 1 7` (console_loglevel 7) or INFO/DEBUG
>    messages never reach the console and netconsole sends nothing. The
>    setting lives in `/etc/sysctl.d/99-console-loglevel.conf` — the `99-`
>    prefix is required to sort **after** `/etc/sysctl.d/98-rpi.conf`, which
>    resets `kernel.printk` to `3 4 1 3`.

Typical crash workflow:

```text
./rp4-troubleshoot.sh listen &        # before risky work
... driver test crashes the RP4 ...
# panic/oops trace lands in ./netconsole-<ts>.log
./rp4-troubleshoot.sh recover         # power-cycle guidance, then collect
./rp4-troubleshoot.sh status          # health check
ssh mikko@RP4simless.local 'sudo journalctl -b -1 -k'   # previous-boot kernel log
```

### Reimaging the SD card

Standard 2-partition Raspberry Pi OS layout (FAT32 boot + ext4 rootfs); any
stock 64-bit image boots it. The card is written from the dev machine via a
USB card reader.

1. Put the SD card in the reader on the dev machine.
2. Back up what matters (see `~/rp4-backup-*`).
3. Download the latest image from
   <https://downloads.raspberrypi.com/raspios_lite_arm64/>.
4. Write + verify + configure in one step (script keeps a copy in
   `/tmp/write-rp4-image.sh` on the dev machine; it writes the image,
   verifies by read-back, then configures the filesystem directly:
   hostname, `mikko` user + SSH key + passwordless sudo, `touch /boot/ssh`,
   `config.txt` customizations (`enable_uart=1`, `gpu_mem=16`,
   `dtparam=i2c_arm=on`, `dtparam=audio=on`), locks `pi`):
   `sudo bash /tmp/write-rp4-image.sh /dev/sdX`
5. Card into the Pi, power on. Rootfs auto-expands to full size on first boot.
6. Re-run `./rp4-troubleshoot.sh setup` and reboot.
