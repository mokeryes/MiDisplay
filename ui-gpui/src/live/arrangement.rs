use super::*;
use model::Action::Zoom;

const SNAP_MM: i32 = 12;
const COORD_LIMIT: i32 = 1_000_000;

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(super) struct Tile {
    id: u32,
    name: String,
    host: usize,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}

#[derive(Debug, Clone, Copy, Serialize, PartialEq, Eq)]
pub struct CommitMove {
    pub id: u32,
    pub x: i32,
    pub y: i32,
}

#[derive(Debug, Deserialize, PartialEq, Eq)]
pub(super) struct Layout {
    tiles: Vec<Tile>,
    warp: bool,
    recommended: bool,
    pub(super) active: bool,
    initiator: bool,
    available: bool,
    undo: bool,
    #[serde(default)]
    pub(super) topology: Option<super::topology::Topology>,
}

pub(super) type Baseline = Vec<(u32, usize, i32, i32, i32, i32)>;

pub(super) fn layout_baseline(layout: Option<&Layout>) -> Option<Baseline> {
    let l = layout?;
    Some(
        l.tiles
            .iter()
            .map(|t| (t.id, t.host, t.x, t.y, t.w, t.h))
            .collect(),
    )
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct DraftLayout {
    baseline: Baseline,
    positions: Vec<(u32, i32, i32)>,
}

impl DraftLayout {
    fn from_slots(l: &Layout, slots: &[Slot]) -> Option<Self> {
        let baseline = layout_baseline(Some(l))?;
        let positions: Vec<(u32, i32, i32)> = l
            .tiles
            .iter()
            .map(|t| {
                slots
                    .iter()
                    .find(|s| s.id == t.id)
                    .map_or((t.id, t.x, t.y), |s| (s.id, s.x, s.y))
            })
            .collect();
        let draft = Self {
            baseline,
            positions,
        };
        draft.is_dirty(l).then_some(draft)
    }

    fn position(&self, id: u32) -> Option<(i32, i32)> {
        self.positions
            .iter()
            .find(|&&(tid, _, _)| tid == id)
            .map(|&(_, x, y)| (x, y))
    }

    fn is_dirty(&self, l: &Layout) -> bool {
        if layout_baseline(Some(l)).as_deref() != Some(self.baseline.as_slice()) {
            return false;
        }
        l.tiles.iter().any(|t| {
            self.position(t.id)
                .is_some_and(|(x, y)| x != t.x || y != t.y)
        })
    }

    fn commit_moves(&self, l: &Layout) -> Vec<CommitMove> {
        l.tiles
            .iter()
            .map(|t| {
                let (x, y) = self.position(t.id).unwrap_or((t.x, t.y));
                CommitMove { id: t.id, x, y }
            })
            .collect()
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Drag {
    Start(u32, i32, i32),
    Move(i32, i32),
    Drop,
    Cancel,
    DiscardDraft,
    CommitDraft,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SwapAxis {
    X,
    Y,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Slot {
    id: u32,
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}

impl Slot {
    fn max_x(self) -> i32 {
        self.x.saturating_add(self.w)
    }
    fn max_y(self) -> i32 {
        self.y.saturating_add(self.h)
    }
    fn cx2(self) -> i64 {
        (self.x as i64) * 2 + (self.w as i64)
    }
    fn cy2(self) -> i64 {
        (self.y as i64) * 2 + (self.h as i64)
    }
    fn overlap_x(self, other: Slot) -> i64 {
        (self.max_x().min(other.max_x()) as i64) - (self.x.max(other.x) as i64)
    }
    fn overlap_y(self, other: Slot) -> i64 {
        (self.max_y().min(other.max_y()) as i64) - (self.y.max(other.y) as i64)
    }
    fn overlaps(self, other: Slot) -> bool {
        self.overlap_x(other) > 0 && self.overlap_y(other) > 0
    }
    fn overlap_area(self, other: Slot) -> i64 {
        self.overlap_x(other).max(0) * self.overlap_y(other).max(0)
    }
    fn area(self) -> i64 {
        (self.w as i64).max(1) * (self.h as i64).max(1)
    }
}

#[derive(Clone, Debug)]
pub(super) struct Motion {
    key: u32,
    start_x: i32,
    start_y: i32,
    dx: i32,
    dy: i32,
    drag_origin: (i32, i32),
    slots: Vec<Slot>,
    pre_drag: Vec<(u32, i32, i32)>,
    swapped: bool,
    last_swap_axis: Option<SwapAxis>,
    swap_lock: Option<(u32, SwapAxis, i32)>,
    vp_minx: i32,
    vp_miny: i32,
    vp_maxx: i32,
    vp_maxy: i32,
    had_draft_bar: bool,
}

impl Motion {
    fn dragged_rect(&self) -> Option<Slot> {
        let s = self.slots.iter().find(|s| s.id == self.key)?;
        Some(Slot {
            id: self.key,
            x: self.drag_origin.0.saturating_add(self.dx),
            y: self.drag_origin.1.saturating_add(self.dy),
            w: s.w,
            h: s.h,
        })
    }

    fn slot(&self, id: u32) -> Option<Slot> {
        self.slots.iter().copied().find(|s| s.id == id)
    }
}

fn overlaps_any(cand: Slot, others: &[Slot]) -> bool {
    others.iter().any(|&o| cand.overlaps(o))
}

fn triggers_swap(r_a: Slot, r_b: Slot) -> bool {
    let inset_x = (r_b.w as i64) * 14 / 100;
    let inset_y = (r_b.h as i64) * 14 / 100;
    let cx2 = r_a.cx2();
    let cy2 = r_a.cy2();
    let in_core = cx2 >= (r_b.x as i64 + inset_x) * 2
        && cx2 <= (r_b.max_x() as i64 - inset_x) * 2
        && cy2 >= (r_b.y as i64 + inset_y) * 2
        && cy2 <= (r_b.max_y() as i64 - inset_y) * 2;
    if in_core {
        return true;
    }
    let ov = r_a.overlap_area(r_b);
    let min_area = r_a.area().min(r_b.area());
    ov * 100 >= min_area * 48
}

fn first_overlap(slots: &[Slot]) -> Option<(usize, usize)> {
    let mut best: Option<((u32, u32), (usize, usize))> = None;
    for i in 0..slots.len() {
        for j in (i + 1)..slots.len() {
            if slots[i].overlaps(slots[j]) {
                let key = (slots[i].id.min(slots[j].id), slots[i].id.max(slots[j].id));
                if best.is_none_or(|(k, _)| key < k) {
                    best = Some((key, (i, j)));
                }
            }
        }
    }
    best.map(|(_, pair)| pair)
}

fn resolve_overlaps(slots: &mut [Slot], pinned: &HashSet<u32>, primary_axis: SwapAxis) {
    for _ in 0..32 {
        let Some((i, j)) = first_overlap(slots) else {
            return;
        };
        let (mover_idx, fixed_idx) = if pinned.contains(&slots[i].id) && !pinned.contains(&slots[j].id)
        {
            (j, i)
        } else if !pinned.contains(&slots[i].id) && pinned.contains(&slots[j].id) {
            (i, j)
        } else {
            (j, i)
        };
        let m = slots[mover_idx];
        let f = slots[fixed_idx];
        let candidates = [
            (f.x.saturating_sub(m.w), m.y, SwapAxis::X),
            (f.max_x(), m.y, SwapAxis::X),
            (m.x, f.y.saturating_sub(m.h), SwapAxis::Y),
            (m.x, f.max_y(), SwapAxis::Y),
        ];
        let mut best: Option<((i64, bool, bool), (i32, i32))> = None;
        for (cx, cy, axis) in candidates {
            let moved = Slot { x: cx, y: cy, ..m };
            let dist = ((cx as i64) - (m.x as i64)).abs() + ((cy as i64) - (m.y as i64)).abs();
            let away = match axis {
                SwapAxis::X => (moved.cx2() - f.cx2()).signum() == (m.cx2() - f.cx2()).signum(),
                SwapAxis::Y => (moved.cy2() - f.cy2()).signum() == (m.cy2() - f.cy2()).signum(),
            };
            let score = (dist, axis != primary_axis, !away);
            if best.is_none_or(|(b, _)| score < b) {
                best = Some((score, (cx, cy)));
            }
        }
        if let Some((_, (nx, ny))) = best {
            slots[mover_idx].x = nx.clamp(-COORD_LIMIT, COORD_LIMIT);
            slots[mover_idx].y = ny.clamp(-COORD_LIMIT, COORD_LIMIT);
        }
    }
    // Guaranteed termination fallback: place any remaining colliding non-pinned tile clear to the right.
    let mut order: Vec<usize> = (0..slots.len()).collect();
    order.sort_by_key(|&i| (pinned.contains(&slots[i].id), slots[i].id));
    for idx in order {
        let collides = slots
            .iter()
            .enumerate()
            .any(|(j, &o)| j != idx && slots[idx].overlaps(o));
        if collides {
            let right = slots
                .iter()
                .enumerate()
                .filter(|&(j, _)| j != idx)
                .map(|(_, s)| s.max_x())
                .max()
                .unwrap_or(0);
            slots[idx].x = right.clamp(-COORD_LIMIT, COORD_LIMIT);
        }
    }
}

fn step_swap(d: &mut Motion) {
    let Some(r_a) = d.dragged_rect() else {
        return;
    };
    if let Some((locked_id, lock_axis, lock_dir)) = d.swap_lock {
        match d.slot(locked_id) {
            None => d.swap_lock = None,
            Some(b) if !triggers_swap(r_a, b) => d.swap_lock = None,
            Some(b) => {
                let (delta2, thresh2) = match lock_axis {
                    SwapAxis::X => (r_a.cx2() - b.cx2(), (b.w as i64) * 16 / 100),
                    SwapAxis::Y => (r_a.cy2() - b.cy2(), (b.h as i64) * 16 / 100),
                };
                if delta2 * (-(lock_dir as i64)) >= thresh2 {
                    d.swap_lock = None;
                }
            }
        }
    }

    let Some(idx_a) = d.slots.iter().position(|s| s.id == d.key) else {
        return;
    };
    let s_a = d.slots[idx_a];
    let locked_id = d.swap_lock.map(|(id, _, _)| id);

    let mut best_b: Option<(i64, i64, u32, usize)> = None;
    for (idx, &b) in d.slots.iter().enumerate() {
        if b.id == d.key || locked_id == Some(b.id) {
            continue;
        }
        if !triggers_swap(r_a, b) {
            continue;
        }
        let ov = r_a.overlap_area(b);
        let dx2 = r_a.cx2() - b.cx2();
        let dy2 = r_a.cy2() - b.cy2();
        let dist2 = dx2 * dx2 + dy2 * dy2;
        let better = match best_b {
            None => true,
            Some((b_ov, b_dist, b_id, _)) => {
                (ov, -dist2, std::cmp::Reverse(b.id)) > (b_ov, -b_dist, std::cmp::Reverse(b_id))
            }
        };
        if better {
            best_b = Some((ov, dist2, b.id, idx));
        }
    }

    let Some((_, _, b_id, idx_b)) = best_b else {
        return;
    };
    let r_b = d.slots[idx_b];

    let ov_x = s_a.overlap_x(r_b);
    let ov_y = s_a.overlap_y(r_b);
    let axis = if ov_y > 0 && ov_x <= 0 {
        SwapAxis::X
    } else if ov_x > 0 && ov_y <= 0 {
        SwapAxis::Y
    } else {
        let dx2 = (s_a.cx2() - r_b.cx2()).abs() as i128;
        let dy2 = (s_a.cy2() - r_b.cy2()).abs() as i128;
        let sum_w = (s_a.w as i128 + r_b.w as i128).max(1);
        let sum_h = (s_a.h as i128 + r_b.h as i128).max(1);
        if dx2 * sum_h >= dy2 * sum_w {
            SwapAxis::X
        } else {
            SwapAxis::Y
        }
    };

    let dir = match axis {
        SwapAxis::X => {
            if r_b.cx2() >= s_a.cx2() {
                1
            } else {
                -1
            }
        }
        SwapAxis::Y => {
            if r_b.cy2() >= s_a.cy2() {
                1
            } else {
                -1
            }
        }
    };

    let mut chain: Vec<usize> = match axis {
        SwapAxis::X => {
            let span_min_y = s_a.y.min(r_b.y);
            let span_max_y = s_a.max_y().max(r_b.max_y());
            let band: Vec<usize> = (0..d.slots.len())
                .filter(|&i| d.slots[i].y < span_max_y && d.slots[i].max_y() > span_min_y)
                .collect();
            band.iter()
                .copied()
                .filter(|&i| {
                    i == idx_a
                        || i == idx_b
                        || band
                            .iter()
                            .all(|&j| j == i || d.slots[i].overlap_x(d.slots[j]) <= 0)
                })
                .collect()
        }
        SwapAxis::Y => {
            let span_min_x = s_a.x.min(r_b.x);
            let span_max_x = s_a.max_x().max(r_b.max_x());
            let band: Vec<usize> = (0..d.slots.len())
                .filter(|&i| d.slots[i].x < span_max_x && d.slots[i].max_x() > span_min_x)
                .collect();
            band.iter()
                .copied()
                .filter(|&i| {
                    i == idx_a
                        || i == idx_b
                        || band
                            .iter()
                            .all(|&j| j == i || d.slots[i].overlap_y(d.slots[j]) <= 0)
                })
                .collect()
        }
    };

    match axis {
        SwapAxis::X => chain.sort_by_key(|&i| (d.slots[i].x, d.slots[i].y, d.slots[i].id)),
        SwapAxis::Y => chain.sort_by_key(|&i| (d.slots[i].y, d.slots[i].x, d.slots[i].id)),
    }

    let Some(pos_a) = chain.iter().position(|&i| i == idx_a) else {
        return;
    };
    let Some(pos_b) = chain.iter().position(|&i| i == idx_b) else {
        return;
    };

    match axis {
        SwapAxis::X => {
            let anchor_x = chain.iter().map(|&i| d.slots[i].x).min().unwrap_or(0);
            let item_a = chain.remove(pos_a);
            chain.insert(pos_b, item_a);
            let mut cursor = anchor_x;
            for &i in &chain {
                d.slots[i].x = cursor.clamp(-COORD_LIMIT, COORD_LIMIT);
                cursor = cursor.saturating_add(d.slots[i].w);
            }
        }
        SwapAxis::Y => {
            let anchor_y = chain.iter().map(|&i| d.slots[i].y).min().unwrap_or(0);
            let item_a = chain.remove(pos_a);
            chain.insert(pos_b, item_a);
            let mut cursor = anchor_y;
            for &i in &chain {
                d.slots[i].y = cursor.clamp(-COORD_LIMIT, COORD_LIMIT);
                cursor = cursor.saturating_add(d.slots[i].h);
            }
        }
    }

    let pinned: HashSet<u32> = chain.iter().map(|&i| d.slots[i].id).collect();
    resolve_overlaps(&mut d.slots, &pinned, axis);

    d.swapped = true;
    d.last_swap_axis = Some(axis);
    d.swap_lock = Some((b_id, axis, dir));
}

fn best_snap_x(r_a: Slot, others: &[Slot]) -> i32 {
    let mut best = r_a.x;
    let mut best_dist2 = (SNAP_MM as i64) * 2 + 1;
    let x2 = (r_a.x as i64) * 2;
    for &o in others {
        let edge_cands = [o.x, o.max_x() - r_a.w, o.x - r_a.w, o.max_x()];
        for c in edge_cands {
            let dist2 = ((c as i64) * 2 - x2).abs();
            if dist2 < best_dist2 {
                best_dist2 = dist2;
                best = c;
            }
        }
        let center_dist2 = (r_a.cx2() - o.cx2()).abs();
        if center_dist2 < best_dist2 {
            best_dist2 = center_dist2;
            best = ((o.cx2() - r_a.w as i64) / 2) as i32;
        }
    }
    best
}

fn best_snap_y(r_a: Slot, others: &[Slot]) -> i32 {
    let mut best = r_a.y;
    let mut best_dist2 = (SNAP_MM as i64) * 2 + 1;
    let y2 = (r_a.y as i64) * 2;
    for &o in others {
        let edge_cands = [o.y, o.max_y() - r_a.h, o.y - r_a.h, o.max_y()];
        for c in edge_cands {
            let dist2 = ((c as i64) * 2 - y2).abs();
            if dist2 < best_dist2 {
                best_dist2 = dist2;
                best = c;
            }
        }
        let center_dist2 = (r_a.cy2() - o.cy2()).abs();
        if center_dist2 < best_dist2 {
            best_dist2 = center_dist2;
            best = ((o.cy2() - r_a.h as i64) / 2) as i32;
        }
    }
    best
}

fn snap_candidate(r_a: Slot, others: &[Slot]) -> (i32, i32) {
    let sx = best_snap_x(r_a, others);
    let sy = best_snap_y(r_a, others);
    let unsnapped_ok = !overlaps_any(r_a, others);
    let both = Slot {
        x: sx,
        y: sy,
        ..r_a
    };
    if !overlaps_any(both, others) {
        return (sx, sy);
    }
    if unsnapped_ok {
        let only_x = Slot { x: sx, ..r_a };
        if !overlaps_any(only_x, others) {
            return (sx, r_a.y);
        }
        let only_y = Slot { y: sy, ..r_a };
        if !overlaps_any(only_y, others) {
            return (r_a.x, sy);
        }
        return (r_a.x, r_a.y);
    }
    (sx, sy)
}

fn resolve_drop(d: &Motion) -> Option<(i32, i32)> {
    let s_a = d.slot(d.key)?;
    let others: Vec<Slot> = d.slots.iter().copied().filter(|s| s.id != d.key).collect();
    let r_a = d.dragged_rect()?;

    let (sx, sy) = snap_candidate(r_a, &others);
    let snapped = Slot {
        x: sx,
        y: sy,
        ..r_a
    };
    let snapped_free = !overlaps_any(snapped, &others);

    let near_swapped_slot = d.swapped
        && (!snapped_free
            || r_a.overlaps(s_a)
            || ((r_a.x - s_a.x).abs() <= SNAP_MM && (r_a.y - s_a.y).abs() <= SNAP_MM));

    if near_swapped_slot {
        let fine = match d.last_swap_axis.unwrap_or(SwapAxis::X) {
            SwapAxis::X => {
                let fy = if (r_a.y - s_a.y).abs() <= 3 {
                    s_a.y
                } else {
                    best_snap_y(
                        Slot {
                            x: s_a.x,
                            y: r_a.y,
                            ..s_a
                        },
                        &others,
                    )
                };
                let cand = Slot {
                    x: s_a.x,
                    y: fy,
                    ..s_a
                };
                if !overlaps_any(cand, &others) {
                    Some((s_a.x, fy))
                } else {
                    let raw = Slot {
                        x: s_a.x,
                        y: r_a.y,
                        ..s_a
                    };
                    (!overlaps_any(raw, &others)).then_some((s_a.x, r_a.y))
                }
            }
            SwapAxis::Y => {
                let fx = if (r_a.x - s_a.x).abs() <= 3 {
                    s_a.x
                } else {
                    best_snap_x(
                        Slot {
                            x: r_a.x,
                            y: s_a.y,
                            ..s_a
                        },
                        &others,
                    )
                };
                let cand = Slot {
                    x: fx,
                    y: s_a.y,
                    ..s_a
                };
                if !overlaps_any(cand, &others) {
                    Some((fx, s_a.y))
                } else {
                    let raw = Slot {
                        x: r_a.x,
                        y: s_a.y,
                        ..s_a
                    };
                    (!overlaps_any(raw, &others)).then_some((r_a.x, s_a.y))
                }
            }
        };
        return Some(fine.unwrap_or((s_a.x, s_a.y)));
    }

    if snapped_free {
        return Some((sx, sy));
    }

    let colliders: Vec<Slot> = others
        .iter()
        .copied()
        .filter(|&o| r_a.overlaps(o))
        .collect();
    let mut best: Option<((i64, i64), (i32, i32))> = None;
    let mut consider = |cx: i32, cy: i32| {
        if cx.unsigned_abs() > COORD_LIMIT as u32 || cy.unsigned_abs() > COORD_LIMIT as u32 {
            return;
        }
        let cand = Slot {
            x: cx,
            y: cy,
            ..r_a
        };
        if overlaps_any(cand, &others) {
            return;
        }
        let dx = (cx - r_a.x) as i64;
        let dy = (cy - r_a.y) as i64;
        let score = (dx.abs() + dy.abs(), dx * dx + dy * dy);
        if best.is_none_or(|(b, _)| score < b) {
            best = Some((score, (cx, cy)));
        }
    };
    for &o in &colliders {
        for ex in [o.x - r_a.w, o.max_x()] {
            let py = best_snap_y(
                Slot {
                    x: ex,
                    y: r_a.y,
                    ..r_a
                },
                &others,
            );
            let snapped_edge = Slot {
                x: ex,
                y: py,
                ..r_a
            };
            if !overlaps_any(snapped_edge, &others) {
                consider(ex, py);
            } else {
                consider(ex, r_a.y);
            }
        }
        for ey in [o.y - r_a.h, o.max_y()] {
            let px = best_snap_x(
                Slot {
                    x: r_a.x,
                    y: ey,
                    ..r_a
                },
                &others,
            );
            let snapped_edge = Slot {
                x: px,
                y: ey,
                ..r_a
            };
            if !overlaps_any(snapped_edge, &others) {
                consider(px, ey);
            } else {
                consider(r_a.x, ey);
            }
        }
    }
    if colliders.len() > 1 {
        for &o1 in &colliders {
            for &o2 in &colliders {
                for ex in [o1.x - r_a.w, o1.max_x()] {
                    for ey in [o2.y - r_a.h, o2.max_y()] {
                        consider(ex, ey);
                    }
                }
            }
        }
    }
    Some(best.map_or((s_a.x, s_a.y), |(_, pos)| pos))
}

impl Layout {
    pub(super) fn can_calibrate(&self) -> bool {
        self.available && !self.active && !self.tiles.is_empty()
    }
    pub(super) fn valid(&self) -> bool {
        let mut ids = HashSet::new();
        self.tiles.len() <= 32
            && self
                .topology
                .as_ref()
                .is_none_or(super::topology::Topology::valid)
            && self.tiles.iter().all(|t| {
                t.id > 0
                    && ids.insert(t.id)
                    && t.host <= 1
                    && t.x.unsigned_abs() <= COORD_LIMIT as u32
                    && t.y.unsigned_abs() <= COORD_LIMIT as u32
                    && (1..=100_000).contains(&t.w)
                    && (1..=100_000).contains(&t.h)
            })
    }
}

impl State {
    pub(crate) fn has_unsaved_draft(&self) -> bool {
        let Some(l) = self.snapshot.layout.as_ref() else {
            return false;
        };
        if l.active {
            return false;
        }
        self.draft.as_ref().is_some_and(|d| d.is_dirty(l))
    }

    fn effective_slots(&self, l: &Layout) -> Vec<Slot> {
        l.tiles
            .iter()
            .map(|t| {
                let (x, y) = self
                    .draft
                    .as_ref()
                    .and_then(|d| d.position(t.id))
                    .unwrap_or((t.x, t.y));
                Slot {
                    id: t.id,
                    x,
                    y,
                    w: t.w,
                    h: t.h,
                }
            })
            .collect()
    }

    pub(super) fn motion(&mut self, drag: Drag) -> Option<(u32, &'static str, u32)> {
        let l = self.snapshot.layout.as_ref()?;
        match drag {
            Drag::Start(key, x, y) if !l.active => {
                let slots = self.effective_slots(l);
                let origin = slots.iter().find(|s| s.id == key).map(|s| (s.x, s.y))?;
                let pre_drag = slots.iter().map(|s| (s.id, s.x, s.y)).collect();
                let vp_minx = slots.iter().map(|s| s.x).min().unwrap_or(0);
                let vp_miny = slots.iter().map(|s| s.y).min().unwrap_or(0);
                let vp_maxx = slots.iter().map(|s| s.max_x()).max().unwrap_or(1);
                let vp_maxy = slots.iter().map(|s| s.max_y()).max().unwrap_or(1);
                let had_draft_bar = self.has_unsaved_draft();
                self.motion = Some(Motion {
                    key,
                    start_x: x,
                    start_y: y,
                    dx: 0,
                    dy: 0,
                    drag_origin: origin,
                    slots,
                    pre_drag,
                    swapped: false,
                    last_swap_axis: None,
                    swap_lock: None,
                    vp_minx,
                    vp_miny,
                    vp_maxx,
                    vp_maxy,
                    had_draft_bar,
                });
            }
            Drag::Move(x, y) => {
                let d = self.motion.as_mut()?;
                d.dx = x - d.start_x;
                d.dy = y - d.start_y;
                step_swap(d);
            }
            Drag::Drop => {
                let mut d = self.motion.take()?;
                if l.active
                    || d.slots.len() != l.tiles.len()
                    || !l.tiles.iter().all(|t| d.slot(t.id).is_some())
                {
                    return None;
                }
                if !d.swapped && d.dx.abs() <= 3 && d.dy.abs() <= 3 {
                    return None;
                }
                let (fx, fy) = resolve_drop(&d)?;
                if let Some(s) = d.slots.iter_mut().find(|s| s.id == d.key) {
                    s.x = fx.clamp(-COORD_LIMIT, COORD_LIMIT);
                    s.y = fy.clamp(-COORD_LIMIT, COORD_LIMIT);
                }
                for s in &mut d.slots {
                    s.x = s.x.clamp(-COORD_LIMIT, COORD_LIMIT);
                    s.y = s.y.clamp(-COORD_LIMIT, COORD_LIMIT);
                }
                let mut pinned = HashSet::new();
                pinned.insert(d.key);
                resolve_overlaps(
                    &mut d.slots,
                    &pinned,
                    d.last_swap_axis.unwrap_or(SwapAxis::X),
                );
                debug_assert!(first_overlap(&d.slots).is_none());
                let unchanged_from_pre_drag = d.slots.iter().all(|s| {
                    d.pre_drag
                        .iter()
                        .any(|&(id, x, y)| id == s.id && x == s.x && y == s.y)
                });
                if !unchanged_from_pre_drag {
                    self.draft = DraftLayout::from_slots(l, &d.slots);
                }
            }
            Drag::Cancel => {
                let _ = self.motion.take();
            }
            Drag::DiscardDraft => {
                self.motion = None;
                self.draft = None;
                self.pending_commit = None;
            }
            Drag::CommitDraft => {
                if l.active
                    || self.pending_for(0, "layout.commit").is_some()
                    || !self.has_unsaved_draft()
                {
                    return None;
                }
                self.motion = None;
                let moves = self.draft.as_ref()?.commit_moves(l);
                self.pending_commit = Some(moves);
                return Some((0, "layout.commit", 0));
            }
            _ => {
                self.motion = None;
            }
        }
        None
    }
}

fn op(name: &'static str) -> Action {
    Device(Op::Setting(0, name, 0))
}

const SEAM_GAP_TOLERANCE_MM: f32 = 15.0;
const SEAM_MIN_OVERLAP_MM: f32 = 20.0;

#[derive(Clone, Copy)]
struct PlacedTile<'a> {
    tile: &'a Tile,
    mm_x: f32,
    mm_y: f32,
    mm_w: f32,
    mm_h: f32,
    x: f32,
    y: f32,
    w: f32,
    h: f32,
}

#[derive(Clone, Copy, Debug, PartialEq)]
enum Seam {
    Vertical { x: f32, top: f32, height: f32 },
    Horizontal { left: f32, y: f32, width: f32 },
}

fn host_label(host: usize) -> &'static str {
    crate::model::HOSTS.get(host).copied().unwrap_or("")
}

fn is_cross_host_seam(a: &Tile, b: &Tile) -> bool {
    a.host != b.host
}

// Use the rendered bounds (including transient drag offsets and spring positions)
// so moving the leftmost / topmost screen never uncovers an empty part of the wallpaper.
fn panorama_bounds(tiles: &[PlacedTile<'_>]) -> Bounds<f32> {
    tiles
        .iter()
        .map(|p| Bounds::new(point(p.x, p.y), size(p.w, p.h)))
        .reduce(|a, b| a.union(&b))
        .unwrap_or_default()
}

fn cross_host_seams(tiles: &[PlacedTile<'_>]) -> Vec<Seam> {
    let mut seams = Vec::new();
    for p1 in tiles {
        for p2 in tiles {
            if !is_cross_host_seam(p1.tile, p2.tile) {
                continue;
            }
            let mm_overlap_x = (p1.mm_x + p1.mm_w).min(p2.mm_x + p2.mm_w) - p1.mm_x.max(p2.mm_x);
            let mm_overlap_y = (p1.mm_y + p1.mm_h).min(p2.mm_y + p2.mm_h) - p1.mm_y.max(p2.mm_y);
            if (p2.mm_x - (p1.mm_x + p1.mm_w)).abs() <= SEAM_GAP_TOLERANCE_MM
                && mm_overlap_y >= SEAM_MIN_OVERLAP_MM
            {
                let top = p1.y.max(p2.y);
                let height = ((p1.y + p1.h).min(p2.y + p2.h) - top).max(0.);
                if height > 0. {
                    seams.push(Seam::Vertical {
                        x: ((p1.x + p1.w) + p2.x) * 0.5,
                        top,
                        height,
                    });
                }
            } else if (p2.mm_y - (p1.mm_y + p1.mm_h)).abs() <= SEAM_GAP_TOLERANCE_MM
                && mm_overlap_x >= SEAM_MIN_OVERLAP_MM
            {
                let left = p1.x.max(p2.x);
                let width = ((p1.x + p1.w).min(p2.x + p2.w) - left).max(0.);
                if width > 0. {
                    seams.push(Seam::Horizontal {
                        left,
                        y: ((p1.y + p1.h) + p2.y) * 0.5,
                        width,
                    });
                }
            }
        }
    }
    seams
}

impl Kit {
    pub(crate) fn physical_layout(&self, width: f32, height: f32) -> Option<Div> {
        with(|s| {
            s.snapshot.layout.as_ref().map(|l| {
                if self.m.layout_tab == 1 {
                    match l.topology.as_ref() {
                        Some(topo) => self.topology_view(topo, true, (width - 8.).max(272.)),
                        None => self.topology_empty(),
                    }
                } else {
                    // The canvas has 18pt horizontal insets, the topology sheet 22pt.
                    let canvas_width = if self.liquid() { width + 8. } else { width };
                    let has_draft = s.has_unsaved_draft();
                    let commit_pending = s.pending_for(0, "layout.commit").is_some();
                    self.arrangement(
                        l,
                        s.draft.as_ref(),
                        s.motion.as_ref(),
                        has_draft,
                        commit_pending,
                        canvas_width,
                        height,
                    )
                }
            })
        })
        .flatten()
    }

    #[allow(clippy::too_many_arguments)]
    fn arrangement(
        &self,
        l: &Layout,
        draft: Option<&DraftLayout>,
        drag: Option<&Motion>,
        has_draft: bool,
        commit_pending: bool,
        width: f32,
        height: f32,
    ) -> Div {
        let glass = self.liquid();
        let stage_h = if glass {
            (height * 0.49).clamp(300., 510.)
        } else {
            505.
        };
        let can_undo = l.undo && !has_draft;
        let can_calibrate = l.can_calibrate() && !has_draft;
        let mut head = row()
            .h(ui(34.))
            .gap(ui(8.))
            .child(bold("屏幕排列", 17.))
            .child(self.count(l.tiles.len()))
            .child(div().flex_1());
        if l.active {
            if l.initiator {
                head = head
                    .child(self.pill("取消", op("layout.cancel"), ""))
                    .child(self.btn("finish", op("layout.finish"), "", "完成校准", true))
            } else {
                head = head.child(txt("对端校准中", 13.))
            }
        } else {
            head = head
                .child(
                    self.pill(
                        "撤销",
                        if can_undo {
                            op("layout.undo")
                        } else {
                            Device(Op::Sync)
                        },
                        "reset",
                    )
                    .when(!can_undo, |d| d.opacity(0.36)),
                )
                .child(self.pill("识别屏幕", op("layout.identify"), "monitor"))
                .child(
                    self.btn(
                        "start",
                        if can_calibrate {
                            op("layout.start")
                        } else {
                            Device(Op::Sync)
                        },
                        "",
                        "校准屏幕",
                        true,
                    )
                    .when(!can_calibrate, |d| d.opacity(0.36)),
                )
        }

        let (minx, miny, w, h, reserve_bar) = if let Some(d) = drag {
            (
                d.vp_minx as f32,
                d.vp_miny as f32,
                (d.vp_maxx - d.vp_minx).max(1) as f32,
                (d.vp_maxy - d.vp_miny).max(1) as f32,
                d.had_draft_bar && !l.active,
            )
        } else {
            let eff = |t: &Tile| draft.and_then(|d| d.position(t.id)).unwrap_or((t.x, t.y));
            let minx = l.tiles.iter().map(|t| eff(t).0).min().unwrap_or(0);
            let miny = l.tiles.iter().map(|t| eff(t).1).min().unwrap_or(0);
            let w = l
                .tiles
                .iter()
                .map(|t| eff(t).0 + t.w - minx)
                .max()
                .unwrap_or(1)
                .max(1) as f32;
            let h = l
                .tiles
                .iter()
                .map(|t| eff(t).1 + t.h - miny)
                .max()
                .unwrap_or(1)
                .max(1) as f32;
            (minx as f32, miny as f32, w, h, has_draft && !l.active)
        };

        let zoom = self.m.zoom;
        let bar_reserve = if reserve_bar { 56. } else { 0. };
        let fit_height = ((if glass { stage_h - 44. } else { 420. }) - bar_reserve).max(120.);
        let center_y = (stage_h - bar_reserve) * 0.5;
        let scale = ((width - 90.) / w).min(fit_height / h) * zoom as f32 / 100.;
        let dragging_now = drag.is_some();
        let point = move |p: Point<Pixels>| {
            (
                (f32::from(p.x) / scale).round() as i32,
                (f32::from(p.y) / scale).round() as i32,
            )
        };
        let mut stage = div()
            .id("stage")
            .h(ui(stage_h))
            .flex_none()
            .when(!glass, |d| d.bg(self.pad))
            .rounded(ui(19.))
            .relative()
            .overflow_hidden()
            .on_mouse_move(move |e, window, _| {
                if dragging_now && e.pressed_button == Some(MouseButton::Left) {
                    let (x, y) = point(e.position / crate::layout::scale(window));
                    dispatch(Device(Op::Arrange(Drag::Move(x, y))))
                }
            })
            .on_mouse_up(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Drop)))
            })
            .on_mouse_up_out(MouseButton::Left, |_, _, _| {
                dispatch(Device(Op::Arrange(Drag::Cancel)))
            });
        stage = stage.child(super::grid::grid(self.sub, glass));

        let mut tiles = Vec::with_capacity(l.tiles.len());
        for t in &l.tiles {
            let moving = drag.is_some_and(|d| d.key == t.id);
            let (target_x, target_y) = if let Some(d) = drag {
                if moving {
                    (
                        (d.drag_origin.0.saturating_add(d.dx)) as f32,
                        (d.drag_origin.1.saturating_add(d.dy)) as f32,
                    )
                } else {
                    d.slot(t.id)
                        .map_or((t.x as f32, t.y as f32), |s| (s.x as f32, s.y as f32))
                }
            } else {
                let (ex, ey) = draft.and_then(|d| d.position(t.id)).unwrap_or((t.x, t.y));
                (ex as f32, ey as f32)
            };
            let (mx, my) = self.tile_position(t.id, (target_x, target_y), moving);
            let x = (mx - minx - w / 2.) * scale + width / 2.;
            let y = (my - miny - h / 2.) * scale + center_y;
            tiles.push(PlacedTile {
                tile: t,
                mm_x: mx,
                mm_y: my,
                mm_w: t.w as f32,
                mm_h: t.h as f32,
                x,
                y,
                w: t.w as f32 * scale,
                h: t.h as f32 * scale,
            });
        }
        tiles.sort_by_key(|p| drag.is_some_and(|d| d.key == p.tile.id));
        let panorama = panorama_bounds(&tiles);
        for &PlacedTile {
            tile: t,
            x,
            y,
            w,
            h,
            ..
        } in &tiles
        {
            let id = t.id;
            let host = host_label(t.host);
            let tile = col()
                .id(("layout", id as usize))
                .absolute()
                .items_center()
                .justify_center()
                .left(relative(x / width))
                .top(ui(y))
                .w(relative(w / width))
                .h(ui(h))
                .overflow_hidden();
            let tile = if glass {
                let moving = drag.is_some_and(|d| d.key == id);
                let radius = 6.0_f32.min(w.min(h) * 0.12);
                let rim = (w.min(h) * 0.05).min(4.);
                let trim = rim * 0.8;
                tile.rounded(ui(radius))
                    .bg(rgb(desk::SCREEN_BEZEL))
                    .child(
                        div()
                            .absolute()
                            .left(ui(trim))
                            .top(ui(trim))
                            .w(ui(w - 2. * trim))
                            .h(ui(h - 2. * trim))
                            .overflow_hidden()
                            .child(desk::panorama(
                                x - panorama.origin.x + trim,
                                y - panorama.origin.y + trim,
                                panorama.size.width,
                                panorama.size.height,
                            )),
                    )
                    // Arrangement IDs aren't display / topology keys. Use only
                    // the actual name and host reported with this physical tile.
                    .when(w >= 62. && h >= 38., |d| {
                        d.child(self.screen_badge(&t.name, host, w, h))
                    })
                    .child(
                        div()
                            .absolute()
                            .inset_0()
                            .size_full()
                            .rounded(ui(radius))
                            .border(ui(rim))
                            .border_color(if moving {
                                self.jade
                            } else {
                                rgb(desk::SCREEN_BEZEL)
                            }),
                    )
                    .when(!l.active, |d| {
                        d.shadow(vec![shade(3., 8., 0x0d131a30)])
                            .hover(|s| s.shadow(vec![shade(3., 14., desk::SCREEN_SHADOW)]))
                    })
            } else {
                let badge = if host.is_empty() || w < 56. || h < 68. {
                    None
                } else if w >= 88. && h >= 82. {
                    Some(
                        row()
                            .flex_none()
                            .max_w_full()
                            .justify_center()
                            .mt(ui(2.))
                            .px(ui(8.))
                            .py(ui(1.))
                            .rounded_full()
                            .bg(self.pad)
                            .child(txt(host, 11.).text_color(self.sub).max_w_full().truncate())
                            .into_any_element(),
                    )
                } else {
                    Some(
                        txt(host, 11.)
                            .text_color(self.sub)
                            .max_w_full()
                            .truncate()
                            .into_any_element(),
                    )
                };
                tile.gap(ui(2.))
                    .px(ui(6.))
                    .bg(self.face)
                    .rounded(ui(9.))
                    .border_1()
                    .border_color(self.sub.opacity(0.65))
                    .child(self.logo(t.host, 32.))
                    .child(bold(t.name.clone(), 13.).max_w_full().truncate())
                    .when_some(badge, |d, b| d.child(b))
            };
            stage = stage.child(
                tile.when(!l.active, |d| {
                    d.when_else(
                        glass,
                        |d| {
                            d.cursor(if drag.is_some() {
                                CursorStyle::ClosedHand
                            } else {
                                CursorStyle::OpenHand
                            })
                        },
                        |d| d.cursor_pointer(),
                    )
                    .map(|b| self.pressable(b, drag.is_some_and(|drag| drag.key == id)))
                    .on_mouse_down(MouseButton::Left, move |e, window, _| {
                        let (x, y) = point(e.position / crate::layout::scale(window));
                        dispatch(Device(Op::Arrange(Drag::Start(id, x, y))))
                    })
                })
                .when(can_calibrate, |d| {
                    d.on_mouse_down(MouseButton::Right, |_, _, _| dispatch(op("layout.start")))
                }),
            );
        }
        for seam_geom in cross_host_seams(&tiles) {
            let seam = div().absolute().rounded_full().bg(self.jade);
            stage = stage.child(match seam_geom {
                Seam::Vertical { x, top, height } => seam
                    .left(relative(x / width))
                    .top(ui(top))
                    .w(ui(3.))
                    .h(ui(height)),
                Seam::Horizontal {
                    left,
                    y,
                    width: sw,
                } => seam
                    .left(relative(left / width))
                    .top(ui(y))
                    .w(relative(sw / width))
                    .h(ui(3.)),
            });
        }
        if let Some(d) = drag
            && let Some(&PlacedTile {
                x,
                y,
                w: dw,
                h: dh,
                ..
            }) = tiles.iter().find(|p| p.tile.id == d.key)
        {
            for s in &d.slots {
                if s.id == d.key {
                    continue;
                }
                let a = (s.x as f32 - minx - w / 2.) * scale + width / 2.;
                let b = (s.y as f32 - miny - h / 2.) * scale + center_y;
                let c = s.w as f32 * scale;
                let e = s.h as f32 * scale;
                for (moving, fixed) in [
                    (x, a),
                    (x + dw, a + c),
                    (x + dw, a),
                    (x, a + c),
                    (x + dw / 2., a + c / 2.),
                ] {
                    if (moving - fixed).abs() <= SNAP_MM as f32 * scale {
                        stage = stage.child(
                            div()
                                .absolute()
                                .left(ui(fixed))
                                .h_full()
                                .w(ui(1.))
                                .bg(self.ink.opacity(0.4)),
                        )
                    }
                }
                for (moving, fixed) in [
                    (y, b),
                    (y + dh, b + e),
                    (y + dh, b),
                    (y, b + e),
                    (y + dh / 2., b + e / 2.),
                ] {
                    if (moving - fixed).abs() <= SNAP_MM as f32 * scale {
                        stage = stage.child(
                            div()
                                .absolute()
                                .top(ui(fixed))
                                .w_full()
                                .h(ui(1.))
                                .bg(self.ink.opacity(0.4)),
                        )
                    }
                }
            }
        }
        if tiles.is_empty() {
            stage = stage
                .flex()
                .items_center()
                .justify_center()
                .child(txt("暂无活跃显示器", 14.))
        }
        if has_draft && !l.active {
            let cancel_btn = self
                .btn(
                    "layout_draft_cancel",
                    Device(Op::Arrange(Drag::DiscardDraft)),
                    "",
                    "取消",
                    false,
                )
                .h(ui(32.));
            let save_btn = self
                .btn(
                    "layout_draft_save",
                    if commit_pending {
                        Device(Op::Sync)
                    } else {
                        Device(Op::Arrange(Drag::CommitDraft))
                    },
                    "",
                    "保存",
                    true,
                )
                .h(ui(32.))
                .when(commit_pending, |d| d.opacity(0.55));
            stage = stage.child(
                div()
                    .absolute()
                    .bottom(ui(12.))
                    .left_0()
                    .right_0()
                    .flex()
                    .justify_center()
                    .child(
                        row()
                            .flex_none()
                            .bg(self.surface(Finish::Popover))
                            .border_1()
                            .border_color(self.popup_edge())
                            .shadow(self.floating())
                            .rounded_full()
                            .px(ui(8.))
                            .py(ui(6.))
                            .gap(ui(8.))
                            .on_mouse_down(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                            .on_mouse_up(MouseButton::Left, |_, _, cx| cx.stop_propagation())
                            .child(cancel_btn)
                            .child(save_btn),
                    ),
            );
        }
        self.card()
            .p(ui(18.))
            .gap(ui(16.))
            .child(head)
            .child(stage)
            .child(
                row()
                    .h(ui(32.))
                    .justify_between()
                    .child(
                        txt("拖动屏幕调整位置，靠近边缘或中心线时自动吸附。", 12.)
                            .text_color(self.sub),
                    )
                    .child(
                        row()
                            .child(div().w(ui(14.)).h(ui(4.)).bg(self.jade))
                            .child(txt("可跨接缝", 12.)),
                    )
                    .child(
                        row()
                            .child(self.pill("−", Zoom(zoom - 10), ""))
                            .child(self.pill(
                                &if zoom == 100 {
                                    "适应画布".to_owned()
                                } else {
                                    format!("{zoom}%")
                                },
                                Zoom(100),
                                "",
                            ))
                            .child(self.pill("+", Zoom(zoom + 10), "")),
                    ),
            )
            .child(
                self.item(60., true)
                    .child(bold("按物理尺寸跨屏", 14.))
                    .when(l.recommended, |r| {
                        r.child(txt("屏幕像素密度差异较大，推荐开启", 12.).text_color(self.sub))
                    })
                    .child(div().flex_1())
                    .child(self.live_switch(
                        "warp",
                        l.warp,
                        Device(Op::Setting(0, "layout.warp", u32::from(!l.warp))),
                    )),
            )
            .child(with(|s| self.live_status(s)).unwrap_or_else(div))
    }
}

#[cfg(test)]
mod tests {
    use super::{
        CommitMove, Drag, Layout, Op, PendingKey, PlacedTile, Seam, Snapshot, State, Tile,
        cross_host_seams, first_overlap, host_label, is_cross_host_seam,
    };

    fn placed(tile: &Tile, x: f32, y: f32, w: f32, h: f32) -> PlacedTile<'_> {
        PlacedTile {
            tile,
            mm_x: x,
            mm_y: y,
            mm_w: w,
            mm_h: h,
            x,
            y,
            w,
            h,
        }
    }

    fn placed_scaled(
        tile: &Tile,
        mm_x: f32,
        mm_y: f32,
        mm_w: f32,
        mm_h: f32,
        ox: f32,
        oy: f32,
        scale: f32,
    ) -> PlacedTile<'_> {
        PlacedTile {
            tile,
            mm_x,
            mm_y,
            mm_w,
            mm_h,
            x: ox + mm_x * scale,
            y: oy + mm_y * scale,
            w: mm_w * scale,
            h: mm_h * scale,
        }
    }

    fn tile(id: u32, host: usize) -> Tile {
        Tile {
            id,
            name: "Mi Monitor".to_owned(),
            host,
            x: 0,
            y: 0,
            w: 100,
            h: 100,
        }
    }

    fn session() -> State {
        let mut s = State::default();
        s.snapshot.version = 1;
        s.snapshot.session = 1;
        s.snapshot.generation = 1;
        s.snapshot.layout = Some(
            serde_json::from_str::<Layout>(
                r#"{"tiles":[{"id":7,"name":"外接","host":1,"x":-600,"y":30,"w":600,"h":338}],"warp":true,"recommended":false,"active":false,"initiator":false,"available":false,"undo":false}"#,
            )
            .unwrap(),
        );
        s
    }

    fn three_screen_state() -> State {
        let mut s = State::default();
        s.snapshot.version = 1;
        s.snapshot.session = 1;
        s.snapshot.generation = 1;
        s.snapshot.layout = Some(
            serde_json::from_str::<Layout>(
                r#"{
                    "tiles":[
                        {"id":1,"name":"竖屏","host":0,"x":-340,"y":0,"w":340,"h":599},
                        {"id":2,"name":"主屏","host":1,"x":0,"y":60,"w":599,"h":340},
                        {"id":3,"name":"笔记本","host":1,"x":599,"y":189,"w":301,"h":196}
                    ],
                    "warp":true,"recommended":false,"active":false,"initiator":false,"available":true,"undo":true
                }"#,
            )
            .unwrap(),
        );
        s
    }

    fn pos(s: &State, id: u32) -> (i32, i32) {
        if let Some(m) = s.motion.as_ref()
            && let Some(slot) = m.slot(id)
        {
            return (slot.x, slot.y);
        }
        if let Some(d) = s.draft.as_ref()
            && let Some(p) = d.position(id)
        {
            return p;
        }
        let t = s
            .snapshot
            .layout
            .as_ref()
            .unwrap()
            .tiles
            .iter()
            .find(|t| t.id == id)
            .unwrap();
        (t.x, t.y)
    }

    fn assert_zero_overlap(s: &State) {
        let l = s.snapshot.layout.as_ref().unwrap();
        let slots = s.effective_slots(l);
        assert!(
            first_overlap(&slots).is_none(),
            "overlapping slots: {slots:?}"
        );
    }

    #[test]
    fn layout_drag_updates_draft_only_and_commits_once_on_save() {
        let mut s = session();
        assert!(!s.has_unsaved_draft());
        assert!(s.motion(Drag::Start(7, 15, 45)).is_none());
        assert!(s.motion(Drag::Move(22, 33)).is_none());
        // Drop mutates only local draft and emits no host command.
        assert!(s.motion(Drag::Drop).is_none());
        assert!(s.has_unsaved_draft());
        assert_eq!(pos(&s, 7), (-593, 18));
        assert!(s.motion(Drag::Drop).is_none());

        // Saving emits a single atomic layout.commit command.
        assert_eq!(s.motion(Drag::CommitDraft), Some((0, "layout.commit", 0)));
        let req = s
            .resolve_device_request(
                0,
                "layout.commit",
                0,
                Op::Arrange(Drag::CommitDraft),
                false,
            )
            .unwrap();
        let json: serde_json::Value =
            serde_json::from_slice(&s.command_bytes(req).unwrap()).unwrap();
        assert_eq!(json["op"], "layout.commit");
        assert_eq!(
            json["moves"],
            serde_json::json!([{"id": 7, "x": -593, "y": 18}])
        );
        // Duplicate commit while pending is a safe no-op.
        assert!(s.motion(Drag::CommitDraft).is_none());
    }

    #[test]
    fn three_heterogeneous_screens_realtime_swap_and_gapless_landing() {
        let mut s = three_screen_state();
        assert!(s.motion(Drag::Start(1, 0, 0)).is_none());

        // Drag A (340x599 at -340..0) rightward into B's core (0..599, core 83..516).
        // At dx=260, R_A is -80..260 (center 90, inside B's core).
        assert!(s.motion(Drag::Move(260, 0)).is_none());
        assert_eq!(pos(&s, 2), (-340, 60));
        assert_eq!(pos(&s, 1), (259, 0));
        assert_eq!(pos(&s, 3), (599, 189));

        // Subsequent pixels right around the boundary must NOT ping-pong B back.
        for dx in [261, 259, 255, 270, 300] {
            assert!(s.motion(Drag::Move(dx, 0)).is_none());
            assert_eq!(pos(&s, 2), (-340, 60), "ping-pong at dx={dx}");
            assert_eq!(pos(&s, 1), (259, 0), "ping-pong at dx={dx}");
        }

        // Continue dragging A into C's core (599..900, center 749.5 -> dx=920 puts R_A center at 750).
        assert!(s.motion(Drag::Move(920, 0)).is_none());
        assert_eq!(pos(&s, 2), (-340, 60));
        assert_eq!(pos(&s, 3), (259, 189));
        assert_eq!(pos(&s, 1), (560, 0));

        // Drop produces exact gapless zero-overlap layout with no host command emitted.
        assert!(s.motion(Drag::Drop).is_none());
        assert!(s.has_unsaved_draft());
        assert_eq!(pos(&s, 2), (-340, 60));
        assert_eq!(pos(&s, 3), (259, 189));
        assert_eq!(pos(&s, 1), (560, 0));
        assert_zero_overlap(&s);
    }

    #[test]
    fn horizontal_swap_preserves_vertically_stacked_side_tiles_with_zero_overlap() {
        let mut s = State::default();
        s.snapshot.version = 1;
        s.snapshot.session = 1;
        s.snapshot.generation = 1;
        s.snapshot.layout = Some(
            serde_json::from_str::<Layout>(
                r#"{
                    "tiles":[
                        {"id":1,"name":"左屏","host":0,"x":0,"y":0,"w":300,"h":400},
                        {"id":2,"name":"中屏","host":1,"x":300,"y":0,"w":500,"h":400},
                        {"id":3,"name":"右上","host":1,"x":800,"y":0,"w":300,"h":190},
                        {"id":4,"name":"右下","host":0,"x":800,"y":210,"w":300,"h":190}
                    ],
                    "warp":true,"recommended":false,"active":false,"initiator":false,"available":true,"undo":false
                }"#,
            )
            .unwrap(),
        );
        s.motion(Drag::Start(1, 0, 0));
        // Drag 1 into 2's core (300..800, center 550 -> dx=400 puts 1's center at 550).
        s.motion(Drag::Move(400, 0));
        s.motion(Drag::Drop);
        assert_eq!(pos(&s, 2), (0, 0));
        assert_eq!(pos(&s, 1), (500, 0));
        // Right stacked column stays stacked at x=800!
        assert_eq!(pos(&s, 3), (800, 0));
        assert_eq!(pos(&s, 4), (800, 210));
        assert_zero_overlap(&s);
    }

    #[test]
    fn vertical_stack_swap_and_edge_alignment_snap_without_bounce_back() {
        // Part 1: vertical stack real-time swap.
        let mut v = State::default();
        v.snapshot.version = 1;
        v.snapshot.session = 1;
        v.snapshot.generation = 1;
        v.snapshot.layout = Some(
            serde_json::from_str::<Layout>(
                r#"{
                    "tiles":[
                        {"id":1,"name":"上屏","host":1,"x":0,"y":0,"w":500,"h":300},
                        {"id":2,"name":"下屏","host":0,"x":-50,"y":300,"w":600,"h":350}
                    ],
                    "warp":true,"recommended":false,"active":false,"initiator":false,"available":true,"undo":false
                }"#,
            )
            .unwrap(),
        );
        v.motion(Drag::Start(1, 0, 0));
        v.motion(Drag::Move(0, 330));
        assert_eq!(pos(&v, 2), (-50, 0));
        assert_eq!(pos(&v, 1), (0, 350));
        // Anti-jitter check on next pixel.
        v.motion(Drag::Move(0, 329));
        assert_eq!(pos(&v, 2), (-50, 0));
        assert!(v.motion(Drag::Drop).is_none());
        assert_eq!(pos(&v, 2), (-50, 0));
        assert_eq!(pos(&v, 1), (0, 350));
        assert_zero_overlap(&v);

        // Part 2: shallow edge slide snaps within 12mm without accidental swap.
        let mut s = three_screen_state();
        s.motion(Drag::Start(1, 0, 0));
        // Slide A vertically by +54mm (within 12mm of B.y=60) and 5mm into B's left edge.
        s.motion(Drag::Move(5, 54));
        // No swap should have occurred.
        assert_eq!(pos(&s, 2), (0, 60));
        s.motion(Drag::Drop);
        assert_eq!(pos(&s, 1), (-340, 60));
        assert_eq!(pos(&s, 2), (0, 60));
        assert_zero_overlap(&s);

        // Part 3: shallow overlap beyond 12mm (still below swap threshold) resolves to edge contact, never bouncing back.
        let mut o = three_screen_state();
        o.motion(Drag::Start(1, 0, 0));
        o.motion(Drag::Move(30, 54));
        assert_eq!(pos(&o, 2), (0, 60));
        o.motion(Drag::Drop);
        assert_eq!(pos(&o, 1), (-340, 60));
        assert_eq!(pos(&o, 2), (0, 60));
        assert_zero_overlap(&o);
    }

    #[test]
    fn multistep_draft_discard_and_atomic_commit_wire_format() {
        let mut s = three_screen_state();
        // Step 1: swap A and B.
        s.motion(Drag::Start(1, 0, 0));
        s.motion(Drag::Move(470, 0));
        s.motion(Drag::Drop);
        assert!(s.has_unsaved_draft());
        // Step 2: move C vertically by +40mm.
        s.motion(Drag::Start(3, 0, 0));
        s.motion(Drag::Move(0, 40));
        s.motion(Drag::Drop);
        assert_eq!(pos(&s, 3), (599, 229));

        // DiscardDraft restores exact baseline and hides draft bar.
        assert!(s.motion(Drag::DiscardDraft).is_none());
        assert!(!s.has_unsaved_draft());
        assert_eq!(pos(&s, 1), (-340, 0));
        assert_eq!(pos(&s, 2), (0, 60));
        assert_eq!(pos(&s, 3), (599, 189));

        // Redo drag and CommitDraft: check all 3 tiles are serialized in moves.
        s.motion(Drag::Start(1, 0, 0));
        s.motion(Drag::Move(470, 0));
        s.motion(Drag::Drop);
        assert_eq!(s.motion(Drag::CommitDraft), Some((0, "layout.commit", 0)));
        assert_eq!(
            s.pending_commit,
            Some(vec![
                CommitMove { id: 1, x: 259, y: 0 },
                CommitMove {
                    id: 2,
                    x: -340,
                    y: 60,
                },
                CommitMove {
                    id: 3,
                    x: 599,
                    y: 189,
                },
            ])
        );
        let req = s
            .resolve_device_request(
                0,
                "layout.commit",
                0,
                Op::Arrange(Drag::CommitDraft),
                false,
            )
            .unwrap();
        let payload: serde_json::Value =
            serde_json::from_slice(&s.command_bytes(req).unwrap()).unwrap();
        assert_eq!(payload["op"], "layout.commit");
        assert_eq!(payload["moves"].as_array().unwrap().len(), 3);
        assert_eq!(payload["moves"][0], serde_json::json!({"id":1,"x":259,"y":0}));
        assert_eq!(payload["moves"][1], serde_json::json!({"id":2,"x":-340,"y":60}));
        assert_eq!(payload["moves"][2], serde_json::json!({"id":3,"x":599,"y":189}));
        // Prevent duplicate sends while commit is pending.
        assert!(s.motion(Drag::CommitDraft).is_none());

        // If layoutDenied ack arrives with unchanged baseline, clear pending_commit but preserve draft.
        let mut denied = Snapshot {
            version: 1,
            session: 1,
            generation: 1,
            ack: req.request,
            result: "layoutDenied".to_owned(),
            layout: Some(
                serde_json::from_str::<Layout>(
                    r#"{
                        "tiles":[
                            {"id":1,"name":"竖屏","host":0,"x":-340,"y":0,"w":340,"h":599},
                            {"id":2,"name":"主屏","host":1,"x":0,"y":60,"w":599,"h":340},
                            {"id":3,"name":"笔记本","host":1,"x":599,"y":189,"w":301,"h":196}
                        ],
                        "warp":true,"recommended":false,"active":false,"initiator":false,"available":true,"undo":true
                    }"#,
                )
                .unwrap(),
            ),
            ..Default::default()
        };
        s.apply(denied);
        assert!(s.pending_commit.is_none());
        assert!(s.has_unsaved_draft());
        assert_eq!(s.error, "屏幕重叠或布局不可用，已保留原排列");

        // Retrying and timing out also clears pending_commit while preserving draft.
        assert_eq!(s.motion(Drag::CommitDraft), Some((0, "layout.commit", 0)));
        let req2 = s
            .resolve_device_request(
                0,
                "layout.commit",
                0,
                Op::Arrange(Drag::CommitDraft),
                false,
            )
            .unwrap();
        s.timeout(PendingKey::new(0, "layout.commit"), req2.request);
        assert!(s.pending_commit.is_none());
        assert!(s.has_unsaved_draft());

        // When host confirms new baseline coordinates, draft clears automatically.
        denied = Snapshot {
            version: 1,
            session: 1,
            generation: 1,
            ack: 0,
            result: "ok".to_owned(),
            layout: Some(
                serde_json::from_str::<Layout>(
                    r#"{
                        "tiles":[
                            {"id":1,"name":"竖屏","host":0,"x":259,"y":0,"w":340,"h":599},
                            {"id":2,"name":"主屏","host":1,"x":-340,"y":60,"w":599,"h":340},
                            {"id":3,"name":"笔记本","host":1,"x":599,"y":189,"w":301,"h":196}
                        ],
                        "warp":true,"recommended":false,"active":false,"initiator":false,"available":true,"undo":true
                    }"#,
                )
                .unwrap(),
            ),
            ..Default::default()
        };
        s.apply(denied);
        assert!(!s.has_unsaved_draft());
        assert!(s.draft.is_none());
    }

    #[test]
    fn snapshot_refresh_preserves_draft_hotplug_clears_and_cancel_scopes_to_active_drag() {
        let mut s = three_screen_state();
        // Make a step 1 draft edit.
        s.motion(Drag::Start(3, 0, 0));
        s.motion(Drag::Move(0, 40));
        s.motion(Drag::Drop);
        assert!(s.has_unsaved_draft());
        assert_eq!(pos(&s, 3), (599, 229));

        // Unchanged baseline snapshot (e.g. warp toggled or identify ack) preserves draft AND active drag.
        s.motion(Drag::Start(1, 0, 0));
        s.motion(Drag::Move(470, 0));
        let unchanged = Snapshot {
            version: 1,
            session: 1,
            generation: 1,
            layout: Some(
                serde_json::from_str::<Layout>(
                    r#"{
                        "tiles":[
                            {"id":1,"name":"竖屏","host":0,"x":-340,"y":0,"w":340,"h":599},
                            {"id":2,"name":"主屏","host":1,"x":0,"y":60,"w":599,"h":340},
                            {"id":3,"name":"笔记本","host":1,"x":599,"y":189,"w":301,"h":196}
                        ],
                        "warp":false,"recommended":false,"active":false,"initiator":false,"available":true,"undo":false
                    }"#,
                )
                .unwrap(),
            ),
            ..Default::default()
        };
        s.apply(unchanged);
        assert!(s.has_unsaved_draft());
        assert!(s.motion.is_some());

        // Canceling active drag restores pre-drag draft positions, keeping earlier step 1 intact.
        s.motion(Drag::Cancel);
        assert!(s.motion.is_none());
        assert!(s.has_unsaved_draft());
        assert_eq!(pos(&s, 1), (-340, 0));
        assert_eq!(pos(&s, 3), (599, 229));

        // Dragging tile 3 back to baseline clears dirty state automatically.
        s.motion(Drag::Start(3, 0, 0));
        s.motion(Drag::Move(0, -40));
        s.motion(Drag::Drop);
        assert!(!s.has_unsaved_draft());
        assert!(s.draft.is_none());

        // Re-create draft, then verify active calibration or hotplug clears draft.
        s.motion(Drag::Start(3, 0, 0));
        s.motion(Drag::Move(0, 40));
        s.motion(Drag::Drop);
        assert!(s.has_unsaved_draft());
        let active_cal = Snapshot {
            version: 1,
            session: 1,
            generation: 1,
            layout: Some(
                serde_json::from_str::<Layout>(
                    r#"{
                        "tiles":[
                            {"id":1,"name":"竖屏","host":0,"x":-340,"y":0,"w":340,"h":599},
                            {"id":2,"name":"主屏","host":1,"x":0,"y":60,"w":599,"h":340},
                            {"id":3,"name":"笔记本","host":1,"x":599,"y":189,"w":301,"h":196}
                        ],
                        "warp":false,"recommended":false,"active":true,"initiator":true,"available":true,"undo":false
                    }"#,
                )
                .unwrap(),
            ),
            ..Default::default()
        };
        s.apply(active_cal);
        assert!(!s.has_unsaved_draft());
        assert!(s.draft.is_none());
    }

    #[test]
    fn layout_drop_after_hotplug_or_cancel_never_submits() {
        let mut s = session();
        for i in 0..3 {
            s.motion(Drag::Start(7, 0, 0));
            s.motion(Drag::Move(8, 20));
            if i == 0 {
                s.motion(Drag::Cancel);
            } else if i == 1 {
                s.snapshot.layout.as_mut().unwrap().tiles[0].id = 12;
            } else {
                let l = s.snapshot.layout.as_mut().unwrap();
                l.tiles[0].id = 7;
                l.active = true;
            }
            assert!(s.motion(Drag::Drop).is_none());
            assert!(!s.has_unsaved_draft());
        }
    }

    #[test]
    fn layout_bounds_are_checked_before_geometry_math() {
        let s = session();
        let mut l = s.snapshot.layout.unwrap();
        assert!(l.valid());
        l.tiles[0].x = i32::MIN;
        assert!(!l.valid());
        l.tiles[0].x = 0;
        l.tiles[0].h = 0;
        assert!(!l.valid());
    }

    #[test]
    fn host_label_matches_shared_host_names() {
        assert_eq!(host_label(0), "Windows");
        assert_eq!(host_label(1), "Mac");
        assert_eq!(host_label(2), "");
    }

    #[test]
    fn panorama_follows_dragged_extents_including_gaps_and_portrait_tiles() {
        let (a, b) = (tile(1, 0), tile(2, 1));
        let view =
            super::panorama_bounds(&[placed(&a, -67., -40., 60., 108.), placed(&b, 13., 0., 160., 90.)]);
        assert_eq!((view.origin.x, view.origin.y), (-67., -40.));
        assert_eq!((view.size.width, view.size.height), (240., 130.));
        assert_eq!(super::panorama_bounds(&[]).size.width, 0.);
    }

    #[test]
    fn same_host_adjacent_tiles_produce_no_seams() {
        let win_a = tile(1, 0);
        let win_b = tile(2, 0);
        let mac_a = tile(3, 1);
        let mac_b = tile(4, 1);
        assert!(!is_cross_host_seam(&win_a, &win_b));
        assert!(!is_cross_host_seam(&mac_a, &mac_b));
        assert!(is_cross_host_seam(&win_a, &mac_a));
        assert!(is_cross_host_seam(&mac_a, &win_a));
        assert!(
            cross_host_seams(&[
                placed(&win_a, 0., 0., 100., 100.),
                placed(&win_b, 100., 0., 100., 100.),
                placed(&mac_a, 0., 200., 100., 100.),
                placed(&mac_b, 0., 300., 100., 100.),
            ])
            .is_empty()
        );
    }

    #[test]
    fn cross_host_adjacent_tiles_require_physical_gap_and_overlap_bounds() {
        let win = tile(1, 0);
        let mac = tile(2, 1);
        assert_eq!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 100., 20., 100., 100.),
            ]),
            vec![Seam::Vertical {
                x: 100.,
                top: 20.,
                height: 80.,
            }]
        );
        assert_eq!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 40., 100., 100., 100.),
            ]),
            vec![Seam::Horizontal {
                left: 40.,
                y: 100.,
                width: 60.,
            }]
        );
        // Physical overlap < 20mm is rejected; exactly 20mm is accepted.
        assert!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 100., 80.1, 100., 100.),
            ])
            .is_empty()
        );
        assert_eq!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 100., 80., 100., 100.),
            ]),
            vec![Seam::Vertical {
                x: 100.,
                top: 80.,
                height: 20.,
            }]
        );
        assert!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 95., 100., 100., 100.),
            ])
            .is_empty()
        );
        // Physical gap boundary: 15mm accepted, 15.1mm rejected; slight physical overlap (-4mm) accepted.
        assert_eq!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 115., 0., 100., 100.),
            ]),
            vec![Seam::Vertical {
                x: 107.5,
                top: 0.,
                height: 100.,
            }]
        );
        assert!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 115.1, 0., 100., 100.),
            ])
            .is_empty()
        );
        assert_eq!(
            cross_host_seams(&[
                placed(&win, 0., 0., 100., 100.),
                placed(&mac, 0., 96., 100., 100.),
            ]),
            vec![Seam::Horizontal {
                left: 0.,
                y: 98.,
                width: 100.,
            }]
        );
    }

    #[test]
    fn mixed_four_tile_row_only_marks_host_boundary() {
        let w1 = tile(1, 0);
        let w2 = tile(2, 0);
        let m1 = tile(3, 1);
        let m2 = tile(4, 1);
        assert_eq!(
            cross_host_seams(&[
                placed(&w1, 0., 0., 100., 60.),
                placed(&w2, 100., 0., 100., 60.),
                placed(&m1, 200., 0., 100., 60.),
                placed(&m2, 300., 0., 100., 60.),
            ]),
            vec![Seam::Vertical {
                x: 200.,
                top: 0.,
                height: 60.,
            }]
        );
    }

    #[test]
    fn three_screen_sandwich_with_2mm_gaps_keeps_both_seams_at_large_scales() {
        let left = tile(1, 0);
        let middle = tile(2, 1);
        let right = tile(3, 0);
        let (ox, oy) = (48., 32.);
        for scale in [0.65_f32, 1.2_f32] {
            let seams = cross_host_seams(&[
                placed_scaled(&left, -342., 0., 340., 599., ox, oy, scale),
                placed_scaled(&middle, 0., 60., 599., 340., ox, oy, scale),
                placed_scaled(&right, 601., 60., 340., 599., ox, oy, scale),
            ]);
            assert_eq!(seams.len(), 2, "expected both seams at scale={scale}");
            let expected_left = ox + (-2. + 0.) * 0.5 * scale;
            let expected_right = ox + (599. + 601.) * 0.5 * scale;
            let expected_top = oy + 60. * scale;
            let expected_height = 340. * scale;
            for (actual, expected_x) in seams.iter().zip([expected_left, expected_right]) {
                let Seam::Vertical { x, top, height } = *actual else {
                    panic!("expected vertical seam at scale={scale}, got {actual:?}");
                };
                assert!(
                    (x - expected_x).abs() < 1e-3,
                    "x={x} != {expected_x} at scale={scale}"
                );
                assert!(
                    (top - expected_top).abs() < 1e-3,
                    "top={top} != {expected_top} at scale={scale}"
                );
                assert!(
                    (height - expected_height).abs() < 1e-3,
                    "height={height} != {expected_height} at scale={scale}"
                );
            }
        }
    }
}
