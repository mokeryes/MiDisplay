use super::*;
use crate::model::TopoMenu;
use std::{
    collections::HashSet,
    sync::{Arc, OnceLock},
};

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
    #[serde(rename = "hardwareSwitchKind", default = "default_switch_kind")]
    pub(crate) hardware_switch_kind: String,
    #[serde(rename = "needsSmartPairing", default)]
    pub(crate) needs_smart_pairing: bool,
    #[serde(rename = "remoteLight", default = "default_remote_light")]
    pub(crate) remote_light: i32,
    #[serde(default)]
    pub ports: Vec<TopoPort>,
}

impl TopoMonitor {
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
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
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
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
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
                hardware_switch_kind: "smart".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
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
                hardware_switch_kind: "none".to_owned(),
                needs_smart_pairing: false,
                remote_light: -1,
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

fn suspect_evidence_text(mon: &TopoMonitor) -> String {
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
    if mon.mm_w > 0 && mon.mm_h > 0 {
        let width = (mon.mm_w as f32 * unified_k).max(8.0);
        let height = (mon.mm_h as f32 * unified_k).max(8.0);
        let radius = 3.0_f32.min(width / 10.0).min(height / 10.0);
        Some(PanelArtLayout {
            width,
            height,
            radius,
            caption: format!("{} × {} mm", mon.mm_w, mon.mm_h),
        })
    } else if mon.px_w > 0 && mon.px_h > 0 {
        let k = (138.0 / mon.px_w as f32).min(92.0 / mon.px_h as f32);
        let width = (mon.px_w as f32 * k).max(8.0);
        let height = (mon.px_h as f32 * k).max(8.0);
        let radius = 3.0_f32.min(width / 10.0).min(height / 10.0);
        Some(PanelArtLayout {
            width,
            height,
            radius,
            caption: "像素比例 · 估算".to_owned(),
        })
    } else {
        None
    }
}

pub(crate) fn detected_ports(mon: &TopoMonitor) -> Vec<&TopoPort> {
    mon.ports.iter().filter(|p| p.detected).collect()
}

fn partition_monitors(monitors: &[TopoMonitor]) -> (Vec<(u32, Vec<&TopoMonitor>)>, Vec<&TopoMonitor>) {
    let mut seen_groups = HashSet::new();
    let mut grouped_ids = HashSet::new();
    let mut suspect_groups = Vec::new();

    for m in monitors {
        if m.suspect_group > 0 && seen_groups.insert(m.suspect_group) {
            let members: Vec<&TopoMonitor> = monitors
                .iter()
                .filter(|x| x.suspect_group == m.suspect_group)
                .collect();
            if members.len() >= 2 {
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
        if !target.pnp.is_empty() && other.pnp == target.pnp {
            same_pnp.push(other);
        } else {
            others.push(other);
        }
    }
    same_pnp.extend(others);
    same_pnp
}

const FILM_DIM: usize = 128;
const FILM_STOPS: [(f32, [u8; 3]); 5] = [
    (0.00, [0x15, 0x16, 0x1a]),
    (0.38, [0x38, 0x3b, 0x40]),
    (0.51, [0xc1, 0xc5, 0xcb]),
    (0.75, [0x33, 0x36, 0x3b]),
    (1.00, [0x13, 0x14, 0x19]),
];

fn sample_film_rgb(t: f32) -> [u8; 3] {
    let t = t.clamp(0.0, 1.0);
    for pair in FILM_STOPS.windows(2) {
        let (t0, c0) = pair[0];
        let (t1, c1) = pair[1];
        if t <= t1 {
            let frac = if t1 > t0 { (t - t0) / (t1 - t0) } else { 0.0 };
            return [
                (c0[0] as f32 + (c1[0] as f32 - c0[0] as f32) * frac).round() as u8,
                (c0[1] as f32 + (c1[1] as f32 - c0[1] as f32) * frac).round() as u8,
                (c0[2] as f32 + (c1[2] as f32 - c0[2] as f32) * frac).round() as u8,
            ];
        }
    }
    FILM_STOPS[FILM_STOPS.len() - 1].1
}

fn crc32(bytes: &[u8]) -> u32 {
    let mut crc = 0xffff_ffffu32;
    for &b in bytes {
        crc ^= b as u32;
        for _ in 0..8 {
            let mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xedb8_8320 & mask);
        }
    }
    !crc
}

fn adler32(bytes: &[u8]) -> u32 {
    const MOD: u32 = 65521;
    let mut s1 = 1u32;
    let mut s2 = 0u32;
    for &b in bytes {
        s1 = (s1 + b as u32) % MOD;
        s2 = (s2 + s1) % MOD;
    }
    (s2 << 16) | s1
}

fn push_png_chunk(out: &mut Vec<u8>, chunk_type: [u8; 4], data: &[u8]) {
    out.extend_from_slice(&(data.len() as u32).to_be_bytes());
    let start = out.len();
    out.extend_from_slice(&chunk_type);
    out.extend_from_slice(data);
    let checksum = crc32(&out[start..]);
    out.extend_from_slice(&checksum.to_be_bytes());
}

fn encode_panel_film_png() -> Vec<u8> {
    let stride = 1 + FILM_DIM * 4;
    let mut raw = Vec::with_capacity(FILM_DIM * stride);
    let denom = 0.85_f32 * 0.85 + 1.0;
    let inv_max = 1.0 / (FILM_DIM - 1) as f32;

    for y in 0..FILM_DIM {
        raw.push(0); // filter type 0 (None)
        let v = y as f32 * inv_max;
        for x in 0..FILM_DIM {
            let u = x as f32 * inv_max;
            let t = ((u * 0.85 + v) / denom).clamp(0.0, 1.0);
            let [r, g, b] = sample_film_rgb(t);
            raw.extend_from_slice(&[r, g, b, 0xff]);
        }
    }

    let mut zlib = Vec::with_capacity(raw.len() + 32);
    zlib.extend_from_slice(&[0x78, 0x01]);
    let mut offset = 0usize;
    while offset < raw.len() {
        let remaining = raw.len() - offset;
        let block_len = remaining.min(65535);
        let is_final = offset + block_len >= raw.len();
        zlib.push(if is_final { 0x01 } else { 0x00 });
        let len_u16 = block_len as u16;
        zlib.extend_from_slice(&len_u16.to_le_bytes());
        zlib.extend_from_slice(&(!len_u16).to_le_bytes());
        zlib.extend_from_slice(&raw[offset..offset + block_len]);
        offset += block_len;
    }
    zlib.extend_from_slice(&adler32(&raw).to_be_bytes());

    let mut png = Vec::with_capacity(zlib.len() + 64);
    png.extend_from_slice(&[137, 80, 78, 71, 13, 10, 26, 10]);

    let mut ihdr = [0u8; 13];
    ihdr[0..4].copy_from_slice(&(FILM_DIM as u32).to_be_bytes());
    ihdr[4..8].copy_from_slice(&(FILM_DIM as u32).to_be_bytes());
    ihdr[8] = 8; // bit depth
    ihdr[9] = 6; // RGBA
    push_png_chunk(&mut png, *b"IHDR", &ihdr);
    push_png_chunk(&mut png, *b"IDAT", &zlib);
    push_png_chunk(&mut png, *b"IEND", &[]);
    png
}

static PANEL_FILM: OnceLock<Arc<Image>> = OnceLock::new();

pub(crate) fn panel_film() -> Arc<Image> {
    PANEL_FILM
        .get_or_init(|| Arc::new(Image::from_bytes(ImageFormat::Png, encode_panel_film_png())))
        .clone()
}

fn dashed_rounded_border(color: Rgba, radius_logical: f32) -> Canvas<()> {
    canvas(
        |_, _, _| {},
        move |bounds, _, window, _| {
            let scale = crate::layout::scale(window).max(0.5);
            let inset = 0.5 * scale;
            let x0 = f32::from(bounds.origin.x) + inset;
            let y0 = f32::from(bounds.origin.y) + inset;
            let x1 = f32::from(bounds.origin.x + bounds.size.width) - inset;
            let y1 = f32::from(bounds.origin.y + bounds.size.height) - inset;
            if x1 <= x0 || y1 <= y0 {
                return;
            }
            let r = (radius_logical * scale)
                .min((x1 - x0) * 0.5)
                .min((y1 - y0) * 0.5);
            let k = r * 0.552_284_8;

            let mut builder = PathBuilder::stroke(px(1.0 * scale))
                .dash_array(&[px(4.5 * scale), px(3.5 * scale)]);
            builder.move_to(point(px(x0 + r), px(y0)));
            builder.line_to(point(px(x1 - r), px(y0)));
            builder.cubic_bezier_to(
                point(px(x1), px(y0 + r)),
                point(px(x1 - r + k), px(y0)),
                point(px(x1), px(y0 + r - k)),
            );
            builder.line_to(point(px(x1), px(y1 - r)));
            builder.cubic_bezier_to(
                point(px(x1 - r), px(y1)),
                point(px(x1), px(y1 - r + k)),
                point(px(x1 - r + k), px(y1)),
            );
            builder.line_to(point(px(x0 + r), px(y1)));
            builder.cubic_bezier_to(
                point(px(x0), px(y1 - r)),
                point(px(x0 + r - k), px(y1)),
                point(px(x0), px(y1 - r + k)),
            );
            builder.line_to(point(px(x0), px(y0 + r)));
            builder.cubic_bezier_to(
                point(px(x0 + r), px(y0)),
                point(px(x0), px(y0 + r - k)),
                point(px(x0 + r - k), px(y0)),
            );
            builder.close();

            if let Ok(path) = builder.build() {
                window.paint_path(path, color);
            }
        },
    )
    .absolute()
    .inset_0()
    .size_full()
}

impl Kit {
    pub(crate) fn layout_tabs(&self, suspect_count: u32) -> Div {
        let topo_label = if suspect_count > 0 {
            format!("连接拓扑 ({suspect_count})")
        } else {
            "连接拓扑".to_owned()
        };
        let tab = |id: &str, a: Action, label: String, on: bool| {
            let t = self.selection(&format!("layout-view/{id}"), on);
            let fg = crate::motion::mix(self.sub, self.face, t);
            let button = act(id, a)
                .flex_none()
                .h_full()
                .px(ui(12.))
                .rounded_full()
                .text_color(fg);
            self.thumb(button, "layout-view", t, self.ink, vec![])
                .child(txt(label, 12.).font_weight(FontWeight::MEDIUM))
        };
        self.track()
            .h(ui(34.))
            .flex_none()
            .child(tab(
                "layout-tab-topo",
                Action::LayoutTab(1),
                topo_label,
                self.m.layout_tab == 1,
            ))
            .child(tab(
                "layout-tab-space",
                Action::LayoutTab(0),
                "空间排列".to_owned(),
                self.m.layout_tab == 0,
            ))
    }

    pub(super) fn topology_empty(&self) -> Div {
        self.sheet()
            .gap(ui(16.))
            .child(
                row()
                    .h(ui(34.))
                    .gap(ui(10.))
                    .child(bold("连接拓扑", 17.))
                    .child(self.count(0))
                    .child(self.layout_tabs(0)),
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
                        txt("升级或重新连接对端后，可在此查看显示器与接口连接。", 12.)
                            .text_color(self.sub),
                    )
                    .child(self.pill("切换到空间排列", Action::LayoutTab(0), "layout")),
            )
            .child(with(|s| self.live_status(s)).unwrap_or_else(div))
    }

    pub(crate) fn topology_view(&self, topology: &Topology, is_live: bool, card_w: f32) -> Div {
        let two_cols = card_w > 680.0;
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

        let head = row()
            .h(ui(34.))
            .gap(ui(10.))
            .mb(ui(14.))
            .child(bold("连接拓扑", 17.))
            .child(self.count(topology.monitors.len()))
            .child(self.layout_tabs(topology.suspect_count))
            .when(topology.undo_merge_id > 0, |r| {
                r.child(
                    act(
                        "topo-undo-merge",
                        topo_action(is_live, topology.undo_merge_id, "layout.topo.split", 0),
                    )
                    .ml_auto()
                    .bg(self.ink)
                    .text_color(self.face)
                    .rounded_full()
                    .px(ui(12.))
                    .h(ui(28.))
                    .border_1()
                    .border_color(rgba(0))
                    .hover(|s| s.opacity(0.86).border_color(self.sub))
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
                let group_header = row()
                    .flex_wrap()
                    .justify_between()
                    .gap(ui(8.))
                    .px(ui(14.))
                    .py(ui(11.))
                    .child(
                        col()
                            .flex_1()
                            .min_w_0()
                            .child(bold("这两条记录是否来自同一块屏幕？", 14.).text_color(self.ink))
                            .child(
                                txt(evidence, 11.)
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
                                act(
                                    &format!("topo-sep-{group_id}"),
                                    topo_action(is_live, group_id, "layout.topo.separate", 0),
                                )
                                .bg(self.face)
                                .text_color(self.ink)
                                .border_1()
                                .border_color(self.line)
                                .rounded_full()
                                .px(ui(12.))
                                .h(ui(28.))
                                .shadow(self.shadow(false))
                                .hover(|s| s.border_color(self.sub))
                                .child(txt("两块屏幕", 12.).font_weight(FontWeight::MEDIUM)),
                            )
                            .child(
                                act(
                                    &format!("topo-merge-{group_id}"),
                                    topo_action(is_live, group_id, "layout.topo.merge", 0),
                                )
                                .bg(self.ink)
                                .text_color(self.face)
                                .rounded_full()
                                .px(ui(12.))
                                .h(ui(28.))
                                .border_1()
                                .border_color(rgba(0))
                                .hover(|s| s.opacity(0.86).border_color(self.sub))
                                .child(txt("合并为一块", 12.).font_weight(FontWeight::MEDIUM)),
                            ),
                    );

                let group_box = col()
                    .relative()
                    .w_full()
                    .bg(self.pad)
                    .rounded(ui(20.))
                    .px(ui(6.))
                    .pb(ui(6.))
                    .mb(ui(12.))
                    .child(dashed_rounded_border(self.sub, 20.0))
                    .child(group_header)
                    .child(self.physical_card_grid(
                        &members,
                        topology,
                        unified_k,
                        two_cols,
                        card_w,
                        is_live,
                    ));

                sheet = sheet.child(group_box);
            }

            if !regular_monitors.is_empty() {
                sheet = sheet.child(self.physical_card_grid(
                    &regular_monitors,
                    topology,
                    unified_k,
                    two_cols,
                    card_w,
                    is_live,
                ));
            }
        }

        let footer = row()
            .mt(ui(13.))
            .w_full()
            .flex_wrap()
            .justify_between()
            .gap(ui(8.))
            .text_color(self.sub)
            .child(txt("点击接口切换当前显示，右键管理连接", 11.))
            .when(mergeable_external_count >= 2, |r| {
                r.child(txt("点击屏幕名称可合并", 11.))
            });

        sheet
            .child(footer)
            .when(is_live, |d| {
                d.child(
                    div()
                        .mt(ui(6.))
                        .child(with(|s| self.live_status(s)).unwrap_or_else(div)),
                )
            })
    }

    fn physical_card_grid(
        &self,
        monitors: &[&TopoMonitor],
        topology: &Topology,
        unified_k: f32,
        two_cols: bool,
        card_w: f32,
        is_live: bool,
    ) -> Div {
        let art_w = (if two_cols {
            card_w * 0.16
        } else {
            card_w * 0.34
        })
        .clamp(88.0, 144.0);
        let mut grid = col().w_full().gap(ui(10.));
        if two_cols {
            for chunk in monitors.chunks(2) {
                let mut line = row().w_full().items_stretch().gap(ui(10.));
                for mon in chunk {
                    line = line.child(
                        self.physical_monitor_card(mon, topology, unified_k, art_w, is_live)
                            .flex_1()
                            .min_w_0(),
                    );
                }
                if chunk.len() == 1 {
                    line = line.child(div().flex_1().min_w_0());
                }
                grid = grid.child(line);
            }
        } else {
            for mon in monitors {
                grid = grid.child(
                    self.physical_monitor_card(mon, topology, unified_k, art_w, is_live)
                        .w_full(),
                );
            }
        }
        grid
    }

    fn physical_monitor_card(
        &self,
        mon: &TopoMonitor,
        topology: &Topology,
        unified_k: f32,
        art_w: f32,
        is_live: bool,
    ) -> Div {
        let mon_id = mon.id;
        let display_name = display_monitor_name(&topology.monitors, mon);
        let (res, diag) = format_specs(mon);
        let art = panel_art_layout(mon, unified_k);
        let ports = detected_ports(mon);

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
                .active(|s| s.opacity(0.68))
                .child(bold(display_name, 14.).text_color(self.ink).min_w_0().truncate())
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
            bold(display_name, 14.)
                .text_color(self.ink)
                .min_w_0()
                .truncate()
                .into_any_element()
        };

        let title_bar = row()
            .min_h(ui(25.))
            .mb(ui(2.))
            .justify_between()
            .gap(ui(8.))
            .child(title_left)
            .when(mon.merged, |r| {
                r.child(
                    act(
                        &format!("topo-split-{mon_id}"),
                        topo_action(is_live, mon_id, "layout.topo.split", 0),
                    )
                    .flex_none()
                    .rounded(ui(16.))
                    .bg(self.pad)
                    .text_color(self.ink)
                    .px(ui(10.))
                    .py(ui(5.))
                    .border_1()
                    .border_color(rgba(0))
                    .hover(|s| s.border_color(self.sub))
                    .child(txt("已合并 · 拆分", 11.).font_weight(FontWeight::MEDIUM)),
                )
            });

        let specs = row()
            .gap(ui(8.))
            .text_color(self.sub)
            .child(txt(res, 12.))
            .child(txt("·", 12.))
            .child(txt(diag, 12.));

        let art_scale = art_w / 144.0;
        let art_h = 98.0 * art_scale;
        let art_col = match art {
            Some(layout) => col()
                .w(ui(art_w))
                .flex_none()
                .items_center()
                .justify_center()
                .gap(ui(6.))
                .child(
                    div()
                        .w(ui(art_w))
                        .h(ui(art_h))
                        .flex()
                        .items_center()
                        .justify_center()
                        .child(
                            div()
                                .w(ui((layout.width * art_scale).max(6.0)))
                                .h(ui((layout.height * art_scale).max(6.0)))
                                .rounded(ui(layout.radius * art_scale))
                                .border(ui(1.5))
                                .border_color(rgb(0x19191b))
                                .overflow_hidden()
                                .child(img(panel_film()).object_fit(ObjectFit::Fill).size_full()),
                        ),
                )
                .child(txt(layout.caption, 11.).text_color(self.sub)),
            None => col()
                .w(ui(art_w))
                .flex_none()
                .items_center()
                .justify_center()
                .child(
                    div()
                        .w(ui(art_w))
                        .h(ui(art_h))
                        .flex()
                        .items_center()
                        .justify_center()
                        .child(txt("未上报尺寸", 11.).text_color(self.sub)),
                ),
        };

        let mut ports_col = col().flex_1().min_w_0().gap(ui(4.));
        if ports.is_empty() {
            ports_col = ports_col.child(txt("未读取到接口", 12.).text_color(self.sub));
        } else {
            for p in ports {
                ports_col = ports_col.child(self.physical_port_row(mon, p, &topology.hosts, is_live));
            }
        }

        let meta = row()
            .mt(ui(4.))
            .min_h(ui(98.))
            .items_center()
            .gap(ui(12.))
            .child(art_col)
            .child(ports_col);

        col()
            .bg(self.face)
            .rounded(ui(15.))
            .p(ui(12.))
            .border_1()
            .border_color(self.line)
            .min_w_0()
            .when(self.m.soft, |d| d.shadow(self.shadow(false)))
            .child(title_bar)
            .child(specs)
            .child(meta)
    }

    fn physical_port_row(
        &self,
        mon: &TopoMonitor,
        port: &TopoPort,
        hosts: &[TopoHost],
        is_live: bool,
    ) -> AnyElement {
        let host_name = host_name_for(hosts, port.host);
        let right_text = if port.active {
            format!("✓ {}", host_name.unwrap_or("已连接"))
        } else {
            host_name.unwrap_or("未连接").to_owned()
        };

        let left_label = txt(port.label.clone(), 12.)
            .font_weight(FontWeight::MEDIUM)
            .min_w_0()
            .truncate();
        let right_label = txt(right_text, 11.)
            .font_weight(FontWeight::MEDIUM)
            .flex_none()
            .when(!port.active && port.host < 0, |d| d.text_color(self.sub));

        let base = row()
            .w_full()
            .h(ui(31.))
            .px(ui(9.))
            .rounded(ui(9.))
            .justify_between()
            .gap(ui(4.))
            .when_else(
                port.active,
                |r| r.bg(self.ink).text_color(self.face),
                |r| r.bg(self.pad).text_color(self.ink),
            )
            .child(left_label)
            .child(right_label);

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
            .hover(|s| s.border_color(self.sub))
            .active(|s| s.opacity(0.74))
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
        .px(ui(10.))
        .rounded(ui(9.))
        .justify_start()
        .focus_visible(|s| s.bg(k.pad))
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
        FILM_DIM, TopoHost, TopoMonitor, TopoPort, Topology, crc32, detected_ports,
        display_monitor_name, encode_panel_film_png, format_specs, merge_candidates,
        panel_art_layout, partition_monitors, ph_scale, preview_topology, sample_film_rgb,
        suspect_evidence_text,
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
            hardware_switch_kind: "none".to_owned(),
            needs_smart_pairing: false,
            remote_light: -1,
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
    fn topology_validates_contract_bounds() {
        assert!(sample_topology().valid());

        let mut t = sample_topology();
        t.monitors = (1..=33).map(|id| sample_monitor(id, vec![])).collect();
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors[0].id = 0;
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors.push(sample_monitor(1, vec![sample_port(102, 0)]));
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors[0].ports = (1..=9).map(|id| sample_port(id, 0)).collect();
        assert!(!t.valid());

        let mut t = sample_topology();
        t.monitors.push(sample_monitor(2, vec![sample_port(101, 0)]));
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
    fn encode_panel_film_png_is_valid_monochrome_png() {
        let png = encode_panel_film_png();
        assert_eq!(&png[0..8], &[137, 80, 78, 71, 13, 10, 26, 10]);

        // Walk every PNG chunk and verify lengths, order, IHDR fields, and CRC-32.
        let mut cursor = 8usize;
        let mut seen = Vec::new();
        while cursor < png.len() {
            let len = u32::from_be_bytes(png[cursor..cursor + 4].try_into().unwrap()) as usize;
            let ctype: [u8; 4] = png[cursor + 4..cursor + 8].try_into().unwrap();
            let body_end = cursor + 8 + len;
            let stored_crc =
                u32::from_be_bytes(png[body_end..body_end + 4].try_into().unwrap());
            let computed_crc = crc32(&png[cursor + 4..body_end]);
            assert_eq!(stored_crc, computed_crc, "CRC mismatch for {:?}", ctype);

            if &ctype == b"IHDR" {
                assert_eq!(len, 13);
                let w = u32::from_be_bytes(png[cursor + 8..cursor + 12].try_into().unwrap());
                let h = u32::from_be_bytes(png[cursor + 12..cursor + 16].try_into().unwrap());
                assert_eq!(w, FILM_DIM as u32);
                assert_eq!(h, FILM_DIM as u32);
                assert_eq!(png[cursor + 16], 8);
                assert_eq!(png[cursor + 17], 6);
            }
            seen.push(ctype);
            cursor = body_end + 4;
        }
        assert_eq!(cursor, png.len());
        assert_eq!(seen, vec![*b"IHDR", *b"IDAT", *b"IEND"]);

        // Verify GPUI's real PNG decoder accepts the generated bytes and yields 128×128 RGBA.
        let decoded = gpui::Image::from_bytes(gpui::ImageFormat::Png, png)
            .to_image_data(gpui::SvgRenderer::new(std::sync::Arc::new(())))
            .expect("gpui PNG decoder must accept panel film PNG");
        let sz = decoded.size(0);
        assert_eq!(sz.width.0, FILM_DIM as i32);
        assert_eq!(sz.height.0, FILM_DIM as i32);

        // Every gradient sample must be near-neutral obsidian metallic gray (zero web blue).
        for step in 0..=100 {
            let [r, g, b] = sample_film_rgb(step as f32 / 100.0);
            let max_ch = r.max(g).max(b);
            let min_ch = r.min(g).min(b);
            assert!(
                max_ch - min_ch <= 12,
                "non-monochrome RGB ({r},{g},{b}) at step {step}"
            );
            assert_ne!([r, g, b], [0x00, 0x71, 0xe3]);
            assert_ne!([r, g, b], [0x00, 0x7a, 0xff]);
        }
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
        let ids: Vec<u32> = merge_candidates(&all, &a).into_iter().map(|m| m.id).collect();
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
            let active_fg = crate::motion::mix(kit.sub, kit.face, 1.0);
            let active_bg = kit.ink;
            assert!(
                (luma(active_fg) - luma(active_bg)).abs() > 0.55,
                "active layout_tab text vs ink pill lacks contrast for dark={dark}, soft={soft}"
            );
            let inactive_fg = crate::motion::mix(kit.sub, kit.face, 0.0);
            assert!(
                (luma(inactive_fg) - luma(kit.pad)).abs() > 0.25,
                "inactive layout_tab text vs pad track lacks contrast for dark={dark}, soft={soft}"
            );
        }
    }
}
