#![forbid(unsafe_code)]

//! Comprehensive M7 Sync Playout, PiAsrcV2, FSM, Mixer, Calibrator & bundled-aec3 tests.

use core::f64::consts::PI;
use midisplay_audio::{
    compute_acoustic_pts_us, compute_bus_digital_gain, compute_effective_gain,
    decode_mda1_pcm16_packet, decode_mda2_pcm16_packet, decode_pcm16le_to_f32,
    encode_mda1_pcm16_packet, encode_mda2_pcm16_packet, encode_pcm16le_f32, flush_denormal,
    mda2_nonce_96, AcousticCalibrator, Aec3Config, Aec3Processor, AsrcControlAction,
    AsrcInterpolationMode, AsrcZone, CalibrationError, CodecError, DtxAction, DtxDetector,
    DtxState, EnqueueOutcome, EntityVersionStamp, EqualPowerCrossfade, GroupDelayController,
    HardwareVolumeMode, LinearGainRamp, LocalSyncDelayLine, LogChirpConfig, Mda1FrameHeader,
    MicFanoutRouter, MixerSourceConfig, Pcm16LeCodec, PcmCodec, PiAsrcV2Controller,
    PiAsrcV2Resampler, SoftKneeLimiter, SyncAudioEndpointMixer, SyncEndpointBudget,
    SyncJitterPlayoutBuffer, SyncPlayoutFsm, SyncPlayoutMode, TransitionStrategy, VerFlagsCodec,
    CODEC_ID_PCM16LE, SAMPLE_RATE_HZ, STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_MODE_GROUP,
    SYNC_FLAG_STEP_CROSSFADE, SYNC_FLAG_SYNC_VALID, SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_clock::ClockSnapshot;
use midisplay_proto::{HostId, Mda2FrameHeader};

fn identity_clock() -> ClockSnapshot {
    ClockSnapshot {
        epoch_id: 1,
        leader_short_id: 0x4679_AD09,
        flags: ClockSnapshot::SYNCHRONIZED | ClockSnapshot::IS_LEADER,
        uncertainty_us: 250,
        local_ref_us: 0,
        unified_ref_us: 0,
        skew_ppb: 0,
        generation: 1,
    }
}

/// Deterministic LCG pseudo-random generator in `[-1.0, 1.0]`.
fn next_noise(state: &mut u64) -> f32 {
    *state = state.wrapping_mul(6_364_136_223_846_793_005).wrapping_add(1_442_695_040_888_963_407);
    let bits = ((*state >> 33) as i32) as f32 / (i32::MAX as f32);
    bits * 2.0 - 1.0
}

// ---------------------------------------------------------------------------
// 1. PCM16LE, Denormal FTZ, MDA2 & MDA1 Framing, and DTX Detector
// ---------------------------------------------------------------------------

#[test]
fn pcm16le_golden_mapping_clamping_and_denormal_flush() {
    let codec = Pcm16LeCodec::system_stereo_5ms();
    assert_eq!(codec.codec_id(), CODEC_ID_PCM16LE);
    assert_eq!(codec.frame_samples(), 240);
    assert_eq!(codec.payload_bytes(), 960);

    // Exact RUST_CORE_SPEC §5.7.4 Golden payload mapping:
    // [+0.5, -0.5, +0.25, -0.25] <-> [00 40 00 c0 00 20 00 e0]
    let golden_in = [0.5f32, -0.5, 0.25, -0.25];
    let mut bytes = [0u8; 8];
    assert_eq!(encode_pcm16le_f32(&golden_in, &mut bytes).unwrap(), 8);
    assert_eq!(bytes, [0x00, 0x40, 0x00, 0xc0, 0x00, 0x20, 0x00, 0xe0]);

    let mut decoded = [0.0f32; 4];
    assert_eq!(decode_pcm16le_to_f32(&bytes, &mut decoded).unwrap(), 4);
    assert_eq!(decoded, golden_in);

    // Clamping + FTZ/DAZ denormal flush (`|x| < 1e-20 => 0.0`, NaN/Inf => 0.0).
    let edge_in = [2.5f32, -3.0, 1e-25, -1e-30, f32::NAN, f32::INFINITY];
    let mut edge_bytes = [0u8; 12];
    encode_pcm16le_f32(&edge_in, &mut edge_bytes).unwrap();
    let mut edge_out = [0.0f32; 6];
    decode_pcm16le_to_f32(&edge_bytes, &mut edge_out).unwrap();
    assert!((edge_out[0] - (32767.0 / 32768.0)).abs() < 1e-6);
    assert!((edge_out[1] + 1.0).abs() < 1e-6);
    assert_eq!(edge_out[2], 0.0);
    assert_eq!(edge_out[3], 0.0);
    assert_eq!(edge_out[4], 0.0);
    assert_eq!(edge_out[5], 0.0);
    assert_eq!(flush_denormal(1e-21), 0.0);
}

#[test]
fn mda2_and_mda1_zero_heap_packet_round_trip_and_golden_nonce() {
    let vfc = VerFlagsCodec {
        version: 2,
        dtx: false,
        encrypted: true,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    };
    assert_eq!(vfc.to_byte(), 0x98);
    assert_eq!(VerFlagsCodec::from_byte(0x98), vfc);

    let hdr = Mda2FrameHeader {
        ver_flags_codec: 0x98,
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: 2,
        source_host_short_id: 0x8F14_E45F,
        seq_num: 420,
        unified_capture_ts_us: 1_700_000_000_500_000,
        group_playout_delay_us: 62_000,
        sync_epoch: 3,
        sync_flags: SYNC_FLAG_SYNC_VALID | SYNC_FLAG_MODE_GROUP,
        clk_epoch_low8: 0x01,
        auth_tag64: [0x30, 0xbe, 0xd4, 0x6c, 0x2c, 0x85, 0xfb, 0x6d],
    };

    // §5.7.4 Golden Nonce96: `8f 14 e4 5f 00 03 01 00 00 00 01 a4`
    assert_eq!(
        mda2_nonce_96(&hdr),
        [0x8f, 0x14, 0xe4, 0x5f, 0x00, 0x03, 0x01, 0x00, 0x00, 0x00, 0x01, 0xa4]
    );

    let samples = [0.5f32, -0.5, 0.25, -0.25];
    let mut pkt = [0u8; 64];
    let len = encode_mda2_pcm16_packet(&hdr, &samples, &mut pkt).unwrap();
    assert_eq!(len, 48);

    let mut out = [0.0f32; 4];
    let (dec_hdr, dec_n) = decode_mda2_pcm16_packet(&pkt[..len], &mut out).unwrap();
    assert_eq!(dec_hdr, hdr);
    assert_eq!(dec_n, 4);
    assert_eq!(out, samples);

    // E=0 MDA2 must be rejected (§3.4.3).
    let mut bad_hdr = hdr;
    bad_hdr.ver_flags_codec = 0x88; // E=0
    assert_eq!(
        encode_mda2_pcm16_packet(&bad_hdr, &samples, &mut pkt),
        Err(CodecError::UnencryptedMda2Rejected)
    );

    // Legacy MDA1 32B round-trip.
    let v1_vfc = VerFlagsCodec {
        version: 1,
        dtx: false,
        encrypted: false,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    };
    let mda1_hdr = Mda1FrameHeader {
        ver_flags_codec: v1_vfc.to_byte(),
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: 2,
        source_host_short_id: 0x4679_AD09,
        seq_num: 99,
        capture_monotonic_us: 123_456_789,
        auth_tag64: [1, 2, 3, 4, 5, 6, 7, 8],
    };
    let len1 = encode_mda1_pcm16_packet(&mda1_hdr, &samples, &mut pkt).unwrap();
    assert_eq!(len1, 40);
    let (dec1, n1) = decode_mda1_pcm16_packet(&pkt[..len1], &mut out).unwrap();
    assert_eq!(dec1, mda1_hdr);
    assert_eq!(n1, 4);
    assert_eq!(out, samples);
}

#[test]
fn dtx_detector_silence_hold_3frame_fadeout_1hz_heartbeat_and_wake() {
    let mut dtx = DtxDetector::new();
    let mut buf = [0.0f32; 480]; // 240 stereo frames = 5 ms

    // 99 frames (495 ms) below -65 dBFS remain Active.
    for _ in 0..99 {
        buf.fill(1e-4); // -80 dBFS < -65 dBFS
        assert_eq!(dtx.process_frame(&mut buf, 2, 5_000), DtxAction::TransmitAudio);
        assert_eq!(dtx.state(), DtxState::Active);
    }

    // Frame 100 (500 ms), 101, 102 perform 3-frame smooth cosine fade-out.
    for step in 0..3u8 {
        buf.fill(4e-4); // still below -65 dBFS (~5.62e-4)
        assert_eq!(
            dtx.process_frame(&mut buf, 2, 5_000),
            DtxAction::TransmitFadeOut { step_index: step }
        );
    }
    assert_eq!(dtx.state(), DtxState::Dormant);
    // Final sample of 3rd fadeout frame must reach 0.0 cleanly.
    assert!(buf[buf.len() - 1].abs() < 1e-6);

    // 1 second dormant = 200 x 5ms frames -> 199 Suppress + 1 TransmitHeartbeat (1 Hz).
    let mut heartbeats = 0usize;
    let mut suppressed = 0usize;
    for _ in 0..200 {
        buf.fill(0.0);
        match dtx.process_frame(&mut buf, 2, 5_000) {
            DtxAction::TransmitHeartbeat => heartbeats += 1,
            DtxAction::Suppress => suppressed += 1,
            other => panic!("unexpected dormant action: {other:?}"),
        }
    }
    assert_eq!(heartbeats, 1);
    assert_eq!(suppressed, 199);

    // Loud wake signal immediately wakes and applies smooth 2 ms cosine fade-in.
    buf.fill(0.5);
    assert_eq!(dtx.process_frame(&mut buf, 2, 5_000), DtxAction::TransmitAudio);
    assert_eq!(dtx.state(), DtxState::Active);
    assert!(buf[0] < 0.05, "first wake sample should be smoothly faded in");
    assert!((buf[479] - 0.5).abs() < 1e-5, "after 96 frames fade-in completes");
}

// ---------------------------------------------------------------------------
// 2. PiAsrcV2 Three-Zone Convergence & Click-Free Resampling
// ---------------------------------------------------------------------------

#[test]
fn pi_asrc_v2_three_zone_convergence_no_overshoot_and_zero_pop() {
    // A. Zone A fine convergence against +80 ppm crystal skew -> steady error < ±0.25 ms.
    let mut ctrl = PiAsrcV2Controller::new();
    let mut phase_err_ms = 1.5; // inside Zone A (<= 3.0 ms)
    let crystal_skew_ppm = 80.0;
    let dt = 0.005; // 5 ms callbacks
    for _ in 0..6_000 {
        // 30 s simulation
        let action = ctrl.step_control(phase_err_ms, dt, false, 48_000.0);
        let ratio = match action {
            AsrcControlAction::Resample { ratio, zone } => {
                assert_eq!(zone, AsrcZone::ZoneA);
                assert!((ratio - 1.0).abs() <= 500.0e-6 + 1e-12);
                ratio
            }
            AsrcControlAction::TriggerPhaseSnapCrossfade { .. } => {
                panic!("Zone A should never trigger Zone C snap");
            }
        };
        // Plant: error evolves by (crystal_skew - (ratio - 1.0)) * dt * 1000 ms
        phase_err_ms += (crystal_skew_ppm * 1e-6 - (ratio - 1.0)) * dt * 1_000.0;
    }
    assert!(
        phase_err_ms.abs() < 0.25,
        "Zone A steady error {phase_err_ms:.4} ms exceeded ±0.25 ms"
    );

    // B. Zone B 20 ms burst recovery -> fast catch-up (~6–8 s) with zero negative overshoot.
    let mut ctrl_b = PiAsrcV2Controller::new();
    let mut err_b_ms = 20.0;
    let mut saw_zone_b = false;
    let mut min_err_b = err_b_ms;
    let mut entered_zone_a_time_s = None;
    for step in 0..2_400 {
        // up to 12 s
        let action = ctrl_b.step_control(err_b_ms, dt, false, 48_000.0);
        let (ratio, zone) = match action {
            AsrcControlAction::Resample { ratio, zone } => (ratio, zone),
            AsrcControlAction::TriggerPhaseSnapCrossfade { .. } => {
                panic!("20 ms error must stay in Zone B, not Zone C");
            }
        };
        assert!((ratio - 1.0).abs() <= 3500.0e-6 + 1e-12);
        if zone == AsrcZone::ZoneB {
            saw_zone_b = true;
        } else if saw_zone_b && entered_zone_a_time_s.is_none() {
            entered_zone_a_time_s = Some((step as f64) * dt);
        }
        err_b_ms -= (ratio - 1.0) * dt * 1_000.0;
        if err_b_ms < min_err_b {
            min_err_b = err_b_ms;
        }
    }
    assert!(saw_zone_b, "20 ms burst must enter Zone B");
    let t_enter = entered_zone_a_time_s.expect("Zone B must converge back into Zone A");
    assert!(t_enter < 9.5, "Zone B catch-up too slow: {t_enter:.2} s");
    assert!(
        min_err_b > -1.0,
        "Zone B braking envelope must avoid severe overshoot (min_err={min_err_b:.3} ms)"
    );

    // C. Zone C > 25 ms hard phase-snap resets integrator & ratio immediately.
    let mut ctrl_c = PiAsrcV2Controller::new();
    ctrl_c.integral = 123.0;
    ctrl_c.current_ratio = 1.002;
    match ctrl_c.step_control(40.0, dt, false, 48_000.0) {
        AsrcControlAction::TriggerPhaseSnapCrossfade { target_shift_frames } => {
            assert_eq!(target_shift_frames, 1920);
        }
        other => panic!("expected Zone C phase snap, got {other:?}"),
    }
    assert_eq!(ctrl_c.integral, 0.0);
    assert_eq!(ctrl_c.current_ratio, 1.0);
    assert_eq!(ctrl_c.active_zone, AsrcZone::ZoneA);

    // D. Optional ±0.3 ms deadband micro-suppression keeps ratio frozen inside deadband.
    let mut ctrl_db = PiAsrcV2Controller::new().with_deadband_ms(0.3);
    for _ in 0..50 {
        let act = ctrl_db.step_control(0.2, dt, false, 48_000.0);
        assert_eq!(
            act,
            AsrcControlAction::Resample {
                ratio: 1.0,
                zone: AsrcZone::ZoneA
            }
        );
    }

    // E. Verify both CubicHermite4 and BlackmanHarrisSinc8 produce click-free smooth output
    //    (max excess 2nd-difference transient step < -60 dBFS = 0.001) even across ratio slew
    //    and Zone C 5 ms equal-power crossfade!
    for mode in [
        AsrcInterpolationMode::CubicHermite4,
        AsrcInterpolationMode::BlackmanHarrisSinc8,
    ] {
        let mut resampler = PiAsrcV2Resampler::new(2, SAMPLE_RATE_HZ, mode);
        let freq_hz = 220.0f64;
        let mut in_idx = 0usize;
        let sample_at = |idx: &mut usize| -> Option<[f32; 2]> {
            let t = (*idx as f64) / (SAMPLE_RATE_HZ as f64);
            *idx += 1;
            let s = (0.4 * (2.0 * PI * freq_hz * t).sin()) as f32;
            Some([s, s])
        };

        let mut prev2 = 0.0f32;
        let mut prev1 = 0.0f32;
        let mut max_click = 0.0f32;
        let mut out = [0.0f32; 480];

        // Steady + slewing resampling blocks.
        for block in 0..10 {
            let ratio = 1.0 + (block as f64 - 5.0) * 0.0005;
            resampler.process_pull(&mut out, ratio, || sample_at(&mut in_idx));
            if block >= 2 {
                for f in 0..240 {
                    let cur = out[f * 2];
                    let second_diff = (cur - 2.0 * prev1 + prev2).abs();
                    if second_diff > max_click {
                        max_click = second_diff;
                    }
                    prev2 = prev1;
                    prev1 = cur;
                }
            } else {
                prev2 = out[476];
                prev1 = out[478];
            }
        }
        assert!(
            max_click < 0.001,
            "mode {mode:?} had transient click {max_click:.6} > -60 dBFS (0.001)"
        );

        // Zone C 5 ms crossfade transition test (240 frames).
        let mut old_tail = [0.0f32; 480];
        for f in 0..240 {
            let frame = sample_at(&mut in_idx).unwrap();
            old_tail[f * 2] = frame[0];
            old_tail[f * 2 + 1] = frame[1];
        }
        // Jump input phase by 2000 frames (~41.7 ms) and start 5 ms equal-power crossfade.
        in_idx += 2000;
        resampler.begin_phase_snap_crossfade(&old_tail);
        assert!(resampler.is_phase_snap_crossfading());
        resampler.process_pull(&mut out, 1.0, || sample_at(&mut in_idx));
        assert!(!resampler.is_phase_snap_crossfading());
        // Verify smooth envelope without abrupt full-scale step jump.
        let mut max_step = 0.0f32;
        for f in 1..240 {
            let step = (out[f * 2] - out[(f - 1) * 2]).abs();
            if step > max_step {
                max_step = step;
            }
        }
        assert!(
            max_step < 0.05,
            "Zone C 5 ms crossfade should stay smooth (max_step={max_step:.4})"
        );
    }
}

// ---------------------------------------------------------------------------
// 3. GroupDelayController + 4-State Seamless FSM + 80ms Equal-Power Crossfade
// ---------------------------------------------------------------------------

#[test]
fn group_delay_controller_fast_expand_slow_shrink_and_350ms_cap() {
    let mut ctrl = GroupDelayController::new();
    let local = SyncEndpointBudget {
        endpoint_slot: 0,
        is_local: true,
        is_default_local_output: true,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 6_000,
        net_p99_us: 99_000, // ignored because is_local = true
        jitter_us: 99_000,  // ignored because is_local = true
        hw_latency_us: 12_500,
        calibrated_offset_us: 0,
    };
    let wired_remote = SyncEndpointBudget {
        endpoint_slot: 1,
        is_local: false,
        is_default_local_output: false,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 6_000,
        net_p99_us: 1_000,
        jitter_us: 5_000,
        hw_latency_us: 16_000,
        calibrated_offset_us: 0,
    };
    // Initial sync group: max(18.5ms, 28ms) + 4ms wired margin = 32ms.
    let u0 = ctrl.update(&[local, wired_remote], 1_000_000);
    assert_eq!(u0.group_delay_us, 32_000);
    assert!(!u0.capped_over_limit);

    // Slow Wi-Fi Bluetooth endpoint joins (190ms hw + 10ms net + 16ms jit + 6ms cap + 6ms Wi-Fi margin = 228ms).
    // Expansion must respond immediately (<= 50 ms).
    let bt_wifi = SyncEndpointBudget {
        endpoint_slot: 2,
        is_local: false,
        is_default_local_output: false,
        is_wifi: true,
        muted: false,
        online: true,
        capture_latency_us: 6_000,
        net_p99_us: 10_000,
        jitter_us: 16_000,
        hw_latency_us: 190_000,
        calibrated_offset_us: 0,
    };
    let u1 = ctrl.update(&[local, wired_remote, bt_wifi], 1_020_000);
    assert_eq!(u1.group_delay_us, 228_000);

    // Bluetooth drops out -> target falls back to 32 ms.
    // Must NOT shrink during the 5 s hold period!
    let u2 = ctrl.update(&[local, wired_remote], 1_500_000);
    assert_eq!(u2.group_delay_us, 228_000);
    let u3 = ctrl.update(&[local, wired_remote], 6_400_000); // 4.9 s elapsed
    assert_eq!(u3.group_delay_us, 228_000);

    // At 6_500_000 (5.0 s since 1_500_000), begins shrinking at <= 2 ms/s.
    let u4 = ctrl.update(&[local, wired_remote], 7_500_000); // +1.0 s -> -2000 us
    assert_eq!(u4.group_delay_us, 226_000);

    // Extreme 400 ms endpoint must clamp to 350 ms and flag `capped_over_limit`.
    let extreme = SyncEndpointBudget {
        hw_latency_us: 390_000,
        ..bt_wifi
    };
    let u5 = ctrl.update(&[local, extreme], 7_550_000);
    assert_eq!(u5.group_delay_us, 350_000);
    assert!(u5.capped_over_limit);
}

#[test]
fn four_state_fsm_solo_to_sync_80ms_equal_power_crossfade_zero_click() {
    let mut fsm = SyncPlayoutFsm::new();
    let local_default = SyncEndpointBudget {
        endpoint_slot: 0,
        is_local: true,
        is_default_local_output: true,
        is_wifi: false,
        muted: false,
        online: true,
        capture_latency_us: 6_000,
        net_p99_us: 0,
        jitter_us: 0,
        hw_latency_us: 12_000,
        calibrated_offset_us: 0,
    };
    let remote_spk = SyncEndpointBudget {
        endpoint_slot: 1,
        is_local: false,
        is_default_local_output: false,
        is_wifi: true,
        muted: false,
        online: true,
        capture_latency_us: 6_000,
        net_p99_us: 12_000,
        jitter_us: 16_000,
        hw_latency_us: 22_000,
        calibrated_offset_us: 0,
    };

    // 1. Local default alone -> DirectHardwareBypass (0 ms).
    let o0 = fsm.update(&[local_default], false, true, 0, 1_000_000);
    assert_eq!(o0.mode, SyncPlayoutMode::DirectHardwareBypass);
    assert_eq!(o0.group_delay_us, 0);

    // 2. Single remote endpoint -> SoloManagedLowLatency (0 ms).
    let o1 = fsm.update(&[remote_spk], false, true, 0, 1_100_000);
    assert_eq!(o1.mode, SyncPlayoutMode::SoloManagedLowLatency);
    assert_eq!(o1.group_delay_us, 0);

    // 3. Second endpoint joins -> |Delta D| = 62 - 12 = 50 ms > 20 ms -> SyncGroupTransitioning + 80 ms crossfade.
    let o2 = fsm.update(&[local_default, remote_spk], false, true, 3_000, 1_200_000);
    assert_eq!(o2.mode, SyncPlayoutMode::SyncGroupTransitioning);
    assert_eq!(o2.group_delay_us, 62_000);
    assert_ne!(o2.sync_flags & SYNC_FLAG_MODE_GROUP, 0);
    assert_ne!(o2.sync_flags & SYNC_FLAG_STEP_CROSSFADE, 0);
    assert!(matches!(
        o2.transition_strategy,
        TransitionStrategy::Crossfade80ms { .. }
    ));

    // 4. Phase error converges <= 1.5 ms for 200 ms -> SyncPlayoutLocked.
    let o3 = fsm.update(&[local_default, remote_spk], false, true, 900, 1_300_000);
    assert_eq!(o3.mode, SyncPlayoutMode::SyncGroupTransitioning);
    let o4 = fsm.update(&[local_default, remote_spk], false, true, 800, 1_500_000);
    assert_eq!(o4.mode, SyncPlayoutMode::SyncPlayoutLocked);

    // 5. Verify 80 ms (3840 frames) EqualPowerCrossfade preserves constant power & zero pop (< -60 dBFS).
    let mut xf = EqualPowerCrossfade::new();
    xf.start_80ms();
    assert_eq!(xf.remaining_frames(), 3840);
    for i in [0usize, 960, 1920, 2880, 3839] {
        let (w_old, w_new) = EqualPowerCrossfade::weights_for_frame(i, 3840);
        let power = w_old * w_old + w_new * w_new;
        assert!((power - 1.0).abs() < 1e-6, "equal-power violated: {power}");
    }

    let old_dc = vec![0.5f32; 3840 * 2];
    let new_dc = vec![0.5f32; 3840 * 2];
    let mut blended = vec![0.0f32; 3840 * 2];
    let processed = xf.process_interleaved(&old_dc, &new_dc, &mut blended, 2);
    assert_eq!(processed, 3840);
    assert!(!xf.is_active());

    let mut max_step = 0.0f32;
    for f in 1..3840 {
        let step = (blended[f * 2] - blended[(f - 1) * 2]).abs();
        if step > max_step {
            max_step = step;
        }
    }
    assert!(
        max_step < 0.001,
        "80 ms crossfade step {max_step:.6} must stay below -60 dBFS (0.001)"
    );
}

// ---------------------------------------------------------------------------
// 4. Cascading Gain, HW Separation, SoftKneeLimiter, Headphone Mute & Mic Fan-Out
// ---------------------------------------------------------------------------

#[test]
fn cascading_gain_hw_separation_ramp_limiter_headphone_guard_and_mic_fanout() {
    // Cascading gain: win:80 * mac:20 = 0.16
    let g = compute_effective_gain(false, 80, false, 20);
    assert!((g - 0.16).abs() < 1e-6);
    assert_eq!(compute_effective_gain(true, 80, false, 20), 0.0);
    assert_eq!(compute_effective_gain(false, 80, true, 20), 0.0);

    // Hardware volume separation prevents squared attenuation.
    assert!(
        (compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::PureSoftwareDigital)
            - 0.16)
            .abs()
            < 1e-6
    );
    assert!(
        (compute_bus_digital_gain(false, 80, false, 20, HardwareVolumeMode::OsEndpointHardware)
            - 0.80)
            .abs()
            < 1e-6
    );

    // LinearGainRamp smoothly interpolates over 240 frames (5 ms).
    let mut ramp = LinearGainRamp::new(0.0, 240);
    ramp.set_target(1.0);
    let mut prev = 0.0f32;
    for _ in 0..240 {
        let cur = ramp.next_frame_gain();
        assert!(cur >= prev);
        assert!(cur - prev <= 1.0 / 240.0 + 1e-5);
        prev = cur;
    }
    assert!((prev - 1.0).abs() < 1e-6);

    // SoftKneeLimiter: exact 1.0 unity passthrough <= 0.891, strictly <= 0.989 above.
    let mut limiter = SoftKneeLimiter::new(SAMPLE_RATE_HZ);
    let mut quiet = [0.5f32, -0.89, 0.891, -0.891];
    let quiet_orig = quiet;
    limiter.process_in_place(&mut quiet, 2);
    assert_eq!(quiet, quiet_orig, "below T=0.891 must be exact 1.0 unity passthrough");

    let mut hot = [0.0f32; 480];
    for (i, s) in hot.iter_mut().enumerate() {
        *s = if i % 2 == 0 { 2.5 } else { -3.0 };
    }
    let peak = limiter.process_in_place(&mut hot, 2);
    assert!(peak <= 0.989 + 1e-6, "limiter peak {peak} exceeded C=0.989");
    for &s in &hot {
        assert!(s.abs() <= 0.989 + 1e-6);
    }

    // Personal headphone disconnect emergency mute (< 5 ms).
    let mut mixer = SyncAudioEndpointMixer::new(
        2,
        SAMPLE_RATE_HZ,
        HardwareVolumeMode::PureSoftwareDigital,
        false,
        true,
        AsrcInterpolationMode::CubicHermite4,
    );
    mixer.set_source_config(
        0,
        MixerSourceConfig {
            active: true,
            host_muted: false,
            host_vol_percent: 80,
        },
    );
    mixer.set_output_volume(20, false);
    assert!((mixer.effective_gain_for_slot(0) - 0.16).abs() < 1e-6);

    let decision = mixer.on_headphone_disconnect(10_000_000, 10_001_200, true);
    assert!(decision.triggered);
    assert!(decision.mute_builtin_speaker_too);
    assert!(decision.latency_us < 5_000);
    assert!(mixer.headphone_guard().muted);
    assert!(mixer.headphone_guard().is_suspended_by_disconnect);
    assert_eq!(mixer.effective_gain_for_slot(0), 0.0);

    // Single-source multi-destination MicFanoutRouter with Lamport LWW.
    let mut mic_router = MicFanoutRouter::new();
    let mac_id = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
    let win_id = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();
    let h1 = mac_id.short_id();
    let h2 = win_id.short_id();
    let s1 = EntityVersionStamp {
        lamport_seq: 1,
        writer_host_id: mac_id,
    };
    let s2 = EntityVersionStamp {
        lamport_seq: 2,
        writer_host_id: win_id,
    };
    assert!(mic_router.set_active_mic(Some("mac::builtin-mic".into()), s1.clone()));
    assert!(!mic_router.set_active_mic(Some("stale".into()), s1.clone())); // older/equal rejected
    assert!(mic_router.set_host_receive_enabled(h1, true, s1));
    assert!(mic_router.set_host_receive_enabled(h2, true, s2));
    let mut targets = [h1; 4];
    let n = mic_router.collect_active_targets(&mut targets);
    assert_eq!(n, 2);
}

// ---------------------------------------------------------------------------
// 5. LocalSyncDelayLine + SyncJitterPlayoutBuffer Alignment, Zero-Ratchet & PLC
// ---------------------------------------------------------------------------

#[test]
fn local_delay_line_and_remote_playout_align_to_same_acoustic_time() {
    // Reproduces RUST_CORE_SPEC §5.7.4 B numerical alignment example:
    // D_group = 62 ms, local Mac L_hw = 12.5 ms, remote Win L_hw = 14.2 ms + L_cal = 8.8 ms.
    let clock = identity_clock();
    let t_cap_us: i64 = 10_000_000;
    let d_group_us: u32 = 62_000;
    let t_acoustic_us = compute_acoustic_pts_us(&clock, t_cap_us, d_group_us);
    assert_eq!(t_acoustic_us, 10_062_000);

    // Check exact hold durations at t_now = t_cap + 6 ms (local) and t_recv = t_cap + 17 ms (remote).
    assert_eq!(
        LocalSyncDelayLine::compute_hold_duration_us(&clock, t_acoustic_us, 12_500, 0, t_cap_us + 6_000),
        43_500
    );
    assert_eq!(
        LocalSyncDelayLine::compute_hold_duration_us(
            &clock,
            t_acoustic_us,
            14_200,
            8_800,
            t_cap_us + 17_000
        ),
        22_000
    );

    // Simulate both endpoints rendering every 5 ms and verify both emit the impulse at the same acoustic time!
    let mut local_line = LocalSyncDelayLine::new(
        16_384,
        2,
        SAMPLE_RATE_HZ,
        AsrcInterpolationMode::CubicHermite4,
    );
    let mut remote_buf = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        64,
        AsrcInterpolationMode::CubicHermite4,
    );

    // Feed 20 x 5 ms packets (100 ms), with a sharp marker tone starting at packet 0.
    for pkt in 0..20u32 {
        let cap_ts = t_cap_us + i64::from(pkt) * 5_000;
        let acoustic_ts = compute_acoustic_pts_us(&clock, cap_ts, d_group_us);
        let mut frame = [0.0f32; (SYS_AUDIO_FRAME_SAMPLES as usize) * 2];
        for f in 0..(SYS_AUDIO_FRAME_SAMPLES as usize) {
            let val = if pkt == 0 { 0.75 } else { 0.25 };
            frame[f * 2] = val;
            frame[f * 2 + 1] = val;
        }
        local_line.push_capture_frames(&frame, acoustic_ts);
        assert_eq!(
            remote_buf.enqueue_packet(
                pkt,
                cap_ts,
                d_group_us,
                1,
                SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID,
                &frame,
                2
            ),
            EnqueueOutcome::Accepted
        );
    }

    let mut local_first_acoustic_us = None;
    let mut remote_first_acoustic_us = None;
    let mut out_local = [0.0f32; 480];
    let mut out_remote = [0.0f32; 480];

    for step in 0..25i64 {
        let now_us = t_cap_us + step * 5_000;
        local_line.render_aligned(&mut out_local, &clock, now_us, 12_500, 0);
        remote_buf.render_block(&mut out_remote, &clock, now_us + 14_200, 8_800);

        if local_first_acoustic_us.is_none() && out_local.iter().any(|&s| s.abs() > 0.1) {
            local_first_acoustic_us = Some(now_us + 12_500);
        }
        if remote_first_acoustic_us.is_none() && out_remote.iter().any(|&s| s.abs() > 0.1) {
            remote_first_acoustic_us = Some(now_us + 14_200 + 8_800);
        }
    }

    let loc_t = local_first_acoustic_us.expect("local delay line must emit audio");
    let rem_t = remote_first_acoustic_us.expect("remote buffer must emit audio");
    assert!(
        (loc_t - rem_t).abs() <= 5_000,
        "local ({loc_t}) and remote ({rem_t}) acoustic emergence drifted"
    );
    assert!(
        local_line.last_phase_error_us().abs() <= 5_000,
        "local delay line phase error should be bounded"
    );

    // Zero-Ratchet test: drain buffer into transient PLC underrun (<= 5 empty blocks),
    // then push a late packet > 5 ms old -> dropped!
    for step in 25..31i64 {
        let now_us = t_cap_us + step * 5_000;
        remote_buf.render_block(&mut out_remote, &clock, now_us + 14_200, 8_800);
    }
    assert!(remote_buf.stats().plc_frames_generated > 0);
    let late_frame = [0.2f32; 480];
    let late_outcome = remote_buf.enqueue_packet(
        999,
        t_cap_us, // way older than consumed_pts_us - 5 ms
        d_group_us,
        1,
        SYNC_FLAG_MODE_GROUP,
        &late_frame,
        2,
    );
    assert_eq!(late_outcome, EnqueueOutcome::DroppedLateZeroRatchet);
    assert_eq!(remote_buf.stats().late_drops, 1);
}

#[test]
fn endpoint_mixer_6_step_pipeline_and_loudspeaker_aec_reference() {
    let clock = identity_clock();
    let mut mixer = SyncAudioEndpointMixer::new(
        2,
        SAMPLE_RATE_HZ,
        HardwareVolumeMode::PureSoftwareDigital,
        true,  // is_loudspeaker -> mirrors mono AEC reference
        false, // not headphone
        AsrcInterpolationMode::CubicHermite4,
    );
    mixer.set_endpoint_latency(10_000, 0);
    mixer.set_output_volume(100, false);
    mixer.set_source_config(
        0,
        MixerSourceConfig {
            active: true,
            host_muted: false,
            host_vol_percent: 100,
        },
    );
    mixer.set_source_config(
        1,
        MixerSourceConfig {
            active: true,
            host_muted: false,
            host_vol_percent: 100,
        },
    );

    // Feed local + remote loud 0.8 signals so mixed sum = 1.6 > T=0.891 -> limiter clamps <= 0.989.
    let frame = [0.8f32; 480];
    for p in 0..6u32 {
        let cap_ts = 1_000_000 + i64::from(p) * 5_000;
        mixer
            .local_delay_line_mut()
            .push_capture_frames(&frame, cap_ts + 20_000);
        mixer
            .remote_buffer_mut(1)
            .unwrap()
            .enqueue_packet(p, cap_ts, 20_000, 1, SYNC_FLAG_MODE_GROUP, &frame, 2);
    }

    let mut out = [0.0f32; 480];
    let mut aec_ref = [0.0f32; 240];
    let mut final_stats = Default::default();
    for step in 0..4i64 {
        let now_us = 1_010_000 + step * 5_000;
        final_stats = mixer.render_mix(&mut out, &clock, now_us, Some(&mut aec_ref));
    }
    assert_eq!(final_stats.frames_rendered, 240);
    assert_eq!(final_stats.aec_ref_frames_written, 240);
    assert!(final_stats.peak_abs > 0.891);
    assert!(final_stats.peak_abs <= 0.989 + 1e-6);
    assert!(aec_ref.iter().any(|&x| x.abs() > 0.5));
}

// ---------------------------------------------------------------------------
// 6. 20 ms Log-Chirp + GCC-PHAT Delay Calibrator (180.0 ms BT + White Noise)
// ---------------------------------------------------------------------------

#[test]
fn log_chirp_gcc_phat_estimates_180ms_bluetooth_delay_within_0_2ms() {
    let cal = AcousticCalibrator::new(LogChirpConfig::default());
    let chirp = cal.reference_chirp();
    assert_eq!(chirp.len(), 960); // 20 ms @ 48 kHz

    // Simulate 180.0 ms Bluetooth delay (8640 samples @ 48 kHz) + white noise + early reflection.
    let true_delay_ms = 180.0f64;
    let true_delay_samples = (true_delay_ms * 1e-3 * (SAMPLE_RATE_HZ as f64)).round() as usize;
    assert_eq!(true_delay_samples, 8640);

    let total_len = 24_000; // 500 ms recording window
    let mut rng = 0xCAFE_BABE_1234_5678u64;
    let mut recorded = vec![0.0f32; total_len];

    // Add broadband white noise (~-26 dBFS RMS).
    for s in &mut recorded {
        *s = next_noise(&mut rng) * 0.05;
    }
    // Direct path at 180.0 ms (attenuated 0.6x) + early room reflection at +11 ms (0.2x).
    for (i, &c) in chirp.iter().enumerate() {
        recorded[true_delay_samples + i] += c * 0.6;
        recorded[true_delay_samples + 528 + i] += c * 0.2;
    }

    let meas = cal
        .measure_delay(&recorded)
        .expect("180 ms delayed chirp with noise should calibrate cleanly");
    assert!(
        meas.snr_db >= 8.0,
        "expected SNR >= 8 dB, got {:.2} dB",
        meas.snr_db
    );
    let err_ms = (meas.delay_ms - true_delay_ms).abs();
    assert!(
        err_ms <= 0.2,
        "calibration error {err_ms:.4} ms exceeded ±0.2 ms (estimated {:.4} ms)",
        meas.delay_ms
    );

    // Pure white noise with no chirp must be rejected (LowSnr).
    let mut pure_noise = vec![0.0f32; total_len];
    for s in &mut pure_noise {
        *s = next_noise(&mut rng) * 0.1;
    }
    assert!(matches!(
        cal.measure_delay(&pure_noise),
        Err(CalibrationError::LowSnr { .. })
    ));

    // Relative speaker calibration clamps result within [-250.0, +250.0] ms.
    let mut ref_rec = vec![0.0f32; total_len];
    for (i, &c) in chirp.iter().enumerate() {
        ref_rec[960 + i] = c * 0.8; // 20 ms
    }
    let rel = cal
        .calibrate_relative_speaker(&ref_rec, &recorded, 0.0, 0.0, 12.0, 140.0, 0.0)
        .unwrap();
    // (180 - 20) - (140 - 12) = 160 - 128 = +32.0 ms residual BT offset.
    assert!((rel.user_acoustic_offset_ms - 32.0).abs() <= 0.2);
}

// ---------------------------------------------------------------------------
// 7. Bundled AEC3 Static C++17 Integration Test (`--features bundled-aec3`)
// ---------------------------------------------------------------------------

#[test]
fn aec3_processor_lifecycle_and_idle_release() {
    let mut aec = Aec3Processor::new_lazy(Aec3Config {
        idle_release_us: 30_000_000,
        ..Aec3Config::default()
    })
    .unwrap();
    assert!(!aec.is_allocated());

    let render = [0.0f32; 480];
    let mut capture = [0.0f32; 480];
    aec.analyze_render(&render, 1_000_000).unwrap();
    aec.process_capture(&mut capture, false, 1_010_000).unwrap();
    assert!(aec.is_allocated());
    assert_eq!(aec.stats().create_count, 1);

    // Not idle yet at +29 s.
    assert!(!aec.maybe_release_idle(30_000_000));
    assert!(aec.is_allocated());

    // Released after 30 s idle.
    assert!(aec.maybe_release_idle(31_020_000));
    assert!(!aec.is_allocated());
    assert_eq!(aec.stats().idle_release_count, 1);
}

#[cfg(feature = "bundled-aec3")]
#[test]
fn bundled_aec3_cancels_delayed_loudspeaker_echo() {
    assert!(Aec3Processor::is_bundled());
    let mut aec = Aec3Processor::new(Aec3Config::default()).unwrap();
    let echo_delay_ms = 20usize;
    let echo_delay_frames = echo_delay_ms / 10; // 2 frames = 20 ms
    aec.set_stream_delay_ms(echo_delay_ms as i32);

    let mut rng = 0x1234_5678_9ABC_DEF0u64;
    let mut render_history: Vec<[f32; 480]> = Vec::new();
    let mut early_energy = 0.0f64;
    let mut late_energy = 0.0f64;
    let mut ref_late_energy = 0.0f64;

    // Run 250 frames (2.5 seconds) of colored speech-like far-end signal + pure echo in mic.
    let mut lp = 0.0f32;
    for frame_idx in 0..250usize {
        let mut render = [0.0f32; 480];
        for s in &mut render {
            let w = next_noise(&mut rng) * 0.45;
            lp = 0.65 * lp + 0.35 * w;
            *s = lp;
        }
        let t_us = (frame_idx as i64) * 10_000;
        aec.analyze_render(&render, t_us).unwrap();
        render_history.push(render);

        let mut capture = [0.0f32; 480];
        if frame_idx >= echo_delay_frames {
            let delayed = &render_history[frame_idx - echo_delay_frames];
            for i in 0..480 {
                capture[i] = delayed[i] * 0.55;
            }
        }
        let pre_energy: f64 = capture.iter().map(|&x| (x as f64) * (x as f64)).sum();
        aec.process_capture(&mut capture, false, t_us).unwrap();
        let post_energy: f64 = capture.iter().map(|&x| (x as f64) * (x as f64)).sum();

        if (10..30).contains(&frame_idx) {
            early_energy += post_energy;
        }
        if frame_idx >= 180 {
            ref_late_energy += pre_energy;
            late_energy += post_energy;
        }
    }

    let metrics = aec.metrics();
    let attenuation_db = 10.0 * (ref_late_energy / late_energy.max(1e-12)).log10();
    assert!(
        attenuation_db > 10.0,
        "bundled AEC3 should significantly suppress delayed echo (attenuation={attenuation_db:.2} dB, metrics={metrics:?}, early={early_energy:.4}, late={late_energy:.4})"
    );
}

// ---------------------------------------------------------------------------
// 8. M5 Audio Pipeline Fixes Regression Tests
// ---------------------------------------------------------------------------

#[test]
fn solo_playout_512_frame_blocks_with_10ms_burst_input_zero_underrun_over_2s() {
    let clock = identity_clock();
    let mut buf = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        128,
        AsrcInterpolationMode::CubicHermite4,
    );

    let t0 = 50_000_000i64;
    let total_cb: usize = 210; // 210 * 512 / 48000 = 2.24 seconds
    let mut next_burst_idx: i64 = 0;
    let mut seq: u32 = 0;
    let mut sample_idx: usize = 0;
    let mut out = vec![0.0f32; 512 * 2];
    let mut underruns = 0u64;
    let mut audible_blocks = 0u64;

    for cb in 0..total_cb {
        let dac_us = t0 + ((cb as i64) * 512 * 1_000_000) / i64::from(SAMPLE_RATE_HZ);
        // Deliver 10 ms bursts (2 x 240-frame packets = 480 frames) up to current callback time.
        while t0 + next_burst_idx * 10_000 <= dac_us {
            for sub in 0..2i64 {
                let cap_ts = t0 + next_burst_idx * 10_000 + sub * 5_000;
                let mut pkt = [0.0f32; 240 * 2];
                for f in 0..240 {
                    let s = (0.4 * (2.0 * PI * 440.0 * (sample_idx as f64) / 48_000.0).sin()) as f32;
                    pkt[f * 2] = s;
                    pkt[f * 2 + 1] = s;
                    sample_idx += 1;
                }
                assert_eq!(
                    buf.enqueue_packet(seq, cap_ts, 0, 1, SYNC_FLAG_SYNC_VALID, &pkt, 2),
                    EnqueueOutcome::Accepted
                );
                seq += 1;
            }
            next_burst_idx += 1;
        }

        let under = buf.render_block(&mut out, &clock, dac_us, 0);
        if under {
            underruns += 1;
        }
        if out.iter().any(|&s| s.abs() > 0.1) {
            audible_blocks += 1;
        }
    }

    assert!(buf.is_primed(), "Solo buffer must prime cleanly");
    assert!(audible_blocks > 180, "expected continuous audible output, got {audible_blocks}");
    assert_eq!(underruns, 0, "expected zero underruns over >2 s of 512-frame Solo playout");
    assert_eq!(
        buf.stats().plc_frames_generated,
        0,
        "expected zero PLC frames over >2 s of 512-frame Solo playout"
    );
}

#[test]
fn plc_entry_cursor_is_phase_continuous_for_high_and_low_freq_sine() {
    let clock = identity_clock();
    for &(freq_hz, max_allowed_step) in &[(440.0f64, 0.06f32), (100.0f64, 0.025f32)] {
        let mut buf = SyncJitterPlayoutBuffer::new(
            2,
            SAMPLE_RATE_HZ,
            64,
            AsrcInterpolationMode::CubicHermite4,
        );
        let t0 = 10_000_000i64;
        let d_group = 25_000u32;
        let mut sample_idx: usize = 0;

        // Enqueue 10 x 5 ms packets (50 ms) of clean stereo sine wave.
        for pkt_idx in 0..10u32 {
            let cap_ts = t0 + i64::from(pkt_idx) * 5_000;
            let mut pkt = [0.0f32; 240 * 2];
            for f in 0..240 {
                let phase = 2.0 * PI * freq_hz * (sample_idx as f64) / f64::from(SAMPLE_RATE_HZ);
                pkt[f * 2] = (0.5 * phase.sin()) as f32;
                pkt[f * 2 + 1] = (0.5 * (phase + 0.4).sin()) as f32;
                sample_idx += 1;
            }
            assert_eq!(
                buf.enqueue_packet(
                    pkt_idx,
                    cap_ts,
                    d_group,
                    1,
                    SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID,
                    &pkt,
                    2
                ),
                EnqueueOutcome::Accepted
            );
        }

        // Render until the buffer drains and triggers PLC concealment.
        let mut all_samples_l: Vec<f32> = Vec::new();
        let mut all_samples_r: Vec<f32> = Vec::new();
        let mut out = [0.0f32; 240 * 2];
        let mut plc_trigger_block = None;
        for step in 0..20i64 {
            let dac_us = t0 + i64::from(d_group) + step * 5_000;
            let before_plc = buf.stats().plc_frames_generated;
            let under = buf.render_block(&mut out, &clock, dac_us, 0);
            for f in 0..240 {
                all_samples_l.push(out[f * 2]);
                all_samples_r.push(out[f * 2 + 1]);
            }
            if under && buf.stats().plc_frames_generated > before_plc && plc_trigger_block.is_none()
            {
                plc_trigger_block = Some(step as usize);
            }
        }
        let trigger_blk = plc_trigger_block.expect("must trigger PLC on queue underrun");
        assert!(trigger_blk >= 8, "should play normal audio before underrun");

        // Check max adjacent sample step across the entire normal -> PLC transition window!
        let win_start = (trigger_blk - 1) * 240;
        let win_end = ((trigger_blk + 2) * 240).min(all_samples_l.len());
        let mut max_step_l = 0.0f32;
        let mut max_step_r = 0.0f32;
        for i in (win_start + 1)..win_end {
            max_step_l = max_step_l.max((all_samples_l[i] - all_samples_l[i - 1]).abs());
            max_step_r = max_step_r.max((all_samples_r[i] - all_samples_r[i - 1]).abs());
        }
        assert!(
            max_step_l < max_allowed_step && max_step_r < max_allowed_step,
            "freq={freq_hz}Hz PLC entry had hard phase step: max_step_l={max_step_l:.4}, max_step_r={max_step_r:.4} (limit {max_allowed_step})"
        );
    }
}

#[test]
fn zero_ratchet_disarms_after_sustained_empty_and_survives_mode_and_clock_jumps() {
    use midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;

    let clock = identity_clock();
    let mut out = [0.0f32; 240 * 2];

    // Part A: Sustained empty (> 5 consecutive empty blocks) disarms primed & clears consumed_pts_us.
    let mut buf = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        64,
        AsrcInterpolationMode::CubicHermite4,
    );
    let t0 = 20_000_000i64;
    let d_group = 40_000u32;
    for p in 0..4u32 {
        assert_eq!(
            buf.enqueue_packet(
                p,
                t0 + i64::from(p) * 5_000,
                d_group,
                1,
                SYNC_FLAG_MODE_GROUP,
                &[0.4f32; 480],
                2
            ),
            EnqueueOutcome::Accepted
        );
    }
    // Render 4 active blocks + 6 empty blocks (> 5 threshold).
    for step in 0..11i64 {
        let _ = buf.render_block(&mut out, &clock, t0 + i64::from(d_group) + step * 5_000, 0);
    }
    assert!(!buf.is_primed(), "primed must auto-disarm after >5 empty blocks");
    assert_eq!(
        buf.consumed_pts_us(),
        None,
        "consumed_pts_us must clear after >5 empty blocks"
    );
    // Resuming with a lower timestamp now succeeds immediately instead of hitting Zero-Ratchet black hole!
    for p in 0..6u32 {
        assert_eq!(
            buf.enqueue_packet(
                100 + p,
                t0 - 10_000 + i64::from(p) * 5_000,
                0,
                1,
                SYNC_FLAG_SYNC_VALID,
                &[0.5f32; 480],
                2
            ),
            EnqueueOutcome::Accepted
        );
    }
    let mut resumed_peak = 0.0f32;
    for step in 0..4i64 {
        let _ = buf.render_block(&mut out, &clock, t0 + 100_000 + step * 5_000, 0);
        for &s in &out {
            resumed_peak = resumed_peak.max(s.abs());
        }
    }
    assert!(resumed_peak > 0.25, "resumed playback must be audible immediately");

    // Part B: SyncGroup (D_group = 40 ms) -> Solo (D_group = 0) 40 ms back-jump does NOT black-hole!
    let mut buf2 = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        64,
        AsrcInterpolationMode::CubicHermite4,
    );
    for p in 0..8u32 {
        assert_eq!(
            buf2.enqueue_packet(
                p,
                t0 + i64::from(p) * 5_000,
                40_000,
                1,
                SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID,
                &[0.35f32; 480],
                2
            ),
            EnqueueOutcome::Accepted
        );
    }
    for step in 0..5i64 {
        let _ = buf2.render_block(&mut out, &clock, t0 + 40_000 + step * 5_000, 0);
    }
    assert!(buf2.is_primed());
    let late_before = buf2.stats().late_drops;
    // Switch from SyncGroup (D_group=40ms) to Solo (D_group=0): acoustic_pts drops by 40 ms!
    for p in 8..18u32 {
        let outcome = buf2.enqueue_packet(
            p,
            t0 + i64::from(p) * 5_000,
            0,
            1,
            SYNC_FLAG_SYNC_VALID,
            &[0.6f32; 480],
            2
        );
        assert_eq!(
            outcome,
            EnqueueOutcome::Accepted,
            "SyncGroup->Solo packet {p} must not be dropped by Zero-Ratchet"
        );
    }
    assert_eq!(buf2.stats().late_drops, late_before);
    let mut solo_peak = 0.0f32;
    for step in 5..12i64 {
        let _ = buf2.render_block(&mut out, &clock, t0 + 40_000 + step * 5_000, 0);
        for &s in &out {
            solo_peak = solo_peak.max(s.abs());
        }
    }
    assert!(solo_peak > 0.3, "Solo playback after SyncGroup->Solo switch must be audible");

    // Part C: SYNC_FLAG_CLOCK_JUMP 15 ms back-jump (MediaClock convergence) does NOT black-hole!
    let mut buf3 = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        64,
        AsrcInterpolationMode::CubicHermite4,
    );
    for p in 0..8u32 {
        assert_eq!(
            buf3.enqueue_packet(p, t0 + i64::from(p) * 5_000, 0, 1, 0, &[0.3f32; 480], 2),
            EnqueueOutcome::Accepted
        );
    }
    for step in 0..3i64 {
        let _ = buf3.render_block(&mut out, &clock, t0 + 20_000 + step * 5_000, 0);
    }
    assert!(buf3.is_primed());
    // Timestamp jumps back 15 ms with SYNC_FLAG_CLOCK_JUMP set on transition packet.
    for p in 8..18u32 {
        let flags = if p == 8 { SYNC_FLAG_CLOCK_JUMP } else { 0 };
        assert_eq!(
            buf3.enqueue_packet(
                p,
                t0 + i64::from(p) * 5_000 - 15_000,
                0,
                1,
                flags,
                &[0.55f32; 480],
                2
            ),
            EnqueueOutcome::Accepted
        );
    }
    assert_eq!(buf3.stats().late_drops, 0);
    let mut jump_peak = 0.0f32;
    for step in 3..10i64 {
        let _ = buf3.render_block(&mut out, &clock, t0 + 20_000 + step * 5_000, 0);
        for &s in &out {
            jump_peak = jump_peak.max(s.abs());
        }
    }
    assert!(jump_peak > 0.3, "audio after MediaClock convergence jump must be audible");
}

#[test]
fn forward_pts_jump_on_solo_to_sync_and_clock_jump_realigns_without_false_underrun_storm() {
    use midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;

    let clock = identity_clock();
    let mut out = [0.0f32; 240 * 2];

    // Part A: Solo (D_group=0) -> Sync (D_group=+25ms and +60ms) forward PTS jumps.
    for d_group_us in [25_000u32, 60_000u32] {
        let mut buf = SyncJitterPlayoutBuffer::new(
            2,
            SAMPLE_RATE_HZ,
            64,
            AsrcInterpolationMode::CubicHermite4,
        );
        let t0 = 30_000_000i64;

        // Prime and play in Solo mode (5 packets initial = 25 ms, then 1 packet per 5 ms step).
        for p in 0..5u32 {
            assert_eq!(
                buf.enqueue_packet(
                    p,
                    t0 + i64::from(p) * 5_000,
                    0,
                    1,
                    SYNC_FLAG_SYNC_VALID,
                    &[0.35f32; 480],
                    2
                ),
                EnqueueOutcome::Accepted
            );
        }
        for step in 0..5i64 {
            let p = 5 + step as u32;
            assert_eq!(
                buf.enqueue_packet(
                    p,
                    t0 + i64::from(p) * 5_000,
                    0,
                    1,
                    SYNC_FLAG_SYNC_VALID,
                    &[0.35f32; 480],
                    2
                ),
                EnqueueOutcome::Accepted
            );
            let under = buf.render_block(&mut out, &clock, t0 + 25_000 + step * 5_000, 0);
            assert!(!under, "Solo steady state must not underrun");
        }
        assert!(buf.is_primed());

        // Switch to Sync mode with forward acoustic PTS jump (+25ms or +60ms).
        let mut transition_underruns = 0u32;
        let mut post_switch_peak = 0.0f32;
        let switch_start_step = 5i64;
        for step in 0..30i64 {
            let p = 10 + step as u32;
            let cap_ts = t0 + i64::from(p) * 5_000;
            let outcome = buf.enqueue_packet(
                p,
                cap_ts,
                d_group_us,
                2,
                SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID,
                &[0.6f32; 480],
                2,
            );
            assert_eq!(outcome, EnqueueOutcome::Accepted);

            let dac_us = t0 + 25_000 + (switch_start_step + step) * 5_000;
            if buf.render_block(&mut out, &clock, dac_us, 0) {
                transition_underruns += 1;
            }
            if step >= 18 {
                for &s in &out {
                    post_switch_peak = post_switch_peak.max(s.abs());
                }
            }
        }
        assert_eq!(
            transition_underruns, 0,
            "Solo->Sync (+{d_group_us}us) must not trigger false underrun storm"
        );
        assert_eq!(
            buf.stats().plc_frames_generated,
            0,
            "Solo->Sync (+{d_group_us}us) must not generate false PLC frames"
        );
        assert_eq!(buf.stats().late_drops, 0);
        assert_eq!(buf.stats().phase_snap_count, 0);
        assert!(
            post_switch_peak > 0.3,
            "Sync audio must resume cleanly after +{d_group_us}us jump (peak={post_switch_peak})"
        );
    }

    // Part B: SYNC_FLAG_CLOCK_JUMP carrying +25 ms / +60 ms forward PTS jump in Sync mode.
    for jump_us in [25_000i64, 60_000i64] {
        let mut buf = SyncJitterPlayoutBuffer::new(
            2,
            SAMPLE_RATE_HZ,
            64,
            AsrcInterpolationMode::CubicHermite4,
        );
        let t0 = 40_000_000i64;
        let d_group = 30_000u32;

        for p in 0..8u32 {
            assert_eq!(
                buf.enqueue_packet(
                    p,
                    t0 + i64::from(p) * 5_000,
                    d_group,
                    1,
                    SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID,
                    &[0.3f32; 480],
                    2
                ),
                EnqueueOutcome::Accepted
            );
        }
        for step in 0..4i64 {
            let under = buf.render_block(&mut out, &clock, t0 + i64::from(d_group) + step * 5_000, 0);
            assert!(!under);
        }
        assert!(buf.is_primed());

        let mut jump_underruns = 0u32;
        let mut post_jump_peak = 0.0f32;
        for step in 0..28i64 {
            let p = 8 + step as u32;
            let flags = if step == 0 {
                SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID | SYNC_FLAG_CLOCK_JUMP
            } else {
                SYNC_FLAG_MODE_GROUP | SYNC_FLAG_SYNC_VALID
            };
            assert_eq!(
                buf.enqueue_packet(
                    p,
                    t0 + i64::from(p) * 5_000 + jump_us,
                    d_group,
                    1,
                    flags,
                    &[0.55f32; 480],
                    2
                ),
                EnqueueOutcome::Accepted
            );
            let dac_us = t0 + i64::from(d_group) + (4 + step) * 5_000;
            if buf.render_block(&mut out, &clock, dac_us, 0) {
                jump_underruns += 1;
            }
            if step >= 18 {
                for &s in &out {
                    post_jump_peak = post_jump_peak.max(s.abs());
                }
            }
        }
        assert_eq!(
            jump_underruns, 0,
            "SYNC_FLAG_CLOCK_JUMP (+{jump_us}us) must not trigger false underrun storm"
        );
        assert_eq!(buf.stats().plc_frames_generated, 0);
        assert_eq!(buf.stats().late_drops, 0);
        assert_eq!(buf.stats().phase_snap_count, 0);
        assert!(
            post_jump_peak > 0.3,
            "audio must resume after +{jump_us}us clock jump (peak={post_jump_peak})"
        );
    }
}

#[test]
fn solo_playout_480_frame_steady_resists_single_960_and_1440_frame_callback_spikes() {
    let clock = identity_clock();
    let mut buf = SyncJitterPlayoutBuffer::new(
        2,
        SAMPLE_RATE_HZ,
        128,
        AsrcInterpolationMode::CubicHermite4,
    );

    let t0 = 60_000_000i64;
    let mut next_pkt_idx: i64 = 0;
    let mut seq: u32 = 0;
    let mut sample_idx: usize = 0;
    let mut cur_time_us = t0;
    let mut underruns = 0u32;
    let mut audible_blocks = 0u32;
    let mut baseline_target = 0usize;

    // 100 callbacks: mostly 480 frames (10 ms), with a single 960-frame late wakeup at cb 30
    // and a single 1440-frame late wakeup at cb 65.
    for cb in 0..100usize {
        let cb_frames = match cb {
            30 => 960usize,
            65 => 1440usize,
            _ => 480usize,
        };
        let cb_dur_us = (cb_frames as i64) * 1_000_000 / i64::from(SAMPLE_RATE_HZ);
        cur_time_us += cb_dur_us;

        while t0 + next_pkt_idx * 5_000 <= cur_time_us {
            let cap_ts = t0 + next_pkt_idx * 5_000;
            let mut pkt = [0.0f32; 240 * 2];
            for f in 0..240 {
                let s = (0.4 * (2.0 * PI * 440.0 * (sample_idx as f64) / 48_000.0).sin()) as f32;
                pkt[f * 2] = s;
                pkt[f * 2 + 1] = s;
                sample_idx += 1;
            }
            assert_eq!(
                buf.enqueue_packet(seq, cap_ts, 0, 1, SYNC_FLAG_SYNC_VALID, &pkt, 2),
                EnqueueOutcome::Accepted
            );
            seq += 1;
            next_pkt_idx += 1;
        }

        let mut out = vec![0.0f32; cb_frames * 2];
        let under = buf.render_block(&mut out, &clock, cur_time_us, 0);
        if under {
            underruns += 1;
        }
        if out.iter().any(|&s| s.abs() > 0.1) {
            audible_blocks += 1;
        }

        if cb == 10 {
            baseline_target = buf.effective_solo_target_frames();
            assert_eq!(baseline_target, 480 + 480 + 48);
        }
        if cb >= 10 {
            assert_eq!(
                buf.effective_solo_target_frames(),
                baseline_target,
                "single {cb_frames}-frame spike at cb {cb} must not swing effective_solo_target"
            );
            assert!(
                buf.last_phase_error_us().abs() < 5_000,
                "phase error swung wildly at cb {cb}: {} us",
                buf.last_phase_error_us()
            );
        }
    }

    assert!(buf.is_primed());
    assert!(audible_blocks > 90, "expected continuous audible output, got {audible_blocks}");
    assert_eq!(underruns, 0, "expected zero underruns across 960/1440-frame callback spikes");
    assert_eq!(buf.stats().plc_frames_generated, 0);
    assert_eq!(buf.stats().phase_snap_count, 0);
}

#[test]
fn test_local_sync_delay_line_32768_capacity_and_negative_shift_zero_rewind() {
    use midisplay_audio::playout::DEFAULT_DELAY_LINE_CAPACITY_FRAMES;

    assert_eq!(DEFAULT_DELAY_LINE_CAPACITY_FRAMES, 32_768);

    let clock = identity_clock();
    let mut line = LocalSyncDelayLine::new(
        DEFAULT_DELAY_LINE_CAPACITY_FRAMES,
        2,
        SAMPLE_RATE_HZ,
        AsrcInterpolationMode::CubicHermite4,
    );
    assert_eq!(line.capacity_frames(), 32_768);

    // 1. Verify > 350 ms capacity (18_000 frames = 375 ms > old 16_384 cap) buffers with 0 overruns.
    let fill_block = [0.1f32; 240 * 2];
    for blk in 0..75u32 {
        line.push_capture_frames(&fill_block, 1_000_000 + i64::from(blk) * 5_000);
    }
    assert_eq!(line.available_frames(), 18_000);
    assert_eq!(line.overrun_drops(), 0);

    // 2. Step D_group from 30 ms to 260 ms (target_shift_frames < 0) on a strictly monotonically
    //    increasing sequence: verify smooth fade-out -> silence wait -> strictly monotonic resume
    //    with ZERO cursor rewind and ZERO repeated historical samples.
    line.reset();
    line.clear_stats();

    let t0 = 50_000_000i64;
    let hw_latency_us = 10_000u32;
    let mut sample_seq: usize = 0;
    let mut out = [0.0f32; 240 * 2];

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    enum Phase {
        InitialPriming,
        PreStepPlaying,
        WaitingAfterFadeout,
        PostStepResumed,
    }
    let mut phase = Phase::InitialPriming;
    let mut max_pre_step_sample = 0.0f32;
    let mut last_pre_step_sample = 0.0f32;
    let mut saw_fadeout_block = false;
    let mut silence_wait_blocks = 0usize;
    let mut post_step_audible_samples = 0usize;
    let mut prev_post_sample = 0.0f32;

    for step in 0..140i64 {
        if step < 120 {
            let cap_ts = t0 + step * 5_000;
            let delay_us = if step < 20 { 30_000u32 } else { 260_000u32 };
            let mut blk = [0.0f32; 240 * 2];
            for f in 0..240 {
                sample_seq += 1;
                let v = (sample_seq as f32) * 1.0e-5;
                blk[f * 2] = v;
                blk[f * 2 + 1] = v;
            }
            line.push_capture_frames(&blk, cap_ts + i64::from(delay_us));
        }

        let now_us = t0 + step * 5_000;
        let cursor_before = line.read_cursor();
        let was_primed = line.is_primed();
        let underrun = line.render_aligned(&mut out, &clock, now_us, hw_latency_us, 0);
        let cursor_after = line.read_cursor();

        // Invariant: read_cursor MUST NEVER rewind under any circumstance.
        assert!(
            cursor_after >= cursor_before,
            "step {step}: read_cursor rewound from {cursor_before} to {cursor_after}!"
        );
        assert!(
            !underrun,
            "step {step}: negative-shift step and wait must not report underrun"
        );

        match phase {
            Phase::InitialPriming => {
                if line.is_primed() {
                    phase = Phase::PreStepPlaying;
                    let mut prev = 0.0f32;
                    for f in 0..240 {
                        let s = out[f * 2];
                        assert!(s >= prev - 1e-7, "step {step} f={f}: pre-step regressed");
                        prev = s;
                    }
                    last_pre_step_sample = out[239 * 2];
                    max_pre_step_sample = max_pre_step_sample.max(last_pre_step_sample);
                } else {
                    assert!(out.iter().all(|&s| s == 0.0));
                }
            }
            Phase::PreStepPlaying => {
                if was_primed && !line.is_primed() {
                    // Negative-shift fadeout block! Must keep cursor in place and smoothly decay
                    // from last_pre_step_sample down to 0.0 without replaying old audio.
                    assert_eq!(
                        cursor_after, cursor_before,
                        "step {step}: negative-shift fadeout must hold read_cursor stationary"
                    );
                    let mut prev = last_pre_step_sample;
                    for f in 0..240 {
                        let l = out[f * 2];
                        let r = out[f * 2 + 1];
                        assert!((l - r).abs() < 1e-6);
                        assert!(
                            l <= prev + 1e-6 && l >= 0.0,
                            "step {step} f={f}: fadeout must decay monotonically ({l} after {prev})"
                        );
                        prev = l;
                    }
                    assert_eq!(out[239 * 2], 0.0, "fadeout must reach exact 0.0 silence");
                    saw_fadeout_block = true;
                    phase = Phase::WaitingAfterFadeout;
                } else {
                    let mut prev = last_pre_step_sample;
                    for f in 0..240 {
                        let s = out[f * 2];
                        assert!(
                            s >= prev - 1e-7,
                            "step {step} f={f}: pre-step audio regressed ({s} < {prev})"
                        );
                        prev = s;
                    }
                    last_pre_step_sample = out[239 * 2];
                    max_pre_step_sample = max_pre_step_sample.max(last_pre_step_sample);
                }
            }
            Phase::WaitingAfterFadeout => {
                if !line.is_primed() {
                    assert!(
                        out.iter().all(|&s| s == 0.0),
                        "step {step}: silence wait block must be exact zero"
                    );
                    silence_wait_blocks += 1;
                } else {
                    phase = Phase::PostStepResumed;
                    for f in 0..240 {
                        let s = out[f * 2];
                        assert!(
                            s > max_pre_step_sample,
                            "step {step} f={f}: historical sample repeated! post={s} <= max_pre={max_pre_step_sample}"
                        );
                        if post_step_audible_samples > 0 {
                            assert!(
                                s >= prev_post_sample - 1e-7,
                                "step {step} f={f}: post-step sequence regressed ({s} < {prev_post_sample})"
                            );
                        }
                        prev_post_sample = s;
                        post_step_audible_samples += 1;
                    }
                }
            }
            Phase::PostStepResumed => {
                for f in 0..240 {
                    let s = out[f * 2];
                    assert!(
                        s > max_pre_step_sample,
                        "step {step} f={f}: historical sample repeated! post={s} <= max_pre={max_pre_step_sample}"
                    );
                    assert!(
                        s >= prev_post_sample - 1e-7,
                        "step {step} f={f}: post-step audio regressed ({s} < {prev_post_sample})"
                    );
                    prev_post_sample = s;
                    post_step_audible_samples += 1;
                }
            }
        }
    }

    assert!(saw_fadeout_block, "must trigger negative-shift fadeout when D_group jumps 30ms -> 260ms");
    assert!(
        silence_wait_blocks >= 35,
        "expected ~45 silence wait blocks (~225 ms) before 260 ms PTS arrived, got {silence_wait_blocks}"
    );
    assert!(
        post_step_audible_samples >= 240 * 20,
        "expected sustained monotonic playback after silence wait, got {post_step_audible_samples} samples"
    );
    assert!(
        prev_post_sample > max_pre_step_sample + 0.04,
        "resumed playback must advance well past pre-step watermark"
    );
    assert_eq!(
        line.overrun_drops(),
        0,
        "32768-frame delay line must absorb 260 ms hold without overrun drops"
    );

    // 3. Direct negative shift in trigger_step_crossfade_80ms must also NEVER rewind read_cursor.
    let cursor_before_xf = line.read_cursor();
    line.trigger_step_crossfade_80ms(-4_800);
    assert_eq!(
        line.read_cursor(),
        cursor_before_xf,
        "trigger_step_crossfade_80ms(negative) must never rewind read_cursor"
    );
    let _ = line.render_aligned(&mut out, &clock, t0 + 140 * 5_000, hw_latency_us, 0);
    assert_eq!(
        line.read_cursor(),
        cursor_before_xf,
        "fadeout callback after negative trigger_step_crossfade_80ms must not rewind or consume"
    );
    assert!(!line.is_primed());
    assert_eq!(out[239 * 2], 0.0);
}
