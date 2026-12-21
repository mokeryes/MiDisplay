//! Three-zone anti-drift `PiAsrcV2` asynchronous sample rate converter (RUST_CORE_SPEC §5.5).
//!
//! Features:
//! - Exact three-zone control law (`ZoneA` fine PI, `ZoneB` zero-overshoot braking fast-catch,
//!   `ZoneCPhaseSnap` 5 ms = 240-frame equal-power cosine crossfade reset)
//! - `f64` phase accumulator for drift-free 7x24h operation
//! - Default 4-point Cubic Hermite interpolation (`1.5`-sample group delay)
//! - Optional 16-phase 8-tap Blackman-Harris windowed Sinc kernel (`512 B` `.rodata`, zero heap)
//! - Zero heap allocations, zero locks, FTZ denormal protection

#![forbid(unsafe_code)]

use crate::codec::flush_denormal;
use crate::sync_fsm::{EqualPowerCrossfade, PHASE_SNAP_CROSSFADE_FRAMES_5MS};

/// Interpolation kernel selector for [`PiAsrcV2Resampler`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum AsrcInterpolationMode {
    /// 4-point Cubic Hermite (default low-latency mode: `1.5`-sample group delay, `0 B` LUT).
    #[default]
    CubicHermite4,
    /// 16-phase 8-tap Blackman-Harris windowed Sinc (hi-fi mode: `4.0`-sample group delay, `512 B` `.rodata`).
    BlackmanHarrisSinc8,
}

/// Active control zone of [`PiAsrcV2Controller`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AsrcZone {
    ZoneA,
    ZoneB,
    ZoneCPhaseSnap,
}

/// Control decision produced on each audio callback tick.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum AsrcControlAction {
    /// Continue smooth resampling at `ratio` (`1.0 ± 0.0035`).
    Resample { ratio: f64, zone: AsrcZone },
    /// Trigger Zone C: re-anchor read cursor by `target_shift_frames` and execute a
    /// 5 ms (`240` frames) equal-power cosine crossfade.
    TriggerPhaseSnapCrossfade { target_shift_frames: i32 },
}

/// Deterministic zero-heap three-zone PI controller (RUST_CORE_SPEC §5.5.2).
#[derive(Clone, Copy, Debug)]
pub struct PiAsrcV2Controller {
    pub ema_err_ms: f64,
    pub integral: f64,
    pub current_ratio: f64,
    pub active_zone: AsrcZone,
    pub ema_initialized: bool,
    /// Optional micro-drift deadband in Zone A (`0.0` = disabled by default; e.g. `0.3` for `±0.3 ms`).
    pub deadband_ms: f64,
}

impl Default for PiAsrcV2Controller {
    fn default() -> Self {
        Self::new()
    }
}

impl PiAsrcV2Controller {
    pub const ZONE_A_EXIT_MS: f64 = 3.0;
    pub const ZONE_A_ENTER_MS: f64 = 2.6; // 0.4 ms hysteresis against boundary chatter
    pub const ZONE_C_SNAP_MS: f64 = 25.0;

    pub const ZONE_A_EMA_TAU_SEC: f64 = 0.4;
    pub const ZONE_B_EMA_TAU_SEC: f64 = 0.1;

    pub const ZONE_A_KP: f64 = 4.0e-5;
    pub const ZONE_A_KI: f64 = 8.0e-7;
    pub const ZONE_A_MAX_DEV: f64 = 500.0e-6; // ±500 ppm
    pub const ZONE_A_SLEW_PER_SEC: f64 = 100.0e-6; // 100 ppm/s

    pub const ZONE_B_KP_FAST: f64 = 1.8e-4;
    pub const ZONE_B_FF_BIAS: f64 = 1500.0e-6; // 1500 ppm feedforward
    pub const ZONE_B_MAX_DEV: f64 = 3500.0e-6; // ±3500 ppm
    pub const ZONE_B_SLEW_PER_SEC: f64 = 1200.0e-6; // 1200 ppm/s

    #[inline]
    pub const fn new() -> Self {
        Self {
            ema_err_ms: 0.0,
            integral: 0.0,
            current_ratio: 1.0,
            active_zone: AsrcZone::ZoneA,
            ema_initialized: false,
            deadband_ms: 0.0,
        }
    }

    /// Configures an optional Zone A deadband (e.g. `0.3` ms) for zero-drift micro-suppression.
    #[inline]
    pub const fn with_deadband_ms(mut self, deadband_ms: f64) -> Self {
        self.deadband_ms = if deadband_ms > 0.0 { deadband_ms } else { 0.0 };
        self
    }

    /// Resets integrator, EMA state, and resampling ratio to `1.0`.
    #[inline]
    pub fn reset(&mut self) {
        self.ema_err_ms = 0.0;
        self.integral = 0.0;
        self.current_ratio = 1.0;
        self.active_zone = AsrcZone::ZoneA;
        self.ema_initialized = false;
    }

    /// Evaluates one control step for instantaneous phase error `instant_err_ms` (`> 0` = lagging, speed up).
    #[inline]
    pub fn step_control(
        &mut self,
        instant_err_ms: f64,
        dt_sec: f64,
        freeze_integrator: bool,
        sample_rate_hz: f64,
    ) -> AsrcControlAction {
        let dt = dt_sec.max(1e-4);

        // Zone C hard phase-snap uses unsmoothed instantaneous error for single-callback response.
        if instant_err_ms.abs() > Self::ZONE_C_SNAP_MS && !freeze_integrator {
            self.ema_err_ms = 0.0;
            self.integral = 0.0;
            self.current_ratio = 1.0;
            self.active_zone = AsrcZone::ZoneA;
            self.ema_initialized = false;
            let shift = (instant_err_ms * 1e-3 * sample_rate_hz).round() as i32;
            return AsrcControlAction::TriggerPhaseSnapCrossfade {
                target_shift_frames: shift,
            };
        }

        // Zone A uses 0.4 s EMA for low phase noise; Zone B uses 0.1 s EMA for fast tracking.
        let tau = if self.active_zone == AsrcZone::ZoneA {
            Self::ZONE_A_EMA_TAU_SEC
        } else {
            Self::ZONE_B_EMA_TAU_SEC
        };
        if !self.ema_initialized {
            self.ema_err_ms = instant_err_ms;
            self.ema_initialized = true;
        } else {
            let alpha = 1.0 - (-dt / tau).exp();
            self.ema_err_ms += alpha * (instant_err_ms - self.ema_err_ms);
        }

        if freeze_integrator {
            return AsrcControlAction::Resample {
                ratio: self.current_ratio,
                zone: self.active_zone,
            };
        }

        let abs_e = self.ema_err_ms.abs();
        self.active_zone = match self.active_zone {
            AsrcZone::ZoneA if abs_e > Self::ZONE_A_EXIT_MS => AsrcZone::ZoneB,
            AsrcZone::ZoneB if abs_e < Self::ZONE_A_ENTER_MS => AsrcZone::ZoneA,
            other => other,
        };

        let (target_delta, max_dev, slew_per_sec) = match self.active_zone {
            AsrcZone::ZoneA => {
                let max_i = Self::ZONE_A_MAX_DEV / Self::ZONE_A_KI;
                let effective_err = if self.deadband_ms > 0.0 && abs_e <= self.deadband_ms {
                    0.0
                } else {
                    self.ema_err_ms
                };
                if effective_err != 0.0 {
                    self.integral =
                        (self.integral + effective_err * (dt * 5.0)).clamp(-max_i, max_i);
                }
                let u = (Self::ZONE_A_KP * effective_err + Self::ZONE_A_KI * self.integral)
                    .clamp(-Self::ZONE_A_MAX_DEV, Self::ZONE_A_MAX_DEV);
                (u, Self::ZONE_A_MAX_DEV, Self::ZONE_A_SLEW_PER_SEC)
            }
            AsrcZone::ZoneB | AsrcZone::ZoneCPhaseSnap => {
                // Zero-overshoot braking envelope converging seamlessly to (2.6 ms, 500 ppm).
                let rem_e = (abs_e - Self::ZONE_A_ENTER_MS).max(0.0);
                let brake_delta =
                    Self::ZONE_A_MAX_DEV + (2.0 * (Self::ZONE_B_SLEW_PER_SEC * 1e3) * rem_e).sqrt() * 1e-3;
                let mag = (Self::ZONE_B_KP_FAST * abs_e + Self::ZONE_B_FF_BIAS)
                    .min(Self::ZONE_B_MAX_DEV)
                    .min(brake_delta);
                (
                    mag.copysign(self.ema_err_ms),
                    Self::ZONE_B_MAX_DEV,
                    Self::ZONE_B_SLEW_PER_SEC,
                )
            }
        };

        let target_ratio = 1.0 + target_delta;
        let max_step = slew_per_sec * dt;
        let step = (target_ratio - self.current_ratio).clamp(-max_step, max_step);
        self.current_ratio = (self.current_ratio + step).clamp(1.0 - max_dev, 1.0 + max_dev);

        AsrcControlAction::Resample {
            ratio: self.current_ratio,
            zone: self.active_zone,
        }
    }
}

/// 16-phase 8-tap Blackman-Harris windowed Sinc table (`512 B` in `.rodata`, DC-normalized).
#[allow(clippy::excessive_precision)]
pub const SINC8_BLACKMAN_HARRIS_16P: [[f32; 8]; 16] = [
    [0.001_047_02, -0.010_695_59, 0.034_645_54, 0.950_006_05, 0.034_645_54, -0.010_695_59, 0.001_047_02, 0.0],
    [0.000_518_39, -0.003_848_30, -0.005_853_06, 0.943_191_97, 0.083_208_47, -0.018_958_75, 0.001_746_82, -0.000_005_55],
    [0.000_143_42, 0.001_549_54, -0.038_241_45, 0.922_957_26, 0.139_482_84, -0.028_503_08, 0.002_625_27, -0.000_013_80],
    [-0.000_101_32, 0.005_547_56, -0.062_753_19, 0.889_943_59, 0.202_795_84, -0.039_078_30, 0.003_675_48, -0.000_029_66],
    [-0.000_241_82, 0.008_259_66, -0.079_864_88, 0.845_183_56, 0.272_154_26, -0.050_307_83, 0.004_871_71, -0.000_054_65],
    [-0.000_303_84, 0.009_844_84, -0.090_251_55, 0.790_059_04, 0.346_259_73, -0.061_683_96, 0.006_165_24, -0.000_089_51],
    [-0.000_310_97, 0.010_489_03, -0.094_737_44, 0.726_242_37, 0.423_539_42, -0.072_569_84, 0.007_481_06, -0.000_133_64],
    [-0.000_283_38, 0.010_388_84, -0.094_245_05, 0.655_626_01, 0.502_191_55, -0.082_209_30, 0.008_715_88, -0.000_184_55],
    [-0.000_237_23, 0.009_737_87, -0.089_745_01, 0.580_244_37, 0.580_244_37, -0.089_745_01, 0.009_737_87, -0.000_237_23],
    [-0.000_184_55, 0.008_715_88, -0.082_209_30, 0.502_191_55, 0.655_626_01, -0.094_245_05, 0.010_388_84, -0.000_283_38],
    [-0.000_133_64, 0.007_481_06, -0.072_569_84, 0.423_539_42, 0.726_242_37, -0.094_737_44, 0.010_489_03, -0.000_310_97],
    [-0.000_089_51, 0.006_165_24, -0.061_683_96, 0.346_259_73, 0.790_059_04, -0.090_251_55, 0.009_844_84, -0.000_303_84],
    [-0.000_054_65, 0.004_871_71, -0.050_307_83, 0.272_154_26, 0.845_183_56, -0.079_864_88, 0.008_259_66, -0.000_241_82],
    [-0.000_029_66, 0.003_675_48, -0.039_078_30, 0.202_795_84, 0.889_943_59, -0.062_753_19, 0.005_547_56, -0.000_101_32],
    [-0.000_013_80, 0.002_625_27, -0.028_503_08, 0.139_482_84, 0.922_957_26, -0.038_241_45, 0.001_549_54, 0.000_143_42],
    [-0.000_005_55, 0.001_746_82, -0.018_958_75, 0.083_208_47, 0.943_191_97, -0.005_853_06, -0.003_848_30, 0.000_518_39],
];

const _: () = assert!(core::mem::size_of::<[[f32; 8]; 16]>() == 512);

/// 4-point Cubic Hermite interpolation for `ym1, y0, y1, y2` at `mu in [0.0, 1.0)`.
#[inline]
pub fn cubic_hermite_4(ym1: f32, y0: f32, y1: f32, y2: f32, mu: f32) -> f32 {
    let c0 = y0;
    let c1 = 0.5 * (y1 - ym1);
    let c2 = ym1 - 2.5 * y0 + 2.0 * y1 - 0.5 * y2;
    let c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
    flush_denormal(((c3 * mu + c2) * mu + c1) * mu + c0)
}

/// 16-phase 8-tap Blackman-Harris windowed Sinc interpolation with linear inter-phase blending.
/// `window` holds 8 consecutive samples `[x[-3], x[-2], x[-1], x[0], x[1], x[2], x[3], x[4]]`.
#[inline]
pub fn sinc8_blackman_harris(window: &[f32; 8], mu: f64) -> f32 {
    let clamped = mu.clamp(0.0, 1.0 - 1e-12);
    let scaled = clamped * 16.0;
    let phase0 = (scaled.floor() as usize).min(15);
    let frac = (scaled - (phase0 as f64)) as f32;

    let coeffs0 = &SINC8_BLACKMAN_HARRIS_16P[phase0];
    let mut sum0 = 0.0f32;
    let mut sum1 = 0.0f32;

    if phase0 < 15 {
        let coeffs1 = &SINC8_BLACKMAN_HARRIS_16P[phase0 + 1];
        for k in 0..8 {
            sum0 += window[k] * coeffs0[k];
            sum1 += window[k] * coeffs1[k];
        }
    } else {
        // Phase 16/16 is the exact mirror of phase 0/16.
        let coeffs0_mirror = &SINC8_BLACKMAN_HARRIS_16P[0];
        for k in 0..8 {
            sum0 += window[k] * coeffs0[k];
            sum1 += window[k] * coeffs0_mirror[7 - k];
        }
    }

    flush_denormal(sum0 + frac * (sum1 - sum0))
}

/// Zero-heap, RT-safe streaming `PiAsrcV2Resampler` with `f64` phase accumulator
/// and built-in 5 ms (`240` frames) Zone C phase-snap crossfade tail.
pub struct PiAsrcV2Resampler {
    channels: usize,
    sample_rate_hz: f64,
    mode: AsrcInterpolationMode,
    controller: PiAsrcV2Controller,
    /// Fixed 8-frame sliding history window (`hist[0..8]` holds chronological frames,
    /// with `hist[3]` corresponding to integer phase `0`, `hist[4]` to `+1`).
    hist: [[f32; 2]; 8],
    hist_filled: usize,
    /// `f64` fractional sample phase in `[0.0, 1.0)`.
    frac_phase: f64,
    /// Snapshot of pre-snap tail samples for click-free 5 ms (`240` frames) Zone C crossfade.
    snap_old_tail: [[f32; 2]; PHASE_SNAP_CROSSFADE_FRAMES_5MS],
    snap_tail_len: usize,
    snap_tail_cursor: usize,
    snap_crossfade: EqualPowerCrossfade,
}

impl PiAsrcV2Resampler {
    /// Constructs a new resampler (`channels` = `1` or `2`, default `CubicHermite4`).
    pub fn new(channels: usize, sample_rate_hz: u32, mode: AsrcInterpolationMode) -> Self {
        let ch = channels.clamp(1, 2);
        Self {
            channels: ch,
            sample_rate_hz: sample_rate_hz.max(8_000) as f64,
            mode,
            controller: PiAsrcV2Controller::new(),
            hist: [[0.0; 2]; 8],
            hist_filled: 0,
            frac_phase: 0.0,
            snap_old_tail: [[0.0; 2]; PHASE_SNAP_CROSSFADE_FRAMES_5MS],
            snap_tail_len: 0,
            snap_tail_cursor: 0,
            snap_crossfade: EqualPowerCrossfade::new(),
        }
    }

    #[inline]
    pub fn controller(&self) -> &PiAsrcV2Controller {
        &self.controller
    }

    #[inline]
    pub fn controller_mut(&mut self) -> &mut PiAsrcV2Controller {
        &mut self.controller
    }

    #[inline]
    pub fn interpolation_mode(&self) -> AsrcInterpolationMode {
        self.mode
    }

    #[inline]
    pub fn set_interpolation_mode(&mut self, mode: AsrcInterpolationMode) {
        self.mode = mode;
    }

    #[inline]
    pub fn group_delay_frames(&self) -> f64 {
        match self.mode {
            AsrcInterpolationMode::CubicHermite4 => 1.5,
            AsrcInterpolationMode::BlackmanHarrisSinc8 => 4.0,
        }
    }

    #[inline]
    pub fn is_phase_snap_crossfading(&self) -> bool {
        self.snap_crossfade.is_active()
    }

    #[inline]
    pub fn reset(&mut self) {
        self.controller.reset();
        self.hist = [[0.0; 2]; 8];
        self.hist_filled = 0;
        self.frac_phase = 0.0;
        self.snap_tail_len = 0;
        self.snap_tail_cursor = 0;
        self.snap_crossfade = EqualPowerCrossfade::new();
    }

    /// Steps the internal three-zone PI controller.
    #[inline]
    pub fn step_control(
        &mut self,
        instant_err_ms: f64,
        dt_sec: f64,
        freeze_integrator: bool,
    ) -> AsrcControlAction {
        self.controller
            .step_control(instant_err_ms, dt_sec, freeze_integrator, self.sample_rate_hz)
    }

    /// Begins a 5 ms (`240`-frame) equal-power cosine phase-snap crossfade using `old_tail_interleaved`
    /// (up to 240 frames continuing from the old phase) and re-seeds the interpolation window from
    /// the new stream phase so the transition is click-free.
    pub fn begin_phase_snap_crossfade(&mut self, old_tail_interleaved: &[f32]) {
        let ch = self.channels;
        let available = (old_tail_interleaved.len() / ch).min(PHASE_SNAP_CROSSFADE_FRAMES_5MS);
        let fade_len = available.max(1);
        for f in 0..available {
            self.snap_old_tail[f][0] = flush_denormal(old_tail_interleaved[f * ch]);
            self.snap_old_tail[f][1] = if ch == 2 {
                flush_denormal(old_tail_interleaved[f * ch + 1])
            } else {
                0.0
            };
        }
        // If fewer than `fade_len` old frames were supplied, decay smoothly from last sample.
        let last = if available > 0 {
            self.snap_old_tail[available - 1]
        } else {
            self.hist[3]
        };
        for f in available..fade_len {
            self.snap_old_tail[f] = last;
        }
        self.snap_tail_len = fade_len;
        self.snap_tail_cursor = 0;
        self.snap_crossfade.start(fade_len);
        self.frac_phase = 0.0;
        self.hist_filled = 0;
        self.hist = [[0.0; 2]; 8];
    }

    /// Pushes one input frame into the 8-frame sliding history window.
    #[inline]
    fn push_history_frame(&mut self, l: f32, r: f32) {
        for i in 0..7 {
            self.hist[i] = self.hist[i + 1];
        }
        self.hist[7] = [flush_denormal(l), flush_denormal(r)];
        if self.hist_filled < 8 {
            self.hist_filled += 1;
        }
    }

    /// Evaluates the selected interpolation kernel at `self.frac_phase` for channel `c`.
    #[inline]
    fn interpolate_channel(&self, c: usize) -> f32 {
        match self.mode {
            AsrcInterpolationMode::CubicHermite4 => cubic_hermite_4(
                self.hist[2][c],
                self.hist[3][c],
                self.hist[4][c],
                self.hist[5][c],
                self.frac_phase as f32,
            ),
            AsrcInterpolationMode::BlackmanHarrisSinc8 => {
                let win = [
                    self.hist[0][c],
                    self.hist[1][c],
                    self.hist[2][c],
                    self.hist[3][c],
                    self.hist[4][c],
                    self.hist[5][c],
                    self.hist[6][c],
                    self.hist[7][c],
                ];
                sinc8_blackman_harris(&win, self.frac_phase)
            }
        }
    }

    /// Resamples interleaved frames pulled via `next_input_frame` into `out_interleaved` at `ratio`.
    ///
    /// - `next_input_frame`: closure returning `Some([l, r])` for the next input frame, or `None` on underrun.
    /// - Returns `(output_frames_written, input_frames_consumed, underrun_occurred)`.
    ///
    /// Zero heap allocations, zero locks, deterministic `f64` phase progression.
    pub fn process_pull<F>(
        &mut self,
        out_interleaved: &mut [f32],
        ratio: f64,
        mut next_input_frame: F,
    ) -> (usize, usize, bool)
    where
        F: FnMut() -> Option<[f32; 2]>,
    {
        let ch = self.channels;
        let out_frames = out_interleaved.len() / ch;
        let safe_ratio = ratio.clamp(0.5, 2.0);
        let mut consumed = 0usize;
        let mut underrun = false;

        // Prime sliding history window so taps `[0..8]` are valid before first output.
        while self.hist_filled < 8 {
            if let Some(frame) = next_input_frame() {
                // On the very first frame after reset, seed history to avoid an artificial step.
                if self.hist_filled == 0 {
                    for slot in &mut self.hist {
                        *slot = [flush_denormal(frame[0]), flush_denormal(frame[1])];
                    }
                    self.hist_filled = 5; // keep 3 future slots to fill naturally
                } else {
                    self.push_history_frame(frame[0], frame[1]);
                }
                consumed += 1;
            } else {
                underrun = true;
                break;
            }
        }

        let mut written = 0usize;
        for f in 0..out_frames {
            if self.hist_filled < 8 {
                // Underrun before priming completed: smooth exponential decay of last valid sample.
                let decay = 0.95f32;
                self.hist[3][0] = flush_denormal(self.hist[3][0] * decay);
                self.hist[3][1] = flush_denormal(self.hist[3][1] * decay);
                out_interleaved[f * ch] = self.hist[3][0];
                if ch == 2 {
                    out_interleaved[f * ch + 1] = self.hist[3][1];
                }
                written += 1;
                underrun = true;
                continue;
            }

            let mut out_l = self.interpolate_channel(0);
            let mut out_r = if ch == 2 {
                self.interpolate_channel(1)
            } else {
                0.0
            };

            // Apply active 5 ms Zone C equal-power cosine crossfade if in progress.
            if self.snap_crossfade.is_active() {
                let idx = self.snap_tail_cursor.min(self.snap_tail_len.saturating_sub(1));
                let old = self.snap_old_tail[idx];
                let mut old_pair = [old[0], old[1]];
                let mut new_pair = [out_l, out_r];
                let mut blended = [0.0f32; 2];
                self.snap_crossfade.process_interleaved(
                    &old_pair[..ch],
                    &new_pair[..ch],
                    &mut blended[..ch],
                    ch,
                );
                let _ = (&mut old_pair, &mut new_pair);
                out_l = blended[0];
                out_r = blended[1];
                self.snap_tail_cursor = self.snap_tail_cursor.saturating_add(1);
            }

            out_interleaved[f * ch] = flush_denormal(out_l);
            if ch == 2 {
                out_interleaved[f * ch + 1] = flush_denormal(out_r);
            }
            written += 1;

            self.frac_phase += safe_ratio;
            let advance = self.frac_phase.floor() as usize;
            self.frac_phase -= advance as f64;

            for _ in 0..advance {
                if let Some(frame) = next_input_frame() {
                    self.push_history_frame(frame[0], frame[1]);
                    consumed += 1;
                } else {
                    underrun = true;
                    // Gently decay rather than hard-zeroing to prevent click on momentary underrun.
                    let last = self.hist[7];
                    self.push_history_frame(last[0] * 0.95, last[1] * 0.95);
                }
            }
        }

        (written, consumed, underrun)
    }
}
