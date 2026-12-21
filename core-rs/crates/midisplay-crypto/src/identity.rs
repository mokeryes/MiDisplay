//! Long-term identity, trust anchoring and v2→v3 migration cross-signatures (spec §3.1.3).
//!
//! - `fp = SHA-256("MDv3-fp" || ed25519_pub)[0..16]`
//! - static binding: `Ed25519.sign("MDv3-static" || x25519_pub || host_id_utf8)`
//! - v2 cross-sign: `ECDSA-P256(sk_p256, "MDv3-bind" || ed25519_pub)` (raw 64-byte `r||s`, SHA-256,
//!   65-byte X9.63 public key — identical to `windows/PeerCrypto.cpp` / Swift `PeerCrypto`).

use ed25519_dalek::{Signature as EdSignature, Signer, SigningKey, Verifier, VerifyingKey};
use p256::ecdsa::{
    Signature as P256Signature, SigningKey as P256SigningKey, VerifyingKey as P256VerifyingKey,
};
use rand_core::OsRng;
use sha2::{Digest, Sha256};
use x25519_dalek::{PublicKey as X25519Public, StaticSecret};
use zeroize::Zeroizing;

use crate::error::{CryptoError, Result};

/// Fingerprint domain separator.
pub const FP_DOMAIN: &[u8] = b"MDv3-fp";
/// X25519 static-key binding domain separator.
pub const STATIC_BIND_DOMAIN: &[u8] = b"MDv3-static";
/// v2 P-256 cross-signature domain separator.
pub const P256_BIND_DOMAIN: &[u8] = b"MDv3-bind";

/// 16-byte identity fingerprint.
pub type Fingerprint = [u8; 16];

/// Computes `SHA-256("MDv3-fp" || ed25519_pub)[0..16]`.
pub fn fingerprint_of(ed25519_pub: &[u8; 32]) -> Fingerprint {
    let mut h = Sha256::new();
    h.update(FP_DOMAIN);
    h.update(ed25519_pub);
    let digest = h.finalize();
    let mut fp = [0u8; 16];
    fp.copy_from_slice(&digest[..16]);
    fp
}

/// Formats a fingerprint as 8 groups of 4 lowercase hex digits separated by spaces.
pub fn format_fingerprint(fp: &Fingerprint) -> String {
    let mut out = String::with_capacity(39);
    for (i, pair) in fp.chunks(2).enumerate() {
        if i > 0 {
            out.push(' ');
        }
        out.push_str(&format!("{:02x}{:02x}", pair[0], pair[1]));
    }
    out
}

fn static_binding_message(x25519_pub: &[u8; 32], host_id: &str) -> Vec<u8> {
    let mut msg = Vec::with_capacity(STATIC_BIND_DOMAIN.len() + 32 + host_id.len());
    msg.extend_from_slice(STATIC_BIND_DOMAIN);
    msg.extend_from_slice(x25519_pub);
    msg.extend_from_slice(host_id.as_bytes());
    msg
}

fn p256_bind_message(ed25519_pub: &[u8; 32]) -> Vec<u8> {
    let mut msg = Vec::with_capacity(P256_BIND_DOMAIN.len() + 32);
    msg.extend_from_slice(P256_BIND_DOMAIN);
    msg.extend_from_slice(ed25519_pub);
    msg
}

/// Long-term Ed25519 identity key (the secret is zeroized on drop by `ed25519-dalek`).
pub struct Ed25519Identity {
    signing: SigningKey,
}

impl core::fmt::Debug for Ed25519Identity {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("Ed25519Identity")
            .field("public", &self.public_bytes())
            .field("secret", &"<redacted>")
            .finish()
    }
}

impl Ed25519Identity {
    /// Generates a fresh identity from OS randomness.
    pub fn generate() -> Self {
        Self {
            signing: SigningKey::generate(&mut OsRng),
        }
    }

    /// Restores an identity from its 32-byte secret seed.
    pub fn from_secret_bytes(secret: &[u8]) -> Result<Self> {
        let seed: [u8; 32] = secret
            .try_into()
            .map_err(|_| CryptoError::InvalidKeyMaterial)?;
        let seed = Zeroizing::new(seed);
        Ok(Self {
            signing: SigningKey::from_bytes(&seed),
        })
    }

    /// Serializes the 32-byte secret seed (zeroized when dropped).
    pub fn secret_bytes(&self) -> Zeroizing<[u8; 32]> {
        Zeroizing::new(self.signing.to_bytes())
    }

    /// 32-byte public key.
    pub fn public_bytes(&self) -> [u8; 32] {
        self.signing.verifying_key().to_bytes()
    }

    /// 16-byte fingerprint of the public key.
    pub fn fingerprint(&self) -> Fingerprint {
        fingerprint_of(&self.public_bytes())
    }

    /// Signs arbitrary bytes.
    pub fn sign(&self, message: &[u8]) -> [u8; 64] {
        self.signing.sign(message).to_bytes()
    }

    /// Binds an X25519 static key to this identity and `host_id`.
    pub fn sign_static_binding(&self, x25519_pub: &[u8; 32], host_id: &str) -> [u8; 64] {
        self.sign(&static_binding_message(x25519_pub, host_id))
    }
}

/// Verifies an Ed25519 signature (strict: rejects malleable / small-order encodings).
pub fn verify_ed25519(ed25519_pub: &[u8; 32], message: &[u8], signature: &[u8; 64]) -> Result<()> {
    let vk = VerifyingKey::from_bytes(ed25519_pub).map_err(|_| CryptoError::InvalidKeyMaterial)?;
    let sig = EdSignature::from_bytes(signature);
    vk.verify_strict(message, &sig)
        .map_err(|_| CryptoError::InvalidSignature)
}

/// Verifies `Ed25519.sign("MDv3-static" || x25519_pub || host_id_utf8)`.
pub fn verify_static_binding(
    ed25519_pub: &[u8; 32],
    x25519_pub: &[u8; 32],
    host_id: &str,
    signature: &[u8; 64],
) -> Result<()> {
    verify_ed25519(
        ed25519_pub,
        &static_binding_message(x25519_pub, host_id),
        signature,
    )
}

/// Rotatable X25519 static key used as the Noise static (`s`) key.
pub struct X25519StaticKey {
    secret: StaticSecret,
}

impl core::fmt::Debug for X25519StaticKey {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("X25519StaticKey")
            .field("public", &self.public_bytes())
            .field("secret", &"<redacted>")
            .finish()
    }
}

impl X25519StaticKey {
    /// Generates a fresh key from OS randomness.
    pub fn generate() -> Self {
        Self {
            secret: StaticSecret::random_from_rng(OsRng),
        }
    }

    /// Restores a key from its 32-byte secret.
    pub fn from_secret_bytes(secret: &[u8]) -> Result<Self> {
        let bytes: [u8; 32] = secret
            .try_into()
            .map_err(|_| CryptoError::InvalidKeyMaterial)?;
        let bytes = Zeroizing::new(bytes);
        Ok(Self {
            secret: StaticSecret::from(*bytes),
        })
    }

    /// Serializes the 32-byte secret (zeroized when dropped).
    pub fn secret_bytes(&self) -> Zeroizing<[u8; 32]> {
        Zeroizing::new(self.secret.to_bytes())
    }

    /// 32-byte public key.
    pub fn public_bytes(&self) -> [u8; 32] {
        X25519Public::from(&self.secret).to_bytes()
    }
}

/// v2 ECDSA P-256 identity (only used to cross-sign the new Ed25519 key during migration, and in
/// tests to emulate legacy peers).
pub struct P256LegacyIdentity {
    signing: P256SigningKey,
}

impl core::fmt::Debug for P256LegacyIdentity {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("P256LegacyIdentity")
            .field("secret", &"<redacted>")
            .finish()
    }
}

impl P256LegacyIdentity {
    /// Generates a fresh P-256 key.
    pub fn generate() -> Self {
        Self {
            signing: P256SigningKey::random(&mut OsRng),
        }
    }

    /// Restores a key from the 32-byte big-endian scalar.
    pub fn from_secret_bytes(secret: &[u8]) -> Result<Self> {
        Ok(Self {
            signing: P256SigningKey::from_slice(secret)
                .map_err(|_| CryptoError::InvalidKeyMaterial)?,
        })
    }

    /// 65-byte X9.63 uncompressed public key `0x04 || X || Y`.
    pub fn public_x963(&self) -> [u8; 65] {
        let point = self.signing.verifying_key().to_encoded_point(false);
        let mut out = [0u8; 65];
        out.copy_from_slice(point.as_bytes());
        out
    }

    /// `ECDSA-P256-SHA256(sk, "MDv3-bind" || ed25519_pub)` as raw 64-byte `r || s`.
    pub fn sign_cross_binding(&self, ed25519_pub: &[u8; 32]) -> [u8; 64] {
        let sig: P256Signature = self.signing.sign(&p256_bind_message(ed25519_pub));
        let mut out = [0u8; 64];
        out.copy_from_slice(&sig.to_bytes());
        out
    }
}

/// Verifies the v2→v3 cross signature using the stored 65-byte X9.63 `peerIdPubHex` key.
///
/// High-`S` signatures (as emitted by CNG / Security.framework) are accepted.
pub fn verify_p256_cross_sig(
    p256_pub_x963: &[u8; 65],
    ed25519_pub: &[u8; 32],
    signature_raw64: &[u8; 64],
) -> Result<()> {
    if p256_pub_x963[0] != 0x04 {
        return Err(CryptoError::InvalidKeyMaterial);
    }
    let vk = P256VerifyingKey::from_sec1_bytes(p256_pub_x963)
        .map_err(|_| CryptoError::InvalidKeyMaterial)?;
    let sig =
        P256Signature::from_slice(signature_raw64).map_err(|_| CryptoError::InvalidSignature)?;
    let sig = sig.normalize_s().unwrap_or(sig);
    vk.verify(&p256_bind_message(ed25519_pub), &sig)
        .map_err(|_| CryptoError::InvalidSignature)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ed25519_serialize_roundtrip_and_fingerprint() {
        let id = Ed25519Identity::generate();
        let secret = id.secret_bytes();
        let restored = Ed25519Identity::from_secret_bytes(&*secret).unwrap();
        assert_eq!(id.public_bytes(), restored.public_bytes());
        assert_eq!(id.fingerprint(), restored.fingerprint());
        assert!(Ed25519Identity::from_secret_bytes(&[0u8; 31]).is_err());

        // Fingerprint = SHA-256("MDv3-fp" || pub)[0..16].
        let mut h = Sha256::new();
        h.update(b"MDv3-fp");
        h.update(id.public_bytes());
        assert_eq!(&h.finalize()[..16], &id.fingerprint());
        let text = format_fingerprint(&id.fingerprint());
        assert_eq!(text.len(), 8 * 4 + 7);
        assert_eq!(text.split(' ').count(), 8);

        let dbg = format!("{id:?}");
        assert!(dbg.contains("redacted"));
    }

    #[test]
    fn ed25519_known_answer_rfc8032_test1() {
        // RFC 8032 §7.1 TEST 1 (empty message).
        let secret = hex32("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
        let id = Ed25519Identity::from_secret_bytes(&secret).unwrap();
        assert_eq!(
            id.public_bytes(),
            hex32("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        );
        let sig = id.sign(b"");
        assert_eq!(&sig[..8], &[0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72]);
    }

    fn hex32(s: &str) -> [u8; 32] {
        let mut out = [0u8; 32];
        for i in 0..32 {
            out[i] = u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap();
        }
        out
    }

    #[test]
    fn static_key_binding_sign_and_verify() {
        let id = Ed25519Identity::generate();
        let x = X25519StaticKey::generate();
        let host = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
        let sig = id.sign_static_binding(&x.public_bytes(), host);
        verify_static_binding(&id.public_bytes(), &x.public_bytes(), host, &sig).unwrap();

        // Wrong host, wrong key, wrong identity, bit flip.
        assert!(
            verify_static_binding(&id.public_bytes(), &x.public_bytes(), "other", &sig).is_err()
        );
        let y = X25519StaticKey::generate();
        assert!(verify_static_binding(&id.public_bytes(), &y.public_bytes(), host, &sig).is_err());
        let other = Ed25519Identity::generate();
        assert!(
            verify_static_binding(&other.public_bytes(), &x.public_bytes(), host, &sig).is_err()
        );
        let mut bad = sig;
        bad[10] ^= 1;
        assert!(verify_static_binding(&id.public_bytes(), &x.public_bytes(), host, &bad).is_err());
    }

    #[test]
    fn x25519_static_key_roundtrip() {
        let k = X25519StaticKey::generate();
        let r = X25519StaticKey::from_secret_bytes(&*k.secret_bytes()).unwrap();
        assert_eq!(k.public_bytes(), r.public_bytes());
        assert!(X25519StaticKey::from_secret_bytes(&[1u8; 33]).is_err());
        assert!(format!("{k:?}").contains("redacted"));
    }

    #[test]
    fn p256_cross_signature_migration() {
        let legacy = P256LegacyIdentity::generate();
        let id = Ed25519Identity::generate();
        let pubkey = legacy.public_x963();
        assert_eq!(pubkey[0], 0x04);
        let sig = legacy.sign_cross_binding(&id.public_bytes());
        verify_p256_cross_sig(&pubkey, &id.public_bytes(), &sig).unwrap();

        // Different Ed25519 key, different P-256 key, corrupted signature, bad prefix.
        let other = Ed25519Identity::generate();
        assert!(verify_p256_cross_sig(&pubkey, &other.public_bytes(), &sig).is_err());
        let impostor = P256LegacyIdentity::generate();
        assert!(verify_p256_cross_sig(&impostor.public_x963(), &id.public_bytes(), &sig).is_err());
        let mut bad = sig;
        bad[40] ^= 1;
        assert!(verify_p256_cross_sig(&pubkey, &id.public_bytes(), &bad).is_err());
        let mut bad_pub = pubkey;
        bad_pub[0] = 0x02;
        assert!(verify_p256_cross_sig(&bad_pub, &id.public_bytes(), &sig).is_err());
    }

    #[test]
    fn p256_high_s_signature_from_platform_apis_is_accepted() {
        let legacy = P256LegacyIdentity::generate();
        let id = Ed25519Identity::generate();
        let sig = legacy.sign_cross_binding(&id.public_bytes());
        // Flip `s` -> n - s (the "other" valid encoding that CNG / SecKey may emit).
        let parsed = P256Signature::from_slice(&sig).unwrap();
        let (r, s) = parsed.split_scalars();
        let high = P256Signature::from_scalars(r, -*s).unwrap();
        let mut raw = [0u8; 64];
        raw.copy_from_slice(&high.to_bytes());
        verify_p256_cross_sig(&legacy.public_x963(), &id.public_bytes(), &raw).unwrap();
    }

    #[test]
    fn p256_known_secret_scalar_roundtrip() {
        let legacy = P256LegacyIdentity::from_secret_bytes(&[0x42u8; 32]).unwrap();
        let again = P256LegacyIdentity::from_secret_bytes(&[0x42u8; 32]).unwrap();
        assert_eq!(legacy.public_x963(), again.public_x963());
        assert!(P256LegacyIdentity::from_secret_bytes(&[0u8; 32]).is_err());
    }
}
