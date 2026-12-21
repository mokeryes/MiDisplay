use midisplay_runtime::native_state as state;

/// State and event values are documented in ABI_NOTES. Zero rejects the event.
#[no_mangle]
pub extern "C" fn md_transfer_step(current: u8, event: u8) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| state::transfer(current, event)))
        .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_precedence(
    a: i64,
    b: i64,
    seq_a: u32,
    seq_b: u32,
    epsilon: i64,
    same: u8,
    priority: u8,
) -> i32 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::precedence(a, b, seq_a, seq_b, epsilon, same != 0, priority != 0) as i32
    }))
    .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_effective_time(ts: i64, epsilon: i64, priority: u8) -> i64 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if priority != 0 {
            ts.saturating_sub(epsilon.max(0))
        } else {
            ts
        }
    }))
    .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_idle(now: i64, last: i64, buttons: u8) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::idle(now, last, buttons).into()
    }))
    .unwrap_or(0)
}
/// 0 ignore idle, 1 acquire, 2 renew, 3 preempt, 4 swallow, 5 swallow and reconcile.
#[no_mangle]
pub extern "C" fn md_kvm_lease(
    now: i64,
    last: i64,
    acquired: i64,
    race: i64,
    buttons: u8,
    occupied: u8,
    same: u8,
    physical: u8,
    before: u8,
) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::lease(
            now,
            last,
            acquired,
            race,
            buttons,
            occupied != 0,
            same != 0,
            physical != 0,
            before != 0,
        )
    }))
    .unwrap_or(0)
}

#[no_mangle]
pub extern "C" fn md_kvm_race_us(rtt: i64) -> i64 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| state::race(rtt))).unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_hold_us(rtt: i64) -> i64 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| state::hold(rtt))).unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_source_active(now: i64, last: i64) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::active(now, last).into()
    }))
    .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_kvm_ready(
    now: i64,
    enqueued: i64,
    rtt: i64,
    depth: usize,
    overtaken: u8,
) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::ready(now, enqueued, rtt, depth, overtaken != 0).into()
    }))
    .unwrap_or(0)
}
/// Bit 0: resulting OS state. Bit 1: inject edge.
#[no_mangle]
pub extern "C" fn md_kvm_key(usage: u16, down: u8, other: u8, in_os: u8, native: u8) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::key(usage, down != 0, other != 0, in_os != 0, native != 0)
    }))
    .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_transfer_validate_end(
    done: u64,
    files: i64,
    end: u64,
    end_files: i64,
    manifest: u64,
    manifest_files: i64,
    finalized: u8,
) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        state::validate_end(
            done,
            files,
            end,
            end_files,
            manifest,
            manifest_files,
            finalized != 0,
        )
        .into()
    }))
    .unwrap_or(0)
}
#[no_mangle]
pub extern "C" fn md_transfer_accept_chunk(done: u64, len: u64, size: u64) -> u8 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        done.checked_add(len).is_some_and(|n| n <= size).into()
    }))
    .unwrap_or(0)
}
