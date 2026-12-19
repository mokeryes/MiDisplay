//! Strongly typed host identities and Phase 5 actor/agent models.

use core::fmt;
use core::num::NonZeroU32;
use serde::{Deserialize, Serialize};

/// Protocol parsing and validation errors.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ProtoError {
    /// Host ID is not a valid 36-character lowercase UUID (`8-4-4-4-12`).
    InvalidHostId,
    /// Invalid monitor lease host token.
    InvalidLeaseHostId,
    /// Wire buffer is shorter than the required header length.
    BufferTooShort { expected: usize, actual: usize },
    /// Unexpected 4-byte wire magic.
    InvalidMagic([u8; 4]),
    /// Wire length exceeds protocol limits.
    FrameTooLarge(u32),
    /// Unsupported protocol version in wire header.
    UnsupportedVersion(u8),
}

impl fmt::Display for ProtoError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidHostId => write!(f, "invalid 36-char lowercase UUID host id"),
            Self::InvalidLeaseHostId => write!(f, "invalid monitor lease host token"),
            Self::BufferTooShort { expected, actual } => {
                write!(f, "wire buffer too short: need {expected}, got {actual}")
            }
            Self::InvalidMagic(m) => write!(f, "invalid wire magic: {m:02x?}"),
            Self::FrameTooLarge(n) => write!(f, "wire frame length {n} exceeds limit"),
            Self::UnsupportedVersion(v) => write!(f, "unsupported wire version {v}"),
        }
    }
}

impl std::error::Error for ProtoError {}

/// Validated 36-character lowercase UUID host identifier (RUST_CORE_SPEC §3.1.1).
///
/// Intentionally does not implement `From<String>` to prevent accidental mixing
/// with `MonitorLeaseHostId`.
#[derive(Clone, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(try_from = "String", into = "String")]
pub struct HostId(String);

/// Alias matching RUST_CORE_SPEC naming.
pub type PeerHostId = HostId;

impl HostId {
    /// Validates and parses a 36-character lowercase UUID (`xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`).
    pub fn parse(raw: &str) -> Result<Self, ProtoError> {
        let bytes = raw.as_bytes();
        if bytes.len() != 36 {
            return Err(ProtoError::InvalidHostId);
        }
        for (idx, &b) in bytes.iter().enumerate() {
            let is_hyphen_pos = matches!(idx, 8 | 13 | 18 | 23);
            if is_hyphen_pos {
                if b != b'-' {
                    return Err(ProtoError::InvalidHostId);
                }
            } else if !matches!(b, b'0'..=b'9' | b'a'..=b'f') {
                return Err(ProtoError::InvalidHostId);
            }
        }
        Ok(Self(raw.to_owned()))
    }

    /// Returns the canonical 36-character lowercase UUID string slice.
    #[inline]
    pub fn as_str(&self) -> &str {
        &self.0
    }

    /// Deterministically derives `HostShortId` via FNV-1a-32 over the 36 ASCII bytes.
    pub fn short_id(&self) -> HostShortId {
        HostShortId::from_fnv1a(self.0.as_bytes(), None)
    }

    /// Deterministically derives a salted `HostShortId` for v3 collision resolution.
    pub fn short_id_salted(&self, salt: u8) -> HostShortId {
        HostShortId::from_fnv1a(self.0.as_bytes(), Some(salt))
    }

    /// Deterministically synthesizes the BLE/ADB `MonitorLeaseHostId` (`PEER_...`, length 9..=16).
    pub fn to_synthetic_lease_id(&self) -> MonitorLeaseHostId {
        let mut alnum = String::with_capacity(11);
        for ch in self.0.chars() {
            if ch.is_ascii_alphanumeric() {
                alnum.push(ch.to_ascii_uppercase());
                if alnum.len() == 11 {
                    break;
                }
            }
        }
        let token = if alnum.is_empty() {
            "PEER_LINK".to_owned()
        } else {
            while alnum.len() < 4 {
                alnum.push('0');
            }
            format!("PEER_{alnum}")
        };
        MonitorLeaseHostId(token)
    }
}

impl fmt::Debug for HostId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_tuple("HostId").field(&self.0).finish()
    }
}

impl fmt::Display for HostId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

impl TryFrom<String> for HostId {
    type Error = ProtoError;

    fn try_from(value: String) -> Result<Self, Self::Error> {
        Self::parse(&value)
    }
}

impl From<HostId> for String {
    fn from(value: HostId) -> Self {
        value.0
    }
}

/// Non-zero 32-bit FNV-1a short host identifier used in `MDA1`/`MDA2`/`MDC1` and `ClockSnapshot`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(transparent)]
pub struct HostShortId(NonZeroU32);

impl HostShortId {
    const FNV_OFFSET_BASIS: u32 = 0x811C_9DC5;
    const FNV_PRIME: u32 = 0x0100_0193;

    /// Constructs from a raw `u32`, returning `None` if zero.
    #[inline]
    pub const fn from_raw(raw: u32) -> Option<Self> {
        match NonZeroU32::new(raw) {
            Some(nz) => Some(Self(nz)),
            None => None,
        }
    }

    /// Computes FNV-1a-32 over `bytes` (and optional trailing `salt`), remapping `0 -> 1`.
    pub fn from_fnv1a(bytes: &[u8], salt: Option<u8>) -> Self {
        let mut h = Self::FNV_OFFSET_BASIS;
        for &b in bytes {
            h ^= u32::from(b);
            h = h.wrapping_mul(Self::FNV_PRIME);
        }
        if let Some(s) = salt {
            h ^= u32::from(s);
            h = h.wrapping_mul(Self::FNV_PRIME);
        }
        let nz = NonZeroU32::new(if h == 0 { 1 } else { h }).unwrap_or(NonZeroU32::MIN);
        Self(nz)
    }

    /// Returns the underlying non-zero `u32`.
    #[inline]
    pub const fn get(self) -> u32 {
        self.0.get()
    }
}

/// Token exclusively used for smart monitor BLE/ADB `PORT_HOST` leases.
#[derive(Clone, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct MonitorLeaseHostId(String);

impl MonitorLeaseHostId {
    /// Parses a local or synthetic lease token (ASCII uppercase alphanumeric + `_`, length 4..=16).
    pub fn parse(raw: &str) -> Result<Self, ProtoError> {
        if !(4..=16).contains(&raw.len()) {
            return Err(ProtoError::InvalidLeaseHostId);
        }
        if !raw
            .bytes()
            .all(|b| matches!(b, b'A'..=b'Z' | b'0'..=b'9' | b'_'))
        {
            return Err(ProtoError::InvalidLeaseHostId);
        }
        Ok(Self(raw.to_owned()))
    }

    #[inline]
    pub fn as_str(&self) -> &str {
        &self.0
    }
}

/// Controlling actor kind (Phase 5 reserved slot; Human always outranks AiAgent).
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
pub enum ActorKind {
    #[default]
    Human = 0,
    AiAgent = 1,
}

impl ActorKind {
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Human),
            1 => Some(Self::AiAgent),
            _ => None,
        }
    }
}

/// Unique actor identity attached to KVM events and leases.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct ActorId {
    pub kind: ActorKind,
    /// `0` for `Human`; non-zero session-scoped identifier for `AiAgent`.
    pub short_id: u64,
    /// UTF-8 truncated short label (e.g. `"Claude Desktop"`).
    pub label: [u8; 32],
}

impl ActorId {
    /// Canonical human actor identity.
    pub const HUMAN: Self = Self {
        kind: ActorKind::Human,
        short_id: 0,
        label: [0u8; 32],
    };

    /// Constructs an AI Agent actor identity with UTF-8 safe truncation to 32 bytes.
    pub fn ai_agent(short_id: u64, label_str: &str) -> Self {
        let mut label = [0u8; 32];
        let mut copy_len = label_str.len().min(31);
        while copy_len > 0 && !label_str.is_char_boundary(copy_len) {
            copy_len -= 1;
        }
        label[..copy_len].copy_from_slice(&label_str.as_bytes()[..copy_len]);
        Self {
            kind: ActorKind::AiAgent,
            short_id,
            label,
        }
    }
}

/// Zero-trust per-device AI Agent authorization level (defaults to `Off`).
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
pub enum AgentAuthLevel {
    #[default]
    Off = 0,
    ObserveOnly = 1,
    Interactive = 2,
}

impl AgentAuthLevel {
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Off),
            1 => Some(Self::ObserveOnly),
            2 => Some(Self::Interactive),
            _ => None,
        }
    }
}

/// Active AI Agent session lifecycle state.
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum AgentSessionState {
    #[default]
    Idle = 0,
    ObserveOnly = 1,
    Active = 2,
    PausedByHuman = 3,
    AwaitingConfirm = 4,
}

impl AgentSessionState {
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Idle),
            1 => Some(Self::ObserveOnly),
            2 => Some(Self::Active),
            3 => Some(Self::PausedByHuman),
            4 => Some(Self::AwaitingConfirm),
            _ => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn host_id_validation_rejects_invalid_formats() {
        assert!(HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").is_ok());
        // Uppercase rejected
        assert_eq!(
            HostId::parse("3F2B8C1E-5A7D-4E90-9B3C-6D1F0A2E4B58"),
            Err(ProtoError::InvalidHostId)
        );
        // Wrong length rejected
        assert_eq!(HostId::parse("short"), Err(ProtoError::InvalidHostId));
        // Missing hyphen rejected
        assert_eq!(
            HostId::parse("3f2b8c1e05a7d-4e90-9b3c-6d1f0a2e4b58"),
            Err(ProtoError::InvalidHostId)
        );
        // Non-hex rejected
        assert_eq!(
            HostId::parse("3f2b8c1g-5a7d-4e90-9b3c-6d1f0a2e4b58"),
            Err(ProtoError::InvalidHostId)
        );
    }

    #[test]
    fn golden_vector_g1_host_short_id() {
        let h1 = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let h2 = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();
        assert_eq!(h1.short_id().get(), 0x4679_AD09);
        assert_eq!(h2.short_id().get(), 0xEBE2_8462);
    }

    #[test]
    fn synthetic_lease_id_format() {
        let h1 = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let lease = h1.to_synthetic_lease_id();
        assert_eq!(lease.as_str(), "PEER_3F2B8C1E5A7");
        assert!((9..=16).contains(&lease.as_str().len()));
    }

    #[test]
    fn human_outranks_ai_agent() {
        assert!(ActorKind::Human < ActorKind::AiAgent);
        assert_eq!(AgentAuthLevel::default(), AgentAuthLevel::Off);
        assert_eq!(AgentSessionState::default(), AgentSessionState::Idle);
    }
}
