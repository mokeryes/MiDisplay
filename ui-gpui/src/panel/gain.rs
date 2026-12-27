//! Mixer pads adjust volume relative to the press, preserving a short tap for
//! selecting an output or muting a microphone. Capture only the pressed pad.
use super::*;
use std::{cell::Cell, rc::Rc};

#[derive(IntoElement)]
pub(super) struct GainPad {
    pub button: Button,
    pub index: usize,
    pub mic: usize,
}

#[derive(Clone, Copy)]
struct Press {
    origin: i32,
    last: i32,
}

impl Press {
    fn moved(&mut self, x: i32) -> Option<Action> {
        if self.last == x
            || (self.last == self.origin && (x - self.origin).abs() < GAIN_DRAG_DEADZONE_PX)
        {
            return None;
        }
        self.last = x;
        Some(DragGain(x))
    }
}

impl RenderOnce for GainPad {
    fn render(self, window: &mut gpui::Window, cx: &mut App) -> impl IntoElement {
        let index = self.index;
        let key = SharedString::from(format!("gain-press-{}-{index}", self.mic));
        let state = window.use_keyed_state(key, cx, |_, _| Rc::new(Cell::new(None::<Press>)));
        let down = state.read(cx).clone();
        let up = down.clone();
        self.button
            .on_mouse_down(MouseButton::Left, move |e, w, _| {
                let x = (f32::from(e.position.x) / layout::scale(w)) as i32;
                down.set(Some(Press { origin: x, last: x }));
                dispatch(BeginGain(index, x));
            })
            .child(
                canvas(
                    |_, _, _| (),
                    move |bounds, _, w, _| {
                        // The pointer can leave a narrow track before it reaches 100%.
                        // Observe the window until release, even over a neighbouring pad.
                        let clip = bounds.intersect(&w.content_mask().bounds);
                        let drag = up.clone();
                        w.on_mouse_event(move |e: &MouseMoveEvent, phase, w, _| {
                            if !phase.capture() {
                                return;
                            }
                            let Some(mut press) = drag.get() else { return };
                            if e.pressed_button != Some(MouseButton::Left) {
                                drag.set(None);
                                dispatch(EndGain);
                            } else if let Some(action) =
                                press.moved((f32::from(e.position.x) / layout::scale(w)) as i32)
                            {
                                drag.set(Some(press));
                                dispatch(action);
                            }
                        });
                        w.on_mouse_event(move |e: &MouseUpEvent, phase, w, _| {
                            if !phase.capture() || e.button != MouseButton::Left {
                                return;
                            }
                            let Some(mut press) = up.take() else { return };
                            let x = (f32::from(e.position.x) / layout::scale(w)) as i32;
                            if let Some(action) = press.moved(x) {
                                dispatch(action);
                            }
                            dispatch(if clip.contains(&e.position) {
                                ReleaseGain(index, x)
                            } else {
                                EndGain
                            });
                        });
                    },
                )
                .absolute()
                .inset_0()
                .size_full(),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::Press;
    use crate::model::Action::DragGain;

    #[test]
    fn tap_jitter_does_not_change_levels_and_a_drag_can_return_to_its_origin() {
        let mut p = Press {
            origin: 40,
            last: 40,
        };
        assert_eq!(p.moved(43), None);
        assert_eq!(p.moved(45), Some(DragGain(45)));
        assert_eq!(p.moved(45), None);
        assert_eq!(p.moved(41), Some(DragGain(41)));
        assert_eq!(p.moved(40), Some(DragGain(40)));
    }
}
