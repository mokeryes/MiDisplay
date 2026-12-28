use super::*;
use base64::prelude::{BASE64_STANDARD, Engine as _};
use std::sync::Arc;

// Only the native host can access a file or the clipboard. The view receives
// small, re-encoded stills, never a URL to resolve or a clipboard payload.
pub(super) fn thumbnail<'de, D: serde::Deserializer<'de>>(
    d: D,
) -> Result<Option<Arc<Image>>, D::Error> {
    let encoded = Option::<String>::deserialize(d)?;
    Ok(encoded
        .filter(|s| s.len() <= 4096)
        .and_then(|s| BASE64_STANDARD.decode(s).ok())
        .filter(|b| b.starts_with(&[0xff, 0xd8, 0xff]) && b.ends_with(&[0xff, 0xd9]))
        .filter(|b| {
            let reader =
                image::ImageReader::with_format(std::io::Cursor::new(b), image::ImageFormat::Jpeg);
            reader
                .into_dimensions()
                .is_ok_and(|(w, h)| (1..=128).contains(&w) && (1..=128).contains(&h))
        })
        .map(|b| Arc::new(Image::from_bytes(ImageFormat::Jpeg, b))))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Kind {
    Text,
    Image,
    Video,
    Folder,
    Bundle,
    File,
}
impl Kind {
    fn of(e: &Entry) -> Self {
        match e.kind.as_str() {
            "text" => Self::Text,
            "image" => Self::Image,
            "video" => Self::Video,
            "folder" => Self::Folder,
            "bundle" => Self::Bundle,
            "" if e.actions.iter().any(|a| a == "copy") => {
                if e.title == "图片" {
                    Self::Image
                } else {
                    Self::Text
                }
            }
            _ => match extension(&e.title).as_str() {
                "png" | "jpg" | "jpeg" | "heic" | "webp" | "gif" | "tiff" | "bmp" | "avif" => {
                    Self::Image
                }
                "mp4" | "mov" | "avi" | "mkv" | "m4v" | "webm" => Self::Video,
                _ => Self::File,
            },
        }
    }
    fn icon(self, title: &str) -> &'static str {
        match self {
            Self::Text => "text",
            Self::Image => "photo",
            Self::Video => "video",
            Self::Folder => "folder",
            Self::Bundle => "copy",
            Self::File => match extension(title).as_str() {
                "zip" | "rar" | "7z" | "gz" | "tar" => "archive",
                "wav" | "flac" | "mp3" | "m4a" | "ogg" => "wave",
                "csv" | "xls" | "xlsx" | "numbers" => "grid",
                "pdf" | "txt" | "md" | "doc" | "docx" | "pages" => "document",
                _ => "file",
            },
        }
    }
    fn matches(self, filter: HistoryFilter) -> bool {
        match filter {
            HistoryFilter::All => true,
            HistoryFilter::Text => self == Self::Text,
            HistoryFilter::Media => matches!(self, Self::Image | Self::Video),
            HistoryFilter::Files => matches!(self, Self::Folder | Self::File | Self::Bundle),
        }
    }
}
fn extension(title: &str) -> String {
    title
        .rsplit_once('.')
        .map_or_else(String::new, |(_, ext)| ext.to_ascii_lowercase())
}

impl Peers {
    // Pending offers keep their own paste/discard handles. Completed file
    // indices are informational and must never acquire a stale paste action.
    fn history(&self, compact: bool, filter: HistoryFilter) -> Vec<&Entry> {
        let mut items = self
            .sharing
            .iter()
            .filter(|e| e.actions.iter().any(|a| a == "paste"))
            .chain(&self.clipboard)
            .chain(self.transfers.iter().filter(|_| !compact))
            .filter(|e| Kind::of(e).matches(filter))
            .collect::<Vec<_>>();
        // Preserve the native order for ties (rapid copies within a second).
        items.sort_by_key(|e| {
            std::cmp::Reverse((
                e.actions.iter().any(|op| op == "paste") || e.progress.is_some(),
                e.stamp,
            ))
        });
        items
    }
}

impl Kit {
    fn history_art(&self, e: &Entry, compact: bool) -> Div {
        let kind = Kind::of(e);
        let size = if compact { 40. } else { 48. };
        let mut tile = self
            .bubble(size)
            .relative()
            .rounded(ui(11.))
            .flex_none()
            .text_color(self.accent);
        if let Some(thumb) = &e.thumbnail {
            tile = tile.child(
                img(thumb.clone())
                    .size(ui(size))
                    .rounded(ui(11.))
                    .object_fit(ObjectFit::Cover),
            );
            if kind == Kind::Video {
                tile = tile.child(
                    row()
                        .absolute()
                        .inset_0()
                        .justify_center()
                        .rounded(ui(11.))
                        .bg(rgba(0x00000044))
                        .child(icon("play", 20.).text_color(rgb(0xffffff))),
                );
            }
            tile
        } else {
            tile.child(self.icon(kind.icon(&e.title), if compact { 20. } else { 23. }))
        }
    }
    fn history_row(&self, e: &Entry, compact: bool, border: bool) -> Div {
        let title = e.title.split_whitespace().collect::<Vec<_>>().join(" ");
        let copy = e.actions.iter().any(|op| op == "copy");
        let mut body = row()
            .gap(ui(if compact { 9. } else { 13. }))
            .py(ui(if compact { 11. } else { 13. }))
            .flex_none()
            .when(border, |d| d.border_t_1().border_color(self.line))
            .child(self.history_art(e, compact))
            .child(
                col()
                    .flex_1()
                    .min_w_0()
                    .gap(ui(4.))
                    .child(
                        bold(
                            if title.is_empty() {
                                "空白文本".to_owned()
                            } else {
                                title
                            },
                            if compact { 13.5 } else { 15. },
                        )
                        .truncate(),
                    )
                    .child(
                        row()
                            .gap(ui(5.))
                            .text_color(self.sub)
                            .when((0..=1).contains(&e.host), |r| {
                                r.child(
                                    self.icon(if e.host == 0 { "monitor" } else { "laptop" }, 15.),
                                )
                            })
                            .child(
                                txt(e.detail.clone(), if compact { 12. } else { 13. })
                                    .truncate()
                                    .flex_1(),
                            ),
                    )
                    .when_some(e.progress, |d, v| {
                        d.child(
                            div().h(ui(4.)).rounded_full().bg(self.pad).child(
                                div()
                                    .h_full()
                                    .rounded_full()
                                    .bg(self.jade)
                                    .w(relative(v.clamp(0, 100) as f32 / 100.)),
                            ),
                        )
                    }),
            );
        if compact && !copy {
            // Leave room for the full name and host above the action bar.
            return col().child(body).when(!e.actions.is_empty(), |d| {
                d.child(
                    row()
                        .justify_end()
                        .pb(ui(10.))
                        .children(e.actions.iter().filter_map(|op| self.peer_control(e, op))),
                )
            });
        }
        for op in &e.actions {
            if op == "copy" {
                body = body.child(
                    self.btn(
                        &format!("peer-{}-copy", e.id),
                        command("peer.copy", e.id),
                        "copy",
                        if compact { "" } else { "复制" },
                        false,
                    )
                    .flex_none()
                    .h(ui(34.))
                    .when(compact, |b| b.w(ui(34.)).p_0()),
                );
            } else if let Some(button) = self.peer_control(e, op) {
                body = body.child(button);
            }
        }
        body
    }
    pub(crate) fn history_feed(&self, compact: bool) -> Div {
        live::peers(|c| self.history_view(c, compact)).unwrap_or_else(|| {
            self.card()
                .p(ui(16.))
                .child(txt("正在读取共享记录", 14.).text_color(self.sub))
        })
    }

    fn history_view(&self, c: &Peers, compact: bool) -> Div {
        let filter = if compact {
            HistoryFilter::All
        } else {
            self.m.history_filter
        };
        let items = c.history(compact, filter);
        let mut content = col().gap(ui(14.));
        let sync = c
            .sharing
            .iter()
            .find(|e| e.actions.iter().any(|a| a == "sync"));
        if !compact && (sync.is_some() || !c.directory.is_empty()) {
            let settings = self
                .sheet()
                .py(ui(8.))
                .when_some(sync, |d, s| {
                    d.child(
                        row()
                            .h(ui(54.))
                            .child(self.icon("transfer", 19.).text_color(self.accent))
                            .child(bold(s.title.clone(), 14.).flex_1())
                            .children(self.peer_control(s, "sync")),
                    )
                })
                .children(
                    c.directory
                        .iter()
                        .map(|e| self.peer_entry(e, sync.is_some())),
                );
            content = content.child(settings);
        }
        let mut header = row()
            .h(ui(36.))
            .child(bold(
                if compact { "剪贴板" } else { "传输记录" },
                if compact { 15. } else { 17. },
            ))
            .child(self.count(items.len()))
            .child(div().flex_1());
        if compact {
            header = header.child(self.go(5, "全部"));
        } else {
            header = header
                .child(
                    self.track().h(ui(34.)).w(ui(288.)).children(
                        [
                            ("全部", HistoryFilter::All),
                            ("文字", HistoryFilter::Text),
                            ("图片与视频", HistoryFilter::Media),
                            ("文件", HistoryFilter::Files),
                        ]
                        .into_iter()
                        .map(|(name, kind)| {
                            self.segment("history-kind", name, Filter(kind), filter == kind)
                                .when(kind == HistoryFilter::Media, |d| d.flex_none().w(ui(92.)))
                                .child(txt(name, 12.5))
                        }),
                    ),
                )
                .when(!c.clipboard.is_empty(), |d| {
                    d.child(self.pill("清空剪贴板记录", command("peer.clear", 0), ""))
                });
        }
        let list = self
            .card()
            .px(ui(if compact { 14. } else { 22. }))
            .pt(ui(if compact { 10. } else { 16. }))
            .pb(ui(8.))
            .child(header)
            .when(items.is_empty(), |d| {
                d.child(
                    col()
                        .py(ui(30.))
                        .gap(ui(10.))
                        .items_center()
                        .text_color(self.sub)
                        .child(self.icon("copy", 24.))
                        .child(txt(
                            if sync.is_some_and(|s| s.enabled == Some(false)) {
                                "剪贴板与文件同步已关闭"
                            } else if filter != HistoryFilter::All {
                                "暂无此类记录"
                            } else {
                                "暂无共享记录"
                            },
                            14.,
                        )),
                )
            })
            .children(
                items
                    .into_iter()
                    .enumerate()
                    .map(|(i, e)| self.history_row(e, compact, i > 0)),
            );
        content.child(list)
    }
}

#[cfg(test)]
mod tests {
    use super::{BASE64_STANDARD, Entry, HistoryFilter, Kind, Peers};
    use base64::Engine as _;
    use serde_json::json;

    fn fixture() -> Peers {
        serde_json::from_value(json!({
            "active":[{"id":1,"device":11,"title":"PC","detail":"","host":0,"link":"wifi","actions":["disconnect"]}],
            "trusted":[
                {"id":2,"device":11,"title":"Old PC","detail":"","host":0,"link":"","actions":["forget"]},
                {"id":3,"device":12,"title":"PC","detail":"","host":0,"link":"","actions":["forget","resumeSlot"]}
            ],
            "sharing":[{"id":4,"title":"Files","detail":"","host":1,"link":"","actions":["paste"],"kind":"folder"}],
            "clipboard":[
                {"id":5,"title":"photo.png","detail":"","host":1,"link":"","actions":["copy"],"kind":"text","stamp":7},
                {"id":6,"title":"movie.MOV","detail":"","host":0,"link":"","actions":[],"stamp":7},
                {"id":7,"title":"图片","detail":"","host":0,"link":"","actions":["copy"],"stamp":5}
            ],
            "transfers":[{"id":8,"title":"notes.pdf","detail":"","host":1,"link":"","actions":["reveal"],"stamp":6}],
            "nearby":[],"relay":[],"keyboard":[],"pending":[],"directory":[],"scanning":false,"status":""
        })).unwrap()
    }

    #[test]
    fn devices_match_by_identity_and_keep_separate_action_handles() {
        let mut data = fixture();
        let rows = data.devices();
        assert_eq!(rows.len(), 2);
        assert_eq!((rows[0].0.id, rows[0].1.unwrap().id), (1, 2));
        assert_eq!(rows[1].0.id, 3);
        data.active[0].device = None;
        data.trusted[0].device = None;
        assert_eq!(data.devices().len(), 3);
    }

    #[test]
    fn both_views_keep_offers_and_equal_timestamp_order_without_inventing_actions() {
        let data = fixture();
        let ids = |compact, filter| {
            data.history(compact, filter)
                .iter()
                .map(|e| e.id)
                .collect::<Vec<_>>()
        };
        assert_eq!(ids(false, HistoryFilter::All), [4, 5, 6, 8, 7]);
        assert_eq!(ids(true, HistoryFilter::All), [4, 5, 6, 7]);
        assert_eq!(ids(false, HistoryFilter::Media), [6, 7]);
        assert_eq!(ids(false, HistoryFilter::Files), [4, 8]);
        assert_eq!(ids(false, HistoryFilter::Text), [5]);
        assert!(
            data.history(false, HistoryFilter::Media)[0]
                .actions
                .is_empty()
        );
    }

    #[test]
    fn invalid_or_oversize_posters_fall_back_to_type_icons() {
        for value in [
            "bad encoding".to_owned(),
            BASE64_STANDARD.encode([0xff, 0xd8, 0xff, 0xd9]),
            "a".repeat(4097),
        ] {
            let item: Entry = serde_json::from_value(json!({
                "id":1,"title":"poster","detail":"","host":1,"link":"","actions":[],"kind":"video","thumbnail":value
            })).unwrap();
            assert!(item.thumbnail.is_none());
            assert_eq!(Kind::of(&item).icon(&item.title), "video");
        }
    }
}
