use super::{
    dispatch, icons,
    model::{Action, Model},
};
use gpui::{prelude::*, *};
use std::{
    cell::Cell,
    rc::Rc,
    sync::{Arc, LazyLock},
};
pub type Button = Stateful<Div>;
pub fn row() -> Div {
    div().flex().items_center().gap(px(8.))
}
pub fn col() -> Div {
    div().flex().flex_col()
}
pub fn txt(s: impl Into<SharedString>, size: f32) -> Div {
    div()
        .text_size(px(size))
        .line_height(px(size * 1.4))
        .whitespace_nowrap()
        .child(s.into())
}
pub fn bold(s: impl Into<SharedString>, size: f32) -> Div {
    txt(s, size).font_weight(FontWeight::SEMIBOLD)
}
pub fn icon(name: &str, size: f32) -> Svg {
    let path = icons::path(name);
    svg().data(format!(r#"<svg width="24" height="24" viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg"><path d="{path}" stroke="white" fill="none" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"/></svg>"#).as_bytes()).size(px(size)).flex_none()
}
pub fn logo(h: usize, w: f32) -> Svg {
    let data: &[u8] = if h == 0 {
        include_bytes!("../assets/windows-silhouette.svg")
    } else {
        include_bytes!("../assets/mac-silhouette.svg")
    };
    svg().data(data).w(px(w)).h(px(w * 0.75)).flex_none()
}
static IMAGES: LazyLock<Vec<Arc<Image>>> = LazyLock::new(|| {
    let assets: [&[u8]; 10] = [
        include_bytes!("../assets/wall0.png"),
        include_bytes!("../assets/wall1.png"),
        include_bytes!("../assets/wall2.png"),
        include_bytes!("../assets/wall3.png"),
        include_bytes!("../assets/wall4.png"),
        #[cfg(target_os = "macos")]
        include_bytes!("../assets/AppLogo-Mac.png"),
        #[cfg(not(target_os = "macos"))]
        include_bytes!("../assets/AppLogo-Windows.png"),
        include_bytes!("../assets/v25-wall.png"),
        include_bytes!("../assets/v25-bg.png"),
        include_bytes!("../assets/v2-bg.png"),
        include_bytes!("../assets/stand.png"),
    ];
    assets
        .iter()
        .map(|b| Arc::new(Image::from_bytes(ImageFormat::Png, b.to_vec())))
        .collect()
});
pub fn art(i: usize) -> Img {
    img(IMAGES[i].clone())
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
#[derive(Clone, Copy)]
pub struct Kit {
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
            .gap(px(2.))
            .children(
                [6., 13., 18., 8., 15., 9.]
                    .into_iter()
                    .enumerate()
                    .map(|(j, h)| {
                        let b = div().h(px(h)).w(px(2.)).rounded_full().bg(fg);
                        if moving {
                            b.with_animation(
                                ("level", j),
                                Animation::new(std::time::Duration::from_millis(880)).repeat(),
                                move |d, v| {
                                    d.h(px(h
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
            (false, true) => [0x20252e, 0x586271, 0xe9edf2, 0xdfe5ec, 0xe9edf2, 0xd6dce6],
            (true, false) => [0xf4f5f7, 0xb1b6c0, 0x17181c, 0x323339, 0x25262c, 0x393a40],
            (true, true) => [0xf2f4f9, 0xb4bdc9, 0x252932, 0x22262f, 0x2c313b, 0x383e49],
        }
        .map(rgb);
        Self {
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
        let z = if self.m.soft {
            self.m.depth as f32 / 100.
        } else {
            0.
        };
        if z == 0. {
            return vec![];
        }
        [
            (1., if self.m.dark { 0x03060baf } else { 0x7789a373 }),
            (-1., if self.m.dark { 0x646d8155 } else { 0xffffffff }),
        ]
        .map(|(v, c)| BoxShadow {
            color: rgba(c).opacity(z).into(),
            offset: point(px(v * 6. * z), px(v * 6. * z)),
            blur_radius: px(if inset { 7. * z } else { 13. * z }),
            spread_radius: px(0.),
            inset,
        })
        .to_vec()
    }
    pub fn card(&self) -> Div {
        col()
            .flex_none()
            .rounded(px(24.))
            .bg(self.face)
            .shadow(self.shadow(false))
    }
    pub fn track(&self) -> Div {
        row()
            .gap_0()
            .rounded_full()
            .p(px(3.))
            .bg(self.pad)
            .shadow(self.shadow(true))
    }
    pub fn btn(&self, id: &str, a: Action, symbol: &str, label: &str, active: bool) -> Button {
        let mut b = act(id, a)
            .h(px(38.))
            .px(px(14.))
            .rounded_full()
            .bg(if active { self.ink } else { self.pad })
            .text_color(if active { self.bg } else { self.ink })
            .shadow(self.shadow(active));
        if !symbol.is_empty() {
            b = b.child(icon(symbol, 17.).text_color(if active { self.bg } else { self.ink }))
        }
        if !label.is_empty() {
            b = b.child(bold(label.to_owned(), 13.))
        }
        b
    }
    pub fn segment(&self, id: &str, a: Action, on: bool) -> Button {
        act(id, a)
            .flex_1()
            .h_full()
            .rounded_full()
            .text_color(if on { self.ink } else { self.sub })
            .when(on, |s| s.bg(self.face).shadow_sm())
    }
    pub fn slider(
        &self,
        id: &'static str,
        v: u32,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        let bounds = Rc::new(Cell::new(Bounds::<Pixels>::default()));
        let track = bounds.clone();
        let (thumb, height) = if id == "brightness" {
            (22., 9.)
        } else {
            (17., 6.)
        };
        let set = move |x: Pixels| {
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
            .h(px(26.))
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
                    .h(px(height))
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
                    .ml(px(-thumb * v as f32 / 100.))
                    .size(px(thumb))
                    .rounded_full()
                    .bg(rgb(0xffffff))
                    .shadow_md()
                    .border_1()
                    .border_color(rgb(0xdedfe4)),
            )
            .on_mouse_down(MouseButton::Left, move |e, _, _| down(e.position.x))
            .on_mouse_move(move |e, _, _| {
                if e.pressed_button == Some(MouseButton::Left) {
                    set(e.position.x)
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
impl Kit {
    pub fn knob(&self, v: u32, label: &str) -> Button {
        let center = Rc::new(Cell::new(Point::<Pixels>::default()));
        let c = center.clone();
        let move_to = move |p: Point<Pixels>| {
            let d = p - center.get();
            if let Some(level) = dial_value(d.x.into(), d.y.into()) {
                dispatch(Action::Gain(level))
            }
        };
        let down = move_to.clone();
        let mut ticks = String::new();
        let muted = self.m.cut(self.m.endpoint + 2);
        for i in 0..=70 {
            let a = i * 4 - 140;
            let (len, weight) = if i % 5 == 0 { (11, 2.2) } else { (6, 1.4) };
            let alpha = if !muted && i * 10 <= v as i32 * 7 {
                1.
            } else {
                0.22
            };
            ticks += &format!(
                r#"<path transform="rotate({a} 87 87)" d="M87 3v{len}" opacity="{alpha}" stroke-width="{weight}"/>"#
            );
        }
        let a = -140. + 2.8 * v as f32;
        let path = format!(
            r#"<svg xmlns="http://www.w3.org/2000/svg" width="174" height="174" viewBox="0 0 174 174" stroke="white" stroke-linecap="round">{ticks}<path transform="rotate({a} 87 87)" stroke-width="3" d="M87 29v8"/></svg>"#
        );
        row()
            .id("gain-dial")
            .size(px(174.))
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
                    .size(px(128.))
                    .rounded_full()
                    .bg(self.pad)
                    .shadow_md()
                    .items_center()
                    .justify_center()
                    .child(
                        row()
                            .gap(px(2.))
                            .items_baseline()
                            .child(bold(v.to_string(), 32.))
                            .child(bold("%", 16.)),
                    )
                    .child(
                        txt(label.to_owned(), 12.)
                            .text_color(self.sub)
                            .max_w(px(105.))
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
            .on_mouse_down(MouseButton::Left, move |e, _, _| down(e.position))
            .on_mouse_move(move |e, _, _| {
                if e.pressed_button == Some(MouseButton::Left) {
                    move_to(e.position)
                }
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
