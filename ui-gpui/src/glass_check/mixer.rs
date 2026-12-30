//! Hit-test the production tray against the disconnected audio fixture.
use super::*;

pub(super) fn verify(
    gestures: &gesture::Gestures,
    win: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
    tab: usize,
) {
    use crate::model::Action::*;
    let actions = || {
        std::iter::from_fn(|| rx.try_recv().ok())
            .filter_map(|msg| match msg {
                Message::Ui(a) => Some(a),
                _ => None,
            })
            .collect::<Vec<_>>()
    };
    actions();
    let target = |id: &str| {
        gestures
            .test_target(id)
            .unwrap_or_else(|| panic!("missing tray target {id}"))
    };
    let click = |w: &mut gpui::Window, cx: &mut App, id: &str, expected| {
        let p = target(id).center();
        drag(w, cx, p, p);
        assert_eq!(actions(), [expected], "{id}");
    };
    if tab == 0 {
        win.blur(cx);
        draw(win, cx);
        for _ in 0..3 {
            win.focus_next(cx);
            draw(win, cx);
        }
        sources::key(win, cx, "enter");
        assert_eq!(actions(), [Tab(1)], "third tab opens clipboard");
        for (key, id) in [("left", 2), ("left", 0), ("right", 2), ("right", 1)] {
            sources::key(win, cx, key);
            assert_eq!(actions(), [Tab(id)], "arrow navigation uses visual order");
        }
        click(win, cx, "音频路由", Tab(2));
        return;
    }
    // Even when the full mixer uses dials, the tray must keep its matrix.
    let mic = tab == 4;
    let track = if mic { 31 } else { 21 };
    let host = |slot: usize| format!("audio-route-{track}-{}", 11 + slot);
    let local = target(&host(live::LOCAL)).center();
    let peer = target(&host(1 - live::LOCAL)).center();
    assert!(local.x < peer.x && local.y == peer.y);
    for slot in 0..2 {
        click(win, cx, &host(slot), Route(0, slot));
    }
    drag(win, cx, local, peer);
    assert!(
        actions().is_empty(),
        "adjacent route cells must not cross-activate"
    );
    let mute = Device(live::Op::Setting(track, "audio.mute", 0));
    click(win, cx, "audio-mute-0", mute);
    click(
        win,
        cx,
        &format!("tray-device-{track}"),
        if mic { mute } else { Endpoint(0) },
    );
    let slider = |w: &mut gpui::Window, cx: &mut App, id, min| {
        let b = target(&format!("audio-volume-{id}"));
        drag(w, cx, b.center(), point(b.left() + px(1.), b.center().y));
        assert_eq!(
            actions().last(),
            Some(&Device(live::Op::Setting(id, "audio.volume", min)))
        );
    };
    slider(win, cx, track, 0);
    click(
        win,
        cx,
        if mic { "tray-output" } else { "tray-mic" },
        Mic(usize::from(!mic)),
    );
    if !mic {
        assert!(target("audio-route-24-11").size.height >= px(34.));
    }
    for id in [11, 12] {
        let head = buttons::target(&format!("tray-host-{id}"))
            .expect("column header")
            .center();
        drag(win, cx, head, head);
        assert!(actions().is_empty());
        if mic {
            assert!(gestures.tray_master.get().is_none());
        } else {
            assert_eq!(gestures.tray_master.get(), Some(id));
            slider(win, cx, id, 1);
            // An outside click closes the popover without changing a route.
            let p = target("audio-route-24-11").center();
            drag(win, cx, p, p);
            assert!(actions().is_empty());
            assert!(gestures.tray_master.get().is_none());
        }
    }
}
