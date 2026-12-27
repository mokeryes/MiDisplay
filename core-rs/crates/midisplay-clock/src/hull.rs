//! 32-sample sliding window, spike filter `Q`, and Moon-Skelly-Towsley
//! convex hull feasible-region solver (RUST_CORE_SPEC §4.3).

use crate::{PathStats, ProbeSample, MAX_UNCERTAINTY_US, MIN_UNCERTAINTY_US};

/// Sliding window ring capacity (32 samples, zero heap allocation).
pub const WINDOW_CAPACITY: usize = 32;
/// Maximum allowed remote dwell time `t3 - t2` in microseconds (5 ms).
pub const MAX_REMOTE_DWELL_US: i64 = 5_000;
/// Default steady-state maximum valid RTT in microseconds (200 ms).
pub const DEFAULT_MAX_VALID_RTT_US: i64 = 200_000;
/// Bootstrap maximum valid RTT when the window is empty (500 ms).
pub const BOOTSTRAP_MAX_VALID_RTT_US: i64 = 500_000;
/// Additive slack for spike filtering `Q = {k | rtt_k <= max(2*rtt_min, rtt_min + 3500)}`.
pub const SPIKE_ADDITIVE_SLACK_US: i64 = 3_500;
/// Maximum physical crystal skew magnitude in ppm (`±250 ppm`).
pub const MAX_ALPHA_PPM: f64 = 250.0;
/// Number of most recent samples preserved after a `ClockDiscontinuity` or reseed.
pub const DISCONTINUITY_KEEP_RECENT: usize = 4;

/// Exact floor division by 2 in `i128` without overflow.
#[inline]
const fn floor_div_2_i128(v: i128) -> i128 {
    if v >= 0 {
        v / 2
    } else {
        (v - 1) / 2
    }
}

/// A validated 4-timestamp clock probe observation stored in the sliding window.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ValidatedSample {
    /// Local receive timestamp `t4` in microseconds.
    pub tau_us: i64,
    /// Estimated offset `floor(((t2 - t1) + (t3 - t4)) / 2)` (`peer - local`) in microseconds.
    pub theta_us: i64,
    /// Network round-trip delay `(t4 - t1) - (t3 - t2)` in microseconds.
    pub rtt_us: u32,
    /// Remote processing dwell `t3 - t2` in microseconds.
    pub dwell_us: u32,
}

/// Validates a raw probe sample against dwell, RTT, and overflow gates.
///
/// Rejects samples with:
/// - `t3 - t2 < 0` or `t3 - t2 > 5_000 us` (5 ms);
/// - `rtt < 0` or `rtt > max_rtt` (`500_000 us` when window is empty, else `max_valid_rtt_us`).
#[inline]
pub fn validate_sample(
    s: ProbeSample,
    window_empty: bool,
    max_valid_rtt_us: i64,
) -> Option<ValidatedSample> {
    let dwell_us = s.t3_us.checked_sub(s.t2_us)?;
    if !(0..=MAX_REMOTE_DWELL_US).contains(&dwell_us) {
        return None;
    }

    let total_us = s.t4_us.checked_sub(s.t1_us)?;
    let rtt_us = total_us.checked_sub(dwell_us)?;
    let rtt_cap = if window_empty {
        max_valid_rtt_us.max(BOOTSTRAP_MAX_VALID_RTT_US)
    } else {
        max_valid_rtt_us
    };
    if rtt_us < 0 || rtt_us > rtt_cap {
        return None;
    }

    let d1 = (s.t2_us as i128) - (s.t1_us as i128);
    let d2 = (s.t3_us as i128) - (s.t4_us as i128);
    let theta_i128 = floor_div_2_i128(d1 + d2);
    let theta_us = i64::try_from(theta_i128).ok()?;

    Some(ValidatedSample {
        tau_us: s.t4_us,
        theta_us,
        rtt_us: rtt_us.min(u32::MAX as i64) as u32,
        dwell_us: dwell_us as u32,
    })
}

/// Computes the spike-filtering RTT upper bound `max(2 * rtt_min, rtt_min + 3500)`.
#[inline]
pub const fn spike_threshold_us(rtt_min_us: u32) -> u32 {
    let doubled = rtt_min_us.saturating_mul(2);
    let slack = rtt_min_us.saturating_add(SPIKE_ADDITIVE_SLACK_US as u32);
    if doubled >= slack {
        doubled
    } else {
        slack
    }
}

/// Feasible convex hull bounds evaluated at a reference local timestamp `tau_now_us`.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct HullBounds {
    /// Minimum feasible offset `theta_lo` at `tau_now_us` in microseconds.
    pub theta_lo_us: f64,
    /// Maximum feasible offset `theta_hi` at `tau_now_us` in microseconds.
    pub theta_hi_us: f64,
    /// Minimum feasible drift slope in ppm.
    pub alpha_lo_ppm: f64,
    /// Maximum feasible drift slope in ppm.
    pub alpha_hi_ppm: f64,
    /// Minimum RTT across the current window in microseconds.
    pub rtt_min_us: u32,
    /// Number of spike-filtered samples in `Q`.
    pub q_count: usize,
    /// Time span (`max_tau - min_tau`) across `Q` in microseconds.
    pub span_us: i64,
    /// Half-width `(theta_hi - theta_lo) / 2` in microseconds.
    pub half_width_us: f64,
    /// Deterministic uncertainty bound `clamp(half_width + chain_us, 250, 4000)`.
    pub uncertainty_us: u32,
}

/// Outcome of solving the Moon-Skelly-Towsley convex hull on `Q`.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum HullSolveResult {
    /// Window has no valid samples.
    Empty,
    /// Feasible region is empty (`theta_lo > theta_hi` or infeasible slope), indicating a step/route change.
    Discontinuity,
    /// Non-empty feasible offset interval and uncertainty bound.
    Bounds(HullBounds),
}

#[derive(Clone, Copy, Debug, Default)]
struct Point {
    x: f64,
    y: f64,
}

#[inline]
fn cross(a: Point, b: Point, c: Point) -> f64 {
    (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)
}

#[inline]
fn eval_upper_env(l_hull: &[Point], alpha: f64) -> f64 {
    let mut best = f64::NEG_INFINITY;
    for p in l_hull {
        let v = p.y - alpha * p.x;
        if v > best {
            best = v;
        }
    }
    best
}

#[inline]
fn eval_lower_env(u_hull: &[Point], alpha: f64) -> f64 {
    let mut best = f64::INFINITY;
    for p in u_hull {
        let v = p.y - alpha * p.x;
        if v < best {
            best = v;
        }
    }
    best
}

/// Fixed-capacity 32-sample sliding window with zero heap allocations.
#[derive(Clone, Debug)]
pub struct SampleWindow {
    buf: [ValidatedSample; WINDOW_CAPACITY],
    head: usize,
    len: usize,
    last_rtt_us: u32,
    jitter_rfc3550_us: u32,
    last_sample_was_spike: bool,
}

impl Default for SampleWindow {
    fn default() -> Self {
        Self::new()
    }
}

impl SampleWindow {
    /// Creates an empty 32-sample sliding window.
    pub const fn new() -> Self {
        Self {
            buf: [ValidatedSample {
                tau_us: 0,
                theta_us: 0,
                rtt_us: 0,
                dwell_us: 0,
            }; WINDOW_CAPACITY],
            head: 0,
            len: 0,
            last_rtt_us: 0,
            jitter_rfc3550_us: 0,
            last_sample_was_spike: false,
        }
    }

    /// Number of samples currently stored in the window (`0..=32`).
    #[inline]
    pub const fn len(&self) -> usize {
        self.len
    }

    /// Returns `true` if no samples are stored.
    #[inline]
    pub const fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// Returns whether the most recently ingested sample exceeded the spike threshold.
    #[inline]
    pub const fn last_sample_was_spike(&self) -> bool {
        self.last_sample_was_spike
    }

    /// Returns the RFC 3550 smoothed RTT jitter estimate in microseconds.
    #[inline]
    pub const fn jitter_us(&self) -> u32 {
        self.jitter_rfc3550_us
    }

    /// Returns the most recently ingested sample's RTT in microseconds.
    #[inline]
    pub const fn last_rtt_us(&self) -> u32 {
        self.last_rtt_us
    }

    /// Clears all buffered samples and jitter telemetry.
    pub fn clear(&mut self) {
        self.head = 0;
        self.len = 0;
        self.last_rtt_us = 0;
        self.jitter_rfc3550_us = 0;
        self.last_sample_was_spike = false;
    }

    /// Pushes a validated sample into the ring buffer, overwriting the oldest entry when full.
    ///
    /// Returns whether this sample is classified as a spike relative to the window's `rtt_min`.
    pub fn push(&mut self, sample: ValidatedSample) -> bool {
        let prev_min = if self.len == 0 {
            sample.rtt_us
        } else {
            self.window_rtt_min().min(sample.rtt_us)
        };
        let threshold = spike_threshold_us(prev_min);
        let is_spike = self.len > 0 && sample.rtt_us > threshold;

        if self.len > 0 {
            let diff = self.last_rtt_us.abs_diff(sample.rtt_us);
            self.jitter_rfc3550_us = self
                .jitter_rfc3550_us
                .saturating_sub(self.jitter_rfc3550_us / 16)
                .saturating_add(diff / 16);
        }
        self.last_rtt_us = sample.rtt_us;
        self.last_sample_was_spike = is_spike;

        if self.len < WINDOW_CAPACITY {
            let idx = (self.head + self.len) % WINDOW_CAPACITY;
            self.buf[idx] = sample;
            self.len += 1;
        } else {
            self.buf[self.head] = sample;
            self.head = (self.head + 1) % WINDOW_CAPACITY;
        }

        is_spike
    }

    /// Retains only the `keep` most recent samples in chronological order.
    pub fn retain_most_recent(&mut self, keep: usize) {
        if keep >= self.len {
            return;
        }
        if keep == 0 {
            self.clear();
            return;
        }
        let mut tmp = [ValidatedSample {
            tau_us: 0,
            theta_us: 0,
            rtt_us: 0,
            dwell_us: 0,
        }; WINDOW_CAPACITY];
        let start = self.len - keep;
        for (i, slot) in tmp[..keep].iter_mut().enumerate() {
            *slot = self.buf[(self.head + start + i) % WINDOW_CAPACITY];
        }
        self.buf[..keep].copy_from_slice(&tmp[..keep]);
        self.head = 0;
        self.len = keep;
        self.last_sample_was_spike = false;
    }

    /// Returns the minimum RTT currently in the 32-sample window.
    pub fn window_rtt_min(&self) -> u32 {
        let mut min_rtt = u32::MAX;
        for i in 0..self.len {
            let rtt = self.buf[(self.head + i) % WINDOW_CAPACITY].rtt_us;
            if rtt < min_rtt {
                min_rtt = rtt;
            }
        }
        if min_rtt == u32::MAX {
            0
        } else {
            min_rtt
        }
    }

    /// Computes `PathStats` (`rtt_min_us`, `rtt_p99_us`, `jitter_rfc3550_us`) over the window.
    pub fn path_stats(&self) -> Option<PathStats> {
        if self.len == 0 {
            return None;
        }
        let mut rtts = [0u32; WINDOW_CAPACITY];
        for (i, slot) in rtts[..self.len].iter_mut().enumerate() {
            *slot = self.buf[(self.head + i) % WINDOW_CAPACITY].rtt_us;
        }
        rtts[..self.len].sort_unstable();
        let rtt_min_us = rtts[0];
        let p99_idx = ((self.len * 99).div_ceil(100)).saturating_sub(1);
        let rtt_p99_us = rtts[p99_idx.min(self.len - 1)];
        Some(PathStats {
            rtt_min_us,
            rtt_p99_us,
            jitter_rfc3550_us: self.jitter_rfc3550_us,
        })
    }

    /// Extracts spike-filtered set `Q` into `out`, sorted chronologically by `tau_us`.
    ///
    /// Returns `(q_len, rtt_min_us)`.
    pub fn filter_q_into(&self, out: &mut [ValidatedSample; WINDOW_CAPACITY]) -> (usize, u32) {
        if self.len == 0 {
            return (0, 0);
        }
        let rtt_min = self.window_rtt_min();
        let threshold = spike_threshold_us(rtt_min);
        let mut q_len = 0usize;
        for i in 0..self.len {
            let s = self.buf[(self.head + i) % WINDOW_CAPACITY];
            if s.rtt_us <= threshold {
                out[q_len] = s;
                q_len += 1;
            }
        }
        out[..q_len].sort_unstable_by_key(|s| s.tau_us);
        (q_len, rtt_min)
    }

    /// Solves the convex hull feasible interval `[theta_lo, theta_hi]` at `now_tau_us`.
    ///
    /// Uses relative coordinates centered at `(now_tau_us, anchor_theta_us)` so large
    /// offsets preserve full sub-microsecond floating-point precision.
    pub fn solve_hull(&self, now_tau_us: i64, chain_uncertainty_us: u32) -> HullSolveResult {
        let mut q_buf = [ValidatedSample {
            tau_us: 0,
            theta_us: 0,
            rtt_us: 0,
            dwell_us: 0,
        }; WINDOW_CAPACITY];
        let (q_len, rtt_min_us) = self.filter_q_into(&mut q_buf);
        if q_len == 0 {
            return HullSolveResult::Empty;
        }
        solve_hull_from_sorted_q(&q_buf[..q_len], rtt_min_us, now_tau_us, chain_uncertainty_us)
    }
}

/// Solves the exact Moon-Skelly-Towsley feasible region on a chronologically sorted slice `q`.
pub fn solve_hull_from_sorted_q(
    q: &[ValidatedSample],
    rtt_min_us: u32,
    now_tau_us: i64,
    chain_uncertainty_us: u32,
) -> HullSolveResult {
    if q.is_empty() {
        return HullSolveResult::Empty;
    }

    let anchor_theta = q[q.len() - 1].theta_us;
    let span_us = q[q.len() - 1].tau_us.saturating_sub(q[0].tau_us);

    // Collapse coincident timestamps by intersecting their vertical intervals `[l_k, u_k]`.
    let mut upper_pts = [Point::default(); WINDOW_CAPACITY];
    let mut lower_pts = [Point::default(); WINDOW_CAPACITY];
    let mut unique_len = 0usize;
    let mut has_future_x = false;

    for s in q {
        let x = (s.tau_us as f64 - now_tau_us as f64) * 1.0e-6;
        if x > 0.0 {
            has_future_x = true;
        }
        let rel_theta = (s.theta_us as i128 - anchor_theta as i128) as f64;
        let half = s.rtt_us as f64 * 0.5;
        let l_y = rel_theta - half;
        let u_y = rel_theta + half;

        if unique_len > 0 && (x - upper_pts[unique_len - 1].x).abs() <= 1.0e-12 {
            let prev_idx = unique_len - 1;
            lower_pts[prev_idx].y = lower_pts[prev_idx].y.max(l_y);
            upper_pts[prev_idx].y = upper_pts[prev_idx].y.min(u_y);
            if lower_pts[prev_idx].y > upper_pts[prev_idx].y + 1.0e-6 {
                return HullSolveResult::Discontinuity;
            }
        } else {
            lower_pts[unique_len] = Point { x, y: l_y };
            upper_pts[unique_len] = Point { x, y: u_y };
            unique_len += 1;
        }
    }

    // Lower convex hull of upper bounds `(x_k, u_k)`.
    let mut u_hull = [Point::default(); WINDOW_CAPACITY];
    let mut u_len = 0usize;
    for &p in &upper_pts[..unique_len] {
        while u_len >= 2 && cross(u_hull[u_len - 2], u_hull[u_len - 1], p) <= 0.0 {
            u_len -= 1;
        }
        u_hull[u_len] = p;
        u_len += 1;
    }

    // Upper convex hull of lower bounds `(x_k, l_k)`.
    let mut l_hull = [Point::default(); WINDOW_CAPACITY];
    let mut l_len = 0usize;
    for &p in &lower_pts[..unique_len] {
        while l_len >= 2 && cross(l_hull[l_len - 2], l_hull[l_len - 1], p) >= 0.0 {
            l_len -= 1;
        }
        l_hull[l_len] = p;
        l_len += 1;
    }

    let l_slice = &l_hull[..l_len];
    let u_slice = &u_hull[..u_len];

    // Exact feasible slope interval `[alpha_lo, alpha_hi]` intersected with `[-250, +250]` ppm.
    let mut alpha_lo = -MAX_ALPHA_PPM;
    let mut alpha_hi = MAX_ALPHA_PPM;

    for li in l_slice {
        for uj in u_slice {
            let dx = uj.x - li.x;
            if dx.abs() <= 1.0e-12 {
                if li.y > uj.y + 1.0e-6 {
                    return HullSolveResult::Discontinuity;
                }
            } else if dx > 0.0 {
                let bound = (uj.y - li.y) / dx;
                if bound < alpha_hi {
                    alpha_hi = bound;
                }
            } else {
                let bound = (uj.y - li.y) / dx;
                if bound > alpha_lo {
                    alpha_lo = bound;
                }
            }
        }
    }

    if alpha_lo > alpha_hi + 1.0e-9 {
        return HullSolveResult::Discontinuity;
    }
    if alpha_lo > alpha_hi {
        let mid = 0.5 * (alpha_lo + alpha_hi);
        alpha_lo = mid;
        alpha_hi = mid;
    }

    // Evaluate theta_lo = min_{alpha in [alpha_lo, alpha_hi]} L(alpha)
    // and      theta_hi = max_{alpha in [alpha_lo, alpha_hi]} U(alpha).
    let mut theta_lo_rel = eval_upper_env(l_slice, alpha_lo).min(eval_upper_env(l_slice, alpha_hi));
    let mut theta_hi_rel = eval_lower_env(u_slice, alpha_lo).max(eval_lower_env(u_slice, alpha_hi));

    // When samples exist both before and after `now_tau_us`, extrema can lie at hull breakpoints.
    if has_future_x {
        for w in l_slice.windows(2) {
            let dx = w[1].x - w[0].x;
            if dx.abs() > 1.0e-12 {
                let slope = (w[1].y - w[0].y) / dx;
                if slope > alpha_lo && slope < alpha_hi {
                    theta_lo_rel = theta_lo_rel.min(eval_upper_env(l_slice, slope));
                }
            }
        }
        for w in u_slice.windows(2) {
            let dx = w[1].x - w[0].x;
            if dx.abs() > 1.0e-12 {
                let slope = (w[1].y - w[0].y) / dx;
                if slope > alpha_lo && slope < alpha_hi {
                    theta_hi_rel = theta_hi_rel.max(eval_lower_env(u_slice, slope));
                }
            }
        }
    }

    if theta_lo_rel > theta_hi_rel + 1.0e-6 {
        return HullSolveResult::Discontinuity;
    }
    if theta_lo_rel > theta_hi_rel {
        let mid = 0.5 * (theta_lo_rel + theta_hi_rel);
        theta_lo_rel = mid;
        theta_hi_rel = mid;
    }

    let half_width_us = 0.5 * (theta_hi_rel - theta_lo_rel);
    let half_width_u32 = if half_width_us.is_finite() && half_width_us > 0.0 {
        (half_width_us + 1.0e-6).floor().min(u32::MAX as f64) as u32
    } else {
        0
    };
    let uncertainty_us = half_width_u32
        .saturating_add(chain_uncertainty_us)
        .clamp(MIN_UNCERTAINTY_US, MAX_UNCERTAINTY_US);

    HullSolveResult::Bounds(HullBounds {
        theta_lo_us: anchor_theta as f64 + theta_lo_rel,
        theta_hi_us: anchor_theta as f64 + theta_hi_rel,
        alpha_lo_ppm: alpha_lo,
        alpha_hi_ppm: alpha_hi,
        rtt_min_us,
        q_count: q.len(),
        span_us,
        half_width_us,
        uncertainty_us,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validate_sample_rejects_high_dwell_and_invalid_rtt() {
        // Golden §4.3 sample: rtt = 1920, theta = 2_999_940, dwell = 20.
        let s = validate_sample(
            ProbeSample {
                t1_us: 10_000_000,
                t2_us: 13_000_900,
                t3_us: 13_000_920,
                t4_us: 10_001_940,
            },
            true,
            DEFAULT_MAX_VALID_RTT_US,
        )
        .unwrap();
        assert_eq!(s.rtt_us, 1_920);
        assert_eq!(s.dwell_us, 20);
        assert_eq!(s.theta_us, 2_999_940);

        // Dwell > 5 ms rejected.
        assert!(validate_sample(
            ProbeSample {
                t1_us: 0,
                t2_us: 0,
                t3_us: 5_001,
                t4_us: 6_000,
            },
            true,
            DEFAULT_MAX_VALID_RTT_US,
        )
        .is_none());

        // Negative RTT rejected.
        assert!(validate_sample(
            ProbeSample {
                t1_us: 100,
                t2_us: 100,
                t3_us: 200,
                t4_us: 150,
            },
            true,
            DEFAULT_MAX_VALID_RTT_US,
        )
        .is_none());

        // Empty window allows up to 500 ms RTT; non-empty enforces 200 ms.
        let slow = ProbeSample {
            t1_us: 0,
            t2_us: 150_000,
            t3_us: 150_010,
            t4_us: 300_010,
        };
        assert!(validate_sample(slow, true, DEFAULT_MAX_VALID_RTT_US).is_some());
        assert!(validate_sample(slow, false, DEFAULT_MAX_VALID_RTT_US).is_none());

        // Negative offset uses true mathematical floor.
        let neg = validate_sample(
            ProbeSample {
                t1_us: 10,
                t2_us: 5,
                t3_us: 6,
                t4_us: 10,
            },
            true,
            DEFAULT_MAX_VALID_RTT_US,
        );
        // dwell = 1, total = 0 -> negative rtt rejected.
        assert!(neg.is_none());
        let neg_valid = validate_sample(
            ProbeSample {
                t1_us: 10,
                t2_us: 7,
                t3_us: 8,
                t4_us: 12,
            },
            true,
            DEFAULT_MAX_VALID_RTT_US,
        )
        .unwrap();
        // d1 = -3, d2 = -4 -> floor(-7 / 2) = -4.
        assert_eq!(neg_valid.theta_us, -4);
    }

    #[test]
    fn awdl0_45ms_spikes_are_filtered_out_of_q() {
        let mut win = SampleWindow::new();
        for i in 0..20 {
            let tau = 1_000_000 + i * 500_000;
            if i % 2 == 1 {
                // 45 ms asymmetric awdl0 spike.
                let is_spike = win.push(ValidatedSample {
                    tau_us: tau,
                    theta_us: 1_000_000 + 22_000,
                    rtt_us: 45_000,
                    dwell_us: 10,
                });
                assert!(is_spike);
            } else {
                let is_spike = win.push(ValidatedSample {
                    tau_us: tau,
                    theta_us: 1_000_000,
                    rtt_us: 2_000,
                    dwell_us: 10,
                });
                assert!(!is_spike);
            }
        }
        let mut q = [ValidatedSample {
            tau_us: 0,
            theta_us: 0,
            rtt_us: 0,
            dwell_us: 0,
        }; WINDOW_CAPACITY];
        let (q_len, rtt_min) = win.filter_q_into(&mut q);
        assert_eq!(rtt_min, 2_000);
        assert_eq!(q_len, 10);
        assert!(q[..q_len].iter().all(|s| s.rtt_us == 2_000));

        let HullSolveResult::Bounds(b_at_last_clean) = win.solve_hull(10_000_000, 0) else {
            panic!("expected valid bounds at last clean sample");
        };
        assert!(b_at_last_clean.theta_lo_us <= 1_000_000.0 && b_at_last_clean.theta_hi_us >= 1_000_000.0);
        assert_eq!(b_at_last_clean.uncertainty_us, 1_000);

        // 1 s later, feasible uncertainty grows only by |alpha| * 1 s (<= 250 us), not the 22 ms spike.
        let HullSolveResult::Bounds(b_later) = win.solve_hull(11_000_000, 0) else {
            panic!("expected valid bounds 1 s later");
        };
        assert!(b_later.theta_lo_us <= 1_000_000.0 && b_later.theta_hi_us >= 1_000_000.0);
        assert!(b_later.uncertainty_us <= 1_250);
    }

    #[test]
    fn clock_step_produces_discontinuity_and_retain_recovers() {
        let mut win = SampleWindow::new();
        for i in 0..8 {
            win.push(ValidatedSample {
                tau_us: 1_000_000 + i * 500_000,
                theta_us: 0,
                rtt_us: 1_000,
                dwell_us: 10,
            });
        }
        // Step by +15 ms -> exceeds 250 ppm * 4s = 1 ms.
        win.push(ValidatedSample {
            tau_us: 5_000_000,
            theta_us: 15_000,
            rtt_us: 1_000,
            dwell_us: 10,
        });
        assert_eq!(win.solve_hull(5_000_000, 0), HullSolveResult::Discontinuity);

        // Retaining recent 4 and adding 3 more at the new offset restores feasibility.
        win.retain_most_recent(DISCONTINUITY_KEEP_RECENT);
        for i in 1..=3 {
            win.push(ValidatedSample {
                tau_us: 5_000_000 + i * 100_000,
                theta_us: 15_000,
                rtt_us: 1_000,
                dwell_us: 10,
            });
            win.retain_most_recent(DISCONTINUITY_KEEP_RECENT);
        }
        let HullSolveResult::Bounds(b) = win.solve_hull(5_300_000, 0) else {
            panic!("expected recovery after step");
        };
        assert!(b.theta_lo_us <= 15_000.0 && b.theta_hi_us >= 15_000.0);
    }

    #[test]
    fn lan_os_scheduling_jitter_is_accepted_while_routing_spikes_are_rejected() {
        assert_eq!(SPIKE_ADDITIVE_SLACK_US, 3_500);
        assert_eq!(spike_threshold_us(400), 3_900);

        let mut win = SampleWindow::new();
        // Baseline low-RTT LAN sample (400 us).
        assert!(!win.push(ValidatedSample {
            tau_us: 1_000_000,
            theta_us: 500_000,
            rtt_us: 400,
            dwell_us: 10,
        }));

        // 1.5..3.2 ms OS scheduling wakeup jitter (RTT 1_900..3_600 us <= 3_900 us) must be accepted.
        for (idx, rtt) in [1_900u32, 2_500, 3_200, 3_600].into_iter().enumerate() {
            let is_spike = win.push(ValidatedSample {
                tau_us: 1_250_000 + (idx as i64) * 250_000,
                theta_us: 500_000,
                rtt_us: rtt,
                dwell_us: 10,
            });
            assert!(!is_spike, "normal LAN OS jitter rtt={rtt}us must not be flagged as spike");
        }

        // Genuine 8 ms / 10 ms routing spikes must still be rejected out of Q.
        assert!(win.push(ValidatedSample {
            tau_us: 2_250_000,
            theta_us: 504_000,
            rtt_us: 8_000,
            dwell_us: 10,
        }));
        assert!(win.push(ValidatedSample {
            tau_us: 2_500_000,
            theta_us: 505_000,
            rtt_us: 10_000,
            dwell_us: 10,
        }));

        let mut q = [ValidatedSample {
            tau_us: 0,
            theta_us: 0,
            rtt_us: 0,
            dwell_us: 0,
        }; WINDOW_CAPACITY];
        let (q_len, rtt_min) = win.filter_q_into(&mut q);
        assert_eq!(rtt_min, 400);
        assert_eq!(q_len, 5);
        assert!(q[..q_len].iter().all(|s| s.rtt_us <= 3_900));
    }
}
