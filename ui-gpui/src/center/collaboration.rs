use super::*;
use serde::Deserialize;

mod history;

#[derive(Debug, Deserialize, PartialEq, Eq)]
struct Entry {
    id: u32,
    title: String,
    detail: String,
    host: i32,
    link: String,
    actions: Vec<String>,
    #[serde(rename = "permissionLabel")]
    permission_label: Option<String>,
    enabled: Option<bool>,
    progress: Option<i32>,
    // A display-only handle identifies a peer across connection and trust rows.
    // Action handles are still independently validated by the native host.
    device: Option<u32>,
    #[serde(default)]
    kind: String,
    #[serde(default)]
    stamp: u64,
    #[serde(default, deserialize_with = "history::thumbnail")]
    thumbnail: Option<std::sync::Arc<Image>>,
}
impl Entry {
    fn same_device(&self, other: &Self) -> bool {
        self.device
            .is_some_and(|id| id != 0 && Some(id) == other.device)
    }
    fn action_label<'a>(&'a self, op: &str, fallback: &'a str) -> &'a str {
        if op == "permission" {
            return self.permission_label.as_deref().unwrap_or(fallback);
        }
        fallback
    }
}

#[derive(Debug, Deserialize, PartialEq, Eq)]
pub(crate) struct Peers {
    active: Vec<Entry>,
    nearby: Vec<Entry>,
    trusted: Vec<Entry>,
    relay: Vec<Entry>,
    keyboard: Vec<Entry>,
    sharing: Vec<Entry>,
    pending: Vec<Entry>,
    clipboard: Vec<Entry>,
    transfers: Vec<Entry>,
    directory: Vec<Entry>,
    scanning: bool,
    status: String,
    #[serde(default)]
    pub(crate) mouse_speed: Option<u32>,
    #[serde(default)]
    pub(crate) source_mouse_speed: Option<u32>,
}
impl Peers {
    fn devices(&self) -> Vec<(&Entry, Option<&Entry>)> {
        let active = self
            .active
            .iter()
            .map(|e| (e, self.trusted.iter().find(|s| s.same_device(e))));
        let offline = self
            .trusted
            .iter()
            .filter(|s| !self.active.iter().any(|e| e.same_device(s)))
            .map(|s| (s, Some(s)));
        active.chain(offline).collect()
    }
    pub(crate) fn quick_kvm(&self) -> Option<(&str, bool, Action)> {
        let peer = self.connected()?;
        let cross = self
            .keyboard
            .iter()
            .find(|row| row.actions.iter().any(|a| a == "cross"))?;
        Some((&peer.title, cross.enabled?, command("peer.cross", cross.id)))
    }
    pub(super) fn connected_devices(&self) -> impl Iterator<Item = (&str, i32)> {
        self.active
            .iter()
            .filter(|e| !e.link.is_empty())
            .map(|e| (e.title.as_str(), e.host))
    }
    fn connected(&self) -> Option<&Entry> {
        self.active.iter().find(|a| !a.link.is_empty())
    }
}

fn command(op: &'static str, id: u32) -> Action {
    Device(live::Op::Setting(0, op, id))
}
pub(crate) fn mouse_speed(val: u32) -> Action {
    command("peer.mouse_speed", val.clamp(25, 200))
}
fn control(op: &str, id: u32) -> Option<(&'static str, Action)> {
    if op == "reveal" {
        return Some((
            if cfg!(windows) {
                "在资源管理器中显示"
            } else {
                "在访达中显示"
            },
            command("peer.reveal", id),
        ));
    }
    macro_rules! actions {
  ($($key:literal=>$label:literal),*) => {match op {
   $($key=>Some(($label,command(concat!("peer.",$key),id))),)*
   _=>None
  }}
 }
    actions!(
        "connect"=>"连接",
        "disconnect"=>"断开",
        "reconnect"=>"重连",
        "approve"=>"信任",
        "reject"=>"拒绝",
        "resumeSlot"=>"连接",
        "forget"=>"移除信任",
        "push"=>"切至对端",
        "pull"=>"切回本机",
        "cross"=>"跨屏",
        "follow"=>"跟随",
        "lock"=>"锁定",
        "unlock"=>"解锁",
        "reclaim"=>"收回指针",
        "resetKey"=>"恢复默认",
        "record"=>"录制",
        "stopKey"=>"取消",
        "check"=>"刷新",
        "permission"=>"授权",
        "sync"=>"同步",
        "paste"=>"粘贴到接收目录",
        "discard"=>"忽略",
        "open"=>"打开",
        "choose"=>"更改",
        "copy"=>"复制",
        "pause"=>"暂停",
        "resume"=>"继续",
        "cancel"=>"取消",
        "dismiss"=>"移除")
}
impl Kit {
    fn peer_control(&self, e: &Entry, op: &str) -> Option<Button> {
        let (label, action) = control(op, e.id)?;
        let id = format!("peer-{}-{op}", e.id);
        Some(if let Some(on) = e.enabled {
            self.live_switch(&id, on, action)
        } else {
            self.btn(&id, action, "", "", false)
                .h(ui(34.))
                .px(ui(12.))
                .flex_none()
                .child(txt(e.action_label(op, label).to_owned(), 12.5))
        })
    }

    fn peer_entry(&self, e: &Entry, border: bool) -> Div {
        self.detail_row(67., border)
            .when((0..=1).contains(&e.host), |r| {
                r.child(self.bubble(42.).child(self.logo(e.host as usize, 25.)))
            })
            .child(self.detail_line(&e.title, &e.detail))
            .children(e.actions.iter().filter_map(|op| self.peer_control(e, op)))
    }

    fn peer_rows(&self, data: &[Entry]) -> Div {
        col().children(
            data.iter()
                .enumerate()
                .map(|(i, e)| self.peer_entry(e, i > 0)),
        )
    }
    pub(super) fn peer_summary(&self, c: &Peers) -> Div {
        match c.connected() {
            Some(e) => self
                .item(73., false)
                .child(self.bubble(46.).child(self.logo(e.host as usize, 27.)))
                .child(self.line(&e.title, &e.detail))
                .when(e.link != "unknown", |r| r.child(self.icon(&e.link, 16.)))
                .child(self.jump(3, "详情")),
            None => self
                .item(73., false)
                .child(self.line("暂无已连接设备", &c.status)),
        }
    }
    pub(super) fn peer_list(&self, c: &Peers) -> Div {
        let devices = c.devices();
        let mut body = col().gap(ui(16.));
        if !c.pending.is_empty() {
            body = body.child(self.group("连接请求").child(self.peer_rows(&c.pending)));
        }
        let status = !c.status.is_empty()
            && !matches!(c.status.as_str(), "已连接" | "未连接")
            && !c.active.iter().any(|e| e.detail == c.status);
        let mut list = self.sheet().child(
            row()
                .child(bold("我的设备", 17.))
                .child(self.count(devices.len()))
                .child(div().flex_1())
                .child(self.pill("手动连接", command("peer.manual", 0), "plus"))
                .child(self.pill(
                    if c.scanning {
                        "扫描中"
                    } else {
                        "重新扫描"
                    },
                    command("peer.scan", 0),
                    "reset",
                )),
        );
        if devices.is_empty() {
            list = list.child(
                self.item(58., false)
                    .child(txt("暂无已配对设备", 13.).text_color(self.sub)),
            );
        }
        for (i, (e, slot)) in devices.into_iter().enumerate() {
            let connected = !e.link.is_empty();
            let trusted = slot.is_some();
            let badge = if connected {
                "已连接"
            } else if trusted {
                "已信任"
            } else {
                "未连接"
            };
            let subtitle = if matches!(
                e.detail.as_str(),
                "已连接" | "未连接" | "已信任" | "当前设备"
            ) {
                ""
            } else {
                e.detail.as_str()
            };
            list =
                list.child(
                    self.detail_row(72., i > 0)
                        .child(
                            self.bubble(44.)
                                .flex_none()
                                .child(self.logo(e.host.max(0) as usize, 26.)),
                        )
                        .child(
                            col()
                                .flex_1()
                                .min_w_0()
                                .gap(ui(4.))
                                .child(bold(e.title.clone(), 15.).truncate())
                                .child(
                                    row()
                                        .gap(ui(6.))
                                        .when(matches!(e.link.as_str(), "ethernet" | "wifi"), |r| {
                                            r.child(self.icon(&e.link, 15.))
                                        })
                                        .child(txt(badge, 13.).flex_none().text_color(
                                            if connected { self.accent } else { self.sub },
                                        ))
                                        .when(!subtitle.is_empty(), |r| {
                                            r.child(
                                                txt(subtitle.to_owned(), 13.)
                                                    .text_color(self.sub)
                                                    .truncate(),
                                            )
                                        }),
                                ),
                        )
                        .children(
                            e.actions
                                .iter()
                                .filter(|op| op.as_str() != "forget")
                                .filter_map(|op| self.peer_control(e, op)),
                        )
                        .children(slot.and_then(|s| {
                            s.actions
                                .iter()
                                .find(|o| o.as_str() == "forget")
                                .and_then(|op| self.peer_control(s, op))
                        })),
                );
        }
        body = body.child(list.when(status, |d| {
            d.child(
                txt(c.status.clone(), 13.)
                    .text_color(self.sub)
                    .whitespace_normal(),
            )
        }));
        let nearby = c
            .nearby
            .iter()
            .filter(|e| !c.trusted.iter().chain(&c.active).any(|s| s.same_device(e)))
            .collect::<Vec<_>>();
        body = body.child(
            self.sheet()
                .child(
                    row()
                        .child(bold("附近设备", 17.))
                        .when(nearby.is_empty(), |r| {
                            r.child(
                                txt(
                                    if c.scanning {
                                        "正在搜索"
                                    } else {
                                        "未发现设备"
                                    },
                                    13.,
                                )
                                .text_color(self.sub),
                            )
                        })
                        .child(div().flex_1())
                        .child(self.pill(
                            if cfg!(windows) {
                                "放行防火墙端口"
                            } else {
                                "本地网络权限"
                            },
                            command("peer.network", 0),
                            "",
                        )),
                )
                .children(
                    nearby
                        .into_iter()
                        .enumerate()
                        .map(|(i, e)| self.peer_entry(e, i > 0)),
                ),
        );
        if !c.relay.is_empty() {
            body = body.child(self.group("共享显示器").child(self.peer_rows(&c.relay)));
        }
        body
    }
    pub(super) fn peer_keyboard(&self, c: &Peers) -> Div {
        let active = c.connected();
        let linked = c.quick_kvm().is_some_and(|(_, enabled, _)| enabled);
        let device = |local: bool| {
            let host = if local {
                if cfg!(windows) { 0 } else { 1 }
            } else {
                active.map_or(-1, |peer| peer.host)
            };
            let name = if local {
                "本机"
            } else {
                active.map_or("未连接", |e| e.title.as_str())
            };
            let glyph = match host {
                0 => "monitor",
                1 => "laptop",
                _ => "link",
            };
            col()
                .items_center()
                .gap(ui(10.))
                .flex_1()
                .min_w_0()
                .child(
                    row()
                        .justify_center()
                        .w(ui(84.))
                        .h(ui(64.))
                        .rounded(ui(20.))
                        .bg(self.surface(if local || linked {
                            Finish::Highlight
                        } else {
                            Finish::Control
                        }))
                        .child(icon(glyph, 36.).text_color(if local || linked {
                            self.ink
                        } else {
                            self.sub
                        })),
                )
                .child(bold(name.to_owned(), 13.).max_w(ui(210.)).when_else(
                    self.liquid(),
                    |d| {
                        d.whitespace_normal()
                            .text_center()
                            .line_clamp(2)
                            .text_ellipsis()
                    },
                    |d| d.truncate(),
                ))
        };
        let diagram = row()
            .h(ui(160.))
            .rounded(ui(19.))
            .bg(self.surface(Finish::Track))
            .my(ui(14.))
            .gap(ui(10.))
            .child(device(true))
            .child(
                col()
                    .items_center()
                    .gap(ui(8.))
                    .child(icon("transfer", 24.).text_color(if linked {
                        self.jade
                    } else {
                        self.sub
                    }))
                    .child(
                        txt(
                            if linked {
                                "跨屏已开启"
                            } else if active.is_some() {
                                "跨屏已关闭"
                            } else {
                                "等待连接"
                            },
                            12.,
                        )
                        .text_color(self.sub),
                    ),
            )
            .child(device(false));
        col()
            .gap(ui(16.))
            .child(
                self.sheet()
                    .child(
                        row()
                            .justify_between()
                            .h(ui(32.))
                            .child(bold("跨设备控制", 17.))
                            .child(self.btn(
                                "peer-arrange",
                                LayoutTab(0),
                                "layout",
                                "空间排列",
                                false,
                            )),
                    )
                    .child(diagram)
                    .child(self.peer_rows(&c.keyboard)),
            )
            .child(
                self.group("紧急收回").child(
                    self.item(73., false)
                        .child(self.line("连续按三次 Esc", "收回本机指针并暂停自动跨屏")),
                ),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::{Device, Peers, control, live};
    #[test]
    fn stale_actions_cannot_fall_through_to_display_commands() {
        assert!(control("power", 42).is_none());
        assert!(matches!(
            control("resume", 42),
            Some((_, Device(live::Op::Setting(0, "peer.resume", 42))))
        ));
    }
    #[test]
    fn service_upgrade_reuses_the_allowlisted_permission_command() {
        let entry: super::Entry = serde_json::from_value(serde_json::json!({
            "id":42,"title":"系统输入服务","detail":"需要更新","host":-1,"link":"",
            "actions":["permission","check"],"permissionLabel":"更新服务"
        }))
        .unwrap();
        let (label, action) = control("permission", entry.id).unwrap();
        assert_eq!(entry.action_label("permission", label), "更新服务");
        assert_eq!(entry.action_label("check", "刷新"), "刷新");
        assert!(matches!(
            action,
            Device(live::Op::Setting(0, "peer.permission", 42))
        ));
    }
    #[test]
    fn paired_is_not_connected() {
        let mut c:Peers=serde_json::from_str(r#"{"active":[{"id":5,"title":"Mac","detail":"","host":1,"link":"","actions":["reconnect"]}],"nearby":[],"trusted":[],"relay":[],"keyboard":[],"sharing":[],"pending":[],"clipboard":[],"transfers":[],"directory":[],"scanning":false,"status":""}"#).unwrap();
        assert!(c.connected().is_none());
        c.active[0].link = "wifi".into();
        assert_eq!(c.connected().unwrap().id, 5);
    }
    #[test]
    fn mouse_speed_fields_default_and_command_clamps() {
        let legacy: Peers = serde_json::from_str(
            r#"{"active":[],"nearby":[],"trusted":[],"relay":[],"keyboard":[],"sharing":[],"pending":[],"clipboard":[],"transfers":[],"directory":[],"scanning":false,"status":""}"#,
        )
        .unwrap();
        assert_eq!(legacy.mouse_speed, None);
        assert_eq!(legacy.source_mouse_speed, None);

        let modern: Peers = serde_json::from_str(
            r#"{"active":[],"nearby":[],"trusted":[],"relay":[],"keyboard":[],"sharing":[],"pending":[],"clipboard":[],"transfers":[],"directory":[],"scanning":false,"status":"","mouse_speed":135,"source_mouse_speed":69}"#,
        )
        .unwrap();
        assert_eq!(modern.mouse_speed, Some(135));
        assert_eq!(modern.source_mouse_speed, Some(69));

        assert!(matches!(
            super::mouse_speed(10),
            Device(live::Op::Setting(0, "peer.mouse_speed", 25))
        ));
        assert!(matches!(
            super::mouse_speed(125),
            Device(live::Op::Setting(0, "peer.mouse_speed", 125))
        ));
        assert!(matches!(
            super::mouse_speed(500),
            Device(live::Op::Setting(0, "peer.mouse_speed", 200))
        ));
    }
}
