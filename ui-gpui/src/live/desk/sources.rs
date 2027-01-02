//! Window-local pop-up for the workbench, display inspector and quick panel.
//! Only a completed choice emits an existing host action. The check always
//! follows the host snapshot, including while a switch is awaiting an ack.
use super::*;
use crate::{gesture, layout, panel::V27Route};
use std::rc::Rc;

const PAD: f32 = 7.;
const ITEM: f32 = 35.;
// Keep adjacent hit targets distinct after fractional DPI rounding.
const ITEM_GAP: f32 = 1.;
const GAP: f32 = 6.;
const TRAY_HEADING: f32 = 30.;
const TRAY_ITEM: f32 = 40.;

#[derive(Clone, Default)]
pub(crate) struct SourcePicker(Rc<RefCell<Picker>>);

#[derive(Default)]
struct Picker {
    // Painted bounds include the scroll mask. A release must hit a visible row.
    targets: HashMap<String, Bounds<Pixels>>,
    menu: Option<Menu>,
}

#[derive(Copy, Clone, PartialEq)]
enum Press {
    Trigger,
    Row(usize),
}

struct Menu {
    trigger: String,
    anchor: Bounds<Pixels>,
    viewport: Size<Pixels>,
    items: Rc<[V27Route]>,
    preferred_width: f32,
    epoch: u64,
    present: bool,
    hot: usize,
    press: Option<Press>,
    scroll: ScrollHandle,
}

impl Menu {
    fn valid(&self) -> bool {
        self.epoch == gesture::epoch()
    }

    fn move_to(&mut self, key: &str) {
        let len = self.items.len();
        let forward = matches!(key, "down" | "home");
        let start = match key {
            "home" => len - 1,
            "end" => 0,
            _ => self.hot,
        };
        for step in 1..=len {
            let i = (start + if forward { step } else { len - step }) % len;
            let item = &self.items[i];
            if item.action.is_some() || item.active {
                self.hot = i;
                self.scroll.scroll_to_item(i);
                break;
            }
        }
    }

    fn hit(&self, targets: &HashMap<String, Bounds<Pixels>>, p: Point<Pixels>) -> Option<usize> {
        self.items.iter().position(|item| {
            targets
                .get(&format!("desk-{}", item.id))
                .is_some_and(|rect| rect.contains(&p))
        })
    }
}

impl SourcePicker {
    pub(crate) fn begin(&self) {
        let mut picker = self.0.borrow_mut();
        picker.targets.clear();
        if let Some(menu) = &mut picker.menu {
            menu.present = false;
        }
    }

    pub(crate) fn dismiss(&self) -> bool {
        self.0.borrow_mut().menu.take().is_some()
    }

    #[cfg(feature = "snapshots")]
    pub(crate) fn test_target(&self, id: &str) -> Option<Bounds<Pixels>> {
        self.0.borrow().targets.get(id).copied()
    }

    fn measure(&self, id: String) -> impl IntoElement + use<> {
        let picker = self.clone();
        canvas(
            |_, _, _| (),
            move |bounds, _, w, _| {
                let clip = bounds.intersect(&w.content_mask().bounds);
                let mut state = picker.0.borrow_mut();
                if state
                    .menu
                    .as_ref()
                    .is_some_and(|m| m.trigger == id && m.anchor != clip)
                {
                    state.menu = None;
                    w.request_animation_frame();
                }
                state.targets.insert(id, clip);
            },
        )
        .absolute()
        .inset_0()
        .size_full()
    }

    fn open(
        &self,
        trigger: &str,
        routes: Rc<[V27Route]>,
        pointer: bool,
        bounds: (f32, f32),
        w: &mut Window,
    ) {
        let mut picker = self.0.borrow_mut();
        let Some(&anchor) = picker.targets.get(trigger) else {
            return;
        };
        let hot = routes
            .iter()
            .position(|r| r.active)
            .or_else(|| routes.iter().position(|r| r.action.is_some()))
            .unwrap_or(0);
        let scroll = ScrollHandle::new();
        scroll.scroll_to_item(hot);
        picker.menu = Some(Menu {
            trigger: trigger.to_owned(),
            anchor,
            preferred_width: menu_width(&routes, w, bounds.0, bounds.1),
            items: routes,
            hot,
            scroll,
            viewport: w.viewport_size(),
            epoch: gesture::epoch(),
            present: true,
            press: pointer.then_some(Press::Trigger),
        });
        w.refresh();
    }

    // Reconcile by screen and complete port identity on every render, never
    // by row number. A hot-plug or capability change invalidates a held press.
    fn reconcile(&self, id: &str, routes: &[V27Route]) -> bool {
        let mut picker = self.0.borrow_mut();
        if let Some(m) = &mut picker.menu
            && m.trigger == id
        {
            m.present = m.valid() && m.items.as_ref() == routes;
            return m.present;
        }
        false
    }

    fn commit(&self, index: usize) {
        if let Some(menu) = self.0.borrow_mut().menu.take()
            && menu.valid()
            && menu.present
            && let Some(action) = menu.items.get(index).and_then(|item| item.action)
        {
            dispatch(action);
        }
    }

    pub(crate) fn key(&self, e: &KeyDownEvent) -> bool {
        let key = e.keystroke.key.as_str();
        let md = e.keystroke.modifiers;
        if md.control || md.platform || md.alt {
            return false;
        }
        let mut picker = self.0.borrow_mut();
        let Some(m) = &mut picker.menu else {
            return false;
        };
        match key {
            "up" | "down" | "home" | "end" => m.move_to(key),
            "enter" | "space" | " " => {
                if e.is_held {
                    return true;
                }
                let i = m.hot;
                drop(picker);
                self.commit(i);
            }
            "escape" | "tab" => picker.menu = None,
            _ => return false,
        }
        true
    }

    fn pointer(&self, p: Point<Pixels>, down: bool, release: bool, w: &mut Window) {
        let mut picker = self.0.borrow_mut();
        let Picker { targets, menu } = &mut *picker;
        let Some(m) = menu else {
            return;
        };
        let hit = m.hit(targets, p);
        if let Some(i) = hit
            && m.hot != i
        {
            m.hot = i;
            w.refresh();
        }
        if down {
            if let Some(i) = hit {
                m.press = Some(Press::Row(i));
            } else {
                picker.menu = None;
                w.refresh();
            }
        } else if release && let Some(press) = m.press.take() {
            // A simple click leaves the list open. Holding and dragging across
            // the menu commits once, only at the actual release position.
            if press == Press::Trigger && m.anchor.contains(&p) {
                return;
            }
            if let Some(i) = hit
                && (press == Press::Trigger || press == Press::Row(i))
            {
                drop(picker);
                self.commit(i);
            } else {
                picker.menu = None;
            }
            w.refresh();
        }
    }
}

struct Placement {
    x: f32,
    top: f32,
    width: f32,
    height: f32,
}

// Measure once on open with the platform font. A long host can use more
// space than the closed control, without widening the table or moving a row.
fn menu_width(routes: &[V27Route], w: &Window, min_width: f32, max_width: f32) -> f32 {
    let scale = layout::scale(w);
    let mut style = w.text_style();
    style.font_family = crate::scene::UI_FONT.into();
    style.font_weight = FontWeight::SEMIBOLD;
    let measure = |text: &str, size: f32| {
        text.lines()
            .map(|line| {
                let run = style.to_run(line.len());
                let shaped = w.text_system().shape_line(
                    line.to_owned().into(),
                    px(size * scale),
                    &[run],
                    None,
                );
                f32::from(shaped.width) / scale
            })
            .fold(0., f32::max)
    };
    // Card padding, row insets, checkmark, gaps and rounding allowance.
    let chrome = 2. * PAD + 9. + 12. + 16. + 2. * 8. + 4.;
    routes
        .iter()
        .map(|r| chrome + measure(&r.host, 13.) + measure(&r.label, 12.))
        .fold(min_width, f32::max)
        .ceil()
        .min(max_width.max(min_width))
}

fn place(
    anchor: Bounds<Pixels>,
    viewport: Size<Pixels>,
    scale: f32,
    rows: usize,
    preferred_width: f32,
    tray: bool,
) -> Placement {
    let vw = f32::from(viewport.width) / scale;
    let vh = f32::from(viewport.height) / scale;
    let width = (f32::from(anchor.size.width) / scale)
        .max(preferred_width)
        .min((vw - 20.).max(1.));
    let x =
        (f32::from(anchor.center().x) / scale - width / 2.).clamp(10., (vw - width - 10.).max(10.));
    let row_height = if tray { TRAY_ITEM } else { ITEM };
    let chrome = 2. * PAD + if tray { TRAY_HEADING } else { 0. };
    let need = rows as f32 * row_height + rows.saturating_sub(1) as f32 * ITEM_GAP + chrome;
    let below = f32::from(anchor.bottom()) / scale + GAP;
    let above = f32::from(anchor.top()) / scale - GAP;
    let room = vh - 10. - below;
    let up = need > room && above - 48. > room;
    let height = need.min(if up { above - 48. } else { room }.max(row_height + chrome));
    Placement {
        x,
        top: if up { above - height } else { below },
        width,
        height,
    }
}

impl ScreenRow {
    // Normalize only the pop-up projection, shared by the workbench and display
    // manager. The tray projects the same check state in quick_panels.
    pub(super) fn picker_routes(&self) -> Option<Rc<[V27Route]>> {
        let V27Routes::Switch(routes) = &self.card.routes else {
            return None;
        };
        if self.card.asleep
            || routes.is_empty()
            || (routes.len() == 1 && routes[0].action.is_none() && !self.pending)
        {
            return None;
        }
        let mut items: Rc<[V27Route]> = routes.as_slice().into();
        // A merged display can have two provisional active reports. Until
        // the user resolves the conflict, neither is an authoritative check.
        if self.needs_choice {
            for item in Rc::make_mut(&mut items) {
                item.active = false;
            }
        }
        Some(items)
    }
}

impl Kit {
    pub(crate) fn tray_source_trigger(
        &self,
        id: String,
        button: Button,
        routes: &[V27Route],
    ) -> Button {
        let picker = &self.gestures.sources;
        let expanded = picker.reconcile(&id, routes);
        let hover = self.surface(Finish::Pressed);
        let base = if expanded {
            self.surface(Finish::Highlight)
        } else {
            self.surface(Finish::Control)
        };
        let button = button
            .relative()
            .border_1()
            .border_color(if expanded { self.jade } else { rgba(0) })
            .when_else(
                self.liquid(),
                |b| self.button_plate(&id, b, base, 8., false),
                |b| b.bg(base),
            )
            .child(picker.measure(id.clone()));
        self.bind_picker(button, id, routes.into(), (243., 306.), expanded, hover)
    }

    fn bind_picker(
        &self,
        button: Button,
        id: String,
        items: Rc<[V27Route]>,
        bounds: (f32, f32),
        expanded: bool,
        hover: Hsla,
    ) -> Button {
        let picker = &self.gestures.sources;
        let accent = self.accent;
        let (mouse, keys) = (picker.clone(), picker.clone());
        let (key_id, key_items) = (id.clone(), items.clone());
        button
            .focusable()
            .tab_stop(true)
            .cursor_pointer()
            .focus_visible(move |s| s.border_color(accent))
            .when_else(
                self.m.soft,
                |b| self.pressable(b, expanded),
                |b| b.when(!self.liquid(), |b| b.hover(move |s| s.bg(hover))),
            )
            .on_mouse_down(MouseButton::Left, move |_, w, _| {
                mouse.open(&id, items.clone(), true, bounds, w);
            })
            .on_key_down(move |e, w, cx| {
                if matches!(
                    e.keystroke.key.as_str(),
                    "enter" | "space" | " " | "up" | "down"
                ) {
                    if e.keystroke.modifiers.modified() {
                        return;
                    }
                    if !e.is_held {
                        keys.open(&key_id, key_items.clone(), false, bounds, w);
                    }
                    w.prevent_default();
                    cx.stop_propagation();
                }
            })
    }

    pub(super) fn inspector_picker_trigger(
        &self,
        id: String,
        label: String,
        items: Rc<[V27Route]>,
        width_bounds: (f32, f32),
        pending: bool,
        disabled: bool,
    ) -> Button {
        let picker = &self.gestures.sources;
        let interactive = !pending && !disabled;
        let expanded = interactive && picker.reconcile(&id, &items);
        let accent = self.accent;
        let hover = self.surface(Finish::Pressed);
        let material = if expanded && self.m.soft {
            self.surface(Finish::Highlight)
        } else if expanded {
            hover
        } else {
            self.surface(Finish::Control)
        };
        let display_label = if pending {
            "切换中…".to_owned()
        } else {
            label
        };
        let button = row()
            .id(SharedString::from(id.clone()))
            .relative()
            .flex_none()
            .min_w_0()
            .max_w(ui(196.))
            .h(ui(28.))
            .rounded(ui(14.))
            .px(ui(10.))
            .gap(ui(5.))
            .border_1()
            .border_color(if expanded {
                self.jade
            } else if self.liquid() {
                self.line.opacity(0.38)
            } else {
                self.line
            })
            .when_else(
                self.liquid() && interactive,
                |b| self.plate(&id, b, material),
                |b| b.bg(material),
            )
            .child(
                txt(display_label, 12.5)
                    .font_weight(FontWeight::MEDIUM)
                    .min_w_0()
                    .truncate()
                    .text_color(if pending {
                        accent
                    } else if disabled {
                        self.sub
                    } else {
                        self.ink
                    }),
            )
            .child(
                icon(if pending { "reset" } else { "chevron-down" }, 11.)
                    .flex_none()
                    .text_color(if pending { accent } else { self.sub }),
            )
            .child(picker.measure(id.clone()));
        if !interactive {
            return button;
        }
        self.bind_picker(button, id, items, width_bounds, expanded, hover)
    }

    pub(super) fn source_trigger(&self, r: &ScreenRow, items: Rc<[V27Route]>) -> Button {
        let id = format!("desk-trigger-{}", r.card.id);
        let pending = r.pending;
        let picker = &self.gestures.sources;
        let expanded = !pending && picker.reconcile(&id, &items);
        let active = items.iter().find(|item| item.active);
        let (host, port) = if pending {
            ("正在切换…", "")
        } else if let Some(item) = active {
            (item.host.as_str(), item.label.as_str())
        } else {
            ("选择当前输入", "")
        };
        let indicator = if pending { self.accent } else { self.ink };
        let hover = self.surface(Finish::Pressed);
        let material = if expanded && self.m.soft {
            self.surface(Finish::Highlight)
        } else if expanded {
            hover
        } else {
            self.surface(Finish::Control)
        };
        let button = row()
            .id(SharedString::from(id.clone()))
            .relative()
            .w_full()
            .h(ui(38.))
            .flex_none()
            .rounded(ui(11.))
            .pl(ui(12.))
            .pr(ui(10.))
            .gap(ui(8.))
            .border_1()
            .border_color(if expanded {
                self.jade
            } else if self.liquid() {
                self.line.opacity(0.7)
            } else {
                self.line
            })
            .when(!self.m.soft && !self.liquid(), |d| {
                d.shadow(vec![shade(2., 6., 0x14202b1c)])
            })
            .when_else(
                self.liquid() && !pending,
                |b| self.button_plate(&id, b, material, 11., false),
                |b| b.bg(material),
            )
            .child(
                txt(host.to_owned(), 13.)
                    .font_weight(FontWeight::MEDIUM)
                    .flex_1()
                    .min_w_0()
                    .whitespace_normal()
                    .line_height(ui(15.))
                    .line_clamp(2)
                    .text_ellipsis(),
            )
            .when(!port.is_empty(), |d| {
                d.child(
                    txt(port.to_owned(), 12.5)
                        .max_w(relative(0.43))
                        .min_w_0()
                        .truncate()
                        .text_color(self.sub),
                )
            })
            .child(icon(if pending { "reset" } else { "chevron-down" }, 15.).text_color(indicator))
            .child(picker.measure(id.clone()));
        if pending {
            return button;
        }
        self.bind_picker(button, id, items, (312., 440.), expanded, hover)
    }

    pub(crate) fn source_overlay(&self, w: &Window, tray: bool) -> Option<Stateful<Div>> {
        let picker = &self.gestures.sources;
        let mut state = picker.0.borrow_mut();
        let m = state.menu.as_ref()?;
        if !m.present || !m.valid() || m.viewport != w.viewport_size() || self.m.modal != 0 {
            state.menu = None;
            return None;
        }
        let pos = place(
            m.anchor,
            m.viewport,
            layout::scale(w),
            m.items.len(),
            m.preferred_width,
            tray,
        );
        let mut list = col()
            .id("desk-source-options")
            .gap(ui(ITEM_GAP))
            .w_full()
            .min_h_0()
            .overflow_y_scroll()
            .track_scroll(&m.scroll);
        for (i, item) in m.items.iter().enumerate() {
            let id = format!("desk-{}", item.id);
            let enabled = item.active || item.action.is_some();
            let ink = if enabled { self.ink } else { self.sub };
            list = list.child(
                row()
                    .id(SharedString::from(id.clone()))
                    .relative()
                    .w_full()
                    .min_h(ui(if tray { TRAY_ITEM } else { ITEM }))
                    .py(ui(1.))
                    .flex_none()
                    .rounded(ui(14.))
                    .pl(ui(9.))
                    .pr(ui(12.))
                    .gap(ui(8.))
                    .text_color(ink)
                    .when(enabled, |d| d.cursor_pointer())
                    .when(m.hot == i && enabled, |d| {
                        d.bg(self.surface(Finish::Highlight))
                            .shadow(self.shadow(true))
                    })
                    .child(div().w(ui(16.)).flex_none().when_else(
                        tray,
                        |d| {
                            let symbol = if item.host.is_empty() {
                                "link"
                            } else if item.host.contains("MacBook") {
                                "laptop"
                            } else {
                                "monitor"
                            };
                            d.child(icon(symbol, 16.).text_color(ink))
                        },
                        |d| {
                            d.when(item.active, |d| {
                                d.child(icon("check", 15.).text_color(self.accent))
                            })
                        },
                    ))
                    .child(
                        txt(item.host.clone(), 13.)
                            .flex_1()
                            .min_w_0()
                            .font_weight(if item.active {
                                FontWeight::SEMIBOLD
                            } else {
                                FontWeight::MEDIUM
                            })
                            .whitespace_normal()
                            .when(tray, |d| d.line_clamp(2).text_ellipsis())
                            .line_height(ui(16.)),
                    )
                    .when(!item.label.is_empty(), |d| {
                        d.child(
                            txt(item.label.clone(), if tray { 13. } else { 12. })
                                .flex_none()
                                .when(tray, |d| {
                                    d.max_w(ui(86.))
                                        .truncate()
                                        .font_weight(FontWeight::SEMIBOLD)
                                })
                                .text_color(if item.active { self.ink } else { self.sub }),
                        )
                    })
                    .when(tray, |d| {
                        d.child(div().w(ui(16.)).flex_none().when(item.active, |d| {
                            d.child(icon("check", 15.).text_color(self.accent))
                        }))
                    })
                    .child(picker.measure(id)),
            );
        }
        let card = col()
            .absolute()
            .left(ui(pos.x))
            .top(ui(pos.top))
            .w(ui(pos.width))
            .h(ui(pos.height))
            .p(ui(PAD))
            .rounded(ui(21.))
            .bg(self.surface(Finish::Popover))
            .shadow(self.floating())
            .when(tray, |d| {
                d.child(
                    row()
                        .flex_none()
                        .h(ui(TRAY_HEADING))
                        .pl(ui(10.))
                        .child(txt("信号源", 13.).text_color(self.sub)),
                )
            })
            .child(list);
        let outside = picker.clone();
        let (down, hover, up, cancel) = (
            picker.clone(),
            picker.clone(),
            picker.clone(),
            picker.clone(),
        );
        Some(
            div()
                .id("desk-source-shield")
                .absolute()
                .inset_0()
                .size_full()
                .occlude()
                .on_mouse_down(MouseButton::Left, move |e, w, cx| {
                    down.pointer(e.position, true, false, w);
                    w.prevent_default();
                    cx.stop_propagation();
                })
                .on_mouse_down(MouseButton::Right, move |_, w, cx| {
                    cancel.dismiss();
                    w.refresh();
                    cx.stop_propagation();
                })
                .on_mouse_up_out(MouseButton::Left, move |_, w, _| {
                    outside.dismiss();
                    w.refresh();
                })
                .on_mouse_move(move |e, w, _| hover.pointer(e.position, false, false, w))
                .on_mouse_up(MouseButton::Left, move |e, w, cx| {
                    up.pointer(e.position, false, true, w);
                    cx.stop_propagation();
                })
                .child(card),
        )
    }
}

#[cfg(test)]
mod tests {
    use super::{
        Bounds, Device, GAP, ITEM, ITEM_GAP, Menu, Op, PAD, Rc, ScrollHandle, SourcePicker,
        V27Route, gesture, place, point, px, size,
    };

    #[test]
    fn placement_respects_dpi_window_edges_and_title_bar() {
        for scale in [0.75, 0.85, 1.] {
            let logical = |x: f32| px(x * scale);
            let viewport = size(logical(960.), logical(570.));
            for (x, y, rows) in [(0., 90., 2), (660., 480., 4), (730., 290., 8)] {
                let anchor = Bounds {
                    origin: point(logical(x), logical(y)),
                    size: size(logical(210.), logical(38.)),
                };
                let p = place(anchor, viewport, scale, rows, 440., false);
                assert!(p.x >= 9.99 && p.x + p.width <= 950.01);
                assert!(p.top >= 47.99 && p.top + p.height <= 560.01);
                assert!(p.top + p.height <= y - GAP + 0.01 || p.top >= y + 38. + GAP - 0.01);
                if rows == 4 {
                    assert!(p.top < y);
                    assert_eq!(p.height, 2. * PAD + 4. * ITEM + 3. * ITEM_GAP);
                }
                if rows == 8 {
                    assert!(p.height < 8. * ITEM);
                }
            }
        }
    }

    #[test]
    fn tray_picker_stays_in_the_window_for_all_screen_rows() {
        for scale in [0.85, 1., 1.25] {
            let logical = |x: f32| px(x * scale);
            for (width, height) in [(348., 556.), (388., 620.)] {
                let viewport = size(logical(width), logical(height));
                for top in [84., 194., 304., height - 98.] {
                    let anchor = Bounds {
                        origin: point(logical(width - 172.), logical(top)),
                        size: size(logical(112.), logical(32.)),
                    };
                    for rows in [2, 8, 24] {
                        let p = place(anchor, viewport, scale, rows, 306., true);
                        assert!(p.x >= 9.99 && p.x + p.width <= width - 9.99);
                        assert!(p.top >= 47.99 && p.top + p.height <= height - 9.99);
                        assert!(
                            p.top + p.height <= top - GAP + 0.01 || p.top >= top + 32. + GAP - 0.01
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn compact_inspector_popover_fits_within_320pt_inspector_at_right_edge() {
        for scale in [0.75, 1., 1.25] {
            let logical = |x: f32| px(x * scale);
            for (vw, preferred_width) in [(1110., 168.), (1110., 216.), (320., 168.), (320., 216.)]
            {
                let viewport = size(logical(vw), logical(720.));
                let anchor = Bounds {
                    origin: point(logical(vw - 120.), logical(240.)),
                    size: size(logical(92.), logical(28.)),
                };
                let p = place(anchor, viewport, scale, 4, preferred_width, false);
                assert!(p.width <= 300.01 && p.width >= preferred_width - 0.01);
                assert!(p.x >= 9.99 && p.x + p.width <= vw - 9.99);
                assert!(p.top >= 47.99 && p.top + p.height <= 710.01);
                assert!(p.top + p.height <= 240. - GAP + 0.01 || p.top >= 268. + GAP - 0.01);
            }
        }
    }

    #[test]
    fn a_menu_never_reuses_an_index_after_hotplug_or_reordering() {
        let source = SourcePicker::default();
        let id = "desk-trigger-topo-2";
        let items: Rc<[V27Route]> = [1, 2, 3]
            .map(|n| V27Route {
                id: format!("route-topo-2-{n}"),
                host: "Win".into(),
                label: format!("HDMI {n}"),
                action: (n != 2).then_some(Device(Op::Setting(n, "layout.topo.activate", 1))),
                active: false,
            })
            .into();
        let mut menu = Menu {
            trigger: id.to_owned(),
            anchor: Default::default(),
            viewport: Default::default(),
            preferred_width: 312.,
            items: items.clone(),
            epoch: gesture::epoch(),
            present: true,
            hot: 0,
            press: None,
            scroll: ScrollHandle::new(),
        };
        menu.move_to("down");
        assert_eq!(menu.hot, 2);
        menu.move_to("up");
        assert_eq!(menu.hot, 0);
        source.0.borrow_mut().menu = Some(menu);
        source.begin();
        assert!(source.reconcile(id, &items));
        let mut changed = items.to_vec();
        changed.swap(0, 2);
        assert!(!source.reconcile(id, &changed));
        gesture::cancel();
        assert!(!source.reconcile(id, &items));
    }
}
