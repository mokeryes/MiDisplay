//! Cross-platform Rust JSON-RPC 2.0 client & `live::Snapshot` projection adapter for `ui-gpui`.
//!
//! Connects to the headless MiDisplay Service Engine (`MiDisplay.app` on macOS or
//! `midisplayd.exe` / `MiDisplay.exe` on Windows) via `midisplay_control::client::ControlSession`,
//! projects canonical 16-domain snapshots & incremental `ServerPush::Event` updates into
//! `ui-gpui/src/live.rs::Snapshot`, translates all GPUI `live::Request` ops into canonical
//! JSON-RPC 2.0 calls, handles incoming `ServerPush::UiDirective` pushes, reports UI window/page
//! state via `ui.report_state`, and automatically recovers from engine disconnects with an offline
//! notice banner and exponential-backoff reconnect (zero `TerminateProcess`, zero crashes).

pub mod commands;
pub mod directives;
pub mod handles;
pub mod projector;

use commands::{
    IncomingUiCommand, TranslatedRpc, map_rpc_outcome_to_ack_result, translate_command,
};
use directives::{
    UiDirectiveEffect, open_windows_mask_to_names, page_index_to_name, plan_directive,
};
use midisplay_control::client::{ControlClientError, ControlSession, ControlSessionHandle, ServerPush};
use midisplay_control::paths::StoragePaths;
use midisplay_control::snapshot::CanonicalStateSnapshot;
use projector::{EventApplyOutcome, IpcProjector};
use serde_json::{Value, json};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

const CLIENT_KIND_GUI: &str = "gui";
const CLIENT_VERSION: &str = env!("CARGO_PKG_VERSION");
const RESTORE_PREFS_CMD: u32 = 13;
const HIDE_NOTICE_CMD: u32 = 17;
const DEFAULT_RPC_TIMEOUT: Duration = Duration::from_secs(8);
const DEFAULT_INITIAL_BACKOFF: Duration = Duration::from_millis(200);
const DEFAULT_MAX_BACKOFF: Duration = Duration::from_secs(5);
const PREFS_DEBOUNCE: Duration = Duration::from_millis(120);
const SNAPSHOT_REFRESH_COALESCE: Duration = Duration::from_millis(40);

/// Sink decoupling `IpcAdapter` from GPUI's global `TX` channel for hermetic unit/integration tests.
pub trait UiSink: Send + Sync + 'static {
    fn push_snapshot(&self, snapshot: crate::live::Snapshot) -> bool;
    fn send_request(&self, code: u32, arg: u32) -> bool;
}

/// Production sink routing into GPUI's live snapshot channel & `md_request`.
struct GpuiSink;

impl UiSink for GpuiSink {
    fn push_snapshot(&self, snapshot: crate::live::Snapshot) -> bool {
        crate::live::push_snapshot(snapshot)
    }

    fn send_request(&self, code: u32, arg: u32) -> bool {
        crate::md_request(code, arg)
    }
}

/// Configuration for an [`IpcAdapter`] instance.
#[derive(Clone, Debug)]
pub struct AdapterConfig {
    pub config_dir: Option<PathBuf>,
    pub endpoint_override: Option<String>,
    pub rpc_timeout: Duration,
    pub initial_backoff: Duration,
    pub max_backoff: Duration,
}

impl Default for AdapterConfig {
    fn default() -> Self {
        Self {
            config_dir: None,
            endpoint_override: None,
            rpc_timeout: DEFAULT_RPC_TIMEOUT,
            initial_backoff: DEFAULT_INITIAL_BACKOFF,
            max_backoff: DEFAULT_MAX_BACKOFF,
        }
    }
}

enum LoopMsg {
    Push(ServerPush),
    SubmitCommand(Vec<u8>),
    SavePrefs(u32),
    ReportUiState {
        open_windows_mask: Option<u32>,
        active_page: Option<Option<u32>>,
    },
    RequestDaemonStop,
    GpuiReady,
    RpcCompleted {
        request_id: u64,
        op: String,
        ack_on_ok: &'static str,
        refresh_snapshot: bool,
        outcome: Result<Value, ControlClientError>,
    },
    Stop,
}

struct RpcWorkItem {
    handle: ControlSessionHandle,
    request_id: u64,
    op: String,
    method: &'static str,
    params: Value,
    ack_on_ok: &'static str,
    refresh_snapshot: bool,
}

/// Live IPC adapter handle running a background session + reconnect worker.
pub struct IpcAdapter {
    tx: mpsc::Sender<LoopMsg>,
    connected: Arc<AtomicBool>,
    shutdown: Arc<AtomicBool>,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl IpcAdapter {
    /// Starts an IPC adapter connected to the resolved engine control endpoint.
    pub fn start(config: AdapterConfig, sink: Arc<dyn UiSink>) -> Result<Self, String> {
        let (tx, rx) = mpsc::channel::<LoopMsg>();
        let connected = Arc::new(AtomicBool::new(false));
        let shutdown = Arc::new(AtomicBool::new(false));

        let worker_tx = tx.clone();
        let worker_connected = Arc::clone(&connected);
        let worker_shutdown = Arc::clone(&shutdown);

        let worker = thread::Builder::new()
            .name("midisplay-gpui-ipc".into())
            .spawn(move || {
                run_worker_loop(
                    config,
                    sink,
                    worker_tx,
                    rx,
                    worker_connected,
                    worker_shutdown,
                );
            })
            .map_err(|e| format!("spawn ipc adapter thread: {e}"))?;

        Ok(Self {
            tx,
            connected,
            shutdown,
            worker: Mutex::new(Some(worker)),
        })
    }

    pub fn is_connected(&self) -> bool {
        self.connected.load(Ordering::Acquire)
    }

    pub fn submit_command(&self, json_bytes: Vec<u8>) -> bool {
        !self.shutdown.load(Ordering::Acquire)
            && self.tx.send(LoopMsg::SubmitCommand(json_bytes)).is_ok()
    }

    pub fn save_prefs(&self, bits: u32) -> bool {
        !self.shutdown.load(Ordering::Acquire) && self.tx.send(LoopMsg::SavePrefs(bits)).is_ok()
    }

    pub fn report_ui_state(&self, open_windows_mask: u32, active_page: Option<u32>) {
        if !self.shutdown.load(Ordering::Acquire) {
            let _ = self.tx.send(LoopMsg::ReportUiState {
                open_windows_mask: Some(open_windows_mask),
                active_page: Some(active_page),
            });
        }
    }

    pub fn report_active_page(&self, active_page: u32) {
        if !self.shutdown.load(Ordering::Acquire) {
            let _ = self.tx.send(LoopMsg::ReportUiState {
                open_windows_mask: None,
                active_page: Some(Some(active_page)),
            });
        }
    }

    pub fn report_open_windows_mask(&self, open_windows_mask: u32) {
        if !self.shutdown.load(Ordering::Acquire) {
            let _ = self.tx.send(LoopMsg::ReportUiState {
                open_windows_mask: Some(open_windows_mask),
                active_page: None,
            });
        }
    }

    pub fn request_daemon_stop(&self) -> bool {
        !self.shutdown.load(Ordering::Acquire) && self.tx.send(LoopMsg::RequestDaemonStop).is_ok()
    }

    pub fn notify_gpui_ready(&self) {
        if !self.shutdown.load(Ordering::Acquire) {
            let _ = self.tx.send(LoopMsg::GpuiReady);
        }
    }

    pub fn stop(&self) {
        self.shutdown.store(true, Ordering::Release);
        let _ = self.tx.send(LoopMsg::Stop);
        if let Some(handle) = self.worker.lock().unwrap().take() {
            let _ = handle.join();
        }
    }
}

impl Drop for IpcAdapter {
    fn drop(&mut self) {
        self.stop();
    }
}

// ============================================================================
// Global Singleton Backing `probe.h` `md_ipc_*` C ABI
// ============================================================================

static GLOBAL_ADAPTER: Mutex<Option<IpcAdapter>> = Mutex::new(None);
static GLOBAL_ACTIVE: AtomicBool = AtomicBool::new(false);

pub fn is_active() -> bool {
    GLOBAL_ACTIVE.load(Ordering::Acquire)
}

pub fn is_connected() -> bool {
    GLOBAL_ADAPTER
        .lock()
        .ok()
        .and_then(|g| g.as_ref().map(IpcAdapter::is_connected))
        .unwrap_or(false)
}

pub fn start_global(config_dir: Option<PathBuf>, endpoint_override: Option<String>) -> bool {
    let mut guard = match GLOBAL_ADAPTER.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    if let Some(prev) = guard.take() {
        GLOBAL_ACTIVE.store(false, Ordering::Release);
        prev.stop();
    }
    let config = AdapterConfig {
        config_dir,
        endpoint_override,
        ..AdapterConfig::default()
    };
    match IpcAdapter::start(config, Arc::new(GpuiSink)) {
        Ok(adapter) => {
            *guard = Some(adapter);
            GLOBAL_ACTIVE.store(true, Ordering::Release);
            true
        }
        Err(e) => {
            eprintln!("midisplay_gpui: md_ipc_start failed: {e}");
            false
        }
    }
}

pub fn stop_global() {
    GLOBAL_ACTIVE.store(false, Ordering::Release);
    if let Ok(mut guard) = GLOBAL_ADAPTER.lock() {
        if let Some(adapter) = guard.take() {
            drop(guard);
            adapter.stop();
        }
    }
}

pub fn submit_command_global(bytes: &[u8]) -> bool {
    if bytes.is_empty() || bytes.len() > 65_536 {
        return false;
    }
    let guard = match GLOBAL_ADAPTER.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    guard
        .as_ref()
        .is_some_and(|a| a.submit_command(bytes.to_vec()))
}

pub fn save_prefs_global(bits: u32) -> bool {
    if bits >= 16384 {
        return false;
    }
    let guard = match GLOBAL_ADAPTER.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    guard.as_ref().is_some_and(|a| a.save_prefs(bits))
}

pub fn report_ui_state_global(open_windows_mask: u32, active_page: Option<u32>) {
    if let Ok(guard) = GLOBAL_ADAPTER.lock() {
        if let Some(a) = guard.as_ref() {
            a.report_ui_state(open_windows_mask, active_page);
        }
    }
}

pub fn report_active_page_global(active_page: u32) {
    if !is_active() {
        return;
    }
    if let Ok(guard) = GLOBAL_ADAPTER.lock() {
        if let Some(a) = guard.as_ref() {
            a.report_active_page(active_page);
        }
    }
}

pub fn report_open_windows_mask_global(open_windows_mask: u32) {
    if !is_active() {
        return;
    }
    if let Ok(guard) = GLOBAL_ADAPTER.lock() {
        if let Some(a) = guard.as_ref() {
            a.report_open_windows_mask(open_windows_mask);
        }
    }
}

pub fn request_daemon_stop_global() -> bool {
    let guard = match GLOBAL_ADAPTER.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    guard.as_ref().is_some_and(IpcAdapter::request_daemon_stop)
}

pub fn notify_gpui_ready() {
    if !is_active() {
        return;
    }
    if let Ok(guard) = GLOBAL_ADAPTER.lock() {
        if let Some(a) = guard.as_ref() {
            a.notify_gpui_ready();
        }
    }
}

// ============================================================================
// Worker Loop: Connect, Event/Directive Pump, Command Dispatch, Backoff Reconnect
// ============================================================================

fn resolve_endpoint(config: &AdapterConfig) -> Result<String, String> {
    if let Some(ep) = config
        .endpoint_override
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty())
    {
        return Ok(ep.to_owned());
    }
    let paths = StoragePaths::resolve(config.config_dir.as_deref())
        .map_err(|e| format!("resolve storage paths: {e}"))?;
    Ok(paths.discover_control_endpoint())
}

fn establish_session(
    endpoint: &str,
    rpc_timeout: Duration,
    loop_tx: &mpsc::Sender<LoopMsg>,
) -> Result<(ControlSession, CanonicalStateSnapshot), ControlClientError> {
    let push_tx = loop_tx.clone();
    let session = ControlSession::connect_with_callback(endpoint, rpc_timeout, move |push| {
        let _ = push_tx.send(LoopMsg::Push(push));
    })?;

    session.hello(CLIENT_KIND_GUI, CLIENT_VERSION, None)?;
    let raw_snap = session.call("state.snapshot", json!({}))?;
    let canonical = serde_json::from_value::<CanonicalStateSnapshot>(raw_snap)
        .map_err(|e| ControlClientError::Protocol(format!("decode state.snapshot: {e}")))?;
    session.subscribe_events(&["all".to_owned()], false)?;
    Ok((session, canonical))
}

struct WorkerState {
    projector: IpcProjector,
    open_windows_mask: u32,
    active_page: Option<u32>,
    last_reported_ui: Option<(u32, Option<u32>)>,
    offline_notice_shown: bool,
    had_connected_once: bool,
    pending_prefs_save: Option<(u32, Instant)>,
    pending_snapshot_refresh: Option<(bool, Instant)>,
}

impl WorkerState {
    fn new() -> Self {
        let session_id = std::process::id().max(1);
        Self {
            projector: IpcProjector::new(session_id),
            open_windows_mask: 0,
            active_page: None,
            last_reported_ui: None,
            offline_notice_shown: false,
            had_connected_once: false,
            pending_prefs_save: None,
            pending_snapshot_refresh: None,
        }
    }

    fn emit_snapshot(&mut self, sink: &dyn UiSink, ack: u64, result: &str) {
        match self.projector.project(ack, result) {
            Ok(snap) => {
                let _ = sink.push_snapshot(snap);
            }
            Err(e) => {
                eprintln!("midisplay_gpui: snapshot projection failed: {e}");
            }
        }
    }

    fn sync_server_prefs(&mut self, sink: &dyn UiSink) {
        let bits = self.projector.encode_prefs_bits();
        if self.projector.last_applied_prefs() != Some(bits) {
            self.projector.set_last_applied_prefs(bits);
            let _ = sink.send_request(RESTORE_PREFS_CMD, bits);
        }
    }

    fn maybe_report_ui_state(&mut self, handle: &ControlSessionHandle, force: bool) {
        let current = (self.open_windows_mask, self.active_page);
        if !force && self.last_reported_ui == Some(current) {
            return;
        }
        let open_windows = open_windows_mask_to_names(self.open_windows_mask);
        let page_name = if (self.open_windows_mask & (1u32 << crate::CENTER)) != 0 {
            self.active_page.and_then(page_index_to_name)
        } else {
            None
        };
        if handle.report_ui_state(&open_windows, page_name).is_ok() {
            self.last_reported_ui = Some(current);
        }
    }
}

fn spawn_rpc_dispatcher(
    rpc_rx: mpsc::Receiver<RpcWorkItem>,
    loop_tx: mpsc::Sender<LoopMsg>,
) -> Option<JoinHandle<()>> {
    thread::Builder::new()
        .name("midisplay-gpui-rpc-tx".into())
        .spawn(move || {
            while let Ok(item) = rpc_rx.recv() {
                let outcome = item.handle.call(item.method, item.params);
                let _ = loop_tx.send(LoopMsg::RpcCompleted {
                    request_id: item.request_id,
                    op: item.op,
                    ack_on_ok: item.ack_on_ok,
                    refresh_snapshot: item.refresh_snapshot,
                    outcome,
                });
            }
        })
        .ok()
}

fn run_worker_loop(
    config: AdapterConfig,
    sink: Arc<dyn UiSink>,
    loop_tx: mpsc::Sender<LoopMsg>,
    loop_rx: mpsc::Receiver<LoopMsg>,
    connected: Arc<AtomicBool>,
    shutdown: Arc<AtomicBool>,
) {
    let (rpc_tx, rpc_rx) = mpsc::channel::<RpcWorkItem>();
    let rpc_thread = spawn_rpc_dispatcher(rpc_rx, loop_tx.clone());

    let mut state = WorkerState::new();
    let mut backoff = config.initial_backoff;

    while !shutdown.load(Ordering::Acquire) {
        let endpoint = match resolve_endpoint(&config) {
            Ok(ep) => ep,
            Err(err) => {
                handle_disconnected(&mut state, sink.as_ref(), &connected, err);
                if wait_backoff_or_stop(&loop_rx, &mut state, sink.as_ref(), backoff, &shutdown) {
                    break;
                }
                backoff = (backoff * 2).min(config.max_backoff);
                continue;
            }
        };

        match establish_session(&endpoint, config.rpc_timeout, &loop_tx) {
            Ok((session, initial_snap)) => {
                backoff = config.initial_backoff;
                connected.store(true, Ordering::Release);

                if state.had_connected_once || state.projector.is_offline() {
                    state.had_connected_once = true;
                    state.projector.mark_reconnected(initial_snap);
                } else {
                    state.had_connected_once = true;
                    state.projector.apply_full_snapshot(initial_snap, false);
                }
                if state.offline_notice_shown {
                    state.offline_notice_shown = false;
                    let _ = sink.send_request(HIDE_NOTICE_CMD, 0);
                }

                state.emit_snapshot(sink.as_ref(), 0, "");
                state.sync_server_prefs(sink.as_ref());

                let handle = session.handle();
                state.maybe_report_ui_state(&handle, true);

                // Connected event loop.
                let mut should_stop = false;
                while !shutdown.load(Ordering::Acquire) {
                    let next_deadline = next_timer_deadline(&state);
                    let recv_result = match next_deadline {
                        Some(deadline) => {
                            let wait = deadline.saturating_duration_since(Instant::now());
                            match loop_rx.recv_timeout(wait) {
                                Ok(msg) => Ok(Some(msg)),
                                Err(mpsc::RecvTimeoutError::Timeout) => Ok(None),
                                Err(mpsc::RecvTimeoutError::Disconnected) => Err(()),
                            }
                        }
                        None => match loop_rx.recv() {
                            Ok(msg) => Ok(Some(msg)),
                            Err(_) => Err(()),
                        },
                    };

                    match recv_result {
                        Err(()) => {
                            should_stop = true;
                            break;
                        }
                        Ok(None) => {
                            flush_due_timers(&mut state, &handle, sink.as_ref());
                        }
                        Ok(Some(msg)) => {
                            match handle_connected_msg(
                                msg,
                                &mut state,
                                &handle,
                                &rpc_tx,
                                sink.as_ref(),
                                &connected,
                            ) {
                                LoopAction::Continue => {}
                                LoopAction::Reconnect => break,
                                LoopAction::Stop => {
                                    should_stop = true;
                                    break;
                                }
                            }
                            flush_due_timers(&mut state, &handle, sink.as_ref());
                        }
                    }
                }

                connected.store(false, Ordering::Release);
                session.close();
                if should_stop || shutdown.load(Ordering::Acquire) {
                    break;
                }
                if wait_backoff_or_stop(&loop_rx, &mut state, sink.as_ref(), backoff, &shutdown) {
                    break;
                }
                backoff = (backoff * 2).min(config.max_backoff);
            }
            Err(err) => {
                handle_disconnected(&mut state, sink.as_ref(), &connected, err.to_string());
                if wait_backoff_or_stop(&loop_rx, &mut state, sink.as_ref(), backoff, &shutdown) {
                    break;
                }
                backoff = (backoff * 2).min(config.max_backoff);
            }
        }
    }

    connected.store(false, Ordering::Release);
    drop(rpc_tx);
    if let Some(h) = rpc_thread {
        let _ = h.join();
    }
}

enum LoopAction {
    Continue,
    Reconnect,
    Stop,
}

fn handle_disconnected(
    state: &mut WorkerState,
    sink: &dyn UiSink,
    connected: &AtomicBool,
    reason: String,
) {
    connected.store(false, Ordering::Release);
    state.pending_snapshot_refresh = None;
    state.projector.mark_disconnected(reason);
    state.emit_snapshot(sink, 0, "");
    if !state.offline_notice_shown {
        state.offline_notice_shown = true;
        let _ = sink.send_request(crate::NOTICE, 0);
    }
}

fn wait_backoff_or_stop(
    loop_rx: &mpsc::Receiver<LoopMsg>,
    state: &mut WorkerState,
    sink: &dyn UiSink,
    delay: Duration,
    shutdown: &AtomicBool,
) -> bool {
    let deadline = Instant::now() + delay;
    while !shutdown.load(Ordering::Acquire) {
        let rem = deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            return false;
        }
        match loop_rx.recv_timeout(rem) {
            Ok(LoopMsg::Stop) | Err(mpsc::RecvTimeoutError::Disconnected) => return true,
            Ok(LoopMsg::GpuiReady) => {
                state.emit_snapshot(sink, 0, "");
            }
            Ok(LoopMsg::ReportUiState {
                open_windows_mask,
                active_page,
            }) => {
                if let Some(m) = open_windows_mask {
                    state.open_windows_mask = m;
                }
                if let Some(p) = active_page {
                    state.active_page = p;
                }
            }
            Ok(LoopMsg::SubmitCommand(mut raw)) => {
                // Offline: acknowledge pending request cleanly as denied so GPUI doesn't hang for 9s.
                if let Ok(cmd) = serde_json::from_slice::<IncomingUiCommand>(&raw) {
                    if cmd.request != 0 {
                        state.emit_snapshot(sink, cmd.request, "denied");
                    }
                }
                zero_bytes(&mut raw);
            }
            Ok(_) => {}
            Err(mpsc::RecvTimeoutError::Timeout) => return false,
        }
    }
    true
}

fn next_timer_deadline(state: &WorkerState) -> Option<Instant> {
    match (state.pending_prefs_save, state.pending_snapshot_refresh) {
        (Some((_, a)), Some((_, b))) => Some(a.min(b)),
        (Some((_, a)), None) => Some(a),
        (None, Some((_, b))) => Some(b),
        (None, None) => None,
    }
}

fn flush_due_timers(state: &mut WorkerState, handle: &ControlSessionHandle, sink: &dyn UiSink) {
    let now = Instant::now();
    if let Some((bits, deadline)) = state.pending_prefs_save {
        if now >= deadline {
            state.pending_prefs_save = None;
            let entries = IpcProjector::decode_prefs_to_config_entries(bits);
            state.projector.set_last_applied_prefs(bits);
            let _ = handle.call("config.set", json!({ "entries": entries, "dry_run": false }));
        }
    }
    if let Some((structural, deadline)) = state.pending_snapshot_refresh {
        if now >= deadline {
            state.pending_snapshot_refresh = None;
            if let Ok(raw) = handle.call("state.snapshot", json!({})) {
                if let Ok(snap) = serde_json::from_value::<CanonicalStateSnapshot>(raw) {
                    state.projector.apply_full_snapshot(snap, structural);
                    state.emit_snapshot(sink, 0, "");
                    state.sync_server_prefs(sink);
                }
            }
        }
    }
}

fn handle_connected_msg(
    msg: LoopMsg,
    state: &mut WorkerState,
    handle: &ControlSessionHandle,
    rpc_tx: &mpsc::Sender<RpcWorkItem>,
    sink: &dyn UiSink,
    connected: &AtomicBool,
) -> LoopAction {
    match msg {
        LoopMsg::Stop => LoopAction::Stop,
        LoopMsg::GpuiReady => {
            state.emit_snapshot(sink, 0, "");
            state.sync_server_prefs(sink);
            LoopAction::Continue
        }
        LoopMsg::Push(ServerPush::Disconnected { reason }) => {
            handle_disconnected(state, sink, connected, reason);
            LoopAction::Reconnect
        }
        LoopMsg::Push(ServerPush::UiDirective(dir)) => {
            match plan_directive(&dir, state.open_windows_mask, state.active_page) {
                UiDirectiveEffect::Requests(reqs) => {
                    for (code, arg) in reqs {
                        let _ = sink.send_request(code, arg);
                    }
                }
                UiDirectiveEffect::PreviewHud { level } => {
                    state.projector.set_preview_hud(level);
                    state.emit_snapshot(sink, 0, "");
                    let _ = sink.send_request(crate::HUD, 0);
                }
                UiDirectiveEffect::TestNotice { banner } => {
                    state.projector.set_test_notice(banner);
                    state.emit_snapshot(sink, 0, "");
                    let _ = sink.send_request(crate::NOTICE, 0);
                }
                UiDirectiveEffect::Noop => {}
            }
            LoopAction::Continue
        }
        LoopMsg::Push(ServerPush::Event(env)) => {
            let is_hud = env.kind == "hud.level";
            let is_notice = env.kind == "ui.notice";
            match state.projector.apply_event(&env) {
                EventApplyOutcome::PatchedInPlace => {
                    state.emit_snapshot(sink, 0, "");
                    if is_hud {
                        let _ = sink.send_request(crate::HUD, 0);
                    } else if is_notice {
                        let _ = sink.send_request(crate::NOTICE, 0);
                    }
                }
                EventApplyOutcome::ReplacedSnapshot { .. } => {
                    state.emit_snapshot(sink, 0, "");
                    state.sync_server_prefs(sink);
                }
                EventApplyOutcome::NeedsSnapshotRefresh { structural } => {
                    let prev_structural = state
                        .pending_snapshot_refresh
                        .map_or(false, |(s, _)| s);
                    let next_structural = prev_structural || structural;
                    let deadline = state
                        .pending_snapshot_refresh
                        .map(|(_, t)| t)
                        .unwrap_or_else(|| Instant::now() + SNAPSHOT_REFRESH_COALESCE);
                    state.pending_snapshot_refresh = Some((next_structural, deadline));
                }
            }
            LoopAction::Continue
        }
        LoopMsg::SubmitCommand(mut raw_bytes) => {
            let parsed = serde_json::from_slice::<IncomingUiCommand>(&raw_bytes);
            zero_bytes(&mut raw_bytes);
            let Ok(cmd) = parsed else {
                return LoopAction::Continue;
            };
            // Reject commands stamped with a mismatched session or stale structural generation
            // (native modal submissions without session/generation pass 0 and remain valid).
            if (cmd.session != 0 && cmd.session != state.projector.session())
                || (cmd.generation != 0 && cmd.generation != state.projector.generation())
            {
                if cmd.request != 0 {
                    state.emit_snapshot(sink, cmd.request, "stale");
                }
                return LoopAction::Continue;
            }
            if cmd.op == "pref.preview" {
                state.projector.clear_preview_hud();
            } else if cmd.op == "pref.test" {
                state.projector.clear_test_notice();
            }
            match translate_command(&cmd, state.projector.canonical(), state.projector.handles()) {
                Ok(TranslatedRpc::LocalAck { result }) => {
                    state.emit_snapshot(sink, cmd.request, result);
                }
                Ok(TranslatedRpc::Call {
                    method,
                    params,
                    ack_on_ok,
                    refresh_snapshot,
                }) => {
                    let _ = rpc_tx.send(RpcWorkItem {
                        handle: handle.clone(),
                        request_id: cmd.request,
                        op: cmd.op,
                        method,
                        params,
                        ack_on_ok,
                        refresh_snapshot,
                    });
                }
                Err(ack_err) => {
                    state.emit_snapshot(sink, cmd.request, ack_err);
                }
            }
            LoopAction::Continue
        }
        LoopMsg::RpcCompleted {
            request_id,
            op,
            ack_on_ok,
            refresh_snapshot,
            outcome,
        } => {
            let ack_result = map_rpc_outcome_to_ack_result(&op, ack_on_ok, &outcome);
            if refresh_snapshot && outcome.is_ok() {
                if let Ok(raw) = handle.call("state.snapshot", json!({})) {
                    if let Ok(snap) = serde_json::from_value::<CanonicalStateSnapshot>(raw) {
                        state.projector.apply_full_snapshot(snap, false);
                        state.emit_snapshot(sink, request_id, ack_result);
                        state.sync_server_prefs(sink);
                        return LoopAction::Continue;
                    }
                }
            }
            state.emit_snapshot(sink, request_id, ack_result);
            LoopAction::Continue
        }
        LoopMsg::SavePrefs(bits) => {
            if state.projector.last_applied_prefs() == Some(bits) {
                return LoopAction::Continue;
            }
            state.pending_prefs_save = Some((bits, Instant::now() + PREFS_DEBOUNCE));
            LoopAction::Continue
        }
        LoopMsg::ReportUiState {
            open_windows_mask,
            active_page,
        } => {
            if let Some(m) = open_windows_mask {
                state.open_windows_mask = m;
            }
            if let Some(p) = active_page {
                state.active_page = p;
            }
            state.maybe_report_ui_state(handle, false);
            LoopAction::Continue
        }
        LoopMsg::RequestDaemonStop => {
            let _ = handle.call(
                "daemon.stop",
                json!({ "graceful": true, "restore_displays": true }),
            );
            LoopAction::Continue
        }
    }
}

fn zero_bytes(buf: &mut [u8]) {
    for b in buf.iter_mut() {
        *b = 0;
    }
    std::sync::atomic::compiler_fence(Ordering::SeqCst);
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_control::protocol::{ErrorCode, RpcError};
    use midisplay_control::server::{ControlServer, EngineInfo};
    use midisplay_control::snapshot::{DisplaySnapshot, PreferencesSnapshot};
    use midisplay_control::storage::StorageManager;
    use std::sync::Mutex;

    struct RecordingSink {
        snapshots: Mutex<Vec<crate::live::Snapshot>>,
        requests: Mutex<Vec<(u32, u32)>>,
    }

    impl RecordingSink {
        fn new() -> Self {
            Self {
                snapshots: Mutex::new(Vec::new()),
                requests: Mutex::new(Vec::new()),
            }
        }

        fn snapshot_count(&self) -> usize {
            self.snapshots.lock().unwrap().len()
        }

        fn last_snapshot_meta(&self) -> Option<(u32, u32)> {
            self.snapshots
                .lock()
                .unwrap()
                .last()
                .map(|s| (s.session_id(), s.generation_id()))
        }

        fn requests_snapshot(&self) -> Vec<(u32, u32)> {
            self.requests.lock().unwrap().clone()
        }
    }

    impl UiSink for RecordingSink {
        fn push_snapshot(&self, snapshot: crate::live::Snapshot) -> bool {
            self.snapshots.lock().unwrap().push(snapshot);
            true
        }

        fn send_request(&self, code: u32, arg: u32) -> bool {
            self.requests.lock().unwrap().push((code, arg));
            true
        }
    }

    fn wait_until(timeout: Duration, mut cond: impl FnMut() -> bool) -> bool {
        let deadline = Instant::now() + timeout;
        while Instant::now() < deadline {
            if cond() {
                return true;
            }
            thread::sleep(Duration::from_millis(10));
        }
        cond()
    }

    #[test]
    fn full_e2e_ipc_adapter_lifecycle_events_directives_commands_and_reconnect() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());

        let state_snap = Arc::new(Mutex::new(CanonicalStateSnapshot {
            host_id: "host:A1B2C3D4".into(),
            platform: "macos".into(),
            seq: 1,
            structural_rev: 1,
            displays: vec![DisplaySnapshot {
                id: "disp:uuid:TEST-MAIN".into(),
                name: "Test 4K".into(),
                kind: "smart".into(),
                is_physical: true,
                is_smart: true,
                is_online: true,
                is_connected: true,
                can_turn_off: true,
                width: 3840,
                height: 2160,
                refresh_rate_hz: 144,
                brightness: Some(65),
                ..Default::default()
            }],
            preferences: PreferencesSnapshot {
                theme: "glass".into(),
                appearance: "light".into(),
                emboss_depth: 50,
                show_hud: true,
                notify_files: true,
                notify_devices: true,
                ..Default::default()
            },
            ..Default::default()
        }));

        let observed_calls = Arc::new(Mutex::new(Vec::<(String, Value)>::new()));
        let snap_for_srv = Arc::clone(&state_snap);
        let calls_for_srv = Arc::clone(&observed_calls);

        let make_server = |storage: Arc<StorageManager>,
                           snap_ref: Arc<Mutex<CanonicalStateSnapshot>>,
                           calls_ref: Arc<Mutex<Vec<(String, Value)>>>| {
            ControlServer::new(
                EngineInfo {
                    engine_version: "2.0.0".into(),
                    commit: "test".into(),
                    host_id: "A1B2C3D4".into(),
                    platform: "macos".into(),
                    mode: "headless".into(),
                },
                storage,
                Arc::new(move |_caller, method, params| {
                    calls_ref
                        .lock()
                        .unwrap()
                        .push((method.to_owned(), params.clone()));
                    match method {
                        "state.snapshot" => {
                            let s = snap_ref.lock().unwrap().clone();
                            Ok(serde_json::to_value(s).unwrap())
                        }
                        "display.set_brightness" => {
                            if let Some(v) = params.get("value").and_then(Value::as_i64) {
                                snap_ref.lock().unwrap().displays[0].brightness = Some(v as i32);
                            }
                            Ok(json!({ "ok": true }))
                        }
                        "display.rename" => {
                            if let Some(name) = params.get("name").and_then(Value::as_str) {
                                snap_ref.lock().unwrap().displays[0].alias = Some(name.to_owned());
                            }
                            Ok(json!({ "ok": true }))
                        }
                        _ => Err(RpcError::new(
                            ErrorCode::MethodNotFound,
                            format!("unhandled {method}"),
                        )),
                    }
                }),
            )
        };

        let server = make_server(
            Arc::clone(&storage),
            Arc::clone(&snap_for_srv),
            Arc::clone(&calls_for_srv),
        );
        server.start().unwrap();

        let sink = Arc::new(RecordingSink::new());
        let adapter = IpcAdapter::start(
            AdapterConfig {
                config_dir: Some(tmp.path().to_path_buf()),
                endpoint_override: Some(server.control_endpoint().to_owned()),
                rpc_timeout: Duration::from_secs(3),
                initial_backoff: Duration::from_millis(25),
                max_backoff: Duration::from_millis(80),
            },
            Arc::clone(&sink) as Arc<dyn UiSink>,
        )
        .unwrap();

        // 1. Connects, registers as GUI client, pushes initial snapshot (generation == 1).
        assert!(wait_until(Duration::from_secs(3), || {
            adapter.is_connected() && server.has_gui_client() && sink.snapshot_count() >= 1
        }));
        let (sess_1, gen_1) = sink.last_snapshot_meta().unwrap();
        assert_eq!(gen_1, 1);

        // 2. Report UI state -> server ui.status reflects open windows & active page!
        adapter.report_ui_state(1 << crate::CENTER, Some(7));
        assert!(wait_until(Duration::from_secs(2), || {
            let st = server.ui_status();
            st.open_windows == vec!["center".to_owned()]
                && st.active_page.as_deref() == Some("audio")
        }));

        // 3. Server pushes non-structural brightness event -> snapshot updates with generation STILL == 1!
        let before = sink.snapshot_count();
        server.broadcast_event(
            "display",
            "display.brightness_changed",
            false,
            json!({ "display_id": "disp:uuid:TEST-MAIN", "brightness": 88 }),
        );
        assert!(wait_until(Duration::from_secs(2), || {
            sink.snapshot_count() > before
        }));
        assert_eq!(sink.last_snapshot_meta(), Some((sess_1, 1)));

        // 4. Submit uplink commands (light + native rename prompt) -> translated to canonical RPCs!
        let cmd_light = serde_json::to_vec(&json!({
            "version": 1, "session": sess_1, "generation": 1,
            "key": 1, "request": 10, "op": "light", "value": 92
        }))
        .unwrap();
        assert!(adapter.submit_command(cmd_light));
        let cmd_rename = serde_json::to_vec(&json!({
            "op": "profileName", "key": 1, "request": 11, "text": "主显示器"
        }))
        .unwrap();
        assert!(adapter.submit_command(cmd_rename));

        assert!(wait_until(Duration::from_secs(2), || {
            let calls = observed_calls.lock().unwrap();
            calls.iter().any(|(m, p)| m == "display.set_brightness" && p["value"] == 92)
                && calls.iter().any(|(m, p)| m == "display.rename" && p["name"] == "主显示器")
        }));
        // Non-structural RPCs must NOT bump generation!
        assert_eq!(sink.last_snapshot_meta(), Some((sess_1, 1)));

        // 5. Server pushes UiDirective (`ui.open` surface `preferences`) -> GPUI receives SET_PAGE(10) + CENTER(2)!
        server
            .send_ui_directive("ui.open", &json!({ "surface": "preferences" }))
            .unwrap();
        assert!(wait_until(Duration::from_secs(2), || {
            let reqs = sink.requests_snapshot();
            reqs.contains(&(12, 10)) && reqs.contains(&(crate::CENTER, 0))
        }));

        // 6. Save appearance prefs -> persisted via built-in `config.set`!
        let soft_dark_bits = 75 | (1 << 7) | (1 << 8) | (0xF << 9);
        assert!(adapter.save_prefs(soft_dark_bits));
        assert!(wait_until(Duration::from_secs(2), || {
            storage.config_get(Some("ui.theme")).ok() == Some(json!("soft"))
                && storage.config_get(Some("ui.appearance")).ok() == Some(json!("dark"))
                && storage.config_get(Some("ui.emboss_depth")).ok() == Some(json!(75))
        }));

        // 7. Graceful disconnect -> offline banner & notice request emitted, NO crash!
        server.stop();
        assert!(wait_until(Duration::from_secs(3), || {
            !adapter.is_connected()
                && sink.requests_snapshot().contains(&(crate::NOTICE, 0))
        }));

        // 8. Restart server on same endpoint -> exponential backoff auto-reconnects, keeps SAME session, increments generation!
        let server2 = make_server(
            Arc::clone(&storage),
            Arc::clone(&snap_for_srv),
            Arc::clone(&calls_for_srv),
        );
        server2.start().unwrap();
        assert!(wait_until(Duration::from_secs(3), || {
            adapter.is_connected()
                && server2.has_gui_client()
                && sink
                    .last_snapshot_meta()
                    .is_some_and(|(s, g)| s == sess_1 && g == 2)
        }));
        assert!(sink.requests_snapshot().contains(&(HIDE_NOTICE_CMD, 0)));

        adapter.stop();
        server2.stop();
    }

    #[test]
    fn stale_generation_offline_ack_directives_and_daemon_stop() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());
        let daemon_stopped = Arc::new(AtomicBool::new(false));
        let stopped_flag = Arc::clone(&daemon_stopped);
        let server_calls = Arc::new(Mutex::new(Vec::<String>::new()));
        let calls_ref = Arc::clone(&server_calls);

        let server = ControlServer::new(
            EngineInfo::default(),
            Arc::clone(&storage),
            Arc::new(move |_caller, method, _params| {
                calls_ref.lock().unwrap().push(method.to_owned());
                match method {
                    "state.snapshot" => Ok(serde_json::to_value(CanonicalStateSnapshot {
                        platform: "macos".into(),
                        displays: vec![DisplaySnapshot {
                            id: "disp:1".into(),
                            name: "Main".into(),
                            brightness: Some(50),
                            ..Default::default()
                        }],
                        ..Default::default()
                    })
                    .unwrap()),
                    "daemon.stop" => {
                        stopped_flag.store(true, Ordering::Release);
                        Ok(json!({ "stopping": true }))
                    }
                    _ => Ok(json!({ "ok": true })),
                }
            }),
        );
        server.start().unwrap();

        let sink = Arc::new(RecordingSink::new());
        let adapter = IpcAdapter::start(
            AdapterConfig {
                config_dir: Some(tmp.path().to_path_buf()),
                endpoint_override: Some(server.control_endpoint().to_owned()),
                rpc_timeout: Duration::from_secs(3),
                initial_backoff: Duration::from_millis(25),
                max_backoff: Duration::from_millis(80),
            },
            Arc::clone(&sink) as Arc<dyn UiSink>,
        )
        .unwrap();

        assert!(wait_until(Duration::from_secs(3), || {
            adapter.is_connected() && server.has_gui_client() && sink.snapshot_count() >= 1
        }));

        // 1. Stale generation command must be rejected locally without hitting the server.
        let before_snaps = sink.snapshot_count();
        let stale_cmd = serde_json::to_vec(&json!({
            "version": 1, "session": 1, "generation": 999,
            "key": 1, "request": 55, "op": "light", "value": 80
        }))
        .unwrap();
        assert!(adapter.submit_command(stale_cmd));
        assert!(wait_until(Duration::from_secs(2), || {
            sink.snapshot_count() > before_snaps
        }));
        assert!(
            !server_calls
                .lock()
                .unwrap()
                .iter()
                .any(|m| m == "display.set_brightness")
        );

        // 2. Preview HUD, Test Notice, and Quit directives drive md_request cleanly.
        server
            .send_ui_directive("ui.preview_hud", &json!({ "label": "亮度", "value": 72 }))
            .unwrap();
        server
            .send_ui_directive("ui.test_notice", &json!({ "title": "通知", "detail": "测试" }))
            .unwrap();
        server
            .send_ui_directive("ui.quit", &json!({}))
            .unwrap();
        assert!(wait_until(Duration::from_secs(2), || {
            let reqs = sink.requests_snapshot();
            reqs.contains(&(crate::HUD, 0))
                && reqs.contains(&(crate::NOTICE, 0))
                && reqs.contains(&(6, 0))
        }));

        // 3. Request daemon stop forwards `daemon.stop`.
        assert!(adapter.request_daemon_stop());
        assert!(wait_until(Duration::from_secs(2), || {
            daemon_stopped.load(Ordering::Acquire)
        }));

        // 4. While offline, submitting a command emits immediate ack instead of blocking.
        server.stop();
        assert!(wait_until(Duration::from_secs(2), || !adapter.is_connected()));
        let snaps_offline = sink.snapshot_count();
        let offline_cmd = serde_json::to_vec(&json!({
            "op": "light", "key": 1, "request": 77, "value": 40
        }))
        .unwrap();
        assert!(adapter.submit_command(offline_cmd));
        assert!(wait_until(Duration::from_secs(2), || {
            sink.snapshot_count() > snaps_offline
        }));

        adapter.stop();
    }

    #[test]
    fn cold_start_retry_clears_offline_banner_and_renders_real_notices() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());
        let endpoint = paths.control_endpoint.clone();

        // Start IpcAdapter BEFORE any engine server exists (standalone cold start).
        let sink = Arc::new(RecordingSink::new());
        let adapter = IpcAdapter::start(
            AdapterConfig {
                config_dir: Some(tmp.path().to_path_buf()),
                endpoint_override: Some(endpoint.clone()),
                rpc_timeout: Duration::from_secs(3),
                initial_backoff: Duration::from_millis(25),
                max_backoff: Duration::from_millis(60),
            },
            Arc::clone(&sink) as Arc<dyn UiSink>,
        )
        .unwrap();

        // Wait for initial cold-start connect failure to emit offline banner + NOTICE(16).
        assert!(wait_until(Duration::from_secs(2), || {
            sink.requests_snapshot().contains(&(crate::NOTICE, 0))
                && sink
                    .snapshots
                    .lock()
                    .unwrap()
                    .last()
                    .and_then(|s| s.banner_title())
                    == Some("与后台服务引擎断开连接")
        }));
        let (offline_sess, offline_gen) = sink.last_snapshot_meta().unwrap();
        assert_eq!(offline_gen, 1);

        // Now start the engine server on the same endpoint (structural_rev == 0).
        let server = ControlServer::new(
            EngineInfo::default(),
            Arc::clone(&storage),
            Arc::new(|_caller, method, _params| match method {
                "state.snapshot" => Ok(serde_json::to_value(CanonicalStateSnapshot {
                    platform: "macos".into(),
                    structural_rev: 0,
                    displays: vec![DisplaySnapshot {
                        id: "disp:cold:1".into(),
                        name: "Main".into(),
                        brightness: Some(75),
                        ..Default::default()
                    }],
                    ..Default::default()
                })
                .unwrap()),
                _ => Ok(json!({ "ok": true })),
            }),
        );
        server.start().unwrap();

        // First successful connect after cold-start retry MUST clear offline banner, hide notice,
        // keep same session, and increment generation past the offline placeholder!
        assert!(wait_until(Duration::from_secs(3), || {
            adapter.is_connected()
                && server.has_gui_client()
                && sink.requests_snapshot().contains(&(HIDE_NOTICE_CMD, 0))
                && sink
                    .last_snapshot_meta()
                    .is_some_and(|(s, g)| s == offline_sess && g == 2)
        }));
        assert_eq!(
            sink.snapshots
                .lock()
                .unwrap()
                .last()
                .and_then(|s| s.banner_title()),
            None,
            "offline banner MUST be cleared once cold-start retry connects"
        );

        // Subsequent ui.test_notice MUST render its real title rather than being shadowed by offline banner!
        server
            .send_ui_directive(
                "ui.test_notice",
                &json!({ "title": "冷启动测试通知", "detail": "服务已恢复" }),
            )
            .unwrap();
        assert!(wait_until(Duration::from_secs(2), || {
            sink.snapshots
                .lock()
                .unwrap()
                .last()
                .and_then(|s| s.banner_title())
                == Some("冷启动测试通知")
        }));

        adapter.stop();
        server.stop();
    }

    #[test]
    fn c_abi_ipc_guards_reject_null_and_oversized_inputs_safely() {
        assert!(!unsafe { crate::md_ipc_submit_command(std::ptr::null(), 10) });
        let sample = b"{}";
        assert!(!unsafe { crate::md_ipc_submit_command(sample.as_ptr(), 0) });
        assert!(!unsafe { crate::md_ipc_submit_command(sample.as_ptr(), 70_000) });
        assert!(!crate::md_ipc_save_prefs(16384));
        crate::md_ipc_report_ui_state(0, u32::MAX);
        assert!(!crate::md_ipc_is_connected());
        crate::md_ipc_stop();
    }
}
