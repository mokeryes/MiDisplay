//! Deterministic reference clock leader election, failover/handover hysteresis,
//! holdover progression, and Theorem 4.1 zero-step slew control (RUST_CORE_SPEC §4.1).

use crate::{NodeClockDescriptor, MAX_UNCERTAINTY_US};
use midisplay_proto::HostShortId;
use std::collections::BTreeMap;

/// Leader silence duration required before triggering failover takeover (3 s).
pub const FAILOVER_TIMEOUT_US: i64 = 3_000_000;
/// Duration a strictly better candidate must remain live and accurate before planned handover (30 s).
pub const PLANNED_HANDOVER_STABILITY_US: i64 = 30_000_000;
/// Maximum allowed uncertainty for a planned handover candidate (1 ms).
pub const PLANNED_HANDOVER_MAX_UNCERTAINTY_US: u32 = 1_000;
/// Silence duration without leader probes before entering Holdover mode (3 s).
pub const HOLDOVER_ENTER_US: i64 = 3_000_000;
/// Maximum holdover extrapolation duration before degrading to `FreeRunning` (10 s).
pub const HOLDOVER_MAX_US: i64 = 10_000_000;
/// Conservative linear uncertainty growth rate during Holdover (`µs / s`).
pub const HOLDOVER_DRIFT_US_PER_SEC: u32 = 50;
/// Maximum controlled convergence slew rate `|σ_i| <= 200 ppm` in ppb.
pub const SLEW_MAX_RATE_PPB: i32 = 200_000;
/// First-order slew time constant `t_c = 2 s` in seconds.
pub const SLEW_TIME_CONSTANT_US: i64 = 2_000_000;
/// Maximum combined rate `|α̂ + σ_i| <= 450 ppm` in ppb.
pub const MAX_TOTAL_SLOPE_PPB: i32 = 450_000;
/// Residual offset error below which `CLOCK_FLAG_SLEWING` clears (`50 µs`).
pub const SLEW_CONVERGED_THRESHOLD_US: i64 = 50;
/// Partition-merge divergence above which hard alignment marker is recommended (`20 ms`).
pub const PARTITION_HARD_ALIGN_THRESHOLD_US: i64 = 20_000;

/// Computes the controlled convergence slew rate `σ_i = clip(error / t_c, ±200 ppm)` in ppb.
///
/// With `t_c = 2 s`, `error_us / 2e6 * 1e9 = error_us * 500` ppb.
#[inline]
pub fn compute_slew_ppb(error_us: i64) -> i32 {
    let raw = (error_us as i128).saturating_mul(1_000_000_000i128 / SLEW_TIME_CONSTANT_US as i128);
    raw.clamp(-SLEW_MAX_RATE_PPB as i128, SLEW_MAX_RATE_PPB as i128) as i32
}

/// Computes the total slope `α̂ + σ_i` clamped to `±450 ppm` (`±450_000 ppb`).
#[inline]
pub fn compute_total_slope_ppb(alpha_hat_ppb: i32, sigma_ppb: i32) -> i32 {
    let sum = (alpha_hat_ppb as i64) + (sigma_ppb as i64);
    sum.clamp(-MAX_TOTAL_SLOPE_PPB as i64, MAX_TOTAL_SLOPE_PPB as i64) as i32
}

/// Computes holdover uncertainty growth over `elapsed_holdover_us` clamped to `MAX_UNCERTAINTY_US`.
#[inline]
pub fn holdover_uncertainty_us(base_uncertainty_us: u32, elapsed_holdover_us: i64) -> u32 {
    if elapsed_holdover_us <= 0 {
        return base_uncertainty_us.min(MAX_UNCERTAINTY_US);
    }
    let growth = ((elapsed_holdover_us as u128) * (HOLDOVER_DRIFT_US_PER_SEC as u128) / 1_000_000)
        .min(u32::MAX as u128) as u32;
    base_uncertainty_us
        .saturating_add(growth)
        .min(MAX_UNCERTAINTY_US)
}

/// Reason a leader change occurred.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ElectionReason {
    /// Initial standalone-to-cluster election on first membership observation.
    Bootstrap,
    /// Current leader disappeared for `>= 3 s`.
    Failover,
    /// Strictly better candidate remained live with uncertainty `<= 1 ms` for `>= 30 s`.
    PlannedHandover,
}

/// Outcome of running deterministic leader election on a membership snapshot.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ElectionDecision {
    /// Keep the current active leader.
    Keep,
    /// Transition to `new_leader` with Theorem 4.1 zero-step handover.
    Elect {
        new_leader: NodeClockDescriptor,
        reason: ElectionReason,
    },
}

#[derive(Clone, Debug)]
struct CandidateTrack {
    last_seen_us: i64,
    last_uncertainty_us: Option<u32>,
    stable_since_us: Option<i64>,
}

/// Deterministic `Rank = (os_clock_tier, boot_stability_class, host_id_lex)` election state machine.
#[derive(Clone, Debug)]
pub struct LeaderElection {
    me: NodeClockDescriptor,
    current_leader: NodeClockDescriptor,
    current_leader_id: HostShortId,
    leader_known_desc: bool,
    bootstrapped: bool,
    leader_last_seen_us: i64,
    known_peers: BTreeMap<HostShortId, NodeClockDescriptor>,
    candidates: BTreeMap<HostShortId, CandidateTrack>,
}

impl LeaderElection {
    /// Creates a new election state machine provisionally anchored on `me`.
    pub fn new(me: NodeClockDescriptor, now_us: i64) -> Self {
        let current_leader_id = me.short_id;
        Self {
            current_leader: me.clone(),
            current_leader_id,
            leader_known_desc: true,
            me,
            bootstrapped: false,
            leader_last_seen_us: now_us,
            known_peers: BTreeMap::new(),
            candidates: BTreeMap::new(),
        }
    }

    #[inline]
    pub fn current_leader_id(&self) -> HostShortId {
        self.current_leader_id
    }

    #[inline]
    pub fn is_bootstrapped(&self) -> bool {
        self.bootstrapped
    }

    /// Refreshes the active leader's liveness timestamp when a valid leader probe reply arrives.
    #[inline]
    pub fn mark_leader_alive(&mut self, now_us: i64) {
        if now_us > self.leader_last_seen_us {
            self.leader_last_seen_us = now_us;
        }
    }

    /// Updates observed uncertainty for `peer` to gate planned handover stability (`<= 1_000 us`).
    pub fn record_peer_uncertainty(&mut self, peer: HostShortId, uncertainty_us: u32, now_us: i64) {
        if let Some(track) = self.candidates.get_mut(&peer) {
            track.last_uncertainty_us = Some(uncertainty_us);
            if uncertainty_us <= PLANNED_HANDOVER_MAX_UNCERTAINTY_US {
                if track.stable_since_us.is_none() {
                    track.stable_since_us = Some(now_us);
                }
            } else {
                track.stable_since_us = None;
            }
        } else {
            let stable_since_us = if uncertainty_us <= PLANNED_HANDOVER_MAX_UNCERTAINTY_US {
                Some(now_us)
            } else {
                None
            };
            self.candidates.insert(
                peer,
                CandidateTrack {
                    last_seen_us: now_us,
                    last_uncertainty_us: Some(uncertainty_us),
                    stable_since_us,
                },
            );
        }
    }

    /// Evaluates membership updates and returns whether a leader change should occur.
    pub fn on_membership(
        &mut self,
        now_us: i64,
        live: &[NodeClockDescriptor],
    ) -> ElectionDecision {
        // Refresh known peer descriptors and find the best live node (always including `me`).
        let mut best = &self.me;
        let mut leader_alive = self.current_leader_id == self.me.short_id;

        for node in live {
            self.known_peers.insert(node.short_id, node.clone());
            if node.short_id == self.current_leader_id {
                self.current_leader = node.clone();
                self.leader_known_desc = true;
                self.leader_last_seen_us = now_us;
                leader_alive = true;
            }
            if node.rank_key() < best.rank_key() {
                best = node;
            }
        }

        // Prune candidates that are no longer live so stability timers reset on churn
        // while keeping `self.me` tracked when locally measurable.
        self.candidates
            .retain(|id, _| *id == self.me.short_id || live.iter().any(|n| n.short_id == *id));
        for node in live {
            self.candidates
                .entry(node.short_id)
                .and_modify(|t| t.last_seen_us = now_us)
                .or_insert(CandidateTrack {
                    last_seen_us: now_us,
                    last_uncertainty_us: None,
                    stable_since_us: None,
                });
        }

        // Initial bootstrap: immediately adopt the best node in the first cluster membership view.
        if !self.bootstrapped {
            self.bootstrapped = true;
            if best.short_id != self.current_leader_id {
                let winner = best.clone();
                self.set_leader(winner.clone(), now_us);
                return ElectionDecision::Elect {
                    new_leader: winner,
                    reason: ElectionReason::Bootstrap,
                };
            }
            return ElectionDecision::Keep;
        }

        // Current leader missing: apply 3 s failover hysteresis before taking over.
        if !leader_alive {
            if now_us.saturating_sub(self.leader_last_seen_us) >= FAILOVER_TIMEOUT_US {
                let winner = best.clone();
                self.set_leader(winner.clone(), now_us);
                return ElectionDecision::Elect {
                    new_leader: winner,
                    reason: ElectionReason::Failover,
                };
            }
            return ElectionDecision::Keep;
        }

        // Current leader alive: only allow planned handover if a strictly better node
        // has stayed continuously live with error <= 1_000 us for >= 30 s.
        if self.leader_known_desc && best.rank_key() < self.current_leader.rank_key() {
            let eligible = if best.short_id == self.me.short_id {
                // Local node is always measurable; check its candidate record if tracked.
                self.candidates
                    .get(&self.me.short_id)
                    .and_then(|c| c.stable_since_us)
                    .is_some_and(|since| {
                        now_us.saturating_sub(since) >= PLANNED_HANDOVER_STABILITY_US
                    })
            } else {
                self.candidates.get(&best.short_id).is_some_and(|c| {
                    let err_ok = c
                        .last_uncertainty_us
                        .is_some_and(|u| u <= PLANNED_HANDOVER_MAX_UNCERTAINTY_US);
                    let time_ok = c.stable_since_us.is_some_and(|since| {
                        now_us.saturating_sub(since) >= PLANNED_HANDOVER_STABILITY_US
                    });
                    err_ok && time_ok
                })
            };

            if eligible {
                let winner = best.clone();
                self.set_leader(winner.clone(), now_us);
                return ElectionDecision::Elect {
                    new_leader: winner,
                    reason: ElectionReason::PlannedHandover,
                };
            }
        }

        ElectionDecision::Keep
    }

    /// Evaluates whether an incoming `EpochAnnounce` should be accepted under `(epoch_id, -Rank)`.
    pub fn should_accept_epoch(
        &self,
        current_epoch_id: u32,
        announce_epoch_id: u32,
        announce_leader: HostShortId,
    ) -> bool {
        if announce_epoch_id > current_epoch_id {
            return true;
        }
        if announce_epoch_id < current_epoch_id || announce_leader == self.current_leader_id {
            return false;
        }
        // Equal epoch tie-break (partition merge): better Rank wins.
        let candidate_desc = if announce_leader == self.me.short_id {
            Some(&self.me)
        } else {
            self.known_peers.get(&announce_leader)
        };
        match (candidate_desc, self.leader_known_desc) {
            (Some(cand), true) => cand.rank_key() < self.current_leader.rank_key(),
            _ => false,
        }
    }

    /// Forces adoption of the leader declared by an accepted `EpochAnnounce`.
    pub fn adopt_announced_leader(&mut self, leader: HostShortId, now_us: i64) {
        self.bootstrapped = true;
        self.current_leader_id = leader;
        self.leader_last_seen_us = now_us;
        if leader == self.me.short_id {
            self.current_leader = self.me.clone();
            self.leader_known_desc = true;
        } else if let Some(desc) = self.known_peers.get(&leader) {
            self.current_leader = desc.clone();
            self.leader_known_desc = true;
        } else {
            self.leader_known_desc = false;
        }
    }

    /// Attempts failover election using only peers observed within `FAILOVER_TIMEOUT_US`.
    pub fn trigger_holdover_reelection(&mut self, now_us: i64) -> Option<NodeClockDescriptor> {
        let mut best = &self.me;
        for (id, desc) in &self.known_peers {
            if *id == self.current_leader_id {
                continue;
            }
            let recent = self
                .candidates
                .get(id)
                .is_some_and(|c| now_us.saturating_sub(c.last_seen_us) < FAILOVER_TIMEOUT_US);
            if recent && desc.rank_key() < best.rank_key() {
                best = desc;
            }
        }
        if best.short_id != self.current_leader_id {
            let winner = best.clone();
            self.set_leader(winner.clone(), now_us);
            Some(winner)
        } else {
            None
        }
    }

    /// Resets candidate stability timers on OS wake-from-sleep so nodes re-enter cleanly.
    pub fn on_resume(&mut self, now_us: i64) {
        self.leader_last_seen_us = now_us;
        for track in self.candidates.values_mut() {
            track.stable_since_us = None;
            track.last_uncertainty_us = None;
        }
    }

    fn set_leader(&mut self, desc: NodeClockDescriptor, now_us: i64) {
        self.current_leader_id = desc.short_id;
        self.current_leader = desc;
        self.leader_known_desc = true;
        self.leader_last_seen_us = now_us;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_proto::HostId;

    fn node(uuid: &str, tier: u8, stability: u8) -> NodeClockDescriptor {
        let host_id = HostId::parse(uuid).unwrap();
        NodeClockDescriptor {
            short_id: host_id.short_id(),
            host_id,
            os_clock_tier: tier,
            boot_stability_class: stability,
        }
    }

    #[test]
    fn rank_ordering_matches_spec_tuple() {
        let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 2);
        let win_wired = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
        let win_bat = node("00000000-0000-4000-8000-000000000001", 1, 2);
        let linux_a = node("11111111-1111-4111-8111-111111111111", 2, 0);
        let linux_b = node("22222222-2222-4222-8222-222222222222", 2, 0);
        let ohos = node("00000000-0000-4000-8000-000000000002", 3, 0);

        assert!(mac.rank_key() < win_wired.rank_key());
        assert!(win_wired.rank_key() < win_bat.rank_key());
        assert!(win_bat.rank_key() < linux_a.rank_key());
        assert!(linux_a.rank_key() < linux_b.rank_key());
        assert!(linux_b.rank_key() < ohos.rank_key());
    }

    #[test]
    fn failover_waits_3s_and_planned_handover_waits_30s_with_1ms_accuracy() {
        let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
        let linux = node("11111111-1111-4111-8111-111111111111", 2, 0);
        let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

        let mut el = LeaderElection::new(win.clone(), 0);
        // Establish cluster with win + linux.
        assert_eq!(el.on_membership(0, &[win.clone(), linux.clone()]), ElectionDecision::Keep);
        assert_eq!(el.current_leader_id(), win.short_id);

        // mac joins with uncertainty > 1 ms -> no handover even after 40 s.
        assert_eq!(
            el.on_membership(1_000_000, &[win.clone(), linux.clone(), mac.clone()]),
            ElectionDecision::Keep
        );
        el.record_peer_uncertainty(mac.short_id, 1_500, 1_000_000);
        assert_eq!(
            el.on_membership(41_000_000, &[win.clone(), linux.clone(), mac.clone()]),
            ElectionDecision::Keep
        );

        // mac stabilizes at 500 us -> still win at +29 s, planned handover at +30 s.
        el.record_peer_uncertainty(mac.short_id, 500, 41_000_000);
        assert_eq!(
            el.on_membership(70_999_999, &[win.clone(), linux.clone(), mac.clone()]),
            ElectionDecision::Keep
        );
        assert_eq!(
            el.on_membership(71_000_000, &[win.clone(), linux.clone(), mac.clone()]),
            ElectionDecision::Elect {
                new_leader: mac.clone(),
                reason: ElectionReason::PlannedHandover,
            }
        );

        // mac disappears -> holds for 2.999 s, fails over to win at 3.0 s.
        assert_eq!(
            el.on_membership(73_999_999, &[win.clone(), linux.clone()]),
            ElectionDecision::Keep
        );
        assert_eq!(
            el.on_membership(74_000_000, &[win.clone(), linux]),
            ElectionDecision::Elect {
                new_leader: win,
                reason: ElectionReason::Failover,
            }
        );
    }

    #[test]
    fn slew_and_total_slope_bounds_match_theorem_4_1() {
        assert_eq!(compute_slew_ppb(0), 0);
        assert_eq!(compute_slew_ppb(100), 50_000);
        assert_eq!(compute_slew_ppb(-100), -50_000);
        assert_eq!(compute_slew_ppb(10_000), SLEW_MAX_RATE_PPB);
        assert_eq!(compute_slew_ppb(-10_000), -SLEW_MAX_RATE_PPB);
        assert_eq!(compute_total_slope_ppb(250_000, 200_000), MAX_TOTAL_SLOPE_PPB);
        assert_eq!(compute_total_slope_ppb(-250_000, -200_000), -MAX_TOTAL_SLOPE_PPB);
        assert_eq!(compute_total_slope_ppb(250_000, 250_000), MAX_TOTAL_SLOPE_PPB);
    }
}
