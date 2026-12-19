//! Cache-line-isolated lock-free SPSC audio ring buffer (RUST_CORE_SPEC §5.6.1).
//!
//! Audited `unsafe` in this crate is strictly confined to this module.

#![allow(unsafe_code)]

use core::mem::{align_of, offset_of, size_of};
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};

/// Single timestamp anchor associating a ring write frame cursor with unified clock metadata.
/// Strictly 32 bytes (2 anchors fill one 64-byte cache line).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct TimestampedRingAnchor {
    /// Monotonically increasing frame cursor corresponding to the first frame of this anchor.
    pub frame_cursor: u64,
    /// Unified capture timestamp `T_cap_unified` in microseconds (or local mono us in Solo mode).
    pub unified_capture_ts_us: i64,
    /// Active sync group playout delay budget `D_group` in microseconds (`0` = Solo mode).
    pub group_playout_delay_us: u32,
    /// Packed `sync_epoch (hi16) | sync_flags (mid8) | clk_epoch_low8 (lo8)`.
    pub sync_epoch_and_flags: u32,
    /// Local monotonic ingest timestamp in microseconds.
    pub local_ingest_mono_us: i64,
}

const _: () = assert!(size_of::<TimestampedRingAnchor>() == 32);
const _: () = assert!(align_of::<TimestampedRingAnchor>() == 8);

/// Cache-line-aligned lock-free SPSC audio ring header (3 x 64 B = 192 B, align 64).
///
/// Cache Line 0 (`0..64`): immutable metadata.
/// Cache Line 1 (`64..128`): producer-owned cursors and counters.
/// Cache Line 2 (`128..192`): consumer-owned cursors and counters.
#[repr(C, align(64))]
pub struct MdSpscAudioRing {
    // --- Cache Line 0: Read-only metadata (immutable after creation) ---
    pub capacity_frames: u32,
    pub frame_mask: u32,
    pub channels: u32,
    pub sample_rate_hz: u32,
    pub anchor_capacity: u32,
    pub anchor_mask: u32,
    pub samples_ptr: *mut f32,
    pub anchors_ptr: *mut TimestampedRingAnchor,
    pub _pad_meta: [u8; 24],

    // --- Cache Line 1: Producer-owned write cursors ---
    pub write_frame_cursor: AtomicU64,
    pub write_anchor_cursor: AtomicU64,
    pub producer_overrun_drops: AtomicU64,
    pub producer_late_drops: AtomicU64,
    pub _pad_prod: [u8; 32],

    // --- Cache Line 2: Consumer-owned read cursors ---
    pub read_frame_cursor: AtomicU64,
    pub read_anchor_cursor: AtomicU64,
    pub consumer_underruns: AtomicU64,
    pub last_phase_error_us: AtomicU32,
    pub _pad_cons: [u8; 36],
}

#[cfg(target_pointer_width = "64")]
const _: () = {
    assert!(size_of::<MdSpscAudioRing>() == 192);
    assert!(align_of::<MdSpscAudioRing>() == 64);
    assert!(offset_of!(MdSpscAudioRing, write_frame_cursor) == 64);
    assert!(offset_of!(MdSpscAudioRing, read_frame_cursor) == 128);
};

// SAFETY: `MdSpscAudioRing` enforces strict single-producer single-consumer (SPSC)
// invariants: the producer only writes unused slots in `[write, read + capacity)` and
// publishes cursors with `Release`; the consumer reads cursors with `Acquire` and only
// reads committed regions. Cursors reside on distinct 64-byte cache lines.
unsafe impl Send for MdSpscAudioRing {}
// SAFETY: Same SPSC invariant as `Send` above; concurrent access is limited to one
// producer thread and one consumer thread synchronized via Acquire/Release atomics.
unsafe impl Sync for MdSpscAudioRing {}

impl MdSpscAudioRing {
    /// RT-safe producer push of interleaved `f32` frames with an optional timestamp anchor.
    ///
    /// # Safety
    /// - Must only be called from the single designated producer thread.
    /// - `interleaved` must be valid for reads of `frames * self.channels` `f32` elements.
    /// - `self.samples_ptr` and `self.anchors_ptr` must point to valid backing buffers of
    ///   size `capacity_frames * channels` and `anchor_capacity` respectively.
    #[inline]
    pub unsafe fn push_interleaved_with_anchor(
        &self,
        interleaved: *const f32,
        frames: u32,
        anchor: TimestampedRingAnchor,
    ) -> u32 {
        if interleaved.is_null() || frames == 0 || self.samples_ptr.is_null() {
            return 0;
        }
        let w = self.write_frame_cursor.load(Ordering::Relaxed);
        let r = self.read_frame_cursor.load(Ordering::Acquire);
        let used = w.wrapping_sub(r) as u32;
        let free = self.capacity_frames.saturating_sub(used);
        if free < frames {
            self.producer_overrun_drops.fetch_add(1, Ordering::Relaxed);
            return 0;
        }

        let ch = self.channels as usize;
        let start = (w as u32 & self.frame_mask) as usize;
        let first_part = (self.capacity_frames as usize - start).min(frames as usize);

        // SAFETY: `free >= frames` guarantees `[start, start + first_part)` is disjoint from
        // the consumer's readable range and within `samples_ptr` capacity.
        core::ptr::copy_nonoverlapping(
            interleaved,
            self.samples_ptr.add(start * ch),
            first_part * ch,
        );

        let remain = frames as usize - first_part;
        if remain > 0 {
            // SAFETY: Wrap-around region `[0, remain)` is also within `free >= frames`.
            core::ptr::copy_nonoverlapping(
                interleaved.add(first_part * ch),
                self.samples_ptr,
                remain * ch,
            );
        }

        if !self.anchors_ptr.is_null() && self.anchor_capacity > 0 {
            let aw = self.write_anchor_cursor.load(Ordering::Relaxed);
            let ar = self.read_anchor_cursor.load(Ordering::Acquire);
            if aw.wrapping_sub(ar) < u64::from(self.anchor_capacity) {
                let mut tagged = anchor;
                tagged.frame_cursor = w;
                // SAFETY: `aw - ar < anchor_capacity` guarantees this anchor slot is free
                // and cannot be concurrently read by the consumer until `write_anchor_cursor`
                // is published with `Release`.
                *self.anchors_ptr.add((aw as u32 & self.anchor_mask) as usize) = tagged;
                self.write_anchor_cursor
                    .store(aw.wrapping_add(1), Ordering::Release);
            }
        }

        self.write_frame_cursor
            .store(w.wrapping_add(u64::from(frames)), Ordering::Release);
        frames
    }

    /// RT-safe consumer pop of up to `frames` interleaved `f32` frames.
    ///
    /// # Safety
    /// - Must only be called from the single designated consumer thread.
    /// - `out_interleaved` must be valid for writes of `frames * self.channels` `f32` elements.
    #[inline]
    pub unsafe fn pop_interleaved(&self, out_interleaved: *mut f32, frames: u32) -> u32 {
        if out_interleaved.is_null() || frames == 0 || self.samples_ptr.is_null() {
            return 0;
        }
        let r = self.read_frame_cursor.load(Ordering::Relaxed);
        let w = self.write_frame_cursor.load(Ordering::Acquire);
        let avail = w.wrapping_sub(r) as u32;
        let to_read = avail.min(frames);
        if to_read == 0 {
            self.consumer_underruns.fetch_add(1, Ordering::Relaxed);
            return 0;
        }

        let ch = self.channels as usize;
        let start = (r as u32 & self.frame_mask) as usize;
        let first_part = (self.capacity_frames as usize - start).min(to_read as usize);

        // SAFETY: `to_read <= avail` ensures `[start, start + first_part)` was published
        // by the producer prior to the `Acquire` load of `write_frame_cursor`.
        core::ptr::copy_nonoverlapping(
            self.samples_ptr.add(start * ch),
            out_interleaved,
            first_part * ch,
        );

        let remain = to_read as usize - first_part;
        if remain > 0 {
            // SAFETY: Wrap-around region `[0, remain)` is within the committed range.
            core::ptr::copy_nonoverlapping(
                self.samples_ptr,
                out_interleaved.add(first_part * ch),
                remain * ch,
            );
        }

        let new_r = r.wrapping_add(u64::from(to_read));
        self.read_frame_cursor.store(new_r, Ordering::Release);
        to_read
    }

    /// Returns currently buffered frame count.
    #[inline]
    pub fn available_frames(&self) -> u32 {
        let w = self.write_frame_cursor.load(Ordering::Acquire);
        let r = self.read_frame_cursor.load(Ordering::Acquire);
        w.wrapping_sub(r) as u32
    }
}

/// Safe owning container for a heap-backed `MdSpscAudioRing` with stable backing buffers.
pub struct OwnedSpscAudioRing {
    header: Box<MdSpscAudioRing>,
    _samples: Box<[f32]>,
    _anchors: Box<[TimestampedRingAnchor]>,
}

impl OwnedSpscAudioRing {
    /// Allocates a new power-of-two capacity SPSC audio ring.
    pub fn new(capacity_frames: u32, channels: u32, sample_rate_hz: u32, anchor_capacity: u32) -> Self {
        assert!(capacity_frames.is_power_of_two(), "capacity_frames must be power of two");
        assert!(anchor_capacity.is_power_of_two(), "anchor_capacity must be power of two");
        assert!(channels == 1 || channels == 2, "channels must be 1 or 2");

        let mut samples = vec![0.0f32; (capacity_frames as usize) * (channels as usize)].into_boxed_slice();
        let mut anchors = vec![TimestampedRingAnchor::default(); anchor_capacity as usize].into_boxed_slice();
        let samples_ptr = samples.as_mut_ptr();
        let anchors_ptr = anchors.as_mut_ptr();

        let header = Box::new(MdSpscAudioRing {
            capacity_frames,
            frame_mask: capacity_frames - 1,
            channels,
            sample_rate_hz,
            anchor_capacity,
            anchor_mask: anchor_capacity - 1,
            samples_ptr,
            anchors_ptr,
            _pad_meta: [0; 24],
            write_frame_cursor: AtomicU64::new(0),
            write_anchor_cursor: AtomicU64::new(0),
            producer_overrun_drops: AtomicU64::new(0),
            producer_late_drops: AtomicU64::new(0),
            _pad_prod: [0; 32],
            read_frame_cursor: AtomicU64::new(0),
            read_anchor_cursor: AtomicU64::new(0),
            consumer_underruns: AtomicU64::new(0),
            last_phase_error_us: AtomicU32::new(0),
            _pad_cons: [0; 36],
        });

        Self {
            header,
            _samples: samples,
            _anchors: anchors,
        }
    }

    #[inline]
    pub fn header(&self) -> &MdSpscAudioRing {
        &self.header
    }

    #[inline]
    pub fn header_ptr(&self) -> *const MdSpscAudioRing {
        &*self.header as *const MdSpscAudioRing
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cache_line_layout_and_alignment_verified() {
        assert_eq!(size_of::<TimestampedRingAnchor>(), 32);
        assert_eq!(size_of::<MdSpscAudioRing>(), 192);
        assert_eq!(align_of::<MdSpscAudioRing>(), 64);
        assert_eq!(offset_of!(MdSpscAudioRing, write_frame_cursor), 64);
        assert_eq!(offset_of!(MdSpscAudioRing, read_frame_cursor), 128);

        let ring = OwnedSpscAudioRing::new(1024, 2, 48_000, 64);
        let addr = ring.header_ptr() as usize;
        assert_eq!(addr % 64, 0, "ring header must be 64-byte aligned");
    }

    #[test]
    fn push_and_pop_wraparound_without_corruption() {
        let ring = OwnedSpscAudioRing::new(8, 2, 48_000, 4);
        let hdr = ring.header();
        let input = [0.25f32, -0.25, 0.5, -0.5, 0.75, -0.75, 1.0, -1.0, 0.1, -0.1, 0.2, -0.2];
        let anchor = TimestampedRingAnchor {
            frame_cursor: 0,
            unified_capture_ts_us: 1_700_000_000,
            group_playout_delay_us: 42_000,
            sync_epoch_and_flags: 0x0001_1101,
            local_ingest_mono_us: 123_456,
        };

        // SAFETY: Single-threaded test acts as sole producer and consumer sequentially.
        let pushed = unsafe { hdr.push_interleaved_with_anchor(input.as_ptr(), 6, anchor) };
        assert_eq!(pushed, 6);
        assert_eq!(hdr.available_frames(), 6);

        let mut out = [0.0f32; 8];
        // SAFETY: Output buffer has 4 stereo frames = 8 f32 elements.
        let popped = unsafe { hdr.pop_interleaved(out.as_mut_ptr(), 4) };
        assert_eq!(popped, 4);
        assert_eq!(&out[..8], &input[..8]);

        // Push 5 more frames to force wrap-around across boundary 8.
        let input2 = [0.3f32; 10];
        // SAFETY: Single-threaded producer, 5 stereo frames = 10 f32 elements.
        let pushed2 = unsafe { hdr.push_interleaved_with_anchor(input2.as_ptr(), 5, anchor) };
        assert_eq!(pushed2, 5);
        assert_eq!(hdr.available_frames(), 7);

        // Overrun check: requesting 4 more when only 1 slot free fails cleanly.
        // SAFETY: Single-threaded producer.
        let overrun = unsafe { hdr.push_interleaved_with_anchor(input2.as_ptr(), 4, anchor) };
        assert_eq!(overrun, 0);
        assert_eq!(hdr.producer_overrun_drops.load(Ordering::Relaxed), 1);
    }
}
