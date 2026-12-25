use midisplay_runtime::MediaChannel;

pub struct MdMediaSession(MediaChannel);

// Never reuse a packet number if a capture ring is recreated under the same
// hello. The packet number is assigned once before per-recipient fanout.
static NEXT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(1);

#[no_mangle]
pub extern "C" fn md_media_next_sequence() -> u32 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        use std::sync::atomic::Ordering::Relaxed;
        NEXT.fetch_update(Relaxed, Relaxed, |n| (n < 1 << 31).then_some(n + 1))
            .unwrap_or(0)
    }))
    .unwrap_or(0)
}

/// # Safety
/// Write the 32-byte public key to a caller-owned buffer.
#[no_mangle]
pub unsafe extern "C" fn md_media_public_key(out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    std::panic::catch_unwind(|| {
        let public = MediaChannel::public_key();
        // SAFETY: caller supplies 32 writable bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(public.as_ptr(), out, 32);
        }
        0
    })
    .unwrap_or(-99)
}

/// # Safety
/// Each salt must point to 16 readable bytes, public_hex to 64 ASCII hex bytes.
/// Retain this session across
/// duplicate hellos and destroy only after the last packet operation.
#[no_mangle]
pub unsafe extern "C" fn md_media_create(
    local: *const u8,
    peer: *const u8,
    public_hex: *const u8,
    hex_len: usize,
) -> *mut MdMediaSession {
    std::panic::catch_unwind(|| {
        if local.is_null() || peer.is_null() || public_hex.is_null() || hex_len != 64 {
            return None;
        }
        // SAFETY: fixed key lengths required by the C API.
        let (a, b) = unsafe {
            (
                std::slice::from_raw_parts(local, 16),
                std::slice::from_raw_parts(peer, 16),
            )
        };
        if a == b || a == [0; 16] || b == [0; 16] {
            return None;
        }
        // SAFETY: public_hex is readable for hex_len bytes.
        let bytes = unsafe { std::slice::from_raw_parts(public_hex, hex_len) };
        Some(Box::into_raw(Box::new(MdMediaSession(MediaChannel::new(
            a, b, bytes,
        )?))))
    })
    .ok()
    .flatten()
    .unwrap_or(std::ptr::null_mut())
}

/// # Safety
/// Null or a live session returned by md_media_create, consumed exactly once.
#[no_mangle]
pub unsafe extern "C" fn md_media_destroy(session: *mut MdMediaSession) {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if !session.is_null() {
            // SAFETY: ownership transferred by the caller.
            drop(unsafe { Box::from_raw(session) });
        }
    }));
}

/// # Safety
/// Session must be live, frame exclusively writable for len bytes.
/// Pass a fresh md_media_next_sequence() for sealing, zero for opening.
/// Failure means discard the entire buffer.
#[no_mangle]
pub unsafe extern "C" fn md_media_packet(
    session: *const MdMediaSession,
    frame: *mut u8,
    len: usize,
    sequence: u32,
) -> i32 {
    std::panic::catch_unwind(|| {
        if session.is_null() || frame.is_null() || !(40..=1500).contains(&len) {
            return -1;
        }
        // SAFETY: pointer lifetimes and exclusive access required above.
        let (s, p) = unsafe { (&*session, std::slice::from_raw_parts_mut(frame, len)) };
        let ok = if sequence == 0 {
            s.0.open(p)
        } else {
            s.0.seal(p, sequence)
        };
        if ok {
            0
        } else {
            -7
        }
    })
    .unwrap_or(-99)
}

use crate::os_clock::OsMonotonicClock;
use midisplay_clock::MonotonicClockSource;
use midisplay_runtime::media_clock::{build_probe_request, MediaClock, SIZE};
use std::sync::OnceLock;

static PROBE_CLOCK: OnceLock<OsMonotonicClock> = OnceLock::new();

pub struct MdMediaClock(MediaClock, OsMonotonicClock);

/// One clock for every UDP receiver, shared across its sources, single thread only.
/// # Safety
/// id must point to a readable 36-byte canonical host UUID.
#[no_mangle]
pub unsafe extern "C" fn md_media_clock_create(
    id: *const u8,
    short_id: u32,
    os_tier: u8,
) -> *mut MdMediaClock {
    std::panic::catch_unwind(|| {
        if id.is_null() || os_tier > 3 {
            return None;
        }
        // SAFETY: caller supplies exactly 36 readable bytes.
        let name = std::str::from_utf8(unsafe { std::slice::from_raw_parts(id, 36) }).ok()?;
        Some(Box::into_raw(Box::new(MdMediaClock(
            MediaClock::new(name, short_id, os_tier)?,
            OsMonotonicClock::new(),
        ))))
    })
    .ok()
    .flatten()
    .unwrap_or(std::ptr::null_mut())
}

/// # Safety
/// Null or exclusively owned live clock, consumed exactly once.
#[no_mangle]
pub unsafe extern "C" fn md_media_clock_destroy(clock: *mut MdMediaClock) {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if !clock.is_null() {
            // SAFETY: caller relinquishes the owned box.
            drop(unsafe { Box::from_raw(clock) });
        }
    }));
}

/// Opens one authenticated M2-capable datagram. Negative: discard. Bit 0:
/// render frame, bit 1: send the 100-byte response to the datagram source.
/// # Safety
/// Session must be live, clock exclusively owned. frame (len bytes) and
/// response (100 bytes) must be writable, disjoint, and exclusive.
#[no_mangle]
pub unsafe extern "C" fn md_media_receive(
    clock: *mut MdMediaClock,
    session: *const MdMediaSession,
    frame: *mut u8,
    len: usize,
    arrival: i64,
    response: *mut u8,
) -> i32 {
    std::panic::catch_unwind(|| {
        if clock.is_null()
            || session.is_null()
            || frame.is_null()
            || response.is_null()
            || !(40..=1500).contains(&len)
        {
            return -1;
        }
        // SAFETY: non-null checked above, lifetimes, sizes and exclusivity per contract.
        let (c, s, p, out) = unsafe {
            (
                &mut *clock,
                &*session,
                std::slice::from_raw_parts_mut(frame, len),
                &mut *response.cast::<[u8; SIZE]>(),
            )
        };
        if !s.0.open(p) {
            return -7;
        }
        let Some(flags) = c.0.receive(p, arrival, c.1.now_us().max(arrival), out) else {
            return -2;
        };
        if flags & 2 != 0 && !s.0.seal_probe(out) {
            return -3;
        }
        i32::from(flags)
    })
    .unwrap_or(-99)
}

/// Builds and seals a 100-byte MDA2 0xfe kind=1 active probe/NAT-punch datagram.
/// Thread-safe: borrows only `&MdMediaSession` and allocates from the dedicated
/// 0xfe probe sequence domain without touching audio sequences or `MdMediaClock`.
/// Returns 0 on success (100 bytes written to `out_frame_100`), negative on error:
/// -1 invalid argument (null pointer, invalid 36-byte UUID, short_id == 0, os_tier > 3),
/// -3 failed to seal probe, -99 panic.
/// # Safety
/// `session` must be live, `local_host_id` must point to 36 readable ASCII UUID bytes,
/// and `out_frame_100` must point to 100 exclusively writable bytes.
#[no_mangle]
pub unsafe extern "C" fn md_media_make_probe(
    session: *const MdMediaSession,
    local_host_id: *const u8,
    local_short_id: u32,
    os_tier: u8,
    out_frame_100: *mut u8,
) -> i32 {
    std::panic::catch_unwind(|| {
        if session.is_null()
            || local_host_id.is_null()
            || out_frame_100.is_null()
            || os_tier > 3
        {
            return -1;
        }
        // SAFETY: non-null checked above; caller supplies live session, 36 readable bytes,
        // and 100 exclusively writable bytes.
        let (s, id_bytes, out) = unsafe {
            (
                &*session,
                std::slice::from_raw_parts(local_host_id, 36),
                &mut *out_frame_100.cast::<[u8; SIZE]>(),
            )
        };
        let Ok(host_id) = std::str::from_utf8(id_bytes) else {
            return -1;
        };
        let t1_us = PROBE_CLOCK.get_or_init(OsMonotonicClock::new).now_us();
        if !build_probe_request(host_id, local_short_id, os_tier, t1_us, out) {
            return -1;
        }
        if !s.0.seal_probe(out) {
            return -3;
        }
        0
    })
    .unwrap_or(-99)
}
