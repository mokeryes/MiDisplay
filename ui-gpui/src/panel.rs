mod gain;
mod quick;
use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
use crate::layout::ui;
const PREVIEW_OUTPUTS: &[&str] = &[
    "墨客儿的 AirPods Pro",
    "桌面音响",
    "Redmi 27U",
    "本机扬声器",
    "录音室耳机",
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
                    self.keycap(title, Copy(i))
                        .rounded_full()
                        .size(ui(26.))
                        .child(self.icon("right", 16.)),
                );
            } else if i == 1 {
                r = r.child(
                    self.keycap(title, Modal(11))
                        .rounded_full()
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
        if live::enabled() {
            return self
                .card()
                .p(ui(16.))
                .child(txt("尚未收到协同设备信息", 13.).text_color(self.sub));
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
            .bg(self.jade.opacity(if muted { 0.03 } else { 0.18 }));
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
            let fg = motion::mix(self.ink, self.accent, t);
            return pad(button
                .flex_1()
                .h_full()
                .px(ui(10.))
                .gap(ui(8.))
                .text_color(fg)
                .when(!self.liquid(), |b| {
                    b.bg(self.surface(if on { Finish::Highlight } else { Finish::Track }))
                })
                .when(on, |d| d.child(self.signal(fg)))
                .when(!on, |d| {
                    d.child(
                        self.icon(if wide && !connected { "plus" } else { "silent" }, 18.)
                            .text_color(fg),
                    )
                })
                .when_else(
                    wide,
                    |d| {
                        d.child(self.icon(ic, 18.).text_color(fg))
                            .child(bold(name.to_owned(), 13.).min_w_0().truncate())
                    },
                    |d| d.child(self.logo(i, 24.).text_color(fg)),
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
    pub fn audio_sized(&self, wide: bool) -> Div {
        let m = self.m;
        let mic = m.mic;
        let ep = m.endpoint;
        let mix = live::audio::mixer();
        if live::enabled() && mix.is_none() {
            return self
                .card()
                .p(ui(16.))
                .child(txt("尚未收到音频设备信息", 13.).text_color(self.sub));
        }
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
            PREVIEW_OUTPUTS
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
            let fg = motion::mix(self.sub, self.accent, t);
            let base = self.surface(if on {
                Finish::Highlight
            } else {
                Finish::Control
            });
            let route = act_plain(&id, Route(i, h))
                .flex_1()
                .rounded(ui(13.))
                .h_full();
            let button = if self.liquid() {
                self.button_plate(&id, route, base, 13., !on)
            } else {
                route.bg(base).when_else(
                    m.soft,
                    |b| self.pressable(b, on),
                    |b| {
                        b.hover(|d| d.bg(base).opacity(0.87))
                            .active(|d| d.bg(self.surface(Finish::Pressed)))
                    },
                )
            };
            button
                .text_color(fg)
                .relative()
                .when(on, |d| {
                    d.when_else(
                        audible,
                        |d| d.child(self.signal(fg)),
                        |d| d.child(self.icon("silent", 18.).text_color(fg)),
                    )
                    .when(audible, |d| {
                        d.child(
                            div()
                                .absolute()
                                .right(ui(9.))
                                .top(ui(9.))
                                .size(ui(5.))
                                .rounded_full()
                                .bg(self.jade),
                        )
                    })
                })
                .when(!on, |d| {
                    d.child(self.icon("plus", 16.).text_color(self.sub))
                })
        };
        let height = if m.dial {
            if wide { 397. } else { 330. }
        } else {
            let row_height = if wide { 65. } else { 52. };
            68. + row_height * names.len().min(5) as f32 + if names.len() > 5 { 28. } else { 0. }
        };
        let mut body = self.card().p(ui(12.)).gap(ui(6.)).h(ui(height));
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
                        .child(
                            self.keycap("prev", First(start.saturating_sub(4)))
                                .rounded_full()
                                .child("‹"),
                        )
                        .child(txt(
                            format!(
                                "{} – {} / {}",
                                start + 1,
                                (start + 5).min(names.len()),
                                names.len()
                            ),
                            12.,
                        ))
                        .child(
                            self.keycap("more", First((start + 4).min(names.len() - 5)))
                                .rounded_full()
                                .child("›"),
                        ),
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
                    d.child(
                        self.keycap("prev", First(start.saturating_sub(1)))
                            .rounded_full()
                            .child("‹"),
                    )
                })
                .children((start..(start + 4).min(names.len())).map(|i| {
                    let title = SharedString::from(names[i].to_owned());
                    let item_hint = hint_at(i);
                    let show_hint = !item_hint.is_empty();
                    self.segment("endpoints", &format!("endpoint-{i}"), Endpoint(i), ep == i)
                        .min_w_0()
                        .flex_col()
                        .gap_0()
                        .rounded(ui(12.))
                        .map(|b| self.panel_tip(b, title))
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
                                    .bg(self.jade),
                            )
                        })
                        .child(
                            txt(names[i].to_owned(), 11.)
                                .when(show_hint, |d| d.line_height(ui(13.)))
                                .px(ui(6.))
                                .max_w_full()
                                .truncate(),
                        )
                        .when(show_hint, |d| {
                            d.child(
                                txt(item_hint.to_owned(), 11.)
                                    .line_height(ui(13.))
                                    .text_color(self.sub)
                                    .max_w_full()
                                    .px(ui(5.))
                                    .truncate(),
                            )
                        })
                }))
                .when(names.len() > 4, |d| {
                    d.child(
                        self.keycap("next", First((start + 1).min(names.len() - 4)))
                            .rounded_full()
                            .child("›"),
                    )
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
                                .border_1()
                                .border_color(self.line),
                        )
                        .child(self.knob(v, names[ep]))
                        .child(
                            self.btn("plus", Gain(v + 1), "plus", "", false)
                                .size(ui(34.))
                                .px_0()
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
                    .child(div().size(ui(6.)).rounded_full().bg(self.jade))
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
                                self.accent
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
                live = live.child(txt(sync_hint, 11.).whitespace_normal().text_color(self.sub));
            }
        }
        col().gap(ui(10.)).child(top).child(body).child(live)
    }
    pub fn go(&self, i: usize, label: &str) -> Button {
        let button = if self.liquid() {
            self.quiet_plate(label, act_plain(label, Page(i)), 0.)
                .h(ui(28.))
                .px(ui(8.))
                .gap(ui(4.))
                .rounded_full()
        } else {
            act(label, Page(i))
        };
        button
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
