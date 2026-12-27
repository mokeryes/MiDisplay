//! Sample a real pointer sequence on the desktop. No host is attached.
//! Output is separate from the normal skin and scene matrix.
use super::*;

pub(super) fn verify(
    gestures: &gesture::Gestures,
    win: &mut Window,
    cx: &mut App,
    rx: &async_channel::Receiver<Message>,
    out: &std::path::Path,
    dark: bool,
) {
    let dir = out.join("motion");
    std::fs::create_dir_all(&dir).unwrap();
    let shade = if dark { "dark" } else { "light" };
    let rest = win.render_to_image().unwrap();
    let scale = win.scale_factor();
    for (id, tag) in [("lum-desk-topo-3", "slider"), ("desk-cross", "switch")] {
        let b = gestures.test_target(id).unwrap();
        let inset = b.size.height * 0.5;
        let pos = if tag == "slider" {
            point(
                b.left() + inset + (b.size.width - inset * 2.) * 0.79,
                b.center().y,
            )
        } else {
            point(b.right() - inset, b.center().y)
        };
        win.dispatch_event(
            PlatformInput::MouseMove(MouseMoveEvent {
                position: pos,
                ..Default::default()
            }),
            cx,
        );
        draw(win, cx);
        win.dispatch_event(
            PlatformInput::MouseDown(MouseDownEvent {
                button: MouseButton::Left,
                position: pos,
                click_count: 1,
                ..Default::default()
            }),
            cx,
        );
        draw(win, cx);
        assert!(gestures.active(id).is_some());
        for _ in 0..18 {
            std::thread::sleep(Duration::from_millis(12));
            draw(win, cx);
        }
        let held = win.render_to_image().unwrap();
        held.save(dir.join(format!("{shade}-{tag}-held.png")))
            .unwrap();
        win.dispatch_event(
            PlatformInput::MouseUp(MouseUpEvent {
                button: MouseButton::Left,
                position: pos,
                click_count: 1,
                ..Default::default()
            }),
            cx,
        );
        win.dispatch_event(
            PlatformInput::MouseMove(MouseMoveEvent {
                position: point(px(1.), px(1.)),
                ..Default::default()
            }),
            cx,
        );
        draw(win, cx);
        for _ in 0..40 {
            std::thread::sleep(Duration::from_millis(16));
            draw(win, cx);
        }
        assert!(gestures.active(id).is_none());
        let released = win.render_to_image().unwrap();
        released
            .save(dir.join(format!("{shade}-{tag}-released.png")))
            .unwrap();
        let coords = |v: Pixels| (f32::from(v) * scale).round() as u32;
        let (x, y) = (coords(pos.x), coords(pos.y));
        println!(
            "motion {shade}-{tag} center={x},{y} bounds={b:?} rest={:?} pressed={:?} released={:?}",
            rest.get_pixel(x, y),
            held.get_pixel(x, y),
            released.get_pixel(x, y)
        );
        if tag == "slider" {
            // The lifted lens must keep a continuous green track and
            // preserve the unfilled half's underlying light/dark card.
            let offset = coords(px(7.));
            let green = held.get_pixel(x - offset, y);
            let neutral = held.get_pixel(x + offset, y);
            println!("track {shade} filled={green:?} unfilled={neutral:?}");
            assert!(green[1].saturating_sub(green[0]) > 65 && green[1] > green[2]);
            assert!(if dark {
                neutral[0] < 160
            } else {
                neutral[0] > 160
            });
        }
        let mut lift = 0u64;
        let mut settle = 0u64;
        for y in coords(b.top())..coords(b.bottom()) {
            for x in coords(b.left())..coords(b.right()) {
                for c in 0..3 {
                    let base = rest.get_pixel(x, y)[c];
                    lift += base.abs_diff(held.get_pixel(x, y)[c]) as u64;
                    settle += base.abs_diff(released.get_pixel(x, y)[c]) as u64;
                }
            }
        }
        println!("motion {shade}-{tag} lift={lift} settle={settle}");
        assert!(
            lift > 1000 && settle < lift / 4,
            "check {shade}-{tag} rise and return"
        );
        while rx.try_recv().is_ok() {}
    }
}
