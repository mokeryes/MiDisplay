//! Keep keyboard navigation on the surface that owns the next action.
use super::*;

#[derive(Clone)]
pub(crate) struct AudioFocus {
    pub(super) settings: FocusHandle,
    pub(super) close: FocusHandle,
    pub(super) diagnostics: FocusHandle,
    pub(super) mute: FocusHandle,
    pub(super) disconnect: FocusHandle,
    opener: Option<FocusHandle>,
    menu: Option<u32>,
    inspector: bool,
    overlay: bool,
}

impl AudioFocus {
    pub(crate) fn sync(
        state: &mut Option<Self>,
        m: &mut Model,
        w: &mut gpui::Window,
        cx: &mut App,
    ) {
        if m.page != 7 {
            *state = None;
            return;
        }
        let f = state.get_or_insert_with(|| {
            let item = || cx.focus_handle().tab_stop(true);
            Self {
                settings: item(),
                close: item(),
                diagnostics: item(),
                mute: item(),
                disconnect: item(),
                opener: None,
                menu: None,
                inspector: false,
                overlay: false,
            }
        });
        // A docked inspector can coexist with the row menu. Once it covers the
        // mixer, never draw a deferred menu above it, even for one frame.
        let overlay = m.audio_settings && navigation::audio_overlay(w);
        if overlay && m.audio_menu.take().is_some() {
            dispatch(AudioMenu(None));
        }
        if f.menu != m.audio_menu {
            if m.audio_menu.is_some() {
                f.opener = w.focused(cx);
                w.focus(&f.mute, cx);
            } else if (f.mute.is_focused(w) || f.disconnect.is_focused(w))
                && let Some(handle) = f.opener.take()
            {
                w.focus(&handle, cx);
            }
            f.menu = m.audio_menu;
        }
        if f.inspector != m.audio_settings || (overlay && !f.overlay) {
            f.inspector = m.audio_settings;
            w.focus(if f.inspector { &f.close } else { &f.settings }, cx);
        }
        f.overlay = overlay;
    }

    pub(crate) fn key(&self, key: &Keystroke, w: &mut gpui::Window, cx: &mut App) -> bool {
        if let Some(id) = self.menu {
            let second = match key.key.as_str() {
                "tab" => {
                    dispatch(AudioMenu(None));
                    return true;
                }
                "down" | "up" => self.mute.is_focused(w),
                "home" => false,
                "end" => true,
                _ => return false,
            };
            let enabled = second
                && live::with(|s| {
                    s.snapshot
                        .audio
                        .as_ref()
                        .is_some_and(|a| a.outputs.iter().any(|out| out.id == id && out.bits != 0))
                })
                .unwrap_or(false);
            w.focus(
                if enabled {
                    &self.disconnect
                } else {
                    &self.mute
                },
                cx,
            );
            return true;
        }
        if self.overlay && key.key == "tab" {
            if key.modifiers.shift {
                if self.close.is_focused(w) {
                    w.focus(&self.diagnostics, cx);
                } else {
                    w.focus_prev(cx);
                }
            } else if self.diagnostics.is_focused(w) {
                w.focus(&self.close, cx);
            } else {
                w.focus_next(cx);
            }
            return true;
        }
        false
    }
}
