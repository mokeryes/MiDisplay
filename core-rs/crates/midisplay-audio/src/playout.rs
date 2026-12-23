//! Sync Playout jitter buffer with Zero-Ratchet & PLC, `LocalSyncDelayLine`,
//! cascading gain & hardware volume separation, `LinearGainRamp`, `SoftKneeLimiter`,
//! headphone disconnect emergency mute, microphone fan-out, and 8-slot lock-free
//! `SyncAudioEndpointMixer` (RUST_CORE_SPEC §5.2, §5.5–§5.7).

#![forbid(unsafe_code)]

use crate::asrc::{AsrcControlAction, AsrcInterpolationMode, PiAsrcV2Resampler};
use crate::codec::{
    flush_denormal, SAMPLE_RATE_HZ, SYNC_FLAG_CLOCK_JUMP, SYNC_FLAG_STEP_CROSSFADE,
};
use crate::sync_fsm::{EqualPowerCrossfade, PHASE_SNAP_CROSSFADE_FRAMES_5MS};
use core::f32::consts::FRAC_PI_2;
use midisplay_clock::{ClockSnapshot, UnifiedTimestampUs};
use midisplay_proto::{HostShortId, PeerHostId};
use serde::{Deserialize, Serialize};

/// Zero-Ratchet late packet discard threshold (`5 ms = 5000 us`, RUST_CORE_SPEC §5.5.1).
pub const ZERO_RATCHET_LATE_DROP_US: i64 = 5_000;
/// Maximum mixer input source slots (slot 0 = local `LocalSyncDelayLine`, slots 1..7 = remote).
pub const MAX_MIXER_SOURCES: usize = 8;
/// Default `LocalSyncDelayLine` capacity (`32768` stereo frames = `682.7 ms` @ 48 kHz > `350 ms` `MAX_SYNC_GROUP_DELAY_US`).
pub const DEFAULT_DELAY_LINE_CAPACITY_FRAMES: usize = 32_768;
/// Default `LinearGainRamp` duration (`5 ms = 240` frames @ 48 kHz).
pub const DEFAULT_GAIN_RAMP_FRAMES: usize = 240;
/// Default pre-allocated scratch buffer capacity in frames (`2048` frames = `42.67 ms` @ 48 kHz).
pub const DEFAULT_MIXER_MAX_BLOCK_FRAMES: usize = 2_048;

/// Soft-knee limiter constants (RUST_CORE_SPEC §5.7.1).
pub const LIMITER_THRESHOLD: f32 = 0.891; // -1.0 dBFS
pub const LIMITER_CEILING: f32 = 0.989; // -0.1 dBFS
pub const LIMITER_ATTACK_MS: f32 = 0.5;
pub const LIMITER_RELEASE_MS: f32 = 50.0;

/// Emergency mute deadline on personal headphone disconnect (`< 5 ms`).
pub const HEADPHONE_EMERGENCY_MUTE_DEADLINE_US: i64 = 5_000;

/// Maximum per-packet stereo samples stored in a pre-allocated [`SyncJitterPlayoutBuffer`] slot
/// (`480` frames * `2` ch = `960` f32, covers both 5 ms stereo and 10 ms mono/stereo frames).
pub const MAX_PACKET_SAMPLES: usize = 960;
/// Default number of pre-allocated packet slots in [`SyncJitterPlayoutBuffer`] (`128` * 5 ms = `640 ms`).
pub const DEFAULT_JITTER_POOL_SLOTS: usize = 128;
/// PLC waveform memory length (`240` stereo frames = 5 ms tail).
const PLC_MEMORY_FRAMES: usize = 240;

// ---------------------------------------------------------------------------
// Cascading Gain, Hardware Volume Separation & LinearGainRamp (§5.7.1)
// ---------------------------------------------------------------------------

/// Hardware volume control capability of an output endpoint.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub enum HardwareVolumeMode {
    /// OS endpoint mixer hardware volume (`CoreAudio` / `WASAPI` / `PipeWire` / `OHAudio`).
    OsEndpointHardware,
    /// Smart monitor volume controlled over BLE / ADB.
    SmartMonitorBleAdb,
    /// External monitor volume controlled over DDC/CI VCP 0x62.
    DdcHardwareVcp62,
    /// No hardware volume knob; software mixer must apply both source and output volume.
    #[default]
    PureSoftwareDigital,
}

/// Computes logical effective acoustic gain (RUST_CORE_SPEC §5.7.1):
/// `EffectiveGain(H -> O) = !muted(H) * !muted(O) * (Vol(H)/100) * (Vol(O)/100)`.
///
/// Example: `win: 80%` * `mac: 20%` = `0.16` (`16%`).
#[inline]
pub fn compute_effective_gain(
    host_muted: bool,
    host_vol_percent: u8,
    output_muted: bool,
    output_vol_percent: u8,
) -> f32 {
    if host_muted || output_muted {
        return 0.0;
    }
    let h = (host_vol_percent.min(100) as f32) * 0.01;
    let o = (output_vol_percent.min(100) as f32) * 0.01;
    flush_denormal(h * o)
}

/// Computes the digital gain that the software mixer bus must apply while obeying the
/// hardware/digital volume separation invariant (prevents squared attenuation).
#[inline]
pub fn compute_bus_digital_gain(
    host_muted: bool,
    host_vol_percent: u8,
    output_muted: bool,
    output_vol_percent: u8,
    hw_mode: HardwareVolumeMode,
) -> f32 {
    if host_muted || output_muted {
        return 0.0;
    }
    let h = (host_vol_percent.min(100) as f32) * 0.01;
    match hw_mode {
        HardwareVolumeMode::PureSoftwareDigital => {
            let o = (output_vol_percent.min(100) as f32) * 0.01;
            flush_denormal(h * o)
        }
        HardwareVolumeMode::OsEndpointHardware
        | HardwareVolumeMode::SmartMonitorBleAdb
        | HardwareVolumeMode::DdcHardwareVcp62 => flush_denormal(h),
    }
}

/// Per-sample linear gain ramp (`5 ms = 240` frames @ 48 kHz) preventing gain-step clicks.
#[derive(Clone, Copy, Debug)]
pub struct LinearGainRamp {
    current: f32,
    target: f32,
    step_per_frame: f32,
    remaining_frames: usize,
    ramp_frames: usize,
}

impl Default for LinearGainRamp {
    fn default() -> Self {
        Self::new(1.0, DEFAULT_GAIN_RAMP_FRAMES)
    }
}

impl LinearGainRamp {
    #[inline]
    pub fn new(initial_gain: f32, ramp_frames: usize) -> Self {
        let g = flush_denormal(initial_gain.max(0.0));
        Self {
            current: g,
            target: g,
            step_per_frame: 0.0,
            remaining_frames: 0,
            ramp_frames: ramp_frames.max(1),
        }
    }

    #[inline]
    pub fn current_gain(&self) -> f32 {
        self.current
    }

    #[inline]
    pub fn target_gain(&self) -> f32 {
        self.target
    }

    /// Sets a new target gain; transitions linearly over `ramp_frames` (`5 ms`).
    #[inline]
    pub fn set_target(&mut self, new_target: f32) {
        let clamped = flush_denormal(new_target.max(0.0));
        if (clamped - self.target).abs() < 1e-7 {
            return;
        }
        self.target = clamped;
        self.remaining_frames = self.ramp_frames;
        self.step_per_frame = (self.target - self.current) / (self.ramp_frames as f32);
    }

    /// Immediately snaps gain (used only for hard emergency mute or initialization).
    #[inline]
    pub fn snap(&mut self, gain: f32) {
        let g = flush_denormal(gain.max(0.0));
        self.current = g;
        self.target = g;
        self.step_per_frame = 0.0;
        self.remaining_frames = 0;
    }

    /// Advances one frame and returns the current smoothed gain.
    #[inline]
    pub fn next_frame_gain(&mut self) -> f32 {
        if self.remaining_frames > 0 {
            self.current = flush_denormal(self.current + self.step_per_frame);
            self.remaining_frames -= 1;
            if self.remaining_frames == 0 {
                self.current = self.target;
                self.step_per_frame = 0.0;
            }
        }
        self.current
    }

    /// Applies smoothed gain to `src` and accumulates into `dst` (zero heap).
    #[inline]
    pub fn apply_and_accumulate(&mut self, src: &[f32], dst: &mut [f32], channels: usize) {
        let ch = channels.max(1);
        let frames = (src.len() / ch).min(dst.len() / ch);
        for f in 0..frames {
            let g = self.next_frame_gain();
            if g == 0.0 {
                continue;
            }
            for c in 0..ch {
                let idx = f * ch + c;
                dst[idx] = flush_denormal(dst[idx] + src[idx] * g);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Zero-Latency SoftKneeLimiter (§5.7.1)
// ---------------------------------------------------------------------------

/// Zero-latency soft-knee envelope limiter (`T = 0.891`, `C = 0.989`, `atk = 0.5 ms`, `rel = 50 ms`).
///
/// - Strictly unity (`1.0`) passthrough when signal and envelope are `<= T` (zero distortion).
/// - Smooth `C^inf` hyperbolic tangent compression `sgn(s) * [T + (C - T) * tanh((|s| - T)/(C - T))]`
///   above `T`, strictly bounding output to `[-0.989, +0.989]`.
#[derive(Clone, Copy, Debug)]
pub struct SoftKneeLimiter {
    threshold: f32,
    ceiling: f32,
    atk_coeff: f32,
    rel_coeff: f32,
    envelope: f32,
}

impl Default for SoftKneeLimiter {
    fn default() -> Self {
        Self::new(SAMPLE_RATE_HZ)
    }
}

impl SoftKneeLimiter {
    pub fn new(sample_rate_hz: u32) -> Self {
        let fs = sample_rate_hz.max(8_000) as f32;
        let atk_samples = (LIMITER_ATTACK_MS * 1e-3 * fs).max(1.0);
        let rel_samples = (LIMITER_RELEASE_MS * 1e-3 * fs).max(1.0);
        Self {
            threshold: LIMITER_THRESHOLD,
            ceiling: LIMITER_CEILING,
            atk_coeff: 1.0 - (-1.0 / atk_samples).exp(),
            rel_coeff: 1.0 - (-1.0 / rel_samples).exp(),
            envelope: 0.0,
        }
    }

    #[inline]
    pub fn reset(&mut self) {
        self.envelope = 0.0;
    }

    #[inline]
    pub fn envelope(&self) -> f32 {
        self.envelope
    }

    /// Evaluates the exact static `C^inf` soft-knee curve for a single magnitude `mag >= 0`.
    #[inline]
    pub fn compress_magnitude(&self, mag: f32) -> f32 {
        if mag <= self.threshold {
            mag
        } else {
            let headroom = self.ceiling - self.threshold;
            self.threshold + headroom * ((mag - self.threshold) / headroom).tanh()
        }
    }

    /// Processes an interleaved mono or stereo buffer in-place (zero heap, FTZ-safe).
    /// Returns the post-limiter peak absolute amplitude.
    pub fn process_in_place(&mut self, interleaved: &mut [f32], channels: usize) -> f32 {
        let ch = channels.max(1);
        let frames = interleaved.len() / ch;
        let mut out_peak = 0.0f32;

        for f in 0..frames {
            let base = f * ch;
            let mut frame_peak = 0.0f32;
            for c in 0..ch {
                let s = flush_denormal(interleaved[base + c]);
                interleaved[base + c] = s;
                let a = s.abs();
                if a > frame_peak {
                    frame_peak = a;
                }
            }

            if frame_peak > self.envelope {
                self.envelope += self.atk_coeff * (frame_peak - self.envelope);
            } else {
                self.envelope += self.rel_coeff * (frame_peak - self.envelope);
            }
            self.envelope = flush_denormal(self.envelope);

            let control_peak = frame_peak.max(self.envelope);
            if control_peak <= self.threshold {
                // Strictly 1.0 unity passthrough below T.
                if frame_peak > out_peak {
                    out_peak = frame_peak;
                }
            } else {
                let compressed = self.compress_magnitude(control_peak);
                let gain = compressed / control_peak;
                for c in 0..ch {
                    let y = flush_denormal(interleaved[base + c] * gain)
                        .clamp(-self.ceiling, self.ceiling);
                    interleaved[base + c] = y;
                    let a = y.abs();
                    if a > out_peak {
                        out_peak = a;
                    }
                }
            }
        }
        out_peak
    }
}

// ---------------------------------------------------------------------------
// Headphone Disconnect < 5ms Emergency Mute & Mic Fan-Out CRDT (§5.7.1)
// ---------------------------------------------------------------------------

/// Action emitted when a personal headphone disconnects.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EmergencyMuteDecision {
    pub triggered: bool,
    pub mute_builtin_speaker_too: bool,
    pub latency_us: i64,
}

/// Anti-leakage headphone disconnect guard (RUST_CORE_SPEC §5.7.1 #4).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HeadphoneSafetyGuard {
    pub is_personal_headphone_output: bool,
    pub muted: bool,
    pub is_suspended_by_disconnect: bool,
    pub last_disconnect_mono_us: Option<i64>,
}

impl HeadphoneSafetyGuard {
    #[inline]
    pub const fn new(is_personal_headphone_output: bool) -> Self {
        Self {
            is_personal_headphone_output,
            muted: false,
            is_suspended_by_disconnect: false,
            last_disconnect_mono_us: None,
        }
    }

    /// Atomically suspends and mutes the endpoint upon hardware disconnect/removal,
    /// refusing any automatic failover to a muted built-in speaker.
    pub fn on_disconnect(
        &mut self,
        event_mono_us: i64,
        handled_mono_us: i64,
        was_direct_hardware_bypass: bool,
    ) -> EmergencyMuteDecision {
        let latency_us = handled_mono_us.saturating_sub(event_mono_us).max(0);
        if !self.is_personal_headphone_output {
            return EmergencyMuteDecision {
                triggered: false,
                mute_builtin_speaker_too: false,
                latency_us,
            };
        }
        self.muted = true;
        self.is_suspended_by_disconnect = true;
        self.last_disconnect_mono_us = Some(handled_mono_us);
        EmergencyMuteDecision {
            triggered: true,
            mute_builtin_speaker_too: was_direct_hardware_bypass,
            latency_us,
        }
    }

    /// Explicitly resumes output only after the user or reconnect policy re-enables it.
    pub fn clear_suspension(&mut self) {
        self.is_suspended_by_disconnect = false;
    }
}

/// Per-entity Lamport LWW version stamp (RUST_CORE_SPEC §5.7.1 #1).
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord, Serialize, Deserialize)]
pub struct EntityVersionStamp {
    pub lamport_seq: u64,
    pub writer_host_id: PeerHostId,
}

impl EntityVersionStamp {
    #[inline]
    pub fn wins_over(&self, other: &Self) -> bool {
        (self.lamport_seq, &self.writer_host_id) > (other.lamport_seq, &other.writer_host_id)
    }
}

/// Single-source (global active microphone) multi-destination fan-out helper.
#[derive(Clone, Debug)]
pub struct MicFanoutRouter {
    active_mic_global_id: Option<String>,
    active_mic_stamp: Option<EntityVersionStamp>,
    destinations: Vec<(HostShortId, bool, EntityVersionStamp)>,
}

impl Default for MicFanoutRouter {
    fn default() -> Self {
        Self::new()
    }
}

impl MicFanoutRouter {
    pub fn new() -> Self {
        Self {
            active_mic_global_id: None,
            active_mic_stamp: None,
            destinations: Vec::with_capacity(8),
        }
    }

    /// LWW-merges the global active microphone selection.
    pub fn set_active_mic(
        &mut self,
        mic_global_id: Option<String>,
        stamp: EntityVersionStamp,
    ) -> bool {
        let should_apply = match &self.active_mic_stamp {
            Some(existing) => stamp.wins_over(existing),
            None => true,
        };
        if should_apply {
            self.active_mic_global_id = mic_global_id;
            self.active_mic_stamp = Some(stamp);
            true
        } else {
            false
        }
    }

    #[inline]
    pub fn active_mic_global_id(&self) -> Option<&str> {
        self.active_mic_global_id.as_deref()
    }

    /// LWW-merges whether a destination host receives the single global active microphone stream.
    pub fn set_host_receive_enabled(
        &mut self,
        host: HostShortId,
        enabled: bool,
        stamp: EntityVersionStamp,
    ) -> bool {
        if let Some(entry) = self.destinations.iter_mut().find(|(h, _, _)| *h == host) {
            if stamp.wins_over(&entry.2) {
                entry.1 = enabled;
                entry.2 = stamp;
                return true;
            }
            return false;
        }
        self.destinations.push((host, enabled, stamp));
        true
    }

    /// Collects all enabled destination hosts into `out` without heap allocation.
    pub fn collect_active_targets(&self, out: &mut [HostShortId]) -> usize {
        if self.active_mic_global_id.is_none() {
            return 0;
        }
        let mut count = 0usize;
        for (host, enabled, _) in &self.destinations {
            if *enabled && count < out.len() {
                out[count] = *host;
                count += 1;
            }
        }
        count
    }
}

// ---------------------------------------------------------------------------
// SyncJitterPlayoutBuffer (Pre-allocated Ring Pool + Zero-Ratchet + PLC)
// ---------------------------------------------------------------------------

/// Metadata + audio payload stored inside one pre-allocated jitter buffer slot.
#[derive(Clone)]
struct JitterPacketSlot {
    occupied: bool,
    seq_num: u32,
    acoustic_pts_us: i64,
    group_playout_delay_us: u32,
    sync_epoch: u16,
    sync_flags: u8,
    frames: usize,
    channels: usize,
    samples: [f32; MAX_PACKET_SAMPLES],
}

impl Default for JitterPacketSlot {
    fn default() -> Self {
        Self {
            occupied: false,
            seq_num: 0,
            acoustic_pts_us: 0,
            group_playout_delay_us: 0,
            sync_epoch: 0,
            sync_flags: 0,
            frames: 0,
            channels: 2,
            samples: [0.0; MAX_PACKET_SAMPLES],
        }
    }
}

/// Telemetry counters for [`SyncJitterPlayoutBuffer`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PlayoutBufferStats {
    pub enqueued_packets: u64,
    pub late_drops: u64,
    pub duplicate_drops: u64,
    pub overrun_drops: u64,
    pub plc_frames_generated: u64,
    pub phase_snap_count: u64,
    pub step_crossfade_count: u64,
}

/// Result of enqueueing a decoded audio packet into [`SyncJitterPlayoutBuffer`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EnqueueOutcome {
    Accepted,
    DroppedLateZeroRatchet,
    DroppedDuplicate,
    DroppedPoolFull,
    InvalidPacket,
}

/// Phase-aligned waveform-extrapolating PLC state with exponential decay (zero heap).
struct PlcState {
    history: [[f32; 2]; PLC_MEMORY_FRAMES],
    write_pos: usize,
    filled: usize,
    /// Current read position expressed as frames-ago (`0` = newest written frame).
    pos_ago: usize,
    /// Matched pitch period length for forward looping (`>= 1`).
    loop_len: usize,
    /// When no close pitch period fits in `PLC_MEMORY_FRAMES`, smoothly ping-pong backwards
    /// from the most recent sample so the first PLC frame is C0-continuous with normal PCM.
    ping_pong: bool,
    going_back: bool,
    decay_gain: f32,
    in_plc: bool,
}

impl PlcState {
    fn new() -> Self {
        Self {
            history: [[0.0; 2]; PLC_MEMORY_FRAMES],
            write_pos: 0,
            filled: 0,
            pos_ago: 0,
            loop_len: 1,
            ping_pong: false,
            going_back: true,
            decay_gain: 1.0,
            in_plc: false,
        }
    }

    fn reset(&mut self) {
        self.history = [[0.0; 2]; PLC_MEMORY_FRAMES];
        self.write_pos = 0;
        self.filled = 0;
        self.pos_ago = 0;
        self.loop_len = 1;
        self.ping_pong = false;
        self.going_back = true;
        self.decay_gain = 1.0;
        self.in_plc = false;
    }

    #[inline]
    fn reset_active(&mut self) {
        self.in_plc = false;
        self.decay_gain = 1.0;
    }

    #[inline]
    fn has_history(&self) -> bool {
        self.filled > 0
    }

    #[inline]
    fn is_faded_out(&self) -> bool {
        self.filled == 0 || self.decay_gain < 1e-5
    }

    #[inline]
    fn idx_ago(&self, k: usize) -> usize {
        (self.write_pos + PLC_MEMORY_FRAMES - 1 - k) % PLC_MEMORY_FRAMES
    }

    #[inline]
    fn record_frame(&mut self, frame: [f32; 2]) {
        self.history[self.write_pos] = frame;
        self.write_pos = (self.write_pos + 1) % PLC_MEMORY_FRAMES;
        if self.filled < PLC_MEMORY_FRAMES {
            self.filled += 1;
        }
        self.in_plc = false;
        self.decay_gain = 1.0;
    }

    /// Aligns PLC read cursor on entry from normal playback to avoid phase-step clicks.
    fn enter_plc(&mut self) {
        self.in_plc = true;
        self.decay_gain = 1.0;
        if self.filled == 0 {
            self.pos_ago = 0;
            self.loop_len = 1;
            self.ping_pong = false;
            return;
        }
        if self.filled < 18 {
            self.pos_ago = 0;
            self.ping_pong = true;
            self.going_back = true;
            return;
        }

        let last = self.history[self.idx_ago(0)];
        let prev = self.history[self.idx_ago(1)];
        let slope = [last[0] - prev[0], last[1] - prev[1]];
        let expected_next = [last[0] + slope[0], last[1] + slope[1]];

        let mut best_k: Option<usize> = None;
        let mut best_cost = f32::INFINITY;
        // Search lags k in [16, filled - 1) for a sample matching both value and slope.
        for k in 16..(self.filled - 1) {
            let cur = self.history[self.idx_ago(k)];
            let cur_prev = self.history[self.idx_ago(k + 1)];
            let cur_slope = [cur[0] - cur_prev[0], cur[1] - cur_prev[1]];
            let val_err = (cur[0] - last[0]).abs() + (cur[1] - last[1]).abs();
            let slope_err = (cur_slope[0] - slope[0]).abs() + (cur_slope[1] - slope[1]).abs();
            let cost = val_err + 2.0 * slope_err;
            if cost < best_cost {
                best_cost = cost;
                best_k = Some(k);
            }
        }

        if let Some(k) = best_k {
            let cand_first = self.history[self.idx_ago(k - 1)];
            let jump = (cand_first[0] - expected_next[0])
                .abs()
                .max((cand_first[1] - expected_next[1]).abs());
            if best_cost < 0.15 && jump < 0.05 {
                self.pos_ago = k - 1;
                self.loop_len = k;
                self.ping_pong = false;
                return;
            }
        }

        // Low-frequency / non-periodic fallback: mirror backwards starting at the newest frame
        // so the very first PLC frame has zero amplitude step from the last normal frame.
        self.pos_ago = 0;
        self.ping_pong = true;
        self.going_back = true;
    }

    #[inline]
    fn next_frame_raw(&mut self) -> [f32; 2] {
        if !self.in_plc {
            self.enter_plc();
        }
        if self.filled == 0 || self.decay_gain < 1e-5 {
            return [0.0, 0.0];
        }
        let base = self.history[self.idx_ago(self.pos_ago)];
        if self.ping_pong {
            if self.going_back {
                if self.pos_ago + 1 < self.filled {
                    self.pos_ago += 1;
                } else {
                    self.going_back = false;
                    self.pos_ago = self.pos_ago.saturating_sub(1);
                }
            } else if self.pos_ago > 0 {
                self.pos_ago -= 1;
            } else {
                self.going_back = true;
                if self.filled > 1 {
                    self.pos_ago = 1;
                }
            }
        } else if self.pos_ago == 0 {
            self.pos_ago = self.loop_len.saturating_sub(1);
        } else {
            self.pos_ago -= 1;
        }
        // ~10 ms smooth exponential decay (0.994^480 ≈ 0.055) prevents hard-zero click.
        let out = [
            flush_denormal(base[0] * self.decay_gain),
            flush_denormal(base[1] * self.decay_gain),
        ];
        self.decay_gain = flush_denormal(self.decay_gain * 0.994);
        out
    }

    #[inline]
    fn next_frame(&mut self, plc_counter: &mut u64) -> [f32; 2] {
        *plc_counter = plc_counter.saturating_add(1);
        self.next_frame_raw()
    }
}

/// Pre-allocated, RT-safe, PTS-ordered jitter & playout buffer with Zero-Ratchet
/// late-packet drop, `PrimingUntilPts` gate, waveform-extrapolating PLC, and `PiAsrcV2`.
pub struct SyncJitterPlayoutBuffer {
    channels: usize,
    sample_rate_hz: u32,
    /// Pre-allocated packet pool (zero heap on hot path).
    pool: Box<[JitterPacketSlot]>,
    /// Sorted indices into `pool` ordered ascending by `(acoustic_pts_us, seq_num)`.
    order: Box<[usize]>,
    count: usize,
    /// Frame cursor within `pool[order[0]]`.
    head_frame_offset: usize,
    /// Strict `PrimingUntilPts` gate.
    primed: bool,
    /// Intentional remote DTX silence flag (suppresses false underrun counting & disarms prime when drained).
    dtx_sleeping: bool,
    /// Consecutive empty render blocks while primed (auto-disarms priming after `> 5` blocks).
    consecutive_empty_blocks: u32,
    /// Solo mode minimum priming frames (default `960` = 20 ms wired @ 48 kHz, `1536` = 32 ms Wi-Fi).
    solo_target_frames: usize,
    /// Recent callback block sizes for spike-resistant steady-state nominal block-size tracking.
    out_frames_history: [usize; 5],
    out_frames_history_len: usize,
    out_frames_history_pos: usize,
    /// Virtual consumed unified acoustic PTS cursor for Zero-Ratchet late drops.
    consumed_pts_us: Option<i64>,
    last_sync_epoch: u16,
    last_enqueued_sync_epoch: Option<u16>,
    last_is_sync_mode: Option<bool>,
    resampler: PiAsrcV2Resampler,
    step_crossfade: EqualPowerCrossfade,
    /// Phase-aligned PLC history & concealment state.
    plc: PlcState,
    last_phase_error_us: i32,
    stats: PlayoutBufferStats,
}

impl SyncJitterPlayoutBuffer {
    /// Pre-allocates a [`SyncJitterPlayoutBuffer`] with `pool_slots` packet slots.
    pub fn new(
        channels: usize,
        sample_rate_hz: u32,
        pool_slots: usize,
        interpolation: AsrcInterpolationMode,
    ) -> Self {
        let ch = channels.clamp(1, 2);
        let sr = sample_rate_hz.max(8_000);
        let slots = pool_slots.max(8);
        let pool = vec![JitterPacketSlot::default(); slots].into_boxed_slice();
        let order = vec![0usize; slots].into_boxed_slice();
        let default_solo_target_frames = (((20.0_f32 * 1e-3) * (sr as f32)).round() as usize).max(96);
        Self {
            channels: ch,
            sample_rate_hz: sr,
            pool,
            order,
            count: 0,
            head_frame_offset: 0,
            primed: false,
            dtx_sleeping: false,
            consecutive_empty_blocks: 0,
            solo_target_frames: default_solo_target_frames,
            out_frames_history: [0; 5],
            out_frames_history_len: 0,
            out_frames_history_pos: 0,
            consumed_pts_us: None,
            last_sync_epoch: 0,
            last_enqueued_sync_epoch: None,
            last_is_sync_mode: None,
            resampler: PiAsrcV2Resampler::new(ch, sr, interpolation),
            step_crossfade: EqualPowerCrossfade::new(),
            plc: PlcState::new(),
            last_phase_error_us: 0,
            stats: PlayoutBufferStats::default(),
        }
    }

    #[inline]
    pub fn set_solo_target_ms(&mut self, target_ms: f32) {
        let frames = ((target_ms.clamp(2.0, 120.0) * 1e-3) * (self.sample_rate_hz as f32)).round()
            as usize;
        self.solo_target_frames = frames.max(96);
    }

    #[inline]
    fn median_out_frames(&self) -> usize {
        let len = self.out_frames_history_len;
        if len == 0 {
            return 0;
        }
        let mut sorted = [0usize; 5];
        sorted[..len].copy_from_slice(&self.out_frames_history[..len]);
        for i in 1..len {
            let key = sorted[i];
            let mut j = i;
            while j > 0 && sorted[j - 1] > key {
                sorted[j] = sorted[j - 1];
                j -= 1;
            }
            sorted[j] = key;
        }
        sorted[(len - 1) / 2]
    }

    #[inline]
    fn observe_nominal_out_frames(&mut self, out_frames: usize) -> usize {
        self.out_frames_history[self.out_frames_history_pos] = out_frames;
        self.out_frames_history_pos =
            (self.out_frames_history_pos + 1) % self.out_frames_history.len();
        if self.out_frames_history_len < self.out_frames_history.len() {
            self.out_frames_history_len += 1;
        }
        self.median_out_frames()
    }

    /// Returns the current steady-state Solo mode target depth in frames (protected against
    /// single-callback block-size spikes).
    #[inline]
    pub fn effective_solo_target_frames(&self) -> usize {
        let nominal = self.median_out_frames();
        self.solo_target_frames
            .max(nominal.saturating_add(480).saturating_add(48))
    }

    #[inline]
    pub fn stats(&self) -> PlayoutBufferStats {
        self.stats
    }

    #[inline]
    pub fn is_primed(&self) -> bool {
        self.primed
    }

    #[inline]
    pub fn set_dtx_sleeping(&mut self, sleeping: bool) {
        self.dtx_sleeping = sleeping;
    }

    #[inline]
    pub fn is_dtx_sleeping(&self) -> bool {
        self.dtx_sleeping
    }

    #[inline]
    pub fn last_phase_error_us(&self) -> i32 {
        self.last_phase_error_us
    }

    #[inline]
    pub fn consumed_pts_us(&self) -> Option<i64> {
        self.consumed_pts_us
    }

    #[inline]
    pub fn queued_packets(&self) -> usize {
        self.count
    }

    /// Returns total buffered unread frames across all queued packets.
    pub fn buffered_frames(&self) -> usize {
        if self.count == 0 {
            return 0;
        }
        let mut total = 0usize;
        for i in 0..self.count {
            let pkt = &self.pool[self.order[i]];
            if i == 0 {
                total += pkt.frames.saturating_sub(self.head_frame_offset);
            } else {
                total += pkt.frames;
            }
        }
        total
    }

    fn clear_queued_packets(&mut self) {
        for slot in self.pool.iter_mut() {
            slot.occupied = false;
        }
        self.count = 0;
        self.head_frame_offset = 0;
    }

    pub fn clear_stats(&mut self) {
        self.stats = PlayoutBufferStats::default();
    }

    pub fn reset(&mut self) {
        self.clear_queued_packets();
        self.primed = false;
        self.dtx_sleeping = false;
        self.consecutive_empty_blocks = 0;
        self.out_frames_history = [0; 5];
        self.out_frames_history_len = 0;
        self.out_frames_history_pos = 0;
        self.consumed_pts_us = None;
        self.last_sync_epoch = 0;
        self.last_enqueued_sync_epoch = None;
        self.last_is_sync_mode = None;
        self.resampler.reset();
        self.step_crossfade = EqualPowerCrossfade::new();
        self.plc.reset();
        self.last_phase_error_us = 0;
    }

    /// Enqueues a decoded frame stamped with unified capture time + `group_playout_delay_us`
    /// (`T_acoustic = unified_capture_ts_us + group_playout_delay_us`). Zero heap allocations!
    #[allow(clippy::too_many_arguments)]
    pub fn enqueue_packet(
        &mut self,
        seq_num: u32,
        unified_capture_ts_us: i64,
        group_playout_delay_us: u32,
        sync_epoch: u16,
        sync_flags: u8,
        interleaved: &[f32],
        channels: usize,
    ) -> EnqueueOutcome {
        if channels != self.channels || interleaved.is_empty() || interleaved.len() > MAX_PACKET_SAMPLES
        {
            return EnqueueOutcome::InvalidPacket;
        }
        let frames = interleaved.len() / channels;
        if frames == 0 || frames * channels != interleaved.len() {
            return EnqueueOutcome::InvalidPacket;
        }

        let acoustic_pts_us = unified_capture_ts_us.saturating_add(i64::from(group_playout_delay_us));
        let is_sync_mode = group_playout_delay_us > 0;
        let mode_switched = self
            .last_is_sync_mode
            .is_some_and(|prev| prev != is_sync_mode);
        let epoch_switched = self
            .last_enqueued_sync_epoch
            .is_some_and(|prev| prev != sync_epoch);
        let flag_jump = (sync_flags & SYNC_FLAG_CLOCK_JUMP) != 0;
        let timeline_switch = mode_switched || epoch_switched || flag_jump;
        let packet_duration_us = (frames as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
        let forward_jump_threshold_us = packet_duration_us.saturating_mul(2).max(15_000);

        // Zero-Ratchet late packet discard invariant (§5.5.1), with smooth timeline-switch bypass
        // for legitimate mode/epoch/clock-convergence transitions (both backward and forward PTS
        // jumps) so they never lock into silence or trigger false PLC/underrun storms.
        let mut reset_for_timeline_switch = false;
        if let Some(consumed) = self.consumed_pts_us {
            if acoustic_pts_us.saturating_add(ZERO_RATCHET_LATE_DROP_US) < consumed {
                if timeline_switch {
                    reset_for_timeline_switch = true;
                } else {
                    self.stats.late_drops = self.stats.late_drops.saturating_add(1);
                    return EnqueueOutcome::DroppedLateZeroRatchet;
                }
            }
        } else if timeline_switch && self.count > 0 {
            let tail_pts = self.pool[self.order[self.count - 1]].acoustic_pts_us;
            if acoustic_pts_us < tail_pts {
                reset_for_timeline_switch = true;
            }
        }

        // Forward PTS jump check: strictly gated on `timeline_switch` so normal playback and
        // ordinary 1-2 packet drops are never misclassified as timeline switches.
        if !reset_for_timeline_switch && timeline_switch {
            if self.count > 0 {
                let tail = &self.pool[self.order[self.count - 1]];
                let tail_dur_us =
                    (tail.frames as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
                let tail_end_pts_us = tail.acoustic_pts_us.saturating_add(tail_dur_us);
                if acoustic_pts_us.saturating_sub(tail_end_pts_us) > forward_jump_threshold_us {
                    reset_for_timeline_switch = true;
                }
            } else if let Some(consumed) = self.consumed_pts_us {
                if acoustic_pts_us.saturating_sub(consumed) > forward_jump_threshold_us {
                    reset_for_timeline_switch = true;
                }
            }
        }

        if reset_for_timeline_switch {
            self.clear_queued_packets();
            if self.primed && self.plc.has_history() && !self.step_crossfade.is_active() {
                if (sync_flags & SYNC_FLAG_STEP_CROSSFADE) != 0 {
                    self.step_crossfade.start_80ms();
                    self.stats.step_crossfade_count =
                        self.stats.step_crossfade_count.saturating_add(1);
                    self.last_sync_epoch = sync_epoch;
                } else {
                    self.step_crossfade.start_5ms();
                }
            }
            self.consumed_pts_us = None;
            self.primed = false;
            self.resampler.reset();
            self.consecutive_empty_blocks = 0;
        }

        // Duplicate rejection (same seq & acoustic PTS).
        for i in 0..self.count {
            let p = &self.pool[self.order[i]];
            if p.seq_num == seq_num && p.acoustic_pts_us == acoustic_pts_us {
                self.stats.duplicate_drops = self.stats.duplicate_drops.saturating_add(1);
                return EnqueueOutcome::DroppedDuplicate;
            }
        }

        // Find a free slot in the pre-allocated pool.
        let Some(free_idx) = self.pool.iter().position(|s| !s.occupied) else {
            self.stats.overrun_drops = self.stats.overrun_drops.saturating_add(1);
            return EnqueueOutcome::DroppedPoolFull;
        };

        let slot = &mut self.pool[free_idx];
        slot.occupied = true;
        slot.seq_num = seq_num;
        slot.acoustic_pts_us = acoustic_pts_us;
        slot.group_playout_delay_us = group_playout_delay_us;
        slot.sync_epoch = sync_epoch;
        slot.sync_flags = sync_flags;
        slot.frames = frames;
        slot.channels = channels;
        for (dst, &src) in slot.samples[..interleaved.len()]
            .iter_mut()
            .zip(interleaved.iter())
        {
            *dst = flush_denormal(src);
        }

        // Ordered insertion into `self.order[0..=self.count]` by `(acoustic_pts_us, seq_num)`.
        let mut insert_pos = self.count;
        while insert_pos > 0 {
            let prev = &self.pool[self.order[insert_pos - 1]];
            let comes_before = (acoustic_pts_us, seq_num) < (prev.acoustic_pts_us, prev.seq_num);
            if comes_before {
                self.order[insert_pos] = self.order[insert_pos - 1];
                insert_pos -= 1;
            } else {
                break;
            }
        }
        self.order[insert_pos] = free_idx;
        self.count += 1;
        if insert_pos == 0 && self.count > 1 {
            // Earlier out-of-order packet became new head before reading offset 0.
            self.head_frame_offset = 0;
        }

        self.stats.enqueued_packets = self.stats.enqueued_packets.saturating_add(1);
        self.dtx_sleeping = false;
        self.consecutive_empty_blocks = 0;
        self.last_is_sync_mode = Some(is_sync_mode);
        self.last_enqueued_sync_epoch = Some(sync_epoch);
        EnqueueOutcome::Accepted
    }

    /// Returns the unified acoustic PTS of the next unread sample at the head of the queue.
    #[inline]
    fn head_acoustic_pts_us(&self) -> Option<(i64, u32, u16, u8)> {
        if self.count == 0 {
            return None;
        }
        let pkt = &self.pool[self.order[0]];
        let offset_us = (self.head_frame_offset as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
        Some((
            pkt.acoustic_pts_us.saturating_add(offset_us),
            pkt.group_playout_delay_us,
            pkt.sync_epoch,
            pkt.sync_flags,
        ))
    }

    /// Pops one unread frame from the ordered packet pool (zero heap).
    #[inline]
    fn pop_one_frame(&mut self) -> Option<[f32; 2]> {
        while self.count > 0 {
            let head_idx = self.order[0];
            let pkt = &self.pool[head_idx];
            if self.head_frame_offset < pkt.frames {
                let base = self.head_frame_offset * self.channels;
                let l = pkt.samples[base];
                let r = if self.channels == 2 {
                    pkt.samples[base + 1]
                } else {
                    0.0
                };
                self.head_frame_offset += 1;
                if self.head_frame_offset >= pkt.frames {
                    self.release_head_packet();
                }
                self.plc.record_frame([l, r]);
                return Some([l, r]);
            }
            self.release_head_packet();
        }
        None
    }

    #[inline]
    fn release_head_packet(&mut self) {
        if self.count == 0 {
            return;
        }
        let old_idx = self.order[0];
        self.pool[old_idx].occupied = false;
        for i in 1..self.count {
            self.order[i - 1] = self.order[i];
        }
        self.count -= 1;
        self.head_frame_offset = 0;
    }

    /// Renders PLC concealment frames through the resampler's sliding window so the
    /// normal-playback -> PLC transition is 100% phase-continuous without skipping lookahead taps.
    fn render_plc_through_resampler(&mut self, out_interleaved: &mut [f32], count_plc: bool) {
        let Self {
            resampler,
            plc,
            stats,
            ..
        } = self;
        let _ = resampler.process_pull(out_interleaved, 1.0, || {
            if count_plc {
                Some(plc.next_frame(&mut stats.plc_frames_generated))
            } else {
                Some(plc.next_frame_raw())
            }
        });
    }

    /// Discards up to `skip_frames` from the head of the buffer (used by Zone C phase-snap).
    fn discard_frames(&mut self, mut skip_frames: usize) -> usize {
        let mut skipped = 0usize;
        while skip_frames > 0 && self.count > 0 {
            let head_idx = self.order[0];
            let rem = self.pool[head_idx]
                .frames
                .saturating_sub(self.head_frame_offset);
            if skip_frames < rem {
                self.head_frame_offset += skip_frames;
                skipped += skip_frames;
                skip_frames = 0;
            } else {
                skipped += rem;
                skip_frames -= rem;
                self.release_head_packet();
            }
        }
        skipped
    }

    /// Renders `out_interleaved` frames aligned to `dac_output_mono_us` (already includes `L_hw`).
    /// Returns `true` if an underrun / PLC concealment occurred during this block.
    ///
    /// Strictly zero heap allocations and zero locks!
    pub fn render_block(
        &mut self,
        out_interleaved: &mut [f32],
        clock: &ClockSnapshot,
        dac_output_mono_us: i64,
        calibrated_offset_us: i32,
    ) -> bool {
        let ch = self.channels;
        let out_frames = out_interleaved.len() / ch;
        if out_frames == 0 {
            return false;
        }
        let nominal_out_frames = self.observe_nominal_out_frames(out_frames);
        let cb_duration_us = (out_frames as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
        let dt_sec = (out_frames as f64) / (self.sample_rate_hz as f64);

        let Some((head_pts_us, group_delay_us, sync_epoch, sync_flags)) = self.head_acoustic_pts_us()
        else {
            if !self.primed {
                out_interleaved.fill(0.0);
                return false;
            }
            if self.dtx_sleeping {
                // Intentional DTX silence: fade out any residual tail smoothly and disarm priming
                // without counting a false underrun/PLC starvation event.
                if self.plc.is_faded_out() {
                    out_interleaved.fill(0.0);
                    self.primed = false;
                    self.consumed_pts_us = None;
                    self.consecutive_empty_blocks = 0;
                    self.resampler.reset();
                    self.plc.reset_active();
                } else {
                    self.render_plc_through_resampler(out_interleaved, false);
                    if self.plc.is_faded_out() {
                        self.primed = false;
                        self.consumed_pts_us = None;
                        self.consecutive_empty_blocks = 0;
                        self.resampler.reset();
                        self.plc.reset_active();
                    }
                }
                return false;
            }
            self.consecutive_empty_blocks = self.consecutive_empty_blocks.saturating_add(1);
            if self.consecutive_empty_blocks > 5 {
                // Sustained empty queue (> 5 blocks / ~30-50 ms): disarm priming and clear
                // `consumed_pts_us` so resumed/re-timed packets never hit a permanent Zero-Ratchet
                // silence black hole.
                out_interleaved.fill(0.0);
                self.primed = false;
                self.consumed_pts_us = None;
                self.resampler.reset();
                self.consecutive_empty_blocks = 0;
                self.plc.reset_active();
                return false;
            }
            // Transient 1..=5 empty blocks while primed -> smooth PLC through resampler + advance consumed_pts_us.
            self.render_plc_through_resampler(out_interleaved, true);
            if let Some(c) = self.consumed_pts_us.as_mut() {
                *c = c.saturating_add(cb_duration_us);
            }
            return true;
        };
        self.consecutive_empty_blocks = 0;

        let is_sync_mode = group_delay_us > 0;
        let effective_solo_target = self
            .solo_target_frames
            .max(nominal_out_frames.saturating_add(480).saturating_add(48));
        let target_local_dac_us = clock
            .unified_to_local_us(UnifiedTimestampUs(head_pts_us))
            .saturating_sub(i64::from(calibrated_offset_us));

        // Strict `PrimingUntilPts` gate (§5.5.1 #1).
        if !self.primed {
            let ready = if is_sync_mode {
                target_local_dac_us <= dac_output_mono_us.saturating_add(cb_duration_us / 2)
            } else {
                self.buffered_frames() >= effective_solo_target.max(out_frames.saturating_add(4))
            };
            if !ready {
                out_interleaved.fill(0.0);
                return false;
            }
            self.primed = true;
            self.consumed_pts_us = Some(head_pts_us);
            self.last_sync_epoch = sync_epoch;
        }

        // Detect `SYNC_STEP_CROSSFADE` epoch change (80 ms equal-power crossfade).
        if sync_epoch != self.last_sync_epoch && (sync_flags & SYNC_FLAG_STEP_CROSSFADE) != 0 {
            self.last_sync_epoch = sync_epoch;
            self.step_crossfade.start_80ms();
            self.stats.step_crossfade_count = self.stats.step_crossfade_count.saturating_add(1);
        }

        // Closed-loop phase error Delta_e (ms): > 0 means playback is lagging (speed up).
        let instant_err_ms = if is_sync_mode {
            let err_us = dac_output_mono_us.saturating_sub(target_local_dac_us);
            self.last_phase_error_us = err_us.clamp(i32::MIN as i64, i32::MAX as i64) as i32;
            // Missing-packet gap hold: if the head packet's acoustic deadline is still more
            // than one full callback duration in the future (e.g. 1..N packets dropped on
            // Wi-Fi while a later packet is already queued), DO NOT pull the future packet
            // early! Hold it in the queue, emit smooth PLC for this missing slot, and advance
            // `consumed_pts_us` so the future packet plays at its exact target acoustic time.
            if target_local_dac_us > dac_output_mono_us.saturating_add(cb_duration_us) {
                self.render_plc_through_resampler(out_interleaved, true);
                let next_pts = self
                    .consumed_pts_us
                    .unwrap_or(head_pts_us)
                    .saturating_add(cb_duration_us);
                self.consumed_pts_us = Some(next_pts);
                return true;
            }
            (err_us as f64) * 1e-3
        } else {
            let buffered = self.buffered_frames();
            // On a transient oversized callback (e.g. WASAPI shared-mode late wakeup jumping from
            // 480 -> 960/1440 frames), discount the extra frames this single callback is about to
            // consume so accumulated frames do not trigger a false positive ASRC surge or Zone-C
            // discard, while preserving steady-state tracking on normal callbacks.
            let excess_out = out_frames.saturating_sub(nominal_out_frames);
            let effective_buffered = buffered
                .saturating_sub(excess_out)
                .max(buffered.min(effective_solo_target));
            let err_frames = (effective_buffered as f64) - (effective_solo_target as f64);
            let err_ms = err_frames * 1e3 / (self.sample_rate_hz as f64);
            self.last_phase_error_us = (err_ms * 1e3).round() as i32;
            err_ms
        };

        let ratio = match self.resampler.step_control(instant_err_ms, dt_sec, false) {
            AsrcControlAction::Resample { ratio, .. } => ratio,
            AsrcControlAction::TriggerPhaseSnapCrossfade { target_shift_frames } => {
                self.stats.phase_snap_count = self.stats.phase_snap_count.saturating_add(1);
                if target_shift_frames < 0 {
                    // Playback is too early (head frame is > 25 ms in the future):
                    // DO NOT drain forward; hold queue intact, fade smoothly, and re-prime
                    // until `target_local_dac_us` catches up to `dac_output_mono_us`.
                    self.render_plc_through_resampler(out_interleaved, true);
                    self.primed = false;
                    self.consumed_pts_us = None;
                    self.consecutive_empty_blocks = 0;
                    self.resampler.reset();
                    return false;
                }
                // Playback is lagging behind: capture up to 240 frames of old phase tail on
                // stack (zero heap!) before skipping forward to align with DAC time.
                let shift = target_shift_frames as usize;
                let mut old_tail = [0.0f32; PHASE_SNAP_CROSSFADE_FRAMES_5MS * 2];
                let tail_frames = self
                    .buffered_frames()
                    .min(PHASE_SNAP_CROSSFADE_FRAMES_5MS)
                    .min(shift);
                for f in 0..tail_frames {
                    if let Some(s) = self.pop_one_frame() {
                        old_tail[f * ch] = s[0];
                        if ch == 2 {
                            old_tail[f * ch + 1] = s[1];
                        }
                    }
                }
                let extra_skip = shift.saturating_sub(tail_frames);
                self.discard_frames(extra_skip);
                self.resampler
                    .begin_phase_snap_crossfade(&old_tail[..tail_frames * ch]);
                1.0
            }
        };

        // Pull resampled audio ON DEMAND directly from the packet pool (zero pre-pop discard,
        // zero heap allocations, seamless PLC fallback only when the pool genuinely runs dry).
        let mut underrun = false;
        let Self {
            channels: buf_ch,
            pool,
            order,
            count,
            head_frame_offset,
            resampler,
            step_crossfade,
            plc,
            stats,
            ..
        } = self;

        // If 80 ms / 5 ms step crossfade is active, snapshot decaying old tail before blending.
        // Avoid allocating/zeroing a 16 KiB stack buffer on the 99.9% steady-state path!
        let apply_step_xf =
            step_crossfade.is_active() && out_interleaved.len() <= DEFAULT_MIXER_MAX_BLOCK_FRAMES * 2;
        if apply_step_xf {
            let mut old_tail_buf = [0.0f32; DEFAULT_MIXER_MAX_BLOCK_FRAMES * 2];
            for f in 0..out_frames {
                let frame = plc.next_frame_raw();
                old_tail_buf[f * ch] = frame[0];
                if ch == 2 {
                    old_tail_buf[f * ch + 1] = frame[1];
                }
            }

            let (_, _, resamp_under) = resampler.process_pull(out_interleaved, ratio, || {
                while *count > 0 {
                    let head_idx = order[0];
                    let pkt = &pool[head_idx];
                    if *head_frame_offset < pkt.frames {
                        let base = *head_frame_offset * *buf_ch;
                        let l = pkt.samples[base];
                        let r = if *buf_ch == 2 {
                            pkt.samples[base + 1]
                        } else {
                            0.0
                        };
                        *head_frame_offset += 1;
                        if *head_frame_offset >= pkt.frames {
                            pool[head_idx].occupied = false;
                            for i in 1..*count {
                                order[i - 1] = order[i];
                            }
                            *count -= 1;
                            *head_frame_offset = 0;
                        }
                        plc.record_frame([l, r]);
                        return Some([l, r]);
                    }
                    pool[head_idx].occupied = false;
                    for i in 1..*count {
                        order[i - 1] = order[i];
                    }
                    *count -= 1;
                    *head_frame_offset = 0;
                }
                underrun = true;
                Some(plc.next_frame(&mut stats.plc_frames_generated))
            });
            underrun |= resamp_under;

            let mut blended = [0.0f32; DEFAULT_MIXER_MAX_BLOCK_FRAMES * 2];
            let n = out_interleaved.len();
            step_crossfade.process_interleaved(
                &old_tail_buf[..n],
                out_interleaved,
                &mut blended[..n],
                ch,
            );
            out_interleaved.copy_from_slice(&blended[..n]);
        } else {
            let (_, _, resamp_under) = resampler.process_pull(out_interleaved, ratio, || {
                while *count > 0 {
                    let head_idx = order[0];
                    let pkt = &pool[head_idx];
                    if *head_frame_offset < pkt.frames {
                        let base = *head_frame_offset * *buf_ch;
                        let l = pkt.samples[base];
                        let r = if *buf_ch == 2 {
                            pkt.samples[base + 1]
                        } else {
                            0.0
                        };
                        *head_frame_offset += 1;
                        if *head_frame_offset >= pkt.frames {
                            pool[head_idx].occupied = false;
                            for i in 1..*count {
                                order[i - 1] = order[i];
                            }
                            *count -= 1;
                            *head_frame_offset = 0;
                        }
                        plc.record_frame([l, r]);
                        return Some([l, r]);
                    }
                    pool[head_idx].occupied = false;
                    for i in 1..*count {
                        order[i - 1] = order[i];
                    }
                    *count -= 1;
                    *head_frame_offset = 0;
                }
                // Pool genuinely ran dry -> seamless phase-aligned PLC concealment.
                underrun = true;
                Some(plc.next_frame(&mut stats.plc_frames_generated))
            });
            underrun |= resamp_under;
        }

        // Advance virtual consumed PTS strictly by real output audio duration (Zero-Ratchet!).
        let next_pts = self
            .consumed_pts_us
            .unwrap_or(head_pts_us)
            .saturating_add(cb_duration_us);
        self.consumed_pts_us = Some(next_pts);
        underrun
    }
}

// ---------------------------------------------------------------------------
// LocalSyncDelayLine (Prevents Fast Local Endpoint Racing Ahead, §5.2.2)
// ---------------------------------------------------------------------------

/// Anchored local ring buffer holding local capture audio until exact unified acoustic target time.
///
/// Computes `Delta_hold = UnifiedToLocal(T_acoustic) - L_hw - L_cal - t_now` so the local speaker
/// stays precisely aligned with remote LAN / Wi-Fi / Bluetooth endpoints (zero echo!).
pub struct LocalSyncDelayLine {
    channels: usize,
    sample_rate_hz: u32,
    capacity_frames: usize,
    /// Pre-allocated sample ring (`capacity_frames * channels`, zero heap on RT path).
    samples: Box<[f32]>,
    /// Pre-allocated per-frame acoustic PTS ring (`capacity_frames`, zero heap on RT path).
    pts_us: Box<[i64]>,
    write_cursor: u64,
    read_cursor: u64,
    primed: bool,
    consecutive_empty_blocks: u32,
    resampler: PiAsrcV2Resampler,
    step_crossfade: EqualPowerCrossfade,
    /// Stack-sized snapshot buffer for 80 ms or 5 ms equal-power crossfade when jumping hold offset.
    xf_old_read_cursor: u64,
    /// Most recently emitted stereo frame, used for smooth fade-out to silence on negative shifts.
    last_output_frame: [f32; 2],
    /// Deferred fade-out + re-prime requested by a negative shift in `trigger_step_crossfade_80ms`.
    pending_negative_shift_fadeout: bool,
    last_phase_error_us: i32,
    overrun_drops: u64,
}

impl LocalSyncDelayLine {
    /// Allocates a new [`LocalSyncDelayLine`] (default `32_768` stereo frames = `682.7 ms` @ 48 kHz).
    pub fn new(
        capacity_frames: usize,
        channels: usize,
        sample_rate_hz: u32,
        interpolation: AsrcInterpolationMode,
    ) -> Self {
        let cap = capacity_frames.max(1024).next_power_of_two();
        let ch = channels.clamp(1, 2);
        Self {
            channels: ch,
            sample_rate_hz: sample_rate_hz.max(8_000),
            capacity_frames: cap,
            samples: vec![0.0f32; cap * ch].into_boxed_slice(),
            pts_us: vec![0i64; cap].into_boxed_slice(),
            write_cursor: 0,
            read_cursor: 0,
            primed: false,
            consecutive_empty_blocks: 0,
            resampler: PiAsrcV2Resampler::new(ch, sample_rate_hz, interpolation),
            step_crossfade: EqualPowerCrossfade::new(),
            xf_old_read_cursor: 0,
            last_output_frame: [0.0, 0.0],
            pending_negative_shift_fadeout: false,
            last_phase_error_us: 0,
            overrun_drops: 0,
        }
    }

    #[inline]
    pub fn capacity_frames(&self) -> usize {
        self.capacity_frames
    }

    #[inline]
    pub fn read_cursor(&self) -> u64 {
        self.read_cursor
    }

    #[inline]
    pub fn available_frames(&self) -> usize {
        self.write_cursor.saturating_sub(self.read_cursor) as usize
    }

    #[inline]
    pub fn last_phase_error_us(&self) -> i32 {
        self.last_phase_error_us
    }

    #[inline]
    pub fn overrun_drops(&self) -> u64 {
        self.overrun_drops
    }

    #[inline]
    pub fn is_primed(&self) -> bool {
        self.primed
    }

    #[inline]
    pub fn reset(&mut self) {
        self.write_cursor = 0;
        self.read_cursor = 0;
        self.primed = false;
        self.consecutive_empty_blocks = 0;
        self.resampler.reset();
        self.step_crossfade = EqualPowerCrossfade::new();
        self.xf_old_read_cursor = 0;
        self.last_output_frame = [0.0, 0.0];
        self.pending_negative_shift_fadeout = false;
        self.last_phase_error_us = 0;
    }

    #[inline]
    pub fn clear_stats(&mut self) {
        self.overrun_drops = 0;
    }

    /// Computes exact hold duration `Delta_hold` (RUST_CORE_SPEC §5.2.2):
    /// `UnifiedToLocal(T_acoustic) - L_hw - L_cal - t_now`.
    #[inline]
    pub fn compute_hold_duration_us(
        clock: &ClockSnapshot,
        acoustic_pts_us: i64,
        hw_latency_us: u32,
        calibrated_offset_us: i32,
        now_local_mono_us: i64,
    ) -> i64 {
        let local_dac_out = clock.unified_to_local_us(UnifiedTimestampUs(acoustic_pts_us));
        local_dac_out
            .saturating_sub(i64::from(hw_latency_us))
            .saturating_sub(i64::from(calibrated_offset_us))
            .saturating_sub(now_local_mono_us)
    }

    /// Pushes freshly captured local interleaved audio stamped with `T_acoustic = T_cap_unified + D_group`.
    /// Strictly zero heap allocations!
    pub fn push_capture_frames(
        &mut self,
        interleaved: &[f32],
        first_frame_acoustic_pts_us: i64,
    ) -> usize {
        let ch = self.channels;
        let frames = interleaved.len() / ch;
        if frames == 0 {
            return 0;
        }
        self.consecutive_empty_blocks = 0;
        let mask = self.capacity_frames - 1;
        let used = self.available_frames();
        let free = self.capacity_frames.saturating_sub(used);
        if free < frames {
            // Advance read cursor to keep latest samples (never block producer).
            let drop_n = frames - free;
            self.read_cursor = self.read_cursor.saturating_add(drop_n as u64);
            self.overrun_drops = self.overrun_drops.saturating_add(drop_n as u64);
        }

        let us_per_frame_num = 1_000_000i64;
        let sr = i64::from(self.sample_rate_hz);
        for f in 0..frames {
            let slot = (self.write_cursor as usize) & mask;
            for c in 0..ch {
                self.samples[slot * ch + c] = flush_denormal(interleaved[f * ch + c]);
            }
            self.pts_us[slot] = first_frame_acoustic_pts_us
                .saturating_add((f as i64) * us_per_frame_num / sr);
            self.write_cursor = self.write_cursor.saturating_add(1);
        }
        frames
    }

    /// Triggers an 80 ms (`3840` frames) dual-pointer equal-power cosine crossfade when `D_group`
    /// steps by `> 20 ms` (RUST_CORE_SPEC §5.3 Strategy B).
    ///
    /// Positive shifts discard stale buffered audio and crossfade forward; negative shifts
    /// (`D_group` expanded so the head frame's target PTS lies in the future) NEVER rewind
    /// `read_cursor` — instead they fade smoothly to silence on the next render callback and let
    /// `PrimingUntilPts` hold until the new target PTS arrives.
    pub fn trigger_step_crossfade_80ms(&mut self, target_shift_frames: i32) {
        if target_shift_frames > 0 {
            self.xf_old_read_cursor = self.read_cursor;
            let advance = (target_shift_frames as u64).min(self.available_frames() as u64);
            self.read_cursor = self.read_cursor.saturating_add(advance);
            self.pending_negative_shift_fadeout = false;
            self.step_crossfade.start_80ms();
        } else if target_shift_frames < 0 {
            self.step_crossfade = EqualPowerCrossfade::new();
            self.pending_negative_shift_fadeout = true;
        }
    }

    /// Writes a smooth 5 ms (`<= 240`-frame) cosine fade-out from `self.last_output_frame` to
    /// silence into `out_interleaved` and zeroes any trailing frames (zero heap).
    fn write_fadeout_to_silence(&mut self, out_interleaved: &mut [f32]) {
        let ch = self.channels;
        let out_frames = out_interleaved.len() / ch;
        let fade_frames = out_frames.min(PHASE_SNAP_CROSSFADE_FRAMES_5MS);
        let [last_l, last_r] = self.last_output_frame;
        for f in 0..fade_frames {
            let w = if f + 1 >= fade_frames {
                0.0f32
            } else {
                let t = ((f + 1) as f64) / (fade_frames as f64);
                (t * core::f64::consts::FRAC_PI_2).cos() as f32
            };
            out_interleaved[f * ch] = flush_denormal(last_l * w);
            if ch == 2 {
                out_interleaved[f * ch + 1] = flush_denormal(last_r * w);
            }
        }
        if fade_frames < out_frames {
            out_interleaved[fade_frames * ch..out_frames * ch].fill(0.0);
        }
        self.last_output_frame = [0.0, 0.0];
    }

    #[inline]
    fn read_frame_at(&self, cursor: u64) -> [f32; 2] {
        let mask = self.capacity_frames - 1;
        let slot = (cursor as usize) & mask;
        let l = self.samples[slot * self.channels];
        let r = if self.channels == 2 {
            self.samples[slot * self.channels + 1]
        } else {
            0.0
        };
        [l, r]
    }

    /// Renders `out_interleaved` frames aligned to `now_local_mono_us` + `hw_latency_us` + `calibrated_offset_us`.
    /// Returns `true` on underrun. Strictly zero heap allocations!
    pub fn render_aligned(
        &mut self,
        out_interleaved: &mut [f32],
        clock: &ClockSnapshot,
        now_local_mono_us: i64,
        hw_latency_us: u32,
        calibrated_offset_us: i32,
    ) -> bool {
        let ch = self.channels;
        let out_frames = out_interleaved.len() / ch;
        if out_frames == 0 {
            return false;
        }
        if self.pending_negative_shift_fadeout {
            self.pending_negative_shift_fadeout = false;
            self.write_fadeout_to_silence(out_interleaved);
            self.primed = false;
            self.resampler.reset();
            return false;
        }
        if self.available_frames() == 0 {
            out_interleaved.fill(0.0);
            self.last_output_frame = [0.0, 0.0];
            if !self.primed {
                return false;
            }
            self.consecutive_empty_blocks = self.consecutive_empty_blocks.saturating_add(1);
            // Transient 1..=5 empty blocks (~25-50 ms) still report a real capture underrun;
            // sustained emptiness means local capture went silent/idle (e.g. macOS ProcessTap
            // delivers zero callbacks while no app plays audio), so disarm priming cleanly.
            if self.consecutive_empty_blocks > 5 {
                self.primed = false;
                self.resampler.reset();
                return false;
            }
            return true;
        }
        self.consecutive_empty_blocks = 0;

        let mask = self.capacity_frames - 1;
        let cb_duration_us = (out_frames as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
        let dt_sec = (out_frames as f64) / (self.sample_rate_hz as f64);

        // Strict `PrimingUntilPts` hold: wait until `Delta_hold <= cb_duration / 2` and enough
        // frames are buffered for one render block + resampler lookahead & max ratio headroom.
        // Shed stale pre-start frames (> 25 ms behind DAC) before priming so a capture head-start
        // never triggers a cold-start Zone-C discard underrun.
        if !self.primed {
            let min_prime_frames = out_frames.saturating_add(out_frames / 128 + 8);
            for _ in 0..8 {
                if self.available_frames() == 0 {
                    break;
                }
                let head_slot = (self.read_cursor as usize) & mask;
                let head_pts = self.pts_us[head_slot];
                let pre_hold_us = Self::compute_hold_duration_us(
                    clock,
                    head_pts,
                    hw_latency_us,
                    calibrated_offset_us,
                    now_local_mono_us,
                );
                if pre_hold_us < -25_000 {
                    let skip = (((-pre_hold_us - 5_000) as i128 * i128::from(self.sample_rate_hz))
                        / 1_000_000)
                        .clamp(1, self.available_frames() as i128) as u64;
                    self.read_cursor = self.read_cursor.saturating_add(skip);
                } else {
                    break;
                }
            }
            if self.available_frames() < min_prime_frames {
                out_interleaved.fill(0.0);
                self.last_output_frame = [0.0, 0.0];
                return false;
            }
            let head_slot = (self.read_cursor as usize) & mask;
            let head_acoustic_pts_us = self.pts_us[head_slot];
            let pre_hold_us = Self::compute_hold_duration_us(
                clock,
                head_acoustic_pts_us,
                hw_latency_us,
                calibrated_offset_us,
                now_local_mono_us,
            );
            if pre_hold_us > cb_duration_us / 2 {
                out_interleaved.fill(0.0);
                self.last_output_frame = [0.0, 0.0];
                return false;
            }
            self.primed = true;
        }

        let head_slot = (self.read_cursor as usize) & mask;
        let head_acoustic_pts_us = self.pts_us[head_slot];
        let hold_us = Self::compute_hold_duration_us(
            clock,
            head_acoustic_pts_us,
            hw_latency_us,
            calibrated_offset_us,
            now_local_mono_us,
        );

        // Phase error: `Delta_e = -hold_us` (`> 0` means head frame is late -> speed up).
        let phase_err_us = -hold_us;
        self.last_phase_error_us = phase_err_us.clamp(i32::MIN as i64, i32::MAX as i64) as i32;
        let instant_err_ms = (phase_err_us as f64) * 1e-3;

        // If 80 ms dual-pointer step crossfade is active, blend old & new read pointers cleanly.
        if self.step_crossfade.is_active() {
            let mut old_pair = [0.0f32; 2];
            let mut new_pair = [0.0f32; 2];
            let mut blended = [0.0f32; 2];
            for f in 0..out_frames {
                let old_s = if self.xf_old_read_cursor < self.write_cursor {
                    let s = self.read_frame_at(self.xf_old_read_cursor);
                    self.xf_old_read_cursor = self.xf_old_read_cursor.saturating_add(1);
                    s
                } else {
                    [0.0, 0.0]
                };
                let new_s = if self.read_cursor < self.write_cursor {
                    let s = self.read_frame_at(self.read_cursor);
                    self.read_cursor = self.read_cursor.saturating_add(1);
                    s
                } else {
                    [0.0, 0.0]
                };
                old_pair[0] = old_s[0];
                old_pair[1] = old_s[1];
                new_pair[0] = new_s[0];
                new_pair[1] = new_s[1];
                self.step_crossfade.process_interleaved(
                    &old_pair[..ch],
                    &new_pair[..ch],
                    &mut blended[..ch],
                    ch,
                );
                out_interleaved[f * ch] = blended[0];
                if ch == 2 {
                    out_interleaved[f * ch + 1] = blended[1];
                }
            }
            let last_base = (out_frames - 1) * ch;
            self.last_output_frame = [
                out_interleaved[last_base],
                if ch == 2 {
                    out_interleaved[last_base + 1]
                } else {
                    0.0
                },
            ];
            return false;
        }

        let ratio = match self.resampler.step_control(instant_err_ms, dt_sec, false) {
            AsrcControlAction::Resample { ratio, .. } => ratio,
            AsrcControlAction::TriggerPhaseSnapCrossfade { target_shift_frames } => {
                if target_shift_frames < 0 {
                    // D_group jumped up so the head frame's target PTS lies > 25 ms in the future:
                    // NEVER rewind `read_cursor` to replay historical audio! Smoothly fade out
                    // from the last emitted sample to silence, keep `read_cursor` intact, disarm
                    // priming, and let `PrimingUntilPts` hold until the new target PTS arrives.
                    self.write_fadeout_to_silence(out_interleaved);
                    self.primed = false;
                    self.resampler.reset();
                    return false;
                }
                let mut old_tail = [0.0f32; PHASE_SNAP_CROSSFADE_FRAMES_5MS * 2];
                let avail = self.available_frames().min(PHASE_SNAP_CROSSFADE_FRAMES_5MS);
                for f in 0..avail {
                    let s = self.read_frame_at(self.read_cursor.saturating_add(f as u64));
                    old_tail[f * ch] = s[0];
                    if ch == 2 {
                        old_tail[f * ch + 1] = s[1];
                    }
                }
                if target_shift_frames > 0 {
                    let skip = (target_shift_frames as u64).min(self.available_frames() as u64);
                    self.read_cursor = self.read_cursor.saturating_add(skip);
                }
                self.resampler
                    .begin_phase_snap_crossfade(&old_tail[..avail * ch]);
                1.0
            }
        };

        // Pull resampled audio ON DEMAND directly from the local ring (zero pre-pop discard,
        // zero heap allocations, no false underruns).
        let Self {
            channels: ring_ch,
            capacity_frames,
            samples,
            read_cursor,
            write_cursor,
            resampler,
            last_output_frame,
            ..
        } = self;
        let ring_mask = *capacity_frames - 1;
        let mut underrun = false;
        let (_, _, resamp_under) = resampler.process_pull(out_interleaved, ratio, || {
            if *read_cursor < *write_cursor {
                let slot = (*read_cursor as usize) & ring_mask;
                let base = slot * *ring_ch;
                let l = samples[base];
                let r = if *ring_ch == 2 {
                    samples[base + 1]
                } else {
                    0.0
                };
                *read_cursor = read_cursor.saturating_add(1);
                Some([l, r])
            } else {
                underrun = true;
                None
            }
        });
        let last_base = (out_frames - 1) * *ring_ch;
        *last_output_frame = [
            out_interleaved[last_base],
            if *ring_ch == 2 {
                out_interleaved[last_base + 1]
            } else {
                0.0
            },
        ];
        underrun || resamp_under
    }
}

// ---------------------------------------------------------------------------
// SyncAudioEndpointMixer (8-Source Lock-Free Pre-allocated RT Mixer, §5.6.1)
// ---------------------------------------------------------------------------

/// Per-source routing/gain configuration inside [`SyncAudioEndpointMixer`].
#[derive(Clone, Copy, Debug)]
pub struct MixerSourceConfig {
    pub active: bool,
    pub host_muted: bool,
    pub host_vol_percent: u8,
}

impl Default for MixerSourceConfig {
    fn default() -> Self {
        Self {
            active: false,
            host_muted: false,
            host_vol_percent: 100,
        }
    }
}

/// Summary statistics returned by [`SyncAudioEndpointMixer::render_mix`].
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct MixerRenderStats {
    pub frames_rendered: usize,
    pub underrun: bool,
    pub peak_abs: f32,
    pub aec_ref_frames_written: usize,
}

/// Pre-allocated 8-source lock-free endpoint mixer implementing the 6-step RT pipeline
/// from RUST_CORE_SPEC §5.6.1 (zero heap allocation in `render_mix`).
pub struct SyncAudioEndpointMixer {
    output_channels: usize,
    sample_rate_hz: u32,
    hw_volume_mode: HardwareVolumeMode,
    output_vol_percent: u8,
    output_muted: bool,
    is_loudspeaker: bool,
    hw_latency_us: u32,
    calibrated_offset_us: i32,
    headphone_guard: HeadphoneSafetyGuard,

    /// Slot 0: local `LocalSyncDelayLine`.
    local_delay_line: LocalSyncDelayLine,
    /// Slots 1..7: remote `SyncJitterPlayoutBuffer`s.
    remote_buffers: Box<[SyncJitterPlayoutBuffer]>,
    source_cfgs: [MixerSourceConfig; MAX_MIXER_SOURCES],
    source_ramps: [LinearGainRamp; MAX_MIXER_SOURCES],

    /// Pre-allocated RT scratch buffers (zero heap allocation in `render_mix`).
    mix_scratch: Box<[f32]>,
    slot_scratch: Box<[f32]>,
    limiter: SoftKneeLimiter,
}

impl SyncAudioEndpointMixer {
    /// Creates a fully pre-allocated [`SyncAudioEndpointMixer`] for one physical output endpoint.
    pub fn new(
        output_channels: usize,
        sample_rate_hz: u32,
        hw_volume_mode: HardwareVolumeMode,
        is_loudspeaker: bool,
        is_personal_headphone: bool,
        interpolation: AsrcInterpolationMode,
    ) -> Self {
        let out_ch = output_channels.clamp(1, 2);
        let sr = sample_rate_hz.max(8_000);
        let mut remotes = Vec::with_capacity(MAX_MIXER_SOURCES - 1);
        for _ in 1..MAX_MIXER_SOURCES {
            remotes.push(SyncJitterPlayoutBuffer::new(
                2,
                sr,
                DEFAULT_JITTER_POOL_SLOTS,
                interpolation,
            ));
        }

        let ramps = [LinearGainRamp::new(0.0, DEFAULT_GAIN_RAMP_FRAMES); MAX_MIXER_SOURCES];
        Self {
            output_channels: out_ch,
            sample_rate_hz: sr,
            hw_volume_mode,
            output_vol_percent: 100,
            output_muted: false,
            is_loudspeaker,
            hw_latency_us: 0,
            calibrated_offset_us: 0,
            headphone_guard: HeadphoneSafetyGuard::new(is_personal_headphone),
            local_delay_line: LocalSyncDelayLine::new(
                DEFAULT_DELAY_LINE_CAPACITY_FRAMES,
                2,
                sr,
                interpolation,
            ),
            remote_buffers: remotes.into_boxed_slice(),
            source_cfgs: [MixerSourceConfig::default(); MAX_MIXER_SOURCES],
            source_ramps: ramps,
            mix_scratch: vec![0.0f32; DEFAULT_MIXER_MAX_BLOCK_FRAMES * 2].into_boxed_slice(),
            slot_scratch: vec![0.0f32; DEFAULT_MIXER_MAX_BLOCK_FRAMES * 2].into_boxed_slice(),
            limiter: SoftKneeLimiter::new(sr),
        }
    }

    #[inline]
    pub fn sample_rate_hz(&self) -> u32 {
        self.sample_rate_hz
    }

    #[inline]
    pub fn set_endpoint_latency(&mut self, hw_latency_us: u32, calibrated_offset_us: i32) {
        self.hw_latency_us = hw_latency_us;
        self.calibrated_offset_us = calibrated_offset_us.clamp(-250_000, 250_000);
    }

    #[inline]
    pub fn set_output_volume(&mut self, volume_percent: u8, muted: bool) {
        self.output_vol_percent = volume_percent.min(100);
        self.output_muted = muted || self.headphone_guard.is_suspended_by_disconnect;
        self.refresh_all_gain_targets();
    }

    #[inline]
    pub fn set_source_config(&mut self, slot: usize, cfg: MixerSourceConfig) {
        if slot >= MAX_MIXER_SOURCES {
            return;
        }
        self.source_cfgs[slot] = cfg;
        self.refresh_slot_gain_target(slot);
    }

    #[inline]
    pub fn set_source_dtx_sleeping(&mut self, slot: usize, sleeping: bool) {
        if let Some(buf) = self.remote_buffer_mut(slot) {
            buf.set_dtx_sleeping(sleeping);
        }
    }

    #[inline]
    pub fn effective_gain_for_slot(&self, slot: usize) -> f32 {
        if slot >= MAX_MIXER_SOURCES || !self.source_cfgs[slot].active {
            return 0.0;
        }
        let cfg = self.source_cfgs[slot];
        compute_effective_gain(
            cfg.host_muted,
            cfg.host_vol_percent,
            self.output_muted || self.headphone_guard.muted,
            self.output_vol_percent,
        )
    }

    #[inline]
    pub fn bus_digital_gain_for_slot(&self, slot: usize) -> f32 {
        if slot >= MAX_MIXER_SOURCES || !self.source_cfgs[slot].active {
            return 0.0;
        }
        let cfg = self.source_cfgs[slot];
        compute_bus_digital_gain(
            cfg.host_muted,
            cfg.host_vol_percent,
            self.output_muted || self.headphone_guard.muted,
            self.output_vol_percent,
            self.hw_volume_mode,
        )
    }

    fn refresh_slot_gain_target(&mut self, slot: usize) {
        let g = self.bus_digital_gain_for_slot(slot);
        self.source_ramps[slot].set_target(g);
    }

    fn refresh_all_gain_targets(&mut self) {
        for slot in 0..MAX_MIXER_SOURCES {
            self.refresh_slot_gain_target(slot);
        }
    }

    /// Triggers `< 5 ms` emergency mute when a personal headphone disconnects.
    pub fn on_headphone_disconnect(
        &mut self,
        event_mono_us: i64,
        handled_mono_us: i64,
        was_direct_hardware_bypass: bool,
    ) -> EmergencyMuteDecision {
        let decision = self.headphone_guard.on_disconnect(
            event_mono_us,
            handled_mono_us,
            was_direct_hardware_bypass,
        );
        if decision.triggered {
            self.output_muted = true;
            for ramp in &mut self.source_ramps {
                ramp.snap(0.0);
            }
        }
        decision
    }

    #[inline]
    pub fn headphone_guard(&self) -> HeadphoneSafetyGuard {
        self.headphone_guard
    }

    #[inline]
    pub fn local_delay_line(&self) -> &LocalSyncDelayLine {
        &self.local_delay_line
    }

    #[inline]
    pub fn local_delay_line_mut(&mut self) -> &mut LocalSyncDelayLine {
        &mut self.local_delay_line
    }

    #[inline]
    pub fn remote_buffer(&self, slot: usize) -> Option<&SyncJitterPlayoutBuffer> {
        slot.checked_sub(1).and_then(|idx| self.remote_buffers.get(idx))
    }

    #[inline]
    pub fn remote_buffer_mut(&mut self, slot: usize) -> Option<&mut SyncJitterPlayoutBuffer> {
        slot.checked_sub(1)
            .and_then(|idx| self.remote_buffers.get_mut(idx))
    }

    /// Resets all mixer buffers, statistics, gains, ramps, and limiter state (RT-safe, zero heap).
    pub fn reset(&mut self) {
        self.output_vol_percent = 100;
        self.output_muted = false;
        self.hw_latency_us = 0;
        self.calibrated_offset_us = 0;
        self.headphone_guard =
            HeadphoneSafetyGuard::new(self.headphone_guard.is_personal_headphone_output);
        self.local_delay_line.reset();
        self.local_delay_line.clear_stats();
        for buf in self.remote_buffers.iter_mut() {
            buf.reset();
            buf.clear_stats();
        }
        self.source_cfgs = [MixerSourceConfig::default(); MAX_MIXER_SOURCES];
        self.source_ramps = [LinearGainRamp::new(0.0, DEFAULT_GAIN_RAMP_FRAMES); MAX_MIXER_SOURCES];
        self.limiter.reset();
    }

    /// Executes the 6-step lock-free, zero-heap RT render pipeline (RUST_CORE_SPEC §5.6.1):
    /// 1. FTZ clear `mix_scratch`
    /// 2. Iterate up to 8 source slots (slot 0 = local delay line, slots 1..7 = remote jitter buffers)
    /// 3. Render aligned slot audio into `slot_scratch`
    /// 4. Apply 5 ms `LinearGainRamp` & accumulate into `mix_scratch`
    /// 5. Apply `SoftKneeLimiter` (`T=0.891, C=0.989`) and write to `out_interleaved` (stereo or mono downmix)
    /// 6. If `is_loudspeaker` & `aec_ref_mono_out` is provided, write `0.5 * (L + R)` aligned AEC3 reference
    pub fn render_mix(
        &mut self,
        out_interleaved: &mut [f32],
        clock: &ClockSnapshot,
        now_local_mono_us: i64,
        mut aec_ref_mono_out: Option<&mut [f32]>,
    ) -> MixerRenderStats {
        let out_ch = self.output_channels;
        let requested_frames = out_interleaved.len() / out_ch;
        let frames = requested_frames.min(DEFAULT_MIXER_MAX_BLOCK_FRAMES);
        if frames == 0 {
            return MixerRenderStats::default();
        }
        let stereo_len = frames * 2;
        let dac_output_mono_us = now_local_mono_us.saturating_add(i64::from(self.hw_latency_us));

        // Step 1: Clear pre-allocated stereo mix bus.
        self.mix_scratch[..stereo_len].fill(0.0);

        let mut any_underrun = false;

        // Step 2–4: Slot 0 (local `LocalSyncDelayLine`).
        let local_target_gain = self.bus_digital_gain_for_slot(0);
        let local_audible = self.source_cfgs[0].active && local_target_gain > 1e-6;
        if local_audible || self.source_ramps[0].current_gain() > 0.0 {
            let under = self.local_delay_line.render_aligned(
                &mut self.slot_scratch[..stereo_len],
                clock,
                now_local_mono_us,
                self.hw_latency_us,
                self.calibrated_offset_us,
            );
            if local_audible {
                any_underrun |= under;
            }
            self.source_ramps[0].apply_and_accumulate(
                &self.slot_scratch[..stereo_len],
                &mut self.mix_scratch[..stereo_len],
                2,
            );
        } else if (!self.source_cfgs[0].active || self.source_cfgs[0].host_muted)
            && (self.local_delay_line.is_primed() || self.local_delay_line.available_frames() > 0)
        {
            self.local_delay_line.reset();
        }

        // Step 2–4: Slots 1..7 (remote `SyncJitterPlayoutBuffer`s).
        for slot in 1..MAX_MIXER_SOURCES {
            let target_gain = self.bus_digital_gain_for_slot(slot);
            let audible = self.source_cfgs[slot].active && target_gain > 1e-6;
            if audible || self.source_ramps[slot].current_gain() > 0.0 {
                let dtx_sleeping = self.remote_buffers[slot - 1].is_dtx_sleeping();
                let under = self.remote_buffers[slot - 1].render_block(
                    &mut self.slot_scratch[..stereo_len],
                    clock,
                    dac_output_mono_us,
                    self.calibrated_offset_us,
                );
                if audible && !dtx_sleeping {
                    any_underrun |= under;
                }
                self.source_ramps[slot].apply_and_accumulate(
                    &self.slot_scratch[..stereo_len],
                    &mut self.mix_scratch[..stereo_len],
                    2,
                );
            } else if (!self.source_cfgs[slot].active || self.source_cfgs[slot].host_muted)
                && (self.remote_buffers[slot - 1].is_primed()
                    || self.remote_buffers[slot - 1].buffered_frames() > 0)
            {
                self.remote_buffers[slot - 1].reset();
            }
        }

        // Step 5: Terminal SoftKneeLimiter (`T=0.891, C=0.989`) + write output buffer.
        let peak_abs = self
            .limiter
            .process_in_place(&mut self.mix_scratch[..stereo_len], 2);

        if out_ch == 2 {
            out_interleaved[..stereo_len].copy_from_slice(&self.mix_scratch[..stereo_len]);
        } else {
            for (f, dst) in out_interleaved.iter_mut().enumerate().take(frames) {
                let mono = 0.5 * (self.mix_scratch[f * 2] + self.mix_scratch[f * 2 + 1]);
                *dst = flush_denormal(mono);
            }
        }

        // Step 6: Loudspeaker AEC3 aligned mono reference mirror (`0.5 * (L + R)`).
        let mut aec_written = 0usize;
        if self.is_loudspeaker {
            if let Some(ref mut aec_out) = aec_ref_mono_out {
                let n = frames.min(aec_out.len());
                for (f, dst) in aec_out.iter_mut().enumerate().take(n) {
                    *dst =
                        flush_denormal(0.5 * (self.mix_scratch[f * 2] + self.mix_scratch[f * 2 + 1]));
                }
                aec_written = n;
            }
        }

        MixerRenderStats {
            frames_rendered: frames,
            underrun: any_underrun,
            peak_abs,
            aec_ref_frames_written: aec_written,
        }
    }

    /// Generates a 10 ms crisp calibration metronome click (optional Level 1 manual sync preview).
    pub fn write_metronome_click_10ms(out_interleaved: &mut [f32], channels: usize) {
        let ch = channels.max(1);
        let frames = (out_interleaved.len() / ch).min(480);
        for f in 0..frames {
            let t = (f as f32) / (SAMPLE_RATE_HZ as f32);
            let env = ((f as f32 / frames.max(1) as f32) * FRAC_PI_2).cos();
            let s = flush_denormal(0.25 * env * (2.0 * core::f32::consts::PI * 1000.0 * t).sin());
            for c in 0..ch {
                out_interleaved[f * ch + c] = s;
            }
        }
    }
}
