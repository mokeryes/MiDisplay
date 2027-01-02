//! Dual-channel JSON-RPC 2.0 NDJSON Server (`control` + restricted `agent` channels)
//! embeddable by Swift/C++ engine hosts and standalone Rust tests (§3.2, §3.4).

use crate::ipc_os::{IpcListener, IpcStream, PeerIdentity};
use crate::migration::LegacySource;
use crate::protocol::{
    ActorRole, CallerContext, ErrorCode, EventEnvelope, IpcChannelKind, RpcError, RpcId,
    RpcNotification, RpcRequest, RpcResponse, MAX_FRAME_BYTES, PROTOCOL_VERSION,
};
use crate::storage::{ConfigChangeEvent, StorageManager};
use crate::toml_store::parse_and_validate_toml;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, BTreeSet};
use std::io::{self, BufRead, BufReader, Write};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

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

struct ServerShared {
    engine_info: EngineInfo,
    storage: Arc<StorageManager>,
    dispatch: RpcDispatchFn,
    shutdown: AtomicBool,
    event_seq: AtomicU64,
    next_sub_id: AtomicU64,
    subscribers: Mutex<Vec<SubscriberEntry>>,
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
                next_sub_id: AtomicU64::new(1),
                subscribers: Mutex::new(Vec::new()),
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

        // Shut down subscribed client streams to unblock any `watch` loops.
        {
            let mut subs = self.shared.subscribers.lock().unwrap();
            for sub in subs.drain(..) {
                if let Ok(stream) = sub.writer.lock() {
                    stream.shutdown_both();
                }
            }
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
}

fn dispatch_request(
    shared: &ServerShared,
    caller: &CallerContext,
    method: &str,
    params: &Value,
    writer: &Arc<Mutex<IpcStream>>,
    sub_id: &mut Option<u64>,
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
                "capabilities": ["ndjson", "events", "dual_channel", "config_v1"],
            }))
        }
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

fn handle_builtin_config_rpc(
    shared: &ServerShared,
    caller: &CallerContext,
    method: &str,
    params: &Value,
) -> Result<Value, RpcError> {
    let is_mutating = matches!(
        method,
        "config.set" | "config.unset" | "config.reload" | "config.import" | "config.migrate"
    );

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
            // when `legacy_snapshot` wasn't passed explicitly by caller.
            if params.get("legacy_snapshot").is_none() {
                if let Ok(host_res) = (shared.dispatch)(caller, "config.migrate", params) {
                    return Ok(host_res);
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
