use super::*;
use serde::Deserialize;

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
}
impl Entry {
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
}
impl Peers {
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
        "forget"=>"移除",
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
    fn peer_entry(&self, e: &Entry, border: bool, compact: bool) -> Div {
        let mut r = if compact {
            self.item(54., border)
        } else {
            self.detail_row(73., border)
        };
        if (0..=1).contains(&e.host) {
            r = r.child(self.bubble(46.).child(self.logo(e.host as usize, 27.)));
            if matches!(e.link.as_str(), "ethernet" | "wifi") {
                r = r.child(self.icon(&e.link, 16.));
            }
        }
        r = r.child(if compact {
            self.line(&e.title, &e.detail)
        } else {
            self.detail_line(&e.title, &e.detail)
        });
        if !e.link.is_empty() && e.actions.iter().any(|a| a == "disconnect") {
            r = r
                .child(self.jump(5, "剪贴板"))
                .child(self.jump(6, "文件传输"));
        }
        for op in e
            .actions
            .iter()
            .filter(|op| !compact || !matches!(op.as_str(), "dismiss" | "cancel"))
            .take(if compact { 1 } else { 3 })
        {
            if let Some((label, action)) = control(op, e.id) {
                let id = format!("peer-{}-{op}", e.id);
                r = r.child(if let Some(on) = e.enabled {
                    self.live_switch(&id, on, action)
                } else {
                    self.btn(&id, action, "", "", false)
                        .h(ui(34.))
                        .px(ui(12.))
                        .child(txt(e.action_label(op, label).to_owned(), 12.))
                });
            }
        }
        if let Some(v) = e.progress {
            col().child(r).child(
                div().bg(self.pad).rounded_full().h(ui(3.)).child(
                    div()
                        .rounded_full()
                        .bg(self.jade)
                        .h_full()
                        .w(relative(v.clamp(0, 100) as f32 / 100.)),
                ),
            )
        } else {
            r
        }
    }
    fn peer_rows(&self, data: &[Entry], empty: &str, compact: bool) -> Div {
        col()
            .when(
                data.is_empty() && (!self.liquid() || !empty.is_empty()),
                |d| {
                    d.child(
                        self.item(73., false)
                            .when(self.liquid() && !compact, |r| {
                                r.justify_center()
                                    .child(icon("info", 18.).text_color(self.sub))
                            })
                            .child(txt(empty.to_owned(), 13.).text_color(self.sub)),
                    )
                },
            )
            .children(
                data.iter()
                    .take(if compact { 2 } else { usize::MAX })
                    .enumerate()
                    .map(|(i, e)| self.peer_entry(e, i > 0, compact)),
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
        let mut body = col().gap(ui(16.));
        if !c.pending.is_empty() {
            body = body.child(
                self.group("连接请求")
                    .child(self.peer_rows(&c.pending, "", false)),
            )
        }
        body = body.child(
            self.sheet()
                .child(
                    row()
                        .gap(ui(8.))
                        .child(bold("已连接设备", 17.))
                        .child(self.count(c.connected_devices().count()))
                        .child(div().flex_1())
                        .child(self.pill("手动连接", command("peer.manual", 0), ""))
                        .child(self.pill(
                            if c.scanning {
                                "扫描中"
                            } else {
                                "重新扫描"
                            },
                            command("peer.scan", 0),
                            "reset",
                        )),
                )
                .child(self.peer_rows(&c.active, "暂无已连接设备", false))
                .child(
                    txt(c.status.clone(), 12.)
                        .text_color(self.sub)
                        .when(self.liquid(), |d| d.whitespace_normal()),
                ),
        );
        for (name, entries) in [
            ("共享显示器", &c.relay),
            ("附近设备", &c.nearby),
            ("信任记录", &c.trusted),
        ] {
            if !entries.is_empty() || name == "附近设备" {
                body = body.child(
                    self.group(name)
                        .child(self.peer_rows(entries, "未发现附近设备", false))
                        .when(name == "附近设备", |d| {
                            d.child(
                                self.pill(
                                    if cfg!(windows) {
                                        "放行防火墙端口"
                                    } else {
                                        "本地网络权限"
                                    },
                                    command("peer.network", 0),
                                    "",
                                )
                                .when(self.liquid(), |b| b.self_end()),
                            )
                        }),
                )
            }
        }
        body.child(
            self.group("共享功能")
                .child(
                    self.item(65., false)
                        .child(self.line("屏幕排列", "调整跨屏位置与接缝"))
                        .child(self.jump(2, "前往排列")),
                )
                .child(
                    self.item(73., false)
                        .child(self.line("键鼠共享", "在相邻屏幕间移动指针"))
                        .child(self.jump(4, "管理")),
                )
                .child(self.peer_rows(&c.sharing, "", false)),
        )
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
                            self.accent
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
                        self.accent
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
                    .child(self.peer_rows(&c.keyboard, "", false)),
            )
            .child(
                self.group("紧急收回").child(
                    self.item(73., false)
                        .child(self.line("连续按三次 Esc", "收回本机指针并暂停自动跨屏")),
                ),
            )
    }
    pub(super) fn peer_records(&self, c: &Peers, files: bool) -> Div {
        let mut body = col()
            .gap(ui(16.))
            .child(self.group("共享功能").child(self.peer_rows(
                &c.sharing,
                if self.liquid() {
                    "暂无可用的共享功能"
                } else {
                    ""
                },
                false,
            )));
        if files {
            body = body.child(self.group("接收位置").child(self.peer_rows(
                &c.directory,
                if self.liquid() {
                    "未读取到接收位置"
                } else {
                    ""
                },
                false,
            )))
        }
        body.child(
            self.sheet()
                .child(
                    row()
                        .justify_between()
                        .child(bold(
                            if files {
                                "传输动态与历史"
                            } else {
                                "剪贴板历史"
                            },
                            17.,
                        ))
                        .when(!files && !c.clipboard.is_empty(), |r| {
                            r.child(self.pill("清空", command("peer.clear", 0), ""))
                        }),
                )
                .child(self.peer_rows(
                    if files { &c.transfers } else { &c.clipboard },
                    "暂无记录",
                    false,
                )),
        )
    }
    pub(crate) fn peer_panel(&self, c: &Peers) -> Div {
        let active = c.connected();
        let mut devices = self.track().rounded(ui(16.)).h(ui(62.));
        if let Some(e) = active {
            let h = e.host as usize;
            devices = devices.child(
                self.segment("peers", "connected-peer", Peer(h), self.m.peer == Some(h))
                    .rounded(ui(13.))
                    .child(self.logo(h, 28.))
                    .child(
                        col()
                            .min_w_0()
                            .child(txt(e.title.clone(), 13.).truncate())
                            .when(e.link != "unknown", |d| d.child(self.icon(&e.link, 16.))),
                    ),
            );
        } else {
            devices = devices.justify_center().child(self.go(3, "连接设备"))
        }
        let mut body = col().gap(ui(10.)).child(
            self.card()
                .p(ui(16.))
                .gap(ui(9.))
                .child(
                    row()
                        .justify_between()
                        .child(bold("已连接设备", 14.))
                        .child(
                            txt(if active.is_some() { "1 台" } else { "0 台" }, 12.)
                                .text_color(self.sub),
                        ),
                )
                .child(devices),
        );
        for (name, page, rows) in [
            ("剪贴板历史", 5, &c.clipboard),
            ("文件传输", 6, &c.transfers),
        ] {
            body = body.child(
                self.card()
                    .min_h(ui(if page == 6 { 174. } else { 164. }))
                    .p(ui(16.))
                    .gap(ui(6.))
                    .child(
                        row()
                            .justify_between()
                            .child(bold(name, 14.))
                            .child(self.go(page, if page == 5 { "全部" } else { "历史" })),
                    )
                    .child(self.peer_rows(
                        if active.is_some() { rows } else { &[] },
                        "暂无记录",
                        true,
                    )),
            )
        }
        body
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
}
