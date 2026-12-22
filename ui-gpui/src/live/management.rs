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
    hdr: bool,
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
    fn kind_label(&self) -> &'static str {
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
    pub(super) fn mapping(&self, s: &Screen) -> Div {
        let key = s.key;
        let mut map = self
            .group(if s.builtin {
                "内置屏幕"
            } else {
                "信号源映射"
            })
            .flex_1()
            .min_h(ui(217.));
        if s.builtin {
            map = map.child(
                self.item(48., false)
                    .child(txt("所属设备", 13.).text_color(self.sub))
                    .child(div().flex_1())
                    .child(self.logo(LOCAL, 20.))
                    .child(model::HOSTS[LOCAL]),
            );
        }
        for p in &s.ports {
            let h = p.host;
            let name = if h < 0 {
                "未分配"
            } else {
                model::HOSTS[h as usize]
            };
            map = map.child(
                self.item(48., false)
                    .child(txt(p.label.clone(), 13.).truncate().text_color(self.sub))
                    .when(!s.off && p.code == s.input, |d| {
                        d.child(div().size(ui(6.)).rounded_full().bg(rgb(0x15996a)))
                    })
                    .child(div().flex_1())
                    .when(h >= 0, |d| d.child(self.logo(h as usize, 20.)))
                    .child(
                        self.btn(
                            &format!("map-{}-{}", key, p.code),
                            Device(Op::Options(key, Some(p.code))),
                            "",
                            "",
                            false,
                        )
                        .h(ui(34.))
                        .px(ui(12.))
                        .child(txt(name, 12.))
                        .child(self.icon("swap", 13.)),
                    ),
            );
        }
        map.child(
            txt(
                if s.builtin {
                    "内置屏幕由所属设备直接驱动。"
                } else if s.ports.is_empty() {
                    "无可切换信号源"
                } else if s.ports.len() == 1 {
                    "仅连接一个信号源。"
                } else {
                    "更换设备时，两个接口的归属将互换。"
                },
                12.,
            )
            .mt(ui(12.))
            .text_color(self.sub),
        )
    }
    pub(super) fn topo_mapping_card(
        &self,
        mon: &topology::TopoMonitor,
        topo: &topology::Topology,
        remote_only: bool,
    ) -> Div {
        let title = if remote_only && mon.builtin {
            "内置屏幕"
        } else {
            "信号源映射"
        };
        let mut header = row()
            .h(ui(25.))
            .justify_between()
            .child(bold(title, 17.));
        if !remote_only {
            header = header.child(
                act("mg-topo-jump", Action::Page(2))
                    .on_click(|_, _, _| dispatch(Action::LayoutTab(1)))
                    .h(ui(30.))
                    .px(ui(10.))
                    .rounded_full()
                    .bg(self.pad)
                    .gap(ui(5.))
                    .child(self.icon("topology", 14.))
                    .child(txt("连接拓扑", 12.).font_weight(FontWeight::MEDIUM)),
            );
        }
        let mut card = self.sheet().flex_1().min_h(ui(217.)).child(header);
        if remote_only && mon.builtin {
            let (host_id, host_name) = topo_owner_host(mon, topo);
            card = card.child(
                self.item(48., false)
                    .child(txt("所属设备", 13.).text_color(self.sub))
                    .child(div().flex_1())
                    .child(self.logo(host_id, 20.))
                    .child(txt(host_name, 13.).font_weight(FontWeight::MEDIUM)),
            );
        } else {
            let ports = topology::detected_ports(mon);
            if ports.is_empty() {
                let (host_id, host_name) = topo_owner_host(mon, topo);
                card = card.child(
                    self.item(48., false)
                        .child(txt("所属设备", 13.).text_color(self.sub))
                        .child(div().flex_1())
                        .child(self.logo(host_id, 20.))
                        .child(txt(host_name, 13.).font_weight(FontWeight::MEDIUM)),
                );
            } else {
                for (idx, p) in ports.into_iter().enumerate() {
                    let host_badge = if p.host >= 0 {
                        let hid = (p.host as usize).min(1);
                        let hname = topology::host_name_for(&topo.hosts, p.host)
                            .unwrap_or(model::HOSTS[hid])
                            .to_owned();
                        row()
                            .h(ui(28.))
                            .px(ui(10.))
                            .rounded_full()
                            .bg(self.pad)
                            .gap(ui(6.))
                            .child(self.logo(hid, 18.))
                            .child(txt(hname, 12.).font_weight(FontWeight::MEDIUM))
                    } else {
                        row()
                            .h(ui(28.))
                            .px(ui(10.))
                            .rounded_full()
                            .bg(self.pad)
                            .child(txt("未分配", 12.).text_color(self.sub))
                    };
                    card = card.child(
                        self.item(48., idx > 0)
                            .child(txt(p.label.clone(), 13.).truncate().text_color(self.sub))
                            .when(!mon.off && !mon.offline && p.active, |d| {
                                d.child(div().size(ui(6.)).rounded_full().bg(rgb(0x15996a)))
                            })
                            .child(div().flex_1())
                            .child(host_badge),
                    );
                }
            }
        }
        card.child(
            txt(
                if remote_only {
                    "此屏幕连接在对端电脑，由对端系统直接管理。"
                } else {
                    "可在「连接拓扑」中管理接口连接与合并关系。"
                },
                12.,
            )
            .mt(ui(12.))
            .text_color(self.sub),
        )
    }
    pub(super) fn option_row(&self, title: &str, body: impl IntoElement) -> Div {
        self.item(50., true)
            .child(txt(title.to_owned(), 14.))
            .child(div().flex_1())
            .child(body)
    }
    fn options_body(&self, l: &State, s: &Screen, port: Option<u32>) -> Div {
        let key = s.key;
        let set = move |name, value| Device(Op::Setting(key, name, value));
        let d = &s.detail;
        let mut body = col().gap(ui(6.)).min_w_0();
        if let Some(code) = port {
            if let Some(p) = s.ports.iter().find(|p| p.code == code) {
                body = body
                    .child(txt(format!("{} · {}", s.name, p.label), 14.).text_color(self.sub))
                    .child(self.track().h(ui(42.)).children((0..2).map(|h| {
                        self.segment(
                            "mapping",
                            model::HOSTS[h],
                            set(if h == 0 { "win" } else { "mac" }, code),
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
        body = body.child(txt(header, 13.).text_color(self.sub));
        if d.smart && d.connected && s.physical() && !s.off {
            for (label, op, items, active) in [
                (
                    if d.hdr {
                        "画面模式 · HDR"
                    } else {
                        "画面模式"
                    },
                    "picture",
                    &["标准", "游戏", "电影"][..],
                    d.picture,
                ),
                (
                    "精密控光",
                    "dimming",
                    &["关", "低", "中", "高"][..],
                    d.dimming,
                ),
            ] {
                body = body.child(
                    self.option_row(
                        label,
                        self.track()
                            .w(ui(232.))
                            .h(ui(36.))
                            .children(items.iter().enumerate().map(|(j, name)| {
                                self.segment(op, name, set(op, j as u32), active == j as i32)
                                    .child(txt(*name, 13.))
                            })),
                    ),
                );
            }
        }
        if d.ddc {
            if d.contrast >= 0 && !s.off {
                let v = l
                    .pending
                    .get(&key)
                    .filter(|r| r.op == "contrast")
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
                            self.segment("sync", "sync-off", set("sync", 0), !d.sync)
                                .child("关"),
                        )
                        .child(
                            self.segment("sync", "sync-on", set("sync", 1), d.sync)
                                .child("开"),
                        ),
                ),
            );
        }
        if !d.phase.is_empty() {
            body = body.child(txt(d.phase.clone(), 13.).text_color(self.sub));
        }
        let mut actions = row().flex_wrap().gap(ui(8.)).mt(ui(6.));
        if s.physical() && !s.off {
            actions = actions
                .child(self.pill("识别屏幕", set("identify", 0), "monitor"))
                .when(l.snapshot.layout.is_some(), |d| {
                    d.child(self.pill(
                        "校准屏幕",
                        Device(Op::Setting(0, "layout.start", 0)),
                        "layout",
                    ))
                });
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
                        .bg(k.bg)
                        .border_1()
                        .border_color(k.line)
                        .rounded(ui(28.))
                        .p(ui(20.))
                        .gap(ui(12.))
                        .w(ui(446.))
                        .max_h(relative(0.94))
                        .shadow(vec![shade(30., 80., 0x10122130)])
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
                                .overflow_y_scroll()
                                .child(k.options_body(l, s, port)),
                        ),
                ),
        )
    })
    .flatten()
}
