use super::*;
use crate::model::TopoMenu;
use std::collections::HashSet;

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct TopoPort {
    pub id: u32,
    pub label: String,
    pub kind: String,
    pub host: i32,
    pub confirmed: bool,
    pub active: bool,
    pub detected: bool,
    #[serde(rename = "canActivate", default)]
    pub can_activate: bool,
}

fn default_switch_kind() -> String {
    "none".to_owned()
}

fn default_remote_light() -> i32 {
    -1
}

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct TopoMonitor {
    pub id: u32,
    pub name: String,
    #[serde(default)]
    pub pnp: String,
    #[serde(default)]
    pub week: u32,
    #[serde(default)]
    pub year: u32,
    #[serde(rename = "mmW", default)]
    pub mm_w: u32,
    #[serde(rename = "mmH", default)]
    pub mm_h: u32,
    #[serde(rename = "pxW", default)]
    pub px_w: u32,
    #[serde(rename = "pxH", default)]
    pub px_h: u32,
    #[serde(default)]
    pub portrait: bool,
    #[serde(default)]
    pub builtin: bool,
    #[serde(default)]
    pub merged: bool,
    #[serde(rename = "needsActiveChoice", default)]
    pub needs_active_choice: bool,
    #[serde(rename = "suspectGroup", default)]
    pub suspect_group: u32,
    #[serde(rename = "suspectHint", default)]
    pub suspect_hint: String,
    #[serde(default)]
    pub(crate) hz: u32,
    #[serde(default, rename = "displayKey")]
    pub(crate) display_key: u32,
    #[serde(default)]
    pub(crate) off: bool,
    #[serde(default)]
    pub(crate) offline: bool,
    #[serde(default, rename = "activeOnLocal")]
    pub(crate) active_on_local: bool,
    /// Includes a saved local endpoint while the other source is selected.
    #[serde(default, rename = "connectedLocally")]
    pub(crate) connected_locally: bool,
    #[serde(rename = "hardwareSwitchKind", default = "default_switch_kind")]
    pub(crate) hardware_switch_kind: String,
    #[serde(rename = "needsSmartPairing", default)]
    pub(crate) needs_smart_pairing: bool,
    #[serde(rename = "remoteLight", default = "default_remote_light")]
    pub(crate) remote_light: i32,
    /// Calibrated x, y, width, height in micrometres. Available on V4 hosts.
    #[serde(rename = "desktopUm", default)]
    pub(crate) desktop_um: Option<[i32; 4]>,
    #[serde(default)]
    pub ports: Vec<TopoPort>,
}

impl TopoMonitor {
    pub(super) fn shared_rename_handle(&self) -> Option<u32> {
        (self.connected_locally
            && !self.builtin
            && self.display_key == 0
            && (1..super::TOPOLOGY_HANDLE_FLAG).contains(&self.id))
        .then_some(self.id | super::TOPOLOGY_HANDLE_FLAG)
    }

    pub(crate) fn has_hardware_switch(&self) -> bool {
        !self.hardware_switch_kind.is_empty() && self.hardware_switch_kind != "none"
    }
}

pub(crate) const PORT_LABEL_PRESETS: [(u32, &str); 6] = [
    (4, "改标为 HDMI 1"),
    (5, "改标为 HDMI 2"),
    (6, "改标为 DP 1"),
    (7, "改标为 DP 2"),
    (3, "改标为 USB-C"),
    (0, "自定义标签…"),
];

pub(crate) fn port_quick_activate_mode(mon: &TopoMonitor) -> u32 {
    if mon.has_hardware_switch() { 1 } else { 2 }
}

pub(crate) fn port_activate_menu_entries(mon: &TopoMonitor) -> &'static [(&'static str, u32)] {
    if mon.has_hardware_switch() {
        &[("切换信号至此接口", 1), ("仅标记为当前显示", 2)]
    } else {
        &[("标记为当前显示（仅校正归属）", 2)]
    }
}

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct TopoHost {
    pub id: u32,
    pub name: String,
    #[serde(default)]
    pub local: bool,
    #[serde(default)]
    pub online: bool,
}

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct Topology {
    #[serde(default)]
    pub(super) monitors: Vec<TopoMonitor>,
    #[serde(default)]
    pub(super) hosts: Vec<TopoHost>,
    #[serde(rename = "suspectCount", default)]
    pub suspect_count: u32,
    #[serde(rename = "undoMergeId", default)]
    pub undo_merge_id: u32,
}

impl Topology {
    pub(super) fn valid(&self) -> bool {
        if self.monitors.len() > 32 || self.hosts.len() > 4 {
            return false;
        }
        let mut host_ids = HashSet::new();
        if !self
            .hosts
            .iter()
            .all(|h| h.id <= 1 && host_ids.insert(h.id))
        {
            return false;
        }
        let mut mon_ids = HashSet::new();
        let mut port_ids = HashSet::new();
        for m in &self.monitors {
            if m.id == 0 || !mon_ids.insert(m.id) || m.ports.len() > 8 {
                return false;
            }
            for p in &m.ports {
                if p.id == 0 || !port_ids.insert(p.id) || !(-1..=1).contains(&p.host) {
                    return false;
                }
            }
        }
        true
    }
}

pub(crate) fn preview_topology() -> Topology {
    Topology {
        monitors: vec![
            TopoMonitor {
                id: 1,
                name: "Mi Monitor".to_owned(),
                pnp: "XMI27B3".to_owned(),
                week: 19,
                year: 2025,
                mm_w: 336,
                mm_h: 597,
                px_w: 2160,
                px_h: 3840,
                portrait: true,
                builtin: false,
                merged: false,
                needs_active_choice: false,
                suspect_group: 1,
                suspect_hint: "型号 XMI27B3 · 2025 年第 19 周 · 物理尺寸相同".to_owned(),
                hz: 120,
                display_key: if !cfg!(target_os = "windows") { 1 } else { 0 },
                off: false,
                offline: false,
                active_on_local: !cfg!(target_os = "windows"),
                connected_locally: false,
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
                desktop_um: None,
                ports: vec![TopoPort {
                    id: 101,
                    label: "DP".to_owned(),
                    kind: "dp".to_owned(),
                    host: 1,
                    confirmed: false,
                    active: true,
                    detected: true,
                    can_activate: true,
                }],
            },
            TopoMonitor {
                id: 2,
                name: "Mi Monitor".to_owned(),
                pnp: "XMI27B3".to_owned(),
                week: 19,
                year: 2025,
                mm_w: 336,
                mm_h: 597,
                px_w: 2160,
                px_h: 3840,
                portrait: true,
                builtin: false,
                merged: false,
                needs_active_choice: false,
                suspect_group: 1,
                suspect_hint: "型号 XMI27B3 · 2025 年第 19 周 · 物理尺寸相同".to_owned(),
                hz: 120,
                display_key: if cfg!(target_os = "windows") { 2 } else { 0 },
                off: false,
                offline: false,
                active_on_local: cfg!(target_os = "windows"),
                connected_locally: false,
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
                desktop_um: None,
                ports: vec![TopoPort {
                    id: 102,
                    label: "HDMI 1".to_owned(),
                    kind: "hdmi".to_owned(),
                    host: 0,
                    confirmed: false,
                    active: true,
                    detected: true,
                    can_activate: true,
                }],
            },
            TopoMonitor {
                id: 3,
                name: "Redmi 27U".to_owned(),
                pnp: "XMI27A1".to_owned(),
                week: 42,
                year: 2024,
                mm_w: 597,
                mm_h: 336,
                px_w: 3840,
                px_h: 2160,
                portrait: false,
                builtin: false,
                merged: true,
                needs_active_choice: false,
                suspect_group: 0,
                suspect_hint: String::new(),
                hz: 144,
                display_key: 3,
                off: false,
                offline: false,
                active_on_local: !cfg!(target_os = "windows"),
                connected_locally: false,
                hardware_switch_kind: "smart".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
                desktop_um: None,
                ports: vec![
                    TopoPort {
                        id: 103,
                        label: "HDMI 1".to_owned(),
                        kind: "hdmi".to_owned(),
                        host: 0,
                        confirmed: true,
                        active: false,
                        detected: true,
                        can_activate: true,
                    },
                    TopoPort {
                        id: 104,
                        label: "USB-C".to_owned(),
                        kind: "usbc".to_owned(),
                        host: 1,
                        confirmed: true,
                        active: true,
                        detected: true,
                        can_activate: true,
                    },
                ],
            },
            TopoMonitor {
                id: 4,
                name: "MacBook 内置屏".to_owned(),
                pnp: String::new(),
                week: 0,
                year: 0,
                mm_w: 302,
                mm_h: 196,
                px_w: 3024,
                px_h: 1964,
                portrait: false,
                builtin: true,
                merged: false,
                needs_active_choice: false,
                suspect_group: 0,
                suspect_hint: String::new(),
                hz: 120,
                display_key: if !cfg!(target_os = "windows") { 4 } else { 0 },
                off: false,
                offline: false,
                active_on_local: !cfg!(target_os = "windows"),
                connected_locally: false,
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
                desktop_um: None,
                ports: vec![TopoPort {
                    id: 105,
                    label: "内置".to_owned(),
                    kind: "other".to_owned(),
                    host: 1,
                    confirmed: true,
                    active: true,
                    detected: true,
                    can_activate: false,
                }],
            },
        ],
        hosts: vec![
            TopoHost {
                id: 0,
                name: "Windows".to_owned(),
                local: cfg!(target_os = "windows"),
                online: true,
            },
            TopoHost {
                id: 1,
                name: "Mac".to_owned(),
                local: !cfg!(target_os = "windows"),
                online: true,
            },
        ],
        suspect_count: 1,
        undo_merge_id: 0,
    }
}

fn topo_action(is_live: bool, key: u32, op: &'static str, value: u32) -> Action {
    if is_live {
        Device(Op::Setting(key, op, value))
    } else {
        Action::Toast("预览模式：连接真实设备后可执行拓扑操作")
    }
}

pub(crate) fn host_name_for(hosts: &[TopoHost], host_id: i32) -> Option<&str> {
    if host_id < 0 {
        return None;
    }
    hosts
        .iter()
        .find(|h| h.id == host_id as u32)
        .map(|h| h.name.as_str())
        .filter(|name| !name.is_empty())
}

fn find_port(topology: &Topology, port_id: u32) -> Option<(&TopoMonitor, &TopoPort)> {
    topology
        .monitors
        .iter()
        .find_map(|m| m.ports.iter().find(|p| p.id == port_id).map(|p| (m, p)))
}

fn find_monitor(topology: &Topology, mon_id: u32) -> Option<&TopoMonitor> {
    topology.monitors.iter().find(|m| m.id == mon_id)
}

fn menu_pos(e_pos: Point<Pixels>, window: &Window) -> (i32, i32) {
    let s = crate::layout::scale(window).max(0.01);
    (
        (f32::from(e_pos.x) / s).round() as i32,
        (f32::from(e_pos.y) / s).round() as i32,
    )
}

// The hosts reserve bit 30 for an exact pair saved at split time. One input
// may be missing from the OS, so don't manufacture an actionable second row.
fn is_split_prompt(mon: &TopoMonitor) -> bool {
    (0x4000_0000..0x8000_0000).contains(&mon.suspect_group)
        && !mon.suspect_hint.is_empty()
        && !mon.merged
        && !mon.builtin
}

fn suspect_evidence_text(mon: &TopoMonitor) -> String {
    if is_split_prompt(mon) {
        return mon.suspect_hint.clone();
    }
    if !mon.pnp.is_empty() && mon.year > 0 && mon.week > 0 {
        format!(
            "型号 {} · {} 年第 {} 周 · 物理尺寸相同",
            mon.pnp, mon.year, mon.week
        )
    } else if !mon.suspect_hint.is_empty() {
        mon.suspect_hint.clone()
    } else if !mon.pnp.is_empty() {
        format!("型号 {} · 物理尺寸相同", mon.pnp)
    } else {
        "物理尺寸与硬件特征相近".to_owned()
    }
}

fn ends_with_numeric_suffix(name: &str) -> bool {
    let Some(stem) = name.strip_suffix(')') else {
        return false;
    };
    let Some((_, digits)) = stem.rsplit_once(" (") else {
        return false;
    };
    !digits.is_empty() && digits.bytes().all(|b| b.is_ascii_digit())
}

pub(crate) fn display_monitor_name(monitors: &[TopoMonitor], target: &TopoMonitor) -> String {
    if ends_with_numeric_suffix(&target.name) {
        return target.name.clone();
    }
    let mut total = 0usize;
    let mut ordinal = 0usize;
    for m in monitors {
        if m.name == target.name {
            total += 1;
            if m.id == target.id && ordinal == 0 {
                ordinal = total;
            }
        }
    }
    if total > 1 && ordinal > 0 {
        format!("{} ({ordinal})", target.name)
    } else {
        target.name.clone()
    }
}

fn format_specs(mon: &TopoMonitor) -> (String, String) {
    let res = if mon.px_w > 0 && mon.px_h > 0 {
        format!("{} × {} px", mon.px_w, mon.px_h)
    } else {
        "分辨率未知".to_owned()
    };
    let diag = if mon.mm_w > 0 && mon.mm_h > 0 {
        format!("{:.1}″", (mon.mm_w as f32).hypot(mon.mm_h as f32) / 25.4)
    } else {
        "尺寸未知".to_owned()
    };
    (res, diag)
}

fn ph_scale(monitors: &[TopoMonitor]) -> f32 {
    let max_w = monitors
        .iter()
        .filter(|m| m.mm_w > 0 && m.mm_h > 0)
        .map(|m| m.mm_w)
        .max()
        .unwrap_or(1)
        .max(1) as f32;
    let max_h = monitors
        .iter()
        .filter(|m| m.mm_w > 0 && m.mm_h > 0)
        .map(|m| m.mm_h)
        .max()
        .unwrap_or(1)
        .max(1) as f32;
    (138.0 / max_w).min(92.0 / max_h)
}

#[derive(Debug, Clone, PartialEq)]
struct PanelArtLayout {
    width: f32,
    height: f32,
    radius: f32,
    caption: String,
}

fn panel_art_layout(mon: &TopoMonitor, unified_k: f32) -> Option<PanelArtLayout> {
    // Both native bridges send oriented dimensions. The common scale must
    // survive even very different aspect ratios, including slim portrait panels.
    let (width, height, caption) = if mon.mm_w > 0 && mon.mm_h > 0 {
        (
            mon.mm_w as f32 * unified_k,
            mon.mm_h as f32 * unified_k,
            format!("{} × {} mm", mon.mm_w, mon.mm_h),
        )
    } else if mon.px_w > 0 && mon.px_h > 0 {
        let k = (138.0 / mon.px_w as f32).min(92.0 / mon.px_h as f32);
        (
            mon.px_w as f32 * k,
            mon.px_h as f32 * k,
            "像素比例 · 估算".to_owned(),
        )
    } else {
        return None;
    };
    Some(PanelArtLayout {
        width,
        height,
        radius: 4.0_f32.min(width / 10.0).min(height / 10.0),
        caption,
    })
}

pub(crate) fn detected_ports(mon: &TopoMonitor) -> Vec<&TopoPort> {
    mon.ports.iter().filter(|p| p.detected).collect()
}

fn partition_monitors(
    monitors: &[TopoMonitor],
) -> (Vec<(u32, Vec<&TopoMonitor>)>, Vec<&TopoMonitor>) {
    let mut seen_groups = HashSet::new();
    let mut grouped_ids = HashSet::new();
    let mut suspect_groups = Vec::new();

    for m in monitors {
        if m.suspect_group > 0 && seen_groups.insert(m.suspect_group) {
            let members: Vec<&TopoMonitor> = monitors
                .iter()
                .filter(|x| x.suspect_group == m.suspect_group)
                .collect();
            if members.len() == 2 || (members.len() == 1 && is_split_prompt(m)) {
                for member in &members {
                    grouped_ids.insert(member.id);
                }
                suspect_groups.push((m.suspect_group, members));
            }
        }
    }

    let regular: Vec<&TopoMonitor> = monitors
        .iter()
        .filter(|m| !grouped_ids.contains(&m.id))
        .collect();
    (suspect_groups, regular)
}

fn merge_candidates<'a>(monitors: &'a [TopoMonitor], target: &TopoMonitor) -> Vec<&'a TopoMonitor> {
    let mut same_pnp = Vec::new();
    let mut others = Vec::new();
    for other in monitors {
        if other.id == target.id || other.builtin || other.merged {
            continue;
        }
        // Two different pending pairs must be resolved before rewiring them.
        if is_split_prompt(target)
            && is_split_prompt(other)
            && target.suspect_group != other.suspect_group
        {
            continue;
        }
        if !target.pnp.is_empty() && other.pnp == target.pnp {
            same_pnp.push(other);
        } else {
            others.push(other);
        }
    }
    same_pnp.extend(others);
    same_pnp
}

/// Column widths are shared by every row, including possible matches.
/// The host passes the content width inside the sheet's horizontal insets.
#[derive(Clone, Copy, Debug)]
struct TopologyColumns {
    art: f32,
    info: f32,
    gap: f32,
    socket: f32,
    wire: f32,
    stack_ports: bool,
    trailing_split: bool,
    show_current: bool,
}

impl TopologyColumns {
    const SPLIT: f32 = 102.;
    fn new(width: f32) -> Self {
        let wide = width >= 836.;
        let stack_ports = width < 576.;
        let trailing_split = wide || (stack_ports && width >= 376.);
        let art = if wide {
            (width * 0.14).clamp(108., 158.)
        } else if stack_ports {
            (width * 0.19).clamp(80., 104.)
        } else {
            104.
        };
        let info = (width * if wide { 0.26 } else { 0.30 }).max(158.);
        let gap = (width * 0.02).clamp(12., 32.);
        // Allow for insets on the outlined match group, even on regular rows.
        let available = width - 20.;
        let ports = if stack_ports {
            available
        } else {
            available
                - art
                - info
                - 2. * gap
                - if trailing_split {
                    Self::SPLIT + gap
                } else {
                    0.
                }
        };
        let show_current = wide && ports >= 332.;
        let socket = (width * 0.09).clamp(64., 100.);
        // The host name gets the remaining width, with room for two lines.
        let wire = (ports - socket - if show_current { 232. } else { 176. }).clamp(18., 150.);
        Self {
            art,
            info,
            gap,
            socket,
            wire,
            stack_ports,
            trailing_split,
            show_current,
        }
    }
}

fn current_input(mon: &TopoMonitor, port: &TopoPort) -> bool {
    port.active && !mon.needs_active_choice && !mon.off && !mon.offline
}

impl Kit {
    pub(crate) fn layout_tabs(&self) -> Div {
        let suspect_count = with(|s| s.topo().map_or(0, |t| t.suspect_count))
            .unwrap_or_else(|| preview_topology().suspect_count);
        let tab = |id: &str, symbol: &'static str, a: Action, label: &'static str, on: bool| {
            self.segment("layout-view", id, a, on)
                .flex_none()
                .h_full()
                .gap(ui(5.))
                .px(ui(12.))
                .rounded_full()
                .child(icon(symbol, 14.).text_color(if on { self.accent } else { self.sub }))
                .child(txt(label, 12.).font_weight(FontWeight::MEDIUM))
        };
        let overview = if self.m.page == 1 { Page(1) } else { Page(0) };
        self.track()
            .h(ui(34.))
            .flex_none()
            .child(tab(
                "layout-tab-overview",
                "grid",
                overview,
                "桌面总览",
                self.m.page <= 1,
            ))
            .child(
                tab(
                    "layout-tab-topo",
                    "topology",
                    Action::LayoutTab(1),
                    "连接拓扑",
                    self.m.page == 2 && self.m.layout_tab == 1,
                )
                .when(suspect_count > 0, |t| {
                    t.child(
                        bold(suspect_count.to_string(), 10.)
                            .px(ui(5.))
                            .rounded_full()
                            .bg(self.jade)
                            .text_color(rgb(0xffffff)),
                    )
                }),
            )
            .child(tab(
                "layout-tab-space",
                "layout",
                Action::LayoutTab(0),
                "空间排列",
                self.m.page == 2 && self.m.layout_tab == 0,
            ))
    }

    // Keep recovery reachable even when a missing link leaves no topology rows.
    fn topology_header(&self, count: usize, live: bool) -> Div {
        let mut header = row()
            .h(ui(34.))
            .gap(ui(10.))
            .child(bold("连接拓扑", 17.))
            .child(self.count(count));
        if cfg!(target_os = "macos")
            && live
            && let Some(action) = with(|s| s.rebuild_action(true)).flatten()
        {
            header = header.child(self.pill("重建显示拓扑", Device(action), "reset").ml_auto());
        }
        header
    }

    pub(super) fn topology_empty(&self) -> Div {
        self.sheet()
            .gap(ui(16.))
            .child(self.topology_header(0, true))
            .child(
                col()
                    .h(ui(300.))
                    .rounded(ui(19.))
                    .bg(self.pad)
                    .items_center()
                    .justify_center()
                    .gap(ui(12.))
                    .child(self.icon("topology", 32.).text_color(self.sub))
                    .child(bold("当前连接端暂未上报物理拓扑信息", 15.))
                    .child(
                        txt("升级或重新连接对端后，可在此查看显示器与接口连接。", 12.)
                            .text_color(self.sub),
                    )
                    .child(self.pill("切换到空间排列", Action::LayoutTab(0), "layout")),
            )
            .child(with(|s| self.live_status(s)).unwrap_or_else(div))
    }

    pub(crate) fn topology_view(&self, topology: &Topology, is_live: bool, card_w: f32) -> Div {
        let columns = TopologyColumns::new(card_w);
        let unified_k = ph_scale(&topology.monitors);
        let has_dual_active = topology
            .monitors
            .iter()
            .any(|m| m.merged && m.needs_active_choice);
        let (suspect_groups, regular_monitors) = partition_monitors(&topology.monitors);
        let mergeable_external_count = topology
            .monitors
            .iter()
            .filter(|m| !m.builtin && !m.merged)
            .count();

        let head = self
            .topology_header(topology.monitors.len(), is_live)
            .mb(ui(14.))
            .when(topology.undo_merge_id > 0, |r| {
                r.child(
                    act_plain(
                        "topo-undo-merge",
                        topo_action(is_live, topology.undo_merge_id, "layout.topo.split", 0),
                    )
                    .ml_auto()
                    .bg(self.surface(Finish::Primary))
                    .text_color(self.primary_ink())
                    .rounded_full()
                    .px(ui(12.))
                    .h(ui(28.))
                    .border_1()
                    .border_color(rgba(0))
                    .when_else(
                        self.m.soft,
                        |b| self.primary_action(b),
                        |b| b.hover(|s| s.opacity(0.86).border_color(self.sub)),
                    )
                    .child(txt("撤销合并", 12.).font_weight(FontWeight::MEDIUM)),
                )
            });

        let dual_active_banner = has_dual_active.then(|| {
            row()
                .bg(self.pad)
                .rounded(ui(12.))
                .border_1()
                .border_color(self.line)
                .px(ui(12.))
                .py(ui(8.))
                .mb(ui(10.))
                .child(
                    div()
                        .flex_1()
                        .min_w_0()
                        .text_size(ui(12.))
                        .line_height(ui(17.))
                        .text_color(self.ink)
                        .child("部分合并屏双端同时在线，请点击当前正在显示的接口确认归属（另一端将自动软断开）"),
                )
        });

        let mut sheet = self.sheet().child(head).children(dual_active_banner);

        if topology.monitors.is_empty() {
            sheet = sheet.child(
                col()
                    .h(ui(220.))
                    .rounded(ui(16.))
                    .bg(self.pad)
                    .items_center()
                    .justify_center()
                    .child(txt("暂无可显示的物理显示器", 14.).text_color(self.sub)),
            );
        } else {
            for (group_id, members) in suspect_groups {
                let evidence = suspect_evidence_text(members[0]);
                let question = if members.len() == 1 {
                    "这块屏幕和上次记录的是同一块吗？"
                } else {
                    "这两条记录是否来自同一块屏幕？"
                };
                let group_header = row()
                    .when(columns.stack_ports, |r| r.flex_col().items_start())
                    .justify_between()
                    .gap(ui(8.))
                    .px(ui(16.))
                    .py(ui(14.))
                    .bg(self.jade.opacity(if self.m.dark { 0.14 } else { 0.08 }))
                    .child(
                        col()
                            .when_else(columns.stack_ports, |d| d.w_full(), |d| d.flex_1())
                            .min_w_0()
                            .child(bold(question, 14.).text_color(self.ink).whitespace_normal())
                            .child(
                                txt(evidence, 12.)
                                    .text_color(self.sub)
                                    .mt(ui(2.))
                                    .whitespace_normal(),
                            ),
                    )
                    .child(
                        row()
                            .flex_none()
                            .gap(ui(8.))
                            .child(
                                act_plain(
                                    &format!("topo-sep-{group_id}"),
                                    topo_action(is_live, group_id, "layout.topo.separate", 0),
                                )
                                .bg(self.surface(Finish::Control))
                                .text_color(self.ink)
                                .border_1()
                                .border_color(self.line)
                                .rounded_full()
                                .px(ui(12.))
                                .h(ui(28.))
                                .when_else(
                                    self.m.soft,
                                    |b| self.pressable(b, false),
                                    |b| b.hover(|s| s.border_color(self.sub)),
                                )
                                .child(txt("两块屏幕", 12.).font_weight(FontWeight::MEDIUM)),
                            )
                            .child(
                                act_plain(
                                    &format!("topo-merge-{group_id}"),
                                    topo_action(is_live, group_id, "layout.topo.merge", 0),
                                )
                                .bg(self.surface(Finish::Primary))
                                .text_color(self.primary_ink())
                                .rounded_full()
                                .px(ui(12.))
                                .h(ui(28.))
                                .border_1()
                                .border_color(rgba(0))
                                .when_else(
                                    self.m.soft,
                                    |b| self.primary_action(b),
                                    |b| b.hover(|s| s.opacity(0.86).border_color(self.sub)),
                                )
                                .child(txt("合并为一块", 12.).font_weight(FontWeight::MEDIUM)),
                            ),
                    );

                let group_box = col()
                    .w_full()
                    .flex_none()
                    .rounded(ui(20.))
                    .border_1()
                    .border_color(self.jade)
                    .overflow_hidden()
                    .mb(ui(12.))
                    .child(group_header)
                    .child(
                        self.physical_monitor_list(&members, topology, unified_k, columns, is_live),
                    );

                sheet = sheet.child(group_box);
            }

            if !regular_monitors.is_empty() {
                sheet = sheet.child(self.physical_monitor_list(
                    &regular_monitors,
                    topology,
                    unified_k,
                    columns,
                    is_live,
                ));
            }
        }

        let footer = row()
            .border_t_1()
            .border_color(self.line)
            .pt(ui(14.))
            .w_full()
            .flex_wrap()
            .justify_between()
            .gap(ui(8.))
            .text_color(self.sub)
            .child(txt("点击接口切换当前显示，右键管理连接", 12.).whitespace_normal())
            .when(mergeable_external_count >= 2, |r| {
                r.child(txt("点击屏幕名称可合并", 12.))
            });

        sheet.child(footer).when(is_live, |d| {
            d.child(
                div()
                    .mt(ui(6.))
                    .child(with(|s| self.live_status(s)).unwrap_or_else(div)),
            )
        })
    }

    fn physical_monitor_list(
        &self,
        monitors: &[&TopoMonitor],
        topology: &Topology,
        unified_k: f32,
        columns: TopologyColumns,
        is_live: bool,
    ) -> Div {
        col().w_full().flex_none().children(
            monitors
                .iter()
                .map(|mon| self.physical_monitor_row(mon, topology, unified_k, columns, is_live)),
        )
    }

    fn physical_monitor_row(
        &self,
        mon: &TopoMonitor,
        topology: &Topology,
        unified_k: f32,
        columns: TopologyColumns,
        is_live: bool,
    ) -> Div {
        let mon_id = mon.id;
        let display_name = display_monitor_name(&topology.monitors, mon);
        let (res, diag) = format_specs(mon);
        let art = panel_art_layout(mon, unified_k);
        let ports = detected_ports(mon);

        let name = bold(display_name, 15.)
            .text_color(self.ink)
            .min_w_0()
            .whitespace_normal()
            .line_clamp(2)
            .text_ellipsis();
        let title_left: AnyElement = if !mon.builtin && !mon.merged {
            row()
                .id(("topo-mon", mon_id as usize))
                .focusable()
                .tab_stop(true)
                .cursor_pointer()
                .min_w_0()
                .rounded(ui(6.))
                .px(ui(4.))
                .mx(ui(-4.))
                .py(ui(1.))
                .border_1()
                .border_color(rgba(0))
                .focus_visible(|s| s.border_color(self.sub))
                .hover(|s| s.border_color(self.sub))
                .when_else(
                    self.m.soft,
                    |b| b.active(|s| s.bg(self.pad).shadow(self.shadow(true))),
                    |b| b.active(|s| s.opacity(0.68)),
                )
                .gap(ui(4.))
                .child(name)
                .child(icon("chevron-down", 12.).text_color(self.sub))
                .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                .on_click(move |e, window, cx| {
                    cx.stop_propagation();
                    let (x, y) = menu_pos(e.position(), window);
                    dispatch(Action::TopoMenu(Some(TopoMenu::Monitor(mon_id, x, y))));
                })
                .on_mouse_down(MouseButton::Right, move |e, window, cx| {
                    cx.stop_propagation();
                    let (x, y) = menu_pos(e.position, window);
                    dispatch(Action::TopoMenu(Some(TopoMenu::Monitor(mon_id, x, y))));
                })
                .into_any_element()
        } else {
            name.into_any_element()
        };
        let split = || {
            row()
                .w(ui(TopologyColumns::SPLIT))
                .flex_none()
                .when(mon.merged, |r| {
                    let id = format!("topo-split-{mon_id}");
                    r.child(
                        act_plain(&id, topo_action(is_live, mon_id, "layout.topo.split", 0))
                            .flex_none()
                            .rounded(ui(16.))
                            .when(!self.liquid(), |b| b.bg(self.pad))
                            .text_color(self.ink)
                            .px(ui(10.))
                            .py(ui(5.))
                            .border_1()
                            .border_color(rgba(0))
                            .when_else(
                                self.m.soft,
                                |b| self.pressable(b.bg(self.surface(Finish::Control)), false),
                                |b| {
                                    if self.liquid() {
                                        self.quiet_plate(&id, b, 16.)
                                    } else {
                                        b.hover(|s| s.border_color(self.sub))
                                    }
                                },
                            )
                            .child(txt("已合并 · 拆分", 12.).font_weight(FontWeight::MEDIUM)),
                    )
                })
        };

        let mut info = col()
            .min_w_0()
            .when_else(
                columns.stack_ports,
                |c| c.flex_1(),
                |c| c.w(ui(columns.info)).flex_none(),
            )
            .gap(ui(2.))
            .text_color(self.sub)
            .child(row().min_h(ui(26.)).child(title_left))
            .child(txt(format!("{res} · {diag}"), 12.).whitespace_normal());
        let scale = columns.art / 144.;
        let art_box = row()
            .w(ui(columns.art))
            .h(ui(98. * scale))
            .flex_none()
            .justify_center();
        let art_box = if let Some(panel) = art {
            info = info.child(txt(panel.caption, 12.).whitespace_normal());
            let radius = ui(panel.radius * scale);
            art_box.child(
                div()
                    .w(ui(panel.width * scale))
                    .h(ui(panel.height * scale))
                    .rounded(radius)
                    .border(ui(2.0_f32.min(panel.radius * scale)))
                    .border_color(rgb(0x19191b))
                    .overflow_hidden()
                    .when(!self.resizing, |d| {
                        d.shadow(vec![shade(2., 3., 0x00150f22)])
                    })
                    .child(
                        crate::kit::art(11)
                            .object_fit(ObjectFit::Cover)
                            .size_full()
                            .rounded(radius),
                    ),
            )
        } else {
            art_box.child(txt("未上报尺寸", 12.).text_color(self.sub))
        };
        if mon.merged && !columns.trailing_split {
            info = info.child(split());
        }
        let mut routes = col()
            .when_else(
                columns.stack_ports,
                |c| c.w_full().flex_none(),
                |c| c.flex_1(),
            )
            .min_w_0()
            .gap(ui(if self.m.soft { 10. } else { 7. }));
        if ports.is_empty() {
            routes = routes.child(txt("未读取到接口", 12.).text_color(self.sub));
        } else {
            for port in ports {
                routes = routes.child(self.physical_port_row(
                    mon,
                    port,
                    &topology.hosts,
                    columns,
                    is_live,
                ));
            }
        }

        let line = row()
            .w_full()
            .gap(ui(columns.gap))
            .child(art_box)
            .child(info);
        let mut item = col()
            .w_full()
            .flex_none()
            .border_t_1()
            .border_color(self.line)
            .px(ui(8.))
            .py(ui(if columns.stack_ports { 14. } else { 16. }));
        if columns.stack_ports {
            item = item
                .gap(ui(10.))
                .child(line.when(mon.merged && columns.trailing_split, |r| r.child(split())))
                .child(routes);
        } else {
            item = item.child(
                line.child(routes)
                    .when(columns.trailing_split, |r| r.child(split())),
            );
        }
        item
    }

    pub(super) fn connection_wire(&self, active: bool) -> Div {
        let color = if active { self.jade } else { self.sub };
        let end = || div().size(ui(5.)).rounded_full().bg(color);
        row()
            .w(ui(21.))
            .flex_none()
            .gap_0()
            .child(end())
            .child(div().flex_1().h(ui(2.)).bg(color.opacity(0.42)))
            .child(end())
    }

    // The host and wire only appear for a host actually present in the snapshot.
    fn physical_port_row(
        &self,
        mon: &TopoMonitor,
        port: &TopoPort,
        hosts: &[TopoHost],
        columns: TopologyColumns,
        is_live: bool,
    ) -> AnyElement {
        let host = host_name_for(hosts, port.host);
        let active = current_input(mon, port);
        let ink = if active { self.accent } else { self.ink };
        let label = host.unwrap_or(if port.active {
            "已连接"
        } else {
            "未连接"
        });
        let finish = if active {
            Finish::Highlight
        } else {
            Finish::Control
        };
        let socket = row()
            .w(ui(columns.socket))
            .flex_none()
            .justify_center()
            .h(ui(30.))
            .px(ui(4.))
            .rounded(ui(10.))
            .when(!self.m.soft, |d| d.bg(self.surface(finish)))
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
            .child(
                bold(port.label.clone(), 12.)
                    .max_w_full()
                    .text_center()
                    .whitespace_normal()
                    .line_height(ui(13.))
                    .line_clamp(2)
                    .text_ellipsis(),
            );
        let base = row()
            .w_full()
            .h(ui(38.))
            .flex_none()
            .px(ui(8.))
            .rounded(ui(11.))
            .gap(ui(8.))
            .text_color(ink)
            .when(self.m.soft, |r| r.bg(self.surface(finish)))
            .child(socket)
            .when(host.is_some(), |r| {
                r.child(self.connection_wire(active).w(ui(columns.wire)))
                    .child(self.logo(port.host as usize, 15.).text_color(ink))
            })
            .child(
                txt(label.to_owned(), 13.)
                    .font_weight(FontWeight::MEDIUM)
                    .min_w_0()
                    .flex_1()
                    .whitespace_normal()
                    .line_height(ui(16.))
                    .line_clamp(2)
                    .text_ellipsis()
                    .when(host.is_none() && !active, |d| d.text_color(self.sub)),
            )
            .when(active, |r| {
                r.child(icon("check", 14.).text_color(self.accent))
                    .when(columns.show_current, |r| {
                        r.child(txt("当前显示", 12.).flex_none())
                    })
            });

        if mon.builtin {
            return base.into_any_element();
        }

        let port_id = port.id;
        let unwired = port.host < 0;
        let can_quick_activate =
            !unwired && (!port.active || mon.needs_active_choice) && port.can_activate;
        let quick_activate_mode = port_quick_activate_mode(mon);

        base.id(("topo-port", port_id as usize))
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .border_1()
            .border_color(rgba(0))
            .focus_visible(|s| s.border_color(self.sub))
            .when_else(
                self.m.soft,
                |b| self.pressable(b, active),
                |b| {
                    if self.liquid() {
                        b.hover(|s| s.bg(self.surface(Finish::Highlight).opacity(0.48)))
                            .active(|s| s.bg(self.surface(Finish::Pressed)))
                    } else {
                        b.hover(|s| s.border_color(self.sub))
                            .active(|s| s.opacity(0.74))
                    }
                },
            )
            .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
            .on_click(move |e, window, cx| {
                cx.stop_propagation();
                if can_quick_activate {
                    dispatch(topo_action(
                        is_live,
                        port_id,
                        "layout.topo.activate",
                        quick_activate_mode,
                    ));
                } else {
                    let (x, y) = menu_pos(e.position(), window);
                    dispatch(Action::TopoMenu(Some(TopoMenu::Port(port_id, x, y))));
                }
            })
            .on_mouse_down(MouseButton::Right, move |e, window, cx| {
                cx.stop_propagation();
                let (x, y) = menu_pos(e.position, window);
                dispatch(Action::TopoMenu(Some(TopoMenu::Port(port_id, x, y))));
            })
            .into_any_element()
    }
}

fn menu_row(k: &Kit, id: &str, label: impl Into<SharedString>, action: Action) -> Stateful<Div> {
    row()
        .id(SharedString::from(id.to_owned()))
        .focusable()
        .tab_stop(true)
        .cursor_pointer()
        .w_full()
        .h(ui(32.))
        .flex_none()
        .px(ui(10.))
        .rounded(ui(9.))
        .justify_start()
        .focus_visible(|s| s.bg(k.pad))
        .when_else(
            k.liquid(),
            |b| {
                b.hover(|s| s.bg(k.surface(Finish::Highlight)))
                    .active(|s| s.bg(k.surface(Finish::Pressed)))
            },
            |b| b.hover(|s| s.bg(k.pad)),
        )
        .when(k.m.soft, |b| {
            b.active(|s| s.bg(k.surface(Finish::Highlight)).shadow(k.shadow(true)))
        })
        .child(txt(label, 12.).font_weight(FontWeight::MEDIUM).truncate())
        .on_click(move |_, _, cx| {
            cx.stop_propagation();
            dispatch(Action::TopoMenu(None));
            dispatch(action);
        })
}

pub(crate) fn menu_overlay(k: &Kit, window: &Window) -> Option<Stateful<Div>> {
    let menu = k.m.topo_menu?;
    let (live_topo, is_live) =
        match with(|s| s.snapshot.layout.as_ref().and_then(|l| l.topology.clone())) {
            Some(Some(t)) => (t, true),
            Some(None) => return None,
            None => (preview_topology(), false),
        };

    let (raw_x, raw_y, mut items): (f32, f32, Vec<AnyElement>) = match menu {
        TopoMenu::Monitor(mon_id, x, y) => {
            let mon = find_monitor(&live_topo, mon_id)?;
            if mon.builtin || mon.merged {
                return None;
            }
            let candidates = merge_candidates(&live_topo.monitors, mon);
            let mut items = Vec::new();
            if candidates.is_empty() {
                items.push(
                    row()
                        .h(ui(28.))
                        .px(ui(10.))
                        .child(txt("没有可合并的同型号屏幕", 11.).text_color(k.sub))
                        .into_any_element(),
                );
            } else {
                for other in candidates {
                    let other_name = display_monitor_name(&live_topo.monitors, other);
                    items.push(
                        menu_row(
                            k,
                            &format!("tm-merge-{mon_id}-{}", other.id),
                            format!("与 {other_name} 合并"),
                            topo_action(is_live, mon_id, "layout.topo.merge", other.id),
                        )
                        .into_any_element(),
                    );
                }
            }
            (x as f32, y as f32, items)
        }
        TopoMenu::Port(port_id, x, y) => {
            let (mon, port) = find_port(&live_topo, port_id)?;
            if mon.builtin {
                return None;
            }
            let mut items = Vec::new();
            if (!port.active || mon.needs_active_choice) && port.host >= 0 && port.can_activate {
                for &(label, mode) in port_activate_menu_entries(mon) {
                    items.push(
                        menu_row(
                            k,
                            &format!("tp-act-{port_id}-{mode}"),
                            label,
                            topo_action(is_live, port_id, "layout.topo.activate", mode),
                        )
                        .into_any_element(),
                    );
                }
            }
            if !port.confirmed && port.host >= 0 {
                let h_name = host_name_for(&live_topo.hosts, port.host).unwrap_or("当前电脑");
                items.push(
                    menu_row(
                        k,
                        &format!("tp-confirm-{port_id}"),
                        format!("确认连接到 {h_name}"),
                        topo_action(is_live, port_id, "layout.topo.wire", port.host as u32),
                    )
                    .into_any_element(),
                );
            }
            for h in &live_topo.hosts {
                if h.id as i32 != port.host {
                    items.push(
                        menu_row(
                            k,
                            &format!("tp-wire-{port_id}-{}", h.id),
                            format!("连接到 {}", h.name),
                            topo_action(is_live, port_id, "layout.topo.wire", h.id),
                        )
                        .into_any_element(),
                    );
                }
            }
            if !items.is_empty() {
                items.push(div().h(ui(1.)).bg(k.line).my(ui(3.)).into_any_element());
            }
            for (code, label) in PORT_LABEL_PRESETS {
                items.push(
                    menu_row(
                        k,
                        &format!("tp-lbl-{port_id}-{code}"),
                        label,
                        topo_action(is_live, port_id, "layout.topo.portLabel", code),
                    )
                    .into_any_element(),
                );
            }
            if port.host >= 0 {
                items.push(div().h(ui(1.)).bg(k.line).my(ui(3.)).into_any_element());
                items.push(
                    menu_row(
                        k,
                        &format!("tp-unwire-{port_id}"),
                        "断开连接",
                        topo_action(is_live, port_id, "layout.topo.wire", 0xFFFF),
                    )
                    .into_any_element(),
                );
            }
            (x as f32, y as f32, items)
        }
    };

    if items.is_empty() {
        return None;
    }

    let menu_w = 212.0;
    let est_h = (items.len() as f32) * 34.0 + 14.0;
    let scale = crate::layout::scale(window).max(0.01);
    let vp_w = f32::from(window.viewport_size().width) / scale;
    let vp_h = f32::from(window.viewport_size().height) / scale;
    let left = raw_x.clamp(12.0, (vp_w - menu_w - 12.0).max(12.0));
    let top = raw_y.clamp(12.0, (vp_h - est_h - 12.0).max(12.0));

    let mut card = col()
        .id("topo-menu-card")
        .absolute()
        .left(ui(left))
        .top(ui(top))
        .w(ui(menu_w))
        .max_h(ui((vp_h - 24.).max(46.)))
        .overflow_y_scroll()
        .rounded(ui(14.))
        .bg(k.surface(Finish::Popover))
        .border_1()
        .border_color(k.popup_edge())
        .p(ui(6.))
        .gap(ui(2.))
        .shadow(k.floating())
        .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
        .on_mouse_down(MouseButton::Right, |_, _, cx| cx.stop_propagation());
    for item in items.drain(..) {
        card = card.child(item);
    }

    Some(
        div()
            .id("topo-menu-backdrop")
            .absolute()
            .inset_0()
            .size_full()
            .occlude()
            .on_mouse_down(MouseButton::Left, |_, _, _| {
                dispatch(Action::TopoMenu(None))
            })
            .on_mouse_down(MouseButton::Right, |_, _, _| {
                dispatch(Action::TopoMenu(None))
            })
            .child(card),
    )
}

#[cfg(test)]
mod tests {
    use super::{
        TopoHost, TopoMonitor, TopoPort, Topology, detected_ports, display_monitor_name,
        format_specs, merge_candidates, panel_art_layout, partition_monitors, ph_scale,
        preview_topology, suspect_evidence_text,
    };

    fn sample_port(id: u32, host: i32) -> TopoPort {
        TopoPort {
            id,
            label: "DP".to_owned(),
            kind: "dp".to_owned(),
            host,
            confirmed: false,
            active: true,
            detected: true,
            can_activate: true,
        }
    }

    fn sample_monitor(id: u32, ports: Vec<TopoPort>) -> TopoMonitor {
        TopoMonitor {
            id,
            name: format!("Monitor {id}"),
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
            hardware_switch_kind: "none".to_owned(),
            needs_smart_pairing: false,
            remote_light: -1,
            desktop_um: None,
            ports,
        }
    }

    fn sample_topology() -> Topology {
        Topology {
            monitors: vec![sample_monitor(1, vec![sample_port(101, 1)])],
            hosts: vec![
                TopoHost {
                    id: 0,
                    name: "Windows".to_owned(),
                    local: false,
                    online: true,
                },
                TopoHost {
                    id: 1,
                    name: "Mac".to_owned(),
                    local: true,
                    online: true,
                },
            ],
            suspect_count: 0,
            undo_merge_id: 0,
        }
    }

    #[test]
    fn preview_topology_matches_prototype_and_is_valid() {
        let t = preview_topology();
        assert!(t.valid());
        assert_eq!(t.monitors.len(), 4);
        assert_eq!(t.suspect_count, 1);
        assert_eq!(t.undo_merge_id, 0);
        assert_eq!(t.hosts.len(), 2);
        assert_eq!(t.monitors[0].ports[0].label, "DP");
        assert_eq!(t.monitors[1].ports[0].label, "HDMI 1");
        assert!(t.monitors[2].merged);
        assert!(t.monitors[3].builtin);

        let (groups, regular) = partition_monitors(&t.monitors);
        assert_eq!(groups.len(), 1);
        assert_eq!(groups[0].0, 1);
        assert_eq!(groups[0].1.len(), 2);
        assert_eq!(regular.len(), 2);
    }

    #[test]
    fn pending_split_keeps_distinct_prompts_without_creating_live_inputs() {
        let mut t = preview_topology();
        for (index, m) in t.monitors[..2].iter_mut().enumerate() {
            m.suspect_group = 0x4000_0301 + index as u32;
            m.suspect_hint = "上次连接 · 主机 · DP（当前未上报）".to_owned();
            m.ports.truncate(1);
        }
        let (groups, rest) = partition_monitors(&t.monitors);
        assert_eq!(groups.len(), 2);
        assert_eq!(rest.len(), 2);
        assert!(merge_candidates(&t.monitors[..2], &t.monitors[0]).is_empty());
        for (_, members) in groups {
            assert_eq!(members.len(), 1);
            assert_eq!(suspect_evidence_text(members[0]), members[0].suspect_hint);
            assert_eq!(detected_ports(members[0]).len(), 1);
        }
        t.monitors[0].suspect_group = 3;
        t.monitors[1].suspect_hint.clear();
        assert!(partition_monitors(&t.monitors).0.is_empty());
    }

    #[test]
    fn topology_validates_contract_bounds() {
        assert!(sample_topology().valid());

        let mut t = sample_topology();
        t.monitors = (1..=33).map(|id| sample_monitor(id, vec![])).collect();
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors[0].id = 0;
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors
            .push(sample_monitor(1, vec![sample_port(102, 0)]));
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors[0].ports = (1..=9).map(|id| sample_port(id, 0)).collect();
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors
            .push(sample_monitor(2, vec![sample_port(101, 0)]));
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors[0].ports[0].id = 0;
        assert!(!t.valid());

        for valid_host in [-1, 0, 1] {
            let mut t = sample_topology();
            t.monitors[0].ports[0].host = valid_host;
            assert!(t.valid());
        }
        for bad_host in [-2, 2] {
            let mut t = sample_topology();
            t.monitors[0].ports[0].host = bad_host;
            assert!(!t.valid());
        }

        let mut t = sample_topology();
        t.hosts[0].id = 2;
        assert!(!t.valid());

        let mut t = sample_topology();
        t.hosts.push(TopoHost {
            id: 0,
            name: "Dup".to_owned(),
            local: false,
            online: true,
        });
        assert!(!t.valid());

        let mut t = sample_topology();
        t.hosts = (0..5)
            .map(|id| TopoHost {
                id,
                name: format!("H{id}"),
                local: false,
                online: true,
            })
            .collect();
        assert!(!t.valid());
    }

    #[test]
    fn ph_scale_unifies_portrait_landscape_builtin_and_ultrawide() {
        let mut portrait = sample_monitor(1, vec![]);
        portrait.mm_w = 336;
        portrait.mm_h = 597;
        let mut landscape = sample_monitor(2, vec![]);
        landscape.mm_w = 597;
        landscape.mm_h = 336;
        let mut builtin = sample_monitor(3, vec![]);
        builtin.mm_w = 302;
        builtin.mm_h = 196;
        builtin.builtin = true;

        let k = ph_scale(&[portrait.clone(), landscape.clone(), builtin.clone()]);
        assert!((k - (92.0 / 597.0)).abs() < 1e-5, "got {k}");

        let p_art = panel_art_layout(&portrait, k).unwrap();
        let l_art = panel_art_layout(&landscape, k).unwrap();
        let b_art = panel_art_layout(&builtin, k).unwrap();
        assert!(p_art.height > p_art.width);
        assert!(l_art.width > l_art.height);
        assert!((p_art.height - l_art.width).abs() < 0.05);
        assert!(b_art.width < l_art.width && b_art.height < p_art.height);

        let mut ultrawide = sample_monitor(4, vec![]);
        ultrawide.mm_w = 1192;
        ultrawide.mm_h = 335;
        let k_uw = ph_scale(&[portrait, ultrawide.clone()]);
        assert!((k_uw - (138.0 / 1192.0)).abs() < 1e-5, "got {k_uw}");
        let uw_art = panel_art_layout(&ultrawide, k_uw).unwrap();
        assert!((uw_art.width - 138.0).abs() < 0.05);
    }

    #[test]
    fn topology_columns_leave_room_for_the_host_at_every_width() {
        use super::TopologyColumns;
        let narrow = TopologyColumns::new(320.);
        assert!(narrow.stack_ports && !narrow.trailing_split);
        let medium = TopologyColumns::new(680.);
        assert!(!medium.stack_ports && !medium.trailing_split);
        let wide = TopologyColumns::new(1060.);
        assert!(!wide.stack_ports && wide.trailing_split && wide.show_current);

        for width in 272..=2400 {
            let c = TopologyColumns::new(width as f32);
            let available = width as f32 - 20.;
            let split = if c.trailing_split {
                TopologyColumns::SPLIT + c.gap
            } else {
                0.
            };
            let ports = if c.stack_ports {
                assert!(available - c.art - c.gap - split >= 145.);
                available
            } else {
                available - c.art - c.info - 2. * c.gap - split
            };
            // The widest route includes horizontal padding and borders,
            // four gaps, a host icon, a checkmark and optional status.
            let host = ports
                - c.socket
                - c.wire
                - 18.
                - 32.
                - 15.
                - 14.
                - if c.show_current { 56. } else { 0. };
            assert!(host >= 88., "at {width} only {host} left for host name");
        }
    }

    #[test]
    fn thumbnail_scale_is_shared_even_for_small_and_square_panels() {
        let mut strip = sample_monitor(1, vec![]);
        strip.mm_w = 72;
        strip.mm_h = 420;
        let mut square = sample_monitor(2, vec![]);
        square.mm_w = 1200;
        square.mm_h = 1200;
        let screens = [strip, square];
        let k = ph_scale(&screens);
        let strip = panel_art_layout(&screens[0], k).unwrap();
        let square = panel_art_layout(&screens[1], k).unwrap();
        assert!((square.width - square.height).abs() < 0.001);
        assert!((strip.width / square.width - 72. / 1200.).abs() < 0.001);
        assert!((strip.height / strip.width - 420. / 72.).abs() < 0.001);
    }

    #[test]
    fn topology_never_marks_an_unresolved_or_disconnected_input_current() {
        let port = sample_port(1, 0);
        let mut mon = sample_monitor(1, vec![port.clone()]);
        assert!(super::current_input(&mon, &port));
        mon.needs_active_choice = true;
        assert!(!super::current_input(&mon, &port));
        mon.needs_active_choice = false;
        mon.off = true;
        assert!(!super::current_input(&mon, &port));
        mon.off = false;
        mon.offline = true;
        assert!(!super::current_input(&mon, &port));
    }

    #[test]
    fn panel_art_layout_handles_mm_pixel_fallback_and_missing() {
        let mut with_mm = sample_monitor(1, vec![]);
        with_mm.mm_w = 597;
        with_mm.mm_h = 336;
        let k = ph_scale(&[with_mm.clone()]);
        let art = panel_art_layout(&with_mm, k).unwrap();
        assert_eq!(art.caption, "597 × 336 mm");
        assert!(art.width <= 138.01 && art.height <= 92.01);

        let mut px_only = sample_monitor(2, vec![]);
        px_only.mm_w = 0;
        px_only.mm_h = 0;
        px_only.px_w = 2160;
        px_only.px_h = 3840;
        let art_px = panel_art_layout(&px_only, k).unwrap();
        assert_eq!(art_px.caption, "像素比例 · 估算");
        assert!((art_px.height - 92.0).abs() < 0.05);
        assert!(art_px.width < art_px.height);

        let mut missing = sample_monitor(3, vec![]);
        missing.mm_w = 0;
        missing.mm_h = 0;
        missing.px_w = 0;
        missing.px_h = 0;
        assert!(panel_art_layout(&missing, k).is_none());
    }

    #[test]
    fn format_specs_handles_valid_and_missing_dimensions() {
        let mut portrait = sample_monitor(1, vec![]);
        portrait.px_w = 2160;
        portrait.px_h = 3840;
        portrait.mm_w = 336;
        portrait.mm_h = 597;
        assert_eq!(
            format_specs(&portrait),
            ("2160 × 3840 px".to_owned(), "27.0″".to_owned())
        );

        let mut no_px = portrait.clone();
        no_px.px_w = 0;
        no_px.px_h = 0;
        assert_eq!(
            format_specs(&no_px),
            ("分辨率未知".to_owned(), "27.0″".to_owned())
        );

        let mut no_mm = portrait;
        no_mm.mm_w = 0;
        no_mm.mm_h = 0;
        assert_eq!(
            format_specs(&no_mm),
            ("2160 × 3840 px".to_owned(), "尺寸未知".to_owned())
        );
    }

    #[test]
    fn gpui_decodes_the_same_panorama_on_desktop_and_topology() {
        let png = include_bytes!("../../assets/panorama.png").to_vec();
        let decoded = gpui::Image::from_bytes(gpui::ImageFormat::Png, png)
            .to_image_data(gpui::SvgRenderer::new(std::sync::Arc::new(())))
            .expect("gpui PNG decoder must accept the panorama");
        let sz = decoded.size(0);
        assert_eq!((sz.width.0, sz.height.0), (2000, 920));
    }

    #[test]
    fn display_monitor_name_deduplicates_only_when_needed() {
        let mut m1 = sample_monitor(1, vec![]);
        m1.name = "Mi Monitor".to_owned();
        let mut m2 = sample_monitor(2, vec![]);
        m2.name = "Mi Monitor".to_owned();
        let mut m3 = sample_monitor(3, vec![]);
        m3.name = "Redmi 27U".to_owned();
        let mut m4 = sample_monitor(4, vec![]);
        m4.name = "Dell U2723QE (1)".to_owned();
        let mut m5 = sample_monitor(5, vec![]);
        m5.name = "Dell U2723QE (1)".to_owned();

        let all = vec![m1.clone(), m2.clone(), m3.clone(), m4.clone(), m5.clone()];
        assert_eq!(display_monitor_name(&all, &m1), "Mi Monitor (1)");
        assert_eq!(display_monitor_name(&all, &m2), "Mi Monitor (2)");
        assert_eq!(display_monitor_name(&all, &m3), "Redmi 27U");
        assert_eq!(display_monitor_name(&all, &m4), "Dell U2723QE (1)");
        assert_eq!(display_monitor_name(&all, &m5), "Dell U2723QE (1)");
    }

    #[test]
    fn display_monitor_name_preserves_canonical_numbered_names_without_double_suffix() {
        let mut m1 = sample_monitor(1, vec![]);
        m1.name = "Mi Monitor (1)".to_owned();
        let mut m2 = sample_monitor(2, vec![]);
        m2.name = "Mi Monitor (2)".to_owned();
        let all = vec![m1.clone(), m2.clone()];

        assert_eq!(display_monitor_name(&all, &m1), "Mi Monitor (1)");
        assert_eq!(display_monitor_name(&all, &m2), "Mi Monitor (2)");
    }

    #[test]
    fn detected_ports_excludes_undetected_entries() {
        let mut p1 = sample_port(101, 1);
        p1.detected = true;
        let mut p2 = sample_port(102, 0);
        p2.detected = false;
        let mut p3 = sample_port(103, -1);
        p3.detected = true;
        let mon = sample_monitor(1, vec![p1, p2, p3]);
        let visible = detected_ports(&mon);
        assert_eq!(visible.len(), 2);
        assert_eq!(visible[0].id, 101);
        assert_eq!(visible[1].id, 103);
    }

    #[test]
    fn topology_json_deserializes_undo_merge_id_and_needs_active_choice() {
        let omitted: Topology = serde_json::from_str(r#"{"monitors":[],"hosts":[]}"#)
            .expect("deserialize without undoMergeId");
        assert_eq!(omitted.undo_merge_id, 0);

        let present: Topology = serde_json::from_str(
            r#"{
                "monitors":[
                    {"id":3,"name":"Redmi 27U","merged":true,"needsActiveChoice":true},
                    {"id":4,"name":"Other"}
                ],
                "hosts":[],
                "suspectCount":0,
                "undoMergeId":3
            }"#,
        )
        .expect("deserialize with undoMergeId and needsActiveChoice");
        assert_eq!(present.undo_merge_id, 3);
        assert!(present.monitors[0].needs_active_choice);
        assert!(!present.monitors[1].needs_active_choice);
    }

    #[test]
    fn suspect_evidence_text_formats_all_fallbacks() {
        let mut m = sample_monitor(1, vec![]);
        m.pnp = "XMI27B3".to_owned();
        m.year = 2025;
        m.week = 19;
        m.suspect_hint = "fallback hint".to_owned();
        assert_eq!(
            suspect_evidence_text(&m),
            "型号 XMI27B3 · 2025 年第 19 周 · 物理尺寸相同"
        );

        m.week = 0;
        assert_eq!(suspect_evidence_text(&m), "fallback hint");

        m.suspect_hint.clear();
        assert_eq!(suspect_evidence_text(&m), "型号 XMI27B3 · 物理尺寸相同");

        m.pnp.clear();
        assert_eq!(suspect_evidence_text(&m), "物理尺寸与硬件特征相近");
    }

    #[test]
    fn merge_candidates_prioritize_same_pnp_and_skip_builtin_or_merged() {
        let mut a = sample_monitor(1, vec![]);
        a.pnp = "XMI27B3".to_owned();
        let mut diff_pnp = sample_monitor(2, vec![]);
        diff_pnp.pnp = "DEL4100".to_owned();
        let mut same_pnp = sample_monitor(3, vec![]);
        same_pnp.pnp = "XMI27B3".to_owned();
        let mut merged = sample_monitor(4, vec![]);
        merged.merged = true;
        let mut builtin = sample_monitor(5, vec![]);
        builtin.builtin = true;

        let all = vec![a.clone(), diff_pnp, same_pnp, merged, builtin];
        let ids: Vec<u32> = merge_candidates(&all, &a)
            .into_iter()
            .map(|m| m.id)
            .collect();
        assert_eq!(ids, vec![3, 2]);
    }

    #[test]
    fn topo_monitor_deserializes_v27_fields_and_defaults_when_omitted() {
        let omitted: TopoMonitor = serde_json::from_str(r#"{"id":1,"name":"Legacy"}"#)
            .expect("legacy TopoMonitor without v27 fields must deserialize");
        assert_eq!(omitted.hz, 0);
        assert_eq!(omitted.display_key, 0);
        assert!(!omitted.off);
        assert!(!omitted.offline);
        assert!(!omitted.active_on_local);

        let full: TopoMonitor = serde_json::from_str(
            r#"{
                "id": 2,
                "name": "Mi Monitor",
                "pxW": 2880,
                "pxH": 5120,
                "hz": 120,
                "displayKey": 42,
                "off": true,
                "offline": false,
                "activeOnLocal": true
            }"#,
        )
        .expect("TopoMonitor with v27 fields must deserialize");
        assert_eq!(full.hz, 120);
        assert_eq!(full.display_key, 42);
        assert!(full.off);
        assert!(!full.offline);
        assert!(full.active_on_local);
        assert_eq!(omitted.hardware_switch_kind, "none");
        assert!(!omitted.needs_smart_pairing);
        assert_eq!(omitted.remote_light, -1);

        let switch_meta: TopoMonitor = serde_json::from_str(
            r#"{
                "id": 3,
                "name": "Redmi 27U",
                "hardwareSwitchKind": "peerDdc",
                "needsSmartPairing": true,
                "remoteLight": 64
            }"#,
        )
        .expect("TopoMonitor with m5 switch/remoteLight fields must deserialize");
        assert_eq!(switch_meta.hardware_switch_kind, "peerDdc");
        assert!(switch_meta.has_hardware_switch());
        assert!(switch_meta.needs_smart_pairing);
        assert_eq!(switch_meta.remote_light, 64);

        assert_eq!(super::port_quick_activate_mode(&omitted), 2);
        assert_eq!(
            super::port_activate_menu_entries(&omitted),
            &[("标记为当前显示（仅校正归属）", 2)]
        );
        assert_eq!(super::port_quick_activate_mode(&switch_meta), 1);
        assert_eq!(
            super::port_activate_menu_entries(&switch_meta),
            &[("切换信号至此接口", 1), ("仅标记为当前显示", 2)]
        );
        assert_eq!(
            super::PORT_LABEL_PRESETS,
            [
                (4, "改标为 HDMI 1"),
                (5, "改标为 HDMI 2"),
                (6, "改标为 DP 1"),
                (7, "改标为 DP 2"),
                (3, "改标为 USB-C"),
                (0, "自定义标签…"),
            ]
        );
    }

    #[test]
    fn layout_tabs_selected_and_inactive_colors_have_clear_contrast_in_all_presets() {
        let luma = |c: gpui::Rgba| 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
        for (dark, soft) in [(false, false), (false, true), (true, false), (true, true)] {
            let mut m = crate::model::Model::default();
            m.dark = dark;
            m.soft = soft;
            let kit = crate::kit::Kit::new(m);
            let active_fg = kit.accent;
            let active_bg = if dark { gpui::rgb(0x3d524e) } else { kit.face };
            assert!(
                (luma(active_fg) - luma(active_bg)).abs() > 0.42,
                "active layout_tab text vs selected lens lacks contrast for dark={dark}, soft={soft}"
            );
            let inactive_fg = kit.ink;
            assert!(
                (luma(inactive_fg) - luma(kit.pad)).abs() > 0.25,
                "inactive layout_tab text vs pad track lacks contrast for dark={dark}, soft={soft}"
            );
        }
    }
}
