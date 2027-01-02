//! L4 Frozen C99 FFI Boundary (`libmidisplay_core.a` / `midisplay_core.lib`).
//!
//! All `extern "C"` entry points are wrapped in `ffi_guard!` (`catch_unwind`)
//! so Rust panics can never unwind across the C ABI boundary.

#![allow(unsafe_code)]

pub mod os_clock;
pub mod rt;
pub mod types;

use core::ffi::{c_char, c_void, CStr};
use midisplay_clock::{ClockReader, MonotonicClockSource};
use midisplay_proto::{
    ActorKind, AgentAuthLevel, CapabilityFlags, HostId, MdIntentKind as ProtoIntentKind,
    PORT_BULK_TCP, PORT_CONTROL_TCP, PORT_DISCOVERY_UDP, PORT_MEDIA_UDP,
};
use midisplay_runtime::{
    host_os_kind_from_u8, CalibrationPoll, CommitError, CoreRuntime, CoreRuntimeConfig,
    DdcExecutor, HidUsage, HookDisposition, InjectEvent, LocalHidEvent, MdSpscAudioRing,
    PcmChunkSink, RtEndpointAtomics, RtRenderState, RuntimeError, RuntimeIntent,
    SensitiveBoundaryKind, TimestampedRingAnchor, TransferProtocolMode, TransferSummary,
    MAX_AUDIO_ENDPOINTS,
};
use os_clock::{HostOverrideClock, OsMonotonicClock};
use std::collections::BTreeMap;
use std::ffi::CString;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;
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
    shell_vtable: Option<MdShellVTable>,
    render_ctx: Box<MdAudioRenderContext>,
    /// Stable (boxed) capture-ring handles, one per registered endpoint slot.
    capture_rings: Mutex<BTreeMap<u32, Box<MdAudioCaptureRing>>>,
}

/// Synchronous single-call adapter forwarding `DdcExecutor::set_vcp` into `MdShellVTable.ddc_execute`.
struct ShellVTableDdcExecutor {
    user_data: *mut c_void,
    ddc_execute: extern "C" fn(
        user_data: *mut c_void,
        display_key_utf8: *const c_char,
        vcp_code: u8,
        value: u16,
    ) -> i32,
}

// SAFETY: Constructed on the stack and dropped synchronously before returning from the FFI call.
unsafe impl Send for ShellVTableDdcExecutor {}

impl DdcExecutor for ShellVTableDdcExecutor {
    fn set_vcp(&mut self, display_key: &str, vcp_code: u8, value: u16) -> Result<(), String> {
        let c_key = CString::new(display_key)
            .map_err(|_| "display_key contains interior NUL byte".to_owned())?;
        let rc = (self.ddc_execute)(self.user_data, c_key.as_ptr(), vcp_code, value);
        if rc == 0 {
            Ok(())
        } else {
            Err(format!("shell ddc_execute failed with code {rc}"))
        }
    }
}

impl MdCoreRuntime {
    fn shell_ddc_executor(&self) -> Option<ShellVTableDdcExecutor> {
        let vt = self.shell_vtable?;
        let ddc_execute = vt.ddc_execute?;
        Some(ShellVTableDdcExecutor {
            user_data: self.callbacks.user_data,
            ddc_execute,
        })
    }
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

fn notify_inject_ready(cbs: &MdCoreCallbacks) {
    if let Some(cb) = cbs.on_inject_ready {
        cb(cbs.user_data);
    }
}

fn convert_c_local_hid_event(ev: &MdLocalHidEvent) -> LocalHidEvent {
    LocalHidEvent {
        kind: ev.kind,
        actor_kind: ActorKind::from_u8(ev.actor_kind).unwrap_or(ActorKind::Human),
        hid_usage: HidUsage(ev.hid_usage),
        x: ev.x,
        y: ev.y,
        dx: ev.dx,
        dy: ev.dy,
        flags: ev.flags,
        host_mono_us: ev.host_mono_us,
    }
}

fn convert_inject_event_to_c(ev: InjectEvent) -> MdInjectEvent {
    MdInjectEvent {
        kind: ev.kind,
        actor_kind: ev.actor_kind as u8,
        hid_usage: ev.hid_usage.0,
        param1: ev.param1,
        param2: ev.param2,
        param3: ev.param3,
        flags: ev.flags,
        _reserved: 0,
        actor_id_short: ev.actor_id_short,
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
        if AgentAuthLevel::from_u8(c_cfg.agent_auth_level).is_none() {
            return MdStatus::MdErrInvalidArg;
        }
        // P0-4: Always clamp initial `agent_auth_level` to `AgentAuthLevel::Off` at startup
        // (factory-safe zero-trust default — authorization above `Off` requires explicit
        // `LocalUi + MD_INTENT_FLAG_USER_CONFIRMED` intent after boot).
        let agent_auth_level = AgentAuthLevel::Off;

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
            transfer_engine_v3_enabled: true,
        };

        let clock_source: Arc<dyn MonotonicClockSource> = match cbs.now_mono_us_override {
            Some(override_fn) => Arc::new(HostOverrideClock::new(override_fn, cbs.user_data)),
            None => Arc::new(OsMonotonicClock::new()),
        };

        let runtime = match CoreRuntime::new(rt_cfg, clock_source) {
            Ok(rt) => rt,
            Err(e) => return map_runtime_error(&e),
        };

        let shell_vtable = if cbs.shell_vtable.is_null() {
            None
        } else {
            // SAFETY: Non-null `cbs.shell_vtable` points to a caller-provided versioned struct
            // whose first field `struct_size` indicates its valid byte size for this call.
            let struct_size = unsafe { (*cbs.shell_vtable).struct_size };
            if struct_size >= core::mem::size_of::<MdShellVTable>() {
                // SAFETY: `struct_size >= size_of::<MdShellVTable>()` guarantees the full
                // `MdShellVTable` is readable; copying by value avoids dangling pointers later.
                Some(unsafe { *cbs.shell_vtable })
            } else {
                None
            }
        };

        let initial_gen = runtime.snapshot().generation;
        let boxed = Box::new(MdCoreRuntime {
            runtime,
            callbacks: cbs,
            shell_vtable,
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
            } else if reg.needs_rt_reset {
                let _ = slot.try_reset_if_idle();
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

/// Releases a registered local audio endpoint slot, clearing its control-plane RX pipelines,
/// pumps, and RT render/buffer state without freeing the underlying SPSC rings (RT-safe).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_audio_release_local_endpoint(
    handle: *mut MdCoreRuntime,
    endpoint_slot: u32,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let gen_before = core.runtime.snapshot().generation;
        let res = core.runtime.release_local_audio_endpoint(endpoint_slot);
        if res.is_ok() {
            if let Some(slot) = core.render_ctx.slots.get(endpoint_slot) {
                let _ = slot.try_reset_if_idle();
            }
        }
        notify_if_changed(core, gen_before);
        match res {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Reads lock-free RT + network telemetry for a specific active audio endpoint slot, or
/// aggregates across all active output endpoints when `endpoint_slot == UINT32_MAX`.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle and `out_telemetry` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_audio_read_endpoint_telemetry(
    handle: *mut MdCoreRuntime,
    endpoint_slot: u32,
    out_telemetry: *mut MdAudioEndpointTelemetry,
) -> MdStatus {
    if !out_telemetry.is_null() {
        // SAFETY: Caller guarantees non-null `out_telemetry` is writable.
        unsafe {
            *out_telemetry = MdAudioEndpointTelemetry::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_telemetry.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.read_audio_endpoint_telemetry(endpoint_slot) {
            Ok(t) => {
                // SAFETY: `out_telemetry` was validated non-null above.
                unsafe {
                    *out_telemetry = MdAudioEndpointTelemetry {
                        rendered_frames: t.rendered_frames,
                        underrun_callbacks: t.underrun_callbacks,
                        plc_frames: t.plc_frames,
                        late_drops: t.late_drops,
                        overrun_drops: t.overrun_drops,
                        remote_enqueue_rejects: t.remote_enqueue_rejects,
                        jitter_us: t.jitter_us,
                        net_p99_us: t.net_p99_us,
                        sync_error_us: t.sync_error_us,
                        active_buffered_frames: t.active_buffered_frames,
                        rx_packets: t.rx_packets,
                        lost_packets: t.lost_packets,
                    };
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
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
        let Some(sample_count) = n.checked_mul(2) else {
            return MdRenderResult::default();
        };
        if sample_count > (isize::MAX as usize) / core::mem::size_of::<f32>() {
            return MdRenderResult::default();
        }
        // SAFETY: Caller supplies a writable output buffer of at least `frames * 2` floats.
        let out = unsafe { core::slice::from_raw_parts_mut(out_interleaved_lr, sample_count) };
        // SAFETY: `ctx` was produced by `md_audio_register_local_endpoint` and is kept alive by
        // the owning runtime.
        let ctx = unsafe { &*ctx };
        let outcome = ctx.slots.get(endpoint_slot).and_then(|slot| {
            slot.try_enter_rt(|d| {
                if d.atomics.take_pending_reset() {
                    d.state.discard_ring(&mut d.local);
                    d.state.discard_ring(&mut d.remote);
                    d.state.reset();
                }
                d.state.drain_local(&mut d.local);
                d.state.drain_remote(&mut d.remote);
                let clock = d.clock.snapshot();
                let res = d.state.render_with_reset_control(
                    &mut *out,
                    n,
                    &clock,
                    dac_output_mono_us,
                    &d.atomics,
                    false,
                );
                // If control plane released or rebound this slot concurrently while we were
                // rendering, finish draining/resetting immediately and scrub any telemetry
                // written back during the obsolete callback so the next session starts clean.
                if d.atomics.take_pending_reset() {
                    d.state.discard_ring(&mut d.local);
                    d.state.discard_ring(&mut d.remote);
                    d.state.reset();
                    d.atomics.clear_telemetry_for_reset();
                    out.fill(0.0);
                    return midisplay_runtime::RtRenderOutcome {
                        frames_written: frames,
                        sync_error_us: 0,
                        sync_mode_active: false,
                        underrun: false,
                    };
                }
                res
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

/// 1000 Hz KVM hot-path local HID hook wired to `SymmetricKvmEngine` + Phase 5 `AgentGate`.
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
        {
            // SAFETY: `ev` was checked non-null and is borrowed for the duration of this call.
            let c_ev = unsafe { &*ev };
            // P1-6: Physical local HID hook events MUST always be attributed to `ActorKind::Human`
            // so callers can never bypass `< 1 ms` human preemption by passing uninitialized or
            // non-zero `actor_kind`.
            let mut local_ev = convert_c_local_hid_event(c_ev);
            local_ev.actor_kind = ActorKind::Human;
            let res = core.runtime.kvm_on_local_hid_event(local_ev);
            if res.snapshot_changed {
                notify_snapshot(&core.callbacks, res.new_generation);
            }
            if res.inject_queue_grew {
                notify_inject_ready(&core.callbacks);
            }
            match res.disposition {
                HookDisposition::Swallow => MdHookDisposition::MdHookSwallow,
                HookDisposition::PassThrough | HookDisposition::Transform => {
                    MdHookDisposition::MdHookPassThrough
                }
            }
        }
    )
}

/// Pops pending synthetic HID injection events into caller-provided stack buffer (zero heap alloc).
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
        if cap == 0 {
            return MdStatus::MdOk;
        }
        // SAFETY: `out_buf` was validated non-null and writable for `cap` elements.
        let out_slice = unsafe { core::slice::from_raw_parts_mut(out_buf, cap as usize) };
        let mut scratch = [InjectEvent {
            kind: 0,
            actor_kind: ActorKind::Human,
            hid_usage: HidUsage(0),
            param1: 0,
            param2: 0,
            param3: 0,
            flags: 0,
            actor_id_short: 0,
        }; 64];

        let mut written = 0usize;
        while written < out_slice.len() {
            let chunk = (out_slice.len() - written).min(scratch.len());
            let popped = match core.runtime.kvm_pop_inject_batch(&mut scratch[..chunk]) {
                Ok(n) => n,
                Err(e) => return map_runtime_error(&e),
            };
            if popped == 0 {
                break;
            }
            for i in 0..popped {
                out_slice[written + i] = convert_inject_event_to_c(scratch[i]);
            }
            written += popped;
            if popped < chunk {
                break;
            }
        }
        // SAFETY: `out_count` was validated non-null above.
        unsafe {
            *out_count = written as u32;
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
/// Non-null `slice` must have been returned by a Rust FFI function that writes an owned
/// `MdByteSlice` (such as `md_core_read_snapshot_json`, `md_clipboard_*`, `md_drag_*`,
/// `md_transfer_drr_dequeue`, or `md_path_*`) and must be freed at most once.
#[no_mangle]
pub unsafe extern "C" fn md_core_free_slice(slice: MdByteSlice) {
    if slice.ptr.is_null() || slice.cap == 0 {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: `slice` was returned by Rust `Vec` raw-parts allocation (`vec_into_md_byte_slice`
        // or `md_core_read_snapshot_json`) and is freed at most once.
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
        let mut ddc_exec = core.shell_ddc_executor();
        let ddc_opt = ddc_exec.as_mut().map(|e| e as &mut dyn DdcExecutor);
        match core.runtime.dispatch_intent_with_ddc(&rt_intent, ddc_opt) {
            Ok((new_gen, inject_queue_grew)) => {
                if (c_intent.flags & MD_INTENT_FLAG_DRY_RUN) == 0 {
                    notify_snapshot(&core.callbacks, new_gen);
                }
                if inject_queue_grew {
                    notify_inject_ready(&core.callbacks);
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

/// Looks up a live const runtime handle, returning `None` for null.
///
/// # Safety
/// A non-null `handle` must be a live handle returned by `md_core_create`.
unsafe fn core_ref_const<'a>(handle: *const MdCoreRuntime) -> Option<&'a MdCoreRuntime> {
    if handle.is_null() {
        None
    } else {
        // SAFETY: Caller guarantees the non-null handle is live.
        Some(unsafe { &*handle })
    }
}

/// Transfers ownership of a `Vec<u8>` into an `MdByteSlice` compatible with `md_core_free_slice`.
fn vec_into_md_byte_slice(mut bytes: Vec<u8>) -> MdByteSlice {
    if bytes.is_empty() {
        return MdByteSlice::default();
    }
    let ptr = bytes.as_mut_ptr();
    let len = bytes.len();
    let cap = bytes.capacity();
    core::mem::forget(bytes);
    MdByteSlice { ptr, len, cap }
}

/// Safely borrows a UTF-8 byte slice from raw FFI `(ptr, len)` pointers.
///
/// # Safety
/// When `len > 0`, `ptr` must be non-null and readable for `len` bytes during this call.
unsafe fn read_utf8_slice<'a>(ptr: *const u8, len: usize) -> Result<&'a str, MdStatus> {
    if len == 0 {
        return Ok("");
    }
    if ptr.is_null() {
        return Err(MdStatus::MdErrInvalidArg);
    }
    // SAFETY: Caller guarantees `ptr` is readable for `len` bytes.
    let bytes = unsafe { core::slice::from_raw_parts(ptr, len) };
    core::str::from_utf8(bytes).map_err(|_| MdStatus::MdErrInvalidArg)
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

/// Multi-output local fan-out counterpart to `md_audio_pump_local_capture`.
///
/// Bit `i` (`0 <= i < MD_MAX_AUDIO_ENDPOINTS`) in `local_render_slot_mask` selects registered
/// output endpoint slot `i` to receive local capture frames directly into its
/// `LocalSyncDelayLine` (sharing a unified `max(L_hw_i) + margin` or `D_group` acoustic target
/// without routing local audio through `md_audio_ingest_remote_packet`).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime`. `out_mda2_buf` must be writable for `out_mda2_cap`
/// bytes when `out_mda2_cap > 0`, and `out_mda2_len` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_audio_pump_local_capture_fanout(
    handle: *mut MdCoreRuntime,
    source_slot: u32,
    local_render_slot_mask: u32,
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
        // SAFETY: Ring pointers come from the live runtime; the runtime mutex serialises pump IO.
        let mut src = unsafe { rt::RingConsumer::new(src_reg.capture_ring) };
        let mut producers: Vec<(u32, rt::RingProducer)> = Vec::new();
        for slot in 0..MAX_AUDIO_ENDPOINTS {
            if (local_render_slot_mask & (1u32 << slot)) == 0 {
                continue;
            }
            if let Some(reg) = core.runtime.endpoint_registration(slot) {
                if let Some(local_ring) = reg.local_ring {
                    // SAFETY: `local_ring` is owned by the live runtime and outlives this call.
                    producers.push((slot, unsafe { rt::RingProducer::new(local_ring) }));
                }
            }
        }
        let mut sink_refs: Vec<(u32, &mut dyn PcmChunkSink)> = producers
            .iter_mut()
            .map(|(slot, p)| (*slot, p as &mut dyn PcmChunkSink))
            .collect();
        let out: &mut [u8] = if out_mda2_cap == 0 {
            &mut []
        } else {
            // SAFETY: Caller guarantees `out_mda2_buf` is writable for `out_mda2_cap` bytes.
            unsafe { core::slice::from_raw_parts_mut(out_mda2_buf, out_mda2_cap) }
        };
        let gen_before = core.runtime.snapshot().generation;
        let result = core
            .runtime
            .pump_local_capture_multi(source_slot, &mut src, &mut sink_refs, out);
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

/// Multi-output local fan-out counterpart to `md_audio_pump_local_capture_packets`.
///
/// # Safety
/// Same requirements as `md_audio_pump_local_capture_packets`.
#[no_mangle]
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn md_audio_pump_local_capture_packets_fanout(
    handle: *mut MdCoreRuntime,
    source_slot: u32,
    local_render_slot_mask: u32,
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
        // SAFETY: Ring pointers come from the live runtime; the runtime mutex serialises pump IO.
        let mut src = unsafe { rt::RingConsumer::new(src_reg.capture_ring) };
        let mut producers: Vec<(u32, rt::RingProducer)> = Vec::new();
        for slot in 0..MAX_AUDIO_ENDPOINTS {
            if (local_render_slot_mask & (1u32 << slot)) == 0 {
                continue;
            }
            if let Some(reg) = core.runtime.endpoint_registration(slot) {
                if let Some(local_ring) = reg.local_ring {
                    // SAFETY: `local_ring` is owned by the live runtime and outlives this call.
                    producers.push((slot, unsafe { rt::RingProducer::new(local_ring) }));
                }
            }
        }
        let mut sink_refs: Vec<(u32, &mut dyn PcmChunkSink)> = producers
            .iter_mut()
            .map(|(slot, p)| (*slot, p as &mut dyn PcmChunkSink))
            .collect();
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
        let result = core.runtime.pump_local_capture_packets_multi(
            source_slot,
            &mut src,
            &mut sink_refs,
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

// ===========================================================================
// Phase 2 (M6) Additive C99 FFI Exports: Clipboard, Drag, Multi-Stream File
// Transfer Engine, TCP 49529 DRR Scheduler, and Strict Path Sanitizer
// ===========================================================================

/// Enables (`enabled != 0`) or disables (`enabled == 0`) the M6 v3 file transfer engine
/// (BLAKE3 + adaptive LZ4), dynamically updating `CAP_FILE_PULL_STREAM` (Bit 10) in the
/// published snapshot.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_set_v3_enabled(
    handle: *mut MdCoreRuntime,
    enabled: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime.set_transfer_engine_v3_enabled(enabled != 0),
        )
    })
}

/// Returns `1` if the M6 v3 file transfer engine is enabled on `handle`, or `0` otherwise
/// (including when `handle` is NULL).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_is_v3_enabled(handle: *const MdCoreRuntime) -> u8 {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref_const(handle) }) else {
        return 0;
    };
    ffi_guard!(Some(&core.callbacks), 0, {
        u8::from(core.runtime.transfer_engine_v3_enabled())
    })
}

/// Negotiates the transfer protocol mode against `peer_capability_flags`.
///
/// Returns `3` for `V3` (BLAKE3 + adaptive LZ4), `2` for `V2Legacy` (SHA-256 raw), or `0` on
/// a NULL handle or caught panic.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_negotiate_protocol(
    handle: *const MdCoreRuntime,
    peer_capability_flags: u64,
) -> u8 {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref_const(handle) }) else {
        return 0;
    };
    ffi_guard!(Some(&core.callbacks), 0, {
        match core
            .runtime
            .negotiate_transfer_protocol(peer_capability_flags)
        {
            TransferProtocolMode::V3 => 3,
            TransferProtocolMode::V2Legacy => 2,
        }
    })
}

/// Evaluates a local OS clipboard change JSON request through the 4-layer loop-free clipboard FSM
/// (privacy filter, self-write echo guard, LWW clock, 3-tier routing) and writes the JSON
/// routing decision into `*out_json` (caller must release via `md_core_free_slice`).
///
/// # Safety
/// `handle` must be live; `req_json_ptr` must be readable for `req_json_len` bytes; `out_json`
/// must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_clipboard_observe_local_json(
    handle: *mut MdCoreRuntime,
    req_json_ptr: *const u8,
    req_json_len: usize,
    now_mono_us: i64,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || req_json_ptr.is_null() || req_json_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `req_json_ptr` was checked non-null and readable for `req_json_len` bytes.
        let req_str = match unsafe { read_utf8_slice(req_json_ptr, req_json_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        let gen_before = core.runtime.snapshot().generation;
        let result = core
            .runtime
            .clipboard_observe_local_json(req_str, now_mono_us);
        notify_if_changed(core, gen_before);
        match result {
            Ok(json) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Ingests a remote clipboard JSON event (`0x20` text, `0x21..0x23` blob, `0x24` file index, or
/// `clear_file_index`), updates snapshot M6 fields when mutated, and writes the JSON action +
/// echo-guard info into `*out_json` (caller must release via `md_core_free_slice`).
///
/// # Safety
/// `handle` must be live; `req_json_ptr` must be readable for `req_json_len` bytes; `out_json`
/// must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_clipboard_ingest_remote_json(
    handle: *mut MdCoreRuntime,
    req_json_ptr: *const u8,
    req_json_len: usize,
    now_mono_us: i64,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || req_json_ptr.is_null() || req_json_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `req_json_ptr` was checked non-null and readable for `req_json_len` bytes.
        let req_str = match unsafe { read_utf8_slice(req_json_ptr, req_json_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        let gen_before = core.runtime.snapshot().generation;
        let result = core
            .runtime
            .clipboard_ingest_remote_json(req_str, now_mono_us);
        notify_if_changed(core, gen_before);
        match result {
            Ok(json) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Clears any armed remote file index without triggering a file pull and publishes an updated
/// runtime snapshot.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_clipboard_clear_remote_file_index(
    handle: *mut MdCoreRuntime,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(core, core.runtime.clipboard_clear_remote_file_index())
    })
}

/// Validates a 64-hex clipboard file pull token in constant time against the 16-slot 600 s pool.
///
/// If valid, writes JSON token metadata into `*out_json` (caller must release via
/// `md_core_free_slice`). If invalid or expired, writes `{ NULL, 0, 0 }` and returns `MD_OK`.
///
/// # Safety
/// `handle` must be live; `token_ptr` must be readable for `token_len` bytes when `token_len > 0`;
/// `out_json` must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_clipboard_validate_file_token(
    handle: *mut MdCoreRuntime,
    token_ptr: *const u8,
    token_len: usize,
    now_mono_us: i64,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || (token_len > 0 && token_ptr.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `token_ptr` is readable for `token_len` bytes when non-zero.
        let token = match unsafe { read_utf8_slice(token_ptr, token_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match core.runtime.clipboard_validate_file_token(token, now_mono_us) {
            Ok(Some(json)) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Ok(None) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Authorizes an isolated outbound cross-screen drag (`0x2B`, 30 s one-shot token) with zero
/// clipboard pollution and writes JSON into `*out_json` (caller frees via `md_core_free_slice`).
///
/// # Safety
/// `handle` must be live; `req_json_ptr` must be readable for `req_json_len` bytes; `out_json`
/// must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_drag_authorize_outbound_json(
    handle: *mut MdCoreRuntime,
    req_json_ptr: *const u8,
    req_json_len: usize,
    now_mono_us: i64,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || req_json_ptr.is_null() || req_json_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `req_json_ptr` was checked non-null and readable for `req_json_len` bytes.
        let req_str = match unsafe { read_utf8_slice(req_json_ptr, req_json_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match core
            .runtime
            .drag_authorize_outbound_json(req_str, now_mono_us)
        {
            Ok(json) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Validates and atomically consumes a one-shot outbound cross-screen drag token (`0x2C`, 30 s TTL)
/// in constant time.
///
/// If valid, writes JSON grant metadata into `*out_json` (caller frees via `md_core_free_slice`).
/// If invalid, expired, or already consumed, writes `{ NULL, 0, 0 }` and returns `MD_OK`.
///
/// # Safety
/// `handle` must be live; `token_ptr` must be readable for `token_len` bytes when `token_len > 0`;
/// `out_json` must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_drag_validate_and_consume_token(
    handle: *mut MdCoreRuntime,
    token_ptr: *const u8,
    token_len: usize,
    now_mono_us: i64,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || (token_len > 0 && token_ptr.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `token_ptr` is readable for `token_len` bytes when non-zero.
        let token = match unsafe { read_utf8_slice(token_ptr, token_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match core
            .runtime
            .drag_validate_and_consume_token(token, now_mono_us)
        {
            Ok(Some(json)) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Ok(None) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Revokes active cross-screen drag state.
///
/// Pass `drag_id_ptr = NULL` or `drag_id_len = 0` to revoke all active drag slots, or pass a
/// UTF-8 session ID / drag token hex to revoke only a matching session.
///
/// # Safety
/// `handle` must be live; if `drag_id_len > 0`, `drag_id_ptr` must be readable for `drag_id_len`
/// bytes.
#[no_mangle]
pub unsafe extern "C" fn md_drag_revoke(
    handle: *mut MdCoreRuntime,
    drag_id_ptr: *const u8,
    drag_id_len: usize,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if drag_id_len > 0 && drag_id_ptr.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let drag_id = if drag_id_len == 0 || drag_id_ptr.is_null() {
            None
        } else {
            // SAFETY: `drag_id_ptr` is non-null and readable for `drag_id_len` bytes.
            match unsafe { read_utf8_slice(drag_id_ptr, drag_id_len) } {
                Ok(s) => Some(s),
                Err(status) => return status,
            }
        };
        match core.runtime.drag_revoke(drag_id) {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Upserts an active file transfer summary in the published runtime snapshot (updates
/// `MdCoreSnapshotPod.header.active_transfer_count` and JSON `transfers`).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_upsert_summary(
    handle: *mut MdCoreRuntime,
    transfer_id: u64,
    item_count: u32,
    transferred_bytes: u64,
    total_bytes: u64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(
            core,
            core.runtime.transfer_register_or_update(TransferSummary {
                transfer_id,
                item_count,
                transferred_bytes,
                total_bytes,
            }),
        )
    })
}

/// Removes an active file transfer summary from the runtime snapshot.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_remove_summary(
    handle: *mut MdCoreRuntime,
    transfer_id: u64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(core, core.runtime.transfer_remove(transfer_id))
    })
}

/// Enqueues a bulk wire frame into the TCP 49529 3-class DRR scheduler (`priority`: `0` = P0,
/// `1` = P1, `2` = P2).
///
/// # Safety
/// `handle` must be live; when `data_len > 0`, `data_ptr` must be readable for `data_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_drr_enqueue(
    handle: *mut MdCoreRuntime,
    priority: u8,
    flow_id: u32,
    data_ptr: *const u8,
    data_len: usize,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if data_len > 0 && data_ptr.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let payload = if data_len == 0 {
            Vec::new()
        } else {
            // SAFETY: `data_ptr` is non-null and readable for `data_len` bytes during this call.
            unsafe { core::slice::from_raw_parts(data_ptr, data_len) }.to_vec()
        };
        match core.runtime.drr_enqueue_bulk(priority, flow_id, payload) {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Dequeues the next scheduled bulk wire frame from the TCP 49529 DRR scheduler (`P0 > P1 > P2`).
///
/// If the queue is empty, writes `{ NULL, 0, 0 }` to `*out_data` and returns `MD_OK`.
/// Non-null payloads written into `*out_data` must be released via `md_core_free_slice`.
/// `out_priority` and `out_flow_id` may be NULL if the caller does not need them.
///
/// # Safety
/// `handle` must be live; `out_data` must be a valid writable `MdByteSlice` pointer; non-null
/// `out_priority` and `out_flow_id` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_drr_dequeue(
    handle: *mut MdCoreRuntime,
    out_priority: *mut u8,
    out_flow_id: *mut u32,
    out_data: *mut MdByteSlice,
) -> MdStatus {
    if !out_data.is_null() {
        // SAFETY: Caller guarantees non-null `out_data` is writable.
        unsafe {
            *out_data = MdByteSlice::default();
        }
    }
    if !out_priority.is_null() {
        // SAFETY: Caller guarantees non-null `out_priority` is writable.
        unsafe {
            *out_priority = 0;
        }
    }
    if !out_flow_id.is_null() {
        // SAFETY: Caller guarantees non-null `out_flow_id` is writable.
        unsafe {
            *out_flow_id = 0;
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_data.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.drr_dequeue_bulk() {
            Ok(Some((priority, flow_id, data))) => {
                if !out_priority.is_null() {
                    // SAFETY: Non-null `out_priority` is writable per the contract.
                    unsafe {
                        *out_priority = priority;
                    }
                }
                if !out_flow_id.is_null() {
                    // SAFETY: Non-null `out_flow_id` is writable per the contract.
                    unsafe {
                        *out_flow_id = flow_id;
                    }
                }
                // SAFETY: `out_data` was validated non-null above.
                unsafe {
                    *out_data = vec_into_md_byte_slice(data);
                }
                MdStatus::MdOk
            }
            Ok(None) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Drops all queued frames belonging to `flow_id` in the TCP 49529 DRR scheduler.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_transfer_drr_cancel_flow(
    handle: *mut MdCoreRuntime,
    flow_id: u32,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.drr_cancel_flow(flow_id) {
            Ok(()) => MdStatus::MdOk,
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Validates and normalizes a cross-platform relative path (`raw_ptr[0..raw_len]`).
///
/// On success, writes the normalized forward-slash UTF-8 relative path into `*out_utf8`
/// (caller must release via `md_core_free_slice`) and returns `MD_OK`. Rejects traversal,
/// absolute/UNC paths, drive letters/ADS colons, control bytes, trailing spaces/dots, and
/// Windows reserved device names with `MD_ERR_INVALID_ARG`.
///
/// # Safety
/// `raw_ptr` must be readable for `raw_len` bytes; `out_utf8` must be a valid writable
/// `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_path_sanitize_relative(
    raw_ptr: *const u8,
    raw_len: usize,
    out_utf8: *mut MdByteSlice,
) -> MdStatus {
    if !out_utf8.is_null() {
        // SAFETY: Caller guarantees non-null `out_utf8` is writable.
        unsafe {
            *out_utf8 = MdByteSlice::default();
        }
    }
    if out_utf8.is_null() || raw_ptr.is_null() || raw_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(None, MdStatus::MdErrInternalPanic, {
        // SAFETY: `raw_ptr` was validated non-null and readable for `raw_len` bytes.
        let raw = match unsafe { read_utf8_slice(raw_ptr, raw_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match CoreRuntime::sanitize_relative_path(raw) {
            Ok(clean) => {
                // SAFETY: `out_utf8` was validated non-null above.
                unsafe {
                    *out_utf8 = vec_into_md_byte_slice(clean.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(_) => MdStatus::MdErrInvalidArg,
        }
    })
}

/// Atomically commits a staging file into `dest_dir/desired_name` without ever overwriting an
/// existing file (automatically choosing `<stem> (1).<ext>`, `<stem> (2).<ext>`, ... on
/// exact or case-folded collisions).
///
/// On success, writes the final committed UTF-8 path into `*out_final_path_utf8` (caller must
/// release via `md_core_free_slice`) and returns `MD_OK`.
///
/// # Safety
/// `staging_ptr`, `dest_dir_ptr`, and `desired_name_ptr` must be readable for their respective
/// byte lengths; `out_final_path_utf8` must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_path_commit_staging_no_overwrite(
    staging_ptr: *const u8,
    staging_len: usize,
    dest_dir_ptr: *const u8,
    dest_dir_len: usize,
    desired_name_ptr: *const u8,
    desired_name_len: usize,
    out_final_path_utf8: *mut MdByteSlice,
) -> MdStatus {
    if !out_final_path_utf8.is_null() {
        // SAFETY: Caller guarantees non-null `out_final_path_utf8` is writable.
        unsafe {
            *out_final_path_utf8 = MdByteSlice::default();
        }
    }
    if out_final_path_utf8.is_null()
        || staging_ptr.is_null()
        || staging_len == 0
        || dest_dir_ptr.is_null()
        || dest_dir_len == 0
        || desired_name_ptr.is_null()
        || desired_name_len == 0
    {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(None, MdStatus::MdErrInternalPanic, {
        // SAFETY: Input pointers were validated non-null and readable for their lengths.
        let staging = match unsafe { read_utf8_slice(staging_ptr, staging_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        // SAFETY: Input pointers were validated non-null and readable for their lengths.
        let dest_dir = match unsafe { read_utf8_slice(dest_dir_ptr, dest_dir_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        // SAFETY: Input pointers were validated non-null and readable for their lengths.
        let desired_name = match unsafe { read_utf8_slice(desired_name_ptr, desired_name_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match CoreRuntime::commit_staging_no_overwrite(
            Path::new(staging),
            Path::new(dest_dir),
            desired_name,
        ) {
            Ok(final_path) => {
                let utf8 = final_path.to_string_lossy().into_owned();
                // SAFETY: `out_final_path_utf8` was validated non-null above.
                unsafe {
                    *out_final_path_utf8 = vec_into_md_byte_slice(utf8.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(CommitError::InvalidPath(_)) => MdStatus::MdErrInvalidArg,
            Err(
                CommitError::StagingMissing(_)
                | CommitError::StagingIsNotRegularFile(_)
                | CommitError::DestDirInvalid(_)
                | CommitError::TooManyCollisions
                | CommitError::Io(_),
            ) => MdStatus::MdErrIo,
        }
    })
}

// ===========================================================================
// Phase 3 Additive C99 FFI Exports: M5 Symmetric KVM, M3/M4 DisplaySync,
// and Phase 5 AI Agent Gate + Keyed-BLAKE3 Audit Chain
// ===========================================================================

/// Enables (`enabled != 0`) or disables (`enabled == 0`) the M5 v3 Symmetric KVM engine.
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_set_engine_v3_enabled(
    handle: *mut MdCoreRuntime,
    enabled: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        status_gen(core, core.runtime.kvm_set_engine_v3_enabled(enabled != 0))
    })
}

/// Registers a peer host in `SymmetricKvmEngine` (`host_os_kind`: `0=MacOs`, `1=Windows`,
/// `2=Linux`, `3=Ohos`).
///
/// # Safety
/// `handle` must be live; `host_id_utf8` must be a valid NUL-terminated 36-char lowercase UUID.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_register_peer(
    handle: *mut MdCoreRuntime,
    host_id_utf8: *const c_char,
    host_os_kind: u8,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if host_id_utf8.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    let Some(os) = host_os_kind_from_u8(host_os_kind) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `host_id_utf8` was validated non-null and borrowed for this call.
        let host_str = match unsafe { read_c_str(host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let Ok(host_id) = HostId::parse(&host_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        let gen_before = core.runtime.snapshot().generation;
        match core.runtime.kvm_register_peer(host_id, os) {
            Ok(_) => {
                notify_if_changed(core, gen_before);
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Unregisters a disconnected peer host from `SymmetricKvmEngine`, sweeping any keys it still held.
///
/// # Safety
/// `handle` must be live; `host_id_utf8` must be a valid NUL-terminated 36-char lowercase UUID.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_unregister_peer(
    handle: *mut MdCoreRuntime,
    host_id_utf8: *const c_char,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if host_id_utf8.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `host_id_utf8` was validated non-null and borrowed for this call.
        let host_str = match unsafe { read_c_str(host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let Ok(host_id) = HostId::parse(&host_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        let gen_before = core.runtime.snapshot().generation;
        match core.runtime.kvm_unregister_peer(&host_id) {
            Ok((_, inject_grew)) => {
                notify_if_changed(core, gen_before);
                if inject_grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Updates link telemetry for a KVM peer (`wired != 0` indicates wired link), advancing adaptive
/// polling rate (`1000 / 500 / 250 Hz`) and `min_peer_rtt_us`.
///
/// # Safety
/// `handle` must be live; `host_id_utf8` must be a valid NUL-terminated 36-char lowercase UUID.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_update_peer_rtt(
    handle: *mut MdCoreRuntime,
    host_id_utf8: *const c_char,
    rtt_us: u32,
    wired: u8,
    loss_permille: u16,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if host_id_utf8.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `host_id_utf8` was validated non-null and borrowed for this call.
        let host_str = match unsafe { read_c_str(host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let Ok(host_id) = HostId::parse(&host_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        let gen_before = core.runtime.snapshot().generation;
        match core
            .runtime
            .kvm_update_peer_rtt(&host_id, rtt_us, wired != 0, loss_permille)
        {
            Ok(_) => {
                notify_if_changed(core, gen_before);
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Decodes and ingests an inbound `0x32 KvmInputBatch` binary frame from `source_host_id_utf8`.
///
/// Fires `on_inject_ready` if synthetic injection events became available.
///
/// # Safety
/// `handle` must be live; `source_host_id_utf8` must be a valid NUL-terminated UUID; `bytes_ptr`
/// must be readable for `bytes_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_ingest_remote_batch(
    handle: *mut MdCoreRuntime,
    source_host_id_utf8: *const c_char,
    bytes_ptr: *const u8,
    bytes_len: usize,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if source_host_id_utf8.is_null() || bytes_ptr.is_null() || bytes_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `source_host_id_utf8` was validated non-null and borrowed for this call.
        let host_str = match unsafe { read_c_str(source_host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let Ok(host_id) = HostId::parse(&host_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: `bytes_ptr` was validated non-null and readable for `bytes_len` bytes.
        let bytes = unsafe { core::slice::from_raw_parts(bytes_ptr, bytes_len) };
        let gen_before = core.runtime.snapshot().generation;
        let res = core
            .runtime
            .kvm_ingest_remote_batch(&host_id, bytes, now_mono_us);
        notify_if_changed(core, gen_before);
        match res {
            Ok(grew) => {
                if grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Decodes and ingests an inbound 34-byte UDP `"MDK1"` 1000 Hz mouse micro-frame.
///
/// Fires `on_inject_ready` if a synthetic injection event became available.
///
/// # Safety
/// `handle` must be live; `source_host_id_utf8` must be a valid NUL-terminated UUID; `bytes_ptr`
/// must be readable for `bytes_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_ingest_mdk1(
    handle: *mut MdCoreRuntime,
    source_host_id_utf8: *const c_char,
    bytes_ptr: *const u8,
    bytes_len: usize,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if source_host_id_utf8.is_null() || bytes_ptr.is_null() || bytes_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `source_host_id_utf8` was validated non-null and borrowed for this call.
        let host_str = match unsafe { read_c_str(source_host_id_utf8) } {
            Ok(Some(s)) => s,
            _ => return MdStatus::MdErrInvalidArg,
        };
        let Ok(host_id) = HostId::parse(&host_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: `bytes_ptr` was validated non-null and readable for `bytes_len` bytes.
        let bytes = unsafe { core::slice::from_raw_parts(bytes_ptr, bytes_len) };
        match core
            .runtime
            .kvm_ingest_remote_mdk1(&host_id, bytes, now_mono_us)
        {
            Ok(grew) => {
                if grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Advances KVM & Phase 5 AI Agent timers (motion lease idle expiry, key merge drain, 1500 ms
/// anti-stuck-key watchdog, 5000 ms AI Agent lease TTL expiry, and adaptive polling tier).
///
/// # Safety
/// `handle` must be a live `MdCoreRuntime` handle if non-null.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_tick(
    handle: *mut MdCoreRuntime,
    now_mono_us: i64,
    now_unified_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.kvm_tick(now_mono_us, now_unified_us) {
            Ok((inject_grew, snapshot_changed, new_gen)) => {
                if snapshot_changed {
                    notify_snapshot(&core.callbacks, new_gen);
                }
                if inject_grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Performs an `O(1)` 4-OS USB HID Page `0x07` keymap lookup (`hid`, `macos`, `windows_vk`,
/// `windows_scancode`, `linux_evdev`, `ohos`) and writes JSON into `*out_json` (caller frees via
/// `md_core_free_slice`).
///
/// # Safety
/// `handle` must be live; `req_json_ptr` must be readable for `req_json_len` bytes; `out_json`
/// must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_hid_map_lookup_json(
    handle: *mut MdCoreRuntime,
    req_json_ptr: *const u8,
    req_json_len: usize,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || req_json_ptr.is_null() || req_json_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `req_json_ptr` was validated non-null and readable for `req_json_len` bytes.
        let req_str = match unsafe { read_utf8_slice(req_json_ptr, req_json_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match core.runtime.kvm_hid_map_lookup_json(req_str) {
            Ok(json) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Multiplexed JSON command surface for M3/M4 `DisplaySyncCoordinator` (`apply_topology`,
/// `query_topology`, `local_seam_warp`, `edge_glow`, `calibration`, `port_host_eval`,
/// `port_host_codec`, `off_host_eval`, `ddc_relay`, `summary`).
///
/// Automatically invokes `MdShellVTable.ddc_execute` for local/incoming DDC commands when wired.
/// Caller must free `*out_json` via `md_core_free_slice`.
///
/// # Safety
/// `handle` must be live; `req_json_ptr` must be readable for `req_json_len` bytes; `out_json`
/// must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_display_command_json(
    handle: *mut MdCoreRuntime,
    req_json_ptr: *const u8,
    req_json_len: usize,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    if !out_json.is_null() {
        // SAFETY: Caller guarantees non-null `out_json` is writable.
        unsafe {
            *out_json = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_json.is_null() || req_json_ptr.is_null() || req_json_len == 0 {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `req_json_ptr` was validated non-null and readable for `req_json_len` bytes.
        let req_str = match unsafe { read_utf8_slice(req_json_ptr, req_json_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        let mut ddc_exec = core.shell_ddc_executor();
        let ddc_opt = ddc_exec.as_mut().map(|e| e as &mut dyn DdcExecutor);
        let gen_before = core.runtime.snapshot().generation;
        let res = core.runtime.display_command_json(req_str, ddc_opt);
        notify_if_changed(core, gen_before);
        match res {
            Ok(json) => {
                // SAFETY: `out_json` was validated non-null above.
                unsafe {
                    *out_json = vec_into_md_byte_slice(json.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Notifies the Phase 5 AI Agent Gate of an OS sensitive security boundary signal
/// (`0=Cleared`, `1=Winlogon`, `2=ScreenSaver`, `3=SessionLocked`, `4=PasswordField`,
/// `5=SecureEventInput`, `6=AxSecureTextField`).
///
/// Immediately suspends any active/observe lease to `AwaitingConfirm`, sweeps ONLY AI Agent keys,
/// fires `on_inject_ready` and `on_snapshot_changed`, and appends a Keyed-BLAKE3 audit record.
///
/// # Safety
/// `handle` must be live; if `detail_utf8_len > 0`, `detail_utf8_ptr` must be readable for
/// `detail_utf8_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_agent_notify_sensitive_boundary(
    handle: *mut MdCoreRuntime,
    boundary_kind: u8,
    detail_utf8_ptr: *const u8,
    detail_utf8_len: usize,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    let Some(kind) = SensitiveBoundaryKind::from_u8(boundary_kind) else {
        return MdStatus::MdErrInvalidArg;
    };
    if detail_utf8_len > 0 && detail_utf8_ptr.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        let detail = if detail_utf8_len == 0 || detail_utf8_ptr.is_null() {
            ""
        } else {
            // SAFETY: `detail_utf8_ptr` was validated non-null and readable for `detail_utf8_len` bytes.
            match unsafe { read_utf8_slice(detail_utf8_ptr, detail_utf8_len) } {
                Ok(s) => s,
                Err(status) => return status,
            }
        };
        match core
            .runtime
            .agent_notify_sensitive_boundary(kind, detail, now_mono_us)
        {
            Ok((inject_grew, snapshot_changed, new_gen)) => {
                if snapshot_changed {
                    notify_snapshot(&core.callbacks, new_gen);
                }
                if inject_grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Submits a single AI Agent synthetic input event, gated by Phase 5 `AgentGate`
/// (`Off`/`ObserveOnly`/`PausedByHuman`/`AwaitingConfirm`/expired returns `MD_ERR_PERMISSION_DENIED`).
///
/// Fires `on_inject_ready` and `on_snapshot_changed` on admission.
///
/// # Safety
/// `handle` must be live and `event` must point to a valid readable `MdLocalHidEvent`.
#[no_mangle]
pub unsafe extern "C" fn md_agent_submit_input(
    handle: *mut MdCoreRuntime,
    lease_id: u64,
    actor_short_id: u64,
    event: *const MdLocalHidEvent,
    now_mono_us: i64,
) -> MdStatus {
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if event.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `event` was validated non-null and is borrowed for this call.
        let c_ev = unsafe { &*event };
        let mut local_ev = convert_c_local_hid_event(c_ev);
        local_ev.actor_kind = ActorKind::AiAgent;
        let gen_before = core.runtime.snapshot().generation;
        let res = core
            .runtime
            .agent_submit_input(lease_id, actor_short_id, local_ev, now_mono_us);
        notify_if_changed(core, gen_before);
        match res {
            Ok((inject_grew, _)) => {
                if inject_grew {
                    notify_inject_ready(&core.callbacks);
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Exports the retained Keyed-BLAKE3 hash-chained AI Agent audit log as UTF-8 JSONL into
/// `*out_jsonl` (caller must release via `md_core_free_slice`).
///
/// # Safety
/// `handle` must be live and `out_jsonl` must be a valid writable `MdByteSlice` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_agent_export_audit_jsonl(
    handle: *mut MdCoreRuntime,
    out_jsonl: *mut MdByteSlice,
) -> MdStatus {
    if !out_jsonl.is_null() {
        // SAFETY: Caller guarantees non-null `out_jsonl` is writable.
        unsafe {
            *out_jsonl = MdByteSlice::default();
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_jsonl.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        match core.runtime.agent_export_audit_jsonl() {
            Ok(jsonl) => {
                // SAFETY: `out_jsonl` was validated non-null above.
                unsafe {
                    *out_jsonl = vec_into_md_byte_slice(jsonl.into_bytes());
                }
                MdStatus::MdOk
            }
            Err(e) => map_runtime_error(&e),
        }
    })
}

/// Verifies a Keyed-BLAKE3 hash-chained AI Agent audit JSONL log against this runtime's MAC key.
///
/// On success, writes the verified entry count into `*out_valid_count` and returns `MD_OK`.
/// On any tampering, broken chain link, sequence gap, or wrong key, writes `0` into
/// `*out_valid_count` and returns `MD_ERR_PROTO`.
///
/// # Safety
/// `handle` must be live; when `jsonl_len > 0`, `jsonl_ptr` must be readable for `jsonl_len`
/// bytes; `out_valid_count` must be a valid writable `u32` pointer.
#[no_mangle]
pub unsafe extern "C" fn md_agent_verify_audit_jsonl(
    handle: *mut MdCoreRuntime,
    jsonl_ptr: *const u8,
    jsonl_len: usize,
    out_valid_count: *mut u32,
) -> MdStatus {
    if !out_valid_count.is_null() {
        // SAFETY: Caller guarantees non-null `out_valid_count` is writable.
        unsafe {
            *out_valid_count = 0;
        }
    }
    // SAFETY: Caller passes a live handle or null.
    let Some(core) = (unsafe { core_ref(handle) }) else {
        return MdStatus::MdErrInvalidArg;
    };
    if out_valid_count.is_null() || (jsonl_len > 0 && jsonl_ptr.is_null()) {
        return MdStatus::MdErrInvalidArg;
    }
    ffi_guard!(Some(&core.callbacks), MdStatus::MdErrInternalPanic, {
        // SAFETY: `jsonl_ptr` is readable for `jsonl_len` bytes when non-zero.
        let jsonl = match unsafe { read_utf8_slice(jsonl_ptr, jsonl_len) } {
            Ok(s) => s,
            Err(status) => return status,
        };
        match core.runtime.agent_verify_audit_jsonl(jsonl) {
            Ok(count) => {
                // SAFETY: `out_valid_count` was validated non-null above.
                unsafe {
                    *out_valid_count = count.min(u32::MAX as usize) as u32;
                }
                MdStatus::MdOk
            }
            Err(_) => MdStatus::MdErrProto,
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

mod media;
pub use media::*;
mod file_chunk;
pub use file_chunk::*;

#[repr(C)]
pub struct MdV2Batch {
    pub base_us: i64,
    pub lease_us: i64,
    pub first_seq: u32,
    pub session_id: u32,
    pub flags: u16,
    pub count: u16,
}

#[repr(C)]
pub struct MdV2Record {
    pub kind: u8,
    pub arg: u8,
    pub code: u16,
    pub x: i32,
    pub y: i32,
    pub offset_us: u32,
}

const _: () = assert!(core::mem::size_of::<MdV2Record>() == 16);
const _: () = assert!(core::mem::size_of::<MdV2Batch>() == 32);

/// Decode the native v2 0x32 layout, distinct from the v3 agent format.
/// # Safety
/// Input is readable for len bytes. Header and records are nonoverlapping
/// writable storage for one header and capacity records, disjoint from input.
#[no_mangle]
pub unsafe extern "C" fn md_kvm_decode_v2(
    data: *const u8,
    len: usize,
    header: *mut MdV2Batch,
    records: *mut MdV2Record,
    capacity: usize,
) -> i32 {
    if data.is_null() || header.is_null() || records.is_null() || len > 28 + 128 * 16 {
        return -1;
    }
    std::panic::catch_unwind(|| {
        // SAFETY: checked non-null and bounded; caller supplies readable bytes.
        let bytes = unsafe { std::slice::from_raw_parts(data, len) };
        let Some(batch) = midisplay_runtime::kvm_v2::Batch::parse(bytes) else {
            return -7;
        };
        if batch.count > capacity {
            return -3;
        }
        // SAFETY: output capacity checked against validated event count.
        unsafe {
            for (i, (kind, arg, code, x, y, offset_us)) in batch.records().enumerate() {
                records.add(i).write(MdV2Record { kind, arg, code, x, y, offset_us });
            }
            header.write(MdV2Batch {
                base_us: batch.base,
                lease_us: batch.lease,
                first_seq: batch.seq,
                session_id: batch.session,
                flags: batch.flags,
                count: batch.count as u16,
            });
        }
        0
    }).unwrap_or(-99)
}

mod native_state;
pub use native_state::*;
mod control;
pub use control::*;
