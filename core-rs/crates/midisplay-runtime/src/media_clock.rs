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

fn write_probe_packet(me: &NodeClockDescriptor, out: &mut [u8; SIZE], kind: u8, times: [i64; 3]) {
    out.fill(0);
    out[..8].copy_from_slice(&[77, 68, 65, 50, 0x90, PROBE, kind, me.os_clock_tier]);
    out[8..12].copy_from_slice(&me.short_id.get().to_be_bytes());
    for (slot, t) in out[40..64].chunks_exact_mut(8).zip(times) {
        slot.copy_from_slice(&t.to_be_bytes());
    }
    out[64..].copy_from_slice(me.host_id.as_str().as_bytes());
}

/// Builds a 100-byte plaintext MDA2 `0xfe` `kind=1` active probe/NAT-punch request.
/// Stateless and lock-free; returns `false` without mutating `out` if `os_tier > 3`,
/// `local_short_id == 0`, or `local_host_id` is not a valid 36-char canonical UUID.
pub fn build_probe_request(
    local_host_id: &str,
    local_short_id: u32,
    os_tier: u8,
    t1_us: i64,
    out: &mut [u8; SIZE],
) -> bool {
    if os_tier > 3 {
        return false;
    }
    let Some(me) = descriptor(local_host_id, local_short_id, os_tier) else {
        return false;
    };
    write_probe_packet(&me, out, 1, [t1_us, 0, 0]);
    true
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
        write_probe_packet(&self.me, out, kind, times);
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
            let Some(path) = self.paths.get_mut(&src) else {
                return Some(0);
            };
            let Some(uncertainty) = path.sample(ProbeSample {
                t1_us: t1,
                t2_us: read(p, 48),
                t3_us: read(p, 56),
                t4_us: arrival,
            }) else {
                return Some(0);
            };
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
        // Duplicate / already-consumed probe reply is a routine filter ignore, not malformed.
        assert_eq!(
            sink.receive(&mut reply, t + 211, t + 211, &mut req),
            Some(0)
        );
        assert_eq!(sink.paths[&source.me.short_id].last_good, Some(t + 210));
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

    #[test]
    fn probe_reply_routine_filters_return_some_zero_while_malformed_returns_none() {
        let (mut sink, mut src) = (node(1, 0), node(2, 1));
        let mut data = [0u8; 40];
        data[8..12].copy_from_slice(&src.me.short_id.get().to_be_bytes());
        let mut req = [0u8; SIZE];
        let mut reply = [0u8; SIZE];
        let mut scratch = [0u8; SIZE];

        // 1. Trigger probe request at t0.
        let t0 = 10_000_000i64;
        assert_eq!(sink.receive(&mut data, t0, t0, &mut req), Some(3));
        assert_eq!(
            src.receive(&mut req, t0 + 100, t0 + 110, &mut reply),
            Some(2)
        );

        // 1a. Mismatched pending t1 -> routine ignore Some(0), preserves pending!
        let mut wrong_t1 = reply;
        wrong_t1[47] ^= 1;
        assert_eq!(
            sink.receive(&mut wrong_t1, t0 + 210, t0 + 210, &mut scratch),
            Some(0)
        );
        assert_eq!(sink.paths[&src.me.short_id].pending, Some(t0));
        assert_eq!(sink.paths[&src.me.short_id].last_good, None);

        // 1b. validate_sample rejection (RTT > 500 ms bootstrap cap) -> routine ignore Some(0).
        let mut slow_reply = reply;
        assert_eq!(
            sink.receive(&mut slow_reply, t0 + 700_000, t0 + 700_000, &mut scratch),
            Some(0)
        );
        assert_eq!(sink.paths[&src.me.short_id].last_good, None);

        // Valid reply succeeds and establishes low-RTT baseline (~200 us).
        assert_eq!(
            sink.receive(&mut reply, t0 + 210, t0 + 210, &mut scratch),
            Some(0)
        );
        assert_eq!(sink.paths[&src.me.short_id].last_good, Some(t0 + 210));

        // 2. Window spike filter (`window.push(point) == true`, RTT = 45 ms >> 1.2 ms threshold)
        //    returns Some(0) and leaves previous last_good untouched.
        let t1 = t0 + 200_000;
        assert_eq!(sink.receive(&mut data, t1, t1, &mut req), Some(3));
        assert_eq!(
            src.receive(&mut req, t1 + 1_000, t1 + 1_010, &mut reply),
            Some(2)
        );
        assert_eq!(
            sink.receive(&mut reply, t1 + 45_010, t1 + 45_010, &mut scratch),
            Some(0)
        );
        assert_eq!(sink.paths[&src.me.short_id].last_good, Some(t0 + 210));

        // 3. HullSolveResult::Discontinuity (sudden +50 ms clock offset jump) returns Some(0)
        //    and clears window/last_good for re-convergence.
        let t2 = t1 + 200_000;
        assert_eq!(sink.receive(&mut data, t2, t2, &mut req), Some(3));
        assert_eq!(
            src.receive(&mut req, t2 + 50_000 + 100, t2 + 50_000 + 110, &mut reply),
            Some(2)
        );
        assert_eq!(
            sink.receive(&mut reply, t2 + 210, t2 + 210, &mut scratch),
            Some(0)
        );
        assert_eq!(sink.paths[&src.me.short_id].last_good, None);

        // 4. Truly malformed probe frames still return None (mapped to -2 in md_media_receive).
        let mut bad_kind = reply;
        bad_kind[6] = 3;
        assert_eq!(
            sink.receive(&mut bad_kind, t2 + 300, t2 + 300, &mut scratch),
            None
        );
        let mut bad_tier = reply;
        bad_tier[7] = 4;
        assert_eq!(
            sink.receive(&mut bad_tier, t2 + 300, t2 + 300, &mut scratch),
            None
        );
        let mut short_probe = [0u8; 60];
        short_probe.copy_from_slice(&reply[..60]);
        assert_eq!(
            sink.receive(&mut short_probe, t2 + 300, t2 + 300, &mut scratch),
            None
        );
    }

    #[test]
    fn build_probe_request_matches_packet_validates_inputs_and_handles_untracked_reply() {
        let mut local = node(1, 0);
        let mut remote = node(2, 1);
        let host_id = "00000001-0000-0000-0000-000000000000";
        let t1_us = 12_345_678i64;

        let mut built = [0xAAu8; SIZE];
        assert!(build_probe_request(host_id, 1, 0, t1_us, &mut built));

        let mut expected = [0xBBu8; SIZE];
        local.packet(&mut expected, 1, [t1_us, 0, 0]);
        assert_eq!(built, expected);

        // Invalid parameters must return false without mutating the output buffer.
        let sentinel = [0x5Au8; SIZE];
        let mut out = sentinel;
        assert!(!build_probe_request(host_id, 0, 0, t1_us, &mut out));
        assert_eq!(out, sentinel);
        assert!(!build_probe_request(host_id, 1, 4, t1_us, &mut out));
        assert_eq!(out, sentinel);
        assert!(!build_probe_request("not-a-valid-uuid", 1, 0, t1_us, &mut out));
        assert_eq!(out, sentinel);
        assert!(!build_probe_request(
            "zzzzzzzz-0000-0000-0000-000000000000",
            1,
            0,
            t1_us,
            &mut out
        ));
        assert_eq!(out, sentinel);

        // Peer responds to kind=1 active probe with Some(2) and a kind=2 reply.
        let mut reply = [0u8; SIZE];
        assert_eq!(
            remote.receive(&mut built, t1_us + 100, t1_us + 110, &mut reply),
            Some(2)
        );
        assert_eq!(reply[5], PROBE);
        assert_eq!(reply[6], 2);

        // Sending that reply back to local clock with no established path/pending returns Some(0)
        // cleanly without creating or polluting a clock path.
        let mut scratch = [0u8; SIZE];
        assert!(local.paths.is_empty());
        assert_eq!(
            local.receive(&mut reply, t1_us + 210, t1_us + 210, &mut scratch),
            Some(0)
        );
        assert!(local.paths.is_empty());
    }
}
