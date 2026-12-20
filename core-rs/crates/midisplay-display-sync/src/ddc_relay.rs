//! M4 Cross-Host DDC/CI Relay (`0x12 DdcRelayRequest` / `0x13 DdcRelayAck`),
//! 2-stage shared monitor matching, active video-path host priority, and timeout tracking.

use midisplay_proto::HostId;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

/// Default timeout for a cross-host DDC relay request (milliseconds).
pub const DDC_RELAY_DEFAULT_TIMEOUT_MS: u32 = 2_500;
/// Standard DDC/CI VCP code for Input Source Select (`0x60`).
pub const VCP_INPUT_SOURCE: u8 = 0x60;
/// Standard DDC/CI VCP code for Audio Speaker Volume (`0x62`).
pub const VCP_AUDIO_VOLUME: u8 = 0x62;
/// Standard DDC/CI VCP code for Audio Mute (`0x8D`).
pub const VCP_AUDIO_MUTE: u8 = 0x8D;
/// LG extended 16-bit input switch VCP code (`0xF4`).
pub const VCP_LG_EXTENDED_INPUT: u8 = 0xF4;

/// Shell-implemented local DDC/CI VCP command executor.
pub trait DdcExecutor: Send {
    fn set_vcp(&mut self, display_key: &str, vcp_code: u8, value: u16) -> Result<(), String>;
}

const fn default_timeout_ms() -> u32 {
    DDC_RELAY_DEFAULT_TIMEOUT_MS
}

/// Wire model for `0x12 DdcRelayRequest`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DdcRelayRequest {
    pub request_id: u64,
    pub pnp_id: String,
    pub serial_number: u32,
    #[serde(default)]
    pub target_display_key: String,
    pub vcp_code: u8,
    pub target_value: u16,
    #[serde(default = "default_timeout_ms")]
    pub timeout_ms: u32,
}

impl DdcRelayRequest {
    /// Creates an input-source (`0x60`) DDC relay request with the default `2500 ms` timeout.
    pub fn input_switch(
        request_id: u64,
        pnp_id: impl Into<String>,
        serial_number: u32,
        target_display_key: impl Into<String>,
        target_value: u16,
    ) -> Self {
        Self {
            request_id,
            pnp_id: pnp_id.into(),
            serial_number,
            target_display_key: target_display_key.into(),
            vcp_code: VCP_INPUT_SOURCE,
            target_value,
            timeout_ms: DDC_RELAY_DEFAULT_TIMEOUT_MS,
        }
    }
}

/// Structured error codes for `0x13 DdcRelayAck`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum DdcRelayErrorCode {
    TargetNotFound,
    TargetInactive,
    DdcNotSupported,
    BusWriteFailed,
    Timeout,
    Busy,
}

/// Wire model for `0x13 DdcRelayAck`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DdcRelayAck {
    pub request_id: u64,
    pub ok: bool,
    pub error_code: Option<DdcRelayErrorCode>,
    pub error_message: Option<String>,
    pub matched_display_key: Option<String>,
    pub applied_value: Option<u16>,
    pub elapsed_ms: u32,
}

impl DdcRelayAck {
    /// Constructs a successful relay acknowledgement.
    pub fn success(
        request_id: u64,
        matched_display_key: impl Into<String>,
        applied_value: u16,
        elapsed_ms: u32,
    ) -> Self {
        Self {
            request_id,
            ok: true,
            error_code: None,
            error_message: None,
            matched_display_key: Some(matched_display_key.into()),
            applied_value: Some(applied_value),
            elapsed_ms,
        }
    }

    /// Constructs a failed relay acknowledgement.
    pub fn failure(
        request_id: u64,
        error_code: DdcRelayErrorCode,
        error_message: impl Into<String>,
        matched_display_key: Option<String>,
        elapsed_ms: u32,
    ) -> Self {
        Self {
            request_id,
            ok: false,
            error_code: Some(error_code),
            error_message: Some(error_message.into()),
            matched_display_key,
            applied_value: None,
            elapsed_ms,
        }
    }
}

/// Monitor identity and DDC capability descriptor used for cross-host shared monitor matching.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DdcMonitorDescriptor {
    pub host_id: HostId,
    pub display_key: String,
    pub display_name: String,
    pub pnp_id: String,
    pub serial_number: u32,
    pub is_active: bool,
    pub supports_ddc_input: bool,
    pub is_smart_monitor: bool,
    pub anchored_vcp60: Option<u16>,
}

impl DdcMonitorDescriptor {
    /// Returns the trimmed, uppercased PNP identifier, or `None` if empty/invalid.
    pub fn normalized_pnp_id(&self) -> Option<String> {
        normalize_pnp_id(&self.pnp_id)
    }
}

/// Normalizes a PNP hardware ID (3-char vendor code or 7-char `VVVPPPP` ID) to uppercase ASCII.
pub fn normalize_pnp_id(raw: &str) -> Option<String> {
    let trimmed = raw.trim();
    if trimmed.is_empty() || !(3..=7).contains(&trimmed.len()) {
        return None;
    }
    if !trimmed.bytes().all(|b| b.is_ascii_alphanumeric()) {
        return None;
    }
    Some(trimmed.to_ascii_uppercase())
}

/// Matched pair of local and peer monitor descriptors representing the same physical display.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct MatchedSharedMonitor {
    pub local: DdcMonitorDescriptor,
    pub peer: DdcMonitorDescriptor,
}

impl MatchedSharedMonitor {
    /// Peer-anchored VCP 0x60 code when non-zero.
    #[inline]
    pub fn peer_anchored_vcp60(&self) -> Option<u16> {
        self.peer.anchored_vcp60.filter(|&v| v != 0)
    }

    /// Returns `true` when this shared monitor is currently active on the peer (which supports DDC),
    /// inactive locally, and we know the local anchored VCP 0x60 input code to pull it back.
    #[inline]
    pub fn can_pull_back_via_peer_relay(&self) -> bool {
        self.peer.is_active
            && self.peer.supports_ddc_input
            && !self.local.is_active
            && self.local.anchored_vcp60.unwrap_or(0) != 0
    }
}

/// 2-stage shared physical monitor matcher and incoming DDC relay target resolver.
pub struct SharedMonitorMatcher;

impl SharedMonitorMatcher {
    /// Matches local non-smart monitors against peer non-smart monitors in two deterministic stages:
    /// - Stage 1: exact `(pnp_id.to_ascii_uppercase(), serial_number != 0)`.
    /// - Stage 2: unique `pnp_id` fallback (exactly 1 unmatched local & 1 unmatched peer with the
    ///   same `pnp_id`, rejecting conflicting non-zero serial numbers).
    pub fn match_monitors(
        local_monitors: &[DdcMonitorDescriptor],
        peer_monitors: &[DdcMonitorDescriptor],
    ) -> Vec<MatchedSharedMonitor> {
        let local_candidates: Vec<&DdcMonitorDescriptor> = local_monitors
            .iter()
            .filter(|m| !m.is_smart_monitor && m.normalized_pnp_id().is_some())
            .collect();
        let peer_candidates: Vec<&DdcMonitorDescriptor> = peer_monitors
            .iter()
            .filter(|m| !m.is_smart_monitor && m.normalized_pnp_id().is_some())
            .collect();

        let mut used_local: BTreeSet<&str> = BTreeSet::new();
        let mut used_peer: BTreeSet<&str> = BTreeSet::new();
        let mut matches = Vec::new();

        // Stage 1: exact (uppercased pnp_id, serial_number != 0)
        for local in &local_candidates {
            if local.serial_number == 0 || used_local.contains(local.display_key.as_str()) {
                continue;
            }
            let Some(local_pnp) = local.normalized_pnp_id() else {
                continue;
            };
            if let Some(peer) = peer_candidates.iter().find(|p| {
                !used_peer.contains(p.display_key.as_str())
                    && p.serial_number == local.serial_number
                    && p.normalized_pnp_id().as_deref() == Some(local_pnp.as_str())
            }) {
                used_local.insert(local.display_key.as_str());
                used_peer.insert(peer.display_key.as_str());
                matches.push(MatchedSharedMonitor {
                    local: (*local).clone(),
                    peer: (*peer).clone(),
                });
            }
        }

        // Stage 2: unique pnp_id fallback (1 unmatched local & 1 unmatched peer, no serial conflict)
        let mut local_by_pnp: BTreeMap<String, Vec<&DdcMonitorDescriptor>> = BTreeMap::new();
        for local in &local_candidates {
            if used_local.contains(local.display_key.as_str()) {
                continue;
            }
            if let Some(pnp) = local.normalized_pnp_id() {
                local_by_pnp.entry(pnp).or_default().push(*local);
            }
        }

        let mut peer_by_pnp: BTreeMap<String, Vec<&DdcMonitorDescriptor>> = BTreeMap::new();
        for peer in &peer_candidates {
            if used_peer.contains(peer.display_key.as_str()) {
                continue;
            }
            if let Some(pnp) = peer.normalized_pnp_id() {
                peer_by_pnp.entry(pnp).or_default().push(*peer);
            }
        }

        for (pnp, locals) in local_by_pnp {
            if locals.len() != 1 {
                continue;
            }
            let Some(peers) = peer_by_pnp.get(&pnp) else {
                continue;
            };
            if peers.len() != 1 {
                continue;
            }
            let local = locals[0];
            let peer = peers[0];
            if local.serial_number != 0
                && peer.serial_number != 0
                && local.serial_number != peer.serial_number
            {
                continue;
            }
            used_local.insert(local.display_key.as_str());
            used_peer.insert(peer.display_key.as_str());
            matches.push(MatchedSharedMonitor {
                local: local.clone(),
                peer: peer.clone(),
            });
        }

        matches
    }

    /// Resolves the local active monitor targeted by an incoming `0x12 DdcRelayRequest`:
    /// 1. Exact `target_display_key` (when non-empty),
    /// 2. Exact `(pnp_id.to_ascii_uppercase(), serial_number != 0)`,
    /// 3. Unique active `pnp_id` match (rejecting conflicting non-zero serials).
    pub fn resolve_incoming_target<'a>(
        request: &DdcRelayRequest,
        local_monitors: &'a [DdcMonitorDescriptor],
    ) -> Option<&'a DdcMonitorDescriptor> {
        let active: Vec<&DdcMonitorDescriptor> = local_monitors
            .iter()
            .filter(|m| m.is_active && !m.is_smart_monitor)
            .collect();

        if !request.target_display_key.is_empty() {
            if let Some(by_key) = active
                .iter()
                .find(|m| m.display_key == request.target_display_key)
            {
                return Some(*by_key);
            }
        }

        let target_pnp = normalize_pnp_id(&request.pnp_id)?;
        if request.serial_number != 0 {
            if let Some(exact) = active.iter().find(|m| {
                m.serial_number == request.serial_number
                    && m.normalized_pnp_id().as_deref() == Some(target_pnp.as_str())
            }) {
                return Some(*exact);
            }
        }

        let by_pnp: Vec<&DdcMonitorDescriptor> = active
            .into_iter()
            .filter(|m| {
                m.normalized_pnp_id().as_deref() == Some(target_pnp.as_str())
                    && (request.serial_number == 0
                        || m.serial_number == 0
                        || m.serial_number == request.serial_number)
            })
            .collect();
        if by_pnp.len() == 1 {
            Some(by_pnp[0])
        } else {
            None
        }
    }

    /// Selects the single authoritative host to execute a DDC relay for a shared monitor,
    /// giving strict priority to the host holding an active DDC-capable video path (prevents
    /// concurrent I2C bus contention across multiple online hosts).
    pub fn select_active_video_path_responder(
        candidates: &[DdcMonitorDescriptor],
    ) -> Option<&DdcMonitorDescriptor> {
        candidates
            .iter()
            .filter(|c| c.is_active && c.supports_ddc_input && !c.is_smart_monitor)
            .min_by(|a, b| {
                let a_has_anchor = a.anchored_vcp60.unwrap_or(0) != 0;
                let b_has_anchor = b.anchored_vcp60.unwrap_or(0) != 0;
                b_has_anchor
                    .cmp(&a_has_anchor)
                    .then_with(|| a.host_id.cmp(&b.host_id))
                    .then_with(|| a.display_key.cmp(&b.display_key))
            })
    }

    /// Executes an incoming `0x12 DdcRelayRequest` against local active monitors via `DdcExecutor`
    /// and returns the corresponding `0x13 DdcRelayAck`.
    pub fn execute_incoming_relay(
        request: &DdcRelayRequest,
        local_monitors: &[DdcMonitorDescriptor],
        executor: &mut dyn DdcExecutor,
        elapsed_ms: u32,
    ) -> DdcRelayAck {
        let Some(target) = Self::resolve_incoming_target(request, local_monitors) else {
            // Check whether a matching inactive display exists to provide a sharper error code.
            let request_pnp = normalize_pnp_id(&request.pnp_id);
            let inactive_match = local_monitors.iter().any(|m| {
                !m.is_active
                    && !m.is_smart_monitor
                    && ((!request.target_display_key.is_empty()
                        && m.display_key == request.target_display_key)
                        || (matches!(
                            (request_pnp.as_deref(), m.normalized_pnp_id()),
                            (Some(a), Some(b)) if a == b.as_str()
                        ) && (request.serial_number == 0
                            || m.serial_number == 0
                            || m.serial_number == request.serial_number)))
            });
            let (code, msg) = if inactive_match {
                (
                    DdcRelayErrorCode::TargetInactive,
                    "matched monitor is not currently active on this host",
                )
            } else {
                (
                    DdcRelayErrorCode::TargetNotFound,
                    "no matching active local monitor found",
                )
            };
            return DdcRelayAck::failure(request.request_id, code, msg, None, elapsed_ms);
        };

        if !target.supports_ddc_input {
            return DdcRelayAck::failure(
                request.request_id,
                DdcRelayErrorCode::DdcNotSupported,
                "matched monitor does not support DDC/CI control",
                Some(target.display_key.clone()),
                elapsed_ms,
            );
        }

        match executor.set_vcp(&target.display_key, request.vcp_code, request.target_value) {
            Ok(()) => DdcRelayAck::success(
                request.request_id,
                target.display_key.clone(),
                request.target_value,
                elapsed_ms,
            ),
            Err(err) => DdcRelayAck::failure(
                request.request_id,
                DdcRelayErrorCode::BusWriteFailed,
                err,
                Some(target.display_key.clone()),
                elapsed_ms,
            ),
        }
    }
}

/// Metadata for an in-flight outgoing DDC relay request.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PendingDdcRelay {
    pub request_id: u64,
    pub target_host_id: HostId,
    pub request: DdcRelayRequest,
    pub sent_at_ms: i64,
    pub deadline_ms: i64,
}

/// Sans-IO pending outgoing DDC relay request & timeout tracker.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DdcRelayTracker {
    next_id: u64,
    pending: BTreeMap<u64, PendingDdcRelay>,
}

impl DdcRelayTracker {
    pub fn new() -> Self {
        Self {
            next_id: 1,
            pending: BTreeMap::new(),
        }
    }

    /// Allocates the next monotonic request ID (`>= 1`).
    pub fn allocate_request_id(&mut self) -> u64 {
        if self.next_id == 0 {
            self.next_id = 1;
        }
        let id = self.next_id;
        self.next_id = self.next_id.saturating_add(1);
        id
    }

    /// Registers an outgoing `0x12 DdcRelayRequest` with timeout tracking.
    pub fn register_outgoing(
        &mut self,
        target_host_id: HostId,
        mut request: DdcRelayRequest,
        now_ms: i64,
    ) -> PendingDdcRelay {
        if request.request_id == 0 {
            request.request_id = self.allocate_request_id();
        } else if request.request_id >= self.next_id {
            self.next_id = request.request_id.saturating_add(1);
        }
        if request.timeout_ms == 0 {
            request.timeout_ms = DDC_RELAY_DEFAULT_TIMEOUT_MS;
        }
        let deadline_ms = now_ms.saturating_add(i64::from(request.timeout_ms));
        let entry = PendingDdcRelay {
            request_id: request.request_id,
            target_host_id,
            request,
            sent_at_ms: now_ms,
            deadline_ms,
        };
        self.pending.insert(entry.request_id, entry.clone());
        entry
    }

    /// Completes a pending request upon receiving `0x13 DdcRelayAck`.
    pub fn complete_with_ack(&mut self, ack: &DdcRelayAck) -> Option<PendingDdcRelay> {
        self.pending.remove(&ack.request_id)
    }

    /// Polls for timed-out outgoing requests at `now_ms`, removing them and returning synthetic
    /// timeout `DdcRelayAck`s in ascending `request_id` order.
    pub fn poll_timeouts(&mut self, now_ms: i64) -> Vec<DdcRelayAck> {
        let expired_ids: Vec<u64> = self
            .pending
            .iter()
            .filter_map(|(&id, entry)| (now_ms >= entry.deadline_ms).then_some(id))
            .collect();

        let mut acks = Vec::with_capacity(expired_ids.len());
        for id in expired_ids {
            if let Some(entry) = self.pending.remove(&id) {
                let elapsed_ms = now_ms
                    .saturating_sub(entry.sent_at_ms)
                    .clamp(0, i64::from(u32::MAX)) as u32;
                acks.push(DdcRelayAck::failure(
                    entry.request_id,
                    DdcRelayErrorCode::Timeout,
                    format!(
                        "DDC relay request {} to {} timed out after {} ms",
                        entry.request_id, entry.target_host_id, elapsed_ms
                    ),
                    None,
                    elapsed_ms,
                ));
            }
        }
        acks
    }

    /// Number of currently pending in-flight DDC relay requests.
    #[inline]
    pub fn pending_count(&self) -> usize {
        self.pending.len()
    }

    /// Returns the earliest deadline timestamp (ms) among pending requests, if any.
    #[inline]
    pub fn next_deadline_ms(&self) -> Option<i64> {
        self.pending.values().map(|e| e.deadline_ms).min()
    }
}
