#![allow(unsafe_code)]

//! C-ABI level end-to-end tests for the Phase 1 audio / clock exports of `midisplay-ffi-c`
//! (real SPSC rings, real anchors, two in-process runtimes acting as two hosts).

use midisplay_core::*;
use std::ffi::{c_void, CString};
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::Arc;
use std::time::Duration;

extern "C" fn clock_cb(user_data: *mut c_void) -> i64 {
    // SAFETY: `user_data` is the address of a heap `AtomicI64` owned by the `Node` that created
    // the runtime and outlives it.
    unsafe { (*(user_data as *const AtomicI64)).load(Ordering::SeqCst) }
}

struct Node {
    handle: *mut MdCoreRuntime,
    clock: Box<AtomicI64>,
    ctx: *const MdAudioRenderContext,
}

// SAFETY: The C ABI handle is designed for cross-thread use (per-function thread contracts are
// honoured by the tests below).
unsafe impl Send for Node {}
// SAFETY: See `Send`.
unsafe impl Sync for Node {}

impl Node {
    fn new(host: &str, start_us: i64) -> Self {
        let clock = Box::new(AtomicI64::new(start_us));
        let host_id = CString::new(host).unwrap();
        let name = CString::new("node").unwrap();
        let os = CString::new("macos").unwrap();
        let cfg = MdCoreConfig {
            abi_version: MD_CORE_ABI_VERSION,
            host_id_utf8: host_id.as_ptr(),
            host_name_utf8: name.as_ptr(),
            os_tag_utf8: os.as_ptr(),
            data_dir_utf8: core::ptr::null(),
            capability_flags: 0,
            discovery_udp_port: 0,
            control_tcp_port: 0,
            bulk_tcp_port: 0,
            media_udp_port: 0,
            agent_auth_level: 0,
            _reserved: [0; 5],
        };
        let cbs = MdCoreCallbacks {
            user_data: &*clock as *const AtomicI64 as *mut c_void,
            now_mono_us_override: Some(clock_cb),
            ..MdCoreCallbacks::default()
        };
        let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
        // SAFETY: `cfg` (with valid C strings) and `cbs` are valid for this call; `handle` is a
        // valid output slot.
        let st = unsafe { md_core_create(&cfg, cbs, &mut handle) };
        assert_eq!(st, MdStatus::MdOk);
        Self {
            handle,
            clock,
            ctx: core::ptr::null(),
        }
    }

    fn set_time(&self, us: i64) {
        self.clock.store(us, Ordering::SeqCst);
    }

    fn register(
        &mut self,
        slot: u32,
        is_input: u8,
        channels: u16,
        hw_us: u32,
    ) -> *const MdAudioCaptureRing {
        let id = CString::new(format!("ep-{slot}")).unwrap();
        let mut ring: *const MdAudioCaptureRing = core::ptr::null();
        let mut ctx: *const MdAudioRenderContext = core::ptr::null();
        // SAFETY: Live handle, valid C string and valid output slots.
        let st = unsafe {
            md_audio_register_local_endpoint(
                self.handle,
                slot,
                is_input,
                48_000,
                channels,
                hw_us,
                id.as_ptr(),
                &mut ring,
                &mut ctx,
            )
        };
        assert_eq!(st, MdStatus::MdOk);
        assert!(!ring.is_null() && !ctx.is_null());
        self.ctx = ctx;
        ring
    }

    fn render(&self, slot: u32, frames: u32, dac_us: i64, out: &mut [f32]) -> MdRenderResult {
        // SAFETY: `ctx` is live and `out` holds `frames * 2` floats.
        unsafe { md_audio_render_mix_f32(self.ctx, slot, out.as_mut_ptr(), frames, dac_us) }
    }

    fn pod(&self) -> MdCoreSnapshotPod {
        let mut pod = MdCoreSnapshotPod::default();
        // SAFETY: Live handle and writable POD.
        let st = unsafe { md_core_read_snapshot_pod(self.handle, &mut pod) };
        assert_eq!(st, MdStatus::MdOk);
        pod
    }
}

impl Drop for Node {
    fn drop(&mut self) {
        // SAFETY: Handle was created by `md_core_create` and is destroyed exactly once.
        unsafe { md_core_destroy(self.handle) };
    }
}

const HOST_A: &str = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
const HOST_B: &str = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";
const NO_SLOT: u32 = 0xFFFF_FFFF;

fn first_audible(out: &[f32], dac_us: i64, thr: f32) -> Option<i64> {
    out.iter()
        .position(|s| s.abs() > thr)
        .map(|i| dac_us + ((i / 2) as i64) * 1_000_000 / 48_000)
}

#[test]
fn ffi_end_to_end_capture_pump_ingest_render_zero_echo_alignment() {
    let t0 = 20_000_000i64;
    let mut a = Node::new(HOST_A, t0);
    let mut b = Node::new(HOST_B, t0);
    let cap_a = a.register(0, 1, 2, 0);
    a.register(1, 0, 2, 12_500);
    b.register(0, 0, 2, 14_200);

    // SAFETY: (all calls below) live handles, valid scalar arguments.
    unsafe {
        assert_eq!(
            md_audio_set_endpoint_user_offset_us(b.handle, 0, 8_800),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_sync_group(a.handle, 2, 45_000, 0),
            MdStatus::MdOk
        );
    }
    assert_eq!(a.pod().header.audio_sync_group_active, 1);

    // Silence before any audio arrives, with `frames_written == frames`.
    let mut out = vec![1.0f32; 480];
    let res = a.render(1, 240, t0, &mut out);
    assert_eq!(res.frames_written, 240);
    assert_eq!(res.underrun_occurred, 0);
    assert!(out.iter().all(|&s| s == 0.0));

    let d_group = 5_000 + 45_000 + 4_000;
    let mut packets: Vec<Vec<u8>> = Vec::new();
    for blk in 0..24i64 {
        let now = t0 + blk * 5_000;
        a.set_time(now + 5_000);
        let val = if blk == 0 { 0.75f32 } else { 0.25 };
        let samples = vec![val; 480];
        // SAFETY: `cap_a` is live; `samples` has 240 stereo frames.
        let pushed = unsafe { md_audio_push_sys_capture_f32(cap_a, samples.as_ptr(), 240, now) };
        assert_eq!(pushed, 240);

        let mut buf = vec![0u8; 4096];
        let mut len = 0usize;
        // SAFETY: Live handle, writable buffer/len.
        let st = unsafe {
            md_audio_pump_local_capture(a.handle, 0, 1, buf.as_mut_ptr(), buf.len(), &mut len)
        };
        assert_eq!(st, MdStatus::MdOk);
        assert_eq!(len, 1000);
        buf.truncate(len);
        packets.push(buf);
    }
    for (i, pkt) in packets.iter().enumerate() {
        let now = t0 + (i as i64) * 5_000 + 8_000;
        b.set_time(now);
        // SAFETY: Live handle; `pkt` is readable for its length.
        let st =
            unsafe { md_audio_ingest_remote_packet(b.handle, 0, pkt.as_ptr(), pkt.len(), now) };
        assert_eq!(st, MdStatus::MdOk, "packet {i}");
    }

    let dac0 = t0 + 20_000;
    let (mut loc_t, mut rem_t) = (None, None);
    let mut a_sync_flag = 0u8;
    for step in 0..60i64 {
        let dac = dac0 + step * 5_000;
        let ra = a.render(1, 240, dac, &mut out);
        a_sync_flag = ra.sync_mode_active;
        if loc_t.is_none() {
            loc_t = first_audible(&out, dac, 0.1);
        }
        let rb = b.render(0, 240, dac, &mut out);
        assert_eq!(rb.frames_written, 240);
        if rem_t.is_none() {
            rem_t = first_audible(&out, dac, 0.1);
        }
        assert!(out.iter().all(|s| s.is_finite() && s.abs() <= 1.0));
    }
    let loc_t = loc_t.expect("local speaker must be audible");
    let rem_t = rem_t.expect("remote speaker must be audible") + 8_800; // + L_cal
    assert_eq!(a_sync_flag, 1);
    let expected = t0 + i64::from(d_group);
    assert!(
        (loc_t - rem_t).abs() <= 5_000,
        "local {loc_t} vs remote {rem_t}"
    );
    assert!(
        (loc_t - expected).abs() <= 7_500,
        "local {loc_t} expected {expected}"
    );
    assert!(
        (rem_t - expected).abs() <= 7_500,
        "remote {rem_t} expected {expected}"
    );

    // A final (empty) pump refreshes RT telemetry into the snapshot POD.
    let mut len = 0usize;
    // SAFETY: Live handle; zero-capacity output (NULL buffer allowed) and writable `len`.
    let st = unsafe {
        md_audio_pump_local_capture(a.handle, 0, NO_SLOT, core::ptr::null_mut(), 0, &mut len)
    };
    assert_eq!(st, MdStatus::MdOk);
    assert_eq!(len, 0);
    let pod = a.pod();
    assert_eq!(pod.header.audio_sync_group_active, 1);
    assert!(pod.header.worst_audio_sync_err_us.abs() <= 8_000);
}

#[test]
fn ffi_calibration_clock_mdc1_tag_and_argument_validation() {
    let t0 = 1_000_000i64;
    let mut a = Node::new(HOST_A, t0);
    a.register(0, 0, 2, 10_000);

    // SAFETY: (all calls below) live handles and valid pointers unless a test asserts otherwise.
    unsafe {
        // Calibration: no session -> -1; armed -> 0 (in progress).
        let (mut d, mut snr) = (0i32, 0f32);
        assert_eq!(
            md_audio_poll_calibration_result(a.handle, &mut d, &mut snr),
            -1
        );
        assert_eq!(
            md_audio_start_chirp_calibration(a.handle, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_poll_calibration_result(a.handle, &mut d, &mut snr),
            0
        );
        assert_eq!(
            md_audio_start_chirp_calibration(a.handle, 9),
            MdStatus::MdErrInvalidArg
        );
        let mic = [0.0f32; 480];
        assert_eq!(
            md_audio_feed_calibration_capture(a.handle, mic.as_ptr(), 0, t0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_feed_calibration_capture(a.handle, core::ptr::null(), 480, t0),
            MdStatus::MdErrInvalidArg
        );
    }

    // Render the armed chirp through the RT path and feed it back as a delayed microphone.
    let mut emitted: Vec<f32> = Vec::new();
    let mut out = vec![0.0f32; 480];
    for step in 0..200i64 {
        a.render(0, 240, t0 + step * 5_000, &mut out);
        emitted.extend(out.chunks_exact(2).map(|f| f[0]));
    }
    assert!(emitted.iter().any(|s| s.abs() > 0.1));
    let delay = 480usize; // 10 ms
    let mut rec = vec![0.0f32; emitted.len()];
    for i in delay..rec.len() {
        rec[i] = emitted[i - delay] * 0.5;
    }
    let (mut d, mut snr) = (0i32, 0f32);
    let mut rc = 0;
    for (k, piece) in rec.chunks(480).enumerate() {
        // SAFETY: Live handle; `piece` holds `piece.len()` floats.
        let st = unsafe {
            md_audio_feed_calibration_capture(
                a.handle,
                piece.as_ptr(),
                piece.len() as u32,
                t0 + (k as i64) * 10_000,
            )
        };
        assert_eq!(st, MdStatus::MdOk);
        // SAFETY: Live handle and writable out values.
        rc = unsafe { md_audio_poll_calibration_result(a.handle, &mut d, &mut snr) };
        if rc != 0 {
            break;
        }
    }
    assert_eq!(rc, 1);
    assert!((d - 10_000).abs() <= 300, "delay {d}");
    assert!(snr >= 8.0);

    // Unified clock facade + probe feed.
    let (mut uni, mut unc) = (0i64, 0u32);
    // SAFETY: Live handle and writable outputs.
    unsafe {
        assert_eq!(
            md_clock_now_unified_us(a.handle, &mut uni, &mut unc),
            MdStatus::MdOk
        );
        assert!((uni - t0).abs() <= 1_000_000);
        assert!((250..=4_000).contains(&unc));
        let gen0 = a.pod().header.generation;
        assert_eq!(
            md_clock_feed_probe(a.handle, t0 - 1_000, t0, t0 + 10, t0 + 1_010, t0 + 1_010),
            MdStatus::MdOk
        );
        assert!(a.pod().header.generation > gen0);
        assert_eq!(
            md_clock_now_unified_us(core::ptr::null_mut(), &mut uni, &mut unc),
            MdStatus::MdErrInvalidArg
        );
    }

    // MDC1 probe: 37 bytes, "MDC1" magic, tag depends on key and `seq` (dst short id).
    let key = [0x11u8; 32];
    let mut f1 = [0u8; 37];
    let mut f2 = [0u8; 37];
    // SAFETY: Live handle; key readable; 37-byte outputs.
    unsafe {
        assert_eq!(
            md_clock_encode_mdc1_probe(
                a.handle,
                1,
                100,
                0,
                0,
                key.as_ptr(),
                key.len(),
                f1.as_mut_ptr()
            ),
            MdStatus::MdOk
        );
        assert_eq!(
            md_clock_encode_mdc1_probe(
                a.handle,
                2,
                100,
                0,
                0,
                key.as_ptr(),
                key.len(),
                f2.as_mut_ptr()
            ),
            MdStatus::MdOk
        );
        assert_eq!(
            md_clock_encode_mdc1_probe(
                a.handle,
                2,
                100,
                0,
                0,
                key.as_ptr(),
                key.len(),
                core::ptr::null_mut()
            ),
            MdStatus::MdErrInvalidArg
        );
    }
    assert_eq!(&f1[..4], b"MDC1");
    assert_eq!(f1[4], 0x00, "PING kind");
    assert_ne!(f1[29..], f2[29..]);

    // MDA1 tag64 helper (golden-independent: equals runtime/crypto HMAC) + argument checks.
    let key = b"k3y";
    let hdr = [0x5au8; 24];
    let payload = [1u8, 2, 3, 4];
    let mut tag = [0u8; 8];
    // SAFETY: All pointers are valid for the stated lengths.
    unsafe {
        assert_eq!(
            md_crypto_compute_mda1_tag64(
                key.as_ptr(),
                key.len(),
                hdr.as_ptr(),
                payload.as_ptr(),
                payload.len(),
                tag.as_mut_ptr()
            ),
            MdStatus::MdOk
        );
        assert_eq!(
            md_crypto_compute_mda1_tag64(
                key.as_ptr(),
                key.len(),
                core::ptr::null(),
                payload.as_ptr(),
                payload.len(),
                tag.as_mut_ptr()
            ),
            MdStatus::MdErrInvalidArg
        );
    }
    assert_eq!(
        tag,
        midisplay_runtime::compute_mda1_tag64(key, &hdr, &payload)
    );
    assert_ne!(tag, [0u8; 8]);

    // Remaining Phase 1 exports reject null handles.
    // SAFETY: Null handles are explicitly supported (`MD_ERR_INVALID_ARG`).
    unsafe {
        assert_eq!(
            md_audio_set_route_gain(core::ptr::null_mut(), 1, 0, 100, 0, 100, 0, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_audio_set_sync_group(core::ptr::null_mut(), 2, 0, 0),
            MdStatus::MdErrInvalidArg
        );
        let mut len = 0usize;
        assert_eq!(
            md_audio_pump_local_capture(
                core::ptr::null_mut(),
                0,
                0,
                core::ptr::null_mut(),
                0,
                &mut len
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_audio_ingest_remote_packet(core::ptr::null_mut(), 0, core::ptr::null(), 0, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_audio_poll_calibration_result(
                core::ptr::null_mut(),
                core::ptr::null_mut(),
                core::ptr::null_mut()
            ),
            -1
        );
    }
    // Bundled AEC3 flag mirrors the cargo feature.
    assert_eq!(
        md_audio_bundled_aec3_enabled(),
        u8::from(cfg!(feature = "bundled-aec3"))
    );
}

#[test]
fn ffi_route_gain_applies_cascaded_software_gain_in_render() {
    let t0 = 5_000_000i64;
    let mut a = Node::new(HOST_A, t0);
    let cap = a.register(0, 1, 2, 0);
    a.register(1, 0, 2, 0);
    let local_short = midisplay_proto::HostId::parse(HOST_A)
        .unwrap()
        .short_id()
        .get();
    // SAFETY: Live handle, scalar arguments.
    unsafe {
        assert_eq!(
            md_audio_set_route_gain(a.handle, local_short, 1, 50, 0, 50, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_sync_group(a.handle, 2, 10_000, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(a.handle, 0, 1, 50, 0, 50, 0, 0),
            MdStatus::MdErrInvalidArg
        );
    }
    for blk in 0..40i64 {
        let now = t0 + blk * 5_000;
        a.set_time(now + 5_000);
        let samples = vec![0.8f32; 480];
        // SAFETY: Live ring; 240 stereo frames.
        unsafe {
            assert_eq!(
                md_audio_push_sys_capture_f32(cap, samples.as_ptr(), 240, now),
                240
            );
        }
        let mut len = 0usize;
        // SAFETY: Live handle; NULL buffer with zero capacity; writable `len`.
        unsafe {
            assert_eq!(
                md_audio_pump_local_capture(a.handle, 0, 1, core::ptr::null_mut(), 0, &mut len),
                MdStatus::MdOk
            );
        }
    }
    let mut out = vec![0.0f32; 480];
    let mut peak = 0.0f32;
    for step in 0..40i64 {
        a.render(1, 240, t0 + 20_000 + step * 5_000, &mut out);
        if step > 15 {
            peak = peak.max(out.iter().fold(0.0f32, |m, s| m.max(s.abs())));
        }
    }
    // 0.8 * (50 % * 50 %) = 0.2
    assert!((peak - 0.2).abs() < 0.02, "peak {peak}");
}

#[test]
fn ffi_concurrent_capture_pump_render_threads_stay_consistent() {
    // Real OS clock for this test (no override callback).
    let host_id = CString::new(HOST_A).unwrap();
    let name = CString::new("rt").unwrap();
    let os = CString::new("macos").unwrap();
    let cfg = MdCoreConfig {
        abi_version: MD_CORE_ABI_VERSION,
        host_id_utf8: host_id.as_ptr(),
        host_name_utf8: name.as_ptr(),
        os_tag_utf8: os.as_ptr(),
        data_dir_utf8: core::ptr::null(),
        capability_flags: 0,
        discovery_udp_port: 0,
        control_tcp_port: 0,
        bulk_tcp_port: 0,
        media_udp_port: 0,
        agent_auth_level: 0,
        _reserved: [0; 5],
    };
    let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
    // SAFETY: Valid config/callbacks/output slot.
    let created = unsafe { md_core_create(&cfg, MdCoreCallbacks::default(), &mut handle) };
    assert_eq!(created, MdStatus::MdOk);
    let mut ring: *const MdAudioCaptureRing = core::ptr::null();
    let mut ctx: *const MdAudioRenderContext = core::ptr::null();
    let mut ctx2: *const MdAudioRenderContext = core::ptr::null();
    let id = CString::new("x").unwrap();
    // SAFETY: Live handle, valid C string/outputs.
    unsafe {
        assert_eq!(
            md_audio_register_local_endpoint(
                handle,
                0,
                1,
                48_000,
                2,
                0,
                id.as_ptr(),
                &mut ring,
                &mut ctx
            ),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_register_local_endpoint(
                handle,
                1,
                0,
                48_000,
                2,
                5_000,
                id.as_ptr(),
                core::ptr::null_mut(),
                &mut ctx2
            ),
            MdStatus::MdOk
        );
        // Idempotent re-registration keeps the same stable pointers.
        let mut ring_again: *const MdAudioCaptureRing = core::ptr::null();
        assert_eq!(
            md_audio_register_local_endpoint(
                handle,
                0,
                1,
                48_000,
                2,
                0,
                id.as_ptr(),
                &mut ring_again,
                &mut ctx2
            ),
            MdStatus::MdOk
        );
        assert_eq!(ring, ring_again);
        assert_eq!(ctx, ctx2);
        assert_eq!(
            md_audio_set_sync_group(handle, 2, 20_000, 0),
            MdStatus::MdOk
        );
    }

    struct P<T>(*const T);
    // SAFETY: Raw handles are shared across threads per the documented ABI thread contracts.
    unsafe impl<T> Send for P<T> {}
    let stop = Arc::new(AtomicBool::new(false));
    let h = P(handle as *const MdCoreRuntime);
    let r = P(ring);
    let c = P(ctx);
    let (stop1, stop2, stop3) = (stop.clone(), stop.clone(), stop.clone());
    let h1 = P(h.0);
    let h2 = P(h.0);

    let capture = std::thread::spawn(move || {
        let r = r;
        let h = h1;
        let mut pushed = 0u64;
        while !stop1.load(Ordering::Relaxed) {
            let mut uni = 0i64;
            // SAFETY: Live handle for the duration of the test (joined before destroy).
            unsafe {
                md_clock_now_unified_us(h.0 as *mut MdCoreRuntime, &mut uni, core::ptr::null_mut());
            }
            let samples = vec![0.25f32; 480];
            // SAFETY: Live ring; 240 stereo frames; this is the only producer thread.
            pushed += u64::from(unsafe {
                md_audio_push_sys_capture_f32(r.0, samples.as_ptr(), 240, uni)
            });
            std::thread::sleep(Duration::from_millis(5));
        }
        pushed
    });
    let pump = std::thread::spawn(move || {
        let h = h2;
        let mut bytes = 0usize;
        let mut buf = vec![0u8; 4096];
        while !stop2.load(Ordering::Relaxed) {
            let mut len = 0usize;
            // SAFETY: Live handle; writable buffer/len.
            let st = unsafe {
                md_audio_pump_local_capture(
                    h.0 as *mut MdCoreRuntime,
                    0,
                    1,
                    buf.as_mut_ptr(),
                    buf.len(),
                    &mut len,
                )
            };
            assert_eq!(st, MdStatus::MdOk);
            bytes += len;
            std::thread::sleep(Duration::from_millis(3));
        }
        bytes
    });
    let render = std::thread::spawn(move || {
        let c = c;
        let mut out = vec![0.0f32; 480];
        let mut rendered = 0u64;
        let mut audible = false;
        while !stop3.load(Ordering::Relaxed) {
            // SAFETY: Live context; `out` holds 240 stereo frames.
            let res = unsafe { md_audio_render_mix_f32(c.0, 1, out.as_mut_ptr(), 240, 0) };
            assert_eq!(res.frames_written, 240);
            assert!(out.iter().all(|s| s.is_finite() && s.abs() <= 1.0));
            audible |= out.iter().any(|s| s.abs() > 0.01);
            rendered += u64::from(res.frames_written);
            std::thread::sleep(Duration::from_millis(5));
        }
        (rendered, audible)
    });
    std::thread::sleep(Duration::from_millis(400));
    stop.store(true, Ordering::Relaxed);
    let pushed = capture.join().unwrap();
    let bytes = pump.join().unwrap();
    let (rendered, _audible) = render.join().unwrap();
    assert!(pushed >= 240 * 10, "capture pushed {pushed}");
    assert!(bytes >= 1000 * 10, "pump packetized {bytes} bytes");
    assert!(rendered >= 240 * 10);
    // SAFETY: Handle was created above and no thread uses it anymore.
    unsafe { md_core_destroy(handle) };
}

fn read_snapshot_capability_flags(handle: *const MdCoreRuntime) -> u64 {
    let mut slice = MdByteSlice::default();
    // SAFETY: Live handle and writable `MdByteSlice`.
    let st = unsafe { md_core_read_snapshot_json(handle, 0, &mut slice) };
    assert_eq!(st, MdStatus::MdOk);
    assert!(!slice.ptr.is_null() && slice.len > 0);
    // SAFETY: `slice` was returned by `md_core_read_snapshot_json` and is valid UTF-8.
    let json = unsafe {
        std::str::from_utf8(core::slice::from_raw_parts(slice.ptr, slice.len))
            .unwrap()
            .to_owned()
    };
    // SAFETY: `slice` is freed exactly once with `md_core_free_slice`.
    unsafe { md_core_free_slice(slice) };

    let key = "\"capability_flags\":";
    let start = json.find(key).expect("capability_flags in snapshot JSON") + key.len();
    let end = json[start..]
        .find(|c: char| !c.is_ascii_digit())
        .map_or(json.len(), |i| start + i);
    json[start..end].parse::<u64>().unwrap()
}

#[test]
fn ffi_opus_capability_feedback_batch_pump_and_redundant_recovery() {
    const CAP_OPUS_BIT: u64 = 1u64 << 8;

    assert_eq!(
        md_audio_bundled_opus_enabled(),
        u8::from(cfg!(feature = "bundled-opus"))
    );

    // Null / invalid pointer validation for Phase 1.5 exports.
    // SAFETY: Null arguments are explicitly checked and return `MD_ERR_INVALID_ARG`.
    unsafe {
        assert_eq!(
            md_audio_set_opus_fallback_enabled(core::ptr::null_mut(), 1),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_audio_report_peer_net_feedback(
                core::ptr::null_mut(),
                0,
                1,
                30,
                15_000,
                1_000_000,
                core::ptr::null_mut(),
            ),
            MdStatus::MdErrInvalidArg
        );
        let mut cnt = 0usize;
        let mut total = 0usize;
        assert_eq!(
            md_audio_pump_local_capture_packets(
                core::ptr::null_mut(),
                0,
                NO_SLOT,
                core::ptr::null_mut(),
                0,
                core::ptr::null_mut(),
                0,
                &mut cnt,
                &mut total,
            ),
            MdStatus::MdErrInvalidArg
        );
    }

    let t0 = 30_000_000i64;
    let mut a = Node::new(HOST_A, t0);
    #[cfg_attr(not(feature = "bundled-opus"), allow(unused_mut, unused_variables))]
    let mut b = Node::new(HOST_B, t0);
    #[cfg_attr(not(feature = "bundled-opus"), allow(unused_variables))]
    let cap_a = a.register(0, 1, 2, 0);
    a.register(1, 0, 2, 10_000);
    b.register(0, 0, 2, 10_000);

    // Bit 8 capability follows `bundled-opus` and `md_audio_set_opus_fallback_enabled`.
    let caps_init = read_snapshot_capability_flags(a.handle);
    if cfg!(feature = "bundled-opus") {
        assert_ne!(caps_init & CAP_OPUS_BIT, 0);
    } else {
        assert_eq!(caps_init & CAP_OPUS_BIT, 0);
    }

    let gen_before = a.pod().header.generation;
    // SAFETY: Live handle.
    unsafe {
        assert_eq!(
            md_audio_set_opus_fallback_enabled(a.handle, 0),
            MdStatus::MdOk
        );
    }
    assert!(a.pod().header.generation > gen_before);
    assert_eq!(read_snapshot_capability_flags(a.handle) & CAP_OPUS_BIT, 0);

    // SAFETY: Live handle.
    unsafe {
        assert_eq!(
            md_audio_set_opus_fallback_enabled(a.handle, 1),
            MdStatus::MdOk
        );
    }
    let caps_restored = read_snapshot_capability_flags(a.handle);
    if cfg!(feature = "bundled-opus") {
        assert_ne!(caps_restored & CAP_OPUS_BIT, 0);
    } else {
        assert_eq!(caps_restored & CAP_OPUS_BIT, 0);
    }

    // Null output pointers rejected on live handle.
    // SAFETY: Live handle, testing invalid NULL output pointers.
    unsafe {
        let mut cnt = 0usize;
        let mut total = 0usize;
        let mut dummy_buf = [0u8; 64];
        assert_eq!(
            md_audio_pump_local_capture_packets(
                a.handle,
                0,
                NO_SLOT,
                dummy_buf.as_mut_ptr(),
                dummy_buf.len(),
                core::ptr::null_mut(),
                1,
                &mut cnt,
                &mut total,
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_audio_pump_local_capture_packets(
                a.handle,
                0,
                NO_SLOT,
                core::ptr::null_mut(),
                0,
                core::ptr::null_mut(),
                0,
                core::ptr::null_mut(),
                &mut total,
            ),
            MdStatus::MdErrInvalidArg
        );
    }

    #[cfg(feature = "bundled-opus")]
    {
        // SAFETY: Live handles.
        unsafe {
            assert_eq!(
                md_audio_set_sync_group(a.handle, 2, 30_000, 0),
                MdStatus::MdOk
            );
        }

        let mut sample_idx = 0usize;
        let mut next_sine_5ms = || -> Vec<f32> {
            let mut s = vec![0.0f32; 240 * 2];
            for f in 0..240 {
                let ph = 2.0 * std::f32::consts::PI * 440.0 * (sample_idx as f32) / 48_000.0;
                let v = 0.5 * ph.sin();
                s[f * 2] = v;
                s[f * 2 + 1] = v;
                sample_idx += 1;
            }
            s
        };

        // 1. Warm up 2 PCM16LE packets via batch pump.
        for blk in 0..2i64 {
            let now = t0 + blk * 5_000;
            a.set_time(now + 5_000);
            let samples = next_sine_5ms();
            // SAFETY: Live capture ring; 240 stereo frames.
            let pushed =
                unsafe { md_audio_push_sys_capture_f32(cap_a, samples.as_ptr(), 240, now) };
            assert_eq!(pushed, 240);
        }
        let mut buf = vec![0u8; 8192];
        let mut lens = [0u16; 8];
        let (mut pkt_count, mut total_bytes) = (0usize, 0usize);
        // SAFETY: Live handle and valid buffers.
        let st = unsafe {
            md_audio_pump_local_capture_packets(
                a.handle,
                0,
                1,
                buf.as_mut_ptr(),
                buf.len(),
                lens.as_mut_ptr(),
                lens.len(),
                &mut pkt_count,
                &mut total_bytes,
            )
        };
        assert_eq!(st, MdStatus::MdOk);
        assert_eq!(pkt_count, 2);
        assert_eq!(total_bytes, 2000);
        assert_eq!(lens[0], 1000);
        assert_eq!(lens[1], 1000);
        for i in 0..2 {
            let pkt = &buf[i * 1000..(i + 1) * 1000];
            // SAFETY: Live handle; valid packet slice.
            let ingest_st = unsafe {
                md_audio_ingest_remote_packet(
                    b.handle,
                    0,
                    pkt.as_ptr(),
                    pkt.len(),
                    t0 + (i as i64) * 5_000 + 8_000,
                )
            };
            assert_eq!(ingest_st, MdStatus::MdOk);
        }

        // 2. Drive 3 s degraded feedback (`35` permille = 3.5% loss, 15 ms jitter) -> Opus (1).
        let mut active_codec = 99u8;
        // SAFETY: Live handle and writable `active_codec`.
        unsafe {
            assert_eq!(
                md_audio_report_peer_net_feedback(
                    a.handle,
                    0,
                    1,
                    35,
                    15_000,
                    t0 + 1_000_000,
                    &mut active_codec,
                ),
                MdStatus::MdOk
            );
            assert_eq!(active_codec, 0);
            assert_eq!(
                md_audio_report_peer_net_feedback(
                    a.handle,
                    0,
                    1,
                    35,
                    15_000,
                    t0 + 4_000_000,
                    &mut active_codec,
                ),
                MdStatus::MdOk
            );
            assert_eq!(active_codec, 1);
        }

        // 3. Push 5 stereo 5 ms blocks and batch-pump all 5 Opus packets in one FFI call.
        for blk in 2..7i64 {
            let now = t0 + blk * 5_000;
            a.set_time(now + 5_000);
            let samples = next_sine_5ms();
            // SAFETY: Live capture ring; 240 stereo frames.
            let pushed =
                unsafe { md_audio_push_sys_capture_f32(cap_a, samples.as_ptr(), 240, now) };
            assert_eq!(pushed, 240);
        }
        // SAFETY: Live handle and valid buffers.
        let st = unsafe {
            md_audio_pump_local_capture_packets(
                a.handle,
                0,
                1,
                buf.as_mut_ptr(),
                buf.len(),
                lens.as_mut_ptr(),
                lens.len(),
                &mut pkt_count,
                &mut total_bytes,
            )
        };
        assert_eq!(st, MdStatus::MdOk);
        assert_eq!(pkt_count, 5);
        let mut opus_pkts: Vec<Vec<u8>> = Vec::with_capacity(5);
        let mut off = 0usize;
        for &l in &lens[..pkt_count] {
            let len = usize::from(l);
            assert!(len > 42 && len < 400, "unexpected Opus packet len {len}");
            let pkt = buf[off..off + len].to_vec();
            assert_eq!(&pkt[..4], b"MDA2");
            assert_eq!(pkt[4] & 0x03, 1, "codec_id must be Opus (1)");
            assert_ne!(pkt[30] & 0x04, 0, "SYNC_FLAG_REDUNDANT_PREV must be set");
            off += len;
            opus_pkts.push(pkt);
        }
        assert_eq!(off, total_bytes);

        // 4. Drop packet #2 and ingest #0, #1, #3, #4 into B (single-loss REDUNDANT_PREV recovery).
        for (i, pkt) in opus_pkts.iter().enumerate() {
            if i == 2 {
                continue;
            }
            let now = t0 + ((i + 2) as i64) * 5_000 + 8_000;
            b.set_time(now);
            // SAFETY: Live handle; valid packet slice.
            let ingest_st = unsafe {
                md_audio_ingest_remote_packet(b.handle, 0, pkt.as_ptr(), pkt.len(), now)
            };
            assert_eq!(ingest_st, MdStatus::MdOk);
        }

        // 5. Render on B and confirm clean audible audio emerges without NaN/clipping.
        let mut out = vec![0.0f32; 480];
        let mut peak = 0.0f32;
        for step in 0..40i64 {
            let dac = t0 + 20_000 + step * 5_000;
            let res = b.render(0, 240, dac, &mut out);
            assert_eq!(res.frames_written, 240);
            assert!(out.iter().all(|s| s.is_finite() && s.abs() <= 1.0));
            for &s in &out {
                peak = peak.max(s.abs());
            }
        }
        assert!(peak > 0.1, "expected audible Opus playback on B, peak={peak}");

        // 6. Report 15 s stable feedback -> switches back to PCM16LE (0) with 2-packet bridge.
        // SAFETY: Live handle and writable `active_codec`.
        unsafe {
            assert_eq!(
                md_audio_report_peer_net_feedback(
                    a.handle,
                    0,
                    1,
                    2,
                    2_000,
                    t0 + 5_000_000,
                    &mut active_codec,
                ),
                MdStatus::MdOk
            );
            assert_eq!(active_codec, 1);
            assert_eq!(
                md_audio_report_peer_net_feedback(
                    a.handle,
                    0,
                    1,
                    2,
                    2_000,
                    t0 + 20_000_000,
                    &mut active_codec,
                ),
                MdStatus::MdOk
            );
            assert_eq!(active_codec, 0);
        }

        let now = t0 + 7 * 5_000;
        a.set_time(now + 5_000);
        let samples = next_sine_5ms();
        // SAFETY: Live capture ring; 240 stereo frames.
        let pushed = unsafe { md_audio_push_sys_capture_f32(cap_a, samples.as_ptr(), 240, now) };
        assert_eq!(pushed, 240);
        // SAFETY: Live handle and valid buffers.
        let st = unsafe {
            md_audio_pump_local_capture_packets(
                a.handle,
                0,
                NO_SLOT,
                buf.as_mut_ptr(),
                buf.len(),
                lens.as_mut_ptr(),
                lens.len(),
                &mut pkt_count,
                &mut total_bytes,
            )
        };
        assert_eq!(st, MdStatus::MdOk);
        assert_eq!(pkt_count, 2);
        assert_eq!(lens[0], 520);
        assert_eq!(lens[1], 1000);
        assert_eq!(total_bytes, 1520);

        let bridge = &buf[..520];
        let cur = &buf[520..1520];
        // SAFETY: Live handle; valid packet slices.
        unsafe {
            assert_eq!(
                md_audio_ingest_remote_packet(b.handle, 0, bridge.as_ptr(), bridge.len(), now + 8_000),
                MdStatus::MdOk
            );
            assert_eq!(
                md_audio_ingest_remote_packet(b.handle, 0, cur.as_ptr(), cur.len(), now + 10_000),
                MdStatus::MdOk
            );
        }
    }
}

#[test]
fn fanout_feeds_multiple_local_outputs_phase_aligned_without_self_echo() {
    let mut a = Node::new(HOST_A, 1_000_000);
    let cap_a = a.register(0, 1, 2, 0);
    let _spk1 = a.register(1, 0, 2, 10_000);
    let _spk2 = a.register(2, 0, 2, 16_000);

    let local_short = midisplay_proto::HostId::parse(HOST_A).unwrap().short_id().get();
    // SAFETY: Live handle and valid registered output slots 1 and 2.
    unsafe {
        assert_eq!(
            md_audio_set_route_gain(a.handle, local_short, 1, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(a.handle, local_short, 2, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
    }

    let t0 = 1_000_000i64;
    let mask = (1u32 << 1) | (1u32 << 2);
    let mut out1 = vec![0.0f32; 240 * 2];
    let mut out2 = vec![0.0f32; 240 * 2];
    let mut first1: Option<i64> = None;
    let mut first2: Option<i64> = None;
    let mut peak1 = 0.0f32;
    let mut peak2 = 0.0f32;

    for i in 0..20i64 {
        let now = t0 + i * 5_000;
        a.set_time(now);
        let amp = if i >= 2 { 0.5f32 } else { 0.0f32 };
        let pcm = [amp; 240 * 2];
        // SAFETY: Live capture ring, 240 stereo frames, and valid handle/output pointer.
        unsafe {
            assert_eq!(md_audio_push_sys_capture_f32(cap_a, pcm.as_ptr(), 240, now), 240);
            let mut mda2_len = 0usize;
            assert_eq!(
                md_audio_pump_local_capture_fanout(a.handle, 0, mask, core::ptr::null_mut(), 0, &mut mda2_len),
                MdStatus::MdOk
            );
        }
        let r1 = a.render(1, 240, now + 10_000, &mut out1);
        let r2 = a.render(2, 240, now + 16_000, &mut out2);
        assert_eq!(r1.underrun_occurred, 0, "spk1 underrun on block {i}");
        assert_eq!(r2.underrun_occurred, 0, "spk2 underrun on block {i}");
        for &s in &out1 {
            peak1 = peak1.max(s.abs());
        }
        for &s in &out2 {
            peak2 = peak2.max(s.abs());
        }
        if first1.is_none() {
            first1 = first_audible(&out1, now + 10_000, 0.05);
        }
        if first2.is_none() {
            first2 = first_audible(&out2, now + 16_000, 0.05);
        }
    }

    assert!(peak1 > 0.25, "primary local speaker silent: peak1={peak1}");
    assert!(peak2 > 0.25, "secondary local speaker silent: peak2={peak2}");
    let t1 = first1.expect("spk1 produced audible audio");
    let t2 = first2.expect("spk2 produced audible audio");
    assert!(
        (t1 - t2).abs() <= 2_000,
        "two local speakers misaligned: t1={t1} t2={t2} diff={}",
        t1 - t2
    );
}

#[test]
fn muted_unrouted_and_dtx_sources_never_report_false_underruns() {
    let mut a = Node::new(HOST_A, 2_000_000);
    let mut b = Node::new(HOST_B, 2_000_000);
    let cap_a = a.register(0, 1, 2, 0);
    let _spk_a = a.register(1, 0, 2, 10_000);
    let cap_b = b.register(0, 1, 2, 0);
    let _spk_b = b.register(1, 0, 2, 10_000);

    let short_a = midisplay_proto::HostId::parse(HOST_A).unwrap().short_id().get();
    let short_b = midisplay_proto::HostId::parse(HOST_B).unwrap().short_id().get();
    let mut pkt_buf = [0u8; 4096];
    let mut out = vec![0.0f32; 240 * 2];

    // 1. Prime both local (slot 0) and remote (slot 1 from host B) on host A's output slot 1.
    // SAFETY: Live handle and valid registered output slot 1.
    unsafe {
        assert_eq!(
            md_audio_set_route_gain(a.handle, short_a, 1, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(a.handle, short_b, 1, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
    }
    let t0 = 2_000_000i64;
    for i in 0..8i64 {
        let now = t0 + i * 5_000;
        a.set_time(now);
        b.set_time(now);
        let pcm = [0.25f32; 240 * 2];
        let mut len_b = 0usize;
        // SAFETY: Live handles/rings and valid stack buffers.
        unsafe {
            assert_eq!(md_audio_push_sys_capture_f32(cap_a, pcm.as_ptr(), 240, now), 240);
            let mut len_a = 0usize;
            assert_eq!(
                md_audio_pump_local_capture(a.handle, 0, 1, core::ptr::null_mut(), 0, &mut len_a),
                MdStatus::MdOk
            );
            assert_eq!(md_audio_push_sys_capture_f32(cap_b, pcm.as_ptr(), 240, now), 240);
            assert_eq!(
                md_audio_pump_local_capture(b.handle, 0, NO_SLOT, pkt_buf.as_mut_ptr(), pkt_buf.len(), &mut len_b),
                MdStatus::MdOk
            );
            if len_b > 0 {
                assert_eq!(
                    md_audio_ingest_remote_packet(a.handle, 1, pkt_buf.as_ptr(), len_b, now + 500),
                    MdStatus::MdOk
                );
            }
        }
        let _ = a.render(1, 240, now + 10_000, &mut out);
    }

    // 2. Unroute / mute local host A on output 1 (simulating remote-only playback) and send a DTX
    //    heartbeat from host B -> after 5 ms fade-out, ZERO false underruns must occur over 40 blocks.
    // SAFETY: Live handle and valid output slot 1.
    unsafe {
        assert_eq!(
            md_audio_set_route_gain(a.handle, short_a, 1, 100, 1, 100, 0, 0),
            MdStatus::MdOk
        );
    }
    let dtx_hdr = midisplay_proto::Mda2FrameHeader {
        // version=2, dtx=true, encrypted=true, channels=2, codec_id=0 (PCM16LE)
        ver_flags_codec: (2u8 << 6) | (1u8 << 5) | (1u8 << 4) | (2u8 << 2),
        stream_kind: pkt_buf[5],
        frame_samples: 0,
        source_host_short_id: short_b,
        seq_num: 999,
        unified_capture_ts_us: t0 + 45_000,
        group_playout_delay_us: 0,
        sync_epoch: 0,
        sync_flags: 0,
        clk_epoch_low8: 0,
        auth_tag64: [0; 8],
    };
    let dtx_bytes = dtx_hdr.encode_to_array();
    // SAFETY: Live handle and valid 40-byte MDA2 DTX header slice.
    unsafe {
        assert_eq!(
            md_audio_ingest_remote_packet(
                a.handle,
                1,
                dtx_bytes.as_ptr(),
                dtx_bytes.len(),
                t0 + 45_500
            ),
            MdStatus::MdOk
        );
    }

    let mut false_underruns = 0u32;
    for i in 10..50i64 {
        let now = t0 + i * 5_000;
        a.set_time(now);
        let res = a.render(1, 240, now + 10_000, &mut out);
        if res.underrun_occurred != 0 {
            false_underruns += 1;
        }
    }
    assert_eq!(
        false_underruns, 0,
        "unrouted local + DTX remote reported {false_underruns} false underruns"
    );
}

#[test]
fn ffi_endpoint_release_reuse_resets_state_and_telemetry_reports_live_counters() {
    let t0 = 40_000_000i64;
    let mut a = Node::new(HOST_A, t0);
    let mut b = Node::new(HOST_B, t0);
    let cap_a = a.register(0, 1, 2, 0);
    b.register(1, 0, 2, 10_000);
    b.register(2, 0, 2, 12_000);

    let short_a = midisplay_proto::HostId::parse(HOST_A)
        .unwrap()
        .short_id()
        .get();
    let short_b = midisplay_proto::HostId::parse(HOST_B)
        .unwrap()
        .short_id()
        .get();
    // SAFETY: Live handles and registered output slots 1 & 2.
    unsafe {
        // Mute local host B on slots 1 & 2 so only remote host A renders.
        assert_eq!(
            md_audio_set_route_gain(b.handle, short_b, 1, 100, 1, 100, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(b.handle, short_b, 2, 100, 1, 100, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(b.handle, short_a, 1, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_set_route_gain(b.handle, short_a, 2, 100, 0, 100, 0, 0),
            MdStatus::MdOk
        );
        // Set SyncGroup on A so packets carry group_playout_delay_us > 0 (precise PTS alignment).
        assert_eq!(
            md_audio_set_sync_group(a.handle, 2, 30_000, 0),
            MdStatus::MdOk
        );
    }

    // 1. Produce 8 packets from A and ingest into B slots 1 & 2 with varying arrival latency (jitter > 0).
    let mut pkts: Vec<Vec<u8>> = Vec::new();
    for i in 0..8i64 {
        let now = t0 + i * 5_000;
        a.set_time(now + 5_000);
        let pcm = [0.5f32; 240 * 2];
        let mut buf = vec![0u8; 4096];
        let mut len = 0usize;
        // SAFETY: Live handles/ring and valid stack buffers.
        unsafe {
            assert_eq!(
                md_audio_push_sys_capture_f32(cap_a, pcm.as_ptr(), 240, now),
                240
            );
            assert_eq!(
                md_audio_pump_local_capture(a.handle, 0, NO_SLOT, buf.as_mut_ptr(), buf.len(), &mut len),
                MdStatus::MdOk
            );
        }
        buf.truncate(len);
        let jitter_extra = if i % 2 == 0 { 2_000 } else { 9_000 };
        let arrival = now + 5_000 + jitter_extra;
        b.set_time(arrival);
        // SAFETY: Live handle and readable packet slice.
        unsafe {
            assert_eq!(
                md_audio_ingest_remote_packet(b.handle, 1, buf.as_ptr(), buf.len(), arrival),
                MdStatus::MdOk
            );
            assert_eq!(
                md_audio_ingest_remote_packet(b.handle, 2, buf.as_ptr(), buf.len(), arrival),
                MdStatus::MdOk
            );
        }
        pkts.push(buf);
    }

    // 2. Render slot 1 through active playback + 2 empty blocks (triggers PLC > 0 while keeping consumed_pts_us).
    let d_group = 5_000 + 30_000 + 4_000;
    let mut out = vec![0.0f32; 240 * 2];
    for step in 0..11i64 {
        let dac = t0 + i64::from(d_group) + step * 5_000;
        let _ = b.render(1, 240, dac, &mut out);
        let _ = b.render(2, 240, dac, &mut out);
    }

    // 3. Inject an older-PTS packet (with a newer seq_num so AdaptiveAudioRx accepts it, while
    //    SyncJitterPlayoutBuffer rejects it via Zero-Ratchet -> late_drops > 0 & remote_enqueue_rejects > 0!).
    let mut late_pkt = pkts[0].clone();
    late_pkt[12..16].copy_from_slice(&99u32.to_be_bytes()); // seq = 99 > 7
    let late_now = t0 + 100_000;
    b.set_time(late_now);
    // SAFETY: Live handle and valid packet slice.
    unsafe {
        assert_eq!(
            md_audio_ingest_remote_packet(b.handle, 1, late_pkt.as_ptr(), late_pkt.len(), late_now),
            MdStatus::MdOk
        );
    }
    let _ = b.render(1, 240, t0 + i64::from(d_group) + 11 * 5_000, &mut out);

    // 4. Verify single-slot and u32::MAX aggregate telemetry!
    let mut t1 = MdAudioEndpointTelemetry::default();
    let mut tall = MdAudioEndpointTelemetry::default();
    // SAFETY: Live handle and writable telemetry structs.
    unsafe {
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, 1, &mut t1),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, u32::MAX, &mut tall),
            MdStatus::MdOk
        );
    }
    assert!(t1.rendered_frames > 0, "rendered_frames must be > 0");
    assert!(t1.plc_frames > 0, "plc_frames must be > 0, got {}", t1.plc_frames);
    assert!(t1.late_drops > 0, "late_drops must be > 0, got {}", t1.late_drops);
    assert!(
        t1.remote_enqueue_rejects > 0,
        "remote_enqueue_rejects must be > 0"
    );
    assert!(t1.jitter_us > 0, "jitter_us must be > 0, got {}", t1.jitter_us);
    assert!(t1.net_p99_us > 0, "net_p99_us must be > 0");
    assert!(t1.rx_packets >= 8, "rx_packets must be >= 8");

    assert!(tall.rendered_frames >= t1.rendered_frames * 2 - 240);
    assert!(tall.plc_frames >= t1.plc_frames);
    assert_eq!(tall.late_drops, t1.late_drops);
    assert!(tall.jitter_us >= t1.jitter_us);
    assert!(tall.rx_packets > t1.rx_packets);

    // 5. Release slot 1 -> telemetry query for released slot returns error; slot 2 still readable.
    // SAFETY: Live handle.
    unsafe {
        assert_eq!(md_audio_release_local_endpoint(b.handle, 1), MdStatus::MdOk);
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, 1, &mut t1),
            MdStatus::MdErrInvalidArg
        );
        let mut t2 = MdAudioEndpointTelemetry::default();
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, 2, &mut t2),
            MdStatus::MdOk
        );
        assert!(t2.rendered_frames > 0);
    }

    // 6. Re-register slot 1 with a new device global_id -> all counters, buffers, and rx_pipelines are clean!
    let new_id = CString::new("ep-1-reassigned").unwrap();
    let mut cap_ring: *const MdAudioCaptureRing = core::ptr::null();
    let mut render_ctx: *const MdAudioRenderContext = core::ptr::null();
    // SAFETY: Live handle, valid C string, and writable out pointers.
    unsafe {
        assert_eq!(
            md_audio_register_local_endpoint(
                b.handle,
                1,
                0,
                48_000,
                2,
                15_000,
                new_id.as_ptr(),
                &mut cap_ring,
                &mut render_ctx
            ),
            MdStatus::MdOk
        );
    }
    let mut t1_clean = MdAudioEndpointTelemetry::default();
    // SAFETY: Live handle and writable telemetry struct.
    unsafe {
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, 1, &mut t1_clean),
            MdStatus::MdOk
        );
    }
    assert_eq!(t1_clean, MdAudioEndpointTelemetry::default());

    // Rendering immediately after reuse emits pure silence (no stale buffered audio).
    out.fill(1.0);
    let r_clean = b.render(1, 240, t0 + 200_000, &mut out);
    assert_eq!(r_clean.underrun_occurred, 0);
    assert!(out.iter().all(|&s| s == 0.0));

    // Old rx_pipelines was cleared, so re-ingesting seq=0 (earlier than old seq=99) succeeds!
    // SAFETY: Live handle and valid packet slice.
    unsafe {
        assert_eq!(
            md_audio_ingest_remote_packet(b.handle, 1, pkts[0].as_ptr(), pkts[0].len(), t0 + 205_000),
            MdStatus::MdOk
        );
        assert_eq!(
            md_audio_read_endpoint_telemetry(b.handle, 1, &mut t1_clean),
            MdStatus::MdOk
        );
    }
    assert_eq!(t1_clean.rx_packets, 1);
    assert_eq!(t1_clean.plc_frames, 0);
    assert_eq!(t1_clean.late_drops, 0);
}
