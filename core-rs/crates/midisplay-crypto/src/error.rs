//! Unified error type for the `midisplay-crypto` crate.

use core::fmt;

/// Errors produced by the v3 cryptographic and trust primitives.
///
/// Variants never carry key material.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CryptoError {
    /// AEAD / MAC verification failed (tampered header, tag, payload or wrong key).
    AuthFail,
    /// The directional key exhausted its counter (`>= 2^31`) or byte (`>= 2^40`) budget and must be
    /// rotated via `0x38 SessionRekey` before further use.
    RekeyRequired,
    /// Anti-replay window rejected the sequence number (duplicate or too old).
    ReplayRejected,
    /// A TCP `MDF3` frame arrived with a sequence number different from the expected counter.
    SeqGap { expected: u64, got: u32 },
    /// The supplied buffer is shorter than the minimum frame size.
    FrameTooShort,
    /// The frame or payload exceeds the protocol maximum.
    FrameTooLarge,
    /// The output buffer cannot hold the sealed frame.
    BufferTooSmall,
    /// A header field is structurally invalid (magic, version, reserved bits, length mismatch).
    InvalidHeader,
    /// Key material has the wrong length or is otherwise unusable.
    InvalidKeyMaterial,
    /// A digital signature failed to verify or is malformed.
    InvalidSignature,
    /// A `NCD1` capability descriptor is malformed.
    MalformedDescriptor,
    /// Error reported by the Noise implementation (`snow`).
    Noise(String),
    /// The Noise handshake is not finished yet / finished too early for the requested operation.
    HandshakeState,
    /// OS randomness is unavailable.
    RandomFailure,
    /// Session ticket blob is malformed or failed authentication.
    MalformedTicket,
    /// Session ticket is past its expiry.
    TicketExpired,
    /// Session ticket was already redeemed (single use).
    TicketAlreadyRedeemed,
    /// The anti-replay ticket cache is saturated with unexpired entries.
    TicketCacheFull,
    /// The message type is not allowed in `EARLY` (0-RTT) data.
    EarlyMsgForbidden(u8),
}

impl fmt::Display for CryptoError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::AuthFail => f.write_str("authentication failed"),
            Self::RekeyRequired => f.write_str("session key exhausted; rekey required"),
            Self::ReplayRejected => f.write_str("replayed or stale sequence number"),
            Self::SeqGap { expected, got } => {
                write!(f, "sequence gap: expected low32 of {expected}, got {got}")
            }
            Self::FrameTooShort => f.write_str("frame too short"),
            Self::FrameTooLarge => f.write_str("frame too large"),
            Self::BufferTooSmall => f.write_str("output buffer too small"),
            Self::InvalidHeader => f.write_str("invalid frame header"),
            Self::InvalidKeyMaterial => f.write_str("invalid key material"),
            Self::InvalidSignature => f.write_str("invalid signature"),
            Self::MalformedDescriptor => f.write_str("malformed capability descriptor"),
            Self::Noise(msg) => write!(f, "noise error: {msg}"),
            Self::HandshakeState => f.write_str("invalid noise handshake state"),
            Self::RandomFailure => f.write_str("secure randomness unavailable"),
            Self::MalformedTicket => f.write_str("malformed session ticket"),
            Self::TicketExpired => f.write_str("session ticket expired"),
            Self::TicketAlreadyRedeemed => f.write_str("session ticket already redeemed"),
            Self::TicketCacheFull => f.write_str("ticket replay cache full"),
            Self::EarlyMsgForbidden(t) => {
                write!(f, "message type 0x{t:02x} is forbidden in EARLY data")
            }
        }
    }
}

impl std::error::Error for CryptoError {}

impl From<snow::Error> for CryptoError {
    fn from(err: snow::Error) -> Self {
        Self::Noise(err.to_string())
    }
}

/// Convenience alias.
pub type Result<T> = core::result::Result<T, CryptoError>;
