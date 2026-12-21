use super::*;
const INK: u32 = 0x222931;
const SOFT: u32 = 0xe9edf2;
const DIM: u32 = 0x596574;
pub struct Surface {
    pub role: u32,
    pub index: usize,
    pub light: u32,
    pub offset: f32,
}
fn relief(inset: bool) -> Vec<BoxShadow> {
    [(3., 0x8896a85c), (-3., 0xffffffdf)]
        .map(|(v, c)| BoxShadow {
            offset: point(px(v), px(v)),
            color: rgba(c).into(),
            blur_radius: px(7.),
            spread_radius: px(0.),
            inset,
        })
        .to_vec()
}
fn button(label: &'static str, cmd: u32) -> impl IntoElement {
    div()
        .id(label)
        .flex()
        .items_center()
        .justify_center()
        .h(px(38.))
        .px_4()
        .rounded_full()
        .bg(rgb(SOFT))
        .shadow(relief(false))
        .cursor_pointer()
        .active(|s| s.shadow(relief(true)))
        .child(label)
        .on_click(move |_, _, _| {
            md_request(cmd, 0);
        })
}
fn bar(v: u32) -> Div {
    div()
        .h(px(8.))
        .flex_1()
        .rounded_full()
        .bg(rgb(0xdce1ea))
        .shadow(relief(true))
        .child(
            div()
                .h_full()
                .w(relative(v as f32 / 100.))
                .bg(rgb(INK))
                .rounded_full(),
        )
}
fn monitor(name: &str, port: &str, wide: bool) -> Div {
    let width = if wide { 158. } else { 92. };
    div()
        .flex()
        .flex_col()
        .items_center()
        .gap_1()
        .child(
            div()
                .w(px(width))
                .h(px(width * 0.56))
                .rounded_md()
                .bg(rgb(INK))
                .p(px(3.))
                .child(div().size_full().rounded_sm().bg(linear_gradient(
                    146.,
                    linear_color_stop(rgb(0xc6cdd6), 0.),
                    linear_color_stop(rgb(0x434b5a), 1.),
                ))),
        )
        .child(
            div()
                .w(px(width * 0.32))
                .h(px(3.))
                .rounded_full()
                .bg(rgb(DIM)),
        )
        .child(name.to_owned())
        .child(div().text_xs().text_color(rgb(DIM)).child(port.to_owned()))
}
fn logo(mac: bool) -> impl IntoElement {
    let data: &[u8] = if mac {
        include_bytes!("../assets/mac-silhouette.svg")
    } else {
        include_bytes!("../assets/windows-silhouette.svg")
    };
    svg().data(data).w(px(36.)).h(px(27.)).text_color(rgb(INK))
}
fn row() -> Div {
    div().flex().items_center().gap_3().w_full()
}
impl Render for Surface {
    fn render(&mut self, w: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let root = div()
            .size_full()
            .flex()
            .flex_col()
            .text_color(rgb(INK))
            .text_sm();
        match self.role {
            HUD => root.p_2().child(
                row()
                    .h_full()
                    .p_4()
                    .rounded_full()
                    .bg(rgba(0xf4f7fbee))
                    .shadow_md()
                    .child("4K 主屏")
                    .child(bar(self.light))
                    .child(format!("{}%", self.light)),
            ),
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
                            .bg(rgb(INK))
                            .rounded_xl()
                            .flex()
                            .items_center()
                            .text_color(rgb(0xaef6e8))
                            .child(format!("{:+.0} pt", self.offset)),
                    ))
                    .child(
                        div()
                            .absolute()
                            .top(px(64.))
                            .left(px(60.))
                            .child(button("退出标尺", HIDE_RULERS)),
                    )
                    .on_mouse_move(cx.listener(move |this, e: &MouseMoveEvent, _, cx| {
                        if e.pressed_button == Some(MouseButton::Left) {
                            this.offset = f32::from(e.position.y) - h / 2.;
                            cx.notify()
                        }
                    }))
            }
            _ => {
                let center = self.role == CENTER;
                let mut body = root
                    .bg(rgb(SOFT))
                    .justify_between()
                    .px_6()
                    .py_6()
                    .when(!center, |d| d.rounded(px(28.)))
                    .child(
                        row()
                            .justify_between()
                            .child(div().text_lg().child(if center {
                                "MiDisplay    /    桌面概览"
                            } else {
                                "MiDisplay"
                            }))
                            .child(
                                div()
                                    .text_xs()
                                    .text_color(rgb(DIM))
                                    .child("G1   ·   模拟设备"),
                            ),
                    )
                    .child(
                        row()
                            .justify_around()
                            .rounded_full()
                            .py_2()
                            .shadow(relief(true))
                            .child(logo(false))
                            .child(logo(true)),
                    )
                    .child(
                        row()
                            .justify_around()
                            .child(monitor("4K 主屏", "HDMI 2", center))
                            .child(monitor("4K 副屏", "DP", center))
                            .child(monitor("2K 屏幕", "HDMI 1", center)),
                    )
                    .child(
                        row()
                            .child("亮度")
                            .child(bar(self.light))
                            .child(format!("{}%", self.light)),
                    )
                    .child(
                        row()
                            .justify_between()
                            .child(button("亮度浮层", HUD))
                            .child(button("双屏标尺", RULERS)),
                    );
                body = body.child(
                    row()
                        .justify_between()
                        .child(button(
                            if center {
                                "快捷面板"
                            } else {
                                "控制中心"
                            },
                            if center { PANEL } else { CENTER },
                        ))
                        .child(button("退出预览", QUIT)),
                );
                body
            }
        }
    }
}
