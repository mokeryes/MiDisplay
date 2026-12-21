use super::*;
use serde::Deserialize;
#[derive(Debug, Deserialize, PartialEq, Eq)]
struct Target {
    id: u32,
    label: String,
}
#[derive(Debug, Deserialize, PartialEq, Eq, Clone)]
pub(super) struct Level {
    pub label: String,
    pub value: u32,
    pub volume: bool,
    pub muted: bool,
}
#[derive(Debug, Deserialize, PartialEq, Eq, Clone)]
pub(super) struct Banner {
    pub kind: usize,
    pub title: String,
    pub detail: String,
    pub page: usize,
    #[serde(default)]
    pub screen: u32,
}
#[derive(Debug, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Preferences {
    login: bool,
    dock: bool,
    brightness: bool,
    debug: bool,
    pub hud: bool,
    pub files: bool,
    pub devices: bool,
    approval: bool,
    login_error: String,
    access: bool,
    bluetooth: bool,
    network: String,
    tap: bool,
    version: String,
    update: String,
    action: String,
    size: String,
    feedback: String,
    targets: Vec<Target>,
    selected: u32,
    pub(super) level: Option<Level>,
    pub(super) banner: Option<Banner>,
}
pub(super) fn pref(op: &'static str, v: u32) -> Action {
    Device(live::Op::Setting(0, op, v))
}
impl Kit {
    fn pref_row(&self, title: &str, desc: &str, op: &'static str, on: bool) -> Div {
        self.item(73., true)
            .child(self.line(title, desc))
            .child(self.live_switch(op, on, pref(op, u32::from(!on))))
    }
    pub(super) fn system_settings(&self, p: &Preferences) -> Div {
        let general = self
            .group("通用")
            .child(self.pref_row(
                "登录时启动",
                if p.login_error.is_empty() {
                    "自动启动 MiDisplay 并驻留菜单栏"
                } else {
                    &p.login_error
                },
                "pref.login",
                p.login,
            ))
            .when(p.approval, |r| {
                r.child(self.pill("在登录项中允许", pref("pref.approval", 0), "right"))
            })
            .child(self.pref_row(
                "在 Dock 中显示",
                "隐藏后可从菜单栏打开控制中心",
                "pref.dock",
                p.dock,
            ))
            .child(self.pref_row("传输通知", "文件送达后显示提醒", "pref.files", p.files));
        let keys = self
            .group("快捷键")
            .child(self.pref_row(
                "接管亮度键",
                if p.brightness && !p.tap {
                    "需要设备控制和数据访问权限"
                } else {
                    "亮度为 1 时再次长按减亮键熄屏"
                },
                "pref.brightness",
                p.brightness,
            ))
            .child(self.item(60., true).child(self.line("亮度键控制目标", "")))
            .child(
                row()
                    .flex_wrap()
                    .gap(px(8.))
                    .children(p.targets.iter().enumerate().map(|(i, t)| {
                        self.btn(
                            &format!("target-{i}"),
                            pref("pref.target", t.id),
                            "",
                            &t.label,
                            t.id == p.selected,
                        )
                    })),
            )
            .child(
                self.item(73., false)
                    .child(self.line("打开快捷面板", "⌘ 1 · MiDisplay 窗口内"))
                    .child(self.jump(4, "跨屏快捷键")),
            );
        let mut permissions = self.group("系统权限");
        for (name, op, status) in [
            (
                "设备控制和数据访问",
                "pref.access",
                if p.access {
                    "已授权"
                } else {
                    "需要授权"
                },
            ),
            (
                "蓝牙",
                "pref.bluetooth",
                if p.bluetooth {
                    "已授权"
                } else {
                    "尚未授权"
                },
            ),
            ("本地网络", "pref.network", &p.network),
        ] {
            permissions = permissions.child(
                self.item(66., true)
                    .child(self.line(name, status))
                    .child(self.btn(op, pref(op, 0), "right", "系统设置", false)),
            );
        }
        col()
            .gap(px(16.))
            .child(general)
            .child(keys)
            .child(permissions)
            .child(self.diagnostics(p))
    }
    fn diagnostics(&self, p: &Preferences) -> Div {
        self.group("诊断日志")
            .child(self.pref_row(
                "详细调试日志",
                &format!("已记录 {} · 自动轮转脱敏", p.size),
                "pref.debug",
                p.debug,
            ))
            .child(
                row()
                    .gap(px(8.))
                    .child(self.pill("打开目录", pref("pref.logs", 0), "folder"))
                    .child(self.pill("导出诊断日志", pref("pref.export", 0), "up"))
                    .child(self.pill("清空日志", pref("pref.clear", 0), "")),
            )
            .when(!p.feedback.is_empty(), |r| {
                r.child(txt(p.feedback.clone(), 12.).text_color(self.sub))
            })
    }
    pub(super) fn system_about(&self, p: &Preferences) -> Div {
        let mut update = self.item(78., true).child(self.line("软件更新", &p.update));
        if let Some((label, op)) = match p.action.as_str() {
            "install" => Some(("下载并安装", "pref.install")),
            "cancel" => Some(("取消下载", "pref.cancel")),
            "check" => Some(("检查更新", "pref.check")),
            _ => None,
        } {
            update = update.child(self.pill(label, pref(op, 0), ""))
        }
        col()
            .gap(px(16.))
            .child(
                self.sheet()
                    .child(
                        row()
                            .h(px(84.))
                            .gap(px(14.))
                            .child(art(5).size(px(42.)))
                            .child(self.line(
                                "MiDisplay",
                                &format!("版本 {} · GPUI · Apple Silicon", p.version),
                            )),
                    )
                    .child(update),
            )
            .child(self.diagnostics(p))
    }
}

#[cfg(test)]
mod tests {
    use super::{Banner, Level, Preferences};
    #[test]
    fn native_optional_fields_are_not_required() {
        let prefs:Preferences=serde_json::from_str(r#"{"login":false,"dock":true,"brightness":false,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":false,"bluetooth":false,"network":"检测中","tap":false,"version":"0","update":"","action":"check","size":"","feedback":"","targets":[{"id":42,"label":"跟随鼠标"}],"selected":42}"#).unwrap();
        assert!(prefs.banner.is_none() && prefs.level.is_none());
        assert_eq!(prefs.selected, prefs.targets[0].id);
    }
    #[test]
    fn notice_and_hud_are_independent() {
        let notice: Banner =
            serde_json::from_str(r#"{"kind":1,"page":4,"title":"跨屏","detail":""}"#).unwrap();
        let level: Level =
            serde_json::from_str(r#"{"label":"本机","value":32,"volume":true,"muted":true}"#)
                .unwrap();
        assert_eq!(notice.page, 4);
        assert!(level.volume && level.muted);
    }
}
