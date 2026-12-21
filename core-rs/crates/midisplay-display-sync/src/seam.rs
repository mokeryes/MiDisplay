//! M3 Cross-Host Seam Solver, `LocalSeamWarpEngine`, Edge Portal Glow,
//! and Optical Ruler Calibration FSM (`0x14` / `0x15`).

use crate::topology::{
    relative_ppi_diff, resolve_shared_monitor_groups, DisplayEdge, ScreenPoint, ScreenVector,
    SharedMonitorMember, SmartMonitorPortBinding, UnifiedDisplayNode, UnifiedWorkspaceLayout,
};
use midisplay_proto::HostId;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

// ---------------------------------------------------------------------------
// Frozen Constants (RUST_CORE_SPEC §6.1.2 & LocalSeamWarpEngine.swift)
// ---------------------------------------------------------------------------

/// Maximum perpendicular gap between two adjacent screens in millimeters.
pub const SEAM_TOUCH_GAP_MAX_MM: f64 = 15.0;
/// Minimum parallel overlap between two adjacent screens in millimeters.
pub const SEAM_MIN_OVERLAP_MM: f64 = 20.0;
/// Cross-host target entry inward inset in logical points.
pub const EDGE_ENTRY_INSET_PT: f64 = 6.0;
/// Outer edge hit tolerance in logical points.
pub const EDGE_HIT_TOLERANCE_PT: f64 = 3.0;
/// Minimum dwell before allowing re-cross on the same seam edge (milliseconds).
pub const RE_CROSS_MIN_DWELL_MS: i64 = 28;
/// Spatial clearance depth required to re-arm the entry bounce guard (points).
pub const REARM_CLEARANCE_PT: f64 = 14.0;
/// Cumulative outward push required to pull back immediately during shallow entry (points).
pub const SHALLOW_PULLBACK_PUSH_PT: f64 = 10.0;
/// Corner deadzone inset applied at both ends of a seam when length `>= 60.0 pt`.
pub const CORNER_DEADZONE_INSET_PT: f64 = 12.0;
/// Minimum seam length in points to enable corner deadzones.
pub const CORNER_DEADZONE_MIN_SEAM_LENGTH_PT: f64 = 60.0;
/// Drag-mode cumulative outward push threshold on outer physical edge (points).
pub const DRAG_OUTER_THRESHOLD_PT: f64 = 14.0;
/// Drag-mode sliding window duration for outer edge push accumulation (milliseconds).
pub const DRAG_OUTER_WINDOW_MS: i64 = 150;
/// Drag-mode edge-hugging tolerance on outer physical edge (points).
pub const DRAG_OUTER_TOLERANCE_PT: f64 = 0.5;
/// Drag-mode overshoot threshold across an inner (sandwiched) cross-host seam (points).
pub const DRAG_INNER_THRESHOLD_PT: f64 = 6.0;
/// Anti-bounce cooldown for `LocalSeamWarpEngine` (milliseconds).
pub const LOCAL_WARP_COOLDOWN_MS: i64 = 100;
/// Reverse hysteresis distance for `LocalSeamWarpEngine` (OS points/pixels).
pub const LOCAL_WARP_HYSTERESIS_PX: f64 = 12.0;
/// Minimum inward entry inset for `LocalSeamWarpEngine` (OS points/pixels).
pub const LOCAL_WARP_ENTRY_INSET_PX: f64 = 1.0;
/// Relative PPI difference threshold above which local seam warp is recommended (`5%`).
pub const PPI_RECOMMENDATION_THRESHOLD: f64 = 0.05;
/// Parallel range extension on each end of a seam for edge portal glow (points).
pub const EDGE_GLOW_PARALLEL_PADDING_PT: f64 = 8.0;
/// Perpendicular activation distance for edge portal glow (points).
pub const EDGE_GLOW_ENTER_DISTANCE_PT: f64 = 28.0;
/// Perpendicular extinguish distance for edge portal glow (points; `4.0 pt` hysteresis).
pub const EDGE_GLOW_EXIT_DISTANCE_PT: f64 = 32.0;
/// Perpendicular distance at or below which glow intensity reaches `1.0` (points).
pub const EDGE_GLOW_FULL_ALPHA_DISTANCE_PT: f64 = 4.0;
/// Optical calibration quantization precision in millimeters.
pub const CALIBRATION_STEP_MM: f64 = 0.5;
/// Fixed wire length of `0x15 CalibrationCursorSync` in bytes.
pub const CALIBRATION_CURSOR_FRAME_LEN: usize = 16;

const PPI_THRESHOLD_EPSILON: f64 = 1e-9;
const GAP_TIE_EPSILON: f64 = 1e-6;
const SNAP_HALF_MM_MAX_ABS: f64 = 1.0e9;

#[inline]
fn clamp_f64(value: f64, lower: f64, upper: f64) -> f64 {
    value.max(lower).min(upper)
}

#[inline]
fn snap_half_mm(mm: f64) -> f64 {
    if !mm.is_finite() {
        return 0.0;
    }
    let clamped = clamp_f64(mm, -SNAP_HALF_MM_MAX_ABS, SNAP_HALF_MM_MAX_ABS);
    (clamped / CALIBRATION_STEP_MM).round() * CALIBRATION_STEP_MM
}

// ---------------------------------------------------------------------------
// Seam Geometry & Workspace Seam Graph Solver
// ---------------------------------------------------------------------------

/// Solved seam edge connecting two active displays in physical millimeters.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct SeamGeometry {
    pub from_display_key: String,
    pub to_display_key: String,
    pub overlap_mm: f64,
}

/// Orientation axis of a physical display seam.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum SeamAxis {
    /// Left/Right adjacency (shared vertical boundary, tangent along Y).
    Vertical,
    /// Top/Bottom adjacency (shared horizontal boundary, tangent along X).
    Horizontal,
}

/// Ownership classification of a workspace seam.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum SeamKind {
    /// Both displays belong to the same host.
    IntraHost,
    /// Displays belong to two distinct hosts.
    CrossHost,
}

/// Complete resolved seam descriptor between two active physical displays.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct WorkspaceSeam {
    pub seam_id: String,
    pub kind: SeamKind,
    pub axis: SeamAxis,
    pub anchor_host_id: HostId,
    pub anchor_display_key: String,
    pub target_host_id: HostId,
    pub target_display_key: String,
    pub anchor_edge: DisplayEdge,
    pub target_edge: DisplayEdge,
    pub overlap_start_mm: f64,
    pub overlap_end_mm: f64,
    pub overlap_mm: f64,
    pub gap_mm: f64,
    pub anchor_start_pt: f64,
    pub anchor_end_pt: f64,
    pub target_start_pt: f64,
    pub target_end_pt: f64,
}

impl WorkspaceSeam {
    /// Projects to the compact `SeamGeometry` representation.
    #[inline]
    pub fn to_geometry(&self) -> SeamGeometry {
        SeamGeometry {
            from_display_key: self.anchor_display_key.clone(),
            to_display_key: self.target_display_key.clone(),
            overlap_mm: self.overlap_mm,
        }
    }

    /// Returns `(source_edge, target_edge)` if this seam connects `from -> to` in either direction.
    pub fn edges_between(
        &self,
        from_host: &HostId,
        from_key: &str,
        to_host: &HostId,
        to_key: &str,
    ) -> Option<(DisplayEdge, DisplayEdge)> {
        if &self.anchor_host_id == from_host
            && self.anchor_display_key == from_key
            && &self.target_host_id == to_host
            && self.target_display_key == to_key
        {
            return Some((self.anchor_edge, self.target_edge));
        }
        if &self.target_host_id == from_host
            && self.target_display_key == from_key
            && &self.anchor_host_id == to_host
            && self.anchor_display_key == to_key
        {
            return Some((self.target_edge, self.anchor_edge));
        }
        None
    }

    /// Returns `(local_edge, local_start_pt, local_end_pt, peer_host_id, peer_display_key, peer_edge)`
    /// from the perspective of `(host_id, display_key)`.
    pub fn perspective_for(
        &self,
        host_id: &HostId,
        display_key: &str,
    ) -> Option<(DisplayEdge, f64, f64, &HostId, &str, DisplayEdge)> {
        if &self.anchor_host_id == host_id && self.anchor_display_key == display_key {
            Some((
                self.anchor_edge,
                self.anchor_start_pt,
                self.anchor_end_pt,
                &self.target_host_id,
                &self.target_display_key,
                self.target_edge,
            ))
        } else if &self.target_host_id == host_id && self.target_display_key == display_key {
            Some((
                self.target_edge,
                self.target_start_pt,
                self.target_end_pt,
                &self.anchor_host_id,
                &self.anchor_display_key,
                self.anchor_edge,
            ))
        } else {
            None
        }
    }
}

/// Deduplicates display nodes belonging to the same `SharedMonitorGroup` down to a single
/// active video-path owner before seam solving, preventing duplicate edge occupancy and phantom
/// `CrossHost` seams between two ports of the same physical monitor.
///
/// Owner selection precedence within each `SharedMonitorGroup`:
/// 1. Explicit owner in `active_owners` (keyed by `group.group_id` or `group.smart_monitor_id`),
///    when that host owns an active member in the group.
/// 2. Active member holding a valid `PortHostSync` `leased_port`.
/// 3. Active member holding a non-zero `anchored_vcp60`.
/// 4. Deterministic tie-break: lexicographically smallest `(host_id, display_key)`.
///
/// Members with valid physical geometry are preferred when selecting a winner. Non-group nodes
/// are preserved unchanged; groups with no active members contribute no nodes.
pub fn deduplicate_shared_monitors_for_seams(
    nodes: &[UnifiedDisplayNode],
    smart_bindings: &[SmartMonitorPortBinding],
    active_owners: &BTreeMap<String, HostId>,
) -> Vec<UnifiedDisplayNode> {
    let groups = resolve_shared_monitor_groups(nodes, smart_bindings);
    if groups.is_empty() {
        return nodes.to_vec();
    }

    let valid_geom_uids: BTreeSet<(&str, &str)> = nodes
        .iter()
        .filter(|n| n.is_active && n.has_valid_physical_geometry())
        .map(|n| (n.host_id.as_str(), n.display_key.as_str()))
        .collect();

    let mut suppressed_uids: BTreeSet<(&str, &str)> = BTreeSet::new();
    for group in &groups {
        let preferred_host = active_owners.get(&group.group_id).or_else(|| {
            group
                .smart_monitor_id
                .as_ref()
                .and_then(|sid| active_owners.get(sid))
        });

        let winner: Option<&SharedMonitorMember> = group
            .members
            .iter()
            .filter(|m| m.is_active)
            .min_by(|a, b| {
                let a_valid = valid_geom_uids.contains(&(a.host_id.as_str(), a.display_key.as_str()));
                let b_valid = valid_geom_uids.contains(&(b.host_id.as_str(), b.display_key.as_str()));
                let a_pref = preferred_host == Some(&a.host_id);
                let b_pref = preferred_host == Some(&b.host_id);
                let a_leased = a.leased_port.is_some();
                let b_leased = b.leased_port.is_some();
                let a_anchor = a.anchored_vcp60.unwrap_or(0) != 0;
                let b_anchor = b.anchored_vcp60.unwrap_or(0) != 0;
                b_valid
                    .cmp(&a_valid)
                    .then_with(|| b_pref.cmp(&a_pref))
                    .then_with(|| b_leased.cmp(&a_leased))
                    .then_with(|| b_anchor.cmp(&a_anchor))
                    .then_with(|| a.host_id.cmp(&b.host_id))
                    .then_with(|| a.display_key.cmp(&b.display_key))
            });

        let winner_uid = winner.map(|m| (m.host_id.as_str(), m.display_key.as_str()));
        for member in &group.members {
            let uid = (member.host_id.as_str(), member.display_key.as_str());
            if Some(uid) != winner_uid {
                suppressed_uids.insert(uid);
            }
        }
    }

    nodes
        .iter()
        .filter(|n| !suppressed_uids.contains(&(n.host_id.as_str(), n.display_key.as_str())))
        .cloned()
        .collect()
}

/// Resolves all active workspace seams (both `IntraHost` and `CrossHost`) using frozen thresholds.
pub fn resolve_workspace_seams(nodes: &[UnifiedDisplayNode]) -> Vec<WorkspaceSeam> {
    resolve_workspace_seams_with_thresholds(nodes, SEAM_TOUCH_GAP_MAX_MM, SEAM_MIN_OVERLAP_MM)
}

/// Resolves all active workspace seams with custom gap and overlap thresholds.
pub fn resolve_workspace_seams_with_thresholds(
    nodes: &[UnifiedDisplayNode],
    touch_gap_max_mm: f64,
    min_overlap_mm: f64,
) -> Vec<WorkspaceSeam> {
    let safe_gap_max = if touch_gap_max_mm.is_finite() {
        touch_gap_max_mm.max(0.0)
    } else {
        SEAM_TOUCH_GAP_MAX_MM
    };
    let safe_overlap_min = if min_overlap_mm.is_finite() {
        min_overlap_mm.max(0.0)
    } else {
        SEAM_MIN_OVERLAP_MM
    };

    let mut seen: BTreeSet<(&str, &str)> = BTreeSet::new();
    let mut active: Vec<&UnifiedDisplayNode> = Vec::with_capacity(nodes.len());
    for node in nodes {
        if !node.is_active || !node.has_valid_physical_geometry() {
            continue;
        }
        if seen.insert((node.host_id.as_str(), node.display_key.as_str())) {
            active.push(node);
        }
    }

    if active.len() < 2 {
        return Vec::new();
    }

    #[derive(Clone, Copy)]
    struct Candidate {
        axis: SeamAxis,
        edge_a: DisplayEdge,
        edge_b: DisplayEdge,
        gap_mm: f64,
        overlap_start_mm: f64,
        overlap_end_mm: f64,
    }

    let mut seams = Vec::new();
    for i in 0..(active.len() - 1) {
        for j in (i + 1)..active.len() {
            let key_i = (active[i].host_id.as_str(), active[i].display_key.as_str());
            let key_j = (active[j].host_id.as_str(), active[j].display_key.as_str());
            let (a, b) = if key_i <= key_j {
                (active[i], active[j])
            } else {
                (active[j], active[i])
            };

            let v_start = a.y_mm.max(b.y_mm);
            let v_end = a.max_y_mm().min(b.max_y_mm());
            let v_overlap = v_end - v_start;

            let h_start = a.x_mm.max(b.x_mm);
            let h_end = a.max_x_mm().min(b.max_x_mm());
            let h_overlap = h_end - h_start;

            let mut candidates: Vec<Candidate> = Vec::with_capacity(4);
            if v_overlap >= safe_overlap_min {
                let gap_right = (b.x_mm - a.max_x_mm()).abs();
                if gap_right <= safe_gap_max {
                    candidates.push(Candidate {
                        axis: SeamAxis::Vertical,
                        edge_a: DisplayEdge::Right,
                        edge_b: DisplayEdge::Left,
                        gap_mm: gap_right,
                        overlap_start_mm: v_start,
                        overlap_end_mm: v_end,
                    });
                }
                let gap_left = (a.x_mm - b.max_x_mm()).abs();
                if gap_left <= safe_gap_max {
                    candidates.push(Candidate {
                        axis: SeamAxis::Vertical,
                        edge_a: DisplayEdge::Left,
                        edge_b: DisplayEdge::Right,
                        gap_mm: gap_left,
                        overlap_start_mm: v_start,
                        overlap_end_mm: v_end,
                    });
                }
            }
            if h_overlap >= safe_overlap_min {
                let gap_bottom = (b.y_mm - a.max_y_mm()).abs();
                if gap_bottom <= safe_gap_max {
                    candidates.push(Candidate {
                        axis: SeamAxis::Horizontal,
                        edge_a: DisplayEdge::Bottom,
                        edge_b: DisplayEdge::Top,
                        gap_mm: gap_bottom,
                        overlap_start_mm: h_start,
                        overlap_end_mm: h_end,
                    });
                }
                let gap_top = (a.y_mm - b.max_y_mm()).abs();
                if gap_top <= safe_gap_max {
                    candidates.push(Candidate {
                        axis: SeamAxis::Horizontal,
                        edge_a: DisplayEdge::Top,
                        edge_b: DisplayEdge::Bottom,
                        gap_mm: gap_top,
                        overlap_start_mm: h_start,
                        overlap_end_mm: h_end,
                    });
                }
            }

            let Some(best) = candidates.into_iter().min_by(|lhs, rhs| {
                if (lhs.gap_mm - rhs.gap_mm).abs() > GAP_TIE_EPSILON {
                    lhs.gap_mm.total_cmp(&rhs.gap_mm)
                } else {
                    let ov_l = lhs.overlap_end_mm - lhs.overlap_start_mm;
                    let ov_r = rhs.overlap_end_mm - rhs.overlap_start_mm;
                    ov_r.total_cmp(&ov_l)
                }
            }) else {
                continue;
            };

            let (a_origin_mm, a_extent_mm, a_os_origin, a_os_span) = match best.axis {
                SeamAxis::Vertical => (
                    a.y_mm,
                    a.height_mm,
                    a.bounds_os.y,
                    a.effective_logical_height(),
                ),
                SeamAxis::Horizontal => (
                    a.x_mm,
                    a.width_mm,
                    a.bounds_os.x,
                    a.effective_logical_width(),
                ),
            };
            let (b_origin_mm, b_extent_mm, b_os_origin, b_os_span) = match best.axis {
                SeamAxis::Vertical => (
                    b.y_mm,
                    b.height_mm,
                    b.bounds_os.y,
                    b.effective_logical_height(),
                ),
                SeamAxis::Horizontal => (
                    b.x_mm,
                    b.width_mm,
                    b.bounds_os.x,
                    b.effective_logical_width(),
                ),
            };

            let a_start_ratio =
                clamp_f64((best.overlap_start_mm - a_origin_mm) / a_extent_mm, 0.0, 1.0);
            let a_end_ratio =
                clamp_f64((best.overlap_end_mm - a_origin_mm) / a_extent_mm, 0.0, 1.0);
            let b_start_ratio =
                clamp_f64((best.overlap_start_mm - b_origin_mm) / b_extent_mm, 0.0, 1.0);
            let b_end_ratio =
                clamp_f64((best.overlap_end_mm - b_origin_mm) / b_extent_mm, 0.0, 1.0);

            let a_origin_safe = if a_os_origin.is_finite() {
                a_os_origin
            } else {
                0.0
            };
            let b_origin_safe = if b_os_origin.is_finite() {
                b_os_origin
            } else {
                0.0
            };

            let kind = if a.host_id == b.host_id {
                SeamKind::IntraHost
            } else {
                SeamKind::CrossHost
            };
            let seam_id = format!(
                "{}#{}:{}->{}#{}:{}",
                a.host_id,
                a.display_key,
                best.edge_a.as_str(),
                b.host_id,
                b.display_key,
                best.edge_b.as_str(),
            );

            seams.push(WorkspaceSeam {
                seam_id,
                kind,
                axis: best.axis,
                anchor_host_id: a.host_id.clone(),
                anchor_display_key: a.display_key.clone(),
                target_host_id: b.host_id.clone(),
                target_display_key: b.display_key.clone(),
                anchor_edge: best.edge_a,
                target_edge: best.edge_b,
                overlap_start_mm: best.overlap_start_mm,
                overlap_end_mm: best.overlap_end_mm,
                overlap_mm: (best.overlap_end_mm - best.overlap_start_mm).max(0.0),
                gap_mm: best.gap_mm,
                anchor_start_pt: a_origin_safe + a_start_ratio * a_os_span,
                anchor_end_pt: a_origin_safe + a_end_ratio * a_os_span,
                target_start_pt: b_origin_safe + b_start_ratio * b_os_span,
                target_end_pt: b_origin_safe + b_end_ratio * b_os_span,
            });
        }
    }

    seams.sort_by(|lhs, rhs| lhs.seam_id.cmp(&rhs.seam_id));
    seams
}

/// Resolves intra-host adjacent seams, optionally scoped to `local_host_id`.
pub fn resolve_intra_host_seams(
    nodes: &[UnifiedDisplayNode],
    local_host_id: Option<&HostId>,
) -> Vec<WorkspaceSeam> {
    resolve_intra_host_seams_with_thresholds(
        nodes,
        local_host_id,
        SEAM_TOUCH_GAP_MAX_MM,
        SEAM_MIN_OVERLAP_MM,
    )
}

/// Resolves intra-host adjacent seams with custom thresholds.
pub fn resolve_intra_host_seams_with_thresholds(
    nodes: &[UnifiedDisplayNode],
    local_host_id: Option<&HostId>,
    touch_gap_max_mm: f64,
    min_overlap_mm: f64,
) -> Vec<WorkspaceSeam> {
    resolve_workspace_seams_with_thresholds(nodes, touch_gap_max_mm, min_overlap_mm)
        .into_iter()
        .filter(|s| {
            s.kind == SeamKind::IntraHost
                && local_host_id.map_or(true, |h| &s.anchor_host_id == h)
        })
        .collect()
}

/// Resolves cross-host adjacent seams only.
pub fn resolve_cross_host_seams(nodes: &[UnifiedDisplayNode]) -> Vec<WorkspaceSeam> {
    resolve_workspace_seams(nodes)
        .into_iter()
        .filter(|s| s.kind == SeamKind::CrossHost)
        .collect()
}

// ---------------------------------------------------------------------------
// LocalSeamWarpEngine (Intra-Host Heterogeneous PPI Physical-mm Warp)
// ---------------------------------------------------------------------------

/// Configuration for `LocalSeamWarpEngine`.
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct LocalSeamWarpConfig {
    pub cooldown_ms: i64,
    pub hysteresis_distance_px: f64,
    pub entry_inset_px: f64,
    pub ppi_recommendation_threshold: f64,
    pub seam_touch_gap_max_mm: f64,
    pub seam_min_overlap_mm: f64,
    pub min_warp_delta_px: f64,
}

impl Default for LocalSeamWarpConfig {
    fn default() -> Self {
        Self {
            cooldown_ms: LOCAL_WARP_COOLDOWN_MS,
            hysteresis_distance_px: LOCAL_WARP_HYSTERESIS_PX,
            entry_inset_px: LOCAL_WARP_ENTRY_INSET_PX,
            ppi_recommendation_threshold: PPI_RECOMMENDATION_THRESHOLD,
            seam_touch_gap_max_mm: SEAM_TOUCH_GAP_MAX_MM,
            seam_min_overlap_mm: SEAM_MIN_OVERLAP_MM,
            min_warp_delta_px: 0.0,
        }
    }
}

impl LocalSeamWarpConfig {
    /// Sanitizes any negative or non-finite parameters back to safe defaults.
    pub fn sanitized(self) -> Self {
        Self {
            cooldown_ms: self.cooldown_ms.max(0),
            hysteresis_distance_px: if self.hysteresis_distance_px.is_finite() {
                self.hysteresis_distance_px.max(0.0)
            } else {
                LOCAL_WARP_HYSTERESIS_PX
            },
            entry_inset_px: if self.entry_inset_px.is_finite() {
                self.entry_inset_px.max(0.0)
            } else {
                LOCAL_WARP_ENTRY_INSET_PX
            },
            ppi_recommendation_threshold: if self.ppi_recommendation_threshold.is_finite() {
                self.ppi_recommendation_threshold.max(0.0)
            } else {
                PPI_RECOMMENDATION_THRESHOLD
            },
            seam_touch_gap_max_mm: if self.seam_touch_gap_max_mm.is_finite() {
                self.seam_touch_gap_max_mm.max(0.0)
            } else {
                SEAM_TOUCH_GAP_MAX_MM
            },
            seam_min_overlap_mm: if self.seam_min_overlap_mm.is_finite() {
                self.seam_min_overlap_mm.max(0.0)
            } else {
                SEAM_MIN_OVERLAP_MM
            },
            min_warp_delta_px: if self.min_warp_delta_px.is_finite() {
                self.min_warp_delta_px.max(0.0)
            } else {
                0.0
            },
        }
    }
}

/// SoftKVM suppression gate inputs for `LocalSeamWarpEngine`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct SoftKvmSuppressionGate {
    pub crossed_to_peer: bool,
    pub controlled_by_peer: bool,
    pub hitting_cross_device_seam: bool,
}

impl SoftKvmSuppressionGate {
    /// Returns true when local seam warp MUST yield cursor tracking.
    #[inline]
    pub const fn is_suppressed(&self) -> bool {
        self.crossed_to_peer || self.controlled_by_peer || self.hitting_cross_device_seam
    }
}

/// Output of a local intra-host physical-mm seam warp.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct LocalSeamWarpResult {
    pub source_display_key: String,
    pub target_display_key: String,
    pub seam_id: String,
    pub axis: SeamAxis,
    pub source_edge: DisplayEdge,
    pub target_edge: DisplayEdge,
    pub mapped_physical_mm: f64,
    pub warped_point: ScreenPoint,
    pub original_point: ScreenPoint,
    pub delta_along_seam_px: f64,
}

/// Anti-bounce cooldown + directional hysteresis latch for `LocalSeamWarpEngine`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LocalSeamHysteresisLatch {
    pub seam_id: String,
    pub source_display_key: String,
    pub target_display_key: String,
    pub source_exit_edge: DisplayEdge,
    pub target_entry_edge: DisplayEdge,
    pub warp_timestamp_ms: i64,
    pub has_cleared_hysteresis: bool,
}

/// Pure Sans-IO intra-host heterogeneous-PPI physical-mm cursor warp engine.
#[derive(Clone, Debug, PartialEq)]
pub struct LocalSeamWarpEngine {
    pub config: LocalSeamWarpConfig,
    pub enabled: bool,
    local_host_id: Option<HostId>,
    displays: Vec<UnifiedDisplayNode>,
    intra_host_seams: Vec<WorkspaceSeam>,
    last_point: Option<ScreenPoint>,
    last_display_key: Option<String>,
    active_latch: Option<LocalSeamHysteresisLatch>,
}

impl LocalSeamWarpEngine {
    /// Creates a new `LocalSeamWarpEngine` scoped to `local_host_id`.
    pub fn new(
        local_host_id: Option<HostId>,
        displays: Vec<UnifiedDisplayNode>,
        config: LocalSeamWarpConfig,
        enabled: bool,
    ) -> Self {
        let mut engine = Self {
            config: config.sanitized(),
            enabled,
            local_host_id: local_host_id.clone(),
            displays: Vec::new(),
            intra_host_seams: Vec::new(),
            last_point: None,
            last_display_key: None,
            active_latch: None,
        };
        if !displays.is_empty() {
            engine.update_displays(displays, local_host_id);
        }
        engine
    }

    /// Returns the active local displays currently tracked by this engine.
    #[inline]
    pub fn displays(&self) -> &[UnifiedDisplayNode] {
        &self.displays
    }

    /// Returns the resolved intra-host seams.
    #[inline]
    pub fn intra_host_seams(&self) -> &[WorkspaceSeam] {
        &self.intra_host_seams
    }

    /// Returns the current anti-bounce hysteresis latch, if any.
    #[inline]
    pub fn active_latch(&self) -> Option<&LocalSeamHysteresisLatch> {
        self.active_latch.as_ref()
    }

    /// Returns the last tracked cursor point, if any.
    #[inline]
    pub fn last_point(&self) -> Option<ScreenPoint> {
        self.last_point
    }

    /// Returns the last tracked display key, if any.
    #[inline]
    pub fn last_display_key(&self) -> Option<&str> {
        self.last_display_key.as_deref()
    }

    /// Linearly maps a physical millimeter coordinate `u_mm` into target OS coordinate space.
    /// Returns `None` on non-finite or non-positive extents (zero `NaN`/`Inf` guarantee).
    pub fn map_physical_mm_to_target(
        u_mm: f64,
        target_origin: f64,
        target_extent: f64,
        target_start_mm: f64,
        target_extent_mm: f64,
    ) -> Option<f64> {
        if !u_mm.is_finite()
            || !target_origin.is_finite()
            || !target_extent.is_finite()
            || !target_start_mm.is_finite()
            || !target_extent_mm.is_finite()
            || target_extent <= 0.0
            || target_extent_mm <= 0.0
        {
            return None;
        }
        let ratio = clamp_f64((u_mm - target_start_mm) / target_extent_mm, 0.0, 1.0);
        let mapped = target_origin + ratio * target_extent;
        mapped.is_finite().then_some(mapped)
    }

    /// Maps a source-display coordinate along the seam axis through physical mm into target OS space.
    #[allow(clippy::too_many_arguments)]
    pub fn map_source_coord_to_target(
        source_coord: f64,
        source_origin: f64,
        source_extent: f64,
        source_start_mm: f64,
        source_extent_mm: f64,
        target_origin: f64,
        target_extent: f64,
        target_start_mm: f64,
        target_extent_mm: f64,
    ) -> Option<(f64, f64)> {
        if !source_coord.is_finite()
            || !source_origin.is_finite()
            || !source_extent.is_finite()
            || !source_start_mm.is_finite()
            || !source_extent_mm.is_finite()
            || source_extent <= 0.0
            || source_extent_mm <= 0.0
        {
            return None;
        }
        let src_ratio = clamp_f64((source_coord - source_origin) / source_extent, 0.0, 1.0);
        let u_mm = source_start_mm + src_ratio * source_extent_mm;
        if !u_mm.is_finite() {
            return None;
        }
        let target_coord = Self::map_physical_mm_to_target(
            u_mm,
            target_origin,
            target_extent,
            target_start_mm,
            target_extent_mm,
        )?;
        Some((u_mm, target_coord))
    }

    /// Returns true iff any intra-host adjacent seam has `max(diff_x, diff_y) > threshold + 1e-9`.
    pub fn should_recommend_local_warp(
        nodes: &[UnifiedDisplayNode],
        local_host_id: Option<&HostId>,
        threshold: f64,
    ) -> bool {
        Self::should_recommend_local_warp_with_thresholds(
            nodes,
            local_host_id,
            threshold,
            SEAM_TOUCH_GAP_MAX_MM,
            SEAM_MIN_OVERLAP_MM,
        )
    }

    /// Variant of `should_recommend_local_warp` with explicit seam gap/overlap thresholds.
    pub fn should_recommend_local_warp_with_thresholds(
        nodes: &[UnifiedDisplayNode],
        local_host_id: Option<&HostId>,
        threshold: f64,
        touch_gap_max_mm: f64,
        min_overlap_mm: f64,
    ) -> bool {
        let seams = resolve_intra_host_seams_with_thresholds(
            nodes,
            local_host_id,
            touch_gap_max_mm,
            min_overlap_mm,
        );
        if seams.is_empty() {
            return false;
        }

        let mut by_uid: BTreeMap<(&str, &str), &UnifiedDisplayNode> = BTreeMap::new();
        for node in nodes {
            if node.is_active {
                by_uid.insert((node.host_id.as_str(), node.display_key.as_str()), node);
            }
        }

        let safe_threshold = if threshold.is_finite() {
            threshold.max(0.0)
        } else {
            PPI_RECOMMENDATION_THRESHOLD
        };

        for seam in &seams {
            let Some(a) = by_uid.get(&(
                seam.anchor_host_id.as_str(),
                seam.anchor_display_key.as_str(),
            )) else {
                continue;
            };
            let Some(b) = by_uid.get(&(
                seam.target_host_id.as_str(),
                seam.target_display_key.as_str(),
            )) else {
                continue;
            };
            let diff_x = relative_ppi_diff(a.effective_ppi_x(), b.effective_ppi_x());
            let diff_y = relative_ppi_diff(a.effective_ppi_y(), b.effective_ppi_y());
            if diff_x.max(diff_y) > safe_threshold + PPI_THRESHOLD_EPSILON {
                return true;
            }
        }
        false
    }

    /// Updates the local displays and recomputes intra-host seams.
    pub fn update_displays(
        &mut self,
        new_displays: Vec<UnifiedDisplayNode>,
        local_host_id: Option<HostId>,
    ) {
        self.config = self.config.sanitized();
        self.local_host_id = local_host_id;
        let scoped: Vec<UnifiedDisplayNode> = new_displays
            .into_iter()
            .filter(|d| {
                d.is_active
                    && self
                        .local_host_id
                        .as_ref()
                        .map_or(true, |h| &d.host_id == h)
            })
            .collect();
        self.intra_host_seams = resolve_intra_host_seams_with_thresholds(
            &scoped,
            self.local_host_id.as_ref(),
            self.config.seam_touch_gap_max_mm,
            self.config.seam_min_overlap_mm,
        );
        self.displays = scoped;

        let valid_keys: BTreeSet<&str> = self
            .displays
            .iter()
            .map(|d| d.display_key.as_str())
            .collect();
        if let Some(ref last_key) = self.last_display_key {
            if !valid_keys.contains(last_key.as_str()) {
                self.reset_tracking();
                return;
            }
        }
        if let Some(ref latch) = self.active_latch {
            if !valid_keys.contains(latch.source_display_key.as_str())
                || !valid_keys.contains(latch.target_display_key.as_str())
            {
                self.active_latch = None;
            }
        }
    }

    /// Resets cursor tracking and hysteresis latch state.
    pub fn reset_tracking(&mut self) {
        self.last_point = None;
        self.last_display_key = None;
        self.active_latch = None;
    }

    /// Processes a local cursor move and returns a warped target coordinate when crossing an
    /// intra-host seam outside cooldown/hysteresis and SoftKVM suppression.
    pub fn process_cursor_move(
        &mut self,
        current_point: ScreenPoint,
        now_ms: i64,
        gate: SoftKvmSuppressionGate,
    ) -> Option<LocalSeamWarpResult> {
        if gate.crossed_to_peer || gate.controlled_by_peer {
            self.reset_tracking();
            return None;
        }
        if gate.hitting_cross_device_seam {
            // Preserve active_latch so brief cross-device seam flickers cannot bypass cooldown/hysteresis.
            self.last_point = None;
            self.last_display_key = None;
            return None;
        }
        if !self.enabled {
            self.last_point = None;
            self.last_display_key = None;
            return None;
        }
        if !current_point.is_finite() {
            return None;
        }

        let cur_idx = self.display_index_containing(current_point)?;
        let cur_key = self.displays[cur_idx].display_key.clone();

        self.update_hysteresis_latch(cur_idx, current_point);

        let (Some(prev_point), Some(prev_key)) = (self.last_point, self.last_display_key.clone())
        else {
            self.last_point = Some(current_point);
            self.last_display_key = Some(cur_key);
            return None;
        };

        if prev_key == cur_key {
            self.last_point = Some(current_point);
            return None;
        }

        let src_idx = self.displays.iter().position(|d| d.display_key == prev_key);
        let Some(src_idx) = src_idx else {
            self.last_point = Some(current_point);
            self.last_display_key = Some(cur_key);
            return None;
        };

        let Some((seam_idx, source_edge, target_edge)) =
            self.find_intra_host_seam(src_idx, cur_idx)
        else {
            self.last_point = Some(current_point);
            self.last_display_key = Some(cur_key);
            return None;
        };

        let seam_id = self.intra_host_seams[seam_idx].seam_id.clone();
        let seam_axis = self.intra_host_seams[seam_idx].axis;

        if let Some(ref latch) = self.active_latch {
            let elapsed_ms = if now_ms >= latch.warp_timestamp_ms {
                now_ms - latch.warp_timestamp_ms
            } else {
                0
            };
            let in_cooldown = elapsed_ms < self.config.cooldown_ms;
            let is_same_seam = latch.seam_id == seam_id;
            if is_same_seam && (in_cooldown || !latch.has_cleared_hysteresis) {
                self.last_point = Some(current_point);
                self.last_display_key = Some(cur_key);
                return None;
            }
        }

        let (warped_point, mapped_mm) = match self.compute_warped_point(
            prev_point,
            current_point,
            &self.displays[src_idx],
            &self.displays[cur_idx],
            seam_axis,
            source_edge,
            target_edge,
        ) {
            Some(v) => v,
            None => {
                self.last_point = Some(current_point);
                self.last_display_key = Some(cur_key);
                return None;
            }
        };

        let delta_along_seam = match seam_axis {
            SeamAxis::Vertical => warped_point.y - current_point.y,
            SeamAxis::Horizontal => warped_point.x - current_point.x,
        };

        if delta_along_seam.abs() < self.config.min_warp_delta_px {
            self.last_point = Some(current_point);
            self.last_display_key = Some(cur_key);
            return None;
        }

        let entry_depth = self.displays[cur_idx].depth_from_edge(target_edge, warped_point);
        let already_cleared = self.config.hysteresis_distance_px <= 0.0
            || entry_depth >= self.config.hysteresis_distance_px;

        self.active_latch = Some(LocalSeamHysteresisLatch {
            seam_id: seam_id.clone(),
            source_display_key: prev_key.clone(),
            target_display_key: cur_key.clone(),
            source_exit_edge: source_edge,
            target_entry_edge: target_edge,
            warp_timestamp_ms: now_ms,
            has_cleared_hysteresis: already_cleared,
        });
        self.last_point = Some(warped_point);
        self.last_display_key = Some(cur_key.clone());

        Some(LocalSeamWarpResult {
            source_display_key: prev_key,
            target_display_key: cur_key,
            seam_id,
            axis: seam_axis,
            source_edge,
            target_edge,
            mapped_physical_mm: mapped_mm,
            warped_point,
            original_point: current_point,
            delta_along_seam_px: delta_along_seam,
        })
    }

    fn display_index_containing(&self, point: ScreenPoint) -> Option<usize> {
        if let Some(idx) = self
            .displays
            .iter()
            .position(|d| d.bounds_os.contains(point))
        {
            return Some(idx);
        }
        self.displays
            .iter()
            .position(|d| d.bounds_os.contains_inclusive(point))
    }

    fn find_intra_host_seam(
        &self,
        src_idx: usize,
        dst_idx: usize,
    ) -> Option<(usize, DisplayEdge, DisplayEdge)> {
        let src = &self.displays[src_idx];
        let dst = &self.displays[dst_idx];
        for (idx, seam) in self.intra_host_seams.iter().enumerate() {
            if let Some((src_edge, dst_edge)) = seam.edges_between(
                &src.host_id,
                &src.display_key,
                &dst.host_id,
                &dst.display_key,
            ) {
                return Some((idx, src_edge, dst_edge));
            }
        }
        None
    }

    fn update_hysteresis_latch(&mut self, display_idx: usize, point: ScreenPoint) {
        let Some(ref mut latch) = self.active_latch else {
            return;
        };
        let display = &self.displays[display_idx];
        if display.display_key == latch.target_display_key {
            let depth = display.depth_from_edge(latch.target_entry_edge, point);
            if depth >= self.config.hysteresis_distance_px {
                latch.has_cleared_hysteresis = true;
            }
        } else if display.display_key == latch.source_display_key {
            let depth = display.depth_from_edge(latch.source_exit_edge, point);
            if depth >= self.config.hysteresis_distance_px {
                latch.has_cleared_hysteresis = true;
            }
        } else {
            // Entered a 3rd display: clear previous seam hysteresis latch.
            self.active_latch = None;
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn compute_warped_point(
        &self,
        prev_point: ScreenPoint,
        current_point: ScreenPoint,
        source: &UnifiedDisplayNode,
        target: &UnifiedDisplayNode,
        axis: SeamAxis,
        source_edge: DisplayEdge,
        target_edge: DisplayEdge,
    ) -> Option<(ScreenPoint, f64)> {
        let inset = self.config.entry_inset_px;
        match axis {
            SeamAxis::Vertical => {
                let edge_x = if source_edge == DisplayEdge::Right {
                    source.bounds_os.max_x()
                } else {
                    source.bounds_os.x
                };
                let dx = current_point.x - prev_point.x;
                let cross_y = if dx.abs() > 1e-6 {
                    let t = clamp_f64((edge_x - prev_point.x) / dx, 0.0, 1.0);
                    prev_point.y + t * (current_point.y - prev_point.y)
                } else {
                    prev_point.y
                };

                let (mapped_mm, target_y) = Self::map_source_coord_to_target(
                    cross_y,
                    source.bounds_os.y,
                    source.bounds_os.height,
                    source.y_mm,
                    source.height_mm,
                    target.bounds_os.y,
                    target.bounds_os.height,
                    target.y_mm,
                    target.height_mm,
                )?;

                let safe_inset = inset.min(target.bounds_os.width * 0.25);
                let min_target_x = target.bounds_os.x + safe_inset;
                let max_target_x = min_target_x.max(target.bounds_os.max_x() - safe_inset);
                let preferred_x = if target_edge == DisplayEdge::Left {
                    current_point.x.max(min_target_x)
                } else {
                    current_point.x.min(max_target_x)
                };
                let clamped_x = clamp_f64(preferred_x, min_target_x, max_target_x);
                let max_valid_y = if target.bounds_os.height > 1.0 {
                    target.bounds_os.max_y() - 1.0
                } else {
                    target.bounds_os.max_y()
                };
                let clamped_y = clamp_f64(target_y, target.bounds_os.y, max_valid_y);
                if clamped_x.is_finite() && clamped_y.is_finite() {
                    Some((ScreenPoint::new(clamped_x, clamped_y), mapped_mm))
                } else {
                    None
                }
            }
            SeamAxis::Horizontal => {
                let edge_y = if source_edge == DisplayEdge::Bottom {
                    source.bounds_os.max_y()
                } else {
                    source.bounds_os.y
                };
                let dy = current_point.y - prev_point.y;
                let cross_x = if dy.abs() > 1e-6 {
                    let t = clamp_f64((edge_y - prev_point.y) / dy, 0.0, 1.0);
                    prev_point.x + t * (current_point.x - prev_point.x)
                } else {
                    prev_point.x
                };

                let (mapped_mm, target_x) = Self::map_source_coord_to_target(
                    cross_x,
                    source.bounds_os.x,
                    source.bounds_os.width,
                    source.x_mm,
                    source.width_mm,
                    target.bounds_os.x,
                    target.bounds_os.width,
                    target.x_mm,
                    target.width_mm,
                )?;

                let safe_inset = inset.min(target.bounds_os.height * 0.25);
                let min_target_y = target.bounds_os.y + safe_inset;
                let max_target_y = min_target_y.max(target.bounds_os.max_y() - safe_inset);
                let preferred_y = if target_edge == DisplayEdge::Top {
                    current_point.y.max(min_target_y)
                } else {
                    current_point.y.min(max_target_y)
                };
                let max_valid_x = if target.bounds_os.width > 1.0 {
                    target.bounds_os.max_x() - 1.0
                } else {
                    target.bounds_os.max_x()
                };
                let clamped_x = clamp_f64(target_x, target.bounds_os.x, max_valid_x);
                let clamped_y = clamp_f64(preferred_y, min_target_y, max_target_y);
                if clamped_x.is_finite() && clamped_y.is_finite() {
                    Some((ScreenPoint::new(clamped_x, clamped_y), mapped_mm))
                } else {
                    None
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Cross-Host Seam Warp, Corner Deadzone, Re-Cross Dwell & Drag Hysteresis
// ---------------------------------------------------------------------------

/// Computes the effective crossing parallel range `[min, max]` along a seam edge.
/// Applies `CORNER_DEADZONE_INSET_PT (12.0 pt)` at both ends when seam length `>= 60.0 pt`.
pub fn effective_crossing_range_pt(
    start_pt: f64,
    end_pt: f64,
    apply_corner_deadzone: bool,
) -> (f64, f64) {
    let raw_min = start_pt.min(end_pt);
    let raw_max = start_pt.max(end_pt);
    let length = raw_max - raw_min;
    if apply_corner_deadzone && length >= CORNER_DEADZONE_MIN_SEAM_LENGTH_PT {
        (
            raw_min + CORNER_DEADZONE_INSET_PT,
            raw_max - CORNER_DEADZONE_INSET_PT,
        )
    } else {
        (raw_min - 2.0, raw_max + 2.0)
    }
}

/// Outward push component of `delta` toward `edge` (positive = pushing outward across `edge`).
#[inline]
pub fn outward_delta_component(delta: ScreenVector, edge: DisplayEdge) -> f64 {
    match edge {
        DisplayEdge::Left => -delta.dx,
        DisplayEdge::Right => delta.dx,
        DisplayEdge::Top => -delta.dy,
        DisplayEdge::Bottom => delta.dy,
    }
}

/// Proportional physical-mm cross-host seam entry mapper with `6.0 pt` (`EDGE_ENTRY_INSET_PT`) inset.
///
/// Maps `cursor` on `source` to global physical mm, clamps to `[seam.overlap_start_mm, seam.overlap_end_mm]`,
/// then inverse-maps into `target.bounds_os` and applies inward entry inset along the perpendicular axis.
pub fn map_cross_host_seam_entry(
    seam: &WorkspaceSeam,
    source: &UnifiedDisplayNode,
    target: &UnifiedDisplayNode,
    source_edge: DisplayEdge,
    target_edge: DisplayEdge,
    cursor: ScreenPoint,
) -> Option<ScreenPoint> {
    if !cursor.is_finite()
        || !source.has_valid_physical_geometry()
        || !target.has_valid_physical_geometry()
        || !source.bounds_os.is_valid()
        || !target.bounds_os.is_valid()
    {
        return None;
    }

    let o_min = seam.overlap_start_mm.min(seam.overlap_end_mm);
    let o_max = seam.overlap_start_mm.max(seam.overlap_end_mm);

    match seam.axis {
        SeamAxis::Vertical => {
            let u = clamp_f64(
                (cursor.y - source.bounds_os.y) / source.bounds_os.height,
                0.0,
                1.0,
            );
            let y_mm = clamp_f64(source.y_mm + u * source.height_mm, o_min, o_max);
            let target_y_raw = target.bounds_os.y
                + clamp_f64((y_mm - target.y_mm) / target.height_mm, 0.0, 1.0)
                    * target.bounds_os.height;
            let max_y = if target.bounds_os.height > 1.0 {
                target.bounds_os.max_y() - 1.0
            } else {
                target.bounds_os.max_y()
            };
            let target_y = clamp_f64(target_y_raw, target.bounds_os.y, max_y);

            let safe_inset = EDGE_ENTRY_INSET_PT.min(target.bounds_os.width * 0.25);
            let target_x = match target_edge {
                DisplayEdge::Left => target.bounds_os.x + safe_inset,
                DisplayEdge::Right => target.bounds_os.max_x() - safe_inset,
                _ => return None,
            };
            let _ = source_edge;
            Some(ScreenPoint::new(target_x, target_y))
        }
        SeamAxis::Horizontal => {
            let u = clamp_f64(
                (cursor.x - source.bounds_os.x) / source.bounds_os.width,
                0.0,
                1.0,
            );
            let x_mm = clamp_f64(source.x_mm + u * source.width_mm, o_min, o_max);
            let target_x_raw = target.bounds_os.x
                + clamp_f64((x_mm - target.x_mm) / target.width_mm, 0.0, 1.0)
                    * target.bounds_os.width;
            let max_x = if target.bounds_os.width > 1.0 {
                target.bounds_os.max_x() - 1.0
            } else {
                target.bounds_os.max_x()
            };
            let target_x = clamp_f64(target_x_raw, target.bounds_os.x, max_x);

            let safe_inset = EDGE_ENTRY_INSET_PT.min(target.bounds_os.height * 0.25);
            let target_y = match target_edge {
                DisplayEdge::Top => target.bounds_os.y + safe_inset,
                DisplayEdge::Bottom => target.bounds_os.max_y() - safe_inset,
                _ => return None,
            };
            let _ = source_edge;
            Some(ScreenPoint::new(target_x, target_y))
        }
    }
}

/// Checks if a non-drag cursor motion `(prev -> cur, delta)` hits a cross-host seam on `local_node`.
/// Returns the exact crossing point on the boundary if hit.
#[allow(clippy::too_many_arguments)]
pub fn cross_host_hit_point(
    local_node: &UnifiedDisplayNode,
    local_edge: DisplayEdge,
    seam_start_pt: f64,
    seam_end_pt: f64,
    prev: Option<ScreenPoint>,
    cur: ScreenPoint,
    delta: ScreenVector,
    apply_corner_deadzone: bool,
) -> Option<ScreenPoint> {
    if !cur.is_finite() || !delta.is_finite() || !local_node.bounds_os.is_valid() {
        return None;
    }
    let tol = EDGE_HIT_TOLERANCE_PT;
    let (seam_min, seam_max) =
        effective_crossing_range_pt(seam_start_pt, seam_end_pt, apply_corner_deadzone);
    let min_x = local_node.bounds_os.x;
    let max_x = local_node.bounds_os.max_x();
    let min_y = local_node.bounds_os.y;
    let max_y = local_node.bounds_os.max_y();

    match local_edge {
        DisplayEdge::Right => {
            let edge_x = max_x;
            if let Some(p) = prev {
                let dx_seg = cur.x - p.x;
                if p.x >= min_x - 2.0
                    && p.x <= edge_x + 1.5
                    && p.y >= min_y - 2.0
                    && p.y <= max_y + 2.0
                    && cur.x > edge_x
                    && dx_seg > 0.0
                {
                    let t = clamp_f64((edge_x - p.x) / dx_seg, 0.0, 1.0);
                    let cross_y = p.y + t * (cur.y - p.y);
                    if cross_y >= seam_min && cross_y <= seam_max {
                        return Some(ScreenPoint::new(edge_x, cross_y));
                    }
                }
            }
            let at_edge = cur.x >= edge_x - tol && cur.x <= edge_x + tol;
            let prev_ok = prev.map_or(true, |p| p.x <= edge_x + 1.5);
            let in_seam = cur.y >= seam_min && cur.y <= seam_max;
            if at_edge && prev_ok && in_seam && delta.dx > 0.0 {
                return Some(ScreenPoint::new(edge_x, cur.y));
            }
            None
        }
        DisplayEdge::Left => {
            let edge_x = min_x;
            if let Some(p) = prev {
                let dx_seg = cur.x - p.x;
                if p.x <= max_x + 2.0
                    && p.x >= edge_x - 1.5
                    && p.y >= min_y - 2.0
                    && p.y <= max_y + 2.0
                    && cur.x < edge_x
                    && dx_seg < 0.0
                {
                    let t = clamp_f64((edge_x - p.x) / dx_seg, 0.0, 1.0);
                    let cross_y = p.y + t * (cur.y - p.y);
                    if cross_y >= seam_min && cross_y <= seam_max {
                        return Some(ScreenPoint::new(edge_x, cross_y));
                    }
                }
            }
            let at_edge = cur.x <= edge_x + tol && cur.x >= edge_x - tol;
            let prev_ok = prev.map_or(true, |p| p.x >= edge_x - 1.5);
            let in_seam = cur.y >= seam_min && cur.y <= seam_max;
            if at_edge && prev_ok && in_seam && delta.dx < 0.0 {
                return Some(ScreenPoint::new(edge_x, cur.y));
            }
            None
        }
        DisplayEdge::Bottom => {
            let edge_y = max_y;
            if let Some(p) = prev {
                let dy_seg = cur.y - p.y;
                if p.y >= min_y - 2.0
                    && p.y <= edge_y + 1.5
                    && p.x >= min_x - 2.0
                    && p.x <= max_x + 2.0
                    && cur.y > edge_y
                    && dy_seg > 0.0
                {
                    let t = clamp_f64((edge_y - p.y) / dy_seg, 0.0, 1.0);
                    let cross_x = p.x + t * (cur.x - p.x);
                    if cross_x >= seam_min && cross_x <= seam_max {
                        return Some(ScreenPoint::new(cross_x, edge_y));
                    }
                }
            }
            let at_edge = cur.y >= edge_y - tol && cur.y <= edge_y + tol;
            let prev_ok = prev.map_or(true, |p| p.y <= edge_y + 1.5);
            let in_seam = cur.x >= seam_min && cur.x <= seam_max;
            if at_edge && prev_ok && in_seam && delta.dy > 0.0 {
                return Some(ScreenPoint::new(cur.x, edge_y));
            }
            None
        }
        DisplayEdge::Top => {
            let edge_y = min_y;
            if let Some(p) = prev {
                let dy_seg = cur.y - p.y;
                if p.y <= max_y + 2.0
                    && p.y >= edge_y - 1.5
                    && p.x >= min_x - 2.0
                    && p.x <= max_x + 2.0
                    && cur.y < edge_y
                    && dy_seg < 0.0
                {
                    let t = clamp_f64((edge_y - p.y) / dy_seg, 0.0, 1.0);
                    let cross_x = p.x + t * (cur.x - p.x);
                    if cross_x >= seam_min && cross_x <= seam_max {
                        return Some(ScreenPoint::new(cross_x, edge_y));
                    }
                }
            }
            let at_edge = cur.y <= edge_y + tol && cur.y >= edge_y - tol;
            let prev_ok = prev.map_or(true, |p| p.y >= edge_y - 1.5);
            let in_seam = cur.x >= seam_min && cur.x <= seam_max;
            if at_edge && prev_ok && in_seam && delta.dy < 0.0 {
                return Some(ScreenPoint::new(cur.x, edge_y));
            }
            None
        }
    }
}

/// Cross-host entry bounce guard enforcing `RE_CROSS_MIN_DWELL_MS (28 ms)` and shallow-entry clearance.
#[derive(Clone, Debug, PartialEq)]
pub struct CrossHostBounceGuard {
    pub display_key: String,
    pub entered_edge: DisplayEdge,
    pub landed_at_ms: i64,
    pub spatial_cleared: bool,
    pub outward_accum_pt: f64,
}

impl CrossHostBounceGuard {
    pub fn new(display_key: impl Into<String>, entered_edge: DisplayEdge, landed_at_ms: i64) -> Self {
        Self {
            display_key: display_key.into(),
            entered_edge,
            landed_at_ms,
            spatial_cleared: false,
            outward_accum_pt: 0.0,
        }
    }

    /// Updates state on cursor movement and returns `true` if crossing `edge` on `display` must be blocked.
    pub fn update_and_should_block(
        &mut self,
        display: &UnifiedDisplayNode,
        edge: DisplayEdge,
        cursor: ScreenPoint,
        delta: ScreenVector,
        now_ms: i64,
    ) -> bool {
        if display.display_key != self.display_key || edge != self.entered_edge {
            return false;
        }
        let d_perp = display.depth_from_edge(self.entered_edge, cursor);
        if d_perp >= REARM_CLEARANCE_PT {
            self.spatial_cleared = true;
        }
        let elapsed_ms = now_ms.saturating_sub(self.landed_at_ms);
        if elapsed_ms < RE_CROSS_MIN_DWELL_MS {
            return true;
        }
        if !self.spatial_cleared {
            let d_step = outward_delta_component(delta, self.entered_edge);
            if d_step > 0.0 {
                self.outward_accum_pt += d_step;
            } else if d_step < 0.0 {
                self.outward_accum_pt = 0.0;
            }
            if self.outward_accum_pt < SHALLOW_PULLBACK_PUSH_PT {
                return true;
            }
        }
        false
    }
}

/// Push sample within the `DRAG_OUTER_WINDOW_MS (150 ms)` sliding window.
#[derive(Clone, Copy, Debug, PartialEq)]
struct DragPushSample {
    timestamp_ms: i64,
    outward_delta_pt: f64,
}

/// Drag-mode cross-host seam hysteresis tracker.
///
/// - Outer physical edge: cursor within `<= 0.5 pt` (`DRAG_OUTER_TOLERANCE_PT`) and cumulative
///   outward push `>= 14.0 pt` (`DRAG_OUTER_THRESHOLD_PT`) inside `150 ms` (`DRAG_OUTER_WINDOW_MS`).
/// - Inner sandwiched seam: cursor overshoot `>= 6.0 pt` (`DRAG_INNER_THRESHOLD_PT`).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct DragSeamHysteresis {
    active_outer_seam_id: Option<String>,
    push_samples: Vec<DragPushSample>,
    pending_inner_seam_id: Option<String>,
    pending_inner_cross_pt: Option<ScreenPoint>,
}

impl DragSeamHysteresis {
    pub fn reset(&mut self) {
        self.active_outer_seam_id = None;
        self.push_samples.clear();
        self.pending_inner_seam_id = None;
        self.pending_inner_cross_pt = None;
    }

    /// Evaluates whether a drag cursor step crosses a cross-host seam on `local_node`.
    /// Returns `Some((seam_id, crossing_point))` when the drag hysteresis gate triggers.
    #[allow(clippy::too_many_arguments)]
    pub fn evaluate(
        &mut self,
        local_node: &UnifiedDisplayNode,
        seams: &[WorkspaceSeam],
        prev: Option<ScreenPoint>,
        cur: ScreenPoint,
        delta: ScreenVector,
        now_ms: i64,
        apply_corner_deadzone: bool,
    ) -> Option<(String, ScreenPoint)> {
        if !cur.is_finite() || !delta.is_finite() || !local_node.bounds_os.is_valid() {
            return None;
        }

        let mut matched_outer_seam: Option<String> = None;
        let mut kept_pending_inner = false;

        for seam in seams {
            if seam.kind != SeamKind::CrossHost {
                continue;
            }
            let Some((local_edge, start_pt, end_pt, _, _, _)) =
                seam.perspective_for(&local_node.host_id, &local_node.display_key)
            else {
                continue;
            };

            let (seam_min, seam_max) =
                effective_crossing_range_pt(start_pt, end_pt, apply_corner_deadzone);
            let d_perp = local_node.depth_from_edge(local_edge, cur);
            let overshoot = -d_perp;
            let outward_delta = outward_delta_component(delta, local_edge);

            // 1. Inner sandwiched seam: overshoot > 0, requires overshoot >= 6.0 pt
            if overshoot > 0.0 {
                if let Some(seg_hit) = Self::segment_crossing_point(
                    local_node, local_edge, prev, cur, seam_min, seam_max,
                ) {
                    if overshoot >= DRAG_INNER_THRESHOLD_PT {
                        let id = seam.seam_id.clone();
                        self.reset();
                        return Some((id, seg_hit));
                    }
                    self.pending_inner_seam_id = Some(seam.seam_id.clone());
                    self.pending_inner_cross_pt = Some(seg_hit);
                    kept_pending_inner = true;
                    continue;
                }
                if self.pending_inner_seam_id.as_deref() == Some(seam.seam_id.as_str()) {
                    if let Some(saved_cross) = self.pending_inner_cross_pt {
                        if overshoot >= DRAG_INNER_THRESHOLD_PT {
                            let id = seam.seam_id.clone();
                            self.reset();
                            return Some((id, saved_cross));
                        }
                        kept_pending_inner = true;
                        continue;
                    }
                }
            }

            // 2. Outer physical edge: |d_perp| <= 0.5 pt and 150ms accumulated outward push >= 14.0 pt
            let (parallel_coord, prev_ok, edge_hit_point) = match local_edge {
                DisplayEdge::Right => {
                    let edge_x = local_node.bounds_os.max_x();
                    (
                        cur.y,
                        prev.map_or(true, |p| p.x <= edge_x + 1.5),
                        ScreenPoint::new(edge_x, cur.y),
                    )
                }
                DisplayEdge::Left => {
                    let edge_x = local_node.bounds_os.x;
                    (
                        cur.y,
                        prev.map_or(true, |p| p.x >= edge_x - 1.5),
                        ScreenPoint::new(edge_x, cur.y),
                    )
                }
                DisplayEdge::Bottom => {
                    let edge_y = local_node.bounds_os.max_y();
                    (
                        cur.x,
                        prev.map_or(true, |p| p.y <= edge_y + 1.5),
                        ScreenPoint::new(cur.x, edge_y),
                    )
                }
                DisplayEdge::Top => {
                    let edge_y = local_node.bounds_os.y;
                    (
                        cur.x,
                        prev.map_or(true, |p| p.y >= edge_y - 1.5),
                        ScreenPoint::new(cur.x, edge_y),
                    )
                }
            };

            let in_seam = parallel_coord >= seam_min && parallel_coord <= seam_max;
            let tightly_at_edge = d_perp.abs() <= DRAG_OUTER_TOLERANCE_PT;
            if tightly_at_edge && prev_ok && in_seam {
                matched_outer_seam = Some(seam.seam_id.clone());
                if self.active_outer_seam_id.as_deref() != Some(seam.seam_id.as_str()) {
                    self.active_outer_seam_id = Some(seam.seam_id.clone());
                    self.push_samples.clear();
                }
                let cutoff = now_ms - DRAG_OUTER_WINDOW_MS;
                self.push_samples.retain(|s| s.timestamp_ms >= cutoff);
                if outward_delta > 0.0 {
                    self.push_samples.push(DragPushSample {
                        timestamp_ms: now_ms,
                        outward_delta_pt: outward_delta,
                    });
                    let accum: f64 = self.push_samples.iter().map(|s| s.outward_delta_pt).sum();
                    if accum >= DRAG_OUTER_THRESHOLD_PT {
                        let id = seam.seam_id.clone();
                        self.reset();
                        return Some((id, edge_hit_point));
                    }
                } else if outward_delta < 0.0 {
                    self.push_samples.clear();
                }
            }
        }

        if matched_outer_seam.is_none() {
            self.active_outer_seam_id = None;
            self.push_samples.clear();
        }
        if !kept_pending_inner {
            self.pending_inner_seam_id = None;
            self.pending_inner_cross_pt = None;
        }
        None
    }

    fn segment_crossing_point(
        local_node: &UnifiedDisplayNode,
        edge: DisplayEdge,
        prev: Option<ScreenPoint>,
        cur: ScreenPoint,
        seam_min: f64,
        seam_max: f64,
    ) -> Option<ScreenPoint> {
        let p = prev?;
        let min_x = local_node.bounds_os.x;
        let max_x = local_node.bounds_os.max_x();
        let min_y = local_node.bounds_os.y;
        let max_y = local_node.bounds_os.max_y();

        match edge {
            DisplayEdge::Right => {
                let dx = cur.x - p.x;
                if p.x >= min_x - 2.0
                    && p.x <= max_x + 1.5
                    && p.y >= min_y - 2.0
                    && p.y <= max_y + 2.0
                    && cur.x > max_x
                    && dx > 0.0
                {
                    let t = clamp_f64((max_x - p.x) / dx, 0.0, 1.0);
                    let cross_y = p.y + t * (cur.y - p.y);
                    if cross_y >= seam_min && cross_y <= seam_max {
                        return Some(ScreenPoint::new(max_x, cross_y));
                    }
                }
                None
            }
            DisplayEdge::Left => {
                let dx = cur.x - p.x;
                if p.x <= max_x + 2.0
                    && p.x >= min_x - 1.5
                    && p.y >= min_y - 2.0
                    && p.y <= max_y + 2.0
                    && cur.x < min_x
                    && dx < 0.0
                {
                    let t = clamp_f64((min_x - p.x) / dx, 0.0, 1.0);
                    let cross_y = p.y + t * (cur.y - p.y);
                    if cross_y >= seam_min && cross_y <= seam_max {
                        return Some(ScreenPoint::new(min_x, cross_y));
                    }
                }
                None
            }
            DisplayEdge::Bottom => {
                let dy = cur.y - p.y;
                if p.y >= min_y - 2.0
                    && p.y <= max_y + 1.5
                    && p.x >= min_x - 2.0
                    && p.x <= max_x + 2.0
                    && cur.y > max_y
                    && dy > 0.0
                {
                    let t = clamp_f64((max_y - p.y) / dy, 0.0, 1.0);
                    let cross_x = p.x + t * (cur.x - p.x);
                    if cross_x >= seam_min && cross_x <= seam_max {
                        return Some(ScreenPoint::new(cross_x, max_y));
                    }
                }
                None
            }
            DisplayEdge::Top => {
                let dy = cur.y - p.y;
                if p.y <= max_y + 2.0
                    && p.y >= min_y - 1.5
                    && p.x >= min_x - 2.0
                    && p.x <= max_x + 2.0
                    && cur.y < min_y
                    && dy < 0.0
                {
                    let t = clamp_f64((min_y - p.y) / dy, 0.0, 1.0);
                    let cross_x = p.x + t * (cur.x - p.x);
                    if cross_x >= seam_min && cross_x <= seam_max {
                        return Some(ScreenPoint::new(cross_x, min_y));
                    }
                }
                None
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Monochrome Edge Portal Glow Evaluator (RUST_CORE_SPEC §6.1.3)
// ---------------------------------------------------------------------------

/// Evaluated monochrome edge portal glow output for `CursorPortalOverlay`.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct EdgePortalGlowState {
    pub is_visible: bool,
    pub seam_id: Option<String>,
    pub edge: Option<DisplayEdge>,
    pub alpha: f64,
    pub perpendicular_distance_pt: f64,
}

impl EdgePortalGlowState {
    pub fn hidden() -> Self {
        Self {
            is_visible: false,
            seam_id: None,
            edge: None,
            alpha: 0.0,
            perpendicular_distance_pt: 0.0,
        }
    }
}

/// Stateful narrow-band monochrome edge portal glow evaluator with `4.0 pt` hysteresis.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct EdgePortalGlowEvaluator {
    active_seam_id: Option<String>,
}

impl EdgePortalGlowEvaluator {
    pub fn new() -> Self {
        Self {
            active_seam_id: None,
        }
    }

    /// Returns the currently illuminated seam ID, if any.
    #[inline]
    pub fn active_seam_id(&self) -> Option<&str> {
        self.active_seam_id.as_deref()
    }

    /// Resets the hysteresis state.
    pub fn reset(&mut self) {
        self.active_seam_id = None;
    }

    /// Cubic smoothstep `t^2 * (3 - 2t)` mapping perpendicular distance to `[0.0, 1.0]`.
    ///
    /// Full intensity `1.0` at `<= 4.0 pt`; fades smoothly to `0.0` at `fade_dist_pt`
    /// (`28.0 pt` when entering, `32.0 pt` when holding an already-active seam).
    pub fn smoothstep_alpha(dist_pt: f64, fade_dist_pt: f64) -> f64 {
        if !dist_pt.is_finite() || !fade_dist_pt.is_finite() {
            return 0.0;
        }
        let span = fade_dist_pt - EDGE_GLOW_FULL_ALPHA_DISTANCE_PT;
        if span <= 0.0 {
            return if dist_pt <= EDGE_GLOW_FULL_ALPHA_DISTANCE_PT {
                1.0
            } else {
                0.0
            };
        }
        let t = clamp_f64((fade_dist_pt - dist_pt) / span, 0.0, 1.0);
        t * t * (3.0 - 2.0 * t)
    }

    /// Evaluates monochrome edge glow for `cursor` on `local_node` across candidate cross-host seams.
    pub fn evaluate(
        &mut self,
        cursor: ScreenPoint,
        local_node: &UnifiedDisplayNode,
        seams: &[WorkspaceSeam],
        is_glow_allowed: bool,
    ) -> EdgePortalGlowState {
        if !is_glow_allowed
            || seams.is_empty()
            || !cursor.is_finite()
            || !local_node.bounds_os.is_valid()
        {
            self.active_seam_id = None;
            return EdgePortalGlowState::hidden();
        }

        let mut best: Option<(&WorkspaceSeam, DisplayEdge, f64, f64)> = None;

        for seam in seams {
            if seam.kind != SeamKind::CrossHost {
                continue;
            }
            let Some((edge, start_pt, end_pt, _, _, _)) =
                seam.perspective_for(&local_node.host_id, &local_node.display_key)
            else {
                continue;
            };

            let inward_dist = local_node.depth_from_edge(edge, cursor);
            // Only illuminate on the screen's own side (allowing 2pt edge tolerance)
            if !inward_dist.is_finite() || inward_dist < -2.0 {
                continue;
            }
            let perp_dist = inward_dist.max(0.0);
            if !perp_dist.is_finite() {
                continue;
            }

            let parallel_coord = match edge {
                DisplayEdge::Left | DisplayEdge::Right => cursor.y,
                DisplayEdge::Top | DisplayEdge::Bottom => cursor.x,
            };
            let p_min = start_pt.min(end_pt) - EDGE_GLOW_PARALLEL_PADDING_PT;
            let p_max = start_pt.max(end_pt) + EDGE_GLOW_PARALLEL_PADDING_PT;
            if !parallel_coord.is_finite()
                || !p_min.is_finite()
                || !p_max.is_finite()
                || parallel_coord < p_min
                || parallel_coord > p_max
            {
                continue;
            }

            let is_holding = self.active_seam_id.as_deref() == Some(seam.seam_id.as_str());
            let max_allowed = if is_holding {
                EDGE_GLOW_EXIT_DISTANCE_PT
            } else {
                EDGE_GLOW_ENTER_DISTANCE_PT
            };
            if perp_dist > max_allowed {
                continue;
            }

            match best {
                Some((existing_seam, _, existing_dist, _)) => {
                    if perp_dist < existing_dist - 1e-9
                        || ((perp_dist - existing_dist).abs() <= 1e-9
                            && seam.seam_id < existing_seam.seam_id)
                    {
                        best = Some((seam, edge, perp_dist, max_allowed));
                    }
                }
                None => {
                    best = Some((seam, edge, perp_dist, max_allowed));
                }
            }
        }

        let Some((winner, edge, dist, fade_dist)) = best else {
            self.active_seam_id = None;
            return EdgePortalGlowState::hidden();
        };
        if !dist.is_finite() {
            self.active_seam_id = None;
            return EdgePortalGlowState::hidden();
        }

        self.active_seam_id = Some(winner.seam_id.clone());
        let alpha_raw = Self::smoothstep_alpha(dist, fade_dist);
        let alpha = if alpha_raw.is_finite() {
            alpha_raw
        } else {
            0.0
        };
        EdgePortalGlowState {
            is_visible: true,
            seam_id: Some(winner.seam_id.clone()),
            edge: Some(edge),
            alpha,
            perpendicular_distance_pt: dist,
        }
    }
}

// ---------------------------------------------------------------------------
// Optical Ruler Calibration FSM (0x14 CalibrationStateSync & 0x15 16B Frame)
// ---------------------------------------------------------------------------

/// Reason tag for `0x14 CalibrationStateSync`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CalibrationReason {
    UserStart,
    UserCommit,
    UserCancel,
    AbortSafety,
}

/// Errors returned by calibration codec or FSM transitions.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CalibrationError {
    InvalidFrameLength { expected: usize, actual: usize },
    NonFiniteCoordinate,
    NotActive,
    AlreadyActive,
    CalibrationIdMismatch { expected: u32, actual: u32 },
    SeamNotFound,
}

impl fmt::Display for CalibrationError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidFrameLength { expected, actual } => {
                write!(f, "invalid calibration cursor frame length: expected {expected}, got {actual}")
            }
            Self::NonFiniteCoordinate => write!(f, "non-finite calibration coordinate"),
            Self::NotActive => write!(f, "calibration session is not active"),
            Self::AlreadyActive => write!(f, "calibration session is already active"),
            Self::CalibrationIdMismatch { expected, actual } => {
                write!(f, "calibration_id mismatch: expected {expected}, got {actual}")
            }
            Self::SeamNotFound => write!(f, "calibration target seam not found in layout"),
        }
    }
}

impl std::error::Error for CalibrationError {}

/// Wire model for `0x14 CalibrationStateSync` (JSON payload).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct CalibrationStateSync {
    pub version: u8,
    pub calibration_id: u32,
    pub active: bool,
    pub initiator_host_id: HostId,
    pub active_driver_host_id: HostId,
    pub ts_ms: i64,
    pub reason: CalibrationReason,
}

/// Wire model for `0x15 CalibrationCursorSync` (fixed 16-byte big-endian binary frame).
///
/// Layout:
/// - `[0..4]`  `calibration_id: u32` BE
/// - `[4]`     `flags: u8` (`bit0 = 0x01 visible`, `bit1 = 0x02 dragging`)
/// - `[5..8]`  reserved `[0, 0, 0]`
/// - `[8..12]` `cursor_x_mm: f32` BE
/// - `[12..16]` `cursor_y_mm: f32` BE
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct CalibrationCursorFrame {
    pub calibration_id: u32,
    pub visible: bool,
    pub dragging: bool,
    pub cursor_x_mm: f32,
    pub cursor_y_mm: f32,
}

impl CalibrationCursorFrame {
    pub const FLAG_VISIBLE: u8 = 0x01;
    pub const FLAG_DRAGGING: u8 = 0x02;

    #[inline]
    pub const fn flags(&self) -> u8 {
        (if self.visible { Self::FLAG_VISIBLE } else { 0 })
            | (if self.dragging { Self::FLAG_DRAGGING } else { 0 })
    }

    /// Encodes into the frozen 16-byte big-endian wire representation.
    pub fn encode(&self) -> Result<[u8; CALIBRATION_CURSOR_FRAME_LEN], CalibrationError> {
        if !self.cursor_x_mm.is_finite() || !self.cursor_y_mm.is_finite() {
            return Err(CalibrationError::NonFiniteCoordinate);
        }
        let mut out = [0u8; CALIBRATION_CURSOR_FRAME_LEN];
        out[0..4].copy_from_slice(&self.calibration_id.to_be_bytes());
        out[4] = self.flags();
        out[5..8].copy_from_slice(&[0, 0, 0]);
        out[8..12].copy_from_slice(&self.cursor_x_mm.to_bits().to_be_bytes());
        out[12..16].copy_from_slice(&self.cursor_y_mm.to_bits().to_be_bytes());
        Ok(out)
    }

    /// Decodes from a 16-byte big-endian wire slice.
    pub fn decode(bytes: &[u8]) -> Result<Self, CalibrationError> {
        if bytes.len() != CALIBRATION_CURSOR_FRAME_LEN {
            return Err(CalibrationError::InvalidFrameLength {
                expected: CALIBRATION_CURSOR_FRAME_LEN,
                actual: bytes.len(),
            });
        }
        let calibration_id = u32::from_be_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]);
        let flags = bytes[4];
        let x_bits = u32::from_be_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]);
        let y_bits = u32::from_be_bytes([bytes[12], bytes[13], bytes[14], bytes[15]]);
        let cursor_x_mm = f32::from_bits(x_bits);
        let cursor_y_mm = f32::from_bits(y_bits);
        if !cursor_x_mm.is_finite() || !cursor_y_mm.is_finite() {
            return Err(CalibrationError::NonFiniteCoordinate);
        }
        Ok(Self {
            calibration_id,
            visible: (flags & Self::FLAG_VISIBLE) != 0,
            dragging: (flags & Self::FLAG_DRAGGING) != 0,
            cursor_x_mm,
            cursor_y_mm,
        })
    }
}

/// Active optical ruler calibration session state.
#[derive(Clone, Debug, PartialEq)]
struct ActiveCalibrationSession {
    calibration_id: u32,
    initiator_host_id: HostId,
    active_driver_host_id: HostId,
    seam: WorkspaceSeam,
    original_layout: UnifiedWorkspaceLayout,
    working_layout: UnifiedWorkspaceLayout,
    last_cursor: Option<CalibrationCursorFrame>,
    cumulative_delta_mm: f64,
}

/// Optical ruler real-screen calibration state machine (`0x14` / `0x15`).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct CalibrationStateMachine {
    session: Option<ActiveCalibrationSession>,
}

impl CalibrationStateMachine {
    pub fn new() -> Self {
        Self { session: None }
    }

    /// Returns true if an optical calibration session is currently active.
    #[inline]
    pub fn is_active(&self) -> bool {
        self.session.is_some()
    }

    /// Returns the active calibration ID, if any.
    #[inline]
    pub fn active_calibration_id(&self) -> Option<u32> {
        self.session.as_ref().map(|s| s.calibration_id)
    }

    /// Returns the live preview working layout while calibration is active.
    #[inline]
    pub fn working_layout(&self) -> Option<&UnifiedWorkspaceLayout> {
        self.session.as_ref().map(|s| &s.working_layout)
    }

    /// Returns the most recent `0x15` cursor frame received or sent in this session.
    #[inline]
    pub fn last_cursor(&self) -> Option<CalibrationCursorFrame> {
        self.session.as_ref().and_then(|s| s.last_cursor)
    }

    /// Starts an optical calibration session targeting `seam_id`.
    pub fn start(
        &mut self,
        calibration_id: u32,
        initiator_host_id: HostId,
        active_driver_host_id: HostId,
        seam_id: &str,
        layout: &UnifiedWorkspaceLayout,
        now_ms: i64,
    ) -> Result<CalibrationStateSync, CalibrationError> {
        if self.session.is_some() {
            return Err(CalibrationError::AlreadyActive);
        }
        let seams = resolve_workspace_seams(&layout.nodes);
        let seam = seams
            .into_iter()
            .find(|s| s.seam_id == seam_id)
            .ok_or(CalibrationError::SeamNotFound)?;

        self.session = Some(ActiveCalibrationSession {
            calibration_id,
            initiator_host_id: initiator_host_id.clone(),
            active_driver_host_id: active_driver_host_id.clone(),
            seam,
            original_layout: layout.clone(),
            working_layout: layout.clone(),
            last_cursor: None,
            cumulative_delta_mm: 0.0,
        });

        Ok(CalibrationStateSync {
            version: 3,
            calibration_id,
            active: true,
            initiator_host_id,
            active_driver_host_id,
            ts_ms: now_ms,
            reason: CalibrationReason::UserStart,
        })
    }

    /// Records a `0x15` cursor sync frame for the active calibration session.
    pub fn update_cursor(
        &mut self,
        frame: CalibrationCursorFrame,
    ) -> Result<(), CalibrationError> {
        let session = self.session.as_mut().ok_or(CalibrationError::NotActive)?;
        if frame.calibration_id != session.calibration_id {
            return Err(CalibrationError::CalibrationIdMismatch {
                expected: session.calibration_id,
                actual: frame.calibration_id,
            });
        }
        if !frame.cursor_x_mm.is_finite() || !frame.cursor_y_mm.is_finite() {
            return Err(CalibrationError::NonFiniteCoordinate);
        }
        session.last_cursor = Some(frame);
        Ok(())
    }

    /// Applies a tangent millimeter offset delta along the calibrated seam (`y_mm` for vertical seams,
    /// `x_mm` for horizontal seams), quantized to `0.5 mm` precision and clamped to keep at least
    /// `SEAM_MIN_OVERLAP_MM (20.0 mm)` overlap.
    ///
    /// For cross-host seams, all nodes belonging to the moving host translate rigidly together.
    /// Returns the actual applied delta in millimeters.
    pub fn apply_offset_delta_mm(&mut self, raw_delta_mm: f64) -> Result<f64, CalibrationError> {
        if !raw_delta_mm.is_finite() {
            return Err(CalibrationError::NonFiniteCoordinate);
        }
        let session = self.session.as_mut().ok_or(CalibrationError::NotActive)?;
        let quantized_delta = snap_half_mm(raw_delta_mm);
        if quantized_delta.abs() < 1e-9 {
            return Ok(0.0);
        }

        let anchor_idx = session
            .working_layout
            .nodes
            .iter()
            .position(|n| {
                n.host_id == session.seam.anchor_host_id
                    && n.display_key == session.seam.anchor_display_key
            })
            .ok_or(CalibrationError::SeamNotFound)?;
        let target_idx = session
            .working_layout
            .nodes
            .iter()
            .position(|n| {
                n.host_id == session.seam.target_host_id
                    && n.display_key == session.seam.target_display_key
            })
            .ok_or(CalibrationError::SeamNotFound)?;

        // Keep initiator host anchored; move the opposing side.
        let (fixed_idx, moving_idx) = if session.seam.anchor_host_id != session.seam.target_host_id
            && session.seam.target_host_id == session.initiator_host_id
        {
            (target_idx, anchor_idx)
        } else {
            (anchor_idx, target_idx)
        };

        let fixed = session.working_layout.nodes[fixed_idx].clone();
        let old_moving = session.working_layout.nodes[moving_idx].clone();

        let (applied_dx, applied_dy) = match session.seam.axis {
            SeamAxis::Vertical => {
                let min_y = fixed.y_mm - old_moving.height_mm + SEAM_MIN_OVERLAP_MM;
                let max_y = fixed.max_y_mm() - SEAM_MIN_OVERLAP_MM;
                let mut next_y = snap_half_mm(old_moving.y_mm + quantized_delta);
                if min_y <= max_y {
                    next_y = clamp_f64(next_y, min_y, max_y);
                    next_y = snap_half_mm(next_y);
                    // Ensure rounding didn't escape [min_y, max_y]
                    if next_y < min_y {
                        next_y = (min_y / CALIBRATION_STEP_MM).ceil() * CALIBRATION_STEP_MM;
                    } else if next_y > max_y {
                        next_y = (max_y / CALIBRATION_STEP_MM).floor() * CALIBRATION_STEP_MM;
                    }
                }
                (0.0, next_y - old_moving.y_mm)
            }
            SeamAxis::Horizontal => {
                let min_x = fixed.x_mm - old_moving.width_mm + SEAM_MIN_OVERLAP_MM;
                let max_x = fixed.max_x_mm() - SEAM_MIN_OVERLAP_MM;
                let mut next_x = snap_half_mm(old_moving.x_mm + quantized_delta);
                if min_x <= max_x {
                    next_x = clamp_f64(next_x, min_x, max_x);
                    next_x = snap_half_mm(next_x);
                    if next_x < min_x {
                        next_x = (min_x / CALIBRATION_STEP_MM).ceil() * CALIBRATION_STEP_MM;
                    } else if next_x > max_x {
                        next_x = (max_x / CALIBRATION_STEP_MM).floor() * CALIBRATION_STEP_MM;
                    }
                }
                (next_x - old_moving.x_mm, 0.0)
            }
        };

        let moving_host = old_moving.host_id.clone();
        if session.seam.kind == SeamKind::CrossHost {
            for node in &mut session.working_layout.nodes {
                if node.host_id == moving_host {
                    node.x_mm = snap_half_mm(node.x_mm + applied_dx);
                    node.y_mm = snap_half_mm(node.y_mm + applied_dy);
                }
            }
        } else {
            let moving_node = &mut session.working_layout.nodes[moving_idx];
            moving_node.x_mm = snap_half_mm(moving_node.x_mm + applied_dx);
            moving_node.y_mm = snap_half_mm(moving_node.y_mm + applied_dy);
        }

        let applied = match session.seam.axis {
            SeamAxis::Vertical => applied_dy,
            SeamAxis::Horizontal => applied_dx,
        };
        session.cumulative_delta_mm += applied;
        Ok(applied)
    }

    /// Confirms calibration: bumps `layout_revision`, sets `updated_at_ms`, and exits calibration mode.
    pub fn confirm(
        &mut self,
        now_ms: i64,
    ) -> Result<(UnifiedWorkspaceLayout, CalibrationStateSync), CalibrationError> {
        let mut session = self.session.take().ok_or(CalibrationError::NotActive)?;
        session.working_layout.layout_revision =
            session.working_layout.layout_revision.saturating_add(1);
        session.working_layout.origin_host_id = session.initiator_host_id.clone();
        session.working_layout.updated_at_ms = now_ms;

        let sync = CalibrationStateSync {
            version: 3,
            calibration_id: session.calibration_id,
            active: false,
            initiator_host_id: session.initiator_host_id,
            active_driver_host_id: session.active_driver_host_id,
            ts_ms: now_ms,
            reason: CalibrationReason::UserCommit,
        };
        Ok((session.working_layout, sync))
    }

    /// Cancels or aborts calibration, restoring the pre-calibration layout snapshot.
    pub fn cancel(
        &mut self,
        reason: CalibrationReason,
        now_ms: i64,
    ) -> Option<(UnifiedWorkspaceLayout, CalibrationStateSync)> {
        let session = self.session.take()?;
        let sync = CalibrationStateSync {
            version: 3,
            calibration_id: session.calibration_id,
            active: false,
            initiator_host_id: session.initiator_host_id,
            active_driver_host_id: session.active_driver_host_id,
            ts_ms: now_ms,
            reason,
        };
        Some((session.original_layout, sync))
    }
}

#[cfg(test)]
mod seam_internal_tests {
    use super::*;

    #[test]
    fn snap_half_mm_clamps_extreme_and_non_finite_values() {
        assert_eq!(snap_half_mm(f64::NAN), 0.0);
        assert_eq!(snap_half_mm(f64::INFINITY), 0.0);
        assert_eq!(snap_half_mm(f64::NEG_INFINITY), 0.0);
        assert_eq!(snap_half_mm(f64::MAX), SNAP_HALF_MM_MAX_ABS);
        assert!(snap_half_mm(f64::MAX).is_finite());
        assert_eq!(snap_half_mm(-f64::MAX), -SNAP_HALF_MM_MAX_ABS);
        assert!(snap_half_mm(-f64::MAX).is_finite());
        assert_eq!(snap_half_mm(1.24), 1.0);
        assert_eq!(snap_half_mm(1.26), 1.5);
        assert_eq!(snap_half_mm(-0.31), -0.5);
    }
}
