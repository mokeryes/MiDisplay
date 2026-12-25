use super::*;
use model::Action::Zoom;
#[derive(Debug, Deserialize, PartialEq, Eq)]
pub(super) struct Tile {
    id: u32,
    name: String,
    host: usize,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}
#[derive(Debug, Deserialize, PartialEq, Eq)]
pub(super) struct Layout {
    tiles: Vec<Tile>,
    warp: bool,
    recommended: bool,
    active: bool,
    initiator: bool,
    available: bool,
    undo: bool,
    #[serde(default)]
    pub(super) topology: Option<super::topology::Topology>,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Drag {
    Start(u32, i32, i32),
    Move(i32, i32),
    Drop,
    Cancel,
}
#[derive(Clone, Copy, Default)]
pub(super) struct Motion {
    key: u32,
    x: i32,
    y: i32,
    dx: i32,
    dy: i32,
}
fn pack(dx: i32, dy: i32) -> u32 {
    ((dx.clamp(-32767, 32767) as u16 as u32) << 16) | dy.clamp(-32767, 32767) as u16 as u32
}
impl Layout {
    pub(super) fn can_calibrate(&self) -> bool {
        self.available && !self.active && !self.tiles.is_empty()
    }
    pub(super) fn valid(&self) -> bool {
        let mut ids = HashSet::new();
        self.tiles.len() <= 32
            && self
                .topology
                .as_ref()
                .is_none_or(super::topology::Topology::valid)
            && self.tiles.iter().all(|t| {
                t.id > 0
                    && ids.insert(t.id)
                    && t.host <= 1
                    && t.x.unsigned_abs() <= 1_000_000
                    && t.y.unsigned_abs() <= 1_000_000
                    && (1..=100_000).contains(&t.w)
                    && (1..=100_000).contains(&t.h)
            })
    }
}
impl State {
    pub(super) fn motion(&mut self, drag: Drag) -> Option<(u32, &'static str, u32)> {
        let l = self.snapshot.layout.as_ref()?;
        match drag {
            Drag::Start(key, x, y) if !l.active => {
                self.motion = Some(Motion {
                    key,
                    x,
                    y,
                    ..Default::default()
                })
            }
            Drag::Move(x, y) => {
                let d = self.motion.as_mut()?;
                d.dx = x - d.x;
                d.dy = y - d.y;
            }
            Drag::Drop => {
                let d = self.motion.take()?;
                if !l.active
                    && l.tiles.iter().any(|t| t.id == d.key)
                    && (d.dx.abs() > 3 || d.dy.abs() > 3)
                {
                    return Some((d.key, "layout.move", pack(d.dx, d.dy)));
                }
            }
            _ => self.motion = None,
        }
        None
    }
}
fn op(name: &'static str) -> Action {
    Device(Op::Setting(0, name, 0))
}
#[derive(Clone, Copy, Debug, PartialEq)]
enum Seam {
    Vertical { x: f32, top: f32, height: f32 },
    Horizontal { left: f32, y: f32, width: f32 },
}
fn host_label(host: usize) -> &'static str {
    crate::model::HOSTS.get(host).copied().unwrap_or("")
}
fn is_cross_host_seam(a: &Tile, b: &Tile) -> bool {
    a.host != b.host
}
// Use the rendered bounds (including transient drag offsets) so moving the
// leftmost / topmost screen never uncovers an empty part of the wallpaper.
fn panorama_bounds(tiles: &[(&Tile, f32, f32, f32, f32)]) -> Bounds<f32> {
    tiles
        .iter()
        .map(|&(_, x, y, w, h)| Bounds::new(point(x, y), size(w, h)))
        .reduce(|a, b| a.union(&b))
        .unwrap_or_default()
}

fn cross_host_seams(tiles: &[(&Tile, f32, f32, f32, f32)]) -> Vec<Seam> {
    let mut seams = Vec::new();
    for &(t1, x, y, w, h) in tiles {
        for &(t2, a, b, c, d) in tiles {
            if !is_cross_host_seam(t1, t2) {
                continue;
            }
            let (left, top) = (x.max(a), y.max(b));
            let (dx, dy) = ((x + w).min(a + c) - left, (y + h).min(b + d) - top);
            if (x + w - a).abs() < 1. && dy > 5. {
                seams.push(Seam::Vertical {
                    x: a,
                    top,
                    height: dy,
                });
            } else if (y + h - b).abs() < 1. && dx > 5. {
                seams.push(Seam::Horizontal {
                    left,
                    y: b,
                    width: dx,
                });
            }
        }
    }
    seams
}
impl Kit {
    pub(crate) fn physical_layout(&self, width: f32, height: f32) -> Option<Div> {
        with(|s| {
            s.snapshot.layout.as_ref().map(|l| {
                if self.m.layout_tab == 1 {
                    match l.topology.as_ref() {
                        Some(topo) => self.topology_view(topo, true, (width - 8.).max(272.)),
                        None => self.topology_empty(),
                    }
                } else {
                    // The canvas has 18pt horizontal insets, the topology sheet 22pt.
                    let canvas_width = if self.liquid() { width + 8. } else { width };
                    self.arrangement(l, s.motion, canvas_width, height)
                }
            })
        })
        .flatten()
    }
    fn arrangement(&self, l: &Layout, drag: Option<Motion>, width: f32, height: f32) -> Div {
        let glass = self.liquid();
        let stage_h = if glass {
            (height * 0.49).clamp(300., 510.)
        } else {
            505.
        };
        let mut head = row()
            .h(ui(34.))
            .gap(ui(8.))
            .child(bold("屏幕排列", 17.))
            .child(self.count(l.tiles.len()))
            .child(div().flex_1());
        if l.active {
            if l.initiator {
                head = head
                    .child(self.pill("取消", op("layout.cancel"), ""))
                    .child(self.btn("finish", op("layout.finish"), "", "完成校准", true))
            } else {
                head = head.child(txt("对端校准中", 13.))
            }
        } else {
            head = head
                .child(
                    self.pill(
                        "撤销",
                        if l.undo {
                            op("layout.undo")
                        } else {
                            Device(Op::Sync)
                        },
                        "reset",
                    )
                    .when(!l.undo, |d| d.opacity(0.36)),
                )
                .child(self.pill("识别屏幕", op("layout.identify"), "monitor"))
                .child(
                    self.btn(
                        "start",
                        if l.can_calibrate() {
                            op("layout.start")
                        } else {
                            Device(Op::Sync)
                        },
                        "",
                        "校准屏幕",
                        true,
                    )
                    .when(!l.can_calibrate(), |d| d.opacity(0.36)),
                )
        }
        let minx = l.tiles.iter().map(|t| t.x).min().unwrap_or(0);
        let miny = l.tiles.iter().map(|t| t.y).min().unwrap_or(0);
        let w = l
            .tiles
            .iter()
            .map(|t| t.x + t.w - minx)
            .max()
            .unwrap_or(1)
            .max(1) as f32;
        let h = l
            .tiles
            .iter()
            .map(|t| t.y + t.h - miny)
            .max()
            .unwrap_or(1)
            .max(1) as f32;
        let zoom = self.m.zoom;
        let fit_height = if glass { stage_h - 44. } else { 420. };
        let scale = ((width - 90.) / w).min(fit_height / h) * zoom as f32 / 100.;
        let point = move |p: Point<Pixels>| {
            (
                (f32::from(p.x) / scale).round() as i32,
                (f32::from(p.y) / scale).round() as i32,
            )
        };
        let mut stage = div()
            .id("stage")
            .h(ui(stage_h))
            .flex_none()
            .when(!glass, |d| d.bg(self.pad))
            .rounded(ui(19.))
            .relative()
            .overflow_hidden()
            .on_mouse_move(move |e, window, _| {
                if drag.is_some() && e.pressed_button == Some(MouseButton::Left) {
                    let (x, y) = point(e.position / crate::layout::scale(window));
                    dispatch(Device(Op::Arrange(Drag::Move(x, y))))
                }
            })
            .on_mouse_up(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Drop)))
            })
            .on_mouse_up_out(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Cancel)))
            });
        if glass {
            stage = stage.child(desk::dots(width, stage_h, self.sub));
        } else {
            let mut dots = String::new();
            for y in 0..32 {
                for x in 0..(width / 16.).ceil() as i32 {
                    dots.push_str(&format!("M{} {}h1", 8 + 16 * x, 8 + 16 * y))
                }
            }
            stage=stage.child(svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="505"><path d="{dots}" stroke="white"/></svg>"#).as_bytes()).text_color(self.sub.opacity(0.3)).absolute().size_full());
        }
        let mut tiles = Vec::new();
        for t in &l.tiles {
            let d = drag.filter(|d| d.key == t.id).unwrap_or_default();
            let x = ((t.x + d.dx - minx) as f32 - w / 2.) * scale + width / 2.;
            let y = ((t.y + d.dy - miny) as f32 - h / 2.) * scale + stage_h * 0.5;
            tiles.push((t, x, y, t.w as f32 * scale, t.h as f32 * scale));
        }
        tiles.sort_by_key(|(t, ..)| drag.is_some_and(|d| d.key == t.id));
        let panorama = panorama_bounds(&tiles);
        for &(t, x, y, w, h) in &tiles {
            let id = t.id;
            let host = host_label(t.host);
            let tile = col()
                .id(("layout", id as usize))
                .absolute()
                .items_center()
                .justify_center()
                .left(relative(x / width))
                .top(ui(y))
                .w(relative(w / width))
                .h(ui(h))
                .overflow_hidden();
            let tile = if glass {
                let moving = drag.is_some_and(|d| d.key == id);
                let radius = 6.0_f32.min(w.min(h) * 0.12);
                let rim = (w.min(h) * 0.05).min(4.);
                let trim = rim * 0.8;
                tile.rounded(ui(radius))
                    .bg(rgb(0x122421))
                    .child(
                        div()
                            .absolute()
                            .left(ui(trim))
                            .top(ui(trim))
                            .w(ui(w - 2. * trim))
                            .h(ui(h - 2. * trim))
                            .overflow_hidden()
                            .child(desk::panorama(
                                x - panorama.origin.x + trim,
                                y - panorama.origin.y + trim,
                                panorama.size.width,
                                panorama.size.height,
                            )),
                    )
                    // Arrangement IDs aren't display / topology keys. Use only
                    // the actual name and host reported with this physical tile.
                    .when(w >= 62. && h >= 38., |d| {
                        d.child(self.screen_badge(&t.name, host, w, h))
                    })
                    .child(
                        div()
                            .absolute()
                            .inset_0()
                            .size_full()
                            .rounded(ui(radius))
                            .border(ui(rim))
                            .border_color(if moving { self.jade } else { rgb(0x222a29) }),
                    )
                    .when(!l.active, |d| {
                        d.shadow(vec![shade(3., 8., 0x0d171630)])
                            .hover(|s| s.shadow(vec![shade(3., 14., 0x03b08050)]))
                    })
            } else {
                let badge = if host.is_empty() || w < 56. || h < 68. {
                    None
                } else if w >= 88. && h >= 82. {
                    Some(
                        row()
                            .flex_none()
                            .max_w_full()
                            .justify_center()
                            .mt(ui(2.))
                            .px(ui(8.))
                            .py(ui(1.))
                            .rounded_full()
                            .bg(self.pad)
                            .child(txt(host, 11.).text_color(self.sub).max_w_full().truncate())
                            .into_any_element(),
                    )
                } else {
                    Some(
                        txt(host, 11.)
                            .text_color(self.sub)
                            .max_w_full()
                            .truncate()
                            .into_any_element(),
                    )
                };
                tile.gap(ui(2.))
                    .px(ui(6.))
                    .bg(self.face)
                    .rounded(ui(9.))
                    .border_1()
                    .border_color(self.sub.opacity(0.65))
                    .child(self.logo(t.host, 32.))
                    .child(bold(t.name.clone(), 13.).max_w_full().truncate())
                    .when_some(badge, |d, b| d.child(b))
            };
            stage = stage.child(
                tile.when(!l.active, |d| {
                    d.when_else(
                        glass,
                        |d| {
                            d.cursor(if drag.is_some() {
                                CursorStyle::ClosedHand
                            } else {
                                CursorStyle::OpenHand
                            })
                        },
                        |d| d.cursor_pointer(),
                    )
                    .map(|b| self.pressable(b, drag.is_some_and(|drag| drag.key == id)))
                    .on_mouse_down(MouseButton::Left, move |e, window, _| {
                        let (x, y) = point(e.position / crate::layout::scale(window));
                        dispatch(Device(Op::Arrange(Drag::Start(id, x, y))))
                    })
                })
                .when(l.can_calibrate(), |d| {
                    d.on_mouse_down(MouseButton::Right, |_, _, _| dispatch(op("layout.start")))
                }),
            );
        }
        for seam_geom in cross_host_seams(&tiles) {
            let seam = div().absolute().rounded_full().when_else(
                self.m.soft,
                |d| d.bg(self.jade),
                |d| d.bg(rgb(0x34d399)).shadow(vec![shade(0., 8., 0x34d399aa)]),
            );
            stage = stage.child(match seam_geom {
                Seam::Vertical { x, top, height } => seam
                    .left(relative(x / width))
                    .top(ui(top))
                    .w(ui(3.))
                    .h(ui(height)),
                Seam::Horizontal { left, y, width: sw } => seam
                    .left(relative(left / width))
                    .top(ui(y))
                    .w(relative(sw / width))
                    .h(ui(3.)),
            });
        }
        if let Some(d) = drag
            && let Some(&(_, x, y, w, h)) = tiles.iter().find(|(t, ..)| t.id == d.key)
        {
            for &(other, a, b, c, e) in &tiles {
                if other.id == d.key {
                    continue;
                }
                for (moving, fixed) in [
                    (x, a),
                    (x + w, a + c),
                    (x + w, a),
                    (x, a + c),
                    (x + w / 2., a + c / 2.),
                ] {
                    if (moving - fixed).abs() < 12. * scale {
                        stage = stage.child(
                            div()
                                .absolute()
                                .left(ui(fixed))
                                .h_full()
                                .w(ui(1.))
                                .bg(self.ink.opacity(0.4)),
                        )
                    }
                }
                for (moving, fixed) in [
                    (y, b),
                    (y + h, b + e),
                    (y + h, b),
                    (y, b + e),
                    (y + h / 2., b + e / 2.),
                ] {
                    if (moving - fixed).abs() < 12. * scale {
                        stage = stage.child(
                            div()
                                .absolute()
                                .top(ui(fixed))
                                .w_full()
                                .h(ui(1.))
                                .bg(self.ink.opacity(0.4)),
                        )
                    }
                }
            }
        }
        if tiles.is_empty() {
            stage = stage
                .flex()
                .items_center()
                .justify_center()
                .child(txt("暂无活跃显示器", 14.))
        }
        self.card()
            .p(ui(18.))
            .gap(ui(16.))
            .child(head)
            .child(stage)
            .child(
                row()
                    .h(ui(32.))
                    .justify_between()
                    .child(
                        txt("拖动屏幕调整位置，靠近边缘或中心线时自动吸附。", 12.)
                            .text_color(self.sub),
                    )
                    .child(
                        row()
                            .child(div().w(ui(14.)).h(ui(4.)).bg(if self.m.soft {
                                self.jade
                            } else {
                                rgb(0x34d399)
                            }))
                            .child(txt("可跨接缝", 12.)),
                    )
                    .child(
                        row()
                            .child(self.pill("−", Zoom(zoom - 10), ""))
                            .child(self.pill(
                                &if zoom == 100 {
                                    "适应画布".to_owned()
                                } else {
                                    format!("{zoom}%")
                                },
                                Zoom(100),
                                "",
                            ))
                            .child(self.pill("+", Zoom(zoom + 10), "")),
                    ),
            )
            .child(
                self.item(60., true)
                    .child(bold("按物理尺寸跨屏", 14.))
                    .when(l.recommended, |r| {
                        r.child(txt("屏幕像素密度差异较大，推荐开启", 12.).text_color(self.sub))
                    })
                    .child(div().flex_1())
                    .child(self.live_switch(
                        "warp",
                        l.warp,
                        Device(Op::Setting(0, "layout.warp", u32::from(!l.warp))),
                    )),
            )
            .child(with(|s| self.live_status(s)).unwrap_or_else(div))
    }
}
#[cfg(test)]
mod tests {
    use super::{
        Drag, Layout, Seam, State, Tile, cross_host_seams, host_label, is_cross_host_seam, pack,
    };
    fn tile(id: u32, host: usize) -> Tile {
        Tile {
            id,
            name: "Mi Monitor".to_owned(),
            host,
            x: 0,
            y: 0,
            w: 100,
            h: 100,
        }
    }
    fn session() -> State {
        let mut s = State::default();
        s.snapshot.layout=Some(serde_json::from_str::<Layout>(r#"{"tiles":[{"id":7,"name":"外接","host":1,"x":-600,"y":30,"w":600,"h":338}],"warp":true,"recommended":false,"active":false,"initiator":false,"available":false,"undo":false}"#).unwrap());
        s
    }
    #[test]
    fn layout_drag_submits_once_and_only_on_release() {
        let mut s = session();
        assert!(s.motion(Drag::Start(7, 15, 45)).is_none());
        assert!(s.motion(Drag::Move(22, 33)).is_none());
        assert_eq!(s.motion(Drag::Drop), Some((7, "layout.move", pack(7, -12))));
        assert!(s.motion(Drag::Drop).is_none());
    }
    #[test]
    fn layout_drop_after_hotplug_or_cancel_never_submits() {
        let mut s = session();
        for i in 0..3 {
            s.motion(Drag::Start(7, 0, 0));
            s.motion(Drag::Move(8, 20));
            if i == 0 {
                s.motion(Drag::Cancel);
            } else if i == 1 {
                s.snapshot.layout.as_mut().unwrap().tiles[0].id = 12;
            } else {
                let l = s.snapshot.layout.as_mut().unwrap();
                l.tiles[0].id = 7;
                l.active = true;
            }
            assert!(s.motion(Drag::Drop).is_none());
        }
    }
    #[test]
    fn layout_bounds_are_checked_before_geometry_math() {
        let s = session();
        let mut l = s.snapshot.layout.unwrap();
        assert!(l.valid());
        l.tiles[0].x = i32::MIN;
        assert!(!l.valid());
        l.tiles[0].x = 0;
        l.tiles[0].h = 0;
        assert!(!l.valid());
    }
    #[test]
    fn signed_offsets_roundtrip() {
        for (x, y) in [(-123, 456), (123, -456), (-100, -100)] {
            let p = pack(x, y);
            assert_eq!(((p >> 16) as i16 as i32, p as i16 as i32), (x, y));
        }
    }
    #[test]
    fn host_label_matches_shared_host_names() {
        assert_eq!(host_label(0), "Windows");
        assert_eq!(host_label(1), "Mac");
        assert_eq!(host_label(2), "");
    }
    #[test]
    fn panorama_follows_dragged_extents_including_gaps_and_portrait_tiles() {
        let (a, b) = (tile(1, 0), tile(2, 1));
        let view = super::panorama_bounds(&[(&a, -67., -40., 60., 108.), (&b, 13., 0., 160., 90.)]);
        assert_eq!((view.origin.x, view.origin.y), (-67., -40.));
        assert_eq!((view.size.width, view.size.height), (240., 130.));
        assert_eq!(super::panorama_bounds(&[]).size.width, 0.);
    }
    #[test]
    fn same_host_adjacent_tiles_produce_no_seams() {
        let win_a = tile(1, 0);
        let win_b = tile(2, 0);
        let mac_a = tile(3, 1);
        let mac_b = tile(4, 1);
        assert!(!is_cross_host_seam(&win_a, &win_b));
        assert!(!is_cross_host_seam(&mac_a, &mac_b));
        assert!(is_cross_host_seam(&win_a, &mac_a));
        assert!(is_cross_host_seam(&mac_a, &win_a));
        assert!(
            cross_host_seams(&[
                (&win_a, 0., 0., 100., 100.),
                (&win_b, 100., 0., 100., 100.),
                (&mac_a, 0., 200., 100., 100.),
                (&mac_b, 0., 300., 100., 100.),
            ])
            .is_empty()
        );
    }
    #[test]
    fn cross_host_adjacent_tiles_require_overlap_over_five() {
        let win = tile(1, 0);
        let mac = tile(2, 1);
        assert_eq!(
            cross_host_seams(&[(&win, 0., 0., 100., 100.), (&mac, 100., 20., 100., 100.)]),
            vec![Seam::Vertical {
                x: 100.,
                top: 20.,
                height: 80.,
            }]
        );
        assert_eq!(
            cross_host_seams(&[(&win, 0., 0., 100., 100.), (&mac, 40., 100., 100., 100.)]),
            vec![Seam::Horizontal {
                left: 40.,
                y: 100.,
                width: 60.,
            }]
        );
        assert!(
            cross_host_seams(&[(&win, 0., 0., 100., 100.), (&mac, 100., 95., 100., 100.)])
                .is_empty()
        );
        assert!(
            cross_host_seams(&[(&win, 0., 0., 100., 100.), (&mac, 95., 100., 100., 100.)])
                .is_empty()
        );
    }
    #[test]
    fn mixed_four_tile_row_only_marks_host_boundary() {
        let w1 = tile(1, 0);
        let w2 = tile(2, 0);
        let m1 = tile(3, 1);
        let m2 = tile(4, 1);
        assert_eq!(
            cross_host_seams(&[
                (&w1, 0., 0., 100., 60.),
                (&w2, 100., 0., 100., 60.),
                (&m1, 200., 0., 100., 60.),
                (&m2, 300., 0., 100., 60.),
            ]),
            vec![Seam::Vertical {
                x: 200.,
                top: 0.,
                height: 60.,
            }]
        );
    }
}
