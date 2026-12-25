use super::{
    dispatch, icons,
    model::{Action, Model},
};
use crate::layout::ui;
use gpui::{prelude::*, *};
use std::{
    cell::Cell,
    rc::Rc,
    sync::{Arc, OnceLock},
};
pub type Button = Stateful<Div>;
pub fn shade(y: f32, blur: f32, color: u32) -> BoxShadow {
    BoxShadow {
        color: rgba(color).into(),
        offset: point(px(0.), px(y)),
        blur_radius: px(blur),
        spread_radius: px(0.),
        inset: false,
    }
}
pub fn haze() -> Vec<BoxShadow> {
    vec![shade(9., 32., 0x0a112232), shade(1., 4., 0x0a112215)]
}
pub fn row() -> Div {
    div().flex().items_center().gap(ui(8.))
}
pub fn col() -> Div {
    div().flex().flex_col()
}
pub fn txt(s: impl Into<SharedString>, size: f32) -> Div {
    div()
        .text_size(ui(size))
        .line_height(ui(size * 1.4))
        .whitespace_nowrap()
        .child(s.into())
}
pub fn bold(s: impl Into<SharedString>, size: f32) -> Div {
    txt(s, size).font_weight(FontWeight::SEMIBOLD)
}
pub fn icon(name: &str, size: f32) -> Svg {
    let path = icons::path(name);
    svg().data(format!(r#"<svg width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg"><path d="{path}" stroke="white" fill="none" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"/></svg>"#).as_bytes()).size(ui(size)).flex_none()
}
pub fn logo(h: usize, w: f32) -> Svg {
    let data: &[u8] = if h == 0 {
        include_bytes!("../assets/windows-silhouette.svg")
    } else {
        include_bytes!("../assets/mac-silhouette.svg")
    };
    svg().data(data).w(ui(w)).h(ui(w * 0.75)).flex_none()
}
fn asset_bytes(i: usize) -> &'static [u8] {
    match i {
        0 => include_bytes!("../assets/wall0.png"),
        1 => include_bytes!("../assets/wall1.png"),
        2 => include_bytes!("../assets/wall2.png"),
        3 => include_bytes!("../assets/wall3.png"),
        4 => include_bytes!("../assets/wall4.png"),
        #[cfg(target_os = "macos")]
        5 => include_bytes!("../assets/AppLogo-Mac.png"),
        #[cfg(not(target_os = "macos"))]
        5 => include_bytes!("../assets/AppLogo-Windows.png"),
        6 => include_bytes!("../assets/v25-wall.png"),
        7 => include_bytes!("../assets/v25-bg.png"),
        8 => include_bytes!("../assets/v2-bg.png"),
        9 => include_bytes!("../assets/stand.png"),
        10 => include_bytes!("../assets/dial-metal.png"),
        _ => panic!("image slot out of bounds: {i}"),
    }
}
static IMAGES: [OnceLock<Arc<Image>>; 11] = [const { OnceLock::new() }; 11];
pub fn art(i: usize) -> Img {
    img(IMAGES[i]
        .get_or_init(|| Arc::new(Image::from_bytes(ImageFormat::Png, asset_bytes(i).to_vec())))
        .clone())
}
pub fn act(id: &str, a: Action) -> Button {
    row()
        .id(SharedString::from(id.to_owned()))
        .focusable()
        .tab_stop(true)
        .cursor_pointer()
        .justify_center()
        .focus_visible(|s| s.border_2().border_color(rgb(0x82929e)))
        .hover(|s| s.opacity(0.78))
        .active(|s| s.opacity(0.56))
        .on_click(move |_, _, _| dispatch(a))
}
pub struct Kit {
    rails: std::cell::RefCell<
        std::collections::HashMap<String, Rc<std::cell::RefCell<crate::motion::Rail>>>,
    >,
    pub motion: std::cell::RefCell<crate::motion::Motion>,
    now: std::time::Instant,
    pub ink: Rgba,
    pub sub: Rgba,
    pub bg: Rgba,
    pub pad: Rgba,
    pub face: Rgba,
    pub line: Rgba,
    pub m: Model,
}
impl Kit {
    pub fn wave(&self, playing: bool) -> Div {
        if !playing {
            return row().child(self.icon("silent", 16.));
        }
        self.signal(self.ink)
    }
    pub fn signal(&self, fg: Rgba) -> Div {
        let moving = !self.m.on(12);
        row()
            .gap(ui(2.))
            .children(
                [6., 13., 18., 8., 15., 9.]
                    .into_iter()
                    .enumerate()
                    .map(|(j, h)| {
                        let b = div().h(ui(h)).w(ui(2.)).rounded_full().bg(fg);
                        if moving {
                            b.with_animation(
                                ("level", j),
                                Animation::new(std::time::Duration::from_millis(880)).repeat(),
                                move |d, v| {
                                    d.h(ui(h
                                        * (0.72
                                            + 0.28 * (v * std::f32::consts::TAU + j as f32).cos())))
                                },
                            )
                            .into_any_element()
                        } else {
                            b.into_any_element()
                        }
                    }),
            )
    }
    pub fn icon(&self, name: &str, w: f32) -> Svg {
        icon(name, w).text_color(self.ink)
    }
    pub fn logo(&self, h: usize, w: f32) -> Svg {
        logo(h, w).text_color(self.ink)
    }
    pub fn new(m: Model) -> Self {
        let [ink, sub, bg, pad, face, line] = match (m.dark, m.soft) {
            (false, false) => [0x18191d, 0x686b74, 0xf3f4f6, 0xf2f3f6, 0xffffff, 0xe8e9ec],
            (false, true) => [0x222931, 0x596574, 0xe9edf2, 0xdfe5ec, 0xe9edf2, 0xd6dce6],
            (true, false) => [0xf9f9fa, 0xb2b4bc, 0x1d1f23, 0x383b41, 0x292b30, 0x393a40],
            (true, true) => [0xf0f4f9, 0xb7c1cd, 0x292e36, 0x22272e, 0x292e36, 0x383e49],
        }
        .map(rgb);
        Self {
            rails: Default::default(),
            motion: Default::default(),
            now: std::time::Instant::now(),
            ink,
            sub,
            bg,
            pad,
            face,
            line,
            m,
        }
    }
    pub fn shadow(&self, inset: bool) -> Vec<BoxShadow> {
        self.relief(inset, false)
    }
    fn relief(&self, inset: bool, lift: bool) -> Vec<BoxShadow> {
        let z = self.m.depth as f32 / 100.;
        if !self.m.soft || z == 0. {
            return vec![];
        }
        let (a, b, c) = if inset {
            (2., 3., 5.)
        } else if lift {
            (5., 6., 12.)
        } else {
            (3., 4., 7.)
        };
        let (low, high, rim) = if self.m.dark {
            (0x070b1199, 0x393f49ff, 0xffffff16)
        } else {
            (0x96a4b575, 0xffffffff, 0xffffffcc)
        };
        vec![
            BoxShadow {
                offset: point(px(a * z), px(b * z)),
                inset,
                ..shade(0., c * z, low)
            },
            BoxShadow {
                offset: point(px(-a * z), px(-a * z)),
                inset,
                ..shade(0., c * z, high)
            },
            BoxShadow {
                offset: point(px(if inset { 0. } else { 1. }), px(1.)),
                inset: !inset,
                ..shade(0., 1., rim)
            },
        ]
    }
    pub fn card(&self) -> Div {
        col()
            .flex_none()
            .rounded(ui(24.))
            .bg(self.face)
            .shadow(if self.m.soft {
                self.relief(false, true)
            } else {
                vec![shade(
                    2.,
                    5.,
                    if self.m.dark { 0x10111622 } else { 0x181e2c0b },
                )]
            })
    }
    pub fn track(&self) -> Div {
        row()
            .gap_0()
            .rounded_full()
            .p(ui(3.))
            .bg(self.pad)
            .shadow(self.shadow(true))
    }
    #[track_caller]
    pub fn selection(&self, id: &str, on: bool) -> f32 {
        self.motion
            .borrow_mut()
            .select(id, on, self.m.on(12), self.now)
    }
    #[track_caller]
    pub fn btn(&self, id: &str, a: Action, symbol: &str, label: &str, active: bool) -> Button {
        let t = self.selection(id, active);
        let tab = matches!(a, Action::Tab(_));
        let fg = crate::motion::mix(self.ink, self.bg, t);
        let mut b = act(id, a)
            .h(ui(38.))
            .px(ui(14.))
            .rounded_full()
            .when_else(
                tab,
                |d| self.thumb(d, "panel-tabs", t, self.ink, self.shadow(true)),
                |d| {
                    d.bg(crate::motion::mix(self.pad, self.ink, t))
                        .shadow(self.shadow(active))
                },
            )
            .text_color(crate::motion::mix(
                if tab { self.sub } else { self.ink },
                self.bg,
                t,
            ));
        if !symbol.is_empty() {
            b = b.child(icon(symbol, 17.).text_color(fg))
        }
        if !label.is_empty() {
            b = b.child(bold(label.to_owned(), 13.))
        }
        b
    }
    // Paint once behind the labels. Each group is scoped to this render and window.
    pub fn thumb(
        &self,
        button: Button,
        group: &str,
        t: f32,
        color: Rgba,
        shadows: Vec<BoxShadow>,
    ) -> Button {
        let rail = self
            .rails
            .borrow_mut()
            .entry(group.to_owned())
            .or_default()
            .clone();
        let measure = rail.clone();
        let radius = match group {
            "endpoints" => Some(12.),
            "peers" => Some(13.),
            _ => None,
        };
        button.relative().child(
            canvas(
                move |bounds, _, _| measure.borrow_mut().measure(bounds, t),
                move |_, _, window, _| {
                    let Some((bounds, alpha)) = rail.borrow_mut().thumb() else {
                        return;
                    };
                    let r = radius.map_or(bounds.size.height * 0.5, |r| {
                        px(r * crate::layout::scale(window))
                    });
                    let corners = Corners::all(r);
                    window.paint_drop_shadows(bounds, corners, &shadows);
                    window.paint_quad(fill(bounds, color.opacity(alpha)).corner_radii(corners));
                    window.paint_inset_shadows(bounds, corners, &shadows);
                },
            )
            .absolute()
            .inset_0()
            .size_full(),
        )
    }

    pub fn segment(&self, group: &str, id: &str, a: Action, on: bool) -> Button {
        let t = self.selection(&format!("{group}/{id}"), on);
        let button = act(id, a)
            .flex_1()
            .h_full()
            .rounded_full()
            .text_color(crate::motion::mix(self.sub, self.ink, t));
        let shadows = if self.m.soft {
            self.shadow(false)
        } else {
            vec![shade(1., 4., 0x181e2c1c)]
        };
        self.thumb(button, group, t, self.face, shadows)
    }
    pub fn slider(
        &self,
        id: impl Into<SharedString>,
        v: u32,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        let id: SharedString = id.into();
        let bounds = Rc::new(Cell::new(Bounds::<Pixels>::default()));
        let track = bounds.clone();
        let is_brightness = id.as_ref() == "brightness" || id.as_ref().starts_with("lum-");
        let (thumb, height) = if self.m.soft && !is_brightness {
            (20., 8.)
        } else if is_brightness {
            (22., 9.)
        } else {
            (17., 6.)
        };
        let set = move |x: Pixels, w: &Window| {
            let thumb = thumb * crate::layout::scale(w);
            let b = bounds.get();
            if b.size.width > px(thumb) {
                dispatch(f(
                    (((x - b.origin.x - px(thumb / 2.)) / (b.size.width - px(thumb))).clamp(0., 1.)
                        * 100.)
                        .round() as u32,
                ))
            }
        };
        let down = set.clone();
        row()
            .id(id)
            .focusable()
            .tab_stop(true)
            .focus_visible(|s| s.border_1().border_color(self.sub))
            .h(ui(26.))
            .relative()
            .cursor_pointer()
            .flex_1()
            .child(
                canvas(move |b, _, _| track.set(b), |_, _, _, _| {})
                    .absolute()
                    .size_full(),
            )
            .child(
                div()
                    .w_full()
                    .h(ui(height))
                    .rounded_full()
                    .bg(self.line)
                    .shadow(self.shadow(true))
                    .child(
                        div()
                            .h_full()
                            .rounded_full()
                            .bg(self.ink)
                            .w(relative(v as f32 / 100.)),
                    ),
            )
            .child(
                div()
                    .absolute()
                    .left(relative(v as f32 / 100.))
                    .ml(ui(-thumb * v as f32 / 100.))
                    .size(ui(thumb))
                    .rounded_full()
                    .bg(rgb(0xffffff))
                    .shadow_md()
                    .border_1()
                    .border_color(rgb(0xdedfe4)),
            )
            .on_mouse_down(MouseButton::Left, move |e, w, _| down(e.position.x, w))
            .on_mouse_move(move |e, w, _| {
                if e.pressed_button == Some(MouseButton::Left) {
                    set(e.position.x, w)
                }
            })
            .on_key_down(move |e, _, cx| {
                let d = if e.keystroke.modifiers.shift { 10 } else { 1 };
                match e.keystroke.key.as_str() {
                    "left" | "down" => dispatch(f(v.saturating_sub(d))),
                    "right" | "up" => dispatch(f((v + d).min(100))),
                    _ => return,
                }
                cx.stop_propagation()
            })
    }
}

fn dial_value(x: f32, y: f32) -> Option<u32> {
    if x.hypot(y) < 16. {
        return None;
    }
    let angle = x.atan2(-y).to_degrees();
    Some(((angle + 140.) / 2.8).clamp(0., 100.).round() as u32)
}

pub(crate) fn dial_center_click_toggles_mute(
    pressed_center: bool,
    dragged_ring: bool,
    dx: f32,
    dy: f32,
) -> bool {
    pressed_center && !dragged_ring && dial_value(dx, dy).is_none()
}

impl Kit {
    pub fn knob(&self, v: u32, label: &str) -> Button {
        let endpoint = self.m.endpoint;
        let center = Rc::new(Cell::new(Point::<Pixels>::default()));
        let pressed_center = Rc::new(Cell::new(false));
        let dragged_ring = Rc::new(Cell::new(false));
        let c = center.clone();
        let down_center = center.clone();
        let down_pressed = pressed_center.clone();
        let down_dragged = dragged_ring.clone();
        let move_center = center.clone();
        let move_pressed = pressed_center.clone();
        let move_dragged = dragged_ring.clone();
        let up_center = center.clone();
        let up_pressed = pressed_center.clone();
        let up_dragged = dragged_ring.clone();
        let out_pressed = pressed_center;
        let out_dragged = dragged_ring;
        let mut ticks = String::new();
        let muted = self.m.cut(endpoint + 2);
        for i in 0..=70 {
            let a = i * 4 - 140;
            let (len, weight) = if i % 5 == 0 { (11, 2.2) } else { (6, 1.4) };
            let alpha = if !muted && i * 10 <= v as i32 * 7 {
                1.
            } else if muted {
                0.14
            } else {
                0.22
            };
            ticks += &format!(
                r#"<path transform="rotate({a} 87 87)" d="M87 3v{len}" opacity="{alpha}" stroke-width="{weight}"/>"#
            );
        }
        let a = -140. + 2.8 * v as f32;
        let needle_alpha = if muted { 0.28 } else { 1.0 };
        let path = format!(
            r#"<svg xmlns="http://www.w3.org/2000/svg" width="174" height="174" viewBox="0 0 174 174" stroke="white" stroke-linecap="round">{ticks}<path transform="rotate({a} 87 87)" opacity="{needle_alpha}" stroke-width="3" d="M87 29v8"/></svg>"#
        );
        row()
            .id("gain-dial")
            .size(ui(174.))
            .relative()
            .justify_center()
            .cursor_pointer()
            .focusable()
            .tab_stop(true)
            .rounded_full()
            .focus_visible(|s| s.border_1().border_color(self.sub))
            .child(
                canvas(move |b, _, _| c.set(b.center()), |_, _, _, _| {})
                    .absolute()
                    .size_full(),
            )
            .child(
                col()
                    .size(ui(128.))
                    .rounded_full()
                    .relative()
                    .text_color(rgb(0x18191d))
                    .shadow(vec![shade(4., 8., 0x20233222), shade(0., 1., 0x11111424)])
                    .child(art(10).absolute().inset_0().size_full().rounded_full())
                    .items_center()
                    .justify_center()
                    .when_else(
                        muted,
                        |d| d.child(bold("静音", 22.).text_color(rgb(0x18191d)).opacity(0.68)),
                        |d| {
                            d.child(
                                row()
                                    .gap(ui(2.))
                                    .items_baseline()
                                    .child(bold(v.to_string(), 32.))
                                    .child(bold("%", 16.)),
                            )
                        },
                    )
                    .child(
                        txt(label.to_owned(), 12.)
                            .text_color(rgb(0x5a5a63))
                            .max_w(ui(105.))
                            .truncate(),
                    ),
            )
            .child(
                svg()
                    .data(path.as_bytes())
                    .text_color(self.ink)
                    .absolute()
                    .size_full(),
            )
            .on_mouse_down(MouseButton::Left, move |e, w, _| {
                let d = (e.position - down_center.get()) / crate::layout::scale(w);
                if let Some(level) = dial_value(d.x.into(), d.y.into()) {
                    down_pressed.set(false);
                    down_dragged.set(true);
                    dispatch(Action::Gain(level));
                } else {
                    down_pressed.set(true);
                    down_dragged.set(false);
                }
            })
            .on_mouse_move(move |e, w, _| {
                if e.pressed_button == Some(MouseButton::Left) {
                    let d = (e.position - move_center.get()) / crate::layout::scale(w);
                    if let Some(level) = dial_value(d.x.into(), d.y.into()) {
                        move_pressed.set(false);
                        move_dragged.set(true);
                        dispatch(Action::Gain(level));
                    }
                }
            })
            .on_mouse_up(MouseButton::Left, move |e, w, _| {
                let was_center = up_pressed.replace(false);
                let was_ring = up_dragged.replace(false);
                let d = (e.position - up_center.get()) / crate::layout::scale(w);
                if dial_center_click_toggles_mute(was_center, was_ring, d.x.into(), d.y.into()) {
                    dispatch(Action::ToggleGain(endpoint + 2));
                }
            })
            .on_mouse_up_out(MouseButton::Left, move |_, _, _| {
                out_pressed.set(false);
                out_dragged.set(false);
            })
            .on_scroll(move |e, _, cx| {
                let delta = e.delta.pixel_delta(px(10.)).y;
                if delta != px(0.) {
                    dispatch(Action::Gain(if delta > px(0.) {
                        v + 1
                    } else {
                        v.saturating_sub(1)
                    }));
                    cx.stop_propagation()
                }
            })
            .on_key_down(move |e, _, cx| {
                match e.keystroke.key.as_str() {
                    "up" | "right" => dispatch(Action::Gain(v + 1)),
                    "down" | "left" => dispatch(Action::Gain(v.saturating_sub(1))),
                    "space" | "enter" => dispatch(Action::ToggleGain(endpoint + 2)),
                    _ => return,
                }
                cx.stop_propagation()
            })
    }
}
#[cfg(test)]
mod tests {
    #[test]
    fn arc() {
        use super::dial_value;
        assert_eq!(dial_value(0., 0.), None);
        assert_eq!(dial_value(0., -70.), Some(50));
        assert_eq!(dial_value(-30., 70.), Some(0));
        assert_eq!(dial_value(30., 70.), Some(100));
    }
}
