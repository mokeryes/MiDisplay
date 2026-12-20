#![allow(unsafe_code)]

//! C99 FFI integration tests for Phase 2 (M6) additive exports:
//! - ABI freeze verification (POD sizes, alignments, `MD_CORE_ABI_VERSION`)
//! - V3 / V2Legacy negotiation & dynamic `CAP_FILE_PULL_STREAM` toggle
//! - 4-layer loop-free clipboard FSM round-trip + clear-index invariant
//! - Isolated 4-quadrant cross-screen drag tokens (`0x2B` / `0x2C`, one-shot & revoke)
//! - Snapshot POD `active_transfer_count` + `remote_file_armed` + `FileTransferCancel` intent
//! - TCP 49529 DRR scheduler (`P0` preemption, empty dequeue, flow cancellation)
//! - Strict cross-platform path sanitizer & atomic non-overwrite staging commit
//! - Null-pointer safety across all additive FFI entry points

use core::mem::{align_of, size_of};
use midisplay_core::*;
use std::ffi::{c_void, CString};
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicI64, AtomicU64, Ordering};

/// Extracts the string value of `"key":"value"` from compact JSON output in tests.
fn extract_json_str(json: &str, key: &str) -> String {
    let needle = format!("\"{key}\":\"");
    let start = json
        .find(&needle)
        .unwrap_or_else(|| panic!("missing key {key} in {json}"))
        + needle.len();
    let rest = &json[start..];
    let end = rest
        .find('"')
        .unwrap_or_else(|| panic!("unterminated string for {key} in {json}"));
    rest[..end].to_owned()
}

/// Extracts the unsigned integer value of `"key":123` from compact JSON output in tests.
fn extract_json_u64(json: &str, key: &str) -> u64 {
    let needle = format!("\"{key}\":");
    let start = json
        .find(&needle)
        .unwrap_or_else(|| panic!("missing key {key} in {json}"))
        + needle.len();
    let digits: String = json[start..]
        .chars()
        .take_while(|c| c.is_ascii_digit())
        .collect();
    digits
        .parse::<u64>()
        .unwrap_or_else(|e| panic!("failed to parse u64 for {key} in {json}: {e}"))
}

extern "C" fn test_clock(user_data: *mut c_void) -> i64 {
    // SAFETY: `user_data` points to a heap-allocated `TestCtx` owned by `TestNode`.
    unsafe { (*(user_data as *const TestCtx)).clock_us.load(Ordering::SeqCst) }
}

extern "C" fn test_notify(user_data: *mut c_void, new_gen: u64) {
    // SAFETY: `user_data` points to a heap-allocated `TestCtx` owned by `TestNode`.
    unsafe {
        (*(user_data as *const TestCtx))
            .last_gen
            .store(new_gen, Ordering::SeqCst);
    }
}

struct TestCtx {
    clock_us: AtomicI64,
    last_gen: AtomicU64,
}

struct TestNode {
    handle: *mut MdCoreRuntime,
    ctx: Box<TestCtx>,
}

impl TestNode {
    fn new(host_id: &str, os_tag: &str) -> Self {
        let ctx = Box::new(TestCtx {
            clock_us: AtomicI64::new(10_000_000),
            last_gen: AtomicU64::new(0),
        });
        let c_host = CString::new(host_id).unwrap();
        let c_name = CString::new("M6-Test-Host").unwrap();
        let c_os = CString::new(os_tag).unwrap();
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
            user_data: &*ctx as *const TestCtx as *mut c_void,
            on_snapshot_changed: Some(test_notify),
            now_mono_us_override: Some(test_clock),
            ..MdCoreCallbacks::default()
        };
        let mut handle: *mut MdCoreRuntime = core::ptr::null_mut();
        // SAFETY: `cfg`, `cbs`, and `handle` are valid for the duration of `md_core_create`.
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
        take_utf8_slice(slice)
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

fn take_utf8_slice(slice: MdByteSlice) -> String {
    assert!(!slice.ptr.is_null());
    assert!(slice.len > 0);
    // SAFETY: Non-null `slice` was allocated by Rust FFI and is valid for `slice.len` bytes.
    let s = unsafe {
        let bytes = core::slice::from_raw_parts(slice.ptr, slice.len);
        std::str::from_utf8(bytes).unwrap().to_owned()
    };
    // SAFETY: `slice` is released exactly once via `md_core_free_slice`.
    unsafe { md_core_free_slice(slice) };
    s
}

fn take_bytes_slice(slice: MdByteSlice) -> Vec<u8> {
    assert!(!slice.ptr.is_null());
    // SAFETY: Non-null `slice` was allocated by Rust FFI and is valid for `slice.len` bytes.
    let v = unsafe { core::slice::from_raw_parts(slice.ptr, slice.len).to_vec() };
    // SAFETY: `slice` is released exactly once via `md_core_free_slice`.
    unsafe { md_core_free_slice(slice) };
    v
}

#[test]
fn abi_freeze_invariants_preserved() {
    assert_eq!(md_core_abi_version(), 0x0001_0000);
    assert_eq!(size_of::<MdCoreSnapshotHeader>(), 32);
    assert_eq!(align_of::<MdCoreSnapshotHeader>(), 8);
    assert_eq!(size_of::<MdCoreSnapshotPod>(), 240);
    assert_eq!(align_of::<MdCoreSnapshotPod>(), 8);
    assert_eq!(size_of::<MdLocalHidEvent>(), 32);
    assert_eq!(size_of::<MdInjectEvent>(), 32);
    assert_eq!(size_of::<MdRenderResult>(), 12);
    assert_eq!(size_of::<MdActiveAgentSessionSummary>(), 152);
}

#[test]
fn transfer_v3_v2_negotiation_and_capability_bit_toggle() {
    let node = TestNode::new("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "macos");
    let cap_file_pull = 1u64 << 10;

    // SAFETY: `node.handle` is live.
    unsafe {
        assert_eq!(md_transfer_is_v3_enabled(node.handle), 1);
        assert_eq!(
            md_transfer_negotiate_protocol(node.handle, cap_file_pull),
            3
        );
        assert_eq!(md_transfer_negotiate_protocol(node.handle, 0), 2);
        assert_eq!(md_transfer_negotiate_protocol(core::ptr::null(), cap_file_pull), 0);
        assert_eq!(md_transfer_is_v3_enabled(core::ptr::null()), 0);

        // Capability bit 10 advertised by default.
        let snap1 = node.read_snapshot_json();
        let caps1 = extract_json_u64(&snap1, "capability_flags");
        assert_ne!(caps1 & cap_file_pull, 0);

        // Disable v3 -> instant V2Legacy fallback and bit 10 cleared.
        let gen_before = node.read_pod().header.generation;
        assert_eq!(md_transfer_set_v3_enabled(node.handle, 0), MdStatus::MdOk);
        assert_eq!(md_transfer_is_v3_enabled(node.handle), 0);
        assert_eq!(
            md_transfer_negotiate_protocol(node.handle, cap_file_pull),
            2
        );
        assert!(node.read_pod().header.generation > gen_before);
        let snap2 = node.read_snapshot_json();
        let caps2 = extract_json_u64(&snap2, "capability_flags");
        assert_eq!(caps2 & cap_file_pull, 0);

        // Re-enable v3 -> V3 restored and bit 10 set.
        assert_eq!(md_transfer_set_v3_enabled(node.handle, 1), MdStatus::MdOk);
        assert_eq!(md_transfer_is_v3_enabled(node.handle), 1);
        assert_eq!(
            md_transfer_negotiate_protocol(node.handle, cap_file_pull),
            3
        );
    }
}

#[test]
fn clipboard_four_layer_roundtrip_and_drag_isolation_over_ffi() {
    let node = TestNode::new("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "macos");

    // 1) Privacy filter blocks concealed item.
    let concealed = r#"{
        "formats": ["public.utf8-plain-text", "org.nspasteboard.ConcealedType"],
        "change_count": 1,
        "payload": { "kind": "text", "text": "hunter2" }
    }"#;
    let mut out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid stack references.
    let st = unsafe {
        md_clipboard_observe_local_json(
            node.handle,
            concealed.as_ptr(),
            concealed.len(),
            1_000,
            &mut out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let resp = take_utf8_slice(out);
    assert_eq!(extract_json_str(&resp, "decision"), "ignore_privacy");

    // 2) Remote text ingest arms Layer 2 echo guard; immediate local echo is suppressed once.
    let remote_text = r#"{
        "kind": "text",
        "origin_host_id": "a91c07d4-22be-4f6a-8d35-70e1b4c9f263",
        "logical_clock": 4,
        "text": "synced-from-win",
        "expected_change_count": 20
    }"#;
    let mut out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_ingest_remote_json(
            node.handle,
            remote_text.as_ptr(),
            remote_text.len(),
            2_000,
            &mut out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let resp = take_utf8_slice(out);
    assert_eq!(extract_json_str(&resp, "action"), "apply_text");
    assert!(resp.contains("\"triggers_file_receive\":false"));
    assert!(resp.contains("\"echo_guard_armed\":true"));

    let local_echo = r#"{
        "formats": ["public.utf8-plain-text"],
        "change_count": 20,
        "payload": { "kind": "text", "text": "synced-from-win" }
    }"#;
    let mut out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_observe_local_json(
            node.handle,
            local_echo.as_ptr(),
            local_echo.len(),
            2_100,
            &mut out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let resp = take_utf8_slice(out);
    assert_eq!(extract_json_str(&resp, "decision"), "ignore_echo");

    // 3) Local file copy issues 64-hex pull token; validate returns JSON metadata.
    let local_files = r#"{
        "formats": ["public.file-url"],
        "change_count": 21,
        "payload": {
            "kind": "files",
            "items": [{"name": "report.pdf", "size_bytes": 4096, "is_dir": false}],
            "source_paths": ["/Users/demo/report.pdf"]
        }
    }"#;
    let mut out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_observe_local_json(
            node.handle,
            local_files.as_ptr(),
            local_files.len(),
            3_000,
            &mut out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let resp = take_utf8_slice(out);
    assert_eq!(extract_json_str(&resp, "decision"), "send_file_index");
    let token = extract_json_str(&resp, "token_hex");
    assert_eq!(token.len(), 64);

    let mut tok_out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_validate_file_token(
            node.handle,
            token.as_ptr(),
            token.len(),
            3_500,
            &mut tok_out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let meta = take_utf8_slice(tok_out);
    assert_eq!(extract_json_str(&meta, "token_hex"), token);

    // Invalid token -> MD_OK + { NULL, 0, 0 }.
    let bad = "0".repeat(64);
    let mut bad_out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_validate_file_token(node.handle, bad.as_ptr(), bad.len(), 3_500, &mut bad_out)
    };
    assert_eq!(st, MdStatus::MdOk);
    assert!(bad_out.ptr.is_null() && bad_out.len == 0 && bad_out.cap == 0);

    // 4) Remote file index arms POD snapshot (`remote_file_armed == 1`, item count & bytes).
    let remote_idx = format!(
        r#"{{
            "kind": "file_index",
            "origin_host_id": "a91c07d4-22be-4f6a-8d35-70e1b4c9f263",
            "logical_clock": 100,
            "token_hex": "{}",
            "item_count": 4,
            "total_known_bytes": 65536,
            "items": [{{"name": "clip.mov", "size_bytes": 65536, "is_dir": false}}],
            "issued_mono_us": 4000,
            "expires_mono_us": 604000000
        }}"#,
        "a".repeat(64)
    );
    let mut out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_clipboard_ingest_remote_json(
            node.handle,
            remote_idx.as_ptr(),
            remote_idx.len(),
            4_100,
            &mut out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let resp = take_utf8_slice(out);
    assert_eq!(extract_json_str(&resp, "action"), "armed_remote_file_index");
    assert!(resp.contains("\"triggers_file_receive\":false"));

    let pod = node.read_pod();
    assert_eq!(pod.remote_file_armed, 1);
    assert_eq!(pod.remote_file_item_count, 4);
    assert_eq!(pod.remote_file_known_bytes, 65_536);

    // 5) Drag authorize / validate-and-consume / revoke is completely isolated from clipboard!
    let drag_req = r#"{
        "session_id": 505,
        "target_host_id": "a91c07d4-22be-4f6a-8d35-70e1b4c9f263",
        "target_os": "windows",
        "items": [{"name": "photo.jpg", "size_bytes": 2048, "is_dir": false}],
        "source_paths": ["/Users/demo/photo.jpg"]
    }"#;
    let mut drag_out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_drag_authorize_outbound_json(
            node.handle,
            drag_req.as_ptr(),
            drag_req.len(),
            5_000,
            &mut drag_out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let dv = take_utf8_slice(drag_out);
    assert_eq!(extract_json_str(&dv, "direction"), "MacToWin");
    let drag_tok = extract_json_str(&dv, "drag_token_hex");
    assert_eq!(drag_tok.len(), 64);

    let mut grant_out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_drag_validate_and_consume_token(
            node.handle,
            drag_tok.as_ptr(),
            drag_tok.len(),
            5_500,
            &mut grant_out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let gv = take_utf8_slice(grant_out);
    assert_eq!(extract_json_u64(&gv, "session_id"), 505);

    // One-shot: second consume yields { NULL, 0, 0 }.
    let mut replay_out = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_drag_validate_and_consume_token(
            node.handle,
            drag_tok.as_ptr(),
            drag_tok.len(),
            5_600,
            &mut replay_out,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    assert!(replay_out.ptr.is_null() && replay_out.len == 0);

    // Re-authorize and revoke by session_id.
    let mut drag_out2 = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_drag_authorize_outbound_json(
            node.handle,
            drag_req.as_ptr(),
            drag_req.len(),
            6_000,
            &mut drag_out2,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let dv2 = take_utf8_slice(drag_out2);
    let drag_tok2 = extract_json_str(&dv2, "drag_token_hex");
    let sid = b"505";
    // SAFETY: `node.handle` is live; `sid` is readable.
    let st = unsafe { md_drag_revoke(node.handle, sid.as_ptr(), sid.len()) };
    assert_eq!(st, MdStatus::MdOk);
    let mut after_revoke = MdByteSlice::default();
    // SAFETY: `node.handle` is live; pointers are valid.
    let st = unsafe {
        md_drag_validate_and_consume_token(
            node.handle,
            drag_tok2.as_ptr(),
            drag_tok2.len(),
            6_100,
            &mut after_revoke,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    assert!(after_revoke.ptr.is_null());

    // Clipboard armed remote file index STILL untouched!
    assert_eq!(node.read_pod().remote_file_armed, 1);

    // 6) Clear remote file index clears POD state cleanly and bumps generation.
    let gen_before = node.read_pod().header.generation;
    // SAFETY: `node.handle` is live.
    let st = unsafe { md_clipboard_clear_remote_file_index(node.handle) };
    assert_eq!(st, MdStatus::MdOk);
    let pod_after = node.read_pod();
    assert!(pod_after.header.generation > gen_before);
    assert_eq!(pod_after.remote_file_armed, 0);
    assert_eq!(pod_after.remote_file_item_count, 0);
    assert_eq!(pod_after.remote_file_known_bytes, 0);
    assert_eq!(node.ctx.last_gen.load(Ordering::SeqCst), pod_after.header.generation);
}

#[test]
fn snapshot_pod_transfers_drr_preemption_and_cancel_intent() {
    let node = TestNode::new("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58", "windows");

    // SAFETY: `node.handle` is live.
    unsafe {
        assert_eq!(
            md_transfer_upsert_summary(node.handle, 10, 2, 512, 4096),
            MdStatus::MdOk
        );
        assert_eq!(
            md_transfer_upsert_summary(node.handle, 20, 1, 0, 2048),
            MdStatus::MdOk
        );
        assert_eq!(node.read_pod().header.active_transfer_count, 2);

        // Enqueue P2 (flow 10), P1 (flow 20), P0 (flow 99) -> P0 preempts first!
        let p2 = [0xAAu8; 64];
        let p1 = [0xBBu8; 32];
        let p0 = [0xCCu8; 16];
        assert_eq!(
            md_transfer_drr_enqueue(node.handle, 2, 10, p2.as_ptr(), p2.len()),
            MdStatus::MdOk
        );
        assert_eq!(
            md_transfer_drr_enqueue(node.handle, 1, 20, p1.as_ptr(), p1.len()),
            MdStatus::MdOk
        );
        assert_eq!(
            md_transfer_drr_enqueue(node.handle, 0, 99, p0.as_ptr(), p0.len()),
            MdStatus::MdOk
        );
        // Invalid priority rejected.
        assert_eq!(
            md_transfer_drr_enqueue(node.handle, 9, 1, p0.as_ptr(), p0.len()),
            MdStatus::MdErrInvalidArg
        );

        let mut prio = 255u8;
        let mut flow = 0u32;
        let mut data = MdByteSlice::default();
        assert_eq!(
            md_transfer_drr_dequeue(node.handle, &mut prio, &mut flow, &mut data),
            MdStatus::MdOk
        );
        assert_eq!((prio, flow), (0, 99));
        assert_eq!(take_bytes_slice(data), p0);

        // Cancel transfer 10 via MdIntentFileTransferCancel -> removes from POD AND DRR!
        let cancel_intent = MdIntent {
            kind: MdIntentKind::MdIntentFileTransferCancel as u32,
            flags: MdIntentOrigin::MdIntentOriginLocalUi as u32,
            int_arg0: 10,
            ..MdIntent::default()
        };
        assert_eq!(
            md_core_dispatch_intent(node.handle, &cancel_intent),
            MdStatus::MdOk
        );
        assert_eq!(node.read_pod().header.active_transfer_count, 1);

        // Next dequeue must be flow 20 (flow 10 was dropped).
        assert_eq!(
            md_transfer_drr_dequeue(node.handle, &mut prio, &mut flow, &mut data),
            MdStatus::MdOk
        );
        assert_eq!((prio, flow), (1, 20));
        assert_eq!(take_bytes_slice(data), p1);

        // Queue now empty -> returns MD_OK and { NULL, 0, 0 }.
        assert_eq!(
            md_transfer_drr_dequeue(node.handle, &mut prio, &mut flow, &mut data),
            MdStatus::MdOk
        );
        assert!(data.ptr.is_null() && data.len == 0 && data.cap == 0);

        // Cancel flow explicitly & remove remaining summary.
        assert_eq!(md_transfer_drr_cancel_flow(node.handle, 20), MdStatus::MdOk);
        assert_eq!(md_transfer_remove_summary(node.handle, 20), MdStatus::MdOk);
        assert_eq!(node.read_pod().header.active_transfer_count, 0);
    }
}

#[test]
fn path_sanitizer_rejection_and_atomic_non_overwrite_commit_over_ffi() {
    let valid = b"docs\\sub\\report.txt";
    let mut out = MdByteSlice::default();
    // SAFETY: Stack pointers are valid for this call.
    let st = unsafe { md_path_sanitize_relative(valid.as_ptr(), valid.len(), &mut out) };
    assert_eq!(st, MdStatus::MdOk);
    assert_eq!(take_utf8_slice(out), "docs/sub/report.txt");

    let bad_paths: &[&[u8]] = &[
        b"../escape.txt",
        b"a/../../etc/passwd",
        b"/abs/path.txt",
        b"\\\\server\\share\\file.txt",
        b"C:\\Windows\\System32\\cmd.exe",
        b"normal.txt:ads",
        b"CON.txt",
        b"subdir/nul",
        b"trailing.",
        b"trailing ",
        b"ctrl\x07char.txt",
    ];
    for raw in bad_paths {
        let mut bad_out = MdByteSlice::default();
        // SAFETY: Stack pointers are valid for this call.
        let st = unsafe { md_path_sanitize_relative(raw.as_ptr(), raw.len(), &mut bad_out) };
        assert_eq!(
            st,
            MdStatus::MdErrInvalidArg,
            "expected rejection for {:?}",
            String::from_utf8_lossy(raw)
        );
        assert!(bad_out.ptr.is_null());
    }

    // Atomic non-overwrite commit with exact + case-folded collisions.
    let tmp_dir: PathBuf = std::env::temp_dir().join(format!(
        "midisplay_ffi_commit_test_{}",
        std::process::id()
    ));
    let _ = fs::remove_dir_all(&tmp_dir);
    fs::create_dir_all(&tmp_dir).unwrap();

    let dest_str = tmp_dir.to_string_lossy().into_owned();
    let desired = "Report.txt";

    // Commit 1 -> Report.txt
    let s1 = tmp_dir.join(".Report.txt.t1.midisplay-part");
    fs::write(&s1, b"first").unwrap();
    let s1_str = s1.to_string_lossy().into_owned();
    let mut final1 = MdByteSlice::default();
    // SAFETY: All slices are valid for this call.
    let st = unsafe {
        md_path_commit_staging_no_overwrite(
            s1_str.as_ptr(),
            s1_str.len(),
            dest_str.as_ptr(),
            dest_str.len(),
            desired.as_ptr(),
            desired.len(),
            &mut final1,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let p1 = PathBuf::from(take_utf8_slice(final1));
    assert_eq!(p1.file_name().unwrap(), "Report.txt");
    assert!(!s1.exists());

    // Commit 2 with lowercase "report.txt" -> case-folded collision => "report (1).txt",
    // original "Report.txt" preserved verbatim!
    let s2 = tmp_dir.join(".report.txt.t2.midisplay-part");
    fs::write(&s2, b"second").unwrap();
    let s2_str = s2.to_string_lossy().into_owned();
    let desired2 = "report.txt";
    let mut final2 = MdByteSlice::default();
    // SAFETY: All slices are valid for this call.
    let st = unsafe {
        md_path_commit_staging_no_overwrite(
            s2_str.as_ptr(),
            s2_str.len(),
            dest_str.as_ptr(),
            dest_str.len(),
            desired2.as_ptr(),
            desired2.len(),
            &mut final2,
        )
    };
    assert_eq!(st, MdStatus::MdOk);
    let p2 = PathBuf::from(take_utf8_slice(final2));
    assert_eq!(p2.file_name().unwrap(), "report (1).txt");
    assert_eq!(fs::read(&p1).unwrap(), b"first");
    assert_eq!(fs::read(&p2).unwrap(), b"second");

    // Illegal desired_name rejected with MD_ERR_INVALID_ARG.
    let s3 = tmp_dir.join(".evil.midisplay-part");
    fs::write(&s3, b"evil").unwrap();
    let s3_str = s3.to_string_lossy().into_owned();
    let evil = "../pwn.txt";
    let mut final3 = MdByteSlice::default();
    // SAFETY: All slices are valid for this call.
    let st = unsafe {
        md_path_commit_staging_no_overwrite(
            s3_str.as_ptr(),
            s3_str.len(),
            dest_str.as_ptr(),
            dest_str.len(),
            evil.as_ptr(),
            evil.len(),
            &mut final3,
        )
    };
    assert_eq!(st, MdStatus::MdErrInvalidArg);
    assert!(final3.ptr.is_null());

    let _ = fs::remove_dir_all(&tmp_dir);
}

#[test]
fn null_pointer_safety_across_all_m6_ffi_functions() {
    let mut slice = MdByteSlice::default();
    let mut prio = 0u8;
    let mut flow = 0u32;
    let dummy = b"{}";

    // SAFETY: Explicitly testing null-pointer rejection contracts on every additive FFI entry point.
    unsafe {
        assert_eq!(
            md_transfer_set_v3_enabled(core::ptr::null_mut(), 1),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(md_transfer_is_v3_enabled(core::ptr::null()), 0);
        assert_eq!(md_transfer_negotiate_protocol(core::ptr::null(), u64::MAX), 0);
        assert_eq!(
            md_clipboard_observe_local_json(
                core::ptr::null_mut(),
                dummy.as_ptr(),
                dummy.len(),
                0,
                &mut slice
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_clipboard_ingest_remote_json(
                core::ptr::null_mut(),
                dummy.as_ptr(),
                dummy.len(),
                0,
                &mut slice
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_clipboard_clear_remote_file_index(core::ptr::null_mut()),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_clipboard_validate_file_token(
                core::ptr::null_mut(),
                dummy.as_ptr(),
                dummy.len(),
                0,
                &mut slice
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_drag_authorize_outbound_json(
                core::ptr::null_mut(),
                dummy.as_ptr(),
                dummy.len(),
                0,
                &mut slice
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_drag_validate_and_consume_token(
                core::ptr::null_mut(),
                dummy.as_ptr(),
                dummy.len(),
                0,
                &mut slice
            ),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_drag_revoke(core::ptr::null_mut(), core::ptr::null(), 0),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_transfer_upsert_summary(core::ptr::null_mut(), 1, 1, 0, 10),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_transfer_remove_summary(core::ptr::null_mut(), 1),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_transfer_drr_enqueue(core::ptr::null_mut(), 0, 1, dummy.as_ptr(), dummy.len()),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_transfer_drr_dequeue(core::ptr::null_mut(), &mut prio, &mut flow, &mut slice),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_transfer_drr_cancel_flow(core::ptr::null_mut(), 1),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_path_sanitize_relative(core::ptr::null(), 5, &mut slice),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_path_sanitize_relative(dummy.as_ptr(), dummy.len(), core::ptr::null_mut()),
            MdStatus::MdErrInvalidArg
        );
        assert_eq!(
            md_path_commit_staging_no_overwrite(
                core::ptr::null(),
                0,
                core::ptr::null(),
                0,
                core::ptr::null(),
                0,
                core::ptr::null_mut()
            ),
            MdStatus::MdErrInvalidArg
        );
    }
}
