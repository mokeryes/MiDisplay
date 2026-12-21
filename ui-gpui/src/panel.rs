use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
impl Kit {
    pub fn monitor(&self, s: Screen, w: f32) -> Div {
        let i = self.m.screens.iter().position(|x| x.id == s.id).unwrap();
        col()
            .items_center()
            .child(
                div()
                    .w(px(w))
                    .h(px(w * 0.57))
                    .p(px(3.))
                    .bg(rgb(0x17191c))
                    .rounded(px(5.))
                    .shadow_lg()
                    .when(!s.off, |d| d.child(art(i).size_full().rounded(px(2.)))),
            )
            .when(!s.internal(), |d| {
                d.child(div().w(px(w * 0.16)).h(px(w * 0.075)).bg(linear_gradient(
                    180.,
                    linear_color_stop(rgb(0x76787e), 0.),
                    linear_color_stop(rgb(0xc9cbcd), 1.),
                )))
            })
            .child(
                div()
                    .w(px(w * if s.internal() { 1.1 } else { 0.42 }))
                    .h(px(3.))
                    .rounded_full()
                    .bg(rgb(0x8b8e96)),
            )
    }
    pub fn sources(&self) -> Div {
        let s = self.m.current();
        self.track()
            .h(px(40.))
            .children([1, 0].into_iter().filter_map(|h| {
                s.ports[h].map(|port| {
                    self.segment(&format!("port{h}"), Input(h), s.host == h)
                        .child(self.logo(h, 20.))
                        .child(bold(port, 13.))
                })
            }))
    }
    pub fn light(&self) -> Div {
        let s = self.m.current();
        if s.off {
            return col().child(txt("已关闭 · 唤醒后可调整亮度", 13.).text_color(self.sub));
        }
        col()
            .gap(px(5.))
            .child(
                row()
                    .child(self.icon("sun", 19.))
                    .child(bold("亮度", 14.))
                    .child(div().flex_1())
                    .child(bold(format!("{}%", s.light), 15.)),
            )
            .child(self.slider("brightness", s.light, Light))
    }
    fn screen(&self) -> Div {
        let m = self.m;
        let s = m.current();
        let others = m
            .screens
            .into_iter()
            .filter(|x| x.ports[m.host].is_some() && x.id != s.id);
        let top = self.track().h(px(42.)).children((0..2).map(|h| {
            self.segment(&format!("host{h}"), Host(h), m.host == h)
                .child(self.logo(h, 32.))
        }));
        let thumbs = row()
            .h(px(78.))
            .gap(px(8.))
            .justify_center()
            .children(others.map(|x| {
                act(x.name, Select(x.id))
                    .w(px(102.))
                    .flex_col()
                    .gap(px(1.))
                    .child(self.icon(if x.internal() { "laptop" } else { "monitor" }, 36.))
                    .child(bold(if x.internal() { "内置屏幕" } else { x.name }, 12.))
                    .child(txt(x.port(), 11.).text_color(self.sub))
            }));
        let body = self
            .card()
            .min_h(px(338.))
            .p(px(12.))
            .justify_between()
            .child(top)
            .when(m.enabled(3), |d| d.child(thumbs))
            .child(
                col()
                    .items_center()
                    .gap(px(2.))
                    .child(self.monitor(s, 122.))
                    .child(bold(s.name, 15.).mt(px(4.)))
                    .child(txt(s.spec(), 12.).text_color(self.sub)),
            )
            .child(self.sources());
        col()
            .gap(px(10.))
            .child(body)
            .when(m.enabled(0), |d| {
                d.child(
                    self.card()
                        .h(px(81.))
                        .px(px(18.))
                        .justify_center()
                        .child(self.light()),
                )
            })
            .when(m.enabled(2), |d| {
                d.child(
                    self.btn("power", Power, "power", m.power_label(), false)
                        .h(px(42.))
                        .bg(self.face),
                )
            })
    }
    pub fn devices(&self) -> Div {
        self.track()
            .rounded(px(16.))
            .h(px(62.))
            .children((0..2).map(|h| {
                self.segment(DEV[h], Peer(h), self.m.peer == Some(h))
                    .rounded(px(13.))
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
            .min_h(px(if files { 174. } else { 164. }))
            .p(px(16.))
            .gap(px(6.))
            .child(heading);
        for (i, (symbol, title, sub)) in data.into_iter().enumerate() {
            if self.m.peer.is_some_and(|v| v != i) {
                continue;
            }
            let mut r = row().h(px(48.)).child(self.icon(symbol, 17.)).child(
                col()
                    .gap(px(3.))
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
                    .size(px(32.))
                    .p_0(),
                );
            }
            body = body.child(r);
            if i == 0 {
                body = body.child(
                    div()
                        .h(px(if files { 4. } else { 1. }))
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
        col()
            .gap(px(10.))
            .child(
                self.card()
                    .p(px(16.))
                    .gap(px(9.))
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
    pub fn audio(&self) -> Div {
        let m = self.m;
        let ep = m.endpoint;
        let mic = m.mic;
        let names = if mic == 0 {
            [
                "墨客儿的 AirPods Pro",
                "桌面音响",
                "Redmi 27U",
                "本机扬声器",
                "录音室耳机",
            ]
        } else {
            [
                "内置麦克风",
                "USB 麦克风",
                "AirPods Pro",
                "录音室麦克风",
                "耳机麦克风",
            ]
        };
        let top = row()
            .child(
                self.track().h(px(40.)).flex_1().children(
                    ["输出设备", "麦克风"]
                        .into_iter()
                        .enumerate()
                        .map(|(i, n)| {
                            self.segment(n, Mic(i), i == mic)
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
                .size(px(40.))
                .p_0(),
            );
        let route = |i: usize, h: usize| {
            let on = m.routes[mic][i] & (1 << h) != 0;
            act(&format!("route{i}-{h}"), Route(i, h))
                .flex_1()
                .rounded(px(13.))
                .h_full()
                .bg(if on { self.ink } else { self.pad })
                .text_color(if on { self.bg } else { self.sub })
                .shadow(self.shadow(on))
                .child(
                    self.icon(
                        if on {
                            "wave"
                        } else if m.dial {
                            "silent"
                        } else {
                            "plus"
                        },
                        if on { 23. } else { 15. },
                    )
                    .text_color(if on { self.bg } else { self.sub }),
                )
                .when(m.dial, |d| {
                    d.child(
                        self.logo(h, 22.)
                            .text_color(if on { self.bg } else { self.sub }),
                    )
                    .child(bold(if h == 0 { "80%" } else { "65%" }, 13.))
                })
        };
        let mut body = self.card().p(px(12.)).gap(px(6.)).h(px(330.));
        if !m.dial {
            body = body.child(
                row()
                    .gap(px(6.))
                    .h(px(44.))
                    .child(div().w(px(144.)))
                    .children((0..2).map(|h| {
                        col()
                            .flex_1()
                            .items_center()
                            .bg(self.pad)
                            .rounded(px(12.))
                            .child(self.logo(h, 24.))
                            .child(bold(if h == 0 { "80%" } else { "65%" }, 15.))
                    })),
            );
            for (i, name) in names.iter().enumerate() {
                body = body.child(
                    row()
                        .h(px(47.))
                        .gap(px(6.))
                        .child(
                            act(name, Endpoint(i))
                                .on_click(|_, _, _| dispatch(Dial))
                                .bg(self.pad)
                                .w(px(144.))
                                .h_full()
                                .px(px(8.))
                                .rounded(px(12.))
                                .child(self.icon(
                                    if mic == 1 {
                                        "mic"
                                    } else {
                                        ["sound", "sound", "monitor", "laptop", "sound"][i]
                                    },
                                    18.,
                                ))
                                .child(
                                    col()
                                        .flex_1()
                                        .min_w_0()
                                        .child(bold(*name, 12.).truncate())
                                        .child(
                                            txt(format!("{}%", m.gains[mic][i]), 12.)
                                                .text_color(self.sub),
                                        ),
                                ),
                        )
                        .child(route(i, 0))
                        .child(route(i, 1)),
                );
            }
        } else {
            let v = m.gains[mic][ep];
            let start = usize::from(ep >= 4);
            let strip = self
                .track()
                .rounded(px(14.))
                .h(px(56.))
                .child(act("prev", Endpoint((ep + 4) % 5)).child("‹"))
                .children((start..start + 4).map(|i| {
                    self.segment(names[i], Endpoint(i), ep == i)
                        .min_w_0()
                        .flex_col()
                        .gap_0()
                        .rounded(px(12.))
                        .child(self.icon(if mic == 1 { "mic" } else { "sound" }, 16.))
                        .child(txt(names[i], 11.).max_w(px(64.)).truncate())
                }))
                .child(act("next", Endpoint((ep + 1) % 5)).child("›"));
            body = body
                .justify_between()
                .child(strip)
                .child(
                    row()
                        .justify_around()
                        .child(self.btn("minus", Gain(v.saturating_sub(5)), "minus", "", false))
                        .child(self.knob(v, names[ep]))
                        .child(self.btn("plus", Gain(v + 5), "plus", "", false)),
                )
                .child(row().h(px(46.)).child(route(ep, 0)).child(route(ep, 1)));
        }
        let mut live = self.card().p(px(14.)).gap(px(5.)).child(bold(
            if mic == 0 {
                "实时输出"
            } else {
                "实时输入"
            },
            13.,
        ));
        let mut count = 0;
        for (i, name) in names.iter().enumerate() {
            for h in 0..2 {
                if m.routes[mic][i] & (1 << h) != 0 {
                    count += 1;
                    live = live.child(
                        row()
                            .child(div().size(px(6.)).rounded_full().bg(rgb(0x17a479)))
                            .child(txt(*name, 12.))
                            .child(div().flex_1())
                            .child(self.logo(h, 18.))
                            .child(bold(
                                format!("{}%", (m.gains[mic][i] * [80, 65][h] + 50) / 100),
                                12.,
                            )),
                    );
                }
            }
        }
        if count == 0 {
            live = live.child(txt("暂无活动路由", 12.))
        }
        col().gap(px(10.)).child(top).child(body).child(live)
    }
    pub fn panel(&self) -> Div {
        let m = self.m;
        let tabs = row()
            .h(px(48.))
            .flex_none()
            .p(px(4.))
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
                            .when(m.tab != i, |d| d.bg(self.face).text_color(self.sub))
                    }),
            );
        let page = match m.tab {
            1 => self.sync_page(),
            2 => self.audio(),
            _ => self.screen(),
        };
        col()
            .size_full()
            .rounded(px(31.))
            .overflow_hidden()
            .bg(self.bg)
            .text_color(self.ink)
            .p(px(15.))
            .gap(px(10.))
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
                    .h(px(40.))
                    .flex_none()
                    .justify_between()
                    .child(
                        self.btn("settings", Action::Window(CENTER), "settings", "", false)
                            .bg(self.face)
                            .size(px(40.))
                            .p_0()
                            .shadow_sm(),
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
