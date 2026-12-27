// Geometry uses tenths of a millimetre. Coarse canvas offsets are in 0.43 px/mm.
use super::{
    center::SIZE,
    kit::*,
    model::{Action::Cal, HOSTS, Model},
    *,
};
type Points = [(i32, i32); 5];
const ORIGIN: Points = [(0, 0), (6000, 0), (12000, 0), (1220, 3380), (7450, 3380)];
const GREEN: u32 = 0x34d399;
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Session {
    pub active: bool,
    pub idle: bool,
    focus: usize,
    views: [usize; 5],
    menu: Option<usize>,
    chosen: Option<Edge>,
    drag: Option<Drag>,
    baseline: Points,
    draft: Points,
    prior: Points,
    precise: Option<(Points, Points)>,
    pointer: Option<(usize, i32, i32)>,
    delta: i32,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Edge {
    a: usize,
    b: usize,
    hor: bool,
    start: i32,
    end: i32,
}
impl Session {
    pub fn changed(self) -> bool {
        self.draft != self.baseline
    }
}
impl Edge {
    fn touches(self, i: usize) -> bool {
        self.a == i || self.b == i
    }
    fn same(self, e: Self) -> bool {
        (self.a, self.b, self.hor) == (e.a, e.b, e.hor)
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Drag {
    edge: Edge,
    start: i32,
    extent: i32,
    base: Points,
    view: usize,
    grab: i32,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Op {
    Pick(usize, usize),
    Menu(usize),
    Start(usize, Edge, i32, i32, i32),
    Pointer(usize, i32, i32),
    Idle,
    Release,
    Nudge(bool, i32),
    Finish(bool),
}
fn edges(m: &Model, p: Points) -> Vec<Edge> {
    let mut out = vec![];
    for (a, &(x, y)) in p.iter().enumerate() {
        if m.screens[a].off {
            continue;
        }
        for (b, &(l, t)) in p.iter().enumerate() {
            if a == b || m.screens[b].off {
                continue;
            }
            let (w, h) = SIZE[a];
            let (r, u) = SIZE[b];
            for (hor, gap, start, end) in [
                (
                    false,
                    x + w * 10 - l,
                    y.max(t),
                    (y + h * 10).min(t + u * 10),
                ),
                (true, y + h * 10 - t, x.max(l), (x + w * 10).min(l + r * 10)),
            ] {
                if gap.abs() <= 150 && end - start >= 200 {
                    out.push(Edge {
                        a,
                        b,
                        hor,
                        start,
                        end,
                    });
                }
            }
        }
    }
    out
}
fn axis(p: (i32, i32), hor: bool) -> i32 {
    if hor { p.0 } else { p.1 }
}
fn mm(px: i32) -> i32 {
    (px as f32 / 0.043).round() as i32
}
fn pixel(n: i32) -> i32 {
    (n as f32 * 0.043).round() as i32
}
impl Model {
    fn points(&self) -> Points {
        if let Some((coarse, precise)) = self.cal.precise
            && coarse == self.offsets
        {
            return precise;
        }
        std::array::from_fn(|i| {
            (
                ORIGIN[i].0 + mm(self.offsets[i].0),
                ORIGIN[i].1 + mm(self.offsets[i].1),
            )
        })
    }
    pub fn begin_calibration(&mut self) {
        let p = self.points();
        let ids: Vec<_> = (0..5).filter(|&i| !self.screens[i].off).collect();
        if ids.len() < 2 {
            return;
        }
        let views = std::array::from_fn(|i| ids[i % ids.len()]);
        self.cal = Session {
            active: true,
            focus: views[0],
            views,
            baseline: p,
            draft: p,
            prior: self.offsets,
            precise: self.cal.precise,
            ..Default::default()
        };
        self.toast = "";
    }
    fn slide(&mut self, e: Edge, base: Points, distance: i32) {
        let host = |i: usize| self.screens[i].host;
        let split = host(e.a) != host(e.b);
        let primary = (0..5)
            .find(|&i| !self.screens[i].off && host(i) == host(e.a))
            .unwrap_or(e.a);
        let dist = |i: usize| {
            let center = |k: usize| (base[k].0 + 5 * SIZE[k].0, base[k].1 + 5 * SIZE[k].1);
            let (x, y) = center(i);
            let (l, t) = center(primary);
            i64::from(x - l).pow(2) + i64::from(y - t).pow(2)
        };
        let fixed = if if split {
            host(e.a) == 1
        } else {
            dist(e.a) <= dist(e.b)
        } {
            e.a
        } else {
            e.b
        };
        let moving = if fixed == e.a { e.b } else { e.a };
        let sign = if self.cal.focus == fixed { 1 } else { -1 };
        let gap = axis(base[fixed], e.hor) - axis(base[moving], e.hor);
        let delta = (distance * sign).clamp(
            gap - axis(SIZE[moving], e.hor) * 10 + 200,
            gap + axis(SIZE[fixed], e.hor) * 10 - 200,
        );
        let mut draft = base;
        let mut locked = vec![fixed];
        for (i, pos) in draft.iter_mut().enumerate() {
            if !self.screens[i].off && (i == moving || split && host(i) == host(moving)) {
                if e.hor {
                    pos.0 += delta
                } else {
                    pos.1 += delta
                }
                locked.push(i);
            }
        }
        // Keep unanchored screens on the nearest non-overlapping boundary.
        for i in 0..5 {
            if self.screens[i].off || locked.contains(&i) {
                continue;
            }
            let (w, h) = (SIZE[i].0 * 10, SIZE[i].1 * 10);
            let (x, y) = base[i];
            let mut xs = vec![x];
            let mut ys = vec![y];
            for &j in &locked {
                let (l, t) = draft[j];
                xs.extend([l - w, l + SIZE[j].0 * 10]);
                ys.extend([t - h, t + SIZE[j].1 * 10]);
            }
            let mut best = i64::MAX;
            for &l in &xs {
                for &t in &ys {
                    let score = i64::from(l - x).pow(2) + i64::from(t - y).pow(2);
                    if score < best
                        && locked.iter().all(|&j| {
                            let (a, b) = draft[j];
                            l + w <= a
                                || t + h <= b
                                || l >= a + SIZE[j].0 * 10
                                || t >= b + SIZE[j].1 * 10
                        })
                    {
                        draft[i] = (l, t);
                        best = score;
                    }
                }
            }
            locked.push(i);
        }
        self.cal.draft = draft;
        self.cal.delta = delta * sign;
        self.offsets = std::array::from_fn(|i| {
            (
                pixel(draft[i].0 - ORIGIN[i].0),
                pixel(draft[i].1 - ORIGIN[i].1),
            )
        });
    }
    pub fn calibrate(&mut self, op: Op) {
        if !self.cal.active {
            return;
        }
        let c = self.cal;
        self.cal.idle = false;
        match op {
            Op::Pick(k, i) if i < 5 && k < 5 && !self.screens[i].off => {
                if let Some(j) = c.views.iter().position(|&v| v == i) {
                    self.cal.views.swap(k, j)
                } else {
                    self.cal.views[k] = i
                }
                self.cal.focus = i;
                self.cal.menu = None;
                self.cal.chosen = None;
                self.cal.pointer = None;
            }
            Op::Menu(k) => self.cal.menu = if c.menu == Some(k) { None } else { Some(k) },
            Op::Start(k, e, start, extent, grab)
                if k < 5 && extent > 0 && e.touches(c.views[k]) =>
            {
                self.cal.focus = c.views[k];
                self.cal.chosen = Some(e);
                self.cal.menu = None;
                self.cal.delta = 0;
                self.cal.drag = Some(Drag {
                    edge: e,
                    start,
                    extent,
                    base: c.draft,
                    view: k,
                    grab,
                });
            }
            Op::Pointer(k, x, y) if k < 5 => {
                self.cal.pointer = Some((k, x, y));
                if let Some(d) = c.drag {
                    if k != d.view {
                        return;
                    }
                    let delta = axis((x, y), d.edge.hor) - d.start;
                    self.slide(
                        d.edge,
                        d.base,
                        (delta as f32 * axis(SIZE[c.focus], d.edge.hor) as f32 * 10.
                            / d.extent as f32)
                            .round() as i32,
                    )
                } else {
                    self.cal.focus = c.views[k]
                }
            }
            Op::Idle if c.drag.is_none() && c.menu.is_none() => {
                self.cal.idle = true;
                self.cal.pointer = None;
            }
            Op::Release => {
                self.cal.drag = None;
                self.cal.pointer = None
            }
            Op::Nudge(hor, n) if c.drag.is_none() => {
                let list = edges(self, c.draft);
                if let Some(e) = list
                    .into_iter()
                    .filter(|e| e.hor == hor && e.touches(c.focus))
                    .max_by_key(|e| c.chosen.is_some_and(|a| a.same(*e)))
                {
                    self.cal.chosen = Some(e);
                    self.slide(e, c.draft, n);
                }
            }
            Op::Finish(save) => {
                if save {
                    if c.draft != c.baseline {
                        self.undo = Some(c.prior)
                    }
                    self.cal.precise = Some((self.offsets, c.draft));
                    self.toast = "已保留本次模拟排列";
                } else {
                    self.offsets = c.prior;
                    self.toast = "已取消校准，恢复原排列";
                }
                self.cal.active = false;
                self.cal.drag = None;
            }
            _ => {}
        }
    }
}
fn block(x: f32, y: f32, w: f32, h: f32) -> Div {
    div().absolute().left(px(x)).top(px(y)).w(px(w)).h(px(h))
}
fn glow() -> Vec<BoxShadow> {
    vec![shade(0., 13., 0x34d399dd), shade(0., 29., 0x34d399aa)]
}
impl Kit {
    pub fn seams(&self, z: f32) -> Div {
        let m = self.m;
        let p = if m.cal.active {
            m.cal.draft
        } else {
            m.points()
        };
        let mut layer = div().absolute().inset_0().size_full();
        for e in edges(&m, p) {
            let across = axis(p[e.a], !e.hor) + 10 * axis(SIZE[e.a], !e.hor);
            let (x, y) = if e.hor {
                (e.start, across)
            } else {
                (across, e.start)
            };
            let len = (e.end - e.start) as f32 * 0.043 * z;
            layer = layer.child(
                div()
                    .absolute()
                    .left(relative(0.5 + ((x - 8700) as f32 * 0.043 * z - 1.) / 804.))
                    .top(relative(0.5 + ((y - 2800) as f32 * 0.043 * z - 1.) / 505.))
                    .w(relative(if e.hor { len } else { 2.5 } / 804.))
                    .h(relative(if e.hor { 2.5 } else { len } / 505.))
                    .bg(rgb(GREEN))
                    .when(!m.soft && !self.comfort.contrast, |d| d.shadow(glow()))
                    .rounded_full(),
            );
        }
        layer
    }
    pub fn ruler(&self, index: usize, size: Size<Pixels>) -> Div {
        let k = index % 5;
        let m = self.m;
        let c = m.cal;
        let i = c.views[k];
        let p = c.draft;
        let (w, h) = (f32::from(size.width), f32::from(size.height));
        // Keep the measurement field dark and the ruler geometry invariant.
        // Only its handles, toolbar, readout and picker adopt control materials.
        let white = rgb(0xecfeff);
        let chrome = if m.soft { self.ink } else { white };
        let floating = self.surface(if m.soft {
            Finish::Popover
        } else {
            Finish::Badge
        });
        let mut root = col()
            .size_full()
            .relative()
            .overflow_hidden()
            .text_color(white)
            .bg(rgb(0x353942))
            .child(
                div()
                    .absolute()
                    .inset_0()
                    .border(px(3.))
                    .border_color(rgba(0xb28e868c))
                    .shadow(vec![BoxShadow {
                        inset: true,
                        ..shade(0., 20., 0xa66b6066)
                    }]),
            )
            .on_mouse_move(move |ev, _, _| {
                dispatch(Cal(Op::Pointer(
                    k,
                    f32::from(ev.position.x) as i32,
                    f32::from(ev.position.y) as i32,
                )));
            })
            .on_mouse_up(MouseButton::Left, |_, _, _| dispatch(Cal(Op::Release)))
            .on_mouse_up_out(MouseButton::Left, |_, _, _| dispatch(Cal(Op::Release)));
        let seams = edges(&m, p);
        if !seams.iter().any(|e| e.touches(i)) {
            root = root.child(
                block(w / 2. - 130., h / 2., 260., 36.)
                    .text_center()
                    .child(txt("当前屏幕没有接缝，请先调整排列", 13.)),
            );
        }
        for e in seams.into_iter().filter(|e| e.touches(i)) {
            let hor = e.hor;
            let far = e.a == i;
            let (extent, depth) = if hor { (w, h) } else { (h, w) };
            let origin = axis(p[i], hor);
            let scale = extent / (axis(SIZE[i], hor) * 10) as f32;
            let coord = |v: i32| (v - origin) as f32 * scale;
            let (lo, hi) = (coord(e.start), coord(e.end));
            let len = hi - lo;
            let mid = (lo + hi) / 2.;
            let factor = ((len - 2.) / 96.).clamp(0.01, 1.);
            let held = c.drag.is_some_and(|d| d.edge.same(e));
            let mut handle = mid;
            if let (Some(d), Some((j, x, y))) = (c.drag, c.pointer)
                && held
                && j == k
            {
                handle = ((axis((x, y), hor) - d.grab) as f32)
                    .clamp(lo + 46. * factor, hi - 46. * factor);
            }
            let at = |d: f32, t: f32, b: f32, l: f32| {
                let cross = if far { depth - d - b } else { d };
                if hor {
                    block(t, cross, l, b)
                } else {
                    block(cross, t, b, l)
                }
            };
            root = root
                .child(at(0., lo, 9., len).bg(rgba(0x080a0e77)))
                .child(
                    at(0., lo, if held { 9. } else { 6. }, len)
                        .bg(rgb(GREEN))
                        .when(!m.soft && !self.comfort.contrast, |d| d.shadow(glow())),
                )
                .child(at(2.2, lo, 1.6, len).bg(white))
                .child(at(0., lo, 20., 2.).bg(white))
                .child(at(0., hi - 2., 20., 2.).bg(white));
            for n in (e.start + 99).div_euclid(100)..=e.end.div_euclid(100) {
                let t = coord(n * 100);
                if (t - handle).abs() < 51. * factor || t < lo + 9. || t > hi - 9. {
                    continue;
                }
                let major = n % 5 == 0;
                root = root.child(
                    at(7., t - 0.65, if major { 17. } else { 8. }, 1.3)
                        .bg(white)
                        .shadow(vec![shade(0., 2., 0x080a0eaa)]),
                );
                if major {
                    let (x, y) = if hor {
                        (t, if far { h - 36. } else { 36. })
                    } else {
                        (if far { w - 42. } else { 42. }, t)
                    };
                    root = root.child(
                        block(x - 23., y - 8., 46., 16.)
                            .text_center()
                            .child(txt((n * 10).to_string(), 11.).font_weight(FontWeight::MEDIUM)),
                    );
                }
            }
            let icon=svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="{}" height="{}" viewBox="{}"><path transform="rotate({})" d="M-6 -24l6-6 6 6M-6 24l6 6 6-6M-6 -4h12M-6 0h12M-6 4h12" fill="none" stroke="white" stroke-linecap="round" stroke-linejoin="round" stroke-width="2"/></svg>"#,if hor{94}else{36},if hor{36}else{94},if hor{"-47 -18 94 36"}else{"-18 -47 36 94"},if hor{90}else{0}).as_bytes()).size_full().text_color(rgb(0xb6ffe1));
            root = root
                .child(
                    at(
                        29. - 18. * factor,
                        handle - 47. * factor,
                        36. * factor,
                        94. * factor,
                    )
                    .rounded_full()
                    .bg(if held && m.soft {
                        self.surface(Finish::Track)
                    } else {
                        floating
                    })
                    .border_2()
                    .border_color(rgb(GREEN))
                    .shadow(if m.soft {
                        self.shadow(held)
                    } else if self.comfort.contrast {
                        vec![]
                    } else {
                        glow()
                    })
                    .child(
                        div()
                            .size_full()
                            .rounded_full()
                            .border_1()
                            .border_color(rgba(0xffffff29))
                            .child(icon.when(m.soft, |s| s.text_color(self.accent))),
                    ),
                )
                .child(
                    at(0., lo, 50., len)
                        .id(("seam", e.a * 10 + e.b))
                        .cursor(if hor {
                            CursorStyle::ResizeLeftRight
                        } else {
                            CursorStyle::ResizeUpDown
                        })
                        .on_mouse_down(MouseButton::Left, move |ev, _, cx| {
                            let start = f32::from(if hor { ev.position.x } else { ev.position.y });
                            let grab = if (start - mid).abs() <= 47. * factor {
                                start - mid
                            } else {
                                0.
                            };
                            dispatch(Cal(Op::Start(
                                k,
                                e,
                                start as i32,
                                extent as i32,
                                grab as i32,
                            )));
                            cx.stop_propagation();
                        }),
                );
        }
        if let Some((j, x, y)) = c.pointer
            && j == k
        {
            let (x, y) = (x as f32, y as f32);
            if c.drag.is_none_or(|d| !d.edge.hor) {
                root = root.child(
                    block(0., y - 0.6, w, 1.2)
                        .bg(white)
                        .shadow(vec![shade(0., 3., 0x080a0eaf)]),
                );
            }
            if c.drag.is_none_or(|d| d.edge.hor) {
                root = root.child(
                    block(x - 0.6, 0., 1.2, h)
                        .bg(white)
                        .shadow(vec![shade(0., 3., 0x080a0eaf)]),
                );
            }
            if c.drag.is_some() {
                root = root.child(
                    block(
                        x.clamp(115., (w - 115.).max(115.)) - 54.,
                        y.clamp(80., (h - 80.).max(80.)) - 16.,
                        108.,
                        32.,
                    )
                    .bg(floating)
                    .text_color(chrome)
                    .border_1()
                    .border_color(rgb(GREEN))
                    .rounded_full()
                    .flex()
                    .justify_center()
                    .items_center()
                    .child(bold(format!("{:+.1} mm", c.delta as f32 / 10.), 13.)),
                );
            }
        }
        let width = if w >= 800. { 586. } else { 364. };
        let top = (h * 0.05).clamp(20., 58.);
        let name = |i: usize| format!("{} · {}", m.screens[i].label(), HOSTS[m.screens[i].host]);
        let bar = row()
            .absolute()
            .left(px((w - width) / 2.))
            .top(px(top))
            .w(px(width))
            .h(px(44.))
            .px(px(8.))
            .gap(px(12.))
            .rounded_full()
            .bg(floating)
            .text_color(chrome)
            .border_1()
            .border_color(if self.liquid() {
                rgba(0)
            } else if m.soft {
                self.line
            } else {
                rgba(0xecfeff45)
            })
            .shadow(self.floating())
            .child(
                self.keycap("screen-menu", Cal(Op::Menu(k)))
                    .rounded_full()
                    .when(m.soft || self.liquid(), |b| b.h(px(30.)).pr(px(6.)))
                    .when(self.liquid() && c.menu == Some(k), |b| {
                        b.bg(self.jade.opacity(0.18))
                    })
                    .when(m.soft && c.menu == Some(k), |b| {
                        b.bg(self.surface(Finish::Highlight))
                            .shadow(self.shadow(true))
                    })
                    .min_w_0()
                    .pl(px(6.))
                    .child(bold(name(i), 13.).max_w(px(156.)).truncate())
                    .child(icon("chevron-down", 14.).text_color(chrome)),
            )
            .when(w >= 800., |d| {
                d.child(
                    row()
                        .border_l_1()
                        .border_color(if m.soft { self.line } else { rgba(0xffffff32) })
                        .pl(px(13.))
                        .child(div().w(px(4.)).h(px(14.)).bg(rgb(GREEN)).rounded_full())
                        .child(txt("拖动对齐 · 方向键微调 · Shift 加速", 13.)),
                )
            })
            .child(div().flex_1())
            .child(
                self.btn("cancel", Cal(Op::Finish(false)), "", "取消", false)
                    .w(px(66.))
                    .h(px(30.))
                    .px_0(),
            )
            .child(
                self.btn("save", Cal(Op::Finish(true)), "", "完成", true)
                    .w(px(66.))
                    .h(px(30.))
                    .px_0(),
            );
        root.when(!c.idle, |r| r.child(bar))
            .when(c.menu == Some(k), |r| {
                r.child(
                    col()
                        .absolute()
                        .left(px((w - width) / 2.))
                        .top(px(top + 50.))
                        .rounded(px(16.))
                        .bg(self.surface(Finish::Popover))
                        .text_color(self.ink)
                        .p(px(6.))
                        .shadow(self.floating())
                        .children((0..5).filter(|&j| !m.screens[j].off).map(|j| {
                            act(&format!("pick{j}"), Cal(Op::Pick(k, j)))
                                .w(px(205.))
                                .h(px(34.))
                                .rounded(px(12.))
                                .when(i == j, |d| {
                                    d.bg(self.surface(Finish::Highlight))
                                        .text_color(self.accent)
                                        .shadow(self.shadow(true))
                                })
                                .child(txt(name(j), 13.).truncate())
                        })),
                )
            })
    }
}

#[cfg(test)]
mod tests {
    use super::{Model, ORIGIN, Op, edges, model};
    #[test]
    fn seam_drag_is_shared_bounded_and_reversible() {
        let mut m = Model::default();
        m.begin_calibration();
        let seams = edges(&m, m.cal.draft);
        assert_eq!(seams.len(), 4);
        let e = *seams.iter().find(|e| e.a == 0 && e.b == 1).unwrap();
        m.calibrate(Op::Start(0, e, 400, 1000, 0));
        m.calibrate(Op::Pointer(0, 999, 500));
        assert_eq!(m.cal.delta, 338);
        assert_eq!(m.cal.draft[0].1, -338);
        assert_eq!(m.cal.draft[3].1, ORIGIN[3].1 - 338);
        m.calibrate(Op::Pointer(0, 999, 3000));
        assert_eq!(m.cal.delta, 3180);
        m.calibrate(Op::Release);
        m.calibrate(Op::Finish(false));
        assert_eq!(m.offsets, [(0, 0); 5]);
        assert!(!m.cal.active);
    }
    #[test]
    fn fine_step_survives_roundtrip_and_undo() {
        let mut m = Model::default();
        m.begin_calibration();
        m.calibrate(Op::Nudge(true, 10));
        assert_eq!(m.cal.draft[3].0, ORIGIN[3].0 + 10);
        m.calibrate(Op::Finish(true));
        m.begin_calibration();
        assert_eq!(m.cal.draft[3].0, ORIGIN[3].0 + 10);
        m.calibrate(Op::Nudge(true, 100));
        m.calibrate(Op::Finish(true));
        assert_eq!(m.offsets[3].0, 5);
        m.apply(model::Action::Undo);
        assert_eq!(m.offsets[3].0, 0);
    }
}
