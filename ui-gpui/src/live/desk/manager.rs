//! Single-display inspector. Keep host selection authoritative for both the map
//! and the inspector, including catalogue-only and remote monitors.
use super::*;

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

fn display_choice(r: &ScreenRow) -> panel::V27Route {
    panel::V27Route {
        id: format!("inspect-{}", r.card.id),
        host: if r.number == 0 {
            r.card.name.clone()
        } else {
            format!("{}　{}", r.number, r.card.name)
        },
        label: String::new(),
        active: r.selected,
        action: (!r.selected).then_some(r.select),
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
                    .child(txt(kind.to_owned(), 11.5).text_color(self.sub)),
            )
            .when_some(local.and_then(rename_action), |d, action| {
                d.child(
                    self.desk_link("inspector-rename", action)
                        .size(ui(30.))
                        .rounded_full()
                        .flex_none()
                        .child(icon("pencil", 15.).text_color(self.sub)),
                )
            })
            .child(self.inspector_close())
    }

    fn inspector_pair(&self, name: &'static str, value: String) -> Div {
        self.item(38., true)
            .justify_between()
            .gap(ui(6.))
            .child(txt(name, 12.).text_color(self.sub).flex_none())
            .child(
                txt(value, 12.)
                    .min_w_0()
                    .truncate()
                    .font_weight(FontWeight::MEDIUM),
            )
    }

    fn inspector_info(
        &self,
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
        self.inspector_section("显示器信息")
            .child(self.inspector_pair("分辨率", res))
            .child(self.inspector_pair("刷新率", hz))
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
                txt(label, 12.5)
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

    fn inspector_actions(&self, s: &Screen) -> Div {
        let tools = smart_tools_entry_label(s.detail.smart, s.detail.tools.paired)
            .map(|label| (label, "link"))
            .or_else(|| s.detail.ddc.then_some(("调光与输入端口", "sun")));
        self.card()
            .rounded(ui(15.))
            .px(ui(13.))
            .py(ui(3.))
            .when_some(tools, |d, (label, symbol)| {
                d.child(self.inspector_link(
                    "inspector-tools",
                    label,
                    symbol,
                    Device(Op::Setting(s.key, "tools", 0)),
                    false,
                ))
            })
            .child(self.inspector_link(
                "inspector-options",
                "更多设置",
                "settings",
                Device(Op::Options(s.key, None)),
                tools.is_some(),
            ))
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

    pub(crate) fn live_manage(&self, l: &State, width: f32, overlay: bool) -> Div {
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
        if !rows.is_empty() && (overlay || !rows.iter().any(|r| r.selected)) {
            body = body.child(
                row()
                    .flex_none()
                    .child(txt("切换屏幕", 12.).text_color(self.sub).flex_none())
                    .child(col().flex_1().min_w_0().child(self.picker_trigger(
                        "inspector-display".into(),
                        "选择显示器",
                        false,
                        rows.iter().map(display_choice).collect(),
                    ))),
            );
        }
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
        body = body.child(self.inspector_info(r, mon, local));
        let listed = l.topo().is_none_or(|t| {
            mon.is_some_and(|m| overview_local_monitors(t).iter().any(|d| d.id == m.id))
        });
        if !listed {
            body = body.child(self.inspector_extra_controls(r, mon, local, width));
        }
        let mapping = if let (Some(mon), Some(topo)) = (mon, l.topo()) {
            self.topo_mapping_card(mon, topo, local.is_none())
        } else if let Some(s) = local {
            self.mapping(s)
        } else {
            return body;
        };
        body = body.child(mapping.when(
            l.snapshot.layout.is_some() && r.card.builtin_host.is_none(),
            |d| {
                d.child(self.inspector_link(
                    "inspector-topology",
                    "连接拓扑",
                    "topology",
                    Action::LayoutTab(1),
                    true,
                ))
            },
        ));
        body.when_some(local, |d, s| d.child(self.inspector_actions(s)))
            .when(!l.status_label().is_empty(), |d| {
                d.child(self.live_status(l))
            })
    }
}

#[cfg(test)]
mod tests {
    use super::{
        Action, Device, Op, Screen, Snapshot, State, display_choice, inspector_measurements,
        managed_rows, rename_action,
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
    fn picker_selects_topology_ids_and_catalogue_keys_without_switching_inputs() {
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
        let choices: Vec<_> = rows.iter().map(display_choice).collect();
        assert_eq!(choices.len(), 5);
        assert_eq!(
            rows.iter().map(|r| r.number).collect::<Vec<_>>(),
            [2, 1, 0, 0, 0]
        );
        assert_eq!(choices[0].action, Some(Device(Op::SelectTopo(2))));
        assert_eq!(choices[1].action, None);
        assert!(choices[1].active);
        assert_ne!(choices[0].id, choices[2].id);
        for (i, key) in [(2, 2), (3, 3), (4, 4)] {
            assert_eq!(choices[i].action, Some(Device(Op::Select(key))));
        }
        assert_eq!(
            inspector_measurements(&rows[0]),
            ("27.5″".into(), "340 × 610 mm".into())
        );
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
