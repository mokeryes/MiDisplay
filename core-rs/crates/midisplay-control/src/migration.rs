//! Idempotent §2.5 legacy configuration migration engine.
//!
//! Accepts structured legacy JSON snapshots exported from:
//! - macOS (`UserDefaults com.midisplay.app` + `peer_identity.json` + `display_workspace.json`)
//! - Windows (`HKCU\Software\Wuhan\MiDisplay`)
//!
//! Maps every key in Spec §2.5 into `ConfigV1`, `StateV1`, and `SecretsV1`, records the
//! `state.json.migration` marker, and NEVER deletes or mutates legacy stores.

use crate::protocol::{ErrorCode, RpcError};
use crate::schema::{
    normalize_adb_address, AudioRouterViewMode, BrightnessBackend, ConfigV1, DdcPortConfig,
    ExternalDisplayConfig, MigrationMarker, PortHostBinding, SecretsV1, SmartMonitorAdbConfig,
    SmartMonitorBleConfig, SmartMonitorConfig, StateV1, UiAppearance, UiTheme, VolumeRoutingMode,
};
use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};
use std::collections::BTreeMap;
use std::time::{SystemTime, UNIX_EPOCH};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum LegacySource {
    MacosDefaults,
    WindowsRegistry,
}

impl LegacySource {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::MacosDefaults => "macos_defaults",
            Self::WindowsRegistry => "windows_registry",
        }
    }

    pub fn parse(s: &str) -> Result<Self, RpcError> {
        match s.trim().to_ascii_lowercase().as_str() {
            "macos" | "macos_defaults" | "defaults" => Ok(Self::MacosDefaults),
            "windows" | "windows_registry" | "registry" => Ok(Self::WindowsRegistry),
            other => Err(RpcError::new(
                ErrorCode::InvalidParams,
                format!(
                    "unsupported legacy source '{other}' (expected 'macos_defaults' or 'windows_registry')"
                ),
            )),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct MigrationReport {
    pub source: String,
    pub already_migrated: bool,
    pub migrated: bool,
    pub would_migrate: bool,
    pub legacy_preserved: bool,
    pub keys_mapped: usize,
    pub secrets_extracted: usize,
    pub warnings: Vec<String>,
}

/// Migrates a legacy JSON snapshot into `config`, `state`, and `secrets`.
/// If `check_only == true`, still computes exact counts & warnings on the provided structs
/// (caller discards them when checking).
pub fn migrate_legacy_snapshot(
    source: LegacySource,
    snapshot: &Value,
    config: &mut ConfigV1,
    state: &mut StateV1,
    secrets: &mut SecretsV1,
    check_only: bool,
) -> Result<MigrationReport, RpcError> {
    let Some(root) = snapshot.as_object() else {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "legacy snapshot must be a JSON object",
        ));
    };

    let mut ctx = MigrateCtx::default();
    match source {
        LegacySource::MacosDefaults => migrate_macos(root, config, state, secrets, &mut ctx),
        LegacySource::WindowsRegistry => migrate_windows(root, config, state, secrets, &mut ctx),
    }

    config.normalize();
    let errs = config.validate();
    for e in errs {
        ctx.warnings
            .push(format!("sanitized {}: {}", e.path, e.message));
    }
    sanitize_config(config);

    if !check_only {
        state.migration = Some(MigrationMarker {
            migrated_at_utc: current_utc_iso8601(),
            source: source.as_str().to_owned(),
            legacy_preserved: true,
        });
    }

    Ok(MigrationReport {
        source: source.as_str().to_owned(),
        already_migrated: false,
        migrated: !check_only,
        would_migrate: check_only && (ctx.keys_mapped > 0 || ctx.secrets_extracted > 0),
        legacy_preserved: true,
        keys_mapped: ctx.keys_mapped,
        secrets_extracted: ctx.secrets_extracted,
        warnings: ctx.warnings,
    })
}

#[derive(Default)]
struct MigrateCtx {
    keys_mapped: usize,
    secrets_extracted: usize,
    warnings: Vec<String>,
}

fn sanitize_config(cfg: &mut ConfigV1) {
    cfg.ui.emboss_depth = cfg.ui.emboss_depth.min(100);
    cfg.displays
        .manual_diagonal_inches
        .retain(|_, v| v.is_finite() && (5.0..=200.0).contains(v));
    cfg.displays.aliases.retain(|_, v| {
        let len = v.trim().chars().count();
        (1..=16).contains(&len)
    });
    cfg.kvm
        .cross_mouse_speed
        .retain(|_, v| v.is_finite() && (0.25..=2.0).contains(v));
    cfg.audio
        .endpoint_acoustic_offsets_ms
        .retain(|_, v| v.is_finite() && (-5000.0..=5000.0).contains(v));
    if !matches!(
        cfg.audio.expanded_column.as_str(),
        "" | "mic" | "hosts" | "outputs"
    ) {
        cfg.audio.expanded_column = "mic".to_owned();
    }
}

/// Accepts either a flat key map or nested `{ defaults: {...}, peer_identity: {...}, display_workspace: {...} }`.
fn migrate_macos(
    root: &Map<String, Value>,
    cfg: &mut ConfigV1,
    state: &mut StateV1,
    secrets: &mut SecretsV1,
    ctx: &mut MigrateCtx,
) {
    let defaults = root
        .get("defaults")
        .and_then(|v| v.as_object())
        .unwrap_or(root);

    // 1. Smart monitors (`MonitorSwitch.monitors.v2`) + BLE token extraction to secrets.json
    if let Some(raw_monitors) = defaults.get("MonitorSwitch.monitors.v2") {
        if let Some(arr) = decode_json_or_direct(raw_monitors).and_then(|v| v.as_array().cloned()) {
            let mut smart_list = Vec::new();
            for item in arr {
                if let Some(obj) = item.as_object() {
                    let id = str_field(obj, &["id", "uuid"]).unwrap_or_default();
                    if id.is_empty() {
                        continue;
                    }
                    let adb_obj = obj.get("adb").and_then(|v| v.as_object());
                    let ble_obj = obj
                        .get("bluetooth")
                        .or_else(|| obj.get("ble"))
                        .and_then(|v| v.as_object());

                    if let Some(tok) = ble_obj
                        .and_then(|b| str_field(b, &["token", "bleToken", "ble_token"]))
                        .filter(|t| !t.is_empty())
                    {
                        secrets.ble_tokens.insert(id.clone(), tok);
                        ctx.secrets_extracted += 1;
                    }

                    let sm = SmartMonitorConfig {
                        id: id.clone(),
                        name: str_field(obj, &["name", "customName"]).unwrap_or_default(),
                        linked_display_id: str_field(
                            obj,
                            &["linkedDisplayId", "linked_display_id", "displayUUID"],
                        )
                        .unwrap_or_default(),
                        manual_display_override: bool_field(
                            obj,
                            &["manualDisplayOverride", "manual_display_override"],
                        )
                        .unwrap_or(false),
                        adb: SmartMonitorAdbConfig {
                            enabled: adb_obj
                                .and_then(|a| bool_field(a, &["enabled"]))
                                .or_else(|| bool_field(obj, &["adbEnabled"]))
                                .unwrap_or(false),
                            address: normalize_adb_address(
                                &adb_obj
                                    .and_then(|a| str_field(a, &["address", "host"]))
                                    .or_else(|| str_field(obj, &["adbAddress", "deviceAddress"]))
                                    .unwrap_or_default(),
                            ),
                        },
                        ble: SmartMonitorBleConfig {
                            enabled: ble_obj
                                .and_then(|b| bool_field(b, &["enabled"]))
                                .or_else(|| bool_field(obj, &["bleEnabled"]))
                                .unwrap_or(false),
                            device_id: ble_obj
                                .and_then(|b| str_field(b, &["deviceId", "device_id"]))
                                .unwrap_or_default(),
                            peripheral_id: ble_obj
                                .and_then(|b| {
                                    str_field(
                                        b,
                                        &["peripheralUUID", "peripheralId", "peripheral_id"],
                                    )
                                })
                                .unwrap_or_default(),
                        },
                    };
                    smart_list.push(sm);
                }
            }
            cfg.displays.smart_monitors = smart_list;
            ctx.keys_mapped += 1;
        }
    }

    // 2. Selected monitor ID
    if let Some(sel) = get_str(defaults, "MonitorSwitch.selectedMonitorId") {
        cfg.displays.selected_id = sel;
        ctx.keys_mapped += 1;
    }

    // 3. Host ID (`MiDisplay.hostId` or `peer_identity.json`)
    if let Some(hid) = get_str(defaults, "MiDisplay.hostId") {
        state.host_id = hid.clone();
        secrets.peer_identity.host_id = hid;
        ctx.keys_mapped += 1;
    }

    // 4. `peer_identity.json` (private keys -> secrets.json, runtime metadata -> state.json)
    let peer_id_val = root
        .get("peer_identity")
        .or_else(|| root.get("peer_identity.json"))
        .or_else(|| defaults.get("peer_identity.json"))
        .and_then(decode_json_or_direct);
    if let Some(Value::Object(pi)) = peer_id_val {
        migrate_peer_identity_object(&pi, state, secrets, ctx);
    }
    if let Some(slots) = defaults
        .get("MiDisplay.trustedPeerSlots.v1")
        .and_then(decode_json_or_direct)
        .and_then(|v| v.as_array().cloned())
    {
        state.peer_runtime.trusted_peer_slots = slots;
        ctx.keys_mapped += 1;
    }

    // 5. `display_workspace.json` (`unifiedLayout`, `rememberedDisplayOrigins`, `physicalTopology`, `manualDiagonalInches`)
    let ws_val = root
        .get("display_workspace")
        .or_else(|| root.get("display_workspace.json"))
        .or_else(|| defaults.get("display_workspace.json"))
        .and_then(decode_json_or_direct);
    if let Some(Value::Object(ws)) = ws_val {
        if let Some(ul) = ws.get("unifiedLayout").or_else(|| ws.get("unified_layout")) {
            state.workspace.unified_layout = ul.clone();
            ctx.keys_mapped += 1;
        }
        if let Some(ro) = ws
            .get("rememberedDisplayOrigins")
            .or_else(|| ws.get("remembered_display_origins"))
        {
            state.workspace.remembered_display_origins = ro.clone();
            ctx.keys_mapped += 1;
        }
        if let Some(pt) = ws
            .get("physicalTopology")
            .or_else(|| ws.get("physical_topology"))
        {
            state.workspace.physical_topology = pt.clone();
            ctx.keys_mapped += 1;
        }
        if let Some(Value::Object(diags)) = ws
            .get("manualDiagonalInches")
            .or_else(|| ws.get("manual_diagonal_inches"))
        {
            for (k, v) in diags {
                if let Some(f) = v.as_f64() {
                    cfg.displays.manual_diagonal_inches.insert(k.clone(), f);
                }
            }
            ctx.keys_mapped += 1;
        }
    }

    // 6. DDC external display settings (`MiDisplay.ddcDisplaySettings.v1`)
    if let Some(raw_ddc) = defaults
        .get("MiDisplay.ddcDisplaySettings.v1")
        .and_then(decode_json_or_direct)
    {
        migrate_external_displays_value(&raw_ddc, cfg, ctx);
    }

    // 7. Hidden GPUI/display keys: `g3-display-aliases`, `g4-display-maps`
    if let Some(raw_aliases) = defaults
        .get("g3-display-aliases")
        .and_then(decode_json_or_direct)
    {
        if let Some(obj) = raw_aliases.as_object() {
            for (k, v) in obj {
                if let Some(s) = v.as_str() {
                    cfg.displays.aliases.insert(k.clone(), s.to_owned());
                }
            }
            ctx.keys_mapped += 1;
        }
    }
    if let Some(raw_maps) = defaults
        .get("g4-display-maps")
        .and_then(decode_json_or_direct)
    {
        migrate_port_host_overrides_value(&raw_maps, cfg, ctx);
    }

    // 8. Display & layout & peer flags
    if let Some(v) = get_bool(defaults, "MiDisplay.offHostAutoDisconnect.enabled") {
        cfg.displays.off_host_auto_disconnect = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MonitorSwitch.syncInputSwitchInPanel") {
        cfg.displays.sync_input_switch = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MiDisplay.localSeamWarpEnabled.v1") {
        cfg.layout.local_seam_warp = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "peerLink.lanDiscoveryAuthorizedByUser") {
        cfg.peer.lan_discovery_authorized = v;
        ctx.keys_mapped += 1;
    }

    // 9. KVM (`MiDisplay.synergy.softKvmEnabled`, `ToggleHotkey`, `SwitchFocusFollow`, `crossMouseSpeed.*`)
    if let Some(v) = get_bool(defaults, "MiDisplay.synergy.softKvmEnabled") {
        cfg.kvm.enabled = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.synergy.softKvmToggleHotkey")
        .or_else(|| get_str(defaults, "MiDisplay.synergy.ToggleHotkey"))
    {
        cfg.kvm.toggle_hotkey = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MiDisplay.synergy.softKvmSwitchFocusFollow")
        .or_else(|| get_bool(defaults, "MiDisplay.synergy.SwitchFocusFollow"))
    {
        cfg.kvm.switch_focus_follow = v;
        ctx.keys_mapped += 1;
    }
    for (k, v) in defaults {
        if let Some(suffix) = k
            .strip_prefix("MiDisplay.synergy.crossMouseSpeed.")
            .or_else(|| k.strip_prefix("crossMouseSpeed."))
        {
            if let Some(speed) = v.as_f64() {
                cfg.kvm.cross_mouse_speed.insert(suffix.to_owned(), speed);
                ctx.keys_mapped += 1;
            }
        }
    }

    // 10. Clipboard
    if let Some(v) = get_bool(defaults, "MiDisplay.synergy.clipboardSyncEnabled") {
        cfg.clipboard.enabled = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.synergy.defaultPasteDirectory")
        .or_else(|| get_str(defaults, "defaultPasteDirectory"))
    {
        cfg.clipboard.default_paste_directory = v;
        ctx.keys_mapped += 1;
    }

    // 11. Audio
    if let Some(v) = get_bool(defaults, "MonitorSwitch.captureVolumeKeys") {
        cfg.audio.capture_volume_keys = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MonitorSwitch.volumeKeyTarget")
        .or_else(|| get_str(defaults, "volumeKeyTarget"))
    {
        cfg.audio.volume_key_target = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.audioVolumeRoutingMode.v1") {
        cfg.audio.volume_routing_mode = parse_volume_routing_mode(&v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MiDisplay.audio.autoSpeakerAec")
        .or_else(|| get_bool(defaults, "autoSpeakerAec"))
    {
        cfg.audio.auto_speaker_aec = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.audioRouter.viewMode")
        .or_else(|| get_str(defaults, "audioRouter.viewMode"))
    {
        cfg.audio.router_view_mode = parse_router_view_mode(&v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MiDisplay.audioRouter.expanded")
        .or_else(|| get_bool(defaults, "audioRouter.expanded"))
    {
        cfg.audio.router_expanded = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MiDisplay.audioRouter.micExpanded")
        .or_else(|| get_bool(defaults, "audioRouter.micExpanded"))
    {
        cfg.audio.mic_expanded = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.audioMixer.expandedCol")
        .or_else(|| get_str(defaults, "audioMixer.expandedCol"))
    {
        cfg.audio.expanded_column = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MiDisplay.audioRouter.focusedOutputId")
        .or_else(|| get_str(defaults, "audioRouter.focusedOutputId"))
    {
        cfg.audio.focused_output_id = v;
        ctx.keys_mapped += 1;
    }
    for (k, v) in defaults {
        if let Some(ep) = k
            .strip_prefix("com.midisplay.audio.userAcousticOffsetMs.")
            .or_else(|| k.strip_prefix("userOffsetMs."))
        {
            if let Some(ms) = v.as_f64() {
                cfg.audio
                    .endpoint_acoustic_offsets_ms
                    .insert(ep.to_owned(), ms);
                ctx.keys_mapped += 1;
            }
        }
    }

    // 12. Hotkeys
    if let Some(v) = get_bool(defaults, "MonitorSwitch.captureBrightnessKeys") {
        cfg.hotkeys.capture_brightness_keys = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MonitorSwitch.brightnessKeyTarget")
        .or_else(|| get_str(defaults, "brightnessKeyTarget"))
    {
        cfg.hotkeys.brightness_key_target = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(defaults, "MonitorSwitch.inputHotkeyTarget.v1")
        .or_else(|| get_str(defaults, "inputHotkeyTarget.v1"))
    {
        cfg.hotkeys.input_switch_target = v;
        ctx.keys_mapped += 1;
    }
    if let Some(raw_ih) = defaults
        .get("MonitorSwitch.inputHotkeys.v1")
        .or_else(|| defaults.get("inputHotkeys.v1"))
        .and_then(decode_json_or_direct)
    {
        if let Some(obj) = raw_ih.as_object() {
            if let Some(s) = str_field(obj, &["dp", "DP"]) {
                cfg.hotkeys.inputs.dp = s;
            }
            if let Some(s) = str_field(obj, &["hdmi1", "HDMI1"]) {
                cfg.hotkeys.inputs.hdmi1 = s;
            }
            if let Some(s) = str_field(obj, &["hdmi2", "HDMI2"]) {
                cfg.hotkeys.inputs.hdmi2 = s;
            }
            if let Some(s) = str_field(obj, &["usbc", "USBC", "typec"]) {
                cfg.hotkeys.inputs.usbc = s;
            }
            ctx.keys_mapped += 1;
        }
    }

    // 13. UI & appearance (`appearance-v1`, `showDockIcon`, `gpui.*`, `panel.show*`, etc.)
    if let Some(app_val) = defaults.get("appearance-v1").and_then(decode_json_or_direct) {
        apply_ui_appearance_json(&app_val, cfg);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "MonitorSwitch.showDockIcon") {
        cfg.ui.show_dock_icon = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "gpui.hud")
        .or_else(|| get_bool(defaults, "MiDisplay.showScreenHudOverlay"))
    {
        cfg.ui.show_hud = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "gpui.files") {
        cfg.ui.notify_files = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "gpui.devices") {
        cfg.ui.notify_devices = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "showMonitorVolumeOsd")
        .or_else(|| get_bool(defaults, "MonitorSwitch.showMonitorVolumeOsd"))
    {
        cfg.ui.show_monitor_volume_osd = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "panel.showDisplayCard")
        .or_else(|| get_bool(defaults, "MonitorSwitch.panel.showDisplayCard"))
    {
        cfg.ui.panel.show_display_card = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "panel.showPictureControls")
        .or_else(|| get_bool(defaults, "MonitorSwitch.panel.showPictureControls"))
    {
        cfg.ui.panel.show_picture_controls = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "panel.showDisplayPower")
        .or_else(|| get_bool(defaults, "MonitorSwitch.panel.showDisplayPower"))
    {
        cfg.ui.panel.show_display_power = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "panel.showTopologyRebuild")
        .or_else(|| get_bool(defaults, "MonitorSwitch.panel.showTopologyRebuild"))
    {
        cfg.ui.panel.show_topology_rebuild = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "showAudioMixerInPanel")
        .or_else(|| get_bool(defaults, "MonitorSwitch.showAudioMixerInPanel"))
    {
        cfg.ui.panel.show_audio_mixer = v;
        ctx.keys_mapped += 1;
    }

    // 14. Daemon & diagnostics
    if let Some(v) = get_bool(defaults, "MiDisplay.diagnostics.debugLoggingEnabled") {
        cfg.daemon.debug_logging = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "SMAppService.mainApp")
        .or_else(|| get_bool(defaults, "launchAtLogin"))
    {
        cfg.daemon.launch_at_login = v;
        ctx.keys_mapped += 1;
    }

    // 15. Engine overrides
    if let Some(v) = get_bool(defaults, "AudioOpusFallbackEnabled") {
        cfg.engine_overrides.audio_opus_fallback = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "kvmEngineV3Enabled") {
        cfg.engine_overrides.kvm_v3 = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "transferEngineV3Enabled") {
        cfg.engine_overrides.transfer_v3 = v;
        ctx.keys_mapped += 1;
    }

    // 16. State flags & recovery WAL
    if let Some(v) = get_bool(defaults, "MiDisplay.hasLaunchedBefore") {
        state.has_launched_before = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(defaults, "onboardingCompleted")
        .or_else(|| get_bool(defaults, "MiDisplay.onboardingCompleted"))
    {
        state.onboarding_completed = v;
        ctx.keys_mapped += 1;
    }
    if let Some(arr) = defaults
        .get("softDisabledDisplays")
        .or_else(|| defaults.get("MiDisplay.softDisabledDisplays"))
        .and_then(decode_json_or_direct)
        .and_then(|v| v.as_array().cloned())
    {
        state.recovery_wal.soft_disabled_displays = arr;
        ctx.keys_mapped += 1;
    }
    if let Some(arr) = defaults
        .get("gammaBackup")
        .or_else(|| defaults.get("MiDisplay.gammaBackup"))
        .and_then(decode_json_or_direct)
        .and_then(|v| v.as_array().cloned())
    {
        state.recovery_wal.gamma_backup = arr;
        ctx.keys_mapped += 1;
    }
}

fn migrate_windows(
    root: &Map<String, Value>,
    cfg: &mut ConfigV1,
    state: &mut StateV1,
    secrets: &mut SecretsV1,
    ctx: &mut MigrateCtx,
) {
    let reg = root
        .get("registry")
        .and_then(|v| v.as_object())
        .unwrap_or(root);

    // 0. Top-level extracted secrets object (`root["secrets"]["ble_tokens"]` emitted by LegacyRegistryExporter)
    if let Some(Value::Object(sec_obj)) = root.get("secrets") {
        if let Some(Value::Object(toks)) = sec_obj.get("ble_tokens") {
            for (mon_id, tok_val) in toks {
                if let Some(tok) = tok_val.as_str().filter(|s| !s.is_empty()) {
                    secrets.ble_tokens.insert(mon_id.clone(), tok.to_owned());
                    ctx.secrets_extracted += 1;
                }
            }
        }
    }

    // 1. Smart monitors (`Monitors` — both flat Registry JSON and nested `LegacyRegistryExporter` format,
    //    or legacy single `DeviceAddress` / `AdbAddress`)
    if let Some(raw_monitors) = reg.get("Monitors").and_then(decode_json_or_direct) {
        if let Some(arr) = raw_monitors.as_array() {
            let mut smart_list = Vec::new();
            for item in arr {
                if let Some(obj) = item.as_object() {
                    let id = str_field(obj, &["id", "Id", "uuid"]).unwrap_or_default();
                    if id.is_empty() {
                        continue;
                    }
                    let adb_obj = obj.get("adb").and_then(|v| v.as_object());
                    let ble_obj = obj
                        .get("ble")
                        .or_else(|| obj.get("bluetooth"))
                        .and_then(|v| v.as_object());

                    if let Some(tok) = ble_obj
                        .and_then(|b| str_field(b, &["token", "bleToken", "ble_token"]))
                        .or_else(|| str_field(obj, &["bleToken", "BleToken", "token"]))
                        .filter(|t| !t.is_empty())
                    {
                        secrets.ble_tokens.insert(id.clone(), tok);
                        ctx.secrets_extracted += 1;
                    }
                    if let Some(port) = obj
                        .get("last_known_local_port")
                        .or_else(|| obj.get("lastKnownLocalPort"))
                        .and_then(|v| v.as_u64())
                    {
                        state.last_known_local_ports.insert(id.clone(), port as u32);
                    }
                    smart_list.push(SmartMonitorConfig {
                        id,
                        name: str_field(obj, &["name", "Name"]).unwrap_or_default(),
                        linked_display_id: str_field(
                            obj,
                            &[
                                "linked_display_id",
                                "linkedDisplayId",
                                "linkedDisplayKey",
                                "monitorDevicePath",
                                "LinkedDisplayId",
                            ],
                        )
                        .unwrap_or_default(),
                        manual_display_override: bool_field(
                            obj,
                            &[
                                "manual_display_override",
                                "manualDisplayOverride",
                                "ManualDisplayOverride",
                            ],
                        )
                        .unwrap_or(false),
                        adb: SmartMonitorAdbConfig {
                            enabled: adb_obj
                                .and_then(|a| bool_field(a, &["enabled"]))
                                .or_else(|| bool_field(obj, &["adbEnabled", "AdbEnabled"]))
                                .unwrap_or(false),
                            address: normalize_adb_address(
                                &adb_obj
                                    .and_then(|a| str_field(a, &["address", "host"]))
                                    .or_else(|| {
                                        str_field(obj, &["adbAddress", "deviceAddress", "DeviceAddress"])
                                    })
                                    .unwrap_or_default(),
                            ),
                        },
                        ble: SmartMonitorBleConfig {
                            enabled: ble_obj
                                .and_then(|b| bool_field(b, &["enabled"]))
                                .or_else(|| bool_field(obj, &["bleEnabled", "BleEnabled"]))
                                .unwrap_or(false),
                            device_id: ble_obj
                                .and_then(|b| str_field(b, &["device_id", "deviceId"]))
                                .or_else(|| str_field(obj, &["bleDeviceId", "deviceId"]))
                                .unwrap_or_default(),
                            peripheral_id: ble_obj
                                .and_then(|b| {
                                    str_field(
                                        b,
                                        &["peripheral_id", "peripheralId", "bleAddress", "address"],
                                    )
                                })
                                .or_else(|| {
                                    str_field(obj, &["bleAddress", "peripheralId", "BleAddress"])
                                })
                                .unwrap_or_default(),
                        },
                    });
                }
            }
            cfg.displays.smart_monitors = smart_list;
            ctx.keys_mapped += 1;
        }
    } else if let Some(addr) = get_str(reg, "DeviceAddress")
        .or_else(|| get_str(reg, "AdbAddress"))
        .filter(|s| !s.is_empty())
    {
        cfg.displays.smart_monitors.push(SmartMonitorConfig {
            id: "legacy-win-monitor-1".to_owned(),
            name: String::new(),
            linked_display_id: String::new(),
            manual_display_override: false,
            adb: SmartMonitorAdbConfig {
                enabled: true,
                address: normalize_adb_address(&addr),
            },
            ble: SmartMonitorBleConfig::default(),
        });
        ctx.keys_mapped += 1;
    }

    // 2. SelectedMonitorId & HostId
    if let Some(sel) = get_str(reg, "SelectedMonitorId") {
        cfg.displays.selected_id = sel;
        ctx.keys_mapped += 1;
    }
    if let Some(hid) = get_str(reg, "HostId") {
        state.host_id = hid.clone();
        secrets.peer_identity.host_id = hid;
        ctx.keys_mapped += 1;
    }

    // 3. PeerLinkJson (private keys -> secrets.json; peer meta + workspace -> state.json)
    if let Some(Value::Object(pl)) = reg.get("PeerLinkJson").and_then(decode_json_or_direct) {
        migrate_peer_identity_object(&pl, state, secrets, ctx);
        if let Some(ul) = pl.get("unifiedLayout").or_else(|| pl.get("unified_layout")) {
            state.workspace.unified_layout = ul.clone();
            ctx.keys_mapped += 1;
        }
        if let Some(ro) = pl
            .get("rememberedOrigins")
            .or_else(|| pl.get("rememberedDisplayOrigins"))
        {
            state.workspace.remembered_display_origins = ro.clone();
            ctx.keys_mapped += 1;
        }
        if let Some(pt) = pl
            .get("physicalTopology")
            .or_else(|| pl.get("physical_topology"))
        {
            state.workspace.physical_topology = pt.clone();
            ctx.keys_mapped += 1;
        }
    }
    if let Some(slots) = reg
        .get("TrustedPeerSlots")
        .and_then(decode_json_or_direct)
        .and_then(|v| v.as_array().cloned())
    {
        state.peer_runtime.trusted_peer_slots = slots;
        ctx.keys_mapped += 1;
    }

    // 4. ManualDiagonalInchesMap, ExternalDisplaysJson + ForceAlphaOverlayKeys, Aliases, PortHostOverrides
    if let Some(Value::Object(diags)) = reg
        .get("ManualDiagonalInchesMap")
        .and_then(decode_json_or_direct)
    {
        for (k, v) in diags {
            if let Some(f) = v.as_f64() {
                cfg.displays.manual_diagonal_inches.insert(k.clone(), f);
            }
        }
        ctx.keys_mapped += 1;
    }
    if let Some(ext) = reg
        .get("ExternalDisplaysJson")
        .and_then(decode_json_or_direct)
    {
        migrate_external_displays_value(&ext, cfg, ctx);
    }
    if let Some(alpha_keys) = reg
        .get("ForceAlphaOverlayKeys")
        .and_then(decode_json_or_direct)
        .and_then(|v| v.as_array().cloned())
    {
        for key_val in alpha_keys {
            if let Some(k) = key_val.as_str() {
                if let Some(existing) = cfg.displays.external.iter_mut().find(|e| e.stable_id == k) {
                    existing.brightness_backend = BrightnessBackend::Alpha;
                } else {
                    cfg.displays.external.push(ExternalDisplayConfig {
                        stable_id: k.to_owned(),
                        edid_hardware_id: String::new(),
                        brightness_backend: BrightnessBackend::Alpha,
                        ports: Vec::new(),
                    });
                }
            }
        }
        ctx.keys_mapped += 1;
    }
    if let Some(Value::Object(aliases)) = reg
        .get("DisplayAliasesJson")
        .and_then(decode_json_or_direct)
    {
        for (k, v) in aliases {
            if let Some(s) = v.as_str() {
                cfg.displays.aliases.insert(k.clone(), s.to_owned());
            }
        }
        ctx.keys_mapped += 1;
    }
    if let Some(raw_maps) = reg
        .get("PortHostOverridesJson")
        .and_then(decode_json_or_direct)
    {
        migrate_port_host_overrides_value(&raw_maps, cfg, ctx);
    }

    // 5. Display & layout booleans
    if let Some(v) = get_bool(reg, "OffHostAutoDisconnectEnabled") {
        cfg.displays.off_host_auto_disconnect = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "SyncInputSwitch") {
        cfg.displays.sync_input_switch = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "LocalSeamWarpEnabled") {
        cfg.layout.local_seam_warp = v;
        ctx.keys_mapped += 1;
    }

    // 6. SoftKvmJson & top-level CrossMouseSpeed map
    if let Some(Value::Object(kvm)) = reg.get("SoftKvmJson").and_then(decode_json_or_direct) {
        if let Some(v) = bool_field(&kvm, &["enabled", "softKvmEnabled"]) {
            cfg.kvm.enabled = v;
        }
        if let Some(v) = bool_field(
            &kvm,
            &[
                "switchFocusFollow",
                "switch_focus_follow",
                "followFocusOnInputSwitch",
            ],
        ) {
            cfg.kvm.switch_focus_follow = v;
        }
        if let Some(v) = str_field(&kvm, &["toggleHotkey", "toggle_hotkey"]) {
            cfg.kvm.toggle_hotkey = v;
        }
        if let Some(Value::Object(speeds)) = kvm
            .get("crossMouseSpeed")
            .or_else(|| kvm.get("cross_mouse_speed"))
        {
            for (k, v) in speeds {
                if let Some(f) = v.as_f64() {
                    cfg.kvm.cross_mouse_speed.insert(k.clone(), f);
                }
            }
        }
        ctx.keys_mapped += 1;
    }
    if let Some(Value::Object(speeds)) = reg.get("CrossMouseSpeed").and_then(decode_json_or_direct)
    {
        for (k, v) in speeds {
            if let Some(f) = v.as_f64() {
                cfg.kvm.cross_mouse_speed.insert(k.clone(), f);
            }
        }
        ctx.keys_mapped += 1;
    }

    // 7. Clipboard
    if let Some(v) = get_bool(reg, "ClipboardSyncEnabled") {
        cfg.clipboard.enabled = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "DefaultPasteDirectory") {
        cfg.clipboard.default_paste_directory = v;
        ctx.keys_mapped += 1;
    }

    // 8. Audio
    if let Some(v) = get_bool(reg, "CaptureVolumeKeys") {
        cfg.audio.capture_volume_keys = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "AudioVolumeRoutingMode") {
        cfg.audio.volume_routing_mode = parse_volume_routing_mode(&v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "AutoSpeakerAec") {
        cfg.audio.auto_speaker_aec = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "AudioRouterViewMode") {
        cfg.audio.router_view_mode = parse_router_view_mode(&v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "AudioRouterExpanded") {
        cfg.audio.router_expanded = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "AudioMicExpanded") {
        cfg.audio.mic_expanded = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "AudioExpandedColumn") {
        cfg.audio.expanded_column = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "AudioFocusedOutputId") {
        cfg.audio.focused_output_id = v;
        ctx.keys_mapped += 1;
    }
    if let Some(Value::Object(offsets)) = reg
        .get("AudioEndpointAcousticOffsets")
        .and_then(decode_json_or_direct)
    {
        for (k, v) in offsets {
            if let Some(f) = v.as_f64() {
                cfg.audio.endpoint_acoustic_offsets_ms.insert(k.clone(), f);
            }
        }
        ctx.keys_mapped += 1;
    }

    // 9. Hotkeys (`GpuiBrightnessKeysEnabled`, `HotkeysJson`)
    if let Some(v) = get_bool(reg, "GpuiBrightnessKeysEnabled") {
        cfg.hotkeys.capture_brightness_keys = v;
        ctx.keys_mapped += 1;
    }
    if let Some(Value::Object(hk)) = reg.get("HotkeysJson").and_then(decode_json_or_direct) {
        if let Some(v) = hk
            .get("volumeTarget")
            .or_else(|| hk.get("volumeKeyTarget"))
            .and_then(parse_hotkey_target_value)
        {
            cfg.audio.volume_key_target = v;
        }
        if let Some(v) = hk
            .get("brightnessTarget")
            .or_else(|| hk.get("brightnessKeyTarget"))
            .and_then(parse_hotkey_target_value)
        {
            cfg.hotkeys.brightness_key_target = v;
        }
        if let Some(v) = str_field(&hk, &["brightnessUp", "brightness_up"]) {
            cfg.hotkeys.brightness_up = v;
        }
        if let Some(v) = str_field(&hk, &["brightnessDown", "brightness_down"]) {
            cfg.hotkeys.brightness_down = v;
        }
        if let Some(v) = hk
            .get("inputSwitchTarget")
            .or_else(|| hk.get("input_switch_target"))
            .and_then(parse_hotkey_target_value)
        {
            cfg.hotkeys.input_switch_target = v;
        }
        if let Some(inputs) = hk.get("inputs").and_then(|v| v.as_object()) {
            if let Some(s) = str_field(inputs, &["dp", "DP"]) {
                cfg.hotkeys.inputs.dp = s;
            }
            if let Some(s) = str_field(inputs, &["hdmi1", "HDMI1"]) {
                cfg.hotkeys.inputs.hdmi1 = s;
            }
            if let Some(s) = str_field(inputs, &["hdmi2", "HDMI2"]) {
                cfg.hotkeys.inputs.hdmi2 = s;
            }
            if let Some(s) = str_field(inputs, &["usbc", "USBC"]) {
                cfg.hotkeys.inputs.usbc = s;
            }
        }
        ctx.keys_mapped += 1;
    }

    // 10. UI (`GpuiPreferences`, `Gpui*NoticeEnabled`, `Show*`)
    if let Some(gp) = reg.get("GpuiPreferences").and_then(decode_json_or_direct) {
        apply_ui_appearance_json(&gp, cfg);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "GpuiHudEnabled") {
        cfg.ui.show_hud = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "GpuiFilesNoticeEnabled") {
        cfg.ui.notify_files = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "GpuiDevicesNoticeEnabled") {
        cfg.ui.notify_devices = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowMonitorVolumeOsd") {
        cfg.ui.show_monitor_volume_osd = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowDisplayCardInPanel") {
        cfg.ui.panel.show_display_card = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowPictureControlsInPanel") {
        cfg.ui.panel.show_picture_controls = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowDisplayPowerInPanel") {
        cfg.ui.panel.show_display_power = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowTopologyRebuildInPanel") {
        cfg.ui.panel.show_topology_rebuild = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "ShowAudioMixerInPanel") {
        cfg.ui.panel.show_audio_mixer = v;
        ctx.keys_mapped += 1;
    }

    // 11. Daemon, Engine Overrides & Recovery WAL
    if let Some(v) = get_bool(reg, "DebugLogging") {
        cfg.daemon.debug_logging = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "LaunchAtLogin").or_else(|| get_bool(reg, "RunAtStartup")) {
        cfg.daemon.launch_at_login = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "KvmEngineV3Enabled") {
        cfg.engine_overrides.kvm_v3 = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_bool(reg, "FirstRunSystemAuthPrompted") {
        state.first_run_system_auth_prompted = v;
        ctx.keys_mapped += 1;
    }
    if let Some(v) = reg.get("AudioMuteRecovery") {
        state.recovery_wal.audio_mute_recovery = Some(decode_json_or_direct(v).unwrap_or_else(|| v.clone()));
        ctx.keys_mapped += 1;
    }
    if let Some(v) = reg.get("AudioSessionMuteRecovery") {
        state.recovery_wal.audio_session_mute_recovery =
            Some(decode_json_or_direct(v).unwrap_or_else(|| v.clone()));
        ctx.keys_mapped += 1;
    }
    if let Some(v) = get_str(reg, "AudioDefaultRenderRecoveryUid") {
        state.recovery_wal.audio_default_render_recovery_uid = Some(v);
        ctx.keys_mapped += 1;
    }
}

fn migrate_peer_identity_object(
    pi: &Map<String, Value>,
    state: &mut StateV1,
    secrets: &mut SecretsV1,
    ctx: &mut MigrateCtx,
) {
    if let Some(hid) = str_field(pi, &["hostId", "host_id", "localHostId"]) {
        state.host_id = hid.clone();
        secrets.peer_identity.host_id = hid;
        ctx.keys_mapped += 1;
    }
    if let Some(k) = str_field(
        pi,
        &[
            "ed25519PrivateKeyHex",
            "ed25519_private_key_hex",
            "identityPrivateKeyRawHex",
            "localIdPrivHex",
            "privateKeyHex",
        ],
    )
    .filter(|s| !s.is_empty())
    {
        secrets.peer_identity.ed25519_private_key_hex = k;
        ctx.secrets_extracted += 1;
    }
    if let Some(k) = str_field(pi, &["x25519PrivateKeyHex", "x25519_private_key_hex"])
        .filter(|s| !s.is_empty())
    {
        secrets.peer_identity.x25519_private_key_hex = k;
        ctx.secrets_extracted += 1;
    }
    if let Some(Value::Object(pubkeys)) = pi
        .get("pairedPeerPublicKeys")
        .or_else(|| pi.get("paired_peer_public_keys"))
    {
        for (k, v) in pubkeys {
            if let Some(s) = v.as_str().filter(|s| !s.is_empty()) {
                secrets
                    .peer_identity
                    .paired_peer_public_keys
                    .insert(k.clone(), s.to_owned());
                ctx.secrets_extracted += 1;
            }
        }
    }
    // Real-world macOS `pairedPeer` / Windows `trustedPeer` nested object.
    if let Some(Value::Object(peer)) = pi.get("pairedPeer").or_else(|| pi.get("trustedPeer")) {
        let peer_id = str_field(peer, &["peerHostId", "hostId", "peer_host_id"]);
        if let Some(ref pid) = peer_id {
            state.peer_runtime.paired_peer_host_id = Some(pid.clone());
            ctx.keys_mapped += 1;
        }
        if let Some(name) = str_field(peer, &["peerHostName", "hostName", "name"]) {
            state.peer_runtime.paired_peer_name = Some(name);
            ctx.keys_mapped += 1;
        }
        if let Some(os) = str_field(peer, &["peerOs", "os", "osTag"]) {
            state.peer_runtime.paired_peer_os = Some(os);
            ctx.keys_mapped += 1;
        }
        if let Some(ip) = str_field(peer, &["lastIp", "lastIP", "lastPeerIp"]) {
            state.peer_runtime.last_ip = Some(ip);
            ctx.keys_mapped += 1;
        }
        if let Some(pubhex) = str_field(
            peer,
            &[
                "peerIdPubHex",
                "publicKeyRawHex",
                "identityPublicKeyRawHex",
                "publicKeyHex",
            ],
        )
        .filter(|s| !s.is_empty())
        {
            if let Some(pid) = peer_id.filter(|s| !s.is_empty()) {
                secrets
                    .peer_identity
                    .paired_peer_public_keys
                    .insert(pid, pubhex);
                ctx.secrets_extracted += 1;
            }
        }
    }
    if let Some(v) = str_field(pi, &["pairedPeerHostId", "paired_peer_host_id"]) {
        state.peer_runtime.paired_peer_host_id = Some(v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = str_field(pi, &["pairedPeerName", "paired_peer_name"]) {
        state.peer_runtime.paired_peer_name = Some(v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = str_field(pi, &["pairedPeerOs", "paired_peer_os"]) {
        state.peer_runtime.paired_peer_os = Some(v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = str_field(pi, &["lastIp", "last_ip", "lastPeerIp"]) {
        state.peer_runtime.last_ip = Some(v);
        ctx.keys_mapped += 1;
    }
    if let Some(v) = pi
        .get("lastClockBiasMs")
        .or_else(|| pi.get("last_clock_bias_ms"))
        .and_then(|v| v.as_f64())
    {
        state.peer_runtime.last_clock_bias_ms = Some(v);
        ctx.keys_mapped += 1;
    }
}

fn migrate_external_displays_value(val: &Value, cfg: &mut ConfigV1, ctx: &mut MigrateCtx) {
    let items: Vec<(&str, &Map<String, Value>)> = match val {
        Value::Array(arr) => arr
            .iter()
            .filter_map(|v| {
                let obj = v.as_object()?;
                let key = obj
                    .get("stable_id")
                    .or_else(|| obj.get("stableId"))
                    .or_else(|| obj.get("displayKey"))
                    .or_else(|| obj.get("id"))
                    .and_then(|s| s.as_str())?;
                Some((key, obj))
            })
            .collect(),
        Value::Object(map) => map
            .iter()
            .filter_map(|(k, v)| Some((k.as_str(), v.as_object()?)))
            .collect(),
        _ => return,
    };

    for (stable_id, obj) in items {
        let brightness_backend = if let Some(backend_str) =
            str_field(obj, &["brightnessBackend", "brightness_backend"])
        {
            match backend_str.to_ascii_lowercase().as_str() {
                "gamma" => BrightnessBackend::Gamma,
                "alpha" => BrightnessBackend::Alpha,
                _ => BrightnessBackend::Auto,
            }
        } else if bool_field(obj, &["forceAlphaOverlay", "force_alpha_overlay"]).unwrap_or(false) {
            BrightnessBackend::Alpha
        } else if bool_field(obj, &["forceSoftwareGamma", "force_software_gamma"]).unwrap_or(false)
        {
            BrightnessBackend::Gamma
        } else {
            BrightnessBackend::Auto
        };
        let ports = obj
            .get("ports")
            .and_then(|v| v.as_array())
            .map(|arr| {
                arr.iter()
                    .filter_map(|p| {
                        let po = p.as_object()?;
                        Some(DdcPortConfig {
                            opcode: po.get("opcode").and_then(|v| v.as_u64()).unwrap_or(96) as u8,
                            code: po.get("code").and_then(|v| v.as_u64()).unwrap_or(0) as u16,
                            label: str_field(po, &["label", "name"]).unwrap_or_default(),
                        })
                    })
                    .collect()
            })
            .unwrap_or_default();

        cfg.displays.external.push(ExternalDisplayConfig {
            stable_id: stable_id.to_owned(),
            edid_hardware_id: str_field(
                obj,
                &["edidHardwareId", "edid_hardware_id", "edidKey", "hardwareId"],
            )
            .unwrap_or_default(),
            brightness_backend,
            ports,
        });
    }
    ctx.keys_mapped += 1;
}

fn migrate_port_host_overrides_value(val: &Value, cfg: &mut ConfigV1, ctx: &mut MigrateCtx) {
    let Some(obj) = val.as_object() else {
        return;
    };
    for (disp_id, ports_val) in obj {
        if let Some(ports_map) = ports_val.as_object() {
            let mut sub = BTreeMap::new();
            for (port, host_val) in ports_map {
                let binding_opt = if let Some(hs) = host_val.as_str() {
                    Some(match hs.to_ascii_lowercase().as_str() {
                        "mac" | "macos" => PortHostBinding::Mac,
                        "win" | "windows" => PortHostBinding::Win,
                        _ => PortHostBinding::Auto,
                    })
                } else {
                    // Windows `PortHostOverridesJson` integer encoding: 0 = win, 1 = mac
                    host_val.as_i64().map(|code| match code {
                        0 => PortHostBinding::Win,
                        1 => PortHostBinding::Mac,
                        _ => PortHostBinding::Auto,
                    })
                };
                if let Some(binding) = binding_opt {
                    sub.insert(port.clone(), binding);
                }
            }
            if !sub.is_empty() {
                cfg.displays.port_host_overrides.insert(disp_id.clone(), sub);
            }
        }
    }
    ctx.keys_mapped += 1;
}

fn parse_hotkey_target_value(val: &Value) -> Option<String> {
    if let Some(s) = val.as_str().filter(|s| !s.is_empty()) {
        return Some(s.to_owned());
    }
    if let Some(obj) = val.as_object() {
        let mode = str_field(obj, &["mode", "kind", "target"])?.to_ascii_lowercase();
        return match mode.as_str() {
            "cursor" | "selected" | "all" => Some(mode),
            "monitor" | "specific" => {
                let mid = str_field(obj, &["monitorId", "monitor_id", "id"])?;
                if mid.is_empty() {
                    None
                } else {
                    Some(format!("monitor:{mid}"))
                }
            }
            _ => None,
        };
    }
    None
}

fn apply_ui_appearance_json(val: &Value, cfg: &mut ConfigV1) {
    let Some(obj) = val.as_object() else {
        return;
    };
    if let Some(theme) = str_field(obj, &["theme", "surface", "style"]) {
        cfg.ui.theme = match theme.to_ascii_lowercase().as_str() {
            "soft" | "neumorphic" | "neomorphic" => UiTheme::Soft,
            _ => UiTheme::Glass,
        };
    }
    if let Some(app) = str_field(obj, &["appearance", "mode", "colorScheme"]) {
        cfg.ui.appearance = match app.to_ascii_lowercase().as_str() {
            "light" => UiAppearance::Light,
            "dark" => UiAppearance::Dark,
            _ => UiAppearance::System,
        };
    }
    if let Some(depth) = obj
        .get("emboss_depth")
        .or_else(|| obj.get("embossDepth"))
        .or_else(|| obj.get("depth"))
        .and_then(|v| v.as_u64())
    {
        cfg.ui.emboss_depth = depth.min(100) as u8;
    }
    if let Some(v) = bool_field(obj, &["show_picture_controls", "showPictureControls"]) {
        cfg.ui.panel.show_picture_controls = v;
    }
    if let Some(v) = bool_field(obj, &["show_audio_mixer", "showAudioMixer"]) {
        cfg.ui.panel.show_audio_mixer = v;
    }
    if let Some(v) = bool_field(obj, &["show_display_power", "showDisplayPower"]) {
        cfg.ui.panel.show_display_power = v;
    }
    if let Some(v) = bool_field(obj, &["show_topology_rebuild", "showTopologyRebuild"]) {
        cfg.ui.panel.show_topology_rebuild = v;
    }
}

fn parse_volume_routing_mode(s: &str) -> VolumeRoutingMode {
    match s.trim().to_ascii_lowercase().as_str() {
        "always_cursor_monitor" | "alwayscursormonitor" => VolumeRoutingMode::AlwaysCursorMonitor,
        _ => VolumeRoutingMode::FollowActiveOutput,
    }
}

fn parse_router_view_mode(s: &str) -> AudioRouterViewMode {
    match s.trim().to_ascii_lowercase().as_str() {
        "matrix" => AudioRouterViewMode::Matrix,
        "dial" => AudioRouterViewMode::Dial,
        _ => AudioRouterViewMode::Tape,
    }
}

fn decode_json_or_direct(v: &Value) -> Option<Value> {
    match v {
        Value::String(s) => serde_json::from_str(s).ok(),
        other => Some(other.clone()),
    }
}

fn str_field(obj: &Map<String, Value>, keys: &[&str]) -> Option<String> {
    for k in keys {
        if let Some(s) = obj.get(*k).and_then(|v| v.as_str()) {
            return Some(s.to_owned());
        }
    }
    None
}

fn bool_field(obj: &Map<String, Value>, keys: &[&str]) -> Option<bool> {
    for k in keys {
        if let Some(v) = obj.get(*k) {
            if let Some(b) = v.as_bool() {
                return Some(b);
            }
            if let Some(i) = v.as_i64() {
                return Some(i != 0);
            }
        }
    }
    None
}

fn get_str(map: &Map<String, Value>, key: &str) -> Option<String> {
    map.get(key).and_then(|v| v.as_str()).map(ToOwned::to_owned)
}

fn get_bool(map: &Map<String, Value>, key: &str) -> Option<bool> {
    bool_field(map, &[key])
}

fn current_utc_iso8601() -> String {
    let secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    // Compact RFC3339-compatible UTC epoch timestamp without external chrono dependency.
    format!("unix:{secs}Z")
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::paths::StoragePaths;
    use crate::storage::StorageManager;
    use serde_json::json;

    #[test]
    fn macos_legacy_migration_extracts_secrets_and_is_idempotent() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let mgr = StorageManager::open(paths.clone()).unwrap();

        let snapshot = json!({
            "defaults": {
                "MonitorSwitch.monitors.v2": [{
                    "id": "550e8400-e29b-41d4-a716-446655440000",
                    "name": "Xiaomi 27",
                    "linkedDisplayId": "disp:uuid:ABC",
                    "adb": { "enabled": true, "address": "192.168.1.42" },
                    "bluetooth": { "enabled": true, "deviceId": "a3f91c02", "token": "TOP_SECRET_BLE_TOKEN" }
                }],
                "MonitorSwitch.selectedMonitorId": "550e8400-e29b-41d4-a716-446655440000",
                "g3-display-aliases": { "edid:1234": "Studio" },
                "g4-display-maps": { "edid:1234": { "29": "mac", "23": "win" } },
                "appearance-v1": { "theme": "soft", "appearance": "dark", "embossDepth": 64 },
                "gpui.hud": false,
                "gpui.files": true,
                "gpui.devices": false,
                "MiDisplay.synergy.softKvmEnabled": true,
                "MiDisplay.synergy.crossMouseSpeed.A1B2C3D4.E5F60718": 1.25,
                "com.midisplay.audio.userAcousticOffsetMs.local:Speaker": 12.5,
                "MiDisplay.diagnostics.debugLoggingEnabled": true
            },
            "peer_identity": {
                "hostId": "A1B2C3D4",
                "identityPrivateKeyRawHex": "deadbeef",
                "pairedPeer": {
                    "hostId": "E5F60718",
                    "hostName": "WinDesk",
                    "os": "windows",
                    "publicKeyRawHex": "04aabbcc"
                },
                "lastClockBiasMs": 1.5
            },
            "display_workspace": {
                "unifiedLayout": { "nodes": [] },
                "manualDiagonalInches": { "edid:1234": 27.0 }
            }
        });

        let report = mgr
            .migrate_legacy(LegacySource::MacosDefaults, &snapshot, false, false)
            .unwrap();
        assert!(report.migrated);
        assert!(report.legacy_preserved);
        assert_eq!(report.secrets_extracted, 3);

        // Verify config.toml NEVER contains plaintext secrets!
        let toml_on_disk = std::fs::read_to_string(&paths.config_file).unwrap();
        assert!(!toml_on_disk.contains("TOP_SECRET_BLE_TOKEN"));
        assert!(!toml_on_disk.contains("deadbeef"));

        // Verify secret landed safely in secrets.json!
        assert_eq!(
            mgr.get_ble_token("550e8400-e29b-41d4-a716-446655440000")
                .as_deref(),
            Some("TOP_SECRET_BLE_TOKEN")
        );
        assert_eq!(
            mgr.get_peer_identity_secrets().ed25519_private_key_hex,
            "deadbeef"
        );

        let cfg = mgr.config_snapshot();
        assert_eq!(cfg.ui.theme, UiTheme::Soft);
        assert_eq!(cfg.ui.appearance, UiAppearance::Dark);
        assert_eq!(cfg.ui.emboss_depth, 64);
        assert_eq!(cfg.displays.smart_monitors[0].adb.address, "192.168.1.42:5555");
        assert_eq!(cfg.displays.smart_monitors[0].ble.device_id, "A3F91C02");
        assert_eq!(cfg.displays.aliases.get("edid:1234").map(String::as_str), Some("Studio"));

        // Idempotent second run without force skips re-migration.
        let report2 = mgr
            .migrate_legacy(LegacySource::MacosDefaults, &snapshot, false, false)
            .unwrap();
        assert!(report2.already_migrated);
        assert!(!report2.migrated);
    }

    #[test]
    fn windows_legacy_migration_maps_registry_keys_and_extracts_secrets() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let mgr = StorageManager::open(paths.clone()).unwrap();

        let snapshot = json!({
            "Monitors": serde_json::to_string(&json!([{
                "id": "win-smart-1",
                "name": "Mi 4K",
                "adbEnabled": true,
                "adbAddress": "10.0.0.8",
                "bleEnabled": true,
                "bleDeviceId": "11223344",
                "bleToken": "WIN_BLE_SECRET"
            }])).unwrap(),
            "SelectedMonitorId": "win-smart-1",
            "HostId": "12345678",
            "PeerLinkJson": serde_json::to_string(&json!({
                "localHostId": "12345678",
                "localIdPrivHex": "winpriv99",
                "trustedPeer": {
                    "peerHostId": "AABBCCDD",
                    "peerHostName": "MacBook",
                    "peerOs": "macos",
                    "peerIdPubHex": "04ffeedd"
                }
            })).unwrap(),
            "DisplayAliasesJson": "{\"edid:win1\":\"Work\"}",
            "ForceAlphaOverlayKeys": "[\"edid:win1\"]",
            "GpuiPreferences": "{\"theme\":\"soft\",\"appearance\":\"light\",\"embossDepth\":42}",
            "GpuiHudEnabled": true,
            "DebugLogging": true,
            "KvmEngineV3Enabled": true,
            "AudioDefaultRenderRecoveryUid": "endpoint-uid-1"
        });

        let report = mgr
            .migrate_legacy(LegacySource::WindowsRegistry, &snapshot, false, false)
            .unwrap();
        assert!(report.migrated);
        assert_eq!(report.secrets_extracted, 3);
        assert_eq!(
            mgr.get_peer_identity_secrets().ed25519_private_key_hex,
            "winpriv99"
        );
        assert_eq!(
            mgr.get_peer_identity_secrets()
                .paired_peer_public_keys
                .get("AABBCCDD")
                .map(String::as_str),
            Some("04ffeedd")
        );
        assert_eq!(
            mgr.get_ble_token("win-smart-1").as_deref(),
            Some("WIN_BLE_SECRET")
        );
        let cfg = mgr.config_snapshot();
        assert_eq!(cfg.displays.external[0].brightness_backend, BrightnessBackend::Alpha);
        assert_eq!(cfg.ui.emboss_depth, 42);
        assert_eq!(
            mgr.state_snapshot()
                .recovery_wal
                .audio_default_render_recovery_uid
                .as_deref(),
            Some("endpoint-uid-1")
        );
    }

    #[test]
    fn windows_legacy_registry_exporter_full_contract_parity() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let mgr = StorageManager::open(paths).unwrap();

        // Exact JSON structure produced by `windows/LegacyRegistryExporter.h`
        let exported_snapshot = json!({
            "schema_version": 1,
            "source": "windows_registry",
            "registry": {
                "Monitors": [{
                    "id": "win-nested-1",
                    "name": "Xiaomi MiniLED",
                    "linked_display_id": "disp:win:MONITOR_1",
                    "manual_display_override": true,
                    "last_known_local_port": 29,
                    "adb": { "enabled": true, "address": "192.168.50.10" },
                    "ble": { "enabled": true, "device_id": "aabbccdd", "peripheral_id": "AA:BB:CC:DD:EE:FF", "has_token": true }
                }],
                "ExternalDisplaysJson": [{
                    "displayKey": "edid:DEL-41A0",
                    "forceSoftwareGamma": true,
                    "ports": [{ "opcode": 96, "code": 15, "label": "DP" }]
                }],
                "PortHostOverridesJson": {
                    "edid:DEL-41A0": { "15": 0, "17": 1 }
                },
                "SoftKvmJson": {
                    "enabled": true,
                    "followFocusOnInputSwitch": true,
                    "toggleHotkey": "Ctrl+Alt+K"
                },
                "CrossMouseSpeed": {
                    "11223344.55667788": 1.35
                },
                "HotkeysJson": {
                    "volumeTarget": { "mode": "monitor", "monitorId": "win-nested-1" },
                    "brightnessTarget": { "mode": "cursor" },
                    "inputSwitchTarget": { "mode": "all" }
                },
                "GpuiPreferences": {
                    "theme": "soft",
                    "appearance": "dark",
                    "emboss_depth": 62,
                    "show_display_power": false,
                    "show_topology_rebuild": false
                },
                "AudioMuteRecovery": "tab\tseparated\traw_wal"
            },
            "secrets": {
                "ble_tokens": {
                    "win-nested-1": "NESTED_WIN_BLE_SECRET"
                }
            }
        });

        let report = mgr
            .migrate_legacy(LegacySource::WindowsRegistry, &exported_snapshot, false, false)
            .unwrap();
        assert!(report.migrated);
        assert_eq!(report.secrets_extracted, 1);
        assert_eq!(
            mgr.get_ble_token("win-nested-1").as_deref(),
            Some("NESTED_WIN_BLE_SECRET")
        );

        let cfg = mgr.config_snapshot();
        assert_eq!(cfg.displays.smart_monitors.len(), 1);
        let sm = &cfg.displays.smart_monitors[0];
        assert_eq!(sm.linked_display_id, "disp:win:MONITOR_1");
        assert!(sm.manual_display_override);
        assert_eq!(sm.adb.address, "192.168.50.10:5555");
        assert_eq!(sm.ble.device_id, "AABBCCDD");
        assert_eq!(sm.ble.peripheral_id, "AA:BB:CC:DD:EE:FF");

        assert_eq!(cfg.displays.external.len(), 1);
        assert_eq!(cfg.displays.external[0].stable_id, "edid:DEL-41A0");
        assert_eq!(
            cfg.displays.external[0].brightness_backend,
            BrightnessBackend::Gamma
        );

        let port_map = &cfg.displays.port_host_overrides["edid:DEL-41A0"];
        assert_eq!(port_map.get("15"), Some(&PortHostBinding::Win));
        assert_eq!(port_map.get("17"), Some(&PortHostBinding::Mac));

        assert!(cfg.kvm.switch_focus_follow);
        assert_eq!(
            cfg.kvm.cross_mouse_speed.get("11223344.55667788"),
            Some(&1.35)
        );
        assert_eq!(cfg.audio.volume_key_target, "monitor:win-nested-1");
        assert_eq!(cfg.hotkeys.brightness_key_target, "cursor");
        assert_eq!(cfg.hotkeys.input_switch_target, "all");
        assert!(!cfg.ui.panel.show_display_power);
        assert!(!cfg.ui.panel.show_topology_rebuild);

        let st = mgr.state_snapshot();
        assert_eq!(st.last_known_local_ports.get("win-nested-1"), Some(&29));
        assert_eq!(
            st.recovery_wal.audio_mute_recovery,
            Some(json!("tab\tseparated\traw_wal"))
        );
    }
}
