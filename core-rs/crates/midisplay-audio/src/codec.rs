//! Phase 1 `PCM16LE` 48 kHz codec, `MDA2` / `MDA1` zero-heap packet framing,
//! FTZ/DAZ denormal protection, and `-65 dBFS` DTX silence detector (RUST_CORE_SPEC §3.4.3, §5.7).

#![forbid(unsafe_code)]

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

/// Codec ID `0` = lossless `PCM16LE` 48 kHz (sole codec in Phase 1; no Opus dependency).
pub const CODEC_ID_PCM16LE: u8 = 0;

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
