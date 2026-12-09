//! smoltcp-based IPv4 stack carried over the serial Wi-Fi data path.
//!
//! This module provides a [`smoltcp::phy::Device`] implementation
//! ([`SerialEthDevice`]) that moves Ethernet frames between the host and the
//! device's Wi-Fi radio over the `WIFI_DATA` traffic type, plus a small
//! [`NetStack`] that owns the smoltcp interface, sockets, and handles. On top
//! of that it offers DHCPv4 lease acquisition ([`acquire_dhcp_lease`]) and
//! ICMPv4 echo to the default gateway ([`ping_gateway`]).
//!
//! The host interface uses the device's fixed Wi-Fi vif MAC
//! ([`DEFAULT_MAC`]) so the FMAC delivers unicast replies to us and the AP
//! accepts our frames as the associated station.

use std::time::{Duration as StdDuration, Instant as StdInstant};

use smoltcp::iface::{Config, Interface, SocketHandle, SocketSet};
use smoltcp::phy::{ChecksumCapabilities, Device, DeviceCapabilities, Medium, RxToken, TxToken};
use smoltcp::socket::{dhcpv4, icmp};
use smoltcp::time::{Duration as SmolDuration, Instant};
use smoltcp::wire::{
    EthernetAddress, HardwareAddress, Icmpv4Packet, Icmpv4Repr, IpCidr, Ipv4Address, Ipv4Cidr,
};
use std::sync::LazyLock;

use crate::protocol::{Session, SessionError, is_wifi_data_frame};

/// The device's fixed Wi-Fi vif MAC (`nrf7002dk/prj.conf`
/// `CONFIG_WIFI_FIXED_MAC_ADDRESS`). The host interface must use this address
/// for the FMAC to deliver unicast replies and for the AP to accept our TX.
pub const DEFAULT_MAC: EthernetAddress = EthernetAddress([0x62, 0x34, 0x56, 0x78, 0x9a, 0xbc]);

/// How long a single non-blocking receive attempt may block on the serial
/// port. Matches the port's 100 ms read timeout so each attempt is one read.
const RX_POLL_SLICE: StdDuration = StdDuration::from_millis(100);

/// Maximum Ethernet frame size (1500 IP MTU + 14 octet header, no FCS).
const ETH_MTU: usize = 1514;

/// Number of packets the ICMP socket buffers in each direction.
const ICMP_BUF_PACKETS: usize = 4;
/// Bytes per buffered ICMP packet.
const ICMP_BUF_SIZE: usize = 128;

/// A monotonic base so smoltcp timestamps are bounded and never regress.
static BASE: LazyLock<StdInstant> = LazyLock::new(StdInstant::now);

/// Current time as a smoltcp [`Instant`], in milliseconds since process start.
fn now_smol() -> Instant {
    Instant::from_millis(BASE.elapsed().as_millis() as i64)
}
// Errors
// ---------------------------------------------------------------------------

/// Failures reported by the network-stack phases.
#[derive(Debug)]
pub enum NetError {
    /// A serial I/O or framing failure on the link.
    Link(SessionError),
    /// No DHCP lease was obtained before the deadline.
    DhcpTimeout,
    /// The DHCP server did not provide a default gateway.
    NoGateway,
    /// A configuration value failed validation.
    InvalidConfig(String),
    /// The ICMP transmit buffer stayed full and a send could not complete.
    IcmpSendFull,
    /// No echo reply was received for any ping.
    PingTimeout,
}

impl std::fmt::Display for NetError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            NetError::Link(e) => write!(f, "link error: {e}"),
            NetError::DhcpTimeout => write!(f, "timed out waiting for a DHCP lease"),
            NetError::NoGateway => write!(f, "DHCP lease has no default gateway"),
            NetError::InvalidConfig(msg) => write!(f, "invalid configuration: {msg}"),
            NetError::IcmpSendFull => write!(f, "ICMP transmit buffer stayed full"),
            NetError::PingTimeout => write!(f, "no echo reply received from the gateway"),
        }
    }
}

impl std::error::Error for NetError {}

impl From<SessionError> for NetError {
    fn from(e: SessionError) -> Self {
        NetError::Link(e)
    }
}

// ---------------------------------------------------------------------------
// Validation helpers (pure, unit-tested)
// ---------------------------------------------------------------------------

/// Parses a colon-separated MAC address string (e.g. `62:34:56:78:9a:bc`).
pub fn parse_mac(s: &str) -> Result<EthernetAddress, NetError> {
    let bytes: Vec<u8> = s
        .split(':')
        .map(|p| {
            u8::from_str_radix(p, 16)
                .map_err(|_| NetError::InvalidConfig(format!("invalid MAC octet in '{s}'")))
        })
        .collect::<Result<_, _>>()?;
    if bytes.len() != 6 {
        return Err(NetError::InvalidConfig(format!(
            "MAC '{s}' must have exactly 6 octets"
        )));
    }
    let arr: [u8; 6] = bytes
        .try_into()
        .map_err(|_| NetError::InvalidConfig("MAC length".into()))?;
    Ok(EthernetAddress(arr))
}

/// Validates that a MAC address is a usable unicast address (not zero,
/// broadcast, or multicast).
pub fn validate_mac(mac: &EthernetAddress) -> Result<(), NetError> {
    let b = mac.0;
    if b == [0u8; 6] {
        return Err(NetError::InvalidConfig("MAC is all zeros".into()));
    }
    if b == [0xff; 6] {
        return Err(NetError::InvalidConfig(
            "MAC is the broadcast address".into(),
        ));
    }
    if b[0] & 0x01 != 0 {
        return Err(NetError::InvalidConfig(
            "MAC is multicast; a unicast address is required".into(),
        ));
    }
    Ok(())
}

/// Validates a DHCP lease and returns the gateway to ping.
///
/// Checks the lease address is a usable unicast, the prefix is sane, the
/// gateway is present and usable, and (unless `allow_offlink`) the gateway is
/// on the leased subnet.
pub fn validate_lease(
    cidr: Ipv4Cidr,
    gateway: Option<Ipv4Address>,
    allow_offlink: bool,
) -> Result<Ipv4Address, NetError> {
    let addr = cidr.address();
    let prefix = cidr.prefix_len();
    if addr.is_unspecified() {
        return Err(NetError::InvalidConfig("lease address is 0.0.0.0".into()));
    }
    if addr.is_broadcast() || addr.is_multicast() || addr.is_loopback() {
        return Err(NetError::InvalidConfig(format!(
            "lease address {addr} is not a usable unicast address"
        )));
    }
    if !(1..=32).contains(&prefix) {
        return Err(NetError::InvalidConfig(format!(
            "lease prefix {prefix} is out of range 1..=32"
        )));
    }
    let gateway = gateway.ok_or(NetError::NoGateway)?;
    if gateway.is_unspecified()
        || gateway.is_broadcast()
        || gateway.is_multicast()
        || gateway.is_loopback()
    {
        return Err(NetError::InvalidConfig(format!(
            "gateway {gateway} is not a usable unicast address"
        )));
    }
    if !allow_offlink && !cidr.contains_addr(&gateway) {
        return Err(NetError::InvalidConfig(format!(
            "gateway {gateway} is not on link {cidr}; pass --allow-offlink-gateway to override"
        )));
    }
    Ok(gateway)
}

/// Validates the ping CLI parameters before any device I/O.
pub fn validate_ping_params(
    count: u32,
    interval: StdDuration,
    dhcp_timeout: StdDuration,
    ping_timeout: StdDuration,
) -> Result<(), NetError> {
    if !(1..=100).contains(&count) {
        return Err(NetError::InvalidConfig(format!(
            "count {count} is out of range 1..=100"
        )));
    }
    if interval < StdDuration::from_millis(100) {
        return Err(NetError::InvalidConfig(format!(
            "interval {interval:?} is below the 100 ms minimum"
        )));
    }
    if dhcp_timeout.is_zero() {
        return Err(NetError::InvalidConfig(
            "dhcp-timeout must be greater than zero".into(),
        ));
    }
    if ping_timeout.is_zero() {
        return Err(NetError::InvalidConfig(
            "ping-timeout must be greater than zero".into(),
        ));
    }
    Ok(())
}

/// Builds the ICMP echo payload: sequence (2 BE), counter (4 BE), and
/// timestamp in milliseconds (8 BE).
pub fn build_echo_payload(seq: u16, counter: u32, timestamp_ms: u64) -> [u8; 16] {
    let mut payload = [0u8; 16];
    payload[0..2].copy_from_slice(&seq.to_be_bytes());
    payload[2..6].copy_from_slice(&counter.to_be_bytes());
    payload[6..14].copy_from_slice(&timestamp_ms.to_be_bytes());
    payload
}

// ---------------------------------------------------------------------------
// PHY device
// ---------------------------------------------------------------------------
/// Logs a message to stderr when the `NET_DEBUG` environment variable is set.
fn net_debug(msg: &str) {
    if std::env::var_os("NET_DEBUG").is_some() {
        eprintln!("[net] {msg}");
    }
}

/// A smoltcp Ethernet device that carries frames over the serial `WIFI_DATA`
/// path. Receive is non-blocking (one port read per attempt); transmit sends
/// the framed bytes to the device, which drives them onto the air interface.
pub struct SerialEthDevice {
    session: Session,
    caps: DeviceCapabilities,
}

impl SerialEthDevice {
    /// Wraps an established [`Session`] as a smoltcp device.
    pub fn new(session: Session) -> Self {
        let mut caps = DeviceCapabilities::default();
        caps.medium = Medium::Ethernet;
        caps.max_transmission_unit = ETH_MTU;
        caps.max_burst_size = Some(1);
        caps.checksum = ChecksumCapabilities::default();
        Self { session, caps }
    }
}

impl Device for SerialEthDevice {
    type RxToken<'a> = SerialRxToken;
    type TxToken<'a> = SerialTxToken<'a>;

    fn capabilities(&self) -> DeviceCapabilities {
        self.caps.clone()
    }

    fn receive(&mut self, _timestamp: Instant) -> Option<(Self::RxToken<'_>, Self::TxToken<'_>)> {
        let deadline = StdInstant::now() + RX_POLL_SLICE;
        match self.session.read_frame(deadline) {
            Ok(frame) if is_wifi_data_frame(&frame) => {
                /* Detect device debug frame: [0xDEADBEEF LE][l2_rc i32 LE] */
                if frame.payload.len() == 8 && frame.payload[..4] == [0xEF, 0xBE, 0xAD, 0xDE] {
                    let rc = i32::from_le_bytes([
                        frame.payload[4],
                        frame.payload[5],
                        frame.payload[6],
                        frame.payload[7],
                    ]);
                    net_debug(&format!("  L2 send rc={rc}"));
                    return None;
                }
                net_debug(&format!(
                    "RX data frame: {} bytes {:02x?}...",
                    frame.payload.len(),
                    &frame.payload[..frame.payload.len().min(14)]
                ));
                if frame.payload.len() > 100 && frame.payload.get(12..14) == Some(&[0x08, 0x00]) {
                    let p = &frame.payload;
                    let op = p.get(42).copied().unwrap_or(0);
                    let xid = u32::from_be_bytes([
                        p.get(46).copied().unwrap_or(0),
                        p.get(47).copied().unwrap_or(0),
                        p.get(48).copied().unwrap_or(0),
                        p.get(49).copied().unwrap_or(0),
                    ]);
                    let chaddr: Vec<u8> = (70..76).filter_map(|i| p.get(i).copied()).collect();
                    net_debug(&format!(
                        "  DHCP: op={op} xid={xid:08x} chaddr={chaddr:02x?}"
                    ));
                }
                if frame.payload.get(12..14) == Some(&[0x08, 0x06]) && frame.payload.len() >= 42 {
                    let p = &frame.payload;
                    let op = u16::from_be_bytes([p[20], p[21]]);
                    let sip = Ipv4Address::new(p[28], p[29], p[30], p[31]);
                    let tip = Ipv4Address::new(p[38], p[39], p[40], p[41]);
                    net_debug(&format!(
                        "  ARP: op={} sender={} target={}",
                        if op == 1 { "req" } else { "reply" },
                        sip,
                        tip
                    ));
                }
                Some((
                    SerialRxToken {
                        frame: frame.payload,
                    },
                    SerialTxToken {
                        session: &mut self.session,
                    },
                ))
            }
            // Non-data frames (ACKs, notifications) are consumed and ignored.
            Ok(frame) => {
                net_debug(&format!(
                    "RX non-data frame: type={:?} len={}",
                    frame.traffic_type,
                    frame.payload.len()
                ));
                None
            }
            Err(SessionError::Timeout) => None,
            Err(e) => {
                eprintln!("net: RX read error: {e}");
                None
            }
        }
    }

    fn transmit(&mut self, _timestamp: Instant) -> Option<Self::TxToken<'_>> {
        Some(SerialTxToken {
            session: &mut self.session,
        })
    }
}

/// Receive token owning one Ethernet frame read from the serial link.
pub struct SerialRxToken {
    frame: Vec<u8>,
}

impl RxToken for SerialRxToken {
    fn consume<R, F>(self, f: F) -> R
    where
        F: FnOnce(&[u8]) -> R,
    {
        f(&self.frame)
    }
}

/// Transmit token that writes the framed bytes to the device over the
/// `WIFI_DATA` path.
pub struct SerialTxToken<'a> {
    session: &'a mut Session,
}

impl<'a> TxToken for SerialTxToken<'a> {
    fn consume<R, F>(self, len: usize, f: F) -> R
    where
        F: FnOnce(&mut [u8]) -> R,
    {
        let mut buffer = vec![0u8; len];
        let result = f(&mut buffer);
        net_debug(&format!(
            "TX data frame: {} bytes {:02x?}...",
            len,
            &buffer[..buffer.len().min(14)]
        ));
        // Decode DHCP messages (Ethernet 14 + IPv4 20 + UDP 8 = 42-byte offset).
        if len > 100 && buffer.get(12..14) == Some(&[0x08, 0x00]) {
            let op = buffer.get(42).copied().unwrap_or(0);
            let xid = u32::from_be_bytes([
                buffer.get(46).copied().unwrap_or(0),
                buffer.get(47).copied().unwrap_or(0),
                buffer.get(48).copied().unwrap_or(0),
                buffer.get(49).copied().unwrap_or(0),
            ]);
            let chaddr: Vec<u8> = (70..76).filter_map(|i| buffer.get(i).copied()).collect();
            net_debug(&format!(
                "  DHCP: op={op} xid={xid:08x} chaddr={chaddr:02x?}"
            ));
        }
        if let Err(e) = self.session.send_wifi_data(&buffer) {
            eprintln!("net: TX send error: {e}");
        }
        result
    }
}

// ---------------------------------------------------------------------------
// Stack
// ---------------------------------------------------------------------------

/// Owns the smoltcp interface, the serial device, and the socket set with the
/// DHCPv4 and ICMP sockets.
pub struct NetStack {
    pub iface: Interface,
    pub device: SerialEthDevice,
    pub sockets: SocketSet<'static>,
    /// DHCPv4 socket handle; `None` when the stack is built for a static
    /// lease (no DHCP socket is created, so no DHCP DISCOVER is ever emitted).
    pub dhcp_handle: Option<SocketHandle>,
    pub icmp_handle: SocketHandle,
}

impl NetStack {
    /// Builds a stack over an established [`Session`] using the given MAC.
    ///
    /// When `with_dhcp` is false no DHCPv4 socket is created, so the stack
    /// never emits a DHCP DISCOVER frame. Use this for static-lease pings
    /// where a large DHCP frame would exceed the host CDC-ACM bulk-OUT
    /// transfer limit.
    pub fn new(session: Session, mac: EthernetAddress, with_dhcp: bool) -> Self {
        let mut device = SerialEthDevice::new(session);
        let mut config = Config::new(HardwareAddress::from(mac));
        config.random_seed = now_smol().total_millis() as u64;
        let now = now_smol();
        let iface = Interface::new(config, &mut device, now);

        let icmp_rx = icmp::PacketBuffer::new(
            vec![icmp::PacketMetadata::EMPTY; ICMP_BUF_PACKETS],
            vec![0u8; ICMP_BUF_PACKETS * ICMP_BUF_SIZE],
        );
        let icmp_tx = icmp::PacketBuffer::new(
            vec![icmp::PacketMetadata::EMPTY; ICMP_BUF_PACKETS],
            vec![0u8; ICMP_BUF_PACKETS * ICMP_BUF_SIZE],
        );
        let icmp_socket = icmp::Socket::new(icmp_rx, icmp_tx);

        let mut sockets = SocketSet::new(Vec::new());
        let dhcp_handle = if with_dhcp {
            Some(sockets.add(dhcpv4::Socket::new()))
        } else {
            None
        };
        let icmp_handle = sockets.add(icmp_socket);

        Self {
            iface,
            device,
            sockets,
            dhcp_handle,
            icmp_handle,
        }
    }
}

// ---------------------------------------------------------------------------
// DHCP
// ---------------------------------------------------------------------------

/// A DHCPv4 lease: the assigned subnet, the default gateway, and DNS servers.
#[derive(Debug, Clone)]
pub struct DhcpLease {
    pub cidr: Ipv4Cidr,
    pub gateway: Ipv4Address,
    pub dns_servers: Vec<Ipv4Address>,
}

/// Drives the smoltcp poll loop until a DHCPv4 lease is acquired, applying the
/// address and default route to the interface. Terminates at `deadline`.
pub fn acquire_dhcp_lease(
    stack: &mut NetStack,
    deadline: StdInstant,
    verbose: bool,
) -> Result<DhcpLease, NetError> {
    let dhcp_handle = stack.dhcp_handle.ok_or(NetError::DhcpTimeout)?;
    loop {
        if StdInstant::now() >= deadline {
            return Err(NetError::DhcpTimeout);
        }
        let ts = now_smol();
        stack.iface.poll(ts, &mut stack.device, &mut stack.sockets);

        match stack.sockets.get_mut::<dhcpv4::Socket>(dhcp_handle).poll() {
            Some(dhcpv4::Event::Configured(config)) => {
                let cidr = config.address;
                let gateway = config.router.ok_or(NetError::NoGateway)?;
                let dns_servers: Vec<Ipv4Address> = config.dns_servers.iter().copied().collect();

                stack.iface.update_ip_addrs(|addrs| {
                    addrs.clear();
                    let _ = addrs.push(IpCidr::Ipv4(cidr));
                });
                let _ = stack.iface.routes_mut().add_default_ipv4_route(gateway);

                if verbose {
                    eprintln!("DHCP lease: {cidr}, gateway {gateway}");
                }
                return Ok(DhcpLease {
                    cidr,
                    gateway,
                    dns_servers,
                });
            }
            Some(dhcpv4::Event::Deconfigured) => {
                if verbose {
                    eprintln!("DHCP lease lost");
                }
                stack.iface.update_ip_addrs(|addrs| addrs.clear());
                let _ = stack.iface.routes_mut().remove_default_ipv4_route();
            }
            _ => {}
        }

        let ts = now_smol();
        let delay = stack
            .iface
            .poll_delay(ts, &stack.sockets)
            .unwrap_or(SmolDuration::from_millis(50));
        let sleep_ms = delay.total_millis().min(100);
        std::thread::sleep(StdDuration::from_millis(sleep_ms));
    }
}

// ---------------------------------------------------------------------------
// Ping
// ---------------------------------------------------------------------------

/// The result of a single successful echo: its sequence number and RTT.
#[derive(Debug, Clone)]
pub struct PingResult {
    pub seq: u16,
    pub rtt: StdDuration,
}

/// Sends `count` ICMPv4 echo requests to `gateway` at `interval` spacing and
/// collects the replies. Each request is retried while the TX buffer is full
/// and waited on for up to `per_packet_timeout`. Returns the successful
/// results; errors only if no reply arrived at all or a send could not
/// complete.
pub fn ping_gateway(
    stack: &mut NetStack,
    gateway: Ipv4Address,
    count: u32,
    interval: StdDuration,
    per_packet_timeout: StdDuration,
    ident: u16,
    verbose: bool,
) -> Result<Vec<PingResult>, NetError> {
    let mut results = Vec::new();
    let caps = stack.device.capabilities().checksum;

    // Bind the ICMP socket to our identifier so we only receive our echoes.
    {
        let socket = stack.sockets.get_mut::<icmp::Socket>(stack.icmp_handle);
        socket
            .bind(icmp::Endpoint::Ident(ident))
            .map_err(|e| NetError::InvalidConfig(format!("bind ICMP socket: {e}")))?;
    }

    for seq in 0..count {
        let sent_at = StdInstant::now();
        let payload = build_echo_payload(seq as u16, seq, sent_at.elapsed().as_millis() as u64);
        let repr = Icmpv4Repr::EchoRequest {
            ident,
            seq_no: seq as u16,
            data: &payload,
        };

        // Send the echo request, retrying while the TX buffer is full.
        let send_deadline = sent_at + per_packet_timeout;
        loop {
            let socket = stack.sockets.get_mut::<icmp::Socket>(stack.icmp_handle);
            match socket.send(repr.buffer_len(), gateway.into()) {
                Ok(buf) => {
                    let mut packet = Icmpv4Packet::new_unchecked(buf);
                    repr.emit(&mut packet, &caps);
                    break;
                }
                Err(icmp::SendError::BufferFull) => {
                    if StdInstant::now() >= send_deadline {
                        return Err(NetError::IcmpSendFull);
                    }
                    std::thread::sleep(StdDuration::from_millis(10));
                }
                Err(e) => {
                    return Err(NetError::InvalidConfig(format!("send echo: {e}")));
                }
            }
        }
        if verbose {
            eprintln!("seq {seq}: sent to {gateway}");
        }

        // Wait for the matching echo reply.
        let mut got_reply = false;
        let recv_deadline = sent_at + per_packet_timeout;
        while StdInstant::now() < recv_deadline {
            let ts = now_smol();
            stack.iface.poll(ts, &mut stack.device, &mut stack.sockets);
            {
                let socket = stack.sockets.get_mut::<icmp::Socket>(stack.icmp_handle);
                if socket.can_recv() {
                    if let Ok((bytes, src)) = socket.recv() {
                        if let Ok(packet) = Icmpv4Packet::new_checked(bytes) {
                            if let Ok(Icmpv4Repr::EchoReply {
                                ident: rid,
                                seq_no: rseq,
                                ..
                            }) = Icmpv4Repr::parse(&packet, &caps)
                            {
                                if rid == ident && rseq == seq as u16 && src == gateway.into() {
                                    let rtt = StdInstant::now().saturating_duration_since(sent_at);
                                    results.push(PingResult {
                                        seq: seq as u16,
                                        rtt,
                                    });
                                    got_reply = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            let ts = now_smol();
            let delay = stack
                .iface
                .poll_delay(ts, &stack.sockets)
                .unwrap_or(SmolDuration::from_millis(20));
            std::thread::sleep(StdDuration::from_millis(delay.total_millis().min(20)));
        }
        if !got_reply && verbose {
            eprintln!("seq {seq}: timeout");
        }

        // Space packets by the interval (skip the wait after the last one).
        if seq + 1 < count {
            std::thread::sleep(interval);
        }
    }

    if results.is_empty() {
        return Err(NetError::PingTimeout);
    }
    Ok(results)
}

/// The outcome of a full ping run: the lease, the gateway that was pinged,
/// and the per-packet results.
#[derive(Debug, Clone)]
pub struct PingSummary {
    pub lease: DhcpLease,
    pub gateway: Ipv4Address,
    pub results: Vec<PingResult>,
}

/// Parameters for a ping run.
#[derive(Debug, Clone, Copy)]
pub struct PingParams {
    pub count: u32,
    pub interval: StdDuration,
    pub dhcp_timeout: StdDuration,
    pub ping_timeout: StdDuration,
    pub allow_offlink: bool,
    pub ident: u16,
    pub verbose: bool,
    /// When both `static_cidr` and `static_gateway` are set, DHCP is skipped
    /// and this address/route is applied directly.
    pub static_cidr: Option<Ipv4Cidr>,
    pub static_gateway: Option<Ipv4Address>,
}

/// Applies a static address and default route to the interface, mirroring the
/// DHCP `Configured` path.
fn apply_static_lease(stack: &mut NetStack, cidr: Ipv4Cidr, gateway: Ipv4Address) {
    stack.iface.update_ip_addrs(|addrs| {
        addrs.clear();
        let _ = addrs.push(IpCidr::Ipv4(cidr));
    });
    let _ = stack.iface.routes_mut().add_default_ipv4_route(gateway);
}

/// Runs the full ping flow over an established [`Session`]: build the stack,
/// acquire a DHCP lease, validate it, and ping the default gateway.
pub fn run_ping(
    session: Session,
    mac: EthernetAddress,
    params: PingParams,
) -> Result<PingSummary, NetError> {
    let mut stack = NetStack::new(session, mac, params.static_cidr.is_none());
    let lease = match (params.static_cidr, params.static_gateway) {
        (Some(cidr), Some(gateway)) => {
            if params.verbose {
                eprintln!("Static lease: {cidr}, gateway {gateway}");
            }
            apply_static_lease(&mut stack, cidr, gateway);
            DhcpLease {
                cidr,
                gateway,
                dns_servers: Vec::new(),
            }
        }
        _ => acquire_dhcp_lease(
            &mut stack,
            StdInstant::now() + params.dhcp_timeout,
            params.verbose,
        )?,
    };
    let gateway = validate_lease(lease.cidr, Some(lease.gateway), params.allow_offlink)?;
    let results = ping_gateway(
        &mut stack,
        gateway,
        params.count,
        params.interval,
        params.ping_timeout,
        params.ident,
        params.verbose,
    )?;
    Ok(PingSummary {
        lease,
        gateway,
        results,
    })
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_mac_valid() {
        let mac = parse_mac("62:34:56:78:9a:bc").unwrap();
        assert_eq!(mac, DEFAULT_MAC);
    }

    #[test]
    fn parse_mac_rejects_bad_octet() {
        assert!(parse_mac("62:zz:56:78:9a:bc").is_err());
    }

    #[test]
    fn parse_mac_rejects_wrong_length() {
        assert!(parse_mac("62:34:56:78:9a").is_err());
        assert!(parse_mac("62:34:56:78:9a:bc:de").is_err());
    }

    #[test]
    fn validate_mac_accepts_unicast() {
        assert!(validate_mac(&DEFAULT_MAC).is_ok());
    }

    #[test]
    fn validate_mac_rejects_zero_broadcast_multicast() {
        assert!(validate_mac(&EthernetAddress([0; 6])).is_err());
        assert!(validate_mac(&EthernetAddress([0xff; 6])).is_err());
        assert!(validate_mac(&EthernetAddress([0x01, 0, 0, 0, 0, 0])).is_err());
    }

    #[test]
    fn validate_lease_accepts_onlink_gateway() {
        let cidr = Ipv4Cidr::new(Ipv4Address::new(192, 168, 1, 42), 24);
        let gw = Ipv4Address::new(192, 168, 1, 1);
        assert_eq!(validate_lease(cidr, Some(gw), false).unwrap(), gw);
    }

    #[test]
    fn validate_lease_rejects_zero_address() {
        let cidr = Ipv4Cidr::new(Ipv4Address::new(0, 0, 0, 0), 24);
        assert!(validate_lease(cidr, Some(Ipv4Address::new(0, 0, 0, 1)), false).is_err());
    }

    #[test]
    fn validate_lease_rejects_missing_gateway() {
        let cidr = Ipv4Cidr::new(Ipv4Address::new(192, 168, 1, 42), 24);
        assert!(matches!(
            validate_lease(cidr, None, false),
            Err(NetError::NoGateway)
        ));
    }

    #[test]
    fn validate_lease_rejects_offlink_gateway_unless_allowed() {
        let cidr = Ipv4Cidr::new(Ipv4Address::new(192, 168, 1, 42), 24);
        let offlink = Ipv4Address::new(10, 0, 0, 1);
        assert!(validate_lease(cidr, Some(offlink), false).is_err());
        assert_eq!(validate_lease(cidr, Some(offlink), true).unwrap(), offlink);
    }

    #[test]
    fn validate_ping_params_accepts_valid() {
        assert!(
            validate_ping_params(
                4,
                StdDuration::from_millis(1000),
                StdDuration::from_secs(30),
                StdDuration::from_secs(3),
            )
            .is_ok()
        );
    }

    #[test]
    fn validate_ping_params_rejects_bad_values() {
        let ok_interval = StdDuration::from_millis(1000);
        let ok_dhcp = StdDuration::from_secs(30);
        let ok_ping = StdDuration::from_secs(3);
        assert!(validate_ping_params(0, ok_interval, ok_dhcp, ok_ping).is_err());
        assert!(validate_ping_params(101, ok_interval, ok_dhcp, ok_ping).is_err());
        assert!(validate_ping_params(4, StdDuration::from_millis(50), ok_dhcp, ok_ping).is_err());
        assert!(validate_ping_params(4, ok_interval, StdDuration::ZERO, ok_ping).is_err());
        assert!(validate_ping_params(4, ok_interval, ok_dhcp, StdDuration::ZERO).is_err());
    }

    #[test]
    fn build_echo_payload_roundtrip() {
        let payload = build_echo_payload(7, 0xDEAD_BEEF, 123456);
        let seq = u16::from_be_bytes([payload[0], payload[1]]);
        let counter = u32::from_be_bytes([payload[2], payload[3], payload[4], payload[5]]);
        let ts = u64::from_be_bytes([
            payload[6],
            payload[7],
            payload[8],
            payload[9],
            payload[10],
            payload[11],
            payload[12],
            payload[13],
        ]);
        assert_eq!(seq, 7);
        assert_eq!(counter, 0xDEAD_BEEF);
        assert_eq!(ts, 123456);
    }

    #[test]
    fn echo_request_emit_parse_roundtrip() {
        let ident = 0x1234;
        let seq = 7u16;
        let data = [0xAAu8; 8];
        let repr = Icmpv4Repr::EchoRequest {
            ident,
            seq_no: seq,
            data: &data,
        };
        let len = repr.buffer_len();
        let mut buf = [0u8; 32];
        {
            let mut packet = Icmpv4Packet::new_unchecked(&mut buf[..len]);
            repr.emit(&mut packet, &ChecksumCapabilities::default());
        }
        let packet = Icmpv4Packet::new_checked(&buf[..len]).unwrap();
        let parsed = Icmpv4Repr::parse(&packet, &ChecksumCapabilities::default()).unwrap();
        match parsed {
            Icmpv4Repr::EchoRequest {
                ident: pid,
                seq_no: pseq,
                data: pdata,
            } => {
                assert_eq!(pid, ident);
                assert_eq!(pseq, seq);
                assert_eq!(pdata, data);
            }
            other => panic!("expected EchoRequest, got {other:?}"),
        }
    }
}
