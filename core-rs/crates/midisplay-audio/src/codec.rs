//! Phase 1 `PCM16LE` 48 kHz codec, `MDA2` / `MDA1` zero-heap packet framing,
//! FTZ/DAZ denormal protection, and `-65 dBFS` DTX silence detector (RUST_CORE_SPEC §3.4.3, §5.7).

#![forbid(unsafe_code)]

use crate::opus_ffi::{
    OpusCeltDecoder, OpusCeltEncoder, OpusError, OPUS_ALGO_DELAY_US, OPUS_DEFAULT_BITRATE_BPS,
    OPUS_FRAME_SAMPLES_5MS, OPUS_LOOKAHEAD_SAMPLES, OPUS_MAX_FRAME_BYTES,
};
use crate::PcmCodec;
use core::f32::consts::FRAC_PI_2;
use midisplay_proto::{Mda2FrameHeader, MAGIC_AUDIO_V1};

/// Fixed sample rate across the entire M7 pipeline (48 kHz).
pub const SAMPLE_RATE_HZ: u32 = 48_000;
/// System audio frame duration: 5 ms = 240 stereo frames = 960 B PCM16LE.
pub const SYS_AUDIO_FRAME_SAMPLES: u16 = 240;
pub const SYS_AUDIO_CHANNELS: u8 = 2;
pub const SYS_AUDIO_PCM16_BYTES: usize = 960;

/// Microphone audio frame duration: 10 ms = 480 mono frames = 960 B PCM16LE.
pub const MIC_AUDIO_FRAME_SAMPLES: u16 = 480;
pub const MIC_AUDIO_CHANNELS: u8 = 1;
pub const MIC_AUDIO_PCM16_BYTES: usize = 960;

/// Denormal flush threshold (`|x| < 1e-20 => 0.0`, RT Iron Law #5).
pub const DENORMAL_FLUSH_THRESHOLD: f32 = 1.0e-20;

/// Codec ID `0` = lossless `PCM16LE` 48 kHz (default zero-delay codec).
pub const CODEC_ID_PCM16LE: u8 = 0;
/// Codec ID `1` = bundled 48 kHz 5 ms Fullband CELT Opus (Phase 1.5 adaptive weak-network codec).
pub const CODEC_ID_OPUS: u8 = 1;

/// Maximum wire size of an `MDA2` PCM16LE 5 ms stereo packet (`40 B` header + `960 B` payload).
pub const MDA2_MAX_PACKET_BYTES: usize = Mda2FrameHeader::WIRE_SIZE + SYS_AUDIO_PCM16_BYTES;
/// Maximum wire size of an `MDA2` Opus 5 ms packet with `REDUNDANT_PREV` (`40 B + 2 B + 2 * 256 B`).
pub const MDA2_OPUS_MAX_PACKET_BYTES: usize =
    Mda2FrameHeader::WIRE_SIZE + 2 + OPUS_MAX_FRAME_BYTES * 2;

/// Adaptive switch-up packet loss threshold (`> 2.0%`, RUST_CORE_SPEC §5.7.3).
pub const OPUS_SWITCH_UP_LOSS_PCT: f32 = 2.0;
/// Adaptive switch-up RFC 3550 jitter threshold (`> 12 ms`).
pub const OPUS_SWITCH_UP_JITTER_US: u32 = 12_000;
/// Continuous degraded duration before switching `PCM16LE -> Opus` (`3 s`).
pub const OPUS_SWITCH_UP_HOLD_US: i64 = 3_000_000;
/// Adaptive switch-down packet loss threshold (`< 0.5%`).
pub const OPUS_SWITCH_DOWN_LOSS_PCT: f32 = 0.5;
/// Adaptive switch-down RFC 3550 jitter threshold (`< 6 ms`).
pub const OPUS_SWITCH_DOWN_JITTER_US: u32 = 6_000;
/// Continuous stable duration before switching `Opus -> PCM16LE` (`15 s`).
pub const OPUS_SWITCH_DOWN_HOLD_US: i64 = 15_000_000;

/// 5 ms frame duration in microseconds (`240` frames @ 48 kHz).
const FRAME_DURATION_5MS_US: i64 = 5_000;
/// Maximum interleaved sample count in a 5 ms stereo frame (`240 * 2`).
const MAX_INTERLEAVED_SAMPLES_5MS: usize = OPUS_FRAME_SAMPLES_5MS * 2;
/// Raised-cosine boundary smoothing length (`1 ms = 48` frames @ 48 kHz) across codec transitions.
const TRANSITION_BLEND_FRAMES: usize = 48;

/// Stream kind: host system audio (stereo 5 ms).
pub const STREAM_KIND_HOST_SYSTEM_AUDIO: u8 = 0x01;
/// Stream kind: global active microphone (mono 10 ms).
pub const STREAM_KIND_GLOBAL_ACTIVE_MIC: u8 = 0x02;

/// `MDA2` SyncFlags bits (RUST_CORE_SPEC §3.4.3).
pub const SYNC_FLAG_MODE_GROUP: u8 = 0x01;
pub const SYNC_FLAG_STEP_CROSSFADE: u8 = 0x02;
pub const SYNC_FLAG_REDUNDANT_PREV: u8 = 0x04;
pub const SYNC_FLAG_CHIRP_CAL_PROBE: u8 = 0x08;
pub const SYNC_FLAG_SYNC_VALID: u8 = 0x10;
pub const SYNC_FLAG_EPOCH_MARKER: u8 = 0x20;
/// Set by receiver-side `MediaClock` (or clock epoch transitions) when the mapped timeline jumps.
pub const SYNC_FLAG_CLOCK_JUMP: u8 = 0x40;

/// DTX silence threshold in linear RMS amplitude (`-65 dBFS = 10^(-65/20)`).
pub const DTX_THRESHOLD_DBFS: f32 = -65.0;
pub const DTX_THRESHOLD_LINEAR: f32 = 0.000_562_341_3; // 10^(-65/20)
/// Continuous silence hold duration before fade-out (`500 ms`).
pub const DTX_HOLD_US: u64 = 500_000;
/// Smooth fade-out tail frame count (`3` frames).
pub const DTX_FADEOUT_FRAMES: u8 = 3;
/// Keep-alive `D=1` heartbeat period while dormant (`1 Hz = 1_000_000 us`).
pub const DTX_HEARTBEAT_INTERVAL_US: u64 = 1_000_000;
/// Wake-up cosine fade-in length (`2 ms = 96 frames @ 48 kHz`).
pub const DTX_WAKE_FADEIN_FRAMES: usize = 96;

/// Errors returned by zero-heap codec and framing routines.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CodecError {
    BufferTooShort { expected: usize, actual: usize },
    InvalidPayloadLength { expected: usize, actual: usize },
    InvalidMagic([u8; 4]),
    UnsupportedVersion(u8),
    InvalidChannels(u8),
    UnsupportedCodec(u8),
    InvalidStreamKind(u8),
    UnencryptedMda2Rejected,
    Opus(OpusError),
}

impl From<OpusError> for CodecError {
    #[inline]
    fn from(err: OpusError) -> Self {
        Self::Opus(err)
    }
}

/// Flushes subnormal / tiny / non-finite floats to `0.0` (RT Iron Law #5).
#[inline]
pub fn flush_denormal(x: f32) -> f32 {
    if !x.is_finite() || x.abs() < DENORMAL_FLUSH_THRESHOLD {
        0.0
    } else {
        x
    }
}

/// Flushes denormals in-place across a sample slice.
#[inline]
pub fn flush_denormals_in_place(samples: &mut [f32]) {
    for s in samples.iter_mut() {
        *s = flush_denormal(*s);
    }
}

/// Zero-heap `f32 -> PCM16LE` encoder with `[-1.0, 1.0]` clamping and FTZ/DAZ denormal flush.
///
/// Matches RUST_CORE_SPEC §5.7.4 Golden mapping:
/// `+0.5 -> +16384`, `-0.5 -> -16384`, `+0.25 -> +8192`, `-0.25 -> -8192`, `+1.0 -> +32767`, `-1.0 -> -32768`.
#[inline]
pub fn encode_pcm16le_f32(samples: &[f32], out_bytes: &mut [u8]) -> Result<usize, CodecError> {
    let needed = samples.len().saturating_mul(2);
    if out_bytes.len() < needed {
        return Err(CodecError::BufferTooShort {
            expected: needed,
            actual: out_bytes.len(),
        });
    }
    for (i, &raw) in samples.iter().enumerate() {
        let s = flush_denormal(raw).clamp(-1.0, 1.0);
        let scaled = (s * 32_768.0).clamp(-32_768.0, 32_767.0).round() as i16;
        let le = scaled.to_le_bytes();
        out_bytes[i * 2] = le[0];
        out_bytes[i * 2 + 1] = le[1];
    }
    Ok(needed)
}

/// Zero-heap `PCM16LE -> f32` decoder with FTZ/DAZ denormal flush.
#[inline]
pub fn decode_pcm16le_to_f32(bytes: &[u8], out_samples: &mut [f32]) -> Result<usize, CodecError> {
    if bytes.len() % 2 != 0 {
        return Err(CodecError::InvalidPayloadLength {
            expected: bytes.len() + 1,
            actual: bytes.len(),
        });
    }
    let count = bytes.len() / 2;
    if out_samples.len() < count {
        return Err(CodecError::BufferTooShort {
            expected: count,
            actual: out_samples.len(),
        });
    }
    const INV_32768: f32 = 1.0 / 32_768.0;
    for (i, chunk) in bytes.chunks_exact(2).enumerate() {
        let val = i16::from_le_bytes([chunk[0], chunk[1]]);
        out_samples[i] = flush_denormal((val as f32) * INV_32768);
    }
    Ok(count)
}

/// Phase 1 lossless `PCM16LE` 48 kHz codec descriptor implementing [`PcmCodec`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Pcm16LeCodec {
    frame_samples: u16,
    channels: u8,
}

impl Pcm16LeCodec {
    /// 5 ms stereo system audio codec (`240` frames = `960 B`).
    #[inline]
    pub const fn system_stereo_5ms() -> Self {
        Self {
            frame_samples: SYS_AUDIO_FRAME_SAMPLES,
            channels: SYS_AUDIO_CHANNELS,
        }
    }

    /// 10 ms mono microphone codec (`480` frames = `960 B`).
    #[inline]
    pub const fn mic_mono_10ms() -> Self {
        Self {
            frame_samples: MIC_AUDIO_FRAME_SAMPLES,
            channels: MIC_AUDIO_CHANNELS,
        }
    }

    #[inline]
    pub const fn channels(&self) -> u8 {
        self.channels
    }

    #[inline]
    pub const fn payload_bytes(&self) -> usize {
        (self.frame_samples as usize) * (self.channels as usize) * 2
    }
}

impl PcmCodec for Pcm16LeCodec {
    #[inline]
    fn codec_id(&self) -> u8 {
        CODEC_ID_PCM16LE
    }

    #[inline]
    fn frame_samples(&self) -> u16 {
        self.frame_samples
    }
}

/// Decoded `VerFlagsCodec` bitfield shared by `MDA1` (`ver=1`) and `MDA2` (`ver=2`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VerFlagsCodec {
    pub version: u8,
    pub dtx: bool,
    pub encrypted: bool,
    pub channels: u8,
    pub codec_id: u8,
}

impl VerFlagsCodec {
    /// Packs bitfield into wire byte `[4]`.
    #[inline]
    pub const fn to_byte(self) -> u8 {
        ((self.version & 0x03) << 6)
            | ((self.dtx as u8) << 5)
            | ((self.encrypted as u8) << 4)
            | ((self.channels & 0x03) << 2)
            | (self.codec_id & 0x03)
    }

    /// Unpacks wire byte `[4]`.
    #[inline]
    pub const fn from_byte(b: u8) -> Self {
        Self {
            version: (b >> 6) & 0x03,
            dtx: ((b >> 5) & 0x01) != 0,
            encrypted: ((b >> 4) & 0x01) != 0,
            channels: (b >> 2) & 0x03,
            codec_id: b & 0x03,
        }
    }
}

/// Builds the 12-byte AEAD Nonce for an `MDA2` header (RUST_CORE_SPEC §3.4.3):
/// `SourceHostShortId(4B) || SyncEpoch(2B) || StreamKind(1B) || 0x00(1B) || SeqNum(4B)`.
#[inline]
pub fn mda2_nonce_96(hdr: &Mda2FrameHeader) -> [u8; 12] {
    let mut nonce = [0u8; 12];
    nonce[0..4].copy_from_slice(&hdr.source_host_short_id.to_be_bytes());
    nonce[4..6].copy_from_slice(&hdr.sync_epoch.to_be_bytes());
    nonce[6] = hdr.stream_kind;
    nonce[7] = 0x00;
    nonce[8..12].copy_from_slice(&hdr.seq_num.to_be_bytes());
    nonce
}

/// Zero-heap `MDA2` packet assembler (`40 B` header + `PCM16LE` or `0 B` DTX payload).
///
/// Note: AEAD sealing/opening is handled by `midisplay-crypto` / `midisplay-net`; this helper
/// frames the plaintext PCM16LE payload immediately after the 40 B `MDA2` header so callers
/// can seal in-place with zero heap allocations.
pub fn encode_mda2_pcm16_packet(
    hdr: &Mda2FrameHeader,
    samples: &[f32],
    out_buf: &mut [u8],
) -> Result<usize, CodecError> {
    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if vfc.version != 2 {
        return Err(CodecError::UnsupportedVersion(vfc.version));
    }
    if !vfc.encrypted {
        return Err(CodecError::UnencryptedMda2Rejected);
    }
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_PCM16LE {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    if hdr.stream_kind != STREAM_KIND_HOST_SYSTEM_AUDIO
        && hdr.stream_kind != STREAM_KIND_GLOBAL_ACTIVE_MIC
    {
        return Err(CodecError::InvalidStreamKind(hdr.stream_kind));
    }

    let payload_bytes = if vfc.dtx {
        0
    } else {
        let expected_samples = (hdr.frame_samples as usize) * (vfc.channels as usize);
        if samples.len() != expected_samples {
            return Err(CodecError::InvalidPayloadLength {
                expected: expected_samples,
                actual: samples.len(),
            });
        }
        expected_samples * 2
    };

    let total_len = Mda2FrameHeader::WIRE_SIZE + payload_bytes;
    if out_buf.len() < total_len {
        return Err(CodecError::BufferTooShort {
            expected: total_len,
            actual: out_buf.len(),
        });
    }

    out_buf[..Mda2FrameHeader::WIRE_SIZE].copy_from_slice(&hdr.encode_to_array());
    if !vfc.dtx {
        encode_pcm16le_f32(samples, &mut out_buf[Mda2FrameHeader::WIRE_SIZE..total_len])?;
    }
    Ok(total_len)
}

/// Zero-heap `MDA2` packet parser (`40 B` header + plaintext `PCM16LE` or `0 B` DTX payload).
/// Returns `(header, decoded_sample_count)`.
pub fn decode_mda2_pcm16_packet(
    packet: &[u8],
    out_samples: &mut [f32],
) -> Result<(Mda2FrameHeader, usize), CodecError> {
    if packet.len() < Mda2FrameHeader::WIRE_SIZE {
        return Err(CodecError::BufferTooShort {
            expected: Mda2FrameHeader::WIRE_SIZE,
            actual: packet.len(),
        });
    }
    let hdr = Mda2FrameHeader::decode(packet).map_err(|_| {
        let magic = [packet[0], packet[1], packet[2], packet[3]];
        if magic != midisplay_proto::MAGIC_AUDIO_V2 {
            CodecError::InvalidMagic(magic)
        } else {
            CodecError::UnsupportedVersion(packet[4] >> 6)
        }
    })?;

    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if !vfc.encrypted {
        return Err(CodecError::UnencryptedMda2Rejected);
    }
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_PCM16LE {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    if hdr.stream_kind != STREAM_KIND_HOST_SYSTEM_AUDIO
        && hdr.stream_kind != STREAM_KIND_GLOBAL_ACTIVE_MIC
    {
        return Err(CodecError::InvalidStreamKind(hdr.stream_kind));
    }

    let payload = &packet[Mda2FrameHeader::WIRE_SIZE..];
    if vfc.dtx {
        if !payload.is_empty() {
            return Err(CodecError::InvalidPayloadLength {
                expected: 0,
                actual: payload.len(),
            });
        }
        return Ok((hdr, 0));
    }

    let expected_bytes = (hdr.frame_samples as usize) * (vfc.channels as usize) * 2;
    if payload.len() != expected_bytes {
        return Err(CodecError::InvalidPayloadLength {
            expected: expected_bytes,
            actual: payload.len(),
        });
    }
    let decoded = decode_pcm16le_to_f32(payload, out_samples)?;
    Ok((hdr, decoded))
}

/// Legacy v2 `MDA1` 32-byte Big-Endian UDP audio header for rolling v2 <-> v3 compatibility.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Mda1FrameHeader {
    pub ver_flags_codec: u8,
    pub stream_kind: u8,
    pub frame_samples: u16,
    pub source_host_short_id: u32,
    pub seq_num: u32,
    pub capture_monotonic_us: u64,
    pub auth_tag64: [u8; 8],
}

impl Mda1FrameHeader {
    pub const WIRE_SIZE: usize = 32;
    pub const AUTH_PREFIX_SIZE: usize = 24;

    /// Encodes into a stack-allocated 32-byte big-endian array (zero heap).
    #[inline]
    pub fn encode_to_array(&self) -> [u8; Self::WIRE_SIZE] {
        let mut buf = [0u8; Self::WIRE_SIZE];
        buf[0..4].copy_from_slice(&MAGIC_AUDIO_V1);
        buf[4] = self.ver_flags_codec;
        buf[5] = self.stream_kind;
        buf[6..8].copy_from_slice(&self.frame_samples.to_be_bytes());
        buf[8..12].copy_from_slice(&self.source_host_short_id.to_be_bytes());
        buf[12..16].copy_from_slice(&self.seq_num.to_be_bytes());
        buf[16..24].copy_from_slice(&self.capture_monotonic_us.to_be_bytes());
        buf[24..32].copy_from_slice(&self.auth_tag64);
        buf
    }

    /// Decodes a 32-byte big-endian `MDA1` header (zero heap).
    pub fn decode(src: &[u8]) -> Result<Self, CodecError> {
        if src.len() < Self::WIRE_SIZE {
            return Err(CodecError::BufferTooShort {
                expected: Self::WIRE_SIZE,
                actual: src.len(),
            });
        }
        let magic = [src[0], src[1], src[2], src[3]];
        if magic != MAGIC_AUDIO_V1 {
            return Err(CodecError::InvalidMagic(magic));
        }
        let ver = (src[4] >> 6) & 0x03;
        if ver != 1 {
            return Err(CodecError::UnsupportedVersion(ver));
        }
        let mut auth_tag64 = [0u8; 8];
        auth_tag64.copy_from_slice(&src[24..32]);
        Ok(Self {
            ver_flags_codec: src[4],
            stream_kind: src[5],
            frame_samples: u16::from_be_bytes([src[6], src[7]]),
            source_host_short_id: u32::from_be_bytes([src[8], src[9], src[10], src[11]]),
            seq_num: u32::from_be_bytes([src[12], src[13], src[14], src[15]]),
            capture_monotonic_us: u64::from_be_bytes([
                src[16], src[17], src[18], src[19], src[20], src[21], src[22], src[23],
            ]),
            auth_tag64,
        })
    }
}

/// Zero-heap legacy `MDA1` packet encoder (`32 B` header + `PCM16LE` or `0 B` DTX payload).
pub fn encode_mda1_pcm16_packet(
    hdr: &Mda1FrameHeader,
    samples: &[f32],
    out_buf: &mut [u8],
) -> Result<usize, CodecError> {
    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if vfc.version != 1 {
        return Err(CodecError::UnsupportedVersion(vfc.version));
    }
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_PCM16LE {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    let payload_bytes = if vfc.dtx {
        0
    } else {
        let expected_samples = (hdr.frame_samples as usize) * (vfc.channels as usize);
        if samples.len() != expected_samples {
            return Err(CodecError::InvalidPayloadLength {
                expected: expected_samples,
                actual: samples.len(),
            });
        }
        expected_samples * 2
    };
    let total_len = Mda1FrameHeader::WIRE_SIZE + payload_bytes;
    if out_buf.len() < total_len {
        return Err(CodecError::BufferTooShort {
            expected: total_len,
            actual: out_buf.len(),
        });
    }
    out_buf[..Mda1FrameHeader::WIRE_SIZE].copy_from_slice(&hdr.encode_to_array());
    if !vfc.dtx {
        encode_pcm16le_f32(samples, &mut out_buf[Mda1FrameHeader::WIRE_SIZE..total_len])?;
    }
    Ok(total_len)
}

/// Zero-heap legacy `MDA1` packet decoder. Returns `(header, decoded_sample_count)`.
pub fn decode_mda1_pcm16_packet(
    packet: &[u8],
    out_samples: &mut [f32],
) -> Result<(Mda1FrameHeader, usize), CodecError> {
    let hdr = Mda1FrameHeader::decode(packet)?;
    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_PCM16LE {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    let payload = &packet[Mda1FrameHeader::WIRE_SIZE..];
    if vfc.dtx {
        if !payload.is_empty() {
            return Err(CodecError::InvalidPayloadLength {
                expected: 0,
                actual: payload.len(),
            });
        }
        return Ok((hdr, 0));
    }
    let expected_bytes = (hdr.frame_samples as usize) * (vfc.channels as usize) * 2;
    if payload.len() != expected_bytes {
        return Err(CodecError::InvalidPayloadLength {
            expected: expected_bytes,
            actual: payload.len(),
        });
    }
    let decoded = decode_pcm16le_to_f32(payload, out_samples)?;
    Ok((hdr, decoded))
}

/// State of the zero-heap [`DtxDetector`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DtxState {
    Active,
    FadingOut { step_index: u8 },
    Dormant,
}

/// Decision returned by [`DtxDetector::process_frame`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DtxAction {
    /// Transmit full PCM audio frame (`D = 0`).
    TransmitAudio,
    /// Transmit 1 of the 3 smooth cosine fade-out tail frames (`D = 0`).
    TransmitFadeOut { step_index: u8 },
    /// Transmit empty-payload 1 Hz keep-alive heartbeat (`D = 1`).
    TransmitHeartbeat,
    /// Suppress transmission during silence sleep.
    Suppress,
}

/// Zero-heap DTX silence detector (RUST_CORE_SPEC §5.7.1).
///
/// - Enters fade-out after RMS remains below `-65 dBFS` for `500 ms` continuously.
/// - Emits 3 frames of smooth cosine fade-out across the tail.
/// - Sleeps in `Dormant`, emitting a 1 Hz (`1000 ms`) `D=1` empty-payload heartbeat.
/// - On wake, applies a `2 ms` (`96`-frame) cosine fade-in to protect the attack transient.
#[derive(Clone, Copy, Debug)]
pub struct DtxDetector {
    rms_threshold: f32,
    hold_duration_us: u64,
    heartbeat_interval_us: u64,
    state: DtxState,
    silent_accum_us: u64,
    dormant_since_heartbeat_us: u64,
    fade_in_remaining_frames: usize,
}

impl Default for DtxDetector {
    fn default() -> Self {
        Self::new()
    }
}

impl DtxDetector {
    /// Creates a detector using spec defaults (`-65 dBFS`, `500 ms` hold, `3`-frame fade-out, `1 Hz` heartbeat).
    #[inline]
    pub const fn new() -> Self {
        Self {
            rms_threshold: DTX_THRESHOLD_LINEAR,
            hold_duration_us: DTX_HOLD_US,
            heartbeat_interval_us: DTX_HEARTBEAT_INTERVAL_US,
            state: DtxState::Active,
            silent_accum_us: 0,
            dormant_since_heartbeat_us: 0,
            fade_in_remaining_frames: 0,
        }
    }

    #[inline]
    pub const fn state(&self) -> DtxState {
        self.state
    }

    #[inline]
    pub fn reset(&mut self) {
        self.state = DtxState::Active;
        self.silent_accum_us = 0;
        self.dormant_since_heartbeat_us = 0;
        self.fade_in_remaining_frames = 0;
    }

    /// Computes RMS amplitude of an interleaved buffer (zero heap).
    #[inline]
    pub fn compute_rms(samples: &[f32]) -> f32 {
        if samples.is_empty() {
            return 0.0;
        }
        let mut sum_sq: f64 = 0.0;
        for &s in samples {
            let v = flush_denormal(s) as f64;
            sum_sq += v * v;
        }
        ((sum_sq / (samples.len() as f64)).sqrt()) as f32
    }

    /// Evaluates one audio frame in-place (applying fade-out or wake fade-in when needed)
    /// and returns the resulting [`DtxAction`].
    pub fn process_frame(
        &mut self,
        interleaved: &mut [f32],
        channels: usize,
        frame_duration_us: u64,
    ) -> DtxAction {
        let ch = channels.max(1);
        let frames = interleaved.len() / ch;
        let rms = Self::compute_rms(interleaved);
        let is_silent = rms < self.rms_threshold;

        match self.state {
            DtxState::Active => {
                if is_silent {
                    self.silent_accum_us = self.silent_accum_us.saturating_add(frame_duration_us);
                    if self.silent_accum_us >= self.hold_duration_us {
                        self.state = DtxState::FadingOut { step_index: 0 };
                        return self.apply_fadeout_step(interleaved, ch, frames, 0);
                    }
                } else {
                    self.silent_accum_us = 0;
                }
                self.apply_wake_fadein(interleaved, ch, frames);
                DtxAction::TransmitAudio
            }
            DtxState::FadingOut { step_index } => {
                if !is_silent {
                    self.state = DtxState::Active;
                    self.silent_accum_us = 0;
                    self.fade_in_remaining_frames = DTX_WAKE_FADEIN_FRAMES;
                    self.apply_wake_fadein(interleaved, ch, frames);
                    return DtxAction::TransmitAudio;
                }
                self.apply_fadeout_step(interleaved, ch, frames, step_index)
            }
            DtxState::Dormant => {
                if !is_silent {
                    self.state = DtxState::Active;
                    self.silent_accum_us = 0;
                    self.dormant_since_heartbeat_us = 0;
                    self.fade_in_remaining_frames = DTX_WAKE_FADEIN_FRAMES;
                    self.apply_wake_fadein(interleaved, ch, frames);
                    return DtxAction::TransmitAudio;
                }
                self.dormant_since_heartbeat_us = self
                    .dormant_since_heartbeat_us
                    .saturating_add(frame_duration_us);
                if self.dormant_since_heartbeat_us >= self.heartbeat_interval_us {
                    self.dormant_since_heartbeat_us -= self.heartbeat_interval_us;
                    DtxAction::TransmitHeartbeat
                } else {
                    DtxAction::Suppress
                }
            }
        }
    }

    fn apply_fadeout_step(
        &mut self,
        interleaved: &mut [f32],
        ch: usize,
        frames: usize,
        step_index: u8,
    ) -> DtxAction {
        let total_frames = (DTX_FADEOUT_FRAMES as usize) * frames.max(1);
        let base_frame = (step_index as usize) * frames;
        for f in 0..frames {
            let progress = ((base_frame + f + 1) as f32) / (total_frames as f32);
            let gain = (progress * FRAC_PI_2).cos().max(0.0);
            for c in 0..ch {
                let idx = f * ch + c;
                interleaved[idx] = flush_denormal(interleaved[idx] * gain);
            }
        }
        let next = step_index + 1;
        if next >= DTX_FADEOUT_FRAMES {
            self.state = DtxState::Dormant;
            // Emit first heartbeat immediately upon entering Dormant on the next silent tick
            // after 1 s (keep-alive timer starts at 0).
            self.dormant_since_heartbeat_us = 0;
        } else {
            self.state = DtxState::FadingOut { step_index: next };
        }
        DtxAction::TransmitFadeOut { step_index }
    }

    fn apply_wake_fadein(&mut self, interleaved: &mut [f32], ch: usize, frames: usize) {
        if self.fade_in_remaining_frames == 0 {
            return;
        }
        let done_before = DTX_WAKE_FADEIN_FRAMES.saturating_sub(self.fade_in_remaining_frames);
        let to_apply = frames.min(self.fade_in_remaining_frames);
        for f in 0..to_apply {
            let progress = ((done_before + f + 1) as f32) / (DTX_WAKE_FADEIN_FRAMES as f32);
            let gain = (progress * FRAC_PI_2).sin();
            for c in 0..ch {
                let idx = f * ch + c;
                interleaved[idx] = flush_denormal(interleaved[idx] * gain);
            }
        }
        self.fade_in_remaining_frames = self.fade_in_remaining_frames.saturating_sub(to_apply);
    }
}

/// Phase 1.5 bundled 48 kHz 5 ms Fullband CELT Opus codec descriptor implementing [`PcmCodec`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct OpusCeltCodec {
    channels: u8,
    bitrate_bps: i32,
}

impl OpusCeltCodec {
    /// 5 ms stereo system audio Opus CELT codec (`240` frames @ `96 kbps`).
    #[inline]
    pub const fn system_stereo_5ms() -> Self {
        Self {
            channels: SYS_AUDIO_CHANNELS,
            bitrate_bps: OPUS_DEFAULT_BITRATE_BPS,
        }
    }

    /// 5 ms mono Opus CELT codec (`240` frames @ `96 kbps`).
    #[inline]
    pub const fn mono_5ms() -> Self {
        Self {
            channels: MIC_AUDIO_CHANNELS,
            bitrate_bps: OPUS_DEFAULT_BITRATE_BPS,
        }
    }

    /// Creates a descriptor with explicit channel count (`1` or `2`) and target bitrate (`bps`).
    #[inline]
    pub const fn with_bitrate(channels: u8, bitrate_bps: i32) -> Self {
        Self {
            channels,
            bitrate_bps,
        }
    }

    #[inline]
    pub const fn channels(&self) -> u8 {
        self.channels
    }

    #[inline]
    pub const fn bitrate_bps(&self) -> i32 {
        self.bitrate_bps
    }

    /// Algorithmic lookahead delay (`2500 us` = `120` samples @ 48 kHz).
    #[inline]
    pub const fn algo_delay_us(&self) -> u32 {
        OPUS_ALGO_DELAY_US
    }
}

impl PcmCodec for OpusCeltCodec {
    #[inline]
    fn codec_id(&self) -> u8 {
        CODEC_ID_OPUS
    }

    #[inline]
    fn frame_samples(&self) -> u16 {
        SYS_AUDIO_FRAME_SAMPLES
    }
}

/// Zero-heap `MDA2` Opus packet assembler (`40 B` header + optional `REDUNDANT_PREV` payload,
/// RUST_CORE_SPEC §5.7.3).
///
/// Wire payload layout:
/// - `vfc.dtx == true`: `0 B` payload.
/// - `(hdr.sync_flags & SYNC_FLAG_REDUNDANT_PREV) != 0`: `[u16 cur_len (BE)][cur_opus][prev_opus?]`.
/// - Otherwise: `[cur_opus]`.
pub fn encode_mda2_opus_packet(
    hdr: &Mda2FrameHeader,
    cur_opus: &[u8],
    prev_opus: Option<&[u8]>,
    out_buf: &mut [u8],
) -> Result<usize, CodecError> {
    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if vfc.version != 2 {
        return Err(CodecError::UnsupportedVersion(vfc.version));
    }
    if !vfc.encrypted {
        return Err(CodecError::UnencryptedMda2Rejected);
    }
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_OPUS {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    if hdr.stream_kind != STREAM_KIND_HOST_SYSTEM_AUDIO
        && hdr.stream_kind != STREAM_KIND_GLOBAL_ACTIVE_MIC
    {
        return Err(CodecError::InvalidStreamKind(hdr.stream_kind));
    }

    if vfc.dtx {
        if out_buf.len() < Mda2FrameHeader::WIRE_SIZE {
            return Err(CodecError::BufferTooShort {
                expected: Mda2FrameHeader::WIRE_SIZE,
                actual: out_buf.len(),
            });
        }
        out_buf[..Mda2FrameHeader::WIRE_SIZE].copy_from_slice(&hdr.encode_to_array());
        return Ok(Mda2FrameHeader::WIRE_SIZE);
    }

    if cur_opus.is_empty() || cur_opus.len() > usize::from(u16::MAX) {
        return Err(CodecError::InvalidPayloadLength {
            expected: 1,
            actual: cur_opus.len(),
        });
    }

    let has_redundant_flag = (hdr.sync_flags & SYNC_FLAG_REDUNDANT_PREV) != 0;
    let prev = if has_redundant_flag {
        prev_opus.unwrap_or(&[])
    } else {
        &[]
    };
    let payload_len = if has_redundant_flag {
        2usize
            .saturating_add(cur_opus.len())
            .saturating_add(prev.len())
    } else {
        cur_opus.len()
    };
    let total_len = Mda2FrameHeader::WIRE_SIZE.saturating_add(payload_len);
    if out_buf.len() < total_len {
        return Err(CodecError::BufferTooShort {
            expected: total_len,
            actual: out_buf.len(),
        });
    }

    out_buf[..Mda2FrameHeader::WIRE_SIZE].copy_from_slice(&hdr.encode_to_array());
    let mut cursor = Mda2FrameHeader::WIRE_SIZE;
    if has_redundant_flag {
        let cur_len_be = (cur_opus.len() as u16).to_be_bytes();
        out_buf[cursor..cursor + 2].copy_from_slice(&cur_len_be);
        cursor += 2;
    }
    out_buf[cursor..cursor + cur_opus.len()].copy_from_slice(cur_opus);
    cursor += cur_opus.len();
    if !prev.is_empty() {
        out_buf[cursor..cursor + prev.len()].copy_from_slice(prev);
        cursor += prev.len();
    }
    Ok(cursor)
}

/// Zero-copy decoded `MDA2` Opus packet tuple: `(header, cur_opus, optional_prev_opus)`.
pub type DecodedMda2OpusPayload<'a> = (Mda2FrameHeader, &'a [u8], Option<&'a [u8]>);

/// Zero-copy `MDA2` Opus packet parser returning `(header, cur_opus, prev_opus)`.
///
/// Strictly validates magic (`MDA2`), version (`2`), encryption flag (`E=1`), channels (`1|2`),
/// codec ID (`CODEC_ID_OPUS`), stream kind, and `REDUNDANT_PREV` length prefix bounds.
pub fn decode_mda2_opus_payload(packet: &[u8]) -> Result<DecodedMda2OpusPayload<'_>, CodecError> {
    if packet.len() < Mda2FrameHeader::WIRE_SIZE {
        return Err(CodecError::BufferTooShort {
            expected: Mda2FrameHeader::WIRE_SIZE,
            actual: packet.len(),
        });
    }
    let hdr = Mda2FrameHeader::decode(packet).map_err(|_| {
        let magic = [packet[0], packet[1], packet[2], packet[3]];
        if magic != midisplay_proto::MAGIC_AUDIO_V2 {
            CodecError::InvalidMagic(magic)
        } else {
            CodecError::UnsupportedVersion(packet[4] >> 6)
        }
    })?;

    let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
    if !vfc.encrypted {
        return Err(CodecError::UnencryptedMda2Rejected);
    }
    if vfc.channels != 1 && vfc.channels != 2 {
        return Err(CodecError::InvalidChannels(vfc.channels));
    }
    if vfc.codec_id != CODEC_ID_OPUS {
        return Err(CodecError::UnsupportedCodec(vfc.codec_id));
    }
    if hdr.stream_kind != STREAM_KIND_HOST_SYSTEM_AUDIO
        && hdr.stream_kind != STREAM_KIND_GLOBAL_ACTIVE_MIC
    {
        return Err(CodecError::InvalidStreamKind(hdr.stream_kind));
    }

    let payload = &packet[Mda2FrameHeader::WIRE_SIZE..];
    if vfc.dtx {
        if !payload.is_empty() {
            return Err(CodecError::InvalidPayloadLength {
                expected: 0,
                actual: payload.len(),
            });
        }
        return Ok((hdr, &[], None));
    }

    if (hdr.sync_flags & SYNC_FLAG_REDUNDANT_PREV) != 0 {
        if payload.len() < 2 {
            return Err(CodecError::InvalidPayloadLength {
                expected: 2,
                actual: payload.len(),
            });
        }
        let cur_len = usize::from(u16::from_be_bytes([payload[0], payload[1]]));
        if cur_len == 0 || 2usize.saturating_add(cur_len) > payload.len() {
            return Err(CodecError::InvalidPayloadLength {
                expected: 2usize.saturating_add(cur_len.max(1)),
                actual: payload.len(),
            });
        }
        let cur = &payload[2..2 + cur_len];
        let rem = &payload[2 + cur_len..];
        let prev = if rem.is_empty() { None } else { Some(rem) };
        Ok((hdr, cur, prev))
    } else {
        if payload.is_empty() {
            return Err(CodecError::InvalidPayloadLength {
                expected: 1,
                actual: 0,
            });
        }
        Ok((hdr, payload, None))
    }
}

/// Active transport audio codec chosen by [`AdaptiveCodecSelector`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ActiveAudioCodec {
    #[default]
    Pcm16Le,
    OpusCelt5ms,
}

impl ActiveAudioCodec {
    #[inline]
    pub const fn codec_id(self) -> u8 {
        match self {
            Self::Pcm16Le => CODEC_ID_PCM16LE,
            Self::OpusCelt5ms => CODEC_ID_OPUS,
        }
    }

    #[inline]
    pub const fn algo_delay_us(self) -> u32 {
        match self {
            Self::Pcm16Le => 0,
            Self::OpusCelt5ms => OPUS_ALGO_DELAY_US,
        }
    }
}

/// Hysteresis state machine selecting between lossless `PCM16LE` and 5 ms CELT `Opus`
/// according to RUST_CORE_SPEC §5.7.3.
///
/// - Switch up (`PCM16LE -> Opus`): `loss_pct > 2.0% || jitter_us > 12_000 us` sustained `>= 3 s`.
/// - Switch down (`Opus -> PCM16LE`): `loss_pct < 0.5% && jitter_us < 6_000 us` sustained `>= 15 s`.
/// - Gated by `local_bundled_opus && opus_fallback_enabled && peer_cap_opus`; if any gate is
///   `false`, immediately locks/reverts to `Pcm16Le`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AdaptiveCodecSelector {
    local_bundled_opus: bool,
    opus_fallback_enabled: bool,
    peer_cap_opus: bool,
    active_codec: ActiveAudioCodec,
    degraded_since_us: Option<i64>,
    stable_since_us: Option<i64>,
}

impl AdaptiveCodecSelector {
    /// Creates a selector using the compile-time `bundled-opus` capability.
    #[inline]
    pub const fn new(opus_fallback_enabled: bool, peer_cap_opus: bool) -> Self {
        Self::with_local_support(
            OpusCeltEncoder::is_bundled(),
            opus_fallback_enabled,
            peer_cap_opus,
        )
    }

    /// Creates a selector with an explicit `local_bundled_opus` capability flag (useful for tests).
    #[inline]
    pub const fn with_local_support(
        local_bundled_opus: bool,
        opus_fallback_enabled: bool,
        peer_cap_opus: bool,
    ) -> Self {
        Self {
            local_bundled_opus,
            opus_fallback_enabled,
            peer_cap_opus,
            active_codec: ActiveAudioCodec::Pcm16Le,
            degraded_since_us: None,
            stable_since_us: None,
        }
    }

    #[inline]
    pub const fn opus_allowed(&self) -> bool {
        self.local_bundled_opus && self.opus_fallback_enabled && self.peer_cap_opus
    }

    #[inline]
    pub const fn active_codec(&self) -> ActiveAudioCodec {
        self.active_codec
    }

    #[inline]
    pub const fn algo_delay_us(&self) -> u32 {
        self.active_codec.algo_delay_us()
    }

    #[inline]
    pub fn set_opus_fallback_enabled(&mut self, enabled: bool) {
        self.opus_fallback_enabled = enabled;
        if !self.opus_allowed() {
            self.active_codec = ActiveAudioCodec::Pcm16Le;
            self.degraded_since_us = None;
            self.stable_since_us = None;
        }
    }

    #[inline]
    pub fn set_peer_cap_opus(&mut self, peer_cap_opus: bool) {
        self.peer_cap_opus = peer_cap_opus;
        if !self.opus_allowed() {
            self.active_codec = ActiveAudioCodec::Pcm16Le;
            self.degraded_since_us = None;
            self.stable_since_us = None;
        }
    }

    #[inline]
    pub fn reset(&mut self) {
        self.active_codec = ActiveAudioCodec::Pcm16Le;
        self.degraded_since_us = None;
        self.stable_since_us = None;
    }

    /// Feeds receiver network telemetry (`now_us`, `loss_pct`, `jitter_us`) and returns the
    /// resulting [`ActiveAudioCodec`].
    pub fn observe_network(
        &mut self,
        now_us: i64,
        loss_pct: f32,
        jitter_us: u32,
    ) -> ActiveAudioCodec {
        if !self.opus_allowed() {
            self.active_codec = ActiveAudioCodec::Pcm16Le;
            self.degraded_since_us = None;
            self.stable_since_us = None;
            return self.active_codec;
        }

        let loss = if loss_pct.is_finite() { loss_pct } else { 0.0 };

        match self.active_codec {
            ActiveAudioCodec::Pcm16Le => {
                let degraded =
                    loss > OPUS_SWITCH_UP_LOSS_PCT || jitter_us > OPUS_SWITCH_UP_JITTER_US;
                if degraded {
                    let start = *self.degraded_since_us.get_or_insert(now_us);
                    if now_us.saturating_sub(start) >= OPUS_SWITCH_UP_HOLD_US {
                        self.active_codec = ActiveAudioCodec::OpusCelt5ms;
                        self.degraded_since_us = None;
                        self.stable_since_us = None;
                    }
                } else {
                    self.degraded_since_us = None;
                }
            }
            ActiveAudioCodec::OpusCelt5ms => {
                let stable =
                    loss < OPUS_SWITCH_DOWN_LOSS_PCT && jitter_us < OPUS_SWITCH_DOWN_JITTER_US;
                if stable {
                    let start = *self.stable_since_us.get_or_insert(now_us);
                    if now_us.saturating_sub(start) >= OPUS_SWITCH_DOWN_HOLD_US {
                        self.active_codec = ActiveAudioCodec::Pcm16Le;
                        self.stable_since_us = None;
                        self.degraded_since_us = None;
                    }
                } else {
                    self.stable_since_us = None;
                }
            }
        }

        self.active_codec
    }
}

#[inline]
const fn empty_mda2_header() -> Mda2FrameHeader {
    Mda2FrameHeader {
        ver_flags_codec: 0,
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: 0,
        source_host_short_id: 0,
        seq_num: 0,
        unified_capture_ts_us: 0,
        group_playout_delay_us: 0,
        sync_epoch: 0,
        sync_flags: 0,
        clk_epoch_low8: 0,
        auth_tag64: [0u8; 8],
    }
}

/// One pre-sized stack-allocated `MDA2` packet produced by [`AdaptiveAudioTx`].
#[derive(Clone, Copy, Debug)]
pub struct EncodedAudioPacket {
    pub bytes: [u8; MDA2_MAX_PACKET_BYTES],
    pub len: usize,
    pub header: Mda2FrameHeader,
    pub codec: ActiveAudioCodec,
}

impl EncodedAudioPacket {
    #[inline]
    pub const fn empty() -> Self {
        Self {
            bytes: [0u8; MDA2_MAX_PACKET_BYTES],
            len: 0,
            header: empty_mda2_header(),
            codec: ActiveAudioCodec::Pcm16Le,
        }
    }

    #[inline]
    pub fn as_slice(&self) -> &[u8] {
        &self.bytes[..self.len]
    }
}

impl Default for EncodedAudioPacket {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

/// Fixed-capacity (`0..=2`) stack output container for [`AdaptiveAudioTx::encode_frame`] (zero heap).
///
/// Emits `1` packet on steady-state frames and `PCM16LE -> Opus`, and `2` packets on the
/// `Opus -> PCM16LE` transition frame (a `120`-frame `2.5 ms` lookahead bridge packet followed
/// by the current `240`-frame `5 ms` `PCM16LE` packet).
#[derive(Clone, Copy, Debug)]
pub struct EncodedAudioPackets {
    packets: [EncodedAudioPacket; 2],
    count: usize,
}

impl EncodedAudioPackets {
    #[inline]
    pub const fn empty() -> Self {
        Self {
            packets: [EncodedAudioPacket::empty(), EncodedAudioPacket::empty()],
            count: 0,
        }
    }

    #[inline]
    pub const fn len(&self) -> usize {
        self.count
    }

    #[inline]
    pub const fn is_empty(&self) -> bool {
        self.count == 0
    }

    #[inline]
    pub fn as_slice(&self) -> &[EncodedAudioPacket] {
        &self.packets[..self.count]
    }

    #[inline]
    pub fn iter(&self) -> core::slice::Iter<'_, EncodedAudioPacket> {
        self.as_slice().iter()
    }
}

impl Default for EncodedAudioPackets {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

/// One pre-sized stack-allocated decoded PCM frame produced by [`AdaptiveAudioRx`].
#[derive(Clone, Copy, Debug)]
pub struct DecodedAudioFrame {
    pub samples: [f32; MAX_INTERLEAVED_SAMPLES_5MS],
    pub sample_count: usize,
    pub frame_samples: u16,
    pub channels: u8,
    pub codec: ActiveAudioCodec,
    pub seq_num: u32,
    pub unified_capture_ts_us: i64,
    pub recovered_from_redundant: bool,
    pub is_plc: bool,
}

impl DecodedAudioFrame {
    #[inline]
    pub const fn empty() -> Self {
        Self {
            samples: [0.0; MAX_INTERLEAVED_SAMPLES_5MS],
            sample_count: 0,
            frame_samples: 0,
            channels: 0,
            codec: ActiveAudioCodec::Pcm16Le,
            seq_num: 0,
            unified_capture_ts_us: 0,
            recovered_from_redundant: false,
            is_plc: false,
        }
    }

    #[inline]
    pub fn pcm(&self) -> &[f32] {
        &self.samples[..self.sample_count]
    }
}

impl Default for DecodedAudioFrame {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

/// Fixed-capacity (`0..=2`) stack output container for [`AdaptiveAudioRx::decode_packet`] (zero heap).
#[derive(Clone, Copy, Debug)]
pub struct DecodedAudioFrames {
    frames: [DecodedAudioFrame; 2],
    count: usize,
}

impl DecodedAudioFrames {
    #[inline]
    pub const fn empty() -> Self {
        Self {
            frames: [DecodedAudioFrame::empty(), DecodedAudioFrame::empty()],
            count: 0,
        }
    }

    #[inline]
    pub const fn len(&self) -> usize {
        self.count
    }

    #[inline]
    pub const fn is_empty(&self) -> bool {
        self.count == 0
    }

    #[inline]
    pub fn as_slice(&self) -> &[DecodedAudioFrame] {
        &self.frames[..self.count]
    }

    #[inline]
    pub fn iter(&self) -> core::slice::Iter<'_, DecodedAudioFrame> {
        self.as_slice().iter()
    }
}

impl Default for DecodedAudioFrames {
    #[inline]
    fn default() -> Self {
        Self::empty()
    }
}

/// Zero-heap adaptive TX audio pipeline handling `PCM16LE <-> Opus 5ms CELT` seamless switching,
/// `2.5 ms` lookahead timestamp alignment, and `REDUNDANT_PREV` single-loss redundancy.
pub struct AdaptiveAudioTx {
    channels: u8,
    opus_encoder: Option<OpusCeltEncoder>,
    active_codec: ActiveAudioCodec,
    next_seq: u32,
    prev_pcm: [f32; MAX_INTERLEAVED_SAMPLES_5MS],
    has_prev_pcm: bool,
    prev_opus: [u8; OPUS_MAX_FRAME_BYTES],
    prev_opus_len: usize,
    cur_opus_scratch: [u8; OPUS_MAX_FRAME_BYTES],
}

impl AdaptiveAudioTx {
    /// Creates an adaptive TX pipeline for `channels` (`1` or `2`).
    ///
    /// Pre-allocates the bundled [`OpusCeltEncoder`] once when compiled with `bundled-opus`;
    /// when `bundled-opus` is disabled, succeeds with `PCM16LE`-only operation (`0` heap allocs
    /// in the encoding hot path).
    pub fn new(channels: u8, bitrate_bps: i32) -> Result<Self, CodecError> {
        if channels != 1 && channels != 2 {
            return Err(CodecError::InvalidChannels(channels));
        }
        let opus_encoder = if OpusCeltEncoder::is_bundled() {
            Some(OpusCeltEncoder::new(channels, bitrate_bps)?)
        } else {
            None
        };
        Ok(Self {
            channels,
            opus_encoder,
            active_codec: ActiveAudioCodec::Pcm16Le,
            next_seq: 0,
            prev_pcm: [0.0; MAX_INTERLEAVED_SAMPLES_5MS],
            has_prev_pcm: false,
            prev_opus: [0u8; OPUS_MAX_FRAME_BYTES],
            prev_opus_len: 0,
            cur_opus_scratch: [0u8; OPUS_MAX_FRAME_BYTES],
        })
    }

    #[inline]
    pub const fn channels(&self) -> u8 {
        self.channels
    }

    #[inline]
    pub const fn active_codec(&self) -> ActiveAudioCodec {
        self.active_codec
    }

    #[inline]
    pub const fn algo_delay_us(&self) -> u32 {
        self.active_codec.algo_delay_us()
    }

    #[inline]
    pub const fn is_opus_available(&self) -> bool {
        self.opus_encoder.is_some()
    }

    #[inline]
    pub const fn next_seq(&self) -> u32 {
        self.next_seq
    }

    #[inline]
    pub fn set_next_seq(&mut self, seq: u32) {
        self.next_seq = seq;
    }

    pub fn set_bitrate(&mut self, bitrate_bps: i32) -> Result<(), OpusError> {
        match self.opus_encoder.as_mut() {
            Some(enc) => enc.set_bitrate(bitrate_bps),
            None => Err(OpusError::NotBundled),
        }
    }

    /// Resets codec transition history and encoder DSP state (zero heap allocation).
    pub fn reset(&mut self) {
        if let Some(enc) = self.opus_encoder.as_mut() {
            enc.reset();
        }
        self.active_codec = ActiveAudioCodec::Pcm16Le;
        self.prev_pcm = [0.0; MAX_INTERLEAVED_SAMPLES_5MS];
        self.has_prev_pcm = false;
        self.prev_opus_len = 0;
    }

    /// Encodes one 5 ms (`240 * channels`) frame into a stack-allocated [`EncodedAudioPackets`]
    /// container (zero heap allocation).
    pub fn encode_frame(
        &mut self,
        base_hdr: &Mda2FrameHeader,
        target_codec: ActiveAudioCodec,
        interleaved_pcm: &[f32],
    ) -> Result<EncodedAudioPackets, CodecError> {
        let mut out = EncodedAudioPackets::empty();
        self.encode_frame_into(base_hdr, target_codec, interleaved_pcm, &mut out)?;
        Ok(out)
    }

    /// Encodes one 5 ms (`240 * channels`) frame directly into a caller-supplied
    /// [`EncodedAudioPackets`] buffer (zero heap allocation).
    pub fn encode_frame_into(
        &mut self,
        base_hdr: &Mda2FrameHeader,
        target_codec: ActiveAudioCodec,
        interleaved_pcm: &[f32],
        out: &mut EncodedAudioPackets,
    ) -> Result<(), CodecError> {
        let ch = usize::from(self.channels);
        let expected_samples = OPUS_FRAME_SAMPLES_5MS * ch;
        if interleaved_pcm.len() != expected_samples {
            return Err(CodecError::InvalidPayloadLength {
                expected: expected_samples,
                actual: interleaved_pcm.len(),
            });
        }

        out.count = 0;
        let effective_codec =
            if target_codec == ActiveAudioCodec::OpusCelt5ms && self.opus_encoder.is_some() {
                ActiveAudioCodec::OpusCelt5ms
            } else {
                ActiveAudioCodec::Pcm16Le
            };

        match (self.active_codec, effective_codec) {
            (ActiveAudioCodec::Pcm16Le, ActiveAudioCodec::Pcm16Le) => {
                let hdr = self.build_header(
                    base_hdr,
                    ActiveAudioCodec::Pcm16Le,
                    OPUS_FRAME_SAMPLES_5MS as u16,
                    base_hdr.unified_capture_ts_us,
                    false,
                );
                let len = encode_mda2_pcm16_packet(
                    &hdr,
                    interleaved_pcm,
                    &mut out.packets[0].bytes,
                )?;
                out.packets[0].len = len;
                out.packets[0].header = hdr;
                out.packets[0].codec = ActiveAudioCodec::Pcm16Le;
                out.count = 1;
            }
            (ActiveAudioCodec::Pcm16Le, ActiveAudioCodec::OpusCelt5ms) => {
                let enc = self
                    .opus_encoder
                    .as_mut()
                    .ok_or(CodecError::UnsupportedCodec(CODEC_ID_OPUS))?;
                enc.reset();

                let has_warmup = self.has_prev_pcm;
                if has_warmup {
                    let prev_len =
                        enc.encode_5ms(&self.prev_pcm[..expected_samples], &mut self.prev_opus)?;
                    self.prev_opus_len = prev_len;
                } else {
                    self.prev_opus_len = 0;
                }

                let cur_len = enc.encode_5ms(interleaved_pcm, &mut self.cur_opus_scratch)?;
                let opus_ts = base_hdr
                    .unified_capture_ts_us
                    .saturating_sub(i64::from(OPUS_ALGO_DELAY_US));
                let hdr = self.build_header(
                    base_hdr,
                    ActiveAudioCodec::OpusCelt5ms,
                    OPUS_FRAME_SAMPLES_5MS as u16,
                    opus_ts,
                    has_warmup,
                );
                let prev_slice = if has_warmup {
                    Some(&self.prev_opus[..self.prev_opus_len])
                } else {
                    None
                };
                let len = encode_mda2_opus_packet(
                    &hdr,
                    &self.cur_opus_scratch[..cur_len],
                    prev_slice,
                    &mut out.packets[0].bytes,
                )?;
                out.packets[0].len = len;
                out.packets[0].header = hdr;
                out.packets[0].codec = ActiveAudioCodec::OpusCelt5ms;
                out.count = 1;

                self.prev_opus[..cur_len].copy_from_slice(&self.cur_opus_scratch[..cur_len]);
                self.prev_opus_len = cur_len;
                self.active_codec = ActiveAudioCodec::OpusCelt5ms;
            }
            (ActiveAudioCodec::OpusCelt5ms, ActiveAudioCodec::OpusCelt5ms) => {
                let enc = self
                    .opus_encoder
                    .as_mut()
                    .ok_or(CodecError::UnsupportedCodec(CODEC_ID_OPUS))?;
                let cur_len = enc.encode_5ms(interleaved_pcm, &mut self.cur_opus_scratch)?;
                let has_prev = self.prev_opus_len > 0;
                let opus_ts = base_hdr
                    .unified_capture_ts_us
                    .saturating_sub(i64::from(OPUS_ALGO_DELAY_US));
                let hdr = self.build_header(
                    base_hdr,
                    ActiveAudioCodec::OpusCelt5ms,
                    OPUS_FRAME_SAMPLES_5MS as u16,
                    opus_ts,
                    has_prev,
                );
                let prev_slice = if has_prev {
                    Some(&self.prev_opus[..self.prev_opus_len])
                } else {
                    None
                };
                let len = encode_mda2_opus_packet(
                    &hdr,
                    &self.cur_opus_scratch[..cur_len],
                    prev_slice,
                    &mut out.packets[0].bytes,
                )?;
                out.packets[0].len = len;
                out.packets[0].header = hdr;
                out.packets[0].codec = ActiveAudioCodec::OpusCelt5ms;
                out.count = 1;

                self.prev_opus[..cur_len].copy_from_slice(&self.cur_opus_scratch[..cur_len]);
                self.prev_opus_len = cur_len;
            }
            (ActiveAudioCodec::OpusCelt5ms, ActiveAudioCodec::Pcm16Le) => {
                let mut idx = 0usize;
                if self.has_prev_pcm {
                    let tail_start = OPUS_LOOKAHEAD_SAMPLES * ch;
                    let bridge_ts = base_hdr
                        .unified_capture_ts_us
                        .saturating_sub(i64::from(OPUS_ALGO_DELAY_US));
                    let bridge_hdr = self.build_header(
                        base_hdr,
                        ActiveAudioCodec::Pcm16Le,
                        OPUS_LOOKAHEAD_SAMPLES as u16,
                        bridge_ts,
                        false,
                    );
                    let bridge_len = encode_mda2_pcm16_packet(
                        &bridge_hdr,
                        &self.prev_pcm[tail_start..expected_samples],
                        &mut out.packets[idx].bytes,
                    )?;
                    out.packets[idx].len = bridge_len;
                    out.packets[idx].header = bridge_hdr;
                    out.packets[idx].codec = ActiveAudioCodec::Pcm16Le;
                    idx += 1;
                }

                let cur_hdr = self.build_header(
                    base_hdr,
                    ActiveAudioCodec::Pcm16Le,
                    OPUS_FRAME_SAMPLES_5MS as u16,
                    base_hdr.unified_capture_ts_us,
                    false,
                );
                let cur_len = encode_mda2_pcm16_packet(
                    &cur_hdr,
                    interleaved_pcm,
                    &mut out.packets[idx].bytes,
                )?;
                out.packets[idx].len = cur_len;
                out.packets[idx].header = cur_hdr;
                out.packets[idx].codec = ActiveAudioCodec::Pcm16Le;
                idx += 1;
                out.count = idx;

                self.prev_opus_len = 0;
                self.active_codec = ActiveAudioCodec::Pcm16Le;
            }
        }

        self.prev_pcm[..expected_samples].copy_from_slice(interleaved_pcm);
        self.has_prev_pcm = true;
        Ok(())
    }

    fn build_header(
        &mut self,
        base: &Mda2FrameHeader,
        codec: ActiveAudioCodec,
        frame_samples: u16,
        unified_capture_ts_us: i64,
        redundant_prev: bool,
    ) -> Mda2FrameHeader {
        let seq = self.next_seq;
        self.next_seq = self.next_seq.wrapping_add(1);

        let vfc = VerFlagsCodec {
            version: 2,
            dtx: false,
            encrypted: true,
            channels: self.channels,
            codec_id: codec.codec_id(),
        };
        let sync_flags = if redundant_prev {
            base.sync_flags | SYNC_FLAG_REDUNDANT_PREV
        } else {
            base.sync_flags & !SYNC_FLAG_REDUNDANT_PREV
        };

        Mda2FrameHeader {
            ver_flags_codec: vfc.to_byte(),
            stream_kind: base.stream_kind,
            frame_samples,
            source_host_short_id: base.source_host_short_id,
            seq_num: seq,
            unified_capture_ts_us,
            group_playout_delay_us: base.group_playout_delay_us,
            sync_epoch: base.sync_epoch,
            sync_flags,
            clk_epoch_low8: base.clk_epoch_low8,
            auth_tag64: base.auth_tag64,
        }
    }
}

/// Zero-heap adaptive RX audio pipeline handling `PCM16LE <-> Opus 5ms CELT` click-free
/// boundary smoothing (`< -60 dBFS`), `REDUNDANT_PREV` single-packet recovery, and native PLC.
pub struct AdaptiveAudioRx {
    channels: u8,
    opus_decoder: Option<OpusCeltDecoder>,
    last_codec: Option<ActiveAudioCodec>,
    last_decoded_seq: Option<u32>,
    last_decoded_ts_us: Option<i64>,
    last_emitted_sample: [f32; 2],
    prev_emitted_sample: [f32; 2],
    has_last_emitted: bool,
    scratch_pcm: [f32; MAX_INTERLEAVED_SAMPLES_5MS],
}

impl AdaptiveAudioRx {
    /// Creates an adaptive RX pipeline for `channels` (`1` or `2`).
    ///
    /// Pre-allocates the bundled [`OpusCeltDecoder`] once when compiled with `bundled-opus`;
    /// when `bundled-opus` is disabled, decodes `PCM16LE` packets normally and returns
    /// `Err(CodecError::UnsupportedCodec(CODEC_ID_OPUS))` on Opus packets.
    pub fn new(channels: u8) -> Result<Self, CodecError> {
        if channels != 1 && channels != 2 {
            return Err(CodecError::InvalidChannels(channels));
        }
        let opus_decoder = if OpusCeltDecoder::is_bundled() {
            Some(OpusCeltDecoder::new(channels)?)
        } else {
            None
        };
        Ok(Self {
            channels,
            opus_decoder,
            last_codec: None,
            last_decoded_seq: None,
            last_decoded_ts_us: None,
            last_emitted_sample: [0.0; 2],
            prev_emitted_sample: [0.0; 2],
            has_last_emitted: false,
            scratch_pcm: [0.0; MAX_INTERLEAVED_SAMPLES_5MS],
        })
    }

    #[inline]
    pub const fn channels(&self) -> u8 {
        self.channels
    }

    #[inline]
    pub const fn last_codec(&self) -> Option<ActiveAudioCodec> {
        self.last_codec
    }

    #[inline]
    pub const fn last_decoded_seq(&self) -> Option<u32> {
        self.last_decoded_seq
    }

    /// Resets sequence tracking, boundary memory, and decoder DSP state (zero heap allocation).
    pub fn reset(&mut self) {
        if let Some(dec) = self.opus_decoder.as_mut() {
            dec.reset();
        }
        self.last_codec = None;
        self.last_decoded_seq = None;
        self.last_decoded_ts_us = None;
        self.last_emitted_sample = [0.0; 2];
        self.prev_emitted_sample = [0.0; 2];
        self.has_last_emitted = false;
    }

    /// Decodes one `MDA2` (`PCM16LE` or `Opus`) packet into a stack-allocated
    /// [`DecodedAudioFrames`] container (`0..=2` frames, zero heap allocation).
    pub fn decode_packet(&mut self, packet: &[u8]) -> Result<DecodedAudioFrames, CodecError> {
        let mut out = DecodedAudioFrames::empty();
        self.decode_packet_into(packet, &mut out)?;
        Ok(out)
    }

    /// Decodes one `MDA2` packet directly into a caller-supplied [`DecodedAudioFrames`] buffer
    /// (zero heap allocation).
    pub fn decode_packet_into(
        &mut self,
        packet: &[u8],
        out: &mut DecodedAudioFrames,
    ) -> Result<(), CodecError> {
        out.count = 0;
        if packet.len() < Mda2FrameHeader::WIRE_SIZE {
            return Err(CodecError::BufferTooShort {
                expected: Mda2FrameHeader::WIRE_SIZE,
                actual: packet.len(),
            });
        }
        let peek_hdr = Mda2FrameHeader::decode(packet).map_err(|_| {
            let magic = [packet[0], packet[1], packet[2], packet[3]];
            if magic != midisplay_proto::MAGIC_AUDIO_V2 {
                CodecError::InvalidMagic(magic)
            } else {
                CodecError::UnsupportedVersion(packet[4] >> 6)
            }
        })?;
        let vfc = VerFlagsCodec::from_byte(peek_hdr.ver_flags_codec);
        if vfc.channels != self.channels {
            return Err(CodecError::InvalidChannels(vfc.channels));
        }

        if let Some(last_seq) = self.last_decoded_seq {
            let diff = peek_hdr.seq_num.wrapping_sub(last_seq) as i32;
            if diff <= 0 {
                let ts_jumped_forward = self.last_decoded_ts_us.is_some_and(|last_ts| {
                    peek_hdr.unified_capture_ts_us.saturating_sub(last_ts) > 500_000
                });
                let peer_restarted =
                    diff < -64 || (peek_hdr.seq_num < 32 && last_seq > 64) || ts_jumped_forward;
                if peer_restarted {
                    self.reset();
                } else {
                    // Late duplicate or reordered old packet: drop without disturbing decoder state.
                    return Ok(());
                }
            }
        }

        match vfc.codec_id {
            CODEC_ID_PCM16LE => self.decode_pcm16_branch(packet, out),
            CODEC_ID_OPUS => self.decode_opus_branch(packet, out),
            other => Err(CodecError::UnsupportedCodec(other)),
        }
    }

    fn decode_pcm16_branch(
        &mut self,
        packet: &[u8],
        out: &mut DecodedAudioFrames,
    ) -> Result<(), CodecError> {
        let (hdr, sample_count) = decode_mda2_pcm16_packet(packet, &mut out.frames[0].samples)?;
        if sample_count == 0 {
            // DTX empty heartbeat: clear boundary memory (and advance seq if leaving Opus)
            // without blocking a Phase 1 PCM16LE peer that reuses the same seq on wake-up.
            if self.last_codec == Some(ActiveAudioCodec::OpusCelt5ms) {
                self.last_decoded_seq = Some(hdr.seq_num);
                self.last_decoded_ts_us = Some(hdr.unified_capture_ts_us);
            }
            self.has_last_emitted = false;
            return Ok(());
        }

        let gap = self
            .last_decoded_seq
            .map(|last| hdr.seq_num.wrapping_sub(last) as i32)
            .unwrap_or(1);

        let ch = usize::from(self.channels);
        let frames = sample_count / ch;
        if gap == 1
            && self.last_codec == Some(ActiveAudioCodec::OpusCelt5ms)
            && self.has_last_emitted
            && frames >= 4
        {
            // 4-point cubic backward extrapolation + C2 quintic Hermite offset & slope decay
            // eliminates both C0 amplitude step and C1 slope kink across Opus -> PCM16LE (< -70 dBFS).
            // Strictly gated on `gap == 1` so a dropped 120-frame bridge packet never extrapolates
            // across a multi-millisecond discontinuity.
            let ramp = TRANSITION_BLEND_FRAMES.min(frames);
            for c in 0..ch {
                let s0 = out.frames[0].samples[c];
                let s1 = out.frames[0].samples[ch + c];
                let s2 = out.frames[0].samples[2 * ch + c];
                let s3 = out.frames[0].samples[3 * ch + c];
                let est_m1 = 4.0 * s0 - 6.0 * s1 + 4.0 * s2 - s3;
                let est_m2 = 4.0 * est_m1 - 6.0 * s0 + 4.0 * s1 - s2;
                let e1 = self.last_emitted_sample[c] - est_m1;
                let e2 = self.prev_emitted_sample[c] - est_m2;
                let slope = e1 - e2;
                Self::apply_boundary_hermite_decay(
                    &mut out.frames[0].samples,
                    ch,
                    c,
                    e1,
                    slope,
                    ramp,
                );
            }
        }

        out.frames[0].sample_count = sample_count;
        out.frames[0].frame_samples = hdr.frame_samples;
        out.frames[0].channels = self.channels;
        out.frames[0].codec = ActiveAudioCodec::Pcm16Le;
        out.frames[0].seq_num = hdr.seq_num;
        out.frames[0].unified_capture_ts_us = hdr.unified_capture_ts_us;
        out.frames[0].recovered_from_redundant = false;
        out.frames[0].is_plc = false;
        out.count = 1;

        self.record_last_emitted(&out.frames[0].samples[..sample_count]);
        self.last_codec = Some(ActiveAudioCodec::Pcm16Le);
        self.last_decoded_seq = Some(hdr.seq_num);
        self.last_decoded_ts_us = Some(hdr.unified_capture_ts_us);
        Ok(())
    }

    fn decode_opus_branch(
        &mut self,
        packet: &[u8],
        out: &mut DecodedAudioFrames,
    ) -> Result<(), CodecError> {
        let (hdr, cur_opus, prev_opus) = decode_mda2_opus_payload(packet)?;
        if cur_opus.is_empty() {
            // DTX empty heartbeat: reset decoder state, advance sequence watermark, and clear
            // boundary memory so wake-up frames do not spuriously trigger PLC or stale recovery.
            if let Some(dec) = self.opus_decoder.as_mut() {
                dec.reset();
            }
            self.last_decoded_seq = Some(hdr.seq_num);
            self.last_decoded_ts_us = Some(hdr.unified_capture_ts_us);
            self.has_last_emitted = false;
            return Ok(());
        }

        let ch = usize::from(self.channels);
        let full_samples = OPUS_FRAME_SAMPLES_5MS * ch;
        let half_samples = OPUS_LOOKAHEAD_SAMPLES * ch;
        let dec = self
            .opus_decoder
            .as_mut()
            .ok_or(CodecError::UnsupportedCodec(CODEC_ID_OPUS))?;

        match self.last_codec {
            Some(ActiveAudioCodec::Pcm16Le) => {
                let gap = self
                    .last_decoded_seq
                    .map(|last| hdr.seq_num.wrapping_sub(last) as i32)
                    .unwrap_or(1);

                dec.reset();
                if gap <= 1 {
                    // Standard `PCM16LE -> Opus` transition: warm up MDCT overlap with `prev_opus`
                    // (discarded), decode `cur_opus`, and emit the non-overlapping second half
                    // `[120..240]` with C2 quintic Hermite boundary offset & slope compensation.
                    if let Some(prev) = prev_opus {
                        let _ = dec.decode_5ms(prev, &mut self.scratch_pcm);
                    }
                    dec.decode_5ms(cur_opus, &mut self.scratch_pcm)?;
                    out.frames[0].samples[..half_samples]
                        .copy_from_slice(&self.scratch_pcm[half_samples..full_samples]);

                    if self.has_last_emitted {
                        let ramp = TRANSITION_BLEND_FRAMES.min(OPUS_LOOKAHEAD_SAMPLES);
                        for c in 0..ch {
                            let opus_m1 = self.scratch_pcm[(OPUS_LOOKAHEAD_SAMPLES - 1) * ch + c];
                            let opus_m2 = self.scratch_pcm[(OPUS_LOOKAHEAD_SAMPLES - 2) * ch + c];
                            let e1 = self.last_emitted_sample[c] - opus_m1;
                            let e2 = self.prev_emitted_sample[c] - opus_m2;
                            let slope = e1 - e2;
                            Self::apply_boundary_hermite_decay(
                                &mut out.frames[0].samples,
                                ch,
                                c,
                                e1,
                                slope,
                                ramp,
                            );
                        }
                    }

                    out.frames[0].sample_count = half_samples;
                    out.frames[0].frame_samples = OPUS_LOOKAHEAD_SAMPLES as u16;
                    out.frames[0].channels = self.channels;
                    out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                    out.frames[0].seq_num = hdr.seq_num;
                    out.frames[0].unified_capture_ts_us = hdr
                        .unified_capture_ts_us
                        .saturating_add(i64::from(OPUS_ALGO_DELAY_US));
                    out.frames[0].recovered_from_redundant = false;
                    out.frames[0].is_plc = false;
                    out.count = 1;
                } else if gap == 2 {
                    // The very first transition packet was lost, and `prev_opus` IS that packet.
                    let prev_ok = prev_opus
                        .is_some_and(|prev| dec.decode_5ms(prev, &mut self.scratch_pcm).is_ok());
                    if prev_ok {
                        out.frames[0].samples[..half_samples]
                            .copy_from_slice(&self.scratch_pcm[half_samples..full_samples]);
                        if self.has_last_emitted {
                            let ramp = TRANSITION_BLEND_FRAMES.min(OPUS_LOOKAHEAD_SAMPLES);
                            for c in 0..ch {
                                let opus_m1 =
                                    self.scratch_pcm[(OPUS_LOOKAHEAD_SAMPLES - 1) * ch + c];
                                let opus_m2 =
                                    self.scratch_pcm[(OPUS_LOOKAHEAD_SAMPLES - 2) * ch + c];
                                let e1 = self.last_emitted_sample[c] - opus_m1;
                                let e2 = self.prev_emitted_sample[c] - opus_m2;
                                let slope = e1 - e2;
                                Self::apply_boundary_hermite_decay(
                                    &mut out.frames[0].samples,
                                    ch,
                                    c,
                                    e1,
                                    slope,
                                    ramp,
                                );
                            }
                        }
                        out.frames[0].sample_count = half_samples;
                        out.frames[0].frame_samples = OPUS_LOOKAHEAD_SAMPLES as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US)
                            .saturating_add(i64::from(OPUS_ALGO_DELAY_US));
                        out.frames[0].recovered_from_redundant = true;
                        out.frames[0].is_plc = false;

                        let written = dec.decode_5ms(cur_opus, &mut out.frames[1].samples)?;
                        out.frames[1].sample_count = written;
                        out.frames[1].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[1].channels = self.channels;
                        out.frames[1].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[1].seq_num = hdr.seq_num;
                        out.frames[1].unified_capture_ts_us = hdr.unified_capture_ts_us;
                        out.frames[1].recovered_from_redundant = false;
                        out.frames[1].is_plc = false;
                        out.count = 2;
                    } else {
                        dec.reset();
                        let written = dec.decode_5ms(cur_opus, &mut out.frames[0].samples)?;
                        out.frames[0].sample_count = written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num;
                        out.frames[0].unified_capture_ts_us = hdr.unified_capture_ts_us;
                        out.frames[0].recovered_from_redundant = false;
                        out.frames[0].is_plc = false;
                        out.count = 1;
                    }
                } else {
                    // Burst loss (`gap >= 3`) across the `PCM16LE -> Opus` switch: both `prev_opus`
                    // (when present) and `cur_opus` are already full 240-frame non-overlapping
                    // Opus frames. Do not apply stale Hermite smoothing from the old PCM tail.
                    if let Some(prev_written) = prev_opus
                        .and_then(|prev| dec.decode_5ms(prev, &mut out.frames[0].samples).ok())
                    {
                        out.frames[0].sample_count = prev_written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US);
                        out.frames[0].recovered_from_redundant = true;
                        out.frames[0].is_plc = false;

                        let written = dec.decode_5ms(cur_opus, &mut out.frames[1].samples)?;
                        out.frames[1].sample_count = written;
                        out.frames[1].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[1].channels = self.channels;
                        out.frames[1].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[1].seq_num = hdr.seq_num;
                        out.frames[1].unified_capture_ts_us = hdr.unified_capture_ts_us;
                        out.frames[1].recovered_from_redundant = false;
                        out.frames[1].is_plc = false;
                        out.count = 2;
                    } else {
                        dec.reset();
                        let written = dec.decode_5ms(cur_opus, &mut out.frames[0].samples)?;
                        out.frames[0].sample_count = written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num;
                        out.frames[0].unified_capture_ts_us = hdr.unified_capture_ts_us;
                        out.frames[0].recovered_from_redundant = false;
                        out.frames[0].is_plc = false;
                        out.count = 1;
                    }
                }
            }
            None => {
                dec.reset();
                let written = dec.decode_5ms(cur_opus, &mut out.frames[0].samples)?;
                out.frames[0].sample_count = written;
                out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                out.frames[0].channels = self.channels;
                out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                out.frames[0].seq_num = hdr.seq_num;
                out.frames[0].unified_capture_ts_us = hdr.unified_capture_ts_us;
                out.frames[0].recovered_from_redundant = false;
                out.frames[0].is_plc = false;
                out.count = 1;
            }
            Some(ActiveAudioCodec::OpusCelt5ms) => {
                let gap = self
                    .last_decoded_seq
                    .map(|last| hdr.seq_num.wrapping_sub(last) as i32)
                    .unwrap_or(1);

                if gap <= 1 {
                    let written = dec.decode_5ms(cur_opus, &mut out.frames[0].samples)?;
                    out.frames[0].sample_count = written;
                    out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                    out.frames[0].channels = self.channels;
                    out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                    out.frames[0].seq_num = hdr.seq_num;
                    out.frames[0].unified_capture_ts_us = hdr.unified_capture_ts_us;
                    out.frames[0].recovered_from_redundant = false;
                    out.frames[0].is_plc = false;
                    out.count = 1;
                } else if gap == 2 {
                    // Single packet lost: recover seamlessly via `REDUNDANT_PREV` when present,
                    // keeping MDCT overlap state 100% continuous. If `prev_opus` is corrupted,
                    // fall back to native PLC so `cur_opus` is still decoded cleanly.
                    if let Some(prev_written) = prev_opus
                        .and_then(|prev| dec.decode_5ms(prev, &mut out.frames[0].samples).ok())
                    {
                        out.frames[0].sample_count = prev_written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US);
                        out.frames[0].recovered_from_redundant = true;
                        out.frames[0].is_plc = false;
                    } else {
                        let plc_written = dec.decode_plc_5ms(&mut out.frames[0].samples)?;
                        out.frames[0].sample_count = plc_written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US);
                        out.frames[0].recovered_from_redundant = false;
                        out.frames[0].is_plc = true;
                    }

                    let cur_written = dec.decode_5ms(cur_opus, &mut out.frames[1].samples)?;
                    out.frames[1].sample_count = cur_written;
                    out.frames[1].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                    out.frames[1].channels = self.channels;
                    out.frames[1].codec = ActiveAudioCodec::OpusCelt5ms;
                    out.frames[1].seq_num = hdr.seq_num;
                    out.frames[1].unified_capture_ts_us = hdr.unified_capture_ts_us;
                    out.frames[1].recovered_from_redundant = false;
                    out.frames[1].is_plc = false;
                    out.count = 2;
                } else {
                    // Burst loss (`gap >= 3`): run 1 PLC frame to advance decoder overlap cleanly,
                    // then recover `seq - 1` from `REDUNDANT_PREV` (falling back to PLC if `prev`
                    // fails to decode) and decode `seq`.
                    let recovered = if let Some(prev) = prev_opus {
                        let _ = dec.decode_plc_5ms(&mut self.scratch_pcm)?;
                        dec.decode_5ms(prev, &mut out.frames[0].samples).ok()
                    } else {
                        None
                    };
                    if let Some(prev_written) = recovered {
                        out.frames[0].sample_count = prev_written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US);
                        out.frames[0].recovered_from_redundant = true;
                        out.frames[0].is_plc = false;
                    } else {
                        let plc_written = dec.decode_plc_5ms(&mut out.frames[0].samples)?;
                        out.frames[0].sample_count = plc_written;
                        out.frames[0].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                        out.frames[0].channels = self.channels;
                        out.frames[0].codec = ActiveAudioCodec::OpusCelt5ms;
                        out.frames[0].seq_num = hdr.seq_num.wrapping_sub(1);
                        out.frames[0].unified_capture_ts_us = hdr
                            .unified_capture_ts_us
                            .saturating_sub(FRAME_DURATION_5MS_US);
                        out.frames[0].recovered_from_redundant = false;
                        out.frames[0].is_plc = true;
                    }

                    let cur_written = dec.decode_5ms(cur_opus, &mut out.frames[1].samples)?;
                    out.frames[1].sample_count = cur_written;
                    out.frames[1].frame_samples = OPUS_FRAME_SAMPLES_5MS as u16;
                    out.frames[1].channels = self.channels;
                    out.frames[1].codec = ActiveAudioCodec::OpusCelt5ms;
                    out.frames[1].seq_num = hdr.seq_num;
                    out.frames[1].unified_capture_ts_us = hdr.unified_capture_ts_us;
                    out.frames[1].recovered_from_redundant = false;
                    out.frames[1].is_plc = false;
                    out.count = 2;
                }
            }
        }

        if out.count > 0 {
            let last = &out.frames[out.count - 1];
            self.record_last_emitted(&last.samples[..last.sample_count]);
        }
        self.last_codec = Some(ActiveAudioCodec::OpusCelt5ms);
        self.last_decoded_seq = Some(hdr.seq_num);
        self.last_decoded_ts_us = Some(hdr.unified_capture_ts_us);
        Ok(())
    }

    #[inline]
    fn record_last_emitted(&mut self, samples: &[f32]) {
        let ch = usize::from(self.channels);
        if samples.len() >= 2 * ch {
            let base_m2 = samples.len() - 2 * ch;
            let base_m1 = samples.len() - ch;
            self.prev_emitted_sample[..ch].copy_from_slice(&samples[base_m2..base_m1]);
            self.last_emitted_sample[..ch].copy_from_slice(&samples[base_m1..base_m1 + ch]);
            self.has_last_emitted = true;
        } else if samples.len() >= ch {
            self.prev_emitted_sample[..ch].copy_from_slice(&self.last_emitted_sample[..ch]);
            let base = samples.len() - ch;
            self.last_emitted_sample[..ch].copy_from_slice(&samples[base..base + ch]);
            self.has_last_emitted = true;
        }
    }

    #[inline]
    fn apply_boundary_hermite_decay(
        interleaved: &mut [f32],
        channels: usize,
        ch_idx: usize,
        delta_val: f32,
        delta_slope: f32,
        ramp_frames: usize,
    ) {
        if (delta_val.abs() <= DENORMAL_FLUSH_THRESHOLD
            && delta_slope.abs() <= DENORMAL_FLUSH_THRESHOLD)
            || ramp_frames == 0
        {
            return;
        }
        let denom = (ramp_frames + 1) as f32;
        for f in 0..ramp_frames {
            let step = (f + 1) as f32;
            let t = step / denom;
            let u = 1.0 - t;
            // C2 quintic smootherstep decay: h(0)=1, h'(0)=h''(0)=0, h(1)=h'(1)=h''(1)=0.
            let h = u * u * u * (1.0 + 3.0 * t + 6.0 * t * t);
            let corr = (delta_val + step * delta_slope) * h;
            let idx = f * channels + ch_idx;
            interleaved[idx] = flush_denormal((interleaved[idx] + corr).clamp(-1.0, 1.0));
        }
    }
}
