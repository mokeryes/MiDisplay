//! Integration tests for the additive C99 `md_control_*` Control-Plane ABI.

#![allow(unsafe_code)]

use core::ffi::{c_char, c_void, CStr};
use midisplay_control::{ControlClient, ControlSession, ErrorCode, ServerPush};
use midisplay_core::{
    md_control_alloc_slice, md_control_broadcast_event, md_control_config_flush,
    md_control_config_get_json, md_control_config_migrate_legacy_json, md_control_config_reload,
    md_control_config_set_json, md_control_config_unset_json, md_control_config_validate_toml,
    md_control_create, md_control_destroy, md_control_get_paths_json,
    md_control_resolve_target_json, md_control_secrets_get_ble_token,
    md_control_secrets_get_peer_identity_json, md_control_secrets_set_ble_token,
    md_control_secrets_set_peer_identity_json, md_control_send_ui_directive, md_control_start_ipc,
    md_control_state_get_json, md_control_state_merge_json, md_control_stop_ipc,
    md_control_ui_status_json, md_core_free_slice, MdByteSlice, MdControlHost, MdControlHostConfig,
    MdIntentOrigin, MdStatus, MD_CONTROL_ACTOR_AGENT, MD_CONTROL_ACTOR_HUMAN,
    MD_CONTROL_CHANNEL_AGENT, MD_CONTROL_CHANNEL_CONTROL, MD_CORE_ABI_VERSION,
    MD_INTENT_FLAG_CLI_ORIGIN, MD_INTENT_FLAG_USER_CONFIRMED, MD_INTENT_ORIGIN_MASK,
};
use serde_json::{json, Value};
use std::ffi::CString;
use std::sync::{Arc, Mutex};
use std::time::Duration;

struct RecordedRpcCall {
    channel: u8,
    actor: u8,
    intent_flags: u32,
    _peer_pid: u32,
    method: String,
}

#[derive(Default)]
struct HostTestState {
    calls: Mutex<Vec<RecordedRpcCall>>,
    reloads: Mutex<Vec<(u8, String)>>,
}

extern "C" fn test_rpc_dispatch(
    user_data: *mut c_void,
    channel: u8,
    effective_actor: u8,
    intent_flags: u32,
    peer_pid: u32,
    method_utf8: *const c_char,
    params_json_ptr: *const u8,
    params_json_len: usize,
    out_response_json: *mut MdByteSlice,
) -> i32 {
    // SAFETY: `user_data` points to the live `Arc<HostTestState>` owned by the test.
    let state = unsafe { &*(user_data as *const HostTestState) };
    // SAFETY: `method_utf8` is a NUL-terminated UTF-8 string from `ControlServer`.
    let method = unsafe { CStr::from_ptr(method_utf8) }
        .to_str()
        .unwrap_or("")
        .to_owned();
    let params_bytes = if params_json_len == 0 || params_json_ptr.is_null() {
        &[][..]
    } else {
        // SAFETY: `params_json_ptr` is readable for `params_json_len` bytes during callback.
        unsafe { core::slice::from_raw_parts(params_json_ptr, params_json_len) }
    };
    let params: Value = serde_json::from_slice(params_bytes).unwrap_or(Value::Null);
    state.calls.lock().unwrap().push(RecordedRpcCall {
        channel,
        actor: effective_actor,
        intent_flags,
        _peer_pid: peer_pid,
        method: method.clone(),
    });

    let resp = match method.as_str() {
        "daemon.status" => json!({
            "pid": std::process::id(),
            "mode": "headless",
            "channel_seen": channel,
            "actor_seen": effective_actor,
        }),
        "display.list" => json!({
            "displays": [{
                "id": "disp:uuid:FFI-1",
                "name": "FFI Monitor",
                "brightness": 85
            }]
        }),
        "display.set_brightness" => json!({
            "applied": true,
            "target": params["target"],
            "value": params["value"],
        }),
        "state.snapshot" => json!({ "displays": ["disp:uuid:FFI-1"] }),
        _ => return ErrorCode::MethodNotFound.rpc_code(),
    };
    let bytes = serde_json::to_vec(&resp).unwrap();
    // SAFETY: `bytes` is valid for `bytes.len()` and `out_response_json` is writable.
    let st = unsafe { md_control_alloc_slice(bytes.as_ptr(), bytes.len(), out_response_json) };
    assert_eq!(st, MdStatus::MdOk);
    0
}

extern "C" fn test_config_reload(
    user_data: *mut c_void,
    ok: u8,
    payload_json_ptr: *const u8,
    payload_json_len: usize,
) {
    // SAFETY: `user_data` points to the live `Arc<HostTestState>` owned by the test.
    let state = unsafe { &*(user_data as *const HostTestState) };
    let bytes = if payload_json_len == 0 || payload_json_ptr.is_null() {
        &[][..]
    } else {
        // SAFETY: `payload_json_ptr` is readable for `payload_json_len` bytes during callback.
        unsafe { core::slice::from_raw_parts(payload_json_ptr, payload_json_len) }
    };
    state
        .reloads
        .lock()
        .unwrap()
        .push((ok, String::from_utf8_lossy(bytes).into_owned()));
}

unsafe fn slice_to_string_and_free(slice: MdByteSlice) -> String {
    let s = if slice.ptr.is_null() || slice.len == 0 {
        String::new()
    } else {
        // SAFETY: `slice` was allocated by `md_control_*` and is valid for `slice.len` bytes.
        let bytes = unsafe { core::slice::from_raw_parts(slice.ptr, slice.len) };
        String::from_utf8_lossy(bytes).into_owned()
    };
    // SAFETY: Frees Rust-owned `MdByteSlice` allocated by `md_control_*`.
    unsafe { md_core_free_slice(slice) };
    s
}

#[test]
fn md_control_c_abi_lifecycle_dual_channel_config_secrets_migration_and_events() {
    let tmp = tempfile::tempdir().unwrap();
    let dir_c = CString::new(tmp.path().to_str().unwrap()).unwrap();
    let ver_c = CString::new("0.9.9-ffi").unwrap();
    let hid_c = CString::new("CAFEBABE").unwrap();

    let host_state = Arc::new(HostTestState::default());
    let cfg = MdControlHostConfig {
        abi_version: MD_CORE_ABI_VERSION,
        config_dir_override_utf8: dir_c.as_ptr(),
        engine_version_utf8: ver_c.as_ptr(),
        host_id_utf8: hid_c.as_ptr(),
        headless_mode: 1,
        enable_file_watcher: 1,
        _reserved: [0; 6],
        user_data: Arc::as_ptr(&host_state) as *mut c_void,
        on_rpc_dispatch: Some(test_rpc_dispatch),
        on_config_reload: Some(test_config_reload),
        on_log: None,
    };

    // SAFETY: End-to-end FFI contract test exercising valid pointers and owning handles cleanly.
    unsafe {
        let mut host: *mut MdControlHost = core::ptr::null_mut();
        assert_eq!(md_control_create(&cfg, &mut host), MdStatus::MdOk);
        assert!(!host.is_null());

        // Paths
        let mut paths_slice = MdByteSlice::default();
        assert_eq!(md_control_get_paths_json(host, &mut paths_slice), MdStatus::MdOk);
        let paths_json: Value =
            serde_json::from_str(&slice_to_string_and_free(paths_slice)).unwrap();
        let ctrl_ep = paths_json["control_endpoint"].as_str().unwrap().to_owned();
        let agent_ep = paths_json["agent_endpoint"].as_str().unwrap().to_owned();
        assert_eq!(paths_json["isolated"], true);

        // Start IPC
        assert_eq!(md_control_start_ipc(host), MdStatus::MdOk);

        // Config set / get / unset / flush / validate / reload via C ABI
        let set_body = br#"{"ui.theme":"soft","ui.emboss_depth":77}"#;
        let mut res_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_set_json(host, set_body.as_ptr(), set_body.len(), 0, &mut res_slice),
            MdStatus::MdOk
        );
        let set_val: Value = serde_json::from_str(&slice_to_string_and_free(res_slice)).unwrap();
        assert_eq!(set_val["config"]["ui"]["theme"], "soft");
        assert_eq!(md_control_config_flush(host), MdStatus::MdOk);

        let key_c = CString::new("ui.emboss_depth").unwrap();
        let mut get_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_get_json(host, key_c.as_ptr(), &mut get_slice),
            MdStatus::MdOk
        );
        assert_eq!(slice_to_string_and_free(get_slice), "77");

        let unset_keys = br#"["ui.emboss_depth"]"#;
        let mut unset_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_unset_json(
                host,
                unset_keys.as_ptr(),
                unset_keys.len(),
                &mut unset_slice
            ),
            MdStatus::MdOk
        );
        let unset_val: Value =
            serde_json::from_str(&slice_to_string_and_free(unset_slice)).unwrap();
        assert_eq!(unset_val["config"]["ui"]["emboss_depth"], 50);
        assert_eq!(md_control_config_flush(host), MdStatus::MdOk);

        let mut reload_slice = MdByteSlice::default();
        assert_eq!(md_control_config_reload(host, &mut reload_slice), MdStatus::MdOk);
        let reload_val: Value =
            serde_json::from_str(&slice_to_string_and_free(reload_slice)).unwrap();
        assert_eq!(reload_val["reloaded"], true);

        let valid_toml = b"schema_version = 1\n[ui]\ntheme = \"glass\"\n";
        let mut val_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_validate_toml(valid_toml.as_ptr(), valid_toml.len(), &mut val_slice),
            MdStatus::MdOk
        );
        let val_json: Value = serde_json::from_str(&slice_to_string_and_free(val_slice)).unwrap();
        assert_eq!(val_json["valid"], true);

        let bad_toml = b"schema_version = 1\n[ui]\ntheme = \"broken\"\n";
        let mut bad_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_validate_toml(bad_toml.as_ptr(), bad_toml.len(), &mut bad_slice),
            MdStatus::MdErrProto
        );
        let bad_json: Value = serde_json::from_str(&slice_to_string_and_free(bad_slice)).unwrap();
        assert_eq!(bad_json["valid"], false);

        // State merge & get
        let state_patch = br#"{"has_launched_before":true,"host_id":"CAFEBABE"}"#;
        assert_eq!(
            md_control_state_merge_json(host, state_patch.as_ptr(), state_patch.len()),
            MdStatus::MdOk
        );
        let mut st_slice = MdByteSlice::default();
        assert_eq!(md_control_state_get_json(host, &mut st_slice), MdStatus::MdOk);
        let st_val: Value = serde_json::from_str(&slice_to_string_and_free(st_slice)).unwrap();
        assert_eq!(st_val["has_launched_before"], true);
        assert_eq!(st_val["host_id"], "CAFEBABE");

        // Secrets BLE token & Peer identity
        let mon_c = CString::new("smart-1").unwrap();
        let tok_c = CString::new("secret-token-xyz").unwrap();
        assert_eq!(
            md_control_secrets_set_ble_token(host, mon_c.as_ptr(), tok_c.as_ptr()),
            MdStatus::MdOk
        );
        let mut tok_slice = MdByteSlice::default();
        assert_eq!(
            md_control_secrets_get_ble_token(host, mon_c.as_ptr(), &mut tok_slice),
            MdStatus::MdOk
        );
        assert_eq!(slice_to_string_and_free(tok_slice), "secret-token-xyz");

        let pi_bytes = br#"{"host_id":"CAFEBABE","ed25519_private_key_hex":"aabb","x25519_private_key_hex":"ccdd","paired_peer_public_keys":{}}"#;
        assert_eq!(
            md_control_secrets_set_peer_identity_json(host, pi_bytes.as_ptr(), pi_bytes.len()),
            MdStatus::MdOk
        );
        let mut pi_slice = MdByteSlice::default();
        assert_eq!(
            md_control_secrets_get_peer_identity_json(host, &mut pi_slice),
            MdStatus::MdOk
        );
        let pi_val: Value = serde_json::from_str(&slice_to_string_and_free(pi_slice)).unwrap();
        assert_eq!(pi_val["ed25519_private_key_hex"], "aabb");

        // Legacy migration via C ABI
        let src_c = CString::new("macos_defaults").unwrap();
        let legacy_snap = br#"{"defaults":{"g3-display-aliases":{"disp:1":"Studio"}}}"#;
        let mut mig_slice = MdByteSlice::default();
        assert_eq!(
            md_control_config_migrate_legacy_json(
                host,
                src_c.as_ptr(),
                legacy_snap.as_ptr(),
                legacy_snap.len(),
                0,
                1,
                &mut mig_slice,
            ),
            MdStatus::MdOk
        );
        let mig_val: Value = serde_json::from_str(&slice_to_string_and_free(mig_slice)).unwrap();
        assert_eq!(mig_val["migrated"], true);
        assert_eq!(mig_val["legacy_preserved"], true);

        // Selector resolution via C ABI
        let cands = br#"[{"id":"smart:aaaa1111","name":"D1","channel":"ble"},{"id":"smart:aaaa2222","name":"D2","channel":"ddc"}]"#;
        let amb_sel = CString::new("aaaa").unwrap();
        let mut sel_slice = MdByteSlice::default();
        assert_eq!(
            md_control_resolve_target_json(
                amb_sel.as_ptr(),
                cands.as_ptr(),
                cands.len(),
                0,
                1,
                &mut sel_slice,
            ),
            MdStatus::MdErrInvalidArg
        );
        let sel_val: Value = serde_json::from_str(&slice_to_string_and_free(sel_slice)).unwrap();
        assert_eq!(sel_val["ok"], false);
        assert_eq!(sel_val["error"]["data"]["code"], "AMBIGUOUS_TARGET");

        // Dual-channel live RPC calls over IPC -> host callback!
        let mut ctrl = ControlClient::connect(&ctrl_ep, Duration::from_secs(3)).unwrap();
        let _ = ctrl.hello("cli", "0.1.0", None).unwrap();
        let ds = ctrl.call("daemon.status", json!({})).unwrap();
        assert_eq!(ds["channel_seen"], MD_CONTROL_CHANNEL_CONTROL);
        assert_eq!(ds["actor_seen"], MD_CONTROL_ACTOR_HUMAN);

        let mut agent = ControlClient::connect(&agent_ep, Duration::from_secs(3)).unwrap();
        let _ = agent.hello("gui", "0.1.0", Some("human")).unwrap();
        let dl = agent.call("display.list", json!({})).unwrap();
        assert_eq!(dl["displays"][0]["id"], "disp:uuid:FFI-1");

        // Verify agent channel forced AiAgent & CLI flag without USER_CONFIRMED.
        {
            let calls = host_state.calls.lock().unwrap();
            let agent_entry = calls
                .iter()
                .find(|c| c.channel == MD_CONTROL_CHANNEL_AGENT && c.method == "display.list")
                .expect("agent display.list call recorded");
            assert_eq!(agent_entry.actor, MD_CONTROL_ACTOR_AGENT);
            assert_eq!(
                agent_entry.intent_flags & MD_INTENT_ORIGIN_MASK,
                MdIntentOrigin::MdIntentOriginAiAgent as u32
            );
            assert_ne!(agent_entry.intent_flags & MD_INTENT_FLAG_CLI_ORIGIN, 0);
            assert_eq!(agent_entry.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED, 0);
        }

        // Event broadcast from C ABI -> ControlClient watch
        let ep_clone = ctrl_ep.clone();
        let sub_thread = std::thread::spawn(move || {
            let mut sub = ControlClient::connect(&ep_clone, Duration::from_secs(3)).unwrap();
            let mut got = Vec::new();
            sub.subscribe_and_watch(&["display".into()], false, |ev| {
                got.push(ev);
                false
            })
            .unwrap();
            got
        });
        std::thread::sleep(Duration::from_millis(80));
        let topic_c = CString::new("display").unwrap();
        let kind_c = CString::new("display.brightness_changed").unwrap();
        let payload = br#"{"display_id":"disp:uuid:FFI-1","brightness":90}"#;
        let mut seq = 0u64;
        assert_eq!(
            md_control_broadcast_event(
                host,
                topic_c.as_ptr(),
                kind_c.as_ptr(),
                0,
                payload.as_ptr(),
                payload.len(),
                &mut seq,
            ),
            MdStatus::MdOk
        );
        assert!(seq >= 1);
        let events = sub_thread.join().unwrap();
        assert_eq!(events.len(), 1);
        assert_eq!(events[0].kind, "display.brightness_changed");
        assert!(!events[0].structural);
        assert_eq!(events[0].payload["brightness"], 90);

        // Phase 2 additive C ABI: `md_control_ui_status_json` & `md_control_send_ui_directive`
        let mut ui_st_slice = MdByteSlice::default();
        assert_eq!(
            md_control_ui_status_json(host, &mut ui_st_slice),
            MdStatus::MdOk
        );
        let ui_st: Value = serde_json::from_str(&slice_to_string_and_free(ui_st_slice)).unwrap();
        assert_eq!(ui_st["connected"], false);

        // No GUI connected -> MdErrNotInitialized with -32006 GUI_NOT_CONNECTED JSON
        let open_act = CString::new("ui.open").unwrap();
        let open_params = br#"{"surface":"center"}"#;
        let mut dir_err_slice = MdByteSlice::default();
        assert_eq!(
            md_control_send_ui_directive(
                host,
                open_act.as_ptr(),
                open_params.as_ptr(),
                open_params.len(),
                &mut dir_err_slice,
            ),
            MdStatus::MdErrNotInitialized
        );
        let dir_err: Value =
            serde_json::from_str(&slice_to_string_and_free(dir_err_slice)).unwrap();
        assert_eq!(dir_err["code"], -32006);
        assert_eq!(dir_err["data"]["code"], "GUI_NOT_CONNECTED");

        // Connect a GUI client session, report window state, verify ui_status & directive delivery!
        let gui = ControlSession::connect(&ctrl_ep, Duration::from_secs(3)).unwrap();
        gui.hello("gui", "2.0.0-ffi", None).unwrap();
        gui.report_ui_state(&["panel".into()], Some("displays"))
            .unwrap();

        let mut ui_st2_slice = MdByteSlice::default();
        assert_eq!(
            md_control_ui_status_json(host, &mut ui_st2_slice),
            MdStatus::MdOk
        );
        let ui_st2: Value =
            serde_json::from_str(&slice_to_string_and_free(ui_st2_slice)).unwrap();
        assert_eq!(ui_st2["connected"], true);
        assert_eq!(ui_st2["active_page"], "displays");
        assert_eq!(ui_st2["open_windows"][0], "panel");
        assert_eq!(ui_st2["clients"][0]["client_version"], "2.0.0-ffi");

        let mut dir_ok_slice = MdByteSlice::default();
        assert_eq!(
            md_control_send_ui_directive(
                host,
                open_act.as_ptr(),
                open_params.as_ptr(),
                open_params.len(),
                &mut dir_ok_slice,
            ),
            MdStatus::MdOk
        );
        let dir_ok: Value = serde_json::from_str(&slice_to_string_and_free(dir_ok_slice)).unwrap();
        assert_eq!(dir_ok["delivered"], true);
        assert_eq!(dir_ok["surface"], "center");

        let push = gui.recv_push_timeout(Duration::from_secs(2)).unwrap();
        match push {
            ServerPush::UiDirective(d) => {
                assert_eq!(d.action, "ui.open");
                assert_eq!(d.surface.as_deref(), Some("center"));
            }
            other => panic!("expected UiDirective, got {other:?}"),
        }
        gui.close();

        // Idempotent stop and destroy
        assert_eq!(md_control_stop_ipc(host), MdStatus::MdOk);
        assert_eq!(md_control_stop_ipc(host), MdStatus::MdOk);
        md_control_destroy(host);
        md_control_destroy(core::ptr::null_mut());
    }
}
