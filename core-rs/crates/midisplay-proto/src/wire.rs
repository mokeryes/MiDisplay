//! Zero-heap fixed-stack-buffer wire header codecs (`MDF3`, `MDA2`, `NCD1`).

use crate::capabilities::CapabilityFlags;
use crate::constants::{MAGIC_AUDIO_V2, MAX_MDF3_FRAME_LEN};
use crate::identity::ProtoError;

/// `MDF3` 12-byte big-endian TCP AEAD frame header (RUST_CORE_SPEC §3.4.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mdf3FrameHeader {
    pub length: u32,
    pub msg_type: u8,
    pub flags: u8,
    pub stream_id: u16,
    pub seq_low32: u32,
}

impl Mdf3FrameHeader {
    pub const WIRE_SIZE: usize = 12;

    /// Encodes header into a stack-allocated 12-byte big-endian buffer (zero heap).
    pub fn encode_to_array(&self) -> Result<[u8; Self::WIRE_SIZE], ProtoError> {
        if self.length > MAX_MDF3_FRAME_LEN {
            return Err(ProtoError::FrameTooLarge(self.length));
        }
        let mut buf = [0u8; Self::WIRE_SIZE];
        buf[0..4].copy_from_slice(&self.length.to_be_bytes());
        buf[4] = self.msg_type;
        buf[5] = self.flags;
        buf[6..8].copy_from_slice(&self.stream_id.to_be_bytes());
        buf[8..12].copy_from_slice(&self.seq_low32.to_be_bytes());
        Ok(buf)
    }

    /// Decodes a 12-byte big-endian header from `src` (zero heap).
    pub fn decode(src: &[u8]) -> Result<Self, ProtoError> {
        if src.len() < Self::WIRE_SIZE {
            return Err(ProtoError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        let length = u32::from_be_bytes([src[0], src[1], src[2], src[3]]);
        if length > MAX_MDF3_FRAME_LEN {
            return Err(ProtoError::FrameTooLarge(length));
        }
        Ok(Self {
            length,
            msg_type: src[4],
            flags: src[5],
            stream_id: u16::from_be_bytes([src[6], src[7]]),
            seq_low32: u32::from_be_bytes([src[8], src[9], src[10], src[11]]),
        })
    }
}

/// `MDA2` 40-byte big-endian UDP Sync Playout header (RUST_CORE_SPEC §3.4.3).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mda2FrameHeader {
    pub ver_flags_codec: u8,
    pub stream_kind: u8,
    pub frame_samples: u16,
    pub source_host_short_id: u32,
    pub seq_num: u32,
    pub unified_capture_ts_us: i64,
    pub group_playout_delay_us: u32,
    pub sync_epoch: u16,
    pub sync_flags: u8,
    pub clk_epoch_low8: u8,
    pub auth_tag64: [u8; 8],
}

impl Mda2FrameHeader {
    pub const WIRE_SIZE: usize = 40;
    pub const AAD_SIZE: usize = 32;

    /// Encodes header into a stack-allocated 40-byte big-endian buffer (zero heap).
    pub fn encode_to_array(&self) -> [u8; Self::WIRE_SIZE] {
        let mut buf = [0u8; Self::WIRE_SIZE];
        buf[0..4].copy_from_slice(&MAGIC_AUDIO_V2);
        buf[4] = self.ver_flags_codec;
        buf[5] = self.stream_kind;
        buf[6..8].copy_from_slice(&self.frame_samples.to_be_bytes());
        buf[8..12].copy_from_slice(&self.source_host_short_id.to_be_bytes());
        buf[12..16].copy_from_slice(&self.seq_num.to_be_bytes());
        buf[16..24].copy_from_slice(&self.unified_capture_ts_us.to_be_bytes());
        buf[24..28].copy_from_slice(&self.group_playout_delay_us.to_be_bytes());
        buf[28..30].copy_from_slice(&self.sync_epoch.to_be_bytes());
        buf[30] = self.sync_flags;
        buf[31] = self.clk_epoch_low8;
        buf[32..40].copy_from_slice(&self.auth_tag64);
        buf
    }

    /// Decodes a 40-byte big-endian `MDA2` header from `src` (zero heap).
    pub fn decode(src: &[u8]) -> Result<Self, ProtoError> {
        if src.len() < Self::WIRE_SIZE {
            return Err(ProtoError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        let magic = [src[0], src[1], src[2], src[3]];
        if magic != MAGIC_AUDIO_V2 {
            return Err(ProtoError::InvalidMagic(magic));
        }
        let ver = src[4] >> 6;
        if ver != 2 {
            return Err(ProtoError::UnsupportedVersion(ver));
        }
        let mut auth_tag64 = [0u8; 8];
        auth_tag64.copy_from_slice(&src[32..40]);
        Ok(Self {
            ver_flags_codec: src[4],
            stream_kind: src[5],
            frame_samples: u16::from_be_bytes([src[6], src[7]]),
            source_host_short_id: u32::from_be_bytes([src[8], src[9], src[10], src[11]]),
            seq_num: u32::from_be_bytes([src[12], src[13], src[14], src[15]]),
            unified_capture_ts_us: i64::from_be_bytes([
                src[16], src[17], src[18], src[19], src[20], src[21], src[22], src[23],
            ]),
            group_playout_delay_us: u32::from_be_bytes([src[24], src[25], src[26], src[27]]),
            sync_epoch: u16::from_be_bytes([src[28], src[29]]),
            sync_flags: src[30],
            clk_epoch_low8: src[31],
            auth_tag64,
        })
    }
}

/// `NCD1` 24-byte big-endian Node Capability Descriptor (RUST_CORE_SPEC §3.2.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NodeCapabilityDescriptor {
    pub ver: u8,
    pub os: u8,
    pub form: u8,
    pub clock_tier: u8,
    pub boot_class: u8,
    pub proto_min: u8,
    pub proto_max: u8,
    pub kvm_sym_ver: u8,
    pub caps: CapabilityFlags,
    pub host_short_id: u32,
    pub audio_ep_cnt: u8,
    pub hw_flags: u8,
    pub reserved: u16,
}

impl NodeCapabilityDescriptor {
    pub const WIRE_SIZE: usize = 24;

    pub fn encode_to_array(&self) -> [u8; Self::WIRE_SIZE] {
        let mut buf = [0u8; Self::WIRE_SIZE];
        buf[0] = self.ver;
        buf[1] = self.os;
        buf[2] = self.form;
        buf[3] = self.clock_tier;
        buf[4] = self.boot_class;
        buf[5] = self.proto_min;
        buf[6] = self.proto_max;
        buf[7] = self.kvm_sym_ver;
        buf[8..16].copy_from_slice(&self.caps.to_wire().to_be_bytes());
        buf[16..20].copy_from_slice(&self.host_short_id.to_be_bytes());
        buf[20] = self.audio_ep_cnt;
        buf[21] = self.hw_flags;
        buf[22..24].copy_from_slice(&self.reserved.to_be_bytes());
        buf
    }

    pub fn decode(src: &[u8]) -> Result<Self, ProtoError> {
        if src.len() < Self::WIRE_SIZE {
            return Err(ProtoError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        if src[0] != 1 {
            return Err(ProtoError::UnsupportedVersion(src[0]));
        }
        let caps_raw = u64::from_be_bytes([
            src[8], src[9], src[10], src[11], src[12], src[13], src[14], src[15],
        ]);
        Ok(Self {
            ver: src[0],
            os: src[1],
            form: src[2],
            clock_tier: src[3],
            boot_class: src[4],
            proto_min: src[5],
            proto_max: src[6],
            kvm_sym_ver: src[7],
            caps: CapabilityFlags::from_wire(caps_raw),
            host_short_id: u32::from_be_bytes([src[16], src[17], src[18], src[19]]),
            audio_ep_cnt: src[20],
            hw_flags: src[21],
            reserved: u16::from_be_bytes([src[22], src[23]]),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mdf3_header_matches_golden_g3_aad() {
        let hdr = Mdf3FrameHeader {
            length: 0x26,
            msg_type: 0x01,
            flags: 0x01,
            stream_id: 0x0000,
            seq_low32: 1,
        };
        let encoded = hdr.encode_to_array().unwrap();
        assert_eq!(
            encoded,
            [0x00, 0x00, 0x00, 0x26, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01]
        );
        assert_eq!(Mdf3FrameHeader::decode(&encoded).unwrap(), hdr);
    }

    #[test]
    fn mda2_header_matches_golden_g4_bytes() {
        let hdr = Mda2FrameHeader {
            ver_flags_codec: 0x98,
            stream_kind: 0x01,
            frame_samples: 240,
            source_host_short_id: 0x4679_AD09,
            seq_num: 0x0000_1F40,
            unified_capture_ts_us: 7_265_431_250,
            group_playout_delay_us: 85_000,
            sync_epoch: 3,
            sync_flags: 0x11,
            clk_epoch_low8: 0x01,
            auth_tag64: [0xc4, 0x32, 0x58, 0x81, 0x59, 0xa9, 0x96, 0x5d],
        };
        let encoded = hdr.encode_to_array();
        let expected_aad: [u8; 32] = [
            0x4d, 0x44, 0x41, 0x32, 0x98, 0x01, 0x00, 0xf0, 0x46, 0x79, 0xad, 0x09, 0x00, 0x00,
            0x1f, 0x40, 0x00, 0x00, 0x00, 0x01, 0xb1, 0x0d, 0xae, 0xd2, 0x00, 0x01, 0x4c, 0x08,
            0x00, 0x03, 0x11, 0x01,
        ];
        assert_eq!(&encoded[..32], &expected_aad);
        assert_eq!(Mda2FrameHeader::decode(&encoded).unwrap(), hdr);
    }

    #[test]
    fn ncd1_round_trip_preserves_unknown_capability_bits() {
        let ncd = NodeCapabilityDescriptor {
            ver: 1,
            os: 1,
            form: 1,
            clock_tier: 0,
            boot_class: 0,
            proto_min: 2,
            proto_max: 3,
            kvm_sym_ver: 1,
            caps: CapabilityFlags::from_wire(
                CapabilityFlags::CAP_SYNC_PLAYOUT_V3.bits() | (1u64 << 29),
            ),
            host_short_id: 0x4679_AD09,
            audio_ep_cnt: 2,
            hw_flags: 0x07,
            reserved: 0,
        };
        let encoded = ncd.encode_to_array();
        let decoded = NodeCapabilityDescriptor::decode(&encoded).unwrap();
        assert_eq!(decoded, ncd);
    }
}
