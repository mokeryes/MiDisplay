//! `NCD1` — 24-byte big-endian `NodeCapabilityDescriptor` exchanged inside Noise payloads
//! (spec §3.2.2).

use crate::error::{CryptoError, Result};
use crate::CipherSuiteId;

/// `hw_flags` bit0: AES-NI / ARMv8 Crypto available.
pub const HW_AES: u8 = 0x01;
/// `hw_flags` bit1: a Tier 0/1 wired NIC is present.
pub const HW_WIRED_PRESENT: u8 = 0x02;
/// `hw_flags` bit2: running on AC power.
pub const ON_AC_POWER: u8 = 0x04;

/// Encoded length of an `NCD1` descriptor.
pub const NCD1_LEN: usize = 24;

/// Decoded `NCD1` descriptor.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct NodeCapabilityDescriptor {
    pub os: u8,
    pub form: u8,
    pub clock_tier: u8,
    pub boot_class: u8,
    pub proto_min: u8,
    pub proto_max: u8,
    pub kvm_sym_ver: u8,
    pub caps: u64,
    pub host_short_id: u32,
    pub audio_ep_cnt: u8,
    pub hw_flags: u8,
}

impl NodeCapabilityDescriptor {
    /// Descriptor version byte (`ver = 1`).
    pub const VERSION: u8 = 1;

    /// Encodes to the 24-byte wire form (reserved bytes are written as zero).
    pub fn encode(&self) -> [u8; NCD1_LEN] {
        let mut out = [0u8; NCD1_LEN];
        out[0] = Self::VERSION;
        out[1] = self.os;
        out[2] = self.form;
        out[3] = self.clock_tier;
        out[4] = self.boot_class;
        out[5] = self.proto_min;
        out[6] = self.proto_max;
        out[7] = self.kvm_sym_ver;
        out[8..16].copy_from_slice(&self.caps.to_be_bytes());
        out[16..20].copy_from_slice(&self.host_short_id.to_be_bytes());
        out[20] = self.audio_ep_cnt;
        out[21] = self.hw_flags;
        out
    }

    /// Decodes a 24-byte descriptor. Unknown capability bits and reserved bytes are tolerated.
    pub fn decode(bytes: &[u8]) -> Result<Self> {
        if bytes.len() != NCD1_LEN || bytes[0] != Self::VERSION {
            return Err(CryptoError::MalformedDescriptor);
        }
        let mut caps = [0u8; 8];
        caps.copy_from_slice(&bytes[8..16]);
        let mut short = [0u8; 4];
        short.copy_from_slice(&bytes[16..20]);
        Ok(Self {
            os: bytes[1],
            form: bytes[2],
            clock_tier: bytes[3],
            boot_class: bytes[4],
            proto_min: bytes[5],
            proto_max: bytes[6],
            kvm_sym_ver: bytes[7],
            caps: u64::from_be_bytes(caps),
            host_short_id: u32::from_be_bytes(short),
            audio_ep_cnt: bytes[20],
            hw_flags: bytes[21],
        })
    }

    /// Whether this node advertises hardware AES.
    pub const fn has_hw_aes(&self) -> bool {
        self.hw_flags & HW_AES != 0
    }
}

/// Negotiates the data-plane suite (spec R6): AES-256-GCM only if **both** peers advertise
/// `HW_AES`; otherwise ChaCha20-Poly1305. A missing descriptor (legacy peer) selects ChaCha20.
pub fn negotiate_cipher_suite(
    local: Option<&NodeCapabilityDescriptor>,
    remote: Option<&NodeCapabilityDescriptor>,
) -> CipherSuiteId {
    match (local, remote) {
        (Some(l), Some(r)) if l.has_hw_aes() && r.has_hw_aes() => CipherSuiteId::Aes256Gcm,
        _ => CipherSuiteId::ChaCha20Poly1305,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip_and_layout() {
        let d = NodeCapabilityDescriptor {
            os: 2,
            form: 1,
            clock_tier: 3,
            boot_class: 4,
            proto_min: 2,
            proto_max: 3,
            kvm_sym_ver: 1,
            caps: 0x0102_0304_0506_0708,
            host_short_id: 0x4679_AD09,
            audio_ep_cnt: 5,
            hw_flags: HW_AES | ON_AC_POWER,
        };
        let enc = d.encode();
        assert_eq!(enc.len(), 24);
        assert_eq!(enc[0], 1);
        assert_eq!(&enc[8..16], &[1, 2, 3, 4, 5, 6, 7, 8]);
        assert_eq!(&enc[16..20], &[0x46, 0x79, 0xAD, 0x09]);
        assert_eq!(&enc[22..24], &[0, 0]);
        assert_eq!(NodeCapabilityDescriptor::decode(&enc).unwrap(), d);
    }

    #[test]
    fn rejects_bad_length_or_version() {
        assert!(NodeCapabilityDescriptor::decode(&[0u8; 23]).is_err());
        let mut enc = NodeCapabilityDescriptor::default().encode();
        enc[0] = 2;
        assert!(NodeCapabilityDescriptor::decode(&enc).is_err());
    }

    #[test]
    fn suite_negotiation_requires_both_hw_aes() {
        let aes = NodeCapabilityDescriptor {
            hw_flags: HW_AES,
            ..Default::default()
        };
        let soft = NodeCapabilityDescriptor::default();
        assert_eq!(
            negotiate_cipher_suite(Some(&aes), Some(&aes)),
            CipherSuiteId::Aes256Gcm
        );
        assert_eq!(
            negotiate_cipher_suite(Some(&aes), Some(&soft)),
            CipherSuiteId::ChaCha20Poly1305
        );
        assert_eq!(
            negotiate_cipher_suite(Some(&aes), None),
            CipherSuiteId::ChaCha20Poly1305
        );
    }
}
