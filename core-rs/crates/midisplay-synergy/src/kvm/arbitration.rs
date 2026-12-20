//! M5 4-Tuple Total Order Arbitration Key `K(e)` & `MotionLeaseArbiter`
//! (RUST_CORE_SPEC §6.3.1, §6.3.2 & SymmetricKvmArbitration.swift).

use crate::HostOsKind;
use core::cmp::Ordering;
use midisplay_proto::{ActorKind, HostId};

/// Idle duration (µs) after which an unheld (`buttons_mask == 0`) mouse motion lease expires.
pub const MOTION_LEASE_IDLE_TIMEOUT_US: i64 = 150_000;

/// Minimum in-flight RTT race preemption window (6 ms in microseconds).
pub const RACE_WINDOW_MIN_US: i64 = 6_000;

/// Maximum in-flight RTT race preemption window (60 ms in microseconds).
pub const RACE_WINDOW_MAX_US: i64 = 60_000;

/// Additive safety margin added to `min_rtt_us` when computing the race window (4 ms).
pub const RACE_WINDOW_MARGIN_US: i64 = 4_000;

/// Backward unified-clock jump threshold (1 s) that resets the per-source monotonic clamper
/// (e.g., on clock epoch hard realignment).
pub const MONOTONIC_RESET_JUMP_US: i64 = 1_000_000;

/// OS tie-break tier (matches v2 Mac-first precedence and M2 clock tier order).
#[inline]
pub const fn os_priority_tier(os: HostOsKind) -> u8 {
    match os {
        HostOsKind::MacOs => 0,
        HostOsKind::Windows => 1,
        HostOsKind::Linux => 2,
        HostOsKind::Ohos => 3,
    }
}

/// Deterministic host priority comparison across N nodes:
/// `MacOs` outranks `Windows` (and other OSes); within the same OS, lexicographically
/// smaller lowercase `HostId` wins (`Ordering::Less` = higher priority).
#[inline]
pub fn compare_host_priority(
    os_a: HostOsKind,
    id_a: &HostId,
    os_b: HostOsKind,
    id_b: &HostId,
) -> Ordering {
    os_priority_tier(os_a)
        .cmp(&os_priority_tier(os_b))
        .then_with(|| id_a.as_str().cmp(id_b.as_str()))
}

/// Assigned deterministic rank for a node inside an N-node online mesh (`rank = 0` is highest).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct HostPriorityRank {
    pub rank: u16,
    pub node_count: u16,
}

impl HostPriorityRank {
    /// Computes deterministic `HostPriorityRank` for `target` within `nodes`.
    ///
    /// If `target` is not present in `nodes`, returns the lowest priority rank `(nodes.len(), nodes.len() + 1)`.
    pub fn compute(target: &HostId, nodes: &[(HostId, HostOsKind)]) -> Self {
        let mut sorted: Vec<(&HostId, HostOsKind)> =
            nodes.iter().map(|(id, os)| (id, *os)).collect();
        sorted.sort_by(|(id_a, os_a), (id_b, os_b)| compare_host_priority(*os_a, id_a, *os_b, id_b));
        sorted.dedup_by(|a, b| a.0 == b.0);

        let n = sorted.len() as u16;
        if let Some(pos) = sorted.iter().position(|(id, _)| *id == target) {
            Self {
                rank: pos as u16,
                node_count: n.max(1),
            }
        } else {
            Self {
                rank: n,
                node_count: n.saturating_add(1),
            }
        }
    }

    /// Computes all nodes' deterministic priority ranks in ascending priority order (`rank 0` first).
    pub fn rank_all(nodes: &[(HostId, HostOsKind)]) -> Vec<(HostId, HostOsKind, Self)> {
        let mut sorted: Vec<(HostId, HostOsKind)> = nodes.to_vec();
        sorted.sort_by(|(id_a, os_a), (id_b, os_b)| compare_host_priority(*os_a, id_a, *os_b, id_b));
        sorted.dedup_by(|a, b| a.0 == b.0);

        let n = (sorted.len() as u16).max(1);
        sorted
            .into_iter()
            .enumerate()
            .map(|(idx, (id, os))| {
                (
                    id,
                    os,
                    Self {
                        rank: idx as u16,
                        node_count: n,
                    },
                )
            })
            .collect()
    }
}

/// Per-source monotonic timestamp clamper preventing same-source events from reordering backwards.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SourceMonotonicClamper {
    last_unified_ts_us: Option<i64>,
}

impl SourceMonotonicClamper {
    #[inline]
    pub const fn new() -> Self {
        Self {
            last_unified_ts_us: None,
        }
    }

    /// Clamps `ts_us` so it never moves backwards for the same source, unless a large
    /// negative jump (`> MONOTONIC_RESET_JUMP_US`) indicates an epoch realignment.
    /// Returns `(clamped_ts_us, did_reset)`.
    pub fn clamp(&mut self, ts_us: i64) -> (i64, bool) {
        match self.last_unified_ts_us {
            Some(prev) if ts_us.saturating_add(MONOTONIC_RESET_JUMP_US) < prev => {
                self.last_unified_ts_us = Some(ts_us);
                (ts_us, true)
            }
            Some(prev) => {
                let clamped = prev.max(ts_us);
                self.last_unified_ts_us = Some(clamped);
                (clamped, false)
            }
            None => {
                self.last_unified_ts_us = Some(ts_us);
                (ts_us, false)
            }
        }
    }

    #[inline]
    pub fn reset(&mut self) {
        self.last_unified_ts_us = None;
    }
}

/// Four-tuple strict total order arbitration key:
/// `K(e) = (actor_tier, effective_unified_ts_us, prio_rank, source_seq)`.
///
/// Smaller keys strictly win arbitration:
/// 1. `ActorKind::Human (0)` ALWAYS beats `ActorKind::AiAgent (1)`.
/// 2. `effective_unified_ts_us = unified_ts_us - (N - 1 - prio_rank) * epsilon_step_us`.
/// 3. `prio_rank` (`0` = highest priority: `MacOs` > `Windows` > `Linux` > `Ohos`, then lowercase `HostId`).
/// 4. `source_seq` preserves strict per-source causal ordering.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SymmetricArbitrationKey {
    pub actor_tier: ActorKind,
    pub effective_unified_ts_us: i64,
    pub prio_rank: u16,
    pub source_seq: u32,
}

impl SymmetricArbitrationKey {
    /// Builds a 4-tuple total order key using the N-node deterministic priority bias.
    #[inline]
    pub fn new(
        actor_tier: ActorKind,
        unified_ts_us: i64,
        priority: HostPriorityRank,
        source_seq: u32,
        epsilon_step_us: i64,
    ) -> Self {
        let eps = epsilon_step_us.max(0);
        let bias_steps = priority
            .node_count
            .saturating_sub(1)
            .saturating_sub(priority.rank);
        let bias_us = i64::from(bias_steps).saturating_mul(eps);
        let effective_unified_ts_us = unified_ts_us.saturating_sub(bias_us);
        Self {
            actor_tier,
            effective_unified_ts_us,
            prio_rank: priority.rank,
            source_seq,
        }
    }
}

/// Outcome of a mouse motion/button arbitration attempt.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum MotionDecision {
    /// Candidate acquired or renewed the motion lease and may execute this frame.
    /// When preempting an in-flight optimistic holder, `preempted_loser_buttons_rollback`
    /// contains the bitmask of mouse buttons the preempted loser had pressed and must release.
    Granted {
        is_new_lease: bool,
        preempted_holder: Option<HostId>,
        preempted_loser_buttons_rollback: u8,
    },
    /// Non-holder mouse must be 100% swallowed by the hook/receiver.
    Swallow {
        current_holder: Option<HostId>,
        should_notify_holder_sync: bool,
    },
}

impl MotionDecision {
    #[inline]
    pub const fn is_granted(&self) -> bool {
        matches!(self, Self::Granted { .. })
    }

    #[inline]
    pub const fn is_swallowed(&self) -> bool {
        matches!(self, Self::Swallow { .. })
    }

    #[inline]
    pub const fn buttons_rollback(&self) -> u8 {
        match self {
            Self::Granted {
                preempted_loser_buttons_rollback,
                ..
            } => *preempted_loser_buttons_rollback,
            Self::Swallow { .. } => 0,
        }
    }
}

/// N-mouse 0 ms optimistic acquisition + drag infinite freeze + RTT race preemption arbiter.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct MotionLeaseArbiter {
    holder_host_id: Option<HostId>,
    holder_key: Option<SymmetricArbitrationKey>,
    lease_acquired_mono_us: i64,
    last_activity_mono_us: i64,
    holder_buttons_mask: u8,
}

impl MotionLeaseArbiter {
    pub fn new() -> Self {
        Self::default()
    }

    /// Computes the in-flight RTT race preemption window:
    /// `W_race = clamp(min_rtt_us + 4_000, 6_000, 60_000)` µs.
    #[inline]
    pub fn race_window_us(min_rtt_us: i64) -> i64 {
        min_rtt_us
            .max(0)
            .saturating_add(RACE_WINDOW_MARGIN_US)
            .clamp(RACE_WINDOW_MIN_US, RACE_WINDOW_MAX_US)
    }

    /// Returns the active lease holder at `now_mono_us`, or `None` if idle/expired.
    /// While `holder_buttons_mask != 0` (dragging / holding any mouse button), the lease
    /// is frozen indefinitely and never expires.
    pub fn active_holder(&self, now_mono_us: i64) -> Option<&HostId> {
        let holder = self.holder_host_id.as_ref()?;
        if self.holder_buttons_mask != 0 {
            return Some(holder);
        }
        if now_mono_us >= self.last_activity_mono_us
            && now_mono_us.saturating_sub(self.last_activity_mono_us) >= MOTION_LEASE_IDLE_TIMEOUT_US
        {
            return None;
        }
        Some(holder)
    }

    /// Returns the currently held mouse button bitmask of the holder (0 if idle).
    #[inline]
    pub const fn holder_buttons_mask(&self) -> u8 {
        self.holder_buttons_mask
    }

    /// Returns the holder's arbitration key if a lease is present.
    #[inline]
    pub const fn holder_key(&self) -> Option<SymmetricArbitrationKey> {
        self.holder_key
    }

    /// Attempts to acquire, continue, or race-preempt the motion lease.
    #[allow(clippy::too_many_arguments)]
    pub fn try_acquire_or_continue(
        &mut self,
        candidate_host_id: &HostId,
        candidate_key: SymmetricArbitrationKey,
        now_mono_us: i64,
        buttons_mask_after: u8,
        is_physical_action: bool,
        min_rtt_us: i64,
    ) -> MotionDecision {
        // 1. Idle or naturally expired lease: 0 ms optimistic acquire on first action.
        // Check active status by reference first to avoid cloning `HostId` on the 1000 Hz hot path.
        if self.active_holder(now_mono_us).is_none() {
            if !is_physical_action {
                self.reset();
                return MotionDecision::Swallow {
                    current_holder: None,
                    should_notify_holder_sync: false,
                };
            }
            self.holder_host_id = Some(candidate_host_id.clone());
            self.holder_key = Some(candidate_key);
            self.lease_acquired_mono_us = now_mono_us;
            self.last_activity_mono_us = now_mono_us;
            self.holder_buttons_mask = buttons_mask_after;
            return MotionDecision::Granted {
                is_new_lease: true,
                preempted_holder: None,
                preempted_loser_buttons_rollback: 0,
            };
        }

        let holder_key = self.holder_key.unwrap_or(candidate_key);

        // 2. Same host and same actor tier continues/renews its own lease (ZERO allocations/clones).
        if self.holder_host_id.as_ref() == Some(candidate_host_id)
            && holder_key.actor_tier == candidate_key.actor_tier
        {
            self.holder_buttons_mask = buttons_mask_after;
            self.last_activity_mono_us = now_mono_us;
            return MotionDecision::Granted {
                is_new_lease: false,
                preempted_holder: None,
                preempted_loser_buttons_rollback: 0,
            };
        }

        // 3. Human ALWAYS preempts an AI Agent immediately (< 1 ms), even during Agent drag.
        if candidate_key.actor_tier == ActorKind::Human
            && holder_key.actor_tier == ActorKind::AiAgent
            && is_physical_action
        {
            let rollback = self.holder_buttons_mask;
            let prev_holder = self.holder_host_id.replace(candidate_host_id.clone());
            self.holder_key = Some(candidate_key);
            self.lease_acquired_mono_us = now_mono_us;
            self.last_activity_mono_us = now_mono_us;
            self.holder_buttons_mask = buttons_mask_after;
            return MotionDecision::Granted {
                is_new_lease: true,
                preempted_holder: prev_holder,
                preempted_loser_buttons_rollback: rollback,
            };
        }

        // 4. AI Agent can never preempt a Human holder.
        if candidate_key.actor_tier == ActorKind::AiAgent
            && holder_key.actor_tier == ActorKind::Human
        {
            return MotionDecision::Swallow {
                current_holder: self.holder_host_id.clone(),
                should_notify_holder_sync: false,
            };
        }

        if !is_physical_action {
            return MotionDecision::Swallow {
                current_holder: self.holder_host_id.clone(),
                should_notify_holder_sync: false,
            };
        }

        // 5. In-flight RTT race preemption window: deterministic K(e) total order decides.
        let race_win = Self::race_window_us(min_rtt_us);
        let since_acquire = now_mono_us.saturating_sub(self.lease_acquired_mono_us);
        if since_acquire >= 0 && since_acquire <= race_win {
            if candidate_key < holder_key {
                let rollback = self.holder_buttons_mask;
                let prev_holder = self.holder_host_id.replace(candidate_host_id.clone());
                self.holder_key = Some(candidate_key);
                self.lease_acquired_mono_us = now_mono_us;
                self.last_activity_mono_us = now_mono_us;
                self.holder_buttons_mask = buttons_mask_after;
                return MotionDecision::Granted {
                    is_new_lease: true,
                    preempted_holder: prev_holder,
                    preempted_loser_buttons_rollback: rollback,
                };
            }
            return MotionDecision::Swallow {
                current_holder: self.holder_host_id.clone(),
                should_notify_holder_sync: true,
            };
        }

        // 6. Active motion period (< 150 ms) or drag infinite freeze (buttons != 0): 100% swallow.
        MotionDecision::Swallow {
            current_holder: self.holder_host_id.clone(),
            should_notify_holder_sync: false,
        }
    }

    /// Inherits an existing lease across a screen-seam crossing (`0x30 KvmCrossEnter`).
    pub fn inherit_lease(
        &mut self,
        holder_host_id: HostId,
        holder_key: SymmetricArbitrationKey,
        now_mono_us: i64,
        held_buttons_mask: u8,
    ) {
        self.holder_host_id = Some(holder_host_id);
        self.holder_key = Some(holder_key);
        self.lease_acquired_mono_us = now_mono_us;
        self.last_activity_mono_us = now_mono_us;
        self.holder_buttons_mask = held_buttons_mask;
    }

    /// Explicitly expires the lease if idle >= 150 ms with zero held buttons.
    /// Returns `true` if a lease was expired.
    pub fn expire_if_idle(&mut self, now_mono_us: i64) -> bool {
        if self.holder_host_id.is_some() && self.active_holder(now_mono_us).is_none() {
            self.reset();
            true
        } else {
            false
        }
    }

    /// Forces release of an AI Agent's lease (e.g. on human preemption) and returns its
    /// held button bitmask for immediate rollback.
    pub fn force_release_agent_lease(&mut self) -> u8 {
        if self
            .holder_key
            .is_some_and(|k| k.actor_tier == ActorKind::AiAgent)
        {
            let rollback = self.holder_buttons_mask;
            self.reset();
            rollback
        } else {
            0
        }
    }

    /// Forces release of `host_id`'s motion lease (e.g. on peer disconnect or watchdog expiry)
    /// and returns its held button bitmask for immediate rollback.
    pub fn force_release_host_lease(&mut self, host_id: &HostId) -> u8 {
        if self.holder_host_id.as_ref() == Some(host_id) {
            let rollback = self.holder_buttons_mask;
            self.reset();
            rollback
        } else {
            0
        }
    }

    /// Resets the arbiter to idle state.
    pub fn reset(&mut self) {
        self.holder_host_id = None;
        self.holder_key = None;
        self.lease_acquired_mono_us = 0;
        self.last_activity_mono_us = 0;
        self.holder_buttons_mask = 0;
    }
}
