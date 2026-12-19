//! Zero-heap fixed-buffer wire codec for `MDC1` UDP 49527 clock probes
//! (RUST_CORE_SPEC §3.1.2, §4.3; byte-for-byte compatible with `0x35 PeerKvmClockSyncPacket`).

use crate::ClockProbe;
use core::fmt;
use midisplay_proto::MAGIC_CLOCK_V1;

/// 4-byte datagram magic for UDP 49527 clock probes (`"MDC1"`).
pub const MDC1_MAGIC: [u8; 4] = MAGIC_CLOCK_V1;
/// Size of the fixed big-endian probe body (`kind(1) || t1(8) || t2(8) || t3(8)`).
pub const MDC1_BODY_SIZE: usize = 25;
/// Size of the truncated HMAC-SHA256 authentication tag appended to `MDC1` datagrams.
pub const MDC1_TAG_SIZE: usize = 8;
/// Total wire size of an `MDC1` datagram (`"MDC1"(4) || body(25) || Tag64(8)`).
pub const MDC1_FRAME_SIZE: usize = 4 + MDC1_BODY_SIZE + MDC1_TAG_SIZE;

/// Errors returned by `MDC1` probe encoding/decoding.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WireError {
    /// Destination or source slice is shorter than the required wire length.
    BufferTooShort { expected: usize, actual: usize },
    /// Exact-length decode received a slice with unexpected byte count.
    InvalidLength { expected: usize, actual: usize },
    /// Datagram did not begin with the `"MDC1"` magic bytes.
    InvalidMagic([u8; 4]),
    /// Probe `kind` byte was neither `KIND_PING (0x00)` nor `KIND_PONG (0x01)`.
    InvalidKind(u8),
}

impl fmt::Display for WireError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::BufferTooShort { expected, actual } => {
                write!(f, "MDC1 buffer too short: need {expected}, got {actual}")
            }
            Self::InvalidLength { expected, actual } => {
                write!(f, "MDC1 invalid length: expected {expected}, got {actual}")
            }
            Self::InvalidMagic(m) => write!(f, "MDC1 invalid magic: {m:02x?}"),
            Self::InvalidKind(k) => write!(f, "MDC1 invalid probe kind: 0x{k:02x}"),
        }
    }
}

impl std::error::Error for WireError {}

/// 25-byte big-endian `MDC1` / `0x35` clock probe body (`kind(1) || t1(8) || t2(8) || t3(8)`).
///
/// Uses zero heap allocation and stack arrays exclusively. Matches
/// `PeerKvmClockSyncPacket` (TCP `0x35`) and Golden Vector G3 verbatim so
/// `midisplay-net` can assemble `"MDC1"(4B) || body(25B) || Tag64(8B)` = 37 B.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mdc1ProbeBody {
    pub kind: u8,
    pub t1_us: i64,
    pub t2_us: i64,
    pub t3_us: i64,
}

impl Mdc1ProbeBody {
    /// Fixed encoded body size in bytes.
    pub const WIRE_SIZE: usize = MDC1_BODY_SIZE;
    /// Request probe kind (`Ping`).
    pub const KIND_PING: u8 = 0x00;
    /// Response probe kind (`Pong`).
    pub const KIND_PONG: u8 = 0x01;

    /// Constructs a `Ping` probe body with originator transmit timestamp `t1_us`.
    #[inline]
    pub const fn ping(t1_us: i64) -> Self {
        Self {
            kind: Self::KIND_PING,
            t1_us,
            t2_us: 0,
            t3_us: 0,
        }
    }

    /// Constructs a `Pong` probe body carrying all three remote-known timestamps.
    #[inline]
    pub const fn pong(t1_us: i64, t2_us: i64, t3_us: i64) -> Self {
        Self {
            kind: Self::KIND_PONG,
            t1_us,
            t2_us,
            t3_us,
        }
    }

    /// Converts from a `ClockProbe` without allocation.
    #[inline]
    pub const fn from_clock_probe(p: ClockProbe) -> Self {
        Self {
            kind: p.kind,
            t1_us: p.t1_us,
            t2_us: p.t2_us,
            t3_us: p.t3_us,
        }
    }

    /// Converts into a `ClockProbe` without allocation.
    #[inline]
    pub const fn to_clock_probe(self) -> ClockProbe {
        ClockProbe {
            kind: self.kind,
            t1_us: self.t1_us,
            t2_us: self.t2_us,
            t3_us: self.t3_us,
        }
    }

    /// Encodes the 25-byte big-endian body onto the stack.
    #[inline]
    pub const fn encode_to_array(&self) -> [u8; Self::WIRE_SIZE] {
        let t1 = self.t1_us.to_be_bytes();
        let t2 = self.t2_us.to_be_bytes();
        let t3 = self.t3_us.to_be_bytes();
        [
            self.kind, t1[0], t1[1], t1[2], t1[3], t1[4], t1[5], t1[6], t1[7], t2[0], t2[1], t2[2],
            t2[3], t2[4], t2[5], t2[6], t2[7], t3[0], t3[1], t3[2], t3[3], t3[4], t3[5], t3[6],
            t3[7],
        ]
    }

    /// Encodes the 25-byte big-endian body into `dst`, returning bytes written (`25`).
    #[inline]
    pub fn encode_into(&self, dst: &mut [u8]) -> Result<usize, WireError> {
        if dst.len() < Self::WIRE_SIZE {
            return Err(WireError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: dst.len(),
            });
        }
        let encoded = self.encode_to_array();
        dst[..Self::WIRE_SIZE].copy_from_slice(&encoded);
        Ok(Self::WIRE_SIZE)
    }

    /// Decodes an exact 25-byte `MDC1` / `0x35` probe body.
    #[inline]
    pub fn decode(src: &[u8]) -> Result<Self, WireError> {
        if src.len() != Self::WIRE_SIZE {
            return Err(WireError::InvalidLength {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        Self::decode_prefix(src)
    }

    /// Decodes a 25-byte probe body from the start of `src` (allowing trailing bytes).
    #[inline]
    pub fn decode_prefix(src: &[u8]) -> Result<Self, WireError> {
        if src.len() < Self::WIRE_SIZE {
            return Err(WireError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        let kind = src[0];
        if kind != Self::KIND_PING && kind != Self::KIND_PONG {
            return Err(WireError::InvalidKind(kind));
        }
        let t1_us = i64::from_be_bytes([
            src[1], src[2], src[3], src[4], src[5], src[6], src[7], src[8],
        ]);
        let t2_us = i64::from_be_bytes([
            src[9], src[10], src[11], src[12], src[13], src[14], src[15], src[16],
        ]);
        let t3_us = i64::from_be_bytes([
            src[17], src[18], src[19], src[20], src[21], src[22], src[23], src[24],
        ]);
        Ok(Self {
            kind,
            t1_us,
            t2_us,
            t3_us,
        })
    }

    /// Assembles a full 37-byte UDP `MDC1` datagram (`"MDC1" || body || tag64`) on the stack.
    #[inline]
    pub fn encode_frame_with_tag(&self, tag64: [u8; MDC1_TAG_SIZE]) -> [u8; MDC1_FRAME_SIZE] {
        let mut frame = [0u8; MDC1_FRAME_SIZE];
        frame[0..4].copy_from_slice(&MDC1_MAGIC);
        frame[4..29].copy_from_slice(&self.encode_to_array());
        frame[29..37].copy_from_slice(&tag64);
        frame
    }

    /// Parses a full 37-byte UDP `MDC1` datagram into `(body, tag64)` without verifying the tag.
    ///
    /// Tag verification belongs to `midisplay-net` using `midisplay-crypto` per the DAG boundary.
    #[inline]
    pub fn decode_frame(src: &[u8]) -> Result<(Self, [u8; MDC1_TAG_SIZE]), WireError> {
        if src.len() != MDC1_FRAME_SIZE {
            return Err(WireError::InvalidLength {
                expected: MDC1_FRAME_SIZE,
                actual: src.len(),
            });
        }
        let magic = [src[0], src[1], src[2], src[3]];
        if magic != MDC1_MAGIC {
            return Err(WireError::InvalidMagic(magic));
        }
        let body = Self::decode(&src[4..29])?;
        let mut tag64 = [0u8; MDC1_TAG_SIZE];
        tag64.copy_from_slice(&src[29..37]);
        Ok((body, tag64))
    }
}

impl From<ClockProbe> for Mdc1ProbeBody {
    #[inline]
    fn from(p: ClockProbe) -> Self {
        Self::from_clock_probe(p)
    }
}

impl From<Mdc1ProbeBody> for ClockProbe {
    #[inline]
    fn from(b: Mdc1ProbeBody) -> Self {
        b.to_clock_probe()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ping_matches_golden_g3_bytes() {
        // RUST_CORE_SPEC §3.5.2 Vector G3 Frame 2:
        // 00 || t1(i64 BE = 9_000_000_000 = 0x0000000218711A00) || t2=0 || t3=0
        let ping = Mdc1ProbeBody::ping(9_000_000_000);
        let bytes = ping.encode_to_array();
        let expected: [u8; 25] = [
            0x00, 0x00, 0x00, 0x00, 0x02, 0x18, 0x71, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        ];
        assert_eq!(bytes, expected);
        assert_eq!(Mdc1ProbeBody::decode(&bytes).unwrap(), ping);
    }

    #[test]
    fn pong_and_full_37_byte_frame_round_trip() {
        let pong = Mdc1ProbeBody::pong(10_000_000, -13_000_900, 13_000_920);
        let tag = [0xde, 0xad, 0xbe, 0xef, 0x01, 0x23, 0x45, 0x67];
        let frame = pong.encode_frame_with_tag(tag);
        assert_eq!(&frame[0..4], b"MDC1");
        assert_eq!(frame.len(), 37);

        let (decoded, decoded_tag) = Mdc1ProbeBody::decode_frame(&frame).unwrap();
        assert_eq!(decoded, pong);
        assert_eq!(decoded_tag, tag);

        let mut buf = [0u8; 32];
        assert_eq!(pong.encode_into(&mut buf).unwrap(), 25);
        assert_eq!(Mdc1ProbeBody::decode_prefix(&buf).unwrap(), pong);
        assert_eq!(
            ClockProbe::from(Mdc1ProbeBody::from(ClockProbe::from(pong))),
            ClockProbe::from(pong)
        );
    }

    #[test]
    fn decode_rejects_malformed_inputs() {
        assert_eq!(
            Mdc1ProbeBody::decode(&[0u8; 24]),
            Err(WireError::InvalidLength {
                expected: 25,
                actual: 24,
            })
        );
        let mut bad_kind = [0u8; 25];
        bad_kind[0] = 0x02;
        assert_eq!(Mdc1ProbeBody::decode(&bad_kind), Err(WireError::InvalidKind(2)));

        let mut short_dst = [0u8; 10];
        assert_eq!(
            Mdc1ProbeBody::ping(1).encode_into(&mut short_dst),
            Err(WireError::BufferTooShort {
                expected: 25,
                actual: 10,
            })
        );

        let mut bad_magic = Mdc1ProbeBody::ping(1).encode_frame_with_tag([0u8; 8]);
        bad_magic[3] = b'2';
        assert_eq!(
            Mdc1ProbeBody::decode_frame(&bad_magic),
            Err(WireError::InvalidMagic(*b"MDC2"))
        );
        assert_eq!(
            Mdc1ProbeBody::decode_frame(&[0u8; 36]),
            Err(WireError::InvalidLength {
                expected: 37,
                actual: 36,
            })
        );
    }
}
