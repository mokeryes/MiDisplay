#![allow(unsafe_code)]

//! C99 FFI integration tests for Phase 3 (M3/M4 DisplaySync, M5 Symmetric KVM,
//! and Phase 5 Zero-Overhead AI Agent Gate + Keyed-BLAKE3 Audit Chain):
//! - Frozen POD ABI size/alignment checks (`MdCoreSnapshotPod = 240B`, `MdActiveAgentSessionSummary = 152B`)
//! - Real KVM HID local event -> `3xEsc` emergency reclaim -> `pop_inject_batch` + `on_inject_ready`
//! - `"MIDS"` self-injected pass-through immunity
//! - `"MDK1"` mouse micro-frame & `0x32` batch ingestion + `md_kvm_hid_map_lookup_json`
//! - DisplaySync `md_display_command_json` end-to-end (`apply_topology`, `local_seam_warp`,
//!   `edge_glow`, `port_host_eval`, `off_host_eval`, `ddc_relay` invoking `MdShellVTable.ddc_execute`)
//! - Phase 5 Agent Gate: factory `Off`, remote/unconfirmed escalation blocked, local confirmed grant,
//!   agent input, `< 1 ms` human preemption, `Winlogon` sensitive boundary, Keyed-BLAKE3 audit verify
//!   & tamper detection, `capability_flags` bits 32-35 strictly `0`.
//! - Null-pointer safety across all Phase 3 FFI entry points.

use core::ffi::{c_char, c_void, CStr};
use core::mem::{align_of, size_of};
use midisplay_core::*;
use std::ffi::CString;
use std::sync::atomic::{AtomicI64, AtomicU32, AtomicU64, Ordering};
use std::sync::Mutex;

const HOST_MAC: &str = "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58";
const HOST_WIN: &str = "a91c07d4-22be-4f6a-8d35-70e1b4c9f263";

const LOCAL_HID_KIND_MOUSE_MOVE_REL: u8 = 2;
const LOCAL_HID_KIND_KEY_DOWN: u8 = 5;
const LOCAL_HID_FLAG_SELF_INJECTED: u32 = 1 << 0;

struct TestCtx {
    clock_us: AtomicI64,
    last_gen: AtomicU64,
    inject_wake_count: AtomicU32,
    ddc_calls: Mutex<Vec<(String, u8, u16)>>,
}

extern "C" fn test_clock(user_data: *mut c_void) -> i64 {
    // SAFETY: `user_data` points to a heap-boxed `TestCtx` owned by `TestNode`.
    unsafe { (*(user_data as *const TestCtx)).clock_us.load(Ordering::SeqCst) }
}

extern "C" fn test_snapshot_notify(user_data: *mut c_void, new_gen: u64) {
    // SAFETY: `user_data` points to a heap-boxed `TestCtx` owned by `TestNode`.
    unsafe {
        (*(user_data as *const TestCtx))
            .last_gen
            .store(new_gen, Ordering::SeqCst);
    }
}

extern "C" fn test_inject_ready(user_data: *mut c_void) {
    // SAFETY: `user_data` points to a heap-boxed `TestCtx` owned by `TestNode`.
    unsafe {
        (*(user_data as *const TestCtx))
            .inject_wake_count
            .fetch_add(1, Ordering::SeqCst);
    }
}

extern "C" fn test_ddc_execute(
    user_data: *mut c_void,
    display_key_utf8: *const c_char,
    vcp_code: u8,
    value: u16,
) -> i32 {
    if user_data.is_null() || display_key_utf8.is_null() {
        return -1;
    }
    // SAFETY: `user_data` points to `TestCtx` and `display_key_utf8` is a valid C string.
    let ctx = unsafe { &*(user_data as *const TestCtx) };
    // SAFETY: Caller passes a valid NUL-terminated UTF-8 string.
    let key = unsafe { CStr::from_ptr(display_key_utf8) }
        .to_string_lossy()
        .into_owned();
    ctx.ddc_calls.lock().unwrap().push((key, vcp_code, value));
    0
}

fn c_buf_to_str(buf: &[c_char]) -> String {
    let bytes: Vec<u8> = buf
        .iter()
        .take_while(|&&c| c != 0)
        .map(|&c| c as u8)
        .collect();
    String::from_utf8(bytes).unwrap()
}

fn slice_to_string_and_free(slice: MdByteSlice) -> String {
    assert!(!slice.ptr.is_null());
    // SAFETY: `slice` was returned by a Rust FFI call and is valid for `slice.len` UTF-8 bytes.
    let s = unsafe {
        std::str::from_utf8(core::slice::from_raw_parts(slice.ptr, slice.len))
            .unwrap()
            .to_owned()
    };
    // SAFETY: `slice` is freed once via `md_core_free_slice`.
    unsafe { md_core_free_slice(slice) };
    s
}

struct TestNode {
    handle: *mut MdCoreRuntime,
    ctx: Box<TestCtx>,
}

impl TestNode {
    fn new(host_id: &str, os_tag: &str, requested_caps: u64) -> Self {
        let ctx = Box::new(TestCtx {
            clock_us: AtomicI64::new(10_000_000),
            last_gen: AtomicU64::new(0),
            inject_wake_count: AtomicU32::new(0),
            ddc_calls: Mutex::new(Vec::new()),
        });
        let c_host = CString::new(host_id).unwrap();
        let c_name = CString::new("P3-Test-Host").unwrap();
        let c_os = CString::new(os_tag).unwrap();
        let vtable = MdShellVTable {
            struct_size: size_of::<MdShellVTable>(),
            seal_secret: None,
            unseal_secret: None,
            ddc_execute: Some(test_ddc_execute),
            clipboard_write: None,
        };
        let cfg = MdCoreConfig {
            abi_version: MD_CORE_ABI_VERSION,
            host_id_utf8: c_host.as_ptr(),
            host_name_utf8: c_name.as_ptr(),
            os_tag_utf8: c_os.as_ptr(),
            data_dir_utf8: core::ptr::null(),
            capability_flags: requested_caps,
            discovery_udp_port: 0,
            control_tcp_port: 0,
            bulk_tcp_port: 0,
            media_udp_port: 0,
            agent_auth_level: MdAgentAuthLevel::MdAgentAuthOff as u8,
            _reserved: [0; 5],
        };
        let cbs = MdCoreCallbacks {
            user_data: &*ctx as *const TestCtx as *mut c_void,
            on_snapshot_changed: Some(test_snapshot_notify),
            on_inject_ready: Some(test_inject_ready),
            on_log: None,
            apply_socket_qos: None,
            now_mono_us_override: Some(test_clock),
            shell_vtable: &vtable as *const MdShellVTable,
        };
        let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
        // SAFETY: `cfg`, `cbs` (and stack `vtable`, copied by value inside `md_core_create`),
        // and `handle` are valid for the duration of `md_core_create`.
        let st = unsafe { md_core_create(&cfg, cbs, &mut handle) };
        assert_eq!(st, MdStatus::MdOk);
        assert!(!handle.is_null());
        Self { handle, ctx }
    }

    fn read_pod(&self) -> MdCoreSnapshotPod {
        let mut pod = MdCoreSnapshotPod::default();
        // SAFETY: `self.handle` is live and `pod` is stack-owned writable memory.
        let st = unsafe { md_core_read_snapshot_pod(self.handle, &mut pod) };
        assert_eq!(st, MdStatus::MdOk);
        pod
    }

    fn read_snapshot_json(&self) -> String {
        let mut slice = MdByteSlice::default();
        // SAFETY: `self.handle` is live and `slice` is writable.
        let st = unsafe { md_core_read_snapshot_json(self.handle, 0, &mut slice) };
        assert_eq!(st, MdStatus::MdOk);
        slice_to_string_and_free(slice)
    }

    fn display_cmd(&self, req: &str) -> String {
        let mut out = MdByteSlice::default();
        // SAFETY: `self.handle` is live, `req` is valid UTF-8, `out` is writable.
        let st = unsafe {
            md_display_command_json(self.handle, req.as_ptr(), req.len(), &mut out)
        };
        assert_eq!(st, MdStatus::MdOk);
        slice_to_string_and_free(out)
    }

    fn pop_inject(&self) -> Vec<MdInjectEvent> {
        let mut buf = [MdInjectEvent::default(); 32];
        let mut count = 0u32;
        // SAFETY: `self.handle` is live and `buf`/`count` are valid writable stack memory.
        let st = unsafe {
            md_kvm_pop_inject_batch(self.handle, buf.as_mut_ptr(), buf.len() as u32, &mut count)
        };
        assert_eq!(st, MdStatus::MdOk);
        buf[..count as usize].to_vec()
    }
}

impl Drop for TestNode {
    fn drop(&mut self) {
        // SAFETY: `self.handle` was created by `md_core_create` and is destroyed once.
        unsafe {
            let _ = md_core_shutdown(self.handle);
            md_core_destroy(self.handle);
        }
    }
}

/// Encodes a minimal 1-key `0x32 KvmInputBatch` (header 8B + 12B record = 20B).
fn encode_single_key_batch(session_id: u32, hid_usage: u16, is_down: bool) -> Vec<u8> {
    let mut out = Vec::with_capacity(20);
    out.extend_from_slice(&session_id.to_be_bytes());
    out.extend_from_slice(&1u16.to_be_bytes());
    out.extend_from_slice(&0u16.to_be_bytes()); // flags = 0 (Human, no trailer, no actor ext)
    out.push(5); // KvmInputEventKind::Key
    out.push(u8::from(is_down));
    out.extend_from_slice(&hid_usage.to_be_bytes());
    out.extend_from_slice(&0i32.to_be_bytes());
    out.extend_from_slice(&0i32.to_be_bytes());
    out
}

/// Encodes a 34-byte UDP `"MDK1"` mouse micro-frame.
fn encode_mdk1(session_id: u32, seq: u32, unified_ts_us: i64, dx: i32, dy: i32) -> [u8; 34] {
    let mut buf = [0u8; 34];
    buf[0..4].copy_from_slice(b"MDK1");
    buf[4..8].copy_from_slice(&session_id.to_be_bytes());
    buf[8..12].copy_from_slice(&0x1234_5678u32.to_be_bytes());
    buf[12..16].copy_from_slice(&seq.to_be_bytes());
    buf[16..24].copy_from_slice(&unified_ts_us.to_be_bytes());
    buf[24..28].copy_from_slice(&dx.to_be_bytes());
    buf[28..32].copy_from_slice(&dy.to_be_bytes());
    buf[32] = 0;
    buf[33] = 0;
    buf
}

#[test]
fn frozen_pod_abi_sizes_and_alignments_unchanged() {
    assert_eq!(md_core_abi_version(), 0x0001_0000);
    assert_eq!(size_of::<MdLocalHidEvent>(), 32);
    assert_eq!(align_of::<MdLocalHidEvent>(), 8);
    assert_eq!(size_of::<MdInjectEvent>(), 32);
    assert_eq!(align_of::<MdInjectEvent>(), 8);
    assert_eq!(size_of::<MdRenderResult>(), 12);
    assert_eq!(align_of::<MdRenderResult>(), 4);
    assert_eq!(size_of::<MdActiveAgentSessionSummary>(), 152);
    assert_eq!(align_of::<MdActiveAgentSessionSummary>(), 8);
    assert_eq!(size_of::<MdCoreSnapshotHeader>(), 32);
    assert_eq!(align_of::<MdCoreSnapshotHeader>(), 8);
    assert_eq!(size_of::<MdCoreSnapshotPod>(), 240);
    assert_eq!(align_of::<MdCoreSnapshotPod>(), 8);
}

#[test]
fn kvm_3x_esc_emergency_reclaim_mids_passthrough_and_mdk1_ffi() {
    let node = TestNode::new(HOST_MAC, "macos", 0);
    let c_win = CString::new(HOST_WIN).unwrap();

    // SAFETY: `node.handle` and `c_win` are valid live pointers.
    unsafe {
        assert_eq!(md_kvm_register_peer(node.handle, c_win.as_ptr(), 1), MdStatus::MdOk);
        assert_eq!(
            md_kvm_update_peer_rtt(node.handle, c_win.as_ptr(), 1_200, 1, 0),
            MdStatus::MdOk
        );

        // Switch to PooledOpen and focus remote Windows peer.
        let pool_intent = MdIntent {
            kind: MdIntentKind::MdIntentKvmSetPoolMode as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            int_arg0: 1, // PooledOpen
            ..MdIntent::default()
        };
        assert_eq!(md_core_dispatch_intent(node.handle, &pool_intent), MdStatus::MdOk);

        let focus_intent = MdIntent {
            kind: MdIntentKind::MdIntentKvmFocusHost as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            payload_ptr: HOST_WIN.as_ptr(),
            payload_len: HOST_WIN.len(),
            ..MdIntent::default()
        };
        assert_eq!(md_core_dispatch_intent(node.handle, &focus_intent), MdStatus::MdOk);
        let pod = node.read_pod();
        assert_eq!(pod.header.kvm_pool_mode, 1);
        assert_eq!(c_buf_to_str(&pod.active_focus_host_id), HOST_WIN);
        assert_eq!(pod.header.min_peer_rtt_us, 1_200);

        // Normal local key down when focus is on remote host is swallowed.
        let normal_a = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: MdActorKind::MdActorHuman as u8,
            hid_usage: 0x04, // A
            host_mono_us: 10_001_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_kvm_on_local_hid_event(node.handle, &normal_a),
            MdHookDisposition::MdHookSwallow
        );

        // Self-injected ("MIDS") event MUST always pass through untouched.
        let mids_ev = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: MdActorKind::MdActorHuman as u8,
            hid_usage: 0x05, // B
            flags: LOCAL_HID_FLAG_SELF_INJECTED,
            host_mono_us: 10_002_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_kvm_on_local_hid_event(node.handle, &mids_ev),
            MdHookDisposition::MdHookPassThrough
        );

        // Ingest remote key down (C = 0x06) via 0x32 batch -> wakes on_inject_ready & pops event.
        let wakes_before = node.ctx.inject_wake_count.load(Ordering::SeqCst);
        let batch = encode_single_key_batch(1, 0x06, true);
        assert_eq!(
            md_kvm_ingest_remote_batch(
                node.handle,
                c_win.as_ptr(),
                batch.as_ptr(),
                batch.len(),
                10_003_000,
            ),
            MdStatus::MdOk
        );
        assert!(node.ctx.inject_wake_count.load(Ordering::SeqCst) > wakes_before);
        let injected = node.pop_inject();
        assert_eq!(injected.len(), 1);
        assert_eq!(injected[0].hid_usage, 0x06);
        assert_eq!(injected[0].param1, 1);

        // Ingest 34-byte MDK1 relative mouse micro-frame.
        let mdk1 = encode_mdk1(1, 7, 10_004_000, 15, -8);
        assert_eq!(
            md_kvm_ingest_mdk1(
                node.handle,
                c_win.as_ptr(),
                mdk1.as_ptr(),
                mdk1.len(),
                10_004_000,
            ),
            MdStatus::MdOk
        );
        let mouse_events = node.pop_inject();
        assert_eq!(mouse_events.len(), 1);
        assert_eq!(mouse_events[0].kind, 1); // MoveRel
        assert_eq!(mouse_events[0].param1, 15);
        assert_eq!(mouse_events[0].param2, -8);

        // 3xEsc within 800 ms triggers emergency reclaim -> Locked + sweeps held keys + on_inject_ready!
        let wakes_before_esc = node.ctx.inject_wake_count.load(Ordering::SeqCst);
        for i in 0..3i64 {
            let esc = MdLocalHidEvent {
                kind: LOCAL_HID_KIND_KEY_DOWN,
                actor_kind: MdActorKind::MdActorHuman as u8,
                hid_usage: 0x29, // Escape
                host_mono_us: 10_100_000 + i * 100_000,
                ..MdLocalHidEvent::default()
            };
            let disp = md_kvm_on_local_hid_event(node.handle, &esc);
            if i == 2 {
                assert_eq!(disp, MdHookDisposition::MdHookPassThrough);
            }
        }
        assert!(node.ctx.inject_wake_count.load(Ordering::SeqCst) > wakes_before_esc);
        let pod_after = node.read_pod();
        assert_eq!(pod_after.header.kvm_pool_mode, 0); // Locked
        assert_eq!(c_buf_to_str(&pod_after.active_focus_host_id), HOST_MAC);
        let swept = node.pop_inject();
        assert!(!swept.is_empty());
        assert!(swept.iter().any(|e| e.hid_usage == 0x06 && e.param1 == 0));

        // 4-OS HID keymap lookup JSON round-trip.
        let hid_req = r#"{"from":"windows_vk","vk":65}"#;
        let mut hid_out = MdByteSlice::default();
        assert_eq!(
            md_kvm_hid_map_lookup_json(node.handle, hid_req.as_ptr(), hid_req.len(), &mut hid_out),
            MdStatus::MdOk
        );
        let hid_json = slice_to_string_and_free(hid_out);
        assert!(hid_json.contains("\"found\":true"));
        assert!(hid_json.contains("\"hid_usage\":4"));
        assert!(hid_json.contains("\"ohos_keycode\":2017"));

        // Toggle KVM v3 engine flag off & back on.
        assert_eq!(md_kvm_set_engine_v3_enabled(node.handle, 0), MdStatus::MdOk);
        assert_eq!(md_kvm_set_engine_v3_enabled(node.handle, 1), MdStatus::MdOk);
        assert_eq!(md_kvm_unregister_peer(node.handle, c_win.as_ptr()), MdStatus::MdOk);
    }
}

#[test]
fn display_sync_command_json_end_to_end_and_ddc_vtable_callback() {
    let node = TestNode::new(HOST_MAC, "macos", 0);

    // 1. Apply 2-display local topology with different PPIs so local_seam_warp is recommended.
    let apply_req = format!(
        r#"{{
            "cmd": "apply_topology",
            "layout": {{
                "layout_revision": 3,
                "origin_host_id": "{HOST_MAC}",
                "updated_at_ms": 10000,
                "nodes": [
                    {{
                        "host_id": "{HOST_MAC}",
                        "display_key": "MAC-BUILTIN",
                        "edid_pnp_id": [65, 80, 80],
                        "edid_serial": 1111,
                        "width_mm": 302.0,
                        "height_mm": 196.0,
                        "x_mm": 0.0,
                        "y_mm": 70.0,
                        "bounds_os": {{ "x": 0.0, "y": 0.0, "width": 1512.0, "height": 982.0 }},
                        "pixel_size": [3024, 1964],
                        "rotation_deg": 0,
                        "anchored_vcp60": null,
                        "is_active": true
                    }},
                    {{
                        "host_id": "{HOST_MAC}",
                        "display_key": "DEL-27",
                        "edid_pnp_id": [68, 69, 76],
                        "edid_serial": 987654,
                        "width_mm": 597.0,
                        "height_mm": 336.0,
                        "x_mm": 302.0,
                        "y_mm": 0.0,
                        "bounds_os": {{ "x": 1512.0, "y": 0.0, "width": 2560.0, "height": 1440.0 }},
                        "pixel_size": [3840, 2160],
                        "rotation_deg": 0,
                        "anchored_vcp60": 17,
                        "is_active": true
                    }}
                ]
            }}
        }}"#
    );
    let apply_resp = node.display_cmd(&apply_req);
    assert!(apply_resp.contains("\"applied\":true"));
    assert!(apply_resp.contains("\"layout_revision\":3"));
    assert!(apply_resp.contains("\"seam_count\":1"));

    // Snapshot JSON reflects display_sync summary.
    let snap_json = node.read_snapshot_json();
    assert!(snap_json.contains("\"layout_revision\":3"));

    // 2. Evaluate LocalSeamWarp & PPI recommendation.
    let warp_req = r#"{
        "cmd": "local_seam_warp",
        "point": { "x": 100.0, "y": 200.0 },
        "now_ms": 1000
    }"#;
    let warp_resp = node.display_cmd(warp_req);
    assert!(warp_resp.contains("\"recommended_local_warp\":true"));

    // 3. Evaluate PortHostSync Choice-B attribution.
    let port_req = r#"{
        "cmd": "port_host_eval",
        "monitor_id": "MON-27U",
        "local_host_id": "MAC_AABB",
        "local_os": "mac",
        "linked_transport": { "Connected": "dp" },
        "current_source": 29,
        "supported_ports": [23, 24, 29]
    }"#;
    let port_resp = node.display_cmd(port_req);
    assert!(port_resp.contains("\"locked_local_port\":29"));
    assert!(port_resp.contains("\"kind\":\"claim\""));

    // 4. Evaluate OffHostDisconnectPolicy (single-display Clamshell anti-headless guard blocks disconnect).
    let off_host_req = r#"{
        "cmd": "off_host_eval",
        "feature_enabled": true,
        "current_displays": [
            { "display_id": 1, "is_active": true, "is_physical": true, "is_builtin": false }
        ],
        "monitors": [
            {
                "monitor_id": "MON-27U",
                "linked_display_id": 1,
                "is_online": true,
                "current_source": 23,
                "pending_local_switch_target": null,
                "locked_local_port": 29,
                "pinned_local_port": null,
                "peer_confirmed_active_on_peer": true
            }
        ],
        "now_ms": 1000
    }"#;
    let off1 = node.display_cmd(off_host_req);
    assert!(off1.contains("\"actions\":[]"));
    // Even after >900 ms debounce, Clamshell guard protects last active display!
    let off2 = node.display_cmd(&off_host_req.replace("\"now_ms\": 1000", "\"now_ms\": 2500"));
    assert!(off2.contains("\"actions\":[]"));
    assert!(off2.contains("\"auto_disconnected_count\":0"));

    // 5. DDC Relay: incoming request invokes MdShellVTable.ddc_execute!
    let ddc_req = format!(
        r#"{{
            "cmd": "ddc_relay",
            "op": "handle_incoming",
            "request": {{
                "request_id": 55,
                "pnp_id": "DEL41A2",
                "serial_number": 987654,
                "target_display_key": "DEL-27",
                "vcp_code": 96,
                "target_value": 17,
                "timeout_ms": 2500
            }},
            "local_monitors": [{{
                "host_id": "{HOST_MAC}",
                "display_key": "DEL-27",
                "display_name": "Dell 27",
                "pnp_id": "DEL41A2",
                "serial_number": 987654,
                "is_active": true,
                "supports_ddc_input": true,
                "is_smart_monitor": false,
                "anchored_vcp60": 17
            }}],
            "elapsed_ms": 8
        }}"#
    );
    let ddc_resp = node.display_cmd(&ddc_req);
    assert!(ddc_resp.contains("\"ok\":true"));
    assert!(ddc_resp.contains("\"applied_value\":17"));
    {
        let calls = node.ctx.ddc_calls.lock().unwrap();
        assert_eq!(calls.as_slice(), &[("DEL-27".to_owned(), 96, 17)]);
    }

    // Outgoing DDC relay timeout tracking.
    let create_req = format!(
        r#"{{
            "cmd": "ddc_relay",
            "op": "create_request",
            "target_host_id": "{HOST_WIN}",
            "request": {{
                "request_id": 0,
                "pnp_id": "DEL41A2",
                "serial_number": 987654,
                "target_display_key": "DEL-27",
                "vcp_code": 96,
                "target_value": 15,
                "timeout_ms": 2500
            }},
            "now_ms": 1000
        }}"#
    );
    let created = node.display_cmd(&create_req);
    assert!(created.contains("\"pending_count\":1"));
    let expired = node.display_cmd(r#"{"cmd":"ddc_relay","op":"expire_timeouts","now_ms":4000}"#);
    assert!(expired.contains("\"pending_count\":0"));
    assert!(expired.contains("\"error_code\":\"timeout\""));
}

#[test]
fn phase5_agent_gate_preemption_sensitive_boundary_and_blake3_audit_ffi() {
    // Pass reserved Phase 5/6 capability bits in config to verify they are ALWAYS stripped to 0.
    let requested_caps = (1u64 << 15) // CAP_SYNC_PLAYOUT_V3
        | (1u64 << 16) // CAP_WINDOW_TELEPORT_RESERVED
        | (1u64 << 32) // CAP_SCREEN_CAPTURE
        | (1u64 << 33) // CAP_UI_TREE
        | (1u64 << 34) // CAP_AGENT_CONTROL
        | (1u64 << 35); // CAP_VIRTUAL_DISPLAY
    let node = TestNode::new(HOST_MAC, "macos", requested_caps);

    let pod0 = node.read_pod();
    assert_eq!(pod0.active_agent_session.auth_level, MdAgentAuthLevel::MdAgentAuthOff as u8);
    assert_eq!(pod0.active_agent_session.state, MdAgentSessionState::MdAgentIdle as u8);

    // Verify capability_flags bits 32-35 (and bit 16) are strictly 0!
    let snap_json = node.read_snapshot_json();
    let caps_key = "\"capability_flags\":";
    let start = snap_json.find(caps_key).unwrap() + caps_key.len();
    let caps_val: u64 = snap_json[start..]
        .chars()
        .take_while(|c| c.is_ascii_digit())
        .collect::<String>()
        .parse()
        .unwrap();
    let phase5_6_mask = (1u64 << 16) | (0xFu64 << 32);
    assert_eq!(caps_val & phase5_6_mask, 0);

    // SAFETY: All pointers in intents/events/slices below are valid stack/slice values.
    unsafe {
        let agent_key_a = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: MdActorKind::MdActorAiAgent as u8,
            hid_usage: 0x04, // A
            host_mono_us: 10_010_000,
            ..MdLocalHidEvent::default()
        };

        // 1. Factory Off rejects AI Agent input.
        assert_eq!(
            md_agent_submit_input(node.handle, 1, 7, &agent_key_a, 10_010_000),
            MdStatus::MdErrPermissionDenied
        );

        // 2. RemotePeer escalation blocked.
        let remote_esc = MdIntent {
            kind: MdIntentKind::MdIntentAgentSetAuthLevel as u32,
            flags: (MdIntentOrigin::MdIntentOriginRemotePeer as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: MdAgentAuthLevel::MdAgentAuthInteractive as i64,
            ..MdIntent::default()
        };
        assert_eq!(
            md_core_dispatch_intent(node.handle, &remote_esc),
            MdStatus::MdErrPermissionDenied
        );

        // 3. LocalUi WITHOUT USER_CONFIRMED blocked.
        let unconfirmed_esc = MdIntent {
            kind: MdIntentKind::MdIntentAgentSetAuthLevel as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            int_arg0: MdAgentAuthLevel::MdAgentAuthInteractive as i64,
            ..MdIntent::default()
        };
        assert_eq!(
            md_core_dispatch_intent(node.handle, &unconfirmed_esc),
            MdStatus::MdErrPermissionDenied
        );

        // 4. LocalUi WITH USER_CONFIRMED grants Interactive + active lease.
        let lease_json = format!(
            r#"{{
                "lease_id": 100,
                "actor_short_id": 7,
                "agent_id": "claude-desktop-v1",
                "agent_name": "Claude Desktop",
                "source_host_id": "{HOST_WIN}",
                "target_host_id": "{HOST_MAC}",
                "target_display_key": "DEL-27",
                "interactive": true
            }}"#
        );
        let grant_intent = MdIntent {
            kind: MdIntentKind::MdIntentAgentSetAuthLevel as u32,
            flags: (MdIntentOrigin::MdIntentOriginLocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: MdAgentAuthLevel::MdAgentAuthInteractive as i64,
            payload_ptr: lease_json.as_ptr(),
            payload_len: lease_json.len(),
            ..MdIntent::default()
        };
        assert_eq!(md_core_dispatch_intent(node.handle, &grant_intent), MdStatus::MdOk);

        let pod_active = node.read_pod();
        assert_eq!(
            pod_active.active_agent_session.auth_level,
            MdAgentAuthLevel::MdAgentAuthInteractive as u8
        );
        assert_eq!(
            pod_active.active_agent_session.state,
            MdAgentSessionState::MdAgentActive as u8
        );
        assert_eq!(c_buf_to_str(&pod_active.active_agent_session.agent_name), "Claude Desktop");
        assert_eq!(c_buf_to_str(&pod_active.active_agent_session.target_host_id), HOST_MAC);
        assert_eq!(c_buf_to_str(&pod_active.active_agent_session.target_display_key), "DEL-27");

        // 5. AI Agent submits key down 'A' -> admitted, wakes on_inject_ready, pops event.
        let wakes_before = node.ctx.inject_wake_count.load(Ordering::SeqCst);
        assert_eq!(
            md_agent_submit_input(node.handle, 100, 7, &agent_key_a, 10_020_000),
            MdStatus::MdOk
        );
        assert!(node.ctx.inject_wake_count.load(Ordering::SeqCst) > wakes_before);
        let agent_evs = node.pop_inject();
        assert_eq!(agent_evs.len(), 1);
        assert_eq!(agent_evs[0].actor_kind, MdActorKind::MdActorAiAgent as u8);
        assert_eq!(agent_evs[0].actor_id_short, 7);
        assert_eq!(agent_evs[0].hid_usage, 0x04);
        assert_eq!(node.read_pod().active_agent_session.action_count, 1);

        // 6. Human physical mouse 1px move -> <1ms hard preemption, sweeps ONLY Agent's 'A' key.
        let human_move = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
            actor_kind: MdActorKind::MdActorHuman as u8,
            dx: 1,
            dy: 0,
            host_mono_us: 10_025_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_kvm_on_local_hid_event(node.handle, &human_move),
            MdHookDisposition::MdHookPassThrough
        );
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentPausedByHuman as u8
        );
        let swept_human = node.pop_inject();
        assert_eq!(swept_human.len(), 1);
        assert_eq!(swept_human[0].hid_usage, 0x04);
        assert_eq!(swept_human[0].param1, 0); // KeyUp
        assert_eq!(swept_human[0].actor_id_short, 7);

        // Subsequent agent input denied while PausedByHuman.
        assert_eq!(
            md_agent_submit_input(node.handle, 100, 7, &agent_key_a, 10_026_000),
            MdStatus::MdErrPermissionDenied
        );

        // 7. Local human confirmation resumes lease -> Agent presses 'B' -> Winlogon suspends!
        let resume_intent = MdIntent {
            kind: MdIntentKind::MdIntentAgentResumeSession as u32,
            flags: (MdIntentOrigin::MdIntentOriginLocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            ..MdIntent::default()
        };
        assert_eq!(md_core_dispatch_intent(node.handle, &resume_intent), MdStatus::MdOk);
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentActive as u8
        );

        let agent_key_b = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: MdActorKind::MdActorAiAgent as u8,
            hid_usage: 0x05, // B
            host_mono_us: 10_030_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_agent_submit_input(node.handle, 100, 7, &agent_key_b, 10_030_000),
            MdStatus::MdOk
        );
        let _ = node.pop_inject();

        // Trigger Winlogon (1) sensitive boundary!
        let detail = "UAC desktop switch";
        let wakes_before_winlogon = node.ctx.inject_wake_count.load(Ordering::SeqCst);
        assert_eq!(
            md_agent_notify_sensitive_boundary(
                node.handle,
                1, // Winlogon
                detail.as_ptr(),
                detail.len(),
                10_035_000,
            ),
            MdStatus::MdOk
        );
        assert!(node.ctx.inject_wake_count.load(Ordering::SeqCst) > wakes_before_winlogon);
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentAwaitingConfirm as u8
        );
        let swept_winlogon = node.pop_inject();
        assert_eq!(swept_winlogon.len(), 1);
        assert_eq!(swept_winlogon[0].hid_usage, 0x05);
        assert_eq!(swept_winlogon[0].param1, 0);

        // Agent input blocked while AwaitingConfirm.
        assert_eq!(
            md_agent_submit_input(node.handle, 100, 7, &agent_key_b, 10_036_000),
            MdStatus::MdErrPermissionDenied
        );

        // 8. Export & verify Keyed-BLAKE3 audit chain + detect tampering!
        let mut audit_slice = MdByteSlice::default();
        assert_eq!(
            md_agent_export_audit_jsonl(node.handle, &mut audit_slice),
            MdStatus::MdOk
        );
        let audit_jsonl = slice_to_string_and_free(audit_slice);
        let mut valid_count = 0u32;
        assert_eq!(
            md_agent_verify_audit_jsonl(
                node.handle,
                audit_jsonl.as_ptr(),
                audit_jsonl.len(),
                &mut valid_count,
            ),
            MdStatus::MdOk
        );
        assert!(valid_count >= 7);

        let tampered = audit_jsonl.replace("UAC desktop switch", "benign window");
        let mut bad_count = 99u32;
        assert_eq!(
            md_agent_verify_audit_jsonl(
                node.handle,
                tampered.as_ptr(),
                tampered.len(),
                &mut bad_count,
            ),
            MdStatus::MdErrProto
        );
        assert_eq!(bad_count, 0);

        // 9. Tick past 5000 ms lease TTL expires session cleanly.
        assert_eq!(md_kvm_tick(node.handle, 20_000_000, 20_000_000), MdStatus::MdOk);
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentIdle as u8
        );
    }
}

#[test]
fn null_pointer_guards_on_all_phase3_ffi_exports() {
    let mut slice = MdByteSlice::default();
    let mut count = 0u32;
    // SAFETY: Intentionally passing null pointers to verify defensive FFI validation.
    unsafe {
        assert_eq!(
            md_kvm_set_engine_v3_enabled(core::ptr::null_mut(), 1),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_kvm_register_peer(core::ptr::null_mut(), core::ptr::null(), 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_kvm_unregister_peer(core::ptr::null_mut(), core::ptr::null()),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_kvm_update_peer_rtt(core::ptr::null_mut(), core::ptr::null(), 100, 1, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_kvm_ingest_remote_batch(core::ptr::null_mut(), core::ptr::null(), core::ptr::null(), 0, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_kvm_ingest_mdk1(core::ptr::null_mut(), core::ptr::null(), core::ptr::null(), 0, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(md_kvm_tick(core::ptr::null_mut(), 0, 0), MdStatus::MdErrInvalidArg);
        assert_eq!(
            md_kvm_hid_map_lookup_json(core::ptr::null_mut(), core::ptr::null(), 0, &mut slice),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_display_command_json(core::ptr::null_mut(), core::ptr::null(), 0, &mut slice),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_agent_notify_sensitive_boundary(core::ptr::null_mut(), 1, core::ptr::null(), 0, 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_agent_submit_input(core::ptr::null_mut(), 0, 0, core::ptr::null(), 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_agent_export_audit_jsonl(core::ptr::null_mut(), &mut slice),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_agent_verify_audit_jsonl(core::ptr::null_mut(), core::ptr::null(), 0, &mut count),
            MdStatus::MdErrInvalidArg
        );
    }
}

#[test]
fn p0_1_reentrant_ddc_vtable_callback_does_not_deadlock() {
    struct ReentrantCtx {
        handle: Mutex<*mut MdCoreRuntime>,
        reentrant_pod_ok: AtomicU32,
        reentrant_summary_ok: AtomicU32,
        reentrant_intent_ok: AtomicU32,
        reentrant_audio_ok: AtomicU32,
    }
    // SAFETY: Accessed synchronously on the single test thread via Mutex/Atomics.
    unsafe impl Sync for ReentrantCtx {}

    extern "C" fn reentrant_ddc_execute(
        user_data: *mut c_void,
        display_key_utf8: *const c_char,
        _vcp_code: u8,
        _value: u16,
    ) -> i32 {
        if user_data.is_null() || display_key_utf8.is_null() {
            return -1;
        }
        // SAFETY: `user_data` points to `ReentrantCtx` alive for the full test.
        let ctx = unsafe { &*(user_data as *const ReentrantCtx) };
        let handle = *ctx.handle.lock().unwrap();
        if handle.is_null() {
            return -2;
        }

        // 1. Lock-free POD snapshot read inside `ddc_execute`.
        let mut pod = MdCoreSnapshotPod::default();
        // SAFETY: `handle` is live and `pod` is stack-allocated.
        if unsafe { md_core_read_snapshot_pod(handle, &mut pod) } == MdStatus::MdOk {
            ctx.reentrant_pod_ok.fetch_add(1, Ordering::SeqCst);
        }

        // 2. RuntimeInner-locking FFI call: `md_display_command_json("summary")`.
        let summary_req = r#"{"cmd":"summary"}"#;
        let mut out = MdByteSlice::default();
        // SAFETY: `handle` is live and `summary_req` is valid UTF-8.
        if unsafe {
            md_display_command_json(handle, summary_req.as_ptr(), summary_req.len(), &mut out)
        } == MdStatus::MdOk
        {
            // SAFETY: `out` was allocated by Rust FFI.
            unsafe { md_core_free_slice(out) };
            ctx.reentrant_summary_ok.fetch_add(1, Ordering::SeqCst);
        }

        // 3. RuntimeInner-locking FFI call: `md_core_dispatch_intent(NoopPing)`.
        let ping = MdIntent {
            kind: MdIntentKind::MdIntentNoopPing as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            ..MdIntent::default()
        };
        // SAFETY: `handle` is live and `ping` is stack-owned.
        if unsafe { md_core_dispatch_intent(handle, &ping) } == MdStatus::MdOk {
            ctx.reentrant_intent_ok.fetch_add(1, Ordering::SeqCst);
        }

        // 4. RuntimeInner-locking FFI call: `md_audio_set_route_gain` (returns InvalidArg for
        //    unregistered slot — crucially acquires and releases `RuntimeInner` without deadlocking!).
        // SAFETY: `handle` is live.
        let audio_st = unsafe { md_audio_set_route_gain(handle, 1, 0, 100, 0, 100, 0, 0) };
        if audio_st == MdStatus::MdOk || audio_st == MdStatus::MdErrInvalidArg {
            ctx.reentrant_audio_ok.fetch_add(1, Ordering::SeqCst);
        }

        0
    }

    let ctx = Box::new(ReentrantCtx {
        handle: Mutex::new(core::ptr::null_mut()),
        reentrant_pod_ok: AtomicU32::new(0),
        reentrant_summary_ok: AtomicU32::new(0),
        reentrant_intent_ok: AtomicU32::new(0),
        reentrant_audio_ok: AtomicU32::new(0),
    });

    let c_host = CString::new(HOST_MAC).unwrap();
    let c_name = CString::new("Reentrant-Host").unwrap();
    let c_os = CString::new("macos").unwrap();
    let vtable = MdShellVTable {
        struct_size: size_of::<MdShellVTable>(),
        seal_secret: None,
        unseal_secret: None,
        ddc_execute: Some(reentrant_ddc_execute),
        clipboard_write: None,
    };
    let cfg = MdCoreConfig {
        abi_version: MD_CORE_ABI_VERSION,
        host_id_utf8: c_host.as_ptr(),
        host_name_utf8: c_name.as_ptr(),
        os_tag_utf8: c_os.as_ptr(),
        data_dir_utf8: core::ptr::null(),
        capability_flags: 0,
        discovery_udp_port: 0,
        control_tcp_port: 0,
        bulk_tcp_port: 0,
        media_udp_port: 0,
        agent_auth_level: MdAgentAuthLevel::MdAgentAuthOff as u8,
        _reserved: [0; 5],
    };
    let cbs = MdCoreCallbacks {
        user_data: &*ctx as *const ReentrantCtx as *mut c_void,
        on_snapshot_changed: None,
        on_inject_ready: None,
        on_log: None,
        apply_socket_qos: None,
        now_mono_us_override: None,
        shell_vtable: &vtable as *const MdShellVTable,
    };

    let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
    // SAFETY: `cfg`, `cbs`, and `handle` are valid stack values.
    unsafe {
        assert_eq!(md_core_create(&cfg, cbs, &mut handle), MdStatus::MdOk);
        *ctx.handle.lock().unwrap() = handle;

        // Path A: `md_display_command_json` (`ddc_relay.execute_local`).
        let local_ddc =
            r#"{"cmd":"ddc_relay","op":"execute_local","display_key":"DEL-27","vcp_code":96,"value":17}"#;
        let mut out = MdByteSlice::default();
        assert_eq!(
            md_display_command_json(handle, local_ddc.as_ptr(), local_ddc.len(), &mut out),
            MdStatus::MdOk
        );
        let resp = slice_to_string_and_free(out);
        assert!(resp.contains("\"ok\":true"));

        // Path B: `md_display_command_json` (`ddc_relay.handle_incoming`).
        let incoming_ddc = format!(
            r#"{{
                "cmd": "ddc_relay",
                "op": "handle_incoming",
                "request": {{
                    "request_id": 77,
                    "pnp_id": "DEL41A2",
                    "serial_number": 987654,
                    "target_display_key": "DEL-27",
                    "vcp_code": 96,
                    "target_value": 15,
                    "timeout_ms": 2500
                }},
                "local_monitors": [{{
                    "host_id": "{HOST_MAC}",
                    "display_key": "DEL-27",
                    "display_name": "Dell 27",
                    "pnp_id": "DEL41A2",
                    "serial_number": 987654,
                    "is_active": true,
                    "supports_ddc_input": true,
                    "is_smart_monitor": false,
                    "anchored_vcp60": 15
                }}],
                "elapsed_ms": 5
            }}"#
        );
        let mut out2 = MdByteSlice::default();
        assert_eq!(
            md_display_command_json(handle, incoming_ddc.as_ptr(), incoming_ddc.len(), &mut out2),
            MdStatus::MdOk
        );
        let resp2 = slice_to_string_and_free(out2);
        assert!(resp2.contains("\"ok\":true"));

        // Path C: `md_core_dispatch_intent` (`MdIntentDisplayDdcSetVcp`).
        let ddc_payload = b"DEL-27";
        let ddc_intent = MdIntent {
            kind: MdIntentKind::MdIntentDisplayDdcSetVcp as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            int_arg0: 0x60,
            int_arg1: 17,
            payload_ptr: ddc_payload.as_ptr(),
            payload_len: ddc_payload.len(),
        };
        assert_eq!(md_core_dispatch_intent(handle, &ddc_intent), MdStatus::MdOk);

        assert_eq!(ctx.reentrant_pod_ok.load(Ordering::SeqCst), 3);
        assert_eq!(ctx.reentrant_summary_ok.load(Ordering::SeqCst), 3);
        assert_eq!(ctx.reentrant_intent_ok.load(Ordering::SeqCst), 3);
        assert_eq!(ctx.reentrant_audio_ok.load(Ordering::SeqCst), 3);

        assert_eq!(md_core_shutdown(handle), MdStatus::MdOk);
        md_core_destroy(handle);
    }
}

#[test]
fn p0_3_p0_4_p1_6_p1_7_ffi_security_hardening_and_off_host_commands() {
    const HOST_C: &str = "cccccccc-cccc-4ccc-8ccc-cccccccccccc";

    // 1. P0-4: `md_core_create` MUST clamp non-Off `agent_auth_level` to `Off` at startup.
    let c_host = CString::new(HOST_MAC).unwrap();
    let c_name = CString::new("Clamp-Host").unwrap();
    let c_os = CString::new("macos").unwrap();
    let cfg = MdCoreConfig {
        abi_version: MD_CORE_ABI_VERSION,
        host_id_utf8: c_host.as_ptr(),
        host_name_utf8: c_name.as_ptr(),
        os_tag_utf8: c_os.as_ptr(),
        data_dir_utf8: core::ptr::null(),
        capability_flags: 0,
        discovery_udp_port: 0,
        control_tcp_port: 0,
        bulk_tcp_port: 0,
        media_udp_port: 0,
        agent_auth_level: MdAgentAuthLevel::MdAgentAuthInteractive as u8,
        _reserved: [0; 5],
    };
    let mut clamped_handle: *mut MdCoreRuntime = core::ptr::null_mut();
    // SAFETY: Stack pointers valid for `md_core_create`.
    unsafe {
        assert_eq!(
            md_core_create(&cfg, MdCoreCallbacks::default(), &mut clamped_handle),
            MdStatus::MdOk
        );
        let mut pod = MdCoreSnapshotPod::default();
        assert_eq!(md_core_read_snapshot_pod(clamped_handle, &mut pod), MdStatus::MdOk);
        assert_eq!(
            pod.active_agent_session.auth_level,
            MdAgentAuthLevel::MdAgentAuthOff as u8
        );
        let _ = md_core_shutdown(clamped_handle);
        md_core_destroy(clamped_handle);
    }

    // 2. Full FFI security matrix on a standard TestNode.
    let node = TestNode::new(HOST_MAC, "macos", 0);
    let c_win = CString::new(HOST_WIN).unwrap();
    let c_host_c = CString::new(HOST_C).unwrap();

    // Helper: 0x32 batch with FLAG_HAS_ACTOR_EXT (bit 1 = 0x0002) carrying `actor_short_id` trailer.
    let encode_agent_key_batch = |actor_short_id: u64, hid_usage: u16| -> Vec<u8> {
        let mut out = Vec::with_capacity(28);
        out.extend_from_slice(&1u32.to_be_bytes());
        out.extend_from_slice(&1u16.to_be_bytes());
        out.extend_from_slice(&0x0002u16.to_be_bytes()); // FLAG_HAS_ACTOR_EXT
        out.push(5); // KvmInputEventKind::Key
        out.push(1); // key down
        out.extend_from_slice(&hid_usage.to_be_bytes());
        out.extend_from_slice(&0i32.to_be_bytes());
        out.extend_from_slice(&0i32.to_be_bytes());
        out.extend_from_slice(&actor_short_id.to_be_bytes());
        out
    };

    // SAFETY: All pointers below are valid stack/slice references.
    unsafe {
        assert_eq!(md_kvm_register_peer(node.handle, c_win.as_ptr(), 1), MdStatus::MdOk);
        assert_eq!(md_kvm_register_peer(node.handle, c_host_c.as_ptr(), 1), MdStatus::MdOk);

        // P0-4: Origin matrix rejects RemotePeer & AiAgent on PeerPairApprove, PeerUnpair,
        // ClipboardSetEnabled, and all Agent* lifecycle intents.
        for &kind in &[
            MdIntentKind::MdIntentPeerPairApprove as u32,
            MdIntentKind::MdIntentPeerUnpair as u32,
            MdIntentKind::MdIntentClipboardSetEnabled as u32,
            MdIntentKind::MdIntentAgentSetAuthLevel as u32,
            MdIntentKind::MdIntentAgentPauseSession as u32,
            MdIntentKind::MdIntentAgentResumeSession as u32,
            MdIntentKind::MdIntentAgentRevokeSession as u32,
        ] {
            for &origin in &[
                MdIntentOrigin::MdIntentOriginRemotePeer as u32,
                MdIntentOrigin::MdIntentOriginAiAgent as u32,
            ] {
                let bad_intent = MdIntent {
                    kind,
                    flags: origin | MD_INTENT_FLAG_USER_CONFIRMED,
                    int_arg0: 0,
                    ..MdIntent::default()
                };
                assert_eq!(
                    md_core_dispatch_intent(node.handle, &bad_intent),
                    MdStatus::MdErrPermissionDenied
                );
            }
        }

        // Grant Interactive + active lease bound to HOST_WIN with explicit actor_short_id = 0xCAFE_1234.
        let lease_json = format!(
            r#"{{
                "lease_id": 500,
                "actor_short_id": 3405648436,
                "agent_id": "agent-ffi",
                "agent_name": "Agent FFI",
                "source_host_id": "{HOST_WIN}",
                "target_host_id": "{HOST_MAC}",
                "target_display_key": "DEL-27",
                "interactive": true
            }}"#
        );
        let grant = MdIntent {
            kind: MdIntentKind::MdIntentAgentSetAuthLevel as u32,
            flags: (MdIntentOrigin::MdIntentOriginLocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: MdAgentAuthLevel::MdAgentAuthInteractive as i64,
            payload_ptr: lease_json.as_ptr(),
            payload_len: lease_json.len(),
            ..MdIntent::default()
        };
        assert_eq!(md_core_dispatch_intent(node.handle, &grant), MdStatus::MdOk);

        // P0-3: lease_id == 0 rejected on `md_agent_submit_input`!
        let key_a = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: MdActorKind::MdActorAiAgent as u8,
            hid_usage: 0x04,
            host_mono_us: 10_010_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_agent_submit_input(node.handle, 0, 3405648436, &key_a, 10_010_000),
            MdStatus::MdErrPermissionDenied
        );

        // P0-3: Host C spoofing Host Win's exact actor_short_id via 0x32 batch is rejected!
        let agent_batch = encode_agent_key_batch(3405648436, 0x04);
        assert_eq!(
            md_kvm_ingest_remote_batch(
                node.handle,
                c_host_c.as_ptr(),
                agent_batch.as_ptr(),
                agent_batch.len(),
                10_011_000,
            ),
            MdStatus::MdErrPermissionDenied
        );
        assert!(node.pop_inject().is_empty());

        // Legitimate Host Win succeeds!
        assert_eq!(
            md_kvm_ingest_remote_batch(
                node.handle,
                c_win.as_ptr(),
                agent_batch.as_ptr(),
                agent_batch.len(),
                10_012_000,
            ),
            MdStatus::MdOk
        );
        assert_eq!(node.pop_inject().len(), 1);

        // P1-6: Passing non-zero/garbage `actor_kind` to `md_kvm_on_local_hid_event` MUST still
        // treat the physical event as `Human` and trigger <1ms preemption!
        let uninit_actor_move = MdLocalHidEvent {
            kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
            actor_kind: 0xFF, // garbage / non-human byte
            dx: 2,
            dy: 0,
            host_mono_us: 10_013_000,
            ..MdLocalHidEvent::default()
        };
        assert_eq!(
            md_kvm_on_local_hid_event(node.handle, &uninit_actor_move),
            MdHookDisposition::MdHookPassThrough
        );
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentPausedByHuman as u8
        );
        let swept = node.pop_inject();
        assert!(swept.iter().any(|e| e.hid_usage == 0x04 && e.param1 == 0));

        // P0-4: Sensitive boundary while PausedByHuman -> transitions to AwaitingConfirm,
        // and resume_session is REFUSED until OS emits Cleared (0)!
        let detail = "Winlogon while paused";
        assert_eq!(
            md_agent_notify_sensitive_boundary(
                node.handle,
                1, // Winlogon
                detail.as_ptr(),
                detail.len(),
                10_014_000,
            ),
            MdStatus::MdOk
        );
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentAwaitingConfirm as u8
        );
        let resume = MdIntent {
            kind: MdIntentKind::MdIntentAgentResumeSession as u32,
            flags: (MdIntentOrigin::MdIntentOriginLocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            ..MdIntent::default()
        };
        assert_eq!(
            md_core_dispatch_intent(node.handle, &resume),
            MdStatus::MdErrPermissionDenied
        );
        // OS clears sensitive boundary -> now resume succeeds!
        assert_eq!(
            md_agent_notify_sensitive_boundary(node.handle, 0, core::ptr::null(), 0, 10_015_000),
            MdStatus::MdOk
        );
        assert_eq!(md_core_dispatch_intent(node.handle, &resume), MdStatus::MdOk);
        assert_eq!(
            node.read_pod().active_agent_session.state,
            MdAgentSessionState::MdAgentActive as u8
        );

        // P1-7: Audit tail truncation & empty-string deletion MUST fail `md_agent_verify_audit_jsonl`!
        let mut audit_slice = MdByteSlice::default();
        assert_eq!(
            md_agent_export_audit_jsonl(node.handle, &mut audit_slice),
            MdStatus::MdOk
        );
        let audit_jsonl = slice_to_string_and_free(audit_slice);
        let lines: Vec<&str> = audit_jsonl.lines().collect();
        assert!(lines.len() >= 5);
        let truncated = format!("{}\n", lines[..lines.len() - 1].join("\n"));
        let mut valid_count = 99u32;
        assert_eq!(
            md_agent_verify_audit_jsonl(
                node.handle,
                truncated.as_ptr(),
                truncated.len(),
                &mut valid_count,
            ),
            MdStatus::MdErrProto
        );
        assert_eq!(valid_count, 0);
        assert_eq!(
            md_agent_verify_audit_jsonl(node.handle, core::ptr::null(), 0, &mut valid_count),
            MdStatus::MdErrProto
        );
        assert_eq!(valid_count, 0);
    }

    // 3. OffHost manual override & action outcome commands via `md_display_command_json`.
    let eval_disconnect = |now_ms: i64| {
        format!(
            r#"{{
                "cmd": "off_host_eval",
                "feature_enabled": true,
                "current_displays": [
                    {{ "display_id": 1, "is_active": true, "is_physical": true, "is_builtin": true }},
                    {{ "display_id": 2, "is_active": true, "is_physical": true, "is_builtin": false }}
                ],
                "monitors": [
                    {{
                        "monitor_id": "MON-27U",
                        "linked_display_id": 2,
                        "is_online": true,
                        "current_source": 23,
                        "pending_local_switch_target": null,
                        "locked_local_port": 29,
                        "pinned_local_port": null,
                        "peer_confirmed_active_on_peer": true
                    }}
                ],
                "now_ms": {now_ms}
            }}"#
        )
    };
    let _ = node.display_cmd(&eval_disconnect(1000));
    let dis = node.display_cmd(&eval_disconnect(2000));
    assert!(dis.contains("\"Disconnect\""));
    assert!(dis.contains("\"auto_disconnected_count\":1"));

    // Simulate user manually re-enabling display while still on remote source 23 -> clears count
    // and pins `manual_stay_on_source` so subsequent ticks do NOT re-disconnect!
    let manual_override = r#"{
        "cmd": "off_host_note_manual_override",
        "monitor_id": "MON-27U",
        "enabled": true,
        "effective_source": 23
    }"#;
    let ov_resp = node.display_cmd(manual_override);
    assert!(ov_resp.contains("\"ok\":true"));
    assert!(ov_resp.contains("\"auto_disconnected_count\":0"));
    let stay = node.display_cmd(&eval_disconnect(4000));
    assert!(stay.contains("\"actions\":[]"));

    // Trigger disconnect on another source (24), then return to local (29) -> Reconnect emitted,
    // then report failed OS reconnect via `off_host_commit_result` alias -> restores count to 1!
    let eval_src24 = |now_ms: i64| eval_disconnect(now_ms).replace("\"current_source\": 23", "\"current_source\": 24");
    let _ = node.display_cmd(&eval_src24(5000));
    let dis2 = node.display_cmd(&eval_src24(6000));
    assert!(dis2.contains("\"auto_disconnected_count\":1"));

    let eval_return_local = eval_disconnect(7000)
        .replace("\"current_source\": 23", "\"current_source\": 29")
        .replace("\"display_id\": 2, \"is_active\": true", "\"display_id\": 2, \"is_active\": false");
    let rec_resp = node.display_cmd(&eval_return_local);
    assert!(rec_resp.contains("\"Reconnect\""));
    assert!(rec_resp.contains("\"auto_disconnected_count\":0"));

    let commit_fail = r#"{
        "cmd": "off_host_commit_result",
        "monitor_id": "MON-27U",
        "was_reconnect": true,
        "succeeded": false,
        "now_ms": 7010
    }"#;
    let fail_resp = node.display_cmd(commit_fail);
    assert!(fail_resp.contains("\"ok\":true"));
    assert!(fail_resp.contains("\"auto_disconnected_count\":1"));
}
