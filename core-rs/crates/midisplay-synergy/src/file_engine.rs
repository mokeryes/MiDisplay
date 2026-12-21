//! M6 Multi-Stream File Transfer Engine (`0x25..=0x2C`), 3-Tier `P0 > P1 > P2` DRR
//! scheduling, small-file batching, credit-based backpressure, and `.midisplay-part`
//! byte-offset resume (RUST_CORE_SPEC §6.4.2, SIM-05).

use crate::clipboard::{ct_eq, HostOsKind, SynergyMsgType};
use crate::codec::{
    AdaptiveLz4Codec, CodecError, DigestValue, HashAlgorithm, StreamCompressionState, StreamHasher,
    TransferProtocolMode, CHUNK_FLAGS_RESERVED_MDF3_MASK, CHUNK_FLAG_BATCH_ENTRIES, CHUNK_FLAG_RAW,
    MAX_DECOMPRESSED_CHUNK_BYTES,
};
use crate::path_sanitizer::{sanitize_relative_path, PathSanitizeError, SanitizedRelPath};
use crate::FileIo;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, VecDeque};
use std::fmt;

/// Maximum concurrent outbound file transfer slots.
pub const MAX_SEND_SLOTS: usize = 4;
/// Maximum concurrent inbound file transfer slots.
pub const MAX_RECV_SLOTS: usize = 4;
/// Maximum combined concurrent transfer slots (`TrayProtocol::MaxTransferSlots = 8`).
pub const MAX_TOTAL_SLOTS: usize = 8;

/// Chunk size for a solo uncontested large file stream (256 KiB, aligned to `FramePool` Slab).
pub const SOLO_CHUNK_BYTES: usize = 256 * 1024;
/// Chunk size when multiple streams compete or a `P1` stream is queued (64 KiB).
pub const CONCURRENT_CHUNK_BYTES: usize = 64 * 1024;
/// Files strictly smaller than 32 KiB are eligible for small-file batching.
pub const SMALL_FILE_BATCH_THRESHOLD: usize = 32 * 1024;
/// Maximum target payload size of a packed small-file batch frame (256 KiB).
pub const BATCH_FRAME_TARGET_BYTES: usize = 256 * 1024;
/// Maximum number of entries allowed in a single batch frame.
pub const MAX_BATCH_ENTRIES: usize = 512;

/// Transfers `<= 32 MiB` stay in the `P1` fast lane for their entire lifetime.
pub const SMALL_TRANSFER_P1_THRESHOLD_BYTES: u64 = 32 * 1024 * 1024;
/// Large transfers receive a `2 MiB` initial `P1` burst before dropping to `P2`.
pub const INITIAL_P1_BURST_BYTES: u64 = 2 * 1024 * 1024;
/// `.midisplay-part` checkpoint interval (4 MiB).
pub const CHECKPOINT_INTERVAL_BYTES: u64 = 4 * 1024 * 1024;

/// Default disk-write credit window on Windows (4 MiB — guards `< 15 MiB` tray memory).
pub const DEFAULT_CREDIT_WINDOW_WIN_BYTES: usize = 4 * 1024 * 1024;
/// Default disk-write credit window on macOS/Linux/OHOS (8 MiB).
pub const DEFAULT_CREDIT_WINDOW_POSIX_BYTES: usize = 8 * 1024 * 1024;
/// Idle timeout after which transfer buffers/credit state may be released back to OS (10 s).
pub const CREDIT_IDLE_RELEASE_US: i64 = 10_000_000;

const SMALL_FILE_BATCH_MAGIC: [u8; 4] = *b"SFB1";
const DRR_P1_QUANTUM_BYTES: usize = 4 * CONCURRENT_CHUNK_BYTES; // 4:1 weight vs P2
const DRR_P2_QUANTUM_BYTES: usize = CONCURRENT_CHUNK_BYTES;

/// 3-tier M6 priority (`P0 > P1 > P2`).
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
pub enum SynergyPriority {
    /// Control frames, drag sync/drop, clipboard text & clipboard PNG (strict preempt).
    P0 = 0,
    /// Small transfers (`<= 32 MiB`) and initial `2 MiB` burst of large transfers (DRR weight 4).
    P1 = 1,
    /// Sustained large file streams after initial `2 MiB` burst (DRR weight 1).
    P2 = 2,
}

/// L2-clean scheduled wire frame emitted toward the runtime / transport layer.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScheduledWireFrame {
    pub priority: SynergyPriority,
    pub flow_id: u32,
    pub msg_type: SynergyMsgType,
    pub transfer_id: u64,
    pub payload: Vec<u8>,
}

/// Error returned by the M6 file engine.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FileEngineError {
    SendSlotsFull,
    RecvSlotsFull,
    DuplicateTransferId(u64),
    UnknownEntryId(u32),
    InvalidPath(PathSanitizeError),
    Codec(CodecError),
    InvalidBatchFrame(String),
    EntryTooLargeForBatch { size: usize, limit: usize },
    InsufficientCredit { requested: usize, available: usize },
    OffsetMismatch { expected: u64, actual: u64 },
    SizeMismatch { expected: u64, actual: u64 },
    DigestMismatch { expected: String, actual: String },
    ResumePrefixMismatch,
    NoActiveEntry,
    Io(String),
}

impl fmt::Display for FileEngineError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::SendSlotsFull => write!(f, "all {MAX_SEND_SLOTS} send slots are occupied"),
            Self::RecvSlotsFull => write!(f, "all {MAX_RECV_SLOTS} receive slots are occupied"),
            Self::DuplicateTransferId(id) => write!(f, "transfer_id {id} already active"),
            Self::UnknownEntryId(id) => write!(f, "unknown entry_id {id}"),
            Self::InvalidPath(e) => write!(f, "invalid transfer path: {e}"),
            Self::Codec(e) => write!(f, "codec error: {e}"),
            Self::InvalidBatchFrame(msg) => write!(f, "invalid small-file batch frame: {msg}"),
            Self::EntryTooLargeForBatch { size, limit } => {
                write!(f, "entry size {size} exceeds batch threshold {limit}")
            }
            Self::InsufficientCredit {
                requested,
                available,
            } => write!(
                f,
                "insufficient credit window: requested {requested}, available {available}"
            ),
            Self::OffsetMismatch { expected, actual } => {
                write!(f, "chunk offset mismatch: expected {expected}, got {actual}")
            }
            Self::SizeMismatch { expected, actual } => {
                write!(f, "entry size mismatch: expected {expected}, got {actual}")
            }
            Self::DigestMismatch { expected, actual } => {
                write!(
                    f,
                    "entry digest mismatch: expected {expected}, got {actual}"
                )
            }
            Self::ResumePrefixMismatch => write!(f, "resume prefix digest mismatch"),
            Self::NoActiveEntry => write!(f, "no active file entry"),
            Self::Io(msg) => write!(f, "file engine I/O error: {msg}"),
        }
    }
}

impl std::error::Error for FileEngineError {}

impl From<PathSanitizeError> for FileEngineError {
    fn from(value: PathSanitizeError) -> Self {
        Self::InvalidPath(value)
    }
}

impl From<CodecError> for FileEngineError {
    fn from(value: CodecError) -> Self {
        Self::Codec(value)
    }
}

// ---------------------------------------------------------------------------
// 3-Tier DRR Scheduler (P0 Strict Preempt > P1:P2 4:1)
// ---------------------------------------------------------------------------

/// L2-clean 3-tier scheduler: `P0` strictly preempts; `P1` and `P2` share bandwidth via
/// Deficit Round-Robin with 4:1 quantum weighting.
#[derive(Clone, Debug, Default)]
pub struct SynergyDrrScheduler {
    p0_queue: VecDeque<ScheduledWireFrame>,
    p1_queue: VecDeque<ScheduledWireFrame>,
    p2_queue: VecDeque<ScheduledWireFrame>,
    p1_deficit: usize,
    p2_deficit: usize,
    next_p1_turn: bool,
}

impl SynergyDrrScheduler {
    pub fn new() -> Self {
        Self {
            p0_queue: VecDeque::new(),
            p1_queue: VecDeque::new(),
            p2_queue: VecDeque::new(),
            p1_deficit: 0,
            p2_deficit: 0,
            next_p1_turn: true,
        }
    }

    pub fn enqueue(&mut self, frame: ScheduledWireFrame) {
        match frame.priority {
            SynergyPriority::P0 => self.p0_queue.push_back(frame),
            SynergyPriority::P1 => self.p1_queue.push_back(frame),
            SynergyPriority::P2 => self.p2_queue.push_back(frame),
        }
    }

    #[inline]
    pub fn has_p1_queued(&self) -> bool {
        !self.p1_queue.is_empty()
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.p0_queue.is_empty() && self.p1_queue.is_empty() && self.p2_queue.is_empty()
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.p0_queue.len() + self.p1_queue.len() + self.p2_queue.len()
    }

    /// Dequeues the next wire frame respecting `P0` strict preemption and `P1:P2` 4:1 DRR.
    pub fn dequeue(&mut self) -> Option<ScheduledWireFrame> {
        if let Some(p0) = self.p0_queue.pop_front() {
            return Some(p0);
        }

        if self.p1_queue.is_empty() && self.p2_queue.is_empty() {
            self.p1_deficit = 0;
            self.p2_deficit = 0;
            return None;
        }
        if self.p1_queue.is_empty() {
            self.p1_deficit = 0;
            return self.p2_queue.pop_front();
        }
        if self.p2_queue.is_empty() {
            self.p2_deficit = 0;
            return self.p1_queue.pop_front();
        }

        // Both P1 and P2 have queued frames: execute 4:1 DRR.
        loop {
            if self.next_p1_turn {
                let head_cost = self
                    .p1_queue
                    .front()
                    .map(|f| f.payload.len().max(1))
                    .unwrap_or(1);
                if self.p1_deficit < head_cost {
                    self.p1_deficit = self.p1_deficit.saturating_add(DRR_P1_QUANTUM_BYTES);
                }
                if self.p1_deficit >= head_cost {
                    self.p1_deficit -= head_cost;
                    let frame = self.p1_queue.pop_front();
                    if self.p1_deficit == 0
                        || self
                            .p1_queue
                            .front()
                            .is_some_and(|next| next.payload.len().max(1) > self.p1_deficit)
                    {
                        self.next_p1_turn = false;
                    }
                    return frame;
                }
                self.next_p1_turn = false;
            } else {
                let head_cost = self
                    .p2_queue
                    .front()
                    .map(|f| f.payload.len().max(1))
                    .unwrap_or(1);
                if self.p2_deficit < head_cost {
                    self.p2_deficit = self.p2_deficit.saturating_add(DRR_P2_QUANTUM_BYTES);
                }
                if self.p2_deficit >= head_cost {
                    self.p2_deficit -= head_cost;
                    let frame = self.p2_queue.pop_front();
                    if self.p2_deficit == 0
                        || self
                            .p2_queue
                            .front()
                            .is_some_and(|next| next.payload.len().max(1) > self.p2_deficit)
                    {
                        self.next_p1_turn = true;
                    }
                    return frame;
                }
                self.next_p1_turn = true;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Small-File Batch Codec (`CHUNK_FLAG_BATCH_ENTRIES`)
// ---------------------------------------------------------------------------

/// One small file entry packed into a `CHUNK_FLAG_BATCH_ENTRIES` `0x28` frame.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SmallFileBatchEntry {
    pub entry_id: u32,
    pub rel_path: String,
    pub file_bytes: Vec<u8>,
    pub digest_hex: String,
}

impl SmallFileBatchEntry {
    /// Serialized wire overhead + payload size inside an uncompressed `SFB1` batch block.
    fn encoded_len(&self) -> usize {
        4 + 2 + self.rel_path.len() + 2 + self.digest_hex.len() + 4 + self.file_bytes.len()
    }
}

/// Packs multiple small files (`< 32 KiB`) into a single `<= 256 KiB` batch block.
#[derive(Clone, Debug)]
pub struct SmallFileBatchEncoder {
    target_bytes: usize,
    entries: Vec<SmallFileBatchEntry>,
    encoded_bytes: usize,
}

impl Default for SmallFileBatchEncoder {
    fn default() -> Self {
        Self::new(BATCH_FRAME_TARGET_BYTES)
    }
}

impl SmallFileBatchEncoder {
    pub fn new(target_bytes: usize) -> Self {
        Self {
            target_bytes: target_bytes.clamp(1024, MAX_DECOMPRESSED_CHUNK_BYTES),
            entries: Vec::new(),
            encoded_bytes: 6, // 4B magic + 2B entry_count
        }
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.entries.len()
    }

    #[inline]
    pub fn raw_encoded_bytes(&self) -> usize {
        if self.entries.is_empty() {
            0
        } else {
            self.encoded_bytes
        }
    }

    /// Returns `true` if `entry` is eligible (`< 32 KiB`) and fits inside the current batch.
    pub fn can_fit(&self, entry: &SmallFileBatchEntry) -> bool {
        if entry.file_bytes.len() >= SMALL_FILE_BATCH_THRESHOLD {
            return false;
        }
        if self.entries.len() >= MAX_BATCH_ENTRIES {
            return false;
        }
        if entry.rel_path.len() > u16::MAX as usize || entry.digest_hex.len() > u16::MAX as usize {
            return false;
        }
        self.encoded_bytes.saturating_add(entry.encoded_len()) <= self.target_bytes
    }

    /// Appends a small-file entry to the current batch.
    pub fn push(&mut self, entry: SmallFileBatchEntry) -> Result<(), FileEngineError> {
        if entry.file_bytes.len() >= SMALL_FILE_BATCH_THRESHOLD {
            return Err(FileEngineError::EntryTooLargeForBatch {
                size: entry.file_bytes.len(),
                limit: SMALL_FILE_BATCH_THRESHOLD,
            });
        }
        if !self.can_fit(&entry) {
            return Err(FileEngineError::InvalidBatchFrame(
                "batch frame capacity exceeded".to_owned(),
            ));
        }
        self.encoded_bytes += entry.encoded_len();
        self.entries.push(entry);
        Ok(())
    }

    /// Encodes all buffered entries into a single wire payload + `chunk_flags`
    /// (with `CHUNK_FLAG_BATCH_ENTRIES` set and optional adaptive LZ4 compression).
    pub fn finish_frame(&mut self, codec: &mut AdaptiveLz4Codec) -> Option<(Vec<u8>, u8, usize)> {
        if self.entries.is_empty() {
            return None;
        }
        let mut raw = Vec::with_capacity(self.encoded_bytes);
        raw.extend_from_slice(&SMALL_FILE_BATCH_MAGIC);
        raw.extend_from_slice(&(self.entries.len() as u16).to_be_bytes());
        for entry in self.entries.drain(..) {
            raw.extend_from_slice(&entry.entry_id.to_be_bytes());
            raw.extend_from_slice(&(entry.rel_path.len() as u16).to_be_bytes());
            raw.extend_from_slice(entry.rel_path.as_bytes());
            raw.extend_from_slice(&(entry.digest_hex.len() as u16).to_be_bytes());
            raw.extend_from_slice(entry.digest_hex.as_bytes());
            raw.extend_from_slice(&(entry.file_bytes.len() as u32).to_be_bytes());
            raw.extend_from_slice(&entry.file_bytes);
        }
        self.encoded_bytes = 6;

        let raw_len = raw.len();
        let (wire_payload, lz4_flags) = codec.compress_chunk(&raw);
        let chunk_flags = (lz4_flags & !CHUNK_FLAGS_RESERVED_MDF3_MASK) | CHUNK_FLAG_BATCH_ENTRIES;
        Some((wire_payload, chunk_flags, raw_len))
    }
}

/// Decodes a `CHUNK_FLAG_BATCH_ENTRIES` payload with strict bounds validation.
pub fn decode_small_file_batch(
    payload: &[u8],
    chunk_flags: u8,
) -> Result<Vec<SmallFileBatchEntry>, FileEngineError> {
    if (chunk_flags & CHUNK_FLAGS_RESERVED_MDF3_MASK) != 0 {
        return Err(FileEngineError::Codec(CodecError::ReservedFlagsSet(
            chunk_flags,
        )));
    }
    if (chunk_flags & CHUNK_FLAG_BATCH_ENTRIES) == 0 {
        return Err(FileEngineError::InvalidBatchFrame(
            "CHUNK_FLAG_BATCH_ENTRIES not set".to_owned(),
        ));
    }

    let raw = AdaptiveLz4Codec::decompress_chunk(
        payload,
        chunk_flags & !CHUNK_FLAG_BATCH_ENTRIES,
        MAX_DECOMPRESSED_CHUNK_BYTES,
    )?;

    if raw.len() < 6 {
        return Err(FileEngineError::InvalidBatchFrame(
            "batch payload shorter than 6-byte header".to_owned(),
        ));
    }
    if raw[0..4] != SMALL_FILE_BATCH_MAGIC {
        return Err(FileEngineError::InvalidBatchFrame(
            "invalid small-file batch magic".to_owned(),
        ));
    }
    let entry_count = u16::from_be_bytes([raw[4], raw[5]]) as usize;
    if entry_count == 0 || entry_count > MAX_BATCH_ENTRIES {
        return Err(FileEngineError::InvalidBatchFrame(format!(
            "entry count {entry_count} out of bounds 1..={MAX_BATCH_ENTRIES}"
        )));
    }

    let mut pos = 6usize;
    let mut entries = Vec::with_capacity(entry_count);

    for _ in 0..entry_count {
        if pos + 6 > raw.len() {
            return Err(FileEngineError::InvalidBatchFrame(
                "truncated entry header".to_owned(),
            ));
        }
        let entry_id = u32::from_be_bytes([raw[pos], raw[pos + 1], raw[pos + 2], raw[pos + 3]]);
        let path_len = u16::from_be_bytes([raw[pos + 4], raw[pos + 5]]) as usize;
        pos += 6;

        if pos + path_len + 2 > raw.len() {
            return Err(FileEngineError::InvalidBatchFrame(
                "truncated entry path".to_owned(),
            ));
        }
        let rel_path = std::str::from_utf8(&raw[pos..pos + path_len])
            .map_err(|_| FileEngineError::InvalidBatchFrame("invalid UTF-8 rel_path".to_owned()))?
            .to_owned();
        pos += path_len;

        let digest_len = u16::from_be_bytes([raw[pos], raw[pos + 1]]) as usize;
        pos += 2;
        if pos + digest_len + 4 > raw.len() {
            return Err(FileEngineError::InvalidBatchFrame(
                "truncated entry digest".to_owned(),
            ));
        }
        let digest_hex = std::str::from_utf8(&raw[pos..pos + digest_len])
            .map_err(|_| {
                FileEngineError::InvalidBatchFrame("invalid UTF-8 digest_hex".to_owned())
            })?
            .to_owned();
        pos += digest_len;

        let data_len =
            u32::from_be_bytes([raw[pos], raw[pos + 1], raw[pos + 2], raw[pos + 3]]) as usize;
        pos += 4;
        if data_len >= SMALL_FILE_BATCH_THRESHOLD || pos + data_len > raw.len() {
            return Err(FileEngineError::InvalidBatchFrame(
                "truncated or oversized entry data".to_owned(),
            ));
        }
        let file_bytes = raw[pos..pos + data_len].to_vec();
        pos += data_len;

        entries.push(SmallFileBatchEntry {
            entry_id,
            rel_path,
            file_bytes,
            digest_hex,
        });
    }

    if pos != raw.len() {
        return Err(FileEngineError::InvalidBatchFrame(
            "trailing unparsed bytes in batch frame".to_owned(),
        ));
    }

    Ok(entries)
}

// ---------------------------------------------------------------------------
// Credit Window & Resume State
// ---------------------------------------------------------------------------

/// Disk-rate backpressure credit window (`4 MiB` Windows / `8 MiB` POSIX, 10s idle release).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CreditWindow {
    pub max_bytes: usize,
    pub in_flight_bytes: usize,
    pub granted_bytes: u64,
    pub last_activity_mono_us: i64,
}

impl CreditWindow {
    pub fn new(max_bytes: usize, now_mono_us: i64) -> Self {
        Self {
            max_bytes: max_bytes.max(1),
            in_flight_bytes: 0,
            granted_bytes: 0,
            last_activity_mono_us: now_mono_us,
        }
    }

    /// Creates a platform-sized default credit window (`4 MiB` Windows, `8 MiB` POSIX).
    pub fn for_os(os: HostOsKind, now_mono_us: i64) -> Self {
        let cap = match os {
            HostOsKind::Windows => DEFAULT_CREDIT_WINDOW_WIN_BYTES,
            HostOsKind::MacOs | HostOsKind::Linux | HostOsKind::Ohos => {
                DEFAULT_CREDIT_WINDOW_POSIX_BYTES
            }
        };
        Self::new(cap, now_mono_us)
    }

    #[inline]
    pub fn available_credit(&self) -> usize {
        self.max_bytes.saturating_sub(self.in_flight_bytes)
    }

    #[inline]
    pub fn can_send(&self, bytes: usize) -> bool {
        bytes > 0 && bytes <= self.available_credit()
    }

    /// Consumes credit when emitting a chunk onto the wire.
    pub fn consume(&mut self, bytes: usize, now_mono_us: i64) -> Result<(), FileEngineError> {
        let avail = self.available_credit();
        if bytes > avail {
            return Err(FileEngineError::InsufficientCredit {
                requested: bytes,
                available: avail,
            });
        }
        self.in_flight_bytes = self.in_flight_bytes.saturating_add(bytes);
        self.last_activity_mono_us = now_mono_us;
        Ok(())
    }

    /// Applies an incoming `0x2A FileCreditGrant` from the receiver.
    pub fn apply_grant(&mut self, delta_bytes: usize, now_mono_us: i64) {
        self.in_flight_bytes = self.in_flight_bytes.saturating_sub(delta_bytes);
        self.granted_bytes = self.granted_bytes.saturating_add(delta_bytes as u64);
        self.last_activity_mono_us = now_mono_us;
    }

    /// Returns `true` when idle for `>= 10 s` with zero bytes in flight, signaling buffer release.
    #[inline]
    pub fn should_release_idle(&self, now_mono_us: i64) -> bool {
        self.in_flight_bytes == 0
            && now_mono_us.saturating_sub(self.last_activity_mono_us) >= CREDIT_IDLE_RELEASE_US
    }
}

/// `.midisplay-part` byte-offset resume checkpoint recorded every `4 MiB`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ResumeCheckpoint {
    pub transfer_id: u64,
    pub entry_id: u32,
    pub resume_offset_bytes: u64,
    pub prefix_digest_hex: String,
    pub protocol_mode: TransferProtocolMode,
}

// ---------------------------------------------------------------------------
// Wire Payload Models (`0x25..=0x2A`)
// ---------------------------------------------------------------------------

/// `0x25 FilePullRequest` payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FilePullRequestPayload {
    pub transfer_id: u64,
    pub token_hex: String,
    pub is_drag_token: bool,
    pub resume_checkpoint: Option<ResumeCheckpoint>,
    pub initial_credit_bytes: u32,
}

/// One entry descriptor inside `0x26 FileManifest`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileManifestEntry {
    pub entry_id: u32,
    pub rel_path: String,
    pub size_bytes: u64,
    pub is_dir: bool,
}

/// `0x26 FileManifest` payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileManifestPayload {
    pub transfer_id: u64,
    pub protocol_mode: TransferProtocolMode,
    pub entries: Vec<FileManifestEntry>,
    pub total_bytes: u64,
}

/// `0x27 FileEntryStart` payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileEntryStartPayload {
    pub transfer_id: u64,
    pub entry_id: u32,
    pub rel_path: String,
    pub size_bytes: u64,
    pub resume_offset_bytes: u64,
    pub resume_accepted: bool,
}

/// `0x28 FileChunk` payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileChunkFrame {
    pub transfer_id: u64,
    pub entry_id: u32,
    pub offset_bytes: u64,
    pub chunk_flags: u8,
    pub raw_len: u32,
    pub payload: Vec<u8>,
}

/// `0x29 FileEntryEnd` payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileEntryEndPayload {
    pub transfer_id: u64,
    pub entry_id: u32,
    pub total_bytes: u64,
    pub digest_hex: String,
    pub protocol_mode: TransferProtocolMode,
}

/// Control action carried inside `0x2A FileCreditGrant`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum FileControlAction {
    CreditGrant,
    Pause,
    Resume,
    Cancel,
}

/// `0x2A FileCreditGrant` / transfer control payload.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileCreditGrantPayload {
    pub transfer_id: u64,
    pub delta_bytes: u32,
    pub action: FileControlAction,
}

// ---------------------------------------------------------------------------
// FileSenderSession & FileReceiverSession
// ---------------------------------------------------------------------------

/// Transfer statistics tracked on sender/receiver sessions.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct TransferStats {
    pub bytes_received: u64,
    pub retransmitted_bytes: u64,
    pub compressed_wire_bytes: u64,
    pub raw_payload_bytes: u64,
    pub batch_frames_received: u64,
    pub lz4_skipped_streams: u64,
    pub entries_completed: u32,
    pub checkpoints_recorded: u64,
}

/// Sender-side file descriptor for one manifest item.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SenderFileEntry {
    pub entry_id: u32,
    pub rel_path: String,
    pub size_bytes: u64,
}

/// Outbound file streaming session with credit backpressure, adaptive chunking, LZ4,
/// and verified byte-offset resume.
#[derive(Clone, Debug)]
pub struct FileSenderSession {
    pub transfer_id: u64,
    pub flow_id: u32,
    pub protocol_mode: TransferProtocolMode,
    entries: Vec<SenderFileEntry>,
    current_entry_idx: usize,
    current_offset: u64,
    total_bytes: u64,
    sent_bytes: u64,
    retransmitted_bytes: u64,
    credit_window: CreditWindow,
    codec: AdaptiveLz4Codec,
    codec_skip_counted: bool,
    hasher: StreamHasher,
    paused: bool,
    cancelled: bool,
    completed: bool,
    resume_rejected: bool,
    compressed_wire_bytes: u64,
    raw_payload_bytes: u64,
    batch_frames_sent: u64,
    lz4_skipped_streams: u64,
}

impl FileSenderSession {
    pub fn new(
        transfer_id: u64,
        flow_id: u32,
        protocol_mode: TransferProtocolMode,
        entries: Vec<SenderFileEntry>,
        initial_credit_bytes: usize,
        now_mono_us: i64,
    ) -> Self {
        let total_bytes: u64 = entries.iter().map(|e| e.size_bytes).sum();
        let first_name = entries
            .first()
            .map(|e| e.rel_path.as_str())
            .unwrap_or_default();
        let codec = AdaptiveLz4Codec::new(protocol_mode, first_name);
        let codec_skip_counted = codec.is_bypassed();
        let lz4_skipped_streams = u64::from(codec_skip_counted);
        Self {
            transfer_id,
            flow_id,
            protocol_mode,
            entries,
            current_entry_idx: 0,
            current_offset: 0,
            total_bytes,
            sent_bytes: 0,
            retransmitted_bytes: 0,
            credit_window: CreditWindow::new(initial_credit_bytes, now_mono_us),
            codec,
            codec_skip_counted,
            hasher: StreamHasher::for_mode(protocol_mode),
            paused: false,
            cancelled: false,
            completed: false,
            resume_rejected: false,
            compressed_wire_bytes: 0,
            raw_payload_bytes: 0,
            batch_frames_sent: 0,
            lz4_skipped_streams,
        }
    }

    #[inline]
    pub fn current_entry(&self) -> Option<&SenderFileEntry> {
        self.entries.get(self.current_entry_idx)
    }

    #[inline]
    pub fn current_offset(&self) -> u64 {
        self.current_offset
    }

    #[inline]
    pub fn total_bytes(&self) -> u64 {
        self.total_bytes
    }

    #[inline]
    pub fn sent_bytes(&self) -> u64 {
        self.sent_bytes
    }

    #[inline]
    pub fn retransmitted_bytes(&self) -> u64 {
        self.retransmitted_bytes
    }

    #[inline]
    pub fn resume_rejected(&self) -> bool {
        self.resume_rejected
    }

    #[inline]
    pub fn compressed_wire_bytes(&self) -> u64 {
        self.compressed_wire_bytes
    }

    #[inline]
    pub fn raw_payload_bytes(&self) -> u64 {
        self.raw_payload_bytes
    }

    #[inline]
    pub fn batch_frames_sent(&self) -> u64 {
        self.batch_frames_sent
    }

    #[inline]
    pub fn lz4_skipped_streams(&self) -> u64 {
        self.lz4_skipped_streams
    }

    #[inline]
    pub fn credit_window(&self) -> &CreditWindow {
        &self.credit_window
    }

    #[inline]
    pub fn item_count(&self) -> u32 {
        self.entries.len().min(u32::MAX as usize) as u32
    }

    /// Adaptive priority: `P1` for small transfers (`<= 32 MiB`) or initial `2 MiB` burst;
    /// `P2` for sustained large streams beyond `2 MiB`.
    #[inline]
    pub fn current_priority(&self) -> SynergyPriority {
        if self.total_bytes <= SMALL_TRANSFER_P1_THRESHOLD_BYTES
            || self.sent_bytes < INITIAL_P1_BURST_BYTES
        {
            SynergyPriority::P1
        } else {
            SynergyPriority::P2
        }
    }

    /// Dynamic chunk size: `256 KiB` when solo and no `P1` queued, else `64 KiB`.
    #[inline]
    pub fn chunk_size(&self, concurrent_active_streams: usize, p1_queued: bool) -> usize {
        if concurrent_active_streams <= 1 && !p1_queued {
            SOLO_CHUNK_BYTES
        } else {
            CONCURRENT_CHUNK_BYTES
        }
    }

    pub fn set_paused(&mut self, paused: bool) {
        self.paused = paused;
    }

    pub fn cancel(&mut self) {
        self.cancelled = true;
    }

    pub fn is_cancelled(&self) -> bool {
        self.cancelled
    }

    pub fn is_completed(&self) -> bool {
        self.completed
    }

    /// Applies a `0x2A FileCreditGrant`, immediately unblocking backpressure.
    pub fn apply_credit_grant(&mut self, delta_bytes: usize, now_mono_us: i64) {
        self.credit_window.apply_grant(delta_bytes, now_mono_us);
    }

    /// Handles a `0x25` resume request for `entry_id` at `resume_offset_bytes`.
    ///
    /// Verifies `prefix_digest_hex` against `prefix_bytes` (`0..resume_offset_bytes`).
    /// - On match: seeks directly to `resume_offset_bytes` with `retransmitted_bytes == 0`,
    ///   warming the running `StreamHasher` with the verified prefix and returning `Ok(true)`.
    /// - On mismatch: falls back to offset `0`, sets `resume_rejected = true`, and returns `Ok(false)`.
    pub fn apply_resume_request(
        &mut self,
        entry_id: u32,
        resume_offset_bytes: u64,
        prefix_digest_hex: &str,
        prefix_bytes: &[u8],
    ) -> Result<bool, FileEngineError> {
        let Some(idx) = self.entries.iter().position(|e| e.entry_id == entry_id) else {
            return Err(FileEngineError::UnknownEntryId(entry_id));
        };
        let entry_size = self.entries[idx].size_bytes;
        self.select_entry_index(idx);

        if resume_offset_bytes == 0
            || resume_offset_bytes > entry_size
            || prefix_bytes.len() as u64 != resume_offset_bytes
        {
            self.resume_rejected = true;
            self.current_offset = 0;
            self.hasher = StreamHasher::for_mode(self.protocol_mode);
            return Ok(false);
        }

        let mut prefix_hasher = StreamHasher::for_mode(self.protocol_mode);
        prefix_hasher.update(prefix_bytes);
        let computed_hex = prefix_hasher.clone_snapshot_hex();

        if ct_eq(computed_hex.as_bytes(), prefix_digest_hex.as_bytes()) {
            self.current_offset = resume_offset_bytes;
            self.sent_bytes = self.sent_bytes.max(resume_offset_bytes);
            self.hasher = prefix_hasher;
            self.resume_rejected = false;
            // Warm codec magic/entropy decision on prefix if still pending probe.
            if self.codec.state() == StreamCompressionState::PendingProbe && !prefix_bytes.is_empty()
            {
                let mut probe_codec =
                    AdaptiveLz4Codec::new(self.protocol_mode, &self.entries[idx].rel_path);
                let _ = probe_codec.compress_chunk(
                    &prefix_bytes[..prefix_bytes.len().min(crate::codec::ENTROPY_PROBE_BYTES)],
                );
                self.codec = probe_codec;
                if self.codec.is_bypassed() && !self.codec_skip_counted {
                    self.codec_skip_counted = true;
                    self.lz4_skipped_streams += 1;
                }
            }
            Ok(true)
        } else {
            self.resume_rejected = true;
            self.current_offset = 0;
            self.hasher = StreamHasher::for_mode(self.protocol_mode);
            Ok(false)
        }
    }

    fn select_entry_index(&mut self, idx: usize) {
        self.current_entry_idx = idx;
        self.current_offset = 0;
        self.hasher = StreamHasher::for_mode(self.protocol_mode);
        if let Some(entry) = self.entries.get(idx) {
            self.codec = AdaptiveLz4Codec::new(self.protocol_mode, &entry.rel_path);
            self.codec_skip_counted = self.codec.is_bypassed();
            if self.codec_skip_counted {
                self.lz4_skipped_streams += 1;
            }
        }
    }

    /// Emits the next `0x28 FileChunk` from an in-memory file slice, strictly enforcing the
    /// credit window (returns `Ok(None)` when paused, cancelled, complete, or `available_credit == 0`).
    pub fn next_chunk_from_slice(
        &mut self,
        file_data: &[u8],
        concurrent_active_streams: usize,
        p1_queued: bool,
        now_mono_us: i64,
    ) -> Result<Option<FileChunkFrame>, FileEngineError> {
        if self.paused || self.cancelled || self.completed {
            return Ok(None);
        }
        let Some(entry) = self.entries.get(self.current_entry_idx) else {
            self.completed = true;
            return Ok(None);
        };
        let entry_id = entry.entry_id;
        let entry_size = entry.size_bytes;

        if self.current_offset >= entry_size {
            return Ok(None);
        }
        let avail_credit = self.credit_window.available_credit();
        if avail_credit == 0 {
            return Ok(None);
        }

        let remaining = usize::try_from(entry_size - self.current_offset).unwrap_or(usize::MAX);
        let want = self
            .chunk_size(concurrent_active_streams, p1_queued)
            .min(remaining)
            .min(avail_credit);

        let start = self.current_offset as usize;
        let end = start.saturating_add(want);
        if end > file_data.len() {
            return Err(FileEngineError::Io(
                "file slice shorter than manifest entry size".to_owned(),
            ));
        }

        let raw_slice = &file_data[start..end];
        self.emit_raw_slice(entry_id, raw_slice, now_mono_us)
            .map(Some)
    }

    /// Emits the next `0x28 FileChunk` using the shell-provided [`FileIo`] trait.
    pub fn next_chunk_from_io(
        &mut self,
        io: &mut dyn FileIo,
        source_path: &str,
        concurrent_active_streams: usize,
        p1_queued: bool,
        now_mono_us: i64,
    ) -> Result<Option<FileChunkFrame>, FileEngineError> {
        if self.paused || self.cancelled || self.completed {
            return Ok(None);
        }
        let Some(entry) = self.entries.get(self.current_entry_idx) else {
            self.completed = true;
            return Ok(None);
        };
        let entry_id = entry.entry_id;
        let entry_size = entry.size_bytes;

        if self.current_offset >= entry_size {
            return Ok(None);
        }
        let avail_credit = self.credit_window.available_credit();
        if avail_credit == 0 {
            return Ok(None);
        }

        let remaining = usize::try_from(entry_size - self.current_offset).unwrap_or(usize::MAX);
        let want = self
            .chunk_size(concurrent_active_streams, p1_queued)
            .min(remaining)
            .min(avail_credit);

        let mut buf = vec![0u8; want];
        let n = io
            .read_chunk(source_path, self.current_offset, &mut buf)
            .map_err(FileEngineError::Io)?;
        if n == 0 {
            return Err(FileEngineError::Io("unexpected EOF from FileIo".to_owned()));
        }
        buf.truncate(n);
        self.emit_raw_slice(entry_id, &buf, now_mono_us).map(Some)
    }

    fn emit_raw_slice(
        &mut self,
        entry_id: u32,
        raw_slice: &[u8],
        now_mono_us: i64,
    ) -> Result<FileChunkFrame, FileEngineError> {
        let offset = self.current_offset;
        self.credit_window.consume(raw_slice.len(), now_mono_us)?;
        self.hasher.update(raw_slice);

        let (wire_payload, chunk_flags) = self.codec.compress_chunk(raw_slice);
        if self.codec.is_bypassed() && !self.codec_skip_counted {
            self.codec_skip_counted = true;
            self.lz4_skipped_streams += 1;
        }

        self.current_offset = self.current_offset.saturating_add(raw_slice.len() as u64);
        self.sent_bytes = self.sent_bytes.saturating_add(raw_slice.len() as u64);
        self.raw_payload_bytes = self
            .raw_payload_bytes
            .saturating_add(raw_slice.len() as u64);
        self.compressed_wire_bytes = self
            .compressed_wire_bytes
            .saturating_add(wire_payload.len() as u64);

        Ok(FileChunkFrame {
            transfer_id: self.transfer_id,
            entry_id,
            offset_bytes: offset,
            chunk_flags,
            raw_len: raw_slice.len() as u32,
            payload: wire_payload,
        })
    }

    /// Finalizes the current entry and produces its `0x29 FileEntryEnd` digest message,
    /// advancing to the next entry in the manifest.
    pub fn finish_current_entry(&mut self) -> Result<FileEntryEndPayload, FileEngineError> {
        let Some(entry) = self.entries.get(self.current_entry_idx) else {
            return Err(FileEngineError::NoActiveEntry);
        };
        if self.current_offset != entry.size_bytes {
            return Err(FileEngineError::SizeMismatch {
                expected: entry.size_bytes,
                actual: self.current_offset,
            });
        }
        let entry_id = entry.entry_id;
        let total_bytes = entry.size_bytes;
        let digest = self.hasher.clone_snapshot();

        let next_idx = self.current_entry_idx + 1;
        if next_idx < self.entries.len() {
            self.select_entry_index(next_idx);
        } else {
            self.current_entry_idx = next_idx;
            self.completed = true;
        }

        Ok(FileEntryEndPayload {
            transfer_id: self.transfer_id,
            entry_id,
            total_bytes,
            digest_hex: digest.to_hex(),
            protocol_mode: self.protocol_mode,
        })
    }

    /// Packs a batch of eligible small files (`< 32 KiB`) into a single `0x28` batch frame
    /// respecting credit backpressure. Returns `Ok(Some((frame, entries_packed)))` or `Ok(None)`
    /// if backpressured / empty.
    pub fn emit_small_file_batch(
        &mut self,
        pending_entries: &[SmallFileBatchEntry],
        now_mono_us: i64,
    ) -> Result<Option<(FileChunkFrame, usize)>, FileEngineError> {
        if self.paused || self.cancelled || pending_entries.is_empty() {
            return Ok(None);
        }
        let avail_credit = self.credit_window.available_credit();
        if avail_credit == 0 {
            return Ok(None);
        }

        let target = BATCH_FRAME_TARGET_BYTES.min(avail_credit);
        let mut encoder = SmallFileBatchEncoder::new(target);
        let mut packed = 0usize;

        for entry in pending_entries {
            if encoder.can_fit(entry) {
                encoder.push(entry.clone())?;
                packed += 1;
            } else {
                break;
            }
        }
        if packed == 0 {
            return Ok(None);
        }

        let mut batch_codec = AdaptiveLz4Codec::new_for_batch(self.protocol_mode);
        let Some((wire_payload, chunk_flags, raw_len)) = encoder.finish_frame(&mut batch_codec)
        else {
            return Ok(None);
        };

        self.credit_window.consume(raw_len, now_mono_us)?;
        self.sent_bytes = self.sent_bytes.saturating_add(raw_len as u64);
        self.raw_payload_bytes = self.raw_payload_bytes.saturating_add(raw_len as u64);
        self.compressed_wire_bytes = self
            .compressed_wire_bytes
            .saturating_add(wire_payload.len() as u64);
        self.batch_frames_sent += 1;

        let first_id = pending_entries[0].entry_id;
        Ok(Some((
            FileChunkFrame {
                transfer_id: self.transfer_id,
                entry_id: first_id,
                offset_bytes: 0,
                chunk_flags,
                raw_len: raw_len as u32,
                payload: wire_payload,
            },
            packed,
        )))
    }
}

/// Output produced when [`FileReceiverSession::ingest_chunk`] processes a `0x28 FileChunk`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum IngestedChunk {
    Data {
        entry_id: u32,
        offset_bytes: u64,
        plain_bytes: Vec<u8>,
        new_checkpoint: Option<ResumeCheckpoint>,
    },
    SmallFileBatch {
        entries: Vec<(SanitizedRelPath, SmallFileBatchEntry)>,
    },
}

/// Inbound file streaming session with strict path sanitization, running BLAKE3/SHA-256
/// verification, `4 MiB` checkpoints, and `0x2A` credit grant emission.
#[derive(Clone, Debug)]
pub struct FileReceiverSession {
    pub transfer_id: u64,
    pub protocol_mode: TransferProtocolMode,
    total_expected_bytes: u64,
    total_expected_items: u32,
    active_entry_id: Option<u32>,
    active_rel_path: Option<SanitizedRelPath>,
    active_offset: u64,
    active_expected_size: u64,
    active_lz4_skip_counted: bool,
    hasher: StreamHasher,
    last_checkpoint_offset: u64,
    last_checkpoint: Option<ResumeCheckpoint>,
    credit_window: CreditWindow,
    pending_credit_to_grant: usize,
    stats: TransferStats,
    cancelled: bool,
}

impl FileReceiverSession {
    pub fn new(
        transfer_id: u64,
        protocol_mode: TransferProtocolMode,
        total_expected_items: u32,
        total_expected_bytes: u64,
        local_os: HostOsKind,
        now_mono_us: i64,
    ) -> Self {
        Self {
            transfer_id,
            protocol_mode,
            total_expected_bytes,
            total_expected_items,
            active_entry_id: None,
            active_rel_path: None,
            active_offset: 0,
            active_expected_size: 0,
            active_lz4_skip_counted: false,
            hasher: StreamHasher::for_mode(protocol_mode),
            last_checkpoint_offset: 0,
            last_checkpoint: None,
            credit_window: CreditWindow::for_os(local_os, now_mono_us),
            pending_credit_to_grant: 0,
            stats: TransferStats::default(),
            cancelled: false,
        }
    }

    #[inline]
    pub fn stats(&self) -> &TransferStats {
        &self.stats
    }

    #[inline]
    pub fn last_checkpoint(&self) -> Option<&ResumeCheckpoint> {
        self.last_checkpoint.as_ref()
    }

    #[inline]
    pub fn active_offset(&self) -> u64 {
        self.active_offset
    }

    #[inline]
    pub fn total_expected_bytes(&self) -> u64 {
        self.total_expected_bytes
    }

    #[inline]
    pub fn total_expected_items(&self) -> u32 {
        self.total_expected_items
    }

    #[inline]
    pub fn credit_window(&self) -> &CreditWindow {
        &self.credit_window
    }

    pub fn cancel(&mut self) {
        self.cancelled = true;
    }

    pub fn is_cancelled(&self) -> bool {
        self.cancelled
    }

    /// Restores receiver state from a persisted `.midisplay-part` checkpoint and its on-disk
    /// prefix bytes so resumed chunks continue seamlessly with `retransmitted_bytes == 0`.
    pub fn restore_from_checkpoint(
        &mut self,
        rel_path: &str,
        expected_size: u64,
        checkpoint: ResumeCheckpoint,
        prefix_bytes: &[u8],
    ) -> Result<SanitizedRelPath, FileEngineError> {
        let sanitized = sanitize_relative_path(rel_path)?;
        if prefix_bytes.len() as u64 != checkpoint.resume_offset_bytes {
            return Err(FileEngineError::ResumePrefixMismatch);
        }
        let mut restored_hasher = StreamHasher::for_mode(checkpoint.protocol_mode);
        restored_hasher.update(prefix_bytes);
        let computed = restored_hasher.clone_snapshot_hex();
        if !ct_eq(computed.as_bytes(), checkpoint.prefix_digest_hex.as_bytes()) {
            return Err(FileEngineError::ResumePrefixMismatch);
        }

        self.protocol_mode = checkpoint.protocol_mode;
        self.active_entry_id = Some(checkpoint.entry_id);
        self.active_rel_path = Some(sanitized.clone());
        self.active_offset = checkpoint.resume_offset_bytes;
        self.active_expected_size = expected_size;
        self.active_lz4_skip_counted = false;
        self.hasher = restored_hasher;
        self.last_checkpoint_offset = checkpoint.resume_offset_bytes;
        self.last_checkpoint = Some(checkpoint);
        Ok(sanitized)
    }

    /// Starts (or resumes) receiving an entry from `0x27 FileEntryStart`.
    /// Validates `start.rel_path` strictly via `path_sanitizer`.
    pub fn start_entry(
        &mut self,
        start: &FileEntryStartPayload,
    ) -> Result<SanitizedRelPath, FileEngineError> {
        let sanitized = sanitize_relative_path(&start.rel_path)?;

        if start.resume_accepted && start.resume_offset_bytes > 0 {
            if start.resume_offset_bytes > start.size_bytes {
                return Err(FileEngineError::SizeMismatch {
                    expected: start.size_bytes,
                    actual: start.resume_offset_bytes,
                });
            }
            if self.active_entry_id == Some(start.entry_id)
                && self.active_offset == start.resume_offset_bytes
            {
                self.active_rel_path = Some(sanitized.clone());
                self.active_expected_size = start.size_bytes;
                return Ok(sanitized);
            }
            return Err(FileEngineError::OffsetMismatch {
                expected: self.active_offset,
                actual: start.resume_offset_bytes,
            });
        }

        // Fallback to offset 0 (e.g. fresh entry or rejected resume).
        if self.active_entry_id == Some(start.entry_id) && self.active_offset > 0 {
            self.stats.retransmitted_bytes = self
                .stats
                .retransmitted_bytes
                .saturating_add(self.active_offset);
        }
        self.active_entry_id = Some(start.entry_id);
        self.active_rel_path = Some(sanitized.clone());
        self.active_offset = 0;
        self.active_expected_size = start.size_bytes;
        self.active_lz4_skip_counted = false;
        self.hasher = StreamHasher::for_mode(self.protocol_mode);
        self.last_checkpoint_offset = 0;
        Ok(sanitized)
    }

    /// Ingests a `0x28 FileChunk` (either normal data chunk or `CHUNK_FLAG_BATCH_ENTRIES` batch).
    pub fn ingest_chunk(
        &mut self,
        frame: &FileChunkFrame,
        now_mono_us: i64,
    ) -> Result<IngestedChunk, FileEngineError> {
        if (frame.chunk_flags & CHUNK_FLAG_BATCH_ENTRIES) != 0 {
            let entries = decode_small_file_batch(&frame.payload, frame.chunk_flags)?;
            let algo = HashAlgorithm::for_mode(self.protocol_mode);
            let mut verified = Vec::with_capacity(entries.len());
            let mut batch_raw_bytes = 0u64;
            let mut batch_container_bytes = 6usize;

            for entry in entries {
                let sanitized = sanitize_relative_path(&entry.rel_path)?;
                let actual_hex = StreamHasher::hash_oneshot(algo, &entry.file_bytes).to_hex();
                if !ct_eq(actual_hex.as_bytes(), entry.digest_hex.as_bytes()) {
                    return Err(FileEngineError::DigestMismatch {
                        expected: entry.digest_hex,
                        actual: actual_hex,
                    });
                }
                batch_container_bytes = batch_container_bytes.saturating_add(entry.encoded_len());
                batch_raw_bytes = batch_raw_bytes.saturating_add(entry.file_bytes.len() as u64);
                verified.push((sanitized, entry));
            }

            // Reject spoofed `frame.raw_len` that could otherwise inflate credit grants or stats.
            let claimed_raw_len = frame.raw_len as u64;
            if claimed_raw_len != batch_container_bytes as u64 && claimed_raw_len != batch_raw_bytes
            {
                return Err(FileEngineError::SizeMismatch {
                    expected: batch_container_bytes as u64,
                    actual: claimed_raw_len,
                });
            }
            let verified_grant = usize::try_from(claimed_raw_len).unwrap_or(usize::MAX);
            self.stats.batch_frames_received += 1;
            self.stats.entries_completed = self
                .stats
                .entries_completed
                .saturating_add(verified.len() as u32);
            self.stats.bytes_received = self.stats.bytes_received.saturating_add(batch_raw_bytes);
            self.stats.raw_payload_bytes =
                self.stats.raw_payload_bytes.saturating_add(claimed_raw_len);
            self.stats.compressed_wire_bytes = self
                .stats
                .compressed_wire_bytes
                .saturating_add(frame.payload.len() as u64);
            self.pending_credit_to_grant =
                self.pending_credit_to_grant.saturating_add(verified_grant);
            self.credit_window.last_activity_mono_us = now_mono_us;

            return Ok(IngestedChunk::SmallFileBatch { entries: verified });
        }

        let Some(entry_id) = self.active_entry_id else {
            return Err(FileEngineError::NoActiveEntry);
        };
        if frame.entry_id != entry_id {
            return Err(FileEngineError::UnknownEntryId(frame.entry_id));
        }
        if frame.offset_bytes != self.active_offset {
            return Err(FileEngineError::OffsetMismatch {
                expected: self.active_offset,
                actual: frame.offset_bytes,
            });
        }

        let plain = AdaptiveLz4Codec::decompress_chunk(
            &frame.payload,
            frame.chunk_flags,
            MAX_DECOMPRESSED_CHUNK_BYTES,
        )?;

        let new_offset = self
            .active_offset
            .checked_add(plain.len() as u64)
            .ok_or(FileEngineError::SizeMismatch {
                expected: self.active_expected_size,
                actual: u64::MAX,
            })?;
        if new_offset > self.active_expected_size {
            return Err(FileEngineError::SizeMismatch {
                expected: self.active_expected_size,
                actual: new_offset,
            });
        }

        if (frame.chunk_flags & CHUNK_FLAG_RAW) != 0 && !self.active_lz4_skip_counted {
            self.active_lz4_skip_counted = true;
            self.stats.lz4_skipped_streams += 1;
        }

        self.hasher.update(&plain);
        self.active_offset = new_offset;
        self.stats.bytes_received = self.stats.bytes_received.saturating_add(plain.len() as u64);
        self.stats.raw_payload_bytes = self
            .stats
            .raw_payload_bytes
            .saturating_add(plain.len() as u64);
        self.stats.compressed_wire_bytes = self
            .stats
            .compressed_wire_bytes
            .saturating_add(frame.payload.len() as u64);
        self.pending_credit_to_grant = self.pending_credit_to_grant.saturating_add(plain.len());
        self.credit_window.last_activity_mono_us = now_mono_us;

        let new_checkpoint = if self
            .active_offset
            .saturating_sub(self.last_checkpoint_offset)
            >= CHECKPOINT_INTERVAL_BYTES
        {
            self.last_checkpoint_offset = self.active_offset;
            let cp = ResumeCheckpoint {
                transfer_id: self.transfer_id,
                entry_id,
                resume_offset_bytes: self.active_offset,
                prefix_digest_hex: self.hasher.clone_snapshot_hex(),
                protocol_mode: self.protocol_mode,
            };
            self.last_checkpoint = Some(cp.clone());
            self.stats.checkpoints_recorded += 1;
            Some(cp)
        } else {
            None
        };

        Ok(IngestedChunk::Data {
            entry_id,
            offset_bytes: frame.offset_bytes,
            plain_bytes: plain,
            new_checkpoint,
        })
    }

    /// Emits a `0x2A FileCreditGrant` for all consumed/flushed bytes since the last grant.
    pub fn take_credit_grant(&mut self, now_mono_us: i64) -> Option<FileCreditGrantPayload> {
        if self.pending_credit_to_grant == 0 {
            return None;
        }
        let delta = self.pending_credit_to_grant.min(u32::MAX as usize) as u32;
        self.pending_credit_to_grant -= delta as usize;
        self.credit_window.apply_grant(delta as usize, now_mono_us);
        Some(FileCreditGrantPayload {
            transfer_id: self.transfer_id,
            delta_bytes: delta,
            action: FileControlAction::CreditGrant,
        })
    }

    /// Finalizes the active entry on `0x29 FileEntryEnd`, verifying total bytes and digest.
    pub fn finish_entry(&mut self, end: &FileEntryEndPayload) -> Result<DigestValue, FileEngineError> {
        let Some(entry_id) = self.active_entry_id else {
            return Err(FileEngineError::NoActiveEntry);
        };
        if end.entry_id != entry_id {
            return Err(FileEngineError::UnknownEntryId(end.entry_id));
        }
        if end.total_bytes != self.active_expected_size {
            return Err(FileEngineError::SizeMismatch {
                expected: self.active_expected_size,
                actual: end.total_bytes,
            });
        }
        if self.active_offset != self.active_expected_size {
            return Err(FileEngineError::SizeMismatch {
                expected: self.active_expected_size,
                actual: self.active_offset,
            });
        }
        let actual_digest = self.hasher.clone_snapshot();
        let actual_hex = actual_digest.to_hex();
        if !ct_eq(actual_hex.as_bytes(), end.digest_hex.as_bytes()) {
            return Err(FileEngineError::DigestMismatch {
                expected: end.digest_hex.clone(),
                actual: actual_hex,
            });
        }

        self.stats.entries_completed = self.stats.entries_completed.saturating_add(1);
        self.active_entry_id = None;
        self.active_rel_path = None;
        self.active_offset = 0;
        self.active_expected_size = 0;
        self.last_checkpoint_offset = 0;
        Ok(actual_digest)
    }
}

// ---------------------------------------------------------------------------
// FileTransferEngine (4 Send + 4 Recv = 8 Slot Manager)
// ---------------------------------------------------------------------------

/// Summary of one active M6 file transfer slot for snapshot export.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct M6TransferSummary {
    pub transfer_id: u64,
    pub is_outbound: bool,
    pub item_count: u32,
    pub transferred_bytes: u64,
    pub total_bytes: u64,
    pub protocol_mode: TransferProtocolMode,
}

/// Manages up to 4 concurrent outbound + 4 concurrent inbound transfers (`<= 8` total)
/// together with a `P0 > P1 > P2` DRR frame scheduler.
#[derive(Clone, Debug, Default)]
pub struct FileTransferEngine {
    send_slots: BTreeMap<u64, FileSenderSession>,
    recv_slots: BTreeMap<u64, FileReceiverSession>,
    scheduler: SynergyDrrScheduler,
}

impl FileTransferEngine {
    pub fn new() -> Self {
        Self::default()
    }

    #[inline]
    pub fn active_send_count(&self) -> usize {
        self.send_slots.len()
    }

    #[inline]
    pub fn active_recv_count(&self) -> usize {
        self.recv_slots.len()
    }

    #[inline]
    pub fn active_total_count(&self) -> usize {
        self.send_slots.len() + self.recv_slots.len()
    }

    #[inline]
    pub fn scheduler(&self) -> &SynergyDrrScheduler {
        &self.scheduler
    }

    #[inline]
    pub fn scheduler_mut(&mut self) -> &mut SynergyDrrScheduler {
        &mut self.scheduler
    }

    /// Registers a new outbound sender session, enforcing `MAX_SEND_SLOTS = 4`.
    pub fn open_send_session(&mut self, session: FileSenderSession) -> Result<(), FileEngineError> {
        if self.send_slots.contains_key(&session.transfer_id) {
            return Err(FileEngineError::DuplicateTransferId(session.transfer_id));
        }
        if self.send_slots.len() >= MAX_SEND_SLOTS || self.active_total_count() >= MAX_TOTAL_SLOTS {
            return Err(FileEngineError::SendSlotsFull);
        }
        self.send_slots.insert(session.transfer_id, session);
        Ok(())
    }

    /// Registers a new inbound receiver session, enforcing `MAX_RECV_SLOTS = 4`.
    pub fn open_recv_session(
        &mut self,
        session: FileReceiverSession,
    ) -> Result<(), FileEngineError> {
        if self.recv_slots.contains_key(&session.transfer_id) {
            return Err(FileEngineError::DuplicateTransferId(session.transfer_id));
        }
        if self.recv_slots.len() >= MAX_RECV_SLOTS || self.active_total_count() >= MAX_TOTAL_SLOTS {
            return Err(FileEngineError::RecvSlotsFull);
        }
        self.recv_slots.insert(session.transfer_id, session);
        Ok(())
    }

    pub fn send_session(&self, transfer_id: u64) -> Option<&FileSenderSession> {
        self.send_slots.get(&transfer_id)
    }

    pub fn send_session_mut(&mut self, transfer_id: u64) -> Option<&mut FileSenderSession> {
        self.send_slots.get_mut(&transfer_id)
    }

    pub fn recv_session(&self, transfer_id: u64) -> Option<&FileReceiverSession> {
        self.recv_slots.get(&transfer_id)
    }

    pub fn recv_session_mut(&mut self, transfer_id: u64) -> Option<&mut FileReceiverSession> {
        self.recv_slots.get_mut(&transfer_id)
    }

    /// Removes a completed or cancelled transfer from either send or receive slots.
    pub fn close_transfer(&mut self, transfer_id: u64) -> bool {
        let removed_send = self.send_slots.remove(&transfer_id).is_some();
        let removed_recv = self.recv_slots.remove(&transfer_id).is_some();
        removed_send || removed_recv
    }

    /// Cancels and removes a transfer by ID.
    pub fn cancel_transfer(&mut self, transfer_id: u64) -> bool {
        if let Some(s) = self.send_slots.get_mut(&transfer_id) {
            s.cancel();
        }
        if let Some(r) = self.recv_slots.get_mut(&transfer_id) {
            r.cancel();
        }
        self.close_transfer(transfer_id)
    }

    /// Exports sorted summaries of all active send and receive transfers (`<= 8` entries).
    pub fn active_transfer_summaries(&self) -> Vec<M6TransferSummary> {
        let mut out = Vec::with_capacity(self.active_total_count());
        for s in self.send_slots.values() {
            out.push(M6TransferSummary {
                transfer_id: s.transfer_id,
                is_outbound: true,
                item_count: s.item_count(),
                transferred_bytes: s.sent_bytes(),
                total_bytes: s.total_bytes(),
                protocol_mode: s.protocol_mode,
            });
        }
        for r in self.recv_slots.values() {
            out.push(M6TransferSummary {
                transfer_id: r.transfer_id,
                is_outbound: false,
                item_count: r.total_expected_items(),
                transferred_bytes: r.stats().bytes_received,
                total_bytes: r.total_expected_bytes(),
                protocol_mode: r.protocol_mode,
            });
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn drr_scheduler_p0_preempts_and_p1_p2_obey_4_to_1_ratio() {
        let mut sched = SynergyDrrScheduler::new();

        for i in 0..8u64 {
            sched.enqueue(ScheduledWireFrame {
                priority: SynergyPriority::P2,
                flow_id: 2,
                msg_type: SynergyMsgType::FileChunk,
                transfer_id: 200,
                payload: vec![0u8; CONCURRENT_CHUNK_BYTES],
            });
            sched.enqueue(ScheduledWireFrame {
                priority: SynergyPriority::P1,
                flow_id: 1,
                msg_type: SynergyMsgType::FileChunk,
                transfer_id: 100 + i,
                payload: vec![0u8; CONCURRENT_CHUNK_BYTES],
            });
        }
        // Enqueue P0 clipboard PNG last — must still dequeue first!
        sched.enqueue(ScheduledWireFrame {
            priority: SynergyPriority::P0,
            flow_id: 0,
            msg_type: SynergyMsgType::ClipboardBlobChunk,
            transfer_id: 1,
            payload: vec![0x89, b'P', b'N', b'G'],
        });

        let first = sched.dequeue().expect("P0 frame");
        assert_eq!(first.priority, SynergyPriority::P0);

        // Next 5 frames: 4 P1 + 1 P2
        let mut p1_cnt = 0;
        let mut p2_cnt = 0;
        for _ in 0..5 {
            match sched.dequeue().unwrap().priority {
                SynergyPriority::P1 => p1_cnt += 1,
                SynergyPriority::P2 => p2_cnt += 1,
                SynergyPriority::P0 => unreachable!(),
            }
        }
        assert_eq!(p1_cnt, 4);
        assert_eq!(p2_cnt, 1);
    }

    #[test]
    fn small_file_batch_round_trips_and_compresses_source_over_2_5x() {
        let mut entries = Vec::new();
        let mut total_src_bytes = 0usize;
        for i in 0..40u32 {
            let content = format!(
                "// file {i}\npub fn module_{i}(x: u64) -> u64 {{ let mut s = x; for k in 0..64 {{ s = s.wrapping_add(k); }} s }}\n"
            )
            .repeat(8);
            let bytes = content.into_bytes();
            total_src_bytes += bytes.len();
            let digest_hex = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &bytes).to_hex();
            entries.push(SmallFileBatchEntry {
                entry_id: i + 1,
                rel_path: format!("src/mod_{i}.rs"),
                file_bytes: bytes,
                digest_hex,
            });
        }

        let mut enc = SmallFileBatchEncoder::default();
        for e in &entries {
            enc.push(e.clone()).expect("push small entry");
        }
        let mut codec = AdaptiveLz4Codec::new_for_batch(TransferProtocolMode::V3);
        let (wire, flags, raw_len) = enc.finish_frame(&mut codec).expect("batch frame");

        assert_ne!(flags & CHUNK_FLAG_BATCH_ENTRIES, 0);
        assert_eq!(flags & CHUNK_FLAGS_RESERVED_MDF3_MASK, 0);
        assert!(
            total_src_bytes as f64 / wire.len() as f64 > 2.5,
            "expected > 2.5x batch compression ratio, got {:.2}x (raw_len={raw_len}, wire={})",
            total_src_bytes as f64 / wire.len() as f64,
            wire.len()
        );

        let decoded = decode_small_file_batch(&wire, flags).expect("decode batch");
        assert_eq!(decoded, entries);
    }

    #[test]
    fn credit_backpressure_blocks_and_resumes_on_0x2a_grant_and_releases_idle() {
        let data = vec![b'A'; 512 * 1024]; // 512 KiB
        let mut sender = FileSenderSession::new(
            77,
            1,
            TransferProtocolMode::V3,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "test.txt".to_owned(),
                size_bytes: data.len() as u64,
            }],
            256 * 1024, // 256 KiB credit window
            1_000_000,
        );

        // First 256 KiB solo chunk succeeds and exhausts credit window
        let chunk1 = sender
            .next_chunk_from_slice(&data, 1, false, 1_100_000)
            .expect("chunk 1")
            .expect("must emit chunk 1");
        assert_eq!(chunk1.raw_len as usize, SOLO_CHUNK_BYTES);
        assert_eq!(sender.credit_window().available_credit(), 0);

        // Second chunk is backpressured (returns None) while available_credit == 0
        assert!(sender
            .next_chunk_from_slice(&data, 1, false, 1_200_000)
            .expect("backpressure ok")
            .is_none());

        // Receiver ingests chunk 1 and emits 0x2A credit grant
        let mut receiver = FileReceiverSession::new(
            77,
            TransferProtocolMode::V3,
            1,
            data.len() as u64,
            HostOsKind::Windows,
            1_000_000,
        );
        receiver
            .start_entry(&FileEntryStartPayload {
                transfer_id: 77,
                entry_id: 1,
                rel_path: "test.txt".to_owned(),
                size_bytes: data.len() as u64,
                resume_offset_bytes: 0,
                resume_accepted: false,
            })
            .expect("start entry");
        let _ = receiver.ingest_chunk(&chunk1, 1_300_000).expect("ingest 1");
        let grant = receiver
            .take_credit_grant(1_300_000)
            .expect("must emit 0x2A credit grant");
        assert_eq!(grant.delta_bytes as usize, SOLO_CHUNK_BYTES);

        // Sender applies grant and immediately resumes chunk 2
        sender.apply_credit_grant(grant.delta_bytes as usize, 1_400_000);
        let chunk2 = sender
            .next_chunk_from_slice(&data, 1, false, 1_500_000)
            .expect("chunk 2")
            .expect("must emit chunk 2");
        assert_eq!(chunk2.offset_bytes, SOLO_CHUNK_BYTES as u64);

        let _ = receiver.ingest_chunk(&chunk2, 1_600_000).expect("ingest 2");
        let grant2 = receiver.take_credit_grant(1_600_000).unwrap();
        sender.apply_credit_grant(grant2.delta_bytes as usize, 1_700_000);

        let end = sender.finish_current_entry().expect("finish sender");
        receiver.finish_entry(&end).expect("verify receiver digest");

        // After 10s idle with 0 in-flight bytes, credit window signals release
        assert!(!sender.credit_window().should_release_idle(1_700_000 + CREDIT_IDLE_RELEASE_US - 1));
        assert!(sender.credit_window().should_release_idle(1_700_000 + CREDIT_IDLE_RELEASE_US));
    }

    #[test]
    fn resume_after_4mib_checkpoint_has_zero_retransmitted_bytes_and_valid_blake3() {
        // 6 MiB compressible payload -> crosses 4 MiB checkpoint boundary
        let total_len = 6 * 1024 * 1024;
        let mut file_data = Vec::with_capacity(total_len);
        for i in 0..(total_len / 64) {
            let line =
                format!("line-{i:08}-abcdefghijklmnopqrstuvwxyz0123456789-------------\n");
            assert_eq!(line.len(), 64);
            file_data.extend_from_slice(line.as_bytes());
        }

        let entries = vec![SenderFileEntry {
            entry_id: 1,
            rel_path: "logs/app.log".to_owned(),
            size_bytes: file_data.len() as u64,
        }];

        let mut sender1 = FileSenderSession::new(
            501,
            1,
            TransferProtocolMode::V3,
            entries.clone(),
            DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
            0,
        );
        let mut recv1 = FileReceiverSession::new(
            501,
            TransferProtocolMode::V3,
            1,
            file_data.len() as u64,
            HostOsKind::MacOs,
            0,
        );
        recv1
            .start_entry(&FileEntryStartPayload {
                transfer_id: 501,
                entry_id: 1,
                rel_path: "logs/app.log".to_owned(),
                size_bytes: file_data.len() as u64,
                resume_offset_bytes: 0,
                resume_accepted: false,
            })
            .unwrap();

        let mut staging_disk = Vec::new();
        let mut checkpoint = None;
        // Transfer until 4 MiB checkpoint is recorded, then simulate abrupt disconnect!
        while checkpoint.is_none() {
            let chunk = sender1
                .next_chunk_from_slice(&file_data, 1, false, 100)
                .unwrap()
                .expect("chunk before disconnect");
            match recv1.ingest_chunk(&chunk, 100).unwrap() {
                IngestedChunk::Data {
                    plain_bytes,
                    new_checkpoint,
                    ..
                } => {
                    staging_disk.extend_from_slice(&plain_bytes);
                    checkpoint = new_checkpoint;
                }
                _ => panic!("expected data chunk"),
            }
            if let Some(g) = recv1.take_credit_grant(100) {
                sender1.apply_credit_grant(g.delta_bytes as usize, 100);
            }
        }
        let cp = checkpoint.expect("4 MiB checkpoint");
        assert_eq!(cp.resume_offset_bytes, CHECKPOINT_INTERVAL_BYTES);
        assert_eq!(staging_disk.len() as u64, CHECKPOINT_INTERVAL_BYTES);

        // --- Simulated reconnect: fresh sender2 & recv2 restore from .midisplay-part ---
        let mut sender2 = FileSenderSession::new(
            501,
            1,
            TransferProtocolMode::V3,
            entries,
            DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
            2_000_000,
        );
        let accepted = sender2
            .apply_resume_request(
                cp.entry_id,
                cp.resume_offset_bytes,
                &cp.prefix_digest_hex,
                &file_data[..cp.resume_offset_bytes as usize],
            )
            .expect("resume request");
        assert!(accepted);
        assert!(!sender2.resume_rejected());
        assert_eq!(sender2.retransmitted_bytes(), 0);
        assert_eq!(sender2.current_offset(), CHECKPOINT_INTERVAL_BYTES);

        let mut recv2 = FileReceiverSession::new(
            501,
            TransferProtocolMode::V3,
            1,
            file_data.len() as u64,
            HostOsKind::MacOs,
            2_000_000,
        );
        recv2
            .restore_from_checkpoint("logs/app.log", file_data.len() as u64, cp.clone(), &staging_disk)
            .expect("restore receiver checkpoint");
        recv2
            .start_entry(&FileEntryStartPayload {
                transfer_id: 501,
                entry_id: 1,
                rel_path: "logs/app.log".to_owned(),
                size_bytes: file_data.len() as u64,
                resume_offset_bytes: cp.resume_offset_bytes,
                resume_accepted: true,
            })
            .expect("resume start_entry");

        // Stream remaining 2 MiB only
        while let Some(chunk) = sender2
            .next_chunk_from_slice(&file_data, 1, false, 2_100_000)
            .unwrap()
        {
            assert!(chunk.offset_bytes >= CHECKPOINT_INTERVAL_BYTES);
            match recv2.ingest_chunk(&chunk, 2_100_000).unwrap() {
                IngestedChunk::Data { plain_bytes, .. } => {
                    staging_disk.extend_from_slice(&plain_bytes);
                }
                _ => panic!("expected data chunk"),
            }
            if let Some(g) = recv2.take_credit_grant(2_100_000) {
                sender2.apply_credit_grant(g.delta_bytes as usize, 2_100_000);
            }
        }

        let end = sender2.finish_current_entry().expect("finish resumed sender");
        recv2
            .finish_entry(&end)
            .expect("full-file BLAKE3 digest must match 100%");
        assert_eq!(staging_disk, file_data);
        assert_eq!(recv2.stats().retransmitted_bytes, 0);
        assert_eq!(
            recv2.stats().bytes_received,
            file_data.len() as u64 - CHECKPOINT_INTERVAL_BYTES
        );
    }

    #[test]
    fn resume_prefix_mismatch_safely_falls_back_to_offset_zero() {
        let data = vec![0x55u8; 1024];
        let mut sender = FileSenderSession::new(
            600,
            1,
            TransferProtocolMode::V3,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "a.bin".to_owned(),
                size_bytes: 1024,
            }],
            4096,
            0,
        );
        let accepted = sender
            .apply_resume_request(1, 512, &"0".repeat(64), &data[..512])
            .unwrap();
        assert!(!accepted);
        assert!(sender.resume_rejected());
        assert_eq!(sender.current_offset(), 0);
    }

    #[test]
    fn file_transfer_engine_enforces_4_send_4_recv_8_total_slots() {
        let mut engine = FileTransferEngine::new();
        for id in 1..=4u64 {
            engine
                .open_send_session(FileSenderSession::new(
                    id,
                    id as u32,
                    TransferProtocolMode::V3,
                    vec![],
                    4096,
                    0,
                ))
                .expect("send slot available");
            engine
                .open_recv_session(FileReceiverSession::new(
                    100 + id,
                    TransferProtocolMode::V3,
                    1,
                    1024,
                    HostOsKind::MacOs,
                    0,
                ))
                .expect("recv slot available");
        }
        assert_eq!(engine.active_send_count(), MAX_SEND_SLOTS);
        assert_eq!(engine.active_recv_count(), MAX_RECV_SLOTS);
        assert_eq!(engine.active_total_count(), MAX_TOTAL_SLOTS);

        assert_eq!(
            engine.open_send_session(FileSenderSession::new(
                5,
                5,
                TransferProtocolMode::V3,
                vec![],
                4096,
                0,
            )),
            Err(FileEngineError::SendSlotsFull)
        );
        assert_eq!(
            engine.open_recv_session(FileReceiverSession::new(
                105,
                TransferProtocolMode::V3,
                1,
                1024,
                HostOsKind::MacOs,
                0,
            )),
            Err(FileEngineError::RecvSlotsFull)
        );
    }

    #[test]
    fn adaptive_priority_and_chunk_sizing_rules() {
        // Large 100 MiB transfer starts P1 for first 2 MiB burst, then drops to P2
        let mut large = FileSenderSession::new(
            1,
            1,
            TransferProtocolMode::V3,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "big.bin".to_owned(),
                size_bytes: 100 * 1024 * 1024,
            }],
            DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
            0,
        );
        assert_eq!(large.current_priority(), SynergyPriority::P1);
        assert_eq!(large.chunk_size(1, false), SOLO_CHUNK_BYTES);
        assert_eq!(large.chunk_size(2, false), CONCURRENT_CHUNK_BYTES);
        assert_eq!(large.chunk_size(1, true), CONCURRENT_CHUNK_BYTES);

        large.sent_bytes = INITIAL_P1_BURST_BYTES;
        assert_eq!(large.current_priority(), SynergyPriority::P2);

        // Small 16 MiB transfer stays P1 even past 2 MiB
        let mut small = FileSenderSession::new(
            2,
            2,
            TransferProtocolMode::V3,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "small.bin".to_owned(),
                size_bytes: 16 * 1024 * 1024,
            }],
            DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
            0,
        );
        small.sent_bytes = 10 * 1024 * 1024;
        assert_eq!(small.current_priority(), SynergyPriority::P1);
    }

    #[test]
    fn v2_legacy_transfer_uses_sha256_and_raw_chunks() {
        let payload = "legacy v2 peer text data ".repeat(4000);
        let bytes = payload.as_bytes();
        let mut sender = FileSenderSession::new(
            700,
            1,
            TransferProtocolMode::V2Legacy,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "notes.txt".to_owned(),
                size_bytes: bytes.len() as u64,
            }],
            DEFAULT_CREDIT_WINDOW_WIN_BYTES,
            0,
        );
        let mut receiver = FileReceiverSession::new(
            700,
            TransferProtocolMode::V2Legacy,
            1,
            bytes.len() as u64,
            HostOsKind::Windows,
            0,
        );
        receiver
            .start_entry(&FileEntryStartPayload {
                transfer_id: 700,
                entry_id: 1,
                rel_path: "notes.txt".to_owned(),
                size_bytes: bytes.len() as u64,
                resume_offset_bytes: 0,
                resume_accepted: false,
            })
            .unwrap();

        let mut reassembled = Vec::new();
        while let Some(chunk) = sender.next_chunk_from_slice(bytes, 1, false, 10).unwrap() {
            assert_ne!(chunk.chunk_flags & CHUNK_FLAG_RAW, 0);
            if let IngestedChunk::Data { plain_bytes, .. } =
                receiver.ingest_chunk(&chunk, 10).unwrap()
            {
                reassembled.extend_from_slice(&plain_bytes);
            }
        }
        let end = sender.finish_current_entry().unwrap();
        assert_eq!(end.protocol_mode, TransferProtocolMode::V2Legacy);
        let digest = receiver.finish_entry(&end).expect("sha256 match");
        assert_eq!(digest.algorithm, HashAlgorithm::Sha256);
        assert_eq!(reassembled, bytes);
        assert_eq!(receiver.stats().lz4_skipped_streams, 1);
    }

    #[test]
    fn receiver_rejects_malicious_paths_in_entry_start_and_batch_and_supports_file_io() {
        let mut recv = FileReceiverSession::new(
            800,
            TransferProtocolMode::V3,
            1,
            64,
            HostOsKind::Windows,
            0,
        );
        for bad in ["../evil.txt", "C:\\Windows\\system.ini", "CON.txt"] {
            let err = recv
                .start_entry(&FileEntryStartPayload {
                    transfer_id: 800,
                    entry_id: 1,
                    rel_path: bad.to_owned(),
                    size_bytes: 64,
                    resume_offset_bytes: 0,
                    resume_accepted: false,
                })
                .expect_err("malicious path must be rejected");
            assert!(matches!(err, FileEngineError::InvalidPath(_)));
        }

        // Batch frame with valid small files succeeds and emits credit grant
        let mut sender = FileSenderSession::new(
            801,
            2,
            TransferProtocolMode::V3,
            vec![],
            DEFAULT_CREDIT_WINDOW_WIN_BYTES,
            0,
        );
        let mut batch_entries = Vec::new();
        for i in 0..5u32 {
            let data = format!("fn f{i}() {{}}\n").repeat(20).into_bytes();
            let digest_hex = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &data).to_hex();
            batch_entries.push(SmallFileBatchEntry {
                entry_id: i + 1,
                rel_path: format!("pkg/f{i}.rs"),
                file_bytes: data,
                digest_hex,
            });
        }
        let (frame, packed) = sender
            .emit_small_file_batch(&batch_entries, 100)
            .unwrap()
            .expect("batch frame emitted");
        assert_eq!(packed, 5);
        assert_eq!(sender.batch_frames_sent(), 1);

        let mut batch_recv = FileReceiverSession::new(
            801,
            TransferProtocolMode::V3,
            5,
            frame.raw_len as u64,
            HostOsKind::Windows,
            0,
        );
        match batch_recv.ingest_chunk(&frame, 200).unwrap() {
            IngestedChunk::SmallFileBatch { entries } => assert_eq!(entries.len(), 5),
            _ => panic!("expected SmallFileBatch"),
        }
        assert_eq!(batch_recv.stats().batch_frames_received, 1);
        assert_eq!(batch_recv.stats().entries_completed, 5);
        let grant = batch_recv.take_credit_grant(200).expect("batch grant");
        assert!(grant.delta_bytes > 0);

        // Mock FileIo trait integration
        struct MemFileIo(Vec<u8>);
        impl FileIo for MemFileIo {
            fn read_chunk(
                &mut self,
                _path: &str,
                offset: u64,
                out: &mut [u8],
            ) -> Result<usize, String> {
                let start = offset as usize;
                if start >= self.0.len() {
                    return Ok(0);
                }
                let n = out.len().min(self.0.len() - start);
                out[..n].copy_from_slice(&self.0[start..start + n]);
                Ok(n)
            }
        }
        let raw = vec![0xABu8; 4096];
        let mut io = MemFileIo(raw.clone());
        let mut io_sender = FileSenderSession::new(
            802,
            3,
            TransferProtocolMode::V3,
            vec![SenderFileEntry {
                entry_id: 1,
                rel_path: "blob.bin".to_owned(),
                size_bytes: raw.len() as u64,
            }],
            8192,
            0,
        );
        let chunk = io_sender
            .next_chunk_from_io(&mut io, "/mem/blob.bin", 1, false, 300)
            .unwrap()
            .expect("io chunk");
        assert_eq!(chunk.raw_len as usize, raw.len());
    }

    #[test]
    fn receiver_rejects_oversized_stream_and_spoofed_batch_raw_len() {
        // P1-1: declared 1 KiB entry fed > 1 KiB must be rejected before advancing offset/credit.
        let mut recv = FileReceiverSession::new(
            900,
            TransferProtocolMode::V3,
            1,
            1024,
            HostOsKind::MacOs,
            0,
        );
        recv.start_entry(&FileEntryStartPayload {
            transfer_id: 900,
            entry_id: 1,
            rel_path: "bounded.bin".to_owned(),
            size_bytes: 1024,
            resume_accepted: false,
            resume_offset_bytes: 0,
        })
        .unwrap();

        let first = FileChunkFrame {
            transfer_id: 900,
            entry_id: 1,
            offset_bytes: 0,
            chunk_flags: CHUNK_FLAG_RAW,
            raw_len: 1024,
            payload: vec![0x11u8; 1024],
        };
        assert!(recv.ingest_chunk(&first, 10).is_ok());
        assert_eq!(recv.active_offset(), 1024);

        let overflow = FileChunkFrame {
            transfer_id: 900,
            entry_id: 1,
            offset_bytes: 1024,
            chunk_flags: CHUNK_FLAG_RAW,
            raw_len: 16,
            payload: vec![0x22u8; 16],
        };
        assert!(matches!(
            recv.ingest_chunk(&overflow, 20),
            Err(FileEngineError::SizeMismatch {
                expected: 1024,
                actual: 1040
            })
        ));
        assert_eq!(recv.active_offset(), 1024);

        // finish_entry must also reject end.total_bytes != active_expected_size.
        let digest = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &vec![0x11u8; 1024]).to_hex();
        assert!(matches!(
            recv.finish_entry(&FileEntryEndPayload {
                transfer_id: 900,
                entry_id: 1,
                total_bytes: 2048,
                digest_hex: digest.clone(),
                protocol_mode: TransferProtocolMode::V3,
            }),
            Err(FileEngineError::SizeMismatch {
                expected: 1024,
                actual: 2048
            })
        ));
        assert!(recv
            .finish_entry(&FileEntryEndPayload {
                transfer_id: 900,
                entry_id: 1,
                total_bytes: 1024,
                digest_hex: digest,
                protocol_mode: TransferProtocolMode::V3,
            })
            .is_ok());

        // P2-4: spoofed raw_len on a small-file batch frame must be rejected.
        let mut sender = FileSenderSession::new(
            901,
            1,
            TransferProtocolMode::V3,
            vec![],
            DEFAULT_CREDIT_WINDOW_WIN_BYTES,
            0,
        );
        let data = b"let x = 42;\n".to_vec();
        let digest_hex = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &data).to_hex();
        let (mut batch_frame, _) = sender
            .emit_small_file_batch(
                &[SmallFileBatchEntry {
                    entry_id: 1,
                    rel_path: "a.rs".to_owned(),
                    file_bytes: data,
                    digest_hex,
                }],
                100,
            )
            .unwrap()
            .unwrap();
        batch_frame.raw_len = u32::MAX;
        assert!(matches!(
            recv.ingest_chunk(&batch_frame, 150),
            Err(FileEngineError::SizeMismatch { .. })
        ));
    }
}
