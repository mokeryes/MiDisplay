//! Resize a real GPUI window backed by the synthetic three-monitor snapshot.
//! The timings separate dispatch (including a yield), scene construction and
//! synchronous GPU readback. These figures are not the monitor's frame rate.
use super::*;
use std::time::Instant;

pub(super) async fn run(window: WindowHandle<Surface>, cx: &mut AsyncApp, out: &std::path::Path) {
    let rem = window.update(cx, |_, w, _| w.rem_size()).unwrap();
    let density = f32::from(rem) / 16.;
    let mut sizes = std::collections::BTreeSet::new();
    let mut final_frame = None;
    for i in 0..51 {
        let t = i as f32;
        let extent = size(px((966. + t * 4.) * density), px((650. + t * 3.) * density));
        let start = Instant::now();
        window.update(cx, |_, w, _| w.resize(extent)).unwrap();
        // Both platforms dispatch native resizing on the foreground executor.
        cx.background_executor()
            .timer(Duration::from_millis(1))
            .await;
        cx.update(|cx| {
            cx.update_window(window.into(), |_, w, cx| {
                let a = start.elapsed().as_micros();
                let actual = w.viewport_size();
                draw(w, cx);
                let b = start.elapsed().as_micros();
                let image = w.render_to_image().unwrap();
                let c = start.elapsed().as_micros();
                assert_eq!(w.rem_size(), rem, "control density changed during resize");
                if i >= 3 {
                    sizes.insert((image.width(), image.height()));
                    println!(
                        "resize,{},{},{},{},{},{},{},{},{}",
                        i - 3,
                        f32::from(actual.width),
                        f32::from(actual.height),
                        image.width(),
                        image.height(),
                        a,
                        b - a,
                        c - b,
                        c
                    );
                }
                if i == 50 {
                    final_frame = Some(image);
                }
            })
        })
        .unwrap();
    }
    // Window managers can coalesce events or constrain the largest sizes.
    assert!(
        sizes.len() >= 24,
        "only {} distinct rendered sizes",
        sizes.len()
    );
    cx.background_executor()
        .timer(Duration::from_millis(180))
        .await;
    window
        .update(cx, |s, w, _| {
            assert!(
                !s.resize.active,
                "resize state must settle even without input"
            );
            assert_eq!(w.rem_size(), rem);
        })
        .unwrap();
    let before = final_frame.unwrap();
    cx.update(|cx| {
        cx.update_window(window.into(), |_, w, cx| {
            draw(w, cx);
            let after = w.render_to_image().unwrap();
            assert_eq!(before.dimensions(), after.dimensions());
            assert!(after.pixels().any(|p| p.0[3] > 128));
            before.save(out.join("drag.png")).unwrap();
            after.save(out.join("rest.png")).unwrap();
            println!(
                "Resize settled: {} sizes, density {density:.2}",
                sizes.len()
            );
            w.remove_window();
        })
    })
    .unwrap();
}
