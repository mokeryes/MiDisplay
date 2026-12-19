//! M7 Sync Playout & Lock-Free Audio Mixer Engine (Phase 0 skeleton).

pub mod ring;

pub use ring::{MdSpscAudioRing, OwnedSpscAudioRing, TimestampedRingAnchor};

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

/// Codec abstraction placeholder (Phase 1 PCM16LE, Phase 1.5 bundled Opus CELT).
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
