//! Display management shares the workbench's route, power and brightness model.
//! Catalogue and unbound displays remain accessible without impersonating a tile.
use super::*;

pub(super) fn managed_rows(l: &State) -> Vec<ScreenRow> {
    let local = |screen: &Screen| {
        let mut r = ScreenRow::attached(l, screen, true, true);
        if !screen.physical() {
            r.host = screen.kind_label().to_string();
            r.card.asleep = true;
            r.card.power = None;
        }
        // Local management changes inputs with confirmation. Topology activation
        // and tray shortcuts use their own guarded command paths.
        if let V27Routes::Switch(ports) = &mut r.card.routes {
            for port in ports {
                if let Some(Device(Op::QuickInput(k, v))) = port.action {
                    port.action = Some(Device(Op::Input(k, v)));
                }
            }
        }
        r
    };
    if let Some(topo) = l.topo() {
        let mut rows: Vec<_> = build_manage_chooser(l)
            .into_iter()
            .filter_map(|item| match item {
                ManageChooserItem::Topo(id) => l
                    .topo_monitor(id)
                    .map(|m| ScreenRow::topology(l, topo, m, true, true)),
                ManageChooserItem::Catalogue(k) | ManageChooserItem::OrphanPhysical(k) => {
                    l.screen(k).map(local)
                }
            })
            .collect();
        Scene::spatial_order(&mut rows);
        rows
    } else {
        l.snapshot.displays.iter().map(local).collect()
    }
}

fn thumbnail_size(r: &ScreenRow) -> Option<(f32, f32)> {
    let (w, h) = r
        .millimetres
        .or_else(|| r.pixels.map(|(w, h)| (w as f64, h as f64)))?;
    let scale = (104. / w).min(48. / h);
    Some(((w * scale) as f32, (h * scale) as f32))
}

impl Kit {
    fn manager_thumbnail(&self, r: &ScreenRow) -> Div {
        let image = row().h(ui(55.)).justify_center();
        let Some((w, h)) = thumbnail_size(r) else {
            return image.child(icon("monitor", 33.).text_color(self.sub));
        };
        image.child(
            div()
                .relative()
                .w(ui(w))
                .h(ui(h))
                .rounded(ui(4.))
                .when(!self.m.soft, |d| d.shadow(vec![shade(3., 7., 0x0e1f1b30)]))
                .child(
                    div()
                        .absolute()
                        .top(ui(1.5))
                        .left(ui(1.5))
                        .rounded(ui(3.))
                        .w(ui((w - 3.).max(0.)))
                        .h(ui((h - 3.).max(0.)))
                        .overflow_hidden()
                        .bg(rgb(0x142523))
                        .when(!r.card.asleep, |d| {
                            d.child(
                                art(11)
                                    .size_full()
                                    .object_fit(ObjectFit::Cover)
                                    .when(self.liquid(), |image| {
                                        image.opacity(wallpaper_alpha(&r.card.brightness))
                                    }),
                            )
                        }),
                )
                .child(
                    div()
                        .absolute()
                        .inset_0()
                        .size_full()
                        .rounded(ui(4.))
                        .border(ui(2.))
                        .border_color(rgb(0x202a29)),
                )
                .when(r.card.builtin_host.is_some(), |d| {
                    d.child(
                        div()
                            .absolute()
                            .bottom(ui(-2.))
                            .left(ui(-4.))
                            .w(ui(w + 8.))
                            .h(ui(3.))
                            .rounded_full()
                            .bg(rgb(0x91a19e))
                            .border_t_1()
                            .border_color(rgb(0xd5dfdf)),
                    )
                }),
        )
    }

    fn manager_chooser(&self, rows: &[ScreenRow]) -> Button {
        row()
            .id("chooser")
            .gap(ui(10.))
            .flex_none()
            .w_full()
            .py(ui(3.))
            .overflow_x_scroll()
            .children(rows.iter().map(|r| {
                let id = format!("mg-select-{}", r.card.id);
                let mut b = if self.liquid() && !r.selected {
                    self.quiet_plate(&id, act_plain(&id, r.select), 16.)
                } else {
                    self.desk_choice(&id, r.select, r.selected)
                        .bg(self.surface(if r.selected {
                            Finish::Highlight
                        } else {
                            Finish::Control
                        }))
                }
                .flex_col()
                .flex_1()
                .min_w(ui(148.))
                .h(ui(if self.liquid() { 129. } else { 122. }))
                .gap(ui(2.))
                .px(ui(9.))
                .rounded(ui(16.))
                .border(ui(if r.selected { 1.5 } else { 1. }))
                .border_color(if r.selected { self.jade } else { self.line })
                .when(!self.m.soft && !self.liquid(), |d| {
                    d.shadow(vec![shade(1., 4., 0x142c210d)])
                })
                .child(self.manager_thumbnail(r))
                .child(
                    bold(r.card.name.clone(), 13.)
                        .max_w_full()
                        .when_else(
                            self.liquid(),
                            |d| {
                                d.whitespace_normal()
                                    .text_center()
                                    .line_height(ui(16.))
                                    .line_clamp(2)
                                    .text_ellipsis()
                            },
                            |d| d.truncate(),
                        )
                        .text_color(if r.selected { self.accent } else { self.ink }),
                )
                .child(
                    txt(r.host.clone(), 11.5)
                        .max_w_full()
                        .truncate()
                        .text_color(if r.selected && self.liquid() {
                            self.ink
                        } else {
                            self.sub
                        }),
                );
                if let Some(key) = r.local {
                    b = b.on_mouse_down(MouseButton::Right, move |_, _, _| {
                        dispatch(Device(Op::Options(key, None)))
                    });
                }
                b
            }))
    }

    fn manager_header(&self, l: &State, r: &ScreenRow, s: Option<&Screen>, width: f32) -> Div {
        let mut title = row().gap(ui(9.)).min_w_0().child(
            col()
                .gap(ui(3.))
                .min_w_0()
                .child(bold(r.card.name.clone(), 16.).truncate())
                .child(txt(r.specs(), 11.5).text_color(self.sub).truncate()),
        );
        let mut buttons = row().flex_wrap().gap(ui(8.)).justify_end();
        if l.snapshot.displays.iter().any(|d| d.off && d.physical()) {
            buttons = buttons.child(self.pill("全部开启", Device(Op::All), "power"));
        }
        if matches!(r.card.power, Some(V27Power::RemoteOnly)) && !r.card.asleep {
            buttons = buttons.child(
                txt(r.host.clone(), 12.)
                    .max_w(ui(128.))
                    .truncate()
                    .text_color(self.sub),
            );
        } else if !matches!(r.card.power, None | Some(V27Power::Wake(None))) {
            buttons = buttons.child(self.desk_power(r));
        }
        if let Some(s) = s {
            title = title.child(self.pill("重命名", Action::Modal(30), "pencil").flex_none());
            if let Some(label) = smart_tools_entry_label(s.detail.smart, s.detail.tools.paired) {
                buttons = buttons.child(
                    self.btn(
                        "mg-smart-tools",
                        Device(Op::Setting(s.key, "tools", 0)),
                        "link",
                        label,
                        !s.detail.tools.paired && !s.off,
                    )
                    .h(ui(34.)),
                );
            }
            buttons =
                buttons.child(self.pill("更多设置", Device(Op::Options(s.key, None)), "more"));
        }
        if width < 785. || (s.is_some_and(|s| s.detail.smart) && width < 910.) {
            col()
                .gap(ui(8.))
                .child(title)
                .child(buttons.justify_start())
        } else {
            row()
                .justify_between()
                .child(title)
                .child(buttons.flex_none())
        }
    }

    fn manager_info(
        &self,
        r: &ScreenRow,
        mon: Option<&TopoMonitor>,
        local: Option<&Screen>,
    ) -> Div {
        let mut info = self
            .card()
            .rounded(ui(17.))
            .flex_1()
            .min_w_0()
            .px(ui(20.))
            .py(ui(12.))
            .child(
                row()
                    .h(ui(42.))
                    .justify_between()
                    .child(bold("显示器信息", 15.))
                    .when(mon.is_some(), |d| {
                        d.child(self.pill("连接拓扑", Action::LayoutTab(1), "topology"))
                    }),
            );
        let mut values = if let Some(mon) = mon {
            topo_info_rows(mon, local)
        } else {
            let res = r
                .pixels
                .map(|(w, h)| format!("{w} × {h}"))
                .unwrap_or_else(|| "—".into());
            let hz = local
                .filter(|s| s.has_mode() && s.hz > 0)
                .map(|s| format!("{} Hz", s.hz))
                .unwrap_or_else(|| "—".into());
            [("分辨率", res), ("刷新率", hz), ("物理尺寸", "—".into())]
        };
        if let (Some((w, h)), Some(diagonal)) = (r.millimetres, r.inches()) {
            let mm = |n: f64| format!("{n:.1}").trim_end_matches(".0").to_owned();
            values[2].1 = format!("{diagonal} · {} × {} mm", mm(w), mm(h));
        }
        for (label, value) in values {
            info = info.child(
                self.item(47., true)
                    .justify_between()
                    .child(txt(label, 12.5).text_color(self.sub).flex_none())
                    .child(bold(value, 12.5).truncate()),
            );
        }
        info
    }

    fn manager_controls(
        &self,
        l: &State,
        r: &ScreenRow,
        mon: Option<&TopoMonitor>,
        local: Option<&Screen>,
        width: f32,
    ) -> Div {
        let width_controls = (width - 172.).clamp(184., 380.);
        let mut meter = self.desk_meter(r, width_controls);
        if let Some(mon) = mon
            && (r.card.asleep || matches!(r.card.brightness, V27Brightness::Unavailable))
        {
            meter = row()
                .gap(ui(6.))
                .child(icon("sun", 16.).text_color(self.sub))
                .child(txt(topo_brightness_status(mon), 12.).text_color(self.sub));
        }
        let mut controls = self
            .card()
            .rounded(ui(17.))
            .px(ui(20.))
            .py(ui(12.))
            .child(self.manager_header(l, r, local, width).mb(ui(10.)))
            .child(
                row()
                    .py(ui(9.))
                    .justify_between()
                    .border_t_1()
                    .border_color(self.line)
                    .child(txt(
                        if r.card.builtin_host.is_some() {
                            "所属设备"
                        } else {
                            "信号源"
                        },
                        13.,
                    ))
                    .child(self.desk_routes(r, width_controls)),
            )
            .child(
                self.item(52., true)
                    .justify_between()
                    .child(txt(
                        local.map_or("亮度", |s| light_channel_label(&s.channel)),
                        13.,
                    ))
                    .child(meter),
            );
        // The mixer knows output IDs, not a physical-monitor ID. A same-name
        // endpoint is insufficient to claim it belongs to this screen.
        if l.snapshot.audio.is_some() {
            controls = controls.child(
                self.item(52., true)
                    .justify_between()
                    .child(txt("音频路由", 13.))
                    .child(
                        self.pill("管理音频输出", Page(7), "sound")
                            .on_click(|_, _, _| dispatch(Action::Mic(0))),
                    ),
            );
        }
        controls.when(!l.status_label().is_empty(), |d| {
            d.child(self.live_status(l))
        })
    }

    pub(crate) fn live_manage(&self, l: &State, width: f32) -> Div {
        let rows = managed_rows(l);
        let selected = resolve_manage_selection(l);
        let (mon, local) = match selected {
            ManageSelection::TopoLocal { mon_id, screen_key } => {
                (l.topo_monitor(mon_id), l.screen(screen_key))
            }
            ManageSelection::TopoRemote { mon_id } => (l.topo_monitor(mon_id), None),
            ManageSelection::LocalScreen { screen_key } => (None, l.screen(screen_key)),
            ManageSelection::None => (None, None),
        };
        let body = col()
            .w_full()
            .gap(ui(12.))
            .flex_none()
            .when(!rows.is_empty(), |d| d.child(self.manager_chooser(&rows)));
        let Some(r) = rows.iter().find(|r| r.selected) else {
            return body.child(
                self.card()
                    .items_center()
                    .py(ui(34.))
                    .gap(ui(12.))
                    .child(icon("monitor", 34.).text_color(self.sub))
                    .child(bold(
                        if rows.is_empty() {
                            "未检测到显示器"
                        } else {
                            "请选择显示器"
                        },
                        15.,
                    ))
                    .child(self.pill("重新检测", Device(Op::Refresh), "reset"))
                    .child(self.live_status(l)),
            );
        };
        if let Some(s) = local
            && !s.physical()
        {
            let offline = s.detail.kind == "offline";
            let status = if offline {
                s.detail.status.clone()
            } else {
                s.spec()
            };
            let more = if offline {
                self.pill("连接与修复", Device(Op::Setting(s.key, "tools", 0)), "link")
            } else {
                self.pill("刷新", Device(Op::Refresh), "reset")
            };
            return body.child(
                self.sheet()
                    .child(
                        row()
                            .justify_between()
                            .child(bold(s.name.clone(), 16.).truncate())
                            .child(more),
                    )
                    .child(
                        txt(format!("{} · {status}", s.channel), 13.)
                            .text_color(self.sub)
                            .truncate(),
                    )
                    .child(self.live_status(l)),
            );
        }
        let mut cards = if width >= 704. {
            row().items_stretch()
        } else {
            col()
        };
        let panel = |d: Div| d.when(width < 704., |d| d.flex_none());
        cards = cards
            .gap(ui(12.))
            .child(panel(self.manager_info(r, mon, local)));
        if let (Some(mon), Some(topo)) = (mon, l.topo()) {
            cards = cards.child(panel(self.topo_mapping_card(mon, topo, local.is_none())));
        } else if let Some(s) = local {
            cards = cards.child(panel(self.mapping(s)));
        }
        body.child(self.manager_controls(l, r, mon, local, width))
            .child(cards)
    }
}
