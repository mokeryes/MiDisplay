use super::audio::{host_icon, host_label};
use super::*;
use live::audio::{AudioSyncTelemetry, Mixer, Track};

// The slots are wire identities. In particular, a Mac on its own is in slot 1.
fn routed_hosts(hosts: &[Option<Track>; 2], bits: u32) -> impl Iterator<Item = (usize, &Track)> {
    hosts.iter().enumerate().filter_map(move |(i, host)| {
        host.as_ref()
            .filter(|_| bits & (1 << i) != 0)
            .map(|h| (i, h))
    })
}

// The dial can focus a different microphone while the routed one keeps streaming.
fn distributed_mic<'a>(inputs: &'a [Track], hosts: &[Option<Track>; 2]) -> Option<&'a Track> {
    inputs
        .iter()
        .find(|t| routed_hosts(hosts, t.bits).next().is_some())
}

// A muted route still exists. An unmuted route with 0% gain is a distinct state.
fn output_level(output: &Track, slot: usize, host: &Track) -> Option<u32> {
    if output.muted || host.muted {
        return None;
    }
    Some(
        output
            .effective
            .get(slot)
            .copied()
            .unwrap_or_else(|| (host.volume * output.volume + 50) / 100)
            .min(100),
    )
}

fn sync_notice(sync: &AudioSyncTelemetry) -> Option<String> {
    // Both hosts may report a timeout without an additional diagnostic.
    let state = match sync.calibration.as_str() {
        "running" => "正在校准声学延迟…",
        "failed" => "声学延迟校准失败",
        _ => "",
    };
    match (state, sync.hint.trim()) {
        ("", "") => None,
        ("", message) | (message, "") => Some(message.to_owned()),
        (state, message) => Some(format!("{state} · {message}")),
    }
}

impl Kit {
    fn audio_advice(&self, id: &str, message: &str, action: &str) -> Div {
        row()
            .flex_none()
            .min_h(ui(40.))
            .rounded(ui(12.))
            .px(ui(13.))
            .py(ui(7.))
            .bg(self.surface(Finish::Highlight))
            .text_color(self.ink)
            .child(icon("info", 16.).text_color(self.ink))
            .child(
                txt(message.to_owned(), 12.)
                    .min_w_0()
                    .flex_1()
                    .whitespace_normal(),
            )
            // Keep the action in flow under the inspector's click shield.
            // Removing it changes both the minimum row height and text wrapping.
            .child(
                self.btn(id, AudioSettings, "", "", false)
                    .h(ui(28.))
                    .px(ui(10.))
                    .flex_none()
                    .child(txt(action.to_owned(), 12.)),
            )
    }

    pub(super) fn audio_notice(&self, a: &Mixer) -> Option<Div> {
        let sync = a.sync.as_ref().and_then(sync_notice);
        let no_mic = self.m.mic == 1 && a.inputs.is_empty() && !a.mic_hint.is_empty();
        (sync.is_some() || no_mic).then(|| {
            col()
                .flex_none()
                .gap(ui(8.))
                .children(
                    sync.map(|message| {
                        self.audio_advice("audio-sync-notice", &message, "音频设置")
                    }),
                )
                .when(no_mic, |d| {
                    d.child(self.audio_advice("audio-mic-notice", &a.mic_hint, "查看设置"))
                })
        })
    }

    fn audio_level(&self, value: f32, height: f32) -> Div {
        let on = self.jade;
        let off = self.level_track();
        // The output meter is read-only effective gain. Use a single canvas,
        // not a slider (or dozens of hidden controls for every active route).
        div().h(ui(height)).child(
            canvas(
                |_, _, _| (),
                move |b, (), window, _| {
                    if b.intersect(&window.content_mask().bounds).is_empty() {
                        return;
                    }
                    let scale = layout::scale(window);
                    let count = (f32::from(b.size.width) / (11. * scale))
                        .round()
                        .clamp(1., 80.);
                    let gap = px(scale);
                    let pitch = (b.size.width + gap) / count;
                    let filled = (count * value).round() as usize;
                    for i in 0..count as usize {
                        let bounds = Bounds::new(
                            b.origin + point(pitch * i as f32, px(0.)),
                            size((pitch - gap).max(px(0.)), b.size.height),
                        );
                        window.paint_quad(
                            fill(bounds, if i < filled { on } else { off })
                                .corner_radii(Corners::all(px(scale))),
                        );
                    }
                },
            )
            .size_full(),
        )
    }

    fn monitor_host(&self, slot: usize, host: &Track, color: Rgba) -> Div {
        row()
            .min_w_0()
            .gap(ui(5.))
            .child(icon(host_icon(host), 16.).text_color(color))
            .child(
                txt(host_label(slot, host).to_owned(), 13.)
                    .min_w_0()
                    .truncate(),
            )
    }

    pub(super) fn audio_monitor(&self, a: &Mixer, width: f32) -> Div {
        let card = self
            .card()
            .px(ui((width * 0.021).clamp(16., 26.)))
            .py(ui(16.))
            .gap(ui(10.));
        if self.m.mic == 1 {
            return self.mic_monitor(card, a, width);
        }
        let caption =
            row()
                .justify_between()
                .child(bold("实时输出", 14.))
                .when(a.processing, |d| {
                    d.child(
                        row()
                            .gap(ui(6.))
                            .text_color(self.sub)
                            .child(icon("wave", 15.).text_color(self.sub))
                            .child(txt("回声消除中", 12.)),
                    )
                });
        // Reserve a little more room for user-assigned host names. Keep all
        // arrows and meters aligned regardless of which host the route uses.
        let long_host =
            routed_hosts(&a.hosts, 3).any(|(slot, h)| host_label(slot, h).chars().count() > 8);
        let host_width = if long_host && width >= 730. {
            (width * 0.185).min(215.)
        } else {
            (width * 0.088).clamp(68., 108.)
        };
        let mut flows = col();
        let mut connected = false;
        for out in &a.outputs {
            for (slot, host) in routed_hosts(&a.hosts, out.bits) {
                connected = true;
                let level = output_level(out, slot, host);
                let label = level.map_or_else(|| "静音".to_owned(), |v| format!("{v}%"));
                let flow = row()
                    .id(SharedString::from(format!(
                        "audio-flow-{}-{}",
                        out.id, host.id
                    )))
                    .gap(ui(if width < 570. { 5. } else { 10. }))
                    .min_h(ui(40.))
                    .border_t_1()
                    .border_color(self.line)
                    .child(
                        txt(host_label(slot, host).to_owned(), 13.)
                            .w(ui(host_width))
                            .flex_none()
                            .truncate(),
                    )
                    .child(self.icon("arrow", 15.).text_color(self.sub))
                    .child(txt(out.name.clone(), 13.).flex_1().min_w_0().truncate())
                    .when(width > 425., |r| {
                        r.child(
                            self.audio_level(level.unwrap_or_default() as f32 / 100., 6.)
                                .w(relative(if width < 570. {
                                    0.25
                                } else if width < 810. || long_host {
                                    0.46
                                } else {
                                    0.56
                                }))
                                .flex_none(),
                        )
                    })
                    .child(
                        bold(label, 12.)
                            .w(ui(41.))
                            .flex_none()
                            .text_right()
                            .text_color(if level.is_some() { self.ink } else { self.sub }),
                    );
                flows = flows.child(self.panel_tip(
                    flow,
                    format!("{} → {} · 设备音量 × 主机音量", host.name, out.name),
                ));
            }
        }
        if !connected {
            let status = if a.sync.as_ref().is_some_and(|s| s.mode == "bypass")
                && !a.master.name.is_empty()
            {
                format!("本机直出 · {}", a.master.name)
            } else {
                "暂无连接".to_owned()
            };
            flows = flows.child(txt(status, 13.).text_color(self.sub).truncate());
        }
        card.child(caption).child(flows)
    }

    fn mic_monitor(&self, card: Div, a: &Mixer, width: f32) -> Div {
        let mic = distributed_mic(&a.inputs, &a.hosts);
        let (status, active) = match mic {
            None => ("未分发", false),
            Some(t) if t.muted => ("已静音", false),
            Some(_) => ("正在分发", true),
        };
        let caption =
            row()
                .justify_between()
                .child(bold("麦克风分发", 14.))
                .child(
                    row()
                        .gap(ui(6.))
                        .text_color(if active { self.ink } else { self.sub })
                        .child(
                            icon(if active { "wave" } else { "mic-off" }, 15.)
                                .text_color(if active { self.jade } else { self.sub }),
                        )
                        .child(txt(status, 12.)),
                );
        let card = card.child(caption);
        let card = if let Some(t) = mic {
            let flow = row()
                .id("audio-mic-flow")
                .min_h(ui(28.))
                .gap(ui(if width < 570. { 7. } else { 13. }))
                .child(txt(t.name.clone(), 13.).min_w_0().truncate())
                .child(self.icon("arrow", 16.).text_color(self.sub))
                .children(routed_hosts(&a.hosts, t.bits).map(|(slot, h)| {
                    self.monitor_host(slot, h, self.ink)
                        .max_w(ui(width * 0.28))
                        .text_color(self.ink)
                        .font_weight(FontWeight::MEDIUM)
                }));
            let names = routed_hosts(&a.hosts, t.bits)
                .map(|(_, h)| h.name.as_str())
                .collect::<Vec<_>>();
            card.child(self.panel_tip(flow, format!("{} → {}", t.name, names.join("、"))))
                .child(self.audio_level(if active { a.mic_level.get() } else { 0. }, 6.))
        } else {
            card.child(
                txt(
                    if self.m.dial {
                        "选择麦克风，然后点按接收电脑开始分发。"
                    } else {
                        "选择麦克风与接收电脑的交点，开始分发。"
                    },
                    13.,
                )
                .whitespace_normal()
                .text_color(self.sub),
            )
        };
        card.when(!a.inputs.is_empty() && !a.mic_hint.is_empty(), |d| {
            d.child(self.audio_advice("audio-mic-notice", &a.mic_hint, "查看设置"))
        })
    }
}

#[cfg(test)]
mod tests {
    use super::{
        AudioSyncTelemetry, Track, distributed_mic, output_level, routed_hosts, sync_notice,
    };

    fn track(id: u32, bits: u32) -> Track {
        Track {
            id,
            name: "设备".into(),
            icon: "mic".into(),
            volume: 55,
            muted: false,
            bits,
            active: false,
            effective: vec![],
            hint: String::new(),
            local: None,
        }
    }

    #[test]
    fn route_levels_keep_wire_indices_and_distinguish_zero_from_mute() {
        let hosts = [None, Some(track(2, 0))];
        let mut out = track(3, 3);
        let (slot, host) = routed_hosts(&hosts, out.bits).next().unwrap();
        assert_eq!(slot, 1);
        out.effective = vec![5, 17];
        assert_eq!(output_level(&out, slot, host), Some(17));
        out.effective.clear();
        out.volume = 50;
        assert_eq!(output_level(&out, slot, host), Some(28));
        out.volume = 0;
        assert_eq!(output_level(&out, slot, host), Some(0));
        out.muted = true;
        assert_eq!(output_level(&out, slot, host), None);
    }

    #[test]
    fn distribution_tracks_live_receivers_even_when_another_mic_is_focused() {
        let mut mics = [track(3, 0), track(4, 3)];
        mics[0].active = true;
        let hosts = [Some(track(1, 0)), Some(track(2, 0))];
        let mic = distributed_mic(&mics, &hosts).unwrap();
        assert_eq!(mic.id, 4);
        assert_eq!(routed_hosts(&hosts, mic.bits).count(), 2);
        assert!(distributed_mic(&mics, &[None, None]).is_none());
    }

    #[test]
    fn calibration_timeout_needs_no_hint_but_idle_diagnostics_stay_hidden() {
        let mut sync = AudioSyncTelemetry::default();
        assert_eq!(sync_notice(&sync), None);
        sync.calibration = "running".into();
        assert!(sync_notice(&sync).is_some());
        sync.calibration = "failed".into();
        assert_eq!(sync_notice(&sync).as_deref(), Some("声学延迟校准失败"));
        sync.hint = "无可用本机麦克风".into();
        assert!(sync_notice(&sync).unwrap().contains(&sync.hint));
        sync.calibration = "idle".into();
        assert_eq!(sync_notice(&sync), Some(sync.hint));
    }
}
