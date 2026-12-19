//! Safe RAII wrapper for statically bundled `third_party/libopus` (trimmed Xiph `opus` v1.5.2
//! pure C99 48 kHz 5 ms Fullband CELT encoder/decoder, RUST_CORE_SPEC §5.7.3).
//!
//! When the `bundled-opus` Cargo feature is enabled, this module binds directly to the
//! `extern "C" md_opus_*` symbols compiled into `libmidisplay_opus_bundled.a` by `build.rs`.
//! When disabled, it provides a zero-overhead stub whose `is_bundled()` returns `false` and
//! constructors return `Err(OpusError::NotBundled)`.
//!
//! Real-time invariant: encoding, decoding, and PLC hot paths perform zero heap allocations
//! and acquire zero locks.

#![allow(unsafe_code)]

use crate::codec::flush_denormal;
#[cfg(feature = "bundled-opus")]
use crate::codec::flush_denormals_in_place;
use core::fmt;
#[cfg(feature = "bundled-opus")]
use core::ptr::NonNull;

/// Fixed Opus CELT sample rate across MiDisplay M7 (`48 kHz`).
pub const OPUS_SAMPLE_RATE_HZ: u32 = 48_000;
/// Fixed Opus CELT low-delay frame size (`5 ms` = `240` samples per channel @ 48 kHz).
pub const OPUS_FRAME_SAMPLES_5MS: usize = 240;
/// Algorithmic lookahead of 48 kHz CELT MDCT overlap (`2.5 ms` = `120` samples per channel).
pub const OPUS_LOOKAHEAD_SAMPLES: usize = 120;
/// Algorithmic delay of 5 ms CELT in microseconds (`2500 us`), added to `L_cap,m` for zero acoustic offset.
pub const OPUS_ALGO_DELAY_US: u32 = 2_500;
/// Minimum supported adaptive bitrate for MiDisplay 5 ms CELT (`64 kbps`).
pub const OPUS_MIN_BITRATE_BPS: i32 = 64_000;
/// Maximum supported adaptive bitrate for MiDisplay 5 ms CELT (`96 kbps`).
pub const OPUS_MAX_BITRATE_BPS: i32 = 96_000;
/// Default bitrate for MiDisplay 5 ms CELT (`96 kbps`).
pub const OPUS_DEFAULT_BITRATE_BPS: i32 = 96_000;
/// Conservative upper bound for a single encoded 5 ms CELT packet (including 1 B RFC 6716 TOC).
pub const OPUS_MAX_FRAME_BYTES: usize = 256;

const MAX_INTERLEAVED_SAMPLES_5MS: usize = OPUS_FRAME_SAMPLES_5MS * 2;
const MIN_ENCODED_PACKET_BYTES: usize = 3;

/// Errors returned by [`OpusCeltEncoder`] and [`OpusCeltDecoder`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OpusError {
    /// Crate was compiled without the `bundled-opus` feature.
    NotBundled,
    /// Invalid channel count or out-of-range bitrate configuration.
    InvalidConfig,
    /// Native `md_opus_*_create` returned null.
    AllocationFailed,
    /// Input PCM slice did not match `240 * channels` interleaved samples.
    InvalidFrameLength { expected: usize, actual: usize },
    /// Output byte or PCM buffer was shorter than required.
    BufferTooShort { expected: usize, actual: usize },
    /// Native `md_opus_encode_float` returned a negative Opus error code.
    EncodeFailed(i32),
    /// Native `md_opus_decode_float` returned a negative Opus error code.
    DecodeFailed(i32),
}

impl fmt::Display for OpusError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::NotBundled => write!(f, "bundled-opus feature is not enabled"),
            Self::InvalidConfig => write!(f, "invalid Opus CELT configuration"),
            Self::AllocationFailed => write!(f, "failed to allocate native Opus CELT state"),
            Self::InvalidFrameLength { expected, actual } => {
                write!(f, "invalid PCM frame length: expected {expected}, got {actual}")
            }
            Self::BufferTooShort { expected, actual } => {
                write!(f, "output buffer too short: expected >= {expected}, got {actual}")
            }
            Self::EncodeFailed(code) => write!(f, "Opus CELT encode failed with error {code}"),
            Self::DecodeFailed(code) => write!(f, "Opus CELT decode failed with error {code}"),
        }
    }
}

impl std::error::Error for OpusError {}

#[cfg(feature = "bundled-opus")]
#[repr(C)]
struct MdOpusEncoderOpaque {
    _private: [u8; 0],
}

#[cfg(feature = "bundled-opus")]
#[repr(C)]
struct MdOpusDecoderOpaque {
    _private: [u8; 0],
}

#[cfg(feature = "bundled-opus")]
extern "C" {
    fn md_opus_encoder_size(channels: i32) -> i32;
    fn md_opus_decoder_size(channels: i32) -> i32;
    fn md_opus_encoder_create(
        sample_rate_hz: i32,
        channels: i32,
        bitrate_bps: i32,
    ) -> *mut MdOpusEncoderOpaque;
    fn md_opus_encoder_destroy(enc: *mut MdOpusEncoderOpaque);
    fn md_opus_encoder_set_bitrate(enc: *mut MdOpusEncoderOpaque, bitrate_bps: i32) -> i32;
    fn md_opus_encoder_reset(enc: *mut MdOpusEncoderOpaque) -> i32;
    fn md_opus_encoder_lookahead(enc: *const MdOpusEncoderOpaque) -> i32;
    fn md_opus_encode_float(
        enc: *mut MdOpusEncoderOpaque,
        pcm: *const f32,
        frame_size: i32,
        out_data: *mut u8,
        max_data_bytes: i32,
    ) -> i32;

    fn md_opus_decoder_create(sample_rate_hz: i32, channels: i32) -> *mut MdOpusDecoderOpaque;
    fn md_opus_decoder_destroy(dec: *mut MdOpusDecoderOpaque);
    fn md_opus_decoder_reset(dec: *mut MdOpusDecoderOpaque) -> i32;
    fn md_opus_decode_float(
        dec: *mut MdOpusDecoderOpaque,
        data: *const u8,
        len: i32,
        out_pcm: *mut f32,
        frame_size: i32,
    ) -> i32;
}

/// Returns the native encoder allocation size in bytes for `channels` (`1` or `2`).
pub fn opus_encoder_state_size(channels: u8) -> Result<usize, OpusError> {
    if channels != 1 && channels != 2 {
        return Err(OpusError::InvalidConfig);
    }
    #[cfg(feature = "bundled-opus")]
    {
        // SAFETY: `md_opus_encoder_size` is a pure size calculation taking a validated channel count.
        let bytes = unsafe { md_opus_encoder_size(i32::from(channels)) };
        if bytes <= 0 {
            return Err(OpusError::InvalidConfig);
        }
        Ok(bytes as usize)
    }
    #[cfg(not(feature = "bundled-opus"))]
    {
        Err(OpusError::NotBundled)
    }
}

/// Returns the native decoder allocation size in bytes for `channels` (`1` or `2`).
pub fn opus_decoder_state_size(channels: u8) -> Result<usize, OpusError> {
    if channels != 1 && channels != 2 {
        return Err(OpusError::InvalidConfig);
    }
    #[cfg(feature = "bundled-opus")]
    {
        // SAFETY: `md_opus_decoder_size` is a pure size calculation taking a validated channel count.
        let bytes = unsafe { md_opus_decoder_size(i32::from(channels)) };
        if bytes <= 0 {
            return Err(OpusError::InvalidConfig);
        }
        Ok(bytes as usize)
    }
    #[cfg(not(feature = "bundled-opus"))]
    {
        Err(OpusError::NotBundled)
    }
}

/// Safe RAII 48 kHz 5 ms Fullband CELT Opus encoder.
///
/// Produces standard RFC 6716 Opus packets (1-byte Fullband 5 ms CELT TOC + CELT frame payload)
/// with zero heap allocations on `encode_5ms`.
pub struct OpusCeltEncoder {
    channels: u8,
    bitrate_bps: i32,
    lookahead: usize,
    #[cfg(feature = "bundled-opus")]
    handle: NonNull<MdOpusEncoderOpaque>,
}

#[cfg(feature = "bundled-opus")]
// SAFETY: Each `OpusCeltEncoder` exclusively owns its `MdOpusEncoderOpaque` allocation and
// never aliases it across threads. The bundled C99 CELT implementation uses stack temporary
// allocations (`VAR_ARRAYS` / `USE_ALLOCA`) and holds no mutable global or thread-local state.
unsafe impl Send for OpusCeltEncoder {}

impl OpusCeltEncoder {
    /// Returns `true` if compiled with the `bundled-opus` static C99 CELT engine.
    #[inline]
    pub const fn is_bundled() -> bool {
        cfg!(feature = "bundled-opus")
    }

    /// Creates a new 48 kHz 5 ms Fullband CELT encoder.
    ///
    /// Requires `channels` in `1..=2` and `bitrate_bps` in `OPUS_MIN_BITRATE_BPS..=OPUS_MAX_BITRATE_BPS`.
    pub fn new(channels: u8, bitrate_bps: i32) -> Result<Self, OpusError> {
        if (channels != 1 && channels != 2)
            || !(OPUS_MIN_BITRATE_BPS..=OPUS_MAX_BITRATE_BPS).contains(&bitrate_bps)
        {
            return Err(OpusError::InvalidConfig);
        }
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: Parameters are validated above (`48000 Hz`, `1|2` channels, `64..=96 kbps`).
            // `md_opus_encoder_create` returns a freshly allocated opaque handle or null on error.
            let raw = unsafe {
                md_opus_encoder_create(
                    OPUS_SAMPLE_RATE_HZ as i32,
                    i32::from(channels),
                    bitrate_bps,
                )
            };
            let handle = NonNull::new(raw).ok_or(OpusError::AllocationFailed)?;
            // SAFETY: `handle` is valid and exclusively owned by `self`.
            let lookahead_raw = unsafe { md_opus_encoder_lookahead(handle.as_ptr()) };
            let lookahead = if lookahead_raw > 0 {
                lookahead_raw as usize
            } else {
                OPUS_LOOKAHEAD_SAMPLES
            };
            Ok(Self {
                channels,
                bitrate_bps,
                lookahead,
                handle,
            })
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = (channels, bitrate_bps);
            Err(OpusError::NotBundled)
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

    #[inline]
    pub const fn lookahead_samples(&self) -> usize {
        self.lookahead
    }

    /// Updates the target bitrate (`64_000..=96_000` bps).
    pub fn set_bitrate(&mut self, bitrate_bps: i32) -> Result<(), OpusError> {
        if !(OPUS_MIN_BITRATE_BPS..=OPUS_MAX_BITRATE_BPS).contains(&bitrate_bps) {
            return Err(OpusError::InvalidConfig);
        }
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: `self.handle` is a valid non-null handle exclusively owned by `self`.
            let rc = unsafe { md_opus_encoder_set_bitrate(self.handle.as_ptr(), bitrate_bps) };
            if rc != 0 {
                return Err(OpusError::EncodeFailed(rc));
            }
            self.bitrate_bps = bitrate_bps;
            Ok(())
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = bitrate_bps;
            Err(OpusError::NotBundled)
        }
    }

    /// Resets internal MDCT overlap, pre-emphasis, and VBR reservoir state (zero heap allocation).
    pub fn reset(&mut self) {
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: `self.handle` is a valid non-null handle exclusively owned by `self`.
            let _ = unsafe { md_opus_encoder_reset(self.handle.as_ptr()) };
        }
    }

    /// Encodes one 5 ms interleaved `f32` frame (`240 * channels` samples) into `out_buf`.
    ///
    /// Performs denormal flush and `[-1.0, 1.0]` clamping in a fixed stack buffer (`0` heap
    /// allocations, `0` locks). Returns the encoded packet length in bytes (including the
    /// leading 1-byte RFC 6716 TOC).
    pub fn encode_5ms(
        &mut self,
        interleaved_pcm: &[f32],
        out_buf: &mut [u8],
    ) -> Result<usize, OpusError> {
        let expected_samples = OPUS_FRAME_SAMPLES_5MS * usize::from(self.channels);
        if interleaved_pcm.len() != expected_samples {
            return Err(OpusError::InvalidFrameLength {
                expected: expected_samples,
                actual: interleaved_pcm.len(),
            });
        }
        if out_buf.len() < MIN_ENCODED_PACKET_BYTES {
            return Err(OpusError::BufferTooShort {
                expected: MIN_ENCODED_PACKET_BYTES,
                actual: out_buf.len(),
            });
        }

        let mut sanitized = [0.0f32; MAX_INTERLEAVED_SAMPLES_5MS];
        for (dst, &src) in sanitized[..expected_samples]
            .iter_mut()
            .zip(interleaved_pcm.iter())
        {
            *dst = flush_denormal(src).clamp(-1.0, 1.0);
        }

        #[cfg(feature = "bundled-opus")]
        {
            let max_bytes = out_buf.len().min(i32::MAX as usize) as i32;
            // SAFETY:
            // - `self.handle` is valid and exclusively owned by `self`.
            // - `sanitized` holds at least `240 * self.channels` valid finite `f32` samples.
            // - `out_buf` is valid for writes of `max_bytes` bytes (`>= 3`).
            let written = unsafe {
                md_opus_encode_float(
                    self.handle.as_ptr(),
                    sanitized.as_ptr(),
                    OPUS_FRAME_SAMPLES_5MS as i32,
                    out_buf.as_mut_ptr(),
                    max_bytes,
                )
            };
            if written < 0 {
                return Err(OpusError::EncodeFailed(written));
            }
            Ok(written as usize)
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = sanitized;
            Err(OpusError::NotBundled)
        }
    }
}

impl Drop for OpusCeltEncoder {
    fn drop(&mut self) {
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: `self.handle` was allocated by `md_opus_encoder_create` and is destroyed
            // exactly once on drop.
            unsafe {
                md_opus_encoder_destroy(self.handle.as_ptr());
            }
        }
    }
}

/// Safe RAII 48 kHz 5 ms Fullband CELT Opus decoder with native PLC support.
///
/// Decoding and PLC hot paths perform zero heap allocations and acquire zero locks.
pub struct OpusCeltDecoder {
    channels: u8,
    #[cfg(feature = "bundled-opus")]
    handle: NonNull<MdOpusDecoderOpaque>,
}

#[cfg(feature = "bundled-opus")]
// SAFETY: Each `OpusCeltDecoder` exclusively owns its `MdOpusDecoderOpaque` allocation and
// never aliases it across threads. The bundled C99 CELT implementation uses stack temporary
// allocations (`VAR_ARRAYS` / `USE_ALLOCA`) and holds no mutable global or thread-local state.
unsafe impl Send for OpusCeltDecoder {}

impl OpusCeltDecoder {
    /// Returns `true` if compiled with the `bundled-opus` static C99 CELT engine.
    #[inline]
    pub const fn is_bundled() -> bool {
        cfg!(feature = "bundled-opus")
    }

    /// Creates a new 48 kHz 5 ms Fullband CELT decoder (`channels` must be `1` or `2`).
    pub fn new(channels: u8) -> Result<Self, OpusError> {
        if channels != 1 && channels != 2 {
            return Err(OpusError::InvalidConfig);
        }
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: Parameters are validated (`48000 Hz`, `1|2` channels).
            // `md_opus_decoder_create` returns a freshly allocated opaque handle or null on error.
            let raw = unsafe {
                md_opus_decoder_create(OPUS_SAMPLE_RATE_HZ as i32, i32::from(channels))
            };
            let handle = NonNull::new(raw).ok_or(OpusError::AllocationFailed)?;
            Ok(Self { channels, handle })
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = channels;
            Err(OpusError::NotBundled)
        }
    }

    #[inline]
    pub const fn channels(&self) -> u8 {
        self.channels
    }

    /// Resets internal decoder overlap, PLC, and de-emphasis state (zero heap allocation).
    pub fn reset(&mut self) {
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: `self.handle` is a valid non-null handle exclusively owned by `self`.
            let _ = unsafe { md_opus_decoder_reset(self.handle.as_ptr()) };
        }
    }

    /// Decodes one RFC 6716 5 ms CELT packet into `out_interleaved_pcm` (`>= 240 * channels` samples).
    ///
    /// Flushes denormals in-place after decoding (`0` heap allocations, `0` locks).
    /// Returns the number of interleaved `f32` samples written (`240 * channels`).
    pub fn decode_5ms(
        &mut self,
        packet: &[u8],
        out_interleaved_pcm: &mut [f32],
    ) -> Result<usize, OpusError> {
        let expected_samples = OPUS_FRAME_SAMPLES_5MS * usize::from(self.channels);
        if out_interleaved_pcm.len() < expected_samples {
            return Err(OpusError::BufferTooShort {
                expected: expected_samples,
                actual: out_interleaved_pcm.len(),
            });
        }
        if packet.len() < 2 || packet.len() > i32::MAX as usize {
            return Err(OpusError::DecodeFailed(-4));
        }

        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY:
            // - `self.handle` is valid and exclusively owned by `self`.
            // - `packet` is non-empty (`>= 2` bytes) and valid for reads of `packet.len()` bytes.
            // - `out_interleaved_pcm` has at least `240 * self.channels` `f32` elements for writes.
            let decoded_frames = unsafe {
                md_opus_decode_float(
                    self.handle.as_ptr(),
                    packet.as_ptr(),
                    packet.len() as i32,
                    out_interleaved_pcm.as_mut_ptr(),
                    OPUS_FRAME_SAMPLES_5MS as i32,
                )
            };
            if decoded_frames < 0 {
                return Err(OpusError::DecodeFailed(decoded_frames));
            }
            let samples_written = (decoded_frames as usize) * usize::from(self.channels);
            flush_denormals_in_place(&mut out_interleaved_pcm[..samples_written]);
            Ok(samples_written)
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = (packet, out_interleaved_pcm);
            Err(OpusError::NotBundled)
        }
    }

    /// Generates one 5 ms packet-loss concealment (PLC) frame into `out_interleaved_pcm`.
    ///
    /// Flushes denormals in-place after synthesis (`0` heap allocations, `0` locks).
    /// Returns the number of interleaved `f32` samples written (`240 * channels`).
    pub fn decode_plc_5ms(&mut self, out_interleaved_pcm: &mut [f32]) -> Result<usize, OpusError> {
        let expected_samples = OPUS_FRAME_SAMPLES_5MS * usize::from(self.channels);
        if out_interleaved_pcm.len() < expected_samples {
            return Err(OpusError::BufferTooShort {
                expected: expected_samples,
                actual: out_interleaved_pcm.len(),
            });
        }

        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY:
            // - `self.handle` is valid and exclusively owned by `self`.
            // - Passing `NULL` and `0` invokes native CELT PLC without dereferencing `data`.
            // - `out_interleaved_pcm` has at least `240 * self.channels` `f32` elements for writes.
            let decoded_frames = unsafe {
                md_opus_decode_float(
                    self.handle.as_ptr(),
                    core::ptr::null(),
                    0,
                    out_interleaved_pcm.as_mut_ptr(),
                    OPUS_FRAME_SAMPLES_5MS as i32,
                )
            };
            if decoded_frames < 0 {
                return Err(OpusError::DecodeFailed(decoded_frames));
            }
            let samples_written = (decoded_frames as usize) * usize::from(self.channels);
            flush_denormals_in_place(&mut out_interleaved_pcm[..samples_written]);
            Ok(samples_written)
        }
        #[cfg(not(feature = "bundled-opus"))]
        {
            let _ = out_interleaved_pcm;
            Err(OpusError::NotBundled)
        }
    }
}

impl Drop for OpusCeltDecoder {
    fn drop(&mut self) {
        #[cfg(feature = "bundled-opus")]
        {
            // SAFETY: `self.handle` was allocated by `md_opus_decoder_create` and is destroyed
            // exactly once on drop.
            unsafe {
                md_opus_decoder_destroy(self.handle.as_ptr());
            }
        }
    }
}
