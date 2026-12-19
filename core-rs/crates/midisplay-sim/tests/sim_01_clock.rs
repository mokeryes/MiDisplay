#![forbid(unsafe_code)]

//! SIM-01: 3-node unified clock 30-minute drift convergence, Theorem 4.1 zero-step
//! leader failover handover, `on_resume()` wake recovery, and `awdl0` 45 ms spike immunity
//! (RUST_CORE_SPEC §4, §8.1 `SIM-01`).

use midisplay_clock::{
    ClockConfig, ClockEffect, ClockMode, NodeClockDescriptor, ProbeSample, UnifiedClockEngine,
    FAILOVER_TIMEOUT_US, MAX_UNCERTAINTY_US, PROBE_INTERVAL_COLD_START_US,
};
use midisplay_proto::HostId;
use midisplay_sim::{
    percentile_i64, CrystalClock, JitterDistribution, LinkConfig, SimLink, SplitMix64,
    VirtualClock,
};
use std::sync::Arc;

fn make_desc(uuid: &str, tier: u8, stability: u8) -> NodeClockDescriptor {
    let host_id = HostId::parse(uuid).unwrap();
    NodeClockDescriptor {
        short_id: host_id.short_id(),
        host_id,
        os_clock_tier: tier,
        boot_stability_class: stability,
    }
}

/// Completes one synchronous probe round-trip from `follower_clock` to `leader_clock`
/// across `link`, returning `Some(ProbeSample)` unless dropped.
fn exchange_probe(
    send_true_us: i64,
    follower_clock: &CrystalClock,
    leader_clock: &CrystalClock,
    link: &mut SimLink,
    force_spike: bool,
    rng: &mut SplitMix64,
) -> Option<ProbeSample> {
    let (d_fwd, dwell, d_back) = link.sample_probe_trip(send_true_us, force_spike, rng)?;
    let t1_us = follower_clock.true_to_local_us(send_true_us);
    let t2_us = leader_clock.true_to_local_us(send_true_us + d_fwd);
    let t3_us = leader_clock.true_to_local_us(send_true_us + d_fwd + dwell);
    let t4_us = follower_clock.true_to_local_us(send_true_us + d_fwd + dwell + d_back);
    Some(ProbeSample {
        t1_us,
        t2_us,
        t3_us,
        t4_us,
    })
}

#[test]
fn sim_01_three_node_30min_drift_and_zero_step_failover() {
    let start_true_us: i64 = 10_000_000;
    let world = Arc::new(VirtualClock::new(start_true_us));

    // Node A: macOS (tier 0, 0 ppm) — initial reference leader
    // Node B: Windows (tier 1, +85 ppm)
    // Node C: Linux (tier 2, -95 ppm)
    let desc_a = make_desc("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);
    let desc_b = make_desc("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let desc_c = make_desc("11111111-1111-4111-8111-111111111111", 2, 0);

    let clk_a = Arc::new(CrystalClock::new(Arc::clone(&world), 0, 0.0));
    let clk_b = Arc::new(CrystalClock::new(Arc::clone(&world), 3_000_000, 85.0));
    let clk_c = Arc::new(CrystalClock::new(Arc::clone(&world), -2_000_000, -95.0));

    let (mut eng_a, rdr_a) = UnifiedClockEngine::new(
        ClockConfig::default(),
        clk_a.clone(),
        desc_a.clone(),
    );
    let (mut eng_b, rdr_b) = UnifiedClockEngine::new(
        ClockConfig::default(),
        clk_b.clone(),
        desc_b.clone(),
    );
    let (mut eng_c, rdr_c) = UnifiedClockEngine::new(
        ClockConfig::default(),
        clk_c.clone(),
        desc_c.clone(),
    );

    let all_nodes = [desc_a.clone(), desc_b.clone(), desc_c.clone()];
    eng_a.on_membership(clk_a.true_to_local_us(start_true_us), &all_nodes);
    eng_b.on_membership(clk_b.true_to_local_us(start_true_us), &all_nodes);
    eng_c.on_membership(clk_c.true_to_local_us(start_true_us), &all_nodes);

    assert_eq!(eng_a.mode(), ClockMode::Leader);
    assert_eq!(rdr_b.snapshot().leader_short_id, desc_a.short_id.get());
    assert_eq!(rdr_c.snapshot().leader_short_id, desc_a.short_id.get());

    let mut rng = SplitMix64::new(0x51A0_0001_2026_1220);
    let mut link_ba = SimLink::new(LinkConfig::clean_wired_lan());
    let mut link_ca = SimLink::new(LinkConfig::clean_wired_lan());
    let mut link_cb = SimLink::new(LinkConfig::clean_wired_lan());

    let phase1_end = start_true_us + 900 * 1_000_000; // 15 minutes
    let phase2_end = start_true_us + 1_800 * 1_000_000; // 30 minutes
    let convergence_guard = start_true_us + 15 * 1_000_000;

    let mut prev_u_a = rdr_a.local_to_unified_us(clk_a.true_to_local_us(start_true_us));
    let mut prev_u_b: Option<i64> = None;
    let mut prev_u_c: Option<i64> = None;

    let mut errs_b_p1 = Vec::with_capacity(2_000);
    let mut errs_c_p1 = Vec::with_capacity(2_000);
    let mut next_probe_b = start_true_us + eng_b.next_probe_interval_us();
    let mut next_probe_c = start_true_us + eng_c.next_probe_interval_us();

    // --- Phase 1: 0..15 min (Node A active leader, B = +85 ppm, C = -95 ppm) ---
    let mut t_true = start_true_us;
    let mut last_probe_b_true = start_true_us;
    while t_true < phase1_end {
        let next_t = next_probe_b.min(next_probe_c).min(phase1_end);
        t_true = next_t;
        world.set_us(t_true);

        if t_true == next_probe_b {
            if let Some(sample) = exchange_probe(t_true, &clk_b, &clk_a, &mut link_ba, false, &mut rng) {
                eng_b.on_probe_reply(desc_a.short_id, sample);
                last_probe_b_true = t_true;
            }
            next_probe_b = t_true + eng_b.next_probe_interval_us();
        }
        if t_true == next_probe_c {
            if let Some(sample) = exchange_probe(t_true, &clk_c, &clk_a, &mut link_ca, false, &mut rng) {
                eng_c.on_probe_reply(desc_a.short_id, sample);
            }
            next_probe_c = t_true + eng_c.next_probe_interval_us();
        }

        let u_a = rdr_a.local_to_unified_us(clk_a.true_to_local_us(t_true));
        let u_b = rdr_b.local_to_unified_us(clk_b.true_to_local_us(t_true));
        let u_c = rdr_c.local_to_unified_us(clk_c.true_to_local_us(t_true));

        assert!(u_a > prev_u_a, "Node A unified time regressed at t={t_true}");
        prev_u_a = u_a;

        // Enforce strict monotonicity on followers from their first bootstrap lock onward
        // (initial lock snaps from unsynchronized local clock onto Node A's axis).
        if eng_b.estimated_offset_us(clk_b.true_to_local_us(t_true)).is_some() {
            if let Some(prev) = prev_u_b {
                assert!(u_b.0 > prev, "Node B unified time regressed at t={t_true}: {} <= {prev}", u_b.0);
            }
            prev_u_b = Some(u_b.0);
        }
        if eng_c.estimated_offset_us(clk_c.true_to_local_us(t_true)).is_some() {
            if let Some(prev) = prev_u_c {
                assert!(u_c.0 > prev, "Node C unified time regressed at t={t_true}: {} <= {prev}", u_c.0);
            }
            prev_u_c = Some(u_c.0);
        }

        if t_true >= convergence_guard {
            let err_b = (u_b.0 - u_a.0).abs();
            let err_c = (u_c.0 - u_a.0).abs();
            errs_b_p1.push(err_b);
            errs_c_p1.push(err_c);
            assert!(
                err_b < 500,
                "Phase 1 Node B error {err_b} us >= 500 us at t={}s",
                (t_true - start_true_us) / 1_000_000
            );
            assert!(
                err_c < 500,
                "Phase 1 Node C error {err_c} us >= 500 us at t={}s",
                (t_true - start_true_us) / 1_000_000
            );
        }
    }

    let p99_b = percentile_i64(&mut errs_b_p1, 99.0);
    let p99_c = percentile_i64(&mut errs_c_p1, 99.0);
    assert!(p99_b < 350, "Phase 1 Node B P99={p99_b} us >= 350 us");
    assert!(p99_c < 350, "Phase 1 Node C P99={p99_c} us >= 350 us");
    assert!(
        (eng_b.estimated_crystal_skew_ppm() - (-85.0)).abs() < 2.0,
        "Node B skew est (A - B)={}",
        eng_b.estimated_crystal_skew_ppm()
    );
    assert!(
        (eng_c.estimated_crystal_skew_ppm() - 95.0).abs() < 2.0,
        "Node C skew est (A - C)={}",
        eng_c.estimated_crystal_skew_ppm()
    );

    // --- Minute 15: Node A drops offline -> 3 s failover -> Node B becomes Leader (0 us jump) ---
    let survivors = [desc_b.clone(), desc_c.clone()];
    let drop_local_b = clk_b.true_to_local_us(phase1_end);
    eng_b.on_membership(drop_local_b, &survivors);

    // 2.998 s after Node B's last reply from A (accounting for +85 ppm skew): must stay in holdover.
    let pre_failover_true = last_probe_b_true + FAILOVER_TIMEOUT_US - 2_000;
    world.set_us(pre_failover_true);
    let pre_b_local = clk_b.true_to_local_us(pre_failover_true);
    let pre_c_local = clk_c.true_to_local_us(pre_failover_true);
    eng_b.on_membership(pre_b_local, &survivors);
    assert_eq!(rdr_b.snapshot().leader_short_id, desc_a.short_id.get());
    let u_b_hold = rdr_b.local_to_unified_us(pre_b_local);
    let u_c_hold = rdr_c.local_to_unified_us(pre_c_local);
    let mut prev_u_b = prev_u_b.expect("Node B must have locked in Phase 1");
    let mut prev_u_c = prev_u_c.expect("Node C must have locked in Phase 1");
    assert!(u_b_hold.0 > prev_u_b);
    assert!(u_c_hold.0 > prev_u_c);
    prev_u_b = u_b_hold.0;
    prev_u_c = u_c_hold.0;

    // 3.1 s after outage (guarantees Node B's skewed local delta >= 3.0 s): failover executes.
    let failover_true = last_probe_b_true + FAILOVER_TIMEOUT_US + 100_000;
    world.set_us(failover_true);
    let fo_b_local = clk_b.true_to_local_us(failover_true);
    let fo_c_local = clk_c.true_to_local_us(failover_true);

    let b_before = rdr_b.local_to_unified_us(fo_b_local);
    eng_b.on_membership(fo_b_local, &survivors);
    let b_after = rdr_b.local_to_unified_us(fo_b_local);
    assert_eq!(b_before, b_after, "Theorem 4.1: Node B takeover jump must be 0 us");
    assert_eq!(eng_b.mode(), ClockMode::Leader);
    assert!(b_after.0 > prev_u_b);
    prev_u_b = b_after.0;

    let mut fx_b = Vec::new();
    eng_b.poll(fo_b_local, &mut fx_b);
    let announce = fx_b
        .into_iter()
        .find_map(|e| match e {
            ClockEffect::BroadcastEpoch(a) => Some(a),
            _ => None,
        })
        .expect("Node B must broadcast EpochAnnounce upon failover");
    assert_eq!(announce.leader_short_id, desc_b.short_id);

    let c_before = rdr_c.local_to_unified_us(fo_c_local);
    eng_c.on_epoch_announce(fo_c_local, announce);
    let c_after = rdr_c.local_to_unified_us(fo_c_local);
    assert_eq!(c_before, c_after, "Theorem 4.1: Node C adoption jump must be 0 us");
    assert_eq!(rdr_c.snapshot().leader_short_id, desc_b.short_id.get());
    assert!(c_after.0 > prev_u_c);
    prev_u_c = c_after.0;

    // --- Phase 2: 15..30 min (Node B active leader, Node C smoothly converges at -180 ppm rel) ---
    let mut errs_c_p2 = Vec::with_capacity(2_000);
    let p2_conv_guard = failover_true + 15 * 1_000_000;
    t_true = failover_true;
    while t_true < phase2_end {
        let step = eng_c.next_probe_interval_us();
        t_true = (t_true + step).min(phase2_end);
        world.set_us(t_true);

        if let Some(sample) = exchange_probe(t_true, &clk_c, &clk_b, &mut link_cb, false, &mut rng) {
            eng_c.on_probe_reply(desc_b.short_id, sample);
        }

        let u_b = rdr_b.local_to_unified_us(clk_b.true_to_local_us(t_true));
        let u_c = rdr_c.local_to_unified_us(clk_c.true_to_local_us(t_true));
        assert!(u_b.0 > prev_u_b, "Phase 2 Node B unified time regressed at t={t_true}");
        assert!(u_c.0 > prev_u_c, "Phase 2 Node C unified time regressed at t={t_true}");
        prev_u_b = u_b.0;
        prev_u_c = u_c.0;

        if t_true >= p2_conv_guard {
            let err_c = (u_c.0 - u_b.0).abs();
            errs_c_p2.push(err_c);
            assert!(
                err_c < 500,
                "Phase 2 Node C error vs new leader B = {err_c} us >= 500 us at t={}s",
                (t_true - start_true_us) / 1_000_000
            );
        }
    }

    let p99_c_p2 = percentile_i64(&mut errs_c_p2, 99.0);
    assert!(p99_c_p2 < 350, "Phase 2 Node C P99={p99_c_p2} us >= 350 us");
    assert!(
        (eng_c.estimated_crystal_skew_ppm() - 180.0).abs() < 3.0,
        "Node C relative skew vs Node B (B - C = +85 - (-95)) should be ~+180 ppm, got {}",
        eng_c.estimated_crystal_skew_ppm()
    );
}

#[test]
fn sim_01_resume_recovery_and_awdl0_45ms_spike_resistance() {
    let start_true_us: i64 = 50_000_000;
    let world = Arc::new(VirtualClock::new(start_true_us));
    let mac_desc = make_desc("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);
    let win_desc = make_desc("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);

    let clk_mac = Arc::new(CrystalClock::new(Arc::clone(&world), 0, 0.0));
    let clk_win = Arc::new(CrystalClock::new(Arc::clone(&world), 1_500_000, 60.0));
    let (mut eng_win, rdr_win) = UnifiedClockEngine::new(
        ClockConfig::default(),
        clk_win.clone(),
        win_desc.clone(),
    );
    eng_win.on_membership(clk_win.true_to_local_us(start_true_us), &[mac_desc.clone(), win_desc.clone()]);

    let mut rng = SplitMix64::new(0xA4D1_0045_1000_2026);
    let mut link = SimLink::new(LinkConfig {
        base_one_way_us: 600,
        jitter: JitterDistribution::Uniform { max_us: 250 },
        random_loss_prob: 0.0,
        burst_loss_trigger_prob: 0.0,
        burst_loss_min_len: 0,
        burst_loss_max_len: 0,
        awdl0_period_us: Some(1_000_000),
        awdl0_spike_rtt_us: 45_000,
        awdl0_window_us: 250_000, // hit probes on periodic 1 s boundaries
        awdl0_asymmetric: true,
        link_down: false,
    });

    // Run 60 s with periodic 45 ms asymmetric awdl0 spikes every 1000 ms.
    let mut errs = Vec::new();
    let mut t_true = start_true_us;
    let mut last_spike_true = start_true_us;
    for step in 0..240 {
        t_true += 250_000;
        world.set_us(t_true);
        let force_spike = step >= 8 && (t_true - last_spike_true >= 1_000_000);
        if force_spike {
            last_spike_true = t_true;
        }
        if let Some(sample) = exchange_probe(t_true, &clk_win, &clk_mac, &mut link, force_spike, &mut rng) {
            eng_win.on_probe_reply(mac_desc.short_id, sample);
        }
        if t_true - start_true_us >= 15_000_000 {
            let u_win = rdr_win.local_to_unified_us(clk_win.true_to_local_us(t_true)).0;
            let u_mac = clk_mac.true_to_local_us(t_true);
            errs.push((u_win - u_mac).abs());
        }
    }
    assert!(link.spike_hits >= 40, "test must actually inject awdl0 spikes");
    let p99 = percentile_i64(&mut errs, 99.0);
    assert!(p99 < 350, "awdl0 spikes degraded P99={p99} us >= 350 us");
    assert_eq!(eng_win.discontinuity_count(), 0);
    assert_eq!(eng_win.reseed_count(), 0);

    // Simulate 10-minute OS sleep + discontinuous clock offset jump (-42 ms), then wake via on_resume().
    // Wake at phase 200 ms outside the 45 ms awdl0 scan window so bootstrap probe samples clean LAN RTT.
    t_true += 600_200_000;
    world.set_us(t_true);
    clk_win.jump_offset_us(-42_000);
    let resume_local = clk_win.true_to_local_us(t_true);
    eng_win.on_resume(resume_local);

    assert_eq!(eng_win.mode(), ClockMode::Holdover);
    assert_eq!(rdr_win.snapshot().uncertainty_us(), MAX_UNCERTAINTY_US);
    assert_eq!(eng_win.next_probe_interval_us(), PROBE_INTERVAL_COLD_START_US);

    // Re-adopt macOS leader and converge quickly after wake.
    link.cfg.awdl0_window_us = 45_000;
    eng_win.on_membership(resume_local, &[mac_desc.clone(), win_desc]);
    for _ in 0..30 {
        t_true += eng_win.next_probe_interval_us();
        world.set_us(t_true);
        if let Some(sample) = exchange_probe(t_true, &clk_win, &clk_mac, &mut link, false, &mut rng) {
            eng_win.on_probe_reply(mac_desc.short_id, sample);
        }
    }
    assert_eq!(eng_win.mode(), ClockMode::Synchronized);
    let u_win = rdr_win.local_to_unified_us(clk_win.true_to_local_us(t_true)).0;
    let u_mac = clk_mac.true_to_local_us(t_true);
    assert!(
        (u_win - u_mac).abs() < 500,
        "post-resume sync error {} us >= 500 us",
        (u_win - u_mac).abs()
    );
}
