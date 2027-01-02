//! V29 tray. Keep hardware intent and permissions in the existing screen,
//! collaboration and audio models. Only visual state is local to the panel.
use super::*;

const HEADER_TOP: f32 = 17.;
const HEADER_HEIGHT: f32 = 40.;
const HEADER_GAP: f32 = 13.;
const FOOTER_HEIGHT: f32 = 72.;
const LEVEL_HEIGHT: f32 = 30.;
const AUDIO_HEIGHT: f32 = 84.;
const SHARING_HEIGHT: f32 = 60.;

fn has_slider(screen: &QuickPanel) -> bool {
    !screen.card.asleep && matches!(screen.card.brightness, V27Brightness::Available { .. })
}

// Reserve space for the shortcut rows before spending extra height on
// monitors. At three simultaneous brightness sliders every target still
// fits the native popup. Larger sets scroll without shrinking the controls.
fn screen_title_height(screens: &[QuickPanel], audio: bool) -> f32 {
    let rows = screens.len().max(1) as f32;
    let sliders = screens.iter().filter(|s| has_slider(s)).count() as f32;
    let available = crate::layout::PANEL_HEIGHT
        - HEADER_TOP
        - HEADER_HEIGHT
        - HEADER_GAP
        - FOOTER_HEIGHT
        - SHARING_HEIGHT
        - if audio { AUDIO_HEIGHT } else { 0. };
    ((available - sliders * LEVEL_HEIGHT) / rows).clamp(60., 76.)
}

fn miniature_size(size: Option<(f32, f32)>, book: bool) -> Option<(f32, f32)> {
    let (w, h) = size?;
    if !w.is_finite() || !h.is_finite() || w <= 0. || h <= 0. {
        return None;
    }
    let (max_w, max_h) = if book { (54., 36.) } else { (56., 44.) };
    let scale = (max_w / w).min(max_h / h);
    Some((w * scale, h * scale))
}

// Transient input actions take priority over the usual source label.
fn status(screen: &QuickPanel) -> Option<&'static str> {
    if screen.pending {
        Some("正在切换…")
    } else if !screen.card.asleep
        && let V27Routes::Switch(routes) = &screen.card.routes
        && routes.len() > 1
        && routes.iter().all(|r| !r.active)
        && routes.iter().any(|r| r.action.is_some())
    {
        Some("选择当前输入")
    } else {
        None
    }
}

fn screen_detail(card: &V27Card) -> String {
    if card.asleep {
        return card.subtitle.clone();
    }
    if card.power == Some(V27Power::RemoteOnly)
        && let V27Routes::Switch(routes) = &card.routes
        && let Some(owner) = routes.iter().find(|r| r.active && !r.host.is_empty())
    {
        return format!("由 {} 管理", owner.host);
    }
    if let Some(host) = &card.builtin_host {
        return host.clone();
    }
    if card.brightness == V27Brightness::Unavailable {
        return "未读到亮度".to_owned();
    }
    if card.routes == V27Routes::Unavailable {
        return "无可切换信号源".to_owned();
    }
    card.subtitle.clone()
}

fn preview_screens(m: &Model) -> Vec<QuickPanel> {
    preview_v27_cards(m)
        .into_iter()
        .enumerate()
        .map(|(i, card)| {
            let size = match card.shape {
                V27Shape::Book => (3024., 1964.),
                V27Shape::Vertical => (2880., 5120.),
                V27Shape::Wide => (3840., 2160.),
            };
            QuickPanel {
                card,
                size: Some(size),
                select: None,
                number: i + 1,
                pending: false,
            }
        })
        .collect()
}

impl Kit {
    // Secondary actions share the sheet at rest. Preserve their full hit
    // boxes and keyboard focus without drawing a pill around every label.
    fn quick_plate(&self, id: &str, action: Action) -> Button {
        act_plain(id, action)
            .hover(|s| s.bg(self.ink.opacity(0.055)))
            .active(|s| s.bg(self.ink.opacity(0.09)))
    }

    fn quick_header(&self) -> Div {
        self.track()
            .h(ui(HEADER_HEIGHT))
            .mb(ui(HEADER_GAP))
            .flex_none()
            .children(
                TABS.into_iter()
                    .enumerate()
                    .filter(|(_, (tab, ..))| *tab != MIXER_PANEL || self.m.enabled(1))
                    .map(|(order, (tab, symbol, label))| {
                        self.segment("tray-tabs", label, Tab(tab), self.m.tab == tab)
                            .tab_index([-3, -2, -1][order])
                            .gap(ui(5.))
                            .min_w_0()
                            .child(icon(symbol, 18.).text_color(if self.m.tab == tab {
                                self.accent
                            } else {
                                self.sub
                            }))
                            .child(bold(label, 14.))
                    }),
            )
    }

    fn quick_footer(&self, message: String) -> Button {
        let page = match self.m.tab {
            MIXER_PANEL => 7,
            1 => 5,
            _ => 0,
        };
        let label = if message.is_empty() {
            "MiDisplay".to_owned()
        } else {
            message
        };
        let button = act("quick-center", Page(page))
            .h(ui(50.))
            .flex_none()
            .rounded(ui(14.))
            .px(ui(5.))
            .gap(ui(9.))
            .child(art(5).size(ui(21.)).flex_none())
            .child(bold(label.clone(), 14.).flex_1().min_w_0().truncate())
            .child(txt("控制中心", 13.).flex_none().text_color(self.sub))
            .child(icon("open-center", 16.).text_color(self.sub))
            .on_click(|_, _, _| dispatch(Action::Window(CENTER)));
        self.panel_tip(button, format!("{label} · 打开控制中心"))
    }

    fn quick_monitor(&self, panel: &QuickPanel) -> Div {
        let book = panel.card.shape == V27Shape::Book;
        let holder = col()
            .items_center()
            .justify_center()
            .flex_none()
            .w(ui(64.))
            .h(ui(52.));
        let Some((w, h)) = miniature_size(panel.size, book) else {
            return holder.child(self.icon(if book { "laptop" } else { "monitor" }, 30.));
        };
        let frame = row()
            .relative()
            .justify_center()
            .overflow_hidden()
            .w(ui(w))
            .h(ui(h))
            .rounded(ui(2.5))
            .bg(rgb(0x20252a))
            .shadow(vec![shade(1., 4., 0x141d2940)])
            .when(!panel.card.asleep, |d| {
                d.child(
                    art(11)
                        .absolute()
                        .inset_0()
                        .size_full()
                        .when(self.liquid(), |i| i.rounded(ui(3.)))
                        .object_fit(ObjectFit::Cover),
                )
                .child(
                    div()
                        .absolute()
                        .inset_0()
                        .rounded(ui(2.5))
                        .bg(rgba(0x003d302b)),
                )
            })
            .child(
                div()
                    .absolute()
                    .inset_0()
                    .border_1()
                    .border_color(rgb(0x22262a))
                    .rounded(ui(2.5))
                    .when(self.liquid(), |d| d.rounded(ui(3.)).border(ui(1.5))),
            )
            .when(panel.number > 0 && w >= 16. && h >= 15., |d| {
                d.child(bold(panel.number.to_string(), 15.).text_color(rgb(0xffffff)))
            });
        holder
            .child(frame)
            .when(!book, |d| {
                d.child(div().w(ui(9.)).h(ui(5.)).bg(rgb(0xbfc1c2)))
            })
            .child(
                div()
                    .w(ui(if book { w + 7. } else { 26. }))
                    .h(ui(if book { 2. } else { 1. }))
                    .rounded_full()
                    .bg(rgb(0x9ca4a6)),
            )
    }

    fn quick_power(&self, screen: &QuickPanel, power: V27Power) -> Button {
        let id = format!("power-{}", screen.card.id);
        let (op, label, hint) = match power {
            V27Power::Wake(a) => (
                a,
                "唤醒",
                if a.is_some() {
                    "唤醒屏幕"
                } else {
                    "当前无法唤醒此屏幕"
                },
            ),
            V27Power::Redetect(a) => (Some(a), "重新检测", "重新检测显示器"),
            V27Power::RemoteOnly => (None, "", "由对端电脑控制"),
            V27Power::Protected(a) => (Some(a), "", "请保留至少一块开启的屏幕"),
            V27Power::Off(a) => (Some(a), "", "软关闭屏幕"),
        };
        let button = if let Some(a) = op.filter(|_| !screen.pending) {
            if label.is_empty() {
                let available = matches!(power, V27Power::Off(_));
                self.quick_plate(&id, a)
                    .rounded_full()
                    .child(icon("power", 20.).text_color(if available {
                        self.jade
                    } else {
                        self.sub.opacity(0.62)
                    }))
            } else {
                self.btn(&id, a, "", label, self.liquid())
            }
        } else {
            row()
                .id(SharedString::from(id))
                .justify_center()
                .rounded_full()
                .text_color(self.sub)
                .opacity(0.62)
                .cursor_default()
                .when_else(
                    label.is_empty(),
                    |d| d.child(icon("power", 20.).text_color(self.sub)),
                    |d| d.child(bold(label, 13.)),
                )
        };
        self.panel_tip(
            button.flex_none().h(ui(32.)).when_else(
                label.is_empty(),
                |b| b.w(ui(32.)).p_0(),
                |b| b.px(ui(10.)),
            ),
            if screen.pending {
                "请等待信号源切换完成"
            } else {
                hint
            },
        )
    }

    fn quick_routes(&self, screen: &QuickPanel, routes: &[V27Route]) -> Button {
        let id = format!("quick-trigger-{}", screen.card.id);
        let can_open = routes.len() > 1 && !screen.pending;
        let button = row()
            .id(SharedString::from(id.clone()))
            .h(ui(29.))
            .rounded(ui(8.))
            .gap(ui(2.))
            .px(ui(3.))
            .w(ui(108.))
            .justify_center()
            .flex_none();
        // A single reported cable is a label. For multiple inputs reuse the
        // workbench's vertical picker, anchored in the tray window itself.
        let button = if can_open {
            self.tray_source_trigger(id, button, routes)
        } else {
            button
        };
        let current = match routes {
            [only] => Some(only),
            _ => routes.iter().find(|r| r.active),
        };
        let (host, port) = match (status(screen), current) {
            (Some(note), _) => (note, ""),
            (_, Some(r)) => (r.host.as_str(), r.label.as_str()),
            _ => ("输入未知", ""),
        };
        // Only abbreviate the summary. The picker and tooltip retain the
        // full host and input names, including numbered HDMI/DP sockets.
        let short = match host {
            "Windows" => "Win",
            s if s.contains("MacBook") || s.contains("Mac mini") => "Mac",
            _ => host,
        };
        let color = if can_open { self.ink } else { self.sub };
        let button = button
            .when(!host.is_empty(), |b| {
                b.child(
                    bold(short.to_owned(), 12.)
                        .min_w_0()
                        .when(matches!(short, "Win" | "Mac"), |d| d.flex_none())
                        .truncate()
                        .text_color(color),
                )
            })
            .when(!port.is_empty(), |b| {
                let label = if host.is_empty() {
                    port.to_owned()
                } else {
                    format!("· {}", port.replace("HDMI ", "HDMI"))
                };
                b.child(
                    bold(label, 12.)
                        .max_w(ui(if host.is_empty() { 80. } else { 55. }))
                        .flex_none()
                        .truncate()
                        .text_color(color),
                )
            })
            .when(can_open, |b| {
                b.child(icon("chevron-down", 13.).flex_none().text_color(color))
            });
        let label = format!("{host} {port}");
        self.panel_tip(button, label.trim().to_owned())
    }

    fn quick_level(&self, symbol: impl IntoElement, slider: Button, value: u32) -> Div {
        row()
            .gap(ui(7.))
            .h(ui(LEVEL_HEIGHT))
            .px(ui(2.))
            .flex_none()
            .child(
                row()
                    .size(ui(24.))
                    .justify_center()
                    .flex_none()
                    .child(symbol),
            )
            .child(slider)
            .child(
                txt(format!("{value}%"), 14.)
                    .font_weight(FontWeight::MEDIUM)
                    .w(ui(40.))
                    .text_right()
                    .flex_none(),
            )
    }

    fn quick_screen(&self, panel: &QuickPanel, divider: bool, title_height: f32) -> Div {
        let card = &panel.card;
        let select = panel.select;
        let details = self
            .quick_plate(
                &format!("quick-info-{}", card.id),
                select.unwrap_or(Page(1)),
            )
            .on_click(move |_, _, _| {
                if select.is_some() {
                    dispatch(Page(1));
                }
                dispatch(Action::Window(CENTER))
            })
            .flex_1()
            .min_w_0()
            .h(ui(54.))
            .rounded(ui(14.))
            .gap(ui(7.))
            .justify_start()
            .child(self.quick_monitor(panel))
            .child(
                col()
                    .flex_1()
                    .min_w_0()
                    .gap(ui(1.))
                    .child(bold(card.name.clone(), 14.).truncate())
                    .child(
                        txt(screen_detail(card), 11.5)
                            .text_color(self.sub)
                            .truncate(),
                    ),
            );
        let hint = if card.asleep {
            None
        } else {
            v27_body_hint(&card.routes, &card.brightness)
        };
        let mut title = row().gap(ui(4.)).child(self.panel_tip(
            details,
            format!(
                "管理 {} · {}{}",
                card.name,
                card.subtitle,
                hint.map_or_else(String::new, |msg| format!(" · {msg}"))
            ),
        ));
        if !card.asleep
            && let V27Routes::Switch(routes) = &card.routes
            && !routes.is_empty()
        {
            title = title.child(self.quick_routes(panel, routes));
        }
        let with_slider = has_slider(panel);
        let height = title_height + if with_slider { LEVEL_HEIGHT } else { 0. };
        let mut d = col()
            .flex_none()
            .justify_center()
            .h(ui(height))
            .gap(ui(2.))
            .when(divider, |d| d.border_t_1().border_color(self.line))
            .child(title.children(card.power.map(|p| self.quick_power(panel, p))));
        if !with_slider {
            return d;
        }
        if let V27Brightness::Available {
            slider_id,
            value,
            target,
        } = &card.brightness
        {
            let target = *target;
            let slider = self.slider(slider_id.clone(), *value, move |v| match target {
                V27LightTarget::Live(key) => Device(live::Op::Light(key, v)),
                V27LightTarget::Preview(i) => QuickLight(i, v),
            });
            d = d.child(self.quick_level(self.icon("sun", 20.), slider, *value));
        }
        d
    }

    fn quick_sharing(&self) -> Div {
        let kvm = if live::enabled() {
            live::peers(|p| {
                p.quick_kvm()
                    .map(|(name, on, cmd)| (name.to_owned(), on, cmd))
            })
            .flatten()
        } else {
            Some((DEV[0].to_owned(), self.m.on(0), Switch(0)))
        };
        let sharing = self
            .quick_plate("quick-sharing", Page(4))
            .rounded(ui(10.))
            .px(ui(4.))
            .child(self.icon("mouse", 20.))
            .child(bold("键鼠共享", 14.))
            .gap(ui(9.))
            .h(ui(32.))
            .flex_none()
            .on_click(|_, _, _| dispatch(Action::Window(CENTER)));
        let peer = self
            .quick_plate("quick-peer", Page(3))
            .on_click(|_, _, _| dispatch(Action::Window(CENTER)))
            .h(ui(31.))
            .px(ui(8.))
            .gap(ui(5.))
            .rounded_full()
            .min_w_0()
            .max_w(ui(156.));
        let d = row()
            .flex_none()
            .h(ui(SHARING_HEIGHT))
            .border_t_1()
            .border_color(self.line)
            .gap(ui(7.))
            .child(sharing)
            .child(div().flex_1());
        if let Some((name, on, command)) = kvm {
            let peer = peer.child(
                txt(name.clone(), 13.5)
                    .min_w_0()
                    .truncate()
                    .text_color(self.sub),
            );
            d.child(self.panel_tip(peer, format!("设备协同 · {name}")))
                .child(self.panel_tip(
                    self.live_switch("quick-kvm", on, command),
                    if on {
                        "关闭键鼠共享"
                    } else {
                        "开启键鼠共享"
                    },
                ))
        } else {
            d.child(
                peer.child(self.icon("link", 15.))
                    .child(bold("设备协同", 12.))
                    .child(icon("right", 12.).text_color(self.sub)),
            )
        }
    }

    fn quick_audio(&self) -> Div {
        let (outputs, focused) = live::with(|s| {
            let list = s
                .quick_outputs()
                .iter()
                .map(|t| Output {
                    id: t.id,
                    name: t.name.clone(),
                    icon: t.icon.clone(),
                    hint: t.hint.clone(),
                    active: t.active,
                    pick: Device(live::Op::Setting(t.id, "audio.focus", 0)),
                })
                .collect::<Vec<_>>();
            (
                list,
                s.quick_output().map(|(t, v)| (Some(t.id), t.muted, v)),
            )
        })
        .unwrap_or_else(|| {
            let list = PREVIEW_OUTPUTS
                .iter()
                .enumerate()
                .map(|(i, &(name, icon))| Output {
                    id: i as u32,
                    name: name.to_owned(),
                    icon: icon.to_owned(),
                    hint: String::new(),
                    active: self.m.endpoint == i,
                    pick: Endpoint(i),
                })
                .collect();
            (list, Some((None, self.m.muted, self.m.volume)))
        });
        let top = row()
            .h(ui(30.))
            .min_w_0()
            .gap(ui(5.))
            .when_else(
                outputs.is_empty(),
                |d| {
                    self.gestures.tray_output.set(false);
                    d.child(self.icon("speaker", 20.).text_color(self.sub))
                        .child(txt("暂无音频输出设备", 13.).text_color(self.sub))
                },
                |d| {
                    let (name, symbol) = outputs
                        .iter()
                        .find(|t| t.active)
                        .map_or(("选择输出设备", "speaker"), |t| {
                            (t.name.as_str(), t.icon.as_str())
                        });
                    let id = "quick-output-picker";
                    let trigger = row()
                        .id(id)
                        .hover(|s| s.bg(self.ink.opacity(0.055)))
                        .active(|s| s.bg(self.ink.opacity(0.09)))
                        .child(self.icon(symbol, 20.))
                        .child(bold(name.to_owned(), 14.).min_w_0().truncate())
                        .child(icon("chevron-down", 14.).text_color(self.sub));
                    d.child(OutputPicker {
                        open: self.gestures.tray_output.clone(),
                        trigger: self.panel_tip(trigger, format!("选择要调节的输出设备 · {name}")),
                        outputs,
                        ink: self.ink,
                        accent: self.accent,
                        sheet: self.surface(Finish::Popover),
                        selected: self.surface(Finish::Highlight),
                        floating: self.floating(),
                        inset: self.m.soft.then(|| self.shadow(true)),
                    })
                },
            )
            .when(focused.is_some_and(|(_, muted, _)| muted), |d| {
                d.child(txt("已静音", 12.5).text_color(self.sub).flex_none())
            });
        col()
            .flex_none()
            .h(ui(if focused.is_some() { AUDIO_HEIGHT } else { 52. }))
            .justify_center()
            .border_t_1()
            .border_color(self.line)
            .gap(ui(3.))
            .child(top)
            .when_some(focused, |d, (id, muted, volume)| {
                let mute = id.map_or(Mute, |id| Device(live::Op::Setting(id, "audio.mute", 0)));
                let symbol = self
                    .quick_plate("quick-mute", mute)
                    .size(ui(24.))
                    .rounded_full()
                    .child(self.icon(if muted { "silent" } else { "sound" }, 20.));
                let slider = self.audio_slider(
                    format!("quick-output-level-{id:?}"),
                    volume,
                    muted,
                    move |v| {
                        id.map_or(Volume(v), |id| {
                            Device(live::Op::Setting(id, "audio.volume", v))
                        })
                    },
                );
                d.child(self.quick_level(
                    self.panel_tip(symbol, if muted { "取消静音" } else { "静音" }),
                    slider,
                    volume,
                ))
            })
    }

    fn quick_overview(&self, screens: &[QuickPanel]) -> Div {
        let audio = self.m.enabled(1);
        let title_height = screen_title_height(screens, audio);
        let mut displays = col().flex_none();
        if screens.is_empty() {
            displays = displays
                .py(ui(14.))
                .items_center()
                .gap(ui(8.))
                .child(txt("暂无可用显示器", 14.).text_color(self.sub))
                .child(self.btn("rescan", Device(live::Op::Refresh), "reset", "刷新", false));
        } else {
            displays = displays.children(
                screens
                    .iter()
                    .enumerate()
                    .map(|(i, s)| self.quick_screen(s, i > 0, title_height)),
            );
        }
        // The usual three screens and both shortcuts fit at native size.
        // Extra displays scroll inside the page, keeping both bars fixed.
        col().size_full().min_h_0().child(
            col()
                .id("quick-overview-scroll")
                .flex_1()
                .min_h_0()
                .overflow_y_scroll()
                .px(ui(4.))
                .child(displays)
                .when(audio, |d| d.child(self.quick_audio()))
                .child(self.quick_sharing()),
        )
    }

    pub fn panel(&self) -> Div {
        let m = &self.m;
        if m.tab != 1 {
            self.gestures.tray_filter.set(false);
        }
        if m.tab != 0 || !m.enabled(1) {
            self.gestures.tray_output.set(false);
        }
        if m.tab != MIXER_PANEL || !m.enabled(1) {
            self.gestures.tray_master.set(None);
        }
        let page = match m.tab {
            1 => self.history_feed(true),
            MIXER_PANEL if m.enabled(1) => self.tray_mixer(),
            _ => {
                let screens = live::with(|s| s.quick_panels(m.enabled(2), m.enabled(0)))
                    .unwrap_or_else(|| preview_screens(m));
                self.quick_overview(&screens)
            }
        };
        let message = if m.toast.is_empty() {
            live::with(|s| s.status_label().to_owned()).unwrap_or_default()
        } else {
            m.toast.to_owned()
        };
        col()
            .size_full()
            .rounded(ui(CORNER_RADIUS))
            .overflow_hidden()
            .relative()
            .text_color(self.ink)
            .px(ui(11.))
            .pt(ui(HEADER_TOP))
            .child(self.backdrop(true))
            .child(
                div()
                    .absolute()
                    .inset_0()
                    .when_else(
                        self.liquid(),
                        |d| d.inset(ui(3.)).rounded(ui(22.)),
                        |d| d.size_full().rounded(ui(CORNER_RADIUS)),
                    )
                    .bg(self.surface(Finish::Toolbar)),
            )
            .child(self.quick_header())
            .child(col().flex_1().min_h_0().child(page))
            .child(
                col()
                    .flex_none()
                    .h(ui(FOOTER_HEIGHT))
                    .justify_center()
                    .when(m.tab == 0, |d| d.border_t_1().border_color(self.line))
                    .child(self.quick_footer(message)),
            )
    }
}

struct Output {
    id: u32,
    name: String,
    icon: String,
    hint: String,
    active: bool,
    pick: Action,
}

#[derive(IntoElement)]
struct OutputPicker {
    open: std::rc::Rc<std::cell::Cell<bool>>,
    outputs: Vec<Output>,
    ink: Rgba,
    accent: Rgba,
    trigger: Button,
    sheet: Hsla,
    selected: Hsla,
    floating: Vec<BoxShadow>,
    inset: Option<Vec<BoxShadow>>,
}

impl RenderOnce for OutputPicker {
    fn render(self, _: &mut gpui::Window, _: &mut App) -> impl IntoElement {
        let show = self.open.get();
        let toggle = self.open.clone();
        let button = self
            .trigger
            .when_some(self.inset.filter(|_| show), |b, shadows| {
                b.bg(self.selected).shadow(shadows)
            })
            .focusable()
            .tab_stop(true)
            .focus_visible(|b| b.border_1().border_color(self.accent))
            .cursor_pointer()
            .rounded(ui(10.))
            .px(ui(4.))
            .gap(ui(9.))
            .h(ui(30.))
            .max_w_full()
            .on_click(move |_, w, _| {
                toggle.set(!show);
                w.refresh();
            });
        let mut body = col().relative().min_w_0().max_w_full().child(button);
        if show {
            let outside = self.open.clone();
            let list = col()
                .id("quick-output-list")
                .occlude()
                .w(ui(260.))
                .max_h(ui(245.))
                .overflow_y_scroll()
                .bg(self.sheet)
                .p(ui(5.))
                .rounded(ui(18.))
                .shadow(self.floating)
                .on_mouse_down_out(move |_, w, cx| {
                    outside.set(false);
                    w.refresh();
                    // Never pass the dismissal click through to a power or route control.
                    w.prevent_default();
                    cx.stop_propagation();
                })
                .child(
                    row()
                        .h(ui(30.))
                        .flex_none()
                        .px(ui(10.))
                        .child(txt("快捷音量", 13.)),
                )
                .children(self.outputs.into_iter().map(|t| {
                    let close = self.open.clone();
                    let id = SharedString::from(format!("quick-output-{}", t.id));
                    row()
                        .id(id)
                        .focusable()
                        .tab_stop(true)
                        .focus_visible(|s| s.border_1().border_color(self.accent))
                        .cursor_pointer()
                        .h(ui(40.))
                        .flex_none()
                        .px(ui(10.))
                        .gap(ui(8.))
                        .rounded(ui(12.))
                        .when(t.active, |d| d.bg(self.selected))
                        .hover(|d| d.bg(self.ink.opacity(0.06)))
                        .child(icon(&t.icon, 17.).text_color(self.ink))
                        .child(bold(t.name, 13.).min_w_0().flex_1().truncate())
                        .when(!t.hint.is_empty(), |b| {
                            b.child(txt(t.hint, 13.).max_w(ui(64.)).truncate())
                        })
                        .when(t.active, |b| {
                            b.child(icon("check", 14.).text_color(self.accent))
                        })
                        .on_click(move |_, w, _| {
                            close.set(false);
                            w.refresh();
                            if !t.active {
                                if matches!(t.pick, Endpoint(_)) {
                                    dispatch(Mic(0));
                                }
                                dispatch(t.pick);
                            }
                        })
                }));
            body = body.child(
                div().absolute().left_0().top_0().child(deferred(
                    anchored()
                        .anchor(Anchor::BottomLeft)
                        .offset(point(px(0.), px(-4.)))
                        .child(list),
                )),
            );
        }
        body
    }
}

#[cfg(test)]
mod tests {
    use super::{
        AUDIO_HEIGHT, FOOTER_HEIGHT, HEADER_GAP, HEADER_HEIGHT, HEADER_TOP, LEVEL_HEIGHT,
        PREVIEW_OUTPUTS, SHARING_HEIGHT, miniature_size, preview_screens, screen_detail,
        screen_title_height, status,
    };
    use crate::model::{Action, Model};
    use crate::panel::{V27Brightness, V27Power, V27Routes};

    #[test]
    fn visual_tab_order_preserves_the_native_panel_ids() {
        use crate::model::{MIXER_PANEL, TABS};
        let mut model = Model::default();
        assert_eq!(
            TABS.map(|(id, _, title)| (id, title)),
            [(0, "屏幕"), (2, "音频路由"), (1, "剪贴板")]
        );
        for tab in [1, 0, MIXER_PANEL, 1, 0] {
            model.apply(Action::Tab(tab));
            assert_eq!(model.tab, tab);
        }
        model.apply(Action::Module(1));
        model.apply(Action::Tab(1));
        model.apply(Action::Tab(MIXER_PANEL));
        assert_eq!(
            model.tab, 1,
            "a hidden audio module cannot displace clipboard"
        );
    }

    #[test]
    fn physical_minis_fit_portrait_square_ultrawide_and_laptop_aspects() {
        for (w, h) in [
            (598., 336.),
            (336., 598.),
            (300., 300.),
            (1300., 300.),
            (3024., 1964.),
        ] {
            for book in [false, true] {
                let (frame_w, frame_h) = miniature_size(Some((w, h)), book).unwrap();
                let (max_w, max_h) = if book { (54., 36.) } else { (56., 44.) };
                assert!(frame_w <= max_w + 0.001 && frame_h <= max_h + 0.001);
                assert!((frame_w / frame_h - w / h).abs() < 0.001);
            }
        }
        for bad in [
            None,
            Some((0., 300.)),
            Some((300., -1.)),
            Some((f32::NAN, 1.)),
            Some((1., f32::INFINITY)),
        ] {
            assert_eq!(miniature_size(bad, false), None);
        }
    }

    #[test]
    fn tray_keeps_three_screens_and_both_shortcuts_visible() {
        let mut screens = preview_screens(&Model::default());
        for available in (0..=3).rev() {
            let title = screen_title_height(&screens, true);
            let total = HEADER_TOP
                + HEADER_HEIGHT
                + HEADER_GAP
                + FOOTER_HEIGHT
                + AUDIO_HEIGHT
                + SHARING_HEIGHT
                + title * 3.
                + LEVEL_HEIGHT * available as f32;
            assert!(total <= crate::layout::PANEL_HEIGHT);
            assert!(title >= 60.);
            if available > 0 {
                screens[available - 1].card.brightness = V27Brightness::Unavailable;
            }
        }
        assert_eq!(screen_title_height(&screens, true), 76.);
    }

    #[test]
    fn tray_shows_confirmed_owner_or_real_brightness_status() {
        let mut screens = preview_screens(&Model::default());
        assert_eq!(screen_detail(&screens[2].card), "Mac");
        let card = &mut screens[1].card;
        card.brightness = V27Brightness::Unavailable;
        assert_eq!(screen_detail(card), "未读到亮度");
        card.power = Some(V27Power::RemoteOnly);
        assert_eq!(screen_detail(card), "由 Windows 管理");
        let V27Routes::Switch(routes) = &mut card.routes else {
            panic!()
        };
        routes.iter_mut().for_each(|r| r.active = false);
        assert_eq!(screen_detail(card), "未读到亮度");
        card.brightness = V27Brightness::Hidden;
        assert_eq!(screen_detail(card), card.subtitle);
        card.asleep = true;
        card.subtitle = "未连接".to_owned();
        card.brightness = V27Brightness::Unavailable;
        assert_eq!(screen_detail(card), "未连接");
    }

    #[test]
    fn output_preview_uses_the_same_five_symbols_as_the_picker() {
        let icons: Vec<_> = PREVIEW_OUTPUTS.iter().map(|(_, icon)| *icon).collect();
        assert_eq!(icons, ["earbuds", "speaker", "monitor", "laptop", "ear"]);
    }

    #[test]
    fn pending_and_unavailable_states_do_not_invent_an_active_input() {
        let mut screen = preview_screens(&Model::default()).remove(0);
        let V27Routes::Switch(routes) = &mut screen.card.routes else {
            panic!("missing sources")
        };
        for route in routes {
            route.active = false;
            route.action = Some(Action::QuickRoute(0, 1));
        }
        assert_eq!(status(&screen), Some("选择当前输入"));
        screen.pending = true;
        assert_eq!(status(&screen), Some("正在切换…"));
        screen.pending = false;
        screen.card.routes = V27Routes::Hidden;
        screen.card.brightness = V27Brightness::Unavailable;
        assert_eq!(status(&screen), None);
        screen.card.power = Some(V27Power::RemoteOnly);
        assert_eq!(status(&screen), None);
        screen.card.asleep = true;
        assert_eq!(status(&screen), None);
    }
}
