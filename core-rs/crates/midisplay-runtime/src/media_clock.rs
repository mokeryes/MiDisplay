//! Receiver-owned M2 timeline. Every source is measured directly. Never feed
//! offsets from different machines into a single drift estimator.
use midisplay_clock::{
    election::LeaderElection,
    hull::{validate_sample, SampleWindow},
    HullSolveResult, NodeClockDescriptor, ProbeSample, DEFAULT_MAX_VALID_RTT_US,
};
use midisplay_proto::{HostId, HostShortId};
use std::collections::BTreeMap;

const STALE: i64 = 1_500_000;
const PROBE: u8 = 0xfe;
pub const SIZE: usize = 100;
#[derive(Default)]
struct Path {
    pending: Option<i64>,
    last_good: Option<i64>,
    window: SampleWindow,
    node: Option<NodeClockDescriptor>,
    offset: i64,
    slope: f64,
    was_measured: Option<bool>,
    clock_gen: u8,
}
impl Path {
    fn sample(&mut self, sample: ProbeSample) -> Option<u32> {
        if self.pending != Some(sample.t1_us) {
            return None;
        }
        let point = validate_sample(sample, self.window.is_empty(), DEFAULT_MAX_VALID_RTT_US)?;
        self.pending = None;
        if !self.fresh(sample.t4_us) {
            self.window.clear()
        }
        if self.window.push(point) {
            return None;
        }
        let HullSolveResult::Bounds(bounds) = self.window.solve_hull(sample.t4_us, 0) else {
            self.window.clear();
            self.last_good = None;
            return None;
        };
        self.offset = ((bounds.theta_lo_us + bounds.theta_hi_us) * 0.5).round() as i64;
        self.slope = (bounds.alpha_lo_ppm + bounds.alpha_hi_ppm) * 0.5;
        self.last_good = Some(sample.t4_us);
        Some(bounds.uncertainty_us)
    }
    fn fresh(&self, now: i64) -> bool {
        self.last_good
            .is_some_and(|last| (0..STALE).contains(&now.saturating_sub(last)))
    }
    fn map(&self, ts: i64, now: i64) -> Option<i64> {
        if !self.fresh(now) {
            return None;
        }
        let drift = ((now - self.last_good?) as f64 * self.slope / 1e6).round() as i64;
        let local = ts.checked_sub(self.offset)?.checked_sub(drift)?;
        (local.abs_diff(now) <= 2_000_000).then_some(local)
    }
}

pub struct MediaClock {
    me: NodeClockDescriptor,
    election: LeaderElection,
    paths: BTreeMap<HostShortId, Path>,
}

fn descriptor(id: &str, short: u32, tier: u8) -> Option<NodeClockDescriptor> {
    let short_id = HostShortId::from_raw(short)?;
    let host_id = HostId::parse(&id.to_ascii_lowercase()).ok()?;
    Some(NodeClockDescriptor {
        host_id,
        short_id,
        os_clock_tier: tier,
        boot_stability_class: 1,
    })
}

fn read(p: &[u8], at: usize) -> i64 {
    i64::from_be_bytes(p[at..at + 8].try_into().unwrap())
}

impl MediaClock {
    pub fn new(id: &str, short: u32, tier: u8) -> Option<Self> {
        let me = descriptor(id, short, tier)?;
        Some(Self {
            election: LeaderElection::new(me.clone(), 0),
            me,
            paths: BTreeMap::new(),
        })
    }
    pub fn leader(&self) -> u32 {
        self.election.current_leader_id().get()
    }
    fn packet(&self, out: &mut [u8; SIZE], kind: u8, times: [i64; 3]) {
        out.fill(0);
        out[..8].copy_from_slice(&[77, 68, 65, 50, 0x90, PROBE, kind, self.me.os_clock_tier]);
        out[8..12].copy_from_slice(&self.me.short_id.get().to_be_bytes());
        for (slot, t) in out[40..64].chunks_exact_mut(8).zip(times) {
            slot.copy_from_slice(&t.to_be_bytes())
        }
        out[64..].copy_from_slice(self.me.host_id.as_str().as_bytes());
    }
    /// Input has already passed AEAD and replay checks. Output bits: render, send probe.
    pub fn receive(
        &mut self,
        p: &mut [u8],
        arrival: i64,
        now: i64,
        out: &mut [u8; SIZE],
    ) -> Option<u8> {
        if p.len() < 40 || arrival < 0 || now < arrival {
            return None;
        }
        let raw = u32::from_be_bytes(p[8..12].try_into().ok()?);
        let src = HostShortId::from_raw(raw)?;
        if src == self.me.short_id {
            return None;
        }
        if p[5] == PROBE {
            if p.len() != SIZE || p[7] > 3 {
                return None;
            }
            let t1 = read(p, 40);
            if p[6] == 1 {
                self.packet(out, 2, [t1, arrival, now]);
                return Some(2);
            }
            if p[6] != 2 {
                return None;
            }
            let node = descriptor(std::str::from_utf8(&p[64..]).ok()?, raw, p[7])?;
            let path = self.paths.get_mut(&src)?;
            let uncertainty = path.sample(ProbeSample {
                t1_us: t1,
                t2_us: read(p, 48),
                t3_us: read(p, 56),
                t4_us: arrival,
            })?;
            path.node = Some(node);
            self.election.record_peer_uncertainty(src, uncertainty, now);
            let live: Vec<_> = self
                .paths
                .values()
                .filter(|x| x.fresh(now))
                .filter_map(|x| x.node.clone())
                .collect();
            self.election.on_membership(now, &live);
            return Some(0);
        }
        if !self.paths.contains_key(&src) {
            self.paths.retain(|_, x| {
                x.fresh(now) || x.pending.is_some_and(|t| now.saturating_sub(t) < STALE)
            });
            if self.paths.len() >= 32 {
                return None;
            }
        }
        let leader = self.election.current_leader_id() == src;
        let path = self.paths.entry(src).or_default();
        let mapped = path.map(read(p, 16), arrival);
        let is_measured = mapped.is_some();
        if path.was_measured.is_some_and(|prev| prev != is_measured) {
            path.clock_gen = path.clock_gen.wrapping_add(1);
            p[30] |= midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;
        } else {
            p[30] &= !midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;
        }
        path.was_measured = Some(is_measured);
        p[31] = path.clock_gen;
        let ts = mapped.unwrap_or_else(|| {
            p[24..28].fill(0); // No absolute priming on an unmeasured or stale path.
            arrival
        });
        p[16..24].copy_from_slice(&ts.to_be_bytes());
        let interval = if !path.fresh(now) || path.window.len() < 4 {
            100_000
        } else if leader {
            250_000
        } else {
            500_000
        };
        if now.saturating_sub(path.pending.or(path.last_good).unwrap_or(-interval)) >= interval {
            path.pending = Some(now);
            self.packet(out, 1, [now, 0, 0]);
            return Some(3);
        }
        Some(1)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn node(i: u32, tier: u8) -> MediaClock {
        MediaClock::new(&format!("{i:08x}-0000-0000-0000-000000000000"), i, tier).unwrap()
    }
    fn exchange(sink: &mut MediaClock, source: &mut MediaClock, t: i64, delta: i64) {
        let mut data = [0u8; 40];
        data[8..12].copy_from_slice(&source.me.short_id.get().to_be_bytes());
        let mut req = [0; SIZE];
        let mut reply = [0; SIZE];
        assert_eq!(sink.receive(&mut data, t, t, &mut req), Some(3));
        assert_eq!(
            source.receive(&mut req, t + delta + 100, t + delta + 110, &mut reply),
            Some(2)
        );
        assert_eq!(
            sink.receive(&mut reply, t + 210, t + 210, &mut req),
            Some(0)
        );
        assert_eq!(sink.receive(&mut reply, t + 211, t + 211, &mut req), None);
        data[16..24].copy_from_slice(&(t + delta).to_be_bytes());
        assert_eq!(sink.receive(&mut data, t + 500, t + 500, &mut req), Some(1));
        assert_eq!(read(&data, 16), t);
    }
    #[test]
    fn independent_sources_and_leader_loss() {
        let (mut sink, mut a, mut b) = (node(3, 1), node(1, 0), node(2, 1));
        for i in 0..6 {
            exchange(&mut sink, &mut a, 50_000_000 + i * 600_000, -20_000_000);
            exchange(&mut sink, &mut b, 50_010_000 + i * 600_000, 80_000_000);
        }
        assert_eq!(sink.leader(), 1);
        for i in 1..=10 {
            exchange(&mut sink, &mut b, 53_010_000 + i * 600_000, 80_000_000);
        }
        assert_eq!(sink.leader(), 2);
        assert_eq!(sink.paths[&a.me.short_id].map(30_000_000, 59_000_000), None);
    }
}
