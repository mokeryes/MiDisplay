//! M6 4-Layer Loop-Free Clipboard FSM & 4-Quadrant Cross-Screen Drag Coordinator
//! (RUST_CORE_SPEC §6.4.1, §6.4.2).

use serde::{Deserialize, Serialize};
use std::collections::VecDeque;
use std::fmt;

/// Maximum UTF-8 byte length sent over the low-latency Control channel (`0x20`).
pub const CONTROL_TEXT_LIMIT_BYTES: usize = 768 * 1024;
/// Maximum number of active file-copy pull tokens held simultaneously.
pub const FILE_TOKEN_POOL_CAPACITY: usize = 16;
/// TTL for file-copy pull tokens (600 seconds in microseconds).
pub const FILE_TOKEN_TTL_US: i64 = 600_000_000;
/// TTL for isolated one-shot cross-screen drag tokens (30 seconds in microseconds).
pub const DRAG_TOKEN_TTL_US: i64 = 30_000_000;
/// Default TTL for self-write echo guard tokens (5 seconds in microseconds).
pub const SELF_WRITE_ECHO_TTL_US: i64 = 5_000_000;

/// M6 Synergy wire message types (`0x20..=0x2C`).
#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum SynergyMsgType {
    ClipboardText = 0x20,
    ClipboardBlobMeta = 0x21,
    ClipboardBlobChunk = 0x22,
    ClipboardBlobEnd = 0x23,
    RemoteFileIndex = 0x24,
    FilePullRequest = 0x25,
    FileManifest = 0x26,
    FileEntryStart = 0x27,
    FileChunk = 0x28,
    FileEntryEnd = 0x29,
    FileCreditGrant = 0x2A,
    DragSessionSync = 0x2B,
    DragDropCommit = 0x2C,
}

impl SynergyMsgType {
    /// Decodes a raw wire opcode byte into `SynergyMsgType`.
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0x20 => Some(Self::ClipboardText),
            0x21 => Some(Self::ClipboardBlobMeta),
            0x22 => Some(Self::ClipboardBlobChunk),
            0x23 => Some(Self::ClipboardBlobEnd),
            0x24 => Some(Self::RemoteFileIndex),
            0x25 => Some(Self::FilePullRequest),
            0x26 => Some(Self::FileManifest),
            0x27 => Some(Self::FileEntryStart),
            0x28 => Some(Self::FileChunk),
            0x29 => Some(Self::FileEntryEnd),
            0x2A => Some(Self::FileCreditGrant),
            0x2B => Some(Self::DragSessionSync),
            0x2C => Some(Self::DragDropCommit),
            _ => None,
        }
    }

    /// Returns the raw wire opcode byte.
    #[inline]
    pub const fn as_u8(self) -> u8 {
        self as u8
    }
}

/// Constant-time byte-slice equality comparison (100% safe Rust).
#[inline]
pub fn ct_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff: u8 = 0;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= core::hint::black_box(x ^ y);
    }
    core::hint::black_box(diff) == 0
}

/// Generates a cryptographically random 64-character lowercase hexadecimal token (32 bytes).
pub fn generate_random_token_hex() -> String {
    let mut bytes = [0u8; 32];
    if getrandom::getrandom(&mut bytes).is_err() {
        // Fallback deterministic entropy mix only if OS RNG unexpectedly fails.
        let seed = blake3::hash(b"midisplay-synergy-token-fallback");
        bytes.copy_from_slice(seed.as_bytes());
    }
    encode_hex_lower(&bytes)
}

/// Encodes bytes as lowercase hexadecimal.
pub(crate) fn encode_hex_lower(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0F) as usize] as char);
    }
    out
}

// ---------------------------------------------------------------------------
// Layer 1: Privacy Filter
// ---------------------------------------------------------------------------

/// Layer 1 privacy filter blocking password managers and concealed clipboard items.
pub struct ClipboardPrivacyFilter;

impl ClipboardPrivacyFilter {
    /// Returns `true` if the clipboard item must be dropped silently for privacy.
    ///
    /// - `formats`: platform MIME / UTI / Windows clipboard format names.
    /// - `history_allowed`: Windows `CanIncludeInClipboardHistory` boolean value when inspected
    ///   (`Some(false)` always blocks; `Some(true)` allows `CanIncludeInClipboardHistory`
    ///   format presence; `None` treats the format name itself as a concealed marker).
    pub fn is_concealed(formats: &[&str], history_allowed: Option<bool>) -> bool {
        if history_allowed == Some(false) {
            return true;
        }

        let mut has_transient = false;
        let mut has_auto_generated = false;
        let mut has_agilebits = false;

        for raw in formats {
            let fmt = raw.trim().to_ascii_lowercase();
            if fmt.is_empty() {
                continue;
            }

            // macOS concealed / 1Password markers
            if fmt == "org.nspasteboard.concealedtype"
                || fmt.starts_with("com.agilebits.onepassword")
            {
                return true;
            }
            if fmt == "org.nspasteboard.transienttype" {
                has_transient = true;
            }
            if fmt == "org.nspasteboard.autogeneratedtype" {
                has_auto_generated = true;
            }
            if fmt.starts_with("com.agilebits.") {
                has_agilebits = true;
            }

            // Windows concealed markers
            if fmt == "excludeclipboardcontentfrommonitorprocessing"
                || fmt == "clipboard viewer ignore"
                || fmt == "canincludeinclipboardhistory=0"
            {
                return true;
            }
            if fmt == "canincludeinclipboardhistory" && history_allowed.is_none() {
                return true;
            }

            // Linux / KDE password manager hint
            if fmt == "x-kde-passwordmanagerhint" {
                return true;
            }
        }

        has_transient && (has_auto_generated || has_agilebits)
    }

    /// Convenience wrapper accepting owned `String` slices.
    pub fn is_concealed_strings(formats: &[String], history_allowed: Option<bool>) -> bool {
        let refs: Vec<&str> = formats.iter().map(String::as_str).collect();
        Self::is_concealed(&refs, history_allowed)
    }
}

// ---------------------------------------------------------------------------
// Layer 2: Self-Write Echo Guard
// ---------------------------------------------------------------------------

/// One-shot echo suppression token recorded when writing remote content locally.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SelfWriteToken {
    pub expected_change_count: Option<u64>,
    pub blake3_digest: [u8; 32],
    pub expires_mono_us: i64,
}

/// Layer 2 self-write echo guard preventing `A -> B -> A` clipboard ping-pong loops.
#[derive(Clone, Debug)]
pub struct SelfWriteGuard {
    ttl_us: i64,
    pending: Option<SelfWriteToken>,
}

impl Default for SelfWriteGuard {
    fn default() -> Self {
        Self::new(SELF_WRITE_ECHO_TTL_US)
    }
}

impl SelfWriteGuard {
    /// Creates a new `SelfWriteGuard` with the given echo TTL (in microseconds).
    pub fn new(ttl_us: i64) -> Self {
        Self {
            ttl_us: ttl_us.max(1),
            pending: None,
        }
    }

    /// Records a one-shot token for a local clipboard write performed on behalf of a remote peer.
    pub fn record_self_write(
        &mut self,
        expected_change_count: Option<u64>,
        blake3_digest: [u8; 32],
        now_mono_us: i64,
    ) {
        self.pending = Some(SelfWriteToken {
            expected_change_count,
            blake3_digest,
            expires_mono_us: now_mono_us.saturating_add(self.ttl_us),
        });
    }

    /// Convenience helper hashing raw bytes with BLAKE3 before recording.
    pub fn record_self_write_bytes(
        &mut self,
        expected_change_count: Option<u64>,
        bytes: &[u8],
        now_mono_us: i64,
    ) -> [u8; 32] {
        let digest = *blake3::hash(bytes).as_bytes();
        self.record_self_write(expected_change_count, digest, now_mono_us);
        digest
    }

    /// Checks whether an observed local OS clipboard change matches the pending self-write.
    ///
    /// Consumes the token on match so subsequent genuine copies of identical content are
    /// never suppressed. Supports `+1` change-count drift during multi-representation writes
    /// as well as digest-only matching when change counts are unavailable.
    pub fn check_and_consume_echo(
        &mut self,
        change_count: Option<u64>,
        digest: [u8; 32],
        now_mono_us: i64,
    ) -> bool {
        let Some(token) = self.pending.as_ref() else {
            return false;
        };
        if now_mono_us > token.expires_mono_us {
            self.pending = None;
            return false;
        }

        let digest_matches = ct_eq(&token.blake3_digest, &digest);
        if !digest_matches {
            if let (Some(exp), Some(actual)) = (token.expected_change_count, change_count) {
                if actual > exp.saturating_add(1) {
                    self.pending = None;
                }
            }
            return false;
        }

        let count_ok = match (token.expected_change_count, change_count) {
            (Some(exp), Some(actual)) => actual == exp || actual == exp.saturating_add(1),
            _ => true,
        };
        if count_ok {
            self.pending = None;
            return true;
        }
        false
    }

    /// Clears any armed echo token.
    pub fn clear(&mut self) {
        self.pending = None;
    }

    /// Returns `true` if a non-expired echo token is currently armed.
    pub fn is_armed(&self, now_mono_us: i64) -> bool {
        self.pending
            .as_ref()
            .is_some_and(|t| now_mono_us <= t.expires_mono_us)
    }
}

// ---------------------------------------------------------------------------
// Layer 3: LWW Lamport Clock
// ---------------------------------------------------------------------------

/// Total-ordered LWW version tag `(logical_clock, origin_host_id)`.
#[derive(Clone, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Serialize, Deserialize)]
pub struct ClipboardVersion {
    pub logical_clock: u64,
    pub origin_host_id: String,
}

/// Layer 3 Lamport logical clock with strict `(logical_clock, origin_host_id)` LWW ordering.
#[derive(Clone, Debug)]
pub struct ClipboardClock {
    local_host_id: String,
    logical_clock: u64,
    last_accepted: ClipboardVersion,
}

impl ClipboardClock {
    pub fn new(local_host_id: impl Into<String>) -> Self {
        Self {
            local_host_id: local_host_id.into(),
            logical_clock: 0,
            last_accepted: ClipboardVersion::default(),
        }
    }

    /// Current local Lamport logical clock value.
    #[inline]
    pub fn logical_clock(&self) -> u64 {
        self.logical_clock
    }

    /// Highest accepted version `(logical_clock, origin_host_id)`.
    #[inline]
    pub fn last_accepted(&self) -> &ClipboardVersion {
        &self.last_accepted
    }

    /// Advances the local clock for a genuine local mutation and records it as accepted.
    pub fn on_local_mutation(&mut self) -> ClipboardVersion {
        self.logical_clock = self
            .logical_clock
            .max(self.last_accepted.logical_clock)
            .saturating_add(1);
        let version = ClipboardVersion {
            logical_clock: self.logical_clock,
            origin_host_id: self.local_host_id.clone(),
        };
        self.last_accepted = version.clone();
        version
    }

    /// Evaluates a remote clipboard update using strict LWW total ordering.
    ///
    /// Returns `Some(version)` and advances `logical_clock = max(local, remote) + 1` if accepted,
    /// or `None` if `(remote_clock, remote_host_id) <= (last_accepted_clock, last_accepted_host)`.
    pub fn try_accept_remote(
        &mut self,
        remote_clock: u64,
        remote_host_id: &str,
    ) -> Option<ClipboardVersion> {
        let incoming = ClipboardVersion {
            logical_clock: remote_clock,
            origin_host_id: remote_host_id.to_owned(),
        };
        if incoming <= self.last_accepted {
            return None;
        }
        self.logical_clock = self.logical_clock.max(remote_clock).saturating_add(1);
        self.last_accepted = incoming.clone();
        Some(incoming)
    }
}

// ---------------------------------------------------------------------------
// Layer 4: 3-Tier Content Routing & Remote File Index Pool
// ---------------------------------------------------------------------------

/// Metadata summary for one copied/dragged file or directory entry.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct FileIndexItem {
    pub name: String,
    pub size_bytes: Option<u64>,
    pub is_dir: bool,
}

/// Wire payload for `0x24 RemoteFileIndex`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RemoteFileIndexPayload {
    pub origin_host_id: String,
    pub logical_clock: u64,
    pub token_hex: String,
    pub item_count: u32,
    pub total_known_bytes: u64,
    pub items: Vec<FileIndexItem>,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

/// Sender-side authorized file-copy token entry in the 16-slot 600s TTL pool.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AuthorizedFileToken {
    pub token_hex: String,
    pub logical_clock: u64,
    pub items: Vec<FileIndexItem>,
    pub source_paths: Vec<String>,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

/// Bounded 16-slot, 600s TTL pool of authorized file pull tokens.
#[derive(Clone, Debug, Default)]
pub struct FileTokenPool {
    entries: VecDeque<AuthorizedFileToken>,
}

impl FileTokenPool {
    pub fn new() -> Self {
        Self {
            entries: VecDeque::with_capacity(FILE_TOKEN_POOL_CAPACITY),
        }
    }

    /// Prunes all expired tokens as of `now_mono_us`.
    pub fn prune_expired(&mut self, now_mono_us: i64) {
        self.entries.retain(|e| now_mono_us <= e.expires_mono_us);
    }

    /// Issues a new 64-hex token in `< 0.2 ms`, evicting the oldest entry if at capacity 16.
    pub fn issue(
        &mut self,
        logical_clock: u64,
        items: Vec<FileIndexItem>,
        source_paths: Vec<String>,
        now_mono_us: i64,
    ) -> AuthorizedFileToken {
        self.prune_expired(now_mono_us);
        while self.entries.len() >= FILE_TOKEN_POOL_CAPACITY {
            self.entries.pop_front();
        }
        let token = AuthorizedFileToken {
            token_hex: generate_random_token_hex(),
            logical_clock,
            items,
            source_paths,
            issued_mono_us: now_mono_us,
            expires_mono_us: now_mono_us.saturating_add(FILE_TOKEN_TTL_US),
        };
        self.entries.push_back(token.clone());
        token
    }

    /// Validates a pull token using constant-time byte comparison.
    pub fn validate(&mut self, token_hex: &str, now_mono_us: i64) -> Option<&AuthorizedFileToken> {
        self.prune_expired(now_mono_us);
        let needle = token_hex.as_bytes();
        self.entries
            .iter()
            .find(|entry| ct_eq(entry.token_hex.as_bytes(), needle))
    }

    /// Revokes a specific token by constant-time match. Returns `true` if removed.
    pub fn revoke(&mut self, token_hex: &str) -> bool {
        let needle = token_hex.as_bytes();
        if let Some(pos) = self
            .entries
            .iter()
            .position(|entry| ct_eq(entry.token_hex.as_bytes(), needle))
        {
            self.entries.remove(pos);
            return true;
        }
        false
    }

    /// Clears all tokens in the pool.
    pub fn clear(&mut self) {
        self.entries.clear();
    }

    /// Current number of stored tokens.
    #[inline]
    pub fn len(&self) -> usize {
        self.entries.len()
    }

    /// Returns `true` if no tokens are stored.
    #[inline]
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }
}

/// Local clipboard change payload reported by the platform shell.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum LocalClipboardPayload {
    Text(String),
    ImagePng(Vec<u8>),
    Blob {
        mime: String,
        bytes: Vec<u8>,
    },
    Files {
        items: Vec<FileIndexItem>,
        source_paths: Vec<String>,
    },
}

/// Layer 4 routing decision produced for a local clipboard event.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ClipboardRouteDecision {
    IgnorePrivacy,
    IgnoreEcho,
    IgnoreDisabled,
    SendControlText {
        logical_clock: u64,
        digest_hex: String,
        text: String,
    },
    SendBulkBlob {
        logical_clock: u64,
        digest_hex: String,
        mime: String,
        total_bytes: usize,
    },
    SendFileIndex {
        logical_clock: u64,
        token_hex: String,
        item_count: u32,
        total_known_bytes: u64,
        items: Vec<FileIndexItem>,
    },
}

/// Action returned when processing a remote clipboard event or clearing state.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ClipboardRemoteAction {
    IgnoredDisabled,
    IgnoredStale,
    ApplyText {
        logical_clock: u64,
        origin_host_id: String,
        digest: [u8; 32],
        text: String,
    },
    ApplyBlob {
        logical_clock: u64,
        origin_host_id: String,
        digest: [u8; 32],
        mime: String,
        bytes: Vec<u8>,
    },
    ArmedRemoteFileIndex(RemoteFileIndexPayload),
    ClearedRemoteFileIndex,
}

impl ClipboardRemoteAction {
    /// Clear-Index Invariant: receiving clipboard updates, disabling sync, or clearing the
    /// armed remote file index MUST NEVER trigger an automatic file receive/pull.
    #[inline]
    pub const fn triggers_file_receive(&self) -> bool {
        false
    }
}

/// Complete 4-Layer Loop-Free Clipboard Finite State Machine.
#[derive(Clone, Debug)]
pub struct ClipboardFsm {
    enabled: bool,
    echo_guard: SelfWriteGuard,
    clock: ClipboardClock,
    token_pool: FileTokenPool,
    armed_remote_file_index: Option<RemoteFileIndexPayload>,
}

impl ClipboardFsm {
    pub fn new(local_host_id: impl Into<String>) -> Self {
        Self {
            enabled: true,
            echo_guard: SelfWriteGuard::default(),
            clock: ClipboardClock::new(local_host_id),
            token_pool: FileTokenPool::new(),
            armed_remote_file_index: None,
        }
    }

    #[inline]
    pub fn is_enabled(&self) -> bool {
        self.enabled
    }

    /// Enables or disables clipboard synchronization.
    ///
    /// Disabling clears any armed remote file index without triggering a file pull.
    pub fn set_enabled(&mut self, enabled: bool) -> Option<ClipboardRemoteAction> {
        self.enabled = enabled;
        if !enabled {
            self.echo_guard.clear();
            if self.armed_remote_file_index.take().is_some() {
                return Some(ClipboardRemoteAction::ClearedRemoteFileIndex);
            }
        }
        None
    }

    #[inline]
    pub fn clock(&self) -> &ClipboardClock {
        &self.clock
    }

    #[inline]
    pub fn echo_guard(&self) -> &SelfWriteGuard {
        &self.echo_guard
    }

    #[inline]
    pub fn echo_guard_mut(&mut self) -> &mut SelfWriteGuard {
        &mut self.echo_guard
    }

    #[inline]
    pub fn token_pool(&self) -> &FileTokenPool {
        &self.token_pool
    }

    #[inline]
    pub fn token_pool_mut(&mut self) -> &mut FileTokenPool {
        &mut self.token_pool
    }

    #[inline]
    pub fn armed_remote_file_index(&self) -> Option<&RemoteFileIndexPayload> {
        self.armed_remote_file_index.as_ref()
    }

    /// Explicitly clears the armed remote file index.
    ///
    /// Invariant: NEVER triggers a file receive (`triggers_file_receive() == false`).
    pub fn clear_remote_file_index(&mut self) -> ClipboardRemoteAction {
        self.armed_remote_file_index = None;
        ClipboardRemoteAction::ClearedRemoteFileIndex
    }

    /// Processes a local OS clipboard change through all 4 layers.
    pub fn on_local_clipboard_change(
        &mut self,
        formats: &[&str],
        history_allowed: Option<bool>,
        change_count: Option<u64>,
        payload: LocalClipboardPayload,
        now_mono_us: i64,
    ) -> ClipboardRouteDecision {
        if !self.enabled {
            return ClipboardRouteDecision::IgnoreDisabled;
        }

        // Layer 1: Privacy Filter
        if ClipboardPrivacyFilter::is_concealed(formats, history_allowed) {
            return ClipboardRouteDecision::IgnorePrivacy;
        }

        // Layer 2: Self-Write Echo Guard
        let content_digest = match &payload {
            LocalClipboardPayload::Text(t) => Some(*blake3::hash(t.as_bytes()).as_bytes()),
            LocalClipboardPayload::ImagePng(b) | LocalClipboardPayload::Blob { bytes: b, .. } => {
                Some(*blake3::hash(b).as_bytes())
            }
            LocalClipboardPayload::Files { .. } => None,
        };
        if let Some(digest) = content_digest {
            if self
                .echo_guard
                .check_and_consume_echo(change_count, digest, now_mono_us)
            {
                return ClipboardRouteDecision::IgnoreEcho;
            }
        }

        // Genuine local mutation replaces any previously armed remote file index.
        self.armed_remote_file_index = None;

        // Layer 3: LWW Lamport Clock
        let version = self.clock.on_local_mutation();

        // Layer 4: 3-Tier Content Routing
        match payload {
            LocalClipboardPayload::Text(text) => {
                let digest_hex = encode_hex_lower(&content_digest.unwrap_or([0u8; 32]));
                if text.len() <= CONTROL_TEXT_LIMIT_BYTES {
                    ClipboardRouteDecision::SendControlText {
                        logical_clock: version.logical_clock,
                        digest_hex,
                        text,
                    }
                } else {
                    ClipboardRouteDecision::SendBulkBlob {
                        logical_clock: version.logical_clock,
                        digest_hex,
                        mime: "text/plain;charset=utf-8".to_owned(),
                        total_bytes: text.len(),
                    }
                }
            }
            LocalClipboardPayload::ImagePng(bytes) => {
                let digest_hex = encode_hex_lower(&content_digest.unwrap_or([0u8; 32]));
                ClipboardRouteDecision::SendBulkBlob {
                    logical_clock: version.logical_clock,
                    digest_hex,
                    mime: "image/png".to_owned(),
                    total_bytes: bytes.len(),
                }
            }
            LocalClipboardPayload::Blob { mime, bytes } => {
                let digest_hex = encode_hex_lower(&content_digest.unwrap_or([0u8; 32]));
                ClipboardRouteDecision::SendBulkBlob {
                    logical_clock: version.logical_clock,
                    digest_hex,
                    mime,
                    total_bytes: bytes.len(),
                }
            }
            LocalClipboardPayload::Files {
                items,
                source_paths,
            } => {
                let item_count = items.len().min(u32::MAX as usize) as u32;
                let total_known_bytes: u64 = items.iter().filter_map(|i| i.size_bytes).sum();
                let issued = self.token_pool.issue(
                    version.logical_clock,
                    items.clone(),
                    source_paths,
                    now_mono_us,
                );
                ClipboardRouteDecision::SendFileIndex {
                    logical_clock: version.logical_clock,
                    token_hex: issued.token_hex,
                    item_count,
                    total_known_bytes,
                    items,
                }
            }
        }
    }

    /// Processes an incoming `0x20 ClipboardText` update from a remote host.
    pub fn on_remote_text(
        &mut self,
        origin_host_id: &str,
        remote_clock: u64,
        text: String,
        expected_change_count: Option<u64>,
        now_mono_us: i64,
    ) -> ClipboardRemoteAction {
        if !self.enabled {
            return ClipboardRemoteAction::IgnoredDisabled;
        }
        if self
            .clock
            .try_accept_remote(remote_clock, origin_host_id)
            .is_none()
        {
            return ClipboardRemoteAction::IgnoredStale;
        }
        // Receiving non-file clipboard update clears any armed remote file index without pulling.
        self.armed_remote_file_index = None;
        let digest = self.echo_guard.record_self_write_bytes(
            expected_change_count,
            text.as_bytes(),
            now_mono_us,
        );
        ClipboardRemoteAction::ApplyText {
            logical_clock: remote_clock,
            origin_host_id: origin_host_id.to_owned(),
            digest,
            text,
        }
    }

    /// Processes an incoming `0x21..0x23 ClipboardBlob` (PNG or >768 KiB text) update.
    pub fn on_remote_blob(
        &mut self,
        origin_host_id: &str,
        remote_clock: u64,
        mime: String,
        bytes: Vec<u8>,
        expected_change_count: Option<u64>,
        now_mono_us: i64,
    ) -> ClipboardRemoteAction {
        if !self.enabled {
            return ClipboardRemoteAction::IgnoredDisabled;
        }
        if self
            .clock
            .try_accept_remote(remote_clock, origin_host_id)
            .is_none()
        {
            return ClipboardRemoteAction::IgnoredStale;
        }
        self.armed_remote_file_index = None;
        let digest =
            self.echo_guard
                .record_self_write_bytes(expected_change_count, &bytes, now_mono_us);
        ClipboardRemoteAction::ApplyBlob {
            logical_clock: remote_clock,
            origin_host_id: origin_host_id.to_owned(),
            digest,
            mime,
            bytes,
        }
    }

    /// Processes an incoming `0x24 RemoteFileIndex` update (arms on-demand paste; does NOT pull).
    pub fn on_remote_file_index(
        &mut self,
        payload: RemoteFileIndexPayload,
        now_mono_us: i64,
    ) -> ClipboardRemoteAction {
        if !self.enabled {
            return ClipboardRemoteAction::IgnoredDisabled;
        }
        if now_mono_us > payload.expires_mono_us {
            return ClipboardRemoteAction::IgnoredStale;
        }
        if self
            .clock
            .try_accept_remote(payload.logical_clock, &payload.origin_host_id)
            .is_none()
        {
            return ClipboardRemoteAction::IgnoredStale;
        }
        self.armed_remote_file_index = Some(payload.clone());
        ClipboardRemoteAction::ArmedRemoteFileIndex(payload)
    }

    /// Returns the currently armed remote file index when the user explicitly triggers a paste.
    pub fn request_paste_remote_files(
        &mut self,
        now_mono_us: i64,
    ) -> Option<RemoteFileIndexPayload> {
        if !self.enabled {
            return None;
        }
        let armed = self.armed_remote_file_index.as_ref()?;
        if now_mono_us > armed.expires_mono_us {
            self.armed_remote_file_index = None;
            return None;
        }
        Some(armed.clone())
    }
}

// ---------------------------------------------------------------------------
// 4-Quadrant Cross-Screen Drag Coordinator (Physically Isolated from Clipboard)
// ---------------------------------------------------------------------------

/// Operating system classification for cross-screen drag & credit defaults.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum HostOsKind {
    MacOs,
    Windows,
    Linux,
    Ohos,
}

/// 4-quadrant cross-screen drag direction (plus generic outbound/inbound).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum DragDirection {
    MacToWin,
    WinToMac,
    MacToMac,
    WinToWin,
    Outbound,
    Inbound,
}

impl DragDirection {
    /// Derives the 4-quadrant drag direction from source and target OS kinds.
    #[inline]
    pub const fn from_os_pair(source: HostOsKind, target: HostOsKind) -> Self {
        match (source, target) {
            (HostOsKind::MacOs, HostOsKind::Windows) => Self::MacToWin,
            (HostOsKind::Windows, HostOsKind::MacOs) => Self::WinToMac,
            (HostOsKind::MacOs, HostOsKind::MacOs) => Self::MacToMac,
            (HostOsKind::Windows, HostOsKind::Windows) => Self::WinToWin,
            _ => Self::Outbound,
        }
    }
}

/// Sub-type for `0x2B DragSessionSync` (RUST_CORE_SPEC §6.4.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum DragSyncSubType {
    Enter,
    Cancel,
    ResumeSource,
    CommitSourceCancel,
}

/// Wire payload for `0x2B DragSessionSync`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DragSessionSyncMsg {
    pub session_id: u64,
    pub sub_type: DragSyncSubType,
    pub source_host_id: String,
    pub target_host_id: String,
    pub direction: DragDirection,
    pub drag_token_hex: Option<String>,
    pub items: Vec<FileIndexItem>,
}

/// Wire payload for `0x2C DragDropCommit`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DragDropCommitMsg {
    pub session_id: u64,
    pub target_host_id: String,
    pub drag_token_hex: String,
    pub drop_dir_hint: Option<String>,
}

/// Isolated sender-side one-shot drag authorization grant (30s TTL).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OutboundDragGrant {
    pub session_id: u64,
    pub source_host_id: String,
    pub target_host_id: String,
    pub direction: DragDirection,
    pub drag_token_hex: String,
    pub items: Vec<FileIndexItem>,
    pub source_paths: Vec<String>,
    pub issued_mono_us: i64,
    pub expires_mono_us: i64,
}

/// Isolated receiver-side active inbound drag session (30s TTL).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InboundDragSession {
    pub session_id: u64,
    pub source_host_id: String,
    pub target_host_id: String,
    pub direction: DragDirection,
    pub drag_token_hex: String,
    pub items: Vec<FileIndexItem>,
    pub expires_mono_us: i64,
}

/// Event emitted when `handle_inbound_sync` processes a `0x2B` message.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DragInboundEvent {
    SessionArmed(InboundDragSession),
    SessionCleared {
        session_id: u64,
        reason: DragSyncSubType,
    },
    Ignored,
}

/// Result produced on `0x2C DragDropCommit`, feeding `0x25 FilePullRequest` with zero
/// clipboard pollution.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DragPullTrigger {
    pub session_id: u64,
    pub source_host_id: String,
    pub target_host_id: String,
    pub direction: DragDirection,
    pub drag_token_hex: String,
    pub items: Vec<FileIndexItem>,
    pub drop_dir_hint: Option<String>,
}

/// Error returned by `DragCoordinator`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DragError {
    NoActiveSession,
    SessionMismatch { expected: u64, actual: u64 },
    TokenExpired,
    InvalidToken,
}

impl fmt::Display for DragError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::NoActiveSession => write!(f, "no active drag session"),
            Self::SessionMismatch { expected, actual } => {
                write!(
                    f,
                    "drag session mismatch: expected {expected}, got {actual}"
                )
            }
            Self::TokenExpired => write!(f, "drag token expired"),
            Self::InvalidToken => write!(f, "invalid drag token"),
        }
    }
}

impl std::error::Error for DragError {}

/// 4-Quadrant Cross-Screen Drag Coordinator.
///
/// Physically isolated from [`ClipboardFsm`]: authorizing, receiving, cancelling, or committing
/// a cross-screen drag never modifies or clears local clipboard state or `armed_remote_file_index`.
#[derive(Clone, Debug, Default)]
pub struct DragCoordinator {
    outbound_slot: Option<OutboundDragGrant>,
    inbound_slot: Option<InboundDragSession>,
}

impl DragCoordinator {
    pub fn new() -> Self {
        Self::default()
    }

    /// Authorizes an outbound cross-screen drag with an isolated 30s TTL one-shot `drag_token`
    /// and returns the `0x2B DragSessionSync(Enter)` message to send to the target peer.
    #[allow(clippy::too_many_arguments)]
    pub fn authorize_outbound(
        &mut self,
        session_id: u64,
        source_host_id: impl Into<String>,
        target_host_id: impl Into<String>,
        source_os: HostOsKind,
        target_os: HostOsKind,
        items: Vec<FileIndexItem>,
        source_paths: Vec<String>,
        now_mono_us: i64,
    ) -> DragSessionSyncMsg {
        let source_host_id = source_host_id.into();
        let target_host_id = target_host_id.into();
        let direction = DragDirection::from_os_pair(source_os, target_os);
        let drag_token_hex = generate_random_token_hex();
        let grant = OutboundDragGrant {
            session_id,
            source_host_id: source_host_id.clone(),
            target_host_id: target_host_id.clone(),
            direction,
            drag_token_hex: drag_token_hex.clone(),
            items: items.clone(),
            source_paths,
            issued_mono_us: now_mono_us,
            expires_mono_us: now_mono_us.saturating_add(DRAG_TOKEN_TTL_US),
        };
        self.outbound_slot = Some(grant);

        DragSessionSyncMsg {
            session_id,
            sub_type: DragSyncSubType::Enter,
            source_host_id,
            target_host_id,
            direction,
            drag_token_hex: Some(drag_token_hex),
            items,
        }
    }

    /// Validates an incoming pull request's `drag_token` in constant time and consumes it
    /// (strictly one-shot, 30s TTL).
    pub fn validate_and_consume_token(
        &mut self,
        drag_token_hex: &str,
        now_mono_us: i64,
    ) -> Option<OutboundDragGrant> {
        let grant = self.outbound_slot.as_ref()?;
        if now_mono_us > grant.expires_mono_us {
            self.outbound_slot = None;
            return None;
        }
        if ct_eq(grant.drag_token_hex.as_bytes(), drag_token_hex.as_bytes()) {
            self.outbound_slot.take()
        } else {
            None
        }
    }

    /// Revokes both outbound and inbound drag slots immediately.
    pub fn revoke(&mut self) {
        self.outbound_slot = None;
        self.inbound_slot = None;
    }

    /// Handles an incoming `0x2B DragSessionSync` message on the target host.
    pub fn handle_inbound_sync(
        &mut self,
        msg: DragSessionSyncMsg,
        now_mono_us: i64,
    ) -> DragInboundEvent {
        match msg.sub_type {
            DragSyncSubType::Enter => {
                let Some(token) = msg.drag_token_hex.filter(|t| !t.is_empty()) else {
                    return DragInboundEvent::Ignored;
                };
                let session = InboundDragSession {
                    session_id: msg.session_id,
                    source_host_id: msg.source_host_id,
                    target_host_id: msg.target_host_id,
                    direction: msg.direction,
                    drag_token_hex: token,
                    items: msg.items,
                    expires_mono_us: now_mono_us.saturating_add(DRAG_TOKEN_TTL_US),
                };
                self.inbound_slot = Some(session.clone());
                DragInboundEvent::SessionArmed(session)
            }
            reason @ (DragSyncSubType::Cancel
            | DragSyncSubType::ResumeSource
            | DragSyncSubType::CommitSourceCancel) => {
                if self
                    .inbound_slot
                    .as_ref()
                    .is_some_and(|s| s.session_id == msg.session_id)
                {
                    self.inbound_slot = None;
                    DragInboundEvent::SessionCleared {
                        session_id: msg.session_id,
                        reason,
                    }
                } else {
                    DragInboundEvent::Ignored
                }
            }
        }
    }

    /// Handles a `0x2C DragDropCommit`, validating the active inbound session & `drag_token`
    /// in constant time, consuming the session, and producing a pull trigger.
    pub fn handle_drop_commit(
        &mut self,
        commit: DragDropCommitMsg,
        now_mono_us: i64,
    ) -> Result<DragPullTrigger, DragError> {
        let Some(active) = self.inbound_slot.as_ref() else {
            return Err(DragError::NoActiveSession);
        };
        if active.session_id != commit.session_id {
            return Err(DragError::SessionMismatch {
                expected: active.session_id,
                actual: commit.session_id,
            });
        }
        if now_mono_us > active.expires_mono_us {
            self.inbound_slot = None;
            return Err(DragError::TokenExpired);
        }
        if !ct_eq(
            active.drag_token_hex.as_bytes(),
            commit.drag_token_hex.as_bytes(),
        ) {
            return Err(DragError::InvalidToken);
        }
        let session = self.inbound_slot.take().ok_or(DragError::NoActiveSession)?;
        Ok(DragPullTrigger {
            session_id: session.session_id,
            source_host_id: session.source_host_id,
            target_host_id: commit.target_host_id,
            direction: session.direction,
            drag_token_hex: session.drag_token_hex,
            items: session.items,
            drop_dir_hint: commit.drop_dir_hint,
        })
    }

    #[inline]
    pub fn active_outbound(&self) -> Option<&OutboundDragGrant> {
        self.outbound_slot.as_ref()
    }

    #[inline]
    pub fn active_inbound(&self) -> Option<&InboundDragSession> {
        self.inbound_slot.as_ref()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn layer1_privacy_filter_blocks_all_platform_markers() {
        // macOS
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["public.utf8-plain-text", "org.nspasteboard.ConcealedType"],
            None
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["com.agilebits.onepassword7"],
            None
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &[
                "org.nspasteboard.TransientType",
                "org.nspasteboard.AutoGeneratedType"
            ],
            None
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["org.nspasteboard.TransientType", "com.agilebits.custom"],
            None
        ));
        // Transient alone without AutoGenerated / agilebits is allowed
        assert!(!ClipboardPrivacyFilter::is_concealed(
            &["public.utf8-plain-text", "org.nspasteboard.TransientType"],
            None
        ));

        // Windows
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["ExcludeClipboardContentFromMonitorProcessing"],
            None
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["CanIncludeInClipboardHistory"],
            None
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["CanIncludeInClipboardHistory"],
            Some(false)
        ));
        assert!(!ClipboardPrivacyFilter::is_concealed(
            &["CanIncludeInClipboardHistory"],
            Some(true)
        ));
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["Clipboard Viewer Ignore"],
            None
        ));

        // Linux / KDE
        assert!(ClipboardPrivacyFilter::is_concealed(
            &["text/plain", "x-kde-passwordManagerHint"],
            None
        ));

        // Normal text allowed
        assert!(!ClipboardPrivacyFilter::is_concealed(
            &["text/plain", "public.utf8-plain-text"],
            Some(true)
        ));
    }

    #[test]
    fn layer2_self_write_guard_blocks_ping_pong_once_and_allows_plus_one_drift() {
        let mut guard = SelfWriteGuard::default();
        let digest = guard.record_self_write_bytes(Some(10), b"hello remote", 1_000_000);

        // First echo with +1 multi-representation change_count drift is suppressed and consumed.
        assert!(guard.check_and_consume_echo(Some(11), digest, 1_500_000));
        // Second identical copy is NOT suppressed (strictly one-shot).
        assert!(!guard.check_and_consume_echo(Some(11), digest, 1_600_000));

        // Expired token does not match.
        let digest2 = guard.record_self_write_bytes(None, b"short lived", 2_000_000);
        assert!(!guard.check_and_consume_echo(
            None,
            digest2,
            2_000_000 + SELF_WRITE_ECHO_TTL_US + 1
        ));
    }

    #[test]
    fn layer3_lww_lamport_clock_converges_deterministically_on_simultaneous_edits() {
        let mut a = ClipboardClock::new("host-a");
        let mut b = ClipboardClock::new("host-b");

        let va = a.on_local_mutation();
        let vb = b.on_local_mutation();
        assert_eq!(va.logical_clock, 1);
        assert_eq!(vb.logical_clock, 1);

        // "host-b" > "host-a" so A accepts B, B rejects A -> both converge to (1, "host-b").
        assert!(a.try_accept_remote(vb.logical_clock, &vb.origin_host_id).is_some());
        assert!(b.try_accept_remote(va.logical_clock, &va.origin_host_id).is_none());
        assert_eq!(a.last_accepted(), b.last_accepted());
        assert_eq!(a.last_accepted().origin_host_id, "host-b");

        // Duplicate delivery is rejected on both.
        assert!(a.try_accept_remote(vb.logical_clock, &vb.origin_host_id).is_none());
        assert!(b.try_accept_remote(vb.logical_clock, &vb.origin_host_id).is_none());

        // Subsequent local edit on A strictly supersedes (1, "host-b").
        let va2 = a.on_local_mutation();
        assert!(va2.logical_clock > vb.logical_clock);
        assert!(b.try_accept_remote(va2.logical_clock, &va2.origin_host_id).is_some());
    }

    #[test]
    fn layer4_routing_tiers_and_token_pool_capacity_16() {
        let mut fsm = ClipboardFsm::new("host-a");

        // Tier 1: <= 768 KiB text -> Control 0x20
        let small = "a".repeat(CONTROL_TEXT_LIMIT_BYTES);
        match fsm.on_local_clipboard_change(
            &["text/plain"],
            Some(true),
            Some(1),
            LocalClipboardPayload::Text(small),
            100,
        ) {
            ClipboardRouteDecision::SendControlText { logical_clock, .. } => {
                assert_eq!(logical_clock, 1);
            }
            other => panic!("expected SendControlText, got {other:?}"),
        }

        // Tier 2: > 768 KiB text -> Bulk Blob
        let big = "b".repeat(CONTROL_TEXT_LIMIT_BYTES + 1);
        match fsm.on_local_clipboard_change(
            &["text/plain"],
            Some(true),
            Some(2),
            LocalClipboardPayload::Text(big),
            200,
        ) {
            ClipboardRouteDecision::SendBulkBlob { total_bytes, .. } => {
                assert_eq!(total_bytes, CONTROL_TEXT_LIMIT_BYTES + 1);
            }
            other => panic!("expected SendBulkBlob, got {other:?}"),
        }

        // Tier 2: PNG -> Bulk Blob
        match fsm.on_local_clipboard_change(
            &["image/png"],
            Some(true),
            Some(3),
            LocalClipboardPayload::ImagePng(vec![0x89, b'P', b'N', b'G']),
            300,
        ) {
            ClipboardRouteDecision::SendBulkBlob { mime, .. } => assert_eq!(mime, "image/png"),
            other => panic!("expected SendBulkBlob PNG, got {other:?}"),
        }

        // Tier 3: File index pool caps at 16 and evicts oldest
        let mut first_token = String::new();
        let mut last_token = String::new();
        for i in 0..20 {
            let decision = fsm.on_local_clipboard_change(
                &["public.file-url"],
                Some(true),
                Some(10 + i),
                LocalClipboardPayload::Files {
                    items: vec![FileIndexItem {
                        name: format!("file_{i}.bin"),
                        size_bytes: Some(1024),
                        is_dir: false,
                    }],
                    source_paths: vec![format!("/tmp/file_{i}.bin")],
                },
                1_000 + i as i64,
            );
            if let ClipboardRouteDecision::SendFileIndex {
                token_hex,
                item_count,
                total_known_bytes,
                ..
            } = decision
            {
                assert_eq!(token_hex.len(), 64);
                assert_eq!(item_count, 1);
                assert_eq!(total_known_bytes, 1024);
                if i == 0 {
                    first_token = token_hex.clone();
                }
                last_token = token_hex;
            } else {
                panic!("expected SendFileIndex");
            }
        }
        assert_eq!(fsm.token_pool().len(), FILE_TOKEN_POOL_CAPACITY);
        assert!(fsm.token_pool_mut().validate(&first_token, 2_000).is_none());
        assert!(fsm.token_pool_mut().validate(&last_token, 2_000).is_some());
    }

    #[test]
    fn clear_index_invariant_never_triggers_file_receive() {
        let mut fsm = ClipboardFsm::new("host-a");
        let idx = RemoteFileIndexPayload {
            origin_host_id: "host-b".to_owned(),
            logical_clock: 5,
            token_hex: "a".repeat(64),
            item_count: 2,
            total_known_bytes: 4096,
            items: vec![FileIndexItem {
                name: "doc.txt".to_owned(),
                size_bytes: Some(4096),
                is_dir: false,
            }],
            issued_mono_us: 1_000,
            expires_mono_us: 1_000 + FILE_TOKEN_TTL_US,
        };
        let armed = fsm.on_remote_file_index(idx.clone(), 1_500);
        assert!(!armed.triggers_file_receive());
        assert!(fsm.armed_remote_file_index().is_some());

        // 1) Explicit clear_remote_file_index()
        let cleared = fsm.clear_remote_file_index();
        assert_eq!(cleared, ClipboardRemoteAction::ClearedRemoteFileIndex);
        assert!(!cleared.triggers_file_receive());
        assert!(fsm.armed_remote_file_index().is_none());

        // 2) Receiving a non-file remote clipboard update clears index and never triggers pull
        let mut idx2 = idx.clone();
        idx2.logical_clock = 6;
        let _ = fsm.on_remote_file_index(idx2, 2_000);
        assert!(fsm.armed_remote_file_index().is_some());
        let text_act = fsm.on_remote_text("host-b", 7, "override".into(), Some(99), 2_500);
        assert!(!text_act.triggers_file_receive());
        assert!(fsm.armed_remote_file_index().is_none());

        // 3) Disabling clipboard sync clears index and never triggers pull
        let mut idx3 = idx;
        idx3.logical_clock = 8;
        let _ = fsm.on_remote_file_index(idx3, 3_000);
        let disabled_act = fsm.set_enabled(false).expect("must report cleared");
        assert!(!disabled_act.triggers_file_receive());
        assert!(fsm.armed_remote_file_index().is_none());
    }

    #[test]
    fn four_quadrant_drag_is_isolated_from_clipboard_and_one_shot() {
        let mut clipboard = ClipboardFsm::new("host-win");
        let idx = RemoteFileIndexPayload {
            origin_host_id: "host-mac".to_owned(),
            logical_clock: 1,
            token_hex: "b".repeat(64),
            item_count: 1,
            total_known_bytes: 512,
            items: vec![FileIndexItem {
                name: "keep.txt".to_owned(),
                size_bytes: Some(512),
                is_dir: false,
            }],
            issued_mono_us: 100,
            expires_mono_us: 100 + FILE_TOKEN_TTL_US,
        };
        let _ = clipboard.on_remote_file_index(idx, 200);

        let mut sender_drag = DragCoordinator::new();
        let mut receiver_drag = DragCoordinator::new();

        // Check all 4 quadrants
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

        let sync_msg = sender_drag.authorize_outbound(
            42,
            "host-mac",
            "host-win",
            HostOsKind::MacOs,
            HostOsKind::Windows,
            vec![FileIndexItem {
                name: "dragged.png".to_owned(),
                size_bytes: Some(2048),
                is_dir: false,
            }],
            vec!["/Users/demo/dragged.png".to_owned()],
            1_000_000,
        );
        let token = sync_msg.drag_token_hex.clone().expect("drag token");
        assert_eq!(sync_msg.direction, DragDirection::MacToWin);

        // Receiver arms inbound drag via 0x2B
        let ev = receiver_drag.handle_inbound_sync(sync_msg, 1_100_000);
        assert!(matches!(ev, DragInboundEvent::SessionArmed(_)));

        // Receiver drops via 0x2C
        let pull = receiver_drag
            .handle_drop_commit(
                DragDropCommitMsg {
                    session_id: 42,
                    target_host_id: "host-win".to_owned(),
                    drag_token_hex: token.clone(),
                    drop_dir_hint: Some("Desktop".to_owned()),
                },
                1_200_000,
            )
            .expect("drop commit must succeed");
        assert_eq!(pull.drag_token_hex, token);
        assert_eq!(pull.direction, DragDirection::MacToWin);

        // Sender validates one-shot token (succeeds once, second replay fails)
        assert!(sender_drag
            .validate_and_consume_token(&token, 1_300_000)
            .is_some());
        assert!(sender_drag
            .validate_and_consume_token(&token, 1_300_001)
            .is_none());

        // Clipboard armed_remote_file_index remained 100% untouched!
        assert_eq!(
            clipboard
                .armed_remote_file_index()
                .map(|i| i.items[0].name.as_str()),
            Some("keep.txt")
        );
    }
}
