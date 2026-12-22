use super::*;
use crate::model::{TopoMenu, TopoNode};
use std::{
    cell::RefCell,
    collections::{HashMap, HashSet},
    rc::Rc,
};

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct TopoPort {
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

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct TopoMonitor {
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
    pub ports: Vec<TopoPort>,
}

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct TopoHost {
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
                suspect_hint: "同型号 · 2025W19 · DP/HDMI".to_owned(),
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
                suspect_hint: "同型号 · 2025W19 · DP/HDMI".to_owned(),
                ports: vec![TopoPort {
                    id: 102,
                    label: "HDMI".to_owned(),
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
    }
}

fn monitor_aspect(m: &TopoMonitor) -> (f32, f32) {
    if m.mm_w > 0 && m.mm_h > 0 {
        (m.mm_w as f32, m.mm_h as f32)
    } else if m.px_w > 0 && m.px_h > 0 {
        (m.px_w as f32, m.px_h as f32)
    } else if m.portrait {
        (9.0, 16.0)
    } else {
        (16.0, 9.0)
    }
}

fn diagonal_inches(m: &TopoMonitor) -> Option<f32> {
    if m.mm_w > 0 && m.mm_h > 0 {
        Some((m.mm_w as f32).hypot(m.mm_h as f32) / 25.4)
    } else {
        None
    }
}

fn scaled_monitor_sizes(monitors: &[TopoMonitor]) -> HashMap<u32, (f32, f32)> {
    const MAX_H: f32 = 116.0;
    const MIN_H: f32 = 58.0;
    const MIN_W: f32 = 66.0;
    const MAX_W: f32 = 188.0;

    let has_any_mm = monitors.iter().any(|m| m.mm_w > 0 && m.mm_h > 0);
    let raw_dims: Vec<(u32, f32, f32)> = monitors
        .iter()
        .map(|m| {
            let (rw, rh) = if has_any_mm && m.mm_w > 0 && m.mm_h > 0 {
                (m.mm_w as f32, m.mm_h as f32)
            } else {
                let (aw, ah) = monitor_aspect(m);
                let ref_max = if has_any_mm { 597.0 } else { 400.0 };
                let s = ref_max / aw.max(ah).max(1.0);
                (aw * s, ah * s)
            };
            (m.id, rw, rh)
        })
        .collect();

    let max_ref_w = raw_dims.iter().map(|d| d.1).fold(1.0_f32, f32::max);
    let max_ref_h = raw_dims.iter().map(|d| d.2).fold(1.0_f32, f32::max);
    let ppm = (MAX_H / max_ref_h).min(MAX_W / max_ref_w);

    raw_dims
        .into_iter()
        .map(|(id, rw, rh)| {
            let mut w = rw * ppm;
            let mut h = rh * ppm;
            if w > MAX_W {
                let k = MAX_W / w;
                w *= k;
                h *= k;
            }
            if h > MAX_H {
                let k = MAX_H / h;
                w *= k;
                h *= k;
            }
            if w < MIN_W {
                let k = MIN_W / w;
                w = MIN_W;
                h = (h * k).min(MAX_H);
            }
            if h < MIN_H {
                let k = MIN_H / h;
                h = MIN_H;
                w = (w * k).min(MAX_W);
            }
            (id, (w.round(), h.round()))
        })
        .collect()
}

fn hardware_tag(m: &TopoMonitor) -> String {
    let mut parts = Vec::new();
    if !m.pnp.is_empty() {
        parts.push(m.pnp.clone());
    }
    if m.year > 0 {
        if m.week > 0 {
            parts.push(format!("{}W{:02}", m.year, m.week));
        } else {
            parts.push(m.year.to_string());
        }
    }
    parts.join(" · ")
}

fn orientation_label(m: &TopoMonitor) -> &'static str {
    if m.builtin {
        "内置"
    } else if m.portrait {
        "竖屏"
    } else {
        "横屏"
    }
}

fn topo_action(is_live: bool, key: u32, op: &'static str, value: u32) -> Action {
    if is_live {
        Device(Op::Setting(key, op, value))
    } else {
        Action::Toast("预览模式：连接真实设备后可执行拓扑操作")
    }
}

enum TopoGroup<'a> {
    Suspect {
        group_id: u32,
        hint: &'a str,
        monitors: Vec<&'a TopoMonitor>,
    },
    Single(&'a TopoMonitor),
}

fn group_monitors(monitors: &[TopoMonitor]) -> Vec<TopoGroup<'_>> {
    let mut emitted_groups = HashSet::new();
    let mut out = Vec::new();
    for m in monitors {
        if m.suspect_group > 0 {
            if !emitted_groups.insert(m.suspect_group) {
                continue;
            }
            let members: Vec<&TopoMonitor> = monitors
                .iter()
                .filter(|x| x.suspect_group == m.suspect_group)
                .collect();
            if members.len() >= 2 {
                out.push(TopoGroup::Suspect {
                    group_id: m.suspect_group,
                    hint: m.suspect_hint.as_str(),
                    monitors: members,
                });
            } else {
                out.push(TopoGroup::Single(m));
            }
        } else {
            out.push(TopoGroup::Single(m));
        }
    }
    out
}

#[derive(Clone, Copy)]
struct WireRef {
    port_id: u32,
    host_id: u32,
    confirmed: bool,
    active: bool,
}

fn needs_active_choice_count(monitors: &[TopoMonitor]) -> usize {
    monitors.iter().filter(|m| m.needs_active_choice).count()
}

fn is_port_active_display(mon: &TopoMonitor, port: &TopoPort) -> bool {
    port.active && port.host >= 0 && !mon.needs_active_choice
}

fn is_port_switchable(mon: &TopoMonitor, port: &TopoPort) -> bool {
    port.can_activate && port.host >= 0 && !is_port_active_display(mon, port)
}

fn port_action_chip_label(mon: &TopoMonitor, port: &TopoPort) -> Option<&'static str> {
    if !is_port_switchable(mon, port) {
        None
    } else if mon.needs_active_choice {
        Some("设为显示")
    } else if mon.merged || mon.ports.len() > 1 {
        Some("切换")
    } else {
        None
    }
}

fn host_name_for(hosts: &[TopoHost], host_id: i32) -> Option<&str> {
    if host_id < 0 {
        return None;
    }
    hosts
        .iter()
        .find(|h| h.id == host_id as u32)
        .map(|h| h.name.as_str())
}

fn port_choice_label(hosts: &[TopoHost], port: &TopoPort) -> String {
    match host_name_for(hosts, port.host) {
        Some(name) if !name.is_empty() => format!("{name} · {}", port.label),
        _ => port.label.clone(),
    }
}

fn port_row_max_w(bezel_w: f32, mon: &TopoMonitor) -> f32 {
    if mon.needs_active_choice {
        (bezel_w + 150.0).max(320.0).min(460.0)
    } else if mon.merged || mon.ports.len() > 1 {
        (bezel_w + 128.0).max(268.0).min(440.0)
    } else {
        (bezel_w + 96.0).max(140.0)
    }
}

fn collect_wires(topology: &Topology) -> Vec<WireRef> {
    let mut wires = Vec::new();
    for m in &topology.monitors {
        for p in &m.ports {
            if p.host >= 0 {
                wires.push(WireRef {
                    port_id: p.id,
                    host_id: p.host as u32,
                    confirmed: p.confirmed,
                    active: is_port_active_display(m, p),
                });
            }
        }
    }
    wires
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

fn host_landing_x(host_bounds: Bounds<Pixels>, index: usize, total: usize, scale: f32) -> Pixels {
    let center_x = f32::from(host_bounds.center().x);
    if total <= 1 {
        return px(center_x);
    }
    let spread = (f32::from(host_bounds.size.width) * 0.56).min((total - 1) as f32 * 22.0 * scale);
    let offset = -spread * 0.5 + spread * (index as f32 / (total - 1) as f32);
    px(center_x + offset)
}

impl Kit {
    fn jade(&self) -> Rgba {
        if self.m.dark {
            rgb(0x34d399)
        } else {
            rgb(0x15996a)
        }
    }

    pub(crate) fn layout_tabs(&self, suspect_count: u32) -> Div {
        let topo_label = if suspect_count > 0 {
            format!("连接拓扑 ({suspect_count})")
        } else {
            "连接拓扑".to_owned()
        };
        let track_w = if suspect_count > 0 { 208. } else { 176. };
        self.track()
            .h(ui(34.))
            .w(ui(track_w))
            .flex_none()
            .child(
                self.segment(
                    "layout-view",
                    "layout-tab-topo",
                    Action::LayoutTab(1),
                    self.m.layout_tab == 1,
                )
                .px(ui(8.))
                .child(txt(topo_label, 12.).font_weight(FontWeight::MEDIUM)),
            )
            .child(
                self.segment(
                    "layout-view",
                    "layout-tab-space",
                    Action::LayoutTab(0),
                    self.m.layout_tab == 0,
                )
                .px(ui(8.))
                .child(txt("空间排列", 12.).font_weight(FontWeight::MEDIUM)),
            )
    }

    pub(super) fn topology_empty(&self) -> Div {
        self.sheet()
            .gap(ui(16.))
            .child(
                row()
                    .h(ui(34.))
                    .gap(ui(8.))
                    .child(bold("连接拓扑", 17.))
                    .child(self.count(0))
                    .child(self.layout_tabs(0))
                    .child(div().flex_1()),
            )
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
                        txt("升级或重新连接对端后，可在此查看显示器与接口连线。", 12.)
                            .text_color(self.sub),
                    )
                    .child(self.pill("切换到空间排列", Action::LayoutTab(0), "layout")),
            )
            .child(with(|s| self.live_status(s)).unwrap_or_else(div))
    }

    pub(crate) fn topology_view(&self, topology: &Topology, is_live: bool) -> Div {
        let jade = self.jade();
        let selected = self.m.topo_selected;
        let needs_choice_count = needs_active_choice_count(&topology.monitors);
        let sizes = scaled_monitor_sizes(&topology.monitors);
        let port_bounds: Rc<RefCell<HashMap<u32, Bounds<Pixels>>>> =
            Rc::new(RefCell::new(HashMap::new()));
        let host_bounds: Rc<RefCell<HashMap<u32, Bounds<Pixels>>>> =
            Rc::new(RefCell::new(HashMap::new()));

        let head = row()
            .h(ui(34.))
            .gap(ui(8.))
            .child(bold("连接拓扑", 17.))
            .child(self.count(topology.monitors.len()))
            .child(self.layout_tabs(topology.suspect_count))
            .child(div().flex_1());

        let hint_bar = match selected {
            Some(TopoNode::Port(_)) => Some(
                row()
                    .h(ui(32.))
                    .px(ui(12.))
                    .rounded_full()
                    .bg(self.pad)
                    .border_1()
                    .border_color(self.ink.opacity(0.28))
                    .justify_between()
                    .child(
                        row()
                            .gap(ui(6.))
                            .child(div().size(ui(6.)).rounded_full().bg(self.ink))
                            .child(txt("请点击下方电脑建立连接（再次点击取消）", 12.)),
                    )
                    .child(
                        act("topo-cancel-wire", Action::TopoSelect(None))
                            .px(ui(8.))
                            .h(ui(22.))
                            .rounded_full()
                            .child(bold("取消", 11.).text_color(self.sub)),
                    ),
            ),
            Some(TopoNode::Host(_)) => Some(
                row()
                    .h(ui(32.))
                    .px(ui(12.))
                    .rounded_full()
                    .bg(self.pad)
                    .border_1()
                    .border_color(self.ink.opacity(0.28))
                    .justify_between()
                    .child(
                        row()
                            .gap(ui(6.))
                            .child(div().size(ui(6.)).rounded_full().bg(self.ink))
                            .child(txt("请点击上方显示器接口完成连接（再次点击取消）", 12.)),
                    )
                    .child(
                        act("topo-cancel-wire", Action::TopoSelect(None))
                            .px(ui(8.))
                            .h(ui(22.))
                            .rounded_full()
                            .child(bold("取消", 11.).text_color(self.sub)),
                    ),
            ),
            None if needs_choice_count > 0 => Some(
                row()
                    .min_h(ui(32.))
                    .px(ui(12.))
                    .py(ui(5.))
                    .rounded(ui(16.))
                    .bg(self.pad)
                    .border_1()
                    .border_color(self.line)
                    .justify_between()
                    .child(
                        row()
                            .flex_1()
                            .min_w_0()
                            .gap(ui(7.))
                            .child(div().size(ui(6.)).rounded_full().bg(self.ink).flex_none())
                            .child(
                                div()
                                    .flex_1()
                                    .min_w_0()
                                    .text_size(ui(12.))
                                    .line_height(ui(16.8))
                                    .text_color(self.ink)
                                    .child(format!(
                                        "检测到 {} 块合并屏双端同时在线，请点选当前正在显示的电脑（另一端将自动软断开）",
                                        needs_choice_count
                                    )),
                            ),
                    ),
            ),
            None if topology.suspect_count > 0 => Some(
                row()
                    .h(ui(30.))
                    .px(ui(12.))
                    .rounded_full()
                    .bg(self.pad)
                    .border_1()
                    .border_color(self.line)
                    .justify_between()
                    .child(
                        row()
                            .gap(ui(6.))
                            .child(self.icon("link", 13.).text_color(self.sub))
                            .child(
                                txt(
                                    format!(
                                        "检测到 {} 组疑似同一物理屏幕，确认后可合并管理",
                                        topology.suspect_count
                                    ),
                                    12.,
                                )
                                .text_color(self.sub),
                            ),
                    ),
            ),
            None => None,
        };

        let mut monitor_row = row()
            .w_full()
            .flex_wrap()
            .justify_center()
            .items_end()
            .gap(ui(16.))
            .px(ui(8.));

        for group in group_monitors(&topology.monitors) {
            match group {
                TopoGroup::Suspect {
                    group_id,
                    hint,
                    monitors,
                } => {
                    let mut frame_head = row()
                        .w_full()
                        .justify_between()
                        .gap(ui(10.))
                        .pb(ui(8.))
                        .child(
                            row()
                                .gap(ui(6.))
                                .min_w_0()
                                .flex_1()
                                .child(self.icon("link", 12.).text_color(self.sub))
                                .child(bold("疑似同一块屏幕", 12.))
                                .when(!hint.is_empty(), |r| {
                                    r.child(
                                        txt(hint.to_owned(), 11.)
                                            .text_color(self.sub)
                                            .truncate(),
                                    )
                                }),
                        )
                        .child(
                            self.btn(
                                &format!("topo-merge-{group_id}"),
                                topo_action(is_live, group_id, "layout.topo.merge", 0),
                                "",
                                "合并",
                                true,
                            )
                            .h(ui(26.))
                            .px(ui(12.))
                            .flex_none(),
                        );
                    frame_head = frame_head.border_b_1().border_color(self.line);

                    let mut inner = row().items_end().justify_center().gap(ui(12.)).pt(ui(10.));
                    for m in monitors {
                        let dim = sizes.get(&m.id).copied().unwrap_or((116.0, 66.0));
                        inner = inner.child(self.topology_monitor_column(
                            m,
                            &topology.hosts,
                            dim,
                            selected,
                            is_live,
                            jade,
                            port_bounds.clone(),
                        ));
                    }

                    monitor_row = monitor_row.child(
                        col()
                            .rounded(ui(14.))
                            .border_1()
                            .border_color(self.sub.opacity(0.45))
                            .bg(self.face.opacity(if self.m.dark { 0.25 } else { 0.45 }))
                            .px(ui(10.))
                            .py(ui(8.))
                            .child(frame_head)
                            .child(inner),
                    );
                }
                TopoGroup::Single(m) => {
                    let dim = sizes.get(&m.id).copied().unwrap_or((116.0, 66.0));
                    monitor_row = monitor_row.child(
                        col()
                            .py(ui(9.))
                            .child(self.topology_monitor_column(
                                m,
                                &topology.hosts,
                                dim,
                                selected,
                                is_live,
                                jade,
                                port_bounds.clone(),
                            )),
                    );
                }
            }
        }

        let host_row = row()
            .w_full()
            .flex_wrap()
            .justify_center()
            .gap(ui(28.))
            .px(ui(12.))
            .children(topology.hosts.iter().map(|h| {
                let host_id = h.id;
                let is_sel = selected == Some(TopoNode::Host(host_id));
                let hb = host_bounds.clone();
                let next_action = match selected {
                    Some(TopoNode::Port(port_id)) => {
                        topo_action(is_live, port_id, "layout.topo.wire", host_id)
                    }
                    Some(TopoNode::Host(id)) if id == host_id => Action::TopoSelect(None),
                    _ => Action::TopoSelect(Some(TopoNode::Host(host_id))),
                };
                row()
                    .id(("topo-host", host_id as usize))
                    .relative()
                    .focusable()
                    .tab_stop(true)
                    .cursor_pointer()
                    .w(ui(198.))
                    .h(ui(58.))
                    .px(ui(14.))
                    .gap(ui(10.))
                    .rounded(ui(16.))
                    .bg(self.face)
                    .when_else(
                        is_sel,
                        |d| d.border_2().border_color(self.ink),
                        |d| d.border_1().border_color(self.line),
                    )
                    .shadow(self.shadow(false))
                    .hover(|s| s.opacity(0.86))
                    .child(
                        canvas(
                            move |bounds, _, _| {
                                hb.borrow_mut().insert(host_id, bounds);
                            },
                            |_, _, _, _| {},
                        )
                        .absolute()
                        .inset_0()
                        .size_full(),
                    )
                    .child(self.logo(host_id as usize, 24.))
                    .child(
                        col()
                            .flex_1()
                            .min_w_0()
                            .gap(ui(2.))
                            .child(bold(h.name.clone(), 13.).truncate())
                            .child(
                                row()
                                    .gap(ui(5.))
                                    .child(
                                        div()
                                            .size(ui(6.))
                                            .rounded_full()
                                            .bg(if h.online {
                                                jade
                                            } else {
                                                self.sub.opacity(0.45)
                                            }),
                                    )
                                    .child(
                                        txt(if h.online { "在线" } else { "离线" }, 11.)
                                            .text_color(self.sub),
                                    ),
                            ),
                    )
                    .when(h.local, |d| {
                        d.child(
                            txt("本机", 10.)
                                .font_weight(FontWeight::MEDIUM)
                                .text_color(self.sub)
                                .px(ui(7.))
                                .py(ui(1.))
                                .rounded_full()
                                .bg(self.pad)
                                .flex_none(),
                        )
                    })
                    .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                    .on_click(move |_, _, cx| {
                        cx.stop_propagation();
                        dispatch(next_action);
                    })
            }));

        let wires = collect_wires(topology);
        let ink = self.ink;
        let sub = self.sub;
        let face = self.face;
        let pb_paint = port_bounds.clone();
        let hb_paint = host_bounds.clone();

        // Overlay canvas placed LAST so all sibling port/host bounds are prepainted first.
        let wire_overlay = canvas(
            |_, _, _| {},
            move |_, _, window, _| {
                let scale = crate::layout::scale(window).max(0.5);
                let ports = pb_paint.borrow();
                let hosts = hb_paint.borrow();

                let mut by_host: HashMap<u32, Vec<(WireRef, Bounds<Pixels>, Bounds<Pixels>)>> =
                    HashMap::new();
                for w in &wires {
                    if let (Some(&p_b), Some(&h_b)) = (ports.get(&w.port_id), hosts.get(&w.host_id))
                    {
                        by_host
                            .entry(w.host_id)
                            .or_default()
                            .push((*w, p_b, h_b));
                    }
                }

                let mut resolved = Vec::new();
                for entries in by_host.values_mut() {
                    entries.sort_by(|a, b| {
                        f32::from(a.1.center().x).total_cmp(&f32::from(b.1.center().x))
                    });
                    let total = entries.len();
                    for (idx, &(w, p_b, h_b)) in entries.iter().enumerate() {
                        let p0 = point(p_b.center().x, p_b.bottom());
                        let p3 = point(host_landing_x(h_b, idx, total, scale), h_b.top());
                        resolved.push((w, p0, p3));
                    }
                }

                // Draw guessed dashed wires first, then confirmed solid wires on top.
                for pass_confirmed in [false, true] {
                    for &(w, p0, p3) in &resolved {
                        if w.confirmed != pass_confirmed {
                            continue;
                        }
                        let dy = (f32::from(p3.y) - f32::from(p0.y)).max(24.0 * scale);
                        let p1 = point(p0.x, p0.y + px(dy * 0.45));
                        let p2 = point(p3.x, p3.y - px(dy * 0.45));
                        let builder = if pass_confirmed {
                            PathBuilder::stroke(px(2.0 * scale))
                        } else {
                            PathBuilder::stroke(px(1.5 * scale))
                                .dash_array(&[px(5.0 * scale), px(4.0 * scale)])
                        };
                        let mut builder = builder;
                        builder.move_to(p0);
                        builder.cubic_bezier_to(p3, p1, p2);
                        if let Ok(path) = builder.build() {
                            let color = if pass_confirmed {
                                ink.opacity(0.78)
                            } else {
                                sub.opacity(0.65)
                            };
                            window.paint_path(path, color);
                        }
                    }
                }

                // Draw endpoint anchor dots cleanly at the borders of port pills and host cards.
                for &(w, p0, p3) in &resolved {
                    let top_d = px((if w.confirmed { 6.0 } else { 5.0 }) * scale);
                    let top_box = Bounds::centered_at(p0, size(top_d, top_d));
                    if w.confirmed {
                        let top_color = if w.active { jade } else { ink.opacity(0.85) };
                        window.paint_quad(
                            fill(top_box, top_color).corner_radii(Corners::all(top_d * 0.5)),
                        );
                    } else {
                        window.paint_quad(
                            fill(top_box, sub.opacity(0.8))
                                .corner_radii(Corners::all(top_d * 0.5)),
                        );
                        let inner_d = px(2.5 * scale);
                        let inner_box = Bounds::centered_at(p0, size(inner_d, inner_d));
                        window.paint_quad(
                            fill(inner_box, face).corner_radii(Corners::all(inner_d * 0.5)),
                        );
                    }

                    let bot_d = px(4.5 * scale);
                    let bot_box = Bounds::centered_at(p3, size(bot_d, bot_d));
                    let bot_color = if w.confirmed {
                        ink.opacity(0.78)
                    } else {
                        sub.opacity(0.65)
                    };
                    window.paint_quad(
                        fill(bot_box, bot_color).corner_radii(Corners::all(bot_d * 0.5)),
                    );
                }
            },
        )
        .absolute()
        .inset_0()
        .size_full();

        let empty_monitors = topology.monitors.is_empty();
        let canvas_stage = div()
            .id("topology-canvas")
            .relative()
            .w_full()
            .rounded(ui(19.))
            .bg(self.pad)
            .pt(ui(22.))
            .pb(ui(24.))
            .px(ui(14.))
            .on_mouse_down(MouseButton::Left, move |_, _, _| {
                if selected.is_some() {
                    dispatch(Action::TopoSelect(None));
                }
            })
            .child(
                col()
                    .w_full()
                    .items_center()
                    .when_else(
                        empty_monitors,
                        |d| {
                            d.h(ui(220.)).justify_center().child(
                                txt("暂无可显示的物理显示器", 14.).text_color(self.sub),
                            )
                        },
                        |d| {
                            d.child(monitor_row)
                                .child(div().h(ui(96.)).flex_none())
                                .child(host_row)
                        },
                    ),
            )
            .child(wire_overlay);

        let legend = row()
            .w_full()
            .justify_between()
            .flex_wrap()
            .gap(ui(8.))
            .child(
                row()
                    .gap(ui(12.))
                    .child(
                        row()
                            .gap(ui(5.))
                            .child(
                                row()
                                    .gap(ui(3.))
                                    .child(div().w(ui(6.)).h(ui(1.5)).bg(self.sub.opacity(0.75)))
                                    .child(div().w(ui(6.)).h(ui(1.5)).bg(self.sub.opacity(0.75))),
                            )
                            .child(txt("虚线：系统猜测", 11.).text_color(self.sub)),
                    )
                    .child(
                        row()
                            .gap(ui(5.))
                            .child(div().w(ui(15.)).h(ui(2.)).rounded_full().bg(self.ink))
                            .child(txt("实线：已确认物理连接", 11.).text_color(self.sub)),
                    )
                    .child(
                        row()
                            .gap(ui(5.))
                            .child(div().size(ui(7.)).rounded_full().bg(jade))
                            .child(txt("绿点：当前显示", 11.).text_color(self.sub)),
                    ),
            )
            .child(
                txt(
                    "点击接口与电脑连线，点击「切换 / 设为显示」切换当前输出，右键可拆分或改标",
                    11.,
                )
                .text_color(self.sub),
            );

        self.sheet()
            .gap(ui(14.))
            .child(head)
            .children(hint_bar)
            .child(canvas_stage)
            .child(legend)
            .when(is_live, |d| {
                d.child(with(|s| self.live_status(s)).unwrap_or_else(div))
            })
    }

    fn topology_monitor_column(
        &self,
        mon: &TopoMonitor,
        hosts: &[TopoHost],
        (w, h): (f32, f32),
        selected: Option<TopoNode>,
        is_live: bool,
        jade: Rgba,
        port_bounds: Rc<RefCell<HashMap<u32, Bounds<Pixels>>>>,
    ) -> Div {
        let mon_id = mon.id;
        let diag = diagonal_inches(mon);
        let wide_enough_for_mm = w >= 112.0;
        let orient = orientation_label(mon);
        let hw = hardware_tag(mon);
        let mm_text = (mon.mm_w > 0 && mon.mm_h > 0)
            .then(|| format!("{}×{} mm", mon.mm_w, mon.mm_h));
        let row_max_w = port_row_max_w(w, mon);
        let choice_ports: Vec<&TopoPort> = if mon.needs_active_choice {
            mon.ports
                .iter()
                .filter(|p| is_port_switchable(mon, p))
                .collect()
        } else {
            Vec::new()
        };

        let bezel = col()
            .id(("topo-mon", mon_id as usize))
            .cursor_pointer()
            .w(ui(w))
            .h(ui(h))
            .rounded(ui(10.))
            .bg(self.face)
            .border_1()
            .border_color(if mon.needs_active_choice {
                self.ink.opacity(0.42)
            } else {
                self.line
            })
            .shadow(self.shadow(false))
            .p(ui(5.))
            .items_center()
            .justify_center()
            .child(
                col()
                    .size_full()
                    .rounded(ui(6.))
                    .bg(self.pad.opacity(if self.m.dark { 0.55 } else { 0.65 }))
                    .border_1()
                    .border_color(self.line.opacity(0.65))
                    .px(ui(5.))
                    .py(ui(4.))
                    .items_center()
                    .justify_center()
                    .gap(ui(2.))
                    .overflow_hidden()
                    .child(
                        bold(mon.name.clone(), 11.)
                            .max_w_full()
                            .truncate()
                            .text_center(),
                    )
                    .child(txt(orient, 10.).text_color(self.sub))
                    .when_some(diag, |d, inches| {
                        let label = if wide_enough_for_mm {
                            if let Some(ref mm) = mm_text {
                                format!("{inches:.1}\" · {mm}")
                            } else {
                                format!("{inches:.1}\"")
                            }
                        } else {
                            format!("{inches:.1}\"")
                        };
                        d.child(txt(label, 10.).text_color(self.sub).max_w_full().truncate())
                    }),
            )
            .on_mouse_down(MouseButton::Right, move |e, window, cx| {
                cx.stop_propagation();
                let (x, y) = menu_pos(e.position, window);
                dispatch(Action::TopoMenu(Some(TopoMenu::Monitor(mon_id, x, y))));
            });

        let bezel_slot = col()
            .h(ui(122.))
            .justify_end()
            .items_center()
            .child(bezel);

        let meta_slot = col()
            .min_h(ui(56.))
            .pt(ui(6.))
            .items_center()
            .justify_start()
            .gap(ui(2.))
            .when(!wide_enough_for_mm, |d| {
                d.when_some(mm_text, |d, mm| {
                    d.child(txt(mm, 10.).text_color(self.sub).max_w(ui(140.)).truncate())
                })
            })
            .when(!hw.is_empty(), |d| {
                d.child(txt(hw, 10.).text_color(self.sub).max_w(ui(150.)).truncate())
            })
            .when_else(
                mon.needs_active_choice,
                |d| {
                    d.child(
                        txt("双端在线 · 待选显示源", 10.)
                            .font_weight(FontWeight::MEDIUM)
                            .text_color(self.ink)
                            .px(ui(8.))
                            .py(ui(1.))
                            .rounded_full()
                            .bg(self.face)
                            .border_1()
                            .border_color(self.ink.opacity(0.42)),
                    )
                },
                |d| {
                    d.when(mon.merged, |d| {
                        d.child(
                            txt(format!("已合并 · {} 接口", mon.ports.len()), 10.)
                                .font_weight(FontWeight::MEDIUM)
                                .text_color(self.ink)
                                .px(ui(7.))
                                .py(ui(1.))
                                .rounded_full()
                                .bg(self.face)
                                .border_1()
                                .border_color(self.line),
                        )
                    })
                },
            );

        let choice_bar = (!choice_ports.is_empty()).then(|| {
            row()
                .mt(ui(4.))
                .px(ui(9.))
                .py(ui(5.))
                .gap(ui(6.))
                .flex_wrap()
                .justify_center()
                .max_w(ui(row_max_w))
                .rounded(ui(12.))
                .bg(self.face.opacity(if self.m.dark { 0.35 } else { 0.55 }))
                .border_1()
                .border_color(self.ink.opacity(0.20))
                .child(
                    txt("当前由谁显示？", 11.)
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(self.ink)
                        .flex_none(),
                )
                .children(choice_ports.into_iter().map(|p| {
                    let port_id = p.id;
                    let label = port_choice_label(hosts, p);
                    row()
                        .id(("topo-choice", port_id as usize))
                        .focusable()
                        .tab_stop(true)
                        .cursor_pointer()
                        .flex_none()
                        .h(ui(24.))
                        .px(ui(9.))
                        .rounded_full()
                        .bg(self.face)
                        .border_1()
                        .border_color(self.ink.opacity(0.32))
                        .text_color(self.ink)
                        .focus_visible(|s| s.border_color(self.ink))
                        .hover(|s| s.bg(self.ink).border_color(self.ink).text_color(self.bg))
                        .active(|s| s.opacity(0.72))
                        .child(
                            txt(label, 11.)
                                .font_weight(FontWeight::MEDIUM)
                                .max_w(ui(180.))
                                .truncate(),
                        )
                        .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                        .on_click(move |_, _, cx| {
                            cx.stop_propagation();
                            dispatch(topo_action(is_live, port_id, "layout.topo.activate", 1));
                        })
                }))
        });

        let stem = div().w(ui(1.5)).h(ui(14.)).bg(self.line).flex_none();

        let port_row = row()
            .justify_center()
            .flex_wrap()
            .gap(ui(6.))
            .max_w(ui(row_max_w))
            .children(mon.ports.iter().map(|p| {
                self.topology_port_pill(mon, p, selected, is_live, jade, port_bounds.clone())
            }))
            .when(!mon.builtin, |d| {
                d.child(
                    row()
                        .id(("topo-add", mon_id as usize))
                        .focusable()
                        .tab_stop(true)
                        .cursor_pointer()
                        .flex_none()
                        .size(ui(26.))
                        .justify_center()
                        .rounded_full()
                        .bg(self.face.opacity(0.72))
                        .border_1()
                        .border_color(self.line)
                        .when(mon.ports.len() >= 8, |d| d.opacity(0.42))
                        .hover(|s| s.opacity(0.78))
                        .child(self.icon("plus", 12.).text_color(self.sub))
                        .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                        .on_click(move |e, window, cx| {
                            cx.stop_propagation();
                            let (x, y) = menu_pos(e.position(), window);
                            dispatch(Action::TopoMenu(Some(TopoMenu::AddPort(mon_id, x, y))));
                        }),
                )
            });

        col()
            .items_center()
            .child(bezel_slot)
            .child(meta_slot)
            .children(choice_bar)
            .child(stem)
            .child(port_row)
    }

    fn topology_port_pill(
        &self,
        mon: &TopoMonitor,
        port: &TopoPort,
        selected: Option<TopoNode>,
        is_live: bool,
        jade: Rgba,
        port_bounds: Rc<RefCell<HashMap<u32, Bounds<Pixels>>>>,
    ) -> Stateful<Div> {
        let port_id = port.id;
        let is_sel = selected == Some(TopoNode::Port(port_id));
        let active = is_port_active_display(mon, port);
        let show_active_label = active && (mon.merged || mon.ports.len() > 1);
        let action_chip_label = port_action_chip_label(mon, port);
        let pb = port_bounds;

        let click_action = match selected {
            Some(TopoNode::Host(host_id)) => {
                topo_action(is_live, port_id, "layout.topo.wire", host_id)
            }
            Some(TopoNode::Port(id)) if id == port_id => Action::TopoSelect(None),
            _ => Action::TopoSelect(Some(TopoNode::Port(port_id))),
        };

        let dot: Option<AnyElement> = if port.can_activate && port.host >= 0 {
            Some(
                row()
                    .id(("topo-dot", port_id as usize))
                    .flex_none()
                    .size(ui(14.))
                    .justify_center()
                    .rounded_full()
                    .cursor_pointer()
                    .hover(|s| s.opacity(0.75))
                    .child(
                        div()
                            .size(ui(8.))
                            .rounded_full()
                            .when_else(
                                active,
                                |d| d.bg(jade),
                                |d| d.border_1().border_color(self.sub),
                            ),
                    )
                    .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                    .on_click(move |_, _, cx| {
                        cx.stop_propagation();
                        if !active {
                            dispatch(topo_action(is_live, port_id, "layout.topo.activate", 1));
                        }
                    })
                    .into_any_element(),
            )
        } else if active {
            Some(
                div()
                    .size(ui(6.))
                    .rounded_full()
                    .bg(jade)
                    .flex_none()
                    .into_any_element(),
            )
        } else {
            None
        };

        let action_chip = action_chip_label.map(|chip_label| {
            let emphasize = mon.needs_active_choice;
            row()
                .id(("topo-act", port_id as usize))
                .focusable()
                .tab_stop(true)
                .cursor_pointer()
                .flex_none()
                .px(ui(6.))
                .py(ui(1.))
                .rounded_full()
                .bg(self.pad)
                .border_1()
                .border_color(if emphasize {
                    self.ink.opacity(0.28)
                } else {
                    self.line
                })
                .focus_visible(|s| s.border_color(self.ink))
                .hover(|s| {
                    s.bg(self.line).border_color(self.ink.opacity(if emphasize {
                        0.45
                    } else {
                        0.35
                    }))
                })
                .active(|s| s.opacity(0.65))
                .child(
                    txt(chip_label, 10.)
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(self.ink),
                )
                .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                .on_click(move |_, _, cx| {
                    cx.stop_propagation();
                    dispatch(topo_action(is_live, port_id, "layout.topo.activate", 1));
                })
        });

        row()
            .id(("topo-port", port_id as usize))
            .relative()
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .h(ui(28.))
            .pl(ui(if dot.is_some() { 6. } else { 10. }))
            .pr(ui(if action_chip.is_some() { 6. } else { 10. }))
            .gap(ui(5.))
            .rounded_full()
            .bg(self.face)
            .when_else(
                is_sel,
                |d| d.border_2().border_color(self.ink),
                |d| d.border_1().border_color(self.line),
            )
            .hover(|s| s.opacity(0.84))
            .child(
                canvas(
                    move |bounds, _, _| {
                        pb.borrow_mut().insert(port_id, bounds);
                    },
                    |_, _, _, _| {},
                )
                .absolute()
                .inset_0()
                .size_full(),
            )
            .when_some(dot, |d, el| d.child(el))
            .child(
                txt(port.label.clone(), 12.)
                    .font_weight(FontWeight::MEDIUM)
                    .max_w(ui(84.))
                    .truncate(),
            )
            .when(show_active_label, |d| {
                d.child(
                    txt("显示中", 10.)
                        .font_weight(FontWeight::MEDIUM)
                        .text_color(jade)
                        .flex_none(),
                )
            })
            .children(action_chip)
            .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
            .on_mouse_down(MouseButton::Right, move |e, window, cx| {
                cx.stop_propagation();
                let (x, y) = menu_pos(e.position, window);
                dispatch(Action::TopoMenu(Some(TopoMenu::Port(port_id, x, y))));
            })
            .on_click(move |_, _, cx| {
                cx.stop_propagation();
                dispatch(click_action);
            })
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
        .px(ui(10.))
        .rounded(ui(9.))
        .justify_start()
        .hover(|s| s.bg(k.pad))
        .child(txt(label, 12.).font_weight(FontWeight::MEDIUM).truncate())
        .on_click(move |_, _, cx| {
            cx.stop_propagation();
            dispatch(Action::TopoMenu(None));
            dispatch(action);
        })
}

pub(crate) fn menu_overlay(k: &Kit, window: &Window) -> Option<Stateful<Div>> {
    let menu = k.m.topo_menu?;
    let (live_topo, is_live) = match with(|s| s.snapshot.layout.as_ref().and_then(|l| l.topology.clone())) {
        Some(Some(t)) => (t, true),
        Some(None) => return None,
        None => (preview_topology(), false),
    };

    let (raw_x, raw_y, mut items): (f32, f32, Vec<AnyElement>) = match menu {
        TopoMenu::Monitor(mon_id, x, y) => {
            let mon = find_monitor(&live_topo, mon_id)?;
            let mut items = Vec::new();
            if mon.merged {
                items.push(
                    menu_row(
                        k,
                        &format!("tm-split-{mon_id}"),
                        "拆分屏幕",
                        topo_action(is_live, mon_id, "layout.topo.split", 0),
                    )
                    .into_any_element(),
                );
            } else if !mon.builtin {
                for other in &live_topo.monitors {
                    if other.id != mon.id && !other.merged && !other.builtin {
                        items.push(
                            menu_row(
                                k,
                                &format!("tm-merge-{mon_id}-{}", other.id),
                                format!("与 {} 合并", other.name),
                                topo_action(is_live, mon_id, "layout.topo.merge", other.id),
                            )
                            .into_any_element(),
                        );
                    }
                }
            }
            if !mon.builtin {
                if !items.is_empty() {
                    items.push(div().h(ui(1.)).bg(k.line).my(ui(3.)).into_any_element());
                }
                if mon.ports.len() >= 8 {
                    items.push(
                        row()
                            .h(ui(28.))
                            .px(ui(10.))
                            .child(txt("已达 8 个接口上限", 11.).text_color(k.sub))
                            .into_any_element(),
                    );
                } else {
                    for (code, label) in [(1u32, "添加 DP 接口"), (2, "添加 HDMI 接口"), (3, "添加 USB-C 接口")] {
                        items.push(
                            menu_row(
                                k,
                                &format!("tm-add-{mon_id}-{code}"),
                                label,
                                topo_action(is_live, mon_id, "layout.topo.portAdd", code),
                            )
                            .into_any_element(),
                        );
                    }
                }
            } else if items.is_empty() {
                items.push(
                    row()
                        .h(ui(28.))
                        .px(ui(10.))
                        .child(txt("内置屏幕不可合并或增删接口", 11.).text_color(k.sub))
                        .into_any_element(),
                );
            }
            (x as f32, y as f32, items)
        }
        TopoMenu::Port(port_id, x, y) => {
            let (mon, port) = find_port(&live_topo, port_id)?;
            let mut items = Vec::new();
            if is_port_switchable(mon, port) {
                items.push(
                    menu_row(
                        k,
                        &format!("tp-act-{port_id}"),
                        "设为当前显示",
                        topo_action(is_live, port_id, "layout.topo.activate", 1),
                    )
                    .into_any_element(),
                );
                items.push(div().h(ui(1.)).bg(k.line).my(ui(3.)).into_any_element());
            }
            for (code, label) in [
                (1u32, "改标为 DP"),
                (2, "改标为 HDMI"),
                (3, "改标为 USB-C"),
                (0, "自定义标签…"),
            ] {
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
            if port.host >= 0 || !port.detected {
                items.push(div().h(ui(1.)).bg(k.line).my(ui(3.)).into_any_element());
            }
            if port.host >= 0 {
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
            if !port.detected {
                items.push(
                    menu_row(
                        k,
                        &format!("tp-rm-{port_id}"),
                        "删除接口",
                        topo_action(is_live, port_id, "layout.topo.portRemove", 0),
                    )
                    .into_any_element(),
                );
            }
            (x as f32, y as f32, items)
        }
        TopoMenu::AddPort(mon_id, x, y) => {
            let mon = find_monitor(&live_topo, mon_id)?;
            let mut items = Vec::new();
            if mon.ports.len() >= 8 {
                items.push(
                    row()
                        .h(ui(28.))
                        .px(ui(10.))
                        .child(txt("已达 8 个接口上限", 11.).text_color(k.sub))
                        .into_any_element(),
                );
            } else {
                for (code, label) in [(1u32, "DP"), (2, "HDMI"), (3, "USB-C")] {
                    items.push(
                        menu_row(
                            k,
                            &format!("ta-{mon_id}-{code}"),
                            label,
                            topo_action(is_live, mon_id, "layout.topo.portAdd", code),
                        )
                        .into_any_element(),
                    );
                }
            }
            (x as f32, y as f32, items)
        }
    };

    if items.is_empty() {
        return None;
    }

    let menu_w = 212.0;
    let est_h = (items.len() as f32) * 32.0 + 18.0;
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
        .rounded(ui(14.))
        .bg(k.face)
        .border_1()
        .border_color(k.line)
        .p(ui(6.))
        .gap(ui(2.))
        .shadow(haze())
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
            .on_mouse_down(MouseButton::Left, |_, _, _| dispatch(Action::TopoMenu(None)))
            .on_mouse_down(MouseButton::Right, |_, _, _| dispatch(Action::TopoMenu(None)))
            .child(card),
    )
}

#[cfg(test)]
mod tests {
    use super::{
        TopoHost, TopoMonitor, TopoPort, Topology, collect_wires, diagonal_inches, group_monitors,
        hardware_tag, is_port_active_display, is_port_switchable, monitor_aspect,
        needs_active_choice_count, port_action_chip_label, port_choice_label, port_row_max_w,
        preview_topology, scaled_monitor_sizes,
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
        }
    }

    #[test]
    fn preview_topology_is_valid() {
        let t = preview_topology();
        assert!(t.valid());
        assert_eq!(t.suspect_count, 1);
        assert_eq!(t.hosts.len(), 2);
        let groups = group_monitors(&t.monitors);
        assert_eq!(groups.len(), 3);
    }

    #[test]
    fn topology_validates_contract_bounds() {
        assert!(sample_topology().valid());

        // > 32 monitors rejected
        let mut t = sample_topology();
        t.monitors = (1..=33).map(|id| sample_monitor(id, vec![])).collect();
        assert!(!t.valid());

        // monitor id == 0 rejected
        let mut t = sample_topology();
        t.monitors[0].id = 0;
        assert!(!t.valid());

        // duplicate monitor IDs rejected
        let mut t = sample_topology();
        t.monitors.push(sample_monitor(1, vec![sample_port(102, 0)]));
        assert!(!t.valid());

        // > 8 ports per monitor rejected
        let mut t = sample_topology();
        t.monitors[0].ports = (1..=9).map(|id| sample_port(id, 0)).collect();
        assert!(!t.valid());

        // duplicate port IDs across different monitors rejected
        let mut t = sample_topology();
        t.monitors.push(sample_monitor(2, vec![sample_port(101, 0)]));
        assert!(!t.valid());

        // port id == 0 rejected
        let mut t = sample_topology();
        t.monitors[0].ports[0].id = 0;
        assert!(!t.valid());

        // invalid host values (-2, 2) rejected; -1, 0, 1 accepted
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

        // > 4 hosts or host id > 1 or duplicate host id rejected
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
    fn dynamic_aspect_scaling_handles_portrait_landscape_and_fallback() {
        let mut portrait = sample_monitor(1, vec![]);
        portrait.mm_w = 336;
        portrait.mm_h = 597;
        portrait.px_w = 2160;
        portrait.px_h = 3840;
        portrait.portrait = true;

        let mut landscape = sample_monitor(2, vec![]);
        landscape.mm_w = 597;
        landscape.mm_h = 336;

        let mut fallback_px = sample_monitor(3, vec![]);
        fallback_px.mm_w = 0;
        fallback_px.mm_h = 0;
        fallback_px.px_w = 3440;
        fallback_px.px_h = 1440;

        let mut fallback_portrait = sample_monitor(4, vec![]);
        fallback_portrait.mm_w = 0;
        fallback_portrait.mm_h = 0;
        fallback_portrait.px_w = 0;
        fallback_portrait.px_h = 0;
        fallback_portrait.portrait = true;

        assert_eq!(monitor_aspect(&portrait), (336.0, 597.0));
        assert_eq!(monitor_aspect(&landscape), (597.0, 336.0));
        assert_eq!(monitor_aspect(&fallback_px), (3440.0, 1440.0));
        assert_eq!(monitor_aspect(&fallback_portrait), (9.0, 16.0));

        let diag = diagonal_inches(&portrait).expect("diagonal inches");
        assert!((diag - 27.0).abs() < 0.2, "got {diag}");
        assert!(diagonal_inches(&fallback_px).is_none());

        let sizes = scaled_monitor_sizes(&[portrait, landscape, fallback_px, fallback_portrait]);
        let (pw, ph) = sizes[&1];
        let (lw, lh) = sizes[&2];
        assert!(ph > pw, "portrait must be taller than wide: {pw}x{ph}");
        assert!(lw > lh, "landscape must be wider than tall: {lw}x{lh}");
        assert!((66.0..=188.0).contains(&pw) && (58.0..=116.0).contains(&ph));
        assert!((66.0..=188.0).contains(&lw) && (58.0..=116.0).contains(&lh));
        let (fw, fh) = sizes[&3];
        assert!(fw > fh, "ultrawide fallback must be wide: {fw}x{fh}");
        let (fpw, fph) = sizes[&4];
        assert!(fph > fpw, "portrait fallback must be tall: {fpw}x{fph}");
    }

    #[test]
    fn hardware_tag_formats_pnp_and_week_year() {
        let mut m = sample_monitor(1, vec![]);
        assert_eq!(hardware_tag(&m), "XMI27B3 · 2025W19");
        m.week = 0;
        assert_eq!(hardware_tag(&m), "XMI27B3 · 2025");
        m.pnp.clear();
        assert_eq!(hardware_tag(&m), "2025");
        m.year = 0;
        assert_eq!(hardware_tag(&m), "");
    }

    #[test]
    fn topo_monitor_needs_active_choice_deserializes_with_default_false() {
        let omitted: TopoMonitor = serde_json::from_str(r#"{"id":1,"name":"Display A"}"#)
            .expect("deserialize without needsActiveChoice");
        assert!(!omitted.needs_active_choice);

        let explicitly_false: TopoMonitor =
            serde_json::from_str(r#"{"id":2,"name":"Display B","needsActiveChoice":false}"#)
                .expect("deserialize with needsActiveChoice=false");
        assert!(!explicitly_false.needs_active_choice);

        let explicitly_true: TopoMonitor =
            serde_json::from_str(r#"{"id":3,"name":"Display C","needsActiveChoice":true}"#)
                .expect("deserialize with needsActiveChoice=true");
        assert!(explicitly_true.needs_active_choice);
    }

    #[test]
    fn needs_active_choice_helpers_format_labels_and_gate_actions() {
        let hosts = vec![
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
            TopoHost {
                id: 2,
                name: String::new(),
                local: false,
                online: false,
            },
        ];

        let mut p_win = sample_port(101, 0);
        p_win.label = "HDMI 1".to_owned();
        p_win.active = false;

        let mut p_mac = sample_port(102, 1);
        p_mac.label = "USB-C".to_owned();
        p_mac.active = true;

        let mut p_unwired = sample_port(103, -1);
        p_unwired.label = "DP".to_owned();
        p_unwired.active = false;

        let mut p_locked = sample_port(104, 0);
        p_locked.label = "Built-in".to_owned();
        p_locked.active = false;
        p_locked.can_activate = false;

        let mut p_empty_host = sample_port(105, 2);
        p_empty_host.label = "DP 2".to_owned();
        p_empty_host.active = false;

        assert_eq!(port_choice_label(&hosts, &p_win), "Windows · HDMI 1");
        assert_eq!(port_choice_label(&hosts, &p_mac), "Mac · USB-C");
        assert_eq!(port_choice_label(&hosts, &p_unwired), "DP");
        assert_eq!(port_choice_label(&hosts, &p_empty_host), "DP 2");

        let mut pending = sample_monitor(10, vec![p_win.clone(), p_mac.clone(), p_unwired.clone()]);
        pending.merged = true;
        pending.needs_active_choice = true;

        let mut resolved = sample_monitor(11, vec![p_win.clone(), p_mac.clone(), p_locked.clone()]);
        resolved.merged = true;
        resolved.needs_active_choice = false;

        let mut single_inactive = sample_monitor(12, vec![p_win.clone()]);
        single_inactive.merged = false;
        single_inactive.needs_active_choice = false;

        assert_eq!(
            needs_active_choice_count(&[pending.clone(), resolved.clone(), single_inactive.clone()]),
            1
        );
        assert_eq!(needs_active_choice_count(&[resolved.clone()]), 0);

        // When needs_active_choice is true, neither port (nor its wire) renders as active.
        assert!(!is_port_active_display(&pending, &p_win));
        assert!(!is_port_active_display(&pending, &p_mac));
        assert!(is_port_switchable(&pending, &p_win));
        assert!(is_port_switchable(&pending, &p_mac));
        assert!(!is_port_switchable(&pending, &p_unwired));
        assert_eq!(port_action_chip_label(&pending, &p_win), Some("设为显示"));
        assert_eq!(port_action_chip_label(&pending, &p_mac), Some("设为显示"));
        assert_eq!(port_action_chip_label(&pending, &p_unwired), None);

        let wires = collect_wires(&Topology {
            monitors: vec![pending.clone(), resolved.clone()],
            hosts: hosts[..2].to_vec(),
            suspect_count: 0,
        });
        assert!(wires.iter().filter(|w| w.port_id == 101 || w.port_id == 102).any(|w| !w.active));
        assert!(!wires[0].active && !wires[1].active);
        assert!(!wires[2].active && wires[3].active);

        // On a resolved multi-port monitor, only inactive switchable wired ports show 切换.
        assert!(!is_port_active_display(&resolved, &p_win));
        assert!(is_port_active_display(&resolved, &p_mac));
        assert_eq!(port_action_chip_label(&resolved, &p_win), Some("切换"));
        assert_eq!(port_action_chip_label(&resolved, &p_mac), None);
        assert_eq!(port_action_chip_label(&resolved, &p_locked), None);

        // Single-port non-merged monitor does not show 切换.
        assert_eq!(port_action_chip_label(&single_inactive, &p_win), None);

        // Row width accommodates action chips cleanly without excessive growth.
        assert!(port_row_max_w(106.0, &pending) >= 320.0);
        assert!(port_row_max_w(106.0, &resolved) >= 268.0);
        assert!(port_row_max_w(400.0, &pending) <= 460.0);
        assert!(port_row_max_w(400.0, &resolved) <= 440.0);
    }
}
