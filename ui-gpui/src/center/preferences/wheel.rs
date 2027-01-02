use super::*;
use std::time::{Duration, Instant};

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub(super) struct WheelPreferences {
    reverse: bool,
    trackpad_reverse: bool,
    // Only the Mac host processes its own input. Windows advertises the two
    // incoming KVM controls without a local smoothing or system preference.
    smooth: Option<bool>,
    natural: Option<bool>,
}

impl WheelPreferences {
    fn content_up(self, pad: bool) -> bool {
        // Compare the same physical action before and after each toggle:
        // wheel towards the user, or a two-finger swipe towards the display.
        let natural = self.natural.unwrap_or(false);
        if pad {
            natural ^ self.trackpad_reverse
        } else {
            !natural ^ self.reverse
        }
    }
}

const PERIOD: f32 = 46.;

#[derive(Default, Clone, Copy)]
pub(crate) struct ScrollPreview {
    pad: bool,
    sample: Option<(Instant, f32, bool)>,
}

impl ScrollPreview {
    #[cfg(feature = "snapshots")]
    pub(crate) fn selection(self) -> (bool, Option<bool>) {
        (self.pad, self.sample.map(|(_, _, up)| up))
    }

    fn input(mut self, dy: f32, now: Instant) -> Self {
        let offset = self.recent(now).map_or(0., |(offset, _)| offset);
        // The OS event has already passed through the input pipeline. Do not
        // apply the preference a second time when trying the controls here.
        self.sample = Some((now, (offset + dy).rem_euclid(PERIOD), dy < 0.));
        self
    }

    fn recent(self, now: Instant) -> Option<(f32, bool)> {
        let (at, offset, up) = self.sample?;
        (now.saturating_duration_since(at) < Duration::from_millis(1600)).then_some((offset, up))
    }
}

impl Kit {
    fn scroll_row(
        &self,
        pad: bool,
        title: &str,
        subtitle: &str,
        op: &'static str,
        on: bool,
    ) -> Button {
        let preview = self.gestures.scroll_preview.clone();
        self.pref_row(title, subtitle, op, on)
            .id(SharedString::from(format!("{op}.demo")))
            .on_hover(move |over, w, _| {
                if *over && (preview.get().pad != pad || preview.get().sample.is_some()) {
                    preview.set(ScrollPreview { pad, sample: None });
                    w.refresh();
                }
            })
    }

    pub(super) fn wheel_settings(&self, wheel: WheelPreferences, access: bool) -> Div {
        let local = wheel.natural.is_some();
        let controls = col()
            .flex_1()
            .min_w_0()
            .child(self.scroll_row(
                false,
                "滚轮反向",
                if wheel.content_up(false) {
                    "滚轮向下拨，内容上移"
                } else {
                    "滚轮向下拨，内容下移"
                },
                "pref.wheelReverse",
                wheel.reverse,
            ))
            .child(self.scroll_row(
                true,
                "触控板反向",
                if wheel.content_up(true) {
                    "双指向上滑，内容上移"
                } else {
                    "双指向上滑，内容下移"
                },
                "pref.trackpadReverse",
                wheel.trackpad_reverse,
            ))
            .when_some(wheel.smooth, |d, on| {
                d.child(self.scroll_row(
                    false,
                    "平滑滚动",
                    "仅对鼠标滚轮生效",
                    "pref.wheelSmooth",
                    on,
                ))
            });
        self.sheet()
            .child(
                row()
                    .justify_between()
                    .h(ui(29.))
                    .child(bold("鼠标与触控板", 17.))
                    .child(
                        txt(
                            if local {
                                "本机及跨屏输入 · 预览以本机为准"
                            } else {
                                "仅影响跨屏到本机的滚动"
                            },
                            12.,
                        )
                        .text_color(self.sub),
                    ),
            )
            .child(
                row()
                    .gap(ui(24.))
                    .child(controls)
                    .child(self.scroll_demo(wheel)),
            )
            .when(local && !access, |g| {
                g.child(
                    self.detail_row(66., true)
                        .child(self.detail_line("设备控制和数据访问", "授权后滚动设置生效"))
                        .child(self.btn(
                            "pref.access",
                            pref("pref.access", 0),
                            "right",
                            "系统设置",
                            false,
                        )),
                )
            })
    }

    fn scroll_demo(&self, wheel: WheelPreferences) -> Button {
        let preview = self.gestures.scroll_preview.clone();
        let state = preview.get();
        let ink = self.ink;
        let face = self.face;
        let frame = move |body: Div, phase: f32| {
            let pad = state.pad;
            let t = ((phase - 0.12) / 0.60).clamp(0., 1.);
            let swipe = t * t * (3. - 2. * t);
            let progress = if pad || wheel.smooth == Some(true) {
                swipe
            } else {
                (t * 4.).round() / 4.
            };
            let live = state.recent(Instant::now());
            let up = wheel.content_up(pad);
            let distance = progress * PERIOD;
            let (offset, up) = live.unwrap_or((if up { -distance } else { distance }, up));
            let action = if live.is_some() {
                "实际滚动"
            } else if pad {
                "双指上滑"
            } else {
                "滚轮下拨"
            };
            body.child(
                row()
                    .gap(ui(14.))
                    .justify_center()
                    .when(live.is_none(), |r| r.child(device(pad, swipe, ink)))
                    .child(document(offset, ink, face))
                    .child(icon(if up { "up" } else { "down" }, 19.).text_color(ink)),
            )
            .child(
                txt(
                    format!("{action}  ·  内容{}", if up { "上移" } else { "下移" }),
                    12.,
                )
                .font_weight(FontWeight::MEDIUM),
            )
        };
        let body = col().items_center().gap(ui(8.));
        let animated = if self.still() {
            frame(body, 0.42).into_any_element()
        } else {
            body.with_animation(
                "wheel-demo",
                Animation::new(Duration::from_millis(2100))
                    .repeat()
                    .with_max_fps(24.),
                frame,
            )
            .into_any_element()
        };
        col()
            .id("wheel-preview")
            .flex_none()
            .w(ui(252.))
            .py(ui(10.))
            .bg(self.pad)
            .rounded(ui(16.))
            .gap(ui(3.))
            .items_center()
            .child(animated)
            .child(txt("在此滚动以查看实际方向", 11.).text_color(self.sub))
            .on_scroll(move |event, w, cx| {
                let dy = f32::from(event.delta.pixel_delta(px(14.)).y);
                if dy.is_finite() && dy != 0. {
                    preview.set(preview.get().input(dy, Instant::now()));
                    cx.stop_propagation();
                    w.refresh();
                }
            })
    }
}

fn device(pad: bool, swipe: f32, ink: Rgba) -> Div {
    let outline = div().relative().border_1().border_color(ink.opacity(0.65));
    let shape = if pad {
        outline
            .w(ui(64.))
            .h(ui(49.))
            .rounded(ui(8.))
            .children([19., 34.].into_iter().map(|x| {
                div()
                    .absolute()
                    .left(ui(x))
                    .top(ui(29. - 22. * swipe))
                    .w(ui(9.))
                    .h(ui(13.))
                    .rounded_full()
                    .bg(ink)
            }))
    } else {
        outline.w(ui(40.)).h(ui(62.)).rounded(ui(20.)).child(
            div()
                .absolute()
                .top(ui(8.))
                .left(ui(15.))
                .w(ui(8.))
                .h(ui(21.))
                .rounded_full()
                .bg(ink.opacity(0.14))
                .child(
                    div()
                        .absolute()
                        .top(ui(1. + 11. * swipe))
                        .w(ui(8.))
                        .h(ui(8.))
                        .rounded_full()
                        .bg(ink),
                ),
        )
    };
    row().w(ui(64.)).justify_center().child(shape)
}

// A repeating paragraph keeps the document moving in one direction at the
// loop boundary. Real deltas can scroll indefinitely without a hard stop.
fn document(offset: f32, ink: Rgba, face: Rgba) -> Div {
    div()
        .relative()
        .overflow_hidden()
        .w(ui(86.))
        .h(ui(74.))
        .bg(face)
        .rounded(ui(9.))
        .border_1()
        .border_color(ink.opacity(0.14))
        .children((-1..=1).map(|index| {
            col()
                .absolute()
                .left(ui(11.))
                .top(ui((offset + 8.).rem_euclid(PERIOD) + PERIOD * index as f32))
                .gap(ui(5.))
                .children(
                    [40., 62., 57., 49.]
                        .into_iter()
                        .enumerate()
                        .map(|(i, width)| {
                            div()
                                .w(ui(width))
                                .h(ui(if i == 0 { 6. } else { 3. }))
                                .rounded_full()
                                .bg(ink.opacity(if i == 0 { 0.78 } else { 0.25 }))
                        }),
                )
        }))
}

#[cfg(test)]
mod tests {
    use super::{Duration, Instant, PERIOD, ScrollPreview, WheelPreferences};
    #[test]
    fn independent_directions_use_the_host_baseline() {
        for natural in [false, true] {
            for reverse in [false, true] {
                for pad in [false, true] {
                    let wheel: WheelPreferences = serde_json::from_value(serde_json::json!({
                        "natural": natural, "reverse": reverse, "trackpadReverse": pad, "smooth":true
                    })).unwrap();
                    assert_eq!(wheel.content_up(false), natural == reverse);
                    assert_eq!(wheel.content_up(true), natural != pad);
                }
            }
        }
        let win: WheelPreferences =
            serde_json::from_str(r#"{"reverse":false,"trackpadReverse":true}"#).unwrap();
        assert!(win.smooth.is_none() && win.natural.is_none());
        assert!(win.content_up(true) && win.content_up(false));
    }

    #[test]
    fn live_preview_uses_delivered_pixels_then_resumes_demo() {
        let now = Instant::now();
        let state = ScrollPreview::default().input(-10., now);
        assert_eq!(state.recent(now), Some((PERIOD - 10., true)));
        let state = state.input(14., now);
        assert_eq!(state.recent(now), Some((4., false)));
        assert_eq!(state.recent(now + Duration::from_secs(2)), None);
    }
}
