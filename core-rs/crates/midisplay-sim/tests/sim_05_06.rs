#![forbid(unsafe_code)]

//! SIM-05 & SIM-06: Phase 2 deterministic chaos simulation suite for M6
//! (RUST_CORE_SPEC §6.4, §8.1 `SIM-05` & `SIM-06`).
//!
//! Covers:
//! - `SIM-05`: Multi-stream 2 GiB virtual incompressible video + 500 small source files
//!   + `P0` clipboard PNG preemption (`< 120 ms` over a saturated `1 Gbps` link)
//!   + adaptive `lz4_flex` bypass (`CHUNK_FLAG_RAW`) & source compression (`> 2.5x`)
//!   + `4 MiB` `.midisplay-part` checkpoint resume across a `2 s` link outage with
//!     `retransmitted_bytes == 0`, `0x2A` credit backpressure, and 100% BLAKE3 match.
//! - `SIM-05` fallback: `V2Legacy` negotiation, raw uncompressed chunks, and SHA-256 integrity.
//! - `SIM-06`: Full malicious path attack matrix (100% rejected, 0 disk writes), symlink escape
//!   guard, 4-thread barrier-synchronized atomic non-overwrite commit (`a.txt`, `a (1)..(3).txt`),
//!   and failure safety preserving pre-existing destination files.
//! - `SIM-06` clipboard: 4-layer anti-loop FSM, LWW deterministic tie-break, privacy filter,
//!   clear-index invariant, and 4-quadrant drag `30 s` one-shot token isolation.

use midisplay_clock::MonotonicClockSource;
use midisplay_net::{BulkPriority, DrrScheduler};
use midisplay_proto::CapabilityFlags;
use midisplay_sim::{LinkConfig, LinkDelivery, SimEventQueue, SimLink, SplitMix64, VirtualClock};
use midisplay_synergy::{
    decode_small_file_batch, is_incompressible_extension, is_incompressible_magic,
    negotiate_protocol_mode, resolve_safe_destination, sanitize_relative_path, AdaptiveLz4Codec,
    AtomicStagingCommitter, ClipboardFsm, ClipboardPrivacyFilter, ClipboardRemoteAction,
    ClipboardRouteDecision, CommitError, DragCoordinator, DragDirection, DragDropCommitMsg,
    DragError, DragInboundEvent, DragSyncSubType, FileChunkFrame, FileEngineError,
    FileEntryStartPayload, FileIndexItem, FileIo, FilePullRequestPayload, FileReceiverSession,
    FileSenderSession, HashAlgorithm, HostOsKind, IngestedChunk, LocalClipboardPayload,
    PathSanitizeError, RemoteFileIndexPayload, SenderFileEntry, SmallFileBatchEncoder,
    SmallFileBatchEntry, StreamCompressionState, StreamHasher, SynergyMsgType, SynergyPriority,
    TransferProtocolMode, CHUNK_FLAGS_RESERVED_MDF3_MASK, CHUNK_FLAG_BATCH_ENTRIES, CHUNK_FLAG_RAW,
    CONCURRENT_CHUNK_BYTES, DEFAULT_CREDIT_WINDOW_POSIX_BYTES, DEFAULT_CREDIT_WINDOW_WIN_BYTES,
    DRAG_TOKEN_TTL_US, FILE_TOKEN_TTL_US, INITIAL_P1_BURST_BYTES, SMALL_FILE_BATCH_THRESHOLD,
    SOLO_CHUNK_BYTES,
};
use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Barrier};
use std::thread;
use std::time::{SystemTime, UNIX_EPOCH};

/// 2 GiB virtual incompressible MP4 stream (`0x8000_0000`, exceeds `i32::MAX`).
const VIRTUAL_VIDEO_BYTES: u64 = 2 * 1024 * 1024 * 1024;
const CHECKPOINT_BYTES: u64 = 4 * 1024 * 1024;
const VIDEO_RESUME_END_BYTES: u64 = CHECKPOINT_BYTES + 512 * 1024;
const MILESTONE_READ_BYTES: usize = 16 * 1024;
const CLIPBOARD_PNG_BYTES: usize = 512 * 1024;
const CLIPBOARD_PNG_CHUNK_BYTES: usize = 64 * 1024;
const SMALL_FILE_COUNT: usize = 500;
const OUTAGE_US: i64 = 2_000_000;
const PNG_LATENCY_BUDGET_US: i64 = 120_000;
const PNG_MAGIC: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A];
const MP4_FTYP_HEADER: [u8; 24] = [
    0x00, 0x00, 0x00, 0x18, b'f', b't', b'y', b'p', b'i', b's', b'o', b'm', 0x00, 0x00, 0x02, 0x00,
    b'i', b's', b'o', b'm', b'i', b's', b'o', b'2',
];

const FLOW_CLIPBOARD_P0: u32 = 0;
const FLOW_SMALL_BATCH_P1: u32 = 1;
const FLOW_VIDEO_P2: u32 = 2;

static TEMP_DIR_SEQ: AtomicU64 = AtomicU64::new(0);

/// RAII temporary directory guard that always removes the directory on drop.
struct TempDirGuard {
    path: PathBuf,
}

impl TempDirGuard {
    fn new(label: &str) -> Self {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        let seq = TEMP_DIR_SEQ.fetch_add(1, Ordering::Relaxed);
        let pid = std::process::id();
        let path = std::env::temp_dir().join(format!("midisplay_sim_{label}_{pid}_{nanos}_{seq}"));
        std::fs::create_dir_all(&path).expect("create isolated temp dir");
        Self { path }
    }

    fn path(&self) -> &Path {
        &self.path
    }
}

impl Drop for TempDirGuard {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.path);
    }
}

/// Deterministic zero-copy virtual 2 GiB MP4 stream backed by `SplitMix64`.
///
/// Offset `0..24` emits a valid ISO-BMFF `ftyp` header; every subsequent 8-byte word is
/// computed statelessly from `(seed, word_index)` so arbitrary offsets across the full
/// `2 GiB` range can be read with zero disk I/O and zero large heap allocations.
struct VirtualMp4Io {
    seed: u64,
    total_len: u64,
}

impl VirtualMp4Io {
    const fn new(seed: u64, total_len: u64) -> Self {
        Self { seed, total_len }
    }

    fn fill_range(&self, offset: u64, out: &mut [u8]) -> usize {
        if offset >= self.total_len || out.is_empty() {
            return 0;
        }
        const PAGE_BYTES: u64 = 4096;
        let max_len = (self.total_len - offset).min(out.len() as u64) as usize;
        let dst = &mut out[..max_len];
        let mut pos = 0usize;

        while pos < max_len {
            let abs = offset + pos as u64;
            if abs < MP4_FTYP_HEADER.len() as u64 {
                let hdr_idx = abs as usize;
                let copy = (MP4_FTYP_HEADER.len() - hdr_idx).min(max_len - pos);
                dst[pos..pos + copy].copy_from_slice(&MP4_FTYP_HEADER[hdr_idx..hdr_idx + copy]);
                pos += copy;
                continue;
            }

            let page_idx = abs / PAGE_BYTES;
            let page_end = (page_idx + 1) * PAGE_BYTES;
            let chunk_end = (offset + max_len as u64).min(page_end);
            let mut rng = SplitMix64::new(self.seed ^ page_idx.wrapping_mul(0x9E37_79B9_7F4A_7C15));
            let skip_words = ((abs % PAGE_BYTES) / 8) as usize;
            for _ in 0..skip_words {
                let _ = rng.next_u64();
            }

            let mut cur = abs;
            while cur < chunk_end {
                let word_off = (cur % 8) as usize;
                let word = rng.next_u64().to_le_bytes();
                let copy = (8 - word_off).min((chunk_end - cur) as usize);
                dst[pos..pos + copy].copy_from_slice(&word[word_off..word_off + copy]);
                pos += copy;
                cur += copy as u64;
            }
        }
        max_len
    }
}

impl FileIo for VirtualMp4Io {
    fn read_chunk(&mut self, _path: &str, offset: u64, out: &mut [u8]) -> Result<usize, String> {
        Ok(self.fill_range(offset, out))
    }
}

/// Exact `1 Gbps` serialization time in microseconds (`125 bytes/us`, rounded up).
#[inline]
fn serialize_delay_1gbps_us(wire_bytes: usize) -> i64 {
    ((wire_bytes as i64) * 8 + 999) / 1_000
}

/// Encodes a lightweight wire header `(msg_type, seq)` ahead of payload bytes for `DrrScheduler`.
fn wrap_wire_frame(msg_type: SynergyMsgType, seq: u32, payload: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(5 + payload.len());
    out.push(msg_type.as_u8());
    out.extend_from_slice(&seq.to_be_bytes());
    out.extend_from_slice(payload);
    out
}

fn unwrap_wire_frame(bytes: &[u8]) -> (SynergyMsgType, u32, &[u8]) {
    let msg_type = SynergyMsgType::from_u8(bytes[0]).expect("valid synergy msg type");
    let seq = u32::from_be_bytes([bytes[1], bytes[2], bytes[3], bytes[4]]);
    (msg_type, seq, &bytes[5..])
}

/// Generates 500 realistic Rust/Swift/C++ source files (`2..=8 KiB`, strictly `< 32 KiB` each).
fn generate_500_source_files(seed: u64) -> Vec<SmallFileBatchEntry> {
    let mut rng = SplitMix64::new(seed);
    let mut entries = Vec::with_capacity(SMALL_FILE_COUNT);

    for i in 0..SMALL_FILE_COUNT {
        let target_len = rng.range_u64(2_048, 3_072) as usize;
        let (rel_path, mut body) = match i % 3 {
            0 => (
                format!("core-rs/src/modules/mod_{i:03}.rs"),
                format!(
                    "//! Deterministic simulation module {i:03}.\n\
                     use core::fmt;\n\n\
                     #[derive(Clone, Debug, PartialEq, Eq)]\n\
                     pub struct StateBucket{i:03} {{\n\
                     \x20   pub revision: u64,\n\
                     \x20   pub pending_bytes: usize,\n\
                     \x20   pub checksum_ok: bool,\n\
                     }}\n\n"
                ),
            ),
            1 => (
                format!("macos/Sources/Core/PanelController{i:03}.swift"),
                format!(
                    "// Generated Swift fixture controller {i:03}.\n\
                     import Foundation\n\n\
                     public struct PanelMetrics{i:03}: Equatable, Sendable {{\n\
                     \x20   public let frameBudgetMs: Double\n\
                     \x20   public let activeStreams: Int\n\
                     \x20   public let isSynchronized: Bool\n\
                     }}\n\n"
                ),
            ),
            _ => (
                format!("windows/Core/SyncChannel{i:03}.cpp"),
                format!(
                    "// Generated C++ sync channel fixture {i:03}.\n\
                     #include <cstdint>\n\n\
                     struct ChannelWindow{i:03} {{\n\
                     \x20   uint64_t offsetBytes = 0;\n\
                     \x20   uint32_t creditBytes = 0;\n\
                     \x20   bool resumeAccepted = false;\n\
                     }};\n\n"
                ),
            ),
        };

        let mut fn_idx = 0usize;
        while body.len() < target_len {
            let tag = rng.range_u64(10, 99);
            let snippet = match i % 3 {
                0 => format!(
                    "pub fn process_batch_{fn_idx}(bucket: &mut StateBucket{i:03}, count: usize) -> usize {{\n\
                     \x20   let delta = count.saturating_mul({tag});\n\
                     \x20   bucket.revision = bucket.revision.wrapping_add(1);\n\
                     \x20   bucket.pending_bytes = bucket.pending_bytes.saturating_add(delta);\n\
                     \x20   bucket.checksum_ok = delta > 0;\n\
                     \x20   bucket.pending_bytes\n\
                     }}\n\n"
                ),
                1 => format!(
                    "public func computeWindow_{fn_idx}(sample: PanelMetrics{i:03}) -> Int {{\n\
                     \x20   guard sample.isSynchronized else {{ return 0 }}\n\
                     \x20   let scaled = Int(sample.frameBudgetMs * {tag}.0)\n\
                     \x20   return scaled + sample.activeStreams\n\
                     }}\n\n"
                ),
                _ => format!(
                    "inline uint64_t AdvanceWindow_{fn_idx}(ChannelWindow{i:03}& win, uint32_t bytes) {{\n\
                     \x20   win.offsetBytes += static_cast<uint64_t>(bytes) + {tag}ULL;\n\
                     \x20   win.creditBytes = (win.creditBytes > bytes) ? (win.creditBytes - bytes) : 0U;\n\
                     \x20   win.resumeAccepted = true;\n\
                     \x20   return win.offsetBytes;\n\
                     }}\n\n"
                ),
            };
            body.push_str(&snippet);
            fn_idx += 1;
        }
        body.truncate(target_len);
        let file_bytes = body.into_bytes();
        assert!(file_bytes.len() < SMALL_FILE_BATCH_THRESHOLD);
        let digest_hex = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &file_bytes).to_hex();

        entries.push(SmallFileBatchEntry {
            entry_id: (i + 1) as u32,
            rel_path,
            file_bytes,
            digest_hex,
        });
    }

    entries
}

fn generate_clipboard_png(seed: u64, len: usize) -> Vec<u8> {
    assert!(len >= PNG_MAGIC.len());
    let mut rng = SplitMix64::new(seed);
    let mut buf = vec![0u8; len];
    buf[..PNG_MAGIC.len()].copy_from_slice(&PNG_MAGIC);
    let mut pos = PNG_MAGIC.len();
    while pos < len {
        let word = rng.next_u64().to_le_bytes();
        let copy = (len - pos).min(8);
        buf[pos..pos + copy].copy_from_slice(&word[..copy]);
        pos += copy;
    }
    buf
}

// ---------------------------------------------------------------------------
// SIM-05: Multi-Stream 2 GiB Video + 500 Small Files + P0 PNG + 2s Outage
// ---------------------------------------------------------------------------

#[test]
fn sim_05_multi_stream_drr_lz4_resume_and_blake3() {
    let clock = VirtualClock::new(1_000_000);
    let mut rng = SplitMix64::new(0x51A0_0005_F0C7_0001);
    let mut sim_link = SimLink::new(LinkConfig::clean_wired_lan());
    let mut virtual_video = VirtualMp4Io::new(0xA110_2048_CAFE_BABE, VIRTUAL_VIDEO_BYTES);

    // Negotiate V3 mode.
    assert_eq!(
        negotiate_protocol_mode(true, CapabilityFlags::CAP_FILE_PULL_STREAM),
        TransferProtocolMode::V3
    );

    // Verify all 3 adaptive LZ4 bypass paths (extension, MP4 ftyp magic, 64 KiB entropy probe).
    assert!(is_incompressible_extension("video/4k_master.mp4"));
    let mut probe_magic_buf = vec![0u8; 64 * 1024];
    virtual_video.fill_range(0, &mut probe_magic_buf);
    assert!(is_incompressible_magic(&probe_magic_buf));

    let mut magic_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "stream_blob.dat");
    let (_, magic_flags) = magic_codec.compress_chunk(&probe_magic_buf);
    assert_eq!(magic_flags, CHUNK_FLAG_RAW);
    assert_eq!(magic_codec.state(), StreamCompressionState::BypassedRaw);

    let mut probe_entropy_buf = vec![0u8; 64 * 1024];
    virtual_video.fill_range(1024 * 1024, &mut probe_entropy_buf);
    assert!(!is_incompressible_magic(&probe_entropy_buf));
    let mut entropy_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "opaque_random.bin");
    let (entropy_wire, entropy_flags) = entropy_codec.compress_chunk(&probe_entropy_buf);
    assert_eq!(entropy_flags, CHUNK_FLAG_RAW);
    assert_eq!(entropy_wire.len(), probe_entropy_buf.len());
    assert_eq!(entropy_codec.state(), StreamCompressionState::BypassedRaw);

    // --- 1. Stream 2 GiB virtual video from 0 -> 4 MiB checkpoint ---
    let video_entry = vec![SenderFileEntry {
        entry_id: 1,
        rel_path: "video/4k_master.mp4".to_owned(),
        size_bytes: VIRTUAL_VIDEO_BYTES,
    }];
    let mut video_sender = FileSenderSession::new(
        1001,
        FLOW_VIDEO_P2,
        TransferProtocolMode::V3,
        video_entry.clone(),
        DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
        clock.now_us(),
    );
    let mut video_recv = FileReceiverSession::new(
        1001,
        TransferProtocolMode::V3,
        1,
        VIRTUAL_VIDEO_BYTES,
        HostOsKind::MacOs,
        clock.now_us(),
    );
    video_recv
        .start_entry(&FileEntryStartPayload {
            transfer_id: 1001,
            entry_id: 1,
            rel_path: "video/4k_master.mp4".to_owned(),
            size_bytes: VIRTUAL_VIDEO_BYTES,
            resume_offset_bytes: 0,
            resume_accepted: false,
        })
        .expect("start virtual 2 GiB video entry");

    assert_eq!(video_sender.current_priority(), SynergyPriority::P1);
    assert_eq!(video_sender.chunk_size(1, false), SOLO_CHUNK_BYTES);
    assert_eq!(video_sender.chunk_size(2, true), CONCURRENT_CHUNK_BYTES);
    assert_eq!(video_sender.lz4_skipped_streams(), 1);

    let mut staged_prefix = Vec::with_capacity(CHECKPOINT_BYTES as usize);
    let mut checkpoint_4mib = None;
    let mut saw_p1_burst_chunk = false;
    let mut saw_p2_demotion_chunk = false;

    while checkpoint_4mib.is_none() {
        let prio = video_sender.current_priority();
        if video_sender.sent_bytes() < INITIAL_P1_BURST_BYTES {
            assert_eq!(prio, SynergyPriority::P1);
            saw_p1_burst_chunk = true;
        } else {
            assert_eq!(prio, SynergyPriority::P2);
            saw_p2_demotion_chunk = true;
        }

        let chunk = video_sender
            .next_chunk_from_io(&mut virtual_video, "video/4k_master.mp4", 1, false, clock.now_us())
            .expect("emit video chunk")
            .expect("video chunk available within credit");
        assert_ne!(chunk.chunk_flags & CHUNK_FLAG_RAW, 0);
        assert_eq!(chunk.chunk_flags & CHUNK_FLAGS_RESERVED_MDF3_MASK, 0);
        assert_eq!(chunk.payload.len() as u32, chunk.raw_len);

        match video_recv
            .ingest_chunk(&chunk, clock.now_us())
            .expect("ingest video chunk")
        {
            IngestedChunk::Data {
                plain_bytes,
                new_checkpoint,
                ..
            } => {
                staged_prefix.extend_from_slice(&plain_bytes);
                if let Some(cp) = new_checkpoint {
                    checkpoint_4mib = Some(cp);
                }
            }
            IngestedChunk::SmallFileBatch { .. } => unreachable!("expected video data chunk"),
        }

        if let Some(grant) = video_recv.take_credit_grant(clock.now_us()) {
            video_sender.apply_credit_grant(grant.delta_bytes as usize, clock.now_us());
        }
        clock.advance_us(serialize_delay_1gbps_us(chunk.payload.len()));
    }

    assert!(saw_p1_burst_chunk, "initial 2 MiB must stream at P1");
    assert!(saw_p2_demotion_chunk, "bytes past 2 MiB must demote to P2");
    assert_eq!(video_recv.stats().lz4_skipped_streams, 1);

    let cp = checkpoint_4mib.expect("4 MiB .midisplay-part checkpoint must be recorded");
    assert_eq!(cp.resume_offset_bytes, CHECKPOINT_BYTES);
    assert_eq!(staged_prefix.len() as u64, CHECKPOINT_BYTES);

    // --- 2. Generate & batch 500 small source files (< 32 KiB each) on P1 ---
    let small_files = generate_500_source_files(0x51A0_0005_500F_11E5);
    let expected_small_by_id: BTreeMap<u32, &SmallFileBatchEntry> =
        small_files.iter().map(|e| (e.entry_id, e)).collect();
    let total_source_bytes: usize = small_files.iter().map(|e| e.file_bytes.len()).sum();

    let mut batch_sender = FileSenderSession::new(
        1002,
        FLOW_SMALL_BATCH_P1,
        TransferProtocolMode::V3,
        vec![],
        DEFAULT_CREDIT_WINDOW_POSIX_BYTES,
        clock.now_us(),
    );
    let mut batch_recv = FileReceiverSession::new(
        1002,
        TransferProtocolMode::V3,
        SMALL_FILE_COUNT as u32,
        total_source_bytes as u64,
        HostOsKind::MacOs,
        clock.now_us(),
    );

    let mut batch_frames: Vec<FileChunkFrame> = Vec::new();
    let mut batch_wire_bytes = 0usize;
    let mut cursor = 0usize;
    while cursor < small_files.len() {
        let (frame, packed) = batch_sender
            .emit_small_file_batch(&small_files[cursor..], clock.now_us())
            .expect("emit small-file batch")
            .expect("batch frame must emit with credit");
        assert_ne!(frame.chunk_flags & CHUNK_FLAG_BATCH_ENTRIES, 0);
        assert_eq!(frame.chunk_flags & CHUNK_FLAGS_RESERVED_MDF3_MASK, 0);
        batch_wire_bytes += frame.payload.len();
        cursor += packed;
        batch_frames.push(frame);
        // Simulate immediate receiver credit return for the batch frame.
        batch_sender.apply_credit_grant(DEFAULT_CREDIT_WINDOW_POSIX_BYTES, clock.now_us());
    }
    assert_eq!(cursor, SMALL_FILE_COUNT);

    let compression_ratio = total_source_bytes as f64 / batch_wire_bytes as f64;
    assert!(
        compression_ratio > 2.5,
        "small-file LZ4 ratio {compression_ratio:.2}x must exceed 2.5x (raw={total_source_bytes}, wire={batch_wire_bytes})"
    );

    // Double-check standalone decode_small_file_batch round-trip on the first emitted frame.
    let first_batch = &batch_frames[0];
    let first_decoded = decode_small_file_batch(&first_batch.payload, first_batch.chunk_flags)
        .expect("decode first batch frame");
    assert_eq!(first_decoded, small_files[..first_decoded.len()]);

    // --- 3. Simulate saturated 1 Gbps DRR queue + P0 clipboard PNG preemption (< 120 ms) ---
    let mut drr = DrrScheduler::new();
    let mut in_flight: SimEventQueue<Vec<u8>> = SimEventQueue::new();

    // Enqueue 18 MiB of P2 background video backlog (288 x 64 KiB -> ~151 ms FIFO delay at 1 Gbps).
    // Without P0 strict preemption, a 512 KiB clipboard PNG would breach the 120 ms budget.
    let p2_backlog_frames = 288u32;
    let p2_filler = vec![0xA5u8; CONCURRENT_CHUNK_BYTES];
    let p2_wrapped = wrap_wire_frame(SynergyMsgType::FileChunk, 0, &p2_filler);
    for seq in 0..p2_backlog_frames {
        let mut frame = p2_wrapped.clone();
        frame[1..5].copy_from_slice(&seq.to_be_bytes());
        drr.enqueue(BulkPriority::P2, FLOW_VIDEO_P2, frame);
    }

    // Enqueue all 500-file compressed batch frames on P1.
    for (seq, bf) in batch_frames.iter().enumerate() {
        let mut encoded = Vec::with_capacity(5 + bf.payload.len());
        encoded.push(bf.chunk_flags);
        encoded.extend_from_slice(&bf.raw_len.to_be_bytes());
        encoded.extend_from_slice(&bf.payload);
        drr.enqueue(
            BulkPriority::P1,
            FLOW_SMALL_BATCH_P1,
            wrap_wire_frame(SynergyMsgType::FileChunk, seq as u32, &encoded),
        );
    }

    let mut wire_free_us = clock.now_us();
    let drain_one = |drr: &mut DrrScheduler,
                         in_flight: &mut SimEventQueue<Vec<u8>>,
                         sim_link: &mut SimLink,
                         rng: &mut SplitMix64,
                         wire_free_us: &mut i64,
                         clock: &VirtualClock|
     -> Option<BulkPriority> {
        let frame = drr.dequeue()?;
        let start = (*wire_free_us).max(clock.now_us());
        let tx_done = start + serialize_delay_1gbps_us(frame.data.len());
        *wire_free_us = tx_done;
        let LinkDelivery::Deliver { delay_us, .. } = sim_link.sample_one_way(tx_done, rng) else {
            panic!("clean wired LAN must not drop frames during DRR test");
        };
        in_flight.push(tx_done + delay_us, frame.data);
        clock.set_us(tx_done);
        Some(frame.priority)
    };

    // Warm up the link with a few P1/P2 frames so both lower classes are active mid-transfer.
    for _ in 0..4 {
        let _ = drain_one(&mut drr, &mut in_flight, &mut sim_link, &mut rng, &mut wire_free_us, &clock);
    }
    assert!(drr.queued_bytes(BulkPriority::P2) > 16 * 1024 * 1024);

    // Inject 512 KiB clipboard PNG on P0 mid-transfer while P2 backlog alone exceeds 130 ms.
    let clipboard_png = generate_clipboard_png(0x51A0_0005_0996_BEEF, CLIPBOARD_PNG_BYTES);
    assert!(is_incompressible_magic(&clipboard_png));
    let expected_png_digest = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &clipboard_png);
    let png_chunks: Vec<&[u8]> = clipboard_png.chunks(CLIPBOARD_PNG_CHUNK_BYTES).collect();
    let png_inject_us = clock.now_us();

    for (seq, part) in png_chunks.iter().enumerate() {
        drr.enqueue(
            BulkPriority::P0,
            FLOW_CLIPBOARD_P0,
            wrap_wire_frame(SynergyMsgType::ClipboardBlobChunk, seq as u32, part),
        );
    }

    let mut received_png_parts: BTreeMap<u32, Vec<u8>> = BTreeMap::new();
    let mut png_complete_us: Option<i64> = None;
    let mut received_batch_frames: BTreeMap<u32, FileChunkFrame> = BTreeMap::new();
    let mut p0_first_seen = false;
    let mut non_p0_before_p0 = 0usize;

    while let Some(prio) =
        drain_one(&mut drr, &mut in_flight, &mut sim_link, &mut rng, &mut wire_free_us, &clock)
    {
        if !p0_first_seen {
            if prio == BulkPriority::P0 {
                p0_first_seen = true;
            } else {
                non_p0_before_p0 += 1;
            }
        }
        while let Some((arr_us, raw_wire)) = in_flight.pop_due(clock.now_us()) {
            let (msg_type, seq, payload) = unwrap_wire_frame(&raw_wire);
            match msg_type {
                SynergyMsgType::ClipboardBlobChunk => {
                    received_png_parts.insert(seq, payload.to_vec());
                    if received_png_parts.len() == png_chunks.len() && png_complete_us.is_none() {
                        png_complete_us = Some(arr_us);
                    }
                }
                SynergyMsgType::FileChunk => {
                    if payload.len() != CONCURRENT_CHUNK_BYTES {
                        let chunk_flags = payload[0];
                        let raw_len =
                            u32::from_be_bytes([payload[1], payload[2], payload[3], payload[4]]);
                        received_batch_frames.insert(
                            seq,
                            FileChunkFrame {
                                transfer_id: 1002,
                                entry_id: 1,
                                offset_bytes: 0,
                                chunk_flags,
                                raw_len,
                                payload: payload[5..].to_vec(),
                            },
                        );
                    }
                }
                other => panic!("unexpected wire msg type in DRR drain: {other:?}"),
            }
        }
    }

    // Flush remaining in-flight packets after wire queue empties.
    let final_horizon = wire_free_us + 100_000;
    clock.set_us(final_horizon);
    while let Some((arr_us, raw_wire)) = in_flight.pop_due(final_horizon) {
        let (msg_type, seq, payload) = unwrap_wire_frame(&raw_wire);
        match msg_type {
            SynergyMsgType::ClipboardBlobChunk => {
                received_png_parts.insert(seq, payload.to_vec());
                if received_png_parts.len() == png_chunks.len() && png_complete_us.is_none() {
                    png_complete_us = Some(arr_us);
                }
            }
            SynergyMsgType::FileChunk => {
                if payload.len() != CONCURRENT_CHUNK_BYTES {
                    let chunk_flags = payload[0];
                    let raw_len =
                        u32::from_be_bytes([payload[1], payload[2], payload[3], payload[4]]);
                    received_batch_frames.insert(
                        seq,
                        FileChunkFrame {
                            transfer_id: 1002,
                            entry_id: 1,
                            offset_bytes: 0,
                            chunk_flags,
                            raw_len,
                            payload: payload[5..].to_vec(),
                        },
                    );
                }
            }
            other => panic!("unexpected wire msg type in DRR flush: {other:?}"),
        }
    }

    assert!(p0_first_seen);
    assert!(
        non_p0_before_p0 <= 2,
        "P0 clipboard PNG must preempt immediately (saw {non_p0_before_p0} lower-class frames first)"
    );
    let png_latency_us = png_complete_us.expect("clipboard PNG delivered") - png_inject_us;
    assert!(
        png_latency_us < PNG_LATENCY_BUDGET_US,
        "P0 clipboard PNG latency {png_latency_us} us exceeded 120 ms budget"
    );

    let mut reassembled_png = Vec::with_capacity(CLIPBOARD_PNG_BYTES);
    for seq in 0..(png_chunks.len() as u32) {
        reassembled_png.extend_from_slice(&received_png_parts[&seq]);
    }
    let actual_png_digest = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &reassembled_png);
    assert!(actual_png_digest.ct_eq(&expected_png_digest));

    // Ingest and verify all 500 small source files received via DRR P1.
    assert_eq!(received_batch_frames.len(), batch_frames.len());
    let mut verified_small_count = 0usize;
    for frame in received_batch_frames.values() {
        match batch_recv
            .ingest_chunk(frame, clock.now_us())
            .expect("ingest small-file batch")
        {
            IngestedChunk::SmallFileBatch { entries } => {
                for (sanitized, entry) in entries {
                    let expected = expected_small_by_id
                        .get(&entry.entry_id)
                        .expect("known entry_id");
                    assert_eq!(sanitized.as_str(), expected.rel_path);
                    assert_eq!(entry.file_bytes, expected.file_bytes);
                    assert_eq!(entry.digest_hex, expected.digest_hex);
                    verified_small_count += 1;
                }
            }
            IngestedChunk::Data { .. } => unreachable!("expected small-file batch"),
        }
        assert!(batch_recv.take_credit_grant(clock.now_us()).is_some());
    }
    assert_eq!(verified_small_count, SMALL_FILE_COUNT);
    assert_eq!(batch_recv.stats().entries_completed, SMALL_FILE_COUNT as u32);

    // --- 4. Simulate 2 s network outage & 0x25 resume with zero retransmitted bytes ---
    sim_link.cfg.link_down = true;
    assert_eq!(
        sim_link.sample_one_way(clock.now_us(), &mut rng),
        LinkDelivery::DropLinkDown
    );
    let pre_outage_us = clock.now_us();
    clock.advance_us(OUTAGE_US);
    assert_eq!(clock.now_us() - pre_outage_us, OUTAGE_US);
    sim_link.cfg.link_down = false;

    // Issue 0x25 FilePullRequest carrying the persisted 4 MiB checkpoint.
    let pull_req = FilePullRequestPayload {
        transfer_id: 1001,
        token_hex: "f".repeat(64),
        is_drag_token: false,
        resume_checkpoint: Some(cp.clone()),
        initial_credit_bytes: SOLO_CHUNK_BYTES as u32, // tight 256 KiB credit to trigger 0x2A backpressure
    };
    let req_cp = pull_req
        .resume_checkpoint
        .clone()
        .expect("resume checkpoint present");

    let mut video_sender_resumed = FileSenderSession::new(
        pull_req.transfer_id,
        FLOW_VIDEO_P2,
        TransferProtocolMode::V3,
        video_entry,
        pull_req.initial_credit_bytes as usize,
        clock.now_us(),
    );
    let accepted = video_sender_resumed
        .apply_resume_request(
            req_cp.entry_id,
            req_cp.resume_offset_bytes,
            &req_cp.prefix_digest_hex,
            &staged_prefix,
        )
        .expect("apply 0x25 resume request");
    assert!(accepted, "sender must accept valid 4 MiB prefix BLAKE3");
    assert!(!video_sender_resumed.resume_rejected());
    assert_eq!(video_sender_resumed.retransmitted_bytes(), 0);
    assert_eq!(video_sender_resumed.current_offset(), CHECKPOINT_BYTES);
    assert_eq!(video_sender_resumed.current_priority(), SynergyPriority::P2);

    let mut video_recv_resumed = FileReceiverSession::new(
        pull_req.transfer_id,
        TransferProtocolMode::V3,
        1,
        VIRTUAL_VIDEO_BYTES,
        HostOsKind::Windows,
        clock.now_us(),
    );
    video_recv_resumed
        .restore_from_checkpoint(
            "video/4k_master.mp4",
            VIRTUAL_VIDEO_BYTES,
            req_cp.clone(),
            &staged_prefix,
        )
        .expect("restore receiver from .midisplay-part");
    video_recv_resumed
        .start_entry(&FileEntryStartPayload {
            transfer_id: pull_req.transfer_id,
            entry_id: req_cp.entry_id,
            rel_path: "video/4k_master.mp4".to_owned(),
            size_bytes: VIRTUAL_VIDEO_BYTES,
            resume_offset_bytes: req_cp.resume_offset_bytes,
            resume_accepted: true,
        })
        .expect("resume start_entry");

    let resumed_len = (VIDEO_RESUME_END_BYTES - CHECKPOINT_BYTES) as usize;
    let mut resumed_bytes = Vec::with_capacity(resumed_len);
    let mut backpressure_observed = false;

    while video_sender_resumed.current_offset() < VIDEO_RESUME_END_BYTES {
        let Some(chunk) = video_sender_resumed
            .next_chunk_from_io(
                &mut virtual_video,
                "video/4k_master.mp4",
                1,
                false,
                clock.now_us(),
            )
            .expect("emit resumed chunk")
        else {
            backpressure_observed = true;
            assert_eq!(video_sender_resumed.credit_window().available_credit(), 0);
            let grant = video_recv_resumed
                .take_credit_grant(clock.now_us())
                .expect("receiver must issue 0x2A credit grant");
            video_sender_resumed.apply_credit_grant(grant.delta_bytes as usize, clock.now_us());
            continue;
        };

        assert!(chunk.offset_bytes >= CHECKPOINT_BYTES, "zero retransmit invariant");
        assert_ne!(chunk.chunk_flags & CHUNK_FLAG_RAW, 0);
        assert!(matches!(
            sim_link.sample_one_way(clock.now_us(), &mut rng),
            LinkDelivery::Deliver { .. }
        ));
        clock.advance_us(serialize_delay_1gbps_us(chunk.payload.len()));

        match video_recv_resumed
            .ingest_chunk(&chunk, clock.now_us())
            .expect("ingest resumed chunk")
        {
            IngestedChunk::Data { plain_bytes, .. } => {
                resumed_bytes.extend_from_slice(&plain_bytes);
            }
            IngestedChunk::SmallFileBatch { .. } => unreachable!("expected video chunk"),
        }
    }

    assert!(backpressure_observed, "tight 256 KiB credit window must trigger backpressure");
    assert_eq!(video_sender_resumed.retransmitted_bytes(), 0);
    assert_eq!(video_recv_resumed.stats().retransmitted_bytes, 0);
    assert_eq!(video_sender_resumed.current_offset(), VIDEO_RESUME_END_BYTES);
    assert_eq!(video_recv_resumed.active_offset(), VIDEO_RESUME_END_BYTES);
    assert_eq!(video_recv_resumed.stats().bytes_received, resumed_len as u64);

    let mut expected_resumed = vec![0u8; resumed_len];
    virtual_video.fill_range(CHECKPOINT_BYTES, &mut expected_resumed);
    assert_eq!(resumed_bytes, expected_resumed);

    // Confirm exact 2 GiB virtual offset arithmetic and tail integrity (zero disk writes).
    let mut tail_buf = vec![0u8; MILESTONE_READ_BYTES];
    let mut expected_tail = vec![0u8; MILESTONE_READ_BYTES];
    let mut virtual_progress = VIDEO_RESUME_END_BYTES;
    let milestones = [
        512 * 1024 * 1024u64,
        1024 * 1024 * 1024u64,
        1536 * 1024 * 1024u64,
        VIRTUAL_VIDEO_BYTES - MILESTONE_READ_BYTES as u64,
    ];
    let mut raw_video_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "video/4k_master.mp4");
    for offset in milestones {
        assert!(offset >= virtual_progress);
        let n = virtual_video
            .read_chunk("video/4k_master.mp4", offset, &mut tail_buf)
            .expect("read virtual 2 GiB milestone");
        assert_eq!(n, MILESTONE_READ_BYTES);
        let (wire, flags) = raw_video_codec.compress_chunk(&tail_buf);
        assert_eq!(flags, CHUNK_FLAG_RAW);
        assert_eq!(wire.len(), MILESTONE_READ_BYTES);

        virtual_video.fill_range(offset, &mut expected_tail);
        let h_wire = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &wire);
        let h_exp = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &expected_tail);
        assert!(h_wire.ct_eq(&h_exp));
        virtual_progress = offset + n as u64;
    }
    assert_eq!(virtual_progress, VIRTUAL_VIDEO_BYTES);
    // Past EOF returns 0 bytes cleanly.
    assert_eq!(
        virtual_video
            .read_chunk("video/4k_master.mp4", VIRTUAL_VIDEO_BYTES, &mut tail_buf)
            .expect("EOF read"),
        0
    );
}

#[test]
fn sim_05_v2_legacy_sha256_uncompressed_fallback() {
    let peer_caps_v2 = CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE;
    assert_eq!(
        negotiate_protocol_mode(true, peer_caps_v2),
        TransferProtocolMode::V2Legacy
    );
    assert_eq!(
        negotiate_protocol_mode(false, CapabilityFlags::CAP_FILE_PULL_STREAM),
        TransferProtocolMode::V2Legacy
    );

    let payload = "Legacy v2 peer payload line for SHA-256 verification.\n"
        .repeat(6_000)
        .into_bytes();
    let expected_sha256 = StreamHasher::hash_oneshot(HashAlgorithm::Sha256, &payload);

    let mut sender = FileSenderSession::new(
        2001,
        1,
        TransferProtocolMode::V2Legacy,
        vec![SenderFileEntry {
            entry_id: 1,
            rel_path: "legacy/notes.txt".to_owned(),
            size_bytes: payload.len() as u64,
        }],
        DEFAULT_CREDIT_WINDOW_WIN_BYTES,
        0,
    );
    let mut recv = FileReceiverSession::new(
        2001,
        TransferProtocolMode::V2Legacy,
        1,
        payload.len() as u64,
        HostOsKind::Windows,
        0,
    );
    recv.start_entry(&FileEntryStartPayload {
        transfer_id: 2001,
        entry_id: 1,
        rel_path: "legacy/notes.txt".to_owned(),
        size_bytes: payload.len() as u64,
        resume_offset_bytes: 0,
        resume_accepted: false,
    })
    .expect("start v2 legacy entry");

    let mut reassembled = Vec::with_capacity(payload.len());
    while let Some(chunk) = sender
        .next_chunk_from_slice(&payload, 1, false, 100)
        .expect("emit v2 chunk")
    {
        assert_ne!(chunk.chunk_flags & CHUNK_FLAG_RAW, 0);
        assert_eq!(chunk.payload.len() as u32, chunk.raw_len);
        if let IngestedChunk::Data { plain_bytes, .. } =
            recv.ingest_chunk(&chunk, 100).expect("ingest v2 chunk")
        {
            reassembled.extend_from_slice(&plain_bytes);
        }
        if let Some(g) = recv.take_credit_grant(100) {
            sender.apply_credit_grant(g.delta_bytes as usize, 100);
        }
    }

    assert_eq!(sender.raw_payload_bytes(), sender.compressed_wire_bytes());
    let end = sender.finish_current_entry().expect("finish v2 sender");
    assert_eq!(end.protocol_mode, TransferProtocolMode::V2Legacy);
    let verified = recv.finish_entry(&end).expect("v2 SHA-256 verification");
    assert_eq!(verified.algorithm, HashAlgorithm::Sha256);
    assert!(verified.ct_eq(&expected_sha256));
    assert_eq!(reassembled, payload);
    assert_eq!(sender.lz4_skipped_streams(), 1);
    assert_eq!(recv.stats().lz4_skipped_streams, 1);

    // Corrupted resume prefix must fall back safely to offset 0.
    let mut fallback_sender = FileSenderSession::new(
        2002,
        2,
        TransferProtocolMode::V2Legacy,
        vec![SenderFileEntry {
            entry_id: 1,
            rel_path: "legacy/retry.bin".to_owned(),
            size_bytes: 4096,
        }],
        DEFAULT_CREDIT_WINDOW_WIN_BYTES,
        0,
    );
    let bad_prefix = vec![0x42u8; 1024];
    let accepted = fallback_sender
        .apply_resume_request(1, 1024, &"a".repeat(64), &bad_prefix)
        .expect("resume mismatch returns Ok(false)");
    assert!(!accepted);
    assert!(fallback_sender.resume_rejected());
    assert_eq!(fallback_sender.current_offset(), 0);
}

// ---------------------------------------------------------------------------
// SIM-06: Security Path Traversal Rejection & Concurrent Non-Overwrite Commit
// ---------------------------------------------------------------------------

#[test]
fn sim_06_malicious_paths_and_concurrent_atomic_commit() {
    let dest = TempDirGuard::new("sim06_dest");
    let outside = TempDirGuard::new("sim06_outside");

    let attack_paths = [
        // Relative traversal
        "../evil",
        "a/../../etc/passwd",
        "a\\..\\b",
        "..",
        ".",
        "foo/./bar",
        "foo/../bar",
        // Absolute & UNC
        "/etc/passwd",
        "\\Windows\\System32\\cmd.exe",
        "\\\\server\\share\\x.txt",
        "//server/share/x.txt",
        // Windows drive letters & ADS
        "C:\\Windows\\foo",
        "C:relative.txt",
        "D:/secret",
        "safe.txt:hidden_stream",
        // Windows reserved device names (bare, mixed case, extensions, nested)
        "CON",
        "con.txt",
        "CON.tar.gz",
        "PRN",
        "prn.log",
        "AUX",
        "NUL",
        "nul.bin",
        "COM1",
        "com9.dat",
        "LPT1",
        "lpt9.txt",
        "sub/CON.txt",
        "sub/COM\u{00B9}.txt",
        "sub/CON .txt",
        // NUL bytes, control chars, invalid Windows chars, empty/whitespace, trailing dot/space
        "foo\0bar.txt",
        "evil\nname.txt",
        "evil\rname.txt",
        "evil\x7fname.txt",
        "",
        "   ",
        "bad<name>.txt",
        "bad>name.txt",
        "bad\"name.txt",
        "bad|name.txt",
        "bad?.txt",
        "bad*.txt",
        "trailing.",
        "trailing ",
        "dir/a//b.txt",
        "dir/trailing/",
    ];

    let mut recv = FileReceiverSession::new(
        6001,
        TransferProtocolMode::V3,
        attack_paths.len() as u32,
        1024,
        HostOsKind::Windows,
        0,
    );

    for bad in attack_paths {
        assert!(
            sanitize_relative_path(bad).is_err(),
            "sanitize_relative_path must reject {bad:?}"
        );
        assert!(
            resolve_safe_destination(dest.path(), bad).is_err(),
            "resolve_safe_destination must reject {bad:?}"
        );
        let err = recv
            .start_entry(&FileEntryStartPayload {
                transfer_id: 6001,
                entry_id: 1,
                rel_path: bad.to_owned(),
                size_bytes: 16,
                resume_offset_bytes: 0,
                resume_accepted: false,
            })
            .expect_err("FileReceiverSession must reject malicious path");
        assert!(
            matches!(err, FileEngineError::InvalidPath(_)),
            "expected InvalidPath for {bad:?}, got {err:?}"
        );
    }

    // Malicious path packed inside a small-file batch frame must also be rejected.
    let evil_bytes = b"not allowed".to_vec();
    let evil_digest = StreamHasher::hash_oneshot(HashAlgorithm::Blake3, &evil_bytes).to_hex();
    let mut evil_enc = SmallFileBatchEncoder::default();
    evil_enc
        .push(SmallFileBatchEntry {
            entry_id: 1,
            rel_path: "../escaped_batch.txt".to_owned(),
            file_bytes: evil_bytes,
            digest_hex: evil_digest,
        })
        .expect("push raw batch entry");
    let mut batch_codec = AdaptiveLz4Codec::new_for_batch(TransferProtocolMode::V3);
    let (evil_wire, evil_flags, evil_raw_len) = evil_enc
        .finish_frame(&mut batch_codec)
        .expect("encode evil batch");
    let batch_err = recv
        .ingest_chunk(
            &FileChunkFrame {
                transfer_id: 6001,
                entry_id: 1,
                offset_bytes: 0,
                chunk_flags: evil_flags,
                raw_len: evil_raw_len as u32,
                payload: evil_wire,
            },
            100,
        )
        .expect_err("batch ingestion must reject traversal path");
    assert!(matches!(batch_err, FileEngineError::InvalidPath(_)));

    // Zero files created on disk by any malicious input.
    assert_eq!(
        std::fs::read_dir(dest.path()).expect("read dest").count(),
        0,
        "malicious paths must create 0 files on disk"
    );

    // Symlink escape guard (directory symlink and direct file symlink pointing outside dest).
    #[cfg(unix)]
    {
        let dir_link = dest.path().join("escape_dir");
        std::os::unix::fs::symlink(outside.path(), &dir_link).expect("create dir symlink");
        let res = resolve_safe_destination(dest.path(), "escape_dir/stolen.txt");
        assert!(
            matches!(res, Err(PathSanitizeError::SymlinkEscape(_))),
            "expected SymlinkEscape for dir symlink, got {res:?}"
        );

        let outside_secret = outside.path().join("secret.txt");
        std::fs::write(&outside_secret, "top-secret").expect("write outside secret");
        let file_link = dest.path().join("secret_link.txt");
        std::os::unix::fs::symlink(&outside_secret, &file_link).expect("create file symlink");
        let res2 = resolve_safe_destination(dest.path(), "secret_link.txt");
        assert!(
            matches!(res2, Err(PathSanitizeError::SymlinkEscape(_))),
            "expected SymlinkEscape for file symlink, got {res2:?}"
        );

        std::fs::remove_file(&dir_link).expect("remove dir symlink");
        std::fs::remove_file(&file_link).expect("remove file symlink");
    }

    // Valid relative paths still resolve strictly inside canonicalized dest.
    let canonical_dest = std::fs::canonicalize(dest.path()).expect("canonicalize dest");
    let valid_path = resolve_safe_destination(dest.path(), "projects\\rust/console.txt")
        .expect("valid relative path");
    assert!(valid_path.starts_with(&canonical_dest));
    assert!(valid_path.ends_with(Path::new("projects").join("rust").join("console.txt")));

    // 4-way concurrent same-name atomic commit ("a.txt") with zero overwrite.
    let barrier = Arc::new(Barrier::new(4));
    let mut handles = Vec::with_capacity(4);
    for idx in 0..4usize {
        let dir = dest.path().to_path_buf();
        let barrier = Arc::clone(&barrier);
        handles.push(thread::spawn(move || {
            let staging = AtomicStagingCommitter::staging_path_for(
                &dir,
                "a.txt",
                &format!("worker_{idx}"),
            )
            .expect("staging path");
            let payload = format!("payload-{idx}");
            std::fs::write(&staging, &payload).expect("write staging file");
            barrier.wait();
            let final_path =
                AtomicStagingCommitter::commit_staging_no_overwrite(&staging, &dir, "a.txt")
                    .expect("atomic non-overwrite commit");
            (final_path, payload)
        }));
    }

    let mut actual_names = BTreeSet::new();
    let mut actual_payloads = HashSet::new();
    for handle in handles {
        let (path, expected_payload) = handle.join().expect("thread join");
        assert_eq!(path.parent(), Some(dest.path()));
        let content = std::fs::read_to_string(&path).expect("read committed file");
        assert_eq!(content, expected_payload, "zero overwrite invariant violated");
        actual_names.insert(
            path.file_name()
                .and_then(|s| s.to_str())
                .expect("utf-8 filename")
                .to_owned(),
        );
        actual_payloads.insert(content);
    }

    let expected_names: BTreeSet<String> = ["a.txt", "a (1).txt", "a (2).txt", "a (3).txt"]
        .into_iter()
        .map(str::to_owned)
        .collect();
    let expected_payloads: HashSet<String> =
        ["payload-0", "payload-1", "payload-2", "payload-3"]
            .into_iter()
            .map(str::to_owned)
            .collect();
    assert_eq!(actual_names, expected_names);
    assert_eq!(actual_payloads, expected_payloads);

    // Ensure zero leftover `.midisplay-part` files and zero extra files in dest.
    let disk_entries: BTreeSet<String> = std::fs::read_dir(dest.path())
        .expect("list dest")
        .map(|e| {
            e.expect("dir entry")
                .file_name()
                .to_string_lossy()
                .into_owned()
        })
        .collect();
    assert_eq!(disk_entries, expected_names);
    assert_eq!(
        std::fs::read_dir(outside.path()).expect("list outside").count(),
        if cfg!(unix) { 1 } else { 0 }
    );

    // Commit failure safety: existing `a.txt` must remain 100% untouched.
    let a_txt_path = dest.path().join("a.txt");
    let original_a = std::fs::read_to_string(&a_txt_path).expect("read original a.txt");

    let missing_staging = dest.path().join(".missing.midisplay-part");
    assert!(matches!(
        AtomicStagingCommitter::commit_staging_no_overwrite(
            &missing_staging,
            dest.path(),
            "a.txt"
        ),
        Err(CommitError::StagingMissing(_))
    ));

    let valid_staging =
        AtomicStagingCommitter::staging_path_for(dest.path(), "a.txt", "fail_case")
            .expect("valid staging path");
    std::fs::write(&valid_staging, "should-not-overwrite").expect("write fail-case staging");
    assert!(matches!(
        AtomicStagingCommitter::commit_staging_no_overwrite(
            &valid_staging,
            dest.path(),
            "../evil.txt"
        ),
        Err(CommitError::InvalidPath(_))
    ));
    assert!(matches!(
        AtomicStagingCommitter::commit_staging_no_overwrite(
            &valid_staging,
            dest.path(),
            "CON.txt"
        ),
        Err(CommitError::InvalidPath(_))
    ));
    std::fs::remove_file(&valid_staging).expect("clean fail-case staging");

    let dir_as_staging = dest.path().join("not_a_file");
    std::fs::create_dir(&dir_as_staging).expect("create fake dir staging");
    assert!(matches!(
        AtomicStagingCommitter::commit_staging_no_overwrite(
            &dir_as_staging,
            dest.path(),
            "a.txt"
        ),
        Err(CommitError::StagingIsNotRegularFile(_))
    ));
    std::fs::remove_dir(&dir_as_staging).expect("clean fake dir staging");

    assert_eq!(
        std::fs::read_to_string(&a_txt_path).expect("re-read a.txt"),
        original_a,
        "failed commits must never alter existing a.txt"
    );
}

#[test]
fn sim_06_clipboard_anti_loop_and_drag_isolation() {
    let mut mac = ClipboardFsm::new("host-mac");
    let mut win = ClipboardFsm::new("host-win");

    // 1. Privacy filter blocks concealed/password-manager clipboard items silently.
    let concealed_cases: &[(&[&str], Option<bool>)] = &[
        (&["public.utf8-plain-text", "org.nspasteboard.ConcealedType"], None),
        (&["com.agilebits.onepassword8"], None),
        (
            &[
                "org.nspasteboard.TransientType",
                "org.nspasteboard.AutoGeneratedType",
            ],
            None,
        ),
        (&["ExcludeClipboardContentFromMonitorProcessing"], None),
        (&["CanIncludeInClipboardHistory"], Some(false)),
        (&["CanIncludeInClipboardHistory"], None),
        (&["Clipboard Viewer Ignore"], None),
        (&["text/plain", "x-kde-passwordManagerHint"], None),
    ];
    for (formats, history_allowed) in concealed_cases {
        assert!(ClipboardPrivacyFilter::is_concealed(formats, *history_allowed));
        assert_eq!(
            mac.on_local_clipboard_change(
                formats,
                *history_allowed,
                Some(1),
                LocalClipboardPayload::Text("s3cr3t-password".to_owned()),
                100,
            ),
            ClipboardRouteDecision::IgnorePrivacy
        );
    }
    assert_eq!(mac.clock().logical_clock(), 0);

    // 2. Echo loop suppression (zero A -> B -> A ping-pong), with +1 change_count drift allowed.
    let (clk1, text1) = match mac.on_local_clipboard_change(
        &["public.utf8-plain-text"],
        Some(true),
        Some(10),
        LocalClipboardPayload::Text("hello MiDisplay".to_owned()),
        1_000,
    ) {
        ClipboardRouteDecision::SendControlText {
            logical_clock,
            text,
            ..
        } => (logical_clock, text),
        other => panic!("expected SendControlText, got {other:?}"),
    };
    let applied = win.on_remote_text("host-mac", clk1, text1.clone(), Some(50), 1_100);
    assert!(!applied.triggers_file_receive());
    assert!(matches!(applied, ClipboardRemoteAction::ApplyText { .. }));

    // OS observer echoes the remote write back (+1 drift) -> MUST be suppressed.
    assert_eq!(
        win.on_local_clipboard_change(
            &["text/plain"],
            Some(true),
            Some(51),
            LocalClipboardPayload::Text(text1.clone()),
            1_200,
        ),
        ClipboardRouteDecision::IgnoreEcho
    );
    // Replaying the same remote update to either peer is rejected as stale.
    assert_eq!(
        win.on_remote_text("host-mac", clk1, text1.clone(), Some(52), 1_250),
        ClipboardRemoteAction::IgnoredStale
    );
    assert_eq!(
        mac.on_remote_text("host-mac", clk1, text1.clone(), Some(11), 1_250),
        ClipboardRemoteAction::IgnoredStale
    );
    // A subsequent genuine user copy of identical text IS sent (token is strictly one-shot).
    assert!(matches!(
        win.on_local_clipboard_change(
            &["text/plain"],
            Some(true),
            Some(53),
            LocalClipboardPayload::Text(text1),
            1_300,
        ),
        ClipboardRouteDecision::SendControlText { .. }
    ));

    // 3. LWW deterministic tie-break on simultaneous edits.
    let mut peer_a = ClipboardFsm::new("host-alpha");
    let mut peer_b = ClipboardFsm::new("host-omega");
    let ca = match peer_a.on_local_clipboard_change(
        &["text/plain"],
        Some(true),
        Some(1),
        LocalClipboardPayload::Text("from-alpha".to_owned()),
        2_000,
    ) {
        ClipboardRouteDecision::SendControlText { logical_clock, .. } => logical_clock,
        other => panic!("unexpected {other:?}"),
    };
    let cb = match peer_b.on_local_clipboard_change(
        &["text/plain"],
        Some(true),
        Some(1),
        LocalClipboardPayload::Text("from-omega".to_owned()),
        2_000,
    ) {
        ClipboardRouteDecision::SendControlText { logical_clock, .. } => logical_clock,
        other => panic!("unexpected {other:?}"),
    };
    assert_eq!(ca, cb);
    // "host-omega" > "host-alpha": alpha accepts omega; omega rejects alpha.
    assert!(matches!(
        peer_a.on_remote_text("host-omega", cb, "from-omega".to_owned(), Some(2), 2_100),
        ClipboardRemoteAction::ApplyText { .. }
    ));
    assert_eq!(
        peer_b.on_remote_text("host-alpha", ca, "from-alpha".to_owned(), Some(2), 2_100),
        ClipboardRemoteAction::IgnoredStale
    );
    assert_eq!(peer_a.clock().last_accepted(), peer_b.clock().last_accepted());
    assert_eq!(peer_a.clock().last_accepted().origin_host_id, "host-omega");

    // 4. Clear-index invariant: arming, clearing, remote overwrite, and disabling never trigger pull.
    let make_index = |clock_val: u64, name: &str| RemoteFileIndexPayload {
        origin_host_id: "host-mac".to_owned(),
        logical_clock: clock_val,
        token_hex: "c".repeat(64),
        item_count: 1,
        total_known_bytes: 8192,
        items: vec![FileIndexItem {
            name: name.to_owned(),
            size_bytes: Some(8192),
            is_dir: false,
        }],
        issued_mono_us: 3_000,
        expires_mono_us: 3_000 + FILE_TOKEN_TTL_US,
    };

    let arm1 = win.on_remote_file_index(make_index(10, "report.pdf"), 3_100);
    assert!(!arm1.triggers_file_receive());
    assert!(win.armed_remote_file_index().is_some());

    let cleared = win.clear_remote_file_index();
    assert_eq!(cleared, ClipboardRemoteAction::ClearedRemoteFileIndex);
    assert!(!cleared.triggers_file_receive());
    assert!(win.armed_remote_file_index().is_none());

    let _ = win.on_remote_file_index(make_index(11, "slides.pptx"), 3_200);
    let override_text = win.on_remote_text("host-mac", 12, "plain".to_owned(), Some(60), 3_300);
    assert!(!override_text.triggers_file_receive());
    assert!(win.armed_remote_file_index().is_none());

    let _ = win.on_remote_file_index(make_index(13, "archive.zip"), 3_400);
    let disabled = win.set_enabled(false).expect("disable clears armed index");
    assert!(!disabled.triggers_file_receive());
    assert!(win.armed_remote_file_index().is_none());
    assert!(win.set_enabled(true).is_none());

    // 5. 4-quadrant drag 30s token isolation leaves armed clipboard file index untouched.
    let armed_keep = make_index(14, "armed-keep.zip");
    let _ = win.on_remote_file_index(armed_keep.clone(), 4_000);

    assert_eq!(
        DragDirection::from_os_pair(HostOsKind::MacOs, HostOsKind::Windows),
        DragDirection::MacToWin
    );
    assert_eq!(
        DragDirection::from_os_pair(HostOsKind::Windows, HostOsKind::MacOs),
        DragDirection::WinToMac
    );
    assert_eq!(
        DragDirection::from_os_pair(HostOsKind::MacOs, HostOsKind::MacOs),
        DragDirection::MacToMac
    );
    assert_eq!(
        DragDirection::from_os_pair(HostOsKind::Windows, HostOsKind::Windows),
        DragDirection::WinToWin
    );

    let mut mac_drag = DragCoordinator::new();
    let mut win_drag = DragCoordinator::new();
    let sync = mac_drag.authorize_outbound(
        901,
        "host-mac",
        "host-win",
        HostOsKind::MacOs,
        HostOsKind::Windows,
        vec![FileIndexItem {
            name: "dragged_photo.png".to_owned(),
            size_bytes: Some(4096),
            is_dir: false,
        }],
        vec!["/Users/demo/dragged_photo.png".to_owned()],
        5_000_000,
    );
    let drag_token = sync.drag_token_hex.clone().expect("drag token");
    assert_eq!(sync.direction, DragDirection::MacToWin);
    assert!(matches!(
        win_drag.handle_inbound_sync(sync, 5_100_000),
        DragInboundEvent::SessionArmed(_)
    ));

    let pull = win_drag
        .handle_drop_commit(
            DragDropCommitMsg {
                session_id: 901,
                target_host_id: "host-win".to_owned(),
                drag_token_hex: drag_token.clone(),
                drop_dir_hint: Some("Downloads".to_owned()),
            },
            5_200_000,
        )
        .expect("drop commit");
    assert_eq!(pull.drag_token_hex, drag_token);
    assert!(mac_drag
        .validate_and_consume_token(&drag_token, 5_300_000)
        .is_some());
    // Strictly one-shot: replay fails.
    assert!(mac_drag
        .validate_and_consume_token(&drag_token, 5_300_001)
        .is_none());

    // 30s TTL expiry check on both sender and receiver.
    let expired_sync = mac_drag.authorize_outbound(
        902,
        "host-mac",
        "host-win",
        HostOsKind::Windows,
        HostOsKind::MacOs,
        vec![FileIndexItem {
            name: "stale.bin".to_owned(),
            size_bytes: Some(128),
            is_dir: false,
        }],
        vec!["C:\\Temp\\stale.bin".to_owned()],
        6_000_000,
    );
    let expired_token = expired_sync.drag_token_hex.clone().expect("expired token");
    let _ = win_drag.handle_inbound_sync(expired_sync, 6_000_000);
    let after_ttl = 6_000_000 + DRAG_TOKEN_TTL_US + 1;
    assert!(mac_drag
        .validate_and_consume_token(&expired_token, after_ttl)
        .is_none());
    assert_eq!(
        win_drag.handle_drop_commit(
            DragDropCommitMsg {
                session_id: 902,
                target_host_id: "host-mac".to_owned(),
                drag_token_hex: expired_token,
                drop_dir_hint: None,
            },
            after_ttl,
        ),
        Err(DragError::TokenExpired)
    );

    // Cancel clears inbound drag session without touching clipboard armed index.
    let mut cancel_sync = mac_drag.authorize_outbound(
        903,
        "host-mac",
        "host-win",
        HostOsKind::MacOs,
        HostOsKind::MacOs,
        vec![],
        vec![],
        7_000_000,
    );
    let _ = win_drag.handle_inbound_sync(cancel_sync.clone(), 7_000_000);
    cancel_sync.sub_type = DragSyncSubType::Cancel;
    cancel_sync.drag_token_hex = None;
    assert_eq!(
        win_drag.handle_inbound_sync(cancel_sync, 7_100_000),
        DragInboundEvent::SessionCleared {
            session_id: 903,
            reason: DragSyncSubType::Cancel,
        }
    );

    // Armed remote file index remained 100% untouched throughout every drag lifecycle step.
    assert_eq!(win.armed_remote_file_index(), Some(&armed_keep));
}
