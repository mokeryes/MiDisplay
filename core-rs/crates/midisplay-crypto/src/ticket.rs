//! Session tickets for 1-RTT fast resume and `EARLY` (0-RTT) data boundaries (spec §3.4.4).
//!
//! A ticket is `version(1) || nonce(12) || ChaCha20-Poly1305(master_key, nonce, aad, body) ||
//! tag(16)` and is carried Base64-encoded (standard alphabet) inside `MDH2 {"resume": ticket}`.
//! The sealed body is `ticket_id(16) || peer_ed25519_pub(32) || resume_secret(32) ||
//! issued_at_sec(u64 BE) || expires_at_sec(u64 BE)`.

use std::collections::HashMap;

use base64::engine::general_purpose::STANDARD as B64;
use base64::Engine;
use chacha20poly1305::aead::generic_array::GenericArray;
use chacha20poly1305::aead::{Aead, KeyInit, Payload};
use chacha20poly1305::ChaCha20Poly1305;
use rand_core::{OsRng, RngCore};
use zeroize::{Zeroize, ZeroizeOnDrop, Zeroizing};

use crate::aead::hkdf_sha256_32;
use crate::error::{CryptoError, Result};

/// Default ticket lifetime (24 h).
pub const DEFAULT_TICKET_LIFETIME_SEC: u64 = 24 * 60 * 60;
/// Default capacity of the replay cache.
pub const DEFAULT_REPLAY_CACHE_CAPACITY: usize = 4096;

const TICKET_VERSION: u8 = 1;
const TICKET_AAD: &[u8] = b"md3 ticket v1";
const NONCE_LEN: usize = 12;
const TAG_LEN: usize = 16;
const BODY_LEN: usize = 16 + 32 + 32 + 8 + 8;
const BLOB_LEN: usize = 1 + NONCE_LEN + BODY_LEN + TAG_LEN;
const EARLY_LABEL: &[u8] = b"md3 early";

fn random_bytes(buf: &mut [u8]) -> Result<()> {
    OsRng
        .try_fill_bytes(buf)
        .map_err(|_| CryptoError::RandomFailure)
}

/// Decrypted ticket contents.
#[derive(Clone, PartialEq, Eq, Zeroize, ZeroizeOnDrop)]
pub struct TicketContents {
    pub ticket_id: [u8; 16],
    pub peer_ed25519_pub: [u8; 32],
    pub resume_secret: [u8; 32],
    pub issued_at_sec: u64,
    pub expires_at_sec: u64,
}

impl core::fmt::Debug for TicketContents {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("TicketContents")
            .field("ticket_id", &self.ticket_id)
            .field("peer_ed25519_pub", &self.peer_ed25519_pub)
            .field("resume_secret", &"<redacted>")
            .field("issued_at_sec", &self.issued_at_sec)
            .field("expires_at_sec", &self.expires_at_sec)
            .finish()
    }
}

impl TicketContents {
    /// `EARLY` key for this ticket and a fresh per-resumption `ticket_nonce`.
    pub fn early_key(&self, ticket_nonce: &[u8]) -> Zeroizing<[u8; 32]> {
        derive_early_key(&self.resume_secret, ticket_nonce)
    }

    fn encode(&self) -> Zeroizing<[u8; BODY_LEN]> {
        let mut out = Zeroizing::new([0u8; BODY_LEN]);
        out[0..16].copy_from_slice(&self.ticket_id);
        out[16..48].copy_from_slice(&self.peer_ed25519_pub);
        out[48..80].copy_from_slice(&self.resume_secret);
        out[80..88].copy_from_slice(&self.issued_at_sec.to_be_bytes());
        out[88..96].copy_from_slice(&self.expires_at_sec.to_be_bytes());
        out
    }

    fn decode(body: &[u8]) -> Result<Self> {
        if body.len() != BODY_LEN {
            return Err(CryptoError::MalformedTicket);
        }
        let mut c = Self {
            ticket_id: [0; 16],
            peer_ed25519_pub: [0; 32],
            resume_secret: [0; 32],
            issued_at_sec: 0,
            expires_at_sec: 0,
        };
        c.ticket_id.copy_from_slice(&body[0..16]);
        c.peer_ed25519_pub.copy_from_slice(&body[16..48]);
        c.resume_secret.copy_from_slice(&body[48..80]);
        let mut u = [0u8; 8];
        u.copy_from_slice(&body[80..88]);
        c.issued_at_sec = u64::from_be_bytes(u);
        u.copy_from_slice(&body[88..96]);
        c.expires_at_sec = u64::from_be_bytes(u);
        Ok(c)
    }
}

/// Server-side ticket issuer/opener keyed by a long-lived master key.
pub struct TicketSealer {
    master_key: Zeroizing<[u8; 32]>,
    lifetime_sec: u64,
}

impl core::fmt::Debug for TicketSealer {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("TicketSealer")
            .field("lifetime_sec", &self.lifetime_sec)
            .field("master_key", &"<redacted>")
            .finish()
    }
}

impl TicketSealer {
    /// Creates a sealer with the default 24 h lifetime.
    pub fn new(master_key: [u8; 32]) -> Self {
        Self {
            master_key: Zeroizing::new(master_key),
            lifetime_sec: DEFAULT_TICKET_LIFETIME_SEC,
        }
    }

    /// Creates a sealer with a freshly generated random master key.
    pub fn generate() -> Result<Self> {
        let mut key = [0u8; 32];
        random_bytes(&mut key)?;
        let s = Self::new(key);
        key.zeroize();
        Ok(s)
    }

    /// Overrides the lifetime of tickets issued from now on.
    pub fn with_lifetime_sec(mut self, lifetime_sec: u64) -> Self {
        self.lifetime_sec = lifetime_sec;
        self
    }

    fn cipher(&self) -> ChaCha20Poly1305 {
        ChaCha20Poly1305::new(GenericArray::from_slice(&*self.master_key))
    }

    /// Issues a ticket for `peer_ed25519_pub` with a random `ticket_id` and `resume_secret`.
    /// Returns the Base64 ticket and its contents (the caller stores `resume_secret` as well).
    pub fn issue(
        &self,
        peer_ed25519_pub: [u8; 32],
        now_sec: u64,
    ) -> Result<(String, TicketContents)> {
        let mut ticket_id = [0u8; 16];
        let mut resume_secret = [0u8; 32];
        random_bytes(&mut ticket_id)?;
        random_bytes(&mut resume_secret)?;
        let contents = TicketContents {
            ticket_id,
            peer_ed25519_pub,
            resume_secret,
            issued_at_sec: now_sec,
            expires_at_sec: now_sec.saturating_add(self.lifetime_sec),
        };
        resume_secret.zeroize();
        let ticket = self.seal(&contents)?;
        Ok((ticket, contents))
    }

    /// Seals explicit ticket contents (Base64 output).
    pub fn seal(&self, contents: &TicketContents) -> Result<String> {
        let mut nonce = [0u8; NONCE_LEN];
        random_bytes(&mut nonce)?;
        let body = contents.encode();
        let ct = self
            .cipher()
            .encrypt(
                GenericArray::from_slice(&nonce),
                Payload {
                    msg: &body[..],
                    aad: TICKET_AAD,
                },
            )
            .map_err(|_| CryptoError::MalformedTicket)?;
        let mut blob = Vec::with_capacity(BLOB_LEN);
        blob.push(TICKET_VERSION);
        blob.extend_from_slice(&nonce);
        blob.extend_from_slice(&ct);
        Ok(B64.encode(blob))
    }

    /// Decrypts and authenticates a Base64 ticket and enforces its expiry.
    pub fn open(&self, ticket_b64: &str, now_sec: u64) -> Result<TicketContents> {
        let blob = B64
            .decode(ticket_b64.trim())
            .map_err(|_| CryptoError::MalformedTicket)?;
        if blob.len() != BLOB_LEN || blob[0] != TICKET_VERSION {
            return Err(CryptoError::MalformedTicket);
        }
        let nonce = &blob[1..1 + NONCE_LEN];
        let body = Zeroizing::new(
            self.cipher()
                .decrypt(
                    GenericArray::from_slice(nonce),
                    Payload {
                        msg: &blob[1 + NONCE_LEN..],
                        aad: TICKET_AAD,
                    },
                )
                .map_err(|_| CryptoError::MalformedTicket)?,
        );
        let contents = TicketContents::decode(&body)?;
        if now_sec >= contents.expires_at_sec {
            return Err(CryptoError::TicketExpired);
        }
        Ok(contents)
    }

    /// Opens a ticket and atomically marks it as redeemed in `cache`.
    pub fn open_and_redeem(
        &self,
        cache: &mut TicketReplayCache,
        ticket_b64: &str,
        now_sec: u64,
    ) -> Result<TicketContents> {
        let contents = self.open(ticket_b64, now_sec)?;
        cache.redeem(&contents, now_sec)?;
        Ok(contents)
    }
}

/// Single-use `ticket_id` ledger. Entries are kept until the ticket's own expiry.
#[derive(Debug)]
pub struct TicketReplayCache {
    seen: HashMap<[u8; 16], u64>,
    capacity: usize,
}

impl Default for TicketReplayCache {
    fn default() -> Self {
        Self::new()
    }
}

impl TicketReplayCache {
    /// Creates a cache with [`DEFAULT_REPLAY_CACHE_CAPACITY`].
    pub fn new() -> Self {
        Self::with_capacity(DEFAULT_REPLAY_CACHE_CAPACITY)
    }

    /// Creates a cache holding at most `capacity` unexpired redemptions.
    pub fn with_capacity(capacity: usize) -> Self {
        Self {
            seen: HashMap::new(),
            capacity,
        }
    }

    /// Number of tracked (not yet pruned) redemptions.
    pub fn len(&self) -> usize {
        self.seen.len()
    }

    /// Whether the cache is empty.
    pub fn is_empty(&self) -> bool {
        self.seen.is_empty()
    }

    /// Drops entries whose tickets are already expired (they can no longer be opened).
    pub fn prune(&mut self, now_sec: u64) {
        self.seen.retain(|_, expires| *expires > now_sec);
    }

    /// Redeems a ticket exactly once.
    ///
    /// Fails with `TicketExpired` for expired tickets and `TicketAlreadyRedeemed` for repeats.
    /// When saturated with unexpired entries it fails closed with `TicketCacheFull`.
    pub fn redeem(&mut self, ticket: &TicketContents, now_sec: u64) -> Result<()> {
        if now_sec >= ticket.expires_at_sec {
            return Err(CryptoError::TicketExpired);
        }
        self.prune(now_sec);
        if self.seen.contains_key(&ticket.ticket_id) {
            return Err(CryptoError::TicketAlreadyRedeemed);
        }
        if self.seen.len() >= self.capacity {
            return Err(CryptoError::TicketCacheFull);
        }
        self.seen.insert(ticket.ticket_id, ticket.expires_at_sec);
        Ok(())
    }
}

/// `early_key = HKDF-SHA256(ikm = resume_secret, info = "md3 early" || ticket_nonce, 32)`.
///
/// `ticket_nonce` must be fresh for every resumption attempt.
pub fn derive_early_key(resume_secret: &[u8; 32], ticket_nonce: &[u8]) -> Zeroizing<[u8; 32]> {
    let mut info = Vec::with_capacity(EARLY_LABEL.len() + ticket_nonce.len());
    info.extend_from_slice(EARLY_LABEL);
    info.extend_from_slice(ticket_nonce);
    hkdf_sha256_32(None, resume_secret, &info)
}

/// Whether `msg_type` may be carried in `EARLY` (0-RTT) frames.
///
/// Only idempotent control messages are allowed: heartbeat/state sync (`0x01`, `0x03`, `0x04`) and
/// mixer status messages (`0x40`, `0x41`). Input injection (`0x30..=0x34`), file writes
/// (`0x20..=0x2C`) and every unknown type are rejected.
pub const fn is_msg_type_allowed_in_early(msg_type: u8) -> bool {
    matches!(msg_type, 0x01 | 0x03 | 0x04 | 0x40 | 0x41)
}

/// Returns `Err(EarlyMsgForbidden)` when `msg_type` must not be processed from `EARLY` data.
pub fn check_early_msg_type(msg_type: u8) -> Result<()> {
    if is_msg_type_allowed_in_early(msg_type) {
        Ok(())
    } else {
        Err(CryptoError::EarlyMsgForbidden(msg_type))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{AeadSession, CipherSuiteId};

    const PEER: [u8; 32] = [7u8; 32];

    #[test]
    fn ticket_roundtrip_and_default_lifetime() {
        let sealer = TicketSealer::new([1u8; 32]);
        let (ticket, contents) = sealer.issue(PEER, 1_000).unwrap();
        assert_eq!(contents.expires_at_sec - contents.issued_at_sec, 86_400);
        let opened = sealer.open(&ticket, 2_000).unwrap();
        assert_eq!(opened, contents);
        assert_eq!(opened.peer_ed25519_pub, PEER);
        assert!(!format!("{opened:?}").contains(&format!("{:?}", opened.resume_secret)));
    }

    #[test]
    fn ticket_is_opaque_and_authenticated() {
        let sealer = TicketSealer::new([1u8; 32]);
        let (ticket, contents) = sealer.issue(PEER, 0).unwrap();
        let raw = B64.decode(&ticket).unwrap();
        assert_eq!(raw.len(), BLOB_LEN);
        // Neither the resume secret nor the peer key appear in clear.
        assert!(!raw.windows(32).any(|w| w == contents.resume_secret));
        assert!(!raw.windows(32).any(|w| w == PEER));

        // Any bit flip anywhere is rejected.
        for i in 0..raw.len() {
            let mut bad = raw.clone();
            bad[i] ^= 0x01;
            assert_eq!(
                sealer.open(&B64.encode(&bad), 1).unwrap_err(),
                CryptoError::MalformedTicket,
                "byte {i}"
            );
        }
        // Wrong master key and garbage.
        assert_eq!(
            TicketSealer::new([2u8; 32]).open(&ticket, 1).unwrap_err(),
            CryptoError::MalformedTicket
        );
        assert_eq!(
            sealer.open("not base64!!", 1).unwrap_err(),
            CryptoError::MalformedTicket
        );
        assert_eq!(
            sealer.open("AAAA", 1).unwrap_err(),
            CryptoError::MalformedTicket
        );
    }

    #[test]
    fn ticket_expiry_is_enforced() {
        let sealer = TicketSealer::new([1u8; 32]).with_lifetime_sec(60);
        let (ticket, c) = sealer.issue(PEER, 100).unwrap();
        assert_eq!(c.expires_at_sec, 160);
        assert!(sealer.open(&ticket, 159).is_ok());
        assert_eq!(
            sealer.open(&ticket, 160).unwrap_err(),
            CryptoError::TicketExpired
        );
        assert_eq!(
            sealer.open(&ticket, 10_000).unwrap_err(),
            CryptoError::TicketExpired
        );
    }

    #[test]
    fn ticket_single_use_redemption() {
        let sealer = TicketSealer::new([1u8; 32]);
        let mut cache = TicketReplayCache::new();
        let (t1, _) = sealer.issue(PEER, 0).unwrap();
        let (t2, _) = sealer.issue(PEER, 0).unwrap();
        sealer.open_and_redeem(&mut cache, &t1, 5).unwrap();
        assert_eq!(
            sealer.open_and_redeem(&mut cache, &t1, 6).unwrap_err(),
            CryptoError::TicketAlreadyRedeemed
        );
        // A different ticket is independent.
        sealer.open_and_redeem(&mut cache, &t2, 7).unwrap();
        assert_eq!(cache.len(), 2);
        // Expired tickets are rejected as expired, never as redeemed.
        assert_eq!(
            sealer.open_and_redeem(&mut cache, &t1, 90_000).unwrap_err(),
            CryptoError::TicketExpired
        );
        cache.prune(90_000);
        assert!(cache.is_empty());
    }

    #[test]
    fn replay_cache_fails_closed_when_full() {
        let sealer = TicketSealer::new([1u8; 32]);
        let mut cache = TicketReplayCache::with_capacity(2);
        for _ in 0..2 {
            let (t, _) = sealer.issue(PEER, 0).unwrap();
            sealer.open_and_redeem(&mut cache, &t, 1).unwrap();
        }
        let (t, _) = sealer.issue(PEER, 0).unwrap();
        assert_eq!(
            sealer.open_and_redeem(&mut cache, &t, 1).unwrap_err(),
            CryptoError::TicketCacheFull
        );
        // After the old entries expire the cache accepts again.
        let (t, _) = sealer.issue(PEER, 100_000).unwrap();
        sealer.open_and_redeem(&mut cache, &t, 100_001).unwrap();
        assert_eq!(cache.len(), 1);
    }

    #[test]
    fn early_key_derivation_and_use() {
        let secret = [9u8; 32];
        let a = derive_early_key(&secret, b"nonce-a");
        let b = derive_early_key(&secret, b"nonce-b");
        assert_ne!(*a, *b);
        assert_eq!(*a, *derive_early_key(&secret, b"nonce-a"));
        assert_ne!(*a, *derive_early_key(&[8u8; 32], b"nonce-a"));

        // Independent HKDF-SHA256 check: extract(salt = 0^32, ikm) / expand(info, 32).
        let expected = {
            use hmac::{Hmac, Mac};
            use sha2::Sha256;
            let mut ext = <Hmac<Sha256> as Mac>::new_from_slice(&[0u8; 32]).unwrap();
            ext.update(&secret);
            let prk = ext.finalize().into_bytes();
            let mut exp = <Hmac<Sha256> as Mac>::new_from_slice(&prk).unwrap();
            exp.update(b"md3 early");
            exp.update(b"nonce-a");
            exp.update(&[1u8]);
            exp.finalize().into_bytes()
        };
        assert_eq!(&a[..], &expected[..]);

        // The early key protects an EARLY frame end to end.
        let mut client = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, *a, [0; 32]);
        let mut server = AeadSession::from_raw_keys(
            CipherSuiteId::ChaCha20Poly1305,
            [0; 32],
            *derive_early_key(&secret, b"nonce-a"),
        );
        let f = client
            .seal_mdf3(0x01, crate::aead::MDF3_FLAG_EARLY, 0, b"hb")
            .unwrap();
        let m = server.open_mdf3(&f).unwrap();
        assert_eq!(
            m.flags & crate::aead::MDF3_FLAG_EARLY,
            crate::aead::MDF3_FLAG_EARLY
        );
        assert_eq!(check_early_msg_type(m.msg_type), Ok(()));
    }

    #[test]
    fn early_permission_boundary() {
        for t in [0x01u8, 0x03, 0x04, 0x40, 0x41] {
            assert!(is_msg_type_allowed_in_early(t), "0x{t:02x}");
        }
        for t in 0x30u8..=0x34 {
            assert!(!is_msg_type_allowed_in_early(t), "input 0x{t:02x}");
        }
        for t in 0x20u8..=0x2C {
            assert!(!is_msg_type_allowed_in_early(t), "file 0x{t:02x}");
        }
        for t in [0x00u8, 0x02, 0x05, 0x35, 0x38, 0x39, 0x42, 0x46, 0xFF] {
            assert!(!is_msg_type_allowed_in_early(t), "0x{t:02x}");
        }
        assert_eq!(
            check_early_msg_type(0x32),
            Err(CryptoError::EarlyMsgForbidden(0x32))
        );
    }
}
