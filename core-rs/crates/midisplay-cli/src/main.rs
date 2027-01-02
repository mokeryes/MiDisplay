//! `midisplay` CLI entrypoint — Phase 1 core domains (`daemon`, `config`, `display`, `watch`).
//!
//! Zero links to `midisplay-runtime`, `midisplay-audio`, `midisplay-synergy`, or `gpui`.
//! Strictly non-blocking when stdin is not a TTY; enforces cooperative AI Agent routing
//! and never synthesizes `MD_INTENT_FLAG_USER_CONFIRMED` from `--yes`.

mod launcher;
mod output;

use clap::{Arg, ArgAction, ArgMatches, Command};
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
struct GlobalOpts {
    format: OutputFormat,
    config_dir: Option<PathBuf>,
    endpoint: Option<String>,
    timeout: Duration,
    no_autostart: bool,
    launch_ui: bool,
    yes: bool,
    dry_run: bool,
    actor: ActorRole,
    quiet: bool,
    verbose: bool,
    raw_format_arg: Option<String>,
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

fn connect_client(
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
        Some(("config", sub)) => run_config(opts, &paths, sub).map(Some),
        Some(("display", sub)) => run_display(opts, &paths, sub).map(Some),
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
        Some(("install-cli", args)) => {
            let target = args.get_one::<PathBuf>("target").map(PathBuf::as_path);
            install_cli_symlink(target)
        }
        _ => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "missing daemon subcommand",
        )),
    }
}

// ============================================================================
// Domain 2: config (online IPC OR offline advisory-locked fallback)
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
            if replace && !opts.dry_run && !opts.yes {
                return Err(RpcError::new(
                    ErrorCode::ConfirmationRequired,
                    "destructive `config import --replace` requires -y/--yes",
                ));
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
// Domain 3: display
// ============================================================================

fn run_display(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    let mut client = connect_client(opts, paths, true)?;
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
            let state = required_str(args, "state")?.to_ascii_lowercase();
            let on = match state.as_str() {
                "on" | "1" | "true" => true,
                "off" | "0" | "false" => false,
                _ => {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid power state '{state}' (expected 'on' or 'off')"),
                    ));
                }
            };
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
    client.call(method, params).map_err(|e| e.to_rpc_error())
}

// ============================================================================
// Domain 4: watch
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

fn required_str<'a>(args: &'a ArgMatches, name: &str) -> Result<&'a str, RpcError> {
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

fn build_cli() -> Command {
    Command::new("midisplay")
        .version(env!("CARGO_PKG_VERSION"))
        .about("MiDisplay headless engine & display control CLI")
        .subcommand_required(true)
        .arg_required_else_help(true)
        // Global options (§5.1)
        .arg(
            Arg::new("json")
                .long("json")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Emit machine-readable JSON envelope"),
        )
        .arg(
            Arg::new("format")
                .long("format")
                .global(true)
                .value_name("FMT")
                .help("Output format: table|json|jsonl|plain"),
        )
        .arg(
            Arg::new("config-dir")
                .long("config-dir")
                .global(true)
                .value_parser(clap::value_parser!(PathBuf))
                .value_name("DIR")
                .help("Override config & isolation directory (equivalent to MIDISPLAY_CONFIG_DIR)"),
        )
        .arg(
            Arg::new("endpoint")
                .long("endpoint")
                .global(true)
                .value_name("PATH")
                .help("Explicit Unix domain socket path or Windows Named Pipe"),
        )
        .arg(
            Arg::new("timeout")
                .long("timeout")
                .global(true)
                .value_parser(clap::value_parser!(u64))
                .default_value("10000")
                .value_name("MS")
                .help("Per-RPC timeout in milliseconds"),
        )
        .arg(
            Arg::new("no-autostart")
                .long("no-autostart")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Do not auto-start engine when stopped (exit 3 ENGINE_NOT_RUNNING)"),
        )
        .arg(
            Arg::new("launch-ui")
                .long("launch-ui")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Launch MiDisplayUI on demand for GUI-dependent commands"),
        )
        .arg(
            Arg::new("yes")
                .short('y')
                .long("yes")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Confirm destructive non-privilege operations (never elevates AgentGate)"),
        )
        .arg(
            Arg::new("dry-run")
                .long("dry-run")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Validate parameters and targets without mutating state"),
        )
        .arg(
            Arg::new("actor")
                .long("actor")
                .global(true)
                .value_name("ROLE")
                .help("Declare caller actor role: human|agent"),
        )
        .arg(
            Arg::new("quiet")
                .short('q')
                .long("quiet")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Suppress non-essential human output"),
        )
        .arg(
            Arg::new("verbose")
                .short('v')
                .long("verbose")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Emit IPC diagnostic logs to stderr"),
        )
        // Domain 1: daemon
        .subcommand(
            Command::new("daemon")
                .about("Manage the MiDisplay background engine")
                .subcommand_required(true)
                .subcommand(Command::new("status").about("Show engine runtime status"))
                .subcommand(
                    Command::new("start")
                        .about("Start the background engine safely")
                        .arg(
                            Arg::new("headless")
                                .long("headless")
                                .action(ArgAction::SetTrue)
                                .help("Start pure headless engine (--daemon)"),
                        )
                        .arg(
                            Arg::new("with-tray")
                                .long("with-tray")
                                .action(ArgAction::SetTrue)
                                .conflicts_with("headless")
                                .help("Start engine with desktop tray"),
                        )
                        .arg(
                            Arg::new("no-lan-bind")
                                .long("no-lan-bind")
                                .action(ArgAction::SetTrue)
                                .help("Skip binding LAN discovery/peer sockets (for isolated tests)"),
                        ),
                )
                .subcommand(
                    Command::new("stop")
                        .about("Gracefully stop the running engine")
                        .arg(
                            Arg::new("no-restore")
                                .long("no-restore")
                                .action(ArgAction::SetTrue)
                                .help("Do not restore soft-disabled displays on exit"),
                        ),
                )
                .subcommand(
                    Command::new("restart")
                        .about("Restart the background engine")
                        .arg(
                            Arg::new("headless")
                                .long("headless")
                                .action(ArgAction::SetTrue),
                        )
                        .arg(
                            Arg::new("with-tray")
                                .long("with-tray")
                                .action(ArgAction::SetTrue)
                                .conflicts_with("headless"),
                        )
                        .arg(
                            Arg::new("no-lan-bind")
                                .long("no-lan-bind")
                                .action(ArgAction::SetTrue),
                        ),
                )
                .subcommand(
                    Command::new("permissions")
                        .about("Inspect OS permissions (macOS TCC / Windows InputService)")
                        .arg(
                            Arg::new("refresh")
                                .long("refresh")
                                .action(ArgAction::SetTrue),
                        ),
                )
                .subcommand(
                    Command::new("install-cli")
                        .about("Install `midisplay` CLI symlink into PATH")
                        .arg(
                            Arg::new("target")
                                .long("target")
                                .value_parser(clap::value_parser!(PathBuf)),
                        ),
                ),
        )
        // Domain 2: config
        .subcommand(
            Command::new("config")
                .about("Inspect, edit, validate, and migrate Schema v1 configuration")
                .subcommand_required(true)
                .subcommand(Command::new("path").about("Show resolved 3-tier storage & IPC paths"))
                .subcommand(
                    Command::new("get")
                        .about("Get full configuration or a specific dotted key")
                        .arg(Arg::new("key").value_name("KEY")),
                )
                .subcommand(
                    Command::new("set")
                        .about("Set one or more config keys (<key> <val> or <key>=<val>)")
                        .arg(
                            Arg::new("entries")
                                .required(true)
                                .num_args(1..)
                                .allow_hyphen_values(true),
                        ),
                )
                .subcommand(
                    Command::new("unset")
                        .about("Reset keys to default or delete dynamic map entries")
                        .arg(Arg::new("keys").required(true).num_args(1..)),
                )
                .subcommand(
                    Command::new("validate")
                        .about("Validate config.toml (or a specified file)")
                        .arg(Arg::new("file").value_parser(clap::value_parser!(PathBuf))),
                )
                .subcommand(Command::new("reload").about("Force engine to reload config.toml from disk"))
                .subcommand(
                    Command::new("export")
                        .about("Export redacted config.toml as TOML or JSON")
                        .arg(
                            Arg::new("export-format")
                                .long("export-format")
                                .short('t')
                                .value_name("toml|json"),
                        ),
                )
                .subcommand(
                    Command::new("import")
                        .about("Import TOML or JSON configuration file")
                        .arg(
                            Arg::new("file")
                                .required(true)
                                .value_parser(clap::value_parser!(PathBuf)),
                        )
                        .arg(
                            Arg::new("replace")
                                .long("replace")
                                .action(ArgAction::SetTrue)
                                .help("Replace entire config instead of merging (requires --yes)"),
                        )
                        .arg(
                            Arg::new("import-format")
                                .long("import-format")
                                .value_name("toml|json"),
                        ),
                )
                .subcommand(
                    Command::new("migrate")
                        .about("Check or execute idempotent §2.5 legacy config migration")
                        .arg(
                            Arg::new("check")
                                .long("check")
                                .action(ArgAction::SetTrue)
                                .help("Dry-check migration without writing files"),
                        )
                        .arg(
                            Arg::new("from-legacy")
                                .long("from-legacy")
                                .num_args(0..=1)
                                .value_parser(clap::value_parser!(PathBuf))
                                .value_name("JSON_FILE")
                                .help("Migrate from live legacy store (bare --from-legacy) or exported legacy JSON file"),
                        )
                        .arg(
                            Arg::new("source")
                                .long("source")
                                .value_name("macos_defaults|windows_registry"),
                        )
                        .arg(
                            Arg::new("force")
                                .long("force")
                                .action(ArgAction::SetTrue)
                                .help("Re-run migration even if state.json.migration exists"),
                        ),
                ),
        )
        // Domain 3: display
        .subcommand(
            Command::new("display")
                .about("Inspect and control physical, smart, and DDC displays")
                .subcommand_required(true)
                .subcommand(Command::new("list").about("List all displays"))
                .subcommand(
                    Command::new("get")
                        .about("Inspect a single display by ID, alias, prefix, or @selector")
                        .arg(Arg::new("target").required(true)),
                )
                .subcommand(Command::new("refresh").about("Refresh display hardware state"))
                .subcommand(
                    Command::new("select")
                        .about("Select active display")
                        .arg(Arg::new("target").required(true)),
                )
                .subcommand(
                    Command::new("brightness")
                        .about("Set display brightness (0..100 or relative +N/-N)")
                        .arg(Arg::new("target").required(true))
                        .arg(
                            Arg::new("value")
                                .required(true)
                                .allow_hyphen_values(true),
                        ),
                )
                .subcommand(
                    Command::new("power")
                        .about("Turn display power on or off")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("state").required(true).value_name("on|off")),
                )
                .subcommand(Command::new("wake-all").about("Wake all soft-disabled displays"))
                .subcommand(
                    Command::new("input")
                        .about("Switch display input source (dp|hdmi1|hdmi2|usbc|vcp_code)")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("input").required(true))
                        .arg(
                            Arg::new("sync")
                                .long("sync")
                                .action(ArgAction::SetTrue)
                                .help("Synchronize input switch across linked displays"),
                        ),
                )
                .subcommand(
                    Command::new("picture")
                        .about("Set smart display picture mode (standard|game|movie)")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("mode").required(true)),
                )
                .subcommand(
                    Command::new("dimming")
                        .about("Set local dimming level (off|low|medium|high)")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("level").required(true)),
                )
                .subcommand(
                    Command::new("contrast")
                        .about("Set display contrast (0..100)")
                        .arg(Arg::new("target").required(true))
                        .arg(
                            Arg::new("value")
                                .required(true)
                                .value_parser(clap::value_parser!(u32)),
                        ),
                )
                .subcommand(
                    Command::new("rotation")
                        .about("Set display rotation (0|90|180|270)")
                        .arg(Arg::new("target").required(true))
                        .arg(
                            Arg::new("degrees")
                                .required(true)
                                .value_parser(clap::value_parser!(u16)),
                        ),
                )
                .subcommand(
                    Command::new("mode")
                        .about("Set display resolution/mode (mode_id or WxH[@hidpi])")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("spec").required(true)),
                )
                .subcommand(
                    Command::new("hz")
                        .about("Set display refresh rate in Hz")
                        .arg(Arg::new("target").required(true))
                        .arg(
                            Arg::new("rate")
                                .required(true)
                                .value_parser(clap::value_parser!(f64)),
                        ),
                )
                .subcommand(
                    Command::new("identify")
                        .about("Show physical display identification overlay")
                        .arg(Arg::new("target")),
                )
                .subcommand(
                    Command::new("rename")
                        .about("Assign a local display alias (1..16 chars)")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("name").required(true)),
                )
                .subcommand(
                    Command::new("port-host")
                        .about("Map a display port to mac|win|auto")
                        .arg(Arg::new("target").required(true))
                        .arg(Arg::new("port").required(true))
                        .arg(Arg::new("host").required(true)),
                )
                .subcommand(
                    Command::new("swap")
                        .about("Swap bindings between two displays")
                        .arg(Arg::new("target_a").required(true))
                        .arg(Arg::new("target_b").required(true)),
                )
                .subcommand(
                    Command::new("rebuild")
                        .about("Rebuild display topology")
                        .arg(Arg::new("target"))
                        .arg(
                            Arg::new("proxy")
                                .long("proxy")
                                .action(ArgAction::SetTrue)
                                .help("Proxy rebuild via connected peer"),
                        ),
                ),
        )
        // Domain 4: watch
        .subcommand(
            Command::new("watch")
                .about("Stream real-time engine events (NDJSON under --json)")
                .arg(
                    Arg::new("topics")
                        .long("topics")
                        .value_name("CSV")
                        .help("Comma-separated topic filter (default: all)"),
                )
                .arg(
                    Arg::new("snapshot")
                        .long("snapshot")
                        .action(ArgAction::SetTrue)
                        .help("Emit initial state.snapshot before streaming deltas"),
                ),
        )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cli_parses_all_phase1_domains_and_relative_negative_brightness() {
        let m = build_cli()
            .try_get_matches_from([
                "midisplay",
                "--json",
                "--no-autostart",
                "display",
                "brightness",
                "@cursor",
                "-10",
            ])
            .unwrap();
        assert!(m.get_flag("json"));
        assert!(m.get_flag("no-autostart"));
        let (_, d) = m.subcommand().unwrap();
        let (_, b) = d.subcommand().unwrap();
        assert_eq!(b.get_one::<String>("target").map(String::as_str), Some("@cursor"));
        assert_eq!(b.get_one::<String>("value").map(String::as_str), Some("-10"));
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
