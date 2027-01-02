mod gain;
mod quick;
use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
use crate::layout::ui;
const PREVIEW_OUTPUTS: &[(&str, &str)] = &[
    ("墨客儿的 AirPods Pro", "earbuds"),
    ("桌面音响", "speaker"),
    ("Redmi 27U", "monitor"),
    ("本机扬声器", "laptop"),
    ("录音室耳机", "ear"),
];
pub const CORNER_RADIUS: f32 = 31.;

struct PanelTip(SharedString, Hsla);
impl Render for PanelTip {
    fn render(&mut self, _: &mut gpui::Window, _: &mut Context<Self>) -> impl IntoElement {
        txt(self.0.clone(), 13.)
            .px(ui(10.))
            .py(ui(6.))
            .rounded(ui(9.))
            .bg(self.1)
            .text_color(rgb(0xffffff))
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum V27Shape {
    Vertical,
    Wide,
    Book,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct V27Route {
    pub id: String,
    pub host: String,
    pub label: String,
    pub active: bool,
    pub action: Option<Action>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum V27Routes {
    Hidden,
    Switch(Vec<V27Route>),
    Unavailable,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum V27Power {
    Redetect(Action),
    Wake(Option<Action>),
    Off(Action),
    Protected(Action),
    RemoteOnly,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum V27LightTarget {
    Live(u32),
    Preview(usize),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum V27Brightness {
    Hidden,
    Available {
        slider_id: String,
        value: u32,
        target: V27LightTarget,
    },
    Unavailable,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct V27Card {
    pub id: String,
    pub name: String,
    pub shape: V27Shape,
    pub builtin_host: Option<String>,
    pub subtitle: String,
    pub asleep: bool,
    pub power: Option<V27Power>,
    pub routes: V27Routes,
    pub brightness: V27Brightness,
}

/// One physical screen in the tray. Dimensions are the oriented physical
/// measurements, falling back to pixels only for the miniature's aspect.
pub(crate) struct QuickPanel {
    pub card: V27Card,
    pub size: Option<(f32, f32)>,
    pub select: Option<Action>,
    pub number: usize,
    pub pending: bool,
}

pub(crate) fn v27_body_hint(
    routes: &V27Routes,
    brightness: &V27Brightness,
) -> Option<&'static str> {
    match (routes, brightness) {
        (V27Routes::Unavailable, V27Brightness::Unavailable) => {
            Some("无可切换信号源 · 亮度暂不可用")
        }
        (V27Routes::Unavailable, _) => Some("无可切换信号源"),
        (_, V27Brightness::Unavailable) => Some("亮度暂不可用"),
        _ => None,
    }
}

pub(crate) fn preview_v27_cards(m: &Model) -> Vec<V27Card> {
    let awake_count = m.quick_cards.iter().filter(|c| !c.off).count();
    m.quick_cards
        .iter()
        .enumerate()
        .map(|(idx, c)| {
            let shape = if c.builtin {
                V27Shape::Book
            } else if c.portrait {
                V27Shape::Vertical
            } else {
                V27Shape::Wide
            };
            let builtin_host = if c.builtin && !c.host_badge.is_empty() {
                Some(c.host_badge.to_owned())
            } else {
                None
            };
            let subtitle = if c.off {
                if let Some((host, port)) = c.ports.get(c.active).copied().flatten() {
                    format!("已软关闭 · {host} · {port}")
                } else {
                    "已软关闭".to_owned()
                }
            } else {
                c.spec.to_owned()
            };
            let power = m.enabled(2).then(|| {
                if c.off {
                    V27Power::Wake(Some(QuickPower(idx)))
                } else if awake_count <= 1 {
                    V27Power::Protected(QuickPower(idx))
                } else {
                    V27Power::Off(QuickPower(idx))
                }
            });
            let routes = if c.builtin {
                V27Routes::Hidden
            } else {
                let items: Vec<V27Route> = c
                    .ports
                    .iter()
                    .enumerate()
                    .filter_map(|(j, entry)| {
                        entry.map(|(host, label)| V27Route {
                            id: format!("route-prev-{idx}-{j}"),
                            host: host.to_owned(),
                            label: label.to_owned(),
                            active: c.active == j,
                            action: (c.active != j).then_some(QuickRoute(idx, j)),
                        })
                    })
                    .collect();
                if items.len() > 1 {
                    V27Routes::Switch(items)
                } else if items.is_empty() {
                    V27Routes::Unavailable
                } else {
                    V27Routes::Hidden
                }
            };
            let brightness = if m.enabled(0) {
                V27Brightness::Available {
                    slider_id: format!("lum-prev-{idx}"),
                    value: c.light,
                    target: V27LightTarget::Preview(idx),
                }
            } else {
                V27Brightness::Hidden
            };
            V27Card {
                id: format!("prev-{idx}"),
                name: c.name.to_owned(),
                shape,
                builtin_host,
                subtitle,
                asleep: c.off,
                power,
                routes,
                brightness,
            }
        })
        .collect()
}

impl Kit {
    pub(crate) fn panel_tip(&self, button: Button, label: impl Into<SharedString>) -> Button {
        let label = label.into();
        let surface = self.surface(Finish::Badge);
        button.tooltip(move |_, cx| cx.new(|_| PanelTip(label.clone(), surface)).into())
    }
    pub fn monitor(&self, s: Screen, w: f32) -> Div {
        let i = if w == 122. {
            6
        } else {
            self.m.screens.iter().position(|x| x.id == s.id).unwrap()
        };
        col()
            .items_center()
            .child(
                div()
                    .w(ui(w))
                    .h(ui(w * 0.5625))
                    .p(ui(if i == 6 { 3.66 } else { 4. }))
                    .bg(rgb(0x1c1d21))
                    .rounded(ui(7.))
                    .shadow_md()
                    .when(!s.off, |d| d.child(art(i).size_full().rounded(ui(3.)))),
            )
            .when(!s.internal() && i != 6, |d| {
                d.child(art(9).w(ui(w * 0.24)).h(ui(w * 0.15)))
            })
            .when(!s.internal() && i == 6, |d| {
                d.child(div().w(ui(w * 0.16)).h(ui(w * 0.112)).bg(linear_gradient(
                    180.,
                    linear_color_stop(rgb(0x76787e), 0.),
                    linear_color_stop(rgb(0xc9cbcd), 1.),
                )))
            })
            .child(
                div()
                    .w(ui(w * if s.internal() {
                        1.1
                    } else if i == 6 {
                        0.42
                    } else {
                        0.34
                    }))
                    .h(ui(3.))
                    .rounded_full()
                    .shadow_sm()
                    .bg(linear_gradient(
                        180.,
                        linear_color_stop(rgb(0xe2e5e7), 0.),
                        linear_color_stop(rgb(0x888c91), 1.),
                    )),
            )
    }
    #[allow(dead_code)]
    pub fn light(&self) -> Div {
        let s = self.m.current();
        if s.off {
            return col().child(txt("已关闭 · 唤醒后可调整亮度", 13.).text_color(self.sub));
        }
        col()
            .gap(ui(5.))
            .child(
                row()
                    .child(self.icon("sun", 19.))
                    .child(bold("亮度", 14.))
                    .child(div().flex_1())
                    .child(bold(format!("{}%", s.light), 15.)),
            )
            .child(self.slider("brightness", s.light, Light))
    }
    #[allow(dead_code)]
    pub fn display_mark(&self, internal: bool, off: bool) -> Svg {
        let base = if internal {
            "M1.5 34h45"
        } else {
            "M24 31v6m-8 0h16"
        };
        svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="48" height="40" viewBox="0 0 48 40" fill="none" stroke="white" stroke-width="2.6" stroke-linecap="round"><rect x="3" y="3" width="42" height="27" rx="5"/><path d="{base}"/></svg>"#).as_bytes()).w(ui(39.)).h(ui(32.)).text_color(self.ink.opacity(if off {0.38} else {1.}))
    }
    pub(crate) fn v27_soft_off_modal(
        &self,
        name: &str,
        confirm_action: Action,
        cancel_action: Action,
    ) -> Div {
        row()
            .absolute()
            .inset_0()
            .size_full()
            .bg(rgba(0x10111828))
            .justify_center()
            .occlude()
            .on_mouse_down(MouseButton::Left, move |_, _, _| dispatch(cancel_action))
            .child(
                col()
                    .bg(self.surface(Finish::Popover))
                    .border_1()
                    .border_color(self.line)
                    .rounded(ui(24.))
                    .p(ui(18.))
                    .gap(ui(12.))
                    .w(ui(336.))
                    .shadow(if self.m.soft {
                        self.floating()
                    } else {
                        vec![shade(24., 64., 0x10122130)]
                    })
                    .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                    .child(
                        row()
                            .justify_between()
                            .gap(ui(8.))
                            .child(
                                bold(format!("软关闭 {name}？"), 16.)
                                    .flex_1()
                                    .min_w_0()
                                    .truncate(),
                            )
                            .child(
                                self.btn("cancel-live", cancel_action, "x", "", false)
                                    .size(ui(32.))
                                    .p_0(),
                            ),
                    )
                    .child(txt("可在此处唤醒这块屏幕。", 13.).text_color(self.sub))
                    .child(
                        row()
                            .gap(ui(8.))
                            .child(
                                self.btn("confirm-live", confirm_action, "power", "确认关闭", true)
                                    .flex_1(),
                            )
                            .child(
                                self.btn("cancel-live-btn", cancel_action, "", "取消", false)
                                    .flex_1(),
                            ),
                    ),
            )
    }

    pub fn preview_confirm(&self) -> Option<Div> {
        let idx = self.m.quick_confirm?;
        let card = self.m.quick_cards.get(idx)?;
        Some(self.v27_soft_off_modal(card.name, QuickConfirmOff, QuickCancelOff))
    }

    pub(crate) fn audio_gain(
        &self,
        i: usize,
        name: &str,
        hint: &str,
        ic: &str,
        wide: bool,
    ) -> AnyElement {
        let m = self.m;
        if i < 2
            && live::with(|s| {
                s.snapshot
                    .audio
                    .as_ref()
                    .is_some_and(|a| a.hosts[i].is_none())
            })
            .unwrap_or(false)
        {
            return row()
                .id(("offline-host", i))
                .flex_1()
                .h_full()
                .justify_center()
                .gap(ui(6.))
                .child(self.logo(i, 22.))
                .child(txt("离线", 11.).text_color(self.sub))
                .into_any_element();
        }
        let pad = |button| {
            gain::GainPad {
                button,
                index: i,
                mic: m.mic,
            }
            .into_any_element()
        };
        let value = m.raw(i);
        let muted = i >= 2 && m.cut(i);
        let bg = div()
            .absolute()
            .left_0()
            .top_0()
            .h_full()
            .w(relative(value as f32 / 100.))
            .rounded(ui(12.))
            .bg(if muted {
                self.sub.opacity(0.08)
            } else {
                self.jade.opacity(0.15)
            });
        let instruction = match (i, m.mic, m.dial) {
            (0..=1, _, true) => "点按切换路由，左右拖动调节音量",
            (0..=1, _, false) => "左右拖动调节主机音量",
            (_, 0, _) => "点按选中输出设备，左右拖动调节音量",
            _ => "点按切换静音，左右拖动调节增益",
        };
        let dial_host = i < 2 && m.dial;
        let routed = dial_host
            && m.routes[m.mic][m.endpoint] & (1 << i) != 0
            && !m.cut(m.endpoint + 2)
            && m.raw(m.endpoint + 2) > 0
            && (m.mic == 1 || value > 0);
        let mut button = row()
            .id(("volume", i))
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .rounded(ui(12.))
            .relative()
            .overflow_hidden()
            .focus_visible(|d| d.border_1().border_color(self.accent))
            .map(|button| {
                if self.liquid() {
                    let base = self.surface(if routed {
                        Finish::Highlight
                    } else {
                        Finish::Track
                    });
                    let id = format!("gain-{}-{i}", m.mic);
                    self.button_plate(&id, button, base, 12., false)
                        .hover(|d| d.opacity(0.94))
                } else {
                    button.bg(self.surface(Finish::Track)).when_else(
                        m.soft,
                        |button| self.pressable(button, true),
                        |button| {
                            button
                                .hover(|d| d.opacity(0.91))
                                .active(|d| d.opacity(0.81))
                        },
                    )
                }
            })
            .child(bg)
            .map(|button| {
                if wide && i < 2 {
                    self.panel_tip(button, format!("{hint} · {instruction}"))
                } else if i >= 2 {
                    self.panel_tip(button, format!("{name} · {instruction}"))
                } else {
                    self.panel_tip(button, instruction)
                }
            })
            .on_scroll(move |e, _, cx| {
                dispatch(AdjustGain(
                    i,
                    if e.delta.pixel_delta(px(10.)).y > px(0.) {
                        2
                    } else {
                        -2
                    },
                ));
                cx.stop_propagation()
            })
            .on_key_down(move |e, _, cx| {
                match e.keystroke.key.as_str() {
                    "left" | "down" => dispatch(AdjustGain(i, -1)),
                    "right" | "up" => dispatch(AdjustGain(i, 1)),
                    "space" | "enter" if i < 2 && m.dial => dispatch(Route(m.endpoint, i)),
                    "space" | "enter" if i >= 2 && m.mic == 0 => dispatch(Endpoint(i - 2)),
                    "space" | "enter" if i >= 2 && m.mic == 1 => dispatch(ToggleGain(i)),
                    _ => return,
                }
                cx.stop_propagation()
            });
        let label = if muted {
            "静音".to_owned()
        } else {
            format!("{value}%")
        };
        if dial_host {
            let on = routed;
            let connected = m.routes[m.mic][m.endpoint] & (1 << i) != 0;
            let t = self.selection(&format!("dial-host-{i}"), on);
            let indicator = motion::mix(self.sub, self.jade, t);
            return pad(button
                .flex_1()
                .h_full()
                .px(ui(10.))
                .gap(ui(8.))
                .text_color(self.ink)
                .when(!self.liquid(), |b| {
                    b.bg(self.surface(if on { Finish::Highlight } else { Finish::Track }))
                })
                .when(on, |d| d.child(self.signal(indicator)))
                .when(!on, |d| {
                    d.child(self.icon(if wide && !connected { "plus" } else { "silent" }, 18.))
                })
                .when_else(
                    wide,
                    |d| {
                        d.child(self.icon(ic, 18.))
                            .child(bold(name.to_owned(), 13.).min_w_0().truncate())
                    },
                    |d| d.child(self.logo(i, 24.)),
                )
                .child(div().flex_1())
                .child(bold(format!("{value}%"), 15.)));
        }
        if i < 2 {
            button = button
                .flex_1()
                .flex_col()
                .h_full()
                .gap_0()
                .justify_center()
                .child(self.logo(i, 24.))
                .child(bold(label, 15.))
        } else {
            let title = bold(name.to_owned(), 12.);
            let caption = title.truncate();
            button = button
                .h_full()
                .w(ui(if wide { 185. } else { 144. }))
                .px(ui(8.))
                .child(self.icon(if muted { "silent" } else { ic }, 18.))
                .child(
                    col()
                        .flex_1()
                        .min_w_0()
                        .overflow_hidden()
                        .child(caption)
                        .child(
                            row()
                                .w_full()
                                .min_w_0()
                                .gap(ui(4.))
                                .child(txt(label, 12.).text_color(self.sub).flex_none())
                                .when(!hint.is_empty(), |r| {
                                    r.child(
                                        txt(format!("· {hint}"), 11.)
                                            .text_color(self.sub)
                                            .flex_1()
                                            .min_w_0()
                                            .truncate(),
                                    )
                                }),
                        ),
                )
        }
        pad(button)
    }
}

#[cfg(test)]
mod tests {
    use super::{
        V27Brightness, V27LightTarget, V27Power, V27Routes, V27Shape, preview_v27_cards,
        v27_body_hint,
    };
    use crate::model::{Action::*, Model};
    use std::collections::HashSet;

    #[test]
    fn preview_v27_cards_match_v27_prototype_and_unique_slider_ids() {
        let m = Model::default();
        let cards = preview_v27_cards(&m);
        assert_eq!(cards.len(), 3);

        // Card 1: Mi Monitor (1) portrait
        assert_eq!(cards[0].name, "Mi Monitor (1)");
        assert_eq!(cards[0].shape, V27Shape::Vertical);
        assert_eq!(cards[0].subtitle, "2880 × 5120 · 120 Hz");
        assert_eq!(cards[0].builtin_host, None);
        assert!(!cards[0].asleep);
        assert_eq!(cards[0].power, Some(V27Power::Off(QuickPower(0))));
        match &cards[0].routes {
            V27Routes::Switch(routes) => {
                assert_eq!(routes.len(), 2);
                assert_eq!(
                    (
                        routes[0].host.as_str(),
                        routes[0].label.as_str(),
                        routes[0].active
                    ),
                    ("Mac", "USB-C", true)
                );
                assert_eq!(
                    (
                        routes[1].host.as_str(),
                        routes[1].label.as_str(),
                        routes[1].active
                    ),
                    ("Windows", "DP 1", false)
                );
                assert_eq!(routes[1].action, Some(QuickRoute(0, 1)));
            }
            other => panic!("expected switch routes, got {other:?}"),
        }
        assert_eq!(
            cards[0].brightness,
            V27Brightness::Available {
                slider_id: "lum-prev-0".to_owned(),
                value: 72,
                target: V27LightTarget::Preview(0),
            }
        );

        // Card 2: Mi Monitor (2) landscape
        assert_eq!(cards[1].name, "Mi Monitor (2)");
        assert_eq!(cards[1].shape, V27Shape::Wide);
        assert_eq!(cards[1].subtitle, "3840 × 2160 · 144 Hz");
        match &cards[1].routes {
            V27Routes::Switch(routes) => {
                assert_eq!(routes.len(), 2);
                assert_eq!(
                    (
                        routes[0].host.as_str(),
                        routes[0].label.as_str(),
                        routes[0].active
                    ),
                    ("Mac", "HDMI 1", false)
                );
                assert_eq!(
                    (
                        routes[1].host.as_str(),
                        routes[1].label.as_str(),
                        routes[1].active
                    ),
                    ("Windows", "DP 1", true)
                );
            }
            other => panic!("expected switch routes, got {other:?}"),
        }

        // Card 3: Builtin laptop with trailing Mac badge and hidden routes
        assert_eq!(cards[2].name, "内置显示器");
        assert_eq!(cards[2].shape, V27Shape::Book);
        assert_eq!(cards[2].builtin_host.as_deref(), Some("Mac"));
        assert_eq!(cards[2].subtitle, "3024 × 1964 · 120 Hz");
        assert_eq!(cards[2].routes, V27Routes::Hidden);

        // Unique lum-* slider IDs across all 3 cards
        let slider_ids: HashSet<&str> = cards
            .iter()
            .filter_map(|c| match &c.brightness {
                V27Brightness::Available { slider_id, .. } => Some(slider_id.as_str()),
                _ => None,
            })
            .collect();
        assert_eq!(slider_ids.len(), 3);
        assert!(slider_ids.iter().all(|id| id.starts_with("lum-")));
    }

    #[test]
    fn preview_v27_actions_switch_dim_confirm_soft_off_and_wake() {
        let mut m = Model::default();
        m.apply(QuickRoute(0, 1));
        assert_eq!(m.quick_cards[0].active, 1);
        m.apply(QuickLight(0, 88));
        assert_eq!(m.quick_cards[0].light, 88);

        // Soft-off requires confirmation
        m.apply(QuickPower(0));
        assert_eq!(m.quick_confirm, Some(0));
        assert!(!m.quick_cards[0].off);
        m.apply(QuickCancelOff);
        assert_eq!(m.quick_confirm, None);
        assert!(!m.quick_cards[0].off);

        m.apply(QuickPower(0));
        m.apply(QuickConfirmOff);
        assert_eq!(m.quick_confirm, None);
        assert!(m.quick_cards[0].off);
        let cards = preview_v27_cards(&m);
        assert!(cards[0].asleep);
        assert_eq!(cards[0].subtitle, "已软关闭 · Windows · DP 1");
        assert_eq!(cards[0].power, Some(V27Power::Wake(Some(QuickPower(0)))));

        // 1-click wake bypasses confirmation
        m.apply(QuickPower(0));
        assert!(!m.quick_cards[0].off);
        assert_eq!(m.quick_confirm, None);

        // Protect last remaining awake screen
        m.apply(QuickPower(0));
        m.apply(QuickConfirmOff);
        m.apply(QuickPower(1));
        m.apply(QuickConfirmOff);
        let cards = preview_v27_cards(&m);
        assert_eq!(cards[2].power, Some(V27Power::Protected(QuickPower(2))));
        m.apply(QuickPower(2));
        assert!(!m.quick_cards[2].off);
        assert_eq!(m.toast, "请保留至少一块开启的屏幕");
    }

    #[test]
    fn v27_body_hint_combines_unavailable_ports_and_brightness() {
        assert_eq!(
            v27_body_hint(&V27Routes::Unavailable, &V27Brightness::Unavailable),
            Some("无可切换信号源 · 亮度暂不可用")
        );
        assert_eq!(
            v27_body_hint(&V27Routes::Unavailable, &V27Brightness::Hidden),
            Some("无可切换信号源")
        );
        assert_eq!(
            v27_body_hint(&V27Routes::Hidden, &V27Brightness::Unavailable),
            Some("亮度暂不可用")
        );
        assert_eq!(
            v27_body_hint(&V27Routes::Hidden, &V27Brightness::Hidden),
            None
        );
    }
}
