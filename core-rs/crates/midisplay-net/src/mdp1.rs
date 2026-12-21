//! UDP 49527: `MDP1` discovery beacon / RTT probe JSON codec, `MDC1` 37-byte clock probe
//! authentication helpers and the 4-byte-magic demultiplexer (RUST_CORE_SPEC §3.1–3.3).

use crate::error::{NetError, NetResult};
use midisplay_clock::{Mdc1ProbeBody, MDC1_FRAME_SIZE, MDC1_MAGIC, MDC1_TAG_SIZE};
use midisplay_crypto::legacy::{compute_hmac_sha256_tag64, verify_hmac_sha256_tag64};
use midisplay_proto::{MAGIC_CLOCK_V1, MAGIC_DISCOVERY_V1};
use serde::{Deserialize, Serialize};

/// Maximum JSON size of an `MDP1` datagram body (`PeerWireConstants.maxUdpPacketBytes`).
pub const MDP1_MAX_JSON_BYTES: usize = 512;
/// Largest datagram handled on UDP 49527 (`MDP1` magic + 512 B JSON).
pub const DISCOVERY_MAX_DATAGRAM: usize = 4 + MDP1_MAX_JSON_BYTES;

/// v2-compatible `MDP1` beacon / discover packet with optional v3 extension keys.
///
/// Unknown keys are ignored on decode (v2 peers do the same), `protoMax` / `capsHex` are only
/// serialised when present so that a v2-only beacon stays byte-identical to the legacy encoding.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct BeaconPacket {
    pub v: u32,
    /// `"beacon"` or `"discover"`.
    pub kind: String,
    pub host_id: String,
    pub host_name: String,
    #[serde(default = "default_os")]
    pub os: String,
    #[serde(default = "default_ctrl_port")]
    pub ctrl_port: u16,
    #[serde(default = "default_bulk_port")]
    pub bulk_port: u16,
    #[serde(default)]
    pub is_link_local: bool,
    #[serde(default)]
    pub is_wired_hint: bool,
    #[serde(default)]
    pub ts_ms: i64,
    /// Highest protocol version spoken by the sender (`3` for v3 nodes).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub proto_max: Option<u8>,
    /// 64-bit `CapabilityFlags` as `"0x%016X"`.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub caps_hex: Option<String>,
}

fn default_os() -> String {
    "windows".to_string()
}
fn default_ctrl_port() -> u16 {
    midisplay_proto::PORT_CONTROL_TCP
}
fn default_bulk_port() -> u16 {
    midisplay_proto::PORT_BULK_TCP
}

impl BeaconPacket {
    /// `kind` of a periodic broadcast beacon.
    pub const KIND_BEACON: &'static str = "beacon";
    /// `kind` of an active discovery request.
    pub const KIND_DISCOVER: &'static str = "discover";

    /// Builds a v2-wire (`v: 2`) beacon on the frozen control/bulk ports.
    pub fn new(
        kind: &str,
        host_id: impl Into<String>,
        host_name: impl Into<String>,
        os: impl Into<String>,
        ts_ms: i64,
    ) -> Self {
        Self {
            v: 2,
            kind: kind.to_string(),
            host_id: host_id.into(),
            host_name: host_name.into(),
            os: os.into().to_lowercase(),
            ctrl_port: default_ctrl_port(),
            bulk_port: default_bulk_port(),
            is_link_local: false,
            is_wired_hint: false,
            ts_ms,
            proto_max: None,
            caps_hex: None,
        }
    }

    /// Adds the optional v3 advertisement (`protoMax`, `capsHex`).
    pub fn with_v3(mut self, caps: u64) -> Self {
        self.proto_max = Some(3);
        self.caps_hex = Some(format_caps_hex(caps));
        self
    }

    /// Parsed `capsHex`, if present and well formed.
    pub fn caps(&self) -> Option<u64> {
        self.caps_hex.as_deref().and_then(parse_caps_hex)
    }

    /// Effective highest protocol version of the sender (v2 when `protoMax` is absent).
    pub fn effective_proto_max(&self) -> u8 {
        self.proto_max.unwrap_or(2)
    }
}

/// v2 RTT probe (`"ping"` / `"pong"`) carried on UDP 49527 under the `MDP1` magic.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct RttProbePacket {
    pub v: u32,
    /// `"ping"` or `"pong"`.
    pub kind: String,
    pub host_id: String,
    pub seq: u32,
    pub sent_us: i64,
}

/// Decoded `MDP1` datagram.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Mdp1Packet {
    Beacon(BeaconPacket),
    Discover(BeaconPacket),
    RttProbe(RttProbePacket),
}

#[derive(Deserialize)]
struct KindProbe {
    v: u32,
    kind: String,
}

fn encode_json<T: Serialize>(value: &T) -> NetResult<Vec<u8>> {
    let json = serde_json::to_vec(value).map_err(|e| NetError::InvalidJson(e.to_string()))?;
    if json.len() > MDP1_MAX_JSON_BYTES {
        return Err(NetError::InvalidLength(json.len()));
    }
    let mut out = Vec::with_capacity(4 + json.len());
    out.extend_from_slice(&MAGIC_DISCOVERY_V1);
    out.extend_from_slice(&json);
    Ok(out)
}

/// Encodes `"MDP1" || JSON` (JSON `<= 512 B`).
pub fn encode_beacon(pkt: &BeaconPacket) -> NetResult<Vec<u8>> {
    encode_json(pkt)
}

/// Encodes an RTT ping/pong probe as `"MDP1" || JSON`.
pub fn encode_rtt_probe(pkt: &RttProbePacket) -> NetResult<Vec<u8>> {
    encode_json(pkt)
}

/// Decodes a full `MDP1` datagram (magic + JSON). Requires `v == 2` as in the legacy decoders
/// (v3 nodes keep `v: 2` on the wire and signal `protoMax` instead).
pub fn decode_mdp1(datagram: &[u8]) -> NetResult<Mdp1Packet> {
    if datagram.len() <= 4 {
        return Err(NetError::InvalidLength(datagram.len()));
    }
    let magic = [datagram[0], datagram[1], datagram[2], datagram[3]];
    if magic != MAGIC_DISCOVERY_V1 {
        return Err(NetError::InvalidMagic(magic));
    }
    let body = &datagram[4..];
    if body.len() > MDP1_MAX_JSON_BYTES {
        return Err(NetError::InvalidLength(body.len()));
    }
    let probe: KindProbe =
        serde_json::from_slice(body).map_err(|e| NetError::InvalidJson(e.to_string()))?;
    if probe.v != 2 {
        return Err(NetError::InvalidJson(format!(
            "unsupported version {}",
            probe.v
        )));
    }
    match probe.kind.as_str() {
        "beacon" => Ok(Mdp1Packet::Beacon(parse_json(body)?)),
        "discover" => Ok(Mdp1Packet::Discover(parse_json(body)?)),
        "ping" | "pong" => Ok(Mdp1Packet::RttProbe(parse_json(body)?)),
        other => Err(NetError::InvalidJson(format!("unknown udp kind {other}"))),
    }
}

fn parse_json<T: for<'de> Deserialize<'de>>(body: &[u8]) -> NetResult<T> {
    serde_json::from_slice(body).map_err(|e| NetError::InvalidJson(e.to_string()))
}

/// Formats 64-bit capability flags as `"0x%016X"`.
pub fn format_caps_hex(caps: u64) -> String {
    format!("0x{caps:016X}")
}

/// Parses `"0x..."` / bare hex capability strings.
pub fn parse_caps_hex(s: &str) -> Option<u64> {
    let t = s.trim();
    let t = t
        .strip_prefix("0x")
        .or_else(|| t.strip_prefix("0X"))
        .unwrap_or(t);
    if t.is_empty() || t.len() > 16 {
        return None;
    }
    u64::from_str_radix(t, 16).ok()
}

// ───────────────────────────── MDC1 ─────────────────────────────

/// `Tag64 = HMAC-SHA256(k_clock, "MDC1" || body || src_short || dst_short)[0..8]` (spec §4.3).
pub fn mdc1_tag64(
    k_clock: &[u8],
    body: &Mdc1ProbeBody,
    src_short: u32,
    dst_short: u32,
) -> [u8; MDC1_TAG_SIZE] {
    let (prefix, ids) = mdc1_mac_input(body, src_short, dst_short);
    compute_hmac_sha256_tag64(k_clock, &prefix, &ids)
}

fn mdc1_mac_input(body: &Mdc1ProbeBody, src_short: u32, dst_short: u32) -> ([u8; 29], [u8; 8]) {
    let mut prefix = [0u8; 29];
    prefix[..4].copy_from_slice(&MDC1_MAGIC);
    prefix[4..].copy_from_slice(&body.encode_to_array());
    let mut ids = [0u8; 8];
    ids[..4].copy_from_slice(&src_short.to_be_bytes());
    ids[4..].copy_from_slice(&dst_short.to_be_bytes());
    (prefix, ids)
}

/// Encodes an authenticated 37-byte `MDC1` datagram.
pub fn encode_mdc1(
    k_clock: &[u8],
    body: &Mdc1ProbeBody,
    src_short: u32,
    dst_short: u32,
) -> [u8; MDC1_FRAME_SIZE] {
    body.encode_frame_with_tag(mdc1_tag64(k_clock, body, src_short, dst_short))
}

/// Decodes a 37-byte `MDC1` datagram **and** verifies its Tag64 in constant time.
///
/// `src_short` is the sender's `HostShortId`, `dst_short` the receiver's.
pub fn decode_mdc1_verified(
    k_clock: &[u8],
    datagram: &[u8],
    src_short: u32,
    dst_short: u32,
) -> NetResult<Mdc1ProbeBody> {
    let (body, tag) = Mdc1ProbeBody::decode_frame(datagram)?;
    let (prefix, ids) = mdc1_mac_input(&body, src_short, dst_short);
    if verify_hmac_sha256_tag64(k_clock, &prefix, &ids, &tag) {
        Ok(body)
    } else {
        Err(NetError::Crypto(midisplay_crypto::CryptoError::AuthFail))
    }
}

/// Builds the `Pong` answer for a verified `Ping` (`t2` = receive, `t3` = send timestamp).
pub fn mdc1_make_pong(ping: &Mdc1ProbeBody, t2_us: i64, t3_us: i64) -> Mdc1ProbeBody {
    Mdc1ProbeBody::pong(ping.t1_us, t2_us, t3_us)
}

// ───────────────────────────── demux ─────────────────────────────

/// Datagram class on UDP 49527 selected by the first 4 bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DiscoveryKind {
    Mdp1,
    Mdc1,
}

/// Classifies a UDP 49527 datagram by magic without parsing it.
pub fn classify_discovery(datagram: &[u8]) -> Option<DiscoveryKind> {
    let magic: [u8; 4] = datagram.get(..4)?.try_into().ok()?;
    match magic {
        MAGIC_DISCOVERY_V1 => Some(DiscoveryKind::Mdp1),
        MAGIC_CLOCK_V1 => Some(DiscoveryKind::Mdc1),
        _ => None,
    }
}

/// Demultiplexed UDP 49527 datagram. `Mdc1` is **not yet authenticated**; the tag needs the
/// per-peer `k_clock` and short ids, so call [`decode_mdc1_verified`] with the raw bytes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DiscoveryDatagram {
    Mdp1(Mdp1Packet),
    Mdc1 {
        body: Mdc1ProbeBody,
        tag64: [u8; MDC1_TAG_SIZE],
    },
}

/// Single-socket demultiplexer for UDP 49527 (`MDP1` / `MDC1`).
pub fn demux_discovery(datagram: &[u8]) -> NetResult<DiscoveryDatagram> {
    match classify_discovery(datagram) {
        Some(DiscoveryKind::Mdp1) => decode_mdp1(datagram).map(DiscoveryDatagram::Mdp1),
        Some(DiscoveryKind::Mdc1) => {
            let (body, tag64) = Mdc1ProbeBody::decode_frame(datagram)?;
            Ok(DiscoveryDatagram::Mdc1 { body, tag64 })
        }
        None => {
            let mut m = [0u8; 4];
            let n = datagram.len().min(4);
            m[..n].copy_from_slice(&datagram[..n]);
            Err(NetError::InvalidMagic(m))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn beacon() -> BeaconPacket {
        BeaconPacket::new(
            BeaconPacket::KIND_BEACON,
            "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58",
            "MacBook-Pro",
            "MacOS",
            1_766_169_667_000,
        )
    }

    #[test]
    fn v2_beacon_has_no_v3_keys_and_round_trips() {
        let b = beacon();
        let bytes = encode_beacon(&b).unwrap();
        assert_eq!(&bytes[..4], b"MDP1");
        let text = std::str::from_utf8(&bytes[4..]).unwrap();
        assert!(!text.contains("protoMax") && !text.contains("capsHex"));
        assert!(text.contains("\"hostId\"") && text.contains("\"ctrlPort\":49528"));
        match decode_mdp1(&bytes).unwrap() {
            Mdp1Packet::Beacon(d) => {
                assert_eq!(d, b);
                assert_eq!(d.effective_proto_max(), 2);
                assert_eq!(d.os, "macos");
            }
            other => panic!("unexpected {other:?}"),
        }
    }

    #[test]
    fn v3_beacon_carries_proto_max_and_caps_within_512() {
        let b = beacon().with_v3(0xFFFF);
        let bytes = encode_beacon(&b).unwrap();
        assert!(bytes.len() - 4 <= 512);
        let Mdp1Packet::Beacon(d) = decode_mdp1(&bytes).unwrap() else {
            panic!()
        };
        assert_eq!(d.proto_max, Some(3));
        assert_eq!(d.caps_hex.as_deref(), Some("0x000000000000FFFF"));
        assert_eq!(d.caps(), Some(0xFFFF));
    }

    #[test]
    fn legacy_beacon_with_missing_optionals_and_unknown_keys_decodes() {
        let json = br#"{"v":2,"kind":"discover","hostId":"a","hostName":"b","future":123}"#;
        let mut dg = b"MDP1".to_vec();
        dg.extend_from_slice(json);
        let Mdp1Packet::Discover(d) = decode_mdp1(&dg).unwrap() else {
            panic!()
        };
        assert_eq!(d.ctrl_port, 49528);
        assert_eq!(d.bulk_port, 49529);
        assert_eq!(d.os, "windows");
    }

    #[test]
    fn rtt_probe_round_trip() {
        let p = RttProbePacket {
            v: 2,
            kind: "ping".into(),
            host_id: "h".into(),
            seq: 7,
            sent_us: 123,
        };
        let bytes = encode_rtt_probe(&p).unwrap();
        assert_eq!(decode_mdp1(&bytes).unwrap(), Mdp1Packet::RttProbe(p));
    }

    #[test]
    fn oversize_and_malformed_are_rejected() {
        let mut b = beacon();
        b.host_name = "x".repeat(600);
        assert!(matches!(encode_beacon(&b), Err(NetError::InvalidLength(_))));
        assert!(matches!(
            decode_mdp1(b"MDP1"),
            Err(NetError::InvalidLength(4))
        ));
        assert!(matches!(
            decode_mdp1(b"MDQ1{}"),
            Err(NetError::InvalidMagic(_))
        ));
        assert!(matches!(
            decode_mdp1(b"MDP1{nope"),
            Err(NetError::InvalidJson(_))
        ));
        assert!(matches!(
            decode_mdp1(br#"MDP1{"v":3,"kind":"beacon"}"#),
            Err(NetError::InvalidJson(_))
        ));
        assert!(matches!(
            decode_mdp1(br#"MDP1{"v":2,"kind":"bogus"}"#),
            Err(NetError::InvalidJson(_))
        ));
        let mut big = b"MDP1".to_vec();
        big.extend(std::iter::repeat(b' ').take(600));
        assert!(matches!(
            decode_mdp1(&big),
            Err(NetError::InvalidLength(600))
        ));
    }

    #[test]
    fn caps_hex_parsing() {
        assert_eq!(parse_caps_hex("0x000000000000FFFF"), Some(0xFFFF));
        assert_eq!(parse_caps_hex("ff"), Some(0xFF));
        assert_eq!(parse_caps_hex("0x"), None);
        assert_eq!(parse_caps_hex("0x1FFFFFFFFFFFFFFFF"), None);
        assert_eq!(parse_caps_hex("zz"), None);
    }

    #[test]
    fn mdc1_is_37_bytes_and_authenticated() {
        let key = [0x42u8; 32];
        let body = Mdc1ProbeBody::ping(9_000_000_000);
        let frame = encode_mdc1(&key, &body, 0x4679_AD09, 0xEBE2_8462);
        assert_eq!(frame.len(), 37);
        assert_eq!(&frame[..4], b"MDC1");
        let ok = decode_mdc1_verified(&key, &frame, 0x4679_AD09, 0xEBE2_8462).unwrap();
        assert_eq!(ok, body);
        // wrong key / swapped ids / flipped body bit => AuthFail
        assert!(decode_mdc1_verified(&[1u8; 32], &frame, 0x4679_AD09, 0xEBE2_8462).is_err());
        assert!(decode_mdc1_verified(&key, &frame, 0xEBE2_8462, 0x4679_AD09).is_err());
        let mut tampered = frame;
        tampered[10] ^= 1;
        assert_eq!(
            decode_mdc1_verified(&key, &tampered, 0x4679_AD09, 0xEBE2_8462),
            Err(NetError::Crypto(midisplay_crypto::CryptoError::AuthFail))
        );
    }

    #[test]
    fn mdc1_tag_equals_direct_hmac_of_concatenation() {
        let key = b"k_clock";
        let body = Mdc1ProbeBody::pong(1, 2, 3);
        let mut msg = Vec::new();
        msg.extend_from_slice(b"MDC1");
        msg.extend_from_slice(&body.encode_to_array());
        msg.extend_from_slice(&5u32.to_be_bytes());
        msg.extend_from_slice(&6u32.to_be_bytes());
        assert_eq!(
            mdc1_tag64(key, &body, 5, 6),
            compute_hmac_sha256_tag64(key, &msg, &[])
        );
        let pong = mdc1_make_pong(&Mdc1ProbeBody::ping(10), 20, 30);
        assert_eq!(pong, Mdc1ProbeBody::pong(10, 20, 30));
    }

    #[test]
    fn demux_routes_by_magic() {
        let key = [9u8; 32];
        let mdc1 = encode_mdc1(&key, &Mdc1ProbeBody::ping(5), 1, 2);
        assert_eq!(classify_discovery(&mdc1), Some(DiscoveryKind::Mdc1));
        match demux_discovery(&mdc1).unwrap() {
            DiscoveryDatagram::Mdc1 { body, tag64 } => {
                assert_eq!(body, Mdc1ProbeBody::ping(5));
                assert_eq!(tag64, mdc1[29..37]);
            }
            other => panic!("{other:?}"),
        }
        let mdp1 = encode_beacon(&beacon()).unwrap();
        assert_eq!(classify_discovery(&mdp1), Some(DiscoveryKind::Mdp1));
        assert!(matches!(
            demux_discovery(&mdp1).unwrap(),
            DiscoveryDatagram::Mdp1(Mdp1Packet::Beacon(_))
        ));
        assert!(matches!(
            demux_discovery(b"MDA2xxxx"),
            Err(NetError::InvalidMagic(_))
        ));
        assert!(matches!(
            demux_discovery(b"MD"),
            Err(NetError::InvalidMagic(_))
        ));
        assert!(demux_discovery(&mdc1[..36]).is_err());
    }
}
