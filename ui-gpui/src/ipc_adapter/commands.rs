//! Complete `live::Request` (`op`) + native interactive prompt (`text`/`text2`/`identify`/`moves`)
//! translator into canonical 16-domain JSON-RPC 2.0 calls (§3.3, §6.2).
//!
//! Zero duplicated hardware/engine logic: every UI command maps directly onto one canonical
//! JSON-RPC 2.0 method supported by both macOS and Windows headless service engines.

use super::handles::{AudioTrackKind, HandleRegistry, PeerEntryRef, TOPOLOGY_HANDLE_FLAG};
use midisplay_control::client::ControlClientError;
use midisplay_control::protocol::ErrorCode;
use midisplay_control::snapshot::{CanonicalStateSnapshot, DisplaySnapshot};
use serde::Deserialize;
use serde_json::{Value, json};

/// Incoming uplink command emitted by GPUI `live.rs` (`event 120`) or enriched by thin native
/// hosts (rename, BLE pairing token, ADB address, inches, DDC port edit, folder/save picker,
/// hotkey capture).
#[derive(Clone, Debug, Default, Deserialize)]
pub struct IncomingUiCommand {
    #[serde(default)]
    #[allow(dead_code)]
    pub version: u32,
    #[serde(default)]
    pub session: u32,
    #[serde(default)]
    pub generation: u32,
    #[serde(default)]
    pub key: u32,
    #[serde(default)]
    pub request: u64,
    pub op: String,
    #[serde(default)]
    pub value: u32,
    #[serde(default)]
    pub text: String,
    #[serde(default)]
    pub text2: String,
    #[serde(default)]
    pub identify: Option<Vec<IdentifyLabelInput>>,
    #[serde(default)]
    pub moves: Option<Vec<LayoutCommitMoveInput>>,
}

#[derive(Clone, Debug, Deserialize)]
pub struct IdentifyLabelInput {
    #[serde(default)]
    pub monitor: u32,
    #[serde(default)]
    pub screen: u32,
    #[serde(default)]
    pub number: usize,
    #[serde(default)]
    pub name: String,
}

#[derive(Clone, Debug, Deserialize)]
pub struct LayoutCommitMoveInput {
    pub id: u32,
    pub x: i32,
    pub y: i32,
}

/// Translated JSON-RPC call or immediate local acknowledgement.
#[derive(Clone, Debug, PartialEq)]
pub enum TranslatedRpc {
    /// Invoke a canonical JSON-RPC 2.0 method over `ControlSessionHandle`.
    Call {
        method: &'static str,
        params: Value,
        ack_on_ok: &'static str,
        refresh_snapshot: bool,
    },
    /// Acknowledge immediately without issuing an RPC (e.g. cancelled native modal).
    LocalAck { result: &'static str },
}

/// Translates an [`IncomingUiCommand`] into a canonical 16-domain JSON-RPC 2.0 call.
///
/// Returns `Err(<live_result_token>)` when a required handle or parameter cannot be resolved.
pub fn translate_command(
    cmd: &IncomingUiCommand,
    canonical: &CanonicalStateSnapshot,
    handles: &HandleRegistry,
) -> Result<TranslatedRpc, &'static str> {
    let op = cmd.op.as_str();
    let call = |method: &'static str, params: Value, ack_on_ok: &'static str, refresh: bool| {
        Ok(TranslatedRpc::Call {
            method,
            params,
            ack_on_ok,
            refresh_snapshot: refresh,
        })
    };

    match op {
        // ====================================================================
        // Local modal cancellations
        // ====================================================================
        "pref.cancelled" | "peer.stopKey" => Ok(TranslatedRpc::LocalAck { result: "ok" }),

        // ====================================================================
        // Display core commands
        // ====================================================================
        "select" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.select", json!({ "target": target }), "ok", true)
        }
        "refresh" => call("display.refresh", json!({}), "refresh", true),
        "all" => call("display.wake_all", json!({}), "ok", true),
        "light" => {
            let value = cmd.value.clamp(0, 100);
            if (cmd.key & TOPOLOGY_HANDLE_FLAG) != 0 {
                let mon_id = handles
                    .lookup_topo_monitor(cmd.key & !TOPOLOGY_HANDLE_FLAG)
                    .ok_or("stale")?;
                return call(
                    "topology.set_brightness",
                    json!({ "monitor_id": mon_id, "value": value }),
                    "ok",
                    false,
                );
            }
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.set_brightness",
                json!({ "target": target, "value": value }),
                "ok",
                false,
            )
        }
        "power" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.set_power",
                json!({ "target": target, "on": cmd.value != 0 }),
                "ok",
                true,
            )
        }
        "input" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let disp = find_display(canonical, target);
            let mut params = build_input_params(target, cmd.value, disp);
            if let Some(obj) = params.as_object_mut() {
                let sync = disp.is_some_and(|d| d.sync_input) || canonical.sync_input_switch;
                obj.insert("sync".into(), json!(sync));
            }
            call("display.set_input", params, "ok", true)
        }
        "picture" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let mode = match cmd.value {
                0 => "standard",
                1 => "game",
                2 => "movie",
                _ => return Err("denied"),
            };
            call(
                "display.set_picture",
                json!({ "target": target, "mode": mode }),
                "ok",
                true,
            )
        }
        "dimming" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let level = match cmd.value {
                0 => "off",
                1 => "low",
                2 => "medium",
                3 => "high",
                _ => return Err("denied"),
            };
            call(
                "display.set_dimming",
                json!({ "target": target, "level": level }),
                "ok",
                true,
            )
        }
        "contrast" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.set_contrast",
                json!({ "target": target, "value": cmd.value.min(100) }),
                "ok",
                false,
            )
        }
        "rotation" => {
            let target = resolve_display_id(cmd.key, handles)?;
            if !matches!(cmd.value, 0 | 90 | 180 | 270) {
                return Err("denied");
            }
            call(
                "display.set_rotation",
                json!({ "target": target, "degrees": cmd.value }),
                "ok",
                true,
            )
        }
        "displayMode" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let mode = handles
                .lookup_display_mode(cmd.key, cmd.value)
                .ok_or("stale")?;
            let mut p = json!({
                "target": target,
                "width": mode.width,
                "height": mode.height,
                "hidpi": mode.hidpi,
            });
            if !mode.id.is_empty() {
                p["mode_id"] = json!(mode.id);
            }
            call("display.set_mode", p, "ok", true)
        }
        "refreshRate" => {
            let target = resolve_display_id(cmd.key, handles)?;
            if cmd.value == 0 {
                return Err("denied");
            }
            call(
                "display.set_refresh_rate",
                json!({ "target": target, "hz": cmd.value }),
                "ok",
                true,
            )
        }
        "identify" => {
            let target = if cmd.key == 0 {
                None
            } else {
                Some(resolve_display_id(cmd.key, handles)?)
            };
            call("display.identify", json!({ "target": target }), "ok", false)
        }
        "profileName" => {
            let trimmed = cmd.text.trim();
            let count = trimmed.chars().count();
            if !(1..=16).contains(&count) {
                return Err("denied");
            }
            let target = if (cmd.key & TOPOLOGY_HANDLE_FLAG) != 0 {
                handles
                    .lookup_topo_monitor(cmd.key & !TOPOLOGY_HANDLE_FLAG)
                    .ok_or("stale")?
            } else {
                resolve_display_id(cmd.key, handles)?
            };
            call(
                "display.rename",
                json!({ "target": target, "name": trimmed }),
                "ok",
                true,
            )
        }
        "mac" | "win" | "auto" => {
            let target = resolve_display_id(cmd.key, handles)?;
            if cmd.value == 0 {
                return Err("denied");
            }
            let port_code = if cmd.value > 0xFFFF {
                cmd.value & 0xFFFF
            } else {
                cmd.value
            };
            call(
                "display.set_port_host",
                json!({ "target": target, "port": port_code, "host": op }),
                "ok",
                true,
            )
        }
        "swap" => {
            let target_a = resolve_display_id(cmd.key, handles)?;
            let target_b = canonical
                .displays
                .iter()
                .find(|d| d.id != target_a && (d.can_swap || (d.is_smart && d.is_physical)))
                .map(|d| d.id.as_str())
                .ok_or("denied")?;
            call(
                "display.swap_binding",
                json!({ "target_a": target_a, "target_b": target_b }),
                "ok",
                true,
            )
        }
        "rebuild" => {
            let target = if cmd.key == 0 {
                None
            } else {
                Some(resolve_display_id(cmd.key, handles)?)
            };
            call(
                "display.rebuild_topology",
                json!({ "target": target, "proxy_via_peer": false }),
                "ok",
                true,
            )
        }
        "sync" => call(
            "config.set",
            json!({
                "entries": { "displays.sync_input_switch": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),

        // ====================================================================
        // DDC/CI Display Tools
        // ====================================================================
        "probe" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.probe_ddc", json!({ "target": target }), "ok", true)
        }
        "backend" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let backend = match cmd.value {
                0 => "auto",
                1 => "gamma",
                2 => "alpha",
                _ => return Err("denied"),
            };
            call(
                "display.set_backend",
                json!({ "target": target, "backend": backend }),
                "ok",
                true,
            )
        }
        "inches" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let trimmed = cmd.text.trim();
            let inches_val = if trimmed.is_empty()
                || trimmed.eq_ignore_ascii_case("auto")
                || trimmed.eq_ignore_ascii_case("clear")
            {
                Value::Null
            } else {
                let parsed: f64 = trimmed.parse().map_err(|_| "denied")?;
                if !parsed.is_finite() || !(5.0..=200.0).contains(&parsed) {
                    return Err("denied");
                }
                json!(parsed)
            };
            call(
                "display.set_inches",
                json!({ "target": target, "inches": inches_val }),
                "ok",
                true,
            )
        }
        "portAdd" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let (opcode, code, label) = parse_ddc_port_add_input(&cmd.text).ok_or("denied")?;
            call(
                "display.ddc_port_add",
                json!({
                    "target": target,
                    "opcode": opcode,
                    "code": code,
                    "label": label,
                }),
                "ok",
                true,
            )
        }
        "portEdit" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
            let label = cmd.text.trim();
            if label.is_empty() {
                return Err("denied");
            }
            let mut p = json!({
                "target": target,
                "port": choice.id,
                "label": label,
            });
            if let Some(op_code) = choice.opcode {
                p["opcode"] = json!(op_code);
            }
            if let Some(code) = choice.code {
                p["code"] = json!(code);
            }
            call("display.ddc_port_edit", p, "ok", true)
        }
        "portRemove" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
            call(
                "display.ddc_port_remove",
                json!({ "target": target, "port": choice.id }),
                "ok",
                true,
            )
        }
        "portReset" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.ddc_port_reset",
                json!({ "target": target }),
                "ok",
                true,
            )
        }
        "learn" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
            let mut p = json!({ "target": target, "candidate": choice.id });
            if let Some(op_code) = choice.opcode {
                p["opcode"] = json!(op_code);
            }
            call("display.ddc_learn", p, "ok", true)
        }
        "savePort" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
            let mut p = json!({
                "target": target,
                "candidate": choice.id,
                "label": if cmd.text.trim().is_empty() { choice.label.as_str() } else { cmd.text.trim() },
            });
            if let Some(op_code) = choice.opcode {
                p["opcode"] = json!(op_code);
            }
            call("display.ddc_save_port", p, "ok", true)
        }
        "pull" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.ddc_pull", json!({ "target": target }), "ok", true)
        }

        // ====================================================================
        // Smart Display (ADB & BLE) Tools
        // ====================================================================
        "scan" => {
            let target = if cmd.key == 0 {
                None
            } else {
                Some(resolve_display_id(cmd.key, handles)?)
            };
            call("display.smart_scan", json!({ "target": target }), "ok", true)
        }
        "address" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let addr = cmd.text.trim();
            if addr.is_empty() {
                return Err("denied");
            }
            call(
                "display.adb_set_address",
                json!({ "target": target, "address": addr }),
                "ok",
                true,
            )
        }
        "test" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.adb_test", json!({ "target": target }), "ok", true)
        }
        "bind" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
            let address = if !choice.label.is_empty() {
                choice.label.as_str()
            } else {
                choice.id.as_str()
            };
            call(
                "display.adb_bind",
                json!({ "target": target, "address": address }),
                "ok",
                true,
            )
        }
        "move" => {
            let to_target = resolve_display_id(cmd.key, handles)?;
            let from_target = resolve_display_id(cmd.value, handles)?;
            call(
                "display.adb_move",
                json!({ "from_target": from_target, "to_target": to_target }),
                "ok",
                true,
            )
        }
        "unbind" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.adb_unbind", json!({ "target": target }), "ok", true)
        }
        "adb" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.adb_set_enabled",
                json!({ "target": target, "enabled": cmd.value != 0 }),
                "ok",
                true,
            )
        }
        "restart" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.adb_restart", json!({ "target": target }), "ok", true)
        }
        "permissions" => call(
            "daemon.open_permission_settings",
            json!({ "kind": "network" }),
            "ok",
            false,
        ),
        "discover" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let searching = find_display(canonical, target)
                .and_then(|d| d.smart.as_ref())
                .is_some_and(|s| s.ble_searching);
            if searching {
                call(
                    "display.ble_stop_discover",
                    json!({ "target": target }),
                    "ok",
                    true,
                )
            } else {
                call(
                    "display.ble_discover",
                    json!({ "target": target }),
                    "ok",
                    true,
                )
            }
        }
        "endDiscovery" => {
            let target = if cmd.key == 0 {
                None
            } else {
                handles.lookup_display(cmd.key)
            };
            call(
                "display.ble_stop_discover",
                json!({ "target": target }),
                "ok",
                true,
            )
        }
        "ble" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.ble_set_enabled",
                json!({ "target": target, "enabled": cmd.value != 0 }),
                "ok",
                true,
            )
        }
        "pair" => {
            let target = resolve_display_id(cmd.key, handles)?;
            let token_secret = cmd.text2.trim();
            if token_secret.is_empty() {
                return Err("denied");
            }
            let mut p = json!({
                "target": target,
                "token_secret": token_secret,
            });
            if cmd.value != 0 {
                let choice = handles.lookup_display_choice(cmd.value).ok_or("stale")?;
                p["peripheral_id"] = json!(choice.id);
                if !cmd.text.trim().is_empty() {
                    p["device_id"] = json!(cmd.text.trim().to_ascii_uppercase());
                }
            } else if !cmd.text.trim().is_empty() {
                p["device_id"] = json!(cmd.text.trim().to_ascii_uppercase());
            }
            call("display.ble_pair", p, "ok", true)
        }
        "deploy" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.ble_deploy", json!({ "target": target }), "ok", true)
        }
        "repair" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call("display.ble_repair", json!({ "target": target }), "ok", true)
        }
        "forget" => {
            let target = resolve_display_id(cmd.key, handles)?;
            call(
                "display.smart_forget",
                json!({ "target": target }),
                "ok",
                true,
            )
        }
        "report" => call(
            "diag.report",
            json!({ "include_display_compat": true }),
            "copied",
            false,
        ),

        // ====================================================================
        // Out-of-band Hardware Handoff
        // ====================================================================
        "hw.input" => {
            let target = handles.lookup_hardware_panel(cmd.key).ok_or("stale")?;
            let input = smart_code_to_input_value(cmd.value);
            call(
                "display.set_input",
                json!({ "target": target, "input": input, "sync": false }),
                "ok",
                true,
            )
        }
        "hw.rebuild" => {
            let target = handles.lookup_hardware_panel(cmd.key).ok_or("stale")?;
            let input = smart_code_to_input_value(cmd.value);
            call(
                "display.rebuild_topology",
                json!({ "target": target, "proxy_via_peer": true, "input": input }),
                "ok",
                true,
            )
        }
        "hw.cancel" => {
            let cancel_id = if cmd.key == 0 {
                None
            } else {
                Some(handles.lookup_hardware_cancel(cmd.key).ok_or("stale")?)
            };
            call(
                "display.handoff_cancel",
                json!({ "cancel_id": cancel_id }),
                "ok",
                true,
            )
        }

        // ====================================================================
        // Spatial Layout & Optical Calibration
        // ====================================================================
        "layout.identify" => {
            let mut targets = Vec::new();
            if let Some(labels) = &cmd.identify {
                for item in labels {
                    let resolved_id = if item.monitor != 0 {
                        handles.lookup_topo_monitor(item.monitor)
                    } else if item.screen != 0 {
                        handles.lookup_display(item.screen)
                    } else {
                        None
                    };
                    if let Some(id) = resolved_id {
                        targets.push(json!({
                            "id": id,
                            "number": item.number,
                            "name": item.name,
                        }));
                    }
                }
            }
            call("display.identify", json!({ "targets": targets }), "ok", false)
        }
        "layout.warp" => call(
            "layout.set_seam_warp",
            json!({ "enabled": cmd.value != 0 }),
            "ok",
            true,
        ),
        "layout.start" => call("layout.calibrate_start", json!({}), "ok", true),
        "layout.finish" => call("layout.calibrate_finish", json!({}), "ok", true),
        "layout.cancel" => call("layout.calibrate_cancel", json!({}), "ok", true),
        "layout.undo" => call("layout.undo", json!({}), "ok", true),
        "layout.commit" => {
            let raw_moves = cmd.moves.as_deref().ok_or("layoutDenied")?;
            if raw_moves.is_empty() {
                return Err("layoutDenied");
            }
            let mut moves = Vec::with_capacity(raw_moves.len());
            for m in raw_moves {
                let tile_id = handles.lookup_layout_tile(m.id).ok_or("stale")?;
                moves.push(json!({
                    "id": tile_id,
                    "x_mm": m.x,
                    "y_mm": m.y,
                }));
            }
            call("layout.commit", json!({ "moves": moves }), "ok", true)
        }
        "layout.move" => {
            let tile_id = handles.lookup_layout_tile(cmd.key).ok_or("stale")?;
            let dx_mm = (((cmd.value >> 16) & 0xFFFF) as u16 as i16) as i32;
            let dy_mm = ((cmd.value & 0xFFFF) as u16 as i16) as i32;
            call(
                "layout.move",
                json!({ "moves": [{ "id": tile_id, "dx_mm": dx_mm, "dy_mm": dy_mm }] }),
                "ok",
                true,
            )
        }

        // ====================================================================
        // Physical Topology Graph
        // ====================================================================
        "layout.topo.merge" => {
            if cmd.value == 0 {
                let suspect_id = handles.lookup_topo_suspect(cmd.key).ok_or("layoutDenied")?;
                let member_ids: Vec<&str> = canonical
                    .topology
                    .as_ref()
                    .map(|t| {
                        t.monitors
                            .iter()
                            .filter(|m| m.suspect_group_id.as_deref() == Some(suspect_id))
                            .map(|m| m.id.as_str())
                            .collect()
                    })
                    .unwrap_or_default();
                call(
                    "topology.merge",
                    json!({ "ids": member_ids, "suspect_id": suspect_id }),
                    "ok",
                    true,
                )
            } else {
                let mon_a = handles.lookup_topo_monitor(cmd.key).ok_or("layoutDenied")?;
                let mon_b = handles.lookup_topo_monitor(cmd.value).ok_or("layoutDenied")?;
                call(
                    "topology.merge",
                    json!({ "ids": [mon_a, mon_b] }),
                    "ok",
                    true,
                )
            }
        }
        "layout.topo.separate" => {
            let suspect_id = handles.lookup_topo_suspect(cmd.key).ok_or("layoutDenied")?;
            call(
                "topology.separate",
                json!({ "suspect_id": suspect_id }),
                "ok",
                true,
            )
        }
        "layout.topo.split" => {
            let mon_id = handles.lookup_topo_monitor(cmd.key).ok_or("layoutDenied")?;
            call(
                "topology.split",
                json!({ "monitor_id": mon_id }),
                "ok",
                true,
            )
        }
        "layout.topo.wire" => {
            let port_ref = handles.lookup_topo_port(cmd.key).ok_or("layoutDenied")?;
            let host = match cmd.value {
                0 => "win",
                1 => "mac",
                0xFFFF => "none",
                _ => return Err("layoutDenied"),
            };
            call(
                "topology.wire",
                json!({
                    "monitor_id": port_ref.monitor_id,
                    "port_id": port_ref.port_id,
                    "host": host,
                }),
                "ok",
                true,
            )
        }
        "layout.topo.activate" => {
            let port_ref = handles.lookup_topo_port(cmd.key).ok_or("layoutDenied")?;
            let mode = match cmd.value {
                1 => "hardware",
                2 => "mark_only",
                _ => return Err("layoutDenied"),
            };
            call(
                "topology.activate",
                json!({
                    "monitor_id": port_ref.monitor_id,
                    "port_id": port_ref.port_id,
                    "mode": mode,
                }),
                "ok",
                true,
            )
        }
        "layout.topo.light" => {
            let mon_id = handles.lookup_topo_monitor(cmd.key).ok_or("denied")?;
            call(
                "topology.set_brightness",
                json!({ "monitor_id": mon_id, "value": cmd.value.min(100) }),
                "ok",
                false,
            )
        }
        "layout.topo.portLabel" => {
            let port_ref = handles.lookup_topo_port(cmd.key).ok_or("layoutDenied")?;
            let label = if cmd.value == 0 {
                let t = cmd.text.trim();
                if t.is_empty() {
                    return Err("layoutDenied");
                }
                t
            } else {
                match cmd.value {
                    3 => "USB-C",
                    4 => "HDMI 1",
                    5 => "HDMI 2",
                    6 => "DP 1",
                    7 => "DP 2",
                    _ => return Err("layoutDenied"),
                }
            };
            call(
                "topology.port_label",
                json!({
                    "monitor_id": port_ref.monitor_id,
                    "port_id": port_ref.port_id,
                    "label": label,
                }),
                "ok",
                true,
            )
        }
        "layout.topo.portAdd" => {
            let mon_id = handles.lookup_topo_monitor(cmd.key).ok_or("layoutDenied")?;
            let kind = match cmd.value {
                1 => "hdmi",
                2 => "dp",
                3 => "usbc",
                _ => "other",
            };
            call(
                "topology.port_add",
                json!({ "monitor_id": mon_id, "kind": kind }),
                "ok",
                true,
            )
        }
        "layout.topo.portRemove" => {
            let port_ref = handles.lookup_topo_port(cmd.key).ok_or("layoutDenied")?;
            call(
                "topology.port_remove",
                json!({
                    "monitor_id": port_ref.monitor_id,
                    "port_id": port_ref.port_id,
                }),
                "ok",
                true,
            )
        }

        // ====================================================================
        // Peer Collaboration, Software KVM, Clipboard & File Transfers
        // ====================================================================
        "peer.scan" => call("peer.scan", json!({}), "ok", true),
        "peer.manual" => {
            let addr = cmd.text.trim();
            if addr.is_empty() {
                return Err("denied");
            }
            call(
                "peer.connect",
                json!({ "target": addr, "address": addr }),
                "ok",
                true,
            )
        }
        "peer.network" => call(
            "daemon.open_permission_settings",
            json!({ "kind": "network" }),
            "ok",
            false,
        ),
        "peer.connect" => {
            let entry = handles.lookup_peer_entry(cmd.value).ok_or("stale")?;
            let params = match entry {
                PeerEntryRef::NearbyPeer { host_id, address } => {
                    let mut p = json!({ "target": host_id, "host_id": host_id });
                    if let Some(addr) = address {
                        p["address"] = json!(addr);
                    }
                    p
                }
                PeerEntryRef::ActivePeer { host_id }
                | PeerEntryRef::TrustedSlot { host_id, .. } => {
                    json!({ "target": host_id, "host_id": host_id })
                }
                _ => return Err("denied"),
            };
            call("peer.connect", params, "ok", true)
        }
        "peer.approve" => {
            let host_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::PendingRequest { host_id } => host_id.as_str(),
                _ => return Err("denied"),
            };
            call("peer.approve", json!({ "host_id": host_id }), "ok", true)
        }
        "peer.reject" => {
            let host_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::PendingRequest { host_id } => host_id.as_str(),
                _ => return Err("denied"),
            };
            call("peer.reject", json!({ "host_id": host_id }), "ok", true)
        }
        "peer.disconnect" => {
            let host_id = handles.lookup_peer_entry(cmd.value).and_then(|e| match e {
                PeerEntryRef::ActivePeer { host_id } => Some(host_id.as_str()),
                _ => None,
            });
            call("peer.disconnect", json!({ "host_id": host_id }), "ok", true)
        }
        "peer.reconnect" => {
            let host_id = handles.lookup_peer_entry(cmd.value).and_then(|e| match e {
                PeerEntryRef::ActivePeer { host_id } => Some(host_id.as_str()),
                _ => None,
            });
            call("peer.reconnect", json!({ "host_id": host_id }), "ok", true)
        }
        "peer.resumeSlot" => {
            let slot = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::TrustedSlot { slot_id, .. } => slot_id.as_str(),
                _ => return Err("denied"),
            };
            call("peer.resume_slot", json!({ "slot": slot }), "ok", true)
        }
        "peer.forget" => {
            let host_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::TrustedSlot { host_id, .. }
                | PeerEntryRef::ActivePeer { host_id } => host_id.as_str(),
                _ => return Err("denied"),
            };
            call("peer.forget", json!({ "host_id": host_id }), "ok", true)
        }
        "peer.pull" => {
            let display_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::RelayDisplay { display_id } => display_id.as_str(),
                _ => return Err("denied"),
            };
            call(
                "peer.ddc_pull",
                json!({ "display_id": display_id }),
                "ok",
                true,
            )
        }
        "peer.push" => {
            let display_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::RelayDisplay { display_id } => display_id.as_str(),
                _ => return Err("denied"),
            };
            call(
                "peer.ddc_push",
                json!({ "display_id": display_id }),
                "ok",
                true,
            )
        }
        "peer.cross" => {
            let currently_on = canonical.kvm.enabled && !canonical.kvm.locked;
            call(
                "kvm.set_crossing",
                json!({ "enabled": !currently_on }),
                "ok",
                true,
            )
        }
        "peer.lock" => call("kvm.set_lock", json!({ "locked": true }), "ok", true),
        "peer.unlock" => call("kvm.set_lock", json!({ "locked": false }), "ok", true),
        "peer.reclaim" => call("kvm.reclaim", json!({}), "ok", true),
        "peer.follow" => call(
            "kvm.set_focus_follow",
            json!({ "enabled": !canonical.kvm.switch_focus_follow }),
            "ok",
            true,
        ),
        "peer.mouse_speed" => {
            let percent = cmd.value.clamp(25, 200);
            let peer_id = canonical
                .peer
                .active
                .first()
                .map(|p| p.id.as_str())
                .unwrap_or("active");
            call(
                "kvm.set_mouse_speed",
                json!({ "peer_id": peer_id, "percent": percent }),
                "ok",
                false,
            )
        }
        "peer.resetKey" => call(
            "hotkey.reset",
            json!({ "slot": "kvm_toggle" }),
            "ok",
            true,
        ),
        "peer.record" => {
            let combo = cmd.text.trim();
            if combo.is_empty() {
                return Err("denied");
            }
            call(
                "hotkey.set",
                json!({ "slot": "kvm_toggle", "combo": combo }),
                "ok",
                true,
            )
        }
        "peer.check" => call("daemon.permissions", json!({ "refresh": true }), "ok", true),
        "peer.permission" => {
            let kind = if canonical.platform.eq_ignore_ascii_case("windows") || cfg!(windows) {
                "input_service"
            } else {
                "accessibility"
            };
            call(
                "daemon.open_permission_settings",
                json!({ "kind": kind }),
                "ok",
                false,
            )
        }
        "peer.sync" => call(
            "clipboard.set_enabled",
            json!({ "enabled": !canonical.clipboard.enabled }),
            "ok",
            true,
        ),
        "peer.paste" => call("clipboard.paste_armed", json!({}), "ok", true),
        "peer.discard" => call("clipboard.discard_armed", json!({}), "ok", true),
        "peer.open" => call(
            "clipboard.open_paste_dir",
            json!({ "path": canonical.clipboard.default_paste_directory }),
            "ok",
            false,
        ),
        "peer.choose" => {
            let path = cmd.text.trim();
            if path.is_empty() {
                return Err("denied");
            }
            call(
                "clipboard.set_paste_dir",
                json!({ "path": path }),
                "ok",
                true,
            )
        }
        "peer.copy" => {
            let entry_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::ClipboardItem { entry_id } => entry_id.as_str(),
                _ => return Err("denied"),
            };
            call(
                "clipboard.copy_item",
                json!({ "entry_id": entry_id }),
                "ok",
                false,
            )
        }
        "peer.clear" => call("clipboard.clear_history", json!({}), "ok", true),
        "peer.pause" | "peer.resume" | "peer.cancel" | "peer.dismiss" | "peer.reveal" => {
            let transfer_id = match handles.lookup_peer_entry(cmd.value).ok_or("stale")? {
                PeerEntryRef::TransferItem { transfer_id } => transfer_id.as_str(),
                _ => return Err("denied"),
            };
            let method = match op {
                "peer.pause" => "transfer.pause",
                "peer.resume" => "transfer.resume",
                "peer.cancel" => "transfer.cancel",
                "peer.dismiss" => "transfer.dismiss",
                _ => "transfer.reveal",
            };
            let refresh = op != "peer.reveal";
            call(method, json!({ "transfer_id": transfer_id }), "ok", refresh)
        }

        // ====================================================================
        // Cross-Device Audio Mixer
        // ====================================================================
        "audio.dial" => call(
            "audio.set_options",
            json!({ "view_mode": if cmd.value == 1 { "dial" } else { "matrix" } }),
            "ok",
            true,
        ),
        "audio.aec" => call(
            "audio.set_options",
            json!({ "aec": cmd.value != 0 }),
            "ok",
            true,
        ),
        "audio.keys" => call(
            "audio.set_options",
            json!({ "capture_keys": cmd.value != 0 }),
            "ok",
            true,
        ),
        "audio.show" => call(
            "audio.set_options",
            json!({ "show_in_panel": cmd.value != 0 }),
            "ok",
            true,
        ),
        "audio.rescan" => call("audio.rescan", json!({}), "ok", true),
        "audio.calibrate" => {
            let endpoint_id = if cmd.key == 0 {
                None
            } else {
                Some(handles.lookup_audio_track(cmd.key).ok_or("stale")?.id.as_str())
            };
            call(
                "audio.calibrate",
                json!({ "endpoint_id": endpoint_id }),
                "ok",
                true,
            )
        }
        "audio.disconnect" => {
            let endpoint_id = handles.lookup_audio_track(cmd.key).ok_or("stale")?.id.as_str();
            call(
                "audio.disconnect_output",
                json!({ "endpoint_id": endpoint_id }),
                "ok",
                true,
            )
        }
        "audio.focus" => {
            let target_id = handles.lookup_audio_track(cmd.key).ok_or("stale")?.id.as_str();
            call("audio.set_focus", json!({ "target_id": target_id }), "ok", true)
        }
        "audio.route" | "audio.enable" => {
            let target = handles.lookup_audio_track(cmd.key).ok_or("stale")?;
            let host = handles.lookup_audio_track(cmd.value).ok_or("stale")?;
            if host.kind != AudioTrackKind::Host {
                return Err("denied");
            }
            let enabled = if op == "audio.enable" {
                true
            } else {
                let slot = host.host_index.map(|i| (i as u32).min(1)).unwrap_or(0);
                (target.route_bits & (1u32 << slot)) == 0
            };
            // Canonical audio flow direction (§3.3):
            // - Output: host -> output (`source_id = host, target_id = output`)
            // - Input/mic: mic -> host (`source_id = mic, target_id = host`)
            let (source_id, target_id) = match target.kind {
                AudioTrackKind::Output => (host.id.as_str(), target.id.as_str()),
                AudioTrackKind::Input => (target.id.as_str(), host.id.as_str()),
                AudioTrackKind::Host => return Err("denied"),
            };
            call(
                "audio.set_route",
                json!({
                    "source_id": source_id,
                    "target_id": target_id,
                    "enabled": enabled,
                }),
                "ok",
                true,
            )
        }
        "audio.volume" => {
            let target = handles.lookup_audio_track(cmd.key).ok_or("stale")?;
            let volume = if target.kind == AudioTrackKind::Host {
                cmd.value.clamp(1, 100)
            } else {
                cmd.value.min(100)
            };
            call(
                "audio.set_volume",
                json!({ "target_id": target.id, "volume": volume }),
                "ok",
                false,
            )
        }
        "audio.mute" => {
            let target = handles.lookup_audio_track(cmd.key).ok_or("stale")?;
            call(
                "audio.set_mute",
                json!({ "target_id": target.id, "muted": !target.muted }),
                "ok",
                true,
            )
        }
        "audio.master" => {
            let audio = canonical.audio.as_ref().ok_or("denied")?;
            let target_id = if audio.master.id.is_empty() {
                "audio:master"
            } else {
                audio.master.id.as_str()
            };
            call(
                "audio.set_mute",
                json!({ "target_id": target_id, "muted": !audio.master.muted }),
                "ok",
                true,
            )
        }

        // ====================================================================
        // Preferences, Permissions, Diagnostics, Updater & Previews
        // ====================================================================
        "pref.refresh" => call("daemon.permissions", json!({ "refresh": true }), "ok", true),
        "pref.login" => call(
            "config.set",
            json!({
                "entries": { "daemon.launch_at_login": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.approval" => call(
            "daemon.open_permission_settings",
            json!({ "kind": "login_approval" }),
            "ok",
            false,
        ),
        "pref.dock" => call(
            "config.set",
            json!({
                "entries": { "ui.show_dock_icon": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.brightness" => call(
            "config.set",
            json!({
                "entries": { "hotkeys.capture_brightness_keys": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.target" => {
            let target_id = handles.lookup_brightness_target(cmd.value).ok_or("stale")?;
            call(
                "config.set",
                json!({
                    "entries": { "hotkeys.brightness_key_target": target_id },
                    "dry_run": false,
                }),
                "ok",
                true,
            )
        }
        "pref.recordBrightnessUp" | "pref.recordBrightnessDown" => {
            let combo = cmd.text.trim();
            if combo.is_empty() {
                return Err("denied");
            }
            let slot = if op == "pref.recordBrightnessUp" {
                "brightness_up"
            } else {
                "brightness_down"
            };
            call(
                "hotkey.set",
                json!({ "slot": slot, "combo": combo }),
                "ok",
                true,
            )
        }
        "pref.clearBrightnessUp" | "pref.clearBrightnessDown" => {
            let slot = if op == "pref.clearBrightnessUp" {
                "brightness_up"
            } else {
                "brightness_down"
            };
            call("hotkey.clear", json!({ "slot": slot }), "ok", true)
        }
        "pref.hud" => call(
            "config.set",
            json!({
                "entries": { "ui.show_hud": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.files" => call(
            "config.set",
            json!({
                "entries": { "ui.notify_files": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.devices" => call(
            "config.set",
            json!({
                "entries": { "ui.notify_devices": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.access" => {
            let kind = if canonical.platform.eq_ignore_ascii_case("windows") || cfg!(windows) {
                "input_service"
            } else {
                "accessibility"
            };
            call(
                "daemon.open_permission_settings",
                json!({ "kind": kind }),
                "ok",
                false,
            )
        }
        "pref.bluetooth" => call(
            "daemon.open_permission_settings",
            json!({ "kind": "bluetooth" }),
            "ok",
            false,
        ),
        "pref.network" => call(
            "daemon.open_permission_settings",
            json!({ "kind": "network" }),
            "ok",
            false,
        ),
        "pref.debug" => call(
            "config.set",
            json!({
                "entries": { "daemon.debug_logging": cmd.value != 0 },
                "dry_run": false,
            }),
            "ok",
            true,
        ),
        "pref.logs" => call("diag.open_logs", json!({}), "ok", false),
        "pref.export" => {
            let path = cmd.text.trim();
            call(
                "diag.export",
                json!({ "output_path": if path.is_empty() { Value::Null } else { json!(path) } }),
                "ok",
                true,
            )
        }
        "pref.clear" => call("diag.clear_logs", json!({}), "ok", true),
        "pref.check" => call("update.check", json!({}), "ok", true),
        "pref.install" => call(
            "update.install",
            json!({ "allow_cert_change": false }),
            "ok",
            true,
        ),
        "pref.cancel" => call("update.cancel", json!({}), "ok", true),
        "pref.preview" => call("ui.preview_hud", json!({}), "ok", false),
        "pref.test" => call("ui.test_notice", json!({}), "ok", false),

        _ => Err("denied"),
    }
}

/// Maps a JSON-RPC response or [`ControlClientError`] to the exact `live.rs::State::ack_error` token.
pub fn map_rpc_outcome_to_ack_result(
    op: &str,
    ack_on_ok: &'static str,
    outcome: &Result<Value, ControlClientError>,
) -> &'static str {
    match outcome {
        Ok(val) => {
            if let Some(custom) = val.get("gpui_result").and_then(Value::as_str) {
                if let Some(known) = normalize_known_ack_token(custom) {
                    return known;
                }
            }
            ack_on_ok
        }
        Err(ControlClientError::Timeout(_)) => "unconfirmed",
        Err(ControlClientError::Rpc(err)) => match err.error_code() {
            ErrorCode::Conflict => {
                if op == "power" {
                    "protected"
                } else if op.starts_with("layout.") {
                    "layoutDenied"
                } else {
                    "denied"
                }
            }
            ErrorCode::StaleRevision => "stale",
            ErrorCode::PeerUnavailable => {
                if op == "layout.identify" {
                    "identifyPeerUnavailable"
                } else {
                    "denied"
                }
            }
            ErrorCode::HardwareFailed => {
                if err.message.contains("switchUnavailable")
                    || err
                        .data
                        .as_ref()
                        .and_then(|d| d.details.as_ref())
                        .and_then(|v| v.get("gpui_result"))
                        .and_then(Value::as_str)
                        == Some("switchUnavailable")
                {
                    "switchUnavailable"
                } else {
                    "denied"
                }
            }
            ErrorCode::Cancelled => "ok",
            ErrorCode::Timeout => "unconfirmed",
            _ => {
                if op.starts_with("layout.") {
                    "layoutDenied"
                } else {
                    "denied"
                }
            }
        },
        Err(_) => "denied",
    }
}

fn normalize_known_ack_token(raw: &str) -> Option<&'static str> {
    match raw {
        "ok" => Some("ok"),
        "software" => Some("software"),
        "restore" => Some("restore"),
        "switchUnavailable" => Some("switchUnavailable"),
        "refresh" => Some("refresh"),
        "copied" => Some("copied"),
        "blind" => Some("blind"),
        "protected" => Some("protected"),
        "mismatch" => Some("mismatch"),
        "layoutDenied" => Some("layoutDenied"),
        "identifyPeerUnavailable" => Some("identifyPeerUnavailable"),
        "stale" => Some("stale"),
        "unconfirmed" => Some("unconfirmed"),
        "denied" => Some("denied"),
        _ => None,
    }
}

fn resolve_display_id<'a>(key: u32, handles: &'a HandleRegistry) -> Result<&'a str, &'static str> {
    if key == 0 {
        return Err("stale");
    }
    handles.lookup_display(key).ok_or("stale")
}

fn find_display<'a>(
    canonical: &'a CanonicalStateSnapshot,
    id: &str,
) -> Option<&'a DisplaySnapshot> {
    canonical.displays.iter().find(|d| d.id == id)
}

fn smart_code_to_input_value(code: u32) -> Value {
    match code {
        23 => json!("hdmi1"),
        24 => json!("hdmi2"),
        29 => json!("dp"),
        30 => json!("usbc"),
        other => json!(other),
    }
}

fn build_input_params(target: &str, packed_value: u32, disp: Option<&DisplaySnapshot>) -> Value {
    let is_smart = disp.is_some_and(|d| d.is_smart);
    if is_smart && packed_value <= 0xFFFF {
        return json!({
            "target": target,
            "input": smart_code_to_input_value(packed_value),
        });
    }
    if packed_value > 0xFFFF {
        let opcode = ((packed_value >> 16) & 0xFF) as u8;
        let code = (packed_value & 0xFFFF) as u16;
        return json!({
            "target": target,
            "input": code,
            "opcode": opcode,
        });
    }
    json!({
        "target": target,
        "input": packed_value,
    })
}

/// Parses DDC custom port add prompt text:
/// - `"USB-C=0x1B"` or `"HDMI 1 = 17"` -> `(0x60, code, label)`
/// - `"0xF4:0x1B"` or `"USB-C=0xF4:0x1B"` -> `(opcode, code, label)`
/// - `"0x11"` or `"17"` -> `(0x60, 17, "0x11")`
fn parse_ddc_port_add_input(raw: &str) -> Option<(u8, u16, String)> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    let (label_opt, code_part) = if let Some((lhs, rhs)) = trimmed.split_once('=') {
        (Some(lhs.trim()), rhs.trim())
    } else {
        (None, trimmed)
    };
    let (opcode, code) = if let Some((op_s, code_s)) = code_part.split_once(':') {
        let op = parse_u16_hex_or_dec(op_s.trim())?;
        if op == 0 || op > 0xFF {
            return None;
        }
        let c = parse_u16_hex_or_dec(code_s.trim())?;
        (op as u8, c)
    } else {
        let c = parse_u16_hex_or_dec(code_part)?;
        (0x60u8, c)
    };
    if code == 0 {
        return None;
    }
    let label = label_opt
        .filter(|s| !s.is_empty())
        .map(ToOwned::to_owned)
        .unwrap_or_else(|| format!("0x{code:02X}"));
    Some((opcode, code, label))
}

fn parse_u16_hex_or_dec(s: &str) -> Option<u16> {
    if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        u16::from_str_radix(hex, 16).ok()
    } else {
        s.parse::<u16>().ok()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ipc_adapter::projector::IpcProjector;
    use midisplay_control::protocol::RpcError;
    use midisplay_control::snapshot::{
        AudioSnapshot, AudioTrackSnapshot, ClipboardHistoryItemSnapshot, ClipboardSnapshot,
        DisplayChoiceSnapshot, DisplayDdcToolsSnapshot, DisplayModeSnapshot, DisplayPortSnapshot,
        DisplaySmartToolsSnapshot, HardwareHandoffSnapshot, HardwarePanelSnapshot, KvmSnapshot,
        LabeledTargetSnapshot, LayoutSnapshot, LayoutTileSnapshot, PeerDeviceSnapshot,
        PeerRelayDisplaySnapshot, PeerSnapshot, PreferencesSnapshot, TopologyHostSnapshot,
        TopologyMonitorSnapshot, TopologyPortSnapshot, TopologySnapshot, TransferItemSnapshot,
        TransferSnapshot,
    };

    fn fixture_projector() -> IpcProjector {
        let mut p = IpcProjector::new(1);
        let snap = CanonicalStateSnapshot {
            platform: "macos".into(),
            displays: vec![
                DisplaySnapshot {
                    id: "disp:smart:1".into(),
                    name: "Mi 27".into(),
                    kind: "smart".into(),
                    is_physical: true,
                    is_smart: true,
                    is_online: true,
                    is_connected: true,
                    can_swap: true,
                    ports: vec![DisplayPortSnapshot {
                        code: 29,
                        opcode: 0x60,
                        label: "DP".into(),
                        host: "mac".into(),
                        active: true,
                        detected: true,
                    }],
                    modes: vec![DisplayModeSnapshot {
                        id: "3840x2160@hidpi".into(),
                        width: 1920,
                        height: 1080,
                        pixel_width: 3840,
                        pixel_height: 2160,
                        hidpi: true,
                        rates_hz: vec![60, 144],
                        active: true,
                    }],
                    smart: Some(DisplaySmartToolsSnapshot {
                        adb_enabled: true,
                        adb_address: "192.168.1.50:5555".into(),
                        discovered_addresses: vec![DisplayChoiceSnapshot {
                            id: "192.168.1.60:5555".into(),
                            label: "192.168.1.60:5555".into(),
                            ..Default::default()
                        }],
                        discovered_ble_devices: vec![DisplayChoiceSnapshot {
                            id: "ble-periph-1".into(),
                            label: "MiMonitor BLE".into(),
                            ..Default::default()
                        }],
                        ..Default::default()
                    }),
                    ..Default::default()
                },
                DisplaySnapshot {
                    id: "disp:ddc:2".into(),
                    name: "Dell".into(),
                    kind: "external".into(),
                    is_physical: true,
                    is_ddc: true,
                    is_online: true,
                    can_swap: true,
                    ddc: Some(DisplayDdcToolsSnapshot {
                        custom_ports: vec![DisplayChoiceSnapshot {
                            id: "0x60:17".into(),
                            label: "HDMI 1".into(),
                            opcode: Some(0x60),
                            code: Some(17),
                            anchored_local: false,
                        }],
                        learn_candidates: vec![DisplayChoiceSnapshot {
                            id: "0x60:18".into(),
                            label: "HDMI 2".into(),
                            opcode: Some(0x60),
                            code: Some(18),
                            anchored_local: false,
                        }],
                        ..Default::default()
                    }),
                    ..Default::default()
                },
            ],
            hardware: Some(HardwareHandoffSnapshot {
                panels: vec![HardwarePanelSnapshot {
                    id: "smart:panel-1".into(),
                    name: "Mi 27".into(),
                    input_code: 29,
                    online: true,
                    ports: vec![23, 29],
                    rebuild_ports: vec![29],
                }],
                busy: true,
                cancel_id: Some("handoff-7".into()),
                rebuild_supported: true,
                ..Default::default()
            }),
            layout: Some(LayoutSnapshot {
                tiles: vec![LayoutTileSnapshot {
                    id: "disp:smart:1".into(),
                    name: "Mi 27".into(),
                    host_id: "host:MAC".into(),
                    host_index: 1,
                    x_mm: 0,
                    y_mm: 0,
                    w_mm: 597,
                    h_mm: 336,
                }],
                ..Default::default()
            }),
            topology: Some(TopologySnapshot {
                monitors: vec![
                    TopologyMonitorSnapshot {
                        id: "topo:grp:1".into(),
                        display_id: Some("disp:smart:1".into()),
                        name: "Mi 27".into(),
                        suspect_group_id: Some("suspect:9".into()),
                        ports: vec![TopologyPortSnapshot {
                            id: "port:1:dp".into(),
                            label: "DP".into(),
                            kind: "dp".into(),
                            host: "mac".into(),
                            confirmed: true,
                            active: true,
                            detected: true,
                            can_activate: true,
                        }],
                        ..Default::default()
                    },
                    TopologyMonitorSnapshot {
                        id: "topo:ep:win:2".into(),
                        name: "Mi 27".into(),
                        suspect_group_id: Some("suspect:9".into()),
                        ..Default::default()
                    },
                ],
                hosts: vec![TopologyHostSnapshot {
                    id: "host:MAC".into(),
                    host_index: 1,
                    name: "Mac".into(),
                    local: true,
                    online: true,
                }],
                ..Default::default()
            }),
            peer: PeerSnapshot {
                connected: true,
                active: vec![PeerDeviceSnapshot {
                    id: "host:WIN1".into(),
                    name: "Win PC".into(),
                    connected: true,
                    ..Default::default()
                }],
                nearby: vec![PeerDeviceSnapshot {
                    id: "host:WIN2".into(),
                    name: "Nearby".into(),
                    address: Some("192.168.1.99".into()),
                    ..Default::default()
                }],
                trusted: vec![PeerDeviceSnapshot {
                    id: "slot-1".into(),
                    device_id: Some("host:WIN1".into()),
                    name: "Win PC".into(),
                    ..Default::default()
                }],
                pending_requests: vec![PeerDeviceSnapshot {
                    id: "host:NEW1".into(),
                    name: "New Mac".into(),
                    ..Default::default()
                }],
                relay_displays: vec![PeerRelayDisplaySnapshot {
                    id: "disp:ddc:2".into(),
                    title: "Dell".into(),
                    ..Default::default()
                }],
                ..Default::default()
            },
            kvm: KvmSnapshot {
                enabled: true,
                locked: false,
                switch_focus_follow: false,
                ..Default::default()
            },
            clipboard: ClipboardSnapshot {
                enabled: true,
                default_paste_directory: "/tmp/paste".into(),
                history: vec![ClipboardHistoryItemSnapshot {
                    id: "clip:42".into(),
                    title: "hello".into(),
                    kind: "text".into(),
                    actions: vec!["copy".into()],
                    ..Default::default()
                }],
                ..Default::default()
            },
            transfer: TransferSnapshot {
                active: vec![TransferItemSnapshot {
                    id: "xfer:99".into(),
                    title: "archive.zip".into(),
                    direction: "receive".into(),
                    state: "active".into(),
                    progress_percent: Some(50),
                    actions: vec!["pause".into(), "cancel".into()],
                    ..Default::default()
                }],
                ..Default::default()
            },
            audio: Some(AudioSnapshot {
                hosts: vec![AudioTrackSnapshot {
                    id: "audio:host:mac".into(),
                    name: "Mac".into(),
                    volume: 100,
                    host_index: Some(1),
                    ..Default::default()
                }],
                outputs: vec![AudioTrackSnapshot {
                    id: "audio:spk:1".into(),
                    name: "Speaker".into(),
                    volume: 60,
                    route_bits: 2,
                    muted: false,
                    ..Default::default()
                }],
                inputs: vec![AudioTrackSnapshot {
                    id: "audio:mic:1".into(),
                    name: "Mac Mic".into(),
                    icon: "mic".into(),
                    volume: 80,
                    route_bits: 0,
                    muted: false,
                    ..Default::default()
                }],
                master: AudioTrackSnapshot {
                    id: "audio:master".into(),
                    name: "主音量".into(),
                    volume: 60,
                    muted: false,
                    ..Default::default()
                },
                ..Default::default()
            }),
            preferences: PreferencesSnapshot {
                brightness_targets: vec![LabeledTargetSnapshot {
                    id: "cursor".into(),
                    label: "跟随鼠标".into(),
                }],
                selected_brightness_target_id: "cursor".into(),
                ..Default::default()
            },
            ..Default::default()
        };
        p.apply_full_snapshot(snap, false);
        p.project(0, "").unwrap();
        p
    }

    #[test]
    fn translates_display_topology_audio_peer_and_prompt_commands_accurately() {
        let p = fixture_projector();
        let h = p.handles();
        let c = p.canonical();

        let smart_key = h.lookup_display_handle("disp:smart:1").unwrap();
        let ddc_key = h.lookup_display_handle("disp:ddc:2").unwrap();
        let topo_mon_id = h.lookup_topo_monitor_handle("topo:grp:1").unwrap();
        let topo_port_id = h.topo_ports.lookup_handle("topo:grp:1\u{1f}port:1:dp").unwrap();
        let suspect_id = h.topo_suspects.lookup_handle("suspect:9").unwrap();
        let tile_id = h.layout_tiles.lookup_handle("disp:smart:1").unwrap();
        let host_audio_id = h.audio_tracks.lookup_handle("h:audio:host:mac").unwrap();
        let spk_audio_id = h.audio_tracks.lookup_handle("o:audio:spk:1").unwrap();
        let mic_audio_id = h.audio_tracks.lookup_handle("i:audio:mic:1").unwrap();
        let clip_id = h.peer_entries.lookup_handle("clip:clip:42").unwrap();
        let xfer_id = h.peer_entries.lookup_handle("xfer:xfer:99").unwrap();
        let hw_panel_id = h.hardware_panels.lookup_handle("smart:panel-1").unwrap();
        let hw_cancel_id = h.hardware_cancels.lookup_handle("handoff-7").unwrap();

        // Brightness + detached topology brightness
        let res = translate_command(
            &IncomingUiCommand { op: "light".into(), key: smart_key, value: 85, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res,
            TranslatedRpc::Call {
                method: "display.set_brightness",
                params: json!({"target": "disp:smart:1", "value": 85}),
                ack_on_ok: "ok",
                refresh_snapshot: false,
            }
        );

        let res_topo_light = translate_command(
            &IncomingUiCommand {
                op: "light".into(),
                key: topo_mon_id | TOPOLOGY_HANDLE_FLAG,
                value: 66,
                ..Default::default()
            },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_topo_light,
            TranslatedRpc::Call {
                method: "topology.set_brightness",
                params: json!({"monitor_id": "topo:grp:1", "value": 66}),
                ack_on_ok: "ok",
                refresh_snapshot: false,
            }
        );

        // Detached topology rename via TOPOLOGY_HANDLE_FLAG
        let res_rename = translate_command(
            &IncomingUiCommand {
                op: "profileName".into(),
                key: topo_mon_id | TOPOLOGY_HANDLE_FLAG,
                text: "工作主屏".into(),
                ..Default::default()
            },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_rename,
            TranslatedRpc::Call {
                method: "display.rename",
                params: json!({"target": "topo:grp:1", "name": "工作主屏"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Smart input vs DDC packed VCP input
        let res_smart_in = translate_command(
            &IncomingUiCommand { op: "input".into(), key: smart_key, value: 29, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_smart_in,
            TranslatedRpc::Call {
                method: "display.set_input",
                params: json!({"target": "disp:smart:1", "input": "dp", "sync": false}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_ddc_in = translate_command(
            &IncomingUiCommand { op: "input".into(), key: ddc_key, value: (0x60 << 16) | 17, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_ddc_in,
            TranslatedRpc::Call {
                method: "display.set_input",
                params: json!({"target": "disp:ddc:2", "input": 17, "opcode": 0x60, "sync": false}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Layout move unpacks signed 16-bit (dx_mm, dy_mm) deltas per canonical schema
        let pack = |dx: i16, dy: i16| -> u32 { ((dx as u16 as u32) << 16) | (dy as u16 as u32) };
        let res_move_pos = translate_command(
            &IncomingUiCommand {
                op: "layout.move".into(),
                key: tile_id,
                value: pack(120, -45),
                ..Default::default()
            },
            c,
            h,
        )
        .unwrap();
        assert_eq!(
            res_move_pos,
            TranslatedRpc::Call {
                method: "layout.move",
                params: json!({"moves": [{"id": "disp:smart:1", "dx_mm": 120, "dy_mm": -45}]}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );
        let res_move_neg = translate_command(
            &IncomingUiCommand {
                op: "layout.move".into(),
                key: tile_id,
                value: pack(-320, 18),
                ..Default::default()
            },
            c,
            h,
        )
        .unwrap();
        assert_eq!(
            res_move_neg,
            TranslatedRpc::Call {
                method: "layout.move",
                params: json!({"moves": [{"id": "disp:smart:1", "dx_mm": -320, "dy_mm": 18}]}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Layout commit & identify
        let res_commit = translate_command(
            &IncomingUiCommand {
                op: "layout.commit".into(),
                moves: Some(vec![LayoutCommitMoveInput { id: tile_id, x: 100, y: -20 }]),
                ..Default::default()
            },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_commit,
            TranslatedRpc::Call {
                method: "layout.commit",
                params: json!({"moves": [{"id": "disp:smart:1", "x_mm": 100, "y_mm": -20}]}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_identify = translate_command(
            &IncomingUiCommand {
                op: "layout.identify".into(),
                identify: Some(vec![IdentifyLabelInput {
                    monitor: topo_mon_id,
                    screen: smart_key,
                    number: 1,
                    name: "Mi 27".into(),
                }]),
                ..Default::default()
            },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_identify,
            TranslatedRpc::Call {
                method: "display.identify",
                params: json!({"targets": [{"id": "topo:grp:1", "number": 1, "name": "Mi 27"}]}),
                ack_on_ok: "ok",
                refresh_snapshot: false,
            }
        );

        // Topology suspect merge, port wire, port activate, portLabel preset & custom
        let res_merge = translate_command(
            &IncomingUiCommand { op: "layout.topo.merge".into(), key: suspect_id, value: 0, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_merge,
            TranslatedRpc::Call {
                method: "topology.merge",
                params: json!({"ids": ["topo:grp:1", "topo:ep:win:2"], "suspect_id": "suspect:9"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_wire = translate_command(
            &IncomingUiCommand { op: "layout.topo.wire".into(), key: topo_port_id, value: 0xFFFF, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_wire,
            TranslatedRpc::Call {
                method: "topology.wire",
                params: json!({"monitor_id": "topo:grp:1", "port_id": "port:1:dp", "host": "none"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_lbl = translate_command(
            &IncomingUiCommand { op: "layout.topo.portLabel".into(), key: topo_port_id, value: 0, text: "USB-C 1".into(), ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_lbl,
            TranslatedRpc::Call {
                method: "topology.port_label",
                params: json!({"monitor_id": "topo:grp:1", "port_id": "port:1:dp", "label": "USB-C 1"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Audio route toggle:
        // - Output (`host -> output`): bit 1 currently set -> toggles to false
        // - Input/mic (`mic -> host`): bit 1 currently clear -> toggles to true
        let res_route_out = translate_command(
            &IncomingUiCommand { op: "audio.route".into(), key: spk_audio_id, value: host_audio_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_route_out,
            TranslatedRpc::Call {
                method: "audio.set_route",
                params: json!({"source_id": "audio:host:mac", "target_id": "audio:spk:1", "enabled": false}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_route_mic = translate_command(
            &IncomingUiCommand { op: "audio.route".into(), key: mic_audio_id, value: host_audio_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_route_mic,
            TranslatedRpc::Call {
                method: "audio.set_route",
                params: json!({"source_id": "audio:mic:1", "target_id": "audio:host:mac", "enabled": true}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        let res_enable_mic = translate_command(
            &IncomingUiCommand { op: "audio.enable".into(), key: mic_audio_id, value: host_audio_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_enable_mic,
            TranslatedRpc::Call {
                method: "audio.set_route",
                params: json!({"source_id": "audio:mic:1", "target_id": "audio:host:mac", "enabled": true}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Clipboard copy & Transfer pause
        let res_copy = translate_command(
            &IncomingUiCommand { op: "peer.copy".into(), value: clip_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_copy,
            TranslatedRpc::Call {
                method: "clipboard.copy_item",
                params: json!({"entry_id": "clip:42"}),
                ack_on_ok: "ok",
                refresh_snapshot: false,
            }
        );

        let res_pause = translate_command(
            &IncomingUiCommand { op: "peer.pause".into(), value: xfer_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_pause,
            TranslatedRpc::Call {
                method: "transfer.pause",
                params: json!({"transfer_id": "xfer:99"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Hardware handoff + cancel
        let res_hw = translate_command(
            &IncomingUiCommand { op: "hw.rebuild".into(), key: hw_panel_id, value: 29, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_hw,
            TranslatedRpc::Call {
                method: "display.rebuild_topology",
                params: json!({"target": "smart:panel-1", "proxy_via_peer": true, "input": "dp"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );
        let res_cancel = translate_command(
            &IncomingUiCommand { op: "hw.cancel".into(), key: hw_cancel_id, ..Default::default() },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_cancel,
            TranslatedRpc::Call {
                method: "display.handoff_cancel",
                params: json!({"cancel_id": "handoff-7"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );

        // Native modal cancel & BLE pair prompt
        assert_eq!(
            translate_command(&IncomingUiCommand { op: "pref.cancelled".into(), ..Default::default() }, c, h).unwrap(),
            TranslatedRpc::LocalAck { result: "ok" }
        );
        let res_pair = translate_command(
            &IncomingUiCommand {
                op: "pair".into(),
                key: smart_key,
                value: 0,
                text: "a3f91c02".into(),
                text2: "secret-token".into(),
                ..Default::default()
            },
            c,
            h,
        ).unwrap();
        assert_eq!(
            res_pair,
            TranslatedRpc::Call {
                method: "display.ble_pair",
                params: json!({"target": "disp:smart:1", "device_id": "A3F91C02", "token_secret": "secret-token"}),
                ack_on_ok: "ok",
                refresh_snapshot: true,
            }
        );
    }

    #[test]
    fn rpc_errors_map_to_expected_live_ack_tokens() {
        assert_eq!(
            map_rpc_outcome_to_ack_result(
                "power",
                "ok",
                &Err(ControlClientError::Rpc(RpcError::new(
                    ErrorCode::Conflict,
                    "last active display"
                )))
            ),
            "protected"
        );
        assert_eq!(
            map_rpc_outcome_to_ack_result(
                "layout.commit",
                "ok",
                &Err(ControlClientError::Rpc(RpcError::new(
                    ErrorCode::Conflict,
                    "overlap"
                )))
            ),
            "layoutDenied"
        );
        assert_eq!(
            map_rpc_outcome_to_ack_result(
                "layout.identify",
                "ok",
                &Err(ControlClientError::Rpc(RpcError::new(
                    ErrorCode::PeerUnavailable,
                    "offline"
                )))
            ),
            "identifyPeerUnavailable"
        );
        assert_eq!(
            map_rpc_outcome_to_ack_result(
                "light",
                "ok",
                &Ok(json!({"gpui_result": "blind"}))
            ),
            "blind"
        );
    }

    #[test]
    fn parses_ddc_port_add_formats() {
        assert_eq!(
            parse_ddc_port_add_input("USB-C=0x1B"),
            Some((0x60, 0x1B, "USB-C".into()))
        );
        assert_eq!(
            parse_ddc_port_add_input("0x11"),
            Some((0x60, 0x11, "0x11".into()))
        );
        assert_eq!(
            parse_ddc_port_add_input("Custom=0xF4:0x10"),
            Some((0xF4, 0x10, "Custom".into()))
        );
        assert_eq!(parse_ddc_port_add_input(""), None);
    }
}
