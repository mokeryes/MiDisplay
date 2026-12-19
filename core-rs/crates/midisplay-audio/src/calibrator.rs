//! 20 ms Log-Chirp acoustic delay auto-calibrator using pure-Rust Radix-2 FFT,
//! passband-gated GCC-PHAT, and 3-point parabolic sub-sample peak interpolation
//! (RUST_CORE_SPEC §5.4.2).
//!
//! Runs on a non-RT background thread; zero external crate dependencies.

#![forbid(unsafe_code)]

use crate::codec::SAMPLE_RATE_HZ;
use core::f64::consts::PI;

/// Default Log-Chirp duration (`20 ms` = `960` samples @ 48 kHz).
pub const DEFAULT_CHIRP_DURATION_MS: f64 = 20.0;
/// Default Log-Chirp sweep start frequency (`1 kHz`).
pub const DEFAULT_CHIRP_START_HZ: f64 = 1_000.0;
/// Default Log-Chirp sweep end frequency (`8 kHz`).
pub const DEFAULT_CHIRP_END_HZ: f64 = 8_000.0;
/// Default Log-Chirp peak amplitude (`-12 dBFS`).
pub const DEFAULT_CHIRP_AMPLITUDE_DBFS: f64 = -12.0;
/// Default Hann edge taper duration (`2 ms` at each end).
pub const DEFAULT_CHIRP_HANN_EDGE_MS: f64 = 2.0;
/// Default silence spacing between reference and target chirps (`500 ms`).
pub const DEFAULT_INTER_CHIRP_GAP_MS: f64 = 500.0;
/// Minimum GCC-PHAT main-to-secondary peak SNR required to accept calibration (`8 dB`).
pub const DEFAULT_MIN_CALIBRATION_SNR_DB: f64 = 8.0;

/// Clamped persisted `user_acoustic_offset_ms` bounds (`[-250.0, +250.0] ms`).
pub const MIN_USER_ACOUSTIC_OFFSET_MS: f64 = -250.0;
pub const MAX_USER_ACOUSTIC_OFFSET_MS: f64 = 250.0;

/// Configuration for [`AcousticCalibrator`] Log-Chirp generation and GCC-PHAT detection.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct LogChirpConfig {
    pub sample_rate_hz: u32,
    pub duration_ms: f64,
    pub start_hz: f64,
    pub end_hz: f64,
    pub amplitude_dbfs: f64,
    pub hann_edge_ms: f64,
    pub inter_chirp_gap_ms: f64,
    pub min_snr_db: f64,
}

impl Default for LogChirpConfig {
    fn default() -> Self {
        Self {
            sample_rate_hz: SAMPLE_RATE_HZ,
            duration_ms: DEFAULT_CHIRP_DURATION_MS,
            start_hz: DEFAULT_CHIRP_START_HZ,
            end_hz: DEFAULT_CHIRP_END_HZ,
            amplitude_dbfs: DEFAULT_CHIRP_AMPLITUDE_DBFS,
            hann_edge_ms: DEFAULT_CHIRP_HANN_EDGE_MS,
            inter_chirp_gap_ms: DEFAULT_INTER_CHIRP_GAP_MS,
            min_snr_db: DEFAULT_MIN_CALIBRATION_SNR_DB,
        }
    }
}

/// Errors emitted by [`AcousticCalibrator`].
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum CalibrationError {
    EmptySignal,
    RecordingTooShort { recorded: usize, reference: usize },
    LowSnr { measured_snr_db: f64, required_snr_db: f64 },
}

/// Result of a single GCC-PHAT delay measurement.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct CalibrationMeasurement {
    /// Sub-sample estimated delay in samples.
    pub delay_samples: f64,
    /// Sub-sample estimated delay in milliseconds.
    pub delay_ms: f64,
    /// Main-to-secondary correlation peak ratio in dB.
    pub snr_db: f64,
    /// Peak correlation magnitude (normalized units).
    pub peak_value: f64,
}

/// Result of a complete two-chirp (reference vs target speaker) calibration pass.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct RelativeCalibrationResult {
    /// Clamped new `user_acoustic_offset_ms` in `[-250.0, +250.0]`.
    pub user_acoustic_offset_ms: f64,
    /// Unclamped raw estimated residual offset in milliseconds.
    pub raw_offset_ms: f64,
    pub ref_measurement: CalibrationMeasurement,
    pub target_measurement: CalibrationMeasurement,
}

/// Generates a 20 ms 1–8 kHz logarithmic sweep (`-12 dBFS`) with 2 ms Hann window edges.
pub fn generate_log_chirp(cfg: &LogChirpConfig) -> Vec<f32> {
    let fs = cfg.sample_rate_hz.max(8_000) as f64;
    let total_samples = ((cfg.duration_ms * 1e-3) * fs).round().max(1.0) as usize;
    let total_sec = (total_samples as f64) / fs;
    let edge_samples = ((cfg.hann_edge_ms * 1e-3) * fs)
        .round()
        .max(0.0) as usize;
    let edge_samples = edge_samples.min(total_samples / 2);

    let amp = 10.0_f64.powf(cfg.amplitude_dbfs / 20.0);
    let f0 = cfg.start_hz.max(20.0);
    let f1 = cfg.end_hz.max(f0 + 1.0);
    let ratio = f1 / f0;
    let ln_ratio = ratio.ln();
    let k_phase = 2.0 * PI * f0 * total_sec / ln_ratio;

    let mut out = Vec::with_capacity(total_samples);
    for n in 0..total_samples {
        let t = (n as f64) / fs;
        let phase = k_phase * (ratio.powf(t / total_sec) - 1.0);
        let mut win = 1.0;
        if edge_samples > 0 && n < edge_samples {
            win = 0.5 * (1.0 - (PI * (n as f64) / (edge_samples as f64)).cos());
        } else if edge_samples > 0 && n >= total_samples - edge_samples {
            let tail_idx = total_samples - 1 - n;
            win = 0.5 * (1.0 - (PI * (tail_idx as f64) / (edge_samples as f64)).cos());
        }
        out.push((amp * win * phase.sin()) as f32);
    }
    out
}

/// Pure-Rust in-place iterative Radix-2 Cooley-Tukey FFT (`buf.len()` must be a power of two).
pub fn radix2_fft_in_place(buf: &mut [(f64, f64)], inverse: bool) {
    let n = buf.len();
    debug_assert!(n.is_power_of_two(), "FFT length must be a power of two");
    if n <= 1 {
        return;
    }

    // Bit-reversal permutation.
    let mut j = 0usize;
    for i in 1..n {
        let mut bit = n >> 1;
        while (j & bit) != 0 {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if i < j {
            buf.swap(i, j);
        }
    }

    let sign = if inverse { 1.0 } else { -1.0 };
    let mut len = 2usize;
    while len <= n {
        let half = len >> 1;
        let ang = sign * 2.0 * PI / (len as f64);
        let wlen = (ang.cos(), ang.sin());
        let mut i = 0usize;
        while i < n {
            let mut w = (1.0f64, 0.0f64);
            for k in 0..half {
                let u = buf[i + k];
                let v = buf[i + k + half];
                let t_re = w.0 * v.0 - w.1 * v.1;
                let t_im = w.0 * v.1 + w.1 * v.0;
                buf[i + k] = (u.0 + t_re, u.1 + t_im);
                buf[i + k + half] = (u.0 - t_re, u.1 - t_im);

                let next_re = w.0 * wlen.0 - w.1 * wlen.1;
                let next_im = w.0 * wlen.1 + w.1 * wlen.0;
                w = (next_re, next_im);
            }
            i += len;
        }
        len <<= 1;
    }

    if inverse {
        let inv_n = 1.0 / (n as f64);
        for c in buf.iter_mut() {
            c.0 *= inv_n;
            c.1 *= inv_n;
        }
    }
}

/// Clamps an estimated acoustic offset to `[-250.0, +250.0]` ms.
#[inline]
pub fn clamp_user_acoustic_offset_ms(offset_ms: f64) -> f64 {
    offset_ms.clamp(MIN_USER_ACOUSTIC_OFFSET_MS, MAX_USER_ACOUSTIC_OFFSET_MS)
}

/// 20 ms Log-Chirp + GCC-PHAT acoustic delay calibrator.
#[derive(Clone, Debug)]
pub struct AcousticCalibrator {
    cfg: LogChirpConfig,
    reference_chirp: Vec<f32>,
}

impl Default for AcousticCalibrator {
    fn default() -> Self {
        Self::new(LogChirpConfig::default())
    }
}

impl AcousticCalibrator {
    pub fn new(cfg: LogChirpConfig) -> Self {
        let reference_chirp = generate_log_chirp(&cfg);
        Self {
            cfg,
            reference_chirp,
        }
    }

    #[inline]
    pub fn config(&self) -> LogChirpConfig {
        self.cfg
    }

    #[inline]
    pub fn reference_chirp(&self) -> &[f32] {
        &self.reference_chirp
    }

    /// Estimates the arrival delay of `reference_chirp` inside `recorded_mono` using
    /// passband-gated GCC-PHAT and 3-point parabolic sub-sample interpolation.
    pub fn measure_delay(&self, recorded_mono: &[f32]) -> Result<CalibrationMeasurement, CalibrationError> {
        self.measure_delay_with_template(recorded_mono, &self.reference_chirp)
    }

    /// Runs passband-gated GCC-PHAT against an arbitrary reference template.
    pub fn measure_delay_with_template(
        &self,
        recorded_mono: &[f32],
        reference: &[f32],
    ) -> Result<CalibrationMeasurement, CalibrationError> {
        if recorded_mono.is_empty() || reference.is_empty() {
            return Err(CalibrationError::EmptySignal);
        }
        if recorded_mono.len() < reference.len() {
            return Err(CalibrationError::RecordingTooShort {
                recorded: recorded_mono.len(),
                reference: reference.len(),
            });
        }

        let fft_len = (recorded_mono.len() + reference.len()).next_power_of_two();
        let mut x = vec![(0.0f64, 0.0f64); fft_len];
        let mut p = vec![(0.0f64, 0.0f64); fft_len];

        for (i, &s) in recorded_mono.iter().enumerate() {
            x[i] = (s as f64, 0.0);
        }
        for (i, &s) in reference.iter().enumerate() {
            p[i] = (s as f64, 0.0);
        }

        radix2_fft_in_place(&mut x, false);
        radix2_fft_in_place(&mut p, false);

        // Identify reference template passband energy so out-of-band noise bins are not amplified.
        let mut max_p_mag = 0.0f64;
        for &(re, im) in &p {
            let m = re.hypot(im);
            if m > max_p_mag {
                max_p_mag = m;
            }
        }
        if max_p_mag <= 1e-15 {
            return Err(CalibrationError::EmptySignal);
        }
        let passband_floor = max_p_mag * 0.02;

        // Cross-power spectrum with PHAT phase whitening inside the template passband.
        let mut cross = vec![(0.0f64, 0.0f64); fft_len];
        let eps = 1e-12;
        for k in 0..fft_len {
            let p_mag = p[k].0.hypot(p[k].1);
            if p_mag < passband_floor {
                continue;
            }
            // X[k] * conj(P[k])
            let re = x[k].0 * p[k].0 + x[k].1 * p[k].1;
            let im = x[k].1 * p[k].0 - x[k].0 * p[k].1;
            let mag = re.hypot(im);
            if mag > eps {
                let inv = 1.0 / (mag + eps);
                cross[k] = (re * inv, im * inv);
            }
        }

        radix2_fft_in_place(&mut cross, true);

        // Search valid causal non-negative lags `[0 ..= recorded.len() - reference.len()]`.
        let search_end = recorded_mono.len() - reference.len() + 1;
        let mut best_idx = 0usize;
        let mut best_abs = -1.0f64;
        for (tau, &(re, _)) in cross.iter().enumerate().take(search_end) {
            let a = re.abs();
            if a > best_abs {
                best_abs = a;
                best_idx = tau;
            }
        }

        // Secondary peak outside main-lobe guard window (`±16` samples = ±0.33 ms @ 48 kHz).
        const MAIN_LOBE_GUARD_SAMPLES: usize = 16;
        let mut second_abs = 0.0f64;
        for (tau, &(re, _)) in cross.iter().enumerate().take(search_end) {
            if tau.abs_diff(best_idx) <= MAIN_LOBE_GUARD_SAMPLES {
                continue;
            }
            let a = re.abs();
            if a > second_abs {
                second_abs = a;
            }
        }

        let snr_db = if best_abs <= 1e-15 {
            0.0
        } else {
            20.0 * (best_abs / second_abs.max(1e-15)).log10()
        };

        if snr_db < self.cfg.min_snr_db {
            return Err(CalibrationError::LowSnr {
                measured_snr_db: snr_db,
                required_snr_db: self.cfg.min_snr_db,
            });
        }

        // 3-point parabolic sub-sample peak interpolation using consistent peak polarity.
        let delta = if best_idx > 0 && best_idx + 1 < search_end {
            let sign = if cross[best_idx].0 >= 0.0 { 1.0 } else { -1.0 };
            let ym1 = cross[best_idx - 1].0 * sign;
            let y0 = cross[best_idx].0 * sign;
            let yp1 = cross[best_idx + 1].0 * sign;
            let denom = ym1 - 2.0 * y0 + yp1;
            if denom.abs() > 1e-15 {
                (0.5 * (ym1 - yp1) / denom).clamp(-0.5, 0.5)
            } else {
                0.0
            }
        } else {
            0.0
        };

        let delay_samples = (best_idx as f64) + delta;
        let delay_ms = delay_samples * 1_000.0 / (self.cfg.sample_rate_hz as f64);

        Ok(CalibrationMeasurement {
            delay_samples,
            delay_ms,
            snr_db,
            peak_value: best_abs,
        })
    }

    /// Computes updated `user_acoustic_offset_ms` for `target` speaker relative to `ref` speaker
    /// per RUST_CORE_SPEC §5.4.2:
    /// `L_cal_target_new = [(T_rx_target - T_tx_target) - (T_rx_ref - T_tx_ref)] - (L_hw_target - L_hw_ref) + L_cal_ref`.
    #[allow(clippy::too_many_arguments)]
    pub fn calibrate_relative_speaker(
        &self,
        ref_recording: &[f32],
        target_recording: &[f32],
        ref_tx_offset_ms: f64,
        target_tx_offset_ms: f64,
        ref_hw_latency_ms: f64,
        target_hw_latency_ms: f64,
        ref_cal_offset_ms: f64,
    ) -> Result<RelativeCalibrationResult, CalibrationError> {
        let ref_m = self.measure_delay(ref_recording)?;
        let target_m = self.measure_delay(target_recording)?;

        let ref_air_ms = ref_m.delay_ms - ref_tx_offset_ms;
        let target_air_ms = target_m.delay_ms - target_tx_offset_ms;
        let raw_offset_ms =
            (target_air_ms - ref_air_ms) - (target_hw_latency_ms - ref_hw_latency_ms) + ref_cal_offset_ms;

        Ok(RelativeCalibrationResult {
            user_acoustic_offset_ms: clamp_user_acoustic_offset_ms(raw_offset_ms),
            raw_offset_ms,
            ref_measurement: ref_m,
            target_measurement: target_m,
        })
    }
}
