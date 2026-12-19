#![forbid(unsafe_code)]

//! SIM-02: Zero-echo multi-output synchronized playout (local wired + LAN + 180 ms Bluetooth),
//! seamless Solo <-> Sync FSM switching with 80 ms equal-power cosine crossfade,
//! cascading gain & hardware volume separation, and 20 ms Log-Chirp GCC-PHAT calibration
//! (RUST_CORE_SPEC §5, §8.1 `SIM-02`).

use core::f64::consts::TAU;
use midisplay_audio::{
    compute_acoustic_pts_us, compute_bus_digital_gain, compute_effective_gain,
    decode_mda2_pcm16_packet, encode_mda2_pcm16_packet, AcousticCalibrator, AsrcInterpolationMode,
    EnqueueOutcome, EqualPowerCrossfade, GroupDelayController, HardwareVolumeMode,
    LocalSyncDelayLine, LogChirpConfig, MixerSourceConfig, SyncAudioEndpointMixer,
    SyncEndpointBudget, SyncJitterPlayoutBuffer, SyncPlayoutFsm, SyncPlayoutMode,
    TransitionStrategy, VerFlagsCodec, CODEC_ID_PCM16LE, SAMPLE_RATE_HZ,
    STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_MODE_GROUP, SYNC_FLAG_STEP_CROSSFADE,
    SYNC_FLAG_SYNC_VALID, SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_clock::{ClockConfig, NodeClockDescriptor, ProbeSample, UnifiedClockEngine};
use midisplay_proto::{HostId, Mda2FrameHeader};
use midisplay_sim::{
    cross_correlate_sub_sample_lag, linear_to_dbfs, max_sine_click_residual, CrystalClock,
    JitterDistribution, LinkConfig, SimEventQueue, SimLink, SplitMix64, VirtualClock,
};
use std::sync::Arc;

const FRAME_US: i64 = 5_000;
const FRAME_SAMPLES: usize = SYS_AUDIO_FRAME_SAMPLES as usize; // 240 stereo frames = 5 ms
const STEREO_LEN: usize = FRAME_SAMPLES * 2; // 480 f32
const MDA2_BUF_LEN: usize = Mda2FrameHeader::WIRE_SIZE + STEREO_LEN * 2; // 40 + 960 = 1000 B

fn make_desc(uuid: &str, tier: u8) -> NodeClockDescriptor {
    let host_id = HostId::parse(uuid).unwrap();
    NodeClockDescriptor {
        short_id: host_id.short_id(),
        host_id,
        os_clock_tier: tier,
        boot_stability_class: 0,
    }
}

/// Generates one 5 ms stereo block of 440 Hz sine wave with a crisp raised-cosine pulse marker
/// injected every `marker_period_frames` packets so arrival timing is sharply observable.
fn fill_test_signal_block(
    packet_idx: u64,
    marker_period_packets: u64,
    out_stereo: &mut [f32; STEREO_LEN],
) {
    let start_sample = packet_idx * (FRAME_SAMPLES as u64);
    let is_marker = marker_period_packets > 0
        && packet_idx >= 40
        && (packet_idx % marker_period_packets == 0);
    for f in 0..FRAME_SAMPLES {
        let s_idx = start_sample + f as u64;
        let t = (s_idx as f64) / (SAMPLE_RATE_HZ as f64);
        let mut val = 0.25 * (TAU * 440.0 * t).sin();
        if is_marker && f < 48 {
            // 1 ms broadband marker impulse embedded cleanly inside headroom.
            let win = 0.5 * (1.0 - (TAU * (f as f64) / 48.0).cos());
            val += 0.55 * win * (TAU * 2_400.0 * (f as f64) / (SAMPLE_RATE_HZ as f64)).sin();
        }
        let sample = val as f32;
        out_stereo[f * 2] = sample;
        out_stereo[f * 2 + 1] = sample;
    }
}

/// Places a rendered 5 ms block onto a physical ear-arrival timeline buffer anchored at `t0_true_us`.
fn stamp_into_ear_timeline(
    timeline_mono: &mut [f32],
    t0_true_us: i64,
    acoustic_arrival_true_us: i64,
    rendered_stereo: &[f32],
) {
    let offset_us = acoustic_arrival_true_us - t0_true_us;
    if offset_us < 0 {
        return;
    }
    let start_sample = ((offset_us as i128) * (SAMPLE_RATE_HZ as i128) / 1_000_000) as usize;
    let frames = rendered_stereo.len() / 2;
    for f in 0..frames {
        let dst = start_sample + f;
        if dst >= timeline_mono.len() {
            break;
        }
        timeline_mono[dst] = 0.5 * (rendered_stereo[f * 2] + rendered_stereo[f * 2 + 1]);
    }
}

/// Runs a 3-output synchronized playout simulation over `duration_ms` and asserts
/// steady-state acoustic arrival alignment across wired local, LAN remote, and (optionally)
/// 180 ms Bluetooth outputs.
fn run_multi_output_sync_scenario(include_bluetooth: bool, max_skew_ms: f64) {
    let t0_true_us: i64 = 10_000_000;
    let duration_ms: i64 = 1_600; // 1.6 s (320 x 5 ms blocks)
    let total_blocks = (duration_ms * 1_000 / FRAME_US) as u64;
    let world = Arc::new(VirtualClock::new(t0_true_us));

    let mac_desc = make_desc("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0);
    let win_desc = make_desc("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1);

    let clk_mac = Arc::new(CrystalClock::new(Arc::clone(&world), 0, 0.0));
    let clk_win = Arc::new(CrystalClock::new(Arc::clone(&world), 2_000_000, 0.0));

    let (mut eng_mac, rdr_mac) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_mac.clone(), mac_desc.clone());
    let (mut eng_win, rdr_win) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_win.clone(), win_desc.clone());
    eng_mac.on_membership(t0_true_us, &[mac_desc.clone(), win_desc.clone()]);
    eng_win.on_membership(clk_win.true_to_local_us(t0_true_us), &[mac_desc.clone(), win_desc.clone()]);

    // Pre-sync remote clock accurately before audio starts.
    for i in 1..=16i64 {
        let tt = t0_true_us - (17 - i) * 250_000;
        let t1 = clk_win.true_to_local_us(tt);
        let t2 = clk_mac.true_to_local_us(tt + 500);
        let t3 = t2 + 10;
        let t4 = clk_win.true_to_local_us(tt + 1_010);
        eng_win.on_probe_reply(
            mac_desc.short_id,
            ProbeSample {
                t1_us: t1,
                t2_us: t2,
                t3_us: t3,
                t4_us: t4,
            },
        );
    }

    // Heterogeneous endpoint latencies matching brief:
    // - Output 1 (local wired): hw = 10 ms
    // - Output 2 (LAN remote): net ~5 ms + hw = 20 ms (total ~25 ms)
    // - Output 3 (Bluetooth): reported hw = 148 ms + calibrated residual = 32 ms (total 180 ms)
    let local_hw_us: u32 = 10_000;
    let lan_hw_us: u32 = 20_000;
    let bt_reported_hw_us: u32 = 148_000;
    let bt_cal_offset_us: i32 = 32_000;
    let bt_true_total_hw_us: i64 = i64::from(bt_reported_hw_us) + i64::from(bt_cal_offset_us);

    let local_budget = SyncEndpointBudget {
        endpoint_slot: 0,
        is_local: true,
        is_default_local_output: true,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 5_000,
        net_p99_us: 0,
        jitter_us: 0,
        hw_latency_us: local_hw_us,
        calibrated_offset_us: 0,
    };
    let lan_budget = SyncEndpointBudget {
        endpoint_slot: 1,
        is_local: false,
        is_default_local_output: false,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 5_000,
        net_p99_us: 5_000,
        jitter_us: 4_000,
        hw_latency_us: lan_hw_us,
        calibrated_offset_us: 0,
    };
    let bt_budget = SyncEndpointBudget {
        endpoint_slot: 2,
        is_local: false,
        is_default_local_output: false,
        is_wifi: false,
        muted: false,
        online: include_bluetooth,
        capture_latency_us: 5_000,
        net_p99_us: 5_000,
        jitter_us: 4_000,
        hw_latency_us: bt_reported_hw_us,
        calibrated_offset_us: bt_cal_offset_us,
    };

    let mut delay_ctrl = GroupDelayController::new();
    let d_group_us = delay_ctrl
        .update(&[local_budget, lan_budget, bt_budget], t0_true_us)
        .group_delay_us;
    assert!(d_group_us > 0);

    let mut local_line =
        LocalSyncDelayLine::new(16_384, 2, SAMPLE_RATE_HZ, AsrcInterpolationMode::CubicHermite4);
    let mut lan_buf =
        SyncJitterPlayoutBuffer::new(2, SAMPLE_RATE_HZ, 128, AsrcInterpolationMode::CubicHermite4);
    let mut bt_buf =
        SyncJitterPlayoutBuffer::new(2, SAMPLE_RATE_HZ, 128, AsrcInterpolationMode::CubicHermite4);

    let mut lan_link = SimLink::new(LinkConfig {
        base_one_way_us: 5_000,
        jitter: JitterDistribution::Uniform { max_us: 1_000 },
        ..LinkConfig::clean_wired_lan()
    });
    let mut bt_link = SimLink::new(LinkConfig {
        base_one_way_us: 5_000,
        jitter: JitterDistribution::Uniform { max_us: 1_000 },
        ..LinkConfig::clean_wired_lan()
    });
    let mut lan_queue: SimEventQueue<[u8; MDA2_BUF_LEN]> = SimEventQueue::new();
    let mut bt_queue: SimEventQueue<[u8; MDA2_BUF_LEN]> = SimEventQueue::new();
    let mut rng = SplitMix64::new(if include_bluetooth {
        0x51A0_0002_B700_0180
    } else {
        0x51A0_0002_1A00_0025
    });

    let vfc = VerFlagsCodec {
        version: 2,
        dtx: false,
        encrypted: true,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    }
    .to_byte();

    // Physical ear timelines (2.0 s @ 48 kHz mono).
    let ear_len = ((duration_ms + 400) as usize) * (SAMPLE_RATE_HZ as usize) / 1_000;
    let mut ear_local = vec![0.0f32; ear_len];
    let mut ear_lan = vec![0.0f32; ear_len];
    let mut ear_bt = vec![0.0f32; ear_len];

    let mut src_block = [0.0f32; STEREO_LEN];
    let mut mda2_pkt = [0u8; MDA2_BUF_LEN];
    let mut decoded_stereo = [0.0f32; STEREO_LEN];
    let mut out_local = [0.0f32; STEREO_LEN];
    let mut out_lan = [0.0f32; STEREO_LEN];
    let mut out_bt = [0.0f32; STEREO_LEN];

    let extra_drain_blocks = ((i64::from(d_group_us) + 50_000) / FRAME_US) as u64;
    let mut local_underruns = 0u64;
    let mut lan_underruns = 0u64;
    let mut bt_underruns = 0u64;

    for tick in 0..(total_blocks + extra_drain_blocks) {
        let now_true_us = t0_true_us + (tick as i64) * FRAME_US;
        world.set_us(now_true_us);
        let mac_now = clk_mac.true_to_local_us(now_true_us);
        let win_now = clk_win.true_to_local_us(now_true_us);
        let snap_mac = rdr_mac.snapshot();
        let snap_win = rdr_win.snapshot();

        // Capture & transmit source block via LocalSyncDelayLine and MDA2 wire codec.
        if tick < total_blocks {
            fill_test_signal_block(tick, 40, &mut src_block);
            let acoustic_pts_us = compute_acoustic_pts_us(&snap_mac, mac_now, d_group_us);
            local_line.push_capture_frames(&src_block, acoustic_pts_us);

            let hdr = Mda2FrameHeader {
                ver_flags_codec: vfc,
                stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
                frame_samples: SYS_AUDIO_FRAME_SAMPLES,
                source_host_short_id: mac_desc.short_id.get(),
                seq_num: tick as u32,
                unified_capture_ts_us: snap_mac.local_to_unified_us(mac_now).0,
                group_playout_delay_us: d_group_us,
                sync_epoch: 1,
                sync_flags: SYNC_FLAG_SYNC_VALID | SYNC_FLAG_MODE_GROUP,
                clk_epoch_low8: (snap_mac.epoch_id & 0xff) as u8,
                auth_tag64: [0xAA; 8],
            };
            let n = encode_mda2_pcm16_packet(&hdr, &src_block, &mut mda2_pkt).unwrap();
            assert_eq!(n, MDA2_BUF_LEN);

            if let midisplay_sim::LinkDelivery::Deliver { delay_us, .. } =
                lan_link.sample_one_way(now_true_us, &mut rng)
            {
                lan_queue.push(now_true_us + delay_us, mda2_pkt);
            }
            if include_bluetooth {
                if let midisplay_sim::LinkDelivery::Deliver { delay_us, .. } =
                    bt_link.sample_one_way(now_true_us, &mut rng)
                {
                    bt_queue.push(now_true_us + delay_us, mda2_pkt);
                }
            }
        }

        // Receive & decode due MDA2 packets.
        while let Some((_arr_us, pkt)) = lan_queue.pop_due(now_true_us) {
            let (hdr, count) = decode_mda2_pcm16_packet(&pkt, &mut decoded_stereo).unwrap();
            assert_eq!(count, STEREO_LEN);
            let outcome = lan_buf.enqueue_packet(
                hdr.seq_num,
                hdr.unified_capture_ts_us,
                hdr.group_playout_delay_us,
                hdr.sync_epoch,
                hdr.sync_flags,
                &decoded_stereo,
                2,
            );
            assert_eq!(outcome, EnqueueOutcome::Accepted, "LAN packet {0} rejected", hdr.seq_num);
        }
        if include_bluetooth {
            while let Some((_arr_us, pkt)) = bt_queue.pop_due(now_true_us) {
                let (hdr, count) = decode_mda2_pcm16_packet(&pkt, &mut decoded_stereo).unwrap();
                assert_eq!(count, STEREO_LEN);
                let outcome = bt_buf.enqueue_packet(
                    hdr.seq_num,
                    hdr.unified_capture_ts_us,
                    hdr.group_playout_delay_us,
                    hdr.sync_epoch,
                    hdr.sync_flags,
                    &decoded_stereo,
                    2,
                );
                assert_eq!(outcome, EnqueueOutcome::Accepted, "BT packet {0} rejected", hdr.seq_num);
            }
        }

        // Render all outputs on this 5 ms hardware callback tick.
        if local_line.render_aligned(&mut out_local, &snap_mac, mac_now, local_hw_us, 0)
            && tick < total_blocks
        {
            local_underruns += 1;
        }
        stamp_into_ear_timeline(
            &mut ear_local,
            t0_true_us,
            now_true_us + i64::from(local_hw_us),
            &out_local,
        );

        if lan_buf.render_block(
            &mut out_lan,
            &snap_win,
            win_now + i64::from(lan_hw_us),
            0,
        ) && tick < total_blocks
        {
            lan_underruns += 1;
        }
        stamp_into_ear_timeline(
            &mut ear_lan,
            t0_true_us,
            now_true_us + i64::from(lan_hw_us),
            &out_lan,
        );

        if include_bluetooth {
            if bt_buf.render_block(
                &mut out_bt,
                &snap_win,
                win_now + i64::from(bt_reported_hw_us),
                bt_cal_offset_us,
            ) && tick < total_blocks
            {
                bt_underruns += 1;
            }
            stamp_into_ear_timeline(
                &mut ear_bt,
                t0_true_us,
                now_true_us + bt_true_total_hw_us,
                &out_bt,
            );
        }
    }

    assert_eq!(local_underruns, 0, "local delay line underran {local_underruns} times");
    assert_eq!(lan_underruns, 0, "LAN jitter buffer underran {lan_underruns} times");
    if include_bluetooth {
        assert_eq!(bt_underruns, 0, "BT jitter buffer underran {bt_underruns} times");
    }

    // Measure steady-state acoustic arrival skew using sub-sample cross-correlation over a 400 ms window.
    let win_start_ms = (i64::from(d_group_us) / 1_000 + 600) as usize;
    let win_start_sample = win_start_ms * (SAMPLE_RATE_HZ as usize) / 1_000;
    let win_len_samples = 400 * (SAMPLE_RATE_HZ as usize) / 1_000;
    let max_lag = 1_200isize; // ±25 ms search window

    let (lag_lan_samples, corr_lan) =
        cross_correlate_sub_sample_lag(&ear_local, &ear_lan, win_start_sample, win_len_samples, max_lag);
    let skew_lan_ms = lag_lan_samples * 1_000.0 / (SAMPLE_RATE_HZ as f64);
    assert!(
        corr_lan > 0.90,
        "local vs LAN correlation too low ({corr_lan:.4}), lag={skew_lan_ms:.3} ms"
    );
    assert!(
        skew_lan_ms.abs() <= max_skew_ms,
        "local vs LAN steady-state skew {skew_lan_ms:.3} ms exceeded ±{max_skew_ms:.1} ms"
    );

    if include_bluetooth {
        let (lag_bt_samples, corr_bt) =
            cross_correlate_sub_sample_lag(&ear_local, &ear_bt, win_start_sample, win_len_samples, max_lag);
        let skew_bt_ms = lag_bt_samples * 1_000.0 / (SAMPLE_RATE_HZ as f64);
        assert!(
            corr_bt > 0.90,
            "local vs BT correlation too low ({corr_bt:.4}), lag={skew_bt_ms:.3} ms"
        );
        assert!(
            skew_bt_ms.abs() <= max_skew_ms,
            "local vs 180 ms BT steady-state skew {skew_bt_ms:.3} ms exceeded ±{max_skew_ms:.1} ms"
        );
    }
}

#[test]
fn sim_02_wired_plus_lan_acoustic_alignment_within_1_2ms() {
    run_multi_output_sync_scenario(false, 1.2);
}

#[test]
fn sim_02_three_way_with_180ms_bluetooth_alignment_within_1_5ms() {
    run_multi_output_sync_scenario(true, 1.5);
}

#[test]
fn sim_02_dynamic_solo_to_sync_to_bt_to_solo_click_free_transitions() {
    let local_ep = SyncEndpointBudget {
        endpoint_slot: 0,
        is_local: true,
        is_default_local_output: true,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 5_000,
        net_p99_us: 0,
        jitter_us: 0,
        hw_latency_us: 10_000,
        calibrated_offset_us: 0,
    };
    let lan_ep = SyncEndpointBudget {
        endpoint_slot: 1,
        is_local: false,
        is_default_local_output: false,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 5_000,
        net_p99_us: 5_000,
        jitter_us: 4_000,
        hw_latency_us: 20_000,
        calibrated_offset_us: 0,
    };
    let bt_ep = SyncEndpointBudget {
        endpoint_slot: 2,
        is_local: false,
        is_default_local_output: false,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 5_000,
        net_p99_us: 5_000,
        jitter_us: 4_000,
        hw_latency_us: 148_000,
        calibrated_offset_us: 32_000,
    };

    let mut fsm = SyncPlayoutFsm::new();

    // 1. Solo (local default only) -> DirectHardwareBypass.
    let s0 = fsm.update(&[local_ep], false, true, 0, 1_000_000);
    assert_eq!(s0.mode, SyncPlayoutMode::DirectHardwareBypass);
    assert_eq!(s0.group_delay_us, 0);

    // 2. Join LAN remote -> SyncGroupTransitioning (|Delta D| = 38 - 10 = 28 ms > 20 ms -> Crossfade80ms).
    let s1 = fsm.update(&[local_ep, lan_ep], false, true, 2_000, 1_100_000);
    assert_eq!(s1.mode, SyncPlayoutMode::SyncGroupTransitioning);
    assert_ne!(s1.sync_flags & SYNC_FLAG_MODE_GROUP, 0);
    assert_ne!(s1.sync_flags & SYNC_FLAG_STEP_CROSSFADE, 0);
    assert!(matches!(s1.transition_strategy, TransitionStrategy::Crossfade80ms { .. }));

    // Converge for 200 ms -> SyncPlayoutLocked.
    let _ = fsm.update(&[local_ep, lan_ep], false, true, 600, 1_200_000);
    let s2 = fsm.update(&[local_ep, lan_ep], false, true, 600, 1_400_000);
    assert_eq!(s2.mode, SyncPlayoutMode::SyncPlayoutLocked);

    // 3. Add 180 ms Bluetooth -> Crossfade80ms with SYNC_STEP_CROSSFADE.
    let s3 = fsm.update(&[local_ep, lan_ep, bt_ep], false, true, 12_000, 1_500_000);
    assert_eq!(s3.mode, SyncPlayoutMode::SyncGroupTransitioning);
    assert_ne!(s3.sync_flags & SYNC_FLAG_STEP_CROSSFADE, 0);
    assert!(s3.group_delay_us >= 190_000);
    assert!(matches!(s3.transition_strategy, TransitionStrategy::Crossfade80ms { .. }));

    // Re-lock with all 3 outputs active.
    let _ = fsm.update(&[local_ep, lan_ep, bt_ep], false, true, 700, 1_650_000);
    let s4 = fsm.update(&[local_ep, lan_ep, bt_ep], false, true, 700, 1_850_000);
    assert_eq!(s4.mode, SyncPlayoutMode::SyncPlayoutLocked);

    // 4. Remove LAN & BT -> back to Solo DirectHardwareBypass.
    let s5 = fsm.update(&[local_ep], false, true, 0, 2_000_000);
    assert_eq!(s5.mode, SyncPlayoutMode::DirectHardwareBypass);
    assert_eq!(s5.group_delay_us, 0);

    // Verify 80 ms equal-power cosine crossfade produces zero audible click (< -60 dBFS) on 440 Hz sine.
    let n_total = 12_000usize; // 250 ms
    let xf_start = 4_000usize;
    let xf_frames = 3_840usize; // 80 ms @ 48 kHz
    let old_mono: Vec<f32> = (0..n_total)
        .map(|i| (0.45 * (TAU * 440.0 * (i as f64) / (SAMPLE_RATE_HZ as f64)).sin()) as f32)
        .collect();
    // Phase-shifted new path (worst-case 90-degree shift between old & new read pointers).
    let phase_shift_samples = 1_440usize; // 30 ms jump
    let new_mono: Vec<f32> = (0..n_total)
        .map(|i| {
            (0.45 * (TAU * 440.0 * ((i + phase_shift_samples) as f64) / (SAMPLE_RATE_HZ as f64)).sin())
                as f32
        })
        .collect();

    let mut rendered = Vec::with_capacity(n_total);
    rendered.extend_from_slice(&old_mono[..xf_start]);
    let mut xf = EqualPowerCrossfade::new();
    xf.start_80ms();
    let mut blended = vec![0.0f32; xf_frames];
    xf.process_interleaved(
        &old_mono[xf_start..xf_start + xf_frames],
        &new_mono[xf_start..xf_start + xf_frames],
        &mut blended,
        1,
    );
    assert!(!xf.is_active());
    rendered.extend_from_slice(&blended);
    rendered.extend_from_slice(&new_mono[xf_start + xf_frames..]);

    let max_res = max_sine_click_residual(&rendered, 440.0, SAMPLE_RATE_HZ as f64);
    let max_res_dbfs = linear_to_dbfs(max_res as f64);
    assert!(
        max_res_dbfs < -60.0,
        "80 ms crossfade click residual {max_res:.6} ({max_res_dbfs:.2} dBFS) >= -60 dBFS"
    );
}

#[test]
fn sim_02_cascading_gain_hw_separation_and_gcc_phat_180ms_calibration() {
    // Cascading gain invariant: win:80 * mac:20 = 16% (0.16 ± 1e-4).
    let eff = compute_effective_gain(false, 80, false, 20);
    assert!((eff - 0.16).abs() <= 1.0e-4, "expected 0.16, got {eff}");
    assert_eq!(compute_effective_gain(true, 80, false, 20), 0.0);
    assert_eq!(compute_effective_gain(false, 80, true, 20), 0.0);

    // Hardware volume separation prevents squared attenuation.
    let sw_gain = compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::PureSoftwareDigital);
    let hw_gain = compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::OsEndpointHardware);
    let ddc_gain = compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::DdcHardwareVcp62);
    let ble_gain = compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::SmartMonitorBleAdb);
    assert!((sw_gain - 0.16).abs() <= 1.0e-4);
    assert!((hw_gain - 0.80).abs() <= 1.0e-4);
    assert!((ddc_gain - 0.80).abs() <= 1.0e-4);
    assert!((ble_gain - 0.80).abs() <= 1.0e-4);

    let mut hw_mixer = SyncAudioEndpointMixer::new(
        2,
        SAMPLE_RATE_HZ,
        HardwareVolumeMode::OsEndpointHardware,
        true,
        false,
        AsrcInterpolationMode::CubicHermite4,
    );
    hw_mixer.set_source_config(
        0,
        MixerSourceConfig {
            active: true,
            host_muted: false,
            host_vol_percent: 80,
        },
    );
    hw_mixer.set_output_volume(20, false);
    assert!((hw_mixer.effective_gain_for_slot(0) - 0.16).abs() <= 1.0e-4);
    assert!((hw_mixer.bus_digital_gain_for_slot(0) - 0.80).abs() <= 1.0e-4);

    // 20 ms Log-Chirp + GCC-PHAT simulating 180.0 ms Bluetooth latency + broadband noise.
    let cal = AcousticCalibrator::new(LogChirpConfig::default());
    let chirp = cal.reference_chirp();
    assert_eq!(chirp.len(), 960);

    let true_delay_ms = 180.0f64;
    let true_delay_samples = (true_delay_ms * 1e-3 * (SAMPLE_RATE_HZ as f64)).round() as usize;
    let mut rng = SplitMix64::new(0x51A0_0002_CA11_B007);
    let mut rec = vec![0.0f32; 24_000];
    for s in &mut rec {
        *s = (rng.next_gaussian() * 0.03) as f32;
    }
    for (i, &c) in chirp.iter().enumerate() {
        rec[true_delay_samples + i] += c * 0.65;
        rec[true_delay_samples + 480 + i] += c * 0.18; // early reflection at +10 ms
    }
    let meas = cal.measure_delay(&rec).expect("180 ms BT chirp must calibrate");
    assert!(meas.snr_db >= 8.0, "SNR too low: {:.2} dB", meas.snr_db);
    assert!(
        (meas.delay_ms - true_delay_ms).abs() <= 0.2,
        "GCC-PHAT error {:.4} ms > ±0.2 ms (est {:.4} ms)",
        (meas.delay_ms - true_delay_ms).abs(),
        meas.delay_ms
    );
}
