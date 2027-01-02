//! MiDisplay desktop UI. Host commands cross a bounded queue and never reenter GPUI.
use gpui::{prelude::*, *};
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use std::{sync::OnceLock, time::Instant};
mod calibration;
mod center;
mod gallery;
mod gesture;
#[cfg(feature = "snapshots")]
pub mod glass_check;
mod icons;
pub(crate) mod ipc_adapter;
mod kit;
mod layout;
mod live;
mod material;
mod model;
mod motion;
mod panel;
mod scene;
use model::{Action, Model};
#[derive(Debug, PartialEq, Eq)]
enum Message {
    Snapshot(Box<live::Snapshot>),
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

// Window-level interception also works when the newly opened control center
// has no focused child. Native dialogs and shortcut recording take precedence.
fn inspector_keystroke(stroke: &Keystroke, w: &mut Window, cx: &mut App) -> bool {
    let mods = stroke.modifiers;
    let open = stroke.key == "2"
        && !mods.alt
        && !mods.shift
        && if cfg!(windows) {
            mods.control
        } else {
            mods.platform
        };
    let escape = stroke.key == "escape";
    let navigation = matches!(stroke.key.as_str(), "up" | "down" | "tab" | "home" | "end")
        && !mods.alt
        && !mods.platform
        && !mods.control;
    if !open && !escape && !navigation {
        return false;
    }
    let Some(view) = w.root::<Surface>().flatten() else {
        return false;
    };
    let surface = view.read(cx);
    if escape && surface.gestures.dismiss_popup() {
        w.refresh();
        return true;
    }
    if surface.role != CENTER {
        return false;
    }
    if surface.model.modal != 0 || surface.model.topo_menu.is_some() || live::has_overlay() {
        return false;
    }
    if navigation {
        let audio = surface.gestures.audio.clone();
        return audio.is_some_and(|f| f.key(stroke, w, cx));
    }
    if open {
        dispatch(Action::Page(1));
    } else if surface.model.page == 2 && live::is_dragging_arrangement() {
        dispatch(Action::Device(live::Op::Arrange(
            live::arrangement::Drag::Cancel,
        )));
    } else if surface.model.page == 7 && surface.model.audio_menu.is_some() {
        dispatch(Action::AudioMenu(None));
    } else if surface.model.page == 7 && surface.model.audio_settings {
        dispatch(Action::AudioSettings);
    } else if surface.model.page == 1 {
        dispatch(Action::ToggleInspector);
    } else {
        return false;
    }
    true
}

pub const PANEL: u32 = 1;
pub const CENTER: u32 = 2;
pub const HUD: u32 = 3;
const HUD_WIDTH: f32 = 356.;
const HUD_HEIGHT: f32 = 68.;
pub const RULERS: u32 = 4;
pub const NOTICE: u32 = 16;
const NOTICE_WIDTH: f32 = 347.;
const NOTICE_HEIGHT: f32 = 77.;
const CLEAR: u32 = 5;
const QUIT: u32 = 6;
const HIDE_PANEL: u32 = 7;
const HIDE_HUD: u32 = 8;
const HIDE_RULERS: u32 = 9;
const SNAPSHOT: u32 = 10;
const BRIGHTNESS: u32 = 11;
type Event = extern "C" fn(u32, usize, u32);
static TX: OnceLock<async_channel::Sender<Message>> = OnceLock::new();

pub(crate) fn ffi_guard<T>(fallback: T, f: impl FnOnce() -> T + std::panic::UnwindSafe) -> T {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)).unwrap_or(fallback)
}

fn parse_name(i: u32, bytes: &[u8]) -> Option<[u8; 64]> {
    if bytes.is_empty() || bytes.len() > 64 || i >= 5 || std::str::from_utf8(bytes).is_err() {
        return None;
    }
    let mut name = [0; 64];
    name[..bytes.len()].copy_from_slice(bytes);
    Some(name)
}

#[unsafe(no_mangle)]
pub extern "C" fn md_request(code: u32, value: u32) -> bool {
    ffi_guard(false, || {
        ((1..=15).contains(&code)
            || code == NOTICE
            || code == 17
            || code == 18
            || code == 19
            || matches!(code, 21 | 22))
            && TX
                .get()
                .is_some_and(|tx| tx.try_send(Message::Host(code, value)).is_ok())
    })
}

// Input is synchronously copied from the AppKit text field.
/// # Safety
/// The host provides len readable bytes for this call only.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_name(i: u32, data: *const u8, len: usize) {
    ffi_guard((), || {
        if data.is_null() || len == 0 || len > 64 || i >= 5 {
            return;
        }
        let bytes = unsafe { std::slice::from_raw_parts(data, len) };
        if let Some(name) = parse_name(i, bytes) {
            dispatch(Action::Rename(i as usize, name));
        }
    });
}

fn c_str_opt(ptr: *const std::ffi::c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    // SAFETY: Caller passes a valid NUL-terminated UTF-8 string or NULL for the duration of the FFI call.
    let s = unsafe { std::ffi::CStr::from_ptr(ptr) }.to_str().ok()?;
    let trimmed = s.trim();
    (!trimmed.is_empty()).then(|| trimmed.to_owned())
}

/// Starts the Phase 2 JSON-RPC 2.0 IPC client adapter (UDS on macOS, Named Pipe on Windows).
/// Passing NULL or empty `config_dir_utf8` uses the default OS storage paths (or `MIDISPLAY_CONFIG_DIR`).
///
/// # Safety
/// `config_dir_utf8` must be NULL or a valid NUL-terminated UTF-8 C string for the duration of this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_ipc_start(config_dir_utf8: *const std::ffi::c_char) -> bool {
    ffi_guard(false, || {
        let dir = c_str_opt(config_dir_utf8).map(std::path::PathBuf::from);
        ipc_adapter::start_global(dir, None)
    })
}

/// Starts the Phase 2 JSON-RPC 2.0 IPC client adapter with optional `config_dir` and explicit `endpoint` overrides.
///
/// # Safety
/// Both pointers must be NULL or valid NUL-terminated UTF-8 C strings for the duration of this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_ipc_start_with_endpoint(
    config_dir_utf8: *const std::ffi::c_char,
    endpoint_utf8: *const std::ffi::c_char,
) -> bool {
    ffi_guard(false, || {
        let dir = c_str_opt(config_dir_utf8).map(std::path::PathBuf::from);
        let endpoint = c_str_opt(endpoint_utf8);
        ipc_adapter::start_global(dir, endpoint)
    })
}

/// Submits a GPUI uplink command JSON payload (raw event 120 JSON or enriched by native interactive dialogs)
/// to the active IPC adapter. Copies bytes synchronously before returning.
///
/// # Safety
/// `json` must be readable for `len` bytes during this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn md_ipc_submit_command(json: *const u8, len: usize) -> bool {
    ffi_guard(false, || {
        if json.is_null() || len == 0 || len > 65_536 {
            return false;
        }
        let bytes = unsafe { std::slice::from_raw_parts(json, len) };
        ipc_adapter::submit_command_global(bytes)
    })
}

/// Persists GPUI appearance preferences bitmask (from event 106 / `Model::prefs()`) via `config.set`.
#[unsafe(no_mangle)]
pub extern "C" fn md_ipc_save_prefs(prefs_bits: u32) -> bool {
    ffi_guard(false, || ipc_adapter::save_prefs_global(prefs_bits))
}

/// Reports open GPUI window role bitmask (`1<<1` panel, `1<<2` center, `1<<3` hud, `1<<4` rulers, `1<<16` notice)
/// and active control-center page (`0..=11`, or `UINT32_MAX` when closed) via `ui.report_state`.
#[unsafe(no_mangle)]
pub extern "C" fn md_ipc_report_ui_state(open_windows_mask: u32, active_page: u32) {
    ffi_guard((), || {
        let page = (active_page < 12).then_some(active_page);
        ipc_adapter::report_ui_state_global(open_windows_mask, page);
    });
}

/// Requests graceful shutdown of the headless service engine (`daemon.stop`) via IPC.
#[unsafe(no_mangle)]
pub extern "C" fn md_ipc_request_daemon_stop() -> bool {
    ffi_guard(false, ipc_adapter::request_daemon_stop_global)
}

/// Returns `true` when the IPC adapter currently has a live connection to the service engine.
#[unsafe(no_mangle)]
pub extern "C" fn md_ipc_is_connected() -> bool {
    ffi_guard(false, ipc_adapter::is_connected)
}

/// Stops the IPC adapter session and background worker threads cleanly.
#[unsafe(no_mangle)]
pub extern "C" fn md_ipc_stop() {
    ffi_guard((), ipc_adapter::stop_global);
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
            return w.handle.update(cx, |_, _, _| ()).is_ok();
        }
        let _ = w.handle.update(cx, |_, win, _| win.remove_window());
        false
    })
}

fn live_open_windows_mask(windows: &mut Vec<Opened>, cx: &mut App) -> u32 {
    windows.retain(|w| w.handle.update(cx, |_, _, _| ()).is_ok());
    windows.iter().fold(0u32, |m, w| {
        if w.role < 32 { m | (1u32 << w.role) } else { m }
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

fn notice_window_bounds(safe: Bounds<Pixels>, is_windows: bool) -> Bounds<Pixels> {
    if is_windows {
        let width = px(NOTICE_WIDTH * layout::WINDOWS_UI_SCALE);
        Bounds {
            origin: point(safe.right() - width - px(20.), safe.top() + px(20.)),
            size: size(width, px(NOTICE_HEIGHT * layout::WINDOWS_UI_SCALE)),
        }
    } else {
        Bounds::centered_at(
            point(safe.right() - px(212.), safe.top() + px(77.)),
            size(px(423.), px(154.)),
        )
    }
}

fn hud_window_bounds(safe: Bounds<Pixels>, is_windows: bool) -> Bounds<Pixels> {
    Bounds::centered_at(
        point(safe.center().x, safe.bottom() - px(108.)),
        // Windows composites the whole popup backdrop, including shadow padding.
        if is_windows {
            size(
                px(HUD_WIDTH * layout::WINDOWS_UI_SCALE),
                px(HUD_HEIGHT * layout::WINDOWS_UI_SCALE),
            )
        } else {
            size(px(HUD_WIDTH + 76.), px(HUD_HEIGHT + 76.))
        },
    )
}

fn options(role: u32, display: &dyn PlatformDisplay) -> (WindowOptions, Pixels) {
    let safe = display.visible_bounds();
    #[cfg(windows)]
    let factor = layout::md_layout_scale(safe.size.width.into(), safe.size.height.into());
    #[cfg(not(windows))]
    let factor = 1.;
    let mut rect = match role {
        RULERS => display.bounds(),
        NOTICE => notice_window_bounds(safe, cfg!(windows)),
        HUD => hud_window_bounds(safe, cfg!(windows)),
        PANEL => Bounds::centered_at(
            safe.center(),
            size(
                px(layout::PANEL_WIDTH * factor).min(safe.size.width),
                px(layout::PANEL_HEIGHT * factor).min(safe.size.height),
            ),
        ),
        _ => Bounds::centered_at(
            safe.center(),
            size(
                px(1110. * factor).min(safe.size.width),
                px(if cfg!(target_os = "macos") {
                    776.
                } else {
                    744. * factor
                })
                .min(safe.size.height),
            ),
        ),
    };
    #[cfg(windows)]
    if role == PANEL {
        rect.origin = point(
            safe.right() - rect.size.width,
            safe.bottom() - rect.size.height,
        );
    }
    // AppKit rounds opposite sides independently for half-point origins.
    rect.origin.x = rect.origin.x.floor();
    rect.origin.y = rect.origin.y.floor();
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(rect)),
        // Windows converts the client minimum to physical pixels and adds
        // non-client borders. AppKit already enforces the Mac minimum.
        window_min_size: (cfg!(windows) && role == CENTER)
            .then(|| layout::center_minimum(safe.size, factor)),
        display_id: Some(display.id()),
        titlebar: (role == CENTER).then(|| TitlebarOptions {
            appears_transparent: cfg!(any(windows, target_os = "macos")),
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
        // Show these overlays only after the Windows host removes the frame
        // and sets their final position and size.
        show: cfg!(windows) && !matches!(role, HUD | NOTICE),
        is_resizable: role == CENTER,
        is_movable: role == CENTER,
        is_minimizable: role == CENTER,
        ..Default::default()
    };
    let rem = match role {
        CENTER => px(16. * factor),
        HUD | NOTICE if cfg!(windows) => px(16. * layout::WINDOWS_UI_SCALE),
        // The panel adapts to its actual client width, rulers use display coordinates.
        _ => px(16.),
    };
    (options, rem)
}

/// Call exactly once on the main thread, before the host creates NSApplication.
/// The callback must remain valid until shutdown. Native handles are borrowed.
#[unsafe(no_mangle)]
pub extern "C" fn md_run(callback: Event) {
    ffi_guard((), || {
        md_run_inner(callback);
    });
}

fn md_run_inner(callback: Event) {
    let (tx, rx) = async_channel::bounded(64);
    if TX.set(tx).is_err() {
        return;
    }
    let app = gpui_platform::application().with_quit_mode(QuitMode::Explicit);
    app.on_reopen(|_| {
        md_request(CENTER, 0);
    });
    app.on_open_urls(move |urls| {
        if cfg!(target_os = "macos") {
            for url in urls {
                if url.len() <= 8192 {
                    callback(122, url.as_ptr() as usize, url.len() as u32);
                }
            }
        }
        md_request(CENTER, 0);
    });
    app.run(move |cx| {
        #[cfg(any(not(target_os = "macos"), feature = "snapshots"))]
        cx.text_system()
            .add_fonts(vec![
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-400.ttf")),
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-500.ttf")),
                std::borrow::Cow::Borrowed(include_bytes!("../assets/fonts/NotoSansSC-600.ttf")),
            ])
            .expect("embedded Noto Sans SC");
        // Live hosts must not fall back to demo controls while the first snapshot
        // is still being produced or if the host rejects an oversized payload.
        #[cfg(not(feature = "snapshots"))]
        live::receive(live::Snapshot::default());
        let calibrating = std::rc::Rc::new(std::cell::Cell::new(false));
        let keys = calibrating.clone();
        let active = std::rc::Rc::new(std::cell::Cell::new(0usize));
        let keyboard = active.clone();
        cx.intercept_keystrokes(move |e, w, cx| {
            let key = e.keystroke.key.as_str();
            if keys.get() {
                match key {
                    "escape" => dispatch(Action::Cal(calibration::Op::Finish(false))),
                    "enter" => dispatch(Action::Cal(calibration::Op::Finish(true))),
                    "left" | "right" | "up" | "down" => {
                        let step = if e.keystroke.modifiers.shift { 100 } else { 10 };
                        dispatch(Action::Cal(calibration::Op::Nudge(
                            matches!(key, "left" | "right"),
                            if matches!(key, "left" | "up") {
                                -step
                            } else {
                                step
                            },
                        )));
                    }
                    _ => return,
                }
                cx.stop_propagation();
                return;
            }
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
            if key == "escape" {
                gesture::cancel();
            }
            if inspector_keystroke(&e.keystroke, w, cx) {
                cx.stop_propagation();
                return;
            }
            if key == "escape" {
                dispatch(Action::Modal(0));
                md_request(7, 0);
                md_request(9, 0);
            }
            if e.keystroke.key == "tab" {
                if let Some(view) = w.root::<Surface>().flatten()
                    && view.read(cx).gestures.dismiss_popup()
                {
                    w.refresh();
                }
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
            let identify_timer = std::rc::Rc::new(std::cell::Cell::new(0u64));
            let activity = std::rc::Rc::new(std::cell::Cell::new(Instant::now()));
            let session = std::rc::Rc::new(std::cell::Cell::new(0u64));
            while let Ok(msg) = rx.recv().await {
                let cmd = match msg {
                    Message::Host(code, _) if code < BRIGHTNESS || code == NOTICE || code == 17 => {
                        code
                    }
                    _ => {
                        let a = match msg {
                            Message::Snapshot(s) => {
                                live::receive(*s);
                                Action::Device(live::Op::Sync)
                            }
                            Message::Ui(a) => a,
                            Message::Host(BRIGHTNESS, v) => Action::Light(v),
                            Message::Host(12, v) => Action::Page(v as usize),
                            Message::Host(13, v) => Action::Restore(v),
                            Message::Host(14, v) => Action::Tab(v as usize),
                            Message::Host(15, _) => Action::Dial,
                            Message::Host(18, v) => Action::Modal(v as usize),
                            Message::Host(22, _) => {
                                Action::Device(live::Op::Setting(0, "tools", 0))
                            }
                            Message::Host(21, _) => Action::Device(live::Op::Options(0, None)),
                            Message::Host(19, v) => Action::Module(v as usize),
                            _ => continue,
                        };
                        let old = model;
                        if let Action::Cal(op) = a
                            && op != calibration::Op::Idle
                        {
                            activity.set(Instant::now());
                        }
                        if let Action::SaveName = a {
                            callback(113, 0, 0);
                            continue;
                        }
                        if let Action::Device(op) = a {
                            live::command(op, callback, cx, &mut model);
                        }
                        if matches!(
                            a,
                            Action::Modal(0)
                                | Action::Page(_)
                                | Action::ToggleInspector
                                | Action::AudioSettings
                                | Action::Mic(_)
                                | Action::Dial
                                | Action::AudioMatrix(_)
                                | Action::LayoutTab(_)
                                | Action::SettingsTab(_)
                                | Action::Tab(_)
                        ) {
                            gesture::cancel();
                        }
                        if matches!(a, Action::Modal(0)) {
                            live::command(live::Op::Cancel, callback, cx, &mut model);
                        }
                        model.apply(a);
                        if matches!(a, Action::Device(live::Op::Sync)) {
                            live::sync_preferences(&mut model);
                        }
                        if let Action::Switch(i @ (6 | 7 | 9)) = a
                            && live::enabled()
                        {
                            let op = match i {
                                6 => "pref.files",
                                7 => "pref.devices",
                                _ => "pref.hud",
                            };
                            live::command(
                                live::Op::Setting(0, op, u32::from(model.on(i))),
                                callback,
                                cx,
                                &mut model,
                            );
                        }
                        if let Some(op) = live::audio::update(a, &old, &mut model) {
                            live::command(op, callback, cx, &mut model);
                        }
                        if old.modal == 9 || model.modal == 9 {
                            let handle = identify_timer.clone();
                            let token = handle.get() + 1;
                            if old.modal != model.modal || matches!(a, Action::Identify(_)) {
                                handle.set(token);
                                if model.modal == 9 {
                                    cx.spawn(async move |cx| {
                                        cx.background_executor()
                                            .timer(std::time::Duration::from_secs(4))
                                            .await;
                                        if handle.get() == token {
                                            dispatch(Action::Modal(0));
                                        }
                                    })
                                    .detach();
                                }
                            }
                        }
                        if matches!(a, Action::Cal(calibration::Op::Release)) && old.cal.active {
                            callback(112, 0, u32::from(old.cal.changed()));
                        }
                        if old.cal.active && !model.cal.active {
                            md_request(HIDE_RULERS, 0);
                        }
                        if let Action::Modal(30) = a {
                            let target = if live::enabled() {
                                live::selected_name()
                            } else {
                                Some((model.current().label(), model.selected as u32))
                            };
                            if let Some((name, key)) = target {
                                let c =
                                    std::ffi::CString::new(name.as_str()).unwrap_or_else(|_| {
                                        std::ffi::CString::new(name.replace('\0', "")).unwrap()
                                    });
                                callback(109, c.as_ptr() as usize, key);
                                if cfg!(windows) {
                                    model.modal = 0;
                                }
                            } else {
                                model.modal = 0;
                            }
                        }
                        if matches!(old.modal, 90 | 9) != matches!(model.modal, 90 | 9) {
                            callback(110, 0, matches!(model.modal, 90 | 9) as u32);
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
                        if old.page != model.page {
                            #[cfg(target_os = "macos")]
                            callback(114, 0, model.page as u32);
                            ipc_adapter::report_active_page_global(model.page as u32);
                        }
                        if old.tab != model.tab {
                            callback(108, 0, model.tab as u32);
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
                if cmd == RULERS && live::enabled() {
                    if live::can_calibrate() {
                        dispatch(Action::Device(live::Op::Setting(0, "layout.start", 0)));
                    } else {
                        dispatch(Action::Toast("当前无法开始屏幕校准"));
                    }
                    continue;
                }
                if cmd == RULERS {
                    if model.cal.active {
                        continue;
                    }
                    if model.screens.iter().filter(|s| !s.off).count() < 2 {
                        dispatch(Action::Toast("至少需要两块活跃屏幕"));
                        continue;
                    }
                    if model.pending.iter().any(Option::is_some) {
                        dispatch(Action::Toast("请等待信号源切换完成"));
                        continue;
                    }
                    model.begin_calibration();
                    calibrating.set(true);
                    activity.set(Instant::now());
                    session.set(session.get() + 1);
                    let token = session.get();
                    let serial = session.clone();
                    let time = activity.clone();
                    let visible = calibrating.clone();
                    cx.spawn(async move |cx| {
                        let mut hidden = None;
                        while visible.get() && serial.get() == token {
                            cx.background_executor()
                                .timer(std::time::Duration::from_millis(200))
                                .await;
                            if !visible.get() || serial.get() != token {
                                break;
                            }
                            if time.get().elapsed().as_secs() >= 600 {
                                dispatch(Action::Cal(calibration::Op::Finish(false)));
                                break;
                            }
                            if time.get().elapsed().as_millis() >= 3200
                                && hidden != Some(time.get())
                            {
                                hidden = Some(time.get());
                                dispatch(Action::Cal(calibration::Op::Idle));
                            }
                        }
                    })
                    .detach();
                } else if matches!(cmd, HIDE_RULERS | CLEAR) && calibrating.replace(false) {
                    if model.cal.active {
                        model.apply(Action::Cal(calibration::Op::Finish(false)));
                    }
                    let message = model.toast;
                    model.toast = "";
                    dispatch(Action::Toast(message));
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
                let mask = cx.update(|cx| {
                    close_matching(&mut windows, role, cx);
                    if ipc_adapter::is_active() {
                        Some(live_open_windows_mask(&mut windows, cx))
                    } else {
                        None
                    }
                });
                if let Some(mask) = mask {
                    ipc_adapter::report_open_windows_mask_global(mask);
                }
                if cmd >= CLEAR && cmd != NOTICE {
                    callback(102, 0, cmd);
                    continue;
                }
                let displays = cx.update(|cx| {
                    if role == RULERS {
                        let mut physical = cx.displays();
                        physical.sort_by_key(|d| (d.bounds().left(), d.bounds().top()));
                        physical
                    } else {
                        cx.primary_display().into_iter().collect()
                    }
                });
                for (index, display) in displays.iter().enumerate() {
                    let (opts, rem) = options(role, display.as_ref());
                    let result = cx
                        .open_window(opts, move |w, cx| {
                            w.set_rem_size(rem);
                            if role == CENTER {
                                w.set_window_title(if live::enabled() {
                                    "MiDisplay"
                                } else {
                                    "MiDisplay · GPUI G2"
                                });
                            }
                            cx.new(|cx: &mut Context<Surface>| {
                                if matches!(role, CENTER | PANEL) {
                                    cx.observe_window_activation(w, |s, w, cx| {
                                        if !w.is_window_active() && s.gestures.dismiss_popup() {
                                            cx.notify();
                                        }
                                    })
                                    .detach();
                                }
                                Surface {
                                    role,
                                    index,
                                    model,
                                    gallery: Default::default(),
                                    motion: Default::default(),
                                    resize: Default::default(),
                                    gestures: Default::default(),
                                }
                            })
                        })
                        .await;
                    match result {
                        Ok(handle) => {
                            windows.push(Opened { role, handle });
                            let mask = cx.update(|cx| {
                                let _ = handle.update(cx, |_, w, _| {
                                    eprintln!(
                                        "draw role={role} index={index} scale={} cpu_us={}",
                                        w.scale_factor(),
                                        start.elapsed().as_micros()
                                    );
                                    callback(role, native(w), index as u32);
                                });
                                if ipc_adapter::is_active() {
                                    Some(live_open_windows_mask(&mut windows, cx))
                                } else {
                                    None
                                }
                            });
                            if let Some(mask) = mask {
                                ipc_adapter::report_ui_state_global(mask, Some(model.page as u32));
                            }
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
        ipc_adapter::notify_gpui_ready();
        callback(100, 0, cx.displays().len() as u32);
    });
}

#[cfg(test)]
mod tests {
    use super::{
        BRIGHTNESS, CLEAR, HUD_HEIGHT, HUD_WIDTH, Message, NOTICE_HEIGHT, NOTICE_WIDTH, PANEL,
        QUIT, TX, center::HUD_LABEL_MAX_WIDTH, ffi_guard, hud_window_bounds, md_name, md_request,
        notice_window_bounds, parse_name,
    };
    use gpui::{Bounds, point, px, size};

    #[test]
    fn hud_window_bounds_and_geometry_constants_match_contract() {
        assert_eq!(HUD_WIDTH, 356.);
        assert_eq!(HUD_HEIGHT, 68.);
        assert_eq!(HUD_WIDTH + 76., 432.);
        assert_eq!(HUD_HEIGHT + 76., 144.);
        assert_eq!(HUD_LABEL_MAX_WIDTH, 212.);

        // Right-column budget: capsule width (356) - pl(13) - bubble(42) - gap(14) - pr(22) = 265.
        let right_budget = HUD_WIDTH - 13. - 42. - 14. - 22.;
        assert_eq!(right_budget, 265.);
        // Label max width (212) + gap (6) + "100%" readout (~45) fits cleanly inside 265px.
        assert!(HUD_LABEL_MAX_WIDTH + 6. + 45. <= right_budget);

        let safe = Bounds {
            origin: point(px(0.), px(0.)),
            size: size(px(1920.), px(1040.)),
        };
        let win_bounds = hud_window_bounds(safe, true);
        assert_eq!(win_bounds.size.width, px(356. * 0.85));
        assert_eq!(win_bounds.size.height, px(68. * 0.85));

        let mac_bounds = hud_window_bounds(safe, false);
        assert_eq!(mac_bounds.size.width, px(432.));
        assert_eq!(mac_bounds.size.height, px(144.));
        assert_eq!((f32::from(mac_bounds.size.width) - HUD_WIDTH) / 2., 38.);
        assert_eq!((f32::from(mac_bounds.size.height) - HUD_HEIGHT) / 2., 38.);
    }

    #[test]
    fn notice_window_bounds_tight_on_windows_and_padded_on_macos() {
        let safe = Bounds {
            origin: point(px(0.), px(0.)),
            size: size(px(1920.), px(1040.)),
        };
        let win_bounds = notice_window_bounds(safe, true);
        assert_eq!(win_bounds.size.width, px(NOTICE_WIDTH * 0.85));
        assert_eq!(win_bounds.size.height, px(NOTICE_HEIGHT * 0.85));
        assert_eq!(win_bounds.right(), safe.right() - px(20.));
        assert_eq!(win_bounds.origin.y, px(20.));

        let mac_bounds = notice_window_bounds(safe, false);
        assert_eq!(mac_bounds.size.width, px(423.));
        assert_eq!(mac_bounds.size.height, px(154.));
    }

    #[test]
    fn ffi_guard_catches_panics_and_returns_fallback() {
        assert_eq!(ffi_guard(false, || panic!("boom")), false);
        assert_eq!(ffi_guard(42, || 7), 7);
    }

    #[test]
    fn md_name_rejects_invalid_utf8_and_bounds() {
        let invalid = [0xffu8, 0xfe, 0x80];
        assert!(parse_name(0, &invalid).is_none());
        assert!(parse_name(0, &[]).is_none());
        assert!(parse_name(0, &[b'a'; 65]).is_none());
        assert!(parse_name(5, b"Main").is_none());
        // Must safely ignore invalid UTF-8 / null pointers across the extern "C" boundary.
        unsafe {
            md_name(0, std::ptr::null(), 4);
            md_name(0, invalid.as_ptr(), invalid.len());
            md_name(0, b"Main".as_ptr(), 65);
        }
        let valid = parse_name(1, "主屏".as_bytes()).expect("valid UTF-8 name");
        assert_eq!(&valid[.."主屏".len()], "主屏".as_bytes());
        assert!(valid["主屏".len()..].iter().all(|&b| b == 0));
    }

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
        assert!(md_request(21, 0));
        assert_eq!(rx.try_recv(), Ok(Message::Host(21, 0)));
        assert!(md_request(22, 0));
        assert_eq!(rx.try_recv(), Ok(Message::Host(22, 0)));
        drop(rx);
        assert!(!md_request(QUIT, 0));
    }
}

#[cfg(test)]
#[path = "../../third_party/glass/plan.rs"]
mod glass_plan_tests;
