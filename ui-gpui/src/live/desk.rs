//! The workbench is another view of the production display, peer and audio DTOs.
//! Keep native commands and their guards shared with the tray and display manager.
use super::*;
mod manager;
mod sources;
use panel::{V27Brightness, V27Card, V27LightTarget, V27Power, V27Routes};
pub(crate) use sources::SourcePicker;
use topology::{TopoMonitor, Topology};

#[derive(Serialize)]
pub(super) struct IdentifyLabel {
    monitor: u32,
    screen: u32,
    number: usize,
    name: String,
}

impl State {
    // Spatial identification uses the overview numbers, before spatial sorting.
    // Only native hosts can translate these session handles to physical endpoints.
    pub(super) fn identify_labels(&self) -> Vec<IdentifyLabel> {
        let (rows, _) = desk_rows(self);
        let has_topology = self.topo().is_some();
        rows.into_iter()
            .filter(|r| r.key != 0 && (1..=32).contains(&r.number))
            .map(|r| {
                let mut name = r.card.name;
                name.retain(|ch| !ch.is_control() && !matches!(ch, '\u{2028}' | '\u{2029}'));
                name.truncate(name.floor_char_boundary(256));
                IdentifyLabel {
                    monitor: if has_topology { r.key } else { 0 },
                    screen: r.local.unwrap_or(0),
                    number: r.number,
                    name: if name.trim().is_empty() {
                        "显示器".into()
                    } else {
                        name
                    },
                }
            })
            .collect()
    }

    pub(crate) fn inspector_key(&self) -> (&'static str, usize) {
        if self.selected_topo != 0 {
            ("inspect-topology", self.selected_topo as usize)
        } else {
            ("inspect-screen", self.selected as usize)
        }
    }

    /// The tray includes remote monitors in the same order as the host
    /// snapshot. Only the workbench filters and sorts by physical position.
    pub(crate) fn quick_panels(&self, power: bool, light: bool) -> Vec<panel::QuickPanel> {
        all_rows(self, power, light)
            .into_iter()
            .map(|mut r| {
                // Match the workbench menu. Provisional reports on a merged
                // screen are not confirmed inputs. Keep all host actions intact.
                if r.needs_choice
                    && let V27Routes::Switch(routes) = &mut r.card.routes
                {
                    for route in routes {
                        route.active = false;
                    }
                }
                let size = r
                    .millimetres
                    .map(|(w, h)| (w as f32, h as f32))
                    .or_else(|| r.pixels.map(|(w, h)| (w as f32, h as f32)));
                if !r.card.asleep
                    && let Some(inches) = r.inches()
                {
                    r.card.subtitle = format!("{inches} · {}", r.card.subtitle);
                }
                panel::QuickPanel {
                    card: r.card,
                    size,
                    select: Some(r.select),
                    number: r.number,
                    pending: r.pending,
                }
            })
            .collect()
    }

    pub(crate) fn quick_outputs(&self) -> &[audio::Track] {
        self.snapshot.audio.as_ref().map_or(&[], |m| &m.outputs)
    }

    pub(crate) fn quick_output(&self) -> Option<(&audio::Track, u32)> {
        let track = self.quick_outputs().iter().find(|t| t.active)?;
        let volume = self
            .pending_for(track.id, "audio.volume")
            .map_or(track.volume, |r| r.value)
            .min(100);
        Some((track, volume))
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
struct Rect {
    x: f64,
    y: f64,
    w: f64,
    h: f64,
}

impl Rect {
    fn calibrated([x, y, w, h]: [i32; 4]) -> Option<Self> {
        (x.unsigned_abs() <= 1_000_000_000
            && y.unsigned_abs() <= 1_000_000_000
            && (1..=100_000_000).contains(&w)
            && (1..=100_000_000).contains(&h))
        .then(|| Self {
            x: x as f64 / 1000.,
            y: y as f64 / 1000.,
            w: w as f64 / 1000.,
            h: h as f64 / 1000.,
        })
    }
    fn union(self, next: Self) -> Self {
        let x = self.x.min(next.x);
        let y = self.y.min(next.y);
        Self {
            x,
            y,
            w: (self.x + self.w).max(next.x + next.w) - x,
            h: (self.y + self.h).max(next.y + next.h) - y,
        }
    }
    fn fit(self, width: f32, height: f32) -> (Self, f64) {
        let (w, h) = (width as f64, height as f64);
        // A larger window can show more detail in the table. Keep even an
        // ultrawide desktop within the normal preview width and center it.
        let scale = ((w.min(972.) - 30.).max(1.) / self.w).min((h - 26.).max(1.) / self.h);
        let frame = Self {
            x: (w - self.w * scale) * 0.5,
            y: (h - self.h * scale) * 0.5,
            w: self.w * scale,
            h: self.h * scale,
        };
        (frame, scale)
    }
}

fn oriented_mm(width: u32, height: u32, portrait: bool) -> Option<(f64, f64)> {
    if !(1..=100_000).contains(&width) || !(1..=100_000).contains(&height) {
        return None;
    }
    let (w, h) = (width as f64, height as f64);
    Some(if (height > width) != portrait {
        (h, w)
    } else {
        (w, h)
    })
}

struct ScreenRow {
    card: V27Card,
    key: u32,
    select: Action,
    local: Option<u32>,
    shared_rename: bool,
    selected: bool,
    pending: bool,
    needs_choice: bool,
    number: usize,
    host: String,
    port: String,
    millimetres: Option<(f64, f64)>,
    pixels: Option<(u32, u32)>,
    frame: Option<Rect>,
}

impl ScreenRow {
    fn topology(l: &State, topo: &Topology, mon: &TopoMonitor, power: bool, light: bool) -> Self {
        let local = l.screen(mon.display_key);
        let card = build_topo_v27_card(l, topo, mon, power, light);
        let active = mon.ports.iter().find(|p| p.active && p.detected);
        let host = if mon.offline {
            "未连接"
        } else if mon.off {
            "已软关闭"
        } else if mon.needs_active_choice {
            "待确认"
        } else if let Some(name) = active.and_then(|p| {
            topology::host_name_for(&topo.hosts, p.host)
                .or_else(|| model::HOSTS.get(p.host as usize).copied())
        }) {
            name
        } else if mon.active_on_local || (mon.builtin && local.is_some()) {
            topo.hosts
                .iter()
                .find(|h| h.local)
                .map_or(model::HOSTS[LOCAL], |h| &h.name)
        } else {
            "信号源未知"
        };
        let port = if mon.builtin {
            "内置"
        } else if mon.needs_active_choice || mon.offline {
            ""
        } else {
            active.map(|p| p.label.as_str()).unwrap_or("")
        };
        let pending = mon
            .ports
            .iter()
            .any(|p| l.pending_for(p.id, "layout.topo.activate").is_some())
            || l.pending_for(mon.display_key, "input").is_some();
        let frame = mon.desktop_um.and_then(Rect::calibrated);
        let millimetres = frame
            .map(|f| (f.w, f.h))
            .or_else(|| oriented_mm(mon.mm_w, mon.mm_h, mon.portrait))
            .or_else(|| local.and_then(|s| oriented_mm(s.mm_w, s.mm_h, mon.portrait)));
        let pixels = (mon.px_w > 1 && mon.px_h > 1)
            .then_some((mon.px_w, mon.px_h))
            .or_else(|| local.filter(|s| s.has_mode()).map(|s| (s.width, s.height)));
        Self {
            card,
            key: mon.id,
            select: Device(Op::SelectTopo(mon.id)),
            local: local.map(|s| s.key),
            shared_rename: mon.shared_rename_handle().is_some(),
            selected: l.selected_topo == mon.id,
            pending,
            needs_choice: mon.needs_active_choice,
            number: 0,
            host: host.to_owned(),
            port: port.to_owned(),
            millimetres,
            pixels,
            frame,
        }
    }

    fn attached(l: &State, s: &Screen, power: bool, light: bool) -> Self {
        let card = build_fallback_v27_card(l, s, power, light);
        let current = s.ports.iter().find(|p| p.code == s.input);
        let host = if s.off {
            "已软关闭"
        } else if s.builtin {
            model::HOSTS[LOCAL]
        } else {
            current
                .and_then(|p| model::HOSTS.get(p.host as usize))
                .copied()
                .unwrap_or("信号源未知")
        };
        let port = if s.builtin {
            "内置"
        } else {
            current.map_or("", |p| &p.label)
        };
        Self {
            card,
            key: s.key,
            select: Device(Op::Select(s.key)),
            local: Some(s.key),
            shared_rename: false,
            selected: l.selected_topo == 0 && l.selected == s.key,
            pending: l.pending_for(s.key, "input").is_some(),
            needs_choice: false,
            number: 0,
            host: host.to_owned(),
            port: port.to_owned(),
            millimetres: oriented_mm(
                s.mm_w,
                s.mm_h,
                if s.has_mode() {
                    s.height > s.width
                } else {
                    s.mm_h > s.mm_w
                },
            ),
            pixels: s.has_mode().then_some((s.width, s.height)),
            frame: None,
        }
    }

    fn inches(&self) -> Option<String> {
        self.millimetres.map(|(w, h)| {
            let size = format!("{:.1}", w.hypot(h) / 25.4);
            format!("{}″", size.trim_end_matches(".0"))
        })
    }
}

/// Keep the physical desk identical to the local workbench. Other displays
/// remain reachable without assigning them fabricated positions or ports.
fn desk_rows(l: &State) -> (Vec<ScreenRow>, Vec<ScreenRow>) {
    let rows = all_rows(l, true, true);
    let (local, mut others): (Vec<_>, Vec<_>) = if let Some(topo) = l.topo() {
        let here = overview_local_monitors(topo);
        rows.into_iter()
            .partition(|r| here.iter().any(|m| m.id == r.key))
    } else {
        (rows, vec![])
    };
    // Match the inspector's catalogue, including physical screens that are
    // present in the display snapshot but not yet in the paired topology.
    let topo = l.topo();
    for screen in &l.snapshot.displays {
        if !screen.physical()
            || topo.is_some_and(|t| !t.monitors.iter().any(|m| m.display_key == screen.key))
        {
            others.push(ScreenRow::attached(l, screen, false, false));
        }
    }
    (local, others)
}

#[cfg(test)]
fn collect_rows(l: &State) -> Vec<ScreenRow> {
    desk_rows(l).0
}

fn all_rows(l: &State, power: bool, light: bool) -> Vec<ScreenRow> {
    let mut rows: Vec<_> = if let Some(topo) = l.topo() {
        topo.monitors
            .iter()
            .map(|mon| ScreenRow::topology(l, topo, mon, power, light))
            .collect()
    } else {
        l.snapshot
            .attached_screens(false)
            .map(|s| ScreenRow::attached(l, s, power, light))
            .collect()
    };
    number_rows(&mut rows);
    rows
}

fn number_rows(rows: &mut [ScreenRow]) {
    // Assign numbers before spatial sorting. Preserve the suffixes of a pair
    // with the same model name, even when the #2 panel stands on the left.
    let mut used = HashSet::new();
    for row in rows.iter_mut() {
        if let Some(n) = row
            .card
            .name
            .strip_suffix(')')
            .and_then(|s| s.rsplit_once(" ("))
            .and_then(|(_, v)| v.parse::<usize>().ok())
            .filter(|n| (1..=32).contains(n))
            && used.insert(n)
        {
            row.number = n;
        }
    }
    let mut ids = (1..).filter(|v| !used.contains(v));
    for row in rows.iter_mut() {
        if row.number == 0 {
            row.number = ids.next().unwrap_or(0);
        }
    }
}

#[derive(Default)]
struct Scene {
    bounds: Option<Rect>,
    unplaced: bool,
    ratio_only: bool,
}

impl Scene {
    fn arrange(rows: &mut [ScreenRow]) -> Self {
        // Uncalibrated panels are appended separately. Never reflow a calibrated
        // rectangle or substitute a same-name display's position.
        let mut bounds = rows.iter().filter_map(|r| r.frame).reduce(Rect::union);
        let mut scene = Self::default();
        for r in rows.iter_mut().filter(|r| r.frame.is_none()) {
            scene.unplaced = true;
            let (w, h) = if let Some(size) = r.millimetres {
                size
            } else if let Some((w, h)) = r.pixels {
                scene.ratio_only = true;
                // Resolution alone carries no physical-size information.
                // Use a common diagonal for these labelled schematic tiles.
                let k = 520. / (w as f64).hypot(h as f64);
                (w as f64 * k, h as f64 * k)
            } else {
                continue;
            };
            let frame = Rect {
                x: bounds.map_or(0., |b| b.x + b.w + 24.),
                y: bounds.map_or(0., |b| b.y + (b.h - h) * 0.5),
                w,
                h,
            };
            r.frame = Some(frame);
            bounds = Some(bounds.map_or(frame, |b| b.union(frame)));
        }
        Self::spatial_order(rows);
        scene.bounds = bounds;
        scene
    }

    fn spatial_order(rows: &mut [ScreenRow]) {
        rows.sort_by(|a, b| match (a.frame, b.frame) {
            (Some(a), Some(b)) => a.x.total_cmp(&b.x).then_with(|| a.y.total_cmp(&b.y)),
            (Some(_), None) => std::cmp::Ordering::Less,
            (None, Some(_)) => std::cmp::Ordering::Greater,
            _ => std::cmp::Ordering::Equal,
        });
    }
}

// The bezel surrounds a dark panorama in both appearances.
pub(super) const SCREEN_BEZEL: u32 = 0x20252a;
pub(super) const SCREEN_SHADOW: u32 = 0x14233127;

// A single texture spans the complete calibrated desktop including empty space.
// Workbench and spatial arrangement clip that texture inside each physical bezel.
pub(super) fn panorama(dx: f32, dy: f32, width: f32, height: f32) -> Img {
    art(11)
        .absolute()
        .left(ui(-dx))
        .top(ui(-dy))
        .w(ui(width))
        .h(ui(height))
        .object_fit(ObjectFit::Fill)
}

fn wallpaper_alpha(brightness: &V27Brightness) -> f32 {
    match brightness {
        V27Brightness::Available { value, .. } => (0.65 + *value as f32 * 0.0045).min(1.),
        V27Brightness::Hidden | V27Brightness::Unavailable => 1.,
    }
}

impl Kit {
    // Let the same low-chroma wash follow each material's content surface.
    pub(super) fn display_selection_tint(&self) -> Rgba {
        self.ink.opacity(if self.m.dark { 0.05 } else { 0.065 })
    }

    fn desk_choice(&self, id: &str, action: Action, selected: bool) -> Button {
        if self.m.soft && selected {
            self.pressable(act_plain(id, action), true)
        } else {
            self.keycap(id, action)
        }
    }

    // Navigation labels and menu rows stay flat until pressed.
    fn desk_link(&self, id: &str, action: Action) -> Button {
        if self.m.soft {
            act_plain(id, action).hover(|s| s.bg(self.pad)).active(|s| {
                s.bg(self.surface(Finish::Highlight))
                    .shadow(self.shadow(true))
            })
        } else {
            act(id, action)
        }
    }

    fn desk_secondary(&self, id: &str, action: Action) -> Button {
        if self.liquid() {
            self.quiet_plate(id, act_plain(id, action), 12.)
        } else {
            self.desk_link(id, action)
        }
    }

    pub(super) fn screen_badge(&self, title: &str, detail: &str, w: f32, h: f32) -> Div {
        let tight = w < 95. || h < 66.;
        // Absorb width changes in padding before truncating a device name.
        // Avoid losing characters as a portrait tile grows past 95pt.
        let space = ((w - 80.) / 32.).clamp(0., 1.);
        col()
            .relative()
            .items_center()
            .max_w(ui((w - 8. - 4. * space).max(40.)))
            .text_color(rgb(0xffffff))
            .when(!self.m.soft || self.comfort.contrast || tight, |d| {
                d.bg(self.surface(Finish::Badge))
            })
            .rounded(ui(if w < 130. || h < 86. { 11. } else { 15. }))
            .px(ui(3. + 10. * space))
            .py(ui(if tight { 3. } else { 6. }))
            .when(!self.m.soft && !self.liquid(), |d| {
                d.shadow(vec![shade(1., 3., 0x14182022)])
            })
            .child(bold(title.to_owned(), 14.).max_w_full().truncate())
            .when(!detail.is_empty() && h >= 52., |d| {
                d.child(txt(detail.to_owned(), 11.5).max_w_full().truncate())
            })
    }

    pub(crate) fn desk_header(&self, l: &State) -> Div {
        row()
            .h(ui(DeskLayout::HEADER_HEIGHT))
            .w_full()
            .flex_none()
            .justify_between()
            .child(self.layout_tabs())
            .child(
                row()
                    .gap(ui(8.))
                    .when(
                        self.m.page <= 1
                            && !cfg!(windows)
                            && l.snapshot.displays.iter().any(|d| d.off && d.physical()),
                        |d| d.child(self.pill("全部开启", Device(Op::All), "power")),
                    )
                    .when(l.hardware_busy() && l.hardware_available(), |d| {
                        d.child(self.pill("切源进度", Device(Op::Hardware), "swap"))
                    }),
            )
    }

    fn desk_other_displays(&self, l: &State, rows: &[ScreenRow]) -> Div {
        let open = self.m.desk_extras;
        let header = self
            .desk_link("desk-extras", Action::ToggleDeskExtras)
            .h(ui(44.))
            .w_full()
            .px(ui(16.))
            .gap(ui(8.))
            .child(icon("monitor", 16.).text_color(self.sub))
            .child(bold("其他显示器", 13.))
            .child(self.count(rows.len()))
            .child(div().flex_1())
            .child(icon(if open { "chevron-down" } else { "right" }, 15.).text_color(self.sub));
        let mut group = self.card().w_full().overflow_hidden().child(header);
        if open {
            for r in rows {
                let name = r.card.name.clone();
                let label = match r.select {
                    Device(Op::Select(key)) => l
                        .screen(key)
                        .map_or("显示器", Screen::kind_label)
                        .to_owned(),
                    _ if r.card.asleep || r.needs_choice => r.host.clone(),
                    _ => format!("远端 · {}", r.host),
                };
                group = group.child(
                    self.desk_link(&format!("desk-extra-{}", r.card.id), r.select)
                        .on_click(|_, _, _| dispatch(Page(1)))
                        .w_full()
                        .h(ui(45.))
                        .px(ui(16.))
                        .gap(ui(8.))
                        .border_t_1()
                        .border_color(self.line)
                        .when(r.selected, |d| {
                            d.bg(self.surface(Finish::Highlight)).text_color(self.ink)
                        })
                        .child(
                            icon(
                                if r.card.builtin_host.is_some() {
                                    "laptop"
                                } else {
                                    "monitor"
                                },
                                16.,
                            )
                            .text_color(self.sub),
                        )
                        .child(bold(name, 13.).flex_1().min_w_0().truncate())
                        .child(
                            txt(label, 12.)
                                .max_w(relative(0.4))
                                .truncate()
                                .text_color(self.sub),
                        )
                        .child(icon("right", 14.).text_color(self.sub)),
                );
            }
        }
        group
    }

    fn desk_canvas(
        &self,
        rows: &[ScreenRow],
        scene: &Scene,
        hover: Option<u32>,
        width: f32,
        height: f32,
        drawer: bool,
    ) -> Div {
        let mut canvas = row()
            .relative()
            .w_full()
            .h(ui(height))
            .flex_none()
            .justify_center()
            .child(super::grid::grid(self.sub, true))
            .when(drawer, |d| {
                d.child(
                    div()
                        .absolute()
                        .inset_0()
                        .id("desk-dismiss-drawer")
                        .on_click(|_, _, _| dispatch(Page(0))),
                )
            });
        let Some(bounds) = scene.bounds else {
            return canvas.child(
                col()
                    .items_center()
                    .gap(ui(8.))
                    .child(icon("monitor", 32.).text_color(self.sub))
                    .child(bold(
                        if rows.is_empty() {
                            "本机未检测到物理显示器"
                        } else {
                            "尚未读取到屏幕尺寸"
                        },
                        14.,
                    ))
                    .child(self.pill("重新检测", Device(Op::Refresh), "reset")),
            );
        };
        let hint = if scene.ratio_only {
            "缺少物理尺寸的屏幕仅按分辨率示意"
        } else if scene.unplaced && rows.len() > 1 {
            "未定位的屏幕按尺寸示意"
        } else {
            ""
        };
        let (image, k) = bounds.fit(width, height - if hint.is_empty() { 0. } else { 17. });
        // Draw the selected screen last so it remains reachable with mirrored
        // or otherwise overlapping placements. Every tile has a matching row.
        for r in rows
            .iter()
            .filter(|r| !r.selected)
            .chain(rows.iter().filter(|r| r.selected))
        {
            let Some(frame) = r.frame else {
                continue;
            };
            let (dx, dy) = (
                ((frame.x - bounds.x) * k) as f32,
                ((frame.y - bounds.y) * k) as f32,
            );
            let (x, y, w, h) = (
                image.x as f32 + dx,
                image.y as f32 + dy,
                (frame.w * k) as f32,
                (frame.h * k) as f32,
            );
            if w < 1. || h < 1. {
                continue;
            }
            let lit = r.selected || hover == Some(r.key);
            let radius = 6.0_f32.min(w.min(h) * 0.12);
            let key = r.key;
            let mut tile = self
                .keycap(&format!("desk-map-{}", r.card.id), r.select)
                .when(drawer, |d| d.occlude())
                .absolute()
                .left(ui(x))
                .top(ui(y))
                .w(ui(w))
                .h(ui(h))
                .rounded(ui(radius))
                .when(!self.comfort.contrast, |d| {
                    d.shadow(if lit {
                        vec![shade(3., 14., SCREEN_SHADOW), shade(2., 5., 0x19302a20)]
                    } else {
                        vec![shade(3., 8., 0x0d131a40)]
                    })
                })
                .on_hover(move |v, _, _| dispatch(Device(Op::DeskHover(key, *v))))
                .on_click(|e, _, _| {
                    if e.click_count() >= 2 {
                        dispatch(Page(1))
                    }
                });
            if let Some(key) = r.local {
                tile = tile.on_mouse_down(MouseButton::Right, move |_, _, _| {
                    dispatch(Device(Op::Options(key, None)))
                });
            }
            // Each viewport clips the very same image at the same scale, including
            // the physical gaps between screens. The bezel does not resize it.
            let rim = (w.min(h) * 0.05).min(4.);
            let trim = rim * 0.8;
            let mut surface = row()
                .absolute()
                .left(ui(trim))
                .top(ui(trim))
                .w(ui(w - 2. * trim))
                .h(ui(h - 2. * trim))
                .justify_center()
                .rounded(ui(radius))
                .overflow_hidden()
                .bg(rgb(SCREEN_BEZEL))
                .when(!r.card.asleep, |d| {
                    d.child(
                        panorama(dx + trim, dy + trim, image.w as f32, image.h as f32)
                            .when(self.liquid(), |image| {
                                image.opacity(wallpaper_alpha(&r.card.brightness))
                            }),
                    )
                });
            // Soft captions sit directly on the panorama. Darken only the
            // center behind the text, not the selected bezel or the whole image.
            if self.m.soft && !self.comfort.contrast && w >= 95. && h >= 66. {
                // GPUI fits an SVG by width and centers it. Keep that aspect
                // and tint, but cache one alpha mask instead of rasterizing a
                // new one at every monitor width during live resize.
                let inner = w - 2. * trim;
                let scale = inner / 136.;
                surface = surface.child(gpui::svg()
                    .data(br##"<svg xmlns="http://www.w3.org/2000/svg" width="136" height="96" viewBox="0 0 136 96" preserveAspectRatio="none"><defs><radialGradient id="s" r="56%"><stop offset="0%" stop-color="white" stop-opacity=".67"/><stop offset="37%" stop-color="white" stop-opacity=".48"/><stop offset="100%" stop-color="white" stop-opacity="0"/></radialGradient></defs><rect width="136" height="96" fill="url(#s)"/></svg>"##.as_slice())
                    .absolute()
                    .left(ui((inner - 136.) / 2.))
                    .top(ui((h - 2. * trim - 96.) / 2.))
                    .w(ui(136.))
                    .h(ui(96.))
                    .with_transformation(gpui::Transformation::scale(gpui::size(scale, scale)))
                    .text_color(rgb(0x0b111c)));
            }
            if w >= 62. && h >= 38. {
                surface = surface.child(self.screen_badge(&r.host, &r.port, w, h));
            }
            if w >= 30. && h >= 30. && (h >= 74. || w < 62.) {
                let inset = ((w.min(h) - 64.) * 0.5).clamp(5., 11.) - trim;
                surface = surface.child(
                    row()
                        .absolute()
                        .left(ui(inset))
                        .top(ui(inset))
                        .size(ui(20.))
                        .rounded_full()
                        .justify_center()
                        .bg(if lit {
                            rgb(0xf1f4f6).into()
                        } else {
                            self.surface(Finish::Badge)
                        })
                        .border_1()
                        .border_color(rgba(0xffffff50))
                        .text_color(rgb(if lit { 0x181b20 } else { 0xffffff }))
                        .child(bold(r.number.to_string(), 11.)),
                );
            }
            let bezel = div()
                .absolute()
                .inset_0()
                .size_full()
                .rounded(ui(radius))
                .border(ui(rim))
                .border_color(rgb(SCREEN_BEZEL));
            tile = tile.child(surface).child(bezel);
            if lit {
                tile = tile.child(
                    div()
                        .absolute()
                        .inset_0()
                        .size_full()
                        .rounded(ui(radius))
                        .border(ui(1.8))
                        .border_color(self.jade),
                );
            }
            if r.card.builtin_host.is_some() && w >= 36. {
                tile = tile.child(
                    div()
                        .absolute()
                        .bottom(ui(-3.))
                        .left(ui(-5.))
                        .w(ui(w + 10.))
                        .h(ui(4.))
                        .rounded_full()
                        .bg(rgb(0x9ca8ab))
                        .border_t_1()
                        .border_color(rgb(0xd8dcde))
                        .when(!self.m.soft, |d| d.shadow_sm()),
                );
            }
            canvas = canvas.child(tile);
        }
        canvas.when(!hint.is_empty(), |d| {
            d.child(txt(hint, 11.).absolute().bottom_0().text_color(self.sub))
        })
    }
}

// The same measurements position the header and the cells. On narrow windows
// controls move below the identity row, keeping their original hit targets.
struct Columns {
    stacked: bool,
    narrow: bool,
    inset: f32,
    gap: f32,
    name: f32,
    route: f32,
    light: f32,
    base: f32,
    header: f32,
}
impl Columns {
    fn for_width(width: f32, compact: bool) -> Self {
        let stacked = width < 732.;
        let narrow = width < 508.;
        let spare = ((width - 732.) / (850. - 732.)).clamp(0., 1.);
        let inset = 12. + 4. * spare;
        let gap = 10. + 6. * spare;
        let free = width - 2. * inset;
        let available = free - 3. * gap - 48.;
        let name = if stacked {
            free - 48. - gap
        } else {
            (available * 0.37).max(243.)
        };
        let route = if narrow {
            free
        } else if stacked {
            free * 0.55
        } else {
            (available * 0.355).max(218.)
        };
        let light = if narrow {
            free
        } else if stacked {
            free - gap - route
        } else {
            available - name - route
        };
        Self {
            stacked,
            narrow,
            inset,
            gap,
            name,
            route,
            light,
            base: if compact { 60. } else { 70. },
            header: if stacked {
                0.
            } else if compact {
                31.
            } else {
                36.
            },
        }
    }
    // The pop-up floats over the table. Extra ports never resize the desk.
    fn height(&self) -> f32 {
        if self.stacked {
            70. + 38. + if self.narrow { 38. } else { 0. }
        } else {
            self.base
        }
    }
}

impl Kit {
    fn desk_power(&self, r: &ScreenRow) -> Div {
        let id = format!("desk-power-{}", r.card.id);
        if r.pending {
            return row()
                .justify_center()
                .w(ui(48.))
                .flex_none()
                .child(txt("切换中", 11.).text_color(self.sub));
        }
        let action = match r.card.power {
            Some(V27Power::Off(a)) => self.btn(&id, a, "power", "", false).p_0().size(ui(35.)),
            Some(V27Power::Protected(a)) => self
                .btn(&id, a, "power", "", false)
                .p_0()
                .size(ui(35.))
                .opacity(0.52),
            Some(V27Power::Wake(Some(a))) => self
                .btn(&id, a, "", "唤醒", true)
                .px_0()
                .w(ui(48.))
                .h(ui(32.)),
            Some(V27Power::Redetect(a)) => self.btn(&id, a, "reset", "", false).p_0().size(ui(35.)),
            _ => {
                return row()
                    .justify_center()
                    .w(ui(48.))
                    .flex_none()
                    .child(icon("power", 17.).text_color(self.sub.opacity(0.54)));
            }
        };
        row().w(ui(48.)).flex_none().justify_center().child(action)
    }

    fn desk_routes(&self, r: &ScreenRow, width: f32) -> Div {
        let cell = col().flex_none().w(ui(width)).justify_center();
        if r.card.asleep {
            return cell.child(txt(r.host.clone(), 12.).text_center().text_color(self.sub));
        }
        if let Some(routes) = r.picker_routes() {
            return cell.child(self.source_trigger(r, routes));
        }
        let label = if r.port.is_empty() {
            r.host.clone()
        } else {
            format!("{} · {}", r.host, r.port)
        };
        cell.child(
            row()
                .justify_center()
                .gap(ui(6.))
                .text_color(self.sub)
                .when(r.card.builtin_host.is_some(), |d| {
                    d.child(icon("laptop", 16.).text_color(self.sub))
                })
                .child(txt(label, 12.).truncate()),
        )
    }

    fn desk_meter(&self, r: &ScreenRow, width: f32) -> Div {
        let cell = row().w(ui(width)).flex_none().justify_center().gap(ui(6.));
        if !r.card.asleep
            && let V27Brightness::Available {
                value,
                target: V27LightTarget::Live(key),
                ..
            } = r.card.brightness
        {
            let id = format!("lum-desk-{}", r.card.id);
            return cell
                .child(icon("sun", 17.).text_color(self.sub))
                .child(self.slider(id, value, move |v| Device(Op::Light(key, v))))
                .child(
                    txt(format!("{value}%"), 12.)
                        .w(ui(38.))
                        .flex_none()
                        .text_right()
                        .text_color(self.sub),
                );
        }
        let message = match r.card.power {
            Some(V27Power::RemoteOnly)
                if !r.card.asleep && !matches!(r.host.as_str(), "待确认" | "信号源未知") =>
            {
                format!("由 {} 管理", r.host)
            }
            _ if r.card.asleep => "暂不可用".to_string(),
            _ => "未读到亮度".to_string(),
        };
        cell.child(txt(message, 12.).text_color(self.sub).truncate())
    }

    fn desk_name(&self, r: &ScreenRow, width: f32) -> Div {
        let name_id = format!("desk-name-{}", r.card.id);
        let mut name = if self.liquid() {
            self.quiet_plate(&name_id, act_plain(&name_id, r.select), 13.)
        } else if self.m.soft && !self.comfort.contrast {
            self.desk_link(&name_id, r.select)
        } else {
            self.keycap(&name_id, r.select)
                .bg(self.surface(Finish::Control))
        }
        .on_click(|_, _, _| dispatch(Page(1)))
        .justify_start()
        .flex_1()
        .min_w_0()
        .h(ui(50.))
        .px(ui(8.))
        .rounded(ui(13.))
        .gap(ui(3.))
        .child(bold(r.card.name.clone(), 13.5).min_w_0().truncate())
        .child(icon("right", 13.).text_color(self.sub).flex_none());
        if let Some(key) = r.local {
            name = name.on_mouse_down(MouseButton::Right, move |_, _, _| {
                dispatch(Device(Op::Options(key, None)))
            });
        }
        let number = self
            .desk_link(&format!("desk-number-{}", r.card.id), r.select)
            .flex_none()
            .size(ui(26.))
            .rounded_full()
            .border_1()
            .border_color(self.line)
            .bg(self.surface(if r.selected {
                Finish::Highlight
            } else if self.m.soft {
                Finish::Selection
            } else {
                Finish::Control
            }))
            .text_color(if r.selected { self.ink } else { self.sub })
            .child(bold(r.number.to_string(), 12.));
        row()
            .w(ui(width))
            .flex_none()
            .child(number)
            .child(name)
            .when(r.local.is_some() || r.shared_rename, |d| {
                d.child(
                    self.desk_link(&format!("desk-rename-{}", r.card.id), r.select)
                        .on_click(|_, _, _| dispatch(Action::Modal(30)))
                        .size(ui(30.))
                        .flex_none()
                        .rounded_full()
                        .child(icon("pencil", 14.).text_color(self.sub)),
                )
            })
    }

    fn desk_table(&self, rows: &[ScreenRow], hover: Option<u32>, c: &Columns) -> Div {
        let mut table = self.card().w_full().rounded(ui(17.)).overflow_hidden();
        if !c.stacked {
            table = table.child(
                row()
                    .h(ui(c.header))
                    .flex_none()
                    .px(ui(c.inset))
                    .gap(ui(c.gap))
                    .text_color(self.sub)
                    .child(bold("显示器", 11.5).w(ui(c.name)))
                    .child(bold("信号源", 11.5).w(ui(c.route)).text_center())
                    .child(bold("亮度", 11.5).w(ui(c.light)).text_center())
                    .child(bold("电源", 11.5).w(ui(48.)).text_center()),
            );
        }
        for r in rows {
            let key = r.key;
            let name = self.desk_name(r, c.name);
            let route = self.desk_routes(r, c.route);
            let light = self.desk_meter(r, c.light);
            let power = self.desk_power(r);
            let row_items = if c.stacked {
                let controls = if c.narrow {
                    col().gap(ui(4.))
                } else {
                    row().gap(ui(c.gap))
                };
                col()
                    .gap(ui(5.))
                    .justify_center()
                    .child(row().gap(ui(c.gap)).child(name).child(power))
                    .child(controls.child(route).child(light))
            } else {
                row()
                    .gap(ui(c.gap))
                    .child(name)
                    .child(route)
                    .child(light)
                    .child(power)
            };
            table = table.child(
                row_items
                    .relative()
                    .flex_none()
                    .w_full()
                    .h(ui(c.height()))
                    .px(ui(c.inset))
                    .border_t_1()
                    .border_color(self.line)
                    .when(r.selected || hover == Some(key), |d| {
                        // Keep the row neutral so the leading marker and brightness
                        // fill remain distinct on both materials.
                        if self.comfort.contrast {
                            d.bg(self.surface(Finish::Highlight))
                        } else if hover == Some(key) {
                            d.bg(self.ink.opacity(0.055))
                        } else {
                            d.bg(self.display_selection_tint())
                        }
                    })
                    .when(r.selected, |d| {
                        d.child(
                            div()
                                .absolute()
                                .left_0()
                                .top(ui((c.height() - 30.) / 2.))
                                .h(ui(30.))
                                .w(ui(3.))
                                .rounded_full()
                                .bg(self.jade),
                        )
                    })
                    .id(SharedString::from(format!("desk-row-{}", r.card.id)))
                    .on_hover(move |v, _, _| dispatch(Device(Op::DeskHover(key, *v)))),
            );
        }
        table
    }
}

pub(crate) fn snap_mouse_speed(raw: u32, source_speed: Option<u32>) -> u32 {
    let raw = raw.clamp(25, 200);
    if let Some(src) = source_speed.map(|s| s.clamp(25, 200))
        && raw.abs_diff(src) <= 3
    {
        return src;
    }
    if raw.abs_diff(100) <= 3 {
        return 100;
    }
    raw
}

pub(crate) fn format_mouse_speed(speed: u32) -> String {
    format!("{:.2}×", speed.clamp(25, 200) as f32 / 100.0)
}

pub(crate) fn kvm_speed_enabled(l: &State) -> bool {
    l.snapshot
        .collaboration
        .as_ref()
        .is_some_and(|p| p.mouse_speed.is_some() && p.quick_kvm().is_some_and(|(_, on, _)| on))
}

impl Kit {
    fn desk_keyboard(&self, l: &State, width: f32, height: f32) -> Div {
        let control = l
            .snapshot
            .collaboration
            .as_ref()
            .and_then(|p| p.quick_kvm());
        let slider_enabled = kvm_speed_enabled(l);
        let speed = l.effective_mouse_speed();
        let source_speed = l.source_mouse_speed();
        let shown_speed = if slider_enabled {
            self.gestures
                .active("desk-kvm-speed")
                .and_then(|(_, v)| v)
                .unwrap_or(speed)
        } else {
            speed
        }
        .clamp(25, 200);
        let sub = control.map_or_else(
            || "连接设备后可用".to_owned(),
            |(peer, _, _)| format!("{} 与 {peer}", model::HOSTS[LOCAL]),
        );
        let destination = if control.is_some() { 4 } else { 3 };
        let mut body = row()
            .size_full()
            .gap(ui(10.))
            .px(ui(16.))
            .child(icon("mouse", 19.).text_color(self.sub).flex_none())
            .child(
                self.desk_secondary("desk-keyboard-page", Page(destination))
                    .w(ui((width * 0.33).clamp(96., 154.)))
                    .flex_none()
                    .min_w_0()
                    .justify_start()
                    .rounded(ui(12.))
                    .p(ui(5.))
                    .child(
                        col()
                            .gap(ui(3.))
                            .flex_1()
                            .min_w_0()
                            .child(
                                row()
                                    .gap(ui(3.))
                                    .child(bold("键鼠共享", 13.5))
                                    .child(icon("right", 13.).text_color(self.sub).flex_none()),
                            )
                            .child(txt(sub, 11.5).text_color(self.sub).truncate()),
                    ),
            )
            .child(self.speed_slider(
                "desk-kvm-speed",
                speed,
                25,
                200,
                source_speed,
                slider_enabled,
                move |raw| snap_mouse_speed(raw, source_speed),
                center::collaboration::mouse_speed,
            ))
            .child(
                txt(format_mouse_speed(shown_speed), 12.)
                    .text_color(self.sub)
                    .when(!slider_enabled, |d| d.opacity(0.45))
                    .w(ui(42.))
                    .text_right()
                    .flex_none(),
            );
        body = if let Some((_, on, action)) = control {
            body.child(self.live_switch("desk-cross", on, action))
        } else {
            body.child(
                self.btn("desk-connect", Page(3), "link", "", false)
                    .p_0()
                    .size(ui(32.)),
            )
        };
        self.card()
            .rounded(ui(17.))
            .w(ui(width))
            .h(ui(height))
            .child(body)
    }

    fn desk_audio(&self, l: &State, width: f32, height: f32) -> Div {
        let outputs = l.quick_outputs();
        let active = l.quick_output();
        let show = l.desk_outputs && !outputs.is_empty();
        let muted = active.is_some_and(|(t, _)| t.muted);
        let title = active.map_or(
            if outputs.is_empty() {
                "暂无输出设备"
            } else {
                "选择输出设备"
            },
            |(t, _)| &t.name,
        );
        let mut body = row().size_full().px(ui(15.)).gap(ui(10.));
        if let Some((track, _)) = active {
            body = body.child(
                self.btn(
                    &format!("desk-mute-{}", track.id),
                    Device(Op::Setting(track.id, "audio.mute", 0)),
                    if muted { "silent" } else { "sound" },
                    "",
                    false,
                )
                .p_0()
                .flex_none()
                .size(ui(34.)),
            );
        } else {
            body = body.child(icon("sound", 18.).text_color(self.sub));
        }
        let labels = col()
            .gap(ui(2.))
            .min_w_0()
            .w(ui((width * 0.45).clamp(115., 214.)))
            .flex_none()
            .items_start()
            .child(
                self.desk_secondary("desk-audio-page", Page(7))
                    .gap(ui(3.))
                    .h(ui(24.))
                    .rounded_full()
                    .px(ui(7.))
                    .on_click(|_, _, _| dispatch(Action::Mic(0)))
                    .child(bold("音频路由", 13.5))
                    .child(icon("right", 13.).text_color(self.sub))
                    .when(muted && width >= 330., |d| {
                        d.child(txt("已静音", 11.).text_color(self.sub))
                    }),
            )
            .child(if outputs.is_empty() {
                row()
                    .pl(ui(7.))
                    .child(txt(title.to_owned(), 11.5).text_color(self.sub).truncate())
            } else {
                let action = Device(Op::DeskOutputs(!show));
                let picker = if self.liquid() && !show {
                    self.quiet_plate(
                        "desk-output-picker",
                        act_plain("desk-output-picker", action),
                        12.5,
                    )
                } else {
                    self.desk_choice("desk-output-picker", action, show)
                        .bg(self.surface(Finish::Control))
                };
                row().max_w_full().child(
                    picker
                        .max_w_full()
                        .rounded_full()
                        .gap(ui(4.))
                        .px(ui(8.))
                        .h(ui(25.))
                        .child(
                            txt(title.to_owned(), 11.5)
                                .text_color(self.sub)
                                .min_w_0()
                                .truncate(),
                        )
                        .child(icon("chevron-down", 11.).text_color(self.sub)),
                )
            });
        body = body.child(labels);
        if let Some((track, volume)) = active {
            let id = track.id;
            body = body
                .child(
                    self.audio_slider(format!("desk-level-{id}"), volume, muted, move |v| {
                        Device(Op::Setting(id, "audio.volume", v))
                    }),
                )
                .child(
                    txt(format!("{volume}%"), 12.)
                        .text_color(self.sub)
                        .w(ui(38.))
                        .text_right()
                        .flex_none(),
                );
        } else {
            body = body
                .child(div().flex_1())
                .child(txt("音量不可调", 11.5).text_color(self.sub));
        }
        let mut card = self
            .card()
            .relative()
            .rounded(ui(17.))
            .w(ui(width))
            .h(ui(height))
            .child(body);
        if show {
            let popover = col()
                .id("desk-outputs")
                .occlude()
                .absolute()
                .bottom(ui(height - 8.))
                .left(ui(25.))
                .w(ui((width - 42.).min(340.)))
                .max_h(ui(215.))
                .overflow_y_scroll()
                .rounded(ui(16.))
                .p(ui(5.))
                .bg(self.surface(Finish::Popover))
                .shadow(self.floating())
                .on_mouse_down_out(|_, _, _| dispatch(Device(Op::DeskOutputs(false))))
                .children(outputs.iter().map(|track| {
                    let action = if track.active {
                        Device(Op::DeskOutputs(false))
                    } else {
                        Device(Op::Setting(track.id, "audio.focus", 0))
                    };
                    self.desk_link(&format!("desk-output-{}", track.id), action)
                        .on_click(|_, _, _| dispatch(Device(Op::DeskOutputs(false))))
                        .justify_start()
                        .flex_none()
                        .h(ui(35.))
                        .px(ui(10.))
                        .rounded(ui(11.))
                        .when(track.active, |d| {
                            d.bg(self.surface(Finish::Highlight))
                                .shadow(self.shadow(true))
                        })
                        .child(icon(&track.icon, 15.).text_color(self.sub))
                        .child(txt(track.name.clone(), 12.5).min_w_0().flex_1().truncate())
                        .when(track.active, |d| {
                            d.child(icon("check", 14.).text_color(self.accent))
                        })
                }));
            card = card.child(popover);
        }
        card
    }
}

struct DeskLayout {
    columns: Columns,
    gap: f32,
    panel: f32,
    stacked: bool,
    canvas_h: f32,
}

impl DeskLayout {
    const HEADER_HEIGHT: f32 = 36.;

    fn new(width: f32, height: f32, count: usize) -> Self {
        // Reserve the controls first. A resize only changes the canvas, never
        // all the rows at once. Dense multi-monitor desks keep 60pt rows.
        let compact = count > 3;
        let columns = Columns::for_width(width, compact);
        let gap = if compact { 9. } else { 14. };
        let panel = if compact { 64. } else { 74. };
        let stacked = width < 700.;
        let deck_h = if stacked { panel * 2. + gap } else { panel };
        let table = if count == 0 {
            0.
        } else {
            columns.header + count as f32 * columns.height() + gap
        };
        let reserved = Self::HEADER_HEIGHT + gap * 2. + table + deck_h + 2.;
        // The 1216 × 802 reference has 730pt below the window chrome. Let
        // the enclosing page scroll when the preview hits its minimum.
        let canvas_h = (height.min(730.) - reserved).clamp(164., 460.);
        Self {
            columns,
            gap,
            panel,
            stacked,
            canvas_h,
        }
    }
}

impl Kit {
    pub(crate) fn live_workbench(&self, l: &State, width: f32, height: f32, drawer: bool) -> Div {
        let (mut rows, others) = desk_rows(l);
        let scene = Scene::arrange(&mut rows);
        let DeskLayout {
            columns,
            gap,
            panel,
            stacked,
            canvas_h,
        } = DeskLayout::new(width, height, rows.len());
        let kvm_w = if stacked {
            width
        } else {
            (width - gap) * 0.5
        };
        let audio_w = if stacked { width } else { width - gap - kvm_w };
        let status = l.status_label();
        let deck = if stacked { col() } else { row() };
        col()
            .w_full()
            .flex_none()
            .gap(ui(gap))
            .child(
                self.desk_canvas(&rows, &scene, l.desk_hover, width, canvas_h, drawer)
                    .when(!status.is_empty(), |d| {
                        d.child(
                            txt(status.to_owned(), 12.)
                                .max_w_full()
                                .truncate()
                                .absolute()
                                .top_0()
                                .rounded_full()
                                .bg(self.surface(Finish::Popover))
                                .px(ui(12.))
                                .py(ui(5.))
                                .text_color(self.ink)
                                .when(!self.m.soft, |d| d.shadow_sm()),
                        )
                    }),
            )
            .when(!rows.is_empty(), |d| {
                d.child(self.desk_table(&rows, l.desk_hover, &columns))
            })
            .when(!others.is_empty(), |d| {
                d.child(self.desk_other_displays(l, &others))
            })
            .child(
                deck.gap(ui(gap))
                    .flex_none()
                    .child(self.desk_keyboard(l, kvm_w, panel))
                    .child(self.desk_audio(l, audio_w, panel)),
            )
    }
}

#[cfg(test)]
mod tests;
