// One history per surface. Only controls present on consecutive frames animate.
use gpui::Rgba;
use std::{
    collections::HashMap,
    panic::Location,
    time::{Duration, Instant},
};

struct Tween {
    from: f32,
    target: f32,
    start: Instant,
    seen: bool,
}

#[derive(Default)]
pub struct Motion {
    items: HashMap<(&'static Location<'static>, String), Tween>,
    springs: HashMap<Channel, HashMap<String, Spring>>,
    drags: HashMap<String, (Bounds<Pixels>, bool)>,
    running: bool,
}

impl Motion {
    pub fn finish(&mut self) -> bool {
        self.items.retain(|_, t| std::mem::take(&mut t.seen));
        for (channel, items) in &mut self.springs {
            items.retain(|_, s| {
                std::mem::take(&mut s.seen)
                    && (!channel.transient()
                        || s.position != 0.
                        || s.velocity != 0.
                        || s.target != 0.)
            });
        }
        self.drags.retain(|_, (_, seen)| std::mem::take(seen));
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

/// Mirrors UiUi's LiquidLensView. Only the visual lift hangs after a tap.
/// Business actions and accessibility focus are independent of this clock.
pub const HANG: Duration = Duration::from_millis(220);

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
enum Channel {
    Selection,
    Slider,
    Switch,
    Well,
    Expansion,
    Optics,
    Inset,
    Tracking,
    TileX,
    TileY,
}

impl Channel {
    fn transient(self) -> bool {
        matches!(
            self,
            Self::Expansion | Self::Optics | Self::Inset | Self::Tracking
        )
    }

    fn settle_thresholds(self) -> (f32, f32) {
        match self {
            Self::TileX | Self::TileY => (0.25, 0.5),
            _ => (0.0001, 0.001),
        }
    }
}

#[derive(Clone, Copy)]
pub enum Control {
    Thumb,
    Segment,
    Button,
}

#[derive(Default, Clone, Copy)]
pub struct Lift {
    pub expansion: f32,
    pub optics: f32,
}

#[derive(Clone, Copy)]
struct Curve {
    response: f32,
    damping: f32,
    impulse: f32,
}

impl Curve {
    const fn new(response: f32, damping: f32, impulse: f32) -> Self {
        Self {
            response,
            damping,
            impulse,
        }
    }
    fn omega(self) -> f32 {
        std::f32::consts::TAU / self.response
    }
}

struct Spring {
    position: f32,
    velocity: f32,
    target: f32,
    curve: Curve,
    at: Instant,
    seen: bool,
}

impl Spring {
    fn at(position: f32, curve: Curve, at: Instant) -> Self {
        Self {
            position,
            velocity: 0.,
            target: position,
            curve,
            at,
            seen: true,
        }
    }

    // Closed-form damped spring. No time-step integration or frame-rate
    // dependence, including when a drag changes direction before settling.
    fn advance_with_eps(&mut self, now: Instant, pos_eps: f32, vel_eps: f32) {
        let dt = now.saturating_duration_since(self.at).as_secs_f32();
        self.at = now;
        if dt == 0. || (self.position == self.target && self.velocity == 0.) {
            return;
        }
        let w = self.curve.omega();
        let h = self.curve.damping * w;
        let d = (w * w - h * h).max(0.).sqrt();
        let decay = (-h * dt).exp();
        let c = (d * dt).cos();
        let s = if d > 0. { (d * dt).sin() / d } else { dt };
        let x = self.position - self.target;
        let v = self.velocity;
        self.position = self.target + decay * (x * c + (v + h * x) * s);
        self.velocity = decay * (v * c - (h * v + w * w * x) * s);
        if (self.target - self.position).abs() < pos_eps && self.velocity.abs() < vel_eps {
            self.position = self.target;
            self.velocity = 0.;
        }
    }

    #[cfg(test)]
    fn advance(&mut self, now: Instant) {
        self.advance_with_eps(now, 0.0001, 0.001);
    }

    fn retarget(&mut self, target: f32, curve: Curve) {
        self.velocity += (target - self.target) * curve.omega().powi(2) * curve.impulse;
        self.curve = curve;
        self.target = target;
    }
}

impl Motion {
    fn spring(
        &mut self,
        id: &str,
        channel: Channel,
        target: f32,
        curve: Curve,
        now: Instant,
        edge: Option<Instant>,
    ) -> f32 {
        // A long list of idle buttons should not create springs. Existing
        // controls look up their history by borrowed ID without allocating.
        let items = self.springs.entry(channel).or_default();
        let t = match items.get_mut(id) {
            Some(t) => t,
            None if channel.transient() && target == 0. => return 0.,
            None => items.entry(id.to_owned()).or_insert_with(|| {
                Spring::at(
                    if edge.is_some() { 0. } else { target },
                    curve,
                    edge.unwrap_or(now),
                )
            }),
        };
        t.seen = true;
        let (pos_eps, vel_eps) = channel.settle_thresholds();
        if t.target != target {
            t.advance_with_eps(edge.unwrap_or(now).min(now).max(t.at), pos_eps, vel_eps);
            t.retarget(target, curve);
        }
        t.advance_with_eps(now, pos_eps, vel_eps);
        self.running |= t.position != t.target || t.velocity != 0.;
        t.position
    }

    pub fn tile_position(
        &mut self,
        id: u32,
        target: (f32, f32),
        immediate: bool,
        now: Instant,
    ) -> (f32, f32) {
        let key = id.to_string();
        let curve = Curve::new(0.22, 0.86, 0.0);
        if immediate {
            for (channel, value) in [(Channel::TileX, target.0), (Channel::TileY, target.1)] {
                let items = self.springs.entry(channel).or_default();
                items.insert(key.clone(), Spring::at(value, curve, now));
            }
            return target;
        }
        let x = self.spring(&key, Channel::TileX, target.0, curve, now, None);
        let y = self.spring(&key, Channel::TileY, target.1, curve, now, None);
        (x, y)
    }

    pub fn selection(&mut self, id: &str, on: bool, now: Instant) -> f32 {
        self.spring(
            id,
            Channel::Selection,
            if on { 1. } else { 0. },
            Curve::new(0.25, 1., 0.),
            now,
            None,
        )
        .clamp(0., 1.)
    }

    pub fn native_pressed(&mut self, held: bool, pending: bool) -> bool {
        // A click entirely between frames needs one rising edge, followed by
        // one release frame. UiUi then owns the hang and both springs.
        self.running |= pending && !held;
        held || pending
    }

    // Bypass interpolation during a drag. On release the first frame
    // starts at the pointer, even if the device has not yet replied.
    fn track(&mut self, channel: Channel, id: &str, value: f32, now: Instant) {
        if let Some(t) = self.springs.get_mut(&channel).and_then(|m| m.get_mut(id)) {
            *t = Spring::at(value, t.curve, now);
        }
    }

    pub fn toggle(&mut self, id: &str, target: f32, pan: Option<f32>, now: Instant) -> (f32, f32) {
        if let Some(position) = pan {
            self.track(Channel::Switch, id, position, now);
        }
        let knob = self.spring(
            id,
            Channel::Switch,
            pan.unwrap_or(target),
            Curve::new(0.3, 1., 0.),
            now,
            None,
        );
        let well = self.spring(
            id,
            Channel::Well,
            target,
            Curve::new(if target > 0.5 { 0.68 } else { 0.4 }, 1., 0.),
            now,
            None,
        );
        (knob.clamp(0., 1.), well.clamp(0., 1.))
    }

    pub fn slider(&mut self, id: &str, target: f32, dragging: bool, now: Instant) -> f32 {
        if dragging {
            self.track(Channel::Slider, id, target, now);
        }
        self.spring(
            id,
            Channel::Slider,
            target,
            Curve::new(0.4, 0.8, 0.),
            now,
            None,
        )
        .clamp(0., 1.)
    }

    pub fn lift(
        &mut self,
        id: &str,
        control: Control,
        held: bool,
        pulse: Option<Instant>,
        now: Instant,
    ) -> Lift {
        let button = matches!(control, Control::Button);
        let hang = if button {
            Duration::from_millis(65)
        } else {
            HANG
        };
        let recent = pulse.filter(|t| now.saturating_duration_since(*t) < hang);
        let up = held || recent.is_some();
        self.running |= !held && up;
        let edge = up.then_some(recent.unwrap_or(now));
        let target = if up { 1. } else { 0. };
        let geometry = match control {
            Control::Button if up => Curve::new(0.12, 0.93, 0.),
            Control::Button => Curve::new(0.32, 0.93, 0.),
            Control::Segment => Curve::new(0.25, 1., 0.),
            Control::Thumb if up => Curve::new(0.27, 0.625, 0.032),
            Control::Thumb => Curve::new(0.5, 0.7, 0.016),
        };
        let channel = if button {
            Channel::Inset
        } else {
            Channel::Expansion
        };
        let expansion = self
            .spring(id, channel, target, geometry, now, edge)
            .clamp(-0.06, 1.15);
        let optics = if button {
            0.
        } else {
            let material = if up {
                geometry
            } else {
                Curve::new(0.4, 1., 0.)
            };
            self.spring(id, Channel::Optics, target, material, now, edge)
                .clamp(0., 1.)
        };
        Lift { expansion, optics }
    }

    pub fn follow(
        &mut self,
        group: &str,
        tracking: Option<Bounds<Pixels>>,
        now: Instant,
    ) -> Projection {
        if let Some(b) = tracking {
            if let Some((bounds, _)) = self.drags.get_mut(group) {
                *bounds = b;
            } else {
                self.drags.insert(group.to_owned(), (b, true));
            }
            self.track(Channel::Tracking, group, 1., now);
        }
        let Some((bounds, seen)) = self.drags.get_mut(group) else {
            return Projection::default();
        };
        let drag = *bounds;
        *seen = true;
        let target = if tracking.is_some() { 1. } else { 0. };
        let weight = self.spring(
            group,
            Channel::Tracking,
            target,
            Curve::new(0.28, 1., 0.),
            now,
            None,
        );
        if weight == 0. {
            self.drags.remove(group);
        }
        Projection {
            drag: Some(drag),
            weight,
        }
    }
}

#[derive(Default, Clone, Copy)]
pub struct Projection {
    drag: Option<Bounds<Pixels>>,
    weight: f32,
}

impl Projection {
    pub fn apply(self, mut bounds: Bounds<Pixels>, expansion: f32, scale: f32) -> Bounds<Pixels> {
        if let Some(drag) = self.drag
            && (bounds.center().y - drag.center().y).abs() < bounds.size.height * 0.5
        {
            // Vertical layout always follows the current frame, never stale
            // pointer coordinates captured before a scroll or resize.
            bounds.origin.x += (drag.left() - bounds.left()) * self.weight;
            bounds.size.width += (drag.size.width - bounds.size.width) * self.weight;
        }
        let x = px(6. * expansion * scale);
        let y = px(7. * expansion * scale);
        bounds.origin.x -= x;
        bounds.origin.y -= y;
        bounds.size.width += x * 2.;
        bounds.size.height += y * 2.;
        bounds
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

use gpui::{Bounds, Pixels, point, px, size};

// All members measure in prepaint before any member paints. Blending their
// current bounds keeps the thumb attached even during scrolling or resizing.
#[derive(Default)]
pub struct Rail {
    geometry: [f32; 4],
    weight: f32,
    painted: bool,
}

impl Rail {
    pub fn measure(&mut self, bounds: Bounds<Pixels>, weight: f32) {
        if weight <= 0. {
            return;
        }
        let values = [
            bounds.origin.x,
            bounds.origin.y,
            bounds.size.width,
            bounds.size.height,
        ];
        self.weight += weight;
        for (sum, value) in self.geometry.iter_mut().zip(values) {
            *sum += f32::from(value) * weight;
        }
    }

    pub fn thumb(&mut self) -> Option<(Bounds<Pixels>, f32)> {
        if self.painted || self.weight <= 0. {
            return None;
        }
        self.painted = true;
        let [x, y, w, h] = self.geometry.map(|sum| px(sum / self.weight));
        Some((Bounds::new(point(x, y), size(w, h)), self.weight.min(1.)))
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn quick_taps_extend_lift_but_never_leave_an_idle_clock() {
        let start = Instant::now();
        let ms = |t| start + Duration::from_millis(t);
        let mut m = Motion::default();
        let mut sample = |time, press| {
            let f = m.lift("slider", Control::Thumb, false, Some(ms(press)), ms(time));
            (f, m.finish())
        };
        let (tap, frames) = sample(8, 0);
        assert!(tap.expansion > 0. && tap.expansion < 1. && frames);
        let (lift, _) = sample(175, 0);
        assert!(lift.expansion > 0.95 && lift.optics > 0.95);
        sample(188, 185);
        let (extended, frames) = sample(395, 185);
        assert!(extended.expansion > 0.9 && frames);
        sample(405, 185);
        let (settling, _) = sample(550, 185);
        assert!(settling.expansion < settling.optics && settling.optics < 0.9);
        let (rest, frames) = sample(2000, 185);
        assert_eq!((rest.expansion, rest.optics, frames), (0., 0., false));
    }

    #[test]
    fn idle_buttons_have_no_per_control_timers_or_history() {
        let mut m = Motion::default();
        let start = Instant::now();
        for i in 0..500 {
            let v = m.lift(&format!("button-{i}"), Control::Button, false, None, start);
            assert_eq!(v.expansion, 0.);
        }
        assert!(!m.finish());
        assert!(m.springs.values().all(HashMap::is_empty));
        m.lift("a", Control::Button, true, Some(start), start);
        assert!(m.finish());
        let settled = m.lift(
            "a",
            Control::Button,
            true,
            None,
            start + Duration::from_secs(1),
        );
        assert_eq!(settled.expansion, 1.);
        assert!(!m.finish());
        m.lift(
            "a",
            Control::Button,
            false,
            None,
            start + Duration::from_millis(1100),
        );
        assert!(m.finish());
        m.lift(
            "a",
            Control::Button,
            false,
            None,
            start + Duration::from_secs(2),
        );
        assert!(!m.finish());
        assert!(m.springs.values().all(HashMap::is_empty));
    }

    #[test]
    fn press_rendered_after_release_has_one_native_rising_edge() {
        let mut m = Motion::default();
        assert!(m.native_pressed(false, true));
        assert!(m.finish());
        assert!(!m.native_pressed(false, false));
        assert!(!m.finish());
        assert!(m.native_pressed(true, true));
        assert!(!m.finish());
        assert!(m.native_pressed(true, false));
        assert!(!m.finish());
    }

    #[test]
    fn physical_spring_converges_independently_of_frame_rate() {
        let now = Instant::now();
        for curve in [Curve::new(0.27, 0.625, 0.032), Curve::new(0.25, 1., 0.)] {
            let run = |steps: u64| {
                let mut s = Spring::at(0., curve, now);
                s.retarget(1., curve);
                for i in 1..=steps {
                    s.advance(now + Duration::from_micros(i * 100_000 / steps));
                }
                (s.position, s.velocity)
            };
            let (x, v) = run(1);
            for n in [6, 12, 24] {
                let (p, speed) = run(n);
                assert!((x - p).abs() < 1e-5 && (v - speed).abs() < 1e-4);
            }
        }
    }

    #[test]
    fn drag_bypasses_tweens_and_hidden_controls_forget_their_history() {
        let now = Instant::now();
        let mut m = Motion::default();
        assert_eq!(m.slider("v", 0.12, false, now), 0.12);
        assert_eq!(m.slider("v", 0.86, true, now), 0.86);
        assert_eq!(m.slider("v", 0.62, false, now), 0.86);
        assert_eq!(m.toggle("s", 0., None, now), (0., 0.));
        assert_eq!(m.toggle("s", 1., Some(0.83), now), (0.83, 0.));
        assert!(m.finish());
        assert!(!m.finish());
        assert_eq!(m.slider("v", 0.25, false, now), 0.25);
        assert!(!m.finish());
    }

    #[test]
    fn segment_follows_then_settles_on_current_layout() {
        let mut m = Motion::default();
        let now = Instant::now();
        let press = Bounds::new(point(px(20.), px(10.)), size(px(50.), px(26.)));
        let slot = Bounds::new(point(px(90.), px(10.)), size(px(60.), px(26.)));
        let drag = m.follow("tabs", Some(press), now);
        assert_eq!(drag.apply(slot, 0., 1.), press);
        let lifted = drag.apply(slot, 1., 1.);
        assert_eq!(lifted.center(), press.center());
        assert_eq!(lifted.size, size(px(62.), px(40.)));
        let release = m.follow("tabs", None, now);
        assert_eq!(release.apply(slot, 0., 1.), press);
        let settled = m.follow("tabs", None, now + Duration::from_secs(1));
        assert_eq!(settled.apply(slot, 0., 1.), slot);
    }

    #[test]
    fn one_thumb_travels_between_unequal_items() {
        let mut rail = Rail::default();
        rail.measure(
            Bounds::new(point(px(12.), px(30.)), size(px(54.), px(36.))),
            0.5,
        );
        rail.measure(
            Bounds::new(point(px(144.), px(30.)), size(px(78.), px(36.))),
            0.5,
        );
        let (bounds, opacity) = rail.thumb().unwrap();
        assert_eq!(bounds.origin.x, px(78.));
        assert_eq!(bounds.size.width, px(66.));
        assert_eq!(opacity, 1.);
        assert!(rail.thumb().is_none());
    }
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

    #[test]
    fn tile_position_snaps_when_immediate_and_settles_smoothly() {
        let mut m = Motion::default();
        let start = Instant::now();
        let ms = |t| start + Duration::from_millis(t);
        assert_eq!(m.tile_position(1, (0., 60.), false, start), (0., 60.));
        assert!(!m.finish());
        // Immediate drag snaps with zero running frames.
        assert_eq!(m.tile_position(1, (120., 80.), true, ms(16)), (120., 80.));
        assert!(!m.finish());
        // Retarget non-dragged tile animates smoothly and settles with zero idle polling.
        assert_eq!(m.tile_position(2, (0., 0.), false, start), (0., 0.));
        assert!(!m.finish());
        // First frame at retarget stays at origin and schedules animation frame.
        assert_eq!(m.tile_position(2, (-340., 0.), false, ms(16)), (0., 0.));
        assert!(m.finish());
        let mid = m.tile_position(2, (-340., 0.), false, ms(96));
        assert!(mid.0 < 0. && mid.0 > -340., "mid={mid:?}");
        assert!(m.finish());
        let settled = m.tile_position(2, (-340., 0.), false, ms(1000));
        assert_eq!(settled, (-340., 0.));
        assert!(!m.finish());
    }
}
