//! Lock-free real-time audio render/capture bridge (RUST_CORE_SPEC §5.6, Phase 1).
//!
//! This module is 100 % safe Rust (the crate stays `#![forbid(unsafe_code)]`). It contains:
//!
//! * [`RtEndpointAtomics`] — the control-plane → RT parameter block (pure atomics, shared via
//!   `Arc`). The RT thread only ever performs `Relaxed`/`Acquire` loads on it.
//! * [`RtRenderState`] — the **single-consumer** RT render engine for one output endpoint
//!   (`SyncAudioEndpointMixer` = `LocalSyncDelayLine` + `SyncJitterPlayoutBuffer`s with
//!   `PiAsrcV2Resampler` + `SoftKneeLimiter` + `LinearGainRamp`, plus Log-Chirp injection).
//!   Its render path performs **no locks, no heap allocation, no syscalls and no logging**.
//!   Exclusive (`&mut`) access is arranged by the L4 FFI layer (`midisplay-ffi-c`), which owns
//!   the only `unsafe` cell + `AtomicBool` re-entrancy guard.
//! * [`PcmChunkSource`] / [`PcmChunkSink`] — tiny abstraction over the (`unsafe`) SPSC ring
//!   operations so that the pump / RT drain logic here stays safe and unit-testable.
//!
//! ## RT thread 5 iron rules enforced by this module
//! 1. no `Mutex` / `RwLock`; 2. no heap allocation (`Vec::new`, `format!`, `Box::new`);
//! 3. no syscalls; 4. no logging callbacks; 5. bounded work per callback.

use midisplay_audio::codec::SYNC_FLAG_CLOCK_JUMP;
use midisplay_audio::playout::DEFAULT_MIXER_MAX_BLOCK_FRAMES;
use midisplay_audio::{
    AsrcInterpolationMode, HardwareVolumeMode, MixerSourceConfig, SyncAudioEndpointMixer,
    TimestampedRingAnchor,
};
use midisplay_clock::ClockSnapshot;
use std::sync::atomic::{
    AtomicBool, AtomicI32, AtomicI64, AtomicU16, AtomicU32, AtomicU64, AtomicU8, Ordering,
};

/// Number of mixer source slots per output endpoint (slot 0 = local capture, 1..=7 = remote).
pub const RT_SOURCE_SLOTS: usize = 8;
/// Maximum frames processed per `SyncAudioEndpointMixer::render_mix` call.
pub const RT_MAX_BLOCK_FRAMES: usize = DEFAULT_MIXER_MAX_BLOCK_FRAMES;
/// Maximum number of ring chunks drained from one ring per render callback (bounds RT work).
pub const RT_MAX_CHUNKS_PER_DRAIN: usize = 16;
/// Maximum `PCM` stereo frames carried by one jitter-buffer packet (`MAX_PACKET_SAMPLES / 2`).
pub const RT_MAX_PACKET_FRAMES: usize = 480;

/// `StreamKind` assigned to a mixer source whose kind has not been bound yet.
pub const SOURCE_KIND_UNBOUND: u8 = 0;

/// Packs a remote-ring anchor tag: `(mixer_source_slot << 32) | seq_num`.
///
/// The remote render ring is a single SPSC FIFO shared by up to seven remote source streams.
/// The unused `TimestampedRingAnchor::local_ingest_mono_us` field carries the routing tag.
#[inline]
pub const fn pack_remote_tag(mixer_slot: u8, seq_num: u32) -> i64 {
    ((mixer_slot as i64) << 32) | (seq_num as i64)
}

/// Inverse of [`pack_remote_tag`].
#[inline]
pub const fn unpack_remote_tag(tag: i64) -> (u8, u32) {
    (((tag >> 32) & 0xFF) as u8, (tag & 0xFFFF_FFFF) as u32)
}

/// Packs `sync_epoch (hi16) | sync_flags (mid8) | clk_epoch_low8 (lo8)`.
#[inline]
pub const fn pack_sync_epoch_flags(sync_epoch: u16, sync_flags: u8, clk_epoch_low8: u8) -> u32 {
    ((sync_epoch as u32) << 16) | ((sync_flags as u32) << 8) | (clk_epoch_low8 as u32)
}

/// Inverse of [`pack_sync_epoch_flags`]: `(sync_epoch, sync_flags, clk_epoch_low8)`.
#[inline]
pub const fn unpack_sync_epoch_flags(v: u32) -> (u16, u8, u8) {
    ((v >> 16) as u16, ((v >> 8) & 0xFF) as u8, (v & 0xFF) as u8)
}

/// Metadata for one chunk popped from an SPSC audio ring.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ChunkMeta {
    /// Number of frames written into the destination buffer.
    pub frames: u32,
    /// Timestamp anchor if this chunk starts at a producer push boundary; `None` for a
    /// contiguous continuation of the previous chunk.
    pub anchor: Option<TimestampedRingAnchor>,
}

/// Consumer side of an SPSC audio ring (implemented over raw rings by the FFI crate).
pub trait PcmChunkSource {
    /// Pops the next chunk (at most `max_frames` frames, never crossing an anchor boundary)
    /// into `out` (`>= max_frames * channels` floats). Must be wait-free.
    fn pop_chunk(&mut self, out: &mut [f32], max_frames: u32) -> Option<ChunkMeta>;
    /// Channel count of the underlying ring (1 or 2).
    fn channels(&self) -> u32;
}

/// Producer side of an SPSC audio ring (implemented over raw rings by the FFI crate).
pub trait PcmChunkSink {
    /// Pushes `frames` interleaved frames with `anchor`. Returns `false` if the ring (or its
    /// anchor queue) had no room, in which case nothing was written.
    fn push_chunk(
        &mut self,
        interleaved: &[f32],
        frames: u32,
        anchor: TimestampedRingAnchor,
    ) -> bool;
}

/// Plain-old-data snapshot of all RT-relevant control parameters of one output endpoint.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RtParams {
    pub hw_latency_us: u32,
    pub user_offset_us: i32,
    pub out_vol_pct: u8,
    pub out_muted: bool,
    pub hw_vol_controlled: bool,
    pub solo_target_ms_x10: u16,
    pub source_active: [bool; RT_SOURCE_SLOTS],
    pub source_host_vol_pct: [u8; RT_SOURCE_SLOTS],
    pub source_host_muted: [bool; RT_SOURCE_SLOTS],
    pub source_dtx_sleeping: [bool; RT_SOURCE_SLOTS],
}

/// Control-plane → RT parameter block plus RT → control-plane telemetry (all atomics).
///
/// Shared via `Arc` between `CoreRuntime` (writer) and the RT render slot (reader). RT threads
/// perform only `Relaxed`/`Acquire` loads here and `Relaxed`/`Release` stores for telemetry.
#[derive(Debug)]
pub struct RtEndpointAtomics {
    local_host_short_id: u32,
    /// Endpoint hardware pipeline latency `L_hw` (µs).
    pub hw_latency_us: AtomicU32,
    /// Acoustic calibration offset `L_cal` (µs, ±250 ms).
    pub user_offset_us: AtomicI32,
    /// Active sync-group budget `D_group` (µs, `0` = Solo).
    pub group_playout_delay_us: AtomicU32,
    /// `1` if this endpoint currently participates in a multi-endpoint sync group.
    pub sync_group_active: AtomicU8,
    /// Solo mode remote jitter buffer target in tenths of a millisecond (`200` = 20.0 ms wired, `320` = 32.0 ms Wi-Fi).
    pub solo_target_ms_x10: AtomicU16,
    /// `true` when the control plane released/reassigned this slot and the RT engine must reset.
    pub pending_reset: AtomicBool,
    /// `f32` bits of the endpoint effective acoustic gain (`host * out`, informational).
    pub effective_gain_bits: AtomicU32,
    /// `1` if the output endpoint is muted.
    pub muted: AtomicU8,
    /// `1` = a 20 ms Log-Chirp probe is armed; cleared by the RT thread when playback starts.
    pub chirp_active: AtomicU8,
    /// Output endpoint volume (`0..=100`).
    pub out_vol_pct: AtomicU8,
    /// `1` if the output volume is applied by hardware (digital bus applies host volume only).
    pub hw_vol_controlled: AtomicU8,
    /// Mixer source slot → `SourceHostShortId` (`0` = unassigned).
    pub source_ids: [AtomicU32; RT_SOURCE_SLOTS],
    /// Mixer source slot → `StreamKind`.
    pub source_kinds: [AtomicU8; RT_SOURCE_SLOTS],
    /// Mixer source slot active flag.
    pub source_active: [AtomicU8; RT_SOURCE_SLOTS],
    /// Mixer source slot host volume (`0..=100`).
    pub source_host_vol_pct: [AtomicU8; RT_SOURCE_SLOTS],
    /// Mixer source slot host mute flag.
    pub source_host_muted: [AtomicU8; RT_SOURCE_SLOTS],
    /// Mixer source slot intentional remote DTX silence flag.
    pub source_dtx_sleeping: [AtomicU8; RT_SOURCE_SLOTS],

    // ---- RT -> control-plane telemetry -------------------------------------------------
    /// Worst signed phase error (µs) observed in the last render callback.
    pub sync_error_us: AtomicI32,
    /// Cumulative number of render callbacks that experienced an underrun.
    pub underrun_callbacks: AtomicU64,
    /// Cumulative number of rendered frames.
    pub rendered_frames: AtomicU64,
    /// Cumulative PLC concealment frames generated across all remote jitter buffers.
    pub plc_frames: AtomicU64,
    /// Cumulative Zero-Ratchet late packet drops across all remote jitter buffers.
    pub late_drops: AtomicU64,
    /// Cumulative overrun drops across local delay line and remote jitter buffers.
    pub overrun_drops: AtomicU64,
    /// Cumulative remote jitter-buffer enqueue rejections observed by RT drain.
    pub remote_enqueue_rejects: AtomicU64,
    /// Maximum buffered unread frames across active sources in the last render callback.
    pub active_buffered_frames: AtomicU32,
    /// DAC timestamp (local mono µs) of the first sample of the most recent chirp.
    pub chirp_tx_dac_us: AtomicI64,
    /// Incremented each time a chirp starts playing (published after `chirp_tx_dac_us`).
    pub chirp_tx_seq: AtomicU32,
    /// Number of RT callbacks skipped because of re-entrancy (set by the FFI guard).
    pub reentrant_skips: AtomicU64,
}

impl RtEndpointAtomics {
    /// Creates a parameter block with slot 0 bound to the local host (`100 %`, unmuted).
    pub fn new(local_host_short_id: u32, hw_latency_us: u32) -> Self {
        let a = Self {
            local_host_short_id,
            hw_latency_us: AtomicU32::new(hw_latency_us),
            user_offset_us: AtomicI32::new(0),
            group_playout_delay_us: AtomicU32::new(0),
            sync_group_active: AtomicU8::new(0),
            solo_target_ms_x10: AtomicU16::new(200),
            pending_reset: AtomicBool::new(false),
            effective_gain_bits: AtomicU32::new(1.0f32.to_bits()),
            muted: AtomicU8::new(0),
            chirp_active: AtomicU8::new(0),
            out_vol_pct: AtomicU8::new(100),
            hw_vol_controlled: AtomicU8::new(0),
            source_ids: Default::default(),
            source_kinds: Default::default(),
            source_active: Default::default(),
            source_host_vol_pct: std::array::from_fn(|_| AtomicU8::new(100)),
            source_host_muted: Default::default(),
            source_dtx_sleeping: Default::default(),
            sync_error_us: AtomicI32::new(0),
            underrun_callbacks: AtomicU64::new(0),
            rendered_frames: AtomicU64::new(0),
            plc_frames: AtomicU64::new(0),
            late_drops: AtomicU64::new(0),
            overrun_drops: AtomicU64::new(0),
            remote_enqueue_rejects: AtomicU64::new(0),
            active_buffered_frames: AtomicU32::new(0),
            chirp_tx_dac_us: AtomicI64::new(0),
            chirp_tx_seq: AtomicU32::new(0),
            reentrant_skips: AtomicU64::new(0),
        };
        a.source_ids[0].store(local_host_short_id, Ordering::Relaxed);
        a.source_kinds[0].store(
            midisplay_audio::STREAM_KIND_HOST_SYSTEM_AUDIO,
            Ordering::Relaxed,
        );
        a.source_active[0].store(1, Ordering::Relaxed);
        a
    }

    /// Resets only RT-written telemetry counters (used when a mid-callback reset raced with render).
    #[inline]
    pub fn clear_telemetry_for_reset(&self) {
        self.sync_error_us.store(0, Ordering::Relaxed);
        self.underrun_callbacks.store(0, Ordering::Relaxed);
        self.rendered_frames.store(0, Ordering::Relaxed);
        self.plc_frames.store(0, Ordering::Relaxed);
        self.late_drops.store(0, Ordering::Relaxed);
        self.overrun_drops.store(0, Ordering::Relaxed);
        self.remote_enqueue_rejects.store(0, Ordering::Relaxed);
        self.active_buffered_frames.store(0, Ordering::Relaxed);
    }

    /// Consumes and clears the `pending_reset` flag (called on the RT render path).
    #[inline]
    pub fn take_pending_reset(&self) -> bool {
        self.pending_reset.swap(false, Ordering::AcqRel)
    }

    /// Resets all routing, gain, latency, and telemetry atomics for slot release/reuse
    /// and sets `pending_reset = true` so the RT render state resets before rendering again.
    pub fn reset_for_reuse(&self) {
        self.hw_latency_us.store(0, Ordering::Relaxed);
        self.user_offset_us.store(0, Ordering::Relaxed);
        self.group_playout_delay_us.store(0, Ordering::Relaxed);
        self.sync_group_active.store(0, Ordering::Relaxed);
        self.solo_target_ms_x10.store(200, Ordering::Relaxed);
        self.effective_gain_bits
            .store(1.0f32.to_bits(), Ordering::Relaxed);
        self.muted.store(0, Ordering::Relaxed);
        self.chirp_active.store(0, Ordering::Relaxed);
        self.out_vol_pct.store(100, Ordering::Relaxed);
        self.hw_vol_controlled.store(0, Ordering::Relaxed);
        for i in 0..RT_SOURCE_SLOTS {
            let is_local = i == 0;
            self.source_ids[i].store(
                if is_local { self.local_host_short_id } else { 0 },
                Ordering::Relaxed,
            );
            self.source_kinds[i].store(
                if is_local {
                    midisplay_audio::STREAM_KIND_HOST_SYSTEM_AUDIO
                } else {
                    SOURCE_KIND_UNBOUND
                },
                Ordering::Relaxed,
            );
            self.source_host_vol_pct[i].store(100, Ordering::Relaxed);
            self.source_host_muted[i].store(0, Ordering::Relaxed);
            self.source_dtx_sleeping[i].store(0, Ordering::Relaxed);
            self.source_active[i].store(u8::from(is_local), Ordering::Release);
        }
        self.sync_error_us.store(0, Ordering::Relaxed);
        self.underrun_callbacks.store(0, Ordering::Relaxed);
        self.rendered_frames.store(0, Ordering::Relaxed);
        self.plc_frames.store(0, Ordering::Relaxed);
        self.late_drops.store(0, Ordering::Relaxed);
        self.overrun_drops.store(0, Ordering::Relaxed);
        self.remote_enqueue_rejects.store(0, Ordering::Relaxed);
        self.active_buffered_frames.store(0, Ordering::Relaxed);
        self.chirp_tx_dac_us.store(0, Ordering::Relaxed);
        self.chirp_tx_seq.store(0, Ordering::Relaxed);
        self.reentrant_skips.store(0, Ordering::Relaxed);
        self.pending_reset.store(true, Ordering::Release);
    }

    /// RT-safe snapshot of all control parameters (`Relaxed`/`Acquire` loads only).
    #[inline]
    pub fn load_params(&self) -> RtParams {
        let mut source_active = [false; RT_SOURCE_SLOTS];
        let mut source_host_vol_pct = [100u8; RT_SOURCE_SLOTS];
        let mut source_host_muted = [false; RT_SOURCE_SLOTS];
        let mut source_dtx_sleeping = [false; RT_SOURCE_SLOTS];
        for i in 0..RT_SOURCE_SLOTS {
            source_active[i] = self.source_active[i].load(Ordering::Acquire) != 0;
            source_host_vol_pct[i] = self.source_host_vol_pct[i].load(Ordering::Relaxed);
            source_host_muted[i] = self.source_host_muted[i].load(Ordering::Relaxed) != 0;
            source_dtx_sleeping[i] = self.source_dtx_sleeping[i].load(Ordering::Acquire) != 0;
        }
        RtParams {
            hw_latency_us: self.hw_latency_us.load(Ordering::Acquire),
            user_offset_us: self.user_offset_us.load(Ordering::Acquire),
            out_vol_pct: self.out_vol_pct.load(Ordering::Relaxed),
            out_muted: self.muted.load(Ordering::Acquire) != 0,
            hw_vol_controlled: self.hw_vol_controlled.load(Ordering::Relaxed) != 0,
            solo_target_ms_x10: self.solo_target_ms_x10.load(Ordering::Relaxed),
            source_active,
            source_host_vol_pct,
            source_host_muted,
            source_dtx_sleeping,
        }
    }

    /// Effective acoustic gain `host * out` (informational, `[0, 1]`).
    #[inline]
    pub fn effective_gain(&self) -> f32 {
        f32::from_bits(self.effective_gain_bits.load(Ordering::Relaxed))
    }

    /// Finds the mixer slot bound to `(source_host_short_id, stream_kind)`.
    pub fn find_source_slot(&self, source_host_short_id: u32, stream_kind: u8) -> Option<usize> {
        (0..RT_SOURCE_SLOTS).find(|&i| {
            self.source_ids[i].load(Ordering::Acquire) == source_host_short_id
                && source_host_short_id != 0
                && self.source_kinds[i].load(Ordering::Relaxed) == stream_kind
        })
    }
}

/// Result of one [`RtRenderState::render`] call.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RtRenderOutcome {
    pub frames_written: u32,
    pub sync_error_us: i32,
    pub sync_mode_active: bool,
    pub underrun: bool,
}

/// Single-consumer lock-free render engine for one output endpoint.
///
/// All buffers are pre-allocated in [`RtRenderState::new`] (control plane). The methods
/// [`drain_local`](Self::drain_local), [`drain_remote`](Self::drain_remote) and
/// [`render`](Self::render) are RT-safe: no locks, no allocation, no syscalls.
pub struct RtRenderState {
    sample_rate_hz: u32,
    mixer: SyncAudioEndpointMixer,
    applied: Option<RtParams>,
    scratch: Box<[f32]>,
    chirp: Box<[f32]>,
    chirp_pos: usize,
    local_next_pts_us: i64,
    local_has_pts: bool,
    remote_next_pts_us: [i64; RT_SOURCE_SLOTS],
    remote_next_seq: [u32; RT_SOURCE_SLOTS],
    remote_epoch_flags: [u32; RT_SOURCE_SLOTS],
    remote_group_delay_us: [u32; RT_SOURCE_SLOTS],
    last_remote_clk_epoch: [Option<u8>; RT_SOURCE_SLOTS],
    last_remote_slot: usize,
    /// Cumulative jitter-buffer enqueue rejections (late/dup/pool-full).
    pub remote_enqueue_rejects: u64,
}

impl RtRenderState {
    /// Allocates the render engine (control-plane call, **not** RT-safe).
    pub fn new(sample_rate_hz: u32, chirp_reference: &[f32]) -> Self {
        let sr = sample_rate_hz.max(8_000);
        Self {
            sample_rate_hz: sr,
            mixer: SyncAudioEndpointMixer::new(
                2,
                sr,
                HardwareVolumeMode::PureSoftwareDigital,
                false,
                false,
                AsrcInterpolationMode::CubicHermite4,
            ),
            applied: None,
            scratch: vec![0.0f32; RT_MAX_BLOCK_FRAMES * 2].into_boxed_slice(),
            chirp: chirp_reference.to_vec().into_boxed_slice(),
            chirp_pos: chirp_reference.len(),
            local_next_pts_us: 0,
            local_has_pts: false,
            remote_next_pts_us: [0; RT_SOURCE_SLOTS],
            remote_next_seq: [0; RT_SOURCE_SLOTS],
            remote_epoch_flags: [0; RT_SOURCE_SLOTS],
            remote_group_delay_us: [0; RT_SOURCE_SLOTS],
            last_remote_clk_epoch: [None; RT_SOURCE_SLOTS],
            last_remote_slot: 1,
            remote_enqueue_rejects: 0,
        }
    }

    /// Resets all mixer, chirp, cursor, and counter state for slot release/reuse (RT-safe, zero heap).
    pub fn reset(&mut self) {
        self.mixer.reset();
        self.applied = None;
        self.chirp_pos = self.chirp.len();
        self.local_next_pts_us = 0;
        self.local_has_pts = false;
        self.remote_next_pts_us = [0; RT_SOURCE_SLOTS];
        self.remote_next_seq = [0; RT_SOURCE_SLOTS];
        self.remote_epoch_flags = [0; RT_SOURCE_SLOTS];
        self.remote_group_delay_us = [0; RT_SOURCE_SLOTS];
        self.last_remote_clk_epoch = [None; RT_SOURCE_SLOTS];
        self.last_remote_slot = 1;
        self.remote_enqueue_rejects = 0;
    }

    /// Drains and discards any stale chunks queued in `src` (bounded, RT-safe, zero heap).
    pub fn discard_ring<S: PcmChunkSource>(&mut self, src: &mut S) {
        let ch = src.channels().max(1) as usize;
        let max_frames = (self.scratch.len() / ch) as u32;
        if max_frames == 0 {
            return;
        }
        for _ in 0..512 {
            if src.pop_chunk(&mut self.scratch, max_frames).is_none() {
                break;
            }
        }
    }

    /// Read-only access to the inner mixer (diagnostics / tests).
    pub fn mixer(&self) -> &SyncAudioEndpointMixer {
        &self.mixer
    }

    #[inline]
    fn frames_to_us(&self, frames: u32) -> i64 {
        i64::from(frames) * 1_000_000 / i64::from(self.sample_rate_hz)
    }

    /// Drains the local synchronous-loopback ring into the `LocalSyncDelayLine`.
    ///
    /// Anchor semantics: `acoustic_pts = unified_capture_ts_us + group_playout_delay_us`.
    pub fn drain_local<S: PcmChunkSource>(&mut self, src: &mut S) {
        if src.channels() != 2 {
            return;
        }
        for _ in 0..RT_MAX_CHUNKS_PER_DRAIN {
            let Some(meta) = src.pop_chunk(&mut self.scratch, RT_MAX_BLOCK_FRAMES as u32) else {
                break;
            };
            let frames = meta.frames as usize;
            if frames == 0 {
                continue;
            }
            let pts = match meta.anchor {
                Some(a) => a
                    .unified_capture_ts_us
                    .saturating_add(i64::from(a.group_playout_delay_us)),
                None if self.local_has_pts => self.local_next_pts_us,
                None => continue,
            };
            self.mixer
                .local_delay_line_mut()
                .push_capture_frames(&self.scratch[..frames * 2], pts);
            self.local_next_pts_us = pts.saturating_add(self.frames_to_us(meta.frames));
            self.local_has_pts = true;
        }
    }

    /// Drains the remote `MDA2`/`MDA1` decoded ring into the per-source jitter buffers.
    pub fn drain_remote<S: PcmChunkSource>(&mut self, src: &mut S) {
        if src.channels() != 2 {
            return;
        }
        for _ in 0..RT_MAX_CHUNKS_PER_DRAIN {
            let Some(meta) = src.pop_chunk(&mut self.scratch, RT_MAX_PACKET_FRAMES as u32) else {
                break;
            };
            let frames = meta.frames as usize;
            if frames == 0 {
                continue;
            }
            let (slot, seq, ts, gd, epoch_flags) = match meta.anchor {
                Some(a) => {
                    let (slot, seq) = unpack_remote_tag(a.local_ingest_mono_us);
                    let slot = slot as usize;
                    if slot == 0 || slot >= RT_SOURCE_SLOTS {
                        continue;
                    }
                    self.remote_next_seq[slot] = seq;
                    self.last_remote_slot = slot;
                    self.remote_epoch_flags[slot] = a.sync_epoch_and_flags;
                    self.remote_group_delay_us[slot] = a.group_playout_delay_us;
                    (
                        slot,
                        seq,
                        a.unified_capture_ts_us,
                        a.group_playout_delay_us,
                        a.sync_epoch_and_flags,
                    )
                }
                None => {
                    let slot = self.last_remote_slot;
                    (
                        slot,
                        self.remote_next_seq[slot],
                        self.remote_next_pts_us[slot],
                        self.remote_group_delay_us[slot],
                        self.remote_epoch_flags[slot],
                    )
                }
            };
            let (epoch, mut flags, clk) = unpack_sync_epoch_flags(epoch_flags);
            if meta.anchor.is_some() {
                if self.last_remote_clk_epoch[slot].is_some_and(|prev| prev != clk) {
                    flags |= SYNC_FLAG_CLOCK_JUMP;
                }
                self.last_remote_clk_epoch[slot] = Some(clk);
            }
            let mut off = 0usize;
            let mut cur_ts = ts;
            let mut cur_seq = seq;
            while off < frames {
                let n = (frames - off).min(RT_MAX_PACKET_FRAMES);
                let outcome = match self.mixer.remote_buffer_mut(slot) {
                    Some(buf) => buf.enqueue_packet(
                        cur_seq,
                        cur_ts,
                        gd,
                        epoch,
                        flags,
                        &self.scratch[off * 2..(off + n) * 2],
                        2,
                    ),
                    None => midisplay_audio::EnqueueOutcome::InvalidPacket,
                };
                if outcome != midisplay_audio::EnqueueOutcome::Accepted {
                    self.remote_enqueue_rejects = self.remote_enqueue_rejects.saturating_add(1);
                }
                flags &= !SYNC_FLAG_CLOCK_JUMP;
                cur_ts = cur_ts.saturating_add(self.frames_to_us(n as u32));
                cur_seq = cur_seq.wrapping_add(1);
                off += n;
            }
            self.remote_next_pts_us[slot] = cur_ts;
            self.remote_next_seq[slot] = cur_seq;
        }
    }

    fn apply_params(&mut self, p: &RtParams) {
        self.mixer
            .set_endpoint_latency(p.hw_latency_us, p.user_offset_us);
        // Hardware-controlled output volume: the digital bus applies the host volume only.
        let out_vol = if p.hw_vol_controlled {
            100
        } else {
            p.out_vol_pct
        };
        self.mixer.set_output_volume(out_vol, p.out_muted);
        let solo_target_ms = (p.solo_target_ms_x10.max(20) as f32) * 0.1;
        for slot in 0..RT_SOURCE_SLOTS {
            self.mixer.set_source_config(
                slot,
                MixerSourceConfig {
                    active: p.source_active[slot],
                    host_muted: p.source_host_muted[slot],
                    host_vol_percent: p.source_host_vol_pct[slot],
                },
            );
            if slot >= 1 {
                self.mixer
                    .set_source_dtx_sleeping(slot, p.source_dtx_sleeping[slot]);
                if let Some(buf) = self.mixer.remote_buffer_mut(slot) {
                    buf.set_solo_target_ms(solo_target_ms);
                }
            }
        }
        self.applied = Some(*p);
    }

    /// Renders `frames` stereo frames into `out` (`out.len() >= frames * 2`).
    ///
    /// `dac_output_mono_us` is the local monotonic time at which the first rendered frame
    /// leaves the DAC (it already includes the endpoint's hardware latency `L_hw`).
    ///
    /// RT-safe: no locks, no allocation, no syscalls.
    pub fn render(
        &mut self,
        out: &mut [f32],
        frames: usize,
        clock: &ClockSnapshot,
        dac_output_mono_us: i64,
        at: &RtEndpointAtomics,
    ) -> RtRenderOutcome {
        self.render_with_reset_control(out, frames, clock, dac_output_mono_us, at, true)
    }

    /// Renders `frames` stereo frames with explicit control over whether `pending_reset` is
    /// consumed inside `render`. FFI callers that also own the SPSC ring consumers pass
    /// `consume_pending_reset = false` and handle `take_pending_reset()` before draining and
    /// after rendering so SPSC rings and telemetry are never left partially reset.
    pub fn render_with_reset_control(
        &mut self,
        out: &mut [f32],
        frames: usize,
        clock: &ClockSnapshot,
        dac_output_mono_us: i64,
        at: &RtEndpointAtomics,
        consume_pending_reset: bool,
    ) -> RtRenderOutcome {
        let frames = frames.min(out.len() / 2);
        if frames == 0 {
            return RtRenderOutcome::default();
        }
        if consume_pending_reset && at.take_pending_reset() {
            self.reset();
        }
        let params = at.load_params();
        if self.applied != Some(params) {
            self.apply_params(&params);
        }

        // Arm chirp playback (control plane set `chirp_active`; RT consumes the request).
        if self.chirp_pos >= self.chirp.len() && at.chirp_active.swap(0, Ordering::AcqRel) != 0 {
            self.chirp_pos = 0;
            at.chirp_tx_dac_us
                .store(dac_output_mono_us, Ordering::Release);
            at.chirp_tx_seq.fetch_add(1, Ordering::AcqRel);
        }

        let mut done = 0usize;
        let mut underrun = false;
        while done < frames {
            let n = (frames - done).min(RT_MAX_BLOCK_FRAMES);
            let done_us = (done as i64) * 1_000_000 / i64::from(self.sample_rate_hz);
            let dac_us = dac_output_mono_us.saturating_add(done_us);
            let now_local = dac_us.saturating_sub(i64::from(params.hw_latency_us));
            let stats =
                self.mixer
                    .render_mix(&mut out[done * 2..(done + n) * 2], clock, now_local, None);
            underrun |= stats.underrun;

            // Log-Chirp probe injection (additive, hard-bounded to the limiter ceiling).
            if self.chirp_pos < self.chirp.len() {
                let k = (self.chirp.len() - self.chirp_pos).min(n);
                for i in 0..k {
                    let c = self.chirp[self.chirp_pos + i];
                    let l = &mut out[(done + i) * 2];
                    *l = (*l + c).clamp(-0.989, 0.989);
                    let r = &mut out[(done + i) * 2 + 1];
                    *r = (*r + c).clamp(-0.989, 0.989);
                }
                self.chirp_pos += k;
            }
            done += n;
        }

        // Worst signed phase error & lock-free RT telemetry aggregation across sources.
        let mut worst: i32 = 0;
        let mut total_plc_frames: u64 = 0;
        let mut total_late_drops: u64 = 0;
        let mut total_overrun_drops: u64 = self.mixer.local_delay_line().overrun_drops();
        let mut max_buffered: usize = 0;
        if params.source_active[0] && !params.source_host_muted[0] {
            let local_avail = self.mixer.local_delay_line().available_frames();
            max_buffered = max_buffered.max(local_avail);
            if local_avail > 0 {
                worst = self.mixer.local_delay_line().last_phase_error_us();
            }
        }
        for slot in 1..RT_SOURCE_SLOTS {
            if let Some(buf) = self.mixer.remote_buffer(slot) {
                let st = buf.stats();
                total_plc_frames = total_plc_frames.saturating_add(st.plc_frames_generated);
                total_late_drops = total_late_drops.saturating_add(st.late_drops);
                total_overrun_drops = total_overrun_drops.saturating_add(st.overrun_drops);
                if !params.source_active[slot]
                    || params.source_host_muted[slot]
                    || params.source_dtx_sleeping[slot]
                {
                    continue;
                }
                max_buffered = max_buffered.max(buf.buffered_frames());
                if buf.is_primed() {
                    let e = buf.last_phase_error_us();
                    if e.unsigned_abs() > worst.unsigned_abs() {
                        worst = e;
                    }
                }
            }
        }
        let sync_active = at.sync_group_active.load(Ordering::Relaxed) != 0;
        at.sync_error_us.store(worst, Ordering::Relaxed);
        at.plc_frames.store(total_plc_frames, Ordering::Relaxed);
        at.late_drops.store(total_late_drops, Ordering::Relaxed);
        at.overrun_drops
            .store(total_overrun_drops, Ordering::Relaxed);
        at.remote_enqueue_rejects
            .store(self.remote_enqueue_rejects, Ordering::Relaxed);
        at.active_buffered_frames
            .store(max_buffered.min(u32::MAX as usize) as u32, Ordering::Relaxed);
        at.rendered_frames
            .fetch_add(frames as u64, Ordering::Relaxed);
        if underrun {
            at.underrun_callbacks.fetch_add(1, Ordering::Relaxed);
        }
        RtRenderOutcome {
            frames_written: frames as u32,
            sync_error_us: worst,
            sync_mode_active: sync_active,
            underrun,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn remote_tag_and_epoch_flag_packing_round_trip() {
        let t = pack_remote_tag(5, 0xDEAD_BEEF);
        assert_eq!(unpack_remote_tag(t), (5, 0xDEAD_BEEF));
        let v = pack_sync_epoch_flags(0x1234, 0x11, 0x07);
        assert_eq!(unpack_sync_epoch_flags(v), (0x1234, 0x11, 0x07));
    }

    #[test]
    fn atomics_default_binds_local_source_slot_zero() {
        let a = RtEndpointAtomics::new(0x4679_AD09, 12_000);
        let p = a.load_params();
        assert!(p.source_active[0]);
        assert!(!p.source_active[1]);
        assert_eq!(p.hw_latency_us, 12_000);
        assert_eq!(
            a.find_source_slot(0x4679_AD09, midisplay_audio::STREAM_KIND_HOST_SYSTEM_AUDIO),
            Some(0)
        );
        assert_eq!(a.find_source_slot(0, 0), None);
    }

    #[test]
    fn cold_start_and_reset_for_reuse_never_count_false_underruns_before_first_local_frame() {
        let a = RtEndpointAtomics::new(0x4679_AD09, 12_000);
        let mut st = RtRenderState::new(48_000, &[]);
        let clk = ClockSnapshot {
            epoch_id: 1,
            leader_short_id: 0x4679_AD09,
            flags: ClockSnapshot::SYNCHRONIZED | ClockSnapshot::IS_LEADER,
            uncertainty_us: 250,
            local_ref_us: 0,
            unified_ref_us: 0,
            skew_ppb: 0,
            generation: 1,
        };
        let mut out = vec![0.0f32; 512 * 2];

        // Cold start: slot 0 is bound/active by default, no local frames have arrived yet.
        for cb in 0..20i64 {
            let res = st.render(&mut out, 512, &clk, 10_000_000 + cb * 10_667, &a);
            assert!(!res.underrun, "cold-start callback {cb} must not report underrun");
        }
        assert_eq!(a.underrun_callbacks.load(Ordering::Relaxed), 0);

        // After reset_for_reuse, slot 0 is again active by default; still zero false underruns.
        a.reset_for_reuse();
        for cb in 0..20i64 {
            let res = st.render(&mut out, 512, &clk, 20_000_000 + cb * 10_667, &a);
            assert!(!res.underrun, "post-reset callback {cb} must not report underrun");
        }
        assert_eq!(a.underrun_callbacks.load(Ordering::Relaxed), 0);
    }
}
