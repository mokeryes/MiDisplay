//! Dual-channel JSON-RPC 2.0 NDJSON Server (`control` + restricted `agent` channels)
//! embeddable by Swift/C++ engine hosts and standalone Rust tests (§3.2, §3.4).

use crate::ipc_os::{IpcListener, IpcStream, PeerIdentity};
use crate::migration::LegacySource;
use crate::protocol::{
    is_agent_readonly_method, ActorRole, CallerContext, ErrorCode, EventEnvelope, IpcChannelKind,
    RpcError, RpcId, RpcNotification, RpcRequest, RpcResponse, MAX_FRAME_BYTES, PROTOCOL_VERSION,
};
use crate::snapshot::{
    is_valid_ui_directive_action, is_valid_ui_surface, UiClientInfo, UiDirective,
    UiDirectiveDelivery, UiReportStateParams, UiStatusSnapshot,
};
use crate::storage::{ConfigChangeEvent, StorageManager};
use crate::toml_store::parse_and_validate_toml;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, BTreeSet};
use std::io::{self, BufRead, BufReader, Write};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// Engine metadata announced in `rpc.hello`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct EngineInfo {
    pub engine_version: String,
    pub commit: String,
    pub host_id: String,
    pub platform: String,
    pub mode: String,
}

impl Default for EngineInfo {
    fn default() -> Self {
        let platform = if cfg!(target_os = "macos") {
            "macos"
        } else if cfg!(windows) {
            "windows"
        } else {
            "linux"
        };
        Self {
            engine_version: env!("CARGO_PKG_VERSION").to_owned(),
            commit: String::new(),
            host_id: String::new(),
            platform: platform.to_owned(),
            mode: "headless".to_owned(),
        }
    }
}

/// Host RPC dispatch callback invoked for domain methods (and agent authorization checks).
pub type RpcDispatchFn =
    Arc<dyn Fn(&CallerContext, &str, &Value) -> Result<Value, RpcError> + Send + Sync>;

struct SubscriberEntry {
    id: u64,
    writer: Arc<Mutex<IpcStream>>,
    topics: BTreeSet<String>,
}

struct GuiClientEntry {
    id: u64,
    pid: u32,
    client_version: String,
    writer: Arc<Mutex<IpcStream>>,
    open_windows: Vec<String>,
    active_page: Option<String>,
}

struct ServerShared {
    engine_info: EngineInfo,
    storage: Arc<StorageManager>,
    dispatch: RpcDispatchFn,
    shutdown: AtomicBool,
    event_seq: AtomicU64,
    directive_seq: AtomicU64,
    next_sub_id: AtomicU64,
    next_gui_id: AtomicU64,
    subscribers: Mutex<Vec<SubscriberEntry>>,
    gui_clients: Mutex<Vec<GuiClientEntry>>,
    gui_connect_cv: Condvar,
    ui_launch_timeout_ms: AtomicU64,
}

/// Embeddable dual-channel JSON-RPC 2.0 NDJSON server.
pub struct ControlServer {
    shared: Arc<ServerShared>,
    control_endpoint: String,
    agent_endpoint: String,
    accept_threads: Mutex<Vec<JoinHandle<()>>>,
    started: AtomicBool,
}

impl ControlServer {
    /// Creates a new `ControlServer` bound to `storage` and host `dispatch`.
    /// Call [`ControlServer::start`] to open both IPC listeners.
    pub fn new(
        engine_info: EngineInfo,
        storage: Arc<StorageManager>,
        dispatch: RpcDispatchFn,
    ) -> Self {
        let paths = storage.paths();
        Self {
            control_endpoint: paths.control_endpoint.clone(),
            agent_endpoint: paths.agent_endpoint.clone(),
            shared: Arc::new(ServerShared {
                engine_info,
                storage,
                dispatch,
                shutdown: AtomicBool::new(false),
                event_seq: AtomicU64::new(0),
                directive_seq: AtomicU64::new(0),
                next_sub_id: AtomicU64::new(1),
                next_gui_id: AtomicU64::new(1),
                subscribers: Mutex::new(Vec::new()),
                gui_clients: Mutex::new(Vec::new()),
                gui_connect_cv: Condvar::new(),
                ui_launch_timeout_ms: AtomicU64::new(5_000),
            }),
            accept_threads: Mutex::new(Vec::new()),
            started: AtomicBool::new(false),
        }
    }

    pub fn control_endpoint(&self) -> &str {
        &self.control_endpoint
    }

    pub fn agent_endpoint(&self) -> &str {
        &self.agent_endpoint
    }

    pub fn storage(&self) -> &Arc<StorageManager> {
        &self.shared.storage
    }

    /// Configures how long `ui.*` requests with `launch_ui: true` wait for a GUI client
    /// to connect after invoking the host `"ui.launch"` callback (default: 5s).
    pub fn set_ui_launch_timeout(&self, timeout: Duration) {
        let ms = timeout.as_millis().clamp(50, 60_000) as u64;
        self.shared
            .ui_launch_timeout_ms
            .store(ms, Ordering::Release);
    }

    /// Returns a snapshot of currently connected `MiDisplayUI` clients and reported window/page state.
    pub fn ui_status(&self) -> UiStatusSnapshot {
        build_ui_status(&self.shared)
    }

    /// Returns `true` if at least one `MiDisplayUI` client session is currently connected.
    pub fn has_gui_client(&self) -> bool {
        !self.shared.gui_clients.lock().unwrap().is_empty()
    }

    /// Pushes an engine-to-GUI `method: "ui.directive"` notification to all connected GUI clients.
    /// Returns `-32006 GUI_NOT_CONNECTED` if no live GUI client is connected.
    pub fn send_ui_directive(
        &self,
        action: &str,
        params: &Value,
    ) -> Result<UiDirectiveDelivery, RpcError> {
        send_ui_directive_shared(&self.shared, action, params)
    }

    /// Binds both the primary control channel and the restricted Agent channel,
    /// records active endpoints in `state.json`, and spawns accept threads.
    pub fn start(&self) -> io::Result<()> {
        if self.started.swap(true, Ordering::AcqRel) {
            return Ok(());
        }
        self.shared.shutdown.store(false, Ordering::Release);

        let control_listener = match IpcListener::bind(&self.control_endpoint) {
            Ok(l) => l,
            Err(e) => {
                self.started.store(false, Ordering::Release);
                return Err(e);
            }
        };
        let agent_listener = match IpcListener::bind(&self.agent_endpoint) {
            Ok(l) => l,
            Err(e) => {
                self.started.store(false, Ordering::Release);
                return Err(e);
            }
        };

        let _ = self.shared.storage.update_state(|st| {
            st.ipc_endpoint = Some(self.control_endpoint.clone());
            st.agent_ipc_endpoint = Some(self.agent_endpoint.clone());
        });

        let mut threads = self.accept_threads.lock().unwrap();
        let s1 = Arc::clone(&self.shared);
        threads.push(
            thread::Builder::new()
                .name("midisplay-ipc-ctrl".into())
                .spawn(move || accept_loop(control_listener, IpcChannelKind::Control, s1))?,
        );
        let s2 = Arc::clone(&self.shared);
        threads.push(
            thread::Builder::new()
                .name("midisplay-ipc-agent".into())
                .spawn(move || accept_loop(agent_listener, IpcChannelKind::Agent, s2))?,
        );
        Ok(())
    }

    /// Stops both listeners, disconnects active event subscribers, and flushes debounced config writes.
    pub fn stop(&self) {
        if !self.started.swap(false, Ordering::AcqRel) {
            return;
        }
        self.shared.shutdown.store(true, Ordering::Release);

        // Shut down subscribed client streams and GUI sessions to unblock waiting loops.
        {
            let mut subs = self.shared.subscribers.lock().unwrap();
            for sub in subs.drain(..) {
                if let Ok(stream) = sub.writer.lock() {
                    stream.shutdown_both();
                }
            }
        }
        {
            let mut guis = self.shared.gui_clients.lock().unwrap();
            for gui in guis.drain(..) {
                if let Ok(stream) = gui.writer.lock() {
                    stream.shutdown_both();
                }
            }
            self.shared.gui_connect_cv.notify_all();
        }

        let handles: Vec<JoinHandle<()>> = {
            let mut guard = self.accept_threads.lock().unwrap();
            std::mem::take(&mut *guard)
        };
        for h in handles {
            let _ = h.join();
        }
        let _ = self.shared.storage.flush_config_now();
    }

    /// Broadcasts a canonical JSON-RPC Notification event to all matching subscribers (§3.4).
    /// Returns the monotonically assigned event sequence number.
    pub fn broadcast_event(
        &self,
        topic: &str,
        kind: &str,
        structural: bool,
        payload: Value,
    ) -> u64 {
        broadcast_event_shared(&self.shared, topic, kind, structural, payload)
    }

    /// Helper forwarding a [`ConfigChangeEvent`] into the event stream (`topic: "config"`, `structural: false`).
    pub fn broadcast_config_change(&self, event: &ConfigChangeEvent) -> u64 {
        match event {
            ConfigChangeEvent::Reloaded {
                source,
                changed_sections,
                ..
            } => self.broadcast_event(
                "config",
                "config.reloaded",
                false,
                json!({
                    "source": source,
                    "changed_sections": changed_sections,
                }),
            ),
            ConfigChangeEvent::ReloadFailed { source, errors } => self.broadcast_event(
                "config",
                "config.reload_failed",
                false,
                json!({
                    "source": source,
                    "errors": errors,
                }),
            ),
        }
    }

    /// Returns a weak/cloned broadcaster handle suitable for `StorageManager::set_reload_callback`.
    pub fn broadcaster(&self) -> EventBroadcaster {
        EventBroadcaster {
            shared: Arc::clone(&self.shared),
        }
    }
}

impl Drop for ControlServer {
    fn drop(&mut self) {
        self.stop();
    }
}

/// Cloneable event broadcaster handle tied to a [`ControlServer`].
#[derive(Clone)]
pub struct EventBroadcaster {
    shared: Arc<ServerShared>,
}

impl EventBroadcaster {
    pub fn broadcast(&self, topic: &str, kind: &str, structural: bool, payload: Value) -> u64 {
        broadcast_event_shared(&self.shared, topic, kind, structural, payload)
    }
}

fn broadcast_event_shared(
    shared: &ServerShared,
    topic: &str,
    kind: &str,
    structural: bool,
    payload: Value,
) -> u64 {
    let seq = shared.event_seq.fetch_add(1, Ordering::AcqRel) + 1;
    let ts_utc_ms = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0);
    let envelope = EventEnvelope {
        seq,
        ts_utc_ms,
        topic: topic.to_owned(),
        kind: kind.to_owned(),
        structural,
        payload,
    };
    let notif = RpcNotification::event(&envelope);
    let Ok(mut line) = serde_json::to_string(&notif) else {
        return seq;
    };
    line.push('\n');
    let bytes = line.as_bytes();

    // Snapshot matching writers so we never hold `subscribers` mutex during socket writes.
    let targets: Vec<(u64, Arc<Mutex<IpcStream>>)> = {
        let subs = shared.subscribers.lock().unwrap();
        subs.iter()
            .filter(|s| s.topics.contains("all") || s.topics.contains(topic))
            .map(|s| (s.id, Arc::clone(&s.writer)))
            .collect()
    };

    let mut dead_ids = Vec::new();
    for (sub_id, writer) in targets {
        let ok = match writer.lock() {
            Ok(mut w) => w.write_all(bytes).and_then(|_| w.flush()).is_ok(),
            Err(_) => false,
        };
        if !ok {
            dead_ids.push(sub_id);
        }
    }

    if !dead_ids.is_empty() {
        let mut subs = shared.subscribers.lock().unwrap();
        subs.retain(|s| !dead_ids.contains(&s.id));
    }

    seq
}

fn accept_loop(listener: IpcListener, channel: IpcChannelKind, shared: Arc<ServerShared>) {
    while !shared.shutdown.load(Ordering::Acquire) {
        match listener.accept_nonblocking() {
            Ok(Some((stream, peer))) => {
                let s = Arc::clone(&shared);
                let _ = thread::Builder::new()
                    .name(format!("midisplay-rpc-{}-{}", channel.as_str(), peer.pid))
                    .spawn(move || handle_client_connection(stream, peer, channel, s));
            }
            Ok(None) => {
                thread::sleep(Duration::from_millis(10));
            }
            Err(_) => {
                if shared.shutdown.load(Ordering::Acquire) {
                    break;
                }
                thread::sleep(Duration::from_millis(25));
            }
        }
    }
}

pub(crate) enum FrameRead {
    Line(String),
    TooLarge,
    Eof,
}

/// Reads one NDJSON line enforcing the hard 4 MiB frame cap without unbounded allocation (§3.2).
pub(crate) fn read_bounded_ndjson_line<R: BufRead>(reader: &mut R) -> io::Result<FrameRead> {
    let mut buf = Vec::with_capacity(256);
    let mut oversized = false;

    loop {
        let available = reader.fill_buf()?;
        if available.is_empty() {
            if buf.is_empty() && !oversized {
                return Ok(FrameRead::Eof);
            }
            break;
        }

        if let Some(nl_pos) = available.iter().position(|&b| b == b'\n') {
            let chunk = &available[..nl_pos];
            if !oversized && buf.len().saturating_add(chunk.len()) <= MAX_FRAME_BYTES {
                buf.extend_from_slice(chunk);
            } else {
                oversized = true;
            }
            reader.consume(nl_pos + 1);
            break;
        } else {
            let len = available.len();
            if !oversized && buf.len().saturating_add(len) <= MAX_FRAME_BYTES {
                buf.extend_from_slice(available);
            } else {
                oversized = true;
                buf.clear();
            }
            reader.consume(len);
        }
    }

    if oversized {
        return Ok(FrameRead::TooLarge);
    }
    if buf.ends_with(b"\r") {
        buf.pop();
    }
    String::from_utf8(buf)
        .map(FrameRead::Line)
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, format!("UTF-8 frame error: {e}")))
}

fn handle_client_connection(
    stream: IpcStream,
    peer: PeerIdentity,
    channel: IpcChannelKind,
    shared: Arc<ServerShared>,
) {
    let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
    let _ = stream.set_write_timeout(Some(Duration::from_secs(5)));
    let Ok(writer_clone) = stream.try_clone() else {
        return;
    };
    let writer = Arc::new(Mutex::new(writer_clone));
    let mut reader = BufReader::new(stream);

    let mut client_kind = if channel == IpcChannelKind::Agent {
        "agent".to_owned()
    } else {
        "cli".to_owned()
    };
    let mut declared_actor: Option<ActorRole> = None;
    let mut sub_id: Option<u64> = None;
    let mut gui_session_id: Option<u64> = None;

    while !shared.shutdown.load(Ordering::Acquire) {
        match read_bounded_ndjson_line(&mut reader) {
            Ok(FrameRead::Eof) => break,
            Ok(FrameRead::TooLarge) => {
                // §3.2: Return -32600 without disconnecting!
                let resp = RpcResponse::err(
                    RpcId::Null,
                    RpcError::new(
                        ErrorCode::InvalidConfig,
                        format!("request frame exceeds {} byte (4 MiB) limit", MAX_FRAME_BYTES),
                    ),
                );
                if write_response(&writer, &resp).is_err() {
                    break;
                }
            }
            Ok(FrameRead::Line(line)) => {
                let trimmed = line.trim();
                if trimmed.is_empty() {
                    continue;
                }
                let req: RpcRequest = match serde_json::from_str(trimmed) {
                    Ok(r) => r,
                    Err(e) => {
                        let resp = RpcResponse::err(
                            RpcId::Null,
                            RpcError::new(
                                ErrorCode::InvalidParams,
                                format!("malformed JSON-RPC request: {e}"),
                            ),
                        );
                        if write_response(&writer, &resp).is_err() {
                            break;
                        }
                        continue;
                    }
                };

                if req.jsonrpc != "2.0" {
                    if let Some(id) = req.id {
                        let resp = RpcResponse::err(
                            id,
                            RpcError::new(
                                ErrorCode::InvalidParams,
                                "jsonrpc version must be \"2.0\"",
                            ),
                        );
                        if write_response(&writer, &resp).is_err() {
                            break;
                        }
                    }
                    continue;
                }

                // Update per-connection client metadata from `rpc.hello` or optional params.
                if req.method == "rpc.hello" {
                    if let Some(ck) = req.params.get("client_kind").and_then(|v| v.as_str()) {
                        client_kind = ck.to_owned();
                    }
                    if let Some(act) = req.params.get("actor").and_then(|v| v.as_str()) {
                        declared_actor = match act {
                            "agent" => Some(ActorRole::Agent),
                            "human" => Some(ActorRole::Human),
                            _ => declared_actor,
                        };
                    }
                }

                // Allow per-request cooperative actor hint on control channel (Agent channel
                // ALWAYS ignores this and unconditionally forces AiAgent!).
                let req_actor = req
                    .params
                    .get("_actor")
                    .and_then(|v| v.as_str())
                    .and_then(|s| match s {
                        "agent" => Some(ActorRole::Agent),
                        "human" => Some(ActorRole::Human),
                        _ => None,
                    })
                    .or(declared_actor);

                let caller = CallerContext::resolve(
                    channel,
                    peer.pid,
                    peer.uid,
                    &client_kind,
                    req_actor,
                );

                let outcome = dispatch_request(
                    &shared,
                    &caller,
                    &req.method,
                    &req.params,
                    &writer,
                    &mut sub_id,
                    &mut gui_session_id,
                );

                if let Some(id) = req.id {
                    let resp = match outcome {
                        Ok(val) => RpcResponse::ok(id, val),
                        Err(err) => RpcResponse::err(id, err),
                    };
                    if write_response(&writer, &resp).is_err() {
                        break;
                    }
                }
            }
            Err(e)
                if matches!(
                    e.kind(),
                    io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
                ) =>
            {
                continue;
            }
            Err(_) => break,
        }
    }

    if let Some(sid) = sub_id {
        let mut subs = shared.subscribers.lock().unwrap();
        subs.retain(|s| s.id != sid);
    }
    if let Some(gid) = gui_session_id {
        let removed = {
            let mut guis = shared.gui_clients.lock().unwrap();
            let before = guis.len();
            guis.retain(|g| g.id != gid);
            guis.len() != before
        };
        if removed {
            let status = build_ui_status(&shared);
            broadcast_event_shared(
                &shared,
                "ui",
                "ui.disconnected",
                false,
                json!({
                    "pid": peer.pid,
                    "connected": status.connected,
                    "clients": status.clients,
                }),
            );
        }
    }
}

fn build_ui_status(shared: &ServerShared) -> UiStatusSnapshot {
    let guis = shared.gui_clients.lock().unwrap();
    let mut clients = Vec::with_capacity(guis.len());
    let mut open_windows_set = BTreeSet::new();
    let mut active_page: Option<String> = None;
    for g in guis.iter() {
        for w in &g.open_windows {
            open_windows_set.insert(w.clone());
        }
        if let Some(ref p) = g.active_page {
            active_page = Some(p.clone());
        }
        clients.push(UiClientInfo {
            pid: g.pid,
            client_version: g.client_version.clone(),
            open_windows: g.open_windows.clone(),
            active_page: g.active_page.clone(),
        });
    }
    UiStatusSnapshot {
        connected: !clients.is_empty(),
        clients,
        open_windows: open_windows_set.into_iter().collect(),
        active_page,
    }
}

fn validate_optional_ui_surface(params: &Value) -> Result<Option<String>, RpcError> {
    match params.get("surface") {
        None | Some(Value::Null) => Ok(None),
        Some(Value::String(s)) => {
            let trimmed = s.trim();
            if trimmed.is_empty() {
                return Ok(None);
            }
            if !is_valid_ui_surface(trimmed) {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!(
                        "invalid ui surface '{trimmed}' (expected panel|center|synergy|audio|preferences)"
                    ),
                ));
            }
            Ok(Some(trimmed.to_owned()))
        }
        Some(_) => Err(RpcError::new(
            ErrorCode::InvalidParams,
            "ui 'surface' parameter must be a string",
        )),
    }
}

fn send_ui_directive_shared(
    shared: &ServerShared,
    action: &str,
    params: &Value,
) -> Result<UiDirectiveDelivery, RpcError> {
    if !is_valid_ui_directive_action(action) {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            format!("unsupported ui directive action '{action}'"),
        ));
    }
    let surface = validate_optional_ui_surface(params)?;

    // Snapshot live GUI client writers without holding mutex during socket writes.
    let targets: Vec<(u64, Arc<Mutex<IpcStream>>)> = {
        let guis = shared.gui_clients.lock().unwrap();
        guis.iter()
            .map(|g| (g.id, Arc::clone(&g.writer)))
            .collect()
    };
    if targets.is_empty() {
        return Err(RpcError::new(
            ErrorCode::GuiNotConnected,
            format!(
                "MiDisplayUI is not connected for '{action}'; start MiDisplayUI or pass --launch-ui"
            ),
        ));
    }

    let request_id = shared.directive_seq.fetch_add(1, Ordering::AcqRel) + 1;
    let ts_utc_ms = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0);
    let directive = UiDirective {
        request_id,
        ts_utc_ms,
        action: action.to_owned(),
        surface: surface.clone(),
        params: params.clone(),
    };
    let notif = RpcNotification::ui_directive(&directive);
    let mut line = serde_json::to_string(&notif).map_err(|e| {
        RpcError::new(
            ErrorCode::InternalError,
            format!("encode ui.directive notification: {e}"),
        )
    })?;
    line.push('\n');
    let bytes = line.as_bytes();

    let mut delivered_count = 0usize;
    let mut dead_ids = Vec::new();
    for (gid, writer) in targets {
        let ok = match writer.lock() {
            Ok(mut w) => w.write_all(bytes).and_then(|_| w.flush()).is_ok(),
            Err(_) => false,
        };
        if ok {
            delivered_count += 1;
        } else {
            dead_ids.push(gid);
        }
    }

    if !dead_ids.is_empty() {
        let removed_pids: Vec<u32> = {
            let mut guis = shared.gui_clients.lock().unwrap();
            let mut pids = Vec::new();
            guis.retain(|g| {
                if dead_ids.contains(&g.id) {
                    pids.push(g.pid);
                    false
                } else {
                    true
                }
            });
            pids
        };
        if !removed_pids.is_empty() {
            let status = build_ui_status(shared);
            for dead_pid in removed_pids {
                broadcast_event_shared(
                    shared,
                    "ui",
                    "ui.disconnected",
                    false,
                    json!({
                        "pid": dead_pid,
                        "connected": status.connected,
                        "clients": status.clients,
                    }),
                );
            }
        }
    }

    if delivered_count == 0 {
        return Err(RpcError::new(
            ErrorCode::GuiNotConnected,
            format!(
                "MiDisplayUI disconnected before receiving '{action}'; start MiDisplayUI or pass --launch-ui"
            ),
        ));
    }

    Ok(UiDirectiveDelivery {
        delivered: true,
        recipients: delivered_count,
        request_id,
        action: action.to_owned(),
        surface,
        launched_ui: false,
        already_closed: false,
    })
}

fn dispatch_request(
    shared: &ServerShared,
    caller: &CallerContext,
    method: &str,
    params: &Value,
    writer: &Arc<Mutex<IpcStream>>,
    sub_id: &mut Option<u64>,
    gui_session_id: &mut Option<u64>,
) -> Result<Value, RpcError> {
    match method {
        "rpc.hello" => {
            let requested_ver = params
                .get("protocol_version")
                .and_then(|v| v.as_u64())
                .unwrap_or(PROTOCOL_VERSION as u64);
            if requested_ver != PROTOCOL_VERSION as u64 {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    format!(
                        "unsupported protocol_version {requested_ver} (server supports {PROTOCOL_VERSION})"
                    ),
                ));
            }
            // Register GUI clients ONLY on the primary control channel with Human actor
            // (never on restricted Agent channel or cooperative `--actor agent`!).
            if caller.channel == IpcChannelKind::Control
                && caller.effective_actor == ActorRole::Human
                && caller.client_kind == "gui"
            {
                let client_version = params
                    .get("client_version")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_owned();
                let mut newly_registered = false;
                {
                    let mut guis = shared.gui_clients.lock().unwrap();
                    if let Some(existing_id) = *gui_session_id {
                        if let Some(entry) = guis.iter_mut().find(|g| g.id == existing_id) {
                            entry.client_version = client_version;
                        }
                    } else {
                        let id = shared.next_gui_id.fetch_add(1, Ordering::AcqRel);
                        guis.push(GuiClientEntry {
                            id,
                            pid: caller.peer_pid,
                            client_version,
                            writer: Arc::clone(writer),
                            open_windows: Vec::new(),
                            active_page: None,
                        });
                        *gui_session_id = Some(id);
                        newly_registered = true;
                    }
                    shared.gui_connect_cv.notify_all();
                }
                if newly_registered {
                    let status = build_ui_status(shared);
                    broadcast_event_shared(
                        shared,
                        "ui",
                        "ui.connected",
                        false,
                        json!({
                            "pid": caller.peer_pid,
                            "connected": status.connected,
                            "clients": status.clients,
                        }),
                    );
                }
            } else if let Some(existing_id) = gui_session_id.take() {
                let removed = {
                    let mut guis = shared.gui_clients.lock().unwrap();
                    let before = guis.len();
                    guis.retain(|g| g.id != existing_id);
                    guis.len() != before
                };
                if removed {
                    let status = build_ui_status(shared);
                    broadcast_event_shared(
                        shared,
                        "ui",
                        "ui.disconnected",
                        false,
                        json!({
                            "pid": caller.peer_pid,
                            "connected": status.connected,
                            "clients": status.clients,
                        }),
                    );
                }
            }
            let host_id = if !shared.engine_info.host_id.is_empty() {
                shared.engine_info.host_id.clone()
            } else {
                shared.storage.state_snapshot().host_id
            };
            Ok(json!({
                "protocol_version": PROTOCOL_VERSION,
                "engine_version": shared.engine_info.engine_version,
                "commit": shared.engine_info.commit,
                "host_id": host_id,
                "platform": shared.engine_info.platform,
                "mode": shared.engine_info.mode,
                "channel": caller.channel.as_str(),
                "effective_actor": caller.effective_actor.as_str(),
                "gui_registered": gui_session_id.is_some(),
                "capabilities": ["ndjson", "events", "dual_channel", "config_v1", "ui_directives", "snapshot_v1"],
            }))
        }
        "ui.status" => {
            let status = build_ui_status(shared);
            serde_json::to_value(&status)
                .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))
        }
        "ui.report_state" => {
            if caller.channel != IpcChannelKind::Control
                || caller.effective_actor != ActorRole::Human
            {
                return Err(RpcError::new(
                    ErrorCode::AgentGateDenied,
                    "ui.report_state is forbidden for AI Agent callers",
                ));
            }
            let Some(gid) = *gui_session_id else {
                return Err(RpcError::new(
                    ErrorCode::InvalidParams,
                    "ui.report_state requires prior rpc.hello with client_kind=\"gui\"",
                ));
            };
            let report: UiReportStateParams =
                serde_json::from_value(params.clone()).map_err(|e| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        format!("invalid ui.report_state params: {e}"),
                    )
                })?;
            {
                let mut guis = shared.gui_clients.lock().unwrap();
                if let Some(entry) = guis.iter_mut().find(|g| g.id == gid) {
                    entry.open_windows = report.open_windows;
                    entry.active_page = report.active_page;
                }
            }
            let status = build_ui_status(shared);
            let status_val = serde_json::to_value(&status)
                .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))?;
            broadcast_event_shared(shared, "ui", "ui.state_changed", false, status_val.clone());
            Ok(status_val)
        }
        "ui.open"
        | "ui.close"
        | "ui.toggle"
        | "ui.quit"
        | "ui.preview_hud"
        | "ui.test_notice" => handle_builtin_ui_directive_rpc(shared, caller, method, params),
        "events.subscribe" => {
            let topics_vec: Vec<String> = params
                .get("topics")
                .and_then(|v| v.as_array())
                .map(|arr| {
                    arr.iter()
                        .filter_map(|v| v.as_str().map(ToOwned::to_owned))
                        .collect()
                })
                .filter(|v: &Vec<String>| !v.is_empty())
                .unwrap_or_else(|| vec!["all".to_owned()]);
            let topics_set: BTreeSet<String> = topics_vec.iter().cloned().collect();

            {
                let mut subs = shared.subscribers.lock().unwrap();
                if let Some(existing_id) = *sub_id {
                    if let Some(entry) = subs.iter_mut().find(|e| e.id == existing_id) {
                        entry.topics.extend(topics_set);
                    }
                } else {
                    let id = shared.next_sub_id.fetch_add(1, Ordering::AcqRel);
                    subs.push(SubscriberEntry {
                        id,
                        writer: Arc::clone(writer),
                        topics: topics_set,
                    });
                    *sub_id = Some(id);
                }
            }

            let include_snapshot = params
                .get("include_snapshot")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let snapshot = if include_snapshot {
                (shared.dispatch)(caller, "state.snapshot", &json!({})).ok()
            } else {
                None
            };
            Ok(json!({
                "subscribed": true,
                "topics": topics_vec,
                "snapshot": snapshot,
            }))
        }
        "events.unsubscribe" => {
            let remove_topics: Vec<String> = params
                .get("topics")
                .and_then(|v| v.as_array())
                .map(|arr| {
                    arr.iter()
                        .filter_map(|v| v.as_str().map(ToOwned::to_owned))
                        .collect()
                })
                .unwrap_or_default();

            if let Some(existing_id) = *sub_id {
                let mut subs = shared.subscribers.lock().unwrap();
                if remove_topics.is_empty() {
                    subs.retain(|s| s.id != existing_id);
                    *sub_id = None;
                } else if let Some(entry) = subs.iter_mut().find(|e| e.id == existing_id) {
                    for t in &remove_topics {
                        entry.topics.remove(t);
                    }
                    if entry.topics.is_empty() {
                        subs.retain(|s| s.id != existing_id);
                        *sub_id = None;
                    }
                }
            }
            Ok(json!({ "unsubscribed": true }))
        }
        // Built-in Schema v1 config domain handlers backed directly by StorageManager.
        "config.get"
        | "config.set"
        | "config.unset"
        | "config.validate"
        | "config.reload"
        | "config.export"
        | "config.import"
        | "config.migrate" => handle_builtin_config_rpc(shared, caller, method, params),
        _ => (shared.dispatch)(caller, method, params),
    }
}

fn handle_builtin_ui_directive_rpc(
    shared: &ServerShared,
    caller: &CallerContext,
    method: &str,
    params: &Value,
) -> Result<Value, RpcError> {
    // Fail-closed AgentGate boundary (§4.2): mutating/visual `ui.*` directives require explicit
    // host authorization when invoked by an AI Agent.
    if caller.effective_actor == ActorRole::Agent {
        match (shared.dispatch)(caller, method, params) {
            Ok(v) => return Ok(v),
            Err(e) if e.error_code() == ErrorCode::MethodNotFound => {
                return Err(RpcError::new(
                    ErrorCode::AgentGateDenied,
                    format!(
                        "UI directive '{method}' denied for AI Agent without active Interactive AgentGate authorization"
                    ),
                ));
            }
            Err(e) => return Err(e),
        }
    }

    let surface = validate_optional_ui_surface(params)?;
    let dry_run = params
        .get("dry_run")
        .and_then(|v| v.as_bool())
        .unwrap_or(false);
    let launch_ui = params
        .get("launch_ui")
        .and_then(|v| v.as_bool())
        .unwrap_or(false);

    if dry_run {
        let connected = !shared.gui_clients.lock().unwrap().is_empty();
        if !connected && !launch_ui && !matches!(method, "ui.close" | "ui.quit") {
            return Err(RpcError::new(
                ErrorCode::GuiNotConnected,
                format!(
                    "MiDisplayUI is not connected for '{method}'; start MiDisplayUI or pass --launch-ui"
                ),
            ));
        }
        return Ok(json!({
            "dry_run": true,
            "action": method,
            "surface": surface,
            "connected": connected,
            "would_launch_ui": !connected && launch_ui && !matches!(method, "ui.close" | "ui.quit"),
        }));
    }

    match send_ui_directive_shared(shared, method, params) {
        Ok(delivery) => serde_json::to_value(&delivery)
            .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string())),
        Err(err) if err.error_code() == ErrorCode::GuiNotConnected => {
            if matches!(method, "ui.close" | "ui.quit") {
                let delivery = UiDirectiveDelivery {
                    delivered: false,
                    recipients: 0,
                    request_id: 0,
                    action: method.to_owned(),
                    surface,
                    launched_ui: false,
                    already_closed: true,
                };
                return serde_json::to_value(&delivery)
                    .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()));
            }
            if !launch_ui {
                return Err(err);
            }

            // `launch_ui == true`: ask host engine to launch MiDisplayUI via `"ui.launch"`.
            let launch_params = json!({
                "action": method,
                "surface": surface,
                "params": params,
            });
            let host_resp = match (shared.dispatch)(caller, "ui.launch", &launch_params) {
                Ok(v) => v,
                Err(e) if e.error_code() == ErrorCode::MethodNotFound => {
                    return Err(RpcError::new(
                        ErrorCode::GuiNotConnected,
                        format!(
                            "MiDisplayUI is not connected for '{method}' and engine host has no ui.launch handler"
                        ),
                    ));
                }
                Err(e) => return Err(e),
            };

            let timeout = Duration::from_millis(
                shared.ui_launch_timeout_ms.load(Ordering::Acquire).max(50),
            );
            let deadline = Instant::now() + timeout;
            {
                let mut guis = shared.gui_clients.lock().unwrap();
                while guis.is_empty() && !shared.shutdown.load(Ordering::Acquire) {
                    let rem = deadline.saturating_duration_since(Instant::now());
                    if rem.is_zero() {
                        break;
                    }
                    let (next_guard, wait_res) =
                        shared.gui_connect_cv.wait_timeout(guis, rem).unwrap();
                    guis = next_guard;
                    if wait_res.timed_out() {
                        break;
                    }
                }
            }

            match send_ui_directive_shared(shared, method, params) {
                Ok(mut delivery) => {
                    delivery.launched_ui = true;
                    serde_json::to_value(&delivery)
                        .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))
                }
                Err(_) if host_resp.get("handled").and_then(|v| v.as_bool()) == Some(true) => {
                    Ok(json!({
                        "delivered": false,
                        "recipients": 0,
                        "request_id": 0,
                        "action": method,
                        "surface": surface,
                        "launched_ui": true,
                        "handled_by_host": true,
                        "host": host_resp,
                    }))
                }
                Err(_) => Err(RpcError::with_details(
                    ErrorCode::GuiNotConnected,
                    format!(
                        "launched MiDisplayUI for '{method}', but no GUI client connected within {}ms",
                        timeout.as_millis()
                    ),
                    json!({
                        "launched_ui": true,
                        "timed_out": true,
                    }),
                )),
            }
        }
        Err(err) => Err(err),
    }
}

fn handle_builtin_config_rpc(
    shared: &ServerShared,
    caller: &CallerContext,
    method: &str,
    params: &Value,
) -> Result<Value, RpcError> {
    let is_mutating = !is_agent_readonly_method(method, params);

    // Fail-closed security invariant (§4.2): on Agent channel or Agent actor, give host
    // `AgentGate` first refusal on mutating config RPCs; if host does not explicitly approve
    // (`MethodNotFound`), reject with `AGENT_GATE_DENIED`.
    if is_mutating && caller.effective_actor == ActorRole::Agent {
        match (shared.dispatch)(caller, method, params) {
            Ok(v) => return Ok(v),
            Err(e) if e.error_code() == ErrorCode::MethodNotFound => {
                return Err(RpcError::new(
                    ErrorCode::AgentGateDenied,
                    format!(
                        "mutating method '{method}' denied for AI Agent without active Interactive AgentGate authorization"
                    ),
                ));
            }
            Err(e) => return Err(e),
        }
    }

    match method {
        "config.get" => {
            let key = params.get("key").and_then(|v| v.as_str());
            let val = shared.storage.config_get(key)?;
            Ok(json!({
                "key": key,
                "value": val,
                "path": shared.storage.paths().config_file,
            }))
        }
        "config.set" => {
            let dry_run = params
                .get("dry_run")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let entries_obj = params
                .get("entries")
                .and_then(|v| v.as_object())
                .ok_or_else(|| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        "config.set requires an 'entries' object",
                    )
                })?;
            let mut entries = BTreeMap::new();
            for (k, v) in entries_obj {
                entries.insert(k.clone(), v.clone());
            }
            let (cfg, changed) = shared.storage.config_set(&entries, dry_run, false)?;
            Ok(json!({
                "dry_run": dry_run,
                "changed_sections": changed,
                "config": cfg,
            }))
        }
        "config.unset" => {
            let keys: Vec<String> = params
                .get("keys")
                .and_then(|v| v.as_array())
                .map(|arr| {
                    arr.iter()
                        .filter_map(|v| v.as_str().map(ToOwned::to_owned))
                        .collect()
                })
                .ok_or_else(|| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        "config.unset requires a 'keys' string array",
                    )
                })?;
            let (cfg, changed) = shared.storage.config_unset(&keys, false)?;
            Ok(json!({
                "changed_sections": changed,
                "config": cfg,
            }))
        }
        "config.validate" => {
            let text = if let Some(s) = params.get("toml_text").and_then(|v| v.as_str()) {
                s.to_owned()
            } else {
                let path = shared.storage.paths().config_file.clone();
                if path.exists() {
                    std::fs::read_to_string(&path).map_err(|e| {
                        RpcError::new(ErrorCode::InternalError, format!("read config.toml: {e}"))
                    })?
                } else {
                    shared.storage.export_config("toml")?
                }
            };
            match parse_and_validate_toml(&text) {
                Ok(_) => Ok(json!({ "valid": true, "errors": [] })),
                Err(errors) => Ok(json!({ "valid": false, "errors": errors })),
            }
        }
        "config.reload" => {
            let (cfg, changed) = shared.storage.reload_from_disk("rpc")?;
            Ok(json!({
                "reloaded": true,
                "changed_sections": changed,
                "config": cfg,
            }))
        }
        "config.export" => {
            let format = params
                .get("format")
                .and_then(|v| v.as_str())
                .unwrap_or("toml");
            let content = shared.storage.export_config(format)?;
            Ok(json!({
                "format": format,
                "content": content,
            }))
        }
        "config.import" => {
            let format = params
                .get("format")
                .and_then(|v| v.as_str())
                .unwrap_or("toml");
            let content = params
                .get("content")
                .and_then(|v| v.as_str())
                .ok_or_else(|| {
                    RpcError::new(
                        ErrorCode::InvalidParams,
                        "config.import requires a 'content' string",
                    )
                })?;
            let replace = params
                .get("replace")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let dry_run = params
                .get("dry_run")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let (cfg, changed) = shared
                .storage
                .import_config(content, format, replace, dry_run)?;
            Ok(json!({
                "imported": !dry_run,
                "dry_run": dry_run,
                "changed_sections": changed,
                "config": cfg,
            }))
        }
        "config.migrate" => {
            // If host implements native live export of UserDefaults / Registry, delegate first
            // when `legacy_snapshot` wasn't passed explicitly by caller. Propagate real host errors;
            // only fall back to built-in migration on `MethodNotFound`.
            if params.get("legacy_snapshot").is_none() {
                match (shared.dispatch)(caller, "config.migrate", params) {
                    Ok(host_res) => return Ok(host_res),
                    Err(e) if e.error_code() == ErrorCode::MethodNotFound => {}
                    Err(e) => return Err(e),
                }
            }
            let source_str = params
                .get("source")
                .and_then(|v| v.as_str())
                .unwrap_or(if cfg!(windows) {
                    "windows_registry"
                } else {
                    "macos_defaults"
                });
            let source = LegacySource::parse(source_str)?;
            let snapshot = params
                .get("legacy_snapshot")
                .cloned()
                .unwrap_or_else(|| json!({}));
            let check_only = params
                .get("check_only")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let force = params
                .get("force")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let report = shared
                .storage
                .migrate_legacy(source, &snapshot, check_only, force)?;
            serde_json::to_value(&report)
                .map_err(|e| RpcError::new(ErrorCode::InternalError, e.to_string()))
        }
        _ => Err(RpcError::new(
            ErrorCode::MethodNotFound,
            format!("method not found: {method}"),
        )),
    }
}

fn write_response(writer: &Arc<Mutex<IpcStream>>, resp: &RpcResponse) -> io::Result<()> {
    let mut line = serde_json::to_string(resp)
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e))?;
    line.push('\n');
    let mut guard = writer.lock().unwrap();
    guard.write_all(line.as_bytes())?;
    guard.flush()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::client::{ControlClient, ControlSession, ServerPush};
    use crate::paths::StoragePaths;

    #[test]
    fn cooperative_agent_cannot_register_as_gui_or_call_report_state() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths).unwrap());
        let server = ControlServer::new(
            EngineInfo::default(),
            storage,
            Arc::new(|_, method, _| {
                Err(RpcError::new(
                    ErrorCode::MethodNotFound,
                    format!("unknown {method}"),
                ))
            }),
        );
        server.start().unwrap();

        // Cooperative `--actor agent` on the primary control channel MUST NOT register as GUI!
        let mut coop_agent =
            ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        let hello = coop_agent.hello("gui", "1.0.0", Some("agent")).unwrap();
        assert_eq!(hello["effective_actor"], "agent");
        assert_eq!(hello["gui_registered"], false);
        assert!(!server.has_gui_client());

        let rep_err = coop_agent
            .call(
                "ui.report_state",
                json!({ "open_windows": ["center"], "active_page": "displays" }),
            )
            .unwrap_err()
            .to_rpc_error();
        assert_eq!(rep_err.error_code(), ErrorCode::AgentGateDenied);

        // Even an already-registered Human GUI session sending `_actor: "agent"` on `ui.report_state` is denied,
        // and re-helloing as `actor: "agent"` revokes its GUI registration.
        let mut human_gui =
            ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        let hh = human_gui.hello("gui", "1.0.0", Some("human")).unwrap();
        assert_eq!(hh["gui_registered"], true);
        assert!(server.has_gui_client());

        let per_req_err = human_gui
            .call(
                "ui.report_state",
                json!({ "open_windows": ["center"], "_actor": "agent" }),
            )
            .unwrap_err()
            .to_rpc_error();
        assert_eq!(per_req_err.error_code(), ErrorCode::AgentGateDenied);

        let downgrade = human_gui.hello("gui", "1.0.0", Some("agent")).unwrap();
        assert_eq!(downgrade["gui_registered"], false);
        assert!(!server.has_gui_client());

        server.stop();
    }

    #[test]
    fn config_migrate_readonly_check_and_host_error_propagation() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths).unwrap());

        let fail_host = Arc::new(AtomicBool::new(false));
        let fail_host_cb = Arc::clone(&fail_host);

        let server = ControlServer::new(
            EngineInfo::default(),
            storage,
            Arc::new(move |_caller, method, _params| {
                if method == "config.migrate" && fail_host_cb.load(Ordering::Acquire) {
                    return Err(RpcError::new(
                        ErrorCode::PermissionDenied,
                        "host denied legacy migration export",
                    ));
                }
                Err(RpcError::new(
                    ErrorCode::MethodNotFound,
                    format!("unknown {method}"),
                ))
            }),
        );
        server.start().unwrap();

        // 1. On Agent channel: `config.migrate` with `check_only: true` is read-only and succeeds,
        //    whereas `check_only: false` (mutating) is fail-closed with `AGENT_GATE_DENIED`.
        let mut agent =
            ControlClient::connect(server.agent_endpoint(), Duration::from_secs(3)).unwrap();
        agent.hello("agent", "1.0.0", None).unwrap();

        let ro_res = agent
            .call(
                "config.migrate",
                json!({
                    "source": "macos_defaults",
                    "check_only": true,
                    "legacy_snapshot": {}
                }),
            )
            .unwrap();
        assert_eq!(ro_res["migrated"], false);
        assert_eq!(ro_res["legacy_preserved"], true);

        let mut_err = agent
            .call(
                "config.migrate",
                json!({
                    "source": "macos_defaults",
                    "check_only": false,
                    "legacy_snapshot": {}
                }),
            )
            .unwrap_err()
            .to_rpc_error();
        assert_eq!(mut_err.error_code(), ErrorCode::AgentGateDenied);

        // 2. When host returns a real error (not MethodNotFound) for `config.migrate` without
        //    `legacy_snapshot`, the server propagates that error instead of swallowing it.
        fail_host.store(true, Ordering::Release);
        let mut ctrl =
            ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        ctrl.hello("cli", "1.0.0", None).unwrap();
        let prop_err = ctrl
            .call("config.migrate", json!({ "check_only": true }))
            .unwrap_err()
            .to_rpc_error();
        assert_eq!(prop_err.error_code(), ErrorCode::PermissionDenied);
        assert!(prop_err.message.contains("host denied"));

        server.stop();
    }

    #[test]
    fn dead_gui_writer_pruned_by_send_ui_directive_emits_ui_disconnected_event() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths).unwrap());
        let server = ControlServer::new(
            EngineInfo::default(),
            storage,
            Arc::new(|_, method, _| {
                Err(RpcError::new(
                    ErrorCode::MethodNotFound,
                    format!("unknown {method}"),
                ))
            }),
        );
        server.start().unwrap();

        // Subscribe to `ui` events on a separate observer session.
        let observer =
            ControlSession::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        observer.hello("cli", "1.0.0", None).unwrap();
        observer.subscribe_events(&["ui".into()], false).unwrap();

        // Create a real IpcStream whose peer end is immediately closed so writing fails deterministically.
        let dummy_paths = StoragePaths::resolve_isolated(&tmp.path().join("dummy")).unwrap();
        let dummy_listener = IpcListener::bind(&dummy_paths.control_endpoint).unwrap();
        let dead_stream =
            IpcStream::connect(&dummy_paths.control_endpoint, Duration::from_secs(2)).unwrap();
        // Accept and immediately drop the peer stream + listener so `dead_stream` is broken.
        let peer_stream = loop {
            if let Some((s, _)) = dummy_listener.accept_nonblocking().unwrap() {
                break s;
            }
            std::thread::sleep(Duration::from_millis(5));
        };
        peer_stream.shutdown_both();
        drop(peer_stream);
        drop(dummy_listener);
        dead_stream.shutdown_both();

        // Inject the dead GUI client entry directly into `shared.gui_clients` (simulating a
        // dead writer discovered during `send_ui_directive` prior to connection-loop exit).
        {
            let mut guis = server.shared.gui_clients.lock().unwrap();
            guis.push(GuiClientEntry {
                id: 999,
                pid: 42424,
                client_version: "dead-gui".into(),
                writer: Arc::new(Mutex::new(dead_stream)),
                open_windows: vec!["center".into()],
                active_page: Some("displays".into()),
            });
        }
        assert!(server.has_gui_client());

        let err = server
            .send_ui_directive("ui.open", &json!({ "surface": "center" }))
            .unwrap_err();
        assert_eq!(err.error_code(), ErrorCode::GuiNotConnected);
        assert!(!server.has_gui_client());

        // Observer MUST receive `ui.disconnected` (`structural: false`) for pid 42424!
        let push = observer.recv_push_timeout(Duration::from_secs(2)).unwrap();
        match push {
            ServerPush::Event(ev) => {
                assert_eq!(ev.topic, "ui");
                assert_eq!(ev.kind, "ui.disconnected");
                assert!(!ev.structural);
                assert_eq!(ev.payload["pid"], 42424);
                assert_eq!(ev.payload["connected"], false);
            }
            other => panic!("expected ui.disconnected Event, got {other:?}"),
        }

        observer.close();
        server.stop();
    }

    #[test]
    fn phase3_agent_channel_forces_ai_agent_and_readonly_classifier_blocks_sensitive_methods() {
        use midisplay_proto::{
            MdIntentOrigin, MD_INTENT_FLAG_CLI_ORIGIN, MD_INTENT_FLAG_USER_CONFIRMED,
        };

        // Verify canonical read-only classifier (§3.3 / §4.2):
        assert!(!is_agent_readonly_method("daemon.stop", &json!({})));
        assert!(!is_agent_readonly_method("config.set", &json!({})));
        assert!(!is_agent_readonly_method("display.set_brightness", &json!({})));
        assert!(!is_agent_readonly_method("clipboard.history", &json!({})));
        assert!(!is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": "/tmp/out.jsonl" })
        ));
        assert!(!is_agent_readonly_method(
            "config.migrate",
            &json!({ "check_only": false })
        ));
        assert!(!is_agent_readonly_method("config.migrate", &json!({})));

        assert!(is_agent_readonly_method("agent.status", &json!({})));
        assert!(is_agent_readonly_method("agent.audit_verify", &json!({})));
        assert!(is_agent_readonly_method("agent.audit_export", &json!({})));
        assert!(is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": null })
        ));
        assert!(is_agent_readonly_method(
            "config.migrate",
            &json!({ "check_only": true })
        ));

        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths).unwrap());

        let captured = Arc::new(Mutex::new(Vec::<(IpcChannelKind, ActorRole, u32, String)>::new()));
        let captured_cb = Arc::clone(&captured);

        let server = ControlServer::new(
            EngineInfo::default(),
            storage,
            Arc::new(move |caller, method, params| {
                captured_cb.lock().unwrap().push((
                    caller.channel,
                    caller.effective_actor,
                    caller.intent_flags,
                    method.to_owned(),
                ));
                if caller.effective_actor == ActorRole::Agent
                    && !is_agent_readonly_method(method, params)
                {
                    return Err(RpcError::new(
                        ErrorCode::AgentGateDenied,
                        format!("agent denied for {method}"),
                    ));
                }
                Ok(json!({ "ok": true, "method": method }))
            }),
        );
        server.start().unwrap();

        let mut agent =
            ControlClient::connect(server.agent_endpoint(), Duration::from_secs(3)).unwrap();
        let hello = agent.hello("gui", "3.0.0", Some("human")).unwrap();
        assert_eq!(hello["channel"], "agent");
        assert_eq!(hello["effective_actor"], "agent");
        assert_eq!(hello["gui_registered"], false);
        assert!(!server.has_gui_client());

        for (method, params) in [
            ("ui.report_state", json!({ "open_windows": ["center"] })),
            ("ui.open", json!({ "surface": "center" })),
            ("daemon.stop", json!({ "graceful": true })),
            ("config.set", json!({ "entries": { "ui.theme": "soft" } })),
            ("display.set_brightness", json!({ "target": "@selected", "value": 40 })),
            ("clipboard.history", json!({ "limit": 10 })),
            ("agent.audit_export", json!({ "output_path": "/tmp/denied.jsonl" })),
            ("config.migrate", json!({ "check_only": false, "legacy_snapshot": {} })),
        ] {
            let err = agent
                .call(method, params)
                .expect_err(&format!("{method} must be blocked on agent channel"))
                .to_rpc_error();
            assert_eq!(err.error_code(), ErrorCode::AgentGateDenied, "method={method}");
        }

        // Verify every host-dispatched call on agent channel carried forced AiAgent + CLI flag & NO USER_CONFIRMED.
        let calls = captured.lock().unwrap();
        assert!(!calls.is_empty());
        for (ch, actor, flags, method) in calls.iter() {
            assert_eq!(*ch, IpcChannelKind::Agent, "method={method}");
            assert_eq!(*actor, ActorRole::Agent, "method={method}");
            assert_eq!(
                MdIntentOrigin::from_flags(*flags),
                MdIntentOrigin::AiAgent,
                "method={method}"
            );
            assert_ne!(*flags & MD_INTENT_FLAG_CLI_ORIGIN, 0, "method={method}");
            assert_eq!(*flags & MD_INTENT_FLAG_USER_CONFIRMED, 0, "method={method}");
        }

        server.stop();
    }
}
