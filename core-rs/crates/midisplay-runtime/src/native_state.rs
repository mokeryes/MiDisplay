//! Pure transitions for native transports. Callers serialize per session and
//! retain the returned value alongside their platform resources.
use std::cmp::Ordering;

pub const ACTIVE: u8 = 1;
pub const COMPLETE: u8 = 2;
pub const FAILED: u8 = 3;
pub const CANCELLED: u8 = 4;
pub const PAUSED: u8 = 5;
pub const PREPARING: u8 = 6;
pub const AWAIT_ACK: u8 = 7;
pub const PAUSED_PREPARING: u8 = 8;
pub const PAUSED_ACK: u8 = 9;

/// Events: open sender, complete receive, fail, cancel, pause, open receiver,
/// end sent, resume, manifest received, acknowledged. Zero means rejected.
pub fn transfer(state: u8, event: u8) -> u8 {
    match (state, event) {
        (0, 1) => ACTIVE,
        (0, 6) => PREPARING,
        (ACTIVE, 5) => PAUSED,
        (PREPARING, 5) => PAUSED_PREPARING,
        (AWAIT_ACK, 5) => PAUSED_ACK,
        (PAUSED, 8) => ACTIVE,
        (PAUSED_PREPARING, 8) => PREPARING,
        (PAUSED_ACK, 8) => AWAIT_ACK,
        (PREPARING | ACTIVE, 9) => ACTIVE,
        (PAUSED_PREPARING | PAUSED, 9) => PAUSED,
        (ACTIVE, 7) => AWAIT_ACK,
        (PAUSED, 7) => PAUSED_ACK,
        (AWAIT_ACK | PAUSED_ACK, 10) => COMPLETE,
        (ACTIVE | PAUSED, 2) => COMPLETE,
        (ACTIVE | PAUSED..=PAUSED_ACK, FAILED | CANCELLED) => event,
        _ => 0,
    }
}

pub fn precedence(
    a: i64,
    b: i64,
    seq_a: u32,
    seq_b: u32,
    epsilon: i64,
    same: bool,
    priority: bool,
) -> Ordering {
    if same {
        seq_a.cmp(&seq_b).then(a.cmp(&b))
    } else if a.abs_diff(b) > epsilon.max(0) as u64 {
        a.cmp(&b)
    } else if priority {
        Ordering::Less
    } else {
        Ordering::Greater
    }
}
pub fn idle(now: i64, last: i64, buttons: u8) -> bool {
    buttons == 0 && now.saturating_sub(last) >= 150_000
}
/// 0 ignore idle, 1 acquire, 2 renew, 3 preempt, 4 swallow, 5 swallow + reconcile.
#[allow(clippy::too_many_arguments)]
pub fn lease(
    now: i64,
    last: i64,
    acquired: i64,
    race: i64,
    buttons: u8,
    occupied: bool,
    same: bool,
    physical: bool,
    before: bool,
) -> u8 {
    if !occupied || idle(now, last, buttons) {
        return u8::from(physical);
    }
    if same {
        return 2;
    }
    if !physical || now < acquired || now.saturating_sub(acquired) > race.max(0) {
        return 4;
    }
    if before {
        3
    } else {
        5
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn pause_preserves_stage_and_terminal_is_absorbing() {
        for (events, end) in [
            (&[6, 5, 9, 8, 2][..], COMPLETE),
            (&[1, 5, 7, 8, 10], COMPLETE),
            (&[1, 7, 5, 3], FAILED),
            (&[6, 5, 4], CANCELLED),
        ] {
            let state = events.iter().fold(0, |s, &e| {
                let n = transfer(s, e);
                assert_ne!(n, 0);
                n
            });
            assert_eq!(state, end);
            for event in 0..=10 {
                assert_eq!(transfer(state, event), 0)
            }
        }
        assert_eq!(transfer(ACTIVE, 10), 0);
        assert_eq!(transfer(PREPARING, 2), 0);
    }
    #[test]
    fn lease_boundaries() {
        assert_eq!(lease(6000, 0, 0, 6000, 1, true, false, true, true), 3);
        assert_eq!(lease(6001, 0, 0, 6000, 1, true, false, true, true), 4);
        assert_eq!(lease(150000, 0, 0, 6000, 1, true, false, true, true), 4);
        assert_eq!(lease(150000, 0, 0, 6000, 0, true, false, true, false), 1);
        assert_eq!(
            precedence(i64::MIN, i64::MAX, 1, 0, i64::MAX, false, false),
            Ordering::Less
        );
    }
}

use midisplay_synergy::kvm::{keyboard, MotionLeaseArbiter};
pub fn race(rtt: i64) -> i64 {
    MotionLeaseArbiter::race_window_us(rtt)
}
pub fn hold(rtt: i64) -> i64 {
    keyboard::UnifiedKeyMergeQueue::hold_window_us(rtt)
}
pub fn active(now: i64, last: i64) -> bool {
    (0..=keyboard::CO_ACTIVE_WINDOW_US).contains(&now.saturating_sub(last))
}
pub fn ready(now: i64, enqueued: i64, rtt: i64, depth: usize, overtaken: bool) -> bool {
    overtaken || depth > keyboard::MAX_QUEUE_DEPTH || now.saturating_sub(enqueued) >= hold(rtt)
}
/// Bit 0: resulting OS state. Bit 1: inject the edge (unless already delivered natively).
pub fn key(usage: u16, down: bool, other: bool, in_os: bool, native: bool) -> u8 {
    let modifier = keyboard::is_hid_modifier(midisplay_synergy::HidUsage(usage));
    let held = down || (other && in_os);
    let emit = !native
        && if down {
            !modifier || !in_os
        } else {
            !other && in_os
        };
    u8::from(held) | (u8::from(emit) << 1)
}

pub fn validate_end(
    done: u64,
    files: i64,
    end: u64,
    end_files: i64,
    manifest: u64,
    manifest_files: i64,
    finalized: bool,
) -> bool {
    files >= 0
        && done == end
        && files == end_files
        && (!finalized || (manifest == end && manifest_files == files))
}
