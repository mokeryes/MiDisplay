//! L4 Frozen C99 FFI Boundary (`libmidisplay_core.a` / `midisplay_core.lib`).
//!
//! All `extern "C"` entry points are wrapped in `ffi_guard!` (`catch_unwind`)
//! so Rust panics can never unwind across the C ABI boundary.

#![allow(unsafe_code)]

pub mod os_clock;
pub mod types;

use core::ffi::{c_char, CStr};
use midisplay_clock::MonotonicClockSource;
use midisplay_proto::{
    AgentAuthLevel, CapabilityFlags, HostId, MdIntentKind as ProtoIntentKind, PORT_BULK_TCP,
    PORT_CONTROL_TCP, PORT_DISCOVERY_UDP, PORT_MEDIA_UDP,
};
use midisplay_runtime::{
    CoreRuntime, CoreRuntimeConfig, MdSpscAudioRing, RuntimeError, RuntimeIntent,
    TimestampedRingAnchor,
};
use os_clock::{HostOverrideClock, OsMonotonicClock};
use std::ffi::CString;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::Arc;

pub use types::*;

/// Opaque runtime handle exposed over C ABI.
pub struct MdCoreRuntime {
    runtime: CoreRuntime,
    callbacks: MdCoreCallbacks,
    render_ctx: Box<MdAudioRenderContext>,
}

/// Opaque handle to a lock-free audio capture ring.
pub struct MdAudioCaptureRing {
    _private: [u8; 0],
}

/// Opaque handle to a lock-free RT audio render context.
pub struct MdAudioRenderContext {
    _reserved: u64,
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
            render_ctx: Box::new(MdAudioRenderContext { _reserved: 0 }),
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
        let (ring_ptr, new_gen) = match core.runtime.register_local_audio_endpoint(
            endpoint_slot,
            is_input != 0,
            sample_rate_hz,
            channels,
            initial_hw_latency_us,
            global_id,
        ) {
            Ok(pair) => pair,
            Err(e) => return map_runtime_error(&e),
        };
        if !out_capture_ring.is_null() {
            // SAFETY: Caller supplied a valid output pointer for the opaque capture ring handle.
            unsafe {
                *out_capture_ring = ring_ptr.cast::<MdAudioCaptureRing>();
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
/// # Safety
/// `ring` must come from `md_audio_register_local_endpoint` on a live runtime, and
/// `interleaved_lr` must contain at least `frames * channels` readable `f32` elements.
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
        // SAFETY: `ring` was produced by `md_audio_register_local_endpoint` from a live
        // `MdSpscAudioRing`, and `interleaved_lr` contains `frames * channels` floats.
        unsafe {
            let spsc = &*ring.cast::<MdSpscAudioRing>();
            let anchor = TimestampedRingAnchor {
                frame_cursor: 0,
                unified_capture_ts_us: host_mono_us,
                group_playout_delay_us: 0,
                sync_epoch_and_flags: 0,
                local_ingest_mono_us: host_mono_us,
            };
            spsc.push_interleaved_with_anchor(interleaved_lr, frames, anchor)
        }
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

/// Lock-free RT audio render mixer (Phase 0 outputs clean zero silence with zero allocations).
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
    let _ = (endpoint_slot, dac_output_mono_us);
    ffi_guard!(None, MdRenderResult::default(), {
        if ctx.is_null() || out_interleaved_lr.is_null() || frames == 0 {
            return MdRenderResult::default();
        }
        let sample_count = (frames as usize).saturating_mul(2);
        // SAFETY: Caller supplies a writable output buffer of at least `frames * 2` floats.
        unsafe {
            core::ptr::write_bytes(out_interleaved_lr, 0, sample_count);
        }
        MdRenderResult {
            frames_written: frames,
            sync_error_us: 0,
            sync_mode_active: 0,
            underrun_occurred: 0,
            _reserved: 0,
        }
    })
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
        copy_str_to_c_buf(&snap.kvm.active_focus_host_id, &mut pod.active_focus_host_id);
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
