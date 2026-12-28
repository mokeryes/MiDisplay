//! Exercise the live workbench via GPUI hit testing. The disconnected receiver
//! lets us assert exactly which device command (if any) a gesture would send.
use super::*;

pub(super) const MENU: usize = 9;
pub(super) const LONG_MENU: usize = 10;

pub(super) fn configure(topo: &mut serde_json::Value, long: bool) {
    topo["hosts"] = json!([
        {"id":1,"name":"设计室的 MacBook Pro","local":true,"online":true},
        {"id":0,"name":"Windows","online":true}
    ]);
    if long {
        topo["hosts"][0]["name"] = json!("设计工作室的 MacBook Pro 16 英寸 · 主力工作电脑");
        topo["hosts"][1]["name"] = json!("Windows 11 Pro · Rendering Workstation 02");
    }
    // Only the first four ports are detected in the short fixture.
    topo["monitors"][1]["ports"] = json!(
        [
            ("DP", 1),
            ("HDMI 1", 0),
            ("HDMI 2", 0),
            ("USB-C", 1),
            ("DP 2", 0),
            ("USB-C 2", 1),
            ("DP 3", 1),
            ("HDMI 3", 0)
        ]
        .into_iter()
        .enumerate()
        .map(|(i, (label, host))| json!({
            "id":21+i, "kind":"other", "label":label, "host":host,
            "detected":long || i<4, "confirmed":true, "active":i==1, "canActivate":true
        }))
        .collect::<Vec<_>>()
    );
}

fn commands(rx: &async_channel::Receiver<Message>) -> Vec<Message> {
    std::iter::from_fn(|| rx.try_recv().ok())
        .filter(|m| !matches!(m, Message::Ui(Action::Device(live::Op::DeskHover(..)))))
        .collect()
}

fn activate(port: u32) -> Message {
    Message::Ui(Action::Device(live::Op::Setting(
        port,
        "layout.topo.activate",
        1,
    )))
}

pub(super) fn key(w: &mut Window, cx: &mut App, name: &'static str) {
    let keystroke = Keystroke::parse(name).unwrap();
    w.dispatch_event(
        PlatformInput::KeyDown(KeyDownEvent {
            keystroke: keystroke.clone(),
            is_held: false,
            prefer_character_input: false,
        }),
        cx,
    );
    w.dispatch_event(PlatformInput::KeyUp(KeyUpEvent { keystroke }), cx);
    draw(w, cx);
}

pub(super) fn verify(
    gestures: &gesture::Gestures,
    w: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
) {
    let target = |id: &str| {
        gestures
            .test_target(id)
            .unwrap_or_else(|| panic!("missing {id}"))
            .center()
    };
    let trigger = target("desk-trigger-topo-1");
    let open = || gestures.test_target("desk-route-topo-1-3").is_some();
    assert!(!open());
    assert!(
        gestures.test_target("desk-trigger-topo-3").is_none(),
        "built-in panel cannot change input"
    );

    // Clicking to inspect, navigating, and cancelling must leave the current
    // device untouched. The key events use the real focus path after opening.
    drag(w, cx, trigger, trigger);
    assert!(open());
    let dp = target("desk-route-topo-1-3");
    key(w, cx, "down");
    key(w, cx, "escape");
    assert!(!open());
    assert_eq!(commands(rx), []);

    // A held activation key must not accept a newly opened selection.
    key(w, cx, "space");
    assert!(open());
    key(w, cx, "down");
    w.dispatch_event(
        PlatformInput::KeyDown(KeyDownEvent {
            keystroke: Keystroke::parse("space").unwrap(),
            is_held: true,
            prefer_character_input: false,
        }),
        cx,
    );
    draw(w, cx);
    assert!(open());
    // A click on a covered control only dismisses the menu.
    let cross = target("desk-cross");
    drag(w, cx, cross, cross);
    assert!(!open());
    assert_eq!(commands(rx), []);
    drag(w, cx, trigger, point(px(-8.), px(-5.)));
    assert!(!open());
    assert_eq!(commands(rx), []);

    // One continuous press/drag/release should never fall through to the
    // controls beneath the floating menu or dispatch a second command.
    drag(w, cx, trigger, dp);
    assert!(!open());
    assert_eq!(commands(rx), [activate(3)]);

    drag(w, cx, trigger, trigger);
    key(w, cx, "down");
    assert!(open());
    assert_eq!(commands(rx), []);
    key(w, cx, "enter");
    assert!(!open());
    assert_eq!(commands(rx), [activate(3)]);
}

pub(super) fn open_menu(gestures: &gesture::Gestures, w: &mut Window, cx: &mut App, long: bool) {
    let button = gestures.test_target("desk-trigger-topo-2").unwrap();
    drag(w, cx, button.center(), button.center());
    assert_eq!(
        gestures.test_target("desk-trigger-topo-2"),
        Some(button),
        "menu must not reflow the workbench"
    );
    if long {
        key(w, cx, "home");
        key(w, cx, "end");
        draw(w, cx);
        let end = gestures.test_target("desk-route-topo-2-28").unwrap();
        assert!(end.size.width > button.size.width && end.size.height > px(0.));
        assert!(end.top() >= px(0.) && end.bottom() <= button.top());
        assert!(end.left() >= px(0.) && end.right() <= w.viewport_size().width);
        return;
    }
    let mut last = None;
    for id in 21..=24 {
        let row = gestures
            .test_target(&format!("desk-route-topo-2-{id}"))
            .unwrap_or_else(|| panic!("missing port {id}"));
        assert!(
            row.left() >= px(0.)
                && row.right() <= w.viewport_size().width
                && row.top() >= px(0.)
                && row.bottom() <= w.viewport_size().height
        );
        assert!(row.size.height > px(0.) && row.size.width > px(0.));
        if let Some(prev) = last {
            assert!(row.top() >= prev, "ports must be stacked, in host order");
        }
        last = Some(row.bottom());
    }
    assert!(gestures.test_target("desk-route-topo-2-25").is_none());
    assert!(gestures.test_target("desk-route-topo-1-2").is_none());
}

pub(super) fn select_last(
    gestures: &gesture::Gestures,
    w: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
    long: bool,
) {
    assert_eq!(commands(rx), []);
    let (id, port) = if long {
        ("desk-route-topo-2-28", 28)
    } else {
        ("desk-route-topo-2-24", 24)
    };
    let p = gestures.test_target(id).unwrap().center();
    drag(w, cx, p, p);
    assert_eq!(commands(rx), [activate(port)]);
    assert!(gestures.test_target(id).is_none());
}

/// The drawer uses the same menu mechanics, but never emits an input switch.
pub(super) fn verify_inspector(
    gestures: &gesture::Gestures,
    w: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
) {
    let trigger = gestures
        .test_target("inspector-display")
        .expect("drawer selector")
        .center();
    commands(rx);
    for (id, op, value) in [
        ("inspector-1-picture-1", "picture", 1),
        ("inspector-1-dimming-3", "dimming", 3),
        ("inspector-1-ble", "ble", 0),
    ] {
        let center = gestures.test_target(id).expect(id).center();
        drag(w, cx, center, center);
        assert_eq!(
            commands(rx),
            [Message::Ui(Action::Device(live::Op::Setting(1, op, value)))],
            "{id}"
        );
    }
    drag(w, cx, trigger, trigger);
    let row = gestures
        .test_target("desk-inspect-topo-2")
        .expect("other screen");
    assert!(row.size.height > px(0.) && row.right() <= w.viewport_size().width);
    key(w, cx, "escape");
    assert!(gestures.test_target("desk-inspect-topo-2").is_none());
    assert!(commands(rx).is_empty());
    drag(w, cx, trigger, row.center());
    assert_eq!(
        commands(rx),
        [Message::Ui(Action::Device(live::Op::SelectTopo(2)))]
    );

    // The same desk stays underneath the card, even at widths that used to
    // dock it. The source control catches column reflow as well as row shifts.
    let underlay = || gestures.test_target("desk-trigger-topo-1").unwrap();
    let original = underlay();
    let view = w.root::<Surface>().flatten().unwrap();
    for open in [false, true] {
        view.update(cx, |s, _| s.model.apply(Action::ToggleInspector));
        draw(w, cx);
        assert_eq!(gestures.test_target("inspector-display").is_some(), open);
        assert_eq!(underlay(), original, "inspector must not reflow the desk");
    }
}
