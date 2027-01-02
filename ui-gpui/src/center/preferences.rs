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
    #[serde(default)]
    pub detail: Option<String>,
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
#[derive(Debug, Clone, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase", default)]
pub(crate) struct EngineDiagnostics {
    pub abi_version: String,       // "1.0 (0x00010000)"
    pub audio_backend: String,     // "rustSyncV3" | "legacy"
    pub kvm_backend: String,       // "rustCoreV3" | "legacy"
    pub transfer_backend: String,  // "rustCoreV3" | "legacy"
    pub transfer_protocol: String, // "v3-blake3-lz4" | "v2-legacy"
    pub kvm_polling_hz: u32,       // 0 | 250 | 500 | 1000
    pub peer_rtt_us: i32,          // min_peer_rtt_us (-1 为未连接)
}
#[derive(Debug, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
struct InputService {
    detail: String,
    action: String,
}

#[derive(Debug, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub(crate) struct Preferences {
    login: bool,
    #[allow(dead_code)]
    dock: bool,
    brightness: bool,
    debug: bool,
    pub hud: bool,
    pub files: bool,
    pub devices: bool,
    approval: bool,
    login_error: String,
    access: bool,
    input_service: Option<InputService>,
    wheel_smooth: Option<bool>,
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
    #[serde(default)]
    #[allow(dead_code)]
    pub brightness_up_key: String,
    #[serde(default)]
    #[allow(dead_code)]
    pub brightness_down_key: String,
    pub(super) level: Option<Level>,
    pub(super) banner: Option<Banner>,
    #[serde(default)]
    pub engine: Option<EngineDiagnostics>,
}
impl Preferences {
    fn wheel_smooth_for_host(&self, macos: bool) -> Option<bool> {
        self.wheel_smooth.filter(|_| macos)
    }

    fn permission_row<'a>(
        &'a self,
        windows: bool,
        op: &str,
        fallback: &'a str,
    ) -> (&'a str, &'a str) {
        if windows && op == "pref.access" {
            if let Some(service) = &self.input_service {
                return (&service.detail, &service.action);
            }
        }
        (fallback, "系统设置")
    }
}

#[cfg(any(windows, test))]
fn windows_brightness_key_labels<'a>(
    brightness_enabled: bool,
    up_key: &'a str,
    down_key: &'a str,
) -> (&'a str, &'a str) {
    let both_empty = up_key.is_empty() && down_key.is_empty();
    let up_desc = if !up_key.is_empty() {
        up_key
    } else if brightness_enabled && both_empty {
        "默认 F15"
    } else {
        "未设置"
    };
    let down_desc = if !down_key.is_empty() {
        down_key
    } else if brightness_enabled && both_empty {
        "默认 F14"
    } else {
        "未设置"
    };
    (up_desc, down_desc)
}

pub(super) fn pref(op: &'static str, v: u32) -> Action {
    Device(live::Op::Setting(0, op, v))
}
impl Kit {
    fn pref_row(&self, title: &str, desc: &str, op: &'static str, on: bool) -> Div {
        self.detail_row(73., true)
            .child(self.detail_line(title, desc))
            .child(self.live_switch(op, on, pref(op, u32::from(!on))))
    }
    fn wheel_settings(&self, smooth: bool, access: bool) -> Div {
        self.group("鼠标滚轮")
            .child(self.pref_row(
                "平滑滚动",
                "平滑本机和跨屏鼠标滚轮，保留触控板手势",
                "pref.wheelSmooth",
                smooth,
            ))
            .when(!access, |g| {
                g.child(
                    self.detail_row(66., true)
                        .child(self.detail_line("设备控制和数据访问", "授权后滚轮设置生效"))
                        .child(self.btn(
                            "pref.access",
                            pref("pref.access", 0),
                            "right",
                            "系统设置",
                            false,
                        )),
                )
            })
    }
    pub(super) fn system_settings(&self, p: &Preferences) -> Div {
        let general = self
            .group("启动与显示")
            .child(self.pref_row(
                "登录时启动",
                if p.login_error.is_empty() {
                    if cfg!(windows) {
                        "自动启动 MiDisplay 并驻留系统托盘"
                    } else {
                        "自动启动 MiDisplay 并驻留菜单栏"
                    }
                } else {
                    &p.login_error
                },
                "pref.login",
                p.login,
            ))
            .when(p.approval, |r| {
                r.child(
                    self.pill("在登录项中允许", pref("pref.approval", 0), "right")
                        .when(self.liquid(), |b| b.self_end().mb(ui(8.))),
                )
            });
        #[cfg(target_os = "macos")]
        let general = general.child(self.pref_row(
            "在 Dock 中显示",
            "隐藏后可从菜单栏打开控制中心",
            "pref.dock",
            p.dock,
        ));
        if self.m.settings_tab == 0 {
            let notifications = self
                .group("通知")
                .child(self.pref_row("文件送达通知", "接收文件后显示提醒", "pref.files", p.files))
                .child(self.pref_row(
                    "设备连接通知",
                    "设备连接或断开时显示提醒",
                    "pref.devices",
                    p.devices,
                ))
                .child(
                    self.detail_row(66., true)
                        .child(self.detail_line("通知与浮层", "预览通知、亮度和音量浮层"))
                        .child(self.pill("预览", Page(9), "right")),
                );
            return col()
                .gap(ui(14.))
                .child(general)
                .when_some(
                    p.wheel_smooth_for_host(cfg!(target_os = "macos")),
                    |d, smooth| d.child(self.wheel_settings(smooth, p.access)),
                )
                .child(notifications);
        }
        if self.m.settings_tab == 1 {
            let keys = self.group("快捷键");
            #[cfg(windows)]
            let keys = {
                let (up_desc, down_desc) = windows_brightness_key_labels(
                    p.brightness,
                    p.brightness_up_key.as_str(),
                    p.brightness_down_key.as_str(),
                );
                keys.child(
                    self.detail_row(66., true)
                        .child(self.detail_line("增加亮度快捷键", up_desc))
                        .child(self.pill("录制", pref("pref.recordBrightnessUp", 0), ""))
                        .when(!p.brightness_up_key.is_empty(), |r| {
                            r.child(self.pill("清除", pref("pref.clearBrightnessUp", 0), ""))
                        }),
                )
                .child(
                    self.detail_row(66., true)
                        .child(self.detail_line("降低亮度快捷键", down_desc))
                        .child(self.pill("录制", pref("pref.recordBrightnessDown", 0), ""))
                        .when(!p.brightness_down_key.is_empty(), |r| {
                            r.child(self.pill("清除", pref("pref.clearBrightnessDown", 0), ""))
                        }),
                )
            };
            return keys.child(
                self.detail_row(66., true)
                    .child(self.detail_line("跨屏快捷键", ""))
                    .child(self.jump(4, "键鼠共享")),
            );
        }
        let mut permissions = self.group("系统权限");
        let perm_items = if cfg!(windows) {
            [
                (
                    "系统输入服务 (UAC / 任务管理器)",
                    "pref.access",
                    if p.access {
                        "已授权"
                    } else {
                        "需要授权"
                    },
                ),
                (
                    "蓝牙电台",
                    "pref.bluetooth",
                    if p.bluetooth {
                        "已授权"
                    } else {
                        "尚未授权"
                    },
                ),
                ("Windows 防火墙协同端口", "pref.network", p.network.as_str()),
            ]
        } else {
            [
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
                ("本地网络", "pref.network", p.network.as_str()),
            ]
        };
        for (name, op, fallback) in perm_items {
            let (status, action) = p.permission_row(cfg!(windows), op, fallback);
            permissions = permissions.child(
                self.detail_row(66., true)
                    .child(self.detail_line(name, status))
                    .when(!action.is_empty(), |r| {
                        r.child(self.btn(op, pref(op, 0), "right", action, false))
                    }),
            );
        }
        col()
            .gap(ui(16.))
            .child(permissions)
            .child(self.diagnostics(p))
    }
    fn diagnostics(&self, p: &Preferences) -> Div {
        fn field(v: &str) -> &str {
            if v.is_empty() { "—" } else { v }
        }
        self.group("诊断日志")
            .when_some(p.engine.as_ref(), |d, eng| {
                let rtt = if eng.peer_rtt_us < 0 {
                    "未连接".to_owned()
                } else {
                    format!("{:.1} ms", eng.peer_rtt_us as f64 / 1000.0)
                };
                d.child(
                    col()
                        .mt(ui(10.))
                        .mb(ui(12.))
                        .px(ui(14.))
                        .py(ui(12.))
                        .gap(ui(6.))
                        .rounded(ui(14.))
                        .bg(self.pad)
                        .border_1()
                        .border_color(self.line)
                        .child(
                            row()
                                .justify_between()
                                .child(bold("Rust Core ABI", 12.))
                                .child(
                                    txt(field(&eng.abi_version).to_owned(), 12.)
                                        .text_color(self.sub),
                                ),
                        )
                        .child(
                            row()
                                .flex_wrap()
                                .justify_between()
                                .gap(ui(8.))
                                .child(
                                    txt(
                                        format!(
                                            "音频 {} · KVM {} · 传输 {} ({})",
                                            field(&eng.audio_backend),
                                            field(&eng.kvm_backend),
                                            field(&eng.transfer_backend),
                                            field(&eng.transfer_protocol),
                                        ),
                                        12.,
                                    )
                                    .text_color(self.sub),
                                )
                                .child(
                                    txt(
                                        format!("KVM 轮询 {} Hz · RTT {rtt}", eng.kvm_polling_hz),
                                        12.,
                                    )
                                    .text_color(self.sub),
                                ),
                        ),
                )
            })
            .child(self.pref_row(
                "详细调试日志",
                &format!("已记录 {} · 自动轮转脱敏", p.size),
                "pref.debug",
                p.debug,
            ))
            .child(
                row()
                    .gap(ui(8.))
                    .when(self.liquid(), |d| d.flex_wrap().mt(ui(8.)))
                    .child(self.pill("打开目录", pref("pref.logs", 0), "folder"))
                    .child(self.pill("导出诊断日志", pref("pref.export", 0), "up"))
                    .child(self.pill("清空日志", pref("pref.clear", 0), "")),
            )
            .when(!p.feedback.is_empty(), |r| {
                r.child(
                    txt(p.feedback.clone(), 12.)
                        .text_color(self.sub)
                        .when(self.liquid(), |d| d.whitespace_normal().mt(ui(8.))),
                )
            })
    }
    pub(super) fn system_about(&self, p: &Preferences) -> Div {
        let mut update = self
            .detail_row(78., true)
            .child(self.detail_line("软件更新", &p.update));
        if let Some((label, op)) = match p.action.as_str() {
            "install" => Some(("下载并安装", "pref.install")),
            "cancel" => Some(("取消下载", "pref.cancel")),
            "check" => Some(("检查更新", "pref.check")),
            _ => None,
        } {
            update = update.child(self.pill(label, pref(op, 0), ""))
        }
        let arch = if cfg!(target_os = "windows") {
            "Windows x64"
        } else if cfg!(all(target_os = "macos", target_arch = "aarch64")) {
            "Apple Silicon"
        } else {
            "Intel Mac"
        };
        col()
            .gap(ui(16.))
            .child(
                self.sheet()
                    .child(
                        row()
                            .h(ui(84.))
                            .gap(ui(14.))
                            .child(art(5).size(ui(42.)))
                            .child(self.detail_line(
                                "MiDisplay",
                                &format!("版本 {} · GPUI · {arch}", p.version),
                            )),
                    )
                    .child(update),
            )
            .child(self.diagnostics(p))
    }
}

#[cfg(test)]
mod tests {
    use super::{Banner, EngineDiagnostics, Level, Preferences};
    #[test]
    fn native_optional_fields_are_not_required() {
        let prefs:Preferences=serde_json::from_str(r#"{"login":false,"dock":true,"brightness":false,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":false,"bluetooth":false,"network":"检测中","tap":false,"version":"0","update":"","action":"check","size":"","feedback":"","targets":[{"id":42,"label":"跟随鼠标"}],"selected":42}"#).unwrap();
        assert!(prefs.banner.is_none() && prefs.level.is_none());
        assert!(prefs.brightness_up_key.is_empty() && prefs.brightness_down_key.is_empty());
        assert!(prefs.engine.is_none());
        assert!(prefs.wheel_smooth_for_host(true).is_none());
        assert_eq!(prefs.selected, prefs.targets[0].id);
    }
    #[test]
    fn wheel_smoothing_is_only_visible_on_a_supported_mac_even_before_authorization() {
        let mut snapshot = serde_json::json!({
            "login":false,"dock":true,"brightness":false,"debug":false,"hud":true,
            "files":true,"devices":true,"approval":false,"loginError":"","access":false,
            "bluetooth":false,"network":"","tap":false,"version":"0","update":"",
            "action":"check","size":"","feedback":"","targets":[],"selected":0
        });
        for smooth in [false, true] {
            snapshot["wheelSmooth"] = serde_json::json!(smooth);
            let prefs: Preferences = serde_json::from_value(snapshot.clone()).unwrap();
            assert!(prefs.wheel_smooth_for_host(false).is_none());
            assert_eq!(prefs.wheel_smooth_for_host(true), Some(smooth));
        }
    }
    #[test]
    fn input_service_status_is_windows_only_and_suppresses_stale_actions() {
        let mut snapshot = serde_json::json!({
            "login":false,"dock":true,"brightness":false,"debug":false,"hud":true,
            "files":true,"devices":true,"approval":false,"loginError":"","access":true,
            "bluetooth":false,"network":"","tap":false,"version":"0","update":"",
            "action":"check","size":"","feedback":"","targets":[],"selected":0
        });
        let legacy: Preferences = serde_json::from_value(snapshot.clone()).unwrap();
        assert_eq!(
            legacy.permission_row(true, "pref.access", "已授权"),
            ("已授权", "系统设置")
        );
        for (detail, action) in [
            ("服务版本不兼容 · 需要更新", "更新服务"),
            ("正在配置系统输入服务…", ""),
            ("运行中", ""),
        ] {
            snapshot["inputService"] = serde_json::json!({"detail":detail, "action":action});
            let prefs: Preferences = serde_json::from_value(snapshot.clone()).unwrap();
            assert_eq!(
                prefs.permission_row(true, "pref.access", "已授权"),
                (detail, action)
            );
            assert_eq!(
                prefs.permission_row(false, "pref.access", "已授权"),
                ("已授权", "系统设置")
            );
            assert_eq!(
                prefs.permission_row(true, "pref.bluetooth", "尚未授权"),
                ("尚未授权", "系统设置")
            );
        }
    }
    #[test]
    fn windows_hotkeys_and_engine_diagnostics_deserialize_together_or_omit() {
        let omitted: Preferences = serde_json::from_str(r#"{"login":false,"dock":true,"brightness":false,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":false,"bluetooth":false,"network":"检测中","tap":false,"version":"2.0.0","update":"","action":"check","size":"","feedback":"","targets":[],"selected":0}"#).unwrap();
        assert!(omitted.brightness_up_key.is_empty());
        assert!(omitted.brightness_down_key.is_empty());
        assert!(omitted.engine.is_none());

        let full: Preferences = serde_json::from_str(r#"{"login":true,"dock":false,"brightness":true,"debug":true,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":true,"bluetooth":true,"network":"已放行","tap":true,"version":"2.0.0","update":"","action":"check","size":"8 KB","feedback":"","targets":[],"selected":0,"brightnessUpKey":"Ctrl+Alt+F12","brightnessDownKey":"Ctrl+Alt+F11","engine":{"abiVersion":"1.0 (0x00010000)","audioBackend":"rustSyncV3","kvmBackend":"rustCoreV3","transferBackend":"rustCoreV3","transferProtocol":"v3-blake3-lz4","kvmPollingHz":500,"peerRttUs":-1}}"#).unwrap();
        assert_eq!(full.brightness_up_key, "Ctrl+Alt+F12");
        assert_eq!(full.brightness_down_key, "Ctrl+Alt+F11");
        assert_eq!(
            full.engine,
            Some(EngineDiagnostics {
                abi_version: "1.0 (0x00010000)".into(),
                audio_backend: "rustSyncV3".into(),
                kvm_backend: "rustCoreV3".into(),
                transfer_backend: "rustCoreV3".into(),
                transfer_protocol: "v3-blake3-lz4".into(),
                kvm_polling_hz: 500,
                peer_rtt_us: -1,
            })
        );
    }
    #[test]
    fn brightness_hotkey_fields_deserialize_camel_case() {
        let prefs:Preferences=serde_json::from_str(r#"{"login":false,"dock":false,"brightness":true,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":true,"bluetooth":true,"network":"已放行","tap":true,"version":"2.0.0","update":"","action":"check","size":"","feedback":"","targets":[],"selected":0,"brightnessUpKey":"Ctrl+Alt+Up","brightnessDownKey":"Ctrl+Alt+Down"}"#).unwrap();
        assert_eq!(prefs.brightness_up_key, "Ctrl+Alt+Up");
        assert_eq!(prefs.brightness_down_key, "Ctrl+Alt+Down");
    }
    #[test]
    fn engine_diagnostics_is_optional_and_camel_case() {
        let legacy: Preferences = serde_json::from_str(r#"{"login":false,"dock":true,"brightness":false,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":false,"bluetooth":false,"network":"检测中","tap":false,"version":"0","update":"","action":"check","size":"","feedback":"","targets":[],"selected":0}"#).unwrap();
        assert!(legacy.engine.is_none());

        let with_engine: Preferences = serde_json::from_str(r#"{"login":false,"dock":true,"brightness":false,"debug":false,"hud":true,"files":true,"devices":true,"approval":false,"loginError":"","access":true,"bluetooth":true,"network":"已放行","tap":true,"version":"2.0.0","update":"","action":"check","size":"12 KB","feedback":"","targets":[],"selected":0,"engine":{"abiVersion":"1.0 (0x00010000)","audioBackend":"rustSyncV3","kvmBackend":"rustCoreV3","transferBackend":"rustCoreV3","transferProtocol":"v3-blake3-lz4","kvmPollingHz":1000,"peerRttUs":1250}}"#).unwrap();
        assert_eq!(
            with_engine.engine,
            Some(EngineDiagnostics {
                abi_version: "1.0 (0x00010000)".into(),
                audio_backend: "rustSyncV3".into(),
                kvm_backend: "rustCoreV3".into(),
                transfer_backend: "rustCoreV3".into(),
                transfer_protocol: "v3-blake3-lz4".into(),
                kvm_polling_hz: 1000,
                peer_rtt_us: 1250,
            })
        );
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
        assert_eq!(level.detail, None);

        let with_detail: Level = serde_json::from_str(
            r#"{"label":"Redmi 27U","value":72,"volume":false,"muted":false,"detail":"同步至对端"}"#,
        )
        .unwrap();
        assert_eq!(with_detail.detail.as_deref(), Some("同步至对端"));
    }

    #[test]
    fn windows_brightness_hotkey_defaults_only_when_enabled_and_empty() {
        assert_eq!(
            super::windows_brightness_key_labels(true, "", ""),
            ("默认 F15", "默认 F14")
        );
        assert_eq!(
            super::windows_brightness_key_labels(false, "", ""),
            ("未设置", "未设置")
        );
        assert_eq!(
            super::windows_brightness_key_labels(true, "Ctrl+Alt+Up", ""),
            ("Ctrl+Alt+Up", "未设置")
        );
        assert_eq!(
            super::windows_brightness_key_labels(true, "Ctrl+Alt+Up", "Ctrl+Alt+Down"),
            ("Ctrl+Alt+Up", "Ctrl+Alt+Down")
        );
    }
}
