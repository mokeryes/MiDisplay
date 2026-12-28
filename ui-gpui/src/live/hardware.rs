//! Out-of-band input control. These handles refer to paired controllers, never
//! to an OS display, a topology endpoint, an address or an index in a list.
use super::*;

#[derive(Debug, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub(super) struct Hardware {
    panels: Vec<Panel>,
    busy: bool,
    #[serde(default)]
    cancel_id: u32,
    status: String,
    #[serde(default)]
    rebuild_supported: bool,
    #[serde(default)]
    rebuild_hint: String,
}

#[derive(Debug, Deserialize, PartialEq, Eq)]
struct Panel {
    id: u32,
    name: String,
    input: u32,
    online: bool,
    ports: Vec<u32>,
    #[serde(default, rename = "rebuildPorts")]
    rebuild_ports: Vec<u32>,
}

fn label(input: u32) -> &'static str {
    match input {
        23 => "HDMI 1",
        24 => "HDMI 2",
        29 => "DP",
        30 => "USB-C",
        _ => "未知",
    }
}

impl Hardware {
    pub(super) fn valid(&self) -> bool {
        let mut ids = HashSet::new();
        self.panels.len() <= 16
            && self.status.len() <= 2048
            && self.rebuild_hint.len() <= 1024
            && self.panels.iter().all(|p| {
                let mut ports = HashSet::new();
                p.id != 0
                    && ids.insert(p.id)
                    && !p.name.trim().is_empty()
                    && p.name.len() <= 1024
                    && !p.name.chars().any(char::is_control)
                    && matches!(p.input, 0 | 23 | 24 | 29 | 30)
                    && p.rebuild_ports.len() <= 4
                    && p.rebuild_ports.iter().all(|port| p.ports.contains(port))
                    && p.rebuild_ports.iter().collect::<HashSet<_>>().len() == p.rebuild_ports.len()
                    && p.ports.len() <= 4
                    && p.ports
                        .iter()
                        .all(|v| matches!(v, 23 | 24 | 29 | 30) && ports.insert(*v))
            })
    }

    fn visible(&self) -> bool {
        !self.panels.is_empty() || self.busy || !self.status.is_empty()
    }

    fn can_rebuild(&self, panel: &Panel) -> bool {
        self.rebuild_supported && panel.online && !panel.rebuild_ports.is_empty()
    }

    fn can_switch(&self, id: u32, port: u32) -> bool {
        !self.busy
            && self
                .panels
                .iter()
                .any(|p| p.id == id && p.online && p.ports.contains(&port))
    }
}

impl State {
    pub(crate) fn rebuild_action(&self, include_hint: bool) -> Option<Op> {
        if self.hardware_busy() {
            return None;
        }
        if let Some(key) = self.rebuild_target() {
            return Some(Op::Setting(key, "rebuild", 0));
        }
        let hw = self.snapshot.hardware.as_ref()?;
        (include_hint || hw.panels.iter().any(|p| hw.can_rebuild(p))).then_some(Op::ProxyRebuild)
    }

    pub(crate) fn hardware_available(&self) -> bool {
        self.snapshot
            .hardware
            .as_ref()
            .is_some_and(Hardware::visible)
    }

    pub(crate) fn hardware_busy(&self) -> bool {
        self.snapshot.hardware.as_ref().is_some_and(|hw| hw.busy)
            || self
                .pending
                .values()
                .any(|r| matches!(r.op, "hw.input" | "hw.rebuild" | "hw.cancel"))
    }

    pub(super) fn hardware_status(&self) -> Option<&str> {
        let hw = self.snapshot.hardware.as_ref()?;
        let show_result = (self.hardware_dialog == Some(HardwareDialog::Input)
            || self.hardware_feedback)
            && self.error.is_empty()
            && self.confirm.is_none()
            && !self.hardware_busy();
        (!hw.status.is_empty() && (hw.busy || show_result)).then_some(&hw.status)
    }

    pub(super) fn refresh_hardware(&mut self, hw: Option<&Hardware>) {
        // Losing the OS display is expected mid-handoff. Keep the recovery
        // dialog open, but invalidate confirmations after catalogue changes.
        if hw.is_none()
            || (self.hardware_dialog == Some(HardwareDialog::Input)
                && !hw.is_some_and(Hardware::visible))
        {
            self.hardware_dialog = None;
        }
        if hw.is_some_and(|h| !h.status.is_empty())
            && self.snapshot.hardware.as_ref().map(|h| &h.status) != hw.map(|h| &h.status)
        {
            self.error = "";
            self.hardware_feedback = true;
        }
        if matches!(
            self.confirm,
            Some(Op::Setting(_, "hw.input" | "hw.rebuild", _))
        ) && self.snapshot.hardware.as_ref() != hw
        {
            self.confirm = None;
        }
    }

    pub(super) fn take_hardware_confirmation(
        &mut self,
        id: u32,
        kind: &'static str,
        port: u32,
    ) -> Option<Op> {
        // A queued click must never approve another panel's newer choice.
        if matches!(kind, "hw.input" | "hw.rebuild")
            && self.confirm == Some(Op::Setting(id, kind, port))
        {
            self.confirm.take()
        } else {
            None
        }
    }

    pub(super) fn authorize_hardware(
        &mut self,
        id: u32,
        op: &'static str,
        value: u32,
        confirmed: bool,
    ) -> bool {
        let Some(hw) = &self.snapshot.hardware else {
            return false;
        };
        if self.hardware_dialog.is_none() {
            return false;
        }
        match op {
            "hw.cancel" => {
                hw.busy
                    && id != 0
                    && hw.cancel_id == id
                    && value == 0
                    && self.pending_for(id, op).is_none()
            }
            "hw.input" | "hw.rebuild" if !self.hardware_busy() && hw.can_switch(id, value) => {
                // A valid input is not necessarily a safe Mac rebuild target.
                let allowed = match self.hardware_dialog {
                    Some(HardwareDialog::Input) => op == "hw.input",
                    Some(HardwareDialog::Rebuild) => {
                        op == "hw.rebuild"
                            && hw.panels.iter().any(|p| {
                                p.id == id && hw.can_rebuild(p) && p.rebuild_ports.contains(&value)
                            })
                    }
                    None => false,
                };
                if !allowed {
                    return false;
                }
                if !confirmed {
                    self.confirm = Some(Op::Setting(id, op, value));
                    self.error = "";
                }
                confirmed
            }
            _ => false,
        }
    }
}

impl Kit {
    fn hardware_panel(&self, l: &State, panel: &Panel, title: String) -> Div {
        let id = panel.id;
        let rebuild = l.hardware_dialog == Some(HardwareDialog::Rebuild);
        let kind = if rebuild { "hw.rebuild" } else { "hw.input" };
        let current = if !panel.online {
            "控制离线".to_string()
        } else if panel.input == 0 {
            "当前输入未知".to_string()
        } else {
            format!("当前输入 {}", label(panel.input))
        };
        let mut card = self.card().flex_none().p(ui(14.)).gap(ui(10.)).child(
            row()
                .child(icon("monitor", 17.).text_color(self.sub))
                .child(bold(title, 14.).flex_1().min_w_0().whitespace_normal())
                .child(txt(current, 12.).flex_none().text_color(self.sub)),
        );
        if panel.online && panel.ports.is_empty() {
            return card.child(txt("未读取到支持的输入口", 12.).text_color(self.sub));
        }
        let mut buttons = row().flex_wrap().gap(ui(8.));
        let ports = if rebuild {
            &panel.rebuild_ports
        } else {
            &panel.ports
        };
        for &port in ports {
            let active = port == panel.input;
            let title = if active && !rebuild {
                format!("重试 {}", label(port))
            } else {
                label(port).to_owned()
            };
            if panel.online && !l.hardware_busy() {
                let op = Op::Setting(id, kind, port);
                buttons = buttons.child(
                    self.btn(
                        &if rebuild {
                            format!("hw-rebuild-{id}-{port}")
                        } else {
                            format!("hw-{id}-{port}")
                        },
                        Device(op),
                        "",
                        &title,
                        l.confirm == Some(op),
                    )
                    .h(ui(32.))
                    .flex_none(),
                );
            } else {
                buttons = buttons.child(
                    row()
                        .h(ui(32.))
                        .px(ui(13.))
                        .rounded_full()
                        .bg(self.pad)
                        .when(active && panel.online, |r| {
                            r.child(icon("check", 14.).text_color(self.accent))
                        })
                        .child(
                            bold(label(port), 13.).text_color(if active && panel.online {
                                self.accent
                            } else {
                                self.sub
                            }),
                        ),
                );
            }
        }
        card = card.child(buttons);
        if let Some(Op::Setting(selected, operation, port)) = l.confirm
            && selected == id
            && operation == kind
        {
            let note = if rebuild {
                "Windows 将切换这台显示器的输入并协助 Mac 重新连接两块外接屏。画面可能短暂中断。失败时将尝试回切，请备好遥控器。"
            } else {
                "切换至 Mac 时可能需要重建显示拓扑，期间画面会短暂中断。"
            };
            card = card
                .child(txt(note, 12.).text_color(self.sub).whitespace_normal())
                .child(self.btn(
                    &format!("hw-confirm-{id}-{port}"),
                    Device(Op::HardwareCommit(id, kind, port)),
                    "",
                    &format!(
                        "{} {}",
                        if rebuild {
                            "确认重建 ·"
                        } else if port == panel.input {
                            "确认重试"
                        } else {
                            "确认切换至"
                        },
                        label(port)
                    ),
                    true,
                ));
        }
        card
    }

    pub(super) fn hardware_options_dialog(&self, l: &State) -> Div {
        let Some(hw) = &l.snapshot.hardware else {
            return div();
        };
        let rebuild = l.hardware_dialog == Some(HardwareDialog::Rebuild);
        let ready = hw.panels.iter().any(|p| hw.can_rebuild(p));
        let instruction = if !rebuild {
            "仅切换所选显示器。以下是支持的输入口，实际接线请查看连接拓扑。"
        } else if l.hardware_busy() {
            "关闭此窗口不会中止操作。"
        } else if ready {
            "选择要接入 Mac 的显示器和实际连接 Mac 的输入口。由 Windows 代控，无需在 Mac 上配置 ADB。"
        } else if !hw.rebuild_hint.is_empty() {
            &hw.rebuild_hint
        } else {
            "暂无可重建的显示器。请确认 Windows 已连接、版本支持代控且两台显示器均已配置 ADB。"
        };
        let mut dialog = col()
            .bg(self.surface(Finish::Popover))
            .border_1()
            .border_color(self.popup_edge())
            .rounded(ui(28.))
            .p(ui(20.))
            .gap(ui(12.))
            .w(ui(464.))
            .max_w(relative(0.94))
            .max_h(relative(0.94))
            .shadow(self.live_modal_shadow())
            .child(
                row()
                    .flex_none()
                    .child(bold(
                        if rebuild {
                            "重建显示拓扑"
                        } else {
                            "硬件切源"
                        },
                        17.,
                    ))
                    .child(div().flex_1())
                    .child(
                        self.btn("hw-close", Device(Op::Cancel), "x", "", false)
                            .size(ui(32.))
                            .p_0(),
                    ),
            )
            .child(
                txt(instruction.to_owned(), 13.)
                    .whitespace_normal()
                    .flex_none()
                    .text_color(self.sub),
            );
        let status = l.status_label();
        if !status.is_empty() {
            dialog = dialog.child(
                txt(status.to_owned(), 13.)
                    .whitespace_normal()
                    .text_color(self.ink),
            );
        }
        if hw.busy && hw.cancel_id != 0 && l.pending_for(hw.cancel_id, "hw.cancel").is_none() {
            dialog = dialog.child(
                self.btn(
                    "hw-revert",
                    Device(Op::Setting(hw.cancel_id, "hw.cancel", 0)),
                    "",
                    "取消并回切",
                    false,
                )
                .flex_none(),
            );
        }
        row()
            .absolute()
            .inset_0()
            .size_full()
            .bg(rgba(0x10111828))
            .justify_center()
            .occlude()
            .child(
                dialog.child(
                    col()
                        .id("hw-panels")
                        .gap(ui(10.))
                        .min_h_0()
                        .overflow_y_scroll()
                        .children(
                            hw.panels
                                .iter()
                                .enumerate()
                                .filter(|(_, p)| {
                                    !rebuild || (!l.hardware_busy() && hw.can_rebuild(p))
                                })
                                .map(|(index, p)| {
                                    let name = if hw
                                        .panels
                                        .iter()
                                        .any(|q| q.id != p.id && q.name == p.name)
                                    {
                                        format!("档案 {} · {}", index + 1, p.name)
                                    } else {
                                        p.name.clone()
                                    };
                                    self.hardware_panel(l, p, name)
                                }),
                        ),
                ),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::{HardwareDialog, Op, PendingKey, Snapshot, State};
    use serde_json::json;

    fn snapshot(input: u32, cancel: u32) -> Snapshot {
        serde_json::from_value(json!({
            "version":1, "session":9, "generation":1, "displays":[],
            "overflow":false, "ack":0, "result":"",
            "hardware":{
                "panels":[
                    {"id":18,"name":"竖屏","online":true,"ports":[23,29],"input":input},
                    {"id":6,"name":"另一块屏幕","online":false,"ports":[23,29],"input":0}
                ],
                "busy":cancel!=0,"cancelId":cancel,"status":""
            }
        }))
        .unwrap()
    }

    fn open() -> State {
        let mut l = State::default();
        l.apply(snapshot(23, 0));
        l.hardware_dialog = Some(HardwareDialog::Input);
        l
    }

    fn proxy() -> Snapshot {
        let mut snap = snapshot(23, 0);
        let hw = snap.hardware.as_mut().unwrap();
        hw.rebuild_supported = true;
        hw.panels[0].rebuild_ports = vec![29];
        snap
    }

    #[test]
    fn manual_rebuild_requires_a_separate_confirmation_for_the_selected_port() {
        let mut l = open();
        let mut local = snapshot(23, 0);
        local.hardware.as_mut().unwrap().status = "切换完成".into();
        l.apply(local);
        l.hardware_dialog = Some(HardwareDialog::Rebuild);
        l.hardware_feedback = false;
        assert!(l.hardware_status().is_none());
        l.hardware_dialog = Some(HardwareDialog::Input);
        assert_eq!(l.rebuild_action(true), Some(Op::ProxyRebuild));
        assert_eq!(l.rebuild_action(false), None);
        l.apply(proxy());
        assert_eq!(l.rebuild_action(false), Some(Op::ProxyRebuild));
        assert!(!l.authorize_hardware(18, "hw.rebuild", 29, true));
        l.hardware_dialog = Some(HardwareDialog::Rebuild);
        assert!(!l.authorize_hardware(18, "hw.input", 29, true));
        for (id, port) in [(18, 23), (18, 30), (6, 29)] {
            assert!(!l.authorize_hardware(id, "hw.rebuild", port, true));
        }
        let op = Op::Setting(18, "hw.rebuild", 29);
        assert!(
            l.resolve_device_request(18, "hw.rebuild", 29, op, false)
                .is_none()
        );
        assert!(l.pending.is_empty());
        assert!(l.take_hardware_confirmation(18, "hw.input", 29).is_none());
        assert!(l.take_hardware_confirmation(18, "hw.rebuild", 23).is_none());
        assert_eq!(l.take_hardware_confirmation(18, "hw.rebuild", 29), Some(op));
        let req = l
            .resolve_device_request(18, "hw.rebuild", 29, op, true)
            .unwrap();
        assert_eq!((req.key, req.op, req.value), (18, "hw.rebuild", 29));
        assert!(l.hardware_busy());
        assert_eq!(l.rebuild_action(true), None);
        assert!(!l.authorize_hardware(18, "hw.rebuild", 29, true));
        assert!(!l.pending.contains_key(&PendingKey::Screen(18)));
    }

    #[test]
    fn losing_proxy_capability_or_port_invalidates_consent() {
        let mut l = open();
        l.hardware_dialog = Some(HardwareDialog::Rebuild);
        l.apply(proxy());
        assert!(!l.authorize_hardware(18, "hw.rebuild", 29, false));
        assert!(l.confirm.is_some());
        let mut stale = proxy();
        stale.hardware.as_mut().unwrap().rebuild_supported = false;
        l.apply(stale);
        assert!(l.confirm.is_none());
        assert!(!l.authorize_hardware(18, "hw.rebuild", 29, true));
        assert!(l.hardware_available());
        for ports in [vec![29, 29], vec![30], vec![0]] {
            let mut snap = proxy();
            snap.hardware.as_mut().unwrap().panels[0].rebuild_ports = ports;
            assert!(!snap.hardware.unwrap().valid());
        }
        l.apply(snapshot(29, 790));
        assert!(l.authorize_hardware(790, "hw.cancel", 0, false));
        l.apply(snapshot(23, 0));
        assert!(!l.authorize_hardware(790, "hw.cancel", 0, false));
    }

    #[test]
    fn recovery_never_addresses_the_selected_screen_or_calls_legacy_input() {
        let mut l = open();
        assert!(l.hardware_available() && l.snapshot.displays.is_empty());
        let ask = Op::Setting(18, "hw.input", 29);
        assert!(
            l.resolve_device_request(18, "hw.input", 29, ask, false)
                .is_none()
        );
        assert!(l.take_hardware_confirmation(6, "hw.input", 29).is_none());
        assert!(l.take_hardware_confirmation(18, "hw.input", 23).is_none());
        assert_eq!(l.take_hardware_confirmation(18, "hw.input", 29), Some(ask));
        let req = l
            .resolve_device_request(18, "hw.input", 29, ask, true)
            .unwrap();
        assert_eq!((req.key, req.op, req.value), (18, "hw.input", 29));
        assert!(l.hardware_busy());
        assert!(!l.pending.contains_key(&PendingKey::Screen(18)));
        assert!(
            l.resolve_device_request(18, "hw.input", 29, ask, true)
                .is_none()
        );
    }

    #[test]
    fn stale_confirmations_and_unavailable_hardware_are_rejected() {
        let mut l = open();
        for (key, code) in [(6, 29), (18, 0), (18, 24), (7, 29)] {
            assert!(!l.authorize_hardware(key, "hw.input", code, true));
        }
        assert!(!l.authorize_hardware(18, "hw.input", 29, false));
        assert!(l.confirm.is_some());
        l.apply(snapshot(29, 0));
        assert!(l.confirm.is_none());
        // DP can be selected but unlit. Keep both retry and return reachable.
        assert!(l.authorize_hardware(18, "hw.input", 29, true));
        assert!(l.authorize_hardware(18, "hw.input", 23, true));
        let mut bad = snapshot(29, 0);
        bad.hardware.as_mut().unwrap().panels[0].ports.push(29);
        l.apply(bad);
        assert!(!l.hardware_available());
        assert!(l.hardware_dialog.is_none());
        assert!(!l.authorize_hardware(18, "hw.input", 23, true));
    }

    #[test]
    fn only_current_handoff_can_be_cancelled_after_desktop_change() {
        let mut l = open();
        let mut next = snapshot(29, 420);
        next.generation += 1;
        l.apply(next);
        assert!(l.hardware_dialog.is_some() && l.hardware_busy());
        assert!(!l.authorize_hardware(18, "hw.input", 23, true));
        assert!(!l.authorize_hardware(419, "hw.cancel", 0, false));
        assert!(!l.authorize_hardware(420, "hw.cancel", 1, false));
        let cancel = Op::Setting(420, "hw.cancel", 0);
        let request = l
            .resolve_device_request(420, "hw.cancel", 0, cancel, false)
            .unwrap();
        assert_eq!(request.key, 420);
        assert!(!l.authorize_hardware(420, "hw.cancel", 0, false));
        let mut result = snapshot(23, 0);
        result.generation = 2;
        result.ack = request.request;
        result.result = "ok".to_owned();
        l.apply(result);
        assert!(!l.hardware_busy());
        assert!(!l.authorize_hardware(420, "hw.cancel", 0, false));
    }
}
