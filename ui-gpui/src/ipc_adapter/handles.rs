//! Stable monotonic `u32` handle interning tables for `ui-gpui/src/ipc_adapter/`.
//!
//! `live.rs` uses session-scoped non-zero `u32` handles (`1..TOPOLOGY_HANDLE_FLAG`),
//! whereas the canonical engine JSON-RPC 2.0 contract uses persistent stable string IDs
//! (`disp:...`, `smart:...`, `topo:...`, `port:...`, `host:...`, `audio:...`, `xfer:...`, `clip:...`).
//!
//! This module maintains deterministic bidirectional mappings that preserve handle stability
//! across snapshots and prevent spurious `generation` churn.

use midisplay_control::snapshot::{DisplayChoiceSnapshot, DisplayModeSnapshot};
use std::collections::HashMap;

/// Bit flag distinguishing a physical topology monitor handle from an OS display handle
/// on brightness (`light`) and rename (`profileName`) commands (`live.rs::TOPOLOGY_HANDLE_FLAG`).
pub const TOPOLOGY_HANDLE_FLAG: u32 = 0x8000_0000;

/// Maximum valid handle value strictly below `TOPOLOGY_HANDLE_FLAG`.
const MAX_HANDLE: u32 = TOPOLOGY_HANDLE_FLAG - 1;

/// Monotonic bidirectional string-ID <-> non-zero `u32` handle table (`1..TOPOLOGY_HANDLE_FLAG`).
#[derive(Debug, Default)]
pub struct HandleTable {
    next: u32,
    forward: HashMap<String, u32>,
    reverse: HashMap<u32, String>,
}

impl HandleTable {
    /// Returns the stable `u32` handle for `canonical_id`, interning a new monotonic
    /// non-zero value if not previously seen.
    pub fn intern(&mut self, canonical_id: &str) -> u32 {
        if let Some(&existing) = self.forward.get(canonical_id) {
            return existing;
        }
        if self.next == 0 || self.next > MAX_HANDLE {
            self.next = 1;
        }
        let mut candidate = self.next;
        while candidate == 0 || candidate >= TOPOLOGY_HANDLE_FLAG || self.reverse.contains_key(&candidate) {
            candidate = candidate.wrapping_add(1);
            if candidate == 0 || candidate >= TOPOLOGY_HANDLE_FLAG {
                candidate = 1;
            }
        }
        self.next = if candidate >= MAX_HANDLE { 1 } else { candidate + 1 };
        let key = canonical_id.to_owned();
        self.forward.insert(key.clone(), candidate);
        self.reverse.insert(candidate, key);
        candidate
    }

    pub fn lookup_id(&self, handle: u32) -> Option<&str> {
        self.reverse.get(&handle).map(String::as_str)
    }

    pub fn lookup_handle(&self, canonical_id: &str) -> Option<u32> {
        self.forward.get(canonical_id).copied()
    }
}

/// Stored metadata for an interned display tool choice (DDC port/candidate or ADB/BLE discovery item).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DisplayChoiceRef {
    pub id: String,
    pub label: String,
    pub opcode: Option<u8>,
    pub code: Option<u16>,
}

impl From<&DisplayChoiceSnapshot> for DisplayChoiceRef {
    fn from(c: &DisplayChoiceSnapshot) -> Self {
        Self {
            id: c.id.clone(),
            label: c.label.clone(),
            opcode: c.opcode,
            code: c.code,
        }
    }
}

/// Stored metadata for an interned topology port handle.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TopoPortRef {
    pub monitor_id: String,
    pub port_id: String,
    pub label: String,
}

/// Kind of audio track stored in the shared audio handle table.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AudioTrackKind {
    Host,
    Output,
    Input,
}

/// Stored metadata for an interned audio track handle (`Mixer::valid()` requires globally
/// unique non-zero IDs across `hosts`, `outputs`, and `inputs`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AudioTrackRef {
    pub id: String,
    pub kind: AudioTrackKind,
    pub host_index: Option<u8>,
    pub route_bits: u32,
    pub muted: bool,
}

/// Reverse resolution target for any collaboration row handle (`center::collaboration::Entry.id`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PeerEntryRef {
    ActivePeer { host_id: String },
    NearbyPeer { host_id: String, address: Option<String> },
    TrustedSlot { slot_id: String, host_id: String },
    PendingRequest { host_id: String },
    RelayDisplay { display_id: String },
    KvmRow { row_id: String },
    SharingRow { row_id: String },
    ArmedOffer { offer_id: String },
    ClipboardItem { entry_id: String },
    TransferItem { transfer_id: String },
    DirectoryRow { row_id: String },
}

/// Complete handle interning registry shared between `projector` and `commands`.
#[derive(Debug, Default)]
pub struct HandleRegistry {
    pub displays: HandleTable,
    pub display_modes: HashMap<(u32, u32), DisplayModeSnapshot>,
    display_mode_tables: HashMap<u32, HandleTable>,
    pub display_choices: HandleTable,
    pub display_choice_meta: HashMap<u32, DisplayChoiceRef>,

    pub hardware_panels: HandleTable,
    pub hardware_cancels: HandleTable,

    pub layout_tiles: HandleTable,

    pub topo_monitors: HandleTable,
    pub topo_ports: HandleTable,
    pub topo_port_meta: HashMap<u32, TopoPortRef>,
    pub topo_suspects: HandleTable,

    pub audio_tracks: HandleTable,
    pub audio_track_meta: HashMap<u32, AudioTrackRef>,

    pub peer_entries: HandleTable,
    pub peer_entry_meta: HashMap<u32, PeerEntryRef>,
    pub peer_devices: HandleTable,

    pub brightness_targets: HandleTable,
}

impl HandleRegistry {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn intern_display(&mut self, canonical_id: &str) -> u32 {
        self.displays.intern(canonical_id)
    }

    pub fn lookup_display(&self, handle: u32) -> Option<&str> {
        self.displays.lookup_id(handle)
    }

    pub fn lookup_display_handle(&self, canonical_id: &str) -> Option<u32> {
        self.displays.lookup_handle(canonical_id)
    }

    pub fn intern_display_mode(&mut self, display_key: u32, mode: &DisplayModeSnapshot) -> u32 {
        let mode_token = if !mode.id.is_empty() {
            mode.id.clone()
        } else {
            format!(
                "{}x{}:{}x{}:{}",
                mode.width, mode.height, mode.pixel_width, mode.pixel_height, mode.hidpi as u8
            )
        };
        let table = self.display_mode_tables.entry(display_key).or_default();
        let id = table.intern(&mode_token);
        self.display_modes.insert((display_key, id), mode.clone());
        id
    }

    pub fn lookup_display_mode(&self, display_key: u32, mode_id: u32) -> Option<&DisplayModeSnapshot> {
        self.display_modes.get(&(display_key, mode_id))
    }

    pub fn intern_display_choice(&mut self, scope: &str, choice: &DisplayChoiceSnapshot) -> u32 {
        let token = format!("{scope}:{}", choice.id);
        let id = self.display_choices.intern(&token);
        self.display_choice_meta.insert(id, DisplayChoiceRef::from(choice));
        id
    }

    pub fn lookup_display_choice(&self, id: u32) -> Option<&DisplayChoiceRef> {
        self.display_choice_meta.get(&id)
    }

    pub fn intern_hardware_panel(&mut self, panel_id: &str) -> u32 {
        self.hardware_panels.intern(panel_id)
    }

    pub fn lookup_hardware_panel(&self, id: u32) -> Option<&str> {
        self.hardware_panels.lookup_id(id)
    }

    pub fn intern_hardware_cancel(&mut self, cancel_id: &str) -> u32 {
        self.hardware_cancels.intern(cancel_id)
    }

    pub fn lookup_hardware_cancel(&self, id: u32) -> Option<&str> {
        self.hardware_cancels.lookup_id(id)
    }

    pub fn intern_layout_tile(&mut self, tile_id: &str) -> u32 {
        self.layout_tiles.intern(tile_id)
    }

    pub fn lookup_layout_tile(&self, id: u32) -> Option<&str> {
        self.layout_tiles.lookup_id(id)
    }

    pub fn intern_topo_monitor(&mut self, monitor_id: &str) -> u32 {
        self.topo_monitors.intern(monitor_id)
    }

    pub fn lookup_topo_monitor(&self, id: u32) -> Option<&str> {
        self.topo_monitors.lookup_id(id)
    }

    pub fn lookup_topo_monitor_handle(&self, monitor_id: &str) -> Option<u32> {
        self.topo_monitors.lookup_handle(monitor_id)
    }

    pub fn intern_topo_port(&mut self, monitor_id: &str, port_id: &str, label: &str) -> u32 {
        let token = format!("{monitor_id}\u{1f}{port_id}");
        let id = self.topo_ports.intern(&token);
        self.topo_port_meta.insert(
            id,
            TopoPortRef {
                monitor_id: monitor_id.to_owned(),
                port_id: port_id.to_owned(),
                label: label.to_owned(),
            },
        );
        id
    }

    pub fn lookup_topo_port(&self, id: u32) -> Option<&TopoPortRef> {
        self.topo_port_meta.get(&id)
    }

    pub fn intern_topo_suspect(&mut self, suspect_group_id: &str) -> u32 {
        self.topo_suspects.intern(suspect_group_id)
    }

    pub fn lookup_topo_suspect(&self, id: u32) -> Option<&str> {
        self.topo_suspects.lookup_id(id)
    }

    pub fn intern_audio_track(
        &mut self,
        canonical_id: &str,
        kind: AudioTrackKind,
        host_index: Option<u8>,
        route_bits: u32,
        muted: bool,
    ) -> u32 {
        let prefix = match kind {
            AudioTrackKind::Host => "h:",
            AudioTrackKind::Output => "o:",
            AudioTrackKind::Input => "i:",
        };
        let token = format!("{prefix}{canonical_id}");
        let id = self.audio_tracks.intern(&token);
        self.audio_track_meta.insert(
            id,
            AudioTrackRef {
                id: canonical_id.to_owned(),
                kind,
                host_index,
                route_bits,
                muted,
            },
        );
        id
    }

    pub fn lookup_audio_track(&self, id: u32) -> Option<&AudioTrackRef> {
        self.audio_track_meta.get(&id)
    }

    pub fn intern_peer_entry(&mut self, token: &str, meta: PeerEntryRef) -> u32 {
        let id = self.peer_entries.intern(token);
        self.peer_entry_meta.insert(id, meta);
        id
    }

    pub fn lookup_peer_entry(&self, id: u32) -> Option<&PeerEntryRef> {
        self.peer_entry_meta.get(&id)
    }

    pub fn intern_peer_device(&mut self, device_id: &str) -> u32 {
        self.peer_devices.intern(device_id)
    }

    pub fn intern_brightness_target(&mut self, target_id: &str) -> u32 {
        self.brightness_targets.intern(target_id)
    }

    pub fn lookup_brightness_target(&self, id: u32) -> Option<&str> {
        self.brightness_targets.lookup_id(id)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn handle_table_is_monotonic_stable_and_below_topology_flag() {
        let mut reg = HandleRegistry::new();
        let a = reg.intern_display("disp:uuid:AAA");
        let b = reg.intern_display("disp:uuid:BBB");
        assert_eq!(a, 1);
        assert_eq!(b, 2);
        assert_eq!(reg.intern_display("disp:uuid:AAA"), a);
        assert_eq!(reg.lookup_display(a), Some("disp:uuid:AAA"));
        assert_eq!(reg.lookup_display(b), Some("disp:uuid:BBB"));
        assert!(a < TOPOLOGY_HANDLE_FLAG && b < TOPOLOGY_HANDLE_FLAG);

        let mon = reg.intern_topo_monitor("topo:grp:1");
        assert!(mon >= 1 && mon < TOPOLOGY_HANDLE_FLAG);
        let flagged = mon | TOPOLOGY_HANDLE_FLAG;
        assert_eq!(flagged & !TOPOLOGY_HANDLE_FLAG, mon);
        assert_eq!(
            reg.lookup_topo_monitor(flagged & !TOPOLOGY_HANDLE_FLAG),
            Some("topo:grp:1")
        );
    }

    #[test]
    fn audio_handle_table_guarantees_global_uniqueness_across_track_kinds() {
        let mut reg = HandleRegistry::new();
        let h = reg.intern_audio_track("audio:shared", AudioTrackKind::Host, Some(1), 0, false);
        let o = reg.intern_audio_track("audio:shared", AudioTrackKind::Output, None, 2, false);
        let i = reg.intern_audio_track("audio:shared", AudioTrackKind::Input, None, 1, true);
        assert_ne!(h, o);
        assert_ne!(o, i);
        assert_ne!(h, i);
        assert_eq!(reg.lookup_audio_track(h).unwrap().kind, AudioTrackKind::Host);
        assert_eq!(reg.lookup_audio_track(o).unwrap().route_bits, 2);
        assert!(reg.lookup_audio_track(i).unwrap().muted);
    }
}
