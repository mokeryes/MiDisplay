//! Cold-start Weighted Least Squares (WLS) and steady-state 2-state Kalman
//! filter (`[theta, alpha]^T`) with Joseph-form covariance update, innovation
//! gating, convex-hull projection, and adaptive probe cadence scheduling
//! (RUST_CORE_SPEC §4.3).

use crate::hull::{HullBounds, ValidatedSample, MAX_ALPHA_PPM};

/// Minimum spike-filtered sample count required before exiting cold-start WLS.
pub const COLD_START_MIN_SAMPLES: usize = 8;
/// Minimum time span in microseconds required before fitting frequency skew `alpha` (2 s).
pub const COLD_START_MIN_SPAN_US: i64 = 2_000_000;
/// Process noise spectral density for offset `theta` (`µs² / s`).
pub const Q_THETA: f64 = 0.25;
/// Process noise spectral density for skew `alpha` (`ppm² / s`).
pub const Q_ALPHA: f64 = 4.0e-4;
/// Initial variance of skew estimate (`250² / 3 ppm²`).
pub const INITIAL_ALPHA_VAR: f64 = (MAX_ALPHA_PPM * MAX_ALPHA_PPM) / 3.0;
/// Normalized innovation squared gate (`y² > 9 S`, i.e., 3-sigma).
pub const INNOVATION_GATE_SIGMA_SQ: f64 = 9.0;
/// Consecutive innovation gate rejections triggering WLS reseed.
pub const MAX_CONSECUTIVE_REJECTS: u32 = 4;

/// Probe cadence intervals in microseconds.
pub const PROBE_INTERVAL_COLD_START_US: i64 = 100_000;
pub const PROBE_INTERVAL_HIGH_JITTER_US: i64 = 250_000;
pub const PROBE_INTERVAL_STEADY_FAST_US: i64 = 500_000;
pub const PROBE_INTERVAL_STEADY_IDLE_US: i64 = 1_000_000;
/// RFC 3550 jitter threshold (µs) above which probe cadence tightens to 250 ms.
pub const HIGH_JITTER_THRESHOLD_US: u32 = 1_500;

/// Operating mode of the offset/skew estimator.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EstimatorMode {
    ColdStartWls,
    SteadyKalman,
}

/// Result of feeding a single measurement into the steady-state Kalman update.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UpdateOutcome {
    /// Measurement accepted and state updated via Joseph-form covariance.
    Updated,
    /// Measurement rejected by innovation gate `y² > 9 S` (`consecutive_rejects < 4`).
    GatedOut,
    /// Fourth consecutive innovation gate rejection; caller should trim window and reseed via WLS.
    NeedReseed,
}

/// Measurement variance `R_k = rtt_k² / 12 + 1` in `µs²`.
#[inline]
pub fn measurement_variance(rtt_us: u32) -> f64 {
    let r = rtt_us as f64;
    (r * r) / 12.0 + 1.0
}

/// Fits Weighted Least Squares `theta(tau) = theta_0 + alpha * (tau - ref_tau_us)` on `q`.
///
/// Uses `anchor_theta_us` subtraction to avoid catastrophic cancellation on large offsets.
/// When `!allow_slope` (cold start `< 8` samples or `< 2 s` span), locks `alpha = 0`.
/// Returns `(anchor_theta_us, resid_at_ref_us, alpha_ppm)`.
pub fn fit_wls(q: &[ValidatedSample], ref_tau_us: i64, allow_slope: bool) -> (i64, f64, f64) {
    debug_assert!(!q.is_empty());
    let anchor_theta_us = q[q.len() - 1].theta_us;

    let mut sum_w = 0.0;
    let mut sum_wt = 0.0;
    let mut sum_wy = 0.0;

    for s in q {
        let w = 1.0 / measurement_variance(s.rtt_us);
        let t = (s.tau_us as f64 - ref_tau_us as f64) * 1.0e-6;
        let y = (s.theta_us as i128 - anchor_theta_us as i128) as f64;
        sum_w += w;
        sum_wt += w * t;
        sum_wy += w * y;
    }

    if sum_w <= 0.0 {
        return (anchor_theta_us, 0.0, 0.0);
    }

    let t_bar = sum_wt / sum_w;
    let y_bar = sum_wy / sum_w;

    let alpha_ppm = if allow_slope && q.len() >= COLD_START_MIN_SAMPLES {
        let mut s_tt = 0.0;
        let mut s_ty = 0.0;
        for s in q {
            let w = 1.0 / measurement_variance(s.rtt_us);
            let dt = (s.tau_us as f64 - ref_tau_us as f64) * 1.0e-6 - t_bar;
            let dy = (s.theta_us as i128 - anchor_theta_us as i128) as f64 - y_bar;
            s_tt += w * dt * dt;
            s_ty += w * dt * dy;
        }
        if s_tt > 1.0e-9 {
            (s_ty / s_tt).clamp(-MAX_ALPHA_PPM, MAX_ALPHA_PPM)
        } else {
            0.0
        }
    } else {
        0.0
    };

    let resid_at_ref_us = y_bar - alpha_ppm * t_bar;
    (anchor_theta_us, resid_at_ref_us, alpha_ppm)
}

/// Projects an `(anchor_us, resid_us)` offset into the convex hull `[theta_lo_us, theta_hi_us]`.
#[inline]
fn project_to_hull(anchor_us: i64, resid_us: f64, hull: &HullBounds) -> f64 {
    let lo_rel = hull.theta_lo_us - anchor_us as f64;
    let hi_rel = hull.theta_hi_us - anchor_us as f64;
    if lo_rel <= hi_rel {
        resid_us.clamp(lo_rel, hi_rel)
    } else {
        resid_us
    }
}

/// Selects the next probe interval according to estimator phase and link jitter.
///
/// - Cold start (`!steady`): `100 ms`
/// - High jitter / spike / recent innovation reject: `250 ms`
/// - Steady filling (`q_count < 16` or `uncertainty_us > 1_000`): `500 ms`
/// - Steady tight lock: `1_000 ms`
#[inline]
pub fn next_probe_interval_us(
    mode: EstimatorMode,
    q_count: usize,
    jitter_us: u32,
    uncertainty_us: u32,
    last_sample_was_spike: bool,
    consecutive_rejects: u32,
) -> i64 {
    if mode == EstimatorMode::ColdStartWls || q_count < COLD_START_MIN_SAMPLES {
        return PROBE_INTERVAL_COLD_START_US;
    }
    if jitter_us >= HIGH_JITTER_THRESHOLD_US || last_sample_was_spike || consecutive_rejects > 0 {
        return PROBE_INTERVAL_HIGH_JITTER_US;
    }
    if q_count < 16 || uncertainty_us > 1_000 {
        PROBE_INTERVAL_STEADY_FAST_US
    } else {
        PROBE_INTERVAL_STEADY_IDLE_US
    }
}

/// Two-state `[theta, alpha]^T` clock offset and frequency skew estimator.
#[derive(Clone, Debug)]
pub struct ClockEstimator {
    mode: EstimatorMode,
    initialized: bool,
    ref_tau_us: i64,
    theta_anchor_us: i64,
    theta_resid_us: f64,
    alpha_ppm: f64,
    /// Symmetric positive-definite 2x2 covariance matrix `P = [[p00, p01], [p01, p11]]`.
    p00: f64,
    p01: f64,
    p11: f64,
    consecutive_rejects: u32,
}

impl Default for ClockEstimator {
    fn default() -> Self {
        Self::new()
    }
}

impl ClockEstimator {
    /// Creates an uninitialized estimator in `ColdStartWls` mode.
    pub const fn new() -> Self {
        Self {
            mode: EstimatorMode::ColdStartWls,
            initialized: false,
            ref_tau_us: 0,
            theta_anchor_us: 0,
            theta_resid_us: 0.0,
            alpha_ppm: 0.0,
            p00: 0.0,
            p01: 0.0,
            p11: INITIAL_ALPHA_VAR,
            consecutive_rejects: 0,
        }
    }

    /// Resets the estimator back to uninitialized `ColdStartWls` state.
    pub fn reset(&mut self) {
        *self = Self::new();
    }

    #[inline]
    pub const fn mode(&self) -> EstimatorMode {
        self.mode
    }

    #[inline]
    pub const fn is_initialized(&self) -> bool {
        self.initialized
    }

    #[inline]
    pub const fn ref_tau_us(&self) -> i64 {
        self.ref_tau_us
    }

    #[inline]
    pub const fn consecutive_rejects(&self) -> u32 {
        self.consecutive_rejects
    }

    /// Estimated crystal frequency skew `alpha_hat` in ppm (`[-250, +250]`).
    #[inline]
    pub const fn alpha_ppm(&self) -> f64 {
        self.alpha_ppm
    }

    /// Returns the 2x2 symmetric covariance elements `(p00, p01, p11)`.
    #[inline]
    pub const fn covariance(&self) -> (f64, f64, f64) {
        (self.p00, self.p01, self.p11)
    }

    /// Predicts the offset `peer - local` at `tau_us` in microseconds.
    #[inline]
    pub fn predict_offset_us(&self, tau_us: i64) -> Option<f64> {
        if !self.initialized {
            return None;
        }
        let dt_s = (tau_us as f64 - self.ref_tau_us as f64) * 1.0e-6;
        Some(self.theta_anchor_us as f64 + self.theta_resid_us + self.alpha_ppm * dt_s)
    }

    /// Predicts the rounded integer offset `peer - local` at `tau_us` using `i128` anchor math.
    #[inline]
    pub fn predict_offset_rounded_us(&self, tau_us: i64) -> Option<i64> {
        if !self.initialized {
            return None;
        }
        let dt_s = (tau_us as f64 - self.ref_tau_us as f64) * 1.0e-6;
        let delta = (self.theta_resid_us + self.alpha_ppm * dt_s).round() as i128;
        Some((self.theta_anchor_us as i128 + delta).clamp(i64::MIN as i128, i64::MAX as i128) as i64)
    }

    /// Updates estimator via cold-start WLS on `q`.
    ///
    /// Keeps `alpha = 0` until `q.len() >= 8` and `hull.span_us >= 2_000_000 us`,
    /// then transitions into `SteadyKalman` initialized with `P0 = diag(rtt0²/4, 250²/3)`.
    pub fn update_cold_start(
        &mut self,
        q: &[ValidatedSample],
        hull: &HullBounds,
        now_tau_us: i64,
    ) {
        if q.is_empty() {
            return;
        }
        let can_transition =
            q.len() >= COLD_START_MIN_SAMPLES && hull.span_us >= COLD_START_MIN_SPAN_US;
        let (anchor_us, raw_resid, alpha_ppm) = fit_wls(q, now_tau_us, can_transition);
        let projected_resid = project_to_hull(anchor_us, raw_resid, hull);

        self.initialized = true;
        self.ref_tau_us = now_tau_us;
        self.theta_anchor_us = anchor_us;
        self.theta_resid_us = projected_resid;
        self.alpha_ppm = alpha_ppm.clamp(-MAX_ALPHA_PPM, MAX_ALPHA_PPM);
        self.consecutive_rejects = 0;

        if can_transition {
            let rtt0 = hull.rtt_min_us.max(1) as f64;
            self.p00 = (rtt0 * rtt0) * 0.25;
            self.p01 = 0.0;
            self.p11 = INITIAL_ALPHA_VAR;
            self.mode = EstimatorMode::SteadyKalman;
        } else {
            self.mode = EstimatorMode::ColdStartWls;
        }
    }

    /// Reseeds the estimator via WLS on the retained post-step samples in `q`.
    pub fn reseed_from_wls(&mut self, q: &[ValidatedSample], hull: &HullBounds, now_tau_us: i64) {
        self.mode = EstimatorMode::ColdStartWls;
        self.consecutive_rejects = 0;
        self.update_cold_start(q, hull, now_tau_us);
    }

    /// Performs one steady-state 2-state Kalman predict/gate/Joseph-update step.
    ///
    /// Projects `theta` back into the convex hull interval `[theta_lo_us, theta_hi_us]`
    /// and clamps `alpha` to `[-250, +250] ppm`.
    pub fn update_steady(&mut self, sample: ValidatedSample, hull: &HullBounds) -> UpdateOutcome {
        debug_assert_eq!(self.mode, EstimatorMode::SteadyKalman);
        let dt_s = ((sample.tau_us as f64 - self.ref_tau_us as f64) * 1.0e-6).max(0.0);

        // Re-center residual around the new sample's anchor to maintain full precision.
        let resid_prev = self.theta_resid_us
            + (self.theta_anchor_us as i128 - sample.theta_us as i128) as f64;
        let theta_pred_rel = resid_prev + self.alpha_ppm * dt_s;
        let alpha_pred = self.alpha_ppm;

        // Process noise Q(dt).
        let dt2 = dt_s * dt_s;
        let dt3 = dt2 * dt_s;
        let q00 = Q_THETA * dt_s + Q_ALPHA * dt3 / 3.0;
        let q01 = Q_ALPHA * dt2 * 0.5;
        let q11 = Q_ALPHA * dt_s;

        // Covariance prediction P^- = F P F^T + Q.
        let p00_pred = self.p00 + 2.0 * dt_s * self.p01 + dt2 * self.p11 + q00;
        let p01_pred = self.p01 + dt_s * self.p11 + q01;
        let p11_pred = self.p11 + q11;

        // Innovation y = theta_k - theta^- (in sample.theta_us-anchored frame, theta_k == 0).
        let y = -theta_pred_rel;
        let r_k = measurement_variance(sample.rtt_us);
        let s = p00_pred + r_k;

        // 3-sigma innovation gate: y² > 9 S.
        if y * y > INNOVATION_GATE_SIGMA_SQ * s {
            self.consecutive_rejects = self.consecutive_rejects.saturating_add(1);
            if self.consecutive_rejects >= MAX_CONSECUTIVE_REJECTS {
                return UpdateOutcome::NeedReseed;
            }
            return UpdateOutcome::GatedOut;
        }

        self.consecutive_rejects = 0;

        // Kalman gain K = P^- H^T / S.
        let k0 = p00_pred / s;
        let k1 = p01_pred / s;

        // State update.
        let theta_upd_rel = theta_pred_rel + k0 * y;
        let alpha_upd = alpha_pred + k1 * y;

        // Joseph-form covariance update: P = (I - K H) P^- (I - K H)^T + K R K^T.
        let a = 1.0 - k0;
        let b = -k1;
        let m00 = a * p00_pred;
        let m01 = a * p01_pred;
        let m10 = b * p00_pred + p01_pred;
        let m11 = b * p01_pred + p11_pred;

        let p00_new = m00 * a + k0 * k0 * r_k;
        let p01_new = m00 * b + m01 + k0 * k1 * r_k;
        let p10_new = m10 * a + k1 * k0 * r_k;
        let p11_new = m10 * b + m11 + k1 * k1 * r_k;

        self.p00 = p00_new.max(0.0);
        self.p01 = 0.5 * (p01_new + p10_new);
        self.p11 = p11_new.max(0.0);

        // Project theta into the convex hull feasible interval and clamp alpha to ±250 ppm.
        self.theta_anchor_us = sample.theta_us;
        self.theta_resid_us = project_to_hull(sample.theta_us, theta_upd_rel, hull);
        self.alpha_ppm = alpha_upd.clamp(-MAX_ALPHA_PPM, MAX_ALPHA_PPM);
        self.ref_tau_us = sample.tau_us;

        UpdateOutcome::Updated
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hull::{solve_hull_from_sorted_q, SampleWindow, WINDOW_CAPACITY};

    fn make_sample(tau_us: i64, theta_us: i64, rtt_us: u32) -> ValidatedSample {
        ValidatedSample {
            tau_us,
            theta_us,
            rtt_us,
            dwell_us: 10,
        }
    }

    #[test]
    fn wls_locks_alpha_zero_until_8_samples_and_2s_span() {
        let mut win = SampleWindow::new();
        let mut est = ClockEstimator::new();
        let mut q = [make_sample(0, 0, 0); WINDOW_CAPACITY];

        // 7 samples over 3s -> still ColdStartWls, alpha == 0.
        for i in 0..7 {
            let tau = 1_000_000 + i * 500_000;
            let theta = 500_000 + (i * 40); // +80 ppm
            win.push(make_sample(tau, theta, 1_000));
            let (q_len, rtt_min) = win.filter_q_into(&mut q);
            let crate::hull::HullSolveResult::Bounds(hull) =
                solve_hull_from_sorted_q(&q[..q_len], rtt_min, tau, 0)
            else {
                panic!("expected bounds");
            };
            est.update_cold_start(&q[..q_len], &hull, tau);
            assert_eq!(est.mode(), EstimatorMode::ColdStartWls);
            assert_eq!(est.alpha_ppm(), 0.0);
        }

        // 8th sample reaches 3.5s span -> transitions to SteadyKalman with ~+80 ppm.
        let tau = 1_000_000 + 7 * 500_000;
        let theta = 500_000 + 7 * 40;
        win.push(make_sample(tau, theta, 1_000));
        let (q_len, rtt_min) = win.filter_q_into(&mut q);
        let crate::hull::HullSolveResult::Bounds(hull) =
            solve_hull_from_sorted_q(&q[..q_len], rtt_min, tau, 0)
        else {
            panic!("expected bounds");
        };
        est.update_cold_start(&q[..q_len], &hull, tau);
        assert_eq!(est.mode(), EstimatorMode::SteadyKalman);
        assert!((est.alpha_ppm() - 80.0).abs() < 1.0);
        // Covariance stays strictly PSD.
        let (p00, p01, p11) = est.covariance();
        assert!(p00 >= 0.0 && p11 >= 0.0 && p00 * p11 >= p01 * p01);
    }

    #[test]
    fn innovation_gate_triggers_reseed_on_4th_consecutive_outlier() {
        let mut win = SampleWindow::new();
        let mut est = ClockEstimator::new();
        let mut q = [make_sample(0, 0, 0); WINDOW_CAPACITY];

        for i in 0..8 {
            let tau = i * 500_000;
            win.push(make_sample(tau, 10_000, 1_000));
        }
        let (q_len, rtt_min) = win.filter_q_into(&mut q);
        let crate::hull::HullSolveResult::Bounds(hull) =
            solve_hull_from_sorted_q(&q[..q_len], rtt_min, 3_500_000, 0)
        else {
            panic!("expected bounds");
        };
        est.update_cold_start(&q[..q_len], &hull, 3_500_000);
        assert_eq!(est.mode(), EstimatorMode::SteadyKalman);

        // Tighten P by running 20 steady nominal samples.
        for i in 8..28 {
            let tau = i * 500_000;
            let s = make_sample(tau, 10_000, 1_000);
            win.push(s);
            let (q_len, rtt_min) = win.filter_q_into(&mut q);
            let crate::hull::HullSolveResult::Bounds(h) =
                solve_hull_from_sorted_q(&q[..q_len], rtt_min, tau, 0)
            else {
                panic!("expected bounds");
            };
            assert_eq!(est.update_steady(s, &h), UpdateOutcome::Updated);
            let (p00, p01, p11) = est.covariance();
            assert!(p00 >= 0.0 && p11 >= 0.0 && p00 * p11 + 1e-6 >= p01 * p01);
        }

        // Feed 4 outliers shifted by +1_500 us (> 3 * sqrt(S)) with rtt = 2_000 us.
        // Note: outlier stays inside the convex hull if we pass its own relaxed bounds.
        let mut last_outcome = UpdateOutcome::Updated;
        for j in 0..4 {
            let tau = (28 + j) * 500_000;
            let s = make_sample(tau, 11_500, 1_000);
            let hull = HullBounds {
                theta_lo_us: 10_000.0,
                theta_hi_us: 12_500.0,
                alpha_lo_ppm: -250.0,
                alpha_hi_ppm: 250.0,
                rtt_min_us: 1_000,
                q_count: 8,
                span_us: 10_000_000,
                half_width_us: 500.0,
                uncertainty_us: 500,
            };
            last_outcome = est.update_steady(s, &hull);
            if j < 3 {
                assert_eq!(last_outcome, UpdateOutcome::GatedOut);
                assert_eq!(est.consecutive_rejects(), (j + 1) as u32);
            }
        }
        assert_eq!(last_outcome, UpdateOutcome::NeedReseed);
    }

    #[test]
    fn probe_interval_scheduler_matches_spec_tiers() {
        assert_eq!(
            next_probe_interval_us(EstimatorMode::ColdStartWls, 3, 0, 500, false, 0),
            100_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 16, 2_000, 500, false, 0),
            250_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 16, 100, 500, true, 0),
            250_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 16, 100, 500, false, 1),
            250_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 12, 100, 500, false, 0),
            500_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 20, 100, 1_500, false, 0),
            500_000
        );
        assert_eq!(
            next_probe_interval_us(EstimatorMode::SteadyKalman, 20, 100, 500, false, 0),
            1_000_000
        );
    }
}
