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
