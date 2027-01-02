use crate::layout::ui;
// Versioned display bridge. The session owns opaque handles, not rows in the UI.
use super::{
    kit::*,
    model::Action::{self, Device, Page},
    *,
};
use serde::{Deserialize, Serialize};
pub(crate) mod arrangement;
pub(crate) mod audio;
mod desk;
mod grid;
mod hardware;
pub(crate) use desk::SourcePicker;
mod management;
mod tools;
pub(crate) mod topology;
pub(crate) use management::options;
pub(crate) const LOCAL: usize = if cfg!(target_os = "windows") { 0 } else { 1 };
// On the brightness and rename bridges this distinguishes a physical topology
// monitor from an OS display. The two native handle tables can overlap.
const TOPOLOGY_HANDLE_FLAG: u32 = 0x8000_0000;
const SMART_PAIRING_SWITCH_HINT: &str = "需先配对智能显示器（BLE / 无线 ADB）以启用硬件切源";
const DDC_DISABLED_SWITCH_HINT: &str = "显示器未开启 DDC/CI，请在显示器 OSD 开启后重试";
use std::{
    cell::RefCell,
    collections::{HashMap, HashSet},
};

#[derive(Clone, Debug, Deserialize, PartialEq, Eq)]
struct Port {
    code: u32,
    label: String,
    host: i32,
}
#[derive(Debug, Clone, Deserialize, Serialize, PartialEq, Eq, Default)]
#[serde(rename_all = "camelCase")]
pub struct DisplayModeOption {
    pub id: u32,
    pub w: u32,
    pub h: u32,
    #[serde(default)]
    pub px_w: u32,
    #[serde(default)]
    pub px_h: u32,
    #[serde(default)]
    pub hidpi: bool,
    #[serde(default)]
    pub rates: Vec<u16>,
    #[serde(default)]
    pub active: bool,
}
#[derive(Clone, Debug, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
struct Screen {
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
    ports: Vec<Port>,
    input: u32,
    writable: bool,
    #[serde(default)]
    rotation: u16,
    #[serde(default)]
    can_rotate: bool,
    #[serde(default)]
    modes: Vec<DisplayModeOption>,
    #[serde(default)]
    detail: management::Detail,
}
#[derive(Debug, Deserialize, Default, PartialEq, Eq)]
pub struct Snapshot {
    version: u32,
    session: u32,
    generation: u32,
    displays: Vec<Screen>,
    overflow: bool,
    ack: u64,
    result: String,
    #[serde(default)]
    collaboration: Option<center::collaboration::Peers>,
    #[serde(default)]
    pub(crate) audio: Option<audio::Mixer>,
    #[serde(default)]
    layout: Option<arrangement::Layout>,
    #[serde(default)]
    hardware: Option<hardware::Hardware>,
    #[serde(default)]
    preferences: Option<center::preferences::Preferences>,
}
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Op {
    Arrange(arrangement::Drag),
    DeskHover(u32, bool),
    DeskOutputs(bool),
    Hardware,
    ProxyRebuild,
    HardwareCommit(u32, &'static str, u32),
    Select(u32),
    SelectTopo(u32),
    Options(u32, Option<u32>),
    Setting(u32, &'static str, u32),
    #[allow(dead_code)]
    Host(usize),
    Light(u32, u32),
    Power(u32, bool),
    Input(u32, u32),
    QuickInput(u32, u32),
    All,
    Refresh,
    Confirm,
    Cancel,
    Flush(PendingKey, u64),
    Timeout(PendingKey, u64),
    Sync,
}
// Host handles are local to their respective catalogues. Preserve mutual
// exclusion for physical screen operations, including input and power.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum PendingKey {
    Screen(u32),
    Command(u32, &'static str),
}
impl PendingKey {
    fn new(key: u32, op: &'static str) -> Self {
        if key != 0
            && !op.starts_with("layout.")
            && !op.starts_with("audio.")
            && !op.starts_with("hw.")
        {
            Self::Screen(key)
        } else {
            Self::Command(key, op)
        }
    }
}
#[derive(Debug, Clone, Copy, Serialize)]
struct Request {
    version: u32,
    session: u32,
    generation: u32,
    key: u32,
    request: u64,
    op: &'static str,
    value: u32,
}
impl Request {
    fn debounced(&self) -> bool {
        matches!(
            self.op,
            "light" | "contrast" | "audio.volume" | "layout.topo.light" | "peer.mouse_speed"
        )
    }
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum HardwareDialog {
    Input,
    Rebuild,
}

#[derive(Default)]
pub struct State {
    pub(crate) snapshot: Snapshot,
    motion: Option<arrangement::Motion>,
    pub(crate) draft: Option<arrangement::DraftLayout>,
    pub(crate) pending_commit: Option<Vec<arrangement::CommitMove>>,
    selected: u32,
    selected_topo: u32,
    desk_hover: Option<u32>,
    desk_outputs: bool,
    hardware_dialog: Option<HardwareDialog>,
    hardware_feedback: bool,
    remote: bool,
    hud: u32,
    seq: u64,
    pending: HashMap<PendingKey, Request>,
    queued: HashMap<PendingKey, u64>,
    confirm: Option<Op>,
    tools: Option<u32>,
    options: Option<(u32, Option<u32>)>,
    error: &'static str,
    timed_out_req: u64,
}
thread_local! {static LIVE:RefCell<Option<State>>=const { RefCell::new(None) };}
pub fn with<T>(f: impl FnOnce(&State) -> T) -> Option<T> {
    LIVE.with(|l| l.borrow().as_ref().map(f))
}
pub(crate) fn peers<T>(f: impl FnOnce(&center::collaboration::Peers) -> T) -> Option<T> {
    with(|s| s.snapshot.collaboration.as_ref().map(f)).flatten()
}
pub(crate) fn prefs<T>(f: impl FnOnce(&center::preferences::Preferences) -> T) -> Option<T> {
    with(|s| s.snapshot.preferences.as_ref().map(f)).flatten()
}
pub(crate) fn sync_preferences(m: &mut model::Model) {
    prefs(|p| {
        for (index, on) in [(6, p.files), (7, p.devices), (9, p.hud)] {
            m.flags = (m.flags & !(1 << index)) | ((on as u32) << index);
        }
    });
}
pub fn has_layout() -> bool {
    with(|s| s.snapshot.layout.is_some()).unwrap_or(false)
}
pub(crate) fn has_overlay() -> bool {
    with(|s| {
        s.options.is_some()
            || s.tools.is_some()
            || s.confirm.is_some()
            || s.desk_outputs
            || s.hardware_dialog.is_some()
    })
    .unwrap_or(false)
}
pub fn is_dragging_arrangement() -> bool {
    with(|s| s.motion.is_some()).unwrap_or(false)
}
pub fn can_calibrate() -> bool {
    with(|s| {
        !s.has_unsaved_draft()
            && s.snapshot
                .layout
                .as_ref()
                .is_some_and(|l| l.can_calibrate())
    })
    .unwrap_or(false)
}
pub fn enabled() -> bool {
    with(|_| ()).is_some()
}

impl Snapshot {
    // Catalogue-only entries remain available in display management.
    // The active input does not determine which cables are attached.
    fn attached_screens(&self, remote: bool) -> impl Iterator<Item = &Screen> {
        self.displays.iter().filter(move |s| s.attached(remote))
    }
    pub(crate) fn is_valid(&self) -> bool {
        self.valid()
    }
    #[cfg(test)]
    pub(crate) fn session_id(&self) -> u32 {
        self.session
    }
    #[cfg(test)]
    pub(crate) fn generation_id(&self) -> u32 {
        self.generation
    }
    #[cfg(test)]
    pub(crate) fn banner_title(&self) -> Option<&str> {
        self.preferences
            .as_ref()
            .and_then(|p| p.banner_title())
    }
    fn valid(&self) -> bool {
        let mut ids = HashSet::new();
        self.version == 1
            && self.generation != 0
            && self.session != 0
            && self.layout.as_ref().is_none_or(arrangement::Layout::valid)
            && self.audio.as_ref().is_none_or(audio::Mixer::valid)
            && self.displays.len() <= 16
            && self.displays.iter().all(|s| {
                s.key != 0
                    && ids.insert(s.key)
                    && s.name.len() <= 1024
                    && (-1..=100).contains(&s.light)
                    && s.ports.len() <= 32
                    && s.ports
                        .iter()
                        .all(|p| p.code != 0 && (-1..=1).contains(&p.host))
                    && matches!(s.rotation, 0 | 90 | 180 | 270)
                    && s.modes.len() <= 24
                    && s.modes
                        .iter()
                        .all(|m| m.id != 0 && m.w > 0 && m.h > 0 && m.rates.len() <= 16)
            })
    }
}
pub(crate) fn push_snapshot(s: Snapshot) -> bool {
    s.valid()
        && TX
            .get()
            .is_some_and(|tx| tx.try_send(Message::Snapshot(Box::new(s))).is_ok())
}

/// # Safety
/// data must be readable for len bytes during this call. No pointers are retained.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_live_snapshot(data: *const u8, len: usize) -> bool {
    crate::ffi_guard(false, || {
        if data.is_null() || len == 0 || len > 524288 {
            return false;
        }
        let Ok(s) =
            serde_json::from_slice::<Snapshot>(unsafe { std::slice::from_raw_parts(data, len) })
        else {
            return false;
        };
        push_snapshot(s)
    })
}
impl State {
    fn ack_error(result: &str) -> &'static str {
        match result {
            "ok" | "software" | "restore" | "switchUnavailable" => "",
            "refresh" => "已刷新",
            "copied" => "已复制脱敏兼容性报告",
            "blind" => "此屏仅支持写入，无法回读",
            "protected" => "请保留至少一块开启的屏幕",
            "mismatch" => "亮度与请求不同，已显示回读值",
            "layoutDenied" => "屏幕重叠或布局不可用，已保留原排列",
            "identifyPeerUnavailable" => "对端正在显示的屏幕未能联动，请检查连接和两端版本",
            "stale" => "设备状态已变化，请重试",
            "unconfirmed" => "设备未确认，请刷新核对",
            _ => "操作失败，请检查连接与权限",
        }
    }
    fn pending_for(&self, key: u32, op: &'static str) -> Option<&Request> {
        self.pending
            .get(&PendingKey::new(key, op))
            .filter(|r| r.op == op)
    }
    pub(crate) fn effective_mouse_speed(&self) -> u32 {
        self.pending_for(0, "peer.mouse_speed")
            .map(|r| r.value)
            .or_else(|| {
                self.snapshot
                    .collaboration
                    .as_ref()
                    .and_then(|p| p.mouse_speed)
            })
            .unwrap_or(100)
            .clamp(25, 200)
    }
    pub(crate) fn source_mouse_speed(&self) -> Option<u32> {
        self.snapshot
            .collaboration
            .as_ref()
            .and_then(|p| p.source_mouse_speed)
            .map(|v| v.clamp(25, 200))
    }
    fn timeout(&mut self, k: PendingKey, id: u64) {
        if self.pending.get(&k).is_some_and(|r| r.request == id) {
            self.pending.remove(&k);
            if k == PendingKey::new(0, "layout.commit") {
                self.pending_commit = None;
            }
            self.timed_out_req = id;
            self.error = "设备未确认，请刷新核对";
        }
    }
    fn screen(&self, k: u32) -> Option<&Screen> {
        self.snapshot.displays.iter().find(|s| s.key == k)
    }
    fn topo(&self) -> Option<&topology::Topology> {
        self.snapshot
            .layout
            .as_ref()
            .and_then(|lo| lo.topology.as_ref())
            .filter(|t| !t.monitors.is_empty())
    }
    fn topo_monitor(&self, id: u32) -> Option<&topology::TopoMonitor> {
        self.topo()?.monitors.iter().find(|m| m.id == id)
    }
    fn topo_id_for_screen(&self, key: u32) -> u32 {
        if key == 0 {
            return 0;
        }
        self.topo()
            .and_then(|t| t.monitors.iter().find(|m| m.display_key == key))
            .map_or(0, |m| m.id)
    }
    fn selected_in_extras(&self) -> bool {
        if let Some(topo) = self.topo() {
            (self.selected != 0 || self.selected_topo != 0)
                && !overview_local_monitors(topo)
                    .iter()
                    .any(|m| m.id == self.selected_topo)
        } else {
            self.screen(self.selected).is_some_and(|s| !s.physical())
        }
    }

    fn select_topo_request(&mut self, mon_id: u32) -> Option<Request> {
        let display_key = self.topo_monitor(mon_id)?.display_key;
        self.selected_topo = mon_id;
        self.error = "";
        if display_key > 0
            && let Some(s) = self.screen(display_key)
        {
            let sync_target = if self.snapshot.preferences.is_some() {
                s.physical()
            } else {
                !s.builtin
            };
            self.remote &= s.attached(true);
            self.selected = display_key;
            if sync_target {
                self.seq += 1;
                return Some(Request {
                    version: 1,
                    session: self.snapshot.session,
                    generation: self.snapshot.generation,
                    key: display_key,
                    request: self.seq,
                    op: "select",
                    value: 0,
                });
            }
        } else {
            self.remote = false;
            self.selected = 0;
        }
        None
    }
    fn select_screen_request(&mut self, k: u32) -> Option<Request> {
        let s = self.screen(k)?;
        let sync_target = if self.snapshot.preferences.is_some() {
            s.physical()
        } else {
            !s.builtin
        };
        self.remote &= s.attached(true);
        self.selected = k;
        self.selected_topo = self.topo_id_for_screen(k);
        self.error = "";
        if sync_target {
            self.seq += 1;
            Some(Request {
                version: 1,
                session: self.snapshot.session,
                generation: self.snapshot.generation,
                key: k,
                request: self.seq,
                op: "select",
                value: 0,
            })
        } else {
            None
        }
    }
    fn apply(&mut self, mut s: Snapshot) {
        if self.snapshot.session != 0
            && (s.session != self.snapshot.session || s.generation < self.snapshot.generation)
        {
            return;
        }
        let generation_changed = self.snapshot.generation != s.generation;
        let baseline_changed = arrangement::layout_baseline(s.layout.as_ref())
            != arrangement::layout_baseline(self.snapshot.layout.as_ref());
        let clear_draft = generation_changed
            || s.layout.is_none()
            || s.layout.as_ref().is_some_and(|l| l.active)
            || baseline_changed;
        if generation_changed {
            crate::gesture::cancel();
            self.desk_hover = None;
            self.desk_outputs = false;
            self.options = None;
            self.confirm = None;
            self.queued.clear();
            self.timed_out_req = 0;
            self.error = if self.pending.is_empty() {
                ""
            } else {
                "连接已改变，请核对显示器状态"
            };
            self.pending.clear();
        }
        if s.ack != 0 {
            if let Some(k) = self
                .pending
                .iter()
                .find_map(|(&k, r)| (r.request == s.ack).then_some(k))
            {
                self.pending.remove(&k);
                if k == PendingKey::new(0, "layout.commit") {
                    self.pending_commit = None;
                }
                if self.timed_out_req == s.ack {
                    self.timed_out_req = 0;
                }
                self.error = Self::ack_error(&s.result);
            } else if s.ack == self.timed_out_req {
                self.timed_out_req = 0;
                self.error = Self::ack_error(&s.result);
            }
        }
        if clear_draft {
            self.draft = None;
            self.motion = None;
            self.pending_commit = None;
        }
        s.hardware = s.hardware.filter(hardware::Hardware::valid);
        self.refresh_hardware(s.hardware.as_ref());
        self.snapshot = s;
        // Keep the close action available during discovery, even if its
        // original target disappears. Cancel must still send endDiscovery.
        if let Some(k) = self.tools
            && !self.ble_discovery_active()
        {
            self.tools = self.editor_target(k);
        }
        if let Some(topo_sel) = self.topo().map(|topo| {
            if self.selected_topo != 0
                && let Some(mon) = topo.monitors.iter().find(|m| m.id == self.selected_topo)
            {
                return (mon.id, mon.display_key);
            }
            if self.selected != 0 && self.screen(self.selected).is_some() {
                let topo_id = topo
                    .monitors
                    .iter()
                    .find(|m| m.display_key == self.selected)
                    .map_or(0, |m| m.id);
                return (topo_id, self.selected);
            }
            if let Some(mon) = topo
                .monitors
                .iter()
                .find(|m| {
                    m.display_key > 0
                        && !m.off
                        && !m.offline
                        && self.screen(m.display_key).is_some()
                })
                .or_else(|| overview_local_monitors(topo).into_iter().next())
                .or_else(|| topo.monitors.first())
            {
                return (mon.id, mon.display_key);
            }
            (0, 0)
        }) {
            let (topo_id, key) = topo_sel;
            self.selected_topo = topo_id;
            if key > 0 && self.screen(key).is_some() {
                self.selected = key;
                self.remote &= self.screen(key).is_some_and(|s| s.attached(true));
            } else if topo_id > 0 {
                self.selected = 0;
                self.remote = false;
            } else {
                self.remote = false;
                self.selected = self
                    .snapshot
                    .displays
                    .iter()
                    .find(|s| s.physical() && !s.off)
                    .or_else(|| self.snapshot.displays.first())
                    .map_or(0, |s| s.key);
            }
        } else {
            self.selected_topo = 0;
            if !self
                .screen(self.selected)
                .is_some_and(|s| !self.remote || s.attached(true))
            {
                self.remote = false;
                self.selected = self
                    .snapshot
                    .displays
                    .iter()
                    .find(|s| s.physical() && !s.off)
                    .or_else(|| self.snapshot.displays.first())
                    .map_or(0, |s| s.key);
            }
        }
    }
    fn light(&self, s: &Screen) -> i32 {
        self.pending_for(s.key, "light")
            .map_or(s.light, |p| p.value as i32)
    }
    fn topo_remote_light(&self, mon: &topology::TopoMonitor) -> i32 {
        self.pending_for(mon.id, "layout.topo.light")
            .map_or(mon.remote_light, |p| p.value as i32)
    }
    fn translate_op_light(k: u32, v: u32) -> (u32, &'static str, u32) {
        let clamped = v.clamp(1, 100);
        if (k & TOPOLOGY_HANDLE_FLAG) != 0 {
            (k & !TOPOLOGY_HANDLE_FLAG, "layout.topo.light", clamped)
        } else {
            (k, "light", clamped)
        }
    }
    fn command_bytes(&self, req: Request) -> serde_json::Result<Vec<u8>> {
        if req.op == "layout.identify" {
            let mut command = serde_json::to_value(req)?;
            command["identify"] = serde_json::to_value(self.identify_labels())?;
            serde_json::to_vec(&command)
        } else if req.op == "layout.commit" {
            let mut command = serde_json::to_value(req)?;
            command["moves"] =
                serde_json::to_value(self.pending_commit.as_deref().unwrap_or(&[]))?;
            serde_json::to_vec(&command)
        } else {
            serde_json::to_vec(&req)
        }
    }
    fn send(&self, req: Request, callback: Event, cx: &mut AsyncApp) {
        if let Ok(bytes) = self.command_bytes(req) {
            callback(120, bytes.as_ptr() as usize, bytes.len() as u32);
        }
        if req.op == "select" {
            return;
        }
        cx.spawn(async move |cx| {
            cx.background_executor()
                .timer(std::time::Duration::from_secs(9))
                .await;
            dispatch(Device(Op::Timeout(
                PendingKey::new(req.key, req.op),
                req.request,
            )));
        })
        .detach();
    }
    fn queue_flush(&mut self, req: Request) -> Option<PendingKey> {
        let key = PendingKey::new(req.key, req.op);
        let std::collections::hash_map::Entry::Vacant(e) = self.queued.entry(key) else {
            return None;
        };
        e.insert(req.request);
        Some(key)
    }
    fn take_flush(&mut self, key: PendingKey, id: u64) -> Option<Request> {
        if self.queued.get(&key) != Some(&id) {
            return None;
        }
        self.queued.remove(&key);
        let req = self.pending.get_mut(&key).filter(|r| r.debounced())?;
        // Both hosts reject non-increasing request IDs per *numeric* key.
        // Another catalogue may have sent an immediate command during the delay.
        if req.request < self.seq {
            self.seq += 1;
            req.request = self.seq;
        }
        Some(*req)
    }
    fn command(&mut self, op: Op, callback: Event, cx: &mut AsyncApp, model: &mut model::Model) {
        if !matches!(
            op,
            Op::Sync | Op::DeskHover(..) | Op::Timeout(..) | Op::Flush(..)
        ) {
            self.hardware_feedback = false;
        }
        let confirmed = matches!(op, Op::Confirm | Op::HardwareCommit(..));
        let op = if let Op::HardwareCommit(id, kind, port) = op {
            let Some(next) = self.take_hardware_confirmation(id, kind, port) else {
                return;
            };
            next
        } else if confirmed {
            if matches!(
                self.confirm,
                Some(Op::Setting(_, "hw.input" | "hw.rebuild", _))
            ) {
                return;
            }
            let Some(next) = self.confirm.take() else {
                return;
            };
            next
        } else {
            op
        };
        let (key, kind, value) = match op {
            Op::DeskHover(key, inside) => {
                if inside || self.desk_hover == Some(key) {
                    self.desk_hover = inside.then_some(key);
                }
                return;
            }
            Op::DeskOutputs(show) => {
                self.desk_outputs = show;
                return;
            }
            Op::Hardware | Op::ProxyRebuild => {
                self.hardware_dialog = if op == Op::ProxyRebuild {
                    self.snapshot
                        .hardware
                        .as_ref()
                        .map(|_| HardwareDialog::Rebuild)
                } else {
                    self.hardware_available().then_some(HardwareDialog::Input)
                };
                self.confirm = None;
                self.desk_outputs = false;
                self.options = None;
                self.error = "";
                return;
            }
            Op::Arrange(d) => {
                let Some(v) = self.motion(d) else { return };
                v
            }
            Op::Setting(k, "tools", _) => {
                self.hardware_dialog = None;
                self.options = None;
                self.confirm = None;
                self.tools = self.editor_target(k).or_else(|| (k == 0).then_some(0));
                self.error = if self.tools.is_some() {
                    ""
                } else {
                    "显示器已变化，请重新选择"
                };
                return;
            }
            Op::Options(k, port) => {
                self.hardware_dialog = None;
                self.confirm = None;
                self.tools = None;
                let id = if k == 0 { self.selected } else { k };
                if self.screen(id).is_some() {
                    self.options = Some((id, port));
                    self.error = "";
                }
                return;
            }
            Op::Setting(k, op, v) => {
                if op == "pref.preview" {
                    self.hud = 0;
                }
                if !confirmed && matches!(op, "swap" | "rebuild") {
                    self.confirm = Some(Op::Setting(k, op, v));
                    self.options = None;
                    return;
                }
                if matches!(op, "mac" | "win" | "auto" | "identify") {
                    self.options = None;
                }
                (k, op, v)
            }
            Op::Host(h) => {
                if let Some(s) = self
                    .snapshot
                    .displays
                    .iter()
                    .filter(|s| s.attached(h != LOCAL))
                    .max_by_key(|s| (s.key == self.selected, !s.off))
                {
                    let key = s.key;
                    self.remote = h != LOCAL;
                    if self.snapshot.preferences.is_some() {
                        self.command(Op::Select(key), callback, cx, model);
                    } else {
                        self.selected = key;
                        self.selected_topo = self.topo_id_for_screen(key);
                    }
                    self.error = "";
                }
                return;
            }
            Op::Select(_) | Op::SelectTopo(_) => {
                let req = match op {
                    Op::Select(k) => self.select_screen_request(k),
                    Op::SelectTopo(id) => self.select_topo_request(id),
                    _ => unreachable!(),
                };
                // Keep the selected display visible after closing the inspector.
                // Do this on explicit selection only, so manual collapse survives refresh.
                model.desk_extras |= self.selected_in_extras();
                if let Some(req) = req {
                    self.send(req, callback, cx);
                }
                return;
            }
            Op::Cancel => {
                if self.motion.is_some() {
                    self.motion(arrangement::Drag::Cancel);
                    return;
                }
                self.hardware_dialog = None;
                self.desk_outputs = false;
                self.options = None;
                self.confirm = None;
                if self.tools.take().is_some() && self.ble_discovery_active() {
                    (0, "endDiscovery", 0)
                } else {
                    return;
                }
            }
            Op::Sync | Op::Confirm | Op::HardwareCommit(..) => return,
            Op::Timeout(k, id) => {
                self.timeout(k, id);
                return;
            }
            Op::Flush(k, id) => {
                if let Some(r) = self.take_flush(k, id) {
                    self.send(r, callback, cx);
                    if r.op == "light" && model.on(9) && self.snapshot.preferences.is_none() {
                        md_request(HUD, 0);
                    }
                }
                return;
            }
            Op::Light(k, v) => Self::translate_op_light(k, v),
            Op::Input(k, v) | Op::QuickInput(k, v) => (k, "input", v),
            Op::Power(k, on) => (k, "power", u32::from(on)),
            Op::Refresh => (0, "refresh", 0),
            Op::All => (0, "all", 0),
        };
        let Some(req) = self.resolve_device_request(key, kind, value, op, confirmed) else {
            return;
        };
        if req.debounced() {
            if kind == "light" {
                self.hud = key;
                model.volume_hud = false;
            }
            if let Some(slot) = self.queue_flush(req) {
                cx.spawn(async move |cx| {
                    cx.background_executor()
                        .timer(std::time::Duration::from_millis(45))
                        .await;
                    dispatch(Device(Op::Flush(slot, req.request)));
                })
                .detach();
            }
        } else {
            self.send(req, callback, cx)
        }
    }
    fn resolve_device_request(
        &mut self,
        key: u32,
        kind: &'static str,
        value: u32,
        op: Op,
        confirmed: bool,
    ) -> Option<Request> {
        let slot = PendingKey::new(key, kind);
        if kind.starts_with("hw.") && !self.authorize_hardware(key, kind, value, confirmed) {
            return None;
        }
        if matches!(kind, "input" | "layout.topo.activate" | "rebuild" | "swap")
            && self.hardware_busy()
        {
            self.error = "请等待切源完成，或在硬件切源中回切";
            return None;
        }
        if matches!(kind, "rotation" | "displayMode" | "refreshRate") {
            let s = self.screen(key)?;
            let remote_or_offline = self
                .topo()
                .and_then(|t| t.monitors.iter().find(|m| m.display_key == key))
                .is_some_and(|m| !m.active_on_local || m.offline || m.off);
            if !s.physical() || s.off || !s.has_mode() || remote_or_offline {
                self.error = "显示器当前不可调整";
                return None;
            }
            match kind {
                "rotation" => {
                    if s.builtin || !s.can_rotate || !matches!(value, 0 | 90 | 180 | 270) {
                        self.error = "当前显示器不支持旋转";
                        return None;
                    }
                }
                "displayMode" => {
                    if !s.modes.iter().any(|m| m.id == value) {
                        self.error = "分辨率模式不可用，请刷新核对";
                        return None;
                    }
                }
                "refreshRate" => {
                    let allowed = value <= u16::MAX as u32
                        && active_display_mode(s).is_some_and(|m| m.rates.contains(&(value as u16)));
                    if !allowed {
                        self.error = "刷新率不可用，请刷新核对";
                        return None;
                    }
                }
                _ => unreachable!(),
            }
        }
        if let PendingKey::Screen(_) = slot {
            let s = self.screen(key)?;
            if self
                .pending
                .get(&slot)
                .is_some_and(|r| r.op != kind || !matches!(kind, "light" | "contrast"))
            {
                self.error = "请等待当前操作完成";
                return None;
            }
            if kind == "power" && value == 0 && !s.can_off {
                self.error = "请保留至少一块开启的屏幕";
                return None;
            }
            if !confirmed
                && ((kind == "input" && !matches!(op, Op::QuickInput(..)))
                    || (kind == "power" && value == 0))
            {
                self.options = None;
                self.confirm = Some(op);
                return None;
            }
        }
        self.error = "";
        self.seq += 1;
        let req = Request {
            version: 1,
            session: self.snapshot.session,
            generation: self.snapshot.generation,
            key,
            request: self.seq,
            op: kind,
            value,
        };
        self.pending.insert(slot, req);
        Some(req)
    }
}
pub fn receive(s: Snapshot) {
    LIVE.with(|l| l.borrow_mut().get_or_insert_with(State::default).apply(s))
}
pub fn command(op: Op, callback: Event, cx: &mut AsyncApp, m: &mut model::Model) {
    LIVE.with(|l| {
        if let Some(s) = l.borrow_mut().as_mut() {
            s.command(op, callback, cx, m)
        }
    })
}
impl State {
    pub(crate) fn status_label(&self) -> &str {
        if let Some(status) = self.hardware_status() {
            return status;
        }
        if self.pending.values().any(|r| r.op == "hw.rebuild") {
            "正在请求 Windows 重建显示拓扑…"
        } else if self.pending.values().any(|r| {
            matches!(
                r.op,
                "input" | "layout.topo.activate" | "hw.input" | "hw.cancel"
            )
        }) {
            "正在切换信号源…"
        } else if self.snapshot.overflow {
            "仅显示前 16 块屏幕"
        } else {
            self.error
        }
    }
    fn rebuild_target(&self) -> Option<u32> {
        self.snapshot
            .displays
            .iter()
            .filter(|d| d.detail.rebuild && d.physical())
            .max_by_key(|d| (d.key == self.selected, !d.builtin))
            .map(|d| d.key)
    }
}
pub fn selected_name() -> Option<(String, u32)> {
    with(State::rename_target).flatten()
}
impl State {
    fn rename_target(&self) -> Option<(String, u32)> {
        if let Some(mon) = self.topo_monitor(self.selected_topo)
            && mon.display_key == 0
        {
            return mon
                .shared_rename_handle()
                .map(|key| (mon.name.clone(), key));
        }
        self.screen(self.selected)
            .filter(|s| s.physical())
            .map(|s| (s.name.clone(), s.key))
    }
}
pub fn hud() -> Option<(String, u32)> {
    with(|l| {
        l.screen(l.hud)
            .map(|s| (s.name.clone(), l.light(s).max(0) as u32))
    })
    .flatten()
}
fn active_display_mode(s: &Screen) -> Option<&DisplayModeOption> {
    s.modes
        .iter()
        .find(|m| m.active)
        .or_else(|| s.modes.iter().find(|m| m.w == s.width && m.h == s.height && !m.hidpi))
        .or_else(|| s.modes.iter().find(|m| m.px_w == s.width && m.px_h == s.height))
        .or_else(|| s.modes.iter().find(|m| m.w == s.width && m.h == s.height))
}
impl Screen {
    fn attached(&self, remote: bool) -> bool {
        self.physical() && (!remote || self.ports.iter().any(|p| p.host == (1 - LOCAL) as i32))
    }
    fn has_mode(&self) -> bool {
        // A detached display may retain a 1 × 1 placeholder mode.
        self.width > 1 && self.height > 1
    }
    fn spec(&self) -> String {
        if !self.has_mode() {
            return if self.off {
                "已软关闭".into()
            } else {
                "—".into()
            };
        }
        let mut name = format!("{} × {}", self.width, self.height);
        if self.hz > 0 {
            name.push_str(&format!(" · {} Hz", self.hz))
        }
        name
    }
}
fn format_topo_subtitle(
    mon: &topology::TopoMonitor,
    topo: &topology::Topology,
    local_screen: Option<&Screen>,
) -> String {
    if mon.offline {
        return "未连接".to_owned();
    }
    if mon.off {
        let wired: Vec<_> = topology::detected_ports(mon)
            .into_iter()
            .filter(|p| p.host >= 0)
            .collect();
        let last = wired
            .iter()
            .copied()
            .find(|p| p.active)
            .or_else(|| {
                wired
                    .iter()
                    .copied()
                    .find(|p| topo.hosts.iter().any(|h| h.local && h.id as i32 == p.host))
            })
            .or_else(|| (wired.len() == 1).then(|| wired[0]));
        if let Some(p) = last
            && let Some(host) = topology::host_name_for(&topo.hosts, p.host)
            && !p.label.is_empty()
        {
            return format!("已软关闭 · {host} · {}", p.label);
        }
        return "已软关闭".to_owned();
    }
    if mon.px_w > 1 && mon.px_h > 1 {
        let hz = if mon.hz > 0 {
            mon.hz
        } else {
            local_screen.map_or(0, |s| s.hz)
        };
        return if hz > 0 {
            format!("{} × {} · {} Hz", mon.px_w, mon.px_h, hz)
        } else {
            format!("{} × {}", mon.px_w, mon.px_h)
        };
    }
    if let Some(s) = local_screen
        && s.has_mode()
    {
        return s.spec();
    }
    "分辨率未知".to_owned()
}

fn resolve_topo_power(
    mon: &topology::TopoMonitor,
    local_screen: Option<&Screen>,
) -> panel::V27Power {
    if mon.offline {
        return panel::V27Power::Redetect(Device(Op::Refresh));
    }
    if mon.off {
        let action = (mon.display_key > 0).then_some(Device(Op::Power(mon.display_key, true)));
        return panel::V27Power::Wake(action);
    }
    if mon.display_key > 0
        && mon.active_on_local
        && let Some(s) = local_screen
    {
        return if s.can_off {
            panel::V27Power::Off(Device(Op::Power(mon.display_key, false)))
        } else {
            panel::V27Power::Protected(Device(Op::Power(mon.display_key, false)))
        };
    }
    panel::V27Power::RemoteOnly
}

fn resolve_topo_routes(mon: &topology::TopoMonitor, topo: &topology::Topology) -> panel::V27Routes {
    if mon.builtin {
        return panel::V27Routes::Hidden;
    }
    let wired: Vec<&topology::TopoPort> = mon
        .ports
        .iter()
        .filter(|p| p.host >= 0 && p.detected)
        .collect();
    if !wired.is_empty() {
        let items = wired
            .into_iter()
            .map(|p| {
                let clickable = (!p.active || mon.needs_active_choice) && p.can_activate;
                let action = if !clickable {
                    None
                } else if !mon.has_hardware_switch() {
                    Some(Action::Toast(if mon.needs_smart_pairing {
                        SMART_PAIRING_SWITCH_HINT
                    } else {
                        DDC_DISABLED_SWITCH_HINT
                    }))
                } else {
                    Some(Device(Op::Setting(p.id, "layout.topo.activate", 1)))
                };
                panel::V27Route {
                    id: format!("route-topo-{}-{}", mon.id, p.id),
                    host: topology::host_name_for(&topo.hosts, p.host)
                        .or_else(|| model::HOSTS.get(p.host as usize).copied())
                        .unwrap_or("")
                        .to_owned(),
                    label: p.label.clone(),
                    active: p.active,
                    action,
                }
            })
            .collect();
        return panel::V27Routes::Switch(items);
    }
    panel::V27Routes::Unavailable
}

fn resolve_topo_brightness(
    l: &State,
    mon: &topology::TopoMonitor,
    local_screen: Option<&Screen>,
    enabled: bool,
) -> panel::V27Brightness {
    if !enabled {
        return panel::V27Brightness::Hidden;
    }
    if mon.display_key > 0
        && let Some(s) = local_screen
    {
        let light = l.light(s);
        if light >= 0 && ((mon.active_on_local && !s.off) || (s.detail.smart && s.detail.connected))
        {
            return panel::V27Brightness::Available {
                slider_id: format!("lum-{}", mon.id),
                value: light as u32,
                target: panel::V27LightTarget::Live(mon.display_key),
            };
        }
    }
    if !mon.active_on_local && !mon.offline && !mon.off {
        let remote = l.topo_remote_light(mon);
        if remote >= 0 {
            return panel::V27Brightness::Available {
                slider_id: format!("lum-{}", mon.id),
                value: remote.min(100) as u32,
                target: panel::V27LightTarget::Live(TOPOLOGY_HANDLE_FLAG | mon.id),
            };
        }
    }
    panel::V27Brightness::Unavailable
}

fn build_topo_v27_card(
    l: &State,
    topo: &topology::Topology,
    mon: &topology::TopoMonitor,
    power_enabled: bool,
    light_enabled: bool,
) -> panel::V27Card {
    let local_screen = (mon.display_key > 0)
        .then(|| l.screen(mon.display_key))
        .flatten();
    let shape = if mon.builtin {
        panel::V27Shape::Book
    } else if mon.portrait {
        panel::V27Shape::Vertical
    } else {
        panel::V27Shape::Wide
    };
    let builtin_host = mon.builtin.then(|| {
        mon.ports
            .iter()
            .find(|p| p.host >= 0)
            .and_then(|p| topology::host_name_for(&topo.hosts, p.host))
            .or_else(|| topo.hosts.iter().find(|h| h.local).map(|h| h.name.as_str()))
            .unwrap_or(model::HOSTS[LOCAL])
            .to_owned()
    });
    let routes = {
        let topo_routes = resolve_topo_routes(mon, topo);
        let single_or_none_topo_port = match &topo_routes {
            panel::V27Routes::Switch(items) => items.len() <= 1,
            panel::V27Routes::Unavailable => true,
            panel::V27Routes::Hidden => false,
        };
        if !mon.builtin
            && !mon.merged
            && single_or_none_topo_port
            && let Some(s) = local_screen
            && s.detail.smart
            && s.detail.connected
            && s.writable
            && s.ports.len() >= 2
        {
            let pending_input = l.pending_for(s.key, "input").map(|r| r.value);
            let items: Vec<_> = s
                .ports
                .iter()
                .map(|p| {
                    let active = s.input == p.code && !s.off;
                    let host = if p.host >= 0 {
                        model::HOSTS
                            .get(p.host as usize)
                            .copied()
                            .unwrap_or("")
                            .to_owned()
                    } else {
                        String::new()
                    };
                    panel::V27Route {
                        id: format!("route-smart-{}-{}", s.key, p.code),
                        host,
                        label: p.label.clone(),
                        active,
                        action: (!active && pending_input.is_none())
                            .then_some(Device(Op::QuickInput(s.key, p.code))),
                    }
                })
                .collect();
            panel::V27Routes::Switch(items)
        } else {
            // DDC management options may include presets absent from the physical
            // topology. Keep them out of the workbench and tray quick switches.
            topo_routes
        }
    };
    panel::V27Card {
        id: format!("topo-{}", mon.id),
        name: topology::display_monitor_name(&topo.monitors, mon),
        shape,
        builtin_host,
        subtitle: format_topo_subtitle(mon, topo, local_screen),
        asleep: mon.off || mon.offline,
        power: power_enabled.then(|| resolve_topo_power(mon, local_screen)),
        routes,
        brightness: resolve_topo_brightness(l, mon, local_screen, light_enabled),
    }
}

fn build_fallback_v27_card(
    l: &State,
    s: &Screen,
    power_enabled: bool,
    light_enabled: bool,
) -> panel::V27Card {
    let pending_input = l.pending_for(s.key, "input").map(|r| r.value);
    let shape = if s.builtin {
        panel::V27Shape::Book
    } else if s.has_mode() && s.height > s.width {
        panel::V27Shape::Vertical
    } else {
        panel::V27Shape::Wide
    };
    let subtitle = if s.off {
        if let Some(p) = s.ports.iter().find(|p| p.code == s.input)
            && p.host >= 0
            && let Some(host) = model::HOSTS.get(p.host as usize)
            && !p.label.is_empty()
        {
            format!("已软关闭 · {host} · {}", p.label)
        } else {
            "已软关闭".to_owned()
        }
    } else if s.has_mode() {
        s.spec()
    } else {
        "分辨率未知".to_owned()
    };
    let power = power_enabled.then(|| {
        if s.off {
            panel::V27Power::Wake(Some(Device(Op::Power(s.key, true))))
        } else if s.can_off {
            panel::V27Power::Off(Device(Op::Power(s.key, false)))
        } else {
            panel::V27Power::Protected(Device(Op::Power(s.key, false)))
        }
    });
    // Legacy hosts have no topology port DTO. A configured preset alone is
    // not evidence of a cable. Only accept a read-back or a host mapping.
    let routes = if s.builtin {
        panel::V27Routes::Hidden
    } else {
        let items: Vec<_> = s
            .ports
            .iter()
            .filter(|p| p.host >= 0 || p.code == s.input)
            .map(|p| {
                let active = s.input == p.code;
                let host = if p.host >= 0 {
                    model::HOSTS
                        .get(p.host as usize)
                        .copied()
                        .unwrap_or("")
                        .to_owned()
                } else {
                    String::new()
                };
                panel::V27Route {
                    id: format!("route-fb-{}-{}", s.key, p.code),
                    host,
                    label: p.label.clone(),
                    active,
                    action: (!active && pending_input.is_none() && s.writable)
                        .then_some(Device(Op::QuickInput(s.key, p.code))),
                }
            })
            .collect();
        if items.is_empty() {
            panel::V27Routes::Unavailable
        } else {
            panel::V27Routes::Switch(items)
        }
    };
    let brightness = if !light_enabled {
        panel::V27Brightness::Hidden
    } else {
        let light = l.light(s);
        if light >= 0 {
            panel::V27Brightness::Available {
                slider_id: format!("lum-fb-{}", s.key),
                value: light as u32,
                target: panel::V27LightTarget::Live(s.key),
            }
        } else {
            panel::V27Brightness::Unavailable
        }
    };
    panel::V27Card {
        id: format!("fb-{}", s.key),
        name: s.name.clone(),
        shape,
        builtin_host: s.builtin.then(|| model::HOSTS[LOCAL].to_owned()),
        subtitle,
        asleep: s.off,
        power,
        routes,
        brightness,
    }
}

pub(super) fn topo_owner_host(
    mon: &topology::TopoMonitor,
    topo: &topology::Topology,
) -> (usize, String) {
    let port = mon
        .ports
        .iter()
        .find(|p| p.detected && p.active && p.host >= 0)
        .or_else(|| mon.ports.iter().find(|p| p.detected && p.host >= 0))
        .or_else(|| mon.ports.iter().find(|p| p.host >= 0));
    if let Some(p) = port {
        let hid = (p.host as usize).min(1);
        let name = topology::host_name_for(&topo.hosts, p.host)
            .unwrap_or(model::HOSTS[hid])
            .to_owned();
        return (hid, name);
    }
    if let Some(h) = topo.hosts.iter().find(|h| h.local) {
        let hid = (h.id as usize).min(1);
        let name = if h.name.is_empty() {
            model::HOSTS[hid].to_owned()
        } else {
            h.name.clone()
        };
        return (hid, name);
    }
    (LOCAL, model::HOSTS[LOCAL].to_owned())
}

fn topo_brightness_status(mon: &topology::TopoMonitor) -> &'static str {
    if mon.offline {
        "设备离线"
    } else if mon.off {
        "已关闭 · 唤醒后可调整亮度"
    } else if !mon.active_on_local {
        "由对端电脑显示中"
    } else {
        "亮度暂不可用"
    }
}

fn light_channel_label(channel: &str) -> &'static str {
    match channel {
        "智能背光" => "背光",
        "软件亮度 · Gamma" | "软件亮度 · 遮罩" => "亮度 · 软件",
        _ => "亮度",
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ManageChooserItem {
    Topo(u32),
    Catalogue(u32),
    OrphanPhysical(u32),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ManageSelection {
    TopoLocal { mon_id: u32, screen_key: u32 },
    TopoRemote { mon_id: u32 },
    LocalScreen { screen_key: u32 },
    None,
}

pub(crate) fn overview_local_monitors(topo: &topology::Topology) -> Vec<&topology::TopoMonitor> {
    let local_host_id = topo.hosts.iter().find(|h| h.local).map(|h| h.id as i32);
    topo.monitors
        .iter()
        .filter(|mon| {
            mon.connected_locally
                || mon.display_key > 0
                || local_host_id.is_some_and(|lid| mon.ports.iter().any(|p| p.host == lid))
        })
        .collect()
}

pub(crate) fn smart_tools_entry_label(smart: bool, paired: bool) -> Option<&'static str> {
    if !smart {
        None
    } else if paired {
        Some("连接与配对")
    } else {
        Some("扫描与配对")
    }
}

fn build_manage_chooser(l: &State) -> Vec<ManageChooserItem> {
    let Some(topo) = l.topo() else {
        return Vec::new();
    };
    let mut items = Vec::with_capacity(topo.monitors.len() + l.snapshot.displays.len());
    let mut bound_keys = HashSet::new();
    // 屏幕管理明确保留 topo.monitors 全部跨机物理屏（不做本机过滤）。
    for mon in &topo.monitors {
        items.push(ManageChooserItem::Topo(mon.id));
        if mon.display_key > 0 {
            bound_keys.insert(mon.display_key);
        }
    }
    for d in &l.snapshot.displays {
        if !d.physical() {
            items.push(ManageChooserItem::Catalogue(d.key));
        }
    }
    for d in &l.snapshot.displays {
        if d.physical() && !bound_keys.contains(&d.key) {
            items.push(ManageChooserItem::OrphanPhysical(d.key));
        }
    }
    items
}

fn resolve_manage_selection(l: &State) -> ManageSelection {
    if let Some(topo) = l.topo() {
        if l.selected_topo != 0
            && let Some(mon) = topo.monitors.iter().find(|m| m.id == l.selected_topo)
        {
            if mon.display_key > 0 && l.screen(mon.display_key).is_some() {
                return ManageSelection::TopoLocal {
                    mon_id: mon.id,
                    screen_key: mon.display_key,
                };
            }
            return ManageSelection::TopoRemote { mon_id: mon.id };
        }
        if l.selected != 0 && l.screen(l.selected).is_some() {
            return ManageSelection::LocalScreen {
                screen_key: l.selected,
            };
        }
        return ManageSelection::None;
    }
    if l.selected != 0 && l.screen(l.selected).is_some() {
        ManageSelection::LocalScreen {
            screen_key: l.selected,
        }
    } else {
        ManageSelection::None
    }
}

fn topo_info_rows(
    mon: &topology::TopoMonitor,
    local_screen: Option<&Screen>,
) -> [(&'static str, String); 3] {
    let res = if mon.px_w > 1 && mon.px_h > 1 {
        format!("{} × {}", mon.px_w, mon.px_h)
    } else if let Some(s) = local_screen
        && s.has_mode()
    {
        format!("{} × {}", s.width, s.height)
    } else {
        "—".into()
    };
    let hz = if mon.hz > 0 {
        mon.hz
    } else if let Some(s) = local_screen
        && s.has_mode()
    {
        s.hz
    } else {
        0
    };
    let hz_str = if hz > 0 {
        format!("{hz} Hz")
    } else {
        "—".into()
    };
    let (mm_w, mm_h) = if mon.mm_w > 0 && mon.mm_h > 0 {
        (mon.mm_w, mon.mm_h)
    } else if let Some(s) = local_screen
        && s.mm_w > 0
        && s.mm_h > 0
    {
        (s.mm_w, s.mm_h)
    } else {
        (0, 0)
    };
    let mm_str = if mm_w > 0 && mm_h > 0 {
        format!("{mm_w} × {mm_h} mm")
    } else {
        "—".into()
    };
    [("分辨率", res), ("刷新率", hz_str), ("物理尺寸", mm_str)]
}

impl Kit {
    fn live_modal_shadow(&self) -> Vec<BoxShadow> {
        if self.m.soft || self.liquid() {
            self.floating()
        } else {
            vec![shade(30., 80., 0x10122130)]
        }
    }

    fn live_status(&self, l: &State) -> Div {
        let label = l.status_label();
        col().when(!label.is_empty(), |d| {
            d.child(
                txt(label.to_owned(), 12.)
                    .text_center()
                    .text_color(self.sub),
            )
        })
    }
}
pub fn confirm(k: &Kit) -> Option<Div> {
    with(|s| {
        if let Some(Op::Power(id, false)) = s.confirm {
            let d = s.screen(id)?;
            return Some(k.v27_soft_off_modal(&d.name, Device(Op::Confirm), Device(Op::Cancel)));
        }
        let (key, action) = match s.confirm? {
            Op::Setting(id, "swap", _) => (id, "互换物理屏幕对应关系".into()),
            Op::Setting(id, "rebuild", _) => (id, "重建显示拓扑".into()),
            Op::Input(id, v) => (
                id,
                format!(
                    "切换至 {}",
                    s.screen(id)?.ports.iter().find(|p| p.code == v)?.label
                ),
            ),
            _ => return None,
        };
        let d = s.screen(key)?;
        Some(
            row()
                .absolute()
                .inset_0()
                .size_full()
                .bg(rgba(0x10111828))
                .justify_center()
                .occlude()
                .child(
                    col()
                        .bg(k.surface(Finish::Popover))
                        .border_1()
                        .border_color(k.popup_edge())
                        .rounded(ui(28.))
                        .p(ui(20.))
                        .gap(ui(12.))
                        .w(ui(350.))
                        .shadow(k.live_modal_shadow())
                        .child(
                            row()
                                .child(bold(format!("{action}？"), 17.))
                                .child(div().flex_1())
                                .child(
                                    k.btn("cancel-live", Device(Op::Cancel), "x", "", false)
                                        .size(ui(32.))
                                        .p_0(),
                                ),
                        )
                        .child(txt(d.name.clone(), 14.).truncate())
                        .child(
                            txt(
                                if matches!(s.confirm, Some(Op::Setting(_, "swap", _))) {
                                    "两台显示器的控制目标将互换。"
                                } else if matches!(s.confirm, Some(Op::Setting(_, "rebuild", _))) {
                                    "会重新协商外接显示器连接，画面可能暂时中断。"
                                } else if matches!(s.confirm, Some(Op::Input(..)))
                                    && d.detail.sync
                                    && d.detail.multi
                                {
                                    "已开启多屏同步切源，其他在线屏幕也可能切换。"
                                } else if matches!(s.confirm, Some(Op::Input(..))) {
                                    "切换后，本机画面可能暂时不可见。"
                                } else {
                                    "可在工作台重新唤醒。"
                                },
                                13.,
                            )
                            .text_color(k.sub),
                        )
                        .child(k.btn("confirm-live", Device(Op::Confirm), "", &action, true)),
                ),
        )
    })
    .flatten()
}

#[cfg(test)]
mod tests {
    use super::{PendingKey, Request, Screen, Snapshot, State, md_live_snapshot};
    fn snapshot(count: u32) -> Snapshot {
        Snapshot {
            session: 9,
            generation: 1,
            version: 1,
            displays: (1..=count)
                .map(|key| Screen {
                    key,
                    name: "同型号".into(),
                    builtin: false,
                    width: 5120,
                    height: 2880,
                    hz: 120,
                    mm_w: 600,
                    mm_h: 338,
                    channel: "DDC/CI".into(),
                    light: 42,
                    off: false,
                    can_off: count > 1,
                    ports: vec![],
                    input: 0,
                    writable: false,
                    rotation: 0,
                    can_rotate: false,
                    modes: vec![],
                    detail: Default::default(),
                })
                .collect(),
            ..Default::default()
        }
    }
    #[test]
    fn topology_shortcut_requires_a_capable_physical_screen() {
        let mut state = State::default();
        state.apply(snapshot(2));
        assert_eq!(state.rebuild_target(), None);
        state.snapshot.displays[1].detail.rebuild = true;
        assert_eq!(state.rebuild_target(), Some(2));
        state.snapshot.displays[1].detail.kind = "offline".into();
        assert_eq!(state.rebuild_target(), None);
    }
    #[test]
    fn placeholder_mode_is_not_a_resolution() {
        let mut s = snapshot(1);
        let d = &mut s.displays[0];
        assert_eq!(d.spec(), "5120 × 2880 · 120 Hz");
        d.width = 1;
        d.height = 1;
        d.off = true;
        assert_eq!(d.spec(), "已软关闭");
    }
    #[test]
    fn bounds_and_duplicates() {
        assert!(snapshot(0).valid());
        assert!(snapshot(16).valid());
        assert!(!snapshot(17).valid());
        let mut s = snapshot(2);
        s.displays[0].key = 2;
        assert!(!s.valid());
        let mut s = snapshot(1);
        s.displays[0].light = 101;
        assert!(!s.valid());
    }
    #[test]
    fn hotplug_and_delayed_ack() {
        let mut state = State::default();
        state.apply(snapshot(2));
        state.selected = 2;
        let mut s = snapshot(2);
        s.generation = 2;
        s.displays.reverse();
        state.apply(s);
        assert_eq!(state.selected, 2);
        state.pending.insert(
            PendingKey::Screen(2),
            Request {
                session: 9,
                generation: 2,
                key: 2,
                op: "light",
                value: 62,
                request: 5,
                version: 1,
            },
        );
        let mut s = snapshot(2);
        s.generation = 2;
        s.ack = 4;
        state.apply(s);
        assert_eq!(state.light(state.screen(2).unwrap()), 62);
        let mut s = snapshot(1);
        s.generation = 3;
        state.apply(s);
        state.apply(snapshot(2));
        assert!(state.pending.is_empty());
        assert_eq!(state.selected, 1);
        assert!(state.screen(2).is_none());
    }
    #[test]
    fn physical_list_keeps_builtin_and_sleeping_monitors_without_catalogue_entries() {
        let mut snapshot = snapshot(5);
        let d = &mut snapshot.displays;
        d[0].builtin = true;
        d[1].off = true;
        d[1].width = 0;
        d[2].ports.push(super::Port {
            host: 1 - super::LOCAL as i32,
            code: 17,
            label: "HDMI 1".into(),
        });
        d[2].input = 17;
        d[3].detail.kind = "virtual".into();
        d[4].detail.kind = "offline".into();
        let ids = |remote| {
            snapshot
                .attached_screens(remote)
                .map(|s| s.key)
                .collect::<Vec<_>>()
        };
        assert_eq!(ids(false), vec![1, 2, 3]);
        assert_eq!(ids(true), vec![3]);
    }
    #[test]
    fn catalogue_entries_never_become_panel_targets() {
        let mut s = snapshot(3);
        s.displays[0].detail.kind = "offline".into();
        s.displays[1].detail.kind = "virtual".into();
        let mut state = State::default();
        state.apply(s);
        assert_eq!(state.selected, 3);
        for id in [1, 2] {
            let d = state.screen(id).unwrap();
            assert!(!d.attached(false) && !d.attached(true));
        }
    }
    #[test]
    fn rebinding_dismisses_stale_dialogs() {
        let mut state = State::default();
        state.apply(snapshot(2));
        state.options = Some((2, Some(23)));
        state.confirm = Some(super::Op::Setting(2, "swap", 0));
        let mut changed = snapshot(2);
        changed.generation = 2;
        state.apply(changed);
        assert!(state.options.is_none() && state.confirm.is_none());
    }
    #[test]
    fn legacy_payload_has_no_management_dependency() {
        let screen: Screen=serde_json::from_str(r#"{"key":2,"name":"test","builtin":false,"width":1,"height":1,"hz":0,"mmW":0,"mmH":0,"channel":"DDC","light":0,"off":true,"canOff":false,"ports":[],"input":0,"writable":false}"#).unwrap();
        assert!(screen.physical());
    }
    #[test]
    fn disconnected_and_unavailable() {
        let mut state = State::default();
        let mut s = snapshot(2);
        s.displays[0].off = true;
        s.displays[0].width = 0;
        state.apply(s);
        assert_eq!(state.selected, 2);
        assert!(!state.screen(1).unwrap().spec().contains("0 ×"));
        let mut s = snapshot(0);
        s.generation = 2;
        state.apply(s);
        assert_eq!(state.selected, 0);
    }
    #[test]
    fn request_serializes_isomorphic_json_envelope() {
        let req = Request {
            version: 1,
            session: 4242,
            generation: 7,
            key: 3,
            request: 99,
            op: "peer.connect",
            value: 1,
        };
        let encoded = serde_json::to_string(&req).unwrap();
        assert_eq!(
            encoded,
            r#"{"version":1,"session":4242,"generation":7,"key":3,"request":99,"op":"peer.connect","value":1}"#
        );
    }
    #[test]
    fn md_live_snapshot_rejects_null_and_oversized() {
        let sample = b"{}";
        assert!(!unsafe { md_live_snapshot(std::ptr::null(), 10) });
        assert!(!unsafe { md_live_snapshot(sample.as_ptr(), 0) });
        assert!(!unsafe { md_live_snapshot(sample.as_ptr(), 524289) });
    }
    #[test]
    fn late_ack_clears_or_updates_timed_out_error() {
        let mut state = State::default();
        state.apply(snapshot(1));
        state.pending.insert(
            PendingKey::Screen(1),
            Request {
                version: 1,
                session: 9,
                generation: 1,
                key: 1,
                request: 7,
                op: "light",
                value: 50,
            },
        );
        state.timeout(PendingKey::Screen(1), 7);
        assert!(state.pending.is_empty());
        assert_eq!(state.timed_out_req, 7);
        assert_eq!(state.error, "设备未确认，请刷新核对");

        // Mismatched ack leaves timeout state intact.
        let mut wrong = snapshot(1);
        wrong.ack = 6;
        wrong.result = "ok".into();
        state.apply(wrong);
        assert_eq!(state.timed_out_req, 7);
        assert_eq!(state.error, "设备未确认，请刷新核对");

        // Late ok ack clears timeout error and resets timed_out_req.
        let mut late_ok = snapshot(1);
        late_ok.ack = 7;
        late_ok.result = "ok".into();
        state.apply(late_ok);
        assert_eq!(state.timed_out_req, 0);
        assert_eq!(state.error, "");

        // Late error ack replaces timeout error with the real outcome.
        state.pending.insert(
            PendingKey::Screen(1),
            Request {
                version: 1,
                session: 9,
                generation: 1,
                key: 1,
                request: 8,
                op: "power",
                value: 0,
            },
        );
        state.timeout(PendingKey::Screen(1), 8);
        let mut late_err = snapshot(1);
        late_err.ack = 8;
        late_err.result = "protected".into();
        state.apply(late_err);
        assert_eq!(state.timed_out_req, 0);
        assert_eq!(state.error, "请保留至少一块开启的屏幕");
    }

    #[test]
    fn same_numbered_screen_audio_and_topology_requests_do_not_clobber_each_other() {
        let mut state = State::default();
        state.apply(snapshot(1));
        let mut issue = |op, value| {
            state
                .resolve_device_request(1, op, value, super::Op::Setting(1, op, value), false)
                .unwrap()
        };
        let local = issue("light", 62);
        let audio = issue("audio.volume", 45);
        let remote = issue("layout.topo.light", 77);
        let input = issue("layout.topo.activate", 1);
        assert_eq!(state.pending.len(), 4);
        assert_eq!(state.light(state.screen(1).unwrap()), 62);
        assert_eq!(state.status_label(), "正在切换信号源…");
        for req in [audio, remote, local, input] {
            assert!(state.pending.values().any(|p| p.request == req.request));
            let mut ack = snapshot(1);
            ack.ack = req.request;
            ack.result = "ok".into();
            state.apply(ack);
            assert!(!state.pending.values().any(|p| p.request == req.request));
        }
        assert!(state.pending.is_empty());
    }
    #[test]
    fn overlapping_sliders_flush_once_per_target_in_wire_order() {
        use super::Op;
        let mut state = State::default();
        state.apply(snapshot(1));
        let mut issue = |kind, value| {
            let req = state
                .resolve_device_request(1, kind, value, Op::Setting(1, kind, value), false)
                .unwrap();
            (state.queue_flush(req), req.request)
        };
        let (screen, first) = issue("light", 60);
        let (audio, second) = issue("audio.volume", 40);
        let (remote, third) = issue("layout.topo.light", 20);
        assert!(issue("light", 65).0.is_none());
        let switch = state
            .resolve_device_request(
                1,
                "layout.topo.activate",
                1,
                Op::Setting(1, "layout.topo.activate", 1),
                false,
            )
            .unwrap();
        let mut last = switch.request;
        for (slot, id, op, value) in [
            (audio.unwrap(), second, "audio.volume", 40),
            (screen.unwrap(), first, "light", 65),
            (remote.unwrap(), third, "layout.topo.light", 20),
        ] {
            assert!(state.take_flush(slot, id + 100).is_none());
            let req = state.take_flush(slot, id).unwrap();
            assert_eq!((req.key, req.op, req.value), (1, op, value));
            assert!(req.request > last);
            last = req.request;
            assert!(state.take_flush(slot, id).is_none());
            state.timeout(slot, id);
            assert_eq!(state.pending_for(1, op).unwrap().request, req.request);
            let mut ack = snapshot(1);
            ack.ack = req.request;
            ack.result = "ok".into();
            state.apply(ack);
            assert!(state.pending_for(1, op).is_none());
        }
        assert!(state.queued.is_empty());
        assert_eq!(state.pending.len(), 1);
        assert!(state.pending_for(1, "layout.topo.activate").is_some());
    }
    #[test]
    fn audio_does_not_block_screen_but_screen_commands_still_serialize() {
        use super::Op;
        let mut state = State::default();
        state.apply(snapshot(1));
        state
            .resolve_device_request(
                1,
                "audio.volume",
                30,
                Op::Setting(1, "audio.volume", 30),
                false,
            )
            .unwrap();
        state
            .resolve_device_request(1, "input", 17, Op::QuickInput(1, 17), false)
            .unwrap();
        assert!(
            state
                .resolve_device_request(1, "light", 40, Op::Light(1, 40), false)
                .is_none()
        );
        assert_eq!(state.pending_for(1, "input").unwrap().value, 17);
        assert_eq!(state.pending_for(1, "audio.volume").unwrap().value, 30);
    }
    #[test]
    fn layout_topo_commands_bypass_screen_lookup_with_nonzero_key() {
        let mut state = State::default();
        // Empty displays list guarantees self.screen(key) is always None.
        state.apply(snapshot(0));
        assert!(state.snapshot.displays.is_empty());

        for (key, op, value) in [
            (1u32, "layout.topo.merge", 0u32),
            (0x4000_0001, "layout.topo.merge", 0),
            (0x4000_0002, "layout.topo.separate", 0),
            (10, "layout.topo.merge", 20),
            (10, "layout.topo.split", 0),
            (101, "layout.topo.wire", 1),
            (101, "layout.topo.wire", 0xFFFF),
            (101, "layout.topo.activate", 1),
            (101, "layout.topo.portLabel", 2),
            (10, "layout.topo.portAdd", 3),
            (101, "layout.topo.portRemove", 0),
        ] {
            let req = state
                .resolve_device_request(key, op, value, super::Op::Setting(key, op, value), false)
                .unwrap_or_else(|| panic!("{op} with key={key} should dispatch without screen"));
            assert_eq!(req.key, key);
            assert_eq!(req.op, op);
            assert_eq!(req.value, value);
            assert_eq!(state.pending_for(key, op).map(|r| r.op), Some(op));
        }

        // Non-layout, non-audio commands with unknown key are still rejected.
        assert!(
            state
                .resolve_device_request(999, "light", 50, super::Op::Light(999, 50), false)
                .is_none()
        );
        assert!(
            state
                .resolve_device_request(999, "power", 0, super::Op::Power(999, false), false)
                .is_none()
        );
    }

    #[test]
    fn snapshot_deserializes_with_and_without_layout_topology() {
        let legacy = r#"{
            "version": 1, "session": 9, "generation": 1, "displays": [],
            "overflow": false, "ack": 0, "result": "",
            "layout": {
                "tiles": [{"id": 1, "name": "Main", "host": 1, "x": 0, "y": 0, "w": 600, "h": 338}],
                "warp": true, "recommended": false, "active": false,
                "initiator": false, "available": true, "undo": false
            }
        }"#;
        let parsed_legacy: Snapshot = serde_json::from_str(legacy).unwrap();
        assert!(parsed_legacy.valid());
        assert!(parsed_legacy.layout.as_ref().unwrap().topology.is_none());

        let with_topo = r#"{
            "version": 1, "session": 9, "generation": 2, "displays": [],
            "overflow": false, "ack": 0, "result": "",
            "layout": {
                "tiles": [{"id": 1, "name": "Mi Monitor", "host": 1, "x": 0, "y": 0, "w": 336, "h": 597}],
                "warp": false, "recommended": false, "active": false,
                "initiator": false, "available": true, "undo": false,
                "topology": {
                    "monitors": [{
                        "id": 1, "name": "Mi Monitor", "pnp": "XMI27B3",
                        "week": 19, "year": 2025, "mmW": 336, "mmH": 597,
                        "pxW": 2160, "pxH": 3840, "portrait": true,
                        "builtin": false, "merged": false,
                        "suspectGroup": 1, "suspectHint": "同型号 · 2025W19 · DP/HDMI",
                        "ports": [{
                            "id": 101, "label": "DP", "kind": "dp", "host": 1,
                            "confirmed": false, "active": true, "detected": true,
                            "canActivate": true
                        }]
                    }],
                    "hosts": [
                        {"id": 0, "name": "Windows", "local": false, "online": true},
                        {"id": 1, "name": "Mac", "local": true, "online": true}
                    ],
                    "suspectCount": 1
                }
            }
        }"#;
        let parsed: Snapshot = serde_json::from_str(with_topo).unwrap();
        assert!(parsed.valid());
        let topo = parsed.layout.as_ref().unwrap().topology.as_ref().unwrap();
        assert_eq!(topo.suspect_count, 1);
        assert_eq!(topo.monitors.len(), 1);
        assert_eq!(topo.monitors[0].pnp, "XMI27B3");
        assert_eq!(topo.monitors[0].mm_w, 336);
        assert_eq!(topo.monitors[0].mm_h, 597);
        assert_eq!(topo.monitors[0].px_w, 2160);
        assert_eq!(topo.monitors[0].px_h, 3840);
        assert_eq!(topo.monitors[0].suspect_group, 1);
        assert_eq!(topo.monitors[0].ports[0].can_activate, true);
        assert_eq!(topo.hosts.len(), 2);
    }

    fn v27_topo_port(id: u32, host: i32, label: &str, active: bool) -> super::topology::TopoPort {
        super::topology::TopoPort {
            id,
            label: label.to_owned(),
            kind: "dp".to_owned(),
            host,
            confirmed: true,
            active,
            detected: true,
            can_activate: true,
        }
    }

    fn v27_topo_monitor(id: u32, name: &str) -> super::topology::TopoMonitor {
        super::topology::TopoMonitor {
            id,
            name: name.to_owned(),
            pnp: "XMI27B3".to_owned(),
            week: 19,
            year: 2025,
            mm_w: 597,
            mm_h: 336,
            px_w: 3840,
            px_h: 2160,
            portrait: false,
            builtin: false,
            merged: false,
            needs_active_choice: false,
            suspect_group: 0,
            suspect_hint: String::new(),
            hz: 144,
            display_key: id,
            off: false,
            offline: false,
            active_on_local: true,
            connected_locally: false,
            hardware_switch_kind: "smart".to_owned(),
            needs_smart_pairing: false,
            remote_light: -1,
            desktop_um: None,
            ports: vec![],
        }
    }

    fn v27_hosts() -> Vec<super::topology::TopoHost> {
        vec![
            super::topology::TopoHost {
                id: 0,
                name: "Windows".to_owned(),
                local: false,
                online: true,
            },
            super::topology::TopoHost {
                id: 1,
                name: "Mac".to_owned(),
                local: true,
                online: true,
            },
        ]
    }

    #[test]
    fn v27_subtitle_formatting_covers_hz_fallback_soft_off_and_offline() {
        let mut s = snapshot(1);
        s.displays[0].width = 2560;
        s.displays[0].height = 1440;
        s.displays[0].hz = 165;
        let local = &s.displays[0];
        let topo = super::topology::Topology {
            monitors: vec![],
            hosts: v27_hosts(),
            suspect_count: 0,
            undo_merge_id: 0,
        };

        let mut mon = v27_topo_monitor(1, "Mi Monitor");
        mon.px_w = 2880;
        mon.px_h = 5120;
        mon.hz = 120;
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, Some(local)),
            "2880 × 5120 · 120 Hz"
        );

        // hz == 0 and no local_screen => omit Hz
        mon.px_w = 3840;
        mon.px_h = 2160;
        mon.hz = 0;
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, None),
            "3840 × 2160"
        );

        // Missing topology pixels => fallback to local_screen.spec()
        mon.px_w = 0;
        mon.px_h = 0;
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, Some(local)),
            "2560 × 1440 · 165 Hz"
        );
        assert_eq!(super::format_topo_subtitle(&mon, &topo, None), "分辨率未知");

        // Soft-off without and with active port
        mon.off = true;
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, Some(local)),
            "已软关闭"
        );
        mon.ports = vec![v27_topo_port(101, 1, "USB-C", true)];
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, Some(local)),
            "已软关闭 · Mac · USB-C"
        );

        // Offline takes precedence
        mon.offline = true;
        assert_eq!(
            super::format_topo_subtitle(&mon, &topo, Some(local)),
            "未连接"
        );
    }

    #[test]
    fn v27_power_state_machine_handles_local_protected_remote_soft_off_and_offline() {
        use crate::model::Action::Device;
        use crate::panel::V27Power;

        let mut s = snapshot(2);
        s.displays[0].can_off = true;
        s.displays[1].can_off = false;

        let mut mon = v27_topo_monitor(1, "Mi Monitor");
        mon.display_key = 1;
        mon.active_on_local = true;
        assert_eq!(
            super::resolve_topo_power(&mon, Some(&s.displays[0])),
            V27Power::Off(Device(super::Op::Power(1, false)))
        );

        mon.display_key = 2;
        assert_eq!(
            super::resolve_topo_power(&mon, Some(&s.displays[1])),
            V27Power::Protected(Device(super::Op::Power(2, false)))
        );

        // Remote-only: active_on_local == false or display_key == 0
        mon.active_on_local = false;
        assert_eq!(
            super::resolve_topo_power(&mon, Some(&s.displays[0])),
            V27Power::RemoteOnly
        );
        mon.active_on_local = true;
        mon.display_key = 0;
        assert_eq!(super::resolve_topo_power(&mon, None), V27Power::RemoteOnly);

        // Soft-off => 1-click wake (or disabled if display_key == 0)
        mon.off = true;
        assert_eq!(super::resolve_topo_power(&mon, None), V27Power::Wake(None));
        mon.display_key = 1;
        assert_eq!(
            super::resolve_topo_power(&mon, Some(&s.displays[0])),
            V27Power::Wake(Some(Device(super::Op::Power(1, true))))
        );

        // Offline => re-detect
        mon.offline = true;
        assert_eq!(
            super::resolve_topo_power(&mon, Some(&s.displays[0])),
            V27Power::Redetect(Device(super::Op::Refresh))
        );
    }

    #[test]
    fn v27_routes_brightness_hints_and_unique_slider_ids() {
        use crate::model::Action::Device;
        use crate::panel::{V27Brightness, V27LightTarget, V27Routes, V27Shape, v27_body_hint};

        let mut snap = snapshot(4);
        snap.displays[0].light = 72;
        snap.displays[1].light = 48;
        snap.displays[1].detail.smart = true;
        snap.displays[1].detail.connected = true;
        snap.displays[2].light = 60;
        snap.displays[2].builtin = true;
        snap.displays[3].light = -1; // brightness unavailable

        let mut mon1 = v27_topo_monitor(10, "Mi Monitor");
        mon1.portrait = true;
        mon1.display_key = 1;
        mon1.merged = true;
        mon1.ports = vec![
            v27_topo_port(101, 1, "USB-C", true),
            v27_topo_port(102, 0, "DP 1", false),
        ];

        // Remote-displayed smart monitor still exposes brightness
        let mut mon2 = v27_topo_monitor(20, "Mi Monitor");
        mon2.display_key = 2;
        mon2.active_on_local = false;
        mon2.merged = true;
        mon2.ports = vec![
            v27_topo_port(201, 1, "HDMI 1", false),
            v27_topo_port(202, 0, "DP 1", true),
        ];

        // Builtin monitor hides routes and shows trailing host badge
        let mut mon3 = v27_topo_monitor(30, "内置显示器");
        mon3.builtin = true;
        mon3.display_key = 3;
        mon3.ports = vec![v27_topo_port(301, 1, "内置", true)];

        // External with 0 ports & unavailable brightness => combined hint
        let mut mon4 = v27_topo_monitor(40, "Limited");
        mon4.display_key = 4;
        mon4.ports = vec![];

        let topo = super::topology::Topology {
            monitors: vec![mon1, mon2, mon3, mon4],
            hosts: v27_hosts(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mut state = State::default();
        state.apply(snap);

        let cards: Vec<_> = topo
            .monitors
            .iter()
            .map(|m| super::build_topo_v27_card(&state, &topo, m, true, true))
            .collect();

        // Deduplicated names
        assert_eq!(cards[0].name, "Mi Monitor (1)");
        assert_eq!(cards[0].shape, V27Shape::Vertical);
        assert_eq!(cards[1].name, "Mi Monitor (2)");
        assert_eq!(cards[1].shape, V27Shape::Wide);
        assert_eq!(cards[2].name, "内置显示器");
        assert_eq!(cards[2].shape, V27Shape::Book);
        assert_eq!(cards[2].builtin_host.as_deref(), Some("Mac"));
        assert_eq!(cards[2].routes, V27Routes::Hidden);

        // Topology port single-click dispatches layout.topo.activate
        match &cards[0].routes {
            V27Routes::Switch(routes) => {
                assert_eq!(routes.len(), 2);
                assert!(routes[0].active);
                assert_eq!(routes[0].action, None);
                assert!(!routes[1].active);
                assert_eq!(
                    routes[1].action,
                    Some(Device(super::Op::Setting(102, "layout.topo.activate", 1)))
                );
            }
            other => panic!("expected switch routes, got {other:?}"),
        }

        // Unique lum-{mon.id} slider IDs and smart remote brightness
        assert_eq!(
            cards[0].brightness,
            V27Brightness::Available {
                slider_id: "lum-10".to_owned(),
                value: 72,
                target: V27LightTarget::Live(1),
            }
        );
        assert_eq!(
            cards[1].brightness,
            V27Brightness::Available {
                slider_id: "lum-20".to_owned(),
                value: 48,
                target: V27LightTarget::Live(2),
            }
        );
        assert_eq!(
            cards[2].brightness,
            V27Brightness::Available {
                slider_id: "lum-30".to_owned(),
                value: 60,
                target: V27LightTarget::Live(3),
            }
        );

        // Combined hint when ports empty and brightness unavailable
        assert_eq!(cards[3].routes, V27Routes::Unavailable);
        assert_eq!(cards[3].brightness, V27Brightness::Unavailable);
        assert_eq!(
            v27_body_hint(&cards[3].routes, &cards[3].brightness),
            Some("无可切换信号源 · 亮度暂不可用")
        );
    }

    #[test]
    fn quick_input_and_wake_bypass_confirm_while_soft_off_and_input_require_confirm() {
        let mut state = State::default();
        let mut snap = snapshot(2);
        snap.displays[0].can_off = true;
        snap.displays[0].writable = true;
        snap.displays[0].ports = vec![
            super::Port {
                code: 15,
                label: "DP 1".into(),
                host: 0,
            },
            super::Port {
                code: 17,
                label: "HDMI 1".into(),
                host: 1,
            },
        ];
        state.apply(snap);

        // QuickInput bypasses confirmation immediately
        let quick =
            state.resolve_device_request(1, "input", 17, super::Op::QuickInput(1, 17), false);
        assert!(quick.is_some());
        assert_eq!(quick.unwrap().op, "input");
        assert!(state.confirm.is_none());
        state.pending.clear();

        // Standard Op::Input still requires confirmation
        assert!(
            state
                .resolve_device_request(1, "input", 15, super::Op::Input(1, 15), false)
                .is_none()
        );
        assert_eq!(state.confirm, Some(super::Op::Input(1, 15)));
        state.confirm = None;

        // Soft-off Op::Power(_, false) requires confirmation
        assert!(
            state
                .resolve_device_request(1, "power", 0, super::Op::Power(1, false), false)
                .is_none()
        );
        assert_eq!(state.confirm, Some(super::Op::Power(1, false)));
        state.confirm = None;

        // Wake Op::Power(_, true) bypasses confirmation immediately
        let wake = state.resolve_device_request(1, "power", 1, super::Op::Power(1, true), false);
        assert!(wake.is_some());
        assert_eq!(wake.unwrap().op, "power");
        assert_eq!(wake.unwrap().value, 1);
        assert!(state.confirm.is_none());
    }

    #[test]
    fn v27_fallback_uses_physical_displays_when_topology_missing() {
        let mut snap = snapshot(3);
        snap.displays[0].name = "External".into();
        snap.displays[0].width = 2160;
        snap.displays[0].height = 3840;
        snap.displays[1].name = "MacBook".into();
        snap.displays[1].builtin = true;
        snap.displays[2].detail.kind = "virtual".into();

        let mut state = State::default();
        state.apply(snap);
        let cards: Vec<_> = state
            .quick_panels(true, true)
            .into_iter()
            .map(|item| item.card)
            .collect();
        assert_eq!(cards.len(), 2);
        assert_eq!(cards[0].name, "External");
        assert_eq!(cards[0].shape, crate::panel::V27Shape::Vertical);
        assert_eq!(cards[1].name, "MacBook");
        assert_eq!(cards[1].shape, crate::panel::V27Shape::Book);
    }

    fn snapshot_with_topology(
        displays: Vec<Screen>,
        monitors: Vec<super::topology::TopoMonitor>,
        hosts: Vec<super::topology::TopoHost>,
    ) -> Snapshot {
        let mut s = snapshot(0);
        s.displays = displays;
        let layout_json = r#"{
            "tiles": [],
            "warp": false,
            "recommended": false,
            "active": false,
            "initiator": false,
            "available": true,
            "undo": false
        }"#;
        let mut layout: super::arrangement::Layout = serde_json::from_str(layout_json).unwrap();
        layout.topology = Some(super::topology::Topology {
            monitors,
            hosts,
            suspect_count: 0,
            undo_merge_id: 0,
        });
        s.layout = Some(layout);
        s
    }

    #[test]
    fn select_topo_handles_local_bound_remote_only_and_invalid_ids() {
        let mut base = snapshot(2);
        base.displays[0].name = "External".into();
        base.displays[1].name = "Local Builtin".into();
        base.displays[1].builtin = true;

        let mut m_local = v27_topo_monitor(10, "External");
        m_local.display_key = 1;
        let mut m_builtin = v27_topo_monitor(20, "Local Builtin");
        m_builtin.builtin = true;
        m_builtin.display_key = 2;
        let mut m_remote = v27_topo_monitor(30, "Mac Builtin");
        m_remote.builtin = true;
        m_remote.display_key = 0;
        m_remote.active_on_local = false;
        m_remote.ports = vec![v27_topo_port(301, 1, "内置", true)];

        let mut state = State::default();
        state.apply(snapshot_with_topology(
            base.displays,
            vec![m_local, m_builtin, m_remote],
            v27_hosts(),
        ));
        assert_eq!(state.selected_topo, 10);
        assert_eq!(state.selected, 1);

        // Select remote-only monitor (display_key == 0): sets selected = 0, emits NO "select" request
        state.error = "previous error";
        assert!(state.select_topo_request(30).is_none());
        assert_eq!(state.selected_topo, 30);
        assert_eq!(state.selected, 0);
        assert_eq!(state.error, "");
        assert!(state.screen(state.selected).is_none());
        assert_eq!(state.editor_target(0), None);

        // Select local-bound external monitor: updates both selected_topo & selected, emits "select"
        let req = state
            .select_topo_request(10)
            .expect("external screen should emit select");
        assert_eq!(req.op, "select");
        assert_eq!(req.key, 1);
        assert_eq!(state.selected_topo, 10);
        assert_eq!(state.selected, 1);

        // Select local-bound builtin without preferences: updates both, does not emit "select"
        assert!(state.select_topo_request(20).is_none());
        assert_eq!(state.selected_topo, 20);
        assert_eq!(state.selected, 2);

        // Invalid monitor id: no-op
        assert!(state.select_topo_request(999).is_none());
        assert_eq!(state.selected_topo, 20);
        assert_eq!(state.selected, 2);
    }

    #[test]
    fn select_screen_syncs_selected_topo_for_bound_and_clears_for_catalogue_items() {
        let mut base = snapshot(3);
        base.displays[0].name = "Bound".into();
        base.displays[1].name = "Offline".into();
        base.displays[1].detail.kind = "offline".into();
        base.displays[2].name = "Virtual".into();
        base.displays[2].detail.kind = "virtual".into();

        let mut m_bound = v27_topo_monitor(10, "Bound");
        m_bound.display_key = 1;

        let mut state = State::default();
        state.apply(snapshot_with_topology(
            base.displays,
            vec![m_bound],
            v27_hosts(),
        ));
        assert_eq!(state.selected_topo, 10);
        assert_eq!(state.selected, 1);

        // Selecting catalogue offline entry clears selected_topo to 0
        let _ = state.select_screen_request(2);
        assert_eq!(state.selected, 2);
        assert_eq!(state.selected_topo, 0);

        // Selecting virtual entry keeps selected_topo == 0
        let _ = state.select_screen_request(3);
        assert_eq!(state.selected, 3);
        assert_eq!(state.selected_topo, 0);

        // Selecting bound local display restores selected_topo to 10
        let req = state
            .select_screen_request(1)
            .expect("bound external emits select");
        assert_eq!(req.key, 1);
        assert_eq!(state.selected, 1);
        assert_eq!(state.selected_topo, 10);
    }

    #[test]
    fn sleeping_local_display_precedes_remote_default_but_extras_remain_selectable() {
        let mut base = snapshot(2);
        base.displays[0].off = true;
        base.displays[1].detail.kind = "virtual".into();
        let mut remote = v27_topo_monitor(10, "Remote");
        remote.display_key = 0;
        remote.ports.clear();
        let mut local = v27_topo_monitor(20, "Sleeping");
        local.display_key = 1;
        local.off = true;
        let mut s = State::default();
        s.apply(snapshot_with_topology(
            base.displays,
            vec![remote, local],
            v27_hosts(),
        ));
        assert_eq!((s.selected_topo, s.selected), (20, 1));
        assert!(!s.selected_in_extras());
        s.select_topo_request(10);
        assert!(s.selected_in_extras());
        s.select_screen_request(2);
        assert!(s.selected_in_extras());
        s.select_screen_request(1);
        assert!(!s.selected_in_extras());
    }

    #[test]
    fn apply_preserves_remote_selection_and_follows_topology_fallback_order() {
        let mut base = snapshot(3);
        base.displays[0].off = true;
        base.displays[1].off = false;
        base.displays[2].detail.kind = "offline".into();

        let mut m_remote = v27_topo_monitor(10, "Mac Builtin");
        m_remote.builtin = true;
        m_remote.display_key = 0;
        m_remote.active_on_local = false;

        let mut m_local_off = v27_topo_monitor(20, "Sleeping");
        m_local_off.display_key = 1;
        m_local_off.off = true;

        let mut m_local_active = v27_topo_monitor(30, "Active");
        m_local_active.display_key = 2;

        let mut state = State::default();
        let snap1 = snapshot_with_topology(
            base.displays.clone(),
            vec![
                m_remote.clone(),
                m_local_off.clone(),
                m_local_active.clone(),
            ],
            v27_hosts(),
        );
        state.apply(snap1);

        // Initial default picks first local active TopoMonitor (id=30, display_key=2)
        assert_eq!(state.selected_topo, 30);
        assert_eq!(state.selected, 2);

        // Selecting remote-only monitor is preserved across subsequent snapshot updates
        state.select_topo_request(10);
        assert_eq!((state.selected_topo, state.selected), (10, 0));

        let mut snap2 = snapshot_with_topology(
            base.displays.clone(),
            vec![
                m_remote.clone(),
                m_local_off.clone(),
                m_local_active.clone(),
            ],
            v27_hosts(),
        );
        snap2.generation = 2;
        state.apply(snap2);
        assert_eq!((state.selected_topo, state.selected), (10, 0));

        // If selected remote monitor disappears, fallback chooses first local active TopoMonitor
        let mut snap3 = snapshot_with_topology(
            base.displays.clone(),
            vec![m_local_off.clone(), m_local_active.clone()],
            v27_hosts(),
        );
        snap3.generation = 3;
        state.apply(snap3);
        assert_eq!((state.selected_topo, state.selected), (30, 2));

        // If previous TopoMonitor disappears while its local screen stays in displays, preserve screen
        let mut snap4_orphan =
            snapshot_with_topology(base.displays.clone(), vec![m_remote.clone()], v27_hosts());
        snap4_orphan.generation = 4;
        state.apply(snap4_orphan);
        assert_eq!((state.selected_topo, state.selected), (0, 2));

        // If only remote monitor remains and previous selected screen is also gone, fallback to first TopoMonitor
        let mut snap4 = snapshot_with_topology(
            vec![base.displays[2].clone()],
            vec![m_remote.clone()],
            v27_hosts(),
        );
        snap4.generation = 5;
        state.apply(snap4);
        assert_eq!((state.selected_topo, state.selected), (10, 0));

        // If catalogue entry is selected while topology is non-empty, apply preserves it
        let _ = state.select_screen_request(3);
        assert_eq!((state.selected_topo, state.selected), (0, 3));
        let mut snap5 = snapshot_with_topology(
            base.displays.clone(),
            vec![m_remote, m_local_active],
            v27_hosts(),
        );
        snap5.generation = 6;
        state.apply(snap5);
        assert_eq!((state.selected_topo, state.selected), (0, 3));

        // When topology becomes empty, selected_topo resets to 0 and preserves valid screen
        let mut snap6 = snapshot(2);
        snap6.generation = 7;
        state.apply(snap6);
        assert_eq!(state.selected_topo, 0);
        assert_eq!(state.selected, 1);
    }

    #[test]
    fn manage_chooser_and_selection_classify_topo_catalogue_and_orphan_screens() {
        let mut base = snapshot(4);
        base.displays[0].name = "Bound".into();
        base.displays[1].name = "Orphan Physical".into();
        base.displays[2].name = "Offline Cat".into();
        base.displays[2].detail.kind = "offline".into();
        base.displays[3].name = "Virtual Cat".into();
        base.displays[3].detail.kind = "virtual".into();

        let mut m_bound = v27_topo_monitor(10, "Bound");
        m_bound.display_key = 1;
        let mut m_remote = v27_topo_monitor(20, "Mac Builtin");
        m_remote.builtin = true;
        m_remote.display_key = 0;
        m_remote.active_on_local = false;
        m_remote.ports = vec![v27_topo_port(201, 1, "内置", true)];

        let mut state = State::default();
        state.apply(snapshot_with_topology(
            base.displays,
            vec![m_bound, m_remote],
            v27_hosts(),
        ));

        let chooser = super::build_manage_chooser(&state);
        assert_eq!(
            chooser,
            vec![
                super::ManageChooserItem::Topo(10),
                super::ManageChooserItem::Topo(20),
                super::ManageChooserItem::Catalogue(3),
                super::ManageChooserItem::Catalogue(4),
                super::ManageChooserItem::OrphanPhysical(2),
            ]
        );

        assert_eq!(
            super::resolve_manage_selection(&state),
            super::ManageSelection::TopoLocal {
                mon_id: 10,
                screen_key: 1,
            }
        );

        state.select_topo_request(20);
        assert_eq!(
            super::resolve_manage_selection(&state),
            super::ManageSelection::TopoRemote { mon_id: 20 }
        );

        state.select_screen_request(3);
        assert_eq!(
            super::resolve_manage_selection(&state),
            super::ManageSelection::LocalScreen { screen_key: 3 }
        );

        state.select_screen_request(2);
        assert_eq!(
            super::resolve_manage_selection(&state),
            super::ManageSelection::LocalScreen { screen_key: 2 }
        );
    }

    #[test]
    fn topo_owner_host_brightness_status_and_info_rows_cover_all_states() {
        let hosts = v27_hosts();
        let topo = super::topology::Topology {
            monitors: vec![],
            hosts,
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mut mon = v27_topo_monitor(1, "Merged");
        mon.merged = true;
        mon.ports = vec![
            v27_topo_port(101, 0, "HDMI 1", false),
            v27_topo_port(102, 1, "USB-C", true),
        ];
        assert_eq!(super::topo_owner_host(&mon, &topo), (1, "Mac".to_owned()));

        mon.ports[0].active = true;
        mon.ports[1].active = false;
        assert_eq!(
            super::topo_owner_host(&mon, &topo),
            (0, "Windows".to_owned())
        );

        // Brightness status messages
        mon.active_on_local = true;
        mon.off = false;
        mon.offline = false;
        assert_eq!(super::topo_brightness_status(&mon), "亮度暂不可用");
        mon.active_on_local = false;
        assert_eq!(super::topo_brightness_status(&mon), "由对端电脑显示中");
        mon.off = true;
        assert_eq!(
            super::topo_brightness_status(&mon),
            "已关闭 · 唤醒后可调整亮度"
        );
        mon.offline = true;
        assert_eq!(super::topo_brightness_status(&mon), "设备离线");

        // Info rows prefer TopoMonitor fields and fall back to local Screen
        let mut local = snapshot(1).displays.pop().unwrap();
        local.width = 2560;
        local.height = 1440;
        local.hz = 165;
        local.mm_w = 597;
        local.mm_h = 336;

        let mut mon_empty = v27_topo_monitor(2, "Empty");
        mon_empty.px_w = 0;
        mon_empty.px_h = 0;
        mon_empty.hz = 0;
        mon_empty.mm_w = 0;
        mon_empty.mm_h = 0;
        assert_eq!(
            super::topo_info_rows(&mon_empty, Some(&local)),
            [
                ("分辨率", "2560 × 1440".to_owned()),
                ("刷新率", "165 Hz".to_owned()),
                ("物理尺寸", "597 × 336 mm".to_owned()),
            ]
        );
        assert_eq!(
            super::topo_info_rows(&mon_empty, None),
            [
                ("分辨率", "—".to_owned()),
                ("刷新率", "—".to_owned()),
                ("物理尺寸", "—".to_owned()),
            ]
        );
    }

    #[test]
    fn unpaired_smart_fallback_hides_brightness_when_off_host_or_soft_off_and_routes_respect_can_activate()
     {
        let mut s_unpaired = snapshot(1).displays.pop().unwrap();
        s_unpaired.key = 10;
        s_unpaired.light = 70;
        s_unpaired.off = false;
        s_unpaired.detail.smart = true;
        s_unpaired.detail.connected = false;

        let mut s_paired = s_unpaired.clone();
        s_paired.key = 11;
        s_paired.detail.connected = true;

        let mut snap = snapshot(1);
        snap.displays = vec![s_unpaired.clone(), s_paired.clone()];
        let mut state = State::default();
        state.apply(snap);

        // Unpaired smart monitor active locally -> Available
        let mut mon = v27_topo_monitor(1, "Unpaired Smart");
        mon.display_key = 10;
        mon.active_on_local = true;
        assert!(matches!(
            super::resolve_topo_brightness(&state, &mon, state.screen(10), true),
            crate::panel::V27Brightness::Available { value: 70, .. }
        ));

        // Unpaired smart monitor off-host -> Unavailable (local Gamma/Alpha cannot dim peer signal)
        mon.active_on_local = false;
        assert_eq!(
            super::resolve_topo_brightness(&state, &mon, state.screen(10), true),
            crate::panel::V27Brightness::Unavailable
        );

        // Unpaired smart monitor soft-off -> Unavailable
        let mut s_soft_off = s_unpaired.clone();
        s_soft_off.off = true;
        mon.active_on_local = true;
        assert_eq!(
            super::resolve_topo_brightness(&state, &mon, Some(&s_soft_off), true),
            crate::panel::V27Brightness::Unavailable
        );

        // Paired smart monitor (detail.connected == true) off-host -> still Available via BLE/ADB
        mon.display_key = 11;
        mon.active_on_local = false;
        assert!(matches!(
            super::resolve_topo_brightness(&state, &mon, state.screen(11), true),
            crate::panel::V27Brightness::Available { value: 70, .. }
        ));

        // resolve_topo_routes respects TopoPort.can_activate
        let topo = super::topology::Topology {
            monitors: vec![],
            hosts: v27_hosts(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mut p0 = v27_topo_port(201, 0, "DP", true);
        p0.can_activate = true;
        let mut p1 = v27_topo_port(202, 1, "USB-C", false);
        p1.can_activate = false;
        mon.ports = vec![p0, p1];
        match super::resolve_topo_routes(&mon, &topo) {
            crate::panel::V27Routes::Switch(items) => {
                assert_eq!(items.len(), 2);
                assert!(items[0].action.is_none());
                assert!(items[1].action.is_none());
            }
            other => panic!("expected Switch, got {other:?}"),
        }
    }

    #[test]
    fn overview_local_monitors_filters_remote_builtin_and_preserves_local_and_soft_off() {
        // 1. Clamshell Windows (host 0 = local Windows, host 1 = remote Mac):
        //    2 local Mi Monitors + 1 remote Mac builtin -> only the 2 Mi Monitors remain.
        let win_hosts = vec![
            super::topology::TopoHost {
                id: 0,
                name: "Windows".to_owned(),
                local: true,
                online: true,
            },
            super::topology::TopoHost {
                id: 1,
                name: "Mac".to_owned(),
                local: false,
                online: true,
            },
        ];
        let mut mi1 = v27_topo_monitor(1, "Mi Monitor");
        mi1.display_key = 101;
        mi1.ports = vec![
            v27_topo_port(11, 0, "DP 1", true),
            v27_topo_port(12, 1, "USB-C", false),
        ];
        let mut mi2 = v27_topo_monitor(2, "Mi Monitor");
        mi2.display_key = 102;
        mi2.ports = vec![v27_topo_port(21, 0, "HDMI 1", true)];
        let mut mac_builtin = v27_topo_monitor(3, "内置显示器");
        mac_builtin.builtin = true;
        mac_builtin.display_key = 0;
        mac_builtin.active_on_local = false;
        mac_builtin.ports = vec![v27_topo_port(31, 1, "内置", true)];

        let win_topo = super::topology::Topology {
            monitors: vec![mi1.clone(), mi2.clone(), mac_builtin.clone()],
            hosts: win_hosts.clone(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let win_local_ids: Vec<u32> = super::overview_local_monitors(&win_topo)
            .into_iter()
            .map(|m| m.id)
            .collect();
        assert_eq!(win_local_ids, vec![1, 2]);

        // 2. Open-lid Mac (host 1 = local Mac):
        //    Mac builtin + 2 Mi Monitors -> all 3 remain.
        let mut mac_builtin_local = mac_builtin.clone();
        mac_builtin_local.display_key = 203;
        mac_builtin_local.active_on_local = true;
        let mut mi2_mac = mi2.clone();
        mi2_mac.display_key = 202;
        mi2_mac.ports.push(v27_topo_port(22, 1, "USB-C", true));
        let mac_topo = super::topology::Topology {
            monitors: vec![mi1.clone(), mi2_mac, mac_builtin_local],
            hosts: v27_hosts(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mac_local_ids: Vec<u32> = super::overview_local_monitors(&mac_topo)
            .into_iter()
            .map(|m| m.id)
            .collect();
        assert_eq!(mac_local_ids, vec![1, 2, 3]);

        // 3. Soft-disconnected monitor (display_key == 0 with detected local port) and
        //    manually wired local port (display_key == 0, detected == false, host == local_host_id)
        //    stay in overview; unwired manual port (host == -1) + remote-only monitor is excluded.
        let mut soft_off_local = v27_topo_monitor(4, "Soft-Off Local");
        soft_off_local.display_key = 0;
        soft_off_local.off = true;
        soft_off_local.active_on_local = false;
        soft_off_local.ports = vec![v27_topo_port(41, 0, "DP 1", false)];

        let mut manual_wired_local = v27_topo_monitor(5, "Manual Wired Local");
        manual_wired_local.display_key = 0;
        manual_wired_local.active_on_local = false;
        let mut p_manual_wired = v27_topo_port(51, 0, "HDMI 2", false);
        p_manual_wired.detected = false;
        manual_wired_local.ports = vec![p_manual_wired, v27_topo_port(52, 1, "DP", true)];

        let mut remote_with_unwired_manual = v27_topo_monitor(6, "Remote With Unwired Port");
        remote_with_unwired_manual.display_key = 0;
        remote_with_unwired_manual.active_on_local = false;
        let mut p_unwired = v27_topo_port(61, -1, "HDMI 2", false);
        p_unwired.detected = false;
        remote_with_unwired_manual.ports = vec![p_unwired, v27_topo_port(62, 1, "DP", true)];

        let mixed_topo = super::topology::Topology {
            monitors: vec![
                soft_off_local,
                manual_wired_local,
                remote_with_unwired_manual,
                mac_builtin,
            ],
            hosts: win_hosts.clone(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mixed_ids: Vec<u32> = super::overview_local_monitors(&mixed_topo)
            .into_iter()
            .map(|m| m.id)
            .collect();
        assert_eq!(mixed_ids, vec![4, 5]);

        // 4. Empty monitors list is safe and returns empty without panic.
        let empty_topo = super::topology::Topology {
            monitors: vec![],
            hosts: win_hosts,
            suspect_count: 0,
            undo_merge_id: 0,
        };
        assert!(super::overview_local_monitors(&empty_topo).is_empty());
    }

    #[test]
    fn manage_chooser_preserves_all_topology_monitors_at_1_3_and_10_screens() {
        // Case 1: 1 monitor (remote-only)
        let mut m1 = v27_topo_monitor(1, "Solo Remote");
        m1.display_key = 0;
        m1.active_on_local = false;
        let mut s1 = State::default();
        s1.apply(snapshot_with_topology(vec![], vec![m1], v27_hosts()));
        assert_eq!(
            super::build_manage_chooser(&s1),
            vec![super::ManageChooserItem::Topo(1)]
        );

        // Case 2: 3 monitors (local + remote builtin + remote external) + offline/virtual entries
        let mut base3 = snapshot(3);
        base3.displays[1].detail.kind = "offline".into();
        base3.displays[2].detail.kind = "virtual".into();
        let mut tm1 = v27_topo_monitor(10, "Local");
        tm1.display_key = 1;
        let mut tm2 = v27_topo_monitor(20, "Remote Builtin");
        tm2.builtin = true;
        tm2.display_key = 0;
        tm2.active_on_local = false;
        let mut tm3 = v27_topo_monitor(30, "Remote External");
        tm3.display_key = 0;
        tm3.active_on_local = false;
        let mut s3 = State::default();
        s3.apply(snapshot_with_topology(
            base3.displays,
            vec![tm1, tm2, tm3],
            v27_hosts(),
        ));
        assert_eq!(
            super::build_manage_chooser(&s3),
            vec![
                super::ManageChooserItem::Topo(10),
                super::ManageChooserItem::Topo(20),
                super::ManageChooserItem::Topo(30),
                super::ManageChooserItem::Catalogue(2),
                super::ManageChooserItem::Catalogue(3),
            ]
        );

        // Case 3: 10 monitors (mix of local, remote builtin, remote external) + offline/virtual
        let mut base10 = snapshot(5);
        base10.displays[3].detail.kind = "offline".into();
        base10.displays[4].detail.kind = "virtual".into();
        let monitors10: Vec<_> = (1..=10u32)
            .map(|i| {
                let mut m = v27_topo_monitor(100 + i, &format!("Monitor {i}"));
                if i <= 3 {
                    m.display_key = i;
                } else {
                    m.display_key = 0;
                    m.active_on_local = false;
                    m.builtin = i == 4;
                }
                m
            })
            .collect();
        let mut s10 = State::default();
        s10.apply(snapshot_with_topology(
            base10.displays,
            monitors10,
            v27_hosts(),
        ));
        let chooser10 = super::build_manage_chooser(&s10);
        let expected10: Vec<_> = (1..=10u32)
            .map(|i| super::ManageChooserItem::Topo(100 + i))
            .chain([
                super::ManageChooserItem::Catalogue(4),
                super::ManageChooserItem::Catalogue(5),
            ])
            .collect();
        assert_eq!(chooser10, expected10);
    }

    #[test]
    fn smart_tools_entry_label_reflects_smart_and_paired_states() {
        assert_eq!(super::smart_tools_entry_label(false, false), None);
        assert_eq!(super::smart_tools_entry_label(false, true), None);
        assert_eq!(
            super::smart_tools_entry_label(true, false),
            Some("扫描与配对")
        );
        assert_eq!(
            super::smart_tools_entry_label(true, true),
            Some("连接与配对")
        );
    }

    #[test]
    fn switch_unavailable_routes_emit_targeted_toast_and_ack_error_is_silent() {
        use crate::model::Action;
        use crate::panel::V27Routes;

        assert_eq!(State::ack_error("switchUnavailable"), "");

        let topo = super::topology::Topology {
            monitors: vec![],
            hosts: v27_hosts(),
            suspect_count: 0,
            undo_merge_id: 0,
        };
        let mut mon = v27_topo_monitor(50, "Unpaired Smart");
        mon.hardware_switch_kind = "none".to_owned();
        mon.needs_smart_pairing = true;
        mon.ports = vec![
            v27_topo_port(501, 1, "USB-C", true),
            v27_topo_port(502, 0, "HDMI 1", false),
        ];

        match super::resolve_topo_routes(&mon, &topo) {
            V27Routes::Switch(items) => {
                assert_eq!(items[0].action, None);
                assert_eq!(
                    items[1].action,
                    Some(Action::Toast(super::SMART_PAIRING_SWITCH_HINT))
                );
            }
            other => panic!("expected Switch, got {other:?}"),
        }

        mon.needs_smart_pairing = false;
        match super::resolve_topo_routes(&mon, &topo) {
            V27Routes::Switch(items) => {
                assert_eq!(
                    items[1].action,
                    Some(Action::Toast(super::DDC_DISABLED_SWITCH_HINT))
                );
            }
            other => panic!("expected Switch, got {other:?}"),
        }
    }

    #[test]
    fn cross_host_brightness_uses_high_bit_handle_and_routes_to_topo_light() {
        use crate::panel::{V27Brightness, V27LightTarget};

        let mut state = State::default();
        state.apply(snapshot(1));

        let mut remote_mon = v27_topo_monitor(42, "Mac Builtin");
        remote_mon.display_key = 0;
        remote_mon.active_on_local = false;
        remote_mon.remote_light = 65;

        assert_eq!(
            super::resolve_topo_brightness(&state, &remote_mon, None, true),
            V27Brightness::Available {
                slider_id: "lum-42".to_owned(),
                value: 65,
                target: V27LightTarget::Live(0x8000_0000 | 42),
            }
        );

        let (key, kind, value) = State::translate_op_light(0x8000_0000 | 42, 78);
        assert_eq!((key, kind, value), (42, "layout.topo.light", 78));

        let req = state
            .resolve_device_request(
                key,
                kind,
                value,
                super::Op::Light(0x8000_0000 | 42, 78),
                false,
            )
            .expect("layout.topo.light must not require local screen key");
        assert_eq!(req.key, 42);
        assert_eq!(req.op, "layout.topo.light");
        assert_eq!(req.value, 78);
        assert_eq!(state.topo_remote_light(&remote_mon), 78);

        // Local light still uses normal key and "light" op
        assert_eq!(State::translate_op_light(7, 0), (7, "light", 1));

        // Offline or soft-off remote monitor must not expose remote slider
        remote_mon.off = true;
        assert_eq!(
            super::resolve_topo_brightness(&state, &remote_mon, None, true),
            V27Brightness::Unavailable
        );
        remote_mon.off = false;
        remote_mon.offline = true;
        assert_eq!(
            super::resolve_topo_brightness(&state, &remote_mon, None, true),
            V27Brightness::Unavailable
        );
    }

    #[test]
    fn ipc_projector_non_structural_updates_preserve_pending_slider_options_and_draft_while_reconnect_resets_cleanly() {
        use crate::ipc_adapter::projector::{EventApplyOutcome, IpcProjector};
        use midisplay_control::protocol::EventEnvelope;
        use midisplay_control::snapshot::{
            AudioSnapshot, AudioTrackSnapshot, CanonicalStateSnapshot, DisplaySnapshot,
            LayoutSnapshot, LayoutTileSnapshot, TransferItemSnapshot, TransferSnapshot,
        };
        use serde_json::json;

        let base = CanonicalStateSnapshot {
            host_id: "host:A1B2C3D4".into(),
            platform: "macos".into(),
            seq: 1,
            structural_rev: 1,
            displays: vec![DisplaySnapshot {
                id: "disp:uuid:MAIN-1".into(),
                name: "Mi 27".into(),
                kind: "smart".into(),
                is_physical: true,
                is_smart: true,
                is_online: true,
                is_connected: true,
                can_turn_off: true,
                width: 3840,
                height: 2160,
                refresh_rate_hz: 144,
                mm_w: 597,
                mm_h: 336,
                brightness: Some(50),
                ..Default::default()
            }],
            layout: Some(LayoutSnapshot {
                tiles: vec![LayoutTileSnapshot {
                    id: "disp:uuid:MAIN-1".into(),
                    name: "Mi 27".into(),
                    host_id: "host:A1B2C3D4".into(),
                    host_index: 1,
                    x_mm: 0,
                    y_mm: 0,
                    w_mm: 597,
                    h_mm: 336,
                }],
                ..Default::default()
            }),
            audio: Some(AudioSnapshot {
                outputs: vec![AudioTrackSnapshot {
                    id: "audio:spk:1".into(),
                    name: "Speaker".into(),
                    volume: 50,
                    ..Default::default()
                }],
                mic_level: 0.1,
                ..Default::default()
            }),
            transfer: TransferSnapshot {
                active: vec![TransferItemSnapshot {
                    id: "xfer:1".into(),
                    title: "big.bin".into(),
                    direction: "receive".into(),
                    state: "active".into(),
                    progress_percent: Some(10),
                    ..Default::default()
                }],
                ..Default::default()
            },
            ..Default::default()
        };

        let mut proj = IpcProjector::new(777);
        proj.apply_full_snapshot(base.clone(), false);
        let mut live_state = State::default();
        live_state.apply(proj.project(0, "").unwrap());

        let key = live_state.snapshot.displays[0].key;
        assert_eq!(live_state.snapshot.session, 777);
        assert_eq!(live_state.snapshot.generation, 1);

        // User actively drags brightness slider to 82 AND opens options popover.
        let req = live_state
            .resolve_device_request(key, "light", 82, super::Op::Light(key, 82), false)
            .expect("optimistic slider request");
        live_state.options = Some((key, None));
        assert_eq!(live_state.light(&live_state.snapshot.displays[0]), 82);

        // Flood of non-structural events (brightness readback, audio volume, mic meter, transfer progress, online).
        for (seq, topic, kind, payload) in [
            (2, "display", "display.brightness_changed", json!({"display_id": "disp:uuid:MAIN-1", "brightness": 55})),
            (3, "audio", "audio.volume_changed", json!({"target_id": "audio:spk:1", "volume": 68})),
            (4, "audio", "audio.mic_level", json!({"mic_level": 0.72})),
            (5, "transfer", "transfer.progress", json!({"transfer_id": "xfer:1", "progress_percent": 48})),
            (6, "display", "display.online_changed", json!({"display_id": "disp:uuid:MAIN-1", "online": true})),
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
            live_state.apply(proj.project(0, "").unwrap());

            // AGENTS.md §3.1 INVARIANT: generation stayed 1, PendingKey optimistic slider 82 & options popover NEVER reset!
            assert_eq!(live_state.snapshot.generation, 1, "generation changed on {kind}");
            assert!(live_state.pending.contains_key(&PendingKey::Screen(key)));
            assert_eq!(live_state.light(&live_state.snapshot.displays[0]), 82);
            assert_eq!(live_state.options, Some((key, None)));
        }

        // Ack matching request clears PendingKey cleanly without bumping generation or closing options!
        live_state.apply(proj.project(req.request, "ok").unwrap());
        assert_eq!(live_state.snapshot.generation, 1);
        assert!(!live_state.pending.contains_key(&PendingKey::Screen(key)));
        assert_eq!(live_state.options, Some((key, None)));

        // Reconnect keeps SAME session (so live::State::apply accepts it!) and increments generation to 2,
        // cleanly closing stale overlays.
        let mut reconnected = base.clone();
        reconnected.displays[0].brightness = Some(90);
        proj.mark_reconnected(reconnected);
        live_state.apply(proj.project(0, "").unwrap());
        assert_eq!(live_state.snapshot.session, 777);
        assert_eq!(live_state.snapshot.generation, 2);
        assert_eq!(live_state.options, None);
        assert_eq!(live_state.light(&live_state.snapshot.displays[0]), 90);
    }
}
