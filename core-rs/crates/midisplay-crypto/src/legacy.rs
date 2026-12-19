//! v2 legacy media authentication: `MDA1` (audio UDP) and `MDC1` (clock probes).
//!
//! `AuthTag64 = HMAC-SHA256(session_key, header_prefix || payload)[0..8]`, byte-identical to the
//! Swift `AudioMediaWireCodec.computeAuthTag64` and the Windows `AudioMixer::EncodeUdpFrame`.
//! For `MDA1` the authenticated prefix is `Header[0..24]`.

use hmac::{Hmac, Mac};
use sha2::Sha256;
use subtle::ConstantTimeEq;

use crate::error::{CryptoError, Result};

type HmacSha256 = Hmac<Sha256>;

/// `MDA1` authenticated header prefix length.
pub const MDA1_PREFIX_LEN: usize = 24;
/// `MDA1` full header length (24 B prefix + 8 B `AuthTag64`).
pub const MDA1_HEADER_LEN: usize = 32;
/// Truncated tag length.
pub const TAG64_LEN: usize = 8;

/// Computes `HMAC-SHA256(key, header_prefix || payload)[0..8]`.
pub fn compute_hmac_sha256_tag64(key: &[u8], header_prefix: &[u8], payload: &[u8]) -> [u8; 8] {
    // HMAC accepts keys of any length.
    let mut mac = HmacSha256::new_from_slice(key).expect("HMAC accepts any key length");
    mac.update(header_prefix);
    if !payload.is_empty() {
        mac.update(payload);
    }
    let full = mac.finalize().into_bytes();
    let mut tag = [0u8; TAG64_LEN];
    tag.copy_from_slice(&full[..TAG64_LEN]);
    tag
}

/// Constant-time verification of a truncated HMAC-SHA256 tag.
pub fn verify_hmac_sha256_tag64(
    key: &[u8],
    header_prefix: &[u8],
    payload: &[u8],
    tag: &[u8; 8],
) -> bool {
    let expected = compute_hmac_sha256_tag64(key, header_prefix, payload);
    expected.ct_eq(tag).into()
}

/// Verifies a complete `prefix || tag64 || payload` legacy datagram (`MDA1`: `prefix_len = 24`).
/// Returns the payload slice on success.
pub fn verify_legacy_frame<'a>(key: &[u8], frame: &'a [u8], prefix_len: usize) -> Result<&'a [u8]> {
    let payload_start = prefix_len + TAG64_LEN;
    if frame.len() < payload_start {
        return Err(CryptoError::FrameTooShort);
    }
    let mut tag = [0u8; TAG64_LEN];
    tag.copy_from_slice(&frame[prefix_len..payload_start]);
    let payload = &frame[payload_start..];
    if verify_hmac_sha256_tag64(key, &frame[..prefix_len], payload, &tag) {
        Ok(payload)
    } else {
        Err(CryptoError::AuthFail)
    }
}

/// Builds a complete legacy datagram `prefix || tag64 || payload`.
pub fn seal_legacy_frame(key: &[u8], header_prefix: &[u8], payload: &[u8]) -> Vec<u8> {
    let tag = compute_hmac_sha256_tag64(key, header_prefix, payload);
    let mut out = Vec::with_capacity(header_prefix.len() + TAG64_LEN + payload.len());
    out.extend_from_slice(header_prefix);
    out.extend_from_slice(&tag);
    out.extend_from_slice(payload);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(s: &str) -> Vec<u8> {
        (0..s.len() / 2)
            .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
            .collect()
    }

    const KEY: &str = "00112233445566778899aabbccddeeff";
    // Shared Swift (`AudioMediaWireAndDspTests`) / C++ (`AudioMixerTests`) MDA1 golden vectors.
    const MDA1_V1: &str =
        "4d44413148010004123456780000002a0000018e1a2b3c4dfd074225df6fd9da0000ff7f00803930c7cfe80318fc2a00";
    const MDA1_V2: &str = "4d444131640201e089abcdef000003e90000000005f5e1008cd3a202b275d38e";

    #[test]
    fn mda1_golden_vector_1_matches_swift_and_cpp() {
        let key = hex(KEY);
        let wire = hex(MDA1_V1);
        assert_eq!(wire.len(), 48);
        let tag = compute_hmac_sha256_tag64(&key, &wire[..24], &wire[32..]);
        assert_eq!(tag, [0xFD, 0x07, 0x42, 0x25, 0xDF, 0x6F, 0xD9, 0xDA]);
        assert_eq!(
            verify_legacy_frame(&key, &wire, MDA1_PREFIX_LEN).unwrap(),
            &wire[32..]
        );
        assert_eq!(seal_legacy_frame(&key, &wire[..24], &wire[32..]), wire);
    }

    #[test]
    fn mda1_golden_vector_2_dtx_heartbeat() {
        let key = hex(KEY);
        let wire = hex(MDA1_V2);
        assert_eq!(wire.len(), 32);
        let tag = compute_hmac_sha256_tag64(&key, &wire[..24], &[]);
        assert_eq!(u64::from_be_bytes(tag), 0x8CD3_A202_B275_D38E);
        assert!(verify_legacy_frame(&key, &wire, MDA1_PREFIX_LEN)
            .unwrap()
            .is_empty());
    }

    #[test]
    fn tampering_and_wrong_key_rejected() {
        let key = hex(KEY);
        let wire = hex(MDA1_V1);
        for idx in [4usize, 24, 35, 47] {
            let mut bad = wire.clone();
            bad[idx] ^= 1;
            assert_eq!(
                verify_legacy_frame(&key, &bad, MDA1_PREFIX_LEN).unwrap_err(),
                CryptoError::AuthFail
            );
        }
        assert_eq!(
            verify_legacy_frame(&[0u8; 16], &wire, MDA1_PREFIX_LEN).unwrap_err(),
            CryptoError::AuthFail
        );
        assert_eq!(
            verify_legacy_frame(&key, &wire[..20], MDA1_PREFIX_LEN).unwrap_err(),
            CryptoError::FrameTooShort
        );
    }

    #[test]
    fn mdc1_style_probe_uses_same_primitive() {
        // MDC1 probes authenticate `header_prefix || payload` with the same truncated HMAC.
        let key = hex(KEY);
        let prefix = b"MDC1\x01\x00\x00\x00";
        let payload = [0xABu8; 24];
        let tag = compute_hmac_sha256_tag64(&key, prefix, &payload);
        assert!(verify_hmac_sha256_tag64(&key, prefix, &payload, &tag));
        let mut flipped = tag;
        flipped[7] ^= 1;
        assert!(!verify_hmac_sha256_tag64(&key, prefix, &payload, &flipped));
    }
}
