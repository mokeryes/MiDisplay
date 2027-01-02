//! Off-screen integration runner. Built only by the snapshots feature.
//! No native host is started and the command sink is deliberately disconnected.
mod audio;
pub(crate) mod buttons;
mod handoff;
mod lift;
mod mixer;
mod resize;
mod sources;
use super::*;
use base64::prelude::{BASE64_STANDARD, Engine as _};
use serde_json::json;

// Exercise the actual native metadata and thumbnail decoder without accessing
// either host's clipboard, filesystem or peer connection.
fn preview_jpeg() -> &'static str {
    static JPEG: std::sync::OnceLock<String> = std::sync::OnceLock::new();
    JPEG.get_or_init(|| {
        let photo = image::load_from_memory(include_bytes!("../assets/panorama.png"))
            .unwrap()
            .thumbnail(96, 96)
            .to_rgb8();
        let mut bytes = Vec::new();
        image::codecs::jpeg::JpegEncoder::new_with_quality(&mut bytes, 70)
            .encode_image(&photo)
            .unwrap();
        BASE64_STANDARD.encode(bytes)
    })
}

use std::time::Duration;

fn fixture() -> Vec<u8> {
    let wheel = if std::env::var("MIDISPLAY_WHEEL_CHECK").as_deref() == Ok("windows") {
        json!({"reverse":false,"trackpadReverse":true})
    } else {
        json!({"reverse":false,"trackpadReverse":true,"smooth":true,"natural":true})
    };
    let mut monitors = Vec::new();
    let mut screens = Vec::new();
    let mut tiles = Vec::new();
    for (key, name, x, y, w, h, p, q, hz) in [
        (1, "Mi Monitor", 0, 60, 598, 336, 5120, 2880, 120),
        (2, "Mi Monitor", -340, 0, 336, 598, 2880, 5120, 120),
        (3, "内置显示器", 605, 189, 302, 196, 3024, 1964, 120),
    ] {
        let book = key == 3;
        let remote = key == 2;
        let ports = if book {
            vec![]
        } else {
            vec![
                json!({"id":key*2,"label":"HDMI 1","kind":"hdmi","host":1,"confirmed":true,"detected":true,"active":!remote,"canActivate":true}),
                json!({"id":key*2+1,"label":"DP","kind":"dp","host":0,"confirmed":true,"detected":true,"active":remote,"canActivate":true}),
            ]
        };
        monitors.push(json!({"id":key,"name":name,"displayKey":key,"mmW":w,"mmH":h,"pxW":p,"pxH":q,
            "hz":hz,"portrait":h>w,"builtin":book,"activeOnLocal":!remote,"hardwareSwitchKind":if book{"none"}else{"ddc"},
            "desktopUm":[x*1000,y*1000,w*1000,h*1000],"ports":ports}));
        let inputs = if book {
            vec![]
        } else {
            vec![
                json!({"code":17,"label":"HDMI 1","host":1}),
                json!({"code":15,"label":"DP","host":0}),
            ]
        };
        screens.push(json!({"key":key,"name":name,"builtin":book,"width":p,"height":q,"hz":hz,"mmW":w,"mmH":h,
            "light":if book {79}else{-1},"channel":if book{"system"}else{"DDC"},"off":false,"canOff":!remote,"ports":inputs,
            "input":if remote {15}else if book {0}else{17},"writable":!book}));
        tiles.push(json!({"id":key,"name":name,"host":i32::from(!remote),"x":x,"y":y,"w":w,"h":h}));
    }
    // A locally controlled Bluetooth panel with no ADB session or address.
    // This exercises actual inspector controls without starting a native host.
    monitors[0]["hardwareSwitchKind"] = json!("smart");
    screens[0]["channel"] = json!("智能背光");
    screens[0]["detail"] = json!({
        "kind":"display","main":true,"smart":true,"ddc":false,"connected":true,
        "status":"蓝牙","picture":0,"hdr":true,"dimming":1,"contrast":-1,"probing":false,
        "sync":false,"multi":false,"swap":false,"rebuild":false,"phase":"",
        "tools":{"address":"","feedback":"","backend":"","capabilities":"","inches":"",
        "ble":true,"paired":true,"adb":false,"scanning":false,"searching":false,"busy":false,
        "available":false,"repair":false,"gamma":false,"alpha":false,"peer":false,
        "addresses":[],"devices":[],"ports":[],"candidates":[]}
    });
    let track = |id, name, icon| json!({"id":id,"name":name,"icon":icon,"volume":67,"muted":false,"bits":3,"active":true,"effective":[67,67],"hint":"48 kHz"});
    let mut peer = json!({"id":18,"title":"Windows","host":0,"detail":"局域网","link":"ethernet","actions":["disconnect"]});
    let keyboard = json!({"id":19,"title":"跨屏控制","host":0,"detail":"局域网","link":"","actions":["cross"],"enabled":true});
    // Keep the resize baseline independent of history, thumbnail decoding
    // and device discovery. Match the desktop benchmark's host data.
    let collaboration = if std::env::var_os("MIDISPLAY_RESIZE_CHECK").is_some() {
        json!({"active":[peer],"nearby":[],"trusted":[],"relay":[],"keyboard":[keyboard],
            "sharing":[],"pending":[],"clipboard":[],"transfers":[],"directory":[],
            "scanning":false,"status":"已连接","mouse_speed":100,"source_mouse_speed":69})
    } else {
        peer["device"] = json!(2);
        json!({"active":[peer],"nearby":[],
            "trusted":[{"id":20,"device":2,"title":"Windows","host":0,"detail":"当前设备","link":"","actions":["forget"]}],
            "relay":[],"keyboard":[keyboard],
            "sharing":[{"id":21,"title":"剪贴板与文件同步","host":-1,"detail":"","link":"","actions":["sync"],"enabled":true}],
            "pending":[],
            "clipboard":[
                {"id":22,"title":"桌面布局与设备协同","host":0,"detail":"Windows · 14:32","stamp":18,"link":"","actions":["copy"],"kind":"text"},
                {"id":23,"title":"图片","host":1,"detail":"Mac · 14:30","stamp":16,"link":"","actions":["copy"],"kind":"image","thumbnail":preview_jpeg()},
                {"id":24,"title":"外接屏演示.mov","host":0,"detail":"Windows · 14:29","stamp":15,"link":"","actions":[],"kind":"video","thumbnail":preview_jpeg()},
                {"id":25,"title":"项目资料","host":1,"detail":"Mac · 14:26","stamp":12,"link":"","actions":[],"kind":"folder"},
                {"id":26,"title":"界面说明.pdf","host":1,"detail":"Mac · 14:25","stamp":11,"link":"","actions":[],"kind":"file"}],
            "transfers":[{"id":27,"title":"设计稿.zip","host":0,"detail":"接收 · 4.2 MB · 已完成 · Windows · 14:31","stamp":17,"link":"","actions":["dismiss","reveal"]}],
            "directory":[{"id":28,"title":"默认接收目录","host":-1,"detail":"Downloads","link":"","actions":["open","choose"]}],"scanning":false,"status":"已连接","mouse_speed":100,"source_mouse_speed":69})
    };
    json!({
        "version":1,"session":1,"generation":1,"ack":0,"result":"ok","overflow":false,
        "displays":screens,"layout":{"tiles":tiles,"warp":false,"recommended":true,"active":false,"initiator":false,"available":true,"undo":false,
        "topology":{"hosts":[{"id":1,"name":"Mac","local":true,"online":true},{"id":0,"name":"Windows","online":true}],"monitors":monitors}},
        "audio":{"hosts":[track(11,"Windows","windows"),track(12,"Mac","mac")],"outputs":[track(13,"WH-1000XM6","ear")],
        "inputs":[track(14,"内置麦克风","mic")],"dial":false,"visible":true,"aec":true,"processing":false,"keys":false,"tap":true,"bridge":"","master":track(15,"系统输出","sound")},
        "collaboration": collaboration,
        "preferences":{"login":false,"dock":false,"brightness":true,"debug":false,"hud":true,"files":true,"devices":true,"approval":true,"loginError":"","access":true,"bluetooth":true,"network":"已连接","tap":true,
        "version":"Test","update":"","action":"","size":"","feedback":"","targets":[],"selected":0,
        "wheel":wheel,
        "level":{"label":"内置显示器","value":79,"volume":false,"muted":false},
        "banner":{"kind":1,"title":"设备已连接","detail":"Windows","page":3}}
    }).to_string().into_bytes()
}

// Exercise alternate host states through exactly the same validated snapshot
// entry point. Each topology change increments the generation.
fn change_fixture(kind: usize, rx: &async_channel::Receiver<Message>) {
    let mut sample: serde_json::Value = serde_json::from_slice(&fixture()).unwrap();
    let monitors = &mut sample["layout"]["topology"]["monitors"];
    if matches!(kind, sources::MENU | sources::LONG_MENU) {
        sources::configure(
            &mut sample["layout"]["topology"],
            kind == sources::LONG_MENU,
        );
    } else if kind == 5 {
        for (index, (name, w, h, x, y)) in [
            ("宽屏", 1024, 288, 0, 0),
            ("方屏", 390, 390, -390, -65),
            ("内置显示器", 302, 196, 1024, 92),
        ]
        .into_iter()
        .enumerate()
        {
            let screen = &mut monitors[index];
            screen["name"] = json!(name);
            screen["desktopUm"] = json!([x * 1000, y * 1000, w * 1000, h * 1000]);
            screen["portrait"] = json!(false);
            screen["mmW"] = json!(w);
            screen["mmH"] = json!(h);
            if index < 2 {
                screen["pxW"] = json!(w * 5);
                screen["pxH"] = json!(h * 5);
            }
        }
        monitors[0]["ports"]=json!(["HDMI 1","HDMI 2","DP","USB-C"].iter().enumerate().map(|(i,n)|
            json!({"id":21+i,"kind":"other","label":n,"host":i%2,"detected":true,"confirmed":true,"active":i==1,"canActivate":true})
        ).collect::<Vec<_>>());
    } else if kind == 6 {
        for i in 0..2 {
            monitors[i]["suspectGroup"] = json!(42);
            monitors[i]["suspectHint"] = json!("硬件特征相近");
        }
        sample["layout"]["topology"]["suspectCount"] = json!(1);
    } else if kind == 11 {
        for (i, peer) in ["Windows", "Mac"].iter().enumerate() {
            monitors[i]["suspectGroup"] = json!(0x4000_0001 + i);
            monitors[i]["suspectHint"] = json!(format!("上次连接 · {peer} · DP（当前未上报）"));
            monitors[i]["ports"] = json!([{
                "id": i + 1, "label": "HDMI", "kind": "hdmi", "host": 1 - i,
                "detected": true, "confirmed": true, "active": true, "canActivate": false
            }]);
        }
        sample["layout"]["topology"]["suspectCount"] = json!(2);
    } else if kind == 7 {
        sample["layout"] = serde_json::Value::Null;
        sample["displays"] = json!([]);
        sample["audio"] = serde_json::Value::Null;
        sample["collaboration"] = serde_json::Value::Null;
    } else {
        monitors[1]["desktopUm"] = serde_json::Value::Null;
        monitors[1]["mmW"] = json!(0);
        monitors[1]["mmH"] = json!(0);
        monitors[1]["displayKey"] = json!(0);
        monitors[1]["offline"] = json!(true);
        sample["displays"].as_array_mut().unwrap().remove(1);
    }
    load_fixture(sample, rx);
}

fn load_fixture(
    mut sample: serde_json::Value,
    rx: &async_channel::Receiver<Message>,
) -> serde_json::Value {
    // All scenes share one live session. Even restoring a previous dataset
    // needs a new generation, or the real late-snapshot guard discards it.
    use std::sync::atomic::{AtomicU64, Ordering};
    static GENERATION: AtomicU64 = AtomicU64::new(2);
    sample["generation"] = json!(GENERATION.fetch_add(1, Ordering::Relaxed));
    send_fixture(&sample, rx);
    sample
}

fn send_fixture(sample: &serde_json::Value, rx: &async_channel::Receiver<Message>) {
    let bytes = sample.to_string().into_bytes();
    while rx.try_recv().is_ok() {}
    assert!(unsafe { live::md_live_snapshot(bytes.as_ptr(), bytes.len()) });
    let Message::Snapshot(next) = rx.try_recv().unwrap() else {
        unreachable!()
    };
    live::receive(*next);
}

fn draw(win: &mut Window, cx: &mut App) {
    win.refresh();
    win.draw(cx).clear(cx);
}

fn drag(win: &mut Window, cx: &mut App, start: Point<Pixels>, finish: Point<Pixels>) {
    win.dispatch_event(
        PlatformInput::MouseMove(MouseMoveEvent {
            position: start,
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
    win.dispatch_event(
        PlatformInput::MouseDown(MouseDownEvent {
            button: MouseButton::Left,
            position: start,
            click_count: 1,
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
    win.dispatch_event(
        PlatformInput::MouseMove(MouseMoveEvent {
            position: finish,
            pressed_button: Some(MouseButton::Left),
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
    win.dispatch_event(
        PlatformInput::MouseUp(MouseUpEvent {
            button: MouseButton::Left,
            position: finish,
            click_count: 1,
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
}

// The pinned Settings row lives outside the navigation scroll mask. Its icon
// can be selected even when the plate itself is clipped. Exercise a real click
// and move away before sampling the empty area to the right of the label.
fn check_settings_selection(win: &mut Window, cx: &mut App, rx: &async_channel::Receiver<Message>) {
    let scale = layout::scale(win);
    let center = point(
        px(130. * scale),
        win.viewport_size().height - px(35. * scale),
    );
    let sample = |win: &Window| {
        let frame = win.render_to_image().unwrap();
        let physical = |v: Pixels| (f32::from(v) * win.scale_factor()).round() as u32;
        [-10., 0., 10.].map(|dy| {
            frame
                .get_pixel(physical(center.x), physical(center.y + px(dy * scale)))
                .0
        })
    };
    let idle = sample(win);
    let view = win.root::<Surface>().flatten().unwrap();
    let mut select = |at, page| {
        drag(win, cx, at, at);
        let action = Action::Page(page);
        assert_eq!(rx.try_recv().unwrap(), Message::Ui(action));
        win.dispatch_event(
            PlatformInput::MouseMove(MouseMoveEvent {
                position: point(px(1.), px(1.)),
                ..Default::default()
            }),
            cx,
        );
        view.update(cx, |s, _| s.model.apply(action));
        draw(win, cx);
    };
    while rx.try_recv().is_ok() {}
    // Reverse direction before the prior selection has settled.
    let audio = point(center.x, px(169. * scale));
    select(center, 10);
    select(audio, 7);
    select(center, 10);
    std::thread::sleep(Duration::from_millis(400));
    draw(win, cx);
    let selected = sample(win);
    assert!(
        idle.iter().zip(&selected).all(|(a, b)| a[..3] != b[..3]),
        "Settings plate clipped after pointer exit: {idle:?} -> {selected:?}"
    );
}

// Keep the peer connected and echo each value before the next mouse event.
// A drag must survive all of these re-renders, including direction changes.
fn check_speed_drag(
    gestures: &gesture::Gestures,
    win: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
) {
    let mut sample = load_fixture(serde_json::from_slice(&fixture()).unwrap(), rx);
    draw(win, cx);
    let id = "desk-kvm-speed";
    let b = gestures.test_target(id).unwrap();
    let inset = b.size.height * 0.5;
    let normal = point(
        b.left() + inset + (b.size.width - inset * 2.) * (75. / 175.),
        b.center().y,
    );
    win.dispatch_event(
        PlatformInput::MouseMove(MouseMoveEvent {
            position: normal,
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
    while rx.try_recv().is_ok() {}
    for (x, expected) in [
        (normal.x, 100),
        (b.right(), 200),
        (b.left(), 25),
        (normal.x, 100),
    ] {
        let position = point(x, normal.y);
        let event = if gestures.active(id).is_none() {
            PlatformInput::MouseDown(MouseDownEvent {
                button: MouseButton::Left,
                position,
                click_count: 1,
                ..Default::default()
            })
        } else {
            PlatformInput::MouseMove(MouseMoveEvent {
                position,
                pressed_button: Some(MouseButton::Left),
                ..Default::default()
            })
        };
        win.dispatch_event(event, cx);
        assert_eq!(
            rx.try_recv().ok(),
            Some(Message::Ui(Action::Device(live::Op::Setting(
                0,
                "peer.mouse_speed",
                expected
            ))))
        );
        sample["collaboration"]["mouse_speed"] = json!(expected);
        send_fixture(&sample, rx);
        draw(win, cx);
        assert_eq!(gestures.active(id).unwrap().1, Some(expected));
    }
    win.dispatch_event(
        PlatformInput::MouseUp(MouseUpEvent {
            button: MouseButton::Left,
            position: normal,
            click_count: 1,
            ..Default::default()
        }),
        cx,
    );
    draw(win, cx);
    assert!(gestures.active(id).is_none());
    assert!(rx.try_recv().is_err(), "release repeated the last speed");
}

fn check_controls(
    gestures: &gesture::Gestures,
    role: u32,
    page: usize,
    win: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
) {
    let bounds = |id: &str| {
        gestures
            .test_target(id)
            .unwrap_or_else(|| panic!("missing {id}"))
    };
    let actions = || {
        std::iter::from_fn(|| rx.try_recv().ok())
            .filter_map(|m| match m {
                Message::Ui(a) => Some(a),
                _ => None,
            })
            .collect::<Vec<_>>()
    };
    actions();
    if role == PANEL {
        let trigger = bounds("quick-trigger-topo-1").center();
        drag(win, cx, trigger, trigger);
        assert!(actions().is_empty());
        let start = bounds("desk-route-topo-1-2").center();
        let end = bounds("desk-route-topo-1-3").center();
        assert!(end.y > start.y && (end.x - start.x).abs() < px(1.));
        drag(win, cx, start, point(px(-10.), px(-10.)));
        assert!(
            actions().is_empty(),
            "scrolling across inputs must not switch screens"
        );
        if gestures.test_target("desk-route-topo-1-3").is_none() {
            drag(win, cx, trigger, trigger);
        }
        drag(win, cx, end, end);
        assert_eq!(
            actions(),
            [Action::Device(live::Op::Setting(
                3,
                "layout.topo.activate",
                1
            ))]
        );
        for (id, cmd) in [
            ("lum-3", live::Op::Light(3, 100)),
            (
                "quick-output-level-Some(13)",
                live::Op::Setting(13, "audio.volume", 100),
            ),
        ] {
            let b = bounds(id);
            drag(win, cx, b.center(), point(b.right() - px(1.), b.center().y));
            let events = actions();
            assert!(events.contains(&Action::Device(cmd)), "{id} {events:?}");
        }
        let p = bounds("quick-kvm").center();
        drag(win, cx, p, p);
        assert_eq!(
            actions(),
            [Action::Device(live::Op::Setting(0, "peer.cross", 19))]
        );
    } else if page == 10 {
        for op in [
            "pref.wheelReverse",
            "pref.trackpadReverse",
            "pref.wheelSmooth",
        ] {
            assert!(gestures.test_target(op).is_none());
        }
    } else if matches!(page, 3 | 4) {
        let tab = bounds(&format!("subpage-{}", model::MOUSE_TRACKPAD)).center();
        drag(win, cx, tab, tab);
        assert_eq!(actions(), [Action::Page(model::MOUSE_TRACKPAD)]);
    } else if page == model::MOUSE_TRACKPAD {
        for (op, value) in [
            ("pref.wheelReverse", 1),
            ("pref.trackpadReverse", 0),
            ("pref.wheelSmooth", 0),
        ] {
            if op == "pref.wheelSmooth"
                && std::env::var("MIDISPLAY_WHEEL_CHECK").as_deref() == Ok("windows")
            {
                assert!(gestures.test_target(op).is_none());
                continue;
            }
            let p = bounds(op).center();
            drag(win, cx, p, p);
            assert_eq!(actions(), [Action::Device(live::Op::Setting(0, op, value))]);
            assert_eq!(
                gestures.scroll_preview.get().selection().0,
                op == "pref.trackpadReverse"
            );
        }
        let toggle = bounds("pref.trackpadReverse");
        let position = point(
            toggle.right() + px(110.) * layout::scale(win),
            toggle.center().y,
        );
        for dy in [-8., 5.] {
            win.dispatch_event(
                PlatformInput::Scroll(ScrollEvent {
                    position,
                    delta: ScrollDelta::Pixels(point(px(0.), px(dy))),
                    ..Default::default()
                }),
                cx,
            );
            draw(win, cx);
            assert_eq!(gestures.scroll_preview.get().selection().1, Some(dy < 0.));
            assert!(actions().is_empty());
        }
    } else if page == 0 {
        check_speed_drag(gestures, win, cx, rx);
        let t = bounds("desk-cross").center();
        drag(win, cx, t, t);
        let events = actions();
        assert_eq!(
            events
                .iter()
                .filter(|a| matches!(a, Action::Device(live::Op::Setting(_, "peer.cross", _))))
                .count(),
            1,
            "{events:?}"
        );
        let b = bounds("lum-desk-topo-3");
        drag(win, cx, b.center(), point(b.right() - px(1.), b.center().y));
        let events = actions();
        assert!(
            events.contains(&Action::Device(live::Op::Light(3, 100))),
            "{events:?}"
        );
        sources::verify(gestures, win, cx, rx);
        let volume = bounds("desk-level-13");
        drag(
            win,
            cx,
            volume.center(),
            point(volume.right() - px(1.), volume.center().y),
        );
        let events = actions();
        assert!(
            events.contains(&Action::Device(live::Op::Setting(13, "audio.volume", 100))),
            "{events:?}"
        );
        win.blur(cx);
        draw(win, cx);
        actions();
        sources::key(win, cx, if cfg!(windows) { "ctrl-2" } else { "cmd-2" });
        assert_eq!(actions(), [Action::Page(1)], "cold inspector shortcut");
    } else if page == 1 {
        sources::verify_inspector(gestures, win, cx, rx);
        sources::key(win, cx, "escape");
        assert_eq!(
            actions(),
            [Action::ToggleInspector],
            "close display inspector"
        );
        let blank =
            bounds("layout-tab-overview").center() + point(px(0.), px(64. * layout::scale(win)));
        drag(win, cx, blank, blank);
        assert_eq!(actions(), [Action::Page(0)], "dismiss on empty canvas");
        let a = bounds("layout-tab-overview").center();
        let b = bounds("layout-tab-topo").center();
        drag(win, cx, a, b);
        assert_eq!(actions(), [Action::LayoutTab(1)]);
        drag(win, cx, b, b + point(px(0.), px(65.)));
        assert!(actions().is_empty());
        // Rebuild the page between keystrokes, just like the native event loop.
        drag(win, cx, a, a);
        assert_eq!(actions(), [Action::Page(1)]);
        let view = win.root::<Surface>().flatten().unwrap();
        for (key, action) in [
            ("right", Action::LayoutTab(1)),
            ("right", Action::LayoutTab(0)),
            ("left", Action::LayoutTab(1)),
            ("left", Action::Page(0)),
        ] {
            sources::key(win, cx, key);
            assert_eq!(actions(), [action], "workbench keyboard {key}");
            view.update(cx, |s, _| s.model.apply(action));
            draw(win, cx);
        }
    }
}

pub fn run() {
    let out = std::env::var_os("MIDISPLAY_G2_SNAPSHOTS").expect("set MIDISPLAY_G2_SNAPSHOTS");
    let out = std::path::PathBuf::from(out);
    std::fs::create_dir_all(&out).unwrap();
    let tones = std::env::var_os("MIDISPLAY_TONE_CHECK").is_some();
    let (tx, rx) = async_channel::bounded(64);
    TX.set(tx).unwrap();
    let data = fixture();
    assert!(unsafe { live::md_live_snapshot(data.as_ptr(), data.len()) });
    let Message::Snapshot(fixture) = rx.try_recv().unwrap() else {
        unreachable!()
    };
    let app = gpui_platform::application().with_quit_mode(QuitMode::Explicit);
    app.run(move |cx| {
        cx.intercept_keystrokes(|e, w, cx| {
            if inspector_keystroke(&e.keystroke, w, cx) {
                cx.stop_propagation();
            }
        })
        .detach();
        cx.text_system()
            .add_fonts(vec![
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-400.ttf")),
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-500.ttf")),
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-600.ttf")),
            ])
            .unwrap();
        live::receive(*fixture);
        let mut model = Model::default();
        live::sync_preferences(&mut model);
        let old = model;
        live::audio::update(Action::Device(live::Op::Sync), &old, &mut model);
        cx.spawn(async move |cx| {
            let mut jobs = Vec::new();
            for dark in [false, true] {
                for page in 0..model::NAV.len() {
                    jobs.push((CENTER, page, 0, dark));
                }
                jobs.push((CENTER, 2, 1, dark));
                jobs.extend([
                    (CENTER, 10, 1, dark),
                    (CENTER, 10, 2, dark),
                    (CENTER, 0, 3, dark),
                    (CENTER, 0, 4, dark),
                    (CENTER, 1, 3, dark), // Wide floating inspector.
                    (CENTER, 1, 4, dark), // Smallest floating inspector.
                    (CENTER, 2, 4, dark), // Narrow topology.
                    (CENTER, 8, 1, dark),
                ]);
                for tab in 0..5 {
                    jobs.push((PANEL, 0, tab, dark));
                }
                jobs.push((HUD, 0, 0, dark));
                jobs.push((NOTICE, 0, 0, dark));
                jobs.push((RULERS, 0, 0, dark));
            }
            jobs.extend([
                (CENTER, 0, 5, false),
                (PANEL, 0, 5, false),
                (CENTER, 2, 5, false),
                (CENTER, 2, 6, false),
                (CENTER, 0, 7, false),
                (PANEL, 0, 7, false),
                (CENTER, 0, 8, true),
                (CENTER, 2, 8, true),
                (CENTER, 0, sources::MENU, false),
                (CENTER, 0, sources::MENU, true),
                (CENTER, 0, sources::LONG_MENU, false),
                (CENTER, 0, sources::LONG_MENU, true),
                (CENTER, 2, 11, false),
                (CENTER, 2, 11, true),
            ]);
            if tones {
                // Synthetic data only. Use the same resting states across backends,
                // independent of physical pointer position and OS animation settings.
                jobs.retain(|&(role, page, tab, _)| match role {
                    CENTER => tab == 0 || (page == 2 && tab == 1),
                    PANEL => tab < 3,
                    _ => false,
                });
                println!(
                    "Synthetic color fixtures, fixed preferences: {:?}",
                    material::Comfort::current()
                );
            }
            let bench = std::env::var("MIDISPLAY_RESIZE_CHECK").ok();
            let check_audio = std::env::var("MIDISPLAY_AUDIO_CHECK").as_deref() == Ok("1");
            let check_handoff = std::env::var("MIDISPLAY_HANDOFF_CHECK").as_deref() == Ok("1");
            if check_handoff {
                assert!(
                    !tones && !check_audio && bench.is_none(),
                    "run each snapshot suite separately"
                );
                jobs = handoff::SCENES
                    .iter()
                    .enumerate()
                    .flat_map(|(i, scene)| [false, true].map(|dark| (scene.role(), 0, i, dark)))
                    .collect();
            }
            if check_audio {
                assert!(
                    !tones && bench.is_none(),
                    "run each snapshot suite separately"
                );
                jobs = audio::SCENES
                    .iter()
                    .enumerate()
                    .map(|(i, &(_, dark))| (CENTER, 7, i, dark))
                    .collect();
            }
            if let Some(key) = &bench {
                let page = if key.contains("about") {
                    11
                } else if key.contains("arrange") {
                    2
                } else if key.contains("audio") {
                    7
                } else if key.contains("wheel") {
                    model::MOUSE_TRACKPAD
                } else {
                    0
                };
                jobs = vec![(CENTER, page, 0, key.contains("dark"))];
            }
            if std::env::var("MIDISPLAY_TRAY_CHECK").as_deref() == Ok("1") {
                assert!(!tones && !check_handoff && !check_audio && bench.is_none());
                jobs.retain(|&(role, ..)| role == PANEL);
            }
            if std::env::var_os("MIDISPLAY_WHEEL_CHECK").is_some() {
                jobs.retain(|&(role, page, tab, _)| {
                    role == CENTER && matches!(page, 3 | 4 | 10 | model::MOUSE_TRACKPAD) && tab == 0
                });
                assert!(!jobs.is_empty(), "no mouse and trackpad scenes selected");
            }
            let count = 2 * jobs.len();
            // Render the same snapshot in both materials, never just the settings swatch.
            for ((role, page, tab, dark), soft) in
                jobs.into_iter().flat_map(|job| [(job, false), (job, true)])
            {
                if bench.as_ref().is_some_and(|s| s.contains("soft") != soft) {
                    continue;
                }
                let audio_scene = check_audio.then(|| audio::SCENES[tab].0);
                let handoff_scene = check_handoff.then(|| handoff::SCENES[tab]);
                let source_menu = !check_handoff
                    && !check_audio
                    && role == CENTER
                    && matches!(tab, sources::MENU | sources::LONG_MENU);
                let history = (role == CENTER && matches!(page, 5 | 6) && tab == 0)
                    || (role == PANEL && tab == 1);
                let tray_audio = role == PANEL && (2..=4).contains(&tab) && !check_handoff;
                buttons::begin(check_handoff || history || tray_audio);
                if !check_handoff && audio_scene.is_none() && tab >= 5 {
                    change_fixture(tab, &rx);
                }
                let mut model = Model {
                    page,
                    tab: if !check_handoff && role == PANEL && tab < 5 {
                        tab.min(2)
                    } else {
                        0
                    },
                    layout_tab: usize::from(page == 2 && tab != 0),
                    settings_tab: if page == 10 { tab } else { 0 },
                    sidebar_hidden: !check_handoff && role == CENTER && page == 0 && tab == 3,
                    soft,
                    depth: if page == 8 && tab == 1 {
                        if dark { 100 } else { 0 }
                    } else {
                        60
                    },
                    dial: role == PANEL && tab == 3,
                    mic: usize::from(role == PANEL && tab == 4),
                    dark,
                    ..model
                };
                if tray_audio {
                    let scene = match tab {
                        3 => audio::Scene::Dial,
                        4 => audio::Scene::Microphones,
                        _ => audio::Scene::Matrix,
                    };
                    scene.configure(&mut model, &rx);
                }
                let (mut opts, rem) =
                    cx.update(|cx| options(role, cx.primary_display().unwrap().as_ref()));
                opts.show = false;
                // Resize checks exercise production density even in the CI harness.
                let static_reference = (tones || check_audio || check_handoff) && bench.is_none();
                if let Some(scene) = handoff_scene {
                    scene.configure(&mut model, &rx, cx);
                    opts.window_bounds = Some(WindowBounds::Windowed(Bounds {
                        origin: point(px(0.), px(0.)),
                        size: scene.size(),
                    }));
                } else if let Some(scene) = audio_scene {
                    scene.configure(&mut model, &rx);
                    opts.window_bounds = Some(WindowBounds::Windowed(Bounds {
                        origin: point(px(0.), px(0.)),
                        size: scene.size(),
                    }));
                } else if static_reference {
                    // Match the Swift reference in logical points, independent of
                    // the CI display's taskbar, DPI and available desktop size.
                    let extent = if role == PANEL {
                        size(px(layout::PANEL_WIDTH), px(layout::PANEL_HEIGHT))
                    } else {
                        size(px(1216.), px(802.))
                    };
                    opts.window_bounds = Some(WindowBounds::Windowed(Bounds {
                        origin: point(px(0.), px(0.)),
                        size: extent,
                    }));
                } else if role == CENTER && page == 1 && tab == 3 {
                    opts.window_bounds = Some(WindowBounds::Windowed(Bounds {
                        origin: point(px(0.), px(0.)),
                        size: size(px(1410.), px(880.)),
                    }));
                } else if role == RULERS
                    || (role == CENTER
                        && (page == 6 || matches!(tab, 4 | 11) || tab == sources::LONG_MENU))
                {
                    opts.window_bounds = Some(WindowBounds::Windowed(Bounds {
                        origin: point(px(60.), px(60.)),
                        size: size(px(962.), px(570.)),
                    }));
                }
                // Win32 defers the requested placement until show. Set the client
                // size explicitly so hidden windows can be sampled without ever
                // presenting them or reading the user's desktop.
                #[cfg(windows)]
                let requested = opts.window_bounds.as_ref().unwrap().get_bounds().size;
                let window = cx
                    .open_window(opts, move |w, cx| {
                        w.set_rem_size(if static_reference { px(16.) } else { rem });
                        cx.new(|_| Surface {
                            role,
                            index: 0,
                            model,
                            gallery: Default::default(),
                            motion: Default::default(),
                            resize: Default::default(),
                            gestures: Default::default(),
                        })
                    })
                    .await
                    .unwrap();
                let gestures = window.update(cx, |s, _, _| s.gestures.clone()).unwrap();
                cx.update(|cx| {
                    cx.update_window(window.into(), |_, w, cx| {
                        #[cfg(windows)]
                        if static_reference
                            || matches!(role, PANEL | NOTICE)
                            || bench.is_some()
                            || source_menu
                            || (role == CENTER && matches!(tab, 3 | 4))
                        {
                            w.resize(requested);
                        }
                        if tones && role == CENTER && page == 0 && !dark && !soft {
                            println!("Renderer: {:?}", w.gpu_specs());
                        }
                        // A hidden macOS window inherits the physical cursor.
                        // Park this window's virtual pointer on its empty margin
                        // to make the baseline independent of the user's mouse.
                        w.dispatch_event(
                            PlatformInput::MouseMove(MouseMoveEvent {
                                position: point(px(1.), px(1.)),
                                ..Default::default()
                            }),
                            cx,
                        );
                        draw(w, cx);
                        if role == CENTER && !static_reference {
                            assert_eq!(w.rem_size(), rem, "unexpected center density");
                        }
                    })
                })
                .unwrap();
                cx.background_executor()
                    .timer(Duration::from_millis(125))
                    .await;
                if bench.is_some() {
                    resize::run(window, cx, &out).await;
                    cx.update(|cx| cx.quit());
                    return;
                }
                #[cfg(target_os = "macos")]
                if !check_handoff
                    && role == CENTER
                    && page == 0
                    && tab == 0
                    && !material::Comfort::current().still
                    && !material::Comfort::current().opaque
                {
                    let ready = window.update(cx, |s, _, _| s.gallery.ready()).unwrap();
                    assert_eq!(
                        ready,
                        !soft && std::env::var_os("MIDISPLAY_GALLERY_TEST_LIB").is_some(),
                        "unexpected native path for the resting desktop"
                    );
                }
                cx.update(|cx| {
                    cx.update_window(window.into(), |_, w, cx| {
                        material::take_glass_requests();
                        draw(w, cx);
                        // Win32 delivers the requested resize asynchronously.
                        #[cfg(windows)]
                        if matches!(role, PANEL | NOTICE) || source_menu {
                            let actual = w.viewport_size();
                            assert!(
                                (actual.width - requested.width).abs() <= px(1.)
                                    && (actual.height - requested.height).abs() <= px(1.),
                                "unexpected viewport {actual:?}, requested {requested:?}"
                            );
                        }
                        // Open against the settled client bounds. Opening before
                        // WM_SIZE anchors the menu to the default desktop-sized window.
                        if source_menu {
                            sources::open_menu(&gestures, w, cx, tab == sources::LONG_MENU);
                        }
                        let name = format!(
                            "{}{}-{}",
                            if soft { "soft-" } else { "" },
                            if dark { "dark" } else { "light" },
                            audio_scene.map_or_else(
                                || handoff_scene.map_or_else(
                                    || format!("{role}-{page}-{tab}"),
                                    |s| format!("handoff-{s:?}")
                                ),
                                |s| format!("audio-{s:?}")
                            )
                        );
                        let frame = w.render_to_image().unwrap();
                        let requests = material::take_glass_requests();
                        if soft || material::Comfort::current().opaque {
                            assert_eq!(requests, 0, "unexpected glass in {name}");
                        } else if check_audio
                            || check_handoff
                            || (role == CENTER && page == 0 && tab == 0)
                        {
                            assert!(requests > 0, "missing glass in {name}");
                        }
                        assert!(
                            frame.width() > 100
                                && frame.height() > 50
                                && frame.pixels().any(|p| p.0[3] > 128)
                        );
                        #[cfg(windows)]
                        if role == NOTICE {
                            let (w, h) = frame.dimensions();
                            for (x, y) in [(1, 1), (w - 2, 1), (1, h - 2), (w - 2, h - 2)] {
                                assert_eq!(
                                    frame.get_pixel(x, y).0[3],
                                    0,
                                    "opaque corner in {name}"
                                );
                            }
                            assert!(
                                frame.get_pixel(w / 2, h / 2).0[3] > 190,
                                "empty card in {name}"
                            );
                        }
                        #[cfg(target_os = "macos")]
                        if role == NOTICE {
                            // Below the text but inside the card. The Metal
                            // snapshot precedes AppKit's behind-window blur.
                            let alpha =
                                frame.get_pixel(frame.width() / 2, frame.height() * 2 / 3).0[3];
                            if soft || material::Comfort::current().opaque {
                                assert_eq!(alpha, 255, "unexpected transparency in {name}");
                            } else {
                                assert!(
                                    (190..=245).contains(&alpha),
                                    "notice alpha {alpha} in {name}"
                                );
                            }
                        }
                        frame.save(out.join(format!("{name}.png"))).unwrap();
                        if let Some(scene) = handoff_scene {
                            scene.verify(w, cx, &rx);
                            println!("ok {name} glass requests={requests}");
                            w.remove_window();
                            return;
                        }
                        if let Some(scene) = audio_scene {
                            if scene == audio::Scene::Matrix {
                                // A clickable icon can still be invisible when the SVG is
                                // missing its own tint. Sample inside, away from the rim.
                                for key in [
                                    "audio-dial",
                                    "audio-grid",
                                    "audio-route-21-11",
                                    "audio-more-0",
                                ] {
                                    let b = gestures.test_target(key).unwrap();
                                    let scale = w.scale_factor();
                                    let x = (f32::from(b.center().x) * scale).round() as u32;
                                    let y = (f32::from(b.center().y) * scale).round() as u32;
                                    let radius = (9. * scale) as u32;
                                    let mut lo = u8::MAX;
                                    let mut hi = 0u8;
                                    for yy in y - radius..y + radius {
                                        for xx in x - radius..x + radius {
                                            let v = frame.get_pixel(xx, yy).0[0];
                                            lo = lo.min(v);
                                            hi = hi.max(v);
                                        }
                                    }
                                    assert!(hi - lo > 35, "missing {key} glyph on {name}");
                                }
                            }
                            scene.verify(&gestures, w, cx, &rx);
                            println!(
                                "ok {name} {}x{} requests={requests}",
                                frame.width(),
                                frame.height()
                            );
                            w.remove_window();
                            return;
                        }
                        if role == CENTER && page == 7 && tab == 0 {
                            check_settings_selection(w, cx, &rx);
                        }
                        if tones {
                            // Check the resolved pixels, not only the submitted colors.
                            // The central margin above the desk is outside the title,
                            // controls and glows in the fixed-size reference scene.
                            if role == CENTER && page == 0 {
                                let paper = frame.get_pixel(frame.width() / 2, frame.height() / 24);
                                let expected: [u8; 3] = match (soft, dark) {
                                    (false, false) => [241, 243, 245],
                                    (false, true) => [22, 24, 27],
                                    (true, false) => [246, 247, 249],
                                    (true, true) => [26, 28, 32],
                                };
                                println!("Window sample: {name} {:?}", paper.0);
                                assert!(
                                    (0..3).all(|i| paper[i].abs_diff(expected[i]) <= 3),
                                    "unexpected {name} paper: {paper:?}"
                                );
                            }
                            println!(
                                "ok {name} {}x{} glass requests={requests}",
                                frame.width(),
                                frame.height()
                            );
                            w.remove_window();
                            return;
                        }
                        if role == CENTER
                            && page == 0
                            && tab == 0
                            && !soft
                            && std::env::var_os("MIDISPLAY_CHECK_MOTION").is_some()
                            && !material::Comfort::current().still
                            && !material::Comfort::current().opaque
                        {
                            lift::verify(&gestures, w, cx, &rx, &out, dark);
                        }
                        if role == CENTER && page == 1 && matches!(tab, 3 | 4) {
                            sources::verify_inspector(&gestures, w, cx, &rx);
                        }
                        if history {
                            assert!(gestures.test_target("subpage-5").is_none());
                            assert!(gestures.test_target("subpage-6").is_none());
                            assert!(buttons::target("peer-24-copy").is_none());
                            let copy = buttons::target("peer-22-copy")
                                .expect("history action")
                                .center();
                            while rx.try_recv().is_ok() {}
                            drag(w, cx, copy, copy);
                            assert_eq!(
                                rx.try_recv().unwrap(),
                                Message::Ui(Action::Device(live::Op::Setting(0, "peer.copy", 22)))
                            );
                            if role == PANEL {
                                let filter =
                                    buttons::target("tray-source-filter").unwrap().center();
                                drag(w, cx, filter, filter);
                                assert!(gestures.tray_filter.get());
                                sources::key(w, cx, "escape");
                                assert!(!gestures.tray_filter.get());
                                assert!(rx.try_recv().is_err(), "closing a filter cannot copy");
                            } else {
                                let filter = gestures
                                    .test_target("图片与视频")
                                    .expect("media filter")
                                    .center();
                                drag(w, cx, filter, filter);
                                assert_eq!(
                                    rx.try_recv().unwrap(),
                                    Message::Ui(Action::Filter(model::HistoryFilter::Media))
                                );
                            }
                        }
                        if tab == 0
                            && ((role == CENTER
                                && matches!(page, 0 | 1 | 3 | 4 | 10 | model::MOUSE_TRACKPAD))
                                || role == PANEL)
                        {
                            check_controls(&gestures, role, page, w, cx, &rx);
                        }
                        if source_menu {
                            sources::select_last(&gestures, w, cx, &rx, tab == sources::LONG_MENU);
                        }
                        if role == PANEL && (tab == 0 || tray_audio) {
                            mixer::verify(&gestures, w, cx, &rx, tab);
                        }
                        println!("ok {name} requests={requests}");
                        w.remove_window();
                    })
                })
                .unwrap();
                if tray_audio {
                    load_fixture(serde_json::from_slice(&data).unwrap(), &rx);
                }
            }
            if tones {
                println!("{count} static theme captures passed");
            } else {
                println!("{count} theme captures and input checks passed");
            }
            cx.update(|cx| cx.quit());
        })
        .detach();
    });
}
