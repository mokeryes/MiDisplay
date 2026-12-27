#![forbid(unsafe_code)]

//! End-to-end audio integration tests for the L3 runtime (100 % safe code, in-memory rings):
//! capture -> sync delay line + `MDA2` packetization -> remote unpack -> lock-free render mix ->
//! phase error + snapshot refresh, plus route gains, calibration, clock facade and `MDC1`.

use midisplay_audio::{
    encode_mda1_pcm16_packet, encode_pcm16le_f32, Mda1FrameHeader, VerFlagsCodec, CODEC_ID_PCM16LE,
    STREAM_KIND_GLOBAL_ACTIVE_MIC, STREAM_KIND_HOST_SYSTEM_AUDIO,
};
use midisplay_clock::{ClockSourceId, HwEventTimestamp, MonotonicClockSource};
use midisplay_proto::{HostId, Mda2FrameHeader};
use midisplay_runtime::{
    CalibrationPoll, ChunkMeta, CoreRuntime, CoreRuntimeConfig, PcmChunkSink, PcmChunkSource,
    RtRenderState, RuntimeError, TimestampedRingAnchor, LOCAL_CAPTURE_LATENCY_US,
};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::Arc;

struct VClock(AtomicI64);
impl VClock {
    fn set(&self, us: i64) {
        self.0.store(us, Ordering::SeqCst);
    }
}
impl MonotonicClockSource for VClock {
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

/// In-memory chunk FIFO standing in for a raw SPSC ring.
struct MockRing {
    channels: u32,
    q: VecDeque<(Vec<f32>, TimestampedRingAnchor)>,
    capacity_chunks: usize,
}
impl MockRing {
    fn new(channels: u32) -> Self {
        Self {
            channels,
            q: VecDeque::new(),
            capacity_chunks: 256,
        }
    }
}
impl PcmChunkSource for MockRing {
    fn pop_chunk(&mut self, out: &mut [f32], max_frames: u32) -> Option<ChunkMeta> {
        let (samples, anchor) = self.q.pop_front()?;
        let frames = (samples.len() / self.channels as usize) as u32;
        assert!(frames <= max_frames, "mock chunk larger than max_frames");
        out[..samples.len()].copy_from_slice(&samples);
        Some(ChunkMeta {
            frames,
            anchor: Some(anchor),
        })
    }
    fn channels(&self) -> u32 {
        self.channels
    }
}
impl PcmChunkSink for MockRing {
    fn push_chunk(
        &mut self,
        interleaved: &[f32],
        frames: u32,
        anchor: TimestampedRingAnchor,
    ) -> bool {
        if self.q.len() >= self.capacity_chunks {
            return false;
        }
        let n = frames as usize * self.channels as usize;
        self.q.push_back((interleaved[..n].to_vec(), anchor));
        true
    }
}

const HOST_A: &str = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
const HOST_B: &str = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";

fn make_rt(host: &str, clock: &Arc<VClock>) -> CoreRuntime {
    let cfg = CoreRuntimeConfig::with_defaults(HostId::parse(host).unwrap(), "node", "macos");
    CoreRuntime::new(cfg, clock.clone()).unwrap()
}

fn stereo_block(val: f32, frames: usize) -> Vec<f32> {
    vec![val; frames * 2]
}

/// Renders `steps` 5 ms callbacks starting at `dac0_us`, returning the DAC time (µs) of the first
/// output frame whose magnitude exceeds `thr`, and the peak magnitude observed afterwards.
fn render_until_audible(
    rt: &CoreRuntime,
    slot: u32,
    state: &mut RtRenderState,
    src_ring: &mut dyn FnMut(&mut RtRenderState),
    dac0_us: i64,
    steps: usize,
    thr: f32,
) -> Option<i64> {
    let reg = rt.endpoint_registration(slot).unwrap();
    let mut out = vec![0.0f32; 240 * 2];
    for step in 0..steps {
        let dac = dac0_us + (step as i64) * 5_000;
        src_ring(state);
        let clock = rt.clock_reader().snapshot();
        state.render(&mut out, 240, &clock, dac, &reg.atomics);
        if let Some(i) = out.iter().position(|s| s.abs() > thr) {
            return Some(dac + ((i / 2) as i64) * 1_000_000 / 48_000);
        }
    }
    None
}

#[test]
fn end_to_end_capture_pump_mda2_remote_render_aligns_local_and_remote() {
    let clock = Arc::new(VClock(AtomicI64::new(10_000_000)));
    let rt_a = make_rt(HOST_A, &clock); // source host with local speaker
    let rt_b = make_rt(HOST_B, &clock); // remote host with the second speaker

    // A: capture endpoint (slot 0, input) + local speaker (slot 1, output, 12.5 ms).
    rt_a.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "a::loopback".into())
        .unwrap();
    rt_a.register_local_audio_endpoint_ex(1, false, 48_000, 2, 12_500, "a::spk".into())
        .unwrap();
    // B: remote speaker (slot 0, output, 14.2 ms + 8.8 ms calibration).
    rt_b.register_local_audio_endpoint_ex(0, false, 48_000, 2, 14_200, "b::spk".into())
        .unwrap();
    rt_b.set_endpoint_user_offset_us(0, 8_800).unwrap();

    // Sync group on the source host: local speaker + one remote (budget 45 ms, wired).
    let gen_before = rt_a.snapshot().generation;
    rt_a.set_sync_group(2, 45_000, false).unwrap();
    assert!(rt_a.snapshot().generation > gen_before);
    let d_group = rt_a.group_playout_delay_us();
    // max(local 5000+12500, remote 5000+45000) + 4 ms wired margin.
    assert_eq!(d_group, LOCAL_CAPTURE_LATENCY_US + 45_000 + 4_000);
    assert!(rt_a.snapshot().audio.sync_group_active);

    let mut cap_ring = MockRing::new(2);
    let mut local_ring_a = MockRing::new(2);
    let mut remote_ring_b = MockRing::new(2);

    let t_cap0 = 10_000_000i64;
    let mut mda2_stream: Vec<Vec<u8>> = Vec::new();
    // 24 x 5 ms capture blocks; first block is a loud marker (0.75), rest 0.25.
    for blk in 0..24i64 {
        let now = t_cap0 + blk * 5_000;
        clock.set(now + 5_000);
        let anchor = TimestampedRingAnchor {
            unified_capture_ts_us: rt_a.clock_reader().local_to_unified_us(now).0,
            ..TimestampedRingAnchor::default()
        };
        let val = if blk == 0 { 0.75 } else { 0.25 };
        assert!(cap_ring.push_chunk(&stereo_block(val, 240), 240, anchor));

        let mut buf = vec![0u8; 4096];
        let report = rt_a
            .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring_a), &mut buf)
            .unwrap();
        assert_eq!(report.packets, 1);
        assert_eq!(report.bytes_written, 40 + 960);
        assert_eq!(report.group_playout_delay_us, d_group);
        assert_eq!(report.local_frames_pushed, 240);
        let pkt = buf[..report.bytes_written].to_vec();

        // Header sanity.
        let hdr = Mda2FrameHeader::decode(&pkt).unwrap();
        assert_eq!(hdr.source_host_short_id, rt_a.local_host_short_id().get());
        assert_eq!(hdr.stream_kind, STREAM_KIND_HOST_SYSTEM_AUDIO);
        assert_eq!(hdr.frame_samples, 240);
        assert_eq!(hdr.group_playout_delay_us, d_group);
        assert_eq!(hdr.seq_num, blk as u32);
        assert_eq!(hdr.unified_capture_ts_us, now);
        mda2_stream.push(pkt);
    }

    // Remote side: ingest every packet ~3 ms after capture.
    for (i, pkt) in mda2_stream.iter().enumerate() {
        let now = t_cap0 + (i as i64) * 5_000 + 5_000 + 3_000;
        let rep = rt_b
            .ingest_remote_audio_packet(0, pkt, now, &mut remote_ring_b)
            .unwrap();
        assert_eq!(rep.frames, 240);
        assert_eq!(rep.seq_num, i as u32);
        assert_eq!(rep.mixer_slot, 1);
        assert!(!rep.legacy_mda1);
        assert_eq!(rep.group_playout_delay_us, d_group);
    }
    let stats = rt_b.remote_net_stats(0).unwrap();
    assert_eq!(stats.packets, 24);
    assert!(
        stats.p99_us >= 8_000,
        "latency includes 5 ms block + 3 ms net"
    );

    // Render both endpoints on a 5 ms grid; both must emit the marker at the same acoustic time.
    let reg_a = rt_a.endpoint_registration(1).unwrap();
    let reg_b = rt_b.endpoint_registration(0).unwrap();
    let chirp_a = rt_a.chirp_reference();
    let chirp_b = rt_b.chirp_reference();
    let mut state_a = RtRenderState::new(48_000, &chirp_a);
    let mut state_b = RtRenderState::new(48_000, &chirp_b);

    let expected_acoustic = t_cap0 + i64::from(d_group);
    let dac0 = t_cap0 + 20_000;
    let loc_t = render_until_audible(
        &rt_a,
        1,
        &mut state_a,
        &mut |st| st.drain_local(&mut local_ring_a),
        dac0,
        60,
        0.1,
    )
    .expect("local speaker must emit audio");
    let rem_t = render_until_audible(
        &rt_b,
        0,
        &mut state_b,
        &mut |st| st.drain_remote(&mut remote_ring_b),
        dac0,
        60,
        0.1,
    )
    .expect("remote speaker must emit audio");
    // The remote DAC runs `L_cal` (8.8 ms acoustic calibration) ahead of the acoustic target.
    let rem_t = rem_t + 8_800;

    assert!(
        (loc_t - rem_t).abs() <= 5_000,
        "local ({loc_t}) vs remote ({rem_t}) acoustic emergence drifted"
    );
    assert!(
        (loc_t - expected_acoustic).abs() <= 7_500,
        "local emergence {loc_t} vs expected {expected_acoustic}"
    );
    assert!(
        (rem_t - expected_acoustic).abs() <= 7_500,
        "remote emergence {rem_t} vs expected {expected_acoustic}"
    );

    // Phase error telemetry flows into the snapshot.
    assert!(reg_a.atomics.rendered_frames.load(Ordering::Relaxed) > 0);
    assert!(reg_b.atomics.rendered_frames.load(Ordering::Relaxed) > 0);
    assert!(reg_a.atomics.sync_error_us.load(Ordering::Relaxed).abs() <= 8_000);
    rt_a.refresh_audio_telemetry().unwrap();
    let snap = rt_a.snapshot();
    assert!(snap.audio.sync_group_active);
    assert!(snap.audio.worst_sync_err_us.abs() <= 8_000);
}

#[test]
fn route_gain_cascade_and_hardware_volume_separation() {
    let clock = Arc::new(VClock(AtomicI64::new(5_000_000)));
    let rt = make_rt(HOST_A, &clock);
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, 0, "spk".into())
        .unwrap();
    let local = rt.local_host_short_id().get();
    let reg = rt.endpoint_registration(1).unwrap();

    // Software digital: 80 % * 20 % = 16 %.
    rt.set_route_gain(local, 1, 80, false, 20, false, false)
        .unwrap();
    assert!((reg.atomics.effective_gain() - 0.16).abs() < 1e-6);
    // Hardware-controlled output volume: digital bus applies only the host volume (80 %).
    rt.set_route_gain(local, 1, 80, false, 20, false, true)
        .unwrap();
    assert!((reg.atomics.effective_gain() - 0.80).abs() < 1e-6);
    // Muted output => zero.
    rt.set_route_gain(local, 1, 80, false, 20, true, false)
        .unwrap();
    assert_eq!(reg.atomics.effective_gain(), 0.0);
    assert!(rt
        .snapshot()
        .audio
        .endpoints
        .iter()
        .any(|e| e.endpoint_slot == 1 && e.muted));

    // Rendered amplitude follows the cascaded software gain (0.16 * 0.5 = 0.08).
    rt.set_route_gain(local, 1, 80, false, 20, false, false)
        .unwrap();
    let mut state = RtRenderState::new(48_000, &rt.chirp_reference());
    let mut ring = MockRing::new(2);
    let t0 = 5_000_000i64;
    for blk in 0..40i64 {
        let ts = t0 + blk * 5_000;
        ring.push_chunk(
            &stereo_block(0.5, 240),
            240,
            TimestampedRingAnchor {
                unified_capture_ts_us: ts,
                group_playout_delay_us: 20_000,
                ..Default::default()
            },
        );
    }
    let mut out = vec![0.0f32; 480];
    let mut peak = 0.0f32;
    for step in 0..40i64 {
        state.drain_local(&mut ring);
        let clk = rt.clock_reader().snapshot();
        state.render(
            &mut out,
            240,
            &clk,
            t0 + 20_000 + step * 5_000,
            &reg.atomics,
        );
        if step > 15 {
            peak = peak.max(out.iter().fold(0.0f32, |m, s| m.max(s.abs())));
        }
    }
    assert!(
        (peak - 0.08).abs() < 0.01,
        "expected ~0.08 peak after cascaded gain, got {peak}"
    );

    // Invalid arguments.
    assert!(matches!(
        rt.set_route_gain(0, 1, 100, false, 100, false, false),
        Err(RuntimeError::InvalidArg(_))
    ));
    assert!(matches!(
        rt.set_route_gain(local, 9, 100, false, 100, false, false),
        Err(RuntimeError::InvalidArg(_))
    ));
    assert!(matches!(
        rt.set_route_gain(local, 0, 100, false, 100, false, false),
        Err(RuntimeError::InvalidArg(_)) // slot 0 is an input endpoint
    ));
}

#[test]
fn chirp_calibration_measures_acoustic_delay_through_rt_render() {
    let clock = Arc::new(VClock(AtomicI64::new(1_000_000)));
    let rt = make_rt(HOST_A, &clock);
    rt.register_local_audio_endpoint_ex(0, false, 48_000, 2, 10_000, "spk".into())
        .unwrap();
    let reg = rt.endpoint_registration(0).unwrap();
    let mut state = RtRenderState::new(48_000, &rt.chirp_reference());

    assert_eq!(rt.poll_calibration_result(), CalibrationPoll::Failed); // no session yet
    rt.start_chirp_calibration(0).unwrap();
    assert_eq!(rt.poll_calibration_result(), CalibrationPoll::InProgress);
    assert!(matches!(
        rt.start_chirp_calibration(5),
        Err(RuntimeError::InvalidArg(_))
    ));

    // Render 1 s of output (the RT thread consumes the armed chirp request on its first call).
    let t0 = 1_000_000i64;
    let mut emitted: Vec<f32> = Vec::new();
    let mut out = vec![0.0f32; 240 * 2];
    let clk = rt.clock_reader().snapshot();
    for step in 0..200i64 {
        state.render(&mut out, 240, &clk, t0 + step * 5_000, &reg.atomics);
        emitted.extend(out.chunks_exact(2).map(|f| f[0]));
    }
    assert!(
        emitted.iter().any(|s| s.abs() > 0.1),
        "chirp must be audible"
    );
    assert_eq!(reg.atomics.chirp_tx_seq.load(Ordering::Relaxed), 1);
    assert_eq!(reg.atomics.chirp_tx_dac_us.load(Ordering::Relaxed), t0);

    // Simulated microphone: 12.5 ms acoustic delay + low noise floor.
    let delay_samples = 600usize; // 12.5 ms @ 48 kHz
    let mut rec = vec![0.0f32; emitted.len()];
    let mut seed = 0x1234_5678u32;
    for (i, r) in rec.iter_mut().enumerate() {
        seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
        let noise = ((seed >> 8) as f32 / 8_388_608.0 - 1.0) * 0.002;
        let src = if i >= delay_samples {
            emitted[i - delay_samples]
        } else {
            0.0
        };
        *r = src * 0.6 + noise;
    }
    // Feed in 10 ms pieces; result becomes available once the 400 ms post-chirp window elapsed.
    let mut result = CalibrationPoll::InProgress;
    for (k, piece) in rec.chunks(480).enumerate() {
        let cap_us = t0 + (k as i64) * 10_000;
        rt.feed_calibration_capture(piece, cap_us).unwrap();
        result = rt.poll_calibration_result();
        if result != CalibrationPoll::InProgress {
            break;
        }
    }
    match result {
        CalibrationPoll::Done { delay_us, snr_db } => {
            assert!((delay_us - 12_500).abs() <= 300, "delay {delay_us} us");
            assert!(snr_db >= 8.0, "snr {snr_db}");
        }
        other => panic!("calibration did not finish: {other:?}"),
    }
}

#[test]
fn mono_mic_pump_emits_480_frame_mic_packets_and_remote_upmixes() {
    let clock = Arc::new(VClock(AtomicI64::new(2_000_000)));
    let rt_a = make_rt(HOST_A, &clock);
    let rt_b = make_rt(HOST_B, &clock);
    rt_a.register_local_audio_endpoint_ex(0, true, 48_000, 1, 0, "mic".into())
        .unwrap();
    rt_b.register_local_audio_endpoint_ex(0, false, 48_000, 2, 0, "spk".into())
        .unwrap();

    let mut mic = MockRing::new(1);
    let anchor = TimestampedRingAnchor {
        unified_capture_ts_us: 2_000_000,
        ..Default::default()
    };
    mic.push_chunk(&vec![0.5f32; 480], 480, anchor);
    let mut buf = vec![0u8; 2048];
    let rep = rt_a
        .pump_local_capture(0, None, &mut mic, None, &mut buf)
        .unwrap();
    assert_eq!(rep.packets, 1);
    assert_eq!(rep.bytes_written, 40 + 960);
    let hdr = Mda2FrameHeader::decode(&buf).unwrap();
    assert_eq!(hdr.stream_kind, STREAM_KIND_GLOBAL_ACTIVE_MIC);
    assert_eq!(hdr.frame_samples, 480);
    assert_eq!(VerFlagsCodec::from_byte(hdr.ver_flags_codec).channels, 1);

    let mut remote = MockRing::new(2);
    let r = rt_b
        .ingest_remote_audio_packet(0, &buf[..rep.bytes_written], 2_010_000, &mut remote)
        .unwrap();
    assert_eq!(r.frames, 480);
    assert_eq!(r.stream_kind, STREAM_KIND_GLOBAL_ACTIVE_MIC);
    let mut tmp = vec![0.0f32; 480 * 2];
    let meta = remote.pop_chunk(&mut tmp, 480).unwrap();
    assert_eq!(meta.frames, 480);
    assert!(
        tmp.iter().all(|s| (s - 0.5).abs() < 1e-3),
        "mono upmixed to stereo"
    );
}

#[test]
fn ingest_handles_mda1_legacy_dtx_echo_and_garbage() {
    let clock = Arc::new(VClock(AtomicI64::new(3_000_000)));
    let rt_b = make_rt(HOST_B, &clock);
    rt_b.register_local_audio_endpoint_ex(0, false, 48_000, 2, 0, "spk".into())
        .unwrap();
    let mut ring = MockRing::new(2);

    // Legacy MDA1 packet from a v2 peer (4679AD09), 240 stereo frames.
    let vfc = VerFlagsCodec {
        version: 1,
        dtx: false,
        encrypted: false,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    };
    let hdr = Mda1FrameHeader {
        ver_flags_codec: vfc.to_byte(),
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: 240,
        source_host_short_id: 0x4679_AD09,
        seq_num: 7,
        capture_monotonic_us: 2_990_000,
        auth_tag64: [0; 8],
    };
    let mut pkt = vec![0u8; 32 + 960];
    let n = encode_mda1_pcm16_packet(&hdr, &vec![0.25f32; 480], &mut pkt).unwrap();
    let rep = rt_b
        .ingest_remote_audio_packet(0, &pkt[..n], 3_000_000, &mut ring)
        .unwrap();
    assert!(rep.legacy_mda1);
    assert_eq!(rep.frames, 240);
    assert_eq!(rep.group_playout_delay_us, 0);
    assert_eq!(rep.mixer_slot, 1);

    // MDA2 DTX heartbeat (empty payload) is accepted without pushing frames.
    let vfc2 = VerFlagsCodec {
        version: 2,
        dtx: true,
        encrypted: true,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    };
    let h2 = Mda2FrameHeader {
        ver_flags_codec: vfc2.to_byte(),
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: 240,
        source_host_short_id: 0x4679_AD09,
        seq_num: 8,
        unified_capture_ts_us: 3_000_000,
        group_playout_delay_us: 0,
        sync_epoch: 1,
        sync_flags: 0,
        clk_epoch_low8: 1,
        auth_tag64: [0; 8],
    };
    let dtx = h2.encode_to_array();
    let rep = rt_b
        .ingest_remote_audio_packet(0, &dtx, 3_001_000, &mut ring)
        .unwrap();
    assert_eq!(rep.frames, 0);

    // Locally-originated audio looping back from the network is refused (zero echo).
    let mut echo_hdr = h2;
    echo_hdr.source_host_short_id = rt_b.local_host_short_id().get();
    echo_hdr.ver_flags_codec = VerFlagsCodec { dtx: true, ..vfc2 }.to_byte();
    assert!(matches!(
        rt_b.ingest_remote_audio_packet(0, &echo_hdr.encode_to_array(), 3_001_000, &mut ring),
        Err(RuntimeError::InvalidArg(_))
    ));
    // Garbage / unknown endpoint / input endpoint.
    assert!(matches!(
        rt_b.ingest_remote_audio_packet(0, b"XXXXjunk", 1, &mut ring),
        Err(RuntimeError::Proto(_))
    ));
    assert!(matches!(
        rt_b.ingest_remote_audio_packet(9, &dtx, 1, &mut ring),
        Err(RuntimeError::InvalidArg(_))
    ));
    // Ring full is reported without panicking.
    let mut full = MockRing::new(2);
    full.capacity_chunks = 0;
    let mut pcm = [0u8; 40 + 960];
    let h3 = Mda2FrameHeader {
        ver_flags_codec: VerFlagsCodec { dtx: false, ..vfc2 }.to_byte(),
        ..h2
    };
    pcm[..40].copy_from_slice(&h3.encode_to_array());
    encode_pcm16le_f32(&[0.1f32; 480], &mut pcm[40..]).unwrap();
    assert!(matches!(
        rt_b.ingest_remote_audio_packet(0, &pcm, 3_002_000, &mut full),
        Err(RuntimeError::Io(_))
    ));
    assert_eq!(rt_b.remote_net_stats(0).unwrap().ring_drops, 1);
}

#[test]
fn clock_facade_and_mdc1_probe_encoding_match_net_codec() {
    let clock = Arc::new(VClock(AtomicI64::new(7_000_000)));
    let rt = make_rt(HOST_A, &clock);

    let before = rt.snapshot().generation;
    let g = rt
        .feed_clock_probe_sample(6_999_000, 7_000_000, 7_000_010, 7_001_010, 7_001_010)
        .unwrap();
    assert!(g > before);
    let u0 = rt.now_unified_us();
    clock.set(7_100_000);
    let u1 = rt.now_unified_us();
    assert!(u1 >= u0 + 99_000);
    let unc = rt.clock_uncertainty_us();
    assert!((250..=4_000).contains(&unc));

    // MDC1 ping/pong frames are byte-identical to the transport-layer codec.
    let key = [0x42u8; 32];
    let dst = 0x1122_3344u32;
    let src = rt.local_host_short_id().get();
    let ping = rt.encode_mdc1_probe(dst, 123_456, 0, 0, &key);
    let pong = rt.encode_mdc1_probe(dst, 123_456, 123_999, 124_010, &key);
    assert_eq!(&ping[..4], b"MDC1");
    assert_eq!(ping.len(), 37);
    let body_ping = midisplay_clock::wire::Mdc1ProbeBody::ping(123_456);
    let body_pong = midisplay_clock::wire::Mdc1ProbeBody::pong(123_456, 123_999, 124_010);
    assert_eq!(ping, midisplay_net::encode_mdc1(&key, &body_ping, src, dst));
    assert_eq!(pong, midisplay_net::encode_mdc1(&key, &body_pong, src, dst));
    assert_ne!(ping[29..], pong[29..]);
    // Different key => different tag.
    let other = rt.encode_mdc1_probe(dst, 123_456, 0, 0, &[0x43u8; 32]);
    assert_ne!(ping[29..], other[29..]);
}

#[test]
fn mda1_tag64_helper_matches_legacy_hmac_and_register_is_idempotent() {
    let key = b"session-key-bytes";
    let hdr = [7u8; 24];
    let payload = [9u8; 960];
    let tag = midisplay_runtime::compute_mda1_tag64(key, &hdr, &payload);
    assert_eq!(
        tag,
        midisplay_crypto::legacy::compute_hmac_sha256_tag64(key, &hdr, &payload)
    );

    let clock = Arc::new(VClock(AtomicI64::new(1_000_000)));
    let rt = make_rt(HOST_A, &clock);
    let a = rt
        .register_local_audio_endpoint_ex(2, false, 48_000, 2, 1_000, "x".into())
        .unwrap();
    let b = rt
        .register_local_audio_endpoint_ex(2, false, 48_000, 2, 2_000, "y".into())
        .unwrap();
    assert!(a.newly_created);
    assert!(!b.newly_created);
    assert_eq!(a.capture_ring, b.capture_ring, "rings must stay stable");
    assert_eq!(a.local_ring, b.local_ring);
    assert_eq!(a.remote_ring, b.remote_ring);
    assert!(Arc::ptr_eq(&a.atomics, &b.atomics));
    assert_eq!(b.atomics.hw_latency_us.load(Ordering::Relaxed), 2_000);
    // Mismatching re-registration is rejected.
    assert!(matches!(
        rt.register_local_audio_endpoint_ex(2, true, 48_000, 2, 0, "z".into()),
        Err(RuntimeError::InvalidArg(_))
    ));
    assert!(matches!(
        rt.register_local_audio_endpoint_ex(16, false, 48_000, 2, 0, "z".into()),
        Err(RuntimeError::InvalidArg(_))
    ));
}

#[test]
fn user_offset_clamps_and_updates_snapshot() {
    let clock = Arc::new(VClock(AtomicI64::new(1_000_000)));
    let rt = make_rt(HOST_A, &clock);
    rt.register_local_audio_endpoint_ex(0, false, 48_000, 2, 0, "spk".into())
        .unwrap();
    rt.set_endpoint_user_offset_us(0, 900_000).unwrap();
    assert_eq!(rt.snapshot().audio.calibrated_offset_us, 250_000);
    rt.set_endpoint_user_offset_us(0, -12_500).unwrap();
    assert_eq!(rt.snapshot().audio.calibrated_offset_us, -12_500);
    assert!(matches!(
        rt.set_endpoint_user_offset_us(7, 0),
        Err(RuntimeError::InvalidArg(_))
    ));
    rt.shutdown().unwrap();
    assert!(matches!(
        rt.set_endpoint_user_offset_us(0, 0),
        Err(RuntimeError::NotInitialized)
    ));
}

#[test]
fn opus_capability_bit_8_and_fallback_toggle_control_selector() {
    use midisplay_audio::{CODEC_ID_OPUS, SYNC_FLAG_REDUNDANT_PREV};
    use midisplay_proto::CapabilityFlags;
    use midisplay_runtime::{
        bundled_opus_enabled, opus_link_anchor, ActiveAudioCodec, OPUS_ALGO_DELAY_US,
    };

    let clock = Arc::new(VClock(AtomicI64::new(10_000_000)));
    let mut cfg = CoreRuntimeConfig::with_defaults(HostId::parse(HOST_A).unwrap(), "node", "macos");
    cfg.capability_flags =
        CapabilityFlags::CAP_SYNC_PLAYOUT_V3 | CapabilityFlags::CAP_AUDIO_CODEC_OPUS;
    let rt = CoreRuntime::new(cfg, clock.clone()).unwrap();
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, 10_000, "spk".into())
        .unwrap();
    rt.set_sync_group(2, 30_000, false).unwrap();
    let baseline_d_group = rt.group_playout_delay_us();

    let cap_bit = CapabilityFlags::CAP_AUDIO_CODEC_OPUS.bits();
    assert_eq!(opus_link_anchor(), bundled_opus_enabled());
    assert!(rt.audio_opus_fallback_enabled());

    if bundled_opus_enabled() {
        assert_ne!(
            rt.snapshot().capability_flags & cap_bit,
            0,
            "CAP_AUDIO_CODEC_OPUS (Bit 8) must be set when bundled-opus is enabled"
        );

        // 3 s of sustained loss > 2% switches to Opus and adds 2.5 ms algo delay to D_group.
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 3.5, 15_000, 10_000_000)
                .unwrap(),
            ActiveAudioCodec::Pcm16Le
        );
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 3.5, 15_000, 13_000_000)
                .unwrap(),
            ActiveAudioCodec::OpusCelt5ms
        );
        assert_eq!(rt.active_audio_codec(0), Some(ActiveAudioCodec::OpusCelt5ms));
        assert_eq!(
            rt.group_playout_delay_us(),
            baseline_d_group + OPUS_ALGO_DELAY_US
        );

        // Disabling fallback immediately clears Bit 8 and reverts to PCM16LE.
        let gen_before = rt.snapshot().generation;
        let gen_after = rt.set_audio_opus_fallback_enabled(false).unwrap();
        assert!(gen_after > gen_before);
        assert!(!rt.audio_opus_fallback_enabled());
        assert_eq!(rt.snapshot().capability_flags & cap_bit, 0);
        assert_eq!(rt.active_audio_codec(0), Some(ActiveAudioCodec::Pcm16Le));
        // Re-entering the sync group confirms `L_cap,m` no longer includes `OPUS_ALGO_DELAY_US`.
        rt.set_sync_group(1, 0, false).unwrap();
        rt.set_sync_group(2, 30_000, false).unwrap();
        assert_eq!(rt.group_playout_delay_us(), baseline_d_group);

        // Sustained loss stays locked to PCM16LE while fallback is disabled.
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 10.0, 25_000, 14_000_000)
                .unwrap(),
            ActiveAudioCodec::Pcm16Le
        );
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 10.0, 25_000, 18_000_000)
                .unwrap(),
            ActiveAudioCodec::Pcm16Le
        );

        // Re-enabling sets Bit 8 again.
        rt.set_audio_opus_fallback_enabled(true).unwrap();
        assert_ne!(rt.snapshot().capability_flags & cap_bit, 0);
    } else {
        assert_eq!(
            rt.snapshot().capability_flags & cap_bit,
            0,
            "CAP_AUDIO_CODEC_OPUS (Bit 8) must remain 0 without bundled-opus"
        );
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 5.0, 20_000, 10_000_000)
                .unwrap(),
            ActiveAudioCodec::Pcm16Le
        );
        assert_eq!(
            rt.report_peer_audio_net_feedback(0, true, 5.0, 20_000, 14_000_000)
                .unwrap(),
            ActiveAudioCodec::Pcm16Le
        );
        assert_eq!(rt.group_playout_delay_us(), baseline_d_group);

        // Ingesting an Opus MDA2 packet without bundled-opus must return RuntimeError::Proto.
        let vfc = VerFlagsCodec {
            version: 2,
            dtx: false,
            encrypted: true,
            channels: 2,
            codec_id: CODEC_ID_OPUS,
        };
        let hdr = Mda2FrameHeader {
            ver_flags_codec: vfc.to_byte(),
            stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
            frame_samples: 240,
            source_host_short_id: HostId::parse(HOST_B).unwrap().short_id().get(),
            seq_num: 1,
            unified_capture_ts_us: 10_000_000,
            group_playout_delay_us: 0,
            sync_epoch: 1,
            sync_flags: SYNC_FLAG_REDUNDANT_PREV,
            clk_epoch_low8: 1,
            auth_tag64: [0; 8],
        };
        let mut fake_opus = Vec::from(hdr.encode_to_array());
        fake_opus.extend_from_slice(&[0x00, 0x04, 0xF8, 0x11, 0x22, 0x33]);
        let mut remote = MockRing::new(2);
        assert!(matches!(
            rt.ingest_remote_audio_packet(1, &fake_opus, 10_005_000, &mut remote),
            Err(RuntimeError::Proto(_))
        ));
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn opus_adaptive_e2e_switch_up_redundant_recovery_and_switch_down() {
    use midisplay_audio::{CODEC_ID_OPUS, SYNC_FLAG_REDUNDANT_PREV};
    use midisplay_runtime::{unpack_remote_tag, ActiveAudioCodec, OPUS_ALGO_DELAY_US};

    let t0 = 50_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt_a = make_rt(HOST_A, &clock);
    let rt_b = make_rt(HOST_B, &clock);

    rt_a.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "a::cap".into())
        .unwrap();
    rt_a.register_local_audio_endpoint_ex(1, false, 48_000, 2, 10_000, "a::spk".into())
        .unwrap();
    rt_b.register_local_audio_endpoint_ex(0, false, 48_000, 2, 10_000, "b::spk".into())
        .unwrap();
    rt_a.set_sync_group(2, 30_000, false).unwrap();
    let d_group_pcm = rt_a.group_playout_delay_us();
    assert_eq!(d_group_pcm, LOCAL_CAPTURE_LATENCY_US + 30_000 + 4_000);

    let mut cap_ring = MockRing::new(2);
    let mut local_ring_a = MockRing::new(2);
    let mut remote_ring_b = MockRing::new(2);

    let mut sample_idx: usize = 0;
    let mut make_sine_5ms = || -> Vec<f32> {
        let mut out = vec![0.0f32; 240 * 2];
        for f in 0..240 {
            let phase = 2.0 * std::f32::consts::PI * 440.0 * (sample_idx as f32) / 48_000.0;
            let s = 0.5 * phase.sin();
            out[f * 2] = s;
            out[f * 2 + 1] = s;
            sample_idx += 1;
        }
        out
    };

    let mut blk_idx: i64 = 0;
    let push_block = |cap: &mut MockRing, blk: i64, samples: &[f32]| {
        let ts = t0 + blk * 5_000;
        let anchor = TimestampedRingAnchor {
            unified_capture_ts_us: ts,
            ..Default::default()
        };
        assert!(cap.push_chunk(samples, 240, anchor));
    };

    // Phase 1: 4 frames in PCM16LE via `pump_local_capture_packets`.
    for _ in 0..4 {
        let s = make_sine_5ms();
        push_block(&mut cap_ring, blk_idx, &s);
        blk_idx += 1;
    }
    clock.set(t0 + blk_idx * 5_000);
    let mut buf = vec![0u8; 8192];
    let mut lens = [0u16; 8];
    let rep = rt_a
        .pump_local_capture_packets(
            0,
            Some(1),
            &mut cap_ring,
            Some(&mut local_ring_a),
            &mut buf,
            &mut lens,
        )
        .unwrap();
    assert_eq!(rep.packets, 4);
    assert_eq!(rep.bytes_written, 4 * 1000);
    let mut off = 0usize;
    for &len in &lens[..rep.packets as usize] {
        assert_eq!(len, 1000);
        let pkt = &buf[off..off + usize::from(len)];
        off += usize::from(len);
        let hdr = Mda2FrameHeader::decode(pkt).unwrap();
        assert_eq!(
            VerFlagsCodec::from_byte(hdr.ver_flags_codec).codec_id,
            CODEC_ID_PCM16LE
        );
        let ir = rt_b
            .ingest_remote_audio_packet(0, pkt, t0 + blk_idx * 5_000 + 3_000, &mut remote_ring_b)
            .unwrap();
        assert_eq!(ir.frames, 240);
    }

    // Phase 2: Sustained 3 s packet loss switches to Opus + REDUNDANT_PREV and adds 2.5 ms D_group.
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 3.2, 14_000, t0 + 1_000_000)
            .unwrap(),
        ActiveAudioCodec::Pcm16Le
    );
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 3.2, 14_000, t0 + 3_999_999)
            .unwrap(),
        ActiveAudioCodec::Pcm16Le
    );
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 3.2, 14_000, t0 + 4_000_000)
            .unwrap(),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        rt_a.group_playout_delay_us(),
        d_group_pcm + OPUS_ALGO_DELAY_US
    );

    // Push 3 stereo 5 ms blocks; `pump_local_capture` MUST emit at most 1 Opus datagram per call.
    for _ in 0..3 {
        let s = make_sine_5ms();
        push_block(&mut cap_ring, blk_idx, &s);
        blk_idx += 1;
    }
    clock.set(t0 + blk_idx * 5_000);
    let single_rep = rt_a
        .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring_a), &mut buf)
        .unwrap();
    assert_eq!(single_rep.packets, 1);
    assert_eq!(single_rep.staged_frames, 480);
    assert_eq!(
        single_rep.group_playout_delay_us,
        d_group_pcm + OPUS_ALGO_DELAY_US
    );
    let mut opus_packets: Vec<Vec<u8>> = vec![buf[..single_rep.bytes_written].to_vec()];

    // Drain the remaining 2 staged blocks + 3 new blocks in one `pump_local_capture_packets` call.
    for _ in 0..3 {
        let s = make_sine_5ms();
        push_block(&mut cap_ring, blk_idx, &s);
        blk_idx += 1;
    }
    clock.set(t0 + blk_idx * 5_000);
    let batch_rep = rt_a
        .pump_local_capture_packets(
            0,
            Some(1),
            &mut cap_ring,
            Some(&mut local_ring_a),
            &mut buf,
            &mut lens,
        )
        .unwrap();
    assert_eq!(batch_rep.packets, 5);
    assert_eq!(batch_rep.staged_frames, 0);
    let mut off = 0usize;
    for &len in &lens[..batch_rep.packets as usize] {
        let pkt = buf[off..off + usize::from(len)].to_vec();
        off += usize::from(len);
        opus_packets.push(pkt);
    }
    assert_eq!(off, batch_rep.bytes_written);
    assert_eq!(opus_packets.len(), 6);

    for pkt in &opus_packets {
        let hdr = Mda2FrameHeader::decode(pkt).unwrap();
        let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
        assert_eq!(vfc.codec_id, CODEC_ID_OPUS);
        assert_ne!(hdr.sync_flags & SYNC_FLAG_REDUNDANT_PREV, 0);
        assert!(pkt.len() < 400, "Opus 5ms + redundant should be compact");
    }

    // Drop single Opus packet at index 3; packet 4 must recover frame 3 + decode frame 4 (480 frames).
    remote_ring_b.q.clear();
    let dropped_seq = Mda2FrameHeader::decode(&opus_packets[3]).unwrap().seq_num;
    for (idx, pkt) in opus_packets.iter().enumerate() {
        if idx == 3 {
            continue; // simulated single packet drop
        }
        let now = t0 + (blk_idx + idx as i64) * 5_000 + 3_000;
        let ir = rt_b
            .ingest_remote_audio_packet(0, pkt, now, &mut remote_ring_b)
            .unwrap();
        if idx == 0 {
            // PCM16LE -> Opus transition emits the non-overlapping 120-frame second half.
            assert_eq!(ir.frames, 120);
        } else if idx == 4 {
            // Single-loss recovery via REDUNDANT_PREV: 240 (recovered) + 240 (current) = 480 frames!
            assert_eq!(ir.frames, 480);
        } else {
            assert_eq!(ir.frames, 240);
        }
    }
    let stats_b = rt_b.remote_net_stats(0).unwrap();
    assert_eq!(stats_b.lost_packets, 1);
    assert_eq!(stats_b.redundant_recovered, 1);
    assert!(stats_b.loss_pct() > 0.0);

    // Verify both the recovered frame (`dropped_seq`) and subsequent frame (`dropped_seq + 1`)
    // landed in `remote_ring_b` with timestamps 5 ms apart.
    let pushed_seqs: Vec<(u32, i64, usize)> = remote_ring_b
        .q
        .iter()
        .map(|(pcm, anchor)| {
            let (_slot, seq) = unpack_remote_tag(anchor.local_ingest_mono_us);
            (seq, anchor.unified_capture_ts_us, pcm.len() / 2)
        })
        .collect();
    let rec_pos = pushed_seqs
        .iter()
        .position(|(seq, _, _)| *seq == dropped_seq)
        .expect("dropped frame must be recovered via REDUNDANT_PREV");
    assert_eq!(pushed_seqs[rec_pos].2, 240);
    assert_eq!(pushed_seqs[rec_pos + 1].0, dropped_seq + 1);
    assert_eq!(pushed_seqs[rec_pos + 1].2, 240);
    assert_eq!(
        pushed_seqs[rec_pos + 1].1 - pushed_seqs[rec_pos].1,
        5_000,
        "recovered and current frame timestamps must be 5 ms apart"
    );

    // Phase 3: 15 s of stable network switches back to PCM16LE cleanly.
    let stable_t0 = t0 + 10_000_000;
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 0.1, 2_000, stable_t0)
            .unwrap(),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 0.1, 2_000, stable_t0 + 14_999_999)
            .unwrap(),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        rt_a.report_peer_audio_net_feedback(0, true, 0.1, 2_000, stable_t0 + 15_000_000)
            .unwrap(),
        ActiveAudioCodec::Pcm16Le
    );
    assert_eq!(rt_a.active_audio_codec(0), Some(ActiveAudioCodec::Pcm16Le));
    // Anti-oscillation hysteresis holds D_group steady across the 2.5 ms drop (< 4 ms shrink margin).
    assert_eq!(
        rt_a.group_playout_delay_us(),
        d_group_pcm + OPUS_ALGO_DELAY_US
    );

    // Push 1 block for the Opus -> PCM16LE transition (produces 2 packets: 120f bridge + 240f cur).
    let s = make_sine_5ms();
    push_block(&mut cap_ring, blk_idx, &s);
    blk_idx += 1;
    clock.set(t0 + blk_idx * 5_000);

    // Capacity guard: `out_packet_lens` of length 1 MUST NOT consume the frame or drop the bridge.
    let mut too_short_lens = [0u16; 1];
    let guard_rep = rt_a
        .pump_local_capture_packets(
            0,
            None,
            &mut cap_ring,
            None,
            &mut buf,
            &mut too_short_lens,
        )
        .unwrap();
    assert_eq!(guard_rep.packets, 0);
    assert_eq!(guard_rep.bytes_written, 0);
    assert_eq!(guard_rep.staged_frames, 240);

    // With room for >= 2 packets, both the 120-frame bridge (520 B) and 240-frame current (1000 B) emit.
    let back_rep = rt_a
        .pump_local_capture_packets(0, None, &mut cap_ring, None, &mut buf, &mut lens)
        .unwrap();
    assert_eq!(back_rep.packets, 2);
    assert_eq!(lens[0], 40 + 120 * 2 * 2);
    assert_eq!(lens[1], 40 + 240 * 2 * 2);
    assert_eq!(back_rep.bytes_written, usize::from(lens[0] + lens[1]));
    assert_eq!(back_rep.staged_frames, 0);

    let bridge_pkt = &buf[..usize::from(lens[0])];
    let cur_pkt = &buf[usize::from(lens[0])..back_rep.bytes_written];
    let ir_bridge = rt_b
        .ingest_remote_audio_packet(0, bridge_pkt, stable_t0 + 15_005_000, &mut remote_ring_b)
        .unwrap();
    let ir_cur = rt_b
        .ingest_remote_audio_packet(0, cur_pkt, stable_t0 + 15_010_000, &mut remote_ring_b)
        .unwrap();
    assert_eq!(ir_bridge.frames, 120);
    assert_eq!(ir_cur.frames, 240);
}

#[test]
fn l4_regression_multi_output_render_slot_fanout_does_not_dedup_second_slot() {
    // P1-1: Fanning out the same remote MDA2 packet (PCM16LE or Opus) to multiple local
    // output render slots must decode and push frames independently for every slot.
    let t0 = 60_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt_a = make_rt(HOST_A, &clock);
    let rt_b = make_rt(HOST_B, &clock);

    rt_a.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "a::cap".into())
        .unwrap();
    rt_b.register_local_audio_endpoint_ex(0, false, 48_000, 2, 10_000, "b::spk0".into())
        .unwrap();
    rt_b.register_local_audio_endpoint_ex(1, false, 48_000, 2, 20_000, "b::spk1".into())
        .unwrap();

    let mut cap_ring = MockRing::new(2);
    let mut ring_slot0 = MockRing::new(2);
    let mut ring_slot1 = MockRing::new(2);

    let pcm = vec![0.25f32; 240 * 2];
    assert!(cap_ring.push_chunk(
        &pcm,
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: t0,
            ..Default::default()
        }
    ));

    let mut buf = vec![0u8; 2048];
    let mut lens = [0u16; 4];
    let rep = rt_a
        .pump_local_capture_packets(0, None, &mut cap_ring, None, &mut buf, &mut lens)
        .unwrap();
    assert_eq!(rep.packets, 1);
    let pkt = &buf[..usize::from(lens[0])];

    let r0 = rt_b
        .ingest_remote_audio_packet(0, pkt, t0 + 2_000, &mut ring_slot0)
        .unwrap();
    let r1 = rt_b
        .ingest_remote_audio_packet(1, pkt, t0 + 2_000, &mut ring_slot1)
        .unwrap();
    assert_eq!(r0.frames, 240, "render_slot 0 must receive full PCM16LE frame");
    assert_eq!(r1.frames, 240, "render_slot 1 must NOT be suppressed as duplicate");
    assert_eq!(ring_slot0.q.len(), 1);
    assert_eq!(ring_slot1.q.len(), 1);

    #[cfg(feature = "bundled-opus")]
    {
        use midisplay_runtime::ActiveAudioCodec;
        // Also verify fan-out in Opus 5ms CELT mode.
        let _ = rt_a.report_peer_audio_net_feedback(0, true, 4.0, 15_000, t0 + 1_000_000);
        let codec = rt_a
            .report_peer_audio_net_feedback(0, true, 4.0, 15_000, t0 + 4_100_000)
            .unwrap();
        assert_eq!(codec, ActiveAudioCodec::OpusCelt5ms);

        assert!(cap_ring.push_chunk(
            &pcm,
            240,
            TimestampedRingAnchor {
                unified_capture_ts_us: t0 + 5_000,
                ..Default::default()
            }
        ));
        let op_rep = rt_a
            .pump_local_capture_packets(0, None, &mut cap_ring, None, &mut buf, &mut lens)
            .unwrap();
        assert_eq!(op_rep.packets, 1);
        let op_pkt = &buf[..usize::from(lens[0])];
        let o0 = rt_b
            .ingest_remote_audio_packet(0, op_pkt, t0 + 7_000, &mut ring_slot0)
            .unwrap();
        let o1 = rt_b
            .ingest_remote_audio_packet(1, op_pkt, t0 + 7_000, &mut ring_slot1)
            .unwrap();
        assert!(o0.frames > 0, "render_slot 0 must receive Opus frame");
        assert!(o1.frames > 0, "render_slot 1 must receive Opus frame independently");
    }
}

#[test]
fn media_clock_convergence_15ms_backjump_never_blackholes_playout() {
    use midisplay_audio::encode_mda2_pcm16_packet;
    use midisplay_runtime::media_clock::{MediaClock, SIZE};

    let t0 = 80_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt_sink = make_rt(HOST_B, &clock);
    rt_sink
        .register_local_audio_endpoint_ex(0, false, 48_000, 2, 10_000, "b::spk".into())
        .unwrap();

    let mut mc_sink = MediaClock::new(
        HOST_B,
        HostId::parse(HOST_B).unwrap().short_id().get(),
        0,
    )
    .unwrap();
    let mut mc_src = MediaClock::new(
        HOST_A,
        HostId::parse(HOST_A).unwrap().short_id().get(),
        1,
    )
    .unwrap();
    let src_short = HostId::parse(HOST_A).unwrap().short_id().get();

    let mut remote_ring = MockRing::new(2);
    let mut state = RtRenderState::new(48_000, &rt_sink.chirp_reference());
    let reg = rt_sink.endpoint_registration(0).unwrap();
    let mut out = vec![0.0f32; 240 * 2];

    let vfc = VerFlagsCodec {
        version: 2,
        dtx: false,
        encrypted: true,
        channels: 2,
        codec_id: CODEC_ID_PCM16LE,
    };
    let mut pkt = [0u8; 40 + 960];
    let mut probe_req = [0u8; SIZE];
    let mut probe_reply = [0u8; SIZE];
    let peer_clock_delta = 50_000_000i64; // peer monotonic clock is +50s ahead of sink
    let net_one_way_us = 15_000i64; // 15 ms network latency -> arrival is 15ms ahead of mapped capture_ts!

    // Phase 1: 12 packets arrive while MediaClock path is unmeasured -> stamped with `arrival`!
    // Packet 0 triggers probe_req; we intentionally withhold probe_reply until packet 12 so
    // the playout buffer primes and renders on the unmeasured `arrival` timeline first!
    let mut pending_probe = false;
    let mut probe_sent_t = 0i64;
    for seq in 0..12u32 {
        let capture_local_us = t0 + i64::from(seq) * 5_000;
        let arrival_us = capture_local_us + net_one_way_us;
        clock.set(arrival_us);
        let hdr = Mda2FrameHeader {
            ver_flags_codec: vfc.to_byte(),
            stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
            frame_samples: 240,
            source_host_short_id: src_short,
            seq_num: seq,
            unified_capture_ts_us: capture_local_us + peer_clock_delta,
            group_playout_delay_us: 0,
            sync_epoch: 1,
            sync_flags: 0,
            clk_epoch_low8: 0,
            auth_tag64: [0; 8],
        };
        let len = encode_mda2_pcm16_packet(&hdr, &[0.4f32; 480], &mut pkt).unwrap();
        let rc = mc_sink.receive(&mut pkt[..len], arrival_us, arrival_us, &mut probe_req);
        if rc == Some(3) && !pending_probe {
            pending_probe = true;
            probe_sent_t = arrival_us;
        }
        rt_sink
            .ingest_remote_audio_packet(0, &pkt[..len], arrival_us, &mut remote_ring)
            .unwrap();
        state.drain_remote(&mut remote_ring);
        let snap = rt_sink.clock_reader().snapshot();
        state.render(&mut out, 240, &snap, arrival_us + 10_000, &reg.atomics);
    }
    assert!(pending_probe);
    assert!(state.mixer().remote_buffer(1).unwrap().is_primed());

    // Complete probe exchange so MediaClock path transitions `unmeasured -> measured`!
    assert_eq!(
        mc_src.receive(
            &mut probe_req,
            probe_sent_t + peer_clock_delta + 100,
            probe_sent_t + peer_clock_delta + 110,
            &mut probe_reply
        ),
        Some(2)
    );
    assert_eq!(
        mc_sink.receive(&mut probe_reply, probe_sent_t + 210, probe_sent_t + 210, &mut probe_req),
        Some(0)
    );

    // Phase 2: Next 20 packets now map to `capture_local_us` = `arrival_us - 15_000` (15 ms back-jump!).
    let mut post_conv_peak = 0.0f32;
    for seq in 12..32u32 {
        let capture_local_us = t0 + i64::from(seq) * 5_000;
        let arrival_us = capture_local_us + net_one_way_us;
        clock.set(arrival_us);
        let hdr = Mda2FrameHeader {
            ver_flags_codec: vfc.to_byte(),
            stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
            frame_samples: 240,
            source_host_short_id: src_short,
            seq_num: seq,
            unified_capture_ts_us: capture_local_us + peer_clock_delta,
            group_playout_delay_us: 0,
            sync_epoch: 1,
            sync_flags: 0,
            clk_epoch_low8: 0,
            auth_tag64: [0; 8],
        };
        let len = encode_mda2_pcm16_packet(&hdr, &[0.6f32; 480], &mut pkt).unwrap();
        let rc = mc_sink.receive(&mut pkt[..len], arrival_us, arrival_us, &mut probe_req);
        assert!(matches!(rc, Some(1) | Some(3)));
        rt_sink
            .ingest_remote_audio_packet(0, &pkt[..len], arrival_us, &mut remote_ring)
            .unwrap();
        state.drain_remote(&mut remote_ring);
        let snap = rt_sink.clock_reader().snapshot();
        state.render(&mut out, 240, &snap, arrival_us + 10_000, &reg.atomics);
        if seq >= 20 {
            for &s in &out {
                post_conv_peak = post_conv_peak.max(s.abs());
            }
        }
    }
    assert_eq!(
        state.mixer().remote_buffer(1).unwrap().stats().late_drops,
        0,
        "MediaClock unmeasured->measured 15ms back-jump must NOT trigger Zero-Ratchet late drops"
    );
    assert!(
        post_conv_peak > 0.3,
        "playback must remain audible after MediaClock convergence (peak={post_conv_peak})"
    );
}

#[test]
fn local_512_frame_24_67ms_hw_latency_solo_and_sync_group_floor_zero_underrun() {
    use midisplay_audio::sync_fsm::MARGIN_WIRED_US;

    let t0 = 90_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt = make_rt(HOST_A, &clock);

    // Slot 0: local capture; Slot 1: builtin speaker (10 ms); Slot 2: external monitor (24.67 ms).
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, 10_000, "builtin".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(2, false, 48_000, 2, 24_667, "ext-monitor".into())
        .unwrap();

    // 1. Solo mode: 512-frame callbacks with 5 ms capture cadence on 24.67 ms external monitor -> zero underrun!
    let mut cap_ring = MockRing::new(2);
    let mut local_ring_2 = MockRing::new(2);
    let mut state = RtRenderState::new(48_000, &rt.chirp_reference());
    let reg2 = rt.endpoint_registration(2).unwrap();
    let mut out512 = vec![0.0f32; 512 * 2];
    let mut next_cap_idx = 0i64;
    let mut solo_underruns = 0u32;
    let mut solo_peak = 0.0f32;

    for cb in 0..60i64 {
        let now_us = t0 + (cb * 512 * 1_000_000) / 48_000;
        while t0 + next_cap_idx * 5_000 <= now_us {
            let cap_ts = t0 + next_cap_idx * 5_000;
            clock.set(cap_ts + 5_000);
            assert!(cap_ring.push_chunk(
                &stereo_block(0.45, 240),
                240,
                TimestampedRingAnchor {
                    unified_capture_ts_us: cap_ts,
                    ..Default::default()
                }
            ));
            let mut mda2 = [0u8; 4096];
            rt.pump_local_capture(0, Some(2), &mut cap_ring, Some(&mut local_ring_2), &mut mda2)
                .unwrap();
            next_cap_idx += 1;
        }
        state.drain_local(&mut local_ring_2);
        let snap = rt.clock_reader().snapshot();
        let res = state.render(&mut out512, 512, &snap, now_us + 24_667, &reg2.atomics);
        if res.underrun {
            solo_underruns += 1;
        }
        for &s in &out512 {
            solo_peak = solo_peak.max(s.abs());
        }
    }
    assert_eq!(solo_underruns, 0, "Solo 512-frame playback on 24.67ms hw must have zero underruns");
    assert!(solo_peak > 0.25, "Solo playback must be audible");

    // 2. SyncGroup mode with small remote budget (15 ms) and active_output_count=2:
    // Previously truncated slot 2 and gave D_group = 24,000 us < 24,667 us!
    // Must enforce D_group >= 24_667 + LOCAL_CAPTURE_LATENCY_US + MARGIN_WIRED_US = 33_667 us!
    rt.set_sync_group(2, 15_000, false).unwrap();
    let expected_floor = 24_667 + LOCAL_CAPTURE_LATENCY_US + MARGIN_WIRED_US;
    assert!(
        rt.group_playout_delay_us() >= expected_floor,
        "D_group {} must be >= hw_latency + capture + margin ({expected_floor})",
        rt.group_playout_delay_us()
    );

    // Updating external monitor hw_latency_us dynamically refreshes D_group immediately!
    rt.update_audio_endpoint_latency(2, 30_000).unwrap();
    let updated_floor = 30_000 + LOCAL_CAPTURE_LATENCY_US + MARGIN_WIRED_US;
    assert!(
        rt.group_playout_delay_us() >= updated_floor,
        "D_group {} must refresh after update_audio_endpoint_latency ({updated_floor})",
        rt.group_playout_delay_us()
    );

    // Render 512-frame callbacks in SyncGroup mode on slot 2 -> zero underrun and audible!
    let mut cap_ring_sg = MockRing::new(2);
    let mut local_ring_sg = MockRing::new(2);
    let mut state_sg = RtRenderState::new(48_000, &rt.chirp_reference());
    let mut next_sg_cap = 0i64;
    let t_sg0 = t0 + 2_000_000;
    let mut sg_underruns = 0u32;
    let mut sg_peak = 0.0f32;
    for cb in 0..60i64 {
        let now_us = t_sg0 + (cb * 512 * 1_000_000) / 48_000;
        while t_sg0 + next_sg_cap * 5_000 <= now_us {
            let cap_ts = t_sg0 + next_sg_cap * 5_000;
            clock.set(cap_ts + 5_000);
            assert!(cap_ring_sg.push_chunk(
                &stereo_block(0.5, 240),
                240,
                TimestampedRingAnchor {
                    unified_capture_ts_us: cap_ts,
                    ..Default::default()
                }
            ));
            let mut mda2 = [0u8; 4096];
            rt.pump_local_capture(
                0,
                Some(2),
                &mut cap_ring_sg,
                Some(&mut local_ring_sg),
                &mut mda2,
            )
            .unwrap();
            next_sg_cap += 1;
        }
        state_sg.drain_local(&mut local_ring_sg);
        let snap = rt.clock_reader().snapshot();
        let res = state_sg.render(&mut out512, 512, &snap, now_us + 30_000, &reg2.atomics);
        if res.underrun {
            sg_underruns += 1;
        }
        for &s in &out512 {
            sg_peak = sg_peak.max(s.abs());
        }
    }
    assert_eq!(sg_underruns, 0, "SyncGroup 512-frame playback on 30ms hw must have zero underruns");
    assert!(sg_peak > 0.25, "SyncGroup playback must be audible");
}

#[test]
fn solo_local_margin_is_26ms_and_cold_start_or_unrouted_local_never_counts_false_underruns() {
    use midisplay_runtime::audio_ctl::SOLO_LOCAL_MARGIN_US;

    assert_eq!(SOLO_LOCAL_MARGIN_US, 26_000);

    let t0 = 120_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt = make_rt(HOST_A, &clock);
    let local_short = rt.local_host_short_id().get();
    let hw_us = 12_000u32;

    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, hw_us, "spk".into())
        .unwrap();

    let reg = rt.endpoint_registration(1).unwrap();
    let mut state = RtRenderState::new(48_000, &rt.chirp_reference());
    let mut cap_ring = MockRing::new(2);
    let mut local_ring = MockRing::new(2);
    let mut out512 = vec![0.0f32; 512 * 2];

    // 1. Cold-start window before any local capture frames arrive: zero false underruns.
    for cb in 0..15i64 {
        let dac_us = t0 + cb * 10_667 + i64::from(hw_us);
        let snap = rt.clock_reader().snapshot();
        let res = state.render(&mut out512, 512, &snap, dac_us, &reg.atomics);
        assert!(!res.underrun);
    }
    assert_eq!(
        rt.read_audio_endpoint_telemetry(1)
            .unwrap()
            .underrun_callbacks,
        0
    );

    // 2. Verify Solo local loopback anchor uses `hw_us + SOLO_LOCAL_MARGIN_US` (hw + 26 ms)
    //    and survives 10.67 ms ProcessTap bursts + 512-frame output callbacks with zero underruns.
    let t_stream = t0 + 500_000;
    assert!(cap_ring.push_chunk(
        &stereo_block(0.4, 512),
        512,
        TimestampedRingAnchor {
            unified_capture_ts_us: t_stream,
            ..Default::default()
        }
    ));
    clock.set(t_stream + 10_667);
    let mut mda2 = [0u8; 8192];
    let rep = rt
        .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring), &mut mda2)
        .unwrap();
    assert_eq!(rep.group_playout_delay_us, 0);
    assert_eq!(rep.local_frames_pushed, 512);
    assert_eq!(
        local_ring.q.front().unwrap().1.group_playout_delay_us,
        hw_us + SOLO_LOCAL_MARGIN_US
    );

    // Feed 30 bursts (512 frames every 10.67 ms) + render 512-frame callbacks -> 0 underruns.
    let mut peak = 0.0f32;
    for cb in 1..30i64 {
        let cap_ts = t_stream + cb * 10_667;
        clock.set(cap_ts + 10_667);
        assert!(cap_ring.push_chunk(
            &stereo_block(0.4, 512),
            512,
            TimestampedRingAnchor {
                unified_capture_ts_us: cap_ts,
                ..Default::default()
            }
        ));
        rt.pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring), &mut mda2)
            .unwrap();
        state.drain_local(&mut local_ring);
        let snap = rt.clock_reader().snapshot();
        let res = state.render(
            &mut out512,
            512,
            &snap,
            cap_ts + i64::from(hw_us),
            &reg.atomics,
        );
        assert!(!res.underrun, "Solo 512-frame playback underran at cb {cb}");
        for &s in &out512 {
            peak = peak.max(s.abs());
        }
    }
    assert!(peak > 0.25, "Solo playback must be audible");

    // 3. Muting/closing local route via set_route_gain immediately suppresses underrun counting
    //    and stops mixing after the 5 ms fade-out ramp even when capture stops.
    rt.set_route_gain(local_short, 1, 100, true, 100, false, false)
        .unwrap();
    for cb in 30..45i64 {
        let cap_ts = t_stream + cb * 10_667;
        let snap = rt.clock_reader().snapshot();
        let res = state.render(
            &mut out512,
            512,
            &snap,
            cap_ts + i64::from(hw_us),
            &reg.atomics,
        );
        assert!(!res.underrun, "muted local route must never report underrun");
        if cb >= 32 {
            assert!(
                out512.iter().all(|&s| s.abs() < 1e-6),
                "muted local route must be silent after 5 ms fade-out"
            );
        }
    }
    assert_eq!(
        rt.read_audio_endpoint_telemetry(1)
            .unwrap()
            .underrun_callbacks,
        0
    );

    // 4. Stale pre-start local audio (>25 ms behind DAC) on a freshly reset delay line does NOT
    //    trigger a first-block Zone-C discard false underrun.
    reg.atomics.reset_for_reuse();
    let t_stale = t0 + 5_000_000;
    let mut stale_ring = MockRing::new(2);
    assert!(stale_ring.push_chunk(
        &stereo_block(0.5, 512),
        512,
        TimestampedRingAnchor {
            unified_capture_ts_us: t_stale - 60_000,
            group_playout_delay_us: hw_us + SOLO_LOCAL_MARGIN_US,
            ..Default::default()
        }
    ));
    let snap = rt.clock_reader().snapshot();
    // First consume pending_reset, then drain stale chunk and render.
    assert!(!state.render(&mut out512, 512, &snap, t_stale + i64::from(hw_us), &reg.atomics).underrun);
    state.drain_local(&mut stale_ring);
    let res = state.render(
        &mut out512,
        512,
        &snap,
        t_stale + 20_000 + i64::from(hw_us),
        &reg.atomics,
    );
    assert!(
        !res.underrun,
        "stale pre-start local audio must not cause a cold-start false underrun"
    );
    assert_eq!(reg.atomics.underrun_callbacks.load(Ordering::Relaxed), 0);
}

#[test]
fn test_sync_group_remote_budget_not_truncated_by_muted_or_full_local_outputs() {
    use midisplay_audio::sync_fsm::{MARGIN_WIRED_US, MAX_SYNC_GROUP_DELAY_US};

    let t0 = 150_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt = make_rt(HOST_A, &clock);
    let local_short = rt.local_host_short_id().get();

    // Capture input + 3 local outputs (slot 2 muted; slots 1 & 3 unmuted).
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, 10_000, "spk-1".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(2, false, 48_000, 2, 20_000, "spk-2-muted".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(3, false, 48_000, 2, 15_000, "spk-3".into())
        .unwrap();
    rt.set_route_gain(local_short, 2, 100, false, 100, true, false)
        .unwrap();

    // Case A: active_output_count=2 with 3 registered local outputs (1 muted, 2 unmuted) + 95 ms remote budget.
    // Previously truncated remote budget completely; must preserve remote budget unconditionally.
    rt.set_sync_group(2, 95_000, false).unwrap();
    let expected_remote_min = 95_000 + LOCAL_CAPTURE_LATENCY_US + MARGIN_WIRED_US;
    assert!(
        rt.group_playout_delay_us() >= 95_000,
        "D_group {} must be >= 95_000 us remote budget",
        rt.group_playout_delay_us()
    );
    assert_eq!(rt.group_playout_delay_us(), expected_remote_min);
    assert!(rt.snapshot().audio.sync_group_active);

    // Case B: Unmute slot 2 so ALL 3 local outputs are unmuted and active_output_count=3 + 95 ms remote budget.
    // Even when local outputs alone fill active_output_count, remote budget MUST NOT be truncated!
    rt.set_route_gain(local_short, 2, 100, false, 100, false, false)
        .unwrap();
    rt.set_sync_group(3, 95_000, false).unwrap();
    assert!(
        rt.group_playout_delay_us() >= 95_000,
        "D_group {} must not be truncated when 3 unmuted local outputs fill active_output_count",
        rt.group_playout_delay_us()
    );
    assert_eq!(rt.group_playout_delay_us(), expected_remote_min);

    // Verify local loopback anchor and outgoing MDA2 packet header share identical D_group >= 95_000.
    let mut cap_ring = MockRing::new(2);
    let mut local_ring = MockRing::new(2);
    assert!(cap_ring.push_chunk(
        &stereo_block(0.3, 240),
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: t0,
            ..Default::default()
        }
    ));
    let mut mda2 = [0u8; 4096];
    let rep = rt
        .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring), &mut mda2)
        .unwrap();
    assert_eq!(rep.packets, 1);
    let hdr = Mda2FrameHeader::decode(&mda2[..rep.bytes_written]).unwrap();
    assert_eq!(hdr.group_playout_delay_us, expected_remote_min);
    assert_eq!(
        local_ring.q.front().unwrap().1.group_playout_delay_us,
        expected_remote_min
    );

    // Case C: Extreme remote budget clamps cleanly to MAX_SYNC_GROUP_DELAY_US (350 ms).
    rt.set_sync_group(3, 400_000, false).unwrap();
    assert_eq!(rt.group_playout_delay_us(), MAX_SYNC_GROUP_DELAY_US);
}

#[test]
fn test_sync_group_delay_floor_monotonic_from_solo_and_dynamic_capture_hw() {
    use midisplay_audio::sync_fsm::{MARGIN_WIFI_US, MARGIN_WIRED_US, MAX_SYNC_GROUP_DELAY_US};
    use midisplay_runtime::audio_ctl::SOLO_LOCAL_MARGIN_US;

    let t0 = 160_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt = make_rt(HOST_A, &clock);

    let out_hw_us = 24_667u32;
    // Slot 0: active stereo capture input (initial hw = 12 ms).
    // Slot 1: local output speaker (hw = 24.667 ms).
    // Slot 2: mono microphone input (hw = 90 ms) — must NOT inflate stereo capture_hw_us!
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 12_000, "stereo-cap".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(1, false, 48_000, 2, out_hw_us, "ext-spk".into())
        .unwrap();
    rt.register_local_audio_endpoint_ex(2, true, 48_000, 1, 90_000, "mono-mic".into())
        .unwrap();

    // 1. Solo mode baseline: pump 1 block and inspect local loopback target delay.
    let mut cap_ring = MockRing::new(2);
    let mut local_ring = MockRing::new(2);
    let mut mda2 = [0u8; 4096];
    assert!(cap_ring.push_chunk(
        &stereo_block(0.35, 240),
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: t0,
            ..Default::default()
        }
    ));
    let solo_rep = rt
        .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring), &mut mda2)
        .unwrap();
    assert_eq!(solo_rep.group_playout_delay_us, 0);
    let solo_local_delay = local_ring.q.pop_front().unwrap().1.group_playout_delay_us;
    assert_eq!(solo_local_delay, out_hw_us + SOLO_LOCAL_MARGIN_US);

    // 2. Enter SyncGroup with a tiny remote budget (10 ms): D_group MUST stay monotonically
    //    >= Solo safety floor (never drop to hw + 9 ms) and ignore the 90 ms mono mic!
    rt.set_sync_group(2, 10_000, false).unwrap();
    let d_sync_1 = rt.group_playout_delay_us();
    assert!(
        d_sync_1 >= solo_local_delay,
        "SyncGroup D_group ({d_sync_1}) dropped below Solo safety floor ({solo_local_delay})"
    );
    assert_eq!(d_sync_1, out_hw_us + SOLO_LOCAL_MARGIN_US);

    // Verify local loopback slot and remote MDA2 packet share the exact same D_group.
    assert!(cap_ring.push_chunk(
        &stereo_block(0.35, 240),
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: t0 + 5_000,
            ..Default::default()
        }
    ));
    let sync_rep = rt
        .pump_local_capture(0, Some(1), &mut cap_ring, Some(&mut local_ring), &mut mda2)
        .unwrap();
    assert_eq!(sync_rep.group_playout_delay_us, d_sync_1);
    let sync_hdr = Mda2FrameHeader::decode(&mda2[..sync_rep.bytes_written]).unwrap();
    assert_eq!(sync_hdr.group_playout_delay_us, d_sync_1);
    assert_eq!(
        local_ring.q.pop_front().unwrap().1.group_playout_delay_us,
        d_sync_1
    );

    // 3. Dynamically increase stereo capture endpoint hardware latency to 32 ms:
    //    capture_hw (32 ms) + MARGIN_WIRED (4 ms) = 36 ms > SOLO_LOCAL_MARGIN (26 ms),
    //    so D_group must dynamically rise to out_hw + 32 ms + 4 ms = 60.667 ms.
    rt.update_audio_endpoint_latency(0, 32_000).unwrap();
    let expected_dyn_wired = out_hw_us + 32_000 + MARGIN_WIRED_US;
    assert_eq!(rt.group_playout_delay_us(), expected_dyn_wired);

    // 4. Wi-Fi safety margin raises D_group further to out_hw + 32 ms + 6 ms.
    rt.set_sync_group(2, 10_000, true).unwrap();
    let expected_dyn_wifi = out_hw_us + 32_000 + MARGIN_WIFI_US;
    assert_eq!(rt.group_playout_delay_us(), expected_dyn_wifi);

    // 5. Extreme output hardware latency clamps cleanly at MAX_SYNC_GROUP_DELAY_US (350 ms).
    rt.update_audio_endpoint_latency(1, 340_000).unwrap();
    assert_eq!(rt.group_playout_delay_us(), MAX_SYNC_GROUP_DELAY_US);
}

#[test]
fn test_media_clock_lan_wakeup_jitter_and_5s_holdover() {
    use midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;
    use midisplay_runtime::media_clock::{
        MediaClock, MediaClockDegradeEvent, MediaClockDegradeReason, SIZE, STALE_US,
    };
    use std::sync::Mutex;

    assert_eq!(STALE_US, 5_000_000);

    let mut sink = MediaClock::new(HOST_A, 1, 0).unwrap();
    let mut src = MediaClock::new(HOST_B, 2, 1).unwrap();
    let events: Arc<Mutex<Vec<MediaClockDegradeEvent>>> = Arc::new(Mutex::new(Vec::new()));
    let events_cb = Arc::clone(&events);
    sink.set_degrade_hook(Some(Arc::new(move |ev| {
        events_cb.lock().unwrap().push(ev);
    })));

    let t0 = 200_000_000i64;
    let delta = 40_000_000i64; // peer monotonic clock +40 s ahead
    let skew_ppm = 40.0f64;
    let d_group_us = 60_000u32;

    let peer_time = |local_t: i64| -> i64 {
        let drift = ((local_t - t0) as f64 * skew_ppm / 1e6).round() as i64;
        local_t + delta + drift
    };
    let make_audio_pkt = |peer_cap_ts: i64| -> [u8; 40] {
        let mut p = [0u8; 40];
        p[8..12].copy_from_slice(&2u32.to_be_bytes());
        p[16..24].copy_from_slice(&peer_cap_ts.to_be_bytes());
        p[24..28].copy_from_slice(&d_group_us.to_be_bytes());
        p
    };

    let mut req = [0u8; SIZE];
    let mut reply = [0u8; SIZE];
    let mut scratch = [0u8; SIZE];

    // 1. Converge baseline with wired LAN RTT = 400 us (fwd=200, dwell=10, back=200).
    let mut t = t0;
    for _ in 0..6 {
        let mut data = make_audio_pkt(peer_time(t - 5_000));
        assert_eq!(sink.receive(&mut data, t, t, &mut req), Some(3));
        assert_eq!(
            src.receive(&mut req, peer_time(t + 200), peer_time(t + 210), &mut reply),
            Some(2)
        );
        assert_eq!(
            sink.receive(&mut reply, t + 410, t + 410, &mut scratch),
            Some(0)
        );
        t += 550_000;
    }

    // 2. Inject 1.5..3.2 ms OS scheduling wakeup jitter (RTT = 1_900..3_600 us <= 3_900 us):
    //    must be accepted into Q without dropping SyncGroup or degrading.
    let mut last_good_t = 0i64;
    for jitter_us in [1_500i64, 2_100, 2_800, 3_200, 1_900, 3_100] {
        t += 550_000;
        let mut data = make_audio_pkt(peer_time(t - 5_000));
        assert_eq!(sink.receive(&mut data, t, t, &mut req), Some(3));
        assert_eq!(
            u32::from_be_bytes(data[24..28].try_into().unwrap()),
            d_group_us,
            "jitter phase must preserve group_playout_delay_us"
        );
        let fwd = 200 + jitter_us / 2;
        let back = 200 + (jitter_us - jitter_us / 2);
        let dwell = 10;
        assert_eq!(
            src.receive(
                &mut req,
                peer_time(t + fwd),
                peer_time(t + fwd + dwell),
                &mut reply
            ),
            Some(2)
        );
        let rx_t = t + fwd + dwell + back;
        assert_eq!(
            sink.receive(&mut reply, rx_t, rx_t, &mut scratch),
            Some(0)
        );
        last_good_t = rx_t;
    }
    assert_eq!(sink.clock_degrade_count(), 0);
    assert_eq!(sink.discontinuity_count(), 0);

    // 3. Inject 3.0 s probe silence (withhold all probe replies): holdover must extrapolate along
    //    slope and keep group_playout_delay_us intact throughout the 3.0 s window.
    for step_ms in [500i64, 1_000, 1_500, 2_000, 2_500, 3_000] {
        let now = last_good_t + step_ms * 1_000;
        let true_local_cap = now - 5_000;
        let mut data = make_audio_pkt(peer_time(true_local_cap));
        let rc = sink.receive(&mut data, now, now, &mut req);
        assert!(matches!(rc, Some(1) | Some(3)));
        assert_eq!(
            u32::from_be_bytes(data[24..28].try_into().unwrap()),
            d_group_us,
            "3.0 s probe silence ({step_ms} ms) must NOT clear group_playout_delay_us"
        );
        let mapped = i64::from_be_bytes(data[16..24].try_into().unwrap());
        assert!(
            (mapped - true_local_cap).abs() <= 2_500,
            "holdover mapped={mapped} drifted from true_local_cap={true_local_cap} at +{step_ms}ms"
        );
    }
    assert_eq!(sink.clock_degrade_count(), 0);

    // Re-sync with one clean reply, then inject a short Discontinuity (+40 ms offset glitch).
    let t_fresh = last_good_t + 3_550_000;
    let mut data_f = make_audio_pkt(peer_time(t_fresh - 5_000));
    assert_eq!(sink.receive(&mut data_f, t_fresh, t_fresh, &mut req), Some(3));
    assert_eq!(
        src.receive(
            &mut req,
            peer_time(t_fresh + 200),
            peer_time(t_fresh + 210),
            &mut reply
        ),
        Some(2)
    );
    assert_eq!(
        sink.receive(&mut reply, t_fresh + 410, t_fresh + 410, &mut scratch),
        Some(0)
    );

    let t_disc = t_fresh + 600_000;
    let mut data_d = make_audio_pkt(peer_time(t_disc - 5_000));
    assert_eq!(sink.receive(&mut data_d, t_disc, t_disc, &mut req), Some(3));
    assert_eq!(
        src.receive(
            &mut req,
            peer_time(t_disc + 200) + 40_000,
            peer_time(t_disc + 210) + 40_000,
            &mut reply
        ),
        Some(2)
    );
    assert_eq!(
        sink.receive(&mut reply, t_disc + 410, t_disc + 410, &mut scratch),
        Some(0)
    );
    assert!(sink.discontinuity_count() >= 1);
    assert_eq!(sink.clock_degrade_count(), 0);

    // During short reconvergence window (<= 2.5 s), holdover keeps mapping valid & preserves D_group.
    let t_hold = t_disc + 1_000_000;
    let mut data_h = make_audio_pkt(peer_time(t_hold - 5_000));
    assert_eq!(sink.receive(&mut data_h, t_hold, t_hold, &mut req), Some(3));
    assert_eq!(
        u32::from_be_bytes(data_h[24..28].try_into().unwrap()),
        d_group_us,
        "short discontinuity reconvergence must not prematurely zero group_playout_delay_us"
    );
    assert_eq!(sink.clock_degrade_count(), 0);

    // Recover cleanly with 4 consistent probes spaced 150 ms apart.
    let mut t_rec = t_hold;
    let mut last_recovered_t = t_hold;
    for i in 0..4 {
        if i > 0 {
            t_rec += 150_000;
            let mut d = make_audio_pkt(peer_time(t_rec - 5_000));
            assert_eq!(sink.receive(&mut d, t_rec, t_rec, &mut req), Some(3));
            assert_eq!(
                u32::from_be_bytes(d[24..28].try_into().unwrap()),
                d_group_us
            );
        }
        assert_eq!(
            src.receive(
                &mut req,
                peer_time(t_rec + 200),
                peer_time(t_rec + 210),
                &mut reply
            ),
            Some(2)
        );
        let rx_t = t_rec + 410;
        assert_eq!(
            sink.receive(&mut reply, rx_t, rx_t, &mut scratch),
            Some(0)
        );
        last_recovered_t = rx_t;
    }
    assert_eq!(sink.clock_degrade_count(), 0);

    // 4. Genuine > 5.0 s silence must degrade cleanly, zero p[24..28], and record degrade metrics.
    let t_4_9s = last_recovered_t + 4_900_000;
    let mut data_4_9s = make_audio_pkt(peer_time(t_4_9s - 5_000));
    assert!(sink
        .receive(&mut data_4_9s, t_4_9s, t_4_9s, &mut req)
        .is_some());
    assert_eq!(
        u32::from_be_bytes(data_4_9s[24..28].try_into().unwrap()),
        d_group_us,
        "at 4.9 s (< 5.0 s holdover) D_group must still be preserved"
    );
    assert_eq!(sink.clock_degrade_count(), 0);

    let t_5_2s = last_recovered_t + 5_200_000;
    let mut data_5_2s = make_audio_pkt(peer_time(t_5_2s - 5_000));
    assert_eq!(
        sink.receive(&mut data_5_2s, t_5_2s, t_5_2s, &mut req),
        Some(3)
    );
    assert_eq!(
        u32::from_be_bytes(data_5_2s[24..28].try_into().unwrap()),
        0,
        "beyond 5.0 s holdover group_playout_delay_us must be cleared to 0"
    );
    assert_ne!(
        data_5_2s[30] & SYNC_FLAG_CLOCK_JUMP,
        0,
        "degrading to Solo must flag SYNC_FLAG_CLOCK_JUMP"
    );
    assert_eq!(sink.clock_degrade_count(), 1);
    let logged = events.lock().unwrap();
    assert_eq!(logged.len(), 1);
    assert_eq!(logged[0].reason, MediaClockDegradeReason::HoldoverExpired);
    assert_eq!(logged[0].cleared_group_delay_us, d_group_us);
    assert_eq!(logged[0].total_degrade_count, 1);
}

#[test]
fn test_local_capture_first_ts_reanchored_with_residual_512_frames() {
    let t0 = 250_000_000i64;
    let clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt = make_rt(HOST_A, &clock);

    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 10_000, "cap-512".into())
        .unwrap();

    let mut cap_ring = MockRing::new(2);
    let mut buf = vec![0u8; 8192];
    let mut lens = [0u16; 16];

    // Introduce an initial 100-frame partial chunk (100 mod 16 = 4, while gcd(512, 240) = 16)
    // so every subsequent 512-frame callback leaves a non-zero residual `staged_frames` FOREVER.
    // Apply +200 ppm crystal skew (over 1200 callbacks = ~12.8 s, accumulated skew = ~2.56 ms):
    // without continuous re-anchoring, `first_ts_us` would drift by >2.5 ms away from real capture time.
    let skew_ppm = 200.0f64;
    let hw_ts_for_frame = |frame_idx: usize| -> i64 {
        let nominal_us = (frame_idx as f64) * 1_000_000.0 / 48_000.0;
        t0 + (nominal_us * (1.0 + skew_ppm * 1e-6)).round() as i64
    };

    let mut total_pushed_frames: usize = 0;
    let mut total_emitted_frames: usize = 0;
    let mut max_ts_err_us: i64 = 0;

    // Initial 100-frame chunk forces permanently non-zero residual staged_frames across 512-frame blocks.
    assert!(cap_ring.push_chunk(
        &stereo_block(0.25, 100),
        100,
        TimestampedRingAnchor {
            unified_capture_ts_us: hw_ts_for_frame(total_pushed_frames),
            ..Default::default()
        }
    ));
    total_pushed_frames += 100;
    clock.set(hw_ts_for_frame(total_pushed_frames));
    let init_rep = rt
        .pump_local_capture_packets(0, None, &mut cap_ring, None, &mut buf, &mut lens)
        .unwrap();
    assert_eq!(init_rep.packets, 0);
    assert_eq!(init_rep.staged_frames, 100);

    // Push 1200 consecutive 512-frame callbacks with +200 ppm crystal skew (~12.8 s).
    for cb in 0..1_200usize {
        let chunk_ts = hw_ts_for_frame(total_pushed_frames);
        assert!(cap_ring.push_chunk(
            &stereo_block(0.25, 512),
            512,
            TimestampedRingAnchor {
                unified_capture_ts_us: chunk_ts,
                ..Default::default()
            }
        ));
        total_pushed_frames += 512;
        clock.set(hw_ts_for_frame(total_pushed_frames));

        let rep = rt
            .pump_local_capture_packets(0, None, &mut cap_ring, None, &mut buf, &mut lens)
            .unwrap();
        assert!(
            rep.staged_frames > 0,
            "cb {cb}: residual staged_frames must stay non-zero"
        );
        let mut off = 0usize;
        for &pkt_len in &lens[..rep.packets as usize] {
            let pkt = &buf[off..off + usize::from(pkt_len)];
            off += usize::from(pkt_len);
            let hdr = Mda2FrameHeader::decode(pkt).unwrap();
            assert_eq!(hdr.frame_samples, 240);
            let expected_ts = hw_ts_for_frame(total_emitted_frames);
            let err = (hdr.unified_capture_ts_us - expected_ts).abs();
            max_ts_err_us = max_ts_err_us.max(err);
            assert!(
                err <= 5,
                "cb {cb} frame {total_emitted_frames}: first_ts_us drifted ({} vs expected {}, err={err} us)",
                hdr.unified_capture_ts_us,
                expected_ts
            );
            total_emitted_frames += usize::from(hdr.frame_samples);
        }
        assert_eq!(off, rep.bytes_written);
        assert_eq!(
            total_emitted_frames + rep.staged_frames as usize,
            total_pushed_frames,
            "cb {cb}: no frames may be dropped by false 5ms discontinuity clears"
        );
    }

    assert_eq!(
        rt.pump_dropped_staged_frames(0),
        0,
        "continuous re-anchoring must produce 0 false discontinuity clears"
    );
    assert!(
        max_ts_err_us <= 5,
        "max timestamp drift across 12.8 s of 512-frame callbacks with +200 ppm skew was {max_ts_err_us} us"
    );
}

#[test]
fn test_positive_acoustic_calibration_offset_lifts_solo_and_sync_group_floor() {
    let clock = Arc::new(VClock(AtomicI64::new(80_000_000)));
    let rt = make_rt(HOST_A, &clock);
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 12_000, "mac::tap".into())
        .unwrap();
    let out = rt
        .register_local_audio_endpoint_ex(1, false, 48_000, 2, 15_000, "mac::hdmi".into())
        .unwrap();

    // Baseline Solo without calibration offset.
    rt.set_sync_group(1, 0, false).unwrap();
    let mut cap_ring = MockRing::new(2);
    let mut local_sink = MockRing::new(2);
    let mut buf = [0u8; 4096];
    let mut lens = [0u16; 8];
    assert!(cap_ring.push_chunk(
        &stereo_block(0.25, 240),
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: 80_000_000,
            ..Default::default()
        },
    ));
    rt.pump_local_capture_packets(
        0,
        Some(1),
        &mut cap_ring,
        Some(&mut local_sink),
        &mut buf,
        &mut lens,
    )
    .unwrap();
    let solo_delay_no_cal = local_sink
        .q
        .back()
        .expect("solo frame pushed")
        .1
        .group_playout_delay_us;

    // Apply +60 ms acoustic calibration offset (e.g. external HDMI/DP monitor DSP delay).
    rt.set_endpoint_user_offset_us(1, 60_000).unwrap();
    assert_eq!(out.atomics.user_offset_us.load(Ordering::Relaxed), 60_000);

    // 1. Solo mode d_local must lift by +60_000 us so LocalSyncDelayLine never sees negative hold.
    local_sink.q.clear();
    clock.set(80_005_000);
    assert!(cap_ring.push_chunk(
        &stereo_block(0.25, 240),
        240,
        TimestampedRingAnchor {
            unified_capture_ts_us: 80_005_000,
            ..Default::default()
        },
    ));
    rt.pump_local_capture_packets(
        0,
        Some(1),
        &mut cap_ring,
        Some(&mut local_sink),
        &mut buf,
        &mut lens,
    )
    .unwrap();
    let solo_delay_with_cal = local_sink
        .q
        .back()
        .expect("solo calibrated frame pushed")
        .1
        .group_playout_delay_us;
    assert_eq!(
        solo_delay_with_cal,
        solo_delay_no_cal + 60_000,
        "Solo d_local must account for positive calibrated_offset_us (+60 ms)"
    );

    // 2. SyncGroup floor must also lift >= solo_delay_with_cal (eff_hw_us = 15 ms + 60 ms = 75 ms).
    rt.register_local_audio_endpoint_ex(2, false, 48_000, 2, 10_000, "mac::spk".into())
        .unwrap();
    rt.set_sync_group(2, 0, false).unwrap();
    let sync_delay = rt.group_playout_delay_us();
    assert!(
        sync_delay >= solo_delay_with_cal,
        "SyncGroup floor ({sync_delay} us) must cover calibrated local Solo floor ({solo_delay_with_cal} us)"
    );
}

#[test]
fn windows_wasapi_local_multi_output_d_group_exceeds_65ms_and_renders_zero_underruns() {
    use midisplay_runtime::audio_ctl::{SOLO_LOCAL_MARGIN_US, WINDOWS_WASAPI_LOCAL_MARGIN_US};

    assert_eq!(WINDOWS_WASAPI_LOCAL_MARGIN_US, 48_000);
    assert_eq!(SOLO_LOCAL_MARGIN_US, 26_000);

    let t0 = 300_000_000i64;
    let hw_us = 21_332u32;

    // 1. Verify macOS keeps its 26 ms local margin unchanged (21_332 + 26_000 = 47_332 us).
    let mac_clock = Arc::new(VClock(AtomicI64::new(t0)));
    let rt_mac = make_rt(HOST_A, &mac_clock);
    rt_mac
        .register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "mac::cap".into())
        .unwrap();
    rt_mac
        .register_local_audio_endpoint_ex(1, false, 48_000, 2, hw_us, "mac::spk".into())
        .unwrap();
    rt_mac
        .register_local_audio_endpoint_ex(2, false, 48_000, 2, hw_us, "mac::hdmi".into())
        .unwrap();
    rt_mac.set_sync_group(2, 0, false).unwrap();
    assert_eq!(
        rt_mac.group_playout_delay_us(),
        hw_us + SOLO_LOCAL_MARGIN_US
    );

    // 2. Windows Level-3 local multi-output (Realtek + HDMI, both 21_332 us) must compute
    //    D_group = 21_332 + 48_000 = 69_332 us (>= 65_000 us).
    let win_clock = Arc::new(VClock(AtomicI64::new(t0)));
    let win_cfg = CoreRuntimeConfig::with_defaults(
        HostId::parse(HOST_A).unwrap(),
        "win-node",
        "windows",
    );
    let rt_win = CoreRuntime::new(win_cfg, win_clock.clone()).unwrap();
    rt_win
        .register_local_audio_endpoint_ex(0, true, 48_000, 2, 0, "win::vbus-loopback".into())
        .unwrap();
    rt_win
        .register_local_audio_endpoint_ex(1, false, 48_000, 2, hw_us, "win::realtek".into())
        .unwrap();
    rt_win
        .register_local_audio_endpoint_ex(2, false, 48_000, 2, hw_us, "win::hdmi".into())
        .unwrap();
    rt_win.set_sync_group(2, 0, false).unwrap();
    let expected_win_d_group = hw_us + WINDOWS_WASAPI_LOCAL_MARGIN_US;
    assert_eq!(expected_win_d_group, 69_332);
    assert!(expected_win_d_group >= 65_000);
    assert_eq!(rt_win.group_playout_delay_us(), expected_win_d_group);
    assert!(rt_win.snapshot().audio.sync_group_active);

    // 3. Simulate Windows WASAPI 10 ms (480-frame) Loopback block + 2 ms pump poll delay
    //    + 512-frame double-buffered render callbacks
    //    (dac_output_mono_us = t_render + 10_667 padding + 21_332 post-buffer hw) for 200 callbacks.
    let reg1 = rt_win.endpoint_registration(1).unwrap();
    let reg2 = rt_win.endpoint_registration(2).unwrap();
    let chirp = rt_win.chirp_reference();
    let mut state1 = RtRenderState::new(48_000, &chirp);
    let mut state2 = RtRenderState::new(48_000, &chirp);
    let mut cap_ring = MockRing::new(2);
    let mut local_ring1 = MockRing::new(2);
    let mut local_ring2 = MockRing::new(2);
    let mut out1 = vec![0.0f32; 512 * 2];
    let mut out2 = vec![0.0f32; 512 * 2];
    let mut mda2 = vec![0u8; 8192];

    let mut next_cap_idx = 0i64;
    let mut early_peak1 = 0.0f32;
    let mut late_peak1 = 0.0f32;
    let mut early_peak2 = 0.0f32;
    let mut late_peak2 = 0.0f32;
    let mut last_t_render = t0;

    for cb in 0..200i64 {
        let t_render = t0 + (cb * 512 * 1_000_000) / 48_000;
        last_t_render = t_render;
        // Each 10 ms (480-frame) loopback block at `t_cap` finishes capture after 10 ms
        // and is drained by the 2 ms pump loop (`+12_000 us` total availability latency).
        while t0 + next_cap_idx * 10_000 + 12_000 <= t_render {
            let cap_ts = t0 + next_cap_idx * 10_000;
            win_clock.set(cap_ts + 12_000);
            assert!(cap_ring.push_chunk(
                &stereo_block(0.5, 480),
                480,
                TimestampedRingAnchor {
                    unified_capture_ts_us: cap_ts,
                    ..Default::default()
                }
            ));
            let mut sinks: [(u32, &mut dyn PcmChunkSink); 2] =
                [(1, &mut local_ring1), (2, &mut local_ring2)];
            let rep = rt_win
                .pump_local_capture_multi(0, &mut cap_ring, &mut sinks, &mut mda2)
                .unwrap();
            assert_eq!(rep.group_playout_delay_us, expected_win_d_group);
            next_cap_idx += 1;
        }

        state1.drain_local(&mut local_ring1);
        state2.drain_local(&mut local_ring2);
        let snap = rt_win.clock_reader().snapshot();
        let dac_output_mono_us = t_render + 10_667 + i64::from(hw_us);
        let res1 = state1.render(&mut out1, 512, &snap, dac_output_mono_us, &reg1.atomics);
        let res2 = state2.render(&mut out2, 512, &snap, dac_output_mono_us, &reg2.atomics);
        assert!(
            !res1.underrun,
            "Realtek (slot 1) underran at callback {cb} with D_group={expected_win_d_group}"
        );
        assert!(
            !res2.underrun,
            "HDMI (slot 2) underran at callback {cb} with D_group={expected_win_d_group}"
        );

        let p1 = out1.iter().fold(0.0f32, |m, s| m.max(s.abs()));
        let p2 = out2.iter().fold(0.0f32, |m, s| m.max(s.abs()));
        if (30..60).contains(&cb) {
            early_peak1 = early_peak1.max(p1);
            early_peak2 = early_peak2.max(p2);
        } else if cb >= 160 {
            late_peak1 = late_peak1.max(p1);
            late_peak2 = late_peak2.max(p2);
        }
    }

    let tel1 = rt_win.read_audio_endpoint_telemetry(1).unwrap();
    let tel2 = rt_win.read_audio_endpoint_telemetry(2).unwrap();
    assert_eq!(tel1.underrun_callbacks, 0);
    assert_eq!(tel2.underrun_callbacks, 0);
    assert!(
        early_peak1 > 0.40 && late_peak1 > 0.40,
        "Realtek output must stay audible without decay (early={early_peak1}, late={late_peak1})"
    );
    assert!(
        early_peak2 > 0.40 && late_peak2 > 0.40,
        "HDMI output must stay audible without decay (early={early_peak2}, late={late_peak2})"
    );

    // 4. Verify 5-second shrink hysteresis timer does NOT cause sawtooth shrinkage on D_group.
    win_clock.set(last_t_render + 6_000_000);
    rt_win.refresh_audio_telemetry().unwrap();
    assert_eq!(rt_win.group_playout_delay_us(), expected_win_d_group);
}

#[test]
fn source_only_sync_group_without_local_output_endpoints_sets_snapshot_sync_group_active() {
    use midisplay_audio::SyncPlayoutMode;

    let clock = Arc::new(VClock(AtomicI64::new(400_000_000)));
    let rt = make_rt(HOST_A, &clock);

    // Register ONLY a stereo capture input slot (zero local output endpoints).
    rt.register_local_audio_endpoint_ex(0, true, 48_000, 2, 10_000, "src::tap".into())
        .unwrap();
    assert!(!rt.snapshot().audio.sync_group_active);

    // Entering a multi-output sync group as source-only must immediately publish sync_group_active=true.
    rt.set_sync_group(2, 55_000, false).unwrap();
    assert!(rt.snapshot().audio.sync_group_active);
    assert!(rt.group_playout_delay_us() > 0);
    assert_eq!(
        rt.sync_playout_mode(),
        SyncPlayoutMode::SyncGroupTransitioning
    );

    // Telemetry refresh must keep sync_group_active=true even with zero local output endpoints.
    clock.set(400_100_000);
    rt.refresh_audio_telemetry().unwrap();
    assert!(rt.snapshot().audio.sync_group_active);

    // Returning to Solo (1 output, 0 remote budget) must immediately clear sync_group_active=false.
    rt.set_sync_group(1, 0, false).unwrap();
    assert!(!rt.snapshot().audio.sync_group_active);
    assert_eq!(rt.group_playout_delay_us(), 0);
}
