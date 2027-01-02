//! Control-center mixer. Host slots are protocol bits, not visible column indices.
mod diagram;
mod tray;
use super::*;
use crate::gesture::Kind;
use crate::live::audio::{Mixer, Track};

pub(super) fn host_label(slot: usize, host: &Track) -> &str {
    if slot == live::LOCAL || host.name.is_empty() {
        HOSTS[slot]
    } else {
        &host.name
    }
}

pub(super) fn host_icon(h: &Track) -> &'static str {
    if h.icon == "mac" { "laptop" } else { "monitor" }
}

fn volume(track: u32, host: bool, value: u32) -> Action {
    Device(live::Op::Setting(
        track,
        "audio.volume",
        value.clamp(u32::from(host), 100),
    ))
}

fn mute(t: &Track) -> Action {
    Device(live::Op::Setting(t.id, "audio.mute", 0))
}

fn symbol(t: &Track, mic: bool) -> &str {
    match (t.muted, mic) {
        (true, true) => "mic-off",
        (false, true) => "mic",
        _ => &t.icon,
    }
}

impl Kit {
    // A single-member group gives buttons the same release/cancel semantics
    // as the rest of the mixer. Do not add a second on_click handler.
    fn mixer_button(&self, id: &str, action: Action) -> Button {
        self.gestures.bind(
            row().id(SharedString::from(id.to_owned())).justify_center(),
            id,
            id,
            Some(action),
            Kind::Choice,
        )
    }

    pub(super) fn audio_settings_button(&self) -> Button {
        let id = "audio-settings";
        let open = self.m.audio_settings;
        let surface = self.surface(if open {
            Finish::Highlight
        } else {
            Finish::Control
        });
        let b = self
            .mixer_button(id, AudioSettings)
            .when_some(self.gestures.audio.as_ref(), |d, f| {
                d.track_focus(&f.settings)
            });
        let b = if self.liquid() {
            self.plate(id, b, surface)
        } else {
            self.pressable(b.bg(surface), open)
        };
        b.rounded_full()
            .px(ui(13.))
            .h(ui(34.))
            .gap(ui(7.))
            .text_color(self.ink)
            .child(icon("settings", 16.).text_color(self.ink))
            .child(bold("音频设置", 12.5))
    }

    fn mixer_toolbar(&self) -> Div {
        let mic = self.m.mic == 1;
        let dial = self.m.dial;
        let matrix = mic || self.m.audio_matrix;
        row()
            .justify_between()
            .flex_none()
            .pb(ui(12.))
            .border_b_1()
            .border_color(self.line)
            .child(
                self.track().h(ui(37.)).children(
                    [
                        ("audio-out", "sound", "输出设备", 0),
                        ("audio-mic", "mic", "麦克风", 1),
                    ]
                    .into_iter()
                    .map(|(id, sym, text, i)| {
                        self.segment("mixer-kind", id, Mic(i), (i == 1) == mic)
                            .flex_none()
                            .px(ui(16.))
                            .gap(ui(7.))
                            .child(icon(sym, 16.).text_color(if self.m.mic == i {
                                self.ink
                            } else {
                                self.sub
                            }))
                            .child(txt(text, 13.).font_weight(FontWeight::MEDIUM))
                    }),
                ),
            )
            .child(
                self.track().h(ui(37.)).children(
                    [
                        (
                            "audio-map",
                            "topology",
                            "路由视图",
                            !dial && !matrix,
                            AudioMatrix(false),
                        ),
                        (
                            "audio-grid",
                            "grid",
                            "矩阵视图",
                            !dial && matrix,
                            if mic { Dial } else { AudioMatrix(true) },
                        ),
                        ("audio-dial", "dial", "旋钮视图", dial, Dial),
                    ]
                    .into_iter()
                    .skip(usize::from(mic))
                    .map(|(id, sym, tip, active, action)| {
                        self.panel_tip(
                            self.choice("mixer-mode", id, (!active).then_some(action), active)
                                .flex_none()
                                .w(ui(41.))
                                .child(icon(sym, 16.).text_color(if active {
                                    self.ink
                                } else {
                                    self.sub
                                })),
                            tip,
                        )
                    }),
                ),
            )
    }

    pub(super) fn audio_page(&self, a: &Mixer, width: f32) -> Div {
        let mic = self.m.mic == 1;
        let page = col()
            .min_w_0()
            .gap(ui(15.))
            .pt(ui(2.))
            .child(self.mixer_toolbar())
            .children(self.audio_notice(a));
        let list = a.list(self.m.mic);
        if list.is_empty() {
            return page.child(
                self.card()
                    .h(ui(325.))
                    .gap(ui(12.))
                    .items_center()
                    .justify_center()
                    .text_color(self.sub)
                    .child(icon(if mic { "mic-off" } else { "silent" }, 30.).text_color(self.sub))
                    .child(bold(
                        if mic {
                            "暂无在线麦克风"
                        } else {
                            "暂无在线输出设备"
                        },
                        14.,
                    )),
            );
        }
        let mixer = if self.m.dial {
            self.mixer_dial(a, list)
        } else if !mic && !self.m.audio_matrix {
            self.routing_diagram(a, width)
        } else {
            self.mixer_matrix(a, list, width)
        };
        page.child(mixer).child(self.audio_monitor(a, width))
    }

    fn mixer_pager(&self, len: usize) -> Option<Div> {
        let max = self.m.max_audio_first(len);
        if max == 0 {
            return None;
        }
        let start = self.m.first.min(max);
        let step = if self.m.dial { 1 } else { 4 };
        let button = |id: &str, target, sym| {
            let b = if start == target {
                row()
                    .id(SharedString::from(id.to_owned()))
                    .justify_center()
                    .opacity(0.36)
            } else {
                self.mixer_button(id, First(target))
                    .hover(|d| d.bg(self.pad).text_color(self.ink))
            };
            b.rounded_full()
                .size(ui(26.))
                .flex_none()
                .child(icon(sym, 16.).text_color(self.sub))
        };
        Some(
            row()
                .flex_none()
                .justify_center()
                .gap(ui(2.))
                .text_color(self.sub)
                .child(button("audio-prev", start.saturating_sub(step), "left"))
                .child(txt(
                    format!(
                        "{} – {} / {len}",
                        start + 1,
                        start + self.m.audio_page_size()
                    ),
                    12.,
                ))
                .child(button("audio-next", (start + step).min(max), "right")),
        )
    }

    fn mixer_range(&self, t: &Track, slot: usize) -> Div {
        let id = t.id;
        let host = slot < 2;
        let level = live::audio::pending_volume(id).unwrap_or_else(|| self.m.raw(slot));
        let cut = !host && self.m.cut(slot);
        row()
            .gap(ui(6.))
            .min_w_0()
            .child(
                self.audio_slider(format!("audio-volume-{id}"), level, cut, move |v| {
                    volume(id, host, v)
                }),
            )
            .child(
                txt(
                    if cut {
                        "静音".into()
                    } else {
                        format!("{level}%")
                    },
                    12.,
                )
                .w(ui(37.))
                .flex_none()
                .text_color(self.sub)
                .text_right(),
            )
    }

    fn mixer_header(&self, h: usize, host: &Track, w: f32) -> Div {
        let capture = !host.hint.is_empty()
            && !["Win", "Mac", "macOS"]
                .iter()
                .any(|os| host.hint.starts_with(os));
        let title = row()
            .id(("mixer-host", h))
            .h(ui(24.))
            .max_w_full()
            .gap(ui(5.))
            .child(self.icon(host_icon(host), 17.))
            .child(
                bold(host_label(h, host).to_owned(), 14.)
                    .min_w_0()
                    .truncate(),
            )
            .when(h == live::LOCAL && w >= 125., |d| {
                d.child(txt("本机", 11.).flex_none().text_color(self.sub))
            })
            .when(capture, |d| {
                d.child(self.icon("info", 14.).text_color(self.sub))
            });
        col()
            .w(ui(w))
            .flex_none()
            .items_center()
            .gap(ui(2.))
            .child(self.panel_tip(title, format!("{} · {}", host.name, host.hint)))
            .when_else(
                self.m.mic == 1,
                |d| d.child(txt("接收端", 11.5).text_color(self.sub)),
                |d| d.child(self.mixer_range(host, h).w(ui((w * 0.92).min(230.)))),
            )
    }

    fn mixer_mute(&self, i: usize, t: &Track, compact: bool) -> Button {
        let mic = self.m.mic == 1;
        let active = i == self.m.endpoint;
        let id = format!("audio-mute-{i}");
        let label = if t.muted { "取消静音" } else { "静音" };
        let color = if active && !t.muted {
            self.ink
        } else {
            self.sub
        };
        let base = if active {
            self.surface(Finish::Highlight)
        } else {
            self.surface(Finish::Track)
        };
        let b = self
            .mixer_button(&id, mute(t))
            .flex_none()
            .size(ui(if compact { 30. } else { 37. }))
            .rounded(ui(12.));
        let b = if self.m.soft {
            self.pressable(b.bg(base), t.muted)
        } else {
            b.bg(base)
                .hover(|s| s.border_1().border_color(self.line))
                .active(|s| s.opacity(0.75))
        };
        self.panel_tip(
            b.child(icon(symbol(t, mic), 19.).text_color(color))
                .when(!mic && t.muted, |b| b.child(self.muted_badge())),
            format!("{label} · {}", t.name),
        )
    }

    fn muted_badge(&self) -> Div {
        row()
            .absolute()
            .right_0()
            .bottom_0()
            .justify_center()
            .size(ui(15.))
            .rounded_full()
            .bg(self.face)
            .child(self.icon("silent", 12.))
    }

    fn mixer_more(&self, i: usize, t: &Track) -> Div {
        let open = self.m.audio_menu == Some(t.id);
        let trigger = self
            .mixer_button(
                &format!("audio-more-{i}"),
                AudioMenu((!open).then_some(t.id)),
            )
            .size(ui(30.))
            .rounded_full()
            .text_color(self.sub)
            .when(open, |d| d.bg(self.pad))
            .hover(|d| d.bg(self.pad).text_color(self.ink))
            .gap(ui(3.))
            .children((0..3).map(|_| div().size(ui(2.5)).rounded_full().bg(self.sub)));
        let mut body = div()
            .relative()
            .flex_none()
            .size(ui(30.))
            .child(self.panel_tip(trigger, format!("{} 的操作", t.name)));
        if open {
            let item = |id: &str, action, sym, text: &'static str| {
                act(id, action)
                    .when_some(self.gestures.audio.as_ref(), |d, f| {
                        d.track_focus(if id == "output-mute" {
                            &f.mute
                        } else {
                            &f.disconnect
                        })
                    })
                    .justify_start()
                    .rounded(ui(10.))
                    .h(ui(34.))
                    .px(ui(10.))
                    .child(self.icon(sym, 16.))
                    .child(txt(text, 13.))
            };
            let menu = col()
                .id("audio-output-actions")
                .occlude()
                .p(ui(6.))
                .w(ui(221.))
                .bg(self.surface(Finish::Popover))
                .border_1()
                .border_color(self.popup_edge())
                .rounded(ui(16.))
                .shadow(self.floating())
                .on_mouse_down_out(|_, _, cx| {
                    dispatch(AudioMenu(None));
                    cx.stop_propagation();
                })
                .child(
                    txt(t.name.clone(), 12.)
                        .text_color(self.sub)
                        .truncate()
                        .px(ui(10.))
                        .py(ui(6.))
                        .border_b_1()
                        .border_color(self.line),
                )
                .child(item(
                    "output-mute",
                    mute(t),
                    if t.muted { "sound" } else { "silent" },
                    if t.muted { "取消静音" } else { "静音" },
                ))
                .when_else(
                    t.bits != 0,
                    |d| {
                        d.child(item(
                            "output-disconnect",
                            Device(live::Op::Setting(t.id, "audio.disconnect", 0)),
                            "unlink",
                            "断开全部来源",
                        ))
                    },
                    |d| {
                        d.child(
                            row()
                                .h(ui(34.))
                                .px(ui(10.))
                                .text_color(self.sub)
                                .opacity(0.58)
                                .child(icon("unlink", 16.).text_color(self.sub))
                                .child(txt("断开全部来源", 13.)),
                        )
                    },
                );
            body = body.child(
                div().absolute().right_0().bottom_0().child(deferred(
                    anchored()
                        .anchor(Anchor::TopRight)
                        .offset(point(px(0.), px(5.)))
                        .child(menu),
                )),
            );
        }
        body
    }

    fn mixer_device(&self, i: usize, t: &Track, w: f32, compact: bool) -> Div {
        let mic = self.m.mic == 1;
        let guard = t.hint == "耳机断连保护";
        let action = if mic { mute(t) } else { Endpoint(i) };
        let hint = output_subtitle(t.bits, &t.hint);
        let title = act(&format!("audio-track-{}", t.id), action)
            .min_w_0()
            .h(ui(25.))
            .justify_start()
            .gap(ui(7.))
            .rounded(ui(6.))
            .child(bold(t.name.clone(), 13.5).min_w_0().truncate())
            .when(!t.hint.is_empty() && (w > 245. || guard), |d| {
                d.child(
                    txt(t.hint.clone(), 11.5)
                        .border_l_1()
                        .border_color(self.line)
                        .pl(ui(7.))
                        .max_w(ui(if guard { 85. } else { (w * 0.26).min(132.) }))
                        .flex_none()
                        .truncate()
                        .text_color(if guard { self.ink } else { self.sub }),
                )
            });
        row()
            .w(ui(w))
            .flex_none()
            .gap(ui(if compact { 7. } else { 10. }))
            .child(self.mixer_mute(i, t, compact))
            .child(
                col()
                    .flex_1()
                    .min_w_0()
                    .child(self.panel_tip(title, format!("{}  {}", t.name, hint)))
                    .child(self.mixer_range(t, i + 2)),
            )
            .when(!mic, |d| d.child(self.mixer_more(i, t)))
    }

    fn mixer_route(
        &self,
        i: usize,
        t: &Track,
        h: usize,
        host: &Track,
        w: f32,
        tray: bool,
    ) -> Button {
        let id = format!("audio-route-{}-{}", t.id, host.id);
        let mic = self.m.mic == 1;
        let on = self.m.routes[self.m.mic][i] & (1 << h) != 0;
        let silent = self.m.cut(i + 2) || self.m.raw(i + 2) == 0 || (!mic && host.muted);
        let (from, to) = if mic {
            (&t.name, &host.name)
        } else {
            (&host.name, &t.name)
        };
        let hint = format!("{}  {from} → {to}", if on { "断开" } else { "连接" });
        let t = self.selection(&id, on && (tray || !silent));
        // Keep the label neutral. Only the live glyph and a light wash of
        // color track the existing connection transition.
        let fg = motion::mix(self.sub, self.ink, t);
        let indicator = if tray || self.comfort.contrast {
            self.accent
        } else {
            self.jade
        };
        let glyph = motion::mix(self.sub, indicator, t);
        let rest = if self.m.soft {
            self.surface(Finish::Control).into()
        } else {
            motion::mix(self.face, self.pad, if on { 0.68 } else { 0.38 })
        };
        let tint = match (tray, self.m.dark) {
            (false, false) => 0.06,
            (false, true) => 0.09,
            (true, false) => 0.10,
            (true, true) => 0.14,
        };
        let bg = motion::mix(rest, motion::mix(self.face, self.jade, tint), t);
        let edge = if self.comfort.contrast {
            self.line
        } else {
            motion::mix(
                self.line,
                self.jade.opacity(if tray { 0.29 } else { 0.22 }),
                t,
            )
        };
        let b = self
            .mixer_button(&id, Route(i, h))
            .w(ui(w))
            .flex_none()
            .h(ui(if tray { 44. } else { 49. }))
            .gap(ui(7.))
            .rounded(ui(if tray { 13. } else { 15. }))
            .border_1()
            .border_color(edge)
            .text_color(fg);
        let b = if self.m.soft {
            self.pressable(b.bg(bg), on)
        } else {
            b.bg(bg)
                .hover(|s| s.text_color(self.accent).border_color(self.jade))
                .active(|s| s.bg(self.surface(Finish::Pressed)))
        };
        let b = if on {
            let state = if silent {
                "已静音"
            } else if mic {
                "已分发"
            } else {
                "已连接"
            };
            b.child(
                icon(
                    if !silent {
                        if tray { "check" } else { "wave" }
                    } else if mic {
                        "mic-off"
                    } else {
                        "silent"
                    },
                    18.,
                )
                .text_color(glyph),
            )
            .when(w >= 112., |d| {
                d.child(txt(state, 12.5).font_weight(FontWeight::MEDIUM))
            })
        } else {
            b.child(icon("plus", 18.).text_color(self.sub))
        };
        self.panel_tip(b, hint)
    }

    fn mixer_matrix(&self, a: &Mixer, list: &[Track], width: f32) -> Div {
        let compact = width < 736.;
        let inset = (width * 0.021).clamp(14., 24.);
        let gap = if compact {
            12.
        } else {
            (width * 0.027).min(32.)
        };
        let hosts = || {
            a.hosts
                .iter()
                .enumerate()
                .filter_map(|(i, t)| t.as_ref().map(|t| (i, t)))
        };
        let count = hosts().count();
        let usable = width - inset * 2. - (count as f32) * gap - 2.;
        let ratio = if count == 1 {
            1.35
        } else if width < 570. {
            2.1
        } else {
            1.62
        };
        let host_w = (usable / (ratio + count as f32)).floor();
        let device_w = usable - host_w * count as f32;
        let start = self.m.first.min(self.m.max_audio_first(list.len()));
        let pager = self.mixer_pager(list.len());
        let header = row()
            .w(ui(device_w))
            .flex_none()
            .gap(ui(7.))
            .when(pager.is_none() || device_w > 225., |d| {
                d.child(bold(
                    if self.m.mic == 1 {
                        "麦克风"
                    } else {
                        "设备"
                    },
                    14.,
                ))
                .child(self.count(list.len()))
                .child(div().flex_1())
            })
            .children(pager);
        self.card()
            .px(ui(inset))
            .pb(ui(4.))
            .child(
                row()
                    .h(ui(78.))
                    .gap(ui(gap))
                    .child(header)
                    .children(hosts().map(|(h, t)| self.mixer_header(h, t, host_w))),
            )
            .children(
                list.iter()
                    .enumerate()
                    .skip(start)
                    .take(self.m.audio_page_size())
                    .map(|(i, t)| {
                        row()
                            .relative()
                            .flex_none()
                            .h(ui(if compact { 75. } else { 83. }))
                            .gap(ui(gap))
                            .border_t_1()
                            .border_color(self.line)
                            .when(i == self.m.endpoint, |d| {
                                d.child(
                                    div()
                                        .absolute()
                                        .left(ui(-inset))
                                        .w(ui(3.))
                                        .h(ui(30.))
                                        .rounded_full()
                                        .bg(self.jade),
                                )
                            })
                            .child(self.mixer_device(i, t, device_w, compact))
                            .children(
                                hosts().map(|(h, host)| {
                                    self.mixer_route(i, t, h, host, host_w, false)
                                }),
                            )
                    }),
            )
    }

    fn mixer_dial(&self, a: &Mixer, list: &[Track]) -> Div {
        let m = self.m;
        let mic = m.mic == 1;
        let i = m.endpoint.min(list.len() - 1);
        let t = &list[i];
        let level = m.raw(i + 2);
        let start = m.first.min(m.max_audio_first(list.len()));
        let strip = self
            .track()
            .flex_none()
            .h(ui(82.))
            .rounded(ui(17.))
            .children(
                list.iter()
                    .enumerate()
                    .skip(start)
                    .take(m.audio_page_size())
                    .map(|(j, device)| {
                        let button = self
                            .segment(
                                "endpoints",
                                &format!("endpoint-{}", device.id),
                                Endpoint(j),
                                i == j,
                            )
                            .min_w_0()
                            .flex_col()
                            .px(ui(6.))
                            .gap(ui(2.))
                            .rounded(ui(13.))
                            .child(icon(symbol(device, mic), 18.).text_color(if i == j {
                                self.ink
                            } else {
                                self.sub
                            }))
                            .child(bold(device.name.clone(), 12.5).max_w_full().truncate())
                            .child(
                                txt(device.hint.clone(), 11.5)
                                    .text_color(self.sub)
                                    .max_w_full()
                                    .truncate(),
                            )
                            .when(!mic && device.muted, |d| d.child(self.muted_badge()))
                            .when(device.bits != 0 && !device.muted, |d| {
                                d.child(
                                    div()
                                        .absolute()
                                        .right(ui(8.))
                                        .top(ui(8.))
                                        .size(ui(6.))
                                        .rounded_full()
                                        .bg(self.jade),
                                )
                            });
                        self.panel_tip(button, device.name.clone())
                    }),
            );
        let step = |id, sym, v| self.btn(id, Gain(v), sym, "", false).size(ui(34.)).px_0();
        self.card()
            .p(ui(18.))
            .gap(ui(10.))
            .child(strip)
            .children(self.mixer_pager(list.len()))
            .child(
                row()
                    .justify_center()
                    .gap(ui(30.))
                    .child(step("audio-down", "minus", level.saturating_sub(1)))
                    .child(self.knob(
                        level,
                        if mic {
                            "麦克风增益"
                        } else {
                            "输出音量"
                        },
                    ))
                    .child(step("audio-up", "plus", (level + 1).min(100))),
            )
            .child(
                row()
                    .justify_center()
                    .mb(ui(8.))
                    .child(self.mixer_mute(i, t, true))
                    .child(bold(t.name.clone(), 14.).min_w_0().truncate())
                    .when(!mic, |d| d.child(self.mixer_more(i, t))),
            )
            .child(row().h(ui(52.)).justify_center().gap(ui(14.)).children(
                a.hosts.iter().enumerate().filter_map(|(slot, host)| {
                    let host = host.as_ref()?;
                    Some(self.audio_gain(
                        slot,
                        host_label(slot, host),
                        &host.name,
                        host_icon(host),
                        true,
                    ))
                }),
            ))
    }
}

#[cfg(test)]
mod tests {
    use super::volume;
    use crate::{
        live,
        model::{Action::*, Model},
    };

    #[test]
    fn slider_keeps_host_minimum_but_allows_zero_on_device() {
        for (host, level, expected) in [
            (true, 0, 1),
            (false, 0, 0),
            (true, 34, 34),
            (false, 101, 100),
        ] {
            assert_eq!(
                volume(41, host, level),
                Device(live::Op::Setting(41, "audio.volume", expected))
            );
        }
    }

    #[test]
    fn transient_controls_do_not_change_routes_or_leak_across_pages() {
        let mut m = Model::default();
        let routes = m.routes;
        m.apply(Page(7));
        m.apply(AudioSettings);
        m.apply(AudioDiagnostics);
        m.apply(AudioMenu(Some(31)));
        m.apply(Device(live::Op::Setting(31, "audio.disconnect", 0)));
        assert!(m.audio_menu.is_none() && m.audio_diagnostics);
        m.apply(AudioSettings);
        assert!(!m.audio_settings && !m.audio_diagnostics);
        m.apply(AudioMenu(Some(34)));
        m.apply(Mic(1));
        assert_eq!(m.audio_menu, None);
        m.apply(AudioSettings);
        m.apply(Page(0));
        assert!(!m.audio_settings && !m.audio_diagnostics);
        assert_eq!(m.routes, routes);
    }
}
