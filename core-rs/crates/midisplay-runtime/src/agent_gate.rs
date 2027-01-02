//! Phase 5 Zero-Overhead AI Agent Safety Gate & Keyed-BLAKE3 Hash-Chained Audit Log
//! (RUST_CORE_SPEC §9.1–§9.3, §8.1 `SIM-08`).
//!
//! Security & performance invariants:
//! - Factory default `AgentAuthLevel` is `Off (0)`.
//! - When `auth_level == Off` and no lease is active, hot paths execute a single branch check
//!   with zero heap allocations and zero audit I/O.
//! - Only `MdIntentOrigin::LocalUi` with `MD_INTENT_FLAG_USER_CONFIRMED` may raise
//!   `AgentAuthLevel` above `Off`, grant leases, or resume from `PausedByHuman`/`AwaitingConfirm`.
//! - Any physical human input during an active AI lease immediately transitions to
//!   `PausedByHuman` and emits `PreemptionAction::SweepAgentOnly` so ONLY the AI Agent's held
//!   keys are swept (preserving human held modifiers such as `Shift`).
//! - Sensitive boundaries (`Winlogon`, `ScreenSaver`, `SessionLocked`, `PasswordField`,
//!   `SecureEventInput`, `AxSecureTextField`) immediately suspend active/observe/paused leases to
//!   `AwaitingConfirm` and emit `PreemptionAction::SweepAgentOnly`. Resuming is refused until
//!   the OS explicitly signals `SensitiveBoundaryKind::Cleared`.
//! - Every security-relevant AI Agent action is appended to a Keyed-BLAKE3 hash chain using a
//!   CSPRNG 32-byte key (persisted lazily to `<data_dir>/audit/.audit_key` with `0600` mode on
//!   Unix) and `<data_dir>/audit/agent_audit.jsonl`, failing closed on audit persistence errors.

use crate::{AgentSessionSnapshot, RuntimeError};
use midisplay_proto::{ActorId, AgentAuthLevel, AgentSessionState, HostId, MdIntentOrigin};
use midisplay_synergy::AgentControlLease;
use serde::{Deserialize, Serialize};
use std::collections::VecDeque;
use std::fmt;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

/// Heartbeat TTL for an active AI Agent control lease (`5,000 ms` in microseconds).
pub const AGENT_LEASE_TTL_US: i64 = 5_000_000;

/// Genesis `prev_hash_blake3` for audit sequence `seq = 1` (64 `'0'` hex chars).
pub const AUDIT_GENESIS_PREV_HASH: &str =
    "0000000000000000000000000000000000000000000000000000000000000000";

/// Maximum number of audit entries retained in memory.
pub const MAX_IN_MEMORY_AUDIT_ENTRIES: usize = 8_192;

/// Generates 32 cryptographically random bytes via OS CSPRNG (`getrandom`).
fn generate_csprng_key() -> Result<[u8; 32], RuntimeError> {
    let mut key = [0u8; 32];
    getrandom::getrandom(&mut key)
        .map_err(|e| RuntimeError::Io(format!("OS CSPRNG failure generating audit MAC key: {e}")))?;
    Ok(key)
}

/// Generates a non-zero cryptographically random 64-bit token via OS CSPRNG (`getrandom`).
fn generate_random_nonzero_u64() -> Result<u64, RuntimeError> {
    let mut buf = [0u8; 8];
    for _ in 0..8 {
        getrandom::getrandom(&mut buf).map_err(|e| {
            RuntimeError::Io(format!("OS CSPRNG failure generating actor_short_id: {e}"))
        })?;
        let val = u64::from_le_bytes(buf);
        if val != 0 {
            return Ok(val);
        }
    }
    Err(RuntimeError::Io(
        "OS CSPRNG repeatedly produced zero actor_short_id".into(),
    ))
}

/// OS sensitive security boundary signals (RUST_CORE_SPEC §9.2.3).
#[repr(u8)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum SensitiveBoundaryKind {
    #[default]
    Cleared = 0,
    Winlogon = 1,
    ScreenSaver = 2,
    SessionLocked = 3,
    PasswordField = 4,
    SecureEventInput = 5,
    AxSecureTextField = 6,
}

impl SensitiveBoundaryKind {
    /// Decodes a raw `u8` FFI discriminant into `SensitiveBoundaryKind`.
    #[inline]
    pub const fn from_u8(v: u8) -> Option<Self> {
        match v {
            0 => Some(Self::Cleared),
            1 => Some(Self::Winlogon),
            2 => Some(Self::ScreenSaver),
            3 => Some(Self::SessionLocked),
            4 => Some(Self::PasswordField),
            5 => Some(Self::SecureEventInput),
            6 => Some(Self::AxSecureTextField),
            _ => None,
        }
    }

    /// Returns `true` for any active sensitive boundary (everything except `Cleared`).
    #[inline]
    pub const fn is_sensitive(self) -> bool {
        !matches!(self, Self::Cleared)
    }

    /// Canonical lowercase audit string name.
    #[inline]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Cleared => "cleared",
            Self::Winlogon => "winlogon",
            Self::ScreenSaver => "screen_saver",
            Self::SessionLocked => "session_locked",
            Self::PasswordField => "password_field",
            Self::SecureEventInput => "secure_event_input",
            Self::AxSecureTextField => "ax_secure_text_field",
        }
    }
}

/// Action returned by `AgentGate` instructing `kvm_ctl` whether to sweep AI Agent keys.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PreemptionAction {
    /// No key sweep required.
    None,
    /// Sweep ONLY keys and mouse buttons held by AI Agent actors (preserve human keys).
    SweepAgentOnly {
        lease_id: u64,
        source_host_id: HostId,
        actor: ActorId,
    },
}

/// Descriptor used to grant or activate an AI Agent session lease.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct GrantAgentLeaseRequest {
    #[serde(default)]
    pub lease_id: Option<u64>,
    #[serde(default)]
    pub actor_short_id: Option<u64>,
    #[serde(default)]
    pub agent_id: String,
    #[serde(default)]
    pub agent_name: String,
    #[serde(default)]
    pub source_host_id: Option<String>,
    #[serde(default)]
    pub target_host_id: Option<String>,
    #[serde(default)]
    pub target_display_key: String,
    /// `true` requests `Active` (requires `AgentAuthLevel::Interactive`); `false` requests `ObserveOnly`.
    #[serde(default = "default_true")]
    pub interactive: bool,
}

const fn default_true() -> bool {
    true
}

/// Tamper-evident local Keyed-BLAKE3 hash-chained audit entry (RUST_CORE_SPEC §9.2.4).
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AgentAuditEntry {
    pub seq: u64,
    pub ts_utc_ms: i64,
    pub agent_id: String,
    pub actor_id: u64,
    pub source_host_id: String,
    pub target_host_id: String,
    pub action_kind: String,
    pub target_bounds_or_digest: String,
    pub outcome: String,
    pub prev_hash_blake3: String,
    pub entry_hash_blake3: String,
}

/// Canonical subset of `AgentAuditEntry` excluding `entry_hash_blake3` for deterministic MACing.
#[derive(Serialize)]
struct CanonicalAuditRecord<'a> {
    seq: u64,
    ts_utc_ms: i64,
    agent_id: &'a str,
    actor_id: u64,
    source_host_id: &'a str,
    target_host_id: &'a str,
    action_kind: &'a str,
    target_bounds_or_digest: &'a str,
    outcome: &'a str,
    prev_hash_blake3: &'a str,
}

/// Structured error returned by [`verify_audit_chain`] and [`AgentGate::verify_audit_jsonl`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum AuditVerifyError {
    JsonParse {
        line: usize,
        message: String,
    },
    InvalidSequence {
        line: usize,
        expected: u64,
        actual: u64,
    },
    BrokenChainLink {
        line: usize,
        expected_prev: String,
        actual_prev: String,
    },
    MacMismatch {
        line: usize,
        seq: u64,
    },
    TailMismatch {
        expected_seq: u64,
        actual_seq: u64,
        expected_hash: String,
        actual_hash: String,
    },
}

impl fmt::Display for AuditVerifyError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::JsonParse { line, message } => {
                write!(f, "audit line {line}: json parse error: {message}")
            }
            Self::InvalidSequence {
                line,
                expected,
                actual,
            } => write!(
                f,
                "audit line {line}: invalid seq {actual}, expected {expected}"
            ),
            Self::BrokenChainLink {
                line,
                expected_prev,
                actual_prev,
            } => write!(
                f,
                "audit line {line}: broken chain link (expected {expected_prev}, got {actual_prev})"
            ),
            Self::MacMismatch { line, seq } => {
                write!(f, "audit line {line} (seq {seq}): Keyed-BLAKE3 MAC mismatch")
            }
            Self::TailMismatch {
                expected_seq,
                actual_seq,
                expected_hash,
                actual_hash,
            } => write!(
                f,
                "audit chain tail mismatch: expected seq {expected_seq} ({expected_hash}), got seq {actual_seq} ({actual_hash})"
            ),
        }
    }
}

impl std::error::Error for AuditVerifyError {}

/// Computes `blake3::keyed_hash(mac_key, canonical_json_without_entry_hash || prev_hash_blake3)`.
fn compute_entry_mac(mac_key: &[u8; 32], record: &CanonicalAuditRecord<'_>) -> String {
    let canonical = serde_json::to_string(record).unwrap_or_default();
    let mut hasher = blake3::Hasher::new_keyed(mac_key);
    hasher.update(canonical.as_bytes());
    hasher.update(record.prev_hash_blake3.as_bytes());
    hasher.finalize().to_hex().to_string()
}

/// Constant-time byte slice equality check for hex MAC comparison.
fn ct_eq_str(a: &str, b: &str) -> bool {
    let ab = a.as_bytes();
    let bb = b.as_bytes();
    if ab.len() != bb.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in ab.iter().zip(bb.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

/// Verified chain summary returned by internal verification helper.
struct VerifiedChainTail {
    count: usize,
    last_seq: u64,
    last_hash: String,
    entries: Vec<AgentAuditEntry>,
}

/// Verifies a JSONL Keyed-BLAKE3 audit chain starting at `(start_seq, start_prev_hash)`,
/// returning `(count, last_seq, last_hash, entries)`.
fn verify_audit_chain_from(
    mac_key: &[u8; 32],
    entries_jsonl: &str,
    start_seq: u64,
    start_prev_hash: &str,
    collect_entries: bool,
) -> Result<VerifiedChainTail, AuditVerifyError> {
    let mut expected_seq = start_seq;
    let mut expected_prev = start_prev_hash.to_owned();
    let mut valid_count = 0usize;
    let mut last_seq = start_seq.saturating_sub(1);
    let mut entries = Vec::new();

    for (idx, raw_line) in entries_jsonl.lines().enumerate() {
        let line_no = idx + 1;
        let line = raw_line.trim();
        if line.is_empty() {
            continue;
        }
        let entry: AgentAuditEntry =
            serde_json::from_str(line).map_err(|e| AuditVerifyError::JsonParse {
                line: line_no,
                message: e.to_string(),
            })?;

        if entry.seq != expected_seq {
            return Err(AuditVerifyError::InvalidSequence {
                line: line_no,
                expected: expected_seq,
                actual: entry.seq,
            });
        }
        if !ct_eq_str(&entry.prev_hash_blake3, &expected_prev) {
            return Err(AuditVerifyError::BrokenChainLink {
                line: line_no,
                expected_prev,
                actual_prev: entry.prev_hash_blake3,
            });
        }

        let canonical = CanonicalAuditRecord {
            seq: entry.seq,
            ts_utc_ms: entry.ts_utc_ms,
            agent_id: &entry.agent_id,
            actor_id: entry.actor_id,
            source_host_id: &entry.source_host_id,
            target_host_id: &entry.target_host_id,
            action_kind: &entry.action_kind,
            target_bounds_or_digest: &entry.target_bounds_or_digest,
            outcome: &entry.outcome,
            prev_hash_blake3: &entry.prev_hash_blake3,
        };
        let expected_mac = compute_entry_mac(mac_key, &canonical);
        if !ct_eq_str(&entry.entry_hash_blake3, &expected_mac) {
            return Err(AuditVerifyError::MacMismatch {
                line: line_no,
                seq: entry.seq,
            });
        }

        expected_prev = entry.entry_hash_blake3.clone();
        last_seq = entry.seq;
        expected_seq = expected_seq.saturating_add(1);
        valid_count += 1;
        if collect_entries {
            entries.push(entry);
        }
    }

    Ok(VerifiedChainTail {
        count: valid_count,
        last_seq,
        last_hash: expected_prev,
        entries,
    })
}

/// Strictly verifies a JSONL Keyed-BLAKE3 audit chain from genesis:
/// - Sequence numbers are strictly contiguous `1..=N`
/// - First entry links to `AUDIT_GENESIS_PREV_HASH` (64 `'0'` hex chars)
/// - Every subsequent entry's `prev_hash_blake3` equals the preceding `entry_hash_blake3`
/// - Every `entry_hash_blake3` matches recomputed Keyed-BLAKE3 MAC with `mac_key`
///
/// Detects any tampered field, deleted line, reordered line, truncation from the front, or wrong key.
pub fn verify_audit_chain(
    mac_key: &[u8; 32],
    entries_jsonl: &str,
) -> Result<usize, AuditVerifyError> {
    verify_audit_chain_from(mac_key, entries_jsonl, 1, AUDIT_GENESIS_PREV_HASH, false)
        .map(|tail| tail.count)
}

fn current_utc_ms() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0)
}

fn open_secure_write_file(path: &Path) -> Result<fs::File, std::io::Error> {
    let mut opts = OpenOptions::new();
    opts.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(0o600);
    }
    opts.open(path)
}

fn open_secure_append_file(path: &Path) -> Result<fs::File, std::io::Error> {
    let mut opts = OpenOptions::new();
    opts.create(true).append(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(0o600);
    }
    opts.open(path)
}

/// Phase 5 Zero-Overhead AI Agent Safety Gate & Keyed-BLAKE3 Audit Engine.
#[derive(Debug)]
pub struct AgentGate {
    local_host_id: HostId,
    auth_level: AgentAuthLevel,
    active_lease: Option<AgentControlLease>,
    active_agent_id: String,
    active_agent_name: String,
    intent_action_count: u32,
    last_action_mono_us: i64,
    next_lease_id: u64,
    sensitive_boundary: SensitiveBoundaryKind,
    mac_key: [u8; 32],
    mac_key_overridden: bool,
    audit_key_path: Option<PathBuf>,
    audit_log_path: Option<PathBuf>,
    audit_initialized: bool,
    audit_seq: u64,
    last_audit_hash: String,
    evicted_count: u64,
    window_start_prev_hash: String,
    audit_entries: VecDeque<AgentAuditEntry>,
}

impl AgentGate {
    /// Creates a new `AgentGate` with a cryptographically random 32-byte CSPRNG audit MAC key.
    ///
    /// Note: When `data_dir` is non-empty, `<data_dir>/audit/.audit_key` and
    /// `<data_dir>/audit/agent_audit.jsonl` are initialized lazily — no directories or files
    /// are touched until transitioning out of `Off` or loading an existing audit chain,
    /// guaranteeing zero I/O in `AgentAuthLevel::Off` mode.
    pub fn new(
        local_host_id: HostId,
        initial_auth_level: AgentAuthLevel,
        data_dir: &str,
    ) -> Self {
        let mac_key = generate_csprng_key().expect("OS CSPRNG unavailable for audit MAC key");
        let (audit_key_path, audit_log_path) = if data_dir.trim().is_empty() {
            (None, None)
        } else {
            let audit_dir = Path::new(data_dir).join("audit");
            (
                Some(audit_dir.join(".audit_key")),
                Some(audit_dir.join("agent_audit.jsonl")),
            )
        };
        Self {
            local_host_id,
            auth_level: initial_auth_level,
            active_lease: None,
            active_agent_id: String::new(),
            active_agent_name: String::new(),
            intent_action_count: 0,
            last_action_mono_us: 0,
            next_lease_id: 1,
            sensitive_boundary: SensitiveBoundaryKind::Cleared,
            mac_key,
            mac_key_overridden: false,
            audit_key_path,
            audit_log_path,
            audit_initialized: false,
            audit_seq: 0,
            last_audit_hash: AUDIT_GENESIS_PREV_HASH.to_owned(),
            evicted_count: 0,
            window_start_prev_hash: AUDIT_GENESIS_PREV_HASH.to_owned(),
            audit_entries: VecDeque::new(),
        }
    }

    /// Single-branch fast-path check: `true` when `Off` with no active lease (zero alloc, zero I/O).
    #[inline]
    pub const fn is_fast_path_off(&self) -> bool {
        matches!(self.auth_level, AgentAuthLevel::Off) && self.active_lease.is_none()
    }

    /// Current device authorization level.
    #[inline]
    pub const fn auth_level(&self) -> AgentAuthLevel {
        self.auth_level
    }

    /// Current sensitive boundary signal.
    #[inline]
    pub const fn sensitive_boundary(&self) -> SensitiveBoundaryKind {
        self.sensitive_boundary
    }

    /// Current active AI Agent control lease, if any.
    #[inline]
    pub fn active_lease(&self) -> Option<&AgentControlLease> {
        self.active_lease.as_ref()
    }

    /// Returns the 32-byte Keyed-BLAKE3 audit MAC key.
    #[inline]
    pub const fn audit_mac_key(&self) -> &[u8; 32] {
        &self.mac_key
    }

    /// Overrides the 32-byte Keyed-BLAKE3 audit MAC key (e.g. loaded from Keychain/DPAPI).
    /// Only permitted before any audit entries have been chained.
    pub fn set_audit_mac_key(&mut self, key: [u8; 32]) -> Result<(), RuntimeError> {
        if self.audit_seq != 0 {
            return Err(RuntimeError::InvalidArg(
                "cannot rotate audit MAC key after chain has started".into(),
            ));
        }
        self.mac_key = key;
        self.mac_key_overridden = true;
        Ok(())
    }

    /// Returns the configured `<data_dir>/audit/agent_audit.jsonl` path, if any.
    #[inline]
    pub fn audit_log_path(&self) -> Option<&Path> {
        self.audit_log_path.as_deref()
    }

    /// Returns the configured `<data_dir>/audit/.audit_key` path, if any.
    #[inline]
    pub fn audit_key_path(&self) -> Option<&Path> {
        self.audit_key_path.as_deref()
    }

    /// Returns the in-memory retained audit entries (`VecDeque`).
    #[inline]
    pub fn audit_entries(&self) -> &VecDeque<AgentAuditEntry> {
        &self.audit_entries
    }

    /// Number of oldest entries evicted from the in-memory `VecDeque` window.
    #[inline]
    pub const fn evicted_count(&self) -> u64 {
        self.evicted_count
    }

    /// Current tail sequence number of the Keyed-BLAKE3 audit chain (`0` when empty).
    #[inline]
    pub const fn audit_seq(&self) -> u64 {
        self.audit_seq
    }

    /// Read-only lazy loader: if an existing `.audit_key` or `agent_audit.jsonl` is already on
    /// disk, loads and verifies it (failing closed on corruption) WITHOUT creating any files or
    /// directories. Safe to call in `Off` mode.
    pub fn ensure_existing_loaded_if_present(&mut self) -> Result<(), RuntimeError> {
        if self.audit_initialized {
            return Ok(());
        }
        let (Some(ref key_path), Some(ref log_path)) = (&self.audit_key_path, &self.audit_log_path)
        else {
            return Ok(());
        };
        let key_exists = key_path.exists();
        let log_exists = log_path.exists();
        if !key_exists && !log_exists {
            return Ok(());
        }
        self.load_key_and_verify_log_from_disk(false)
    }

    /// Lazily initializes on-disk audit storage (`.audit_key` + verifying/resuming any existing
    /// `agent_audit.jsonl`), creating `.audit_key` with `0600` mode on Unix if not yet present.
    /// Fails closed (`Err(RuntimeError::Proto)` or `Err(RuntimeError::Io)`) if corrupted or unwritable.
    fn ensure_audit_initialized(&mut self) -> Result<(), RuntimeError> {
        if self.audit_initialized {
            return Ok(());
        }
        if self.audit_log_path.is_none() || self.audit_key_path.is_none() {
            self.audit_initialized = true;
            return Ok(());
        }
        self.load_key_and_verify_log_from_disk(true)
    }

    fn load_key_and_verify_log_from_disk(
        &mut self,
        create_key_if_missing: bool,
    ) -> Result<(), RuntimeError> {
        let (Some(key_path), Some(log_path)) = (
            self.audit_key_path.clone(),
            self.audit_log_path.clone(),
        ) else {
            return Ok(());
        };

        let key_exists = key_path.exists();
        let log_exists = log_path.exists();

        if key_exists {
            if !self.mac_key_overridden {
                let raw = fs::read(&key_path).map_err(|e| {
                    RuntimeError::Io(format!("failed to read audit MAC key: {e}"))
                })?;
                if raw.len() != 32 {
                    return Err(RuntimeError::Proto(format!(
                        "corrupted .audit_key: expected 32 bytes, got {}",
                        raw.len()
                    )));
                }
                let mut loaded = [0u8; 32];
                loaded.copy_from_slice(&raw);
                self.mac_key = loaded;
            }
        } else {
            if log_exists && !self.mac_key_overridden {
                return Err(RuntimeError::Proto(
                    "existing agent_audit.jsonl found without .audit_key".into(),
                ));
            }
            if create_key_if_missing && !self.mac_key_overridden {
                if let Some(parent) = key_path.parent() {
                    fs::create_dir_all(parent).map_err(|e| {
                        RuntimeError::Io(format!("failed to create audit directory: {e}"))
                    })?;
                }
                let mut f = open_secure_write_file(&key_path).map_err(|e| {
                    RuntimeError::Io(format!("failed to create .audit_key: {e}"))
                })?;
                f.write_all(&self.mac_key).map_err(|e| {
                    RuntimeError::Io(format!("failed to write .audit_key: {e}"))
                })?;
                f.flush().map_err(|e| {
                    RuntimeError::Io(format!("failed to flush .audit_key: {e}"))
                })?;
            }
        }

        if log_exists {
            let content = fs::read_to_string(&log_path).map_err(|e| {
                RuntimeError::Io(format!("failed to read existing agent_audit.jsonl: {e}"))
            })?;
            let verified =
                verify_audit_chain_from(&self.mac_key, &content, 1, AUDIT_GENESIS_PREV_HASH, true)
                    .map_err(|e| {
                        RuntimeError::Proto(format!("corrupted on-disk agent_audit.jsonl: {e}"))
                    })?;

            self.audit_seq = verified.last_seq;
            self.last_audit_hash = verified.last_hash;
            self.audit_entries.clear();
            self.evicted_count = 0;
            self.window_start_prev_hash = AUDIT_GENESIS_PREV_HASH.to_owned();
            for entry in verified.entries {
                self.push_in_memory_entry(entry);
            }
        }

        if create_key_if_missing || key_exists || log_exists {
            self.audit_initialized = true;
        }
        Ok(())
    }

    fn push_in_memory_entry(&mut self, entry: AgentAuditEntry) {
        if self.audit_entries.len() >= MAX_IN_MEMORY_AUDIT_ENTRIES {
            if let Some(evicted) = self.audit_entries.pop_front() {
                self.evicted_count = self.evicted_count.saturating_add(1);
                self.window_start_prev_hash = evicted.entry_hash_blake3;
            }
        }
        self.audit_entries.push_back(entry);
    }

    /// Exports all audit entries as newline-delimited JSON (`agent_audit.jsonl`).
    ///
    /// When `audit_log_path` exists on disk, reads and returns the complete on-disk JSONL file
    /// (preserving all entries even past the 8,192 in-memory window). Otherwise serializes the
    /// in-memory `VecDeque`.
    pub fn export_audit_jsonl(&self) -> Result<String, RuntimeError> {
        if let Some(ref path) = self.audit_log_path {
            if path.exists() {
                return fs::read_to_string(path).map_err(|e| {
                    RuntimeError::Io(format!("failed to read agent_audit.jsonl: {e}"))
                });
            }
        }
        let mut out = String::new();
        for entry in &self.audit_entries {
            let line =
                serde_json::to_string(entry).map_err(|e| RuntimeError::Proto(e.to_string()))?;
            out.push_str(&line);
            out.push('\n');
        }
        Ok(out)
    }

    /// Verifies a JSONL audit log using this gate's Keyed-BLAKE3 MAC key AND checks that the
    /// verified chain tail `(last_seq, last_hash)` matches `(self.audit_seq, self.last_audit_hash)`
    /// whenever `self.audit_seq > 0` (immediately detecting tail truncation and full deletion).
    pub fn verify_audit_jsonl(&self, entries_jsonl: &str) -> Result<usize, AuditVerifyError> {
        let (start_seq, start_prev) = if self.audit_log_path.is_none() && self.evicted_count > 0 {
            let first_seq = entries_jsonl
                .lines()
                .map(str::trim)
                .find(|l| !l.is_empty())
                .and_then(|l| serde_json::from_str::<AgentAuditEntry>(l).ok())
                .map(|e| e.seq);
            if first_seq == Some(self.evicted_count.saturating_add(1)) {
                (
                    self.evicted_count.saturating_add(1),
                    self.window_start_prev_hash.as_str(),
                )
            } else {
                (1, AUDIT_GENESIS_PREV_HASH)
            }
        } else {
            (1, AUDIT_GENESIS_PREV_HASH)
        };

        let tail =
            verify_audit_chain_from(&self.mac_key, entries_jsonl, start_seq, start_prev, false)?;

        if self.audit_seq > 0
            && (tail.count == 0
                || tail.last_seq != self.audit_seq
                || !ct_eq_str(&tail.last_hash, &self.last_audit_hash))
        {
            return Err(AuditVerifyError::TailMismatch {
                expected_seq: self.audit_seq,
                actual_seq: tail.last_seq,
                expected_hash: self.last_audit_hash.clone(),
                actual_hash: tail.last_hash,
            });
        }

        Ok(tail.count)
    }

    /// Updates `AgentAuthLevel`, enforcing zero-trust escalation guard:
    /// - `RemotePeer` and `AiAgent` are ALWAYS rejected with `PermissionDenied`.
    /// - Raising `AgentAuthLevel` above `Off` strictly requires `LocalUi` + `user_confirmed`.
    /// - Lowering to `Off` is permitted from `LocalUi` or `System` and immediately revokes any lease.
    pub fn set_auth_level(
        &mut self,
        origin: MdIntentOrigin,
        user_confirmed: bool,
        new_level: AgentAuthLevel,
        now_mono_us: i64,
    ) -> Result<PreemptionAction, RuntimeError> {
        match origin {
            MdIntentOrigin::RemotePeer | MdIntentOrigin::AiAgent => {
                return Err(RuntimeError::PermissionDenied(
                    "remote peer or AI Agent cannot change AgentAuthLevel",
                ));
            }
            MdIntentOrigin::System => {
                if new_level != AgentAuthLevel::Off {
                    return Err(RuntimeError::PermissionDenied(
                        "raising AgentAuthLevel above Off requires LocalUi with user confirmation",
                    ));
                }
            }
            MdIntentOrigin::LocalUi => {
                if new_level != AgentAuthLevel::Off && !user_confirmed {
                    return Err(RuntimeError::PermissionDenied(
                        "raising AgentAuthLevel above Off requires MD_INTENT_FLAG_USER_CONFIRMED",
                    ));
                }
            }
        }

        let prev_level = self.auth_level;
        let mut action = PreemptionAction::None;

        match new_level {
            AgentAuthLevel::Off => {
                self.auth_level = AgentAuthLevel::Off;
                if let Some(lease) = self.active_lease.take() {
                    action = PreemptionAction::SweepAgentOnly {
                        lease_id: lease.lease_id,
                        source_host_id: lease.source_host_id.clone(),
                        actor: lease.actor,
                    };
                    let agent_id = self.active_agent_id.clone();
                    // Best-effort audit when turning Off so revocation can never be blocked by disk full.
                    let _ = self.record_audit(
                        &agent_id,
                        lease.actor.short_id,
                        lease.source_host_id.as_str(),
                        lease.target_host_id.as_str(),
                        "auth_level.set_off",
                        &format!("prev={prev_level:?}"),
                        "revoked_by_off",
                    );
                }
                self.active_agent_id.clear();
                self.active_agent_name.clear();
                self.intent_action_count = 0;
            }
            AgentAuthLevel::ObserveOnly => {
                // Fail-closed: load/verify existing audit chain & persist key BEFORE enabling auth!
                self.ensure_audit_initialized()?;
                if prev_level != new_level {
                    let local_id = self.local_host_id.as_str().to_owned();
                    self.record_audit(
                        "local-ui",
                        0,
                        &local_id,
                        &local_id,
                        "auth_level.set_observe_only",
                        &format!("prev={prev_level:?};mono={now_mono_us}"),
                        "allowed",
                    )?;
                }
                self.auth_level = AgentAuthLevel::ObserveOnly;
                if let Some(ref mut lease) = self.active_lease {
                    if lease.state == AgentSessionState::Active {
                        lease.state = AgentSessionState::ObserveOnly;
                        action = PreemptionAction::SweepAgentOnly {
                            lease_id: lease.lease_id,
                            source_host_id: lease.source_host_id.clone(),
                            actor: lease.actor,
                        };
                    }
                }
            }
            AgentAuthLevel::Interactive => {
                // Fail-closed: load/verify existing audit chain & persist key BEFORE enabling auth!
                self.ensure_audit_initialized()?;
                if prev_level != new_level {
                    let local_id = self.local_host_id.as_str().to_owned();
                    self.record_audit(
                        "local-ui",
                        0,
                        &local_id,
                        &local_id,
                        "auth_level.set_interactive",
                        &format!("prev={prev_level:?};mono={now_mono_us}"),
                        "allowed",
                    )?;
                }
                self.auth_level = AgentAuthLevel::Interactive;
            }
        }

        Ok(action)
    }

    /// Grants a new AI Agent lease (requires `LocalUi` + `user_confirmed` and compatible `auth_level`).
    ///
    /// When `req.actor_short_id` is omitted or `0`, allocates a non-predictable 64-bit random token
    /// via OS CSPRNG (`getrandom`).
    pub fn grant_lease(
        &mut self,
        origin: MdIntentOrigin,
        user_confirmed: bool,
        req: GrantAgentLeaseRequest,
        now_mono_us: i64,
    ) -> Result<(AgentControlLease, PreemptionAction), RuntimeError> {
        if origin != MdIntentOrigin::LocalUi || !user_confirmed {
            return Err(RuntimeError::PermissionDenied(
                "granting AI Agent lease requires LocalUi with MD_INTENT_FLAG_USER_CONFIRMED",
            ));
        }
        if self.auth_level == AgentAuthLevel::Off {
            return Err(RuntimeError::PermissionDenied(
                "cannot grant AI Agent lease while AgentAuthLevel::Off",
            ));
        }
        if req.interactive && self.auth_level != AgentAuthLevel::Interactive {
            return Err(RuntimeError::PermissionDenied(
                "interactive AI Agent lease requires AgentAuthLevel::Interactive",
            ));
        }
        if req.interactive && self.sensitive_boundary.is_sensitive() {
            let local_id = self.local_host_id.as_str().to_owned();
            let _ = self.record_audit(
                "local-ui",
                0,
                &local_id,
                &local_id,
                "lease.grant_denied",
                &format!("boundary={}", self.sensitive_boundary.as_str()),
                "denied_sensitive_boundary",
            );
            return Err(RuntimeError::PermissionDenied(
                "cannot activate interactive AI Agent lease during active sensitive boundary",
            ));
        }

        self.ensure_audit_initialized()?;

        let source_host_id = match req.source_host_id.as_deref() {
            Some(s) if !s.is_empty() => HostId::parse(s)
                .map_err(|_| RuntimeError::InvalidArg("invalid source_host_id uuid".into()))?,
            _ => self.local_host_id.clone(),
        };
        let target_host_id = match req.target_host_id.as_deref() {
            Some(s) if !s.is_empty() => HostId::parse(s)
                .map_err(|_| RuntimeError::InvalidArg("invalid target_host_id uuid".into()))?,
            _ => self.local_host_id.clone(),
        };

        let (lease_id, next_lease_id) = match req.lease_id.filter(|&id| id != 0) {
            Some(id) => (id, self.next_lease_id.max(id.saturating_add(1))),
            None => (self.next_lease_id, self.next_lease_id.saturating_add(1)),
        };

        let actor_short_id = match req.actor_short_id.filter(|&id| id != 0) {
            Some(id) => id,
            None => generate_random_nonzero_u64()?,
        };

        let agent_name = if req.agent_name.trim().is_empty() {
            "AI Agent".to_owned()
        } else {
            req.agent_name
        };
        let agent_id = if req.agent_id.trim().is_empty() {
            agent_name.clone()
        } else {
            req.agent_id
        };

        let state = if req.interactive {
            AgentSessionState::Active
        } else {
            AgentSessionState::ObserveOnly
        };

        // Fail-closed: persist audit entry BEFORE installing the lease!
        self.record_audit(
            &agent_id,
            actor_short_id,
            source_host_id.as_str(),
            target_host_id.as_str(),
            "lease.granted",
            &format!(
                "lease_id={lease_id};state={state:?};display={}",
                req.target_display_key
            ),
            "allowed",
        )?;

        self.next_lease_id = next_lease_id;
        let prev_sweep = self
            .active_lease
            .take()
            .map(|prev| PreemptionAction::SweepAgentOnly {
                lease_id: prev.lease_id,
                source_host_id: prev.source_host_id,
                actor: prev.actor,
            })
            .unwrap_or(PreemptionAction::None);

        let lease = AgentControlLease {
            lease_id,
            actor: ActorId::ai_agent(actor_short_id, &agent_name),
            source_host_id,
            target_host_id,
            target_display_key: req.target_display_key,
            state,
            expires_mono_us: now_mono_us.saturating_add(AGENT_LEASE_TTL_US),
            action_count: 0,
        };

        self.active_agent_id = agent_id;
        self.active_agent_name = agent_name;
        self.active_lease = Some(lease.clone());

        Ok((lease, prev_sweep))
    }

    /// Explicitly pauses an active AI Agent lease (transitioning to `PausedByHuman`).
    pub fn pause_session(&mut self, now_mono_us: i64) -> PreemptionAction {
        let Some(ref mut lease) = self.active_lease else {
            return PreemptionAction::None;
        };
        let was_active = matches!(
            lease.state,
            AgentSessionState::Active | AgentSessionState::AwaitingConfirm
        );
        lease.state = AgentSessionState::PausedByHuman;
        let lease_id = lease.lease_id;
        let source_host_id = lease.source_host_id.clone();
        let target_host_id = lease.target_host_id.clone();
        let actor = lease.actor;
        let agent_id = self.active_agent_id.clone();

        let _ = self.record_audit(
            &agent_id,
            actor.short_id,
            source_host_id.as_str(),
            target_host_id.as_str(),
            "lease.paused",
            &format!("lease_id={lease_id};mono={now_mono_us}"),
            "paused_by_human",
        );

        if was_active {
            PreemptionAction::SweepAgentOnly {
                lease_id,
                source_host_id,
                actor,
            }
        } else {
            PreemptionAction::None
        }
    }

    /// Resumes an AI Agent lease from `PausedByHuman` / `AwaitingConfirm` / `ObserveOnly`,
    /// strictly requiring `LocalUi` + `MD_INTENT_FLAG_USER_CONFIRMED`,
    /// `AgentAuthLevel::Interactive`, AND `!self.sensitive_boundary.is_sensitive()`
    /// (the OS must explicitly emit `SensitiveBoundaryKind::Cleared` first).
    pub fn resume_session(
        &mut self,
        origin: MdIntentOrigin,
        user_confirmed: bool,
        now_mono_us: i64,
    ) -> Result<AgentControlLease, RuntimeError> {
        if origin != MdIntentOrigin::LocalUi || !user_confirmed {
            return Err(RuntimeError::PermissionDenied(
                "resuming AI Agent session requires LocalUi with MD_INTENT_FLAG_USER_CONFIRMED",
            ));
        }
        if self.auth_level != AgentAuthLevel::Interactive {
            return Err(RuntimeError::PermissionDenied(
                "cannot resume AI Agent session unless AgentAuthLevel::Interactive",
            ));
        }
        if self.sensitive_boundary.is_sensitive() {
            let agent_id = self.effective_agent_id();
            let actor_id = self.effective_actor_id();
            let src = self.effective_source_host().to_owned();
            let dst = self.effective_target_host().to_owned();
            let boundary_name = self.sensitive_boundary.as_str();
            let _ = self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                "lease.resume_denied",
                &format!("boundary={boundary_name};mono={now_mono_us}"),
                "denied_sensitive_boundary",
            );
            return Err(RuntimeError::PermissionDenied(
                "cannot resume AI Agent session while sensitive security boundary is active",
            ));
        }

        if let Some(existing) = self.active_lease.as_ref() {
            let lease_id = existing.lease_id;
            let actor_short = existing.actor.short_id;
            let src = existing.source_host_id.as_str().to_owned();
            let dst = existing.target_host_id.as_str().to_owned();
            let agent_id = self.active_agent_id.clone();

            // Fail-closed: record audit BEFORE reactivating lease!
            self.record_audit(
                &agent_id,
                actor_short,
                &src,
                &dst,
                "lease.resumed",
                &format!("lease_id={lease_id}"),
                "allowed",
            )?;

            let lease = self
                .active_lease
                .as_mut()
                .expect("active_lease checked above");
            lease.state = AgentSessionState::Active;
            lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
            return Ok(lease.clone());
        }

        // If no lease exists yet under Interactive + LocalUi + user_confirmed + Cleared boundary,
        // grant a default active lease.
        let (lease, _) = self.grant_lease(
            origin,
            user_confirmed,
            GrantAgentLeaseRequest {
                lease_id: None,
                actor_short_id: None,
                agent_id: "local-agent".to_owned(),
                agent_name: "AI Agent".to_owned(),
                source_host_id: None,
                target_host_id: None,
                target_display_key: String::new(),
                interactive: true,
            },
            now_mono_us,
        )?;
        Ok(lease)
    }

    /// Revokes and clears any active AI Agent lease, emitting `SweepAgentOnly`.
    pub fn revoke_session(&mut self, reason: &str, now_mono_us: i64) -> PreemptionAction {
        let Some(lease) = self.active_lease.take() else {
            self.active_agent_id.clear();
            self.active_agent_name.clear();
            self.intent_action_count = 0;
            return PreemptionAction::None;
        };
        let agent_id = self.active_agent_id.clone();
        self.active_agent_id.clear();
        self.active_agent_name.clear();
        self.intent_action_count = 0;
        let _ = self.record_audit(
            &agent_id,
            lease.actor.short_id,
            lease.source_host_id.as_str(),
            lease.target_host_id.as_str(),
            "lease.revoked",
            &format!("lease_id={};reason={reason};mono={now_mono_us}", lease.lease_id),
            "revoked",
        );
        PreemptionAction::SweepAgentOnly {
            lease_id: lease.lease_id,
            source_host_id: lease.source_host_id,
            actor: lease.actor,
        }
    }

    /// Handles a physical human HID event with `< 1 ms` hard preemption.
    ///
    /// Zero-overhead in `Off` mode (single branch check, zero heap allocations, zero I/O).
    pub fn on_human_physical_event(
        &mut self,
        now_mono_us: i64,
        trigger_detail: &str,
    ) -> PreemptionAction {
        if self.is_fast_path_off() {
            return PreemptionAction::None;
        }
        let Some(ref mut lease) = self.active_lease else {
            return PreemptionAction::None;
        };
        if !matches!(
            lease.state,
            AgentSessionState::Active | AgentSessionState::AwaitingConfirm
        ) {
            return PreemptionAction::None;
        }
        lease.state = AgentSessionState::PausedByHuman;
        let lease_id = lease.lease_id;
        let source_host_id = lease.source_host_id.clone();
        let target_host_id = lease.target_host_id.clone();
        let actor = lease.actor;
        let agent_id = self.active_agent_id.clone();

        let _ = self.record_audit(
            &agent_id,
            actor.short_id,
            source_host_id.as_str(),
            target_host_id.as_str(),
            "preemption.human_physical",
            &format!("lease_id={lease_id};trigger={trigger_detail};mono={now_mono_us}"),
            "paused_by_human",
        );

        PreemptionAction::SweepAgentOnly {
            lease_id,
            source_host_id,
            actor,
        }
    }

    /// Handles OS sensitive boundary transitions (`Winlogon`, `ScreenSaver`, `SessionLocked`,
    /// `PasswordField`, `SecureEventInput`, `AxSecureTextField`, or `Cleared`).
    ///
    /// Any non-`Cleared` signal transitions `Active`, `ObserveOnly`, AND `PausedByHuman` leases
    /// into `AwaitingConfirm`, appends an audit entry, and emits `SweepAgentOnly`.
    pub fn on_sensitive_boundary(
        &mut self,
        kind: SensitiveBoundaryKind,
        detail: &str,
        now_mono_us: i64,
    ) -> PreemptionAction {
        self.sensitive_boundary = kind;
        if !kind.is_sensitive() {
            return PreemptionAction::None;
        }
        if self.is_fast_path_off() {
            return PreemptionAction::None;
        }
        let Some(ref mut lease) = self.active_lease else {
            return PreemptionAction::None;
        };
        if !matches!(
            lease.state,
            AgentSessionState::Active
                | AgentSessionState::ObserveOnly
                | AgentSessionState::PausedByHuman
        ) {
            return PreemptionAction::None;
        }
        lease.state = AgentSessionState::AwaitingConfirm;
        let lease_id = lease.lease_id;
        let source_host_id = lease.source_host_id.clone();
        let target_host_id = lease.target_host_id.clone();
        let actor = lease.actor;
        let agent_id = self.active_agent_id.clone();

        let _ = self.record_audit(
            &agent_id,
            actor.short_id,
            source_host_id.as_str(),
            target_host_id.as_str(),
            &format!("sensitive_boundary.{}", kind.as_str()),
            &format!("lease_id={lease_id};detail={detail};mono={now_mono_us}"),
            "suspended_awaiting_confirm",
        );

        PreemptionAction::SweepAgentOnly {
            lease_id,
            source_host_id,
            actor,
        }
    }

    /// Periodic tick expiring stale leases (`now_mono_us >= lease.expires_mono_us`).
    ///
    /// Zero-overhead in `Off` mode (single branch check, zero alloc, zero I/O).
    pub fn tick(&mut self, now_mono_us: i64) -> PreemptionAction {
        if self.is_fast_path_off() {
            return PreemptionAction::None;
        }
        let expired = self
            .active_lease
            .as_ref()
            .is_some_and(|l| now_mono_us >= l.expires_mono_us);
        if !expired {
            return PreemptionAction::None;
        }
        let Some(lease) = self.active_lease.take() else {
            return PreemptionAction::None;
        };
        let agent_id = self.active_agent_id.clone();
        self.active_agent_id.clear();
        self.active_agent_name.clear();
        let _ = self.record_audit(
            &agent_id,
            lease.actor.short_id,
            lease.source_host_id.as_str(),
            lease.target_host_id.as_str(),
            "lease.expired",
            &format!("lease_id={};mono={now_mono_us}", lease.lease_id),
            "expired",
        );
        PreemptionAction::SweepAgentOnly {
            lease_id: lease.lease_id,
            source_host_id: lease.source_host_id,
            actor: lease.actor,
        }
    }

    /// Records a denied control-plane intent from `AiAgent` (e.g. blocked by the per-intent
    /// origin matrix) without failing on `Off` mode.
    pub fn record_denied_agent_intent(&mut self, action_kind: &str, detail: &str, outcome: &str) {
        if self.is_fast_path_off() {
            return;
        }
        let agent_id = self.effective_agent_id();
        let actor_id = self.effective_actor_id();
        let src = self.effective_source_host().to_owned();
        let dst = self.local_host_id.as_str().to_owned();
        let _ = self.record_audit(&agent_id, actor_id, &src, &dst, action_kind, detail, outcome);
    }

    /// Authorizes a control-plane intent coming from `MdIntentOrigin::AiAgent`.
    ///
    /// Strictly requires:
    /// - `self.auth_level != AgentAuthLevel::Off` (and `Interactive` for mutating intents)
    /// - `!self.sensitive_boundary.is_sensitive()`
    /// - `Some(lease)` with `now_mono_us < lease.expires_mono_us`, and:
    ///   - when `is_read_only == true`: `lease.state` is `Active` or `ObserveOnly`
    ///   - when `is_read_only == false`: `lease.state` is `Active`
    ///
    /// Appends a Keyed-BLAKE3 audit record on EVERY permitted and denied intent (except fast-path `Off`),
    /// failing closed if audit persistence fails.
    pub fn authorize_agent_intent(
        &mut self,
        is_read_only: bool,
        action_kind: &str,
        now_mono_us: i64,
    ) -> Result<(), RuntimeError> {
        if self.is_fast_path_off() || self.auth_level == AgentAuthLevel::Off {
            return Err(RuntimeError::PermissionDenied(
                "AI Agent intents rejected while AgentAuthLevel::Off",
            ));
        }

        let _ = self.tick(now_mono_us);

        if self.sensitive_boundary.is_sensitive() {
            let agent_id = self.effective_agent_id();
            let actor_id = self.effective_actor_id();
            let src = self.effective_source_host().to_owned();
            let dst = self.local_host_id.as_str().to_owned();
            let _ = self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                action_kind,
                "control_intent",
                "denied_sensitive_boundary",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent intent blocked while sensitive security boundary is active",
            ));
        }

        if self.auth_level == AgentAuthLevel::ObserveOnly && !is_read_only {
            let agent_id = self.effective_agent_id();
            let actor_id = self.effective_actor_id();
            let src = self.effective_source_host().to_owned();
            let dst = self.local_host_id.as_str().to_owned();
            let _ = self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                action_kind,
                "control_intent",
                "denied_observe_only",
            );
            return Err(RuntimeError::PermissionDenied(
                "mutating AI Agent intent rejected in ObserveOnly mode",
            ));
        }

        let Some(lease_snapshot) = self.active_lease.as_ref().map(|l| {
            (
                l.state,
                l.expires_mono_us,
                l.actor.short_id,
                l.source_host_id.as_str().to_owned(),
                l.target_host_id.as_str().to_owned(),
            )
        }) else {
            let local_id = self.local_host_id.as_str().to_owned();
            let _ = self.record_audit(
                "unknown-agent",
                0,
                &local_id,
                &local_id,
                action_kind,
                "control_intent",
                "denied_no_active_lease",
            );
            return Err(RuntimeError::PermissionDenied(
                "no active AI Agent control lease",
            ));
        };

        let (state, expires_mono_us, actor_id, src, dst) = lease_snapshot;
        let agent_id = self.effective_agent_id();

        if now_mono_us >= expires_mono_us {
            let _ = self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                action_kind,
                "control_intent",
                "denied_lease_expired",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent control lease expired",
            ));
        }

        let lease_permitted = if is_read_only {
            matches!(
                state,
                AgentSessionState::Active | AgentSessionState::ObserveOnly
            )
        } else {
            state == AgentSessionState::Active
        };
        if !lease_permitted {
            let _ = self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                action_kind,
                "control_intent",
                "denied_lease_not_active",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease is not in an active state permitted for this intent",
            ));
        }

        // Fail-closed: record audit BEFORE permitting intent execution!
        self.record_audit(
            &agent_id,
            actor_id,
            &src,
            &dst,
            action_kind,
            "control_intent",
            "allowed",
        )?;

        if let Some(ref mut lease) = self.active_lease {
            lease.action_count = lease.action_count.saturating_add(1);
            lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
        }
        self.last_action_mono_us = now_mono_us;
        Ok(())
    }

    /// Authorizes a single AI Agent input injection event with an explicit non-zero `lease_id`
    /// and authenticated `actual_source_host`.
    ///
    /// Rejects `lease_id == 0` and any `*actual_source_host != lease.source_host_id` with
    /// `RuntimeError::PermissionDenied` (recording `actual_source_host` in the audit trail).
    pub fn authorize_agent_input(
        &mut self,
        actual_source_host: &HostId,
        lease_id: u64,
        actor_short_id: u64,
        action_kind: &str,
        target_desc: &str,
        now_mono_us: i64,
    ) -> Result<(ActorId, HostId), RuntimeError> {
        if self.is_fast_path_off() {
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input rejected while AgentAuthLevel::Off",
            ));
        }
        if lease_id == 0 {
            let agent_id = self.effective_agent_id();
            let dst = self.local_host_id.as_str().to_owned();
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                actual_source_host.as_str(),
                &dst,
                action_kind,
                target_desc,
                "denied_zero_lease_id",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease_id must be non-zero",
            ));
        }
        self.authorize_agent_input_inner(
            actual_source_host,
            Some(lease_id),
            actor_short_id,
            action_kind,
            target_desc,
            now_mono_us,
        )
    }

    /// Authorizes an AI Agent input batch arriving over the `0x32` wire protocol (`FLAG_HAS_ACTOR_EXT`),
    /// where only `(actual_source_host, actor_short_id)` are carried on the wire.
    ///
    /// ONLY infers the active lease when `*actual_source_host == lease.source_host_id` AND
    /// `actor_short_id != 0 && actor_short_id == lease.actor.short_id`.
    pub fn authorize_remote_wire_agent_input(
        &mut self,
        actual_source_host: &HostId,
        actor_short_id: u64,
        action_kind: &str,
        target_desc: &str,
        now_mono_us: i64,
    ) -> Result<(ActorId, HostId), RuntimeError> {
        self.authorize_agent_input_inner(
            actual_source_host,
            None,
            actor_short_id,
            action_kind,
            target_desc,
            now_mono_us,
        )
    }

    fn authorize_agent_input_inner(
        &mut self,
        actual_source_host: &HostId,
        required_lease_id: Option<u64>,
        actor_short_id: u64,
        action_kind: &str,
        target_desc: &str,
        now_mono_us: i64,
    ) -> Result<(ActorId, HostId), RuntimeError> {
        // Zero-overhead fast rejection when factory Off with no lease.
        if self.is_fast_path_off() {
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input rejected while AgentAuthLevel::Off",
            ));
        }

        // Auto-expire stale leases before evaluating.
        let _ = self.tick(now_mono_us);

        if self.auth_level == AgentAuthLevel::Off {
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input rejected while AgentAuthLevel::Off",
            ));
        }

        let actual_src_str = actual_source_host.as_str().to_owned();
        let local_dst_str = self.local_host_id.as_str().to_owned();

        if self.auth_level == AgentAuthLevel::ObserveOnly {
            let agent_id = self.effective_agent_id();
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                &actual_src_str,
                &local_dst_str,
                action_kind,
                target_desc,
                "denied_observe_only",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input injection rejected in ObserveOnly mode",
            ));
        }

        if self.sensitive_boundary.is_sensitive() {
            let agent_id = self.effective_agent_id();
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                &actual_src_str,
                &local_dst_str,
                action_kind,
                target_desc,
                "denied_sensitive_boundary",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input blocked while sensitive security boundary is active",
            ));
        }

        let Some(lease_snapshot) = self.active_lease.as_ref().map(|l| {
            (
                l.lease_id,
                l.actor,
                l.source_host_id.clone(),
                l.target_host_id.as_str().to_owned(),
                l.state,
                l.expires_mono_us,
            )
        }) else {
            let _ = self.record_audit(
                "unknown-agent",
                actor_short_id,
                &actual_src_str,
                &local_dst_str,
                action_kind,
                target_desc,
                "denied_no_active_lease",
            );
            return Err(RuntimeError::PermissionDenied(
                "no active AI Agent control lease",
            ));
        };

        let (lease_id, lease_actor, lease_source_host, lease_target_host, lease_state, expires_mono_us) =
            lease_snapshot;
        let agent_id = self.effective_agent_id();

        // P0-3: Strictly authenticate actual transport source host against the active lease!
        if *actual_source_host != lease_source_host {
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                &actual_src_str,
                &lease_target_host,
                action_kind,
                target_desc,
                "denied_source_host_mismatch",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent source host does not match active lease",
            ));
        }

        if actor_short_id == 0
            || lease_actor.short_id != actor_short_id
            || required_lease_id.is_some_and(|req_id| req_id == 0 || lease_id != req_id)
        {
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                &actual_src_str,
                &lease_target_host,
                action_kind,
                target_desc,
                "denied_lease_mismatch",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease_id or actor_short_id mismatch",
            ));
        }

        if now_mono_us >= expires_mono_us {
            let _ = self.record_audit(
                &agent_id,
                actor_short_id,
                &actual_src_str,
                &lease_target_host,
                action_kind,
                target_desc,
                "denied_lease_expired",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease expired",
            ));
        }

        match lease_state {
            AgentSessionState::Active => {
                // Fail-closed: persist audit entry BEFORE permitting AI input execution!
                self.record_audit(
                    &agent_id,
                    lease_actor.short_id,
                    &actual_src_str,
                    &lease_target_host,
                    action_kind,
                    target_desc,
                    "allowed",
                )?;

                if let Some(ref mut lease) = self.active_lease {
                    lease.action_count = lease.action_count.saturating_add(1);
                    lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
                }
                self.last_action_mono_us = now_mono_us;
                Ok((lease_actor, lease_source_host))
            }
            AgentSessionState::PausedByHuman => {
                let _ = self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &actual_src_str,
                    &lease_target_host,
                    action_kind,
                    target_desc,
                    "denied_paused_by_human",
                );
                Err(RuntimeError::PermissionDenied(
                    "AI Agent lease paused by human preemption",
                ))
            }
            AgentSessionState::AwaitingConfirm => {
                let _ = self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &actual_src_str,
                    &lease_target_host,
                    action_kind,
                    target_desc,
                    "denied_awaiting_confirm",
                );
                Err(RuntimeError::PermissionDenied(
                    "AI Agent lease suspended awaiting local human confirmation",
                ))
            }
            AgentSessionState::ObserveOnly | AgentSessionState::Idle => {
                let _ = self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &actual_src_str,
                    &lease_target_host,
                    action_kind,
                    target_desc,
                    "denied_inactive_lease",
                );
                Err(RuntimeError::PermissionDenied(
                    "AI Agent lease is not in Active state",
                ))
            }
        }
    }

    /// Produces the immutable `AgentSessionSnapshot` for `CoreStateSnapshot` & 152B `MdActiveAgentSessionSummary`.
    pub fn snapshot_section(&self) -> AgentSessionSnapshot {
        match &self.active_lease {
            Some(lease) => AgentSessionSnapshot {
                state: lease.state as u8,
                auth_level: self.auth_level as u8,
                action_count: lease.action_count,
                last_action_mono_us: self.last_action_mono_us,
                agent_name: self.active_agent_name.clone(),
                target_host_id: lease.target_host_id.as_str().to_owned(),
                target_display_key: lease.target_display_key.clone(),
            },
            None => AgentSessionSnapshot {
                state: AgentSessionState::Idle as u8,
                auth_level: self.auth_level as u8,
                action_count: self.intent_action_count,
                last_action_mono_us: self.last_action_mono_us,
                agent_name: String::new(),
                target_host_id: String::new(),
                target_display_key: String::new(),
            },
        }
    }

    fn effective_agent_id(&self) -> String {
        if self.active_agent_id.is_empty() {
            "unknown-agent".to_owned()
        } else {
            self.active_agent_id.clone()
        }
    }

    fn effective_actor_id(&self) -> u64 {
        self.active_lease.as_ref().map_or(0, |l| l.actor.short_id)
    }

    fn effective_source_host(&self) -> &str {
        self.active_lease
            .as_ref()
            .map_or(self.local_host_id.as_str(), |l| l.source_host_id.as_str())
    }

    fn effective_target_host(&self) -> &str {
        self.active_lease
            .as_ref()
            .map_or(self.local_host_id.as_str(), |l| l.target_host_id.as_str())
    }

    #[allow(clippy::too_many_arguments)]
    fn record_audit(
        &mut self,
        agent_id: &str,
        actor_id: u64,
        source_host_id: &str,
        target_host_id: &str,
        action_kind: &str,
        target_bounds_or_digest: &str,
        outcome: &str,
    ) -> Result<(), RuntimeError> {
        self.ensure_audit_initialized()?;

        let seq = self.audit_seq.saturating_add(1);
        let ts_utc_ms = current_utc_ms();
        let prev_hash_blake3 = self.last_audit_hash.clone();
        let canonical = CanonicalAuditRecord {
            seq,
            ts_utc_ms,
            agent_id,
            actor_id,
            source_host_id,
            target_host_id,
            action_kind,
            target_bounds_or_digest,
            outcome,
            prev_hash_blake3: &prev_hash_blake3,
        };
        let entry_hash_blake3 = compute_entry_mac(&self.mac_key, &canonical);

        let entry = AgentAuditEntry {
            seq,
            ts_utc_ms,
            agent_id: agent_id.to_owned(),
            actor_id,
            source_host_id: source_host_id.to_owned(),
            target_host_id: target_host_id.to_owned(),
            action_kind: action_kind.to_owned(),
            target_bounds_or_digest: target_bounds_or_digest.to_owned(),
            outcome: outcome.to_owned(),
            prev_hash_blake3,
            entry_hash_blake3: entry_hash_blake3.clone(),
        };

        // Fail-closed disk persistence BEFORE mutating in-memory chain state!
        if let Some(ref path) = self.audit_log_path {
            let line =
                serde_json::to_string(&entry).map_err(|e| RuntimeError::Proto(e.to_string()))?;
            if let Some(parent) = path.parent() {
                fs::create_dir_all(parent).map_err(|e| {
                    RuntimeError::Io(format!("failed to create audit directory: {e}"))
                })?;
            }
            let mut file = open_secure_append_file(path).map_err(|e| {
                RuntimeError::Io(format!("failed to open agent_audit.jsonl: {e}"))
            })?;
            writeln!(file, "{line}").map_err(|e| {
                RuntimeError::Io(format!("failed to write agent_audit.jsonl: {e}"))
            })?;
            file.flush().map_err(|e| {
                RuntimeError::Io(format!("failed to flush agent_audit.jsonl: {e}"))
            })?;
        }

        self.audit_seq = seq;
        self.last_audit_hash = entry_hash_blake3;
        self.push_in_memory_entry(entry);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_host(seed: &str) -> HostId {
        HostId::parse(seed).unwrap()
    }

    #[test]
    fn off_mode_zero_overhead_and_blocks_escalation() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let tmp = std::env::temp_dir().join(format!(
            "midisplay_agent_gate_off_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);
        let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, tmp.to_str().unwrap());

        assert!(gate.is_fast_path_off());
        assert_eq!(
            gate.on_human_physical_event(1_000, "mouse_move"),
            PreemptionAction::None
        );
        assert_eq!(gate.tick(2_000), PreemptionAction::None);
        assert!(matches!(
            gate.authorize_agent_input(&host, 1, 7, "inject_input.click", "x=1", 3_000),
            Err(RuntimeError::PermissionDenied(_))
        ));
        // Zero audit I/O or directory creation in Off mode!
        assert!(!tmp.join("audit").exists());
        assert!(gate.audit_entries().is_empty());

        // MAC key is CSPRNG random: two gates for the same HostId get different keys.
        let gate2 = AgentGate::new(host, AgentAuthLevel::Off, "");
        assert_ne!(gate.audit_mac_key(), gate2.audit_mac_key());

        // RemotePeer and AiAgent cannot escalate.
        assert!(matches!(
            gate.set_auth_level(
                MdIntentOrigin::RemotePeer,
                true,
                AgentAuthLevel::Interactive,
                4_000
            ),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.set_auth_level(
                MdIntentOrigin::AiAgent,
                true,
                AgentAuthLevel::Interactive,
                4_000
            ),
            Err(RuntimeError::PermissionDenied(_))
        ));
        // LocalUi without USER_CONFIRMED cannot raise above Off.
        assert!(matches!(
            gate.set_auth_level(
                MdIntentOrigin::LocalUi,
                false,
                AgentAuthLevel::Interactive,
                4_000
            ),
            Err(RuntimeError::PermissionDenied(_))
        ));
    }

    #[test]
    fn full_lifecycle_preemption_sensitive_boundary_and_audit_tamper_detection() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let target = test_host("a91c07d4-22be-4f6a-8d35-70e1b4c9f263");
        let host_c = test_host("cccccccc-cccc-4ccc-8ccc-cccccccccccc");
        let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, "");

        // Local UI with user confirmation raises to ObserveOnly -> input denied.
        gate.set_auth_level(
            MdIntentOrigin::LocalUi,
            true,
            AgentAuthLevel::ObserveOnly,
            1_000,
        )
        .unwrap();
        let (obs_lease, _) = gate
            .grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: Some(10),
                    actor_short_id: Some(7),
                    agent_id: "claude-desktop-v1".into(),
                    agent_name: "Claude Desktop".into(),
                    source_host_id: Some(host.as_str().into()),
                    target_host_id: Some(target.as_str().into()),
                    target_display_key: "DEL-12345".into(),
                    interactive: false,
                },
                1_100,
            )
            .unwrap();
        assert_eq!(obs_lease.state, AgentSessionState::ObserveOnly);
        assert!(matches!(
            gate.authorize_agent_input(&host, 10, 7, "inject_input.click", "x=10", 1_200),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Upgrade to Interactive and grant active lease.
        gate.set_auth_level(
            MdIntentOrigin::LocalUi,
            true,
            AgentAuthLevel::Interactive,
            2_000,
        )
        .unwrap();
        let (lease, _) = gate
            .grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: Some(11),
                    actor_short_id: Some(7),
                    agent_id: "claude-desktop-v1".into(),
                    agent_name: "Claude Desktop".into(),
                    source_host_id: Some(host.as_str().into()),
                    target_host_id: Some(target.as_str().into()),
                    target_display_key: "DEL-12345".into(),
                    interactive: true,
                },
                2_100,
            )
            .unwrap();
        assert_eq!(lease.state, AgentSessionState::Active);

        // P0-3: lease_id == 0 rejected; Host C spoofing rejected with Host C recorded in audit!
        assert!(matches!(
            gate.authorize_agent_input(&host, 0, 7, "inject_input.click", "x=0", 2_200),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.authorize_agent_input(&host_c, 11, 7, "inject_input.click", "x=99", 2_300),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert_eq!(
            gate.audit_entries().back().unwrap().source_host_id,
            host_c.as_str()
        );

        // Authorized input succeeds.
        let (actor, _) = gate
            .authorize_agent_input(&host, 11, 7, "inject_input.mouse_click", "x=642,y=418", 2_500)
            .unwrap();
        assert_eq!(actor.short_id, 7);
        assert_eq!(gate.snapshot_section().action_count, 1);

        // Human physical event preempts immediately with SweepAgentOnly.
        let preempt = gate.on_human_physical_event(3_000, "mouse_move_1px");
        assert!(matches!(
            preempt,
            PreemptionAction::SweepAgentOnly { lease_id: 11, .. }
        ));
        assert_eq!(
            gate.snapshot_section().state,
            AgentSessionState::PausedByHuman as u8
        );
        // Subsequent AI input rejected until explicit LocalUi + USER_CONFIRMED resume.
        assert!(matches!(
            gate.authorize_agent_input(&host, 11, 7, "inject_input.key", "A", 3_100),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.resume_session(MdIntentOrigin::LocalUi, false, 3_200),
            Err(RuntimeError::PermissionDenied(_))
        ));
        gate.resume_session(MdIntentOrigin::LocalUi, true, 3_300)
            .unwrap();
        assert_eq!(
            gate.snapshot_section().state,
            AgentSessionState::Active as u8
        );

        // Sensitive boundary Winlogon suspends to AwaitingConfirm and sweeps agent keys.
        let sens = gate.on_sensitive_boundary(SensitiveBoundaryKind::Winlogon, "UAC prompt", 4_000);
        assert!(matches!(
            sens,
            PreemptionAction::SweepAgentOnly { lease_id: 11, .. }
        ));
        assert_eq!(
            gate.snapshot_section().state,
            AgentSessionState::AwaitingConfirm as u8
        );
        // P0-4: resume_session MUST refuse while Winlogon is active!
        assert!(matches!(
            gate.resume_session(MdIntentOrigin::LocalUi, true, 4_050),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert_eq!(gate.sensitive_boundary(), SensitiveBoundaryKind::Winlogon);
        assert!(matches!(
            gate.authorize_agent_input(&host, 11, 7, "inject_input.key", "Enter", 4_100),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Lease expires after 5_000_000 us TTL.
        let exp = gate.tick(3_300 + AGENT_LEASE_TTL_US + 1);
        assert!(matches!(
            exp,
            PreemptionAction::SweepAgentOnly { lease_id: 11, .. }
        ));
        assert_eq!(gate.snapshot_section().state, AgentSessionState::Idle as u8);

        // Export and verify Keyed-BLAKE3 audit chain.
        let jsonl = gate.export_audit_jsonl().unwrap();
        let count = gate.verify_audit_jsonl(&jsonl).unwrap();
        assert!(count >= 10);

        // P1-7: Tail truncation (N - 1 lines) and empty file deletion ("") MUST be caught!
        let lines: Vec<&str> = jsonl.lines().collect();
        let truncated_tail = format!("{}\n", lines[..lines.len() - 1].join("\n"));
        assert!(matches!(
            gate.verify_audit_jsonl(&truncated_tail),
            Err(AuditVerifyError::TailMismatch { .. })
        ));
        assert!(matches!(
            gate.verify_audit_jsonl(""),
            Err(AuditVerifyError::TailMismatch { .. })
        ));

        // Tamper detection: modified field, deleted line, reordered line, wrong key.
        let tampered_field = jsonl.replace("x=642,y=418", "x=642,y=419");
        assert!(matches!(
            verify_audit_chain(gate.audit_mac_key(), &tampered_field),
            Err(AuditVerifyError::MacMismatch { .. })
        ));

        let deleted_line = format!("{}\n", [&lines[0..2], &lines[3..]].concat().join("\n"));
        assert!(matches!(
            verify_audit_chain(gate.audit_mac_key(), &deleted_line),
            Err(AuditVerifyError::InvalidSequence { .. })
        ));

        let mut reordered = lines.clone();
        reordered.swap(1, 2);
        let reordered_str = format!("{}\n", reordered.join("\n"));
        assert!(matches!(
            verify_audit_chain(gate.audit_mac_key(), &reordered_str),
            Err(AuditVerifyError::InvalidSequence { .. })
        ));

        let wrong_key = [0xAAu8; 32];
        assert!(matches!(
            verify_audit_chain(&wrong_key, &jsonl),
            Err(AuditVerifyError::MacMismatch { .. })
        ));
    }

    #[test]
    fn restart_continuity_random_actor_id_and_corrupted_disk_fail_closed() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let tmp = std::env::temp_dir().join(format!(
            "midisplay_agent_gate_restart_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);
        let dir = tmp.to_str().unwrap();

        let (key1, seq1, actor1, actor2) = {
            let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, dir);
            gate.set_auth_level(
                MdIntentOrigin::LocalUi,
                true,
                AgentAuthLevel::Interactive,
                1_000,
            )
            .unwrap();
            let (l1, _) = gate
                .grant_lease(
                    MdIntentOrigin::LocalUi,
                    true,
                    GrantAgentLeaseRequest {
                        lease_id: None,
                        actor_short_id: None,
                        agent_id: "a1".into(),
                        agent_name: "A1".into(),
                        source_host_id: None,
                        target_host_id: None,
                        target_display_key: String::new(),
                        interactive: true,
                    },
                    1_100,
                )
                .unwrap();
            let (l2, _) = gate
                .grant_lease(
                    MdIntentOrigin::LocalUi,
                    true,
                    GrantAgentLeaseRequest {
                        lease_id: None,
                        actor_short_id: None,
                        agent_id: "a2".into(),
                        agent_name: "A2".into(),
                        source_host_id: None,
                        target_host_id: None,
                        target_display_key: String::new(),
                        interactive: true,
                    },
                    1_200,
                )
                .unwrap();
            assert_ne!(l1.actor.short_id, 0);
            assert_ne!(l2.actor.short_id, 0);
            assert_ne!(l1.actor.short_id, l2.actor.short_id);
            assert!(
                l1.actor.short_id > 10 || l2.actor.short_id > 10,
                "random CSPRNG actor_short_id must not be sequential 1, 2"
            );
            (*gate.audit_mac_key(), gate.audit_seq(), l1.actor.short_id, l2.actor.short_id)
        };
        assert_ne!(actor1, actor2);

        // Re-open on same data_dir: resumes key & seq seamlessly!
        {
            let mut gate2 = AgentGate::new(host.clone(), AgentAuthLevel::Off, dir);
            gate2
                .set_auth_level(
                    MdIntentOrigin::LocalUi,
                    true,
                    AgentAuthLevel::Interactive,
                    2_000,
                )
                .unwrap();
            assert_eq!(*gate2.audit_mac_key(), key1);
            assert_eq!(gate2.audit_seq(), seq1 + 1);
            let jsonl = gate2.export_audit_jsonl().unwrap();
            assert_eq!(gate2.verify_audit_jsonl(&jsonl).unwrap(), (seq1 + 1) as usize);
        }

        // Corrupt on-disk agent_audit.jsonl -> re-open MUST fail closed and block Interactive!
        let log_path = tmp.join("audit").join("agent_audit.jsonl");
        let corrupted = fs::read_to_string(&log_path)
            .unwrap()
            .replace("auth_level.set_interactive", "auth_level.tampered");
        fs::write(&log_path, corrupted).unwrap();
        {
            let mut gate3 = AgentGate::new(host, AgentAuthLevel::Off, dir);
            assert!(matches!(
                gate3.set_auth_level(
                    MdIntentOrigin::LocalUi,
                    true,
                    AgentAuthLevel::Interactive,
                    3_000,
                ),
                Err(RuntimeError::Proto(_))
            ));
            assert_eq!(gate3.auth_level(), AgentAuthLevel::Off);
        }

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn record_audit_fail_closed_propagates_io_error_without_authorizing() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let tmp = std::env::temp_dir().join(format!(
            "midisplay_agent_gate_iofail_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);
        let audit_dir = tmp.join("audit");
        // Create a directory at `agent_audit.jsonl` so opening it as an append file fails with EISDIR!
        fs::create_dir_all(audit_dir.join("agent_audit.jsonl")).unwrap();
        // Pre-create a valid 32-byte `.audit_key` so initialization reaches the file-read/write failure.
        let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, tmp.to_str().unwrap());
        let mut f = open_secure_write_file(&audit_dir.join(".audit_key")).unwrap();
        f.write_all(gate.audit_mac_key()).unwrap();
        f.flush().unwrap();

        // Attempting to escalate must fail closed (Io error) and stay in Off!
        assert!(matches!(
            gate.set_auth_level(
                MdIntentOrigin::LocalUi,
                true,
                AgentAuthLevel::Interactive,
                1_000,
            ),
            Err(RuntimeError::Io(_))
        ));
        assert_eq!(gate.auth_level(), AgentAuthLevel::Off);
        assert_eq!(gate.audit_seq(), 0);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn observe_only_lease_permits_read_only_intents_and_blocks_mutating_and_sensitive() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let tmp = std::env::temp_dir().join(format!(
            "midisplay_agent_gate_observe_ro_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);

        let mut gate = AgentGate::new(host, AgentAuthLevel::Off, tmp.to_str().unwrap());

        // Off mode blocks even read-only intents.
        assert!(matches!(
            gate.authorize_agent_intent(true, "display.list", 500),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Elevate to ObserveOnly with local human confirmation and grant ObserveOnly lease.
        gate.set_auth_level(
            MdIntentOrigin::LocalUi,
            true,
            AgentAuthLevel::ObserveOnly,
            1_000,
        )
        .unwrap();
        let (lease, _) = gate
            .grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: None,
                    actor_short_id: None,
                    agent_id: "observer-cli".into(),
                    agent_name: "Observer CLI".into(),
                    source_host_id: None,
                    target_host_id: None,
                    target_display_key: String::new(),
                    interactive: false,
                },
                1_100,
            )
            .unwrap();
        assert_eq!(lease.state, AgentSessionState::ObserveOnly);

        // Read-only intent MUST be permitted under ObserveOnly lease.
        gate.authorize_agent_intent(true, "display.list", 1_200)
            .expect("read-only intent should be allowed in ObserveOnly lease");

        // Mutating intent MUST still be rejected under ObserveOnly.
        assert!(matches!(
            gate.authorize_agent_intent(false, "display.set_brightness", 1_300),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Sensitive boundary transitions ObserveOnly -> AwaitingConfirm, blocking even read-only intents.
        let _ = gate.on_sensitive_boundary(
            SensitiveBoundaryKind::PasswordField,
            "secure-input",
            1_400,
        );
        assert!(matches!(
            gate.authorize_agent_intent(true, "display.list", 1_500),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Clearing boundary without re-granting/resuming still leaves lease in AwaitingConfirm -> denied.
        let _ = gate.on_sensitive_boundary(SensitiveBoundaryKind::Cleared, "cleared", 1_600);
        assert!(matches!(
            gate.authorize_agent_intent(true, "display.list", 1_700),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Re-grant ObserveOnly lease -> read-only allowed again, paused -> denied, expired -> denied.
        let (lease2, _) = gate
            .grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: None,
                    actor_short_id: None,
                    agent_id: "observer-cli".into(),
                    agent_name: "Observer CLI".into(),
                    source_host_id: None,
                    target_host_id: None,
                    target_display_key: String::new(),
                    interactive: false,
                },
                1_800,
            )
            .unwrap();
        assert_eq!(lease2.state, AgentSessionState::ObserveOnly);
        gate.authorize_agent_intent(true, "state.snapshot", 1_900)
            .expect("fresh ObserveOnly lease allows read-only intent");

        let _ = gate.pause_session(2_000);
        assert!(matches!(
            gate.authorize_agent_intent(true, "state.snapshot", 2_100),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Audit log must remain tamper-free and verifiable.
        let jsonl = gate.export_audit_jsonl().unwrap();
        assert!(gate.verify_audit_jsonl(&jsonl).unwrap() >= 5);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn phase3_safe_non_interactive_downgrades_audit_0600_and_1byte_tamper_fail_closed() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let tmp = std::env::temp_dir().join(format!(
            "midisplay_agent_gate_phase3_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);

        let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, tmp.to_str().unwrap());

        // Escalation WITHOUT user_confirmed MUST ALWAYS fail closed (even for LocalUi / System / AiAgent).
        for origin in [
            MdIntentOrigin::LocalUi,
            MdIntentOrigin::System,
            MdIntentOrigin::AiAgent,
            MdIntentOrigin::RemotePeer,
        ] {
            assert!(matches!(
                gate.set_auth_level(origin, false, AgentAuthLevel::ObserveOnly, 1_000),
                Err(RuntimeError::PermissionDenied(_))
            ));
            assert!(matches!(
                gate.set_auth_level(origin, false, AgentAuthLevel::Interactive, 1_000),
                Err(RuntimeError::PermissionDenied(_))
            ));
        }

        // Simulate out-of-band human confirmation (LocalUi + USER_CONFIRMED) to enter Interactive + Active lease.
        gate.set_auth_level(
            MdIntentOrigin::LocalUi,
            true,
            AgentAuthLevel::Interactive,
            2_000,
        )
        .unwrap();
        let (_lease, _) = gate
            .grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: Some(7),
                    actor_short_id: Some(99),
                    agent_id: "phase3-agent".into(),
                    agent_name: "Phase3 Agent".into(),
                    source_host_id: Some(host.as_str().into()),
                    target_host_id: Some(host.as_str().into()),
                    target_display_key: "DISP-1".into(),
                    interactive: true,
                },
                2_100,
            )
            .unwrap();
        gate.authorize_agent_intent(true, "display.list", 2_200)
            .unwrap();

        // Safe non-interactive CLI controls (pause, revoke, set_off without user_confirmed) succeed cleanly!
        let _ = gate.pause_session(2_300);
        assert_eq!(
            gate.snapshot_section().state,
            AgentSessionState::PausedByHuman as u8
        );
        // Resume WITHOUT user_confirmed fails closed!
        assert!(matches!(
            gate.resume_session(MdIntentOrigin::LocalUi, false, 2_400),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.resume_session(MdIntentOrigin::AiAgent, true, 2_400),
            Err(RuntimeError::PermissionDenied(_))
        ));

        let _ = gate.revoke_session("cli_revoke", 2_500);
        assert!(gate.active_lease().is_none());

        gate.set_auth_level(MdIntentOrigin::System, false, AgentAuthLevel::Off, 2_600)
            .unwrap();
        assert_eq!(gate.auth_level(), AgentAuthLevel::Off);

        // Verify on-disk audit files have strict 0o600 Unix permissions (zero group/other bits).
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            for path in [
                gate.audit_key_path().unwrap(),
                gate.audit_log_path().unwrap(),
            ] {
                let mode = fs::metadata(path).unwrap().permissions().mode() & 0o777;
                assert_eq!(
                    mode,
                    0o600,
                    "{} must have exact 0o600 mode",
                    path.display()
                );
            }
        }

        // Export & 100% verification.
        let jsonl = gate.export_audit_jsonl().unwrap();
        let verified_count = gate.verify_audit_jsonl(&jsonl).unwrap();
        assert!(verified_count >= 5);

        // 1-byte mutation in payload field fails closed with MacMismatch!
        let mut payload_mut = jsonl.as_bytes().to_vec();
        let pos = payload_mut
            .windows(b"display.list".len())
            .position(|w| w == b"display.list")
            .unwrap();
        payload_mut[pos] = b'D';
        assert!(matches!(
            gate.verify_audit_jsonl(std::str::from_utf8(&payload_mut).unwrap()),
            Err(AuditVerifyError::MacMismatch { .. })
        ));

        // 1-byte mutation in `entry_hash_blake3` hex digest fails closed with MacMismatch!
        let mut mac_mut = jsonl.as_bytes().to_vec();
        let marker = b"\"entry_hash_blake3\":\"";
        let mpos = mac_mut
            .windows(marker.len())
            .position(|w| w == marker)
            .unwrap()
            + marker.len();
        mac_mut[mpos] = if mac_mut[mpos] == b'0' { b'1' } else { b'0' };
        assert!(matches!(
            gate.verify_audit_jsonl(std::str::from_utf8(&mac_mut).unwrap()),
            Err(AuditVerifyError::MacMismatch { .. })
        ));

        let _ = fs::remove_dir_all(&tmp);
    }
}
