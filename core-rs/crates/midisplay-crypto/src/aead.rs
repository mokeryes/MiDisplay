//! Data-plane AEAD sessions: TCP `MDF3` frames and UDP `MDA2` media frames (spec §3.4.2–§3.4.3).
//!
//! Both ChaCha20-Poly1305 and AES-256-GCM are supported ([`CipherSuiteId`]); the AEAD key and nonce
//! layout are identical for both suites.

use core::ops::Range;

use aes_gcm::aead::generic_array::GenericArray;
use aes_gcm::aead::{AeadInPlace, KeyInit};
use aes_gcm::Aes256Gcm;
use chacha20poly1305::ChaCha20Poly1305;
use hkdf::Hkdf;
use sha2::Sha256;
use subtle::ConstantTimeEq;
use zeroize::Zeroizing;

use crate::error::{CryptoError, Result};
use crate::{CipherSuiteId, KeyDirection, ReplayWindow512, SessionKeySlot};

/// `MDF3` header length (also the AEAD AAD).
pub const MDF3_HEADER_LEN: usize = 12;
/// AEAD tag length for `MDF3`.
pub const AEAD_TAG_LEN: usize = 16;
/// Maximum `MDF3` plaintext payload (`1 MiB`).
pub const MDF3_MAX_PLAINTEXT: usize = 1_048_576;
/// Maximum cumulative plaintext bytes per directional key (`2^40`).
pub const MAX_KEY_BYTES: u64 = 1u64 << 40;

/// `MDF3.Flags` bit0: payload is encrypted (always set after the handshake).
pub const MDF3_FLAG_ENC: u8 = 0x01;
/// `MDF3.Flags` bit1: data-plane suite is AES-256-GCM.
pub const MDF3_FLAG_AES: u8 = 0x02;
/// `MDF3.Flags` bit2: migration replay.
pub const MDF3_FLAG_REPLAY: u8 = 0x04;
/// `MDF3.Flags` bit3: `EARLY` (0-RTT) data.
pub const MDF3_FLAG_EARLY: u8 = 0x08;
const MDF3_FLAGS_RESERVED: u8 = 0xF0;

/// `MDA2` full header length (32 B authenticated prefix + 8 B `AuthTag64`).
pub const MDA2_HEADER_LEN: usize = 40;
/// `MDA2` AAD length (`Header[0..32]`).
pub const MDA2_AAD_LEN: usize = 32;
/// Truncated tag length of `MDA2`.
pub const MDA2_TAG_LEN: usize = 8;
/// Largest accepted `MDA2` datagram (IPv6 minimum MTU `1280` minus IPv6+UDP headers `48`).
pub const MDA2_MAX_FRAME_LEN: usize = 1232;
/// Largest accepted `MDA2` payload.
pub const MDA2_MAX_PAYLOAD: usize = MDA2_MAX_FRAME_LEN - MDA2_HEADER_LEN;
/// `MDA2` magic.
pub const MDA2_MAGIC: [u8; 4] = *b"MDA2";

/// HKDF label for UDP media keys.
pub const LABEL_MEDIA: &[u8] = b"md3 media ";
const LABEL_REKEY: &[u8] = b"md3 rekey";

/// HKDF-SHA256 expand to 32 bytes.
pub(crate) fn hkdf_sha256_32(salt: Option<&[u8]>, ikm: &[u8], info: &[u8]) -> Zeroizing<[u8; 32]> {
    let hk = Hkdf::<Sha256>::new(salt, ikm);
    let mut out = Zeroizing::new([0u8; 32]);
    // 32 bytes is far below the 255 * HashLen limit; expansion cannot fail.
    hk.expand(info, &mut *out)
        .expect("HKDF-SHA256 32-byte expand is infallible");
    out
}

/// Derives a directional key: `HKDF-SHA256(salt, ikm, label || dir_byte, 32)`.
///
/// `dir_byte` is `0x01` for initiator→responder and `0x02` for responder→initiator.
pub fn derive_directional_key(
    salt: &[u8],
    ikm: &[u8],
    label: &[u8],
    direction: KeyDirection,
) -> Zeroizing<[u8; 32]> {
    let mut info = Vec::with_capacity(label.len() + 1);
    info.extend_from_slice(label);
    info.push(direction as u8);
    hkdf_sha256_32(Some(salt), ikm, &info)
}

/// Derives the next key in a one-way HKDF ratchet (`0x38 SessionRekey`).
pub fn ratchet_key(key: &[u8; 32]) -> Zeroizing<[u8; 32]> {
    hkdf_sha256_32(None, key, LABEL_REKEY)
}

enum Inner {
    ChaCha(Box<ChaCha20Poly1305>),
    Aes(Box<Aes256Gcm>),
}

impl Inner {
    fn new(suite: CipherSuiteId, key: &[u8; 32]) -> Self {
        let k = GenericArray::from_slice(key);
        match suite {
            CipherSuiteId::ChaCha20Poly1305 => Self::ChaCha(Box::new(ChaCha20Poly1305::new(k))),
            CipherSuiteId::Aes256Gcm => Self::Aes(Box::new(Aes256Gcm::new(k))),
        }
    }

    fn seal(&self, nonce: &[u8; 12], aad: &[u8], buf: &mut [u8]) -> Result<[u8; 16]> {
        let n = GenericArray::from_slice(nonce);
        let tag = match self {
            Self::ChaCha(c) => c.encrypt_in_place_detached(n, aad, buf),
            Self::Aes(c) => c.encrypt_in_place_detached(n, aad, buf),
        }
        .map_err(|_| CryptoError::FrameTooLarge)?;
        let mut out = [0u8; 16];
        out.copy_from_slice(&tag);
        Ok(out)
    }

    fn open(&self, nonce: &[u8; 12], aad: &[u8], buf: &mut [u8], tag: &[u8; 16]) -> Result<()> {
        let n = GenericArray::from_slice(nonce);
        let t = GenericArray::from_slice(tag);
        match self {
            Self::ChaCha(c) => c.decrypt_in_place_detached(n, aad, buf, t),
            Self::Aes(c) => c.decrypt_in_place_detached(n, aad, buf, t),
        }
        .map_err(|_| CryptoError::AuthFail)
    }
}

struct Direction {
    inner: Inner,
    key: Zeroizing<[u8; 32]>,
    counter: u64,
    bytes: u64,
}

impl Direction {
    fn new(suite: CipherSuiteId, key: [u8; 32]) -> Self {
        let key = Zeroizing::new(key);
        Self {
            inner: Inner::new(suite, &key),
            key,
            counter: 0,
            bytes: 0,
        }
    }

    fn check_budget(&self) -> Result<()> {
        if self.counter >= SessionKeySlot::MAX_COUNTER || self.bytes >= MAX_KEY_BYTES {
            Err(CryptoError::RekeyRequired)
        } else {
            Ok(())
        }
    }

    fn mdf3_nonce(counter: u64) -> [u8; 12] {
        let mut n = [0u8; 12];
        n[4..].copy_from_slice(&counter.to_be_bytes());
        n
    }
}

/// Parsed header of an opened in-place `MDF3` frame.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Mdf3Frame {
    pub msg_type: u8,
    pub flags: u8,
    pub stream_id: u16,
    pub seq_low32: u32,
    /// Plaintext range inside the buffer passed to `open_mdf3_in_place`.
    pub payload: Range<usize>,
}

/// An opened `MDF3` message with an owned payload.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Mdf3Message {
    pub msg_type: u8,
    pub flags: u8,
    pub stream_id: u16,
    pub payload: Vec<u8>,
}

/// Bidirectional `MDF3` TCP AEAD session with independent directional keys and counters.
pub struct AeadSession {
    suite: CipherSuiteId,
    send: Direction,
    recv: Direction,
}

impl core::fmt::Debug for AeadSession {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("AeadSession")
            .field("suite", &self.suite)
            .field("send_counter", &self.send.counter)
            .field("recv_counter", &self.recv.counter)
            .field("keys", &"<redacted>")
            .finish()
    }
}

impl AeadSession {
    /// Builds a session from raw 32-byte directional keys (e.g. Noise `Split()` output).
    /// Both counters start at `0`.
    pub fn from_raw_keys(suite: CipherSuiteId, send_key: [u8; 32], recv_key: [u8; 32]) -> Self {
        Self {
            suite,
            send: Direction::new(suite, send_key),
            recv: Direction::new(suite, recv_key),
        }
    }

    /// Active cipher suite.
    pub const fn suite(&self) -> CipherSuiteId {
        self.suite
    }

    /// Next outgoing counter.
    pub const fn send_counter(&self) -> u64 {
        self.send.counter
    }

    /// Next expected incoming counter.
    pub const fn recv_counter(&self) -> u64 {
        self.recv.counter
    }

    /// Overrides the outgoing counter (session resumption / tests).
    ///
    /// Misuse can cause nonce reuse; only call with a value that is strictly above any counter
    /// previously used with the current key.
    pub fn set_send_counter(&mut self, counter: u64) {
        self.send.counter = counter;
    }

    /// Overrides the expected incoming counter (session resumption / tests).
    pub fn set_recv_counter(&mut self, counter: u64) {
        self.recv.counter = counter;
    }

    /// Whether the outgoing key must be rotated.
    pub fn send_needs_rekey(&self) -> bool {
        self.send.check_budget().is_err()
    }

    /// Whether the incoming key must be rotated.
    pub fn recv_needs_rekey(&self) -> bool {
        self.recv.check_budget().is_err()
    }

    /// Replaces the outgoing key with the next HKDF ratchet step and resets counter/byte budget.
    pub fn ratchet_send(&mut self) {
        let next = ratchet_key(&self.send.key);
        self.send = Direction::new(self.suite, *next);
    }

    /// Replaces the incoming key with the next HKDF ratchet step and resets counter/byte budget.
    pub fn ratchet_recv(&mut self) {
        let next = ratchet_key(&self.recv.key);
        self.recv = Direction::new(self.suite, *next);
    }

    /// Seals an `MDF3` frame in place without extra copies.
    ///
    /// `frame` layout on entry: `[12 B reserved header][plaintext_len B plaintext][16 B reserved]`.
    /// Returns the total frame length (`12 + plaintext_len + 16`). `ENC` (and `AES` for the AES
    /// suite) flag bits are set automatically.
    pub fn seal_mdf3_in_place(
        &mut self,
        msg_type: u8,
        flags: u8,
        stream_id: u16,
        frame: &mut [u8],
        plaintext_len: usize,
    ) -> Result<usize> {
        if flags & MDF3_FLAGS_RESERVED != 0 {
            return Err(CryptoError::InvalidHeader);
        }
        if plaintext_len > MDF3_MAX_PLAINTEXT {
            return Err(CryptoError::FrameTooLarge);
        }
        let total = MDF3_HEADER_LEN + plaintext_len + AEAD_TAG_LEN;
        if frame.len() < total {
            return Err(CryptoError::BufferTooSmall);
        }
        self.send.check_budget()?;

        let counter = self.send.counter;
        let mut flags = (flags | MDF3_FLAG_ENC) & !MDF3_FLAG_AES;
        if self.suite == CipherSuiteId::Aes256Gcm {
            flags |= MDF3_FLAG_AES;
        }
        let length = (plaintext_len + AEAD_TAG_LEN) as u32;
        frame[0..4].copy_from_slice(&length.to_be_bytes());
        frame[4] = msg_type;
        frame[5] = flags;
        frame[6..8].copy_from_slice(&stream_id.to_be_bytes());
        frame[8..12].copy_from_slice(&(counter as u32).to_be_bytes());

        let (head, rest) = frame[..total].split_at_mut(MDF3_HEADER_LEN);
        let (payload, tail) = rest.split_at_mut(plaintext_len);
        let tag = self
            .send
            .inner
            .seal(&Direction::mdf3_nonce(counter), head, payload)?;
        tail.copy_from_slice(&tag);

        self.send.counter += 1;
        self.send.bytes += plaintext_len as u64;
        Ok(total)
    }

    /// Convenience wrapper allocating the output frame.
    pub fn seal_mdf3(
        &mut self,
        msg_type: u8,
        flags: u8,
        stream_id: u16,
        plaintext: &[u8],
    ) -> Result<Vec<u8>> {
        let mut frame = vec![0u8; MDF3_HEADER_LEN + plaintext.len() + AEAD_TAG_LEN];
        frame[MDF3_HEADER_LEN..MDF3_HEADER_LEN + plaintext.len()].copy_from_slice(plaintext);
        let n = self.seal_mdf3_in_place(msg_type, flags, stream_id, &mut frame, plaintext.len())?;
        debug_assert_eq!(n, frame.len());
        Ok(frame)
    }

    /// Opens a complete `MDF3` frame in place. On success the plaintext occupies
    /// [`Mdf3Frame::payload`] inside `frame`; the receive counter advances only on success.
    pub fn open_mdf3_in_place(&mut self, frame: &mut [u8]) -> Result<Mdf3Frame> {
        if frame.len() < MDF3_HEADER_LEN + AEAD_TAG_LEN {
            return Err(CryptoError::FrameTooShort);
        }
        self.recv.check_budget()?;
        let length = u32::from_be_bytes([frame[0], frame[1], frame[2], frame[3]]) as usize;
        if length > MDF3_MAX_PLAINTEXT + AEAD_TAG_LEN {
            return Err(CryptoError::FrameTooLarge);
        }
        // The header is AAD: any inconsistency is indistinguishable from tampering.
        if length != frame.len() - MDF3_HEADER_LEN {
            return Err(CryptoError::AuthFail);
        }

        let counter = self.recv.counter;
        let seq_low32 = u32::from_be_bytes([frame[8], frame[9], frame[10], frame[11]]);
        if seq_low32 != counter as u32 {
            return Err(CryptoError::SeqGap {
                expected: counter,
                got: seq_low32,
            });
        }

        let msg_type = frame[4];
        let flags = frame[5];
        let stream_id = u16::from_be_bytes([frame[6], frame[7]]);
        let plaintext_len = length - AEAD_TAG_LEN;

        let (head, rest) = frame.split_at_mut(MDF3_HEADER_LEN);
        let (payload, tail) = rest.split_at_mut(plaintext_len);
        let mut tag = [0u8; AEAD_TAG_LEN];
        tag.copy_from_slice(tail);
        self.recv
            .inner
            .open(&Direction::mdf3_nonce(counter), head, payload, &tag)?;

        if flags & MDF3_FLAGS_RESERVED != 0 || flags & MDF3_FLAG_ENC == 0 {
            return Err(CryptoError::InvalidHeader);
        }
        self.recv.counter += 1;
        self.recv.bytes += plaintext_len as u64;
        Ok(Mdf3Frame {
            msg_type,
            flags,
            stream_id,
            seq_low32,
            payload: MDF3_HEADER_LEN..MDF3_HEADER_LEN + plaintext_len,
        })
    }

    /// Convenience wrapper that copies the frame and returns an owned plaintext.
    pub fn open_mdf3(&mut self, frame: &[u8]) -> Result<Mdf3Message> {
        let mut buf = frame.to_vec();
        let opened = self.open_mdf3_in_place(&mut buf)?;
        Ok(Mdf3Message {
            msg_type: opened.msg_type,
            flags: opened.flags,
            stream_id: opened.stream_id,
            payload: buf[opened.payload].to_vec(),
        })
    }
}

/// Result of opening a `MDA2` datagram in place.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Mda2Opened {
    /// Plaintext range inside the datagram buffer.
    pub payload: Range<usize>,
    /// Extended replay sequence `(sync_epoch << 32) | seq32`.
    pub seq64: u64,
}

/// Unidirectional UDP media AEAD (`MDA2`) bound to one `media_key_dir`.
pub struct MediaAead {
    suite: CipherSuiteId,
    inner: Inner,
}

impl core::fmt::Debug for MediaAead {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("MediaAead")
            .field("suite", &self.suite)
            .field("key", &"<redacted>")
            .finish()
    }
}

impl MediaAead {
    /// Builds from a raw 32-byte directional media key.
    pub fn from_raw_key(suite: CipherSuiteId, key: [u8; 32]) -> Self {
        let key = Zeroizing::new(key);
        Self {
            suite,
            inner: Inner::new(suite, &key),
        }
    }

    /// Active cipher suite.
    pub const fn suite(&self) -> CipherSuiteId {
        self.suite
    }

    fn validate_header(header: &[u8]) -> Result<()> {
        // Magic "MDA2"; Ver = 0b10; E (encrypted) bit must be 1.
        if header[0..4] != MDA2_MAGIC || (header[4] >> 6) != 0b10 || header[4] & 0x10 == 0 {
            return Err(CryptoError::InvalidHeader);
        }
        Ok(())
    }

    /// 96-bit nonce: `SourceHostShortId(4) || SyncEpoch(2) || StreamKind(1) || 0x00 || SeqNum(4)`.
    fn nonce(header: &[u8]) -> [u8; 12] {
        let mut n = [0u8; 12];
        n[0..4].copy_from_slice(&header[8..12]);
        n[4..6].copy_from_slice(&header[28..30]);
        n[6] = header[5];
        n[7] = 0;
        n[8..12].copy_from_slice(&header[12..16]);
        n
    }

    fn seq32(header: &[u8]) -> u32 {
        u32::from_be_bytes([header[12], header[13], header[14], header[15]])
    }

    fn seq64(header: &[u8]) -> u64 {
        (u64::from(u16::from_be_bytes([header[28], header[29]])) << 32)
            | u64::from(Self::seq32(header))
    }

    /// Seals a `MDA2` datagram in place.
    ///
    /// `frame` layout: `[0..32]` fully populated header prefix, `[32..40]` reserved for the tag,
    /// `[40..40+payload_len]` plaintext. Returns the datagram length.
    pub fn seal_mda2_in_place(&self, frame: &mut [u8], payload_len: usize) -> Result<usize> {
        let total = MDA2_HEADER_LEN + payload_len;
        if payload_len > MDA2_MAX_PAYLOAD {
            return Err(CryptoError::FrameTooLarge);
        }
        if frame.len() < total {
            return Err(CryptoError::BufferTooSmall);
        }
        Self::validate_header(&frame[..MDA2_AAD_LEN])?;
        if Self::seq32(&frame[..MDA2_AAD_LEN]) >= SessionKeySlot::MAX_COUNTER as u32 {
            return Err(CryptoError::RekeyRequired);
        }
        let nonce = Self::nonce(&frame[..MDA2_AAD_LEN]);
        let (head, payload) = frame[..total].split_at_mut(MDA2_HEADER_LEN);
        let (aad, tag_slot) = head.split_at_mut(MDA2_AAD_LEN);
        let tag = self.inner.seal(&nonce, aad, payload)?;
        tag_slot.copy_from_slice(&tag[..MDA2_TAG_LEN]);
        Ok(total)
    }

    /// Convenience wrapper: seals `payload` behind the 32-byte header prefix.
    pub fn seal_mda2(&self, header: &[u8; MDA2_AAD_LEN], payload: &[u8]) -> Result<Vec<u8>> {
        let mut frame = vec![0u8; MDA2_HEADER_LEN + payload.len()];
        frame[..MDA2_AAD_LEN].copy_from_slice(header);
        frame[MDA2_HEADER_LEN..].copy_from_slice(payload);
        self.seal_mda2_in_place(&mut frame, payload.len())?;
        Ok(frame)
    }

    /// Opens a `MDA2` datagram in place.
    ///
    /// The 64-bit truncated tag is verified in constant time. `replay` is consulted read-only
    /// before the AEAD check and **only advanced after authentication succeeded**.
    /// On failure the payload bytes are left as received.
    pub fn open_mda2_in_place(
        &self,
        frame: &mut [u8],
        replay: &mut ReplayWindow512,
    ) -> Result<Mda2Opened> {
        if frame.len() < MDA2_HEADER_LEN {
            return Err(CryptoError::FrameTooShort);
        }
        if frame.len() > MDA2_MAX_FRAME_LEN {
            return Err(CryptoError::FrameTooLarge);
        }
        Self::validate_header(&frame[..MDA2_AAD_LEN])?;
        if Self::seq32(&frame[..MDA2_AAD_LEN]) >= SessionKeySlot::MAX_COUNTER as u32 {
            return Err(CryptoError::RekeyRequired);
        }
        let seq64 = Self::seq64(&frame[..MDA2_AAD_LEN]);
        if !replay.would_accept(seq64) {
            return Err(CryptoError::ReplayRejected);
        }

        let nonce = Self::nonce(&frame[..MDA2_AAD_LEN]);
        let payload_len = frame.len() - MDA2_HEADER_LEN;
        let (head, payload) = frame.split_at_mut(MDA2_HEADER_LEN);
        let (aad, rx_tag) = head.split_at_mut(MDA2_AAD_LEN);

        // The 64-bit truncated tag cannot be fed to a standard AEAD `open`. Both suites are a
        // stream cipher + MAC over the ciphertext, so: (1) encrypting the received ciphertext
        // yields the plaintext (keystream XOR), (2) re-encrypting that plaintext on a scratch copy
        // reproduces the ciphertext together with the full 128-bit tag over it.
        let mut scratch = [0u8; MDA2_MAX_PAYLOAD];
        let scratch = &mut scratch[..payload_len];
        scratch.copy_from_slice(payload);
        // Step 1 on the scratch copy: scratch = plaintext candidate.
        self.inner.seal(&nonce, aad, scratch)?;
        // Keep the plaintext candidate in `payload`, then re-encrypt the scratch copy.
        let ciphertext_backup_ok = {
            payload.copy_from_slice(scratch);
            let tag = self.inner.seal(&nonce, aad, scratch)?;
            // `scratch` now equals the received ciphertext again.
            let ok: bool = tag[..MDA2_TAG_LEN].ct_eq(rx_tag).into();
            ok
        };
        if !ciphertext_backup_ok {
            // Restore the received ciphertext and drop the forged plaintext candidate.
            payload.copy_from_slice(scratch);
            return Err(CryptoError::AuthFail);
        }
        if !replay.check_and_set(seq64) {
            payload.copy_from_slice(scratch);
            return Err(CryptoError::ReplayRejected);
        }
        Ok(Mda2Opened {
            payload: MDA2_HEADER_LEN..MDA2_HEADER_LEN + payload_len,
            seq64,
        })
    }

    /// Convenience wrapper returning the owned plaintext payload.
    pub fn open_mda2(&self, datagram: &[u8], replay: &mut ReplayWindow512) -> Result<Vec<u8>> {
        let mut buf = datagram.to_vec();
        let opened = self.open_mda2_in_place(&mut buf, replay)?;
        Ok(buf[opened.payload].to_vec())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn key_00_1f() -> [u8; 32] {
        let mut k = [0u8; 32];
        for (i, b) in k.iter_mut().enumerate() {
            *b = i as u8;
        }
        k
    }

    fn hex(s: &str) -> Vec<u8> {
        let s: String = s.split_whitespace().collect();
        (0..s.len() / 2)
            .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
            .collect()
    }

    // Golden vector G3 (docs/RUST_CORE_SPEC.md §3.5.2).
    const G3_FRAME1: &str = "000000260101000000000001127e08aa7c799a401c46481982222e2426c60f70fecc1a1d3a5dcc42138173ce9a4808f82135";
    const G3_FRAME2: &str = "0000002935010000000000024dcab0f70865164ecd3eb8cdcdf0491827f31ace1184e9ed8441e115e4d7466a995861bd77893fc8d7";

    fn g3_plain2() -> Vec<u8> {
        let mut p = vec![0u8];
        p.extend_from_slice(&9_000_000_000i64.to_be_bytes());
        p.extend_from_slice(&[0u8; 16]);
        p
    }

    #[test]
    fn g3_mdf3_seal_matches_golden_vector() {
        let mut tx =
            AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, key_00_1f(), [0; 32]);
        tx.set_send_counter(1);
        let p1 = hex("7b2274734d73223a313736363136393636373030307d");
        assert_eq!(p1.len(), 22);
        let f1 = tx.seal_mdf3(0x01, 0x01, 0, &p1).unwrap();
        assert_eq!(f1, hex(G3_FRAME1));
        let p2 = g3_plain2();
        assert_eq!(p2.len(), 25);
        let f2 = tx.seal_mdf3(0x35, 0x01, 0, &p2).unwrap();
        assert_eq!(f2, hex(G3_FRAME2));
    }

    #[test]
    fn g3_mdf3_open_matches_golden_vector() {
        let mut rx =
            AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [0; 32], key_00_1f());
        rx.set_recv_counter(1);
        let m1 = rx.open_mdf3(&hex(G3_FRAME1)).unwrap();
        assert_eq!(m1.msg_type, 0x01);
        assert_eq!(
            m1.payload,
            hex("7b2274734d73223a313736363136393636373030307d")
        );
        let m2 = rx.open_mdf3(&hex(G3_FRAME2)).unwrap();
        assert_eq!(m2.msg_type, 0x35);
        assert_eq!(m2.payload, g3_plain2());
        assert_eq!(rx.recv_counter(), 3);
    }

    #[test]
    fn mdf3_any_header_or_tag_bit_flip_is_rejected() {
        let frame = hex(G3_FRAME1);
        for bit in 0..(frame.len() * 8) {
            // Skip ciphertext bits: they are covered by the tag too, but keep the test focused.
            let mut bad = frame.clone();
            bad[bit / 8] ^= 1 << (bit % 8);
            let mut rx =
                AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [0; 32], key_00_1f());
            rx.set_recv_counter(1);
            let err = rx.open_mdf3(&bad).unwrap_err();
            let in_seq_field = (8..12).contains(&(bit / 8));
            if in_seq_field {
                assert!(
                    matches!(err, CryptoError::SeqGap { .. }),
                    "bit {bit}: {err:?}"
                );
            } else {
                assert!(
                    matches!(err, CryptoError::AuthFail | CryptoError::FrameTooLarge),
                    "bit {bit}: {err:?}"
                );
            }
            // Failed open must not advance the counter.
            assert_eq!(rx.recv_counter(), 1);
        }
    }

    #[test]
    fn mdf3_roundtrip_both_suites_and_in_place() {
        for suite in [CipherSuiteId::ChaCha20Poly1305, CipherSuiteId::Aes256Gcm] {
            let ka = [0x11u8; 32];
            let kb = [0x22u8; 32];
            let mut a = AeadSession::from_raw_keys(suite, ka, kb);
            let mut b = AeadSession::from_raw_keys(suite, kb, ka);
            for i in 0..5u16 {
                let msg = vec![i as u8; 100 + i as usize];
                let mut buf = vec![0u8; MDF3_HEADER_LEN + msg.len() + AEAD_TAG_LEN];
                buf[MDF3_HEADER_LEN..MDF3_HEADER_LEN + msg.len()].copy_from_slice(&msg);
                let n = a
                    .seal_mdf3_in_place(0x40, MDF3_FLAG_EARLY, i, &mut buf, msg.len())
                    .unwrap();
                assert_eq!(n, buf.len());
                let flags_expected = MDF3_FLAG_ENC
                    | MDF3_FLAG_EARLY
                    | if suite == CipherSuiteId::Aes256Gcm {
                        MDF3_FLAG_AES
                    } else {
                        0
                    };
                assert_eq!(buf[5], flags_expected);
                let opened = b.open_mdf3_in_place(&mut buf).unwrap();
                assert_eq!(opened.stream_id, i);
                assert_eq!(opened.seq_low32, u32::from(i));
                assert_eq!(&buf[opened.payload], &msg[..]);
            }
            // Replaying an old frame is a sequence gap.
            let f = a.seal_mdf3(0x01, 0, 0, b"x").unwrap();
            let mut replay = f.clone();
            b.open_mdf3_in_place(&mut replay).unwrap();
            assert!(matches!(b.open_mdf3(&f), Err(CryptoError::SeqGap { .. })));
        }
    }

    #[test]
    fn mdf3_directions_are_independent() {
        let mut a = AeadSession::from_raw_keys(CipherSuiteId::Aes256Gcm, [1; 32], [2; 32]);
        let mut a2 = AeadSession::from_raw_keys(CipherSuiteId::Aes256Gcm, [1; 32], [2; 32]);
        let frame = a.seal_mdf3(0x01, 0, 0, b"hi").unwrap();
        // A frame sealed with the send key must not open with the receive key of the same side.
        assert_eq!(a2.open_mdf3(&frame), Err(CryptoError::AuthFail));
    }

    #[test]
    fn mdf3_rekey_thresholds() {
        let mut s = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [3; 32], [3; 32]);
        s.set_send_counter(1u64 << 31);
        assert!(s.send_needs_rekey());
        assert_eq!(
            s.seal_mdf3(0x01, 0, 0, b"x").unwrap_err(),
            CryptoError::RekeyRequired
        );
        s.set_send_counter((1u64 << 31) - 1);
        assert!(s.seal_mdf3(0x01, 0, 0, b"x").is_ok());
        assert_eq!(
            s.seal_mdf3(0x01, 0, 0, b"x").unwrap_err(),
            CryptoError::RekeyRequired
        );

        // Byte budget.
        let mut s = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [3; 32], [3; 32]);
        s.send.bytes = MAX_KEY_BYTES;
        assert_eq!(
            s.seal_mdf3(0x01, 0, 0, b"x").unwrap_err(),
            CryptoError::RekeyRequired
        );
        // Receive side too.
        let mut r = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [3; 32], [3; 32]);
        r.set_recv_counter(1u64 << 31);
        assert_eq!(
            r.open_mdf3(&[0u8; 40]).unwrap_err(),
            CryptoError::RekeyRequired
        );
        // Ratchet resets budgets and both sides stay in sync.
        let mut a = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [5; 32], [6; 32]);
        let mut b = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [6; 32], [5; 32]);
        a.set_send_counter(1u64 << 31);
        assert!(a.send_needs_rekey());
        a.ratchet_send();
        b.ratchet_recv();
        assert!(!a.send_needs_rekey());
        let f = a.seal_mdf3(0x01, 0, 0, b"after rekey").unwrap();
        assert_eq!(b.open_mdf3(&f).unwrap().payload, b"after rekey");
    }

    #[test]
    fn mdf3_buffer_and_size_errors() {
        let mut s = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, [3; 32], [3; 32]);
        let mut small = [0u8; 20];
        assert_eq!(
            s.seal_mdf3_in_place(1, 0, 0, &mut small, 10).unwrap_err(),
            CryptoError::BufferTooSmall
        );
        assert_eq!(
            s.seal_mdf3_in_place(1, 0xF0, 0, &mut small, 0).unwrap_err(),
            CryptoError::InvalidHeader
        );
        assert_eq!(
            s.open_mdf3(&[0u8; 10]).unwrap_err(),
            CryptoError::FrameTooShort
        );
    }

    // Golden vector G4 (docs/RUST_CORE_SPEC.md §3.5.2).
    fn g4_header() -> [u8; 32] {
        let mut h = [0u8; 32];
        h.copy_from_slice(&hex(
            "4d444132 98 01 00f0 4679ad09 00001f40 00000001b10daed2 00014c08 0003 11 01",
        ));
        h
    }

    #[test]
    fn g4_mda2_seal_matches_golden_vector() {
        let aead = MediaAead::from_raw_key(CipherSuiteId::ChaCha20Poly1305, key_00_1f());
        let frame = aead.seal_mda2(&g4_header(), &[0u8; 960]).unwrap();
        assert_eq!(frame.len(), 1000);
        assert_eq!(&frame[..32], &g4_header());
        assert_eq!(&frame[32..40], &hex("c432588159a9965d")[..]);
        assert_eq!(&frame[40..56], &hex("7dd526476a9d48f4a25366220c343a77")[..]);

        let mut win = ReplayWindow512::new();
        let pt = aead.open_mda2(&frame, &mut win).unwrap();
        assert_eq!(pt, vec![0u8; 960]);
    }

    #[test]
    fn mda2_open_rejects_tamper_and_only_advances_window_after_auth() {
        let aead = MediaAead::from_raw_key(CipherSuiteId::Aes256Gcm, [9; 32]);
        let frame = aead.seal_mda2(&g4_header(), &[7u8; 960]).unwrap();
        let mut win = ReplayWindow512::new();

        // Tampered frames (header, tag, payload) must fail and must NOT advance the window.
        for idx in [5usize, 13, 28, 33, 39, 40, 500, 999] {
            let mut bad = frame.clone();
            bad[idx] ^= 0x01;
            let before = win.clone();
            let err = aead.open_mda2(&bad, &mut win).unwrap_err();
            assert!(
                matches!(err, CryptoError::AuthFail | CryptoError::InvalidHeader),
                "idx {idx}: {err:?}"
            );
            assert_eq!(win, before, "window advanced on forged packet (idx {idx})");
        }
        // Failed open leaves the buffer as received.
        let mut bad = frame.clone();
        bad[600] ^= 0x80;
        let snapshot = bad.clone();
        assert!(aead
            .open_mda2_in_place(&mut bad, &mut ReplayWindow512::new())
            .is_err());
        assert_eq!(bad, snapshot);

        // Genuine frame accepted once, replay rejected.
        assert_eq!(aead.open_mda2(&frame, &mut win).unwrap(), vec![7u8; 960]);
        assert_eq!(
            aead.open_mda2(&frame, &mut win).unwrap_err(),
            CryptoError::ReplayRejected
        );
        // Wrong key fails.
        let other = MediaAead::from_raw_key(CipherSuiteId::Aes256Gcm, [8; 32]);
        assert_eq!(
            other
                .open_mda2(&frame, &mut ReplayWindow512::new())
                .unwrap_err(),
            CryptoError::AuthFail
        );
    }

    #[test]
    fn mda2_dtx_empty_payload_and_epoch_extension() {
        let aead = MediaAead::from_raw_key(CipherSuiteId::ChaCha20Poly1305, [4; 32]);
        let mut h = g4_header();
        h[4] = 0xB8; // D=1 E=1 Ch=2 Cdc=0
        let frame = aead.seal_mda2(&h, &[]).unwrap();
        assert_eq!(frame.len(), 40);
        let mut win = ReplayWindow512::new();
        let mut buf = frame.clone();
        let opened = aead.open_mda2_in_place(&mut buf, &mut win).unwrap();
        assert!(opened.payload.is_empty());
        assert_eq!(opened.seq64, (3u64 << 32) | 0x1F40);

        // Same seq32 with a bumped SyncEpoch is a different nonce and a fresh replay slot.
        let mut h2 = h;
        h2[28..30].copy_from_slice(&4u16.to_be_bytes());
        let f2 = aead.seal_mda2(&h2, &[]).unwrap();
        assert_ne!(&f2[32..40], &frame[32..40]);
        aead.open_mda2(&f2, &mut win).unwrap();
    }

    #[test]
    fn mda2_header_validation_and_rekey_limit() {
        let aead = MediaAead::from_raw_key(CipherSuiteId::ChaCha20Poly1305, [4; 32]);
        let mut h = g4_header();
        h[4] &= !0x10; // E = 0
        assert_eq!(
            aead.seal_mda2(&h, &[0; 4]).unwrap_err(),
            CryptoError::InvalidHeader
        );
        let mut h = g4_header();
        h[0] = b'X';
        assert_eq!(
            aead.seal_mda2(&h, &[0; 4]).unwrap_err(),
            CryptoError::InvalidHeader
        );
        let mut h = g4_header();
        h[12..16].copy_from_slice(&0x8000_0000u32.to_be_bytes());
        assert_eq!(
            aead.seal_mda2(&h, &[0; 4]).unwrap_err(),
            CryptoError::RekeyRequired
        );
        assert_eq!(
            aead.seal_mda2(&g4_header(), &vec![0; MDA2_MAX_PAYLOAD + 1])
                .unwrap_err(),
            CryptoError::FrameTooLarge
        );
        let mut win = ReplayWindow512::new();
        assert_eq!(
            aead.open_mda2(&[0u8; 39], &mut win).unwrap_err(),
            CryptoError::FrameTooShort
        );
    }

    #[test]
    fn media_key_derivation_is_directional() {
        let hash = [0x5Au8; 32];
        let secret = [0xA5u8; 32];
        let a = derive_directional_key(
            &hash,
            &secret,
            LABEL_MEDIA,
            KeyDirection::InitiatorToResponder,
        );
        let b = derive_directional_key(
            &hash,
            &secret,
            LABEL_MEDIA,
            KeyDirection::ResponderToInitiator,
        );
        assert_ne!(*a, *b);
        let a2 = derive_directional_key(
            &hash,
            &secret,
            LABEL_MEDIA,
            KeyDirection::InitiatorToResponder,
        );
        assert_eq!(*a, *a2);
    }
}
