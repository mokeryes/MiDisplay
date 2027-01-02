//! Frozen canonical 16-domain `state.snapshot` DTOs and GUI directive contracts (§3.1, §3.3, §3.4, §4.3).
//!
//! This module is the single cross-platform wire schema shared by:
//! - `ui-gpui/src/ipc_adapter/` (GPUI client projecting canonical stable-ID state into `live::Snapshot`)
//! - `macos/` (Swift headless engine assembling `state.snapshot` and handling 16-domain RPCs)
//! - `windows/` (C++ headless engine assembling `state.snapshot` and handling 16-domain RPCs)
//! - `midisplay-cli` (16-domain CLI client)
//!
//! Security invariants (§4.3):
//! - Plaintext BLE tokens and Peer private keys MUST NEVER appear in any struct in this module.
//! - Thumbnails are strictly bounded to `<= 4096` Base64 chars (small re-encoded JPEG stills).
//! - Clipboard history is capped at 10 items; completed transfer archive is capped at 20 items.

use crate::schema::UiPanelConfig;
use serde::{Deserialize, Serialize};
use serde_json::Value;

/// Frozen canonical `state.snapshot` schema version.
pub const CANONICAL_SNAPSHOT_SCHEMA_VERSION: u32 = 1;
/// Engine-owned clipboard history ring capacity (§1.3).
pub const MAX_CLIPBOARD_HISTORY_ITEMS: usize = 10;
/// Engine-owned completed transfer archive capacity (§1.3).
pub const MAX_TRANSFER_ARCHIVE_ITEMS: usize = 20;
/// Maximum permitted Base64 character length for a re-encoded thumbnail still (`<= 4 KiB`).
pub const MAX_THUMBNAIL_B64_LEN: usize = 4096;

/// Valid UI surfaces accepted by `ui.open` / `ui.close` / `ui.toggle` (§3.3).
pub const VALID_UI_SURFACES: &[&str] = &["panel", "center", "synergy", "audio", "preferences"];

/// Valid engine-to-GUI directive actions pushed via `method: "ui.directive"`.
pub const VALID_UI_DIRECTIVE_ACTIONS: &[&str] = &[
    "ui.open",
    "ui.close",
    "ui.toggle",
    "ui.quit",
    "ui.preview_hud",
    "ui.test_notice",
];

/// Returns `true` if `surface` is one of the canonical §3.3 UI surfaces.
pub fn is_valid_ui_surface(surface: &str) -> bool {
    VALID_UI_SURFACES.contains(&surface)
}

/// Returns `true` if `action` is one of the canonical engine-to-GUI directive actions.
pub fn is_valid_ui_directive_action(action: &str) -> bool {
    VALID_UI_DIRECTIVE_ACTIONS.contains(&action)
}

fn default_snapshot_schema_version() -> u32 {
    CANONICAL_SNAPSHOT_SCHEMA_VERSION
}

// ============================================================================
// Top-level canonical `state.snapshot` envelope
// ============================================================================

/// Complete canonical `state.snapshot` covering all 16 domains with persistent stable string IDs.
///
/// All fields carry `#[serde(default)]` so partial domain snapshots (`state.snapshot { domains: [...] }`)
/// deserialize cleanly while preserving strict field typing for every populated domain.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct CanonicalStateSnapshot {
    #[serde(default = "default_snapshot_schema_version")]
    pub schema_version: u32,
    /// Persistent local host ID (`"host:<8hex>"`).
    #[serde(default)]
    pub host_id: String,
    /// Host OS tag (`"macos"` | `"windows"`).
    #[serde(default)]
    pub platform: String,
    /// Latest server event sequence number incorporated in this snapshot.
    #[serde(default)]
    pub seq: u64,
    /// Monotonic structural revision — increments ONLY when structural topology/display membership
    /// changes (`structural == true` events), helping `ui-gpui` preserve `generation` invariance.
    #[serde(default)]
    pub structural_rev: u64,
    /// UTC wall-clock timestamp in milliseconds when the snapshot was produced.
    #[serde(default)]
    pub ts_utc_ms: i64,
    #[serde(default)]
    pub daemon: DaemonSnapshot,
    #[serde(default)]
    pub ui: UiStatusSnapshot,
    #[serde(default)]
    pub displays: Vec<DisplaySnapshot>,
    #[serde(default)]
    pub displays_overflow: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub selected_display_id: Option<String>,
    #[serde(default)]
    pub sync_input_switch: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub hardware: Option<HardwareHandoffSnapshot>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub layout: Option<LayoutSnapshot>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub topology: Option<TopologySnapshot>,
    #[serde(default)]
    pub peer: PeerSnapshot,
    #[serde(default)]
    pub kvm: KvmSnapshot,
    #[serde(default)]
    pub clipboard: ClipboardSnapshot,
    #[serde(default)]
    pub transfer: TransferSnapshot,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audio: Option<AudioSnapshot>,
    #[serde(default)]
    pub hotkeys: HotkeysSnapshot,
    #[serde(default)]
    pub preferences: PreferencesSnapshot,
    #[serde(default)]
    pub permissions: PermissionsSnapshot,
    #[serde(default)]
    pub updater: UpdaterSnapshot,
    #[serde(default)]
    pub diag: DiagnosticsSnapshot,
    #[serde(default)]
    pub agent: AgentSnapshot,
}

impl Default for CanonicalStateSnapshot {
    fn default() -> Self {
        Self {
            schema_version: CANONICAL_SNAPSHOT_SCHEMA_VERSION,
            host_id: String::new(),
            platform: String::new(),
            seq: 0,
            structural_rev: 0,
            ts_utc_ms: 0,
            daemon: DaemonSnapshot::default(),
            ui: UiStatusSnapshot::default(),
            displays: Vec::new(),
            displays_overflow: false,
            selected_display_id: None,
            sync_input_switch: false,
            hardware: None,
            layout: None,
            topology: None,
            peer: PeerSnapshot::default(),
            kvm: KvmSnapshot::default(),
            clipboard: ClipboardSnapshot::default(),
            transfer: TransferSnapshot::default(),
            audio: None,
            hotkeys: HotkeysSnapshot::default(),
            preferences: PreferencesSnapshot::default(),
            permissions: PermissionsSnapshot::default(),
            updater: UpdaterSnapshot::default(),
            diag: DiagnosticsSnapshot::default(),
            agent: AgentSnapshot::default(),
        }
    }
}

// ============================================================================
// Domain 1: Daemon
// ============================================================================

/// Engine process runtime status (`daemon.status`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DaemonSnapshot {
    #[serde(default)]
    pub pid: u32,
    #[serde(default)]
    pub version: String,
    #[serde(default)]
    pub commit: String,
    #[serde(default)]
    pub host_id: String,
    #[serde(default)]
    pub platform: String,
    #[serde(default)]
    pub uptime_s: u64,
    /// `"headless"` | `"desktop"`
    #[serde(default)]
    pub mode: String,
    #[serde(default)]
    pub ui_connected: bool,
    #[serde(default)]
    pub config_path: String,
    #[serde(default)]
    pub state_path: String,
    #[serde(default)]
    pub ipc_path: String,
    #[serde(default)]
    pub agent_ipc_path: String,
    #[serde(default)]
    pub memory_rss_bytes: u64,
    /// Rust core ABI version string (e.g. `"1.0 (0x00010000)"`).
    #[serde(default)]
    pub rust_core: String,
}

// ============================================================================
// Domain 2: UI Session Tracking & Engine-to-GUI Directives
// ============================================================================

/// Metadata of one connected `MiDisplayUI` client session (`client_kind == "gui"`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiClientInfo {
    pub pid: u32,
    #[serde(default)]
    pub client_version: String,
    #[serde(default)]
    pub open_windows: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_page: Option<String>,
}

/// Aggregated GUI client connection & window state returned by `ui.status` and embedded in `state.snapshot`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiStatusSnapshot {
    #[serde(default)]
    pub connected: bool,
    #[serde(default)]
    pub clients: Vec<UiClientInfo>,
    #[serde(default)]
    pub open_windows: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_page: Option<String>,
}

/// Parameters sent by a connected GUI client via `ui.report_state`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiReportStateParams {
    #[serde(default)]
    pub open_windows: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_page: Option<String>,
}

/// Engine-to-GUI push notification payload (`method: "ui.directive"`).
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UiDirective {
    pub request_id: u64,
    pub ts_utc_ms: i64,
    /// One of `"ui.open"`, `"ui.close"`, `"ui.toggle"`, `"ui.quit"`, `"ui.preview_hud"`, `"ui.test_notice"`.
    pub action: String,
    /// Optional target surface (`"panel"|"center"|"synergy"|"audio"|"preferences"`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub surface: Option<String>,
    /// Additional directive parameters (e.g., `title`/`detail` for `ui.test_notice`).
    #[serde(default)]
    pub params: Value,
}

/// Delivery receipt returned when an engine-to-GUI directive is dispatched.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct UiDirectiveDelivery {
    pub delivered: bool,
    pub recipients: usize,
    pub request_id: u64,
    pub action: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub surface: Option<String>,
    #[serde(default)]
    pub launched_ui: bool,
    #[serde(default)]
    pub already_closed: bool,
}

// ============================================================================
// Domain 3: Displays (OS, Smart, DDC, ADB, BLE, Hardware Handoff)
// ============================================================================

/// Display input port descriptor.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DisplayPortSnapshot {
    pub code: u32,
    #[serde(default = "default_input_vcp_opcode")]
    pub opcode: u8,
    #[serde(default)]
    pub label: String,
    /// `"mac"` | `"win"` | `"auto"`
    #[serde(default)]
    pub host: String,
    #[serde(default)]
    pub active: bool,
    #[serde(default)]
    pub detected: bool,
}

fn default_input_vcp_opcode() -> u8 {
    0x60
}

/// Display resolution & refresh-rate mode option.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DisplayModeSnapshot {
    /// Stable mode identifier string (e.g. `"3840x2160@hidpi"` or platform mode token).
    #[serde(default)]
    pub id: String,
    #[serde(default)]
    pub width: u32,
    #[serde(default)]
    pub height: u32,
    #[serde(default)]
    pub pixel_width: u32,
    #[serde(default)]
    pub pixel_height: u32,
    #[serde(default)]
    pub hidpi: bool,
    #[serde(default)]
    pub rates_hz: Vec<u16>,
    #[serde(default)]
    pub active: bool,
}

/// Generic choice entry used by DDC custom ports / learn candidates and ADB/BLE discovery lists.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DisplayChoiceSnapshot {
    /// Stable choice ID (port key, candidate code, IP:port, or BLE peripheral/device ID).
    pub id: String,
    #[serde(default)]
    pub label: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub opcode: Option<u8>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub code: Option<u16>,
    #[serde(default)]
    pub anchored_local: bool,
}

/// DDC/CI and software dimming details for an external display.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct DisplayDdcToolsSnapshot {
    /// `"auto"` | `"gamma"` | `"alpha"`
    #[serde(default)]
    pub backend: String,
    /// Human-readable active dimming backend label (e.g. `"DDC/CI"`, `"Gamma"`, `"Alpha Overlay"`).
    #[serde(default)]
    pub backend_label: String,
    #[serde(default)]
    pub capabilities: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub manual_diagonal_inches: Option<f64>,
    #[serde(default)]
    pub gamma_forced: bool,
    #[serde(default)]
    pub alpha_forced: bool,
    #[serde(default)]
    pub peer_pull_available: bool,
    #[serde(default)]
    pub custom_ports: Vec<DisplayChoiceSnapshot>,
    #[serde(default)]
    pub learn_candidates: Vec<DisplayChoiceSnapshot>,
    #[serde(default)]
    pub feedback: String,
}

/// Smart display (ADB + BLE) control & discovery details.
///
/// SECURITY (§4.3): NEVER carries plaintext BLE token — only `ble_paired` / `has_ble_token` booleans.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DisplaySmartToolsSnapshot {
    #[serde(default)]
    pub adb_enabled: bool,
    #[serde(default)]
    pub adb_address: String,
    #[serde(default)]
    pub adb_scanning: bool,
    #[serde(default)]
    pub adb_available: bool,
    #[serde(default)]
    pub discovered_addresses: Vec<DisplayChoiceSnapshot>,
    #[serde(default)]
    pub ble_enabled: bool,
    #[serde(default)]
    pub ble_paired: bool,
    #[serde(default)]
    pub has_ble_token: bool,
    #[serde(default)]
    pub ble_device_id: String,
    #[serde(default)]
    pub ble_searching: bool,
    #[serde(default)]
    pub ble_repair_available: bool,
    #[serde(default)]
    pub discovered_ble_devices: Vec<DisplayChoiceSnapshot>,
    #[serde(default)]
    pub busy: bool,
    #[serde(default)]
    pub feedback: String,
}

/// Canonical display descriptor (`display.list`, `display.get`, and `state.snapshot.displays[]`).
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct DisplaySnapshot {
    /// Persistent stable ID (`"disp:..."` or `"smart:<uuid>"`).
    pub id: String,
    /// Optional linked smart monitor profile ID (`"smart:<uuid>"`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub smart_id: Option<String>,
    #[serde(default)]
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub alias: Option<String>,
    /// `"builtin"` | `"smart"` | `"external"` | `"virtual"` | `"offline"`
    #[serde(default)]
    pub kind: String,
    #[serde(default)]
    pub is_builtin: bool,
    #[serde(default)]
    pub is_physical: bool,
    #[serde(default)]
    pub is_main: bool,
    #[serde(default)]
    pub is_smart: bool,
    #[serde(default)]
    pub is_ddc: bool,
    #[serde(default)]
    pub is_online: bool,
    /// Smart monitor controller connectivity state.
    #[serde(default)]
    pub is_connected: bool,
    #[serde(default)]
    pub is_off: bool,
    #[serde(default)]
    pub can_turn_off: bool,
    #[serde(default)]
    pub is_selected: bool,
    #[serde(default)]
    pub is_cursor: bool,
    #[serde(default)]
    pub width: u32,
    #[serde(default)]
    pub height: u32,
    #[serde(default)]
    pub refresh_rate_hz: u32,
    #[serde(default)]
    pub mm_w: u32,
    #[serde(default)]
    pub mm_h: u32,
    /// Active control channel label (`"builtin"`, `"ble"`, `"adb"`, `"ble+adb"`, `"ddc"`, `"gamma"`, `"alpha"`, ...).
    #[serde(default)]
    pub channel: String,
    /// Current brightness `0..=100` (`None` if unreadable / blind).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub brightness: Option<i32>,
    /// Current contrast `0..=100` (`None` if unsupported).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub contrast: Option<i32>,
    /// Active input VCP/smart code (`23`=HDMI1, `24`=HDMI2, `29`=DP, `30`=USB-C, or DDC VCP code).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_input_code: Option<u32>,
    #[serde(default)]
    pub supports_input_switch: bool,
    /// `0` | `90` | `180` | `270`
    #[serde(default)]
    pub rotation_degrees: u16,
    #[serde(default)]
    pub can_rotate: bool,
    #[serde(default)]
    pub status_text: String,
    #[serde(default)]
    pub phase_text: String,
    /// `"standard"` | `"game"` | `"movie"`
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub picture_mode: Option<String>,
    #[serde(default)]
    pub hdr: bool,
    /// `"off"` | `"low"` | `"medium"` | `"high"`
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub dimming_level: Option<String>,
    #[serde(default)]
    pub probing: bool,
    #[serde(default)]
    pub sync_input: bool,
    #[serde(default)]
    pub multi_display_sync_available: bool,
    #[serde(default)]
    pub can_swap: bool,
    #[serde(default)]
    pub can_rebuild: bool,
    #[serde(default)]
    pub ports: Vec<DisplayPortSnapshot>,
    #[serde(default)]
    pub modes: Vec<DisplayModeSnapshot>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ddc: Option<DisplayDdcToolsSnapshot>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub smart: Option<DisplaySmartToolsSnapshot>,
}

/// Out-of-band smart controller panel entry for hardware input switching & proxy topology rebuild.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HardwarePanelSnapshot {
    /// Canonical controller ID (e.g. `"smart:<uuid>"`).
    pub id: String,
    #[serde(default)]
    pub name: String,
    /// Active input code (`0` unknown, `23` HDMI1, `24` HDMI2, `29` DP, `30` USB-C).
    #[serde(default)]
    pub input_code: u32,
    #[serde(default)]
    pub online: bool,
    #[serde(default)]
    pub ports: Vec<u32>,
    #[serde(default)]
    pub rebuild_ports: Vec<u32>,
}

/// Out-of-band hardware handoff & proxy topology rebuild state (`ui-gpui/src/live/hardware.rs`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HardwareHandoffSnapshot {
    #[serde(default)]
    pub panels: Vec<HardwarePanelSnapshot>,
    #[serde(default)]
    pub busy: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub cancel_id: Option<String>,
    #[serde(default)]
    pub status: String,
    #[serde(default)]
    pub rebuild_supported: bool,
    #[serde(default)]
    pub rebuild_hint: String,
}

// ============================================================================
// Domain 4: Spatial Layout & Optical Calibration
// ============================================================================

/// Single display tile in unified millimetre workspace coordinates.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct LayoutTileSnapshot {
    /// Canonical display or topology monitor ID.
    pub id: String,
    #[serde(default)]
    pub name: String,
    /// Host identifier (`"host:<8hex>"` or `"win"`/`"mac"`).
    #[serde(default)]
    pub host_id: String,
    /// `0` = Windows, `1` = macOS.
    #[serde(default)]
    pub host_index: u8,
    #[serde(default)]
    pub x_mm: i32,
    #[serde(default)]
    pub y_mm: i32,
    #[serde(default)]
    pub w_mm: i32,
    #[serde(default)]
    pub h_mm: i32,
}

/// Unified workspace layout, seam-warp, and optical calibration state (`layout.get`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct LayoutSnapshot {
    #[serde(default)]
    pub tiles: Vec<LayoutTileSnapshot>,
    #[serde(default)]
    pub local_seam_warp: bool,
    #[serde(default)]
    pub seam_warp_recommended: bool,
    #[serde(default)]
    pub calibration_active: bool,
    #[serde(default)]
    pub calibration_initiator: bool,
    #[serde(default)]
    pub calibration_available: bool,
    #[serde(default)]
    pub can_undo: bool,
}

// ============================================================================
// Domain 5: Physical Topology Graph
// ============================================================================

/// Physical port node on a topology monitor.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TopologyPortSnapshot {
    /// Canonical port ID (`"port:<topo_monitor_id>:<port_id>"`).
    pub id: String,
    #[serde(default)]
    pub label: String,
    /// `"hdmi"` | `"dp"` | `"usbc"` | `"other"`
    #[serde(default)]
    pub kind: String,
    /// Wired host (`"mac"` | `"win"` | `"none"`).
    #[serde(default)]
    pub host: String,
    #[serde(default)]
    pub confirmed: bool,
    #[serde(default)]
    pub active: bool,
    #[serde(default)]
    pub detected: bool,
    #[serde(default)]
    pub can_activate: bool,
}

/// Physical monitor node in the merged multi-host topology graph.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TopologyMonitorSnapshot {
    /// Canonical topology monitor ID (`"topo:grp:<id>"` or `"topo:ep:<host>:<key>"`).
    pub id: String,
    /// Linked active local OS display ID (`"disp:..."`) when currently driven by this host.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub display_id: Option<String>,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub pnp: String,
    #[serde(default)]
    pub week: u32,
    #[serde(default)]
    pub year: u32,
    #[serde(default)]
    pub mm_w: u32,
    #[serde(default)]
    pub mm_h: u32,
    #[serde(default)]
    pub px_w: u32,
    #[serde(default)]
    pub px_h: u32,
    #[serde(default)]
    pub hz: u32,
    #[serde(default)]
    pub portrait: bool,
    #[serde(default)]
    pub builtin: bool,
    #[serde(default)]
    pub merged: bool,
    #[serde(default)]
    pub needs_active_choice: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub suspect_group_id: Option<String>,
    #[serde(default)]
    pub suspect_is_split_prompt: bool,
    #[serde(default)]
    pub suspect_hint: String,
    #[serde(default)]
    pub off: bool,
    #[serde(default)]
    pub offline: bool,
    #[serde(default)]
    pub active_on_local: bool,
    #[serde(default)]
    pub connected_locally: bool,
    /// `"none"` | `"smart"` | `"ddc"`
    #[serde(default)]
    pub hardware_switch_kind: String,
    #[serde(default)]
    pub needs_smart_pairing: bool,
    /// Remote-controlled brightness `0..=100` (`None` if unavailable).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub remote_brightness: Option<i32>,
    /// Calibrated `[x, y, width, height]` in micrometres on V4 hosts.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub desktop_um: Option<[i32; 4]>,
    #[serde(default)]
    pub ports: Vec<TopologyPortSnapshot>,
}

/// Host participant in the physical topology graph.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TopologyHostSnapshot {
    /// Canonical host ID (`"host:<8hex>"`).
    pub id: String,
    /// `0` = Windows, `1` = macOS.
    #[serde(default)]
    pub host_index: u8,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub local: bool,
    #[serde(default)]
    pub online: bool,
}

/// Complete physical monitor topology (`topology.get`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TopologySnapshot {
    #[serde(default)]
    pub monitors: Vec<TopologyMonitorSnapshot>,
    #[serde(default)]
    pub hosts: Vec<TopologyHostSnapshot>,
    #[serde(default)]
    pub suspect_count: u32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub undo_merge_id: Option<String>,
}

// ============================================================================
// Domain 6: Peer Collaboration
// ============================================================================

/// Discovered, pending, trusted, or active peer device entry.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PeerDeviceSnapshot {
    /// Canonical host/slot/request ID (e.g. `"host:E5F60718"`).
    pub id: String,
    /// Stable cross-row peer device ID for correlating active & trusted entries.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub device_id: Option<String>,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub detail: String,
    /// `"windows"` | `"macos"` | `"unknown"`
    #[serde(default)]
    pub platform: String,
    /// `0` = Windows, `1` = macOS, `-1` = unknown.
    #[serde(default)]
    pub host_index: i32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub address: Option<String>,
    /// `""` | `"ethernet"` | `"wifi"` | `"unknown"`
    #[serde(default)]
    pub link: String,
    #[serde(default)]
    pub connected: bool,
    #[serde(default)]
    pub trusted: bool,
    /// Supported row action tags (`"connect"`, `"disconnect"`, `"reconnect"`, `"approve"`, `"reject"`, `"resumeSlot"`, `"forget"`, ...).
    #[serde(default)]
    pub actions: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub permission_label: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub rtt_us: Option<i32>,
}

/// Peer DDC relay display target (`peer.ddc_pull` / `peer.ddc_push`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PeerRelayDisplaySnapshot {
    /// Canonical display ID (`"disp:..."`).
    pub id: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    #[serde(default)]
    pub actions: Vec<String>,
}

/// Peer discovery, trust slots, and link diagnostics (`peer.status`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PeerSnapshot {
    #[serde(default)]
    pub local_host_id: String,
    #[serde(default)]
    pub local_host_name: String,
    #[serde(default)]
    pub local_platform: String,
    #[serde(default)]
    pub scanning: bool,
    #[serde(default)]
    pub status: String,
    #[serde(default)]
    pub connected: bool,
    #[serde(default)]
    pub active: Vec<PeerDeviceSnapshot>,
    #[serde(default)]
    pub nearby: Vec<PeerDeviceSnapshot>,
    #[serde(default)]
    pub trusted: Vec<PeerDeviceSnapshot>,
    #[serde(default)]
    pub pending_requests: Vec<PeerDeviceSnapshot>,
    #[serde(default)]
    pub relay_displays: Vec<PeerRelayDisplaySnapshot>,
}

// ============================================================================
// Domain 7: Software KVM
// ============================================================================

/// Generic settings/control row entry (used for keyboard/sharing rows in `ui-gpui`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct CollaborationRowSnapshot {
    pub id: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    #[serde(default)]
    pub actions: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub permission_label: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub enabled: Option<bool>,
}

/// Software KVM state (`kvm.status`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct KvmSnapshot {
    #[serde(default)]
    pub enabled: bool,
    #[serde(default)]
    pub locked: bool,
    #[serde(default)]
    pub switch_focus_follow: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub active_focus_host_id: Option<String>,
    #[serde(default)]
    pub toggle_hotkey: String,
    #[serde(default)]
    pub recording_hotkey: bool,
    /// Cross-screen cursor speed multiplier percentage (`25..=200`) when local controls peer.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mouse_speed_percent: Option<u32>,
    /// Peer-side speed multiplier percentage (`25..=200`) when peer controls local.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub source_mouse_speed_percent: Option<u32>,
    #[serde(default)]
    pub service_status: String,
    #[serde(default)]
    pub permission_ok: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub permission_label: Option<String>,
    #[serde(default)]
    pub polling_hz: u32,
    #[serde(default)]
    pub backend: String,
    #[serde(default)]
    pub rows: Vec<CollaborationRowSnapshot>,
}

// ============================================================================
// Domain 8: Clipboard (Engine-Owned 10-Item History + Thumbnail Metadata)
// ============================================================================

/// Pending cross-host clipboard/file offer waiting for paste or discard.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClipboardArmedOfferSnapshot {
    /// Canonical clipboard entry ID (`"clip:<entry_id>"`).
    pub id: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    /// `"text"` | `"image"` | `"video"` | `"folder"` | `"bundle"` | `"file"`
    #[serde(default)]
    pub kind: String,
    #[serde(default)]
    pub total_bytes: u64,
    #[serde(default)]
    pub item_count: u32,
    #[serde(default)]
    pub timestamp_ms: u64,
    /// Optional re-encoded JPEG thumbnail (`<= 4096` Base64 chars, `<= 128x128`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub thumbnail_jpeg_b64: Option<String>,
}

/// One entry in the engine-owned clipboard history ring (max 10 items).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClipboardHistoryItemSnapshot {
    /// Canonical clipboard entry ID (`"clip:<entry_id>"`).
    pub id: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    /// `"text"` | `"image"` | `"video"` | `"folder"` | `"bundle"` | `"file"`
    #[serde(default)]
    pub kind: String,
    /// Source host ID (`"host:<8hex>"` or `"local"`/`"remote"`).
    #[serde(default)]
    pub source_host: String,
    #[serde(default)]
    pub timestamp_ms: u64,
    #[serde(default)]
    pub byte_size: u64,
    /// Optional re-encoded JPEG thumbnail (`<= 4096` Base64 chars, `<= 128x128`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub thumbnail_jpeg_b64: Option<String>,
    #[serde(default)]
    pub actions: Vec<String>,
}

/// Engine-owned clipboard sync status & history (`clipboard.status` / `clipboard.history`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClipboardSnapshot {
    #[serde(default)]
    pub enabled: bool,
    #[serde(default)]
    pub default_paste_directory: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub armed_offer: Option<ClipboardArmedOfferSnapshot>,
    /// Most recent entries first, bounded to `MAX_CLIPBOARD_HISTORY_ITEMS` (10).
    #[serde(default)]
    pub history: Vec<ClipboardHistoryItemSnapshot>,
    #[serde(default)]
    pub sharing_rows: Vec<CollaborationRowSnapshot>,
    #[serde(default)]
    pub directory_rows: Vec<CollaborationRowSnapshot>,
}

// ============================================================================
// Domain 9: File Transfers (Active + Engine-Owned 20-Item Completed Archive)
// ============================================================================

/// Single active or archived cross-host file transfer record.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TransferItemSnapshot {
    /// Canonical transfer ID (`"xfer:<transfer_id>"`).
    pub id: String,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    /// `"file"` | `"folder"` | `"image"` | `"video"` | `"bundle"`
    #[serde(default)]
    pub kind: String,
    /// `"send"` | `"receive"`
    #[serde(default)]
    pub direction: String,
    /// `"pending"` | `"active"` | `"paused"` | `"completed"` | `"failed"` | `"cancelled"`
    #[serde(default)]
    pub state: String,
    /// Progress `0..=100` while active/paused; `None` once finished.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub progress_percent: Option<u8>,
    #[serde(default)]
    pub bytes_transferred: u64,
    #[serde(default)]
    pub total_bytes: u64,
    #[serde(default)]
    pub speed_bps: u64,
    #[serde(default)]
    pub timestamp_ms: u64,
    /// Local filesystem path for completed receives (CLI inspection / engine `transfer.reveal`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub local_path: Option<String>,
    /// Optional re-encoded JPEG thumbnail (`<= 4096` Base64 chars, `<= 128x128`).
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub thumbnail_jpeg_b64: Option<String>,
    /// Available control actions (`"pause"`, `"resume"`, `"cancel"`, `"dismiss"`, `"reveal"`).
    #[serde(default)]
    pub actions: Vec<String>,
}

/// Active transfers and engine-owned 20-item completed transfer archive (`transfer.list`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TransferSnapshot {
    #[serde(default)]
    pub active: Vec<TransferItemSnapshot>,
    /// Most recently finished first, bounded to `MAX_TRANSFER_ARCHIVE_ITEMS` (20).
    #[serde(default)]
    pub finished: Vec<TransferItemSnapshot>,
    #[serde(default)]
    pub default_paste_directory: String,
    /// `"v3-blake3-lz4"` | `"v2-legacy"`
    #[serde(default)]
    pub protocol: String,
}

// ============================================================================
// Domain 10: Cross-Device Audio Mixer, AEC & Calibration
// ============================================================================

/// Audio host source, output speaker/headphone, microphone input, or master track.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct AudioTrackSnapshot {
    /// Canonical endpoint ID (`"audio:<global_id>"`).
    pub id: String,
    #[serde(default)]
    pub name: String,
    #[serde(default)]
    pub icon: String,
    /// `0..=100`
    #[serde(default)]
    pub volume: u32,
    #[serde(default)]
    pub muted: bool,
    /// Routing bitmask (`0..=3`: bit 0 = Windows, bit 1 = macOS).
    #[serde(default)]
    pub route_bits: u32,
    #[serde(default)]
    pub routed_host_ids: Vec<String>,
    #[serde(default)]
    pub active: bool,
    /// Indices of host tracks currently effective on this endpoint (`0` = win, `1` = mac).
    #[serde(default)]
    pub effective_host_indices: Vec<u32>,
    #[serde(default)]
    pub hint: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub local: Option<bool>,
    /// Optional host index (`0` = Windows, `1` = macOS) for host tracks.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub host_index: Option<u8>,
    #[serde(default)]
    pub acoustic_offset_ms: f64,
}

/// Real-time audio synchronization & calibration telemetry (`ui-gpui/src/live/audio.rs`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct AudioSyncTelemetrySnapshot {
    /// `"rustSyncV3"` | `"legacy"`
    #[serde(default)]
    pub backend: String,
    /// `"bypass"` | `"solo"` | `"sync"`
    #[serde(default)]
    pub mode: String,
    /// `"pcm16"` | `"opus"` | `"idle"`
    #[serde(default)]
    pub codec: String,
    #[serde(default)]
    pub secure: bool,
    #[serde(default)]
    pub clock_synced: bool,
    #[serde(default)]
    pub clock_offset_us: i64,
    #[serde(default)]
    pub sync_error_us: i32,
    /// `"idle"` | `"running"` | `"ok:+12.4ms"` | `"failed"`
    #[serde(default)]
    pub calibration: String,
    #[serde(default)]
    pub hint: String,
}

/// Complete cross-device audio routing, AEC, and calibration snapshot (`audio.status`).
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct AudioSnapshot {
    /// Host sources (`host_index: Some(0)` = Windows, `Some(1)` = macOS).
    #[serde(default)]
    pub hosts: Vec<AudioTrackSnapshot>,
    #[serde(default)]
    pub outputs: Vec<AudioTrackSnapshot>,
    #[serde(default)]
    pub inputs: Vec<AudioTrackSnapshot>,
    #[serde(default)]
    pub master: AudioTrackSnapshot,
    /// `"tape"` | `"matrix"` | `"dial"`
    #[serde(default)]
    pub router_view_mode: String,
    #[serde(default)]
    pub show_in_panel: bool,
    #[serde(default)]
    pub auto_speaker_aec: bool,
    #[serde(default)]
    pub processing: bool,
    #[serde(default)]
    pub capture_volume_keys: bool,
    /// `"follow_active_output"` | `"always_cursor_monitor"`
    #[serde(default)]
    pub volume_routing_mode: String,
    #[serde(default)]
    pub volume_key_target: String,
    #[serde(default)]
    pub tap_active: bool,
    #[serde(default)]
    pub bridge_status: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub focused_output_id: Option<String>,
    /// Live normalized microphone level `0.0..=1.0`.
    #[serde(default)]
    pub mic_level: f32,
    #[serde(default)]
    pub mic_hint: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub sync: Option<AudioSyncTelemetrySnapshot>,
}

// ============================================================================
// Domain 11: Global Hotkeys
// ============================================================================

/// Single configurable global hotkey binding slot (`hotkey.list`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HotkeySlotSnapshot {
    /// Canonical slot name: `"kvm_toggle"`, `"brightness_up"`, `"brightness_down"`,
    /// `"input_dp"`, `"input_hdmi1"`, `"input_hdmi2"`, `"input_usbc"`.
    pub slot: String,
    #[serde(default)]
    pub combo: String,
    #[serde(default)]
    pub default_combo: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub target: Option<String>,
    #[serde(default)]
    pub recording: bool,
}

/// Complete global hotkey registry state (`hotkey.list`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HotkeysSnapshot {
    #[serde(default)]
    pub capture_brightness_keys: bool,
    #[serde(default)]
    pub brightness_key_target: String,
    #[serde(default)]
    pub capture_volume_keys: bool,
    #[serde(default)]
    pub volume_key_target: String,
    #[serde(default)]
    pub input_switch_target: String,
    #[serde(default)]
    pub slots: Vec<HotkeySlotSnapshot>,
}

// ============================================================================
// Domain 12-15: Preferences, Permissions, Updater, Diagnostics
// ============================================================================

/// Labeled target choice (e.g. brightness key target dropdown).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct LabeledTargetSnapshot {
    pub id: String,
    #[serde(default)]
    pub label: String,
}

/// Transient brightness/volume HUD level pushed to GUI.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct HudLevelSnapshot {
    #[serde(default)]
    pub label: String,
    #[serde(default)]
    pub value: u32,
    #[serde(default)]
    pub is_volume: bool,
    #[serde(default)]
    pub muted: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub detail: Option<String>,
}

/// Transient user notice banner pushed to GUI.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct NoticeBannerSnapshot {
    #[serde(default)]
    pub kind: u32,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub detail: String,
    #[serde(default)]
    pub page: u32,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub display_id: Option<String>,
}

/// Engine-owned preference & appearance snapshot (`ui-gpui/src/center/preferences.rs`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PreferencesSnapshot {
    #[serde(default)]
    pub launch_at_login: bool,
    #[serde(default)]
    pub launch_at_login_requires_approval: bool,
    #[serde(default)]
    pub login_error: String,
    #[serde(default)]
    pub startup_mode: String,
    #[serde(default)]
    pub show_dock_icon: bool,
    #[serde(default)]
    pub theme: String,
    #[serde(default)]
    pub appearance: String,
    #[serde(default)]
    pub emboss_depth: u8,
    #[serde(default)]
    pub show_hud: bool,
    #[serde(default)]
    pub show_monitor_volume_osd: bool,
    #[serde(default)]
    pub notify_files: bool,
    #[serde(default)]
    pub notify_devices: bool,
    #[serde(default)]
    pub debug_logging: bool,
    #[serde(default)]
    pub capture_brightness_keys: bool,
    #[serde(default)]
    pub brightness_up_key: String,
    #[serde(default)]
    pub brightness_down_key: String,
    #[serde(default)]
    pub brightness_targets: Vec<LabeledTargetSnapshot>,
    #[serde(default)]
    pub selected_brightness_target_id: String,
    #[serde(default)]
    pub panel: UiPanelConfig,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub hud_level: Option<HudLevelSnapshot>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub banner: Option<NoticeBannerSnapshot>,
}

/// Windows UAC/InputService status details.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct InputServiceStatusSnapshot {
    /// `"installed"` | `"update_available"` | `"not_installed"`
    #[serde(default)]
    pub state: String,
    #[serde(default)]
    pub detail: String,
    #[serde(default)]
    pub action: String,
}

/// Cross-platform OS permission status (`daemon.permissions`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PermissionsSnapshot {
    /// macOS Accessibility ("设备控制和数据访问") or Windows InputService readiness.
    #[serde(default)]
    pub accessibility: bool,
    #[serde(default)]
    pub media_key_tap_active: bool,
    /// `"authorized"` | `"denied"` | `"not_determined"` | `"unsupported"`
    #[serde(default)]
    pub bluetooth: String,
    #[serde(default)]
    pub bluetooth_authorized: bool,
    #[serde(default)]
    pub local_network: String,
    #[serde(default)]
    pub firewall_allowed: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub input_service: Option<InputServiceStatusSnapshot>,
    #[serde(default)]
    pub launch_at_login: bool,
    #[serde(default)]
    pub launch_at_login_requires_approval: bool,
}

/// Software updater status (`update.status` / `update.check`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct UpdaterSnapshot {
    #[serde(default)]
    pub current_version: String,
    /// `"idle"` | `"checking"` | `"available"` | `"downloading"` | `"verifying"` | `"ready"` | `"installing"` | `"up_to_date"` | `"error"` | `"cancelled"`
    #[serde(default)]
    pub state: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub available_version: Option<String>,
    #[serde(default)]
    pub summary: String,
    #[serde(default)]
    pub action_label: String,
    #[serde(default)]
    pub size_text: String,
    #[serde(default)]
    pub feedback: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub progress_percent: Option<u8>,
    #[serde(default)]
    pub cert_change_detected: bool,
}

/// Rust core runtime backend telemetry embedded in diagnostics & preferences.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct EngineDiagnosticsSnapshot {
    #[serde(default)]
    pub abi_version: String,
    #[serde(default)]
    pub audio_backend: String,
    #[serde(default)]
    pub kvm_backend: String,
    #[serde(default)]
    pub transfer_backend: String,
    #[serde(default)]
    pub transfer_protocol: String,
    #[serde(default)]
    pub kvm_polling_hz: u32,
    #[serde(default)]
    pub peer_rtt_us: i32,
}

/// Engine diagnostics & log status (`diag.report`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DiagnosticsSnapshot {
    #[serde(default)]
    pub debug_logging: bool,
    #[serde(default)]
    pub log_directory: String,
    #[serde(default)]
    pub engine: EngineDiagnosticsSnapshot,
}

// ============================================================================
// Domain 16: AI Agent Gate & Keyed-BLAKE3 Audit Chain
// ============================================================================

/// Zero-trust AI Agent gate & audit state (`agent.status`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct AgentSnapshot {
    /// `"off"` | `"observe_only"` | `"interactive"`
    #[serde(default)]
    pub auth_level: String,
    /// `"idle"` | `"observe_only"` | `"active"` | `"paused_by_human"` | `"awaiting_confirm"` | `"revoked"`
    #[serde(default)]
    pub session_state: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub lease_id: Option<String>,
    #[serde(default)]
    pub ttl_remaining_ms: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub sensitive_boundary: Option<String>,
    #[serde(default)]
    pub audit_entries: u64,
    #[serde(default)]
    pub audit_tail_seq: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub audit_tail_hash: Option<String>,
}

/// Audit verification summary returned by `agent.audit_verify`.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct AgentAuditVerifyReport {
    pub valid: bool,
    pub entries: u64,
    pub tail_seq: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub tail_hash: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn canonical_snapshot_full_16_domain_roundtrip_and_zero_secret_fields() {
        let snap = CanonicalStateSnapshot {
            schema_version: CANONICAL_SNAPSHOT_SCHEMA_VERSION,
            host_id: "host:A1B2C3D4".into(),
            platform: "macos".into(),
            seq: 42,
            structural_rev: 3,
            ts_utc_ms: 1_798_876_800_123,
            daemon: DaemonSnapshot {
                pid: 1234,
                version: "1.2.0".into(),
                commit: "8581dba".into(),
                host_id: "host:A1B2C3D4".into(),
                platform: "macos".into(),
                uptime_s: 3600,
                mode: "headless".into(),
                ui_connected: true,
                config_path: "/Users/test/.config/midisplay/config.toml".into(),
                state_path: "/Users/test/Library/Application Support/MiDisplay/state.json".into(),
                ipc_path: "/tmp/midisplay-501/default.sock".into(),
                agent_ipc_path: "/tmp/midisplay-501/default-agent.sock".into(),
                memory_rss_bytes: 12_000_000,
                rust_core: "1.0 (0x00010000)".into(),
            },
            ui: UiStatusSnapshot {
                connected: true,
                clients: vec![UiClientInfo {
                    pid: 5678,
                    client_version: "1.2.0".into(),
                    open_windows: vec!["center".into()],
                    active_page: Some("displays".into()),
                }],
                open_windows: vec!["center".into()],
                active_page: Some("displays".into()),
            },
            displays: vec![DisplaySnapshot {
                id: "disp:uuid:37D8832A-0000-0000-0000-000000000001".into(),
                smart_id: Some("smart:550e8400-e29b-41d4-a716-446655440000".into()),
                name: "Mi Display 27".into(),
                alias: Some("Main".into()),
                kind: "smart".into(),
                is_physical: true,
                is_main: true,
                is_smart: true,
                is_online: true,
                is_connected: true,
                can_turn_off: true,
                is_selected: true,
                is_cursor: true,
                width: 3840,
                height: 2160,
                refresh_rate_hz: 144,
                mm_w: 597,
                mm_h: 336,
                channel: "ble+adb".into(),
                brightness: Some(80),
                contrast: Some(50),
                active_input_code: Some(29),
                supports_input_switch: true,
                picture_mode: Some("standard".into()),
                dimming_level: Some("medium".into()),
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
                    rates_hz: vec![60, 120, 144],
                    active: true,
                }],
                ddc: Some(DisplayDdcToolsSnapshot {
                    backend: "auto".into(),
                    backend_label: "DDC/CI".into(),
                    capabilities: "brightness,contrast,input".into(),
                    manual_diagonal_inches: Some(27.0),
                    ..Default::default()
                }),
                smart: Some(DisplaySmartToolsSnapshot {
                    adb_enabled: true,
                    adb_address: "192.168.1.50:5555".into(),
                    ble_enabled: true,
                    ble_paired: true,
                    has_ble_token: true,
                    ble_device_id: "A3F91C02".into(),
                    ..Default::default()
                }),
                ..Default::default()
            }],
            selected_display_id: Some("disp:uuid:37D8832A-0000-0000-0000-000000000001".into()),
            hardware: Some(HardwareHandoffSnapshot {
                panels: vec![HardwarePanelSnapshot {
                    id: "smart:550e8400-e29b-41d4-a716-446655440000".into(),
                    name: "Mi Display 27".into(),
                    input_code: 29,
                    online: true,
                    ports: vec![23, 24, 29, 30],
                    rebuild_ports: vec![29, 30],
                }],
                rebuild_supported: true,
                ..Default::default()
            }),
            layout: Some(LayoutSnapshot {
                tiles: vec![LayoutTileSnapshot {
                    id: "disp:uuid:37D8832A-0000-0000-0000-000000000001".into(),
                    name: "Main".into(),
                    host_id: "host:A1B2C3D4".into(),
                    host_index: 1,
                    x_mm: 0,
                    y_mm: 0,
                    w_mm: 597,
                    h_mm: 336,
                }],
                local_seam_warp: true,
                calibration_available: true,
                ..Default::default()
            }),
            topology: Some(TopologySnapshot {
                monitors: vec![TopologyMonitorSnapshot {
                    id: "topo:grp:1".into(),
                    display_id: Some("disp:uuid:37D8832A-0000-0000-0000-000000000001".into()),
                    name: "Main".into(),
                    merged: true,
                    hardware_switch_kind: "smart".into(),
                    ports: vec![TopologyPortSnapshot {
                        id: "port:topo:grp:1:dp".into(),
                        label: "DP".into(),
                        kind: "dp".into(),
                        host: "mac".into(),
                        confirmed: true,
                        active: true,
                        detected: true,
                        can_activate: true,
                    }],
                    ..Default::default()
                }],
                hosts: vec![TopologyHostSnapshot {
                    id: "host:A1B2C3D4".into(),
                    host_index: 1,
                    name: "Mac".into(),
                    local: true,
                    online: true,
                }],
                ..Default::default()
            }),
            peer: PeerSnapshot {
                local_host_id: "host:A1B2C3D4".into(),
                local_host_name: "MacBook Pro".into(),
                local_platform: "macos".into(),
                connected: true,
                ..Default::default()
            },
            kvm: KvmSnapshot {
                enabled: true,
                toggle_hotkey: "Ctrl+Cmd+K".into(),
                mouse_speed_percent: Some(100),
                polling_hz: 1000,
                backend: "rustCoreV3".into(),
                ..Default::default()
            },
            clipboard: ClipboardSnapshot {
                enabled: true,
                history: vec![ClipboardHistoryItemSnapshot {
                    id: "clip:1".into(),
                    title: "hello.txt".into(),
                    kind: "text".into(),
                    source_host: "host:A1B2C3D4".into(),
                    timestamp_ms: 1_798_876_800_000,
                    byte_size: 12,
                    actions: vec!["copy".into()],
                    ..Default::default()
                }],
                ..Default::default()
            },
            transfer: TransferSnapshot {
                active: vec![TransferItemSnapshot {
                    id: "xfer:1".into(),
                    title: "video.mp4".into(),
                    kind: "video".into(),
                    direction: "receive".into(),
                    state: "active".into(),
                    progress_percent: Some(45),
                    bytes_transferred: 45_000,
                    total_bytes: 100_000,
                    actions: vec!["pause".into(), "cancel".into()],
                    ..Default::default()
                }],
                protocol: "v3-blake3-lz4".into(),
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
                    id: "audio:local:BuiltInSpeaker".into(),
                    name: "Built-in Speaker".into(),
                    volume: 75,
                    route_bits: 2,
                    active: true,
                    local: Some(true),
                    ..Default::default()
                }],
                router_view_mode: "tape".into(),
                auto_speaker_aec: true,
                capture_volume_keys: true,
                volume_routing_mode: "follow_active_output".into(),
                sync: Some(AudioSyncTelemetrySnapshot {
                    backend: "rustSyncV3".into(),
                    mode: "sync".into(),
                    codec: "opus".into(),
                    secure: true,
                    clock_synced: true,
                    calibration: "idle".into(),
                    ..Default::default()
                }),
                ..Default::default()
            }),
            hotkeys: HotkeysSnapshot {
                capture_brightness_keys: true,
                brightness_key_target: "cursor".into(),
                capture_volume_keys: true,
                volume_key_target: "cursor".into(),
                input_switch_target: "cursor".into(),
                slots: vec![HotkeySlotSnapshot {
                    slot: "kvm_toggle".into(),
                    combo: "Ctrl+Cmd+K".into(),
                    default_combo: "Ctrl+Cmd+K".into(),
                    ..Default::default()
                }],
            },
            preferences: PreferencesSnapshot {
                theme: "glass".into(),
                appearance: "system".into(),
                emboss_depth: 50,
                show_hud: true,
                notify_files: true,
                notify_devices: true,
                ..Default::default()
            },
            permissions: PermissionsSnapshot {
                accessibility: true,
                bluetooth: "authorized".into(),
                bluetooth_authorized: true,
                ..Default::default()
            },
            updater: UpdaterSnapshot {
                current_version: "1.2.0".into(),
                state: "idle".into(),
                ..Default::default()
            },
            diag: DiagnosticsSnapshot {
                engine: EngineDiagnosticsSnapshot {
                    abi_version: "1.0 (0x00010000)".into(),
                    audio_backend: "rustSyncV3".into(),
                    kvm_backend: "rustCoreV3".into(),
                    transfer_backend: "rustCoreV3".into(),
                    transfer_protocol: "v3-blake3-lz4".into(),
                    kvm_polling_hz: 1000,
                    peer_rtt_us: 450,
                },
                ..Default::default()
            },
            agent: AgentSnapshot {
                auth_level: "off".into(),
                session_state: "idle".into(),
                ..Default::default()
            },
            ..Default::default()
        };

        let json_str = serde_json::to_string(&snap).unwrap();
        assert!(!json_str.contains("token_secret"));
        assert!(!json_str.contains("private_key"));
        let decoded: CanonicalStateSnapshot = serde_json::from_str(&json_str).unwrap();
        assert_eq!(decoded, snap);

        // Partial domain snapshots deserialize cleanly via #[serde(default)].
        let partial: CanonicalStateSnapshot =
            serde_json::from_value(json!({ "host_id": "host:DEADBEEF" })).unwrap();
        assert_eq!(partial.schema_version, CANONICAL_SNAPSHOT_SCHEMA_VERSION);
        assert_eq!(partial.host_id, "host:DEADBEEF");
        assert!(partial.displays.is_empty());
    }

    #[test]
    fn ui_validation_helpers_match_spec() {
        for s in ["panel", "center", "synergy", "audio", "preferences"] {
            assert!(is_valid_ui_surface(s));
        }
        assert!(!is_valid_ui_surface("unknown"));

        for a in [
            "ui.open",
            "ui.close",
            "ui.toggle",
            "ui.quit",
            "ui.preview_hud",
            "ui.test_notice",
        ] {
            assert!(is_valid_ui_directive_action(a));
        }
        assert!(!is_valid_ui_directive_action("ui.status"));
    }
}
