#![forbid(unsafe_code)]

//! M2 Unified Microsecond Multi-Node Clock Synchronization Engine (RUST_CORE_SPEC §4).

pub mod election;
pub mod hull;
pub mod kalman;
pub mod wire;

use arc_swap::ArcSwap;
pub use election::{
    ElectionDecision, ElectionReason, FAILOVER_TIMEOUT_US, HOLDOVER_DRIFT_US_PER_SEC,
    HOLDOVER_ENTER_US, HOLDOVER_MAX_US, MAX_TOTAL_SLOPE_PPB, PARTITION_HARD_ALIGN_THRESHOLD_US,
    PLANNED_HANDOVER_MAX_UNCERTAINTY_US, PLANNED_HANDOVER_STABILITY_US,
    SLEW_CONVERGED_THRESHOLD_US, SLEW_MAX_RATE_PPB, SLEW_TIME_CONSTANT_US,
};
pub use hull::{
    HullBounds, HullSolveResult, ValidatedSample, BOOTSTRAP_MAX_VALID_RTT_US,
    DEFAULT_MAX_VALID_RTT_US, DISCONTINUITY_KEEP_RECENT, MAX_ALPHA_PPM, MAX_REMOTE_DWELL_US,
    SPIKE_ADDITIVE_SLACK_US, WINDOW_CAPACITY,
};
pub use kalman::{
    ClockEstimator, EstimatorMode, UpdateOutcome, COLD_START_MIN_SAMPLES, COLD_START_MIN_SPAN_US,
    HIGH_JITTER_THRESHOLD_US, INITIAL_ALPHA_VAR, INNOVATION_GATE_SIGMA_SQ, MAX_CONSECUTIVE_REJECTS,
    PROBE_INTERVAL_COLD_START_US, PROBE_INTERVAL_HIGH_JITTER_US, PROBE_INTERVAL_STEADY_FAST_US,
    PROBE_INTERVAL_STEADY_IDLE_US, Q_ALPHA, Q_THETA,
};
use midisplay_proto::{HostId, HostShortId};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::sync::Arc;
pub use wire::{
    Mdc1ProbeBody, WireError, MDC1_BODY_SIZE, MDC1_FRAME_SIZE, MDC1_MAGIC, MDC1_TAG_SIZE,
};

/// Minimum allowed clock uncertainty bound in microseconds.
pub const MIN_UNCERTAINTY_US: u32 = 250;
/// Maximum allowed clock uncertainty bound in microseconds.
pub const MAX_UNCERTAINTY_US: u32 = 4_000;
/// Maximum allowed frequency skew magnitude in parts-per-billion (±250 ppm).
pub const MAX_SKEW_PPB: i32 = 250_000;

/// ClockSnapshot flag: synchronized to an active reference axis.
pub const CLOCK_FLAG_SYNCHRONIZED: u32 = 1 << 0;
/// ClockSnapshot flag: local node is the active reference clock leader.
pub const CLOCK_FLAG_IS_LEADER: u32 = 1 << 1;
/// ClockSnapshot flag: running in holdover extrapolation mode.
pub const CLOCK_FLAG_HOLDOVER: u32 = 1 << 2;
/// ClockSnapshot flag: actively slewing toward a new target offset.
pub const CLOCK_FLAG_SLEWING: u32 = 1 << 3;
/// ClockSnapshot flag: an epoch transition is pending acknowledgement.
pub const CLOCK_FLAG_EPOCH_PENDING: u32 = 1 << 4;

/// Unified timeline timestamp in microseconds (leader clock axis).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(transparent)]
pub struct UnifiedTimestampUs(pub i64);

/// POD clock snapshot (40 bytes, align 8) shared lock-free with RT consumers.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClockSnapshot {
    pub epoch_id: u32,
    pub leader_short_id: u32,
    pub flags: u32,
    pub uncertainty_us: u32,
    pub local_ref_us: i64,
    pub unified_ref_us: i64,
    pub skew_ppb: i32,
    pub generation: u32,
}

const _: () = assert!(core::mem::size_of::<ClockSnapshot>() == 40);
const _: () = assert!(core::mem::align_of::<ClockSnapshot>() == 8);

const fn div_round_i128(num: i128, den: i128) -> i128 {
    if num >= 0 {
        (num + den / 2) / den
    } else {
        (num - den / 2) / den
    }
}

const fn clamp_skew_ppb(skew_ppb: i32) -> i32 {
    if skew_ppb > MAX_SKEW_PPB {
        MAX_SKEW_PPB
    } else if skew_ppb < -MAX_SKEW_PPB {
        -MAX_SKEW_PPB
    } else {
        skew_ppb
    }
}

const fn clamp_uncertainty_us(uncertainty_us: u32) -> u32 {
    if uncertainty_us < MIN_UNCERTAINTY_US {
        MIN_UNCERTAINTY_US
    } else if uncertainty_us > MAX_UNCERTAINTY_US {
        MAX_UNCERTAINTY_US
    } else {
        uncertainty_us
    }
}

impl ClockSnapshot {
    pub const SYNCHRONIZED: u32 = CLOCK_FLAG_SYNCHRONIZED;
    pub const IS_LEADER: u32 = CLOCK_FLAG_IS_LEADER;
    pub const HOLDOVER: u32 = CLOCK_FLAG_HOLDOVER;
    pub const SLEWING: u32 = CLOCK_FLAG_SLEWING;
    pub const EPOCH_PENDING: u32 = CLOCK_FLAG_EPOCH_PENDING;

    /// Projects local monotonic microseconds onto the unified timeline using `i128` math.
    #[inline]
    pub const fn local_to_unified_us(&self, local_us: i64) -> UnifiedTimestampUs {
        let skew = clamp_skew_ppb(self.skew_ppb) as i128;
        let delta = (local_us as i128) - (self.local_ref_us as i128);
        let corr = div_round_i128(delta * skew, 1_000_000_000i128);
        let unified = (self.unified_ref_us as i128) + delta + corr;
        UnifiedTimestampUs(unified as i64)
    }

    /// Inverse projection from unified timeline back to local monotonic microseconds (<= 1 us error).
    #[inline]
    pub const fn unified_to_local_us(&self, u: UnifiedTimestampUs) -> i64 {
        let skew = clamp_skew_ppb(self.skew_ppb) as i128;
        let du = (u.0 as i128) - (self.unified_ref_us as i128);
        let den = 1_000_000_000i128 + skew;
        let delta = div_round_i128(du * 1_000_000_000i128, den);
        ((self.local_ref_us as i128) + delta) as i64
    }

    /// Returns frequency skew in parts-per-million.
    #[inline]
    pub fn skew_ppm(&self) -> f64 {
        self.skew_ppb as f64 / 1000.0
    }

    /// Returns clamped residual uncertainty in microseconds.
    #[inline]
    pub const fn uncertainty_us(&self) -> u32 {
        self.uncertainty_us
    }
}

/// Identifier for the platform monotonic clock backend.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ClockSourceId {
    MachContinuous,
    Qpc,
    MonotonicRaw,
    BootTime,
    Virtual,
}

/// Platform hardware event timestamp variants for bridging into local monotonic microseconds.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HwEventTimestamp {
    MachAbsoluteNs { ev_ns: u64, abs_now_ns: u64 },
    QpcTicks { ticks: i64, freq_hz: i64 },
    HookTickMs32 { hook_ms: u32, now_ms: u32 },
    MonotonicNs { ev_ns: u64, mono_now_ns: u64 },
}

/// Sans-IO monotonic clock source injected by host FFI or simulation harness.
pub trait MonotonicClockSource: Send + Sync + 'static {
    fn now_us(&self) -> i64;
    fn source_id(&self) -> ClockSourceId;
    fn resolution_ns(&self) -> u32;
    fn counts_suspend(&self) -> bool;
    fn hw_event_to_mono_us(&self, hw: HwEventTimestamp, now_us: i64) -> i64;
}

/// Probe transport path selector.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ProbePath {
    UdpMdc1,
    TcpKvm0x35,
}

/// Inline clock probe payload (`0x35` / `MDC1`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockProbe {
    pub kind: u8,
    pub t1_us: i64,
    pub t2_us: i64,
    pub t3_us: i64,
}

/// Completed 4-timestamp clock probe sample.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ProbeSample {
    pub t1_us: i64,
    pub t2_us: i64,
    pub t3_us: i64,
    pub t4_us: i64,
}

impl ProbeSample {
    /// Round-trip network delay `(t4 - t1) - (t3 - t2)` in microseconds.
    #[inline]
    pub const fn rtt_us(&self) -> i64 {
        (self.t4_us - self.t1_us) - (self.t3_us - self.t2_us)
    }

    /// Estimated clock offset `peer - local` in microseconds.
    #[inline]
    pub const fn offset_us(&self) -> i64 {
        ((self.t2_us - self.t1_us) + (self.t3_us - self.t4_us)) / 2
    }
}

/// Leader epoch announcement (`0x36 ClockEpochAnnounce`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EpochAnnounce {
    pub epoch_id: u32,
    pub leader_short_id: HostShortId,
    pub base_epoch_offset_us: i64,
}

/// Clock status transition notification.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ClockStatus {
    Synchronized,
    Holdover,
    Discontinuity,
}

/// High-level operating mode of `UnifiedClockEngine`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ClockMode {
    Leader,
    Synchronized,
    Holdover,
    FreeRunning,
}

/// Sans-IO side effects emitted by `UnifiedClockEngine`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ClockEffect {
    SendProbe {
        peer: HostShortId,
        path: ProbePath,
        ping: ClockProbe,
    },
    BroadcastEpoch(EpochAnnounce),
    SendEpochAck {
        to: HostShortId,
    },
    ArmTimer {
        at_us: i64,
    },
    Status(ClockStatus),
}

/// Per-peer RTT / jitter summary exported to M7 Sync Playout budget calculator.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PathStats {
    pub rtt_min_us: u32,
    pub rtt_p99_us: u32,
    pub jitter_rfc3550_us: u32,
}

/// Configuration parameters for `UnifiedClockEngine`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockConfig {
    pub probe_interval_us: i64,
    pub max_valid_rtt_us: i64,
}

impl Default for ClockConfig {
    fn default() -> Self {
        Self {
            probe_interval_us: 500_000,
            max_valid_rtt_us: DEFAULT_MAX_VALID_RTT_US,
        }
    }
}

/// Election descriptor for a node participating in M2 reference clock election.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NodeClockDescriptor {
    pub host_id: HostId,
    pub short_id: HostShortId,
    /// macOS = 0, Windows = 1, Linux = 2, OHOS = 3.
    pub os_clock_tier: u8,
    /// 0 = AC+wired, 1 = default/v2, 2 = battery+Wi-Fi/phone.
    pub boot_stability_class: u8,
}

impl NodeClockDescriptor {
    /// Deterministic rank tuple (smaller is better, RUST_CORE_SPEC §4.1).
    pub fn rank_key(&self) -> (u8, u8, &str) {
        (
            self.os_clock_tier,
            self.boot_stability_class,
            self.host_id.as_str(),
        )
    }
}

/// Lock-free read handle for RT audio & KVM consumers (`ArcSwap`-backed, zero unsafe, zero alloc).
#[derive(Clone)]
pub struct ClockReader {
    shared: Arc<ArcSwap<ClockSnapshot>>,
}

impl ClockReader {
    #[inline]
    pub fn snapshot(&self) -> ClockSnapshot {
        **self.shared.load()
    }

    #[inline]
    pub fn local_to_unified_us(&self, local_us: i64) -> UnifiedTimestampUs {
        self.snapshot().local_to_unified_us(local_us)
    }

    #[inline]
    pub fn unified_to_local_us(&self, u: UnifiedTimestampUs) -> i64 {
        self.snapshot().unified_to_local_us(u)
    }
}

#[derive(Clone, Debug)]
struct PeerClockState {
    window: hull::SampleWindow,
    last_offset_us: i64,
}

/// Production M2 unified microsecond multi-node clock synchronization engine.
pub struct UnifiedClockEngine {
    cfg: ClockConfig,
    clock: Arc<dyn MonotonicClockSource>,
    me: NodeClockDescriptor,
    shared: Arc<ArcSwap<ClockSnapshot>>,
    current: ClockSnapshot,
    election: election::LeaderElection,
    peers: BTreeMap<HostShortId, PeerClockState>,
    leader_window: hull::SampleWindow,
    leader_estimator: kalman::ClockEstimator,
    last_hull: Option<HullBounds>,
    alpha_hat_ppb: i32,
    sigma_ppb: i32,
    has_synced_once: bool,
    slewing: bool,
    leader_base_epoch_offset_us: i64,
    chain_uncertainty_us: u32,
    last_leader_probe_us: Option<i64>,
    holdover_started_us: Option<i64>,
    holdover_base_uncertainty_us: u32,
    free_running: bool,
    next_probe_due_us: i64,
    reseed_count: u64,
    discontinuity_count: u64,
    pending_effects: Vec<ClockEffect>,
}

impl UnifiedClockEngine {
    /// Constructs a new `UnifiedClockEngine` paired with its lock-free `ClockReader`.
    pub fn new(
        cfg: ClockConfig,
        clock: Arc<dyn MonotonicClockSource>,
        me: NodeClockDescriptor,
    ) -> (Self, ClockReader) {
        let now = clock.now_us();
        let initial = ClockSnapshot {
            epoch_id: 1,
            leader_short_id: me.short_id.get(),
            flags: CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_IS_LEADER,
            uncertainty_us: MIN_UNCERTAINTY_US,
            local_ref_us: now,
            unified_ref_us: now,
            skew_ppb: 0,
            generation: 1,
        };
        let shared = Arc::new(ArcSwap::from_pointee(initial));
        let reader = ClockReader {
            shared: Arc::clone(&shared),
        };
        let election = election::LeaderElection::new(me.clone(), now);
        let engine = Self {
            cfg,
            clock,
            me,
            shared,
            current: initial,
            election,
            peers: BTreeMap::new(),
            leader_window: hull::SampleWindow::new(),
            leader_estimator: kalman::ClockEstimator::new(),
            last_hull: None,
            alpha_hat_ppb: 0,
            sigma_ppb: 0,
            has_synced_once: false,
            slewing: false,
            leader_base_epoch_offset_us: 0,
            chain_uncertainty_us: 0,
            last_leader_probe_us: None,
            holdover_started_us: None,
            holdover_base_uncertainty_us: MIN_UNCERTAINTY_US,
            free_running: false,
            next_probe_due_us: now,
            reseed_count: 0,
            discontinuity_count: 0,
            pending_effects: Vec::new(),
        };
        (engine, reader)
    }

    fn publish(&mut self) {
        self.current.skew_ppb = clamp_skew_ppb(self.current.skew_ppb);
        self.current.uncertainty_us = clamp_uncertainty_us(self.current.uncertainty_us);
        self.current.generation = self.current.generation.saturating_add(1);
        self.shared.store(Arc::new(self.current));
    }

    fn reset_leader_tracking(&mut self) {
        self.leader_window.clear();
        self.leader_estimator.reset();
        self.last_hull = None;
        self.last_leader_probe_us = None;
        self.holdover_started_us = None;
        self.free_running = false;
    }

    fn transition_to_leader(
        &mut self,
        now_us: i64,
        new_leader: &NodeClockDescriptor,
        announce_if_self: bool,
    ) {
        // Theorem 4.1 continuity: preserve unified value at handover instant (0 us jump).
        let continuous_unified = self.current.local_to_unified_us(now_us).0;
        let is_leader = new_leader.short_id == self.me.short_id;

        self.current.epoch_id = self.current.epoch_id.saturating_add(1);
        self.current.leader_short_id = new_leader.short_id.get();
        self.current.local_ref_us = now_us;
        self.current.unified_ref_us = continuous_unified;
        self.reset_leader_tracking();

        if is_leader {
            let base_offset = continuous_unified.saturating_sub(now_us);
            self.leader_base_epoch_offset_us = base_offset;
            self.alpha_hat_ppb = 0;
            self.sigma_ppb = 0;
            self.slewing = false;
            self.current.skew_ppb = 0;
            self.current.uncertainty_us = MIN_UNCERTAINTY_US;
            self.current.flags = CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_IS_LEADER;
            if announce_if_self {
                self.pending_effects
                    .push(ClockEffect::BroadcastEpoch(EpochAnnounce {
                        epoch_id: self.current.epoch_id,
                        leader_short_id: self.me.short_id,
                        base_epoch_offset_us: base_offset,
                    }));
            }
        } else {
            self.leader_base_epoch_offset_us = 0;
            self.sigma_ppb = 0;
            self.slewing = true;
            self.current.flags = CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_SLEWING;
            self.next_probe_due_us = now_us;
        }
        self.publish();
    }

    fn new_empty_q() -> [ValidatedSample; WINDOW_CAPACITY] {
        [ValidatedSample {
            tau_us: 0,
            theta_us: 0,
            rtt_us: 0,
            dwell_us: 0,
        }; WINDOW_CAPACITY]
    }

    /// Updates live cluster membership and deterministically elects the reference leader
    /// with 3 s failover and 30 s + `<= 1 ms` planned handover hysteresis.
    pub fn on_membership(&mut self, now_us: i64, live: &[NodeClockDescriptor]) {
        if let ElectionDecision::Elect { new_leader, .. } =
            self.election.on_membership(now_us, live)
        {
            self.transition_to_leader(now_us, &new_leader, true);
        }
    }

    /// Records a peer's observed clock uncertainty (µs) for planned handover gating.
    pub fn update_peer_uncertainty(&mut self, peer: HostShortId, uncertainty_us: u32, now_us: i64) {
        self.election
            .record_peer_uncertainty(peer, uncertainty_us, now_us);
    }

    /// Sets upstream relayed uncertainty `ε_chain` (µs) added to the convex hull bound.
    pub fn set_chain_uncertainty_us(&mut self, chain_uncertainty_us: u32) {
        self.chain_uncertainty_us = chain_uncertainty_us.min(MAX_UNCERTAINTY_US);
    }

    /// Ingests a completed 4-timestamp probe reply, updating convex hull, WLS/Kalman,
    /// offset, skew, uncertainty, and Theorem 4.1 slew rate.
    pub fn on_probe_reply(&mut self, from: HostShortId, s: ProbeSample) {
        let peer_empty = self
            .peers
            .get(&from)
            .map_or(true, |p| p.window.is_empty());
        let leader_empty = self.leader_window.is_empty();
        let is_leader_path = from.get() == self.current.leader_short_id
            || (self.current.flags & CLOCK_FLAG_IS_LEADER) == 0;
        let window_empty_for_gate = if is_leader_path {
            peer_empty || leader_empty
        } else {
            peer_empty
        };

        let Some(validated) =
            hull::validate_sample(s, window_empty_for_gate, self.cfg.max_valid_rtt_us)
        else {
            return;
        };

        // Always update per-peer window and PathStats.
        let peer_entry = self.peers.entry(from).or_insert_with(|| PeerClockState {
            window: hull::SampleWindow::new(),
            last_offset_us: validated.theta_us,
        });
        peer_entry.window.push(validated);
        peer_entry.last_offset_us = validated.theta_us;

        if !is_leader_path {
            if let HullSolveResult::Bounds(pb) = peer_entry.window.solve_hull(s.t4_us, 0) {
                self.election
                    .record_peer_uncertainty(from, pb.uncertainty_us, s.t4_us);
            }
            return;
        }

        // Reject >200 ms non-bootstrap samples if the leader window is already populated.
        if !self.leader_window.is_empty() && (validated.rtt_us as i64) > self.cfg.max_valid_rtt_us {
            return;
        }

        let is_spike = self.leader_window.push(validated);
        self.last_leader_probe_us = Some(s.t4_us);
        self.election.mark_leader_alive(s.t4_us);
        if is_spike {
            // Spike filtered out of Q; tighten cadence without disturbing state or Kalman.
            self.next_probe_due_us = s.t4_us.saturating_add(self.next_probe_interval_us());
            return;
        }

        let mut q_buf = Self::new_empty_q();
        let (q_len, rtt_min_us) = self.leader_window.filter_q_into(&mut q_buf);
        let hull_res = hull::solve_hull_from_sorted_q(
            &q_buf[..q_len],
            rtt_min_us,
            s.t4_us,
            self.chain_uncertainty_us,
        );

        let hull = match hull_res {
            HullSolveResult::Empty => return,
            HullSolveResult::Discontinuity => {
                self.discontinuity_count = self.discontinuity_count.saturating_add(1);
                self.leader_window.retain_most_recent(DISCONTINUITY_KEEP_RECENT);
                self.leader_estimator.reset();
                let (rq_len, rrtt_min) = self.leader_window.filter_q_into(&mut q_buf);
                if let HullSolveResult::Bounds(rb) = hull::solve_hull_from_sorted_q(
                    &q_buf[..rq_len],
                    rrtt_min,
                    s.t4_us,
                    self.chain_uncertainty_us,
                ) {
                    self.leader_estimator
                        .update_cold_start(&q_buf[..rq_len], &rb, s.t4_us);
                    self.last_hull = Some(rb);
                } else {
                    self.last_hull = None;
                }
                self.next_probe_due_us = s.t4_us.saturating_add(PROBE_INTERVAL_COLD_START_US);
                self.pending_effects
                    .push(ClockEffect::Status(ClockStatus::Discontinuity));
                return;
            }
            HullSolveResult::Bounds(b) => b,
        };

        // Run WLS cold start or steady-state 2-state Kalman update.
        match self.leader_estimator.mode() {
            EstimatorMode::ColdStartWls => {
                self.leader_estimator
                    .update_cold_start(&q_buf[..q_len], &hull, s.t4_us);
            }
            EstimatorMode::SteadyKalman => {
                match self.leader_estimator.update_steady(validated, &hull) {
                    UpdateOutcome::Updated => {}
                    UpdateOutcome::GatedOut => {
                        self.next_probe_due_us =
                            s.t4_us.saturating_add(self.next_probe_interval_us());
                        return;
                    }
                    UpdateOutcome::NeedReseed => {
                        self.reseed_count = self.reseed_count.saturating_add(1);
                        self.leader_window
                            .retain_most_recent(DISCONTINUITY_KEEP_RECENT);
                        let (rq_len, rrtt_min) = self.leader_window.filter_q_into(&mut q_buf);
                        if let HullSolveResult::Bounds(rb) = hull::solve_hull_from_sorted_q(
                            &q_buf[..rq_len],
                            rrtt_min,
                            s.t4_us,
                            self.chain_uncertainty_us,
                        ) {
                            self.leader_estimator
                                .reseed_from_wls(&q_buf[..rq_len], &rb, s.t4_us);
                            self.last_hull = Some(rb);
                        } else {
                            self.leader_estimator.reset();
                            self.last_hull = None;
                        }
                        self.next_probe_due_us =
                            s.t4_us.saturating_add(PROBE_INTERVAL_COLD_START_US);
                        self.pending_effects
                            .push(ClockEffect::Status(ClockStatus::Discontinuity));
                        return;
                    }
                }
            }
        }

        // Clear holdover / free-running after a valid non-spike leader sample updates state.
        self.holdover_started_us = None;
        self.free_running = false;
        self.last_hull = Some(hull);
        self.election
            .record_peer_uncertainty(from, hull.uncertainty_us, s.t4_us);
        self.election
            .record_peer_uncertainty(self.me.short_id, hull.uncertainty_us, s.t4_us);

        let alpha_hat_ppb = (self.leader_estimator.alpha_ppm() * 1000.0)
            .round()
            .clamp(-MAX_SKEW_PPB as f64, MAX_SKEW_PPB as f64) as i32;
        let est_theta = self
            .leader_estimator
            .predict_offset_rounded_us(s.t4_us)
            .unwrap_or(validated.theta_us);
        let anchor_local = s.t4_us.max(self.current.local_ref_us);
        let forward_dt = anchor_local.saturating_sub(s.t4_us);
        let target_offset_at_sample = est_theta.saturating_add(self.leader_base_epoch_offset_us);
        let target_theta_at_anchor = if forward_dt > 0 {
            let drift = div_round_i128(
                (forward_dt as i128) * (alpha_hat_ppb as i128),
                1_000_000_000i128,
            ) as i64;
            target_offset_at_sample.saturating_add(drift)
        } else {
            target_offset_at_sample
        };

        if !self.has_synced_once {
            // Initial lock snaps directly to the leader timeline before slewing applies.
            self.current.local_ref_us = anchor_local;
            self.current.unified_ref_us = anchor_local.saturating_add(target_theta_at_anchor);
            self.alpha_hat_ppb = alpha_hat_ppb;
            self.sigma_ppb = 0;
            self.slewing = false;
            self.has_synced_once = true;
        } else {
            // Theorem 4.1 continuity: freeze current unified time and converge at |σ| <= 200 ppm.
            let u_at_anchor = self.current.local_to_unified_us(anchor_local).0;
            let current_theta = u_at_anchor.saturating_sub(anchor_local);
            let err = target_theta_at_anchor.saturating_sub(current_theta);
            self.alpha_hat_ppb = alpha_hat_ppb;
            self.sigma_ppb = election::compute_slew_ppb(err);
            self.slewing = err.abs() > SLEW_CONVERGED_THRESHOLD_US;
            self.current.local_ref_us = anchor_local;
            self.current.unified_ref_us = u_at_anchor;
        }

        self.current.skew_ppb = clamp_skew_ppb(self.alpha_hat_ppb.saturating_add(self.sigma_ppb));
        self.current.uncertainty_us = clamp_uncertainty_us(hull.uncertainty_us);
        let mut flags = (self.current.flags & !(CLOCK_FLAG_HOLDOVER | CLOCK_FLAG_EPOCH_PENDING))
            | CLOCK_FLAG_SYNCHRONIZED;
        if self.slewing {
            flags |= CLOCK_FLAG_SLEWING;
        } else {
            flags &= !CLOCK_FLAG_SLEWING;
        }
        self.current.flags = flags;

        if let Some(p) = self.peers.get_mut(&from) {
            p.last_offset_us = est_theta;
        }
        self.next_probe_due_us = s.t4_us.saturating_add(self.next_probe_interval_us());
        self.publish();
        self.pending_effects
            .push(ClockEffect::Status(ClockStatus::Synchronized));
    }

    /// Zero-allocation inline probe response helper.
    #[inline]
    pub fn on_probe_request(&self, ping: &ClockProbe, t2_us: i64) -> ClockProbe {
        ClockProbe {
            kind: ping.kind.saturating_add(1),
            t1_us: ping.t1_us,
            t2_us,
            t3_us: self.clock.now_us().max(t2_us),
        }
    }

    /// Handles an incoming `0x36 ClockEpochAnnounce` with Theorem 4.1 continuity preservation
    /// and `(epoch_id, -Rank)` partition-merge tie-breaking.
    pub fn on_epoch_announce(&mut self, now_us: i64, a: EpochAnnounce) {
        if !self
            .election
            .should_accept_epoch(self.current.epoch_id, a.epoch_id, a.leader_short_id)
        {
            return;
        }
        let continuous_unified = self.current.local_to_unified_us(now_us).0;
        self.election
            .adopt_announced_leader(a.leader_short_id, now_us);
        self.reset_leader_tracking();

        self.current.epoch_id = a.epoch_id;
        self.current.leader_short_id = a.leader_short_id.get();
        self.current.local_ref_us = now_us;
        self.current.unified_ref_us = continuous_unified;
        self.leader_base_epoch_offset_us = a.base_epoch_offset_us;

        if a.leader_short_id == self.me.short_id {
            self.alpha_hat_ppb = 0;
            self.sigma_ppb = 0;
            self.slewing = false;
            self.current.skew_ppb = 0;
            self.current.flags = CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_IS_LEADER;
        } else {
            self.sigma_ppb = 0;
            self.slewing = true;
            self.current.flags = CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_SLEWING;
            self.next_probe_due_us = now_us;
            self.pending_effects.push(ClockEffect::SendEpochAck {
                to: a.leader_short_id,
            });
        }
        self.publish();
    }

    /// Handles OS wake-from-sleep: clears probe history, resets estimator & stability timers,
    /// and re-enters fast cold-start convergence (`100 ms`).
    pub fn on_resume(&mut self, now_us: i64) {
        self.peers.clear();
        self.reset_leader_tracking();
        self.election.on_resume(now_us);
        self.has_synced_once = false;
        self.leader_base_epoch_offset_us = 0;
        self.alpha_hat_ppb = 0;
        self.sigma_ppb = 0;
        self.slewing = false;
        self.next_probe_due_us = now_us;
        self.current.local_ref_us = now_us;
        self.current.unified_ref_us = now_us;
        self.current.skew_ppb = 0;
        self.current.uncertainty_us = MAX_UNCERTAINTY_US;
        self.current.flags = CLOCK_FLAG_HOLDOVER;
        self.publish();
        self.pending_effects
            .push(ClockEffect::Status(ClockStatus::Holdover));
    }

    /// Returns the adaptive probe interval in microseconds:
    /// - Cold start: `100 ms`
    /// - High jitter / spike / recent innovation reject: `250 ms`
    /// - Steady filling: `500 ms`
    /// - Steady tight lock: `1_000 ms`
    #[inline]
    pub fn next_probe_interval_us(&self) -> i64 {
        let q_count = self.last_hull.map_or(0, |h| h.q_count);
        kalman::next_probe_interval_us(
            self.leader_estimator.mode(),
            q_count,
            self.leader_window.jitter_us(),
            self.current.uncertainty_us,
            self.leader_window.last_sample_was_spike(),
            self.leader_estimator.consecutive_rejects(),
        )
    }

    /// Drives holdover/free-running timers, emits scheduled probes, drains pending Sans-IO
    /// side effects, and arms the next wakeup timer.
    pub fn poll(&mut self, now_us: i64, out: &mut Vec<ClockEffect>) {
        if (self.current.flags & CLOCK_FLAG_IS_LEADER) == 0 {
            if let Some(last_probe) = self.last_leader_probe_us {
                let silence = now_us.saturating_sub(last_probe);
                if silence >= HOLDOVER_ENTER_US {
                    let mut should_publish = false;
                    if self.holdover_started_us.is_none() {
                        let anchor_u = self.current.local_to_unified_us(now_us).0;
                        self.current.local_ref_us = now_us;
                        self.current.unified_ref_us = anchor_u;
                        self.sigma_ppb = 0;
                        self.slewing = false;
                        self.current.skew_ppb = clamp_skew_ppb(self.alpha_hat_ppb);
                        self.holdover_started_us =
                            Some(last_probe.saturating_add(HOLDOVER_ENTER_US));
                        self.holdover_base_uncertainty_us = self.current.uncertainty_us;
                        self.current.flags = (self.current.flags & !CLOCK_FLAG_SLEWING)
                            | CLOCK_FLAG_HOLDOVER;
                        self.pending_effects
                            .push(ClockEffect::Status(ClockStatus::Holdover));
                        should_publish = true;
                    }

                    let elapsed_hold = now_us.saturating_sub(self.holdover_started_us.unwrap());
                    if elapsed_hold >= HOLDOVER_MAX_US {
                        if !self.free_running {
                            self.free_running = true;
                            self.current.flags = (self.current.flags & !CLOCK_FLAG_SYNCHRONIZED)
                                | CLOCK_FLAG_HOLDOVER;
                            self.current.uncertainty_us = MAX_UNCERTAINTY_US;
                            self.pending_effects
                                .push(ClockEffect::Status(ClockStatus::Holdover));
                            should_publish = true;
                        }
                    } else {
                        let grown = election::holdover_uncertainty_us(
                            self.holdover_base_uncertainty_us,
                            elapsed_hold,
                        );
                        if grown != self.current.uncertainty_us {
                            self.current.uncertainty_us = grown;
                            should_publish = true;
                        }
                    }

                    if should_publish {
                        self.publish();
                    }
                }
            }

            if now_us >= self.next_probe_due_us {
                if let Some(peer) = HostShortId::from_raw(self.current.leader_short_id) {
                    if peer != self.me.short_id {
                        self.pending_effects.push(ClockEffect::SendProbe {
                            peer,
                            path: ProbePath::UdpMdc1,
                            ping: ClockProbe {
                                kind: Mdc1ProbeBody::KIND_PING,
                                t1_us: now_us,
                                t2_us: 0,
                                t3_us: 0,
                            },
                        });
                    }
                }
                self.next_probe_due_us = now_us.saturating_add(self.next_probe_interval_us());
            }
        }

        out.append(&mut self.pending_effects);
        out.push(ClockEffect::ArmTimer {
            at_us: now_us.saturating_add(self.next_probe_interval_us()),
        });
    }

    #[inline]
    pub fn snapshot(&self) -> ClockSnapshot {
        self.current
    }

    #[inline]
    pub fn local_to_unified_us(&self, local_us: i64) -> UnifiedTimestampUs {
        self.current.local_to_unified_us(local_us)
    }

    #[inline]
    pub fn unified_to_local_us(&self, u: UnifiedTimestampUs) -> i64 {
        self.current.unified_to_local_us(u)
    }

    #[inline]
    pub fn skew_ppm(&self) -> f64 {
        self.current.skew_ppm()
    }

    #[inline]
    pub fn uncertainty_us(&self) -> u32 {
        self.current.uncertainty_us()
    }

    /// Returns the high-level operating mode (`Leader`, `Synchronized`, `Holdover`, `FreeRunning`).
    #[inline]
    pub fn mode(&self) -> ClockMode {
        if (self.current.flags & CLOCK_FLAG_IS_LEADER) != 0 {
            ClockMode::Leader
        } else if self.free_running {
            ClockMode::FreeRunning
        } else if (self.current.flags & CLOCK_FLAG_HOLDOVER) != 0 {
            ClockMode::Holdover
        } else {
            ClockMode::Synchronized
        }
    }

    /// Returns the physical crystal frequency skew estimate `α̂` in ppm (`[-250, +250]`).
    #[inline]
    pub fn estimated_crystal_skew_ppm(&self) -> f64 {
        self.alpha_hat_ppb as f64 / 1000.0
    }

    /// Returns the active Theorem 4.1 slew correction `σ_i` in ppm (`[-200, +200]`).
    #[inline]
    pub fn slew_rate_ppm(&self) -> f64 {
        self.sigma_ppb as f64 / 1000.0
    }

    /// Returns the combined slope `α̂ + σ_i` clamped to `[-450, +450] ppm`.
    #[inline]
    pub fn total_slope_ppm(&self) -> f64 {
        election::compute_total_slope_ppb(self.alpha_hat_ppb, self.sigma_ppb) as f64 / 1000.0
    }

    /// Returns the estimator's predicted offset `peer - local` at `local_us` (µs), if initialized.
    #[inline]
    pub fn estimated_offset_us(&self, local_us: i64) -> Option<i64> {
        self.leader_estimator
            .predict_offset_rounded_us(local_us)
            .map(|o| o.saturating_add(self.leader_base_epoch_offset_us))
    }

    /// Returns the current convex hull feasible offset interval `(theta_lo, theta_hi)`, if any.
    #[inline]
    pub fn hull_bounds(&self) -> Option<(f64, f64)> {
        self.last_hull.map(|h| (h.theta_lo_us, h.theta_hi_us))
    }

    /// Returns `true` when the estimator is still in cold-start WLS mode.
    #[inline]
    pub fn is_cold_start(&self) -> bool {
        self.leader_estimator.mode() == EstimatorMode::ColdStartWls
    }

    /// Returns the number of WLS reseeds triggered by 4 consecutive innovation rejections.
    #[inline]
    pub fn reseed_count(&self) -> u64 {
        self.reseed_count
    }

    /// Returns the number of `ClockDiscontinuity` events detected by empty convex hulls.
    #[inline]
    pub fn discontinuity_count(&self) -> u64 {
        self.discontinuity_count
    }

    pub fn path_stats(&self, peer: HostShortId) -> Option<PathStats> {
        self.peers.get(&peer).and_then(|p| p.window.path_stats())
    }

    pub fn peer_to_unified_us(&self, peer: HostShortId, peer_mono_us: i64) -> Option<UnifiedTimestampUs> {
        let p = self.peers.get(&peer)?;
        let local_equiv = peer_mono_us.saturating_sub(p.last_offset_us);
        Some(self.current.local_to_unified_us(local_equiv))
    }

    /// Reads the underlying injected clock source directly.
    #[inline]
    pub fn now_local_us(&self) -> i64 {
        self.clock.now_us()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicI64, Ordering};

    struct MockClock(AtomicI64);

    impl MockClock {
        fn new(initial: i64) -> Self {
            Self(AtomicI64::new(initial))
        }
        fn advance(&self, delta: i64) -> i64 {
            self.0.fetch_add(delta, Ordering::SeqCst) + delta
        }
    }

    impl MonotonicClockSource for MockClock {
        fn now_us(&self) -> i64 {
            self.0.load(Ordering::SeqCst)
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

    #[test]
    fn golden_clock_snapshot_projection_and_inverse() {
        let snap = ClockSnapshot {
            epoch_id: 1,
            leader_short_id: 0x4679_AD09,
            flags: ClockSnapshot::SYNCHRONIZED,
            uncertainty_us: 500,
            local_ref_us: 1_000_000,
            unified_ref_us: 4_000_000,
            skew_ppb: 37_500,
            generation: 1,
        };
        let u = snap.local_to_unified_us(11_000_000);
        assert_eq!(u, UnifiedTimestampUs(14_000_375));
        assert_eq!(snap.unified_to_local_us(u), 11_000_000);
        assert!((snap.skew_ppm() - 37.5).abs() < 1e-9);
    }

    #[test]
    fn engine_clamps_skew_uncertainty_and_preserves_handover_continuity() {
        let clock = Arc::new(MockClock::new(10_000_000));
        let win_id = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();
        let mac_id = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();

        let me = NodeClockDescriptor {
            host_id: win_id.clone(),
            short_id: win_id.short_id(),
            os_clock_tier: 1,
            boot_stability_class: 0,
        };
        let mac = NodeClockDescriptor {
            host_id: mac_id.clone(),
            short_id: mac_id.short_id(),
            os_clock_tier: 0,
            boot_stability_class: 0,
        };

        let (mut engine, reader) =
            UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), me.clone());
        assert_eq!(reader.snapshot().generation, 1);
        assert_eq!(reader.snapshot().epoch_id, 1);

        // macOS joins with lower os_clock_tier -> becomes leader with 0 us jump.
        let t_join = clock.advance(500_000);
        let before = reader.local_to_unified_us(t_join);
        engine.on_membership(t_join, &[me, mac.clone()]);
        let after = reader.local_to_unified_us(t_join);
        assert_eq!(before, after);
        assert_eq!(reader.snapshot().epoch_id, 2);
        assert_eq!(reader.snapshot().leader_short_id, mac.short_id.get());
        assert_eq!(reader.snapshot().generation, 2);

        // Extreme RTT -> uncertainty clamped to [250, 4000]; extreme skew clamped to +-250_000 ppb.
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: 10_000_000,
                t2_us: 13_000_900,
                t3_us: 13_000_920,
                t4_us: 10_001_940,
            },
        );
        assert_eq!(reader.snapshot().uncertainty_us(), 960);

        // Tiny RTT -> uncertainty clamped to 250; high feasible drift -> skew clamped to +-250_000.
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: 11_000_000,
                t2_us: 14_000_950,
                t3_us: 14_000_960,
                t4_us: 11_000_110,
            },
        );
        let snap = reader.snapshot();
        assert!(snap.uncertainty_us >= MIN_UNCERTAINTY_US && snap.uncertainty_us <= MAX_UNCERTAINTY_US);
        assert!(snap.skew_ppb >= -MAX_SKEW_PPB && snap.skew_ppb <= MAX_SKEW_PPB);
        assert!(snap.generation >= 4);
    }
}
