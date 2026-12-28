use super::*;

#[derive(Default, Debug, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct Detail {
    pub kind: String,
    main: bool,
    pub(super) smart: bool,
    #[serde(default)]
    pub(super) tools: tools::Tools,
    pub(super) ddc: bool,
    pub(super) connected: bool,
    pub status: String,
    picture: i32,
    pub(super) hdr: bool,
    dimming: i32,
    contrast: i32,
    probing: bool,
    pub sync: bool,
    pub multi: bool,
    swap: bool,
    pub(super) rebuild: bool,
    pub phase: String,
}

impl Screen {
    pub(super) fn physical(&self) -> bool {
        !matches!(self.detail.kind.as_str(), "virtual" | "offline")
    }
    pub(super) fn smart_picture_available(&self) -> bool {
        self.detail.smart
            && !self.builtin
            && self.physical()
            && self.detail.connected
            && !self.off
            && !self.detail.tools.busy
    }

    pub(super) fn kind_label(&self) -> &'static str {
        match self.detail.kind.as_str() {
            "offline" => "未接视频线",
            "virtual" => "虚拟显示器",
            _ if self.builtin => "内置显示器",
            _ if self.detail.smart => "智能显示器",
            _ => "外接显示器",
        }
    }
}

impl Kit {
    pub(super) fn inspector_section(&self, title: &'static str) -> Div {
        self.card()
            .rounded(ui(15.))
            .px(ui(13.))
            .py(ui(7.))
            .min_w_0()
            .child(row().h(ui(36.)).child(bold(title, 14.)))
    }

    fn port_badge(&self, label: String, active: bool) -> Div {
        row()
            .gap(ui(6.))
            .min_w_0()
            .child(
                bold(label, 13.)
                    .min_w_0()
                    .truncate()
                    .rounded(ui(7.))
                    .when_else(
                        self.liquid(),
                        |d| {
                            d.bg(self.surface(if active {
                                Finish::Highlight
                            } else {
                                Finish::Control
                            }))
                        },
                        |d| d.bg(self.pad),
                    )
                    .px(ui(8.))
                    .py(ui(4.)),
            )
            .when(active, |d| {
                d.child(txt("当前显示", 12.).flex_none().text_color(self.accent))
            })
    }

    pub(super) fn mapping(&self, s: &Screen) -> Div {
        let key = s.key;
        if s.builtin {
            return self.inspector_section("内置屏幕").child(
                self.item(42., true)
                    .gap(ui(7.))
                    .child(txt("所属设备", 13.).flex_none().text_color(self.sub))
                    .child(div().flex_1())
                    .child(self.logo(LOCAL, 20.))
                    .child(model::HOSTS[LOCAL]),
            );
        }
        let mut map = self.inspector_section("信号源映射");
        let mut count = 0;
        for p in s.ports.iter().filter(|p| p.host >= 0 || p.code == s.input) {
            count += 1;
            let name = model::HOSTS
                .get(p.host as usize)
                .copied()
                .unwrap_or("未分配");
            map = map.child(
                self.item(42., true)
                    .gap(ui(7.))
                    .child(self.port_badge(p.label.clone(), !s.off && p.code == s.input))
                    .child(div().flex_1())
                    .child(
                        self.btn(
                            &format!("map-{key}-{}", p.code),
                            Device(Op::Options(key, Some(p.code))),
                            "",
                            "",
                            false,
                        )
                        .h(ui(32.))
                        .px(ui(8.))
                        .flex_none()
                        .child(txt(name, 12.))
                        .child(self.icon("swap", 13.)),
                    ),
            );
        }
        map.when(count == 0, |d| {
            d.child(txt("未读取到接口", 13.).text_color(self.sub))
        })
    }

    pub(super) fn topo_mapping_card(
        &self,
        mon: &topology::TopoMonitor,
        topo: &topology::Topology,
        remote_only: bool,
    ) -> Div {
        let mut card = self.inspector_section(if mon.builtin {
            "内置屏幕"
        } else {
            "信号源映射"
        });
        if mon.builtin {
            if mon.ports.iter().any(|p| p.host >= 0 && p.detected) || mon.active_on_local {
                let (id, host) = topo_owner_host(mon, topo);
                return card.child(
                    self.item(42., true)
                        .gap(ui(7.))
                        .child(txt("所属设备", 13.).flex_none().text_color(self.sub))
                        .child(div().flex_1())
                        .child(self.logo(id, 18.))
                        .child(txt(host, 13.).min_w_0().truncate()),
                );
            }
            return card.child(txt("未读取到所属设备", 13.).text_color(self.sub));
        }
        let mut count = 0;
        for p in mon.ports.iter().filter(|p| p.detected) {
            count += 1;
            let reported = topology::host_name_for(&topo.hosts, p.host);
            let host = reported
                .or_else(|| model::HOSTS.get(p.host as usize).copied())
                .unwrap_or("未分配");
            let active = p.active && !mon.off && !mon.offline && !mon.needs_active_choice;
            card = card.child(
                self.item(42., true)
                    .gap(ui(7.))
                    .justify_between()
                    .child(
                        self.port_badge(p.label.clone(), active)
                            .max_w(relative(0.58)),
                    )
                    .when(self.liquid() && reported.is_some(), |r| {
                        r.gap(ui(7.)).child(self.connection_wire(active))
                    })
                    .child(
                        txt(host.to_owned(), 13.)
                            .min_w_0()
                            .max_w(relative(0.46))
                            .truncate(),
                    ),
            );
        }
        card.when(count == 0, |d| {
            d.child(
                txt(
                    if remote_only {
                        "由对端管理"
                    } else {
                        "未读取到接口"
                    },
                    13.,
                )
                .py(ui(6.))
                .text_color(self.sub),
            )
        })
    }

    // Hardware presets and custom ports remain configurable here. They are
    // never described as detected cables in the topology or the workbench.
    fn hardware_options(&self, l: &State, s: &Screen) -> Div {
        let key = s.key;
        let pending = l.pending.contains_key(&PendingKey::Screen(key));
        let mut body = col()
            .gap(ui(5.))
            .mt(ui(8.))
            .child(bold("硬件输入与映射", 14.))
            .child(
                txt("预设和自定义端口可能未接线，切换前请确认。", 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            );
        for p in &s.ports {
            let host = model::HOSTS
                .get(p.host as usize)
                .copied()
                .unwrap_or("未分配");
            let current = s.input == p.code && !s.off;
            body = body.child(
                row()
                    .h(ui(40.))
                    .flex_none()
                    .child(self.port_badge(p.label.clone(), current))
                    .child(div().flex_1())
                    .when(!current && !pending && !s.off && s.writable, |d| {
                        d.child(
                            self.btn(
                                &format!("hw-input-{key}-{}", p.code),
                                Device(Op::Input(key, p.code)),
                                "",
                                "切换",
                                false,
                            )
                            .h(ui(30.))
                            .flex_none(),
                        )
                    })
                    .child(
                        self.btn(
                            &format!("hw-map-{key}-{}", p.code),
                            Device(Op::Options(key, Some(p.code))),
                            "swap",
                            host,
                            false,
                        )
                        .h(ui(30.))
                        .flex_none(),
                    ),
            );
        }
        body
    }
    pub(super) fn option_row(&self, title: &str, body: impl IntoElement) -> Div {
        self.item(50., true)
            .child(txt(title.to_owned(), 14.))
            .child(div().flex_1())
            .child(body)
    }
    // The floating inspector and native management shortcut must agree on
    // preset order. Scope gesture IDs to the surface and the host's handle.
    pub(super) fn picture_controls(&self, s: &Screen, compact: bool) -> Div {
        let detail = &s.detail;
        let mut controls = col().flex_none();
        for (title, op, items, active) in [
            (
                "画面模式",
                "picture",
                &["标准", "游戏", "电影"][..],
                detail.picture,
            ),
            (
                "精密控光",
                "dimming",
                &["关", "低", "中", "高"][..],
                detail.dimming,
            ),
        ] {
            let surface = if compact { "inspector" } else { "options" };
            let group = format!("{surface}-{}-{op}", s.key);
            let track = self
                .track()
                .h(ui(36.))
                .when_else(compact, |r| r.flex_1().min_w_0(), |r| r.w(ui(232.)))
                .children(items.iter().enumerate().map(|(index, &label)| {
                    let action = Device(Op::Setting(s.key, op, index as u32));
                    self.choice(
                        &group,
                        &format!("{group}-{index}"),
                        Some(action),
                        index as i32 == active,
                    )
                    .child(txt(label, 13.))
                }));
            let label = if !compact && op == "picture" && detail.hdr {
                "画面模式 · HDR"
            } else {
                title
            };
            controls = controls.child(
                self.item(50., true)
                    .justify_between()
                    .child(txt(label, 14.).flex_none())
                    .child(track),
            );
        }
        controls
    }

    fn options_body(&self, l: &State, s: &Screen, port: Option<u32>) -> Div {
        let key = s.key;
        let set = move |name, value| Device(Op::Setting(key, name, value));
        let d = &s.detail;
        let mut body = col().gap(ui(6.)).min_w_0();
        if let Some(code) = port {
            if let Some(p) = s.ports.iter().find(|p| p.code == code) {
                body = body
                    .child(
                        txt(format!("{} · {}", s.name, p.label), 14.)
                            .text_color(self.sub)
                            .truncate(),
                    )
                    .when(
                        s.ports
                            .iter()
                            .any(|other| other.code != code && other.host >= 0),
                        |d| {
                            d.child(
                                txt("选择已分配的设备将互换接口归属。", 13.).text_color(self.sub),
                            )
                        },
                    )
                    .child(self.track().h(ui(42.)).children((0..2).map(|h| {
                        self.choice(
                            "mapping",
                            model::HOSTS[h],
                            Some(set(if h == 0 { "win" } else { "mac" }, code)),
                            p.host == h as i32,
                        )
                        .child(self.logo(h, 20.))
                        .child(model::HOSTS[h])
                    })))
                    .child(self.pill("恢复自动映射", set("auto", code), "reset"));
            }
            return body;
        }
        let mut header = format!(
            "{}{} · {}",
            if d.main { "主屏 · " } else { "" },
            s.kind_label(),
            s.channel
        );
        if !d.status.is_empty() && d.status != s.name {
            header.push_str(&format!(" · {}", d.status));
        }
        body = body.child(txt(header, 13.).text_color(self.sub).whitespace_normal());
        if s.smart_picture_available() {
            body = body.child(self.picture_controls(s, false));
        }
        if d.ddc {
            if d.contrast >= 0 && !s.off {
                let v = l
                    .pending_for(key, "contrast")
                    .map_or(d.contrast as u32, |r| r.value);
                body = body.child(
                    self.option_row(
                        "对比度",
                        row()
                            .w(ui(232.))
                            .child(self.slider("contrast", v, move |v| set("contrast", v)))
                            .child(txt(format!("{v}%"), 13.)),
                    ),
                );
            }
            body = body.child(self.option_row(
                "硬件能力",
                self.pill(
                    if d.probing {
                        "正在检测…"
                    } else {
                        "重新检测"
                    },
                    if d.probing {
                        Device(Op::Sync)
                    } else {
                        set("probe", 0)
                    },
                    "reset",
                ),
            ));
        }
        if d.multi || d.sync {
            body = body.child(
                self.option_row(
                    "多屏同步切源",
                    self.track()
                        .w(ui(128.))
                        .h(ui(34.))
                        .child(
                            self.choice("sync", "sync-off", Some(set("sync", 0)), !d.sync)
                                .child("关"),
                        )
                        .child(
                            self.choice("sync", "sync-on", Some(set("sync", 1)), d.sync)
                                .child("开"),
                        ),
                ),
            );
        }
        if s.physical() && !s.builtin && !s.ports.is_empty() {
            body = body.child(self.hardware_options(l, s));
        }
        if !d.phase.is_empty() {
            body = body.child(
                txt(d.phase.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            );
        }
        let mut actions = row().flex_wrap().gap(ui(8.)).mt(ui(6.));
        if s.physical() && !s.off {
            actions = actions
                .child(self.pill("识别屏幕", set("identify", 0), "monitor"))
                .when(
                    l.snapshot
                        .layout
                        .as_ref()
                        .is_some_and(|layout| layout.can_calibrate()),
                    |d| {
                        d.child(self.pill(
                            "校准屏幕",
                            Device(Op::Setting(0, "layout.start", 0)),
                            "layout",
                        ))
                    },
                );
        }
        if d.swap {
            actions = actions.child(self.pill("互换对应", set("swap", 0), "swap"));
        }
        if d.rebuild {
            actions = actions.child(self.pill("重建拓扑", set("rebuild", 0), "reset"));
        }
        if d.kind != "virtual" {
            actions = actions.child(self.pill(
                if d.ddc {
                    "调光与输入端口"
                } else {
                    "连接与修复"
                },
                set("tools", 0),
                "right",
            ));
        }
        body.child(actions.child(self.pill("复制兼容性报告", set("report", 0), "copy")))
            .child(self.live_status(l))
    }
}

pub(crate) fn options(k: &Kit) -> Option<Div> {
    with(|l| {
        if l.hardware_dialog.is_some() {
            return Some(k.hardware_options_dialog(l));
        }
        if let Some(key) = l.tools {
            return Some(tools::editor(k, l, key));
        }
        let (key, port) = l.options?;
        let s = l.screen(key)?;
        Some(
            row()
                .absolute()
                .inset_0()
                .size_full()
                .bg(rgba(0x10111828))
                .justify_center()
                .occlude()
                .child(
                    col()
                        .bg(k.surface(Finish::Popover))
                        .border_1()
                        .border_color(k.popup_edge())
                        .rounded(ui(28.))
                        .p(ui(20.))
                        .gap(ui(12.))
                        .w(ui(458.))
                        .max_w(relative(0.94))
                        .max_h(relative(0.94))
                        .shadow(k.live_modal_shadow())
                        .child(
                            row()
                                .child(
                                    bold(
                                        if port.is_some() {
                                            "信号源映射".to_owned()
                                        } else {
                                            s.name.clone()
                                        },
                                        17.,
                                    )
                                    .truncate(),
                                )
                                .child(div().flex_1())
                                .child(
                                    k.btn("close-options", Device(Op::Cancel), "x", "", false)
                                        .size(ui(32.))
                                        .p_0(),
                                ),
                        )
                        .child(
                            col()
                                .id("display-options")
                                .min_h_0()
                                .overflow_y_scroll()
                                .child(k.options_body(l, s, port)),
                        ),
                ),
        )
    })
    .flatten()
}
