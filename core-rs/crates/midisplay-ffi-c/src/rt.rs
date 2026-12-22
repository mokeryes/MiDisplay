//! Audited `unsafe` glue for the lock-free RT audio hot path (L4).
//!
//! The safe, allocation-free render engine lives in `midisplay_runtime::audio_rt`
//! (`RtRenderState`). This module only adds the three things that need `unsafe`:
//!
//! 1. [`RingConsumer`] / [`RingProducer`]: thin adapters turning a raw
//!    `*const MdSpscAudioRing` into the safe `PcmChunkSource` / `PcmChunkSink` traits
//!    (anchor-aware chunking on top of `pop_interleaved` / `push_interleaved_with_anchor`).
//! 2. [`RtEndpointSlot`]: a single-consumer slot holding an `UnsafeCell<Option<RtSlotData>>`
//!    guarded by a publication flag (`ready`) and an exclusive re-entrancy flag (`busy`,
//!    CAS-based `try_enter_rt`). The RT render callback never blocks: if the slot is busy
//!    (re-entrant / concurrent call) it silently emits silence.
//! 3. [`RtRenderSlots`]: the fixed `MAX_AUDIO_ENDPOINTS` (16) slot array.
//!
//! RT thread iron rules honoured by the code below: no `Mutex`/`RwLock`, no heap allocation, no
//! syscalls, no logging callbacks. (`ClockReader::snapshot` is an `arc-swap` load; the first
//! call on a given thread may register that thread's debt node — a one-time cost documented
//! in `ABI_NOTES.md`.)

use core::cell::UnsafeCell;
use midisplay_clock::ClockReader;
use midisplay_runtime::{
    ChunkMeta, MdSpscAudioRing, PcmChunkSink, PcmChunkSource, RtEndpointAtomics, RtRenderState,
    TimestampedRingAnchor, MAX_AUDIO_ENDPOINTS,
};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;

/// Consumer-side view of an SPSC audio ring that understands producer push anchors.
pub struct RingConsumer {
    ring: *const MdSpscAudioRing,
}

// SAFETY: `RingConsumer` is only a raw pointer to a heap ring owned by `CoreRuntime` that
// outlives every RT slot; the SPSC discipline (single consumer) is enforced by the callers
// (`RtEndpointSlot::busy` for RT consumers, the runtime mutex for the pump consumer).
unsafe impl Send for RingConsumer {}

impl RingConsumer {
    /// Wraps a raw ring pointer.
    ///
    /// # Safety
    /// `ring` must point to a live `MdSpscAudioRing` that outlives this value, and at most one
    /// consumer at a time may use rings obtained from the same pointer.
    pub unsafe fn new(ring: *const MdSpscAudioRing) -> Self {
        Self { ring }
    }
}

impl PcmChunkSource for RingConsumer {
    #[inline]
    fn channels(&self) -> u32 {
        // SAFETY: `self.ring` is valid for the lifetime of `self` (see `RingConsumer::new`);
        // `channels` is immutable metadata.
        unsafe { (*self.ring).channels }
    }

    fn pop_chunk(&mut self, out: &mut [f32], max_frames: u32) -> Option<ChunkMeta> {
        // SAFETY: `self.ring` is valid (see `new`); we are the single consumer.
        let ring = unsafe { &*self.ring };
        let ch = ring.channels.max(1) as usize;
        let out_cap_frames = (out.len() / ch) as u32;
        // Bounded retry so a malformed anchor stream can never spin the RT thread.
        for _ in 0..4 {
            let r = ring.read_frame_cursor.load(Ordering::Relaxed);
            let w = ring.write_frame_cursor.load(Ordering::Acquire);
            let avail = w.wrapping_sub(r) as u32;
            if avail == 0 {
                return None;
            }
            let mut limit = avail.min(max_frames).min(out_cap_frames);
            if limit == 0 {
                return None;
            }
            let ar = ring.read_anchor_cursor.load(Ordering::Relaxed);
            let aw = ring.write_anchor_cursor.load(Ordering::Acquire);
            let mut anchor = None;
            let mut consume_anchor = false;
            if !ring.anchors_ptr.is_null() && ring.anchor_capacity > 0 && ar != aw {
                // SAFETY: `ar < aw` (published with Release by the producer, observed with
                // Acquire above) so slot `ar & anchor_mask` holds a fully written anchor that
                // the producer will not overwrite until we advance `read_anchor_cursor`.
                let a = unsafe {
                    *ring
                        .anchors_ptr
                        .add((ar as u32 & ring.anchor_mask) as usize)
                };
                if a.frame_cursor <= r {
                    anchor = Some(a);
                    consume_anchor = true;
                    if ar.wrapping_add(1) != aw {
                        // SAFETY: `ar + 1 < aw`, same publication argument as above.
                        let next = unsafe {
                            *ring
                                .anchors_ptr
                                .add((ar.wrapping_add(1) as u32 & ring.anchor_mask) as usize)
                        };
                        let span = next.frame_cursor.wrapping_sub(r);
                        if span == 0 {
                            // Empty chunk: drop this anchor and retry.
                            ring.read_anchor_cursor
                                .store(ar.wrapping_add(1), Ordering::Release);
                            continue;
                        }
                        limit = limit.min(span.min(u64::from(u32::MAX)) as u32);
                    }
                } else {
                    limit =
                        limit.min(a.frame_cursor.wrapping_sub(r).min(u64::from(u32::MAX)) as u32);
                }
            }
            // SAFETY: `out` is a valid exclusive slice with `>= limit * channels` floats
            // (limit <= out_cap_frames) and we are the single consumer thread.
            let popped = unsafe { ring.pop_interleaved(out.as_mut_ptr(), limit) };
            if consume_anchor {
                ring.read_anchor_cursor
                    .store(ar.wrapping_add(1), Ordering::Release);
            }
            if popped == 0 {
                return None;
            }
            return Some(ChunkMeta {
                frames: popped,
                anchor,
            });
        }
        None
    }
}

/// Producer-side view of an SPSC audio ring.
pub struct RingProducer {
    ring: *const MdSpscAudioRing,
}

// SAFETY: see `RingConsumer`; the single-producer discipline is enforced by the runtime mutex
// (pump / ingest threads) callers.
unsafe impl Send for RingProducer {}

impl RingProducer {
    /// Wraps a raw ring pointer.
    ///
    /// # Safety
    /// `ring` must point to a live `MdSpscAudioRing` that outlives this value, and at most one
    /// producer at a time may push to the same ring.
    pub unsafe fn new(ring: *const MdSpscAudioRing) -> Self {
        Self { ring }
    }
}

impl PcmChunkSink for RingProducer {
    fn push_chunk(
        &mut self,
        interleaved: &[f32],
        frames: u32,
        anchor: TimestampedRingAnchor,
    ) -> bool {
        // SAFETY: `self.ring` is valid (see `new`).
        let ring = unsafe { &*self.ring };
        if frames == 0 || interleaved.len() < (frames as usize) * (ring.channels as usize) {
            return false;
        }
        // The anchor queue must have room, otherwise the consumer would lose chunk boundaries.
        if ring.anchor_capacity > 0 {
            let aw = ring.write_anchor_cursor.load(Ordering::Relaxed);
            let ar = ring.read_anchor_cursor.load(Ordering::Acquire);
            if aw.wrapping_sub(ar) >= u64::from(ring.anchor_capacity) {
                return false;
            }
        }
        // SAFETY: `interleaved` holds `>= frames * channels` readable floats (checked above) and
        // we are the single producer of this ring.
        let pushed =
            unsafe { ring.push_interleaved_with_anchor(interleaved.as_ptr(), frames, anchor) };
        pushed == frames
    }
}

/// Everything the RT callback needs for one output endpoint (exclusively owned while `busy`).
pub struct RtSlotData {
    pub state: RtRenderState,
    pub atomics: Arc<RtEndpointAtomics>,
    pub local: RingConsumer,
    pub remote: RingConsumer,
    pub clock: ClockReader,
}

/// One lock-free single-consumer render slot.
pub struct RtEndpointSlot {
    /// Set (`Release`) once `data` is fully initialised; RT only touches `data` after an
    /// `Acquire` load observes `true`.
    ready: AtomicBool,
    /// Serialises installers (control plane) so that `data` is written at most once.
    installing: AtomicBool,
    /// Exclusive RT ownership flag (`try_enter_rt` CAS); re-entrant callers bail out silently.
    busy: AtomicBool,
    skipped_callbacks: AtomicU64,
    data: UnsafeCell<Option<RtSlotData>>,
}

// SAFETY: `data` is written exactly once by an installer holding `installing` and *before*
// `ready` is released; afterwards it is only accessed by the thread that won the `busy` CAS.
unsafe impl Sync for RtEndpointSlot {}
// SAFETY: `RtSlotData` owns `Send` state plus raw-pointer adapters whose pointees outlive it.
unsafe impl Send for RtEndpointSlot {}

impl RtEndpointSlot {
    fn new() -> Self {
        Self {
            ready: AtomicBool::new(false),
            installing: AtomicBool::new(false),
            busy: AtomicBool::new(false),
            skipped_callbacks: AtomicU64::new(0),
            data: UnsafeCell::new(None),
        }
    }

    /// `true` once the slot has been installed.
    #[inline]
    pub fn is_ready(&self) -> bool {
        self.ready.load(Ordering::Acquire)
    }

    /// RT callbacks skipped because of re-entrancy.
    #[inline]
    pub fn skipped_callbacks(&self) -> u64 {
        self.skipped_callbacks.load(Ordering::Relaxed)
    }

    /// Installs the slot data (control plane). Returns `false` if already installed (or being
    /// installed); the new data is then dropped.
    pub fn install(&self, data: RtSlotData) -> bool {
        if self
            .installing
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Relaxed)
            .is_err()
        {
            return false;
        }
        // SAFETY: We won the `installing` CAS and `ready` is still false, hence no RT thread can
        // access `data` (RT requires `ready == true`), and no other installer can run.
        unsafe {
            *self.data.get() = Some(data);
        }
        self.ready.store(true, Ordering::Release);
        true
    }

    /// Runs `f` with exclusive access to the slot data, or returns `None` if the slot is not
    /// installed or currently busy. Never blocks, never allocates.
    #[inline]
    pub fn try_enter_rt<R>(&self, f: impl FnOnce(&mut RtSlotData) -> R) -> Option<R> {
        if !self.ready.load(Ordering::Acquire) {
            return None;
        }
        if self
            .busy
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            self.skipped_callbacks.fetch_add(1, Ordering::Relaxed);
            return None;
        }
        struct Exit<'a>(&'a AtomicBool);
        impl Drop for Exit<'_> {
            fn drop(&mut self) {
                self.0.store(false, Ordering::Release);
            }
        }
        let _exit = Exit(&self.busy);
        // SAFETY: `ready == true` means `data` is initialised and never written again; winning
        // the `busy` CAS gives this thread exclusive access until `_exit` drops.
        let data = unsafe { (*self.data.get()).as_mut() }?;
        Some(f(data))
    }

    /// Attempts to immediately drain both SPSC rings and reset the RT render state if no RT
    /// callback is currently active on this slot. Returns `true` if the reset executed now;
    /// if the RT thread is busy, `pending_reset` remains set so the next RT entry resets it.
    pub fn try_reset_if_idle(&self) -> bool {
        if !self.ready.load(Ordering::Acquire) {
            return false;
        }
        if self
            .busy
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            return false;
        }
        struct Exit<'a>(&'a AtomicBool);
        impl Drop for Exit<'_> {
            fn drop(&mut self) {
                self.0.store(false, Ordering::Release);
            }
        }
        let _exit = Exit(&self.busy);
        // SAFETY: `ready == true` means `data` is initialised; winning the `busy` CAS gives
        // this thread exclusive access until `_exit` drops.
        if let Some(data) = unsafe { (*self.data.get()).as_mut() } {
            data.state.discard_ring(&mut data.local);
            data.state.discard_ring(&mut data.remote);
            data.state.reset();
            data.atomics.pending_reset.store(false, Ordering::Release);
            return true;
        }
        false
    }
}

/// Fixed-capacity (16) array of render slots, heap-allocated once per runtime.
pub struct RtRenderSlots {
    slots: Box<[RtEndpointSlot]>,
}

impl RtRenderSlots {
    /// Allocates `MAX_AUDIO_ENDPOINTS` empty slots.
    pub fn new() -> Self {
        let slots: Vec<RtEndpointSlot> = (0..MAX_AUDIO_ENDPOINTS)
            .map(|_| RtEndpointSlot::new())
            .collect();
        Self {
            slots: slots.into_boxed_slice(),
        }
    }

    /// Returns the slot for `endpoint_slot` (bounds-checked).
    #[inline]
    pub fn get(&self, endpoint_slot: u32) -> Option<&RtEndpointSlot> {
        self.slots.get(endpoint_slot as usize)
    }
}

impl Default for RtRenderSlots {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_proto::HostId;
    use midisplay_runtime::{CoreRuntime, CoreRuntimeConfig, OwnedSpscAudioRing};
    use std::panic::{catch_unwind, AssertUnwindSafe};

    fn anchor(ts: i64) -> TimestampedRingAnchor {
        TimestampedRingAnchor {
            unified_capture_ts_us: ts,
            ..TimestampedRingAnchor::default()
        }
    }

    #[test]
    fn ring_consumer_splits_chunks_at_anchor_boundaries() {
        let ring = OwnedSpscAudioRing::new(1024, 2, 48_000, 16);
        // SAFETY: Single-threaded test acts as sole producer and consumer of `ring`.
        let (mut prod, mut cons) = unsafe {
            (
                RingProducer::new(ring.header_ptr()),
                RingConsumer::new(ring.header_ptr()),
            )
        };
        let mk = |frames: usize, v: f32| vec![v; frames * 2];
        assert!(prod.push_chunk(&mk(100, 0.1), 100, anchor(1_000)));
        assert!(prod.push_chunk(&mk(50, 0.2), 50, anchor(2_000)));
        assert!(prod.push_chunk(&mk(200, 0.3), 200, anchor(3_000)));

        let mut out = vec![0.0f32; 64 * 2];
        let mut seen: Vec<(u32, Option<i64>, f32)> = Vec::new();
        while let Some(m) = cons.pop_chunk(&mut out, 64) {
            seen.push((m.frames, m.anchor.map(|a| a.unified_capture_ts_us), out[0]));
        }
        let frames: Vec<u32> = seen.iter().map(|s| s.0).collect();
        assert_eq!(frames, vec![64, 36, 50, 64, 64, 64, 8]);
        let anchors: Vec<Option<i64>> = seen.iter().map(|s| s.1).collect();
        assert_eq!(
            anchors,
            vec![
                Some(1_000),
                None,
                Some(2_000),
                Some(3_000),
                None,
                None,
                None
            ]
        );
        assert_eq!(seen[0].2, 0.1);
        assert_eq!(seen[2].2, 0.2);
        assert_eq!(seen[6].2, 0.3);
        assert!(cons.pop_chunk(&mut out, 64).is_none());
        assert_eq!(ring.header().consumer_underruns.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn ring_producer_refuses_when_anchor_queue_or_samples_full() {
        let ring = OwnedSpscAudioRing::new(64, 2, 48_000, 2);
        // SAFETY: Single-threaded test acts as sole producer of `ring`.
        let mut prod = unsafe { RingProducer::new(ring.header_ptr()) };
        let block = vec![0.0f32; 8 * 2];
        assert!(prod.push_chunk(&block, 8, anchor(1)));
        assert!(prod.push_chunk(&block, 8, anchor(2)));
        // Anchor queue (capacity 2) is full: refuse instead of losing a chunk boundary.
        assert!(!prod.push_chunk(&block, 8, anchor(3)));
        assert!(!prod.push_chunk(&[], 0, anchor(4)));
        assert!(
            !prod.push_chunk(&block[..4], 8, anchor(5)),
            "short slice rejected"
        );
    }

    #[test]
    fn rt_slot_is_exclusive_reentrant_safe_and_panic_safe() {
        let host = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let rt = CoreRuntime::new(
            CoreRuntimeConfig::with_defaults(host, "t", "macos"),
            Arc::new(crate::os_clock::OsMonotonicClock::new()),
        )
        .unwrap();
        let reg = rt
            .register_local_audio_endpoint_ex(0, false, 48_000, 2, 0, "o".into())
            .unwrap();
        let slots = RtRenderSlots::new();
        let slot = slots.get(0).unwrap();
        assert!(!slot.is_ready());
        assert!(slot.try_enter_rt(|_| ()).is_none());
        // SAFETY: Ring pointers come from the live `rt` runtime which outlives the slot data.
        let data = unsafe {
            RtSlotData {
                state: RtRenderState::new(48_000, &[]),
                atomics: Arc::clone(&reg.atomics),
                local: RingConsumer::new(reg.local_ring.unwrap()),
                remote: RingConsumer::new(reg.remote_ring.unwrap()),
                clock: rt.clock_reader().clone(),
            }
        };
        assert!(slot.install(data));
        assert!(slot.is_ready());

        // Re-entrant entry bails out instead of aliasing `&mut`.
        let r = slot.try_enter_rt(|_| slot.try_enter_rt(|_| 1u32));
        assert_eq!(r, Some(None));
        assert_eq!(slot.skipped_callbacks(), 1);

        // A panic inside the callback releases the exclusive flag.
        let _ = catch_unwind(AssertUnwindSafe(|| {
            slot.try_enter_rt(|_| panic!("boom"));
        }));
        assert_eq!(slot.try_enter_rt(|_| 7u32), Some(7));

        // Out-of-range slots are rejected by the array.
        assert!(slots.get(MAX_AUDIO_ENDPOINTS).is_none());
    }
}
