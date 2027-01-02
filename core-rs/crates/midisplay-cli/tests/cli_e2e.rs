//! End-to-end tests for the `midisplay` CLI binary covering:
//! - Isolated `MIDISPLAY_CONFIG_DIR` (including >110B paths proving macOS <104B SUN_LEN safety)
//! - Offline `config` operations under advisory lock & non-TTY non-blocking confirmations
//! - Online `daemon`, `config`, `display`, and `watch` streaming against a live `ControlServer`
//! - Cooperative AI Agent env-var routing (`CLAUDECODE=1`) to the restricted Agent channel
//! - Deterministic exit codes (`0`, `2`, `3`, `4`, `5`, `7`)

use midisplay_control::{
    resolve_target, ControlServer, EngineInfo, ErrorCode, RpcError, SelectorContext,
    StorageManager, StoragePaths, TargetCandidate,
};
use serde_json::{json, Value};
use std::io::{BufRead, BufReader};
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::Arc;
use std::time::Duration;

fn cli_bin() -> &'static str {
    env!("CARGO_BIN_EXE_midisplay")
}

fn run_cli(config_dir: &Path, args: &[&str], extra_env: &[(&str, &str)]) -> (i32, String, String) {
    let mut cmd = Command::new(cli_bin());
    cmd.env("MIDISPLAY_CONFIG_DIR", config_dir)
        // Clear any ambient agent env vars from the test runner so human vs agent tests are deterministic!
        .env_remove("MIDISPLAY_ACTOR")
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

#[test]
fn offline_config_lifecycle_and_non_tty_safety() {
    let tmp = tempfile::tempdir().unwrap();
    // Long nested directory > 110 bytes to prove SUN_LEN safety in real CLI execution.
    let dir = tmp
        .path()
        .join("midisplay_hermetic_cli_test_dir_segment_one_0123456789")
        .join("midisplay_hermetic_cli_test_dir_segment_two_abcdefghij");
    std::fs::create_dir_all(&dir).unwrap();

    // 1. config path --json
    let (code, stdout, _) = run_cli(&dir, &["--json", "config", "path"], &[]);
    assert_eq!(code, 0);
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["ok"], true);
    assert_eq!(env["data"]["isolated"], true);
    #[cfg(unix)]
    assert!(env["data"]["control_endpoint"].as_str().unwrap().len() < 104);

    // 2. --no-autostart daemon status when stopped -> exit 3 ENGINE_NOT_RUNNING
    let (code, _, stderr) = run_cli(&dir, &["--json", "--no-autostart", "daemon", "status"], &[]);
    assert_eq!(code, 3);
    let err_env: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err_env["ok"], false);
    assert_eq!(err_env["code"], "ENGINE_NOT_RUNNING");

    // 2b. Offline read-only / --dry-run / --check operations MUST NOT create config.toml!
    let cfg_file = dir.join("config.toml");
    assert!(!cfg_file.exists());
    let (code, _, _) = run_cli(&dir, &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(code, 0);
    assert!(!cfg_file.exists(), "offline config get must not create config.toml");

    let (code, _, _) = run_cli(
        &dir,
        &["--json", "--dry-run", "config", "set", "ui.theme=soft"],
        &[],
    );
    assert_eq!(code, 0);
    assert!(!cfg_file.exists(), "offline config set --dry-run must not create config.toml");

    let (code, _, _) = run_cli(&dir, &["--json", "config", "migrate", "--check", "--from-legacy"], &[]);
    assert_eq!(code, 0);
    assert!(!cfg_file.exists(), "offline config migrate --check must not create config.toml");

    // 3. Offline config set + get + validate + export
    let (code, stdout, _) = run_cli(
        &dir,
        &["--json", "config", "set", "ui.theme=soft", "ui.emboss_depth", "68"],
        &[],
    );
    assert_eq!(code, 0, "stdout={stdout}");
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["data"]["offline"], true);
    assert_eq!(env["data"]["config"]["ui"]["theme"], "soft");
    assert_eq!(env["data"]["config"]["ui"]["emboss_depth"], 68);

    let (code, stdout, _) = run_cli(&dir, &["--json", "config", "get", "ui.theme"], &[]);
    assert_eq!(code, 0);
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["data"]["value"], "soft");

    let (code, _, _) = run_cli(&dir, &["--json", "config", "validate"], &[]);
    assert_eq!(code, 0);

    // Export using §5.2 syntax `--format toml` and `--format json`
    let (code, toml_out, _) = run_cli(&dir, &["config", "export", "--format", "toml"], &[]);
    assert_eq!(code, 0);
    assert!(toml_out.contains("theme = \"soft\""));

    let (code, json_out, _) = run_cli(&dir, &["config", "export", "--format", "json"], &[]);
    assert_eq!(code, 0);
    let exported: Value = serde_json::from_str(&json_out).unwrap();
    assert_eq!(exported["ui"]["theme"], "soft");

    // 4. Destructive `config import --replace` WITHOUT `--yes` MUST NOT block on non-TTY stdin
    //    and MUST exit with deterministic code 7 (CONFIRMATION_REQUIRED).
    let import_file = tmp.path().join("import.toml");
    std::fs::write(&import_file, "schema_version = 1\n[ui]\ntheme = \"glass\"\n").unwrap();
    let (code, _, stderr) = run_cli(
        &dir,
        &[
            "--json",
            "config",
            "import",
            import_file.to_str().unwrap(),
            "--replace",
        ],
        &[],
    );
    assert_eq!(code, 7);
    let err_env: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err_env["code"], "CONFIRMATION_REQUIRED");

    // With `--yes`, succeeds!
    let (code, _, _) = run_cli(
        &dir,
        &[
            "--json",
            "--yes",
            "config",
            "import",
            import_file.to_str().unwrap(),
            "--replace",
        ],
        &[],
    );
    assert_eq!(code, 0);

    // 5. Invalid TOML file validation exits 2 (INVALID_CONFIG).
    let bad_file = tmp.path().join("bad.toml");
    std::fs::write(&bad_file, "schema_version = 1\n[ui]\ntheme = \"nope\"\n").unwrap();
    let (code, _, stderr) = run_cli(
        &dir,
        &["--json", "config", "validate", bad_file.to_str().unwrap()],
        &[],
    );
    assert_eq!(code, 2);
    let err_env: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err_env["code"], "INVALID_CONFIG");
}

#[test]
fn online_display_config_agent_routing_and_watch_streaming() {
    let tmp = tempfile::tempdir().unwrap();
    let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
    let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());

    let candidates = vec![
        TargetCandidate {
            id: "smart:550e8400-0000-0000-0000-000000000001".into(),
            name: "Mi Display 27".into(),
            alias: Some("Main".into()),
            channel: "ble".into(),
            is_builtin: false,
            is_cursor: true,
            is_selected: true,
        },
        TargetCandidate {
            id: "smart:550e9999-0000-0000-0000-000000000002".into(),
            name: "Mi Display 27".into(),
            alias: Some("Side".into()),
            channel: "ddc".into(),
            is_builtin: false,
            is_cursor: false,
            is_selected: false,
        },
    ];

    let cands_arc = Arc::new(candidates);
    let server = ControlServer::new(
        EngineInfo {
            engine_version: "0.1.0-test".into(),
            commit: "testsha".into(),
            host_id: "A1B2C3D4".into(),
            platform: "macos".into(),
            mode: "headless".into(),
        },
        Arc::clone(&storage),
        Arc::new(move |caller, method, params| match method {
            "daemon.status" => Ok(json!({
                "pid": std::process::id(),
                "mode": "headless",
                "channel": caller.channel.as_str(),
                "actor": caller.effective_actor.as_str(),
            })),
            "display.list" => Ok(json!({
                "displays": [
                    { "id": "smart:550e8400-0000-0000-0000-000000000001", "name": "Mi Display 27", "alias": "Main", "brightness": 80, "power": "on" },
                    { "id": "smart:550e9999-0000-0000-0000-000000000002", "name": "Mi Display 27", "alias": "Side", "brightness": 60, "power": "on" }
                ]
            })),
            "display.get" => {
                let sel = params["target"].as_str().unwrap_or("");
                let resolved = resolve_target(
                    sel,
                    &cands_arc,
                    SelectorContext {
                        allow_all: false,
                        cursor_available: true,
                    },
                )?;
                Ok(json!({ "resolved": resolved }))
            }
            "display.set_brightness" => {
                let sel = params["target"].as_str().unwrap_or("");
                let resolved = resolve_target(
                    sel,
                    &cands_arc,
                    SelectorContext {
                        allow_all: true,
                        cursor_available: true,
                    },
                )?;
                Ok(json!({
                    "resolved": resolved,
                    "value": params.get("value"),
                    "delta": params.get("delta"),
                }))
            }
            "state.snapshot" => Ok(json!({ "displays": 2 })),
            _ => Err(RpcError::new(
                ErrorCode::MethodNotFound,
                format!("unknown {method}"),
            )),
        }),
    );
    server.start().unwrap();

    // 1. daemon status + display list + relative brightness
    let (code, stdout, _) = run_cli(tmp.path(), &["--json", "daemon", "status"], &[]);
    assert_eq!(code, 0);
    let ds: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(ds["data"]["channel"], "control");
    assert_eq!(ds["data"]["actor"], "human");

    let (code, stdout, _) = run_cli(tmp.path(), &["--json", "display", "list"], &[]);
    assert_eq!(code, 0);
    let dl: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(dl["data"]["displays"].as_array().unwrap().len(), 2);

    let (code, stdout, _) = run_cli(
        tmp.path(),
        &["--json", "display", "brightness", "@cursor", "-10"],
        &[],
    );
    assert_eq!(code, 0);
    let br: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(br["data"]["delta"], -10);
    assert_eq!(
        br["data"]["resolved"]["id"],
        "smart:550e8400-0000-0000-0000-000000000001"
    );

    // 2. Ambiguous target prefix -> exit 4 with candidates[]
    let (code, _, stderr) = run_cli(tmp.path(), &["--json", "display", "get", "550e"], &[]);
    assert_eq!(code, 4);
    let err: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err["code"], "AMBIGUOUS_TARGET");
    assert_eq!(err["details"]["candidates"].as_array().unwrap().len(), 2);

    // 3. Cooperative AI Agent env detection (`CLAUDECODE=1`) routes to restricted Agent channel!
    let (code, stdout, _) = run_cli(
        tmp.path(),
        &["--json", "daemon", "status"],
        &[("CLAUDECODE", "1")],
    );
    assert_eq!(code, 0);
    let ads: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(ads["data"]["channel"], "agent");
    assert_eq!(ads["data"]["actor"], "agent");

    // Mutating config.set under `CLAUDECODE=1` MUST be rejected with exit 5 AGENT_GATE_DENIED!
    let (code, _, stderr) = run_cli(
        tmp.path(),
        &["--json", "config", "set", "ui.theme=soft"],
        &[("CLAUDECODE", "1")],
    );
    assert_eq!(code, 5);
    let aerr: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(aerr["code"], "AGENT_GATE_DENIED");

    // 4. `midisplay --json watch --topics display --snapshot` live NDJSON stream
    let mut child = Command::new(cli_bin())
        .env("MIDISPLAY_CONFIG_DIR", tmp.path())
        .env_remove("MIDISPLAY_ACTOR")
        .env_remove("CLAUDECODE")
        .env_remove("CODEX_SANDBOX")
        .env_remove("CURSOR_AGENT")
        .env_remove("ANTIGRAVITY_CLI")
        .env_remove("MCP_SERVER_NAME")
        .args(["--json", "watch", "--topics", "display", "--snapshot"])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .expect("spawn watch");

    let stdout_pipe = child.stdout.take().unwrap();
    let mut reader = BufReader::new(stdout_pipe);
    let mut line1 = String::new();
    reader.read_line(&mut line1).unwrap();
    let ev1: Value = serde_json::from_str(&line1).unwrap();
    assert_eq!(ev1["kind"], "state.snapshot");
    assert_eq!(ev1["structural"], true);

    std::thread::sleep(Duration::from_millis(50));
    server.broadcast_event(
        "display",
        "display.brightness_changed",
        false,
        json!({ "display_id": "smart:550e8400-0000-0000-0000-000000000001", "brightness": 70 }),
    );

    let mut line2 = String::new();
    reader.read_line(&mut line2).unwrap();
    let ev2: Value = serde_json::from_str(&line2).unwrap();
    assert_eq!(ev2["kind"], "display.brightness_changed");
    assert_eq!(ev2["structural"], false);
    assert_eq!(ev2["payload"]["brightness"], 70);

    let _ = child.kill();
    let _ = child.wait();
    server.stop();
}

fn run_cli_with_stdin(
    config_dir: &Path,
    args: &[&str],
    extra_env: &[(&str, &str)],
    stdin_bytes: &[u8],
) -> (i32, String, String) {
    use std::io::Write;
    let mut cmd = Command::new(cli_bin());
    cmd.env("MIDISPLAY_CONFIG_DIR", config_dir)
        .env_remove("MIDISPLAY_ACTOR")
        .env_remove("MIDISPLAY_BLE_TOKEN")
        .env_remove("CLAUDECODE")
        .env_remove("CODEX_SANDBOX")
        .env_remove("CURSOR_AGENT")
        .env_remove("ANTIGRAVITY_CLI")
        .env_remove("MCP_SERVER_NAME")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .args(args);
    for (k, v) in extra_env {
        cmd.env(k, v);
    }
    let mut child = cmd.spawn().expect("spawn midisplay CLI with stdin");
    if let Some(mut stdin) = child.stdin.take() {
        let _ = stdin.write_all(stdin_bytes);
    }
    let out = child.wait_with_output().expect("wait midisplay CLI");
    (
        out.status.code().unwrap_or(-1),
        String::from_utf8_lossy(&out.stdout).into_owned(),
        String::from_utf8_lossy(&out.stderr).into_owned(),
    )
}

#[test]
fn phase2_all_16_domains_secret_hygiene_confirmations_gui_not_connected_and_agent_gate() {
    use midisplay_control::{ControlSession, ServerPush};
    use midisplay_proto::MD_INTENT_FLAG_USER_CONFIRMED;
    use std::sync::Mutex;

    let tmp = tempfile::tempdir().unwrap();
    let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
    let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());

    let recorded: Arc<Mutex<Vec<(String, Value, u32)>>> = Arc::new(Mutex::new(Vec::new()));
    let recorded_cb = Arc::clone(&recorded);
    let ctrl_ep = paths.control_endpoint.clone();
    let (launched_tx, launched_rx) = std::sync::mpsc::channel::<ControlSession>();
    let launched_tx = Arc::new(Mutex::new(Some(launched_tx)));

    let server = ControlServer::new(
        EngineInfo {
            engine_version: "2.0.0-e2e".into(),
            commit: "phase2".into(),
            host_id: "A1B2C3D4".into(),
            platform: "macos".into(),
            mode: "headless".into(),
        },
        Arc::clone(&storage),
        Arc::new(move |caller, method, params| {
            recorded_cb
                .lock()
                .unwrap()
                .push((method.to_owned(), params.clone(), caller.intent_flags));

            if method == "ui.launch" {
                let ep = ctrl_ep.clone();
                let tx_opt = launched_tx.lock().unwrap().take();
                std::thread::spawn(move || {
                    std::thread::sleep(Duration::from_millis(30));
                    let gui = ControlSession::connect(&ep, Duration::from_secs(3)).unwrap();
                    gui.hello("gui", "2.0.0-e2e", None).unwrap();
                    if let Some(tx) = tx_opt {
                        let _ = tx.send(gui);
                    }
                });
                return Ok(json!({ "launched": true }));
            }

            if method == "agent.request_elevation" || method == "agent.request_resume" {
                // STRICT §4.2 verification: CLI must NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED
                // or pass `user_confirmed: true` even when `--yes` is set!
                assert_eq!(
                    caller.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED,
                    0,
                    "CLI MUST NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED"
                );
                assert!(
                    params.get("user_confirmed").is_none(),
                    "CLI MUST NEVER transmit user_confirmed in params"
                );
                return Err(RpcError::new(
                    ErrorCode::HumanConfirmRequired,
                    "out-of-band physical human confirmation required",
                ));
            }

            // Echo method and sanitized params (never echoing token_secret!)
            let mut safe_params = params.clone();
            let had_secret = safe_params
                .as_object_mut()
                .and_then(|o| o.remove("token_secret"))
                .is_some();
            Ok(json!({
                "method": method,
                "params": safe_params,
                "received_secret": had_secret,
            }))
        }),
    );
    server.set_ui_launch_timeout(Duration::from_secs(2));
    server.start().unwrap();

    // 1. Secret hygiene (§4.3): bare `--token` flag MUST be rejected with exit code 2!
    let (code, _, stderr) = run_cli(
        tmp.path(),
        &[
            "display",
            "ble",
            "pair",
            "smart:1",
            "--device-id",
            "A3F91C02",
            "--token",
            "leaked-secret",
        ],
        &[],
    );
    assert_eq!(code, 2, "bare --token must be rejected; stderr={stderr}");

    // 1b. `--token-stdin` works and never echoes token in stdout/stderr!
    let (code, stdout, stderr) = run_cli_with_stdin(
        tmp.path(),
        &[
            "--json",
            "display",
            "ble",
            "pair",
            "smart:1",
            "--device-id",
            "a3f91c02",
            "--token-stdin",
        ],
        &[],
        b"super-secret-stdin-token\n",
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert!(!stdout.contains("super-secret-stdin-token"));
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["data"]["method"], "display.ble_pair");
    assert_eq!(env["data"]["params"]["device_id"], "A3F91C02");
    assert_eq!(env["data"]["received_secret"], true);

    // 1c. `--token-file` works and `--dry-run` does NOT transmit `token_secret`!
    let tok_file = tmp.path().join("ble.secret");
    std::fs::write(&tok_file, "file-secret-value\n").unwrap();
    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "--dry-run",
            "display",
            "ble",
            "pair",
            "smart:1",
            "--device-id",
            "A3F91C02",
            "--token-file",
            tok_file.to_str().unwrap(),
        ],
        &[],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert!(!stdout.contains("file-secret-value"));
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["data"]["received_secret"], false);
    assert_eq!(env["data"]["params"]["has_token"], true);
    assert_eq!(env["data"]["params"]["dry_run"], true);

    // 1d. `MIDISPLAY_BLE_TOKEN` env var works!
    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &[
            "--json",
            "display",
            "ble",
            "pair",
            "smart:1",
            "--device-id",
            "A3F91C02",
        ],
        &[("MIDISPLAY_BLE_TOKEN", "env-secret-value")],
    );
    assert_eq!(code, 0, "stderr={stderr}");
    assert!(!stdout.contains("env-secret-value"));
    let env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(env["data"]["received_secret"], true);

    // 2. Non-TTY missing `--yes` on all destructive commands -> exit code 7 CONFIRMATION_REQUIRED!
    let destructive_cases: &[&[&str]] = &[
        &["--json", "display", "forget", "smart:1"],
        &["--json", "display", "adb", "unbind", "smart:1"],
        &["--json", "peer", "forget", "host:E5F60718"],
        &["--json", "clipboard", "clear"],
        &["--json", "diag", "clear-logs"],
        &["--json", "update", "install"],
    ];
    for argv in destructive_cases {
        let (code, _, stderr) = run_cli(tmp.path(), argv, &[]);
        assert_eq!(
            code, 7,
            "expected rc=7 CONFIRMATION_REQUIRED for {argv:?}, got {code}, stderr={stderr}"
        );
        let err_env: Value = serde_json::from_str(&stderr).unwrap();
        assert_eq!(err_env["code"], "CONFIRMATION_REQUIRED");
    }

    // With `--yes`, destructive commands succeed!
    for argv in [
        &["--json", "--yes", "display", "forget", "smart:1"][..],
        &["--json", "--yes", "display", "adb", "unbind", "smart:1"][..],
        &["--json", "--yes", "peer", "forget", "host:E5F60718"][..],
        &["--json", "--yes", "clipboard", "clear"][..],
        &["--json", "--yes", "diag", "clear-logs"][..],
        &["--json", "--yes", "update", "install"][..],
    ] {
        let (code, stdout, stderr) = run_cli(tmp.path(), argv, &[]);
        assert_eq!(code, 0, "expected rc=0 for {argv:?}, stderr={stderr}, stdout={stdout}");
    }

    // 3. GUI_NOT_CONNECTED (`rc=8`) without `--launch-ui`, and auto-launch delivery WITH `--launch-ui`!
    let (code, _, stderr) = run_cli(tmp.path(), &["--json", "ui", "preview-hud"], &[]);
    assert_eq!(code, 8, "expected rc=8 GUI_NOT_CONNECTED, stderr={stderr}");
    let err_env: Value = serde_json::from_str(&stderr).unwrap();
    assert_eq!(err_env["code"], "GUI_NOT_CONNECTED");

    let (code, stdout, stderr) = run_cli(
        tmp.path(),
        &["--json", "--launch-ui", "ui", "open", "center"],
        &[],
    );
    assert_eq!(code, 0, "expected rc=0 with --launch-ui, stderr={stderr}");
    let open_env: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(open_env["data"]["delivered"], true);
    assert_eq!(open_env["data"]["launched_ui"], true);
    assert_eq!(open_env["data"]["surface"], "center");

    let gui = launched_rx.recv_timeout(Duration::from_secs(2)).unwrap();
    let push = gui.recv_push_timeout(Duration::from_secs(2)).unwrap();
    match push {
        ServerPush::UiDirective(d) => {
            assert_eq!(d.action, "ui.open");
            assert_eq!(d.surface.as_deref(), Some("center"));
        }
        other => panic!("expected UiDirective, got {other:?}"),
    }

    // `ui status` shows connected GUI client
    let (code, stdout, stderr) = run_cli(tmp.path(), &["--json", "ui", "status"], &[]);
    assert_eq!(code, 0, "stderr={stderr}");
    let ui_st: Value = serde_json::from_str(&stdout).unwrap();
    assert_eq!(ui_st["data"]["connected"], true);
    assert_eq!(ui_st["data"]["clients"].as_array().unwrap().len(), 1);
    gui.close();

    // 4. STRICT §4.2 AgentGate non-escalation: even WITH `--yes`, elevation & resume MUST return rc=5 HUMAN_CONFIRM_REQUIRED!
    for argv in [
        &["--json", "--yes", "agent", "request-elevation", "interactive"][..],
        &["--json", "--yes", "agent", "request-elevation", "observe"][..],
        &["--json", "--yes", "agent", "request-resume"][..],
    ] {
        let (code, _, stderr) = run_cli(tmp.path(), argv, &[]);
        assert_eq!(
            code, 5,
            "expected rc=5 HUMAN_CONFIRM_REQUIRED for {argv:?}, stderr={stderr}"
        );
        let err_env: Value = serde_json::from_str(&stderr).unwrap();
        assert_eq!(err_env["code"], "HUMAN_CONFIRM_REQUIRED");
    }

    // 5. Exercise remaining domains end-to-end over live IPC!
    let domain_smoke: &[(&[&str], &str)] = &[
        (&["--json", "daemon", "open-settings", "accessibility"], "daemon.open_permission_settings"),
        (&["--json", "display", "ddc", "probe", "disp:1"], "display.probe_ddc"),
        (&["--json", "display", "ddc", "backend", "disp:1", "gamma"], "display.set_backend"),
        (&["--json", "display", "ddc", "inches", "disp:1", "27.0"], "display.set_inches"),
        (&["--json", "display", "ddc", "port-add", "disp:1", "--code", "15", "--label", "DP"], "display.ddc_port_add"),
        (&["--json", "display", "ddc", "port-edit", "disp:1", "15", "--label", "DP1"], "display.ddc_port_edit"),
        (&["--json", "display", "ddc", "port-remove", "disp:1", "15"], "display.ddc_port_remove"),
        (&["--json", "display", "ddc", "port-reset", "disp:1"], "display.ddc_port_reset"),
        (&["--json", "display", "ddc", "learn", "disp:1", "17"], "display.ddc_learn"),
        (&["--json", "display", "ddc", "save-port", "disp:1", "17", "--label", "HDMI"], "display.ddc_save_port"),
        (&["--json", "display", "ddc", "pull", "disp:1"], "display.ddc_pull"),
        (&["--json", "display", "adb", "scan"], "display.smart_scan"),
        (&["--json", "display", "adb", "address", "smart:1", "192.168.1.50"], "display.adb_set_address"),
        (&["--json", "display", "adb", "test", "smart:1"], "display.adb_test"),
        (&["--json", "display", "adb", "bind", "smart:1", "192.168.1.50:5555"], "display.adb_bind"),
        (&["--json", "display", "adb", "move", "smart:1", "smart:2"], "display.adb_move"),
        (&["--json", "display", "adb", "enable", "smart:1"], "display.adb_set_enabled"),
        (&["--json", "display", "adb", "disable", "smart:1"], "display.adb_set_enabled"),
        (&["--json", "display", "adb", "restart", "smart:1"], "display.adb_restart"),
        (&["--json", "display", "ble", "discover"], "display.ble_discover"),
        (&["--json", "display", "ble", "stop-discover"], "display.ble_stop_discover"),
        (&["--json", "display", "ble", "deploy", "smart:1"], "display.ble_deploy"),
        (&["--json", "display", "ble", "repair", "smart:1"], "display.ble_repair"),
        (&["--json", "display", "ble", "enable", "smart:1"], "display.ble_set_enabled"),
        (&["--json", "display", "ble", "disable", "smart:1"], "display.ble_set_enabled"),
        (&["--json", "display", "handoff-cancel", "c1"], "display.handoff_cancel"),
        (&["--json", "layout", "get"], "layout.get"),
        (&["--json", "layout", "move", "disp:1", "-100", "25"], "layout.move"),
        (&["--json", "layout", "commit", "--pos", "disp:1=0,0", "--pos", "disp:2=597,-10"], "layout.commit"),
        (&["--json", "layout", "undo"], "layout.undo"),
        (&["--json", "layout", "seam-warp", "on"], "layout.set_seam_warp"),
        (&["--json", "layout", "calibrate", "start"], "layout.calibrate_start"),
        (&["--json", "layout", "calibrate", "finish"], "layout.calibrate_finish"),
        (&["--json", "layout", "calibrate", "cancel"], "layout.calibrate_cancel"),
        (&["--json", "topology", "get"], "topology.get"),
        (&["--json", "topology", "merge", "topo:1", "topo:2"], "topology.merge"),
        (&["--json", "topology", "separate", "suspect:1"], "topology.separate"),
        (&["--json", "topology", "split", "topo:grp:1"], "topology.split"),
        (&["--json", "topology", "wire", "topo:grp:1", "port:1", "mac"], "topology.wire"),
        (&["--json", "topology", "activate", "topo:grp:1", "port:1", "--hardware"], "topology.activate"),
        (&["--json", "topology", "brightness", "topo:grp:1", "85"], "topology.set_brightness"),
        (&["--json", "topology", "port-add", "topo:grp:1", "--kind", "usbc", "--label", "USB-C"], "topology.port_add"),
        (&["--json", "topology", "port-label", "topo:grp:1", "port:1", "DP 1"], "topology.port_label"),
        (&["--json", "topology", "port-remove", "topo:grp:1", "port:1"], "topology.port_remove"),
        (&["--json", "peer", "status"], "peer.status"),
        (&["--json", "peer", "scan"], "peer.scan"),
        (&["--json", "peer", "connect", "192.168.1.99"], "peer.connect"),
        (&["--json", "peer", "approve", "host:E5F60718"], "peer.approve"),
        (&["--json", "peer", "reject", "host:E5F60718"], "peer.reject"),
        (&["--json", "peer", "disconnect"], "peer.disconnect"),
        (&["--json", "peer", "reconnect"], "peer.reconnect"),
        (&["--json", "peer", "resume", "slot-1"], "peer.resume_slot"),
        (&["--json", "peer", "pull", "disp:1"], "peer.ddc_pull"),
        (&["--json", "peer", "push", "disp:1", "--input", "hdmi1"], "peer.ddc_push"),
        (&["--json", "kvm", "status"], "kvm.status"),
        (&["--json", "kvm", "crossing", "on"], "kvm.set_crossing"),
        (&["--json", "kvm", "lock", "on"], "kvm.set_lock"),
        (&["--json", "kvm", "reclaim"], "kvm.reclaim"),
        (&["--json", "kvm", "focus-follow", "off"], "kvm.set_focus_follow"),
        (&["--json", "kvm", "mouse-speed", "host:E5F60718", "125"], "kvm.set_mouse_speed"),
        (&["--json", "kvm", "focus", "host:E5F60718"], "kvm.focus_host"),
        (&["--json", "clipboard", "status"], "clipboard.status"),
        (&["--json", "clipboard", "sync", "on"], "clipboard.set_enabled"),
        (&["--json", "clipboard", "paste-dir", "/tmp/paste"], "clipboard.set_paste_dir"),
        (&["--json", "clipboard", "paste", "--dest", "/tmp/out"], "clipboard.paste_armed"),
        (&["--json", "clipboard", "discard"], "clipboard.discard_armed"),
        (&["--json", "clipboard", "history", "--limit", "10"], "clipboard.history"),
        (&["--json", "clipboard", "copy", "clip:1"], "clipboard.copy_item"),
        (&["--json", "transfer", "list", "--all"], "transfer.list"),
        (&["--json", "transfer", "pause", "xfer:1"], "transfer.pause"),
        (&["--json", "transfer", "resume", "xfer:1"], "transfer.resume"),
        (&["--json", "transfer", "cancel", "xfer:1"], "transfer.cancel"),
        (&["--json", "transfer", "dismiss", "xfer:1"], "transfer.dismiss"),
        (&["--json", "transfer", "reveal", "xfer:1"], "transfer.reveal"),
        (&["--json", "audio", "status"], "audio.status"),
        (&["--json", "audio", "rescan"], "audio.rescan"),
        (&["--json", "audio", "calibrate", "audio:spk1"], "audio.calibrate"),
        (&["--json", "audio", "route", "audio:host:mac", "audio:spk1", "on"], "audio.set_route"),
        (&["--json", "audio", "volume", "audio:spk1", "70"], "audio.set_volume"),
        (&["--json", "audio", "mute", "audio:spk1", "off"], "audio.set_mute"),
        (&["--json", "audio", "focus", "audio:spk1"], "audio.set_focus"),
        (&["--json", "audio", "disconnect", "audio:spk1"], "audio.disconnect_output"),
        (&["--json", "audio", "aec", "on"], "audio.set_options"),
        (&["--json", "audio", "keys", "on"], "audio.set_options"),
        (&["--json", "audio", "routing-mode", "follow_active_output"], "audio.set_options"),
        (&["--json", "audio", "offset", "audio:spk1", "-12.5"], "audio.set_options"),
        (&["--json", "hotkey", "list"], "hotkey.list"),
        (&["--json", "hotkey", "set", "kvm_toggle", "Ctrl+Cmd+K"], "hotkey.set"),
        (&["--json", "hotkey", "clear", "input_dp"], "hotkey.clear"),
        (&["--json", "hotkey", "reset"], "hotkey.reset"),
        (&["--json", "diag", "report", "--display-compat"], "diag.report"),
        (&["--json", "diag", "export", "--out", "/tmp/diag.zip"], "diag.export"),
        (&["--json", "diag", "open-logs"], "diag.open_logs"),
        (&["--json", "update", "check"], "update.check"),
        (&["--json", "update", "status"], "update.status"),
        (&["--json", "update", "cancel"], "update.cancel"),
        (&["--json", "agent", "status"], "agent.status"),
        (&["--json", "agent", "off"], "agent.set_off"),
        (&["--json", "agent", "pause"], "agent.pause"),
        (&["--json", "agent", "revoke"], "agent.revoke"),
        (&["--json", "agent", "audit", "export", "--out", "/tmp/audit.jsonl"], "agent.audit_export"),
        (&["--json", "agent", "audit", "verify", "/tmp/audit.jsonl"], "agent.audit_verify"),
    ];

    for (argv, expected_method) in domain_smoke {
        let (code, stdout, stderr) = run_cli(tmp.path(), argv, &[]);
        assert_eq!(
            code, 0,
            "command {argv:?} failed with code {code}; stderr={stderr}"
        );
        let env: Value = serde_json::from_str(&stdout)
            .unwrap_or_else(|e| panic!("invalid JSON for {argv:?}: {e}\nstdout={stdout}"));
        assert_eq!(env["ok"], true);
        assert_eq!(
            env["data"]["method"], *expected_method,
            "wrong RPC method for {argv:?}"
        );
    }

    server.stop();
}
