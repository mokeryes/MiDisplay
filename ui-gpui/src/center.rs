pub(crate) mod collaboration;
mod navigation;
pub(crate) mod preferences;
mod wallpaper;
use super::{
    kit::*,
    model::{Action::*, *},
    *,
};
use crate::layout::ui;
const NAMES: [&str; 5] = [
    "墨客儿的 AirPods Pro",
    "桌面音响",
    "Redmi 27U",
    "本机扬声器",
    "录音室耳机",
];
pub const CLIPS: [&str; 4] = [
    "周五 14:00 产品评审",
    "https://gpui.rs/",
    "会议记录已同步至共享目录",
    "设计稿 v3",
];
const FILES: [&str; 3] = ["项目素材.zip", "会议记录.pdf", "界面预览.png"];
pub(crate) const HUD_LABEL_MAX_WIDTH: f32 = 212.;
pub(crate) const SIZE: [(i32, i32); 5] =
    [(600, 338), (600, 338), (540, 304), (356, 222), (310, 194)];
impl Kit {
    pub(super) fn sheet(&self) -> Div {
        self.card().px(ui(22.)).py(ui(20.))
    }
    pub(super) fn group(&self, title: &str) -> Div {
        self.sheet().child(bold(title.to_owned(), 17.).h(ui(25.)))
    }
    pub(super) fn count(&self, n: usize) -> Div {
        row()
            .h(ui(21.))
            .px(ui(8.))
            .rounded_full()
            .bg(self.pad)
            .child(bold(n.to_string(), 12.).text_color(self.sub))
    }
    fn jump(&self, i: usize, n: &str) -> Button {
        if self.liquid() {
            self.quiet_plate(n, act_plain(n, Page(i)), 15.)
                .h(ui(30.))
                .px(ui(9.))
                .rounded_full()
                .flex_none()
        } else {
            act(n, Page(i))
        }
        .gap(ui(5.))
        .text_color(self.sub)
        .child(bold(n.to_owned(), 12.))
        .child(self.icon("right", 14.).text_color(self.sub))
    }
    pub(super) fn pill(&self, n: &str, a: Action, ic: &str) -> Button {
        self.btn(n, a, ic, "", false)
            .h(ui(34.))
            .px(ui(12.))
            .gap(ui(7.))
            .child(txt(n.to_owned(), 12.).font_weight(FontWeight::MEDIUM))
    }
    fn line(&self, title: &str, sub: &str) -> Div {
        col()
            .gap(ui(3.))
            .flex_1()
            .min_w_0()
            .child(bold(title.to_owned(), 15.).truncate())
            .when(!sub.is_empty(), |d| {
                d.child(txt(sub.to_owned(), 12.).text_color(self.sub).truncate())
            })
    }
    pub(super) fn item(&self, h: f32, b: bool) -> Div {
        row()
            .gap(ui(13.))
            .h(ui(h))
            .flex_none()
            .when(b, |d| d.border_t_1().border_color(self.line))
    }
    // Host names, paths, permission errors and transfer progress can wrap.
    // Keep the older fixed rows for the other material / accessibility modes.
    fn detail_row(&self, h: f32, border: bool) -> Div {
        if !self.liquid() {
            return self.item(h, border);
        }
        row()
            .gap(ui(10.))
            .min_h(ui(59.))
            .py(ui(10.))
            .flex_none()
            .when(border, |d| d.border_t_1().border_color(self.line))
    }
    fn detail_line(&self, title: &str, subtitle: &str) -> Div {
        if !self.liquid() {
            return self.line(title, subtitle);
        }
        col()
            .gap(ui(3.))
            .flex_1()
            .min_w_0()
            .child(
                bold(title.to_owned(), 14.)
                    .whitespace_normal()
                    .line_clamp(2)
                    .text_ellipsis(),
            )
            .when(!subtitle.is_empty(), |d| {
                d.child(
                    txt(subtitle.to_owned(), 12.)
                        .text_color(self.sub)
                        .whitespace_normal()
                        .line_clamp(3)
                        .text_ellipsis(),
                )
            })
    }
    fn switch(&self, i: usize) -> Button {
        let on = self.m.on(i);
        self.live_switch(&format!("toggle{i}"), on, Switch(i))
    }
    pub(crate) fn live_switch(&self, id: &str, on: bool, a: Action) -> Button {
        self.toggle(id, on, a)
    }
    fn setting(&self, i: usize, n: &str, sub: &str, b: bool) -> Div {
        self.item(73., b)
            .child(self.line(n, sub))
            .child(self.switch(i))
    }
    fn bubble(&self, w: f32) -> Div {
        row()
            .size(ui(w))
            .rounded(ui(15.))
            .justify_center()
            .bg(self.pad)
    }
    fn device(&self, h: usize, summary: bool) -> Button {
        act(DEV[h], Modal(1 + h))
            .h(ui(if summary { 78. } else { 73. }))
            .px(ui(if summary { 6. } else { 0. }))
            .gap(ui(13.))
            .when(h > 0, |d| d.border_t_1().border_color(self.line))
            .child(self.bubble(46.).child(self.logo(h, 27.)))
            .child(
                col()
                    .flex_1()
                    .gap(ui(3.))
                    .child(bold(DEV[h], if summary { 14. } else { 15. }))
                    .child(
                        row()
                            .gap(ui(5.))
                            .child(div().size(ui(6.)).rounded_full().bg(rgb(0x15996a)))
                            .child(txt(format!("{} · 已连接", HOSTS[h]), 12.).text_color(self.sub)),
                    ),
            )
            .child(
                self.icon(if h == 0 { "ethernet" } else { "wifi" }, 16.)
                    .text_color(self.sub),
            )
            .child(txt(if h == 0 { "有线" } else { "Wi-Fi" }, 12.).text_color(self.sub))
            .child(self.icon("right", 15.).text_color(self.sub))
    }
    pub fn ports(&self, i: usize, quick: bool) -> Div {
        let m = self.m;
        let s = m.screens[i];
        let height = if quick { 40. } else { 38. };
        if s.off || s.internal() || s.ports.contains(&None) {
            let mut r = row().h(ui(height)).justify_center();
            if s.off {
                return r.child(txt("已软关闭", 13.));
            }
            if s.internal() && quick {
                return r;
            }
            r = r.child(self.logo(s.host, 20.)).child(bold(s.port(), 13.));
            return r;
        }
        let selected = m.pending[i].unwrap_or(s.host);
        let order = if m.reversed[i] { [0, 1] } else { [1, 0] };
        self.track()
            .h(ui(height))
            .children(order.into_iter().map(|h| {
                self.segment(
                    &format!("ports-{i}"),
                    &format!("input{i}-{h}"),
                    BeginInput(i, h, quick),
                    h == selected,
                )
                .gap(ui(6.))
                .child(self.logo(h, 20.).text_color(if h == selected {
                    self.ink
                } else {
                    self.sub
                }))
                .child(
                    txt(s.ports[h].unwrap(), if quick { 13. } else { 12. })
                        .font_weight(FontWeight::MEDIUM),
                )
            }))
    }
    fn meter(&self, i: usize) -> Div {
        let s = self.m.screens[i];
        row()
            .gap(ui(10.))
            .h(ui(24.))
            .when(s.off, |d| d.opacity(0.4))
            .child(self.icon("sun", 18.))
            .child(
                self.slider(["m0", "m1", "m2", "m3", "m4"][i], s.light, move |v| {
                    ScreenLight(i, v)
                }),
            )
            .child(bold(format!("{}%", s.light), 13.).w(ui(35.)).text_right())
    }
    fn panorama(&self) -> Div {
        let m = self.m;
        let mut order: Vec<_> = (0..m.screens.len())
            .filter(|&i| m.screens[i].ports[m.host].is_some())
            .collect();
        order.sort_by_key(|&i| (m.screens[i].internal(), 600 * i as i32 + m.offsets[i].0));
        let count = order.len();
        let head = row()
            .h(ui(36.))
            .child(bold("本机显示器", 17.))
            .child(self.count(count))
            .child(div().flex_1())
            .child(self.pill("屏幕排列", Page(2), "layout"))
            .child(
                self.btn("cal", Action::Window(RULERS), "", "校准屏幕", true)
                    .h(ui(36.)),
            );
        let mut wall = self.sheet().pb(ui(25.)).child(head);
        let line = || row().gap_0().mt(ui(18.)).items_stretch().justify_center();
        let mut displays = line();
        for (index, i) in order.into_iter().enumerate() {
            let j = index % 3;
            let s = m.screens[i];
            let id = format!("stand{i}");
            let machine = act(s.name, Select(s.id))
                .on_click(|_, _, _| dispatch(Page(1)))
                .h(ui(157.))
                .child(self.monitor(s, if s.internal() { 190. } else { 211. }));
            let power = self
                .btn(&format!("power{i}"), ScreenPower(i), "power", "", false)
                .absolute()
                .right_0()
                .top_0()
                .size(ui(32.))
                .p_0()
                .bg(self.face)
                .opacity(if s.off { 1. } else { 0. })
                .group_hover(id.clone(), |d| d.opacity(1.))
                .focus_visible(|d| d.opacity(1.));
            displays = displays.child(
                col()
                    .w(relative(1. / 3.))
                    .flex_none()
                    .pl(ui([4., 19., 33.][j]))
                    .pr(ui([32., 18., 4.][j]))
                    .when(j > 0, |d| d.border_l_1().border_color(self.line))
                    .child(
                        row()
                            .group(id)
                            .relative()
                            .justify_center()
                            .child(machine)
                            .child(power),
                    )
                    .child(
                        act(&format!("label{i}"), Select(s.id))
                            .on_click(|_, _, _| dispatch(Page(1)))
                            .mt(ui(14.))
                            .h(ui(26.))
                            .child(bold(s.label(), 15.)),
                    )
                    .child(txt(s.spec(), 12.).text_center().text_color(self.sub))
                    .child(div().mt(ui(17.)).child(self.ports(i, false)))
                    .child(div().mt(ui(17.)).child(self.meter(i))),
            );
            if j == 2 || index + 1 == count {
                wall = wall.child(displays);
                displays = line();
            }
        }
        wall
    }
    fn overview(&self, width: f32, height: f32) -> Div {
        if let Some(view) = live::with(|s| self.live_workbench(s, width, height)) {
            return view;
        }
        let title = |s: &str, i, n: &str| {
            row()
                .justify_between()
                .h(ui(32.))
                .mb(ui(5.))
                .child(bold(s.to_owned(), 17.))
                .child(self.jump(i, n))
        };
        let devices = self
            .sheet()
            .pb(ui(13.))
            .flex_1()
            .child(title("已连接设备", 3, "管理设备"))
            .child(live::peers(|c| self.peer_summary(c)).unwrap_or_else(|| {
                col()
                    .child(self.device(0, true))
                    .child(self.device(1, true))
            }));
        let mut audio = self
            .sheet()
            .pb(ui(13.))
            .flex_1()
            .child(title("音频路由", 7, "混音器"));
        let mix = live::audio::mixer();
        let mut count = 0;
        for (i, r) in self.m.routes[0].iter().copied().enumerate() {
            if r == 0 {
                continue;
            }
            if count == 2 {
                break;
            }
            let track = mix.as_ref().and_then(|a| a.outputs.get(i));
            let name = track
                .map(|t| t.name.as_str())
                .unwrap_or_else(|| NAMES.get(i).copied().unwrap_or(""));
            let gain = if track.is_some_and(|t| t.muted) {
                0
            } else {
                self.m.gains[0][i]
            };
            audio = audio.child(
                act(&format!("audio-{i}"), Page(7))
                    .h(ui(78.))
                    .px(ui(6.))
                    .gap(ui(13.))
                    .when(count > 0, |d| d.border_t_1().border_color(self.line))
                    .child(self.bubble(46.).child(self.icon(
                        track.map(|t| t.icon.as_str()).unwrap_or_else(|| {
                            ["ear", "speaker", "monitor", "laptop", "ear"]
                                .get(i)
                                .copied()
                                .unwrap_or("speaker")
                        }),
                        23.,
                    )))
                    .child(
                        col()
                            .flex_1()
                            .gap(ui(3.))
                            .child(bold(name.to_owned(), 14.).truncate())
                            .child(
                                txt(
                                    format!(
                                        "{} · {}",
                                        ["", "Windows", "Mac", "Windows + Mac"][r as usize],
                                        if gain == 0 { "静音" } else { "播放中" }
                                    ),
                                    12.,
                                )
                                .text_color(self.sub),
                            ),
                    )
                    .child(self.wave(gain > 0))
                    .child(bold(format!("{gain}%"), 13.)),
            );
            count += 1;
        }
        if count == 0 {
            audio = audio.child(self.jump(7, "暂无音频路由"))
        }
        col().gap(ui(16.)).child(self.panorama()).child(
            row()
                .items_stretch()
                .gap(ui(16.))
                .child(devices)
                .child(audio),
        )
    }
    fn manage(&self, width: f32) -> Div {
        if let Some(view) = live::with(|s| self.live_manage(s, width)) {
            return view;
        }
        let m = self.m;
        let s = m.current();
        let i = s.id as usize;
        let chooser = row()
            .gap(ui(8.))
            .children(m.screens.iter().enumerate().map(|(j, t)| {
                act(t.name, Select(t.id))
                    .flex_1()
                    .flex_col()
                    .gap(ui(10.))
                    .h(ui(128.))
                    .rounded(ui(16.))
                    .border_1()
                    .border_color(if i == j { self.ink } else { self.face })
                    .when(i == j, |d| d.bg(self.pad))
                    .child(self.monitor(*t, if j > 2 { 84. } else { 102. }))
                    .child(bold(t.label(), 13.))
            }));
        let ctrl = self
            .sheet()
            .child(
                row()
                    .h(ui(34.))
                    .child(bold(s.label(), 20.))
                    .child(
                        act("rename", Modal(30))
                            .size(ui(28.))
                            .child(self.icon("pencil", 16.)),
                    )
                    .child(div().flex_1())
                    .child(self.pill(m.power_label(), ScreenPower(i), "power")),
            )
            .child(
                self.item(56., false)
                    .mt(ui(10.))
                    .justify_between()
                    .child(txt(
                        if s.internal() {
                            "所属设备"
                        } else {
                            "信号源"
                        },
                        14.,
                    ))
                    .child(div().w(ui(380.)).child(self.ports(i, false))),
            )
            .child(
                self.item(56., true)
                    .justify_between()
                    .child(txt("亮度", 14.))
                    .child(div().w(ui(380.)).child(self.meter(i))),
            );
        let mut info = self.group("显示器信息").flex_1().gap_0();
        for (j, (k, v)) in [
            ("分辨率", s.res.to_owned()),
            ("刷新率", format!("{} Hz", s.hz)),
            ("物理尺寸", format!("{} × {} mm", SIZE[i].0, SIZE[i].1)),
        ]
        .into_iter()
        .enumerate()
        {
            info = info.child(
                self.item(48., j > 0)
                    .when(j == 0, |d| d.mt(ui(8.)))
                    .justify_between()
                    .child(txt(k, 14.).text_color(self.sub))
                    .child(bold(v, 14.)),
            )
        }
        let mut map = self
            .group(if s.internal() {
                "内置屏幕"
            } else {
                "信号源映射"
            })
            .flex_1()
            .min_h(ui(217.));
        for h in if m.reversed[i] { [0, 1] } else { [1, 0] } {
            if let Some(port) = s.ports[h] {
                map = map.child(
                    self.item(48., false)
                        .child(
                            txt(if s.internal() { "所属设备" } else { port }, 13.)
                                .text_color(self.sub),
                        )
                        .when(s.host == h && !s.off && !s.internal(), |d| {
                            d.child(div().size(ui(6.)).rounded_full().bg(rgb(0x15996a)))
                        })
                        .child(div().flex_1())
                        .child(self.logo(h, 20.))
                        .when_else(
                            s.internal(),
                            |d| d.child(HOSTS[h]),
                            |d| {
                                d.child(
                                    self.pill(HOSTS[h], Modal(40 + h), "")
                                        .child(self.icon("swap", 13.)),
                                )
                            },
                        ),
                );
            }
        }
        map = map.child(
            txt(
                if s.internal() {
                    "内置屏幕由所属设备直接驱动。"
                } else if s.ports.contains(&None) {
                    "仅连接一个信号源。"
                } else {
                    "更换设备时，两个接口的归属将互换。"
                },
                12.,
            )
            .mt(ui(12.))
            .text_color(self.sub),
        );
        col()
            .gap(ui(16.))
            .child(self.card().p(ui(14.)).child(chooser))
            .child(ctrl)
            .child(row().gap(ui(16.)).items_stretch().child(info).child(map))
    }
    // The swatch follows the sample's palette, contrast and relief depth. When
    // the app is in soft mode a static tint illustrates the other theme without
    // requesting a glass pass from Metal or D3D11.
    fn theme_swatch(&self, active_soft: bool, illustrated: bool) -> Div {
        let soft = self.m.soft;
        let static_glass = active_soft && !soft;
        let tile: Hsla = if static_glass {
            self.face
                .opacity(if self.comfort.opaque || self.comfort.contrast {
                    1.
                } else {
                    0.86
                })
                .into()
        } else {
            self.surface(if soft {
                Finish::Control
            } else {
                Finish::Popover
            })
        };
        let knob = if static_glass {
            rgb(0xffffff).into()
        } else {
            self.handle_material(false)
        };
        let (w, h, track_height) = if soft { (20., 20., 8.) } else { (28., 18., 5.) };
        let rail = div()
            .flex_1()
            .h(ui(track_height))
            .rounded_full()
            .bg(if soft {
                self.pad
            } else if self.m.dark {
                rgb(0x525c5c)
            } else {
                rgb(0xcdd5d4)
            })
            .shadow(self.shadow(true))
            .child(
                div()
                    .h_full()
                    .w(relative(0.66))
                    .rounded_full()
                    .bg(self.jade)
                    .relative()
                    .child(
                        div()
                            .absolute()
                            .top(ui((track_height - h) * 0.5))
                            .right(ui(-w * 0.5))
                            .w(ui(w))
                            .h(ui(h))
                            .rounded_full()
                            .bg(knob)
                            .when(self.comfort.contrast || (soft && self.m.depth == 0), |d| {
                                d.border_1().border_color(self.line)
                            })
                            .shadow(if soft {
                                self.shadow(false)
                            } else {
                                vec![shade(1., 5., 0x102c2436)]
                            }),
                    ),
            );
        row()
            .h(ui(if illustrated { 158. } else { 127. }))
            .w_full()
            .relative()
            .justify_center()
            .rounded(ui(if illustrated { 11. } else { 14. }))
            .overflow_hidden()
            .bg(self.bg)
            .when(illustrated, |d| {
                d.flex_col()
                    .gap(ui(12.))
                    .when(!soft, |d| d.child(self.backdrop(false)))
                    .child(
                        div()
                            .w(ui(108.))
                            .h(ui(61.))
                            .rounded(ui(5.))
                            .border(ui(3.))
                            .border_color(rgb(0x1a2022))
                            .overflow_hidden()
                            .shadow(vec![shade(3., 8., 0x0a172533)])
                            .child(art(11).size_full().object_fit(ObjectFit::Cover)),
                    )
            })
            .when(
                !illustrated && !soft && !self.comfort.opaque && !self.comfort.contrast,
                |d| {
                    d.child(
                        art(11)
                            .absolute()
                            .inset_0()
                            .size_full()
                            .rounded(ui(14.))
                            .object_fit(ObjectFit::Cover),
                    )
                },
            )
            .child(
                row()
                    .gap(ui(12.))
                    .rounded_full()
                    .w(ui(if illustrated { 202. } else { 218. }))
                    .max_w_full()
                    .h(ui(if illustrated { 38. } else { 55. }))
                    .px(ui(16.))
                    .bg(tile)
                    .border_1()
                    .border_color(self.line)
                    .shadow(self.shadow(false))
                    .child(self.icon("sun", 18.).text_color(self.accent))
                    .child(rail)
                    .child(self.icon("wave", 18.).text_color(self.sub)),
            )
    }

    fn themes(&self) -> Div {
        let m = self.m;
        let cards = row()
            .gap(ui(14.))
            .mt(ui(16.))
            .children([false, true].map(|soft| {
                let name = if soft {
                    "混合新拟态"
                } else {
                    "Liquid Glass"
                };
                let on = m.soft == soft;
                let sample = Kit::new(Model { soft, ..m });
                let choice = if m.soft {
                    self.pressable(act_plain(name, Soft(soft)), on)
                } else {
                    act(name, Soft(soft))
                };
                choice
                    .flex_1()
                    .flex_col()
                    .p(ui(10.))
                    .gap(ui(11.))
                    .h(ui(if self.liquid() { 216. } else { 185. }))
                    .min_w_0()
                    .rounded(ui(20.))
                    .bg(self.surface(if on {
                        Finish::Highlight
                    } else {
                        Finish::Control
                    }))
                    .border_1()
                    .border_color(if on { self.jade } else { self.line })
                    .child(sample.theme_swatch(m.soft, self.liquid()))
                    .child(
                        row()
                            .w_full()
                            .px(ui(5.))
                            .justify_between()
                            .child(bold(name, 14.).text_color(if on {
                                self.accent
                            } else {
                                self.ink
                            }))
                            .child(
                                row()
                                    .justify_center()
                                    .size(ui(18.))
                                    .rounded_full()
                                    .border_1()
                                    .border_color(if on { self.jade } else { self.sub })
                                    .when(on, |d| {
                                        d.bg(self.jade).child(
                                            icon("check", 12.).text_color(self.primary_ink()),
                                        )
                                    }),
                            ),
                    )
            }));
        let colors =
            self.track()
                .h(ui(39.))
                .w(ui(300.))
                .children(["浅色", "深色"].iter().enumerate().map(|(h, t)| {
                    self.segment("theme", t, Dark(h == 1), m.dark == (h == 1))
                        .child(self.icon(if h == 0 { "sun" } else { "moon" }, 17.))
                        .child(txt(*t, 13.))
                }));
        col()
            .gap(ui(16.))
            .child(self.group("内置主题").pb(ui(18.)).child(cards).when(
                !m.soft && self.comfort.opaque,
                |d| {
                    d.child(
                        txt("已按系统设置减少透明效果", 12.)
                            .mt(ui(12.))
                            .text_color(self.sub),
                    )
                },
            ))
            .child(
                self.sheet()
                    .child(
                        self.item(76., false)
                            .justify_between()
                            .child(bold("外观模式", 15.))
                            .child(colors),
                    )
                    .when(m.soft, |d| {
                        d.child(
                            self.item(76., true)
                                .child(self.line(
                                    "浮雕强度",
                                    if self.comfort.contrast {
                                        "高对比度已启用，暂不显示浮雕"
                                    } else {
                                        "调整按钮、旋钮和滑轨的阴影深浅"
                                    },
                                ))
                                .child(
                                    row()
                                        .w(ui(300.))
                                        .child(self.slider("depth", m.depth, Depth))
                                        .child(bold(format!("{}%", m.depth), 13.)),
                                ),
                        )
                    })
                    .child(
                        self.setting(
                            12,
                            "减少动态效果",
                            if self.comfort.still {
                                "系统已启用减少动态效果"
                            } else {
                                "停用控件过渡和抬升动效"
                            },
                            true,
                        )
                        .h(ui(76.)),
                    ),
            )
    }
    fn general(&self) -> Div {
        if let Some(d) = live::prefs(|p| self.system_settings(p)) {
            return d;
        }
        let m = self.m;
        let keys = self.group("快捷键").children(
            ["打开快捷面板", "切换显示器输入源", "锁定键鼠共享"]
                .iter()
                .enumerate()
                .map(|(i, n)| {
                    self.item(73., i > 0)
                        .justify_between()
                        .child(bold(*n, 15.))
                        .child(self.pill(&m.key_name(i), Modal(20 + i), ""))
                }),
        );
        col()
            .gap(ui(16.))
            .child(
                self.group("通用")
                    .child(self.setting(4, "登录时启动", "自动启动 MiDisplay 并驻留菜单栏", false))
                    .child(self.setting(6, "传输通知", "文件送达后显示提醒", true))
                    .child(self.setting(5, "自动检查更新", "定期检查可用版本", true)),
            )
            .child(keys)
            .child(
                self.group("系统与诊断")
                    .child(
                        self.item(73., false)
                            .justify_between()
                            .child(bold("设备控制和数据访问", 15.))
                            .child(txt("模拟已授权", 12.).text_color(self.sub)),
                    )
                    .child(
                        act("diagnose", Modal(23))
                            .h(ui(73.))
                            .border_t_1()
                            .border_color(self.line)
                            .justify_between()
                            .child("查看诊断摘要")
                            .child(self.icon("right", 16.)),
                    ),
            )
    }
    fn records(&self, files: bool) -> Div {
        if let Some(view) = live::peers(|c| self.peer_records(c, files)) {
            return view;
        }
        let m = self.m;
        let filter = self.track().h(ui(38.)).my(ui(15.)).children(
            ["全部", DEV[0], DEV[1]].iter().enumerate().map(|(i, n)| {
                self.segment(
                    "filter",
                    n,
                    Filter((i + 2) % 3),
                    m.peer.unwrap_or(2) == (i + 2) % 3,
                )
                .child(txt(*n, 13.))
            }),
        );
        let mut list = self
            .sheet()
            .child(row().h(ui(32.)).child(bold(
                if files {
                    "传输记录"
                } else {
                    "剪贴板历史"
                },
                17.,
            )))
            .child(filter);
        for (i, &name) in (if files {
            FILES.as_slice()
        } else {
            CLIPS.as_slice()
        })
        .iter()
        .enumerate()
        {
            let h = i % 2;
            if m.peer.is_some_and(|p| p != h) {
                continue;
            }
            let pause = m.status == 2;
            let sub = if files {
                [
                    if pause {
                        "已暂停 · 37%"
                    } else {
                        "接收中 · 37%"
                    },
                    "已发送 · 2.4 MB",
                    "已接收 · 860 KB",
                ][i]
            } else {
                ["刚刚", "5 分钟前", "12 分钟前", "25 分钟前"][i]
            };
            let current = files && i == 0;
            let action = if current {
                Status(if pause { 1 } else { 2 })
            } else if files {
                Modal(10 + i)
            } else {
                Copy(i)
            };
            let ic = if current {
                if pause { "play" } else { "pause" }
            } else if files {
                "folder"
            } else {
                "copy"
            };
            list = list.child(
                self.item(73., i > 0)
                    .child(
                        self.bubble(46.)
                            .child(self.icon(if files { "folder" } else { "text" }, 20.)),
                    )
                    .child(
                        self.line(name, &format!("{} · {sub}", DEV[h]))
                            .when(current, |d| {
                                d.child(
                                    div()
                                        .h(ui(4.))
                                        .rounded_full()
                                        .mt(ui(4.))
                                        .bg(self.line)
                                        .child(
                                            div()
                                                .rounded_full()
                                                .h_full()
                                                .bg(self.ink)
                                                .w(relative(0.37)),
                                        ),
                                )
                            }),
                    )
                    .child(self.btn(name, action, ic, "", false).size(ui(40.)).p_0()),
            );
        }
        col()
            .gap(ui(16.))
            .child(list)
            .child(self.sheet().child(if files {
                self.setting(10, "接收前确认", "收到新文件时询问是否接收", false)
            } else {
                self.setting(1, "剪贴板同步", "同步连接设备间复制的内容", false)
            }))
    }
    fn collaboration(&self) -> Div {
        if let Some(view) = live::peers(|c| self.peer_list(c)) {
            return view;
        }
        col()
            .gap(ui(16.))
            .child(
                self.sheet()
                    .child(
                        row()
                            .child(bold("已连接设备", 17.))
                            .child(self.count(2))
                            .child(div().flex_1())
                            .child(self.pill(
                                "重新扫描",
                                if live::enabled() {
                                    Device(live::Op::Refresh)
                                } else {
                                    Toast("已刷新 · 2 台电脑，3 台外接显示器")
                                },
                                "reset",
                            )),
                    )
                    .child(self.device(0, false))
                    .child(self.device(1, false)),
            )
            .child(
                self.group("共享功能")
                    .child(self.setting(0, "键鼠共享", "在相邻屏幕间移动指针", false))
                    .child(self.setting(1, "剪贴板同步", "两台电脑共享复制的内容", true))
                    .child(self.setting(2, "文件传输", "通过局域网发送和接收文件", true)),
            )
    }
    fn kvm(&self) -> Div {
        if let Some(view) = live::peers(|c| self.peer_keyboard(c)) {
            return view;
        }
        self.sheet()
            .child(
                row()
                    .justify_between()
                    .h(ui(32.))
                    .child(bold("跨设备控制", 17.))
                    .child(self.jump(2, "排列与校准")),
            )
            .child(
                row()
                    .h(ui(255.))
                    .rounded(ui(19.))
                    .bg(self.pad)
                    .my(ui(18.))
                    .gap(ui(44.))
                    .justify_center()
                    .child(self.monitor(self.m.screens[3], 202.))
                    .child(self.icon(
                        if self.m.on(0) && !self.m.on(3) {
                            "transfer"
                        } else {
                            "x"
                        },
                        32.,
                    ))
                    .child(self.monitor(self.m.screens[4], 202.)),
            )
            .child(self.setting(0, "启用键鼠共享", "将鼠标移至屏幕边缘以切换电脑", false))
            .child(self.setting(3, "锁定当前电脑", "暂时阻止指针跨越设备边界", true))
    }
    fn audio_page(&self) -> Div {
        if let Some(a) = live::audio::mixer() {
            let devices = self
                .group("音频设备")
                .children(a.hosts.iter().flatten().map(|h| {
                    self.detail_row(66., false)
                        .child(
                            self.bubble(46.)
                                .child(self.logo(usize::from(h.icon == "mac"), 27.)),
                        )
                        .child(self.detail_line(&h.name, &h.hint))
                }));
            let mut settings = self.group("音频设置");
            for (op, title, detail, on) in [
                (
                    "audio.aec",
                    "回声消除",
                    if a.processing {
                        "处理中"
                    } else {
                        "使用外放和麦克风时自动介入"
                    },
                    a.aec,
                ),
                (
                    "audio.keys",
                    "接管音量键",
                    if a.keys && !a.tap {
                        "需要设备控制和数据访问权限"
                    } else {
                        "控制当前音频路由"
                    },
                    a.keys,
                ),
                (
                    "audio.show",
                    "在托盘显示音频",
                    "打开快捷面板中的混音器",
                    a.visible,
                ),
            ] {
                settings = settings.child(
                    self.detail_row(66., true)
                        .child(self.detail_line(title, detail))
                        .child(self.live_switch(
                            op,
                            on,
                            Device(live::Op::Setting(0, op, u32::from(!on))),
                        )),
                );
            }
            settings = settings.child(
                self.detail_row(66., true)
                    .child(self.detail_line(
                        "虚拟麦克风",
                        if a.bridge.is_empty() {
                            "未检测到环回设备"
                        } else {
                            &a.bridge
                        },
                    ))
                    .child(self.pill(
                        "重扫",
                        Device(live::Op::Setting(0, "audio.rescan", 0)),
                        "reset",
                    )),
            );
            let mut editor = self.group("输出线路").child(
                txt(
                    format!(
                        "{} 台正在使用 · {} 台在线",
                        a.outputs.iter().filter(|o| o.bits != 0).count(),
                        a.outputs.len()
                    ),
                    12.,
                )
                .text_color(self.sub),
            );
            for o in &a.outputs {
                let subtitle = output_subtitle(o.bits, &o.hint);
                editor = editor.child(
                    self.detail_row(66., true)
                        .child(self.detail_line(&o.name, &subtitle))
                        .when(o.bits != 0, |r| {
                            r.child(self.btn(
                                &format!("disconnect-{}", o.id),
                                Device(live::Op::Setting(o.id, "audio.disconnect", 0)),
                                "",
                                "断开全部",
                                false,
                            ))
                        }),
                );
            }
            let master_sub = master_subtitle(a.master.volume, a.master.muted);
            let master = self
                .detail_row(66., true)
                .child(self.detail_line(&a.master.name, &master_sub));
            let sync_card = a.sync.as_ref().map(|sync| {
                let mode_label = match sync.mode.as_str() {
                    "bypass" => "直通",
                    "solo" => "Solo 零延迟",
                    "sync" => "Sync 跨端同步",
                    other if other.is_empty() => "未知模式",
                    other => other,
                };
                let backend_label = if sync.backend.is_empty() {
                    "未知后端"
                } else {
                    sync.backend.as_str()
                };
                let codec_label = match sync.codec.as_str() {
                    "pcm16" => "PCM16 无损",
                    "opus" => "Opus 5ms CELT",
                    "idle" => "空闲",
                    other if other.is_empty() => "空闲",
                    other => other,
                };
                let clock_detail = if sync.clock_synced {
                    let offset_ms = sync.clock_offset_us as f64 / 1000.0;
                    let offset_text = if offset_ms.abs() < 0.05 {
                        "±0.0 ms".to_owned()
                    } else {
                        format!("{offset_ms:+.1} ms")
                    };
                    let err_ms = (sync.sync_error_us as f64).abs() / 1000.0;
                    format!("时钟已锁定 · 偏移 {offset_text} · 同步误差 ±{err_ms:.1} ms")
                } else {
                    "未锁定".to_owned()
                };
                let calibrating = sync.calibration == "running";
                let cal_detail = match sync.calibration.as_str() {
                    "" | "idle" => "未校准".to_owned(),
                    "running" => "校准中…".to_owned(),
                    "failed" => "校准失败".to_owned(),
                    other => match other.strip_prefix("ok:") {
                        Some(offset) => format!("已校准 {offset}"),
                        None => other.to_owned(),
                    },
                };
                let target_id = a
                    .outputs
                    .iter()
                    .find(|o| o.active)
                    .or_else(|| a.outputs.first())
                    .map_or(0, |o| o.id);
                let cal_button = if calibrating {
                    row()
                        .h(ui(34.))
                        .px(ui(12.))
                        .rounded_full()
                        .bg(self.pad)
                        .opacity(0.56)
                        .text_color(self.sub)
                        .flex_none()
                        .child(txt("校准中…", 12.).font_weight(FontWeight::MEDIUM))
                        .into_any_element()
                } else {
                    self.pill(
                        "声学延迟校准",
                        Device(live::Op::Setting(target_id, "audio.calibrate", 0)),
                        "",
                    )
                    .flex_none()
                    .into_any_element()
                };
                self.group("同步状态")
                    .child(self.detail_row(60., false).child(
                        self.detail_line("运行模式", &format!("{mode_label} · {backend_label}")),
                    ))
                    .child(
                        self.detail_row(60., true)
                            .child(self.detail_line("编码与加密", codec_label))
                            .when(sync.secure, |r| {
                                r.child(
                                    row()
                                        .h(ui(22.))
                                        .px(ui(8.))
                                        .rounded_full()
                                        .bg(self.pad)
                                        .border_1()
                                        .border_color(self.line)
                                        .flex_none()
                                        .child(bold("AEAD 加密", 12.).text_color(self.ink)),
                                )
                            }),
                    )
                    .child(
                        col()
                            .gap(ui(3.))
                            .py(ui(12.))
                            .border_t_1()
                            .border_color(self.line)
                            .child(bold("时钟同步", 15.))
                            .child(
                                txt(clock_detail, 12.)
                                    .whitespace_normal()
                                    .text_color(self.sub),
                            ),
                    )
                    .child(
                        self.detail_row(66., true)
                            .child(self.detail_line("校准状态", &cal_detail))
                            .child(cal_button),
                    )
            });
            return row()
                .items_start()
                .gap(ui(16.))
                .child(self.audio_sized(true).min_w_0().flex_1())
                .child(
                    col()
                        .w(ui(351.))
                        .gap(ui(16.))
                        .child(devices.child(master))
                        .children(sync_card)
                        .child(settings)
                        .child(editor),
                );
        }
        let devices = self.group("音频设备").children((0..2).map(|i| {
            self.item(66., i > 0)
                .child(self.bubble(46.).child(self.logo(i, 27.)))
                .child(self.line(DEV[i], &format!("{} · 48 kHz", HOSTS[i])))
        }));
        let settings = self
            .group("音频设置")
            .child(
                self.setting(11, "回声消除", "使用外放和麦克风时自动介入", false)
                    .h(ui(66.)),
            )
            .child(
                self.item(66., true)
                    .justify_between()
                    .child(bold("监听延迟", 15.))
                    .child(
                        self.pill(["自动", "低延迟", "稳定优先"][self.m.latency], Modal(8), "")
                            .child(self.icon("swap", 13.)),
                    ),
            );
        row()
            .items_start()
            .gap(ui(16.))
            .child(self.audio_sized(true).flex_1())
            .child(
                col()
                    .w(ui(351.))
                    .gap(ui(16.))
                    .child(devices)
                    .child(settings),
            )
    }
    fn about(&self) -> Div {
        if let Some(d) = live::prefs(|p| self.system_about(p)) {
            return d;
        }
        self.sheet().child(row().h(ui(84.)).pl(ui(8.)).child(art(5).size(ui(34.))).child(bold("MiDisplay",20.))).child(txt("控制中心 · 内置主题预览",14.)).child(self.item(73.,false).child(self.line("模拟环境","2 台电脑、3 台外接显示器、2 块内置屏幕"))).child(div().text_size(ui(12.)).text_color(self.sub).child("本页面不会操作真实设备或修改系统配置。主题、明暗模式与浮雕强度保存在当前预览，设备模拟数据会在重启后重置。剪贴板页的复制按钮会复制所选示例文本。"))
    }
    fn layout(&self, width: f32, height: f32) -> Div {
        if let Some(d) = self.physical_layout((width - 44.).max(320.), height) {
            return d;
        }
        let m = self.m;
        let preview_topo = live::topology::preview_topology();
        if m.layout_tab == 1 {
            return self.topology_view(&preview_topo, false, (width - 52.).max(272.));
        }
        let head = row()
            .h(ui(34.))
            .gap(ui(8.))
            .child(bold("屏幕排列", 17.))
            .child(
                txt(
                    format!("{} 块屏幕", m.screens.iter().filter(|s| !s.off).count()),
                    12.,
                )
                .rounded_full()
                .bg(self.pad)
                .px_2(),
            )
            .child(div().flex_1())
            .child(
                self.pill("撤销", Undo, "reset")
                    .when(m.undo.is_none(), |d| d.opacity(0.36)),
            )
            .child(self.pill("识别屏幕", Modal(9), "monitor"))
            .child(
                self.btn("calibrate", Action::Window(RULERS), "", "校准屏幕", true)
                    .h(ui(32.)),
            );
        let z = m.zoom as f32 / 100.;
        let mut stage = div()
            .id("stage")
            .h(ui(505.))
            .bg(self.pad)
            .rounded(ui(19.))
            .relative()
            .overflow_hidden()
            .on_mouse_move(move |e, window, _| {
                if e.pressed_button == Some(MouseButton::Left)
                    && let Some((i, x, y)) = m.drag
                {
                    dispatch(Move(
                        i,
                        (((f32::from(e.position.x) / layout::scale(window)) - x as f32) / z) as i32,
                        (((f32::from(e.position.y) / layout::scale(window)) - y as f32) / z) as i32,
                    ))
                }
            })
            .on_mouse_up(MouseButton::Left, |_, _, _| dispatch(End))
            .on_mouse_up_out(MouseButton::Left, |_, _, _| dispatch(End));
        let mut dots = String::new();
        for y in 0..32 {
            for x in 0..51 {
                dots.push_str(&format!("M{} {}h1", 8 + 16 * x, 8 + 16 * y));
            }
        }
        stage=stage.child(svg().data(format!(r#"<svg xmlns="http://www.w3.org/2000/svg" width="804" height="505"><path d="{dots}" stroke="white" /></svg>"#).as_bytes()).text_color(self.sub.opacity(0.3)).absolute().size_full());
        for (i, s) in m.screens.iter().enumerate().filter(|(_, s)| !s.off) {
            let (x, y) = [(0, 0), (600, 0), (1200, 0), (122, 338), (745, 338)][i];
            let (w, h) = SIZE[i];
            let (dx, dy) = m.offsets[i];
            let scale = 0.43;
            let left = 0.5 + ((x as f32 - 870.) * scale + dx as f32) * z / 804.;
            let top = 0.5 + ((y as f32 - 280.) * scale + dy as f32) * z / 505.;
            stage = stage.child(
                act(s.name, Select(s.id))
                    .absolute()
                    .flex_col()
                    .gap(ui(2.))
                    .left(relative(left))
                    .top(relative(top))
                    .w(relative(w as f32 * scale * z / 804.))
                    .h(relative(h as f32 * scale * z / 505.))
                    .bg(self.face)
                    .rounded(ui(9.))
                    .border_1()
                    .border_color(self.sub.opacity(0.65))
                    .child(self.logo(s.host, 32.))
                    .child(bold(s.label(), 13.))
                    .on_mouse_down(MouseButton::Left, move |e, window, _| {
                        dispatch(Start(
                            i,
                            ((f32::from(e.position.x) / layout::scale(window)) - dx as f32 * z)
                                as i32,
                            ((f32::from(e.position.y) / layout::scale(window)) - dy as f32 * z)
                                as i32,
                        ))
                    })
                    .on_click(move |e, _, _| {
                        if e.click_count() == 2 {
                            dispatch(Page(1))
                        }
                    }),
            );
        }
        self.card()
            .p(ui(18.))
            .gap(ui(16.))
            .child(head)
            .child(stage.child(self.seams(z)))
            .child(
                row()
                    .h(ui(32.))
                    .justify_between()
                    .child(
                        txt("拖动屏幕调整位置，靠近边缘或中心线时自动吸附。", 12.)
                            .text_color(self.sub),
                    )
                    .child(
                        row()
                            .child(div().w(ui(14.)).h(ui(4.)).bg(rgb(0x34d399)))
                            .child(txt("可跨接缝", 12.)),
                    )
                    .child(
                        row()
                            .child(self.pill("−", Zoom(m.zoom - 10), ""))
                            .child(self.pill(
                                &if m.zoom == 100 {
                                    "适应画布".into()
                                } else {
                                    format!("{}%", m.zoom)
                                },
                                Zoom(100),
                                "",
                            ))
                            .child(self.pill("+", Zoom(m.zoom + 10), "")),
                    ),
            )
    }
    pub(crate) fn popup_edge(&self) -> Rgba {
        if self.liquid() { rgba(0) } else { self.line }
    }
    fn overlay_edge(&self) -> Rgba {
        if self.liquid() {
            rgba(0)
        } else if self.m.soft || self.comfort.opaque || self.comfort.contrast {
            self.line
        } else {
            rgba(if self.m.dark { 0xffffff24 } else { 0xffffffdb })
        }
    }
    pub fn notice_box(&self, floating: bool) -> Button {
        let banner = floating
            .then(|| live::prefs(|p| p.banner.clone()).flatten())
            .flatten();
        let i = banner.as_ref().map_or(self.m.notice, |b| b.kind.min(2));
        let page = banner.as_ref().map_or([6, 3, 1][i], |b| b.page);
        let ink = self.ink;
        let sub = self.sub;
        act_plain("open-notice", Page(page))
            .when_some(
                banner.as_ref().map(|b| b.screen).filter(|id| *id != 0),
                |d, id| d.on_click(move |_, _, _| dispatch(Device(live::Op::Select(id)))),
            )
            .relative()
            .justify_start()
            .w(ui(347.))
            .h(ui(77.))
            .pl(ui(14.))
            .pr(ui(32.))
            .gap(ui(13.))
            .bg(self.surface(Finish::Overlay))
            .when(self.liquid(), |b| {
                b.hover(|s| s.border_color(self.jade.opacity(0.5)))
                    .active(|s| s.bg(self.surface(Finish::Pressed)))
            })
            .when(self.m.soft, |b| {
                b.hover(|s| s.bg(self.surface(Finish::Pressed)))
                    .active(|s| s.bg(self.pad).shadow(self.shadow(true)))
            })
            .border_1()
            .border_color(self.overlay_edge())
            .rounded(ui(21.))
            .when(!cfg!(windows) || !floating, |d| d.shadow(self.floating()))
            .child(
                div()
                    .relative()
                    .size(ui(43.))
                    .child(art(5).size_full())
                    .child(
                        row()
                            .absolute()
                            .right(ui(-4.))
                            .bottom(ui(-3.))
                            .size(ui(21.))
                            .rounded_full()
                            .border_2()
                            .border_color(self.face)
                            .bg(if i == 2 { rgb(0xae4836) } else { self.accent })
                            .justify_center()
                            .child(icon(["folder", "link", "monitor"][i], 12.).text_color(
                                if i == 2 {
                                    rgb(0xffffff)
                                } else {
                                    self.primary_ink()
                                },
                            )),
                    ),
            )
            .child(
                col()
                    .min_w_0()
                    .flex_1()
                    .gap(ui(3.))
                    .child(
                        bold(
                            banner.as_ref().map_or_else(
                                || ["已收到文件", "设计主机已连接", "信号源切换失败"][i].to_owned(),
                                |b| b.title.clone(),
                            ),
                            14.,
                        )
                        .truncate()
                        .text_color(ink),
                    )
                    .child(
                        txt(
                            banner.as_ref().map_or_else(
                                || {
                                    [
                                        "会议记录.pdf · 来自办公笔记本",
                                        "Windows · 有线连接",
                                        "4K 主屏 · 已保留原信号源",
                                    ][i]
                                        .to_owned()
                                },
                                |b| b.detail.clone(),
                            ),
                            12.,
                        )
                        .text_color(sub)
                        .truncate(),
                    ),
            )
            .child(
                row()
                    .id("dismiss-notice")
                    .absolute()
                    .top(ui(8.))
                    .right(ui(7.))
                    .size(ui(23.))
                    .rounded_full()
                    .justify_center()
                    .when_else(
                        self.m.soft,
                        |b| self.pressable(b.bg(self.surface(Finish::Control)), false),
                        |b| b.hover(|d| d.bg(self.line)),
                    )
                    .child(icon("x", 14.).text_color(sub))
                    .on_click(move |_, _, cx| {
                        cx.stop_propagation();
                        if floating {
                            md_request(17, 0);
                        } else {
                            dispatch(DismissNotice)
                        }
                    }),
            )
    }
    pub fn indicator(&self, hardware: bool) -> Div {
        let reading = hardware.then(live::hud).flatten();
        let m = self.m;
        let s = m.current();
        let level = hardware
            .then(|| live::prefs(|p| p.level.clone()).flatten())
            .flatten();
        let state = if let Some(l) = &level {
            resolve_hud_level_state(l)
        } else {
            let vol = m.volume_hud && reading.is_none();
            let muted = m.muted;
            let progress = if vol {
                if muted { 0 } else { m.volume.min(100) }
            } else {
                reading.as_ref().map_or(s.light, |r| r.1).min(100)
            };
            let icon = if vol {
                if muted { "silent" } else { "sound" }
            } else {
                "sun"
            };
            let label = if vol {
                live::audio::mixer()
                    .and_then(|a| a.list(m.mic).get(m.endpoint).map(|t| t.name.clone()))
                    .unwrap_or_else(|| NAMES.get(m.endpoint).copied().unwrap_or("音量").to_owned())
            } else {
                reading.map_or_else(|| s.label(), |r| r.0)
            };
            let readout = if vol && muted {
                "静音".to_owned()
            } else {
                format!("{progress}%")
            };
            HudIndicatorState {
                icon,
                label,
                detail: None,
                readout,
                progress,
            }
        };
        let has_detail = state.detail.is_some();
        row()
            .w(ui(HUD_WIDTH))
            .h(ui(HUD_HEIGHT))
            .pl(ui(13.))
            .pr(ui(22.))
            .gap(ui(14.))
            .rounded_full()
            .bg(self.surface(Finish::Overlay))
            .border_1()
            .border_color(self.overlay_edge())
            .when(!cfg!(windows) || !hardware, |d| d.shadow(self.floating()))
            .child(
                self.bubble(42.)
                    .bg(self.surface(Finish::Highlight))
                    .rounded_full()
                    .child(icon(state.icon, 21.).text_color(self.accent)),
            )
            .child(
                col()
                    .flex_1()
                    .gap(ui(if has_detail { 4. } else { 8. }))
                    .child(
                        row()
                            .justify_between()
                            .gap(ui(6.))
                            .child(
                                col()
                                    .min_w_0()
                                    .flex_1()
                                    .gap(ui(1.))
                                    .child(
                                        bold(state.label, 13.)
                                            .max_w(ui(HUD_LABEL_MAX_WIDTH))
                                            .truncate(),
                                    )
                                    .when_some(state.detail, |d, sub_text| {
                                        d.child(
                                            txt(sub_text, 11.)
                                                .text_color(self.sub)
                                                .max_w(ui(HUD_LABEL_MAX_WIDTH))
                                                .truncate(),
                                        )
                                    }),
                            )
                            .child(bold(state.readout, 14.)),
                    )
                    .child(
                        div()
                            .rounded_full()
                            .bg(if m.soft || self.comfort.opaque {
                                self.line
                            } else {
                                rgba(if m.dark { 0xffffff30 } else { 0x171e2b28 })
                            })
                            .h(ui(6.))
                            .child(
                                div()
                                    .rounded_full()
                                    .bg(self.jade)
                                    .w(relative(state.progress as f32 / 100.))
                                    .h_full(),
                            ),
                    ),
            )
    }
    fn preview_wallpaper(&self) -> Img {
        if self.liquid() {
            img(wallpaper::background()).object_fit(ObjectFit::Fill)
        } else {
            art(11).object_fit(ObjectFit::Cover)
        }
        .absolute()
        .inset_0()
        .size_full()
    }
    fn notices(&self, height: f32) -> Div {
        let m = self.m;
        let i = m.selected as usize;
        let stage = col()
            .h(ui(if self.liquid() {
                (height * 0.30).clamp(198., 315.)
            } else {
                339.
            }))
            .relative()
            .rounded(ui(if self.liquid() { 19. } else { 24. }))
            .overflow_hidden()
            .justify_between()
            .p(ui(16.))
            .child(
                self.preview_wallpaper()
                    .when(self.liquid(), |image| image.rounded(ui(19.))),
            )
            .child(
                row()
                    .justify_between()
                    .items_start()
                    .child(self.btn("expand", Modal(90), "expand", "全屏预览", !self.liquid()))
                    .when(!m.dismissed, |d| d.child(self.notice_box(false))),
            )
            .child(
                row()
                    .justify_center()
                    .mb(ui(10.))
                    .child(self.indicator(false)),
            );
        let notice = self
            .sheet()
            .flex_1()
            .h(ui(297.))
            .justify_between()
            .child(
                row()
                    .justify_between()
                    .child(bold("桌面通知", 17.))
                    .child(self.pill(
                        "发送测试",
                        if live::enabled() {
                            preferences::pref("pref.test", 0)
                        } else {
                            Action::Window(NOTICE)
                        },
                        "bell",
                    )),
            )
            .child(
                self.track().h(ui(38.)).children(
                    ["文件送达", "设备连接", "切换失败"]
                        .into_iter()
                        .enumerate()
                        .map(|(j, n)| {
                            self.segment("notice", n, Notice(j), j == m.notice)
                                .child(txt(n, 12.))
                        }),
                ),
            )
            .child(
                txt(
                    [
                        "文件送达后，点击通知查看传输记录。",
                        "设备连接后，点击通知查看连接方式和设备详情。",
                        "切换失败时保留原信号源，点击通知检查接口映射。",
                    ][m.notice],
                    12.,
                )
                .text_color(self.sub),
            )
            .child(self.setting(6, "文件送达通知", "", false).h(ui(46.)))
            .child(self.setting(7, "设备连接通知", "", true).h(ui(49.)));
        let hud = self
            .sheet()
            .flex_1()
            .h(ui(297.))
            .justify_between()
            .child(
                row()
                    .justify_between()
                    .child(bold("亮度与音量", 17.))
                    .child(self.pill(
                        "播放预览",
                        if live::enabled() {
                            preferences::pref("pref.preview", 0)
                        } else {
                            Action::Window(HUD)
                        },
                        "",
                    )),
            )
            .child(
                row()
                    .child(
                        self.keycap("light", ScreenLight(i, m.current().light))
                            .rounded(ui(10.))
                            .px(ui(6.))
                            .h(ui(28.))
                            .child(self.icon("sun", 17.))
                            .child(bold("亮度", 13.)),
                    )
                    .child(self.slider("tune", m.current().light, move |v| ScreenLight(i, v)))
                    .child(bold(format!("{}%", m.current().light), 13.)),
            )
            .child(
                row()
                    .child(
                        self.keycap("mute", Mute)
                            .rounded(ui(10.))
                            .px(ui(6.))
                            .h(ui(28.))
                            .child(self.icon(if m.muted { "silent" } else { "sound" }, 17.))
                            .child(bold("音量", 13.)),
                    )
                    .child(self.slider("vol", m.volume, Volume))
                    .child(bold(format!("{}%", m.volume), 13.)),
            )
            .child(txt("拖动滑块预览，点击喇叭切换静音。", 12.).text_color(self.sub))
            .child(self.setting(9, "调节时显示浮层", "", true).h(ui(49.)));
        col()
            .gap(ui(16.))
            .child(stage)
            .child(row().gap(ui(16.)).child(notice).child(hud))
    }
    fn identify(&self, width: f32) -> Div {
        let m = self.m;
        let i = m.focus_screen;
        let s = m.screens[i];
        let plaque = || {
            col()
                .bg(self.surface(Finish::Badge))
                .border_1()
                .border_color(rgba(0xffffff35))
                .shadow(self.floating())
        };
        col()
            .absolute()
            .inset_0()
            .size_full()
            .items_center()
            .justify_center()
            .occlude()
            .bg(rgb(0x393c43))
            .text_color(rgb(0xffffff))
            .child(
                div()
                    .absolute()
                    .size_full()
                    .opacity(0.64)
                    .child(art(i).size_full().object_fit(ObjectFit::Cover))
                    .on_mouse_down(MouseButton::Left, |_, _, _| dispatch(Modal(0))),
            )
            .child(
                plaque()
                    .rounded(ui(36.))
                    .items_center()
                    .gap(ui(10.))
                    .px(ui(56.))
                    .py(ui(36.))
                    .child(logo(s.host, 60.).text_color(rgb(0xffffff)))
                    .child(bold(s.label(), (width * 0.04).clamp(22., 56.)))
                    .child(
                        txt(format!("{} · {}", HOSTS[s.host], s.spec()), 16.)
                            .text_color(rgb(0xdddddd)),
                    ),
            )
            .child(
                plaque()
                    .absolute()
                    .bottom(relative(0.06))
                    .rounded(ui(28.))
                    .p(ui(6.))
                    .flex_row()
                    .gap(ui(3.))
                    .children(
                        m.screens
                            .iter()
                            .enumerate()
                            .filter(|(_, s)| !s.off)
                            .map(|(j, t)| {
                                act(&format!("identify{j}"), Identify(j))
                                    .px(ui(14.))
                                    .h(ui(36.))
                                    .rounded_full()
                                    .when(i == j, |d| d.bg(rgb(0xffffff)).text_color(rgb(0x18191d)))
                                    .child(txt(t.label(), 13.).max_w(ui(130.)).truncate())
                            }),
                    )
                    .child(
                        act("exit-identify", Modal(0))
                            .w(ui(42.))
                            .h(ui(36.))
                            .child(icon("x", 16.).text_color(rgb(0xffffff))),
                    ),
            )
    }
    fn dialog(&self) -> Div {
        let m = self.m;
        let n = m.modal;
        let mut content = col()
            .bg(self.surface(Finish::Popover))
            .border_1()
            .border_color(self.popup_edge())
            .rounded(ui(28.))
            .p(ui(20.))
            .gap(ui(12.))
            .w(ui(438.))
            .shadow(self.floating())
            .on_mouse_down_out(|_, _, _| dispatch(Modal(0)));
        let title = match n {
            1 | 2 => DEV[n - 1],
            8 => "监听延迟",

            11 | 12 => "文件详情",
            20..=22 => "录制快捷键",
            23 => "诊断摘要",
            30 => "重命名显示器",
            40 | 41 => "信号源映射",
            50..=54 => "软关闭屏幕？",
            _ => "MiDisplay",
        };
        content = content.child(
            row().justify_between().child(bold(title, 18.)).child(
                self.btn("cancel", Modal(0), "x", "", false)
                    .size(ui(32.))
                    .p_0(),
            ),
        );
        match n {
            1 | 2 => {
                let h = n - 1;
                content = content.child(row().child(self.logo(h, 23.)).child(if h == 0 {
                    "Windows · 有线"
                } else {
                    "Mac · Wi-Fi"
                }));
                for s in m.screens.iter().filter(|s| s.ports[h].is_some()) {
                    content = content.child(
                        act(s.name, Select(s.id))
                            .on_click(|_, _, _| dispatch(Page(1)))
                            .h(ui(42.))
                            .justify_start()
                            .child(self.icon("monitor", 18.))
                            .child(s.label())
                            .child(div().flex_1())
                            .child(s.ports[h].unwrap()),
                    )
                }
                for i in [5, 6] {
                    content = content.child(
                        self.btn(NAV[i].1, Filter(h), NAV[i].0, NAV[i].1, false)
                            .on_click(move |_, _, _| dispatch(Page(i))),
                    )
                }
            }
            8 => {
                for (i, v) in ["自动", "低延迟", "稳定优先"].into_iter().enumerate() {
                    content = content.child(self.btn(v, Latency(i), "", v, m.latency == i))
                }
            }
            30 => {
                content = content.child(
                    row()
                        .h(ui(40.))
                        .gap(ui(10.))
                        .child(
                            row()
                                .flex_1()
                                .h_full()
                                .rounded(ui(12.))
                                .bg(self.pad)
                                .shadow(self.shadow(true))
                                .px(ui(14.))
                                .when(cfg!(not(target_os = "macos")), |d| {
                                    d.child(txt(m.current().label(), 14.))
                                }),
                        )
                        .child(self.btn("save-name", SaveName, "", "保存", true).w(ui(72.))),
                );
            }
            11 | 12 => {
                content = content.child(FILES[n - 10]).child(if n == 11 {
                    "已发送 · 2.4 MB"
                } else {
                    "已接收 · 860 KB"
                })
            }
            20..=22 => content = content.child("按下新的组合键，按 Esc 取消。"),
            23 => content = content.child("2 台电脑 · 5 块屏幕 · 设备控制和数据访问已授权"),
            40 | 41 => {
                for (h, host) in HOSTS.iter().enumerate() {
                    content = content.child(
                        self.btn(
                            host,
                            if h == n - 40 { Modal(0) } else { Map(h) },
                            "",
                            host,
                            h == n - 40,
                        )
                        .child(self.logo(h, 20.).text_color(if h == n - 40 {
                            self.primary_ink()
                        } else {
                            self.ink
                        })),
                    )
                }
            }
            50..=54 => {
                content = content
                    .child(m.screens[n - 50].name)
                    .child("可在屏幕管理中重新唤醒。")
                    .child(self.btn("confirm", ScreenPower(n - 50), "power", "确认关闭", true))
            }
            _ => {}
        }
        row()
            .absolute()
            .inset_0()
            .size_full()
            .bg(rgba(0x10111828))
            .justify_center()
            .occlude()
            .child(content)
    }
    #[cfg(windows)]
    fn caption_buttons(&self, maximized: bool) -> Div {
        use WindowControlArea::{Close, Max, Min};
        let zoom = if maximized { "win-restore" } else { "win-max" };
        let ink = self.ink;
        row()
            .gap_0()
            .flex_none()
            .child(div().w(ui(1.)).h(ui(22.)).mx(ui(12.)).bg(ink.opacity(0.16)))
            .children(
                [("minus", Min), (zoom, Max), ("win-close", Close)]
                    .into_iter()
                    .map(|(symbol, area)| {
                        // GPUI maps these regions to native non-client hit tests on Windows.
                        row()
                            .id(symbol)
                            .window_control_area(area)
                            .w(ui(42.))
                            .h(ui(38.))
                            .justify_center()
                            .rounded(ui(11.))
                            .text_color(ink)
                            .when_else(
                                self.m.soft,
                                |b| {
                                    b.hover(|d| d.bg(self.face).shadow(self.shadow(false)))
                                        .active(|d| d.bg(self.pad).shadow(self.shadow(true)))
                                },
                                |b| {
                                    b.hover(move |d| {
                                        if symbol == "win-close" {
                                            d.bg(ink.opacity(0.18))
                                        } else {
                                            d.bg(ink.opacity(0.09))
                                        }
                                    })
                                },
                            )
                            .child(self.icon(symbol, 18.))
                    }),
            )
    }

    pub fn center(&self, window: &gpui::Window) -> Div {
        let width = f32::from(window.viewport_size().width) / layout::scale(window);
        let m = self.m;
        self.shell(window, width)
            .when(m.modal == 9, |d| d.child(self.identify(width)))
            .when(m.modal > 0 && m.modal != 90 && m.modal != 9, |d| {
                d.child(self.dialog())
            })
            .when(m.modal == 90, |d| {
                d.child(
                    col()
                        .id("full-demo")
                        .absolute()
                        .inset_0()
                        .size_full()
                        .occlude()
                        .justify_between()
                        .bg(self.bg)
                        .p_8()
                        .on_scroll(|e, _, cx| {
                            let d = if e.modifiers.shift { 10 } else { 1 };
                            dispatch(Step(if e.delta.pixel_delta(px(10.)).y > px(0.) {
                                d
                            } else {
                                -d
                            }));
                            cx.stop_propagation()
                        })
                        .child(self.preview_wallpaper())
                        .child(
                            row()
                                .items_start()
                                .child(self.btn("close-full", Modal(0), "expand", "退出全屏", true))
                                .child(self.btn(
                                    "cycle",
                                    Notice((m.notice + 1) % 3),
                                    "bell",
                                    "切换通知",
                                    true,
                                ))
                                .child(self.btn(
                                    "demo-light",
                                    ScreenLight(m.selected as usize, m.current().light),
                                    "sun",
                                    "亮度",
                                    true,
                                ))
                                .child(self.btn(
                                    "demo-sound",
                                    Volume(m.volume),
                                    "sound",
                                    "音量",
                                    true,
                                ))
                                .child(div().flex_1())
                                .when(!m.dismissed, |d| d.child(self.notice_box(false))),
                        )
                        .child(
                            col()
                                .items_center()
                                .gap_4()
                                .child(self.indicator(false))
                                .child(
                                    txt("滚轮或方向键调节 · Shift 加速 · Esc 退出", 13.)
                                        .text_color(rgb(0xffffff))
                                        .bg(self.surface(Finish::Badge))
                                        .rounded_full()
                                        .py_2()
                                        .px_4(),
                                ),
                        ),
                )
            })
            .when(!m.toast.is_empty(), |d| {
                d.child(
                    row()
                        .absolute()
                        .bottom(ui(25.))
                        .w_full()
                        .justify_center()
                        .child(
                            txt(m.toast, 13.)
                                .rounded_full()
                                .px_5()
                                .py_3()
                                .bg(self.surface(Finish::Badge))
                                .text_color(rgb(0xffffff))
                                .shadow(self.floating()),
                        ),
                )
            })
    }
}

#[derive(Debug, PartialEq, Eq)]
struct HudIndicatorState {
    icon: &'static str,
    label: String,
    detail: Option<String>,
    readout: String,
    progress: u32,
}

fn resolve_hud_level_state(level: &preferences::Level) -> HudIndicatorState {
    let progress = if level.muted { 0 } else { level.value.min(100) };
    let icon = if level.volume {
        if level.muted { "silent" } else { "sound" }
    } else {
        "sun"
    };
    let readout = if level.volume && level.muted {
        "静音".to_owned()
    } else {
        format!("{progress}%")
    };
    let detail = level
        .detail
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .map(ToOwned::to_owned);
    HudIndicatorState {
        icon,
        label: level.label.clone(),
        detail,
        readout,
        progress,
    }
}

fn master_subtitle(volume: u32, muted: bool) -> String {
    if muted {
        format!("已静音 · {volume}%")
    } else {
        format!("{volume}%")
    }
}

fn output_subtitle(bits: u32, hint: &str) -> String {
    if bits == 0 {
        if hint.is_empty() {
            "未使用".to_owned()
        } else {
            format!("未使用 · {hint}")
        }
    } else {
        hint.to_owned()
    }
}

#[cfg(test)]
mod tests {
    use super::{
        HUD_HEIGHT, HUD_LABEL_MAX_WIDTH, HUD_WIDTH, HudIndicatorState, master_subtitle,
        output_subtitle, preferences::Level, resolve_hud_level_state,
    };

    #[test]
    fn hud_label_max_width_matches_widened_capsule_budget() {
        assert_eq!(HUD_WIDTH, 356.);
        assert_eq!(HUD_HEIGHT, 68.);
        assert_eq!(HUD_LABEL_MAX_WIDTH, 212.);
        let usable_right = HUD_WIDTH - 13. - 42. - 14. - 22.;
        assert_eq!(usable_right, 265.);
        assert!(HUD_LABEL_MAX_WIDTH + 6. + 45. <= usable_right);
    }

    #[test]
    fn resolve_hud_level_state_covers_volume_routing_mute_unconnected_and_compact() {
        // Single-route active volume with optional detail
        let single: Level = serde_json::from_str(
            r#"{"label":"MacBook · AirPods Pro","value":68,"volume":true,"muted":false,"detail":"已同步至 Windows"}"#,
        )
        .expect("single-route Level JSON");
        assert_eq!(
            resolve_hud_level_state(&single),
            HudIndicatorState {
                icon: "sound",
                label: "MacBook · AirPods Pro".to_owned(),
                detail: Some("已同步至 Windows".to_owned()),
                readout: "68%".to_owned(),
                progress: 68,
            }
        );

        // Multi-route active volume with detail omitted (compact centered layout)
        let multi: Level = serde_json::from_str(
            r#"{"label":"MacBook · AirPods Pro +1","value":82,"volume":true,"muted":false}"#,
        )
        .expect("multi-route Level JSON");
        assert_eq!(
            resolve_hud_level_state(&multi),
            HudIndicatorState {
                icon: "sound",
                label: "MacBook · AirPods Pro +1".to_owned(),
                detail: None,
                readout: "82%".to_owned(),
                progress: 82,
            }
        );

        // Muted volume forces progress to 0, icon to "silent", readout to "静音", trims blank detail
        let muted = Level {
            label: "Windows · Mi Monitor (2)".to_owned(),
            value: 54,
            volume: true,
            muted: true,
            detail: Some("   ".to_owned()),
        };
        assert_eq!(
            resolve_hud_level_state(&muted),
            HudIndicatorState {
                icon: "silent",
                label: "Windows · Mi Monitor (2)".to_owned(),
                detail: None,
                readout: "静音".to_owned(),
                progress: 0,
            }
        );

        // Unconnected output (0% non-muted)
        let unconnected = Level {
            label: "MacBook · 未连接输出".to_owned(),
            value: 0,
            volume: true,
            muted: false,
            detail: None,
        };
        assert_eq!(
            resolve_hud_level_state(&unconnected),
            HudIndicatorState {
                icon: "sound",
                label: "MacBook · 未连接输出".to_owned(),
                detail: None,
                readout: "0%".to_owned(),
                progress: 0,
            }
        );

        // Brightness HUD with detail: None
        let brightness = Level {
            label: "Redmi 27U".to_owned(),
            value: 72,
            volume: false,
            muted: false,
            detail: None,
        };
        assert_eq!(
            resolve_hud_level_state(&brightness),
            HudIndicatorState {
                icon: "sun",
                label: "Redmi 27U".to_owned(),
                detail: None,
                readout: "72%".to_owned(),
                progress: 72,
            }
        );
    }

    #[test]
    fn output_subtitle_preserves_hint_when_unused() {
        assert_eq!(output_subtitle(0, ""), "未使用");
        assert_eq!(output_subtitle(0, "Mac"), "未使用 · Mac");
        assert_eq!(output_subtitle(0, "耳机断连保护"), "未使用 · 耳机断连保护");
        assert_eq!(output_subtitle(1, "Win"), "Win");
        assert_eq!(output_subtitle(2, ""), "");
    }

    #[test]
    fn master_subtitle_and_no_master_mute_button() {
        assert_eq!(master_subtitle(65, false), "65%");
        assert_eq!(master_subtitle(65, true), "已静音 · 65%");
        assert_eq!(master_subtitle(0, true), "已静音 · 0%");
        let src = include_str!("center.rs");
        assert!(
            !src.contains(concat!("audio.", "master")),
            "center.rs must not dispatch a master mute button"
        );
    }
}
