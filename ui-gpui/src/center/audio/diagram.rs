//! The selected output receives independent routes from the online host slots.
//! The same endpoint indices and wire slots drive the matrix, tray and diagram.
use super::*;

const HOST_H: f32 = 102.;
const GAP: f32 = 20.;
const OUTPUT_H: f32 = 172.;

// Lay out the columns in design units. Use a few discrete wire widths so that
// resizing the window doesn't allocate an SVG atlas entry for every pixel.
fn wire_width(width: f32) -> f32 {
    if width >= 1160. {
        236.
    } else if width >= 885. {
        192.
    } else {
        148.
    }
}

fn wire(w: f32, height: f32, y: f32, on: bool, color: Rgba) -> Svg {
    let middle = height * 0.5;
    let join = w - 23.;
    let path = if !on {
        // A disconnected host has no arrow reaching the playback device.
        format!(r#"<path d="M0 {y}H{}" stroke-dasharray="4 4"/>"#, w - 50.)
    } else {
        let tip = w - 5.;
        let neck = join - 23.;
        format!(
            r#"<path d="M0 {y}H{} Q{neck} {y} {neck} {} T{join} {middle} H{tip}"/><path d="M{tip} {middle}l-6 -6m6 6l-6 6" stroke-width="2"/>"#,
            join - 46.,
            (middle + y) / 2.
        )
    };
    let data = format!(
        r#"<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{height}" stroke="white" fill="none" stroke-width="1.45" stroke-linejoin="round" stroke-linecap="round">{path}</svg>"#
    );
    svg()
        .data(data.as_bytes())
        .absolute()
        .top_0()
        .left_0()
        .w(ui(w))
        .h(ui(height))
        .text_color(color)
}

impl Kit {
    /// A compact, paged picker keeps the selected output visible in the diagram
    /// while browsing another page. Only selecting an item changes audio focus.
    fn routing_picker(&self, outputs: &[Track], width: f32) -> Div {
        let first = self.m.first.min(self.m.max_audio_first(outputs.len()));
        let picker = self.track().h(ui(42.)).flex_1().min_w_0().children(
            outputs
                .iter()
                .enumerate()
                .skip(first)
                .take(self.m.audio_page_size())
                .map(|(i, t)| {
                    let active = self.m.endpoint == i;
                    let button = self
                        .segment(
                            "route-devices",
                            &format!("route-device-{}", t.id),
                            Endpoint(i),
                            active,
                        )
                        .min_w_0()
                        .px(ui(8.))
                        .gap(ui(5.))
                        .child(icon(&t.icon, 17.).text_color(if active {
                            self.ink
                        } else {
                            self.sub
                        }))
                        .child(
                            txt(t.name.clone(), 12.5)
                                .min_w_0()
                                .truncate()
                                .font_weight(FontWeight::MEDIUM),
                        )
                        .when(t.muted, |d| {
                            d.child(icon("silent", 14.).text_color(self.sub))
                        })
                        .when(t.bits != 0 && !t.muted, |d| {
                            d.child(div().flex_none().size(ui(6.)).rounded_full().bg(self.jade))
                        });
                    self.panel_tip(button, format!("{} · 设为快捷音量设备", t.name))
                }),
        );
        row()
            .flex_none()
            .min_w_0()
            .when(width < 630., |r| r.flex_col().items_stretch())
            .child(picker.when(width < 630., |p| p.flex_none()))
            .children(self.mixer_pager(outputs.len()))
    }

    fn routing_tile(&self, height: f32) -> Div {
        col()
            .flex_none()
            .justify_center()
            .h(ui(height))
            .rounded(ui(15.))
            .border_1()
            .border_color(self.line)
            .bg(motion::mix(
                self.face,
                self.pad,
                if self.m.dark { 0.28 } else { 0.21 },
            ))
    }

    fn routing_level(&self, t: &Track, slot: usize) -> Div {
        let symbol = if t.muted { "silent" } else { "sound" };
        row()
            .gap(ui(6.))
            .min_w_0()
            .child(
                self.icon(symbol, 16.)
                    .text_color(if t.muted { self.sub } else { self.ink }),
            )
            .child(self.mixer_range(t, slot).flex_1())
    }

    fn routing_host(&self, slot: usize, host: &Track, compact: bool) -> Div {
        let title = row()
            .id(("mixer-host", slot))
            .min_w_0()
            .gap(ui(12.))
            .child(self.icon(host_icon(host), 27.))
            .child(
                col()
                    .min_w_0()
                    .flex_1()
                    .child(bold(host_label(slot, host).to_owned(), 15.).truncate())
                    .when(slot == live::LOCAL, |d| {
                        d.child(txt("本机", 12.).text_color(self.sub))
                    }),
            );
        self.routing_tile(HOST_H)
            .px(ui(if compact { 12. } else { 20. }))
            .gap(ui(6.))
            .child(self.panel_tip(title, format!("{} · {}", host.name, host.hint)))
            .child(self.routing_level(host, slot))
    }

    fn routing_device(&self, i: usize, out: &Track, compact: bool) -> Div {
        let glyph = self
            .mixer_button(&format!("audio-mute-{i}"), mute(out))
            .size(ui(if compact { 63. } else { 89. }))
            .rounded(ui(15.))
            .flex_none()
            .hover(|d| d.bg(self.pad))
            .active(|d| d.opacity(0.7))
            .child(
                icon(&out.icon, if compact { 50. } else { 78. }).text_color(if out.muted {
                    self.sub
                } else {
                    self.ink
                }),
            );
        let action = if out.muted { "取消静音" } else { "静音" };
        let title = self
            .mixer_button(&format!("audio-track-{}", out.id), Endpoint(i))
            .min_w_0()
            .flex_1()
            .justify_start()
            .h(ui(30.))
            .hover(|b| b.text_color(self.accent))
            .child(bold(out.name.clone(), 15.5).min_w_0().truncate());
        // A local device can still be in use in bypass mode with no route bits.
        let hint = &out.hint;
        let content = col()
            .flex_1()
            .min_w_0()
            .child(
                row()
                    .min_w_0()
                    .gap(ui(4.))
                    .child(self.panel_tip(title, format!("{}  {hint}", out.name)))
                    .child(self.mixer_more(i, out)),
            )
            .when(!hint.is_empty(), |d| {
                d.child(txt(hint.clone(), 12.).truncate().text_color(self.sub))
            })
            .child(self.routing_level(out, i + 2).mt(ui(14.)));
        self.routing_tile(OUTPUT_H)
            .flex_row()
            .items_center()
            .px(ui(if compact { 12. } else { 18. }))
            .gap(ui(if compact { 10. } else { 23. }))
            .child(self.panel_tip(glyph, format!("{action} · {}", out.name)))
            .child(content)
    }

    fn routing_button(&self, i: usize, out: &Track, slot: usize, host: &Track) -> Button {
        let id = format!("audio-route-{}-{}", out.id, host.id);
        let connected = self.m.routes[0][i] & (1 << slot) != 0;
        let muted = self.m.cut(i + 2) || self.m.raw(i + 2) == 0 || host.muted;
        let (label, sym) = match (connected, muted) {
            (true, false) => ("已连接", "check"),
            (true, true) => ("已静音", "silent"),
            (false, _) => ("连接", "plus"),
        };
        let live = connected && !muted;
        let t = self.selection(&id, live);
        let ink = motion::mix(self.ink, self.accent, t);
        let wash = motion::mix(self.face, self.jade, if self.m.dark { 0.17 } else { 0.10 });
        let base = motion::mix(self.pad, wash, t);
        let badge = row()
            .size(ui(14.))
            .rounded_full()
            .justify_center()
            .when(live, |b| b.bg(self.accent))
            .child(icon(sym, if live { 11. } else { 14. }).text_color(if live {
                self.face
            } else {
                ink
            }));
        let button = self
            .mixer_button(&id, Route(i, slot))
            .w(ui(82.))
            .h(ui(26.))
            .flex_none()
            .rounded(ui(10.))
            .gap(ui(5.))
            .text_color(ink)
            .bg(base)
            .when(self.comfort.contrast, |d| {
                d.border_1().border_color(self.line)
            })
            .hover(|d| d.bg(motion::mix(base, self.accent, 0.12)))
            .active(|d| d.opacity(0.7))
            .child(badge)
            .child(txt(label, 12.).font_weight(FontWeight::MEDIUM));
        self.panel_tip(
            button,
            format!(
                "{}  {} → {}",
                if connected { "断开" } else { "连接" },
                host.name,
                out.name
            ),
        )
    }

    pub(super) fn routing_diagram(&self, a: &Mixer, width: f32) -> Div {
        let i = self.m.endpoint.min(a.outputs.len() - 1);
        let out = &a.outputs[i];
        let hosts = a
            .hosts
            .iter()
            .enumerate()
            .filter_map(|(slot, host)| host.as_ref().map(|t| (slot, t)));
        let dual = a.hosts.iter().all(Option::is_some);
        let height = if dual { HOST_H * 2. + GAP } else { OUTPUT_H };
        let compact = width < 870.;
        let card = self
            .card()
            .px(ui(if compact { 16. } else { 24. }))
            .py(ui(if compact { 18. } else { 26. }))
            .gap(ui(18.))
            .when(a.outputs.len() > 1, |d| {
                d.child(self.routing_picker(&a.outputs, width))
            });
        if a.hosts.iter().all(Option::is_none) {
            return card
                .child(txt("暂无在线主机", 13.).text_color(self.sub))
                .child(self.routing_device(i, out, compact));
        }
        // Extremely small desktops may constrain the native minimum window width.
        if width < 620. {
            return card
                .children(hosts.map(|(slot, h)| {
                    row()
                        .child(self.routing_host(slot, h, true).flex_1().min_w_0())
                        .child(self.routing_button(i, out, slot, h))
                }))
                .child(self.routing_device(i, out, true));
        }
        let w = wire_width(width);
        let mut left = col()
            .justify_center()
            .gap(ui(GAP))
            .w(relative(0.35))
            .flex_none();
        let mut links = div().relative().w(ui(w)).h(ui(height)).flex_none();
        for (slot, h) in hosts {
            left = left.child(self.routing_host(slot, h, compact));
            // A lone host in slot 1 sits in the middle, still addressing bit 1.
            let y = if dual {
                HOST_H / 2. + slot as f32 * (HOST_H + GAP)
            } else {
                height / 2.
            };
            let connected = self.m.routes[0][i] & (1 << slot) != 0;
            let color = if connected {
                self.jade
            } else {
                self.sub.opacity(0.48)
            };
            links = links
                .child(wire(w, height, y, connected, color))
                .child(
                    div()
                        .absolute()
                        .left(ui(-4.5))
                        .top(ui(y - 4.5))
                        .size(ui(9.))
                        .rounded_full()
                        .border_2()
                        .border_color(color)
                        .bg(self.face),
                )
                .child(
                    self.routing_button(i, out, slot, h)
                        .absolute()
                        .left(ui((w * 0.40 - 41.).max(6.)))
                        .top(ui(y - 32.)),
                );
        }
        card.child(
            row()
                .gap_0()
                .flex_none()
                .child(left)
                .child(links)
                .child(self.routing_device(i, out, compact).flex_1().min_w_0()),
        )
    }
}
