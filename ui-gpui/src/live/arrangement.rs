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
impl Kit {
    pub(crate) fn physical_layout(&self) -> Option<Div> {
        with(|s| {
            s.snapshot
                .layout
                .as_ref()
                .map(|l| self.arrangement(l, s.motion))
        })
        .flatten()
    }
    fn arrangement(&self, l: &Layout, drag: Option<Motion>) -> Div {
        let mut head = row()
            .h(px(32.))
            .gap(px(8.))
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
                    self.pill("撤销", op("layout.undo"), "reset")
                        .when(!l.undo, |d| d.opacity(0.36)),
                )
                .child(self.pill("识别屏幕", op("layout.identify"), "monitor"))
                .child(
                    self.btn("start", op("layout.start"), "", "校准屏幕", true)
                        .when(!l.available, |d| d.opacity(0.36)),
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
        let scale = (714. / w).min(420. / h) * zoom as f32 / 100.;
        let point = move |p: Point<Pixels>| {
            (
                (f32::from(p.x) / scale).round() as i32,
                (f32::from(p.y) / scale).round() as i32,
            )
        };
        let mut stage = div()
            .id("stage")
            .h(px(505.))
            .flex_none()
            .bg(self.pad)
            .rounded(px(19.))
            .relative()
            .overflow_hidden()
            .on_mouse_move(move |e, _, _| {
                if drag.is_some() && e.pressed_button == Some(MouseButton::Left) {
                    let (x, y) = point(e.position);
                    dispatch(Device(Op::Arrange(Drag::Move(x, y))))
                }
            })
            .on_mouse_up(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Drop)))
            })
            .on_mouse_up_out(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Cancel)))
            });
        let mut dots = String::new();
        for y in 0..32 {
            for x in 0..51 {
                dots.push_str(&format!("M{} {}h1", 8 + 16 * x, 8 + 16 * y))
            }
        }
        stage=stage.child(svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="804" height="505"><path d="{dots}" stroke="white"/></svg>"#).as_bytes()).text_color(self.sub.opacity(0.3)).absolute().size_full());
        let mut tiles = Vec::new();
        for t in &l.tiles {
            let d = drag.filter(|d| d.key == t.id).unwrap_or_default();
            let x = ((t.x + d.dx - minx) as f32 - w / 2.) * scale + 402.;
            let y = ((t.y + d.dy - miny) as f32 - h / 2.) * scale + 252.5;
            tiles.push((t, x, y, t.w as f32 * scale, t.h as f32 * scale));
        }
        tiles.sort_by_key(|(t, ..)| drag.is_some_and(|d| d.key == t.id));
        for &(t, x, y, w, h) in &tiles {
            let id = t.id;
            stage = stage.child(
                col()
                    .id(("layout", id as usize))
                    .absolute()
                    .items_center()
                    .justify_center()
                    .gap(px(2.))
                    .left(relative(x / 804.))
                    .top(px(y))
                    .w(relative(w / 804.))
                    .h(px(h))
                    .overflow_hidden()
                    .bg(self.face)
                    .rounded(px(9.))
                    .border_1()
                    .border_color(self.sub.opacity(0.65))
                    .child(self.logo(t.host, 32.))
                    .child(bold(t.name.clone(), 13.).truncate())
                    .when(!l.active, |d| {
                        d.cursor_pointer()
                            .on_mouse_down(MouseButton::Left, move |e, _, _| {
                                let (x, y) = point(e.position);
                                dispatch(Device(Op::Arrange(Drag::Start(id, x, y))))
                            })
                    })
                    .on_mouse_down(MouseButton::Right, |_, _, _| dispatch(op("layout.start"))),
            );
        }
        for &(_, x, y, w, h) in &tiles {
            for &(_, a, b, c, d) in &tiles {
                let (left, top) = (x.max(a), y.max(b));
                let (dx, dy) = ((x + w).min(a + c) - left, (y + h).min(b + d) - top);
                let seam = div()
                    .absolute()
                    .bg(rgb(0x34d399))
                    .rounded_full()
                    .shadow(vec![shade(0., 8., 0x34d399aa)]);
                if (x + w - a).abs() < 1. && dy > 5. {
                    stage = stage.child(
                        seam.left(relative(a / 804.))
                            .top(px(top))
                            .w(px(3.))
                            .h(px(dy)),
                    )
                } else if (y + h - b).abs() < 1. && dx > 5. {
                    stage = stage.child(
                        seam.left(relative(left / 804.))
                            .top(px(b))
                            .w(relative(dx / 804.))
                            .h(px(3.)),
                    )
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
            .p(px(18.))
            .gap(px(16.))
            .child(head)
            .child(stage)
            .child(
                row()
                    .h(px(32.))
                    .justify_between()
                    .child(
                        txt("拖动屏幕调整位置，靠近边缘或中心线时自动吸附。", 12.)
                            .text_color(self.sub),
                    )
                    .child(
                        row()
                            .child(div().w(px(14.)).h(px(4.)).bg(rgb(0x34d399)))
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
    use super::pack;
    #[test]
    fn signed_offsets_roundtrip() {
        for (x, y) in [(-123, 456), (123, -456), (-100, -100)] {
            let p = pack(x, y);
            assert_eq!(((p >> 16) as i16 as i32, p as i16 as i32), (x, y));
        }
    }
}
