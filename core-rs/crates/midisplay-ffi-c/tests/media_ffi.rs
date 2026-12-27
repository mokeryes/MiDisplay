//! FFI integration tests for `md_media_receive` (M2 clock probe filtering vs AEAD auth failure).

#![allow(unsafe_code)]

use midisplay_core::{
    md_media_clock_create, md_media_clock_destroy, md_media_create, md_media_destroy,
    md_media_make_probe, md_media_next_sequence, md_media_packet, md_media_public_key,
    md_media_receive, MdMediaClock, MdMediaSession,
};

struct MediaPair {
    sink_sess: *mut MdMediaSession,
    src_sess: *mut MdMediaSession,
    sink_clk: *mut MdMediaClock,
    src_clk: *mut MdMediaClock,
    src_short_id: u32,
}

impl MediaPair {
    fn new(salt_a: [u8; 16], salt_b: [u8; 16]) -> Self {
        let mut pubkey = [0u8; 32];
        // SAFETY: 32-byte writable buffer.
        assert_eq!(unsafe { md_media_public_key(pubkey.as_mut_ptr()) }, 0);
        let pub_hex: String = pubkey.iter().map(|b| format!("{b:02x}")).collect();

        // Swapping (salt_a, salt_b) with the process public key pairs tx/rx keys cleanly.
        // SAFETY: Fixed-size salts and 64-byte hex key.
        let sink_sess = unsafe {
            md_media_create(
                salt_a.as_ptr(),
                salt_b.as_ptr(),
                pub_hex.as_ptr(),
                pub_hex.len(),
            )
        };
        let src_sess = unsafe {
            md_media_create(
                salt_b.as_ptr(),
                salt_a.as_ptr(),
                pub_hex.as_ptr(),
                pub_hex.len(),
            )
        };
        assert!(!sink_sess.is_null());
        assert!(!src_sess.is_null());

        let sink_uuid = b"aaaaaaaa-0000-0000-0000-000000000001";
        let src_uuid = b"bbbbbbbb-0000-0000-0000-000000000002";
        // SAFETY: 36-byte canonical UUIDs.
        let sink_clk = unsafe { md_media_clock_create(sink_uuid.as_ptr(), 1, 0) };
        let src_clk = unsafe { md_media_clock_create(src_uuid.as_ptr(), 2, 1) };
        assert!(!sink_clk.is_null());
        assert!(!src_clk.is_null());

        Self {
            sink_sess,
            src_sess,
            sink_clk,
            src_clk,
            src_short_id: 2,
        }
    }

    fn make_sealed_audio(&self, capture_ts_us: i64) -> [u8; 40 + 960] {
        let mut frame = [0u8; 40 + 960];
        frame[..4].copy_from_slice(b"MDA2");
        frame[4] = 0x98; // v2, encrypted, stereo, PCM16LE
        frame[5] = 0x01; // system audio
        frame[6..8].copy_from_slice(&240u16.to_be_bytes());
        frame[8..12].copy_from_slice(&self.src_short_id.to_be_bytes());
        frame[16..24].copy_from_slice(&capture_ts_us.to_be_bytes());
        frame[40..].fill(0x2a);
        let seq = md_media_next_sequence();
        assert_ne!(seq, 0);
        // SAFETY: Live session and exclusive frame slice.
        assert_eq!(
            unsafe { md_media_packet(self.src_sess, frame.as_mut_ptr(), frame.len(), seq) },
            0
        );
        frame
    }
}

impl Drop for MediaPair {
    fn drop(&mut self) {
        // SAFETY: Owned live handles consumed exactly once.
        unsafe {
            md_media_clock_destroy(self.sink_clk);
            md_media_clock_destroy(self.src_clk);
            md_media_destroy(self.sink_sess);
            md_media_destroy(self.src_sess);
        }
    }
}

#[test]
fn md_media_receive_returns_zero_for_filtered_probes_and_minus7_for_tampered_ciphertext() {
    let pair = MediaPair::new([0x11; 16], [0x22; 16]);
    let mut probe_req = [0u8; 100];
    let mut probe_reply = [0u8; 100];
    let mut scratch = [0u8; 100];

    // Pick a base timestamp far ahead of OsMonotonicClock so `now = c.1.now_us().max(arrival) == arrival`.
    let t0 = 1_000_000_000_000_000i64;

    // 1. First authenticated audio packet from source triggers an outbound probe request (flags = 3).
    let mut audio1 = pair.make_sealed_audio(t0);
    // SAFETY: Live handles and disjoint writable buffers.
    let rc1 = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            audio1.as_mut_ptr(),
            audio1.len(),
            t0,
            probe_req.as_mut_ptr(),
        )
    };
    assert_eq!(rc1, 3, "first audio frame should render + emit probe request");

    // Source receives probe request and produces a sealed probe reply (flags = 2).
    let rc_req = unsafe {
        md_media_receive(
            pair.src_clk,
            pair.src_sess,
            probe_req.as_mut_ptr(),
            probe_req.len(),
            t0 + 100,
            probe_reply.as_mut_ptr(),
        )
    };
    assert_eq!(rc_req, 2);

    // 2. Routine filter #1: `validate_sample` rejects RTT > 500 ms bootstrap cap -> MUST return 0!
    //    (We copy probe_reply? No, replay window rejects duplicate seq, so use this reply directly
    //     at arrival = t0 + 700_000 to trigger validate_sample rejection.)
    let rc_slow = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            probe_reply.as_mut_ptr(),
            probe_reply.len(),
            t0 + 700_000,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(
        rc_slow, 0,
        "authenticated probe reply filtered by high RTT must return 0, not negative"
    );

    // 3. Routine filter #2: `pending` mismatch (send a newer probe overwriting pending, then deliver
    //    an earlier sealed probe reply) -> MUST return 0!
    let t1 = t0 + 1_000_000;
    let mut audio2 = pair.make_sealed_audio(t1);
    let mut probe_req_old = [0u8; 100];
    let rc2 = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            audio2.as_mut_ptr(),
            audio2.len(),
            t1,
            probe_req_old.as_mut_ptr(),
        )
    };
    assert_eq!(rc2, 3);
    let mut probe_reply_old = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.src_clk,
                pair.src_sess,
                probe_req_old.as_mut_ptr(),
                probe_req_old.len(),
                t1 + 100,
                probe_reply_old.as_mut_ptr(),
            )
        },
        2
    );

    // Advance >= 100 ms so sink sends a newer probe request (updating `pending` to t2).
    let t2 = t1 + 200_000;
    let mut audio3 = pair.make_sealed_audio(t2);
    let mut probe_req_new = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                audio3.as_mut_ptr(),
                audio3.len(),
                t2,
                probe_req_new.as_mut_ptr(),
            )
        },
        3
    );

    // Deliver the earlier authenticated reply (`t1 != pending(t2)`): MUST return 0!
    let rc_stale_pending = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            probe_reply_old.as_mut_ptr(),
            probe_reply_old.len(),
            t2 + 50,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(
        rc_stale_pending, 0,
        "authenticated probe reply with stale pending t1 must return 0, not -2/-7"
    );

    // Deliver the matching new reply cleanly to establish a low-RTT (~200 us) baseline.
    let mut probe_reply_new = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.src_clk,
                pair.src_sess,
                probe_req_new.as_mut_ptr(),
                probe_req_new.len(),
                t2 + 100,
                probe_reply_new.as_mut_ptr(),
            )
        },
        2
    );
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                probe_reply_new.as_mut_ptr(),
                probe_reply_new.len(),
                t2 + 210,
                scratch.as_mut_ptr(),
            )
        },
        0
    );

    // 4. Routine filter #3: `window.push(point) == true` (45 ms RTT spike) -> MUST return 0!
    let t3 = t2 + 200_000;
    let mut audio4 = pair.make_sealed_audio(t3);
    let mut probe_req_spike = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                audio4.as_mut_ptr(),
                audio4.len(),
                t3,
                probe_req_spike.as_mut_ptr(),
            )
        },
        3
    );
    let mut probe_reply_spike = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.src_clk,
                pair.src_sess,
                probe_req_spike.as_mut_ptr(),
                probe_req_spike.len(),
                t3 + 1_000,
                probe_reply_spike.as_mut_ptr(),
            )
        },
        2
    );
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                probe_reply_spike.as_mut_ptr(),
                probe_reply_spike.len(),
                t3 + 45_010,
                scratch.as_mut_ptr(),
            )
        },
        0,
        "authenticated probe reply rejected by RTT spike window must return 0"
    );

    // 5. Routine filter #4: `HullSolveResult::Discontinuity` (+50 ms offset jump) -> MUST return 0!
    let t4 = t3 + 200_000;
    let mut audio5 = pair.make_sealed_audio(t4);
    let mut probe_req_disc = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                audio5.as_mut_ptr(),
                audio5.len(),
                t4,
                probe_req_disc.as_mut_ptr(),
            )
        },
        3
    );
    let mut probe_reply_disc = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.src_clk,
                pair.src_sess,
                probe_req_disc.as_mut_ptr(),
                probe_req_disc.len(),
                t4 + 50_000 + 100,
                probe_reply_disc.as_mut_ptr(),
            )
        },
        2
    );
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                probe_reply_disc.as_mut_ptr(),
                probe_reply_disc.len(),
                t4 + 210,
                scratch.as_mut_ptr(),
            )
        },
        0,
        "authenticated probe reply hitting HullSolveResult::Discontinuity must return 0"
    );

    // 6. Tampered ciphertext on audio packet AND probe packet MUST strictly return -7!
    let mut tampered_audio = pair.make_sealed_audio(t4 + 500_000);
    tampered_audio[60] ^= 0x80;
    let rc_bad_audio = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            tampered_audio.as_mut_ptr(),
            tampered_audio.len(),
            t4 + 500_000,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(rc_bad_audio, -7, "tampered audio ciphertext must return -7");

    // Generate a fresh sealed probe reply and flip a ciphertext byte before delivering it.
    let t5 = t4 + 600_000;
    let mut audio6 = pair.make_sealed_audio(t5);
    let mut probe_req_tamper = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                audio6.as_mut_ptr(),
                audio6.len(),
                t5,
                probe_req_tamper.as_mut_ptr(),
            )
        },
        3
    );
    let mut tampered_probe = [0u8; 100];
    assert_eq!(
        unsafe {
            md_media_receive(
                pair.src_clk,
                pair.src_sess,
                probe_req_tamper.as_mut_ptr(),
                probe_req_tamper.len(),
                t5 + 100,
                tampered_probe.as_mut_ptr(),
            )
        },
        2
    );
    tampered_probe[50] ^= 0x01;
    let rc_bad_probe = unsafe {
        md_media_receive(
            pair.sink_clk,
            pair.sink_sess,
            tampered_probe.as_mut_ptr(),
            tampered_probe.len(),
            t5 + 210,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(rc_bad_probe, -7, "tampered probe ciphertext must return -7");
}

#[test]
fn md_media_make_probe_rejects_invalid_arguments() {
    let pair = MediaPair::new([0x31; 16], [0x32; 16]);
    let valid_uuid = b"aaaaaaaa-0000-0000-0000-000000000001";
    let bad_uuid = b"zzzzzzzz-0000-0000-0000-000000000001";
    let non_utf8 = [0xffu8; 36];
    let mut out = [0u8; 100];

    // SAFETY: Testing explicit null/argument validation paths.
    unsafe {
        assert_eq!(
            md_media_make_probe(
                std::ptr::null(),
                valid_uuid.as_ptr(),
                1,
                0,
                out.as_mut_ptr()
            ),
            -1
        );
        assert_eq!(
            md_media_make_probe(pair.sink_sess, std::ptr::null(), 1, 0, out.as_mut_ptr()),
            -1
        );
        assert_eq!(
            md_media_make_probe(
                pair.sink_sess,
                valid_uuid.as_ptr(),
                1,
                0,
                std::ptr::null_mut()
            ),
            -1
        );
        assert_eq!(
            md_media_make_probe(pair.sink_sess, valid_uuid.as_ptr(), 1, 4, out.as_mut_ptr()),
            -1
        );
        assert_eq!(
            md_media_make_probe(pair.sink_sess, valid_uuid.as_ptr(), 0, 0, out.as_mut_ptr()),
            -1
        );
        assert_eq!(
            md_media_make_probe(pair.sink_sess, bad_uuid.as_ptr(), 1, 0, out.as_mut_ptr()),
            -1
        );
        assert_eq!(
            md_media_make_probe(pair.sink_sess, non_utf8.as_ptr(), 1, 0, out.as_mut_ptr()),
            -1
        );
    }
}

#[test]
fn md_media_make_probe_roundtrip_replay_isolation_and_non_m2_open() {
    let mut pubkey = [0u8; 32];
    // SAFETY: 32-byte writable buffer.
    assert_eq!(unsafe { md_media_public_key(pubkey.as_mut_ptr()) }, 0);
    let pub_hex: String = pubkey.iter().map(|b| format!("{b:02x}")).collect();

    let salt_a = [0x41u8; 16];
    let salt_b = [0x42u8; 16];
    // SAFETY: Fixed-size salts and 64-byte hex key.
    let sess_a = unsafe {
        md_media_create(
            salt_a.as_ptr(),
            salt_b.as_ptr(),
            pub_hex.as_ptr(),
            pub_hex.len(),
        )
    };
    let sess_b = unsafe {
        md_media_create(
            salt_b.as_ptr(),
            salt_a.as_ptr(),
            pub_hex.as_ptr(),
            pub_hex.len(),
        )
    };
    assert!(!sess_a.is_null());
    assert!(!sess_b.is_null());

    let uuid_a = b"11111111-2222-3333-4444-555555555551";
    let uuid_b = b"11111111-2222-3333-4444-555555555552";
    // SAFETY: 36-byte canonical UUIDs.
    let clock_a = unsafe { md_media_clock_create(uuid_a.as_ptr(), 1, 0) };
    let clock_b = unsafe { md_media_clock_create(uuid_b.as_ptr(), 2, 1) };
    assert!(!clock_a.is_null());
    assert!(!clock_b.is_null());

    let t0 = 2_000_000_000_000_000i64;
    let mut probe = [0u8; 100];
    // SAFETY: Live session, 36-byte UUID, 100-byte writable frame buffer.
    assert_eq!(
        unsafe { md_media_make_probe(sess_a, uuid_a.as_ptr(), 1, 0, probe.as_mut_ptr()) },
        0
    );
    assert_eq!(&probe[..4], b"MDA2");
    assert_eq!(probe[5], 0xfe);
    assert_eq!(probe[6], 1);
    assert_eq!(probe[7], 0);
    assert_ne!(
        &probe[64..100],
        uuid_a.as_slice(),
        "probe payload must be encrypted and must not expose plaintext UUID"
    );

    let mut replay_probe = probe;
    let mut reply = [0u8; 100];
    let mut scratch = [0u8; 100];

    // Receiver B opens active probe and produces a 100B kind=2 reply without delivering audio.
    let rc_b = unsafe {
        md_media_receive(
            clock_b,
            sess_b,
            probe.as_mut_ptr(),
            probe.len(),
            t0,
            reply.as_mut_ptr(),
        )
    };
    assert_eq!(rc_b, 2);

    // Replaying the same probe must be rejected by the dedicated 0xfe replay window (-7).
    let rc_replay = unsafe {
        md_media_receive(
            clock_b,
            sess_b,
            replay_probe.as_mut_ptr(),
            replay_probe.len(),
            t0 + 10,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(rc_replay, -7);

    // Audio sequence 1 must remain completely untouched by md_media_make_probe.
    let mut audio = [0u8; 40 + 960];
    audio[..4].copy_from_slice(b"MDA2");
    audio[4] = 0x98;
    audio[5] = 0x01;
    audio[6..8].copy_from_slice(&240u16.to_be_bytes());
    audio[8..12].copy_from_slice(&1u32.to_be_bytes());
    audio[16..24].copy_from_slice(&t0.to_be_bytes());
    audio[40..].fill(0x55);
    assert_eq!(
        unsafe { md_media_packet(sess_a, audio.as_mut_ptr(), audio.len(), 1) },
        0
    );
    let rc_audio = unsafe {
        md_media_receive(
            clock_b,
            sess_b,
            audio.as_mut_ptr(),
            audio.len(),
            t0 + 50,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(rc_audio & 1, 1, "audio seq=1 must open and render cleanly");

    // Returning B's kind=2 reply to A (with no tracked path / pending == None) returns 0 cleanly.
    let rc_a = unsafe {
        md_media_receive(
            clock_a,
            sess_a,
            reply.as_mut_ptr(),
            reply.len(),
            t0 + 100,
            scratch.as_mut_ptr(),
        )
    };
    assert_eq!(rc_a, 0);

    // Non-M2 receiver path: md_media_packet(..., sequence=0) opens the 0xfe kind=1 probe cleanly.
    let mut probe2 = [0u8; 100];
    assert_eq!(
        unsafe { md_media_make_probe(sess_a, uuid_a.as_ptr(), 1, 0, probe2.as_mut_ptr()) },
        0
    );
    assert_eq!(
        unsafe { md_media_packet(sess_b, probe2.as_mut_ptr(), probe2.len(), 0) },
        0
    );
    assert_eq!(probe2[5], 0xfe);
    assert_eq!(probe2[6], 1);
    assert_eq!(probe2[7], 0);
    assert_eq!(&probe2[64..100], uuid_a.as_slice());

    // SAFETY: Destroy owned live handles exactly once.
    unsafe {
        md_media_clock_destroy(clock_a);
        md_media_clock_destroy(clock_b);
        md_media_destroy(sess_a);
        md_media_destroy(sess_b);
    }
}

#[test]
fn md_media_make_probe_is_thread_safe_across_concurrent_senders() {
    #[derive(Clone, Copy)]
    struct SharedSession(*const MdMediaSession);
    impl SharedSession {
        fn as_ptr(self) -> *const MdMediaSession {
            self.0
        }
    }
    // SAFETY: `MdMediaSession` wraps `MediaChannel` which is Send + Sync and `md_media_make_probe`
    // only borrows `&MdMediaSession`.
    unsafe impl Send for SharedSession {}
    unsafe impl Sync for SharedSession {}

    let pair = MediaPair::new([0x51; 16], [0x52; 16]);
    let shared = SharedSession(pair.src_sess);
    let uuid = *b"bbbbbbbb-0000-0000-0000-000000000002";

    const THREADS: usize = 8;
    const PER_THREAD: usize = 16;

    let mut handles = Vec::with_capacity(THREADS);
    for _ in 0..THREADS {
        let sess = shared;
        handles.push(std::thread::spawn(move || {
            let mut frames = Vec::with_capacity(PER_THREAD);
            for _ in 0..PER_THREAD {
                let mut frame = [0u8; 100];
                // SAFETY: Session outlives all spawned threads; buffers are local and valid.
                let rc = unsafe {
                    md_media_make_probe(sess.as_ptr(), uuid.as_ptr(), 2, 1, frame.as_mut_ptr())
                };
                assert_eq!(rc, 0);
                frames.push(frame);
            }
            frames
        }));
    }

    let mut all_frames = Vec::with_capacity(THREADS * PER_THREAD);
    for h in handles {
        all_frames.extend(h.join().expect("sender thread must not panic"));
    }
    assert_eq!(all_frames.len(), THREADS * PER_THREAD);

    // Every concurrently produced probe must have a distinct sequence and open cleanly on peer.
    let mut reply = [0u8; 100];
    let base_t = 3_000_000_000_000_000i64;
    for (idx, frame) in all_frames.iter_mut().enumerate() {
        let rc = unsafe {
            md_media_receive(
                pair.sink_clk,
                pair.sink_sess,
                frame.as_mut_ptr(),
                frame.len(),
                base_t + idx as i64,
                reply.as_mut_ptr(),
            )
        };
        assert_eq!(rc, 2, "concurrent probe #{idx} failed peer verification");
    }
}
