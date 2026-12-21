//! M6 Transfer protocol negotiation (`V3` vs `V2Legacy`), streaming BLAKE3 / SHA-256
//! digesting with non-destructive checkpoint snapshots, and 100% safe adaptive `lz4_flex`
//! compression (RUST_CORE_SPEC §2.3, §6.4.2).

use crate::clipboard::{ct_eq, encode_hex_lower};
use midisplay_proto::CapabilityFlags;
use serde::{Deserialize, Serialize};
use sha2::Digest as _;
use std::fmt;

/// `0x28 FileChunk` `chunk_flags` bit 0: payload contains a packed small-file batch.
pub const CHUNK_FLAG_BATCH_ENTRIES: u8 = 1 << 0;
/// `0x28 FileChunk` `chunk_flags` bit 1: payload is raw uncompressed bytes (LZ4 bypassed).
pub const CHUNK_FLAG_RAW: u8 = 1 << 1;
/// Bits 4..7 are reserved for `MDF3` framing and MUST remain `0` inside `chunk_flags`.
pub const CHUNK_FLAGS_RESERVED_MDF3_MASK: u8 = 0xF0;

/// Probe window size for first-chunk entropy/compressibility test (64 KiB).
pub const ENTROPY_PROBE_BYTES: usize = 64 * 1024;
/// Minimum compression ratio numerator (`1.08x` = `108 / 100`).
pub const MIN_COMPRESSION_RATIO_NUM: usize = 108;
/// Minimum compression ratio denominator (`100`).
pub const MIN_COMPRESSION_RATIO_DEN: usize = 100;
/// Hard ceiling for any single decompressed chunk (1 MiB) guarding against decompression bombs.
pub const MAX_DECOMPRESSED_CHUNK_BYTES: usize = 1024 * 1024;

/// Negotiated file transfer protocol mode.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum TransferProtocolMode {
    /// v3 engine: BLAKE3 streaming digest + adaptive safe LZ4 compression + small-file batching.
    V3,
    /// Legacy v2 compatibility mode: SHA-256 + raw uncompressed chunks.
    V2Legacy,
}

/// Negotiates the transfer protocol mode from local feature flag and peer capabilities.
///
/// Returns [`TransferProtocolMode::V3`] iff `local_v3_enabled` is `true` AND the peer
/// advertises `CapabilityFlags::CAP_FILE_PULL_STREAM`; otherwise falls back to
/// [`TransferProtocolMode::V2Legacy`].
#[inline]
pub fn negotiate_protocol_mode(
    local_v3_enabled: bool,
    peer_caps: CapabilityFlags,
) -> TransferProtocolMode {
    if local_v3_enabled && peer_caps.contains(CapabilityFlags::CAP_FILE_PULL_STREAM) {
        TransferProtocolMode::V3
    } else {
        TransferProtocolMode::V2Legacy
    }
}

/// Codec and digest verification errors.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CodecError {
    InvalidHexDigest,
    ReservedFlagsSet(u8),
    TruncatedLz4Header,
    DecompressedSizeExceedsLimit { declared: usize, limit: usize },
    Lz4Decompress(String),
}

impl fmt::Display for CodecError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidHexDigest => write!(f, "invalid 64-char hex digest"),
            Self::ReservedFlagsSet(flags) => {
                write!(f, "reserved MDF3 chunk_flags bits set: 0x{flags:02x}")
            }
            Self::TruncatedLz4Header => write!(f, "truncated LZ4 size-prepended header"),
            Self::DecompressedSizeExceedsLimit { declared, limit } => {
                write!(
                    f,
                    "declared decompressed size {declared} exceeds limit {limit}"
                )
            }
            Self::Lz4Decompress(msg) => write!(f, "LZ4 decompression failed: {msg}"),
        }
    }
}

impl std::error::Error for CodecError {}

// ---------------------------------------------------------------------------
// Streaming Hasher (BLAKE3 & Legacy v2 SHA-256)
// ---------------------------------------------------------------------------

/// Digest algorithm selected by protocol mode.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum HashAlgorithm {
    Blake3,
    Sha256,
}

impl HashAlgorithm {
    #[inline]
    pub const fn for_mode(mode: TransferProtocolMode) -> Self {
        match mode {
            TransferProtocolMode::V3 => Self::Blake3,
            TransferProtocolMode::V2Legacy => Self::Sha256,
        }
    }
}

/// 32-byte digest value tagged with its hash algorithm.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct DigestValue {
    pub algorithm: HashAlgorithm,
    pub bytes: [u8; 32],
}

impl DigestValue {
    /// Encodes the 32-byte digest as a 64-character lowercase hexadecimal string.
    pub fn to_hex(&self) -> String {
        encode_hex_lower(&self.bytes)
    }

    /// Parses a 64-character hexadecimal string into a `DigestValue`.
    pub fn from_hex(algorithm: HashAlgorithm, hex: &str) -> Result<Self, CodecError> {
        let raw = hex.as_bytes();
        if raw.len() != 64 {
            return Err(CodecError::InvalidHexDigest);
        }
        let mut bytes = [0u8; 32];
        for (idx, chunk) in raw.chunks_exact(2).enumerate() {
            let hi = decode_hex_nibble(chunk[0]).ok_or(CodecError::InvalidHexDigest)?;
            let lo = decode_hex_nibble(chunk[1]).ok_or(CodecError::InvalidHexDigest)?;
            bytes[idx] = (hi << 4) | lo;
        }
        Ok(Self { algorithm, bytes })
    }

    /// Constant-time digest comparison (also verifies algorithm match).
    #[inline]
    pub fn ct_eq(&self, other: &Self) -> bool {
        self.algorithm == other.algorithm && ct_eq(&self.bytes, &other.bytes)
    }
}

#[inline]
fn decode_hex_nibble(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

#[derive(Clone)]
enum HasherInner {
    Blake3(Box<blake3::Hasher>),
    Sha256(Box<sha2::Sha256>),
}

/// Unified incremental stream hasher supporting both BLAKE3 (v3) and SHA-256 (v2 legacy)
/// with non-destructive checkpoint snapshots.
#[derive(Clone)]
pub struct StreamHasher {
    inner: HasherInner,
    bytes_hashed: u64,
}

impl fmt::Debug for StreamHasher {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("StreamHasher")
            .field("algorithm", &self.algorithm())
            .field("bytes_hashed", &self.bytes_hashed)
            .finish()
    }
}

impl StreamHasher {
    pub fn new(algorithm: HashAlgorithm) -> Self {
        let inner = match algorithm {
            HashAlgorithm::Blake3 => HasherInner::Blake3(Box::new(blake3::Hasher::new())),
            HashAlgorithm::Sha256 => HasherInner::Sha256(Box::new(sha2::Sha256::new())),
        };
        Self {
            inner,
            bytes_hashed: 0,
        }
    }

    pub fn for_mode(mode: TransferProtocolMode) -> Self {
        Self::new(HashAlgorithm::for_mode(mode))
    }

    #[inline]
    pub fn algorithm(&self) -> HashAlgorithm {
        match self.inner {
            HasherInner::Blake3(_) => HashAlgorithm::Blake3,
            HasherInner::Sha256(_) => HashAlgorithm::Sha256,
        }
    }

    #[inline]
    pub fn bytes_hashed(&self) -> u64 {
        self.bytes_hashed
    }

    /// Feeds additional bytes into the running hasher.
    pub fn update(&mut self, data: &[u8]) {
        match &mut self.inner {
            HasherInner::Blake3(h) => {
                h.update(data);
            }
            HasherInner::Sha256(h) => {
                h.update(data);
            }
        }
        self.bytes_hashed = self.bytes_hashed.saturating_add(data.len() as u64);
    }

    /// Consumes the hasher and returns the final 32-byte digest.
    pub fn finalize(self) -> DigestValue {
        match self.inner {
            HasherInner::Blake3(h) => DigestValue {
                algorithm: HashAlgorithm::Blake3,
                bytes: *h.finalize().as_bytes(),
            },
            HasherInner::Sha256(h) => {
                let out = h.finalize();
                let mut bytes = [0u8; 32];
                bytes.copy_from_slice(&out);
                DigestValue {
                    algorithm: HashAlgorithm::Sha256,
                    bytes,
                }
            }
        }
    }

    /// Computes a prefix checkpoint digest WITHOUT resetting or disturbing the running hasher.
    pub fn clone_snapshot(&self) -> DigestValue {
        self.clone().finalize()
    }

    /// Computes a lowercase hex prefix checkpoint digest without resetting the running hasher.
    pub fn clone_snapshot_hex(&self) -> String {
        self.clone_snapshot().to_hex()
    }

    /// Computes a one-shot digest over `data`.
    pub fn hash_oneshot(algorithm: HashAlgorithm, data: &[u8]) -> DigestValue {
        let mut h = Self::new(algorithm);
        h.update(data);
        h.finalize()
    }
}

// ---------------------------------------------------------------------------
// Adaptive Safe LZ4 Compression
// ---------------------------------------------------------------------------

/// Per-stream adaptive LZ4 compression state.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum StreamCompressionState {
    PendingProbe,
    Enabled,
    BypassedRaw,
}

/// Returns `true` if the filename extension is known to be pre-compressed or incompressible.
pub fn is_incompressible_extension(file_name: &str) -> bool {
    let Some(ext) = file_name.rsplit('.').next() else {
        return false;
    };
    if ext.len() == file_name.len() {
        return false;
    }
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "zip"
            | "7z"
            | "rar"
            | "gz"
            | "gzip"
            | "zst"
            | "zstd"
            | "xz"
            | "bz2"
            | "lz4"
            | "br"
            | "mp4"
            | "m4v"
            | "mkv"
            | "mov"
            | "avi"
            | "webm"
            | "wmv"
            | "flv"
            | "m2ts"
            | "jpg"
            | "jpeg"
            | "png"
            | "webp"
            | "heic"
            | "heif"
            | "avif"
            | "gif"
            | "jxl"
            | "mp3"
            | "aac"
            | "m4a"
            | "ogg"
            | "opus"
            | "flac"
            | "wma"
            | "dmg"
            | "pkg"
            | "apk"
            | "ipa"
            | "jar"
            | "whl"
            | "deb"
            | "rpm"
            | "cab"
            | "msi"
            | "pdf"
            | "docx"
            | "xlsx"
            | "pptx"
            | "epub"
    )
}

/// Returns `true` if `prefix` matches a known pre-compressed/media file magic signature.
pub fn is_incompressible_magic(prefix: &[u8]) -> bool {
    // PNG
    if prefix.starts_with(&[0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A]) {
        return true;
    }
    // JPEG
    if prefix.starts_with(&[0xFF, 0xD8, 0xFF]) {
        return true;
    }
    // ZIP / APK / JAR / DOCX
    if prefix.starts_with(b"PK\x03\x04")
        || prefix.starts_with(b"PK\x05\x06")
        || prefix.starts_with(b"PK\x07\x08")
    {
        return true;
    }
    // GZIP
    if prefix.starts_with(&[0x1F, 0x8B]) {
        return true;
    }
    // ZSTD
    if prefix.starts_with(&[0x28, 0xB5, 0x2F, 0xFD]) {
        return true;
    }
    // 7z
    if prefix.starts_with(&[0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C]) {
        return true;
    }
    // RAR
    if prefix.starts_with(b"Rar!\x1a\x07") {
        return true;
    }
    // XZ
    if prefix.starts_with(&[0xFD, b'7', b'z', b'X', b'Z', 0x00]) {
        return true;
    }
    // BZIP2
    if prefix.starts_with(b"BZh") {
        return true;
    }
    // MP4 / MOV / HEIC / AVIF ISO-BMFF `ftyp` box at offset 4
    if prefix.len() >= 8 && &prefix[4..8] == b"ftyp" {
        return true;
    }
    // PDF
    if prefix.starts_with(b"%PDF-") {
        return true;
    }
    // Matroska / WebM EBML header
    if prefix.starts_with(&[0x1A, 0x45, 0xDF, 0xA3]) {
        return true;
    }
    // FLAC
    if prefix.starts_with(b"fLaC") {
        return true;
    }
    // OGG
    if prefix.starts_with(b"OggS") {
        return true;
    }
    // WebP (RIFF....WEBP)
    if prefix.len() >= 12 && &prefix[0..4] == b"RIFF" && &prefix[8..12] == b"WEBP" {
        return true;
    }
    // ID3-tagged MP3
    if prefix.starts_with(b"ID3") {
        return true;
    }
    false
}

/// Adaptive safe `lz4_flex` stream compressor/decompressor with extension, magic, and
/// `64 KiB` first-chunk `< 1.08x` entropy bypass.
#[derive(Clone, Debug)]
pub struct AdaptiveLz4Codec {
    protocol_mode: TransferProtocolMode,
    state: StreamCompressionState,
}

impl AdaptiveLz4Codec {
    /// Creates a new stream codec for `file_name` under `protocol_mode`.
    pub fn new(protocol_mode: TransferProtocolMode, file_name: &str) -> Self {
        let state = if protocol_mode == TransferProtocolMode::V2Legacy
            || is_incompressible_extension(file_name)
        {
            StreamCompressionState::BypassedRaw
        } else {
            StreamCompressionState::PendingProbe
        };
        Self {
            protocol_mode,
            state,
        }
    }

    /// Creates a stream codec for a packed small-file batch frame.
    pub fn new_for_batch(protocol_mode: TransferProtocolMode) -> Self {
        let state = match protocol_mode {
            TransferProtocolMode::V3 => StreamCompressionState::PendingProbe,
            TransferProtocolMode::V2Legacy => StreamCompressionState::BypassedRaw,
        };
        Self {
            protocol_mode,
            state,
        }
    }

    #[inline]
    pub fn protocol_mode(&self) -> TransferProtocolMode {
        self.protocol_mode
    }

    #[inline]
    pub fn state(&self) -> StreamCompressionState {
        self.state
    }

    #[inline]
    pub fn is_bypassed(&self) -> bool {
        self.state == StreamCompressionState::BypassedRaw
    }

    /// Compresses a single chunk according to the adaptive probe state.
    ///
    /// Returns `(wire_payload, chunk_flags)` where `CHUNK_FLAG_RAW` is set whenever raw
    /// bytes are transmitted, and reserved MDF3 bits `4..7` are guaranteed to be `0`.
    pub fn compress_chunk(&mut self, raw: &[u8]) -> (Vec<u8>, u8) {
        if raw.is_empty() {
            return (Vec::new(), CHUNK_FLAG_RAW);
        }

        match self.state {
            StreamCompressionState::BypassedRaw => (raw.to_vec(), CHUNK_FLAG_RAW),
            StreamCompressionState::PendingProbe => {
                if is_incompressible_magic(raw) {
                    self.state = StreamCompressionState::BypassedRaw;
                    return (raw.to_vec(), CHUNK_FLAG_RAW);
                }

                let probe_len = raw.len().min(ENTROPY_PROBE_BYTES);
                let probe = &raw[..probe_len];
                let compressed_probe = lz4_flex::block::compress_prepend_size(probe);

                // Require raw / compressed >= 1.08 (108 / 100)
                let passes_ratio = probe
                    .len()
                    .saturating_mul(MIN_COMPRESSION_RATIO_DEN)
                    >= compressed_probe
                        .len()
                        .saturating_mul(MIN_COMPRESSION_RATIO_NUM);

                if !passes_ratio {
                    self.state = StreamCompressionState::BypassedRaw;
                    return (raw.to_vec(), CHUNK_FLAG_RAW);
                }

                self.state = StreamCompressionState::Enabled;
                if probe_len == raw.len() {
                    (compressed_probe, 0)
                } else {
                    let compressed = lz4_flex::block::compress_prepend_size(raw);
                    if compressed.len() < raw.len() {
                        (compressed, 0)
                    } else {
                        (raw.to_vec(), CHUNK_FLAG_RAW)
                    }
                }
            }
            StreamCompressionState::Enabled => {
                let compressed = lz4_flex::block::compress_prepend_size(raw);
                if compressed.len() < raw.len() {
                    (compressed, 0)
                } else {
                    (raw.to_vec(), CHUNK_FLAG_RAW)
                }
            }
        }
    }

    /// Safely decompresses a chunk payload while enforcing `max_out <= MAX_DECOMPRESSED_CHUNK_BYTES`
    /// BEFORE invoking `lz4_flex::block::decompress_size_prepended` so malicious headers cannot
    /// trigger unbounded allocations.
    pub fn decompress_chunk(
        payload: &[u8],
        chunk_flags: u8,
        max_out: usize,
    ) -> Result<Vec<u8>, CodecError> {
        if (chunk_flags & CHUNK_FLAGS_RESERVED_MDF3_MASK) != 0 {
            return Err(CodecError::ReservedFlagsSet(chunk_flags));
        }

        let limit = max_out.min(MAX_DECOMPRESSED_CHUNK_BYTES);
        if (chunk_flags & CHUNK_FLAG_RAW) != 0 {
            if payload.len() > limit {
                return Err(CodecError::DecompressedSizeExceedsLimit {
                    declared: payload.len(),
                    limit,
                });
            }
            return Ok(payload.to_vec());
        }

        if payload.len() < 4 {
            return Err(CodecError::TruncatedLz4Header);
        }
        let declared = u32::from_le_bytes([payload[0], payload[1], payload[2], payload[3]]) as usize;
        if declared > limit {
            return Err(CodecError::DecompressedSizeExceedsLimit { declared, limit });
        }

        let out = lz4_flex::block::decompress_size_prepended(payload)
            .map_err(|e| CodecError::Lz4Decompress(e.to_string()))?;
        if out.len() > limit {
            return Err(CodecError::DecompressedSizeExceedsLimit {
                declared: out.len(),
                limit,
            });
        }
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn protocol_mode_negotiation_respects_flag_and_caps() {
        let caps_v3 = CapabilityFlags::CAP_FILE_PULL_STREAM;
        let caps_v2 = CapabilityFlags::CAP_CLIPBOARD_TEXT_IMAGE;
        assert_eq!(
            negotiate_protocol_mode(true, caps_v3),
            TransferProtocolMode::V3
        );
        assert_eq!(
            negotiate_protocol_mode(false, caps_v3),
            TransferProtocolMode::V2Legacy
        );
        assert_eq!(
            negotiate_protocol_mode(true, caps_v2),
            TransferProtocolMode::V2Legacy
        );
    }

    #[test]
    fn stream_hasher_checkpoint_snapshot_does_not_reset_running_hasher() {
        for mode in [TransferProtocolMode::V3, TransferProtocolMode::V2Legacy] {
            let part1 = b"first 4 MiB simulated prefix block";
            let part2 = b"second continuation block after reconnect";

            let mut running = StreamHasher::for_mode(mode);
            running.update(part1);
            let snap_hex = running.clone_snapshot_hex();

            let expected_prefix =
                StreamHasher::hash_oneshot(HashAlgorithm::for_mode(mode), part1).to_hex();
            assert_eq!(snap_hex, expected_prefix);

            running.update(part2);
            let full_digest = running.finalize();

            let mut combined = Vec::new();
            combined.extend_from_slice(part1);
            combined.extend_from_slice(part2);
            let expected_full =
                StreamHasher::hash_oneshot(HashAlgorithm::for_mode(mode), &combined);
            assert!(full_digest.ct_eq(&expected_full));
        }
    }

    #[test]
    fn adaptive_lz4_skips_video_and_random_and_compresses_source_code() {
        // 1) Incompressible extension (.mp4) immediately bypassed
        let mut video_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "movie.MP4");
        assert_eq!(video_codec.state(), StreamCompressionState::BypassedRaw);
        let (wire, flags) = video_codec.compress_chunk(&vec![0u8; 64 * 1024]);
        assert_eq!(flags, CHUNK_FLAG_RAW);
        assert_eq!(wire.len(), 64 * 1024);

        // 2) Incompressible magic (MP4 ftyp without extension) bypassed on first chunk
        let mut magic_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "blob.dat");
        let mut mp4_buf = vec![0u8; 4096];
        mp4_buf[4..8].copy_from_slice(b"ftyp");
        let (_, flags) = magic_codec.compress_chunk(&mp4_buf);
        assert_eq!(flags, CHUNK_FLAG_RAW);
        assert_eq!(magic_codec.state(), StreamCompressionState::BypassedRaw);

        // 3) High-entropy incompressible data fails 1.08x probe -> bypassed
        let mut rand_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "opaque.bin");
        let mut state: u64 = 0x9E37_79B9_7F4A_7C15;
        let mut pseudo_random = vec![0u8; 64 * 1024];
        for b in &mut pseudo_random {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            *b = (state & 0xFF) as u8;
        }
        let (wire_rand, flags_rand) = rand_codec.compress_chunk(&pseudo_random);
        assert_eq!(flags_rand, CHUNK_FLAG_RAW);
        assert_eq!(rand_codec.state(), StreamCompressionState::BypassedRaw);
        assert_eq!(wire_rand, pseudo_random);

        // 4) Source code compresses well (> 2.5x) and round-trips cleanly
        let mut src_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V3, "main.rs");
        let source = "pub fn hello_world() -> usize { let mut acc = 0; for i in 0..100 { acc += i; } acc }\n"
            .repeat(600);
        let (wire_src, flags_src) = src_codec.compress_chunk(source.as_bytes());
        assert_eq!(src_codec.state(), StreamCompressionState::Enabled);
        assert_eq!(flags_src & CHUNK_FLAG_RAW, 0);
        assert_eq!(flags_src & CHUNK_FLAGS_RESERVED_MDF3_MASK, 0);
        assert!(
            source.len() as f64 / wire_src.len() as f64 > 2.5,
            "expected >2.5x ratio on source code"
        );
        let decoded =
            AdaptiveLz4Codec::decompress_chunk(&wire_src, flags_src, MAX_DECOMPRESSED_CHUNK_BYTES)
                .expect("decompress source");
        assert_eq!(decoded, source.as_bytes());

        // 5) V2Legacy always bypasses compression
        let mut v2_codec = AdaptiveLz4Codec::new(TransferProtocolMode::V2Legacy, "main.rs");
        let (_, v2_flags) = v2_codec.compress_chunk(source.as_bytes());
        assert_eq!(v2_flags, CHUNK_FLAG_RAW);
    }

    #[test]
    fn decompress_rejects_malicious_bomb_header_and_reserved_bits_before_alloc() {
        // Fake header declaring 2 GiB uncompressed size
        let mut bomb = Vec::new();
        bomb.extend_from_slice(&(2_000_000_000u32).to_le_bytes());
        bomb.extend_from_slice(&[0u8; 16]);

        let err = AdaptiveLz4Codec::decompress_chunk(&bomb, 0, MAX_DECOMPRESSED_CHUNK_BYTES)
            .expect_err("must reject bomb before allocation");
        assert!(matches!(
            err,
            CodecError::DecompressedSizeExceedsLimit { .. }
        ));

        // Reserved MDF3 bits (4..7) rejected
        let err2 = AdaptiveLz4Codec::decompress_chunk(b"abc", 0x10 | CHUNK_FLAG_RAW, 1024)
            .expect_err("must reject reserved bits");
        assert_eq!(err2, CodecError::ReservedFlagsSet(0x10 | CHUNK_FLAG_RAW));
    }
}
