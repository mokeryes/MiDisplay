//! Comment- and key-order-preserving `config.toml` editor powered by `toml_edit` (§2.2, §2.4).

use crate::protocol::{ErrorCode, RpcError};
use crate::schema::{ConfigV1, ConfigValidationError, CONFIG_SCHEMA_VERSION};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use toml_edit::{ArrayOfTables, DocumentMut, Item, Table, Value as TomlValue};

/// Canonical Schema v1 default `config.toml` template with inline documentation comments.
pub const DEFAULT_CONFIG_TOML: &str = r#"# MiDisplay unified declarative configuration (Schema v1)
# Changes saved here are hot-reloaded after a 250ms debounce.
# Invalid TOML or schema violations are rejected without overwriting this file.
schema_version = 1

[daemon]
launch_at_login = false
startup_mode = "engine_and_tray"
debug_logging = false

[ui]
show_dock_icon = false
theme = "glass"
appearance = "system"
emboss_depth = 50
show_hud = true
show_monitor_volume_osd = false
notify_files = true
notify_devices = true

[ui.panel]
show_display_card = true
show_picture_controls = true
show_display_power = true
show_topology_rebuild = true
show_audio_mixer = true

[displays]
selected_id = ""
sync_input_switch = false
off_host_auto_disconnect = true

[displays.manual_diagonal_inches]

[displays.aliases]

[displays.port_host_overrides]

[layout]
local_seam_warp = true

[peer]
lan_discovery_authorized = false

[kvm]
enabled = true
switch_focus_follow = false
toggle_hotkey = "Ctrl+Cmd+K"

[kvm.cross_mouse_speed]

[clipboard]
enabled = true
default_paste_directory = ""

[audio]
capture_volume_keys = true
volume_routing_mode = "follow_active_output"
volume_key_target = "cursor"
auto_speaker_aec = true
router_view_mode = "tape"
router_expanded = false
mic_expanded = true
expanded_column = "mic"
focused_output_id = ""

[audio.endpoint_acoustic_offsets_ms]

[hotkeys]
capture_brightness_keys = true
brightness_key_target = "cursor"
brightness_up = ""
brightness_down = ""
input_switch_target = "cursor"

[hotkeys.inputs]
dp = ""
hdmi1 = ""
hdmi2 = ""
usbc = ""

[engine_overrides]
audio_opus_fallback = true
kvm_v3 = true
transfer_v3 = true
"#;

/// Computes the 1-based line number corresponding to a byte offset in `text`.
fn byte_offset_to_line(text: &str, byte_offset: usize) -> usize {
    let clamped = byte_offset.min(text.len());
    text[..clamped].bytes().filter(|&b| b == b'\n').count() + 1
}

/// Parses TOML text via `toml_edit`, enforces Schema v1 deserialization + semantic rules,
/// and returns both the strongly typed `ConfigV1` and the comment-preserving `DocumentMut`.
pub fn parse_and_validate_toml(
    toml_text: &str,
) -> Result<(ConfigV1, DocumentMut), Vec<ConfigValidationError>> {
    let doc: DocumentMut = match toml_text.parse() {
        Ok(d) => d,
        Err(err) => {
            let line = err
                .span()
                .map(|span| byte_offset_to_line(toml_text, span.start));
            let ve = match line {
                Some(l) => ConfigValidationError::with_line("<syntax>", l, err.message()),
                None => ConfigValidationError::new("<syntax>", err.message()),
            };
            return Err(vec![ve]);
        }
    };

    // Guard against accidentally placing plaintext secrets inside config.toml.
    if let Some(err) = check_forbidden_secret_keys(&doc) {
        return Err(vec![err]);
    }

    let mut cfg: ConfigV1 = match toml_edit::de::from_str(toml_text) {
        Ok(c) => c,
        Err(err) => {
            let line = err
                .span()
                .map(|span| byte_offset_to_line(toml_text, span.start));
            let ve = match line {
                Some(l) => ConfigValidationError::with_line("<schema>", l, err.message()),
                None => ConfigValidationError::new("<schema>", err.message()),
            };
            return Err(vec![ve]);
        }
    };

    cfg.normalize();
    let errs = cfg.validate();
    if !errs.is_empty() {
        return Err(errs);
    }

    Ok((cfg, doc))
}

fn check_forbidden_secret_keys(doc: &DocumentMut) -> Option<ConfigValidationError> {
    if let Some(displays) = doc.get("displays").and_then(|i| i.as_table_like()) {
        if let Some(Item::ArrayOfTables(arr)) = displays.get("smart_monitors") {
            for (idx, tbl) in arr.iter().enumerate() {
                if let Some(ble) = tbl.get("ble").and_then(|i| i.as_table_like()) {
                    if ble.contains_key("token") || ble.contains_key("ble_token") {
                        return Some(ConfigValidationError::new(
                            format!("displays.smart_monitors[{idx}].ble.token"),
                            "BLE tokens must be stored in secrets.json, never in config.toml",
                        ));
                    }
                }
            }
        }
    }
    None
}

/// Reads either the full redacted `ConfigV1` JSON or a specific dotted key path.
pub fn get_value_by_path(config: &ConfigV1, key: Option<&str>) -> Result<Value, RpcError> {
    let root = serde_json::to_value(config)
        .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("serialize config: {e}")))?;
    let Some(raw_key) = key.map(str::trim).filter(|k| !k.is_empty()) else {
        return Ok(root);
    };

    let segments = split_config_key(raw_key)?;
    let mut cur = &root;
    for seg in &segments {
        match cur {
            Value::Object(map) => {
                cur = map.get(seg.as_str()).ok_or_else(|| {
                    RpcError::new(ErrorCode::NotFound, format!("config key '{raw_key}' not found"))
                })?;
            }
            Value::Array(arr) => {
                let idx: usize = seg.parse().map_err(|_| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid array index '{seg}' in key '{raw_key}'"),
                    )
                })?;
                cur = arr.get(idx).ok_or_else(|| {
                    RpcError::new(ErrorCode::NotFound, format!("config key '{raw_key}' not found"))
                })?;
            }
            _ => {
                return Err(RpcError::new(
                    ErrorCode::NotFound,
                    format!("config key '{raw_key}' not found"),
                ));
            }
        }
    }
    Ok(cur.clone())
}

/// Applies one or more dotted key assignments in-place on `DocumentMut`, preserving comments
/// and key ordering. Validation is transactional: invalid edits leave `doc` untouched.
pub fn apply_set_entries(
    doc: &mut DocumentMut,
    entries: &BTreeMap<String, Value>,
) -> Result<ConfigV1, RpcError> {
    if entries.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "config.set requires at least one key/value entry",
        ));
    }

    let mut candidate = doc.clone();
    for (raw_key, val) in entries {
        let key = raw_key.trim();
        if key.is_empty() {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "config key cannot be empty",
            ));
        }
        if key == "schema_version" {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                "schema_version is managed by MiDisplay and cannot be overridden",
            ));
        }
        let segments = split_config_key(key)?;
        set_toml_path(&mut candidate, &segments, val)?;
    }

    let rendered = candidate.to_string();
    let (cfg, validated_doc) = parse_and_validate_toml(&rendered).map_err(|errs| {
        RpcError::with_details(
            ErrorCode::InvalidConfig,
            errs.first()
                .map(|e| e.message.clone())
                .unwrap_or_else(|| "invalid configuration".to_owned()),
            json!({ "errors": errs }),
        )
    })?;

    *doc = validated_doc;
    Ok(cfg)
}

/// Resets one or more dotted keys to Schema v1 defaults (or removes dynamic map entries)
/// while preserving comments and surrounding table ordering.
pub fn apply_unset_keys(doc: &mut DocumentMut, keys: &[String]) -> Result<ConfigV1, RpcError> {
    if keys.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "config.unset requires at least one key",
        ));
    }

    let default_val = serde_json::to_value(ConfigV1::default())
        .map_err(|e| RpcError::new(ErrorCode::InternalError, format!("serialize default: {e}")))?;

    let mut candidate = doc.clone();
    for raw_key in keys {
        let key = raw_key.trim();
        if key.is_empty() || key == "schema_version" {
            return Err(RpcError::new(
                ErrorCode::InvalidParams,
                format!("cannot unset key '{key}'"),
            ));
        }
        let segments = split_config_key(key)?;

        // Check whether this key lives inside a dynamic map (aliases, manual_diagonal_inches,
        // port_host_overrides, cross_mouse_speed, endpoint_acoustic_offsets_ms).
        if is_dynamic_map_entry(&segments) {
            remove_toml_path(&mut candidate, &segments);
        } else {
            // Reset scalar/struct field back to default value (keeping key position & inline comments).
            let mut cur = &default_val;
            let mut found = true;
            for seg in &segments {
                if let Some(next) = cur.as_object().and_then(|m| m.get(seg.as_str())) {
                    cur = next;
                } else {
                    found = false;
                    break;
                }
            }
            if !found {
                return Err(RpcError::new(
                    ErrorCode::NotFound,
                    format!("unknown config key '{key}'"),
                ));
            }
            set_toml_path(&mut candidate, &segments, cur)?;
        }
    }

    let rendered = candidate.to_string();
    let (cfg, validated_doc) = parse_and_validate_toml(&rendered).map_err(|errs| {
        RpcError::with_details(
            ErrorCode::InvalidConfig,
            errs.first()
                .map(|e| e.message.clone())
                .unwrap_or_else(|| "invalid configuration after unset".to_owned()),
            json!({ "errors": errs }),
        )
    })?;

    *doc = validated_doc;
    Ok(cfg)
}

/// Synchronizes a full `ConfigV1` into an existing `DocumentMut` (or the default commented
/// template if `existing` is `None`), preserving existing comments and table order.
pub fn config_to_toml_preserving(existing: Option<&DocumentMut>, config: &ConfigV1) -> String {
    let mut doc = existing
        .cloned()
        .unwrap_or_else(|| {
            DEFAULT_CONFIG_TOML
                .parse::<DocumentMut>()
                .expect("DEFAULT_CONFIG_TOML must be valid TOML")
        });

    let mut normalized = config.clone();
    normalized.schema_version = CONFIG_SCHEMA_VERSION;
    normalized.normalize();

    if let Ok(Value::Object(root)) = serde_json::to_value(&normalized) {
        for (k, v) in root {
            let _ = sync_table_field(doc.as_table_mut(), &k, &v);
        }
    }

    doc.to_string()
}

/// Splits a dotted config key path, keeping dynamic map keys (which may contain dots or colons,
/// e.g. `kvm.cross_mouse_speed.A1B2C3D4.E5F60718` or `displays.aliases.edid:1234:5678`) intact!
pub fn split_config_key(raw_key: &str) -> Result<Vec<String>, RpcError> {
    let key = raw_key.trim();
    if key.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "config key cannot be empty",
        ));
    }

    // Dynamic 2-segment map roots whose 3rd segment is an arbitrary map key (may contain dots!).
    for prefix in [
        "displays.manual_diagonal_inches.",
        "displays.aliases.",
        "kvm.cross_mouse_speed.",
        "audio.endpoint_acoustic_offsets_ms.",
    ] {
        if let Some(rest) = key.strip_prefix(prefix) {
            if rest.is_empty() {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("empty map key in '{raw_key}'"),
                ));
            }
            let head: Vec<String> = prefix
                .trim_end_matches('.')
                .split('.')
                .map(ToOwned::to_owned)
                .collect();
            let mut out = head;
            out.push(rest.to_owned());
            return Ok(out);
        }
    }

    // 2-level dynamic map: `displays.port_host_overrides.<display_id>.<port>`
    if let Some(rest) = key.strip_prefix("displays.port_host_overrides.") {
        if let Some((disp_id, port)) = rest.rsplit_once('.') {
            if !disp_id.is_empty() && !port.is_empty() {
                return Ok(vec![
                    "displays".to_owned(),
                    "port_host_overrides".to_owned(),
                    disp_id.to_owned(),
                    port.to_owned(),
                ]);
            }
        }
        if !rest.is_empty() {
            return Ok(vec![
                "displays".to_owned(),
                "port_host_overrides".to_owned(),
                rest.to_owned(),
            ]);
        }
    }

    let parts: Vec<String> = key.split('.').map(ToOwned::to_owned).collect();
    if parts.iter().any(|p| p.is_empty()) {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            format!("malformed dotted key '{raw_key}'"),
        ));
    }
    Ok(parts)
}

fn is_dynamic_map_entry(segments: &[String]) -> bool {
    if segments.len() >= 3 {
        let pair = (segments[0].as_str(), segments[1].as_str());
        return matches!(
            pair,
            ("displays", "manual_diagonal_inches")
                | ("displays", "aliases")
                | ("displays", "port_host_overrides")
                | ("kvm", "cross_mouse_speed")
                | ("audio", "endpoint_acoustic_offsets_ms")
        );
    }
    false
}

fn set_toml_path(doc: &mut DocumentMut, segments: &[String], val: &Value) -> Result<(), RpcError> {
    let mut tbl = doc.as_table_mut();
    for seg in &segments[..segments.len() - 1] {
        if !tbl.contains_key(seg) {
            let mut new_tbl = Table::new();
            new_tbl.set_implicit(false);
            tbl.insert(seg, Item::Table(new_tbl));
        }
        let item = tbl.get_mut(seg).ok_or_else(|| {
            RpcError::new(ErrorCode::InvalidParams, format!("cannot navigate '{seg}'"))
        })?;
        match item {
            Item::Table(sub) => tbl = sub,
            Item::Value(TomlValue::InlineTable(inline)) => {
                // Convert inline table to regular table only if needed, or update directly if final.
                let mut promoted = inline.clone().into_table();
                promoted.set_implicit(false);
                *item = Item::Table(promoted);
                tbl = item.as_table_mut().expect("just promoted to Table");
            }
            _ => {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!("config path segment '{seg}' is not a table"),
                ));
            }
        }
    }

    let leaf = &segments[segments.len() - 1];
    sync_table_field(tbl, leaf, val)
}

fn remove_toml_path(doc: &mut DocumentMut, segments: &[String]) {
    let mut tbl = doc.as_table_mut();
    for seg in &segments[..segments.len() - 1] {
        let Some(Item::Table(sub)) = tbl.get_mut(seg) else {
            return;
        };
        tbl = sub;
    }
    let leaf = &segments[segments.len() - 1];
    tbl.remove(leaf);
}

fn sync_table_field(tbl: &mut Table, key: &str, val: &Value) -> Result<(), RpcError> {
    match val {
        Value::Object(map) => {
            if let Some(Item::Table(existing_sub)) = tbl.get_mut(key) {
                // Remove keys no longer present when syncing a whole dynamic map object.
                let existing_keys: Vec<String> =
                    existing_sub.iter().map(|(k, _)| k.to_owned()).collect();
                for ek in existing_keys {
                    if !map.contains_key(&ek) {
                        existing_sub.remove(&ek);
                    }
                }
                for (mk, mv) in map {
                    sync_table_field(existing_sub, mk, mv)?;
                }
            } else {
                let mut sub = Table::new();
                for (mk, mv) in map {
                    sync_table_field(&mut sub, mk, mv)?;
                }
                tbl.insert(key, Item::Table(sub));
            }
            Ok(())
        }
        Value::Array(items) if items.iter().all(|v| v.is_object()) && !items.is_empty() => {
            let mut aot = ArrayOfTables::new();
            for item_val in items {
                let mut sub = Table::new();
                if let Value::Object(obj) = item_val {
                    for (ok, ov) in obj {
                        sync_table_field(&mut sub, ok, ov)?;
                    }
                }
                aot.push(sub);
            }
            tbl.insert(key, Item::ArrayOfTables(aot));
            Ok(())
        }
        Value::Array(items) if items.is_empty() => {
            // Preserve array-of-tables absence cleanly if empty smart_monitors / external / ports.
            if matches!(key, "smart_monitors" | "external") {
                tbl.remove(key);
            } else {
                set_leaf_preserving_decor(tbl, key, TomlValue::Array(toml_edit::Array::new()));
            }
            Ok(())
        }
        Value::Null => {
            tbl.remove(key);
            Ok(())
        }
        scalar_or_arr => {
            let toml_val = json_to_toml_value(scalar_or_arr)?;
            set_leaf_preserving_decor(tbl, key, toml_val);
            Ok(())
        }
    }
}

/// Replaces a leaf scalar value while keeping any existing inline trailing comment & whitespace!
fn set_leaf_preserving_decor(tbl: &mut Table, key: &str, mut new_val: TomlValue) {
    if let Some(Item::Value(old_val)) = tbl.get_mut(key) {
        let decor = old_val.decor().clone();
        *new_val.decor_mut() = decor;
        *old_val = new_val;
    } else {
        tbl.insert(key, Item::Value(new_val));
    }
}

fn json_to_toml_value(val: &Value) -> Result<TomlValue, RpcError> {
    match val {
        Value::Bool(b) => Ok(TomlValue::from(*b)),
        Value::Number(n) => {
            if let Some(i) = n.as_i64() {
                Ok(TomlValue::from(i))
            } else if let Some(u) = n.as_u64() {
                let i = i64::try_from(u).map_err(|_| {
                    RpcError::new(ErrorCode::InvalidParams, format!("integer overflow: {u}"))
                })?;
                Ok(TomlValue::from(i))
            } else if let Some(f) = n.as_f64() {
                Ok(TomlValue::from(f))
            } else {
                Err(RpcError::new(ErrorCode::InvalidParams, "invalid number"))
            }
        }
        Value::String(s) => Ok(TomlValue::from(s.as_str())),
        Value::Array(arr) => {
            let mut out = toml_edit::Array::new();
            for elem in arr {
                out.push(json_to_toml_value(elem)?);
            }
            Ok(TomlValue::Array(out))
        }
        Value::Object(map) => {
            let mut inline = toml_edit::InlineTable::new();
            for (k, v) in map {
                inline.insert(k, json_to_toml_value(v)?);
            }
            Ok(TomlValue::InlineTable(inline))
        }
        Value::Null => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "TOML does not support null values; use config.unset to clear a key",
        )),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::schema::UiTheme;

    #[test]
    fn toml_edit_preserves_comments_inline_notes_and_key_order() {
        let input = r#"# User top header comment
schema_version = 1

[ui]
# Custom theme preference comment
theme = "glass" # keep this inline comment!
appearance = "system"
emboss_depth = 50 # emboss note

[displays]
selected_id = ""
sync_input_switch = false
"#;
        let (_cfg, mut doc) = parse_and_validate_toml(input).unwrap();

        let mut edits = BTreeMap::new();
        edits.insert("ui.theme".into(), json!("soft"));
        edits.insert("ui.emboss_depth".into(), json!(72));
        let updated = apply_set_entries(&mut doc, &edits).unwrap();
        assert_eq!(updated.ui.theme, UiTheme::Soft);
        assert_eq!(updated.ui.emboss_depth, 72);

        let out = doc.to_string();
        assert!(out.contains("# User top header comment"));
        assert!(out.contains("# Custom theme preference comment"));
        assert!(out.contains("# keep this inline comment!"));
        assert!(out.contains("# emboss note"));
        assert!(out.contains("theme = \"soft\""));
        assert!(out.contains("emboss_depth = 72"));

        // Verify original key order preserved: theme before appearance before emboss_depth.
        let p_theme = out.find("theme = \"soft\"").unwrap();
        let p_app = out.find("appearance = \"system\"").unwrap();
        let p_emb = out.find("emboss_depth = 72").unwrap();
        assert!(p_theme < p_app && p_app < p_emb);
    }

    #[test]
    fn invalid_toml_reports_line_number_and_rejects_ble_token() {
        let bad = "schema_version = 1\n[ui]\ntheme = \n";
        let errs = parse_and_validate_toml(bad).unwrap_err();
        assert_eq!(errs[0].line, Some(3));

        let secret_leak = r#"
schema_version = 1
[[displays.smart_monitors]]
id = "550e8400-e29b-41d4-a716-446655440000"
[displays.smart_monitors.ble]
enabled = true
device_id = "A3F91C02"
token = "super-secret-leak"
"#;
        let errs2 = parse_and_validate_toml(secret_leak).unwrap_err();
        assert!(errs2[0].message.contains("secrets.json"));
    }

    #[test]
    fn dotted_map_keys_and_unset_round_trip() {
        let (_cfg, mut doc) = parse_and_validate_toml(DEFAULT_CONFIG_TOML).unwrap();
        let mut edits = BTreeMap::new();
        edits.insert("kvm.cross_mouse_speed.A1B2C3D4.E5F60718".into(), json!(1.5));
        edits.insert("displays.aliases.edid:1234:5678".into(), json!("Main"));
        edits.insert("displays.port_host_overrides.edid:1234:5678.29".into(), json!("mac"));

        let cfg = apply_set_entries(&mut doc, &edits).unwrap();
        assert_eq!(cfg.kvm.cross_mouse_speed.get("A1B2C3D4.E5F60718"), Some(&1.5));
        assert_eq!(
            cfg.displays.aliases.get("edid:1234:5678").map(String::as_str),
            Some("Main")
        );

        let val = get_value_by_path(&cfg, Some("kvm.cross_mouse_speed.A1B2C3D4.E5F60718")).unwrap();
        assert_eq!(val, json!(1.5));

        let cfg2 = apply_unset_keys(
            &mut doc,
            &["displays.aliases.edid:1234:5678".into()],
        )
        .unwrap();
        assert!(!cfg2.displays.aliases.contains_key("edid:1234:5678"));
    }
}
