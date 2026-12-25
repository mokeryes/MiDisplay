use super::*;

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
struct Choice {
    id: u32,
    label: String,
}

#[derive(Debug, Default, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct Tools {
    address: String,
    feedback: String,
    backend: String,
    capabilities: String,
    inches: String,
    #[serde(default)]
    device_id: String,
    ble: bool,
    pub(super) paired: bool,
    adb: bool,
    scanning: bool,
    pub searching: bool,
    busy: bool,
    available: bool,
    repair: bool,
    gamma: bool,
    alpha: bool,
    peer: bool,
    addresses: Vec<Choice>,
    devices: Vec<Choice>,
    ports: Vec<Choice>,
    candidates: Vec<Choice>,
}

pub(super) fn bluetooth_status_subtitle(t: &Tools) -> Option<String> {
    if !t.paired {
        return None;
    }
    if !t.device_id.is_empty() {
        Some(format!("已完成 · 设备 ID: {}", t.device_id))
    } else {
        Some("已完成配对".to_owned())
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) enum SmartDeployPlan {
    Busy,
    Ready {
        button_label: &'static str,
    },
    NeedsAddress {
        guidance: &'static str,
        show_scan: bool,
    },
    Unavailable,
}

pub(super) fn smart_deploy_plan(t: &Tools) -> SmartDeployPlan {
    if t.busy {
        SmartDeployPlan::Busy
    } else if t.address.is_empty() {
        SmartDeployPlan::NeedsAddress {
            guidance: "绑定上方无线 ADB 地址后，即可使用「通过 ADB 一键配置（推荐）」自动安装蓝牙服务并完成配对",
            show_scan: !t.scanning,
        }
    } else if t.available {
        SmartDeployPlan::Ready {
            button_label: "通过 ADB 一键配置（推荐）",
        }
    } else {
        SmartDeployPlan::Unavailable
    }
}

#[derive(Clone)]
struct Binding {
    generation: u32,
    op: &'static str,
    value: u32,
    label: String,
}
struct BindingBadge {
    label: String,
    fill: Hsla,
}
impl Render for BindingBadge {
    fn render(&mut self, _: &mut Window, _: &mut Context<Self>) -> impl IntoElement {
        bold(self.label.clone(), 13.)
            .rounded_full()
            .px(ui(16.))
            .py(ui(8.))
            .bg(self.fill)
            .text_color(rgb(0xffffff))
    }
}
impl Binding {
    fn action(&self, generation: u32, target: u32) -> Option<Action> {
        (self.generation == generation && (self.op != "move" || self.value != target))
            .then_some(Device(Op::Setting(target, self.op, self.value)))
    }
}

impl State {
    pub(super) fn editor_target(&self, key: u32) -> Option<u32> {
        let valid = |s: &&Screen| s.detail.smart || s.detail.ddc;
        let id = if key == 0 { self.selected } else { key };
        self.screen(id)
            .filter(valid)
            .or_else(|| self.snapshot.displays.iter().find(valid))
            .map(|s| s.key)
    }
}

impl Kit {
    fn address_drag(&self, label: Button, binding: Binding) -> Button {
        let fill = self.surface(Finish::Badge);
        label
            .cursor_move()
            .when(self.liquid(), |b| {
                b.rounded(ui(8.))
                    .px(ui(5.))
                    .py(ui(3.))
                    .hover(|d| d.bg(self.surface(Finish::Control)))
                    .active(|d| d.bg(self.surface(Finish::Pressed)))
            })
            .when(self.m.soft, |b| {
                b.rounded(ui(5.))
                    .hover(|s| s.bg(self.pad))
                    .active(|s| s.shadow(self.shadow(true)))
            })
            .on_drag(binding, move |d, _, _, cx| {
                cx.new(|_| BindingBadge {
                    label: d.label.clone(),
                    fill,
                })
            })
    }

    fn tool_btn(&self, key: u32, label: &str, name: &'static str, value: u32) -> Button {
        self.btn(
            &format!("tool-{key}-{name}-{value}"),
            Device(Op::Setting(key, name, value)),
            "",
            label,
            false,
        )
        .h(ui(32.))
        .px(ui(12.))
    }
    fn tool_switch(&self, key: u32, op: &'static str, on: bool) -> Div {
        self.track()
            .w(ui(116.))
            .h(ui(34.))
            .children(["关", "开"].into_iter().enumerate().map(|(i, label)| {
                self.choice(
                    op,
                    &format!("{op}{i}"),
                    Some(Device(Op::Setting(key, op, i as u32))),
                    on == (i == 1),
                )
                .child(txt(label, 13.))
            }))
    }
    fn ddc_tools(&self, s: &Screen) -> Div {
        let t = &s.detail.tools;
        let key = s.key;
        let b = |name: &str, op, v| self.tool_btn(key, name, op, v);
        let mode = if t.alpha {
            2
        } else if t.gamma {
            1
        } else {
            0
        };
        let mut items = col()
            .gap(ui(12.))
            .child(
                row()
                    .child(bold(t.backend.clone(), 15.).truncate())
                    .child(div().flex_1())
                    .child(b("重新检测", "probe", 0)),
            )
            .child(
                txt(t.capabilities.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            )
            .child(
                self.track().h(ui(38.)).children(
                    ["自动", "Gamma", "遮罩"]
                        .into_iter()
                        .enumerate()
                        .map(|(i, label)| {
                            self.choice(
                                "backend",
                                label,
                                Some(Device(Op::Setting(key, "backend", i as u32))),
                                mode == i,
                            )
                            .child(txt(label, 13.))
                        }),
                ),
            )
            .child(self.option_row(
                "对角线",
                b(
                    &if t.inches.is_empty() {
                        "自动".into()
                    } else {
                        format!("{} 英寸", t.inches)
                    },
                    "inches",
                    0,
                ),
            ));
        if t.peer {
            items = items.child(b("从对端切回", "pull", 0));
        }
        if !t.ports.is_empty() || !t.candidates.is_empty() || t.backend.contains("DDC") {
            items = items.child(
                row()
                    .child(bold("输入端口", 15.))
                    .child(div().flex_1())
                    .child(b("添加", "portAdd", 0))
                    .child(b("还原默认", "portReset", 0)),
            );
            for p in &t.ports {
                items = items.child(
                    row()
                        .child(txt(p.label.clone(), 13.).truncate())
                        .child(div().flex_1())
                        .child(b("编辑", "portEdit", p.id))
                        .when(!p.label.ends_with(" · 本机"), |r| {
                            r.child(b("移除", "portRemove", p.id))
                        }),
                );
            }
            if !t.candidates.is_empty() {
                items = items.child(bold("端口学习", 15.).mt(ui(8.))).child(
                    txt(
                        "已排除本机锚定端口。试切前请确认可以用显示器按键切回。",
                        12.,
                    )
                    .text_color(self.sub),
                );
                for p in &t.candidates {
                    items = items.child(
                        row()
                            .child(txt(p.label.clone(), 13.).truncate())
                            .child(div().flex_1())
                            .child(b("试切", "learn", p.id))
                            .child(b("保存", "savePort", p.id)),
                    );
                }
            }
        }
        items.child(b("复制兼容性报告", "report", 0))
    }
    fn smart_tools(&self, l: &State, s: &Screen) -> Div {
        let key = s.key;
        let t = &s.detail.tools;
        let generation = l.snapshot.generation;
        let b = |name: &str, op, v| self.tool_btn(key, name, op, v);
        let mut items = col()
            .gap(ui(12.))
            .child(
                txt(s.detail.status.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            )
            .child(
                row()
                    .child(bold("无线 ADB", 15.))
                    .child(div().flex_1())
                    .when(!t.address.is_empty(), |d| {
                        d.child(self.tool_switch(key, "adb", t.adb))
                    }),
            );
        if !t.address.is_empty() {
            let drag = Binding {
                generation,
                op: "move",
                value: key,
                label: t.address.clone(),
            };
            items =
                items.child(
                    row()
                        .child(self.address_drag(
                            bold(t.address.clone(), 13.).truncate().id("address"),
                            drag,
                        ))
                        .child(div().flex_1())
                        .child(b("测试", "test", 0))
                        .child(b("编辑", "address", 0))
                        .when(s.physical(), |r| r.child(b("解绑", "unbind", 0))),
                );
        } else {
            items = items.child(b("输入地址", "address", 0));
        }
        items = items.child(
            row()
                .flex_wrap()
                .when_else(
                    t.scanning,
                    |r| r.child(txt("正在扫描…", 13.)),
                    |r| r.child(b("扫描局域网", "scan", 0)),
                )
                .child(b(
                    if cfg!(windows) {
                        "放行防火墙端口"
                    } else {
                        "本地网络权限"
                    },
                    "permissions",
                    0,
                ))
                .child(b("重启 ADB", "restart", 0)),
        );
        if s.physical() {
            for entry in &t.addresses {
                let drag = Binding {
                    generation,
                    op: "bind",
                    value: entry.id,
                    label: entry.label.clone(),
                };
                items = items.child(
                    row()
                        .child(
                            self.address_drag(
                                txt(entry.label.clone(), 13.)
                                    .truncate()
                                    .id(("ip", entry.id as usize)),
                                drag,
                            ),
                        )
                        .child(div().flex_1())
                        .child(b("绑定", "bind", entry.id)),
                );
            }
        }
        let ble_title = col()
            .gap(ui(2.))
            .flex_1()
            .min_w_0()
            .child(bold("蓝牙", 15.))
            .when_some(bluetooth_status_subtitle(t), |c, sub| {
                c.child(txt(sub, 12.).text_color(self.sub).truncate())
            });
        items = items.child(
            row()
                .gap(ui(13.))
                .min_h(ui(50.))
                .py(ui(8.))
                .flex_none()
                .border_t_1()
                .border_color(self.line)
                .child(ble_title)
                .when(t.paired, |r| r.child(self.tool_switch(key, "ble", t.ble))),
        );
        let deploy_plan = smart_deploy_plan(t);
        if let SmartDeployPlan::NeedsAddress {
            guidance,
            show_scan,
        } = deploy_plan
        {
            items = items.child(
                col()
                    .rounded(ui(14.))
                    .bg(self.surface(Finish::Highlight))
                    .p(ui(12.))
                    .gap(ui(10.))
                    .child(txt(guidance, 12.).text_color(self.sub).whitespace_normal())
                    .child(
                        row()
                            .flex_wrap()
                            .gap(ui(8.))
                            .child(
                                self.btn(
                                    &format!("tool-ble-guide-{key}-address"),
                                    Device(Op::Setting(key, "address", 0)),
                                    "",
                                    "输入地址",
                                    true,
                                )
                                .h(ui(32.))
                                .px(ui(12.)),
                            )
                            .when(show_scan, |r| {
                                r.child(
                                    self.btn(
                                        &format!("tool-ble-guide-{key}-scan"),
                                        Device(Op::Setting(key, "scan", 0)),
                                        "",
                                        "扫描局域网",
                                        false,
                                    )
                                    .h(ui(32.))
                                    .px(ui(12.)),
                                )
                            }),
                    ),
            );
        }
        if !t.busy {
            items = items.child(
                row()
                    .flex_wrap()
                    .gap(ui(8.))
                    .when_some(
                        match deploy_plan {
                            SmartDeployPlan::Ready { button_label } => Some(button_label),
                            _ => None,
                        },
                        |r, label| {
                            r.child(
                                self.btn(
                                    &format!("tool-{key}-deploy-0"),
                                    Device(Op::Setting(key, "deploy", 0)),
                                    "",
                                    label,
                                    true,
                                )
                                .h(ui(32.))
                                .px(ui(14.)),
                            )
                        },
                    )
                    .when(t.repair, |r| r.child(b("修复鉴权", "repair", 0)))
                    .child(b(
                        if t.searching {
                            "停止扫描"
                        } else {
                            "扫描蓝牙"
                        },
                        "discover",
                        0,
                    ))
                    .child(b("手动配对", "pair", 0)),
            );
        }
        if t.searching {
            for device in &t.devices {
                items = items.child(
                    row()
                        .child(txt(device.label.clone(), 13.).truncate())
                        .child(div().flex_1())
                        .child(b("配对", "pair", device.id)),
                );
            }
        }
        if !s.physical() {
            items = items.child(row().child(b("重命名", "profileName", 0)).child(b(
                "删除离线配置",
                "forget",
                0,
            )));
        }
        items
    }
    fn tool_content(&self, l: &State, key: u32) -> Div {
        let mut body = col().gap(ui(14.)).min_h_0();
        let Some(s) = l.screen(key) else {
            return body.child(txt("未发现可配置的外接屏", 14.));
        };
        let generation = l.snapshot.generation;
        let tabs = row()
            .id("tool-tabs")
            .flex_none()
            .py(ui(3.))
            .overflow_x_scroll()
            .children(
                l.snapshot
                    .displays
                    .iter()
                    .filter(|p| p.detail.smart || p.detail.ddc)
                    .map(|p| {
                        let id = p.key;
                        self.btn(
                            &format!("tool{id}"),
                            Device(Op::Setting(id, "tools", 0)),
                            "",
                            &p.name,
                            id == key,
                        )
                        .flex_none()
                        .when(p.detail.smart && p.physical(), |d| {
                            d.on_drop(move |drag: &Binding, _, _| {
                                if let Some(a) = drag.action(generation, id) {
                                    dispatch(a)
                                }
                            })
                        })
                    }),
            );
        body = body.child(tabs);
        if !s.detail.tools.feedback.is_empty() {
            body = body.child(
                txt(s.detail.tools.feedback.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            );
        }
        body.child(self.live_status(l)).child(
            col()
                .id(("tool-scroll", key as usize))
                .min_h_0()
                .overflow_y_scroll()
                .child(if s.detail.ddc {
                    self.ddc_tools(s)
                } else {
                    self.smart_tools(l, s)
                }),
        )
    }
}
pub(super) fn editor(k: &Kit, l: &State, key: u32) -> Div {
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
                .p(ui(22.))
                .gap(ui(14.))
                .w(ui(542.))
                .max_w(relative(0.94))
                .max_h(relative(0.9))
                .shadow(k.live_modal_shadow())
                .child(
                    row()
                        .child(bold(
                            if l.screen(key).is_some_and(|s| s.detail.ddc) {
                                "调光与输入端口"
                            } else {
                                "连接与修复"
                            },
                            17.,
                        ))
                        .child(div().flex_1())
                        .child(
                            k.btn("close-tools", Device(Op::Cancel), "x", "", false)
                                .size(ui(32.))
                                .p_0(),
                        ),
                )
                .child(k.tool_content(l, key)),
        )
}
#[cfg(test)]
mod tests {
    use super::{Binding, SmartDeployPlan, Tools, bluetooth_status_subtitle, smart_deploy_plan};

    #[test]
    fn binding_cannot_cross_generations_or_drop_on_itself() {
        let d = Binding {
            generation: 4,
            op: "move",
            value: 2,
            label: String::new(),
        };
        assert!(d.action(5, 3).is_none());
        assert!(d.action(4, 2).is_none());
        assert!(d.action(4, 3).is_some());
    }

    #[test]
    fn tools_json_deserializes_with_and_without_device_id() {
        let legacy = r#"{
            "address": "192.168.1.50:5555",
            "feedback": "",
            "backend": "",
            "capabilities": "",
            "inches": "",
            "ble": true,
            "paired": true,
            "adb": true,
            "scanning": false,
            "searching": false,
            "busy": false,
            "available": true,
            "repair": false,
            "gamma": false,
            "alpha": false,
            "peer": false,
            "addresses": [],
            "devices": [],
            "ports": [],
            "candidates": []
        }"#;
        let parsed_legacy: Tools = serde_json::from_str(legacy).unwrap();
        assert!(parsed_legacy.paired);
        assert_eq!(parsed_legacy.device_id, "");
        assert_eq!(
            bluetooth_status_subtitle(&parsed_legacy).as_deref(),
            Some("已完成配对")
        );

        let with_device_id = r#"{
            "address": "192.168.1.50:5555",
            "feedback": "",
            "backend": "",
            "capabilities": "",
            "inches": "",
            "device_id": "XMI-27U-A1B2",
            "ble": true,
            "paired": true,
            "adb": true,
            "scanning": false,
            "searching": false,
            "busy": false,
            "available": true,
            "repair": false,
            "gamma": false,
            "alpha": false,
            "peer": false,
            "addresses": [],
            "devices": [],
            "ports": [],
            "candidates": []
        }"#;
        let parsed_new: Tools = serde_json::from_str(with_device_id).unwrap();
        assert_eq!(parsed_new.device_id, "XMI-27U-A1B2");
        assert_eq!(
            bluetooth_status_subtitle(&parsed_new).as_deref(),
            Some("已完成 · 设备 ID: XMI-27U-A1B2")
        );
    }

    #[test]
    fn smart_deploy_plan_and_bluetooth_subtitle_cover_all_states() {
        let mut t = Tools::default();
        assert_eq!(bluetooth_status_subtitle(&t), None);

        // Unbound address & not scanning => guidance + quick scan button
        match smart_deploy_plan(&t) {
            SmartDeployPlan::NeedsAddress {
                guidance,
                show_scan,
            } => {
                assert!(guidance.contains("通过 ADB 一键配置（推荐）"));
                assert!(show_scan);
            }
            other => panic!("expected NeedsAddress, got {other:?}"),
        }

        // Unbound address while LAN scan is running => hide duplicate scan button
        t.scanning = true;
        assert!(matches!(
            smart_deploy_plan(&t),
            SmartDeployPlan::NeedsAddress {
                show_scan: false,
                ..
            }
        ));
        t.scanning = false;

        // Bound address + available => prominent one-click deploy button
        t.address = "192.168.1.88:5555".into();
        t.available = true;
        assert_eq!(
            smart_deploy_plan(&t),
            SmartDeployPlan::Ready {
                button_label: "通过 ADB 一键配置（推荐）",
            }
        );

        // Bound address + unavailable => no deploy button
        t.available = false;
        assert_eq!(smart_deploy_plan(&t), SmartDeployPlan::Unavailable);

        // Busy suppresses deploy & guidance
        t.available = true;
        t.busy = true;
        assert_eq!(smart_deploy_plan(&t), SmartDeployPlan::Busy);

        // Paired status subtitle with and without device_id
        t.paired = true;
        assert_eq!(bluetooth_status_subtitle(&t).as_deref(), Some("已完成配对"));
        t.device_id = "BLE-9F02".into();
        assert_eq!(
            bluetooth_status_subtitle(&t).as_deref(),
            Some("已完成 · 设备 ID: BLE-9F02")
        );
    }
}
