use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
use crate::layout::ui;
pub const CORNER_RADIUS: f32 = 31.;

struct TopologyTip(&'static str);
impl Render for TopologyTip {
    fn render(&mut self, _: &mut gpui::Window, _: &mut Context<Self>) -> impl IntoElement {
        txt(self.0, 13.)
            .px(ui(10.))
            .py(ui(6.))
            .rounded(ui(9.))
            .bg(rgb(0x28292d))
            .text_color(rgb(0xffffff))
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
            .tooltip(move |_, cx| cx.new(|_| TopologyTip(hint)).into())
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
    pub fn display_mark(&self, internal: bool, off: bool) -> Svg {
        let base = if internal {
            "M1.5 34h45"
        } else {
            "M24 31v6m-8 0h16"
        };
        svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="48" height="40" viewBox="0 0 48 40" fill="none" stroke="white" stroke-width="2.6" stroke-linecap="round"><rect x="3" y="3" width="42" height="27" rx="5"/><path d="{base}"/></svg>"#).as_bytes()).w(ui(39.)).h(ui(32.)).text_color(self.ink.opacity(if off {0.38} else {1.}))
    }
    fn screen(&self) -> Div {
        if let Some(view) = live::with(|s| self.live_panel(s)) {
            return view;
        }
        let m = self.m;
        let s = m.current();
        let others = m
            .screens
            .into_iter()
            .filter(|x| x.ports[m.host].is_some() && x.id != s.id);
        let top = self.track().h(ui(42.)).children((0..2).map(|h| {
            self.segment("hosts", &format!("host{h}"), Host(h), m.host == h)
                .child(
                    self.logo(h, 32.)
                        .text_color(if m.host == h { self.ink } else { self.sub }),
                )
        }));
        let thumbs = row()
            .h(ui(78.))
            .gap(ui(8.))
            .justify_center()
            .children(others.map(|x| {
                let mark = self.display_mark(x.internal(), x.off);
                act(x.name, Select(x.id))
                    .w(ui(102.))
                    .flex_col()
                    .gap(ui(1.))
                    .child(mark.mb(ui(4.)))
                    .child(bold(
                        if x.internal() {
                            "内置屏幕".to_string()
                        } else {
                            x.label()
                        },
                        12.,
                    ))
                    .child(txt(x.ports[m.host].unwrap_or_default(), 11.).text_color(self.sub))
            }));
        let body = self
            .card()
            .min_h(ui(338.))
            .p(ui(12.))
            .justify_between()
            .child(top)
            .child(thumbs)
            .child(
                col()
                    .items_center()
                    .gap(ui(2.))
                    .child(self.monitor(s, 122.))
                    .child(bold(s.label(), 15.).mt(ui(4.)))
                    .child(txt(s.spec(), 12.).text_color(self.sub)),
            )
            .child(self.ports(s.id as usize, true));
        col()
            .gap(ui(10.))
            .child(body)
            .when(m.enabled(0), |d| {
                d.child(
                    self.card()
                        .h(ui(81.))
                        .px(ui(18.))
                        .justify_center()
                        .child(self.light()),
                )
            })
            .when(m.enabled(2), |d| {
                d.child(
                    self.btn("power", Power, "power", m.power_label(), false)
                        .h(ui(42.))
                        .bg(self.face),
                )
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
        let muted = m.cut(i);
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
                if let Some((_, start, _)) = m.gain_drag
                    && (start - (f32::from(e.position.x) / layout::scale(window)) as i32).abs() < 3
                {
                    if i < 2 && m.dial {
                        dispatch(Route(m.endpoint, i))
                    } else {
                        dispatch(ToggleGain(i))
                    }
                }
                dispatch(EndGain)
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
                    "space" | "enter" => dispatch(ToggleGain(i)),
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
                && (m.mic == 1 || (!muted && value > 0));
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
            let audible =
                !m.cut(i + 2) && m.raw(i + 2) > 0 && (mic == 1 || (!m.cut(h) && m.raw(h) > 0));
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
            let bits = m.routes[1][ep];
            live = live
                .child(
                    row()
                        .justify_between()
                        .child(bold("麦克风分发", 13.))
                        .child(txt(
                            if bits == 0 {
                                "未分发"
                            } else if m.cut(ep + 2) {
                                "已静音"
                            } else {
                                "正在分发"
                            },
                            12.,
                        )),
                )
                .child(
                    row()
                        .gap(ui(4.))
                        .child(
                            row()
                                .flex_1()
                                .min_w_0()
                                .gap(ui(4.))
                                .child(txt(names[ep].to_owned(), 12.).min_w_0().truncate())
                                .when(!hint_at(ep).is_empty(), |r| {
                                    r.child(
                                        txt(format!("· {}", hint_at(ep)), 11.)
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
                        let muted = m.cut(h) || m.cut(i + 2);
                        r = r.child(self.logo(h, 18.)).child(
                            bold(
                                if muted {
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
                            .text_color(if muted {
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
