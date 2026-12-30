//! Single-display inspector. Keep host selection authoritative for both the map
//! and the inspector, including catalogue-only and remote monitors.
use super::*;
use panel::V27Route;
use std::rc::Rc;

pub(super) struct InspectorControl {
    pub(super) id: String,
    pub(super) title: &'static str,
    pub(super) label: String,
    pub(super) routes: Rc<[V27Route]>,
    pub(super) pending: bool,
    pub(super) disabled: bool,
    pub(super) width_bounds: (f32, f32),
}

pub(super) fn rotation_label(deg: u16) -> &'static str {
    match deg {
        90 => "90°",
        180 => "180°",
        270 => "270°",
        _ => "标准 (0°)",
    }
}

pub(super) fn inspector_direct_controls(
    l: &State,
    mon: Option<&TopoMonitor>,
    local: Option<&Screen>,
) -> [Option<InspectorControl>; 3] {
    let Some(s) = local
        .filter(|s| s.physical() && !s.off && s.has_mode())
        .filter(|_| mon.is_none_or(|m| m.active_on_local && !m.offline && !m.off))
    else {
        return [None, None, None];
    };
    let key = s.key;
    let pending_rot = l.pending_for(key, "rotation").is_some();
    let pending_mode = l.pending_for(key, "displayMode").is_some();
    let pending_hz = l.pending_for(key, "refreshRate").is_some();
    let screen_busy = l
        .pending
        .get(&PendingKey::Screen(key))
        .is_some_and(|r| !matches!(r.op, "light" | "contrast"));

    let rotation = (!s.builtin && s.can_rotate).then(|| {
        let items: Rc<[V27Route]> = [0u16, 90, 180, 270]
            .into_iter()
            .map(|deg| V27Route {
                id: format!("inspector-{key}-rot-{deg}"),
                host: rotation_label(deg).to_owned(),
                label: String::new(),
                active: s.rotation == deg,
                action: if s.rotation == deg {
                    None
                } else {
                    Some(Device(Op::Setting(key, "rotation", deg as u32)))
                },
            })
            .collect();
        InspectorControl {
            id: format!("inspector-{key}-rotation"),
            title: "旋转方向",
            label: rotation_label(s.rotation).to_owned(),
            routes: items,
            pending: pending_rot,
            disabled: screen_busy && !pending_rot,
            width_bounds: (168., 260.),
        }
    });

    let active_mode = active_display_mode(s);

    let mode = (!s.modes.is_empty()).then(|| {
        let label = if let Some(m) = active_mode {
            if m.hidpi {
                format!("{} × {} (HiDPI)", m.w, m.h)
            } else {
                format!("{} × {}", m.w, m.h)
            }
        } else {
            format!("{} × {}", s.width, s.height)
        };
        let items: Rc<[V27Route]> = s
            .modes
            .iter()
            .map(|m| {
                let sub = if m.hidpi {
                    "HiDPI".into()
                } else if m.px_w > 0 && m.px_h > 0 && (m.px_w != m.w || m.px_h != m.h) {
                    format!("{}×{}", m.px_w, m.px_h)
                } else {
                    String::new()
                };
                V27Route {
                    id: format!("inspector-{key}-mode-{}", m.id),
                    host: format!("{} × {}", m.w, m.h),
                    label: sub,
                    active: m.active,
                    action: if m.active {
                        None
                    } else {
                        Some(Device(Op::Setting(key, "displayMode", m.id)))
                    },
                }
            })
            .collect();
        (items.len() > 1 || items.iter().any(|r| r.action.is_some()) || pending_mode).then(|| {
            InspectorControl {
                id: format!("inspector-{key}-mode"),
                title: "分辨率",
                label,
                routes: items,
                pending: pending_mode,
                disabled: screen_busy && !pending_mode,
                width_bounds: (216., 300.),
            }
        })
    })
    .flatten();

    let hz = active_mode.filter(|m| !m.rates.is_empty()).and_then(|m| {
        let label = if s.hz > 0 {
            format!("{} Hz", s.hz)
        } else {
            "—".into()
        };
        let items: Rc<[V27Route]> = m
            .rates
            .iter()
            .map(|&rate| {
                let active = s.hz == rate as u32;
                V27Route {
                    id: format!("inspector-{key}-hz-{rate}"),
                    host: format!("{rate} Hz"),
                    label: String::new(),
                    active,
                    action: if active {
                        None
                    } else {
                        Some(Device(Op::Setting(key, "refreshRate", rate as u32)))
                    },
                }
            })
            .collect();
        (items.len() > 1 || items.iter().any(|r| r.action.is_some()) || pending_hz).then(|| {
            InspectorControl {
                id: format!("inspector-{key}-hz"),
                title: "刷新率",
                label,
                routes: items,
                pending: pending_hz,
                disabled: screen_busy && !pending_hz,
                width_bounds: (168., 240.),
            }
        })
    });

    [rotation, mode, hz]
}

pub(super) fn managed_rows(l: &State) -> Vec<ScreenRow> {
    let local = |screen: &Screen| {
        let mut r = ScreenRow::attached(l, screen, true, true);
        if !screen.physical() {
            r.host = screen.kind_label().to_string();
            r.card.asleep = true;
            r.card.power = None;
        }
        // A local screen missing from the topology can still be managed here.
        // Changing a legacy input from the inspector requires confirmation.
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
        // Only topology rows receive the tray's numbers. Virtual screens and
        // offline profiles must not reserve a number with their name suffix.
        number_rows(&mut rows[..topo.monitors.len()]);
        Scene::spatial_order(&mut rows);
        rows
    } else {
        let mut rows: Vec<_> = l.snapshot.attached_screens(false).map(local).collect();
        number_rows(&mut rows);
        rows.extend(
            l.snapshot
                .displays
                .iter()
                .filter(|s| !s.physical())
                .map(local),
        );
        rows
    }
}

fn inspector_measurements(r: &ScreenRow) -> (String, String) {
    let mm = |n: f64| format!("{n:.1}").trim_end_matches(".0").to_owned();
    let size = r
        .millimetres
        .map(|(w, h)| format!("{} × {} mm", mm(w), mm(h)));
    (
        r.inches().unwrap_or_else(|| "—".into()),
        size.unwrap_or_else(|| "—".into()),
    )
}

fn rename_action(s: &Screen) -> Option<Action> {
    if s.physical() {
        Some(Action::Modal(30))
    } else if s.detail.kind == "offline" {
        Some(Device(Op::Setting(s.key, "profileName", 0)))
    } else {
        None
    }
}

fn smart_status(s: &Screen) -> &'static str {
    let t = &s.detail.tools;
    if t.busy {
        "处理中…"
    } else if s.detail.connected {
        "本机已连接"
    } else if !t.paired && t.address.is_empty() {
        "本机未配置"
    } else if !(t.paired && t.ble || !t.address.is_empty() && t.adb) {
        "控制已关闭"
    } else {
        "控制离线"
    }
}

impl Kit {
    fn inspector_close(&self) -> Button {
        self.btn("inspector-close", Action::ToggleInspector, "x", "", false)
            .size(ui(30.))
            .flex_none()
            .p_0()
    }

    fn inspector_header(&self, r: &ScreenRow, local: Option<&Screen>) -> Div {
        // Soft-disconnected panels can retain a local cable without a screen key.
        let kind: &str = match local {
            Some(s) => s.kind_label(),
            None if r.card.asleep || r.needs_choice => r.host.as_str(),
            None if r.shared_rename => "共享显示器",
            None => "对端显示器",
        };
        let badge = row()
            .size(ui(27.))
            .flex_none()
            .rounded_full()
            .justify_center()
            .bg(self.surface(Finish::Highlight))
            .text_color(self.accent);
        row()
            .flex_none()
            .gap(ui(6.))
            .px(ui(3.))
            .py(ui(4.))
            .child(if r.number == 0 {
                badge.child(icon("monitor", 15.).text_color(self.accent))
            } else {
                badge.child(bold(r.number.to_string(), 13.))
            })
            .child(
                col()
                    .flex_1()
                    .min_w_0()
                    .gap(ui(2.))
                    .child(
                        bold(r.card.name.clone(), 15.)
                            .whitespace_normal()
                            .line_height(ui(19.))
                            .line_clamp(2)
                            .text_ellipsis(),
                    )
                    .when(
                        kind != r.card.name && !local.is_some_and(|s| s.detail.smart),
                        |d| d.child(txt(kind.to_owned(), 13.).text_color(self.sub)),
                    ),
            )
            .when_some(
                local
                    .and_then(rename_action)
                    .or_else(|| r.shared_rename.then_some(Action::Modal(30))),
                |d, action| {
                    d.child(
                        self.desk_link("inspector-rename", action)
                            .size(ui(30.))
                            .rounded_full()
                            .flex_none()
                            .child(icon("pencil", 15.).text_color(self.sub)),
                    )
                },
            )
            .child(self.inspector_close())
    }

    fn inspector_pair(&self, name: &'static str, value: String) -> Div {
        self.item(38., true)
            .justify_between()
            .gap(ui(6.))
            .child(txt(name, 13.).text_color(self.sub).flex_none())
            .child(
                txt(value, 13.)
                    .min_w_0()
                    .truncate()
                    .font_weight(FontWeight::MEDIUM),
            )
    }

    fn inspector_picker_row(&self, ctl: InspectorControl) -> Div {
        self.item(38., true)
            .justify_between()
            .gap(ui(8.))
            .child(txt(ctl.title, 13.).text_color(self.sub).flex_none())
            .child(self.inspector_picker_trigger(
                ctl.id,
                ctl.label,
                ctl.routes,
                ctl.width_bounds,
                ctl.pending,
                ctl.disabled,
            ))
    }

    fn inspector_info(
        &self,
        l: &State,
        r: &ScreenRow,
        mon: Option<&TopoMonitor>,
        local: Option<&Screen>,
    ) -> Div {
        let (res, hz) = if let Some(m) = mon {
            let [(_, res), (_, hz), _] = topo_info_rows(m, local);
            (res, hz)
        } else {
            let res = r
                .pixels
                .map_or_else(|| "—".into(), |(w, h)| format!("{w} × {h}"));
            let hz = local
                .filter(|s| s.has_mode() && s.hz > 0)
                .map_or_else(|| "—".into(), |s| format!("{} Hz", s.hz));
            (res, hz)
        };
        let (diagonal, size) = inspector_measurements(r);
        let [rotation_ctl, mode_ctl, hz_ctl] = inspector_direct_controls(l, mon, local);
        self.inspector_section("显示器信息")
            .when_some(rotation_ctl, |d, ctl| {
                d.child(self.inspector_picker_row(ctl))
            })
            .child(match mode_ctl {
                Some(ctl) => self.inspector_picker_row(ctl),
                None => self.inspector_pair("分辨率", res),
            })
            .child(match hz_ctl {
                Some(ctl) => self.inspector_picker_row(ctl),
                None => self.inspector_pair("刷新率", hz),
            })
            .child(self.inspector_pair("对角线", diagonal))
            .child(self.inspector_pair("物理尺寸", size))
    }

    fn inspector_link(
        &self,
        id: &str,
        label: &'static str,
        symbol: &'static str,
        action: Action,
        divider: bool,
    ) -> Button {
        self.desk_link(id, action)
            .justify_start()
            .gap(ui(9.))
            .w_full()
            .h(ui(40.))
            .flex_none()
            .when(divider, |d| d.border_t_1().border_color(self.line))
            .child(icon(symbol, 16.).text_color(self.sub))
            .child(
                txt(label, 13.)
                    .font_weight(FontWeight::MEDIUM)
                    .flex_1()
                    .min_w_0()
                    .truncate(),
            )
            .child(icon("right", 14.).text_color(self.sub))
    }

    fn inspector_catalogue(&self, s: &Screen) -> Div {
        let offline = s.detail.kind == "offline";
        let mut section = self
            .inspector_section(if offline {
                "离线配置"
            } else {
                "显示器信息"
            })
            .child(self.inspector_pair("类型", s.kind_label().into()));
        if offline {
            let status = if s.detail.status.is_empty() {
                "未连接".into()
            } else {
                s.detail.status.clone()
            };
            section = section.child(self.inspector_pair("连接状态", status));
        } else {
            section = section.child(self.inspector_pair("显示模式", s.spec()));
        }
        if !s.channel.is_empty() && s.channel != s.kind_label() {
            section = section.child(self.inspector_pair("通道", s.channel.clone()));
        }
        section.child(if offline {
            self.inspector_link(
                "inspector-repair",
                "连接与修复",
                "link",
                Device(Op::Setting(s.key, "tools", 0)),
                true,
            )
        } else {
            self.inspector_link(
                "inspector-probe",
                "刷新",
                "reset",
                Device(Op::Refresh),
                true,
            )
        })
    }

    // A profile here always belongs to the local host. In particular, a peer
    // panel seen via hardware discovery does not grant access to its settings.
    fn smart_inspector(&self, s: &Screen) -> Div {
        let t = &s.detail.tools;
        let key = s.key;
        let heading = if s.smart_picture_available() && s.detail.hdr {
            "智能屏幕 · HDR"
        } else {
            "智能屏幕"
        };
        let mut card = self
            .card()
            .rounded(ui(15.))
            .px(ui(13.))
            .py(ui(6.))
            .child(
                row()
                    .h(ui(38.))
                    .justify_between()
                    .child(bold(heading, 14.))
                    .child(txt(smart_status(s), 13.).text_color(if s.detail.connected {
                        self.accent
                    } else {
                        self.sub
                    })),
            )
            .when(s.smart_picture_available(), |c| {
                c.child(self.picture_controls(s, true))
            });
        if !t.busy {
            for (label, op, configured, enabled, setup, button) in [
                ("蓝牙", "ble", t.paired, t.ble, "pair", "手动配对"),
                (
                    "无线 ADB",
                    "adb",
                    !t.address.is_empty(),
                    t.adb,
                    "address",
                    "绑定地址",
                ),
            ] {
                let id = format!("inspector-{key}-{op}");
                let control = if configured {
                    self.toggle(
                        &id,
                        enabled,
                        Device(Op::Setting(key, op, u32::from(!enabled))),
                    )
                } else {
                    self.btn(&id, Device(Op::Setting(key, setup, 0)), "", button, false)
                        .h(ui(32.))
                        .px(ui(12.))
                };
                card = card.child(
                    self.item(44., true)
                        .justify_between()
                        .child(txt(label, 14.))
                        .child(control),
                );
            }
        }
        // Keep the multi-screen binding, diagnostics, and repair tools on
        // demand. The initial card never exposes addresses or device IDs.
        let label = match tools::smart_deploy_plan(t) {
            // Show the address and explicit deploy button before the Windows
            // host installs the companion service.
            tools::SmartDeployPlan::Ready { button_label } if !t.paired => button_label,
            _ => smart_tools_entry_label(s.detail.smart, t.paired).unwrap_or("连接与配对"),
        };
        card.child(self.inspector_link(
            "inspector-tools",
            label,
            "link",
            Device(Op::Setting(key, "tools", 0)),
            true,
        ))
        // Windows multiplexes the advanced tools' feedback across all panels.
        // Only the Mac host scopes this message to the selected display.
        .when(cfg!(target_os = "macos") && !t.feedback.is_empty(), |d| {
            d.child(
                txt(t.feedback.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal()
                    .py(ui(6.)),
            )
        })
    }

    fn inspector_ddc_tools(&self, s: &Screen) -> Option<Div> {
        (s.detail.ddc && !s.detail.smart && !s.builtin).then(|| {
            self.card()
                .rounded(ui(15.))
                .px(ui(13.))
                .py(ui(3.))
                .child(self.inspector_link(
                    "inspector-tools",
                    "调光与输入端口",
                    "sun",
                    Device(Op::Setting(s.key, "tools", 0)),
                    false,
                ))
        })
    }

    // The overview already owns these controls for its local screens. Only
    // render them here for displays that have no row on the local desk.
    fn inspector_extra_controls(
        &self,
        r: &ScreenRow,
        mon: Option<&TopoMonitor>,
        local: Option<&Screen>,
        width: f32,
    ) -> Div {
        let inner = (width - 28.).max(1.);
        let mut header = row().h(ui(44.)).justify_between().child(bold(
            if r.card.builtin_host.is_some() {
                "所属设备"
            } else {
                "信号源"
            },
            13.5,
        ));
        if !matches!(
            r.card.power,
            None | Some(V27Power::RemoteOnly | V27Power::Wake(None))
        ) {
            header = header.child(self.desk_power(r));
        }
        let mut section = self
            .card()
            .rounded(ui(15.))
            .px(ui(13.))
            .py(ui(6.))
            .child(header)
            .child(self.desk_routes(r, inner));
        let meter = if let Some(mon) = mon
            && (r.card.asleep || matches!(r.card.brightness, V27Brightness::Unavailable))
        {
            txt(topo_brightness_status(mon), 12.)
                .text_color(self.sub)
                .min_w_0()
                .truncate()
        } else {
            self.desk_meter(r, inner)
        };
        section = section.child(
            col()
                .mt(ui(10.))
                .border_t_1()
                .border_color(self.line)
                .py(ui(8.))
                .gap(ui(5.))
                .child(
                    txt(
                        local.map_or("亮度", |s| light_channel_label(&s.channel)),
                        12.,
                    )
                    .text_color(self.sub),
                )
                .child(meter),
        );
        section
    }

    pub(crate) fn live_manage(&self, l: &State, width: f32) -> Div {
        let rows = managed_rows(l);
        let (mon, local) = match resolve_manage_selection(l) {
            ManageSelection::TopoLocal { mon_id, screen_key } => {
                (l.topo_monitor(mon_id), l.screen(screen_key))
            }
            ManageSelection::TopoRemote { mon_id } => (l.topo_monitor(mon_id), None),
            ManageSelection::LocalScreen { screen_key } => (None, l.screen(screen_key)),
            ManageSelection::None => (None, None),
        };
        let mut body = col().w_full().gap(ui(10.)).flex_none();
        let Some(r) = rows.iter().find(|r| r.selected) else {
            return body
                .child(row().justify_end().child(self.inspector_close()))
                .child(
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
        body = body.child(self.inspector_header(r, local));
        if let Some(s) = local
            && !s.physical()
        {
            return body
                .child(self.inspector_catalogue(s))
                .child(self.live_status(l));
        }
        if let Some(s) = local.filter(|s| s.detail.smart && !s.builtin) {
            body = body.child(self.smart_inspector(s));
        } else if local.is_none()
            && mon.is_some_and(|m| !m.builtin && m.hardware_switch_kind == "smart")
        {
            body = body.child(
                self.inspector_section("智能屏幕")
                    .child(self.inspector_pair("本机识别", "未检测到".into()))
                    .when(l.hardware_available(), |d| {
                        d.child(self.inspector_link(
                            "inspector-hardware",
                            "硬件切源",
                            "monitor",
                            Device(Op::Hardware),
                            true,
                        ))
                    }),
            );
        }
        if !l.status_label().is_empty() {
            body = body.child(self.live_status(l));
        }
        body = body.child(self.inspector_info(l, r, mon, local));
        let listed = l.topo().is_none_or(|t| {
            mon.is_some_and(|m| overview_local_monitors(t).iter().any(|d| d.id == m.id))
        });
        if !listed {
            body = body.child(self.inspector_extra_controls(r, mon, local, width));
        }
        if let (Some(mon), Some(topo)) = (mon, l.topo()) {
            if mon.builtin {
                let owner = (mon.active_on_local
                    || mon.ports.iter().any(|p| p.host >= 0 && p.detected))
                .then(|| topo_owner_host(mon, topo));
                body = body.child(self.builtin_owner(owner));
            }
        } else if local.is_some_and(|s| s.builtin) {
            body = body.child(self.builtin_owner(Some((LOCAL, model::HOSTS[LOCAL].to_owned()))));
        }
        body.children(local.and_then(|s| self.inspector_ddc_tools(s)))
    }
}

#[cfg(test)]
mod tests {
    use super::{
        Action, Device, Op, Screen, Snapshot, State, inspector_measurements, managed_rows,
        rename_action,
    };
    use serde_json::json;

    fn screen(k: u32, name: &str, kind: &str) -> Screen {
        let mut s: Screen = serde_json::from_value(json!({
            "key":k, "name":name, "builtin":false, "width":1920, "height":1080,
            "hz":60,"mmW":530,"mmH":300,"channel":"DDC","light":50,
            "off":false,"canOff":false,"ports":[],"input":15,"writable":true
        }))
        .unwrap();
        s.detail.kind = kind.to_owned();
        s
    }

    #[test]
    fn inspector_accepts_ble_without_adb_and_never_redirects_an_explicit_target() {
        let mut s = screen(21, "Panel", "");
        s.detail.smart = true;
        assert_eq!(super::smart_status(&s), "本机未配置");
        assert!(!s.smart_picture_available());
        s.detail.tools.paired = true;
        assert_eq!(super::smart_status(&s), "控制已关闭");
        s.detail.tools.ble = true;
        assert_eq!(super::smart_status(&s), "控制离线");
        s.detail.connected = true;
        assert!(s.smart_picture_available());
        assert!(!s.detail.tools.adb);
        s.detail.tools.busy = true;
        assert!(!s.smart_picture_available());
        s.detail.tools.busy = false;
        let mut l = State::default();
        l.snapshot.displays.push(s.clone());
        assert_eq!(l.editor_target(0), Some(21));
        assert_eq!(l.editor_target(21), Some(21));
        assert_eq!(l.editor_target(22), None);
        s.off = true;
        assert!(!s.smart_picture_available());
        s.off = false;
        s.detail.kind = "offline".into();
        assert!(!s.smart_picture_available());
        s.detail.kind.clear();
        s.builtin = true;
        assert!(!s.smart_picture_available());
    }

    #[test]
    fn removed_target_during_discovery_keeps_cancel_without_selecting_a_sibling() {
        let mut state = State::default();
        let mut sibling = screen(21, "Panel", "");
        sibling.detail.smart = true;
        sibling.detail.tools.searching = true;
        state.tools = Some(22);
        let mut first = Snapshot::default();
        first.displays.push(sibling.clone());
        state.apply(first);
        assert!(state.ble_discovery_active());
        assert_eq!(state.tools, Some(22));
        assert_eq!(state.editor_target(22), None);
        sibling.detail.tools.searching = false;
        let mut second = Snapshot::default();
        second.displays.push(sibling);
        state.apply(second);
        assert_eq!(state.tools, None);
    }

    #[test]
    fn inspector_tracks_desk_selection_without_switching_inputs() {
        let mut l = State::default();
        let mut snapshot: Snapshot=serde_json::from_value(json!({
            "version":1,"session":1,"generation":1,"ack":0,"result":"","overflow":false,"displays":[],
            "layout":{"tiles":[],"warp":false,"recommended":false,"active":false,"initiator":false,
            "available":false,"undo":false,
            "topology":{"monitors":[
                {"id":1,"name":"Panel","displayKey":21,"desktopUm":[0,0,610000,340000]},
                {"id":2,"name":"Panel","desktopUm":[-340000,0,340000,610000]}
            ], "hosts":[{"id":0,"name":"Windows"},{"id":1,"name":"Mac","local":true}]}}
        })).unwrap();
        snapshot.displays = vec![
            screen(21, "Panel", ""),
            screen(2, "Unplugged (2)", "offline"),
            screen(3, "Virtual", "virtual"),
            screen(4, "Orphan", ""),
        ];
        l.apply(snapshot);
        let (local, other) = super::super::desk_rows(&l);
        assert_eq!(local.len(), 1);
        assert_eq!(local[0].select, Device(Op::SelectTopo(1)));
        assert_eq!(
            other.iter().map(|r| r.select).collect::<Vec<_>>(),
            [
                Device(Op::SelectTopo(2)),
                Device(Op::Select(2)),
                Device(Op::Select(3)),
                Device(Op::Select(4))
            ]
        );
        let rows = managed_rows(&l);
        assert_eq!(rows.len(), 5);
        assert_eq!(
            rows.iter().map(|r| r.number).collect::<Vec<_>>(),
            [2, 1, 0, 0, 0]
        );
        assert_eq!(rows[0].select, Device(Op::SelectTopo(2)));
        assert_eq!(rows[1].select, Device(Op::SelectTopo(1)));
        assert!(rows[1].selected);
        assert_ne!(rows[0].card.id, rows[2].card.id);
        for (i, key) in [(2, 2), (3, 3), (4, 4)] {
            assert_eq!(rows[i].select, Device(Op::Select(key)));
        }
        assert_eq!(
            inspector_measurements(&rows[0]),
            ("27.5″".into(), "340 × 610 mm".into())
        );
        l.select_topo_request(2);
        assert!(matches!(
            super::resolve_manage_selection(&l),
            super::ManageSelection::TopoRemote { mon_id: 2 }
        ));
        l.select_screen_request(2);
        let selected = managed_rows(&l)
            .into_iter()
            .filter(|r| r.selected)
            .map(|r| r.select)
            .collect::<Vec<_>>();
        assert_eq!(selected, [Device(Op::Select(2))]);
    }

    #[test]
    fn catalogue_actions_and_missing_dimensions_stay_distinct_from_physical_screens() {
        let mut l = State::default();
        let offline = screen(8, "Offline (1)", "offline");
        let virtual_screen = screen(9, "Virtual", "virtual");
        let mut local = screen(12, "External", "");
        local.mm_w = 0;
        local.mm_h = 0;
        assert_eq!(rename_action(&local), Some(Action::Modal(30)));
        assert_eq!(
            rename_action(&offline),
            Some(Device(Op::Setting(8, "profileName", 0)))
        );
        assert_eq!(rename_action(&virtual_screen), None);
        l.snapshot.displays = vec![offline, virtual_screen, local];
        let rows = managed_rows(&l);
        assert_eq!(rows[0].number, 1);
        assert_eq!(inspector_measurements(&rows[0]), ("—".into(), "—".into()));
        assert!(
            rows[1..]
                .iter()
                .all(|r| r.number == 0 && r.card.power.is_none())
        );
    }
}
