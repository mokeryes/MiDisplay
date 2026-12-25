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
use midisplay_audio::sync_fsm::{MARGIN_WIFI_US, MARGIN_WIRED_US, MAX_SYNC_GROUP_DELAY_US};
use midisplay_audio::{
    compute_bus_digital_gain, compute_effective_gain, decode_mda1_pcm16_packet,
    decode_mda2_pcm16_packet, encode_mda2_pcm16_packet, AcousticCalibrator, ActiveAudioCodec,
    AdaptiveAudioRx, AdaptiveAudioTx, AdaptiveCodecSelector, DecodedAudioFrames,
    EncodedAudioPackets, HardwareVolumeMode, SyncEndpointBudget, SyncFsmOutput, SyncPlayoutFsm,
    SyncPlayoutMode, TimestampedRingAnchor, VerFlagsCodec, CODEC_ID_OPUS, CODEC_ID_PCM16LE,
    MDA2_MAX_PACKET_BYTES, MDA2_OPUS_MAX_PACKET_BYTES, MIC_AUDIO_FRAME_SAMPLES, OPUS_ALGO_DELAY_US,
    OPUS_DEFAULT_BITRATE_BPS, OPUS_FRAME_SAMPLES_5MS, OPUS_LOOKAHEAD_SAMPLES, SAMPLE_RATE_HZ,
    STREAM_KIND_GLOBAL_ACTIVE_MIC, STREAM_KIND_HOST_SYSTEM_AUDIO, SYNC_FLAG_SYNC_VALID,
    SYS_AUDIO_CHANNELS, SYS_AUDIO_FRAME_SAMPLES,
};
use midisplay_clock::wire::{Mdc1ProbeBody, MDC1_FRAME_SIZE, MDC1_MAGIC};
use midisplay_clock::{ClockSnapshot, ProbeSample};
use midisplay_proto::{HostShortId, Mda2FrameHeader, MAGIC_AUDIO_V1, MAGIC_AUDIO_V2};
use std::collections::btree_map::Entry;
use std::collections::BTreeMap;
use std::sync::atomic::Ordering;
use std::sync::Arc;

/// Local capture pipeline latency budget (one 5 ms capture block) used in `D_group` budgets.
pub const LOCAL_CAPTURE_LATENCY_US: u32 = 5_000;
/// Total size of an `MDC1` datagram (`"MDC1" || body(25) || Tag64(8)`).
pub const MDC1_FRAME_LEN: usize = MDC1_FRAME_SIZE;
/// Extra margin added to the local hardware latency when no sync group is active (Solo),
/// covering macOS ProcessTap 5-10.67 ms aggregate callback + 5 ms pump thread + 512-frame output quantum.
pub const SOLO_LOCAL_MARGIN_US: u32 = 26_000;
/// Extra local loopback -> WASAPI shared-mode render safety margin on Windows (`48 ms`),
/// covering 20-21.33 ms WASAPI render buffer (`padding + toRender`) + 10-10.67 ms loopback
/// quantum + ~10 ms Level-3 virtual bus transfer + 2 ms pump poll + 4 ms scheduler jitter.
pub const WINDOWS_WASAPI_LOCAL_MARGIN_US: u32 = 48_000;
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
    /// `true` if a previously released or reassigned slot requires an RT render-state reset.
    pub needs_rt_reset: bool,
    /// Snapshot generation after registration.
    pub generation: u64,
}

/// Aggregated RT + network telemetry snapshot for one audio endpoint (or all active outputs).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct AudioEndpointTelemetry {
    pub rendered_frames: u64,
    pub underrun_callbacks: u64,
    pub plc_frames: u64,
    pub late_drops: u64,
    pub overrun_drops: u64,
    pub remote_enqueue_rejects: u64,
    pub jitter_us: u32,
    pub net_p99_us: u32,
    pub sync_error_us: i32,
    pub active_buffered_frames: u32,
    pub rx_packets: u64,
    pub lost_packets: u64,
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
    /// Total expected packets inferred from sequence number progression.
    pub expected_packets: u64,
    /// Packets missing from wire sequence progression (before redundancy recovery).
    pub lost_packets: u64,
    /// Frames seamlessly recovered via `MDA2` `SYNC_FLAG_REDUNDANT_PREV`.
    pub redundant_recovered: u64,
    /// Last observed packet sequence number (`None` until first accepted packet).
    pub last_seq: Option<u32>,
}

impl RemoteNetStats {
    fn observe(&mut self, latency_us: i64, seq_num: u32) {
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

        match self.last_seq {
            None => {
                self.last_seq = Some(seq_num);
                self.expected_packets = self.expected_packets.saturating_add(1);
            }
            Some(prev) => {
                let diff = seq_num.wrapping_sub(prev) as i32;
                if diff > 0 {
                    self.expected_packets = self.expected_packets.saturating_add(diff as u64);
                    if diff > 1 {
                        self.lost_packets = self.lost_packets.saturating_add((diff - 1) as u64);
                    }
                    self.last_seq = Some(seq_num);
                } else if diff < -64 || (seq_num < 32 && prev > 64) {
                    // Peer restarted its sequence counter from 0 on a new session.
                    self.expected_packets = self.expected_packets.saturating_add(1);
                    self.last_seq = Some(seq_num);
                }
            }
        }
    }

    /// Observed wire packet loss percentage in `[0.0, 100.0]`.
    #[inline]
    pub fn loss_pct(&self) -> f32 {
        if self.expected_packets == 0 {
            0.0
        } else {
            ((self.lost_packets as f64) * 100.0 / (self.expected_packets as f64))
                .clamp(0.0, 100.0) as f32
        }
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
    selector: AdaptiveCodecSelector,
    adaptive_tx: Option<AdaptiveAudioTx>,
    encoded_scratch: EncodedAudioPackets,
}

impl PumpAssembler {
    fn new(opus_fallback_enabled: bool) -> Self {
        Self {
            tmp: Vec::new(),
            stereo: Vec::new(),
            staging: Vec::new(),
            staged_frames: 0,
            first_ts_us: 0,
            next_ts_us: 0,
            have_next: false,
            seq: 0,
            dropped_staged_frames: 0,
            selector: AdaptiveCodecSelector::new(opus_fallback_enabled, false),
            adaptive_tx: None,
            encoded_scratch: EncodedAudioPackets::empty(),
        }
    }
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
    pub opus_fallback_enabled: bool,
    pumps: BTreeMap<u32, PumpAssembler>,
    rx_pipelines: BTreeMap<(u32, u32, u8), AdaptiveAudioRx>,
    rx_scratch: DecodedAudioFrames,
    calib: CalibrationSession,
    calibrator: AcousticCalibrator,
}

impl AudioControlState {
    pub(crate) fn new(opus_fallback_enabled: bool) -> Self {
        Self {
            sync_cfg: SyncGroupConfig::default(),
            fsm: SyncPlayoutFsm::new(),
            last_fsm: None,
            opus_fallback_enabled,
            pumps: BTreeMap::new(),
            rx_pipelines: BTreeMap::new(),
            rx_scratch: DecodedAudioFrames::empty(),
            calib: CalibrationSession::default(),
            calibrator: AcousticCalibrator::default(),
        }
    }

    pub(crate) fn set_opus_fallback_enabled(&mut self, enabled: bool) {
        self.opus_fallback_enabled = enabled;
        for pump in self.pumps.values_mut() {
            pump.selector.set_opus_fallback_enabled(enabled);
        }
    }

    /// Extra codec algorithmic capture delay (`2500 us` when any active TX stream is in
    /// `OpusCelt5ms`, otherwise `0`, RUST_CORE_SPEC §5.7.3).
    pub(crate) fn active_tx_algo_delay_us(&self) -> u32 {
        if self
            .pumps
            .values()
            .any(|p| p.selector.active_codec() == ActiveAudioCodec::OpusCelt5ms)
        {
            OPUS_ALGO_DELAY_US
        } else {
            0
        }
    }

    pub(crate) fn chirp_reference(&self) -> &[f32] {
        self.calibrator.reference_chirp()
    }

    /// Clears control-plane RX pipelines, capture pumps, and calibration sessions tied to `endpoint_slot`.
    pub(crate) fn clear_endpoint_state(&mut self, endpoint_slot: u32, is_input: bool) {
        self.rx_pipelines
            .retain(|&(render_slot, _, _), _| render_slot != endpoint_slot);
        if is_input {
            self.pumps.remove(&endpoint_slot);
        }
        if self.calib.active && self.calib.slot == endpoint_slot {
            self.calib.active = false;
            self.calib.result = Some(CalibrationPoll::Failed);
        }
    }
}

/// Computes the legacy `MDA1` `AuthTag64 = HMAC-SHA256(key, hdr[0..24] || payload)[0..8]`.
pub fn compute_mda1_tag64(key: &[u8], hdr24: &[u8; 24], payload: &[u8]) -> [u8; 8] {
    midisplay_crypto::legacy::compute_hmac_sha256_tag64(key, hdr24, payload)
}

fn lock_err() -> RuntimeError {
    RuntimeError::Io("runtime mutex poisoned".into())
}

#[inline]
fn frames_to_unified_us(frames: usize) -> i64 {
    (((frames as i128) * 1_000_000 + i128::from(SAMPLE_RATE_HZ / 2)) / i128::from(SAMPLE_RATE_HZ))
        as i64
}

fn active_stereo_capture_hw_us(inner: &RuntimeInner) -> u32 {
    inner
        .endpoints
        .values()
        .filter(|e| e.active && e.is_input && e.info.channels == 2)
        .map(|e| e.info.hw_latency_us)
        .max()
        .unwrap_or(0)
        .max(LOCAL_CAPTURE_LATENCY_US)
}

#[inline]
fn is_windows_os_tag(os_tag: &str) -> bool {
    let trimmed = os_tag.trim();
    trimmed.eq_ignore_ascii_case("windows")
        || trimmed.eq_ignore_ascii_case("win")
        || trimmed.eq_ignore_ascii_case("win32")
}

#[inline]
fn local_pipeline_margin_us(
    capture_hw_us: u32,
    algo_delay_us: u32,
    is_wifi: bool,
    is_windows: bool,
) -> u32 {
    let safety_margin = if is_wifi {
        MARGIN_WIFI_US
    } else {
        MARGIN_WIRED_US
    };
    let base_margin = if is_windows {
        WINDOWS_WASAPI_LOCAL_MARGIN_US
    } else {
        SOLO_LOCAL_MARGIN_US
    };
    capture_hw_us
        .saturating_add(algo_delay_us)
        .saturating_add(safety_margin)
        .max(base_margin.saturating_add(algo_delay_us))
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
        let Some(ep) = guard.endpoints.get(&endpoint_slot).filter(|e| e.active) else {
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
        let Some(ep) = guard.endpoints.get_mut(&endpoint_slot).filter(|e| e.active) else {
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
        // Clearing `source_active` when `host_muted` is true stops unrouted/muted slots from
        // spinning PLC or counting false underruns once their 5 ms fade-out ramp reaches 0.0.
        at.source_active[slot].store(u8::from(!host_muted), Ordering::Release);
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

    /// Observed remote network statistics for an active output endpoint.
    pub fn remote_net_stats(&self, render_slot: u32) -> Option<RemoteNetStats> {
        let guard = self.inner.lock().ok()?;
        guard
            .endpoints
            .get(&render_slot)
            .filter(|e| e.active)
            .map(|e| e.net_stats)
    }

    /// Reads RT + network telemetry for a specific active endpoint slot, or aggregates across
    /// all active output endpoints when `endpoint_slot == u32::MAX`.
    pub fn read_audio_endpoint_telemetry(
        &self,
        endpoint_slot: u32,
    ) -> Result<AudioEndpointTelemetry, RuntimeError> {
        let guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        if endpoint_slot == u32::MAX {
            let mut out = AudioEndpointTelemetry::default();
            for ep in guard.endpoints.values().filter(|e| e.active && !e.is_input) {
                let at = &ep.atomics;
                out.rendered_frames = out
                    .rendered_frames
                    .saturating_add(at.rendered_frames.load(Ordering::Relaxed));
                out.underrun_callbacks = out
                    .underrun_callbacks
                    .saturating_add(at.underrun_callbacks.load(Ordering::Relaxed));
                out.plc_frames = out
                    .plc_frames
                    .saturating_add(at.plc_frames.load(Ordering::Relaxed));
                out.late_drops = out
                    .late_drops
                    .saturating_add(at.late_drops.load(Ordering::Relaxed));
                out.overrun_drops = out
                    .overrun_drops
                    .saturating_add(at.overrun_drops.load(Ordering::Relaxed));
                out.remote_enqueue_rejects = out
                    .remote_enqueue_rejects
                    .saturating_add(at.remote_enqueue_rejects.load(Ordering::Relaxed));
                out.jitter_us = out.jitter_us.max(ep.net_stats.jitter_us);
                out.net_p99_us = out.net_p99_us.max(ep.net_stats.p99_us);
                let e = at.sync_error_us.load(Ordering::Relaxed);
                if e.unsigned_abs() > out.sync_error_us.unsigned_abs() {
                    out.sync_error_us = e;
                }
                out.active_buffered_frames = out
                    .active_buffered_frames
                    .max(at.active_buffered_frames.load(Ordering::Relaxed));
                out.rx_packets = out.rx_packets.saturating_add(ep.net_stats.packets);
                out.lost_packets = out.lost_packets.saturating_add(ep.net_stats.lost_packets);
            }
            return Ok(out);
        }

        let Some(ep) = guard.endpoints.get(&endpoint_slot).filter(|e| e.active) else {
            return Err(RuntimeError::InvalidArg(
                "unknown or inactive endpoint_slot".into(),
            ));
        };
        let at = &ep.atomics;
        Ok(AudioEndpointTelemetry {
            rendered_frames: at.rendered_frames.load(Ordering::Relaxed),
            underrun_callbacks: at.underrun_callbacks.load(Ordering::Relaxed),
            plc_frames: at.plc_frames.load(Ordering::Relaxed),
            late_drops: at.late_drops.load(Ordering::Relaxed),
            overrun_drops: at.overrun_drops.load(Ordering::Relaxed),
            remote_enqueue_rejects: at.remote_enqueue_rejects.load(Ordering::Relaxed),
            jitter_us: ep.net_stats.jitter_us,
            net_p99_us: ep.net_stats.p99_us,
            sync_error_us: at.sync_error_us.load(Ordering::Relaxed),
            active_buffered_frames: at.active_buffered_frames.load(Ordering::Relaxed),
            rx_packets: ep.net_stats.packets,
            lost_packets: ep.net_stats.lost_packets,
        })
    }

    /// Feeds receiver network telemetry (`peer_cap_opus`, `loss_pct`, `jitter_us`, `now_mono_us`)
    /// into the adaptive codec selector of `source_slot`, updates `L_cap,m` with the Opus 2.5 ms
    /// algorithmic lookahead when active, and returns the resulting [`ActiveAudioCodec`].
    pub fn report_peer_audio_net_feedback(
        &self,
        source_slot: u32,
        peer_cap_opus: bool,
        loss_pct: f32,
        jitter_us: u32,
        now_mono_us: i64,
    ) -> Result<ActiveAudioCodec, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        if !guard
            .endpoints
            .get(&source_slot)
            .is_some_and(|e| e.active)
        {
            return Err(RuntimeError::InvalidArg("unknown source_slot".into()));
        }
        let fallback_enabled = guard.audio.opus_fallback_enabled;
        let st = guard
            .audio
            .pumps
            .entry(source_slot)
            .or_insert_with(|| PumpAssembler::new(fallback_enabled));
        st.selector.set_opus_fallback_enabled(fallback_enabled);
        st.selector.set_peer_cap_opus(peer_cap_opus);
        let active = st
            .selector
            .observe_network(now_mono_us, loss_pct, jitter_us);
        self.update_group_delay_locked(&mut guard, now_mono_us);
        if Self::refresh_audio_snapshot_fields(&mut guard) {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(active)
    }

    /// Active adaptive TX codec for `source_slot` (defaults to `Pcm16Le` if not yet initialized).
    pub fn active_audio_codec(&self, source_slot: u32) -> Option<ActiveAudioCodec> {
        let guard = self.inner.lock().ok()?;
        if !guard
            .endpoints
            .get(&source_slot)
            .is_some_and(|e| e.active)
        {
            return None;
        }
        Some(
            guard
                .audio
                .pumps
                .get(&source_slot)
                .map_or(ActiveAudioCodec::Pcm16Le, |p| p.selector.active_codec()),
        )
    }

    /// Cumulative staged capture frames dropped due to discontinuity or backlog cap on `source_slot`.
    pub fn pump_dropped_staged_frames(&self, source_slot: u32) -> u64 {
        self.inner
            .lock()
            .ok()
            .and_then(|g| g.audio.pumps.get(&source_slot).map(|p| p.dropped_staged_frames))
            .unwrap_or(0)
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
    pub(crate) fn refresh_audio_snapshot_fields(inner: &mut RuntimeInner) -> bool {
        let mut worst = 0i32;
        let mut any_group = matches!(
            inner.audio.fsm.mode(),
            SyncPlayoutMode::SyncGroupTransitioning | SyncPlayoutMode::SyncPlayoutLocked
        );
        for ep in inner.endpoints.values().filter(|e| e.active && !e.is_input) {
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

    /// Recomputes `D_group` / FSM mode and stores them into every active output endpoint's atomics.
    pub(crate) fn update_group_delay_locked(&self, inner: &mut RuntimeInner, now_us: i64) {
        let cfg = inner.audio.sync_cfg;
        let is_windows = is_windows_os_tag(&inner.state.os_tag);
        let algo_delay_us = inner.audio.active_tx_algo_delay_us();
        let capture_hw_us = active_stereo_capture_hw_us(inner);
        let capture_latency_us = capture_hw_us.saturating_add(algo_delay_us);
        let local_margin_us =
            local_pipeline_margin_us(capture_hw_us, algo_delay_us, cfg.is_wifi, is_windows);
        let mut budgets: Vec<SyncEndpointBudget> = Vec::with_capacity(RT_SOURCE_SLOTS + 8);
        let mut first_local = true;
        let mut max_phase_err: u32 = 0;
        let mut max_active_local_hw_us: u32 = 0;
        let mut has_active_local_out = false;
        let has_remote_budget = cfg.max_remote_budget_us > 0;
        let in_multi_group = cfg.active_output_count >= 2 || has_remote_budget;
        for ep in inner.endpoints.values().filter(|e| e.active && !e.is_input) {
            let muted = ep.info.muted || ep.atomics.muted.load(Ordering::Relaxed) != 0;
            let hw_us = ep.atomics.hw_latency_us.load(Ordering::Relaxed);
            let cal_us = ep.atomics.user_offset_us.load(Ordering::Relaxed);
            let eff_hw_us = (i64::from(hw_us) + i64::from(cal_us)).max(0) as u32;
            max_phase_err = max_phase_err.max(
                ep.atomics
                    .sync_error_us
                    .load(Ordering::Relaxed)
                    .unsigned_abs(),
            );
            if muted {
                continue;
            }
            has_active_local_out = true;
            max_active_local_hw_us = max_active_local_hw_us.max(eff_hw_us);
            if !in_multi_group && (budgets.len() as u32) >= cfg.active_output_count {
                continue;
            }
            budgets.push(SyncEndpointBudget {
                endpoint_slot: ep.info.endpoint_slot,
                is_local: true,
                is_default_local_output: first_local,
                is_wifi: false,
                muted: false,
                online: true,
                capture_latency_us,
                net_p99_us: 0,
                jitter_us: 0,
                hw_latency_us: hw_us,
                calibrated_offset_us: cal_us,
            });
            first_local = false;
        }
        let mut remote_count = 0u32;
        if has_remote_budget {
            // Never allow local output count to truncate `cfg.max_remote_budget_us`: always push
            // at least one remote budget entry whenever a remote budget is configured.
            let target_remotes = cfg
                .active_output_count
                .saturating_sub(budgets.len() as u32)
                .clamp(1, 32);
            for i in 0..target_remotes {
                budgets.push(SyncEndpointBudget {
                    endpoint_slot: 0x100 + i,
                    is_local: false,
                    is_default_local_output: false,
                    is_wifi: cfg.is_wifi,
                    muted: false,
                    online: true,
                    capture_latency_us,
                    net_p99_us: cfg.max_remote_budget_us,
                    jitter_us: 0,
                    hw_latency_us: 0,
                    calibrated_offset_us: 0,
                });
                remote_count += 1;
            }
        } else {
            while (budgets.len() as u32) < cfg.active_output_count && remote_count < 32 {
                budgets.push(SyncEndpointBudget {
                    endpoint_slot: 0x100 + remote_count,
                    is_local: false,
                    is_default_local_output: false,
                    is_wifi: cfg.is_wifi,
                    muted: false,
                    online: true,
                    capture_latency_us,
                    net_p99_us: 0,
                    jitter_us: 0,
                    hw_latency_us: 0,
                    calibrated_offset_us: 0,
                });
                remote_count += 1;
            }
        }
        // Align local endpoint (and local-only placeholder) capture budgets with `local_margin_us`
        // minus the margin that `GroupDelayController::compute_raw_target` adds, so `raw_target`
        // matches `floor_us` and the 5 s shrink timer never triggers sawtooth jitter.
        let fsm_margin_us = if remote_count > 0 && cfg.is_wifi {
            MARGIN_WIFI_US
        } else {
            MARGIN_WIRED_US
        };
        let local_capture_budget_us = local_margin_us.saturating_sub(fsm_margin_us);
        for b in &mut budgets {
            if b.is_local || !has_remote_budget {
                b.capture_latency_us = local_capture_budget_us;
            }
        }
        let clock_sync = (self.clock_reader.snapshot().flags & ClockSnapshot::SYNCHRONIZED) != 0;
        let mut out = inner.audio.fsm.update(
            &budgets,
            remote_count > 0,
            clock_sync,
            max_phase_err,
            now_us,
        );
        if out.group_delay_us > 0 && has_active_local_out {
            let floor_us = max_active_local_hw_us
                .saturating_add(local_margin_us)
                .min(MAX_SYNC_GROUP_DELAY_US);
            out.group_delay_us = inner.audio.fsm.enforce_group_delay_floor_us(floor_us);
        }
        inner.audio.last_fsm = Some(out);
        let group_active = matches!(
            out.mode,
            SyncPlayoutMode::SyncGroupTransitioning | SyncPlayoutMode::SyncPlayoutLocked
        );
        let solo_target_ms_x10: u16 = if cfg.is_wifi { 320 } else { 200 };
        for ep in inner.endpoints.values().filter(|e| e.active) {
            ep.atomics
                .group_playout_delay_us
                .store(out.group_delay_us, Ordering::Release);
            ep.atomics
                .sync_group_active
                .store(u8::from(group_active), Ordering::Release);
            ep.atomics
                .solo_target_ms_x10
                .store(solo_target_ms_x10, Ordering::Relaxed);
        }
    }

    // ------------------------------------------------------------------ local capture pump

    /// Pump-thread service (non-RT). Drains the host capture ring of `source_slot` through `src`,
    /// stamps each chunk with its unified capture time `T_cap_unified` and the current `D_group`,
    /// feeds the local synchronous render ring (so the local speaker is delayed to line up with
    /// remote/Bluetooth outputs — zero echo) and packetizes plaintext `MDA2` datagrams
    /// (`PCM16LE` or adaptive 5 ms CELT `Opus` for stereo system audio; `480` mono frames = 10 ms
    /// `PCM16LE` for microphone) into `out_mda2`.
    ///
    /// Framing safety contract:
    /// - When emitting self-delimiting `PCM16LE` datagrams (including the `120`-frame lookahead
    ///   bridge + `240`-frame packet on `Opus -> PCM16LE` transitions), all ready whole packets
    ///   that fit are written back to back.
    /// - When emitting variable-length `OpusCelt5ms` datagrams, at most **one** complete Opus
    ///   datagram is written per call so `out_mda2[..report.bytes_written]` is unambiguously one
    ///   datagram; use [`pump_local_capture_packets`](Self::pump_local_capture_packets) for
    ///   multi-packet batching with per-datagram byte lengths.
    ///
    /// The caller seals produced datagrams with `midisplay_crypto::MediaAead::seal_mda2_in_place`
    /// before transmission.
    pub fn pump_local_capture(
        &self,
        source_slot: u32,
        local_render_slot: Option<u32>,
        src: &mut dyn PcmChunkSource,
        local_sink: Option<&mut dyn PcmChunkSink>,
        out_mda2: &mut [u8],
    ) -> Result<PumpReport, RuntimeError> {
        let mut single: [(u32, &mut dyn PcmChunkSink); 1];
        let sinks: &mut [(u32, &mut dyn PcmChunkSink)] = match (local_render_slot, local_sink) {
            (Some(slot), Some(sink)) => {
                single = [(slot, sink)];
                &mut single[..]
            }
            (Some(slot), None) => {
                // Preserve strict slot validation even when no sink adapter is attached.
                self.validate_local_output_slot(slot)?;
                &mut []
            }
            (None, _) => &mut [],
        };
        self.pump_local_capture_inner(source_slot, src, sinks, out_mda2, None)
    }

    /// Multi-output local fan-out variant of [`pump_local_capture`](Self::pump_local_capture).
    ///
    /// Feeds every `(render_slot, sink)` pair's `LocalSyncDelayLine` directly with a shared
    /// unified acoustic target (`max(L_hw_i) + SOLO_LOCAL_MARGIN_US` in Solo mode, or `D_group`
    /// in SyncGroup mode), eliminating local self-echo rejections and keeping 2+ local speakers
    /// phase-aligned.
    pub fn pump_local_capture_multi(
        &self,
        source_slot: u32,
        src: &mut dyn PcmChunkSource,
        local_sinks: &mut [(u32, &mut dyn PcmChunkSink)],
        out_mda2: &mut [u8],
    ) -> Result<PumpReport, RuntimeError> {
        self.pump_local_capture_inner(source_slot, src, local_sinks, out_mda2, None)
    }

    /// Batch pump-thread service (non-RT) sharing the exact same pipeline as
    /// [`pump_local_capture`](Self::pump_local_capture), while writing multiple `PCM16LE` or
    /// variable-length `Opus` datagrams into `out_mda2` and recording each datagram's byte length
    /// into `out_packet_lens[..report.packets as usize]`.
    pub fn pump_local_capture_packets(
        &self,
        source_slot: u32,
        local_render_slot: Option<u32>,
        src: &mut dyn PcmChunkSource,
        local_sink: Option<&mut dyn PcmChunkSink>,
        out_mda2: &mut [u8],
        out_packet_lens: &mut [u16],
    ) -> Result<PumpReport, RuntimeError> {
        let mut single: [(u32, &mut dyn PcmChunkSink); 1];
        let sinks: &mut [(u32, &mut dyn PcmChunkSink)] = match (local_render_slot, local_sink) {
            (Some(slot), Some(sink)) => {
                single = [(slot, sink)];
                &mut single[..]
            }
            (Some(slot), None) => {
                self.validate_local_output_slot(slot)?;
                &mut []
            }
            (None, _) => &mut [],
        };
        self.pump_local_capture_inner(
            source_slot,
            src,
            sinks,
            out_mda2,
            Some(out_packet_lens),
        )
    }

    /// Multi-output local fan-out variant of
    /// [`pump_local_capture_packets`](Self::pump_local_capture_packets).
    pub fn pump_local_capture_packets_multi(
        &self,
        source_slot: u32,
        src: &mut dyn PcmChunkSource,
        local_sinks: &mut [(u32, &mut dyn PcmChunkSink)],
        out_mda2: &mut [u8],
        out_packet_lens: &mut [u16],
    ) -> Result<PumpReport, RuntimeError> {
        self.pump_local_capture_inner(
            source_slot,
            src,
            local_sinks,
            out_mda2,
            Some(out_packet_lens),
        )
    }

    fn validate_local_output_slot(&self, slot: u32) -> Result<(), RuntimeError> {
        let guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        match guard.endpoints.get(&slot) {
            Some(ep) if ep.active && !ep.is_input => Ok(()),
            _ => Err(RuntimeError::InvalidArg(
                "local_render_slot is not a registered output endpoint".into(),
            )),
        }
    }

    fn pump_local_capture_inner(
        &self,
        source_slot: u32,
        src: &mut dyn PcmChunkSource,
        local_sinks: &mut [(u32, &mut dyn PcmChunkSink)],
        out_mda2: &mut [u8],
        mut out_packet_lens: Option<&mut [u16]>,
    ) -> Result<PumpReport, RuntimeError> {
        let mut guard = self.inner.lock().map_err(|_| lock_err())?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        if !guard
            .endpoints
            .get(&source_slot)
            .is_some_and(|e| e.active)
        {
            return Err(RuntimeError::InvalidArg("unknown source_slot".into()));
        }
        let mut max_local_hw_us: Option<u32> = None;
        for (slot, _) in local_sinks.iter() {
            match guard.endpoints.get(slot) {
                Some(ep) if ep.active && !ep.is_input => {
                    let hw = ep.atomics.hw_latency_us.load(Ordering::Relaxed);
                    let cal = ep.atomics.user_offset_us.load(Ordering::Relaxed);
                    let eff_hw = (i64::from(hw) + i64::from(cal)).max(0) as u32;
                    max_local_hw_us = Some(max_local_hw_us.map_or(eff_hw, |cur| cur.max(eff_hw)));
                }
                _ => {
                    return Err(RuntimeError::InvalidArg(
                        "local_render_slot is not a registered output endpoint".into(),
                    ))
                }
            }
        }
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
        // Solo: floor the local acoustic target to `max_hw + max(capture_hw + algo + margin,
        // base_margin + algo)` (capped at 350 ms), where `base_margin` is
        // `WINDOWS_WASAPI_LOCAL_MARGIN_US` (48 ms) on Windows and `SOLO_LOCAL_MARGIN_US` (26 ms)
        // on macOS/other platforms.
        // SyncGroup: `update_group_delay_locked` already enforced `D_local_floor` on `d_group`, so
        // the local loopback slot and outgoing remote MDA2 packets share the exact same `d_group`.
        let capture_hw_us = active_stereo_capture_hw_us(&guard);
        let algo_delay_us = guard.audio.active_tx_algo_delay_us();
        let is_windows = is_windows_os_tag(&guard.state.os_tag);
        let local_margin_us = local_pipeline_margin_us(
            capture_hw_us,
            algo_delay_us,
            guard.audio.sync_cfg.is_wifi,
            is_windows,
        );
        let d_local = match max_local_hw_us {
            Some(max_hw) if d_group == 0 => max_hw
                .saturating_add(local_margin_us)
                .min(MAX_SYNC_GROUP_DELAY_US),
            _ => d_group,
        };

        let local_short = self.local_short_id.get();
        let unified_now = self.clock_reader.local_to_unified_us(now_mono).0;
        let fallback_enabled = guard.audio.opus_fallback_enabled;
        let st = guard
            .audio
            .pumps
            .entry(source_slot)
            .or_insert_with(|| PumpAssembler::new(fallback_enabled));
        st.selector.set_opus_fallback_enabled(fallback_enabled);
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

        for _ in 0..PUMP_MAX_CHUNKS {
            let Some(meta) = src.pop_chunk(&mut st.tmp, PUMP_CHUNK_FRAMES) else {
                break;
            };
            let frames = meta.frames as usize;
            if frames == 0 {
                continue;
            }
            report.frames_consumed += meta.frames;
            let has_anchor = meta.anchor.is_some();
            let ts = match meta.anchor {
                Some(a) => a.unified_capture_ts_us,
                None if st.have_next => st.next_ts_us,
                None => unified_now,
            };
            if has_anchor && st.staged_frames > 0 && (ts - st.next_ts_us).abs() > 5_000 {
                // Capture discontinuity (xrun / device switch): drop the partial packet.
                st.dropped_staged_frames += st.staged_frames as u64;
                st.staging.clear();
                st.staged_frames = 0;
            }
            if st.staged_frames == 0 {
                st.first_ts_us = ts;
            } else if has_anchor {
                // Continuously re-anchor residual staged frames against the fresh hardware capture
                // timestamp so non-240-multiple callbacks (e.g. CoreAudio 512 frames) and crystal
                // skew never accumulate drift or trigger periodic false discontinuities.
                st.first_ts_us = ts.saturating_sub(frames_to_unified_us(st.staged_frames));
            }
            st.staging.extend_from_slice(&st.tmp[..frames * ch]);
            st.staged_frames += frames;
            st.next_ts_us = ts.saturating_add(frames_to_unified_us(frames));
            st.have_next = true;

            // Local synchronous render fan-out (stereo) to all targeted local output sinks.
            if !local_sinks.is_empty() {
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
                for (_, sink) in local_sinks.iter_mut() {
                    if sink.push_chunk(stereo, meta.frames, anchor) {
                        report.local_frames_pushed += meta.frames;
                    } else {
                        report.local_drops += 1;
                    }
                }
            }
        }

        // Bound the staged backlog (keep newest audio).
        let max_staged = frame_samples * PUMP_MAX_STAGED_PACKETS;
        if st.staged_frames > max_staged {
            let drop_frames = st.staged_frames - max_staged;
            st.staging.drain(..drop_frames * ch);
            st.staged_frames -= drop_frames;
            st.first_ts_us = st.first_ts_us.saturating_add(frames_to_unified_us(drop_frames));
            st.dropped_staged_frames += drop_frames as u64;
        }

        let mut off = 0usize;
        let mut pkt_idx = 0usize;

        if ch == usize::from(SYS_AUDIO_CHANNELS) && frame_samples == OPUS_FRAME_SAMPLES_5MS {
            // Stereo 5 ms system audio: zero-heap adaptive PCM16LE <-> Opus 5ms CELT path.
            if st.adaptive_tx.is_none() {
                let mut tx = AdaptiveAudioTx::new(SYS_AUDIO_CHANNELS, OPUS_DEFAULT_BITRATE_BPS)
                    .map_err(|e| RuntimeError::Proto(format!("AdaptiveAudioTx init: {e:?}")))?;
                tx.set_next_seq(st.seq);
                st.adaptive_tx = Some(tx);
            }
            let target_codec = st.selector.active_codec();
            let tx = st
                .adaptive_tx
                .as_mut()
                .expect("adaptive_tx initialized immediately above");
            let effective_codec =
                if target_codec == ActiveAudioCodec::OpusCelt5ms && tx.is_opus_available() {
                    ActiveAudioCodec::OpusCelt5ms
                } else {
                    ActiveAudioCodec::Pcm16Le
                };

            while st.staged_frames >= frame_samples {
                if out_packet_lens.is_none()
                    && effective_codec == ActiveAudioCodec::OpusCelt5ms
                    && report.packets >= 1
                {
                    // Single-buffer `pump_local_capture` emits at most 1 variable-length Opus
                    // datagram per call to guarantee unambiguous framing.
                    break;
                }

                // Pre-check byte and packet-length capacity BEFORE encoding so we never mutate
                // encoder state or drop a 2-packet `Opus -> PCM16LE` bridge transition frame.
                let (min_bytes_needed, min_pkts_needed) =
                    match (tx.active_codec(), effective_codec) {
                        (ActiveAudioCodec::OpusCelt5ms, ActiveAudioCodec::Pcm16Le) => (
                            (Mda2FrameHeader::WIRE_SIZE + OPUS_LOOKAHEAD_SAMPLES * ch * 2)
                                + MDA2_MAX_PACKET_BYTES,
                            2usize,
                        ),
                        (_, ActiveAudioCodec::OpusCelt5ms) => (MDA2_OPUS_MAX_PACKET_BYTES, 1usize),
                        (ActiveAudioCodec::Pcm16Le, ActiveAudioCodec::Pcm16Le) => {
                            (MDA2_MAX_PACKET_BYTES, 1usize)
                        }
                    };
                if out_mda2.len().saturating_sub(off) < min_bytes_needed {
                    break;
                }
                if let Some(ref lens) = out_packet_lens {
                    if lens.len().saturating_sub(pkt_idx) < min_pkts_needed {
                        break;
                    }
                }

                let base_hdr = Mda2FrameHeader {
                    ver_flags_codec: 0,
                    stream_kind,
                    frame_samples: frame_samples as u16,
                    source_host_short_id: local_short,
                    seq_num: 0,
                    unified_capture_ts_us: st.first_ts_us,
                    group_playout_delay_us: d_group,
                    sync_epoch,
                    sync_flags,
                    clk_epoch_low8: clk_low8,
                    auth_tag64: [0; 8],
                };
                tx.encode_frame_into(
                    &base_hdr,
                    effective_codec,
                    &st.staging[..frame_samples * ch],
                    &mut st.encoded_scratch,
                )
                .map_err(|e| RuntimeError::Proto(format!("{e:?}")))?;

                for pkt in st.encoded_scratch.as_slice() {
                    out_mda2[off..off + pkt.len].copy_from_slice(pkt.as_slice());
                    off += pkt.len;
                    if let Some(ref mut lens) = out_packet_lens {
                        lens[pkt_idx] = pkt.len as u16;
                        pkt_idx += 1;
                    }
                    report.packets += 1;
                }

                st.staging.drain(..frame_samples * ch);
                st.staged_frames -= frame_samples;
                st.first_ts_us = st
                    .first_ts_us
                    .saturating_add(frames_to_unified_us(frame_samples));
                st.seq = tx.next_seq();
            }
        } else {
            // 10 ms mono microphone keeps the Phase 1 PCM16LE path unchanged.
            let packet_len = Mda2FrameHeader::WIRE_SIZE + frame_samples * ch * 2;
            let vfc = VerFlagsCodec {
                version: 2,
                dtx: false,
                encrypted: true,
                channels: ch as u8,
                codec_id: CODEC_ID_PCM16LE,
            };
            while st.staged_frames >= frame_samples && out_mda2.len().saturating_sub(off) >= packet_len {
                if let Some(ref lens) = out_packet_lens {
                    if lens.len().saturating_sub(pkt_idx) < 1 {
                        break;
                    }
                }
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
                if let Some(ref mut lens) = out_packet_lens {
                    lens[pkt_idx] = n as u16;
                    pkt_idx += 1;
                }
                st.staging.drain(..frame_samples * ch);
                st.staged_frames -= frame_samples;
                st.first_ts_us = st
                    .first_ts_us
                    .saturating_add(frames_to_unified_us(frame_samples));
                st.seq = st.seq.wrapping_add(1);
                report.packets += 1;
            }
        }

        report.bytes_written = off;
        report.staged_frames = st.staged_frames as u32;
        Ok(report)
    }

    // ------------------------------------------------------------------ remote ingestion

    /// Net-thread service (non-RT). Decodes an already authenticated/decrypted `MDA2` (`PCM16LE`
    /// or 5 ms CELT `Opus` with `REDUNDANT_PREV` recovery) or legacy `MDA1` datagram, routes it
    /// to a mixer source slot by `(SourceHostShortId, StreamKind)`, updates observed network
    /// latency/loss statistics, advances the `D_group` controller and pushes the stereo `f32`
    /// frames — stamped with a `TimestampedRingAnchor` carrying `T_cap_unified` and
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
        let mut stereo = [0.0f32; 2 * RT_MAX_PACKET_FRAMES];

        if magic == MAGIC_AUDIO_V2 {
            let hdr = Mda2FrameHeader::decode(packet)
                .map_err(|e| RuntimeError::Proto(format!("MDA2: {e:?}")))?;
            if hdr.source_host_short_id == self.local_short_id.get() {
                return Err(RuntimeError::InvalidArg(
                    "refusing to render locally-originated audio from the network (echo)".into(),
                ));
            }
            let vfc = VerFlagsCodec::from_byte(hdr.ver_flags_codec);
            let use_adaptive_rx = vfc.codec_id == CODEC_ID_OPUS
                || (vfc.channels == SYS_AUDIO_CHANNELS
                    && hdr.frame_samples <= SYS_AUDIO_FRAME_SAMPLES);

            if use_adaptive_rx {
                if vfc.codec_id == CODEC_ID_OPUS && !crate::bundled_opus_enabled() {
                    return Err(RuntimeError::Proto(
                        "MDA2 Opus packet received without bundled-opus support".into(),
                    ));
                }

                let mut guard = self.inner.lock().map_err(|_| lock_err())?;
                if guard.state.shutdown {
                    return Err(RuntimeError::NotInitialized);
                }
                match guard.endpoints.get(&render_slot) {
                    Some(ep) if ep.active && !ep.is_input => {}
                    Some(ep) if ep.active => {
                        return Err(RuntimeError::InvalidArg(
                            "render_slot is not an output".into(),
                        ))
                    }
                    _ => return Err(RuntimeError::InvalidArg("unknown render_slot".into())),
                }

                let inner = &mut *guard;
                let rx_key = (render_slot, hdr.source_host_short_id, hdr.stream_kind);
                let rx = match inner.audio.rx_pipelines.entry(rx_key) {
                    Entry::Occupied(e) => e.into_mut(),
                    Entry::Vacant(e) => {
                        let created = AdaptiveAudioRx::new(vfc.channels)
                            .map_err(|err| RuntimeError::Proto(format!("MDA2: {err:?}")))?;
                        e.insert(created)
                    }
                };
                rx.decode_packet_into(packet, &mut inner.audio.rx_scratch)
                    .map_err(|err| RuntimeError::Proto(format!("MDA2: {err:?}")))?;

                let ep = inner
                    .endpoints
                    .get_mut(&render_slot)
                    .expect("render_slot validated immediately above");
                let at = Arc::clone(&ep.atomics);
                let slot = Self::bind_source_slot(&at, hdr.source_host_short_id, hdr.stream_kind)?;
                if at.source_host_muted[slot].load(Ordering::Acquire) == 0
                    && at.source_active[slot].load(Ordering::Acquire) == 0
                {
                    at.source_active[slot].store(1, Ordering::Release);
                }
                let unified_now = self.clock_reader.local_to_unified_us(now_mono_us).0;
                let mut report = IngestReport {
                    source_host_short_id: hdr.source_host_short_id,
                    stream_kind: hdr.stream_kind,
                    mixer_slot: slot as u8,
                    seq_num: hdr.seq_num,
                    frames: 0,
                    unified_capture_ts_us: hdr.unified_capture_ts_us,
                    group_playout_delay_us: hdr.group_playout_delay_us,
                    one_way_latency_us: unified_now.saturating_sub(hdr.unified_capture_ts_us),
                    legacy_mda1: false,
                };
                if inner.audio.rx_scratch.is_empty() {
                    // DTX heartbeat or late/duplicate packet.
                    if vfc.dtx {
                        at.source_dtx_sleeping[slot].store(1, Ordering::Release);
                    }
                    return Ok(report);
                }
                at.source_dtx_sleeping[slot].store(0, Ordering::Release);

                let sync_packed =
                    pack_sync_epoch_flags(hdr.sync_epoch, hdr.sync_flags, hdr.clk_epoch_low8);
                for frame in inner.audio.rx_scratch.as_slice() {
                    let n_frames = usize::from(frame.frame_samples);
                    if n_frames == 0 {
                        continue;
                    }
                    let stereo_slice: &[f32] = if frame.channels == 1 {
                        let pcm = frame.pcm();
                        for f in 0..n_frames {
                            stereo[f * 2] = pcm[f];
                            stereo[f * 2 + 1] = pcm[f];
                        }
                        &stereo[..n_frames * 2]
                    } else {
                        frame.pcm()
                    };
                    let anchor = TimestampedRingAnchor {
                        frame_cursor: 0,
                        unified_capture_ts_us: frame.unified_capture_ts_us,
                        group_playout_delay_us: hdr.group_playout_delay_us,
                        sync_epoch_and_flags: sync_packed,
                        local_ingest_mono_us: pack_remote_tag(slot as u8, frame.seq_num),
                    };
                    if !sink.push_chunk(stereo_slice, n_frames as u32, anchor) {
                        ep.net_stats.ring_drops = ep.net_stats.ring_drops.saturating_add(1);
                        return Err(RuntimeError::Io("remote audio ring full".into()));
                    }
                    if frame.recovered_from_redundant {
                        ep.net_stats.redundant_recovered =
                            ep.net_stats.redundant_recovered.saturating_add(1);
                    }
                    report.frames = report.frames.saturating_add(n_frames as u32);
                }

                ep.net_stats.observe(report.one_way_latency_us, hdr.seq_num);
                self.update_group_delay_locked(inner, now_mono_us);
                if Self::refresh_audio_snapshot_fields(inner) {
                    Self::publish(&self.snapshot_store, inner);
                }
                return Ok(report);
            }
        }

        let mut pcm = [0.0f32; 2 * RT_MAX_PACKET_FRAMES];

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
        let Some(ep) = guard.endpoints.get_mut(&render_slot).filter(|e| e.active) else {
            return Err(RuntimeError::InvalidArg("unknown render_slot".into()));
        };
        if ep.is_input {
            return Err(RuntimeError::InvalidArg(
                "render_slot is not an output".into(),
            ));
        }
        let at = Arc::clone(&ep.atomics);
        let slot = Self::bind_source_slot(&at, d.source, d.kind)?;
        if at.source_host_muted[slot].load(Ordering::Acquire) == 0
            && at.source_active[slot].load(Ordering::Acquire) == 0
        {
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
            // DTX heartbeat: keeps liveness and signals intentional silence.
            at.source_dtx_sleeping[slot].store(1, Ordering::Release);
            return Ok(report);
        }
        at.source_dtx_sleeping[slot].store(0, Ordering::Release);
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
        ep.net_stats.observe(report.one_way_latency_us, d.seq);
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
        let Some(ep) = guard.endpoints.get(&render_slot).filter(|e| e.active) else {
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
        let Some(ep) = inner.endpoints.get(&inner.audio.calib.slot).filter(|e| e.active) else {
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn is_windows_os_tag_matches_case_insensitively() {
        for tag in ["windows", "Windows", "WINDOWS", "win", "Win", "win32", "WIN32", " windows "] {
            assert!(is_windows_os_tag(tag), "expected `{tag}` to match Windows");
        }
        for tag in ["macos", "linux", "ohos", "darwin", "", "win64", "windows11"] {
            assert!(
                !is_windows_os_tag(tag),
                "expected `{tag}` not to match Windows"
            );
        }
    }

    #[test]
    fn local_pipeline_margin_respects_platform_base_and_algo_delay() {
        assert_eq!(SOLO_LOCAL_MARGIN_US, 26_000);
        assert_eq!(WINDOWS_WASAPI_LOCAL_MARGIN_US, 48_000);

        // macOS / non-Windows baseline remains 26 ms (+ algo delay).
        assert_eq!(local_pipeline_margin_us(5_000, 0, false, false), 26_000);
        assert_eq!(
            local_pipeline_margin_us(5_000, OPUS_ALGO_DELAY_US, false, false),
            26_000 + OPUS_ALGO_DELAY_US
        );
        // High capture hardware latency exceeds 26 ms floor.
        assert_eq!(
            local_pipeline_margin_us(32_000, 0, false, false),
            32_000 + MARGIN_WIRED_US
        );
        assert_eq!(
            local_pipeline_margin_us(32_000, 0, true, false),
            32_000 + MARGIN_WIFI_US
        );

        // Windows WASAPI baseline is 48 ms (+ algo delay).
        assert_eq!(local_pipeline_margin_us(5_000, 0, false, true), 48_000);
        assert_eq!(local_pipeline_margin_us(10_000, 0, true, true), 48_000);
        assert_eq!(
            local_pipeline_margin_us(5_000, OPUS_ALGO_DELAY_US, false, true),
            48_000 + OPUS_ALGO_DELAY_US
        );
        // Capture hardware latency exceeding 48 ms - margin lifts above 48 ms cleanly.
        assert_eq!(
            local_pipeline_margin_us(50_000, 0, false, true),
            50_000 + MARGIN_WIRED_US
        );
        assert_eq!(
            local_pipeline_margin_us(50_000, 0, true, true),
            50_000 + MARGIN_WIFI_US
        );
    }
}
