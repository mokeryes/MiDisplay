//! Shared pointer capture for segmented controls, switches and continuous sliders.
//! A segment only commits on release, against the latest visible target list.
use crate::{dispatch, kit::Button, layout, model::Action};
use gpui::{prelude::*, *};
use std::{cell::RefCell, rc::Rc};
thread_local! {static CANCEL:std::cell::Cell<u64>=const{std::cell::Cell::new(0)};}
pub fn cancel() {
    CANCEL.set(CANCEL.get().wrapping_add(1));
}

#[derive(Clone)]
pub enum Kind {
    Choice,
    Toggle(bool),
    Dial,
    Range(Rc<dyn Fn(u32) -> Action>),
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
    cancelled: bool,
    epoch: u64,
}
#[derive(Default)]
struct Session {
    items: Vec<Target>,
    press: Option<Press>,
}
fn dial_offset(b: Bounds<Pixels>, p: Point<Pixels>) -> Point<Pixels> {
    (p - b.center()) / (f32::from(b.size.width).max(1.) / 174.)
}
fn percent(b: Bounds<Pixels>, x: Pixels) -> u32 {
    let edge = (b.size.height * 0.50).min(b.size.width * 0.28);
    (((x - b.left() - edge) / (b.size.width - edge * 2.).max(px(1.))).clamp(0., 1.) * 100.).round()
        as u32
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
        let mut press = Press {
            start: p,
            hot: Some(source.id.clone()),
            source,
            members,
            value: None,
            cancelled: false,
            epoch: CANCEL.get(),
        };
        let action = if let Kind::Range(f) = &press.source.kind {
            let v = percent(press.source.bounds, p.x);
            press.value = Some(v);
            Some(f(v))
        } else {
            None
        };
        let action = if matches!(press.source.kind, Kind::Dial) {
            let d = dial_offset(press.source.bounds, p);
            press.value = crate::kit::dial_value(d.x.into(), d.y.into());
            press.value.map(Action::Gain)
        } else {
            action
        };
        self.press = Some(press);
        action
    }
    fn update(&mut self, p: Point<Pixels>, scale: f32, release: bool) -> Option<Action> {
        let press = self.press.as_mut()?;
        let mut group = self.items.iter().filter(|v| v.group == press.source.group);
        let changed = group
            .clone()
            .map(|v| (&v.id, v.action))
            .ne(press.members.iter().map(|(id, a)| (id, *a)));
        let delta = p - press.start;
        let dx = f32::from(delta.x);
        let dy = f32::from(delta.y).abs();
        let vertical = dy > 5. * scale
            && dy > dx.abs()
            && !matches!(press.source.kind, Kind::Range(_) | Kind::Dial);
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
            Kind::Toggle(on) => {
                if !src.clip.contains(&p) {
                    press.hot = None;
                    return None;
                }
                press.hot = Some(src.id.clone());
                let new = if dx.abs() < 5. * scale {
                    !*on
                } else {
                    p.x >= src.bounds.center().x
                };
                press.value = Some(new as u32);
                src.action.filter(|_| release && new != *on)
            }
            Kind::Choice => {
                let hit = group.find(|v| v.clip.contains(&p) && v.bounds.contains(&p));
                press.hot = hit.map(|v| v.id.clone());
                hit.and_then(|v| v.action).filter(|_| release)
            }
        }
    }
}
#[derive(Clone, Default)]
pub struct Gestures {
    session: Rc<RefCell<Session>>,
    pub(crate) sources: crate::live::SourcePicker,
}
pub(crate) fn epoch() -> u64 {
    CANCEL.get()
}
impl Gestures {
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
        let k = key.clone();
        let keys = self.clone();
        let keyboard_action = if matches!(kind, Kind::Range(_) | Kind::Dial) {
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
                cx.stop_propagation();
            })
            .on_click(move |e, _, _| {
                if matches!(e, ClickEvent::Keyboard(_))
                    && let Some(a) = keyboard_action
                {
                    dispatch(a);
                }
            })
            .on_key_down(move |e, _, cx| {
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
                                    dispatch(a);
                                    break;
                                }
                                j += direction;
                            }
                        }
                    }
                    Kind::Toggle(on) => {
                        if on != (direction > 0)
                            && let Some(a) = a
                        {
                            dispatch(a);
                        }
                    }
                    Kind::Range(_) | Kind::Dial => return,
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
                    if !phase.capture() || drag.session.borrow().press.is_none() {
                        return;
                    }
                    let mut state = drag.session.borrow_mut();
                    if e.pressed_button != Some(MouseButton::Left) {
                        state.press = None;
                    } else if let Some(a) = state.update(e.position, layout::scale(w), false) {
                        dispatch(a);
                    }
                    w.refresh();
                });
                w.on_mouse_event(move |e: &MouseUpEvent, phase, w, _| {
                    if !phase.capture()
                        || e.button != MouseButton::Left
                        || me.session.borrow().press.is_none()
                    {
                        return;
                    }
                    let mut state = me.session.borrow_mut();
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
}
