//! Synchronous request/response & streaming `watch` JSON-RPC 2.0 NDJSON client (§3.2, §3.4).

use crate::ipc_os::IpcStream;
use crate::protocol::{
    ErrorCode, EventEnvelope, RpcError, RpcId, RpcNotification, RpcRequest, RpcResponse,
    MAX_FRAME_BYTES, PROTOCOL_VERSION,
};
use crate::server::{read_bounded_ndjson_line, FrameRead};
use crate::snapshot::{UiDirective, UiStatusSnapshot};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::io::{self, BufReader, Write};
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

/// Client-side error distinguishing IPC unavailability, timeouts, protocol violations, and RPC errors.
#[derive(Debug)]
pub enum ControlClientError {
    NotRunning(String),
    Timeout(String),
    Io(io::Error),
    Protocol(String),
    Rpc(RpcError),
}

impl ControlClientError {
    pub fn to_rpc_error(&self) -> RpcError {
        match self {
            Self::NotRunning(msg) => RpcError::new(ErrorCode::EngineNotRunning, msg.clone()),
            Self::Timeout(msg) => RpcError::new(ErrorCode::Timeout, msg.clone()),
            Self::Io(e) => RpcError::new(ErrorCode::IpcUnavailable, e.to_string()),
            Self::Protocol(msg) => RpcError::new(ErrorCode::InternalError, msg.clone()),
            Self::Rpc(err) => err.clone(),
        }
    }

    pub fn exit_code(&self) -> i32 {
        self.to_rpc_error().exit_code()
    }
}

impl std::fmt::Display for ControlClientError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::NotRunning(s) => write!(f, "engine not running: {s}"),
            Self::Timeout(s) => write!(f, "IPC timeout: {s}"),
            Self::Io(e) => write!(f, "IPC I/O error: {e}"),
            Self::Protocol(s) => write!(f, "JSON-RPC protocol error: {s}"),
            Self::Rpc(e) => write!(f, "{e}"),
        }
    }
}

impl std::error::Error for ControlClientError {}

/// Synchronous + streaming JSON-RPC 2.0 client over local UDS / Windows Named Pipe.
pub struct ControlClient {
    reader: BufReader<IpcStream>,
    writer: IpcStream,
    next_id: i64,
    timeout: Duration,
}

impl ControlClient {
    /// Connects to a local UDS path or Windows Named Pipe endpoint.
    pub fn connect(endpoint: &str, timeout: Duration) -> Result<Self, ControlClientError> {
        let stream = IpcStream::connect(endpoint, timeout).map_err(|e| match e.kind() {
            io::ErrorKind::NotFound
            | io::ErrorKind::ConnectionRefused
            | io::ErrorKind::ConnectionReset => {
                ControlClientError::NotRunning(format!("{endpoint}: {e}"))
            }
            io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock => {
                ControlClientError::Timeout(format!("connect {endpoint}: {e}"))
            }
            _ => ControlClientError::NotRunning(format!("{endpoint}: {e}")),
        })?;
        let writer = stream.try_clone().map_err(ControlClientError::Io)?;
        Ok(Self {
            reader: BufReader::new(stream),
            writer,
            next_id: 1,
            timeout,
        })
    }

    /// Performs the initial `rpc.hello` handshake.
    pub fn hello(
        &mut self,
        client_kind: &str,
        client_version: &str,
        actor: Option<&str>,
    ) -> Result<Value, ControlClientError> {
        let mut params = json!({
            "protocol_version": PROTOCOL_VERSION,
            "client_kind": client_kind,
            "client_version": client_version,
        });
        if let Some(a) = actor {
            params["actor"] = json!(a);
        }
        self.call("rpc.hello", params)
    }

    /// Sends one JSON-RPC 2.0 request and waits for the matching response frame.
    pub fn call(&mut self, method: &str, params: Value) -> Result<Value, ControlClientError> {
        let id_num = self.next_id;
        self.next_id = self.next_id.saturating_add(1);
        let req = RpcRequest::new(RpcId::Number(id_num), method, params);
        let mut line = serde_json::to_string(&req)
            .map_err(|e| ControlClientError::Protocol(e.to_string()))?;
        if line.len() > MAX_FRAME_BYTES {
            return Err(ControlClientError::Rpc(RpcError::new(
                ErrorCode::InvalidParams,
                format!("request exceeds {MAX_FRAME_BYTES} byte limit"),
            )));
        }
        line.push('\n');
        self.writer
            .write_all(line.as_bytes())
            .and_then(|_| self.writer.flush())
            .map_err(ControlClientError::Io)?;

        self.reader
            .get_ref()
            .set_read_timeout(Some(self.timeout))
            .map_err(ControlClientError::Io)?;

        loop {
            match read_bounded_ndjson_line(&mut self.reader) {
                Ok(FrameRead::Eof) => {
                    return Err(ControlClientError::Io(io::Error::new(
                        io::ErrorKind::UnexpectedEof,
                        "server closed IPC connection",
                    )));
                }
                Ok(FrameRead::TooLarge) => {
                    return Err(ControlClientError::Protocol(
                        "server response exceeded 4 MiB frame cap".to_owned(),
                    ));
                }
                Ok(FrameRead::Line(resp_line)) => {
                    let trimmed = resp_line.trim();
                    if trimmed.is_empty() {
                        continue;
                    }
                    let val: Value = serde_json::from_str(trimmed).map_err(|e| {
                        ControlClientError::Protocol(format!("invalid JSON frame: {e}"))
                    })?;
                    // Skip server push notifications while awaiting a response.
                    if val.get("id").is_none() && val.get("method").is_some() {
                        continue;
                    }
                    let resp: RpcResponse = serde_json::from_value(val).map_err(|e| {
                        ControlClientError::Protocol(format!("invalid JSON-RPC response: {e}"))
                    })?;
                    if resp.id != RpcId::Number(id_num) && resp.id != RpcId::Null {
                        continue;
                    }
                    if let Some(err) = resp.error {
                        return Err(ControlClientError::Rpc(err));
                    }
                    return Ok(resp.result.unwrap_or(Value::Null));
                }
                Err(e)
                    if matches!(
                        e.kind(),
                        io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock
                    ) =>
                {
                    return Err(ControlClientError::Timeout(format!(
                        "RPC '{method}' timed out after {}ms",
                        self.timeout.as_millis()
                    )));
                }
                Err(e) => return Err(ControlClientError::Io(e)),
            }
        }
    }

    /// Subscribes to `topics` and streams incoming `EventEnvelope` push notifications until EOF
    /// or until `on_event` returns `false`.
    /// Returns the optional initial snapshot when `include_snapshot == true`.
    pub fn subscribe_and_watch<F>(
        &mut self,
        topics: &[String],
        include_snapshot: bool,
        mut on_event: F,
    ) -> Result<(), ControlClientError>
    where
        F: FnMut(EventEnvelope) -> bool,
    {
        let sub_res = self.call(
            "events.subscribe",
            json!({
                "topics": topics,
                "include_snapshot": include_snapshot,
            }),
        )?;

        if include_snapshot {
            if let Some(snap) = sub_res.get("snapshot").filter(|v| !v.is_null()) {
                let keep_going = on_event(EventEnvelope {
                    seq: 0,
                    ts_utc_ms: 0,
                    topic: "snapshot".to_owned(),
                    kind: "state.snapshot".to_owned(),
                    structural: true,
                    payload: snap.clone(),
                });
                if !keep_going {
                    return Ok(());
                }
            }
        }

        // Streaming mode: remove short read timeout so idle watch streams wait indefinitely.
        self.reader
            .get_ref()
            .set_read_timeout(None)
            .map_err(ControlClientError::Io)?;

        loop {
            match read_bounded_ndjson_line(&mut self.reader) {
                Ok(FrameRead::Eof) => return Ok(()),
                Ok(FrameRead::TooLarge) => continue,
                Ok(FrameRead::Line(line)) => {
                    let trimmed = line.trim();
                    if trimmed.is_empty() {
                        continue;
                    }
                    let Ok(notif) = serde_json::from_str::<RpcNotification>(trimmed) else {
                        continue;
                    };
                    if notif.method != "event" {
                        continue;
                    }
                    if let Ok(env) = serde_json::from_value::<EventEnvelope>(notif.params) {
                        if !on_event(env) {
                            return Ok(());
                        }
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(ControlClientError::Io(e)),
            }
        }
    }
}

/// Server-initiated asynchronous push frames delivered over a persistent [`ControlSession`].
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ServerPush {
    Event(EventEnvelope),
    UiDirective(UiDirective),
    Disconnected { reason: String },
}

type PendingMap = BTreeMap<i64, mpsc::Sender<Result<Value, ControlClientError>>>;

struct SessionShared {
    writer: Mutex<IpcStream>,
    pending: Mutex<PendingMap>,
    next_id: AtomicI64,
    connected: AtomicBool,
    closed: AtomicBool,
    default_timeout: Duration,
}

impl SessionShared {
    fn fail_all_pending(&self, reason: &str) {
        let mut map = self.pending.lock().unwrap();
        for (_, tx) in std::mem::take(&mut *map) {
            let _ = tx.send(Err(ControlClientError::Io(io::Error::new(
                io::ErrorKind::BrokenPipe,
                reason.to_owned(),
            ))));
        }
    }

    fn call_with_timeout(
        &self,
        method: &str,
        params: Value,
        timeout: Duration,
    ) -> Result<Value, ControlClientError> {
        if !self.connected.load(Ordering::Acquire) {
            return Err(ControlClientError::Io(io::Error::new(
                io::ErrorKind::NotConnected,
                "IPC session is disconnected",
            )));
        }
        let id_num = self.next_id.fetch_add(1, Ordering::AcqRel);
        let req = RpcRequest::new(RpcId::Number(id_num), method, params);
        let mut line = serde_json::to_string(&req)
            .map_err(|e| ControlClientError::Protocol(e.to_string()))?;
        if line.len() > MAX_FRAME_BYTES {
            return Err(ControlClientError::Rpc(RpcError::new(
                ErrorCode::InvalidParams,
                format!("request exceeds {MAX_FRAME_BYTES} byte limit"),
            )));
        }
        line.push('\n');

        let (tx, rx) = mpsc::channel();
        {
            let mut map = self.pending.lock().unwrap();
            map.insert(id_num, tx);
        }

        let write_res = {
            let mut w = self.writer.lock().unwrap();
            w.write_all(line.as_bytes()).and_then(|_| w.flush())
        };
        if let Err(e) = write_res {
            self.pending.lock().unwrap().remove(&id_num);
            return Err(ControlClientError::Io(e));
        }

        match rx.recv_timeout(timeout) {
            Ok(result) => result,
            Err(mpsc::RecvTimeoutError::Timeout) => {
                self.pending.lock().unwrap().remove(&id_num);
                Err(ControlClientError::Timeout(format!(
                    "RPC '{method}' timed out after {}ms",
                    timeout.as_millis()
                )))
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => {
                self.pending.lock().unwrap().remove(&id_num);
                Err(ControlClientError::Io(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "IPC reader closed before response arrived",
                )))
            }
        }
    }
}

/// Cloneable thread-safe RPC handle tied to a live [`ControlSession`].
/// Allows UI or worker threads to issue blocking JSON-RPC calls concurrently while
/// the session's reader thread continuously streams `event` and `ui.directive` pushes.
#[derive(Clone)]
pub struct ControlSessionHandle {
    shared: Arc<SessionShared>,
}

impl ControlSessionHandle {
    pub fn is_connected(&self) -> bool {
        self.shared.connected.load(Ordering::Acquire)
    }

    pub fn hello(
        &self,
        client_kind: &str,
        client_version: &str,
        actor: Option<&str>,
    ) -> Result<Value, ControlClientError> {
        let mut params = json!({
            "protocol_version": PROTOCOL_VERSION,
            "client_kind": client_kind,
            "client_version": client_version,
        });
        if let Some(a) = actor {
            params["actor"] = json!(a);
        }
        self.call("rpc.hello", params)
    }

    pub fn call(&self, method: &str, params: Value) -> Result<Value, ControlClientError> {
        self.shared
            .call_with_timeout(method, params, self.shared.default_timeout)
    }

    pub fn call_with_timeout(
        &self,
        method: &str,
        params: Value,
        timeout: Duration,
    ) -> Result<Value, ControlClientError> {
        self.shared.call_with_timeout(method, params, timeout)
    }

    pub fn subscribe_events(
        &self,
        topics: &[String],
        include_snapshot: bool,
    ) -> Result<Value, ControlClientError> {
        self.call(
            "events.subscribe",
            json!({
                "topics": topics,
                "include_snapshot": include_snapshot,
            }),
        )
    }

    pub fn report_ui_state(
        &self,
        open_windows: &[String],
        active_page: Option<&str>,
    ) -> Result<UiStatusSnapshot, ControlClientError> {
        let val = self.call(
            "ui.report_state",
            json!({
                "open_windows": open_windows,
                "active_page": active_page,
            }),
        )?;
        serde_json::from_value(val)
            .map_err(|e| ControlClientError::Protocol(format!("decode ui.report_state: {e}")))
    }

    pub fn close(&self) {
        self.shared.closed.store(true, Ordering::Release);
        self.shared.connected.store(false, Ordering::Release);
        if let Ok(w) = self.shared.writer.lock() {
            w.shutdown_both();
        }
        self.shared.fail_all_pending("session closed by client");
    }
}

/// Persistent full-duplex JSON-RPC 2.0 client session for `MiDisplayUI` (`ui-gpui/src/ipc_adapter/`)
/// and long-lived subscribers.
///
/// Runs a single lightweight `std::thread` reader loop (zero `tokio`/`async-std`) that routes:
/// - matching JSON-RPC responses back to concurrent blocking callers via `call()`, and
/// - server push notifications (`event`, `ui.directive`) plus disconnect signals to the caller.
pub struct ControlSession {
    shared: Arc<SessionShared>,
    push_rx: Option<mpsc::Receiver<ServerPush>>,
    reader_thread: Mutex<Option<JoinHandle<()>>>,
}

impl ControlSession {
    /// Connects and delivers server pushes (`Event`, `UiDirective`, `Disconnected`) to an internal
    /// channel readable via [`Self::try_recv_push`], [`Self::recv_push_timeout`], or [`Self::take_push_receiver`].
    pub fn connect(endpoint: &str, timeout: Duration) -> Result<Self, ControlClientError> {
        let (push_tx, push_rx) = mpsc::channel();
        let mut session = Self::connect_internal(
            endpoint,
            timeout,
            Box::new(move |push| {
                let _ = push_tx.send(push);
            }),
        )?;
        session.push_rx = Some(push_rx);
        Ok(session)
    }

    /// Connects and invokes `on_push` immediately on the reader thread for each server push
    /// (`Event`, `UiDirective`, or `Disconnected`).
    pub fn connect_with_callback<F>(
        endpoint: &str,
        timeout: Duration,
        on_push: F,
    ) -> Result<Self, ControlClientError>
    where
        F: Fn(ServerPush) + Send + Sync + 'static,
    {
        Self::connect_internal(endpoint, timeout, Box::new(on_push))
    }

    fn connect_internal(
        endpoint: &str,
        timeout: Duration,
        on_push: Box<dyn Fn(ServerPush) + Send + Sync>,
    ) -> Result<Self, ControlClientError> {
        let stream = IpcStream::connect(endpoint, timeout).map_err(|e| match e.kind() {
            io::ErrorKind::NotFound
            | io::ErrorKind::ConnectionRefused
            | io::ErrorKind::ConnectionReset => {
                ControlClientError::NotRunning(format!("{endpoint}: {e}"))
            }
            io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock => {
                ControlClientError::Timeout(format!("connect {endpoint}: {e}"))
            }
            _ => ControlClientError::NotRunning(format!("{endpoint}: {e}")),
        })?;
        let writer = stream.try_clone().map_err(ControlClientError::Io)?;
        let _ = stream.set_read_timeout(Some(Duration::from_millis(200)));

        let shared = Arc::new(SessionShared {
            writer: Mutex::new(writer),
            pending: Mutex::new(BTreeMap::new()),
            next_id: AtomicI64::new(1),
            connected: AtomicBool::new(true),
            closed: AtomicBool::new(false),
            default_timeout: timeout,
        });

        let reader_shared = Arc::clone(&shared);
        let reader_thread = thread::Builder::new()
            .name("midisplay-ipc-session-rx".into())
            .spawn(move || session_reader_loop(stream, reader_shared, on_push))
            .map_err(ControlClientError::Io)?;

        Ok(Self {
            shared,
            push_rx: None,
            reader_thread: Mutex::new(Some(reader_thread)),
        })
    }

    /// Returns a cloneable `Send + Sync` RPC handle sharing this connection.
    pub fn handle(&self) -> ControlSessionHandle {
        ControlSessionHandle {
            shared: Arc::clone(&self.shared),
        }
    }

    pub fn is_connected(&self) -> bool {
        self.shared.connected.load(Ordering::Acquire)
    }

    pub fn hello(
        &self,
        client_kind: &str,
        client_version: &str,
        actor: Option<&str>,
    ) -> Result<Value, ControlClientError> {
        self.handle().hello(client_kind, client_version, actor)
    }

    pub fn call(&self, method: &str, params: Value) -> Result<Value, ControlClientError> {
        self.handle().call(method, params)
    }

    pub fn call_with_timeout(
        &self,
        method: &str,
        params: Value,
        timeout: Duration,
    ) -> Result<Value, ControlClientError> {
        self.handle().call_with_timeout(method, params, timeout)
    }

    pub fn subscribe_events(
        &self,
        topics: &[String],
        include_snapshot: bool,
    ) -> Result<Value, ControlClientError> {
        self.handle().subscribe_events(topics, include_snapshot)
    }

    pub fn report_ui_state(
        &self,
        open_windows: &[String],
        active_page: Option<&str>,
    ) -> Result<UiStatusSnapshot, ControlClientError> {
        self.handle().report_ui_state(open_windows, active_page)
    }

    /// Non-blocking poll of the next server push (when constructed via [`Self::connect`]).
    pub fn try_recv_push(&self) -> Result<ServerPush, mpsc::TryRecvError> {
        match &self.push_rx {
            Some(rx) => rx.try_recv(),
            None => Err(mpsc::TryRecvError::Disconnected),
        }
    }

    /// Blocking poll with timeout for the next server push (when constructed via [`Self::connect`]).
    pub fn recv_push_timeout(
        &self,
        timeout: Duration,
    ) -> Result<ServerPush, mpsc::RecvTimeoutError> {
        match &self.push_rx {
            Some(rx) => rx.recv_timeout(timeout),
            None => Err(mpsc::RecvTimeoutError::Disconnected),
        }
    }

    /// Moves ownership of the internal push receiver out (e.g. into a UI pump thread).
    pub fn take_push_receiver(&mut self) -> Option<mpsc::Receiver<ServerPush>> {
        self.push_rx.take()
    }

    /// Gracefully closes the IPC stream and joins the background reader thread.
    pub fn close(&self) {
        self.handle().close();
        if let Some(h) = self.reader_thread.lock().unwrap().take() {
            let _ = h.join();
        }
    }
}

impl Drop for ControlSession {
    fn drop(&mut self) {
        self.close();
    }
}

fn session_reader_loop(
    stream: IpcStream,
    shared: Arc<SessionShared>,
    on_push: Box<dyn Fn(ServerPush) + Send + Sync>,
) {
    let mut reader = BufReader::new(stream);
    let disconnect_reason: String;

    loop {
        if shared.closed.load(Ordering::Acquire) {
            disconnect_reason = "closed by client".to_owned();
            break;
        }
        match read_bounded_ndjson_line(&mut reader) {
            Ok(FrameRead::Eof) => {
                disconnect_reason = "server closed IPC connection".to_owned();
                break;
            }
            Ok(FrameRead::TooLarge) => {
                // Frame exceeded 4 MiB cap; drop oversized frame while preserving live session.
                continue;
            }
            Ok(FrameRead::Line(line)) => {
                let trimmed = line.trim();
                if trimmed.is_empty() {
                    continue;
                }
                let Ok(val) = serde_json::from_str::<Value>(trimmed) else {
                    continue;
                };
                // Server push notification (no `id` field, has `method`).
                if val.get("id").is_none() && val.get("method").is_some() {
                    if let Ok(notif) = serde_json::from_value::<RpcNotification>(val) {
                        match notif.method.as_str() {
                            "event" => {
                                if let Ok(env) =
                                    serde_json::from_value::<EventEnvelope>(notif.params)
                                {
                                    on_push(ServerPush::Event(env));
                                }
                            }
                            "ui.directive" => {
                                if let Ok(dir) =
                                    serde_json::from_value::<UiDirective>(notif.params)
                                {
                                    on_push(ServerPush::UiDirective(dir));
                                }
                            }
                            _ => {}
                        }
                    }
                    continue;
                }

                // JSON-RPC response frame.
                if let Ok(resp) = serde_json::from_value::<RpcResponse>(val) {
                    let result = if let Some(err) = resp.error {
                        Err(ControlClientError::Rpc(err))
                    } else {
                        Ok(resp.result.unwrap_or(Value::Null))
                    };
                    let waiter = match resp.id {
                        RpcId::Number(id_num) => shared.pending.lock().unwrap().remove(&id_num),
                        RpcId::Null => {
                            let mut map = shared.pending.lock().unwrap();
                            let first_key = map.keys().next().copied();
                            first_key.and_then(|k| map.remove(&k))
                        }
                        RpcId::String(_) => None,
                    };
                    if let Some(tx) = waiter {
                        let _ = tx.send(result);
                    }
                }
            }
            Err(e)
                if matches!(
                    e.kind(),
                    io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
                ) =>
            {
                continue;
            }
            Err(e) => {
                disconnect_reason = format!("IPC read error: {e}");
                break;
            }
        }
    }

    shared.connected.store(false, Ordering::Release);
    shared.fail_all_pending(&disconnect_reason);
    on_push(ServerPush::Disconnected {
        reason: disconnect_reason,
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::paths::StoragePaths;
    use crate::protocol::{ActorRole, IpcChannelKind};
    use crate::server::{ControlServer, EngineInfo};
    use crate::storage::StorageManager;
    use midisplay_proto::{MdIntentOrigin, MD_INTENT_FLAG_CLI_ORIGIN, MD_INTENT_FLAG_USER_CONFIRMED};
    use std::sync::{Arc, Mutex};

    #[test]
    fn dual_channel_rpc_agent_enforcement_events_and_4mib_frame_cap() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());

        let observed = Arc::new(Mutex::new(Vec::<(IpcChannelKind, ActorRole, u32)>::new()));
        let obs_clone = Arc::clone(&observed);

        let server = ControlServer::new(
            EngineInfo {
                engine_version: "test-1.0".into(),
                commit: "abc123".into(),
                host_id: "A1B2C3D4".into(),
                platform: "macos".into(),
                mode: "headless".into(),
            },
            Arc::clone(&storage),
            Arc::new(move |caller, method, _params| {
                obs_clone.lock().unwrap().push((
                    caller.channel,
                    caller.effective_actor,
                    caller.intent_flags,
                ));
                match method {
                    "display.list" => Ok(json!({
                        "displays": [{
                            "id": "disp:uuid:TEST-1",
                            "name": "Test Display",
                            "brightness": 80
                        }]
                    })),
                    "state.snapshot" => Ok(json!({ "displays": [] })),
                    _ => Err(RpcError::new(
                        ErrorCode::MethodNotFound,
                        format!("unknown method {method}"),
                    )),
                }
            }),
        );
        server.start().unwrap();

        // 1. Main control channel client: hello + config.set + config.get + display.list
        let mut ctrl =
            ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        let hello = ctrl.hello("cli", "0.1.0", None).unwrap();
        assert_eq!(hello["channel"], "control");
        assert_eq!(hello["effective_actor"], "human");

        ctrl.call(
            "config.set",
            json!({ "entries": { "ui.theme": "soft" }, "dry_run": false }),
        )
        .unwrap();
        let got = ctrl.call("config.get", json!({ "key": "ui.theme" })).unwrap();
        assert_eq!(got["value"], "soft");

        let displays = ctrl.call("display.list", json!({})).unwrap();
        assert_eq!(displays["displays"][0]["id"], "disp:uuid:TEST-1");

        // 2. Restricted Agent channel: even if client claims "gui" + "human", server MUST force AiAgent!
        let mut agent =
            ControlClient::connect(server.agent_endpoint(), Duration::from_secs(3)).unwrap();
        let a_hello = agent.hello("gui", "0.1.0", Some("human")).unwrap();
        assert_eq!(a_hello["channel"], "agent");
        assert_eq!(a_hello["effective_actor"], "agent");

        let _ = agent.call("display.list", json!({})).unwrap();
        // Mutating config.set on Agent channel MUST fail closed with AGENT_GATE_DENIED!
        let denied = agent
            .call(
                "config.set",
                json!({ "entries": { "ui.theme": "glass" } }),
            )
            .unwrap_err();
        assert_eq!(denied.to_rpc_error().error_code(), ErrorCode::AgentGateDenied);
        assert_eq!(denied.exit_code(), 5);

        // Verify captured caller contexts on server side!
        {
            let obs = observed.lock().unwrap();
            let agent_call = obs
                .iter()
                .find(|(ch, _, _)| *ch == IpcChannelKind::Agent)
                .expect("agent call captured");
            assert_eq!(agent_call.1, ActorRole::Agent);
            assert_eq!(MdIntentOrigin::from_flags(agent_call.2), MdIntentOrigin::AiAgent);
            assert_ne!(agent_call.2 & MD_INTENT_FLAG_CLI_ORIGIN, 0);
            assert_eq!(agent_call.2 & MD_INTENT_FLAG_USER_CONFIRMED, 0);
        }

        // 3. Oversized >4 MiB frame returns -32600 without disconnecting client!
        {
            let mut raw =
                IpcStream::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
            let huge = "x".repeat(MAX_FRAME_BYTES + 128);
            raw.write_all(huge.as_bytes()).unwrap();
            raw.write_all(b"\n").unwrap();
            raw.flush().unwrap();

            let mut br = BufReader::new(raw.try_clone().unwrap());
            let FrameRead::Line(err_line) = read_bounded_ndjson_line(&mut br).unwrap() else {
                panic!("expected error response line");
            };
            let err_resp: RpcResponse = serde_json::from_str(&err_line).unwrap();
            assert_eq!(err_resp.error.unwrap().code, -32600);

            // Connection MUST still be alive for subsequent valid requests!
            raw.write_all(b"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"rpc.hello\",\"params\":{}}\n")
                .unwrap();
            raw.flush().unwrap();
            let FrameRead::Line(ok_line) = read_bounded_ndjson_line(&mut br).unwrap() else {
                panic!("expected ok response after oversized frame");
            };
            let ok_resp: RpcResponse = serde_json::from_str(&ok_line).unwrap();
            assert_eq!(ok_resp.id, RpcId::Number(7));
            assert!(ok_resp.error.is_none());
        }

        // 4. Event subscription & live streaming with `structural: bool`
        let ep = server.control_endpoint().to_owned();
        let recv_thread = std::thread::spawn(move || {
            let mut sub = ControlClient::connect(&ep, Duration::from_secs(3)).unwrap();
            let mut got_events = Vec::new();
            sub.subscribe_and_watch(&["display".into()], true, |ev| {
                got_events.push(ev);
                got_events.len() < 2
            })
            .unwrap();
            got_events
        });

        std::thread::sleep(Duration::from_millis(80));
        let seq = server.broadcast_event(
            "display",
            "display.brightness_changed",
            false,
            json!({ "display_id": "disp:uuid:TEST-1", "brightness": 72 }),
        );
        assert_eq!(seq, 1);

        let events = recv_thread.join().unwrap();
        assert_eq!(events.len(), 2);
        assert_eq!(events[0].kind, "state.snapshot");
        assert!(events[0].structural);
        assert_eq!(events[1].kind, "display.brightness_changed");
        assert!(!events[1].structural);
        assert_eq!(events[1].payload["brightness"], 72);

        server.stop();
    }

    #[test]
    fn gui_session_tracking_ui_directives_launch_ui_and_full_duplex_reconnect() {
        let tmp = tempfile::tempdir().unwrap();
        let paths = StoragePaths::resolve_isolated(tmp.path()).unwrap();
        let storage = Arc::new(StorageManager::open(paths.clone()).unwrap());

        let launch_called = Arc::new(AtomicBool::new(false));
        let launch_called_cb = Arc::clone(&launch_called);
        let ctrl_ep_for_launch = paths.control_endpoint.clone();
        let (launched_tx, launched_rx) = mpsc::channel::<ControlSession>();
        let launched_tx = Arc::new(Mutex::new(Some(launched_tx)));

        let server = ControlServer::new(
            EngineInfo {
                engine_version: "2.0.0-test".into(),
                commit: "phase2".into(),
                host_id: "A1B2C3D4".into(),
                platform: "macos".into(),
                mode: "headless".into(),
            },
            Arc::clone(&storage),
            Arc::new(move |_caller, method, _params| match method {
                "ui.launch" => {
                    launch_called_cb.store(true, Ordering::Release);
                    let ep = ctrl_ep_for_launch.clone();
                    let tx_opt = launched_tx.lock().unwrap().take();
                    std::thread::spawn(move || {
                        std::thread::sleep(Duration::from_millis(40));
                        let gui = ControlSession::connect(&ep, Duration::from_secs(3)).unwrap();
                        gui.hello("gui", "2.0.0-launched", None).unwrap();
                        if let Some(tx) = tx_opt {
                            let _ = tx.send(gui);
                        }
                    });
                    Ok(json!({ "launched": true }))
                }
                "state.snapshot" => Ok(json!({
                    "schema_version": 1,
                    "host_id": "host:A1B2C3D4",
                    "displays": []
                })),
                _ => Err(RpcError::new(
                    ErrorCode::MethodNotFound,
                    format!("unknown {method}"),
                )),
            }),
        );
        server.set_ui_launch_timeout(Duration::from_secs(2));
        server.start().unwrap();

        let mut cli =
            ControlClient::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        cli.hello("cli", "2.0.0", None).unwrap();

        // 1. Initially disconnected -> ui.status reports connected=false, visual ui.* returns -32006 GUI_NOT_CONNECTED.
        let st: UiStatusSnapshot =
            serde_json::from_value(cli.call("ui.status", json!({})).unwrap()).unwrap();
        assert!(!st.connected);
        assert!(st.clients.is_empty());

        for visual_method in ["ui.open", "ui.toggle", "ui.preview_hud", "ui.test_notice"] {
            let err = cli
                .call(visual_method, json!({}))
                .unwrap_err()
                .to_rpc_error();
            assert_eq!(err.code, -32006);
            assert_eq!(err.error_code(), ErrorCode::GuiNotConnected);
            assert_eq!(err.exit_code(), 8);
        }

        // `ui.close` / `ui.quit` when disconnected is cleanly idempotent.
        let closed = cli.call("ui.quit", json!({})).unwrap();
        assert_eq!(closed["already_closed"], true);

        // 2. Agent channel MUST NEVER register as a GUI client or invoke mutating ui.* directives!
        let mut agent =
            ControlClient::connect(server.agent_endpoint(), Duration::from_secs(3)).unwrap();
        let ah = agent.hello("gui", "evil-agent", Some("human")).unwrap();
        assert_eq!(ah["gui_registered"], false);
        assert!(!server.has_gui_client());
        let a_denied = agent
            .call("ui.open", json!({ "surface": "center" }))
            .unwrap_err()
            .to_rpc_error();
        assert_eq!(a_denied.error_code(), ErrorCode::AgentGateDenied);

        // 3. `--launch-ui` / `launch_ui: true` invokes host `ui.launch`, waits for GUI connect, then pushes directive!
        let open_res = cli
            .call(
                "ui.preview_hud",
                json!({ "launch_ui": true }),
            )
            .unwrap();
        assert!(launch_called.load(Ordering::Acquire));
        assert_eq!(open_res["delivered"], true);
        assert_eq!(open_res["launched_ui"], true);
        assert_eq!(open_res["action"], "ui.preview_hud");

        // Verify the auto-launched GUI received the `ui.directive` push!
        let old_gui = launched_rx
            .recv_timeout(Duration::from_secs(3))
            .expect("launched gui session");
        {
            let push = old_gui.recv_push_timeout(Duration::from_secs(2)).unwrap();
            let ServerPush::UiDirective(dir) = push else {
                panic!("expected UiDirective, got {push:?}");
            };
            assert_eq!(dir.action, "ui.preview_hud");

            // Report window/page state via `ui.report_state` and verify `ui.status`.
            let reported = old_gui
                .report_ui_state(&["center".into(), "panel".into()], Some("audio"))
                .unwrap();
            assert!(reported.connected);
            assert_eq!(reported.active_page.as_deref(), Some("audio"));
            assert_eq!(reported.open_windows, vec!["center", "panel"]);
            assert_eq!(reported.clients.len(), 1);
            assert_eq!(reported.clients[0].client_version, "2.0.0-launched");
        }

        // Disconnect first GUI and verify clean cleanup + reconnect!
        old_gui.close();
        let deadline = std::time::Instant::now() + Duration::from_secs(2);
        while server.has_gui_client() && std::time::Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(20));
        }
        assert!(!server.has_gui_client());

        // 4. Reconnect new full-duplex ControlSession, subscribe to events, and verify concurrent RPC + events + directives!
        let gui2 = ControlSession::connect(server.control_endpoint(), Duration::from_secs(3)).unwrap();
        let h2 = gui2.hello("gui", "2.0.1-reconnected", None).unwrap();
        assert_eq!(h2["gui_registered"], true);
        let sub = gui2.subscribe_events(&["all".into()], true).unwrap();
        assert_eq!(sub["subscribed"], true);
        assert_eq!(sub["snapshot"]["schema_version"], 1);

        // Deliver both an event and a ui.directive while simultaneously calling RPCs on a cloned handle.
        server.broadcast_event(
            "display",
            "display.brightness_changed",
            false,
            json!({ "display_id": "disp:1", "brightness": 55 }),
        );
        let dir_res = cli
            .call(
                "ui.open",
                json!({ "surface": "synergy" }),
            )
            .unwrap();
        assert_eq!(dir_res["delivered"], true);
        assert_eq!(dir_res["surface"], "synergy");

        let handle2 = gui2.handle();
        let status_via_gui = handle2.call("ui.status", json!({})).unwrap();
        assert_eq!(status_via_gui["connected"], true);
        assert_eq!(status_via_gui["clients"].as_array().unwrap().len(), 1);
        assert_eq!(
            status_via_gui["clients"][0]["client_version"],
            "2.0.1-reconnected"
        );

        let mut saw_event = false;
        let mut saw_directive = false;
        for _ in 0..4 {
            match gui2.recv_push_timeout(Duration::from_secs(2)).unwrap() {
                ServerPush::Event(ev) if ev.kind == "display.brightness_changed" => {
                    assert!(!ev.structural);
                    saw_event = true;
                }
                ServerPush::UiDirective(d) if d.action == "ui.open" => {
                    assert_eq!(d.surface.as_deref(), Some("synergy"));
                    saw_directive = true;
                }
                _ => {}
            }
            if saw_event && saw_directive {
                break;
            }
        }
        assert!(saw_event && saw_directive);

        // Stopping server cleanly notifies ControlSession via `ServerPush::Disconnected`.
        server.stop();
        let mut saw_disconnected = false;
        for _ in 0..8 {
            match gui2.recv_push_timeout(Duration::from_secs(2)) {
                Ok(ServerPush::Disconnected { .. }) => {
                    saw_disconnected = true;
                    break;
                }
                Ok(_) => continue,
                Err(_) => break,
            }
        }
        assert!(saw_disconnected);
        assert!(!gui2.is_connected());
    }
}
