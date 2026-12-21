//! 3-tier NIC selector with EWMA RTT hysteresis and the 500 ms `HeartbeatTracker`
//! (RUST_CORE_SPEC §3.3.3, §3.4.4). Pure state machines: all time is injected in microseconds.

use crate::{NicId, NicInfo, NicTier};
use midisplay_proto::HEARTBEAT_V3_MS;
use std::net::IpAddr;

/// RTT hysteresis: a same-tier candidate must beat the incumbent by at least this much.
pub const RTT_HYSTERESIS_US: i64 = 300;
/// A strictly better tier must stay the best for this long before switching.
pub const TIER_UPGRADE_STABLE_US: i64 = 2_000_000;
/// EWMA smoothing denominator (`alpha = 1/8`).
pub const EWMA_DIV: i64 = 8;

/// Interface-name prefixes that never carry probes or media (AWDL, low-latency WLAN, tunnels,
/// VM / container bridges).
const EXCLUDED_PREFIXES: &[&str] = &[
    "awdl",
    "llw",
    "utun",
    "docker",
    "veth",
    "br-",
    "virbr",
    "vmnet",
    "vboxnet",
    "vethernet",
    "tailscale",
    "gif",
    "stf",
    "anpi",
];

/// Whether an interface must be excluded from selection by name.
pub fn is_excluded_nic_name(name: &str) -> bool {
    let n = name.to_ascii_lowercase();
    EXCLUDED_PREFIXES.iter().any(|p| n.starts_with(p))
}

/// Whether `ip` is link-local (`169.254.0.0/16` or `fe80::/10`).
pub fn is_link_local(ip: &IpAddr) -> bool {
    match ip {
        IpAddr::V4(v4) => v4.is_link_local(),
        IpAddr::V6(v6) => (v6.segments()[0] & 0xffc0) == 0xfe80,
    }
}

/// Classifies an interface; `None` means "excluded".
///
/// Link-local wired interfaces (Thunderbolt/USB-C bridge) are `DirectWired`, other wired
/// interfaces `WiredLan`, everything else `Wifi`.
pub fn classify_nic_tier(name: &str, ip: &IpAddr, is_wired: bool) -> Option<NicTier> {
    if is_excluded_nic_name(name) {
        return None;
    }
    Some(match (is_wired, is_link_local(ip)) {
        (true, true) => NicTier::DirectWired,
        (true, false) => NicTier::WiredLan,
        (false, _) => NicTier::Wifi,
    })
}

#[derive(Clone, Debug)]
struct Candidate {
    info: NicInfo,
    ewma_us: Option<i64>,
}

/// Picks the best NIC per `(tier, rtt_ewma)` with make-before-break hysteresis.
#[derive(Clone, Debug, Default)]
pub struct NicSelector {
    cands: Vec<Candidate>,
    current: Option<NicId>,
    /// `(candidate, since_us)` of a strictly-better-tier challenger.
    challenger: Option<(NicId, i64)>,
}

impl NicSelector {
    pub fn new() -> Self {
        Self::default()
    }

    /// Adds or updates a candidate (keeps its RTT history).
    pub fn upsert_nic(&mut self, info: NicInfo) {
        if let Some(c) = self.cands.iter_mut().find(|c| c.info.id == info.id) {
            c.info = info;
        } else {
            self.cands.push(Candidate {
                info,
                ewma_us: None,
            });
        }
    }

    /// Removes a candidate (link down). If it was current, the next `select` switches at once.
    pub fn remove_nic(&mut self, id: NicId) {
        self.cands.retain(|c| c.info.id != id);
        if self.current == Some(id) {
            self.current = None;
        }
        if matches!(self.challenger, Some((c, _)) if c == id) {
            self.challenger = None;
        }
    }

    /// Feeds an `MDC1` RTT sample for `id`; unknown ids are ignored.
    pub fn record_rtt(&mut self, id: NicId, rtt_us: i64) {
        let rtt_us = rtt_us.max(0);
        if let Some(c) = self.cands.iter_mut().find(|c| c.info.id == id) {
            c.ewma_us = Some(match c.ewma_us {
                None => rtt_us,
                Some(prev) => prev + (rtt_us - prev) / EWMA_DIV,
            });
        }
    }

    /// Smoothed RTT of `id`.
    pub fn rtt_ewma_us(&self, id: NicId) -> Option<i64> {
        self.cands
            .iter()
            .find(|c| c.info.id == id)
            .and_then(|c| c.ewma_us)
    }

    /// Currently selected NIC.
    pub fn current(&self) -> Option<NicId> {
        self.current
    }

    fn key(c: &Candidate) -> (NicTier, i64) {
        (c.info.tier, c.ewma_us.unwrap_or(i64::MAX))
    }

    /// Evaluates the selection at `now_us` and returns the (possibly new) current NIC.
    pub fn select(&mut self, now_us: i64) -> Option<NicId> {
        let best = self.cands.iter().min_by_key(|c| Self::key(c))?;
        let best_id = best.info.id;
        let Some(cur_id) = self.current else {
            self.current = Some(best_id);
            self.challenger = None;
            return self.current;
        };
        if cur_id == best_id {
            self.challenger = None;
            return self.current;
        }
        let cur = self.cands.iter().find(|c| c.info.id == cur_id)?;
        let (best_tier, best_rtt) = Self::key(best);
        let (cur_tier, cur_rtt) = Self::key(cur);
        let switch = if best_tier < cur_tier {
            match self.challenger {
                Some((id, since)) if id == best_id => now_us - since >= TIER_UPGRADE_STABLE_US,
                _ => {
                    self.challenger = Some((best_id, now_us));
                    false
                }
            }
        } else {
            self.challenger = None;
            // Same tier (the best candidate is minimal by tier): strictly lower RTT by margin.
            if best_rtt == i64::MAX {
                false
            } else if cur_rtt == i64::MAX {
                true
            } else {
                cur_rtt - best_rtt >= RTT_HYSTERESIS_US
            }
        };
        if switch {
            self.current = Some(best_id);
            self.challenger = None;
        }
        self.current
    }
}

/// Edge-triggered result of [`HeartbeatTracker::poll`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HeartbeatStatus {
    /// Heartbeat periods elapsed without any received frame.
    pub missed: u32,
    /// A heartbeat ping is due now.
    pub send_ping: bool,
    /// Missed `>= 2` periods: tear down and reconnect (fires once per outage).
    pub reconnect: bool,
    /// Missed `>= 6` periods: trigger a clock-leader re-election (fires once per outage).
    pub reelect_clock: bool,
}

/// Heartbeat liveness tracker (v3: 500 ms period; v2 peers: 2000 ms / 2500 ms timeout).
#[derive(Clone, Debug)]
pub struct HeartbeatTracker {
    period_us: i64,
    reconnect_after_us: i64,
    reelect_after_us: Option<i64>,
    last_rx_us: i64,
    next_ping_us: i64,
    reconnect_fired: bool,
    reelect_fired: bool,
}

impl HeartbeatTracker {
    /// v3 peer: 500 ms period, reconnect after 2 missed, clock re-election after 6 missed.
    pub fn v3(now_us: i64) -> Self {
        let period = i64::from(HEARTBEAT_V3_MS) * 1_000;
        Self::with_period(now_us, period, 2 * period, Some(6 * period))
    }

    /// Legacy v2 peer: 2000 ms heartbeat, 2500 ms timeout, no clock re-election.
    pub fn legacy_v2(now_us: i64) -> Self {
        Self::with_period(now_us, 2_000_000, 2_500_000, None)
    }

    fn with_period(now_us: i64, period: i64, reconnect: i64, reelect: Option<i64>) -> Self {
        Self {
            period_us: period,
            reconnect_after_us: reconnect,
            reelect_after_us: reelect,
            last_rx_us: now_us,
            next_ping_us: now_us + period,
            reconnect_fired: false,
            reelect_fired: false,
        }
    }

    /// Heartbeat period in microseconds.
    pub fn period_us(&self) -> i64 {
        self.period_us
    }

    /// Records any liveness evidence (heartbeat pong or any decoded frame).
    pub fn on_rx(&mut self, now_us: i64) {
        self.last_rx_us = now_us;
        self.reconnect_fired = false;
        self.reelect_fired = false;
    }

    /// Advances the tracker to `now_us`.
    pub fn poll(&mut self, now_us: i64) -> HeartbeatStatus {
        let silent = (now_us - self.last_rx_us).max(0);
        let mut st = HeartbeatStatus {
            missed: (silent / self.period_us) as u32,
            ..HeartbeatStatus::default()
        };
        if now_us >= self.next_ping_us {
            st.send_ping = true;
            let behind = (now_us - self.next_ping_us) / self.period_us + 1;
            self.next_ping_us += behind * self.period_us;
        }
        if silent >= self.reconnect_after_us && !self.reconnect_fired {
            self.reconnect_fired = true;
            st.reconnect = true;
        }
        if let Some(limit) = self.reelect_after_us {
            if silent >= limit && !self.reelect_fired {
                self.reelect_fired = true;
                st.reelect_clock = true;
            }
        }
        st
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn nic(id: u32, tier: NicTier) -> NicInfo {
        NicInfo {
            id: NicId(id),
            name: format!("nic{id}"),
            tier,
            link_speed_mbps: 1000,
            is_wired: tier != NicTier::Wifi,
        }
    }

    #[test]
    fn classification_and_exclusions() {
        let ll4: IpAddr = "169.254.10.2".parse().unwrap();
        let ll6: IpAddr = "fe80::1".parse().unwrap();
        let lan: IpAddr = "192.168.1.5".parse().unwrap();
        assert_eq!(
            classify_nic_tier("bridge0", &ll4, true),
            Some(NicTier::DirectWired)
        );
        assert_eq!(
            classify_nic_tier("en5", &ll6, true),
            Some(NicTier::DirectWired)
        );
        assert_eq!(
            classify_nic_tier("en5", &lan, true),
            Some(NicTier::WiredLan)
        );
        assert_eq!(classify_nic_tier("en0", &lan, false), Some(NicTier::Wifi));
        for bad in [
            "awdl0",
            "llw0",
            "utun3",
            "docker0",
            "vEthernet (WSL)",
            "vmnet8",
            "br-1a2b",
        ] {
            assert_eq!(classify_nic_tier(bad, &lan, true), None, "{bad}");
        }
        assert!(!is_excluded_nic_name("en0"));
        assert!(!is_excluded_nic_name("Ethernet"));
    }

    #[test]
    fn first_select_prefers_tier_then_rtt() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::Wifi));
        s.upsert_nic(nic(2, NicTier::WiredLan));
        s.upsert_nic(nic(3, NicTier::DirectWired));
        s.record_rtt(NicId(1), 100);
        s.record_rtt(NicId(2), 400);
        s.record_rtt(NicId(3), 900);
        assert_eq!(s.select(0), Some(NicId(3)), "tier beats RTT");
        assert_eq!(NicSelector::new().select(0), None);
    }

    #[test]
    fn same_tier_switch_requires_300us_margin() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::WiredLan));
        s.upsert_nic(nic(2, NicTier::WiredLan));
        s.record_rtt(NicId(1), 1000);
        s.record_rtt(NicId(2), 1500);
        assert_eq!(s.select(0), Some(NicId(1)));
        // challenger only 200 µs better: stay
        s.record_rtt(NicId(1), 1500);
        for _ in 0..200 {
            s.record_rtt(NicId(2), 1300);
            s.record_rtt(NicId(1), 1500);
        }
        assert_eq!(s.select(1), Some(NicId(1)));
        // challenger 400 µs better: switch
        for _ in 0..200 {
            s.record_rtt(NicId(2), 1000);
        }
        assert_eq!(s.select(2), Some(NicId(2)));
        // and now the old one must beat it by 300 to flip back
        for _ in 0..200 {
            s.record_rtt(NicId(1), 800);
        }
        assert_eq!(
            s.select(3),
            Some(NicId(2)),
            "only 200 better => no flip-flop"
        );
    }

    #[test]
    fn better_tier_needs_two_seconds_of_stability() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::Wifi));
        s.record_rtt(NicId(1), 3000);
        assert_eq!(s.select(0), Some(NicId(1)));
        s.upsert_nic(nic(2, NicTier::DirectWired));
        s.record_rtt(NicId(2), 500);
        assert_eq!(
            s.select(1_000_000),
            Some(NicId(1)),
            "challenger just appeared"
        );
        assert_eq!(s.select(2_900_000), Some(NicId(1)), "1.9 s < 2 s");
        assert_eq!(s.select(3_000_000), Some(NicId(2)), "2.0 s stable");
    }

    #[test]
    fn challenger_timer_resets_when_it_loses_best_status() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::Wifi));
        s.record_rtt(NicId(1), 3000);
        s.select(0);
        s.upsert_nic(nic(2, NicTier::DirectWired));
        s.record_rtt(NicId(2), 500);
        s.select(1_000_000); // challenger since 1.0 s
        s.remove_nic(NicId(2)); // flaps away
        assert_eq!(s.select(2_000_000), Some(NicId(1)));
        s.upsert_nic(nic(2, NicTier::DirectWired));
        s.record_rtt(NicId(2), 500);
        assert_eq!(
            s.select(3_500_000),
            Some(NicId(1)),
            "timer restarted at 3.5 s"
        );
        assert_eq!(s.select(5_500_000), Some(NicId(2)));
    }

    #[test]
    fn removing_current_nic_fails_over_immediately() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::DirectWired));
        s.upsert_nic(nic(2, NicTier::Wifi));
        assert_eq!(s.select(0), Some(NicId(1)));
        s.remove_nic(NicId(1));
        assert_eq!(s.select(1), Some(NicId(2)));
        s.remove_nic(NicId(2));
        assert_eq!(s.select(2), None);
    }

    #[test]
    fn unmeasured_candidates_do_not_displace_measured_incumbent() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::WiredLan));
        s.record_rtt(NicId(1), 800);
        assert_eq!(s.select(0), Some(NicId(1)));
        s.upsert_nic(nic(2, NicTier::WiredLan));
        assert_eq!(s.select(10), Some(NicId(1)));
        assert_eq!(s.rtt_ewma_us(NicId(2)), None);
        assert_eq!(s.rtt_ewma_us(NicId(1)), Some(800));
        s.record_rtt(NicId(99), 1); // unknown id ignored
    }

    #[test]
    fn ewma_smooths_spikes() {
        let mut s = NicSelector::new();
        s.upsert_nic(nic(1, NicTier::WiredLan));
        s.record_rtt(NicId(1), 1000);
        s.record_rtt(NicId(1), 9000);
        assert_eq!(s.rtt_ewma_us(NicId(1)), Some(2000));
        s.record_rtt(NicId(1), -5);
        assert!(s.rtt_ewma_us(NicId(1)).unwrap() < 2000);
    }

    #[test]
    fn heartbeat_v3_timeline() {
        let ms = 1_000i64;
        let mut hb = HeartbeatTracker::v3(0);
        assert_eq!(hb.period_us(), 500_000);
        assert_eq!(hb.poll(100 * ms), HeartbeatStatus::default());
        let st = hb.poll(500 * ms);
        assert!(st.send_ping && !st.reconnect);
        assert_eq!(st.missed, 1);
        assert!(!hb.poll(600 * ms).send_ping);
        // 1000 ms silent => 2 missed => reconnect (once)
        let st = hb.poll(1_000 * ms);
        assert!(st.reconnect && !st.reelect_clock && st.missed == 2 && st.send_ping);
        assert!(!hb.poll(1_100 * ms).reconnect);
        assert!(!hb.poll(2_900 * ms).reelect_clock);
        let st = hb.poll(3_000 * ms);
        assert!(st.reelect_clock && st.missed == 6);
        assert!(!hb.poll(3_500 * ms).reelect_clock, "edge triggered");
        // recovery re-arms
        hb.on_rx(4_000 * ms);
        assert_eq!(hb.poll(4_100 * ms).missed, 0);
        assert!(hb.poll(5_000 * ms).reconnect);
    }

    #[test]
    fn heartbeat_one_missed_period_is_tolerated() {
        let mut hb = HeartbeatTracker::v3(0);
        hb.poll(500_000);
        hb.on_rx(700_000);
        let st = hb.poll(1_100_000);
        assert!(!st.reconnect);
        assert_eq!(st.missed, 0);
    }

    #[test]
    fn heartbeat_legacy_v2_uses_2s_period_and_2_5s_timeout() {
        let mut hb = HeartbeatTracker::legacy_v2(0);
        assert!(hb.poll(2_000_000).send_ping);
        assert!(!hb.poll(2_400_000).reconnect);
        assert!(hb.poll(2_500_000).reconnect);
        let st = hb.poll(60_000_000);
        assert!(
            !st.reelect_clock,
            "v2 peers never trigger clock re-election"
        );
    }

    #[test]
    fn heartbeat_catches_up_after_long_stall_with_single_ping() {
        let mut hb = HeartbeatTracker::v3(0);
        assert!(hb.poll(10_000_000).send_ping);
        assert!(!hb.poll(10_100_000).send_ping);
    }
}
