//! Output formatting and canonical JSON envelope rendering (§5.1).

use midisplay_control::{EventEnvelope, RpcError};
use serde_json::{json, Value};
use std::io::{self, Write};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum OutputFormat {
    Table,
    Json,
    Jsonl,
    Plain,
}

impl OutputFormat {
    pub fn from_flags(json_flag: bool, format_opt: Option<&str>, is_watch: bool) -> Result<Self, RpcError> {
        if let Some(raw) = format_opt {
            return match raw.trim().to_ascii_lowercase().as_str() {
                "table" => Ok(Self::Table),
                "json" => Ok(if is_watch { Self::Jsonl } else { Self::Json }),
                "jsonl" | "ndjson" => Ok(Self::Jsonl),
                "plain" => Ok(Self::Plain),
                other => Err(RpcError::new(
                    midisplay_control::ErrorCode::InvalidParams,
                    format!("unsupported --format '{other}' (expected table|json|jsonl|plain)"),
                )),
            };
        }
        if json_flag {
            Ok(if is_watch { Self::Jsonl } else { Self::Json })
        } else {
            Ok(Self::Table)
        }
    }
}

/// Prints a successful result in the selected format (§5.1 JSON envelope: `{"ok":true,"code":"OK","data":...}`).
pub fn print_success(format: OutputFormat, quiet: bool, data: &Value) {
    if quiet && !matches!(format, OutputFormat::Json | OutputFormat::Jsonl) {
        return;
    }
    match format {
        OutputFormat::Json => {
            let envelope = json!({
                "ok": true,
                "code": "OK",
                "data": data,
            });
            println!(
                "{}",
                serde_json::to_string_pretty(&envelope).unwrap_or_else(|_| "{\"ok\":true}".into())
            );
        }
        OutputFormat::Jsonl => {
            let envelope = json!({
                "ok": true,
                "code": "OK",
                "data": data,
            });
            println!(
                "{}",
                serde_json::to_string(&envelope).unwrap_or_else(|_| "{\"ok\":true}".into())
            );
        }
        OutputFormat::Plain => {
            print_plain(data);
        }
        OutputFormat::Table => {
            print_human(data);
        }
    }
}

/// Prints an error to `stderr` using the canonical JSON envelope when `--json` / `--format json|jsonl`.
pub fn print_error(format: OutputFormat, err: &RpcError) {
    match format {
        OutputFormat::Json | OutputFormat::Jsonl => {
            let details = err
                .data
                .as_ref()
                .and_then(|d| d.details.clone())
                .unwrap_or(Value::Null);
            let envelope = json!({
                "ok": false,
                "code": err.error_code().as_str(),
                "message": err.message,
                "details": details,
            });
            eprintln!(
                "{}",
                serde_json::to_string(&envelope)
                    .unwrap_or_else(|_| "{\"ok\":false,\"code\":\"INTERNAL_ERROR\"}".into())
            );
        }
        OutputFormat::Table | OutputFormat::Plain => {
            eprintln!("error [{}]: {}", err.error_code().as_str(), err.message);
            if let Some(candidates) = err
                .data
                .as_ref()
                .and_then(|d| d.details.as_ref())
                .and_then(|v| v.get("candidates"))
                .and_then(|v| v.as_array())
            {
                eprintln!("candidates:");
                for c in candidates {
                    eprintln!(
                        "  - {} ({}, {})",
                        c.get("id").and_then(|v| v.as_str()).unwrap_or("?"),
                        c.get("name").and_then(|v| v.as_str()).unwrap_or("?"),
                        c.get("channel").and_then(|v| v.as_str()).unwrap_or("?"),
                    );
                }
            }
        }
    }
}

/// Prints one streamed `watch` event and flushes stdout immediately.
pub fn print_watch_event(format: OutputFormat, ev: &EventEnvelope) {
    let mut out = io::stdout().lock();
    match format {
        OutputFormat::Json | OutputFormat::Jsonl => {
            if let Ok(line) = serde_json::to_string(ev) {
                let _ = writeln!(out, "{line}");
            }
        }
        OutputFormat::Table | OutputFormat::Plain => {
            let tag = if ev.structural { "STRUCTURAL" } else { "delta" };
            let _ = writeln!(
                out,
                "#{} [{}] {} ({}) {}",
                ev.seq,
                ev.topic,
                ev.kind,
                tag,
                serde_json::to_string(&ev.payload).unwrap_or_default()
            );
        }
    }
    let _ = out.flush();
}

fn print_plain(val: &Value) {
    match val {
        Value::String(s) => println!("{s}"),
        Value::Bool(b) => println!("{b}"),
        Value::Number(n) => println!("{n}"),
        Value::Null => {}
        Value::Object(map) => {
            if let Some(content) = map.get("content").and_then(|v| v.as_str()) {
                print!("{content}");
                if !content.ends_with('\n') {
                    println!();
                }
                return;
            }
            if let Some(v) = map.get("value") {
                print_plain(v);
                return;
            }
            println!(
                "{}",
                serde_json::to_string(val).unwrap_or_else(|_| "{}".into())
            );
        }
        _ => {
            println!(
                "{}",
                serde_json::to_string(val).unwrap_or_else(|_| "[]".into())
            );
        }
    }
}

fn print_human(val: &Value) {
    if let Some(content) = val.get("content").and_then(|v| v.as_str()) {
        print!("{content}");
        if !content.ends_with('\n') {
            println!();
        }
        return;
    }

    // Structured output for `daemon install-cli` (§1.2.1) with clear PATH guidance.
    if val.get("installed").and_then(|v| v.as_bool()).is_some()
        && (val.get("symlink").is_some() || val.get("path_guidance").is_some())
    {
        if let (Some(symlink), Some(target)) = (
            val.get("symlink").and_then(|v| v.as_str()),
            val.get("target").and_then(|v| v.as_str()),
        ) {
            let status_verb = if val.get("unchanged").and_then(|v| v.as_bool()) == Some(true) {
                "CLI symlink up to date"
            } else if val.get("updated").and_then(|v| v.as_bool()) == Some(true) {
                "Updated CLI symlink"
            } else {
                "Installed CLI symlink"
            };
            println!("{status_verb}: {symlink} -> {target}");
            if let Some(tier) = val.get("tier").and_then(|v| v.as_str()) {
                println!("Install tier: {tier}");
            }
        } else if let Some(binary) = val.get("binary").and_then(|v| v.as_str()) {
            println!("CLI binary: {binary}");
        }

        let in_path = val.get("in_path").and_then(|v| v.as_bool()).unwrap_or(false);
        let target_dir = val
            .get("target_dir")
            .or_else(|| val.get("directory"))
            .and_then(|v| v.as_str())
            .unwrap_or("");
        if in_path {
            println!("PATH status: '{target_dir}' is already on PATH.");
        } else {
            println!("PATH status: '{target_dir}' is NOT currently on PATH.");
            if let Some(profiles) = val
                .get("path_guidance")
                .and_then(|g| g.get("shell_profiles"))
                .and_then(|p| p.as_array())
            {
                let names: Vec<&str> = profiles.iter().filter_map(|v| v.as_str()).collect();
                if !names.is_empty() {
                    println!("Add to your shell profile ({}):", names.join(" or "));
                }
            }
            if let Some(hint) = val
                .get("path_guidance")
                .and_then(|g| g.get("export_command"))
                .and_then(|v| v.as_str())
                .or_else(|| val.get("path_hint").and_then(|v| v.as_str()))
            {
                println!("  {hint}");
            }
        }
        return;
    }

    // Specialized compact display table for `display list`
    if let Some(displays) = val.get("displays").and_then(|v| v.as_array()) {
        if displays.is_empty() {
            println!("No displays found.");
            return;
        }
        println!("{:<40} {:<20} {:<10} {:<8}", "ID", "NAME", "BRIGHTNESS", "POWER");
        for d in displays {
            let id = d.get("id").and_then(|v| v.as_str()).unwrap_or("-");
            let name = d
                .get("alias")
                .and_then(|v| v.as_str())
                .filter(|s| !s.is_empty())
                .or_else(|| d.get("name").and_then(|v| v.as_str()))
                .unwrap_or("-");
            let br = d
                .get("brightness")
                .map(|v| v.to_string())
                .unwrap_or_else(|| "-".into());
            let pwr = d
                .get("power")
                .and_then(|v| v.as_str())
                .or_else(|| {
                    d.get("is_off")
                        .and_then(|v| v.as_bool())
                        .map(|off| if off { "off" } else { "on" })
                })
                .or_else(|| {
                    d.get("powered_on")
                        .and_then(|v| v.as_bool())
                        .map(|b| if b { "on" } else { "off" })
                })
                .unwrap_or("-");
            println!("{id:<40} {name:<20} {br:<10} {pwr:<8}");
        }
        return;
    }

    // Compact table for `hotkey list`
    if let Some(slots) = val.get("slots").and_then(|v| v.as_array()) {
        if slots.is_empty() {
            println!("No hotkeys configured.");
            return;
        }
        println!("{:<18} {:<20} {:<20}", "SLOT", "COMBO", "TARGET");
        for s in slots {
            let slot = s.get("slot").and_then(|v| v.as_str()).unwrap_or("-");
            let combo = s
                .get("combo")
                .and_then(|v| v.as_str())
                .filter(|c| !c.is_empty())
                .unwrap_or("(unset)");
            let target = s.get("target").and_then(|v| v.as_str()).unwrap_or("-");
            println!("{slot:<18} {combo:<20} {target:<20}");
        }
        return;
    }

    // Compact table for `clipboard history`
    if let Some(history) = val.get("history").and_then(|v| v.as_array()) {
        if history.is_empty() {
            println!("Clipboard history is empty.");
            return;
        }
        println!("{:<18} {:<10} {:<32}", "ID", "KIND", "TITLE");
        for item in history {
            let id = item.get("id").and_then(|v| v.as_str()).unwrap_or("-");
            let kind = item.get("kind").and_then(|v| v.as_str()).unwrap_or("-");
            let title = item.get("title").and_then(|v| v.as_str()).unwrap_or("-");
            println!("{id:<18} {kind:<10} {title:<32}");
        }
        return;
    }

    // Compact table for `transfer list`
    if val.get("active").and_then(|v| v.as_array()).is_some()
        && val.get("finished").and_then(|v| v.as_array()).is_some()
    {
        let active = val["active"].as_array().unwrap();
        let finished = val["finished"].as_array().unwrap();
        if active.is_empty() && finished.is_empty() {
            println!("No transfers.");
            return;
        }
        println!("{:<18} {:<12} {:<10} {:<28}", "ID", "STATE", "PROGRESS", "TITLE");
        for item in active.iter().chain(finished.iter()) {
            let id = item.get("id").and_then(|v| v.as_str()).unwrap_or("-");
            let state = item.get("state").and_then(|v| v.as_str()).unwrap_or("-");
            let prog = item
                .get("progress_percent")
                .and_then(|v| v.as_u64())
                .map(|p| format!("{p}%"))
                .unwrap_or_else(|| "-".into());
            let title = item.get("title").and_then(|v| v.as_str()).unwrap_or("-");
            println!("{id:<18} {state:<12} {prog:<10} {title:<28}");
        }
        return;
    }

    if let Some(obj) = val.as_object() {
        for (k, v) in obj {
            match v {
                Value::String(s) => println!("{k}: {s}"),
                Value::Bool(b) => println!("{k}: {b}"),
                Value::Number(n) => println!("{k}: {n}"),
                Value::Null => {}
                other => println!(
                    "{k}: {}",
                    serde_json::to_string_pretty(other).unwrap_or_default()
                ),
            }
        }
        return;
    }

    println!(
        "{}",
        serde_json::to_string_pretty(val).unwrap_or_default()
    );
}
