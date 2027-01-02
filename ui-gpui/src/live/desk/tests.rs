use super::{
    Columns, DeskLayout, Device, Op, Rect, Scene, State, V27Brightness, V27Routes, center,
    collect_rows,
};
use serde_json::{Value, json};

fn state(monitors: Value) -> State {
    let mut l = State::default();
    l.apply(serde_json::from_value(json!({
        "version":1,"session":1,"generation":1,"ack":0,"result":"","overflow":false,"displays":[],
        "layout":{"tiles":[],"warp":false,"recommended":false,"active":false,"initiator":false,
            "available":false,"undo":false,
            "topology":{"monitors":monitors,"hosts":[
                {"id":0,"name":"Windows"},{"id":1,"name":"Mac","local":true}
            ]}
        }
    })).unwrap());
    l
}

fn port(id: u32, label: &str, host: i32, active: bool) -> Value {
    json!({"id":id, "kind":"dp", "label":label, "host":host,
        "confirmed":false,"detected":true,"active":active,"canActivate":true})
}

#[test]
fn panorama_dim_uses_readings_and_preserves_unavailable_screens() {
    use super::{V27LightTarget, wallpaper_alpha};

    let dim = |value| {
        wallpaper_alpha(&V27Brightness::Available {
            slider_id: String::new(),
            value,
            target: V27LightTarget::Live(7),
        })
    };
    assert_eq!(dim(0), 0.65);
    assert!((dim(50) - 0.875).abs() < 0.0001);
    assert_eq!(dim(100), 1.);
    assert_eq!(wallpaper_alpha(&V27Brightness::Unavailable), 1.);
    assert_eq!(wallpaper_alpha(&V27Brightness::Hidden), 1.);
}

#[test]
fn calibrated_coordinates_keep_negative_origin_and_true_aspects() {
    let l = state(json!([
        {"id":9,"name":"Mi Monitor","displayKey":41,"desktopUm":[0,0,1200000,300000]},
        {"id":2,"name":"Mi Monitor","displayKey":17,"desktopUm":[-350125,-150000,350125,350125]},
        {"id":4,"name":"Book","displayKey":19,"builtin":true,"desktopUm":[1200000,50000,290000,180000]}
    ]));
    let mut rows = collect_rows(&l);
    let scene = Scene::arrange(&mut rows);
    assert!(!scene.unplaced);
    assert_eq!(
        rows.iter().map(|r| (r.key, r.number)).collect::<Vec<_>>(),
        vec![(2, 2), (9, 1), (4, 3)]
    );
    let bounds = scene.bounds.unwrap();
    assert_eq!(
        bounds,
        Rect {
            x: -350.125,
            y: -150.,
            w: 1840.125,
            h: 450.
        }
    );
    let (image, scale) = bounds.fit(910., 300.);
    assert!((image.w - bounds.w * scale).abs() < 1e-6);
    assert!((image.h - bounds.h * scale).abs() < 1e-6);
    assert_eq!(rows[1].millimetres, Some((1200., 300.)));
    assert_eq!(rows[0].millimetres, Some((350.125, 350.125)));
    let cards = l.quick_panels(false, false);
    assert_eq!(cards[0].size, Some((1200., 300.)));
    assert_eq!(cards[0].number, 1);
    assert_eq!(cards[0].select, Some(Device(Op::SelectTopo(9))));
    assert_eq!(cards[0].card.power, None);
    assert_eq!(cards[0].card.brightness, V27Brightness::Hidden);
    assert!(cards[0].card.subtitle.starts_with("48.7″"));
}

#[test]
fn desk_labels_and_numbering_follow_the_selected_physical_screen() {
    let mut l = state(json!([
        {"id":9, "name":"Panel (1)", "displayKey":41, "desktopUm":[0,0,520000,320000],
         "ports":[port(10,"HDMI 1",1,true)]},
        {"id":2, "name":"Panel (2)", "displayKey":17, "desktopUm":[-300000,0,300000,520000],
         "ports":[port(20,"DP",0,true),port(21,"HDMI 2",1,false)]}
    ]));
    for (key, number, source) in [(2, 2, "Windows · DP"), (9, 1, "Mac · HDMI 1")] {
        l.select_topo_request(key);
        let mut rows = collect_rows(&l);
        Scene::arrange(&mut rows);
        assert_eq!(rows.iter().filter(|r| r.selected).count(), 1);
        let selected = rows.iter().find(|r| r.selected).unwrap();
        assert_eq!(selected.number, number);
        assert_eq!(selected.source_label(), source);
        let panels = l.quick_panels(true, true);
        assert_eq!(
            panels
                .iter()
                .find(|p| p.select == Some(selected.select))
                .unwrap()
                .number,
            number
        );
    }
}

#[test]
fn identify_numbers_match_the_initiating_desk_even_when_the_peer_drives_a_panel() {
    let mut l = state(json!([
        {"id":9, "name":"Mi Monitor (2)","displayKey":41,
         "ports":[port(4,"DP",1,false),port(5,"HDMI",0,true)]},
        {"id":5, "name":"右侧主屏","displayKey":17},
        {"id":3, "name":"本机","displayKey":33,"builtin":true},
        {"id":4, "name":"仅对端","ports":[port(7,"DP",0,true)]},
        {"id":8, "name":"远端正在显示","ports":[port(8,"HDMI",0,true),port(9,"DP",1,false)]},
        {"id":12, "name":"已确认接线","connectedLocally":true,"ports":[port(10,"DP",0,true)]}
    ]));
    for (key, name) in [(41, "Mi Monitor"), (17, "右侧主屏"), (33, "本机")] {
        l.snapshot.displays.push(
            serde_json::from_value(json!({
                "key":key,"name":name,"builtin":key==33,"width":1920,"height":1080,
                "hz":60,"mmW":530,"mmH":300,"channel":"DDC","light":50,"off":false,
                "canOff":false,"ports":[],"input":15,"writable":true
            }))
            .unwrap(),
        );
    }
    let mut request = super::Request {
        version: 1,
        session: 1,
        generation: 1,
        key: 0,
        request: 1,
        op: "layout.identify",
        value: 0,
    };
    let command =
        |request| serde_json::from_slice::<Value>(&l.command_bytes(request).unwrap()).unwrap();
    let labels = command(request)["identify"].clone();
    assert_eq!(
        labels,
        json!([
            {"monitor":9,"screen":41,"number":2,"name":"Mi Monitor (2)"},
            {"monitor":5,"screen":17,"number":1,"name":"右侧主屏"},
            {"monitor":3,"screen":33,"number":3,"name":"本机"},
            {"monitor":8,"screen":0,"number":5,"name":"远端正在显示"},
            {"monitor":12,"screen":0,"number":6,"name":"已确认接线"}
        ])
    );
    request.op = "layout.warp";
    assert!(command(request).get("identify").is_none());
    l.snapshot.layout = None;
    let local = serde_json::to_value(l.identify_labels()).unwrap();
    assert_eq!(local.as_array().unwrap().len(), 3);
    assert_eq!(local[0]["monitor"], 0);
    assert_eq!(local[0]["screen"], 41);
}

#[test]
fn rename_shared_panel_targets_only_its_topology_handle_while_the_other_input_is_active() {
    let mut l = state(json!([
        {"id":9,"name":"竖屏","connectedLocally":true,"ports":[port(9,"HDMI",0,true)]},
        {"id":5,"name":"另一台电脑的屏幕","ports":[port(5,"HDMI",0,true)]},
        {"id":8,"name":"笔记本","connectedLocally":true,"builtin":true}
    ]));
    assert!(collect_rows(&l)[0].shared_rename);
    l.select_topo_request(9);
    assert_eq!(l.rename_target(), Some(("竖屏".into(), 0x8000_0009)));
    for id in [5, 8] {
        l.select_topo_request(id);
        assert_eq!(l.rename_target(), None);
    }
}

#[test]
fn identify_limits_label_bytes_without_splitting_unicode_or_leaking_controls() {
    let l = state(
        json!([{"id":6,"displayKey":22,"name":format!("\n\u{2028}\u{2029}{}\u{7f}", "竖".repeat(200))}]),
    );
    let labels = l.identify_labels();
    assert_eq!(labels[0].name, "竖".repeat(85));
}

#[test]
fn missing_position_never_overwrites_calibrated_frame_or_invents_inches() {
    let l = state(json!([
        {"id":5,"name":"Panel","displayKey":9,"desktopUm":[-72000,5000,610000,305000]},
        {"id":8,"name":"Panel","displayKey":10,"mmW":640,"mmH":360,"portrait":true},
        {"id":7,"name":"Panel","displayKey":11,"pxW":5120,"pxH":1440,"desktopUm":[0,0,0,123]},
        {"id":4,"name":"Panel","displayKey":12},
        {"id":6,"name":"Remote","builtin":true,"ports":[port(33,"内置",0,true)]}
    ]));
    let mut rows = collect_rows(&l);
    let scene = Scene::arrange(&mut rows);
    assert!(scene.ratio_only && scene.unplaced);
    assert_eq!(rows.len(), 4);
    assert_eq!(
        rows[0].frame.unwrap(),
        Rect {
            x: -72.,
            y: 5.,
            w: 610.,
            h: 305.
        }
    );
    assert_eq!(rows[1].millimetres, Some((360., 640.)));
    assert_eq!(rows[2].millimetres, None);
    assert!(rows[3].frame.is_none());
    let cards = l.quick_panels(true, true);
    assert_eq!(cards.len(), 5);
    assert_eq!(cards[2].size, Some((5120., 1440.)));
    assert!(!cards[2].card.subtitle.contains('″'));
    assert!(cards[3].size.is_none());
    assert!(Rect::calibrated([i32::MIN, 0, 10, 10]).is_none());
}

#[test]
fn only_detected_routes_and_current_hardware_ack_are_shown() {
    let mut stale = port(23, "HDMI 2", 0, false);
    stale["detected"] = json!(false);
    let mut confirmed = port(25, "USB-C", 0, false);
    confirmed["detected"] = json!(false);
    confirmed["confirmed"] = json!(true);
    let mut l = state(json!([{
        "id":12,"name":"Shared","displayKey":33,"hardwareSwitchKind":"ddc",
        "ports":[port(22,"HDMI 1",1,true), stale, confirmed, port(24,"DP",0,false)]
    }]));
    let op = Op::Setting(24, "layout.topo.activate", 1);
    l.resolve_device_request(24, "layout.topo.activate", 1, op, false)
        .unwrap();
    let cards = l.quick_panels(true, true);
    let V27Routes::Switch(routes) = &cards[0].card.routes else {
        panic!("no live routes")
    };
    assert_eq!(routes.len(), 2);
    assert_eq!(routes[0].label, "HDMI 1");
    assert_eq!(routes[1].label, "DP");
    assert!(routes[0].active && !routes[1].active);
    assert_eq!(routes[1].action, Some(Device(op)));
    assert!(cards[0].pending);
    assert_eq!(collect_rows(&l)[0].host, "Mac");
    assert_eq!(l.status_label(), "正在切换信号源…");
}

#[test]
fn pending_output_volume_is_scoped_to_the_focused_endpoint() {
    let mut l = State::default();
    let track = |id: u32, active: bool| {
        json!({"id":id,"name":"USB","icon":"speaker",
        "volume":35,"muted":false,"bits":0,"active":active,"effective":[],"hint":""})
    };
    l.snapshot.audio = Some(
        serde_json::from_value(json!({
            "hosts":[track(1,true),null], "outputs":[track(31,false),track(32,true)],"inputs":[],
            "master":track(0,true),"dial":false,"visible":true,"aec":false,"processing":false,
            "keys":false,"tap":false,"bridge":""
        }))
        .unwrap(),
    );
    assert_eq!(l.quick_output().map(|(t, v)| (t.id, v)), Some((32, 35)));
    l.resolve_device_request(
        32,
        "audio.volume",
        59,
        Op::Setting(32, "audio.volume", 59),
        false,
    )
    .unwrap();
    assert_eq!(l.quick_output().map(|(t, v)| (t.id, v)), Some((32, 59)));
    l.snapshot.audio.as_mut().unwrap().outputs.pop();
    assert!(l.quick_output().is_none());
}

#[test]
fn keyboard_requires_connected_peer_and_real_cross_action() {
    let entry = |link: &str, actions: Value| {
        json!({
            "id":42,"title":"Win","detail":"","host":0,"link":link,"actions":actions,"enabled":false
        })
    };
    let peer = |link: &str, actions: Value, enabled: bool| -> center::collaboration::Peers {
        let mut cross = entry("", actions);
        cross["enabled"] = json!(enabled);
        serde_json::from_value(json!({
            "active":[entry(link,json!([]))],"keyboard":[cross],
            "nearby":[],"trusted":[],"relay":[],"sharing":[],"pending":[],"clipboard":[],
            "transfers":[],"directory":[],"scanning":false,"status":""
        }))
        .unwrap()
    };
    assert!(peer("", json!(["cross"]), true).quick_kvm().is_none());
    assert!(
        peer("ethernet", json!(["follow"]), true)
            .quick_kvm()
            .is_none()
    );
    for enabled in [false, true, false, true] {
        assert_eq!(
            peer("ethernet", json!(["cross"]), enabled).quick_kvm(),
            Some(("Win", enabled, Device(Op::Setting(0, "peer.cross", 42))))
        );
    }
}

#[test]
fn regular_and_large_workbenches_preserve_the_reference_layout() {
    // The page insets consume 72pt vertically and 244pt horizontally at
    // both production and comparison-window sizes.
    for (w, h, canvas) in [(1110., 776., 304.), (1216., 802., 330.)] {
        let desk = DeskLayout::new(w - 244., h - 72., 3);
        assert_eq!(desk.canvas_h, canvas);
        assert_eq!(desk.columns.height(), 70.);
        assert_eq!((desk.gap, desk.panel), (14., 74.));
    }
    let monitor = Rect {
        x: -600.,
        y: 0.,
        w: 1600.,
        h: 300.,
    };
    let large = DeskLayout::new(2100., 1440., 3);
    assert_eq!(large.canvas_h, 330.);
    let (frame, scale) = monitor.fit(2100., large.canvas_h);
    assert_eq!(scale, monitor.fit(972., 330.).1);
    assert_eq!(frame.w, 942.);
    assert_eq!(frame.x * 2. + frame.w, 2100.);
    assert_eq!(frame.y * 2. + frame.h, 330.);
    assert_eq!(frame.h, scale * monitor.h);
}

#[test]
fn overview_tabs_keep_one_row_across_the_old_action_wrap_threshold() {
    let narrow = DeskLayout::new(574., 730., 2);
    let wide = DeskLayout::new(575., 730., 2);
    assert_eq!(narrow.canvas_h, wide.canvas_h);
}

#[test]
fn height_changes_never_shrink_the_canvas_or_resize_controls() {
    // 726 -> 727 used to shrink the three-monitor canvas by 59pt.
    assert_eq!(DeskLayout::new(866., 726. - 72., 3).canvas_h, 254.);
    assert_eq!(DeskLayout::new(866., 727. - 72., 3).canvas_h, 255.);
    for width in [380., 700., 734., 866., 972.] {
        for count in [0, 1, 2, 3, 4, 8] {
            let first = DeskLayout::new(width, 570. - 72., count);
            let mut previous = first.canvas_h;
            for h in 571..=1100 {
                let next = DeskLayout::new(width, h as f32 - 72., count);
                assert_eq!(first.columns.height(), next.columns.height());
                assert_eq!(first.columns.header, next.columns.header);
                assert_eq!(first.panel, next.panel);
                assert_eq!(first.gap, next.gap);
                assert!((164.0..=460.).contains(&next.canvas_h));
                assert!((0.0..=1.0).contains(&(next.canvas_h - previous)));
                previous = next.canvas_h;
            }
        }
    }
}

#[test]
fn regular_workbench_columns_grow_continuously_with_the_window() {
    let mut previous = Columns::for_width(732., false);
    for width in 733..=2048 {
        let width = width as f32;
        let c = Columns::for_width(width, false);
        assert!(!c.stacked);
        for delta in [
            c.name - previous.name,
            c.route - previous.route,
            c.light - previous.light,
        ] {
            assert!((0.0..=1.001).contains(&delta));
        }
        let used = 2. * c.inset + 3. * c.gap + c.name + c.route + c.light + 48.;
        assert!((used - width).abs() < 0.01);
        previous = c;
    }
}

#[test]
fn responsive_table_keeps_one_row_even_with_eight_inputs() {
    let ports = (1..=8)
        .map(|i| port(i, "DP", 1, i == 1))
        .collect::<Vec<_>>();
    let l = state(json!([{"id":1,"name":"Multi","displayKey":1,"ports":ports}]));
    let rows = collect_rows(&l);
    for width in [380., 508., 705., 732., 810., 850., 1040., 1640.] {
        let c = Columns::for_width(width, true);
        assert!(matches!(&rows[0].card.routes, V27Routes::Switch(v) if v.len() == 8));
        assert_eq!(
            c.height(),
            if c.narrow {
                146.
            } else if c.stacked {
                108.
            } else {
                60.
            }
        );
        assert!(c.light >= 130.);
        assert!(c.route >= 200.);
        if !c.stacked {
            let used = 2. * c.inset + 3. * c.gap + c.name + c.route + c.light + 48.;
            assert!((used - width).abs() < 0.01);
        }
    }
}

#[test]
fn zero_or_single_observed_port_never_reveals_local_hardware_presets() {
    let mut l = state(json!([{
        "id":12,"name":"Mi Monitor","displayKey":33,"hardwareSwitchKind":"ddc",
        "ports":[port(10,"DP",1,true)]
    }]));
    let display = serde_json::from_value(json!({
        "key":33,"name":"Mi Monitor","builtin":false,"width":5120,"height":2880,
        "hz":120,"mmW":598,"mmH":336,"channel":"DDC","light":81,"off":false,
        "canOff":false,"input":15,"writable":true,
        "ports":[{"code":15,"label":"DP","host":1},{"code":17,"label":"HDMI 1","host":0},
            {"code":18,"label":"HDMI 2","host":-1}]
    }))
    .unwrap();
    l.snapshot.displays.push(display);

    let views = |l: &State| {
        [
            l.quick_panels(true, true).remove(0).card.routes,
            collect_rows(l).remove(0).card.routes,
            super::manager::managed_rows(l).remove(0).card.routes,
        ]
    };
    for view in views(&l) {
        let V27Routes::Switch(ports) = view else {
            panic!("missing physical input")
        };
        assert_eq!(ports.len(), 1);
        assert_eq!(ports[0].label, "DP");
        assert_eq!(ports[0].action, None);
    }
    let mon = &mut l
        .snapshot
        .layout
        .as_mut()
        .unwrap()
        .topology
        .as_mut()
        .unwrap()
        .monitors[0];
    mon.ports.clear();
    for view in views(&l) {
        assert_eq!(view, V27Routes::Unavailable);
    }
    // A legacy snapshot can still show the read-back and the user's saved
    // mapping, but must never promote the unassigned HDMI 2 preset.
    l.snapshot.layout = None;
    l.selected_topo = 0;
    for view in views(&l) {
        let V27Routes::Switch(ports) = view else {
            panic!("missing legacy mapping")
        };
        assert_eq!(
            ports.iter().map(|p| p.label.as_str()).collect::<Vec<_>>(),
            ["DP", "HDMI 1"]
        );
    }
    // Existing hardware management still has all three configured inputs.
    assert_eq!(l.screen(33).unwrap().ports.len(), 3);
    assert!(
        l.resolve_device_request(33, "input", 17, Op::Input(33, 17), false)
            .is_none()
    );
    assert_eq!(l.confirm, Some(Op::Input(33, 17)));
}

#[test]
fn provisional_sources_require_confirmation_and_retain_their_port_actions() {
    let l = state(json!([{
        "id":1,"displayKey":1,"name":"Multi","hardwareSwitchKind":"ddc",
        "needsActiveChoice":true,
        "ports":[port(71,"HDMI 1",0,true),port(72,"DP",1,true)]
    }]));
    for rows in [collect_rows(&l), super::manager::managed_rows(&l)] {
        assert_eq!(rows[0].source_label(), "待确认");
        let items = rows[0].picker_routes().unwrap();
        assert_eq!(items.len(), 2);
        assert!(items.iter().all(|item| !item.active));
        for (item, id) in items.iter().zip([71, 72]) {
            assert_eq!(
                item.action,
                Some(Device(Op::Setting(id, "layout.topo.activate", 1)))
            );
        }
    }
}

#[test]
fn unmerged_paired_smart_monitor_exposes_direct_hardware_inputs_in_workbench_and_tray() {
    let mut l = state(json!([{
        "id":15,"name":"Redmi 27","displayKey":44,"hardwareSwitchKind":"smart",
        "ports":[port(20,"DP",1,true)]
    }]));
    let mut display: super::super::Screen = serde_json::from_value(json!({
        "key":44,"name":"Redmi 27","builtin":false,"width":2560,"height":1440,
        "hz":144,"mmW":598,"mmH":336,"channel":"智能背光","light":80,"off":false,
        "canOff":false,"input":29,"writable":true,
        "ports":[
            {"code":29,"label":"DP","host":1},
            {"code":23,"label":"HDMI 1","host":0},
            {"code":24,"label":"HDMI 2","host":-1}
        ]
    }))
    .unwrap();
    display.detail.smart = true;
    display.detail.connected = true;
    l.snapshot.displays.push(display);

    for view in [
        l.quick_panels(true, true).remove(0).card.routes,
        collect_rows(&l).remove(0).card.routes,
    ] {
        let V27Routes::Switch(ports) = view else {
            panic!("expected direct smart inputs")
        };
        assert_eq!(
            ports.iter().map(|p| p.label.as_str()).collect::<Vec<_>>(),
            ["DP", "HDMI 1", "HDMI 2"]
        );
        assert!(ports[0].active && ports[0].action.is_none());
        assert_eq!(ports[1].action, Some(Device(Op::QuickInput(44, 23))));
        assert_eq!(ports[2].action, Some(Device(Op::QuickInput(44, 24))));
    }
}

fn direct_control_screen(key: u32, builtin: bool, can_rotate: bool) -> super::super::Screen {
    serde_json::from_value(json!({
        "key": key, "name": "Studio", "builtin": builtin,
        "width": 2560, "height": 1440, "hz": 144,
        "mmW": 598, "mmH": 336, "channel": "DDC", "light": 60,
        "off": false, "canOff": true, "ports": [], "input": 15, "writable": true,
        "rotation": 90, "canRotate": can_rotate,
        "modes": [
            {"id": 101, "w": 2560, "h": 1440, "pxW": 5120, "pxH": 2880, "hidpi": true, "rates": [160, 144, 120, 60], "active": true},
            {"id": 102, "w": 3840, "h": 2160, "pxW": 3840, "pxH": 2160, "hidpi": false, "rates": [120, 60], "active": false},
            {"id": 103, "w": 1920, "h": 1080, "pxW": 3840, "pxH": 2160, "hidpi": false, "rates": [60], "active": false}
        ]
    }))
    .unwrap()
}

#[test]
fn snapshot_display_mode_and_rotation_deserialize_and_validate() {
    let base_display = || {
        json!({
            "key": 11, "name": "Panel", "builtin": false, "width": 2560, "height": 1440,
            "hz": 60, "mmW": 598, "mmH": 336, "channel": "DDC", "light": 50,
            "off": false, "canOff": false, "ports": [], "input": 0, "writable": true
        })
    };
    let snap = |display: Value| -> super::super::Snapshot {
        serde_json::from_value(json!({
            "version": 1, "session": 1, "generation": 1,
            "displays": [display], "overflow": false, "ack": 0, "result": ""
        }))
        .unwrap()
    };

    // Legacy snapshot without rotation/canRotate/modes defaults cleanly.
    let legacy = snap(base_display());
    assert!(legacy.valid());
    assert_eq!(legacy.displays[0].rotation, 0);
    assert!(!legacy.displays[0].can_rotate);
    assert!(legacy.displays[0].modes.is_empty());

    // Valid snapshot with rotation, canRotate, and modes.
    let mut rich = base_display();
    rich["rotation"] = json!(90);
    rich["canRotate"] = json!(true);
    rich["modes"] = json!([
        {"id": 1, "w": 2560, "h": 1440, "pxW": 5120, "pxH": 2880, "hidpi": true, "rates": [144, 60], "active": true}
    ]);
    let valid_rich = snap(rich.clone());
    assert!(valid_rich.valid());
    assert_eq!(valid_rich.displays[0].rotation, 90);
    assert!(valid_rich.displays[0].can_rotate);
    assert_eq!(valid_rich.displays[0].modes.len(), 1);

    // Invalid rotation angle.
    let mut bad_rot = rich.clone();
    bad_rot["rotation"] = json!(45);
    assert!(!snap(bad_rot).valid());

    // Too many modes (> 24).
    let mut too_many = rich.clone();
    too_many["modes"] = json!(
        (1..=25)
            .map(|id| json!({"id": id, "w": 1920, "h": 1080, "rates": [60]}))
            .collect::<Vec<_>>()
    );
    assert!(!snap(too_many).valid());

    // Invalid mode dimensions / id / rate count.
    let mut zero_id = rich.clone();
    zero_id["modes"] = json!([{"id": 0, "w": 1920, "h": 1080, "rates": [60]}]);
    assert!(!snap(zero_id).valid());
    let mut zero_dim = rich.clone();
    zero_dim["modes"] = json!([{"id": 2, "w": 0, "h": 1080, "rates": [60]}]);
    assert!(!snap(zero_dim).valid());
    let mut too_many_rates = rich;
    too_many_rates["modes"] = json!([{"id": 2, "w": 1920, "h": 1080, "rates": (1..=17).collect::<Vec<_>>()}]);
    assert!(!snap(too_many_rates).valid());
}

#[test]
fn inspector_direct_controls_respect_eligibility_and_emit_expected_routes() {
    let mut l = state(json!([{
        "id": 1, "name": "Studio", "displayKey": 11, "activeOnLocal": true
    }]));
    let ext = direct_control_screen(11, false, true);
    l.snapshot.displays.push(ext.clone());
    let mon = l.topo_monitor(1);

    let [rot, mode, hz] = super::manager::inspector_direct_controls(&l, mon, Some(&ext));
    let rot = rot.expect("external rotatable display exposes rotation");
    assert_eq!(rot.id, "inspector-11-rotation");
    assert_eq!(rot.label, "90°");
    assert!(!rot.pending && !rot.disabled);
    assert_eq!(
        rot.routes
            .iter()
            .map(|r| (r.id.as_str(), r.host.as_str(), r.active, r.action))
            .collect::<Vec<_>>(),
        vec![
            (
                "inspector-11-rot-0",
                "标准 (0°)",
                false,
                Some(Device(Op::Setting(11, "rotation", 0))),
            ),
            ("inspector-11-rot-90", "90°", true, None),
            (
                "inspector-11-rot-180",
                "180°",
                false,
                Some(Device(Op::Setting(11, "rotation", 180))),
            ),
            (
                "inspector-11-rot-270",
                "270°",
                false,
                Some(Device(Op::Setting(11, "rotation", 270))),
            ),
        ]
    );

    let mode = mode.expect("modes expose resolution dropdown");
    assert_eq!(mode.id, "inspector-11-mode");
    assert_eq!(mode.label, "2560 × 1440 (HiDPI)");
    assert_eq!(mode.routes[0].id, "inspector-11-mode-101");
    assert_eq!(mode.routes[0].label, "HiDPI");
    assert!(mode.routes[0].active && mode.routes[0].action.is_none());
    assert_eq!(mode.routes[1].id, "inspector-11-mode-102");
    assert_eq!(mode.routes[1].label, "");
    assert_eq!(
        mode.routes[1].action,
        Some(Device(Op::Setting(11, "displayMode", 102)))
    );
    assert_eq!(mode.routes[2].label, "3840×2160");

    let hz = hz.expect("rates expose refresh rate dropdown");
    assert_eq!(hz.id, "inspector-11-hz");
    assert_eq!(hz.label, "144 Hz");
    assert_eq!(
        hz.routes
            .iter()
            .map(|r| (r.id.as_str(), r.host.as_str(), r.active, r.action))
            .collect::<Vec<_>>(),
        vec![
            (
                "inspector-11-hz-160",
                "160 Hz",
                false,
                Some(Device(Op::Setting(11, "refreshRate", 160))),
            ),
            ("inspector-11-hz-144", "144 Hz", true, None),
            (
                "inspector-11-hz-120",
                "120 Hz",
                false,
                Some(Device(Op::Setting(11, "refreshRate", 120))),
            ),
            (
                "inspector-11-hz-60",
                "60 Hz",
                false,
                Some(Device(Op::Setting(11, "refreshRate", 60))),
            ),
        ]
    );

    // Builtin display hides rotation while keeping resolution and refresh rate.
    let builtin = direct_control_screen(12, true, true);
    let [rot_b, mode_b, hz_b] = super::manager::inspector_direct_controls(&l, None, Some(&builtin));
    assert!(rot_b.is_none());
    assert!(mode_b.is_some());
    assert!(hz_b.is_some());

    // can_rotate == false hides rotation.
    let no_rot = direct_control_screen(13, false, false);
    assert!(super::manager::inspector_direct_controls(&l, None, Some(&no_rot))[0].is_none());

    // Remote-active monitor stays strictly read-only.
    let mut remote_state = state(json!([{
        "id": 2, "name": "Studio", "displayKey": 11, "activeOnLocal": false
    }]));
    remote_state.snapshot.displays.push(ext.clone());
    assert!(
        super::manager::inspector_direct_controls(&remote_state, remote_state.topo_monitor(2), Some(&ext))
            .iter()
            .all(Option::is_none)
    );

    // Soft-off, offline, and virtual screens stay strictly read-only.
    for mutate in [
        (|s: &mut super::super::Screen| s.off = true) as fn(&mut super::super::Screen),
        |s| s.detail.kind = "offline".into(),
        |s| s.detail.kind = "virtual".into(),
    ] {
        let mut s = ext.clone();
        mutate(&mut s);
        assert!(
            super::manager::inspector_direct_controls(&l, None, Some(&s))
                .iter()
                .all(Option::is_none)
        );
    }
}

#[test]
fn direct_control_requests_bypass_confirm_enforce_single_flight_and_guard_targets() {
    let mut l = state(json!([
        {"id": 1, "name": "Studio", "displayKey": 11, "activeOnLocal": true},
        {"id": 2, "name": "Remote", "displayKey": 12, "activeOnLocal": false}
    ]));
    l.snapshot.displays.push(direct_control_screen(11, false, true));
    l.snapshot.displays.push(direct_control_screen(12, false, true));
    l.snapshot.displays.push(direct_control_screen(13, true, false));
    let mut off = direct_control_screen(14, false, true);
    off.off = true;
    l.snapshot.displays.push(off);
    let mut virt = direct_control_screen(15, false, true);
    virt.detail.kind = "virtual".into();
    l.snapshot.displays.push(virt);

    // Reject invalid angle, remote-active, builtin rotation, off, and virtual.
    assert!(
        l.resolve_device_request(11, "rotation", 45, Op::Setting(11, "rotation", 45), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(12, "rotation", 90, Op::Setting(12, "rotation", 90), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(12, "displayMode", 102, Op::Setting(12, "displayMode", 102), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(13, "rotation", 90, Op::Setting(13, "rotation", 90), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(14, "displayMode", 102, Op::Setting(14, "displayMode", 102), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(15, "refreshRate", 120, Op::Setting(15, "refreshRate", 120), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(11, "displayMode", 999, Op::Setting(11, "displayMode", 999), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(11, "refreshRate", 65696, Op::Setting(11, "refreshRate", 65696), false)
            .is_none()
    );
    assert!(
        l.resolve_device_request(0, "rotation", 90, Op::Setting(0, "rotation", 90), false)
            .is_none()
    );

    // Valid rotation passes straight through without confirmation and blocks sibling ops.
    let req = l
        .resolve_device_request(11, "rotation", 180, Op::Setting(11, "rotation", 180), false)
        .expect("rotation request dispatched directly");
    assert_eq!(req.op, "rotation");
    assert_eq!(req.value, 180);
    assert!(!req.debounced());
    assert!(l.confirm.is_none());
    let [rot, mode, hz] = super::manager::inspector_direct_controls(&l, l.topo_monitor(1), l.screen(11));
    assert!(rot.unwrap().pending);
    assert!(mode.unwrap().disabled);
    assert!(hz.unwrap().disabled);
    assert!(
        l.resolve_device_request(11, "displayMode", 102, Op::Setting(11, "displayMode", 102), false)
            .is_none()
    );

    // Clearing pending allows displayMode and refreshRate directly without confirmation.
    l.pending.clear();
    let mode_req = l
        .resolve_device_request(11, "displayMode", 102, Op::Setting(11, "displayMode", 102), false)
        .expect("displayMode request dispatched directly");
    assert_eq!((mode_req.op, mode_req.value), ("displayMode", 102));
    assert!(l.confirm.is_none());
    l.pending.clear();
    let hz_req = l
        .resolve_device_request(11, "refreshRate", 120, Op::Setting(11, "refreshRate", 120), false)
        .expect("refreshRate request dispatched directly");
    assert_eq!((hz_req.op, hz_req.value), ("refreshRate", 120));
    assert!(l.confirm.is_none());
}

#[test]
fn snap_and_format_mouse_speed_follow_default_marker_and_bounds() {
    use super::{format_mouse_speed, snap_mouse_speed};

    // Snap to source_mouse_speed within +/-3.
    assert_eq!(snap_mouse_speed(66, Some(69)), 69);
    assert_eq!(snap_mouse_speed(69, Some(69)), 69);
    assert_eq!(snap_mouse_speed(72, Some(69)), 69);
    assert_eq!(snap_mouse_speed(65, Some(69)), 65);
    assert_eq!(snap_mouse_speed(73, Some(69)), 73);

    // Snap to 100 when source is absent or outside +/-3.
    assert_eq!(snap_mouse_speed(97, None), 100);
    assert_eq!(snap_mouse_speed(103, None), 100);
    assert_eq!(snap_mouse_speed(96, None), 96);
    assert_eq!(snap_mouse_speed(104, None), 104);
    assert_eq!(snap_mouse_speed(97, Some(69)), 100);

    // The visible 1.00× tick stays reachable even near the source speed.
    for source in 94..=106 {
        for raw in 97..=103 {
            assert_eq!(snap_mouse_speed(raw, Some(source)), 100);
        }
    }

    // Out-of-range raw and source values are clamped to 25..=200.
    assert_eq!(snap_mouse_speed(10, None), 25);
    assert_eq!(snap_mouse_speed(250, None), 200);
    assert_eq!(snap_mouse_speed(27, Some(10)), 25);
    assert_eq!(snap_mouse_speed(198, Some(260)), 200);

    assert_eq!(format_mouse_speed(25), "0.25\u{00d7}");
    assert_eq!(format_mouse_speed(69), "0.69\u{00d7}");
    assert_eq!(format_mouse_speed(100), "1.00\u{00d7}");
    assert_eq!(format_mouse_speed(200), "2.00\u{00d7}");
    assert_eq!(format_mouse_speed(10), "0.25\u{00d7}");
    assert_eq!(format_mouse_speed(300), "2.00\u{00d7}");
}

#[test]
fn effective_mouse_speed_prefers_pending_and_debounces_peer_command() {
    let mut l = state(json!([]));
    assert_eq!(l.effective_mouse_speed(), 100);
    assert_eq!(l.source_mouse_speed(), None);

    l.snapshot.collaboration = Some(
        serde_json::from_value(json!({
            "active": [], "nearby": [], "trusted": [], "relay": [], "keyboard": [],
            "sharing": [], "pending": [], "clipboard": [], "transfers": [], "directory": [],
            "scanning": false, "status": "",
            "mouse_speed": 115, "source_mouse_speed": 69
        }))
        .unwrap(),
    );
    assert_eq!(l.effective_mouse_speed(), 115);
    assert_eq!(l.source_mouse_speed(), Some(69));

    // Optimistic pending request overrides snapshot and uses debounce queue.
    let req = l
        .resolve_device_request(
            0,
            "peer.mouse_speed",
            142,
            Op::Setting(0, "peer.mouse_speed", 142),
            false,
        )
        .expect("peer.mouse_speed should not be blocked");
    assert!(req.debounced());
    assert_eq!((req.key, req.op, req.value), (0, "peer.mouse_speed", 142));
    assert!(l.confirm.is_none());
    assert_eq!(l.effective_mouse_speed(), 142);

    // Clearing pending reverts to snapshot reading.
    l.pending.clear();
    assert_eq!(l.effective_mouse_speed(), 115);

    // Snapshot extremes clamp safely to 25..=200.
    let peers = l.snapshot.collaboration.as_mut().unwrap();
    peers.mouse_speed = Some(5);
    peers.source_mouse_speed = Some(999);
    assert_eq!(l.effective_mouse_speed(), 25);
    assert_eq!(l.source_mouse_speed(), Some(200));
}

#[test]
fn kvm_speed_slider_disabled_when_disconnected_legacy_peer_or_cross_off() {
    use super::kvm_speed_enabled;
    let peers_with =
        |link: &str, actions: Value, enabled: bool, mouse_speed: Option<u32>| -> center::collaboration::Peers {
            let mut val = json!({
                "active": [{"id": 1, "title": "Win", "detail": "", "host": 0, "link": link, "actions": []}],
                "keyboard": [{"id": 42, "title": "跨屏", "detail": "", "host": 0, "link": "", "actions": actions, "enabled": enabled}],
                "nearby": [], "trusted": [], "relay": [], "sharing": [], "pending": [],
                "clipboard": [], "transfers": [], "directory": [], "scanning": false, "status": ""
            });
            if let Some(speed) = mouse_speed {
                val["mouse_speed"] = json!(speed);
            }
            serde_json::from_value(val).unwrap()
        };

    let mut l = state(json!([]));
    assert!(!kvm_speed_enabled(&l));

    // Disconnected
    l.snapshot.collaboration = Some(peers_with("", json!(["cross"]), true, Some(100)));
    assert!(!kvm_speed_enabled(&l));

    // Connected + KVM off
    l.snapshot.collaboration = Some(peers_with("ethernet", json!(["cross"]), false, Some(100)));
    assert!(!kvm_speed_enabled(&l));

    // Connected + missing cross action
    l.snapshot.collaboration = Some(peers_with("ethernet", json!(["follow"]), true, Some(100)));
    assert!(!kvm_speed_enabled(&l));

    // Connected + KVM on + legacy peer (mouse_speed omitted / None) -> disabled
    l.snapshot.collaboration = Some(peers_with("ethernet", json!(["cross"]), true, None));
    assert!(!kvm_speed_enabled(&l));

    // Connected + KVM on + capable peer (mouse_speed Some) -> enabled
    l.snapshot.collaboration = Some(peers_with("ethernet", json!(["cross"]), true, Some(100)));
    assert!(kvm_speed_enabled(&l));
}
