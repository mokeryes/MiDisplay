//! On-demand audio controls. All device state and telemetry belong to the host.
use super::*;
use live::audio::{AudioSyncTelemetry, Mixer, Track};

/// Never calibrate a different speaker behind the user's back. Older hosts
/// don't identify the owner, but key zero delegates to their local-only picker.
fn calibration_target(outputs: &[Track]) -> (&str, Option<u32>) {
    let selected = outputs
        .iter()
        .find(|out| out.active)
        .or_else(|| outputs.iter().find(|out| out.local == Some(true)))
        .or_else(|| outputs.first());
    let Some(out) = selected else {
        return ("暂无在线输出设备", None);
    };
    match out.local {
        Some(true) => (&out.name, Some(out.id)),
        Some(false) => ("请在输出设备所在的电脑上校准", None),
        None => ("由本机选择输出设备", Some(0)),
    }
}

fn calibration_status(value: &str) -> String {
    match value {
        "" | "idle" => "未校准".into(),
        "running" => "校准中…".into(),
        "failed" => "校准失败".into(),
        other => match other.strip_prefix("ok:") {
            Some(offset) => format!("已校准 {offset}"),
            None => other.to_owned(),
        },
    }
}

fn clock_status(sync: &AudioSyncTelemetry, paired: bool) -> &'static str {
    if sync.clock_synced {
        "已锁定"
    } else if !paired || sync.mode == "bypass" {
        "无需跨机同步"
    } else {
        "未锁定"
    }
}

impl Kit {
    fn audio_setting_row(&self, title: &'static str, description: &str) -> Div {
        row()
            .flex_none()
            .min_h(ui(61.))
            .gap(ui(10.))
            .py(ui(10.))
            .border_t_1()
            .border_color(self.line)
            .child(
                col()
                    .flex_1()
                    .min_w_0()
                    .gap(ui(3.))
                    .child(txt(title, 13.).font_weight(FontWeight::MEDIUM))
                    .child(
                        txt(description.to_owned(), 12.)
                            .text_color(self.sub)
                            .whitespace_normal()
                            .line_clamp(3)
                            .text_ellipsis(),
                    ),
            )
    }

    fn audio_toggle(&self, op: &'static str, title: &'static str, detail: &str, on: bool) -> Div {
        self.audio_setting_row(title, detail).child(
            self.live_switch(op, on, Device(live::Op::Setting(0, op, u32::from(!on))))
                .flex_none(),
        )
    }

    fn audio_setting_button(
        &self,
        op: &'static str,
        label: &'static str,
        key: Option<u32>,
    ) -> AnyElement {
        if let Some(key) = key {
            let (icon, tip) = if op == "audio.rescan" {
                ("reset", "重新扫描虚拟麦克风")
            } else {
                ("", "播放短促测试音并通过本机麦克风测量延迟")
            };
            let button = self
                .btn(op, Device(live::Op::Setting(key, op, 0)), icon, "", false)
                .gap(ui(4.))
                .h(ui(30.))
                .px(ui(10.))
                .flex_none()
                .child(txt(label, 12.).font_weight(FontWeight::MEDIUM));
            self.panel_tip(button, tip).into_any_element()
        } else {
            row()
                .h(ui(30.))
                .px(ui(10.))
                .flex_none()
                .rounded_full()
                .bg(self.pad)
                .text_color(self.sub)
                .child(txt(label, 12.).font_weight(FontWeight::MEDIUM))
                .into_any_element()
        }
    }

    fn audio_diagnostic(&self, name: &'static str, value: impl Into<SharedString>) -> Div {
        row()
            .items_start()
            .gap(ui(10.))
            .py(ui(5.))
            .flex_none()
            .child(txt(name, 12.).flex_none().text_color(self.sub))
            .child(
                txt(value, 12.)
                    .flex_1()
                    .min_w_0()
                    .text_right()
                    .whitespace_normal()
                    .line_clamp(3)
                    .text_ellipsis(),
            )
    }

    fn audio_diagnostic_details(&self, a: &Mixer) -> Div {
        let master = master_subtitle(a.master.volume, a.master.muted);
        let title = if a.master.name.is_empty() {
            master
        } else {
            format!("{} · {master}", a.master.name)
        };
        let details = col()
            .flex_none()
            .pb(ui(12.))
            .child(self.audio_diagnostic("音量控制对象", title));
        let Some(sync) = &a.sync else {
            return details.child(self.audio_diagnostic("同步状态", "当前版本未提供"));
        };
        let mode = match sync.mode.as_str() {
            "bypass" => "直通",
            "solo" => "Solo 零延迟",
            "sync" => "Sync 跨端同步",
            "" => "未知模式",
            other => other,
        };
        let codec = match sync.codec.as_str() {
            "pcm16" => "PCM16 无损",
            "opus" => "Opus 5ms CELT",
            "idle" | "" => "空闲",
            other => other,
        };
        let backend = if sync.backend.is_empty() {
            "未知后端".into()
        } else {
            sync.backend.clone()
        };
        let paired = a.hosts.iter().all(Option::is_some);
        details
            .child(self.audio_diagnostic("运行模式", mode.to_owned()))
            .child(self.audio_diagnostic("音频引擎", backend))
            .child(self.audio_diagnostic("音频编码", codec.to_owned()))
            .child(self.audio_diagnostic(
                "媒体加密",
                if sync.secure {
                    "AEAD 加密"
                } else {
                    "无活动加密流"
                },
            ))
            .child(self.audio_diagnostic("时钟同步", clock_status(sync, paired)))
            .when(sync.clock_synced, |d| {
                let offset = sync.clock_offset_us as f64 / 1000.;
                let offset = if offset.abs() < 0.05 {
                    "±0.0 ms".to_owned()
                } else {
                    format!("{offset:+.1} ms")
                };
                let error = sync.sync_error_us.unsigned_abs() as f64 / 1000.;
                d.child(self.audio_diagnostic("时钟偏移", offset))
                    .child(self.audio_diagnostic("同步误差", format!("±{error:.1} ms")))
            })
            .child(self.audio_diagnostic("校准状态", calibration_status(&sync.calibration)))
    }

    fn audio_advanced(&self, a: &Mixer, section: Div) -> Div {
        let sync = a.sync.as_ref();
        let status = sync.map_or("", |s| s.calibration.as_str());
        let running = status == "running" || live::audio::pending("audio.calibrate");
        let (target, key) = if running {
            ("正在测量本机输出延迟", None)
        } else if sync.is_none() && !a.outputs.is_empty() {
            ("当前版本未提供校准状态", None)
        } else {
            calibration_target(&a.outputs)
        };
        let calibrated = status.starts_with("ok:");
        let label = if running {
            "校准中…"
        } else if calibrated {
            "重新校准"
        } else {
            "校准"
        };
        let hint = sync.map_or("", |s| s.hint.trim());
        let result = if !hint.is_empty() {
            hint.to_owned()
        } else if !running && (calibrated || status == "failed") {
            calibration_status(status)
        } else {
            String::new()
        };
        let expanded = self.m.audio_diagnostics;
        let accent = self.accent;
        let color = if expanded { accent } else { self.ink };
        section
            .child(
                self.audio_setting_row("声学延迟校准", target)
                    .child(self.audio_setting_button("audio.calibrate", label, key)),
            )
            .when(!result.is_empty(), |d| {
                d.child(
                    txt(result, 12.)
                        .whitespace_normal()
                        .text_color(accent)
                        .pb(ui(10.)),
                )
            })
            .child(
                act_plain("audio-diagnostics", AudioDiagnostics)
                    .when_some(self.gestures.audio.as_ref(), |d, f| {
                        d.track_focus(&f.diagnostics)
                    })
                    .h(ui(47.))
                    .flex_none()
                    .border_t_1()
                    .border_color(self.line)
                    .text_color(color)
                    .hover(move |s| s.text_color(accent))
                    .active(|s| s.opacity(0.7))
                    .child(icon("wave", 16.).text_color(color))
                    .child(
                        txt("同步与诊断信息", 13.)
                            .font_weight(FontWeight::MEDIUM)
                            .flex_1(),
                    )
                    .child(
                        icon(if expanded { "chevron-down" } else { "right" }, 14.)
                            .text_color(color),
                    ),
            )
            .when(expanded, |d| d.child(self.audio_diagnostic_details(a)))
    }

    pub(super) fn audio_settings(&self, a: &Mixer, width: f32) -> Div {
        let section = |title: &'static str| {
            self.card()
                .px(ui(if width < 270. { 10. } else { 14. }))
                .rounded(ui(16.))
                .min_w_0()
                .child(bold(title, 13.5).pt(ui(14.)).pb(ui(8.)))
        };
        let scanning = live::audio::pending("audio.rescan");
        let bridge = if scanning {
            "正在查找环回设备…"
        } else if a.bridge.is_empty() {
            "未检测到环回设备"
        } else {
            &a.bridge
        };
        let keys = if a.keys && !a.tap {
            if cfg!(windows) {
                "音量键接管尚未生效"
            } else {
                "需要「设备控制和数据访问」权限"
            }
        } else {
            "控制当前音频路由"
        };
        col()
            .w_full()
            .flex_none()
            .gap(ui(11.))
            .child(
                row()
                    .px(ui(4.))
                    .flex_none()
                    .child(bold("音频设置", 15.).flex_1())
                    .child(
                        self.panel_tip(
                            self.btn("audio-settings-close", AudioSettings, "x", "", false)
                                .when_some(self.gestures.audio.as_ref(), |d, f| {
                                    d.track_focus(&f.close)
                                })
                                .size(ui(30.))
                                .p_0()
                                .flex_none(),
                            "关闭音频设置",
                        ),
                    ),
            )
            .child(
                section("音频处理")
                    .child(self.audio_toggle(
                        "audio.aec",
                        "回声消除",
                        if a.processing {
                            "正在消除回声"
                        } else {
                            "同时使用外放和麦克风时自动介入"
                        },
                        a.aec,
                    ))
                    .child(self.audio_setting_row("虚拟麦克风", bridge).child(
                        self.audio_setting_button("audio.rescan", "重扫", (!scanning).then_some(0)),
                    )),
            )
            .child(
                section("控制")
                    .child(self.audio_toggle("audio.keys", "接管音量键", keys, a.keys))
                    .child(self.audio_toggle(
                        "audio.show",
                        "在托盘显示音频",
                        "在快捷面板中使用混音器",
                        a.visible,
                    )),
            )
            .child(self.audio_advanced(a, section("高级")))
    }
}

#[cfg(test)]
mod tests {
    use super::{AudioSyncTelemetry, Track, calibration_status, calibration_target, clock_status};

    #[test]
    fn calibration_uses_output_identity_not_short_names_or_route_bits() {
        let mut out: Track = serde_json::from_str(r#"{"id":1,"name":"Speaker","icon":"speaker","volume":42,"muted":false,"bits":3,"active":true,"effective":[],"hint":"Mac"}"#).unwrap();
        assert_eq!(calibration_target(&[]).1, None);
        assert_eq!(calibration_target(&[out.clone()]).1, Some(0));
        out.local = Some(false);
        let local = Track {
            id: 2,
            local: Some(true),
            active: false,
            ..out.clone()
        };
        assert_eq!(calibration_target(&[out.clone(), local.clone()]).1, None);
        out.active = false;
        assert_eq!(calibration_target(&[out, local]).1, Some(2));
    }

    #[test]
    fn local_playback_and_bypass_do_not_report_clock_faults() {
        let mut sync = AudioSyncTelemetry {
            mode: "bypass".into(),
            ..Default::default()
        };
        assert_eq!(clock_status(&sync, true), "无需跨机同步");
        sync.mode = "sync".into();
        assert_eq!(clock_status(&sync, false), "无需跨机同步");
        assert_eq!(clock_status(&sync, true), "未锁定");
        sync.clock_synced = true;
        assert_eq!(clock_status(&sync, true), "已锁定");
        assert_eq!(calibration_status("ok:+12.4ms"), "已校准 +12.4ms");
    }
}
