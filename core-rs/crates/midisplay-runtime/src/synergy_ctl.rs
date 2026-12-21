//! M6 Synergy Runtime Control: integrates `midisplay-synergy`'s `SynergyM6Coordinator`
//! (4-layer loop-free clipboard FSM, 4-quadrant isolated drag coordinator, 8-slot multi-stream
//! file transfer engine) with `midisplay-net::DrrScheduler` (TCP 49529 3-class `P0 > P1 > P2`
//! DRR bulk scheduling) and strongly typed JSON request/response schemas for shell FFI bridges.

use crate::{RuntimeError, TransferSummary};
use midisplay_net::{BulkFrame, BulkPriority, DrrScheduler};
use midisplay_proto::CapabilityFlags;
use midisplay_synergy::{
    ct_eq, ClipboardRemoteAction, ClipboardRouteDecision, DragDirection, DragSessionSyncMsg,
    FileIndexItem, HostOsKind, LocalClipboardPayload, M6SnapshotSummary, RemoteFileIndexPayload,
    ScheduledWireFrame, SynergyM6Coordinator, SynergyPriority, TransferProtocolMode,
    SELF_WRITE_ECHO_TTL_US,
};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

/// Converts a runtime `os_tag` string (e.g. `"macos"`, `"windows"`, `"linux"`, `"ohos"`)
/// into [`HostOsKind`].
#[inline]
pub fn host_os_kind_from_tag(os_tag: &str) -> HostOsKind {
    match os_tag.trim().to_ascii_lowercase().as_str() {
        "macos" | "darwin" => HostOsKind::MacOs,
        "windows" | "win" | "win32" => HostOsKind::Windows,
        "ohos" | "harmonyos" => HostOsKind::Ohos,
        _ => HostOsKind::Linux,
    }
}

/// Converts a raw priority byte (`0` = P0, `1` = P1, `2` = P2) into [`BulkPriority`].
#[inline]
pub fn bulk_priority_from_u8(raw: u8) -> Result<BulkPriority, RuntimeError> {
    match raw {
        0 => Ok(BulkPriority::P0),
        1 => Ok(BulkPriority::P1),
        2 => Ok(BulkPriority::P2),
        other => Err(RuntimeError::InvalidArg(format!(
            "invalid DRR priority {other}; expected 0 (P0), 1 (P1), or 2 (P2)"
        ))),
    }
}

/// Maps M6 [`SynergyPriority`] directly onto TCP 49529 [`BulkPriority`].
#[inline]
pub const fn bulk_priority_from_synergy(priority: SynergyPriority) -> BulkPriority {
    match priority {
        SynergyPriority::P0 => BulkPriority::P0,
        SynergyPriority::P1 => BulkPriority::P1,
        SynergyPriority::P2 => BulkPriority::P2,
    }
}

/// Maps TCP 49529 [`BulkPriority`] onto its raw `u8` wire discriminant (`0..=2`).
#[inline]
pub const fn bulk_priority_to_u8(priority: BulkPriority) -> u8 {
    priority as u8
}

/// Counters and queue-depth snapshot for the TCP 49529 DRR bulk scheduler.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DrrMetrics {
    pub p0_dequeued: u64,
    pub p1_dequeued: u64,
    pub p2_dequeued: u64,
    pub queued_bytes: usize,
}

// ---------------------------------------------------------------------------
// Strongly-Typed JSON Schemas for Shell FFI Bridges (macOS Swift / Windows C++20)
// ---------------------------------------------------------------------------

/// JSON payload variants for local clipboard observations.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum LocalClipboardPayloadJson {
    /// UTF-8 text (`<= 768 KiB` routes via Control `0x20`, `> 768 KiB` routes via Bulk Blob).
    Text { text: String },
    /// Base64-encoded PNG bytes (routes via Bulk Blob `0x21..0x23`).
    ImagePng { data_base64: String },
    /// Arbitrary MIME blob with base64-encoded payload.
    Blob { mime: String, data_base64: String },
    /// Local file/folder selection (issues 64-hex pull token in 16-slot 600s pool; `0x24`).
    Files {
        items: Vec<FileIndexItem>,
        #[serde(default)]
        source_paths: Vec<String>,
    },
}

/// JSON request passed to `CoreRuntime::clipboard_observe_local_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClipboardObserveLocalRequest {
    /// Platform clipboard format names / UTIs / MIME types for Layer 1 privacy filtering.
    #[serde(default)]
    pub formats: Vec<String>,
    /// Windows `CanIncludeInClipboardHistory` boolean value when inspected (`Some(false)` blocks).
    #[serde(default)]
    pub history_allowed: Option<bool>,
    /// Platform clipboard change counter (`NSPasteboard.changeCount` / `GetClipboardSequenceNumber`).
    #[serde(default)]
    pub change_count: Option<u64>,
    /// Observed local clipboard payload.
    pub payload: LocalClipboardPayloadJson,
}

/// JSON response returned by `CoreRuntime::clipboard_observe_local_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "decision", rename_all = "snake_case")]
pub enum ClipboardRouteDecisionJson {
    IgnorePrivacy,
    IgnoreEcho,
    IgnoreDisabled,
    SendControlText {
        logical_clock: u64,
        digest_hex: String,
        text: String,
    },
    SendBulkBlob {
        logical_clock: u64,
        digest_hex: String,
        mime: String,
        total_bytes: usize,
    },
    SendFileIndex {
        logical_clock: u64,
        token_hex: String,
        item_count: u32,
        total_known_bytes: u64,
        items: Vec<FileIndexItem>,
    },
}

impl From<ClipboardRouteDecision> for ClipboardRouteDecisionJson {
    fn from(value: ClipboardRouteDecision) -> Self {
        match value {
            ClipboardRouteDecision::IgnorePrivacy => Self::IgnorePrivacy,
            ClipboardRouteDecision::IgnoreEcho => Self::IgnoreEcho,
            ClipboardRouteDecision::IgnoreDisabled => Self::IgnoreDisabled,
            ClipboardRouteDecision::SendControlText {
                logical_clock,
                digest_hex,
                text,
            } => Self::SendControlText {
                logical_clock,
                digest_hex,
                text,
            },
            ClipboardRouteDecision::SendBulkBlob {
                logical_clock,
                digest_hex,
                mime,
                total_bytes,
            } => Self::SendBulkBlob {
                logical_clock,
                digest_hex,
                mime,
                total_bytes,
            },
            ClipboardRouteDecision::SendFileIndex {
                logical_clock,
                token_hex,
                item_count,
                total_known_bytes,
                items,
            } => Self::SendFileIndex {
                logical_clock,
                token_hex,
                item_count,
                total_known_bytes,
                items,
            },
        }
    }
}

/// JSON request passed to `CoreRuntime::clipboard_ingest_remote_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ClipboardIngestRemoteRequest {
    /// Incoming `0x20 ClipboardText` update.
    Text {
        origin_host_id: String,
        logical_clock: u64,
        text: String,
        #[serde(default)]
        expected_change_count: Option<u64>,
    },
    /// Incoming `0x21..0x23 ClipboardBlob` (PNG or >768 KiB text) update.
    Blob {
        origin_host_id: String,
        logical_clock: u64,
        mime: String,
        data_base64: String,
        #[serde(default)]
        expected_change_count: Option<u64>,
    },
    /// Incoming `0x24 RemoteFileIndex` (arms on-demand paste without triggering pull).
    FileIndex {
        origin_host_id: String,
        logical_clock: u64,
        token_hex: String,
        item_count: u32,
        total_known_bytes: u64,
        #[serde(default)]
        items: Vec<FileIndexItem>,
        issued_mono_us: i64,
        expires_mono_us: i64,
    },
    /// Explicit clear of any armed remote file index (Clear-Index Invariant: never pulls).
    ClearFileIndex,
}

/// JSON action variant embedded inside [`ClipboardRemoteActionResponse`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum ClipboardRemoteActionJson {
    IgnoredDisabled,
    IgnoredStale,
    ApplyText {
        logical_clock: u64,
        origin_host_id: String,
        digest_hex: String,
        text: String,
        echo_ttl_us: i64,
    },
    ApplyBlob {
        logical_clock: u64,
        origin_host_id: String,
        digest_hex: String,
        mime: String,
        data_base64: String,
        total_bytes: usize,
        echo_ttl_us: i64,
    },
    ArmedRemoteFileIndex {
        payload: RemoteFileIndexPayload,
    },
    ClearedRemoteFileIndex,
}

/// JSON response returned by `CoreRuntime::clipboard_ingest_remote_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClipboardRemoteActionResponse {
    #[serde(flatten)]
    pub action: ClipboardRemoteActionJson,
    /// Invariant: always `false` — clipboard updates/clears never auto-pull remote files.
    pub triggers_file_receive: bool,
    /// `true` if the Layer 2 self-write echo guard currently holds a live suppression token.
    pub echo_guard_armed: bool,
}

/// JSON metadata returned by `CoreRuntime::clipboard_validate_file_token` when a token is valid.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AuthorizedFileTokenJson {
    pub token_hex: String,
    pub logical_clock: u64,
    pub items: Vec<FileIndexItem>,
    pub source_paths: Vec<String>,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

/// JSON request passed to `CoreRuntime::drag_authorize_outbound_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DragAuthorizeOutboundRequest {
    pub session_id: u64,
    /// Optional source host override; defaults to this runtime's local `host_id`.
    #[serde(default)]
    pub source_host_id: Option<String>,
    pub target_host_id: String,
    /// Optional source OS override (`"macos"`, `"windows"`, `"linux"`, `"ohos"`); defaults to local OS.
    #[serde(default)]
    pub source_os: Option<String>,
    /// Target OS tag (`"macos"`, `"windows"`, `"linux"`, `"ohos"`).
    pub target_os: String,
    pub items: Vec<FileIndexItem>,
    #[serde(default)]
    pub source_paths: Vec<String>,
}

/// JSON response returned by `CoreRuntime::drag_authorize_outbound_json` (`0x2B DragSessionSync`).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DragAuthorizeOutboundResponse {
    #[serde(flatten)]
    pub sync_msg: DragSessionSyncMsg,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

/// JSON grant returned by `CoreRuntime::drag_validate_and_consume_token` (`0x2C` one-shot consume).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct OutboundDragGrantJson {
    pub session_id: u64,
    pub source_host_id: String,
    pub target_host_id: String,
    pub direction: DragDirection,
    pub drag_token_hex: String,
    pub items: Vec<FileIndexItem>,
    pub source_paths: Vec<String>,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

// ---------------------------------------------------------------------------
// SynergyControlState
// ---------------------------------------------------------------------------

/// Runtime-owned M6 Synergy control state bridging `SynergyM6Coordinator` and
/// TCP 49529 `midisplay_net::DrrScheduler`.
#[derive(Debug)]
pub(crate) struct SynergyControlState {
    pub coordinator: SynergyM6Coordinator,
    pub drr: DrrScheduler,
    pub drr_metrics: DrrMetrics,
    /// Shell-reported transfer summaries merged with `file_engine` active slots.
    pub external_transfers: BTreeMap<u64, TransferSummary>,
}

impl SynergyControlState {
    pub fn new(
        local_host_id: impl Into<String>,
        os_tag: &str,
        transfer_engine_v3_enabled: bool,
    ) -> Self {
        let local_os = host_os_kind_from_tag(os_tag);
        Self {
            coordinator: SynergyM6Coordinator::new(
                local_host_id,
                local_os,
                transfer_engine_v3_enabled,
            ),
            drr: DrrScheduler::new(),
            drr_metrics: DrrMetrics::default(),
            external_transfers: BTreeMap::new(),
        }
    }

    /// Negotiates V3 (BLAKE3+LZ4) vs V2Legacy (SHA-256 raw) against peer capability bits.
    #[inline]
    pub fn negotiate_peer_mode(&self, peer_caps_raw: u64) -> TransferProtocolMode {
        self.coordinator
            .negotiate_peer_mode(CapabilityFlags::from_wire(peer_caps_raw))
    }

    /// Enqueues an M6 [`ScheduledWireFrame`] into TCP 49529 [`DrrScheduler`].
    pub fn enqueue_scheduled_frame(&mut self, frame: ScheduledWireFrame) {
        let priority = bulk_priority_from_synergy(frame.priority);
        self.enqueue_bulk(priority, frame.flow_id, frame.payload);
    }

    /// Enqueues a raw bulk payload into TCP 49529 [`DrrScheduler`].
    pub fn enqueue_bulk(&mut self, priority: BulkPriority, flow_id: u32, payload: Vec<u8>) {
        self.drr.enqueue(priority, flow_id, payload);
        self.refresh_drr_queued_bytes();
    }

    /// Dequeues the next scheduled [`BulkFrame`] (with `P0` preemption over `P1`/`P2`) and
    /// updates DRR dequeue metrics.
    pub fn dequeue_bulk(&mut self) -> Option<BulkFrame> {
        let frame = self.drr.dequeue()?;
        match frame.priority {
            BulkPriority::P0 => {
                self.drr_metrics.p0_dequeued = self.drr_metrics.p0_dequeued.saturating_add(1);
            }
            BulkPriority::P1 => {
                self.drr_metrics.p1_dequeued = self.drr_metrics.p1_dequeued.saturating_add(1);
            }
            BulkPriority::P2 => {
                self.drr_metrics.p2_dequeued = self.drr_metrics.p2_dequeued.saturating_add(1);
            }
        }
        self.refresh_drr_queued_bytes();
        Some(frame)
    }

    /// Drops all queued frames belonging to `flow_id` and updates `queued_bytes`.
    pub fn cancel_flow(&mut self, flow_id: u32) -> usize {
        let removed = self.drr.cancel_flow(flow_id);
        self.refresh_drr_queued_bytes();
        removed
    }

    /// Cancels `transfer_id` across both `file_engine`, external shell transfer summaries,
    /// and its corresponding DRR flow (`transfer_id as u32`).
    pub fn cancel_transfer(&mut self, transfer_id: u64) {
        let _ = self
            .coordinator
            .file_engine_mut()
            .cancel_transfer(transfer_id);
        self.external_transfers.remove(&transfer_id);
        let _ = self.cancel_flow(transfer_id as u32);
    }

    /// Upserts a shell-reported active transfer summary.
    pub fn upsert_transfer_summary(&mut self, summary: TransferSummary) {
        self.external_transfers.insert(summary.transfer_id, summary);
    }

    /// Removes a transfer from both shell-reported summaries and `file_engine` slots.
    pub fn remove_transfer_summary(&mut self, transfer_id: u64) {
        self.external_transfers.remove(&transfer_id);
        let _ = self
            .coordinator
            .file_engine_mut()
            .close_transfer(transfer_id);
    }

    /// Returns merged, sorted active transfer summaries from `file_engine` and shell upserts.
    pub fn merged_transfer_summaries(&self) -> Vec<TransferSummary> {
        let snap: M6SnapshotSummary = self.coordinator.snapshot_summary();
        let mut by_id: BTreeMap<u64, TransferSummary> = BTreeMap::new();
        for t in snap.active_transfers {
            by_id.insert(
                t.transfer_id,
                TransferSummary {
                    transfer_id: t.transfer_id,
                    item_count: t.item_count,
                    transferred_bytes: t.transferred_bytes,
                    total_bytes: t.total_bytes,
                },
            );
        }
        for (id, summary) in &self.external_transfers {
            by_id.insert(*id, summary.clone());
        }
        by_id.into_values().collect()
    }

    /// Evaluates a local clipboard observation JSON request through all 4 FSM layers.
    pub fn observe_local_clipboard_json(
        &mut self,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<String, RuntimeError> {
        let req: ClipboardObserveLocalRequest = serde_json::from_str(req_json)
            .map_err(|e| RuntimeError::InvalidArg(format!("invalid clipboard observe JSON: {e}")))?;

        let payload = match req.payload {
            LocalClipboardPayloadJson::Text { text } => LocalClipboardPayload::Text(text),
            LocalClipboardPayloadJson::ImagePng { data_base64 } => {
                let bytes = decode_base64(&data_base64)?;
                LocalClipboardPayload::ImagePng(bytes)
            }
            LocalClipboardPayloadJson::Blob { mime, data_base64 } => {
                let bytes = decode_base64(&data_base64)?;
                LocalClipboardPayload::Blob { mime, bytes }
            }
            LocalClipboardPayloadJson::Files {
                items,
                source_paths,
            } => LocalClipboardPayload::Files {
                items,
                source_paths,
            },
        };

        let format_refs: Vec<&str> = req.formats.iter().map(String::as_str).collect();
        let decision = self
            .coordinator
            .clipboard_mut()
            .on_local_clipboard_change(
                &format_refs,
                req.history_allowed,
                req.change_count,
                payload,
                now_mono_us,
            );
        let resp = ClipboardRouteDecisionJson::from(decision);
        serde_json::to_string(&resp).map_err(|e| RuntimeError::Proto(e.to_string()))
    }

    /// Ingests a remote clipboard JSON event (`0x20`, `0x21..0x23`, `0x24`, or clear-index)
    /// and returns the serialized [`ClipboardRemoteActionResponse`].
    pub fn ingest_remote_clipboard_json(
        &mut self,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<(String, bool), RuntimeError> {
        let req: ClipboardIngestRemoteRequest = serde_json::from_str(req_json)
            .map_err(|e| RuntimeError::InvalidArg(format!("invalid remote clipboard JSON: {e}")))?;

        let action = match req {
            ClipboardIngestRemoteRequest::Text {
                origin_host_id,
                logical_clock,
                text,
                expected_change_count,
            } => self.coordinator.clipboard_mut().on_remote_text(
                &origin_host_id,
                logical_clock,
                text,
                expected_change_count,
                now_mono_us,
            ),
            ClipboardIngestRemoteRequest::Blob {
                origin_host_id,
                logical_clock,
                mime,
                data_base64,
                expected_change_count,
            } => {
                let bytes = decode_base64(&data_base64)?;
                self.coordinator.clipboard_mut().on_remote_blob(
                    &origin_host_id,
                    logical_clock,
                    mime,
                    bytes,
                    expected_change_count,
                    now_mono_us,
                )
            }
            ClipboardIngestRemoteRequest::FileIndex {
                origin_host_id,
                logical_clock,
                token_hex,
                item_count,
                total_known_bytes,
                items,
                issued_mono_us,
                expires_mono_us,
            } => self.coordinator.clipboard_mut().on_remote_file_index(
                RemoteFileIndexPayload {
                    origin_host_id,
                    logical_clock,
                    token_hex,
                    item_count,
                    total_known_bytes,
                    items,
                    issued_mono_us,
                    expires_mono_us,
                },
                now_mono_us,
            ),
            ClipboardIngestRemoteRequest::ClearFileIndex => {
                self.coordinator.clipboard_mut().clear_remote_file_index()
            }
        };

        let triggers_file_receive = action.triggers_file_receive();
        debug_assert!(!triggers_file_receive);
        let force_publish = matches!(
            action,
            ClipboardRemoteAction::ArmedRemoteFileIndex(_)
                | ClipboardRemoteAction::ClearedRemoteFileIndex
        );
        let action_json = match action {
            ClipboardRemoteAction::IgnoredDisabled => ClipboardRemoteActionJson::IgnoredDisabled,
            ClipboardRemoteAction::IgnoredStale => ClipboardRemoteActionJson::IgnoredStale,
            ClipboardRemoteAction::ApplyText {
                logical_clock,
                origin_host_id,
                digest,
                text,
            } => ClipboardRemoteActionJson::ApplyText {
                logical_clock,
                origin_host_id,
                digest_hex: encode_hex_lower(&digest),
                text,
                echo_ttl_us: SELF_WRITE_ECHO_TTL_US,
            },
            ClipboardRemoteAction::ApplyBlob {
                logical_clock,
                origin_host_id,
                digest,
                mime,
                bytes,
            } => {
                let total_bytes = bytes.len();
                ClipboardRemoteActionJson::ApplyBlob {
                    logical_clock,
                    origin_host_id,
                    digest_hex: encode_hex_lower(&digest),
                    mime,
                    data_base64: encode_base64(&bytes),
                    total_bytes,
                    echo_ttl_us: SELF_WRITE_ECHO_TTL_US,
                }
            }
            ClipboardRemoteAction::ArmedRemoteFileIndex(payload) => {
                ClipboardRemoteActionJson::ArmedRemoteFileIndex { payload }
            }
            ClipboardRemoteAction::ClearedRemoteFileIndex => {
                ClipboardRemoteActionJson::ClearedRemoteFileIndex
            }
        };

        let echo_guard_armed = self
            .coordinator
            .clipboard()
            .echo_guard()
            .is_armed(now_mono_us);

        let resp = ClipboardRemoteActionResponse {
            action: action_json,
            triggers_file_receive,
            echo_guard_armed,
        };
        let json = serde_json::to_string(&resp).map_err(|e| RuntimeError::Proto(e.to_string()))?;
        Ok((json, force_publish))
    }

    /// Validates a 64-hex clipboard file pull token in constant time against the 16-slot 600s pool.
    pub fn validate_file_token_json(
        &mut self,
        token_hex: &str,
        now_mono_us: i64,
    ) -> Result<Option<String>, RuntimeError> {
        let Some(token) = self
            .coordinator
            .clipboard_mut()
            .token_pool_mut()
            .validate(token_hex, now_mono_us)
        else {
            return Ok(None);
        };
        let out = AuthorizedFileTokenJson {
            token_hex: token.token_hex.clone(),
            logical_clock: token.logical_clock,
            items: token.items.clone(),
            source_paths: token.source_paths.clone(),
            issued_mono_us: token.issued_mono_us,
            expires_mono_us: token.expires_mono_us,
        };
        serde_json::to_string(&out)
            .map(Some)
            .map_err(|e| RuntimeError::Proto(e.to_string()))
    }

    /// Authorizes an isolated outbound cross-screen drag (`0x2B`), returning JSON with the
    /// 30s one-shot `drag_token_hex` without touching clipboard state.
    pub fn authorize_outbound_drag_json(
        &mut self,
        default_source_host_id: &str,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<String, RuntimeError> {
        let req: DragAuthorizeOutboundRequest = serde_json::from_str(req_json)
            .map_err(|e| RuntimeError::InvalidArg(format!("invalid drag authorize JSON: {e}")))?;
        let source_host_id = req
            .source_host_id
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| default_source_host_id.to_owned());
        let source_os = req
            .source_os
            .as_deref()
            .map(host_os_kind_from_tag)
            .unwrap_or_else(|| self.coordinator.local_os());
        let target_os = host_os_kind_from_tag(&req.target_os);

        let sync_msg = self.coordinator.drag_mut().authorize_outbound(
            req.session_id,
            source_host_id,
            req.target_host_id,
            source_os,
            target_os,
            req.items,
            req.source_paths,
            now_mono_us,
        );
        let (issued_mono_us, expires_mono_us) = self
            .coordinator
            .drag()
            .active_outbound()
            .map(|g| (g.issued_mono_us, g.expires_mono_us))
            .unwrap_or((now_mono_us, now_mono_us));

        let resp = DragAuthorizeOutboundResponse {
            sync_msg,
            issued_mono_us,
            expires_mono_us,
        };
        serde_json::to_string(&resp).map_err(|e| RuntimeError::Proto(e.to_string()))
    }

    /// Validates and consumes an outbound drag token in constant time (one-shot, 30s TTL).
    pub fn validate_and_consume_drag_token_json(
        &mut self,
        token_hex: &str,
        now_mono_us: i64,
    ) -> Result<Option<String>, RuntimeError> {
        let Some(grant) = self
            .coordinator
            .drag_mut()
            .validate_and_consume_token(token_hex, now_mono_us)
        else {
            return Ok(None);
        };
        let out = OutboundDragGrantJson {
            session_id: grant.session_id,
            source_host_id: grant.source_host_id,
            target_host_id: grant.target_host_id,
            direction: grant.direction,
            drag_token_hex: grant.drag_token_hex,
            items: grant.items,
            source_paths: grant.source_paths,
            issued_mono_us: grant.issued_mono_us,
            expires_mono_us: grant.expires_mono_us,
        };
        serde_json::to_string(&out)
            .map(Some)
            .map_err(|e| RuntimeError::Proto(e.to_string()))
    }

    /// Revokes active drag sessions. If `drag_id` is `None` or empty, revokes unconditionally;
    /// otherwise revokes only if `drag_id` matches the active outbound/inbound `session_id`
    /// (decimal) or `drag_token_hex` (constant-time).
    pub fn revoke_drag(&mut self, drag_id: Option<&str>) {
        let Some(id) = drag_id.filter(|s| !s.is_empty()) else {
            self.coordinator.drag_mut().revoke();
            return;
        };
        let outbound_matches = self.coordinator.drag().active_outbound().is_some_and(|g| {
            g.session_id.to_string() == id || ct_eq(g.drag_token_hex.as_bytes(), id.as_bytes())
        });
        let inbound_matches = self.coordinator.drag().active_inbound().is_some_and(|s| {
            s.session_id.to_string() == id || ct_eq(s.drag_token_hex.as_bytes(), id.as_bytes())
        });
        if outbound_matches || inbound_matches {
            self.coordinator.drag_mut().revoke();
        }
    }

    fn refresh_drr_queued_bytes(&mut self) {
        self.drr_metrics.queued_bytes = BulkPriority::ALL
            .iter()
            .map(|&p| self.drr.queued_bytes(p))
            .sum();
    }
}

fn encode_base64(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    for chunk in input.chunks(3) {
        let b0 = chunk[0];
        let b1 = *chunk.get(1).unwrap_or(&0);
        let b2 = *chunk.get(2).unwrap_or(&0);
        out.push(TABLE[(b0 >> 2) as usize] as char);
        out.push(TABLE[(((b0 & 0x03) << 4) | (b1 >> 4)) as usize] as char);
        if chunk.len() > 1 {
            out.push(TABLE[(((b1 & 0x0F) << 2) | (b2 >> 6)) as usize] as char);
        } else {
            out.push('=');
        }
        if chunk.len() > 2 {
            out.push(TABLE[(b2 & 0x3F) as usize] as char);
        } else {
            out.push('=');
        }
    }
    out
}

fn decode_base64(input: &str) -> Result<Vec<u8>, RuntimeError> {
    let bytes: Vec<u8> = input
        .bytes()
        .filter(|b| !b.is_ascii_whitespace())
        .collect();
    if bytes.is_empty() {
        return Ok(Vec::new());
    }
    if bytes.len() % 4 != 0 {
        return Err(RuntimeError::InvalidArg(
            "invalid base64 payload: length must be a multiple of 4".into(),
        ));
    }

    let val = |b: u8| -> Option<u8> {
        match b {
            b'A'..=b'Z' => Some(b - b'A'),
            b'a'..=b'z' => Some(b - b'a' + 26),
            b'0'..=b'9' => Some(b - b'0' + 52),
            b'+' => Some(62),
            b'/' => Some(63),
            _ => None,
        }
    };

    let mut out = Vec::with_capacity((bytes.len() / 4) * 3);
    let total_chunks = bytes.len() / 4;
    for (idx, chunk) in bytes.chunks_exact(4).enumerate() {
        let is_last = idx + 1 == total_chunks;
        let a = val(chunk[0]).ok_or_else(|| {
            RuntimeError::InvalidArg("invalid base64 payload: bad character".into())
        })?;
        let b = val(chunk[1]).ok_or_else(|| {
            RuntimeError::InvalidArg("invalid base64 payload: bad character".into())
        })?;
        let pad2 = chunk[2] == b'=';
        let pad3 = chunk[3] == b'=';
        if (pad2 || pad3) && !is_last {
            return Err(RuntimeError::InvalidArg(
                "invalid base64 payload: unexpected padding".into(),
            ));
        }
        if pad2 && !pad3 {
            return Err(RuntimeError::InvalidArg(
                "invalid base64 payload: malformed padding".into(),
            ));
        }

        out.push((a << 2) | (b >> 4));
        if !pad2 {
            let c = val(chunk[2]).ok_or_else(|| {
                RuntimeError::InvalidArg("invalid base64 payload: bad character".into())
            })?;
            out.push((b << 4) | (c >> 2));
            if !pad3 {
                let d = val(chunk[3]).ok_or_else(|| {
                    RuntimeError::InvalidArg("invalid base64 payload: bad character".into())
                })?;
                out.push((c << 6) | d);
            }
        }
    }
    Ok(out)
}

fn encode_hex_lower(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0F) as usize] as char);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn base64_codec_round_trips_and_rejects_malformed_input() {
        for raw in [
            b"".as_slice(),
            b"f",
            b"fo",
            b"foo",
            b"foob",
            b"fooba",
            b"foobar",
            &[0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0xFF],
        ] {
            let enc = encode_base64(raw);
            let dec = decode_base64(&enc).unwrap();
            assert_eq!(dec, raw);
        }
        assert_eq!(encode_base64(b"foobar"), "Zm9vYmFy");
        assert!(decode_base64("abc").is_err());
        assert!(decode_base64("ab=c").is_err());
        assert!(decode_base64("!!!!").is_err());
    }
}
