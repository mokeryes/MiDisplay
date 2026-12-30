//! Single-line, window-local search. Native IMEs express ranges in UTF-16,
//! while the rendered line and Rust strings use byte indices.
use super::*;
use std::ops::Range;

fn byte_at(s: &str, units: usize) -> usize {
    let mut n = 0;
    for (pos, ch) in s.char_indices() {
        n += ch.len_utf16();
        if n > units {
            return pos;
        }
    }
    s.len()
}

fn bytes(s: &str, r: Range<usize>) -> Range<usize> {
    byte_at(s, r.start)..byte_at(s, r.start.max(r.end))
}

fn utf16(s: &str, r: Range<usize>) -> Range<usize> {
    s[..r.start].encode_utf16().count()..s[..r.end].encode_utf16().count()
}

#[derive(Default)]
struct Query {
    text: String,
    start: usize,
    cursor: usize,
    marked: Option<Range<usize>>,
}

impl Query {
    fn selected(&self) -> Range<usize> {
        self.start.min(self.cursor)..self.cursor.max(self.start)
    }
    fn replace(
        &mut self,
        range: Option<Range<usize>>,
        text: &str,
        composing: bool,
        selection: Option<Range<usize>>,
    ) {
        let r = range
            .map(|s| bytes(&self.text, s))
            .or_else(|| self.marked.take())
            .unwrap_or_else(|| self.selected());
        let room = 128usize
            .saturating_sub(self.text.chars().count() - self.text[r.clone()].chars().count());
        let value: String = text
            .chars()
            .take(room)
            .map(|c| if c.is_control() { ' ' } else { c })
            .collect();
        let offset = r.start;
        self.text.replace_range(r, &value);
        self.marked = composing.then_some(offset..offset + value.len());
        let caret = selection
            .map(|r| bytes(&value, r))
            .unwrap_or(value.len()..value.len());
        self.start = offset + caret.start;
        self.cursor = offset + caret.end;
    }
    fn edit(&mut self, event: &KeyDownEvent) -> bool {
        if self.marked.is_some() {
            return false;
        }
        let key = event.keystroke.key.as_str();
        let mods = event.keystroke.modifiers;
        let selected = self.selected();
        let left = self.text[..self.cursor]
            .char_indices()
            .next_back()
            .map_or(0, |(i, _)| i);
        let right = self.text[self.cursor..]
            .chars()
            .next()
            .map_or(self.cursor, |c| self.cursor + c.len_utf8());
        let jump = mods.platform || mods.control;
        match key {
            "a" if jump => {
                self.start = 0;
                self.cursor = self.text.len();
                return true;
            }
            "backspace" | "delete" => {
                if selected.is_empty() {
                    self.start = if key == "backspace" { left } else { right }
                }
                self.replace(None, "", false, None);
                return true;
            }
            "left" | "right" if !mods.shift && !selected.is_empty() => {
                self.cursor = if key == "left" {
                    selected.start
                } else {
                    selected.end
                }
            }
            "left" => self.cursor = if jump { 0 } else { left },
            "right" => self.cursor = if jump { self.text.len() } else { right },
            "home" => self.cursor = 0,
            "end" => self.cursor = self.text.len(),
            _ => return false,
        }
        if !mods.shift {
            self.start = self.cursor
        }
        true
    }
}

struct Field {
    focus: FocusHandle,
    q: Query,
    line: Option<(ShapedLine, Pixels)>,
}

impl Field {
    fn index(&self, x: Pixels) -> usize {
        self.line
            .as_ref()
            .filter(|(l, _)| l.text.as_ref() == self.q.text.as_str())
            .map_or(self.q.text.len(), |(line, origin)| {
                line.closest_index_for_x(x - *origin)
            })
    }
}

impl EntityInputHandler for Field {
    fn text_for_range(
        &mut self,
        r: Range<usize>,
        actual: &mut Option<Range<usize>>,
        _: &mut gpui::Window,
        _: &mut Context<Self>,
    ) -> Option<String> {
        let r = bytes(&self.q.text, r);
        *actual = Some(utf16(&self.q.text, r.clone()));
        Some(self.q.text[r].to_owned())
    }
    fn selected_text_range(
        &mut self,
        _: bool,
        _: &mut gpui::Window,
        _: &mut Context<Self>,
    ) -> Option<UTF16Selection> {
        Some(UTF16Selection {
            range: utf16(&self.q.text, self.q.selected()),
            reversed: self.q.start > self.q.cursor,
        })
    }
    fn set_selected_text_range(
        &mut self,
        r: Range<usize>,
        w: &mut gpui::Window,
        cx: &mut Context<Self>,
    ) {
        let r = bytes(&self.q.text, r);
        self.q.start = r.start;
        self.q.cursor = r.end;
        w.notify_text_selection_changed(&self.focus);
        cx.notify();
    }
    fn text_length_utf16(&mut self, _: &mut gpui::Window, _: &mut Context<Self>) -> Option<usize> {
        Some(self.q.text.encode_utf16().count())
    }
    fn marked_text_range(
        &self,
        _: &mut gpui::Window,
        _: &mut Context<Self>,
    ) -> Option<Range<usize>> {
        self.q.marked.clone().map(|r| utf16(&self.q.text, r))
    }
    fn unmark_text(&mut self, w: &mut gpui::Window, cx: &mut Context<Self>) {
        self.q.marked = None;
        w.notify_text_input_changed(&self.focus);
        cx.notify();
    }
    fn replace_text_in_range(
        &mut self,
        r: Option<Range<usize>>,
        s: &str,
        w: &mut gpui::Window,
        cx: &mut Context<Self>,
    ) {
        self.q.replace(r, s, false, None);
        w.notify_text_input_changed(&self.focus);
        cx.notify();
    }
    fn replace_and_mark_text_in_range(
        &mut self,
        r: Option<Range<usize>>,
        s: &str,
        selection: Option<Range<usize>>,
        w: &mut gpui::Window,
        cx: &mut Context<Self>,
    ) {
        self.q.replace(r, s, true, selection);
        w.notify_text_input_changed(&self.focus);
        cx.notify();
    }
    fn bounds_for_range(
        &mut self,
        r: Range<usize>,
        mut b: Bounds<Pixels>,
        _: &mut gpui::Window,
        _: &mut Context<Self>,
    ) -> Option<Bounds<Pixels>> {
        if let Some((line, x)) = &self.line {
            let r = bytes(&self.q.text, r);
            b.origin.x = (*x + line.x_for_index(r.start)).clamp(b.left(), b.right());
            b.size.width = (line.x_for_index(r.end) - line.x_for_index(r.start)).max(px(1.));
        }
        Some(b)
    }
    fn character_index_for_point(
        &mut self,
        p: Point<Pixels>,
        _: &mut gpui::Window,
        _: &mut Context<Self>,
    ) -> Option<usize> {
        Some(self.q.text[..self.index(p.x)].encode_utf16().count())
    }
}

fn paint(
    field: &Entity<Field>,
    b: Bounds<Pixels>,
    accent: Rgba,
    w: &mut gpui::Window,
    cx: &mut App,
) {
    let f = field.read(cx);
    let focused = f.focus.is_focused(w);
    let q = &f.q;
    let text: SharedString = if q.text.is_empty() {
        "搜索剪贴板".into()
    } else {
        q.text.clone().into()
    };
    let style = w.text_style();
    let run = style.to_run(text.len());
    let line =
        w.text_system()
            .shape_line(text, style.font_size.to_pixels(w.rem_size()), &[run], None);
    let caret = line.x_for_index(q.cursor);
    let origin = point(
        b.left() - (caret + px(2.) - b.size.width).max(px(0.)),
        b.top(),
    );
    if focused {
        let selected = q.selected();
        let x = origin.x + line.x_for_index(selected.start);
        let width = line.x_for_index(selected.end) - line.x_for_index(selected.start);
        if selected.is_empty() {
            w.paint_quad(fill(
                Bounds::new(point(x, b.top()), size(px(1.5), b.size.height)),
                accent,
            ));
        } else {
            w.paint_quad(fill(
                Bounds::new(point(x, b.top()), size(width, b.size.height)),
                accent.opacity(0.22),
            ));
        }
        if let Some(mark) = &q.marked {
            let x = origin.x + line.x_for_index(mark.start);
            let width = line.x_for_index(mark.end) - line.x_for_index(mark.start);
            w.paint_quad(fill(
                Bounds::new(point(x, b.bottom() - px(1.)), size(width, px(1.))),
                accent,
            ));
        }
    }
    w.handle_input(&f.focus, ElementInputHandler::new(b, field.clone()), cx);
    let _ = line.paint(origin, b.size.height, TextAlign::Left, None, w, cx);
    field.update(cx, |f, _| f.line = Some((line, origin.x)));
}

pub(super) fn field(k: &Kit, w: &mut gpui::Window, cx: &mut App) -> (Button, String) {
    let field = w.use_keyed_state("tray-clipboard-field", cx, |_, cx| Field {
        focus: cx.focus_handle().tab_stop(true),
        q: Query::default(),
        line: None,
    });
    let state = field.read(cx);
    let empty = state.q.text.is_empty();
    let query = state.q.text.trim().to_lowercase();
    let key = field.clone();
    let pointer = field.clone();
    let canvas_input = field.clone();
    let accent = k.accent;
    let mut body = row()
        .id("tray-search")
        .flex_1()
        .min_w_0()
        .h(ui(40.))
        .rounded_full()
        .px(ui(12.))
        .gap(ui(7.))
        .bg(k.face)
        .shadow(k.shadow(true))
        .track_focus(&state.focus)
        .cursor(CursorStyle::IBeam)
        .when(state.focus.is_focused(w), |b| {
            b.border_1().border_color(accent)
        })
        .on_mouse_down(MouseButton::Left, move |ev, w, cx| {
            let focus = pointer.read(cx).focus.clone();
            w.focus(&focus, cx);
            pointer.update(cx, |f, cx| {
                if f.q.marked.is_none() {
                    f.q.cursor = f.index(ev.position.x);
                    if !ev.modifiers.shift {
                        f.q.start = f.q.cursor
                    }
                    w.notify_text_selection_changed(&f.focus);
                    cx.notify();
                }
            });
        })
        .on_key_down(move |ev, w, cx| {
            key.update(cx, |f, cx| {
                if f.q.edit(ev) {
                    w.prevent_default();
                    cx.stop_propagation();
                    if matches!(ev.keystroke.key.as_str(), "delete" | "backspace") {
                        w.notify_text_input_changed(&f.focus);
                    } else {
                        w.notify_text_selection_changed(&f.focus);
                    }
                    cx.notify();
                }
            });
        })
        .child(k.icon("search", 17.).text_color(k.sub))
        .child(
            div()
                .min_w_0()
                .flex_1()
                .overflow_hidden()
                .h(ui(21.))
                .text_color(if empty { k.sub } else { k.ink })
                .text_size(ui(14.))
                .child(
                    canvas(
                        |_, _, _| (),
                        move |b, _, w, cx| paint(&canvas_input, b, accent, w, cx),
                    )
                    .size_full(),
                ),
        );
    if !empty {
        body = body.child(
            row()
                .id("tray-search-clear")
                .cursor_pointer()
                .size(ui(23.))
                .justify_center()
                .rounded_full()
                .hover(|s| s.bg(k.pad))
                .child(k.icon("x", 15.).text_color(k.sub))
                .on_click(move |_, w, cx| {
                    let focus = field.read(cx).focus.clone();
                    w.focus(&focus, cx);
                    field.update(cx, |f, cx| {
                        f.q = Query::default();
                        w.notify_text_input_changed(&f.focus);
                        cx.notify();
                    });
                }),
        );
    }
    (body, query)
}

#[cfg(test)]
mod tests {
    use super::{Query, bytes, utf16};
    #[test]
    fn native_marking_replaces_composition_and_keeps_surrogates_whole() {
        let mut q = Query::default();
        q.replace(None, "𠀀", false, None);
        q.replace(None, "ping", true, Some(4..4));
        assert_eq!(utf16(&q.text, q.marked.clone().unwrap()), 2..6);
        q.replace(None, "屏", false, None);
        assert_eq!(q.text, "𠀀屏");
        assert_eq!(bytes(&q.text, 1..2), 0..4);
        q.replace(Some(0..2), "竖", false, None);
        assert_eq!(q.text, "竖屏");
        assert!(q.marked.is_none());
    }
    #[test]
    fn query_is_single_line_and_bounded() {
        let mut q = Query::default();
        q.replace(None, &"屏\n".repeat(160), false, None);
        assert_eq!(q.text.chars().count(), 128);
        assert!(!q.text.contains('\n'));
    }
}
