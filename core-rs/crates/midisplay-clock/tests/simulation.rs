#![forbid(unsafe_code)]

//! Comprehensive M2 Unified Clock Engine simulation tests (RUST_CORE_SPEC §4).

use midisplay_clock::{
    ClockConfig, ClockEffect, ClockMode, ClockProbe, ClockSourceId, ClockStatus, EpochAnnounce,
    HwEventTimestamp, Mdc1ProbeBody, MonotonicClockSource, NodeClockDescriptor, ProbePath,
    ProbeSample, UnifiedClockEngine, MAX_SKEW_PPB, MAX_UNCERTAINTY_US,
    PLANNED_HANDOVER_STABILITY_US, PROBE_INTERVAL_COLD_START_US, PROBE_INTERVAL_HIGH_JITTER_US,
    PROBE_INTERVAL_STEADY_FAST_US, PROBE_INTERVAL_STEADY_IDLE_US, SLEW_MAX_RATE_PPB,
};
use midisplay_proto::HostId;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::Arc;
use std::thread;

struct SimClock {
    now_us: AtomicI64,
}

impl SimClock {
    fn new(start_us: i64) -> Self {
        Self {
            now_us: AtomicI64::new(start_us),
        }
    }
    fn set(&self, t_us: i64) {
        self.now_us.store(t_us, Ordering::SeqCst);
    }
}

impl MonotonicClockSource for SimClock {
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

/// Simple deterministic PRNG (xorshift64*) so simulations are 100% reproducible.
struct Rng(u64);

impl Rng {
    fn new(seed: u64) -> Self {
        Self(seed)
    }
    fn next_u64(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        self.0 = x;
        x.wrapping_mul(0x2545_F491_4F6C_DD1D)
    }
    fn range_i64(&mut self, lo: i64, hi_inclusive: i64) -> i64 {
        let span = (hi_inclusive - lo + 1) as u64;
        lo + (self.next_u64() % span) as i64
    }
}

fn node(uuid: &str, tier: u8, stability: u8) -> NodeClockDescriptor {
    let host_id = HostId::parse(uuid).unwrap();
    NodeClockDescriptor {
        short_id: host_id.short_id(),
        host_id,
        os_clock_tier: tier,
        boot_stability_class: stability,
    }
}

fn true_peer_offset_us(base_offset_us: i64, skew_ppm: f64, elapsed_us: i64) -> i64 {
    base_offset_us + ((elapsed_us as f64 * skew_ppm * 1.0e-6).round() as i64)
}

fn run_30min_drift_scenario(skew_ppm: f64, seed: u64) {
    let start_us = 10_000_000i64;
    let clock = Arc::new(SimClock::new(start_us));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(start_us, &[win, mac.clone()]);

    let base_offset_us = 3_000_000i64;
    let duration_us = 1_800 * 1_000_000i64; // 30 minutes
    let mut rng = Rng::new(seed);
    let mut t = start_us;
    let mut max_steady_err_us = 0i64;
    let mut max_timeline_err_us = 0i64;
    let mut prev_u = reader.local_to_unified_us(t);

    while t - start_us <= duration_us {
        let step = engine.next_probe_interval_us();
        t += step;
        clock.set(t);

        let d_fwd = rng.range_i64(400, 650);
        let d_back = rng.range_i64(400, 650);
        let dwell = rng.range_i64(5, 25);
        let t1 = t - d_fwd - dwell - d_back;
        let off_t2 = true_peer_offset_us(base_offset_us, skew_ppm, (t1 + d_fwd) - start_us);
        let t2 = t1 + d_fwd + off_t2;
        let t3 = t2 + dwell;
        let t4 = t;

        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t1,
                t2_us: t2,
                t3_us: t3,
                t4_us: t4,
            },
        );

        let u_now = reader.local_to_unified_us(t);
        assert!(u_now >= prev_u, "timeline regressed at t={t}: {u_now:?} < {prev_u:?}");
        prev_u = u_now;

        // After the initial 15 s convergence window, error must stay well under ±350 us.
        if t - start_us >= 15_000_000 {
            let exact_off = true_peer_offset_us(base_offset_us, skew_ppm, t - start_us);
            let est_off = engine.estimated_offset_us(t).unwrap();
            let est_err = (est_off - exact_off).abs();
            let tl_err = (u_now.0 - (t + exact_off)).abs();
            max_steady_err_us = max_steady_err_us.max(est_err);
            max_timeline_err_us = max_timeline_err_us.max(tl_err);
            assert!(
                est_err < 350,
                "skew={skew_ppm} t={}s est_err={est_err}us >= 350us",
                (t - start_us) / 1_000_000
            );
            assert!(
                tl_err < 350,
                "skew={skew_ppm} t={}s timeline_err={tl_err}us >= 350us",
                (t - start_us) / 1_000_000
            );
        }
    }

    assert!(
        (engine.estimated_crystal_skew_ppm() - skew_ppm).abs() < 1.5,
        "skew={skew_ppm} estimated={}",
        engine.estimated_crystal_skew_ppm()
    );
    assert!(max_steady_err_us < 350 && max_timeline_err_us < 350);
    assert!(reader.snapshot().uncertainty_us() <= 1_000);
}

#[test]
fn thirty_minute_positive_85ppm_drift_stays_under_350us() {
    run_30min_drift_scenario(85.0, 0x1234_5678_9ABC_DEF0);
}

#[test]
fn thirty_minute_negative_95ppm_drift_stays_under_350us() {
    run_30min_drift_scenario(-95.0, 0x0FED_CBA9_8765_4321);
}

#[test]
fn awdl0_periodic_45ms_wifi_spikes_do_not_degrade_accuracy() {
    let start_us = 20_000_000i64;
    let clock = Arc::new(SimClock::new(start_us));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(start_us, &[win, mac.clone()]);

    let base_offset_us = 2_000_000i64;
    let skew_ppm = 42.0;
    let mut rng = Rng::new(0xCAFE_BABE_1337);
    let mut t = start_us;
    let mut last_spike_t = start_us;

    // Simulate 120 s of probes with a 45 ms asymmetric awdl0 spike every 1000 ms.
    for step_idx in 0..480 {
        t += 250_000;
        clock.set(t);

        let inject_spike = step_idx >= 4 && (t - last_spike_t >= 1_000_000);
        let (d_fwd, d_back) = if inject_spike {
            last_spike_t = t;
            // Severe asymmetric awdl0 burst (RTT ~45 ms, offset biased by +22 ms).
            (44_500, 500)
        } else {
            (rng.range_i64(900, 1_100), rng.range_i64(900, 1_100))
        };
        let dwell = 15;
        let t1 = t - d_fwd - dwell - d_back;
        let off = true_peer_offset_us(base_offset_us, skew_ppm, (t1 + d_fwd) - start_us);
        let t2 = t1 + d_fwd + off;
        let t3 = t2 + dwell;
        let t4 = t;

        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t1,
                t2_us: t2,
                t3_us: t3,
                t4_us: t4,
            },
        );

        if t - start_us >= 15_000_000 {
            let exact_off = true_peer_offset_us(base_offset_us, skew_ppm, t - start_us);
            let est_err = (engine.estimated_offset_us(t).unwrap() - exact_off).abs();
            let tl_err = (reader.local_to_unified_us(t).0 - (t + exact_off)).abs();
            assert!(est_err < 350, "spike degraded est_err={est_err} at t={t}");
            assert!(tl_err < 350, "spike degraded tl_err={tl_err} at t={t}");
            // Clean base RTT is in [1_800, 2_200] us (half <= 1_100 us); 45 ms spike (22_500 us) is excluded.
            assert!(reader.snapshot().uncertainty_us() <= 1_150);
        }
    }
    assert_eq!(engine.discontinuity_count(), 0);
    assert_eq!(engine.reseed_count(), 0);
}

#[test]
fn theorem_4_1_failover_has_zero_step_and_strict_monotonicity() {
    let start_us = 10_000_000i64;
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let linux = node("11111111-1111-4111-8111-111111111111", 2, 0);

    let win_clock = Arc::new(SimClock::new(start_us));
    let linux_clock = Arc::new(SimClock::new(start_us + 1_000_000));
    let (mut win_eng, win_reader) =
        UnifiedClockEngine::new(ClockConfig::default(), win_clock.clone(), win.clone());
    let (mut linux_eng, linux_reader) =
        UnifiedClockEngine::new(ClockConfig::default(), linux_clock.clone(), linux.clone());

    let cluster = [mac.clone(), win.clone(), linux.clone()];
    win_eng.on_membership(start_us, &cluster);
    linux_eng.on_membership(start_us + 1_000_000, &cluster);

    // True offsets relative to macOS leader: win is -3s behind mac; linux is -2s behind mac.
    for i in 0..16 {
        let tw = start_us + i * 500_000;
        let tl = tw + 1_000_000;
        win_clock.set(tw);
        linux_clock.set(tl);
        win_eng.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: tw - 1_000,
                t2_us: tw - 505 + 3_000_000,
                t3_us: tw - 495 + 3_000_000,
                t4_us: tw,
            },
        );
        linux_eng.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: tl - 1_000,
                t2_us: tl - 505 + 2_000_000,
                t3_us: tl - 495 + 2_000_000,
                t4_us: tl,
            },
        );
    }

    let t_drop = start_us + 15 * 500_000;
    // Before 3 s silence expires, Win must keep mac as leader.
    win_eng.on_membership(t_drop + 2_999_999, &[win.clone(), linux.clone()]);
    assert_eq!(win_reader.snapshot().leader_short_id, mac.short_id.get());

    // At 3.0 s silence, Win promotes itself to Epoch 3 (mac bootstrap was Epoch 2) with 0 us jump.
    let t_failover = t_drop + 3_000_000;
    let win_before = win_reader.local_to_unified_us(t_failover);
    win_eng.on_membership(t_failover, &[win.clone(), linux.clone()]);
    let win_after = win_reader.local_to_unified_us(t_failover);
    assert_eq!(win_before, win_after, "new leader jump must be exactly 0 us");
    assert_eq!(win_eng.mode(), ClockMode::Leader);

    let mut fx = Vec::new();
    win_eng.poll(t_failover, &mut fx);
    let announce = fx
        .into_iter()
        .find_map(|e| match e {
            ClockEffect::BroadcastEpoch(a) => Some(a),
            _ => None,
        })
        .expect("new leader must emit BroadcastEpoch");
    assert_eq!(announce.leader_short_id, win.short_id);
    assert_eq!(announce.base_epoch_offset_us, 3_000_000);

    // Linux adopts EpochAnnounce with 0 us jump and converges smoothly against Win.
    let tl_handover = t_failover + 1_000_000;
    let linux_before = linux_reader.local_to_unified_us(tl_handover);
    linux_eng.on_epoch_announce(tl_handover, announce);
    let linux_after = linux_reader.local_to_unified_us(tl_handover);
    assert_eq!(linux_before, linux_after, "follower jump must be exactly 0 us");

    let mut lfx = Vec::new();
    linux_eng.poll(tl_handover, &mut lfx);
    assert!(lfx
        .iter()
        .any(|e| matches!(e, ClockEffect::SendEpochAck { to } if *to == win.short_id)));

    // Inject probes from Win with a slight 600 us residual disagreement to verify smooth slew.
    let mut prev_u = linux_after;
    for i in 1..=80 {
        let tl = tl_handover + i * 100_000;
        linux_clock.set(tl);
        let win_minus_linux = -1_000_000 + 600;
        linux_eng.on_probe_reply(
            win.short_id,
            ProbeSample {
                t1_us: tl - 1_000,
                t2_us: tl - 505 + win_minus_linux,
                t3_us: tl - 495 + win_minus_linux,
                t4_us: tl,
            },
        );
        let u = linux_reader.local_to_unified_us(tl);
        assert!(u > prev_u, "unified time must strictly increase during slew");
        prev_u = u;
        assert!(linux_eng.slew_rate_ppm().abs() * 1000.0 <= SLEW_MAX_RATE_PPB as f64 + 1.0);
        assert!(linux_reader.snapshot().skew_ppb.abs() <= MAX_SKEW_PPB);
    }

    // Converged close to new leader axis within 8 s.
    let final_tl = tl_handover + 80 * 100_000;
    let final_u = linux_reader.local_to_unified_us(final_tl).0;
    let target_u = final_tl - 1_000_000 + 600 + 3_000_000;
    assert!(
        (final_u - target_u).abs() < 80,
        "follower did not converge smoothly: final={final_u} target={target_u}"
    );
}

#[test]
fn innovation_gate_4x_reseed_and_empty_hull_discontinuity_and_resume() {
    let start_us = 10_000_000i64;
    let clock = Arc::new(SimClock::new(start_us));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(start_us, &[win, mac.clone()]);

    // Lock in SteadyKalman and tighten covariance over 40 nominal samples at offset = 0, rtt = 2_000 us.
    let mut t = start_us;
    for _ in 0..40 {
        t += 500_000;
        clock.set(t);
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t - 2_010,
                t2_us: t - 1_010,
                t3_us: t - 1_000,
                t4_us: t,
            },
        );
    }
    assert!(!engine.is_cold_start());

    // Step 1: Moderate +2_000 us jump keeps hull non-empty (at rtt = 2_000, u_old=+1000, l_new=+1000)
    // while exceeding 3-sigma innovation gate (y = 2000 > 3 * sqrt(2000^2/12) ≈ 1732).
    // 4 consecutive rejections trigger WLS reseed.
    let mut fx = Vec::new();
    for _ in 0..4 {
        t += 500_000;
        clock.set(t);
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t - 2_010,
                t2_us: t - 1_010 + 2_000,
                t3_us: t - 1_000 + 2_000,
                t4_us: t,
            },
        );
    }
    engine.poll(t, &mut fx);
    assert_eq!(engine.reseed_count(), 1);
    assert!(fx
        .iter()
        .any(|e| matches!(e, ClockEffect::Status(ClockStatus::Discontinuity))));
    assert!(engine.is_cold_start());
    assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_COLD_START_US);

    // Step 2: Huge +25 ms step produces empty convex hull -> ClockDiscontinuity, keeps recent 4.
    t += 500_000;
    clock.set(t);
    engine.on_probe_reply(
        mac.short_id,
        ProbeSample {
            t1_us: t - 2_010,
            t2_us: t - 1_010 + 25_000,
            t3_us: t - 1_000 + 25_000,
            t4_us: t,
        },
    );
    assert_eq!(engine.discontinuity_count(), 1);

    // Step 3: Wake-from-sleep clears history, sets MAX_UNCERTAINTY_US, and re-converges cleanly.
    t += 600_000_000; // slept 10 minutes
    clock.set(t);
    engine.on_resume(t);
    assert_eq!(engine.mode(), ClockMode::Holdover);
    assert_eq!(reader.snapshot().uncertainty_us(), MAX_UNCERTAINTY_US);
    assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_COLD_START_US);

    t += 100_000;
    clock.set(t);
    engine.on_probe_reply(
        mac.short_id,
        ProbeSample {
            t1_us: t - 1_010,
            t2_us: t - 510 + 99_000,
            t3_us: t - 500 + 99_000,
            t4_us: t,
        },
    );
    assert_eq!(engine.mode(), ClockMode::Synchronized);
    assert_eq!(engine.estimated_offset_us(t), Some(99_000));
}

#[test]
fn holdover_extrapolates_and_degrades_to_free_running_after_10s() {
    let start_us = 10_000_000i64;
    let clock = Arc::new(SimClock::new(start_us));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(start_us, &[win, mac.clone()]);

    let mut t = start_us;
    for _ in 0..10 {
        t += 500_000;
        clock.set(t);
        let off = true_peer_offset_us(1_000_000, 80.0, t - start_us);
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t - 1_010,
                t2_us: t - 510 + off,
                t3_us: t - 500 + off,
                t4_us: t,
            },
        );
    }
    let last_probe_t = t;
    let base_u = reader.snapshot().uncertainty_us();
    assert!(base_u <= 1_000);

    // After 2.5 s silence: still Synchronized.
    let mut fx = Vec::new();
    engine.poll(last_probe_t + 2_500_000, &mut fx);
    assert_eq!(engine.mode(), ClockMode::Synchronized);

    // After 3.0 s silence: enters Holdover.
    fx.clear();
    engine.poll(last_probe_t + 3_000_000, &mut fx);
    assert_eq!(engine.mode(), ClockMode::Holdover);
    assert!(fx
        .iter()
        .any(|e| matches!(e, ClockEffect::Status(ClockStatus::Holdover))));

    // At 7.0 s silence (4.0 s into holdover): uncertainty grew linearly at 50 us/s (+200 us).
    fx.clear();
    engine.poll(last_probe_t + 7_000_000, &mut fx);
    assert_eq!(engine.mode(), ClockMode::Holdover);
    assert_eq!(reader.snapshot().uncertainty_us(), base_u + 200);
    // Still extrapolating with estimated +80 ppm crystal slope.
    assert!((engine.estimated_crystal_skew_ppm() - 80.0).abs() < 2.0);

    // At 13.0 s silence (10.0 s in holdover): degrades to FreeRunning with MAX_UNCERTAINTY_US.
    fx.clear();
    engine.poll(last_probe_t + 13_000_000, &mut fx);
    assert_eq!(engine.mode(), ClockMode::FreeRunning);
    assert_eq!(reader.snapshot().uncertainty_us(), MAX_UNCERTAINTY_US);
}

#[test]
fn planned_handover_and_partition_merge_tie_break() {
    let clock = Arc::new(SimClock::new(0));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let linux = node("11111111-1111-4111-8111-111111111111", 2, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(0, &[win.clone(), linux.clone()]);
    assert_eq!(reader.snapshot().leader_short_id, win.short_id.get());

    // mac joins; stays Win until 30 s with <= 1_000 us uncertainty.
    engine.on_membership(1_000_000, &[win.clone(), linux.clone(), mac.clone()]);
    engine.update_peer_uncertainty(mac.short_id, 600, 1_000_000);
    engine.on_membership(
        1_000_000 + PLANNED_HANDOVER_STABILITY_US - 1,
        &[win.clone(), linux.clone(), mac.clone()],
    );
    assert_eq!(reader.snapshot().leader_short_id, win.short_id.get());
    engine.on_membership(
        1_000_000 + PLANNED_HANDOVER_STABILITY_US,
        &[win.clone(), linux.clone(), mac.clone()],
    );
    assert_eq!(reader.snapshot().leader_short_id, mac.short_id.get());

    // Partition merge: equal epoch from worse-ranked linux is ignored.
    let epoch_now = reader.snapshot().epoch_id;
    engine.on_epoch_announce(
        40_000_000,
        EpochAnnounce {
            epoch_id: epoch_now,
            leader_short_id: linux.short_id,
            base_epoch_offset_us: 0,
        },
    );
    assert_eq!(reader.snapshot().leader_short_id, mac.short_id.get());
}

#[test]
fn cadence_tiers_chain_uncertainty_and_mdc1_wire_integration() {
    let clock = Arc::new(SimClock::new(1_000_000));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(1_000_000, &[win, mac.clone()]);
    assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_COLD_START_US);

    let mut fx = Vec::new();
    engine.poll(1_000_000, &mut fx);
    let send = fx
        .iter()
        .find_map(|e| match e {
            ClockEffect::SendProbe {
                peer,
                path,
                ping,
            } => Some((*peer, *path, *ping)),
            _ => None,
        })
        .expect("poll must emit SendProbe");
    assert_eq!(send.0, mac.short_id);
    assert_eq!(send.1, ProbePath::UdpMdc1);

    // Encode ping into 37-byte MDC1 datagram and round-trip.
    let body = Mdc1ProbeBody::from(send.2);
    let frame = body.encode_frame_with_tag([0x11; 8]);
    let (decoded_ping, _) = Mdc1ProbeBody::decode_frame(&frame).unwrap();
    let pong: ClockProbe = engine.on_probe_request(&decoded_ping.into(), 1_000_500);
    assert_eq!(pong.kind, Mdc1ProbeBody::KIND_PONG);

    // Add chain uncertainty and verify clamp(half_width + eps_chain, 250, 4000).
    engine.set_chain_uncertainty_us(400);
    let mut t = 1_000_000i64;
    for i in 0..16 {
        t += 500_000;
        clock.set(t);
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t - 1_010,
                t2_us: t - 510,
                t3_us: t - 500,
                t4_us: t,
            },
        );
        if i == 7 {
            assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_STEADY_FAST_US);
        }
    }
    assert_eq!(reader.snapshot().uncertainty_us(), 500 + 400);
    assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_STEADY_IDLE_US);

    // Inject a 45 ms spike -> cadence tightens to 250 ms without corrupting hull.
    t += 1_000_000;
    clock.set(t);
    engine.on_probe_reply(
        mac.short_id,
        ProbeSample {
            t1_us: t - 45_010,
            t2_us: t - 22_510,
            t3_us: t - 22_500,
            t4_us: t,
        },
    );
    assert_eq!(engine.next_probe_interval_us(), PROBE_INTERVAL_HIGH_JITTER_US);
    assert_eq!(reader.snapshot().uncertainty_us(), 900);
}

#[test]
fn clock_reader_concurrent_lock_free_monotonic_generation() {
    let clock = Arc::new(SimClock::new(10_000_000));
    let win = node("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1, 0);
    let mac = node("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0, 0);
    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), clock.clone(), win.clone());
    engine.on_membership(10_000_000, &[win, mac.clone()]);

    let done = Arc::new(AtomicBool::new(false));
    let mut handles = Vec::new();
    for _ in 0..4 {
        let r = reader.clone();
        let d = Arc::clone(&done);
        handles.push(thread::spawn(move || {
            let mut last_gen = 0u32;
            let mut last_epoch = 0u32;
            while !d.load(Ordering::Relaxed) {
                let s = r.snapshot();
                assert!(s.generation >= last_gen);
                assert!(s.epoch_id >= last_epoch);
                last_gen = s.generation;
                last_epoch = s.epoch_id;
            }
        }));
    }

    let mut t = 10_000_000i64;
    for _ in 0..200 {
        t += 50_000;
        clock.set(t);
        engine.on_probe_reply(
            mac.short_id,
            ProbeSample {
                t1_us: t - 1_010,
                t2_us: t - 510 + 1_000,
                t3_us: t - 500 + 1_000,
                t4_us: t,
            },
        );
    }
    done.store(true, Ordering::Relaxed);
    for h in handles {
        h.join().unwrap();
    }
    assert!(reader.snapshot().generation >= 200);
}
