//! Noise `XX` / `IK` handshake state machine on top of `snow` (spec §3.4.1).
//!
//! * `Noise_XX_25519_ChaChaPoly_SHA256`: first pairing (both statics transmitted).
//! * `Noise_IK_25519_ChaChaPoly_SHA256`: already trusted peer (initiator knows the responder's
//!   static key).
//!
//! The prologue is `SHA-256(client_hello_frame || server_hello_frame)`, so any tampering with the
//! plaintext `MDH2` hellos (e.g. stripping `vMax`) makes the handshake fail.
//!
//! Every encrypted handshake message carries the sender's 24-byte `NCD1` descriptor, optionally
//! followed by caller-defined extension bytes (static-key binding signature, `pair_intent`,
//! `p256_cross_sig`, ...). The first `XX` message is plaintext and therefore carries no payload.
//!
//! # Raw split without `risky-raw-split`
//!
//! `snow`'s `dangerously_get_raw_split()` is feature-gated and the feature is not enabled in this
//! workspace. The two directional transport keys are instead captured through a delegating
//! [`CryptoResolver`] that wraps `snow`'s default ciphers and records the keys installed by the
//! final `Split()` (cipher instances #2 and #3 are the `initiator→responder` and
//! `responder→initiator` transport states). This yields exactly the Noise `Split()` output; no
//! `unsafe` is involved and the recorded keys are zeroized on drop.

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

use sha2::{Digest, Sha256};
use snow::params::{CipherChoice, DHChoice, HashChoice, NoiseParams};
use snow::resolvers::{BoxedCryptoResolver, CryptoResolver, DefaultResolver};
use snow::types::{Cipher, Dh, Hash, Random};
use snow::{Builder, HandshakeState};
use zeroize::Zeroizing;

use crate::aead::{derive_directional_key, AeadSession, MediaAead, LABEL_MEDIA};
use crate::error::{CryptoError, Result};
use crate::identity::X25519StaticKey;
use crate::ncd::{negotiate_cipher_suite, NodeCapabilityDescriptor, NCD1_LEN};
use crate::{CipherSuiteId, KeyDirection, NoiseHandshakeRole};

const PARAMS_XX: &str = "Noise_XX_25519_ChaChaPoly_SHA256";
const PARAMS_IK: &str = "Noise_IK_25519_ChaChaPoly_SHA256";
const MAX_NOISE_MSG: usize = 65_535;

/// Handshake pattern.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum NoisePattern {
    /// First pairing; the responder's static key is not known in advance.
    Xx,
    /// Trusted peer; the initiator knows the responder's static key.
    Ik,
}

impl NoisePattern {
    const fn params(self) -> &'static str {
        match self {
            Self::Xx => PARAMS_XX,
            Self::Ik => PARAMS_IK,
        }
    }

    /// Whether the handshake message with 0-based index `idx` carries a (encrypted) payload.
    const fn carries_payload(self, idx: usize) -> bool {
        match self {
            // XX: -> e | <- e ee s es [payload] | -> s se [payload]
            Self::Xx => idx >= 1,
            // IK: -> e es s ss [payload] | <- e ee se [payload]
            Self::Ik => true,
        }
    }

    const fn message_count(self) -> usize {
        match self {
            Self::Xx => 3,
            Self::Ik => 2,
        }
    }
}

/// `Prologue = SHA-256(client_hello_frame || server_hello_frame)` over the complete `MDH2` frames
/// (header included).
pub fn compute_handshake_prologue(
    client_hello_frame: &[u8],
    server_hello_frame: &[u8],
) -> [u8; 32] {
    let mut h = Sha256::new();
    h.update(client_hello_frame);
    h.update(server_hello_frame);
    h.finalize().into()
}

/// Parameters for a new handshake.
pub struct NoiseSettings<'a> {
    pub pattern: NoisePattern,
    pub role: NoiseHandshakeRole,
    /// Local X25519 static key.
    pub local_static: &'a X25519StaticKey,
    /// Remote static public key; **required** for the `IK` initiator, ignored otherwise.
    pub remote_static: Option<[u8; 32]>,
    /// Handshake prologue (see [`compute_handshake_prologue`]).
    pub prologue: [u8; 32],
    /// Local capability descriptor, sent inside the encrypted handshake payloads.
    pub local_ncd: NodeCapabilityDescriptor,
}

type KeySlots = Arc<Mutex<[Option<Zeroizing<[u8; 32]>>; 3]>>;

struct CapturingCipher {
    inner: Box<dyn Cipher>,
    index: usize,
    slots: KeySlots,
}

impl Cipher for CapturingCipher {
    fn name(&self) -> &'static str {
        self.inner.name()
    }

    fn set(&mut self, key: &[u8]) {
        // Instance 0 is the handshake-phase cipher (changes with every `MixKey`); instances 1 and
        // 2 are keyed exactly once, by `Split()`.
        if self.index >= 1 && key.len() == 32 {
            let mut k = Zeroizing::new([0u8; 32]);
            k.copy_from_slice(key);
            if let Ok(mut slots) = self.slots.lock() {
                slots[self.index] = Some(k);
            }
        }
        self.inner.set(key);
    }

    fn encrypt(&self, nonce: u64, authtext: &[u8], plaintext: &[u8], out: &mut [u8]) -> usize {
        self.inner.encrypt(nonce, authtext, plaintext, out)
    }

    fn decrypt(
        &self,
        nonce: u64,
        authtext: &[u8],
        ciphertext: &[u8],
        out: &mut [u8],
    ) -> core::result::Result<usize, snow::Error> {
        self.inner.decrypt(nonce, authtext, ciphertext, out)
    }
}

struct CapturingResolver {
    inner: DefaultResolver,
    slots: KeySlots,
    next_cipher: AtomicUsize,
}

impl CryptoResolver for CapturingResolver {
    fn resolve_rng(&self) -> Option<Box<dyn Random>> {
        self.inner.resolve_rng()
    }

    fn resolve_dh(&self, choice: &DHChoice) -> Option<Box<dyn Dh>> {
        self.inner.resolve_dh(choice)
    }

    fn resolve_hash(&self, choice: &HashChoice) -> Option<Box<dyn Hash>> {
        self.inner.resolve_hash(choice)
    }

    fn resolve_cipher(&self, choice: &CipherChoice) -> Option<Box<dyn Cipher>> {
        let inner = self.inner.resolve_cipher(choice)?;
        // `snow::Builder` resolves exactly three ciphers, in this order: handshake cipher,
        // initiator→responder transport cipher, responder→initiator transport cipher.
        let index = self.next_cipher.fetch_add(1, Ordering::SeqCst);
        Some(Box::new(CapturingCipher {
            inner,
            index,
            slots: Arc::clone(&self.slots),
        }))
    }
}

/// In-progress Noise handshake.
pub struct NoiseHandshake {
    hs: HandshakeState,
    pattern: NoisePattern,
    role: NoiseHandshakeRole,
    slots: KeySlots,
    local_ncd: NodeCapabilityDescriptor,
    remote_ncd: Option<NodeCapabilityDescriptor>,
    msg_index: usize,
}

impl core::fmt::Debug for NoiseHandshake {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("NoiseHandshake")
            .field("pattern", &self.pattern)
            .field("role", &self.role)
            .field("msg_index", &self.msg_index)
            .finish_non_exhaustive()
    }
}

impl NoiseHandshake {
    /// Creates a handshake in the given role.
    pub fn new(settings: NoiseSettings<'_>) -> Result<Self> {
        let params: NoiseParams = settings
            .pattern
            .params()
            .parse()
            .map_err(|e: snow::Error| CryptoError::from(e))?;
        let slots: KeySlots = Arc::new(Mutex::new([None, None, None]));
        let resolver: BoxedCryptoResolver = Box::new(CapturingResolver {
            inner: DefaultResolver,
            slots: Arc::clone(&slots),
            next_cipher: AtomicUsize::new(0),
        });
        let secret = settings.local_static.secret_bytes();
        let mut builder = Builder::with_resolver(params, resolver)
            .local_private_key(&secret[..])
            .prologue(&settings.prologue);
        let remote;
        if let Some(rs) = settings.remote_static {
            remote = rs;
            builder = builder.remote_public_key(&remote);
        } else if settings.pattern == NoisePattern::Ik
            && settings.role == NoiseHandshakeRole::Initiator
        {
            return Err(CryptoError::InvalidKeyMaterial);
        }
        let hs = match settings.role {
            NoiseHandshakeRole::Initiator => builder.build_initiator()?,
            NoiseHandshakeRole::Responder => builder.build_responder()?,
        };
        Ok(Self {
            hs,
            pattern: settings.pattern,
            role: settings.role,
            slots,
            local_ncd: settings.local_ncd,
            remote_ncd: None,
            msg_index: 0,
        })
    }

    /// Whether it is this side's turn to call [`Self::write_message`].
    pub fn is_my_turn(&self) -> bool {
        !self.hs.is_handshake_finished() && self.hs.is_my_turn()
    }

    /// Whether all handshake messages have been exchanged.
    pub fn is_finished(&self) -> bool {
        self.hs.is_handshake_finished()
    }

    /// Remote capability descriptor once received.
    pub fn remote_ncd(&self) -> Option<&NodeCapabilityDescriptor> {
        self.remote_ncd.as_ref()
    }

    /// Produces the next handshake message. `extra` is appended to the `NCD1` payload; it must be
    /// empty for the plaintext first `XX` message.
    pub fn write_message(&mut self, extra: &[u8]) -> Result<Vec<u8>> {
        if !self.is_my_turn() {
            return Err(CryptoError::HandshakeState);
        }
        let payload: Vec<u8> = if self.pattern.carries_payload(self.msg_index) {
            let mut p = Vec::with_capacity(NCD1_LEN + extra.len());
            p.extend_from_slice(&self.local_ncd.encode());
            p.extend_from_slice(extra);
            p
        } else if extra.is_empty() {
            Vec::new()
        } else {
            // Never place data into an unencrypted handshake message.
            return Err(CryptoError::HandshakeState);
        };
        let mut buf = vec![0u8; MAX_NOISE_MSG];
        let n = self.hs.write_message(&payload, &mut buf)?;
        buf.truncate(n);
        self.msg_index += 1;
        Ok(buf)
    }

    /// Consumes the peer's next handshake message and returns its extension bytes (payload minus
    /// the leading `NCD1`). Any failure (bad prologue, tampering, wrong key) is an error.
    pub fn read_message(&mut self, message: &[u8]) -> Result<Vec<u8>> {
        if self.hs.is_handshake_finished() || self.hs.is_my_turn() {
            return Err(CryptoError::HandshakeState);
        }
        let mut buf = vec![0u8; MAX_NOISE_MSG];
        let n = self.hs.read_message(message, &mut buf)?;
        let payload = &buf[..n];
        let extra = if self.pattern.carries_payload(self.msg_index) {
            if payload.len() < NCD1_LEN {
                return Err(CryptoError::MalformedDescriptor);
            }
            self.remote_ncd = Some(NodeCapabilityDescriptor::decode(&payload[..NCD1_LEN])?);
            payload[NCD1_LEN..].to_vec()
        } else if payload.is_empty() {
            Vec::new()
        } else {
            return Err(CryptoError::MalformedDescriptor);
        };
        self.msg_index += 1;
        Ok(extra)
    }

    /// Completes the handshake and derives all session material.
    pub fn finish(self) -> Result<NoiseOutcome> {
        if !self.hs.is_handshake_finished() || self.msg_index != self.pattern.message_count() {
            return Err(CryptoError::HandshakeState);
        }
        let remote_ncd = self.remote_ncd.ok_or(CryptoError::HandshakeState)?;
        let mut handshake_hash = [0u8; 32];
        let h = self.hs.get_handshake_hash();
        if h.len() != 32 {
            return Err(CryptoError::HandshakeState);
        }
        handshake_hash.copy_from_slice(h);
        let mut remote_static = [0u8; 32];
        match self.hs.get_remote_static() {
            Some(rs) if rs.len() == 32 => remote_static.copy_from_slice(rs),
            _ => return Err(CryptoError::HandshakeState),
        }
        let (tcp_i2r, tcp_r2i) = {
            let mut slots = self.slots.lock().map_err(|_| CryptoError::HandshakeState)?;
            match (slots[1].take(), slots[2].take()) {
                (Some(a), Some(b)) => (a, b),
                _ => return Err(CryptoError::HandshakeState),
            }
        };
        Ok(NoiseOutcome {
            role: self.role,
            pattern: self.pattern,
            handshake_hash,
            remote_static,
            suite: negotiate_cipher_suite(Some(&self.local_ncd), Some(&remote_ncd)),
            local_ncd: self.local_ncd,
            remote_ncd,
            tcp_i2r,
            tcp_r2i,
        })
    }
}

/// Completed handshake: authenticated peer data and directional session keys.
pub struct NoiseOutcome {
    pub role: NoiseHandshakeRole,
    pub pattern: NoisePattern,
    /// Noise `h` after the final message (channel-binding value).
    pub handshake_hash: [u8; 32],
    /// Peer's authenticated X25519 static public key.
    pub remote_static: [u8; 32],
    pub local_ncd: NodeCapabilityDescriptor,
    pub remote_ncd: NodeCapabilityDescriptor,
    /// Negotiated data-plane suite (`HW_AES` on both sides ⇒ AES-256-GCM).
    pub suite: CipherSuiteId,
    tcp_i2r: Zeroizing<[u8; 32]>,
    tcp_r2i: Zeroizing<[u8; 32]>,
}

impl core::fmt::Debug for NoiseOutcome {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("NoiseOutcome")
            .field("role", &self.role)
            .field("pattern", &self.pattern)
            .field("suite", &self.suite)
            .field("remote_static", &self.remote_static)
            .field("keys", &"<redacted>")
            .finish_non_exhaustive()
    }
}

impl NoiseOutcome {
    fn dirs(&self) -> (KeyDirection, KeyDirection) {
        match self.role {
            NoiseHandshakeRole::Initiator => (
                KeyDirection::InitiatorToResponder,
                KeyDirection::ResponderToInitiator,
            ),
            NoiseHandshakeRole::Responder => (
                KeyDirection::ResponderToInitiator,
                KeyDirection::InitiatorToResponder,
            ),
        }
    }

    /// Raw 32-byte TCP `MDF3` key (Noise `Split()` output) for a direction.
    pub fn tcp_key(&self, direction: KeyDirection) -> Zeroizing<[u8; 32]> {
        match direction {
            KeyDirection::InitiatorToResponder => self.tcp_i2r.clone(),
            KeyDirection::ResponderToInitiator => self.tcp_r2i.clone(),
        }
    }

    /// Directional UDP `MDA2` key:
    /// `HKDF-SHA256(salt = handshake_hash, ikm = Split() key of that direction,
    /// info = "md3 media " || dir_byte, 32)`.
    ///
    /// The Noise `Split()` secret is mixed in as input keying material because the handshake hash
    /// alone is derived from public transcript data and would not be secret.
    pub fn media_key(&self, direction: KeyDirection) -> Zeroizing<[u8; 32]> {
        derive_directional_key(
            &self.handshake_hash,
            &self.tcp_key(direction)[..],
            LABEL_MEDIA,
            direction,
        )
    }

    /// `MDF3` TCP session oriented for this role (counters start at 0).
    pub fn tcp_session(&self) -> AeadSession {
        let (send, recv) = self.dirs();
        AeadSession::from_raw_keys(self.suite, *self.tcp_key(send), *self.tcp_key(recv))
    }

    /// `MDA2` sealer for the direction this node sends in.
    pub fn media_sender(&self) -> MediaAead {
        MediaAead::from_raw_key(self.suite, *self.media_key(self.dirs().0))
    }

    /// `MDA2` opener for the direction this node receives in.
    pub fn media_receiver(&self) -> MediaAead {
        MediaAead::from_raw_key(self.suite, *self.media_key(self.dirs().1))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::aead::MDA2_AAD_LEN;
    use crate::ncd::{HW_AES, ON_AC_POWER};
    use crate::ReplayWindow512;
    use chacha20poly1305::aead::generic_array::GenericArray;
    use chacha20poly1305::aead::{Aead, KeyInit, Payload};
    use chacha20poly1305::ChaCha20Poly1305;

    fn hex(s: &str) -> Vec<u8> {
        (0..s.len() / 2)
            .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
            .collect()
    }

    fn ncd(hw_flags: u8, id: u32) -> NodeCapabilityDescriptor {
        NodeCapabilityDescriptor {
            os: 1,
            proto_min: 2,
            proto_max: 3,
            caps: 0xFFFF,
            host_short_id: id,
            hw_flags,
            ..Default::default()
        }
    }

    struct Pair {
        ini: NoiseHandshake,
        resp: NoiseHandshake,
        ini_static: X25519StaticKey,
        resp_static: X25519StaticKey,
    }

    fn pair_with(
        pattern: NoisePattern,
        ini_prologue: [u8; 32],
        resp_prologue: [u8; 32],
        ini_hw: u8,
        resp_hw: u8,
        ik_remote_override: Option<[u8; 32]>,
    ) -> Pair {
        let ini_static = X25519StaticKey::generate();
        let resp_static = X25519StaticKey::generate();
        let remote = (pattern == NoisePattern::Ik)
            .then(|| ik_remote_override.unwrap_or_else(|| resp_static.public_bytes()));
        let ini = NoiseHandshake::new(NoiseSettings {
            pattern,
            role: NoiseHandshakeRole::Initiator,
            local_static: &ini_static,
            remote_static: remote,
            prologue: ini_prologue,
            local_ncd: ncd(ini_hw, 0x1111_1111),
        })
        .unwrap();
        let resp = NoiseHandshake::new(NoiseSettings {
            pattern,
            role: NoiseHandshakeRole::Responder,
            local_static: &resp_static,
            remote_static: None,
            prologue: resp_prologue,
            local_ncd: ncd(resp_hw, 0x2222_2222),
        })
        .unwrap();
        Pair {
            ini,
            resp,
            ini_static,
            resp_static,
        }
    }

    /// Drives a handshake to completion; returns extension bytes received by each side per message.
    fn run(p: &mut Pair) -> Result<()> {
        let mut turn_initiator = true;
        let mut i = 0u8;
        while !(p.ini.is_finished() && p.resp.is_finished()) {
            i += 1;
            let extra = [i; 3];
            let (w, r) = if turn_initiator {
                (&mut p.ini, &mut p.resp)
            } else {
                (&mut p.resp, &mut p.ini)
            };
            let first_xx = w.pattern == NoisePattern::Xx && w.msg_index == 0;
            let wrote = if first_xx {
                w.write_message(&[])?
            } else {
                w.write_message(&extra)?
            };
            let got = r.read_message(&wrote)?;
            if first_xx {
                assert!(got.is_empty());
            } else {
                assert_eq!(got, extra);
            }
            turn_initiator = !turn_initiator;
        }
        Ok(())
    }

    fn assert_sessions_interoperate(a: &NoiseOutcome, b: &NoiseOutcome) {
        assert_eq!(a.handshake_hash, b.handshake_hash);
        assert_eq!(a.suite, b.suite);
        // TCP both directions.
        let mut sa = a.tcp_session();
        let mut sb = b.tcp_session();
        let f = sa.seal_mdf3(0x01, 0, 0, b"ping").unwrap();
        assert_eq!(sb.open_mdf3(&f).unwrap().payload, b"ping");
        let f = sb.seal_mdf3(0x01, 0, 0, b"pong").unwrap();
        assert_eq!(sa.open_mdf3(&f).unwrap().payload, b"pong");
        // UDP media both directions.
        let mut hdr = [0u8; MDA2_AAD_LEN];
        hdr[0..4].copy_from_slice(b"MDA2");
        hdr[4] = 0x98;
        hdr[5] = 1;
        for (tx, rx) in [
            (a.media_sender(), b.media_receiver()),
            (b.media_sender(), a.media_receiver()),
        ] {
            let frame = tx.seal_mda2(&hdr, b"audio").unwrap();
            let mut win = ReplayWindow512::new();
            assert_eq!(rx.open_mda2(&frame, &mut win).unwrap(), b"audio");
        }
        // The two media directions use different keys, so a frame never opens in the wrong one.
        let frame = a.media_sender().seal_mda2(&hdr, b"audio").unwrap();
        assert!(a
            .media_receiver()
            .open_mda2(&frame, &mut ReplayWindow512::new())
            .is_err());
    }

    #[test]
    fn xx_full_handshake_chacha() {
        let prologue = [7u8; 32];
        let mut p = pair_with(NoisePattern::Xx, prologue, prologue, 0, HW_AES, None);
        run(&mut p).unwrap();
        let ini_pub = p.ini_static.public_bytes();
        let resp_pub = p.resp_static.public_bytes();
        let a = p.ini.finish().unwrap();
        let b = p.resp.finish().unwrap();
        assert_eq!(a.suite, CipherSuiteId::ChaCha20Poly1305);
        assert_eq!(a.remote_static, resp_pub);
        assert_eq!(b.remote_static, ini_pub);
        assert_eq!(a.remote_ncd.host_short_id, 0x2222_2222);
        assert_eq!(b.remote_ncd.host_short_id, 0x1111_1111);
        assert_eq!(a.role, NoiseHandshakeRole::Initiator);
        assert_sessions_interoperate(&a, &b);
    }

    #[test]
    fn xx_negotiates_aes_gcm_when_both_have_hw_aes() {
        let prologue = [1u8; 32];
        let mut p = pair_with(
            NoisePattern::Xx,
            prologue,
            prologue,
            HW_AES | ON_AC_POWER,
            HW_AES,
            None,
        );
        run(&mut p).unwrap();
        let a = p.ini.finish().unwrap();
        let b = p.resp.finish().unwrap();
        assert_eq!(a.suite, CipherSuiteId::Aes256Gcm);
        assert_eq!(b.suite, CipherSuiteId::Aes256Gcm);
        let mut s = a.tcp_session();
        let f = s.seal_mdf3(0x01, 0, 0, b"x").unwrap();
        assert_eq!(
            f[5] & crate::aead::MDF3_FLAG_AES,
            crate::aead::MDF3_FLAG_AES
        );
        assert_sessions_interoperate(&a, &b);
    }

    #[test]
    fn ik_full_handshake_both_suites() {
        for (ih, rh, suite) in [
            (0, 0, CipherSuiteId::ChaCha20Poly1305),
            (HW_AES, HW_AES, CipherSuiteId::Aes256Gcm),
            (HW_AES, 0, CipherSuiteId::ChaCha20Poly1305),
        ] {
            let prologue = [9u8; 32];
            let mut p = pair_with(NoisePattern::Ik, prologue, prologue, ih, rh, None);
            run(&mut p).unwrap();
            let ini_pub = p.ini_static.public_bytes();
            let a = p.ini.finish().unwrap();
            let b = p.resp.finish().unwrap();
            assert_eq!(a.suite, suite);
            assert_eq!(b.remote_static, ini_pub);
            assert_eq!(a.pattern, NoisePattern::Ik);
            assert_sessions_interoperate(&a, &b);
        }
    }

    #[test]
    fn tampered_prologue_fails_xx_and_ik() {
        for pattern in [NoisePattern::Xx, NoisePattern::Ik] {
            let mut p = pair_with(pattern, [1u8; 32], [2u8; 32], 0, 0, None);
            assert!(
                run(&mut p).is_err(),
                "{pattern:?} must fail on prologue mismatch"
            );
            assert!(p.ini.finish().is_err() || p.resp.finish().is_err());
        }
    }

    #[test]
    fn ik_wrong_responder_static_fails() {
        let bogus = X25519StaticKey::generate().public_bytes();
        let mut p = pair_with(NoisePattern::Ik, [3u8; 32], [3u8; 32], 0, 0, Some(bogus));
        assert!(run(&mut p).is_err());
    }

    #[test]
    fn ik_initiator_requires_remote_static() {
        let k = X25519StaticKey::generate();
        let err = NoiseHandshake::new(NoiseSettings {
            pattern: NoisePattern::Ik,
            role: NoiseHandshakeRole::Initiator,
            local_static: &k,
            remote_static: None,
            prologue: [0; 32],
            local_ncd: ncd(0, 1),
        })
        .unwrap_err();
        assert_eq!(err, CryptoError::InvalidKeyMaterial);
    }

    #[test]
    fn state_machine_rejects_out_of_turn_and_early_finish() {
        let mut p = pair_with(NoisePattern::Xx, [0; 32], [0; 32], 0, 0, None);
        // Responder cannot speak first, initiator cannot read before writing.
        assert_eq!(
            p.resp.write_message(&[]).unwrap_err(),
            CryptoError::HandshakeState
        );
        assert_eq!(
            p.ini.read_message(&[0u8; 48]).unwrap_err(),
            CryptoError::HandshakeState
        );
        // The plaintext first XX message must not carry extension data.
        assert_eq!(
            p.ini.write_message(b"leak").unwrap_err(),
            CryptoError::HandshakeState
        );
        let m1 = p.ini.write_message(&[]).unwrap();
        assert_eq!(m1.len(), 32); // just the ephemeral key
                                  // Cannot finish early.
        assert_eq!(p.ini.finish().unwrap_err(), CryptoError::HandshakeState);
        // Truncated / garbage messages are errors, not panics.
        assert!(p.resp.read_message(&m1[..10]).is_err());
    }

    #[test]
    fn tampered_handshake_message_fails() {
        let prologue = [5u8; 32];
        let mut p = pair_with(NoisePattern::Xx, prologue, prologue, 0, 0, None);
        let m1 = p.ini.write_message(&[]).unwrap();
        p.resp.read_message(&m1).unwrap();
        let mut m2 = p.resp.write_message(&[]).unwrap();
        let last = m2.len() - 1;
        m2[last] ^= 1;
        assert!(p.ini.read_message(&m2).is_err());
    }

    /// The captured keys must equal snow's own transport keys: decrypt a message produced by
    /// snow's `TransportState` with the captured `initiator→responder` / `responder→initiator`
    /// keys (Noise ChaChaPoly nonce = 4 zero bytes || counter LE).
    #[test]
    fn captured_split_keys_match_snow_transport_state() {
        let prologue = [0xC3u8; 32];
        let mut p = pair_with(NoisePattern::Xx, prologue, prologue, 0, 0, None);
        run(&mut p).unwrap();
        let (ki, kr) = {
            let ini_slots = p.ini.slots.lock().unwrap();
            let resp_slots = p.resp.slots.lock().unwrap();
            // Both sides captured identical i→r and r→i keys.
            assert_eq!(
                ini_slots[1].as_ref().unwrap()[..],
                resp_slots[1].as_ref().unwrap()[..]
            );
            assert_eq!(
                ini_slots[2].as_ref().unwrap()[..],
                resp_slots[2].as_ref().unwrap()[..]
            );
            assert_ne!(
                ini_slots[1].as_ref().unwrap()[..],
                ini_slots[2].as_ref().unwrap()[..]
            );
            (ini_slots[1].clone().unwrap(), ini_slots[2].clone().unwrap())
        };
        let mut t_ini = p.ini.hs.into_transport_mode().unwrap();
        let mut t_resp = p.resp.hs.into_transport_mode().unwrap();
        let decrypt = |key: &[u8; 32], ct: &[u8]| {
            let c = ChaCha20Poly1305::new(GenericArray::from_slice(key));
            c.decrypt(
                GenericArray::from_slice(&[0u8; 12]),
                Payload { msg: ct, aad: &[] },
            )
            .unwrap()
        };
        let mut buf = [0u8; 128];
        let n = t_ini.write_message(b"initiator says hi", &mut buf).unwrap();
        assert_eq!(decrypt(&ki, &buf[..n]), b"initiator says hi");
        let n = t_resp
            .write_message(b"responder says hi", &mut buf)
            .unwrap();
        assert_eq!(decrypt(&kr, &buf[..n]), b"responder says hi");
    }

    #[test]
    fn debug_output_never_contains_keys() {
        let prologue = [5u8; 32];
        let mut p = pair_with(NoisePattern::Xx, prologue, prologue, 0, 0, None);
        run(&mut p).unwrap();
        let a = p.ini.finish().unwrap();
        let dbg = format!("{a:?}");
        assert!(dbg.contains("redacted"));
        let key = a.tcp_key(KeyDirection::InitiatorToResponder);
        assert!(!dbg.contains(&format!("{:?}", &key[..])));
    }

    /// Golden vector G2: Prologue = SHA-256(client_hello_frame || server_hello_frame).
    #[test]
    fn g2_prologue_matches_golden_vector() {
        let client_json = r#"{"type":"client_hello","v":2,"channel":"control","hostId":"3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58","hostName":"MacBook-Pro","os":"macos","clientTsMs":1766169667000,"vMax":3,"caps":"0x000000000000FFFF","noisePub":"AQIDBAUGBwgJCgsMDQ4PEBESExQVFhcYGRobHB0eHyA="}"#;
        let server_json = r#"{"type":"server_hello","v":2,"ok":true,"vSelected":3,"hostId":"a91c07d4-22be-4f6a-8d35-70e1b4c9f263","hostName":"DESKTOP-WIN","os":"windows","clientTsEchoMs":1766169667000,"serverTsMs":1766169667004,"caps":"0x000000000000FFFF","noisePub":"QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVpbXF1eX2A="}"#;
        assert_eq!(client_json.len(), 257);
        assert_eq!(server_json.len(), 285);
        let frame = |json: &str| {
            let mut f = b"MDH2".to_vec();
            f.extend_from_slice(&[0, 0, (json.len() >> 8) as u8, json.len() as u8]);
            f.extend_from_slice(json.as_bytes());
            f
        };
        let c = frame(client_json);
        let s = frame(server_json);
        assert_eq!(&c[..8], &hex("4d44483200000101")[..]);
        assert_eq!(&s[..8], &hex("4d4448320000011d")[..]);
        assert_eq!(c.len(), 265);
        assert_eq!(s.len(), 293);
        let digest = |b: &[u8]| -> Vec<u8> { Sha256::digest(b).to_vec() };
        assert_eq!(&digest(&c)[..4], &hex("d25b55db")[..]);
        assert_eq!(&digest(&c)[30..], &hex("cedf")[..]);
        assert_eq!(&digest(&s)[..4], &hex("8a616b99")[..]);
        assert_eq!(&digest(&s)[30..], &hex("717b")[..]);
        assert_eq!(
            compute_handshake_prologue(&c, &s).to_vec(),
            hex("88e5092b9a6cf82bf3b3cbae78bb819383db96f1bdfb25b27a2f3135fe9c3f71")
        );
        // Changing any hello byte changes the prologue (downgrade protection).
        let mut tampered = c.clone();
        let pos = tampered.iter().position(|&b| b == b'3').unwrap();
        tampered[pos] = b'2';
        assert_ne!(
            compute_handshake_prologue(&tampered, &s),
            compute_handshake_prologue(&c, &s)
        );
    }
}
