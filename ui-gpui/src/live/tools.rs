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
    ble: bool,
    paired: bool,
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

#[derive(Clone)]
struct Binding {
    generation: u32,
    op: &'static str,
    value: u32,
    label: String,
}
impl Render for Binding {
    fn render(&mut self, _: &mut Window, _: &mut Context<Self>) -> impl IntoElement {
        bold(self.label.clone(), 13.)
            .rounded_full()
            .px(ui(16.))
            .py(ui(8.))
            .bg(rgb(0x202124))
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
                self.segment(
                    op,
                    &format!("{op}{i}"),
                    Device(Op::Setting(key, op, i as u32)),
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
                    .child(bold(t.backend.clone(), 15.))
                    .child(div().flex_1())
                    .child(b("重新检测", "probe", 0)),
            )
            .child(txt(t.capabilities.clone(), 13.).text_color(self.sub))
            .child(
                self.track().h(ui(38.)).children(
                    ["自动", "Gamma", "遮罩"]
                        .into_iter()
                        .enumerate()
                        .map(|(i, label)| {
                            self.segment(
                                "backend",
                                label,
                                Device(Op::Setting(key, "backend", i as u32)),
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
            .child(txt(s.detail.status.clone(), 13.).text_color(self.sub))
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
            items = items.child(
                row()
                    .child(
                        bold(t.address.clone(), 13.)
                            .id("address")
                            .cursor_move()
                            .on_drag(drag, |d, _, _, cx| cx.new(|_| d.clone())),
                    )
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
                            txt(entry.label.clone(), 13.)
                                .id(("ip", entry.id as usize))
                                .cursor_move()
                                .on_drag(drag, |d, _, _, cx| cx.new(|_| d.clone())),
                        )
                        .child(div().flex_1())
                        .child(b("绑定", "bind", entry.id)),
                );
            }
        }
        items = items.child(
            self.item(50., true)
                .child(bold("蓝牙", 15.))
                .child(div().flex_1())
                .when(t.paired, |r| r.child(self.tool_switch(key, "ble", t.ble))),
        );
        if !t.busy {
            items = items.child(
                row()
                    .flex_wrap()
                    .when(t.available && !t.address.is_empty(), |r| {
                        r.child(b("一键部署", "deploy", 0))
                    })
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
        let mut body = col().gap(ui(14.));
        let Some(s) = l.screen(key) else {
            return body.child(txt("未发现可配置的外接屏", 14.));
        };
        let generation = l.snapshot.generation;
        let tabs = row().id("tool-tabs").overflow_x_scroll().children(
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
            body = body.child(txt(s.detail.tools.feedback.clone(), 13.).text_color(self.sub));
        }
        body.child(self.live_status(l)).child(
            col()
                .id(("tool-scroll", key as usize))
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
                .bg(k.bg)
                .border_1()
                .border_color(k.line)
                .rounded(ui(28.))
                .p(ui(22.))
                .gap(ui(14.))
                .w(ui(542.))
                .max_w(relative(0.94))
                .max_h(relative(0.9))
                .shadow(vec![shade(30., 80., 0x10122130)])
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
    use super::Binding;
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
}
