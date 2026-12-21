use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
impl Kit {
    fn section(&self, title: &str) -> Div {
        self.card()
            .p(px(22.))
            .gap(px(16.))
            .child(bold(title.to_owned(), 17.))
    }
    fn line(&self, label: &str, value: &str) -> Div {
        row()
            .justify_between()
            .h(px(34.))
            .child(txt(label.to_owned(), 14.).text_color(self.sub))
            .child(bold(value.to_owned(), 14.))
    }
    fn machines(&self, overview: bool) -> Div {
        let m = self.m;
        row().justify_around().children(
            m.screens
                .into_iter()
                .take(if overview { 3 } else { 5 })
                .enumerate()
                .map(|(i, s)| {
                    let selected = !overview && s.id == m.selected;
                    act(s.name, Select(s.id))
                        .flex_1()
                        .flex_col()
                        .gap(px(10.))
                        .rounded(px(17.))
                        .h(px(if overview { 195. } else { 128. }))
                        .border_2()
                        .border_color(if selected { self.ink } else { self.face })
                        .when(selected, |d| d.bg(self.pad))
                        .child(self.monitor(
                            s,
                            if overview {
                                [182., 154., 148.][i]
                            } else if i >= 3 {
                                83.
                            } else {
                                100.
                            },
                        ))
                        .child(bold(s.name, 13.))
                        .when(overview, |d| {
                            d.on_click(|_, _, _| dispatch(Page(1))).child(
                                row().child(self.logo(s.host, 18.)).child(
                                    txt(if s.off { "已关闭" } else { s.port() }, 12.)
                                        .text_color(self.sub),
                                ),
                            )
                        })
                }),
        )
    }
    fn overview(&self) -> Div {
        let m = self.m;
        let mut hosts = row().items_stretch().gap(px(16.));
        for h in 0..2 {
            let mut card = self.card().p(px(21.)).gap(px(12.)).flex_1().child(
                row()
                    .child(self.logo(h, 27.))
                    .child(bold(DEV[h], 16.))
                    .child(div().flex_1())
                    .child(self.icon(if h == 0 { "ethernet" } else { "wifi" }, 18.)),
            );
            for s in m.screens.into_iter().filter(|s| s.ports[h].is_some()) {
                card = card.child(
                    act(&format!("{}-{h}", s.name), Select(s.id))
                        .on_click(|_, _, _| dispatch(Page(1)))
                        .h(px(31.))
                        .child(self.icon(if s.internal() { "laptop" } else { "monitor" }, 19.))
                        .child(txt(s.name, 13.))
                        .child(div().flex_1())
                        .child(txt(s.ports[h].unwrap(), 12.).text_color(self.sub))
                        .child(self.icon("right", 14.)),
                );
            }
            hosts = hosts.child(card);
        }
        col()
            .gap(px(16.))
            .child(
                self.card()
                    .p(px(22.))
                    .gap(px(12.))
                    .child(
                        row()
                            .child(bold("外接显示器", 18.))
                            .child(txt("3", 14.).text_color(self.sub))
                            .child(div().flex_1())
                            .child(self.btn("layout", Page(2), "layout", "屏幕排列", false))
                            .child(self.btn(
                                "calibrate",
                                Action::Window(RULERS),
                                "",
                                "校准屏幕",
                                true,
                            )),
                    )
                    .child(self.machines(true)),
            )
            .child(hosts)
    }
    fn manage(&self) -> Div {
        let s = self.m.current();
        let info = self
            .section("显示器信息")
            .flex_1()
            .child(self.line("分辨率", s.res))
            .child(self.line("刷新率", &format!("{} Hz", s.hz)))
            .child(self.line("状态", if s.off { "已关闭" } else { "已连接" }));
        let mut ports = self.section("信号源映射").flex_1();
        for h in [1, 0] {
            if let Some(port) = s.ports[h] {
                ports = ports.child(
                    row()
                        .h(px(34.))
                        .child(txt(port, 14.))
                        .when(s.host == h, |d| {
                            d.child(div().size(px(6.)).rounded_full().bg(rgb(0x10a473)))
                        })
                        .child(div().flex_1())
                        .child(self.logo(h, 21.))
                        .child(bold(HOSTS[h], 14.)),
                )
            }
        }
        col()
            .gap(px(16.))
            .child(self.card().p(px(14.)).child(self.machines(false)))
            .child(
                self.card()
                    .p(px(22.))
                    .gap(px(14.))
                    .child(
                        row()
                            .justify_between()
                            .child(bold(s.name, 20.))
                            .child(self.btn("power", Power, "power", self.m.power_label(), false)),
                    )
                    .child(
                        row()
                            .justify_between()
                            .child(txt("信号源", 14.))
                            .child(div().w(px(380.)).child(self.sources())),
                    )
                    .child(
                        row().justify_between().child(txt("亮度", 14.)).child(
                            row()
                                .w(px(380.))
                                .gap(px(14.))
                                .child(self.icon("sun", 18.))
                                .when(!s.off, |d| {
                                    d.child(self.slider("brightness", s.light, Light))
                                        .child(bold(format!("{}%", s.light), 14.))
                                })
                                .when(s.off, |d| d.child(txt("已关闭", 14.))),
                        ),
                    ),
            )
            .child(
                row()
                    .gap(px(16.))
                    .items_start()
                    .child(info)
                    .child(ports.min_h(px(212.))),
            )
    }
    fn themes(&self) -> Div {
        let m = self.m;
        let choices = row()
            .gap(px(18.))
            .children([false, true].into_iter().map(|soft| {
                let preview = Kit::new(Model {
                    soft,
                    depth: 60,
                    ..m
                });
                let name = if soft {
                    "混合新拟态"
                } else {
                    "Liquid Glass"
                };
                act(name, Soft(soft))
                    .flex_col()
                    .gap(px(16.))
                    .flex_1()
                    .rounded(px(18.))
                    .p(px(18.))
                    .bg(preview.bg)
                    .border_2()
                    .border_color(if m.soft == soft { self.ink } else { self.line })
                    .child(
                        preview
                            .card()
                            .w(px(226.))
                            .p(px(16.))
                            .gap(px(14.))
                            .child(
                                preview
                                    .track()
                                    .h(px(36.))
                                    .child(
                                        row()
                                            .flex_1()
                                            .h_full()
                                            .rounded_full()
                                            .bg(preview.face)
                                            .justify_center()
                                            .child(self.logo(0, 21.)),
                                    )
                                    .child(
                                        row().flex_1().justify_center().child(self.logo(1, 21.)),
                                    ),
                            )
                            .child(row().child(self.icon("sun", 16.)).child(
                                div().flex_1().h(px(6.)).rounded_full().bg(self.line).child(
                                    div().w(relative(0.7)).h_full().bg(self.ink).rounded_full(),
                                ),
                            )),
                    )
                    .child(
                        row()
                            .child(bold(name, 15.))
                            .when(m.soft == soft, |d| d.child(self.icon("check", 16.))),
                    )
            }));
        let colors = self
            .track()
            .w(px(240.))
            .h(px(40.))
            .child(self.segment("light", Dark(false), !m.dark).child("浅色"))
            .child(self.segment("dark", Dark(true), m.dark).child("深色"));
        col()
            .gap(px(16.))
            .child(self.section("内置主题").child(choices))
            .child(
                self.section("显示效果")
                    .child(
                        row()
                            .justify_between()
                            .child(txt("外观", 14.))
                            .child(colors),
                    )
                    .when(m.soft, |d| {
                        d.child(
                            row()
                                .gap(px(25.))
                                .child(txt("浮雕强度", 14.))
                                .child(self.slider("depth", m.depth, Depth))
                                .child(bold(format!("{}%", m.depth), 14.)),
                        )
                    }),
            )
    }
    fn general(&self) -> Div {
        let m = self.m;
        col()
            .gap(px(16.))
            .child(
                self.section("快捷面板")
                    .children(MODULES.iter().enumerate().map(|(i, n)| {
                        row().justify_between().child(txt(*n, 14.)).child(self.btn(
                            n,
                            Module(i),
                            "",
                            if m.enabled(i) {
                                "已开启"
                            } else {
                                "已关闭"
                            },
                            m.enabled(i),
                        ))
                    })),
            )
            .child(
                self.section("菜单栏状态预览").child(
                    row().children(
                        STATUS
                            .iter()
                            .enumerate()
                            .map(|(i, n)| self.btn(n, Status(i), "", n, m.status == i)),
                    ),
                ),
            )
            .child(
                self.section("键盘导航")
                    .child(self.line("切换焦点", "Tab  /  Shift + Tab"))
                    .child(self.line("调整数值", "方向键  ·  Shift 加速"))
                    .child(self.line("收起快捷面板", "Esc")),
            )
    }
    pub fn center(&self) -> Div {
        let m = self.m;
        let mut nav = col()
            .id("nav")
            .overflow_y_scroll()
            .w(px(216.))
            .flex_none()
            .h_full()
            .p(px(15.))
            .gap(px(2.))
            .border_r_1()
            .border_color(self.line)
            .child(
                row()
                    .h(px(54.))
                    .flex_none()
                    .pl(px(8.))
                    .child(art(5).size(px(29.)))
                    .child(bold("MiDisplay", 19.)),
            );
        for (i, (sym, n)) in NAV.iter().enumerate() {
            if let Some(g) = match i {
                1 => Some("显示"),
                3 => Some("协同"),
                7 => Some("音频"),
                _ => None,
            } {
                nav = nav.child(
                    txt(g, 11.)
                        .text_color(self.sub)
                        .ml(px(15.))
                        .mt(px(12.))
                        .mb(px(4.))
                        .flex_none(),
                )
            }
            if i == 8 {
                nav = nav
                    .child(div().flex_1().min_h(px(10.)))
                    .child(div().h(px(1.)).bg(self.line).my(px(6.)))
            }
            nav = nav.child(
                self.btn(n, Page(i), sym, n, m.page == i)
                    .justify_start()
                    .gap(px(13.))
                    .flex_none()
                    .h(px(39.))
                    .when(m.page != i, |d| d.bg(self.bg).shadow(vec![])),
            );
        }
        let head = row()
            .h(px(46.))
            .flex_none()
            .child(bold(NAV[m.page].1, 25.))
            .child(div().flex_1())
            .child(
                self.btn("reset", Reset, "reset", "", false)
                    .size(px(40.))
                    .p_0()
                    .bg(self.face),
            )
            .child(
                self.btn("panel", Action::Window(PANEL), "center", "快捷面板", false)
                    .bg(self.face),
            );
        let body = match m.page {
            0 => self.overview(),
            1 => self.manage(),
            2 => self.section("屏幕排列").child(self.machines(true)).child(
                row()
                    .justify_between()
                    .child(
                        txt("在两块屏幕边缘预览标尺，10 秒后自动收起。", 13.).text_color(self.sub),
                    )
                    .child(self.btn(
                        "calibrate",
                        Action::Window(RULERS),
                        "layout",
                        "校准屏幕",
                        true,
                    )),
            ),
            3 => self
                .section("已连接设备")
                .child(self.devices())
                .child(self.line(DEV[0], "Windows · 有线"))
                .child(self.line(DEV[1], "Mac · Wi-Fi")),
            4 => self
                .section("跨设备控制")
                .child(self.line("键鼠共享", "默认开启"))
                .child(self.line("剪贴板同步", "默认开启"))
                .child(self.line("当前状态", STATUS[m.status])),
            5 | 6 => col()
                .gap(px(16.))
                .child(self.devices())
                .child(self.history(m.page == 6, false)),
            7 => col().items_center().child(self.audio().w(px(358.))),
            8 => self.themes(),
            9 => self
                .section("通知与浮层")
                .child(self.line("文件送达", "项目素材.zip  ·  2.4 MB"))
                .child(self.line("设备连接", "办公笔记本已连接"))
                .child(
                    row()
                        .justify_between()
                        .child(txt("亮度浮层", 14.))
                        .child(self.btn("hud", Action::Window(HUD), "sun", "播放预览", false)),
                ),
            10 => self.general(),
            _ => self
                .card()
                .items_center()
                .p(px(54.))
                .gap(px(18.))
                .child(art(5).size(px(96.)))
                .child(bold("MiDisplay", 26.))
                .child(txt("GPUI  ·  G2  ·  模拟设备预览", 14.))
                .child(txt("设置仅用于预览，不会更改实际设备。", 13.).text_color(self.sub)),
        };
        row()
            .size_full()
            .gap_0()
            .bg(self.bg)
            .text_color(self.ink)
            .text_size(px(14.))
            .line_height(px(20.))
            .child(nav)
            .child(
                col()
                    .h_full()
                    .flex_1()
                    .min_w_0()
                    .px(px(26.))
                    .py(px(18.))
                    .gap(px(17.))
                    .child(head)
                    .child(
                        col()
                            .id(("page", m.page))
                            .flex_1()
                            .min_h_0()
                            .overflow_y_scroll()
                            .child(body.flex_none()),
                    ),
            )
    }
}
