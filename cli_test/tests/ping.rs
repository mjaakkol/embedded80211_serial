//! Integration test: DHCP + ping to the default gateway against real hardware.
//!
//! Skipped unless `INTEG_PORT` is set to the device serial port. All
//! connection parameters are configurable at run time through the
//! environment:
//!
//! - `INTEG_PORT`         serial port (required to run, e.g. `/dev/ttyACM2`)
//! - `INTEG_SSID`         network SSID (required)
//! - `INTEG_SECURITY`     none | wep | psk | sae | eap (default `psk`)
//! - `INTEG_PSK`          pre-shared key (required when security is not `none`)
//! - `INTEG_PING_COUNT`   number of echo requests (default `4`)
//!
//! Connects to the SSID, acquires a DHCP lease over the Wi-Fi data path, and
//! pings the default gateway. Fails if no lease is obtained or no echo reply
//! arrives.

use std::time::{Duration, Instant};

use cli_test::protocol::wifi_mgmt::WifiSecurityType;
use cli_test::protocol::{
    Frame, SerialType, Session, connect_request_payload, decode_wifi_mgmt_response,
    decode_wifi_status_response,
};

/// Timeout for a single request/response round trip.
const RESPONSE_TIMEOUT: Duration = Duration::from_secs(10);
/// Device-side connect timeout; a cold SAE connect (scan + handshake) can
/// exceed 10 s, so give the device room to complete the association.
const CONNECT_TIMEOUT_MS: u32 = 30000;
const IFACE_INDEX: u32 = 0;

fn env_var(key: &str, default: &str) -> String {
    std::env::var(key).unwrap_or_else(|_| default.to_string())
}

fn parse_security(value: &str) -> WifiSecurityType {
    match value {
        "none" => WifiSecurityType::None,
        "wep" => WifiSecurityType::Wep,
        "psk" => WifiSecurityType::Psk,
        "sae" => WifiSecurityType::Sae,
        "eap" => WifiSecurityType::Eap,
        other => panic!("unknown INTEG_SECURITY '{other}' (expected none|wep|psk|sae|eap)"),
    }
}

fn is_wifi_mgmt_response(frame: &Frame) -> bool {
    decode_wifi_mgmt_response(frame).is_ok()
}

#[test]
fn dhcp_and_ping_gateway() {
    let port = match std::env::var("INTEG_PORT") {
        Ok(port) if !port.is_empty() => port,
        _ => {
            eprintln!(
                "SKIPPED: set INTEG_PORT to the device serial port (e.g. /dev/ttyACM2) to run the ping integration test"
            );
            return;
        }
    };
    let ssid = env_var("INTEG_SSID", "");
    let security = parse_security(&env_var("INTEG_SECURITY", "psk"));
    let psk = env_var("INTEG_PSK", "");
    let count: u32 = env_var("INTEG_PING_COUNT", "4").parse().unwrap_or(4);

    if security != WifiSecurityType::None && psk.is_empty() {
        panic!("INTEG_PSK must be set when INTEG_SECURITY is not 'none'");
    }
    if ssid.is_empty() {
        panic!("INTEG_SSID must be set to run the ping test");
    }

    let serial = serialport::new(&port, 115200)
        .timeout(Duration::from_millis(100))
        .open()
        .unwrap_or_else(|e| panic!("failed to open serial port {port}: {e}"));
    let mut session = Session::new(serial);
    session
        .sync(Instant::now() + RESPONSE_TIMEOUT)
        .unwrap_or_else(|e| panic!("protocol sync failed on {port}: {e}"));

    // Connect to the SSID.
    let payload =
        connect_request_payload(IFACE_INDEX, &ssid, Some(&psk), security, CONNECT_TIMEOUT_MS);
    let frame = session
        .request(
            SerialType::WifiMgmt,
            &payload,
            Instant::now() + RESPONSE_TIMEOUT,
            &is_wifi_mgmt_response,
        )
        .unwrap_or_else(|e| panic!("connect request failed: {e}"));
    let status = decode_wifi_status_response(&frame)
        .unwrap_or_else(|e| panic!("malformed connect response: {e}"));
    assert!(
        status.success,
        "connect to '{ssid}' rejected: code={} message={}",
        status.error_code, status.error_message
    );
    eprintln!("associated with '{ssid}'");

    // Acquire a DHCP lease and ping the default gateway.
    let params = cli_test::net::PingParams {
        count,
        interval: Duration::from_millis(1000),
        dhcp_timeout: Duration::from_secs(30),
        ping_timeout: Duration::from_secs(3),
        allow_offlink: false,
        ident: 0x22b,
        verbose: true,
        static_cidr: None,
        static_gateway: None,
    };
    let summary = cli_test::net::run_ping(session, cli_test::net::DEFAULT_MAC, params)
        .unwrap_or_else(|e| panic!("DHCP/ping failed: {e}"));

    assert!(
        !summary.results.is_empty(),
        "no echo replies received from gateway {}",
        summary.gateway
    );
    eprintln!(
        "PASS: DHCP lease {} (gateway {}), {}/{} echo replies",
        summary.lease.cidr,
        summary.gateway,
        summary.results.len(),
        count
    );
}
