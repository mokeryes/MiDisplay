//! M3 Multi-Node Physical Millimeter Topology (`UnifiedWorkspaceLayout v3`).
//!
//! Pure Sans-IO physical millimeter coordinate model, Lamport LWW layout merge,
//! v2 two-node projection, shared physical monitor resolution, and safe PPI math.

use midisplay_clock::ClockSnapshot;
use midisplay_proto::HostId;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

/// Millimeters per inch (exact SI definition).
pub const MILLIMETERS_PER_INCH: f64 = 25.4;

/// Smart monitor physical port codes participating in `PortHostSync` shared-monitor matching.
pub const SHARED_SMART_MONITOR_PORTS: [u16; 4] = [23, 24, 29, 30];

/// 2D rectangle in OS pointer coordinates or physical millimeters.
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct RectF64 {
    pub x: f64,
    pub y: f64,
    pub width: f64,
    pub height: f64,
}

impl RectF64 {
    /// Creates a new rectangle.
    #[inline]
    pub const fn new(x: f64, y: f64, width: f64, height: f64) -> Self {
        Self {
            x,
            y,
            width,
            height,
        }
    }

    /// Right edge (`x + width`).
    #[inline]
    pub fn max_x(&self) -> f64 {
        self.x + self.width
    }

    /// Bottom edge (`y + height`).
    #[inline]
    pub fn max_y(&self) -> f64 {
        self.y + self.height
    }

    /// Returns true if all coordinates are finite and extents are strictly positive.
    #[inline]
    pub fn is_valid(&self) -> bool {
        self.x.is_finite()
            && self.y.is_finite()
            && self.width.is_finite()
            && self.height.is_finite()
            && self.width > 0.0
            && self.height > 0.0
    }

    /// Half-open containment `[x, x + width) x [y, y + height)` (matches CoreGraphics / Win32).
    #[inline]
    pub fn contains(&self, point: ScreenPoint) -> bool {
        if !self.is_valid() || !point.is_finite() {
            return false;
        }
        point.x >= self.x
            && point.x < self.max_x()
            && point.y >= self.y
            && point.y < self.max_y()
    }

    /// Closed-interval containment `[x, x + width] x [y, y + height]` for outer-edge fallback.
    #[inline]
    pub fn contains_inclusive(&self, point: ScreenPoint) -> bool {
        if !self.is_valid() || !point.is_finite() {
            return false;
        }
        point.x >= self.x
            && point.x <= self.max_x()
            && point.y >= self.y
            && point.y <= self.max_y()
    }
}

/// 2D point in OS logical/pointer coordinates or physical millimeters.
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct ScreenPoint {
    pub x: f64,
    pub y: f64,
}

impl ScreenPoint {
    #[inline]
    pub const fn new(x: f64, y: f64) -> Self {
        Self { x, y }
    }

    #[inline]
    pub fn is_finite(&self) -> bool {
        self.x.is_finite() && self.y.is_finite()
    }
}

/// 2D displacement vector in OS logical/pointer coordinates.
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct ScreenVector {
    pub dx: f64,
    pub dy: f64,
}

impl ScreenVector {
    #[inline]
    pub const fn new(dx: f64, dy: f64) -> Self {
        Self { dx, dy }
    }

    #[inline]
    pub fn is_finite(&self) -> bool {
        self.dx.is_finite() && self.dy.is_finite()
    }
}

/// Cardinal edge of a display rectangle.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DisplayEdge {
    Left,
    Right,
    Top,
    Bottom,
}

impl DisplayEdge {
    /// Returns the opposing edge on an adjacent display.
    #[inline]
    pub const fn opposite(self) -> Self {
        match self {
            Self::Left => Self::Right,
            Self::Right => Self::Left,
            Self::Top => Self::Bottom,
            Self::Bottom => Self::Top,
        }
    }

    /// Canonical lowercase wire string used in `seam_id`.
    #[inline]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Left => "left",
            Self::Right => "right",
            Self::Top => "top",
            Self::Bottom => "bottom",
        }
    }

    /// True for `Left` / `Right` edges (vertical seam boundary).
    #[inline]
    pub const fn is_vertical_edge(self) -> bool {
        matches!(self, Self::Left | Self::Right)
    }

    /// True for `Top` / `Bottom` edges (horizontal seam boundary).
    #[inline]
    pub const fn is_horizontal_edge(self) -> bool {
        matches!(self, Self::Top | Self::Bottom)
    }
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

impl UnifiedDisplayNode {
    /// Right physical edge in millimeters.
    #[inline]
    pub fn max_x_mm(&self) -> f64 {
        self.x_mm + self.width_mm
    }

    /// Bottom physical edge in millimeters.
    #[inline]
    pub fn max_y_mm(&self) -> f64 {
        self.y_mm + self.height_mm
    }

    /// Center X in physical millimeters.
    #[inline]
    pub fn mid_x_mm(&self) -> f64 {
        self.x_mm + self.width_mm * 0.5
    }

    /// Center Y in physical millimeters.
    #[inline]
    pub fn mid_y_mm(&self) -> f64 {
        self.y_mm + self.height_mm * 0.5
    }

    /// Canonical node identifier `"{host_id}#{display_key}"`.
    #[inline]
    pub fn uid(&self) -> String {
        format!("{}#{}", self.host_id, self.display_key)
    }

    /// Uppercased ASCII 3-byte EDID PNP vendor ID.
    #[inline]
    pub fn edid_pnp_upper(&self) -> [u8; 3] {
        [
            self.edid_pnp_id[0].to_ascii_uppercase(),
            self.edid_pnp_id[1].to_ascii_uppercase(),
            self.edid_pnp_id[2].to_ascii_uppercase(),
        ]
    }

    /// Returns true if physical millimeter geometry is finite and positive.
    #[inline]
    pub fn has_valid_physical_geometry(&self) -> bool {
        !self.display_key.is_empty()
            && self.x_mm.is_finite()
            && self.y_mm.is_finite()
            && self.width_mm.is_finite()
            && self.height_mm.is_finite()
            && self.width_mm > 0.0
            && self.height_mm > 0.0
    }

    /// Returns the effective OS pointer span along X (`bounds_os.width`, falling back to `pixel_size.0`).
    #[inline]
    pub fn effective_logical_width(&self) -> f64 {
        if self.bounds_os.width.is_finite() && self.bounds_os.width > 0.0 {
            self.bounds_os.width
        } else {
            f64::from(self.pixel_size.0)
        }
    }

    /// Returns the effective OS pointer span along Y (`bounds_os.height`, falling back to `pixel_size.1`).
    #[inline]
    pub fn effective_logical_height(&self) -> f64 {
        if self.bounds_os.height.is_finite() && self.bounds_os.height > 0.0 {
            self.bounds_os.height
        } else {
            f64::from(self.pixel_size.1)
        }
    }

    /// Effective horizontal PPI in OS pointer coordinates.
    #[inline]
    pub fn effective_ppi_x(&self) -> f64 {
        effective_ppi(self.effective_logical_width(), self.width_mm)
    }

    /// Effective vertical PPI in OS pointer coordinates.
    #[inline]
    pub fn effective_ppi_y(&self) -> f64 {
        effective_ppi(self.effective_logical_height(), self.height_mm)
    }

    /// Physical pixel horizontal PPI (falls back to OS width when `pixel_size.0 == 0`).
    #[inline]
    pub fn physical_ppi_x(&self) -> f64 {
        let px = if self.pixel_size.0 > 0 {
            f64::from(self.pixel_size.0)
        } else {
            self.bounds_os.width
        };
        effective_ppi(px, self.width_mm)
    }

    /// Physical pixel vertical PPI (falls back to OS height when `pixel_size.1 == 0`).
    #[inline]
    pub fn physical_ppi_y(&self) -> f64 {
        let px = if self.pixel_size.1 > 0 {
            f64::from(self.pixel_size.1)
        } else {
            self.bounds_os.height
        };
        effective_ppi(px, self.height_mm)
    }

    /// Inward perpendicular distance from `edge` into `bounds_os` (`>= 0` when inside).
    #[inline]
    pub fn depth_from_edge(&self, edge: DisplayEdge, point: ScreenPoint) -> f64 {
        match edge {
            DisplayEdge::Left => point.x - self.bounds_os.x,
            DisplayEdge::Right => self.bounds_os.max_x() - point.x,
            DisplayEdge::Top => point.y - self.bounds_os.y,
            DisplayEdge::Bottom => self.bounds_os.max_y() - point.y,
        }
    }
}

/// LWW multi-node physical millimeter display workspace layout.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct UnifiedWorkspaceLayout {
    pub layout_revision: u64,
    pub origin_host_id: HostId,
    pub updated_at_ms: i64,
    pub nodes: Vec<UnifiedDisplayNode>,
}

impl UnifiedWorkspaceLayout {
    /// Creates an empty layout owned by `origin_host_id`.
    pub fn empty(origin_host_id: HostId) -> Self {
        Self {
            layout_revision: 0,
            origin_host_id,
            updated_at_ms: 0,
            nodes: Vec::new(),
        }
    }

    /// Returns active display nodes.
    pub fn active_nodes(&self) -> Vec<&UnifiedDisplayNode> {
        self.nodes.iter().filter(|n| n.is_active).collect()
    }

    /// Projects an N-node v3 layout down to a 2-node subset for v2 peer compatibility.
    pub fn project_v2_two_node(
        &self,
        local_host_id: &HostId,
        peer_host_id: &HostId,
    ) -> UnifiedWorkspaceLayout {
        let nodes = self
            .nodes
            .iter()
            .filter(|n| &n.host_id == local_host_id || &n.host_id == peer_host_id)
            .cloned()
            .collect();
        UnifiedWorkspaceLayout {
            layout_revision: self.layout_revision,
            origin_host_id: self.origin_host_id.clone(),
            updated_at_ms: self.updated_at_ms,
            nodes,
        }
    }

    /// Toggles `is_active` for a specific `(host_id, display_key)` node.
    /// Returns `true` if a matching node was found and modified.
    pub fn set_node_active(&mut self, host_id: &HostId, display_key: &str, active: bool) -> bool {
        let mut changed = false;
        for node in &mut self.nodes {
            if &node.host_id == host_id
                && node.display_key == display_key
                && node.is_active != active
            {
                node.is_active = active;
                changed = true;
            }
        }
        changed
    }

    /// Resolves shared physical monitor groups across hosts using EDID identity and optional
    /// `PortHostSync` smart monitor port bindings (`{23, 24, 29, 30}`).
    pub fn shared_monitor_groups(
        &self,
        smart_bindings: &[SmartMonitorPortBinding],
    ) -> Vec<SharedMonitorGroup> {
        resolve_shared_monitor_groups(&self.nodes, smart_bindings)
    }
}

/// Deterministic Lamport LWW layout merge across all nodes.
///
/// Ordering key: `(layout_revision, origin_host_id, updated_at_ms)` — higher wins.
/// Commutative, associative, and idempotent across any arrival order.
pub fn merge_layout_lww(
    current: &UnifiedWorkspaceLayout,
    incoming: &UnifiedWorkspaceLayout,
) -> UnifiedWorkspaceLayout {
    let cur_key = (
        current.layout_revision,
        current.origin_host_id.as_str(),
        current.updated_at_ms,
    );
    let inc_key = (
        incoming.layout_revision,
        incoming.origin_host_id.as_str(),
        incoming.updated_at_ms,
    );
    if inc_key > cur_key {
        incoming.clone()
    } else {
        current.clone()
    }
}

/// Associates a display node with a smart monitor physical port lease in `{23, 24, 29, 30}`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SmartMonitorPortBinding {
    pub smart_monitor_id: String,
    pub host_id: HostId,
    pub display_key: String,
    pub port: u16,
}

impl SmartMonitorPortBinding {
    /// Returns true if the port is a valid smart monitor port in `{23, 24, 29, 30}`.
    #[inline]
    pub fn has_valid_port(&self) -> bool {
        !self.smart_monitor_id.is_empty() && SHARED_SMART_MONITOR_PORTS.contains(&self.port)
    }
}

/// Member display node belonging to a `SharedMonitorGroup`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SharedMonitorMember {
    pub host_id: HostId,
    pub display_key: String,
    pub is_active: bool,
    pub anchored_vcp60: Option<u16>,
    pub leased_port: Option<u16>,
}

/// A physical monitor shared by 2 or more host display nodes (matched via EDID or `PortHostSync`).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SharedMonitorGroup {
    pub group_id: String,
    pub edid_pnp_id: Option<[u8; 3]>,
    pub edid_serial: Option<u32>,
    pub smart_monitor_id: Option<String>,
    pub members: Vec<SharedMonitorMember>,
}

impl SharedMonitorGroup {
    /// Returns the currently active member (if any), preferring the lexicographically smallest host ID on ties.
    pub fn active_member(&self) -> Option<&SharedMonitorMember> {
        self.members.iter().find(|m| m.is_active)
    }
}

/// Resolves shared physical monitor groups across display nodes.
///
/// Two display nodes belong to the same `SharedMonitorGroup` when:
/// 1. They share identical `(edid_pnp_id, edid_serial)` with `edid_serial != 0`, OR
/// 2. They share the same `smart_monitor_id` with valid `PortHostSync` port leases in `{23, 24, 29, 30}`.
pub fn resolve_shared_monitor_groups(
    nodes: &[UnifiedDisplayNode],
    smart_bindings: &[SmartMonitorPortBinding],
) -> Vec<SharedMonitorGroup> {
    if nodes.len() < 2 {
        return Vec::new();
    }

    let n = nodes.len();
    let mut parent: Vec<usize> = (0..n).collect();

    fn find(parent: &mut [usize], mut x: usize) -> usize {
        while parent[x] != x {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        x
    }

    fn union(parent: &mut [usize], a: usize, b: usize) {
        let ra = find(parent, a);
        let rb = find(parent, b);
        if ra != rb {
            if ra < rb {
                parent[rb] = ra;
            } else {
                parent[ra] = rb;
            }
        }
    }

    // Index nodes by (host_id, display_key)
    let mut node_index_by_uid: BTreeMap<(&str, &str), usize> = BTreeMap::new();
    for (idx, node) in nodes.iter().enumerate() {
        node_index_by_uid
            .entry((node.host_id.as_str(), node.display_key.as_str()))
            .or_insert(idx);
    }

    // 1. EDID matching: identical (pnp_upper, serial != 0)
    for i in 0..n {
        for j in (i + 1)..n {
            if is_shared_physical_monitor(&nodes[i], &nodes[j]) {
                union(&mut parent, i, j);
            }
        }
    }

    // 2. Smart monitor PortHostSync lease matching in {23, 24, 29, 30}
    let mut bindings_by_monitor: BTreeMap<&str, Vec<(usize, u16)>> = BTreeMap::new();
    let mut leased_port_by_idx: BTreeMap<usize, (String, u16)> = BTreeMap::new();
    for binding in smart_bindings {
        if !binding.has_valid_port() {
            continue;
        }
        if let Some(&idx) =
            node_index_by_uid.get(&(binding.host_id.as_str(), binding.display_key.as_str()))
        {
            bindings_by_monitor
                .entry(binding.smart_monitor_id.as_str())
                .or_default()
                .push((idx, binding.port));
            leased_port_by_idx.insert(idx, (binding.smart_monitor_id.clone(), binding.port));
        }
    }

    for entries in bindings_by_monitor.values() {
        if let Some(&(first_idx, _)) = entries.first() {
            for &(other_idx, _) in entries.iter().skip(1) {
                union(&mut parent, first_idx, other_idx);
            }
        }
    }

    // Collect components of size >= 2
    let mut components: BTreeMap<usize, Vec<usize>> = BTreeMap::new();
    for idx in 0..n {
        let root = find(&mut parent, idx);
        components.entry(root).or_default().push(idx);
    }

    let mut groups = Vec::new();
    for indices in components.into_values() {
        if indices.len() < 2 {
            continue;
        }
        // Require at least 2 distinct (host_id, display_key) entries
        let mut seen_uids: BTreeSet<(&str, &str)> = BTreeSet::new();
        let mut members = Vec::with_capacity(indices.len());
        let mut edid_pnp: Option<[u8; 3]> = None;
        let mut edid_serial: Option<u32> = None;
        let mut smart_id: Option<String> = None;

        for idx in indices {
            let node = &nodes[idx];
            if !seen_uids.insert((node.host_id.as_str(), node.display_key.as_str())) {
                continue;
            }
            if edid_serial.is_none() && node.edid_serial != 0 {
                edid_pnp = Some(node.edid_pnp_upper());
                edid_serial = Some(node.edid_serial);
            }
            let leased_port = leased_port_by_idx.get(&idx).map(|(sid, port)| {
                if smart_id.is_none() {
                    smart_id = Some(sid.clone());
                }
                *port
            });
            members.push(SharedMonitorMember {
                host_id: node.host_id.clone(),
                display_key: node.display_key.clone(),
                is_active: node.is_active,
                anchored_vcp60: node.anchored_vcp60,
                leased_port,
            });
        }

        if members.len() < 2 {
            continue;
        }

        members.sort_by(|a, b| {
            a.host_id
                .cmp(&b.host_id)
                .then_with(|| a.display_key.cmp(&b.display_key))
        });

        let group_id = if let (Some(pnp), Some(serial)) = (edid_pnp, edid_serial) {
            let pnp_str = String::from_utf8_lossy(&pnp);
            format!("edid:{pnp_str}:{serial:08x}")
        } else if let Some(ref sid) = smart_id {
            format!("smart:{sid}")
        } else {
            format!("group:{}#{}", members[0].host_id, members[0].display_key)
        };

        groups.push(SharedMonitorGroup {
            group_id,
            edid_pnp_id: edid_pnp,
            edid_serial,
            smart_monitor_id: smart_id,
            members,
        });
    }

    groups.sort_by(|a, b| a.group_id.cmp(&b.group_id));
    groups
}

/// Returns whether two display nodes represent the same shared physical monitor by EDID.
#[inline]
pub fn is_shared_physical_monitor(a: &UnifiedDisplayNode, b: &UnifiedDisplayNode) -> bool {
    a.edid_serial != 0
        && a.edid_serial == b.edid_serial
        && a.edid_pnp_id.eq_ignore_ascii_case(&b.edid_pnp_id)
}

/// Projects a local display state update timestamp to unified time.
#[inline]
pub fn layout_event_unified_us(clock: &ClockSnapshot, local_us: i64) -> i64 {
    clock.local_to_unified_us(local_us).0
}

/// Computes effective PPI (`px / (mm / 25.4)`) with strict finite & positive guards (never `NaN`/`Inf`).
#[inline]
pub fn effective_ppi(px: f64, mm: f64) -> f64 {
    if !px.is_finite() || !mm.is_finite() || px <= 0.0 || mm <= 0.0 {
        return 0.0;
    }
    let ppi = px / (mm / MILLIMETERS_PER_INCH);
    if ppi.is_finite() {
        ppi
    } else {
        0.0
    }
}

/// Computes relative PPI difference `|a - b| / max(a, b)` with strict finite & positive guards.
#[inline]
pub fn relative_ppi_diff(a: f64, b: f64) -> f64 {
    if !a.is_finite() || !b.is_finite() || a <= 0.0 || b <= 0.0 {
        return 0.0;
    }
    let denom = a.max(b);
    if denom <= 0.0 {
        return 0.0;
    }
    let diff = (a - b).abs() / denom;
    if diff.is_finite() {
        diff
    } else {
        0.0
    }
}
