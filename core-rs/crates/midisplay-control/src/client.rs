//! Synchronous request/response & streaming `watch` JSON-RPC 2.0 NDJSON client (§3.2, §3.4).

use crate::ipc_os::IpcStream;
use crate::protocol::{
    ErrorCode, EventEnvelope, RpcError, RpcId, RpcNotification, RpcRequest, RpcResponse,
    MAX_FRAME_BYTES, PROTOCOL_VERSION,
};
use crate::server::{read_bounded_ndjson_line, FrameRead};
use serde_json::{json, Value};
use std::io::{self, BufReader, Write};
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
}
