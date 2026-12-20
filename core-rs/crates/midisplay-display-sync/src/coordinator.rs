//! Unified M3 + M4 Facade (`DisplaySyncCoordinator`) for `midisplay-runtime`.

use crate::ddc_relay::{DdcRelayAck, DdcRelayRequest, DdcRelayTracker, PendingDdcRelay};
use crate::off_host::{
    AutoDisconnectedRecord, OffHostDisconnectEvaluation, OffHostDisconnectInput,
    OffHostDisconnectPolicy, OffHostDisconnectState,
};
use crate::port_host::{
    PortHostAttributionEngine, PortHostAttributionInput, PortHostAttributionOutput,
};
use crate::seam::{
    deduplicate_shared_monitors_for_seams, resolve_workspace_seams, CalibrationCursorFrame,
    CalibrationError, CalibrationReason, CalibrationStateMachine, CalibrationStateSync,
    EdgePortalGlowEvaluator, EdgePortalGlowState, LocalSeamWarpConfig, LocalSeamWarpEngine,
    LocalSeamWarpResult, SoftKvmSuppressionGate, WorkspaceSeam, PPI_RECOMMENDATION_THRESHOLD,
};
use crate::topology::{
    merge_layout_lww, ScreenPoint, SharedMonitorGroup, SmartMonitorPortBinding,
    UnifiedWorkspaceLayout,
};
use midisplay_proto::HostId;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

/// Serde JSON-friendly summary snapshot of the M3 + M4 display sync coordinator.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct DisplaySyncSnapshotSummary {
    pub layout_revision: u64,
    pub active_node_count: usize,
    pub seam_count: usize,
    pub calibration_active: bool,
    pub pending_ddc_relays: usize,
    pub auto_disconnected_count: usize,
    pub recommended_local_warp: bool,
}

/// Unified Sans-IO M3 + M4 coordinator aggregating topology, seam warp, edge glow,
/// optical calibration, DDC relay tracking, `PortHostSync`, and `OffHostDisconnectPolicy`.
#[derive(Clone, Debug)]
pub struct DisplaySyncCoordinator {
    local_host_id: HostId,
    layout: UnifiedWorkspaceLayout,
    seams: Vec<WorkspaceSeam>,
    smart_bindings: Vec<SmartMonitorPortBinding>,
    active_shared_monitor_owners: BTreeMap<String, HostId>,
    local_warp: LocalSeamWarpEngine,
    edge_glow: EdgePortalGlowEvaluator,
    calibration: CalibrationStateMachine,
    ddc_tracker: DdcRelayTracker,
    locked_ports_by_monitor: BTreeMap<String, Option<u16>>,
    off_host_state: OffHostDisconnectState,
}

impl DisplaySyncCoordinator {
    /// Creates a new coordinator for `local_host_id`.
    pub fn new(local_host_id: HostId) -> Self {
        let layout = UnifiedWorkspaceLayout::empty(local_host_id.clone());
        let local_warp = LocalSeamWarpEngine::new(
            Some(local_host_id.clone()),
            Vec::new(),
            LocalSeamWarpConfig::default(),
            true,
        );
        Self {
            local_host_id,
            layout,
            seams: Vec::new(),
            smart_bindings: Vec::new(),
            active_shared_monitor_owners: BTreeMap::new(),
            local_warp,
            edge_glow: EdgePortalGlowEvaluator::new(),
            calibration: CalibrationStateMachine::new(),
            ddc_tracker: DdcRelayTracker::new(),
            locked_ports_by_monitor: BTreeMap::new(),
            off_host_state: OffHostDisconnectState::new(),
        }
    }

    #[inline]
    pub fn local_host_id(&self) -> &HostId {
        &self.local_host_id
    }

    #[inline]
    pub fn layout(&self) -> &UnifiedWorkspaceLayout {
        &self.layout
    }

    #[inline]
    pub fn seams(&self) -> &[WorkspaceSeam] {
        &self.seams
    }

    #[inline]
    pub fn local_warp(&self) -> &LocalSeamWarpEngine {
        &self.local_warp
    }

    #[inline]
    pub fn local_warp_mut(&mut self) -> &mut LocalSeamWarpEngine {
        &mut self.local_warp
    }

    #[inline]
    pub fn edge_glow(&self) -> &EdgePortalGlowEvaluator {
        &self.edge_glow
    }

    #[inline]
    pub fn calibration(&self) -> &CalibrationStateMachine {
        &self.calibration
    }

    #[inline]
    pub fn ddc_tracker(&self) -> &DdcRelayTracker {
        &self.ddc_tracker
    }

    #[inline]
    pub fn off_host_state(&self) -> &OffHostDisconnectState {
        &self.off_host_state
    }

    #[inline]
    pub fn off_host_state_mut(&mut self) -> &mut OffHostDisconnectState {
        &mut self.off_host_state
    }

    /// Returns the last attributed local port for a smart monitor, if any.
    #[inline]
    pub fn locked_port_for_monitor(&self, monitor_id: &str) -> Option<u16> {
        self.locked_ports_by_monitor
            .get(monitor_id)
            .copied()
            .flatten()
    }

    /// Merges an incoming workspace layout using Lamport LWW semantics.
    /// Returns `true` if the incoming layout superseded the current layout.
    pub fn merge_layout(&mut self, incoming: &UnifiedWorkspaceLayout) -> bool {
        let merged = merge_layout_lww(&self.layout, incoming);
        if merged == self.layout {
            return false;
        }
        self.layout = merged;
        self.recompute_seams_and_local_warp();
        true
    }

    /// Sets the workspace layout directly (for local authoritative edits) and recomputes seams.
    pub fn set_layout(&mut self, layout: UnifiedWorkspaceLayout) {
        self.layout = layout;
        self.recompute_seams_and_local_warp();
    }

    /// Toggles `is_active` for a display node and immediately recomputes seams over remaining active nodes.
    pub fn set_node_active(
        &mut self,
        host_id: &HostId,
        display_key: &str,
        active: bool,
    ) -> bool {
        if self.layout.set_node_active(host_id, display_key, active) {
            self.recompute_seams_and_local_warp();
            true
        } else {
            false
        }
    }

    /// Updates `PortHostSync` smart monitor bindings used in `SharedMonitorGroup` resolution
    /// and immediately recomputes deduplicated seams.
    pub fn set_smart_monitor_bindings(&mut self, bindings: Vec<SmartMonitorPortBinding>) {
        self.smart_bindings = bindings;
        self.recompute_seams_and_local_warp();
    }

    /// Updates authoritative active video-path owners keyed by `SharedMonitorGroup::group_id`
    /// or `smart_monitor_id` and immediately recomputes deduplicated seams.
    pub fn set_active_shared_monitor_owners(&mut self, owners: BTreeMap<String, HostId>) {
        self.active_shared_monitor_owners = owners;
        self.recompute_seams_and_local_warp();
    }

    /// Returns the configured active video-path owners for shared monitor groups.
    #[inline]
    pub fn active_shared_monitor_owners(&self) -> &BTreeMap<String, HostId> {
        &self.active_shared_monitor_owners
    }

    /// Resolves all shared physical monitor groups across the current workspace layout.
    pub fn shared_monitor_groups(&self) -> Vec<SharedMonitorGroup> {
        self.layout.shared_monitor_groups(&self.smart_bindings)
    }

    /// Processes a local cursor move through `LocalSeamWarpEngine`.
    pub fn process_local_cursor_move(
        &mut self,
        point: ScreenPoint,
        now_ms: i64,
        gate: SoftKvmSuppressionGate,
    ) -> Option<LocalSeamWarpResult> {
        self.local_warp.process_cursor_move(point, now_ms, gate)
    }

    /// Evaluates monochrome edge portal glow for `cursor` on a local display.
    pub fn evaluate_edge_glow(
        &mut self,
        cursor: ScreenPoint,
        local_display_key: &str,
        is_glow_allowed: bool,
    ) -> EdgePortalGlowState {
        let Some(local_node) = self
            .layout
            .nodes
            .iter()
            .find(|n| n.is_active && n.host_id == self.local_host_id && n.display_key == local_display_key)
        else {
            self.edge_glow.reset();
            return EdgePortalGlowState::hidden();
        };
        self.edge_glow
            .evaluate(cursor, local_node, &self.seams, is_glow_allowed)
    }

    /// Starts an optical ruler calibration session on `seam_id`.
    pub fn start_calibration(
        &mut self,
        calibration_id: u32,
        active_driver_host_id: HostId,
        seam_id: &str,
        now_ms: i64,
    ) -> Result<CalibrationStateSync, CalibrationError> {
        self.calibration.start(
            calibration_id,
            self.local_host_id.clone(),
            active_driver_host_id,
            seam_id,
            &self.layout,
            now_ms,
        )
    }

    /// Updates optical calibration cursor frame (`0x15`).
    pub fn update_calibration_cursor(
        &mut self,
        frame: CalibrationCursorFrame,
    ) -> Result<(), CalibrationError> {
        self.calibration.update_cursor(frame)
    }

    /// Adjusts calibration seam offset with `0.5 mm` quantization.
    pub fn adjust_calibration_offset_mm(&mut self, delta_mm: f64) -> Result<f64, CalibrationError> {
        self.calibration.apply_offset_delta_mm(delta_mm)
    }

    /// Confirms calibration, committing the revision-bumped layout and recomputing seams.
    pub fn confirm_calibration(
        &mut self,
        now_ms: i64,
    ) -> Result<CalibrationStateSync, CalibrationError> {
        let (committed, sync) = self.calibration.confirm(now_ms)?;
        self.layout = committed;
        self.recompute_seams_and_local_warp();
        Ok(sync)
    }

    /// Cancels calibration, restoring the pre-calibration layout.
    pub fn cancel_calibration(
        &mut self,
        reason: CalibrationReason,
        now_ms: i64,
    ) -> Option<CalibrationStateSync> {
        let (restored, sync) = self.calibration.cancel(reason, now_ms)?;
        self.layout = restored;
        self.recompute_seams_and_local_warp();
        Some(sync)
    }

    /// Registers an outgoing `0x12 DdcRelayRequest` for timeout tracking.
    pub fn register_ddc_relay(
        &mut self,
        target_host_id: HostId,
        request: DdcRelayRequest,
        now_ms: i64,
    ) -> PendingDdcRelay {
        self.ddc_tracker
            .register_outgoing(target_host_id, request, now_ms)
    }

    /// Completes an outgoing DDC relay when `0x13 DdcRelayAck` arrives.
    pub fn complete_ddc_relay(&mut self, ack: &DdcRelayAck) -> Option<PendingDdcRelay> {
        self.ddc_tracker.complete_with_ack(ack)
    }

    /// Polls timed-out DDC relays at `now_ms`.
    pub fn poll_ddc_timeouts(&mut self, now_ms: i64) -> Vec<DdcRelayAck> {
        self.ddc_tracker.poll_timeouts(now_ms)
    }

    /// Evaluates `PortHostAttributionEngine` for `monitor_id` and caches the resulting locked port.
    pub fn evaluate_port_host(
        &mut self,
        monitor_id: &str,
        input: &PortHostAttributionInput,
    ) -> PortHostAttributionOutput {
        let output = PortHostAttributionEngine::evaluate(input);
        self.locked_ports_by_monitor
            .insert(monitor_id.to_owned(), output.locked_local_port);
        output
    }

    /// Evaluates `OffHostDisconnectPolicy` for the current display/monitor snapshot.
    pub fn evaluate_off_host(
        &mut self,
        input: &OffHostDisconnectInput,
        now_ms: i64,
    ) -> OffHostDisconnectEvaluation {
        OffHostDisconnectPolicy::evaluate(input, &mut self.off_host_state, now_ms)
    }

    /// Records a user's manual re-enable of `monitor_id` (optionally still on `remote_source`),
    /// removing it from `auto_disconnected` and suppressing re-disconnect while on that source.
    pub fn note_user_manual_enable(&mut self, monitor_id: &str, remote_source: Option<u16>) {
        OffHostDisconnectPolicy::note_user_manual_enable(
            &mut self.off_host_state,
            monitor_id,
            remote_source,
        );
    }

    /// Records a user's manual disable of `monitor_id` without marking it policy-managed.
    pub fn note_user_manual_disable(&mut self, monitor_id: &str) {
        OffHostDisconnectPolicy::note_user_manual_disable(&mut self.off_host_state, monitor_id);
    }

    /// Feeds back an OS shell execution failure so off-host state stays consistent and failed
    /// reconnects preserve 250 ms retry scheduling.
    pub fn note_action_failed(
        &mut self,
        monitor_id: &str,
        was_reconnect: bool,
        original_record: Option<AutoDisconnectedRecord>,
        now_ms: i64,
    ) {
        OffHostDisconnectPolicy::note_action_failed(
            &mut self.off_host_state,
            monitor_id,
            was_reconnect,
            original_record,
            now_ms,
        );
    }

    /// Produces a serde JSON-friendly snapshot summary for `midisplay-runtime` and UI views.
    pub fn snapshot_summary(&self) -> DisplaySyncSnapshotSummary {
        let active_node_count = self.layout.nodes.iter().filter(|n| n.is_active).count();
        let recommended_local_warp = LocalSeamWarpEngine::should_recommend_local_warp(
            &self.layout.nodes,
            Some(&self.local_host_id),
            PPI_RECOMMENDATION_THRESHOLD,
        );
        DisplaySyncSnapshotSummary {
            layout_revision: self.layout.layout_revision,
            active_node_count,
            seam_count: self.seams.len(),
            calibration_active: self.calibration.is_active(),
            pending_ddc_relays: self.ddc_tracker.pending_count(),
            auto_disconnected_count: self.off_host_state.auto_disconnected_count(),
            recommended_local_warp,
        }
    }

    fn recompute_seams_and_local_warp(&mut self) {
        let deduplicated = deduplicate_shared_monitors_for_seams(
            &self.layout.nodes,
            &self.smart_bindings,
            &self.active_shared_monitor_owners,
        );
        self.seams = resolve_workspace_seams(&deduplicated);
        self.local_warp
            .update_displays(deduplicated, Some(self.local_host_id.clone()));
    }
}
