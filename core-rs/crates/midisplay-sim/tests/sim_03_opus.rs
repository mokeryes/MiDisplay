#![forbid(unsafe_code)]

//! SIM-03 (Phase 1.5): Weak-network 5% loss Opus 5 ms CELT chaos simulation suite.
//!
//! Covers:
//! 1. `sim_03_opus_awdl0_5pct_loss_bandwidth_recovery_and_sync`:
//!    - Mac (`0 ppm`) -> Win (`+100 ppm` `CrystalClock`), pre-synced + 500 ms probes, `8 s` (`1600` frames).
//!    - Periodic `awdl0` `45 ms` spike every `1000 ms`, `0..30 ms` Wi-Fi jitter, `5%` loss (random + burst).
//!    - Adaptive switch `PCM16LE -> OpusCelt5ms + SYNC_FLAG_REDUNDANT_PREV` after `3 s` degraded telemetry.
//!    - Verifies `>= 73.0%` packet-size reduction vs `1000 B` `PCM16LE`, `100%` recovery of isolated
//!      single-packet drops via `REDUNDANT_PREV` with exact `5000 us` timestamp spacing, and
//!      `<= ±2.0 ms` (`corr > 0.70`) acoustic sync alignment in the final 800 ms window.
//!    - Without `bundled-opus`, verifies safe lock/fallback to `PCM16LE`.
//! 2. `sim_03_opus_adaptive_switch_and_click_free_pcm_roundtrip` (`bundled-opus`):
//!    - Pure `440 Hz` stereo sine pilot across `PCM16LE -> (3 s degraded) -> Opus + isolated drops ->
//!      (15 s stable) -> PCM16LE`.
//!    - Verifies exact hysteresis thresholds (`3 s` up, `15 s` down), 100% single-drop recovery, and
//!      click-free waveform continuity (`max_sine_click_residual` `< -60.0 dBFS`).
//! 3. `sim_03_opus_fallback_disabled_or_peer_missing_bit8_locks_pcm16le` (always runs):
//!    - Verifies `AudioOpusFallbackEnabled = false` or peer missing `CAP_AUDIO_CODEC_OPUS` (Bit 8)
//!      locks `100%` to `CODEC_ID_PCM16LE` (`1000 B` packets) under `5%` loss for `6 s`.

use midisplay_audio::{
    ActiveAudioCodec, AdaptiveAudioRx, AdaptiveAudioTx, AdaptiveCodecSelector,
    EncodedAudioPackets, OpusCeltEncoder, VerFlagsCodec, CODEC_ID_PCM16LE, MDA2_MAX_PACKET_BYTES,
    OPUS_DEFAULT_BITRATE_BPS, STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_MODE_GROUP,
    SYNC_FLAG_REDUNDANT_PREV, SYNC_FLAG_SYNC_VALID, SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_proto::{CapabilityFlags, Mda2FrameHeader};
#[cfg(feature = "bundled-opus")]
use {
    core::f64::consts::TAU,
    midisplay_audio::{
        compute_acoustic_pts_us, AsrcInterpolationMode, DecodedAudioFrames, EncodedAudioPacket,
        LocalSyncDelayLine, SyncJitterPlayoutBuffer, CODEC_ID_OPUS, OPUS_ALGO_DELAY_US,
        OPUS_SWITCH_DOWN_HOLD_US, OPUS_SWITCH_UP_HOLD_US, SAMPLE_RATE_HZ,
    },
    midisplay_clock::{
        ClockConfig, NodeClockDescriptor, ProbeSample, UnifiedClockEngine, UnifiedTimestampUs,
    },
    midisplay_proto::HostId,
    midisplay_sim::{
        cross_correlate_sub_sample_lag, linear_to_dbfs, max_sine_click_residual, CrystalClock,
        JitterDistribution, LinkConfig, LinkDelivery, SimEventQueue, SimLink, SplitMix64,
        VirtualClock,
    },
    std::collections::{BTreeMap, BTreeSet, VecDeque},
    std::sync::Arc,
};

const FRAME_US: i64 = 5_000;
const FRAME_SAMPLES: usize = SYS_AUDIO_FRAME_SAMPLES as usize;
const STEREO_LEN: usize = FRAME_SAMPLES * 2;

#[cfg(feature = "bundled-opus")]
fn make_desc(uuid: &str, tier: u8) -> NodeClockDescriptor {
    let host_id = HostId::parse(uuid).unwrap();
    NodeClockDescriptor {
        short_id: host_id.short_id(),
        host_id,
        os_clock_tier: tier,
        boot_stability_class: 0,
    }
}

#[cfg(feature = "bundled-opus")]
fn make_base_hdr(
    source_short_id: u32,
    unified_ts_us: i64,
    group_delay_us: u32,
    clk_epoch_low8: u8,
) -> Mda2FrameHeader {
    Mda2FrameHeader {
        ver_flags_codec: VerFlagsCodec {
            version: 2,
            dtx: false,
            encrypted: true,
            channels: 2,
            codec_id: CODEC_ID_PCM16LE,
        }
        .to_byte(),
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: SYS_AUDIO_FRAME_SAMPLES,
        source_host_short_id: source_short_id,
        seq_num: 0,
        unified_capture_ts_us: unified_ts_us,
        group_playout_delay_us: group_delay_us,
        sync_epoch: 1,
        sync_flags: SYNC_FLAG_SYNC_VALID | SYNC_FLAG_MODE_GROUP,
        clk_epoch_low8,
        auth_tag64: [0x55; 8],
    }
}

#[cfg(feature = "bundled-opus")]
fn fill_chaos_audio_block(packet_idx: u64, out_stereo: &mut [f32; STEREO_LEN]) {
    let start_sample = packet_idx * (FRAME_SAMPLES as u64);
    let is_marker = packet_idx >= 20 && (packet_idx % 20 == 0);
    for f in 0..FRAME_SAMPLES {
        let s_idx = start_sample + f as u64;
        let t = (s_idx as f64) / (SAMPLE_RATE_HZ as f64);
        // Non-periodic multi-tone + periodic broadband marker avoids 440 Hz cycle-slip aliasing
        // during sub-sample cross-correlation across ±31 ms.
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

#[cfg(feature = "bundled-opus")]
fn fill_sine_block(packet_idx: u64, freq_hz: f64, amplitude: f64, out_stereo: &mut [f32; STEREO_LEN]) {
    let start_sample = packet_idx * (FRAME_SAMPLES as u64);
    for f in 0..FRAME_SAMPLES {
        let t = ((start_sample + f as u64) as f64) / (SAMPLE_RATE_HZ as f64);
        let l = (amplitude * (TAU * freq_hz * t).sin()) as f32;
        let r = (amplitude * (TAU * freq_hz * t + 0.35).sin()) as f32;
        out_stereo[f * 2] = l;
        out_stereo[f * 2 + 1] = r;
    }
}

#[cfg(feature = "bundled-opus")]
struct TelemetryWindow {
    outcomes: VecDeque<bool>,
    capacity: usize,
    last_transit_us: Option<i64>,
    jitter_us: f64,
}

#[cfg(feature = "bundled-opus")]
impl TelemetryWindow {
    fn new(capacity: usize) -> Self {
        Self {
            outcomes: VecDeque::with_capacity(capacity),
            capacity,
            last_transit_us: None,
            jitter_us: 0.0,
        }
    }

    fn record_delivery(&mut self, send_true_us: i64, arr_true_us: i64) {
        self.push_outcome(false);
        let transit_us = arr_true_us - send_true_us;
        if let Some(prev) = self.last_transit_us {
            let d = (transit_us - prev).abs() as f64;
            // RFC 3550 interarrival jitter estimator.
            self.jitter_us += (d - self.jitter_us) / 16.0;
        }
        self.last_transit_us = Some(transit_us);
    }

    fn record_drop(&mut self) {
        self.push_outcome(true);
    }

    fn push_outcome(&mut self, dropped: bool) {
        if self.outcomes.len() >= self.capacity {
            self.outcomes.pop_front();
        }
        self.outcomes.push_back(dropped);
    }

    fn loss_pct(&self) -> f32 {
        if self.outcomes.is_empty() {
            return 0.0;
        }
        let drops = self.outcomes.iter().filter(|&&d| d).count();
        (drops as f32) * 100.0 / (self.outcomes.len() as f32)
    }

    fn jitter_us(&self) -> u32 {
        self.jitter_us.round().clamp(0.0, u32::MAX as f64) as u32
    }
}

#[cfg(feature = "bundled-opus")]
#[derive(Clone, Copy)]
struct InFlightWirePacket {
    send_true_us: i64,
    packet: EncodedAudioPacket,
}

#[cfg(feature = "bundled-opus")]
#[test]
fn sim_03_opus_awdl0_5pct_loss_bandwidth_recovery_and_sync() {
    assert!(OpusCeltEncoder::is_bundled());

    let t0_true_us: i64 = 20_000_000;
    let duration_ms: i64 = 8_000; // 8 s (1600 x 5 ms stereo frames)
    let total_blocks = (duration_ms * 1_000 / FRAME_US) as u64;
    let world = Arc::new(VirtualClock::new(t0_true_us));

    let mac_desc = make_desc("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", 0);
    let win_desc = make_desc("a91c07d4-22be-4f6a-8d35-70e1b4c9f263", 1);

    // Mac 0 ppm -> Win +100 ppm crystal oscillator skew.
    let clk_mac = Arc::new(CrystalClock::new(Arc::clone(&world), 0, 0.0));
    let clk_win = Arc::new(CrystalClock::new(Arc::clone(&world), 4_000_000, 100.0));

    let (mut eng_mac, rdr_mac) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_mac.clone(), mac_desc.clone());
    let (mut eng_win, rdr_win) =
        UnifiedClockEngine::new(ClockConfig::default(), clk_win.clone(), win_desc.clone());
    eng_mac.on_membership(t0_true_us, &[mac_desc.clone(), win_desc.clone()]);
    eng_win.on_membership(
        clk_win.true_to_local_us(t0_true_us),
        &[mac_desc.clone(), win_desc.clone()],
    );

    // Pre-sync clock over 20 probe exchanges.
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

    let local_hw_us: u32 = 10_000;
    let remote_hw_us: u32 = 18_000;
    let d_group_us: u32 = 105_000;
    // Release out-of-order compressed packets one 5 ms frame before DAC playout deadline.
    // Max non-dropped one-way delay is 1.5 + 30 + 45 = 76.5 ms, leaving >8 ms margin before
    // `seq+1`'s deadline (107.5 - 18 - 5 = 84.5 ms) so delayed packets never trigger false skips,
    // while preventing recovered post-burst frames from arriving >2.5 ms early into `render_block`.
    let reorder_slack_us: i64 = 5_000;

    let mut local_line =
        LocalSyncDelayLine::new(16_384, 2, SAMPLE_RATE_HZ, AsrcInterpolationMode::CubicHermite4);
    let mut remote_buf =
        SyncJitterPlayoutBuffer::new(2, SAMPLE_RATE_HZ, 128, AsrcInterpolationMode::CubicHermite4);

    let mut selector = AdaptiveCodecSelector::new(true, true);
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    assert!(tx.is_opus_available());

    // ~5% total loss: 3.5% independent single-packet loss + ~1.5% consecutive burst loss (len 2..=4).
    let link_cfg = LinkConfig {
        base_one_way_us: 1_500,
        jitter: JitterDistribution::Uniform { max_us: 30_000 },
        random_loss_prob: 0.035,
        burst_loss_trigger_prob: 0.005,
        burst_loss_min_len: 2,
        burst_loss_max_len: 4,
        awdl0_period_us: Some(1_000_000),
        awdl0_spike_rtt_us: 45_000,
        awdl0_window_us: 45_000,
        awdl0_asymmetric: true,
        link_down: false,
    };
    let mut link = SimLink::new(link_cfg);
    let mut in_flight: SimEventQueue<InFlightWirePacket> = SimEventQueue::new();
    let mut reorder_buf: BTreeMap<u32, EncodedAudioPacket> = BTreeMap::new();
    let mut next_expected_seq: u32 = 0;
    let mut telemetry = TelemetryWindow::new(400);
    let mut rng = SplitMix64::new(0x51A0_0003_0905_2026);

    let ear_len = ((duration_ms + 300) as usize) * (SAMPLE_RATE_HZ as usize) / 1_000;
    let mut ear_local = vec![0.0f32; ear_len];
    let mut ear_remote = vec![0.0f32; ear_len];

    let mut src_block = [0.0f32; STEREO_LEN];
    let mut encoded_pkts = EncodedAudioPackets::empty();
    let mut decoded_frames = DecodedAudioFrames::empty();
    let mut out_local = [0.0f32; STEREO_LEN];
    let mut out_remote = [0.0f32; STEREO_LEN];

    let mut dropped_seqs = BTreeSet::new();
    let mut delivered_opus_seqs = BTreeSet::new();
    let mut recovered_opus_seqs = BTreeSet::new();
    let mut opus_start_seq: Option<u32> = None;
    let mut opus_switch_tick: Option<u64> = None;
    let mut last_opus_seq: u32 = 0;
    let mut opus_steady_bytes_total: u64 = 0;
    let mut opus_steady_packet_count: u64 = 0;
    let mut prev_steady_opus_frame: Option<(u32, i64)> = None;

    for tick in 0..total_blocks {
        let now_true_us = t0_true_us + (tick as i64) * FRAME_US;
        world.set_us(now_true_us);
        let mac_now = clk_mac.true_to_local_us(now_true_us);
        let win_now = clk_win.true_to_local_us(now_true_us);

        // Periodic clock sync every 500 ms against +100 ppm crystal skew.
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

        // Feed live receiver telemetry into the adaptive codec selector.
        let target_codec =
            selector.observe_network(now_true_us, telemetry.loss_pct(), telemetry.jitter_us());
        if tick == 0 {
            assert_eq!(target_codec, ActiveAudioCodec::Pcm16Le);
        }

        fill_chaos_audio_block(tick, &mut src_block);
        let acoustic_pts_us = compute_acoustic_pts_us(&snap_mac, mac_now, d_group_us);
        local_line.push_capture_frames(&src_block, acoustic_pts_us);

        let unified_capture_ts_us = snap_mac.local_to_unified_us(mac_now).0;
        let base_hdr = make_base_hdr(
            mac_desc.short_id.get(),
            unified_capture_ts_us,
            d_group_us,
            (snap_mac.epoch_id & 0xff) as u8,
        );
        tx.encode_frame_into(&base_hdr, target_codec, &src_block, &mut encoded_pkts)
            .unwrap();
        assert_eq!(encoded_pkts.len(), 1);

        let pkt = encoded_pkts.as_slice()[0];
        if pkt.codec == ActiveAudioCodec::OpusCelt5ms {
            let vfc = VerFlagsCodec::from_byte(pkt.header.ver_flags_codec);
            assert_eq!(vfc.codec_id, CODEC_ID_OPUS);
            assert_ne!(
                pkt.header.sync_flags & SYNC_FLAG_REDUNDANT_PREV,
                0,
                "expected SYNC_FLAG_REDUNDANT_PREV in Opus mode at tick {tick}"
            );
            assert_eq!(
                unified_capture_ts_us - pkt.header.unified_capture_ts_us,
                i64::from(OPUS_ALGO_DELAY_US),
                "expected Opus 2.5 ms algorithmic delay offset in capture timestamp"
            );
            if opus_start_seq.is_none() {
                opus_start_seq = Some(pkt.header.seq_num);
                opus_switch_tick = Some(tick);
            } else {
                opus_steady_bytes_total += pkt.len as u64;
                opus_steady_packet_count += 1;
            }
            last_opus_seq = pkt.header.seq_num;
        } else {
            assert_eq!(pkt.len, MDA2_MAX_PACKET_BYTES);
            assert_eq!(
                VerFlagsCodec::from_byte(pkt.header.ver_flags_codec).codec_id,
                CODEC_ID_PCM16LE
            );
        }

        match link.sample_one_way(now_true_us, &mut rng) {
            LinkDelivery::Deliver { delay_us, .. } => {
                in_flight.push(
                    now_true_us + delay_us,
                    InFlightWirePacket {
                        send_true_us: now_true_us,
                        packet: pkt,
                    },
                );
            }
            LinkDelivery::DropRandom | LinkDelivery::DropBurst | LinkDelivery::DropLinkDown => {
                dropped_seqs.insert(pkt.header.seq_num);
            }
        }

        while let Some((arr_us, item)) = in_flight.pop_due(now_true_us) {
            telemetry.record_delivery(item.send_true_us, arr_us);
            let seq = item.packet.header.seq_num;
            if seq >= next_expected_seq {
                reorder_buf.insert(seq, item.packet);
            }
        }

        // Release in-order compressed packets immediately; only skip past a missing seq once
        // the earliest queued packet approaches its playout deadline.
        loop {
            let Some((&first_seq, first_pkt)) = reorder_buf.iter().next() else {
                break;
            };
            let first_is_in_order = first_seq == next_expected_seq;
            let first_pts_unified = first_pkt
                .header
                .unified_capture_ts_us
                .saturating_add(i64::from(first_pkt.header.group_playout_delay_us));
            let first_pts_local =
                snap_win.unified_to_local_us(UnifiedTimestampUs(first_pts_unified));
            let deadline_reached =
                first_pts_local <= win_now + i64::from(remote_hw_us) + reorder_slack_us;

            if !first_is_in_order && !deadline_reached {
                break;
            }

            let skipped = first_seq.saturating_sub(next_expected_seq);
            for _ in 0..skipped {
                telemetry.record_drop();
            }

            let wire_pkt = reorder_buf.remove(&first_seq).unwrap();
            next_expected_seq = first_seq.saturating_add(1);
            if wire_pkt.codec == ActiveAudioCodec::OpusCelt5ms {
                delivered_opus_seqs.insert(first_seq);
            }

            rx.decode_packet_into(wire_pkt.as_slice(), &mut decoded_frames)
                .unwrap();
            for df in decoded_frames.iter() {
                if df.codec == ActiveAudioCodec::OpusCelt5ms {
                    if df.recovered_from_redundant {
                        recovered_opus_seqs.insert(df.seq_num);
                    }
                    if df.frame_samples == SYS_AUDIO_FRAME_SAMPLES {
                        if let Some((prev_seq, prev_ts)) = prev_steady_opus_frame {
                            if df.seq_num == prev_seq + 1 {
                                assert_eq!(
                                    df.unified_capture_ts_us - prev_ts,
                                    FRAME_US,
                                    "Opus timestamp mismatch between seq {prev_seq} and {}",
                                    df.seq_num
                                );
                            }
                        }
                        prev_steady_opus_frame = Some((df.seq_num, df.unified_capture_ts_us));
                    }
                }
                let _ = remote_buf.enqueue_packet(
                    df.seq_num,
                    df.unified_capture_ts_us,
                    wire_pkt.header.group_playout_delay_us,
                    wire_pkt.header.sync_epoch,
                    wire_pkt.header.sync_flags,
                    df.pcm(),
                    usize::from(df.channels),
                );
            }
        }

        local_line.render_aligned(&mut out_local, &snap_mac, mac_now, local_hw_us, 0);
        let _under = remote_buf.render_block(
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
    }

    assert!(link.spike_hits > 0, "expected periodic awdl0 spikes");
    assert!(link.random_dropped > 0, "expected random packet drops");
    assert!(link.burst_dropped > 0, "expected burst consecutive drops");
    let switch_tick = opus_switch_tick.expect("selector must switch to OpusCelt5ms after 3 s");
    assert!(
        switch_tick >= (OPUS_SWITCH_UP_HOLD_US / FRAME_US) as u64,
        "switched to Opus too early at tick {switch_tick}"
    );
    assert!(
        switch_tick < 900,
        "switched to Opus too late at tick {switch_tick}"
    );

    // 1. Bandwidth reduction >= 73.0% vs 1000 B MDA2 PCM16LE.
    assert!(opus_steady_packet_count > 500);
    let avg_opus_bytes = (opus_steady_bytes_total as f64) / (opus_steady_packet_count as f64);
    let reduction_pct = (1.0 - avg_opus_bytes / (MDA2_MAX_PACKET_BYTES as f64)) * 100.0;
    assert!(
        reduction_pct >= 73.0,
        "Opus + REDUNDANT_PREV avg={avg_opus_bytes:.1} B reduction={reduction_pct:.2}% < 73.0%"
    );

    // 2. 100% recovery of all isolated single-packet drops during Opus steady state.
    let start_seq = opus_start_seq.unwrap();
    let mut total_isolated_single_drops = 0u64;
    let mut recovered_isolated_single_drops = 0u64;
    for seq in (start_seq + 1)..last_opus_seq {
        let is_isolated_drop = dropped_seqs.contains(&seq)
            && !dropped_seqs.contains(&(seq - 1))
            && !dropped_seqs.contains(&(seq + 1))
            && delivered_opus_seqs.contains(&(seq - 1))
            && delivered_opus_seqs.contains(&(seq + 1));
        if is_isolated_drop {
            total_isolated_single_drops += 1;
            if recovered_opus_seqs.contains(&seq) {
                recovered_isolated_single_drops += 1;
            }
        }
    }
    assert!(
        total_isolated_single_drops > 0,
        "expected at least one isolated single drop during Opus steady state"
    );
    assert_eq!(
        recovered_isolated_single_drops, total_isolated_single_drops,
        "not all isolated single drops were recovered via REDUNDANT_PREV ({recovered_isolated_single_drops}/{total_isolated_single_drops})"
    );

    // 3. Steady-state acoustic sync alignment in final 800 ms window (<= ±2.0 ms, corr > 0.70).
    // Search ±12.5 ms (±600 samples, >6x the ±2.0 ms limit) so debug-mode runtime stays < 1.0 s.
    let win_start = (duration_ms as usize - 1_500) * (SAMPLE_RATE_HZ as usize) / 1_000;
    let win_len = 800 * (SAMPLE_RATE_HZ as usize) / 1_000;
    let (lag_samples, corr) =
        cross_correlate_sub_sample_lag(&ear_local, &ear_remote, win_start, win_len, 600);
    let skew_ms = lag_samples * 1_000.0 / (SAMPLE_RATE_HZ as f64);
    eprintln!(
        "[sim_03_opus] switch_tick={switch_tick} loss={:.2}% (rand={}, burst={}) avg_pkt={avg_opus_bytes:.1}B reduction={reduction_pct:.2}% isolated_recovery={recovered_isolated_single_drops}/{total_isolated_single_drops} corr={corr:.4} skew={skew_ms:.3}ms",
        (link.random_dropped + link.burst_dropped) as f64 * 100.0 / (link.sent_count as f64),
        link.random_dropped,
        link.burst_dropped
    );
    assert!(
        corr > 0.70,
        "Opus chaos stream lost correlation ({corr:.4})"
    );
    assert!(
        skew_ms.abs() <= 2.0,
        "Opus steady-state acoustic skew {skew_ms:.3} ms exceeded ±2.0 ms"
    );
}

#[cfg(not(feature = "bundled-opus"))]
#[test]
fn sim_03_opus_awdl0_5pct_loss_bandwidth_recovery_and_sync() {
    assert!(!OpusCeltEncoder::is_bundled());
    let mut selector = AdaptiveCodecSelector::new(true, true);
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    assert!(!tx.is_opus_available());

    let src_block = [0.1f32; STEREO_LEN];
    let mut encoded_pkts = EncodedAudioPackets::empty();
    let mut decoded_frames = midisplay_audio::DecodedAudioFrames::empty();

    for tick in 0..1_000u64 {
        let now_us = 10_000_000 + (tick as i64) * FRAME_US;
        let active = selector.observe_network(now_us, 5.0, 20_000);
        assert_eq!(active, ActiveAudioCodec::Pcm16Le);

        let base_hdr = Mda2FrameHeader {
            ver_flags_codec: VerFlagsCodec {
                version: 2,
                dtx: false,
                encrypted: true,
                channels: 2,
                codec_id: CODEC_ID_PCM16LE,
            }
            .to_byte(),
            stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
            frame_samples: SYS_AUDIO_FRAME_SAMPLES,
            source_host_short_id: 0x0102_0304,
            seq_num: tick as u32,
            unified_capture_ts_us: now_us,
            group_playout_delay_us: 105_000,
            sync_epoch: 1,
            sync_flags: SYNC_FLAG_SYNC_VALID | SYNC_FLAG_MODE_GROUP,
            clk_epoch_low8: 1,
            auth_tag64: [0x55; 8],
        };
        tx.encode_frame_into(&base_hdr, active, &src_block, &mut encoded_pkts)
            .unwrap();
        assert_eq!(encoded_pkts.len(), 1);
        let pkt = &encoded_pkts.as_slice()[0];
        assert_eq!(pkt.codec, ActiveAudioCodec::Pcm16Le);
        assert_eq!(pkt.len, MDA2_MAX_PACKET_BYTES);
        assert_eq!(
            VerFlagsCodec::from_byte(pkt.header.ver_flags_codec).codec_id,
            CODEC_ID_PCM16LE
        );
        rx.decode_packet_into(pkt.as_slice(), &mut decoded_frames)
            .unwrap();
        assert_eq!(decoded_frames.len(), 1);
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn sim_03_opus_adaptive_switch_and_click_free_pcm_roundtrip() {
    let t0_us: i64 = 50_000_000;
    let normal_ticks: u64 = 200; // 1.0 s PCM16LE
    let switch_up_ticks: u64 = (OPUS_SWITCH_UP_HOLD_US / FRAME_US) as u64; // 600 ticks (3.0 s)
    let opus_loss_ticks: u64 = 200; // 1.0 s degraded Opus with isolated single drops
    let switch_down_ticks: u64 = (OPUS_SWITCH_DOWN_HOLD_US / FRAME_US) as u64; // 3000 ticks (15.0 s)
    let tail_pcm_ticks: u64 = 100; // 0.5 s PCM16LE tail
    let total_ticks =
        normal_ticks + switch_up_ticks + opus_loss_ticks + switch_down_ticks + tail_pcm_ticks;

    let degraded_start_tick = normal_ticks;
    let expected_switch_up_tick = degraded_start_tick + switch_up_ticks;
    let stable_start_tick = expected_switch_up_tick + opus_loss_ticks;
    let expected_switch_down_tick = stable_start_tick + switch_down_ticks;

    // Five isolated single-packet drops spaced well apart during Opus operation.
    let drop_ticks: BTreeSet<u64> = [
        expected_switch_up_tick + 25,
        expected_switch_up_tick + 60,
        expected_switch_up_tick + 95,
        expected_switch_up_tick + 135,
        expected_switch_up_tick + 170,
    ]
    .into_iter()
    .collect();

    let mut selector = AdaptiveCodecSelector::new(true, true);
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();

    let mut src_block = [0.0f32; STEREO_LEN];
    let mut encoded_pkts = EncodedAudioPackets::empty();
    let mut decoded_frames = DecodedAudioFrames::empty();

    let mut out_l = Vec::with_capacity((total_ticks as usize) * FRAME_SAMPLES);
    let mut out_r = Vec::with_capacity((total_ticks as usize) * FRAME_SAMPLES);
    let mut timestamps: Vec<(i64, u16)> = Vec::with_capacity((total_ticks as usize) + 8);
    let mut actual_switch_up_tick: Option<u64> = None;
    let mut actual_switch_down_tick: Option<u64> = None;
    let mut recovered_count = 0usize;
    let mut prev_codec = ActiveAudioCodec::Pcm16Le;

    for tick in 0..total_ticks {
        let now_us = t0_us + (tick as i64) * FRAME_US;
        let (loss_pct, jitter_us) = if tick < degraded_start_tick {
            (0.0, 2_000)
        } else if tick < stable_start_tick {
            (5.0, 15_000)
        } else {
            (0.2, 3_000)
        };

        let target = selector.observe_network(now_us, loss_pct, jitter_us);
        if prev_codec == ActiveAudioCodec::Pcm16Le && target == ActiveAudioCodec::OpusCelt5ms {
            actual_switch_up_tick = Some(tick);
        } else if prev_codec == ActiveAudioCodec::OpusCelt5ms && target == ActiveAudioCodec::Pcm16Le
        {
            actual_switch_down_tick = Some(tick);
        }
        prev_codec = target;

        fill_sine_block(tick, 440.0, 0.5, &mut src_block);
        let base_hdr = make_base_hdr(0x0A0B_0C0D, now_us, 45_000, 1);
        tx.encode_frame_into(&base_hdr, target, &src_block, &mut encoded_pkts)
            .unwrap();

        if Some(tick) == actual_switch_down_tick {
            assert_eq!(encoded_pkts.len(), 2);
            assert_eq!(encoded_pkts.as_slice()[0].header.frame_samples, 120);
            assert_eq!(encoded_pkts.as_slice()[1].header.frame_samples, 240);
        } else {
            assert_eq!(encoded_pkts.len(), 1);
        }

        if drop_ticks.contains(&tick) {
            continue;
        }

        for pkt in encoded_pkts.iter() {
            rx.decode_packet_into(pkt.as_slice(), &mut decoded_frames)
                .unwrap();
            for df in decoded_frames.iter() {
                if df.recovered_from_redundant {
                    recovered_count += 1;
                }
                timestamps.push((df.unified_capture_ts_us, df.frame_samples));
                for pair in df.pcm().chunks_exact(2) {
                    out_l.push(pair[0]);
                    out_r.push(pair[1]);
                }
            }
        }
    }

    assert_eq!(
        actual_switch_up_tick,
        Some(expected_switch_up_tick),
        "switch-up timing must match 3 s hysteresis threshold"
    );
    assert_eq!(
        actual_switch_down_tick,
        Some(expected_switch_down_tick),
        "switch-down timing must match 15 s hysteresis threshold"
    );
    assert_eq!(recovered_count, drop_ticks.len());
    assert_eq!(out_l.len(), (total_ticks as usize) * FRAME_SAMPLES);
    assert_eq!(out_r.len(), (total_ticks as usize) * FRAME_SAMPLES);

    for pair in timestamps.windows(2) {
        let (ts0, n0) = pair[0];
        let (ts1, _) = pair[1];
        let expected_step_us = (i64::from(n0) * 1_000_000) / i64::from(SAMPLE_RATE_HZ);
        assert_eq!(
            ts1 - ts0,
            expected_step_us,
            "timestamp discontinuity across switch/loss recovery: {pair:?}"
        );
    }

    let res_l = max_sine_click_residual(&out_l, 440.0, f64::from(SAMPLE_RATE_HZ));
    let res_r = max_sine_click_residual(&out_r, 440.0, f64::from(SAMPLE_RATE_HZ));
    let max_res = res_l.max(res_r);
    let click_dbfs = linear_to_dbfs(f64::from(max_res));
    eprintln!(
        "[sim_03_opus_switch] switch_up={actual_switch_up_tick:?} switch_down={actual_switch_down_tick:?} recovered={recovered_count}/{} click_residual={max_res:.6} ({click_dbfs:.2} dBFS)",
        drop_ticks.len()
    );
    assert!(
        click_dbfs < -60.0,
        "PCM16LE <-> Opus roundtrip click residual {click_dbfs:.2} dBFS >= -60.0 dBFS"
    );
}

#[test]
fn sim_03_opus_fallback_disabled_or_peer_missing_bit8_locks_pcm16le() {
    assert_eq!(CapabilityFlags::CAP_AUDIO_CODEC_OPUS.bits(), 1u64 << 8);
    #[cfg(feature = "bundled-opus")]
    assert!(OpusCeltEncoder::is_bundled());
    #[cfg(not(feature = "bundled-opus"))]
    assert!(!OpusCeltEncoder::is_bundled());

    let cases = [
        ("fallback_disabled", false, CapabilityFlags::CAP_AUDIO_CODEC_OPUS),
        ("peer_missing_bit8", true, CapabilityFlags::CAP_SYNC_PLAYOUT_V3),
    ];

    let mut src_block = [0.0f32; STEREO_LEN];
    for (i, s) in src_block.iter_mut().enumerate() {
        *s = ((i as f32) * 0.01).sin() * 0.25;
    }
    let mut encoded_pkts = EncodedAudioPackets::empty();

    for (label, fallback_enabled, peer_caps) in cases {
        let peer_has_opus = peer_caps.contains(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        let mut selector = AdaptiveCodecSelector::new(fallback_enabled, peer_has_opus);
        let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();

        // 6 s (1200 frames) at 5% loss and 20 ms jitter must stay 100% locked on PCM16LE.
        for tick in 0..1_200u64 {
            let now_us = 100_000_000 + (tick as i64) * FRAME_US;
            let active = selector.observe_network(now_us, 5.0, 20_000);
            assert_eq!(
                active,
                ActiveAudioCodec::Pcm16Le,
                "{label}: unexpectedly switched off PCM16LE at tick {tick}"
            );

            let base_hdr = Mda2FrameHeader {
                ver_flags_codec: VerFlagsCodec {
                    version: 2,
                    dtx: false,
                    encrypted: true,
                    channels: 2,
                    codec_id: CODEC_ID_PCM16LE,
                }
                .to_byte(),
                stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
                frame_samples: SYS_AUDIO_FRAME_SAMPLES,
                source_host_short_id: 0x0506_0708,
                seq_num: 0,
                unified_capture_ts_us: now_us,
                group_playout_delay_us: 45_000,
                sync_epoch: 1,
                sync_flags: SYNC_FLAG_SYNC_VALID | SYNC_FLAG_MODE_GROUP,
                clk_epoch_low8: 1,
                auth_tag64: [0xAA; 8],
            };
            tx.encode_frame_into(&base_hdr, active, &src_block, &mut encoded_pkts)
                .unwrap();
            assert_eq!(encoded_pkts.len(), 1);
            let pkt = &encoded_pkts.as_slice()[0];
            assert_eq!(pkt.codec, ActiveAudioCodec::Pcm16Le);
            assert_eq!(pkt.len, MDA2_MAX_PACKET_BYTES);
            assert_eq!(
                VerFlagsCodec::from_byte(pkt.header.ver_flags_codec).codec_id,
                CODEC_ID_PCM16LE
            );
            assert_eq!(pkt.header.sync_flags & SYNC_FLAG_REDUNDANT_PREV, 0);
        }
    }
}
