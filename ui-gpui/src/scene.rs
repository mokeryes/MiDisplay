use super::{kit::*, model::*, *};
static TRACE: std::sync::LazyLock<bool> =
    std::sync::LazyLock::new(|| std::env::var_os("MIDISPLAY_PROFILE").is_some());
pub struct Surface {
    pub role: u32,
    pub index: usize,
    pub model: Model,
    pub motion: motion::Motion,
}
impl Render for Surface {
    fn render(&mut self, w: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        if *TRACE {
            eprintln!("profile render role={}", self.role);
        }
        w.set_rem_size(px(16. * layout::fit(self.role, w.viewport_size())));
        let mut k = Kit::new(self.model);
        *k.motion.get_mut() = std::mem::take(&mut self.motion);
        let root = col()
            .font_family("Noto Sans SC")
            .size_full()
            .text_color(k.ink)
            .text_size(px(14.))
            .line_height(px(20.));

        let view = match self.role {
            PANEL => k
                .panel()
                .children(live::confirm(&k))
                .font_family("Noto Sans SC")
                .into_any_element(),
            CENTER => k
                .center(w)
                .children(live::options(&k))
                .children(live::confirm(&k))
                .font_family("Noto Sans SC")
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
                .font_family("Noto Sans SC")
                .into_any_element(),
            _ => root.into_any_element(),
        };
        self.motion = k.motion.into_inner();
        if self.motion.finish() {
            w.request_animation_frame();
        }
        view
    }
}
