//! Sync Playout group delay budget controller, 4-state seamless FSM, and
//! equal-power cosine crossfade engine (RUST_CORE_SPEC §5.2–§5.3).

#![forbid(unsafe_code)]

use crate::codec::{flush_denormal, SYNC_FLAG_MODE_GROUP, SYNC_FLAG_STEP_CROSSFADE, SYNC_FLAG_SYNC_VALID};
use core::f64::consts::FRAC_PI_2;
use serde::{Deserialize, Serialize};

/// Hard upper bound on sync group playout delay (`350 ms`, RUST_CORE_SPEC §5.2.1).
pub const MAX_SYNC_GROUP_DELAY_US: u32 = 350_000;
/// Wired path safety margin (`4 ms`).
pub const MARGIN_WIRED_US: u32 = 4_000;
/// Wi-Fi path safety margin (`6 ms`).
pub const MARGIN_WIFI_US: u32 = 6_000;

/// Maximum response latency for budget expansion (`50 ms`).
pub const DELAY_EXPAND_RESPONSE_US: i64 = 50_000;
/// Continuous low-margin hold time required before shrinking `D_group` (`5.0 s`).
pub const DELAY_SHRINK_HOLD_US: i64 = 5_000_000;
/// Minimum spare margin required to trigger budget shrinkage (`4.0 ms`).
pub const DELAY_SHRINK_MARGIN_US: u32 = 4_000;
/// Maximum shrinkage slew rate (`2 ms/s = 2000 us/s`).
pub const DELAY_SHRINK_MAX_RATE_US_PER_SEC: u32 = 2_000;

/// Threshold separating bounded Zone B ramp (`<= 20 ms`) from 80 ms crossfade (`> 20 ms`).
pub const TRANSITION_CROSSFADE_THRESHOLD_US: u32 = 20_000;
/// 80 ms equal-power cosine crossfade length at 48 kHz (`3840` frames).
pub const STEP_CROSSFADE_FRAMES_80MS: usize = 3_840;
/// 5 ms equal-power cosine crossfade length at 48 kHz (`240` frames, Zone C phase-snap).
pub const PHASE_SNAP_CROSSFADE_FRAMES_5MS: usize = 240;

/// Lock-in phase error threshold (`1.5 ms = 1500 us`, RUST_CORE_SPEC §5.3).
pub const SYNC_LOCK_ERROR_THRESHOLD_US: u32 = 1_500;
/// Continuous lock-in hold duration (`200 ms = 200_000 us`, RUST_CORE_SPEC §5.3).
pub const SYNC_LOCK_HOLD_US: i64 = 200_000;
/// Re-transition threshold when locked and `|delta_D| > 4 ms`.
pub const LOCKED_RETRANSITION_DELTA_US: u32 = 4_000;

/// Clamped acoustic calibration offset bounds (`±250 ms`).
pub const MIN_CAL_OFFSET_US: i32 = -250_000;
pub const MAX_CAL_OFFSET_US: i32 = 250_000;

/// Per-endpoint latency budget tuple reported to the source host (RUST_CORE_SPEC §5.2.1).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SyncEndpointBudget {
    pub endpoint_slot: u32,
    pub is_local: bool,
    pub is_default_local_output: bool,
    pub is_wifi: bool,
    pub muted: bool,
    pub online: bool,
    pub capture_latency_us: u32,
    pub net_p99_us: u32,
    pub jitter_us: u32,
    pub hw_latency_us: u32,
    pub calibrated_offset_us: i32,
}

impl SyncEndpointBudget {
    /// Returns `true` if this endpoint belongs to the active sync group `G(S_m)`.
    #[inline]
    pub const fn is_active_member(&self) -> bool {
        self.online && !self.muted
    }

    /// Computes raw end-to-end preparation budget in microseconds (before group safety margin).
    /// Local endpoints always have `0` network and `0` jitter contribution.
    #[inline]
    pub const fn raw_budget_us(&self) -> u32 {
        let net = if self.is_local { 0 } else { self.net_p99_us };
        let jit = if self.is_local { 0 } else { self.jitter_us };
        let cal = if self.calibrated_offset_us < MIN_CAL_OFFSET_US {
            MIN_CAL_OFFSET_US
        } else if self.calibrated_offset_us > MAX_CAL_OFFSET_US {
            MAX_CAL_OFFSET_US
        } else {
            self.calibrated_offset_us
        };
        let sum = (self.capture_latency_us as i64)
            + (net as i64)
            + (jit as i64)
            + (self.hw_latency_us as i64)
            + (cal as i64);
        if sum <= 0 {
            0
        } else if sum > u32::MAX as i64 {
            u32::MAX
        } else {
            sum as u32
        }
    }
}

/// Output of [`GroupDelayController::update`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct GroupDelayUpdate {
    /// Active smoothed group delay budget `D_group` in microseconds (`0` if `|G| <= 1`).
    pub group_delay_us: u32,
    /// Instantaneous raw target delay (capped at `350 ms`) before shrink hysteresis.
    pub raw_target_us: u32,
    /// Number of active participating endpoints `|G|`.
    pub active_count: usize,
    /// `true` if at least one active endpoint exceeded `MAX_SYNC_GROUP_DELAY_US` (weak-sync warning).
    pub capped_over_limit: bool,
}

/// Dynamic `D_group(S_m)` budget controller with fast expansion (`<= 50 ms`) and
/// anti-oscillation slow shrinkage (`5 s` hold with `> 4 ms` margin, then `<= 2 ms/s`).
#[derive(Clone, Copy, Debug)]
pub struct GroupDelayController {
    current_delay_us: u32,
    last_update_mono_us: Option<i64>,
    shrink_eligible_since_us: Option<i64>,
    pending_expand_target_us: Option<u32>,
    pending_expand_since_us: Option<i64>,
}

impl Default for GroupDelayController {
    fn default() -> Self {
        Self::new()
    }
}

impl GroupDelayController {
    #[inline]
    pub const fn new() -> Self {
        Self {
            current_delay_us: 0,
            last_update_mono_us: None,
            shrink_eligible_since_us: None,
            pending_expand_target_us: None,
            pending_expand_since_us: None,
        }
    }

    #[inline]
    pub const fn current_delay_us(&self) -> u32 {
        self.current_delay_us
    }

    #[inline]
    pub fn reset(&mut self) {
        self.current_delay_us = 0;
        self.last_update_mono_us = None;
        self.shrink_eligible_since_us = None;
        self.pending_expand_target_us = None;
        self.pending_expand_since_us = None;
    }

    /// Enforces a minimum active group delay floor (clamped to `MAX_SYNC_GROUP_DELAY_US`)
    /// when a multi-endpoint sync group is active (`current_delay_us > 0`).
    #[inline]
    pub fn enforce_floor_us(&mut self, floor_us: u32) -> u32 {
        if self.current_delay_us > 0 {
            let clamped = floor_us.min(MAX_SYNC_GROUP_DELAY_US);
            if self.current_delay_us < clamped {
                self.current_delay_us = clamped;
                self.shrink_eligible_since_us = None;
            }
        }
        self.current_delay_us
    }

    /// Computes instantaneous raw `D_group` from active endpoints without advancing state.
    pub fn compute_raw_target(endpoints: &[SyncEndpointBudget]) -> (u32, usize, bool) {
        let mut active_count = 0usize;
        let mut max_raw: u32 = 0;
        let mut any_wifi = false;

        for ep in endpoints {
            if !ep.is_active_member() {
                continue;
            }
            active_count += 1;
            let raw = ep.raw_budget_us();
            if raw > max_raw {
                max_raw = raw;
            }
            if !ep.is_local && ep.is_wifi {
                any_wifi = true;
            }
        }

        if active_count <= 1 {
            return (0, active_count, false);
        }

        let margin = if any_wifi {
            MARGIN_WIFI_US
        } else {
            MARGIN_WIRED_US
        };
        let uncapped = max_raw.saturating_add(margin);
        let capped_over_limit = uncapped > MAX_SYNC_GROUP_DELAY_US;
        let target = uncapped.min(MAX_SYNC_GROUP_DELAY_US);
        (target, active_count, capped_over_limit)
    }

    /// Updates `D_group` at monotonic timestamp `now_mono_us` (zero heap).
    pub fn update(
        &mut self,
        endpoints: &[SyncEndpointBudget],
        now_mono_us: i64,
    ) -> GroupDelayUpdate {
        let (raw_target, active_count, capped_over_limit) = Self::compute_raw_target(endpoints);
        let prev_ts = self.last_update_mono_us.replace(now_mono_us);

        if active_count <= 1 {
            // Solo or bypass mode: immediately clear sync group delay budget.
            self.current_delay_us = 0;
            self.shrink_eligible_since_us = None;
            self.pending_expand_target_us = None;
            self.pending_expand_since_us = None;
            return GroupDelayUpdate {
                group_delay_us: 0,
                raw_target_us: 0,
                active_count,
                capped_over_limit: false,
            };
        }

        if self.current_delay_us == 0 {
            // Initial transition into a multi-endpoint sync group: adopt target immediately.
            self.current_delay_us = raw_target;
            self.shrink_eligible_since_us = None;
            self.pending_expand_target_us = None;
            self.pending_expand_since_us = None;
        } else if raw_target > self.current_delay_us {
            // Fast expansion: cancel any shrinkage timer and respond within <= 50 ms.
            self.shrink_eligible_since_us = None;
            let expand_start = *self.pending_expand_since_us.get_or_insert(now_mono_us);
            let peak_target = self
                .pending_expand_target_us
                .map_or(raw_target, |prev| prev.max(raw_target));
            self.pending_expand_target_us = Some(peak_target);

            // Apply immediately on first expand or once the 50 ms window elapses so
            // underrun protection is strictly <= 50 ms.
            if now_mono_us.saturating_sub(expand_start) <= DELAY_EXPAND_RESPONSE_US {
                self.current_delay_us = peak_target;
                self.pending_expand_target_us = None;
                self.pending_expand_since_us = None;
            }
        } else {
            self.pending_expand_target_us = None;
            self.pending_expand_since_us = None;

            let spare_margin = self.current_delay_us.saturating_sub(raw_target);
            if spare_margin > DELAY_SHRINK_MARGIN_US {
                let since = *self.shrink_eligible_since_us.get_or_insert(now_mono_us);
                let shrink_start = since.saturating_add(DELAY_SHRINK_HOLD_US);
                if now_mono_us >= shrink_start {
                    // Credit shrinkage only for elapsed time after the 5.0 s hold threshold (`<= 2 ms/s`).
                    let eff_prev = prev_ts.unwrap_or(shrink_start).max(shrink_start);
                    let shrink_dt_us = now_mono_us.saturating_sub(eff_prev).max(0);
                    let max_step = ((shrink_dt_us as u128)
                        * (DELAY_SHRINK_MAX_RATE_US_PER_SEC as u128)
                        / 1_000_000) as u32;
                    let step = max_step.min(spare_margin);
                    self.current_delay_us = self.current_delay_us.saturating_sub(step);
                }
            } else {
                // Spare margin dropped to <= 4 ms: reset 5 s shrink hysteresis timer.
                self.shrink_eligible_since_us = None;
            }
        }

        GroupDelayUpdate {
            group_delay_us: self.current_delay_us,
            raw_target_us: raw_target,
            active_count,
            capped_over_limit,
        }
    }
}

/// Four-state seamless Solo <-> Sync Playout state machine (RUST_CORE_SPEC §5.3).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum SyncPlayoutMode {
    /// Only local default output active and no remote/AEC consumers (`0 ms` / `0% CPU`).
    DirectHardwareBypass,
    /// Single managed endpoint (`|G| = 1`): ultra-low-latency Solo mode (`D_group = 0`).
    SoloManagedLowLatency,
    /// Seamless transition when `|G|` crosses `1 <-> >=2` or `D_group` shifts.
    SyncGroupTransitioning,
    /// Multi-endpoint locked steady state (`|G| >= 2`, all `|Delta_e| <= 1.5 ms` for `>= 200 ms`).
    SyncPlayoutLocked,
}

/// Active transition strategy selected inside [`SyncPlayoutMode::SyncGroupTransitioning`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TransitionStrategy {
    None,
    /// `|Delta D| <= 20 ms`: bounded Zone B ramp (`<= +-3500 ppm`).
    BoundedRamp { delta_us: i32 },
    /// `|Delta D| > 20 ms`: 80 ms (`3840` frames) equal-power cosine crossfade with `SYNC_STEP_CROSSFADE`.
    Crossfade80ms { delta_us: i32, sync_epoch: u16 },
}

/// Output snapshot produced on each [`SyncPlayoutFsm::update`] tick.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SyncFsmOutput {
    pub mode: SyncPlayoutMode,
    pub group_delay_us: u32,
    pub sync_epoch: u16,
    pub sync_flags: u8,
    pub transition_strategy: TransitionStrategy,
    pub active_endpoint_count: usize,
    pub capped_over_limit: bool,
}

/// Seamless 4-state Sync Playout FSM paired with [`GroupDelayController`].
#[derive(Clone, Copy, Debug)]
pub struct SyncPlayoutFsm {
    mode: SyncPlayoutMode,
    delay_ctrl: GroupDelayController,
    sync_epoch: u16,
    active_strategy: TransitionStrategy,
    last_locked_delay_us: u32,
    within_lock_band_since_us: Option<i64>,
    step_crossfade_flag_until_us: Option<i64>,
}

impl Default for SyncPlayoutFsm {
    fn default() -> Self {
        Self::new()
    }
}

impl SyncPlayoutFsm {
    #[inline]
    pub const fn new() -> Self {
        Self {
            mode: SyncPlayoutMode::DirectHardwareBypass,
            delay_ctrl: GroupDelayController::new(),
            sync_epoch: 1,
            active_strategy: TransitionStrategy::None,
            last_locked_delay_us: 0,
            within_lock_band_since_us: None,
            step_crossfade_flag_until_us: None,
        }
    }

    #[inline]
    pub const fn mode(&self) -> SyncPlayoutMode {
        self.mode
    }

    #[inline]
    pub const fn sync_epoch(&self) -> u16 {
        self.sync_epoch
    }

    #[inline]
    pub const fn group_delay_us(&self) -> u32 {
        self.delay_ctrl.current_delay_us()
    }

    #[inline]
    pub const fn transition_strategy(&self) -> TransitionStrategy {
        self.active_strategy
    }

    /// Enforces a minimum `D_group` floor (clamped to `MAX_SYNC_GROUP_DELAY_US`) whenever
    /// sync-group mode is active (`group_delay_us > 0`).
    #[inline]
    pub fn enforce_group_delay_floor_us(&mut self, floor_us: u32) -> u32 {
        let d = self.delay_ctrl.enforce_floor_us(floor_us);
        if self.mode == SyncPlayoutMode::SyncPlayoutLocked && d > self.last_locked_delay_us {
            self.last_locked_delay_us = d;
        }
        d
    }

    /// Evaluates the 4-state FSM for the current endpoint set and max observed phase error.
    ///
    /// - `endpoints`: all candidate outputs routed from source `S_m`.
    /// - `external_aec_or_remote_sub`: `true` if local default output is also needed for AEC ref or remote subscribers.
    /// - `clock_synchronized`: `true` if M2 `UnifiedClockEngine` is synchronized (`SYNC_VALID`).
    /// - `max_abs_phase_error_us`: worst `|Delta_e|` across active endpoints in microseconds.
    /// - `now_mono_us`: current monotonic time in microseconds.
    pub fn update(
        &mut self,
        endpoints: &[SyncEndpointBudget],
        external_aec_or_remote_sub: bool,
        clock_synchronized: bool,
        max_abs_phase_error_us: u32,
        now_mono_us: i64,
    ) -> SyncFsmOutput {
        let prev_delay = self.delay_ctrl.current_delay_us();
        let delay_upd = self.delay_ctrl.update(endpoints, now_mono_us);
        let active_count = delay_upd.active_count;
        let new_delay = delay_upd.group_delay_us;

        // Check whether the sole active endpoint is the local default output.
        let sole_is_local_default = active_count == 1
            && endpoints
                .iter()
                .find(|e| e.is_active_member())
                .is_some_and(|e| e.is_local && e.is_default_local_output);

        if active_count == 0 || (sole_is_local_default && !external_aec_or_remote_sub) {
            self.mode = SyncPlayoutMode::DirectHardwareBypass;
            self.active_strategy = TransitionStrategy::None;
            self.last_locked_delay_us = 0;
            self.within_lock_band_since_us = None;
            self.step_crossfade_flag_until_us = None;
        } else if active_count == 1 {
            // Single managed output (remote or non-default local) -> Solo ultra-low-latency.
            if matches!(
                self.mode,
                SyncPlayoutMode::SyncGroupTransitioning | SyncPlayoutMode::SyncPlayoutLocked
            ) {
                self.sync_epoch = self.sync_epoch.wrapping_add(1).max(1);
            }
            self.mode = SyncPlayoutMode::SoloManagedLowLatency;
            self.active_strategy = TransitionStrategy::None;
            self.last_locked_delay_us = 0;
            self.within_lock_band_since_us = None;
            self.step_crossfade_flag_until_us = None;
        } else {
            // |G| >= 2: multi-endpoint sync group.
            let entering_sync = matches!(
                self.mode,
                SyncPlayoutMode::DirectHardwareBypass | SyncPlayoutMode::SoloManagedLowLatency
            );
            let delta_i64 = (new_delay as i64) - (prev_delay as i64);
            let abs_delta = delta_i64.unsigned_abs() as u32;

            if entering_sync {
                // Estimate prior baseline delay for solo/default endpoint (~local hw if available).
                let baseline_us = endpoints
                    .iter()
                    .filter(|e| e.is_active_member() && e.is_local)
                    .map(|e| e.hw_latency_us)
                    .min()
                    .unwrap_or(0);
                let step_delta = (new_delay as i64) - (baseline_us as i64);
                self.enter_transition(step_delta as i32, now_mono_us);
            } else if self.mode == SyncPlayoutMode::SyncPlayoutLocked {
                let drift_from_locked = new_delay.abs_diff(self.last_locked_delay_us);
                if drift_from_locked > LOCKED_RETRANSITION_DELTA_US {
                    let step_delta = (new_delay as i64) - (self.last_locked_delay_us as i64);
                    self.enter_transition(step_delta as i32, now_mono_us);
                }
            } else if abs_delta > LOCKED_RETRANSITION_DELTA_US {
                // Another significant delay change occurred while already transitioning.
                self.enter_transition(delta_i64 as i32, now_mono_us);
            }

            if self.mode == SyncPlayoutMode::SyncGroupTransitioning {
                if max_abs_phase_error_us <= SYNC_LOCK_ERROR_THRESHOLD_US {
                    let since = *self.within_lock_band_since_us.get_or_insert(now_mono_us);
                    if now_mono_us.saturating_sub(since) >= SYNC_LOCK_HOLD_US {
                        self.mode = SyncPlayoutMode::SyncPlayoutLocked;
                        self.last_locked_delay_us = new_delay;
                        self.active_strategy = TransitionStrategy::None;
                    }
                } else {
                    self.within_lock_band_since_us = None;
                }
            }
        }

        // Expire `SYNC_STEP_CROSSFADE` wire flag after 80 ms crossfade window elapses.
        let step_xf_active = self
            .step_crossfade_flag_until_us
            .is_some_and(|until| now_mono_us < until);
        if !step_xf_active {
            self.step_crossfade_flag_until_us = None;
        }

        let mut sync_flags = 0u8;
        if clock_synchronized {
            sync_flags |= SYNC_FLAG_SYNC_VALID;
        }
        if matches!(
            self.mode,
            SyncPlayoutMode::SyncGroupTransitioning | SyncPlayoutMode::SyncPlayoutLocked
        ) {
            sync_flags |= SYNC_FLAG_MODE_GROUP;
        }
        if step_xf_active {
            sync_flags |= SYNC_FLAG_STEP_CROSSFADE;
        }

        SyncFsmOutput {
            mode: self.mode,
            group_delay_us: new_delay,
            sync_epoch: self.sync_epoch,
            sync_flags,
            transition_strategy: self.active_strategy,
            active_endpoint_count: active_count,
            capped_over_limit: delay_upd.capped_over_limit,
        }
    }

    fn enter_transition(&mut self, delta_us: i32, now_mono_us: i64) {
        self.mode = SyncPlayoutMode::SyncGroupTransitioning;
        self.within_lock_band_since_us = None;
        if delta_us.unsigned_abs() > TRANSITION_CROSSFADE_THRESHOLD_US {
            self.sync_epoch = self.sync_epoch.wrapping_add(1).max(1);
            self.active_strategy = TransitionStrategy::Crossfade80ms {
                delta_us,
                sync_epoch: self.sync_epoch,
            };
            // Keep `SYNC_STEP_CROSSFADE` active for at least the 80 ms transition window.
            self.step_crossfade_flag_until_us = Some(now_mono_us.saturating_add(80_000));
        } else {
            self.active_strategy = TransitionStrategy::BoundedRamp { delta_us };
            self.step_crossfade_flag_until_us = None;
        }
    }
}

/// Zero-heap equal-power cosine crossfade processor (`cos(t * pi/2)` / `sin(t * pi/2)`).
///
/// Supports both:
/// - `80 ms` (`3840` frames @ 48 kHz) Sync Group transition crossfade (§5.3 Strategy B)
/// - `5 ms` (`240` frames @ 48 kHz) Zone C phase-snap crossfade (§5.5.2)
/// - Optional fade-out -> silence wait -> fade-in valley when buffer depth is insufficient.
#[derive(Clone, Copy, Debug)]
pub struct EqualPowerCrossfade {
    total_frames: usize,
    cursor_frame: usize,
    silence_wait_frames: usize,
    silence_cursor: usize,
    fade_in_mode: bool,
    active: bool,
}

impl Default for EqualPowerCrossfade {
    fn default() -> Self {
        Self::new()
    }
}

impl EqualPowerCrossfade {
    #[inline]
    pub const fn new() -> Self {
        Self {
            total_frames: 0,
            cursor_frame: 0,
            silence_wait_frames: 0,
            silence_cursor: 0,
            fade_in_mode: false,
            active: false,
        }
    }

    #[inline]
    pub const fn is_active(&self) -> bool {
        self.active
    }

    #[inline]
    pub const fn remaining_frames(&self) -> usize {
        if !self.active {
            0
        } else {
            self.total_frames.saturating_sub(self.cursor_frame)
                + self.silence_wait_frames.saturating_sub(self.silence_cursor)
        }
    }

    /// Starts a direct dual-pointer equal-power cosine crossfade over `total_frames`.
    #[inline]
    pub fn start(&mut self, total_frames: usize) {
        self.total_frames = total_frames.max(1);
        self.cursor_frame = 0;
        self.silence_wait_frames = 0;
        self.silence_cursor = 0;
        self.fade_in_mode = false;
        self.active = true;
    }

    /// Starts the standard 80 ms (`3840` frames) Sync Group step crossfade.
    #[inline]
    pub fn start_80ms(&mut self) {
        self.start(STEP_CROSSFADE_FRAMES_80MS);
    }

    /// Starts the standard 5 ms (`240` frames) Zone C phase-snap crossfade.
    #[inline]
    pub fn start_5ms(&mut self) {
        self.start(PHASE_SNAP_CROSSFADE_FRAMES_5MS);
    }

    /// Starts a valley crossfade (`fade_out_frames` -> `silence_wait_frames` -> `fade_out_frames` fade-in)
    /// for cases where buffer depth is insufficient to jump directly to the new target pointer.
    #[inline]
    pub fn start_with_silence_valley(&mut self, fade_frames: usize, silence_wait_frames: usize) {
        self.total_frames = fade_frames.max(1);
        self.cursor_frame = 0;
        self.silence_wait_frames = silence_wait_frames;
        self.silence_cursor = 0;
        self.fade_in_mode = false;
        self.active = true;
    }

    /// Computes equal-power `(w_old, w_new)` gains for frame index `i` of `n`.
    /// Strictly satisfies `w_old^2 + w_new^2 == 1.0`.
    #[inline]
    pub fn weights_for_frame(i: usize, total_frames: usize) -> (f32, f32) {
        let n = total_frames.max(1);
        let t = (i.min(n) as f64) / (n as f64);
        let theta = t * FRAC_PI_2;
        (theta.cos() as f32, theta.sin() as f32)
    }

    /// Blends interleaved `old_buf` and `new_buf` into `out_buf` (zero heap).
    /// Returns the number of frames processed while crossfade was active.
    pub fn process_interleaved(
        &mut self,
        old_buf: &[f32],
        new_buf: &[f32],
        out_buf: &mut [f32],
        channels: usize,
    ) -> usize {
        let ch = channels.max(1);
        let frames = (old_buf.len() / ch)
            .min(new_buf.len() / ch)
            .min(out_buf.len() / ch);
        if !self.active {
            let n = frames * ch;
            out_buf[..n].copy_from_slice(&new_buf[..n]);
            return 0;
        }

        let mut active_processed = 0usize;
        for f in 0..frames {
            if !self.active {
                for c in 0..ch {
                    out_buf[f * ch + c] = flush_denormal(new_buf[f * ch + c]);
                }
                continue;
            }
            active_processed += 1;

            if self.silence_wait_frames > 0 {
                // Valley mode: fade-out -> silence wait -> fade-in.
                if !self.fade_in_mode && self.cursor_frame < self.total_frames {
                    let (w_old, _) = Self::weights_for_frame(self.cursor_frame, self.total_frames);
                    for c in 0..ch {
                        out_buf[f * ch + c] = flush_denormal(old_buf[f * ch + c] * w_old);
                    }
                    self.cursor_frame += 1;
                } else if self.silence_cursor < self.silence_wait_frames {
                    for c in 0..ch {
                        out_buf[f * ch + c] = 0.0;
                    }
                    self.silence_cursor += 1;
                    if self.silence_cursor == self.silence_wait_frames {
                        self.fade_in_mode = true;
                        self.cursor_frame = 0;
                    }
                } else {
                    let (_, w_new) = Self::weights_for_frame(self.cursor_frame, self.total_frames);
                    for c in 0..ch {
                        out_buf[f * ch + c] = flush_denormal(new_buf[f * ch + c] * w_new);
                    }
                    self.cursor_frame += 1;
                    if self.cursor_frame >= self.total_frames {
                        self.active = false;
                    }
                }
            } else {
                // Standard dual-pointer equal-power cosine crossfade.
                let (w_old, w_new) = Self::weights_for_frame(self.cursor_frame, self.total_frames);
                for c in 0..ch {
                    let y = old_buf[f * ch + c] * w_old + new_buf[f * ch + c] * w_new;
                    out_buf[f * ch + c] = flush_denormal(y);
                }
                self.cursor_frame += 1;
                if self.cursor_frame >= self.total_frames {
                    self.active = false;
                }
            }
        }
        active_processed
    }
}
