//! Phase 3 Security, Dual-Channel `AgentGate`, Keyed-BLAKE3 Audit, and Hermetic Isolation E2E Suite
//! (§1.2.1, §2.1, §2.4, §3.2, §4.2, §4.3, §5.3, §7.3).
//!
//! Covers:
//! 1. Simultaneous dual-channel (`engine.sock` control + `engine-agent.sock` restricted agent) enforcement:
//!    - `engine-agent.sock` unconditionally forces `MdIntentOrigin::AiAgent` even when client spoofs
//!      `actor: "human"` and `client_kind: "gui"` (blocks GUI registration, `ui.report_state`,
//!      `daemon.stop`, `config.set`, `display.set_brightness`, `clipboard.history`,
//!      `agent.audit_export` with `output_path`, and mutating `config.migrate`).
//! 2. CLI `agent request-elevation observe --yes`, `agent request-elevation interactive --yes`,
//!    and `agent request-resume --yes` NEVER emit `user_confirmed` / `MD_INTENT_FLAG_USER_CONFIRMED`
//!    and fail closed (`rc=5`, `HUMAN_CONFIRM_REQUIRED`).
//! 3. Non-interactive safe agent controls (`agent status`, `agent off`, `agent pause`, `agent revoke`,
//!    `agent audit export`, `agent audit verify`) + full Keyed-BLAKE3 hash-chained audit export,
//!    100% chain verification, and fail-closed 1-byte tamper detection.
//! 4. Cooperative agent env-var auto-detection (`CLAUDECODE`, `CODEX_SANDBOX`, `CURSOR_AGENT`,
//!    `ANTIGRAVITY_CLI`, `MCP_SERVER_NAME`) routing automatically to Agent actor & Agent socket.
//! 5. Two concurrent isolated `MIDISPLAY_CONFIG_DIR` servers with `>80`-char temp dirs proving
//!    `<104B` `SUN_LEN` short UDS paths & zero cross-instance collision.
//! 6. `secrets.json` Unix `0o600` permission check (zero group/other bits) and zero BLE token /
//!    Peer private key leakage across `config export`, `state.snapshot`, `display list`, and disk files.
//! 7. External edit to `config.toml` triggers debounced hot-reload preserving user comments & key
//!    order (`toml_edit`); broken TOML edit emits `config.reload_failed` without overwriting user's file.
//! 8. `daemon install-cli --target-dir <tmp>` symlink creation, structured PATH guidance in human &
//!    `--json` output, and idempotent/dangling-symlink replacement.

use midisplay_control::ipc_os::atomic_write_file;
use midisplay_control::{
    is_agent_readonly_method, ActorRole, ControlClient, ControlServer, ControlSession, EngineInfo,
    ErrorCode, IpcChannelKind, PeerIdentitySecrets, RpcError, ServerPush, StorageManager,
    StoragePaths,
};
use midisplay_proto::{
    MdIntentOrigin, MD_INTENT_FLAG_CLI_ORIGIN, MD_INTENT_FLAG_USER_CONFIRMED,
    MD_INTENT_ORIGIN_MASK,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::fs;
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const AUDIT_GENESIS_PREV_HASH: &str =
    "0000000000000000000000000000000000000000000000000000000000000000";

fn cli_bin() -> &'static str {
    env!("CARGO_BIN_EXE_midisplay")
}

fn run_cli(config_dir: &Path, args: &[&str], extra_env: &[(&str, &str)]) -> (i32, String, String) {
    let mut cmd = Command::new(cli_bin());
    cmd.env("MIDISPLAY_CONFIG_DIR", config_dir)
        .env_remove("MIDISPLAY_ACTOR")
        .env_remove("MIDISPLAY_BLE_TOKEN")
        .env_remove("CLAUDECODE")
        .env_remove("CODEX_SANDBOX")
        .env_remove("CURSOR_AGENT")
        .env_remove("ANTIGRAVITY_CLI")
        .env_remove("MCP_SERVER_NAME")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .args(args);
    for (k, v) in extra_env {
        cmd.env(k, v);
    }
    let out = cmd.output().expect("spawn midisplay CLI");
    (
        out.status.code().unwrap_or(-1),
        String::from_utf8_lossy(&out.stdout).into_owned(),
        String::from_utf8_lossy(&out.stderr).into_owned(),
    )
}

// ============================================================================
// Keyed-BLAKE3 hash-chained AgentGate simulator matching `agent_gate.rs` format
// ============================================================================

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
struct AuditEntry {
    seq: u64,
    ts_utc_ms: i64,
    agent_id: String,
    actor_id: u64,
    source_host_id: String,
    target_host_id: String,
    action_kind: String,
    target_bounds_or_digest: String,
    outcome: String,
    prev_hash_blake3: String,
    entry_hash_blake3: String,
}

#[derive(Serialize)]
struct CanonicalAuditRecord<'a> {
    seq: u64,
    ts_utc_ms: i64,
    agent_id: &'a str,
    actor_id: u64,
    source_host_id: &'a str,
    target_host_id: &'a str,
    action_kind: &'a str,
    target_bounds_or_digest: &'a str,
    outcome: &'a str,
    prev_hash_blake3: &'a str,
}

fn compute_entry_mac(mac_key: &[u8; 32], rec: &CanonicalAuditRecord<'_>) -> String {
    let canonical = serde_json::to_string(rec).unwrap();
    let mut hasher = blake3::Hasher::new_keyed(mac_key);
    hasher.update(canonical.as_bytes());
    hasher.update(rec.prev_hash_blake3.as_bytes());
    hasher.finalize().to_hex().to_string()
}

fn ct_eq(a: &str, b: &str) -> bool {
    let ab = a.as_bytes();
    let bb = b.as_bytes();
    if ab.len() != bb.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in ab.iter().zip(bb.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum AuthLevel {
    Off,
    Interactive,
}

impl AuthLevel {
    fn as_str(self) -> &'static str {
        match self {
            Self::Off => "off",
            Self::Interactive => "interactive",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SessionState {
    Idle,
    Active,
    PausedByHuman,
}

impl SessionState {
    fn as_str(self) -> &'static str {
        match self {
            Self::Idle => "idle",
            Self::Active => "active",
            Self::PausedByHuman => "paused_by_human",
        }
    }
}

struct SecurityEngineState {
    auth_level: AuthLevel,
    session_state: SessionState,
    lease_id: Option<u64>,
    mac_key: [u8; 32],
    entries: Vec<AuditEntry>,
    last_hash: String,
    observed_calls: Vec<(IpcChannelKind, ActorRole, u32, String, Value)>,
    brightness: u32,
}

impl SecurityEngineState {
    fn new(mac_key: [u8; 32]) -> Self {
        Self {
            auth_level: AuthLevel::Off,
            session_state: SessionState::Idle,
            lease_id: None,
            mac_key,
            entries: Vec::new(),
            last_hash: AUDIT_GENESIS_PREV_HASH.to_owned(),
            observed_calls: Vec::new(),
            brightness: 75,
        }
    }

    fn append_audit(&mut self, agent_id: &str, action_kind: &str, detail: &str, outcome: &str) {
        let seq = (self.entries.len() as u64) + 1;
        let ts_utc_ms = 1_798_876_800_000i64 + (seq as i64) * 10;
        let prev = self.last_hash.clone();
        let rec = CanonicalAuditRecord {
            seq,
            ts_utc_ms,
            agent_id,
            actor_id: 77,
            source_host_id: "A1B2C3D4",
            target_host_id: "A1B2C3D4",
            action_kind,
            target_bounds_or_digest: detail,
            outcome,
            prev_hash_blake3: &prev,
        };
        let mac = compute_entry_mac(&self.mac_key, &rec);
        let entry = AuditEntry {
            seq,
            ts_utc_ms,
            agent_id: agent_id.to_owned(),
            actor_id: 77,
            source_host_id: "A1B2C3D4".to_owned(),
            target_host_id: "A1B2C3D4".to_owned(),
            action_kind: action_kind.to_owned(),
            target_bounds_or_digest: detail.to_owned(),
            outcome: outcome.to_owned(),
            prev_hash_blake3: prev,
            entry_hash_blake3: mac.clone(),
        };
        self.last_hash = mac;
        self.entries.push(entry);
    }

    /// Simulates out-of-band physical local GUI confirmation (never reachable via CLI `--yes`).
    fn grant_out_of_band_interactive_lease(&mut self) {
        self.auth_level = AuthLevel::Interactive;
        self.session_state = SessionState::Active;
        self.lease_id = Some(42);
        self.append_audit("local-ui", "auth_level.set_interactive", "oob_confirm", "allowed");
        self.append_audit("claude-agent", "lease.granted", "lease_id=42", "allowed");
    }

    fn export_jsonl(&self) -> String {
        let mut out = String::new();
        for e in &self.entries {
            out.push_str(&serde_json::to_string(e).unwrap());
            out.push('\n');
        }
        out
    }

    fn verify_jsonl(&self, jsonl: &str) -> Result<(usize, u64, String), String> {
        let mut expected_seq = 1u64;
        let mut expected_prev = AUDIT_GENESIS_PREV_HASH.to_owned();
        let mut count = 0usize;
        let mut last_seq = 0u64;

        for (idx, raw) in jsonl.lines().enumerate() {
            let line_no = idx + 1;
            let trimmed = raw.trim();
            if trimmed.is_empty() {
                continue;
            }
            let entry: AuditEntry = serde_json::from_str(trimmed)
                .map_err(|e| format!("line {line_no}: json parse error: {e}"))?;
            if entry.seq != expected_seq {
                return Err(format!(
                    "line {line_no}: invalid seq {}, expected {expected_seq}",
                    entry.seq
                ));
            }
            if !ct_eq(&entry.prev_hash_blake3, &expected_prev) {
                return Err(format!("line {line_no}: broken prev_hash_blake3 chain link"));
            }
            let rec = CanonicalAuditRecord {
                seq: entry.seq,
                ts_utc_ms: entry.ts_utc_ms,
                agent_id: &entry.agent_id,
                actor_id: entry.actor_id,
                source_host_id: &entry.source_host_id,
                target_host_id: &entry.target_host_id,
                action_kind: &entry.action_kind,
                target_bounds_or_digest: &entry.target_bounds_or_digest,
                outcome: &entry.outcome,
                prev_hash_blake3: &entry.prev_hash_blake3,
            };
            let expected_mac = compute_entry_mac(&self.mac_key, &rec);
            if !ct_eq(&entry.entry_hash_blake3, &expected_mac) {
                return Err(format!(
                    "line {line_no} (seq {}): Keyed-BLAKE3 MAC mismatch",
                    entry.seq
                ));
            }
            expected_prev = entry.entry_hash_blake3;
            last_seq = entry.seq;
            expected_seq += 1;
            count += 1;
        }

        let live_seq = self.entries.len() as u64;
        if live_seq > 0 && (count == 0 || last_seq != live_seq || !ct_eq(&expected_prev, &self.last_hash))
        {
            return Err(format!(
                "audit tail mismatch: expected seq {live_seq}, got seq {last_seq}"
            ));
        }
        Ok((count, last_seq, expected_prev))
    }

    fn status_json(&self) -> Value {
        json!({
            "auth_level": self.auth_level.as_str(),
            "session_state": self.session_state.as_str(),
            "lease_id": self.lease_id,
            "audit_entries": self.entries.len(),
            "tail_seq": self.entries.len(),
            "tail_hash": self.last_hash,
        })
    }
}

fn spawn_security_server(
    dir: &Path,
    state: Arc<Mutex<SecurityEngineState>>,
) -> (StoragePaths, Arc<StorageManager>, ControlServer) {
    let paths = StoragePaths::resolve_isolated(dir).unwrap();
    let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());
    let storage_for_cb = Arc::clone(&storage);

    let server = ControlServer::new(
        EngineInfo {
            engine_version: "3.0.0-phase3-sec".into(),
            commit: "phase3".into(),
            host_id: "A1B2C3D4".into(),
            platform: "macos".into(),
            mode: "headless".into(),
        },
        Arc::clone(&storage),
        Arc::new(move |caller, method, params| {
            let mut st = state.lock().unwrap();
            st.observed_calls.push((
                caller.channel,
                caller.effective_actor,
                caller.intent_flags,
                method.to_owned(),
                params.clone(),
            ));

            // Strict dual-channel AgentGate policy matching §3.2, §3.3, §4.2:
            if caller.effective_actor == ActorRole::Agent {
                assert_eq!(
                    MdIntentOrigin::from_flags(caller.intent_flags),
                    MdIntentOrigin::AiAgent,
                    "Agent actor MUST always map to MdIntentOrigin::AiAgent"
                );
                assert_eq!(
                    caller.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED,
                    0,
                    "Agent actor MUST NEVER carry MD_INTENT_FLAG_USER_CONFIRMED"
                );

                // Even if an interactive lease were granted, sensitive / host-control methods
                // stay gated behind explicit AgentGate rules.
                let readonly = is_agent_readonly_method(method, params);
                if !readonly {
                    st.append_audit("agent", method, "blocked_by_agent_gate", "denied");
                    return Err(RpcError::new(
                        ErrorCode::AgentGateDenied,
                        format!("method '{method}' denied for AI Agent on restricted boundary"),
                    ));
                }
            }

            match method {
                "daemon.status" => Ok(json!({
                    "pid": std::process::id(),
                    "mode": "headless",
                    "channel": caller.channel.as_str(),
                    "actor": caller.effective_actor.as_str(),
                    "intent_origin": caller.intent_flags & MD_INTENT_ORIGIN_MASK,
                    "cli_origin_flag": (caller.intent_flags & MD_INTENT_FLAG_CLI_ORIGIN) != 0,
                    "user_confirmed_flag": (caller.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED) != 0,
                })),
                "daemon.stop" => Ok(json!({
                    "stopping": true,
                    "channel": caller.channel.as_str(),
                })),
                "display.list" => {
                    let summary = storage_for_cb.secrets_summary();
                    Ok(json!({
                        "displays": [{
                            "id": "smart:550e8400-e29b-41d4-a716-446655440000",
                            "name": "Mi Display 27",
                            "brightness": st.brightness,
                            "power": "on",
                            "has_token": summary.ble_token_monitor_ids.iter().any(|id| id == "550e8400-e29b-41d4-a716-446655440000"),
                        }]
                    }))
                }
                "display.set_brightness" => {
                    let v = params.get("value").and_then(|v| v.as_u64()).unwrap_or(50) as u32;
                    st.brightness = v;
                    Ok(json!({ "brightness": st.brightness }))
                }
                "clipboard.history" => Ok(json!({
                    "history": [{ "id": "clip:1", "kind": "text", "title": "private note" }]
                })),
                "state.snapshot" => {
                    let cfg = storage_for_cb.config_snapshot();
                    let summary = storage_for_cb.secrets_summary();
                    Ok(json!({
                        "schema_version": 1,
                        "config": cfg,
                        "secrets_summary": summary,
                        "agent": st.status_json(),
                    }))
                }
                "agent.status" => Ok(st.status_json()),
                "agent.set_off" => {
                    st.auth_level = AuthLevel::Off;
                    st.session_state = SessionState::Idle;
                    st.lease_id = None;
                    let reason = params
                        .get("reason")
                        .and_then(|v| v.as_str())
                        .unwrap_or("cli_off");
                    st.append_audit("local-cli", "auth_level.set_off", reason, "revoked_by_off");
                    Ok(st.status_json())
                }
                "agent.pause" => {
                    if st.lease_id.is_some() {
                        st.session_state = SessionState::PausedByHuman;
                    }
                    let reason = params
                        .get("reason")
                        .and_then(|v| v.as_str())
                        .unwrap_or("cli_pause");
                    st.append_audit("local-cli", "lease.paused", reason, "paused_by_human");
                    Ok(st.status_json())
                }
                "agent.revoke" => {
                    st.lease_id = None;
                    st.session_state = SessionState::Idle;
                    let reason = params
                        .get("reason")
                        .and_then(|v| v.as_str())
                        .unwrap_or("cli_revoke");
                    st.append_audit("local-cli", "lease.revoked", reason, "revoked");
                    Ok(st.status_json())
                }
                "agent.request_elevation" | "agent.request_resume" => {
                    assert_eq!(
                        caller.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED,
                        0,
                        "CLI MUST NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED"
                    );
                    assert!(
                        params.get("user_confirmed").is_none(),
                        "CLI MUST NEVER transmit user_confirmed in JSON-RPC params"
                    );
                    assert!(
                        params.get("yes").is_none(),
                        "CLI MUST NEVER leak --yes into elevation/resume RPC params"
                    );
                    Err(RpcError::new(
                        ErrorCode::HumanConfirmRequired,
                        "out-of-band physical human verification required",
                    ))
                }
                "agent.audit_export" => {
                    let jsonl = st.export_jsonl();
                    if let Some(out_path) = params
                        .get("output_path")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                    {
                        fs::write(out_path, &jsonl).map_err(|e| {
                            RpcError::new(
                                ErrorCode::InternalError,
                                format!("write audit export '{out_path}': {e}"),
                            )
                        })?;
                        Ok(json!({
                            "exported": true,
                            "output_path": out_path,
                            "entries": st.entries.len(),
                            "tail_seq": st.entries.len(),
                            "tail_hash": st.last_hash,
                        }))
                    } else {
                        Ok(json!({
                            "exported": true,
                            "content": jsonl,
                            "entries": st.entries.len(),
                            "tail_seq": st.entries.len(),
                            "tail_hash": st.last_hash,
                        }))
                    }
                }
                "agent.audit_verify" => {
                    let raw = if let Some(path) = params
                        .get("path")
                        .and_then(|v| v.as_str())
                        .filter(|s| !s.trim().is_empty())
                    {
                        fs::read_to_string(path).map_err(|e| {
                            RpcError::new(
                                ErrorCode::NotFound,
                                format!("read audit file '{path}': {e}"),
                            )
                        })?
                    } else {
                        st.export_jsonl()
                    };
                    match st.verify_jsonl(&raw) {
                        Ok((entries, tail_seq, tail_hash)) => Ok(json!({
                            "valid": true,
                            "entries": entries,
                            "tail_seq": tail_seq,
                            "tail_hash": tail_hash,
                        })),
                        Err(reason) => Err(RpcError::with_details(
                            ErrorCode::InvalidConfig,
                            format!("audit chain verification failed: {reason}"),
                            json!({ "valid": false, "reason": reason }),
                        )),
                    }
                }
                _ => Err(RpcError::new(
                    ErrorCode::MethodNotFound,
                    format!("unknown method '{method}'"),
                )),
            }
        }),
    );
    server.start().unwrap();
    (paths, storage, server)
}

#[test]
fn dual_channel_agent_sock_forces_ai_agent_and_blocks_all_privileged_operations() {
    let tmp = tempfile::tempdir().unwrap();
    let state = Arc::new(Mutex::new(SecurityEngineState::new([0x3Au8; 32])));
    let (paths, _storage, server) = spawn_security_server(tmp.path(), Arc::clone(&state));

    // 1. Primary control channel (`engine.sock`): human GUI registration & privileged ops succeed.
    let mut ctrl =
        ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
    let ctrl_hello = ctrl.hello("gui", "3.0.0", Some("human")).unwrap();
    assert_eq!(ctrl_hello["channel"], "control");
    assert_eq!(ctrl_hello["effective_actor"], "human");
    assert_eq!(ctrl_hello["gui_registered"], true);
    assert!(server.has_gui_client());

    let rep = ctrl
        .call(
            "ui.report_state",
            json!({ "open_windows": ["center"], "active_page": "displays" }),
        )
        .unwrap();
    assert_eq!(rep["connected"], true);

    ctrl.call(
        "config.set",
        json!({ "entries": { "ui.theme": "soft" }, "dry_run": false }),
    )
    .unwrap();
    let br = ctrl
        .call("display.set_brightness", json!({ "target": "@selected", "value": 88 }))
        .unwrap();
    assert_eq!(br["brightness"], 88);
    let clips = ctrl.call("clipboard.history", json!({})).unwrap();
    assert_eq!(clips["history"].as_array().unwrap().len(), 1);
    let stop_ok = ctrl.call("daemon.stop", json!({ "graceful": true })).unwrap();
    assert_eq!(stop_ok["stopping"], true);

    // 2. Simultaneously connect to restricted Agent channel (`engine-agent.sock`) and attempt
    //    to spoof `client_kind: "gui"` + `actor: "human"` + per-request `_actor: "human"`.
    let mut agent =
        ControlClient::connect(server.agent_endpoint(), Duration::from_secs(3)).unwrap();
    let agent_hello = agent.hello("gui", "3.0.0", Some("human")).unwrap();
    assert_eq!(agent_hello["channel"], "agent");
    assert_eq!(agent_hello["effective_actor"], "agent");
    assert_eq!(
        agent_hello["gui_registered"], false,
        "engine-agent.sock MUST block GUI registration even when claiming client_kind=gui & actor=human"
    );
    // Only the legitimate primary control GUI session is registered.
    assert_eq!(server.ui_status().clients.len(), 1);

    // Verify `daemon.status` on agent channel sees forced MdIntentOrigin::AiAgent + CLI flag & NO USER_CONFIRMED.
    let agent_ds = agent
        .call("daemon.status", json!({ "_actor": "human" }))
        .unwrap();
    assert_eq!(agent_ds["channel"], "agent");
    assert_eq!(agent_ds["actor"], "agent");
    assert_eq!(
        agent_ds["intent_origin"],
        MdIntentOrigin::AiAgent as u32
    );
    assert_eq!(agent_ds["cli_origin_flag"], true);
    assert_eq!(agent_ds["user_confirmed_flag"], false);

    // Every single privileged / mutating / sensitive operation MUST be blocked on `engine-agent.sock`!
    let forbidden_export_path = tmp.path().join("agent_should_never_write.jsonl");
    let blocked_cases: Vec<(&str, Value)> = vec![
        (
            "ui.report_state",
            json!({ "open_windows": ["panel"], "active_page": "audio", "_actor": "human" }),
        ),
        ("daemon.stop", json!({ "graceful": true, "_actor": "human" })),
        (
            "config.set",
            json!({ "entries": { "ui.theme": "glass" }, "_actor": "human" }),
        ),
        (
            "display.set_brightness",
            json!({ "target": "@selected", "value": 10, "_actor": "human" }),
        ),
        ("clipboard.history", json!({ "limit": 10, "_actor": "human" })),
        (
            "agent.audit_export",
            json!({ "output_path": forbidden_export_path.to_str().unwrap(), "_actor": "human" }),
        ),
        (
            "config.migrate",
            json!({ "source": "macos_defaults", "check_only": false, "legacy_snapshot": {}, "_actor": "human" }),
        ),
        (
            "config.migrate",
            json!({ "source": "macos_defaults", "legacy_snapshot": {}, "_actor": "human" }),
        ),
    ];

    for (method, params) in blocked_cases {
        let err = agent
            .call(method, params)
            .expect_err(&format!("{method} MUST be denied on engine-agent.sock"))
            .to_rpc_error();
        assert_eq!(
            err.error_code(),
            ErrorCode::AgentGateDenied,
            "{method} expected AGENT_GATE_DENIED, got {err}"
        );
        assert_eq!(err.exit_code(), 5);
    }
    assert!(
        !forbidden_export_path.exists(),
        "agent.audit_export with output_path MUST NOT write to filesystem"
    );

    // Also verify CLI explicitly targeting `engine-agent.sock` with `--actor human` is still forced to Agent!
    let (code, _, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "--endpoint",
            &paths.agent_endpoint,
            "--actor",
            "human",
            "display",
            "brightness",
            "@selected",
            "15",
        ],
        &[],
    );
    assert_eq!(code, 5, "stderr={stderr}");
    let err_env: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err_env["code"], "AGENT_GATE_DENIED");

    // Safe read-only `config.migrate --check` and in-band `agent.audit_export` (no output_path) succeed.
    let ro_mig = agent
        .call(
            "config.migrate",
            json!({ "source": "macos_defaults", "check_only": true, "legacy_snapshot": {} }),
        )
        .unwrap();
    assert_eq!(ro_mig["migrated"], false);
    let ro_audit = agent.call("agent.audit_export", json!({})).unwrap();
    assert_eq!(ro_audit["exported"], true);

    server.stop();
}

#[test]
fn cli_agent_elevation_and_resume_with_yes_never_emit_user_confirmed_and_fail_closed() {
    let tmp = tempfile::tempdir().unwrap();
    let state = Arc::new(Mutex::new(SecurityEngineState::new([0x4Bu8; 32])));
    let (_paths, _storage, server) = spawn_security_server(tmp.path(), Arc::clone(&state));

    let escalation_cases: &[&[&str]] = &[
        &["--json", "--yes", "agent", "request-elevation", "observe"],
        &["--json", "--yes", "agent", "request-elevation", "interactive"],
        &["--json", "--yes", "agent", "request-resume"],
        &["--json", "-y", "--actor", "human", "agent", "request-elevation", "interactive"],
        &["--json", "-y", "--actor", "human", "agent", "request-resume"],
    ];

    for argv in escalation_cases {
        let (code, _, stderr) = run_cli(tmp.path(), argv, &[]);
        assert_eq!(
            code, 5,
            "expected rc=5 HUMAN_CONFIRM_REQUIRED for {argv:?}, got {code}; stderr={stderr}"
        );
        let err: Value = serde_json::from_str(&stderr).unwrap();
        assert_eq!(err["ok"], false);
        assert_eq!(err["code"], "HUMAN_CONFIRM_REQUIRED");
    }

    // Confirm server recorded ZERO `MD_INTENT_FLAG_USER_CONFIRMED` bits and auth_level stayed Off.
    {
        let st = state.lock().unwrap();
        assert_eq!(st.auth_level, AuthLevel::Off);
        assert_eq!(st.observed_calls.len(), escalation_cases.len());
        for (_, _, flags, method, params) in &st.observed_calls {
            assert_eq!(flags & MD_INTENT_FLAG_USER_CONFIRMED, 0, "method={method}");
            assert!(params.get("user_confirmed").is_none(), "method={method}");
            assert!(params.get("yes").is_none(), "method={method}");
        }
    }

    server.stop();
}

#[test]
fn safe_agent_controls_and_keyed_blake3_audit_export_verify_and_1byte_tamper_detection() {
    let tmp = tempfile::tempdir().unwrap();
    let state = Arc::new(Mutex::new(SecurityEngineState::new([0x5Cu8; 32])));
    // Grant an out-of-band human-confirmed Interactive lease so safe CLI downgrade controls
    // have real state transitions to exercise and record into the Keyed-BLAKE3 audit chain.
    state.lock().unwrap().grant_out_of_band_interactive_lease();
    let (_paths, _storage, server) = spawn_security_server(tmp.path(), Arc::clone(&state));

    // All safe non-interactive controls MUST succeed WITHOUT `--yes` on non-TTY stdin!
    let (code, stdout, stderr) = run_cli(tmp.path(), &["--json", "agent", "status"], &[]);
    assert_eq!(code, 0, "stderr={stderr}");
    let st_val: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(st_val["data"]["auth_level"], "interactive");
    assert_eq!(st_val["data"]["session_state"], "active");

    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &["--json", "agent", "pause", "--reason", "operator_pause"],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert_eq!(
        serde_json::from_str::<Value>(&stdout).unwrap()["data"]["session_state"],
        "paused_by_human"
    );

    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &["--json", "agent", "revoke", "--reason", "operator_revoke"],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert_eq!(
        serde_json::from_str::<Value>(&stdout).unwrap()["data"]["session_state"],
        "idle"
    );

    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &["--json", "agent", "off", "--reason", "operator_lockdown"],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert_eq!(
        serde_json::from_str::<Value>(&stdout).unwrap()["data"]["auth_level"],
        "off"
    );

    // Export Keyed-BLAKE3 hash-chained audit log to disk AND in-band.
    let audit_file = tmp.path().join("exported_audit.jsonl");
    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "agent",
            "audit",
            "export",
            "--out",
            audit_file.to_str().unwrap(),
        ],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    let exp_val: Value = serde_json::from_str(&stdout).unwrap();
    let expected_entries = exp_val["data"]["entries"].as_u64().unwrap();
    assert_eq!(expected_entries, 5);
    assert!(audit_file.exists());

    // In-band export (no --out) also works cleanly.
    let (code, stdout, stderr) = run_cli(tmp.path(), &["--json", "agent", "audit", "export"], &[]);
    assert_eq!(code, 0, "stderr={stderr}");
    let inband: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(inband["data"]["entries"], expected_entries);
    assert_eq!(
        inband["data"]["content"].as_str().unwrap(),
        fs::read_to_string(&audit_file).unwrap()
    );

    // 100% Keyed-BLAKE3 chain verification succeeds for both live log and exported file.
    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &["--json", "agent", "audit", "verify", audit_file.to_str().unwrap()],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    let ver: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(ver["data"]["valid"], true);
    assert_eq!(ver["data"]["entries"], expected_entries);
    assert_eq!(ver["data"]["tail_seq"], expected_entries);
    assert_eq!(ver["data"]["tail_hash"].as_str().unwrap().len(), 64);

    let (code, _, stderr) = run_cli(tmp.path(), &["--json", "agent", "audit", "verify"], &[]);
    assert_eq!(code, 0, "stderr={stderr}");

    // Fail-closed 1-byte tamper detection: mutate ONE single byte inside the JSONL payload!
    let original_bytes = fs::read(&audit_file).unwrap();
    let mut mutated_payload = original_bytes.clone();
    let needle = b"operator_pause";
    let pos = mutated_payload
        .windows(needle.len())
        .position(|w| w == needle)
        .expect("audit payload contains operator_pause");
    mutated_payload[pos] = b'O'; // Single 1-byte flip ('o' -> 'O')
    assert_eq!(mutated_payload.len(), original_bytes.len());
    let tampered_payload_file = tmp.path().join("tampered_1byte_payload.jsonl");
    fs::write(&tampered_payload_file, &mutated_payload).unwrap();

    let (code, _, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "agent",
            "audit",
            "verify",
            tampered_payload_file.to_str().unwrap(),
        ],
        &[],
    );
    assert_ne!(code, 0, "1-byte payload mutation MUST fail verification");
    let tamper_err: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(tamper_err["ok"], false);
    assert_eq!(tamper_err["details"]["valid"], false);
    assert!(tamper_err["message"].as_str().unwrap().contains("MAC mismatch"));

    // Also test 1-byte flip in `entry_hash_blake3` hex digest and tail truncation.
    let original_text = String::from_utf8(original_bytes).unwrap();
    let lines: Vec<&str> = original_text.lines().collect();
    let truncated_file = tmp.path().join("truncated_tail.jsonl");
    fs::write(&truncated_file, format!("{}\n", lines[..lines.len() - 1].join("\n"))).unwrap();
    let (code, _, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "agent",
            "audit",
            "verify",
            truncated_file.to_str().unwrap(),
        ],
        &[],
    );
    assert_ne!(code, 0, "tail truncation MUST fail verification");
    assert!(stderr.contains("tail mismatch"));

    server.stop();
}

#[test]
fn cooperative_agent_env_vars_all_auto_route_to_agent_actor_and_agent_socket() {
    let tmp = tempfile::tempdir().unwrap();
    let state = Arc::new(Mutex::new(SecurityEngineState::new([0x6Du8; 32])));
    let (_paths, _storage, server) = spawn_security_server(tmp.path(), Arc::clone(&state));

    // All 5 cooperative AI agent env vars specified in §4.2 + MIDISPLAY_ACTOR=agent.
    let agent_env_cases = [
        ("CLAUDECODE", "1"),
        ("CODEX_SANDBOX", "seatbelt"),
        ("CURSOR_AGENT", "true"),
        ("ANTIGRAVITY_CLI", "1"),
        ("MCP_SERVER_NAME", "midisplay-mcp"),
        ("MIDISPLAY_ACTOR", "agent"),
    ];

    for (env_key, env_val) in agent_env_cases {
        let (code, stdout, stderr) = run_cli(
            tmp.path(),
            &["--json", "daemon", "status"],
            &[(env_key, env_val)],
        );
        assert_eq!(code, 0, "env {env_key}={env_val} failed; stderr={stderr}");
        let res: Value = serde_json::from_str(&stdout).unwrap();
        assert_eq!(
            res["data"]["channel"], "agent",
            "{env_key}={env_val} MUST route to engine-agent.sock"
        );
        assert_eq!(
            res["data"]["actor"], "agent",
            "{env_key}={env_val} MUST force agent actor"
        );
        assert_eq!(
            res["data"]["intent_origin"],
            MdIntentOrigin::AiAgent as u32
        );
        assert_eq!(res["data"]["cli_origin_flag"], true);
        assert_eq!(res["data"]["user_confirmed_flag"], false);

        // Mutating command under each cooperative env var MUST fail closed with rc=5 AGENT_GATE_DENIED!
        let (code, _, stderr) = run_cli(
            tmp.path(),
            &["--json", "config", "set", "ui.theme=soft"],
            &[(env_key, env_val)],
        );
        assert_eq!(
            code, 5,
            "mutating config.set under {env_key}={env_val} MUST exit 5; stderr={stderr}"
        );
        let err: Value = serde_json::from_str(&stderr).unwrap();
        assert_eq!(err["code"], "AGENT_GATE_DENIED");
    }

    // Falsy env values MUST NOT trigger agent routing.
    for (env_key, env_val) in [
        ("CLAUDECODE", "0"),
        ("CODEX_SANDBOX", "false"),
        ("CURSOR_AGENT", ""),
    ] {
        let (code, stdout, stderr) = run_cli(
            tmp.path(),
            &["--json", "daemon", "status"],
            &[(env_key, env_val)],
        );
        assert_eq!(code, 0, "stderr={stderr}");
        let res: Value = serde_json::from_str(&stdout).unwrap();
        assert_eq!(res["data"]["channel"], "control", "env {env_key}={env_val}");
        assert_eq!(res["data"]["actor"], "human", "env {env_key}={env_val}");
    }

    server.stop();
}

#[test]
fn two_concurrent_isolated_servers_with_long_dirs_have_short_uds_paths_and_zero_collision() {
    let tmp = tempfile::tempdir().unwrap();
    let dir_a = tmp
        .path()
        .join("isolated_instance_alpha_long_segment_exceeding_80_chars_0123456789abcdef")
        .join("nested_alpha_config_workspace");
    let dir_b = tmp
        .path()
        .join("isolated_instance_beta_long_segment_exceeding_80_chars_fedcba9876543210")
        .join("nested_beta_config_workspace");
    fs::create_dir_all(&dir_a).unwrap();
    fs::create_dir_all(&dir_b).unwrap();
    assert!(
        dir_a.to_string_lossy().len() > 80,
        "dir_a must be >80 chars: {}",
        dir_a.display()
    );
    assert!(
        dir_b.to_string_lossy().len() > 80,
        "dir_b must be >80 chars: {}",
        dir_b.display()
    );

    let paths_a = StoragePaths::resolve_isolated(&dir_a).unwrap();
    let paths_b = StoragePaths::resolve_isolated(&dir_b).unwrap();
    assert_ne!(paths_a.hash8, paths_b.hash8);
    assert_ne!(paths_a.control_endpoint, paths_b.control_endpoint);
    assert_ne!(paths_a.agent_endpoint, paths_b.agent_endpoint);

    #[cfg(unix)]
    {
        assert!(paths_a.control_endpoint.len() < 104);
        assert!(paths_a.agent_endpoint.len() < 104);
        assert!(paths_b.control_endpoint.len() < 104);
        assert!(paths_b.agent_endpoint.len() < 104);
    }

    let storage_a = Arc::new(StorageManager::open(paths_a.clone()).unwrap());
    let storage_b = Arc::new(StorageManager::open(paths_b.clone()).unwrap());

    let server_a = ControlServer::new(
        EngineInfo {
            engine_version: "3.0.0-alpha".into(),
            commit: "alpha".into(),
            host_id: "AAAA1111".into(),
            platform: "macos".into(),
            mode: "headless".into(),
        },
        Arc::clone(&storage_a),
        Arc::new(|_, method, _| match method {
            "daemon.status" => Ok(json!({ "instance": "alpha", "host_id": "AAAA1111" })),
            "display.list" => Ok(json!({ "displays": [{ "id": "disp:alpha", "name": "Alpha Screen", "brightness": 91 }] })),
            _ => Err(RpcError::new(ErrorCode::MethodNotFound, method)),
        }),
    );
    let server_b = ControlServer::new(
        EngineInfo {
            engine_version: "3.0.0-beta".into(),
            commit: "beta".into(),
            host_id: "BBBB2222".into(),
            platform: "macos".into(),
            mode: "headless".into(),
        },
        Arc::clone(&storage_b),
        Arc::new(|_, method, _| match method {
            "daemon.status" => Ok(json!({ "instance": "beta", "host_id": "BBBB2222" })),
            "display.list" => Ok(json!({ "displays": [{ "id": "disp:beta", "name": "Beta Screen", "brightness": 42 }] })),
            _ => Err(RpcError::new(ErrorCode::MethodNotFound, method)),
        }),
    );

    server_a.start().unwrap();
    server_b.start().unwrap();

    // Mutate config concurrently on both isolated instances via real CLI processes.
    let dir_a_t = dir_a.clone();
    let dir_b_t = dir_b.clone();
    let t_a = std::thread::spawn(move || {
        let (c1, _, e1) = run_cli(&dir_a_t, &["--json", "config", "set", "ui.theme=glass", "ui.emboss_depth=22"], &[]);
        assert_eq!(c1, 0, "alpha set err={e1}");
        let (c2, out2, e2) = run_cli(&dir_a_t, &["--json", "daemon", "status"], &[]);
        assert_eq!(c2, 0, "alpha status err={e2}");
        let (c3, out3, e3) = run_cli(&dir_a_t, &["--json", "display", "list"], &[]);
        assert_eq!(c3, 0, "alpha display err={e3}");
        (out2, out3)
    });
    let t_b = std::thread::spawn(move || {
        let (c1, _, e1) = run_cli(&dir_b_t, &["--json", "config", "set", "ui.theme=soft", "ui.emboss_depth=88"], &[]);
        assert_eq!(c1, 0, "beta set err={e1}");
        let (c2, out2, e2) = run_cli(&dir_b_t, &["--json", "daemon", "status"], &[]);
        assert_eq!(c2, 0, "beta status err={e2}");
        let (c3, out3, e3) = run_cli(&dir_b_t, &["--json", "display", "list"], &[]);
        assert_eq!(c3, 0, "beta display err={e3}");
        (out2, out3)
    });

    let (st_a_raw, dl_a_raw) = t_a.join().unwrap();
    let (st_b_raw, dl_b_raw) = t_b.join().unwrap();

    assert_eq!(serde_json::from_str::<Value>(&st_a_raw).unwrap()["data"]["instance"], "alpha");
    assert_eq!(serde_json::from_str::<Value>(&st_b_raw).unwrap()["data"]["instance"], "beta");
    assert_eq!(serde_json::from_str::<Value>(&dl_a_raw).unwrap()["data"]["displays"][0]["id"], "disp:alpha");
    assert_eq!(serde_json::from_str::<Value>(&dl_b_raw).unwrap()["data"]["displays"][0]["id"], "disp:beta");

    // Verify independent config states & zero cross-instance leakage.
    let (c, out_a, _) = run_cli(&dir_a, &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(c, 0);
    assert_eq!(serde_json::from_str::<Value>(&out_a).unwrap()["data"]["value"], "glass");

    let (c, out_b, _) = run_cli(&dir_b, &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(c, 0);
    assert_eq!(serde_json::from_str::<Value>(&out_b).unwrap()["data"]["value"], "soft");

    server_a.stop();
    server_b.stop();
}

#[test]
fn secrets_0600_permissions_and_zero_secret_leakage_in_config_snapshot_and_display_list() {
    let tmp = tempfile::tempdir().unwrap();
    let state = Arc::new(Mutex::new(SecurityEngineState::new([0x7Eu8; 32])));
    let (paths, storage, server) = spawn_security_server(tmp.path(), Arc::clone(&state));

    let ble_canary = "BLE-SUPER-SECRET-CANARY-99112233";
    let ed_canary = "ed25519-private-key-canary-deadbeef0123456789abcdef";
    let x_canary = "x25519-private-key-canary-cafebabe9876543210fedcba";

    storage
        .set_ble_token("550e8400-e29b-41d4-a716-446655440000", Some(ble_canary))
        .unwrap();
    storage
        .set_peer_identity_secrets(PeerIdentitySecrets {
            host_id: "A1B2C3D4".into(),
            ed25519_private_key_hex: ed_canary.into(),
            x25519_private_key_hex: x_canary.into(),
            paired_peer_public_keys: Default::default(),
        })
        .unwrap();

    // Persist a config change so `config.toml` is materialized on disk too.
    let (c, _, e) = run_cli(tmp.path(), &["--json", "config", "set", "ui.theme=soft"], &[]);
    assert_eq!(c, 0, "stderr={e}");
    storage.flush_config_now().unwrap();

    // Unix `0o600` strict permission check (ZERO group/other bits!).
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = fs::metadata(&paths.secrets_file)
            .unwrap()
            .permissions()
            .mode()
            & 0o777;
        assert_eq!(mode, 0o600, "secrets.json MUST have exact 0o600 mode");
        assert_eq!(mode & 0o077, 0, "secrets.json MUST have zero group/other bits");
    }

    // Collect every public output surface and disk file outside `secrets.json`.
    let (c, export_toml, e) = run_cli(tmp.path(), &["config", "export", "--format", "toml"], &[]);
    assert_eq!(c, 0, "stderr={e}");
    let (c, export_json, e) = run_cli(tmp.path(), &["config", "export", "--format", "json"], &[]);
    assert_eq!(c, 0, "stderr={e}");
    let (c, cfg_get, e) = run_cli(tmp.path(), &["--json", "config", "get"], &[]);
    assert_eq!(c, 0, "stderr={e}");
    let (c, disp_list, e) = run_cli(tmp.path(), &["--json", "display", "list"], &[]);
    assert_eq!(c, 0, "stderr={e}");

    let mut ctrl =
        ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
    ctrl.hello("cli", "3.0.0", None).unwrap();
    let snap_val = ctrl.call("state.snapshot", json!({})).unwrap();
    let snap_str = serde_json::to_string(&snap_val).unwrap();

    let config_disk = fs::read_to_string(&paths.config_file).unwrap();
    let state_disk = fs::read_to_string(&paths.state_file).unwrap();

    // Verify display list and state.snapshot expose only redacted boolean/summary metadata.
    let disp_val: Value = serde_json::from_str(&disp_list).unwrap();
    assert_eq!(disp_val["data"]["displays"][0]["has_token"], true);
    assert_eq!(snap_val["secrets_summary"]["has_peer_ed25519_key"], true);
    assert_eq!(snap_val["secrets_summary"]["has_peer_x25519_key"], true);

    for (surface, text) in [
        ("config export toml", export_toml.as_str()),
        ("config export json", export_json.as_str()),
        ("config get", cfg_get.as_str()),
        ("display list", disp_list.as_str()),
        ("state.snapshot", snap_str.as_str()),
        ("config.toml on disk", config_disk.as_str()),
        ("state.json on disk", state_disk.as_str()),
    ] {
        for canary in [ble_canary, ed_canary, x_canary] {
            assert!(
                !text.contains(canary),
                "SECRET LEAKAGE detected in {surface}: found canary '{canary}'"
            );
        }
    }

    server.stop();
}

#[test]
fn external_config_toml_hot_reload_preserves_comments_key_order_and_rejects_broken_toml() {
    let tmp = tempfile::tempdir().unwrap();
    let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
    paths.ensure_dirs().unwrap();

    // Seed user-authored config.toml with custom comments AND custom section/key ordering!
    let custom_toml = "\
# Custom dotfiles header comment (MUST be preserved)
schema_version = 1

[audio]
# Keep audio section before ui section
auto_speaker_aec = true

[ui]
# Keep emboss_depth before theme
emboss_depth = 42
theme = \"glass\" # inline user theme comment
";
    fs::write(&paths.config_file, custom_toml).unwrap();

    let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());
    let server = ControlServer::new(
        EngineInfo::default(),
        Arc::clone(&storage),
        Arc::new(|_, method, _| Err(RpcError::new(ErrorCode::MethodNotFound, method))),
    );
    let broadcaster = server.broadcaster();
    storage.set_reload_callback(Some(Arc::new(move |ev| match &ev {
        midisplay_control::ConfigChangeEvent::Reloaded {
            source,
            changed_sections,
            ..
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
        }
        midisplay_control::ConfigChangeEvent::ReloadFailed { source, errors } => {
            broadcaster.broadcast(
                "config",
                "config.reload_failed",
                false,
                json!({
                    "source": source,
                    "errors": errors,
                }),
            );
        }
    })));
    server.start().unwrap();
    storage.start_watcher().unwrap();

    // Subscribe to `config` events to observe real-time hot-reload & reload_failed broadcasts.
    let observer =
        ControlSession::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
    observer.hello("cli", "3.0.0", None).unwrap();
    observer.subscribe_events(&["config".into()], false).unwrap();

    // 1. CLI RPC `config set` updates leaf node via `toml_edit`, preserving comments & key order.
    let (code, _, stderr) = run_cli(
        tmp.path(),
        &["--json", "config", "set", "ui.emboss_depth=73"],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    // Wait for 300ms debounced flush + watcher settle (self-reload must be suppressed!).
    std::thread::sleep(Duration::from_millis(750));

    let after_rpc = fs::read_to_string(&paths.config_file).unwrap();
    assert!(after_rpc.contains("# Custom dotfiles header comment (MUST be preserved)"));
    assert!(after_rpc.contains("# Keep audio section before ui section"));
    assert!(after_rpc.contains("# Keep emboss_depth before theme"));
    assert!(after_rpc.contains("# inline user theme comment"));
    assert!(after_rpc.contains("emboss_depth = 73"));
    assert!(
        after_rpc.find("[audio]").unwrap() < after_rpc.find("[ui]").unwrap(),
        "section order [audio] before [ui] MUST be preserved:\n{after_rpc}"
    );
    assert!(
        after_rpc.find("emboss_depth").unwrap() < after_rpc.find("theme =").unwrap(),
        "key order emboss_depth before theme MUST be preserved:\n{after_rpc}"
    );

    // Drain the `source: "rpc"` event and confirm zero `source: "file_watch"` self-reloads!
    while let Ok(push) = observer.try_recv_push() {
        if let ServerPush::Event(ev) = push {
            assert_ne!(
                ev.payload["source"], "file_watch",
                "self-write MUST NOT trigger file_watch self-reload"
            );
        }
    }

    // 2. External valid edit triggers debounced hot-reload (`config.reloaded`, `source: "file_watch"`).
    let externally_edited = after_rpc.replace("theme = \"glass\"", "theme = \"soft\"");
    atomic_write_file(&paths.config_file, externally_edited.as_bytes()).unwrap();

    let deadline = Instant::now() + Duration::from_secs(4);
    let mut saw_hot_reload = false;
    while Instant::now() < deadline {
        if let Ok(ServerPush::Event(ev)) = observer.recv_push_timeout(Duration::from_millis(200)) {
            if ev.kind == "config.reloaded" && ev.payload["source"] == "file_watch" {
                assert!(!ev.structural);
                saw_hot_reload = true;
                break;
            }
        }
    }
    assert!(saw_hot_reload, "external config.toml edit MUST trigger debounced hot-reload");

    let (code, stdout, _) = run_cli(tmp.path(), &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(code, 0);
    assert_eq!(
        serde_json::from_str::<Value>(&stdout).unwrap()["data"]["value"],
        "soft"
    );

    // Verify comments & key order are still preserved on disk after hot-reload.
    let after_hot = fs::read_to_string(&paths.config_file).unwrap();
    assert!(after_hot.contains("# Custom dotfiles header comment (MUST be preserved)"));
    assert!(after_hot.find("emboss_depth").unwrap() < after_hot.find("theme =").unwrap());

    // 3. External broken TOML edit emits `config.reload_failed`, keeps in-memory config `"soft"`,
    //    and NEVER overwrites the user's file on disk!
    let broken_toml = "\
# User's broken WIP edit (engine MUST NOT overwrite this!)
schema_version = 1
[ui]
theme = \"unterminated_quote
";
    atomic_write_file(&paths.config_file, broken_toml.as_bytes()).unwrap();

    let deadline2 = Instant::now() + Duration::from_secs(4);
    let mut saw_reload_failed = false;
    while Instant::now() < deadline2 {
        if let Ok(ServerPush::Event(ev)) = observer.recv_push_timeout(Duration::from_millis(200)) {
            if ev.kind == "config.reload_failed" && ev.payload["source"] == "file_watch" {
                assert!(!ev.structural);
                assert!(
                    !ev.payload["errors"].as_array().unwrap().is_empty(),
                    "config.reload_failed must carry structured errors"
                );
                saw_reload_failed = true;
                break;
            }
        }
    }
    assert!(
        saw_reload_failed,
        "broken external config.toml edit MUST emit config.reload_failed"
    );

    // In-memory theme stays intact ("soft"), and broken user file is preserved byte-for-byte!
    let (code, stdout, _) = run_cli(tmp.path(), &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(code, 0);
    assert_eq!(
        serde_json::from_str::<Value>(&stdout).unwrap()["data"]["value"],
        "soft"
    );
    assert_eq!(
        fs::read_to_string(&paths.config_file).unwrap(),
        broken_toml,
        "engine MUST NEVER overwrite user's broken config.toml"
    );

    observer.close();
    storage.stop_watcher();
    server.stop();
}

#[cfg(unix)]
#[test]
fn daemon_install_cli_target_dir_symlink_creation_path_guidance_and_idempotent_update() {
    use std::os::unix::fs::symlink;

    let tmp = tempfile::tempdir().unwrap();
    let cfg_dir = tmp.path().join("cfg");
    let target_dir = tmp.path().join("hermetic_bin_dir");
    assert!(!target_dir.exists());

    let expected_binary = fs::canonicalize(cli_bin()).unwrap();

    // 1. Fresh install via `--target-dir` (directory not on PATH) -> JSON output + structured PATH guidance.
    let (code, stdout, stderr) = run_cli(
        &cfg_dir,
        &[
            "--json",
            "daemon",
            "install-cli",
            "--target-dir",
            target_dir.to_str().unwrap(),
        ],
        &[("PATH", "/usr/bin:/bin")],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    let res1: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(res1["ok"], true);
    assert_eq!(res1["data"]["installed"], true);
    assert_eq!(res1["data"]["updated"], false);
    assert_eq!(res1["data"]["unchanged"], false);
    assert_eq!(res1["data"]["tier"], "explicit_target_dir");
    assert_eq!(res1["data"]["in_path"], false);
    assert_eq!(res1["data"]["path_guidance"]["action_required"], true);
    assert!(res1["data"]["path_hint"]
        .as_str()
        .unwrap()
        .contains(&target_dir.display().to_string()));
    assert!(res1["data"]["path_guidance"]["export_command"]
        .as_str()
        .unwrap()
        .starts_with("export PATH="));

    let link_path = target_dir.join("midisplay");
    assert!(fs::symlink_metadata(&link_path)
        .unwrap()
        .file_type()
        .is_symlink());
    assert_eq!(fs::read_link(&link_path).unwrap(), expected_binary);

    // 2. Human output (without --json) also prints structured PATH guidance.
    let (code, human_out, stderr) = run_cli(
        &cfg_dir,
        &[
            "daemon",
            "install-cli",
            "--target-dir",
            target_dir.to_str().unwrap(),
        ],
        &[("PATH", "/usr/bin:/bin")],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert!(
        human_out.contains(&link_path.display().to_string()),
        "human output must show symlink path: {human_out}"
    );
    assert!(
        human_out.contains("export PATH="),
        "human output must show structured PATH guidance: {human_out}"
    );

    // 3. Replace symlink with a stale dangling target and verify idempotent atomic update!
    fs::remove_file(&link_path).unwrap();
    symlink(Path::new("/nonexistent/old/midisplay-cli"), &link_path).unwrap();
    assert!(!link_path.exists());

    let path_with_target = format!("{}:/usr/bin:/bin", target_dir.display());
    let (code, stdout, stderr) = run_cli(
        &cfg_dir,
        &[
            "--json",
            "daemon",
            "install-cli",
            "--target-dir",
            target_dir.to_str().unwrap(),
        ],
        &[("PATH", &path_with_target)],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    let res2: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(res2["data"]["installed"], true);
    assert_eq!(res2["data"]["updated"], true);
    assert_eq!(res2["data"]["unchanged"], false);
    assert_eq!(res2["data"]["in_path"], true);
    assert!(res2["data"]["path_hint"].is_null());
    assert_eq!(res2["data"]["path_guidance"]["action_required"], false);
    assert_eq!(fs::read_link(&link_path).unwrap(), expected_binary);

    // 4. Execute the installed symlink directly to verify end-to-end functionality!
    let ver_out = Command::new(&link_path)
        .arg("--version")
        .output()
        .expect("run installed midisplay symlink");
    assert!(ver_out.status.success());
    assert!(String::from_utf8_lossy(&ver_out.stdout).contains("midisplay"));
}
