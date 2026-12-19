//! Unified error type for the `midisplay-net` crate.

use core::fmt;
use midisplay_crypto::CryptoError;

/// Errors produced by the M1 transport codecs, framers and negotiators.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum NetError {
    /// A wire magic did not match the expected 4 bytes.
    InvalidMagic([u8; 4]),
    /// A length field or datagram size is outside of the protocol limits.
    InvalidLength(usize),
    /// A JSON body failed to parse or violated schema invariants.
    InvalidJson(String),
    /// A datagram is shorter than the minimum size of its protocol.
    Truncated { expected: usize, actual: usize },
    /// Wire structure error reported by `midisplay-proto` / `midisplay-clock`.
    Wire(String),
    /// Cryptographic failure (AEAD / HMAC / ticket).
    Crypto(CryptoError),
    /// An `EARLY` (0-RTT) frame carried a message type that is not idempotent.
    EarlyForbidden(u8),
    /// An `EARLY` flagged frame arrived after the first non-`EARLY` frame.
    EarlyAfterEstablished,
    /// A frame carried reserved flag bits or an otherwise invalid header.
    InvalidFrameHeader,
    /// The peer previously negotiated v3 but now only speaks v2 (`min_proto_seen == 3`).
    DowngradeBlocked,
    /// Peer selected a protocol version that we never offered or cannot speak.
    UnsupportedVersion(u8),
    /// v3 was negotiated but the mandatory `noisePub` field is missing / malformed.
    MissingNoisePub,
    /// The framer was poisoned by an earlier fatal error and must be dropped.
    FramerClosed,
    /// The framer is not in the stage required by the requested operation.
    WrongStage,
    /// A media datagram was dropped by a protocol rule (e.g. `MDA2` with `E = 0`).
    MediaDropped(&'static str),
    /// Peer rejected the handshake (`server_hello.ok == false`).
    PeerRejected(String),
}

impl fmt::Display for NetError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidMagic(m) => write!(f, "invalid magic {m:02x?}"),
            Self::InvalidLength(n) => write!(f, "invalid length {n}"),
            Self::InvalidJson(s) => write!(f, "invalid json: {s}"),
            Self::Truncated { expected, actual } => {
                write!(f, "truncated: need {expected}, got {actual}")
            }
            Self::Wire(s) => write!(f, "wire error: {s}"),
            Self::Crypto(e) => write!(f, "crypto error: {e}"),
            Self::EarlyForbidden(t) => write!(f, "msg type 0x{t:02x} forbidden in EARLY data"),
            Self::EarlyAfterEstablished => f.write_str("EARLY frame after established session"),
            Self::InvalidFrameHeader => f.write_str("invalid frame header"),
            Self::DowngradeBlocked => f.write_str("protocol downgrade blocked (min_proto_seen=3)"),
            Self::UnsupportedVersion(v) => write!(f, "unsupported protocol version {v}"),
            Self::MissingNoisePub => f.write_str("v3 negotiated without valid noisePub"),
            Self::FramerClosed => f.write_str("framer closed after fatal error"),
            Self::WrongStage => f.write_str("framer in wrong stage"),
            Self::MediaDropped(why) => write!(f, "media datagram dropped: {why}"),
            Self::PeerRejected(s) => write!(f, "peer rejected handshake: {s}"),
        }
    }
}

impl std::error::Error for NetError {}

impl From<CryptoError> for NetError {
    fn from(e: CryptoError) -> Self {
        Self::Crypto(e)
    }
}

impl From<midisplay_clock::WireError> for NetError {
    fn from(e: midisplay_clock::WireError) -> Self {
        Self::Wire(e.to_string())
    }
}

impl From<midisplay_proto::ProtoError> for NetError {
    fn from(e: midisplay_proto::ProtoError) -> Self {
        Self::Wire(e.to_string())
    }
}

impl From<NetError> for std::io::Error {
    fn from(e: NetError) -> Self {
        std::io::Error::new(std::io::ErrorKind::InvalidData, e)
    }
}

/// Convenience alias.
pub type NetResult<T> = Result<T, NetError>;
