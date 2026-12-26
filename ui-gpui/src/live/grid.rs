//! The wallpaper grid must not allocate a full-window raster for every resize.
//! Reuse one tiny, antialiased mask at each display density. The fade is
//! sampled at each dot's center rather than over the entire empty canvas.
use super::*;

const DOT: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="4" height="4"><circle cx="2" cy="2" r=".85" fill="white"/></svg>"#;
const DASH: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="4" height="4"><path d="M2 2h1" stroke="white"/></svg>"#;

fn fade(x: f32, y: f32) -> f32 {
    // Original elliptical SVG gradient, r=72%, stops at 35% and 91%.
    let d = ((x - 0.5).powi(2) + (y - 0.5).powi(2)).sqrt() / 0.72;
    ((0.91 - d) / (0.91 - 0.35)).clamp(0., 1.)
}

pub(super) fn grid(tint: Rgba, faded: bool) -> impl IntoElement {
    let (key, data) = if faded {
        ("midisplay/desk-dot", DOT)
    } else {
        ("midisplay/space-dash", DASH)
    };
    canvas(
        |_, _, _| (),
        move |bounds, (), window, cx| {
            let scale = crate::layout::scale(window);
            let pitch = 16. * scale;
            let (width, height) = (f32::from(bounds.size.width), f32::from(bounds.size.height));
            let radius = px(2. * scale);
            let tile = size(radius * 2., radius * 2.);
            let visible = bounds.intersect(&window.content_mask().bounds);
            if visible.is_empty() {
                return;
            }
            window.with_content_mask(Some(ContentMask { bounds: visible }), |window| {
                let first = |v: Pixels| (f32::from(v) / pitch).floor().max(0.) as usize;
                let end = |v: Pixels| (f32::from(v) / pitch).ceil() as usize;
                let columns =
                    first(visible.left() - bounds.left())..end(visible.right() - bounds.left());
                let rows =
                    first(visible.top() - bounds.top())..end(visible.bottom() - bounds.top());
                for row in rows {
                    let y = (row as f32 + 0.5) * pitch;
                    for col in columns.clone() {
                        let x = (col as f32 + 0.5) * pitch;
                        let opacity = if faded {
                            0.16 * fade(x / width, y / height)
                        } else {
                            0.3
                        };
                        if opacity <= 0. {
                            continue;
                        }
                        let origin = bounds.origin + point(px(x) - radius, px(y) - radius);
                        let _ = window.paint_svg(
                            Bounds::new(origin, tile),
                            key.into(),
                            Some(data),
                            TransformationMatrix::unit(),
                            tint.opacity(opacity).into(),
                            cx,
                        );
                    }
                }
            });
        },
    )
    .absolute()
    .inset_0()
    .size_full()
}

#[cfg(test)]
mod tests {
    use super::fade;
    #[test]
    fn field_is_centered_and_fades_at_the_corners() {
        assert_eq!(fade(0.5, 0.5), 1.);
        assert_eq!(fade(0., 0.), 0.);
        assert!((fade(0., 0.5) - fade(0.5, 1.)).abs() < 1e-5);
        assert!(fade(0.1, 0.5) > fade(0.1, 0.2));
    }
}
