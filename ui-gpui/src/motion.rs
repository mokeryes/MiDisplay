// One history per surface. Only controls present on consecutive frames animate.
use gpui::Rgba;
use std::{collections::HashMap, panic::Location, time::Instant};

struct Tween {
    from: f32,
    target: f32,
    start: Instant,
    seen: bool,
}

#[derive(Default)]
pub struct Motion {
    items: HashMap<(&'static Location<'static>, String), Tween>,
    running: bool,
}

impl Motion {
    pub fn finish(&mut self) -> bool {
        self.items.retain(|_, t| std::mem::take(&mut t.seen));
        std::mem::take(&mut self.running)
    }

    #[track_caller]
    pub fn select(&mut self, id: &str, on: bool, reduced: bool, now: Instant) -> f32 {
        let target = if on { 1. } else { 0. };
        let t = self
            .items
            .entry((Location::caller(), id.to_owned()))
            .or_insert(Tween {
                from: target,
                target,
                start: now,
                seen: true,
            });
        t.seen = true;
        let u = (now.duration_since(t.start).as_secs_f32() / 0.18).min(1.);
        let value = t.target + (t.from - t.target) * (1. - u).powi(3);
        if reduced || target != t.target {
            t.from = if reduced { target } else { value };
            t.target = target;
            t.start = now;
        }
        let result = if reduced { target } else { value };
        self.running |= result != target;
        result
    }
}

pub fn mix(a: Rgba, b: Rgba, t: f32) -> Rgba {
    let f = |x: f32, y: f32| x * (1. - t) + y * t;
    Rgba {
        r: f(a.r, b.r),
        g: f(a.g, b.g),
        b: f(a.b, b.b),
        a: f(a.a, b.a),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn transitions_reverse_settle_and_respect_reduced_motion() {
        let mut m = Motion::default();
        let start = Instant::now();
        let mut step = |ms, on, reduced| {
            let v = m.select(
                "tab",
                on,
                reduced,
                start + std::time::Duration::from_millis(ms),
            );
            (v, m.finish())
        };
        assert_eq!(step(0, false, false), (0., false));
        assert_eq!(step(10, true, false), (0., true));
        let middle = step(100, true, false).0;
        assert!(middle > 0. && middle < 1.);
        assert_eq!(step(100, false, false), (middle, true));
        assert_eq!(step(290, false, false), (0., false));
        assert_eq!(step(300, true, true), (1., false));
        assert_eq!(step(490, true, false), (1., false));
    }
}
