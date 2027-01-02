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
