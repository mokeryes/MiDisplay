use super::{
    dispatch, icons,
    model::{Action, Model},
};
pub(crate) use crate::material::Finish;
use crate::{
    gallery::ControlKind,
    gesture::{Gestures, Kind},
    layout::ui,
    material::{Comfort, Theme},
    motion::{Control, Lift},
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
        0 => include_bytes!(concat!(env!("OUT_DIR"), "/wall0.png")),
        1 => include_bytes!(concat!(env!("OUT_DIR"), "/wall1.png")),
        2 => include_bytes!(concat!(env!("OUT_DIR"), "/wall2.png")),
        3 => include_bytes!(concat!(env!("OUT_DIR"), "/wall3.png")),
        4 => include_bytes!(concat!(env!("OUT_DIR"), "/wall4.png")),
        #[cfg(target_os = "macos")]
        5 => include_bytes!("../assets/AppLogo-Mac.png"),
        #[cfg(not(target_os = "macos"))]
        5 => include_bytes!("../assets/AppLogo-Windows.png"),
        6 => include_bytes!("../assets/v25-wall.png"),
        7 => include_bytes!("../assets/v25-bg.png"),
        8 => include_bytes!("../assets/v2-bg.png"),
        9 => include_bytes!("../assets/stand.png"),
        10 => include_bytes!("../assets/dial-metal.png"),
        11 => include_bytes!(concat!(env!("OUT_DIR"), "/panorama.png")),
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
    pub(crate) gallery: crate::gallery::Frame,
    pub(crate) quick_panel: bool,
    pub(crate) resizing: bool,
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
            gallery: Default::default(),
            quick_panel: false,
            resizing: false,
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
        self.resizing || self.m.on(12) || self.comfort.still
    }
    pub(crate) fn tile_position(&self, id: u32, target: (f32, f32), immediate: bool) -> (f32, f32) {
        self.motion
            .borrow_mut()
            .tile_position(id, target, immediate || self.still(), self.now)
    }
    /// Gallery's depth preference scales shadow alpha without moving edges.
    pub fn shadow(&self, inset: bool) -> Vec<BoxShadow> {
        self.relief(inset, false)
    }
    fn relief(&self, inset: bool, lift: bool) -> Vec<BoxShadow> {
        let z = self.m.depth.min(100) as f32 / 100.;
        if self.theme != Theme::Relief || z == 0. || self.comfort.contrast {
            return vec![];
        }
        if self.quick_panel {
            // The tray is one compact sheet. Its inset buttons only rise a
            // point so their penumbra never runs into the next display row.
            let mut edge = shade(1., if lift { 2. } else { 1.5 }, 0x141c262b);
            edge.color = edge.color.opacity(z);
            edge.inset = inset;
            return vec![edge];
        }
        // GPUI takes Gaussian sigma, half the CSS blur radius. Keep both
        // shadows neutral so a raised control does not tint its neighbour.
        let (low, high, y, sigma) = if self.m.dark {
            (
                rgb(0x000000).opacity(0.94),
                rgb(0x6c7481).opacity(0.22),
                5.,
                5.5,
            )
        } else {
            (
                rgb(0x15202b).opacity(0.22),
                rgb(0xffffff).opacity(0.94),
                4.,
                5.,
            )
        };
        let scale = if inset {
            0.42
        } else if lift {
            1.12
        } else {
            1.
        };
        let strength = if inset { z * 0.55 } else { z };
        let edge = |x: f32, y: f32, sigma: f32, tint: Rgba| BoxShadow {
            color: tint.opacity(strength).into(),
            offset: point(px(x * scale), px(y * scale)),
            blur_radius: px(sigma * scale),
            inset,
            spread_radius: px(0.),
        };
        vec![edge(4., y, sigma, low), edge(-4., -4., 4.5, high)]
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
            shade(9., 15., if self.m.dark { 0x00000085 } else { 0x15202b31 }),
            shade(1., 3., 0x1324211f),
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
            .bg(self.face.opacity(if self.liquid() { 0.95 } else { 1. }))
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
            .when(!glass && !self.comfort.contrast, |d| {
                let mut shadows = if self.quick_panel {
                    vec![]
                } else {
                    self.shadow(false)
                };
                // An inset stroke gives flat cards a boundary at zero depth
                // without reducing the space available for table columns.
                shadows.push(BoxShadow {
                    color: self.line.into(),
                    spread_radius: px(if self.quick_panel { 0.5 } else { 1. }),
                    inset: true,
                    ..shade(0., 0., 0)
                });
                d.shadow(shadows)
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
        if !self.liquid() {
            self.motion
                .borrow_mut()
                .select(id, on, self.still(), self.now)
        } else if self.still() {
            if on { 1. } else { 0. }
        } else {
            self.motion.borrow_mut().selection(id, on, self.now)
        }
    }
    fn lift(&self, id: &str, control: Control, held: bool) -> Lift {
        if !self.liquid() || self.still() {
            return Lift::default();
        }
        self.motion
            .borrow_mut()
            .lift(id, control, held, self.gestures.pulse(id), self.now)
    }
    /// Call before adding the label. The plate paints behind the content
    /// without changing the outer button's size, focus ring or event handlers.
    pub(crate) fn plate(&self, id: &str, b: Button, base: Hsla) -> Button {
        let radius = if id == "fold-sidebar" { 12. } else { 0. };
        self.button_plate(id, b, base, radius, false)
    }
    pub(crate) fn quiet_plate(&self, id: &str, b: Button, radius: f32) -> Button {
        self.button_plate(id, b, self.surface(Finish::Control), radius, true)
    }
    pub(crate) fn button_plate(
        &self,
        id: &str,
        b: Button,
        base: Hsla,
        radius: f32,
        quiet: bool,
    ) -> Button {
        let key: SharedString = format!("plate/{id}").into();
        let press = self
            .lift(&key, Control::Button, self.gestures.button_down(&key))
            .expansion;
        // Gallery's 1.3pt inset only changes the decorative frame. The label,
        // hit rectangle and keyboard focus stay fixed throughout the spring.
        let inset = ui(1.3 * press);
        let ordinary = base == self.surface(Finish::Control);
        let plate = div()
            .absolute()
            .left(inset)
            .right(inset)
            .top(inset)
            .bottom(inset)
            .rounded_full()
            .when(radius > 0., |p| p.rounded(ui(radius)));
        let plate = if quiet {
            plate
                .bg(base.opacity(0.36))
                .group_hover(key.clone(), |s| s.bg(base))
        } else {
            plate.bg(base).shadow(vec![shade(
                0.8 - 0.5 * press,
                2.6 - 1.1 * press,
                0x14251f17,
            )])
        };
        let plate = plate.when(ordinary, |p| {
            let pigment = rgba(0x12cf85ff);
            let strength = press.clamp(0., 1.);
            p.child(
                div()
                    .absolute()
                    .inset_0()
                    .rounded_full()
                    .when(radius > 0., |t| t.rounded(ui(radius)))
                    .bg(pigment.opacity(0.22 * strength))
                    .group_hover(key.clone(), |s| {
                        s.bg(pigment.opacity(0.095 + 0.125 * strength))
                    }),
            )
        });
        let b = b
            .group(key.clone())
            .relative()
            .child(plate)
            .when(ordinary, |b| b.hover(|s| s.text_color(self.accent)))
            .active(|s| s.opacity(0.88));
        if self.still() {
            b
        } else {
            self.gestures.observe_button(b, key)
        }
    }
    #[track_caller]
    pub fn btn(&self, id: &str, a: Action, symbol: &str, label: &str, active: bool) -> Button {
        let primary = self.primary_ink();
        let tab = matches!(a, Action::Tab(_));
        let fg = if active {
            if tab { self.ink } else { primary }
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
            let b = act_plain(id, a);
            if self.m.soft {
                let b = b.bg(base);
                if active {
                    self.primary_action(b)
                } else {
                    self.pressable(b, false)
                }
            } else if self.liquid() {
                self.plate(id, b, base)
            } else {
                b.bg(base)
                    .shadow(vec![shade(1., 4., 0x15262113)])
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
        #[cfg(feature = "snapshots")]
        let b = crate::glass_check::buttons::observe(id, b);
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
        let (projection, lift) = if !self.liquid() || self.still() {
            Default::default()
        } else {
            let held = self.gestures.active(group).is_some() || self.gestures.button_down(group);
            let projection =
                self.motion
                    .borrow_mut()
                    .follow(group, self.gestures.tracking(group), self.now);
            (projection, self.lift(group, Control::Segment, held))
        };
        let color = if lift.optics > 0. {
            self.lens_material(lift.optics, false)
        } else {
            color
        };
        let sidebar = matches!(group, "sidebar" | "sidebar-settings");
        let radius = match group {
            "endpoints" => Some(12.),
            "peers" => Some(13.),
            _ if sidebar => Some(12.),
            _ => None,
        };
        button.relative().child(
            canvas(
                move |bounds, _, _| measure.borrow_mut().measure(bounds, t),
                move |_, _, window, _| {
                    let Some((bounds, alpha)) = rail.borrow_mut().thumb() else {
                        return;
                    };
                    let scale = crate::layout::scale(window);
                    let bounds = projection.apply(bounds, lift.expansion, scale);
                    let r = radius.map_or(bounds.size.height * 0.5, |r| {
                        px((r + 6. * lift.expansion) * scale)
                    });
                    let corners = Corners::all(r);
                    // The two sidebar plates cross-fade independently. Their
                    // relief must disappear with the face, not a frame later.
                    let mut shadows = shadows;
                    if sidebar && alpha < 1. {
                        for shadow in &mut shadows {
                            shadow.color = shadow.color.opacity(alpha);
                        }
                    }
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
        let b = row()
            .id(SharedString::from(id.to_owned()))
            .justify_center()
            .flex_1()
            .h_full()
            .rounded_full()
            .text_color(crate::motion::mix(self.sub, self.ink, t));
        let b = if a.is_some() || on {
            self.gestures.bind(b, group, id, a, Kind::Choice).when_else(
                self.liquid(),
                |b| b.hover(|s| s.text_color(self.accent)),
                |b| b.hover(|s| s.bg(rgba(0x12b88714))),
            )
        } else {
            b.opacity(0.61)
        };
        let shadows = if self.m.soft {
            self.shadow(false)
        } else if self.liquid() {
            vec![shade(
                0.7,
                1.9,
                if self.m.dark { 0x0a1c1a3d } else { 0x0a1c1a29 },
            )]
        } else {
            vec![shade(1., 4., 0x10252229)]
        };
        self.thumb(b, group, t, self.surface(Finish::Selection), shadows)
    }
    /// A single GPUI gesture layer sits over either rendering path. No native
    /// view owns keyboard focus or dispatches the associated business action.
    fn gallery_control(
        &self,
        id: &str,
        kind: ControlKind,
        target: f32,
        pressed: bool,
    ) -> Option<Div> {
        if !self.liquid() || self.still() {
            return None;
        }
        let down = self
            .motion
            .borrow_mut()
            .native_pressed(pressed, self.gestures.take_native_pulse(id));
        self.native_control(id, kind, target, down)
    }

    pub fn toggle(&self, id: &str, on: bool, a: Action) -> Button {
        let held = self.gestures.active(id);
        let desired = held.as_ref().and_then(|v| v.1).map_or(on, |n| n > 0);
        let target = if desired { 1. } else { 0. };
        let pressed = held.is_some();
        let visual = self
            .gallery_control(id, ControlKind::Toggle, target, pressed)
            .unwrap_or_else(|| self.toggle_track(id, desired, target, pressed));
        let b = row()
            .id(SharedString::from(id.to_owned()))
            .flex_none()
            .w(ui(46.))
            .h(ui(28.))
            .justify_center()
            .child(visual);
        self.gestures
            .bind(
                b,
                id,
                id,
                Some(a),
                Kind::Toggle {
                    on,
                    directional: self.liquid(),
                },
            )
            .rounded_full()
            .when(!self.liquid(), |b| b.hover(|s| s.opacity(0.88)))
    }

    pub(crate) fn level_track(&self) -> Rgba {
        if self.comfort.contrast {
            self.pad
        } else if self.m.dark {
            rgb(0x454950)
        } else {
            rgb(0xd3d7dc)
        }
    }

    fn switch_well(&self, well: f32) -> Rgba {
        if self.m.soft && self.quick_panel && !self.comfort.contrast {
            return crate::motion::mix(rgb(0x85888c), self.jade, well);
        }
        let off = if self.m.soft {
            self.level_track()
        } else if self.liquid() {
            // UiUi's tertiaryLabel composited on the Gallery card. The
            // shared path must also tint what the lifted lens samples.
            rgb(if self.m.dark { 0x616469 } else { 0xc5c5c7 })
        } else {
            rgb(if self.m.dark { 0x535d60 } else { 0xbfc7c8 })
        };
        crate::motion::mix(off, self.jade, well)
    }

    fn toggle_track(&self, id: &str, desired: bool, target: f32, pressed: bool) -> Div {
        let (position, well) = if !self.liquid() {
            let t = self.selection(id, desired);
            (t, t)
        } else if self.still() {
            (target, target)
        } else {
            self.motion
                .borrow_mut()
                .toggle(id, target, self.gestures.pan(id), self.now)
        };
        let lift = self.lift(id, Control::Thumb, pressed);
        let (w, h) = self.thumb_size(true, pressed, lift.expansion);
        let (width, height, left) = if self.liquid() {
            // UiUi switch model bounds are 63 × 28 before the scale to 46pt.
            (
                46.,
                28. * 46. / 63.,
                (20.5 + position * 22.) * 46. / 63. - w * 0.5,
            )
        } else if self.m.soft {
            // The visible switch sits inside the unchanged 46 × 28 hit area.
            (36., h + 4., 2. + position * (32. - w))
        } else {
            (46., 22., 2. + position * 17. - (w - 25.) * 0.5)
        };
        div()
            .w(ui(width))
            .h(ui(height))
            .rounded_full()
            .bg(self.switch_well(well))
            .when(self.m.soft && !self.quick_panel, |d| {
                d.shadow(self.shadow(false))
            })
            .relative()
            .child(
                self.handle(true, pressed, lift)
                    .left(ui(left))
                    .top(ui((height - h) * 0.5))
                    .w(ui(w))
                    .h(ui(h)),
            )
    }

    fn thumb_size(&self, toggle: bool, pressed: bool, expansion: f32) -> (f32, f32) {
        // Keep the full 28pt gesture target. At rest, a circular slider thumb
        // leaves more of a compact range visible and differs from a switch.
        if cfg!(windows) && !toggle && !self.m.soft {
            let lift = if self.liquid() {
                expansion
            } else {
                f32::from(pressed && !self.still())
            };
            let diameter = 18. + 10. * lift;
            return (diameter, diameter);
        }
        if self.liquid() {
            lens_size(toggle, expansion)
        } else if self.m.soft {
            if !toggle {
                (16., 16.)
            } else if self.quick_panel {
                (17., 17.)
            } else {
                (18., 18.)
            }
        } else if pressed && !self.still() {
            (if toggle { 32. } else { 38. }, 28.)
        } else {
            (if toggle { 25. } else { 28. }, 18.)
        }
    }

    fn handle(&self, toggle: bool, pressed: bool, lift: Lift) -> Div {
        let d = div().absolute().rounded_full();
        if self.m.soft {
            let outline = self.comfort.contrast || self.m.depth == 0;
            return d
                .bg(self.handle_material(false))
                .when(outline, |d| d.border_1().border_color(self.sub))
                .when(!outline, |d| {
                    let mut shadow = if toggle {
                        shade(1., 2., 0x154d4138)
                    } else {
                        shade(1., 2.5, 0x10342c3b)
                    };
                    shadow.color = shadow.color.opacity(self.m.depth as f32 / 60.);
                    if pressed {
                        shadow.offset.y = px(0.);
                        shadow.blur_radius = px(1.);
                    }
                    let mut shadows = vec![shadow];
                    if !toggle {
                        let mut rim = shade(0., 0., 0x14251f20);
                        rim.spread_radius = px(0.5);
                        shadows.push(rim);
                    }
                    d.shadow(shadows)
                });
        }
        if !self.liquid() {
            let raised = pressed && !self.still();
            let shadow = if toggle {
                shade(1., 3., 0x0f281f38)
            } else {
                shade(1., if raised { 8. } else { 5. }, 0x102c2436)
            };
            return d.shadow(vec![shadow]).bg(self.handle_material(raised));
        }
        // GPUI paints the drop shadow before the refractive quad reads
        // its background. Move the umbra below the lifted glass so that
        // it cannot darken the track captured through the thumb.
        let t = lift.optics;
        let mut shadow = shade(1. + 12. * t, 3. + t, 0x10241d30);
        shadow.spread_radius = px(-9. * t);
        d.shadow(vec![shadow]).bg(self.lens_material(t, true))
    }

    fn slider_track(&self, t: f32, fill: Rgba) -> Div {
        let track = div().absolute().left(ui(7.)).right(ui(7.)).rounded_full();
        let groove = self.level_track();
        if !self.liquid() {
            return track
                .h(ui(if self.m.soft { 6. } else { 5. }))
                .bg(groove)
                .child(div().h_full().rounded_full().bg(fill).w(relative(t)));
        }
        // Gallery paints the full 26/34-scaled track. Its filled
        // end is a round cap at the pointer's 14pt center inset.
        div()
            .absolute()
            .left_0()
            .right_0()
            .rounded_full()
            .h(ui(6. * 26. / 34.))
            .bg(groove)
            .child(
                div()
                    .absolute()
                    .left(ui(14.))
                    .right(ui(14.))
                    .h_full()
                    .child(
                        div().relative().h_full().w(relative(t)).child(
                            div()
                                .absolute()
                                .left(ui(-14.))
                                .right_0()
                                .h_full()
                                .rounded_full()
                                .bg(fill),
                        ),
                    ),
            )
    }

    pub fn slider(
        &self,
        id: impl Into<SharedString>,
        v: u32,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        self.slider_with_fill(id.into(), v, false, f)
    }

    pub fn audio_slider(
        &self,
        id: impl Into<SharedString>,
        v: u32,
        muted: bool,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        self.slider_with_fill(id.into(), v, muted, f)
    }

    fn slider_with_fill(
        &self,
        id: SharedString,
        v: u32,
        muted: bool,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        let hold = self.gestures.active(&id);
        let target = hold.as_ref().and_then(|(_, v)| *v).unwrap_or(v).min(100) as f32 / 100.;
        let pressed = hold.is_some();
        let b = row()
            .id(id.clone())
            .h(ui(28.))
            .min_w(ui(46.))
            .relative()
            .flex_1();
        let kind = if muted {
            ControlKind::MutedSlider
        } else {
            ControlKind::Slider
        };
        let b = if let Some(control) = self.gallery_control(&id, kind, target, pressed) {
            b.child(control)
        } else {
            let t = if !self.liquid() || self.still() {
                target
            } else {
                self.motion
                    .borrow_mut()
                    .slider(&id, target, pressed, self.now)
            };
            let lift = self.lift(&id, Control::Thumb, pressed);
            let (w, h) = self.thumb_size(false, pressed, lift.expansion);
            b.child(self.slider_track(t, if muted { self.sub } else { self.jade }))
                .child(
                    self.handle(false, pressed, lift)
                        .left(relative(t))
                        .ml(ui(14. - 28. * t - w * 0.5))
                        .w(ui(w))
                        .h(ui(h)),
                )
        };
        self.gestures
            .bind(b, &id, &id, Some(f(0)), Kind::Range(Rc::new(f)))
            .rounded_full()
            .when(!self.liquid(), |b| b.hover(|s| s.bg(rgba(0x0ac5940a))))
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

    #[allow(clippy::too_many_arguments)]
    pub fn speed_slider(
        &self,
        id: impl Into<SharedString>,
        value: u32,
        min: u32,
        max: u32,
        marker: Option<u32>,
        enabled: bool,
        snap: impl Fn(u32) -> u32 + 'static,
        f: impl Fn(u32) -> Action + Copy + 'static,
    ) -> Button {
        let id: SharedString = id.into();
        let hi = max.max(min);
        let span = (hi - min).max(1) as f32;
        let current = value.clamp(min, hi);
        let hold = if enabled {
            self.gestures.active(&id)
        } else {
            None
        };
        let shown = hold
            .as_ref()
            .and_then(|(_, v)| *v)
            .unwrap_or(current)
            .clamp(min, hi);
        let target = (shown - min) as f32 / span;
        let pressed = hold.is_some();
        let muted = !enabled;
        let b = row()
            .id(id.clone())
            .h(ui(28.))
            .min_w(ui(46.))
            .relative()
            .flex_1();
        let kind = if muted {
            ControlKind::MutedSlider
        } else {
            ControlKind::Slider
        };
        // Both centers follow the pointer's 14pt inset, even on skins where
        // the painted track extends farther toward the ends.
        let offset = |t: f32, width: f32| ui(14. - 28. * t - width * 0.5);
        let tick = marker.map(|m| {
            let mt = (m.clamp(min, hi) - min) as f32 / span;
            div()
                .absolute()
                .top(ui(7.))
                .left(relative(mt))
                .ml(offset(mt, 5.))
                .w(ui(5.))
                .h(ui(14.))
                .rounded_full()
                .bg(self.jade)
                .border_1()
                .border_color(self.face.opacity(0.92))
                .shadow(vec![shade(
                    0.5,
                    2.,
                    if self.m.dark { 0x00000066 } else { 0x10182028 },
                )])
        });
        let b = if let Some(control) = self.gallery_control(&id, kind, target, pressed) {
            b.child(control)
                .children(tick.filter(|_| marker != Some(shown)))
        } else {
            let t = if !self.liquid() || self.still() {
                target
            } else {
                self.motion
                    .borrow_mut()
                    .slider(&id, target, pressed, self.now)
            };
            let lift = self.lift(&id, Control::Thumb, pressed);
            let (w, h) = self.thumb_size(false, pressed, lift.expansion);
            b.child(self.slider_track(t, if muted { self.sub } else { self.jade }))
                .children(tick)
                .child(
                    self.handle(false, pressed, lift)
                        .left(relative(t))
                        .ml(offset(t, w))
                        .w(ui(w))
                        .h(ui(h)),
                )
        };
        if !enabled {
            return b.opacity(0.42).rounded_full();
        }
        let snap = Rc::new(snap);
        let action = Rc::new(f);
        self.gestures
            .bind(
                b,
                &id,
                &id,
                // Gesture capture compares actions across renders. Changing the
                // live value must leave the target identity stable during drag.
                Some(f(min)),
                Kind::BoundedRange {
                    min,
                    max: hi,
                    snap: Some(snap),
                    action,
                },
            )
            .rounded_full()
            .when(!self.liquid(), |b| b.hover(|s| s.bg(rgba(0x0ac5940a))))
            .on_key_down(move |e, _, cx| {
                let delta = if e.keystroke.modifiers.shift { 5 } else { 1 };
                let next = match e.keystroke.key.as_str() {
                    "left" | "down" => current.saturating_sub(delta).max(min),
                    "right" | "up" => current.saturating_add(delta).min(hi),
                    "home" => min,
                    "end" => hi,
                    _ => return,
                };
                dispatch(f(next));
                cx.stop_propagation();
            })
    }
}

fn lens_size(toggle: bool, expansion: f32) -> (f32, f32) {
    if toggle {
        (
            (37. + 21. * expansion) * 46. / 63.,
            (24. + (38.333 - 24.) * expansion) * 46. / 63.,
        )
    } else {
        (28. + 16. * expansion, 18. + 10. * expansion)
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
        let press = self.lift(&id, Control::Button, pressed).expansion;
        let mut active = String::new();
        let mut inactive = String::new();
        let muted = self.m.cut(endpoint + 2);
        for i in 0..=70 {
            let a = i * 4 - 140;
            let (len, weight) = if i % 5 == 0 { (11, 2.2) } else { (6, 1.4) };
            let lit = !muted && i * 10 <= v as i32 * 7;
            let ticks = if lit { &mut active } else { &mut inactive };
            let alpha = if lit {
                1.
            } else if muted {
                0.14
            } else {
                0.22
            };
            ticks.push_str(&format!(
                r#"<path transform="rotate({a} 87 87)" d="M87 3v{len}" opacity="{alpha}" stroke-width="{weight}"/>"#
            ));
        }
        let a = -140. + 2.8 * v as f32;
        let needle_alpha = if muted { 0.28 } else { 1.0 };
        active.push_str(&format!(r#"<path transform="rotate({a} 87 87)" opacity="{needle_alpha}" stroke-width="3" d="M87 29v8"/>"#));
        let scale = |ticks: &str, tint: Rgba| {
            let path = format!(
                r#"<svg xmlns="http://www.w3.org/2000/svg" width="174" height="174" viewBox="0 0 174 174" stroke="white" stroke-linecap="round">{ticks}</svg>"#
            );
            svg()
                .data(path.as_bytes())
                .text_color(tint)
                .absolute()
                .size_full()
        };
        let dial = row()
            .id("gain-dial")
            .size(ui(174.))
            .relative()
            .justify_center()
            .rounded_full()
            .child(
                col()
                    .size(ui(128. - 2.6 * press))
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
            .when(!inactive.is_empty(), |d| {
                d.child(scale(&inactive, self.ink))
            })
            .child(scale(&active, if muted { self.sub } else { self.jade }));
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
    fn gallery_controls_follow_the_active_material() {
        use super::{Comfort, Kit, Model, rgb};
        for (dark, glass_off, soft_off, panel_on) in [
            (false, 0xc5c5c7, 0xd3d7dc, 0x11865f),
            (true, 0x616469, 0x454950, 0x22ac7c),
        ] {
            for soft in [false, true] {
                let mut kit = Kit::new(Model {
                    dark,
                    soft,
                    depth: 60,
                    ..Model::default()
                });
                kit.comfort = Comfort::default();
                assert_eq!(
                    kit.switch_well(0.),
                    rgb(if soft { soft_off } else { glass_off })
                );
                assert_eq!(kit.switch_well(1.), kit.jade);
                assert_eq!(kit.shadow(false).is_empty(), !soft);
                if soft {
                    assert_eq!(kit.thumb_size(false, false, 0.), (16., 16.));
                    assert_eq!(kit.thumb_size(true, false, 0.), (18., 18.));
                    kit.use_panel_palette();
                    assert_eq!(kit.switch_well(0.), rgb(0x85888c));
                    assert_eq!(kit.switch_well(1.), rgb(panel_on));
                    assert_eq!(kit.thumb_size(true, false, 0.), (17., 17.));
                } else if cfg!(windows) {
                    assert_eq!(kit.thumb_size(false, false, 0.), (18., 18.));
                    assert_eq!(kit.thumb_size(false, true, 1.), (28., 28.));
                }
                kit.comfort.contrast = true;
                assert!(kit.shadow(false).is_empty());
                kit.comfort.contrast = false;
                kit.m.depth = 0;
                assert!(kit.shadow(true).is_empty());
            }
        }
    }

    #[test]
    fn thumb_sizes_follow_the_scaled_gallery_controls() {
        use super::lens_size;
        assert_eq!(lens_size(false, 0.), (28., 18.));
        assert_eq!(lens_size(false, 1.), (44., 28.));
        let (w, h) = lens_size(true, 0.);
        assert_eq!((w.round(), h.round()), (27., 18.));
        let (w, h) = lens_size(true, 1.);
        assert_eq!((w.round(), h.round()), (42., 28.));
    }

    #[test]
    fn arc() {
        use super::dial_value;
        assert_eq!(dial_value(0., 0.), None);
        assert_eq!(dial_value(0., -70.), Some(50));
        assert_eq!(dial_value(-30., 70.), Some(0));
        assert_eq!(dial_value(30., 70.), Some(100));
    }
}
