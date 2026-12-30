use super::{kit::*, model::*, *};
#[cfg(all(target_os = "macos", not(feature = "snapshots")))]
pub const UI_FONT: &str = ".AppleSystemUIFont";
#[cfg(not(all(target_os = "macos", not(feature = "snapshots"))))]
pub const UI_FONT: &str = "Noto Sans SC";
static TRACE: std::sync::LazyLock<bool> =
    std::sync::LazyLock::new(|| std::env::var_os("MIDISPLAY_PROFILE").is_some());
pub struct Surface {
    pub role: u32,
    pub index: usize,
    pub model: Model,
    pub gestures: crate::gesture::Gestures,
    pub gallery: crate::gallery::Host,
    pub motion: motion::Motion,
    pub(crate) resize: Resize,
}
// A real drag produces a burst of sizes. Keep a one-off maximize, restore or
// monitor switch on the normal path. This runs per center, in logical pixels,
// so window moves and regular repaints never start or extend a resize.
#[derive(Default)]
pub(crate) struct Resize {
    size: Option<Size<Pixels>>,
    changed: Option<Instant>,
    pub(crate) active: bool,
}

impl Resize {
    const QUIET: std::time::Duration = std::time::Duration::from_millis(90);
    // True only when the caller should start a single settling task.
    fn observe(&mut self, size: Size<Pixels>, now: Instant) -> bool {
        if self
            .size
            .replace(size)
            .is_none_or(|previous| size == previous)
        {
            return false;
        }
        let previous = self.changed.replace(now);
        if self.active || previous.is_none_or(|t| now.duration_since(t) > Self::QUIET) {
            return false;
        }
        self.active = true;
        true
    }

    fn settle(&mut self, now: Instant) -> Option<std::time::Duration> {
        let remaining = Self::QUIET.saturating_sub(now.duration_since(self.changed?));
        if remaining.is_zero() {
            self.active = false;
            self.changed = None;
            None
        } else {
            Some(remaining)
        }
    }
}

impl Surface {
    fn resizing(&mut self, size: Size<Pixels>, cx: &mut Context<Self>) -> bool {
        if self.resize.observe(size, Instant::now()) {
            // One weak timer per burst. No per-event tasks, polling while idle,
            // or missed final frame if the pointer leaves the window.
            cx.spawn(async |view, cx| {
                let mut wait = Resize::QUIET;
                loop {
                    cx.background_executor().timer(wait).await;
                    let next = view.update(cx, |surface, cx| {
                        let next = surface.resize.settle(Instant::now());
                        if next.is_none() {
                            cx.notify();
                        }
                        next
                    });
                    let Ok(Some(next)) = next else { break };
                    wait = next;
                }
            })
            .detach();
        }
        self.resize.active
    }
}
impl Render for Surface {
    fn render(&mut self, w: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        if *TRACE {
            eprintln!("profile render role={}", self.role);
        }
        let mut k = Kit::new(self.model);
        // On Windows these two popup windows are clipped to the card by
        // the host. Switch native blur only on a material change. AppKit
        // instead supplies a rounded NSVisualEffectView below each card.
        #[cfg(windows)]
        if matches!(self.role, HUD | NOTICE) {
            let blur = w.use_keyed_state("overlay-blur", cx, |_, _| std::cell::Cell::new(false));
            let liquid = k.liquid();
            if blur.read(cx).replace(liquid) != liquid {
                w.set_background_appearance(if liquid {
                    WindowBackgroundAppearance::Blurred
                } else {
                    WindowBackgroundAppearance::Transparent
                });
            }
        }
        if self.role == PANEL {
            w.set_rem_size(px(16. * layout::panel_scale(w.viewport_size().width)));
            k.use_panel_palette();
        }
        // While sizing, let GPUI draw the same interactive controls with its
        // shared optics, without waiting for UiUi to repack every new rail
        // length. Keep the native atlas alive for the settled frame.
        if self.role == CENTER && self.resizing(w.viewport_size(), cx) {
            k.resizing = true;
        } else {
            k.gallery = self.gallery.begin(&k, w.scale_factor());
        }
        if self.role == CENTER {
            center::AudioFocus::sync(&mut self.gestures.audio, &mut k.m, w, cx);
        }
        self.gestures.begin();
        k.gestures = self.gestures.clone();
        *k.motion.get_mut() = std::mem::take(&mut self.motion);
        let root = col()
            .font_family(UI_FONT)
            .size_full()
            .text_color(k.ink)
            .text_size(px(14.))
            .line_height(px(20.));

        let view = match self.role {
            PANEL => k
                .panel()
                .children(k.source_overlay(w, true))
                .children(live::confirm(&k).or_else(|| k.preview_confirm()))
                .font_family(UI_FONT)
                .into_any_element(),
            CENTER => k
                .center(w)
                .children(k.source_overlay(w, false))
                .children(live::options(&k))
                .children(live::confirm(&k))
                .children(live::topology::menu_overlay(&k, w))
                .font_family(UI_FONT)
                .into_any_element(),
            HUD => root
                .items_center()
                .justify_center()
                .child(k.indicator(true))
                .into_any_element(),
            NOTICE => root
                .items_center()
                .justify_center()
                .child(k.notice_box(true).on_click(|_, _, _| {
                    md_request(17, 0);
                    md_request(2, 0);
                }))
                .into_any_element(),
            RULERS => k
                .ruler(self.index, w.viewport_size())
                .font_family(UI_FONT)
                .into_any_element(),
            _ => root.into_any_element(),
        };
        self.motion = k.motion.into_inner();
        if self.motion.finish() {
            w.request_animation_frame();
        }
        let sources = self.gestures.sources.clone();
        div()
            .when(matches!(self.role, CENTER | PANEL), |d| {
                d.capture_key_down(move |e, w, cx| {
                    if sources.key(e) {
                        w.prevent_default();
                        cx.stop_propagation();
                        w.refresh();
                    }
                })
            })
            .relative()
            .size_full()
            .child(view)
            .child(self.gestures.observer())
    }
}

#[cfg(test)]
mod tests {
    use super::Resize;
    use gpui::{px, size};
    use std::time::Instant;
    #[test]
    fn resize_coalesces_changes_and_ignores_repaints() {
        let mut session = Resize::default();
        let now = Instant::now();
        let at = |ms| now + std::time::Duration::from_millis(ms);
        let size_at = |w| size(px(w), px(776.));
        assert!(!session.observe(size_at(1110.), now));
        assert!(!session.observe(size_at(1024.), at(5)));
        assert!(!session.observe(size_at(1216.), at(500)));
        assert!(!session.observe(size_at(1216.), at(501)));
        assert!(session.observe(size_at(1215.), at(513)));
        assert!(!session.observe(size_at(1202.), at(550)));
        assert!(session.active);
        assert!(!session.observe(size_at(1202.), at(600)));
        assert_eq!(
            session.settle(at(603)),
            Some(std::time::Duration::from_millis(37))
        );
        assert_eq!(session.settle(at(640)), None);
        assert!(!session.active);
        assert!(!session.observe(size_at(1202.), at(641)));
        assert!(!session.observe(size_at(1202.), at(1500)));
        assert!(!session.observe(size_at(1110.), at(1501)));
        assert!(session.observe(size(px(1110.), px(775.)), at(1510)));
    }
}
