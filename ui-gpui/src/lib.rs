//! G2 preview. Host commands cross a bounded queue and never reenter GPUI.
use gpui::{prelude::*, *};
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use std::{sync::OnceLock, time::Instant};
mod center;
mod icons;
mod kit;
mod model;
mod panel;
mod scene;
use model::{Action, Model};
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Message {
    Host(u32, u32),
    Ui(Action),
}
fn dispatch(a: Action) {
    if let Action::Window(code) = a {
        md_request(code, 0);
    } else if let Some(tx) = TX.get() {
        let _ = tx.try_send(Message::Ui(a));
    }
}
use scene::Surface;

pub const PANEL: u32 = 1;
pub const CENTER: u32 = 2;
pub const HUD: u32 = 3;
pub const RULERS: u32 = 4;
pub const NOTICE: u32 = 16;
const CLEAR: u32 = 5;
const QUIT: u32 = 6;
const HIDE_PANEL: u32 = 7;
const HIDE_HUD: u32 = 8;
const HIDE_RULERS: u32 = 9;
const SNAPSHOT: u32 = 10;
const BRIGHTNESS: u32 = 11;
type Event = extern "C" fn(u32, usize, u32);
static TX: OnceLock<async_channel::Sender<Message>> = OnceLock::new();

#[unsafe(no_mangle)]
pub extern "C" fn md_request(code: u32, value: u32) -> bool {
    ((1..=15).contains(&code) || code == NOTICE || code == 17 || code == 18 || code == 19)
        && TX
            .get()
            .is_some_and(|tx| tx.try_send(Message::Host(code, value)).is_ok())
}

// Input is synchronously copied from the AppKit text field.
/// # Safety
/// The host provides len readable bytes for this call only.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_name(i: u32, data: *const u8, len: usize) {
    if data.is_null() || len == 0 || len > 64 || i >= 5 {
        return;
    }
    let mut name = [0; 64];
    name[..len].copy_from_slice(unsafe { std::slice::from_raw_parts(data, len) });
    dispatch(Action::Rename(i as usize, name));
}

fn native(window: &Window) -> usize {
    match HasWindowHandle::window_handle(window).map(|h| h.as_raw()) {
        Ok(RawWindowHandle::AppKit(h)) => h.ns_view.as_ptr() as usize,
        Ok(RawWindowHandle::Win32(h)) => h.hwnd.get() as usize,
        _ => 0,
    }
}

struct Opened {
    role: u32,
    handle: WindowHandle<Surface>,
}
fn close_matching(windows: &mut Vec<Opened>, role: u32, cx: &mut App) {
    windows.retain(|w| {
        if role != 0 && w.role != role {
            return true;
        }
        let _ = w.handle.update(cx, |_, win, _| win.remove_window());
        false
    })
}

#[cfg(feature = "snapshots")]
fn snapshot(index: u32, windows: &[Opened], cx: &mut App) {
    let Some(path) = std::env::var_os("MIDISPLAY_G2_SNAPSHOTS") else {
        return;
    };
    for (i, w) in windows.iter().enumerate() {
        let prefix = if index == 0 {
            String::new()
        } else {
            format!("{index}-")
        };
        let file = std::path::Path::new(&path).join(format!("{prefix}{}-{}.png", w.role, i));
        let _ = cx.update_window(w.handle.into(), |_, win, cx| {
            win.refresh();
            win.draw(cx).clear(cx);
            match win.render_to_image() {
                Ok(img) => {
                    if let Err(e) = img.save(file) {
                        eprintln!("capture {e}")
                    }
                }
                Err(e) => eprintln!("render_to_image {e}"),
            }
        });
    }
}

fn options(role: u32, display: &dyn PlatformDisplay) -> WindowOptions {
    let safe = display.visible_bounds();
    let mut rect = match role {
        RULERS => display.bounds(),
        NOTICE => Bounds::centered_at(
            point(safe.right() - px(198.), safe.top() + px(65.)),
            size(px(374.), px(100.)),
        ),
        HUD => Bounds::centered_at(
            point(safe.center().x, safe.bottom() - px(108.)),
            size(px(342.), px(90.)),
        ),
        PANEL => Bounds::centered_at(
            safe.center(),
            size(
                px(388.).min(safe.size.width),
                px(620.).min(safe.size.height),
            ),
        ),
        _ => Bounds::centered_at(
            safe.center(),
            size(
                px(1110.).min(safe.size.width),
                px(if cfg!(target_os = "macos") {
                    776.
                } else {
                    744.
                })
                .min(safe.size.height),
            ),
        ),
    };
    // AppKit rounds opposite sides independently for half-point origins.
    rect.origin.x = rect.origin.x.floor();
    rect.origin.y = rect.origin.y.floor();
    WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(rect)),
        display_id: Some(display.id()),
        titlebar: (role == CENTER).then(|| TitlebarOptions {
            appears_transparent: cfg!(target_os = "macos"),
            traffic_light_position: cfg!(target_os = "macos").then(|| point(px(22.), px(18.))),
            ..Default::default()
        }),
        kind: if role == CENTER {
            WindowKind::Normal
        } else {
            WindowKind::PopUp
        },
        window_background: match role {
            CENTER => WindowBackgroundAppearance::Opaque,
            _ => WindowBackgroundAppearance::Transparent,
        },
        focus: false,
        show: false,
        is_resizable: role == CENTER,
        is_movable: role == CENTER,
        is_minimizable: role == CENTER,
        ..Default::default()
    }
}

/// Call exactly once on the main thread, before the host creates NSApplication.
/// The callback must remain valid until shutdown. Native handles are borrowed.
#[unsafe(no_mangle)]
pub extern "C" fn md_run(callback: Event) {
    let (tx, rx) = async_channel::bounded(64);
    if TX.set(tx).is_err() {
        return;
    }
    let app = gpui_platform::application().with_quit_mode(QuitMode::Explicit);
    app.on_reopen(|_| {
        md_request(CENTER, 0);
    });
    app.on_open_urls(|_| {
        md_request(CENTER, 0);
    });
    app.run(move |cx| {
        let active = std::rc::Rc::new(std::cell::Cell::new(0usize));
        let keyboard = active.clone();
        cx.intercept_keystrokes(move |e, w, cx| {
            let key = e.keystroke.key.as_str();
            if (20..=22).contains(&keyboard.get()) && key != "escape" {
                let md = e.keystroke.modifiers;
                let k = format!(
                    "{}{}{}{} {}",
                    if md.control { "⌃" } else { "" },
                    if md.alt { "⌥" } else { "" },
                    if md.shift { "⇧" } else { "" },
                    if md.platform { "⌘" } else { "" },
                    key.to_uppercase()
                );
                if k.len() <= 40 && e.keystroke.modifiers.modified() {
                    let mut bytes = [0; 40];
                    bytes[..k.len()].copy_from_slice(k.as_bytes());
                    dispatch(Action::Shortcut(keyboard.get() - 20, bytes));
                }
                cx.stop_propagation();
                return;
            }
            if keyboard.get() == 90 && matches!(key, "left" | "right" | "up" | "down") {
                let d = if e.keystroke.modifiers.shift { 10 } else { 1 };
                dispatch(Action::Step(if matches!(key, "up" | "right") {
                    d
                } else {
                    -d
                }));
                cx.stop_propagation();
                return;
            }
            if e.keystroke.key == "escape" {
                dispatch(Action::Modal(0));
                md_request(7, 0);
                md_request(9, 0);
            }
            if e.keystroke.key == "tab" {
                if e.keystroke.modifiers.shift {
                    w.focus_prev(cx)
                } else {
                    w.focus_next(cx)
                }
                cx.stop_propagation()
            }
        })
        .detach();
        cx.on_app_quit(move |_| {
            callback(101, 0, 0);
            async {}
        })
        .detach();
        cx.observe_displays(|_, _| {
            md_request(HIDE_RULERS, 0);
            md_request(HIDE_HUD, 0);
        })
        .detach();
        cx.spawn(async move |cx| {
            let mut windows: Vec<Opened> = vec![];
            let mut model = Model::default();
            while let Ok(msg) = rx.recv().await {
                let cmd = match msg {
                    Message::Host(code, _) if code < BRIGHTNESS || code == NOTICE || code == 17 => {
                        code
                    }
                    _ => {
                        let a = match msg {
                            Message::Ui(a) => a,
                            Message::Host(BRIGHTNESS, v) => Action::Light(v),
                            Message::Host(12, v) => Action::Page(v as usize),
                            Message::Host(13, v) => Action::Restore(v),
                            Message::Host(14, v) => Action::Tab(v as usize),
                            Message::Host(15, _) => Action::Dial,
                            Message::Host(18, v) => Action::Modal(v as usize),
                            Message::Host(19, v) => Action::Module(v as usize),
                            _ => continue,
                        };
                        let old = model;
                        let a = match a {
                            Action::Copy(i) if i < 4 => {
                                cx.update(|cx| {
                                    cx.write_to_clipboard(ClipboardItem::new_string(
                                        center::CLIPS[i].to_owned(),
                                    ))
                                });
                                Action::Toast("已复制")
                            }
                            other => other,
                        };
                        model.apply(a);
                        if let Action::Modal(30) = a {
                            let name = model.current().label();
                            let c = std::ffi::CString::new(name).unwrap();
                            callback(109, c.as_ptr() as usize, model.selected as u32);
                        }
                        if (old.modal == 90) != (model.modal == 90) {
                            callback(110, 0, (model.modal == 90) as u32);
                        }
                        if model.modal != old.modal {
                            active.set(model.modal);
                            callback(111, 0, model.modal as u32);
                        }
                        if matches!(
                            a,
                            Action::Volume(_)
                                | Action::ScreenLight(..)
                                | Action::Mute
                                | Action::Light(_)
                        ) && model.modal != 90
                            && model.on(9)
                            && old != model
                        {
                            md_request(HUD, 0);
                        }

                        if old.pending != model.pending
                            && let Action::BeginInput(i, h, quick) = a
                        {
                            cx.spawn(async move |cx| {
                                cx.background_executor()
                                    .timer(std::time::Duration::from_millis(750))
                                    .await;
                                dispatch(Action::ScreenInput(i, h));
                                if quick {
                                    dispatch(Action::Host(h))
                                }
                            })
                            .detach();
                        }
                        if !model.toast.is_empty() && old.toast != model.toast {
                            cx.spawn(async move |cx| {
                                cx.background_executor()
                                    .timer(std::time::Duration::from_millis(1850))
                                    .await;
                                dispatch(Action::Toast(""));
                            })
                            .detach();
                        }
                        if old.prefs() != model.prefs() {
                            callback(106, 0, model.prefs());
                        }
                        if old.tab != model.tab {
                            callback(108, 0, model.tab as u32);
                        }
                        if old.status != model.status {
                            callback(107, 0, model.status as u32);
                        }
                        cx.update(|cx| {
                            for item in &windows {
                                let _ = item.handle.update(cx, |s, _, cx| {
                                    s.model = model;
                                    cx.notify()
                                });
                            }
                        });
                        continue;
                    }
                };
                let start = Instant::now();
                if cmd == QUIT {
                    cx.update(|cx| {
                        close_matching(&mut windows, 0, cx);
                        cx.quit()
                    });
                    break;
                }
                if cmd == SNAPSHOT {
                    #[cfg(feature = "snapshots")]
                    if let Message::Host(_, index) = msg {
                        // Hidden gallery windows need a draw to start decoding newly visible images.
                        cx.update(|cx| {
                            for w in &windows {
                                let _ = cx.update_window(w.handle.into(), |_, win, cx| {
                                    win.refresh();
                                    win.draw(cx).clear(cx);
                                });
                            }
                        });
                        cx.background_executor()
                            .timer(std::time::Duration::from_millis(100))
                            .await;
                        cx.update(|cx| snapshot(index, &windows, cx));
                    }
                    callback(103, 0, 0);
                    continue;
                }
                let role = match cmd {
                    HIDE_PANEL => PANEL,
                    HIDE_HUD => HUD,
                    17 => NOTICE,
                    HIDE_RULERS => RULERS,
                    CLEAR => 0,
                    _ => cmd,
                };
                if matches!(cmd, CENTER | HUD | NOTICE)
                    && cx.update(|cx| {
                        windows.iter().any(|w| {
                            w.role == cmd
                                && w.handle
                                    .update(cx, |_, win, _| callback(cmd, native(win), 0))
                                    .is_ok()
                        })
                    })
                {
                    continue;
                }
                cx.update(|cx| close_matching(&mut windows, role, cx));
                if cmd >= CLEAR && cmd != NOTICE {
                    callback(102, 0, cmd);
                    continue;
                }
                let displays = cx.update(|cx| {
                    if role == RULERS {
                        cx.displays()
                    } else {
                        cx.primary_display().into_iter().collect()
                    }
                });
                for (index, display) in displays.iter().enumerate() {
                    let opts = options(role, display.as_ref());
                    let result = cx
                        .open_window(opts, move |w, cx| {
                            if role == CENTER {
                                w.set_window_title("MiDisplay · GPUI G2");
                            }
                            cx.new(|_| Surface {
                                role,
                                index,
                                model,
                                offset: 0.,
                            })
                        })
                        .await;
                    match result {
                        Ok(handle) => {
                            windows.push(Opened { role, handle });
                            cx.update(|cx| {
                                let _ = handle.update(cx, |_, w, _| {
                                    eprintln!(
                                        "draw role={role} index={index} scale={} cpu_us={}",
                                        w.scale_factor(),
                                        start.elapsed().as_micros()
                                    );
                                    callback(role, native(w), index as u32);
                                });
                            });
                        }
                        Err(e) => {
                            eprintln!("open {role}: {e}");
                            callback(104, 0, role);
                        }
                    }
                }
                callback(105, displays.len(), role);
            }
        })
        .detach();
        callback(100, 0, cx.displays().len() as u32);
    });
}

#[cfg(test)]
mod tests {
    use super::{BRIGHTNESS, CLEAR, Message, PANEL, QUIT, TX, md_request};

    #[test]
    fn abi_rejects_early_calls_invalid_commands_and_backpressure() {
        assert!(!md_request(PANEL, 0));
        let (tx, rx) = async_channel::bounded(1);
        TX.set(tx).unwrap();
        assert!(!md_request(0, 0));
        assert!(!md_request(20, 0));
        assert!(md_request(BRIGHTNESS, 63));
        assert!(!md_request(PANEL, 0));
        assert_eq!(rx.try_recv(), Ok(Message::Host(BRIGHTNESS, 63)));
        assert!(md_request(CLEAR, 0));
        assert_eq!(rx.try_recv(), Ok(Message::Host(CLEAR, 0)));
        drop(rx);
        assert!(!md_request(QUIT, 0));
    }
}
