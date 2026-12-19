#![forbid(unsafe_code)]

//! Deterministic in-memory multi-node simulation harness (dev-only, Phase 0 skeleton).

use midisplay_clock::{ClockSourceId, HwEventTimestamp, MonotonicClockSource};
use std::sync::atomic::{AtomicI64, Ordering};

/// Deterministic virtual monotonic clock with controllable offset and skew.
pub struct VirtualClock {
    now_us: AtomicI64,
}

impl VirtualClock {
    pub fn new(initial_us: i64) -> Self {
        Self {
            now_us: AtomicI64::new(initial_us),
        }
    }

    pub fn advance_us(&self, delta_us: i64) -> i64 {
        self.now_us.fetch_add(delta_us, Ordering::SeqCst) + delta_us
    }

    pub fn set_us(&self, absolute_us: i64) {
        self.now_us.store(absolute_us, Ordering::SeqCst);
    }
}

impl MonotonicClockSource for VirtualClock {
    fn now_us(&self) -> i64 {
        self.now_us.load(Ordering::SeqCst)
    }

    fn source_id(&self) -> ClockSourceId {
        ClockSourceId::Virtual
    }

    fn resolution_ns(&self) -> u32 {
        1_000
    }

    fn counts_suspend(&self) -> bool {
        true
    }

    fn hw_event_to_mono_us(&self, _hw: HwEventTimestamp, now_us: i64) -> i64 {
        now_us
    }
}
