//! Command dispatchers for Phase 2 CLI domains:
//! `ui`, extended `display` (`ddc`/`adb`/`ble`/`forget`/`handoff-cancel`),
//! `layout`, `topology`, `peer`, `kvm`, `clipboard`, `transfer`, `audio`,
//! `hotkey`, `diag`, `update`, and `agent` (§3.3, §4.2, §4.3, §5.2).

use crate::secrets::read_ble_token_secret;
use crate::{connect_client, required_str, GlobalOpts};
use clap::ArgMatches;
use midisplay_control::{
    is_valid_ui_surface, ErrorCode, RpcError, StoragePaths,
};
use serde_json::{json, Value};
use std::path::PathBuf;

/// Enforces non-interactive `--yes` confirmation for destructive non-privilege operations
/// (exit code `7 CONFIRMATION_REQUIRED`, never blocks on stdin).
pub fn require_yes(opts: &GlobalOpts, action_desc: &str) -> Result<(), RpcError> {
    if !opts.dry_run && !opts.yes {
        return Err(RpcError::new(
            ErrorCode::ConfirmationRequired,
            format!("destructive `{action_desc}` requires -y/--yes"),
        ));
    }
    Ok(())
}

/// Parses `"on"|"1"|"true"` -> `true` and `"off"|"0"|"false"` -> `false`.
pub fn parse_on_off(raw: &str, field: &str) -> Result<bool, RpcError> {
    match raw.trim().to_ascii_lowercase().as_str() {
        "on" | "1" | "true" => Ok(true),
        "off" | "0" | "false" => Ok(false),
        other => Err(RpcError::new(
            ErrorCode::InvalidParams,
            format!("invalid {field} value '{other}' (expected 'on' or 'off')"),
        )),
    }
}

fn send_rpc(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    allow_autostart: bool,
    method: &str,
    mut params: Value,
) -> Result<Value, RpcError> {
    if opts.dry_run {
        params["dry_run"] = json!(true);
    }
    if opts.launch_ui {
        params["launch_ui"] = json!(true);
    }
    let mut client = connect_client(opts, paths, allow_autostart)?;
    client.call(method, params).map_err(|e| e.to_rpc_error())
}

// ============================================================================
// Domain 2: ui
// ============================================================================

pub fn run_ui(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("ui.status", json!({})),
        Some(("open", args)) => {
            let surface = parse_optional_surface(args)?;
            ("ui.open", json!({ "surface": surface }))
        }
        Some(("close", args)) => {
            let surface = parse_optional_surface(args)?;
            ("ui.close", json!({ "surface": surface }))
        }
        Some(("toggle", args)) => {
            let surface = parse_optional_surface(args)?;
            ("ui.toggle", json!({ "surface": surface }))
        }
        Some(("quit", _)) => ("ui.quit", json!({})),
        Some(("preview-hud", _)) => ("ui.preview_hud", json!({})),
        Some(("test-notice", args)) => {
            let title = args.get_one::<String>("title").cloned();
            let detail = args.get_one::<String>("detail").cloned();
            let mut p = json!({});
            if let Some(t) = title {
                p["title"] = json!(t);
            }
            if let Some(d) = detail {
                p["detail"] = json!(d);
            }
            ("ui.test_notice", p)
        }
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing ui subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

fn parse_optional_surface(args: &ArgMatches) -> Result<Option<String>, RpcError> {
    let Some(raw) = args.get_one::<String>("surface") else {
        return Ok(None);
    };
    let s = raw.trim().to_ascii_lowercase();
    if !is_valid_ui_surface(&s) {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            format!("invalid ui surface '{s}' (expected panel|center|synergy|audio|preferences)"),
        ));
    }
    Ok(Some(s))
}

// ============================================================================
// Domain 4 (Phase 2 extensions): display ddc / adb / ble / forget / handoff-cancel
// ============================================================================

pub fn run_display_ddc(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("probe", args)) => (
            "display.probe_ddc",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("backend", args)) => {
            let target = required_str(args, "target")?;
            let backend = required_str(args, "backend")?.to_ascii_lowercase();
            if !matches!(backend.as_str(), "auto" | "gamma" | "alpha") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid DDC backend '{backend}' (expected auto|gamma|alpha)"),
                ));
            }
            (
                "display.set_backend",
                json!({ "target": target, "backend": backend }),
            )
        }
        Some(("inches", args)) => {
            let target = required_str(args, "target")?;
            let raw = required_str(args, "inches")?.trim();
            let inches_val = if raw.eq_ignore_ascii_case("auto") || raw.eq_ignore_ascii_case("clear")
            {
                Value::Null
            } else {
                let val: f64 = raw.parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid diagonal inches '{raw}' (expected 'auto' or 5.0..200.0)"),
                    )
                })?;
                if !val.is_finite() || !(5.0..=200.0).contains(&val) {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("diagonal inches {val} out of range 5.0..200.0"),
                    ));
                }
                json!(val)
            };
            (
                "display.set_inches",
                json!({ "target": target, "inches": inches_val }),
            )
        }
        Some(("port-add", args)) => {
            let target = required_str(args, "target")?;
            let opcode = *args.get_one::<u8>("opcode").unwrap_or(&0x60);
            let code = *args.get_one::<u16>("code").ok_or_else(|| {
                RpcError::new(ErrorCode::InvalidParams, "missing --code for ddc port-add")
            })?;
            let label = required_str(args, "label")?.trim();
            if label.is_empty() {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    "port label cannot be empty",
                ));
            }
            (
                "display.ddc_port_add",
                json!({
                    "target": target,
                    "opcode": opcode,
                    "code": code,
                    "label": label,
                }),
            )
        }
        Some(("port-edit", args)) => {
            let target = required_str(args, "target")?;
            let port = required_str(args, "port")?;
            let mut p = json!({ "target": target, "port": port });
            if let Some(&op) = args.get_one::<u8>("opcode") {
                p["opcode"] = json!(op);
            }
            if let Some(&code) = args.get_one::<u16>("code") {
                p["code"] = json!(code);
            }
            if let Some(label) = args.get_one::<String>("label") {
                p["label"] = json!(label.trim());
            }
            ("display.ddc_port_edit", p)
        }
        Some(("port-remove", args)) => (
            "display.ddc_port_remove",
            json!({
                "target": required_str(args, "target")?,
                "port": required_str(args, "port")?,
            }),
        ),
        Some(("port-reset", args)) => (
            "display.ddc_port_reset",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("learn", args)) => {
            let mut p = json!({
                "target": required_str(args, "target")?,
                "candidate": required_str(args, "candidate")?,
            });
            if let Some(&op) = args.get_one::<u8>("opcode") {
                p["opcode"] = json!(op);
            }
            ("display.ddc_learn", p)
        }
        Some(("save-port", args)) => {
            let mut p = json!({
                "target": required_str(args, "target")?,
                "candidate": required_str(args, "candidate")?,
            });
            if let Some(&op) = args.get_one::<u8>("opcode") {
                p["opcode"] = json!(op);
            }
            if let Some(label) = args.get_one::<String>("label") {
                p["label"] = json!(label.trim());
            }
            ("display.ddc_save_port", p)
        }
        Some(("pull", args)) => (
            "display.ddc_pull",
            json!({ "target": required_str(args, "target")? }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing display ddc subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

pub fn run_display_adb(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("scan", args)) => (
            "display.smart_scan",
            json!({ "target": args.get_one::<String>("target").map(String::as_str) }),
        ),
        Some(("address", args)) => (
            "display.adb_set_address",
            json!({
                "target": required_str(args, "target")?,
                "address": required_str(args, "address")?.trim(),
            }),
        ),
        Some(("test", args)) => (
            "display.adb_test",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("bind", args)) => (
            "display.adb_bind",
            json!({
                "target": required_str(args, "target")?,
                "address": required_str(args, "address")?.trim(),
            }),
        ),
        Some(("move", args)) => (
            "display.adb_move",
            json!({
                "from_target": required_str(args, "from_target")?,
                "to_target": required_str(args, "to_target")?,
            }),
        ),
        Some(("unbind", args)) => {
            require_yes(opts, "display adb unbind")?;
            (
                "display.adb_unbind",
                json!({ "target": required_str(args, "target")? }),
            )
        }
        Some(("enable", args)) => (
            "display.adb_set_enabled",
            json!({
                "target": required_str(args, "target")?,
                "enabled": true,
            }),
        ),
        Some(("disable", args)) => (
            "display.adb_set_enabled",
            json!({
                "target": required_str(args, "target")?,
                "enabled": false,
            }),
        ),
        Some(("restart", args)) => (
            "display.adb_restart",
            json!({ "target": required_str(args, "target")? }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing display adb subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

pub fn run_display_ble(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("discover", args)) => (
            "display.ble_discover",
            json!({ "target": args.get_one::<String>("target").map(String::as_str) }),
        ),
        Some(("stop-discover", args)) => (
            "display.ble_stop_discover",
            json!({ "target": args.get_one::<String>("target").map(String::as_str) }),
        ),
        Some(("pair", args)) => {
            let target = required_str(args, "target")?;
            let device_id = required_str(args, "device-id")?.trim().to_ascii_uppercase();
            if device_id.len() != 8 || !device_id.chars().all(|c| c.is_ascii_hexdigit()) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid --device-id '{device_id}' (expected 8 ASCII hex characters)"),
                ));
            }
            let from_stdin = args.get_flag("token-stdin");
            let token_file = args.get_one::<PathBuf>("token-file").map(PathBuf::as_path);
            let secret = read_ble_token_secret(from_stdin, token_file)?;
            let params = if opts.dry_run {
                // Never transmit plaintext secret on dry-run; only confirm token presence.
                json!({
                    "target": target,
                    "device_id": device_id,
                    "has_token": true,
                })
            } else {
                json!({
                    "target": target,
                    "device_id": device_id,
                    "token_secret": secret.as_str(),
                })
            };
            drop(secret);
            ("display.ble_pair", params)
        }
        Some(("deploy", args)) => (
            "display.ble_deploy",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("repair", args)) => (
            "display.ble_repair",
            json!({ "target": required_str(args, "target")? }),
        ),
        Some(("enable", args)) => (
            "display.ble_set_enabled",
            json!({
                "target": required_str(args, "target")?,
                "enabled": true,
            }),
        ),
        Some(("disable", args)) => (
            "display.ble_set_enabled",
            json!({
                "target": required_str(args, "target")?,
                "enabled": false,
            }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing display ble subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 5: layout
// ============================================================================

pub fn run_layout(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("get", _)) => ("layout.get", json!({})),
        Some(("move", args)) => {
            let target = required_str(args, "target")?;
            let dx = *args
                .get_one::<i32>("dx")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing dx offset"))?;
            let dy = *args
                .get_one::<i32>("dy")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing dy offset"))?;
            (
                "layout.move",
                json!({
                    "moves": [{ "id": target, "dx_mm": dx, "dy_mm": dy }]
                }),
            )
        }
        Some(("commit", args)) => {
            let mut raw_positions: Vec<&String> = args
                .get_many::<String>("pos")
                .map(|vals| vals.collect())
                .unwrap_or_default();
            if let Some(extra) = args.get_many::<String>("extra_pos") {
                raw_positions.extend(extra);
            }
            if raw_positions.is_empty() {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    "layout commit requires at least one --pos <target>=<x>,<y>",
                ));
            }
            let mut moves = Vec::with_capacity(raw_positions.len());
            for item in raw_positions {
                let (id, coords) = item.split_once('=').ok_or_else(|| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid --pos '{item}' (expected <target>=<x>,<y>)"),
                    )
                })?;
                let (x_str, y_str) = coords.split_once(',').ok_or_else(|| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid coordinates in --pos '{item}' (expected <x>,<y>)"),
                    )
                })?;
                let x_mm: i32 = x_str.trim().parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid x_mm coordinate '{x_str}' in --pos '{item}'"),
                    )
                })?;
                let y_mm: i32 = y_str.trim().parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid y_mm coordinate '{y_str}' in --pos '{item}'"),
                    )
                })?;
                let trimmed_id = id.trim();
                if trimmed_id.is_empty() {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("empty target ID in --pos '{item}'"),
                    ));
                }
                moves.push(json!({
                    "id": trimmed_id,
                    "x_mm": x_mm,
                    "y_mm": y_mm,
                }));
            }
            ("layout.commit", json!({ "moves": moves }))
        }
        Some(("undo", _)) => ("layout.undo", json!({})),
        Some(("seam-warp", args)) => {
            let enabled = parse_on_off(required_str(args, "state")?, "seam-warp")?;
            ("layout.set_seam_warp", json!({ "enabled": enabled }))
        }
        Some(("calibrate", cal)) => match cal.subcommand() {
            Some(("start", _)) => ("layout.calibrate_start", json!({})),
            Some(("finish", _)) => ("layout.calibrate_finish", json!({})),
            Some(("cancel", _)) => ("layout.calibrate_cancel", json!({})),
            _ => {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    "missing layout calibrate subcommand (start|finish|cancel)",
                ));
            }
        },
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing layout subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 6: topology
// ============================================================================

pub fn run_topology(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("get", _)) => ("topology.get", json!({})),
        Some(("merge", args)) => (
            "topology.merge",
            json!({
                "ids": [
                    required_str(args, "id1")?,
                    required_str(args, "id2")?,
                ]
            }),
        ),
        Some(("separate", args)) => (
            "topology.separate",
            json!({ "suspect_id": required_str(args, "suspect_id")? }),
        ),
        Some(("split", args)) => (
            "topology.split",
            json!({ "monitor_id": required_str(args, "monitor_id")? }),
        ),
        Some(("wire", args)) => {
            let host = required_str(args, "host")?.to_ascii_lowercase();
            if !matches!(host.as_str(), "mac" | "win" | "none") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid topology wire host '{host}' (expected mac|win|none)"),
                ));
            }
            (
                "topology.wire",
                json!({
                    "monitor_id": required_str(args, "monitor_id")?,
                    "port_id": required_str(args, "port_id")?,
                    "host": host,
                }),
            )
        }
        Some(("activate", args)) => {
            let mode = if args.get_flag("hardware") {
                "hardware"
            } else if args.get_flag("mark-only") {
                "mark_only"
            } else {
                "auto"
            };
            (
                "topology.activate",
                json!({
                    "monitor_id": required_str(args, "monitor_id")?,
                    "port_id": required_str(args, "port_id")?,
                    "mode": mode,
                }),
            )
        }
        Some(("brightness", args)) => {
            let value = *args.get_one::<u32>("value").ok_or_else(|| {
                RpcError::new(ErrorCode::InvalidParams, "missing brightness value")
            })?;
            if value > 100 {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("brightness {value} out of range 0..100"),
                ));
            }
            (
                "topology.set_brightness",
                json!({
                    "monitor_id": required_str(args, "monitor_id")?,
                    "value": value,
                }),
            )
        }
        Some(("port-add", args)) => {
            let kind = args
                .get_one::<String>("kind")
                .map(|s| s.trim().to_ascii_lowercase())
                .unwrap_or_else(|| "hdmi".to_owned());
            if !matches!(kind.as_str(), "hdmi" | "dp" | "usbc" | "other") {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("invalid port kind '{kind}' (expected hdmi|dp|usbc|other)"),
                ));
            }
            let mut p = json!({
                "monitor_id": required_str(args, "monitor_id")?,
                "kind": kind,
            });
            if let Some(label) = args.get_one::<String>("label") {
                p["label"] = json!(label.trim());
            }
            ("topology.port_add", p)
        }
        Some(("port-label", args)) => (
            "topology.port_label",
            json!({
                "monitor_id": required_str(args, "monitor_id")?,
                "port_id": required_str(args, "port_id")?,
                "label": required_str(args, "label")?.trim(),
            }),
        ),
        Some(("port-remove", args)) => (
            "topology.port_remove",
            json!({
                "monitor_id": required_str(args, "monitor_id")?,
                "port_id": required_str(args, "port_id")?,
            }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing topology subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 7: peer
// ============================================================================

pub fn run_peer(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("peer.status", json!({})),
        Some(("scan", _)) => ("peer.scan", json!({})),
        Some(("connect", args)) => {
            let target = required_str(args, "target")?.trim();
            let mut p = json!({ "target": target });
            if target.starts_with("host:")
                || (target.len() == 8 && target.chars().all(|c| c.is_ascii_hexdigit()))
            {
                p["host_id"] = json!(target);
            } else {
                p["address"] = json!(target);
            }
            ("peer.connect", p)
        }
        Some(("approve", args)) => (
            "peer.approve",
            json!({ "host_id": required_str(args, "host_id")? }),
        ),
        Some(("reject", args)) => (
            "peer.reject",
            json!({ "host_id": required_str(args, "host_id")? }),
        ),
        Some(("disconnect", args)) => (
            "peer.disconnect",
            json!({ "host_id": args.get_one::<String>("host_id").map(String::as_str) }),
        ),
        Some(("reconnect", args)) => (
            "peer.reconnect",
            json!({ "host_id": args.get_one::<String>("host_id").map(String::as_str) }),
        ),
        Some(("resume", args)) => (
            "peer.resume_slot",
            json!({ "slot": required_str(args, "slot")? }),
        ),
        Some(("forget", args)) => {
            require_yes(opts, "peer forget")?;
            (
                "peer.forget",
                json!({ "host_id": required_str(args, "host_id")? }),
            )
        }
        Some(("pull", args)) => (
            "peer.ddc_pull",
            json!({ "display_id": required_str(args, "display")? }),
        ),
        Some(("push", args)) => {
            let mut p = json!({ "display_id": required_str(args, "display")? });
            if let Some(input) = args.get_one::<String>("input") {
                if let Ok(code) = input.parse::<u16>() {
                    p["input"] = json!(code);
                } else {
                    p["input"] = json!(input.to_ascii_lowercase());
                }
            }
            ("peer.ddc_push", p)
        }
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing peer subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 8: kvm
// ============================================================================

pub fn run_kvm(opts: &GlobalOpts, paths: &StoragePaths, sub: &ArgMatches) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("kvm.status", json!({})),
        Some(("crossing", args)) => (
            "kvm.set_crossing",
            json!({ "enabled": parse_on_off(required_str(args, "state")?, "crossing")? }),
        ),
        Some(("lock", args)) => (
            "kvm.set_lock",
            json!({ "locked": parse_on_off(required_str(args, "state")?, "lock")? }),
        ),
        Some(("reclaim", _)) => ("kvm.reclaim", json!({})),
        Some(("focus-follow", args)) => (
            "kvm.set_focus_follow",
            json!({ "enabled": parse_on_off(required_str(args, "state")?, "focus-follow")? }),
        ),
        Some(("mouse-speed", args)) => {
            let peer_id = required_str(args, "peer")?;
            let percent = *args.get_one::<u32>("percent").ok_or_else(|| {
                RpcError::new(ErrorCode::InvalidParams, "missing mouse-speed percent")
            })?;
            if !(25..=200).contains(&percent) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("mouse-speed {percent} out of range 25..200"),
                ));
            }
            (
                "kvm.set_mouse_speed",
                json!({ "peer_id": peer_id, "percent": percent }),
            )
        }
        Some(("focus", args)) => (
            "kvm.focus_host",
            json!({ "host_id": required_str(args, "host_id")? }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing kvm subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 9: clipboard
// ============================================================================

pub fn run_clipboard(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("clipboard.status", json!({})),
        Some(("sync", args)) => (
            "clipboard.set_enabled",
            json!({ "enabled": parse_on_off(required_str(args, "state")?, "sync")? }),
        ),
        Some(("paste-dir", args)) => {
            if let Some(p) = args.get_one::<PathBuf>("path") {
                (
                    "clipboard.set_paste_dir",
                    json!({ "path": p.to_string_lossy() }),
                )
            } else {
                ("clipboard.status", json!({}))
            }
        }
        Some(("paste", args)) => {
            let dest = args
                .get_one::<PathBuf>("dest")
                .map(|p| p.to_string_lossy().into_owned());
            ("clipboard.paste_armed", json!({ "dest_dir": dest }))
        }
        Some(("discard", _)) => ("clipboard.discard_armed", json!({})),
        Some(("history", args)) => {
            let limit = args.get_one::<u32>("limit").copied();
            ("clipboard.history", json!({ "limit": limit }))
        }
        Some(("copy", args)) => (
            "clipboard.copy_item",
            json!({ "entry_id": required_str(args, "entry_id")? }),
        ),
        Some(("clear", _)) => {
            require_yes(opts, "clipboard clear")?;
            ("clipboard.clear_history", json!({}))
        }
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing clipboard subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 10: transfer
// ============================================================================

pub fn run_transfer(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("list", args)) => (
            "transfer.list",
            json!({ "include_finished": args.get_flag("all") }),
        ),
        Some(("pause", args)) => (
            "transfer.pause",
            json!({ "transfer_id": required_str(args, "id")? }),
        ),
        Some(("resume", args)) => (
            "transfer.resume",
            json!({ "transfer_id": required_str(args, "id")? }),
        ),
        Some(("cancel", args)) => (
            "transfer.cancel",
            json!({ "transfer_id": required_str(args, "id")? }),
        ),
        Some(("dismiss", args)) => (
            "transfer.dismiss",
            json!({ "transfer_id": required_str(args, "id")? }),
        ),
        Some(("reveal", args)) => (
            "transfer.reveal",
            json!({ "transfer_id": required_str(args, "id")? }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing transfer subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 11: audio
// ============================================================================

pub fn run_audio(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("audio.status", json!({})),
        Some(("rescan", _)) => ("audio.rescan", json!({})),
        Some(("calibrate", args)) => (
            "audio.calibrate",
            json!({ "endpoint_id": args.get_one::<String>("audio_endpoint").map(String::as_str) }),
        ),
        Some(("route", args)) => (
            "audio.set_route",
            json!({
                "source_id": required_str(args, "src")?,
                "target_id": required_str(args, "dst")?,
                "enabled": parse_on_off(required_str(args, "state")?, "route")?,
            }),
        ),
        Some(("volume", args)) => {
            let value = *args
                .get_one::<u32>("value")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing volume value"))?;
            if value > 100 {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("audio volume {value} out of range 0..100"),
                ));
            }
            (
                "audio.set_volume",
                json!({
                    "target_id": required_str(args, "target")?,
                    "volume": value,
                }),
            )
        }
        Some(("mute", args)) => (
            "audio.set_mute",
            json!({
                "target_id": required_str(args, "target")?,
                "muted": parse_on_off(required_str(args, "state")?, "mute")?,
            }),
        ),
        Some(("focus", args)) => (
            "audio.set_focus",
            json!({ "target_id": required_str(args, "audio_endpoint")? }),
        ),
        Some(("disconnect", args)) => (
            "audio.disconnect_output",
            json!({ "endpoint_id": required_str(args, "output")? }),
        ),
        Some(("aec", args)) => (
            "audio.set_options",
            json!({ "aec": parse_on_off(required_str(args, "state")?, "aec")? }),
        ),
        Some(("keys", args)) => (
            "audio.set_options",
            json!({ "capture_keys": parse_on_off(required_str(args, "state")?, "keys")? }),
        ),
        Some(("routing-mode", args)) => {
            let mode = required_str(args, "mode")?.trim().to_ascii_lowercase();
            if !matches!(
                mode.as_str(),
                "follow_active_output" | "always_cursor_monitor"
            ) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!(
                        "invalid routing-mode '{mode}' (expected follow_active_output|always_cursor_monitor)"
                    ),
                ));
            }
            ("audio.set_options", json!({ "routing_mode": mode }))
        }
        Some(("offset", args)) => {
            let endpoint_id = required_str(args, "audio_endpoint")?;
            let ms = *args
                .get_one::<f64>("ms")
                .ok_or_else(|| RpcError::new(ErrorCode::InvalidParams, "missing offset ms"))?;
            if !ms.is_finite() || !(-5000.0..=5000.0).contains(&ms) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("acoustic offset {ms}ms out of range -5000.0..=5000.0"),
                ));
            }
            (
                "audio.set_options",
                json!({
                    "endpoint_id": endpoint_id,
                    "offset_ms": ms,
                }),
            )
        }
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing audio subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 12: hotkey
// ============================================================================

pub fn run_hotkey(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("list", _)) => ("hotkey.list", json!({})),
        Some(("set", args)) => {
            let mut p = json!({
                "slot": required_str(args, "slot")?,
                "combo": required_str(args, "combo")?,
            });
            if let Some(target) = args.get_one::<String>("target") {
                p["target"] = json!(target);
            }
            ("hotkey.set", p)
        }
        Some(("clear", args)) => (
            "hotkey.clear",
            json!({ "slot": required_str(args, "slot")? }),
        ),
        Some(("reset", args)) => (
            "hotkey.reset",
            json!({ "slot": args.get_one::<String>("slot").map(String::as_str) }),
        ),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing hotkey subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 13: diag
// ============================================================================

pub fn run_diag(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("report", args)) => (
            "diag.report",
            json!({ "include_display_compat": args.get_flag("display-compat") }),
        ),
        Some(("export", args)) => {
            let out = args
                .get_one::<PathBuf>("out")
                .map(|p| p.to_string_lossy().into_owned());
            ("diag.export", json!({ "output_path": out }))
        }
        Some(("clear-logs", _)) => {
            require_yes(opts, "diag clear-logs")?;
            ("diag.clear_logs", json!({}))
        }
        Some(("open-logs", _)) => ("diag.open_logs", json!({})),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing diag subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 14: update
// ============================================================================

pub fn run_update(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("check", _)) => ("update.check", json!({})),
        Some(("status", _)) => ("update.status", json!({})),
        Some(("install", args)) => {
            require_yes(opts, "update install")?;
            (
                "update.install",
                json!({ "allow_cert_change": args.get_flag("allow-cert-change") }),
            )
        }
        Some(("cancel", _)) => ("update.cancel", json!({})),
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing update subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

// ============================================================================
// Domain 15: agent (STRICT §4.2: `--yes` NEVER synthesizes USER_CONFIRMED)
// ============================================================================

pub fn run_agent(
    opts: &GlobalOpts,
    paths: &StoragePaths,
    sub: &ArgMatches,
) -> Result<Value, RpcError> {
    let (method, params) = match sub.subcommand() {
        Some(("status", _)) => ("agent.status", json!({})),
        Some(("off", args)) => (
            "agent.set_off",
            json!({ "reason": args.get_one::<String>("reason").map(String::as_str) }),
        ),
        Some(("pause", args)) => (
            "agent.pause",
            json!({ "reason": args.get_one::<String>("reason").map(String::as_str) }),
        ),
        Some(("revoke", args)) => (
            "agent.revoke",
            json!({ "reason": args.get_one::<String>("reason").map(String::as_str) }),
        ),
        Some(("request-elevation", args)) => {
            let raw_level = required_str(args, "level")?.trim().to_ascii_lowercase();
            let target_level = match raw_level.as_str() {
                "observe" | "observe_only" => "observe_only",
                "interactive" => "interactive",
                other => {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        format!(
                            "invalid elevation level '{other}' (expected 'observe' or 'interactive')"
                        ),
                    ));
                }
            };
            // STRICT §4.2: NEVER honor `opts.yes` or emit `user_confirmed`!
            // Engine MUST perform out-of-band physical human verification.
            (
                "agent.request_elevation",
                json!({
                    "target_level": target_level,
                    "reason": args.get_one::<String>("reason").map(String::as_str),
                }),
            )
        }
        Some(("request-resume", args)) => {
            // STRICT §4.2: NEVER honor `opts.yes` or emit `user_confirmed`!
            (
                "agent.request_resume",
                json!({
                    "reason": args.get_one::<String>("reason").map(String::as_str),
                }),
            )
        }
        Some(("audit", audit_sub)) => match audit_sub.subcommand() {
            Some(("export", args)) => {
                let out = match args.get_one::<PathBuf>("out") {
                    Some(p) => {
                        let s = p.to_string_lossy();
                        if s.trim().is_empty() {
                            return Err(RpcError::new(
                                ErrorCode::InvalidParams,
                                "agent audit export --out path cannot be empty",
                            ));
                        }
                        Some(s.into_owned())
                    }
                    None => None,
                };
                ("agent.audit_export", json!({ "output_path": out }))
            }
            Some(("verify", args)) => {
                let file = match args.get_one::<PathBuf>("file") {
                    Some(p) => {
                        let s = p.to_string_lossy();
                        if s.trim().is_empty() {
                            return Err(RpcError::new(
                                ErrorCode::InvalidParams,
                                "agent audit verify file path cannot be empty",
                            ));
                        }
                        Some(s.into_owned())
                    }
                    None => None,
                };
                ("agent.audit_verify", json!({ "path": file }))
            }
            _ => {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    "missing agent audit subcommand (export|verify)",
                ));
            }
        },
        _ => {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "missing agent subcommand",
            ));
        }
    };
    send_rpc(opts, paths, true, method, params)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::cli::build_cli;

    #[test]
    fn agent_elevation_and_resume_param_builders_never_accept_or_emit_user_confirmed() {
        for argv in [
            &["midisplay", "--yes", "agent", "request-elevation", "observe"][..],
            &["midisplay", "--yes", "agent", "request-elevation", "interactive"][..],
            &["midisplay", "--yes", "agent", "request-resume"][..],
        ] {
            let matches = build_cli().try_get_matches_from(argv).unwrap();
            assert!(matches.get_flag("yes"));
            let (_, agent_sub) = matches.subcommand().unwrap();
            match agent_sub.subcommand() {
                Some(("request-elevation", args)) => {
                    let level = required_str(args, "level").unwrap();
                    assert!(matches!(level, "observe" | "interactive"));
                    assert!(args.try_get_one::<bool>("user-confirmed").is_err());
                }
                Some(("request-resume", args)) => {
                    assert!(args.try_get_one::<bool>("user-confirmed").is_err());
                }
                other => panic!("unexpected subcommand: {other:?}"),
            }
        }
    }
}
