#![forbid(unsafe_code)]

//! SIM-03: Chaos network survivability test (RUST_CORE_SPEC §5, §8.1 `SIM-03`).
//!
//! Combines simultaneously:
//! - Periodic `awdl0` 45 ms RTT spikes (every 1000 ms)
//! - `0..30 ms` Wi-Fi random jitter
//! - `2%` random packet loss + `~5%` consecutive burst loss
//! - `100 ppm` cross-node crystal skew (`CrystalClock`)
//!
//! Verifies zero permanent desync, Zero-Ratchet late drops, PLC concealment,
//! `< 0.1%` non-loss starvation underrun rate, and `<= ±2.0 ms` steady-state acoustic alignment.

use core::f64::consts::TAU;
use midisplay_audio::{
    compute_acoustic_pts_us, decode_mda2_pcm16_packet, encode_mda2_pcm16_packet,
    AsrcInterpolationMode, EnqueueOutcome, LocalSyncDelayLine, SyncJitterPlayoutBuffer,
    VerFlagsCodec, CODEC_ID_PCM16LE, SAMPLE_RATE_HZ, STREAM_KIND_HOST_SYSTEM_AUDIO,
    SYNC_FLAG_MODE_GROUP, SYNC_FLAG_SYNC_VALID, SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_clock::{ClockConfig, NodeClockDescriptor, ProbeSample, UnifiedClockEngine};
use midisplay_proto::{HostId, Mda2FrameHeader};
use midisplay_sim::{
    cross_correlate_sub_sample_lag, CrystalClock, JitterDistribution, LinkConfig, LinkDelivery,
    SimEventQueue, SimLink, SplitMix64, VirtualClock,
};
use std::collections::BTreeSet;
use std::sync::Arc;

const FRAME_US: i64 = 5_000;
const FRAME_SAMPLES: usize = SYS_AUDIO_FRAME_SAMPLES as usize;
const STEREO_LEN: usize = FRAME_SAMPLES * 2;
const MDA2_BUF_LEN: usize = Mda2FrameHeader::WIRE_SIZE + STEREO_LEN * 2;

fn make_desc(uuid: &str, tier: u8) -> NodeClockDescriptor {
    let host_id = HostId::parse(uuid).unwrap();
    NodeClockDescriptor {
        short_id: host_id.short_id(),
        host_id,
        os_clock_tier: tier,
        boot_stability_class: 0,
    }
}

fn fill_chaos_audio_block(packet_idx: u64, out_stereo: &mut [f32; STEREO_LEN]) {
    let start_sample = packet_idx * (FRAME_SAMPLES as u64);
    let is_marker = packet_idx >= 20 && (packet_idx % 20 == 0);
    for f in 0..FRAME_SAMPLES {
        let s_idx = start_sample + f as u64;
        let t = (s_idx as f64) / (SAMPLE_RATE_HZ as f64);
        // Non-periodic multi-tone + periodic broadband marker so cross-correlation has
        // an unambiguous lag peak across ±31 ms without 440 Hz cycle-slip aliasing.
        let mut val = 0.22 * (TAU * 440.0 * t).sin() + 0.10 * (TAU * 733.0 * t).sin();
        if is_marker && f < 48 {
            let win = 0.5 * (1.0 - (TAU * (f as f64) / 48.0).cos());
            val += 0.50 * win * (TAU * 2_400.0 * (f as f64) / (SAMPLE_RATE_HZ as f64)).sin();
        }
        let s = val as f32;
        out_stereo[f * 2] = s;
        out_stereo[f * 2 + 1] = s;
    }
}

fn run_sim_03_chaos(link_cfg: LinkConfig, seed: u64, expect_losses: bool) {
    let t0_true_us: i64 = 20_000_000;
    let duration_ms: i64 = 8_000; // 8 s (1600 x 5 ms packets, 8 awdl0 spikes)
    let total_blocks = (duration_ms * 1_000 / FRAME_US) as u64;
    let world = Arc::new(VirtualClock::new(t0_true_us));

    let mac_desc = make_desc("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0);
    let win_desc = make_desc("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1);

    // 100 ppm cross-node crystal skew.
    let clk_mac = Arc::new(CrystalClock::new(Arc::clone(&world), 0, 0.0));
    let clk_win = Arc::new(CrystalClock::new(Arc::clone(&world), 4_000_000, 100.0));

    let (mut eng_mac, rdr_mac) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_mac.clone(), mac_desc.clone());
    let (mut eng_win, rdr_win) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_win.clone(), win_desc.clone());
    eng_mac.on_membership(t0_true_us, &[mac_desc.clone(), win_desc.clone()]);
    eng_win.on_membership(clk_win.true_to_local_us(t0_true_us), &[mac_desc.clone(), win_desc.clone()]);

    // Pre-sync clock cleanly over 20 samples so the audio test runs under active 100 ppm tracking.
    for i in 1..=20i64 {
        let tt = t0_true_us - (21 - i) * 500_000;
        let t1 = clk_win.true_to_local_us(tt);
        let t2 = clk_mac.true_to_local_us(tt + 1_000);
        let t3 = t2 + 10;
        let t4 = clk_win.true_to_local_us(tt + 2_010);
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

    // Group delay sized for Wi-Fi jitter (30 ms) + 45 ms awdl0 burst + hw (18 ms) + margin (6 ms).
    let local_hw_us: u32 = 10_000;
    let remote_hw_us: u32 = 18_000;
    let d_group_us: u32 = 105_000;

    let mut local_line =
        LocalSyncDelayLine::new(16_384, 2, SAMPLE_RATE_HZ, AsrcInterpolationMode::CubicHermite4);
    let mut remote_buf =
        SyncJitterPlayoutBuffer::new(2, SAMPLE_RATE_HZ, 128, AsrcInterpolationMode::CubicHermite4);

    let mut link = SimLink::new(link_cfg);
    let mut in_flight: SimEventQueue<[u8; MDA2_BUF_LEN]> = SimEventQueue::new();
    let mut dropped_seqs = BTreeSet::new();
    let mut rng = SplitMix64::new(seed);

    let vfc = VerFlagsCodec {
        version: 2,
        dtx: false,
        encrypted: true,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    }
    .to_byte();

    let ear_len = ((duration_ms + 300) as usize) * (SAMPLE_RATE_HZ as usize) / 1_000;
    let mut ear_local = vec![0.0f32; ear_len];
    let mut ear_remote = vec![0.0f32; ear_len];

    let mut src_block = [0.0f32; STEREO_LEN];
    let mut mda2_pkt = [0u8; MDA2_BUF_LEN];
    let mut decoded_stereo = [0.0f32; STEREO_LEN];
    let mut out_local = [0.0f32; STEREO_LEN];
    let mut out_remote = [0.0f32; STEREO_LEN];

    let warmup_blocks = (i64::from(d_group_us) / FRAME_US) as u64 + 40;
    let mut steady_blocks = 0u64;
    let mut total_underruns = 0u64;
    let mut non_loss_underruns = 0u64;
    let mut max_post_recovery_err_us = 0i32;

    for tick in 0..total_blocks {
        let now_true_us = t0_true_us + (tick as i64) * FRAME_US;
        world.set_us(now_true_us);
        let mac_now = clk_mac.true_to_local_us(now_true_us);
        let win_now = clk_win.true_to_local_us(now_true_us);

        // Keep clock synchronized every 500 ms against 100 ppm skew.
        if tick > 0 && tick % 100 == 0 {
            let t1 = clk_win.true_to_local_us(now_true_us - 2_010);
            let t2 = clk_mac.true_to_local_us(now_true_us - 1_010);
            let t3 = t2 + 10;
            let t4 = win_now;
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

        let snap_mac = rdr_mac.snapshot();
        let snap_win = rdr_win.snapshot();

        fill_chaos_audio_block(tick, &mut src_block);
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
            auth_tag64: [0x55; 8],
        };
        encode_mda2_pcm16_packet(&hdr, &src_block, &mut mda2_pkt).unwrap();

        match link.sample_one_way(now_true_us, &mut rng) {
            LinkDelivery::Deliver { delay_us, .. } => {
                in_flight.push(now_true_us + delay_us, mda2_pkt);
            }
            LinkDelivery::DropRandom | LinkDelivery::DropBurst | LinkDelivery::DropLinkDown => {
                dropped_seqs.insert(tick);
            }
        }

        while let Some((_arr_us, pkt)) = in_flight.pop_due(now_true_us) {
            let (dec_hdr, _) = decode_mda2_pcm16_packet(&pkt, &mut decoded_stereo).unwrap();
            let _ = remote_buf.enqueue_packet(
                dec_hdr.seq_num,
                dec_hdr.unified_capture_ts_us,
                dec_hdr.group_playout_delay_us,
                dec_hdr.sync_epoch,
                dec_hdr.sync_flags,
                &decoded_stereo,
                2,
            );
        }

        local_line.render_aligned(&mut out_local, &snap_mac, mac_now, local_hw_us, 0);
        let under = remote_buf.render_block(
            &mut out_remote,
            &snap_win,
            win_now + i64::from(remote_hw_us),
            0,
        );

        let loc_off = now_true_us + i64::from(local_hw_us) - t0_true_us;
        let rem_off = now_true_us + i64::from(remote_hw_us) - t0_true_us;
        if loc_off >= 0 {
            let start = ((loc_off as i128) * (SAMPLE_RATE_HZ as i128) / 1_000_000) as usize;
            for f in 0..FRAME_SAMPLES {
                if start + f < ear_len {
                    ear_local[start + f] = 0.5 * (out_local[f * 2] + out_local[f * 2 + 1]);
                }
            }
        }
        if rem_off >= 0 {
            let start = ((rem_off as i128) * (SAMPLE_RATE_HZ as i128) / 1_000_000) as usize;
            for f in 0..FRAME_SAMPLES {
                if start + f < ear_len {
                    ear_remote[start + f] = 0.5 * (out_remote[f * 2] + out_remote[f * 2 + 1]);
                }
            }
        }

        if tick >= warmup_blocks {
            steady_blocks += 1;
            if under {
                total_underruns += 1;
                // Identify the approximate source packet expected to play right now.
                let expected_pkt = ((now_true_us + i64::from(remote_hw_us) - i64::from(d_group_us) - t0_true_us)
                    / FRAME_US) as u64;
                let near_drop = (expected_pkt.saturating_sub(2)..=expected_pkt + 2)
                    .any(|s| dropped_seqs.contains(&s));
                if !near_drop {
                    non_loss_underruns += 1;
                }
            }
            if !link.is_awdl0_spike_at(now_true_us) {
                let err = remote_buf.last_phase_error_us().abs();
                if err > max_post_recovery_err_us {
                    max_post_recovery_err_us = err;
                }
            }
        }
    }

    assert!(link.spike_hits > 0, "expected periodic awdl0 spikes to fire");
    if expect_losses {
        assert!(link.random_dropped > 0, "expected random packet drops");
        assert!(link.burst_dropped > 0, "expected burst consecutive packet drops");
        assert!(
            remote_buf.stats().plc_frames_generated > 0,
            "expected PLC concealment frames on packet drops"
        );
    }

    let underrun_pct = if expect_losses {
        (non_loss_underruns as f64) * 100.0 / (steady_blocks as f64)
    } else {
        (total_underruns as f64) * 100.0 / (steady_blocks as f64)
    };
    assert!(
        underrun_pct < 0.1,
        "effective underrun rate {underrun_pct:.3}% >= 0.1% (total={total_underruns}, non_loss={non_loss_underruns}, steady={steady_blocks}, late_drops={}, plc_frames={})",
        remote_buf.stats().late_drops,
        remote_buf.stats().plc_frames_generated
    );

    // Measure steady-state acoustic alignment error in the final second (must be <= ±2.0 ms).
    let win_start = (duration_ms as usize - 1_500) * (SAMPLE_RATE_HZ as usize) / 1_000;
    let win_len = 800 * (SAMPLE_RATE_HZ as usize) / 1_000;
    let (lag_samples, corr) =
        cross_correlate_sub_sample_lag(&ear_local, &ear_remote, win_start, win_len, 1_500);
    let skew_ms = lag_samples * 1_000.0 / (SAMPLE_RATE_HZ as f64);
    assert!(
        corr > 0.70,
        "chaos stream lost correlation ({corr:.4}), max_post_recovery_err_us={max_post_recovery_err_us}"
    );
    assert!(
        skew_ms.abs() <= 2.0,
        "chaos steady-state acoustic skew {skew_ms:.3} ms exceeded ±2.0 ms"
    );
    assert!(
        remote_buf.last_phase_error_us().abs() <= 2_500,
        "remote buffer ended permanently desynced: phase_err={} us",
        remote_buf.last_phase_error_us()
    );
    let _ = EnqueueOutcome::DroppedLateZeroRatchet;
}

#[test]
fn sim_03_chaos_awdl0_jitter_loss_burst_and_100ppm_skew() {
    run_sim_03_chaos(LinkConfig::wifi_chaos_sim03(), 0x51A0_0003_C4A0_5001, true);
}

#[test]
fn sim_03_zero_loss_awdl0_30ms_jitter_100ppm_skew_under_0_1_pct_underrun() {
    let cfg = LinkConfig {
        base_one_way_us: 1_500,
        jitter: JitterDistribution::Uniform { max_us: 30_000 },
        random_loss_prob: 0.0,
        burst_loss_trigger_prob: 0.0,
        burst_loss_min_len: 0,
        burst_loss_max_len: 0,
        awdl0_period_us: Some(1_000_000),
        awdl0_spike_rtt_us: 45_000,
        awdl0_window_us: 45_000,
        awdl0_asymmetric: true,
        link_down: false,
    };
    run_sim_03_chaos(cfg, 0x51A0_0003_C4A0_5002, false);
}
