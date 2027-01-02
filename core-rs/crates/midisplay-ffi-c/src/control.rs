//! Additive C99 Control-Plane FFI exports (`md_control_*`) for macOS (Swift) and Windows (C++)
//! engines.
//!
//! Exposes `midisplay-control`'s three-tier storage manager (`config.toml` / `state.json` /
//! `secrets.json`), parent-directory hot-reload watcher, §2.5 legacy migration engine,
//! canonical selector resolver, and dual-channel JSON-RPC 2.0 NDJSON IPC server.
//!
//! Memory ownership contract:
//! - Every `MdByteSlice` returned by `md_control_*` is allocated by Rust and must be freed
//!   via `md_core_free_slice`.
//! - Inside `MdControlRpcDispatchFn`, host code must populate `out_response_json` using
//!   `md_control_alloc_slice` so Rust frees it with the matching allocator (safe across MSVC `/MD`).

use crate::types::{MdByteSlice, MdLogFn, MdStatus, MD_CORE_ABI_VERSION};
use core::ffi::{c_char, c_void, CStr};
use midisplay_control::{
    parse_and_validate_toml, resolve_target, ConfigChangeEvent, ControlServer, EngineInfo,
    ErrorCode, LegacySource, PeerIdentitySecrets, RpcError, SelectorContext, StorageManager,
    StoragePaths, TargetCandidate,
};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::ffi::CString;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;
use std::sync::Arc;

/// Main local control channel (`engine.sock` / `\\.\pipe\MiDisplayEngine_<SID>`).
pub const MD_CONTROL_CHANNEL_CONTROL: u8 = 0;
/// Restricted AI Agent channel (`engine-agent.sock` / `\\.\pipe\MiDisplayAgent_<SID>`).
/// Server unconditionally forces `MD_CONTROL_ACTOR_AGENT` and `MdIntentOriginAiAgent`.
pub const MD_CONTROL_CHANNEL_AGENT: u8 = 1;

/// Effective caller actor: local human CLI / GUI.
pub const MD_CONTROL_ACTOR_HUMAN: u8 = 0;
/// Effective caller actor: AI Agent / MCP.
pub const MD_CONTROL_ACTOR_AGENT: u8 = 1;

/// Host JSON-RPC 2.0 domain dispatch callback.
///
/// Return value convention:
/// - `0` (`MD_OK`): `out_response_json` (allocated via `md_control_alloc_slice`) contains the
///   JSON-RPC `result` value (or empty slice -> JSON `null`).
/// - `1`: `out_response_json` contains a full JSON-RPC error object
///   `{"code": -32002, "message": "...", "data": {"code": "NOT_FOUND", ...}}`.
/// - `< 0`: negative JSON-RPC error code (e.g. `-32601` MethodNotFound, `-32602` InvalidParams,
///   `-32001..-32008`). If `out_response_json` is non-empty UTF-8, it is used as error message.
pub type MdControlRpcDispatchFn = Option<
    extern "C" fn(
        user_data: *mut c_void,
        channel: u8,
        effective_actor: u8,
        intent_flags: u32,
        peer_pid: u32,
        method_utf8: *const c_char,
        params_json_ptr: *const u8,
        params_json_len: usize,
        out_response_json: *mut MdByteSlice,
    ) -> i32,
>;

/// Callback invoked whenever `config.toml` reloads (`ok = 1`) or fails external validation (`ok = 0`).
pub type MdControlConfigReloadFn = Option<
    extern "C" fn(
        user_data: *mut c_void,
        ok: u8,
        payload_json_ptr: *const u8,
        payload_json_len: usize,
    ),
>;

/// Configuration passed to `md_control_create` (borrowed for the duration of the call).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct MdControlHostConfig {
    pub abi_version: u32,
    pub config_dir_override_utf8: *const c_char,
    pub engine_version_utf8: *const c_char,
    pub host_id_utf8: *const c_char,
    pub headless_mode: u8,
    pub enable_file_watcher: u8,
    pub _reserved: [u8; 6],
    pub user_data: *mut c_void,
    pub on_rpc_dispatch: MdControlRpcDispatchFn,
    pub on_config_reload: MdControlConfigReloadFn,
    pub on_log: MdLogFn,
}

/// Opaque handle owning the three-tier `StorageManager` and dual-channel `ControlServer`.
pub struct MdControlHost {
    storage: Arc<StorageManager>,
    server: ControlServer,
    enable_file_watcher: bool,
    user_data_addr: usize,
    on_log: MdLogFn,
}

#[derive(Clone, Copy)]
struct SendPtr(usize);

impl SendPtr {
    fn as_ptr(self) -> *mut c_void {
        self.0 as *mut c_void
    }
}

fn alloc_rust_slice(bytes: &[u8]) -> MdByteSlice {
    if bytes.is_empty() {
        return MdByteSlice::default();
    }
    let mut vec = bytes.to_vec();
    let slice = MdByteSlice {
        ptr: vec.as_mut_ptr(),
        len: vec.len(),
        cap: vec.capacity(),
    };
    core::mem::forget(vec);
    slice
}

unsafe fn take_rust_slice(slice: MdByteSlice) -> Vec<u8> {
    if slice.ptr.is_null() || slice.cap == 0 {
        return Vec::new();
    }
    // SAFETY: Caller populated `slice` via `md_control_alloc_slice` using the same Rust allocator.
    unsafe { Vec::from_raw_parts(slice.ptr, slice.len, slice.cap) }
}

unsafe fn write_json_slice(out: *mut MdByteSlice, val: &Value) -> MdStatus {
    if out.is_null() {
        return MdStatus::MdErrInvalidArg;
    }
    let Ok(bytes) = serde_json::to_vec(val) else {
        return MdStatus::MdErrInternalPanic;
    };
    // SAFETY: `out` checked non-null; caller owns returned slice and frees via `md_core_free_slice`.
    unsafe {
        *out = alloc_rust_slice(&bytes);
    }
    MdStatus::MdOk
}

unsafe fn read_opt_cstr<'a>(ptr: *const c_char) -> Option<&'a str> {
    if ptr.is_null() {
        return None;
    }
    // SAFETY: Caller supplies a valid NUL-terminated UTF-8 string when non-null.
    unsafe { CStr::from_ptr(ptr).to_str().ok() }
}

unsafe fn read_byte_slice<'a>(ptr: *const u8, len: usize) -> Result<&'a [u8], MdStatus> {
    if len == 0 {
        return Ok(&[]);
    }
    if ptr.is_null() {
        return Err(MdStatus::MdErrInvalidArg);
    }
    // SAFETY: Caller guarantees `ptr` is readable for `len` bytes.
    Ok(unsafe { core::slice::from_raw_parts(ptr, len) })
}

fn control_log(user_data: SendPtr, on_log: MdLogFn, level: u8, msg: &str) {
    if let Some(f) = on_log {
        if let (Ok(dom), Ok(m)) = (CString::new("control"), CString::new(msg)) {
            f(user_data.as_ptr(), level, dom.as_ptr(), m.as_ptr());
        }
    }
}

/// Allocates a Rust-owned `MdByteSlice` copying `len` bytes from `data`.
/// Used inside `MdControlRpcDispatchFn` to return response JSON safely across FFI boundaries.
///
/// # Safety
/// `data` must be readable for `len` bytes when `len > 0`, and `out_slice` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_alloc_slice(
    data: *const u8,
    len: usize,
    out_slice: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        if out_slice.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: Caller guarantees `data` is readable for `len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(data, len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: `out_slice` checked non-null and writable by caller contract.
        unsafe {
            *out_slice = alloc_rust_slice(bytes);
        }
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Creates a new `MdControlHost` backed by 3-tier storage and dual-channel IPC server.
/// Call `md_control_start_ipc` to begin listening and watching `config.toml`.
///
/// # Safety
/// `cfg` must point to a valid `MdControlHostConfig` and `out_host` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_create(
    cfg: *const MdControlHostConfig,
    out_host: *mut *mut MdControlHost,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        if cfg.is_null() || out_host.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: `cfg` checked non-null.
        let c = unsafe { *cfg };
        if c.abi_version != MD_CORE_ABI_VERSION {
            return MdStatus::MdErrInvalidArg;
        }

        // SAFETY: Optional NUL-terminated UTF-8 config directory override pointer.
        let override_dir = unsafe { read_opt_cstr(c.config_dir_override_utf8) }
            .filter(|s| !s.is_empty())
            .map(Path::new);
        let paths = match StoragePaths::resolve(override_dir) {
            Ok(p) => p,
            Err(_) => return MdStatus::MdErrIo,
        };
        let storage = match StorageManager::open(paths) {
            Ok(m) => Arc::new(m),
            Err(_) => return MdStatus::MdErrIo,
        };

        let mut engine_info = EngineInfo::default();
        // SAFETY: Optional NUL-terminated UTF-8 engine version string.
        if let Some(ver) = unsafe { read_opt_cstr(c.engine_version_utf8) }.filter(|s| !s.is_empty())
        {
            engine_info.engine_version = ver.to_owned();
        }
        // SAFETY: Optional NUL-terminated UTF-8 host ID string.
        if let Some(hid) = unsafe { read_opt_cstr(c.host_id_utf8) }.filter(|s| !s.is_empty()) {
            engine_info.host_id = hid.to_owned();
        }
        engine_info.mode = if c.headless_mode != 0 {
            "headless".to_owned()
        } else {
            "desktop".to_owned()
        };

        let user_data_ptr = SendPtr(c.user_data as usize);
        let dispatch_cb = c.on_rpc_dispatch;

        let server = ControlServer::new(
            engine_info,
            Arc::clone(&storage),
            Arc::new(move |caller, method, params| {
                let Some(cb) = dispatch_cb else {
                    return Err(RpcError::new(
                        ErrorCode::MethodNotFound,
                        format!("no host RPC dispatcher registered for '{method}'"),
                    ));
                };
                let c_method = CString::new(method).map_err(|_| {
                    RpcError::new(ErrorCode::InvalidParams, "method name contains NUL")
                })?;
                let params_bytes = serde_json::to_vec(params).map_err(|e| {
                    RpcError::new(ErrorCode::InternalError, format!("encode params: {e}"))
                })?;
                let mut out_slice = MdByteSlice::default();
                let rc = cb(
                    user_data_ptr.as_ptr(),
                    caller.channel.as_u8(),
                    caller.effective_actor.as_u8(),
                    caller.intent_flags,
                    caller.peer_pid,
                    c_method.as_ptr(),
                    params_bytes.as_ptr(),
                    params_bytes.len(),
                    &mut out_slice,
                );
                // SAFETY: Host callback populates `out_slice` via `md_control_alloc_slice` or leaves null.
                let resp_bytes = unsafe { take_rust_slice(out_slice) };
                if rc == 0 {
                    if resp_bytes.is_empty() {
                        return Ok(Value::Null);
                    }
                    serde_json::from_slice::<Value>(&resp_bytes).map_err(|e| {
                        RpcError::new(
                            ErrorCode::InternalError,
                            format!("host returned invalid JSON for '{method}': {e}"),
                        )
                    })
                } else if rc == 1 {
                    serde_json::from_slice::<RpcError>(&resp_bytes)
                        .map_err(|_| {
                            let msg = String::from_utf8_lossy(&resp_bytes).into_owned();
                            RpcError::new(ErrorCode::InternalError, msg)
                        })
                        .and_then(Err)
                } else {
                    let code = ErrorCode::from_rpc_code(rc);
                    let msg = if resp_bytes.is_empty() {
                        format!("method '{method}' failed with code {rc}")
                    } else {
                        String::from_utf8_lossy(&resp_bytes).into_owned()
                    };
                    Err(RpcError::new(code, msg))
                }
            }),
        );

        let broadcaster = server.broadcaster();
        let reload_cb = c.on_config_reload;
        storage.set_reload_callback(Some(Arc::new(move |ev| match &ev {
            ConfigChangeEvent::Reloaded {
                source,
                changed_sections,
                config,
            } => {
                broadcaster.broadcast(
                    "config",
                    "config.reloaded",
                    false,
                    json!({
                        "source": source,
                        "changed_sections": changed_sections,
                    }),
                );
                if let Some(cb) = reload_cb {
                    if let Ok(bytes) = serde_json::to_vec(&json!({
                        "source": source,
                        "changed_sections": changed_sections,
                        "config": config,
                    })) {
                        cb(user_data_ptr.as_ptr(), 1, bytes.as_ptr(), bytes.len());
                    }
                }
            }
            ConfigChangeEvent::ReloadFailed { source, errors } => {
                broadcaster.broadcast(
                    "config",
                    "config.reload_failed",
                    false,
                    json!({
                        "source": source,
                        "errors": errors,
                    }),
                );
                if let Some(cb) = reload_cb {
                    if let Ok(bytes) = serde_json::to_vec(&json!({
                        "source": source,
                        "errors": errors,
                    })) {
                        cb(user_data_ptr.as_ptr(), 0, bytes.as_ptr(), bytes.len());
                    }
                }
            }
        })));

        let boxed = Box::new(MdControlHost {
            storage,
            server,
            enable_file_watcher: c.enable_file_watcher != 0,
            user_data_addr: c.user_data as usize,
            on_log: c.on_log,
        });
        // SAFETY: `out_host` checked non-null.
        unsafe {
            *out_host = Box::into_raw(boxed);
        }
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Stops IPC/watcher if active and destroys the `MdControlHost`. Safe to call with `NULL`.
///
/// # Safety
/// `host` must be null or a pointer returned by `md_control_create` not previously destroyed.
#[no_mangle]
pub unsafe extern "C" fn md_control_destroy(host: *mut MdControlHost) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if host.is_null() {
            return;
        }
        // SAFETY: Ownership transfers back from caller; host is dropped once.
        let boxed = unsafe { Box::from_raw(host) };
        boxed.server.stop();
        boxed.storage.stop_watcher();
        let _ = boxed.storage.flush_config_now();
    }));
}

/// Starts both the primary control IPC listener and restricted Agent IPC listener,
/// plus the parent-directory `config.toml` hot-reload watcher (if enabled).
///
/// # Safety
/// `host` must be a live handle returned by `md_control_create`.
#[no_mangle]
pub unsafe extern "C" fn md_control_start_ipc(host: *mut MdControlHost) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        if let Err(e) = h.server.start() {
            control_log(
                SendPtr(h.user_data_addr),
                h.on_log,
                3,
                &format!("md_control_start_ipc failed: {e}"),
            );
            return MdStatus::MdErrIo;
        }
        if h.enable_file_watcher {
            if let Err(e) = h.storage.start_watcher() {
                control_log(
                    SendPtr(h.user_data_addr),
                    h.on_log,
                    2,
                    &format!("config watcher failed to start: {e}"),
                );
            }
        }
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Gracefully stops both IPC channels and the file watcher, flushing pending config writes.
/// Idempotent.
///
/// # Safety
/// `host` must be a live handle returned by `md_control_create`.
#[no_mangle]
pub unsafe extern "C" fn md_control_stop_ipc(host: *mut MdControlHost) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        h.storage.stop_watcher();
        h.server.stop();
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Returns resolved 3-tier storage & IPC endpoint paths as UTF-8 JSON.
///
/// # Safety
/// `host` must be a live handle and `out_json` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_get_paths_json(
    host: *mut MdControlHost,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(val) = serde_json::to_value(h.storage.paths()) else {
            return MdStatus::MdErrInternalPanic;
        };
        // SAFETY: `write_json_slice` checks `out_json` non-null before writing.
        unsafe { write_json_slice(out_json, &val) }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Broadcasts a canonical JSON-RPC event notification to all matching subscribed clients.
///
/// # Safety
/// `host`, `topic_utf8`, and `kind_utf8` must be valid; `payload_json_ptr` must be readable
/// for `payload_json_len` bytes when non-zero; `out_seq` may be null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_broadcast_event(
    host: *mut MdControlHost,
    topic_utf8: *const c_char,
    kind_utf8: *const c_char,
    structural: u8,
    payload_json_ptr: *const u8,
    payload_json_len: usize,
    out_seq: *mut u64,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller supplies NUL-terminated UTF-8 topic string.
        let Some(topic) = (unsafe { read_opt_cstr(topic_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller supplies NUL-terminated UTF-8 event kind string.
        let Some(kind) = (unsafe { read_opt_cstr(kind_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `payload_json_ptr` is readable for `payload_json_len` bytes.
        let Ok(payload_bytes) = (unsafe { read_byte_slice(payload_json_ptr, payload_json_len) })
        else {
            return MdStatus::MdErrInvalidArg;
        };
        let payload = if payload_bytes.is_empty() {
            json!({})
        } else {
            match serde_json::from_slice::<Value>(payload_bytes) {
                Ok(v) => v,
                Err(_) => return MdStatus::MdErrProto,
            }
        };
        let seq = h
            .server
            .broadcast_event(topic, kind, structural != 0, payload);
        if !out_seq.is_null() {
            // SAFETY: `out_seq` checked non-null.
            unsafe {
                *out_seq = seq;
            }
        }
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Reads full redacted `ConfigV1` (when `key_utf8` is NULL or empty) or a single dotted key.
///
/// # Safety
/// `host` must be live, `key_utf8` must be null or NUL-terminated UTF-8, and `out_json` writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_get_json(
    host: *mut MdControlHost,
    key_utf8: *const c_char,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Optional NUL-terminated UTF-8 config key path.
        let key = unsafe { read_opt_cstr(key_utf8) }.filter(|s| !s.is_empty());
        match h.storage.config_get(key) {
            // SAFETY: `write_json_slice` validates `out_json` non-null before writing.
            Ok(val) => unsafe { write_json_slice(out_json, &val) },
            Err(_) => MdStatus::MdErrInvalidArg,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Applies dotted key/value updates (`entries_json` object) transactionally via `toml_edit`,
/// preserving user comments & key order, and schedules debounced atomic persistence.
///
/// # Safety
/// `host` must be live, `entries_json_ptr` readable for `entries_json_len` bytes, and
/// `out_result_json` null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_set_json(
    host: *mut MdControlHost,
    entries_json_ptr: *const u8,
    entries_json_len: usize,
    dry_run: u8,
    out_result_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `entries_json_ptr` is readable for `entries_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(entries_json_ptr, entries_json_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(entries) = serde_json::from_slice::<BTreeMap<String, Value>>(bytes) else {
            return MdStatus::MdErrProto;
        };
        match h.storage.config_set(&entries, dry_run != 0, false) {
            Ok((cfg, changed)) => {
                if !out_result_json.is_null() {
                    let val = json!({
                        "ok": true,
                        "dry_run": dry_run != 0,
                        "changed_sections": changed,
                        "config": cfg,
                    });
                    // SAFETY: `out_result_json` checked non-null.
                    return unsafe { write_json_slice(out_result_json, &val) };
                }
                MdStatus::MdOk
            }
            Err(err) => {
                if !out_result_json.is_null() {
                    let err_val = serde_json::to_value(&err).unwrap_or(Value::Null);
                    // SAFETY: `out_result_json` checked non-null.
                    let _ = unsafe { write_json_slice(out_result_json, &err_val) };
                }
                MdStatus::MdErrInvalidArg
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Resets one or more dotted keys (`keys_json` string array) back to Schema v1 defaults.
///
/// # Safety
/// `host` must be live, `keys_json_ptr` readable for `keys_json_len` bytes, and
/// `out_result_json` null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_unset_json(
    host: *mut MdControlHost,
    keys_json_ptr: *const u8,
    keys_json_len: usize,
    out_result_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `keys_json_ptr` is readable for `keys_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(keys_json_ptr, keys_json_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(keys) = serde_json::from_slice::<Vec<String>>(bytes) else {
            return MdStatus::MdErrProto;
        };
        match h.storage.config_unset(&keys, false) {
            Ok((cfg, changed)) => {
                if !out_result_json.is_null() {
                    let val = json!({
                        "ok": true,
                        "changed_sections": changed,
                        "config": cfg,
                    });
                    // SAFETY: `out_result_json` checked non-null.
                    return unsafe { write_json_slice(out_result_json, &val) };
                }
                MdStatus::MdOk
            }
            Err(err) => {
                if !out_result_json.is_null() {
                    let err_val = serde_json::to_value(&err).unwrap_or(Value::Null);
                    // SAFETY: `out_result_json` checked non-null.
                    let _ = unsafe { write_json_slice(out_result_json, &err_val) };
                }
                MdStatus::MdErrInvalidArg
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Validates a TOML configuration buffer against Schema v1 without modifying disk state.
///
/// # Safety
/// `toml_ptr` must be readable for `toml_len` bytes when non-zero; `out_report_json` writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_validate_toml(
    toml_ptr: *const u8,
    toml_len: usize,
    out_report_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        if out_report_json.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: Caller guarantees `toml_ptr` is readable for `toml_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(toml_ptr, toml_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(text) = core::str::from_utf8(bytes) else {
            let report = json!({
                "valid": false,
                "errors": [{ "path": "<utf8>", "message": "input is not valid UTF-8" }],
            });
            // SAFETY: `out_report_json` checked non-null.
            let _ = unsafe { write_json_slice(out_report_json, &report) };
            return MdStatus::MdErrProto;
        };
        match parse_and_validate_toml(text) {
            Ok(_) => {
                let report = json!({ "valid": true, "errors": [] });
                // SAFETY: `out_report_json` checked non-null.
                unsafe { write_json_slice(out_report_json, &report) }
            }
            Err(errors) => {
                let report = json!({ "valid": false, "errors": errors });
                // SAFETY: `out_report_json` checked non-null.
                let _ = unsafe { write_json_slice(out_report_json, &report) };
                MdStatus::MdErrProto
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Forces synchronous reload of `config.toml` from disk (rejecting invalid TOML without overwriting).
///
/// # Safety
/// `host` must be live and `out_result_json` must be null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_reload(
    host: *mut MdControlHost,
    out_result_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        match h.storage.reload_from_disk("host") {
            Ok((cfg, changed)) => {
                if !out_result_json.is_null() {
                    let val = json!({
                        "reloaded": true,
                        "changed_sections": changed,
                        "config": cfg,
                    });
                    // SAFETY: `out_result_json` checked non-null.
                    return unsafe { write_json_slice(out_result_json, &val) };
                }
                MdStatus::MdOk
            }
            Err(err) => {
                if !out_result_json.is_null() {
                    let err_val = serde_json::to_value(&err).unwrap_or(Value::Null);
                    // SAFETY: `out_result_json` checked non-null.
                    let _ = unsafe { write_json_slice(out_result_json, &err_val) };
                }
                MdStatus::MdErrProto
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Immediately flushes any pending debounced `config.toml` write to disk.
///
/// # Safety
/// `host` must be a live handle returned by `md_control_create`.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_flush(host: *mut MdControlHost) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        match h.storage.flush_config_now() {
            Ok(()) => MdStatus::MdOk,
            Err(_) => MdStatus::MdErrIo,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Runs idempotent §2.5 legacy migration from a macOS (`macos_defaults`) or Windows
/// (`windows_registry`) JSON snapshot without ever deleting legacy storage.
///
/// # Safety
/// `host` must be live, `source_utf8` NUL-terminated UTF-8, `legacy_json_ptr` readable for
/// `legacy_json_len` bytes, and `out_report_json` null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_config_migrate_legacy_json(
    host: *mut MdControlHost,
    source_utf8: *const c_char,
    legacy_json_ptr: *const u8,
    legacy_json_len: usize,
    check_only: u8,
    force: u8,
    out_report_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller supplies NUL-terminated UTF-8 source identifier.
        let Some(source_str) = (unsafe { read_opt_cstr(source_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(source) = LegacySource::parse(source_str) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `legacy_json_ptr` is readable for `legacy_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(legacy_json_ptr, legacy_json_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(snapshot) = serde_json::from_slice::<Value>(bytes) else {
            return MdStatus::MdErrProto;
        };
        match h
            .storage
            .migrate_legacy(source, &snapshot, check_only != 0, force != 0)
        {
            Ok(report) => {
                if !out_report_json.is_null() {
                    let val = serde_json::to_value(&report).unwrap_or(Value::Null);
                    // SAFETY: `out_report_json` checked non-null.
                    return unsafe { write_json_slice(out_report_json, &val) };
                }
                MdStatus::MdOk
            }
            Err(_) => MdStatus::MdErrProto,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Reads current `state.json` snapshot as UTF-8 JSON.
///
/// # Safety
/// `host` must be live and `out_json` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_state_get_json(
    host: *mut MdControlHost,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let st = h.storage.state_snapshot();
        let Ok(val) = serde_json::to_value(&st) else {
            return MdStatus::MdErrInternalPanic;
        };
        // SAFETY: `write_json_slice` checks `out_json` non-null before writing.
        unsafe { write_json_slice(out_json, &val) }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Merges a top-level JSON object patch into `state.json` and writes atomically.
///
/// # Safety
/// `host` must be live and `patch_json_ptr` readable for `patch_json_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_control_state_merge_json(
    host: *mut MdControlHost,
    patch_json_ptr: *const u8,
    patch_json_len: usize,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `patch_json_ptr` is readable for `patch_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(patch_json_ptr, patch_json_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(patch) = serde_json::from_slice::<Value>(bytes) else {
            return MdStatus::MdErrProto;
        };
        match h.storage.merge_state_json(&patch) {
            Ok(_) => MdStatus::MdOk,
            Err(_) => MdStatus::MdErrInvalidArg,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Reads a smart monitor's BLE token from `secrets.json` (empty slice if absent).
///
/// # Safety
/// `host` must be live, `monitor_id_utf8` NUL-terminated UTF-8, and `out_token` writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_secrets_get_ble_token(
    host: *mut MdControlHost,
    monitor_id_utf8: *const c_char,
    out_token: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        if out_token.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: Caller supplies NUL-terminated UTF-8 monitor ID.
        let Some(mid) = (unsafe { read_opt_cstr(monitor_id_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let token = h.storage.get_ble_token(mid).unwrap_or_default();
        // SAFETY: `out_token` checked non-null.
        unsafe {
            *out_token = alloc_rust_slice(token.as_bytes());
        }
        MdStatus::MdOk
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Stores or removes (`token_utf8 == NULL` or empty) a BLE token in `secrets.json`
/// (Unix `0o600` zero-TOCTOU atomic write; Windows DPAPI + protected user-SID DACL).
///
/// # Safety
/// `host` must be live, `monitor_id_utf8` NUL-terminated UTF-8, and `token_utf8` null or NUL-terminated.
#[no_mangle]
pub unsafe extern "C" fn md_control_secrets_set_ble_token(
    host: *mut MdControlHost,
    monitor_id_utf8: *const c_char,
    token_utf8: *const c_char,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller supplies NUL-terminated UTF-8 monitor ID.
        let Some(mid) = (unsafe { read_opt_cstr(monitor_id_utf8) }).filter(|s| !s.is_empty())
        else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Optional NUL-terminated UTF-8 BLE token string.
        let tok = unsafe { read_opt_cstr(token_utf8) };
        match h.storage.set_ble_token(mid, tok) {
            Ok(()) => MdStatus::MdOk,
            Err(_) => MdStatus::MdErrIo,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Reads `peer_identity` keys from `secrets.json` as UTF-8 JSON (engine-internal use only).
///
/// # Safety
/// `host` must be live and `out_json` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_secrets_get_peer_identity_json(
    host: *mut MdControlHost,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let pi = h.storage.get_peer_identity_secrets();
        let Ok(val) = serde_json::to_value(&pi) else {
            return MdStatus::MdErrInternalPanic;
        };
        // SAFETY: `write_json_slice` checks `out_json` non-null before writing.
        unsafe { write_json_slice(out_json, &val) }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Writes `peer_identity` keys to `secrets.json` atomically.
///
/// # Safety
/// `host` must be live and `identity_json_ptr` readable for `identity_json_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn md_control_secrets_set_peer_identity_json(
    host: *mut MdControlHost,
    identity_json_ptr: *const u8,
    identity_json_len: usize,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `identity_json_ptr` is readable for `identity_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(identity_json_ptr, identity_json_len) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(identity) = serde_json::from_slice::<PeerIdentitySecrets>(bytes) else {
            return MdStatus::MdErrProto;
        };
        match h.storage.set_peer_identity_secrets(identity) {
            Ok(()) => MdStatus::MdOk,
            Err(_) => MdStatus::MdErrIo,
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Canonical §3.1 target selector resolver (`@cursor`/`@selected`/`@builtin`/`@all`,
/// exact ID, unique alias/name, unique >=4-char prefix, `AMBIGUOUS_TARGET` with candidates).
///
/// # Safety
/// `selector_utf8` must be NUL-terminated UTF-8, `candidates_json_ptr` readable for
/// `candidates_json_len` bytes, and `out_result_json` writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_resolve_target_json(
    selector_utf8: *const c_char,
    candidates_json_ptr: *const u8,
    candidates_json_len: usize,
    allow_all: u8,
    cursor_available: u8,
    out_result_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        if out_result_json.is_null() {
            return MdStatus::MdErrInvalidArg;
        }
        // SAFETY: Caller supplies NUL-terminated UTF-8 selector string.
        let Some(sel) = (unsafe { read_opt_cstr(selector_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `candidates_json_ptr` is readable for `candidates_json_len` bytes.
        let Ok(bytes) = (unsafe { read_byte_slice(candidates_json_ptr, candidates_json_len) })
        else {
            return MdStatus::MdErrInvalidArg;
        };
        let Ok(candidates) = serde_json::from_slice::<Vec<TargetCandidate>>(bytes) else {
            return MdStatus::MdErrProto;
        };
        let ctx = SelectorContext {
            allow_all: allow_all != 0,
            cursor_available: cursor_available != 0,
        };
        match resolve_target(sel, &candidates, ctx) {
            Ok(resolved) => {
                let val = json!({ "ok": true, "resolved": resolved });
                // SAFETY: `out_result_json` checked non-null.
                unsafe { write_json_slice(out_result_json, &val) }
            }
            Err(err) => {
                let val = json!({ "ok": false, "error": err });
                // SAFETY: `out_result_json` checked non-null.
                let _ = unsafe { write_json_slice(out_result_json, &val) };
                MdStatus::MdErrInvalidArg
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Returns current connected `MiDisplayUI` client sessions and reported window/page state
/// (`UiStatusSnapshot`: `{connected, clients: [{pid, client_version, open_windows, active_page}], open_windows, active_page}`)
/// as UTF-8 JSON.
///
/// # Safety
/// `host` must be a live handle returned by `md_control_create` and `out_json` must be writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_ui_status_json(
    host: *mut MdControlHost,
    out_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        let status = h.server.ui_status();
        let Ok(val) = serde_json::to_value(&status) else {
            return MdStatus::MdErrInternalPanic;
        };
        // SAFETY: `write_json_slice` checks `out_json` non-null before writing.
        unsafe { write_json_slice(out_json, &val) }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}

/// Pushes an engine-to-GUI `method: "ui.directive"` JSON-RPC notification to all connected
/// `MiDisplayUI` client sessions (`ui.open`, `ui.close`, `ui.toggle`, `ui.quit`,
/// `ui.preview_hud`, `ui.test_notice`).
///
/// Return values:
/// - `MdOk`: delivered to at least one connected GUI client (`out_result_json` populated with `UiDirectiveDelivery` if non-null).
/// - `MdErrNotInitialized`: no GUI client is connected (`out_result_json` populated with `-32006 GUI_NOT_CONNECTED` error JSON if non-null).
/// - `MdErrInvalidArg`: invalid handle, action, or parameters.
/// - `MdErrProto`: malformed `params_json`.
///
/// # Safety
/// `host` must be live, `action_utf8` NUL-terminated UTF-8, `params_json_ptr` readable for
/// `params_json_len` bytes when non-zero, and `out_result_json` null or writable.
#[no_mangle]
pub unsafe extern "C" fn md_control_send_ui_directive(
    host: *mut MdControlHost,
    action_utf8: *const c_char,
    params_json_ptr: *const u8,
    params_json_len: usize,
    out_result_json: *mut MdByteSlice,
) -> MdStatus {
    catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller supplies a valid live `MdControlHost` handle (or null).
        let Some(h) = (unsafe { host.as_ref() }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller supplies NUL-terminated UTF-8 directive action string.
        let Some(action) = (unsafe { read_opt_cstr(action_utf8) }) else {
            return MdStatus::MdErrInvalidArg;
        };
        // SAFETY: Caller guarantees `params_json_ptr` is readable for `params_json_len` bytes.
        let Ok(params_bytes) = (unsafe { read_byte_slice(params_json_ptr, params_json_len) })
        else {
            return MdStatus::MdErrInvalidArg;
        };
        let params = if params_bytes.is_empty() {
            json!({})
        } else {
            match serde_json::from_slice::<Value>(params_bytes) {
                Ok(v) => v,
                Err(_) => return MdStatus::MdErrProto,
            }
        };

        match h.server.send_ui_directive(action, &params) {
            Ok(delivery) => {
                if !out_result_json.is_null() {
                    let val = serde_json::to_value(&delivery).unwrap_or(Value::Null);
                    // SAFETY: `out_result_json` checked non-null.
                    return unsafe { write_json_slice(out_result_json, &val) };
                }
                MdStatus::MdOk
            }
            Err(err) => {
                let st = if err.error_code() == ErrorCode::GuiNotConnected {
                    MdStatus::MdErrNotInitialized
                } else {
                    MdStatus::MdErrInvalidArg
                };
                if !out_result_json.is_null() {
                    let val = serde_json::to_value(&err).unwrap_or(Value::Null);
                    // SAFETY: `out_result_json` checked non-null.
                    let _ = unsafe { write_json_slice(out_result_json, &val) };
                }
                st
            }
        }
    }))
    .unwrap_or(MdStatus::MdErrInternalPanic)
}
