//! M3 + M4 Display Sync Runtime Control (`display_sync_ctl.rs`).
//!
//! Wraps `midisplay_display_sync::DisplaySyncCoordinator` inside `RuntimeInner`,
//! exposing structured JSON command handlers for:
//! - Physical millimeter topology apply / LWW merge / query (`UnifiedWorkspaceLayout`)
//! - `LocalSeamWarpEngine` cursor step evaluation & PPI warp recommendation
//! - `EdgePortalGlowEvaluator` monochrome portal glow evaluation
//! - Optical ruler calibration (`0x14` / `0x15` state & cursor frames)
//! - `PortHostSync` Choice-B sticky port attribution & BLE/ADB codecs
//! - `OffHostDisconnectPolicy` anti-headless soft-disconnect / 0 ms reconnect / 15 s offline escape
//! - `DdcRelay` create request / handle incoming via `DdcExecutor` / process ack / expire timeouts

use crate::RuntimeError;
use midisplay_display_sync::{
    normalize_pnp_id, AutoDisconnectedRecord, BlePortHostCommand, CalibrationCursorFrame,
    CalibrationReason, CalibrationStateSync, ConnectedHostOs, DdcExecutor, DdcMonitorDescriptor,
    DdcRelayAck, DdcRelayErrorCode, DdcRelayRequest, DisplaySyncCoordinator,
    DisplaySyncSnapshotSummary, EdgePortalGlowState, LinkedTransport, LocalSeamWarpEngine,
    LocalSeamWarpResult, OffHostDisconnectAction, OffHostDisconnectInput, OffHostMonitorSnapshot,
    PortHostAttributionAction, PortHostAttributionInput, PortHostLease, PortHostSync, ScreenPoint,
    SharedMonitorGroup, SharedMonitorMatcher, SmartMonitorPortBinding, SoftKvmSuppressionGate,
    SystemDisplayDescriptor, UnifiedWorkspaceLayout, WorkspaceSeam, PPI_RECOMMENDATION_THRESHOLD,
};
use midisplay_proto::HostId;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

const fn default_true() -> bool {
    true
}

/// Fallback no-op DDC executor when no shell `MdShellVTable.ddc_execute` callback is wired.
struct UnwiredDdcExecutor;

impl DdcExecutor for UnwiredDdcExecutor {
    fn set_vcp(&mut self, _display_key: &str, _vcp_code: u8, _value: u16) -> Result<(), String> {
        Err("no platform DDC executor wired in MdShellVTable".to_owned())
    }
}

/// Payload parsed from `MdIntentKind::DisplayApplyTopology`.
#[derive(Clone, Debug, Deserialize)]
#[serde(untagged)]
enum DisplayApplyTopologyIntentPayload {
    Wrapped {
        layout: UnifiedWorkspaceLayout,
        #[serde(default)]
        merge_lww: bool,
        #[serde(default)]
        smart_bindings: Option<Vec<SmartMonitorPortBinding>>,
    },
    Direct(UnifiedWorkspaceLayout),
}

/// Payload parsed from `MdIntentKind::DisplayDdcSetVcp`.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct DisplayDdcSetVcpPayload {
    pub display_key: String,
    pub vcp_code: u8,
    pub value: u16,
}

/// Multiplexed JSON command request for `CoreRuntime::display_command_json` / `md_display_command_json`.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(tag = "cmd", rename_all = "snake_case")]
pub enum DisplayCommandRequest {
    ApplyTopology {
        layout: UnifiedWorkspaceLayout,
        #[serde(default)]
        merge_lww: bool,
        #[serde(default)]
        smart_bindings: Option<Vec<SmartMonitorPortBinding>>,
        #[serde(default)]
        active_shared_monitor_owners: Option<BTreeMap<String, HostId>>,
    },
    QueryTopology,
    LocalSeamWarp {
        point: ScreenPoint,
        now_ms: i64,
        #[serde(default)]
        gate: SoftKvmSuppressionGate,
        #[serde(default)]
        ppi_threshold: Option<f64>,
    },
    EdgeGlow {
        cursor: ScreenPoint,
        local_display_key: String,
        #[serde(default = "default_true")]
        is_glow_allowed: bool,
    },
    Calibration {
        #[serde(flatten)]
        action: CalibrationCommandAction,
    },
    PortHostEval {
        monitor_id: String,
        local_host_id: String,
        local_os: ConnectedHostOs,
        linked_transport: LinkedTransport,
        #[serde(default)]
        current_source: Option<u16>,
        #[serde(default)]
        locked_local_port: Option<u16>,
        #[serde(default)]
        raw_leases: Vec<PortHostLease>,
        #[serde(default)]
        plugged_ports: Option<Vec<u16>>,
        #[serde(default)]
        supported_ports: Option<Vec<u16>>,
        #[serde(default)]
        allow_dp_to_hdmi_fallback: bool,
    },
    PortHostCodec {
        #[serde(flatten)]
        op: PortHostCodecOp,
    },
    OffHostEval {
        feature_enabled: bool,
        #[serde(default)]
        is_topology_rebuild_active: bool,
        current_displays: Vec<SystemDisplayDescriptor>,
        monitors: Vec<OffHostMonitorSnapshot>,
        now_ms: i64,
    },
    /// Records a user's manual display enable/disable override so `OffHostDisconnectPolicy`
    /// never fights manual user actions (`note_user_manual_enable` / `note_user_manual_disable`).
    OffHostNoteManualOverride {
        #[serde(default)]
        monitor_id: Option<String>,
        #[serde(default)]
        display_id: Option<u32>,
        enabled: bool,
        #[serde(default)]
        effective_source: Option<u16>,
        #[serde(default)]
        effective_local_port: Option<u16>,
    },
    /// Reports the OS execution result of an emitted `OffHostDisconnectAction` so failed
    /// `setDisplayEnabled` calls roll back state and preserve 250 ms retry scheduling.
    #[serde(alias = "off_host_commit_result")]
    OffHostActionOutcome {
        monitor_id: String,
        was_reconnect: bool,
        succeeded: bool,
        #[serde(default)]
        original_record: Option<AutoDisconnectedRecord>,
        #[serde(default)]
        display_id: Option<u32>,
        #[serde(default)]
        local_port: Option<u16>,
        #[serde(default)]
        disconnected_at_ms: Option<i64>,
        now_ms: i64,
    },
    DdcRelay {
        #[serde(flatten)]
        op: DdcRelayCommandOp,
    },
    Summary,
}

/// Optical calibration sub-actions (`cmd = "calibration"`).
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum CalibrationCommandAction {
    Start {
        calibration_id: u32,
        active_driver_host_id: HostId,
        seam_id: String,
        now_ms: i64,
    },
    UpdateCursor {
        calibration_id: u32,
        visible: bool,
        dragging: bool,
        cursor_x_mm: f32,
        cursor_y_mm: f32,
    },
    AdjustOffset {
        delta_mm: f64,
    },
    Confirm {
        now_ms: i64,
    },
    Cancel {
        reason: CalibrationReason,
        now_ms: i64,
    },
    Status,
}

/// BLE/ADB `PortHostSync` wire codec operations (`cmd = "port_host_codec"`).
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(tag = "op", rename_all = "snake_case")]
pub enum PortHostCodecOp {
    EncodeBleClaim {
        source: u16,
        os: ConnectedHostOs,
        host_id: String,
    },
    EncodeBleClear {
        source: u16,
        host_id: String,
    },
    ParseBle {
        line: String,
    },
    ParseAdbLeases {
        raw: String,
    },
    EncodeAdbLeases {
        leases: Vec<PortHostLease>,
    },
    ParseAdbProbe {
        output: String,
    },
}

/// DDC relay sub-operations (`cmd = "ddc_relay"`).
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(tag = "op", rename_all = "snake_case")]
pub enum DdcRelayCommandOp {
    CreateRequest {
        target_host_id: HostId,
        request: DdcRelayRequest,
        now_ms: i64,
    },
    HandleIncoming {
        request: DdcRelayRequest,
        local_monitors: Vec<DdcMonitorDescriptor>,
        #[serde(default)]
        elapsed_ms: u32,
    },
    ProcessAck {
        ack: DdcRelayAck,
    },
    ExpireTimeouts {
        now_ms: i64,
    },
    ExecuteLocal {
        display_key: String,
        vcp_code: u8,
        value: u16,
    },
}

/// JSON-serializable mirror of `PortHostAttributionAction`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum PortHostAttributionActionJson {
    None,
    Claim { source: u16 },
    Clear,
}

impl From<PortHostAttributionAction> for PortHostAttributionActionJson {
    fn from(value: PortHostAttributionAction) -> Self {
        match value {
            PortHostAttributionAction::None => Self::None,
            PortHostAttributionAction::Claim { source } => Self::Claim { source },
            PortHostAttributionAction::Clear => Self::Clear,
        }
    }
}

/// JSON-serializable mirror of `BlePortHostCommand`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum BlePortHostCommandJson {
    Claim {
        source: u16,
        os: ConnectedHostOs,
        host_id: String,
    },
    Clear {
        source: u16,
        host_id: String,
    },
}

#[derive(Clone, Debug, Serialize)]
struct ApplyTopologyResponse {
    applied: bool,
    layout_revision: u64,
    seams: Vec<WorkspaceSeam>,
    shared_monitor_groups: Vec<SharedMonitorGroup>,
    summary: DisplaySyncSnapshotSummary,
}

#[derive(Clone, Debug, Serialize)]
struct QueryTopologyResponse<'a> {
    layout: &'a UnifiedWorkspaceLayout,
    seams: &'a [WorkspaceSeam],
    shared_monitor_groups: Vec<SharedMonitorGroup>,
    summary: DisplaySyncSnapshotSummary,
}

#[derive(Clone, Debug, Serialize)]
struct LocalSeamWarpResponse {
    warp: Option<LocalSeamWarpResult>,
    recommended_local_warp: bool,
}

#[derive(Clone, Debug, Serialize)]
struct PortHostEvalResponse {
    locked_local_port: Option<u16>,
    action: PortHostAttributionActionJson,
    lock_changed: bool,
    port_hosts: BTreeMap<u16, ConnectedHostOs>,
}

#[derive(Clone, Debug, Serialize)]
struct OffHostEvalResponse {
    actions: Vec<OffHostDisconnectAction>,
    next_wakeup_delay_ms: Option<i64>,
    auto_disconnected_count: usize,
}

#[derive(Clone, Debug, Serialize)]
struct DdcCreateRequestResponse {
    request_id: u64,
    target_host_id: HostId,
    deadline_ms: i64,
    request: DdcRelayRequest,
    pending_count: usize,
}

#[derive(Clone, Debug, Serialize)]
struct DdcProcessAckResponse {
    matched: bool,
    pending_count: usize,
}

#[derive(Clone, Debug, Serialize)]
struct DdcExpireTimeoutsResponse {
    timed_out_acks: Vec<DdcRelayAck>,
    pending_count: usize,
}

#[derive(Clone, Debug, Serialize)]
struct DdcExecuteLocalResponse {
    ok: bool,
    error: Option<String>,
}

#[derive(Clone, Debug, Serialize)]
struct OffHostAckResponse {
    ok: bool,
    auto_disconnected_count: usize,
}

#[derive(Clone, Debug, Serialize)]
struct CalibrationSyncResponse {
    active: bool,
    sync: Option<CalibrationStateSync>,
    summary: DisplaySyncSnapshotSummary,
}

/// Phase-2 DDC hardware execution payload deferred until AFTER `Mutex<RuntimeInner>` is dropped
/// (eliminating callback re-entrancy deadlocks, P0-1).
#[derive(Clone, Debug)]
pub(crate) enum PendingDdcExecution {
    IncomingRelay {
        request_id: u64,
        display_key: String,
        vcp_code: u8,
        value: u16,
        elapsed_ms: u32,
    },
    Local {
        display_key: String,
        vcp_code: u8,
        value: u16,
    },
}

impl PendingDdcExecution {
    /// Executes the DDC/CI VCP write synchronously outside any runtime lock.
    pub fn execute_unlocked(&self, ddc_executor: Option<&mut dyn DdcExecutor>) -> Result<(), String> {
        let mut fallback = UnwiredDdcExecutor;
        let exec: &mut dyn DdcExecutor = match ddc_executor {
            Some(e) => e,
            None => &mut fallback,
        };
        let (display_key, vcp_code, value) = match self {
            Self::IncomingRelay {
                display_key,
                vcp_code,
                value,
                ..
            }
            | Self::Local {
                display_key,
                vcp_code,
                value,
            } => (display_key.as_str(), *vcp_code, *value),
        };
        exec.set_vcp(display_key, vcp_code, value)
    }

    /// Formats the Phase-3 JSON response from the unlocked DDC execution result.
    pub fn into_response_json(self, result: Result<(), String>) -> Result<String, RuntimeError> {
        match self {
            Self::IncomingRelay {
                request_id,
                display_key,
                value,
                elapsed_ms,
                ..
            } => {
                let ack = match result {
                    Ok(()) => DdcRelayAck::success(request_id, display_key, value, elapsed_ms),
                    Err(err) => DdcRelayAck::failure(
                        request_id,
                        DdcRelayErrorCode::BusWriteFailed,
                        err,
                        Some(display_key),
                        elapsed_ms,
                    ),
                };
                serde_json::to_string(&ack).map_err(|e| RuntimeError::Proto(e.to_string()))
            }
            Self::Local { .. } => {
                let resp = match result {
                    Ok(()) => DdcExecuteLocalResponse {
                        ok: true,
                        error: None,
                    },
                    Err(err) => DdcExecuteLocalResponse {
                        ok: false,
                        error: Some(err),
                    },
                };
                serde_json::to_string(&resp).map_err(|e| RuntimeError::Proto(e.to_string()))
            }
        }
    }
}

/// Phase-1 result of preparing a `DisplayCommandRequest` under `Mutex<RuntimeInner>`.
pub(crate) enum PreparedDisplayCommand {
    Completed {
        response_json: String,
        mutated: bool,
    },
    NeedsDdcExecute(PendingDdcExecution),
}

/// Runtime-owned M3 + M4 display sync control state.
#[derive(Debug)]
pub(crate) struct DisplaySyncControlState {
    pub coordinator: DisplaySyncCoordinator,
    pub calibration_override_active: bool,
    /// Snapshots of `AutoDisconnectedRecord` removed by `OffHostEval` reconnect actions so
    /// subsequent `OffHostActionOutcome { was_reconnect: true, succeeded: false }` can restore
    /// them even when the caller omits `original_record`.
    last_reconnect_records: BTreeMap<String, AutoDisconnectedRecord>,
}

impl DisplaySyncControlState {
    pub fn new(local_host_id: HostId) -> Self {
        Self {
            coordinator: DisplaySyncCoordinator::new(local_host_id),
            calibration_override_active: false,
            last_reconnect_records: BTreeMap::new(),
        }
    }

    /// Returns whether optical screen calibration is active (either via FSM or explicit intent toggle).
    #[inline]
    pub fn is_calibration_active(&self) -> bool {
        self.calibration_override_active || self.coordinator.calibration().is_active()
    }

    /// Returns the combined `DisplaySyncSnapshotSummary` for `CoreStateSnapshot`.
    pub fn snapshot_summary(&self) -> DisplaySyncSnapshotSummary {
        let mut s = self.coordinator.snapshot_summary();
        s.calibration_active = self.is_calibration_active();
        s
    }

    /// Handles `MdIntentKind::DisplayApplyTopology`.
    pub fn handle_apply_topology_intent(&mut self, payload: &[u8]) -> Result<(), RuntimeError> {
        if payload.is_empty() {
            return Ok(());
        }
        let parsed: DisplayApplyTopologyIntentPayload = serde_json::from_slice(payload)
            .map_err(|e| RuntimeError::InvalidArg(format!("invalid topology payload JSON: {e}")))?;
        match parsed {
            DisplayApplyTopologyIntentPayload::Direct(layout) => {
                self.coordinator.set_layout(layout);
            }
            DisplayApplyTopologyIntentPayload::Wrapped {
                layout,
                merge_lww,
                smart_bindings,
            } => {
                if let Some(bindings) = smart_bindings {
                    self.coordinator.set_smart_monitor_bindings(bindings);
                }
                if merge_lww {
                    let _ = self.coordinator.merge_layout(&layout);
                } else {
                    self.coordinator.set_layout(layout);
                }
            }
        }
        Ok(())
    }

    /// Handles `MdIntentKind::DisplaySetCalibrationActive`.
    pub fn handle_set_calibration_active_intent(&mut self, active: bool, now_ms: i64) {
        self.calibration_override_active = active;
        if !active && self.coordinator.calibration().is_active() {
            let _ = self
                .coordinator
                .cancel_calibration(CalibrationReason::UserCancel, now_ms);
        }
    }

    /// Parses & validates `MdIntentKind::DisplayDdcSetVcp` payload into `(display_key, vcp_code, value)`
    /// without invoking `DdcExecutor` (so the caller can drop `Mutex<RuntimeInner>` first).
    pub fn parse_ddc_set_vcp_intent(
        int_arg0: i64,
        int_arg1: i64,
        payload: &[u8],
    ) -> Result<DisplayDdcSetVcpPayload, RuntimeError> {
        if !payload.is_empty() && payload[0] == b'{' {
            serde_json::from_slice::<DisplayDdcSetVcpPayload>(payload)
                .map_err(|e| RuntimeError::InvalidArg(format!("invalid DDC intent JSON: {e}")))
        } else {
            let display_key = std::str::from_utf8(payload)
                .map_err(|_| RuntimeError::InvalidArg("display_key not utf-8".into()))?
                .to_owned();
            let vcp_code = u8::try_from(int_arg0)
                .map_err(|_| RuntimeError::InvalidArg("vcp_code out of u8 range".into()))?;
            let value = u16::try_from(int_arg1)
                .map_err(|_| RuntimeError::InvalidArg("vcp value out of u16 range".into()))?;
            Ok(DisplayDdcSetVcpPayload {
                display_key,
                vcp_code,
                value,
            })
        }
    }

    /// Phase-1 multiplexed JSON command dispatcher for M3/M4 display sync operations.
    ///
    /// Commands that invoke `DdcExecutor` return `PreparedDisplayCommand::NeedsDdcExecute` so the
    /// runtime can drop `Mutex<RuntimeInner>` BEFORE calling into `MdShellVTable.ddc_execute`.
    pub fn prepare_command_json(
        &mut self,
        req_json: &str,
    ) -> Result<PreparedDisplayCommand, RuntimeError> {
        let req: DisplayCommandRequest = serde_json::from_str(req_json).map_err(|e| {
            RuntimeError::InvalidArg(format!("invalid display command JSON: {e}"))
        })?;

        match req {
            DisplayCommandRequest::ApplyTopology {
                layout,
                merge_lww,
                smart_bindings,
                active_shared_monitor_owners,
            } => {
                if let Some(bindings) = smart_bindings {
                    self.coordinator.set_smart_monitor_bindings(bindings);
                }
                if let Some(owners) = active_shared_monitor_owners {
                    self.coordinator.set_active_shared_monitor_owners(owners);
                }
                let applied = if merge_lww {
                    self.coordinator.merge_layout(&layout)
                } else {
                    self.coordinator.set_layout(layout);
                    true
                };
                let resp = ApplyTopologyResponse {
                    applied,
                    layout_revision: self.coordinator.layout().layout_revision,
                    seams: self.coordinator.seams().to_vec(),
                    shared_monitor_groups: self.coordinator.shared_monitor_groups(),
                    summary: self.snapshot_summary(),
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: applied,
                })
            }
            DisplayCommandRequest::QueryTopology => {
                let resp = QueryTopologyResponse {
                    layout: self.coordinator.layout(),
                    seams: self.coordinator.seams(),
                    shared_monitor_groups: self.coordinator.shared_monitor_groups(),
                    summary: self.snapshot_summary(),
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: false,
                })
            }
            DisplayCommandRequest::LocalSeamWarp {
                point,
                now_ms,
                gate,
                ppi_threshold,
            } => {
                let warp = self
                    .coordinator
                    .process_local_cursor_move(point, now_ms, gate);
                let threshold = ppi_threshold.unwrap_or(PPI_RECOMMENDATION_THRESHOLD);
                let recommended = LocalSeamWarpEngine::should_recommend_local_warp(
                    &self.coordinator.layout().nodes,
                    Some(self.coordinator.local_host_id()),
                    threshold,
                );
                let resp = LocalSeamWarpResponse {
                    warp,
                    recommended_local_warp: recommended,
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: false,
                })
            }
            DisplayCommandRequest::EdgeGlow {
                cursor,
                local_display_key,
                is_glow_allowed,
            } => {
                let glow: EdgePortalGlowState = self.coordinator.evaluate_edge_glow(
                    cursor,
                    &local_display_key,
                    is_glow_allowed,
                );
                let json = serde_json::to_string(&glow)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: false,
                })
            }
            DisplayCommandRequest::Calibration { action } => match action {
                CalibrationCommandAction::Start {
                    calibration_id,
                    active_driver_host_id,
                    seam_id,
                    now_ms,
                } => {
                    let sync = self
                        .coordinator
                        .start_calibration(calibration_id, active_driver_host_id, &seam_id, now_ms)
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let resp = CalibrationSyncResponse {
                        active: self.is_calibration_active(),
                        sync: Some(sync),
                        summary: self.snapshot_summary(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: true,
                    })
                }
                CalibrationCommandAction::UpdateCursor {
                    calibration_id,
                    visible,
                    dragging,
                    cursor_x_mm,
                    cursor_y_mm,
                } => {
                    let frame = CalibrationCursorFrame {
                        calibration_id,
                        visible,
                        dragging,
                        cursor_x_mm,
                        cursor_y_mm,
                    };
                    let encoded = frame
                        .encode()
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    self.coordinator
                        .update_calibration_cursor(frame)
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let hex: String = encoded.iter().map(|b| format!("{b:02x}")).collect();
                    let json = serde_json::json!({
                        "ok": true,
                        "frame_hex": hex,
                    })
                    .to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                CalibrationCommandAction::AdjustOffset { delta_mm } => {
                    let total_mm = self
                        .coordinator
                        .adjust_calibration_offset_mm(delta_mm)
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let json = serde_json::json!({
                        "ok": true,
                        "cumulative_delta_mm": total_mm,
                    })
                    .to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                CalibrationCommandAction::Confirm { now_ms } => {
                    let sync = self
                        .coordinator
                        .confirm_calibration(now_ms)
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    self.calibration_override_active = false;
                    let resp = CalibrationSyncResponse {
                        active: self.is_calibration_active(),
                        sync: Some(sync),
                        summary: self.snapshot_summary(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: true,
                    })
                }
                CalibrationCommandAction::Cancel { reason, now_ms } => {
                    let sync = self.coordinator.cancel_calibration(reason, now_ms);
                    self.calibration_override_active = false;
                    let resp = CalibrationSyncResponse {
                        active: self.is_calibration_active(),
                        sync,
                        summary: self.snapshot_summary(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: true,
                    })
                }
                CalibrationCommandAction::Status => {
                    let resp = CalibrationSyncResponse {
                        active: self.is_calibration_active(),
                        sync: None,
                        summary: self.snapshot_summary(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
            },
            DisplayCommandRequest::PortHostEval {
                monitor_id,
                local_host_id,
                local_os,
                linked_transport,
                current_source,
                locked_local_port,
                raw_leases,
                plugged_ports,
                supported_ports,
                allow_dp_to_hdmi_fallback,
            } => {
                let input = PortHostAttributionInput {
                    local_host_id,
                    local_os,
                    linked_transport,
                    current_source,
                    locked_local_port: locked_local_port
                        .or_else(|| self.coordinator.locked_port_for_monitor(&monitor_id)),
                    raw_leases,
                    plugged_ports: plugged_ports.map(|v| v.into_iter().collect::<BTreeSet<_>>()),
                    supported_ports: supported_ports
                        .map(|v| v.into_iter().collect::<BTreeSet<_>>()),
                    allow_dp_to_hdmi_fallback,
                };
                let out = self.coordinator.evaluate_port_host(&monitor_id, &input);
                let resp = PortHostEvalResponse {
                    locked_local_port: out.locked_local_port,
                    action: PortHostAttributionActionJson::from(out.action),
                    lock_changed: out.lock_changed,
                    port_hosts: out.port_hosts,
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: false,
                })
            }
            DisplayCommandRequest::PortHostCodec { op } => match op {
                PortHostCodecOp::EncodeBleClaim {
                    source,
                    os,
                    host_id,
                } => {
                    let line = BlePortHostCommand::Claim {
                        source,
                        os,
                        host_id,
                    }
                    .format()
                    .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let json = serde_json::json!({ "command": line }).to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                PortHostCodecOp::EncodeBleClear { source, host_id } => {
                    let line = BlePortHostCommand::Clear { source, host_id }
                        .format()
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let json = serde_json::json!({ "command": line }).to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                PortHostCodecOp::ParseBle { line } => {
                    let parsed = BlePortHostCommand::parse(&line)
                        .map_err(|e| RuntimeError::InvalidArg(e.to_string()))?;
                    let dto = match parsed {
                        BlePortHostCommand::Claim {
                            source,
                            os,
                            host_id,
                        } => BlePortHostCommandJson::Claim {
                            source,
                            os,
                            host_id,
                        },
                        BlePortHostCommand::Clear { source, host_id } => {
                            BlePortHostCommandJson::Clear { source, host_id }
                        }
                    };
                    let json = serde_json::to_string(&dto)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                PortHostCodecOp::ParseAdbLeases { raw } => {
                    let leases = PortHostSync::parse_adb_leases(&raw);
                    let json = serde_json::json!({ "leases": leases }).to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                PortHostCodecOp::EncodeAdbLeases { leases } => {
                    let encoded = PortHostSync::encode_adb_leases(&leases);
                    let put_command = PortHostSync::format_adb_put_command(&leases);
                    let json = serde_json::json!({
                        "encoded": encoded,
                        "put_command": put_command,
                    })
                    .to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
                PortHostCodecOp::ParseAdbProbe { output } => {
                    let snap = PortHostSync::parse_adb_probe_output(&output);
                    let active = snap.active_leases();
                    let plugged: Option<Vec<u16>> =
                        snap.plugged_ports.map(|set| set.into_iter().collect());
                    let json = serde_json::json!({
                        "uptime_sec": snap.uptime_sec,
                        "raw_leases": snap.raw_leases,
                        "active_leases": active,
                        "plugged_ports": plugged,
                    })
                    .to_string();
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: false,
                    })
                }
            },
            DisplayCommandRequest::OffHostEval {
                feature_enabled,
                is_topology_rebuild_active,
                current_displays,
                monitors,
                now_ms,
            } => {
                let prev_count = self.coordinator.off_host_state().auto_disconnected_count();
                // Snapshot pre-eval auto-disconnected records for any monitor that may reconnect.
                let pre_records: BTreeMap<String, AutoDisconnectedRecord> = monitors
                    .iter()
                    .filter_map(|m| {
                        self.coordinator
                            .off_host_state()
                            .auto_disconnected_record(&m.monitor_id)
                            .map(|r| (m.monitor_id.clone(), r))
                    })
                    .collect();

                let input = OffHostDisconnectInput {
                    feature_enabled,
                    is_topology_rebuild_active,
                    current_displays,
                    monitors,
                };
                let eval = self.coordinator.evaluate_off_host(&input, now_ms);
                for action in &eval.actions {
                    if let OffHostDisconnectAction::Reconnect { monitor_id, .. } = action {
                        if let Some(&rec) = pre_records.get(monitor_id) {
                            self.last_reconnect_records.insert(monitor_id.clone(), rec);
                        }
                    }
                }
                let new_count = self.coordinator.off_host_state().auto_disconnected_count();
                let resp = OffHostEvalResponse {
                    actions: eval.actions,
                    next_wakeup_delay_ms: eval.next_wakeup_delay_ms,
                    auto_disconnected_count: new_count,
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: new_count != prev_count,
                })
            }
            DisplayCommandRequest::OffHostNoteManualOverride {
                monitor_id,
                display_id,
                enabled,
                effective_source,
                effective_local_port,
            } => {
                let prev_count = self.coordinator.off_host_state().auto_disconnected_count();
                if enabled {
                    if let Some(mid) = monitor_id.as_deref().filter(|s| !s.is_empty()) {
                        self.last_reconnect_records.remove(mid);
                        if effective_local_port.is_some() {
                            self.coordinator.off_host_state_mut().note_user_manual_enable(
                                mid,
                                effective_source,
                                effective_local_port,
                            );
                        } else {
                            self.coordinator
                                .note_user_manual_enable(mid, effective_source);
                        }
                    } else if let Some(did) = display_id {
                        self.coordinator
                            .off_host_state_mut()
                            .note_user_manual_enable_by_display_id(did);
                    } else {
                        return Err(RuntimeError::InvalidArg(
                            "off_host_note_manual_override(enabled=true) requires monitor_id or display_id"
                                .into(),
                        ));
                    }
                } else if let Some(mid) = monitor_id.as_deref().filter(|s| !s.is_empty()) {
                    self.last_reconnect_records.remove(mid);
                    self.coordinator.note_user_manual_disable(mid);
                } else {
                    return Err(RuntimeError::InvalidArg(
                        "off_host_note_manual_override(enabled=false) requires monitor_id".into(),
                    ));
                }
                let new_count = self.coordinator.off_host_state().auto_disconnected_count();
                let resp = OffHostAckResponse {
                    ok: true,
                    auto_disconnected_count: new_count,
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: new_count != prev_count,
                })
            }
            DisplayCommandRequest::OffHostActionOutcome {
                monitor_id,
                was_reconnect,
                succeeded,
                original_record,
                display_id,
                local_port,
                disconnected_at_ms,
                now_ms,
            } => {
                let prev_count = self.coordinator.off_host_state().auto_disconnected_count();
                if succeeded {
                    self.last_reconnect_records.remove(&monitor_id);
                } else {
                    let rec = original_record
                        .or_else(|| match (display_id, local_port) {
                            (Some(d), Some(p)) => Some(AutoDisconnectedRecord {
                                display_id: d,
                                local_port: p,
                                disconnected_at_ms: disconnected_at_ms.unwrap_or(now_ms),
                            }),
                            _ => None,
                        })
                        .or_else(|| self.last_reconnect_records.remove(&monitor_id));
                    self.coordinator
                        .note_action_failed(&monitor_id, was_reconnect, rec, now_ms);
                }
                let new_count = self.coordinator.off_host_state().auto_disconnected_count();
                let resp = OffHostAckResponse {
                    ok: true,
                    auto_disconnected_count: new_count,
                };
                let json = serde_json::to_string(&resp)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: new_count != prev_count,
                })
            }
            DisplayCommandRequest::DdcRelay { op } => match op {
                DdcRelayCommandOp::CreateRequest {
                    target_host_id,
                    request,
                    now_ms,
                } => {
                    let pending =
                        self.coordinator
                            .register_ddc_relay(target_host_id, request, now_ms);
                    let resp = DdcCreateRequestResponse {
                        request_id: pending.request_id,
                        target_host_id: pending.target_host_id,
                        deadline_ms: pending.deadline_ms,
                        request: pending.request,
                        pending_count: self.coordinator.ddc_tracker().pending_count(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: true,
                    })
                }
                DdcRelayCommandOp::HandleIncoming {
                    request,
                    local_monitors,
                    elapsed_ms,
                } => {
                    // Phase 1: Resolve target while locked; defer `ddc_executor.set_vcp` to Phase 2
                    // AFTER `Mutex<RuntimeInner>` is released (P0-1).
                    let Some(target) =
                        SharedMonitorMatcher::resolve_incoming_target(&request, &local_monitors)
                    else {
                        let request_pnp = normalize_pnp_id(&request.pnp_id);
                        let inactive_match = local_monitors.iter().any(|m| {
                            !m.is_active
                                && !m.is_smart_monitor
                                && ((!request.target_display_key.is_empty()
                                    && m.display_key == request.target_display_key)
                                    || (matches!(
                                        (request_pnp.as_deref(), m.normalized_pnp_id()),
                                        (Some(a), Some(b)) if a == b.as_str()
                                    ) && (request.serial_number == 0
                                        || m.serial_number == 0
                                        || m.serial_number == request.serial_number)))
                        });
                        let (code, msg) = if inactive_match {
                            (
                                DdcRelayErrorCode::TargetInactive,
                                "matched monitor is not currently active on this host",
                            )
                        } else {
                            (
                                DdcRelayErrorCode::TargetNotFound,
                                "no matching active local monitor found",
                            )
                        };
                        let ack = DdcRelayAck::failure(
                            request.request_id,
                            code,
                            msg,
                            None,
                            elapsed_ms,
                        );
                        let json = serde_json::to_string(&ack)
                            .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                        return Ok(PreparedDisplayCommand::Completed {
                            response_json: json,
                            mutated: false,
                        });
                    };

                    if !target.supports_ddc_input {
                        let ack = DdcRelayAck::failure(
                            request.request_id,
                            DdcRelayErrorCode::DdcNotSupported,
                            "matched monitor does not support DDC/CI control",
                            Some(target.display_key.clone()),
                            elapsed_ms,
                        );
                        let json = serde_json::to_string(&ack)
                            .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                        return Ok(PreparedDisplayCommand::Completed {
                            response_json: json,
                            mutated: false,
                        });
                    }

                    Ok(PreparedDisplayCommand::NeedsDdcExecute(
                        PendingDdcExecution::IncomingRelay {
                            request_id: request.request_id,
                            display_key: target.display_key.clone(),
                            vcp_code: request.vcp_code,
                            value: request.target_value,
                            elapsed_ms,
                        },
                    ))
                }
                DdcRelayCommandOp::ProcessAck { ack } => {
                    let matched = self.coordinator.complete_ddc_relay(&ack).is_some();
                    let resp = DdcProcessAckResponse {
                        matched,
                        pending_count: self.coordinator.ddc_tracker().pending_count(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: matched,
                    })
                }
                DdcRelayCommandOp::ExpireTimeouts { now_ms } => {
                    let timed_out_acks = self.coordinator.poll_ddc_timeouts(now_ms);
                    let changed = !timed_out_acks.is_empty();
                    let resp = DdcExpireTimeoutsResponse {
                        timed_out_acks,
                        pending_count: self.coordinator.ddc_tracker().pending_count(),
                    };
                    let json = serde_json::to_string(&resp)
                        .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                    Ok(PreparedDisplayCommand::Completed {
                        response_json: json,
                        mutated: changed,
                    })
                }
                DdcRelayCommandOp::ExecuteLocal {
                    display_key,
                    vcp_code,
                    value,
                } => Ok(PreparedDisplayCommand::NeedsDdcExecute(
                    PendingDdcExecution::Local {
                        display_key,
                        vcp_code,
                        value,
                    },
                )),
            },
            DisplayCommandRequest::Summary => {
                let summary = self.snapshot_summary();
                let json = serde_json::to_string(&summary)
                    .map_err(|e| RuntimeError::Proto(e.to_string()))?;
                Ok(PreparedDisplayCommand::Completed {
                    response_json: json,
                    mutated: false,
                })
            }
        }
    }
}
