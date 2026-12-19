//! Control-plane (non-RT) audio services of [`CoreRuntime`](crate::CoreRuntime):
//! endpoint RT-resource registration, local capture pump (`MDA2` packetization + synchronous
//! local loopback), remote `MDA2`/`MDA1` ingestion, sync-group budgeting, route gains,
//! acoustic calibration and the M2 unified-clock facade.
//!
//! Everything here runs on the control/pump/net threads and may lock the runtime mutex and
//! allocate; the RT render/capture hot paths live in [`crate::audio_rt`] and in the L4 FFI
//! crate and never touch this module.

use crate::audio_rt::{
    pack_remote_tag, pack_sync_epoch_flags, PcmChunkSink, PcmChunkSource, RtEndpointAtomics,
    RT_MAX_PACKET_FRAMES, RT_SOURCE_SLOTS, SOURCE_KIND_UNBOUND,
};
use crate::{CoreRuntime, MdSpscAudioRing, RuntimeError, RuntimeInner};
use midisplay_audio::{
    compute_bus_digital_gain, compute_effective_gain, decode_mda1_pcm16_packet,
    decode_mda2_pcm16_packet, encode_mda2_pcm16_packet, AcousticCalibrator, HardwareVolumeMode,
    SyncEndpointBudget, SyncFsmOutput, SyncPlayoutFsm, SyncPlayoutMode, TimestampedRingAnchor,
    VerFlagsCodec, CODEC_ID_PCM16LE, MIC_AUDIO_FRAME_SAMPLES, SAMPLE_RATE_HZ,
    STREAM_KIND_GLOBAL_ACTIVE_MIC, STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_SYNC_VALID,
    SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_clock::wire::{Mdc1ProbeBody, MDC1_FRAME_SIZE, MDC1_MAGIC};
use midisplay_clock::{ClockSnapshot, ProbeSample};
use midisplay_proto::{HostShortId, Mda2FrameHeader, MAGIC_AUDIO_V1, MAGIC_AUDIO_V2};
use std::collections::BTreeMap;
use std::sync::atomic::Ordering;
use std::sync::Arc;

/// Local capture pipeline latency budget (one 5 ms capture block) used in `D_group` budgets.
pub const LOCAL_CAPTURE_LATENCY_US: u32 = 5_000;
/// Total size of an `MDC1` datagram (`"MDC1" || body(25) || Tag64(8)`).
pub const MDC1_FRAME_LEN: usize = MDC1_FRAME_SIZE;
/// Extra margin added to the local hardware latency when no sync group is active (Solo).
const SOLO_LOCAL_MARGIN_US: u32 = 2_000;
/// Maximum ring chunks drained per `pump_local_capture` call.
const PUMP_MAX_CHUNKS: usize = 64;
/// Maximum pump chunk frames popped per iteration.
const PUMP_CHUNK_FRAMES: u32 = 2_048;
/// Maximum frames staged for `MDA2` packetization before the oldest are discarded.
const PUMP_MAX_STAGED_PACKETS: usize = 8;
/// Maximum calibration recording length in samples (3 s @ 48 kHz).
const CALIB_MAX_SAMPLES: usize = 144_000;
/// Calibration waits this long after chirp playback before measuring (µs).
const CALIB_POST_CHIRP_WINDOW_US: i64 = 400_000;
/// Minimum movement of the worst sync error before the snapshot is republished (µs).
const TELEMETRY_HYSTERESIS_US: u32 = 500;

/// Frozen RT resources of one registered endpoint (stable heap addresses).
#[derive(Clone)]
pub struct EndpointRegistration {
    pub endpoint_slot: u32,
    pub is_input: bool,
    pub sample_rate_hz: u32,
    pub channels: u16,
    /// Host capture ring (producer = host RT capture thread, consumer = pump thread).
    pub capture_ring: *const MdSpscAudioRing,
    /// Output endpoints: local synchronous loopback ring (stereo).
    pub local_ring: Option<*const MdSpscAudioRing>,
    /// Output endpoints: decoded remote audio ring (stereo).
    pub remote_ring: Option<*const MdSpscAudioRing>,
    /// Lock-free parameter/telemetry block.
    pub atomics: Arc<RtEndpointAtomics>,
    /// `true` if this call created the endpoint (rather than idempotently re-registering it).
    pub newly_created: bool,
    /// Snapshot generation after registration.
    pub generation: u64,
}

/// Per-render-slot observed remote network statistics (reported back to the source host).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RemoteNetStats {
    /// Last observed one-way latency `T_arrival_unified - T_cap_unified` (µs).
    pub last_latency_us: i64,
    /// Peak-hold (slow decay) latency estimate approximating `p99` (µs).
    pub p99_us: u32,
    /// EWMA of inter-packet latency variation (µs).
    pub jitter_us: u32,
    /// Accepted remote packets.
    pub packets: u64,
    /// Packets dropped because the remote ring/anchor queue was full.
    pub ring_drops: u64,
}

impl RemoteNetStats {
    fn observe(&mut self, latency_us: i64) {
        let lat = latency_us.clamp(0, i64::from(u32::MAX));
        if self.packets > 0 {
            let d = (lat - self.last_latency_us)
                .unsigned_abs()
                .min(u64::from(u32::MAX)) as i64;
            let j = i64::from(self.jitter_us);
            self.jitter_us = (j + (d - j) / 16).clamp(0, i64::from(u32::MAX)) as u32;
        }
        let decayed = self.p99_us.saturating_sub(self.p99_us / 64);
        self.p99_us = decayed.max(lat as u32);
        self.last_latency_us = lat;
        self.packets = self.packets.saturating_add(1);
    }
}

/// Outcome of [`CoreRuntime::pump_local_capture`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PumpReport {
    /// Bytes written into `out_mda2` (whole, self-delimiting `MDA2` datagrams back to back).
    pub bytes_written: usize,
    /// Number of `MDA2` packets written.
    pub packets: u32,
    /// Frames popped from the capture ring during this call.
    pub frames_consumed: u32,
    /// Frames pushed into the local synchronous render ring.
    pub local_frames_pushed: u32,
    /// Local ring pushes rejected (ring/anchor queue full).
    pub local_drops: u32,
    /// Frames still staged awaiting an output buffer / a full packet.
    pub staged_frames: u32,
    /// `D_group` stamped on the produced packets (µs).
    pub group_playout_delay_us: u32,
}

/// Outcome of [`CoreRuntime::ingest_remote_audio_packet`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct IngestReport {
    pub source_host_short_id: u32,
    pub stream_kind: u8,
    pub mixer_slot: u8,
    pub seq_num: u32,
    /// Frames pushed into the remote ring (`0` for DTX heartbeats).
    pub frames: u32,
    pub unified_capture_ts_us: i64,
    pub group_playout_delay_us: u32,
    /// Observed one-way latency (µs).
    pub one_way_latency_us: i64,
    /// `true` if the packet used the legacy `MDA1` format.
    pub legacy_mda1: bool,
}

/// Acoustic calibration poll result.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum CalibrationPoll {
    /// Probe still playing / recording.
    InProgress,
    /// Measured acoustic delay from DAC output to microphone capture.
    Done { delay_us: i32, snr_db: f32 },
    /// No active session, SNR too low, or implausible delay.
    Failed,
}

#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct SyncGroupConfig {
    pub active_output_count: u32,
    pub max_remote_budget_us: u32,
    pub is_wifi: bool,
}

#[derive(Default)]
struct PumpAssembler {
    tmp: Vec<f32>,
    stereo: Vec<f32>,
    staging: Vec<f32>,
    staged_frames: usize,
    first_ts_us: i64,
    next_ts_us: i64,
    have_next: bool,
    seq: u32,
    dropped_staged_frames: u64,
}

#[derive(Default)]
struct CalibrationSession {
    active: bool,
    slot: u32,
    start_tx_seq: u32,
    rec: Vec<f32>,
    rec_start_us: Option<i64>,
    rec_end_us: i64,
    result: Option<CalibrationPoll>,
}

/// Mutable control-plane audio state kept inside `RuntimeInner`.
pub(crate) struct AudioControlState {
    pub sync_cfg: SyncGroupConfig,
    pub fsm: SyncPlayoutFsm,
    pub last_fsm: Option<SyncFsmOutput>,
    pumps: BTreeMap<u32, PumpAssembler>,
    calib: CalibrationSession,
    calibrator: AcousticCalibrator,
}

impl AudioControlState {
    pub(crate) fn new() -> Self {
        Self {
            sync_cfg: SyncGroupConfig::default(),
            fsm: SyncPlayoutFsm::new(),
            last_fsm: None,
            pumps: BTreeMap::new(),
            calib: CalibrationSession::default(),
            calibrator: AcousticCalibrator::default(),
        }
    }

    pub(crate) fn chirp_reference(&self) -> &[f32] {
        self.calibrator.reference_chirp()
    }
}

/// Computes the legacy `MDA1` `AuthTag64 = HMAC-SHA256(key, hdr[0..24] || payload)[0..8]`.
pub fn compute_mda1_tag64(key: &[u8], hdr24: &[u8; 24], payload: &[u8]) -> [u8; 8] {
    midisplay_crypto::legacy::compute_hmac_sha256_tag64(key, hdr24, payload)
}

fn lock_err() -> RuntimeError {
    RuntimeError::Io("runtime mutex poisoned".into())
}

impl CoreRuntime {
    // ------------------------------------------------------------------ clock facade (M2)

    /// Current unified timeline time in µs (lock-free).
    #[inline]
    pub fn now_unified_us(&self) -> i64 {
        self.clock_reader
            .local_to_unified_us(self.clock_source.now_us())
            .0
    }

    /// Current clock uncertainty bound in µs (lock-free).
    #[inline]
    pub fn clock_uncertainty_us(&self) -> u32 {
        self.clock_reader.snapshot().uncertainty_us
    }

    /// Feeds one completed 4-timestamp probe sample into the M2 engine and republishes the
    /// clock snapshot. Returns the new snapshot generation.
    pub fn feed_clock_probe_sample(
        &self,
        t1_us: i64,
        t2_us: i64,
        t3_us: i64,
        t4_us: i64,
        now_mono_us: i64,
    ) -> Result<u64, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let leader = HostShortId::from_raw(guard.clock_engine.snapshot().leader_short_id)
            .unwrap_or(self.local_short_id);
        guard.clock_engine.on_probe_reply(
            leader,
            ProbeSample {
                t1_us,
                t2_us,
                t3_us,
                t4_us,
            },
        );
        let mut effects = Vec::new();
        guard.clock_engine.poll(now_mono_us, &mut effects);
        guard.state.clock = guard.clock_engine.snapshot();
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Encodes a 37-byte authenticated `MDC1` clock probe datagram:
    /// `"MDC1" || kind(1) t1(8) t2(8) t3(8) || Tag64(8)` with
    /// `Tag64 = HMAC-SHA256(k_clock, "MDC1" || body || src_short || dst_short)[0..8]`.
    ///
    /// `kind` is `PING` when `t2_us == 0 && t3_us == 0`, otherwise `PONG`.
    pub fn encode_mdc1_probe(
        &self,
        dst_short_id: u32,
        t1_us: i64,
        t2_us: i64,
        t3_us: i64,
        hmac_key: &[u8],
    ) -> [u8; MDC1_FRAME_LEN] {
        let body = if t2_us == 0 && t3_us == 0 {
            Mdc1ProbeBody::ping(t1_us)
        } else {
            Mdc1ProbeBody::pong(t1_us, t2_us, t3_us)
        };
        let body_bytes = body.encode_to_array();
        let mut prefix = [0u8; 4 + Mdc1ProbeBody::WIRE_SIZE];
        prefix[..4].copy_from_slice(&MDC1_MAGIC);
        prefix[4..].copy_from_slice(&body_bytes);
        let mut ids = [0u8; 8];
        ids[..4].copy_from_slice(&self.local_short_id.get().to_be_bytes());
        ids[4..].copy_from_slice(&dst_short_id.to_be_bytes());
        let tag = midisplay_crypto::legacy::compute_hmac_sha256_tag64(hmac_key, &prefix, &ids);
        body.encode_frame_with_tag(tag)
    }

    // ------------------------------------------------------------------ routing / gains

    /// Sets the user acoustic calibration offset `L_cal` (clamped to ±250 ms) for an endpoint.
    pub fn set_endpoint_user_offset_us(
        &self,
        endpoint_slot: u32,
        user_offset_us: i32,
    ) -> Result<u64, RuntimeError> {
        let clamped = user_offset_us.clamp(-250_000, 250_000);
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let Some(ep) = guard.endpoints.get(&endpoint_slot) else {
            return Err(RuntimeError::InvalidArg("unknown endpoint_slot".into()));
        };
        ep.atomics.user_offset_us.store(clamped, Ordering::Release);
        guard.state.audio.calibrated_offset_us = clamped;
        let now = self.clock_source.now_us();
        self.update_group_delay_locked(&mut guard, now);
        Self::refresh_audio_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Sets the cascaded route gain `EffectiveGain(H -> O)` for `source_host_short_id` on an
    /// output endpoint, with hardware/digital volume separation (`hw_vol_controlled`).
    #[allow(clippy::too_many_arguments)]
    pub fn set_route_gain(
        &self,
        source_host_short_id: u32,
        endpoint_slot: u32,
        host_vol_pct: u8,
        host_muted: bool,
        out_vol_pct: u8,
        out_muted: bool,
        hw_vol_controlled: bool,
    ) -> Result<u64, RuntimeError> {
        if source_host_short_id == 0 {
            return Err(RuntimeError::InvalidArg(
                "source_host_short_id is zero".into(),
            ));
        }
        let host_vol = host_vol_pct.min(100);
        let out_vol = out_vol_pct.min(100);
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let Some(ep) = guard.endpoints.get_mut(&endpoint_slot) else {
            return Err(RuntimeError::InvalidArg("unknown endpoint_slot".into()));
        };
        if ep.is_input {
            return Err(RuntimeError::InvalidArg("endpoint is not an output".into()));
        }
        let at = Arc::clone(&ep.atomics);
        let slot = if source_host_short_id == self.local_short_id.get() {
            0
        } else {
            Self::bind_source_slot(&at, source_host_short_id, STREAM_KIND_HOST_SYSTEM_AUDIO)?
        };
        at.source_host_vol_pct[slot].store(host_vol, Ordering::Relaxed);
        at.source_host_muted[slot].store(u8::from(host_muted), Ordering::Relaxed);
        at.out_vol_pct.store(out_vol, Ordering::Relaxed);
        at.hw_vol_controlled
            .store(u8::from(hw_vol_controlled), Ordering::Relaxed);
        let gain = if hw_vol_controlled {
            compute_bus_digital_gain(
                host_muted,
                host_vol,
                out_muted,
                out_vol,
                HardwareVolumeMode::OsEndpointHardware,
            )
        } else {
            compute_effective_gain(host_muted, host_vol, out_muted, out_vol)
        };
        at.effective_gain_bits
            .store(gain.to_bits(), Ordering::Relaxed);
        ep.info.gain_percent = out_vol;
        ep.info.muted = out_muted;
        // Publish `active` (Release) last so RT sees fully-written gain fields.
        at.source_active[slot].store(1, Ordering::Release);
        at.muted.store(u8::from(out_muted), Ordering::Release);
        Self::sync_endpoints_and_publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    fn bind_source_slot(
        at: &RtEndpointAtomics,
        source_host_short_id: u32,
        stream_kind: u8,
    ) -> Result<usize, RuntimeError> {
        if let Some(s) = at.find_source_slot(source_host_short_id, stream_kind) {
            return Ok(s);
        }
        for i in 1..RT_SOURCE_SLOTS {
            if at.source_ids[i].load(Ordering::Acquire) == 0
                && at.source_kinds[i].load(Ordering::Relaxed) == SOURCE_KIND_UNBOUND
            {
                at.source_kinds[i].store(stream_kind, Ordering::Relaxed);
                at.source_host_vol_pct[i].store(100, Ordering::Relaxed);
                at.source_host_muted[i].store(0, Ordering::Relaxed);
                at.source_ids[i].store(source_host_short_id, Ordering::Release);
                return Ok(i);
            }
        }
        Err(RuntimeError::Io("no free mixer source slot".into()))
    }

    /// Configures the sync group: number of active output endpoints (local + remote),
    /// the worst remote endpoint budget (`net_p99 + jitter + L_hw + L_cal`, µs) and whether any
    /// remote hop is Wi-Fi. Recomputes `D_group` and refreshes the audio snapshot section.
    pub fn set_sync_group(
        &self,
        active_output_count: u32,
        max_remote_budget_us: u32,
        is_wifi: bool,
    ) -> Result<u64, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.audio.sync_cfg = crate::audio_ctl::SyncGroupConfig {
            active_output_count,
            max_remote_budget_us,
            is_wifi,
        };
        let now = self.clock_source.now_us();
        self.update_group_delay_locked(&mut guard, now);
        Self::refresh_audio_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Reference 20 ms Log-Chirp probe waveform (used to pre-allocate RT render states).
    pub fn chirp_reference(&self) -> Vec<f32> {
        self.inner
            .lock()
            .map(|g| g.audio.chirp_reference().to_vec())
            .unwrap_or_default()
    }

    /// Current `D_group` (µs) as last computed by the sync FSM.
    pub fn group_playout_delay_us(&self) -> u32 {
        self.inner
            .lock()
            .map(|g| g.audio.fsm.group_delay_us())
            .unwrap_or(0)
    }

    /// Current sync FSM mode.
    pub fn sync_playout_mode(&self) -> SyncPlayoutMode {
        self.inner
            .lock()
            .map(|g| g.audio.fsm.mode())
            .unwrap_or(SyncPlayoutMode::DirectHardwareBypass)
    }

    /// Observed remote network statistics for an output endpoint.
    pub fn remote_net_stats(&self, render_slot: u32) -> Option<RemoteNetStats> {
        let guard = self.inner.lock().ok()?;
        guard.endpoints.get(&render_slot).map(|e| e.net_stats)
    }

    /// Re-reads RT telemetry (worst sync error) into the snapshot; publishes only on a material
    /// change (flag flip or `>= 500 µs` movement). Returns the current snapshot generation.
    pub fn refresh_audio_telemetry(&self) -> Result<u64, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let now = self.clock_source.now_us();
        self.update_group_delay_locked(&mut guard, now);
        if Self::refresh_audio_snapshot_fields(&mut guard) {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(guard.state.generation)
    }

    /// Refreshes `sync_group_active` / `worst_sync_err_us` from RT telemetry with hysteresis.
    /// Returns `true` if the snapshot fields changed.
    fn refresh_audio_snapshot_fields(inner: &mut RuntimeInner) -> bool {
        let mut worst = 0i32;
        let mut any_group = false;
        for ep in inner.endpoints.values().filter(|e| !e.is_input) {
            let e = ep.atomics.sync_error_us.load(Ordering::Relaxed);
            if e.unsigned_abs() > worst.unsigned_abs() {
                worst = e;
            }
            any_group |= ep.atomics.sync_group_active.load(Ordering::Relaxed) != 0;
        }
        let audio = &mut inner.state.audio;
        let changed = audio.sync_group_active != any_group
            || (audio.worst_sync_err_us - worst).unsigned_abs() >= TELEMETRY_HYSTERESIS_US;
        if changed {
            audio.sync_group_active = any_group;
            audio.worst_sync_err_us = worst;
        }
        changed
    }

    /// Recomputes `D_group` / FSM mode and stores them into every output endpoint's atomics.
    pub(crate) fn update_group_delay_locked(&self, inner: &mut RuntimeInner, now_us: i64) {
        let cfg = inner.audio.sync_cfg;
        let mut budgets: Vec<SyncEndpointBudget> = Vec::with_capacity(RT_SOURCE_SLOTS + 8);
        let mut first_local = true;
        let mut max_phase_err: u32 = 0;
        for ep in inner.endpoints.values().filter(|e| !e.is_input) {
            max_phase_err = max_phase_err.max(
                ep.atomics
                    .sync_error_us
                    .load(Ordering::Relaxed)
                    .unsigned_abs(),
            );
            if budgets.len() as u32 >= cfg.active_output_count {
                continue;
            }
            budgets.push(SyncEndpointBudget {
                endpoint_slot: ep.info.endpoint_slot,
                is_local: true,
                is_default_local_output: first_local,
                is_wifi: false,
                muted: ep.atomics.muted.load(Ordering::Relaxed) != 0,
                online: true,
                capture_latency_us: LOCAL_CAPTURE_LATENCY_US,
                net_p99_us: 0,
                jitter_us: 0,
                hw_latency_us: ep.atomics.hw_latency_us.load(Ordering::Relaxed),
                calibrated_offset_us: ep.atomics.user_offset_us.load(Ordering::Relaxed),
            });
            first_local = false;
        }
        let mut remote_count = 0u32;
        while (budgets.len() as u32) < cfg.active_output_count && remote_count < 32 {
            budgets.push(SyncEndpointBudget {
                endpoint_slot: 0x100 + remote_count,
                is_local: false,
                is_default_local_output: false,
                is_wifi: cfg.is_wifi,
                muted: false,
                online: true,
                capture_latency_us: LOCAL_CAPTURE_LATENCY_US,
                net_p99_us: cfg.max_remote_budget_us,
                jitter_us: 0,
                hw_latency_us: 0,
                calibrated_offset_us: 0,
            });
            remote_count += 1;
        }
        let clock_sync = (self.clock_reader.snapshot().flags & ClockSnapshot::SYNCHRONIZED) != 0;
        let out = inner.audio.fsm.update(
            &budgets,
            remote_count > 0,
            clock_sync,
            max_phase_err,
            now_us,
        );
        inner.audio.last_fsm = Some(out);
        let group_active = matches!(
            out.mode,
            SyncPlayoutMode::SyncGroupTransitioning | SyncPlayoutMode::SyncPlayoutLocked
        );
        for ep in inner.endpoints.values() {
            ep.atomics
                .group_playout_delay_us
                .store(out.group_delay_us, Ordering::Release);
            ep.atomics
                .sync_group_active
                .store(u8::from(group_active), Ordering::Release);
        }
    }

    // ------------------------------------------------------------------ local capture pump

    /// Pump-thread service (non-RT). Drains the host capture ring of `source_slot` through `src`,
    /// stamps each chunk with its unified capture time `T_cap_unified` and the current `D_group`,
    /// feeds the local synchronous render ring (so the local speaker is delayed to line up with
    /// remote/Bluetooth outputs — zero echo) and packetizes plaintext `MDA2` PCM16LE datagrams
    /// (`240` stereo frames = 5 ms for system audio, `480` mono frames = 10 ms for microphone)
    /// into `out_mda2`.
    ///
    /// Produced datagrams are written back to back; each one is self-delimiting
    /// (`40 + frame_samples * channels * 2` bytes). The caller seals them with
    /// `midisplay_crypto::MediaAead::seal_mda2_in_place` before transmission.
    pub fn pump_local_capture(
        &self,
        source_slot: u32,
        local_render_slot: Option<u32>,
        src: &mut dyn PcmChunkSource,
        local_sink: Option<&mut dyn PcmChunkSink>,
        out_mda2: &mut [u8],
    ) -> Result<PumpReport, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        if !guard.endpoints.contains_key(&source_slot) {
            return Err(RuntimeError::InvalidArg("unknown source_slot".into()));
        }
        let local_at = match local_render_slot {
            Some(slot) => match guard.endpoints.get(&slot) {
                Some(ep) if !ep.is_input => Some(Arc::clone(&ep.atomics)),
                _ => {
                    return Err(RuntimeError::InvalidArg(
                        "local_render_slot is not a registered output endpoint".into(),
                    ))
                }
            },
            None => None,
        };
        let ch = src.channels() as usize;
        if ch != 1 && ch != 2 {
            return Err(RuntimeError::InvalidArg("capture ring channels".into()));
        }
        let (stream_kind, frame_samples) = if ch == 2 {
            (
                STREAM_KIND_HOST_SYSTEM_AUDIO,
                SYS_AUDIO_FRAME_SAMPLES as usize,
            )
        } else {
            (
                STREAM_KIND_GLOBAL_ACTIVE_MIC,
                MIC_AUDIO_FRAME_SAMPLES as usize,
            )
        };

        let now_mono = self.clock_source.now_us();
        self.update_group_delay_locked(&mut guard, now_mono);
        if Self::refresh_audio_snapshot_fields(&mut guard) {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        let fsm_out = guard.audio.last_fsm;
        let d_group = guard.audio.fsm.group_delay_us();
        let sync_epoch = guard.audio.fsm.sync_epoch();
        let mut sync_flags = fsm_out.map_or(0, |o| o.sync_flags);
        let clk = self.clock_reader.snapshot();
        if (clk.flags & ClockSnapshot::SYNCHRONIZED) != 0 {
            sync_flags |= SYNC_FLAG_SYNC_VALID;
        }
        let clk_low8 = (clk.epoch_id & 0xFF) as u8;
        // Solo: floor the local acoustic target so the delay line never races ahead/behind.
        let d_local = match &local_at {
            Some(at) if d_group == 0 => at
                .hw_latency_us
                .load(Ordering::Relaxed)
                .saturating_add(SOLO_LOCAL_MARGIN_US),
            _ => d_group,
        };

        let local_short = self.local_short_id.get();
        let unified_now = self.clock_reader.local_to_unified_us(now_mono).0;
        let st = guard.audio.pumps.entry(source_slot).or_default();
        if st.tmp.len() < PUMP_CHUNK_FRAMES as usize * ch {
            st.tmp.resize(PUMP_CHUNK_FRAMES as usize * ch, 0.0);
        }
        if st.stereo.len() < PUMP_CHUNK_FRAMES as usize * 2 {
            st.stereo.resize(PUMP_CHUNK_FRAMES as usize * 2, 0.0);
        }

        let mut report = PumpReport {
            group_playout_delay_us: d_group,
            ..PumpReport::default()
        };
        let mut local_sink = local_sink;
        let us_per = |frames: usize| (frames as i64) * 1_000_000 / i64::from(SAMPLE_RATE_HZ);

        for _ in 0..PUMP_MAX_CHUNKS {
            let Some(meta) = src.pop_chunk(&mut st.tmp, PUMP_CHUNK_FRAMES) else {
                break;
            };
            let frames = meta.frames as usize;
            if frames == 0 {
                continue;
            }
            report.frames_consumed += meta.frames;
            let ts = match meta.anchor {
                Some(a) => a.unified_capture_ts_us,
                None if st.have_next => st.next_ts_us,
                None => unified_now,
            };
            if meta.anchor.is_some() && st.staged_frames > 0 && (ts - st.next_ts_us).abs() > 1_000 {
                // Capture discontinuity (xrun / device switch): drop the partial packet.
                st.dropped_staged_frames += st.staged_frames as u64;
                st.staging.clear();
                st.staged_frames = 0;
            }
            if st.staged_frames == 0 {
                st.first_ts_us = ts;
            }
            st.staging.extend_from_slice(&st.tmp[..frames * ch]);
            st.staged_frames += frames;
            st.next_ts_us = ts.saturating_add(us_per(frames));
            st.have_next = true;

            // Local synchronous render feed (stereo).
            if let (Some(sink), Some(_)) = (local_sink.as_deref_mut(), local_at.as_ref()) {
                let stereo: &[f32] = if ch == 2 {
                    &st.tmp[..frames * 2]
                } else {
                    for f in 0..frames {
                        st.stereo[f * 2] = st.tmp[f];
                        st.stereo[f * 2 + 1] = st.tmp[f];
                    }
                    &st.stereo[..frames * 2]
                };
                let anchor = TimestampedRingAnchor {
                    frame_cursor: 0,
                    unified_capture_ts_us: ts,
                    group_playout_delay_us: d_local,
                    sync_epoch_and_flags: pack_sync_epoch_flags(sync_epoch, sync_flags, clk_low8),
                    local_ingest_mono_us: now_mono,
                };
                if sink.push_chunk(stereo, meta.frames, anchor) {
                    report.local_frames_pushed += meta.frames;
                } else {
                    report.local_drops += 1;
                }
            }
        }

        // Bound the staged backlog (keep newest audio).
        let max_staged = frame_samples * PUMP_MAX_STAGED_PACKETS;
        if st.staged_frames > max_staged {
            let drop_frames = st.staged_frames - max_staged;
            st.staging.drain(..drop_frames * ch);
            st.staged_frames -= drop_frames;
            st.first_ts_us = st.first_ts_us.saturating_add(us_per(drop_frames));
            st.dropped_staged_frames += drop_frames as u64;
        }

        // Packetize whole `MDA2` datagrams while they fit into the caller's buffer.
        let packet_len = Mda2FrameHeader::WIRE_SIZE + frame_samples * ch * 2;
        let vfc = VerFlagsCodec {
            version: 2,
            dtx: false,
            encrypted: true,
            channels: ch as u8,
            codec_id: CODEC_ID_PCM16LE,
        };
        let mut off = 0usize;
        while st.staged_frames >= frame_samples && out_mda2.len() - off >= packet_len {
            let hdr = Mda2FrameHeader {
                ver_flags_codec: vfc.to_byte(),
                stream_kind,
                frame_samples: frame_samples as u16,
                source_host_short_id: local_short,
                seq_num: st.seq,
                unified_capture_ts_us: st.first_ts_us,
                group_playout_delay_us: d_group,
                sync_epoch,
                sync_flags,
                clk_epoch_low8: clk_low8,
                auth_tag64: [0; 8],
            };
            let n = encode_mda2_pcm16_packet(
                &hdr,
                &st.staging[..frame_samples * ch],
                &mut out_mda2[off..off + packet_len],
            )
            .map_err(|e| RuntimeError::Proto(format!("{e:?}")))?;
            off += n;
            st.staging.drain(..frame_samples * ch);
            st.staged_frames -= frame_samples;
            st.first_ts_us = st.first_ts_us.saturating_add(us_per(frame_samples));
            st.seq = st.seq.wrapping_add(1);
            report.packets += 1;
        }
        report.bytes_written = off;
        report.staged_frames = st.staged_frames as u32;
        Ok(report)
    }

    // ------------------------------------------------------------------ remote ingestion

    /// Net-thread service (non-RT). Decodes an already authenticated/decrypted `MDA2` (or legacy
    /// `MDA1`) datagram (`40 B`/`32 B` header + plaintext `PCM16LE`), routes it to a mixer
    /// source slot by `(SourceHostShortId, StreamKind)`, updates observed network latency
    /// statistics, advances the `D_group` controller and pushes the stereo `f32` frames —
    /// stamped with a `TimestampedRingAnchor` carrying `T_cap_unified` and
    /// `group_playout_delay_us` — into the endpoint's lock-free remote ring via `sink`.
    ///
    /// AEAD (`MDA2`) / HMAC (`MDA1`) verification must already have been done by the transport.
    pub fn ingest_remote_audio_packet(
        &self,
        render_slot: u32,
        packet: &[u8],
        now_mono_us: i64,
        sink: &mut dyn PcmChunkSink,
    ) -> Result<IngestReport, RuntimeError> {
        if packet.len() < 4 {
            return Err(RuntimeError::Proto(
                "audio datagram shorter than magic".into(),
            ));
        }
        let magic = [packet[0], packet[1], packet[2], packet[3]];
        let mut pcm = [0.0f32; 2 * RT_MAX_PACKET_FRAMES];
        let mut stereo = [0.0f32; 2 * RT_MAX_PACKET_FRAMES];

        struct Decoded {
            source: u32,
            kind: u8,
            seq: u32,
            ts_us: Option<i64>,
            peer_mono_us: i64,
            gd: u32,
            epoch: u16,
            flags: u8,
            clk_low8: u8,
            ch: usize,
            samples: usize,
            legacy: bool,
        }

        let d = if magic == MAGIC_AUDIO_V2 {
            let (hdr, n) = decode_mda2_pcm16_packet(packet, &mut pcm)
                .map_err(|e| RuntimeError::Proto(format!("MDA2: {e:?}")))?;
            let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
            Decoded {
                source: hdr.source_host_short_id,
                kind: hdr.stream_kind,
                seq: hdr.seq_num,
                ts_us: Some(hdr.unified_capture_ts_us),
                peer_mono_us: 0,
                gd: hdr.group_playout_delay_us,
                epoch: hdr.sync_epoch,
                flags: hdr.sync_flags,
                clk_low8: hdr.clk_epoch_low8,
                ch: usize::from(vfc.channels),
                samples: n,
                legacy: false,
            }
        } else if magic == MAGIC_AUDIO_V1 {
            let (hdr, n) = decode_mda1_pcm16_packet(packet, &mut pcm)
                .map_err(|e| RuntimeError::Proto(format!("MDA1: {e:?}")))?;
            let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
            Decoded {
                source: hdr.source_host_short_id,
                kind: hdr.stream_kind,
                seq: hdr.seq_num,
                ts_us: None,
                peer_mono_us: hdr.capture_monotonic_us as i64,
                gd: 0,
                epoch: 0,
                flags: 0,
                clk_low8: 0,
                ch: usize::from(vfc.channels),
                samples: n,
                legacy: true,
            }
        } else {
            return Err(RuntimeError::Proto("unknown audio datagram magic".into()));
        };

        if d.source == self.local_short_id.get() {
            return Err(RuntimeError::InvalidArg(
                "refusing to render locally-originated audio from the network (echo)".into(),
            ));
        }
        let frames = if d.ch == 0 { 0 } else { d.samples / d.ch };
        if d.ch == 1 {
            for f in 0..frames {
                stereo[f * 2] = pcm[f];
                stereo[f * 2 + 1] = pcm[f];
            }
        } else {
            stereo[..frames * 2].copy_from_slice(&pcm[..frames * 2]);
        }

        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let unified_now = self.clock_reader.local_to_unified_us(now_mono_us).0;
        let ts_us = match d.ts_us {
            Some(ts) => ts,
            None => HostShortId::from_raw(d.source)
                .and_then(|id| guard.clock_engine.peer_to_unified_us(id, d.peer_mono_us))
                .map_or(unified_now, |u| u.0),
        };
        let Some(ep) = guard.endpoints.get_mut(&render_slot) else {
            return Err(RuntimeError::InvalidArg("unknown render_slot".into()));
        };
        if ep.is_input {
            return Err(RuntimeError::InvalidArg(
                "render_slot is not an output".into(),
            ));
        }
        let at = Arc::clone(&ep.atomics);
        let slot = Self::bind_source_slot(&at, d.source, d.kind)?;
        if at.source_active[slot].load(Ordering::Acquire) == 0 {
            at.source_active[slot].store(1, Ordering::Release);
        }
        let mut report = IngestReport {
            source_host_short_id: d.source,
            stream_kind: d.kind,
            mixer_slot: slot as u8,
            seq_num: d.seq,
            frames: 0,
            unified_capture_ts_us: ts_us,
            group_playout_delay_us: d.gd,
            one_way_latency_us: unified_now.saturating_sub(ts_us),
            legacy_mda1: d.legacy,
        };
        if frames == 0 {
            // DTX heartbeat: keeps liveness only.
            return Ok(report);
        }
        let anchor = TimestampedRingAnchor {
            frame_cursor: 0,
            unified_capture_ts_us: ts_us,
            group_playout_delay_us: d.gd,
            sync_epoch_and_flags: pack_sync_epoch_flags(d.epoch, d.flags, d.clk_low8),
            local_ingest_mono_us: pack_remote_tag(slot as u8, d.seq),
        };
        if !sink.push_chunk(&stereo[..frames * 2], frames as u32, anchor) {
            ep.net_stats.ring_drops = ep.net_stats.ring_drops.saturating_add(1);
            return Err(RuntimeError::Io("remote audio ring full".into()));
        }
        ep.net_stats.observe(report.one_way_latency_us);
        report.frames = frames as u32;
        // Advance the D_group controller with the freshest budget inputs.
        self.update_group_delay_locked(&mut guard, now_mono_us);
        if Self::refresh_audio_snapshot_fields(&mut guard) {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(report)
    }

    // ------------------------------------------------------------------ calibration

    /// Arms a 20 ms Log-Chirp probe on `render_slot` and starts a fresh calibration recording.
    pub fn start_chirp_calibration(&self, render_slot: u32) -> Result<(), RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let Some(ep) = guard.endpoints.get(&render_slot) else {
            return Err(RuntimeError::InvalidArg("unknown render_slot".into()));
        };
        if ep.is_input {
            return Err(RuntimeError::InvalidArg(
                "render_slot is not an output".into(),
            ));
        }
        let at = Arc::clone(&ep.atomics);
        let c = &mut guard.audio.calib;
        c.active = true;
        c.slot = render_slot;
        c.start_tx_seq = at.chirp_tx_seq.load(Ordering::Acquire);
        c.rec.clear();
        c.rec_start_us = None;
        c.rec_end_us = 0;
        c.result = None;
        at.chirp_active.store(1, Ordering::Release);
        Ok(())
    }

    /// Feeds mono microphone samples whose first sample was captured at `capture_mono_us`.
    pub fn feed_calibration_capture(
        &self,
        samples_mono: &[f32],
        capture_mono_us: i64,
    ) -> Result<(), RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let c = &mut guard.audio.calib;
        if !c.active {
            return Ok(());
        }
        if c.rec_start_us.is_none() {
            c.rec_start_us = Some(capture_mono_us);
        }
        let room = CALIB_MAX_SAMPLES.saturating_sub(c.rec.len());
        let take = samples_mono.len().min(room);
        c.rec.extend_from_slice(&samples_mono[..take]);
        c.rec_end_us =
            capture_mono_us.saturating_add((take as i64) * 1_000_000 / i64::from(SAMPLE_RATE_HZ));
        Ok(())
    }

    /// Polls the calibration session; runs GCC-PHAT once enough audio has been captured.
    pub fn poll_calibration_result(&self) -> CalibrationPoll {
        let Ok(mut guard) = self.inner.lock() else {
            return CalibrationPoll::Failed;
        };
        let inner = &mut *guard;
        if !inner.audio.calib.active {
            return inner.audio.calib.result.unwrap_or(CalibrationPoll::Failed);
        }
        let Some(ep) = inner.endpoints.get(&inner.audio.calib.slot) else {
            inner.audio.calib.active = false;
            return CalibrationPoll::Failed;
        };
        let at = Arc::clone(&ep.atomics);
        let tx_seq = at.chirp_tx_seq.load(Ordering::Acquire);
        let c = &mut inner.audio.calib;
        if tx_seq == c.start_tx_seq {
            return CalibrationPoll::InProgress;
        }
        let tx_us = at.chirp_tx_dac_us.load(Ordering::Acquire);
        let Some(rec_start) = c.rec_start_us else {
            return CalibrationPoll::InProgress;
        };
        let full = c.rec.len() >= CALIB_MAX_SAMPLES;
        if c.rec_end_us < tx_us.saturating_add(CALIB_POST_CHIRP_WINDOW_US) && !full {
            return CalibrationPoll::InProgress;
        }
        let res = match inner.audio.calibrator.measure_delay(&inner.audio.calib.rec) {
            Ok(m) => {
                let arrival_us = rec_start.saturating_add((m.delay_ms * 1_000.0).round() as i64);
                let delay_us = arrival_us.saturating_sub(tx_us);
                if (-1_000..=1_000_000).contains(&delay_us) {
                    CalibrationPoll::Done {
                        delay_us: delay_us as i32,
                        snr_db: m.snr_db as f32,
                    }
                } else {
                    CalibrationPoll::Failed
                }
            }
            Err(_) => CalibrationPoll::Failed,
        };
        inner.audio.calib.active = false;
        inner.audio.calib.result = Some(res);
        res
    }
}
