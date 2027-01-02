//! Shared pointer capture for segmented controls, switches and continuous sliders.
//! A segment only commits on release, against the latest visible target list.
use crate::{dispatch, kit::Button, layout, model::Action};
use gpui::{prelude::*, *};
use std::{cell::RefCell, rc::Rc, time::Instant};
thread_local! {static CANCEL:std::cell::Cell<u64>=const{std::cell::Cell::new(0)};}
pub fn cancel() {
    CANCEL.set(CANCEL.get().wrapping_add(1));
}

#[derive(Clone)]
pub enum Kind {
    Choice,
    Toggle {
        on: bool,
        directional: bool,
    },
    Dial,
    Range(Rc<dyn Fn(u32) -> Action>),
    BoundedRange {
        min: u32,
        max: u32,
        snap: Option<Rc<dyn Fn(u32) -> u32>>,
        action: Rc<dyn Fn(u32) -> Action>,
    },
}
#[derive(Clone)]
struct Target {
    id: SharedString,
    group: SharedString,
    action: Option<Action>,
    kind: Kind,
    bounds: Bounds<Pixels>,
    clip: Bounds<Pixels>,
}
struct Press {
    start: Point<Pixels>,
    source: Target,
    members: Vec<(SharedString, Option<Action>)>,
    hot: Option<SharedString>,
    value: Option<u32>,
    tracking: Option<Bounds<Pixels>>,
    pan: Option<f32>,
    cancelled: bool,
    epoch: u64,
}
struct Pulse {
    at: Instant,
    pending: bool,
}

impl Pulse {
    fn start() -> Self {
        Self {
            at: Instant::now(),
            pending: true,
        }
    }
}

#[derive(Default)]
struct Session {
    items: Vec<Target>,
    press: Option<Press>,
    // A down/up pair can land between two renders. Preserve the start time so
    // a quick click still raises the lens without delaying its action.
    pulses: std::collections::HashMap<SharedString, Pulse>,
    button: Option<(SharedString, u64)>,
}
fn dial_offset(b: Bounds<Pixels>, p: Point<Pixels>) -> Point<Pixels> {
    (p - b.center()) / (f32::from(b.size.width).max(1.) / 174.)
}
fn range_ratio(b: Bounds<Pixels>, x: Pixels) -> f32 {
    let edge = (b.size.height * 0.50).min(b.size.width * 0.28);
    ((x - b.left() - edge) / (b.size.width - edge * 2.).max(px(1.))).clamp(0., 1.)
}
fn percent(b: Bounds<Pixels>, x: Pixels) -> u32 {
    (range_ratio(b, x) * 100.).round() as u32
}
fn bounded_value(
    b: Bounds<Pixels>,
    x: Pixels,
    min: u32,
    max: u32,
    snap: Option<&Rc<dyn Fn(u32) -> u32>>,
) -> u32 {
    let hi = max.max(min);
    let raw = (min as f32 + range_ratio(b, x) * (hi - min) as f32).round() as u32;
    let clamped = raw.clamp(min, hi);
    snap.as_ref().map_or(clamped, |s| s(clamped).clamp(min, hi))
}
impl Session {
    fn down(&mut self, g: &str, id: &str, p: Point<Pixels>) -> Option<Action> {
        let source = self
            .items
            .iter()
            .find(|i| i.group.as_ref() == g && i.id.as_ref() == id && i.clip.contains(&p))?
            .clone();
        let members = self
            .items
            .iter()
            .filter(|v| v.group == source.group)
            .map(|v| (v.id.clone(), v.action))
            .collect();
        self.pulses.insert(source.group.clone(), Pulse::start());
        let mut press = Press {
            start: p,
            hot: Some(source.id.clone()),
            source,
            members,
            value: None,
            tracking: None,
            pan: None,
            cancelled: false,
            epoch: CANCEL.get(),
        };
        let action = match &press.source.kind {
            Kind::Range(f) => {
                let v = percent(press.source.bounds, p.x);
                press.value = Some(v);
                Some(f(v))
            }
            Kind::BoundedRange {
                min,
                max,
                snap,
                action,
            } => {
                let v = bounded_value(press.source.bounds, p.x, *min, *max, snap.as_ref());
                press.value = Some(v);
                Some(action(v))
            }
            Kind::Dial => {
                let d = dial_offset(press.source.bounds, p);
                press.value = crate::kit::dial_value(d.x.into(), d.y.into());
                press.value.map(Action::Gain)
            }
            _ => None,
        };
        self.press = Some(press);
        action
    }
    fn update(&mut self, p: Point<Pixels>, scale: f32, release: bool) -> Option<Action> {
        let press = self.press.as_mut()?;
        let group = self.items.iter().filter(|v| v.group == press.source.group);
        let changed = group
            .clone()
            .map(|v| (&v.id, v.action))
            .ne(press.members.iter().map(|(id, a)| (id, *a)));
        let delta = p - press.start;
        let dx = f32::from(delta.x);
        let dy = f32::from(delta.y).abs();
        let vertical = dy > 5. * scale
            && dy > dx.abs()
            && !matches!(
                press.source.kind,
                Kind::Range(_) | Kind::BoundedRange { .. } | Kind::Dial
            );
        if changed || press.cancelled || press.epoch != CANCEL.get() || vertical {
            press.cancelled = true;
            press.hot = None;
            return None;
        }
        let src = group.clone().find(|v| v.id == press.source.id)?;
        match &src.kind {
            Kind::Dial => {
                // Any excursion onto the ring, including a press that starts on
                // the ring, disables the center click through the end of this drag.
                let d = dial_offset(src.bounds, p);
                if let Some(v) = crate::kit::dial_value(d.x.into(), d.y.into()) {
                    if press.value.replace(v) != Some(v) {
                        return Some(Action::Gain(v));
                    }
                } else if release
                    && crate::kit::dial_center_click_toggles_mute(
                        true,
                        press.value.is_some(),
                        d.x.into(),
                        d.y.into(),
                    )
                {
                    return src.action;
                }
                None
            }
            Kind::Range(f) => {
                let v = percent(src.bounds, p.x);
                if press.value.replace(v) == Some(v) {
                    return None;
                }
                Some(f(v))
            }
            Kind::BoundedRange {
                min,
                max,
                snap,
                action,
            } => {
                let v = bounded_value(src.bounds, p.x, *min, *max, snap.as_ref());
                if press.value.replace(v) == Some(v) {
                    return None;
                }
                Some(action(v))
            }
            Kind::Toggle { on, directional } => {
                if !src.clip.contains(&p) {
                    press.hot = None;
                    return None;
                }
                press.hot = Some(src.id.clone());
                let new = if dx.abs() < 5. * scale {
                    // Jitter while holding still is not a request to toggle.
                    // Preserve the legacy relief preview and tap-on-release.
                    if *directional && (!release || press.pan.is_some()) {
                        // A drag back to the starting side cancels the change.
                        if press.pan.is_some() {
                            press.pan = Some(if *on { 1. } else { 0. });
                        }
                        press.value = None;
                        return None;
                    }
                    !*on
                } else if *directional {
                    let travel = f32::from(src.bounds.size.width) * 22. / 63.;
                    press.pan =
                        Some(((if *on { 1. } else { 0. }) + dx / travel.max(1.)).clamp(0., 1.));
                    dx > 0.
                } else {
                    p.x >= src.bounds.center().x
                };
                press.value = Some(new as u32);
                src.action.filter(|_| release && new != *on)
            }
            Kind::Choice => {
                let hit = group
                    .clone()
                    .find(|v| v.clip.contains(&p) && v.bounds.contains(&p));
                if !release
                    && (dx.abs() >= 5. * scale || press.tracking.is_some())
                    && let Some(v) = hit
                {
                    // Projection is visual only. Never use the clamped center to
                    // activate an out-of-bounds, disabled or different-row item.
                    let (left, right) = group
                        .fold((v.bounds.left(), v.bounds.right()), |(l, r), item| {
                            (l.min(item.bounds.left()), r.max(item.bounds.right()))
                        });
                    let mut b = v.bounds;
                    b.origin.x =
                        (p.x - b.size.width * 0.5).clamp(left, (right - b.size.width).max(left));
                    press.tracking = Some(b);
                }
                press.hot = hit.map(|v| v.id.clone());
                hit.and_then(|v| v.action).filter(|_| release)
            }
        }
    }
}
#[derive(Clone, Default)]
pub struct Gestures {
    pub(crate) scroll_preview: Rc<std::cell::Cell<crate::center::preferences::ScrollPreview>>,
    pub(crate) audio: Option<crate::center::AudioFocus>,
    session: Rc<RefCell<Session>>,
    pub(crate) sources: crate::live::SourcePicker,
    // Local to this tray window. Never write open/closed state to audio preferences.
    pub(crate) tray_master: Rc<std::cell::Cell<Option<u32>>>,
    pub(crate) tray_output: Rc<std::cell::Cell<bool>>,
    pub(crate) tray_filter: Rc<std::cell::Cell<bool>>,
}
pub(crate) fn epoch() -> u64 {
    CANCEL.get()
}
impl Gestures {
    pub(crate) fn dismiss_popup(&self) -> bool {
        self.sources.dismiss()
            | self.tray_master.take().is_some()
            | self.tray_output.take()
            | self.tray_filter.take()
    }
    #[cfg(feature = "snapshots")]
    pub fn test_target(&self, id: &str) -> Option<Bounds<Pixels>> {
        self.session
            .borrow()
            .items
            .iter()
            .find(|t| t.id.as_ref() == id)
            .map(|t| t.clip)
            .or_else(|| self.sources.test_target(id))
    }
    pub fn begin(&self) {
        self.sources.begin();
        let mut state = self.session.borrow_mut();
        state.items.clear();
        // A successful tab change also advances CANCEL. Preserve the purely
        // decorative pulse across it, never the action or pointer capture.
        state
            .pulses
            .retain(|_, p| p.at.elapsed() < crate::motion::HANG);
        if state
            .button
            .as_ref()
            .is_some_and(|(_, epoch)| *epoch != CANCEL.get())
        {
            state.button = None;
        }
        if state
            .press
            .as_ref()
            .is_some_and(|p| p.epoch != CANCEL.get())
        {
            state.press = None;
        }
    }
    pub fn active(&self, group: &str) -> Option<(SharedString, Option<u32>)> {
        let state = self.session.borrow();
        let p = state.press.as_ref()?;
        (p.source.group.as_ref() == group && !p.cancelled && p.epoch == CANCEL.get())
            .then_some((p.hot.clone()?, p.value))
    }
    pub fn pulse(&self, group: &str) -> Option<Instant> {
        self.session.borrow().pulses.get(group).map(|p| p.at)
    }
    pub fn take_native_pulse(&self, group: &str) -> bool {
        self.session
            .borrow_mut()
            .pulses
            .get_mut(group)
            .is_some_and(|pulse| std::mem::take(&mut pulse.pending))
    }
    pub fn pan(&self, id: &str) -> Option<f32> {
        self.active(id)?;
        self.session.borrow().press.as_ref()?.pan
    }
    pub fn tracking(&self, group: &str) -> Option<Bounds<Pixels>> {
        let state = self.session.borrow();
        let press = state.press.as_ref()?;
        (press.source.group.as_ref() == group
            && !press.cancelled
            && press.epoch == CANCEL.get()
            && press.hot.is_some())
        .then_some(press.tracking)
        .flatten()
    }
    pub fn button_down(&self, id: &str) -> bool {
        self.session
            .borrow()
            .button
            .as_ref()
            .is_some_and(|(key, epoch)| key.as_ref() == id && *epoch == CANCEL.get())
    }
    /// Buttons continue to use GPUI's click, focus and keyboard behavior.
    /// This observer only affects the inset of the decorative background.
    pub fn observe_button(&self, button: Button, key: SharedString) -> Button {
        let session = self.session.clone();
        button.on_mouse_down(MouseButton::Left, move |_, w, _| {
            let mut state = session.borrow_mut();
            state.pulses.insert(key.clone(), Pulse::start());
            state.button = Some((key.clone(), CANCEL.get()));
            w.refresh();
        })
    }
    pub fn bind(
        &self,
        button: Button,
        group: &str,
        id: &str,
        a: Option<Action>,
        kind: Kind,
    ) -> Button {
        let me = self.clone();
        let key: SharedString = id.to_owned().into();
        let group: SharedString = group.to_owned().into();
        let target = Target {
            id: key.clone(),
            group: group.clone(),
            action: a,
            kind: kind.clone(),
            bounds: Default::default(),
            clip: Default::default(),
        };
        let down = self.clone();
        let g = group.clone();
        // These standalone groups stay adjacent and mounted as their content
        // changes. Keep keyboard focus in step with the selected segment.
        let follow_focus = matches!(group.as_ref(), "layout-view" | "tray-tabs" | "tray-kind");
        let k = key.clone();
        let keys = self.clone();
        let keyboard_action = if matches!(kind, Kind::Range(_) | Kind::BoundedRange { .. } | Kind::Dial)
        {
            None
        } else {
            a
        };
        button
            .relative()
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .focus_visible(|d| d.border_2().border_color(rgb(0x17936b)))
            .child(
                canvas(
                    |_, _, _| (),
                    move |bounds, _, w, _| {
                        me.session.borrow_mut().items.push(Target {
                            bounds,
                            clip: bounds.intersect(&w.content_mask().bounds),
                            ..target
                        });
                    },
                )
                .absolute()
                .inset_0()
                .size_full(),
            )
            .on_mouse_down(MouseButton::Left, move |e, w, cx| {
                if let Some(a) = down.session.borrow_mut().down(&g, &k, e.position) {
                    dispatch(a);
                }
                w.refresh();
                if !follow_focus {
                    cx.stop_propagation();
                }
            })
            .on_click(move |e, _, _| {
                if matches!(e, ClickEvent::Keyboard(_))
                    && let Some(a) = keyboard_action
                {
                    dispatch(a);
                }
            })
            .on_key_down(move |e, w, cx| {
                let direction = match e.keystroke.key.as_str() {
                    "left" | "down" => -1,
                    "right" | "up" => 1,
                    _ => return,
                };
                match kind {
                    Kind::Choice => {
                        let entries = keys.session.borrow();
                        let group_items: Vec<_> = entries
                            .items
                            .iter()
                            .filter(|item| item.group == group)
                            .collect();
                        if let Some(i) = group_items.iter().position(|item| item.id == key) {
                            let mut j = i as i32 + direction;
                            while let Some(entry) = group_items.get(j as usize) {
                                if let Some(a) = entry.action {
                                    if follow_focus {
                                        if direction > 0 {
                                            w.focus_next(cx);
                                        } else {
                                            w.focus_prev(cx);
                                        }
                                    }
                                    dispatch(a);
                                    break;
                                }
                                j += direction;
                            }
                        }
                    }
                    Kind::Toggle { on, .. } => {
                        if on != (direction > 0)
                            && let Some(a) = a
                        {
                            dispatch(a);
                        }
                    }
                    Kind::Range(_) | Kind::BoundedRange { .. } | Kind::Dial => return,
                }
                cx.stop_propagation();
            })
    }
    pub fn observer(&self) -> impl IntoElement {
        let me = self.clone();
        canvas(
            |_, _, _| (),
            move |_, _, w, _| {
                let drag = me.clone();
                w.on_mouse_event(move |e: &MouseMoveEvent, phase, w, _| {
                    if !phase.capture() {
                        return;
                    }
                    let mut state = drag.session.borrow_mut();
                    if e.pressed_button != Some(MouseButton::Left) && state.button.take().is_some()
                    {
                        w.refresh();
                    }
                    if state.press.is_none() {
                        return;
                    }
                    if e.pressed_button != Some(MouseButton::Left) {
                        state.press = None;
                    } else if let Some(a) = state.update(e.position, layout::scale(w), false) {
                        dispatch(a);
                    }
                    w.refresh();
                });
                w.on_mouse_event(move |e: &MouseUpEvent, phase, w, _| {
                    if !phase.capture() || e.button != MouseButton::Left {
                        return;
                    }
                    let mut state = me.session.borrow_mut();
                    if state.button.take().is_some() {
                        w.refresh();
                    }
                    if state.press.is_none() {
                        return;
                    }
                    let action = state.update(e.position, layout::scale(w), true);
                    state.press = None;
                    if let Some(a) = action {
                        dispatch(a);
                    }
                    w.refresh();
                });
            },
        )
        .absolute()
        .size_0()
    }
}

#[cfg(test)]
mod tests {
    use super::{
        Action, Bounds, Kind, Pixels, Point, Session, Target, cancel, percent, point, px, size,
    };
    fn pos(x: f32, y: f32) -> Point<Pixels> {
        point(px(x), px(y))
    }
    fn rail() -> Session {
        let mut s = Session::default();
        for i in 0..3 {
            let b = Bounds::new(pos(70. * i as f32, 0.), size(px(70.), px(30.)));
            s.items.push(Target {
                group: "g".into(),
                id: i.to_string().into(),
                action: (i != 2).then_some(Action::Tab(i)),
                kind: Kind::Choice,
                bounds: b,
                clip: b,
            });
        }
        s.down("g", "0", pos(30., 10.));
        s
    }
    #[test]
    fn audio_picker_dismissal_is_scoped_to_the_window() {
        let tray = super::Gestures::default();
        let center = super::Gestures::default();
        tray.tray_output.set(true);
        assert!(!center.dismiss_popup());
        assert!(tray.tray_output.get());
        assert!(tray.dismiss_popup());
        assert!(!tray.dismiss_popup());
        tray.tray_filter.set(true);
        assert!(tray.dismiss_popup());
        assert!(!tray.dismiss_popup());
        tray.tray_master.set(Some(12));
        assert!(tray.dismiss_popup());
        assert!(!tray.dismiss_popup());
    }

    #[test]
    fn a_native_press_is_seen_once_per_click_even_after_a_slow_frame() {
        let gestures = super::Gestures::default();
        *gestures.session.borrow_mut() = rail();
        for _ in 0..3 {
            gestures.session.borrow_mut().down("g", "0", pos(30., 10.));
            let mut s = gestures.session.borrow_mut();
            s.pulses.get_mut("g").unwrap().at -= std::time::Duration::from_millis(64);
            s.press = None;
            drop(s);
            assert!(gestures.take_native_pulse("g"));
            assert!(!gestures.take_native_pulse("g"));
            assert!(gestures.pulse("g").is_some());
        }
        cancel();
        gestures.begin();
        assert!(gestures.active("g").is_none());
        assert!(gestures.pulse("g").is_some());
        gestures
            .session
            .borrow_mut()
            .pulses
            .get_mut("g")
            .unwrap()
            .at -= crate::motion::HANG;
        gestures.begin();
        assert!(gestures.pulse("g").is_none());
    }

    #[test]
    fn projected_segment_moves_continuously_without_changing_hit_testing() {
        let mut s = rail();
        s.update(pos(31., 10.), 1., false);
        assert!(s.press.as_ref().unwrap().tracking.is_none());
        for x in [50., 65., 81., 110.] {
            assert_eq!(s.update(pos(x, 10.), 1., false), None);
            let drag = s.press.as_ref().unwrap().tracking.unwrap();
            assert_eq!(drag.center().x, px(x));
        }
        assert_eq!(s.update(pos(114., 41.), 1., true), None);
    }
    #[test]
    fn directional_switch_taps_drags_and_drag_backs() {
        let start = |directional| {
            let mut s = rail();
            s.items[0].kind = Kind::Toggle {
                on: false,
                directional,
            };
            s.down("g", "0", pos(12., 10.));
            s
        };
        let mut s = start(true);
        s.update(pos(13., 10.), 1., false);
        assert_eq!(s.press.as_ref().unwrap().value, None);
        assert_eq!(s.update(pos(13., 10.), 1., true), Some(Action::Tab(0)));
        let mut s = start(true);
        s.update(pos(20., 10.), 1., false);
        let t = s.press.as_ref().unwrap().pan.unwrap();
        assert!(t > 0. && t < 1.);
        assert_eq!(s.update(pos(12., 10.), 1., true), None);
        assert_eq!(
            start(true).update(pos(28., 10.), 1., true),
            Some(Action::Tab(0))
        );
        assert_eq!(start(true).update(pos(2., 10.), 1., true), None);
        assert_eq!(start(true).update(pos(33., 35.), 1., true), None);
        // Relief retains the old center threshold.
        assert_eq!(start(false).update(pos(28., 10.), 1., true), None);
    }
    #[test]
    fn press_previews_then_commits_once() {
        let mut s = rail();
        assert_eq!(s.update(pos(85., 12.), 1., false), None);
        assert_eq!(s.update(pos(86., 15.), 1., true), Some(Action::Tab(1)));
    }
    #[test]
    fn reject_missing_disabled_outside_cancel_or_vertical() {
        let mut s = rail();
        s.items.pop();
        assert_eq!(s.update(pos(85., 12.), 1., true), None);
        assert_eq!(rail().update(pos(165., 14.), 1., true), None);
        assert_eq!(rail().update(pos(300., 14.), 1., true), None);
        let mut s = rail();
        s.update(pos(31., 24.), 1., false);
        assert_eq!(s.update(pos(90., 15.), 1., true), None);
        let mut s = rail();
        cancel();
        assert_eq!(s.update(pos(85., 12.), 1., true), None);
    }
    #[test]
    fn slider_clamps_and_works_at_small_and_retina_sizes() {
        for scale in [0.75, 1., 2.] {
            let b = Bounds::new(pos(7., 8.), size(px(155. * scale), px(28. * scale)));
            assert_eq!(percent(b, b.left() - px(500.)), 0);
            assert_eq!(percent(b, b.center().x), 50);
            assert_eq!(percent(b, b.right() + px(500.)), 100);
        }
    }
    #[test]
    fn bounded_range_maps_snaps_deduplicates_and_ignores_vertical_cancel() {
        use std::rc::Rc;
        let mut s = Session::default();
        let b = Bounds::new(pos(0., 0.), size(px(203.), px(28.)));
        // edge = 14., usable width = 175. -> 1px per unit in 25..=200.
        s.items.push(Target {
            group: "spd".into(),
            id: "spd".into(),
            action: None,
            kind: Kind::BoundedRange {
                min: 25,
                max: 200,
                snap: Some(Rc::new(|raw| {
                    if raw.abs_diff(69) <= 3 {
                        69
                    } else if raw.abs_diff(100) <= 3 {
                        100
                    } else {
                        raw
                    }
                })),
                action: Rc::new(Action::Gain),
            },
            bounds: b,
            clip: b,
        });
        // raw = 25 + 47 = 72 -> snaps to 69
        assert_eq!(s.down("spd", "spd", pos(14. + 47., 14.)), Some(Action::Gain(69)));
        // raw = 68 -> still snaps to 69, deduplicated
        assert_eq!(s.update(pos(14. + 43., 14.), 1., false), None);
        // large vertical excursion must not cancel range drag; raw = 25 + 77 = 102 -> snaps to 100
        assert_eq!(
            s.update(pos(14. + 77., 120.), 1., false),
            Some(Action::Gain(100))
        );
        // out-of-bounds right clamps to 200
        assert_eq!(s.update(pos(500., 14.), 1., false), Some(Action::Gain(200)));
        // out-of-bounds left clamps to 25
        assert_eq!(s.update(pos(-50., 14.), 1., true), Some(Action::Gain(25)));
    }
}
