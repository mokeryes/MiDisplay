// MiDisplay's in-frame backdrop planner. Compiled directly into both GPUI
// backends. Never reorders primitives, reads pixels on the CPU or retains a
// previous frame's scene. All bounds below are in device pixels.
use gpui::{Bounds, PrimitiveBatch, Quad, ScaledPixels, Scene};
use std::ops::Range;

type Rect = Bounds<ScaledPixels>;
type CopyBox = [u32; 4]; // left, top, exclusive right, exclusive bottom
const GUARD: f32 = 34.0; // optics.inc: displacement + blur footprint + bilinear

fn is_glass(q: &Quad) -> bool {
    q.background.as_solid().is_some_and(|c| {
        let index = c.h * 1024.0;
        c.s == 137.0 / 1024.0 && (432.0..=442.0).contains(&index) && index.fract() == 0.0
    })
}

// Window::insert_quad emits a rectangular core and up to four disjoint
// masked strips. They share bounds and pigment but only the strips retain
// corner radii. Their order can change during Scene::finish().
fn restore_radii(quads: &mut [Quad]) {
    let edges: Vec<_> = quads
        .iter()
        .enumerate()
        .filter(|(_, q)| q.corner_radii != Default::default() && is_glass(q))
        .map(|(i, q)| (i, *q))
        .collect();
    for (index, q) in quads.iter_mut().enumerate() {
        if q.corner_radii != Default::default() || !is_glass(q) {
            continue;
        }
        if let Some((_, edge)) = edges
            .iter()
            .filter(|(_, e)| e.bounds == q.bounds && e.background == q.background)
            .min_by_key(|(i, _)| index.abs_diff(*i))
        {
            q.corner_radii = edge.corner_radii;
        }
    }
}

fn copy_box(rect: Rect, width: u32, height: u32) -> CopyBox {
    // Casting negative floats to u32 saturates at zero. Clamp the lower
    // corner as well for a scene created just before a window shrank.
    let x = ((rect.left().0 - GUARD).floor() as u32).min(width - 1);
    let y = ((rect.top().0 - GUARD).floor() as u32).min(height - 1);
    let r = ((rect.right().0 + GUARD).ceil() as u32).clamp(x + 1, width);
    let b = ((rect.bottom().0 + GUARD).ceil() as u32).clamp(y + 1, height);
    [x, y, r, b]
}

struct Span {
    range: Range<usize>,
    glass: bool,
    capture: Option<CopyBox>,
}

pub(crate) struct Plan {
    pub(crate) quads: Vec<Quad>,
    spans: Vec<Span>,
}

impl Plan {
    pub(crate) fn new(scene: &Scene, width: u32, height: u32) -> Option<Self> {
        if width == 0 || height == 0 || !scene.quads.iter().any(is_glass) {
            return None;
        }
        let mut quads = scene.quads.clone();
        restore_radii(&mut quads);
        let mut spans: Vec<Span> = Vec::new();
        // Every lens in a stack samples the preceding layer. Neighbouring
        // controls can share a single copy, even across sprite batches.
        let mut captured: Option<usize> = None;
        let mut dirty: Vec<Rect> = Vec::new();
        let mut lenses: Vec<(usize, Rect)> = Vec::new();
        for batch in scene.batches() {
            let PrimitiveBatch::Quads(range) = batch else {
                if captured.is_some() {
                    record_other(scene, batch, &mut dirty);
                }
                continue;
            };
            let start = range.start;
            for i in range {
                let q = &quads[i];
                let visible = q.bounds.intersect(&q.content_mask.bounds);
                let glass = is_glass(q);
                // Test the whole optical surface, not just the current strip.
                // If a preceding plate overlaps only our left rim, we still
                // need its pixels *before* drawing the core. A second copy
                // between core and rim would refract the lens through itself.
                let fresh = glass
                    && (captured.is_none()
                        || dirty.iter().any(|old| old.intersects(&q.bounds))
                        || lenses.iter().any(|&(j, old)| {
                            let other = &quads[j];
                            old.intersects(&q.bounds)
                                && (other.bounds != q.bounds
                                    || other.background != q.background
                                    || old.intersects(&visible))
                        }));
                if i == start || fresh || spans.last().is_none_or(|last| last.glass != glass) {
                    spans.push(Span {
                        range: i..i + 1,
                        glass,
                        capture: None,
                    });
                } else {
                    spans.last_mut().unwrap().range.end = i + 1;
                }
                if fresh {
                    dirty.clear();
                    lenses.clear();
                    captured = Some(spans.len() - 1);
                }
                if let Some(slot) = captured {
                    if glass {
                        let [x, y, r, b] = copy_box(visible, width, height);
                        let dest = &mut spans[slot].capture;
                        *dest = Some(match *dest {
                            None => [x, y, r, b],
                            Some([a, c, d, e]) => [x.min(a), y.min(c), r.max(d), b.max(e)],
                        });
                        lenses.push((i, visible));
                    } else {
                        dirty.push(visible);
                    }
                }
            }
        }
        Some(Self { quads, spans })
    }

    /// Geometry in draw order. A glass span without a copy uses the most
    /// recent capture in this frame. The first glass span always has a copy.
    pub(crate) fn batches(
        &self,
        range: Range<usize>,
    ) -> impl Iterator<Item = (Range<usize>, bool, Option<CopyBox>)> + '_ {
        let first = self.spans.partition_point(|s| s.range.end <= range.start);
        self.spans[first..]
            .iter()
            .take_while(move |s| s.range.start < range.end)
            .map(|s| (s.range.clone(), s.glass, s.capture))
    }
}

fn record_other(scene: &Scene, batch: PrimitiveBatch, dirty: &mut Vec<Rect>) {
    macro_rules! add {
        ($slice:expr) => {
            dirty.extend(
                $slice
                    .iter()
                    .map(|p| p.bounds.intersect(&p.content_mask.bounds)),
            )
        };
    }
    // Monochrome and subpixel sprites share the transformed vertex path.
    // GPUI keeps the transformed bounds private; the clip remains a safe
    // upper bound when the sprite is moving or rotated.
    macro_rules! add_transformed {
        ($slice:expr) => {
            dirty.extend($slice.iter().map(|p| {
                if p.transformation == Default::default() {
                    p.bounds.intersect(&p.content_mask.bounds)
                } else {
                    p.content_mask.bounds
                }
            }))
        };
    }
    match batch {
        PrimitiveBatch::Shadows(r) => add!(scene.shadows[r]),
        PrimitiveBatch::Underlines(r) => add!(scene.underlines[r]),
        PrimitiveBatch::PolychromeSprites { range, .. } => add!(scene.polychrome_sprites[range]),
        PrimitiveBatch::MonochromeSprites { range, .. } => {
            add_transformed!(scene.monochrome_sprites[range])
        }
        PrimitiveBatch::SubpixelSprites { range, .. } => {
            add_transformed!(scene.subpixel_sprites[range])
        }
        PrimitiveBatch::NativeViews(r) => add!(scene.native_views[r]),
        PrimitiveBatch::Surfaces(r) => add!(scene.surfaces[r]),
        PrimitiveBatch::Paths(r) => {
            dirty.extend(
                scene.paths[r]
                    .iter()
                    .map(|path| *gpui::Primitive::Path(path.clone()).bounds()),
            );
        }
        PrimitiveBatch::Quads(_) => unreachable!(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui::{ContentMask, Corners, ScaledPixels as Px, hsla, point, size};

    fn bounds(x: f32, y: f32, w: f32, h: f32) -> Rect {
        Bounds::new(point(Px(x), Px(y)), size(Px(w), Px(h)))
    }

    fn lens(rect: Rect, kind: u8) -> Quad {
        Quad {
            bounds: rect,
            content_mask: ContentMask { bounds: rect },
            corner_radii: Corners::all(Px(8.0)),
            background: hsla((432.0 + kind as f32) / 1024.0, 137.0 / 1024.0, 0.94, 0.999).into(),
            ..Default::default()
        }
    }

    #[test]
    fn detect_only_exact_materials_and_bound_guard_to_actual_target() {
        let rect = bounds(-4.0, -20.0, 360.0, 190.0);
        for kind in 0..=10 {
            assert!(is_glass(&lens(rect, kind)));
        }
        let mut q = lens(rect, 11);
        assert!(!is_glass(&q));
        q.background = hsla(432.5 / 1024.0, 137.0 / 1024.0, 0.94, 0.5).into();
        assert!(!is_glass(&q));
        let mut scene = Scene::default();
        scene.insert_primitive(q);
        scene.finish();
        assert!(Plan::new(&scene, 75, 30).is_none());
        assert_eq!(copy_box(rect, 75, 30), [0, 0, 75, 30]);
        assert_eq!(
            copy_box(bounds(220., 350., 9., 3.), 75, 30),
            [74, 29, 75, 30]
        );
    }

    #[test]
    fn disjoint_plates_share_a_capture_while_thumb_sees_rail() {
        let mut scene = Scene::default();
        scene.insert_primitive(lens(bounds(40., 40., 80., 36.), 1));
        scene.insert_primitive(lens(bounds(140., 40., 60., 36.), 0));
        scene.insert_primitive(lens(bounds(44., 44., 30., 28.), 3));
        scene.finish();
        let plan = Plan::new(&scene, 400, 200).unwrap();
        let spans = plan.batches(0..3).collect::<Vec<_>>();
        assert_eq!(
            spans,
            [
                (0..2, true, Some([6, 6, 234, 110])),
                (2..3, true, Some([10, 10, 108, 106])),
            ]
        );
    }

    #[test]
    fn overlapping_only_the_rim_still_captures_before_the_core() {
        let mut scene = Scene::default();
        scene.insert_primitive(lens(bounds(0., 0., 12., 32.), 8));
        let mut rim = lens(bounds(8., 0., 90., 32.), 3);
        rim.content_mask.bounds = bounds(8., 0., 16., 32.);
        let mut core = rim;
        core.corner_radii = Default::default();
        core.content_mask.bounds = bounds(24., 0., 74., 32.);
        scene.insert_primitive(core);
        scene.insert_primitive(rim);
        scene.finish();
        let plan = Plan::new(&scene, 150, 40).unwrap();
        assert_eq!(
            plan.batches(0..3).collect::<Vec<_>>(),
            [
                (0..1, true, Some([0, 0, 46, 40])),
                (1..3, true, Some([0, 0, 132, 40])),
            ]
        );
    }

    #[test]
    fn masked_core_and_edge_share_radius_and_sample_without_cross_contamination() {
        let mut scene = Scene::default();
        let mut edge = lens(bounds(0., 0., 72., 30.), 2);
        edge.content_mask.bounds = bounds(0., 0., 12., 30.);
        let mut core = edge;
        core.corner_radii = Default::default();
        core.content_mask.bounds = bounds(12., 0., 60., 30.);
        scene.insert_primitive(core);
        scene.insert_primitive(edge);
        scene.finish();
        let plan = Plan::new(&scene, 72, 30).unwrap();
        assert_eq!(plan.quads[0].corner_radii, edge.corner_radii);
        assert_eq!(plan.quads[0].content_mask.bounds, core.content_mask.bounds);
        assert_eq!(plan.batches(0..2).count(), 1);
        assert_eq!(
            plan.batches(0..2).next(),
            Some((0..2, true, Some([0, 0, 72, 30])))
        );
    }
}
