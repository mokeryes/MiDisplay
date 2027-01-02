//! Deterministic projection from canonical 16-domain [`CanonicalStateSnapshot`] + incremental
//! [`EventEnvelope`] updates into `ui-gpui/src/live.rs::Snapshot`.
//!
//! CRITICAL INVARIANT (`AGENTS.md` §3.1):
//! - `session` stays constant for the lifetime of the GPUI process so `live.rs::State::apply`
//!   never drops snapshots after an engine reconnect.
//! - `generation` increments ONLY on `structural == true` events, `structural_rev` increases,
//!   or session reconnect — NEVER on brightness, contrast, volume, transfer progress, mic level,
//!   sync telemetry, or online status refreshes, preserving active sliders, menus, layout drags,
//!   and `PendingKey` optimistic states.

use super::handles::{AudioTrackKind, HandleRegistry, PeerEntryRef};
use crate::live;
use midisplay_control::protocol::EventEnvelope;
use midisplay_control::snapshot::{
    AudioSnapshot, AudioSyncTelemetrySnapshot, AudioTrackSnapshot, CanonicalStateSnapshot,
    ClipboardSnapshot, CollaborationRowSnapshot, DiagnosticsSnapshot, DisplayChoiceSnapshot,
    DisplayDdcToolsSnapshot, DisplayPortSnapshot, DisplaySmartToolsSnapshot, DisplaySnapshot,
    HardwareHandoffSnapshot, HotkeysSnapshot, HudLevelSnapshot, KvmSnapshot, LayoutSnapshot,
    NoticeBannerSnapshot, PeerDeviceSnapshot, PeerSnapshot, PermissionsSnapshot,
    PreferencesSnapshot, TopologySnapshot, TransferItemSnapshot, TransferSnapshot, UpdaterSnapshot,
    MAX_CLIPBOARD_HISTORY_ITEMS, MAX_THUMBNAIL_B64_LEN,
};
use serde::Serialize;
use serde_json::{Value, json};
use std::collections::{BTreeMap, HashSet};

const MAX_DISPLAYS: usize = 16;
const MAX_PORTS_PER_DISPLAY: usize = 32;
const MAX_MODES_PER_DISPLAY: usize = 24;
const MAX_RATES_PER_MODE: usize = 16;
const MAX_LAYOUT_TILES: usize = 32;
const MAX_TOPO_MONITORS: usize = 32;
const MAX_TOPO_PORTS: usize = 8;
const MAX_AUDIO_TRACKS: usize = 30;
const MAX_HARDWARE_PANELS: usize = 16;
const MAX_THUMBNAIL_TOTAL_BUDGET: usize = 40 * 1024;
const LAYOUT_COORD_LIMIT: i32 = 1_000_000;

/// Outcome of applying an incoming server event notification to [`IpcProjector`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EventApplyOutcome {
    /// Non-structural event applied directly to cached canonical state (no RPC refresh needed;
    /// `generation` guaranteed unchanged).
    PatchedInPlace,
    /// Event payload carried a full replacement snapshot (`generation` bumped only if structural).
    ReplacedSnapshot { generation_changed: bool },
    /// Caller should pull a coalesced `state.snapshot` from the engine.
    NeedsSnapshotRefresh { structural: bool },
}

/// Stateful projector turning canonical engine state & incremental events into validated
/// `live::Snapshot` values while enforcing `generation` invariance.
pub struct IpcProjector {
    session: u32,
    generation: u32,
    last_structural_rev: u64,
    has_initial_snapshot: bool,
    canonical: CanonicalStateSnapshot,
    handles: HandleRegistry,
    offline_reason: Option<String>,
    preview_level_override: Option<HudLevelSnapshot>,
    test_notice_override: Option<Option<NoticeBannerSnapshot>>,
    last_applied_prefs: Option<u32>,
    last_dark_state: bool,
}

impl IpcProjector {
    pub fn new(session: u32) -> Self {
        Self {
            session: session.max(1),
            generation: 0,
            last_structural_rev: 0,
            has_initial_snapshot: false,
            canonical: CanonicalStateSnapshot::default(),
            handles: HandleRegistry::new(),
            offline_reason: None,
            preview_level_override: None,
            test_notice_override: None,
            last_applied_prefs: None,
            last_dark_state: false,
        }
    }

    pub fn session(&self) -> u32 {
        self.session
    }

    pub fn generation(&self) -> u32 {
        self.generation
    }

    pub fn canonical(&self) -> &CanonicalStateSnapshot {
        &self.canonical
    }

    pub fn handles(&self) -> &HandleRegistry {
        &self.handles
    }

    pub fn is_offline(&self) -> bool {
        self.offline_reason.is_some()
    }

    pub fn last_applied_prefs(&self) -> Option<u32> {
        self.last_applied_prefs
    }

    pub fn set_last_applied_prefs(&mut self, bits: u32) {
        self.last_applied_prefs = Some(bits);
        self.last_dark_state = (bits & (1 << 8)) != 0;
    }

    /// Replaces canonical state from a full `state.snapshot` pull.
    ///
    /// Increments `generation` ONLY on:
    /// - initial snapshot (`0 -> 1`),
    /// - explicit `force_structural == true` (reconnect or prior `structural == true` event), or
    /// - monotonic `snap.structural_rev > self.last_structural_rev`.
    ///
    /// Returns `true` if `generation` changed.
    pub fn apply_full_snapshot(
        &mut self,
        snap: CanonicalStateSnapshot,
        force_structural: bool,
    ) -> bool {
        let should_bump = if !self.has_initial_snapshot {
            self.has_initial_snapshot = true;
            self.last_structural_rev = snap.structural_rev;
            true
        } else if force_structural || snap.structural_rev > self.last_structural_rev {
            self.last_structural_rev = self.last_structural_rev.max(snap.structural_rev);
            true
        } else {
            false
        };

        if should_bump {
            self.bump_generation();
        }
        self.offline_reason = None;
        self.canonical = snap;
        should_bump
    }

    /// Records a disconnect without mutating `session` or `generation`.
    pub fn mark_disconnected(&mut self, reason: impl Into<String>) {
        if !self.has_initial_snapshot {
            self.has_initial_snapshot = true;
            self.generation = 1;
        }
        self.offline_reason = Some(reason.into());
    }

    /// Clears offline banner and forces a structural `generation` bump on reconnect while
    /// keeping `session` identical so `live.rs` accepts the fresh snapshot cleanly.
    pub fn mark_reconnected(&mut self, fresh: CanonicalStateSnapshot) {
        self.offline_reason = None;
        self.preview_level_override = None;
        self.test_notice_override = None;
        self.apply_full_snapshot(fresh, true);
    }

    pub fn set_preview_hud(&mut self, level: HudLevelSnapshot) {
        self.preview_level_override = Some(level);
    }

    pub fn clear_preview_hud(&mut self) {
        self.preview_level_override = None;
    }

    pub fn set_test_notice(&mut self, banner: Option<NoticeBannerSnapshot>) {
        self.test_notice_override = Some(banner);
    }

    pub fn clear_test_notice(&mut self) {
        self.test_notice_override = None;
    }

    /// Applies an incremental [`EventEnvelope`] push notification.
    ///
    /// Strictly preserves `generation` when `env.structural == false`!
    pub fn apply_event(&mut self, env: &EventEnvelope) -> EventApplyOutcome {
        if env.seq > self.canonical.seq {
            self.canonical.seq = env.seq;
        }
        if env.ts_utc_ms > 0 {
            self.canonical.ts_utc_ms = env.ts_utc_ms;
        }

        // If the server embedded a complete canonical snapshot in the event payload, consume it directly.
        if env.kind == "state.snapshot" {
            if let Ok(snap) = serde_json::from_value::<CanonicalStateSnapshot>(env.payload.clone()) {
                let changed = self.apply_full_snapshot(snap, env.structural);
                return EventApplyOutcome::ReplacedSnapshot {
                    generation_changed: changed,
                };
            }
        } else if let Some(snap_val) = env.payload.get("snapshot").filter(|v| v.is_object()) {
            if let Ok(snap) = serde_json::from_value::<CanonicalStateSnapshot>(snap_val.clone()) {
                let changed = self.apply_full_snapshot(snap, env.structural);
                return EventApplyOutcome::ReplacedSnapshot {
                    generation_changed: changed,
                };
            }
        }

        // Structural events always trigger a snapshot refresh with a `generation` bump.
        if env.structural {
            return EventApplyOutcome::NeedsSnapshotRefresh { structural: true };
        }

        // Non-structural fast in-place patching (ZERO RPC round-trip, ZERO generation bump).
        if self.try_patch_non_structural_event(env) {
            return EventApplyOutcome::PatchedInPlace;
        }

        // Complex non-structural event: refresh state.snapshot WITHOUT bumping generation.
        EventApplyOutcome::NeedsSnapshotRefresh { structural: false }
    }

    fn try_patch_non_structural_event(&mut self, env: &EventEnvelope) -> bool {
        let p = &env.payload;
        match env.kind.as_str() {
            "display.brightness_changed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(val) = p.get("brightness").or_else(|| p.get("value")).and_then(Value::as_i64) else {
                    return false;
                };
                let clamped = val.clamp(-1, 100) as i32;
                let mut hit = false;
                for d in &mut self.canonical.displays {
                    if d.id == id || d.smart_id.as_deref() == Some(id) {
                        d.brightness = Some(clamped);
                        hit = true;
                    }
                }
                if let Some(topo) = &mut self.canonical.topology {
                    for m in &mut topo.monitors {
                        if m.id == id || m.display_id.as_deref() == Some(id) {
                            if !m.active_on_local {
                                m.remote_brightness = Some(clamped);
                                hit = true;
                            }
                        }
                    }
                }
                hit
            }
            "display.contrast_changed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(val) = p.get("contrast").or_else(|| p.get("value")).and_then(Value::as_i64) else {
                    return false;
                };
                let clamped = val.clamp(-1, 100) as i32;
                if let Some(d) = self.canonical.displays.iter_mut().find(|d| d.id == id) {
                    d.contrast = Some(clamped);
                    return true;
                }
                false
            }
            "display.power_changed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let on = p
                    .get("powered_on")
                    .or_else(|| p.get("on"))
                    .and_then(Value::as_bool);
                let Some(on) = on else { return false };
                let mut hit = false;
                for d in &mut self.canonical.displays {
                    if d.id == id {
                        d.is_off = !on;
                        hit = true;
                    }
                }
                if let Some(topo) = &mut self.canonical.topology {
                    for m in &mut topo.monitors {
                        if m.display_id.as_deref() == Some(id) || m.id == id {
                            m.off = !on;
                        }
                    }
                }
                hit
            }
            "display.input_changed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(code) = p.get("code").or_else(|| p.get("input_code")).and_then(Value::as_u64) else {
                    return false;
                };
                let opcode = p.get("opcode").and_then(Value::as_u64).unwrap_or(0) as u8;
                if let Some(d) = self.canonical.displays.iter_mut().find(|d| d.id == id) {
                    let packed = if d.is_ddc && !d.is_smart && opcode != 0 && code <= 0xFFFF {
                        ((opcode as u32) << 16) | (code as u32)
                    } else {
                        code as u32
                    };
                    d.active_input_code = Some(packed);
                    for port in &mut d.ports {
                        port.active = port.code == code as u32 && (opcode == 0 || port.opcode == opcode);
                    }
                    return true;
                }
                false
            }
            "display.online_changed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(online) = p.get("online").and_then(Value::as_bool) else {
                    return false;
                };
                if let Some(d) = self
                    .canonical
                    .displays
                    .iter_mut()
                    .find(|d| d.id == id || d.smart_id.as_deref() == Some(id))
                {
                    d.is_online = online;
                    if d.is_smart {
                        d.is_connected = online;
                    }
                    return true;
                }
                false
            }
            "display.renamed" => {
                let Some(id) = p.get("display_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(name) = p.get("name").and_then(Value::as_str) else {
                    return false;
                };
                let mut hit = false;
                for d in &mut self.canonical.displays {
                    if d.id == id {
                        d.alias = Some(name.to_owned());
                        hit = true;
                    }
                }
                if let Some(topo) = &mut self.canonical.topology {
                    for m in &mut topo.monitors {
                        if m.id == id || m.display_id.as_deref() == Some(id) {
                            m.name = name.to_owned();
                            hit = true;
                        }
                    }
                }
                hit
            }
            "audio.mic_level" => {
                let Some(level) = p.get("mic_level").or_else(|| p.get("level")).and_then(Value::as_f64) else {
                    return false;
                };
                let Some(audio) = &mut self.canonical.audio else {
                    return false;
                };
                audio.mic_level = (level as f32).clamp(0.0, 1.0);
                if let Some(hint) = p.get("mic_hint").and_then(Value::as_str) {
                    audio.mic_hint = hint.to_owned();
                }
                true
            }
            "audio.volume_changed" => {
                let Some(target_id) = p.get("target_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(vol) = p.get("volume").and_then(Value::as_u64) else {
                    return false;
                };
                let vol = vol.min(100) as u32;
                let Some(audio) = &mut self.canonical.audio else {
                    return false;
                };
                if let Some(t) = find_audio_track_mut(audio, target_id) {
                    t.volume = vol;
                    return true;
                }
                false
            }
            "audio.mute_changed" => {
                let Some(target_id) = p.get("target_id").or_else(|| p.get("id")).and_then(Value::as_str) else {
                    return false;
                };
                let Some(muted) = p.get("muted").and_then(Value::as_bool) else {
                    return false;
                };
                let Some(audio) = &mut self.canonical.audio else {
                    return false;
                };
                if let Some(t) = find_audio_track_mut(audio, target_id) {
                    t.muted = muted;
                    return true;
                }
                false
            }
            "audio.sync_telemetry" => {
                let Some(audio) = &mut self.canonical.audio else {
                    return false;
                };
                if let Ok(sync) = serde_json::from_value::<AudioSyncTelemetrySnapshot>(p.clone()) {
                    audio.sync = Some(sync);
                    return true;
                }
                false
            }
            "transfer.progress" => {
                let Some(xfer_id) = p
                    .get("transfer_id")
                    .or_else(|| p.get("id"))
                    .and_then(Value::as_str)
                else {
                    return false;
                };
                let Some(item) = self
                    .canonical
                    .transfer
                    .active
                    .iter_mut()
                    .find(|t| t.id == xfer_id)
                else {
                    return false;
                };
                if let Some(pct) = p.get("progress_percent").and_then(Value::as_u64) {
                    item.progress_percent = Some(pct.min(100) as u8);
                }
                if let Some(done) = p.get("bytes_transferred").and_then(Value::as_u64) {
                    item.bytes_transferred = done;
                }
                if let Some(total) = p.get("total_bytes").and_then(Value::as_u64) {
                    item.total_bytes = total;
                }
                if let Some(speed) = p.get("speed_bps").and_then(Value::as_u64) {
                    item.speed_bps = speed;
                }
                if let Some(detail) = p.get("detail").and_then(Value::as_str) {
                    item.detail = detail.to_owned();
                }
                if let Some(state) = p.get("state").and_then(Value::as_str) {
                    item.state = state.to_owned();
                }
                true
            }
            "hud.level" => {
                if let Ok(level) = serde_json::from_value::<HudLevelSnapshot>(p.clone()) {
                    self.preview_level_override = None;
                    self.canonical.preferences.hud_level = Some(level);
                    return true;
                }
                false
            }
            "ui.notice" => {
                if let Ok(banner) = serde_json::from_value::<NoticeBannerSnapshot>(p.clone()) {
                    self.test_notice_override = None;
                    self.canonical.preferences.banner = Some(banner);
                    return true;
                }
                false
            }
            "updater.progress" => {
                if let Some(pct) = p.get("progress_percent").and_then(Value::as_u64) {
                    self.canonical.updater.progress_percent = Some(pct.min(100) as u8);
                }
                if let Some(summary) = p.get("summary").and_then(Value::as_str) {
                    self.canonical.updater.summary = summary.to_owned();
                }
                if let Some(state) = p.get("state").and_then(Value::as_str) {
                    self.canonical.updater.state = state.to_owned();
                }
                true
            }
            // Self-emitted UI status events do not require a full state pull.
            "ui.connected" | "ui.disconnected" | "ui.state_changed" => true,
            _ => false,
        }
    }

    fn bump_generation(&mut self) {
        self.generation = self.generation.wrapping_add(1);
        if self.generation == 0 {
            self.generation = 1;
        }
    }

    /// Encodes the canonical preferences (`ui.theme`, `ui.appearance`, `ui.emboss_depth`,
    /// `ui.panel.*`) into `ui-gpui/src/model.rs::Model::prefs()` bitfield layout (`< 16384`).
    pub fn encode_prefs_bits(&self) -> u32 {
        let p = &self.canonical.preferences;
        let depth = (p.emboss_depth as u32).min(100);
        let soft = p.theme.eq_ignore_ascii_case("soft");
        let dark = match p.appearance.trim().to_ascii_lowercase().as_str() {
            "dark" => true,
            "light" => false,
            _ => self.last_dark_state,
        };
        let modules = (u32::from(p.panel.show_picture_controls))
            | (u32::from(p.panel.show_audio_mixer) << 1)
            | (u32::from(p.panel.show_display_power) << 2)
            | (u32::from(p.panel.show_topology_rebuild) << 3);
        let reduced_motion = self.last_applied_prefs.is_some_and(|v| (v & (1 << 13)) != 0);
        depth
            | (u32::from(soft) << 7)
            | (u32::from(dark) << 8)
            | (modules << 9)
            | (u32::from(reduced_motion) << 13)
    }

    /// Decodes a `Model::prefs()` bitmask (event 106) into canonical `config.set` entries.
    pub fn decode_prefs_to_config_entries(bits: u32) -> BTreeMap<String, Value> {
        let depth = (bits & 0x7F).min(100);
        let soft = (bits & (1 << 7)) != 0;
        let dark = (bits & (1 << 8)) != 0;
        let modules = (bits >> 9) & 0x0F;
        let mut entries = BTreeMap::new();
        entries.insert(
            "ui.theme".to_owned(),
            json!(if soft { "soft" } else { "glass" }),
        );
        entries.insert(
            "ui.appearance".to_owned(),
            json!(if dark { "dark" } else { "light" }),
        );
        entries.insert("ui.emboss_depth".to_owned(), json!(depth));
        entries.insert(
            "ui.panel.show_picture_controls".to_owned(),
            json!((modules & 1) != 0),
        );
        entries.insert(
            "ui.panel.show_audio_mixer".to_owned(),
            json!((modules & 2) != 0),
        );
        entries.insert(
            "ui.panel.show_display_power".to_owned(),
            json!((modules & 4) != 0),
        );
        entries.insert(
            "ui.panel.show_topology_rebuild".to_owned(),
            json!((modules & 8) != 0),
        );
        entries
    }

    /// Projects the current canonical state into a validated [`live::Snapshot`].
    pub fn project(&mut self, ack: u64, result: &str) -> Result<live::Snapshot, String> {
        if self.generation == 0 {
            self.generation = 1;
        }
        let wire = self.build_wire_snapshot(ack, result);
        let bytes = serde_json::to_vec(&wire).map_err(|e| format!("serialize projected snapshot: {e}"))?;
        let snap = serde_json::from_slice::<live::Snapshot>(&bytes)
            .map_err(|e| format!("deserialize projected live::Snapshot: {e}"))?;
        if !snap.is_valid() {
            return Err("projected live::Snapshot failed live::Snapshot::valid() invariant".to_owned());
        }
        Ok(snap)
    }

    fn build_wire_snapshot(&mut self, ack: u64, result: &str) -> WireSnapshot {
        let displays = self.project_displays();
        let overflow =
            self.canonical.displays_overflow || self.canonical.displays.len() > MAX_DISPLAYS;
        let hardware = self.project_hardware();
        let layout = self.project_layout();
        let collaboration = self.project_collaboration();
        let audio = self.project_audio();
        let preferences = self.project_preferences();

        WireSnapshot {
            version: 1,
            session: self.session,
            generation: self.generation,
            displays,
            overflow,
            ack,
            result: result.to_owned(),
            collaboration: Some(collaboration),
            audio,
            layout,
            hardware,
            preferences: Some(preferences),
        }
    }

    fn project_displays(&mut self) -> Vec<WireScreen> {
        let raw_displays = self.canonical.displays.clone();
        let mut out = Vec::with_capacity(raw_displays.len().min(MAX_DISPLAYS));
        let mut seen_keys = HashSet::new();

        for d in raw_displays.iter().take(MAX_DISPLAYS) {
            if d.id.trim().is_empty() {
                continue;
            }
            let key = self.handles.intern_display(&d.id);
            if !seen_keys.insert(key) {
                continue;
            }
            let name = display_effective_name(d);
            let channel = format_channel_label(d);
            let light = d.brightness.map_or(-1, |v| v.clamp(-1, 100));
            let rotation = normalize_rotation(d.rotation_degrees);
            let (ports, input) = project_display_ports(d);
            let modes = self.project_display_modes(key, d);
            let tools = self.project_display_tools(d);

            let detail = WireDetail {
                kind: if d.kind.is_empty() {
                    if d.is_builtin {
                        "builtin".to_owned()
                    } else if d.is_smart {
                        "smart".to_owned()
                    } else {
                        "external".to_owned()
                    }
                } else {
                    d.kind.clone()
                },
                main: d.is_main,
                smart: d.is_smart,
                tools,
                ddc: d.is_ddc,
                connected: d.is_connected,
                status: d.status_text.clone(),
                picture: map_picture_mode(d.picture_mode.as_deref()),
                hdr: d.hdr,
                dimming: map_dimming_level(d.dimming_level.as_deref()),
                contrast: d.contrast.map_or(-1, |v| v.clamp(-1, 100)),
                probing: d.probing,
                sync: d.sync_input || self.canonical.sync_input_switch,
                multi: d.multi_display_sync_available,
                swap: d.can_swap,
                rebuild: d.can_rebuild,
                phase: d.phase_text.clone(),
            };

            out.push(WireScreen {
                key,
                name,
                builtin: d.is_builtin,
                width: d.width,
                height: d.height,
                hz: d.refresh_rate_hz,
                mm_w: d.mm_w,
                mm_h: d.mm_h,
                channel,
                light,
                off: d.is_off,
                can_off: d.can_turn_off,
                ports,
                input,
                writable: d.supports_input_switch && !d.is_builtin,
                rotation,
                can_rotate: d.can_rotate && !d.is_builtin,
                modes,
                detail,
            });
        }

        out
    }

    fn project_display_modes(&mut self, display_key: u32, d: &DisplaySnapshot) -> Vec<WireMode> {
        let mut out = Vec::new();
        let mut seen = HashSet::new();
        for m in &d.modes {
            if out.len() >= MAX_MODES_PER_DISPLAY {
                break;
            }
            if m.width == 0 || m.height == 0 {
                continue;
            }
            let id = self.handles.intern_display_mode(display_key, m);
            if !seen.insert(id) {
                continue;
            }
            out.push(WireMode {
                id,
                w: m.width,
                h: m.height,
                px_w: if m.pixel_width > 0 { m.pixel_width } else { m.width },
                px_h: if m.pixel_height > 0 { m.pixel_height } else { m.height },
                hidpi: m.hidpi,
                rates: m.rates_hz.iter().copied().take(MAX_RATES_PER_MODE).collect(),
                active: m.active,
            });
        }
        out
    }

    fn project_display_tools(&mut self, d: &DisplaySnapshot) -> WireTools {
        let mut t = WireTools::default();
        if let Some(smart) = &d.smart {
            apply_smart_tools(&mut self.handles, &d.id, smart, &mut t);
        }
        if let Some(ddc) = &d.ddc {
            apply_ddc_tools(&mut self.handles, &d.id, ddc, &mut t);
        }
        t
    }

    fn project_hardware(&mut self) -> Option<WireHardware> {
        let hw: HardwareHandoffSnapshot = self.canonical.hardware.clone()?;
        let mut panels = Vec::new();
        let mut seen = HashSet::new();
        for p in hw.panels.iter().take(MAX_HARDWARE_PANELS) {
            if p.id.trim().is_empty() {
                continue;
            }
            let id = self.handles.intern_hardware_panel(&p.id);
            if !seen.insert(id) {
                continue;
            }
            let clean_name = sanitize_non_empty(&p.name, "智能显示器", 1024);
            let mut valid_ports = Vec::new();
            for &code in &p.ports {
                if matches!(code, 23 | 24 | 29 | 30) && !valid_ports.contains(&code) && valid_ports.len() < 4 {
                    valid_ports.push(code);
                }
            }
            let mut valid_rebuild_ports = Vec::new();
            for &code in &p.rebuild_ports {
                if valid_ports.contains(&code)
                    && !valid_rebuild_ports.contains(&code)
                    && valid_rebuild_ports.len() < 4
                {
                    valid_rebuild_ports.push(code);
                }
            }
            let input = if matches!(p.input_code, 0 | 23 | 24 | 29 | 30) {
                p.input_code
            } else {
                0
            };
            panels.push(WireHardwarePanel {
                id,
                name: clean_name,
                input,
                online: p.online,
                ports: valid_ports,
                rebuild_ports: valid_rebuild_ports,
            });
        }
        let cancel_id = hw
            .cancel_id
            .as_deref()
            .filter(|s| !s.is_empty())
            .map_or(0, |s| self.handles.intern_hardware_cancel(s));
        Some(WireHardware {
            panels,
            busy: hw.busy,
            cancel_id,
            status: truncate_utf8_bytes(&hw.status, 2048),
            rebuild_supported: hw.rebuild_supported,
            rebuild_hint: truncate_utf8_bytes(&hw.rebuild_hint, 1024),
        })
    }

    fn project_layout(&mut self) -> Option<WireLayout> {
        if self.canonical.layout.is_none() && self.canonical.topology.is_none() {
            return None;
        }
        let layout: LayoutSnapshot = self.canonical.layout.clone().unwrap_or_default();
        let mut tiles = Vec::new();
        let mut seen_tiles = HashSet::new();
        for t in layout.tiles.iter().take(MAX_LAYOUT_TILES) {
            if t.id.trim().is_empty() || !(1..=100_000).contains(&t.w_mm) || !(1..=100_000).contains(&t.h_mm) {
                continue;
            }
            let id = self.handles.intern_layout_tile(&t.id);
            if !seen_tiles.insert(id) {
                continue;
            }
            tiles.push(WireTile {
                id,
                name: t.name.clone(),
                host: (t.host_index as usize).min(1),
                x: t.x_mm.clamp(-LAYOUT_COORD_LIMIT, LAYOUT_COORD_LIMIT),
                y: t.y_mm.clamp(-LAYOUT_COORD_LIMIT, LAYOUT_COORD_LIMIT),
                w: t.w_mm,
                h: t.h_mm,
            });
        }

        let topology = self.project_topology();
        Some(WireLayout {
            tiles,
            warp: layout.local_seam_warp,
            recommended: layout.seam_warp_recommended,
            active: layout.calibration_active,
            initiator: layout.calibration_initiator,
            available: layout.calibration_available,
            undo: layout.can_undo,
            topology,
        })
    }

    fn project_topology(&mut self) -> Option<WireTopology> {
        let topo: TopologySnapshot = self.canonical.topology.clone()?;
        let mut hosts = Vec::new();
        let mut seen_hosts = HashSet::new();
        for h in &topo.hosts {
            let hid = (h.host_index as u32).min(1);
            if seen_hosts.insert(hid) {
                hosts.push(WireTopoHost {
                    id: hid,
                    name: if h.name.is_empty() {
                        if hid == 0 { "Windows".into() } else { "Mac".into() }
                    } else {
                        h.name.clone()
                    },
                    local: h.local,
                    online: h.online,
                });
            }
        }

        let mut monitors = Vec::new();
        let mut seen_mons = HashSet::new();
        let mut seen_ports = HashSet::new();
        for m in topo.monitors.iter().take(MAX_TOPO_MONITORS) {
            if m.id.trim().is_empty() {
                continue;
            }
            let mon_id = self.handles.intern_topo_monitor(&m.id);
            if !seen_mons.insert(mon_id) {
                continue;
            }
            let display_key = m
                .display_id
                .as_deref()
                .and_then(|did| self.handles.lookup_display_handle(did))
                .unwrap_or(0);
            let suspect_group = m
                .suspect_group_id
                .as_deref()
                .filter(|s| !s.is_empty())
                .map_or(0, |s| self.handles.intern_topo_suspect(s));

            let mut ports = Vec::new();
            for p in m.ports.iter().take(MAX_TOPO_PORTS) {
                if p.id.trim().is_empty() {
                    continue;
                }
                let pid = self.handles.intern_topo_port(&m.id, &p.id, &p.label);
                if !seen_ports.insert(pid) {
                    continue;
                }
                ports.push(WireTopoPort {
                    id: pid,
                    label: p.label.clone(),
                    kind: p.kind.clone(),
                    host: parse_host_slot(&p.host),
                    confirmed: p.confirmed,
                    active: p.active,
                    detected: p.detected,
                    can_activate: p.can_activate,
                });
            }

            let hw_kind = if m.hardware_switch_kind.is_empty() {
                "none".to_owned()
            } else {
                m.hardware_switch_kind.clone()
            };

            monitors.push(WireTopoMonitor {
                id: mon_id,
                name: m.name.clone(),
                pnp: m.pnp.clone(),
                week: m.week,
                year: m.year,
                mm_w: m.mm_w,
                mm_h: m.mm_h,
                px_w: m.px_w,
                px_h: m.px_h,
                portrait: m.portrait,
                builtin: m.builtin,
                merged: m.merged,
                needs_active_choice: m.needs_active_choice,
                suspect_group,
                suspect_hint: m.suspect_hint.clone(),
                hz: m.hz,
                display_key,
                off: m.off,
                offline: m.offline,
                active_on_local: m.active_on_local,
                connected_locally: m.connected_locally,
                hardware_switch_kind: hw_kind,
                needs_smart_pairing: m.needs_smart_pairing,
                remote_light: m.remote_brightness.map_or(-1, |v| v.clamp(-1, 100)),
                desktop_um: m.desktop_um,
                ports,
            });
        }

        let undo_merge_id = topo
            .undo_merge_id
            .as_deref()
            .and_then(|mid| self.handles.lookup_topo_monitor_handle(mid))
            .unwrap_or(0);

        Some(WireTopology {
            monitors,
            hosts,
            suspect_count: topo.suspect_count,
            undo_merge_id,
        })
    }

    fn project_collaboration(&mut self) -> WirePeers {
        let peer: PeerSnapshot = self.canonical.peer.clone();
        let kvm: KvmSnapshot = self.canonical.kvm.clone();
        let clip: ClipboardSnapshot = self.canonical.clipboard.clone();
        let xfer: TransferSnapshot = self.canonical.transfer.clone();
        let perms: PermissionsSnapshot = self.canonical.permissions.clone();
        let platform = self.canonical.platform.clone();

        let mut active = Vec::new();
        for d in &peer.active {
            active.push(self.project_peer_device(
                &format!("active:{}", d.id),
                d,
                PeerEntryRef::ActivePeer {
                    host_id: d.id.clone(),
                },
            ));
        }
        let mut nearby = Vec::new();
        for d in &peer.nearby {
            nearby.push(self.project_peer_device(
                &format!("nearby:{}", d.id),
                d,
                PeerEntryRef::NearbyPeer {
                    host_id: d.id.clone(),
                    address: d.address.clone(),
                },
            ));
        }
        let mut trusted = Vec::new();
        for d in &peer.trusted {
            let host_id = d.device_id.clone().unwrap_or_else(|| d.id.clone());
            trusted.push(self.project_peer_device(
                &format!("trusted:{}", d.id),
                d,
                PeerEntryRef::TrustedSlot {
                    slot_id: d.id.clone(),
                    host_id,
                },
            ));
        }
        let mut pending = Vec::new();
        for d in &peer.pending_requests {
            pending.push(self.project_peer_device(
                &format!("pending:{}", d.id),
                d,
                PeerEntryRef::PendingRequest {
                    host_id: d.id.clone(),
                },
            ));
        }
        let mut relay = Vec::new();
        for r in &peer.relay_displays {
            let id = self.handles.intern_peer_entry(
                &format!("relay:{}", r.id),
                PeerEntryRef::RelayDisplay {
                    display_id: r.id.clone(),
                },
            );
            relay.push(WirePeerEntry {
                id,
                title: truncate_chars(&r.title, 96),
                detail: truncate_chars(&r.detail, 150),
                host: -1,
                link: String::new(),
                actions: r.actions.clone(),
                permission_label: None,
                enabled: None,
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            });
        }

        // KVM keyboard rows: use server-provided rows when populated, otherwise synthesize canonical Chinese rows.
        let keyboard = if !kvm.rows.is_empty() {
            kvm.rows
                .iter()
                .map(|r| self.project_collab_row("kvm", r, PeerEntryRef::KvmRow { row_id: r.id.clone() }))
                .collect()
        } else {
            self.synthesize_kvm_rows(&kvm, &peer, &perms, &platform)
        };

        // Thumbnail byte budget across armed offer + clipboard history + transfers.
        let mut thumb_budget = MAX_THUMBNAIL_TOTAL_BUDGET;

        // Sharing rows (sync toggle + armed remote file offer).
        let mut sharing = Vec::new();
        if !clip.sharing_rows.is_empty() {
            for r in &clip.sharing_rows {
                sharing.push(self.project_collab_row(
                    "sharing",
                    r,
                    PeerEntryRef::SharingRow { row_id: r.id.clone() },
                ));
            }
        } else {
            let sync_id = self.handles.intern_peer_entry(
                "sharing:sync",
                PeerEntryRef::SharingRow {
                    row_id: "sync".to_owned(),
                },
            );
            sharing.push(WirePeerEntry {
                id: sync_id,
                title: "剪贴板与文件同步".to_owned(),
                detail: "文字、图片、文件和文件夹共用此开关".to_owned(),
                host: -1,
                link: String::new(),
                actions: vec!["sync".to_owned()],
                permission_label: None,
                enabled: Some(clip.enabled),
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            });
        }
        let has_paste_row = sharing
            .iter()
            .any(|e| e.actions.iter().any(|a| a == "paste"));
        if !has_paste_row {
            if let Some(offer) = &clip.armed_offer {
                let id = self.handles.intern_peer_entry(
                    &format!("armed:{}", offer.id),
                    PeerEntryRef::ArmedOffer {
                        offer_id: offer.id.clone(),
                    },
                );
                let remote_host = peer
                    .active
                    .first()
                    .map(|p| normalize_peer_host_index(p.host_index, &p.platform))
                    .unwrap_or(-1);
                let thumb = take_budgeted_thumbnail(offer.thumbnail_jpeg_b64.as_deref(), &mut thumb_budget);
                sharing.push(WirePeerEntry {
                    id,
                    title: truncate_chars(&offer.title, 96),
                    detail: if offer.detail.is_empty() {
                        "待粘贴".to_owned()
                    } else {
                        truncate_chars(&offer.detail, 150)
                    },
                    host: remote_host,
                    link: String::new(),
                    actions: vec!["discard".to_owned(), "paste".to_owned()],
                    permission_label: None,
                    enabled: None,
                    progress: None,
                    device: None,
                    kind: offer.kind.clone(),
                    stamp: offer.timestamp_ms / 1000,
                    thumbnail: thumb,
                });
            }
        }

        // Default paste directory rows.
        let directory = if !clip.directory_rows.is_empty() {
            clip.directory_rows
                .iter()
                .map(|r| {
                    self.project_collab_row(
                        "dir",
                        r,
                        PeerEntryRef::DirectoryRow { row_id: r.id.clone() },
                    )
                })
                .collect()
        } else {
            let dir_id = self.handles.intern_peer_entry(
                "dir:default",
                PeerEntryRef::DirectoryRow {
                    row_id: "directory".to_owned(),
                },
            );
            let dir_path = if !clip.default_paste_directory.is_empty() {
                clip.default_paste_directory.clone()
            } else if !xfer.default_paste_directory.is_empty() {
                xfer.default_paste_directory.clone()
            } else {
                "Downloads/MiDisplay".to_owned()
            };
            vec![WirePeerEntry {
                id: dir_id,
                title: "默认接收目录".to_owned(),
                detail: truncate_chars(&dir_path, 150),
                host: -1,
                link: String::new(),
                actions: vec!["open".to_owned(), "choose".to_owned()],
                permission_label: None,
                enabled: None,
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            }]
        };

        // Clipboard history (capped at 10).
        let local_host_idx = if platform.eq_ignore_ascii_case("windows")
            || peer.local_platform.eq_ignore_ascii_case("windows")
        {
            0
        } else {
            1
        };
        let remote_host_idx = peer
            .active
            .first()
            .map(|p| normalize_peer_host_index(p.host_index, &p.platform))
            .unwrap_or(1 - local_host_idx);

        let mut clipboard_rows = Vec::new();
        for item in clip.history.iter().take(MAX_CLIPBOARD_HISTORY_ITEMS) {
            let id = self.handles.intern_peer_entry(
                &format!("clip:{}", item.id),
                PeerEntryRef::ClipboardItem {
                    entry_id: item.id.clone(),
                },
            );
            let host = if item.source_host == "local"
                || (!peer.local_host_id.is_empty() && item.source_host == peer.local_host_id)
            {
                local_host_idx
            } else if item.source_host.is_empty() {
                -1
            } else {
                remote_host_idx
            };
            let thumb = take_budgeted_thumbnail(item.thumbnail_jpeg_b64.as_deref(), &mut thumb_budget);
            clipboard_rows.push(WirePeerEntry {
                id,
                title: truncate_chars(&item.title, 96),
                detail: truncate_chars(&item.detail, 150),
                host,
                link: String::new(),
                actions: item.actions.clone(),
                permission_label: None,
                enabled: None,
                progress: None,
                device: None,
                kind: item.kind.clone(),
                stamp: item.timestamp_ms / 1000,
                thumbnail: thumb,
            });
        }

        // Transfers: active + finished (capped at 40).
        let mut transfers = Vec::new();
        for t in xfer.active.iter().chain(xfer.finished.iter()).take(40) {
            transfers.push(self.project_transfer_item(
                t,
                local_host_idx,
                remote_host_idx,
                &mut thumb_budget,
            ));
        }

        let status = if let Some(reason) = &self.offline_reason {
            format!("后台服务未连接（{reason}）")
        } else {
            truncate_chars(&peer.status, 128)
        };

        WirePeers {
            active,
            nearby,
            trusted,
            relay,
            keyboard,
            sharing,
            pending,
            clipboard: clipboard_rows,
            transfers,
            directory,
            scanning: peer.scanning,
            status,
            mouse_speed: kvm.mouse_speed_percent.map(|v| v.clamp(25, 200)),
            source_mouse_speed: kvm.source_mouse_speed_percent.map(|v| v.clamp(25, 200)),
        }
    }

    fn project_peer_device(
        &mut self,
        token: &str,
        d: &PeerDeviceSnapshot,
        meta: PeerEntryRef,
    ) -> WirePeerEntry {
        let id = self.handles.intern_peer_entry(token, meta);
        let dev_handle = d
            .device_id
            .as_deref()
            .filter(|s| !s.is_empty())
            .or((!d.id.is_empty()).then_some(d.id.as_str()))
            .map(|did| self.handles.intern_peer_device(did));
        let link = if d.connected && d.link.is_empty() {
            "unknown".to_owned()
        } else {
            d.link.clone()
        };
        WirePeerEntry {
            id,
            title: truncate_chars(&d.name, 96),
            detail: truncate_chars(&d.detail, 150),
            host: normalize_peer_host_index(d.host_index, &d.platform),
            link,
            actions: d.actions.clone(),
            permission_label: d.permission_label.clone(),
            enabled: None,
            progress: None,
            device: dev_handle,
            kind: String::new(),
            stamp: 0,
            thumbnail: None,
        }
    }

    fn project_collab_row(
        &mut self,
        scope: &str,
        r: &CollaborationRowSnapshot,
        meta: PeerEntryRef,
    ) -> WirePeerEntry {
        let id = self.handles.intern_peer_entry(&format!("{scope}:{}", r.id), meta);
        WirePeerEntry {
            id,
            title: truncate_chars(&r.title, 96),
            detail: truncate_chars(&r.detail, 150),
            host: -1,
            link: String::new(),
            actions: r.actions.clone(),
            permission_label: r.permission_label.clone(),
            enabled: r.enabled,
            progress: None,
            device: None,
            kind: String::new(),
            stamp: 0,
            thumbnail: None,
        }
    }

    fn synthesize_kvm_rows(
        &mut self,
        kvm: &KvmSnapshot,
        peer: &PeerSnapshot,
        perms: &PermissionsSnapshot,
        platform: &str,
    ) -> Vec<WirePeerEntry> {
        let is_win = platform.eq_ignore_ascii_case("windows");
        let cross_id = self.handles.intern_peer_entry(
            "kvm:cross",
            PeerEntryRef::KvmRow {
                row_id: "cross".to_owned(),
            },
        );
        let cursor_id = self.handles.intern_peer_entry(
            "kvm:cursor",
            PeerEntryRef::KvmRow {
                row_id: "cursor".to_owned(),
            },
        );
        let shortcut_id = self.handles.intern_peer_entry(
            "kvm:shortcut",
            PeerEntryRef::KvmRow {
                row_id: "shortcut".to_owned(),
            },
        );
        let follow_id = self.handles.intern_peer_entry(
            "kvm:follow",
            PeerEntryRef::KvmRow {
                row_id: "follow".to_owned(),
            },
        );
        let perm_id = self.handles.intern_peer_entry(
            "kvm:permission",
            PeerEntryRef::KvmRow {
                row_id: "permission".to_owned(),
            },
        );

        let cross_detail = if !kvm.service_status.is_empty() {
            kvm.service_status.clone()
        } else if kvm.polling_hz > 0 {
            format!("鼠标采样率 · {} Hz", kvm.polling_hz)
        } else {
            "跨设备键鼠共享".to_owned()
        };
        let cursor_actions = if peer.connected {
            vec![
                if kvm.locked { "unlock" } else { "lock" }.to_owned(),
                "reclaim".to_owned(),
            ]
        } else {
            vec!["reclaim".to_owned()]
        };
        let perm_ok = kvm.permission_ok || perms.accessibility;
        let perm_actions = if perm_ok {
            vec!["check".to_owned()]
        } else {
            vec!["permission".to_owned(), "check".to_owned()]
        };

        vec![
            WirePeerEntry {
                id: cross_id,
                title: "跨屏会话".to_owned(),
                detail: cross_detail,
                host: -1,
                link: String::new(),
                actions: vec!["cross".to_owned()],
                permission_label: None,
                enabled: Some(kvm.enabled && !kvm.locked),
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            },
            WirePeerEntry {
                id: cursor_id,
                title: "指针控制".to_owned(),
                detail: if kvm.locked {
                    "已锁定在当前屏幕".to_owned()
                } else {
                    "在相邻屏幕间移动指针".to_owned()
                },
                host: -1,
                link: String::new(),
                actions: cursor_actions,
                permission_label: None,
                enabled: None,
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            },
            WirePeerEntry {
                id: shortcut_id,
                title: "跨屏快捷键".to_owned(),
                detail: if kvm.recording_hotkey {
                    "请按下快捷键 · Esc 取消".to_owned()
                } else if !kvm.toggle_hotkey.is_empty() {
                    kvm.toggle_hotkey.clone()
                } else if is_win {
                    "Ctrl+Alt+K".to_owned()
                } else {
                    "Ctrl+Cmd+K".to_owned()
                },
                host: -1,
                link: String::new(),
                actions: if kvm.recording_hotkey {
                    vec!["stopKey".to_owned()]
                } else {
                    vec!["resetKey".to_owned(), "record".to_owned()]
                },
                permission_label: None,
                enabled: None,
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            },
            WirePeerEntry {
                id: follow_id,
                title: "切源跟随焦点".to_owned(),
                detail: "切换显示器信号源时同步键鼠焦点".to_owned(),
                host: -1,
                link: String::new(),
                actions: vec!["follow".to_owned()],
                permission_label: None,
                enabled: Some(kvm.switch_focus_follow),
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            },
            WirePeerEntry {
                id: perm_id,
                title: if is_win {
                    "系统输入服务".to_owned()
                } else {
                    "设备控制和数据访问".to_owned()
                },
                detail: if perm_ok {
                    "已授权".to_owned()
                } else {
                    "需要授权以共享键鼠".to_owned()
                },
                host: -1,
                link: String::new(),
                actions: perm_actions,
                permission_label: kvm.permission_label.clone(),
                enabled: None,
                progress: None,
                device: None,
                kind: String::new(),
                stamp: 0,
                thumbnail: None,
            },
        ]
    }

    fn project_transfer_item(
        &mut self,
        t: &TransferItemSnapshot,
        local_host_idx: i32,
        remote_host_idx: i32,
        thumb_budget: &mut usize,
    ) -> WirePeerEntry {
        let id = self.handles.intern_peer_entry(
            &format!("xfer:{}", t.id),
            PeerEntryRef::TransferItem {
                transfer_id: t.id.clone(),
            },
        );
        let sending = t.direction.eq_ignore_ascii_case("send");
        let host = if sending { local_host_idx } else { remote_host_idx };
        let ongoing = matches!(t.state.as_str(), "pending" | "active" | "paused");
        let progress = if ongoing {
            t.progress_percent.map(|p| (p as i32).clamp(0, 100))
        } else {
            None
        };
        let detail = if !t.detail.is_empty() {
            truncate_chars(&t.detail, 150)
        } else {
            let dir = if sending { "发送" } else { "接收" };
            let state_label = match t.state.as_str() {
                "active" => "传输中",
                "paused" => "已暂停",
                "pending" => "准备中",
                "completed" => "已完成",
                "failed" => "失败",
                "cancelled" => "已取消",
                other => other,
            };
            format!("{dir} · {state_label}")
        };
        let thumb = take_budgeted_thumbnail(t.thumbnail_jpeg_b64.as_deref(), thumb_budget);
        WirePeerEntry {
            id,
            title: truncate_chars(&t.title, 96),
            detail,
            host,
            link: String::new(),
            actions: t.actions.clone(),
            permission_label: None,
            enabled: None,
            progress,
            device: None,
            kind: t.kind.clone(),
            stamp: t.timestamp_ms / 1000,
            thumbnail: thumb,
        }
    }

    fn project_audio(&mut self) -> Option<WireMixer> {
        let audio: AudioSnapshot = self.canonical.audio.clone()?;
        let mut hosts: [Option<WireAudioTrack>; 2] = [None, None];
        for h in &audio.hosts {
            if h.id.trim().is_empty() {
                continue;
            }
            let slot = h
                .host_index
                .map(|i| (i as usize).min(1))
                .unwrap_or_else(|| if h.icon.eq_ignore_ascii_case("win") { 0 } else { 1 });
            if hosts[slot].is_some() {
                continue;
            }
            let id = self.handles.intern_audio_track(
                &h.id,
                AudioTrackKind::Host,
                Some(slot as u8),
                h.route_bits.min(3),
                false,
            );
            hosts[slot] = Some(WireAudioTrack {
                id,
                name: truncate_chars(&h.name, 100),
                icon: if !h.icon.is_empty() {
                    h.icon.clone()
                } else if slot == 0 {
                    "win".to_owned()
                } else {
                    "mac".to_owned()
                },
                volume: h.volume.clamp(1, 100),
                muted: false,
                bits: h.route_bits.min(3),
                active: h.active,
                effective: Vec::new(),
                hint: h.hint.clone(),
                local: h.local,
            });
        }

        let mut outputs = Vec::new();
        for o in audio.outputs.iter().take(MAX_AUDIO_TRACKS) {
            if o.id.trim().is_empty() {
                continue;
            }
            let bits = compute_route_bits(o, &audio.hosts);
            let id = self
                .handles
                .intern_audio_track(&o.id, AudioTrackKind::Output, None, bits, o.muted);
            let active = o.active || audio.focused_output_id.as_deref() == Some(o.id.as_str());
            let effective = compute_effective_output_levels(o.volume.min(100), &hosts);
            outputs.push(WireAudioTrack {
                id,
                name: truncate_chars(&o.name, 100),
                icon: if o.icon.is_empty() {
                    "speaker".to_owned()
                } else {
                    o.icon.clone()
                },
                volume: o.volume.min(100),
                muted: o.muted,
                bits,
                active,
                effective,
                hint: o.hint.clone(),
                local: o.local,
            });
        }

        let mut inputs = Vec::new();
        for inp in audio.inputs.iter().take(MAX_AUDIO_TRACKS) {
            if inp.id.trim().is_empty() {
                continue;
            }
            let bits = compute_route_bits(inp, &audio.hosts);
            let id = self
                .handles
                .intern_audio_track(&inp.id, AudioTrackKind::Input, None, bits, inp.muted);
            inputs.push(WireAudioTrack {
                id,
                name: truncate_chars(&inp.name, 100),
                icon: if inp.icon.is_empty() {
                    "mic".to_owned()
                } else {
                    inp.icon.clone()
                },
                volume: inp.volume.min(100),
                muted: inp.muted,
                bits,
                active: inp.active,
                effective: Vec::new(),
                hint: inp.hint.clone(),
                local: inp.local,
            });
        }

        let master = WireAudioTrack {
            id: 0,
            name: if audio.master.name.is_empty() {
                "主音量".to_owned()
            } else {
                audio.master.name.clone()
            },
            icon: if audio.master.icon.is_empty() {
                "sound".to_owned()
            } else {
                audio.master.icon.clone()
            },
            volume: audio.master.volume.min(100),
            muted: audio.master.muted,
            bits: audio.master.route_bits.min(3),
            active: audio.master.active,
            effective: Vec::new(),
            hint: audio.master.hint.clone(),
            local: audio.master.local,
        };

        let sync = audio.sync.map(|s| WireAudioSync {
            backend: s.backend,
            mode: s.mode,
            codec: s.codec,
            secure: s.secure,
            clock_synced: s.clock_synced,
            clock_offset_us: s.clock_offset_us,
            sync_error_us: s.sync_error_us,
            calibration: s.calibration,
            hint: s.hint,
        });

        Some(WireMixer {
            hosts,
            outputs,
            inputs,
            dial: audio.router_view_mode.eq_ignore_ascii_case("dial"),
            visible: audio.show_in_panel,
            aec: audio.auto_speaker_aec,
            processing: audio.processing,
            keys: audio.capture_volume_keys,
            tap: audio.tap_active,
            bridge: audio.bridge_status,
            master,
            sync,
            mic_level: if audio.mic_level.is_finite() {
                audio.mic_level.clamp(0.0, 1.0)
            } else {
                0.0
            },
            mic_hint: audio.mic_hint,
        })
    }

    fn project_preferences(&mut self) -> WirePreferences {
        let p: PreferencesSnapshot = self.canonical.preferences.clone();
        let perms: PermissionsSnapshot = self.canonical.permissions.clone();
        let upd: UpdaterSnapshot = self.canonical.updater.clone();
        let diag: DiagnosticsSnapshot = self.canonical.diag.clone();
        let hk: HotkeysSnapshot = self.canonical.hotkeys.clone();
        let platform = self.canonical.platform.clone();

        let mut targets = Vec::new();
        if p.brightness_targets.is_empty() {
            let cursor_id = self.handles.intern_brightness_target("cursor");
            let selected_id = self.handles.intern_brightness_target("selected");
            targets.push(WireTarget {
                id: cursor_id,
                label: "跟随鼠标".to_owned(),
            });
            targets.push(WireTarget {
                id: selected_id,
                label: "跟随面板".to_owned(),
            });
        } else {
            for t in &p.brightness_targets {
                let id = self.handles.intern_brightness_target(&t.id);
                targets.push(WireTarget {
                    id,
                    label: t.label.clone(),
                });
            }
        }

        let selected_target_str = if !p.selected_brightness_target_id.is_empty() {
            p.selected_brightness_target_id.as_str()
        } else if !hk.brightness_key_target.is_empty() {
            hk.brightness_key_target.as_str()
        } else {
            "cursor"
        };
        let selected = self
            .handles
            .brightness_targets
            .lookup_handle(selected_target_str)
            .or_else(|| targets.first().map(|t| t.id))
            .unwrap_or(0);

        let brightness_up_key = if !p.brightness_up_key.is_empty() {
            p.brightness_up_key.clone()
        } else {
            hk.slots
                .iter()
                .find(|s| s.slot == "brightness_up")
                .map(|s| s.combo.clone())
                .unwrap_or_default()
        };
        let brightness_down_key = if !p.brightness_down_key.is_empty() {
            p.brightness_down_key.clone()
        } else {
            hk.slots
                .iter()
                .find(|s| s.slot == "brightness_down")
                .map(|s| s.combo.clone())
                .unwrap_or_default()
        };

        let network = format_network_permission(&perms, &platform);
        let (update, action) = format_updater(&upd);
        let version = if !upd.current_version.is_empty() {
            upd.current_version.clone()
        } else {
            self.canonical.daemon.version.clone()
        };

        let level = self
            .preview_level_override
            .as_ref()
            .or(p.hud_level.as_ref())
            .map(|l| WireLevel {
                label: l.label.clone(),
                value: l.value.min(100),
                volume: l.is_volume,
                muted: l.muted,
                detail: l.detail.clone(),
            });

        let banner = if let Some(reason) = &self.offline_reason {
            let detail = if reason.is_empty() {
                "正在自动重连 MiDisplay 引擎…".to_owned()
            } else {
                truncate_chars(&format!("正在自动重连 MiDisplay 引擎 · {reason}"), 128)
            };
            Some(WireBanner {
                kind: 2,
                title: "与后台服务引擎断开连接".to_owned(),
                detail,
                page: 10,
                screen: 0,
            })
        } else if let Some(override_opt) = &self.test_notice_override {
            override_opt.as_ref().map(|b| self.project_banner(b))
        } else {
            p.banner.as_ref().map(|b| self.project_banner(b))
        };

        let engine = if !diag.engine.abi_version.is_empty()
            || !diag.engine.audio_backend.is_empty()
            || !diag.engine.kvm_backend.is_empty()
        {
            Some(WireEngineDiagnostics {
                abi_version: diag.engine.abi_version,
                audio_backend: diag.engine.audio_backend,
                kvm_backend: diag.engine.kvm_backend,
                transfer_backend: diag.engine.transfer_backend,
                transfer_protocol: diag.engine.transfer_protocol,
                kvm_polling_hz: diag.engine.kvm_polling_hz,
                peer_rtt_us: diag.engine.peer_rtt_us,
            })
        } else {
            None
        };

        let input_service = perms.input_service.map(|s| WireInputService {
            detail: s.detail,
            action: s.action,
        });

        WirePreferences {
            login: p.launch_at_login || perms.launch_at_login,
            dock: p.show_dock_icon,
            brightness: p.capture_brightness_keys || hk.capture_brightness_keys,
            debug: p.debug_logging || diag.debug_logging,
            hud: p.show_hud,
            files: p.notify_files,
            devices: p.notify_devices,
            approval: p.launch_at_login_requires_approval || perms.launch_at_login_requires_approval,
            login_error: p.login_error,
            access: perms.accessibility,
            input_service,
            bluetooth: perms.bluetooth_authorized
                || perms.bluetooth.eq_ignore_ascii_case("authorized")
                || perms.bluetooth.eq_ignore_ascii_case("allowed"),
            network,
            tap: perms.media_key_tap_active
                || self.canonical.audio.as_ref().is_some_and(|a| a.tap_active),
            version,
            update,
            action,
            size: upd.size_text,
            feedback: upd.feedback,
            targets,
            selected,
            brightness_up_key,
            brightness_down_key,
            level,
            banner,
            engine,
        }
    }

    fn project_banner(&self, b: &NoticeBannerSnapshot) -> WireBanner {
        let screen = b
            .display_id
            .as_deref()
            .and_then(|did| self.handles.lookup_display_handle(did))
            .unwrap_or(0);
        WireBanner {
            kind: b.kind as usize,
            title: truncate_chars(&b.title, 96),
            detail: truncate_chars(&b.detail, 128),
            page: (b.page as usize).min(11),
            screen,
        }
    }
}

// ============================================================================
// Pure Formatting & Normalization Helpers
// ============================================================================

fn find_audio_track_mut<'a>(
    audio: &'a mut AudioSnapshot,
    target_id: &str,
) -> Option<&'a mut AudioTrackSnapshot> {
    if audio.master.id == target_id {
        return Some(&mut audio.master);
    }
    audio
        .hosts
        .iter_mut()
        .chain(audio.outputs.iter_mut())
        .chain(audio.inputs.iter_mut())
        .find(|t| t.id == target_id)
}

fn strip_audio_host_prefixes(id: &str) -> &str {
    let s = id.strip_prefix("audio:").unwrap_or(id);
    s.strip_prefix("host:").unwrap_or(s)
}

fn compute_route_bits(track: &AudioTrackSnapshot, hosts: &[AudioTrackSnapshot]) -> u32 {
    if track.route_bits != 0 {
        return track.route_bits.min(3);
    }
    if !track.routed_host_ids.is_empty() {
        let mut bits = 0u32;
        for hid in &track.routed_host_ids {
            let norm = strip_audio_host_prefixes(hid);
            if let Some(host) = hosts
                .iter()
                .find(|h| strip_audio_host_prefixes(&h.id).eq_ignore_ascii_case(norm))
            {
                let slot = host.host_index.map(|i| (i as u32).min(1)).unwrap_or(0);
                bits |= 1u32 << slot;
            }
        }
        return bits.min(3);
    }
    let mut bits = 0u32;
    for &idx in &track.effective_host_indices {
        if idx <= 1 {
            bits |= 1u32 << idx;
        }
    }
    bits.min(3)
}

fn compute_effective_output_levels(
    output_vol: u32,
    hosts: &[Option<WireAudioTrack>; 2],
) -> Vec<u32> {
    hosts
        .iter()
        .map(|h| {
            h.as_ref()
                .map_or(0, |host| ((host.volume * output_vol + 50) / 100).min(100))
        })
        .collect()
}

fn display_effective_name(d: &DisplaySnapshot) -> String {
    let raw = d
        .alias
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .unwrap_or(d.name.as_str());
    sanitize_non_empty(raw, "显示器", 1024)
}

fn format_channel_label(d: &DisplaySnapshot) -> String {
    match d.channel.trim().to_ascii_lowercase().as_str() {
        "builtin" | "displayservices" => "内置亮度".to_owned(),
        "ble" | "adb" | "ble+adb" | "smart" => "智能背光".to_owned(),
        "ddc" | "ddc/ci" => "DDC/CI".to_owned(),
        "gamma" => "软件亮度 · Gamma".to_owned(),
        "alpha" | "alpha_overlay" => "软件亮度 · 遮罩".to_owned(),
        "" => {
            if d.is_builtin {
                "内置亮度".to_owned()
            } else if d.is_smart {
                "智能背光".to_owned()
            } else if d.is_ddc {
                "DDC/CI".to_owned()
            } else {
                "不可用".to_owned()
            }
        }
        _ => d.channel.clone(),
    }
}

fn normalize_rotation(deg: u16) -> u16 {
    ((((deg as u32 % 360) + 45) / 90) % 4 * 90) as u16
}

fn parse_host_slot(host: &str) -> i32 {
    match host.trim().to_ascii_lowercase().as_str() {
        "win" | "windows" | "0" => 0,
        "mac" | "macos" | "1" => 1,
        _ => -1,
    }
}

fn normalize_peer_host_index(host_index: i32, platform: &str) -> i32 {
    if (0..=1).contains(&host_index) {
        return host_index;
    }
    match platform.trim().to_ascii_lowercase().as_str() {
        "windows" | "win" => 0,
        "macos" | "mac" => 1,
        _ => -1,
    }
}

fn encode_display_port_code(d: &DisplaySnapshot, p: &DisplayPortSnapshot) -> u32 {
    if d.is_ddc && !d.is_smart && p.opcode != 0 && p.code <= 0xFFFF {
        ((p.opcode as u32) << 16) | p.code
    } else {
        p.code
    }
}

fn project_display_ports(d: &DisplaySnapshot) -> (Vec<WirePort>, u32) {
    let mut ports = Vec::new();
    let mut active_encoded = 0u32;
    let raw_active = d.active_input_code.unwrap_or(0);

    for p in d.ports.iter().take(MAX_PORTS_PER_DISPLAY) {
        let code = encode_display_port_code(d, p);
        if code == 0 {
            continue;
        }
        if p.active || (raw_active != 0 && (raw_active == code || raw_active == p.code)) {
            active_encoded = code;
        }
        ports.push(WirePort {
            code,
            label: p.label.clone(),
            host: parse_host_slot(&p.host),
        });
    }

    if active_encoded == 0 && raw_active != 0 {
        active_encoded = raw_active;
    }
    (ports, active_encoded)
}

fn map_picture_mode(mode: Option<&str>) -> i32 {
    match mode.map(|s| s.trim().to_ascii_lowercase()).as_deref() {
        Some("standard") => 0,
        Some("game") => 1,
        Some("movie") => 2,
        _ => -1,
    }
}

fn map_dimming_level(level: Option<&str>) -> i32 {
    match level.map(|s| s.trim().to_ascii_lowercase()).as_deref() {
        Some("off") => 0,
        Some("low") => 1,
        Some("medium") => 2,
        Some("high") => 3,
        _ => -1,
    }
}

fn format_inches_tenths(val: f64) -> String {
    if !val.is_finite() || !(5.0..=200.0).contains(&val) {
        return String::new();
    }
    let tenths = (val * 10.0 + 0.5).floor() as u64;
    format!("{}.{}", tenths / 10, tenths % 10)
}

fn apply_smart_tools(
    handles: &mut HandleRegistry,
    display_id: &str,
    s: &DisplaySmartToolsSnapshot,
    out: &mut WireTools,
) {
    out.address = s.adb_address.clone();
    out.feedback = s.feedback.clone();
    out.device_id = s.ble_device_id.clone();
    out.ble = s.ble_enabled;
    out.paired = s.ble_paired || s.has_ble_token;
    out.adb = s.adb_enabled;
    out.scanning = s.adb_scanning;
    out.searching = s.ble_searching;
    out.busy = s.busy;
    out.available = s.adb_available;
    out.repair = s.ble_repair_available;
    out.addresses = intern_choices(handles, &format!("{display_id}/adb"), &s.discovered_addresses, false);
    out.devices = intern_choices(handles, &format!("{display_id}/ble"), &s.discovered_ble_devices, false);
}

fn apply_ddc_tools(
    handles: &mut HandleRegistry,
    display_id: &str,
    d: &DisplayDdcToolsSnapshot,
    out: &mut WireTools,
) {
    out.backend = if !d.backend_label.is_empty() {
        d.backend_label.clone()
    } else {
        match d.backend.trim().to_ascii_lowercase().as_str() {
            "gamma" => "软件亮度 · Gamma".to_owned(),
            "alpha" => "软件亮度 · 遮罩".to_owned(),
            _ => "DDC/CI".to_owned(),
        }
    };
    out.capabilities = d.capabilities.clone();
    out.inches = d
        .manual_diagonal_inches
        .map(format_inches_tenths)
        .unwrap_or_default();
    out.gamma = d.gamma_forced || d.backend.eq_ignore_ascii_case("gamma");
    out.alpha = d.alpha_forced || d.backend.eq_ignore_ascii_case("alpha");
    out.peer = d.peer_pull_available;
    if out.feedback.is_empty() {
        out.feedback = d.feedback.clone();
    }
    out.ports = intern_choices(handles, &format!("{display_id}/ddc_port"), &d.custom_ports, true);
    out.candidates = intern_choices(handles, &format!("{display_id}/ddc_cand"), &d.learn_candidates, false);
}

fn intern_choices(
    handles: &mut HandleRegistry,
    scope: &str,
    choices: &[DisplayChoiceSnapshot],
    mark_local_anchor: bool,
) -> Vec<WireChoice> {
    choices
        .iter()
        .take(64)
        .filter(|c| !c.id.is_empty())
        .map(|c| {
            let id = handles.intern_display_choice(scope, c);
            let label = if mark_local_anchor && c.anchored_local && !c.label.ends_with(" · 本机") {
                format!("{} · 本机", c.label)
            } else {
                c.label.clone()
            };
            WireChoice { id, label }
        })
        .collect()
}

fn format_network_permission(perms: &PermissionsSnapshot, platform: &str) -> String {
    let is_win = platform.eq_ignore_ascii_case("windows");
    match perms.local_network.trim().to_ascii_lowercase().as_str() {
        "granted" | "authorized" | "allowed" => {
            if is_win { "已放行" } else { "已授权" }.to_owned()
        }
        "checking" => "检测中".to_owned(),
        "denied" | "not_determined" => {
            if is_win { "需要放行" } else { "需要授权" }.to_owned()
        }
        "" => {
            if is_win {
                if perms.firewall_allowed { "已放行" } else { "需要放行" }.to_owned()
            } else {
                "检测中".to_owned()
            }
        }
        _ => perms.local_network.clone(),
    }
}

fn format_updater(u: &UpdaterSnapshot) -> (String, String) {
    let ver = u.available_version.as_deref().unwrap_or(&u.current_version);
    let summary = if !u.summary.is_empty() {
        u.summary.clone()
    } else {
        match u.state.trim().to_ascii_lowercase().as_str() {
            "checking" => "正在检查更新".to_owned(),
            "up_to_date" => {
                if ver.is_empty() {
                    "已是最新版本".to_owned()
                } else {
                    format!("已是最新版本 · {ver}")
                }
            }
            "available" | "ready" => format!("可用版本 · {ver}"),
            "downloading" => {
                let pct = u.progress_percent.unwrap_or(0).min(100);
                format!("正在下载 {ver} · {pct}%")
            }
            "verifying" => format!("正在校验 {ver}"),
            "installing" => format!("正在安装 {ver}"),
            "error" => {
                if u.feedback.is_empty() {
                    "检查更新失败".to_owned()
                } else {
                    u.feedback.clone()
                }
            }
            _ => "检查是否有新版本".to_owned(),
        }
    };

    let action = if !u.action_label.is_empty() {
        u.action_label.clone()
    } else {
        match u.state.trim().to_ascii_lowercase().as_str() {
            "available" | "ready" => "install".to_owned(),
            "downloading" => "cancel".to_owned(),
            "checking" | "verifying" | "installing" => String::new(),
            _ => "check".to_owned(),
        }
    };

    (summary, action)
}

fn take_budgeted_thumbnail(raw: Option<&str>, budget: &mut usize) -> Option<String> {
    let b64 = raw?.trim();
    if b64.is_empty() || b64.len() > MAX_THUMBNAIL_B64_LEN || b64.len() > *budget {
        return None;
    }
    *budget -= b64.len();
    Some(b64.to_owned())
}

fn truncate_chars(s: &str, max_chars: usize) -> String {
    s.chars().take(max_chars).collect()
}

fn truncate_utf8_bytes(s: &str, max_bytes: usize) -> String {
    if s.len() <= max_bytes {
        return s.to_owned();
    }
    let mut end = max_bytes;
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    s[..end].to_owned()
}

fn sanitize_non_empty(raw: &str, fallback: &str, max_bytes: usize) -> String {
    let cleaned: String = raw
        .chars()
        .filter(|c| !c.is_control() && !matches!(c, '\u{2028}' | '\u{2029}'))
        .collect();
    let trimmed = cleaned.trim();
    if trimmed.is_empty() {
        fallback.to_owned()
    } else {
        truncate_utf8_bytes(trimmed, max_bytes)
    }
}

// ============================================================================
// Wire Serialization DTOs matching `ui-gpui/src/live.rs` Schema 1:1
// ============================================================================

#[derive(Serialize)]
struct WireSnapshot {
    version: u32,
    session: u32,
    generation: u32,
    displays: Vec<WireScreen>,
    overflow: bool,
    ack: u64,
    result: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    collaboration: Option<WirePeers>,
    #[serde(skip_serializing_if = "Option::is_none")]
    audio: Option<WireMixer>,
    #[serde(skip_serializing_if = "Option::is_none")]
    layout: Option<WireLayout>,
    #[serde(skip_serializing_if = "Option::is_none")]
    hardware: Option<WireHardware>,
    #[serde(skip_serializing_if = "Option::is_none")]
    preferences: Option<WirePreferences>,
}

#[derive(Serialize)]
struct WirePort {
    code: u32,
    label: String,
    host: i32,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireMode {
    id: u32,
    w: u32,
    h: u32,
    px_w: u32,
    px_h: u32,
    hidpi: bool,
    rates: Vec<u16>,
    active: bool,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireScreen {
    key: u32,
    name: String,
    builtin: bool,
    width: u32,
    height: u32,
    hz: u32,
    mm_w: u32,
    mm_h: u32,
    channel: String,
    light: i32,
    off: bool,
    can_off: bool,
    ports: Vec<WirePort>,
    input: u32,
    writable: bool,
    rotation: u16,
    can_rotate: bool,
    modes: Vec<WireMode>,
    detail: WireDetail,
}

#[derive(Serialize)]
struct WireDetail {
    kind: String,
    main: bool,
    smart: bool,
    tools: WireTools,
    ddc: bool,
    connected: bool,
    status: String,
    picture: i32,
    hdr: bool,
    dimming: i32,
    contrast: i32,
    probing: bool,
    sync: bool,
    multi: bool,
    swap: bool,
    rebuild: bool,
    phase: String,
}

#[derive(Serialize)]
struct WireChoice {
    id: u32,
    label: String,
}

#[derive(Default, Serialize)]
struct WireTools {
    address: String,
    feedback: String,
    backend: String,
    capabilities: String,
    inches: String,
    device_id: String,
    ble: bool,
    paired: bool,
    adb: bool,
    scanning: bool,
    searching: bool,
    busy: bool,
    available: bool,
    repair: bool,
    gamma: bool,
    alpha: bool,
    peer: bool,
    addresses: Vec<WireChoice>,
    devices: Vec<WireChoice>,
    ports: Vec<WireChoice>,
    candidates: Vec<WireChoice>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireHardware {
    panels: Vec<WireHardwarePanel>,
    busy: bool,
    cancel_id: u32,
    status: String,
    rebuild_supported: bool,
    rebuild_hint: String,
}

#[derive(Serialize)]
struct WireHardwarePanel {
    id: u32,
    name: String,
    input: u32,
    online: bool,
    ports: Vec<u32>,
    #[serde(rename = "rebuildPorts")]
    rebuild_ports: Vec<u32>,
}

#[derive(Serialize)]
struct WireTile {
    id: u32,
    name: String,
    host: usize,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}

#[derive(Serialize)]
struct WireLayout {
    tiles: Vec<WireTile>,
    warp: bool,
    recommended: bool,
    active: bool,
    initiator: bool,
    available: bool,
    undo: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    topology: Option<WireTopology>,
}

#[derive(Serialize)]
struct WireTopoHost {
    id: u32,
    name: String,
    local: bool,
    online: bool,
}

#[derive(Serialize)]
struct WireTopoPort {
    id: u32,
    label: String,
    kind: String,
    host: i32,
    confirmed: bool,
    active: bool,
    detected: bool,
    #[serde(rename = "canActivate")]
    can_activate: bool,
}

#[derive(Serialize)]
struct WireTopoMonitor {
    id: u32,
    name: String,
    pnp: String,
    week: u32,
    year: u32,
    #[serde(rename = "mmW")]
    mm_w: u32,
    #[serde(rename = "mmH")]
    mm_h: u32,
    #[serde(rename = "pxW")]
    px_w: u32,
    #[serde(rename = "pxH")]
    px_h: u32,
    portrait: bool,
    builtin: bool,
    merged: bool,
    #[serde(rename = "needsActiveChoice")]
    needs_active_choice: bool,
    #[serde(rename = "suspectGroup")]
    suspect_group: u32,
    #[serde(rename = "suspectHint")]
    suspect_hint: String,
    hz: u32,
    #[serde(rename = "displayKey")]
    display_key: u32,
    off: bool,
    offline: bool,
    #[serde(rename = "activeOnLocal")]
    active_on_local: bool,
    #[serde(rename = "connectedLocally")]
    connected_locally: bool,
    #[serde(rename = "hardwareSwitchKind")]
    hardware_switch_kind: String,
    #[serde(rename = "needsSmartPairing")]
    needs_smart_pairing: bool,
    #[serde(rename = "remoteLight")]
    remote_light: i32,
    #[serde(rename = "desktopUm", skip_serializing_if = "Option::is_none")]
    desktop_um: Option<[i32; 4]>,
    ports: Vec<WireTopoPort>,
}

#[derive(Serialize)]
struct WireTopology {
    monitors: Vec<WireTopoMonitor>,
    hosts: Vec<WireTopoHost>,
    #[serde(rename = "suspectCount")]
    suspect_count: u32,
    #[serde(rename = "undoMergeId")]
    undo_merge_id: u32,
}

#[derive(Serialize)]
struct WirePeerEntry {
    id: u32,
    title: String,
    detail: String,
    host: i32,
    link: String,
    actions: Vec<String>,
    #[serde(rename = "permissionLabel", skip_serializing_if = "Option::is_none")]
    permission_label: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    enabled: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    progress: Option<i32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    device: Option<u32>,
    kind: String,
    stamp: u64,
    #[serde(skip_serializing_if = "Option::is_none")]
    thumbnail: Option<String>,
}

#[derive(Serialize)]
struct WirePeers {
    active: Vec<WirePeerEntry>,
    nearby: Vec<WirePeerEntry>,
    trusted: Vec<WirePeerEntry>,
    relay: Vec<WirePeerEntry>,
    keyboard: Vec<WirePeerEntry>,
    sharing: Vec<WirePeerEntry>,
    pending: Vec<WirePeerEntry>,
    clipboard: Vec<WirePeerEntry>,
    transfers: Vec<WirePeerEntry>,
    directory: Vec<WirePeerEntry>,
    scanning: bool,
    status: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    mouse_speed: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    source_mouse_speed: Option<u32>,
}

#[derive(Serialize)]
struct WireAudioTrack {
    id: u32,
    name: String,
    icon: String,
    volume: u32,
    muted: bool,
    bits: u32,
    active: bool,
    effective: Vec<u32>,
    hint: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    local: Option<bool>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireAudioSync {
    backend: String,
    mode: String,
    codec: String,
    secure: bool,
    clock_synced: bool,
    clock_offset_us: i64,
    sync_error_us: i32,
    calibration: String,
    hint: String,
}

#[derive(Serialize)]
struct WireMixer {
    hosts: [Option<WireAudioTrack>; 2],
    outputs: Vec<WireAudioTrack>,
    inputs: Vec<WireAudioTrack>,
    dial: bool,
    visible: bool,
    aec: bool,
    processing: bool,
    keys: bool,
    tap: bool,
    bridge: String,
    master: WireAudioTrack,
    #[serde(skip_serializing_if = "Option::is_none")]
    sync: Option<WireAudioSync>,
    #[serde(rename = "micLevel")]
    mic_level: f32,
    #[serde(rename = "micHint")]
    mic_hint: String,
}

#[derive(Serialize)]
struct WireTarget {
    id: u32,
    label: String,
}

#[derive(Serialize)]
struct WireLevel {
    label: String,
    value: u32,
    volume: bool,
    muted: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    detail: Option<String>,
}

#[derive(Serialize)]
struct WireBanner {
    kind: usize,
    title: String,
    detail: String,
    page: usize,
    screen: u32,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireEngineDiagnostics {
    abi_version: String,
    audio_backend: String,
    kvm_backend: String,
    transfer_backend: String,
    transfer_protocol: String,
    kvm_polling_hz: u32,
    peer_rtt_us: i32,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WireInputService {
    detail: String,
    action: String,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct WirePreferences {
    login: bool,
    dock: bool,
    brightness: bool,
    debug: bool,
    hud: bool,
    files: bool,
    devices: bool,
    approval: bool,
    login_error: String,
    access: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    input_service: Option<WireInputService>,
    bluetooth: bool,
    network: String,
    tap: bool,
    version: String,
    update: String,
    action: String,
    size: String,
    feedback: String,
    targets: Vec<WireTarget>,
    selected: u32,
    brightness_up_key: String,
    brightness_down_key: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    level: Option<WireLevel>,
    #[serde(skip_serializing_if = "Option::is_none")]
    banner: Option<WireBanner>,
    #[serde(skip_serializing_if = "Option::is_none")]
    engine: Option<WireEngineDiagnostics>,
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_control::snapshot::{
        DisplayModeSnapshot, EngineDiagnosticsSnapshot, HardwarePanelSnapshot, LayoutTileSnapshot,
        TopologyHostSnapshot, TopologyMonitorSnapshot, TopologyPortSnapshot,
    };

    fn sample_canonical() -> CanonicalStateSnapshot {
        CanonicalStateSnapshot {
            host_id: "host:A1B2C3D4".into(),
            platform: "macos".into(),
            seq: 10,
            structural_rev: 1,
            displays: vec![
                DisplaySnapshot {
                    id: "disp:uuid:MAIN-1".into(),
                    smart_id: Some("smart:550e8400-e29b-41d4-a716-446655440000".into()),
                    name: "Mi Display 27".into(),
                    alias: Some("主屏".into()),
                    kind: "smart".into(),
                    is_physical: true,
                    is_main: true,
                    is_smart: true,
                    is_online: true,
                    is_connected: true,
                    can_turn_off: true,
                    width: 3840,
                    height: 2160,
                    refresh_rate_hz: 144,
                    mm_w: 597,
                    mm_h: 336,
                    channel: "ble+adb".into(),
                    brightness: Some(72),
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
                },
                DisplaySnapshot {
                    id: "disp:edid:SIDE-2".into(),
                    name: "Dell U2723QE".into(),
                    kind: "external".into(),
                    is_physical: true,
                    is_ddc: true,
                    is_online: true,
                    width: 3840,
                    height: 2160,
                    refresh_rate_hz: 60,
                    mm_w: 597,
                    mm_h: 336,
                    channel: "ddc".into(),
                    brightness: Some(60),
                    contrast: Some(55),
                    active_input_code: Some(15),
                    supports_input_switch: true,
                    ports: vec![DisplayPortSnapshot {
                        code: 15,
                        opcode: 0x60,
                        label: "DP".into(),
                        host: "mac".into(),
                        active: true,
                        detected: true,
                    }],
                    ddc: Some(DisplayDdcToolsSnapshot {
                        backend: "auto".into(),
                        backend_label: "DDC/CI".into(),
                        manual_diagonal_inches: Some(27.0),
                        custom_ports: vec![DisplayChoiceSnapshot {
                            id: "0x60:15".into(),
                            label: "DP".into(),
                            opcode: Some(0x60),
                            code: Some(15),
                            anchored_local: true,
                        }],
                        ..Default::default()
                    }),
                    ..Default::default()
                },
            ],
            hardware: Some(HardwareHandoffSnapshot {
                panels: vec![HardwarePanelSnapshot {
                    id: "smart:550e8400-e29b-41d4-a716-446655440000".into(),
                    name: "Mi Display 27".into(),
                    input_code: 29,
                    online: true,
                    ports: vec![23, 29, 30],
                    rebuild_ports: vec![29],
                }],
                rebuild_supported: true,
                ..Default::default()
            }),
            layout: Some(LayoutSnapshot {
                tiles: vec![LayoutTileSnapshot {
                    id: "disp:uuid:MAIN-1".into(),
                    name: "主屏".into(),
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
                    display_id: Some("disp:uuid:MAIN-1".into()),
                    name: "主屏".into(),
                    merged: true,
                    active_on_local: true,
                    connected_locally: true,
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
            transfer: TransferSnapshot {
                active: vec![TransferItemSnapshot {
                    id: "xfer:1".into(),
                    title: "clip.mp4".into(),
                    kind: "video".into(),
                    direction: "receive".into(),
                    state: "active".into(),
                    progress_percent: Some(25),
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
                    name: "AirPods Pro".into(),
                    icon: "ear".into(),
                    volume: 70,
                    route_bits: 2,
                    active: true,
                    local: Some(true),
                    ..Default::default()
                }],
                inputs: vec![AudioTrackSnapshot {
                    id: "audio:mic:1".into(),
                    name: "Mac Mic".into(),
                    icon: "mic".into(),
                    volume: 80,
                    route_bits: 1,
                    active: true,
                    ..Default::default()
                }],
                router_view_mode: "matrix".into(),
                show_in_panel: true,
                auto_speaker_aec: true,
                mic_level: 0.4,
                ..Default::default()
            }),
            preferences: PreferencesSnapshot {
                theme: "soft".into(),
                appearance: "dark".into(),
                emboss_depth: 64,
                show_hud: true,
                notify_files: true,
                notify_devices: true,
                ..Default::default()
            },
            permissions: PermissionsSnapshot {
                accessibility: true,
                bluetooth: "authorized".into(),
                bluetooth_authorized: true,
                local_network: "granted".into(),
                ..Default::default()
            },
            updater: UpdaterSnapshot {
                current_version: "1.2.0".into(),
                state: "available".into(),
                available_version: Some("1.3.0".into()),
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
                    peer_rtt_us: 420,
                },
                ..Default::default()
            },
            ..Default::default()
        }
    }

    #[test]
    fn full_16_domain_projection_produces_valid_live_snapshot_and_chinese_labels() {
        let mut proj = IpcProjector::new(77);
        assert!(proj.apply_full_snapshot(sample_canonical(), false));
        assert_eq!(proj.generation(), 1);
        let snap = proj.project(0, "").expect("projected live::Snapshot must be valid");
        assert!(snap.is_valid());
        assert_eq!(snap.session_id(), 77);
        assert_eq!(snap.generation_id(), 1);
        // Verify AirPods output icon was automatically refined by live::audio::output_icon
        // AND effective output levels are [win_vol, mac_vol] = [0, 70], never raw host indices!
        let out0 = &snap.audio.as_ref().unwrap().outputs[0];
        assert_eq!(out0.icon, "earbuds");
        assert_eq!(out0.effective, vec![0, 70]);
    }

    #[test]
    fn compute_route_bits_normalizes_host_prefixes_and_effective_indices() {
        let hosts = vec![
            AudioTrackSnapshot {
                id: "audio:host:A1B2C3D4".into(),
                host_index: Some(0),
                ..Default::default()
            },
            AudioTrackSnapshot {
                id: "host:E5F60718".into(),
                host_index: Some(1),
                ..Default::default()
            },
        ];
        let track_prefixed = AudioTrackSnapshot {
            id: "audio:spk:1".into(),
            routed_host_ids: vec!["host:A1B2C3D4".into(), "E5F60718".into()],
            ..Default::default()
        };
        assert_eq!(compute_route_bits(&track_prefixed, &hosts), 3);

        let track_indices = AudioTrackSnapshot {
            id: "audio:spk:2".into(),
            effective_host_indices: vec![1],
            ..Default::default()
        };
        assert_eq!(compute_route_bits(&track_indices, &hosts), 2);
    }

    #[test]
    fn generation_invariance_holds_across_non_structural_events_and_bumps_only_on_structural_or_reconnect() {
        let mut proj = IpcProjector::new(42);
        let base = sample_canonical();
        assert!(proj.apply_full_snapshot(base.clone(), false));
        assert_eq!(proj.generation(), 1);
        let snap1 = proj.project(0, "").unwrap();
        assert_eq!(snap1.generation_id(), 1);

        // Non-structural events: brightness, contrast, volume, mute, mic_level, transfer.progress, online
        for (seq, topic, kind, payload) in [
            (11, "display", "display.brightness_changed", json!({"display_id": "disp:uuid:MAIN-1", "brightness": 88})),
            (12, "display", "display.contrast_changed", json!({"display_id": "disp:edid:SIDE-2", "contrast": 77})),
            (13, "display", "display.online_changed", json!({"display_id": "disp:uuid:MAIN-1", "online": false})),
            (14, "audio", "audio.volume_changed", json!({"target_id": "audio:spk:1", "volume": 45})),
            (15, "audio", "audio.mute_changed", json!({"target_id": "audio:spk:1", "muted": true})),
            (16, "audio", "audio.mic_level", json!({"mic_level": 0.91})),
            (17, "transfer", "transfer.progress", json!({"transfer_id": "xfer:1", "progress_percent": 68})),
            (18, "ui", "ui.state_changed", json!({"open_windows": ["center"]})),
        ] {
            let env = EventEnvelope {
                seq,
                ts_utc_ms: 1000 + seq as i64,
                topic: topic.into(),
                kind: kind.into(),
                structural: false,
                payload,
            };
            assert_eq!(proj.apply_event(&env), EventApplyOutcome::PatchedInPlace);
            assert_eq!(proj.generation(), 1, "generation MUST NOT bump on {kind}");
            let s = proj.project(seq, "ok").unwrap();
            assert_eq!(s.generation_id(), 1);
            assert_eq!(s.session_id(), 42);
        }

        // Full snapshot pull with SAME structural_rev MUST NOT bump generation!
        let mut refreshed = base.clone();
        refreshed.displays[0].brightness = Some(95);
        assert!(!proj.apply_full_snapshot(refreshed, false));
        assert_eq!(proj.generation(), 1);

        // Structural event MUST request structural refresh & bump generation!
        let structural_ev = EventEnvelope {
            seq: 20,
            ts_utc_ms: 2000,
            topic: "display".into(),
            kind: "display.topology_changed".into(),
            structural: true,
            payload: json!({}),
        };
        assert_eq!(
            proj.apply_event(&structural_ev),
            EventApplyOutcome::NeedsSnapshotRefresh { structural: true }
        );
        let mut added = base.clone();
        added.structural_rev = 2;
        assert!(proj.apply_full_snapshot(added.clone(), true));
        assert_eq!(proj.generation(), 2);

        // Disconnect MUST preserve session AND generation while presenting offline banner!
        proj.mark_disconnected("pipe closed");
        assert!(proj.is_offline());
        assert_eq!(proj.session(), 42);
        assert_eq!(proj.generation(), 2);
        let offline_snap = proj.project(0, "").unwrap();
        assert_eq!(offline_snap.session_id(), 42);
        assert_eq!(offline_snap.generation_id(), 2);

        // Reconnect MUST keep SAME session (so live.rs accepts it!) and increment generation!
        proj.mark_reconnected(added);
        assert!(!proj.is_offline());
        assert_eq!(proj.session(), 42);
        assert_eq!(proj.generation(), 3);
        let reconnected = proj.project(0, "").unwrap();
        assert_eq!(reconnected.session_id(), 42);
        assert_eq!(reconnected.generation_id(), 3);
    }

    #[test]
    fn prefs_bitmask_roundtrip_matches_model_prefs_layout() {
        let mut proj = IpcProjector::new(9);
        proj.apply_full_snapshot(sample_canonical(), false);
        let bits = proj.encode_prefs_bits();
        // depth=64 | soft(1<<7)=128 | dark(1<<8)=256 | all 4 modules(0xF<<9)=7680
        assert_eq!(bits, 64 | (1 << 7) | (1 << 8) | (0xF << 9));
        let entries = IpcProjector::decode_prefs_to_config_entries(bits);
        assert_eq!(entries["ui.theme"], json!("soft"));
        assert_eq!(entries["ui.appearance"], json!("dark"));
        assert_eq!(entries["ui.emboss_depth"], json!(64));
        assert_eq!(entries["ui.panel.show_picture_controls"], json!(true));
        assert_eq!(entries["ui.panel.show_audio_mixer"], json!(true));
        assert_eq!(entries["ui.panel.show_display_power"], json!(true));
        assert_eq!(entries["ui.panel.show_topology_rebuild"], json!(true));
    }
}
