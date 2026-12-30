//! Tray-only controls. Keep edits and menus local to this panel. Only the
//! native snapshot can authorize copy, paste or discard.
use super::*;
mod search;

#[derive(Default)]
struct Filters {
    source: Option<String>,
    expanded: Option<u32>,
}

#[derive(IntoElement)]
pub(super) struct TrayHistory(pub(super) Model, pub(super) crate::gesture::Gestures);

// macOS emits "computer · time [· 待粘贴]". Windows can insert a
// file count before the status. Parse from the right so computer names can
// include separators and the timestamp remains visible even for long names.
fn metadata(entry: &Entry) -> (&str, &str) {
    let detail = entry.detail.trim();
    let mut base = detail.strip_suffix(" · 待粘贴").unwrap_or(detail);
    if let Some((prefix, count)) = base.rsplit_once(" · ")
        && count.starts_with("共 ")
        && count.ends_with(" 项")
    {
        base = prefix;
    }
    if let Some((name, time)) = base.rsplit_once(" · ")
        && (time.contains(':') || time.contains('：'))
    {
        (name, time)
    } else {
        (base, "")
    }
}

fn source(entry: &Entry) -> &str {
    metadata(entry).0
}

fn matches(entry: &Entry, from: Option<&str>, query: &str) -> bool {
    from.is_none_or(|name| source(entry) == name)
        && (query.is_empty()
            || entry.title.to_lowercase().contains(query)
            || source(entry).to_lowercase().contains(query))
}

impl RenderOnce for TrayHistory {
    fn render(self, w: &mut gpui::Window, cx: &mut App) -> impl IntoElement {
        let mut k = Kit::new(self.0);
        k.use_panel_palette();
        k.gestures = self.1;
        let filters = w.use_keyed_state("tray-history-filter", cx, |_, _| Filters::default());
        let (input, query) = search::field(&k, w, cx);
        live::peers(|c| {
            let all = c.history(true, HistoryFilter::All);
            let mut sources = all
                .iter()
                .map(|e| source(e))
                .filter(|name| !name.is_empty())
                .collect::<Vec<_>>();
            sources.sort_unstable();
            sources.dedup();
            let state = filters.read(cx);
            let selected = state
                .source
                .as_deref()
                .filter(|name| sources.contains(name));
            let items = all
                .iter()
                .copied()
                .filter(|e| matches(e, selected, &query))
                .collect::<Vec<_>>();
            let message = if !all.is_empty() {
                "没有相符的记录"
            } else if c
                .sharing
                .iter()
                .any(|e| e.enabled == Some(false) && e.actions.iter().any(|op| op == "sync"))
            {
                "剪贴板与文件同步已关闭"
            } else {
                "暂无共享记录"
            };
            col()
                .size_full()
                .min_h_0()
                .gap(ui(10.))
                .child(
                    row()
                        .h(ui(42.))
                        .flex_none()
                        .child(input)
                        .child(k.source_filter(&filters, &sources, selected)),
                )
                .child(
                    k.card().flex_1().min_h_0().overflow_hidden().child(
                        col()
                            .id("tray-clipboard-list")
                            .flex_1()
                            .min_h_0()
                            .overflow_y_scroll()
                            .px(ui(13.))
                            .when(items.is_empty(), |d| {
                                d.child(
                                    col()
                                        .flex_1()
                                        .items_center()
                                        .justify_center()
                                        .text_color(k.sub)
                                        .gap(ui(8.))
                                        .child(k.icon(
                                            if all.is_empty() { "copy" } else { "search" },
                                            24.,
                                        ))
                                        .child(txt(message, 14.)),
                                )
                            })
                            .children(items.into_iter().enumerate().map(|(i, e)| {
                                k.clip_item(e, &filters, state.expanded == Some(e.id), i > 0)
                            })),
                    ),
                )
        })
        .unwrap_or_else(|| {
            k.card()
                .p(ui(16.))
                .child(txt("正在读取共享记录", 14.).text_color(k.sub))
        })
    }
}

impl Kit {
    fn source_filter(
        &self,
        state: &Entity<Filters>,
        sources: &[&str],
        selected: Option<&str>,
    ) -> Div {
        let toggle = self.gestures.tray_filter.clone();
        let show = toggle.get();
        let trigger = row()
            .id("tray-source-filter")
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .justify_center()
            .focus_visible(|s| s.border_1().border_color(self.accent))
            .min_w(ui(72.))
            .h(ui(37.))
            .px(ui(10.))
            .gap(ui(5.))
            .rounded_full()
            .bg(self.surface(Finish::Control))
            .shadow(self.shadow(show))
            .hover(|s| s.bg(self.pad))
            .child(
                txt(selected.unwrap_or("全部").to_owned(), 13.5)
                    .min_w_0()
                    .truncate(),
            )
            .child(self.icon("chevron-down", 14.))
            .on_click(move |_, w, _| {
                toggle.set(!show);
                w.refresh();
            });
        #[cfg(feature = "snapshots")]
        let trigger = crate::glass_check::buttons::observe("tray-source-filter", trigger);
        let body = col().relative().max_w(ui(112.)).flex_none().child(trigger);
        if !show {
            return body;
        }
        let close = self.gestures.tray_filter.clone();
        let popup = col()
            .id("tray-host-choices")
            .occlude()
            .overflow_y_scroll()
            .w(ui(215.))
            .max_h(ui(204.))
            .rounded(ui(17.))
            .p(ui(6.))
            .bg(self.surface(Finish::Popover))
            .shadow(self.floating())
            .on_mouse_down_out(move |_, w, cx| {
                close.set(false);
                w.refresh();
                w.prevent_default();
                cx.stop_propagation();
            })
            .children(
                std::iter::once(None)
                    .chain(sources.iter().copied().map(Some))
                    .enumerate()
                    .map(|(i, name)| {
                        let choose = state.clone();
                        let dismiss = self.gestures.tray_filter.clone();
                        let value = name.map(str::to_owned);
                        row()
                            .id(("tray-source-choice", i))
                            .focusable()
                            .tab_stop(true)
                            .cursor_pointer()
                            .rounded(ui(12.))
                            .h(ui(38.))
                            .flex_none()
                            .px(ui(10.))
                            .focus_visible(|s| s.border_1().border_color(self.accent))
                            .hover(|s| s.bg(self.pad))
                            .child(
                                txt(name.unwrap_or("全部设备").to_owned(), 14.)
                                    .min_w_0()
                                    .flex_1()
                                    .truncate(),
                            )
                            .when(name == selected, |r| {
                                r.child(self.icon("check", 16.).text_color(self.accent))
                            })
                            .on_click(move |_, _, cx| {
                                dismiss.set(false);
                                choose.update(cx, |f, cx| {
                                    f.source = value.clone();
                                    f.expanded = None;
                                    cx.notify();
                                })
                            })
                    }),
            );
        body.child(
            div().absolute().right_0().bottom_0().child(deferred(
                anchored()
                    .anchor(Anchor::TopRight)
                    .offset(point(px(0.), px(4.)))
                    .child(popup),
            )),
        )
    }

    fn clip_item(&self, e: &Entry, state: &Entity<Filters>, expanded: bool, border: bool) -> Div {
        let id = e.id;
        let copy = e.actions.iter().any(|op| op == "copy");
        let pending = e.actions.iter().any(|op| op == "paste");
        let title = e.title.split_whitespace().collect::<Vec<_>>().join(" ");
        let title = if title.is_empty() {
            "空白文本".to_owned()
        } else {
            title
        };
        let details = state.clone();
        let (name, time) = metadata(e);
        let compact = !expanded && !time.is_empty();
        let button = row()
            .id(("tray-clip", id as usize))
            .min_w_0()
            .flex_1()
            .gap(ui(11.))
            .cursor_pointer()
            .focusable()
            .tab_stop(true)
            .rounded(ui(12.))
            .py(ui(6.))
            .focus_visible(|s| s.border_1().border_color(self.accent))
            .hover(|s| s.bg(self.pad))
            .child(self.history_art(e, true))
            .child(
                col()
                    .min_w_0()
                    .flex_1()
                    .gap(ui(5.))
                    .child(bold(title, 14.).when_else(
                        expanded,
                        |d| d.whitespace_normal(),
                        |d| d.truncate(),
                    ))
                    .child(
                        row()
                            .gap(ui(5.))
                            .text_color(self.sub)
                            .when((0..=1).contains(&e.host), |r| {
                                r.child(
                                    self.icon(if e.host == 0 { "monitor" } else { "laptop" }, 14.),
                                )
                            })
                            .child(
                                txt(
                                    if compact {
                                        name.to_owned()
                                    } else {
                                        e.detail.clone()
                                    },
                                    13.,
                                )
                                .min_w_0()
                                .when_else(
                                    expanded,
                                    |d| d.flex_1().whitespace_normal(),
                                    |d| d.truncate(),
                                ),
                            )
                            .when(compact, |r| {
                                r.child(txt(format!("· {time}"), 13.).flex_none())
                            }),
                    ),
            )
            .when(!copy, |b| {
                b.child(
                    self.icon(if expanded { "chevron-down" } else { "right" }, 15.)
                        .text_color(self.sub),
                )
            })
            .on_click(move |_, _, cx| {
                details.update(cx, |f, cx| {
                    f.expanded = (!expanded).then_some(id);
                    cx.notify();
                })
            });
        let mut item = col()
            .flex_none()
            .when(border, |d| d.border_t_1().border_color(self.line))
            .child(
                row()
                    .min_h(ui(if cfg!(windows) { 87. } else { 77. }))
                    .child(button)
                    .when(copy, |r| {
                        let key = format!("peer-{id}-copy");
                        let copy = act(&key, command("peer.copy", id))
                            .size(ui(32.))
                            .flex_none()
                            .rounded_full()
                            .child(self.icon("copy", 17.).text_color(self.sub));
                        #[cfg(feature = "snapshots")]
                        let copy = crate::glass_check::buttons::observe(&key, copy);
                        r.child(self.panel_tip(copy, "复制"))
                    }),
            );
        if expanded && let Some(thumb) = &e.thumbnail {
            item = item.child(
                img(thumb.clone())
                    .object_fit(ObjectFit::Contain)
                    .w_full()
                    .h(ui(124.))
                    .mb(ui(10.))
                    .rounded(ui(10.)),
            );
        }
        if pending {
            item = item.child(
                row()
                    .justify_end()
                    .pb(ui(10.))
                    .children(e.actions.iter().filter_map(|op| self.peer_control(e, op))),
            );
        }
        item
    }
}

#[cfg(test)]
mod tests {
    use super::{Entry, matches, metadata};
    fn clip(host: i32, detail: &str) -> Entry {
        serde_json::from_value(serde_json::json!({
            "id":1,"title":"会议纪要.PDF","detail":detail,"host":host,"link":"","actions":[]
        }))
        .unwrap()
    }
    #[test]
    fn metadata_keeps_time_separate_from_long_names_and_pending_file_counts() {
        let windows = clip(0, "办公室 · 台式机 · 10:39 · 共 3 项 · 待粘贴");
        assert_eq!(metadata(&windows), ("办公室 · 台式机", "10:39"));
        assert_eq!(metadata(&clip(1, "Mac · 待粘贴")), ("Mac", ""));
        assert_eq!(metadata(&clip(1, "Mac · 上午10:39")), ("Mac", "上午10:39"));
    }
    #[test]
    fn filter_combines_source_and_query_without_confusing_same_platform_devices() {
        let e = clip(1, "A · 10:39 · 待粘贴");
        assert!(matches(&e, Some("A"), "会议"));
        assert!(matches(&e, Some("A"), "pdf"));
        assert!(!matches(&e, Some("B"), "会议"));
        assert!(!matches(&e, Some("A"), "其他"));
        assert!(matches(&clip(0, "mpc · 10:40"), None, "mpc"));
    }
}
