#![forbid(unsafe_code)]

//! Deterministic in-memory multi-node simulation harness (dev-only).
//!
//! Provides:
//! - [`VirtualClock`]: backward-compatible virtual monotonic clock.
//! - [`SplitMix64`]: fixed-seed deterministic PRNG.
//! - [`CrystalClock`]: simulated oscillator with exact `i128` linear frequency skew (ppm) and offset.
//! - [`SimLink`] / [`LinkConfig`]: deterministic network impairment model (base RTT, uniform/Gaussian
//!   jitter `0..30 ms`, random loss, burst loss, periodic `awdl0` 45 ms / 1000 ms spikes, outage).
//! - [`SimEventQueue`]: fast chronological delivery queue (`O(log N)` push/pop, zero sleeps).
//! - Waveform measurement helpers (cross-correlation lag, impulse arrival, 440 Hz notch click residual).

use core::cmp::Ordering as CmpOrdering;
use core::f64::consts::TAU;
use midisplay_clock::{ClockSourceId, HwEventTimestamp, MonotonicClockSource};
use std::collections::BinaryHeap;
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::Arc;

/// Deterministic virtual monotonic clock with controllable offset and skew.
pub struct VirtualClock {
    now_us: AtomicI64,
}

impl VirtualClock {
    pub fn new(initial_us: i64) -> Self {
        Self {
            now_us: AtomicI64::new(initial_us),
        }
    }

    pub fn advance_us(&self, delta_us: i64) -> i64 {
        self.now_us.fetch_add(delta_us, Ordering::SeqCst) + delta_us
    }

    pub fn set_us(&self, absolute_us: i64) {
        self.now_us.store(absolute_us, Ordering::SeqCst);
    }
}

impl MonotonicClockSource for VirtualClock {
    fn now_us(&self) -> i64 {
        self.now_us.load(Ordering::SeqCst)
    }

    fn source_id(&self) -> ClockSourceId {
        ClockSourceId::Virtual
    }

    fn resolution_ns(&self) -> u32 {
        1_000
    }

    fn counts_suspend(&self) -> bool {
        true
    }

    fn hw_event_to_mono_us(&self, _hw: HwEventTimestamp, now_us: i64) -> i64 {
        now_us
    }
}

// ---------------------------------------------------------------------------
// Deterministic PRNG (SplitMix64)
// ---------------------------------------------------------------------------

/// Fixed-seed deterministic pseudo-random number generator (`SplitMix64`).
#[derive(Clone, Debug)]
pub struct SplitMix64 {
    state: u64,
}

impl SplitMix64 {
    #[inline]
    pub const fn new(seed: u64) -> Self {
        Self { state: seed }
    }

    #[inline]
    pub fn next_u64(&mut self) -> u64 {
        self.state = self.state.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.state;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }

    /// Returns a uniform `f64` in `[0.0, 1.0)` with 53-bit precision.
    #[inline]
    pub fn next_f64(&mut self) -> f64 {
        ((self.next_u64() >> 11) as f64) * (1.0 / ((1u64 << 53) as f64))
    }

    /// Returns a standard normal `N(0, 1)` variate via Box-Muller transform.
    #[inline]
    pub fn next_gaussian(&mut self) -> f64 {
        let u1 = self.next_f64().max(1.0e-12);
        let u2 = self.next_f64();
        (-2.0 * u1.ln()).sqrt() * (TAU * u2).cos()
    }

    #[inline]
    pub fn range_u64(&mut self, lo: u64, hi_inclusive: u64) -> u64 {
        if lo >= hi_inclusive {
            return lo;
        }
        let span = hi_inclusive - lo + 1;
        lo + (self.next_u64() % span)
    }

    #[inline]
    pub fn range_i64(&mut self, lo: i64, hi_inclusive: i64) -> i64 {
        if lo >= hi_inclusive {
            return lo;
        }
        let span = (hi_inclusive as i128 - lo as i128 + 1) as u128;
        let offset = (self.next_u64() as u128) % span;
        (lo as i128 + offset as i128) as i64
    }

    #[inline]
    pub fn chance(&mut self, probability: f64) -> bool {
        if probability <= 0.0 {
            return false;
        }
        if probability >= 1.0 {
            return true;
        }
        self.next_f64() < probability
    }
}

// ---------------------------------------------------------------------------
// Simulated Skewed Crystal Oscillator Clock
// ---------------------------------------------------------------------------

#[inline]
const fn div_round_i128(num: i128, den: i128) -> i128 {
    if num >= 0 {
        (num + den / 2) / den
    } else {
        (num - den / 2) / den
    }
}

/// Simulated physical crystal oscillator driven by a shared ideal `true_clock`.
///
/// Computes local monotonic time with exact `i128` linear frequency skew (e.g. `0 ppm`,
/// `+85 ppm`, `-95 ppm`, `+100 ppm`) and arbitrary initial/step offset.
pub struct CrystalClock {
    true_clock: Arc<VirtualClock>,
    ref_true_us: i64,
    initial_offset_us: AtomicI64,
    skew_ppb: i32,
}

impl CrystalClock {
    /// Creates a new skewed clock synchronized to `true_clock` at construction time.
    ///
    /// At `true_clock.now_us() == ref_true_us`, `self.now_us() == ref_true_us + initial_offset_us`.
    pub fn new(true_clock: Arc<VirtualClock>, initial_offset_us: i64, skew_ppm: f64) -> Self {
        let ref_true_us = true_clock.now_us();
        let skew_ppb = (skew_ppm * 1_000.0).round() as i32;
        Self {
            true_clock,
            ref_true_us,
            initial_offset_us: AtomicI64::new(initial_offset_us),
            skew_ppb,
        }
    }

    #[inline]
    pub fn skew_ppb(&self) -> i32 {
        self.skew_ppb
    }

    #[inline]
    pub fn skew_ppm(&self) -> f64 {
        self.skew_ppb as f64 / 1_000.0
    }

    #[inline]
    pub fn initial_offset_us(&self) -> i64 {
        self.initial_offset_us.load(Ordering::SeqCst)
    }

    /// Injects a discontinuous step offset (e.g. post-sleep jump).
    pub fn jump_offset_us(&self, delta_us: i64) {
        self.initial_offset_us.fetch_add(delta_us, Ordering::SeqCst);
    }

    /// Projects an arbitrary true physical timestamp (us) onto this oscillator's local axis.
    #[inline]
    pub fn true_to_local_us(&self, true_us: i64) -> i64 {
        let elapsed = (true_us as i128) - (self.ref_true_us as i128);
        let drift = div_round_i128(elapsed * (self.skew_ppb as i128), 1_000_000_000i128);
        let off = self.initial_offset_us.load(Ordering::SeqCst) as i128;
        ((self.ref_true_us as i128) + off + elapsed + drift) as i64
    }

    /// Inverse-projects a local oscillator timestamp (us) back onto the true physical timeline.
    #[inline]
    pub fn local_to_true_us(&self, local_us: i64) -> i64 {
        let off = self.initial_offset_us.load(Ordering::SeqCst) as i128;
        let delta_local = (local_us as i128) - (self.ref_true_us as i128) - off;
        let den = 1_000_000_000i128 + (self.skew_ppb as i128);
        let elapsed = div_round_i128(delta_local * 1_000_000_000i128, den);
        ((self.ref_true_us as i128) + elapsed) as i64
    }

    /// True offset `self_local - other_local` evaluated at `true_us`.
    #[inline]
    pub fn offset_vs(&self, other: &Self, true_us: i64) -> i64 {
        self.true_to_local_us(true_us) - other.true_to_local_us(true_us)
    }
}

impl MonotonicClockSource for CrystalClock {
    fn now_us(&self) -> i64 {
        self.true_to_local_us(self.true_clock.now_us())
    }

    fn source_id(&self) -> ClockSourceId {
        ClockSourceId::Virtual
    }

    fn resolution_ns(&self) -> u32 {
        1_000
    }

    fn counts_suspend(&self) -> bool {
        true
    }

    fn hw_event_to_mono_us(&self, _hw: HwEventTimestamp, now_us: i64) -> i64 {
        now_us
    }
}

// ---------------------------------------------------------------------------
// Deterministic Network Impairment Model
// ---------------------------------------------------------------------------

/// One-way jitter distribution applied on top of base link latency.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum JitterDistribution {
    None,
    /// Uniform jitter in `[0, max_us]`.
    Uniform { max_us: u32 },
    /// Truncated Gaussian jitter clamped to `[0, max_us]`.
    Gaussian {
        mean_us: f64,
        std_dev_us: f64,
        max_us: u32,
    },
}

impl JitterDistribution {
    #[inline]
    pub fn sample_us(&self, rng: &mut SplitMix64) -> u32 {
        match *self {
            Self::None => 0,
            Self::Uniform { max_us } => rng.range_u64(0, u64::from(max_us)) as u32,
            Self::Gaussian {
                mean_us,
                std_dev_us,
                max_us,
            } => {
                let raw = mean_us + std_dev_us * rng.next_gaussian();
                raw.round().clamp(0.0, max_us as f64) as u32
            }
        }
    }
}

/// Configuration for a simulated unidirectional or bidirectional network link.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct LinkConfig {
    /// Baseline one-way propagation delay in microseconds.
    pub base_one_way_us: u32,
    /// Random jitter added per packet.
    pub jitter: JitterDistribution,
    /// Independent random packet drop probability in `[0.0, 1.0]`.
    pub random_loss_prob: f64,
    /// Target burst-loss probability entering a consecutive drop run (Gilbert-Elliott style).
    pub burst_loss_trigger_prob: f64,
    /// Consecutive packets dropped when a burst event triggers.
    pub burst_loss_min_len: u32,
    pub burst_loss_max_len: u32,
    /// Periodic `awdl0`-style channel-scan spike period (e.g. `Some(1_000_000)` = every 1 s).
    pub awdl0_period_us: Option<i64>,
    /// Magnitude of the `awdl0` RTT spike in microseconds (e.g. `45_000` = 45 ms).
    pub awdl0_spike_rtt_us: u32,
    /// Duration of each `awdl0` freeze window in microseconds.
    pub awdl0_window_us: i64,
    /// If true, concentrates the `awdl0` spike asymmetrically in the forward direction.
    pub awdl0_asymmetric: bool,
    /// Complete link outage flag.
    pub link_down: bool,
}

impl LinkConfig {
    /// Clean wired Gigabit LAN link (`0.5 ms` one-way, `0..0.3 ms` uniform jitter, zero loss).
    pub const fn clean_wired_lan() -> Self {
        Self {
            base_one_way_us: 500,
            jitter: JitterDistribution::Uniform { max_us: 300 },
            random_loss_prob: 0.0,
            burst_loss_trigger_prob: 0.0,
            burst_loss_min_len: 0,
            burst_loss_max_len: 0,
            awdl0_period_us: None,
            awdl0_spike_rtt_us: 0,
            awdl0_window_us: 0,
            awdl0_asymmetric: false,
            link_down: false,
        }
    }

    /// Harsh Wi-Fi chaos profile matching `SIM-03`:
    /// `0..30 ms` jitter, `2%` random loss, `~5%` burst consecutive drops,
    /// and periodic `45 ms` `awdl0` spike every `1000 ms`.
    pub const fn wifi_chaos_sim03() -> Self {
        Self {
            base_one_way_us: 1_500,
            jitter: JitterDistribution::Uniform { max_us: 30_000 },
            random_loss_prob: 0.02,
            // Average burst length = 3 packets; trigger 0.0175 yields ~5.0% burst drop ratio.
            burst_loss_trigger_prob: 0.0175,
            burst_loss_min_len: 2,
            burst_loss_max_len: 4,
            awdl0_period_us: Some(1_000_000),
            awdl0_spike_rtt_us: 45_000,
            awdl0_window_us: 45_000,
            awdl0_asymmetric: true,
            link_down: false,
        }
    }
}

/// Outcome of routing one packet through [`SimLink`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LinkDelivery {
    /// Delivered after `delay_us` microseconds on the true timeline.
    Deliver { delay_us: i64, spike_active: bool },
    /// Dropped due to independent random loss.
    DropRandom,
    /// Dropped as part of a consecutive burst loss event.
    DropBurst,
    /// Dropped because `link_down` is set.
    DropLinkDown,
}

/// Stateful deterministic network link simulator tracking burst drops and delivery stats.
#[derive(Clone, Debug)]
pub struct SimLink {
    pub cfg: LinkConfig,
    burst_remaining: u32,
    pub sent_count: u64,
    pub delivered_count: u64,
    pub random_dropped: u64,
    pub burst_dropped: u64,
    pub down_dropped: u64,
    pub spike_hits: u64,
}

impl SimLink {
    pub const fn new(cfg: LinkConfig) -> Self {
        Self {
            cfg,
            burst_remaining: 0,
            sent_count: 0,
            delivered_count: 0,
            random_dropped: 0,
            burst_dropped: 0,
            down_dropped: 0,
            spike_hits: 0,
        }
    }

    #[inline]
    pub fn is_awdl0_spike_at(&self, true_us: i64) -> bool {
        let Some(period) = self.cfg.awdl0_period_us else {
            return false;
        };
        if period <= 0 || self.cfg.awdl0_window_us <= 0 {
            return false;
        }
        let phase = true_us.rem_euclid(period);
        phase < self.cfg.awdl0_window_us
    }

    /// Samples one-way delivery outcome and delay (us) at `send_true_us`.
    pub fn sample_one_way(&mut self, send_true_us: i64, rng: &mut SplitMix64) -> LinkDelivery {
        self.sent_count += 1;
        if self.cfg.link_down {
            self.down_dropped += 1;
            return LinkDelivery::DropLinkDown;
        }
        if self.burst_remaining > 0 {
            self.burst_remaining -= 1;
            self.burst_dropped += 1;
            return LinkDelivery::DropBurst;
        }
        if self.cfg.burst_loss_trigger_prob > 0.0
            && rng.chance(self.cfg.burst_loss_trigger_prob)
        {
            let min_l = self.cfg.burst_loss_min_len.max(1);
            let max_l = self.cfg.burst_loss_max_len.max(min_l);
            let len = rng.range_u64(u64::from(min_l), u64::from(max_l)) as u32;
            self.burst_remaining = len.saturating_sub(1);
            self.burst_dropped += 1;
            return LinkDelivery::DropBurst;
        }
        if self.cfg.random_loss_prob > 0.0 && rng.chance(self.cfg.random_loss_prob) {
            self.random_dropped += 1;
            return LinkDelivery::DropRandom;
        }

        let jit = self.cfg.jitter.sample_us(rng);
        let spike_active = self.is_awdl0_spike_at(send_true_us);
        let spike_add = if spike_active {
            self.spike_hits += 1;
            if self.cfg.awdl0_asymmetric {
                self.cfg.awdl0_spike_rtt_us
            } else {
                self.cfg.awdl0_spike_rtt_us / 2
            }
        } else {
            0
        };

        self.delivered_count += 1;
        LinkDelivery::Deliver {
            delay_us: i64::from(self.cfg.base_one_way_us) + i64::from(jit) + i64::from(spike_add),
            spike_active,
        }
    }

    /// Samples a bidirectional clock probe `(d_fwd_us, dwell_us, d_back_us)`.
    /// Returns `None` if the link is down or the probe is dropped.
    pub fn sample_probe_trip(
        &mut self,
        send_true_us: i64,
        force_awdl0_spike: bool,
        rng: &mut SplitMix64,
    ) -> Option<(i64, i64, i64)> {
        if self.cfg.link_down {
            self.down_dropped += 1;
            return None;
        }
        if self.cfg.random_loss_prob > 0.0 && rng.chance(self.cfg.random_loss_prob) {
            self.random_dropped += 1;
            return None;
        }
        let fwd_jit = self.cfg.jitter.sample_us(rng);
        let back_jit = self.cfg.jitter.sample_us(rng);
        let dwell = rng.range_i64(5, 25);
        let spike = force_awdl0_spike || self.is_awdl0_spike_at(send_true_us);
        let (fwd_spike, back_spike) = if spike {
            self.spike_hits += 1;
            if self.cfg.awdl0_asymmetric {
                (self.cfg.awdl0_spike_rtt_us, 0)
            } else {
                let half = self.cfg.awdl0_spike_rtt_us / 2;
                (half, self.cfg.awdl0_spike_rtt_us - half)
            }
        } else {
            (0, 0)
        };
        let d_fwd = i64::from(self.cfg.base_one_way_us) + i64::from(fwd_jit) + i64::from(fwd_spike);
        let d_back =
            i64::from(self.cfg.base_one_way_us) + i64::from(back_jit) + i64::from(back_spike);
        Some((d_fwd, dwell, d_back))
    }
}

// ---------------------------------------------------------------------------
// Chronological Discrete-Event Delivery Queue
// ---------------------------------------------------------------------------

struct ScheduledItem<T> {
    deliver_at_us: i64,
    seq: u64,
    payload: T,
}

impl<T> PartialEq for ScheduledItem<T> {
    fn eq(&self, other: &Self) -> bool {
        self.deliver_at_us == other.deliver_at_us && self.seq == other.seq
    }
}

impl<T> Eq for ScheduledItem<T> {}

impl<T> PartialOrd for ScheduledItem<T> {
    fn partial_cmp(&self, other: &Self) -> Option<CmpOrdering> {
        Some(self.cmp(other))
    }
}

impl<T> Ord for ScheduledItem<T> {
    fn cmp(&self, other: &Self) -> CmpOrdering {
        // Reverse order for min-heap behavior (earliest timestamp popped first).
        other
            .deliver_at_us
            .cmp(&self.deliver_at_us)
            .then_with(|| other.seq.cmp(&self.seq))
    }
}

/// Fast deterministic chronological priority queue for simulated in-flight packets.
pub struct SimEventQueue<T> {
    heap: BinaryHeap<ScheduledItem<T>>,
    next_seq: u64,
}

impl<T> Default for SimEventQueue<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> SimEventQueue<T> {
    pub fn new() -> Self {
        Self {
            heap: BinaryHeap::new(),
            next_seq: 0,
        }
    }

    pub fn push(&mut self, deliver_at_us: i64, payload: T) {
        let seq = self.next_seq;
        self.next_seq = self.next_seq.wrapping_add(1);
        self.heap.push(ScheduledItem {
            deliver_at_us,
            seq,
            payload,
        });
    }

    pub fn pop_due(&mut self, now_us: i64) -> Option<(i64, T)> {
        if let Some(top) = self.heap.peek() {
            if top.deliver_at_us <= now_us {
                let item = self.heap.pop()?;
                return Some((item.deliver_at_us, item.payload));
            }
        }
        None
    }

    pub fn len(&self) -> usize {
        self.heap.len()
    }

    pub fn is_empty(&self) -> bool {
        self.heap.is_empty()
    }

    pub fn clear(&mut self) {
        self.heap.clear();
    }
}

// ---------------------------------------------------------------------------
// Deterministic Acoustic / Signal Measurement Utilities
// ---------------------------------------------------------------------------

/// Computes nearest-rank percentile `pct` (e.g. `99.0` for P99) on a non-empty mutable slice.
pub fn percentile_i64(values: &mut [i64], pct: f64) -> i64 {
    assert!(!values.is_empty(), "percentile requires non-empty slice");
    values.sort_unstable();
    let rank = ((values.len() as f64) * (pct / 100.0)).ceil() as usize;
    let idx = rank.saturating_sub(1).min(values.len() - 1);
    values[idx]
}

/// Converts linear amplitude ratio to dBFS (clamped at `-200.0 dBFS` for zeros).
#[inline]
pub fn linear_to_dbfs(amp: f64) -> f64 {
    if amp <= 1.0e-10 {
        -200.0
    } else {
        20.0 * amp.log10()
    }
}

/// Cross-correlates `reference[start..end]` against `signal` over lags `[-max_lag, +max_lag]`
/// and returns `(sub_sample_lag, peak_corr)` where positive lag means `signal` arrives LATER
/// than `reference`. Uses 3-point parabolic interpolation for sub-sample precision.
pub fn cross_correlate_sub_sample_lag(
    reference: &[f32],
    signal: &[f32],
    start: usize,
    window_len: usize,
    max_lag: isize,
) -> (f64, f64) {
    let ref_end = (start + window_len).min(reference.len());
    let len = ref_end.saturating_sub(start);
    if len == 0 || signal.is_empty() {
        return (0.0, 0.0);
    }

    let mut scores = Vec::with_capacity((max_lag * 2 + 1) as usize);
    let mut best_idx = 0usize;
    let mut best_score = f64::NEG_INFINITY;

    for (k, lag) in (-max_lag..=max_lag).enumerate() {
        let mut dot = 0.0f64;
        let mut e_ref = 0.0f64;
        let mut e_sig = 0.0f64;
        for i in 0..len {
            let r_idx = start + i;
            let s_idx = r_idx as isize + lag;
            if s_idx < 0 || s_idx as usize >= signal.len() {
                continue;
            }
            let r = reference[r_idx] as f64;
            let s = signal[s_idx as usize] as f64;
            dot += r * s;
            e_ref += r * r;
            e_sig += s * s;
        }
        let denom = (e_ref * e_sig).sqrt().max(1.0e-12);
        let corr = dot / denom;
        scores.push(corr);
        if corr > best_score {
            best_score = corr;
            best_idx = k;
        }
    }

    let frac = if best_idx > 0 && best_idx + 1 < scores.len() {
        let ym1 = scores[best_idx - 1];
        let y0 = scores[best_idx];
        let yp1 = scores[best_idx + 1];
        let denom = ym1 - 2.0 * y0 + yp1;
        if denom.abs() > 1.0e-12 {
            (0.5 * (ym1 - yp1) / denom).clamp(-0.5, 0.5)
        } else {
            0.0
        }
    } else {
        0.0
    };

    ((-max_lag + best_idx as isize) as f64 + frac, best_score)
}

/// Evaluates peak discrete harmonic-oscillator notch residual across `samples[range]`:
/// for a pure sinusoid of frequency `freq_hz` sampled at `sample_rate_hz`,
/// `r[n] = s[n] - 2*cos(2*pi*f/fs)*s[n-1] + s[n-2] == 0`.
/// Any click, step discontinuity, or phase pop stands out sharply above `-60 dBFS` (`0.001`).
pub fn max_sine_click_residual(samples: &[f32], freq_hz: f64, sample_rate_hz: f64) -> f32 {
    if samples.len() < 3 {
        return 0.0;
    }
    let coeff = (2.0 * (TAU * freq_hz / sample_rate_hz).cos()) as f32;
    let mut max_res = 0.0f32;
    for i in 2..samples.len() {
        let res = (samples[i] - coeff * samples[i - 1] + samples[i - 2]).abs();
        if res > max_res {
            max_res = res;
        }
    }
    max_res
}
