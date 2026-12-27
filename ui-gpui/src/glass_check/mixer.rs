//! Exercise the same focus order as the native smoke test, followed by a
//! mixer click and a drag into a neighbouring pad. No device is contacted.
use super::*;

pub(super) fn verify(
    win: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
    tab: usize,
) {
    use Action::*;
    let actions = || {
        std::iter::from_fn(|| rx.try_recv().ok())
            .filter_map(|msg| match msg {
                Message::Ui(a) => Some(a),
                _ => None,
            })
            .collect::<Vec<_>>()
    };
    actions();
    if tab == 0 {
        win.blur(cx);
        draw(win, cx);
        for _ in 0..2 {
            win.focus_next(cx);
            draw(win, cx);
        }
        let keystroke = Keystroke::parse("enter").unwrap();
        win.dispatch_event(
            PlatformInput::KeyDown(KeyDownEvent {
                keystroke: keystroke.clone(),
                is_held: false,
                prefer_character_input: false,
            }),
            cx,
        );
        win.dispatch_event(PlatformInput::KeyUp(KeyUpEvent { keystroke }), cx);
        draw(win, cx);
        assert_eq!(
            actions(),
            [Tab(1)],
            "two Tab stops and Enter must open collaboration"
        );
    } else if tab == 2 {
        let scale = layout::scale(win);
        let p = |x: f32, y: f32| point(px(x * scale), px(y * scale));
        // First output in the fixed-width mixer grid, just below host gains.
        let pad = p(94., 199.);
        drag(win, cx, pad, pad);
        let events = actions();
        assert!(
            matches!(events.as_slice(), [BeginGain(2, _), ReleaseGain(2, _)]),
            "{events:?}"
        );
        drag(win, cx, pad, p(224., 199.));
        let events = actions();
        assert!(
            matches!(events.as_slice(),[BeginGain(2,start),DragGain(end),EndGain] if end-start>100),
            "{events:?}"
        );
        // The host and endpoint gain channels use separate capture states.
        let host = p(218., 148.);
        drag(win, cx, host, p(239., 148.));
        let events = actions();
        assert!(
            matches!(
                events.as_slice(),
                [BeginGain(0, _), DragGain(_), ReleaseGain(0, _)]
            ),
            "{events:?}"
        );
    }
}
