//! TCP 49529 bulk scheduler: 3-class strict priority `P0 > P1 > P2` with a 5 % minimum
//! bandwidth floor for lower classes and per-class multi-flow Deficit Round Robin
//! (quantum `P0` 256 KiB / `P1` 128 KiB / `P2` 64 KiB; RUST_CORE_SPEC §3.3.1).

use crate::Dscp;
use std::collections::VecDeque;

/// Bulk priority class.
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum BulkPriority {
    /// Interactive: drag in progress, immediate paste.
    P0 = 0,
    /// Foreground user transfer.
    P1 = 1,
    /// Background prefetch.
    P2 = 2,
}

impl BulkPriority {
    /// All classes in strict priority order.
    pub const ALL: [BulkPriority; 3] = [Self::P0, Self::P1, Self::P2];

    /// DRR quantum in bytes.
    pub const fn quantum(self) -> usize {
        match self {
            Self::P0 => 256 * 1024,
            Self::P1 => 128 * 1024,
            Self::P2 => 64 * 1024,
        }
    }

    /// DSCP marking for the class (`P0 AF41` / `P1 CS0` / `P2 CS1`).
    pub const fn dscp(self) -> Dscp {
        match self {
            Self::P0 => Dscp::Af41,
            Self::P1 => Dscp::Cs0,
            Self::P2 => Dscp::Cs1,
        }
    }

    const fn idx(self) -> usize {
        self as usize
    }
}

/// Minimum share (percent) guaranteed to each lower class while it has backlog.
pub const MIN_LOWER_CLASS_SHARE_PCT: u64 = 5;

/// One schedulable bulk frame.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BulkFrame {
    pub priority: BulkPriority,
    /// Logical flow (file stream) inside the class.
    pub flow: u32,
    pub data: Vec<u8>,
}

#[derive(Debug)]
struct Flow {
    id: u32,
    queue: VecDeque<Vec<u8>>,
    deficit: usize,
    /// Quantum already granted for the current turn.
    visited: bool,
}

#[derive(Debug, Default)]
struct Class {
    active: VecDeque<Flow>,
    queued_bytes: usize,
}

impl Class {
    fn is_empty(&self) -> bool {
        self.active.is_empty()
    }

    fn pop(&mut self, quantum: usize) -> Option<(u32, Vec<u8>)> {
        loop {
            let mut flow = self.active.pop_front()?;
            if !flow.visited {
                flow.deficit += quantum;
                flow.visited = true;
            }
            let head = flow.queue.front().map_or(0, Vec::len);
            if head <= flow.deficit {
                let data = flow.queue.pop_front().unwrap_or_default();
                flow.deficit -= data.len();
                self.queued_bytes -= data.len();
                let id = flow.id;
                if !flow.queue.is_empty() {
                    // Keep the turn while the deficit still pays for the next frame.
                    self.active.push_front(flow);
                }
                return Some((id, data));
            }
            flow.visited = false;
            self.active.push_back(flow);
        }
    }
}

/// Deficit Round Robin scheduler for bulk frames.
#[derive(Debug, Default)]
pub struct DrrScheduler {
    classes: [Class; 3],
    served: [u64; 3],
}

const HISTORY_LIMIT_BYTES: u64 = 64 * 1024 * 1024;

impl DrrScheduler {
    pub fn new() -> Self {
        Self::default()
    }

    /// Queues a frame for `(priority, flow)`.
    pub fn enqueue(&mut self, priority: BulkPriority, flow: u32, data: Vec<u8>) {
        let class = &mut self.classes[priority.idx()];
        class.queued_bytes += data.len();
        if let Some(f) = class.active.iter_mut().find(|f| f.id == flow) {
            f.queue.push_back(data);
        } else {
            class.active.push_back(Flow {
                id: flow,
                queue: VecDeque::from([data]),
                deficit: 0,
                visited: false,
            });
        }
    }

    /// Total number of queued frames.
    pub fn len(&self) -> usize {
        self.classes
            .iter()
            .map(|c| c.active.iter().map(|f| f.queue.len()).sum::<usize>())
            .sum()
    }

    /// Whether nothing is queued.
    pub fn is_empty(&self) -> bool {
        self.classes.iter().all(Class::is_empty)
    }

    /// Queued bytes in `priority`.
    pub fn queued_bytes(&self, priority: BulkPriority) -> usize {
        self.classes[priority.idx()].queued_bytes
    }

    /// Bytes served per class since the (periodically halved) accounting window began.
    pub fn served_bytes(&self, priority: BulkPriority) -> u64 {
        self.served[priority.idx()]
    }

    /// Drops all queued frames of `flow` (e.g. transfer cancelled); returns frames removed.
    pub fn cancel_flow(&mut self, flow: u32) -> usize {
        let mut removed = 0;
        for class in &mut self.classes {
            let mut bytes = 0;
            class.active.retain(|f| {
                if f.id == flow {
                    removed += f.queue.len();
                    bytes += f.queue.iter().map(Vec::len).sum::<usize>();
                    false
                } else {
                    true
                }
            });
            class.queued_bytes -= bytes;
        }
        removed
    }

    fn pick_class(&self) -> Option<usize> {
        let first = self.classes.iter().position(|c| !c.is_empty())?;
        let total: u64 = self.served.iter().sum();
        // Lower classes with backlog that fell below their floor preempt strict priority.
        for c in (first + 1)..3 {
            if !self.classes[c].is_empty()
                && self.served[c] * 100 < MIN_LOWER_CLASS_SHARE_PCT * total
            {
                return Some(c);
            }
        }
        Some(first)
    }

    /// Pops the next frame to put on the wire.
    pub fn dequeue(&mut self) -> Option<BulkFrame> {
        let c = self.pick_class()?;
        let priority = BulkPriority::ALL[c];
        let (flow, data) = self.classes[c].pop(priority.quantum())?;
        self.served[c] += data.len() as u64;
        if self.served.iter().sum::<u64>() > HISTORY_LIMIT_BYTES {
            for s in &mut self.served {
                *s /= 2;
            }
        }
        Some(BulkFrame {
            priority,
            flow,
            data,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashMap;

    fn fill(s: &mut DrrScheduler, p: BulkPriority, flow: u32, n: usize, size: usize) {
        for _ in 0..n {
            s.enqueue(p, flow, vec![flow as u8; size]);
        }
    }

    #[test]
    fn strict_priority_order_when_floor_not_reached() {
        let mut s = DrrScheduler::new();
        fill(&mut s, BulkPriority::P2, 3, 2, 10);
        fill(&mut s, BulkPriority::P1, 2, 2, 10);
        fill(&mut s, BulkPriority::P0, 1, 2, 10);
        let order: Vec<BulkPriority> =
            std::iter::from_fn(|| s.dequeue().map(|f| f.priority)).collect();
        // P0 first; floor lets a lower class in only once total traffic exists.
        assert_eq!(order[0], BulkPriority::P0);
        assert_eq!(order.len(), 6);
        let p0_last = order.iter().rposition(|p| *p == BulkPriority::P0).unwrap();
        let p2_first = order.iter().position(|p| *p == BulkPriority::P2).unwrap();
        assert!(p0_last < p2_first + 3);
        assert!(s.is_empty());
    }

    #[test]
    fn p0_dominates_but_lower_classes_keep_five_percent() {
        let mut s = DrrScheduler::new();
        fill(&mut s, BulkPriority::P0, 1, 4000, 1000);
        fill(&mut s, BulkPriority::P1, 2, 4000, 1000);
        fill(&mut s, BulkPriority::P2, 3, 4000, 1000);
        let mut bytes = [0usize; 3];
        for _ in 0..2000 {
            let f = s.dequeue().unwrap();
            bytes[f.priority as usize] += f.data.len();
        }
        let total: usize = bytes.iter().sum();
        let share = |i: usize| bytes[i] as f64 * 100.0 / total as f64;
        assert!(share(0) > 85.0, "P0 share {}", share(0));
        assert!(share(1) >= 4.5, "P1 share {}", share(1));
        assert!(share(2) >= 4.5, "P2 share {}", share(2));
        assert!(share(1) < 8.0 && share(2) < 8.0);
    }

    #[test]
    fn lower_class_gets_everything_when_higher_idle() {
        let mut s = DrrScheduler::new();
        fill(&mut s, BulkPriority::P2, 9, 5, 100);
        for _ in 0..5 {
            assert_eq!(s.dequeue().unwrap().priority, BulkPriority::P2);
        }
        assert!(s.dequeue().is_none());
    }

    #[test]
    fn equal_flows_in_class_share_bytes_fairly() {
        let mut s = DrrScheduler::new();
        for flow in [1u32, 2, 3] {
            fill(&mut s, BulkPriority::P1, flow, 400, 16 * 1024);
        }
        let mut per: HashMap<u32, usize> = HashMap::new();
        for _ in 0..600 {
            let f = s.dequeue().unwrap();
            *per.entry(f.flow).or_default() += f.data.len();
        }
        let max = *per.values().max().unwrap();
        let min = *per.values().min().unwrap();
        assert!(max - min <= 2 * BulkPriority::P1.quantum(), "{per:?}");
    }

    #[test]
    fn drr_is_byte_fair_across_different_frame_sizes() {
        let mut s = DrrScheduler::new();
        // flow 1: 64 KiB frames, flow 2: 1 KiB frames. Same backlog in bytes.
        fill(&mut s, BulkPriority::P1, 1, 200, 64 * 1024);
        fill(&mut s, BulkPriority::P1, 2, 200 * 64, 1024);
        let mut per: HashMap<u32, usize> = HashMap::new();
        let mut sent = 0usize;
        while sent < 100 * 64 * 1024 {
            let f = s.dequeue().unwrap();
            sent += f.data.len();
            *per.entry(f.flow).or_default() += f.data.len();
        }
        let a = per[&1] as i64;
        let b = per[&2] as i64;
        assert!(
            (a - b).abs() <= 2 * BulkPriority::P1.quantum() as i64,
            "{a} vs {b}"
        );
    }

    #[test]
    fn frame_larger_than_quantum_eventually_sent() {
        let mut s = DrrScheduler::new();
        s.enqueue(BulkPriority::P2, 1, vec![0u8; 300 * 1024]);
        s.enqueue(BulkPriority::P2, 2, vec![0u8; 10]);
        let a = s.dequeue().unwrap();
        let b = s.dequeue().unwrap();
        assert_eq!(
            (a.flow, b.flow),
            (2, 1),
            "small flow is not blocked behind jumbo"
        );
        assert_eq!(b.data.len(), 300 * 1024);
    }

    #[test]
    fn per_flow_order_is_preserved() {
        let mut s = DrrScheduler::new();
        for i in 0u8..10 {
            s.enqueue(BulkPriority::P1, 1, vec![i; 5]);
            s.enqueue(BulkPriority::P1, 2, vec![100 + i; 5]);
        }
        let mut last: HashMap<u32, u8> = HashMap::new();
        while let Some(f) = s.dequeue() {
            let tag = f.data[0] % 100;
            if let Some(prev) = last.insert(f.flow, tag) {
                assert!(tag > prev);
            }
        }
    }

    #[test]
    fn accounting_and_cancel() {
        let mut s = DrrScheduler::new();
        fill(&mut s, BulkPriority::P1, 7, 3, 100);
        fill(&mut s, BulkPriority::P2, 7, 2, 50);
        fill(&mut s, BulkPriority::P2, 8, 1, 50);
        assert_eq!(s.queued_bytes(BulkPriority::P1), 300);
        assert_eq!(s.queued_bytes(BulkPriority::P2), 150);
        assert_eq!(s.cancel_flow(7), 5);
        assert_eq!(s.queued_bytes(BulkPriority::P1), 0);
        assert_eq!(s.queued_bytes(BulkPriority::P2), 50);
        assert_eq!(s.len(), 1);
        let f = s.dequeue().unwrap();
        assert_eq!((f.flow, f.priority), (8, BulkPriority::P2));
        assert_eq!(s.served_bytes(BulkPriority::P2), 50);
        assert_eq!(BulkPriority::P0.dscp(), Dscp::Af41);
        assert_eq!(BulkPriority::P2.dscp(), Dscp::Cs1);
    }
}
