# cli_test

`cli_test` is a Rust command-line utility for exercising the cfg80211_serial wire protocol over a serial port.
It is intended for quick manual validation of host-to-device requests such as Wi-Fi management and network interface queries.

## What It Can Do

- List locally available serial ports
- Query Wi-Fi firmware/driver version from the device
- Trigger Wi-Fi scan requests
- Query network interfaces from the device
- Send Wi-Fi connect requests
- Send Wi-Fi disconnect requests
- Start/stop the Wi-Fi access point (AP mode) and read its result status
- Manage the regulatory domain (get/set country code)
- Get/set the Wi-Fi power save configuration
- Query the Wi-Fi interface status (state, SSID, BSSID, RSSI, ...)
- Run a Wi-Fi scan interleaved with a Bluetooth HCI command (coexistence demo)
- Validate the Wi-Fi data path end-to-end (TX to AP, RX from air interface)
- Acquire an IPv4 lease via DHCP and ping the default gateway over the Wi-Fi
  data path (host-side smoltcp stack)


## Build

System prerequisites:

- `protoc` (Protocol Buffers compiler), found on `PATH` or via `PROTOC`
  - Fedora: `sudo dnf install -y protobuf-compiler`
  - Debian/Ubuntu: `sudo apt-get install -y protobuf-compiler`
- Linux only: `libudev` development files (required by the `serialport` crate)
  - Fedora: `sudo dnf install -y libudev-devel`
  - Debian/Ubuntu: `sudo apt-get install -y libudev-dev`

From the `cli_test` directory:

```bash
cargo build
```

## Usage

General form:

```bash
cargo run -- --port <serial-port> [--baud-rate <rate>] <command> [command-options]
```

Default baud rate is `115200`.

## Example Commands

### 1. List local serial ports

```bash
cargo run -- --port dummy list
```

Note: `list` does not use the remote device, but the CLI still currently requires `--port`.

### 2. Query Wi-Fi version

```bash
cargo run -- --port /dev/tty.usbmodem14101 version
```

### 3. Trigger Wi-Fi scan

```bash
cargo run -- --port /dev/tty.usbmodem14101 scan
cargo run -- --port /dev/tty.usbmodem14101 scan --iface-index 1
```

### 4. Query network interfaces

```bash
cargo run -- --port /dev/tty.usbmodem14101 interfaces
cargo run -- --port /dev/tty.usbmodem14101 interfaces --iface-type wifi
cargo run -- --port /dev/tty.usbmodem14101 interfaces --iface-index 1 --iface-type openthread
```

Supported interface types:

- `all`
- `wifi`
- `openthread`

### 5. Send Wi-Fi connect request

```bash
cargo run -- --port /dev/tty.usbmodem14101 connect --ssid MyWiFi --psk MySecret123 --security psk
cargo run -- --port /dev/tty.usbmodem14101 connect --ssid OpenNetwork --security none
cargo run -- --port /dev/tty.usbmodem14101 connect --iface-index 1 --ssid MyWiFi --psk MySecret123 --timeout-ms 15000
```

Supported security values:

- `none`
- `wep`
- `psk`
- `sae`
- `eap`

### 6. Send Wi-Fi disconnect request

```bash
cargo run -- --port /dev/tty.usbmodem14101 disconnect
cargo run -- --port /dev/tty.usbmodem14101 disconnect --iface-index 1
```

The disconnect takes effect asynchronously: after `Success: Disconnect
initiated`, verify the link state with `interfaces --iface-type wifi`. The
Wi-Fi interface reports `dormant=true` once the association is down (the
carrier flag is not cleared by the driver).

### 7. Send Bluetooth HCI commands

The board runs the nRF5340 on-chip SoftDevice Controller (BLE) on the
network core. The application core exposes a **raw HCI** channel to the host
over the common link protocol (traffic type `HCI`), so the host is the
Bluetooth host and the board is a transparent HCI pipe to the controller.

Subcommands:

```bash
# Reset the controller (Host-to-Controller HCI_Reset, 0x0C03).
cargo run -- --port /dev/ttyACM0 hci reset

# Read local version information (0x1001).
cargo run -- --port /dev/ttyACM0 hci version

# Read the supported-commands bitmap (0x1002).
cargo run -- --port /dev/ttyACM0 hci commands

# Read the local features bitmap (0x1003).
cargo run -- --port /dev/ttyACM0 hci features

# Read the controller BD_ADDR (0x1009).
cargo run -- --port /dev/ttyACM0 hci addr

# Convenience: reset, then read version information.
cargo run -- --port /dev/ttyACM0 hci info

# Send an arbitrary HCI command by opcode and (optional) hex parameters.
cargo run -- --port /dev/ttyACM0 hci raw 1001
cargo run -- --port /dev/ttyACM0 hci raw 0c03
```

Each subcommand waits for the matching Command Complete event and prints the
decoded result. `raw` prints the raw parameter bytes for any command. The
controller has no public Bluetooth address programmed, so `addr` reports
`00:00:00:00:00:00` until a random address is set by the host.

### 8. Manage the Wi-Fi access point (AP mode)

```bash
# Start the AP (open network, driver-chosen channel)
cargo run -- --port /dev/ttyACM0 ap enable --ssid TestAp

# Start the AP with WPA2-PSK on a 2.4 GHz channel
cargo run -- --port /dev/ttyACM0 ap enable --ssid TestAp --security psk --psk TestApPass1 --band 2g4 --channel 6

# Tear the AP down
cargo run -- --port /dev/ttyACM0 ap disable
```

Supported security values: `none`, `wep`, `psk`, `sae`.
Supported band values: `any` (default), `2g4`, `5g`, `6g`.
`--channel` is 0 for the driver's choice, otherwise a concrete channel
number.

Both subcommands print the request status response. When the device accepts
the request they then wait for the matching `ApEnableResultEvent` /
`ApDisableResultEvent` notification and print the AP status (0 = success,
negative errno-style code on failure). Use `iface-status` to verify the
interface mode (`mode=AP` while the AP is up). Note: the nrf70 driver in the
current NCS release does not implement AP mode, so the device answers
`error_code=-ENOTSUP` until a driver with AP support is used.

### 9. Wi-Fi data path validation (broadcast-echo)

Sends a valid Ethernet II unicast frame to the AP BSSID via the `WIFI_DATA`
traffic type and validates the RX path by waiting for a frame forwarded back
by the device's `nrf_wifi_if_rx_frm_hook`. The hook intercepts every unicast
frame received on the air interface and forwards it to the host as a
`WIFI_DATA` serial frame.

The command queries the BSSID, builds a 44-byte Ethernet II frame
(dst=BSSID, src=device MAC, EtherType=0x88B5, payload=marker), transmits it,
then waits up to 10 s for any `WIFI_DATA` frame from the device. The received
frame is validated for a correct Ethernet header (≥14 bytes, non-zero MACs,
non-zero EtherType).

```bash
cargo run -- --port /dev/ttyACM2 broadcast-echo
cargo run -- --port /dev/ttyACM2 broadcast-echo --iface-index 1
```

Requires the device to be associated with an AP (station mode). The AP must
be a known peer in the driver's FMAC peer table (the BSSID satisfies this).

### 10. DHCP + ping to the default gateway

Runs a full host-side network stack ([smoltcp]) over the `WIFI_DATA` traffic
type: it acquires an IPv4 lease via DHCP, learns the default gateway, and
sends ICMPv4 echo requests to that gateway until a reply arrives (or the
per-packet timeout expires).

```bash
# Connect first, then DHCP + ping (4 echo requests, 1 s apart)
cargo run -- --port /dev/ttyACM2 ping --ssid MyWiFi --psk MySecret123 --security psk

# If the device is already associated, omit --ssid/--psk
cargo run -- --port /dev/ttyACM2 ping

# More echo requests, longer DHCP/ping timeouts, verbose progress
cargo run -- --port /dev/ttyACM2 ping --ssid MyWiFi --psk MySecret123 -c 10 --dhcp-timeout-ms 60000 --ping-timeout-ms 5000 -v

# Skip DHCP: use a static address and gateway
cargo run -- --port /dev/ttyACM2 ping --ssid MyWiFi --psk MySecret123 --static-ip 172.16.0.200/16 --static-gateway 172.16.0.1
```

Options:

- `-c, --count` number of echo requests (default `4`)
- `--interval-ms` interval between echo requests (default `1000`)
- `--dhcp-timeout-ms` max time to wait for a DHCP lease (default `30000`)
- `--ping-timeout-ms` max time to wait for each echo reply (default `3000`)
- `--mac` host MAC to use (defaults to the device vif MAC `62:34:56:78:9a:bc`)
- `--allow-offlink-gateway` accept a gateway outside the leased subnet
- `--static-ip` static IPv4 address (CIDR) to use instead of DHCP (e.g. `172.16.0.200/16`); must be paired with `--static-gateway`
- `--static-gateway` static default gateway (used with `--static-ip`)
- `-v, --verbose` print per-packet progress

The host interface uses the device's fixed Wi-Fi vif MAC
(`CONFIG_WIFI_FIXED_MAC_ADDRESS` in `nrf7002dk/prj.conf`) so the FMAC delivers
unicast replies and the AP accepts TX from the associated station. The command
exits non-zero on validation, DHCP, gateway, or ping failure.

[smoltcp]: https://crates.io/crates/smoltcp


## Integration Test

`tests/connect_disconnect.rs` repeats full connect/disconnect cycles against
the real device. Connection parameters are configured at run time through
environment variables:

| Variable         | Meaning                                        | Default        |
|------------------|------------------------------------------------|----------------|
| `INTEG_PORT`     | serial port (required to run the test)         | *(skip if unset)* |
| `INTEG_SSID`     | network SSID                                   | `HappyHouse`   |
| `INTEG_SECURITY` | `none` / `wep` / `psk` / `sae` / `eap`         | `psk`          |
| `INTEG_PSK`      | pre-shared key (required unless security is `none`) | *(none)*     |
| `INTEG_CYCLES`   | number of connect/disconnect cycles            | `5`            |

```bash
INTEG_PORT=/dev/ttyACM2 INTEG_SSID=HappyHouse INTEG_SECURITY=psk INTEG_PSK=secret \
    cargo test --test connect_disconnect -- --nocapture
```

Each cycle asserts: connect request accepted, interface reaches the
connected state (carrier present, not dormant), disconnect request accepted,
interface reaches the disconnected state (dormant). Without `INTEG_PORT` the
test skips, so `cargo test` stays green on hosts without the device attached.

`tests/ping.rs` connects to the SSID, acquires a DHCP lease over the Wi-Fi
data path, and pings the default gateway. It fails if no lease is obtained or
no echo reply arrives.

| Variable           | Meaning                                        | Default        |
|--------------------|------------------------------------------------|----------------|
| `INTEG_PORT`       | serial port (required to run the test)         | *(skip if unset)* |
| `INTEG_SSID`       | network SSID                                   | *(none)*       |
| `INTEG_SECURITY`   | `none` / `wep` / `psk` / `sae` / `eap`         | `psk`          |
| `INTEG_PSK`        | pre-shared key (required unless security is `none`) | *(none)*     |
| `INTEG_PING_COUNT` | number of echo requests                        | `4`            |

```bash
INTEG_PORT=/dev/ttyACM2 INTEG_SSID=HappyHouse INTEG_SECURITY=psk INTEG_PSK=secret \
    cargo test --test ping -- --nocapture
```


## Notes

- The device side must be running compatible cfg80211_serial firmware and connected to the selected serial port.
- Request/response framing and protobuf payloads are generated from `../protos/wifi.proto` and `../protos/network_interface.proto`.
- `hci` commands carry raw H:4 HCI packets (type byte first) inside the common
  link protocol frame; they are not protobuf-encoded. The board forwards them
  to the nRF5340 SoftDevice Controller over HCI IPC and back.

## Troubleshooting

### Command Times Out Or No Response

- Confirm the selected `--port` is correct by running `list` first.
- Verify the device firmware is running and actively connected on the same serial interface.
- Ensure host and device baud rate match (`--baud-rate`, default `115200`).
- Retry the command after reconnecting the serial device.

### Failed To Open Serial Port

- Check that no other program is using the same serial port.
- Verify the path exists (for example `/dev/tty.usbmodem*` on macOS).
- Replug the device and retry.

### "Unable To Decode ... Response"

- This usually indicates host/device protobuf mismatch.
- Rebuild `cli_test` after pulling latest proto changes:

```bash
cargo clean
cargo build
```

- Ensure device firmware was built from a compatible revision.

### Connect Request Fails

- For secured modes (`wep`, `psk`, `sae`, `eap`), provide `--psk`.
- For open networks, use `--security none` and omit `--psk`.
- Verify `--iface-index` matches a valid interface (use `interfaces` command to confirm).

### Scan Or Interfaces Return Errors

- Verify the interface index exists and is active.
- If using filters (`--iface-type`, `--iface-index`), try removing filters first to confirm baseline behavior.
- Check firmware logs on the device side for detailed error codes.
