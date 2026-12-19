#![forbid(unsafe_code)]

//! M2 Unified Microsecond Multi-Node Clock Synchronization Engine (RUST_CORE_SPEC §4.4).

use arc_swap::ArcSwap;
use midisplay_proto::{HostId, HostShortId};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::sync::Arc;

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
            max_valid_rtt_us: 200_000,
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

/// Lock-free read handle for RT audio & KVM consumers (`ArcSwap`-backed, zero unsafe).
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
    rtt_min_us: u32,
    rtt_max_us: u32,
    last_rtt_us: u32,
    jitter_us: u32,
    last_offset_us: i64,
}

/// Phase 0 working minimal smooth/monotonic unified clock engine.
pub struct UnifiedClockEngine {
    cfg: ClockConfig,
    clock: Arc<dyn MonotonicClockSource>,
    me: NodeClockDescriptor,
    shared: Arc<ArcSwap<ClockSnapshot>>,
    current: ClockSnapshot,
    peers: BTreeMap<HostShortId, PeerClockState>,
    last_sample_local_us: Option<i64>,
    last_sample_offset_us: Option<i64>,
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
        let engine = Self {
            cfg,
            clock,
            me,
            shared,
            current: initial,
            peers: BTreeMap::new(),
            last_sample_local_us: None,
            last_sample_offset_us: None,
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

    /// Updates live cluster membership and deterministically elects the reference leader.
    pub fn on_membership(&mut self, now_us: i64, live: &[NodeClockDescriptor]) {
        let mut best = &self.me;
        for node in live {
            if node.rank_key() < best.rank_key() {
                best = node;
            }
        }
        let new_leader = best.short_id.get();
        let is_leader = new_leader == self.me.short_id.get();

        if new_leader != self.current.leader_short_id {
            // Theorem 4.1 continuity: preserve unified value at handover instant.
            let continuous_unified = self.current.local_to_unified_us(now_us).0;
            self.current.epoch_id = self.current.epoch_id.saturating_add(1);
            self.current.leader_short_id = new_leader;
            self.current.local_ref_us = now_us;
            self.current.unified_ref_us = continuous_unified;
            self.current.flags = if is_leader {
                CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_IS_LEADER
            } else {
                CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_SLEWING
            };
            if is_leader {
                self.current.skew_ppb = 0;
                self.current.uncertainty_us = MIN_UNCERTAINTY_US;
                self.pending_effects.push(ClockEffect::BroadcastEpoch(EpochAnnounce {
                    epoch_id: self.current.epoch_id,
                    leader_short_id: self.me.short_id,
                    base_epoch_offset_us: continuous_unified - now_us,
                }));
            }
            self.publish();
        }
    }

    /// Ingests a completed 4-timestamp probe reply, updating offset, skew and uncertainty.
    pub fn on_probe_reply(&mut self, from: HostShortId, s: ProbeSample) {
        let rtt = s.rtt_us();
        if rtt < 0 || rtt > self.cfg.max_valid_rtt_us {
            return;
        }
        let rtt_u32 = rtt.min(u32::MAX as i64) as u32;
        let offset = s.offset_us();

        let entry = self.peers.entry(from).or_insert(PeerClockState {
            rtt_min_us: rtt_u32,
            rtt_max_us: rtt_u32,
            last_rtt_us: rtt_u32,
            jitter_us: 0,
            last_offset_us: offset,
        });
        let diff = entry.last_rtt_us.abs_diff(rtt_u32);
        entry.jitter_us = entry.jitter_us.saturating_sub(entry.jitter_us / 16) + diff / 16;
        entry.rtt_min_us = entry.rtt_min_us.min(rtt_u32);
        entry.rtt_max_us = entry.rtt_max_us.max(rtt_u32);
        entry.last_rtt_us = rtt_u32;
        entry.last_offset_us = offset;

        if from.get() == self.current.leader_short_id || (self.current.flags & CLOCK_FLAG_IS_LEADER) == 0
        {
            let now_local = s.t4_us;
            let new_skew_ppb = if let (Some(prev_t), Some(prev_off)) =
                (self.last_sample_local_us, self.last_sample_offset_us)
            {
                let dt = now_local - prev_t;
                if dt >= 100_000 {
                    let doff = offset - prev_off;
                    let raw_ppb = ((doff as i128) * 1_000_000_000i128 / (dt as i128))
                        .clamp(-MAX_SKEW_PPB as i128, MAX_SKEW_PPB as i128)
                        as i32;
                    // Smooth skew update (alpha = 0.25) to prevent noisy spikes.
                    ((self.current.skew_ppb as i64 * 3 + raw_ppb as i64) / 4) as i32
                } else {
                    self.current.skew_ppb
                }
            } else {
                self.current.skew_ppb
            };

            let prev_unified = self.current.local_to_unified_us(now_local).0;
            let target_unified = now_local.saturating_add(offset);
            // Enforce monotonic non-regressing unified reference while smoothly blending.
            let blended = prev_unified + (target_unified - prev_unified) / 2;
            let unified_ref = if self.last_sample_local_us.is_none() {
                target_unified
            } else {
                blended.max(prev_unified)
            };

            self.last_sample_local_us = Some(now_local);
            self.last_sample_offset_us = Some(offset);
            self.current.local_ref_us = now_local;
            self.current.unified_ref_us = unified_ref;
            self.current.skew_ppb = clamp_skew_ppb(new_skew_ppb);
            self.current.uncertainty_us = clamp_uncertainty_us(rtt_u32 / 2);
            self.current.flags = (self.current.flags & !CLOCK_FLAG_HOLDOVER) | CLOCK_FLAG_SYNCHRONIZED;
            self.publish();
            self.pending_effects
                .push(ClockEffect::Status(ClockStatus::Synchronized));
        }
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

    /// Handles an incoming `0x36 ClockEpochAnnounce` with continuity preservation.
    pub fn on_epoch_announce(&mut self, now_us: i64, a: EpochAnnounce) {
        if a.epoch_id <= self.current.epoch_id {
            return;
        }
        let continuous_unified = self.current.local_to_unified_us(now_us).0;
        self.current.epoch_id = a.epoch_id;
        self.current.leader_short_id = a.leader_short_id.get();
        self.current.local_ref_us = now_us;
        self.current.unified_ref_us = continuous_unified;
        self.current.flags = if a.leader_short_id == self.me.short_id {
            CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_IS_LEADER
        } else {
            CLOCK_FLAG_SYNCHRONIZED | CLOCK_FLAG_SLEWING
        };
        self.publish();
        if a.leader_short_id != self.me.short_id {
            self.pending_effects.push(ClockEffect::SendEpochAck {
                to: a.leader_short_id,
            });
        }
    }

    /// Handles OS wake-from-sleep: clears probe history and marks holdover until resynced.
    pub fn on_resume(&mut self, now_us: i64) {
        self.peers.clear();
        self.last_sample_local_us = None;
        self.last_sample_offset_us = None;
        self.current.local_ref_us = now_us;
        self.current.unified_ref_us = now_us;
        self.current.skew_ppb = 0;
        self.current.uncertainty_us = MAX_UNCERTAINTY_US;
        self.current.flags = CLOCK_FLAG_HOLDOVER;
        self.publish();
        self.pending_effects
            .push(ClockEffect::Status(ClockStatus::Holdover));
    }

    /// Drains pending Sans-IO side effects and schedules next probe timer.
    pub fn poll(&mut self, now_us: i64, out: &mut Vec<ClockEffect>) {
        out.append(&mut self.pending_effects);
        out.push(ClockEffect::ArmTimer {
            at_us: now_us.saturating_add(self.cfg.probe_interval_us),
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

    pub fn path_stats(&self, peer: HostShortId) -> Option<PathStats> {
        self.peers.get(&peer).map(|p| PathStats {
            rtt_min_us: p.rtt_min_us,
            rtt_p99_us: p.rtt_max_us,
            jitter_rfc3550_us: p.jitter_us,
        })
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

        let (mut engine, reader) = UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), me.clone());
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

        // Tiny RTT -> uncertainty clamped to 250; huge drift -> skew clamped to +-250_000.
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: 11_000_000,
                t2_us: 16_000_050,
                t3_us: 16_000_060,
                t4_us: 11_000_110,
            },
        );
        let snap = reader.snapshot();
        assert!(snap.uncertainty_us >= MIN_UNCERTAINTY_US && snap.uncertainty_us <= MAX_UNCERTAINTY_US);
        assert!(snap.skew_ppb >= -MAX_SKEW_PPB && snap.skew_ppb <= MAX_SKEW_PPB);
        assert!(snap.generation >= 4);
    }
}
