use super::{
    dispatch, icons,
    model::{Action, Model},
};
use crate::{
    gesture::{Gestures, Kind},
    layout::ui,
    material::Comfort,
};
use gpui::{prelude::*, *};
use std::{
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
        11 => include_bytes!("../assets/panorama.png"),
        _ => panic!("image slot out of bounds: {i}"),
    }
}
static IMAGES: [OnceLock<Arc<Image>>; 12] = [const { OnceLock::new() }; 12];
pub fn art(i: usize) -> Img {
    img(IMAGES[i]
        .get_or_init(|| Arc::new(Image::from_bytes(ImageFormat::Png, asset_bytes(i).to_vec())))
        .clone())
}
pub fn act(id: &str, a: Action) -> Button {
    act_plain(id, a)
        .hover(|s| s.bg(rgba(0x19b9801c)))
        .active(|s| s.bg(rgba(0x19b98033)))
}
// GPUI permits exactly one hover and active style per interactive div.
pub fn act_plain(id: &str, a: Action) -> Button {
    row()
        .id(SharedString::from(id.to_owned()))
        .focusable()
        .tab_stop(true)
        .cursor_pointer()
        .justify_center()
        .focus_visible(|s| s.border_2().border_color(rgb(0x17936b)))
        .on_click(move |_, _, _| dispatch(a))
}
pub struct Kit {
    rails: std::cell::RefCell<
        std::collections::HashMap<String, Rc<std::cell::RefCell<crate::motion::Rail>>>,
    >,
    pub gestures: Gestures,
    pub comfort: Comfort,
    pub jade: Rgba,
    pub accent: Rgba,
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
        self.signal(self.accent)
    }
    pub fn signal(&self, fg: Rgba) -> Div {
        let moving = !self.still() && !crate::live::enabled();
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
        let comfort = Comfort::current();
        let [ink, sub, bg, pad, face, line, accent, jade] = match (m.dark, comfort.contrast) {
            (false, false) => [
                0x171b1d, 0x545f63, 0xf0f4f5, 0xeaf0ef, 0xffffff, 0xe1e8e6, 0x08664b, 0x11865f,
            ],
            (true, false) => [
                0xf2f6f6, 0xadb9bc, 0x14181b, 0x32393c, 0x272c2f, 0x3d4547, 0x69efbf, 0x22ac7c,
            ],
            (false, true) => [
                0x111114, 0x30383a, 0xeef1f2, 0xdce4e3, 0xffffff, 0x697575, 0x004a31, 0x006648,
            ],
            (true, true) => [
                0xffffff, 0xf1f5f4, 0x0c1012, 0x23292b, 0x171b1e, 0xa7b9b3, 0x9ffed6, 0x60edb3,
            ],
        }
        .map(rgb);
        Self {
            rails: Default::default(),
            gestures: Default::default(),
            comfort,
            jade,
            accent,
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
    pub fn still(&self) -> bool {
        self.m.on(12) || self.comfort.still
    }
    pub fn shadow(&self, inset: bool) -> Vec<BoxShadow> {
        self.relief(inset, false)
    }
    fn relief(&self, inset: bool, lift: bool) -> Vec<BoxShadow> {
        let z = self.m.depth as f32 / 100.;
        if !self.m.soft || z == 0. || self.comfort.contrast {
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
            .rounded(ui(17.))
            .bg(self
                .face
                .opacity(if self.comfort.opaque { 1. } else { 0.955 }))
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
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
            .bg(self.glass(1))
            .shadow(self.shadow(true))
    }
    #[track_caller]
    pub fn selection(&self, id: &str, on: bool) -> f32 {
        self.motion
            .borrow_mut()
            .select(id, on, self.still(), self.now)
    }
    #[track_caller]
    pub fn btn(&self, id: &str, a: Action, symbol: &str, label: &str, active: bool) -> Button {
        let primary = self.primary_ink();
        let tab = matches!(a, Action::Tab(_));
        let fg = if active {
            if tab { self.accent } else { primary }
        } else {
            self.ink
        };
        let mut b = if tab {
            self.segment("panel-tabs", id, a, active)
        } else {
            let base = self.glass(if active { 8 } else { 0 });
            act_plain(id, a)
                .bg(base)
                .shadow(if self.m.soft {
                    self.shadow(false)
                } else {
                    vec![shade(1., 4., 0x15262113)]
                })
                .hover(move |s| s.bg(base).opacity(0.88))
                .active(move |s| s.bg(base).opacity(0.71))
        }
        .h(ui(36.))
        .px(ui(13.))
        .rounded_full()
        .gap(ui(6.))
        .text_color(fg);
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
        color: Hsla,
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
        self.choice(group, id, Some(a), on)
    }
    pub fn choice(&self, group: &str, id: &str, a: Option<Action>, on: bool) -> Button {
        let press = self.gestures.active(group);
        let hot = press.as_ref().map_or(on, |(hot, _)| hot.as_ref() == id);
        let t = self.selection(&format!("{group}/{id}"), hot);
        let lifted = press.is_some() && !self.still();
        let b = row()
            .id(SharedString::from(id.to_owned()))
            .justify_center()
            .flex_1()
            .h_full()
            .rounded_full()
            .text_color(crate::motion::mix(self.ink, self.accent, t));
        let b = if a.is_some() || on {
            self.gestures
                .bind(b, group, id, a, Kind::Choice)
                .hover(|s| s.bg(rgba(0x12b88714)))
        } else {
            b.opacity(0.61)
        };
        let shadows = if self.m.soft {
            self.shadow(false)
        } else {
            vec![shade(1., 4., 0x10252229)]
        };
        self.thumb(b, group, t, self.glass(if lifted { 3 } else { 2 }), shadows)
    }
    // Use a pale lens even on a dark rail. A dark segment backing carries text,
    // while the silhouette alone has to make this handle easy to find.
    fn handle_material(&self, raised: bool) -> Hsla {
        crate::material::surface(if raised { 3 } else { 2 }, false, self.comfort.opaque)
    }
    pub fn toggle(&self, id: &str, on: bool, a: Action) -> Button {
        let held = self.gestures.active(id);
        let t = self.selection(id, held.as_ref().and_then(|v| v.1).map_or(on, |n| n > 0));
        let raised = held.is_some() && !self.still();
        let w = if raised { 32. } else { 25. };
        let h = if raised { 28. } else { 18. };
        let bg = crate::motion::mix(
            if self.m.dark {
                rgb(0x535d60)
            } else {
                rgb(0xbfc7c8)
            },
            self.jade,
            t,
        );
        let b = row()
            .id(SharedString::from(id.to_owned()))
            .flex_none()
            .w(ui(46.))
            .h(ui(28.))
            .justify_center()
            .child(
                div()
                    .w(ui(46.))
                    .h(ui(22.))
                    .rounded_full()
                    .bg(bg)
                    .relative()
                    .child(
                        div()
                            .absolute()
                            .left(ui(2. + t * 17. - (w - 25.) * 0.5))
                            .top(ui((22. - h) * 0.5))
                            .w(ui(w))
                            .h(ui(h))
                            .rounded_full()
                            .shadow(vec![shade(1., 3., 0x0f281f38)])
                            .bg(self.handle_material(raised)),
                    ),
            );
        self.gestures
            .bind(b, id, id, Some(a), Kind::Toggle(on))
            .rounded_full()
            .hover(|s| s.opacity(0.88))
    }
    pub fn slider(
        &self,
        id: impl Into<SharedString>,
        v: u32,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        let id = id.into();
        let hold = self.gestures.active(&id);
        let t = hold.as_ref().and_then(|(_, v)| *v).unwrap_or(v).min(100) as f32 / 100.;
        let raised = hold.is_some() && !self.still();
        let (w, h) = if raised { (38., 28.) } else { (28., 18.) };
        // A fixed center range keeps the ends under the cursor even while the lens lifts.
        let b = row()
            .id(id.clone())
            .h(ui(28.))
            .min_w(ui(46.))
            .relative()
            .flex_1()
            .child(
                div()
                    .absolute()
                    .left(ui(7.))
                    .right(ui(7.))
                    .h(ui(5.))
                    .rounded_full()
                    .bg(if self.m.dark {
                        rgb(0x525c5c)
                    } else {
                        rgb(0xcdd5d4)
                    })
                    .child(div().h_full().rounded_full().bg(self.jade).w(relative(t))),
            )
            .child(
                div()
                    .absolute()
                    .left(relative(t))
                    .ml(ui(14. - 28. * t - w * 0.5))
                    .w(ui(w))
                    .h(ui(h))
                    .rounded_full()
                    .shadow(vec![shade(1., if raised { 8. } else { 5. }, 0x102c2436)])
                    .bg(self.handle_material(raised)),
            );
        self.gestures
            .bind(b, &id, &id, Some(f(0)), Kind::Range(Rc::new(f)))
            .rounded_full()
            .hover(|s| s.bg(rgba(0x0ac5940a)))
            .on_key_down(move |e, _, cx| {
                let delta = if e.keystroke.modifiers.shift { 10 } else { 1 };
                let next = match e.keystroke.key.as_str() {
                    "left" | "down" => v.saturating_sub(delta),
                    "right" | "up" => (v + delta).min(100),
                    "home" => 0,
                    "end" => 100,
                    _ => return,
                };
                dispatch(f(next));
                cx.stop_propagation();
            })
    }
}

pub(crate) fn dial_value(x: f32, y: f32) -> Option<u32> {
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
        let mic = self.m.mic;
        let track = crate::live::with(|s| {
            s.snapshot
                .audio
                .as_ref()?
                .list(mic)
                .get(endpoint)
                .map(|t| t.id)
        })
        .flatten();
        let id = format!("gain-dial-{mic}-{endpoint}-{track:?}");
        let pressed = self.gestures.active(&id).is_some() && !self.still();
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
        let dial = row()
            .id("gain-dial")
            .size(ui(174.))
            .relative()
            .justify_center()
            .rounded_full()
            .child(
                col()
                    .size(ui(128.))
                    .rounded_full()
                    .relative()
                    .text_color(self.ink)
                    .bg(self.glass(if pressed { 3 } else { 0 }))
                    .shadow(vec![shade(4., 8., 0x20233222), shade(0., 1., 0x11111424)])
                    .items_center()
                    .justify_center()
                    .when_else(
                        muted,
                        |d| d.child(bold("静音", 22.).text_color(self.sub)),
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
                            .text_color(self.sub)
                            .max_w(ui(105.))
                            .truncate(),
                    ),
            )
            .child(
                svg()
                    .data(path.as_bytes())
                    .text_color(if muted { self.sub } else { self.accent })
                    .absolute()
                    .size_full(),
            );
        self.gestures
            .bind(
                dial,
                &id,
                &id,
                Some(Action::ToggleGain(endpoint + 2)),
                Kind::Dial,
            )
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
