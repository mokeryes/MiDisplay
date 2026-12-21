//! `TcpStreamFramer`: exact `MDH2` handshake cut with sticky-byte hand-over to the `MDF3` /
//! `EARLY` / v2 plaintext frame decoders (RUST_CORE_SPEC §3.4.2, §3.4.4).
//!
//! The framer owns an unconsumed-byte buffer. It cuts **exactly** one `MDH2` frame
//! (`8 + len` bytes) and never reads ahead of it: any bytes that followed in the same TCP
//! segment (typically the first `EARLY` ticket-resume packet) stay buffered and are fed to the
//! frame decoder selected by [`TcpStreamFramer::begin_encrypted`] /
//! [`TcpStreamFramer::begin_plain_v2`].

use crate::error::{NetError, NetResult};
use crate::mdh2::{encode_mdh2_frame, parse_mdh2_header, MDH2_HEADER_LEN};
use midisplay_crypto::aead::{
    Mdf3Message, AEAD_TAG_LEN, MDF3_FLAG_AES, MDF3_FLAG_EARLY, MDF3_FLAG_ENC, MDF3_FLAG_REPLAY,
    MDF3_HEADER_LEN, MDF3_MAX_PLAINTEXT,
};
use midisplay_crypto::{is_msg_type_allowed_in_early, AeadSession};
use midisplay_proto::{Mdf3FrameHeader, MAGIC_HANDSHAKE_V2};

/// Reserved `MDF3` flag bits (bit4–7) that must be zero.
const MDF3_FLAGS_RESERVED: u8 = 0xF0;

/// One complete `MDH2` frame cut from the stream.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HandshakeFrame {
    /// JSON body.
    pub json: Vec<u8>,
    /// Complete frame bytes including the 8-byte header (input to the Noise prologue hash).
    pub raw: Vec<u8>,
}

/// One complete, still sealed `MDF3` frame (12-byte header + ciphertext + 16-byte tag).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RawMdf3Frame {
    pub header: Mdf3FrameHeader,
    pub bytes: Vec<u8>,
}

impl RawMdf3Frame {
    /// Whether the frame carries the `EARLY` (0-RTT) flag.
    pub fn is_early(&self) -> bool {
        self.header.flags & MDF3_FLAG_EARLY != 0
    }

    /// Authenticates and decrypts with `session` (advances its receive counter on success).
    ///
    /// For `EARLY` frames callers pass the session built from the ticket `early_key`.
    pub fn open(&self, session: &mut AeadSession) -> NetResult<Mdf3Message> {
        let msg = session.open_mdf3(&self.bytes)?;
        if msg.flags & MDF3_FLAG_EARLY != 0 && !is_msg_type_allowed_in_early(msg.msg_type) {
            return Err(NetError::EarlyForbidden(msg.msg_type));
        }
        Ok(msg)
    }
}

/// One complete v2 plaintext frame (`PeerPlaintextFrame`: 12-byte header + payload).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PlainFrame {
    /// `header.length` is the payload length (no AEAD tag).
    pub header: Mdf3FrameHeader,
    pub payload: Vec<u8>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FramerStage {
    /// Expecting `MDH2` frames.
    Handshake,
    /// Expecting sealed `MDF3` frames (incl. `EARLY`).
    Encrypted,
    /// Expecting v2 plaintext frames.
    PlainV2,
}

/// Stream framer with unconsumed-byte buffer (see module docs).
#[derive(Debug)]
pub struct TcpStreamFramer {
    buf: Vec<u8>,
    start: usize,
    stage: FramerStage,
    early_open: bool,
    poisoned: bool,
}

impl Default for TcpStreamFramer {
    fn default() -> Self {
        Self::new()
    }
}

impl TcpStreamFramer {
    /// New framer in the [`FramerStage::Handshake`] stage.
    pub fn new() -> Self {
        Self {
            buf: Vec::new(),
            start: 0,
            stage: FramerStage::Handshake,
            early_open: true,
            poisoned: false,
        }
    }

    /// Appends freshly received bytes.
    pub fn push(&mut self, bytes: &[u8]) {
        if self.start > 0 && self.start >= self.buf.len() / 2 {
            self.buf.drain(..self.start);
            self.start = 0;
        }
        self.buf.extend_from_slice(bytes);
    }

    /// Number of buffered, not yet consumed bytes.
    pub fn buffered_len(&self) -> usize {
        self.buf.len() - self.start
    }

    /// Current stage.
    pub fn stage(&self) -> FramerStage {
        self.stage
    }

    /// Whether a fatal error poisoned the framer.
    pub fn is_closed(&self) -> bool {
        self.poisoned
    }

    /// Hands the unconsumed bytes over to the caller (e.g. a different decoder).
    pub fn take_remaining(&mut self) -> Vec<u8> {
        let rest = self.buf.split_off(self.start);
        self.buf.clear();
        self.start = 0;
        rest
    }

    /// Switches to sealed `MDF3` decoding; buffered sticky bytes are kept.
    pub fn begin_encrypted(&mut self) {
        self.stage = FramerStage::Encrypted;
        self.early_open = true;
    }

    /// Switches to v2 plaintext frame decoding; buffered sticky bytes are kept.
    pub fn begin_plain_v2(&mut self) {
        self.stage = FramerStage::PlainV2;
    }

    fn avail(&self) -> &[u8] {
        &self.buf[self.start..]
    }

    fn consume(&mut self, n: usize) -> Vec<u8> {
        let out = self.buf[self.start..self.start + n].to_vec();
        self.start += n;
        if self.start == self.buf.len() {
            self.buf.clear();
            self.start = 0;
        }
        out
    }

    fn check_stage(&self, want: FramerStage) -> NetResult<()> {
        if self.poisoned {
            return Err(NetError::FramerClosed);
        }
        if self.stage != want {
            return Err(NetError::WrongStage);
        }
        Ok(())
    }

    fn poison<T>(&mut self, e: NetError) -> NetResult<T> {
        self.poisoned = true;
        self.buf.clear();
        self.start = 0;
        Err(e)
    }

    /// Cuts the next `MDH2` frame. Consumes exactly `8 + len` bytes.
    pub fn next_handshake_frame(&mut self) -> NetResult<Option<HandshakeFrame>> {
        self.check_stage(FramerStage::Handshake)?;
        let avail = self.avail();
        if avail.len() < MDH2_HEADER_LEN {
            let n = avail.len().min(4);
            if avail[..n] != MAGIC_HANDSHAKE_V2[..n] {
                let mut m = [0u8; 4];
                m[..n].copy_from_slice(&avail[..n]);
                return self.poison(NetError::InvalidMagic(m));
            }
            return Ok(None);
        }
        let len = match parse_mdh2_header(avail) {
            Ok(l) => l,
            Err(e) => return self.poison(e),
        };
        let total = MDH2_HEADER_LEN + len;
        if avail.len() < total {
            return Ok(None);
        }
        let raw = self.consume(total);
        let json = raw[MDH2_HEADER_LEN..].to_vec();
        Ok(Some(HandshakeFrame { json, raw }))
    }

    /// Cuts the next sealed `MDF3` frame and validates its header, enforcing the `EARLY`
    /// whitelist ([`is_msg_type_allowed_in_early`]) before any payload is processed.
    pub fn next_raw_frame(&mut self) -> NetResult<Option<RawMdf3Frame>> {
        self.check_stage(FramerStage::Encrypted)?;
        let avail = self.avail();
        if avail.len() < MDF3_HEADER_LEN {
            return Ok(None);
        }
        let header = match Mdf3FrameHeader::decode(avail) {
            Ok(h) => h,
            Err(e) => return self.poison(e.into()),
        };
        let length = header.length as usize;
        if length < AEAD_TAG_LEN {
            return self.poison(NetError::InvalidFrameHeader);
        }
        if header.flags & MDF3_FLAGS_RESERVED != 0 || header.flags & MDF3_FLAG_ENC == 0 {
            return self.poison(NetError::InvalidFrameHeader);
        }
        if length > MDF3_MAX_PLAINTEXT + AEAD_TAG_LEN {
            return self.poison(NetError::InvalidLength(length));
        }
        if header.flags & MDF3_FLAG_EARLY != 0 {
            if !self.early_open {
                return self.poison(NetError::EarlyAfterEstablished);
            }
            if !is_msg_type_allowed_in_early(header.msg_type) {
                return self.poison(NetError::EarlyForbidden(header.msg_type));
            }
        }
        let total = MDF3_HEADER_LEN + length;
        if avail.len() < total {
            return Ok(None);
        }
        if header.flags & MDF3_FLAG_EARLY == 0 {
            self.early_open = false;
        }
        let bytes = self.consume(total);
        Ok(Some(RawMdf3Frame { header, bytes }))
    }

    /// Cuts and opens the next `MDF3` frame with `session`. Any failure poisons the framer
    /// (TCP is ordered: a bad frame means a desynchronised or attacked stream).
    pub fn next_message(&mut self, session: &mut AeadSession) -> NetResult<Option<Mdf3Message>> {
        let Some(raw) = self.next_raw_frame()? else {
            return Ok(None);
        };
        match raw.open(session) {
            Ok(m) => Ok(Some(m)),
            Err(e) => self.poison(e),
        }
    }

    /// Cuts the next v2 plaintext frame.
    pub fn next_plain_frame(&mut self) -> NetResult<Option<PlainFrame>> {
        self.check_stage(FramerStage::PlainV2)?;
        let avail = self.avail();
        if avail.len() < MDF3_HEADER_LEN {
            return Ok(None);
        }
        let header = match Mdf3FrameHeader::decode(avail) {
            Ok(h) => h,
            Err(e) => return self.poison(e.into()),
        };
        let length = header.length as usize;
        if length > MDF3_MAX_PLAINTEXT {
            return self.poison(NetError::InvalidLength(length));
        }
        let total = MDF3_HEADER_LEN + length;
        if avail.len() < total {
            return Ok(None);
        }
        let bytes = self.consume(total);
        Ok(Some(PlainFrame {
            header,
            payload: bytes[MDF3_HEADER_LEN..].to_vec(),
        }))
    }
}

/// Seals one `MDF3` frame (flags: `ENC`/`AES` are set automatically).
pub fn seal_mdf3_frame(
    session: &mut AeadSession,
    msg_type: u8,
    flags: u8,
    stream_id: u16,
    payload: &[u8],
) -> NetResult<Vec<u8>> {
    Ok(session.seal_mdf3(msg_type, flags, stream_id, payload)?)
}

/// Seals an `EARLY` frame, refusing non-idempotent message types on the sending side too.
pub fn seal_early_frame(
    session: &mut AeadSession,
    msg_type: u8,
    stream_id: u16,
    payload: &[u8],
) -> NetResult<Vec<u8>> {
    if !is_msg_type_allowed_in_early(msg_type) {
        return Err(NetError::EarlyForbidden(msg_type));
    }
    seal_mdf3_frame(session, msg_type, MDF3_FLAG_EARLY, stream_id, payload)
}

/// Encodes one v2 plaintext frame (`PeerPlaintextFrame`).
pub fn encode_plain_v2_frame(
    msg_type: u8,
    flags: u8,
    stream_id: u16,
    seq: u32,
    payload: &[u8],
) -> NetResult<Vec<u8>> {
    if payload.len() > MDF3_MAX_PLAINTEXT {
        return Err(NetError::InvalidLength(payload.len()));
    }
    let hdr = Mdf3FrameHeader {
        length: payload.len() as u32,
        msg_type,
        flags,
        stream_id,
        seq_low32: seq,
    };
    let mut out = Vec::with_capacity(MDF3_HEADER_LEN + payload.len());
    out.extend_from_slice(&hdr.encode_to_array()?);
    out.extend_from_slice(payload);
    Ok(out)
}

/// Re-exported for convenience: flag bits used by the framer.
pub const FLAG_ENC: u8 = MDF3_FLAG_ENC;
pub const FLAG_AES: u8 = MDF3_FLAG_AES;
pub const FLAG_REPLAY: u8 = MDF3_FLAG_REPLAY;
pub const FLAG_EARLY: u8 = MDF3_FLAG_EARLY;

/// Convenience: builds a full `MDH2` frame for a JSON text (used by tests and the runtime).
pub fn handshake_frame_for(json: &str) -> NetResult<Vec<u8>> {
    encode_mdh2_frame(json.as_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_crypto::CipherSuiteId;

    fn pair() -> (AeadSession, AeadSession) {
        let k1 = [0x11u8; 32];
        let k2 = [0x22u8; 32];
        (
            AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k1, k2),
            AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k2, k1),
        )
    }

    fn hello() -> Vec<u8> {
        encode_mdh2_frame(br#"{"type":"client_hello","v":2}"#).unwrap()
    }

    #[test]
    fn sticky_first_packet_after_mdh2_is_drained_into_early_decoder() {
        let (mut a, mut b) = pair();
        let early = seal_early_frame(&mut a, 0x01, 0, b"{\"tsMs\":1}").unwrap();
        let follow = seal_mdf3_frame(&mut a, 0x10, 0, 0, b"topology").unwrap();
        let mut stream = hello();
        let hello_len = stream.len();
        stream.extend_from_slice(&early);
        stream.extend_from_slice(&follow);

        let mut f = TcpStreamFramer::new();
        f.push(&stream);
        let hs = f.next_handshake_frame().unwrap().unwrap();
        assert_eq!(hs.raw.len(), hello_len);
        assert_eq!(hs.raw, stream[..hello_len]);
        assert_eq!(hs.json, br#"{"type":"client_hello","v":2}"#);
        // exactly the sticky bytes remain
        assert_eq!(f.buffered_len(), early.len() + follow.len());
        // handshake stage no longer applies once switched
        f.begin_encrypted();
        let m1 = f.next_message(&mut b).unwrap().unwrap();
        assert_eq!((m1.msg_type, m1.flags & FLAG_EARLY), (0x01, FLAG_EARLY));
        assert_eq!(m1.payload, b"{\"tsMs\":1}");
        let m2 = f.next_message(&mut b).unwrap().unwrap();
        assert_eq!(
            (m2.msg_type, m2.payload.as_slice()),
            (0x10, &b"topology"[..])
        );
        assert!(f.next_message(&mut b).unwrap().is_none());
        assert_eq!(f.buffered_len(), 0);
    }

    #[test]
    fn handshake_cut_is_exact_even_if_next_handshake_frame_is_sticky() {
        let mut f = TcpStreamFramer::new();
        let mut s = hello();
        let l = s.len();
        s.extend_from_slice(&hello());
        f.push(&s);
        let a = f.next_handshake_frame().unwrap().unwrap();
        assert_eq!(a.raw.len(), l);
        assert_eq!(f.buffered_len(), l);
        assert!(f.next_handshake_frame().unwrap().is_some());
        assert!(f.next_handshake_frame().unwrap().is_none());
    }

    #[test]
    fn every_split_point_and_byte_by_byte_feeding_decodes_identically() {
        let (mut a, _) = pair();
        let mut stream = hello();
        for i in 0..4u8 {
            stream.extend_from_slice(&seal_mdf3_frame(&mut a, 0x10 + i, 0, 0, &[i; 40]).unwrap());
        }
        for split in 0..=stream.len() {
            let (_, mut b) = pair();
            let mut f = TcpStreamFramer::new();
            f.push(&stream[..split]);
            let mut got_hello = f.next_handshake_frame().unwrap();
            f.push(&stream[split..]);
            if got_hello.is_none() {
                got_hello = f.next_handshake_frame().unwrap();
            }
            assert!(got_hello.is_some(), "split {split}");
            f.begin_encrypted();
            let mut n = 0;
            while let Some(m) = f.next_message(&mut b).unwrap() {
                assert_eq!(m.msg_type, 0x10 + n);
                n += 1;
            }
            assert_eq!(n, 4, "split {split}");
        }
        // byte-by-byte
        let (_, mut b) = pair();
        let mut f = TcpStreamFramer::new();
        let mut hs = 0;
        let mut msgs = 0;
        for byte in &stream {
            f.push(&[*byte]);
            if f.stage() == FramerStage::Handshake {
                if f.next_handshake_frame().unwrap().is_some() {
                    hs += 1;
                    f.begin_encrypted();
                }
            } else {
                while f.next_message(&mut b).unwrap().is_some() {
                    msgs += 1;
                }
            }
        }
        assert_eq!((hs, msgs), (1, 4));
    }

    #[test]
    fn early_disallowed_types_are_rejected_and_close_the_stream() {
        let disallowed: Vec<u8> = std::iter::once(0x32u8)
            .chain(0x20..=0x2C)
            .chain(0x30..=0x35)
            .chain([0x02, 0x10, 0x11, 0x36, 0x38, 0x99])
            .collect();
        for t in disallowed {
            // sender-side guard
            let (mut a, _) = pair();
            assert_eq!(
                seal_early_frame(&mut a, t, 0, b"x"),
                Err(NetError::EarlyForbidden(t))
            );
            // a malicious peer bypasses the guard
            let (mut a, mut b) = pair();
            let evil = seal_mdf3_frame(&mut a, t, FLAG_EARLY, 0, b"x").unwrap();
            let mut f = TcpStreamFramer::new();
            f.begin_encrypted();
            f.push(&evil);
            assert_eq!(
                f.next_message(&mut b),
                Err(NetError::EarlyForbidden(t)),
                "type 0x{t:02x}"
            );
            assert!(f.is_closed());
            assert_eq!(f.next_message(&mut b), Err(NetError::FramerClosed));
            assert_eq!(b.recv_counter(), 0, "payload must never be opened");
        }
    }

    #[test]
    fn early_allowed_types_pass() {
        for t in [0x01u8, 0x03, 0x04, 0x40, 0x41] {
            let (mut a, mut b) = pair();
            let fr = seal_early_frame(&mut a, t, 0, b"{}").unwrap();
            let mut f = TcpStreamFramer::new();
            f.begin_encrypted();
            f.push(&fr);
            let m = f.next_message(&mut b).unwrap().unwrap();
            assert_eq!(m.msg_type, t);
        }
    }

    #[test]
    fn early_after_established_traffic_is_rejected() {
        let (mut a, mut b) = pair();
        let normal = seal_mdf3_frame(&mut a, 0x10, 0, 0, b"n").unwrap();
        let late_early = seal_early_frame(&mut a, 0x01, 0, b"{}").unwrap();
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        f.push(&normal);
        f.push(&late_early);
        assert!(f.next_message(&mut b).unwrap().is_some());
        assert_eq!(f.next_message(&mut b), Err(NetError::EarlyAfterEstablished));
    }

    #[test]
    fn tampered_frame_poisons_framer() {
        let (mut a, mut b) = pair();
        let mut fr = seal_mdf3_frame(&mut a, 0x10, 0, 0, b"hello").unwrap();
        let last = fr.len() - 1;
        fr[last] ^= 1;
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        f.push(&fr);
        assert_eq!(
            f.next_message(&mut b),
            Err(NetError::Crypto(midisplay_crypto::CryptoError::AuthFail))
        );
        assert!(f.is_closed());
    }

    #[test]
    fn malformed_headers_are_fatal() {
        // plaintext (ENC=0) frame in encrypted stage
        let plain = encode_plain_v2_frame(0x10, 0, 0, 1, &[0u8; 20]).unwrap();
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        f.push(&plain);
        assert_eq!(f.next_raw_frame(), Err(NetError::InvalidFrameHeader));
        // reserved flag bits
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        let mut bad = vec![0u8; 12 + 16];
        bad[3] = 16;
        bad[5] = FLAG_ENC | 0x10;
        f.push(&bad);
        assert_eq!(f.next_raw_frame(), Err(NetError::InvalidFrameHeader));
        // length < tag
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        let mut short = vec![0u8; 12];
        short[3] = 4;
        short[5] = FLAG_ENC;
        f.push(&short);
        assert_eq!(f.next_raw_frame(), Err(NetError::InvalidFrameHeader));
        // absurd length
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        let mut huge = vec![0u8; 12];
        huge[0] = 0x7f;
        huge[5] = FLAG_ENC;
        f.push(&huge);
        assert!(f.next_raw_frame().is_err());
        // bad handshake magic
        let mut f = TcpStreamFramer::new();
        f.push(b"GET / HTTP/1.1\r\n");
        assert!(matches!(
            f.next_handshake_frame(),
            Err(NetError::InvalidMagic(_))
        ));
        assert!(f.is_closed());
        // bad magic detectable with 1 byte
        let mut f = TcpStreamFramer::new();
        f.push(b"X");
        assert!(f.next_handshake_frame().is_err());
    }

    #[test]
    fn stage_misuse_is_reported() {
        let (_, mut b) = pair();
        let mut f = TcpStreamFramer::new();
        assert_eq!(f.next_raw_frame(), Err(NetError::WrongStage));
        assert_eq!(f.next_plain_frame(), Err(NetError::WrongStage));
        f.begin_encrypted();
        assert_eq!(f.next_handshake_frame(), Err(NetError::WrongStage));
        assert!(f.next_message(&mut b).unwrap().is_none());
    }

    #[test]
    fn v2_plain_frames_after_handshake_with_sticky_bytes() {
        let p1 = encode_plain_v2_frame(0x01, 0, 0, 1, b"{\"a\":1}").unwrap();
        let p2 = encode_plain_v2_frame(0x10, 0, 3, 2, &[9u8; 1000]).unwrap();
        let mut stream = hello();
        stream.extend_from_slice(&p1);
        stream.extend_from_slice(&p2[..500]);
        let mut f = TcpStreamFramer::new();
        f.push(&stream);
        assert!(f.next_handshake_frame().unwrap().is_some());
        f.begin_plain_v2();
        let a = f.next_plain_frame().unwrap().unwrap();
        assert_eq!(
            (a.header.msg_type, a.payload.as_slice()),
            (0x01, &b"{\"a\":1}"[..])
        );
        assert!(f.next_plain_frame().unwrap().is_none());
        f.push(&p2[500..]);
        let b = f.next_plain_frame().unwrap().unwrap();
        assert_eq!(
            (b.header.stream_id, b.header.seq_low32, b.payload.len()),
            (3, 2, 1000)
        );
    }

    #[test]
    fn take_remaining_hands_over_sticky_bytes() {
        let mut f = TcpStreamFramer::new();
        let mut s = hello();
        s.extend_from_slice(&[1, 2, 3, 4, 5]);
        f.push(&s);
        f.next_handshake_frame().unwrap().unwrap();
        assert_eq!(f.take_remaining(), vec![1, 2, 3, 4, 5]);
        assert_eq!(f.buffered_len(), 0);
    }

    #[test]
    fn plain_frame_size_limit_and_aes_flag() {
        assert!(encode_plain_v2_frame(1, 0, 0, 0, &vec![0u8; MDF3_MAX_PLAINTEXT + 1]).is_err());
        let k = [3u8; 32];
        let mut s = AeadSession::from_raw_keys(CipherSuiteId::Aes256Gcm, k, k);
        let fr = seal_mdf3_frame(&mut s, 0x10, 0, 0, b"x").unwrap();
        assert_eq!(fr[5] & (FLAG_ENC | FLAG_AES), FLAG_ENC | FLAG_AES);
        assert_eq!(FLAG_REPLAY, 0x04);
        assert!(handshake_frame_for("{}").is_ok());
    }

    #[test]
    fn many_frames_do_not_grow_buffer_unbounded() {
        let (mut a, mut b) = pair();
        let mut f = TcpStreamFramer::new();
        f.begin_encrypted();
        for _ in 0..500 {
            let fr = seal_mdf3_frame(&mut a, 0x10, 0, 0, &[0u8; 64]).unwrap();
            f.push(&fr[..30]);
            assert!(f.next_message(&mut b).unwrap().is_none());
            f.push(&fr[30..]);
            assert!(f.next_message(&mut b).unwrap().is_some());
        }
        assert_eq!(f.buffered_len(), 0);
        assert!(f.buf.capacity() < 4096);
    }
}
