use super::*;

// Keep the stable page numbers used by both native hosts and their shortcuts.
const GROUPS: [(&str, &str, &[usize]); 5] = [
    ("grid", "工作台", &[0, 1, 2]),
    ("wave", "音频路由", &[7]),
    ("topology", "设备与协同", &[3, 4]),
    ("transfer", "跨设备传输", &[5, 6]),
    ("settings", "设置", &[10, 8, 9, 11]),
];

fn section(page: usize) -> usize {
    GROUPS.iter().position(|g| g.2.contains(&page)).unwrap_or(0)
}

const SIDEBAR_WIDTH: f32 = 194.;
const SETTINGS_SECTION: usize = GROUPS.len() - 1;

#[derive(Clone, Copy)]
struct Inspector {
    width: f32,
    overlay: bool,
}

impl Inspector {
    const MARGIN: f32 = 12.;
    const INSET: f32 = 12.;

    fn fit(content: f32) -> Self {
        // Leave space for real controls at the existing density. An overlay
        // does not alter the desk's geometry, scroll origin or hit targets.
        let overlay = content < 672. + 312. + Self::MARGIN;
        Self {
            width: if overlay { 320. } else { 312. },
            overlay,
        }
    }

    fn audio(window_width: f32) -> Self {
        Self {
            width: 322.,
            overlay: window_width < 1240.,
        }
    }

    fn reserved(self) -> f32 {
        if self.overlay {
            0.
        } else {
            self.width + Self::MARGIN
        }
    }
}

// Keep the sidebar fixed. Grow the margins into the standard 22pt gutters
// without moving the content backwards at a breakpoint.
fn content_width(width: f32, sidebar_hidden: bool) -> (f32, f32) {
    let pad = 14. + ((width - 960.) / 10.).clamp(0., 8.);
    let nav = if sidebar_hidden {
        0.
    } else {
        SIDEBAR_WIDTH + 6.
    };
    (pad, (width - nav - 2. * pad).max(320.))
}

pub(super) fn audio_overlay(window: &gpui::Window) -> bool {
    Inspector::audio(f32::from(window.viewport_size().width) / layout::scale(window)).overlay
}

fn draggable(d: Div) -> Div {
    d.when(cfg!(windows), |d| {
        d.window_control_area(WindowControlArea::Drag)
    })
    .when(!cfg!(windows), |d| {
        d.on_mouse_down(MouseButton::Left, |e, w, _| {
            if e.click_count == 2 {
                w.zoom_window()
            } else {
                w.start_window_move()
            }
        })
    })
}

struct CaptionHint(&'static str);
impl Render for CaptionHint {
    fn render(&mut self, _: &mut gpui::Window, _: &mut Context<Self>) -> impl IntoElement {
        txt(self.0, 12.)
            .px(ui(10.))
            .py(ui(6.))
            .rounded(ui(9.))
            .bg(rgb(0x20292a))
            .text_color(rgb(0xffffff))
    }
}
impl Kit {
    fn nav_item(&self, index: usize) -> Button {
        let (symbol, title, pages) = GROUPS[index];
        let t = self.selection(title, pages.contains(&self.m.page));
        let icon_color = motion::mix(
            if self.m.soft { self.sub } else { self.ink },
            self.accent,
            t,
        );
        // With shadows suppressed the two light papers are nearly identical.
        // Preserve the active destination with a wash and a tinted label.
        let flat = self.m.soft && (self.m.depth == 0 || self.comfort.contrast);
        let fg = if flat {
            motion::mix(self.ink, self.accent, t)
        } else if self.m.soft {
            self.ink
        } else {
            icon_color
        };
        let id = format!("nav-{index}");
        let b = if self.m.soft {
            act_plain(&id, Page(pages[0]))
                .hover(|s| s.bg(self.face).shadow(self.shadow(false)))
                .active(|s| s.bg(self.pad).shadow(self.shadow(true)))
        } else {
            act(&id, Page(pages[0]))
        }
        .justify_start()
        .gap(ui(10.))
        .pl(ui(12.))
        .rounded_full()
        .flex_none()
        .h(ui(36.));
        // A rail paints once, inside its first member's clip. The pinned
        // footer must fade in place instead of sliding through the peer list.
        let rail = if index == SETTINGS_SECTION {
            "sidebar-settings"
        } else {
            "sidebar"
        };
        self.thumb(
            b,
            rail,
            t,
            if flat {
                self.surface(Finish::Highlight)
            } else if self.m.soft && self.m.dark {
                // Precompose the wash: the raised shadow is drawn under this face.
                rgb(0x2d3333).into()
            } else {
                self.surface(Finish::Selection)
            },
            if self.m.soft {
                self.shadow(false)
            } else if self.liquid() {
                vec![]
            } else {
                vec![shade(1., 4., 0x09271d1c)]
            },
        )
        .text_color(fg)
        .child(icon(symbol, 17.).text_color(icon_color))
        .child(txt(title, 13.).font_weight(FontWeight::MEDIUM))
    }
    fn fold_button(&self) -> Button {
        let name = if self.m.sidebar_hidden {
            "显示侧栏"
        } else {
            "隐藏侧栏"
        };
        self.btn("fold-sidebar", Sidebar, "sidebar", "", false)
            .when(self.m.soft && !self.comfort.contrast, |d| {
                d.bg(rgba(0)).shadow(vec![])
            })
            .tooltip(move |_, cx| cx.new(|_| CaptionHint(name)).into())
            .size(ui(32.))
            .rounded(ui(12.))
            .p_0()
    }
    fn sidebar(&self, width: f32) -> Div {
        let label = |name: &'static str| {
            bold(name, 11.)
                .text_color(self.sub)
                .h(ui(27.))
                .pl(ui(12.))
                .mt(ui(22.))
                .flex_none()
        };
        let computer = |name: &str, local: bool, desktop: bool| {
            row()
                .h(ui(33.))
                .flex_none()
                .px(ui(12.))
                .gap(ui(7.))
                .child(icon(if desktop { "monitor" } else { "laptop" }, 16.).text_color(self.sub))
                .child(txt(name.to_owned(), 13.).flex_1().min_w_0().truncate())
                .child(txt(if local { "本机" } else { "已连接" }, 10.).text_color(self.sub))
                .child(div().size(ui(6.)).flex_none().rounded_full().bg(self.jade))
        };
        let connected = live::peers(|peers| {
            peers
                .connected_devices()
                .map(|(name, host)| computer(name, false, host == 0))
                .collect::<Vec<_>>()
        })
        .unwrap_or_default();
        let mut items = col()
            .id("nav")
            .flex_1()
            .min_h_0()
            .overflow_y_scroll()
            .gap(ui(2.))
            .p(ui(6.))
            .child(self.nav_item(0))
            .child(self.nav_item(1))
            .child(label("跨设备"))
            .child(self.nav_item(2))
            .child(self.nav_item(3))
            .child(label("电脑"))
            .child(computer(
                if cfg!(windows) { "Windows" } else { "Mac" },
                true,
                cfg!(windows),
            ))
            .children(connected);
        if !live::enabled() {
            items = items.child(txt("预览", 11.).text_color(self.sub).pl(ui(12.)));
        }
        col()
            .flex_none()
            .w(ui(width))
            .my(ui(6.))
            .ml(ui(6.))
            .rounded(ui(21.))
            .bg(self.surface(Finish::Sidebar))
            .when(self.m.soft && self.m.dark && !self.comfort.contrast, |d| {
                // Swift's opaque graphite pane retains a faint jade reflection.
                d.bg(linear_gradient(
                    90.,
                    linear_color_stop(rgb(0x1f2626), 0.),
                    linear_color_stop(rgb(0x1a2021), 1.),
                ))
            })
            .border_1()
            .border_color(if self.m.soft || self.comfort.contrast {
                self.line
            } else if self.liquid() {
                rgba(0)
            } else {
                self.ink.opacity(0.08)
            })
            .when(!self.m.soft && !self.liquid(), |d| {
                d.shadow(vec![shade(3., 18., 0x1435321a)])
            })
            .px(ui(4.))
            .pb(ui(10.))
            .child(
                row()
                    .h(ui(38.))
                    .pr(ui(7.))
                    .flex_none()
                    .child(draggable(div().size_full().flex_1()))
                    .child(self.fold_button()),
            )
            .child(draggable(
                row()
                    .h(ui(62.))
                    .flex_none()
                    .pl(ui(16.))
                    .gap(ui(10.))
                    .child(art(5).size(ui(30.)))
                    .child(bold("MiDisplay", 16.).font_weight(FontWeight::BOLD)),
            ))
            .child(items)
            .child(
                col()
                    .px(ui(6.))
                    .pt(ui(6.))
                    .child(self.nav_item(SETTINGS_SECTION)),
            )
    }
    fn section_tabs(&self, inside: f32) -> Option<Div> {
        let group = section(self.m.page);
        let pages = GROUPS[group].2;
        if group == 0 {
            // Keep a single tab strip outside the page scroll view. Its focus
            // path survives switching views and the controls never scroll away.
            if self.m.page <= 1
                && let Some(header) = live::with(|l| self.desk_header(l))
            {
                return Some(header);
            }
            return Some(
                self.layout_tabs(self.m.return_to_inspector && !Inspector::fit(inside).overlay),
            );
        }
        if pages.len() == 1 {
            return None;
        }
        if group == SETTINGS_SECTION && live::enabled() {
            let entries = [
                ("通用设置", SettingsTab(0)),
                ("快捷键", SettingsTab(1)),
                ("外观与主题", Page(8)),
                ("通知与浮层", Page(9)),
                ("权限与诊断", SettingsTab(2)),
                ("关于", Page(11)),
            ];
            return Some(
                self.track()
                    .h(ui(34.))
                    .flex_none()
                    .children(entries.into_iter().map(|(name, a)| {
                        let on = match a {
                            SettingsTab(index) => self.m.page == 10 && self.m.settings_tab == index,
                            Page(page) => self.m.page == page,
                            _ => false,
                        };
                        self.segment("settings-pages", name, a, on)
                            .flex_none()
                            .px(ui(13.))
                            .child(txt(name, 12.).font_weight(FontWeight::MEDIUM))
                    })),
            );
        }
        Some(
            self.track()
                .h(ui(34.))
                .flex_none()
                .children(pages.iter().map(|&page| {
                    self.segment(
                        "subpages",
                        &format!("subpage-{page}"),
                        Page(page),
                        self.m.page == page,
                    )
                    .flex_none()
                    .px(ui(15.))
                    .child(txt(NAV[page].1, 12.).font_weight(FontWeight::MEDIUM))
                })),
        )
    }
    fn refresh_action(&self) -> Action {
        if !live::enabled() {
            return Toast("已刷新");
        }
        match self.m.page {
            9..=11 => preferences::pref("pref.refresh", 0),
            7 => Device(live::Op::Setting(0, "audio.rescan", 0)),
            3..=6 => Device(live::Op::Setting(0, "peer.scan", 0)),
            _ => Device(live::Op::Refresh),
        }
    }
    fn inspector_panel(
        &self,
        layout: Inspector,
        key: impl Into<ElementId>,
        detail: Div,
        reveal: f32,
    ) -> Button {
        col()
            .id(key)
            .flex_none()
            .occlude()
            .w(ui(layout.width))
            .mt(ui(4.))
            .mr(ui(Inspector::MARGIN))
            .mb(ui(Inspector::MARGIN))
            .p(ui(Inspector::INSET))
            .rounded(ui(19.))
            .bg(self.surface(Finish::Popover))
            .border_1()
            .border_color(self.popup_edge())
            .when_else(
                layout.overlay,
                |d| {
                    d.absolute()
                        .right(ui(-12. * (1. - reveal)))
                        .top_0()
                        .bottom_0()
                        .shadow(self.floating())
                },
                |d| d.shadow(self.shadow(false)),
            )
            .overflow_y_scroll()
            .child(detail.flex_none())
    }
    pub(super) fn shell(&self, window: &gpui::Window, width: f32) -> Div {
        let m = self.m;
        let (pad, inside) = content_width(width, m.sidebar_hidden);
        let height = f32::from(window.viewport_size().height) / layout::scale(window);
        let show_inspector_button = m.page <= 1 && live::enabled();
        let inspector = (m.page == 1 && show_inspector_button).then(|| Inspector::fit(inside));
        let mixer = (m.page == 7).then(live::audio::mixer).flatten();
        let settings = (m.audio_settings && mixer.is_some()).then(|| Inspector::audio(width));
        let inside = inside - inspector.or(settings).map_or(0., Inspector::reserved);
        let reveal = self.selection("inspector-reveal", inspector.is_some());
        let audio_reveal = self.selection("audio-settings-reveal", settings.is_some());
        let button_height = if self.liquid() { 35. } else { 32. };
        let head = row()
            .h(ui(50.))
            .flex_none()
            .gap(ui(if self.liquid() { 10. } else { 8. }))
            .pl(ui(if m.sidebar_hidden && cfg!(target_os = "macos") {
                86.
            } else {
                pad
            }))
            .pr(ui(if cfg!(windows) { 6. } else { 14. }))
            .when(m.sidebar_hidden, |d| d.child(self.fold_button()))
            .child(draggable(
                row()
                    .flex_1()
                    .h_full()
                    .child(bold(GROUPS[section(m.page)].1, 18.)),
            ))
            .when(mixer.is_some(), |d| d.child(self.audio_settings_button()))
            .when(show_inspector_button, |d| {
                let label = if inspector.is_some() {
                    "收起屏幕详情"
                } else {
                    "显示屏幕详情"
                };
                d.child(
                    self.btn("toggle-inspector", ToggleInspector, "inspector", "", false)
                        .size(ui(button_height))
                        .p_0()
                        .when(inspector.is_some(), |button| {
                            button
                                .bg(self.surface(Finish::Highlight))
                                .text_color(self.accent)
                        })
                        .tooltip(move |_, cx| cx.new(|_| CaptionHint(label)).into()),
                )
            });
        #[cfg(windows)]
        let head = head.child(self.caption_buttons(
            window.is_maximized(),
            show_inspector_button || mixer.is_some(),
        ));
        let unavailable = live::with(|s| match m.page {
            2 if !live::has_layout() => Some("暂未收到屏幕排列信息"),
            3..=6 if live::peers(|_| ()).is_none() => Some("暂未收到设备协同信息"),
            7 if s.snapshot.audio.is_none() => Some("暂未收到音频设备信息"),
            9..=11 if live::prefs(|_| ()).is_none() => Some("正在读取设置"),
            _ => None,
        })
        .flatten();
        let body = if let Some(message) = unavailable {
            self.sheet()
                .items_center()
                .gap(ui(12.))
                .py(ui(45.))
                .child(bold(message, 15.))
                .child(self.pill("重新读取", self.refresh_action(), "reset"))
        } else {
            match m.page {
                1 if inspector.is_none() => self.preview_manage(),
                0 | 1 => self.overview(
                    inside,
                    (height - 72.).max(300.),
                    inspector.is_some_and(|i| i.overlay),
                ),
                2 => self.layout(inside, height),
                3 => self.collaboration(),
                4 => self.kvm(),
                5 | 6 => self.records(m.page == 6),
                7 => mixer.as_ref().map_or_else(
                    || self.sheet().child(txt("暂未收到音频设备信息", 14.)),
                    |a| self.audio_page(a, inside),
                ),
                8 => self.themes(),
                9 => self.notices(height),
                10 => self.general(),
                _ => self.about(),
            }
        };
        let refresh = self.refresh_action();
        let key = (
            if inspector.is_some() { 0 } else { m.page },
            match m.page {
                2 => m.layout_tab,
                10 => m.settings_tab,
                _ => 0,
            },
        );
        row()
            .relative()
            .size_full()
            .gap_0()
            .items_stretch()
            .bg(self.bg)
            .text_color(self.ink)
            .text_size(ui(14.))
            .line_height(ui(20.))
            .child(self.backdrop(false))
            .when(!m.sidebar_hidden, |d| d.child(self.sidebar(SIDEBAR_WIDTH)))
            .child(
                col().h_full().flex_1().min_w_0().child(head).child(
                    row()
                        .relative()
                        .items_stretch()
                        .flex_1()
                        .min_h_0()
                        .child(
                            col()
                                .flex_1()
                                .min_w_0()
                                .children(self.section_tabs(inside).map(|t| {
                                    row()
                                        .flex_none()
                                        .px(ui(pad))
                                        .pt(ui(4.))
                                        .pb(ui(if m.page <= 1 { 8. } else { 12. }))
                                        .child(t)
                                }))
                                .child(
                                    col()
                                        .id(("page", key.0 * 3 + key.1))
                                        .flex_1()
                                        .min_h_0()
                                        .overflow_y_scroll()
                                        .px(ui(pad))
                                        .pt(ui(4.))
                                        .pb(ui(18.))
                                        .child(body.flex_none()),
                                ),
                        )
                        .when(settings.is_some_and(|layout| layout.overlay), |d| {
                            d.child(
                                div()
                                    .absolute()
                                    .inset_0()
                                    .occlude()
                                    .rounded(ui(16.))
                                    .bg(rgba(0x13343112))
                                    .on_mouse_down(MouseButton::Left, |_, _, cx| {
                                        dispatch(AudioSettings);
                                        cx.stop_propagation();
                                    }),
                            )
                        })
                        .children(settings.zip(mixer.as_ref()).map(|(layout, a)| {
                            let detail =
                                self.audio_settings(a, layout.width - 2. * Inspector::INSET - 2.);
                            self.inspector_panel(layout, "audio-inspector", detail, audio_reveal)
                        }))
                        .children(inspector.and_then(|layout| {
                            live::with(|state| {
                                let detail = self.live_manage(
                                    state,
                                    layout.width - 2. * Inspector::INSET - 2.,
                                    layout.overlay,
                                );
                                let key = state.inspector_key();
                                self.inspector_panel(layout, key, detail, reveal)
                            })
                        })),
                ),
            )
            .on_key_down(move |event, _, cx| {
                let mods = event.keystroke.modifiers;
                if m.modal != 0
                    || m.topo_menu.is_some()
                    || live::has_overlay()
                    || mods.alt
                    || mods.shift
                    || !(if cfg!(windows) {
                        mods.control
                    } else {
                        mods.platform
                    })
                {
                    return;
                }
                let action = match event.keystroke.key.as_str() {
                    "r" => refresh,
                    "," => Page(0),
                    "1" => Action::Window(PANEL),
                    "3" => Page(7),
                    "4" => Page(3),
                    "5" => Page(5),
                    _ => return,
                };
                dispatch(action);
                cx.stop_propagation();
            })
    }
}

#[cfg(test)]
mod tests {
    use super::{
        GROUPS, Inspector, LayoutTab, Model, NAV, Page, Sidebar, ToggleInspector, content_width,
        section,
    };

    #[test]
    fn wider_windows_never_squeeze_the_content() {
        assert_eq!(content_width(960., false), (14., 732.));
        assert_eq!(content_width(1110., false), (22., 866.));
        assert_eq!(content_width(1216., false), (22., 972.));
        for hidden in [false, true] {
            let mut last = content_width(840., hidden).1;
            for width in 841..=1800 {
                let (_, next) = content_width(width as f32, hidden);
                assert!((0.0..=1.001).contains(&(next - last)));
                last = next;
            }
        }
    }

    #[test]
    fn inspector_only_reserves_space_after_the_controls_fit() {
        for width in 962..=1920 {
            let inside = content_width(width as f32, false).1;
            let inspector = Inspector::fit(inside);
            assert_eq!(inspector.overlay, width < 1240);
            assert!(inside - inspector.reserved() >= 672.);
            if inspector.overlay {
                assert_eq!(inspector.reserved(), 0.);
            }
        }
    }

    #[test]
    fn native_manage_link_and_layout_tabs_share_one_sidebar_target() {
        let mut m = Model::default();
        for action in [
            Page(1),
            ToggleInspector,
            ToggleInspector,
            LayoutTab(1),
            Page(2),
            Page(0),
        ] {
            m.apply(action);
            assert_eq!(section(m.page), 0);
            if action == Page(2) {
                assert_eq!(m.layout_tab, 0);
            }
        }
        m.apply(Page(1));
        m.apply(LayoutTab(1));
        m.apply(LayoutTab(0));
        assert!(m.return_to_inspector);
        m.apply(Page(0));
        assert!(!m.return_to_inspector);
        m.apply(Page(7));
        m.apply(ToggleInspector);
        assert_eq!(m.page, 7);
    }

    #[test]
    fn every_native_destination_has_one_group() {
        for page in 0..NAV.len() {
            assert_eq!(GROUPS.iter().filter(|g| g.2.contains(&page)).count(), 1);
            assert!(GROUPS[section(page)].2.contains(&page));
        }
    }
    #[test]
    fn tabs_always_go_to_their_page_and_folding_keeps_selection() {
        let mut m = Model::default();
        m.apply(Page(7));
        m.apply(LayoutTab(1));
        m.apply(Sidebar);
        assert!(m.sidebar_hidden);
        assert_eq!((m.page, m.layout_tab), (2, 1));
        m.apply(LayoutTab(0));
        m.apply(Page(1));
        m.apply(Sidebar);
        assert!(!m.sidebar_hidden);
        assert_eq!((m.page, m.layout_tab), (1, 0));
    }
}
