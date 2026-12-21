#![forbid(unsafe_code)]

//! M1 Multi-node transport runtime, NIC selector, and Sans-IO `TransportIo` abstraction
//! (Phase 0 skeleton).

pub mod drr;
pub mod error;
pub mod framer;
pub mod loopback;
pub mod mdh2;
pub mod mdp1;
pub mod media;
pub mod mio_transport;
pub mod nic;

pub use drr::{BulkFrame, BulkPriority, DrrScheduler};
pub use error::{NetError, NetResult};
pub use framer::{
    encode_plain_v2_frame, seal_early_frame, seal_mdf3_frame, FramerStage, HandshakeFrame,
    PlainFrame, RawMdf3Frame, TcpStreamFramer,
};
pub use loopback::{LoopbackNetwork, LoopbackTransport};
pub use mdh2::{
    encode_mdh2_frame, negotiate_as_initiator, negotiate_as_responder, split_mdh2_frame,
    ClientHello, HandshakePolicy, Negotiated, PeerVersionMemory, ProtoVersion, ServerHello,
};
pub use mdp1::{
    decode_mdc1_verified, decode_mdp1, demux_discovery, encode_beacon, encode_mdc1, mdc1_tag64,
    BeaconPacket, DiscoveryDatagram, Mdp1Packet, RttProbePacket,
};
pub use media::{
    demux_media, peek_mda2_route_key, Mda2RouteKey, MediaDatagram, MediaKind, MediaRoute,
    MediaRouter,
};
pub use mio_transport::{MioTransport, TransportIoExt};
pub use nic::{HeartbeatStatus, HeartbeatTracker, NicSelector};

use midisplay_clock::ClockSnapshot;
use midisplay_crypto::CipherSuiteId;
use midisplay_proto::{CapabilityFlags, HostId, HostShortId};
use serde::{Deserialize, Serialize};
use std::io;
use std::net::SocketAddr;
use std::time::Duration;

/// 3-tier NIC preference rank (RUST_CORE_SPEC §3.3.3).
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
pub enum NicTier {
    /// Tier 0: Direct Thunderbolt / USB-C link-local bridge.
    DirectWired = 0,
    /// Tier 1: Wired Ethernet LAN.
    WiredLan = 1,
    /// Tier 2: Wi-Fi.
    Wifi = 2,
}

/// Logical handle for an enumerated network interface.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct NicId(pub u32);

/// Logical handle for a TCP listener.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct ListenerId(pub u32);

/// Logical handle for a TCP connection.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct ConnId(pub u32);

/// Logical handle for a bound UDP socket.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct UdpId(pub u32);

/// DSCP marking class for socket QoS hooks.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Dscp {
    Cs0 = 0,
    Cs1 = 8,
    Af41 = 34,
    Ef = 46,
}

/// Network interface descriptor returned by `TransportIo::nics`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NicInfo {
    pub id: NicId,
    pub name: String,
    pub tier: NicTier,
    pub link_speed_mbps: u32,
    pub is_wired: bool,
}

/// Platform-discovered peer address hint injected from shell (e.g. Bonjour / mDNS).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PeerHint {
    pub host_id: Option<HostId>,
    pub addr: SocketAddr,
    pub nic_tier: NicTier,
}

/// Sans-IO network event yielded by `TransportIo::poll`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum IoEvent {
    TcpAccepted {
        listener: ListenerId,
        conn: ConnId,
        peer: SocketAddr,
    },
    TcpReadable {
        conn: ConnId,
    },
    TcpClosed {
        conn: ConnId,
    },
    UdpReadable {
        socket: UdpId,
    },
}

/// Sans-IO transport abstraction (production: `mio`+`socket2`, sim: in-memory switch).
pub trait TransportIo: Send {
    fn nics(&self) -> Vec<NicInfo>;
    fn tcp_listen(&mut self, port: u16) -> io::Result<ListenerId>;
    fn tcp_connect(&mut self, to: SocketAddr, via: NicId) -> io::Result<ConnId>;
    fn udp_bind(&mut self, port: u16, via: Option<NicId>) -> io::Result<UdpId>;
    fn send_tcp(&mut self, c: ConnId, frame: &[u8]) -> io::Result<usize>;
    fn send_udp(&mut self, u: UdpId, to: SocketAddr, dgram: &[u8], dscp: Dscp)
        -> io::Result<usize>;
    fn poll(&mut self, timeout: Duration, out: &mut Vec<IoEvent>) -> io::Result<()>;
}

/// Summary of a connected or discovered peer node.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PeerSummary {
    pub host_id: HostId,
    pub host_short_id: HostShortId,
    pub host_name: String,
    pub os_tag: String,
    pub capabilities: CapabilityFlags,
    pub rtt_us: i32,
    pub cipher_suite: u8,
}

impl PeerSummary {
    pub fn with_suite(
        host_id: HostId,
        host_name: impl Into<String>,
        os_tag: impl Into<String>,
        capabilities: CapabilityFlags,
        rtt_us: i32,
        suite: CipherSuiteId,
    ) -> Self {
        let host_short_id = host_id.short_id();
        Self {
            host_id,
            host_short_id,
            host_name: host_name.into(),
            os_tag: os_tag.into(),
            capabilities,
            rtt_us,
            cipher_suite: suite as u8,
        }
    }
}

/// Deterministic outbound initiator rule: lexicographically smaller `HostId` dials out.
#[inline]
pub fn should_dial_outbound(local: &HostId, remote: &HostId) -> bool {
    local.as_str() < remote.as_str()
}

/// Helper linking network heartbeat timestamps to the M2 clock snapshot.
#[inline]
pub fn stamp_net_event_unified_us(clock: &ClockSnapshot, local_us: i64) -> i64 {
    clock.local_to_unified_us(local_us).0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn deterministic_outbound_dial_order() {
        let a = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let b = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();
        assert!(should_dial_outbound(&a, &b));
        assert!(!should_dial_outbound(&b, &a));
        assert!(!should_dial_outbound(&a, &a));
    }

    #[test]
    fn nic_tier_ordering_prefers_direct_wired() {
        assert!(NicTier::DirectWired < NicTier::WiredLan);
        assert!(NicTier::WiredLan < NicTier::Wifi);
    }
}
