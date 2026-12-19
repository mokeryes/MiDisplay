//! L4 Frozen C99 FFI Boundary (`libmidisplay_core.a` / `midisplay_core.lib`).
//!
//! All `extern "C"` entry points are wrapped in `ffi_guard!` (`catch_unwind`)
//! so Rust panics can never unwind across the C ABI boundary.

#![allow(unsafe_code)]

pub mod os_clock;
pub mod rt;
pub mod types;

use core::ffi::{c_char, CStr};
use midisplay_clock::{ClockReader, MonotonicClockSource};
use midisplay_proto::{
    AgentAuthLevel, CapabilityFlags, HostId, MdIntentKind as ProtoIntentKind, PORT_BULK_TCP,
    PORT_CONTROL_TCP, PORT_DISCOVERY_UDP, PORT_MEDIA_UDP,
};
use midisplay_runtime::{
    CalibrationPoll, CoreRuntime, CoreRuntimeConfig, MdSpscAudioRing, PcmChunkSink,
    RtEndpointAtomics, RtRenderState, RuntimeError, RuntimeIntent, TimestampedRingAnchor,
    MAX_AUDIO_ENDPOINTS,
};
use os_clock::{HostOverrideClock, OsMonotonicClock};
use std::collections::BTreeMap;
use std::ffi::CString;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};

/// Forces the linker to keep `midisplay_audio::Aec3Processor` (and thereby the `md_aec3_*`
/// C++ symbols when `bundled-aec3` is enabled) inside the static library.
#[used]
static AEC3_LINK_ANCHOR: fn() -> bool = midisplay_runtime::aec3_link_anchor;

/// Forces the linker to keep `midisplay_audio::OpusCeltEncoder` / `OpusCeltDecoder` (and
/// thereby the `md_opus_*` C symbols when `bundled-opus` is enabled) inside the static library.
#[used]
static OPUS_LINK_ANCHOR: fn() -> bool = midisplay_runtime::opus_link_anchor;

pub use types::*;

/// Opaque runtime handle exposed over C ABI.
pub struct MdCoreRuntime {
    runtime: CoreRuntime,
    callbacks: MdCoreCallbacks,
    render_ctx: Box<MdAudioRenderContext>,
    /// Stable (boxed) capture-ring handles, one per registered endpoint slot.
    capture_rings: Mutex<BTreeMap<u32, Box<MdAudioCaptureRing>>>,
}

/// Opaque handle to a lock-free audio capture ring.
pub struct MdAudioCaptureRing {
    ring: *const MdSpscAudioRing,
    clock: ClockReader,
    atomics: Arc<RtEndpointAtomics>,
}

// SAFETY: The handle is immutable after creation; `ring` addresses a heap SPSC ring owned by
// the `CoreRuntime` that also owns this handle, and the producer-side discipline (single host
// capture thread) is part of the documented C contract.
unsafe impl Send for MdAudioCaptureRing {}
// SAFETY: See `Send` above; all shared state is atomics or the lock-free `ClockReader`.
unsafe impl Sync for MdAudioCaptureRing {}

/// Opaque handle to a lock-free RT audio render context.
pub struct MdAudioRenderContext {
    slots: rt::RtRenderSlots,
}

macro_rules! ffi_guard {
    ($cbs:expr, $fallback:expr, $body:block) => {{
        match catch_unwind(AssertUnwindSafe(|| $body)) {
            Ok(val) => val,
            Err(payload) => {
                let msg = if let Some(s) = payload.downcast_ref::<&str>() {
                    *s
                } else if let Some(s) = payload.downcast_ref::<String>() {
                    s.as_str()
                } else {
                    "unknown panic across C FFI boundary"
                };
                emit_log($cbs, 3, "ffi", msg);
                $fallback
            }
        }
    }};
}

fn emit_log(cbs: Option<&MdCoreCallbacks>, level: u8, domain: &str, msg: &str) {
    let Some(cb) = cbs else {
        return;
    };
    let Some(log_fn) = cb.on_log else {
        return;
    };
    if let (Ok(c_dom), Ok(c_msg)) = (CString::new(domain), CString::new(msg)) {
        log_fn(cb.user_data, level, c_dom.as_ptr(), c_msg.as_ptr());
    }
}

fn notify_snapshot(cbs: &MdCoreCallbacks, generation: u64) {
    if let Some(cb) = cbs.on_snapshot_changed {
        cb(cbs.user_data, generation);
    }
}

fn map_runtime_error(err: &RuntimeError) -> MdStatus {
    match err {
        RuntimeError::InvalidArg(_) => MdStatus::MdErrInvalidArg,
        RuntimeError::NotInitialized => MdStatus::MdErrNotInitialized,
        RuntimeError::PermissionDenied(_) => MdStatus::MdErrPermissionDenied,
        RuntimeError::Proto(_) => MdStatus::MdErrProto,
        RuntimeError::Io(_) => MdStatus::MdErrIo,
    }
}

/// Copies a UTF-8 string into a fixed-size C char buffer with guaranteed NUL termination.
fn copy_str_to_c_buf<const N: usize>(src: &str, dst: &mut [c_char; N]) {
    dst.fill(0);
    if N == 0 {
        return;
    }
    let mut len = src.len().min(N - 1);
    while len > 0 && !src.is_char_boundary(len) {
        len -= 1;
    }
    for (slot, &b) in dst.iter_mut().zip(src.as_bytes()[..len].iter()) {
        *slot = b as c_char;
    }
}

/// Safely reads an optional NUL-terminated UTF-8 C string pointer.
///
/// # Safety
/// If `ptr` is non-null, it must point to a valid NUL-terminated C string for the
/// duration of the call.
unsafe fn read_c_str(ptr: *const c_char) -> Result<Option<String>, MdStatus> {
    if ptr.is_null() {
        return Ok(None);
    }
    // SAFETY: Caller guarantees `ptr` points to a valid NUL-terminated C string.
    let cstr = unsafe { CStr::from_ptr(ptr) };
    cstr.to_str()
        .map(|s| Some(s.to_owned()))
        .map_err(|_| MdStatus::MdErrInvalidArg)
}

/// Returns the frozen C ABI version constant (`MD_CORE_ABI_VERSION = 0x00010000`).
#[no_mangle]
pub extern "C" fn md_core_abi_version() -> u32 {
    MD_CORE_ABI_VERSION
}

/// Creates a new `MdCoreRuntime` instance.
///
/// # Safety
/// `cfg` must point to a valid `MdCoreConfig` (with valid NUL-terminated UTF-8 strings if
/// non-null) and `out_handle` must point to a valid writable pointer slot for this call.
#[no_mangle]
pub unsafe extern "C" fn md_core_create(
    cfg: *const MdCoreConfig,
    cbs: MdCoreCallbacks,
    out_handle: *mut *mut MdCoreRuntime,
) -> MdStatus {
    ffi_guard!(Some(&cbs), MdStatus::MdErrInternalPanic, {
        if cfg.is_null() || out_handle.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: `out_handle` was checked non-null and points to caller-owned output slot.
        unsafe {
            *out_handle = core::ptr::null_mut();
        }
        // SAFETY: `cfg` was checked non-null and is borrowed for the duration of this call.
        let c_cfg = unsafe { &*cfg };
        if c_cfg.abi_version != MD_CORE_ABI_VERSION {
            return MdStatus::MdErrInvalidArg;
        }

        // SAFETY: C string fields in `MdCoreConfig` are borrowed for this call.
        let host_id_str = match unsafe { read_c_str(c_cfg.host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let host_id = match HostId::parse(&host_id_str) {
            Ok(id) => id,
            Err(_) => return MdStatus::MdErrInvalidArg,
        };
        // SAFETY: C string fields in `MdCoreConfig` are borrowed for this call.
        let host_name = match unsafe { read_c_str(c_cfg.host_name_utf8) } {
            Ok(Some(s)) if !s.is_empty() => s,
            Ok(None) => "MiDisplay-Host".to_owned(),
            _ => return MdStatus::MdErrInvalidArg,
        };
        // SAFETY: C string fields in `MdCoreConfig` are borrowed for this call.
        let os_tag = match unsafe { read_c_str(c_cfg.os_tag_utf8) } {
            Ok(Some(s)) if !s.is_empty() => s,
            Ok(None) => "unknown".to_owned(),
            _ => return MdStatus::MdErrInvalidArg,
        };
        // SAFETY: C string fields in `MdCoreConfig` are borrowed for this call.
        let data_dir = match unsafe { read_c_str(c_cfg.data_dir_utf8) } {
            Ok(Some(s)) => s,
            Ok(None) => String::new(),
            Err(status) => return status,
        };
        let Some(agent_auth_level) = AgentAuthLevel::from_u8(c_cfg.agent_auth_level) else {
            return MdStatus::MdErrInvalidArg;
        };

        let rt_cfg = CoreRuntimeConfig {
            abi_version: c_cfg.abi_version,
            host_id,
            host_name,
            os_tag,
            data_dir,
            capability_flags: CapabilityFlags::from_wire(c_cfg.capability_flags),
            discovery_udp_port: if c_cfg.discovery_udp_port == 0 {
                PORT_DISCOVERY_UDP
            } else {
                c_cfg.discovery_udp_port
            },
            control_tcp_port: if c_cfg.control_tcp_port == 0 {
                PORT_CONTROL_TCP
            } else {
                c_cfg.control_tcp_port
            },
            bulk_tcp_port: if c_cfg.bulk_tcp_port == 0 {
                PORT_BULK_TCP
            } else {
                c_cfg.bulk_tcp_port
            },
            media_udp_port: if c_cfg.media_udp_port == 0 {
                PORT_MEDIA_UDP
            } else {
                c_cfg.media_udp_port
            },
            agent_auth_level,
            audio_opus_fallback_enabled: true,
        };

        let clock_source: Arc<dyn MonotonicClockSource> = match cbs.now_mono_us_override {
            Some(override_fn) => Arc::new(HostOverrideClock::new(override_fn, cbs.user_data)),
            None => Arc::new(OsMonotonicClock::new()),
        };

        let runtime = match CoreRuntime::new(rt_cfg, clock_source) {
            Ok(rt) => rt,
            Err(e) => return map_runtime_error(&e),
        };

        let initial_gen = runtime.snapshot().generation;
        let boxed = Box::new(MdCoreRuntime {
            runtime,
            callbacks: cbs,
            render_ctx: Box::new(MdAudioRenderContext {
                slots: rt::RtRenderSlots::new(),
            }),
            capture_rings: Mutex::new(BTreeMap::new()),
        });
        let raw = Box::into_raw(boxed);

        // SAFETY: `out_handle` was validated non-null above.
        unsafe {
            *out_handle = raw;
        }
        notify_snapshot(&cbs, initial_gen);
        MdStatus::MdOk
    })
}

/// Idempotently shuts down the runtime prior to destruction.
///
/// # Safety
/// If `handle` is non-null, it must be a live handle returned by `md_core_create`.
#[no_mangle]
pub unsafe extern "C" fn md_core_shutdown(handle: *mut MdCoreRuntime) -> MdStatus {
    if handle.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle created by `md_core_create`.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.shutdown() {
            Ok(gen) => {
                notify_snapshot(&core.callbacks, gen);
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Destroys an `MdCoreRuntime` handle (`NULL` is a safe no-op).
///
/// # Safety
/// If `handle` is non-null, it must have been created by `md_core_create` and must not be
/// used or destroyed again after this call.
#[no_mangle]
pub unsafe extern "C" fn md_core_destroy(handle: *mut MdCoreRuntime) {
    if handle.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: `handle` was created by `Box::into_raw` in `md_core_create` and is
        // destroyed at most once by the owner.
        let boxed = unsafe { Box::from_raw(handle) };
        drop(boxed);
    }));
}

/// Registers a local audio endpoint and returns opaque RT ring/render handles.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime`; non-null string/out pointers must be valid.
#[no_mangle]
pub unsafe extern "C" fn md_audio_register_local_endpoint(
    handle: *mut MdCoreRuntime,
    endpoint_slot: u32,
    is_input: u8,
    sample_rate_hz: u32,
    channels: u16,
    initial_hw_latency_us: u32,
    global_id_utf8: *const c_char,
    out_capture_ring: *mut *const MdAudioCaptureRing,
    out_render_ctx: *mut *const MdAudioRenderContext,
) -> MdStatus {
    if handle.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `global_id_utf8` is an optional borrowed NUL-terminated string.
        let global_id = match unsafe { read_c_str(global_id_utf8) } {
            Ok(Some(s)) => s,
            Ok(None) => format!("slot-{endpoint_slot}"),
            Err(status) => return status,
        };
        let reg = match core.runtime.register_local_audio_endpoint_ex(
            endpoint_slot,
            is_input != 0,
            sample_rate_hz,
            channels,
            initial_hw_latency_us,
            global_id,
        ) {
            Ok(reg) => reg,
            Err(e) => return map_runtime_error(&e),
        };
        let new_gen = reg.generation;

        // Stable capture-ring handle (carries the `ClockReader` for real unified anchors).
        let capture_ptr: *const MdAudioCaptureRing = {
            let Ok(mut rings) = core.capture_rings.lock() else {
                return MdStatus::MdErrInternalPanic;
            };
            let boxed = rings.entry(endpoint_slot).or_insert_with(|| {
                Box::new(MdAudioCaptureRing {
                    ring: reg.capture_ring,
                    clock: core.runtime.clock_reader().clone(),
                    atomics: Arc::clone(&reg.atomics),
                })
            });
            &**boxed as *const MdAudioCaptureRing
        };

        // Output endpoints get a pre-allocated lock-free RT render slot (installed once).
        if let (Some(local), Some(remote), Some(slot)) = (
            reg.local_ring,
            reg.remote_ring,
            core.render_ctx.slots.get(endpoint_slot),
        ) {
            if !slot.is_ready() {
                let chirp = core.runtime.chirp_reference();
                // SAFETY: `local`/`remote` point to heap rings owned by `core.runtime`, which
                // outlives the render context stored in the same `MdCoreRuntime`.
                let (local_c, remote_c) =
                    unsafe { (rt::RingConsumer::new(local), rt::RingConsumer::new(remote)) };
                let _ = slot.install(rt::RtSlotData {
                    state: RtRenderState::new(sample_rate_hz, &chirp),
                    atomics: Arc::clone(&reg.atomics),
                    local: local_c,
                    remote: remote_c,
                    clock: core.runtime.clock_reader().clone(),
                });
            }
        }

        if !out_capture_ring.is_null() {
            // SAFETY: Caller supplied a valid output pointer for the opaque capture ring handle.
            unsafe {
                *out_capture_ring = capture_ptr;
            }
        }
        if !out_render_ctx.is_null() {
            // SAFETY: Caller supplied a valid output pointer for the opaque render context handle.
            unsafe {
                *out_render_ctx = &*core.render_ctx as *const MdAudioRenderContext;
            }
        }
        notify_snapshot(&core.callbacks, new_gen);
        MdStatus::MdOk
    })
}

/// Updates hardware pipeline latency (in microseconds) for a registered endpoint.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_update_endpoint_latency(
    handle: *mut MdCoreRuntime,
    endpoint_slot: u32,
    hw_latency_us: u32,
) -> MdStatus {
    if handle.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core
            .runtime
            .update_audio_endpoint_latency(endpoint_slot, hw_latency_us)
        {
            Ok(new_gen) => {
                notify_snapshot(&core.callbacks, new_gen);
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Lock-free RT audio push for system loopback capture (`0` on null/overrun).
///
/// RT-safe: no locks, no heap allocation, no syscalls. The pushed frames are stamped with the
/// *unified* capture time (`ClockReader::local_to_unified_us(host_mono_us)`).
///
/// # Safety
/// `ring` must come from `md_audio_register_local_endpoint` on a live runtime, and
/// `interleaved_lr` must contain at least `frames * channels` readable `f32` elements. Only one
/// thread may push to a given ring at a time (single producer).
#[no_mangle]
pub unsafe extern "C" fn md_audio_push_sys_capture_f32(
    ring: *const MdAudioCaptureRing,
    interleaved_lr: *const f32,
    frames: u32,
    host_mono_us: i64,
) -> u32 {
    ffi_guard!(None, 0, {
        if ring.is_null() || interleaved_lr.is_null() || frames == 0 {
            return 0;
        }
        // SAFETY: `ring` was produced by `md_audio_register_local_endpoint` and stays valid
        // until the owning runtime is destroyed.
        let handle = unsafe { &*ring };
        let unified_us = handle.clock.local_to_unified_us(host_mono_us).0;
        let anchor = TimestampedRingAnchor {
            frame_cursor: 0,
            unified_capture_ts_us: unified_us,
            group_playout_delay_us: handle
                .atomics
                .group_playout_delay_us
                .load(Ordering::Relaxed),
            sync_epoch_and_flags: 0,
            local_ingest_mono_us: host_mono_us,
        };
        // SAFETY: `handle.ring` points to the heap SPSC ring owned by the live runtime, and the
        // caller guarantees `interleaved_lr` holds `frames * channels` floats and that this is
        // the single producer thread.
        unsafe { (*handle.ring).push_interleaved_with_anchor(interleaved_lr, frames, anchor) }
    })
}

/// Lock-free RT audio push for microphone capture (`0` on null/overrun).
///
/// # Safety
/// Same requirements as `md_audio_push_sys_capture_f32`.
#[no_mangle]
pub unsafe extern "C" fn md_audio_push_mic_capture_f32(
    ring: *const MdAudioCaptureRing,
    interleaved_lr: *const f32,
    frames: u32,
    host_mono_us: i64,
) -> u32 {
    // SAFETY: Caller upholds the identical pointer invariants as `md_audio_push_sys_capture_f32`.
    unsafe { md_audio_push_sys_capture_f32(ring, interleaved_lr, frames, host_mono_us) }
}

/// Lock-free RT audio render mixer.
///
/// Drives the real lock-free `RtRenderState` of `endpoint_slot` (`LocalSyncDelayLine` + remote
/// `MDA2` jitter buffers + `PiAsrcV2Resampler` + `SyncPlayoutFsm` budget + `LinearGainRamp` +
/// `SoftKneeLimiter` + Log-Chirp injection). No locks, no heap allocation, no syscalls, no log
/// callbacks. Outputs clean silence (`0.0f`) while no audio is available or when the slot is
/// unknown / re-entered concurrently; `frames_written` always equals `frames`.
///
/// `dac_output_mono_us` is the host monotonic time at which the first frame leaves the DAC.
///
/// # Safety
/// `ctx` must come from `md_audio_register_local_endpoint` on a live runtime, and
/// `out_interleaved_lr` must be writable for at least `frames * 2` `f32` elements.
#[no_mangle]
pub unsafe extern "C" fn md_audio_render_mix_f32(
    ctx: *const MdAudioRenderContext,
    endpoint_slot: u32,
    out_interleaved_lr: *mut f32,
    frames: u32,
    dac_output_mono_us: i64,
) -> MdRenderResult {
    match catch_unwind(AssertUnwindSafe(|| {
        if ctx.is_null() || out_interleaved_lr.is_null() || frames == 0 {
            return MdRenderResult::default();
        }
        let n = frames as usize;
        // SAFETY: Caller supplies a writable output buffer of at least `frames * 2` floats.
        let out = unsafe { core::slice::from_raw_parts_mut(out_interleaved_lr, n * 2) };
        // SAFETY: `ctx` was produced by `md_audio_register_local_endpoint` and is kept alive by
        // the owning runtime.
        let ctx = unsafe { &*ctx };
        let outcome = ctx.slots.get(endpoint_slot).and_then(|slot| {
            slot.try_enter_rt(|d| {
                d.state.drain_local(&mut d.local);
                d.state.drain_remote(&mut d.remote);
                let clock = d.clock.snapshot();
                d.state
                    .render(&mut *out, n, &clock, dac_output_mono_us, &d.atomics)
            })
        });
        match outcome {
            Some(o) => MdRenderResult {
                frames_written: o.frames_written,
                sync_error_us: o.sync_error_us,
                sync_mode_active: u8::from(o.sync_mode_active),
                underrun_occurred: u8::from(o.underrun),
                _reserved: 0,
            },
            None => {
                out.fill(0.0);
                MdRenderResult {
                    frames_written: frames,
                    sync_error_us: 0,
                    sync_mode_active: 0,
                    underrun_occurred: 0,
                    _reserved: 0,
                }
            }
        }
    })) {
        Ok(res) => res,
        Err(_) => {
            if !out_interleaved_lr.is_null() && frames > 0 {
                // SAFETY: Panic fallback zeroes the caller's writable output buffer so the DAC
                // never receives half-written samples after a caught panic.
                unsafe {
                    core::ptr::write_bytes(
                        out_interleaved_lr,
                        0,
                        (frames as usize).saturating_mul(2),
                    );
                }
            }
            MdRenderResult::default()
        }
    }
}

/// 1000 Hz KVM hot-path local HID hook (Phase 0 always passes through with zero allocations).
///
/// # Safety
/// `handle` and `ev`, if non-null, must point to valid live structures for this call.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_on_local_hid_event(
    handle: *mut MdCoreRuntime,
    ev: *const MdLocalHidEvent,
) -> MdHookDisposition {
    if handle.is_null() || ev.is_null() {
        return MdHookDisposition::MdHookPassThrough;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(
        Some(&core.callbacks),
        MdHookDisposition::MdHookPassThrough,
        { MdHookDisposition::MdHookPassThrough }
    )
}

/// Pops pending synthetic HID injection events (Phase 0 writes `out_count = 0`).
///
/// # Safety
/// `handle`, `out_count`, and `out_buf` (when `cap > 0`) must be valid pointers for this call.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_pop_inject_batch(
    handle: *mut MdCoreRuntime,
    out_buf: *mut MdInjectEvent,
    cap: u32,
    out_count: *mut u32,
) -> MdStatus {
    if handle.is_null() || out_count.is_null() || (cap > 0 && out_buf.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `out_count` was validated non-null above.
        unsafe {
            *out_count = 0;
        }
        MdStatus::MdOk
    })
}

/// Reads the current immutable POD snapshot without heap allocation.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` and `out_pod` must be writable for `MdCoreSnapshotPod`.
#[no_mangle]
pub unsafe extern "C" fn md_core_read_snapshot_pod(
    handle: *const MdCoreRuntime,
    out_pod: *mut MdCoreSnapshotPod,
) -> MdStatus {
    if handle.is_null() || out_pod.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let snap = core.runtime.snapshot();
        let mut pod = MdCoreSnapshotPod {
            header: MdCoreSnapshotHeader {
                generation: snap.generation,
                connected_peer_count: snap.peers.len() as u32,
                active_transfer_count: snap.transfers.len() as u32,
                kvm_pool_mode: snap.kvm.pool_mode,
                audio_sync_group_active: u8::from(snap.audio.sync_group_active),
                kvm_polling_rate_hz: snap.kvm.polling_rate_hz,
                worst_audio_sync_err_us: snap.audio.worst_sync_err_us,
                min_peer_rtt_us: snap.min_peer_rtt_us,
                _reserved: 0,
            },
            active_focus_host_id: [0; 40],
            remote_file_armed: u8::from(snap.remote_file_armed),
            clipboard_sync_enabled: u8::from(snap.clipboard_sync_enabled),
            screen_calibration_active: u8::from(snap.screen_calibration_active),
            _pad: 0,
            remote_file_item_count: snap.remote_file_item_count,
            remote_file_known_bytes: snap.remote_file_known_bytes,
            active_agent_session: MdActiveAgentSessionSummary {
                state: snap.active_agent_session.state,
                auth_level: snap.active_agent_session.auth_level,
                _pad: 0,
                action_count: snap.active_agent_session.action_count,
                last_action_mono_us: snap.active_agent_session.last_action_mono_us,
                agent_name: [0; 32],
                target_host_id: [0; 40],
                target_display_key: [0; 64],
            },
        };
        copy_str_to_c_buf(
            &snap.kvm.active_focus_host_id,
            &mut pod.active_focus_host_id,
        );
        copy_str_to_c_buf(
            &snap.active_agent_session.agent_name,
            &mut pod.active_agent_session.agent_name,
        );
        copy_str_to_c_buf(
            &snap.active_agent_session.target_host_id,
            &mut pod.active_agent_session.target_host_id,
        );
        copy_str_to_c_buf(
            &snap.active_agent_session.target_display_key,
            &mut pod.active_agent_session.target_display_key,
        );

        // SAFETY: `out_pod` was validated non-null and points to caller-owned `MdCoreSnapshotPod`.
        unsafe {
            *out_pod = pod;
        }
        MdStatus::MdOk
    })
}

/// Reads the current snapshot as UTF-8 JSON Schema v1 into a Rust-owned `MdByteSlice`.
///
/// If `since_gen != 0 && since_gen == current_gen`, writes `{ NULL, 0, 0 }` and returns `MD_OK`.
/// Caller must release non-null buffers via `md_core_free_slice`.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` and `out_utf8` must be writable for `MdByteSlice`.
#[no_mangle]
pub unsafe extern "C" fn md_core_read_snapshot_json(
    handle: *const MdCoreRuntime,
    since_gen: u64,
    out_utf8: *mut MdByteSlice,
) -> MdStatus {
    if handle.is_null() || out_utf8.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `out_utf8` was validated non-null.
        unsafe {
            *out_utf8 = MdByteSlice::default();
        }
        match core.runtime.snapshot_json(since_gen) {
            Ok(None) => MdStatus::MdOk,
            Ok(Some(json)) => {
                let mut bytes = json.into_bytes();
                let ptr = bytes.as_mut_ptr();
                let len = bytes.len();
                let cap = bytes.capacity();
                core::mem::forget(bytes);
                // SAFETY: `out_utf8` was validated non-null.
                unsafe {
                    *out_utf8 = MdByteSlice { ptr, len, cap };
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Releases a byte slice allocated by Rust (`{ NULL, 0, 0 }` is a safe no-op).
///
/// # Safety
/// Non-null `slice` must have been returned by `md_core_read_snapshot_json` and freed at most once.
#[no_mangle]
pub unsafe extern "C" fn md_core_free_slice(slice: MdByteSlice) {
    if slice.ptr.is_null() || slice.cap == 0 {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: `slice` was returned by Rust `Vec::into_raw_parts` in `md_core_read_snapshot_json`
        // and is freed at most once.
        let vec = unsafe { Vec::from_raw_parts(slice.ptr, slice.len, slice.cap) };
        drop(vec);
    }));
}

/// Dispatches a unidirectional control-plane `MdIntent`.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime`, `intent` must be readable, and `intent.payload_ptr`
/// must be valid for `intent.payload_len` bytes when `payload_len > 0`.
#[no_mangle]
pub unsafe extern "C" fn md_core_dispatch_intent(
    handle: *mut MdCoreRuntime,
    intent: *const MdIntent,
) -> MdStatus {
    if handle.is_null() || intent.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    // SAFETY: Caller passes a valid live `MdCoreRuntime` handle.
    let core = unsafe { &*handle };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `intent` was validated non-null and is borrowed for this call.
        let c_intent = unsafe { &*intent };
        let Some(kind) = ProtoIntentKind::from_u32(c_intent.kind) else {
            return MdStatus::MdErrInvalidArg;
        };
        if c_intent.payload_len > 0 && c_intent.payload_ptr.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        let payload = if c_intent.payload_len == 0 {
            Vec::new()
        } else {
            // SAFETY: `payload_ptr` is non-null and valid for `payload_len` bytes during this call.
            unsafe { core::slice::from_raw_parts(c_intent.payload_ptr, c_intent.payload_len) }
                .to_vec()
        };

        let rt_intent = RuntimeIntent {
            kind,
            flags: c_intent.flags,
            int_arg0: c_intent.int_arg0,
            int_arg1: c_intent.int_arg1,
            payload,
        };
        match core.runtime.dispatch_intent(&rt_intent) {
            Ok(new_gen) => {
                if (c_intent.flags & MD_INTENT_FLAG_DRY_RUN) == 0 {
                    notify_snapshot(&core.callbacks, new_gen);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Looks up a live runtime handle, returning `None` for null.
///
/// # Safety
/// A non-null `handle` must be a live handle returned by `md_core_create`.
unsafe fn core_ref<'a>(handle: *mut MdCoreRuntime) -> Option<&'a MdCoreRuntime> {
    if handle.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees the non-null handle is live.
        Some(unsafe { &*handle })
    }
}

/// Fires `on_snapshot_changed` if the snapshot generation moved since `gen_before`.
fn notify_if_changed(core: &MdCoreRuntime, gen_before: u64) {
    let now_gen = core.runtime.snapshot().generation;
    if now_gen != gen_before {
        notify_snapshot(&core.callbacks, now_gen);
    }
}

fn status_gen(core: &MdCoreRuntime, r: Result<u64, RuntimeError>) -> MdStatus {
    match r {
        Ok(new_gen) => {
            notify_snapshot(&core.callbacks, new_gen);
            MdStatus::MdOk
        }
        Err(e) => map_runtime_error(&e),
    }
}

/// Sets the user acoustic calibration offset `L_cal` (clamped to +/-250 ms) of an endpoint.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_set_endpoint_user_offset_us(
    handle: *mut MdCoreRuntime,
    endpoint_slot: u32,
    user_offset_us: i32,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime
                .set_endpoint_user_offset_us(endpoint_slot, user_offset_us),
        )
    })
}

/// Sets the cascaded route gain `EffectiveGain(H -> O) = !muted(H) * !muted(O) * Vol(H) * Vol(O)`
/// for audio originating from `source_host_short_id` on output `endpoint_slot`.
///
/// When `hw_vol_controlled != 0` the output volume is applied by hardware (OS endpoint / BLE /
/// ADB / DDC) so the digital bus applies the host volume only (no squared attenuation).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_set_route_gain(
    handle: *mut MdCoreRuntime,
    source_host_short_id: u32,
    endpoint_slot: u32,
    host_vol_pct: u8,
    host_muted: u8,
    out_vol_pct: u8,
    out_muted: u8,
    hw_vol_controlled: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime.set_route_gain(
                source_host_short_id,
                endpoint_slot,
                host_vol_pct,
                host_muted != 0,
                out_vol_pct,
                out_muted != 0,
                hw_vol_controlled != 0,
            ),
        )
    })
}

/// Configures the sync playout group (active output count, worst remote budget in microseconds,
/// Wi-Fi flag) and recomputes `D_group`, `sync_group_active` and the audio snapshot section.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_set_sync_group(
    handle: *mut MdCoreRuntime,
    active_output_count: u32,
    max_remote_budget_us: u32,
    is_wifi: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime
                .set_sync_group(active_output_count, max_remote_budget_us, is_wifi != 0),
        )
    })
}

/// Pump-thread service (NOT real-time): drains the capture ring of `source_slot`, feeds the local
/// synchronous render ring of `local_render_slot` (delaying the local speaker by `D_group` so it
/// lines up with remote/Bluetooth outputs) and writes whole plaintext `MDA2` datagrams back to
/// back into `out_mda2_buf` (each `40 + frame_samples * channels * 2` bytes; seal them with the
/// media AEAD before sending). `*out_mda2_len` receives the number of bytes written.
///
/// A `local_render_slot >= MD_MAX_AUDIO_ENDPOINTS` (for example `0xFFFFFFFF`) disables the local
/// feed. `out_mda2_buf` may be NULL only when `out_mda2_cap == 0`.
///
/// # Safety
/// `handle` must be live; `out_mda2_buf` must be writable for `out_mda2_cap` bytes and
/// `out_mda2_len` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_audio_pump_local_capture(
    handle: *mut MdCoreRuntime,
    source_slot: u32,
    local_render_slot: u32,
    out_mda2_buf: *mut u8,
    out_mda2_cap: usize,
    out_mda2_len: *mut usize,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_mda2_len.is_null() || (out_mda2_cap > 0 && out_mda2_buf.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `out_mda2_len` was validated non-null.
        unsafe {
            *out_mda2_len = 0;
        }
        let Some(src_reg) = core.runtime.endpoint_registration(source_slot) else {
            return MdStatus::MdErrInvalidArg;
        };
        let local_slot = if local_render_slot < MAX_AUDIO_ENDPOINTS {
            match core.runtime.endpoint_registration(local_render_slot) {
                Some(r) => Some((local_render_slot, r)),
                None => return MdStatus::MdErrInvalidArg,
            }
        } else {
            None
        };
        // SAFETY: Ring pointers come from the live runtime (stable heap addresses); the runtime
        // mutex held inside `pump_local_capture` serialises the single pump consumer/producer.
        let mut src = unsafe { rt::RingConsumer::new(src_reg.capture_ring) };
        // SAFETY: Same as above for the local ring producer side.
        let mut local_sink = local_slot
            .as_ref()
            .and_then(|(_, r)| r.local_ring)
            .map(|p| unsafe { rt::RingProducer::new(p) });
        let sink: Option<&mut dyn PcmChunkSink> =
            local_sink.as_mut().map(|s| s as &mut dyn PcmChunkSink);
        let out: &mut [u8] = if out_mda2_cap == 0 {
            &mut []
        } else {
            // SAFETY: Caller guarantees `out_mda2_buf` is writable for `out_mda2_cap` bytes.
            unsafe { core::slice::from_raw_parts_mut(out_mda2_buf, out_mda2_cap) }
        };
        let gen_before = core.runtime.snapshot().generation;
        let result = core.runtime.pump_local_capture(
            source_slot,
            local_slot.as_ref().map(|(s, _)| *s),
            &mut src,
            sink,
            out,
        );
        notify_if_changed(core, gen_before);
        match result {
            Ok(report) => {
                // SAFETY: `out_mda2_len` was validated non-null.
                unsafe {
                    *out_mda2_len = report.bytes_written;
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Net-thread service (NOT real-time): decodes one already authenticated/decrypted `MDA2` (or
/// legacy `MDA1`) datagram, routes it by `(SourceHostShortId, StreamKind)` to a mixer source slot
/// of `render_slot`, advances the sync-group controller and pushes the decoded stereo frames with
/// their unified timestamp anchor into the endpoint's lock-free remote ring.
///
/// # Safety
/// `handle` must be live and `packet_ptr` must be readable for `packet_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_audio_ingest_remote_packet(
    handle: *mut MdCoreRuntime,
    render_slot: u32,
    packet_ptr: *const u8,
    packet_len: usize,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if packet_ptr.is_null() || packet_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let Some(reg) = core.runtime.endpoint_registration(render_slot) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Some(remote) = reg.remote_ring else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: `remote` is a heap ring owned by the live runtime; the runtime mutex held in
        // `ingest_remote_audio_packet` serialises the single producer.
        let mut sink = unsafe { rt::RingProducer::new(remote) };
        // SAFETY: Caller guarantees `packet_ptr` is readable for `packet_len` bytes.
        let packet = unsafe { core::slice::from_raw_parts(packet_ptr, packet_len) };
        let gen_before = core.runtime.snapshot().generation;
        let result =
            core.runtime
                .ingest_remote_audio_packet(render_slot, packet, now_mono_us, &mut sink);
        notify_if_changed(core, gen_before);
        match result {
            Ok(_) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Arms a 20 ms Log-Chirp probe on output endpoint `render_slot` and starts a calibration run.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_start_chirp_calibration(
    handle: *mut MdCoreRuntime,
    render_slot: u32,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.start_chirp_calibration(render_slot) {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Feeds mono microphone samples for the running calibration; `capture_mono_us` is the host
/// monotonic capture time of the first sample.
///
/// # Safety
/// `handle` must be live and `samples_mono_f32` readable for `frames` floats.
#[no_mangle]
pub unsafe extern "C" fn md_audio_feed_calibration_capture(
    handle: *mut MdCoreRuntime,
    samples_mono_f32: *const f32,
    frames: u32,
    capture_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if frames > 0 && samples_mono_f32.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let samples: &[f32] = if frames == 0 {
            &[]
        } else {
            // SAFETY: Caller guarantees `samples_mono_f32` holds `frames` readable floats.
            unsafe { core::slice::from_raw_parts(samples_mono_f32, frames as usize) }
        };
        match core
            .runtime
            .feed_calibration_capture(samples, capture_mono_us)
        {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Polls the calibration run. Returns `1` when finished (`*out_delay_us` = measured acoustic
/// delay from DAC output to microphone capture, `*out_snr_db` = GCC-PHAT peak SNR), `0` while in
/// progress and `-1` on error / failure (no session, low SNR, invalid handle).
///
/// # Safety
/// `handle` must be live; non-null out pointers must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_audio_poll_calibration_result(
    handle: *mut MdCoreRuntime,
    out_delay_us: *mut i32,
    out_snr_db: *mut f32,
) -> i32 {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return -1;
    };
    ffi_guard!(Some(&core.callbacks), -1, {
        match core.runtime.poll_calibration_result() {
            CalibrationPoll::InProgress => 0,
            CalibrationPoll::Failed => -1,
            CalibrationPoll::Done { delay_us, snr_db } => {
                if !out_delay_us.is_null() {
                    // SAFETY: Non-null out pointer is writable per the contract.
                    unsafe {
                        *out_delay_us = delay_us;
                    }
                }
                if !out_snr_db.is_null() {
                    // SAFETY: Non-null out pointer is writable per the contract.
                    unsafe {
                        *out_snr_db = snr_db;
                    }
                }
                1
            }
        }
    })
}

/// Reads the unified clock: current unified time and its uncertainty bound (microseconds).
///
/// # Safety
/// `handle` must be live; `out_unified_us` / `out_uncertainty_us` must be writable (may be NULL
/// to skip).
#[no_mangle]
pub unsafe extern "C" fn md_clock_now_unified_us(
    handle: *mut MdCoreRuntime,
    out_unified_us: *mut i64,
    out_uncertainty_us: *mut u32,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        if !out_unified_us.is_null() {
            // SAFETY: Non-null out pointer is writable per the contract.
            unsafe {
                *out_unified_us = core.runtime.now_unified_us();
            }
        }
        if !out_uncertainty_us.is_null() {
            // SAFETY: Non-null out pointer is writable per the contract.
            unsafe {
                *out_uncertainty_us = core.runtime.clock_uncertainty_us();
            }
        }
        MdStatus::MdOk
    })
}

/// Feeds one completed 4-timestamp clock probe (`t1..t4`, local/peer monotonic microseconds).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_clock_feed_probe(
    handle: *mut MdCoreRuntime,
    t1_us: i64,
    t2_us: i64,
    t3_us: i64,
    t4_us: i64,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime
                .feed_clock_probe_sample(t1_us, t2_us, t3_us, t4_us, now_mono_us),
        )
    })
}

/// Encodes a 37-byte `MDC1` clock probe: `"MDC1" || kind(1) t1(8) t2(8) t3(8) || Tag64(8)` where
/// `Tag64 = HMAC-SHA256(hmac_key, "MDC1" || body || src_short || dst_short)[0..8]`.
///
/// `seq` is the 32-bit destination peer `HostShortId` bound into the tag (the datagram itself has
/// no sequence field); the source short id is the local host's. The probe is a `PING` when
/// `t2_us == 0 && t3_us == 0`, otherwise a `PONG`.
///
/// # Safety
/// `handle` must be live; `hmac_key_ptr` readable for `hmac_key_len` bytes; `out_buf_37` writable
/// for 37 bytes.
#[no_mangle]
pub unsafe extern "C" fn md_clock_encode_mdc1_probe(
    handle: *mut MdCoreRuntime,
    seq: u32,
    t1_us: i64,
    t2_us: i64,
    t3_us: i64,
    hmac_key_ptr: *const u8,
    hmac_key_len: usize,
    out_buf_37: *mut u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_buf_37.is_null() || (hmac_key_len > 0 && hmac_key_ptr.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let key: &[u8] = if hmac_key_len == 0 {
            &[]
        } else {
            // SAFETY: Caller guarantees `hmac_key_ptr` is readable for `hmac_key_len` bytes.
            unsafe { core::slice::from_raw_parts(hmac_key_ptr, hmac_key_len) }
        };
        let frame = core
            .runtime
            .encode_mdc1_probe(seq, t1_us, t2_us, t3_us, key);
        // SAFETY: Caller guarantees `out_buf_37` is writable for 37 bytes.
        unsafe {
            core::ptr::copy_nonoverlapping(frame.as_ptr(), out_buf_37, frame.len());
        }
        MdStatus::MdOk
    })
}

/// Computes the legacy v2 `MDA1` `AuthTag64 = HMAC-SHA256(key, hdr[0..24] || payload)[0..8]`.
///
/// # Safety
/// `key_ptr` readable for `key_len`, `hdr24_ptr` readable for 24 bytes, `payload_ptr` readable
/// for `payload_len` (may be NULL if 0), `out_tag8` writable for 8 bytes.
#[no_mangle]
pub unsafe extern "C" fn md_crypto_compute_mda1_tag64(
    key_ptr: *const u8,
    key_len: usize,
    hdr24_ptr: *const u8,
    payload_ptr: *const u8,
    payload_len: usize,
    out_tag8: *mut u8,
) -> MdStatus {
    if hdr24_ptr.is_null()
        || out_tag8.is_null()
        || (key_len > 0 && key_ptr.is_null())
        || (payload_len > 0 && payload_ptr.is_null())
    {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(None, MdStatus::MdErrInternalPanic, {
        let key: &[u8] = if key_len == 0 {
            &[]
        } else {
            // SAFETY: Caller guarantees `key_ptr` is readable for `key_len` bytes.
            unsafe { core::slice::from_raw_parts(key_ptr, key_len) }
        };
        let payload: &[u8] = if payload_len == 0 {
            &[]
        } else {
            // SAFETY: Caller guarantees `payload_ptr` is readable for `payload_len` bytes.
            unsafe { core::slice::from_raw_parts(payload_ptr, payload_len) }
        };
        let mut hdr = [0u8; 24];
        // SAFETY: Caller guarantees `hdr24_ptr` is readable for 24 bytes.
        unsafe {
            core::ptr::copy_nonoverlapping(hdr24_ptr, hdr.as_mut_ptr(), 24);
        }
        let tag = midisplay_runtime::compute_mda1_tag64(key, &hdr, payload);
        // SAFETY: Caller guarantees `out_tag8` is writable for 8 bytes.
        unsafe {
            core::ptr::copy_nonoverlapping(tag.as_ptr(), out_tag8, 8);
        }
        MdStatus::MdOk
    })
}

/// Returns `1` when the library was built with the statically bundled WebRTC AEC3
/// (`bundled-aec3` feature, `md_aec3_*` symbols present), otherwise `0`.
#[no_mangle]
pub extern "C" fn md_audio_bundled_aec3_enabled() -> u8 {
    // Keep the AEC3 anchor referenced so the linker retains `md_aec3_*` in the static library.
    core::hint::black_box(&AEC3_LINK_ANCHOR);
    u8::from(midisplay_runtime::bundled_aec3_enabled())
}

/// Returns `1` when the library was built with the statically bundled 5 ms CELT Opus codec
/// (`bundled-opus` feature, `md_opus_*` symbols present), otherwise `0`.
#[no_mangle]
pub extern "C" fn md_audio_bundled_opus_enabled() -> u8 {
    // Keep the Opus anchor referenced so the linker retains `md_opus_*` in the static library.
    core::hint::black_box(&OPUS_LINK_ANCHOR);
    u8::from(midisplay_runtime::bundled_opus_enabled())
}

/// Enables (`enabled != 0`) or disables (`enabled == 0`) the adaptive 5 ms CELT Opus fallback,
/// syncing active TX selectors and updating `CAP_AUDIO_CODEC_OPUS` (Bit 8) in the published
/// state snapshot.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_set_opus_fallback_enabled(
    handle: *mut MdCoreRuntime,
    enabled: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let gen_before = core.runtime.snapshot().generation;
        let result = core.runtime.set_audio_opus_fallback_enabled(enabled != 0);
        notify_if_changed(core, gen_before);
        match result {
            Ok(_) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Feeds peer audio network telemetry for `source_slot` into the adaptive codec selector
/// (`PCM16LE <-> Opus 5ms CELT`).
///
/// `loss_permille` is expressed in tenths of a percent (`30` = `3.0%`, `5` = `0.5%`).
/// `out_active_codec` may be NULL; when non-null it receives `0` (`PCM16LE`) or `1` (`Opus`).
///
/// # Safety
/// `handle` must be live; `out_active_codec`, if non-null, must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_audio_report_peer_net_feedback(
    handle: *mut MdCoreRuntime,
    source_slot: u32,
    peer_cap_opus: u8,
    loss_permille: u32,
    jitter_us: u32,
    now_mono_us: i64,
    out_active_codec: *mut u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let gen_before = core.runtime.snapshot().generation;
        let loss_pct = (loss_permille as f32) / 10.0;
        let result = core.runtime.report_peer_audio_net_feedback(
            source_slot,
            peer_cap_opus != 0,
            loss_pct,
            jitter_us,
            now_mono_us,
        );
        notify_if_changed(core, gen_before);
        match result {
            Ok(active) => {
                if !out_active_codec.is_null() {
                    // SAFETY: Non-null `out_active_codec` is writable per the contract.
                    unsafe {
                        *out_active_codec = active.codec_id();
                    }
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Batch pump-thread service (NOT real-time): drains the capture ring of `source_slot`, feeds
/// the local synchronous render ring of `local_render_slot`, and writes one or more plaintext
/// `MDA2` datagrams (`PCM16LE` or variable-length `Opus 5ms CELT`) into `out_mda2_buf` while
/// recording each datagram's byte length into `out_packet_lens[0..*out_packet_count]`.
///
/// `local_render_slot >= MD_MAX_AUDIO_ENDPOINTS` disables the local feed. `out_mda2_buf` may be
/// NULL only when `out_mda2_cap == 0`; `out_packet_lens` may be NULL only when `max_packets == 0`.
/// `out_packet_count` and `out_total_bytes` must be non-null.
///
/// # Safety
/// `handle` must be live; `out_mda2_buf` must be writable for `out_mda2_cap` bytes when non-zero;
/// `out_packet_lens` must be writable for `max_packets` `u16` elements when non-zero;
/// `out_packet_count` and `out_total_bytes` must be writable.
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn md_audio_pump_local_capture_packets(
    handle: *mut MdCoreRuntime,
    source_slot: u32,
    local_render_slot: u32,
    out_mda2_buf: *mut u8,
    out_mda2_cap: usize,
    out_packet_lens: *mut u16,
    max_packets: usize,
    out_packet_count: *mut usize,
    out_total_bytes: *mut usize,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_packet_count.is_null()
        || out_total_bytes.is_null()
        || (out_mda2_cap > 0 && out_mda2_buf.is_null())
        || (max_packets > 0 && out_packet_lens.is_null())
    {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: Both output pointers were validated non-null above.
        unsafe {
            *out_packet_count = 0;
            *out_total_bytes = 0;
        }
        let Some(src_reg) = core.runtime.endpoint_registration(source_slot) else {
            return MdStatus::MdErrInvalidArg;
        };
        let local_slot = if local_render_slot < MAX_AUDIO_ENDPOINTS {
            match core.runtime.endpoint_registration(local_render_slot) {
                Some(r) => Some((local_render_slot, r)),
                None => return MdStatus::MdErrInvalidArg,
            }
        } else {
            None
        };
        // SAFETY: Ring pointers come from the live runtime (stable heap addresses); the runtime
        // mutex held inside `pump_local_capture_packets` serialises the single pump consumer/producer.
        let mut src = unsafe { rt::RingConsumer::new(src_reg.capture_ring) };
        // SAFETY: Same as above for the local ring producer side.
        let mut local_sink = local_slot
            .as_ref()
            .and_then(|(_, r)| r.local_ring)
            .map(|p| unsafe { rt::RingProducer::new(p) });
        let sink: Option<&mut dyn PcmChunkSink> =
            local_sink.as_mut().map(|s| s as &mut dyn PcmChunkSink);
        let out: &mut [u8] = if out_mda2_cap == 0 {
            &mut []
        } else {
            // SAFETY: Caller guarantees `out_mda2_buf` is writable for `out_mda2_cap` bytes.
            unsafe { core::slice::from_raw_parts_mut(out_mda2_buf, out_mda2_cap) }
        };
        let lens: &mut [u16] = if max_packets == 0 {
            &mut []
        } else {
            // SAFETY: Caller guarantees `out_packet_lens` is writable for `max_packets` u16 elements.
            unsafe { core::slice::from_raw_parts_mut(out_packet_lens, max_packets) }
        };
        let gen_before = core.runtime.snapshot().generation;
        let result = core.runtime.pump_local_capture_packets(
            source_slot,
            local_slot.as_ref().map(|(s, _)| *s),
            &mut src,
            sink,
            out,
            lens,
        );
        notify_if_changed(core, gen_before);
        match result {
            Ok(report) => {
                // SAFETY: Both output pointers were validated non-null above.
                unsafe {
                    *out_packet_count = report.packets as usize;
                    *out_total_bytes = report.bytes_written;
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::ffi::c_void;
    use std::sync::atomic::{AtomicI64, AtomicU64, Ordering};

    static TEST_CLOCK_US: AtomicI64 = AtomicI64::new(10_000_000);
    static LAST_NOTIFIED_GEN: AtomicU64 = AtomicU64::new(0);

    extern "C" fn test_clock_override(_user_data: *mut c_void) -> i64 {
        TEST_CLOCK_US.fetch_add(1_000, Ordering::SeqCst)
    }

    extern "C" fn test_snapshot_notify(_user_data: *mut c_void, new_gen: u64) {
        LAST_NOTIFIED_GEN.store(new_gen, Ordering::SeqCst);
    }

    #[test]
    fn committed_header_has_zero_drift_against_out_dir() {
        let generated = include_str!(concat!(env!("OUT_DIR"), "/midisplay_core.h"));
        let committed = include_str!("../../../include/midisplay_core.h");
        assert_eq!(
            generated, committed,
            "core-rs/include/midisplay_core.h drifted from cbindgen output; rerun with MIDISPLAY_UPDATE_HEADER=1"
        );
    }

    #[test]
    fn abi_lifecycle_pod_json_and_audio_hot_path() {
        assert_eq!(md_core_abi_version(), MD_CORE_ABI_VERSION);

        let host_id = CString::new("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let host_name = CString::new("MacBook-Pro").unwrap();
        let os_tag = CString::new("macos").unwrap();
        let data_dir = CString::new("/tmp/midisplay-test").unwrap();

        let cfg = MdCoreConfig {
            abi_version: MD_CORE_ABI_VERSION,
            host_id_utf8: host_id.as_ptr(),
            host_name_utf8: host_name.as_ptr(),
            os_tag_utf8: os_tag.as_ptr(),
            data_dir_utf8: data_dir.as_ptr(),
            capability_flags: 0x0000_FFFF,
            discovery_udp_port: 49527,
            control_tcp_port: 49528,
            bulk_tcp_port: 49529,
            media_udp_port: 49530,
            agent_auth_level: MdAgentAuthLevel::MdAgentAuthOff as u8,
            _reserved: [0; 5],
        };
        let cbs = MdCoreCallbacks {
            on_snapshot_changed: Some(test_snapshot_notify),
            now_mono_us_override: Some(test_clock_override),
            ..MdCoreCallbacks::default()
        };

        let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
        // SAFETY: All pointers in `cfg`, `cbs`, and `handle` are valid stack-owned values for this test.
        unsafe {
            assert_eq!(md_core_create(&cfg, cbs, &mut handle), MdStatus::MdOk);
            assert!(!handle.is_null());
            assert_eq!(LAST_NOTIFIED_GEN.load(Ordering::SeqCst), 1);

            // Read POD snapshot.
            let mut pod = MdCoreSnapshotPod::default();
            assert_eq!(md_core_read_snapshot_pod(handle, &mut pod), MdStatus::MdOk);
            assert_eq!(pod.header.generation, 1);
            assert_eq!(pod.header.kvm_polling_rate_hz, 1000);
            assert_eq!(pod.clipboard_sync_enabled, 1);

            // Read JSON snapshot (since_gen = 0 returns payload; since_gen = 1 returns empty).
            let mut slice = MdByteSlice::default();
            assert_eq!(
                md_core_read_snapshot_json(handle, 0, &mut slice),
                MdStatus::MdOk
            );
            assert!(!slice.ptr.is_null());
            assert!(slice.len > 0);
            let json_str =
                std::str::from_utf8(core::slice::from_raw_parts(slice.ptr, slice.len)).unwrap();
            assert!(json_str.contains("\"schema_version\":1"));
            assert!(json_str.contains("\"abi_version\":65536"));
            md_core_free_slice(slice);

            // Empty slice free is a safe no-op.
            md_core_free_slice(MdByteSlice::default());

            let mut skipped = MdByteSlice::default();
            assert_eq!(
                md_core_read_snapshot_json(handle, 1, &mut skipped),
                MdStatus::MdOk
            );
            assert!(skipped.ptr.is_null());
            assert_eq!(skipped.len, 0);
            assert_eq!(skipped.cap, 0);

            // AI Agent intent denied while auth_level == Off.
            let ai_intent = MdIntent {
                kind: MdIntentKind::MdIntentNoopPing as u32,
                flags: MdIntentOrigin::MdIntentOriginAiAgent as u32,
                ..MdIntent::default()
            };
            assert_eq!(
                md_core_dispatch_intent(handle, &ai_intent),
                MdStatus::MdErrPermissionDenied
            );

            // Local UI intent advances generation.
            let cal_intent = MdIntent {
                kind: MdIntentKind::MdIntentAudioSetCalibratedOffset as u32,
                flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
                int_arg0: 15_000,
                ..MdIntent::default()
            };
            assert_eq!(md_core_dispatch_intent(handle, &cal_intent), MdStatus::MdOk);
            assert_eq!(md_core_read_snapshot_pod(handle, &mut pod), MdStatus::MdOk);
            assert_eq!(pod.header.generation, 2);

            // Audio endpoint registration, capture push, and RT render mix.
            let mut cap_ring: *const MdAudioCaptureRing = core::ptr::null();
            let mut render_ctx: *const MdAudioRenderContext = core::ptr::null();
            let ep_id = CString::new("mac::builtin-spk").unwrap();
            assert_eq!(
                md_audio_register_local_endpoint(
                    handle,
                    0,
                    1,
                    48_000,
                    2,
                    12_000,
                    ep_id.as_ptr(),
                    &mut cap_ring,
                    &mut render_ctx
                ),
                MdStatus::MdOk
            );
            assert!(!cap_ring.is_null());
            assert!(!render_ctx.is_null());
            assert_eq!(
                md_audio_update_endpoint_latency(handle, 0, 14_500),
                MdStatus::MdOk
            );

            let samples = [0.25f32; 16];
            assert_eq!(
                md_audio_push_sys_capture_f32(cap_ring, samples.as_ptr(), 8, 10_005_000),
                8
            );
            let mut out_lr = [1.0f32; 16];
            let res = md_audio_render_mix_f32(render_ctx, 0, out_lr.as_mut_ptr(), 8, 10_020_000);
            assert_eq!(res.frames_written, 8);
            assert!(out_lr.iter().all(|&s| s == 0.0));

            // KVM hot path pass-through & empty inject batch.
            let ev = MdLocalHidEvent::default();
            assert_eq!(
                md_kvm_on_local_hid_event(handle, &ev),
                MdHookDisposition::MdHookPassThrough
            );
            let mut inject_buf = [MdInjectEvent::default(); 4];
            let mut count = 99u32;
            assert_eq!(
                md_kvm_pop_inject_batch(handle, inject_buf.as_mut_ptr(), 4, &mut count),
                MdStatus::MdOk
            );
            assert_eq!(count, 0);

            // Idempotent shutdown and destroy.
            assert_eq!(md_core_shutdown(handle), MdStatus::MdOk);
            assert_eq!(md_core_shutdown(handle), MdStatus::MdOk);
            md_core_destroy(handle);
            md_core_destroy(core::ptr::null_mut());
        }
    }
}
