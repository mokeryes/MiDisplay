#![forbid(unsafe_code)]

//! L3 Core Runtime: CQRS snapshot publishing (`ArcSwap`), JSON Snapshot Schema v1,
//! intent dispatching, Phase 5 AI Agent auth gate, and zero-port Phase 0 lifecycle.

pub mod audio_ctl;
pub mod audio_rt;
pub mod synergy_ctl;

use arc_swap::ArcSwap;
pub use audio_ctl::{
    compute_mda1_tag64, CalibrationPoll, EndpointRegistration, IngestReport, PumpReport,
    RemoteNetStats, LOCAL_CAPTURE_LATENCY_US, MDC1_FRAME_LEN,
};
pub use audio_rt::{
    pack_remote_tag, pack_sync_epoch_flags, unpack_remote_tag, unpack_sync_epoch_flags, ChunkMeta,
    PcmChunkSink, PcmChunkSource, RtEndpointAtomics, RtParams, RtRenderOutcome, RtRenderState,
    RT_SOURCE_SLOTS,
};
use midisplay_audio::AudioEndpointInfo;
pub use midisplay_audio::{
    ActiveAudioCodec, Aec3Config, Aec3Processor, MdSpscAudioRing, OpusCeltDecoder,
    OpusCeltEncoder, OwnedSpscAudioRing, TimestampedRingAnchor, OPUS_ALGO_DELAY_US,
    OPUS_DEFAULT_BITRATE_BPS,
};
use midisplay_clock::{
    ClockConfig, ClockReader, ClockSnapshot, MonotonicClockSource, NodeClockDescriptor,
    ProbeSample, UnifiedClockEngine,
};
use midisplay_crypto::CipherSuiteId;
use midisplay_display_sync::UnifiedWorkspaceLayout;
use midisplay_net::PeerSummary;
use midisplay_proto::{
    AgentAuthLevel, AgentSessionState, CapabilityFlags, HostId, HostShortId, MdIntentKind,
    MdIntentOrigin, MD_INTENT_FLAG_DRY_RUN, MD_INTENT_FLAG_USER_CONFIRMED, PORT_BULK_TCP,
    PORT_CONTROL_TCP, PORT_DISCOVERY_UDP, PORT_MEDIA_UDP,
};
use midisplay_synergy::{
    normalize_polling_rate_hz, AtomicStagingCommitter, KvmPoolMode,
};
pub use midisplay_synergy::{
    CommitError, DragDirection, DragSessionSyncMsg, DragSyncSubType, FileIndexItem, HostOsKind,
    M6SnapshotSummary, M6TransferSummary, PathSanitizeError, RemoteFileIndexPayload,
    ScheduledWireFrame, SynergyPriority, TransferProtocolMode,
};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fmt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
pub use synergy_ctl::{
    bulk_priority_from_synergy, bulk_priority_from_u8, bulk_priority_to_u8,
    host_os_kind_from_tag, AuthorizedFileTokenJson, ClipboardIngestRemoteRequest,
    ClipboardObserveLocalRequest, ClipboardRemoteActionJson, ClipboardRemoteActionResponse,
    ClipboardRouteDecisionJson, DragAuthorizeOutboundRequest, DragAuthorizeOutboundResponse,
    DrrMetrics, LocalClipboardPayloadJson, OutboundDragGrantJson,
};

/// Frozen JSON Snapshot Schema version (Closure 2).
pub const SNAPSHOT_SCHEMA_VERSION: u32 = 1;
/// Frozen Core C ABI version (`0x00010000`).
pub const CORE_ABI_VERSION: u32 = 0x0001_0000;

/// Maximum concurrent registered audio endpoint slots.
pub const MAX_AUDIO_ENDPOINTS: u32 = 16;

/// `true` when the crate was built with the statically bundled WebRTC AEC3 (`bundled-aec3`).
#[inline]
pub const fn bundled_aec3_enabled() -> bool {
    cfg!(feature = "bundled-aec3")
}

/// Forces a reference to `Aec3Processor` so that static-library consumers keep the
/// `md_aec3_*` symbols (the linker would otherwise garbage-collect them). Returns `true` if an
/// AEC3 instance could be constructed (always `true` for the no-op placeholder).
#[inline(never)]
pub fn aec3_link_anchor() -> bool {
    Aec3Processor::new_lazy(Aec3Config::default()).is_ok()
}

/// `true` when the crate was built with the statically bundled 5 ms CELT Opus codec
/// (`bundled-opus`).
#[inline]
pub const fn bundled_opus_enabled() -> bool {
    cfg!(feature = "bundled-opus")
}

/// Forces references to `OpusCeltEncoder` and `OpusCeltDecoder` so static-library consumers
/// retain the `md_opus_*` symbols when `bundled-opus` is enabled.
#[inline(never)]
pub fn opus_link_anchor() -> bool {
    OpusCeltEncoder::new(2, OPUS_DEFAULT_BITRATE_BPS).is_ok() && OpusCeltDecoder::new(2).is_ok()
}

/// Control-plane runtime errors mapped to `MdStatus` at the FFI boundary.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RuntimeError {
    InvalidArg(String),
    NotInitialized,
    PermissionDenied(&'static str),
    Proto(String),
    Io(String),
}

impl fmt::Display for RuntimeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidArg(m) => write!(f, "invalid argument: {m}"),
            Self::NotInitialized => write!(f, "runtime is shut down or not initialized"),
            Self::PermissionDenied(m) => write!(f, "permission denied: {m}"),
            Self::Proto(m) => write!(f, "protocol error: {m}"),
            Self::Io(m) => write!(f, "io error: {m}"),
        }
    }
}

impl std::error::Error for RuntimeError {}

/// Runtime construction configuration.
#[derive(Clone, Debug)]
pub struct CoreRuntimeConfig {
    pub abi_version: u32,
    pub host_id: HostId,
    pub host_name: String,
    pub os_tag: String,
    pub data_dir: String,
    pub capability_flags: CapabilityFlags,
    pub discovery_udp_port: u16,
    pub control_tcp_port: u16,
    pub bulk_tcp_port: u16,
    pub media_udp_port: u16,
    pub agent_auth_level: AgentAuthLevel,
    /// Allows adaptive 5 ms CELT Opus weak-network fallback and advertises `CAP_AUDIO_CODEC_OPUS`
    /// (Bit 8) when compiled with `bundled-opus`. Defaults to `true`.
    pub audio_opus_fallback_enabled: bool,
    /// Enables the M6 v3 file transfer engine (BLAKE3 + adaptive LZ4 + small-file batching) and
    /// advertises `CAP_CLIPBOARD_TEXT_IMAGE | CAP_FILE_PULL_STREAM | CAP_CROSS_SCREEN_DRAG`.
    /// Defaults to `true`.
    pub transfer_engine_v3_enabled: bool,
}

impl CoreRuntimeConfig {
    /// Creates a minimal valid config for tests or defaults.
    pub fn with_defaults(
        host_id: HostId,
        host_name: impl Into<String>,
        os_tag: impl Into<String>,
    ) -> Self {
        Self {
            abi_version: CORE_ABI_VERSION,
            host_id,
            host_name: host_name.into(),
            os_tag: os_tag.into(),
            data_dir: String::new(),
            capability_flags: CapabilityFlags::empty(),
            discovery_udp_port: PORT_DISCOVERY_UDP,
            control_tcp_port: PORT_CONTROL_TCP,
            bulk_tcp_port: PORT_BULK_TCP,
            media_udp_port: PORT_MEDIA_UDP,
            agent_auth_level: AgentAuthLevel::Off,
            audio_opus_fallback_enabled: true,
            transfer_engine_v3_enabled: true,
        }
    }

    fn os_clock_tier(&self) -> u8 {
        match self.os_tag.as_str() {
            "macos" => 0,
            "windows" => 1,
            "linux" => 2,
            "ohos" => 3,
            _ => 2,
        }
    }
}

/// Control-plane intent passed into `CoreRuntime::dispatch_intent`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RuntimeIntent {
    pub kind: MdIntentKind,
    pub flags: u32,
    pub int_arg0: i64,
    pub int_arg1: i64,
    pub payload: Vec<u8>,
}

impl RuntimeIntent {
    #[inline]
    pub fn origin(&self) -> MdIntentOrigin {
        MdIntentOrigin::from_flags(self.flags)
    }

    #[inline]
    pub fn is_dry_run(&self) -> bool {
        (self.flags & MD_INTENT_FLAG_DRY_RUN) != 0
    }

    #[inline]
    pub fn is_user_confirmed(&self) -> bool {
        (self.flags & MD_INTENT_FLAG_USER_CONFIRMED) != 0
    }
}

/// Audio subsection of JSON Snapshot Schema v1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AudioSnapshotSection {
    pub sync_group_active: bool,
    pub worst_sync_err_us: i32,
    pub calibrated_offset_us: i32,
    pub endpoints: Vec<AudioEndpointInfo>,
}

/// KVM subsection of JSON Snapshot Schema v1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct KvmSnapshotSection {
    pub pool_mode: u8,
    pub polling_rate_hz: u16,
    pub active_focus_host_id: String,
}

/// Active file transfer summary in JSON Snapshot Schema v1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TransferSummary {
    pub transfer_id: u64,
    pub item_count: u32,
    pub transferred_bytes: u64,
    pub total_bytes: u64,
}

/// Active AI Agent session subsection of JSON Snapshot Schema v1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AgentSessionSnapshot {
    pub state: u8,
    pub auth_level: u8,
    pub action_count: u32,
    pub last_action_mono_us: i64,
    pub agent_name: String,
    pub target_host_id: String,
    pub target_display_key: String,
}

/// Frozen JSON Snapshot Schema v1 (Closure 2).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct CoreStateSnapshot {
    pub schema_version: u32,
    pub generation: u64,
    pub abi_version: u32,
    pub host_id: String,
    pub host_name: String,
    pub os_tag: String,
    pub capability_flags: u64,
    pub clock: ClockSnapshot,
    pub peers: Vec<PeerSummary>,
    pub audio: AudioSnapshotSection,
    pub kvm: KvmSnapshotSection,
    pub transfers: Vec<TransferSummary>,
    pub active_agent_session: AgentSessionSnapshot,
    pub clipboard_sync_enabled: bool,
    pub screen_calibration_active: bool,
    pub remote_file_armed: bool,
    pub remote_file_item_count: u32,
    pub remote_file_known_bytes: u64,
    pub min_peer_rtt_us: i32,
    pub shutdown: bool,
}

/// One registered local audio endpoint with all heap-stable, pre-allocated RT resources.
struct RegisteredEndpoint {
    info: AudioEndpointInfo,
    is_input: bool,
    /// Host capture/push ring (`MdAudioCaptureRing`), producer = host RT capture thread.
    capture_ring: OwnedSpscAudioRing,
    /// Output endpoints only: local synchronous loopback ring (producer = pump thread,
    /// consumer = RT render callback).
    local_ring: Option<OwnedSpscAudioRing>,
    /// Output endpoints only: decoded remote `MDA2`/`MDA1` ring (producer = net/ingest thread,
    /// consumer = RT render callback).
    remote_ring: Option<OwnedSpscAudioRing>,
    atomics: Arc<RtEndpointAtomics>,
    net_stats: RemoteNetStats,
}

struct RuntimeInner {
    #[allow(dead_code)]
    config: CoreRuntimeConfig,
    clock_engine: UnifiedClockEngine,
    state: CoreStateSnapshot,
    endpoints: BTreeMap<u32, RegisteredEndpoint>,
    #[allow(dead_code)]
    default_cipher_suite: CipherSuiteId,
    #[allow(dead_code)]
    layout: Option<UnifiedWorkspaceLayout>,
    audio: audio_ctl::AudioControlState,
    synergy: synergy_ctl::SynergyControlState,
}

/// Main L3 Core Runtime (Phase 0: zero background sockets/threads, lock-free snapshot reads).
pub struct CoreRuntime {
    snapshot_store: ArcSwap<CoreStateSnapshot>,
    clock_reader: ClockReader,
    clock_source: Arc<dyn MonotonicClockSource>,
    local_short_id: HostShortId,
    inner: Mutex<RuntimeInner>,
}

impl CoreRuntime {
    /// Creates a new `CoreRuntime` initialized at `generation = 1` with zero open ports.
    pub fn new(
        config: CoreRuntimeConfig,
        clock_source: Arc<dyn MonotonicClockSource>,
    ) -> Result<Self, RuntimeError> {
        if config.abi_version != CORE_ABI_VERSION {
            return Err(RuntimeError::InvalidArg(format!(
                "unsupported abi_version 0x{:08x}",
                config.abi_version
            )));
        }
        let me = NodeClockDescriptor {
            host_id: config.host_id.clone(),
            short_id: config.host_id.short_id(),
            os_clock_tier: config.os_clock_tier(),
            boot_stability_class: 1,
        };
        let (clock_engine, clock_reader) =
            UnifiedClockEngine::new(ClockConfig::default(), Arc::clone(&clock_source), me);
        let initial_clock = clock_engine.snapshot();
        let local_short_id = config.host_id.short_id();

        // Phase 0-4 strictly clears Phase 5/6 reserved capability bits when advertised.
        // Bit 8 (`CAP_AUDIO_CODEC_OPUS`) is advertised iff `bundled-opus` is compiled in and
        // `audio_opus_fallback_enabled` is true; otherwise strictly cleared to 0.
        // M6 capabilities (`CAP_CLIPBOARD_TEXT_IMAGE | CAP_FILE_PULL_STREAM | CAP_CROSS_SCREEN_DRAG`)
        // are automatically advertised when `transfer_engine_v3_enabled` is true; when false,
        // `CAP_FILE_PULL_STREAM` is strictly cleared for instant V2Legacy fallback.
        let mut advertised = config.capability_flags.without_phase_5_6_reserved();
        if bundled_opus_enabled() && config.audio_opus_fallback_enabled {
            advertised.insert(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        } else {
            advertised.remove(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        }
        if config.transfer_engine_v3_enabled {
            advertised.insert(
                CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE
                    | CapabilityFlags::CAP_FILE_PULL_STREAM
                    | CapabilityFlags::CAP_CROSS_SCREEN_DRAG,
            );
        } else {
            advertised.remove(CapabilityFlags::CAP_FILE_PULL_STREAM);
        }
        let advertised_caps = advertised.to_wire();
        let opus_fallback_enabled = config.audio_opus_fallback_enabled;
        let transfer_engine_v3_enabled = config.transfer_engine_v3_enabled;
        let synergy = synergy_ctl::SynergyControlState::new(
            config.host_id.as_str(),
            &config.os_tag,
            transfer_engine_v3_enabled,
        );

        let initial_state = CoreStateSnapshot {
            schema_version: SNAPSHOT_SCHEMA_VERSION,
            generation: 1,
            abi_version: config.abi_version,
            host_id: config.host_id.as_str().to_owned(),
            host_name: config.host_name.clone(),
            os_tag: config.os_tag.clone(),
            capability_flags: advertised_caps,
            clock: initial_clock,
            peers: Vec::new(),
            audio: AudioSnapshotSection {
                sync_group_active: false,
                worst_sync_err_us: 0,
                calibrated_offset_us: 0,
                endpoints: Vec::new(),
            },
            kvm: KvmSnapshotSection {
                pool_mode: KvmPoolMode::Locked as u8,
                polling_rate_hz: 1000,
                active_focus_host_id: config.host_id.as_str().to_owned(),
            },
            transfers: Vec::new(),
            active_agent_session: AgentSessionSnapshot {
                state: AgentSessionState::Idle as u8,
                auth_level: config.agent_auth_level as u8,
                action_count: 0,
                last_action_mono_us: 0,
                agent_name: String::new(),
                target_host_id: String::new(),
                target_display_key: String::new(),
            },
            clipboard_sync_enabled: true,
            screen_calibration_active: false,
            remote_file_armed: false,
            remote_file_item_count: 0,
            remote_file_known_bytes: 0,
            min_peer_rtt_us: 0,
            shutdown: false,
        };

        let snapshot_store = ArcSwap::from_pointee(initial_state.clone());
        let inner = RuntimeInner {
            config,
            clock_engine,
            state: initial_state,
            endpoints: BTreeMap::new(),
            default_cipher_suite: CipherSuiteId::ChaCha20Poly1305,
            layout: None,
            audio: audio_ctl::AudioControlState::new(opus_fallback_enabled),
            synergy,
        };

        Ok(Self {
            snapshot_store,
            clock_reader,
            clock_source,
            local_short_id,
            inner: Mutex::new(inner),
        })
    }

    /// Lock-free read of the current immutable state snapshot.
    #[inline]
    pub fn snapshot(&self) -> Arc<CoreStateSnapshot> {
        self.snapshot_store.load_full()
    }

    /// Lock-free handle to the M2 clock reader.
    #[inline]
    pub fn clock_reader(&self) -> &ClockReader {
        &self.clock_reader
    }

    /// Serializes the current snapshot to deterministic JSON Schema v1.
    ///
    /// Returns `Ok(None)` if `since_gen != 0 && since_gen == current_generation`.
    pub fn snapshot_json(&self, since_gen: u64) -> Result<Option<String>, RuntimeError> {
        let snap = self.snapshot();
        if since_gen != 0 && since_gen == snap.generation {
            return Ok(None);
        }
        serde_json::to_string(&*snap)
            .map(Some)
            .map_err(|e| RuntimeError::Proto(e.to_string()))
    }

    /// Registers a local audio endpoint slot and allocates its cache-line-aligned SPSC ring.
    ///
    /// Backward-compatible Phase 0 wrapper around
    /// [`register_local_audio_endpoint_ex`](Self::register_local_audio_endpoint_ex).
    pub fn register_local_audio_endpoint(
        &self,
        endpoint_slot: u32,
        is_input: bool,
        sample_rate_hz: u32,
        channels: u16,
        initial_hw_latency_us: u32,
        global_id: String,
    ) -> Result<(*const MdSpscAudioRing, u64), RuntimeError> {
        let reg = self.register_local_audio_endpoint_ex(
            endpoint_slot,
            is_input,
            sample_rate_hz,
            channels,
            initial_hw_latency_us,
            global_id,
        )?;
        Ok((reg.capture_ring, reg.generation))
    }

    /// Registers (or idempotently re-registers) a local audio endpoint and pre-allocates every
    /// RT resource: the host capture ring, plus (for output endpoints) the local synchronous
    /// loopback ring, the decoded remote ring and the lock-free [`RtEndpointAtomics`] block.
    ///
    /// Re-registering an existing slot with identical `is_input`/`sample_rate_hz`/`channels`
    /// keeps the existing rings (their raw pointers stay valid for RT threads); mismatching
    /// parameters are rejected with `InvalidArg`.
    pub fn register_local_audio_endpoint_ex(
        &self,
        endpoint_slot: u32,
        is_input: bool,
        sample_rate_hz: u32,
        channels: u16,
        initial_hw_latency_us: u32,
        global_id: String,
    ) -> Result<EndpointRegistration, RuntimeError> {
        if endpoint_slot >= MAX_AUDIO_ENDPOINTS {
            return Err(RuntimeError::InvalidArg(
                "endpoint_slot out of range".into(),
            ));
        }
        if sample_rate_hz == 0 || (channels != 1 && channels != 2) {
            return Err(RuntimeError::InvalidArg(
                "invalid sample_rate_hz or channels".into(),
            ));
        }

        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }

        if let Some(existing) = guard.endpoints.get_mut(&endpoint_slot) {
            if existing.is_input != is_input
                || existing.info.sample_rate_hz != sample_rate_hz
                || existing.info.channels != channels
            {
                return Err(RuntimeError::InvalidArg(
                    "endpoint_slot already registered with different parameters".into(),
                ));
            }
            existing.info.global_id = global_id;
            existing.info.hw_latency_us = initial_hw_latency_us;
            existing
                .atomics
                .hw_latency_us
                .store(initial_hw_latency_us, std::sync::atomic::Ordering::Release);
            let reg = Self::registration_of(existing, false);
            Self::sync_endpoints_and_publish(&self.snapshot_store, &mut guard);
            return Ok(EndpointRegistration {
                generation: guard.state.generation,
                ..reg
            });
        }

        let capture_ring = OwnedSpscAudioRing::new(4096, u32::from(channels), sample_rate_hz, 256);
        let (local_ring, remote_ring) = if is_input {
            (None, None)
        } else {
            (
                Some(OwnedSpscAudioRing::new(16_384, 2, sample_rate_hz, 256)),
                Some(OwnedSpscAudioRing::new(8_192, 2, sample_rate_hz, 256)),
            )
        };
        let atomics = Arc::new(RtEndpointAtomics::new(
            self.local_short_id.get(),
            initial_hw_latency_us,
        ));
        let info = AudioEndpointInfo {
            endpoint_slot,
            global_id,
            is_input,
            sample_rate_hz,
            channels,
            hw_latency_us: initial_hw_latency_us,
            gain_percent: 100,
            muted: false,
        };
        let ep = RegisteredEndpoint {
            info,
            is_input,
            capture_ring,
            local_ring,
            remote_ring,
            atomics,
            net_stats: RemoteNetStats::default(),
        };
        let reg = Self::registration_of(&ep, true);
        guard.endpoints.insert(endpoint_slot, ep);
        Self::sync_endpoints_and_publish(&self.snapshot_store, &mut guard);
        Ok(EndpointRegistration {
            generation: guard.state.generation,
            ..reg
        })
    }

    fn registration_of(ep: &RegisteredEndpoint, newly_created: bool) -> EndpointRegistration {
        EndpointRegistration {
            endpoint_slot: ep.info.endpoint_slot,
            is_input: ep.is_input,
            sample_rate_hz: ep.info.sample_rate_hz,
            channels: ep.info.channels,
            capture_ring: ep.capture_ring.header_ptr(),
            local_ring: ep.local_ring.as_ref().map(OwnedSpscAudioRing::header_ptr),
            remote_ring: ep.remote_ring.as_ref().map(OwnedSpscAudioRing::header_ptr),
            atomics: Arc::clone(&ep.atomics),
            newly_created,
            generation: 0,
        }
    }

    /// Looks up the (stable) RT resources of an already registered endpoint.
    pub fn endpoint_registration(&self, endpoint_slot: u32) -> Option<EndpointRegistration> {
        let guard = self.inner.lock().ok()?;
        guard
            .endpoints
            .get(&endpoint_slot)
            .map(|ep| Self::registration_of(ep, false))
    }

    /// Local host short id (`SourceHostShortId` of locally produced audio).
    #[inline]
    pub fn local_host_short_id(&self) -> HostShortId {
        self.local_short_id
    }

    /// Returns whether adaptive 5 ms CELT Opus fallback is enabled on the control plane.
    pub fn audio_opus_fallback_enabled(&self) -> bool {
        self.inner
            .lock()
            .map(|g| g.audio.opus_fallback_enabled)
            .unwrap_or(false)
    }

    /// Enables or disables adaptive 5 ms CELT Opus fallback, syncing all active TX codec
    /// selectors, recomputing `D_group`, updating `CAP_AUDIO_CODEC_OPUS` (Bit 8) in the
    /// advertised capability flags, and publishing a new state snapshot.
    pub fn set_audio_opus_fallback_enabled(&self, enabled: bool) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.config.audio_opus_fallback_enabled = enabled;
        guard.audio.set_opus_fallback_enabled(enabled);

        let mut caps = CapabilityFlags::from_wire(guard.state.capability_flags);
        if bundled_opus_enabled() && enabled {
            caps.insert(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        } else {
            caps.remove(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        }
        guard.state.capability_flags = caps.to_wire();

        let now = self.clock_source.now_us();
        self.update_group_delay_locked(&mut guard, now);
        Self::refresh_audio_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Updates reported hardware latency for a registered audio endpoint.
    pub fn update_audio_endpoint_latency(
        &self,
        endpoint_slot: u32,
        hw_latency_us: u32,
    ) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let Some(ep) = guard.endpoints.get_mut(&endpoint_slot) else {
            return Err(RuntimeError::InvalidArg("unknown endpoint_slot".into()));
        };
        ep.info.hw_latency_us = hw_latency_us;
        ep.atomics
            .hw_latency_us
            .store(hw_latency_us, std::sync::atomic::Ordering::Release);
        Self::sync_endpoints_and_publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Dispatches a control-plane intent, enforcing the Phase 5 AI Agent auth gate
    /// and advancing `generation` monotonically.
    pub fn dispatch_intent(&self, intent: &RuntimeIntent) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }

        let origin = intent.origin();
        let current_auth = AgentAuthLevel::from_u8(guard.state.active_agent_session.auth_level)
            .unwrap_or(AgentAuthLevel::Off);

        // Zero-trust AI Agent Gate:
        if origin == MdIntentOrigin::AiAgent {
            match current_auth {
                AgentAuthLevel::Off => {
                    return Err(RuntimeError::PermissionDenied(
                        "AI Agent intents rejected while AgentAuthLevel::Off",
                    ));
                }
                AgentAuthLevel::ObserveOnly => {
                    if !matches!(
                        intent.kind,
                        MdIntentKind::NoopPing | MdIntentKind::RequestSnapshot
                    ) {
                        return Err(RuntimeError::PermissionDenied(
                            "mutating AI Agent intent rejected in ObserveOnly mode",
                        ));
                    }
                }
                AgentAuthLevel::Interactive => {}
            }
        }

        // Zero-trust rule: only LocalUi or System may modify AgentAuthLevel.
        if intent.kind == MdIntentKind::AgentSetAuthLevel
            && !matches!(origin, MdIntentOrigin::LocalUi | MdIntentOrigin::System)
        {
            return Err(RuntimeError::PermissionDenied(
                "only local UI or system may change AgentAuthLevel",
            ));
        }

        if intent.is_dry_run() {
            return Ok(guard.state.generation);
        }

        match intent.kind {
            MdIntentKind::NoopPing | MdIntentKind::RequestSnapshot => {}
            MdIntentKind::ClockSample => {
                let offset_us = intent.int_arg0;
                let rtt_us = if intent.int_arg1 > 0 {
                    intent.int_arg1
                } else {
                    500
                };
                let now = guard.clock_engine.now_local_us();
                let t1 = now.saturating_sub(rtt_us);
                let t2 = t1.saturating_add(offset_us).saturating_add(rtt_us / 2);
                let t3 = t2;
                let sample = ProbeSample {
                    t1_us: t1,
                    t2_us: t2,
                    t3_us: t3,
                    t4_us: now,
                };
                let leader = HostShortId::from_raw(guard.clock_engine.snapshot().leader_short_id)
                    .unwrap_or_else(|| guard.config.host_id.short_id());
                guard.clock_engine.on_probe_reply(leader, sample);
                guard.state.clock = guard.clock_engine.snapshot();
            }
            MdIntentKind::AudioSetSyncGroup => {
                guard.state.audio.sync_group_active = intent.int_arg0 != 0;
            }
            MdIntentKind::AudioSetEndpointGain => {
                let slot = u32::try_from(intent.int_arg0)
                    .map_err(|_| RuntimeError::InvalidArg("negative endpoint slot".into()))?;
                let gain = intent.int_arg1.clamp(0, 100) as u8;
                if let Some(ep) = guard.endpoints.get_mut(&slot) {
                    ep.info.gain_percent = gain;
                    ep.atomics
                        .out_vol_pct
                        .store(gain, std::sync::atomic::Ordering::Relaxed);
                }
                guard.state.audio.endpoints =
                    guard.endpoints.values().map(|e| e.info.clone()).collect();
            }
            MdIntentKind::AudioSetEndpointMute => {
                let slot = u32::try_from(intent.int_arg0)
                    .map_err(|_| RuntimeError::InvalidArg("negative endpoint slot".into()))?;
                let muted = intent.int_arg1 != 0;
                if let Some(ep) = guard.endpoints.get_mut(&slot) {
                    ep.info.muted = muted;
                    ep.atomics
                        .muted
                        .store(u8::from(muted), std::sync::atomic::Ordering::Release);
                }
                guard.state.audio.endpoints =
                    guard.endpoints.values().map(|e| e.info.clone()).collect();
            }
            MdIntentKind::AudioSetCalibratedOffset => {
                let clamped = intent.int_arg0.clamp(-250_000, 250_000) as i32;
                guard.state.audio.calibrated_offset_us = clamped;
            }
            MdIntentKind::KvmSetPoolMode => {
                let raw = u8::try_from(intent.int_arg0)
                    .map_err(|_| RuntimeError::InvalidArg("invalid kvm pool mode".into()))?;
                let mode = KvmPoolMode::from_u8(raw)
                    .ok_or_else(|| RuntimeError::InvalidArg("unknown kvm pool mode".into()))?;
                guard.state.kvm.pool_mode = mode as u8;
            }
            MdIntentKind::KvmFocusHost => {
                if intent.payload.is_empty() {
                    guard.state.kvm.active_focus_host_id = guard.state.host_id.clone();
                } else {
                    let s = std::str::from_utf8(&intent.payload)
                        .map_err(|_| RuntimeError::InvalidArg("focus host not utf-8".into()))?;
                    let parsed = HostId::parse(s)
                        .map_err(|_| RuntimeError::InvalidArg("invalid focus host uuid".into()))?;
                    guard.state.kvm.active_focus_host_id = parsed.as_str().to_owned();
                }
            }
            MdIntentKind::KvmSetPollingRate => {
                let raw = u16::try_from(intent.int_arg0.clamp(0, u16::MAX as i64)).unwrap_or(1000);
                guard.state.kvm.polling_rate_hz = normalize_polling_rate_hz(raw);
            }
            MdIntentKind::ClipboardSetEnabled => {
                let enabled = intent.int_arg0 != 0;
                let cleared_act = guard
                    .synergy
                    .coordinator
                    .set_clipboard_sync_enabled(enabled);
                if let Some(act) = cleared_act {
                    debug_assert!(!act.triggers_file_receive());
                }
                Self::sync_synergy_snapshot_fields(&mut guard);
            }
            MdIntentKind::FileTransferCancel => {
                let transfer_id = intent.int_arg0 as u64;
                guard.synergy.cancel_transfer(transfer_id);
                Self::sync_synergy_snapshot_fields(&mut guard);
            }
            MdIntentKind::DisplaySetCalibrationActive => {
                guard.state.screen_calibration_active = intent.int_arg0 != 0;
            }
            MdIntentKind::AgentSetAuthLevel => {
                let raw = u8::try_from(intent.int_arg0)
                    .map_err(|_| RuntimeError::InvalidArg("invalid agent auth level".into()))?;
                let level = AgentAuthLevel::from_u8(raw)
                    .ok_or_else(|| RuntimeError::InvalidArg("unknown agent auth level".into()))?;
                guard.state.active_agent_session.auth_level = level as u8;
                if level == AgentAuthLevel::Off {
                    guard.state.active_agent_session.state = AgentSessionState::Idle as u8;
                    guard.state.active_agent_session.action_count = 0;
                }
            }
            MdIntentKind::AgentPauseSession => {
                guard.state.active_agent_session.state = AgentSessionState::PausedByHuman as u8;
            }
            MdIntentKind::AgentResumeSession => {
                if current_auth != AgentAuthLevel::Interactive {
                    return Err(RuntimeError::PermissionDenied(
                        "cannot resume agent session unless AgentAuthLevel::Interactive",
                    ));
                }
                if origin != MdIntentOrigin::LocalUi && !intent.is_user_confirmed() {
                    return Err(RuntimeError::PermissionDenied(
                        "resuming agent session requires local UI or user confirmation",
                    ));
                }
                guard.state.active_agent_session.state = AgentSessionState::Active as u8;
            }
            MdIntentKind::AgentRevokeSession => {
                guard.state.active_agent_session.state = AgentSessionState::Idle as u8;
                guard.state.active_agent_session.action_count = 0;
                guard.state.active_agent_session.agent_name.clear();
                guard.state.active_agent_session.target_host_id.clear();
                guard.state.active_agent_session.target_display_key.clear();
            }
            // Phase 1-3 subsystems acknowledged cleanly in Phase 0:
            MdIntentKind::PeerConnect
            | MdIntentKind::PeerDisconnect
            | MdIntentKind::PeerPairApprove
            | MdIntentKind::PeerUnpair
            | MdIntentKind::DisplayApplyTopology
            | MdIntentKind::DisplayDdcSetVcp => {}
        }

        if origin == MdIntentOrigin::AiAgent {
            guard.state.active_agent_session.action_count = guard
                .state
                .active_agent_session
                .action_count
                .saturating_add(1);
            guard.state.active_agent_session.last_action_mono_us =
                guard.clock_engine.now_local_us();
        }

        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Enables or disables the M6 v3 file transfer engine (`BLAKE3 + adaptive LZ4`),
    /// dynamically toggling `CAP_FILE_PULL_STREAM` (Bit 10) in advertised capability flags
    /// and publishing a new state snapshot.
    pub fn set_transfer_engine_v3_enabled(&self, enabled: bool) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.config.transfer_engine_v3_enabled = enabled;
        guard
            .synergy
            .coordinator
            .set_transfer_engine_v3_enabled(enabled);

        let mut caps = CapabilityFlags::from_wire(guard.state.capability_flags);
        if enabled {
            caps.insert(
                CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE
                    | CapabilityFlags::CAP_FILE_PULL_STREAM
                    | CapabilityFlags::CAP_CROSS_SCREEN_DRAG,
            );
        } else {
            caps.remove(CapabilityFlags::CAP_FILE_PULL_STREAM);
        }
        guard.state.capability_flags = caps.to_wire();

        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Returns whether the M6 v3 file transfer engine is currently enabled.
    pub fn transfer_engine_v3_enabled(&self) -> bool {
        self.inner
            .lock()
            .map(|g| g.synergy.coordinator.transfer_engine_v3_enabled())
            .unwrap_or(false)
    }

    /// Negotiates `V3` (BLAKE3 + adaptive LZ4) vs `V2Legacy` (SHA-256 raw) against raw peer
    /// capability flags.
    pub fn negotiate_transfer_protocol(&self, peer_caps_raw: u64) -> TransferProtocolMode {
        self.inner
            .lock()
            .map(|g| g.synergy.negotiate_peer_mode(peer_caps_raw))
            .unwrap_or(TransferProtocolMode::V2Legacy)
    }

    /// Evaluates a local OS clipboard change JSON payload through all 4 loop-free FSM layers
    /// (privacy filter, self-write echo guard, LWW Lamport clock, 3-tier content routing) and
    /// returns the JSON-encoded [`ClipboardRouteDecisionJson`].
    pub fn clipboard_observe_local_json(
        &self,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<String, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let resp = guard
            .synergy
            .observe_local_clipboard_json(req_json, now_mono_us)?;
        if Self::sync_synergy_snapshot_fields(&mut guard) {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(resp)
    }

    /// Ingests a remote clipboard JSON payload (`0x20` text, `0x21..0x23` blob, `0x24` file index,
    /// or `clear_file_index`), updates snapshot M6 fields when mutated, and returns the JSON
    /// [`ClipboardRemoteActionResponse`] with echo-guard status.
    pub fn clipboard_ingest_remote_json(
        &self,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<String, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let (resp, force_publish) = guard
            .synergy
            .ingest_remote_clipboard_json(req_json, now_mono_us)?;
        let changed = Self::sync_synergy_snapshot_fields(&mut guard);
        if force_publish || changed {
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(resp)
    }

    /// Explicitly clears any armed remote file index without triggering a file pull,
    /// updates snapshot fields, and bumps `generation`.
    pub fn clipboard_clear_remote_file_index(&self) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let act = guard
            .synergy
            .coordinator
            .clipboard_mut()
            .clear_remote_file_index();
        debug_assert!(!act.triggers_file_receive());
        Self::sync_synergy_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Validates a 64-hex clipboard file pull token against the 16-slot 600 s TTL pool in
    /// constant time, returning JSON [`AuthorizedFileTokenJson`] if valid.
    pub fn clipboard_validate_file_token(
        &self,
        token_hex: &str,
        now_mono_us: i64,
    ) -> Result<Option<String>, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard
            .synergy
            .validate_file_token_json(token_hex, now_mono_us)
    }

    /// Authorizes an isolated outbound cross-screen drag (`0x2B`, 30 s one-shot token) with
    /// zero clipboard pollution and returns JSON [`DragAuthorizeOutboundResponse`].
    pub fn drag_authorize_outbound_json(
        &self,
        req_json: &str,
        now_mono_us: i64,
    ) -> Result<String, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let default_host = guard.state.host_id.clone();
        guard
            .synergy
            .authorize_outbound_drag_json(&default_host, req_json, now_mono_us)
    }

    /// Validates an outbound drag token in constant time and consumes it (strictly one-shot,
    /// `0x2C`), returning JSON [`OutboundDragGrantJson`] on success.
    pub fn drag_validate_and_consume_token(
        &self,
        token_hex: &str,
        now_mono_us: i64,
    ) -> Result<Option<String>, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard
            .synergy
            .validate_and_consume_drag_token_json(token_hex, now_mono_us)
    }

    /// Revokes active cross-screen drag state (all drag slots if `drag_id` is `None`/empty,
    /// or matching session ID / token if specified).
    pub fn drag_revoke(&self, drag_id: Option<&str>) -> Result<(), RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.synergy.revoke_drag(drag_id);
        Ok(())
    }

    /// Registers or updates an active file transfer summary in the published runtime snapshot
    /// (updating `CoreStateSnapshot::transfers` and `MdCoreSnapshotPod.header.active_transfer_count`).
    pub fn transfer_register_or_update(
        &self,
        summary: TransferSummary,
    ) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.synergy.upsert_transfer_summary(summary);
        Self::sync_synergy_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Removes a completed or cancelled file transfer summary from the runtime snapshot.
    pub fn transfer_remove(&self, transfer_id: u64) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.synergy.remove_transfer_summary(transfer_id);
        Self::sync_synergy_snapshot_fields(&mut guard);
        Self::publish(&self.snapshot_store, &mut guard);
        Ok(guard.state.generation)
    }

    /// Enqueues an M6 [`ScheduledWireFrame`] directly into the TCP 49529 3-class DRR scheduler.
    pub fn drr_enqueue_scheduled_frame(
        &self,
        frame: ScheduledWireFrame,
    ) -> Result<(), RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.synergy.enqueue_scheduled_frame(frame);
        Ok(())
    }

    /// Enqueues a bulk frame (`priority`: `0` = P0, `1` = P1, `2` = P2) into the TCP 49529 DRR
    /// scheduler.
    pub fn drr_enqueue_bulk(
        &self,
        priority: u8,
        flow_id: u32,
        payload: Vec<u8>,
    ) -> Result<(), RuntimeError> {
        let bp = bulk_priority_from_u8(priority)?;
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        guard.synergy.enqueue_bulk(bp, flow_id, payload);
        Ok(())
    }

    /// Dequeues the next scheduled TCP 49529 bulk frame as `(priority_u8, flow_id, payload)`.
    pub fn drr_dequeue_bulk(&self) -> Result<Option<(u8, u32, Vec<u8>)>, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        Ok(guard
            .synergy
            .dequeue_bulk()
            .map(|f| (bulk_priority_to_u8(f.priority), f.flow, f.data)))
    }

    /// Drops all queued frames for `flow_id` from the TCP 49529 DRR scheduler.
    pub fn drr_cancel_flow(&self, flow_id: u32) -> Result<(), RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        let _ = guard.synergy.cancel_flow(flow_id);
        Ok(())
    }

    /// Returns current TCP 49529 DRR scheduler metrics (`p0/p1/p2_dequeued`, `queued_bytes`).
    pub fn drr_metrics(&self) -> Result<DrrMetrics, RuntimeError> {
        let guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if guard.state.shutdown {
            return Err(RuntimeError::NotInitialized);
        }
        Ok(guard.synergy.drr_metrics)
    }

    /// Pure cross-platform relative path sanitizer rejecting traversal, drive letters, UNC,
    /// control bytes, trailing spaces/dots, and Windows reserved device names.
    pub fn sanitize_relative_path(raw: &str) -> Result<String, PathSanitizeError> {
        midisplay_synergy::sanitize_relative_path(raw).map(|p| p.as_str().to_owned())
    }

    /// Pure 100% safe atomic non-overwrite staging commit helper (`std::fs::hard_link` + unlink
    /// with case-insensitive collision suffixing `<stem> (1).<ext>`).
    pub fn commit_staging_no_overwrite(
        staging_path: &Path,
        dest_dir: &Path,
        desired_name: &str,
    ) -> Result<PathBuf, CommitError> {
        AtomicStagingCommitter::commit_staging_no_overwrite(staging_path, dest_dir, desired_name)
    }

    /// Synchronizes M6 snapshot fields from `inner.synergy` into `inner.state`.
    /// Returns `true` if any snapshot field changed.
    fn sync_synergy_snapshot_fields(inner: &mut RuntimeInner) -> bool {
        let summary = inner.synergy.coordinator.snapshot_summary();
        let merged_transfers = inner.synergy.merged_transfer_summaries();
        let changed = inner.state.clipboard_sync_enabled != summary.clipboard_sync_enabled
            || inner.state.remote_file_armed != summary.remote_file_armed
            || inner.state.remote_file_item_count != summary.remote_file_item_count
            || inner.state.remote_file_known_bytes != summary.remote_file_known_bytes
            || inner.state.transfers != merged_transfers;

        inner.state.clipboard_sync_enabled = summary.clipboard_sync_enabled;
        inner.state.remote_file_armed = summary.remote_file_armed;
        inner.state.remote_file_item_count = summary.remote_file_item_count;
        inner.state.remote_file_known_bytes = summary.remote_file_known_bytes;
        inner.state.transfers = merged_transfers;
        changed
    }

    /// Idempotently shuts down the runtime and advances `generation` once.
    pub fn shutdown(&self) -> Result<u64, RuntimeError> {
        let mut guard = self
            .inner
            .lock()
            .map_err(|_| RuntimeError::Io("runtime mutex poisoned".into()))?;
        if !guard.state.shutdown {
            guard.state.shutdown = true;
            Self::publish(&self.snapshot_store, &mut guard);
        }
        Ok(guard.state.generation)
    }

    fn sync_endpoints_and_publish(store: &ArcSwap<CoreStateSnapshot>, inner: &mut RuntimeInner) {
        inner.state.audio.endpoints = inner.endpoints.values().map(|e| e.info.clone()).collect();
        Self::publish(store, inner);
    }

    fn publish(store: &ArcSwap<CoreStateSnapshot>, inner: &mut RuntimeInner) {
        inner.state.generation = inner.state.generation.saturating_add(1);
        store.store(Arc::new(inner.state.clone()));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use midisplay_clock::{ClockSourceId, HwEventTimestamp};
    use std::sync::atomic::{AtomicI64, Ordering};

    struct TestClock(AtomicI64);
    impl MonotonicClockSource for TestClock {
        fn now_us(&self) -> i64 {
            self.0.fetch_add(1_000, Ordering::SeqCst)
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

    fn make_runtime() -> CoreRuntime {
        let host_id = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
        let mut cfg = CoreRuntimeConfig::with_defaults(host_id, "MacBook-Pro", "macos");
        cfg.capability_flags = CapabilityFlags::CAP_SYNC_PLAYOUT_V3
            | CapabilityFlags::CAP_WINDOW_TELEPORT_RESERVED
            | CapabilityFlags::CAP_AGENT_CONTROL;
        CoreRuntime::new(cfg, Arc::new(TestClock(AtomicI64::new(5_000_000)))).unwrap()
    }

    #[test]
    fn initial_snapshot_schema_v1_and_reserved_bits_cleared() {
        let rt = make_runtime();
        let snap = rt.snapshot();
        assert_eq!(snap.schema_version, 1);
        assert_eq!(snap.generation, 1);
        assert_eq!(snap.abi_version, CORE_ABI_VERSION);
        // Phase 5/6 reserved bits stripped from advertised flags; Bit 8 follows `bundled-opus`;
        // M6 capabilities (`CAP_CLIPBOARD_TEXT_IMAGE | CAP_FILE_PULL_STREAM | CAP_CROSS_SCREEN_DRAG`)
        // are automatically advertised when `transfer_engine_v3_enabled` is true.
        let mut expected_caps = CapabilityFlags::CAP_SYNC_PLAYOUT_V3
            | CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE
            | CapabilityFlags::CAP_FILE_PULL_STREAM
            | CapabilityFlags::CAP_CROSS_SCREEN_DRAG;
        if bundled_opus_enabled() {
            expected_caps.insert(CapabilityFlags::CAP_AUDIO_CODEC_OPUS);
        }
        assert_eq!(snap.capability_flags, expected_caps.bits());

        let json = rt.snapshot_json(0).unwrap().unwrap();
        let parsed: CoreStateSnapshot = serde_json::from_str(&json).unwrap();
        assert_eq!(parsed, *snap);

        // Incremental skip when since_gen matches current generation.
        assert_eq!(rt.snapshot_json(1).unwrap(), None);
    }

    #[test]
    fn intents_advance_generation_monotonically_and_enforce_ai_gate() {
        let rt = make_runtime();

        // AI Agent rejected while auth_level == Off.
        let ai_ping = RuntimeIntent {
            kind: MdIntentKind::NoopPing,
            flags: MdIntentOrigin::AiAgent as u32,
            int_arg0: 0,
            int_arg1: 0,
            payload: Vec::new(),
        };
        assert!(matches!(
            rt.dispatch_intent(&ai_ping),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // RemotePeer cannot escalate AgentAuthLevel.
        let remote_escalate = RuntimeIntent {
            kind: MdIntentKind::AgentSetAuthLevel,
            flags: MdIntentOrigin::RemotePeer as u32,
            int_arg0: AgentAuthLevel::Interactive as i64,
            int_arg1: 0,
            payload: Vec::new(),
        };
        assert!(matches!(
            rt.dispatch_intent(&remote_escalate),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Local UI intents succeed and monotonically advance generation.
        let mut last_gen = rt.snapshot().generation;
        let intents = [
            RuntimeIntent {
                kind: MdIntentKind::NoopPing,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 0,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::AudioSetCalibratedOffset,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 12_500,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::ClipboardSetEnabled,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 0,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::DisplaySetCalibrationActive,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 1,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::KvmSetPoolMode,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: KvmPoolMode::PooledOpen as i64,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::KvmSetPollingRate,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 500,
                int_arg1: 0,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::ClockSample,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 2_000,
                int_arg1: 1_000,
                payload: Vec::new(),
            },
            RuntimeIntent {
                kind: MdIntentKind::AgentSetAuthLevel,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: AgentAuthLevel::Interactive as i64,
                int_arg1: 0,
                payload: Vec::new(),
            },
        ];

        for intent in &intents {
            let g = rt.dispatch_intent(intent).unwrap();
            assert!(g > last_gen);
            last_gen = g;
        }

        // Now AI Agent ping succeeds and bumps action_count.
        let g = rt.dispatch_intent(&ai_ping).unwrap();
        assert!(g > last_gen);
        let snap = rt.snapshot();
        assert_eq!(snap.audio.calibrated_offset_us, 12_500);
        assert!(!snap.clipboard_sync_enabled);
        assert!(snap.screen_calibration_active);
        assert_eq!(snap.kvm.pool_mode, KvmPoolMode::PooledOpen as u8);
        assert_eq!(snap.kvm.polling_rate_hz, 500);
        assert_eq!(snap.active_agent_session.action_count, 1);

        // Idempotent shutdown.
        let s1 = rt.shutdown().unwrap();
        let s2 = rt.shutdown().unwrap();
        assert_eq!(s1, s2);
        assert!(rt.snapshot().shutdown);
    }

    #[test]
    fn m6_v3_flag_negotiation_and_capability_toggle() {
        let rt = make_runtime();
        let cap_pull = CapabilityFlags::CAP_FILE_PULL_STREAM.bits();
        let cap_clip = CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE.bits();
        let cap_drag = CapabilityFlags::CAP_CROSS_SCREEN_DRAG.bits();

        assert!(rt.transfer_engine_v3_enabled());
        assert_ne!(rt.snapshot().capability_flags & cap_pull, 0);
        assert_ne!(rt.snapshot().capability_flags & cap_clip, 0);
        assert_ne!(rt.snapshot().capability_flags & cap_drag, 0);

        assert_eq!(
            rt.negotiate_transfer_protocol(cap_pull),
            TransferProtocolMode::V3
        );
        assert_eq!(
            rt.negotiate_transfer_protocol(0),
            TransferProtocolMode::V2Legacy
        );

        let g1 = rt.snapshot().generation;
        let g2 = rt.set_transfer_engine_v3_enabled(false).unwrap();
        assert!(g2 > g1);
        assert!(!rt.transfer_engine_v3_enabled());
        assert_eq!(rt.snapshot().capability_flags & cap_pull, 0);
        assert_eq!(
            rt.negotiate_transfer_protocol(cap_pull),
            TransferProtocolMode::V2Legacy
        );

        let g3 = rt.set_transfer_engine_v3_enabled(true).unwrap();
        assert!(g3 > g2);
        assert!(rt.transfer_engine_v3_enabled());
        assert_ne!(rt.snapshot().capability_flags & cap_pull, 0);
        assert_eq!(
            rt.negotiate_transfer_protocol(cap_pull),
            TransferProtocolMode::V3
        );
    }

    #[test]
    fn m6_clipboard_four_layers_drag_isolation_and_clear_index_invariant() {
        let rt = make_runtime();

        // Layer 1: privacy filter suppresses concealed macOS password manager item.
        let concealed_req = serde_json::to_string(&ClipboardObserveLocalRequest {
            formats: vec![
                "public.utf8-plain-text".into(),
                "org.nspasteboard.ConcealedType".into(),
            ],
            history_allowed: None,
            change_count: Some(1),
            payload: LocalClipboardPayloadJson::Text {
                text: "s3cr3t".into(),
            },
        })
        .unwrap();
        let resp: ClipboardRouteDecisionJson =
            serde_json::from_str(&rt.clipboard_observe_local_json(&concealed_req, 1_000).unwrap())
                .unwrap();
        assert_eq!(resp, ClipboardRouteDecisionJson::IgnorePrivacy);

        // Layer 2 & 3: remote text arms self-write echo guard; immediate echo is ignored once.
        let remote_text_req = serde_json::to_string(&ClipboardIngestRemoteRequest::Text {
            origin_host_id: "host-win".into(),
            logical_clock: 5,
            text: "hello from win".into(),
            expected_change_count: Some(10),
        })
        .unwrap();
        let remote_resp: ClipboardRemoteActionResponse = serde_json::from_str(
            &rt.clipboard_ingest_remote_json(&remote_text_req, 2_000)
                .unwrap(),
        )
        .unwrap();
        assert!(!remote_resp.triggers_file_receive);
        assert!(remote_resp.echo_guard_armed);
        assert!(matches!(
            remote_resp.action,
            ClipboardRemoteActionJson::ApplyText {
                logical_clock: 5,
                ..
            }
        ));

        let echo_req = serde_json::to_string(&ClipboardObserveLocalRequest {
            formats: vec!["public.utf8-plain-text".into()],
            history_allowed: Some(true),
            change_count: Some(11), // +1 multi-representation drift allowed
            payload: LocalClipboardPayloadJson::Text {
                text: "hello from win".into(),
            },
        })
        .unwrap();
        let echo_resp: ClipboardRouteDecisionJson =
            serde_json::from_str(&rt.clipboard_observe_local_json(&echo_req, 2_500).unwrap())
                .unwrap();
        assert_eq!(echo_resp, ClipboardRouteDecisionJson::IgnoreEcho);

        // Second genuine copy of identical text is sent (one-shot echo guard consumed).
        let genuine_resp: ClipboardRouteDecisionJson =
            serde_json::from_str(&rt.clipboard_observe_local_json(&echo_req, 3_000).unwrap())
                .unwrap();
        assert!(matches!(
            genuine_resp,
            ClipboardRouteDecisionJson::SendControlText { .. }
        ));

        // Layer 4: local file copy issues 64-hex pull token valid in 16-slot 600s pool.
        let files_req = serde_json::to_string(&ClipboardObserveLocalRequest {
            formats: vec!["public.file-url".into()],
            history_allowed: Some(true),
            change_count: Some(12),
            payload: LocalClipboardPayloadJson::Files {
                items: vec![FileIndexItem {
                    name: "deck.pdf".into(),
                    size_bytes: Some(8192),
                    is_dir: false,
                }],
                source_paths: vec!["/Users/demo/deck.pdf".into()],
            },
        })
        .unwrap();
        let files_resp: ClipboardRouteDecisionJson =
            serde_json::from_str(&rt.clipboard_observe_local_json(&files_req, 4_000).unwrap())
                .unwrap();
        let file_token = match files_resp {
            ClipboardRouteDecisionJson::SendFileIndex {
                token_hex,
                item_count,
                total_known_bytes,
                ..
            } => {
                assert_eq!(token_hex.len(), 64);
                assert_eq!(item_count, 1);
                assert_eq!(total_known_bytes, 8192);
                token_hex
            }
            other => panic!("expected SendFileIndex, got {other:?}"),
        };
        let validated_json = rt
            .clipboard_validate_file_token(&file_token, 4_500)
            .unwrap()
            .expect("valid file token");
        let validated: AuthorizedFileTokenJson = serde_json::from_str(&validated_json).unwrap();
        assert_eq!(validated.source_paths, vec!["/Users/demo/deck.pdf"]);

        // Arm remote file index -> updates snapshot fields.
        let arm_req = serde_json::to_string(&ClipboardIngestRemoteRequest::FileIndex {
            origin_host_id: "host-win".into(),
            logical_clock: 99,
            token_hex: "f".repeat(64),
            item_count: 3,
            total_known_bytes: 123_456,
            items: vec![FileIndexItem {
                name: "archive.tar".into(),
                size_bytes: Some(123_456),
                is_dir: false,
            }],
            issued_mono_us: 5_000,
            expires_mono_us: 605_000_000,
        })
        .unwrap();
        let arm_resp: ClipboardRemoteActionResponse =
            serde_json::from_str(&rt.clipboard_ingest_remote_json(&arm_req, 5_100).unwrap())
                .unwrap();
        assert!(!arm_resp.triggers_file_receive);
        let snap = rt.snapshot();
        assert!(snap.remote_file_armed);
        assert_eq!(snap.remote_file_item_count, 3);
        assert_eq!(snap.remote_file_known_bytes, 123_456);

        // Cross-screen drag 0x2B / 0x2C is physically isolated and does NOT disturb armed clipboard file index.
        let drag_req = serde_json::to_string(&DragAuthorizeOutboundRequest {
            session_id: 77,
            source_host_id: None,
            target_host_id: "host-win".into(),
            source_os: None,
            target_os: "windows".into(),
            items: vec![FileIndexItem {
                name: "shot.png".into(),
                size_bytes: Some(4096),
                is_dir: false,
            }],
            source_paths: vec!["/Users/demo/shot.png".into()],
        })
        .unwrap();
        let drag_resp: DragAuthorizeOutboundResponse =
            serde_json::from_str(&rt.drag_authorize_outbound_json(&drag_req, 6_000).unwrap())
                .unwrap();
        assert_eq!(drag_resp.sync_msg.direction, DragDirection::MacToWin);
        let drag_token = drag_resp
            .sync_msg
            .drag_token_hex
            .expect("drag token present");
        let grant_json = rt
            .drag_validate_and_consume_token(&drag_token, 6_500)
            .unwrap()
            .expect("first consume succeeds");
        let grant: OutboundDragGrantJson = serde_json::from_str(&grant_json).unwrap();
        assert_eq!(grant.session_id, 77);
        // One-shot: replay returns None.
        assert!(rt
            .drag_validate_and_consume_token(&drag_token, 6_600)
            .unwrap()
            .is_none());
        // Armed remote file index remained untouched!
        assert!(rt.snapshot().remote_file_armed);

        // Disabling clipboard via MdIntentKind::ClipboardSetEnabled clears armed index without pulling.
        let g_before = rt.snapshot().generation;
        let g_after = rt
            .dispatch_intent(&RuntimeIntent {
                kind: MdIntentKind::ClipboardSetEnabled,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 0,
                int_arg1: 0,
                payload: Vec::new(),
            })
            .unwrap();
        assert!(g_after > g_before);
        let snap2 = rt.snapshot();
        assert!(!snap2.clipboard_sync_enabled);
        assert!(!snap2.remote_file_armed);
        assert_eq!(snap2.remote_file_item_count, 0);
        assert_eq!(snap2.remote_file_known_bytes, 0);
    }

    #[test]
    fn m6_drr_preemption_and_file_transfer_cancel_intent() {
        let rt = make_runtime();

        // Register two active transfers and enqueue DRR bulk frames for them.
        rt.transfer_register_or_update(TransferSummary {
            transfer_id: 1001,
            item_count: 2,
            transferred_bytes: 1024,
            total_bytes: 8192,
        })
        .unwrap();
        rt.transfer_register_or_update(TransferSummary {
            transfer_id: 2002,
            item_count: 1,
            transferred_bytes: 0,
            total_bytes: 4096,
        })
        .unwrap();
        assert_eq!(rt.snapshot().transfers.len(), 2);

        rt.drr_enqueue_bulk(2, 1001, vec![0x22; 128]).unwrap();
        rt.drr_enqueue_bulk(1, 2002, vec![0x11; 64]).unwrap();
        rt.drr_enqueue_bulk(0, 9999, vec![0x00; 32]).unwrap();
        assert!(rt.drr_enqueue_bulk(3, 1, vec![1]).is_err());

        // P0 preempts P1 & P2.
        let (prio, flow, data) = rt.drr_dequeue_bulk().unwrap().expect("P0 frame");
        assert_eq!((prio, flow, data.len()), (0, 9999, 32));
        let m = rt.drr_metrics().unwrap();
        assert_eq!(m.p0_dequeued, 1);
        assert_eq!(m.queued_bytes, 192);

        // FileTransferCancel intent removes transfer 1001 AND cancels its DRR flow 1001.
        let gen_before = rt.snapshot().generation;
        let gen_after = rt
            .dispatch_intent(&RuntimeIntent {
                kind: MdIntentKind::FileTransferCancel,
                flags: MdIntentOrigin::LocalUi as u32,
                int_arg0: 1001,
                int_arg1: 0,
                payload: Vec::new(),
            })
            .unwrap();
        assert!(gen_after > gen_before);
        assert_eq!(rt.snapshot().transfers.len(), 1);
        assert_eq!(rt.snapshot().transfers[0].transfer_id, 2002);
        assert_eq!(rt.drr_metrics().unwrap().queued_bytes, 64);

        // Only flow 2002 remains in DRR queue.
        let (prio2, flow2, _) = rt.drr_dequeue_bulk().unwrap().expect("P1 frame");
        assert_eq!((prio2, flow2), (1, 2002));
        assert!(rt.drr_dequeue_bulk().unwrap().is_none());
        assert_eq!(rt.drr_metrics().unwrap().p1_dequeued, 1);
        assert_eq!(rt.drr_metrics().unwrap().queued_bytes, 0);
    }
}
