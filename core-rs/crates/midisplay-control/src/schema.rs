//! Schema v1 data models for `config.toml`, `state.json`, and `secrets.json` (§2.2, §2.3).

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use zeroize::Zeroize;

pub const CONFIG_SCHEMA_VERSION: u32 = 1;
pub const STATE_SCHEMA_VERSION: u32 = 1;
pub const SECRETS_SCHEMA_VERSION: u32 = 1;

/// Validation error with dotted field path and optional 1-based TOML line number.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConfigValidationError {
    pub path: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub line: Option<usize>,
    pub message: String,
}

impl ConfigValidationError {
    pub fn new(path: impl Into<String>, message: impl Into<String>) -> Self {
        Self {
            path: path.into(),
            line: None,
            message: message.into(),
        }
    }

    pub fn with_line(path: impl Into<String>, line: usize, message: impl Into<String>) -> Self {
        Self {
            path: path.into(),
            line: Some(line),
            message: message.into(),
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum StartupMode {
    #[default]
    EngineAndTray,
    Headless,
}

impl StartupMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::EngineAndTray => "engine_and_tray",
            Self::Headless => "headless",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum UiTheme {
    #[default]
    Glass,
    Soft,
}

impl UiTheme {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Glass => "glass",
            Self::Soft => "soft",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum UiAppearance {
    #[default]
    System,
    Light,
    Dark,
}

impl UiAppearance {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::System => "system",
            Self::Light => "light",
            Self::Dark => "dark",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum PortHostBinding {
    Mac,
    Win,
    #[default]
    Auto,
}

impl PortHostBinding {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Mac => "mac",
            Self::Win => "win",
            Self::Auto => "auto",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum BrightnessBackend {
    #[default]
    Auto,
    Gamma,
    Alpha,
}

impl BrightnessBackend {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::Gamma => "gamma",
            Self::Alpha => "alpha",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum VolumeRoutingMode {
    #[default]
    FollowActiveOutput,
    AlwaysCursorMonitor,
}

impl VolumeRoutingMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::FollowActiveOutput => "follow_active_output",
            Self::AlwaysCursorMonitor => "always_cursor_monitor",
        }
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AudioRouterViewMode {
    #[default]
    Tape,
    Matrix,
    Dial,
}

impl AudioRouterViewMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Tape => "tape",
            Self::Matrix => "matrix",
            Self::Dial => "dial",
        }
    }
}

fn default_schema_version() -> u32 {
    CONFIG_SCHEMA_VERSION
}

fn default_true() -> bool {
    true
}

fn default_emboss_depth() -> u8 {
    50
}

fn default_toggle_hotkey() -> String {
    #[cfg(windows)]
    {
        "Ctrl+Alt+K".to_owned()
    }
    #[cfg(not(windows))]
    {
        "Ctrl+Cmd+K".to_owned()
    }
}

fn default_cursor_target() -> String {
    "cursor".to_owned()
}

fn default_expanded_column() -> String {
    "mic".to_owned()
}

/// Complete declarative `config.toml` Schema v1 (§2.2).
/// Never holds plaintext BLE tokens or Peer private keys.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ConfigV1 {
    #[serde(default = "default_schema_version")]
    pub schema_version: u32,
    #[serde(default)]
    pub daemon: DaemonConfig,
    #[serde(default)]
    pub ui: UiConfig,
    #[serde(default)]
    pub displays: DisplaysConfig,
    #[serde(default)]
    pub layout: LayoutConfig,
    #[serde(default)]
    pub peer: PeerConfig,
    #[serde(default)]
    pub kvm: KvmConfig,
    #[serde(default)]
    pub clipboard: ClipboardConfig,
    #[serde(default)]
    pub audio: AudioConfig,
    #[serde(default)]
    pub hotkeys: HotkeysConfig,
    #[serde(default)]
    pub engine_overrides: EngineOverridesConfig,
}

impl Default for ConfigV1 {
    fn default() -> Self {
        Self {
            schema_version: CONFIG_SCHEMA_VERSION,
            daemon: DaemonConfig::default(),
            ui: UiConfig::default(),
            displays: DisplaysConfig::default(),
            layout: LayoutConfig::default(),
            peer: PeerConfig::default(),
            kvm: KvmConfig::default(),
            clipboard: ClipboardConfig::default(),
            audio: AudioConfig::default(),
            hotkeys: HotkeysConfig::default(),
            engine_overrides: EngineOverridesConfig::default(),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct DaemonConfig {
    #[serde(default)]
    pub launch_at_login: bool,
    #[serde(default)]
    pub startup_mode: StartupMode,
    #[serde(default)]
    pub debug_logging: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct UiConfig {
    #[serde(default)]
    pub show_dock_icon: bool,
    #[serde(default)]
    pub theme: UiTheme,
    #[serde(default)]
    pub appearance: UiAppearance,
    #[serde(default = "default_emboss_depth")]
    pub emboss_depth: u8,
    #[serde(default = "default_true")]
    pub show_hud: bool,
    #[serde(default)]
    pub show_monitor_volume_osd: bool,
    #[serde(default = "default_true")]
    pub notify_files: bool,
    #[serde(default = "default_true")]
    pub notify_devices: bool,
    #[serde(default)]
    pub panel: UiPanelConfig,
}

impl Default for UiConfig {
    fn default() -> Self {
        Self {
            show_dock_icon: false,
            theme: UiTheme::Glass,
            appearance: UiAppearance::System,
            emboss_depth: 50,
            show_hud: true,
            show_monitor_volume_osd: false,
            notify_files: true,
            notify_devices: true,
            panel: UiPanelConfig::default(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct UiPanelConfig {
    #[serde(default = "default_true")]
    pub show_display_card: bool,
    #[serde(default = "default_true")]
    pub show_picture_controls: bool,
    #[serde(default = "default_true")]
    pub show_display_power: bool,
    #[serde(default = "default_true")]
    pub show_topology_rebuild: bool,
    #[serde(default = "default_true")]
    pub show_audio_mixer: bool,
}

impl Default for UiPanelConfig {
    fn default() -> Self {
        Self {
            show_display_card: true,
            show_picture_controls: true,
            show_display_power: true,
            show_topology_rebuild: true,
            show_audio_mixer: true,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct DisplaysConfig {
    #[serde(default)]
    pub selected_id: String,
    #[serde(default)]
    pub sync_input_switch: bool,
    #[serde(default = "default_true")]
    pub off_host_auto_disconnect: bool,
    #[serde(default)]
    pub manual_diagonal_inches: BTreeMap<String, f64>,
    #[serde(default)]
    pub aliases: BTreeMap<String, String>,
    #[serde(default)]
    pub port_host_overrides: BTreeMap<String, BTreeMap<String, PortHostBinding>>,
    #[serde(default)]
    pub smart_monitors: Vec<SmartMonitorConfig>,
    #[serde(default)]
    pub external: Vec<ExternalDisplayConfig>,
}

impl Default for DisplaysConfig {
    fn default() -> Self {
        Self {
            selected_id: String::new(),
            sync_input_switch: false,
            off_host_auto_disconnect: true,
            manual_diagonal_inches: BTreeMap::new(),
            aliases: BTreeMap::new(),
            port_host_overrides: BTreeMap::new(),
            smart_monitors: Vec::new(),
            external: Vec::new(),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SmartMonitorConfig {
    pub id: String,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub linked_display_id: String,
    #[serde(default)]
    pub manual_display_override: bool,
    #[serde(default)]
    pub adb: SmartMonitorAdbConfig,
    #[serde(default)]
    pub ble: SmartMonitorBleConfig,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SmartMonitorAdbConfig {
    #[serde(default)]
    pub enabled: bool,
    #[serde(default)]
    pub address: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SmartMonitorBleConfig {
    #[serde(default)]
    pub enabled: bool,
    #[serde(default)]
    pub device_id: String,
    #[serde(default)]
    pub peripheral_id: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ExternalDisplayConfig {
    pub stable_id: String,
    #[serde(default)]
    pub edid_hardware_id: String,
    #[serde(default)]
    pub brightness_backend: BrightnessBackend,
    #[serde(default)]
    pub ports: Vec<DdcPortConfig>,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct DdcPortConfig {
    pub opcode: u8,
    pub code: u16,
    #[serde(default)]
    pub label: String,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LayoutConfig {
    #[serde(default = "default_true")]
    pub local_seam_warp: bool,
}

impl Default for LayoutConfig {
    fn default() -> Self {
        Self {
            local_seam_warp: true,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct PeerConfig {
    #[serde(default)]
    pub lan_discovery_authorized: bool,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct KvmConfig {
    #[serde(default = "default_true")]
    pub enabled: bool,
    #[serde(default)]
    pub switch_focus_follow: bool,
    #[serde(default = "default_toggle_hotkey")]
    pub toggle_hotkey: String,
    #[serde(default)]
    pub cross_mouse_speed: BTreeMap<String, f64>,
}

impl Default for KvmConfig {
    fn default() -> Self {
        Self {
            enabled: true,
            switch_focus_follow: false,
            toggle_hotkey: default_toggle_hotkey(),
            cross_mouse_speed: BTreeMap::new(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ClipboardConfig {
    #[serde(default = "default_true")]
    pub enabled: bool,
    #[serde(default)]
    pub default_paste_directory: String,
}

impl Default for ClipboardConfig {
    fn default() -> Self {
        Self {
            enabled: true,
            default_paste_directory: String::new(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct AudioConfig {
    #[serde(default = "default_true")]
    pub capture_volume_keys: bool,
    #[serde(default)]
    pub volume_routing_mode: VolumeRoutingMode,
    #[serde(default = "default_cursor_target")]
    pub volume_key_target: String,
    #[serde(default = "default_true")]
    pub auto_speaker_aec: bool,
    #[serde(default)]
    pub router_view_mode: AudioRouterViewMode,
    #[serde(default)]
    pub router_expanded: bool,
    #[serde(default = "default_true")]
    pub mic_expanded: bool,
    #[serde(default = "default_expanded_column")]
    pub expanded_column: String,
    #[serde(default)]
    pub focused_output_id: String,
    #[serde(default)]
    pub endpoint_acoustic_offsets_ms: BTreeMap<String, f64>,
}

impl Default for AudioConfig {
    fn default() -> Self {
        Self {
            capture_volume_keys: true,
            volume_routing_mode: VolumeRoutingMode::FollowActiveOutput,
            volume_key_target: default_cursor_target(),
            auto_speaker_aec: true,
            router_view_mode: AudioRouterViewMode::Tape,
            router_expanded: false,
            mic_expanded: true,
            expanded_column: default_expanded_column(),
            focused_output_id: String::new(),
            endpoint_acoustic_offsets_ms: BTreeMap::new(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HotkeysConfig {
    #[serde(default = "default_true")]
    pub capture_brightness_keys: bool,
    #[serde(default = "default_cursor_target")]
    pub brightness_key_target: String,
    #[serde(default)]
    pub brightness_up: String,
    #[serde(default)]
    pub brightness_down: String,
    #[serde(default = "default_cursor_target")]
    pub input_switch_target: String,
    #[serde(default)]
    pub inputs: InputHotkeysConfig,
}

impl Default for HotkeysConfig {
    fn default() -> Self {
        Self {
            capture_brightness_keys: true,
            brightness_key_target: default_cursor_target(),
            brightness_up: String::new(),
            brightness_down: String::new(),
            input_switch_target: default_cursor_target(),
            inputs: InputHotkeysConfig::default(),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct InputHotkeysConfig {
    #[serde(default)]
    pub dp: String,
    #[serde(default)]
    pub hdmi1: String,
    #[serde(default)]
    pub hdmi2: String,
    #[serde(default)]
    pub usbc: String,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct EngineOverridesConfig {
    #[serde(default = "default_true")]
    pub audio_opus_fallback: bool,
    #[serde(default = "default_true")]
    pub kvm_v3: bool,
    #[serde(default = "default_true")]
    pub transfer_v3: bool,
}

impl Default for EngineOverridesConfig {
    fn default() -> Self {
        Self {
            audio_opus_fallback: true,
            kvm_v3: true,
            transfer_v3: true,
        }
    }
}

impl ConfigV1 {
    /// Normalizes canonical fields (e.g. bare IP ADB address -> `:5555`).
    pub fn normalize(&mut self) {
        for sm in &mut self.displays.smart_monitors {
            sm.adb.address = normalize_adb_address(&sm.adb.address);
            sm.ble.device_id = sm.ble.device_id.trim().to_ascii_uppercase();
        }
    }

    /// Runs full semantic validation against §2.2 constraints.
    pub fn validate(&self) -> Vec<ConfigValidationError> {
        let mut errors = Vec::new();
        if self.schema_version != CONFIG_SCHEMA_VERSION {
            errors.push(ConfigValidationError::new(
                "schema_version",
                format!(
                    "unsupported schema_version {} (expected {})",
                    self.schema_version, CONFIG_SCHEMA_VERSION
                ),
            ));
        }

        if self.ui.emboss_depth > 100 {
            errors.push(ConfigValidationError::new(
                "ui.emboss_depth",
                format!(
                    "emboss_depth {} out of range 0..=100",
                    self.ui.emboss_depth
                ),
            ));
        }

        for (k, &v) in &self.displays.manual_diagonal_inches {
            if !v.is_finite() || !(5.0..=200.0).contains(&v) {
                errors.push(ConfigValidationError::new(
                    format!("displays.manual_diagonal_inches.{k}"),
                    format!("manual_diagonal_inches {v} must be within 5.0..=200.0"),
                ));
            }
        }

        for (k, alias) in &self.displays.aliases {
            let count = alias.trim().chars().count();
            if !(1..=16).contains(&count) {
                errors.push(ConfigValidationError::new(
                    format!("displays.aliases.{k}"),
                    format!("display alias length {count} must be within 1..=16 chars"),
                ));
            }
        }

        let mut seen_smart_ids = std::collections::BTreeSet::new();
        for (idx, sm) in self.displays.smart_monitors.iter().enumerate() {
            let id = sm.id.trim();
            if id.is_empty() {
                errors.push(ConfigValidationError::new(
                    format!("displays.smart_monitors[{idx}].id"),
                    "smart monitor id cannot be empty",
                ));
            } else if !seen_smart_ids.insert(id.to_owned()) {
                errors.push(ConfigValidationError::new(
                    format!("displays.smart_monitors[{idx}].id"),
                    format!("duplicate smart monitor id '{id}'"),
                ));
            }
            if !sm.ble.device_id.is_empty()
                && (sm.ble.device_id.len() != 8
                    || !sm.ble.device_id.chars().all(|c| c.is_ascii_hexdigit()))
            {
                errors.push(ConfigValidationError::new(
                    format!("displays.smart_monitors[{idx}].ble.device_id"),
                    "ble.device_id must be 8 hex chars or empty",
                ));
            }
        }

        for (idx, ext) in self.displays.external.iter().enumerate() {
            if ext.stable_id.trim().is_empty() {
                errors.push(ConfigValidationError::new(
                    format!("displays.external[{idx}].stable_id"),
                    "external display stable_id cannot be empty",
                ));
            }
        }

        for (k, &v) in &self.kvm.cross_mouse_speed {
            if !v.is_finite() || !(0.25..=2.0).contains(&v) {
                errors.push(ConfigValidationError::new(
                    format!("kvm.cross_mouse_speed.{k}"),
                    format!("cross_mouse_speed {v} must be within 0.25..=2.00"),
                ));
            }
        }

        if !matches!(
            self.audio.expanded_column.as_str(),
            "" | "mic" | "hosts" | "outputs"
        ) {
            errors.push(ConfigValidationError::new(
                "audio.expanded_column",
                format!(
                    "invalid expanded_column '{}' (expected '', 'mic', 'hosts', or 'outputs')",
                    self.audio.expanded_column
                ),
            ));
        }

        if !is_valid_key_target(&self.audio.volume_key_target, false) {
            errors.push(ConfigValidationError::new(
                "audio.volume_key_target",
                format!(
                    "invalid volume_key_target '{}' (expected 'cursor', 'selected', or 'monitor:<id>')",
                    self.audio.volume_key_target
                ),
            ));
        }

        for (k, &v) in &self.audio.endpoint_acoustic_offsets_ms {
            if !v.is_finite() || !(-5000.0..=5000.0).contains(&v) {
                errors.push(ConfigValidationError::new(
                    format!("audio.endpoint_acoustic_offsets_ms.{k}"),
                    format!("acoustic offset {v}ms must be within -5000.0..=5000.0"),
                ));
            }
        }

        if !is_valid_key_target(&self.hotkeys.brightness_key_target, true) {
            errors.push(ConfigValidationError::new(
                "hotkeys.brightness_key_target",
                format!(
                    "invalid brightness_key_target '{}' (expected 'cursor', 'selected', 'all', or 'monitor:<id>')",
                    self.hotkeys.brightness_key_target
                ),
            ));
        }

        if !is_valid_key_target(&self.hotkeys.input_switch_target, true) {
            errors.push(ConfigValidationError::new(
                "hotkeys.input_switch_target",
                format!(
                    "invalid input_switch_target '{}' (expected 'cursor', 'selected', 'all', or 'monitor:<id>')",
                    self.hotkeys.input_switch_target
                ),
            ));
        }

        errors
    }

    /// Computes which top-level config sections changed between `self` and `other`.
    pub fn diff_sections(&self, other: &Self) -> Vec<String> {
        let mut changed = Vec::new();
        if self.daemon != other.daemon {
            changed.push("daemon".to_owned());
        }
        if self.ui != other.ui {
            changed.push("ui".to_owned());
        }
        if self.displays != other.displays {
            changed.push("displays".to_owned());
        }
        if self.layout != other.layout {
            changed.push("layout".to_owned());
        }
        if self.peer != other.peer {
            changed.push("peer".to_owned());
        }
        if self.kvm != other.kvm {
            changed.push("kvm".to_owned());
        }
        if self.clipboard != other.clipboard {
            changed.push("clipboard".to_owned());
        }
        if self.audio != other.audio {
            changed.push("audio".to_owned());
        }
        if self.hotkeys != other.hotkeys {
            changed.push("hotkeys".to_owned());
        }
        if self.engine_overrides != other.engine_overrides {
            changed.push("engine_overrides".to_owned());
        }
        changed
    }
}

fn is_valid_key_target(target: &str, allow_all: bool) -> bool {
    if target == "cursor" || target == "selected" {
        return true;
    }
    if allow_all && target == "all" {
        return true;
    }
    if let Some(rest) = target.strip_prefix("monitor:") {
        return !rest.trim().is_empty();
    }
    false
}

/// Normalizes a bare IPv4/host ADB address by appending `:5555` if no port is present.
pub fn normalize_adb_address(raw: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return String::new();
    }
    if trimmed.starts_with('[') {
        if trimmed.contains("]:") {
            return trimmed.to_owned();
        }
        return format!("{trimmed}:5555");
    }
    if trimmed.contains(':') {
        trimmed.to_owned()
    } else {
        format!("{trimmed}:5555")
    }
}

/// L2 dynamic runtime state (`state.json`, §2.3).
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct StateV1 {
    #[serde(default = "default_state_schema_version")]
    pub schema_version: u32,
    #[serde(default)]
    pub host_id: String,
    #[serde(default)]
    pub has_launched_before: bool,
    #[serde(default)]
    pub onboarding_completed: bool,
    #[serde(default)]
    pub first_run_system_auth_prompted: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub pre_update_ui_connected: Option<bool>,
    #[serde(default)]
    pub last_known_local_ports: BTreeMap<String, u32>,
    #[serde(default)]
    pub peer_runtime: PeerRuntimeState,
    #[serde(default)]
    pub workspace: WorkspaceState,
    #[serde(default)]
    pub recovery_wal: RecoveryWalState,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ipc_endpoint: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub agent_ipc_endpoint: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub migration: Option<MigrationMarker>,
}

fn default_state_schema_version() -> u32 {
    STATE_SCHEMA_VERSION
}

impl Default for StateV1 {
    fn default() -> Self {
        Self {
            schema_version: STATE_SCHEMA_VERSION,
            host_id: String::new(),
            has_launched_before: false,
            onboarding_completed: false,
            first_run_system_auth_prompted: false,
            pre_update_ui_connected: None,
            last_known_local_ports: BTreeMap::new(),
            peer_runtime: PeerRuntimeState::default(),
            workspace: WorkspaceState::default(),
            recovery_wal: RecoveryWalState::default(),
            ipc_endpoint: None,
            agent_ipc_endpoint: None,
            migration: None,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct PeerRuntimeState {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub paired_peer_host_id: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub paired_peer_name: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub paired_peer_os: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub last_ip: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub last_clock_bias_ms: Option<f64>,
    #[serde(default)]
    pub trusted_peer_slots: Vec<serde_json::Value>,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct WorkspaceState {
    #[serde(default)]
    pub unified_layout: serde_json::Value,
    #[serde(default)]
    pub remembered_display_origins: serde_json::Value,
    #[serde(default)]
    pub physical_topology: serde_json::Value,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct RecoveryWalState {
    #[serde(default)]
    pub soft_disabled_displays: Vec<serde_json::Value>,
    #[serde(default)]
    pub gamma_backup: Vec<serde_json::Value>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audio_mute_recovery: Option<serde_json::Value>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audio_session_mute_recovery: Option<serde_json::Value>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audio_default_render_recovery_uid: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct MigrationMarker {
    pub migrated_at_utc: String,
    pub source: String,
    pub legacy_preserved: bool,
}

/// L3 restricted secret store (`secrets.json`, §2.3).
/// Automatically zeroizes sensitive key material on drop.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SecretsV1 {
    #[serde(default = "default_secrets_schema_version")]
    pub schema_version: u32,
    #[serde(default)]
    pub peer_identity: PeerIdentitySecrets,
    #[serde(default)]
    pub ble_tokens: BTreeMap<String, String>,
}

impl Zeroize for SecretsV1 {
    fn zeroize(&mut self) {
        self.peer_identity.zeroize();
        for (_, v) in self.ble_tokens.iter_mut() {
            v.zeroize();
        }
        self.ble_tokens.clear();
    }
}

impl Drop for SecretsV1 {
    fn drop(&mut self) {
        self.zeroize();
    }
}

fn default_secrets_schema_version() -> u32 {
    SECRETS_SCHEMA_VERSION
}

impl Default for SecretsV1 {
    fn default() -> Self {
        Self {
            schema_version: SECRETS_SCHEMA_VERSION,
            peer_identity: PeerIdentitySecrets::default(),
            ble_tokens: BTreeMap::new(),
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PeerIdentitySecrets {
    #[serde(default)]
    pub host_id: String,
    #[serde(default)]
    pub ed25519_private_key_hex: String,
    #[serde(default)]
    pub x25519_private_key_hex: String,
    #[serde(default)]
    pub paired_peer_public_keys: BTreeMap<String, String>,
}

impl Zeroize for PeerIdentitySecrets {
    fn zeroize(&mut self) {
        self.host_id.zeroize();
        self.ed25519_private_key_hex.zeroize();
        self.x25519_private_key_hex.zeroize();
        for (_, v) in self.paired_peer_public_keys.iter_mut() {
            v.zeroize();
        }
        self.paired_peer_public_keys.clear();
    }
}

impl Drop for PeerIdentitySecrets {
    fn drop(&mut self) {
        self.zeroize();
    }
}

/// Redacted summary of `secrets.json` safe for status/diagnostics/CLI output (never includes secrets).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SecretsSummary {
    pub has_peer_ed25519_key: bool,
    pub has_peer_x25519_key: bool,
    pub paired_peer_count: usize,
    pub ble_token_monitor_ids: Vec<String>,
}

impl SecretsV1 {
    pub fn summary(&self) -> SecretsSummary {
        SecretsSummary {
            has_peer_ed25519_key: !self.peer_identity.ed25519_private_key_hex.is_empty(),
            has_peer_x25519_key: !self.peer_identity.x25519_private_key_hex.is_empty(),
            paired_peer_count: self.peer_identity.paired_peer_public_keys.len(),
            ble_token_monitor_ids: self.ble_tokens.keys().cloned().collect(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn default_config_is_valid() {
        let cfg = ConfigV1::default();
        assert!(cfg.validate().is_empty());
    }

    #[test]
    fn validation_catches_out_of_range_values() {
        let mut cfg = ConfigV1::default();
        cfg.ui.emboss_depth = 101;
        cfg.displays
            .manual_diagonal_inches
            .insert("disp:1".into(), 2.0);
        cfg.displays
            .aliases
            .insert("disp:1".into(), "this_alias_is_far_too_long".into());
        cfg.kvm.cross_mouse_speed.insert("A.B".into(), 3.0);
        cfg.audio.expanded_column = "invalid".into();
        let errs = cfg.validate();
        assert!(errs.len() >= 5);
    }

    #[test]
    fn normalize_adb_address_appends_default_port() {
        assert_eq!(normalize_adb_address("192.168.1.50"), "192.168.1.50:5555");
        assert_eq!(
            normalize_adb_address("192.168.1.50:5556"),
            "192.168.1.50:5556"
        );
        assert_eq!(normalize_adb_address(""), "");
    }
}
