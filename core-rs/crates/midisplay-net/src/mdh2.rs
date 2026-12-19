//! TCP 49528/49529 `MDH2` plaintext handshake frame codec and v2 <-> v3 negotiation
//! (RUST_CORE_SPEC §3.4.1, §3.5).
//!
//! Wire: `[4B "MDH2"][4B BE len <= 16384][UTF-8 JSON]`. `client_hello` keeps `"v": 2` and only
//! *appends* optional keys (`vMax`, `caps`, `noisePub`, `resume`) so v2 peers answer as v2.

use crate::error::{NetError, NetResult};
use crate::mdp1::{format_caps_hex, parse_caps_hex};
use base64::engine::general_purpose::STANDARD as B64;
use base64::Engine as _;
use midisplay_proto::MAGIC_HANDSHAKE_V2;
use serde::{Deserialize, Serialize};

/// Maximum `MDH2` JSON body length.
pub const MDH2_MAX_JSON_BYTES: usize = 16_384;
/// `MDH2` header size (`magic(4) || len(4)`).
pub const MDH2_HEADER_LEN: usize = 8;

/// Encodes a complete `MDH2` frame around `json`.
pub fn encode_mdh2_frame(json: &[u8]) -> NetResult<Vec<u8>> {
    if json.is_empty() || json.len() > MDH2_MAX_JSON_BYTES {
        return Err(NetError::InvalidLength(json.len()));
    }
    let mut out = Vec::with_capacity(MDH2_HEADER_LEN + json.len());
    out.extend_from_slice(&MAGIC_HANDSHAKE_V2);
    out.extend_from_slice(&(json.len() as u32).to_be_bytes());
    out.extend_from_slice(json);
    Ok(out)
}

/// Validates an `MDH2` header and returns the JSON body length.
pub fn parse_mdh2_header(header: &[u8]) -> NetResult<usize> {
    if header.len() < MDH2_HEADER_LEN {
        return Err(NetError::Truncated {
            expected: MDH2_HEADER_LEN,
            actual: header.len(),
        });
    }
    let magic = [header[0], header[1], header[2], header[3]];
    if magic != MAGIC_HANDSHAKE_V2 {
        return Err(NetError::InvalidMagic(magic));
    }
    let len = u32::from_be_bytes([header[4], header[5], header[6], header[7]]) as usize;
    if len == 0 || len > MDH2_MAX_JSON_BYTES {
        return Err(NetError::InvalidLength(len));
    }
    Ok(len)
}

/// Splits one complete `MDH2` frame off the front of `buf`.
///
/// Returns `Ok(Some((json_range_end, total_len)))`-style data as `(json, total_len)` where
/// `total_len` is the exact number of bytes consumed (header + JSON). Never consumes more:
/// sticky bytes after `total_len` belong to the next protocol layer.
pub fn split_mdh2_frame(buf: &[u8]) -> NetResult<Option<(&[u8], usize)>> {
    if buf.len() < MDH2_HEADER_LEN {
        // Fail fast on an obviously wrong magic prefix.
        let n = buf.len().min(4);
        if buf[..n] != MAGIC_HANDSHAKE_V2[..n] {
            let mut m = [0u8; 4];
            m[..n].copy_from_slice(&buf[..n]);
            return Err(NetError::InvalidMagic(m));
        }
        return Ok(None);
    }
    let len = parse_mdh2_header(buf)?;
    let total = MDH2_HEADER_LEN + len;
    if buf.len() < total {
        return Ok(None);
    }
    Ok(Some((&buf[MDH2_HEADER_LEN..total], total)))
}

/// `client_hello` JSON (field order matches Golden Vector G2).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ClientHello {
    #[serde(rename = "type")]
    pub kind: String,
    pub v: u8,
    pub channel: String,
    pub host_id: String,
    pub host_name: String,
    pub os: String,
    pub client_ts_ms: i64,
    #[serde(default, rename = "vMax", skip_serializing_if = "Option::is_none")]
    pub v_max: Option<u8>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub caps: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub noise_pub: Option<String>,
    /// Session ticket (base64) for 0-RTT style resumption.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub resume: Option<String>,
}

impl ClientHello {
    /// v2-wire hello without any v3 extension.
    pub fn v2(
        channel: &str,
        host_id: impl Into<String>,
        host_name: impl Into<String>,
        os: impl Into<String>,
        client_ts_ms: i64,
    ) -> Self {
        Self {
            kind: "client_hello".into(),
            v: 2,
            channel: channel.into(),
            host_id: host_id.into(),
            host_name: host_name.into(),
            os: os.into().to_lowercase(),
            client_ts_ms,
            v_max: None,
            caps: None,
            noise_pub: None,
            resume: None,
        }
    }

    /// Appends the v3 advertisement (`vMax: 3`, `caps`, `noisePub`).
    pub fn with_v3(mut self, caps: u64, noise_pub: &[u8; 32]) -> Self {
        self.v_max = Some(3);
        self.caps = Some(format_caps_hex(caps));
        self.noise_pub = Some(B64.encode(noise_pub));
        self
    }

    /// Appends a resume ticket blob.
    pub fn with_resume(mut self, ticket: &[u8]) -> Self {
        self.resume = Some(B64.encode(ticket));
        self
    }

    /// Highest protocol version offered by the peer (`2` when `vMax` is absent).
    pub fn effective_v_max(&self) -> u8 {
        self.v_max.unwrap_or(2)
    }

    /// Decoded 32-byte x25519 static public key.
    pub fn noise_pub_bytes(&self) -> Option<[u8; 32]> {
        decode_noise_pub(self.noise_pub.as_deref())
    }

    /// Decoded resume ticket bytes.
    pub fn resume_bytes(&self) -> Option<Vec<u8>> {
        self.resume.as_deref().and_then(|s| B64.decode(s).ok())
    }

    /// Parsed peer capability word.
    pub fn caps_bits(&self) -> Option<u64> {
        self.caps.as_deref().and_then(parse_caps_hex)
    }

    /// Serialises into a complete `MDH2` frame.
    pub fn encode_frame(&self) -> NetResult<Vec<u8>> {
        encode_mdh2_frame(&to_json(self)?)
    }

    /// Parses the JSON body of a `client_hello` frame.
    pub fn from_json(json: &[u8]) -> NetResult<Self> {
        let h: Self = from_json(json)?;
        if h.kind != "client_hello" {
            return Err(NetError::InvalidJson(format!("unexpected type {}", h.kind)));
        }
        Ok(h)
    }
}

/// `server_hello` JSON (field order matches Golden Vector G2).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct ServerHello {
    #[serde(rename = "type")]
    pub kind: String,
    pub v: u8,
    pub ok: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    #[serde(default, rename = "vSelected", skip_serializing_if = "Option::is_none")]
    pub v_selected: Option<u8>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub host_name: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub os: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub client_ts_echo_ms: Option<i64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub server_ts_ms: Option<i64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub caps: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub noise_pub: Option<String>,
}

impl ServerHello {
    /// Rejection hello.
    pub fn rejected(error: impl Into<String>) -> Self {
        Self {
            kind: "server_hello".into(),
            v: 2,
            ok: false,
            error: Some(error.into()),
            v_selected: None,
            host_id: None,
            host_name: None,
            os: None,
            client_ts_echo_ms: None,
            server_ts_ms: None,
            caps: None,
            noise_pub: None,
        }
    }

    /// Accepting hello for the negotiated `outcome` (v2: no `vSelected`/`caps`/`noisePub`).
    #[allow(clippy::too_many_arguments)]
    pub fn accepted(
        outcome: &Negotiated,
        host_id: impl Into<String>,
        host_name: impl Into<String>,
        os: impl Into<String>,
        client_ts_echo_ms: i64,
        server_ts_ms: i64,
        local_caps: u64,
        local_noise_pub: &[u8; 32],
    ) -> Self {
        let v3 = outcome.version == ProtoVersion::V3;
        Self {
            kind: "server_hello".into(),
            v: 2,
            ok: true,
            error: None,
            v_selected: v3.then_some(3),
            host_id: Some(host_id.into()),
            host_name: Some(host_name.into()),
            os: Some(os.into().to_lowercase()),
            client_ts_echo_ms: Some(client_ts_echo_ms),
            server_ts_ms: Some(server_ts_ms),
            caps: v3.then(|| format_caps_hex(local_caps)),
            noise_pub: v3.then(|| B64.encode(local_noise_pub)),
        }
    }

    /// Version selected by the responder (`2` when `vSelected` is absent).
    pub fn effective_selected(&self) -> u8 {
        self.v_selected.unwrap_or(2)
    }

    /// Decoded 32-byte x25519 static public key.
    pub fn noise_pub_bytes(&self) -> Option<[u8; 32]> {
        decode_noise_pub(self.noise_pub.as_deref())
    }

    /// Parsed peer capability word.
    pub fn caps_bits(&self) -> Option<u64> {
        self.caps.as_deref().and_then(parse_caps_hex)
    }

    /// Serialises into a complete `MDH2` frame.
    pub fn encode_frame(&self) -> NetResult<Vec<u8>> {
        encode_mdh2_frame(&to_json(self)?)
    }

    /// Parses the JSON body of a `server_hello` frame.
    pub fn from_json(json: &[u8]) -> NetResult<Self> {
        let h: Self = from_json(json)?;
        if h.kind != "server_hello" {
            return Err(NetError::InvalidJson(format!("unexpected type {}", h.kind)));
        }
        Ok(h)
    }
}

fn decode_noise_pub(s: Option<&str>) -> Option<[u8; 32]> {
    let raw = B64.decode(s?).ok()?;
    raw.try_into().ok()
}

fn to_json<T: Serialize>(v: &T) -> NetResult<Vec<u8>> {
    serde_json::to_vec(v).map_err(|e| NetError::InvalidJson(e.to_string()))
}

fn from_json<T: for<'de> Deserialize<'de>>(json: &[u8]) -> NetResult<T> {
    serde_json::from_slice(json).map_err(|e| NetError::InvalidJson(e.to_string()))
}

/// Negotiated data-plane protocol generation.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum ProtoVersion {
    /// v2 `PeerPlaintextFrame` + `MDA1`.
    V2 = 2,
    /// v3 Noise + `MDF3` (+ `MDA2`).
    V3 = 3,
}

/// Persistent per-peer downgrade memory (`min_proto_seen`).
///
/// Once a peer has completed a v3 handshake the value is `3` and a later v2-only answer is
/// rejected with [`NetError::DowngradeBlocked`] unless the user explicitly allowed downgrade.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PeerVersionMemory {
    pub min_proto_seen: u8,
}

impl Default for PeerVersionMemory {
    fn default() -> Self {
        Self { min_proto_seen: 2 }
    }
}

impl PeerVersionMemory {
    /// Fresh memory (peer never seen on v3).
    pub const fn new() -> Self {
        Self { min_proto_seen: 2 }
    }

    /// Restores persisted state.
    pub const fn from_seen(min_proto_seen: u8) -> Self {
        Self { min_proto_seen }
    }

    /// Whether the peer was previously seen speaking v3.
    pub const fn seen_v3(&self) -> bool {
        self.min_proto_seen >= 3
    }

    /// Records a completed handshake (ratchets up to `3`, never back down).
    pub fn record_success(&mut self, v: ProtoVersion) {
        if v == ProtoVersion::V3 {
            self.min_proto_seen = 3;
        }
    }
}

/// Local handshake policy.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HandshakePolicy {
    /// Highest version we are willing to speak (`3` for v3 builds, `2` to emulate legacy).
    pub v_max: u8,
    /// User-toggled "allow downgrade" override.
    pub allow_downgrade: bool,
}

impl Default for HandshakePolicy {
    fn default() -> Self {
        Self {
            v_max: 3,
            allow_downgrade: false,
        }
    }
}

/// Outcome of version negotiation.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Negotiated {
    pub version: ProtoVersion,
    /// Peer capability word (`0` semantics for a v2 peer are left to the caller: `None`).
    pub peer_caps: Option<u64>,
    /// Peer x25519 static key (present iff `version == V3`).
    pub peer_noise_pub: Option<[u8; 32]>,
}

fn finish(
    selected: u8,
    peer_caps: Option<u64>,
    peer_noise: Option<[u8; 32]>,
    policy: &HandshakePolicy,
    memory: &PeerVersionMemory,
) -> NetResult<Negotiated> {
    match selected {
        3 => {
            let np = peer_noise.ok_or(NetError::MissingNoisePub)?;
            Ok(Negotiated {
                version: ProtoVersion::V3,
                peer_caps,
                peer_noise_pub: Some(np),
            })
        }
        2 => {
            if memory.seen_v3() && !policy.allow_downgrade {
                return Err(NetError::DowngradeBlocked);
            }
            Ok(Negotiated {
                version: ProtoVersion::V2,
                peer_caps: None,
                peer_noise_pub: None,
            })
        }
        other => Err(NetError::UnsupportedVersion(other)),
    }
}

/// Responder-side negotiation: `min(client.vMax, local.v_max)`; v3 needs a valid `noisePub`.
pub fn negotiate_as_responder(
    client: &ClientHello,
    policy: &HandshakePolicy,
    memory: &PeerVersionMemory,
) -> NetResult<Negotiated> {
    if client.v != 2 {
        return Err(NetError::UnsupportedVersion(client.v));
    }
    let selected = client.effective_v_max().min(policy.v_max).max(2);
    finish(
        selected,
        client.caps_bits(),
        client.noise_pub_bytes(),
        policy,
        memory,
    )
}

/// Initiator-side negotiation from the `server_hello` answer to a hello that offered
/// `offered_v_max`.
pub fn negotiate_as_initiator(
    offered_v_max: u8,
    server: &ServerHello,
    policy: &HandshakePolicy,
    memory: &PeerVersionMemory,
) -> NetResult<Negotiated> {
    if !server.ok {
        return Err(NetError::PeerRejected(
            server.error.clone().unwrap_or_default(),
        ));
    }
    let selected = server.effective_selected();
    if selected > offered_v_max.min(policy.v_max).max(2) {
        return Err(NetError::UnsupportedVersion(selected));
    }
    finish(
        selected,
        server.caps_bits(),
        server.noise_pub_bytes(),
        policy,
        memory,
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::framer::TcpStreamFramer;
    use midisplay_crypto::compute_handshake_prologue;

    const G2_CLIENT: &str = "{\"type\":\"client_hello\",\"v\":2,\"channel\":\"control\",\"hostId\":\"3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58\",\"hostName\":\"MacBook-Pro\",\"os\":\"macos\",\"clientTsMs\":1766169667000,\"vMax\":3,\"caps\":\"0x000000000000FFFF\",\"noisePub\":\"AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA=\"}";
    const G2_SERVER: &str = "{\"type\":\"server_hello\",\"v\":2,\"ok\":true,\"vSelected\":3,\"hostId\":\"a91c07d4-22be-4f6a-8d35-70e1b4c9f263\",\"hostName\":\"DESKTOP-WIN\",\"os\":\"windows\",\"clientTsEchoMs\":1766169667000,\"serverTsMs\":1766169667004,\"caps\":\"0x000000000000FFFF\",\"noisePub\":\"QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVpbXF1eX2A=\"}";

    fn hex(b: &[u8]) -> String {
        b.iter().map(|x| format!("{x:02x}")).collect()
    }

    #[test]
    fn golden_g2_frames_round_trip_byte_exact_with_golden_prologue() {
        let ch = ClientHello::from_json(G2_CLIENT.as_bytes()).unwrap();
        let sh = ServerHello::from_json(G2_SERVER.as_bytes()).unwrap();
        let cf = ch.encode_frame().unwrap();
        let sf = sh.encode_frame().unwrap();
        assert_eq!(&cf[..8], &[0x4d, 0x44, 0x48, 0x32, 0, 0, 0x01, 0x01]);
        assert_eq!(&sf[..8], &[0x4d, 0x44, 0x48, 0x32, 0, 0, 0x01, 0x1d]);
        assert_eq!(cf.len(), 265);
        assert_eq!(sf.len(), 293);
        assert_eq!(&cf[8..], G2_CLIENT.as_bytes());
        assert_eq!(&sf[8..], G2_SERVER.as_bytes());
        let prologue = compute_handshake_prologue(&cf, &sf);
        assert_eq!(
            hex(&prologue),
            "88e5092b9a6cf82bf3b3cbae78bb819383db96f1bdfb25b27a2f3135fe9c3f71"
        );
    }

    #[test]
    fn builder_reproduces_golden_client_hello() {
        let np: Vec<u8> = (1u8..=32).collect();
        let ch = ClientHello::v2(
            "control",
            "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58",
            "MacBook-Pro",
            "macos",
            1_766_169_667_000,
        )
        .with_v3(0xFFFF, np.as_slice().try_into().unwrap());
        assert_eq!(String::from_utf8(to_json(&ch).unwrap()).unwrap(), G2_CLIENT);
    }

    #[test]
    fn frame_split_is_exact_and_leaves_sticky_bytes() {
        let mut buf = encode_mdh2_frame(b"{\"a\":1}").unwrap();
        let hello_len = buf.len();
        buf.extend_from_slice(&[0xAA, 0xBB, 0xCC]);
        let (json, total) = split_mdh2_frame(&buf).unwrap().unwrap();
        assert_eq!(json, b"{\"a\":1}");
        assert_eq!(total, hello_len);
        // partial header / partial body => need more
        assert!(split_mdh2_frame(&buf[..5]).unwrap().is_none());
        assert!(split_mdh2_frame(&buf[..hello_len - 1]).unwrap().is_none());
        assert!(split_mdh2_frame(&[]).unwrap().is_none());
        // bad magic detected early, even with < 8 bytes
        assert!(matches!(
            split_mdh2_frame(b"MDX"),
            Err(NetError::InvalidMagic(_))
        ));
    }

    #[test]
    fn frame_limits() {
        assert!(encode_mdh2_frame(&[]).is_err());
        assert!(encode_mdh2_frame(&vec![b' '; MDH2_MAX_JSON_BYTES]).is_ok());
        assert!(encode_mdh2_frame(&vec![b' '; MDH2_MAX_JSON_BYTES + 1]).is_err());
        let mut hdr = Vec::from(*b"MDH2");
        hdr.extend_from_slice(&16_385u32.to_be_bytes());
        assert_eq!(
            parse_mdh2_header(&hdr),
            Err(NetError::InvalidLength(16_385))
        );
        let mut hdr0 = Vec::from(*b"MDH2");
        hdr0.extend_from_slice(&0u32.to_be_bytes());
        assert!(parse_mdh2_header(&hdr0).is_err());
    }

    fn v3_client() -> ClientHello {
        ClientHello::v2("control", "h1", "n", "macos", 1).with_v3(0xFF, &[7u8; 32])
    }

    #[test]
    fn v3_to_v3_negotiates_noise() {
        let n = negotiate_as_responder(
            &v3_client(),
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(n.version, ProtoVersion::V3);
        assert_eq!(n.peer_noise_pub, Some([7u8; 32]));
        assert_eq!(n.peer_caps, Some(0xFF));

        let sh = ServerHello::accepted(&n, "h2", "srv", "Windows", 1, 2, 0xF0, &[9u8; 32]);
        assert_eq!(sh.v, 2);
        assert_eq!(sh.v_selected, Some(3));
        let i = negotiate_as_initiator(
            3,
            &sh,
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(i.version, ProtoVersion::V3);
        assert_eq!(i.peer_noise_pub, Some([9u8; 32]));
        assert_eq!(i.peer_caps, Some(0xF0));
    }

    #[test]
    fn v3_responder_with_v2_client_falls_back() {
        let ch = ClientHello::v2("control", "h1", "n", "windows", 1);
        let n = negotiate_as_responder(&ch, &HandshakePolicy::default(), &PeerVersionMemory::new())
            .unwrap();
        assert_eq!(n.version, ProtoVersion::V2);
        assert!(n.peer_caps.is_none() && n.peer_noise_pub.is_none());
        let sh = ServerHello::accepted(&n, "h2", "srv", "macos", 1, 2, 0xF0, &[9u8; 32]);
        assert!(sh.v_selected.is_none() && sh.caps.is_none() && sh.noise_pub.is_none());
        let json = String::from_utf8(to_json(&sh).unwrap()).unwrap();
        assert!(!json.contains("vSelected") && !json.contains("noisePub"));
    }

    #[test]
    fn v3_initiator_with_v2_server_falls_back_and_v2_local_forces_v2() {
        let sh = ServerHello::from_json(
            br#"{"type":"server_hello","v":2,"ok":true,"hostId":"x","hostName":"y","os":"macos"}"#,
        )
        .unwrap();
        let i = negotiate_as_initiator(
            3,
            &sh,
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(i.version, ProtoVersion::V2);

        let forced = HandshakePolicy {
            v_max: 2,
            allow_downgrade: false,
        };
        let n = negotiate_as_responder(&v3_client(), &forced, &PeerVersionMemory::new()).unwrap();
        assert_eq!(n.version, ProtoVersion::V2);
    }

    #[test]
    fn min_proto_seen_3_blocks_downgrade_unless_allowed() {
        let mut mem = PeerVersionMemory::new();
        mem.record_success(ProtoVersion::V3);
        assert_eq!(mem.min_proto_seen, 3);
        mem.record_success(ProtoVersion::V2);
        assert_eq!(mem.min_proto_seen, 3, "never ratchets down");

        let v2_client = ClientHello::v2("control", "h1", "n", "windows", 1);
        assert_eq!(
            negotiate_as_responder(&v2_client, &HandshakePolicy::default(), &mem),
            Err(NetError::DowngradeBlocked)
        );
        let v2_server =
            ServerHello::from_json(br#"{"type":"server_hello","v":2,"ok":true,"hostId":"x"}"#)
                .unwrap();
        assert_eq!(
            negotiate_as_initiator(3, &v2_server, &HandshakePolicy::default(), &mem),
            Err(NetError::DowngradeBlocked)
        );
        // v3 still fine, explicit allow works
        assert!(negotiate_as_responder(&v3_client(), &HandshakePolicy::default(), &mem).is_ok());
        let allow = HandshakePolicy {
            v_max: 3,
            allow_downgrade: true,
        };
        assert_eq!(
            negotiate_as_responder(&v2_client, &allow, &mem)
                .unwrap()
                .version,
            ProtoVersion::V2
        );
        // a v2-only *local* build also trips the guard for a v3-capable client
        let local_v2 = HandshakePolicy {
            v_max: 2,
            allow_downgrade: false,
        };
        assert_eq!(
            negotiate_as_responder(&v3_client(), &local_v2, &mem),
            Err(NetError::DowngradeBlocked)
        );
    }

    #[test]
    fn v3_requires_valid_noise_pub_and_rejections_surface() {
        let mut ch = v3_client();
        ch.noise_pub = Some("not base64!!".into());
        assert_eq!(
            negotiate_as_responder(&ch, &HandshakePolicy::default(), &PeerVersionMemory::new()),
            Err(NetError::MissingNoisePub)
        );
        ch.noise_pub = Some(B64.encode([1u8; 16]));
        assert_eq!(
            negotiate_as_responder(&ch, &HandshakePolicy::default(), &PeerVersionMemory::new()),
            Err(NetError::MissingNoisePub)
        );
        let rej = ServerHello::rejected("untrusted");
        assert_eq!(
            negotiate_as_initiator(
                3,
                &rej,
                &HandshakePolicy::default(),
                &PeerVersionMemory::new()
            ),
            Err(NetError::PeerRejected("untrusted".into()))
        );
        // server selects a version we never offered
        let mut sh = ServerHello::rejected("x");
        sh.ok = true;
        sh.v_selected = Some(3);
        sh.noise_pub = Some(B64.encode([1u8; 32]));
        assert_eq!(
            negotiate_as_initiator(
                2,
                &sh,
                &HandshakePolicy::default(),
                &PeerVersionMemory::new()
            ),
            Err(NetError::UnsupportedVersion(3))
        );
        let mut bad_v = v3_client();
        bad_v.v = 9;
        assert_eq!(
            negotiate_as_responder(
                &bad_v,
                &HandshakePolicy::default(),
                &PeerVersionMemory::new()
            ),
            Err(NetError::UnsupportedVersion(9))
        );
    }

    #[test]
    fn resume_ticket_round_trips_and_hello_type_checked() {
        let ch = v3_client().with_resume(&[1, 2, 3, 4]);
        let frame = ch.encode_frame().unwrap();
        let mut f = TcpStreamFramer::new();
        f.push(&frame);
        let hello = f.next_handshake_frame().unwrap().unwrap();
        let back = ClientHello::from_json(&hello.json).unwrap();
        assert_eq!(back.resume_bytes(), Some(vec![1, 2, 3, 4]));
        assert!(ServerHello::from_json(&hello.json).is_err());
        assert!(ClientHello::from_json(br#"{"type":"nope","v":2}"#).is_err());
    }

    #[test]
    fn hex_helper_sanity() {
        assert_eq!(hex(&[0, 0xff]), "00ff");
    }
}
