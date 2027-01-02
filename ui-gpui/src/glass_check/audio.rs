//! MIDISPLAY_AUDIO_CHECK=1 exercises the live routing page with the native
//! snapshot schema and a disconnected command sink. No audio device is opened.
use super::*;
use serde_json::Value;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Scene {
    Router,
    Matrix,
    WideDrawer,
    Drawer,
    Diagnostics,
    Microphones,
    Dial,
    More,
    Paged,
    Local,
    Empty,
}

// Each scene runs in both materials. Include the primary matrix in both tones.
pub(super) const SCENES: &[(Scene, bool)] = &[
    (Scene::Router, false),
    (Scene::Router, true),
    (Scene::Matrix, false),
    (Scene::Matrix, true),
    (Scene::WideDrawer, false),
    (Scene::Drawer, true),
    (Scene::Diagnostics, true),
    (Scene::Microphones, false),
    (Scene::Dial, true),
    (Scene::More, false),
    (Scene::Paged, false),
    (Scene::Local, true),
    (Scene::Empty, false),
];

fn track(id: u32, name: &str, icon: &str, volume: u32, hint: &str, bits: u32) -> Value {
    json!({
        "id":id, "name":name, "icon":icon, "volume":volume, "muted":false,
        "hint":hint, "bits":bits, "effective":[], "active":false
    })
}

impl Scene {
    pub(super) fn size(self) -> Size<Pixels> {
        let (w, h) = match self {
            Self::WideDrawer => (1410., 880.),
            Self::Drawer | Self::Local => (962., 570.),
            Self::Diagnostics => (1410., 960.),
            _ => (1216., 802.),
        };
        size(px(w), px(h))
    }

    pub(super) fn configure(self, model: &mut Model, rx: &async_channel::Receiver<Message>) {
        let mut sample: Value = serde_json::from_slice(&fixture()).unwrap();
        let output = |id, name: &str, icon: &str, volume: u32, windows: bool, bits| {
            let mut t = track(
                id,
                name,
                icon,
                volume,
                if windows { "mpc" } else { "MacBook" },
                bits,
            );
            t["effective"] = json!([(volume * 80 + 50) / 100, volume]);
            t["local"] = json!(windows == cfg!(windows));
            t
        };
        let mut outputs = vec![
            output(21, "MacBook Pro 扬声器", "laptop", 29, false, 0),
            output(22, "Mi Monitor (1)", "monitor", 68, false, 3),
            output(23, "Mi Monitor (2)", "monitor", 56, true, 0),
            output(24, "AirPods Pro", "ear", 45, false, 2),
        ];
        outputs[1]["active"] = json!(true);
        let mut inputs = vec![
            track(31, "MacBook Pro 麦克风", "mic", 76, "MacBook", 3),
            track(32, "AirPods Pro 麦克风", "mic", 65, "MacBook", 0),
            track(33, "USB 麦克风", "mic", 90, "mpc", 0),
        ];
        inputs[0]["active"] = json!(true);
        let mut hosts = [
            track(11, "mpc", "win", 80, "Windows", 0),
            track(12, "设计工作室的 MacBook Pro", "mac", 100, "macOS", 0),
        ];
        let mut master = track(0, "Mi Monitor (1)", "sound", 68, "", 0);
        let mut sync = json!({
            "backend":"rustSyncV3", "mode":"sync", "codec":"opus",
            "secure":true, "clockSynced":true, "clockOffsetUs":1300,
            "syncErrorUs":500, "calibration":"ok:+12.4ms", "hint":""
        });
        match self {
            Self::Router => {
                outputs[1]["active"] = json!(false);
                outputs[3]["active"] = json!(true);
            }
            Self::Paged => {
                outputs.extend([
                    output(25, "扬声器 (Realtek(R) Audio)", "speaker", 52, true, 0),
                    output(26, "WH-1000XM6", "ear", 37, true, 1),
                    output(
                        27,
                        "USB Audio DAC · Studio Monitor · 主控室监听输出",
                        "speaker",
                        84,
                        false,
                        0,
                    ),
                ]);
                outputs[5]["muted"] = json!(true);
            }
            Self::Local => {
                // The local slot is 0 on Windows and 1 on macOS.
                let peer = usize::from(cfg!(windows));
                hosts[peer] = Value::Null;
                outputs.retain(|t| t["local"] == true);
                inputs.retain(|t| (t["id"] == 33) == cfg!(windows));
                for list in [&mut outputs, &mut inputs] {
                    for (i, t) in list.iter_mut().enumerate() {
                        t["bits"] = json!(0);
                        t["active"] = json!(i == 0);
                    }
                }
                master["name"] = outputs[0]["name"].clone();
                master["volume"] = outputs[0]["volume"].clone();
                sync = json!({"backend":"rustSyncV3","mode":"bypass","codec":"idle","calibration":"idle"});
                sample["collaboration"]["active"] = json!([]);
            }
            Self::Empty => {
                outputs.clear();
                inputs.clear();
                master = track(0, "系统输出", "sound", 0, "", 0);
                sync = Value::Null;
            }
            Self::Drawer => {
                inputs[0]["bits"] = json!(1);
                sync["hint"] = json!("多设备含默认输出需虚拟声卡对齐");
            }
            _ => {}
        }
        let fault = self == Self::Drawer;
        model.audio_matrix = !matches!(self, Self::Router | Self::Local);
        model.mic = usize::from(matches!(self, Self::Microphones | Self::Drawer));
        sample["audio"] = json!({
            "hosts":hosts, "outputs":outputs, "inputs":inputs, "dial":self == Self::Dial,
            "visible":true, "aec":true, "processing":self == Self::Microphones,
            "keys":true, "tap":!fault, "bridge":if fault { "" } else { "BlackHole 2ch" },
            "master":master, "sync":sync, "micLevel":0.642,
            "micHint":if fault { "未检测到虚拟麦克风，请安装环回设备" } else { "" }
        });
        load_fixture(sample, rx);
        let old = *model;
        live::audio::update(Action::Device(live::Op::Sync), &old, model);
        model.audio_settings = matches!(self, Self::WideDrawer | Self::Drawer | Self::Diagnostics);
        model.audio_diagnostics = self == Self::Diagnostics;
        if self == Self::More {
            model.audio_menu = Some(22);
        }
        if self == Self::Paged {
            model.apply(Action::First(5));
            assert_eq!(model.first, 2);
        }
    }

    pub(super) fn verify(
        self,
        gestures: &gesture::Gestures,
        w: &mut gpui::Window,
        cx: &mut App,
        rx: &async_channel::Receiver<Message>,
    ) {
        use crate::model::Action::*;
        let target = |id: &str| {
            gestures
                .test_target(id)
                .unwrap_or_else(|| panic!("{self:?}: missing {id}"))
        };
        let actions = || {
            std::iter::from_fn(|| rx.try_recv().ok())
                .filter_map(|m| {
                    if let Message::Ui(a) = m {
                        Some(a)
                    } else {
                        None
                    }
                })
                .collect::<Vec<_>>()
        };
        let click = |w: &mut gpui::Window, cx: &mut App, id: &str, action| {
            let p = target(id).center();
            drag(w, cx, p, p);
            assert_eq!(actions(), [action], "{self:?} {id}");
        };
        actions();
        match self {
            Self::Router => {
                let mix = live::audio::mixer().unwrap();
                assert_eq!(mix.outputs[3].icon, "earbuds");
                click(w, cx, "route-device-22", Endpoint(1));
                click(w, cx, "audio-route-24-11", Route(3, 0));
                click(w, cx, "audio-route-24-12", Route(3, 1));
                click(w, cx, "audio-more-3", AudioMenu(Some(24)));
                click(
                    w,
                    cx,
                    "audio-mute-3",
                    Device(live::Op::Setting(24, "audio.mute", 0)),
                );
                click(w, cx, "audio-grid", AudioMatrix(true));
                click(w, cx, "audio-dial", Dial);
                assert!(target("audio-volume-11").right() < target("audio-route-24-11").left());
                assert!(target("audio-route-24-12").right() < target("audio-volume-24").left());
                let gain = target("audio-volume-24");
                drag(
                    w,
                    cx,
                    gain.center(),
                    point(gain.right() - px(1.), gain.center().y),
                );
                assert_eq!(
                    actions().last(),
                    Some(&Device(live::Op::Setting(24, "audio.volume", 100)))
                );
            }
            Self::Matrix => {
                click(w, cx, "audio-map", AudioMatrix(false));
                assert!(gestures.test_target("audio.aec").is_none());
                click(w, cx, "audio-settings", AudioSettings);
                click(w, cx, "audio-mic", Mic(1));
                click(w, cx, "audio-dial", Dial);
                click(w, cx, "audio-route-21-11", Route(0, 0));
                click(w, cx, "audio-more-0", AudioMenu(Some(21)));
                click(
                    w,
                    cx,
                    "audio-mute-0",
                    Device(live::Op::Setting(21, "audio.mute", 0)),
                );
                for (id, key, high, expected) in [
                    ("audio-volume-21", 21, true, 100),
                    ("audio-volume-21", 21, false, 0),
                    ("audio-volume-11", 11, false, 1),
                ] {
                    let b = target(id);
                    let x = if high {
                        b.right() - px(1.)
                    } else {
                        b.left() + px(1.)
                    };
                    drag(w, cx, b.center(), point(x, b.center().y));
                    let events = actions();
                    assert_eq!(
                        events.last(),
                        Some(&Device(live::Op::Setting(key, "audio.volume", expected))),
                        "{events:?}"
                    );
                }
            }
            Self::Microphones => {
                click(w, cx, "audio-route-31-11", Route(0, 0));
                assert!(gestures.test_target("audio-more-0").is_none());
            }
            Self::WideDrawer | Self::Drawer | Self::Diagnostics => {
                if matches!(self, Self::Drawer | Self::WideDrawer) {
                    sources::key(w, cx, "shift-tab");
                    sources::key(w, cx, "enter");
                    assert_eq!(actions(), [AudioDiagnostics]);
                    sources::key(w, cx, "tab");
                    sources::key(w, cx, "enter");
                    assert_eq!(actions(), [AudioSettings]);
                    // Both narrow and wide windows must intercept clicks on
                    // the exposed mixer without changing a device setting.
                    let id = if self == Self::Drawer {
                        "audio-volume-31"
                    } else {
                        "audio-volume-21"
                    };
                    click(w, cx, id, AudioSettings);
                    if self == Self::WideDrawer {
                        for op in ["audio.aec", "audio.keys", "audio.show"] {
                            click(w, cx, op, Device(live::Op::Setting(0, op, 0)));
                        }
                    }
                    // Drawer includes an advice row between the toolbar and
                    // the mixer. The overlay must leave both edges in place.
                    let toolbar = target("audio-mic");
                    let before = target(id);
                    let view = w.root::<Surface>().flatten().unwrap();
                    for open in [false, true] {
                        view.update(cx, |s, _| s.model.apply(AudioSettings));
                        draw(w, cx);
                        assert_eq!(gestures.test_target("audio.aec").is_some(), open);
                        assert_eq!(target("audio-mic"), toolbar, "settings moved the toolbar");
                        assert_eq!(
                            target(id),
                            before,
                            "{self:?} open={open}: settings must not reflow the mixer"
                        );
                    }
                }
                sources::key(w, cx, "escape");
                assert_eq!(actions(), [AudioSettings]);
            }
            Self::More => {
                sources::key(w, cx, "down");
                sources::key(w, cx, "enter");
                assert_eq!(
                    actions(),
                    [Device(live::Op::Setting(22, "audio.disconnect", 0))]
                );
                sources::key(w, cx, "home");
                sources::key(w, cx, "enter");
                assert_eq!(actions(), [Device(live::Op::Setting(22, "audio.mute", 0))]);
                sources::key(w, cx, "escape");
                assert_eq!(actions(), [AudioMenu(None)]);
                click(w, cx, "audio-volume-21", AudioMenu(None));
            }
            Self::Empty => assert!(gestures.test_target("audio-volume-21").is_none()),
            Self::Local => {
                let h = live::LOCAL;
                let id = if cfg!(windows) { 23 } else { 21 };
                click(w, cx, &format!("audio-route-{id}-{}", 11 + h), Route(0, h));
                assert!(
                    gestures
                        .test_target(&format!("audio-route-{id}-{}", 12 - h))
                        .is_none()
                );
            }
            Self::Dial => {
                let b = target("gain-dial-0-1-Some(22)");
                drag(w, cx, b.center(), b.center());
                assert_eq!(actions(), [ToggleGain(3)], "dial center toggles mute");
                drag(w, cx, point(b.center().x, b.top() + px(7.)), b.center());
                assert_eq!(actions(), [Gain(50)], "ring drag should not toggle mute");
                click(w, cx, "audio-grid", AudioMatrix(true));
                click(w, cx, "audio-map", AudioMatrix(false));
            }
            Self::Paged => {
                target("audio-volume-23");
                assert!(gestures.test_target("audio-volume-21").is_none());
                click(w, cx, "audio-prev", First(0));
            }
        }
    }
}
