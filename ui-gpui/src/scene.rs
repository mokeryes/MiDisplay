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
}
impl Render for Surface {
    fn render(&mut self, w: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        if *TRACE {
            eprintln!("profile render role={}", self.role);
        }
        w.set_rem_size(px(16. * layout::fit(self.role, w.viewport_size())));
        let mut k = Kit::new(self.model);
        if self.role == PANEL {
            k.use_panel_palette();
        }
        k.gallery = self.gallery.begin(&k, w.scale_factor());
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
                .children(live::confirm(&k).or_else(|| k.preview_confirm()))
                .font_family(UI_FONT)
                .into_any_element(),
            CENTER => k
                .center(w)
                .children(k.source_overlay(w))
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
            .when(self.role == CENTER, |d| {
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
