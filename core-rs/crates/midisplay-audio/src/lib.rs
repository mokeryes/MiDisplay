//! M7 Zero-Echo Sync Playout, Lock-Free Audio Mixer Engine, and `bundled-aec3`
//! static integration (RUST_CORE_SPEC Chapter 5).

pub mod aec3;
pub mod asrc;
pub mod calibrator;
pub mod codec;
pub mod opus_ffi;
pub mod playout;
pub mod ring;
pub mod sync_fsm;

pub use aec3::{Aec3Config, Aec3Error, Aec3LifecycleStats, Aec3Metrics, Aec3Processor};
pub use asrc::{
    AsrcControlAction, AsrcInterpolationMode, AsrcZone, PiAsrcV2Controller, PiAsrcV2Resampler,
};
pub use calibrator::{
    AcousticCalibrator, CalibrationError, CalibrationMeasurement, LogChirpConfig,
    RelativeCalibrationResult,
};
pub use codec::{
    decode_mda1_pcm16_packet, decode_mda2_opus_payload, decode_mda2_pcm16_packet,
    decode_pcm16le_to_f32, encode_mda1_pcm16_packet, encode_mda2_opus_packet,
    encode_mda2_pcm16_packet, encode_pcm16le_f32, flush_denormal, flush_denormals_in_place,
    mda2_nonce_96, ActiveAudioCodec, AdaptiveAudioRx, AdaptiveAudioTx, AdaptiveCodecSelector,
    CodecError, DecodedAudioFrame, DecodedAudioFrames, DecodedMda2OpusPayload, DtxAction,
    DtxDetector, DtxState,
    EncodedAudioPacket, EncodedAudioPackets, Mda1FrameHeader, OpusCeltCodec, Pcm16LeCodec,
    VerFlagsCodec, CODEC_ID_OPUS, CODEC_ID_PCM16LE, MDA2_MAX_PACKET_BYTES,
    MDA2_OPUS_MAX_PACKET_BYTES, MIC_AUDIO_CHANNELS, MIC_AUDIO_FRAME_SAMPLES,
    MIC_AUDIO_PCM16_BYTES, OPUS_SWITCH_DOWN_HOLD_US, OPUS_SWITCH_DOWN_JITTER_US,
    OPUS_SWITCH_DOWN_LOSS_PCT, OPUS_SWITCH_UP_HOLD_US, OPUS_SWITCH_UP_JITTER_US,
    OPUS_SWITCH_UP_LOSS_PCT, SAMPLE_RATE_HZ, STREAM_KIND_GLOBAL_ACTIVE_MIC,
    STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_CHIRP_CAL_PROBE, SYNC_FLAG_EPOCH_MARKER,
    SYNC_FLAG_MODE_GROUP, SYNC_FLAG_REDUNDANT_PREV, SYNC_FLAG_STEP_CROSSFADE,
    SYNC_FLAG_SYNC_VALID, SYS_AUDIO_CHANNELS, SYS_AUDIO_FRAME_SAMPLES, SYS_AUDIO_PCM16_BYTES,
};
pub use opus_ffi::{
    opus_decoder_state_size, opus_encoder_state_size, OpusCeltDecoder, OpusCeltEncoder, OpusError,
    OPUS_ALGO_DELAY_US, OPUS_DEFAULT_BITRATE_BPS, OPUS_FRAME_SAMPLES_5MS, OPUS_LOOKAHEAD_SAMPLES,
    OPUS_MAX_BITRATE_BPS, OPUS_MAX_FRAME_BYTES, OPUS_MIN_BITRATE_BPS, OPUS_SAMPLE_RATE_HZ,
};
pub use playout::{
    compute_bus_digital_gain, compute_effective_gain, EmergencyMuteDecision, EnqueueOutcome,
    EntityVersionStamp, HardwareVolumeMode, HeadphoneSafetyGuard, LinearGainRamp,
    LocalSyncDelayLine, MicFanoutRouter, MixerRenderStats, MixerSourceConfig, PlayoutBufferStats,
    SoftKneeLimiter, SyncAudioEndpointMixer, SyncJitterPlayoutBuffer,
};
pub use ring::{MdSpscAudioRing, OwnedSpscAudioRing, TimestampedRingAnchor};
pub use sync_fsm::{
    EqualPowerCrossfade, GroupDelayController, GroupDelayUpdate, SyncEndpointBudget,
    SyncFsmOutput, SyncPlayoutFsm, SyncPlayoutMode, TransitionStrategy,
};

use midisplay_clock::ClockSnapshot;
use midisplay_proto::HostShortId;
use serde::{Deserialize, Serialize};

/// Latency report submitted by host platform audio adapter.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct LatencyReport {
    pub endpoint_slot: u32,
    pub hw_latency_us: u32,
    pub calibrated_offset_us: i32,
}

/// Snapshot metadata for a registered local audio endpoint.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AudioEndpointInfo {
    pub endpoint_slot: u32,
    pub global_id: String,
    pub is_input: bool,
    pub sample_rate_hz: u32,
    pub channels: u16,
    pub hw_latency_us: u32,
    pub gain_percent: u8,
    pub muted: bool,
}

/// Codec abstraction (Phase 1 `PCM16LE`, Phase 1.5 bundled Opus CELT).
pub trait PcmCodec: Send {
    fn codec_id(&self) -> u8;
    fn frame_samples(&self) -> u16;
}

/// Computes target unified acoustic playout time for a captured frame.
#[inline]
pub const fn compute_acoustic_pts_us(
    clock: &ClockSnapshot,
    local_capture_mono_us: i64,
    group_playout_delay_us: u32,
) -> i64 {
    clock
        .local_to_unified_us(local_capture_mono_us)
        .0
        .saturating_add(group_playout_delay_us as i64)
}

/// Associates a remote source host short ID with an audio stream kind.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct AudioStreamKey {
    pub source_host_short_id: HostShortId,
    pub stream_kind: u8,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn acoustic_pts_combines_clock_and_group_delay() {
        let snap = ClockSnapshot {
            epoch_id: 1,
            leader_short_id: 1,
            flags: ClockSnapshot::SYNCHRONIZED,
            uncertainty_us: 250,
            local_ref_us: 1_000_000,
            unified_ref_us: 4_000_000,
            skew_ppb: 0,
            generation: 1,
        };
        assert_eq!(compute_acoustic_pts_us(&snap, 1_500_000, 62_000), 4_562_000);
    }
}
