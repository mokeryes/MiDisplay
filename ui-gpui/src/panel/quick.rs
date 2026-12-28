//! V29 tray. Keep hardware intent and permissions in the existing screen,
//! collaboration and audio models. Only visual state is local to the panel.
use super::*;

fn miniature_size(size: Option<(f32, f32)>, book: bool) -> Option<(f32, f32)> {
    let (w, h) = size?;
    if !w.is_finite() || !h.is_finite() || w <= 0. || h <= 0. {
        return None;
    }
    let (max_w, max_h) = if book { (44., 30.) } else { (50., 35.) };
    let scale = (max_w / w).min(max_h / h);
    Some((w * scale, h * scale))
}

fn columns(count: usize) -> usize {
    if count <= 4 {
        count.max(1)
    } else {
        count.div_ceil(count.div_ceil(3))
    }
}

fn status(screen: &QuickPanel) -> &str {
    let card = &screen.card;
    if screen.pending {
        "正在切换…"
    } else if card.asleep {
        ""
    } else if let Some(host) = card.builtin_host.as_deref() {
        host
    } else if let V27Routes::Switch(routes) = &card.routes
        && routes.iter().all(|r| !r.active)
        && routes.iter().any(|r| r.action.is_some())
    {
        "选择当前输入"
    } else if matches!(card.power, Some(V27Power::RemoteOnly)) {
        "对端控制"
    } else if card.routes == V27Routes::Unavailable {
        "无可切换信号源"
    } else if card.brightness == V27Brightness::Unavailable {
        "亮度不可用"
    } else {
        ""
    }
}

fn preview_screens(m: &Model) -> Vec<QuickPanel> {
    preview_v27_cards(m)
        .into_iter()
        .enumerate()
        .map(|(i, card)| {
            let size = match card.shape {
                V27Shape::Book => (3024., 1964.),
                V27Shape::Vertical => (2880., 5120.),
                V27Shape::Wide => (3840., 2160.),
            };
            QuickPanel {
                card,
                size: Some(size),
                select: None,
                number: i + 1,
                pending: false,
            }
        })
        .collect()
}

impl Kit {
    // Gallery secondary plates rest at 36% opacity over the paper card. Only
    // the material moves on press, leaving labels, focus and hit boxes fixed.
    fn quick_plate(&self, id: &str, action: Action) -> Button {
        if self.liquid() {
            let radius = if id.starts_with("quick-info-") {
                14.
            } else {
                0.
            };
            self.quiet_plate(id, act_plain(id, action), radius)
        } else if self.quick_panel {
            act_plain(id, action)
                .hover(|s| s.bg(self.pad))
                .active(|s| s.bg(self.surface(Finish::Pressed)))
        } else {
            self.keycap(id, action)
        }
    }

    fn quick_header(&self, count: usize) -> Div {
        let layout = self.m.enabled(3) && (!live::enabled() || live::has_layout());
        row()
            .h(ui(if self.liquid() { 31. } else { 34. }))
            .flex_none()
            .gap(ui(6.))
            .when(self.liquid(), |d| d.pl(ui(2.)))
            .child(art(5).size(ui(30.)).flex_none())
            .child(bold("MiDisplay", 16.))
            .child(
                txt(format!("{count} 块屏幕"), 12.)
                    .text_color(self.sub)
                    .when(self.liquid(), |d| {
                        d.text_color(self.ink).min_w_0().truncate()
                    }),
            )
            .child(div().flex_1())
            .when(layout, |d| {
                d.child(
                    self.btn("open-topology", LayoutTab(1), "topology", "连接拓扑", false)
                        .px(ui(10.))
                        .h(ui(32.))
                        .on_click(|_, _, _| dispatch(Action::Window(CENTER))),
                )
            })
            .when_some(
                live::with(|s| s.rebuild_action(false))
                    .flatten()
                    .filter(|_| self.m.enabled(3)),
                |d, op| {
                    d.child(
                        self.panel_tip(
                            self.btn("rebuild-topology", Device(op), "reset", "", false)
                                .size(ui(32.))
                                .p_0()
                                .when(op == live::Op::ProxyRebuild, |b| {
                                    b.on_click(|_, _, _| dispatch(Action::Window(CENTER)))
                                }),
                            "重建显示拓扑",
                        ),
                    )
                },
            )
    }

    fn quick_monitor(&self, panel: &QuickPanel) -> Div {
        let book = panel.card.shape == V27Shape::Book;
        let holder = col()
            .items_center()
            .justify_center()
            .flex_none()
            .w(ui(if self.liquid() { 50. } else { 52. }))
            .h(ui(44.));
        let Some((w, h)) = miniature_size(panel.size, book) else {
            return holder.child(self.icon(if book { "laptop" } else { "monitor" }, 30.));
        };
        let frame = row()
            .relative()
            .justify_center()
            .overflow_hidden()
            .w(ui(w))
            .h(ui(h))
            .rounded(ui(2.5))
            .bg(rgb(0x141819))
            .shadow(vec![shade(1., 4., 0x0b282740)])
            .when(!panel.card.asleep, |d| {
                d.child(
                    art(11)
                        .absolute()
                        .inset_0()
                        .size_full()
                        .when(self.liquid(), |i| i.rounded(ui(3.)))
                        .object_fit(ObjectFit::Cover),
                )
                .child(
                    div()
                        .absolute()
                        .inset_0()
                        .bg(rgba(0x00181566))
                        .when(self.liquid(), |d| d.rounded(ui(3.)).bg(rgba(0x00181533))),
                )
            })
            .child(
                div()
                    .absolute()
                    .inset_0()
                    .border_1()
                    .border_color(rgb(0x111718))
                    .rounded(ui(2.5))
                    .when(self.liquid(), |d| d.rounded(ui(3.)).border(ui(1.5))),
            )
            .when(panel.number > 0 && w >= 16. && h >= 15., |d| {
                d.child(bold(panel.number.to_string(), 11.).text_color(rgb(0xffffff)))
            });
        holder
            .child(frame)
            .when(!book, |d| {
                d.child(div().w(ui(8.)).h(ui(3.)).bg(rgb(0xbfc1c2)))
            })
            .child(
                div()
                    .w(ui(if book { w + 5. } else { 22. }))
                    .h(ui(if book { 2. } else { 1. }))
                    .rounded_full()
                    .bg(rgb(0x9ca4a6)),
            )
    }

    fn quick_power(&self, screen: &QuickPanel, power: V27Power) -> Button {
        let id = format!("power-{}", screen.card.id);
        let (op, label, hint) = match power {
            V27Power::Wake(a) => (
                a,
                "唤醒",
                if a.is_some() {
                    "唤醒屏幕"
                } else {
                    "当前无法唤醒此屏幕"
                },
            ),
            V27Power::Redetect(a) => (Some(a), "重新检测", "重新检测显示器"),
            V27Power::RemoteOnly => (None, "", "由对端电脑控制"),
            V27Power::Protected(a) => (Some(a), "", "请保留至少一块开启的屏幕"),
            V27Power::Off(a) => (Some(a), "", "软关闭屏幕"),
        };
        let button = if let Some(a) = op.filter(|_| !screen.pending) {
            self.btn(
                &id,
                a,
                if label.is_empty() { "power" } else { "" },
                label,
                self.liquid() && !label.is_empty(),
            )
            .when(matches!(power, V27Power::Protected(_)), |b| b.opacity(0.5))
        } else {
            row()
                .id(SharedString::from(id))
                .justify_center()
                .bg(self.surface(Finish::Control))
                .rounded_full()
                .opacity(0.46)
                .cursor_default()
                .when_else(
                    label.is_empty(),
                    |d| d.child(self.icon("power", 17.)),
                    |d| d.child(bold(label, 13.)),
                )
        };
        self.panel_tip(
            button.flex_none().h(ui(33.)).when_else(
                label.is_empty(),
                |b| b.w(ui(33.)).p_0(),
                |b| b.px(ui(10.)),
            ),
            if screen.pending {
                "请等待信号源切换完成"
            } else {
                hint
            },
        )
    }

    fn quick_routes(&self, screen: &QuickPanel, routes: &[V27Route]) -> Div {
        let many = routes.len() > 2;
        let cols = columns(routes.len());
        col()
            .gap(ui(4.))
            .children(routes.chunks(cols).enumerate().map(|(i, chunk)| {
                // Each row gets its own draggable lens. Crossing a row boundary
                // cancels the gesture, so scrolling cannot trigger a source change.
                let group = format!("quick-route-{}-{i}", screen.card.id);
                self.track()
                    .h(ui(if many { 45. } else { 35. }))
                    .children(chunk.iter().map(|r| {
                        let action = r.action.filter(|_| !screen.pending);
                        let mut b = self
                            .choice(&group, &r.id, action, r.active)
                            .min_w_0()
                            .gap(ui(4.))
                            .px(ui(5.))
                            .when(self.liquid(), |b| b.text_color(self.ink))
                            .when(r.active, |b| {
                                b.child(icon("check", 13.).text_color(self.accent))
                            });
                        let source = if r.host.is_empty() { &r.label } else { &r.host };
                        let name = bold(source.clone(), if many { 11.5 } else { 12.5 })
                            .when(self.liquid() && !r.active, |d| {
                                d.font_weight(FontWeight::MEDIUM)
                            })
                            .truncate();
                        let label = txt(r.label.clone(), if many { 10.5 } else { 11. })
                            .text_color(self.sub)
                            .truncate();
                        if r.host.is_empty() || r.label.is_empty() {
                            b = b.child(name);
                        } else if many {
                            b = b.child(
                                col()
                                    .items_center()
                                    .min_w_0()
                                    .child(name.max_w_full())
                                    .child(label.max_w_full()),
                            );
                        } else {
                            b = b
                                .child(name.min_w_0())
                                .child(label.flex_none().max_w(ui(64.)));
                        }
                        let what = if screen.pending {
                            "正在切换"
                        } else if r.active {
                            "当前输入"
                        } else if action.is_none() {
                            "暂不可切换"
                        } else {
                            "切换至"
                        };
                        self.panel_tip(b, format!("{what} · {} {}", r.host, r.label))
                    }))
            }))
    }

    fn quick_level(&self, symbol: impl IntoElement, slider: Button, value: u32) -> Div {
        row()
            .pl(ui(if self.liquid() { 4. } else { 2. }))
            .gap(ui(7.))
            .h(ui(if self.liquid() { 27. } else { 29. }))
            .child(symbol)
            .child(slider)
            .child(
                txt(format!("{value}%"), 12.5)
                    .font_weight(FontWeight::MEDIUM)
                    .w(ui(36.))
                    .text_right()
                    .flex_none(),
            )
    }

    fn quick_screen(&self, panel: &QuickPanel, divider: bool) -> Div {
        let card = &panel.card;
        let note = status(panel);
        let select = panel.select;
        let details = self
            .quick_plate(
                &format!("quick-info-{}", card.id),
                select.unwrap_or(Page(1)),
            )
            .on_click(move |_, _, _| {
                if select.is_some() {
                    dispatch(Page(1));
                }
                dispatch(Action::Window(CENTER))
            })
            .flex_1()
            .min_w_0()
            .h(ui(52.))
            .rounded(ui(14.))
            .px(ui(if self.liquid() { 7. } else { 5. }))
            .gap(ui(if self.liquid() { 6. } else { 7. }))
            .justify_start()
            .when(!self.liquid(), |b| {
                b.border_1()
                    .border_color(if self.quick_panel { rgba(0) } else { self.line })
            })
            .child(self.quick_monitor(panel))
            .child(
                col()
                    .gap(ui(2.))
                    .min_w_0()
                    .flex_1()
                    .child(
                        row()
                            .gap(ui(4.))
                            .child(bold(card.name.clone(), 14.).min_w_0().truncate())
                            .child(icon("right", 12.).text_color(self.sub))
                            .when(!note.is_empty(), |d| {
                                d.child(div().flex_1()).child(
                                    txt(note.to_owned(), 11.5)
                                        .text_color(self.sub)
                                        .flex_none()
                                        .max_w(ui(88.))
                                        .truncate(),
                                )
                            }),
                    )
                    .child(
                        txt(card.subtitle.clone(), 11.5)
                            .text_color(self.sub)
                            .truncate(),
                    ),
            );
        let hint = if card.asleep {
            None
        } else {
            v27_body_hint(&card.routes, &card.brightness)
        };
        let mut d = col()
            .flex_none()
            .py(ui(11.))
            .gap(ui(if self.liquid() { 8. } else { 7. }))
            .when(divider, |d| d.border_t_1().border_color(self.line))
            .child(
                row()
                    .gap(ui(if self.liquid() { 8. } else { 7. }))
                    .child(self.panel_tip(
                        details,
                        format!(
                            "管理 {} · {}{}",
                            card.name,
                            card.subtitle,
                            hint.map_or_else(String::new, |msg| format!(" · {msg}"))
                        ),
                    ))
                    .children(card.power.map(|p| self.quick_power(panel, p))),
            );
        if card.asleep {
            return d;
        }
        if let V27Routes::Switch(routes) = &card.routes {
            d = match routes.as_slice() {
                [] => d,
                // The host observed one cable. Report it without inventing a
                // second endpoint or implying that changing input is possible.
                [r] => d.child(
                    row()
                        .h(ui(23.))
                        .pl(ui(5.))
                        .gap(ui(6.))
                        .child(icon("link", 14.).text_color(self.sub))
                        .when(!r.host.is_empty(), |b| {
                            b.child(bold(r.host.clone(), 12.).min_w_0().truncate())
                        })
                        .child(txt(r.label.clone(), 11.5).text_color(self.sub).truncate()),
                ),
                _ => d.child(self.quick_routes(panel, routes)),
            }
        }
        if let V27Brightness::Available {
            slider_id,
            value,
            target,
        } = &card.brightness
        {
            let target = *target;
            let slider = self.slider(slider_id.clone(), *value, move |v| match target {
                V27LightTarget::Live(key) => Device(live::Op::Light(key, v)),
                V27LightTarget::Preview(i) => QuickLight(i, v),
            });
            d = d.child(self.quick_level(self.icon("sun", 18.), slider, *value));
        }
        d
    }

    fn quick_sharing(&self) -> Div {
        let kvm = if live::enabled() {
            live::peers(|p| {
                p.quick_kvm()
                    .map(|(name, on, cmd)| (name.to_owned(), on, cmd))
            })
            .flatten()
        } else {
            Some((
                DEV[self.m.peer.unwrap_or(0)].to_owned(),
                self.m.on(0),
                Switch(0),
            ))
        };
        let sharing = if self.liquid() || self.quick_panel {
            self.quick_plate("quick-sharing", Page(4))
                .rounded_full()
                .child(self.icon("mouse", 17.))
                .child(bold("键鼠共享", 13.))
        } else {
            self.btn("quick-sharing", Page(4), "mouse", "键鼠共享", false)
        }
        .gap(ui(4.))
        .h(ui(31.))
        .px(ui(9.))
        .child(icon("right", 12.).text_color(self.sub))
        .on_click(|_, _, _| dispatch(Action::Window(CENTER)));
        let peer = self
            .quick_plate("quick-peer", Tab(1))
            .tab_index(-2)
            .h(ui(31.))
            .px(ui(8.))
            .gap(ui(5.))
            .rounded_full()
            .when(!self.liquid() && !self.quick_panel, |b| {
                b.bg(self.surface(Finish::Control))
            })
            .min_w_0()
            .max_w(ui(156.));
        let d = row()
            .h(ui(if self.liquid() { 46. } else { 49. }))
            .gap(ui(7.))
            .child(sharing)
            .child(div().flex_1());
        if let Some((name, on, command)) = kvm {
            let peer = peer
                .child(div().size(ui(6.)).rounded_full().flex_none().bg(self.jade))
                .child(
                    txt(name.clone(), 12.5)
                        .min_w_0()
                        .truncate()
                        .text_color(self.sub),
                )
                .child(icon("right", 12.).text_color(self.sub));
            d.child(self.panel_tip(peer, format!("设备协同 · {name}")))
                .child(self.panel_tip(
                    self.live_switch("quick-kvm", on, command),
                    if on {
                        "关闭键鼠共享"
                    } else {
                        "开启键鼠共享"
                    },
                ))
        } else {
            d.child(
                peer.child(self.icon("link", 15.))
                    .child(bold("设备协同", 12.))
                    .child(icon("right", 12.).text_color(self.sub)),
            )
        }
    }

    fn quick_audio(&self) -> Div {
        let (outputs, focused) = live::with(|s| {
            let list = s
                .quick_outputs()
                .iter()
                .map(|t| Output {
                    id: t.id,
                    name: t.name.clone(),
                    active: t.active,
                    pick: Device(live::Op::Setting(t.id, "audio.focus", 0)),
                })
                .collect::<Vec<_>>();
            (
                list,
                s.quick_output().map(|(t, v)| (Some(t.id), t.muted, v)),
            )
        })
        .unwrap_or_else(|| {
            let list = PREVIEW_OUTPUTS
                .iter()
                .enumerate()
                .map(|(i, name)| Output {
                    id: i as u32,
                    name: (*name).to_owned(),
                    active: self.m.endpoint == i,
                    pick: Endpoint(i),
                })
                .collect();
            (list, Some((None, self.m.muted, self.m.volume)))
        });
        let mixer = self
            .quick_plate("quick-mixer", Tab(2))
            .tab_index(-1)
            .rounded_full()
            .when(!self.liquid() && !self.quick_panel, |b| {
                b.bg(self.surface(Finish::Control))
            })
            .h(ui(30.))
            .px(ui(9.))
            .gap(ui(4.))
            .flex_none()
            .child(icon("wave", 16.).text_color(self.sub))
            .child(bold("混音器", 12.).text_color(self.sub))
            .child(icon("right", 12.).text_color(self.sub));
        let top = row()
            .h(ui(if self.liquid() { 30. } else { 33. }))
            .gap(ui(if self.liquid() { 7. } else { 5. }))
            .child(
                row()
                    .flex_1()
                    .min_w_0()
                    .gap(ui(5.))
                    .when_else(
                        outputs.is_empty(),
                        |d| d.child(txt("暂无音频输出设备", 12.).text_color(self.sub)),
                        |d| {
                            let name = outputs
                                .iter()
                                .find(|t| t.active)
                                .map_or("选择输出设备", |t| t.name.as_str());
                            let id = "quick-output-picker";
                            let trigger = row().id(id);
                            let trigger = if self.liquid() {
                                self.quiet_plate(id, trigger, 0.)
                            } else if self.quick_panel {
                                trigger
                                    .hover(|s| s.bg(self.pad))
                                    .active(|s| s.bg(self.surface(Finish::Pressed)))
                            } else {
                                trigger.bg(self.surface(Finish::Control)).when_else(
                                    self.m.soft,
                                    |b| self.pressable(b, false),
                                    |b| b.hover(|s| s.opacity(0.82)),
                                )
                            }
                            .child(bold(name.to_owned(), 12.5).min_w_0().truncate())
                            .child(icon("chevron-down", 13.).text_color(self.sub));
                            d.child(OutputPicker {
                                trigger: self
                                    .panel_tip(trigger, format!("选择要调节的输出设备 · {name}")),
                                outputs,
                                accent: self.accent,
                                sheet: self.surface(Finish::Popover),
                                selected: self.surface(Finish::Highlight),
                                floating: self.floating(),
                                inset: self.m.soft.then(|| self.shadow(true)),
                            })
                        },
                    )
                    .when(focused.is_some_and(|(_, muted, _)| muted), |d| {
                        d.child(txt("已静音", 11.).text_color(self.sub).flex_none())
                    }),
            )
            .child(mixer);
        col()
            .border_t_1()
            .border_color(self.line)
            .py(ui(9.))
            .gap(ui(4.))
            .child(top)
            .when_some(focused, |d, (id, muted, volume)| {
                let mute = id.map_or(Mute, |id| Device(live::Op::Setting(id, "audio.mute", 0)));
                let symbol = self
                    .quick_plate("quick-mute", mute)
                    .when(self.quick_panel, |b| b.bg(self.pad))
                    .size(ui(25.))
                    .rounded_full()
                    .child(self.icon(if muted { "silent" } else { "sound" }, 18.));
                let slider = self.audio_slider(
                    format!("quick-output-level-{id:?}"),
                    volume,
                    muted,
                    move |v| {
                        id.map_or(Volume(v), |id| {
                            Device(live::Op::Setting(id, "audio.volume", v))
                        })
                    },
                );
                d.child(self.quick_level(
                    self.panel_tip(symbol, if muted { "取消静音" } else { "静音" }),
                    slider,
                    volume,
                ))
            })
    }

    fn quick_overview(&self, screens: &[QuickPanel]) -> Div {
        let mut displays = self.card().px(ui(12.));
        if screens.is_empty() {
            displays = displays
                .py(ui(14.))
                .items_center()
                .gap(ui(8.))
                .child(txt("暂无可用显示器", 14.).text_color(self.sub))
                .child(self.btn("rescan", Device(live::Op::Refresh), "reset", "刷新", false));
        } else {
            displays = displays.children(
                screens
                    .iter()
                    .enumerate()
                    .map(|(i, s)| self.quick_screen(s, i > 0)),
            );
        }
        col()
            .gap(ui(if self.liquid() { 9. } else { 10. }))
            .child(displays)
            .when_some(
                live::with(|s| s.hardware_available().then(|| s.hardware_busy())).flatten(),
                |d, busy| {
                    d.child(
                        self.btn(
                            "quick-hardware",
                            Device(live::Op::Hardware),
                            "swap",
                            if busy {
                                "查看切源进度"
                            } else {
                                "硬件切源"
                            },
                            false,
                        )
                        .on_click(|_, _, _| dispatch(Action::Window(CENTER))),
                    )
                },
            )
            .child(
                self.card()
                    .px(ui(12.))
                    .child(self.quick_sharing())
                    .when(self.m.enabled(1), |d| d.child(self.quick_audio())),
            )
    }

    fn quick_tabs(&self) -> Div {
        self.track().h(ui(43.)).flex_none().children(
            TABS.iter()
                .enumerate()
                .filter(|(i, _)| *i != 2 || self.m.enabled(1))
                .map(|(i, (sym, name))| {
                    self.btn(name, Tab(i), sym, name, self.m.tab == i)
                        .flex_1()
                        .h_full()
                }),
        )
    }

    fn quick_footer(&self) -> Div {
        let links = [
            ("settings", "grid", "控制中心", Page(0)),
            ("quick-clipboard", "copy", "剪贴板", Page(5)),
            ("quick-files", "folder", "文件", Page(6)),
            ("exit", "exit", "退出", Action::Window(QUIT)),
        ];
        if self.liquid() {
            // The optical selection follows hover, but each destination keeps its
            // normal GPUI click. Dragging across the bar must never trigger Quit.
            let current = self.gestures.footer_hover().unwrap_or(0);
            let group = "panel-footer";
            let widths = [1.25, 1.0, 0.78, 1.0];
            let total: f32 = widths.iter().sum();
            return row()
                .bg(self.surface(Finish::Control))
                .rounded_full()
                .p(ui(3.))
                .h(ui(37.))
                .flex_none()
                .gap_0()
                .children(
                    links
                        .into_iter()
                        .enumerate()
                        .map(|(i, (id, sym, name, a))| {
                            let t = self.selection(id, current == i);
                            let color = motion::mix(self.ink, self.accent, t);
                            let hover = self.gestures.clone();
                            let action = act_plain(id, a)
                                .when(i == 0 && self.m.tab == 0, |b| b.tab_index(-3))
                                .w(relative(widths[i] / total))
                                .min_w_0()
                                .h_full()
                                .gap(ui(5.))
                                .rounded_full()
                                .on_hover(move |over, w, _| {
                                    hover.set_footer_hover(i, *over);
                                    w.refresh();
                                });
                            let action = self.gestures.observe_button(action, group.into());
                            let button = self
                                .thumb(
                                    action,
                                    group,
                                    t,
                                    self.surface(Finish::Selection),
                                    vec![shade(0.7, 1.9, 0x0a1c1929)],
                                )
                                .text_color(color)
                                .child(icon(sym, 15.).text_color(color))
                                .child(bold(name, 12.5));
                            if matches!(a, Page(_)) {
                                button.on_click(|_, _, _| dispatch(Action::Window(CENTER)))
                            } else {
                                self.panel_tip(button, "退出 MiDisplay")
                            }
                        }),
                );
        }
        row()
            .bg(self.surface(if self.m.soft {
                Finish::Track
            } else {
                Finish::Control
            }))
            .rounded_full()
            .shadow(self.shadow(true))
            .when(self.quick_panel, |d| d.bg(self.bg).shadow(vec![]))
            .p(ui(3.))
            .h(ui(39.))
            .flex_none()
            .gap_0()
            .justify_between()
            .children(links.into_iter().map(|(id, sym, name, a)| {
                let home = a == Page(0);
                let fg = if home { self.accent } else { self.ink };
                // Keep the three main destinations first in keyboard order
                // regardless of how many screens or ports are attached.
                let b = if home { self.keycap(id, a) } else { act(id, a) }
                    .when(home && self.m.tab == 0, |b| b.tab_index(-3))
                    .h_full()
                    .px(ui(if home { 14. } else { 10. }))
                    .gap(ui(5.))
                    .rounded_full()
                    .text_color(fg)
                    .when(home && self.quick_panel, |b| b.bg(self.face))
                    .when(home && !self.m.soft, |b| {
                        b.bg(self.surface(Finish::Selection)).shadow_sm()
                    })
                    .child(icon(sym, 15.).text_color(fg))
                    .child(bold(name, 12.5));
                if matches!(a, Page(_)) {
                    b.on_click(|_, _, _| dispatch(Action::Window(CENTER)))
                } else {
                    self.panel_tip(b, "退出 MiDisplay")
                }
            }))
    }

    pub fn panel(&self) -> Div {
        let m = &self.m;
        let (head, page) = match m.tab {
            1 => (self.quick_tabs(), self.sync_page()),
            2 if m.enabled(1) => (self.quick_tabs(), self.audio_sized(false)),
            _ => {
                let screens = live::with(|s| s.quick_panels(m.enabled(2), m.enabled(0)))
                    .unwrap_or_else(|| preview_screens(m));
                (
                    self.quick_header(screens.len()),
                    self.quick_overview(&screens),
                )
            }
        };
        let message = if m.toast.is_empty() {
            live::with(|s| s.status_label().to_owned()).unwrap_or_default()
        } else {
            m.toast.to_owned()
        };
        col()
            .size_full()
            .rounded(ui(CORNER_RADIUS))
            .overflow_hidden()
            .relative()
            .text_color(self.ink)
            .p(ui(12.))
            .gap(ui(9.))
            .when(self.liquid(), |d| d.px(ui(14.)).pt(ui(14.)).gap(ui(10.)))
            .child(self.backdrop(true))
            .child(
                div()
                    .absolute()
                    .inset_0()
                    .when_else(
                        self.liquid(),
                        |d| d.inset(ui(3.)).rounded(ui(22.)),
                        |d| d.size_full().rounded(ui(CORNER_RADIUS)),
                    )
                    .bg(self.surface(Finish::Toolbar)),
            )
            .child(head)
            .child(
                col()
                    .id(("panel-scroll", m.tab))
                    .flex_1()
                    .min_h_0()
                    .overflow_y_scroll()
                    .child(page.flex_none()),
            )
            .when(!message.is_empty(), |d| {
                d.child(
                    txt(message, 12.)
                        .text_center()
                        .text_color(self.sub)
                        .whitespace_normal()
                        .flex_none(),
                )
            })
            .child(self.quick_footer())
    }
}

struct Output {
    id: u32,
    name: String,
    active: bool,
    pick: Action,
}

#[derive(IntoElement)]
struct OutputPicker {
    outputs: Vec<Output>,
    accent: Rgba,
    trigger: Button,
    sheet: Hsla,
    selected: Hsla,
    floating: Vec<BoxShadow>,
    inset: Option<Vec<BoxShadow>>,
}

impl RenderOnce for OutputPicker {
    fn render(self, w: &mut gpui::Window, cx: &mut App) -> impl IntoElement {
        // The flyout belongs to this window only. Do not share its open state
        // with the mixer or the center while both windows are visible.
        let open = w.use_keyed_state("quick-picker-open", cx, |_, _| false);
        let show = *open.read(cx);
        let update = move |cx: &mut App, value: bool| {
            open.update(cx, |v, cx| {
                if *v != value {
                    *v = value;
                    cx.notify();
                }
            })
        };
        let toggle = update.clone();
        let button = self
            .trigger
            .when_some(self.inset.filter(|_| show), |b, shadows| {
                b.bg(self.selected).shadow(shadows)
            })
            .focusable()
            .tab_stop(true)
            .focus_visible(|b| b.border_1().border_color(self.accent))
            .cursor_pointer()
            .rounded_full()
            .px(ui(9.))
            .gap(ui(6.))
            .h(ui(30.))
            .max_w_full()
            .on_click(move |_, _, cx| toggle(cx, !show));
        let mut body = col().relative().min_w_0().max_w_full().child(button);
        if show {
            let close = update.clone();
            let list = col()
                .id("quick-output-list")
                .occlude()
                .w(ui(260.))
                .max_h(ui(207.))
                .overflow_y_scroll()
                .bg(self.sheet)
                .p(ui(5.))
                .rounded(ui(18.))
                .shadow(self.floating)
                .on_mouse_down_out(move |_, _, cx| close(cx, false))
                .children(self.outputs.into_iter().map(|t| {
                    let close = update.clone();
                    let id = SharedString::from(format!("quick-output-{}", t.id));
                    row()
                        .id(id)
                        .focusable()
                        .tab_stop(true)
                        .focus_visible(|s| s.border_1().border_color(self.accent))
                        .cursor_pointer()
                        .h(ui(34.))
                        .flex_none()
                        .px(ui(10.))
                        .rounded(ui(12.))
                        .when(t.active, |d| d.bg(self.selected))
                        .hover(|d| d.bg(rgba(0x0db27920)))
                        .child(txt(t.name, 12.5).min_w_0().flex_1().truncate())
                        .when(t.active, |b| {
                            b.child(icon("check", 14.).text_color(self.accent))
                        })
                        .on_click(move |_, _, cx| {
                            close(cx, false);
                            if !t.active {
                                if matches!(t.pick, Endpoint(_)) {
                                    dispatch(Mic(0));
                                }
                                dispatch(t.pick);
                            }
                        })
                }));
            body = body.child(
                div().absolute().left_0().top_0().child(deferred(
                    anchored()
                        .anchor(Anchor::BottomLeft)
                        .offset(point(px(0.), px(-4.)))
                        .child(list),
                )),
            );
        }
        body
    }
}

#[cfg(test)]
mod tests {
    use super::{columns, miniature_size, preview_screens, status};
    use crate::model::{Action, Model};
    use crate::panel::{V27Brightness, V27Power, V27Routes};

    #[test]
    fn footer_hover_follows_live_destination_and_clears_on_dismissal() {
        let tray = crate::gesture::Gestures::default();
        assert_eq!(tray.footer_hover(), None);
        tray.set_footer_hover(1, true);
        tray.set_footer_hover(2, true);
        tray.set_footer_hover(1, false);
        assert_eq!(tray.footer_hover(), Some(2));
        tray.set_footer_hover(2, false);
        assert_eq!(tray.footer_hover(), None);
        tray.set_footer_hover(3, true);
        crate::gesture::cancel();
        assert_eq!(tray.footer_hover(), None);
    }

    #[test]
    fn physical_minis_fit_portrait_square_ultrawide_and_laptop_aspects() {
        for (w, h) in [
            (598., 336.),
            (336., 598.),
            (300., 300.),
            (1300., 300.),
            (3024., 1964.),
        ] {
            for book in [false, true] {
                let (frame_w, frame_h) = miniature_size(Some((w, h)), book).unwrap();
                let (max_w, max_h) = if book { (44., 30.) } else { (50., 35.) };
                assert!(frame_w <= max_w + 0.001 && frame_h <= max_h + 0.001);
                assert!((frame_w / frame_h - w / h).abs() < 0.001);
            }
        }
        for bad in [
            None,
            Some((0., 300.)),
            Some((300., -1.)),
            Some((f32::NAN, 1.)),
            Some((1., f32::INFINITY)),
        ] {
            assert_eq!(miniature_size(bad, false), None);
        }
    }

    #[test]
    fn measured_routes_keep_their_order_across_rows() {
        for (count, expected) in [
            (2, 2),
            (3, 3),
            (4, 4),
            (5, 3),
            (6, 3),
            (7, 3),
            (8, 3),
            (12, 3),
        ] {
            let ids: Vec<_> = (0..count).collect();
            let rows: Vec<_> = ids.chunks(columns(count)).collect();
            assert_eq!(rows[0].len(), expected);
            assert_eq!(rows.concat(), ids);
        }
    }

    #[test]
    fn pending_and_unavailable_states_do_not_invent_an_active_input() {
        let mut screen = preview_screens(&Model::default()).remove(0);
        let V27Routes::Switch(routes) = &mut screen.card.routes else {
            panic!("missing sources")
        };
        for route in routes {
            route.active = false;
            route.action = Some(Action::QuickRoute(0, 1));
        }
        assert_eq!(status(&screen), "选择当前输入");
        screen.pending = true;
        assert_eq!(status(&screen), "正在切换…");
        screen.pending = false;
        screen.card.routes = V27Routes::Hidden;
        screen.card.brightness = V27Brightness::Unavailable;
        assert_eq!(status(&screen), "亮度不可用");
        screen.card.power = Some(V27Power::RemoteOnly);
        assert_eq!(status(&screen), "对端控制");
        screen.card.asleep = true;
        assert_eq!(status(&screen), "");
    }
}
