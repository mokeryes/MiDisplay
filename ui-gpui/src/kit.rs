use super::{
    dispatch, icons,
    model::{Action, Model},
};
pub(crate) use crate::material::Finish;
use crate::{
    gesture::{Gestures, Kind},
    layout::ui,
    material::{Comfort, Theme},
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
    pub theme: Theme,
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
        let theme = Theme::for_soft(m.soft);
        let [ink, sub, bg, pad, face, line, accent, jade] =
            theme.colors(m.dark, comfort.contrast).map(rgb);
        Self {
            theme,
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
    /// Decorative depth belongs to controls. Content cards stay flat.
    pub fn shadow(&self, inset: bool) -> Vec<BoxShadow> {
        self.relief(inset, false)
    }
    fn relief(&self, inset: bool, lift: bool) -> Vec<BoxShadow> {
        let z = self.m.depth.min(100) as f32 / 100.;
        if self.theme != Theme::Relief || z == 0. || self.comfort.contrast {
            return vec![];
        }
        let (x, y, radius) = if inset {
            (2.5, 3., 5.)
        } else if lift {
            (4., 5., 9.)
        } else {
            (3., 4., 6.)
        };
        let (low, high, rim) = if self.m.dark {
            (0x080a10de, 0x53607699, 0xffffff26)
        } else {
            (0x7184a080, 0xffffffff, 0xffffffdb)
        };
        let strength = (z * 1.6).min(1.);
        let edge = |x: f32, y: f32, radius: f32, tint: u32, inner: bool| BoxShadow {
            color: Hsla::from(rgba(tint)).opacity(strength),
            offset: point(px(x * z), px(y * z)),
            blur_radius: px((radius * z).max(0.5)),
            inset: inner,
            spread_radius: px(0.),
        };
        vec![
            edge(x, y, radius, low, inset),
            edge(-x, -x, radius, high, inset),
            edge(0.75, 1., 1.5, rim, !inset),
        ]
    }
    pub fn floating(&self) -> Vec<BoxShadow> {
        // Even at zero emboss a popover needs to separate from what it covers.
        if self.theme == Theme::Glass {
            return haze();
        }
        if self.comfort.contrast {
            return vec![shade(1., 2., 0x070e1af0)];
        }
        vec![
            shade(9., 23., if self.m.dark { 0x070a11a8 } else { 0x37496045 }),
            shade(1., 3., 0x1b273326),
        ]
    }
    pub fn pressable(&self, button: Button, inset: bool) -> Button {
        if self.theme == Theme::Glass {
            return button;
        }
        let hover = if inset {
            self.surface(Finish::Selection)
        } else {
            self.face.into()
        };
        let down = self.surface(Finish::Pressed);
        button
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
            .shadow(self.shadow(inset))
            .hover(|s| s.bg(hover).shadow(self.relief(inset, true)))
            .active(|s| s.bg(down).shadow(self.shadow(true)))
    }
    pub fn primary_action(&self, button: Button) -> Button {
        if self.theme == Theme::Glass {
            return button;
        }
        let down = crate::motion::mix(
            self.surface(Finish::Primary).into(),
            self.primary_ink(),
            0.055,
        );
        button
            .shadow(self.shadow(false))
            .hover(|s| s.shadow(self.relief(false, true)))
            .active(|s| s.bg(down).shadow(self.shadow(true)))
    }
    pub fn keycap(&self, id: &str, a: Action) -> Button {
        if self.theme == Theme::Glass {
            return act(id, a);
        }
        self.pressable(act_plain(id, a).bg(self.surface(Finish::Control)), false)
    }
    pub fn card(&self) -> Div {
        let glass = self.theme == Theme::Glass;
        col()
            .flex_none()
            .rounded(ui(17.))
            .bg(self.face.opacity(if glass && !self.comfort.opaque {
                0.955
            } else {
                1.
            }))
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
            .when(glass, |d| {
                d.shadow(vec![shade(
                    2.,
                    5.,
                    if self.m.dark { 0x10111622 } else { 0x181e2c0b },
                )])
            })
    }
    pub fn track(&self) -> Div {
        row()
            .gap_0()
            .rounded_full()
            .p(ui(3.))
            .bg(self.surface(Finish::Track))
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
            let base = self.surface(if active {
                Finish::Primary
            } else {
                Finish::Control
            });
            let b = act_plain(id, a).bg(base);
            if self.m.soft {
                if active {
                    self.primary_action(b)
                } else {
                    self.pressable(b, false)
                }
            } else {
                b.shadow(vec![shade(1., 4., 0x15262113)])
                    .hover(move |s| s.bg(base).opacity(0.88))
                    .active(move |s| s.bg(base).opacity(0.71))
            }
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
            self.shadow(true)
        } else {
            vec![shade(1., 4., 0x10252229)]
        };
        self.thumb(
            b,
            group,
            t,
            self.surface(if lifted && !self.m.soft {
                Finish::Pressed
            } else {
                Finish::Selection
            }),
            shadows,
        )
    }
    pub fn toggle(&self, id: &str, on: bool, a: Action) -> Button {
        let held = self.gestures.active(id);
        let t = self.selection(id, held.as_ref().and_then(|v| v.1).map_or(on, |n| n > 0));
        let pressed = held.is_some();
        let raised = pressed && !self.still() && !self.m.soft;
        let w = if self.m.soft {
            19.
        } else if raised {
            32.
        } else {
            25.
        };
        let h = if self.m.soft {
            19.
        } else if raised {
            28.
        } else {
            18.
        };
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
                    .shadow(self.shadow(true))
                    .relative()
                    .child(
                        div()
                            .absolute()
                            .left(ui(2. + t * 17. - (w - 25.) * 0.5))
                            .top(ui((22. - h) * 0.5))
                            .w(ui(w))
                            .h(ui(h))
                            .rounded_full()
                            .shadow(if self.m.soft {
                                self.shadow(pressed)
                            } else {
                                vec![shade(1., 3., 0x0f281f38)]
                            })
                            .bg(self.handle_material(raised))
                            .when(
                                self.m.soft && (self.comfort.contrast || self.m.depth == 0),
                                |d| d.border_1().border_color(self.sub),
                            ),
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
        let pressed = hold.is_some();
        let raised = pressed && !self.still() && !self.m.soft;
        let (w, h) = if self.m.soft {
            (20., 20.)
        } else if raised {
            (38., 28.)
        } else {
            (28., 18.)
        };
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
                    .h(ui(if self.m.soft { 8. } else { 5. }))
                    .rounded_full()
                    .shadow(self.shadow(true))
                    .bg(if self.m.soft {
                        self.pad
                    } else if self.m.dark {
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
                    .shadow(if self.m.soft {
                        self.shadow(pressed)
                    } else {
                        vec![shade(1., if raised { 8. } else { 5. }, 0x102c2436)]
                    })
                    .bg(self.handle_material(raised))
                    .when(
                        self.m.soft && (self.comfort.contrast || self.m.depth == 0),
                        |d| d.border_1().border_color(self.sub),
                    ),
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
        let pressed = self.gestures.active(&id).is_some() && (self.m.soft || !self.still());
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
                    .bg(self.surface(if pressed {
                        Finish::Pressed
                    } else {
                        Finish::Control
                    }))
                    .shadow(if self.m.soft {
                        self.relief(pressed, true)
                    } else {
                        vec![shade(4., 8., 0x20233222), shade(0., 1., 0x11111424)]
                    })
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
