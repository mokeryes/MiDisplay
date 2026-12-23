use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
use crate::layout::ui;
pub const CORNER_RADIUS: f32 = 31.;

struct PanelTip(&'static str);
impl Render for PanelTip {
    fn render(&mut self, _: &mut gpui::Window, _: &mut Context<Self>) -> impl IntoElement {
        txt(self.0, 13.)
            .px(ui(10.))
            .py(ui(6.))
            .rounded(ui(9.))
            .bg(rgb(0x28292d))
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

#[derive(Copy, Clone, Debug, PartialEq)]
pub(crate) struct MonitorArtworkMetrics {
    pub sw: f32,
    pub sh: f32,
    pub bezel: f32,
    pub outer_r: f32,
    pub inner_r: f32,
    pub neck_w: f32,
    pub neck_h: f32,
    pub base_w: f32,
    pub base_h: f32,
    pub base_r: f32,
}

pub(crate) fn monitor_artwork_metrics(
    shape: V27Shape,
    box_w: f32,
    box_h: f32,
) -> MonitorArtworkMetrics {
    let avail_w = (box_w - 2.0).max(16.0);
    let avail_h = (box_h - 2.0).max(16.0);
    let (sw, sh, neck_w, neck_h, base_w, base_h, base_r) = match shape {
        V27Shape::Book => {
            let base_h = (box_h * 0.045).clamp(3.0, 6.0);
            let max_lid_w = (box_w / 1.17).min(avail_w).max(12.0);
            let max_lid_h = (avail_h - base_h).max(10.0);
            let s = (max_lid_w / 16.0).min(max_lid_h / 10.0);
            let sw = s * 16.0;
            let sh = s * 10.0;
            let base_w = (sw * 1.17).min(box_w);
            let base_r = (base_h * 1.4).clamp(3.0, 7.0);
            (sw, sh, 0.0, 0.0, base_w, base_h, base_r)
        }
        V27Shape::Wide | V27Shape::Vertical => {
            let neck_h = (box_h * 0.11).clamp(6.0, 18.0);
            let base_h = (box_h * 0.032).clamp(2.0, 5.0);
            let max_sh = (avail_h - neck_h - base_h).max(12.0);
            let (aw, ah) = if shape == V27Shape::Wide {
                (16.0, 9.0)
            } else {
                (9.0, 16.0)
            };
            let s = (avail_w / aw).min(max_sh / ah);
            let sw = s * aw;
            let sh = s * ah;
            let diag_ref = sw.max(sh);
            let neck_w = (diag_ref * 0.17).clamp(8.5, 28.0).min(sw * 0.55);
            let base_w = (diag_ref * 0.42).clamp(21.0, 74.0).min(avail_w * 0.92);
            let base_r = (base_h * 1.2).clamp(2.0, 4.0);
            (sw, sh, neck_w, neck_h, base_w, base_h, base_r)
        }
    };
    let min_side = sw.min(sh);
    let bezel = (min_side * 0.055).clamp(2.0, 5.0);
    let outer_r = (min_side * 0.10).clamp(4.0, 9.0);
    let inner_r = (outer_r - bezel).max(1.5);
    MonitorArtworkMetrics {
        sw,
        sh,
        bezel,
        outer_r,
        inner_r,
        neck_w,
        neck_h,
        base_w,
        base_h,
        base_r,
    }
}

impl Kit {
    fn topology_button(&self) -> Button {
        let target = live::rebuild_target();
        let hint = if target.is_some() {
            "重建显示拓扑"
        } else {
            "重建显示拓扑 · 当前不可用"
        };
        let button = if let Some(key) = target {
            act(
                "rebuild-topology",
                Device(live::Op::Setting(key, "rebuild", 0)),
            )
        } else {
            row()
                .id("rebuild-topology")
                .justify_center()
                .cursor_default()
        };
        button
            .size(ui(40.))
            .flex_none()
            .rounded_full()
            .bg(self.face)
            .shadow_sm()
            .child(self.icon("topology", 20.))
            .when(target.is_none(), |d| d.opacity(0.45))
            .tooltip(move |_, cx| cx.new(|_| PanelTip(hint)).into())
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
    pub(crate) fn monitor_artwork(
        &self,
        shape: V27Shape,
        asleep: bool,
        box_w: f32,
        box_h: f32,
    ) -> Div {
        let m = monitor_artwork_metrics(shape, box_w, box_h);
        let panel = div()
            .size_full()
            .rounded(ui(m.inner_r))
            .overflow_hidden()
            .when_else(
                asleep,
                |d| d.bg(rgb(0x2a2b30)),
                |d| {
                    d.bg(rgb(0x16171a)).child(
                        img(live::topology::panel_film())
                            .object_fit(ObjectFit::Fill)
                            .size_full(),
                    )
                },
            );
        let screen = div()
            .w(ui(m.sw))
            .h(ui(m.sh))
            .rounded(ui(m.outer_r))
            .p(ui(m.bezel))
            .bg(rgb(0x202126))
            .when(self.m.dark, |d| d.border_1().border_color(rgb(0x3b3e46)))
            .shadow(vec![shade(3., 6., 0x11111122)])
            .child(panel);
        let stand = col().items_center().when_else(
            shape == V27Shape::Book,
            |d| {
                d.child(
                    div()
                        .w(ui(m.base_w))
                        .h(ui(m.base_h))
                        .rounded_b(ui(m.base_r))
                        .bg(linear_gradient(
                            180.,
                            linear_color_stop(rgb(0x85878e), 0.),
                            linear_color_stop(rgb(0xd1d2d6), 1.),
                        )),
                )
            },
            |d| {
                d.child(
                    div()
                        .w(ui(m.neck_w))
                        .h(ui(m.neck_h))
                        .bg(linear_gradient(
                            180.,
                            linear_color_stop(rgb(0x85878e), 0.),
                            linear_color_stop(rgb(0xd1d2d6), 1.),
                        )),
                )
                .child(
                    div()
                        .w(ui(m.base_w))
                        .h(ui(m.base_h))
                        .rounded(ui(m.base_r))
                        .bg(rgb(0x94969c)),
                )
            },
        );
        col()
            .w(ui(box_w))
            .h(ui(box_h))
            .flex_none()
            .items_center()
            .justify_center()
            .child(screen)
            .child(stand)
    }

    fn v27_mini_monitor(&self, shape: V27Shape, asleep: bool) -> Div {
        self.monitor_artwork(shape, asleep, 54., 56.)
    }

    pub(crate) fn v27_card(&self, card: &V27Card) -> Div {
        let title_row = row()
            .gap_0()
            .items_baseline()
            .min_w_0()
            .child(bold(card.name.clone(), 15.).min_w_0().truncate())
            .children(card.builtin_host.as_ref().map(|host| {
                txt(host.clone(), 11.)
                    .font_weight(FontWeight::MEDIUM)
                    .text_color(self.sub)
                    .ml(ui(7.))
                    .max_w(ui(88.))
                    .truncate()
                    .flex_none()
            }));
        let info = col()
            .flex_1()
            .min_w_0()
            .child(title_row)
            .child(
                txt(card.subtitle.clone(), 12.)
                    .text_color(self.sub)
                    .mt(ui(3.))
                    .truncate(),
            );
        let power_btn = card.power.map(|p| {
            let pid = format!("power-{}", card.id);
            match p {
                V27Power::Redetect(action) => act(&pid, action)
                    .flex_none()
                    .h(ui(34.))
                    .px(ui(13.))
                    .rounded(ui(18.))
                    .bg(self.ink)
                    .text_color(self.face)
                    .child(txt("重新检测", 13.).font_weight(FontWeight::MEDIUM)),
                V27Power::Wake(Some(action)) => act(&pid, action)
                    .flex_none()
                    .h(ui(34.))
                    .px(ui(13.))
                    .rounded(ui(18.))
                    .bg(self.ink)
                    .text_color(self.face)
                    .child(txt("唤醒", 13.).font_weight(FontWeight::MEDIUM)),
                V27Power::Wake(None) => row()
                    .id(SharedString::from(pid))
                    .flex_none()
                    .justify_center()
                    .h(ui(34.))
                    .px(ui(13.))
                    .rounded(ui(18.))
                    .bg(self.ink)
                    .text_color(self.face)
                    .opacity(0.45)
                    .cursor_default()
                    .child(txt("唤醒", 13.).font_weight(FontWeight::MEDIUM)),
                V27Power::Off(action) => act(&pid, action)
                    .flex_none()
                    .size(ui(34.))
                    .rounded_full()
                    .bg(self.pad)
                    .border_1()
                    .border_color(rgba(0))
                    .hover(|s| s.border_color(self.sub))
                    .when(self.m.soft, |d| d.shadow(self.shadow(false)))
                    .child(self.icon("power", 17.)),
                V27Power::Protected(action) => act(&pid, action)
                    .flex_none()
                    .size(ui(34.))
                    .rounded_full()
                    .bg(self.pad)
                    .border_1()
                    .border_color(rgba(0))
                    .opacity(0.42)
                    .hover(|s| s.border_color(self.sub))
                    .child(self.icon("power", 17.))
                    .tooltip(|_, cx| cx.new(|_| PanelTip("请保留至少一块开启的屏幕")).into()),
                V27Power::RemoteOnly => row()
                    .id(SharedString::from(pid))
                    .flex_none()
                    .justify_center()
                    .size(ui(34.))
                    .rounded_full()
                    .bg(self.pad)
                    .opacity(0.38)
                    .cursor_default()
                    .child(self.icon("power", 17.))
                    .tooltip(|_, cx| cx.new(|_| PanelTip("由对端电脑显示中")).into()),
            }
        });

        let mut unit = self
            .card()
            .rounded(ui(22.))
            .px(ui(17.))
            .overflow_hidden()
            .child(
                row()
                    .h(ui(76.))
                    .gap(ui(11.))
                    .items_center()
                    .child(self.v27_mini_monitor(card.shape, card.asleep))
                    .child(info)
                    .children(power_btn),
            );

        if card.asleep {
            return unit;
        }

        let has_slider = matches!(card.brightness, V27Brightness::Available { .. });
        let hint = v27_body_hint(&card.routes, &card.brightness);
        let has_routes_bar = matches!(card.routes, V27Routes::Switch(_));

        if let V27Routes::Switch(routes) = &card.routes {
            let routes_bar = row()
                .rounded(ui(16.))
                .bg(self.pad)
                .p(ui(3.))
                .gap(ui(3.))
                .when(self.m.soft, |d| d.shadow(self.shadow(true)))
                .when(!has_slider && hint.is_none(), |d| d.mb(ui(14.)))
                .children(routes.iter().map(|r| {
                    let active = r.active;
                    let btn = if let Some(action) = r.action {
                        act(&r.id, action)
                    } else {
                        row()
                            .id(SharedString::from(r.id.clone()))
                            .justify_center()
                            .cursor_default()
                    };
                    btn.flex_1()
                        .min_w_0()
                        .h(ui(32.))
                        .px(ui(6.))
                        .rounded(ui(15.))
                        .gap(ui(6.))
                        .border_1()
                        .border_color(rgba(0))
                        .when_else(
                            active,
                            |b| b.bg(self.ink).text_color(self.face),
                            |b| {
                                b.text_color(self.ink).when(r.action.is_some(), |b| {
                                    b.hover(|s| s.border_color(self.sub))
                                })
                            },
                        )
                        .when(!r.host.is_empty(), |b| {
                            b.child(
                                txt(r.host.clone(), 13.)
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .truncate(),
                            )
                        })
                        .when(!r.label.is_empty(), |b| {
                            b.child(
                                txt(r.label.clone(), if r.host.is_empty() { 13. } else { 11. })
                                    .font_weight(if r.host.is_empty() {
                                        FontWeight::SEMIBOLD
                                    } else {
                                        FontWeight::NORMAL
                                    })
                                    .text_color(if r.host.is_empty() {
                                        if active { self.face } else { self.ink }
                                    } else if active {
                                        self.face.opacity(0.82)
                                    } else {
                                        self.sub
                                    })
                                    .truncate(),
                            )
                        })
                }));
            unit = unit.child(routes_bar);
        }

        if let Some(hint_text) = hint {
            unit = unit.child(
                txt(hint_text, 12.)
                    .text_color(self.sub)
                    .when(has_routes_bar, |d| d.mt(ui(10.)))
                    .mb(ui(if has_slider { 4. } else { 14. })),
            );
        }

        if let V27Brightness::Available {
            slider_id,
            value,
            target,
        } = &card.brightness
        {
            let slider = match *target {
                V27LightTarget::Live(key) => {
                    self.slider(slider_id.clone(), *value, move |v| {
                        Device(live::Op::Light(key, v))
                    })
                }
                V27LightTarget::Preview(idx) => {
                    self.slider(slider_id.clone(), *value, move |v| QuickLight(idx, v))
                }
            };
            unit = unit.child(
                row()
                    .h(ui(48.))
                    .pb(ui(3.))
                    .gap(ui(11.))
                    .items_center()
                    .child(self.icon("sun", 19.))
                    .child(slider)
                    .child(
                        txt(format!("{value}%"), 13.)
                            .font_weight(FontWeight::MEDIUM)
                            .w(ui(38.))
                            .text_right(),
                    ),
            );
        }

        unit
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
                    .bg(self.face)
                    .border_1()
                    .border_color(self.line)
                    .rounded(ui(24.))
                    .p(ui(18.))
                    .gap(ui(12.))
                    .w(ui(336.))
                    .shadow(vec![shade(24., 64., 0x10122130)])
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

    fn screen(&self) -> Div {
        if let Some(view) = live::with(|s| self.live_panel(s)) {
            return view;
        }
        let cards = preview_v27_cards(&self.m);
        col()
            .gap(ui(9.))
            .children(cards.iter().map(|c| self.v27_card(c)))
            .when(!self.m.toast.is_empty(), |d| {
                d.child(txt(self.m.toast, 12.).text_center().text_color(self.sub))
            })
    }
    pub fn devices(&self) -> Div {
        self.track()
            .rounded(ui(16.))
            .h(ui(62.))
            .children((0..2).map(|h| {
                self.segment("peers", DEV[h], Peer(h), self.m.peer == Some(h))
                    .rounded(ui(13.))
                    .child(self.logo(h, 28.))
                    .child(
                        col()
                            .child(txt(DEV[h], 13.))
                            .child(self.icon(if h == 0 { "ethernet" } else { "wifi" }, 16.)),
                    )
            }))
    }
    pub fn history(&self, files: bool, panel: bool) -> Div {
        let data = if files {
            [
                (
                    "down",
                    "项目素材.zip",
                    if self.m.status == 2 {
                        "已暂停 · 设计主机 · 37%"
                    } else {
                        "接收中 · 设计主机 · 37%"
                    },
                ),
                ("up", "会议记录.pdf", "已发送至办公笔记本 · 2.4 MB"),
            ]
        } else {
            [
                ("text", "周五 14:00 产品评审", "设计主机 · 刚刚"),
                ("text", "https://gpui.rs/", "办公笔记本 · 5 分钟前"),
            ]
        };
        let mut heading = row().justify_between().child(bold(
            if files {
                "文件传输"
            } else {
                "剪贴板历史"
            },
            14.,
        ));
        if panel {
            heading = heading.child(self.go(
                if files { 6 } else { 5 },
                if files { "历史" } else { "全部" },
            ))
        }
        let mut body = self
            .card()
            .min_h(ui(if files { 174. } else { 164. }))
            .p(ui(16.))
            .gap(ui(6.))
            .child(heading);
        for (i, (symbol, title, sub)) in data.into_iter().enumerate() {
            if self.m.peer.is_some_and(|v| v != i) {
                continue;
            }
            let mut r = row().h(ui(48.)).child(self.icon(symbol, 17.)).child(
                col()
                    .gap(ui(3.))
                    .flex_1()
                    .child(txt(title, 13.))
                    .child(txt(sub, 11.).text_color(self.sub)),
            );
            if files && i == 0 {
                let paused = self.m.status == 2;
                r = r.child(
                    self.btn(
                        "pause",
                        Status(if paused { 1 } else { 2 }),
                        if paused { "play" } else { "pause" },
                        "",
                        false,
                    )
                    .size(ui(32.))
                    .p_0(),
                );
            }
            if !files {
                r = r.child(
                    act(title, Copy(i))
                        .size(ui(26.))
                        .child(self.icon("right", 16.)),
                );
            } else if i == 1 {
                r = r.child(
                    act(title, Modal(11))
                        .on_click(|_, _, _| {
                            dispatch(Page(6));
                            dispatch(Modal(11));
                            md_request(CENTER, 0);
                        })
                        .child(self.icon("folder", 16.)),
                );
            }
            body = body.child(r);
            if i == 0 {
                body = body.child(
                    div()
                        .h(ui(if files { 4. } else { 1. }))
                        .rounded_full()
                        .bg(self.line)
                        .when(files, |d| {
                            d.child(div().h_full().w(relative(0.37)).bg(self.ink).rounded_full())
                        }),
                )
            }
        }
        body
    }
    fn sync_page(&self) -> Div {
        if let Some(view) = live::peers(|c| self.peer_panel(c)) {
            return view;
        }
        col()
            .gap(ui(10.))
            .child(
                self.card()
                    .p(ui(16.))
                    .gap(ui(9.))
                    .child(
                        row()
                            .justify_between()
                            .child(bold("已连接设备", 14.))
                            .child(txt("2 台", 12.).text_color(self.sub)),
                    )
                    .child(self.devices()),
            )
            .child(self.history(false, true))
            .child(self.history(true, true))
    }
    fn audio_gain(&self, i: usize, name: &str, hint: &str, ic: &str, wide: bool) -> Button {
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
                .child(txt("离线", 11.).text_color(self.sub));
        }
        let value = m.raw(i);
        let muted = i >= 2 && m.cut(i);
        let bg = div()
            .absolute()
            .left_0()
            .top_0()
            .h_full()
            .w(relative(value as f32 / 100.))
            .bg(
                if m.dial && i < 2 && m.routes[m.mic][m.endpoint] & (1 << i) != 0 && !muted {
                    self.bg.opacity(0.10)
                } else {
                    self.ink.opacity(if muted { 0.02 } else { 0.08 })
                },
            );
        let mut button = row()
            .id(("volume", i))
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .rounded(ui(12.))
            .relative()
            .overflow_hidden()
            .bg(self.pad)
            .focus_visible(|d| d.border_1().border_color(self.sub))
            .child(bg)
            .on_mouse_down(MouseButton::Left, move |e, window, _| {
                dispatch(BeginGain(
                    i,
                    (f32::from(e.position.x) / layout::scale(window)) as i32,
                ))
            })
            .on_mouse_move(move |e, window, _| {
                if e.pressed_button == Some(MouseButton::Left) && m.gain_drag.is_some() {
                    dispatch(DragGain(
                        (f32::from(e.position.x) / layout::scale(window)) as i32,
                    ))
                }
            })
            .on_mouse_up(MouseButton::Left, move |e, window, _| {
                dispatch(ReleaseGain(
                    i,
                    (f32::from(e.position.x) / layout::scale(window)) as i32,
                ))
            })
            .on_mouse_up_out(MouseButton::Left, |_, _, _| dispatch(EndGain))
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
        if i < 2 && m.dial {
            let on = m.routes[m.mic][m.endpoint] & (1 << i) != 0
                && !m.cut(m.endpoint + 2)
                && m.raw(m.endpoint + 2) > 0
                && (m.mic == 1 || value > 0);
            let t = self.selection(&format!("dial-host-{i}"), on);
            let fg = motion::mix(self.ink, self.bg, t);
            return button
                .flex_1()
                .h_full()
                .px(ui(10.))
                .gap(ui(8.))
                .text_color(fg)
                .bg(motion::mix(self.pad, self.ink, t))
                .when(on, |d| d.child(self.signal(fg)))
                .when(!on, |d| d.child(self.icon("silent", 18.)))
                .child(self.logo(i, 24.).text_color(fg))
                .child(div().flex_1())
                .child(bold(format!("{value}%"), 15.));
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
            let caption = if name.chars().count() > 13 && !wide && !m.on(12) {
                title
                    .with_animation(
                        "ticker",
                        Animation::new(std::time::Duration::from_secs(6)).repeat(),
                        |d, t| d.ml(ui(-48. * (1. - (2. * t - 1.).abs()))),
                    )
                    .into_any_element()
            } else {
                title.truncate().into_any_element()
            };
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
        button
    }
    pub fn audio_sized(&self, wide: bool) -> Div {
        let m = self.m;
        let mic = m.mic;
        let ep = m.endpoint;
        let mix = live::audio::mixer();
        let real: Vec<&str> = mix
            .as_ref()
            .map(|a| a.list(mic).iter().map(|t| t.name.as_str()).collect())
            .unwrap_or_default();
        let hints: Vec<&str> = mix
            .as_ref()
            .map(|a| a.list(mic).iter().map(|t| t.hint.as_str()).collect())
            .unwrap_or_default();
        let hint_at = |i: usize| hints.get(i).copied().unwrap_or("");
        let names: &[&str] = if mix.is_some() {
            &real
        } else if mic == 0 {
            &[
                "墨客儿的 AirPods Pro",
                "桌面音响",
                "Redmi 27U",
                "本机扬声器",
                "录音室耳机",
            ]
        } else {
            &["MacBook 麦克风", "墨客儿的 AirPods Pro", "USB 麦克风"]
        };
        let symbol = |i: usize| {
            if let Some(a) = &mix {
                return a.list(mic)[i].icon.as_str();
            }
            if mic == 1 {
                "mic"
            } else {
                ["ear", "speaker", "monitor", "laptop", "ear"][i]
            }
        };
        let top = row()
            .child(
                self.track().h(ui(40.)).flex_1().children(
                    ["输出设备", "麦克风"]
                        .into_iter()
                        .enumerate()
                        .map(|(i, n)| {
                            self.segment("mic", n, Mic(i), i == mic)
                                .child(self.icon(if i == 0 { "sound" } else { "mic" }, 16.))
                                .child(bold(n, 13.))
                        }),
                ),
            )
            .child(
                self.btn(
                    "mode",
                    Dial,
                    if m.dial { "grid" } else { "dial" },
                    "",
                    false,
                )
                .bg(self.face)
                .size(ui(40.))
                .p_0(),
            );
        if names.is_empty() {
            return col().gap(ui(10.)).child(top).child(
                self.card()
                    .h(ui(330.))
                    .items_center()
                    .justify_center()
                    .child(
                        txt(
                            if mic == 0 {
                                "暂无在线输出设备"
                            } else {
                                "暂无在线麦克风"
                            },
                            14.,
                        )
                        .text_color(self.sub),
                    ),
            );
        }
        let route = |i: usize, h: usize| {
            let on = m.routes[mic][i] & (1 << h) != 0;
            let audible = !m.cut(i + 2) && m.raw(i + 2) > 0 && (mic == 1 || m.raw(h) > 0);
            if mix.as_ref().is_some_and(|a| a.hosts[h].is_none()) {
                return row()
                    .id(("offline", i * 2 + h))
                    .flex_1()
                    .h_full()
                    .justify_center()
                    .rounded(ui(13.))
                    .bg(self.pad)
                    .child(txt("离线", 12.).text_color(self.sub));
            }
            let id = format!("route{i}-{h}");
            let t = self.selection(&id, on);
            act(&id, Route(i, h))
                .flex_1()
                .rounded(ui(13.))
                .h_full()
                .bg(motion::mix(self.pad, self.ink, t))
                .text_color(if on { self.bg } else { self.sub })
                .shadow(self.shadow(on))
                .relative()
                .when(on, |d| {
                    d.when_else(
                        audible,
                        |d| d.child(self.signal(self.bg)),
                        |d| d.child(self.icon("silent", 18.).text_color(self.bg)),
                    )
                    .when(audible, |d| {
                        d.child(
                            div()
                                .absolute()
                                .right(ui(9.))
                                .top(ui(9.))
                                .size(ui(5.))
                                .rounded_full()
                                .bg(rgb(0x16a57b)),
                        )
                    })
                })
                .when(!on, |d| {
                    d.child(self.icon("plus", 16.).text_color(self.sub))
                })
        };
        let mut body = self
            .card()
            .p(ui(12.))
            .gap(ui(6.))
            .h(ui(if wide { 397. } else { 330. }));
        if !m.dial {
            body = body.child(
                row()
                    .gap(ui(6.))
                    .h(ui(44.))
                    .child(div().w(ui(if wide { 185. } else { 144. })))
                    .children((0..2).map(|h| {
                        if mic == 0 {
                            self.audio_gain(h, "", "", "", wide).into_any_element()
                        } else {
                            col()
                                .flex_1()
                                .items_center()
                                .child(self.logo(h, 24.))
                                .child(txt("接收端", 11.))
                                .into_any_element()
                        }
                    })),
            );
            let start = m.first.min(names.len().saturating_sub(5));
            if names.len() > 5 {
                body = body.child(
                    row()
                        .justify_between()
                        .child(act("prev", First(start.saturating_sub(4))).child("‹"))
                        .child(txt(
                            format!(
                                "{} – {} / {}",
                                start + 1,
                                (start + 5).min(names.len()),
                                names.len()
                            ),
                            12.,
                        ))
                        .child(act("more", First((start + 4).min(names.len() - 5))).child("›")),
                );
            }
            for (i, name) in names.iter().enumerate().skip(start).take(5) {
                body = body.child(
                    row()
                        .flex_1()
                        .min_h_0()
                        .gap(ui(6.))
                        .child(self.audio_gain(i + 2, name, hint_at(i), symbol(i), wide))
                        .child(route(i, 0))
                        .child(route(i, 1)),
                )
            }
        } else {
            let v = m.gains[mic][ep];
            let start = m.first.min(names.len().saturating_sub(4));
            let strip = self
                .track()
                .rounded(ui(14.))
                .h(ui(56.))
                .when(names.len() > 4, |d| {
                    d.child(act("prev", First(start.saturating_sub(1))).child("‹"))
                })
                .children((start..(start + 4).min(names.len())).map(|i| {
                    let item_hint = hint_at(i);
                    let show_hint = !item_hint.is_empty();
                    self.segment("endpoints", &format!("endpoint-{i}"), Endpoint(i), ep == i)
                        .min_w_0()
                        .flex_col()
                        .gap_0()
                        .rounded(ui(12.))
                        .child(self.icon(symbol(i), 16.))
                        .relative()
                        .when(m.routes[mic][i] != 0 && !m.cut(i + 2), |d| {
                            d.child(
                                div()
                                    .absolute()
                                    .right(ui(7.))
                                    .top(ui(6.))
                                    .size(ui(5.))
                                    .rounded_full()
                                    .bg(rgb(0x16a57b)),
                            )
                        })
                        .child(div().w(ui(62.)).overflow_hidden().child({
                            let title = txt(names[i].to_owned(), 11.)
                                .when(show_hint, |d| d.line_height(ui(13.)));
                            let extra = names[i]
                                .chars()
                                .map(|c| if c.is_ascii() { 6.4 } else { 11. })
                                .sum::<f32>()
                                - 60.;
                            if extra > 0. && !m.on(12) {
                                title
                                    .with_animation(
                                        "endpoint-ticker",
                                        Animation::new(std::time::Duration::from_secs(6)).repeat(),
                                        move |d, t| d.ml(ui(-extra * (1. - (2. * t - 1.).abs()))),
                                    )
                                    .into_any_element()
                            } else {
                                title.text_center().truncate().into_any_element()
                            }
                        }))
                        .when(show_hint, |d| {
                            d.child(
                                txt(item_hint.to_owned(), 11.)
                                    .line_height(ui(13.))
                                    .text_color(self.sub)
                                    .max_w(ui(62.))
                                    .truncate(),
                            )
                        })
                }))
                .when(names.len() > 4, |d| {
                    d.child(act("next", First((start + 1).min(names.len() - 4))).child("›"))
                });
            body = body
                .justify_between()
                .child(strip)
                .child(
                    row()
                        .justify_around()
                        .child(
                            self.btn("minus", Gain(v.saturating_sub(1)), "minus", "", false)
                                .size(ui(34.))
                                .px_0()
                                .bg(self.face)
                                .border_1()
                                .border_color(self.line),
                        )
                        .child(self.knob(v, names[ep]))
                        .child(
                            self.btn("plus", Gain(v + 1), "plus", "", false)
                                .size(ui(34.))
                                .px_0()
                                .bg(self.face)
                                .border_1()
                                .border_color(self.line),
                        ),
                )
                .child(
                    row()
                        .h(ui(46.))
                        .child(self.audio_gain(0, "", "", "", wide))
                        .child(self.audio_gain(1, "", "", "", wide)),
                );
        }
        let mut live = self.card().p(ui(14.)).gap(ui(5.));
        if mic == 1 {
            let active_ep = m.routes[1]
                .iter()
                .enumerate()
                .take(names.len())
                .find(|(_, b)| **b != 0)
                .map_or(ep, |(i, _)| i);
            let bits = m.routes[1][active_ep];
            let mic_muted = m.cut(active_ep + 2);
            let mic_hint = mix
                .as_ref()
                .map(|a| a.mic_hint.as_str())
                .filter(|s| !s.is_empty())
                .map(str::to_owned)
                .unwrap_or_else(|| m.mic_hint());
            let mic_level = if bits != 0 && !mic_muted {
                m.mic_level.get()
            } else {
                0.0
            };
            live = live
                .relative()
                .overflow_hidden()
                .when(bits != 0 && !mic_muted && mic_level > 0.002, |d| {
                    d.child(
                        div()
                            .absolute()
                            .top_0()
                            .bottom_0()
                            .left_0()
                            .w(relative(mic_level.clamp(0.0, 1.0)))
                            .bg(self.ink.opacity(if self.m.dark { 0.10 } else { 0.06 }))
                            .border_r_1()
                            .border_color(self.ink.opacity(if self.m.dark { 0.18 } else { 0.12 })),
                    )
                })
                .child(
                    row()
                        .relative()
                        .justify_between()
                        .child(bold("麦克风分发", 13.))
                        .child(txt(
                            if bits == 0 {
                                "未分发"
                            } else if mic_muted {
                                "已静音"
                            } else {
                                "正在分发"
                            },
                            12.,
                        )),
                )
                .child(
                    row()
                        .relative()
                        .gap(ui(4.))
                        .child(
                            row()
                                .flex_1()
                                .min_w_0()
                                .gap(ui(4.))
                                .child(txt(names[active_ep].to_owned(), 12.).min_w_0().truncate())
                                .when(!hint_at(active_ep).is_empty(), |r| {
                                    r.child(
                                        txt(format!("· {}", hint_at(active_ep)), 11.)
                                            .text_color(self.sub)
                                            .flex_none()
                                            .max_w(ui(108.))
                                            .truncate(),
                                    )
                                }),
                        )
                        .children(
                            (0..2)
                                .filter(|h| bits & (1 << h) != 0)
                                .map(|h| self.logo(h, 19.)),
                        ),
                )
                .when(!mic_hint.is_empty(), |d| {
                    d.child(
                        txt(mic_hint, 11.)
                            .relative()
                            .whitespace_normal()
                            .text_color(self.sub),
                    )
                })
        } else {
            live = live.child(row().justify_between().child(bold("实时输出", 13.)).when(
                mix.as_ref().map_or_else(
                    || {
                        m.on(11)
                            && m.routes[1].iter().any(|x| *x != 0)
                            && m.routes[0][1..4].iter().any(|x| *x != 0)
                    },
                    |a| a.processing,
                ),
                |d| {
                    d.child(
                        row()
                            .child(self.icon("wave", 14.))
                            .child(txt("回声消除 · AEC", 11.).text_color(self.sub)),
                    )
                },
            ));
            for (i, name) in names.iter().enumerate() {
                if m.routes[0][i] == 0 {
                    continue;
                }
                let item_hint = hint_at(i);
                let mut r = row()
                    .gap(ui(5.))
                    .child(div().size(ui(6.)).rounded_full().bg(rgb(0x17a479)))
                    .child(
                        row()
                            .flex_1()
                            .min_w_0()
                            .gap(ui(4.))
                            .child(txt((*name).to_owned(), 12.).min_w_0().truncate())
                            .when(!item_hint.is_empty(), |d| {
                                d.child(
                                    txt(format!("· {item_hint}"), 11.)
                                        .text_color(self.sub)
                                        .flex_none()
                                        .max_w(ui(108.))
                                        .truncate(),
                                )
                            }),
                    );
                for h in 0..2 {
                    if m.routes[0][i] & (1 << h) != 0 {
                        let offline = mix.as_ref().is_some_and(|a| a.hosts[h].is_none());
                        let muted = m.cut(i + 2);
                        r = r.child(self.logo(h, 18.)).child(
                            bold(
                                if offline {
                                    "离线".into()
                                } else if muted {
                                    "静音".into()
                                } else {
                                    format!(
                                        "{}%",
                                        mix.as_ref()
                                            .and_then(|a| a.outputs[i].effective.get(h).copied())
                                            .unwrap_or((m.raw(i + 2) * m.raw(h) + 50) / 100)
                                    )
                                },
                                12.,
                            )
                            .text_color(if offline || muted {
                                self.sub
                            } else {
                                rgb(0x129d70)
                            }),
                        )
                    }
                }
                live = live.child(r)
            }
            if m.routes[0] == [0; 30] {
                live = live.child(txt("暂无连接", 12.))
            }
            let sync_hint = mix
                .as_ref()
                .and_then(|a| a.sync.as_ref())
                .map(|s| s.hint.as_str())
                .filter(|s| !s.is_empty())
                .map(str::to_owned)
                .unwrap_or_else(|| m.sync_hint());
            if !sync_hint.is_empty() {
                live = live.child(
                    txt(sync_hint, 11.)
                        .whitespace_normal()
                        .text_color(self.sub),
                );
            }
        }
        col().gap(ui(10.)).child(top).child(body).child(live)
    }
    pub fn panel(&self) -> Div {
        let m = self.m;
        let tabs = row()
            .h(ui(48.))
            .flex_none()
            .p(ui(4.))
            .gap_0()
            .rounded_full()
            .bg(self.face)
            .shadow_sm()
            .children(
                TABS.iter()
                    .enumerate()
                    .filter(|(i, _)| *i != 2 || m.enabled(1))
                    .map(|(i, (sym, name))| {
                        self.btn(name, Tab(i), sym, name, m.tab == i)
                            .flex_1()
                            .h_full()
                    }),
            );
        let page = match m.tab {
            1 => self.sync_page(),
            2 => self.audio_sized(false),
            _ => self.screen(),
        };
        col()
            .size_full()
            .rounded(ui(CORNER_RADIUS))
            .overflow_hidden()
            .bg(self.bg)
            .text_color(self.ink)
            .p(ui(15.))
            .gap(ui(10.))
            .relative()
            .when(!m.dark && !m.soft, |d| {
                d.child(
                    art(7)
                        .absolute()
                        .inset_0()
                        .size_full()
                        .rounded(ui(CORNER_RADIUS)),
                )
            })
            .child(tabs)
            .child(
                col()
                    .id(("panel-scroll", m.tab))
                    .flex_1()
                    .min_h_0()
                    .overflow_y_scroll()
                    .child(page.flex_none()),
            )
            .child(
                row()
                    .h(ui(40.))
                    .flex_none()
                    .justify_between()
                    .child(
                        row()
                            .gap(ui(8.))
                            .child(
                                self.btn("settings", Action::Window(CENTER), "settings", "", false)
                                    .bg(self.face)
                                    .size(ui(40.))
                                    .p_0()
                                    .shadow_sm(),
                            )
                            .when(m.enabled(3), |d| d.child(self.topology_button())),
                    )
                    .child(
                        self.btn(
                            "exit",
                            Action::Window(QUIT),
                            "exit",
                            "退出 MiDisplay",
                            false,
                        )
                        .h_full()
                        .bg(self.face)
                        .shadow_sm(),
                    ),
            )
    }
    pub fn go(&self, i: usize, label: &str) -> Button {
        act(label, Page(i))
            .text_color(self.sub)
            .child(bold(label.to_owned(), 12.))
            .child(self.icon("right", 14.))
            .on_click(|_, _, _| dispatch(Action::Window(CENTER)))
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
                assert_eq!((routes[0].host.as_str(), routes[0].label.as_str(), routes[0].active), ("Mac", "USB-C", true));
                assert_eq!((routes[1].host.as_str(), routes[1].label.as_str(), routes[1].active), ("Windows", "DP 1", false));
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
                assert_eq!((routes[0].host.as_str(), routes[0].label.as_str(), routes[0].active), ("Mac", "HDMI 1", false));
                assert_eq!((routes[1].host.as_str(), routes[1].label.as_str(), routes[1].active), ("Windows", "DP 1", true));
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

    #[test]
    fn monitor_artwork_metrics_scale_proportionally_across_all_shapes_and_sizes() {
        for (box_w, box_h) in [(54.0, 56.0), (196.0, 157.0), (96.0, 68.0)] {
            let wide = super::monitor_artwork_metrics(V27Shape::Wide, box_w, box_h);
            assert!(wide.sw > wide.sh, "wide must be landscape at {box_w}x{box_h}");
            assert!((wide.sw / wide.sh - 16.0 / 9.0).abs() < 0.02);
            assert!(wide.neck_w >= 8.5 && wide.neck_h >= 6.0);
            assert!(wide.base_w >= 21.0 && wide.base_h >= 2.0);
            assert!(wide.sw <= box_w && wide.sh + wide.neck_h + wide.base_h <= box_h + 0.05);
            assert!(wide.bezel >= 2.0 && wide.inner_r >= 1.5);

            let vert = super::monitor_artwork_metrics(V27Shape::Vertical, box_w, box_h);
            assert!(vert.sh > vert.sw, "vertical must be portrait at {box_w}x{box_h}");
            assert!((vert.sw / vert.sh - 9.0 / 16.0).abs() < 0.02);
            assert!(vert.neck_w >= 8.5 && vert.neck_h >= 6.0);
            assert!(vert.base_w >= 21.0 && vert.base_h >= 2.0);
            assert!(vert.sw <= box_w && vert.sh + vert.neck_h + vert.base_h <= box_h + 0.05);

            let book = super::monitor_artwork_metrics(V27Shape::Book, box_w, box_h);
            assert!(book.sw > book.sh, "book must be 16:10 at {box_w}x{box_h}");
            assert!((book.sw / book.sh - 16.0 / 10.0).abs() < 0.02);
            assert_eq!(book.neck_w, 0.0);
            assert_eq!(book.neck_h, 0.0);
            assert!(book.base_w > book.sw && book.base_w <= box_w + 0.05);
            assert!(book.base_h >= 3.0 && book.sh + book.base_h <= box_h + 0.05);
        }
    }
}
