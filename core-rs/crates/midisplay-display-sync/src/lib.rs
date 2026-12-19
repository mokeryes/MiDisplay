#![forbid(unsafe_code)]

//! M3 Multi-node physical millimeter topology & seam warp + M4 DDC relay & PortHostSync
//! (Phase 0 skeleton).

use midisplay_clock::ClockSnapshot;
use midisplay_proto::{HostId, MonitorLeaseHostId};
use serde::{Deserialize, Serialize};

/// 2D rectangle in OS pointer coordinates or physical millimeters.
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct RectF64 {
    pub x: f64,
    pub y: f64,
    pub width: f64,
    pub height: f64,
}

/// Physical millimeter display descriptor within `UnifiedWorkspaceLayout v3`.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UnifiedDisplayNode {
    pub host_id: HostId,
    pub display_key: String,
    pub edid_pnp_id: [u8; 3],
    pub edid_serial: u32,
    pub width_mm: f64,
    pub height_mm: f64,
    pub x_mm: f64,
    pub y_mm: f64,
    pub bounds_os: RectF64,
    pub pixel_size: (u32, u32),
    pub rotation_deg: u16,
    pub anchored_vcp60: Option<u16>,
    pub is_active: bool,
}

/// LWW multi-node physical millimeter display workspace layout.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UnifiedWorkspaceLayout {
    pub layout_revision: u64,
    pub origin_host_id: HostId,
    pub updated_at_ms: i64,
    pub nodes: Vec<UnifiedDisplayNode>,
}

/// Solved seam edge connecting two active displays in physical millimeters.
#[derive(Clone, Debug, PartialEq)]
pub struct SeamGeometry {
    pub from_display_key: String,
    pub to_display_key: String,
    pub overlap_mm: f64,
}

/// Shell-implemented local DDC/CI VCP command executor.
pub trait DdcExecutor: Send {
    fn set_vcp(&mut self, display_key: &str, vcp_code: u8, value: u16) -> Result<(), String>;
}

/// Shell-implemented smart monitor BLE/ADB port-host lease backend.
pub trait PortLeaseBackend: Send {
    fn claim_port(&mut self, port_code: u16, lease_id: &MonitorLeaseHostId) -> Result<(), String>;
}

/// Returns whether two display nodes represent the same shared physical monitor by EDID.
#[inline]
pub fn is_shared_physical_monitor(a: &UnifiedDisplayNode, b: &UnifiedDisplayNode) -> bool {
    a.edid_serial != 0 && a.edid_serial == b.edid_serial && a.edid_pnp_id == b.edid_pnp_id
}

/// Projects a local display state update timestamp to unified time.
#[inline]
pub fn layout_event_unified_us(clock: &ClockSnapshot, local_us: i64) -> i64 {
    clock.local_to_unified_us(local_us).0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shared_physical_monitor_matching_requires_nonzero_serial() {
        let host_a = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let host_b = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();
        let mut node_a = UnifiedDisplayNode {
            host_id: host_a,
            display_key: "XMI-1".into(),
            edid_pnp_id: *b"XMI",
            edid_serial: 12345,
            width_mm: 597.0,
            height_mm: 336.0,
            x_mm: 0.0,
            y_mm: 0.0,
            bounds_os: RectF64::default(),
            pixel_size: (3840, 2160),
            rotation_deg: 0,
            anchored_vcp60: Some(0x1B),
            is_active: true,
        };
        let mut node_b = node_a.clone();
        node_b.host_id = host_b;
        assert!(is_shared_physical_monitor(&node_a, &node_b));

        node_a.edid_serial = 0;
        node_b.edid_serial = 0;
        assert!(!is_shared_physical_monitor(&node_a, &node_b));
    }
}
