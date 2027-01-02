//! `midisplay` CLI entrypoint — Complete 16-domain coverage (§5.1, §5.2).
//!
//! Zero links to `midisplay-runtime`, `midisplay-audio`, `midisplay-synergy`, or `gpui`.
//! Strictly non-blocking when stdin is not a TTY; enforces cooperative AI Agent routing,
//! strict BLE token secret hygiene (§4.3), and never synthesizes `MD_INTENT_FLAG_USER_CONFIRMED`
//! from `--yes` (§4.2).

mod cli;
mod commands;
mod launcher;
mod output;
mod secrets;

use clap::ArgMatches;
use cli::build_cli;
use commands::{
    require_yes, run_agent, run_audio, run_clipboard, run_diag, run_display_adb, run_display_ble,
    run_display_ddc, run_hotkey, run_kvm, run_layout, run_peer, run_topology, run_transfer, run_ui,
    run_update,
};
use launcher::{ensure_engine_running, install_cli_symlink, start_engine, LaunchOptions};
use midisplay_control::{
    parse_and_validate_toml, ActorRole, ControlClient, ControlClientError, ErrorCode, LegacySource,
    RpcError, StorageManager, StoragePaths,
};
use output::{print_error, print_success, print_watch_event, OutputFormat};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::env;
use std::fs;
use std::io::{self, IsTerminal, Read};
use std::path::PathBuf;
use std::process::ExitCode;
use std::time::Duration;

const AGENT_ENV_VARS: &[&str] = &[
    "CLAUDECODE",
    "CODEX_SANDBOX",
    "CURSOR_AGENT",
    "ANTIGRAVITY_CLI",
    "MCP_SERVER_NAME",
];

#[derive(Clone, Debug)]
pub(crate) struct GlobalOpts {
    pub format: OutputFormat,
    pub config_dir: Option<PathBuf>,
    pub endpoint: Option<String>,
    pub timeout: Duration,
    pub no_autostart: bool,
    pub launch_ui: bool,
    pub yes: bool,
    pub dry_run: bool,
    pub actor: ActorRole,
    pub quiet: bool,
    pub verbose: bool,
    pub raw_format_arg: Option<String>,
}

fn main() -> ExitCode {
    let matches = match build_cli().try_get_matches() {
        Ok(m) => m,
        Err(e) => {
            use clap::error::ErrorKind;
            let code = match e.kind() {
                ErrorKind::DisplayHelp | ErrorKind::DisplayVersion => {
                    let _ = e.print();
                    return ExitCode::from(0);
                }
                _ => {
                    let _ = e.print();
                    2
                }
            };
            return ExitCode::from(code);
        }
    };

    let is_watch = matches.subcommand_name() == Some("watch");
    let is_config_export_or_import = matches
        .subcommand()
        .and_then(|(name, sub)| {
            if name == "config" {
                matches!(sub.subcommand_name(), Some("export" | "import")).then_some(true)
            } else {
                None
            }
        })
        .unwrap_or(false);
    let json_flag = matches.get_flag("json");
    let format_arg = matches.get_one::<String>("format").map(String::as_str);
    // Support `midisplay config export --format toml|json` (§5.2) without clashing with global `--format`.
    let effective_format_arg = if is_config_export_or_import && format_arg == Some("toml") {
        if json_flag {
            Some("json")
        } else {
            Some("plain")
        }
    } else if is_config_export_or_import && format_arg == Some("json") && !json_flag {
        Some("plain")
    } else {
        format_arg
    };
    let format = match OutputFormat::from_flags(json_flag, effective_format_arg, is_watch) {
        Ok(f) => f,
        Err(err) => {
            print_error(
                if json_flag {
                    OutputFormat::Json
                } else {
                    OutputFormat::Table
                },
                &err,
            );
            return ExitCode::from(err.exit_code() as u8);
        }
    };

    let timeout_ms: u64 = *matches.get_one::<u64>("timeout").unwrap_or(&10_000);
    let actor = detect_actor(matches.get_one::<String>("actor").map(String::as_str));

    let opts = GlobalOpts {
        format,
        config_dir: matches.get_one::<PathBuf>("config-dir").cloned(),
        endpoint: matches.get_one::<String>("endpoint").cloned(),
        timeout: Duration::from_millis(timeout_ms.max(100)),
        no_autostart: matches.get_flag("no-autostart"),
        launch_ui: matches.get_flag("launch-ui"),
        yes: matches.get_flag("yes"),
        dry_run: matches.get_flag("dry-run"),
        actor,
        quiet: matches.get_flag("quiet"),
        verbose: matches.get_flag("verbose"),
        raw_format_arg: format_arg.map(ToOwned::to_owned),
    };

    match run(&opts, &matches) {
        Ok(Some(val)) => {
            print_success(opts.format, opts.quiet, &val);
            ExitCode::from(0)
        }
        Ok(None) => ExitCode::from(0),
        Err(err) => {
            print_error(opts.format, &err);
            ExitCode::from((err.exit_code().clamp(1, 255)) as u8)
        }
    }
}

/// Cooperative agent environment variable detection (§4.2).
fn detect_actor(explicit: Option<&str>) -> ActorRole {
    if let Some(a) = explicit {
        return match a.trim().to_ascii_lowercase().as_str() {
            "agent" => ActorRole::Agent,
            _ => ActorRole::Human,
        };
    }
    if let Ok(v) = env::var("MIDISPLAY_ACTOR") {
        let lower = v.trim().to_ascii_lowercase();
        if lower == "agent" {
            return ActorRole::Agent;
        }
        if lower == "human" {
            return ActorRole::Human;
        }
    }
    for var in AGENT_ENV_VARS {
        if let Ok(val) = env::var(var) {
            let t = val.trim();
            if !t.is_empty() && t != "0" && !t.eq_ignore_ascii_case("false") {
                return ActorRole::Agent;
            }
        }
    }
    ActorRole::Human
}

fn resolve_paths(opts: &GlobalOpts) -> Result<StoragePaths, RpcError> {
    StoragePaths::resolve(opts.config_dir.as_deref())
        .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("resolve paths: {e}")))
}

fn resolve_endpoint(opts: &GlobalOpts, paths: &StoragePaths) -> String {
    if let Some(ref ep) = opts.endpoint {
        return ep.clone();
    }
    match opts.actor {
        ActorRole::Agent => paths.discover_agent_endpoint(),
        ActorRole::Human => paths.discover_control_endpoint(),
    }
}

pub(crate) fn connect_client(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    allow_autostart: bool,
) -> Result<ControlClient, RpcError> {
    let endpoint = resolve_endpoint(opts, paths);
    if opts.verbose {
        eprintln!(
            "[verbose] connecting to {endpoint} (actor={})",
            opts.actor.as_str()
        );
    }

    match ControlClient::connect(&endpoint, opts.timeout) {
        Ok(mut client) => {
            let client_kind = match opts.actor {
                ActorRole::Agent => "agent",
                ActorRole::Human => "cli",
            };
            client
                .hello(client_kind, env!("CARGO_PKG_VERSION"), Some(opts.actor.as_str()))
                .map_err(|e| e.to_rpc_error())?;
            Ok(client)
        }
        Err(ControlClientError::NotRunning(_)) if allow_autostart && !opts.no_autostart => {
            if opts.verbose {
                eprintln!("[verbose] engine not running; attempting safe auto-start");
            }
            ensure_engine_running(
                paths,
                &endpoint,
                &LaunchOptions {
                    headless: true,
                    no_lan_bind: false,
                    wait_timeout: opts.timeout,
                },
            )?;
            let mut client =
                ControlClient::connect(&endpoint, opts.timeout).map_err(|e| e.to_rpc_error())?;
            let client_kind = match opts.actor {
                ActorRole::Agent => "agent",
                ActorRole::Human => "cli",
            };
            client
                .hello(client_kind, env!("CARGO_PKG_VERSION"), Some(opts.actor.as_str()))
                .map_err(|e| e.to_rpc_error())?;
            Ok(client)
        }
        Err(e) => Err(e.to_rpc_error()),
    }
}

fn run(opts: &GlobalOpts, matches: &ArgMatches) -> Result<Option<Value>, RpcError> {
    let paths = resolve_paths(opts)?;
    match matches.subcommand() {
        Some(("daemon", sub)) => run_daemon(opts, &paths, sub).map(Some),
        Some(("ui", sub)) => run_ui(opts, &paths, sub).map(Some),
        Some(("config", sub)) => run_config(opts, &paths, sub).map(Some),
        Some(("display", sub)) => run_display(opts, &paths, sub).map(Some),
        Some(("layout", sub)) => run_layout(opts, &paths, sub).map(Some),
        Some(("topology", sub)) => run_topology(opts, &paths, sub).map(Some),
        Some(("peer", sub)) => run_peer(opts, &paths, sub).map(Some),
        Some(("kvm", sub)) => run_kvm(opts, &paths, sub).map(Some),
        Some(("clipboard", sub)) => run_clipboard(opts, &paths, sub).map(Some),
        Some(("transfer", sub)) => run_transfer(opts, &paths, sub).map(Some),
        Some(("audio", sub)) => run_audio(opts, &paths, sub).map(Some),
        Some(("hotkey", sub)) => run_hotkey(opts, &paths, sub).map(Some),
        Some(("diag", sub)) => run_diag(opts, &paths, sub).map(Some),
        Some(("update", sub)) => run_update(opts, &paths, sub).map(Some),
        Some(("agent", sub)) => run_agent(opts, &paths, sub).map(Some),
        Some(("watch", sub)) => {
            run_watch(opts, &paths, sub)?;
            Ok(None)
        }
        _ => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "missing command; run `midisplay --help`",
        )),
    }
}

// ============================================================================
// Domain 1: daemon
// ============================================================================

fn run_daemon(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    match sub.subcommand() {
        Some(("status", _)) => {
            let mut client = connect_client(opts, paths, false)?;
            client
                .call("daemon.status", json!({}))
                .map_err(|e| e.to_rpc_error())
        }
        Some(("start", args)) => {
            let headless = !args.get_flag("with-tray");
            let no_lan_bind = args.get_flag("no-lan-bind");
            let endpoint = resolve_endpoint(opts, paths);
            if ControlClient::connect(&endpoint, Duration::from_millis(250)).is_ok() {
                return Ok(json!({
                    "started": false,
                    "already_running": true,
                    "endpoint": endpoint,
                }));
            }
            start_engine(
                paths,
                &endpoint,
                &LaunchOptions {
                    headless,
                    no_lan_bind,
                    wait_timeout: opts.timeout,
                },
            )
        }
        Some(("stop", args)) => {
            let restore_displays = !args.get_flag("no-restore");
            let mut client = connect_client(opts, paths, false)?;
            client
                .call(
                    "daemon.stop",
                    json!({
                        "graceful": true,
                        "restore_displays": restore_displays,
                    }),
                )
                .map_err(|e| e.to_rpc_error())
        }
        Some(("restart", args)) => {
            let headless = !args.get_flag("with-tray");
            let no_lan_bind = args.get_flag("no-lan-bind");
            let endpoint = resolve_endpoint(opts, paths);
            if let Ok(mut client) = connect_client(opts, paths, false) {
                let _ = client.call(
                    "daemon.stop",
                    json!({ "graceful": true, "restore_displays": true }),
                );
                // Wait briefly for the previous engine to release IPC endpoint.
                let deadline = std::time::Instant::now() + Duration::from_secs(3);
                while std::time::Instant::now() < deadline {
                    if ControlClient::connect(&endpoint, Duration::from_millis(150)).is_err() {
                        break;
                    }
                    std::thread::sleep(Duration::from_millis(50));
                }
            }
            start_engine(
                paths,
                &endpoint,
                &LaunchOptions {
                    headless,
                    no_lan_bind,
                    wait_timeout: opts.timeout,
                },
            )
        }
        Some(("permissions", args)) => {
            let refresh = args.get_flag("refresh");
            let mut client = connect_client(opts, paths, true)?;
            client
                .call("daemon.permissions", json!({ "refresh": refresh }))
                .map_err(|e| e.to_rpc_error())
        }
        Some(("open-settings", args)) => {
            let kind = required_str(args, "kind")?.trim().to_ascii_lowercase();
            if !matches!(
                kind.as_str(),
                "accessibility" | "bluetooth" | "network" | "login_approval" | "input_service"
            ) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!(
                        "invalid permission settings kind '{kind}' (expected accessibility|bluetooth|network|login_approval|input_service)"
                    ),
                ));
            }
            let mut params = json!({ "kind": kind });
            if opts.dry_run {
                params["dry_run"] = json!(true);
            }
            let mut client = connect_client(opts, paths, true)?;
            client
                .call("daemon.open_permission_settings", params)
                .map_err(|e| e.to_rpc_error())
        }
        Some(("install-cli", args)) => {
            let target_dir = args.get_one::<PathBuf>("target-dir").map(PathBuf::as_path);
            let target = args.get_one::<PathBuf>("target").map(PathBuf::as_path);
            install_cli_symlink(target_dir, target)
        }
        _ => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "missing daemon subcommand",
        )),
    }
}

// ============================================================================
// Domain 3: config (online IPC OR offline advisory-locked fallback)
// ============================================================================

fn run_config(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    match sub.subcommand() {
        Some(("path", _)) => Ok(json!({
            "config_file": paths.config_file,
            "state_file": paths.state_file,
            "secrets_file": paths.secrets_file,
            "audit_dir": paths.audit_dir,
            "control_endpoint": paths.discover_control_endpoint(),
            "agent_endpoint": paths.discover_agent_endpoint(),
            "isolated": paths.isolated,
            "hash8": paths.hash8,
        })),
        Some(("get", args)) => {
            let key = args.get_one::<String>("key").map(String::as_str);
            if let Ok(mut client) = connect_client(opts, paths, false) {
                return client
                    .call("config.get", json!({ "key": key }))
                    .map_err(|e| e.to_rpc_error());
            }
            // Offline read directly from config.toml (zero secrets).
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let value = mgr.config_get(key)?;
                Ok(json!({
                    "key": key,
                    "value": value,
                    "path": paths.config_file,
                    "offline": true,
                }))
            })
        }
        Some(("set", args)) => {
            let raw_items: Vec<&String> = args
                .get_many::<String>("entries")
                .map(|vals| vals.collect())
                .unwrap_or_default();
            let entries = parse_key_value_pairs(&raw_items)?;
            if let Ok(mut client) = connect_client(opts, paths, false) {
                return client
                    .call(
                        "config.set",
                        json!({
                            "entries": entries,
                            "dry_run": opts.dry_run,
                        }),
                    )
                    .map_err(|e| e.to_rpc_error());
            }
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let (cfg, changed) = mgr.config_set(&entries, opts.dry_run, !opts.dry_run)?;
                Ok(json!({
                    "dry_run": opts.dry_run,
                    "offline": true,
                    "changed_sections": changed,
                    "config": cfg,
                }))
            })
        }
        Some(("unset", args)) => {
            let keys: Vec<String> = args
                .get_many::<String>("keys")
                .map(|vals| vals.cloned().collect())
                .unwrap_or_default();
            if let Ok(mut client) = connect_client(opts, paths, false) {
                return client
                    .call("config.unset", json!({ "keys": keys }))
                    .map_err(|e| e.to_rpc_error());
            }
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let (cfg, changed) = mgr.config_unset(&keys, true)?;
                Ok(json!({
                    "offline": true,
                    "changed_sections": changed,
                    "config": cfg,
                }))
            })
        }
        Some(("validate", args)) => {
            let target_file = args
                .get_one::<PathBuf>("file")
                .cloned()
                .unwrap_or_else(|| paths.config_file.clone());
            let content = if target_file.to_string_lossy() == "-" {
                read_stdin_nonblocking()?
            } else if target_file.exists() {
                fs::read_to_string(&target_file).map_err(|e| {
                    RpcError::new(
                        ErrorCode::NotFound,
                        format!("failed to read {}: {e}", target_file.display()),
                    )
                })?
            } else {
                // No config.toml on disk yet -> default Schema v1 is valid.
                midisplay_control::DEFAULT_CONFIG_TOML.to_owned()
            };

            match parse_and_validate_toml(&content) {
                Ok(_) => Ok(json!({
                    "valid": true,
                    "path": target_file,
                    "errors": [],
                })),
                Err(errors) => Err(RpcError::with_details(
                    ErrorCode::InvalidConfig,
                    errors
                        .first()
                        .map(|e| {
                            if let Some(line) = e.line {
                                format!("line {line}: {} ({})", e.message, e.path)
                            } else {
                                format!("{} ({})", e.message, e.path)
                            }
                        })
                        .unwrap_or_else(|| "configuration validation failed".to_owned()),
                    json!({ "valid": false, "path": target_file, "errors": errors }),
                )),
            }
        }
        Some(("reload", _)) => {
            let mut client = connect_client(opts, paths, false)?;
            client
                .call("config.reload", json!({}))
                .map_err(|e| e.to_rpc_error())
        }
        Some(("export", args)) => {
            let fmt = args
                .get_one::<String>("export-format")
                .map(String::as_str)
                .or_else(|| {
                    opts.raw_format_arg
                        .as_deref()
                        .filter(|f| matches!(*f, "toml" | "json"))
                })
                .unwrap_or("toml");
            if let Ok(mut client) = connect_client(opts, paths, false) {
                return client
                    .call("config.export", json!({ "format": fmt }))
                    .map_err(|e| e.to_rpc_error());
            }
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let content = mgr.export_config(fmt)?;
                Ok(json!({
                    "format": fmt,
                    "content": content,
                    "offline": true,
                }))
            })
        }
        Some(("import", args)) => {
            let file = args
                .get_one::<PathBuf>("file")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing import file"))?;
            let replace = args.get_flag("replace");
            if replace {
                require_yes(opts, "config import --replace")?;
            }
            let fmt = args
                .get_one::<String>("import-format")
                .map(String::as_str)
                .or_else(|| {
                    opts.raw_format_arg
                        .as_deref()
                        .filter(|f| matches!(*f, "toml" | "json"))
                })
                .unwrap_or_else(|| {
                    if file.extension().and_then(|s| s.to_str()) == Some("json") {
                        "json"
                    } else {
                        "toml"
                    }
                });
            let content = if file.to_string_lossy() == "-" {
                read_stdin_nonblocking()?
            } else {
                fs::read_to_string(file).map_err(|e| {
                    RpcError::new(
                        ErrorCode::NotFound,
                        format!("failed to read {}: {e}", file.display()),
                    )
                })?
            };

            if let Ok(mut client) = connect_client(opts, paths, false) {
                return client
                    .call(
                        "config.import",
                        json!({
                            "format": fmt,
                            "content": content,
                            "replace": replace,
                            "dry_run": opts.dry_run,
                        }),
                    )
                    .map_err(|e| e.to_rpc_error());
            }
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let (cfg, changed) = mgr.import_config(&content, fmt, replace, opts.dry_run)?;
                Ok(json!({
                    "imported": !opts.dry_run,
                    "dry_run": opts.dry_run,
                    "offline": true,
                    "changed_sections": changed,
                    "config": cfg,
                }))
            })
        }
        Some(("migrate", args)) => {
            let check_only = args.get_flag("check");
            let force = args.get_flag("force");
            let source_str = args
                .get_one::<String>("source")
                .map(String::as_str)
                .unwrap_or(if cfg!(windows) {
                    "windows_registry"
                } else {
                    "macos_defaults"
                });
            let snapshot_opt: Option<Value> = if let Some(p) = args.get_one::<PathBuf>("from-legacy")
            {
                let raw = fs::read_to_string(p).map_err(|e| {
                    RpcError::new(
                        ErrorCode::NotFound,
                        format!("failed to read legacy snapshot {}: {e}", p.display()),
                    )
                })?;
                let parsed: Value = serde_json::from_str(&raw).map_err(|e| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid legacy JSON snapshot: {e}"),
                    )
                })?;
                Some(parsed)
            } else {
                None
            };

            if let Ok(mut client) = connect_client(opts, paths, false) {
                let mut params = json!({
                    "source": source_str,
                    "check_only": check_only,
                    "force": force,
                });
                if let Some(snap) = snapshot_opt {
                    params["legacy_snapshot"] = snap;
                }
                return client
                    .call("config.migrate", params)
                    .map_err(|e| e.to_rpc_error());
            }

            let source = LegacySource::parse(source_str)?;
            let snapshot = snapshot_opt.unwrap_or_else(|| json!({}));
            StorageManager::with_offline_lock(paths.clone(), |mgr| {
                let report = mgr.migrate_legacy(source, &snapshot, check_only, force)?;
                serde_json::to_value(&report)
                    .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))
            })
        }
        _ => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "missing config subcommand",
        )),
    }
}

// ============================================================================
// Domain 4: display
// ============================================================================

fn run_display(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    // Handle nested Phase 2 subcommand groups before opening IPC so argument/confirmation
    // validation fails fast without auto-starting the engine unnecessarily.
    match sub.subcommand() {
        Some(("ddc", ddc_sub)) => return run_display_ddc(opts, paths, ddc_sub),
        Some(("adb", adb_sub)) => return run_display_adb(opts, paths, adb_sub),
        Some(("ble", ble_sub)) => return run_display_ble(opts, paths, ble_sub),
        _ => {}
    }

    let (method, mut params) = match sub.subcommand() {
        Some(("list", _)) => ("display.list", json!({})),
        Some(("get", args)) => (
            "display.get",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("refresh", _)) => ("display.refresh", json!({})),
        Some(("select", args)) => (
            "display.select",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("brightness", args)) => {
            let target = required_str(args, "target")?;
            let raw = required_str(args, "value")?;
            if raw.starts_with('+') || raw.starts_with('-') {
                let delta: i32 = raw.parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid brightness delta '{raw}'"),
                    )
                })?;
                (
                    "display.set_brightness",
                    json!({ "target": target, "delta": delta }),
                )
            } else {
                let value: u32 = raw.parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid brightness value '{raw}' (expected 0..100 or +N/-N)"),
                    )
                })?;
                if value > 100 {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("brightness {value} out of range 0..100"),
                    ));
                }
                (
                    "display.set_brightness",
                    json!({ "target": target, "value": value }),
                )
            }
        }
        Some(("power", args)) => {
            let target = required_str(args, "target")?;
            let on = commands::parse_on_off(required_str(args, "state")?, "power state")?;
            ("display.set_power", json!({ "target": target, "on": on }))
        }
        Some(("wake-all", _)) => ("display.wake_all", json!({})),
        Some(("input", args)) => {
            let target = required_str(args, "target")?;
            let input = required_str(args, "input")?;
            let sync = args.get_flag("sync");
            let input_val = if let Ok(vcp) = input.parse::<u16>() {
                json!(vcp)
            } else {
                json!(input.to_ascii_lowercase())
            };
            (
                "display.set_input",
                json!({ "target": target, "input": input_val, "sync": sync }),
            )
        }
        Some(("picture", args)) => {
            let target = required_str(args, "target")?;
            let mode = required_str(args, "mode")?.to_ascii_lowercase();
            if !matches!(mode.as_str(), "standard" | "game" | "movie") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid picture mode '{mode}' (expected standard|game|movie)"),
                ));
            }
            (
                "display.set_picture",
                json!({ "target": target, "mode": mode }),
            )
        }
        Some(("dimming", args)) => {
            let target = required_str(args, "target")?;
            let level = required_str(args, "level")?.to_ascii_lowercase();
            if !matches!(level.as_str(), "off" | "low" | "medium" | "high") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid dimming level '{level}' (expected off|low|medium|high)"),
                ));
            }
            (
                "display.set_dimming",
                json!({ "target": target, "level": level }),
            )
        }
        Some(("contrast", args)) => {
            let target = required_str(args, "target")?;
            let value: u32 = *args.get_one::<u32>("value").ok_or_else(|| {
                RpcError::new(ErrorCode::InvalidParams, "missing contrast value")
            })?;
            if value > 100 {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("contrast {value} out of range 0..100"),
                ));
            }
            (
                "display.set_contrast",
                json!({ "target": target, "value": value }),
            )
        }
        Some(("rotation", args)) => {
            let target = required_str(args, "target")?;
            let degrees: u16 = *args.get_one::<u16>("degrees").ok_or_else(|| {
                RpcError::new(ErrorCode::InvalidParams, "missing rotation degrees")
            })?;
            if !matches!(degrees, 0 | 90 | 180 | 270) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid rotation {degrees} (expected 0|90|180|270)"),
                ));
            }
            (
                "display.set_rotation",
                json!({ "target": target, "degrees": degrees }),
            )
        }
        Some(("mode", args)) => {
            let target = required_str(args, "target")?;
            let spec = required_str(args, "spec")?;
            let mut p = json!({ "target": target });
            if let Some((w, h, hidpi)) = parse_resolution_spec(spec) {
                p["width"] = json!(w);
                p["height"] = json!(h);
                p["hidpi"] = json!(hidpi);
            } else {
                p["mode_id"] = json!(spec);
            }
            ("display.set_mode", p)
        }
        Some(("hz", args)) => {
            let target = required_str(args, "target")?;
            let hz: f64 = *args
                .get_one::<f64>("rate")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing refresh rate"))?;
            if !hz.is_finite() || hz <= 0.0 {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid refresh rate {hz}"),
                ));
            }
            (
                "display.set_refresh_rate",
                json!({ "target": target, "hz": hz }),
            )
        }
        Some(("identify", args)) => {
            let target = args.get_one::<String>("target").map(String::as_str);
            ("display.identify", json!({ "target": target }))
        }
        Some(("rename", args)) => {
            let target = required_str(args, "target")?;
            let name = required_str(args, "name")?;
            let count = name.trim().chars().count();
            if !(1..=16).contains(&count) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("display name length {count} must be within 1..16 chars"),
                ));
            }
            (
                "display.rename",
                json!({ "target": target, "name": name.trim() }),
            )
        }
        Some(("port-host", args)) => {
            let target = required_str(args, "target")?;
            let port = required_str(args, "port")?;
            let host = required_str(args, "host")?.to_ascii_lowercase();
            if !matches!(host.as_str(), "mac" | "win" | "auto") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid host '{host}' (expected mac|win|auto)"),
                ));
            }
            (
                "display.set_port_host",
                json!({ "target": target, "port": port, "host": host }),
            )
        }
        Some(("swap", args)) => {
            let target_a = required_str(args, "target_a")?;
            let target_b = required_str(args, "target_b")?;
            (
                "display.swap_binding",
                json!({ "target_a": target_a, "target_b": target_b }),
            )
        }
        Some(("rebuild", args)) => {
            let target = args.get_one::<String>("target").map(String::as_str);
            let proxy = args.get_flag("proxy");
            (
                "display.rebuild_topology",
                json!({ "target": target, "proxy_via_peer": proxy }),
            )
        }
        Some(("handoff-cancel", args)) => (
            "display.handoff_cancel",
            json!({ "cancel_id": args.get_one::<String>("cancel_id").map(String::as_str) }),
        ),
        Some(("forget", args)) => {
            require_yes(opts, "display forget")?;
            (
                "display.smart_forget",
                json!({ "target": required_str(args, "target")? }),
            )
        }
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing display subcommand",
            ));
        }
    };

    if opts.dry_run {
        params["dry_run"] = json!(true);
    }
    if opts.launch_ui {
        params["launch_ui"] = json!(true);
    }
    let mut client = connect_client(opts, paths, true)?;
    client.call(method, params).map_err(|e| e.to_rpc_error())
}

// ============================================================================
// Domain 16: watch
// ============================================================================

fn run_watch(opts: &GlobalOpts, paths: &StoragePaths, args: &ArgMatches) -> Result<(), RpcError> {
    let topics: Vec<String> = args
        .get_one::<String>("topics")
        .map(|s| {
            s.split(',')
                .map(|t| t.trim().to_owned())
                .filter(|t| !t.is_empty())
                .collect::<Vec<_>>()
        })
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| vec!["all".to_owned()]);
    let include_snapshot = args.get_flag("snapshot");
    let mut client = connect_client(opts, paths, true)?;
    client
        .subscribe_and_watch(&topics, include_snapshot, |ev| {
            print_watch_event(opts.format, &ev);
            true
        })
        .map_err(|e| e.to_rpc_error())
}

// ============================================================================
// Helpers
// ============================================================================

pub(crate) fn required_str<'a>(args: &'a ArgMatches, name: &str) -> Result<&'a str, RpcError> {
    args.get_one::<String>(name)
        .map(String::as_str)
        .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, format!("missing argument '{name}'")))
}

fn parse_resolution_spec(spec: &str) -> Option<(u32, u32, bool)> {
    let (res_part, hidpi) = if let Some(prefix) = spec.strip_suffix("@hidpi") {
        (prefix, true)
    } else if let Some(prefix) = spec.strip_suffix("@1x") {
        (prefix, false)
    } else {
        (spec, false)
    };
    let (w_str, h_str) = res_part.split_once('x').or_else(|| res_part.split_once('X'))?;
    let w: u32 = w_str.parse().ok()?;
    let h: u32 = h_str.parse().ok()?;
    if w == 0 || h == 0 {
        return None;
    }
    Some((w, h, hidpi))
}

fn parse_key_value_pairs(items: &[&String]) -> Result<BTreeMap<String, Value>, RpcError> {
    if items.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "config set requires <key> <value> or <key>=<value> arguments",
        ));
    }
    let mut map = BTreeMap::new();
    let mut i = 0usize;
    while i < items.len() {
        let cur = items[i].as_str();
        if let Some((k, v)) = cur.split_once('=') {
            map.insert(k.trim().to_owned(), parse_cli_scalar(v));
            i += 1;
        } else {
            if i + 1 >= items.len() {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("missing value for config key '{cur}'"),
                ));
            }
            map.insert(cur.trim().to_owned(), parse_cli_scalar(items[i + 1]));
            i += 2;
        }
    }
    Ok(map)
}

fn parse_cli_scalar(raw: &str) -> Value {
    let t = raw.trim();
    if t == "true" {
        return Value::Bool(true);
    }
    if t == "false" {
        return Value::Bool(false);
    }
    if let Ok(i) = t.parse::<i64>() {
        return json!(i);
    }
    if let Ok(f) = t.parse::<f64>() {
        if f.is_finite() {
            return json!(f);
        }
    }
    if (t.starts_with('{') && t.ends_with('}')) || (t.starts_with('[') && t.ends_with(']')) {
        if let Ok(v) = serde_json::from_str::<Value>(t) {
            return v;
        }
    }
    Value::String(raw.to_owned())
}

fn read_stdin_nonblocking() -> Result<String, RpcError> {
    if io::stdin().is_terminal() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "cannot read '-' from interactive TTY without piped input",
        ));
    }
    let mut s = String::new();
    io::stdin()
        .read_to_string(&mut s)
        .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("read stdin: {e}")))?;
    Ok(s)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cli_definition_passes_clap_debug_assert_with_zero_global_arg_collisions() {
        let cmd = build_cli();
        cmd.clone().debug_assert();

        let globals: std::collections::BTreeSet<&str> = cmd
            .get_arguments()
            .filter(|a| a.is_global_set())
            .map(|a| a.get_id().as_str())
            .collect();

        fn check_subcommands(
            parent: &clap::Command,
            globals: &std::collections::BTreeSet<&str>,
            path: &str,
        ) {
            for sub in parent.get_subcommands() {
                let subpath = format!("{path} {}", sub.get_name());
                for arg in sub.get_arguments() {
                    if !arg.is_global_set() {
                        assert!(
                            !globals.contains(arg.get_id().as_str()),
                            "subcommand '{subpath}' arg '{}' collides with global option!",
                            arg.get_id()
                        );
                    }
                }
                check_subcommands(sub, globals, &subpath);
            }
        }
        check_subcommands(&cmd, &globals, "midisplay");
    }

    #[test]
    fn cli_parses_all_16_domains_and_subcommands() {
        let cases: &[&[&str]] = &[
            &["midisplay", "daemon", "status"],
            &["midisplay", "daemon", "install-cli"],
            &["midisplay", "daemon", "install-cli", "--target-dir", "/tmp/midisplay-bin"],
            &["midisplay", "daemon", "install-cli", "--target", "/tmp/midisplay-bin/midisplay"],
            &["midisplay", "daemon", "open-settings", "accessibility"],
            &["midisplay", "ui", "status"],
            &["midisplay", "--launch-ui", "ui", "open", "center"],
            &["midisplay", "ui", "close", "panel"],
            &["midisplay", "ui", "toggle", "audio"],
            &["midisplay", "ui", "quit"],
            &["midisplay", "ui", "preview-hud"],
            &["midisplay", "ui", "test-notice", "--title", "Hello", "--detail", "World"],
            &["midisplay", "config", "get", "ui.theme"],
            &["midisplay", "display", "brightness", "@cursor", "-10"],
            &["midisplay", "display", "forget", "smart:1", "--yes"],
            &["midisplay", "display", "handoff-cancel", "c1"],
            &["midisplay", "display", "ddc", "probe", "disp:1"],
            &["midisplay", "display", "ddc", "backend", "disp:1", "gamma"],
            &["midisplay", "display", "ddc", "inches", "disp:1", "27.0"],
            &["midisplay", "display", "ddc", "port-add", "disp:1", "--code", "15", "--label", "DP"],
            &["midisplay", "display", "ddc", "port-edit", "disp:1", "15", "--label", "DP1"],
            &["midisplay", "display", "ddc", "port-remove", "disp:1", "15"],
            &["midisplay", "display", "ddc", "port-reset", "disp:1"],
            &["midisplay", "display", "ddc", "learn", "disp:1", "17"],
            &["midisplay", "display", "ddc", "save-port", "disp:1", "17", "--label", "HDMI"],
            &["midisplay", "display", "ddc", "pull", "disp:1"],
            &["midisplay", "display", "adb", "scan"],
            &["midisplay", "display", "adb", "address", "smart:1", "192.168.1.50"],
            &["midisplay", "display", "adb", "test", "smart:1"],
            &["midisplay", "display", "adb", "bind", "smart:1", "192.168.1.50:5555"],
            &["midisplay", "display", "adb", "move", "smart:1", "smart:2"],
            &["midisplay", "display", "adb", "unbind", "smart:1", "--yes"],
            &["midisplay", "display", "adb", "enable", "smart:1"],
            &["midisplay", "display", "adb", "disable", "smart:1"],
            &["midisplay", "display", "adb", "restart", "smart:1"],
            &["midisplay", "display", "ble", "discover"],
            &["midisplay", "display", "ble", "stop-discover"],
            &["midisplay", "display", "ble", "pair", "smart:1", "--device-id", "A3F91C02", "--token-stdin"],
            &["midisplay", "display", "ble", "pair", "smart:1", "--device-id", "A3F91C02", "--token-file", "/tmp/tok"],
            &["midisplay", "display", "ble", "deploy", "smart:1"],
            &["midisplay", "display", "ble", "repair", "smart:1"],
            &["midisplay", "display", "ble", "enable", "smart:1"],
            &["midisplay", "display", "ble", "disable", "smart:1"],
            &["midisplay", "layout", "get"],
            &["midisplay", "layout", "move", "disp:1", "-120", "-40"],
            &["midisplay", "layout", "commit", "--pos", "disp:1=0,0", "--pos", "disp:2=597,-20"],
            &["midisplay", "layout", "undo"],
            &["midisplay", "layout", "seam-warp", "on"],
            &["midisplay", "layout", "calibrate", "start"],
            &["midisplay", "layout", "calibrate", "finish"],
            &["midisplay", "layout", "calibrate", "cancel"],
            &["midisplay", "topology", "get"],
            &["midisplay", "topology", "merge", "topo:1", "topo:2"],
            &["midisplay", "topology", "separate", "suspect:1"],
            &["midisplay", "topology", "split", "topo:grp:1"],
            &["midisplay", "topology", "wire", "topo:grp:1", "port:1", "mac"],
            &["midisplay", "topology", "activate", "topo:grp:1", "port:1", "--hardware"],
            &["midisplay", "topology", "activate", "topo:grp:1", "port:1", "--mark-only"],
            &["midisplay", "topology", "brightness", "topo:grp:1", "75"],
            &["midisplay", "topology", "port-add", "topo:grp:1", "--kind", "usbc", "--label", "USB-C"],
            &["midisplay", "topology", "port-label", "topo:grp:1", "port:1", "HDMI 1"],
            &["midisplay", "topology", "port-remove", "topo:grp:1", "port:1"],
            &["midisplay", "peer", "status"],
            &["midisplay", "peer", "scan"],
            &["midisplay", "peer", "connect", "192.168.1.99"],
            &["midisplay", "peer", "approve", "host:E5F60718"],
            &["midisplay", "peer", "reject", "host:E5F60718"],
            &["midisplay", "peer", "disconnect"],
            &["midisplay", "peer", "reconnect"],
            &["midisplay", "peer", "resume", "slot-1"],
            &["midisplay", "peer", "forget", "host:E5F60718", "--yes"],
            &["midisplay", "peer", "pull", "disp:1"],
            &["midisplay", "peer", "push", "disp:1", "--input", "hdmi1"],
            &["midisplay", "kvm", "status"],
            &["midisplay", "kvm", "crossing", "on"],
            &["midisplay", "kvm", "lock", "off"],
            &["midisplay", "kvm", "reclaim"],
            &["midisplay", "kvm", "focus-follow", "on"],
            &["midisplay", "kvm", "mouse-speed", "host:E5F60718", "120"],
            &["midisplay", "kvm", "focus", "host:E5F60718"],
            &["midisplay", "clipboard", "status"],
            &["midisplay", "clipboard", "sync", "on"],
            &["midisplay", "clipboard", "paste-dir", "/tmp/paste"],
            &["midisplay", "clipboard", "paste", "--dest", "/tmp/out"],
            &["midisplay", "clipboard", "discard"],
            &["midisplay", "clipboard", "history", "--limit", "5"],
            &["midisplay", "clipboard", "copy", "clip:1"],
            &["midisplay", "clipboard", "clear", "--yes"],
            &["midisplay", "transfer", "list", "--all"],
            &["midisplay", "transfer", "pause", "xfer:1"],
            &["midisplay", "transfer", "resume", "xfer:1"],
            &["midisplay", "transfer", "cancel", "xfer:1"],
            &["midisplay", "transfer", "dismiss", "xfer:1"],
            &["midisplay", "transfer", "reveal", "xfer:1"],
            &["midisplay", "audio", "status"],
            &["midisplay", "audio", "rescan"],
            &["midisplay", "audio", "calibrate", "audio:spk1"],
            &["midisplay", "audio", "route", "audio:host:mac", "audio:spk1", "on"],
            &["midisplay", "audio", "volume", "audio:spk1", "80"],
            &["midisplay", "audio", "mute", "audio:spk1", "on"],
            &["midisplay", "audio", "focus", "audio:spk1"],
            &["midisplay", "audio", "disconnect", "audio:spk1"],
            &["midisplay", "audio", "aec", "on"],
            &["midisplay", "audio", "keys", "on"],
            &["midisplay", "audio", "routing-mode", "follow_active_output"],
            &["midisplay", "audio", "offset", "audio:spk1", "-12.5"],
            &["midisplay", "hotkey", "list"],
            &["midisplay", "hotkey", "set", "kvm_toggle", "Ctrl+Cmd+K"],
            &["midisplay", "hotkey", "clear", "input_dp"],
            &["midisplay", "hotkey", "reset", "kvm_toggle"],
            &["midisplay", "diag", "report", "--display-compat"],
            &["midisplay", "diag", "export", "--out", "/tmp/diag.zip"],
            &["midisplay", "diag", "clear-logs", "--yes"],
            &["midisplay", "diag", "open-logs"],
            &["midisplay", "update", "check"],
            &["midisplay", "update", "status"],
            &["midisplay", "update", "install", "--yes"],
            &["midisplay", "update", "cancel"],
            &["midisplay", "agent", "status"],
            &["midisplay", "agent", "off"],
            &["midisplay", "agent", "pause"],
            &["midisplay", "agent", "revoke"],
            &["midisplay", "agent", "request-elevation", "observe"],
            &["midisplay", "agent", "request-elevation", "interactive"],
            &["midisplay", "agent", "request-resume"],
            &["midisplay", "agent", "audit", "export", "--out", "/tmp/audit.jsonl"],
            &["midisplay", "agent", "audit", "verify", "/tmp/audit.jsonl"],
            &["midisplay", "watch", "--topics", "display,ui", "--snapshot"],
        ];
        for argv in cases {
            build_cli()
                .try_get_matches_from(*argv)
                .unwrap_or_else(|e| panic!("failed to parse {argv:?}: {e}"));
        }
    }

    #[test]
    fn ble_pair_rejects_bare_token_flag_and_positional_secret() {
        let err1 = build_cli()
            .try_get_matches_from([
                "midisplay",
                "display",
                "ble",
                "pair",
                "smart:1",
                "--device-id",
                "A3F91C02",
                "--token",
                "leaked-secret",
            ])
            .unwrap_err();
        assert_eq!(err1.kind(), clap::error::ErrorKind::UnknownArgument);

        let err2 = build_cli()
            .try_get_matches_from([
                "midisplay",
                "display",
                "ble",
                "pair",
                "smart:1",
                "leaked-positional-secret",
                "--device-id",
                "A3F91C02",
            ])
            .unwrap_err();
        assert_eq!(err2.kind(), clap::error::ErrorKind::UnknownArgument);
    }

    #[test]
    fn resolution_spec_parser_handles_hidpi_and_mode_id() {
        assert_eq!(parse_resolution_spec("3840x2160@hidpi"), Some((3840, 2160, true)));
        assert_eq!(parse_resolution_spec("2560x1440"), Some((2560, 1440, false)));
        assert_eq!(parse_resolution_spec("mode-42"), None);
    }

    #[test]
    fn key_value_parser_handles_pairs_and_equals() {
        let a = "ui.theme=soft".to_owned();
        let b = "ui.emboss_depth".to_owned();
        let c = "64".to_owned();
        let d = "daemon.debug_logging=true".to_owned();
        let map = parse_key_value_pairs(&[&a, &b, &c, &d]).unwrap();
        assert_eq!(map["ui.theme"], json!("soft"));
        assert_eq!(map["ui.emboss_depth"], json!(64));
        assert_eq!(map["daemon.debug_logging"], json!(true));
    }

    #[test]
    fn config_migrate_accepts_bare_and_path_from_legacy_forms() {
        let m1 = build_cli()
            .try_get_matches_from(["midisplay", "config", "migrate", "--from-legacy"])
            .unwrap();
        let (_, cfg1) = m1.subcommand().unwrap();
        let (_, mig1) = cfg1.subcommand().unwrap();
        assert!(mig1.get_one::<PathBuf>("from-legacy").is_none());

        let m2 = build_cli()
            .try_get_matches_from(["midisplay", "config", "migrate", "--from-legacy", "--force"])
            .unwrap();
        let (_, cfg2) = m2.subcommand().unwrap();
        let (_, mig2) = cfg2.subcommand().unwrap();
        assert!(mig2.get_one::<PathBuf>("from-legacy").is_none());
        assert!(mig2.get_flag("force"));

        let m3 = build_cli()
            .try_get_matches_from([
                "midisplay",
                "config",
                "migrate",
                "--from-legacy",
                "/tmp/snap.json",
                "--force",
            ])
            .unwrap();
        let (_, cfg3) = m3.subcommand().unwrap();
        let (_, mig3) = cfg3.subcommand().unwrap();
        assert_eq!(
            mig3.get_one::<PathBuf>("from-legacy").map(PathBuf::as_path),
            Some(std::path::Path::new("/tmp/snap.json"))
        );
        assert!(mig3.get_flag("force"));
    }
}
