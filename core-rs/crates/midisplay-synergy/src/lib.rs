#![forbid(unsafe_code)]

//! M5 Symmetric KVM & Phase 5 AI Agent arbitration + M6 Loop-Free Clipboard FSM,
//! 4-Quadrant Drag Coordinator, Strict Path Sanitizer & Multi-Stream File Engine.

pub mod clipboard;
pub mod codec;
pub mod coordinator;
pub mod file_engine;
pub mod kvm;
pub mod path_sanitizer;

pub use clipboard::{
    ct_eq, generate_random_token_hex, AuthorizedFileToken, ClipboardClock, ClipboardFsm,
    ClipboardPrivacyFilter, ClipboardRemoteAction, ClipboardRouteDecision, ClipboardVersion,
    DragCoordinator, DragDirection, DragDropCommitMsg, DragError, DragInboundEvent,
    DragPullTrigger, DragSessionSyncMsg, DragSyncSubType, FileIndexItem, FileTokenPool,
    HostOsKind, InboundDragSession, LocalClipboardPayload, OutboundDragGrant,
    RemoteFileIndexPayload, SelfWriteGuard, SelfWriteToken, SynergyMsgType,
    CONTROL_TEXT_LIMIT_BYTES, DRAG_TOKEN_TTL_US, FILE_TOKEN_POOL_CAPACITY, FILE_TOKEN_TTL_US,
    SELF_WRITE_ECHO_TTL_US,
};
pub use codec::{
    is_incompressible_extension, is_incompressible_magic, negotiate_protocol_mode,
    AdaptiveLz4Codec, CodecError, DigestValue, HashAlgorithm, StreamCompressionState,
    StreamHasher, TransferProtocolMode, CHUNK_FLAGS_RESERVED_MDF3_MASK, CHUNK_FLAG_BATCH_ENTRIES,
    CHUNK_FLAG_RAW, ENTROPY_PROBE_BYTES, MAX_DECOMPRESSED_CHUNK_BYTES, MIN_COMPRESSION_RATIO_DEN,
    MIN_COMPRESSION_RATIO_NUM,
};
pub use coordinator::{M6SnapshotSummary, SynergyM6Coordinator};
pub use file_engine::{
    decode_small_file_batch, CreditWindow, FileChunkFrame, FileControlAction,
    FileCreditGrantPayload, FileEngineError, FileEntryEndPayload, FileEntryStartPayload,
    FileManifestEntry, FileManifestPayload, FilePullRequestPayload, FileReceiverSession,
    FileSenderSession, FileTransferEngine, IngestedChunk, M6TransferSummary, ResumeCheckpoint,
    ScheduledWireFrame, SenderFileEntry, SmallFileBatchEncoder, SmallFileBatchEntry,
    SynergyDrrScheduler, SynergyPriority, TransferStats, BATCH_FRAME_TARGET_BYTES,
    CHECKPOINT_INTERVAL_BYTES, CONCURRENT_CHUNK_BYTES, CREDIT_IDLE_RELEASE_US,
    DEFAULT_CREDIT_WINDOW_POSIX_BYTES, DEFAULT_CREDIT_WINDOW_WIN_BYTES, INITIAL_P1_BURST_BYTES,
    MAX_BATCH_ENTRIES, MAX_RECV_SLOTS, MAX_SEND_SLOTS, MAX_TOTAL_SLOTS,
    SMALL_FILE_BATCH_THRESHOLD, SMALL_TRANSFER_P1_THRESHOLD_BYTES, SOLO_CHUNK_BYTES,
};
pub use kvm::*;
pub use path_sanitizer::{
    resolve_safe_destination, sanitize_relative_path, sanitize_single_file_name,
    AtomicStagingCommitter, CommitError, PathSanitizeError, SanitizedRelPath,
    MAX_COLLISION_ATTEMPTS,
};

use midisplay_clock::{ClockSnapshot, UnifiedTimestampUs};
use midisplay_proto::{ActorId, ActorKind, AgentSessionState, HostId};
use serde::{Deserialize, Serialize};

/// USB HID Page 0x07 usage code wrapper.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(transparent)]
pub struct HidUsage(pub u16);

/// Symmetric KVM pooling mode.
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum KvmPoolMode {
    #[default]
    Locked = 0,
    PooledOpen = 1,
    PooledCursorLocked = 2,
}

impl KvmPoolMode {
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Locked),
            1 => Some(Self::PooledOpen),
            2 => Some(Self::PooledCursorLocked),
            _ => None,
        }
    }
}

/// Allowed KVM adaptive polling rates (Hz).
pub fn normalize_polling_rate_hz(hz: u16) -> u16 {
    match hz {
        0..=375 => 250,
        376..=750 => 500,
        _ => 1000,
    }
}

/// Synthetic input injection event emitted toward shell `InputSink`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InjectEvent {
    pub kind: u8,
    pub actor_kind: ActorKind,
    pub hid_usage: HidUsage,
    pub param1: i32,
    pub param2: i32,
    pub param3: i32,
    pub flags: u32,
    pub actor_id_short: u64,
}

/// Error returned by platform `InputSink`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum InjectError {
    PermissionDenied,
    SecureDesktopBlocked,
    BackendUnavailable,
}

/// Shell-implemented OS synthetic input injection backend.
pub trait InputSink: Send {
    fn inject(&mut self, batch: &[InjectEvent]) -> Result<(), InjectError>;
}

/// Shell-implemented clipboard backend.
pub trait ClipboardBackend: Send {
    fn write_mime(&mut self, mime: &str, bytes: &[u8]) -> Result<(), String>;
}

/// Shell-implemented file streaming backend.
pub trait FileIo: Send {
    fn read_chunk(&mut self, path: &str, offset: u64, out: &mut [u8]) -> Result<usize, String>;
}

/// Phase 5 reserved AI Agent control lease (zero runtime overhead in Phases 0-4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AgentControlLease {
    pub lease_id: u64,
    pub actor: ActorId,
    pub source_host_id: HostId,
    pub target_host_id: HostId,
    pub target_display_key: String,
    pub state: AgentSessionState,
    pub expires_mono_us: i64,
    pub action_count: u32,
}

/// Four-component total ordering arbitration key (`ActorKind::Human` always beats `AiAgent`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct ArbitrationKey {
    pub actor_kind: ActorKind,
    pub unified_ts: UnifiedTimestampUs,
    pub source_short_id: u32,
    pub seq: u32,
}

impl ArbitrationKey {
    #[inline]
    pub fn from_local_event(
        clock: &ClockSnapshot,
        actor_kind: ActorKind,
        local_mono_us: i64,
        source_short_id: u32,
        seq: u32,
    ) -> Self {
        Self {
            actor_kind,
            unified_ts: clock.local_to_unified_us(local_mono_us),
            source_short_id,
            seq,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn human_arbitration_key_always_preempts_ai_agent() {
        let snap = ClockSnapshot {
            epoch_id: 1,
            leader_short_id: 1,
            flags: ClockSnapshot::SYNCHRONIZED,
            uncertainty_us: 250,
            local_ref_us: 0,
            unified_ref_us: 0,
            skew_ppb: 0,
            generation: 1,
        };
        let human = ArbitrationKey::from_local_event(&snap, ActorKind::Human, 2_000_000, 2, 99);
        let agent = ArbitrationKey::from_local_event(&snap, ActorKind::AiAgent, 1_000_000, 1, 1);
        assert!(human < agent);
    }

    #[test]
    fn polling_rate_normalizes_to_supported_tiers() {
        assert_eq!(normalize_polling_rate_hz(125), 250);
        assert_eq!(normalize_polling_rate_hz(500), 500);
        assert_eq!(normalize_polling_rate_hz(1000), 1000);
    }
}
