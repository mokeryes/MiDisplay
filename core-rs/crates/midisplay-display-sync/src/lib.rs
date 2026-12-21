#![forbid(unsafe_code)]

//! M3 Multi-node physical millimeter topology & seam warp + M4 DDC relay,
//! `PortHostSync`, and `OffHostDisconnectPolicy` pure-Rust Sans-IO engine.

pub mod coordinator;
pub mod ddc_relay;
pub mod off_host;
pub mod port_host;
pub mod seam;
pub mod topology;

// Re-export key M3 topology types & functions (including all Phase 0 public items).
pub use topology::{
    effective_ppi, is_shared_physical_monitor, layout_event_unified_us, merge_layout_lww,
    relative_ppi_diff, resolve_shared_monitor_groups, DisplayEdge, RectF64, ScreenPoint,
    ScreenVector, SharedMonitorGroup, SharedMonitorMember, SmartMonitorPortBinding,
    UnifiedDisplayNode, UnifiedWorkspaceLayout, MILLIMETERS_PER_INCH, SHARED_SMART_MONITOR_PORTS,
};

// Re-export key M3 seam, warp, edge glow, and optical calibration types & constants.
pub use seam::{
    cross_host_hit_point, deduplicate_shared_monitors_for_seams, effective_crossing_range_pt,
    map_cross_host_seam_entry, outward_delta_component, resolve_cross_host_seams,
    resolve_intra_host_seams, resolve_intra_host_seams_with_thresholds, resolve_workspace_seams,
    resolve_workspace_seams_with_thresholds, CalibrationCursorFrame, CalibrationError,
    CalibrationReason, CalibrationStateMachine, CalibrationStateSync, CrossHostBounceGuard,
    DragSeamHysteresis, EdgePortalGlowEvaluator, EdgePortalGlowState, LocalSeamHysteresisLatch,
    LocalSeamWarpConfig, LocalSeamWarpEngine, LocalSeamWarpResult, SeamAxis, SeamGeometry,
    SeamKind, SoftKvmSuppressionGate, WorkspaceSeam, CALIBRATION_CURSOR_FRAME_LEN,
    CALIBRATION_STEP_MM, CORNER_DEADZONE_INSET_PT, CORNER_DEADZONE_MIN_SEAM_LENGTH_PT,
    DRAG_INNER_THRESHOLD_PT, DRAG_OUTER_THRESHOLD_PT, DRAG_OUTER_TOLERANCE_PT,
    DRAG_OUTER_WINDOW_MS, EDGE_ENTRY_INSET_PT, EDGE_GLOW_ENTER_DISTANCE_PT,
    EDGE_GLOW_EXIT_DISTANCE_PT, EDGE_GLOW_FULL_ALPHA_DISTANCE_PT, EDGE_GLOW_PARALLEL_PADDING_PT,
    EDGE_HIT_TOLERANCE_PT, LOCAL_WARP_COOLDOWN_MS, LOCAL_WARP_ENTRY_INSET_PX,
    LOCAL_WARP_HYSTERESIS_PX, PPI_RECOMMENDATION_THRESHOLD, REARM_CLEARANCE_PT,
    RE_CROSS_MIN_DWELL_MS, SEAM_MIN_OVERLAP_MM, SEAM_TOUCH_GAP_MAX_MM, SHALLOW_PULLBACK_PUSH_PT,
};

// Re-export key M4 DDC relay types & constants.
pub use ddc_relay::{
    normalize_pnp_id, DdcExecutor, DdcMonitorDescriptor, DdcRelayAck, DdcRelayErrorCode,
    DdcRelayRequest, DdcRelayTracker, MatchedSharedMonitor, PendingDdcRelay, SharedMonitorMatcher,
    DDC_RELAY_DEFAULT_TIMEOUT_MS, VCP_AUDIO_MUTE, VCP_AUDIO_VOLUME, VCP_INPUT_SOURCE,
    VCP_LG_EXTENDED_INPUT,
};

// Re-export key M4 PortHostSync & Choice-B attribution types & constants.
pub use port_host::{
    is_valid_host_token, is_valid_port_host_source, BlePortHostCommand, ConnectedHostOs,
    DisplayTransportFamily, LinkedTransport, PortHostAdbSnapshot, PortHostAttributionAction,
    PortHostAttributionEngine, PortHostAttributionInput, PortHostAttributionOutput, PortHostError,
    PortHostLease, PortHostSync, PortLeaseBackend, ALL_SMART_MONITOR_PORTS,
    DEFAULT_SUPPORTED_PORTS, DETECTABLE_PORTS, LEASE_TTL_SEC, PORT_HOST_NONE_VALUE,
    PORT_HOST_SETTINGS_KEY, RENEW_INTERVAL_SEC, TV_INPUT_PORT_MARKERS,
};

// Re-export key M4 OffHostDisconnectPolicy types & constants.
pub use off_host::{
    AutoDisconnectedRecord, OffHostClassification, OffHostDisconnectAction,
    OffHostDisconnectEvaluation, OffHostDisconnectInput, OffHostDisconnectPolicy,
    OffHostDisconnectState, OffHostMonitorSnapshot, OffHostReconnectReason, PendingOffHostWindow,
    SystemDisplayDescriptor, DISCONNECT_DEBOUNCE_MS, EXTERNAL_ACTIVE_GRACE_MS,
    OFFLINE_SAFETY_TIMEOUT_MS, RECONNECT_RETRY_INTERVAL_MS,
};

// Re-export unified coordinator facade.
pub use coordinator::{DisplaySyncCoordinator, DisplaySyncSnapshotSummary};

#[cfg(test)]
mod tests;
