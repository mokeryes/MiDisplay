//! Compact view of the control-center mixer. Keep the host's route bits
//! and absolute endpoint indices even when a column is absent or reordered.
use super::*;

const CELL: f32 = if cfg!(windows) { 56. } else { 50. };
const GAP: f32 = if cfg!(windows) { 9. } else { 8. };
const INSET: f32 = if cfg!(windows) { 14. } else { 12. };
const HEADER: f32 = if cfg!(windows) { 82. } else { 74. };
const ROW: f32 = if cfg!(windows) { 103. } else { 92. };

fn columns<T>(hosts: &[Option<T>; 2], local: usize) -> impl Iterator<Item = (usize, &T)> {
    [local, 1 - local]
        .into_iter()
        .filter_map(|slot| hosts[slot].as_ref().map(|host| (slot, host)))
}

impl Kit {
    fn tray_audio_kind(&self) -> Div {
        self.track().h(ui(38.)).flex_1().min_w_0().children(
            [
                ("tray-output", "sound", "输出设备"),
                ("tray-mic", "mic", "麦克风"),
            ]
            .into_iter()
            .enumerate()
            .map(|(i, (id, glyph, title))| {
                let active = self.m.mic == i;
                self.segment("tray-kind", id, Mic(i), active)
                    .gap(ui(3.))
                    .child(icon(glyph, 15.).text_color(if active { self.ink } else { self.sub }))
                    .child(bold(title, if cfg!(windows) { 14. } else { 13. }))
            }),
        )
    }

    fn tray_host(&self, slot: usize, host: &Track) -> Button {
        let id = host.id;
        let master = self.gestures.tray_master.clone();
        let label = host_label(slot, host);
        let short = if label.chars().count() <= 4 {
            label
        } else if slot == 0 {
            "Win"
        } else {
            "Mac"
        };
        let title = row()
            .gap(ui(3.))
            .max_w_full()
            .child(self.icon(host_icon(host), 15.))
            .child(bold(short.to_owned(), 13.).min_w_0().truncate());
        let header = col()
            .id(("tray-host", id))
            .flex_none()
            .w(ui(CELL))
            .h(ui(54.))
            .items_center()
            .justify_center()
            .gap(ui(3.))
            .rounded(ui(13.))
            .child(title);
        #[cfg(feature = "snapshots")]
        let header = crate::glass_check::buttons::observe(&format!("tray-host-{id}"), header);
        if self.m.mic == 1 {
            let hint = self.m.mic_hint();
            let label = if hint.is_empty() { "接收端" } else { &hint };
            return self.panel_tip(header, format!("{} · {label}", host.name));
        }
        let level = live::audio::pending_volume(id).unwrap_or_else(|| self.m.raw(slot));
        let header = header
            .when(master.get() == Some(id), |b| {
                b.bg(self.surface(Finish::Highlight))
                    .text_color(self.accent)
            })
            .child(
                row()
                    .gap(ui(2.))
                    .child(txt(format!("{level}%"), 12.5).text_color(self.sub))
                    .child(icon("chevron-down", 12.).text_color(self.ink)),
            )
            .cursor_pointer()
            .focusable()
            .tab_stop(true)
            .focus_visible(|b| b.border_2().border_color(self.jade))
            .hover(|b| b.bg(self.surface(Finish::Highlight)))
            .on_key_down(move |e, w, cx| {
                let value = match e.keystroke.key.as_str() {
                    "left" | "down" => level.saturating_sub(1),
                    "right" | "up" => level + 1,
                    _ => return,
                };
                dispatch(volume(id, true, value));
                w.refresh();
                cx.stop_propagation();
            })
            .on_click(move |_, w, _| {
                master.set((master.get() != Some(id)).then_some(id));
                w.refresh();
            });
        let hint = self.m.sync_hint();
        let tip = if hint.is_empty() {
            format!("{} · 主音量", host.name)
        } else {
            format!("{} · 主音量 · {hint}", host.name)
        };
        self.panel_tip(header, tip)
    }

    fn tray_device(&self, i: usize, t: &Track) -> Div {
        let mic = self.m.mic == 1;
        let title = self
            .mixer_button(
                &format!("tray-device-{}", t.id),
                if mic { mute(t) } else { Endpoint(i) },
            )
            .justify_start()
            .flex_1()
            .min_w_0()
            .h(ui(30.))
            .hover(|b| b.text_color(self.accent))
            .child(
                bold(t.name.clone(), if cfg!(windows) { 14.5 } else { 13.5 })
                    .truncate()
                    .min_w_0(),
            );
        let action = if !mic {
            "设为快捷音量设备"
        } else if t.muted {
            "取消静音"
        } else {
            "静音"
        };
        col()
            .min_w_0()
            .flex_1()
            .gap(ui(if cfg!(windows) { 6. } else { 3. }))
            .child(
                row()
                    .min_w_0()
                    .gap(ui(6.))
                    .child(self.mixer_mute(i, t, true))
                    .child(self.panel_tip(title, format!("{} · {action}", t.name))),
            )
            .child(self.mixer_range(t, i + 2))
    }

    pub(crate) fn tray_mixer(&self) -> Div {
        let master = &self.gestures.tray_master;
        let Some(mix) = live::audio::mixer() else {
            master.set(None);
            return self
                .card()
                .p(ui(24.))
                .items_center()
                .child(txt("暂无音频设备", 14.).text_color(self.sub));
        };
        let list = mix.list(self.m.mic);
        let open = columns(&mix.hosts, live::LOCAL)
            .find(|(_, t)| self.m.mic == 0 && master.get() == Some(t.id));
        if open.is_none() {
            master.set(None);
        }
        let header = row()
            .h(ui(HEADER))
            .flex_none()
            .gap(ui(GAP))
            .child(self.tray_audio_kind())
            .children(columns(&mix.hosts, live::LOCAL).map(|(h, t)| self.tray_host(h, t)));
        let body = col()
            .id(("tray-matrix-rows", self.m.mic))
            .flex_1()
            .min_h_0()
            .overflow_y_scroll()
            .when(list.is_empty(), |d| {
                d.child(
                    txt(
                        if self.m.mic == 1 {
                            "暂无麦克风"
                        } else {
                            "暂无输出设备"
                        },
                        14.,
                    )
                    .text_center()
                    .text_color(self.sub)
                    .py(ui(26.)),
                )
            })
            .children(list.iter().enumerate().map(|(i, t)| {
                let active = if self.m.mic == 0 {
                    self.m.endpoint == i
                } else {
                    t.bits != 0
                };
                row()
                    .relative()
                    .gap(ui(GAP))
                    .flex_none()
                    .h(ui(ROW))
                    .px(ui(INSET))
                    .child(
                        div()
                            .absolute()
                            .top_0()
                            .left(ui(INSET))
                            .right(ui(INSET))
                            .h(px(1.))
                            .bg(self.line),
                    )
                    .when(active, |r| {
                        r.child(
                            div()
                                .absolute()
                                .left_0()
                                .top(ui((ROW - 32.) / 2.))
                                .w(ui(3.))
                                .h(ui(32.))
                                .rounded_full()
                                .bg(self.jade),
                        )
                    })
                    .child(self.tray_device(i, t))
                    .children(
                        columns(&mix.hosts, live::LOCAL)
                            .map(|(h, host)| self.mixer_route(i, t, h, host, CELL, true)),
                    )
            }));
        let mut card = self
            .card()
            .relative()
            .size_full()
            .min_h_0()
            .child(header.px(ui(INSET)))
            .child(body);
        if let Some((slot, host)) = open {
            let close = master.clone();
            card = card
                .child(div().absolute().inset_0().occlude().on_mouse_down(
                    MouseButton::Left,
                    move |_, w, cx| {
                        close.set(None);
                        w.refresh();
                        cx.stop_propagation();
                    },
                ))
                .child(
                    self.card()
                        .absolute()
                        .occlude()
                        .top(ui(HEADER - 4.))
                        .right(ui(8.))
                        .w(ui(265.))
                        .p(ui(14.))
                        .gap(ui(6.))
                        .bg(self.face)
                        .border_1()
                        .border_color(self.line)
                        .shadow(self.shadow(false))
                        .child(
                            row()
                                .gap(ui(7.))
                                .child(self.icon(host_icon(host), 18.))
                                .child(bold(host.name.clone(), 14.).flex_1().min_w_0().truncate())
                                .child(txt("主音量", 13.).text_color(self.sub)),
                        )
                        .child(self.mixer_range(host, slot)),
                );
        }
        card
    }
}

#[cfg(test)]
mod tests {
    use super::columns;
    #[test]
    fn display_order_never_renumbers_windows_or_mac_routes() {
        let both = [Some(11), Some(12)];
        let ids = |hosts: &[Option<u32>; 2], local| {
            columns(hosts, local)
                .map(|(slot, id)| (slot, *id))
                .collect::<Vec<_>>()
        };
        assert_eq!(ids(&both, 0), [(0, 11), (1, 12)]);
        assert_eq!(ids(&both, 1), [(1, 12), (0, 11)]);
        for local in 0..2 {
            assert_eq!(ids(&[None, Some(12)], local), [(1, 12)]);
            assert_eq!(ids(&[Some(11), None], local), [(0, 11)]);
            assert!(ids(&[None, None], local).is_empty());
        }
    }
}
