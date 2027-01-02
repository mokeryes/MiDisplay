//! Canonical JSON-RPC 2.0 protocol types, stable resource IDs, selector resolution,
//! deterministic error/exit codes, and event notification envelopes (§3, §4).

use crate::snapshot::UiDirective;
use midisplay_proto::{MdIntentOrigin, MD_INTENT_FLAG_CLI_ORIGIN};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};

/// Protocol version negotiated via `rpc.hello`.
pub const PROTOCOL_VERSION: u32 = 1;
/// Hard per-frame NDJSON size cap (4 MiB, §3.2).
pub const MAX_FRAME_BYTES: usize = 4 * 1024 * 1024;

/// JSON-RPC 2.0 request/response identifier.
#[derive(Clone, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(untagged)]
pub enum RpcId {
    Number(i64),
    String(String),
    Null,
}

/// JSON-RPC 2.0 request frame.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RpcRequest {
    pub jsonrpc: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub id: Option<RpcId>,
    pub method: String,
    #[serde(default)]
    pub params: Value,
}

impl RpcRequest {
    pub fn new(id: RpcId, method: impl Into<String>, params: Value) -> Self {
        Self {
            jsonrpc: "2.0".to_owned(),
            id: Some(id),
            method: method.into(),
            params,
        }
    }
}

/// JSON-RPC 2.0 response frame.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RpcResponse {
    pub jsonrpc: String,
    pub id: RpcId,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub result: Option<Value>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<RpcError>,
}

impl RpcResponse {
    pub fn ok(id: RpcId, result: Value) -> Self {
        Self {
            jsonrpc: "2.0".to_owned(),
            id,
            result: Some(result),
            error: None,
        }
    }

    pub fn err(id: RpcId, error: RpcError) -> Self {
        Self {
            jsonrpc: "2.0".to_owned(),
            id,
            result: None,
            error: Some(error),
        }
    }
}

/// JSON-RPC 2.0 server push notification frame (no `id` field).
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RpcNotification {
    pub jsonrpc: String,
    pub method: String,
    pub params: Value,
}

impl RpcNotification {
    pub fn event(envelope: &EventEnvelope) -> Self {
        Self {
            jsonrpc: "2.0".to_owned(),
            method: "event".to_owned(),
            params: serde_json::to_value(envelope).unwrap_or(Value::Null),
        }
    }

    pub fn ui_directive(directive: &UiDirective) -> Self {
        Self {
            jsonrpc: "2.0".to_owned(),
            method: "ui.directive".to_owned(),
            params: serde_json::to_value(directive).unwrap_or(Value::Null),
        }
    }
}

/// Canonical read-only (`R`) method classifier across all 16 domains (§3.3).
///
/// Used by server and host engines to enforce fail-closed `AgentGate` rules consistently:
/// - Methods returning `true` are safe read-only queries allowed under `ObserveOnly`.
/// - Sensitive reads (`clipboard.history`) and all mutating / visual / human-confirmed
///   methods return `false`.
pub fn is_agent_readonly_method(method: &str, params: &Value) -> bool {
    match method {
        "rpc.hello"
        | "daemon.status"
        | "daemon.permissions"
        | "ui.status"
        | "events.subscribe"
        | "events.unsubscribe"
        | "state.snapshot"
        | "config.get"
        | "config.validate"
        | "config.export"
        | "display.list"
        | "display.get"
        | "layout.get"
        | "topology.get"
        | "peer.status"
        | "peer.scan"
        | "kvm.status"
        | "clipboard.status"
        | "transfer.list"
        | "audio.status"
        | "hotkey.list"
        | "diag.report"
        | "update.check"
        | "update.status"
        | "agent.status"
        | "agent.audit_verify" => true,
        "agent.audit_export" => params
            .get("output_path")
            .map(|v| match v {
                Value::Null => true,
                Value::String(s) => s.trim().is_empty(),
                _ => false,
            })
            .unwrap_or(true),
        "config.migrate" => params
            .get("check_only")
            .and_then(|v| v.as_bool())
            .unwrap_or(false),
        _ => false,
    }
}

/// Server event push envelope (§3.4).
/// `structural == true` ONLY on topology/display add/remove or directory changes;
/// ordinary brightness/volume/progress/meter changes are strictly `false`.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct EventEnvelope {
    pub seq: u64,
    pub ts_utc_ms: i64,
    pub topic: String,
    pub kind: String,
    pub structural: bool,
    pub payload: Value,
}

/// Machine-readable error code mapped 1:1 to JSON-RPC error code and CLI exit code (§3.5).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "SCREAMING_SNAKE_CASE")]
pub enum ErrorCode {
    Ok,
    InternalError,
    InvalidParams,
    InvalidConfig,
    MethodNotFound,
    EngineNotRunning,
    IpcUnavailable,
    NotFound,
    AmbiguousTarget,
    SelectorEmpty,
    CursorUnavailable,
    PermissionDenied,
    AgentGateDenied,
    HumanConfirmRequired,
    HardwareFailed,
    Timeout,
    PeerUnavailable,
    Conflict,
    StaleRevision,
    ConfirmationRequired,
    GuiNotConnected,
    NoGuiSession,
    UnsupportedPlatform,
    Cancelled,
}

impl ErrorCode {
    /// Canonical JSON-RPC 2.0 error code (`-32603`, `-32602`, `-32601`, `-32600`, `-32001..-32008`).
    pub const fn rpc_code(self) -> i32 {
        match self {
            Self::Ok => 0,
            Self::InternalError => -32603,
            Self::InvalidParams => -32602,
            Self::InvalidConfig => -32600,
            Self::MethodNotFound => -32601,
            Self::EngineNotRunning | Self::IpcUnavailable => -32001,
            Self::NotFound
            | Self::AmbiguousTarget
            | Self::SelectorEmpty
            | Self::CursorUnavailable => -32002,
            Self::PermissionDenied | Self::AgentGateDenied | Self::HumanConfirmRequired => -32003,
            Self::HardwareFailed | Self::Timeout | Self::PeerUnavailable => -32004,
            Self::Conflict | Self::StaleRevision | Self::ConfirmationRequired => -32005,
            Self::GuiNotConnected => -32006,
            Self::NoGuiSession | Self::UnsupportedPlatform => -32007,
            Self::Cancelled => -32008,
        }
    }

    /// Deterministic CLI exit code (`0..=10`, §3.5).
    pub const fn exit_code(self) -> i32 {
        match self {
            Self::Ok => 0,
            Self::InternalError => 1,
            Self::InvalidParams | Self::InvalidConfig | Self::MethodNotFound => 2,
            Self::EngineNotRunning | Self::IpcUnavailable => 3,
            Self::NotFound
            | Self::AmbiguousTarget
            | Self::SelectorEmpty
            | Self::CursorUnavailable => 4,
            Self::PermissionDenied | Self::AgentGateDenied | Self::HumanConfirmRequired => 5,
            Self::HardwareFailed | Self::Timeout | Self::PeerUnavailable => 6,
            Self::Conflict | Self::StaleRevision | Self::ConfirmationRequired => 7,
            Self::GuiNotConnected => 8,
            Self::NoGuiSession | Self::UnsupportedPlatform => 9,
            Self::Cancelled => 10,
        }
    }

    /// Best-effort reverse mapping from raw JSON-RPC error code when `data.code` is absent.
    pub const fn from_rpc_code(code: i32) -> Self {
        match code {
            0 => Self::Ok,
            -32600 => Self::InvalidConfig,
            -32601 => Self::MethodNotFound,
            -32602 => Self::InvalidParams,
            -32001 => Self::EngineNotRunning,
            -32002 => Self::NotFound,
            -32003 => Self::PermissionDenied,
            -32004 => Self::HardwareFailed,
            -32005 => Self::Conflict,
            -32006 => Self::GuiNotConnected,
            -32007 => Self::NoGuiSession,
            -32008 => Self::Cancelled,
            _ => Self::InternalError,
        }
    }

    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Ok => "OK",
            Self::InternalError => "INTERNAL_ERROR",
            Self::InvalidParams => "INVALID_PARAMS",
            Self::InvalidConfig => "INVALID_CONFIG",
            Self::MethodNotFound => "METHOD_NOT_FOUND",
            Self::EngineNotRunning => "ENGINE_NOT_RUNNING",
            Self::IpcUnavailable => "IPC_UNAVAILABLE",
            Self::NotFound => "NOT_FOUND",
            Self::AmbiguousTarget => "AMBIGUOUS_TARGET",
            Self::SelectorEmpty => "SELECTOR_EMPTY",
            Self::CursorUnavailable => "CURSOR_UNAVAILABLE",
            Self::PermissionDenied => "PERMISSION_DENIED",
            Self::AgentGateDenied => "AGENT_GATE_DENIED",
            Self::HumanConfirmRequired => "HUMAN_CONFIRM_REQUIRED",
            Self::HardwareFailed => "HARDWARE_FAILED",
            Self::Timeout => "TIMEOUT",
            Self::PeerUnavailable => "PEER_UNAVAILABLE",
            Self::Conflict => "CONFLICT",
            Self::StaleRevision => "STALE_REVISION",
            Self::ConfirmationRequired => "CONFIRMATION_REQUIRED",
            Self::GuiNotConnected => "GUI_NOT_CONNECTED",
            Self::NoGuiSession => "NO_GUI_SESSION",
            Self::UnsupportedPlatform => "UNSUPPORTED_PLATFORM",
            Self::Cancelled => "CANCELLED",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RpcErrorData {
    pub code: ErrorCode,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub details: Option<Value>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct RpcError {
    pub code: i32,
    pub message: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub data: Option<RpcErrorData>,
}

impl RpcError {
    pub fn new(error_code: ErrorCode, message: impl Into<String>) -> Self {
        Self {
            code: error_code.rpc_code(),
            message: message.into(),
            data: Some(RpcErrorData {
                code: error_code,
                details: None,
            }),
        }
    }

    pub fn with_details(
        error_code: ErrorCode,
        message: impl Into<String>,
        details: Value,
    ) -> Self {
        Self {
            code: error_code.rpc_code(),
            message: message.into(),
            data: Some(RpcErrorData {
                code: error_code,
                details: Some(details),
            }),
        }
    }

    pub fn error_code(&self) -> ErrorCode {
        self.data
            .as_ref()
            .map(|d| d.code)
            .unwrap_or_else(|| ErrorCode::from_rpc_code(self.code))
    }

    pub fn exit_code(&self) -> i32 {
        self.error_code().exit_code()
    }
}

impl std::fmt::Display for RpcError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "[{}] {}", self.error_code().as_str(), self.message)
    }
}

impl std::error::Error for RpcError {}

/// IPC transport channel identity (§3.2, §4.1).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum IpcChannelKind {
    Control,
    Agent,
}

impl IpcChannelKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Control => "control",
            Self::Agent => "agent",
        }
    }

    pub const fn as_u8(self) -> u8 {
        match self {
            Self::Control => 0,
            Self::Agent => 1,
        }
    }
}

/// Effective caller actor role.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ActorRole {
    Human,
    Agent,
}

impl ActorRole {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Human => "human",
            Self::Agent => "agent",
        }
    }

    pub const fn as_u8(self) -> u8 {
        match self {
            Self::Human => 0,
            Self::Agent => 1,
        }
    }
}

/// Server-enforced caller identity attached to every dispatched JSON-RPC call.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CallerContext {
    pub channel: IpcChannelKind,
    pub peer_pid: u32,
    pub peer_uid: Option<u32>,
    pub client_kind: String,
    pub effective_actor: ActorRole,
    pub intent_flags: u32,
}

impl CallerContext {
    /// Builds caller context applying the non-bypassable §3.2 & §4.2 rules:
    /// - Any request on `IpcChannelKind::Agent` is unconditionally forced to `ActorRole::Agent`
    ///   and `MdIntentOrigin::AiAgent | MD_INTENT_FLAG_CLI_ORIGIN`.
    /// - Neither channel ever synthesizes `MD_INTENT_FLAG_USER_CONFIRMED`.
    pub fn resolve(
        channel: IpcChannelKind,
        peer_pid: u32,
        peer_uid: Option<u32>,
        client_kind: &str,
        declared_actor: Option<ActorRole>,
    ) -> Self {
        let effective_actor = match channel {
            IpcChannelKind::Agent => ActorRole::Agent,
            IpcChannelKind::Control => {
                if matches!(declared_actor, Some(ActorRole::Agent))
                    || matches!(client_kind, "agent" | "mcp")
                {
                    ActorRole::Agent
                } else {
                    ActorRole::Human
                }
            }
        };

        let is_cli = matches!(client_kind, "cli" | "agent" | "mcp");
        let base_origin = match effective_actor {
            ActorRole::Agent => MdIntentOrigin::AiAgent as u32,
            ActorRole::Human => MdIntentOrigin::LocalUi as u32,
        };
        let intent_flags = if is_cli || channel == IpcChannelKind::Agent {
            base_origin | MD_INTENT_FLAG_CLI_ORIGIN
        } else {
            base_origin
        };

        Self {
            channel,
            peer_pid,
            peer_uid,
            client_kind: client_kind.to_owned(),
            effective_actor,
            intent_flags,
        }
    }
}

/// Canonical persistent resource ID prefixes (§3.1).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ResourceIdKind {
    Display,
    SmartMonitor,
    TopologyMonitor,
    TopologyPort,
    Host,
    AudioEndpoint,
    Transfer,
    ClipboardEntry,
}

impl ResourceIdKind {
    pub const fn prefix(self) -> &'static str {
        match self {
            Self::Display => "disp:",
            Self::SmartMonitor => "smart:",
            Self::TopologyMonitor => "topo:",
            Self::TopologyPort => "port:",
            Self::Host => "host:",
            Self::AudioEndpoint => "audio:",
            Self::Transfer => "xfer:",
            Self::ClipboardEntry => "clip:",
        }
    }

    pub fn format_id(self, raw: &str) -> String {
        let prefix = self.prefix();
        if raw.starts_with(prefix) {
            raw.to_owned()
        } else {
            format!("{prefix}{raw}")
        }
    }

    pub fn strip_known_prefix(id: &str) -> &str {
        for kind in [
            Self::Display,
            Self::SmartMonitor,
            Self::TopologyMonitor,
            Self::TopologyPort,
            Self::Host,
            Self::AudioEndpoint,
            Self::Transfer,
            Self::ClipboardEntry,
        ] {
            if let Some(rest) = id.strip_prefix(kind.prefix()) {
                return rest;
            }
        }
        id
    }
}

/// Candidate resource for canonical §3.1 selector resolution.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetCandidate {
    pub id: String,
    pub name: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub alias: Option<String>,
    #[serde(default)]
    pub channel: String,
    #[serde(default)]
    pub is_builtin: bool,
    #[serde(default)]
    pub is_cursor: bool,
    #[serde(default)]
    pub is_selected: bool,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SelectorContext {
    pub allow_all: bool,
    pub cursor_available: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ResolvedTarget {
    Single { id: String },
    All { ids: Vec<String> },
}

/// Strict 5-step canonical selector resolver (§3.1):
/// 1. Context shortcuts (`@cursor`, `@selected`, `@builtin`, `@all`)
/// 2. Exact canonical ID match (full or stripped prefix)
/// 3. Case-insensitive exact match on `alias` or `name`
/// 4. Unique prefix match (len >= 4) on canonical or stripped ID
/// 5. Ambiguous (>=2 matches) returns `AMBIGUOUS_TARGET` with full candidates list; 0 returns `NOT_FOUND`.
pub fn resolve_target(
    selector: &str,
    candidates: &[TargetCandidate],
    ctx: SelectorContext,
) -> Result<ResolvedTarget, RpcError> {
    let sel = selector.trim();
    if sel.is_empty() {
        return Err(RpcError::new(
            ErrorCode::InvalidParams,
            "target selector cannot be empty",
        ));
    }

    // Step 1: context shortcuts (@...)
    if let Some(shortcut) = sel.strip_prefix('@') {
        return match shortcut.to_ascii_lowercase().as_str() {
            "cursor" => {
                if !ctx.cursor_available {
                    return Err(RpcError::new(
                        ErrorCode::CursorUnavailable,
                        "cursor display unavailable (session locked or cursor outside active displays)",
                    ));
                }
                if let Some(c) = candidates.iter().find(|c| c.is_cursor) {
                    Ok(ResolvedTarget::Single { id: c.id.clone() })
                } else {
                    Err(RpcError::new(
                        ErrorCode::CursorUnavailable,
                        "cursor is not currently located on any active display",
                    ))
                }
            }
            "selected" => {
                if let Some(c) = candidates.iter().find(|c| c.is_selected) {
                    Ok(ResolvedTarget::Single { id: c.id.clone() })
                } else {
                    Err(RpcError::new(
                        ErrorCode::SelectorEmpty,
                        "no display is currently selected",
                    ))
                }
            }
            "builtin" => {
                if let Some(c) = candidates.iter().find(|c| c.is_builtin) {
                    Ok(ResolvedTarget::Single { id: c.id.clone() })
                } else {
                    Err(RpcError::new(
                        ErrorCode::NotFound,
                        "no built-in display found",
                    ))
                }
            }
            "all" => {
                if !ctx.allow_all {
                    return Err(RpcError::new(
                        ErrorCode::InvalidParams,
                        "selector '@all' is not supported by this operation",
                    ));
                }
                Ok(ResolvedTarget::All {
                    ids: candidates.iter().map(|c| c.id.clone()).collect(),
                })
            }
            _ => Err(RpcError::new(
                ErrorCode::InvalidParams,
                format!("unknown shortcut selector '{sel}'"),
            )),
        };
    }

    // Step 2: exact canonical ID match (full or stripped prefix)
    let exact: Vec<&TargetCandidate> = candidates
        .iter()
        .filter(|c| c.id == sel || ResourceIdKind::strip_known_prefix(&c.id) == sel)
        .collect();
    if exact.len() == 1 {
        return Ok(ResolvedTarget::Single {
            id: exact[0].id.clone(),
        });
    } else if exact.len() > 1 {
        return Err(ambiguous_error(sel, &exact));
    }

    // Step 3: unique alias / name match (case-insensitive exact)
    let sel_lower = sel.to_ascii_lowercase();
    let named: Vec<&TargetCandidate> = candidates
        .iter()
        .filter(|c| {
            c.alias
                .as_deref()
                .is_some_and(|a| a.to_ascii_lowercase() == sel_lower)
                || c.name.to_ascii_lowercase() == sel_lower
        })
        .collect();
    if named.len() == 1 {
        return Ok(ResolvedTarget::Single {
            id: named[0].id.clone(),
        });
    } else if named.len() > 1 {
        return Err(ambiguous_error(sel, &named));
    }

    // Step 4: unique canonical ID short prefix match (>= 4 chars)
    if sel.chars().count() >= 4 {
        let prefixed: Vec<&TargetCandidate> = candidates
            .iter()
            .filter(|c| {
                let full = c.id.to_ascii_lowercase();
                let stripped = ResourceIdKind::strip_known_prefix(&c.id).to_ascii_lowercase();
                full.starts_with(&sel_lower) || stripped.starts_with(&sel_lower)
            })
            .collect();
        if prefixed.len() == 1 {
            return Ok(ResolvedTarget::Single {
                id: prefixed[0].id.clone(),
            });
        } else if prefixed.len() > 1 {
            return Err(ambiguous_error(sel, &prefixed));
        }
    }

    Err(RpcError::new(
        ErrorCode::NotFound,
        format!("no target matched selector '{sel}'"),
    ))
}

fn ambiguous_error(selector: &str, matches: &[&TargetCandidate]) -> RpcError {
    let list: Vec<Value> = matches
        .iter()
        .map(|c| {
            json!({
                "id": c.id,
                "name": c.alias.as_deref().unwrap_or(&c.name),
                "channel": c.channel,
            })
        })
        .collect();
    RpcError::with_details(
        ErrorCode::AmbiguousTarget,
        format!(
            "selector '{selector}' matched {} targets; specify a more specific ID or alias",
            matches.len()
        ),
        json!({ "candidates": list }),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_proto::{MD_INTENT_FLAG_USER_CONFIRMED, MD_INTENT_ORIGIN_MASK};

    fn sample_candidates() -> Vec<TargetCandidate> {
        vec![
            TargetCandidate {
                id: "disp:uuid:37D8832A-1111-2222-3333-444444444444".into(),
                name: "Built-in Retina Display".into(),
                alias: Some("MacBook".into()),
                channel: "builtin".into(),
                is_builtin: true,
                is_cursor: false,
                is_selected: false,
            },
            TargetCandidate {
                id: "smart:550e8400-e29b-41d4-a716-446655440000".into(),
                name: "Mi Display 27".into(),
                alias: Some("Main".into()),
                channel: "ble+adb".into(),
                is_builtin: false,
                is_cursor: true,
                is_selected: true,
            },
            TargetCandidate {
                id: "smart:550e9999-e29b-41d4-a716-446655440001".into(),
                name: "Mi Display 27".into(),
                alias: Some("Side".into()),
                channel: "ddc".into(),
                is_builtin: false,
                is_cursor: false,
                is_selected: false,
            },
        ]
    }

    #[test]
    fn selector_shortcuts_exact_alias_prefix_and_ambiguity() {
        let cands = sample_candidates();
        let ctx = SelectorContext {
            allow_all: true,
            cursor_available: true,
        };

        assert_eq!(
            resolve_target("@cursor", &cands, ctx).unwrap(),
            ResolvedTarget::Single {
                id: "smart:550e8400-e29b-41d4-a716-446655440000".into()
            }
        );
        assert_eq!(
            resolve_target("@selected", &cands, ctx).unwrap(),
            ResolvedTarget::Single {
                id: "smart:550e8400-e29b-41d4-a716-446655440000".into()
            }
        );
        assert_eq!(
            resolve_target("@builtin", &cands, ctx).unwrap(),
            ResolvedTarget::Single {
                id: "disp:uuid:37D8832A-1111-2222-3333-444444444444".into()
            }
        );
        assert_eq!(
            resolve_target("@all", &cands, ctx).unwrap(),
            ResolvedTarget::All {
                ids: cands.iter().map(|c| c.id.clone()).collect()
            }
        );

        // @cursor when unavailable MUST fail deterministically instead of falling back to screen 0.
        let err = resolve_target(
            "@cursor",
            &cands,
            SelectorContext {
                allow_all: false,
                cursor_available: false,
            },
        )
        .unwrap_err();
        assert_eq!(err.error_code(), ErrorCode::CursorUnavailable);
        assert_eq!(err.exit_code(), 4);

        // @all rejected when disallowed.
        let err = resolve_target(
            "@all",
            &cands,
            SelectorContext {
                allow_all: false,
                cursor_available: true,
            },
        )
        .unwrap_err();
        assert_eq!(err.error_code(), ErrorCode::InvalidParams);
        assert_eq!(err.exit_code(), 2);

        // Unique alias & stripped exact ID & unique >=4 prefix.
        assert_eq!(
            resolve_target("main", &cands, ctx).unwrap(),
            ResolvedTarget::Single {
                id: "smart:550e8400-e29b-41d4-a716-446655440000".into()
            }
        );
        assert_eq!(
            resolve_target("550e8400", &cands, ctx).unwrap(),
            ResolvedTarget::Single {
                id: "smart:550e8400-e29b-41d4-a716-446655440000".into()
            }
        );

        // Ambiguous prefix returns AMBIGUOUS_TARGET with candidates list.
        let amb = resolve_target("550e", &cands, ctx).unwrap_err();
        assert_eq!(amb.error_code(), ErrorCode::AmbiguousTarget);
        assert_eq!(amb.exit_code(), 4);
        let list = amb
            .data
            .as_ref()
            .and_then(|d| d.details.as_ref())
            .and_then(|v| v.get("candidates"))
            .and_then(|v| v.as_array())
            .unwrap();
        assert_eq!(list.len(), 2);

        // Ambiguous duplicate display name returns AMBIGUOUS_TARGET.
        let amb_name = resolve_target("Mi Display 27", &cands, ctx).unwrap_err();
        assert_eq!(amb_name.error_code(), ErrorCode::AmbiguousTarget);

        // Short <4-char prefix does NOT match.
        let short = resolve_target("550", &cands, ctx).unwrap_err();
        assert_eq!(short.error_code(), ErrorCode::NotFound);
    }

    #[test]
    fn agent_channel_unconditionally_forces_ai_agent_and_never_sets_user_confirmed() {
        let ctx = CallerContext::resolve(
            IpcChannelKind::Agent,
            1234,
            Some(501),
            "gui",
            Some(ActorRole::Human),
        );
        assert_eq!(ctx.effective_actor, ActorRole::Agent);
        assert_eq!(
            MdIntentOrigin::from_flags(ctx.intent_flags),
            MdIntentOrigin::AiAgent
        );
        assert_eq!(
            ctx.intent_flags & MD_INTENT_ORIGIN_MASK,
            MdIntentOrigin::AiAgent as u32
        );
        assert_ne!(ctx.intent_flags & MD_INTENT_FLAG_CLI_ORIGIN, 0);
        assert_eq!(ctx.intent_flags & MD_INTENT_FLAG_USER_CONFIRMED, 0);
    }

    #[test]
    fn error_code_to_exit_code_matrix_matches_spec() {
        assert_eq!(ErrorCode::Ok.exit_code(), 0);
        assert_eq!(ErrorCode::InternalError.exit_code(), 1);
        assert_eq!(ErrorCode::InvalidParams.exit_code(), 2);
        assert_eq!(ErrorCode::InvalidConfig.exit_code(), 2);
        assert_eq!(ErrorCode::EngineNotRunning.exit_code(), 3);
        assert_eq!(ErrorCode::NotFound.exit_code(), 4);
        assert_eq!(ErrorCode::AmbiguousTarget.exit_code(), 4);
        assert_eq!(ErrorCode::PermissionDenied.exit_code(), 5);
        assert_eq!(ErrorCode::AgentGateDenied.exit_code(), 5);
        assert_eq!(ErrorCode::HumanConfirmRequired.exit_code(), 5);
        assert_eq!(ErrorCode::HardwareFailed.exit_code(), 6);
        assert_eq!(ErrorCode::Timeout.exit_code(), 6);
        assert_eq!(ErrorCode::Conflict.exit_code(), 7);
        assert_eq!(ErrorCode::ConfirmationRequired.exit_code(), 7);
        assert_eq!(ErrorCode::GuiNotConnected.exit_code(), 8);
        assert_eq!(ErrorCode::NoGuiSession.exit_code(), 9);
        assert_eq!(ErrorCode::UnsupportedPlatform.exit_code(), 9);
        assert_eq!(ErrorCode::Cancelled.exit_code(), 10);
    }

    #[test]
    fn agent_readonly_classifier_blocks_audit_export_file_writes_and_mutating_migrate() {
        assert!(is_agent_readonly_method("agent.audit_export", &json!({})));
        assert!(is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": null })
        ));
        assert!(is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": "   " })
        ));
        assert!(!is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": "/tmp/pwned.jsonl" })
        ));
        assert!(!is_agent_readonly_method(
            "agent.audit_export",
            &json!({ "output_path": 123 })
        ));

        assert!(is_agent_readonly_method(
            "config.migrate",
            &json!({ "check_only": true })
        ));
        assert!(!is_agent_readonly_method(
            "config.migrate",
            &json!({ "check_only": false })
        ));
        assert!(!is_agent_readonly_method("config.migrate", &json!({})));

        assert!(!is_agent_readonly_method("clipboard.history", &json!({})));
        assert!(is_agent_readonly_method("ui.status", &json!({})));
        assert!(!is_agent_readonly_method("ui.open", &json!({})));
    }
}
