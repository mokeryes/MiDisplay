//! Phase 1.5 bundled pure C99 `libopus` 5 ms CELT & adaptive codec pipeline verification tests
//! (RUST_CORE_SPEC §5.7.3).

#[cfg(feature = "bundled-opus")]
use midisplay_audio::{
    MDA2_MAX_PACKET_BYTES, OPUS_LOOKAHEAD_SAMPLES, OPUS_MAX_BITRATE_BPS, OPUS_MAX_FRAME_BYTES,
    OPUS_MIN_BITRATE_BPS,
};
use midisplay_audio::{
    decode_mda2_opus_payload, encode_mda2_opus_packet, opus_decoder_state_size,
    opus_encoder_state_size, ActiveAudioCodec, AdaptiveAudioRx, AdaptiveAudioTx,
    AdaptiveCodecSelector, CodecError, OpusCeltCodec, OpusCeltDecoder, OpusCeltEncoder, OpusError,
    PcmCodec, VerFlagsCodec, CODEC_ID_OPUS, CODEC_ID_PCM16LE, OPUS_ALGO_DELAY_US,
    OPUS_DEFAULT_BITRATE_BPS, OPUS_FRAME_SAMPLES_5MS, OPUS_SWITCH_DOWN_HOLD_US,
    OPUS_SWITCH_UP_HOLD_US, SAMPLE_RATE_HZ, STREAM_KIND_HOST_SYSTEM_AUDIO,
    SYNC_FLAG_REDUNDANT_PREV, SYNC_FLAG_SYNC_VALID,
};
use midisplay_proto::Mda2FrameHeader;
use std::f64::consts::PI;

fn make_base_mda2_header(
    channels: u8,
    codec_id: u8,
    dtx: bool,
    sync_flags: u8,
    seq_num: u32,
    ts_us: i64,
) -> Mda2FrameHeader {
    let vfc = VerFlagsCodec {
        version: 2,
        dtx,
        encrypted: true,
        channels,
        codec_id,
    };
    Mda2FrameHeader {
        ver_flags_codec: vfc.to_byte(),
        stream_kind: STREAM_KIND_HOST_SYSTEM_AUDIO,
        frame_samples: OPUS_FRAME_SAMPLES_5MS as u16,
        source_host_short_id: 0x0A0B_0C0D,
        seq_num,
        unified_capture_ts_us: ts_us,
        group_playout_delay_us: 45_000,
        sync_epoch: 7,
        sync_flags,
        clk_epoch_low8: 1,
        auth_tag64: [0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88],
    }
}

fn generate_sine_interleaved(
    freq_hz: f64,
    amplitude: f64,
    channels: usize,
    start_frame: usize,
    num_frames: usize,
) -> Vec<f32> {
    let mut out = Vec::with_capacity(num_frames * channels);
    for f in 0..num_frames {
        let t = ((start_frame + f) as f64) / f64::from(SAMPLE_RATE_HZ);
        let s_l = (amplitude * (2.0 * PI * freq_hz * t).sin()) as f32;
        out.push(s_l);
        if channels == 2 {
            // Slight phase offset on R channel so stereo decorrelation is exercised too.
            let s_r = (amplitude * (2.0 * PI * freq_hz * t + 0.35).sin()) as f32;
            out.push(s_r);
        }
    }
    out
}

/// Computes the exact second-order discrete-time notch residual for a single pure sinusoid
/// `f0` at sample rate `fs`:
///   `r[n] = x[n] - 2*cos(w0)*x[n-1] + x[n-2]`, normalized by `2*(1 - cos(w0))`?
/// Note: for a pure sine `A*sin(w0*n + phi)`, `x[n] - 2*cos(w0)*x[n-1] + x[n-2]` is identically `0`.
/// For a step click of height `delta` at `n0`, `|r[n0]| = |delta|`.
/// Returning `max |r[n]|` directly measures sample-domain click amplitude relative to full scale (`1.0 = 0 dBFS`).
#[cfg(feature = "bundled-opus")]
fn sine_second_order_notch_max_residual(samples: &[f32], freq_hz: f64) -> (f64, usize) {
    let w0 = 2.0 * PI * freq_hz / f64::from(SAMPLE_RATE_HZ);
    let coeff = 2.0 * w0.cos();
    let mut max_res = 0.0_f64;
    let mut max_idx = 0usize;
    for i in 2..samples.len() {
        let res = (f64::from(samples[i]) - coeff * f64::from(samples[i - 1])
            + f64::from(samples[i - 2]))
        .abs();
        if res > max_res {
            max_res = res;
            max_idx = i;
        }
    }
    (max_res, max_idx)
}

#[cfg(feature = "bundled-opus")]
fn pearson_correlation(a: &[f32], b: &[f32]) -> f64 {
    assert_eq!(a.len(), b.len());
    let n = a.len() as f64;
    let mean_a = a.iter().map(|&x| f64::from(x)).sum::<f64>() / n;
    let mean_b = b.iter().map(|&x| f64::from(x)).sum::<f64>() / n;
    let mut num = 0.0_f64;
    let mut den_a = 0.0_f64;
    let mut den_b = 0.0_f64;
    for (&x, &y) in a.iter().zip(b.iter()) {
        let da = f64::from(x) - mean_a;
        let db = f64::from(y) - mean_b;
        num += da * db;
        den_a += da * da;
        den_b += db * db;
    }
    num / (den_a.sqrt() * den_b.sqrt())
}

#[test]
fn opus_codec_descriptor_constants() {
    let stereo = OpusCeltCodec::system_stereo_5ms();
    assert_eq!(stereo.codec_id(), CODEC_ID_OPUS);
    assert_eq!(stereo.frame_samples(), 240);
    assert_eq!(stereo.channels(), 2);
    assert_eq!(stereo.bitrate_bps(), OPUS_DEFAULT_BITRATE_BPS);
    assert_eq!(stereo.algo_delay_us(), OPUS_ALGO_DELAY_US);

    let mono = OpusCeltCodec::mono_5ms();
    assert_eq!(mono.codec_id(), CODEC_ID_OPUS);
    assert_eq!(mono.channels(), 1);
}

#[test]
fn mda2_opus_packet_framing_and_malformed_rejection() {
    let cur = [0xECu8, 0x11, 0x22, 0x33, 0x44, 0x55];
    let prev = [0xECu8, 0xAA, 0xBB, 0xCC];
    let mut buf = [0u8; 256];

    // 1. REDUNDANT_PREV with prev_opus present.
    let hdr_red = make_base_mda2_header(
        2,
        CODEC_ID_OPUS,
        false,
        SYNC_FLAG_SYNC_VALID | SYNC_FLAG_REDUNDANT_PREV,
        42,
        1_000_000,
    );
    let len = encode_mda2_opus_packet(&hdr_red, &cur, Some(&prev), &mut buf).unwrap();
    assert_eq!(len, Mda2FrameHeader::WIRE_SIZE + 2 + cur.len() + prev.len());
    let (dec_hdr, dec_cur, dec_prev) = decode_mda2_opus_payload(&buf[..len]).unwrap();
    assert_eq!(dec_hdr, hdr_red);
    assert_eq!(dec_cur, &cur);
    assert_eq!(dec_prev, Some(&prev[..]));

    // 2. REDUNDANT_PREV set with prev_opus = None.
    let len_no_prev = encode_mda2_opus_packet(&hdr_red, &cur, None, &mut buf).unwrap();
    assert_eq!(len_no_prev, Mda2FrameHeader::WIRE_SIZE + 2 + cur.len());
    let (_, dec_cur2, dec_prev2) = decode_mda2_opus_payload(&buf[..len_no_prev]).unwrap();
    assert_eq!(dec_cur2, &cur);
    assert_eq!(dec_prev2, None);

    // 3. Without REDUNDANT_PREV flag.
    let hdr_single =
        make_base_mda2_header(2, CODEC_ID_OPUS, false, SYNC_FLAG_SYNC_VALID, 43, 1_005_000);
    let len_single = encode_mda2_opus_packet(&hdr_single, &cur, Some(&prev), &mut buf).unwrap();
    assert_eq!(len_single, Mda2FrameHeader::WIRE_SIZE + cur.len());
    let (_, dec_cur3, dec_prev3) = decode_mda2_opus_payload(&buf[..len_single]).unwrap();
    assert_eq!(dec_cur3, &cur);
    assert_eq!(dec_prev3, None);

    // 4. DTX empty payload.
    let hdr_dtx = make_base_mda2_header(2, CODEC_ID_OPUS, true, SYNC_FLAG_SYNC_VALID, 44, 2_000_000);
    let len_dtx = encode_mda2_opus_packet(&hdr_dtx, &[], None, &mut buf).unwrap();
    assert_eq!(len_dtx, Mda2FrameHeader::WIRE_SIZE);
    let (_, dtx_cur, dtx_prev) = decode_mda2_opus_payload(&buf[..len_dtx]).unwrap();
    assert!(dtx_cur.is_empty());
    assert!(dtx_prev.is_none());

    // 5. Malformed packets must be strictly rejected.
    // 5a. Truncated header.
    assert!(matches!(
        decode_mda2_opus_payload(&buf[..20]),
        Err(CodecError::BufferTooShort { .. })
    ));
    // 5b. Bad magic.
    let mut bad_magic = buf[..len].to_vec();
    bad_magic[0] = b'X';
    assert!(matches!(
        decode_mda2_opus_payload(&bad_magic),
        Err(CodecError::InvalidMagic(_))
    ));
    // 5c. Unencrypted MDA2 (E=0).
    let mut unenc = buf[..len].to_vec();
    unenc[4] &= !(1 << 4);
    assert_eq!(
        decode_mda2_opus_payload(&unenc),
        Err(CodecError::UnencryptedMda2Rejected)
    );
    // 5d. Wrong codec ID (PCM16LE instead of OPUS).
    let mut wrong_codec = buf[..len].to_vec();
    wrong_codec[4] = (wrong_codec[4] & !0x03) | CODEC_ID_PCM16LE;
    assert_eq!(
        decode_mda2_opus_payload(&wrong_codec),
        Err(CodecError::UnsupportedCodec(CODEC_ID_PCM16LE))
    );
    // 5e. REDUNDANT_PREV truncated cur_len prefix (only 1 byte payload).
    assert!(matches!(
        decode_mda2_opus_payload(&buf[..Mda2FrameHeader::WIRE_SIZE + 1]),
        Err(CodecError::InvalidPayloadLength { .. })
    ));
    // 5f. REDUNDANT_PREV cur_len == 0.
    let mut zero_len = buf[..len].to_vec();
    zero_len[Mda2FrameHeader::WIRE_SIZE] = 0;
    zero_len[Mda2FrameHeader::WIRE_SIZE + 1] = 0;
    assert!(matches!(
        decode_mda2_opus_payload(&zero_len),
        Err(CodecError::InvalidPayloadLength { .. })
    ));
    // 5g. REDUNDANT_PREV cur_len overflows packet length.
    let mut overflow_len = buf[..len].to_vec();
    overflow_len[Mda2FrameHeader::WIRE_SIZE] = 0x01;
    overflow_len[Mda2FrameHeader::WIRE_SIZE + 1] = 0x00;
    assert!(matches!(
        decode_mda2_opus_payload(&overflow_len),
        Err(CodecError::InvalidPayloadLength { .. })
    ));
}

#[test]
fn adaptive_codec_selector_hysteresis_and_gates() {
    let mut sel = AdaptiveCodecSelector::with_local_support(true, true, true);
    assert_eq!(sel.active_codec(), ActiveAudioCodec::Pcm16Le);
    assert_eq!(sel.algo_delay_us(), 0);

    // Degraded for 2.999 s -> must NOT switch yet.
    assert_eq!(sel.observe_network(1_000_000, 2.5, 4_000), ActiveAudioCodec::Pcm16Le);
    assert_eq!(
        sel.observe_network(1_000_000 + OPUS_SWITCH_UP_HOLD_US - 1, 2.5, 4_000),
        ActiveAudioCodec::Pcm16Le
    );

    // Mid-window recovery resets the 3 s switch-up timer.
    assert_eq!(sel.observe_network(4_000_000, 1.0, 8_000), ActiveAudioCodec::Pcm16Le);
    assert_eq!(sel.observe_network(5_000_000, 0.0, 15_000), ActiveAudioCodec::Pcm16Le);
    assert_eq!(
        sel.observe_network(5_000_000 + OPUS_SWITCH_UP_HOLD_US - 1_000, 0.0, 15_000),
        ActiveAudioCodec::Pcm16Le
    );

    // Reaches full 3 s sustained jitter > 12 ms -> switches to OpusCelt5ms.
    assert_eq!(
        sel.observe_network(5_000_000 + OPUS_SWITCH_UP_HOLD_US, 0.0, 15_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(sel.algo_delay_us(), OPUS_ALGO_DELAY_US);

    // Stable for 10 s, then a single jitter spike to 7 ms resets the 15 s timer.
    assert_eq!(
        sel.observe_network(10_000_000, 0.1, 2_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        sel.observe_network(20_000_000, 0.1, 2_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        sel.observe_network(21_000_000, 0.1, 7_000),
        ActiveAudioCodec::OpusCelt5ms
    );

    // Restart clean 15 s window at t = 22 s.
    assert_eq!(
        sel.observe_network(22_000_000, 0.2, 3_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        sel.observe_network(22_000_000 + OPUS_SWITCH_DOWN_HOLD_US - 1, 0.2, 3_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    assert_eq!(
        sel.observe_network(22_000_000 + OPUS_SWITCH_DOWN_HOLD_US, 0.2, 3_000),
        ActiveAudioCodec::Pcm16Le
    );
    assert_eq!(sel.algo_delay_us(), 0);

    // Switch up again, then test immediate gate fallback when opus_fallback_enabled or peer_cap_opus turns false.
    assert_eq!(sel.observe_network(50_000_000, 5.0, 20_000), ActiveAudioCodec::Pcm16Le);
    assert_eq!(
        sel.observe_network(50_000_000 + OPUS_SWITCH_UP_HOLD_US, 5.0, 20_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    sel.set_opus_fallback_enabled(false);
    assert_eq!(sel.active_codec(), ActiveAudioCodec::Pcm16Le);
    assert_eq!(sel.observe_network(60_000_000, 10.0, 30_000), ActiveAudioCodec::Pcm16Le);

    sel.set_opus_fallback_enabled(true);
    assert_eq!(sel.observe_network(70_000_000, 5.0, 20_000), ActiveAudioCodec::Pcm16Le);
    assert_eq!(
        sel.observe_network(70_000_000 + OPUS_SWITCH_UP_HOLD_US, 5.0, 20_000),
        ActiveAudioCodec::OpusCelt5ms
    );
    sel.set_peer_cap_opus(false);
    assert_eq!(sel.active_codec(), ActiveAudioCodec::Pcm16Le);

    // Local bundled_opus == false must stay locked to PCM16LE.
    let mut no_local = AdaptiveCodecSelector::with_local_support(false, true, true);
    assert_eq!(
        no_local.observe_network(0, 10.0, 30_000),
        ActiveAudioCodec::Pcm16Le
    );
    assert_eq!(
        no_local.observe_network(10_000_000, 10.0, 30_000),
        ActiveAudioCodec::Pcm16Le
    );
}

#[cfg(not(feature = "bundled-opus"))]
#[test]
fn non_bundled_opus_stubs_fail_cleanly_and_pcm16_pipeline_works() {
    assert!(!OpusCeltEncoder::is_bundled());
    assert!(!OpusCeltDecoder::is_bundled());
    assert_eq!(
        OpusCeltEncoder::new(2, OPUS_DEFAULT_BITRATE_BPS).err(),
        Some(OpusError::NotBundled)
    );
    assert_eq!(OpusCeltDecoder::new(2).err(), Some(OpusError::NotBundled));
    assert_eq!(opus_encoder_state_size(2), Err(OpusError::NotBundled));
    assert_eq!(opus_decoder_state_size(2), Err(OpusError::NotBundled));

    // AdaptiveAudioTx/Rx still operate cleanly in PCM16LE mode without bundled-opus.
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    assert!(!tx.is_opus_available());

    let pcm = generate_sine_interleaved(440.0, 0.5, 2, 0, OPUS_FRAME_SAMPLES_5MS);
    let hdr = make_base_mda2_header(2, CODEC_ID_PCM16LE, false, SYNC_FLAG_SYNC_VALID, 0, 100_000);
    // Even if caller asks for Opus, TX stays safely on PCM16LE.
    let pkts = tx
        .encode_frame(&hdr, ActiveAudioCodec::OpusCelt5ms, &pcm)
        .unwrap();
    assert_eq!(pkts.len(), 1);
    assert_eq!(pkts.as_slice()[0].codec, ActiveAudioCodec::Pcm16Le);
    let decoded = rx.decode_packet(pkts.as_slice()[0].as_slice()).unwrap();
    assert_eq!(decoded.len(), 1);
    assert_eq!(decoded.as_slice()[0].frame_samples, 240);
}

#[cfg(feature = "bundled-opus")]
#[test]
fn bundled_opus_celt_5ms_stereo_and_mono_roundtrip_and_plc() {
    assert!(OpusCeltEncoder::is_bundled());
    assert!(OpusCeltDecoder::is_bundled());
    assert!(opus_encoder_state_size(2).unwrap() > 0);
    assert!(opus_decoder_state_size(2).unwrap() > 0);

    // Invalid configs must fail cleanly.
    assert_eq!(
        OpusCeltEncoder::new(0, OPUS_DEFAULT_BITRATE_BPS).err(),
        Some(OpusError::InvalidConfig)
    );
    assert_eq!(
        OpusCeltEncoder::new(3, OPUS_DEFAULT_BITRATE_BPS).err(),
        Some(OpusError::InvalidConfig)
    );
    assert_eq!(
        OpusCeltEncoder::new(2, OPUS_MIN_BITRATE_BPS - 1).err(),
        Some(OpusError::InvalidConfig)
    );
    assert_eq!(
        OpusCeltEncoder::new(2, OPUS_MAX_BITRATE_BPS + 1).err(),
        Some(OpusError::InvalidConfig)
    );
    assert_eq!(OpusCeltDecoder::new(0).err(), Some(OpusError::InvalidConfig));

    for &(channels, expected_toc) in &[(2u8, 0xECu8), (1u8, 0xE8u8)] {
        let mut enc = OpusCeltEncoder::new(channels, OPUS_DEFAULT_BITRATE_BPS).unwrap();
        let mut dec = OpusCeltDecoder::new(channels).unwrap();
        assert_eq!(enc.channels(), channels);
        assert_eq!(dec.channels(), channels);
        assert_eq!(enc.lookahead_samples(), OPUS_LOOKAHEAD_SAMPLES);

        let num_frames = 40usize;
        let ch = usize::from(channels);
        let input = generate_sine_interleaved(440.0, 0.5, ch, 0, num_frames * OPUS_FRAME_SAMPLES_5MS);
        let mut output = Vec::with_capacity(input.len());
        let mut pkt_buf = [0u8; OPUS_MAX_FRAME_BYTES];
        let mut pcm_out = [0.0f32; OPUS_FRAME_SAMPLES_5MS * 2];
        let mut sizes = Vec::with_capacity(num_frames);

        for f in 0..num_frames {
            if f == 20 {
                enc.set_bitrate(OPUS_MIN_BITRATE_BPS).unwrap();
                assert_eq!(enc.bitrate_bps(), OPUS_MIN_BITRATE_BPS);
            }
            let start = f * OPUS_FRAME_SAMPLES_5MS * ch;
            let frame = &input[start..start + OPUS_FRAME_SAMPLES_5MS * ch];
            let nbytes = enc.encode_5ms(frame, &mut pkt_buf).unwrap();
            assert_eq!(pkt_buf[0], expected_toc, "RFC 6716 5 ms FB CELT TOC mismatch");
            assert!(
                (20..=150).contains(&nbytes),
                "unexpected 5ms CELT packet size: {nbytes} B"
            );
            sizes.push(nbytes);

            let decoded_samples = dec.decode_5ms(&pkt_buf[..nbytes], &mut pcm_out).unwrap();
            assert_eq!(decoded_samples, OPUS_FRAME_SAMPLES_5MS * ch);
            output.extend_from_slice(&pcm_out[..decoded_samples]);
        }

        // Compare steady-state region (skip first 4 frames of encoder warmup) aligned by 120-sample lookahead.
        let skip_frames = 4 * OPUS_FRAME_SAMPLES_5MS;
        let cmp_frames = (num_frames - 6) * OPUS_FRAME_SAMPLES_5MS;
        let ref_slice = &input[skip_frames * ch..(skip_frames + cmp_frames) * ch];
        let dec_slice = &output
            [(skip_frames + OPUS_LOOKAHEAD_SAMPLES) * ch..(skip_frames + OPUS_LOOKAHEAD_SAMPLES + cmp_frames) * ch];
        let corr = pearson_correlation(ref_slice, dec_slice);
        assert!(
            corr > 0.99,
            "channels={channels} roundtrip correlation too low: {corr:.6}"
        );

        // Verify PLC produces finite, non-denormal continuation audio.
        let plc_samples = dec.decode_plc_5ms(&mut pcm_out).unwrap();
        assert_eq!(plc_samples, OPUS_FRAME_SAMPLES_5MS * ch);
        for &s in &pcm_out[..plc_samples] {
            assert!(s.is_finite());
            assert!(s == 0.0 || s.abs() >= 1.0e-20, "denormal leaked from PLC: {s:e}");
        }

        // Verify wrong TOC is rejected.
        let mut bad_toc_pkt = [0u8; 32];
        bad_toc_pkt[0] = expected_toc ^ 0x04;
        assert!(matches!(
            dec.decode_5ms(&bad_toc_pkt, &mut pcm_out),
            Err(OpusError::DecodeFailed(_))
        ));
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn adaptive_tx_rx_throughput_loss_recovery_and_zero_click_transitions() {
    for &freq_hz in &[440.0_f64, 1_000.0_f64] {
        let channels = 2usize;
        let total_input_frames = 60usize; // 300 ms
        // Schedule:
        //   0..15  (75 ms)  : PCM16LE
        //  15..45  (150 ms) : Opus 5ms CELT + REDUNDANT_PREV (drop single packets at f=22, 31, 40)
        //  45..60  (75 ms)  : PCM16LE
        let dropped_frames = [22usize, 31usize, 40usize];

        let mut tx = AdaptiveAudioTx::new(channels as u8, OPUS_DEFAULT_BITRATE_BPS).unwrap();
        let mut rx_lossy = AdaptiveAudioRx::new(channels as u8).unwrap();
        let mut rx_clean = AdaptiveAudioRx::new(channels as u8).unwrap();

        let input_all = generate_sine_interleaved(
            freq_hz,
            0.5,
            channels,
            0,
            total_input_frames * OPUS_FRAME_SAMPLES_5MS,
        );

        let mut clean_out_l = Vec::new();
        let mut clean_out_r = Vec::new();
        let mut lossy_out_l = Vec::new();
        let mut lossy_out_r = Vec::new();
        let mut lossy_timestamps: Vec<(i64, u16)> = Vec::new();

        let mut opus_wire_bytes_total = 0usize;
        let mut opus_packet_count = 0usize;
        let mut recovered_count = 0usize;

        for f in 0..total_input_frames {
            let target = if (15..45).contains(&f) {
                ActiveAudioCodec::OpusCelt5ms
            } else {
                ActiveAudioCodec::Pcm16Le
            };
            let start = f * OPUS_FRAME_SAMPLES_5MS * channels;
            let frame_pcm = &input_all[start..start + OPUS_FRAME_SAMPLES_5MS * channels];
            let ts_us = 10_000_000 + (f as i64) * 5_000;
            let base_hdr = make_base_mda2_header(
                channels as u8,
                target.codec_id(),
                false,
                SYNC_FLAG_SYNC_VALID,
                0,
                ts_us,
            );

            let encoded = tx.encode_frame(&base_hdr, target, frame_pcm).unwrap();
            if f == 45 {
                // Opus -> PCM16LE transition must emit 120-frame bridge + 240-frame current.
                assert_eq!(encoded.len(), 2);
                assert_eq!(encoded.as_slice()[0].header.frame_samples, 120);
                assert_eq!(encoded.as_slice()[1].header.frame_samples, 240);
            } else {
                assert_eq!(encoded.len(), 1);
            }

            for pkt in encoded.iter() {
                if pkt.codec == ActiveAudioCodec::OpusCelt5ms {
                    opus_wire_bytes_total += pkt.len;
                    opus_packet_count += 1;
                    assert!(pkt.len < 512, "Opus + REDUNDANT_PREV packet exceeded budget: {} B", pkt.len);
                }

                // Clean receiver sees every packet.
                let dec_clean = rx_clean.decode_packet(pkt.as_slice()).unwrap();
                for df in dec_clean.iter() {
                    for s in df.pcm().chunks_exact(2) {
                        clean_out_l.push(s[0]);
                        clean_out_r.push(s[1]);
                    }
                }

                // Lossy receiver drops the designated single packets.
                if dropped_frames.contains(&f) {
                    continue;
                }
                let dec_lossy = rx_lossy.decode_packet(pkt.as_slice()).unwrap();
                for df in dec_lossy.iter() {
                    if df.recovered_from_redundant {
                        recovered_count += 1;
                    }
                    lossy_timestamps.push((df.unified_capture_ts_us, df.frame_samples));
                    for s in df.pcm().chunks_exact(2) {
                        lossy_out_l.push(s[0]);
                        lossy_out_r.push(s[1]);
                    }
                }

                // Feed duplicate packet to verify idempotent drop (0 frames emitted).
                let dup = rx_lossy.decode_packet(pkt.as_slice()).unwrap();
                assert!(dup.is_empty(), "duplicate packet must emit 0 frames");
            }
        }

        // 1. Throughput reduction >= 73% vs 1000 B MDA2 PCM16LE.
        let avg_opus_bytes = (opus_wire_bytes_total as f64) / (opus_packet_count as f64);
        let reduction_pct = (1.0 - avg_opus_bytes / (MDA2_MAX_PACKET_BYTES as f64)) * 100.0;
        assert!(
            reduction_pct >= 73.0,
            "freq={freq_hz}: throughput reduction {reduction_pct:.2}% < 73% (avg={avg_opus_bytes:.1} B)"
        );

        // 2. Exact sample count conservation (zero lost/duplicated samples across both transitions + losses).
        let expected_total_samples = total_input_frames * OPUS_FRAME_SAMPLES_5MS;
        assert_eq!(clean_out_l.len(), expected_total_samples);
        assert_eq!(lossy_out_l.len(), expected_total_samples);
        assert_eq!(recovered_count, dropped_frames.len());

        // 3. Exact continuous acoustic timestamps (zero drift/offset across PCM16LE <-> Opus).
        for w in lossy_timestamps.windows(2) {
            let (ts0, n0) = w[0];
            let (ts1, _) = w[1];
            let expected_step_us = (i64::from(n0) * 1_000_000) / i64::from(SAMPLE_RATE_HZ);
            assert_eq!(
                ts1 - ts0,
                expected_step_us,
                "timestamp discontinuity between {w:?}"
            );
        }

        // 4. Single-packet loss recovery must be bit-identical to the zero-loss reference stream!
        let max_loss_diff = clean_out_l
            .iter()
            .zip(lossy_out_l.iter())
            .map(|(a, b)| (a - b).abs())
            .fold(0.0_f32, f32::max);
        assert!(
            max_loss_diff <= 1.0e-6,
            "freq={freq_hz}: single-packet loss recovery diverged from zero-loss stream: max_diff={max_loss_diff:e}"
        );

        // 5. Second-order notch click residual across the ENTIRE timeline (PCM16 -> Opus -> Loss -> PCM16)
        // must be strictly < -60 dBFS (< 0.001)!
        let (max_res_l, idx_l) = sine_second_order_notch_max_residual(&lossy_out_l, freq_hz);
        let (max_res_r, idx_r) = sine_second_order_notch_max_residual(&lossy_out_r, freq_hz);
        let (max_res, max_idx) = if max_res_l >= max_res_r {
            (max_res_l, idx_l)
        } else {
            (max_res_r, idx_r)
        };
        let res_dbfs = 20.0 * max_res.max(1.0e-12).log10();
        eprintln!(
            "[opus_adaptive] freq={freq_hz:.0}Hz avg_pkt={avg_opus_bytes:.1}B reduction={reduction_pct:.2}% max_notch_residual={max_res:.6} ({res_dbfs:.2} dBFS) at sample {max_idx} (frame {:.1})",
            (max_idx as f64) / 240.0
        );
        assert!(
            max_res < 0.001,
            "freq={freq_hz}: click residual {res_dbfs:.2} dBFS ({max_res:.6}) exceeded -60 dBFS threshold"
        );
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn adaptive_rx_handles_burst_loss_gracefully() {
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    let input = generate_sine_interleaved(440.0, 0.4, 2, 0, 20 * OPUS_FRAME_SAMPLES_5MS);

    let mut saw_recovered_after_burst = false;
    for f in 0..20usize {
        let start = f * OPUS_FRAME_SAMPLES_5MS * 2;
        let frame = &input[start..start + OPUS_FRAME_SAMPLES_5MS * 2];
        let hdr = make_base_mda2_header(2, CODEC_ID_OPUS, false, SYNC_FLAG_SYNC_VALID, 0, f as i64 * 5_000);
        let pkts = tx
            .encode_frame(&hdr, ActiveAudioCodec::OpusCelt5ms, frame)
            .unwrap();
        // Drop 3 consecutive packets (f = 8, 9, 10).
        if (8..=10).contains(&f) {
            continue;
        }
        let dec = rx.decode_packet(pkts.as_slice()[0].as_slice()).unwrap();
        if f == 11 {
            assert_eq!(dec.len(), 2);
            assert!(dec.as_slice()[0].recovered_from_redundant);
            saw_recovered_after_burst = true;
        }
        for df in dec.iter() {
            for &s in df.pcm() {
                assert!(s.is_finite());
            }
        }
    }
    assert!(saw_recovered_after_burst);
}

#[cfg(feature = "bundled-opus")]
#[test]
fn l4_regression_opus_to_pcm_dropped_bridge_no_hermite_spike() {
    // P1-2a: When switching Opus -> PCM16LE, dropping the 120-frame bridge packet creates
    // `gap == 2`; RX must NOT extrapolate across the 2.5 ms gap with Hermite slope decay.
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    let input = generate_sine_interleaved(4_000.0, 0.5, 2, 0, 12 * OPUS_FRAME_SAMPLES_5MS);

    for f in 0..12usize {
        let start = f * OPUS_FRAME_SAMPLES_5MS * 2;
        let frame = &input[start..start + OPUS_FRAME_SAMPLES_5MS * 2];
        let target = if f < 8 {
            ActiveAudioCodec::OpusCelt5ms
        } else {
            ActiveAudioCodec::Pcm16Le
        };
        let hdr = make_base_mda2_header(2, target.codec_id(), false, SYNC_FLAG_SYNC_VALID, 0, f as i64 * 5_000);
        let pkts = tx.encode_frame(&hdr, target, frame).unwrap();
        if f == 8 {
            // Switch-back emits [120-frame bridge, 240-frame current]; drop the bridge!
            assert_eq!(pkts.len(), 2);
            let dec = rx.decode_packet(pkts.as_slice()[1].as_slice()).unwrap();
            assert_eq!(dec.len(), 1);
            let peak = dec.as_slice()[0]
                .pcm()
                .iter()
                .map(|s| s.abs())
                .fold(0.0_f32, f32::max);
            assert!(
                peak <= 0.52,
                "dropped Opus->PCM bridge produced Hermite spike: peak={peak:.4}"
            );
        } else {
            for p in pkts.iter() {
                let _ = rx.decode_packet(p.as_slice()).unwrap();
            }
        }
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn l4_regression_pcm_to_opus_dropped_first_two_packets_recovers_full_frames() {
    // P1-2b: When switching PCM16LE -> Opus and dropping the first 2 Opus packets (`gap == 3`),
    // RX must recover full 240-frame `prev_opus` + full 240-frame `cur_opus` without stale Hermite.
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    let input = generate_sine_interleaved(1_000.0, 0.5, 2, 0, 12 * OPUS_FRAME_SAMPLES_5MS);

    for f in 0..12usize {
        let start = f * OPUS_FRAME_SAMPLES_5MS * 2;
        let frame = &input[start..start + OPUS_FRAME_SAMPLES_5MS * 2];
        let target = if f < 4 {
            ActiveAudioCodec::Pcm16Le
        } else {
            ActiveAudioCodec::OpusCelt5ms
        };
        let hdr = make_base_mda2_header(2, target.codec_id(), false, SYNC_FLAG_SYNC_VALID, 0, f as i64 * 5_000);
        let pkts = tx.encode_frame(&hdr, target, frame).unwrap();
        if f == 4 || f == 5 {
            // Drop first 2 Opus packets right at the PCM16LE -> Opus boundary (`gap == 3` at f == 6).
            continue;
        }
        let dec = rx.decode_packet(pkts.as_slice()[0].as_slice()).unwrap();
        if f == 6 {
            assert_eq!(dec.len(), 2, "expected recovered prev_opus + cur_opus");
            assert!(dec.as_slice()[0].recovered_from_redundant);
            assert_eq!(dec.as_slice()[0].frame_samples, OPUS_FRAME_SAMPLES_5MS as u16);
            assert_eq!(dec.as_slice()[1].frame_samples, OPUS_FRAME_SAMPLES_5MS as u16);
            assert_eq!(
                dec.as_slice()[1].unified_capture_ts_us - dec.as_slice()[0].unified_capture_ts_us,
                5_000
            );
            for df in dec.iter() {
                let peak = df.pcm().iter().map(|s| s.abs()).fold(0.0_f32, f32::max);
                assert!(peak <= 0.65, "unexpected boundary spike peak={peak:.4}");
            }
        }
    }
}

#[cfg(feature = "bundled-opus")]
#[test]
fn l4_regression_dtx_advances_seq_and_corrupt_prev_falls_back_to_plc() {
    // P2-1: DTX heartbeats advance `last_decoded_seq` so wake-up frame is not misclassified as loss.
    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    let mut tx = AdaptiveAudioTx::new(2, OPUS_DEFAULT_BITRATE_BPS).unwrap();
    let input = generate_sine_interleaved(440.0, 0.4, 2, 0, 8 * OPUS_FRAME_SAMPLES_5MS);

    let f0 = &input[..OPUS_FRAME_SAMPLES_5MS * 2];
    let hdr0 = make_base_mda2_header(2, CODEC_ID_OPUS, false, SYNC_FLAG_SYNC_VALID, 0, 0);
    let pkts0 = tx.encode_frame(&hdr0, ActiveAudioCodec::OpusCelt5ms, f0).unwrap();
    let dec0 = rx.decode_packet(pkts0.as_slice()[0].as_slice()).unwrap();
    assert_eq!(dec0.len(), 1);
    assert_eq!(rx.last_decoded_seq(), Some(0));

    // Send a DTX heartbeat with seq=1.
    let dtx_hdr = make_base_mda2_header(2, CODEC_ID_OPUS, true, SYNC_FLAG_SYNC_VALID, 1, 5_000);
    let mut dtx_buf = [0u8; 64];
    let dtx_len = encode_mda2_opus_packet(&dtx_hdr, &[], None, &mut dtx_buf).unwrap();
    let dtx_dec = rx.decode_packet(&dtx_buf[..dtx_len]).unwrap();
    assert!(dtx_dec.is_empty());
    assert_eq!(rx.last_decoded_seq(), Some(1));

    // Wake-up packet with seq=2 must produce exactly 1 frame (not spurious loss recovery).
    tx.set_next_seq(2);
    let f2 = &input[2 * OPUS_FRAME_SAMPLES_5MS * 2..3 * OPUS_FRAME_SAMPLES_5MS * 2];
    let hdr2 = make_base_mda2_header(2, CODEC_ID_OPUS, false, SYNC_FLAG_SYNC_VALID, 2, 10_000);
    let pkts2 = tx.encode_frame(&hdr2, ActiveAudioCodec::OpusCelt5ms, f2).unwrap();
    let dec2 = rx.decode_packet(pkts2.as_slice()[0].as_slice()).unwrap();
    assert_eq!(dec2.len(), 1);
    assert!(!dec2.as_slice()[0].is_plc);
    assert!(!dec2.as_slice()[0].recovered_from_redundant);

    // P2-2: Corrupted `prev_opus` on `gap == 2` must fall back to PLC and still decode `cur_opus`.
    tx.set_next_seq(4);
    let f4 = &input[4 * OPUS_FRAME_SAMPLES_5MS * 2..5 * OPUS_FRAME_SAMPLES_5MS * 2];
    let hdr4 = make_base_mda2_header(2, CODEC_ID_OPUS, false, SYNC_FLAG_SYNC_VALID, 4, 20_000);
    let pkts4 = tx.encode_frame(&hdr4, ActiveAudioCodec::OpusCelt5ms, f4).unwrap();
    let (h4, cur4, _prev4) = decode_mda2_opus_payload(pkts4.as_slice()[0].as_slice()).unwrap();
    let corrupt_prev = [0x00u8, 0xFF, 0xAA]; // invalid TOC byte -> fails Opus decode
    let mut bad_prev_pkt = [0u8; 512];
    let bad_len = encode_mda2_opus_packet(&h4, cur4, Some(&corrupt_prev), &mut bad_prev_pkt).unwrap();
    let dec4 = rx.decode_packet(&bad_prev_pkt[..bad_len]).unwrap();
    assert_eq!(dec4.len(), 2);
    assert!(dec4.as_slice()[0].is_plc);
    assert!(!dec4.as_slice()[0].recovered_from_redundant);
    assert!(!dec4.as_slice()[1].is_plc);
    assert_eq!(dec4.as_slice()[1].seq_num, 4);
    assert_eq!(rx.last_decoded_seq(), Some(4));
}

#[test]
fn adaptive_rx_handles_peer_sequence_restart_while_filtering_local_reorders() {
    use midisplay_audio::encode_mda2_pcm16_packet;

    let mut rx = AdaptiveAudioRx::new(2).unwrap();
    let pcm = generate_sine_interleaved(440.0, 0.4, 2, 0, OPUS_FRAME_SAMPLES_5MS);
    let mut pkt = [0u8; 40 + 960];

    // Advance stream up to seq = 500.
    for seq in [0u32, 1, 250, 500] {
        let hdr = make_base_mda2_header(
            2,
            CODEC_ID_PCM16LE,
            false,
            SYNC_FLAG_SYNC_VALID,
            seq,
            10_000_000 + i64::from(seq) * 5_000,
        );
        let len = encode_mda2_pcm16_packet(&hdr, &pcm, &mut pkt).unwrap();
        let dec = rx.decode_packet(&pkt[..len]).unwrap();
        assert_eq!(dec.len(), 1);
        assert_eq!(dec.as_slice()[0].seq_num, seq);
    }
    assert_eq!(rx.last_decoded_seq(), Some(500));

    // Duplicate (seq=500) and small out-of-order (seq=498, diff=-2) must still be filtered.
    for stale_seq in [500u32, 498, 450] {
        let hdr = make_base_mda2_header(
            2,
            CODEC_ID_PCM16LE,
            false,
            SYNC_FLAG_SYNC_VALID,
            stale_seq,
            10_000_000 + i64::from(stale_seq) * 5_000,
        );
        let len = encode_mda2_pcm16_packet(&hdr, &pcm, &mut pkt).unwrap();
        let dec = rx.decode_packet(&pkt[..len]).unwrap();
        assert!(dec.is_empty(), "stale seq={stale_seq} should be filtered");
    }
    assert_eq!(rx.last_decoded_seq(), Some(500));

    // Peer restarts from seq = 0 -> must immediately reset and decode cleanly!
    for restart_seq in 0..4u32 {
        let hdr = make_base_mda2_header(
            2,
            CODEC_ID_PCM16LE,
            false,
            SYNC_FLAG_SYNC_VALID,
            restart_seq,
            12_600_000 + i64::from(restart_seq) * 5_000,
        );
        let len = encode_mda2_pcm16_packet(&hdr, &pcm, &mut pkt).unwrap();
        let dec = rx.decode_packet(&pkt[..len]).unwrap();
        assert_eq!(dec.len(), 1, "restarted seq={restart_seq} must decode");
        assert_eq!(dec.as_slice()[0].seq_num, restart_seq);
    }
    assert_eq!(rx.last_decoded_seq(), Some(3));

    // Small-seq peer restart (seq=3 -> seq=0) with >500 ms forward timestamp jump also resets!
    let restart2_hdr = make_base_mda2_header(
        2,
        CODEC_ID_PCM16LE,
        false,
        SYNC_FLAG_SYNC_VALID,
        0,
        14_000_000,
    );
    let len = encode_mda2_pcm16_packet(&restart2_hdr, &pcm, &mut pkt).unwrap();
    let dec = rx.decode_packet(&pkt[..len]).unwrap();
    assert_eq!(dec.len(), 1);
    assert_eq!(dec.as_slice()[0].seq_num, 0);
    assert_eq!(rx.last_decoded_seq(), Some(0));
}
