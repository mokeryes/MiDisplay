use super::{
    kit::*,
    model::{Action::Light, *},
    *,
};
pub struct Surface {
    pub role: u32,
    pub index: usize,
    pub model: Model,
    pub offset: f32,
}
impl Render for Surface {
    fn render(&mut self, w: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let k = Kit::new(self.model);
        let root = col()
            .size_full()
            .text_color(k.ink)
            .text_size(px(14.))
            .line_height(px(20.));
        let s = self.model.current();
        match self.role {
            PANEL => k.panel().into_any_element(),
            CENTER => k.center().into_any_element(),
            HUD => root
                .p_2()
                .child(
                    row()
                        .h_full()
                        .rounded_full()
                        .bg(k.face)
                        .shadow_md()
                        .px_4()
                        .child(k.icon("sun", 18.))
                        .child(s.name)
                        .child(k.slider("hud", s.light, Light))
                        .child(format!("{}%", s.light)),
                )
                .into_any_element(),
            RULERS => {
                let h = f32::from(w.viewport_size().height);
                let y = (h / 2. + self.offset).clamp(0., h);
                let left = self.index % 2 == 1;
                let edge = |d: Div| if left { d.left_0() } else { d.right_0() };
                root.relative()
                    .overflow_hidden()
                    .child(edge(div().absolute().h_full().w(px(4.)).bg(rgb(0x2aa89a))))
                    .children((1..(h / 10.) as usize).map(|i| {
                        edge(
                            div()
                                .absolute()
                                .top(px(i as f32 * 10.))
                                .w(px(if i % 5 == 0 { 25. } else { 13. }))
                                .h(px(2.))
                                .bg(rgb(0xe3ffff)),
                        )
                    }))
                    .child(
                        div()
                            .absolute()
                            .top(px(y))
                            .w_full()
                            .h(px(1.))
                            .bg(rgb(0xbdfaf2)),
                    )
                    .child(edge(
                        div()
                            .absolute()
                            .top(px(y - 28.))
                            .mx_2()
                            .px_3()
                            .h(px(56.))
                            .bg(k.ink)
                            .rounded_xl()
                            .flex()
                            .items_center()
                            .text_color(rgb(0xaef6e8))
                            .child(format!("{:+.0} pt", self.offset)),
                    ))
                    .child(div().absolute().top(px(64.)).left(px(60.)).child(k.btn(
                        "back",
                        Action::Window(HIDE_RULERS),
                        "x",
                        "退出标尺",
                        false,
                    )))
                    .on_mouse_move(cx.listener(move |this, e: &MouseMoveEvent, _, cx| {
                        if e.pressed_button == Some(MouseButton::Left) {
                            this.offset = f32::from(e.position.y) - h / 2.;
                            cx.notify()
                        }
                    }))
                    .into_any_element()
            }
            _ => root.into_any_element(),
        }
    }
}
