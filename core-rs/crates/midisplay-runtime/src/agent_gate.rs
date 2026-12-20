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
//!   `SecureEventInput`, `AxSecureTextField`) immediately suspend active/observe leases to
//!   `AwaitingConfirm` and emit `PreemptionAction::SweepAgentOnly`.
//! - Every security-relevant AI Agent action is appended to a Keyed-BLAKE3 hash chain
//!   (in-memory + optional append-only `<data_dir>/audit/agent_audit.jsonl`).

use crate::{AgentSessionSnapshot, RuntimeError};
use midisplay_proto::{
    ActorId, AgentAuthLevel, AgentSessionState, HostId, MdIntentOrigin,
};
use midisplay_synergy::AgentControlLease;
use serde::{Deserialize, Serialize};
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
    /// Sweep ONLY keys and mouse buttons held by this specific AI Agent actor (preserve human keys).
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

/// Structured error returned by [`verify_audit_chain`].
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

/// Strictly verifies a JSONL Keyed-BLAKE3 audit chain:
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
    let mut expected_seq = 1u64;
    let mut expected_prev = AUDIT_GENESIS_PREV_HASH.to_owned();
    let mut valid_count = 0usize;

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

        expected_prev = entry.entry_hash_blake3;
        expected_seq = expected_seq.saturating_add(1);
        valid_count += 1;
    }

    Ok(valid_count)
}

/// Derives a deterministic default 32-byte Keyed-BLAKE3 audit MAC key from `local_host_id`.
pub fn derive_default_audit_mac_key(local_host_id: &HostId) -> [u8; 32] {
    blake3::derive_key(
        "midisplay.phase5.agent_audit.mac_key.v1",
        local_host_id.as_str().as_bytes(),
    )
}

fn current_utc_ms() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0)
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
    next_actor_short_id: u64,
    sensitive_boundary: SensitiveBoundaryKind,
    mac_key: [u8; 32],
    audit_log_path: Option<PathBuf>,
    audit_seq: u64,
    last_audit_hash: String,
    audit_entries: Vec<AgentAuditEntry>,
}

impl AgentGate {
    /// Creates a new `AgentGate`.
    ///
    /// Note: When `data_dir` is non-empty, `<data_dir>/audit/agent_audit.jsonl` is configured
    /// lazily — no directories or files are touched until an audit entry is actually recorded,
    /// guaranteeing zero I/O in `AgentAuthLevel::Off` mode.
    pub fn new(
        local_host_id: HostId,
        initial_auth_level: AgentAuthLevel,
        data_dir: &str,
    ) -> Self {
        let mac_key = derive_default_audit_mac_key(&local_host_id);
        let audit_log_path = if data_dir.trim().is_empty() {
            None
        } else {
            Some(Path::new(data_dir).join("audit").join("agent_audit.jsonl"))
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
            next_actor_short_id: 1,
            sensitive_boundary: SensitiveBoundaryKind::Cleared,
            mac_key,
            audit_log_path,
            audit_seq: 0,
            last_audit_hash: AUDIT_GENESIS_PREV_HASH.to_owned(),
            audit_entries: Vec::new(),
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
        Ok(())
    }

    /// Returns the configured `<data_dir>/audit/agent_audit.jsonl` path, if any.
    #[inline]
    pub fn audit_log_path(&self) -> Option<&Path> {
        self.audit_log_path.as_deref()
    }

    /// Returns the in-memory retained audit entries.
    #[inline]
    pub fn audit_entries(&self) -> &[AgentAuditEntry] {
        &self.audit_entries
    }

    /// Exports all retained audit entries as newline-delimited JSON (`agent_audit.jsonl`).
    pub fn export_audit_jsonl(&self) -> Result<String, RuntimeError> {
        let mut out = String::new();
        for entry in &self.audit_entries {
            let line =
                serde_json::to_string(entry).map_err(|e| RuntimeError::Proto(e.to_string()))?;
            out.push_str(&line);
            out.push('\n');
        }
        Ok(out)
    }

    /// Verifies a JSONL audit log using this gate's Keyed-BLAKE3 MAC key.
    pub fn verify_audit_jsonl(&self, entries_jsonl: &str) -> Result<usize, AuditVerifyError> {
        verify_audit_chain(&self.mac_key, entries_jsonl)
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
        self.auth_level = new_level;

        let mut action = PreemptionAction::None;
        match new_level {
            AgentAuthLevel::Off => {
                if let Some(lease) = self.active_lease.take() {
                    action = PreemptionAction::SweepAgentOnly {
                        lease_id: lease.lease_id,
                        source_host_id: lease.source_host_id.clone(),
                        actor: lease.actor,
                    };
                    self.record_audit(
                        &self.active_agent_id.clone(),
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
                    );
                }
            }
            AgentAuthLevel::Interactive => {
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
                    );
                }
            }
        }

        Ok(action)
    }

    /// Grants a new AI Agent lease (requires `LocalUi` + `user_confirmed` and compatible `auth_level`).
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
            return Err(RuntimeError::PermissionDenied(
                "cannot activate interactive AI Agent lease during active sensitive boundary",
            ));
        }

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

        let lease_id = match req.lease_id.filter(|&id| id != 0) {
            Some(id) => {
                if id >= self.next_lease_id {
                    self.next_lease_id = id.saturating_add(1);
                }
                id
            }
            None => {
                let id = self.next_lease_id;
                self.next_lease_id = self.next_lease_id.saturating_add(1);
                id
            }
        };

        let actor_short_id = match req.actor_short_id.filter(|&id| id != 0) {
            Some(id) => {
                if id >= self.next_actor_short_id {
                    self.next_actor_short_id = id.saturating_add(1);
                }
                id
            }
            None => {
                let id = self.next_actor_short_id;
                self.next_actor_short_id = self.next_actor_short_id.saturating_add(1);
                id
            }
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

        let prev_sweep = self
            .active_lease
            .take()
            .map(|prev| PreemptionAction::SweepAgentOnly {
                lease_id: prev.lease_id,
                source_host_id: prev.source_host_id,
                actor: prev.actor,
            })
            .unwrap_or(PreemptionAction::None);

        let state = if req.interactive {
            AgentSessionState::Active
        } else {
            AgentSessionState::ObserveOnly
        };
        let lease = AgentControlLease {
            lease_id,
            actor: ActorId::ai_agent(actor_short_id, &agent_name),
            source_host_id: source_host_id.clone(),
            target_host_id: target_host_id.clone(),
            target_display_key: req.target_display_key,
            state,
            expires_mono_us: now_mono_us.saturating_add(AGENT_LEASE_TTL_US),
            action_count: 0,
        };

        self.active_agent_id = agent_id.clone();
        self.active_agent_name = agent_name;
        self.active_lease = Some(lease.clone());

        self.record_audit(
            &agent_id,
            actor_short_id,
            source_host_id.as_str(),
            target_host_id.as_str(),
            "lease.granted",
            &format!(
                "lease_id={lease_id};state={state:?};display={}",
                lease.target_display_key
            ),
            "allowed",
        );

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

        self.record_audit(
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
    /// strictly requiring `LocalUi` + `MD_INTENT_FLAG_USER_CONFIRMED` and `AgentAuthLevel::Interactive`.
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
        if let Some(ref mut lease) = self.active_lease {
            // Explicit local human confirmation clears any previous sensitive-boundary hold.
            self.sensitive_boundary = SensitiveBoundaryKind::Cleared;
            lease.state = AgentSessionState::Active;
            lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
            let out = lease.clone();
            let agent_id = self.active_agent_id.clone();
            self.record_audit(
                &agent_id,
                out.actor.short_id,
                out.source_host_id.as_str(),
                out.target_host_id.as_str(),
                "lease.resumed",
                &format!("lease_id={}", out.lease_id),
                "allowed",
            );
            return Ok(out);
        }

        // If no lease exists yet under Interactive + LocalUi + user_confirmed, grant a default active lease.
        self.sensitive_boundary = SensitiveBoundaryKind::Cleared;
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
        self.record_audit(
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

        self.record_audit(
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

    /// Handles OS sensitive boundary transitions (Winlogon, UAC, ScreenSaver, SessionLocked,
    /// PasswordField, SecureEventInput, AxSecureTextField, or Cleared).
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
            AgentSessionState::Active | AgentSessionState::ObserveOnly
        ) {
            return PreemptionAction::None;
        }
        lease.state = AgentSessionState::AwaitingConfirm;
        let lease_id = lease.lease_id;
        let source_host_id = lease.source_host_id.clone();
        let target_host_id = lease.target_host_id.clone();
        let actor = lease.actor;
        let agent_id = self.active_agent_id.clone();

        self.record_audit(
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
        self.record_audit(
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

    /// Authorizes a control-plane intent coming from `MdIntentOrigin::AiAgent`.
    pub fn authorize_agent_intent(
        &mut self,
        is_read_only: bool,
        action_kind: &str,
        now_mono_us: i64,
    ) -> Result<(), RuntimeError> {
        if self.auth_level == AgentAuthLevel::Off {
            return Err(RuntimeError::PermissionDenied(
                "AI Agent intents rejected while AgentAuthLevel::Off",
            ));
        }
        let _ = self.tick(now_mono_us);
        if self.auth_level == AgentAuthLevel::ObserveOnly && !is_read_only {
            let agent_id = self.effective_agent_id();
            let actor_id = self.effective_actor_id();
            let src = self.effective_source_host().to_owned();
            let dst = self.local_host_id.as_str().to_owned();
            self.record_audit(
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
        let inactive_lease_audit = self.active_lease.as_ref().and_then(|lease| {
            (!is_read_only && lease.state != AgentSessionState::Active).then(|| {
                (
                    self.effective_agent_id(),
                    lease.actor.short_id,
                    lease.source_host_id.as_str().to_owned(),
                    lease.target_host_id.as_str().to_owned(),
                )
            })
        });
        if let Some((agent_id, actor_id, src, dst)) = inactive_lease_audit {
            self.record_audit(
                &agent_id,
                actor_id,
                &src,
                &dst,
                action_kind,
                "control_intent",
                "denied_lease_not_active",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease is paused or awaiting confirmation",
            ));
        }
        if let Some(ref mut lease) = self.active_lease {
            lease.action_count = lease.action_count.saturating_add(1);
            lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
        } else {
            self.intent_action_count = self.intent_action_count.saturating_add(1);
        }
        self.last_action_mono_us = now_mono_us;
        Ok(())
    }

    /// Authorizes a single AI Agent input injection event, refreshing heartbeat TTL on success
    /// and appending a Keyed-BLAKE3 audit record for both allowed and denied attempts (except
    /// when `auth_level == Off` with no lease, which exits with zero alloc / zero I/O).
    pub fn authorize_agent_input(
        &mut self,
        lease_id: u64,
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

        if self.auth_level == AgentAuthLevel::ObserveOnly {
            let agent_id = self.effective_agent_id();
            let src = self.effective_source_host().to_owned();
            let dst = self.local_host_id.as_str().to_owned();
            self.record_audit(
                &agent_id,
                actor_short_id,
                &src,
                &dst,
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
            let src = self.effective_source_host().to_owned();
            let dst = self.local_host_id.as_str().to_owned();
            self.record_audit(
                &agent_id,
                actor_short_id,
                &src,
                &dst,
                action_kind,
                target_desc,
                "denied_sensitive_boundary",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent input blocked while sensitive security boundary is active",
            ));
        }

        let Some(ref mut lease) = self.active_lease else {
            let local_id = self.local_host_id.as_str().to_owned();
            self.record_audit(
                "unknown-agent",
                actor_short_id,
                &local_id,
                &local_id,
                action_kind,
                target_desc,
                "denied_no_active_lease",
            );
            return Err(RuntimeError::PermissionDenied(
                "no active AI Agent control lease",
            ));
        };

        if (lease_id != 0 && lease.lease_id != lease_id)
            || lease.actor.short_id != actor_short_id
        {
            let src = lease.source_host_id.as_str().to_owned();
            let dst = lease.target_host_id.as_str().to_owned();
            let agent_id = self.active_agent_id.clone();
            self.record_audit(
                &agent_id,
                actor_short_id,
                &src,
                &dst,
                action_kind,
                target_desc,
                "denied_lease_mismatch",
            );
            return Err(RuntimeError::PermissionDenied(
                "AI Agent lease_id or actor_short_id mismatch",
            ));
        }

        match lease.state {
            AgentSessionState::Active => {
                lease.action_count = lease.action_count.saturating_add(1);
                lease.expires_mono_us = now_mono_us.saturating_add(AGENT_LEASE_TTL_US);
                let actor = lease.actor;
                let source_host = lease.source_host_id.clone();
                let target_host = lease.target_host_id.as_str().to_owned();
                let agent_id = self.active_agent_id.clone();
                self.last_action_mono_us = now_mono_us;

                self.record_audit(
                    &agent_id,
                    actor.short_id,
                    source_host.as_str(),
                    &target_host,
                    action_kind,
                    target_desc,
                    "allowed",
                );
                Ok((actor, source_host))
            }
            AgentSessionState::PausedByHuman => {
                let src = lease.source_host_id.as_str().to_owned();
                let dst = lease.target_host_id.as_str().to_owned();
                let agent_id = self.active_agent_id.clone();
                self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &src,
                    &dst,
                    action_kind,
                    target_desc,
                    "denied_paused_by_human",
                );
                Err(RuntimeError::PermissionDenied(
                    "AI Agent lease paused by human preemption",
                ))
            }
            AgentSessionState::AwaitingConfirm => {
                let src = lease.source_host_id.as_str().to_owned();
                let dst = lease.target_host_id.as_str().to_owned();
                let agent_id = self.active_agent_id.clone();
                self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &src,
                    &dst,
                    action_kind,
                    target_desc,
                    "denied_awaiting_confirm",
                );
                Err(RuntimeError::PermissionDenied(
                    "AI Agent lease suspended awaiting local human confirmation",
                ))
            }
            AgentSessionState::ObserveOnly | AgentSessionState::Idle => {
                let src = lease.source_host_id.as_str().to_owned();
                let dst = lease.target_host_id.as_str().to_owned();
                let agent_id = self.active_agent_id.clone();
                self.record_audit(
                    &agent_id,
                    actor_short_id,
                    &src,
                    &dst,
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
        self.active_lease
            .as_ref()
            .map_or(0, |l| l.actor.short_id)
    }

    fn effective_source_host(&self) -> &str {
        self.active_lease
            .as_ref()
            .map_or(self.local_host_id.as_str(), |l| l.source_host_id.as_str())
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
    ) {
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

        self.audit_seq = seq;
        self.last_audit_hash = entry_hash_blake3;

        if let Some(ref path) = self.audit_log_path {
            if let Ok(line) = serde_json::to_string(&entry) {
                if let Some(parent) = path.parent() {
                    let _ = fs::create_dir_all(parent);
                }
                if let Ok(mut file) = OpenOptions::new().create(true).append(true).open(path) {
                    let _ = writeln!(file, "{line}");
                }
            }
        }

        if self.audit_entries.len() >= MAX_IN_MEMORY_AUDIT_ENTRIES {
            self.audit_entries.remove(0);
        }
        self.audit_entries.push(entry);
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
        let mut gate = AgentGate::new(host, AgentAuthLevel::Off, tmp.to_str().unwrap());

        assert!(gate.is_fast_path_off());
        assert_eq!(gate.on_human_physical_event(1_000, "mouse_move"), PreemptionAction::None);
        assert_eq!(gate.tick(2_000), PreemptionAction::None);
        assert!(matches!(
            gate.authorize_agent_input(1, 7, "inject_input.click", "x=1", 3_000),
            Err(RuntimeError::PermissionDenied(_))
        ));
        // Zero audit I/O or directory creation in Off mode!
        assert!(!tmp.join("audit").exists());
        assert!(gate.audit_entries().is_empty());

        // RemotePeer and AiAgent cannot escalate.
        assert!(matches!(
            gate.set_auth_level(MdIntentOrigin::RemotePeer, true, AgentAuthLevel::Interactive, 4_000),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.set_auth_level(MdIntentOrigin::AiAgent, true, AgentAuthLevel::Interactive, 4_000),
            Err(RuntimeError::PermissionDenied(_))
        ));
        // LocalUi without USER_CONFIRMED cannot raise above Off.
        assert!(matches!(
            gate.set_auth_level(MdIntentOrigin::LocalUi, false, AgentAuthLevel::Interactive, 4_000),
            Err(RuntimeError::PermissionDenied(_))
        ));
    }

    #[test]
    fn full_lifecycle_preemption_sensitive_boundary_and_audit_tamper_detection() {
        let host = test_host("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58");
        let target = test_host("a91c07d4-22be-4f6a-8d35-70e1b4c9f263");
        let mut gate = AgentGate::new(host.clone(), AgentAuthLevel::Off, "");

        // Local UI with user confirmation raises to ObserveOnly -> input denied.
        gate.set_auth_level(MdIntentOrigin::LocalUi, true, AgentAuthLevel::ObserveOnly, 1_000)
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
            gate.authorize_agent_input(10, 7, "inject_input.click", "x=10", 1_200),
            Err(RuntimeError::PermissionDenied(_))
        ));

        // Upgrade to Interactive and grant active lease.
        gate.set_auth_level(MdIntentOrigin::LocalUi, true, AgentAuthLevel::Interactive, 2_000)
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

        // Authorized input succeeds.
        let (actor, _) = gate
            .authorize_agent_input(11, 7, "inject_input.mouse_click", "x=642,y=418", 2_500)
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
            gate.authorize_agent_input(11, 7, "inject_input.key", "A", 3_100),
            Err(RuntimeError::PermissionDenied(_))
        ));
        assert!(matches!(
            gate.resume_session(MdIntentOrigin::LocalUi, false, 3_200),
            Err(RuntimeError::PermissionDenied(_))
        ));
        gate.resume_session(MdIntentOrigin::LocalUi, true, 3_300)
            .unwrap();
        assert_eq!(gate.snapshot_section().state, AgentSessionState::Active as u8);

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
        assert!(matches!(
            gate.authorize_agent_input(11, 7, "inject_input.key", "Enter", 4_100),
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
        let count = verify_audit_chain(gate.audit_mac_key(), &jsonl).unwrap();
        assert!(count >= 8);

        // Tamper detection: modified field, deleted line, reordered line, wrong key.
        let tampered_field = jsonl.replace("x=642,y=418", "x=642,y=419");
        assert!(matches!(
            verify_audit_chain(gate.audit_mac_key(), &tampered_field),
            Err(AuditVerifyError::MacMismatch { .. })
        ));

        let lines: Vec<&str> = jsonl.lines().collect();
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
}
