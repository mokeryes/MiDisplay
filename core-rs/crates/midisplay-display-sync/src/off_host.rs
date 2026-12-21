//! M4 `OffHostDisconnectPolicy` Anti-Headless Soft-Disconnect & Immediate-Reconnect State Machine.
//!
//! Strict 2-phase evaluation order:
//! - Phase 1 (0 ms immediate Reconnect) ALWAYS runs before Phase 2.
//! - Phase 2 (900 ms debounced Soft-Disconnect + Dual Anti-Headless Guard).

use crate::port_host::is_valid_port_host_source;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};

/// Continuous `on_other_host` debounce window before soft-disconnecting (milliseconds).
pub const DISCONNECT_DEBOUNCE_MS: i64 = 900;
/// Offline safety escape timeout to restore auto-disconnected displays (milliseconds).
pub const OFFLINE_SAFETY_TIMEOUT_MS: i64 = 15_000;
/// Grace window before treating an externally active display as manually re-enabled (milliseconds).
pub const EXTERNAL_ACTIVE_GRACE_MS: i64 = 1_500;
/// Retry interval if a shell reconnect command temporarily fails (milliseconds).
pub const RECONNECT_RETRY_INTERVAL_MS: i64 = 250;

/// Host ownership classification of a smart monitor's active video input.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum OffHostClassification {
    OnLocalHost { local_port: u16 },
    OnOtherHost { local_port: u16, remote_source: u16 },
    Unknown,
}

/// Reason why an auto-disconnected display is being reconnected.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum OffHostReconnectReason {
    ReturnedToLocalHost,
    FeatureDisabled,
    OfflineSafetyTimeout,
    MonitorRemovedOrUnbound,
    LostLocalPortAttribution,
    TopologyRebuildRequested,
    AntiHeadlessRecovery,
}

/// Action emitted by `OffHostDisconnectPolicy::evaluate`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum OffHostDisconnectAction {
    Reconnect {
        monitor_id: String,
        display_id: u32,
        reason: OffHostReconnectReason,
    },
    Disconnect {
        monitor_id: String,
        display_id: u32,
        local_port: u16,
        remote_source: u16,
    },
}

/// Physical/virtual display summary reported by the host OS.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct SystemDisplayDescriptor {
    pub display_id: u32,
    pub is_active: bool,
    pub is_physical: bool,
    pub is_builtin: bool,
}

/// Snapshot of a tracked smart monitor for policy evaluation.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct OffHostMonitorSnapshot {
    pub monitor_id: String,
    pub linked_display_id: Option<u32>,
    pub is_online: bool,
    pub current_source: Option<u16>,
    pub pending_local_switch_target: Option<u16>,
    pub locked_local_port: Option<u16>,
    pub pinned_local_port: Option<u16>,
    pub peer_confirmed_active_on_peer: bool,
}

/// Input bundle for a single evaluation tick of `OffHostDisconnectPolicy`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OffHostDisconnectInput {
    pub feature_enabled: bool,
    pub is_topology_rebuild_active: bool,
    pub current_displays: Vec<SystemDisplayDescriptor>,
    pub monitors: Vec<OffHostMonitorSnapshot>,
}

/// Record of a display that was automatically soft-disconnected by this policy.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AutoDisconnectedRecord {
    pub display_id: u32,
    pub local_port: u16,
    pub disconnected_at_ms: i64,
}

/// Debounce tracking window for a monitor currently displaying another host.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PendingOffHostWindow {
    pub source: u16,
    pub since_ms: i64,
}

/// Persistent Sans-IO state carried across `OffHostDisconnectPolicy` evaluations.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct OffHostDisconnectState {
    auto_disconnected: BTreeMap<String, AutoDisconnectedRecord>,
    pending_off_host: BTreeMap<String, PendingOffHostWindow>,
    offline_since: BTreeMap<String, i64>,
    manual_stay_on_source: BTreeMap<String, u16>,
    retry_after_ms: BTreeMap<String, i64>,
}

impl OffHostDisconnectState {
    pub fn new() -> Self {
        Self::default()
    }

    /// Returns `true` if `monitor_id` is currently auto-disconnected by this policy.
    #[inline]
    pub fn is_auto_disconnected(&self, monitor_id: &str) -> bool {
        self.auto_disconnected.contains_key(monitor_id)
    }

    /// Count of displays currently auto-disconnected by this policy.
    #[inline]
    pub fn auto_disconnected_count(&self) -> usize {
        self.auto_disconnected.len()
    }

    /// Returns the pinned local port saved when `monitor_id` was auto-disconnected.
    #[inline]
    pub fn pinned_local_port(&self, monitor_id: &str) -> Option<u16> {
        self.auto_disconnected.get(monitor_id).map(|r| r.local_port)
    }

    /// Returns the auto-disconnected record for `monitor_id`, if any.
    #[inline]
    pub fn auto_disconnected_record(&self, monitor_id: &str) -> Option<AutoDisconnectedRecord> {
        self.auto_disconnected.get(monitor_id).copied()
    }

    /// Records a user's manual re-enable of `monitor_id`.
    /// Removes any auto-disconnected tracking and records `manual_stay_on_source` if still on a remote source.
    pub fn note_user_manual_enable(
        &mut self,
        monitor_id: &str,
        effective_source: Option<u16>,
        effective_local_port: Option<u16>,
    ) {
        self.auto_disconnected.remove(monitor_id);
        self.pending_off_host.remove(monitor_id);
        self.offline_since.remove(monitor_id);
        self.retry_after_ms.remove(monitor_id);

        if let Some(src) = effective_source.filter(|&s| is_valid_port_host_source(s)) {
            if effective_local_port
                .filter(|&p| is_valid_port_host_source(p))
                .is_some_and(|local_port| src == local_port)
            {
                self.manual_stay_on_source.remove(monitor_id);
            } else {
                self.manual_stay_on_source
                    .insert(monitor_id.to_owned(), src);
            }
        }
    }

    /// Fallback manual enable handler keyed by OS `display_id`.
    pub fn note_user_manual_enable_by_display_id(&mut self, display_id: u32) {
        let matching_ids: Vec<String> = self
            .auto_disconnected
            .iter()
            .filter(|(_, rec)| rec.display_id == display_id)
            .map(|(id, _)| id.clone())
            .collect();
        for id in matching_ids {
            self.auto_disconnected.remove(&id);
            self.pending_off_host.remove(&id);
            self.offline_since.remove(&id);
            self.retry_after_ms.remove(&id);
        }
    }

    /// Records a user's manual disable of `monitor_id`.
    /// Never added to `auto_disconnected`, so policy will NEVER auto-enable a manually disabled display.
    pub fn note_user_manual_disable(&mut self, monitor_id: &str) {
        self.auto_disconnected.remove(monitor_id);
        self.pending_off_host.remove(monitor_id);
        self.offline_since.remove(monitor_id);
        self.retry_after_ms.remove(monitor_id);
    }

    /// Feeds back an OS shell execution failure for a previously emitted action, restoring
    /// consistent state and preserving `RECONNECT_RETRY_INTERVAL_MS (250 ms)` retry scheduling.
    pub fn note_action_failed(
        &mut self,
        monitor_id: &str,
        was_reconnect: bool,
        original_record: Option<AutoDisconnectedRecord>,
        now_ms: i64,
    ) {
        if was_reconnect {
            if let Some(record) = original_record {
                self.auto_disconnected.insert(monitor_id.to_owned(), record);
                self.pending_off_host.remove(monitor_id);
                // Keep offline escape eligible immediately once the 250 ms retry window expires.
                self.offline_since
                    .entry(monitor_id.to_owned())
                    .or_insert_with(|| now_ms.saturating_sub(OFFLINE_SAFETY_TIMEOUT_MS));
                self.retry_after_ms.insert(
                    monitor_id.to_owned(),
                    now_ms.saturating_add(RECONNECT_RETRY_INTERVAL_MS),
                );
            }
        } else {
            self.auto_disconnected.remove(monitor_id);
            self.pending_off_host.remove(monitor_id);
            self.offline_since.remove(monitor_id);
            self.retry_after_ms.remove(monitor_id);
        }
    }

    fn reset_transient_timers(&mut self) {
        self.pending_off_host.clear();
        self.offline_since.clear();
        self.manual_stay_on_source.clear();
    }
}

/// Result of one evaluation tick of `OffHostDisconnectPolicy`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OffHostDisconnectEvaluation {
    pub actions: Vec<OffHostDisconnectAction>,
    pub next_wakeup_delay_ms: Option<i64>,
}

/// Pure Sans-IO anti-headless off-host soft-disconnect policy engine.
pub struct OffHostDisconnectPolicy;

impl OffHostDisconnectPolicy {
    /// Resolves the effective local port attribution for `monitor`.
    pub fn effective_local_port(
        monitor: &OffHostMonitorSnapshot,
        state: &OffHostDisconnectState,
    ) -> Option<u16> {
        if let Some(locked) = monitor.locked_local_port {
            if is_valid_port_host_source(locked) {
                return Some(locked);
            }
        }
        if let Some(pinned) = monitor.pinned_local_port {
            if is_valid_port_host_source(pinned) {
                return Some(pinned);
            }
        }
        if let Some(rec) = state.auto_disconnected_record(&monitor.monitor_id) {
            if is_valid_port_host_source(rec.local_port) {
                return Some(rec.local_port);
            }
        }
        None
    }

    /// Resolves effective input source (`pending_local_switch_target.or(current_source)`).
    #[inline]
    pub fn effective_source(monitor: &OffHostMonitorSnapshot) -> Option<u16> {
        monitor.pending_local_switch_target.or(monitor.current_source)
    }

    /// Returns `true` when `monitor` is visibly displaying another host (not visible locally).
    pub fn is_visibly_on_other_host(
        monitor: &OffHostMonitorSnapshot,
        state: &OffHostDisconnectState,
    ) -> bool {
        if !monitor.is_online {
            return monitor.peer_confirmed_active_on_peer;
        }
        let Some(local_port) = Self::effective_local_port(monitor, state) else {
            return false;
        };
        let Some(source) = Self::effective_source(monitor) else {
            return false;
        };
        if !is_valid_port_host_source(source) {
            return false;
        }
        source != local_port
    }

    /// Clamshell / single-display anti-headless guard 1:
    /// returns `true` only if disabling `display_id` still leaves `>= 1` other active physical display.
    pub fn can_disable_physical_display(
        display_id: u32,
        displays: &[SystemDisplayDescriptor],
    ) -> bool {
        let target_active = displays
            .iter()
            .any(|d| d.display_id == display_id && d.is_active);
        if !target_active {
            return false;
        }
        displays
            .iter()
            .any(|d| d.display_id != display_id && d.is_active && d.is_physical)
    }

    /// Pure Sans-IO evaluation assuming all emitted actions succeed immediately.
    pub fn evaluate(
        input: &OffHostDisconnectInput,
        state: &mut OffHostDisconnectState,
        now_ms: i64,
    ) -> OffHostDisconnectEvaluation {
        Self::evaluate_with_executor(input, state, now_ms, |_, _, _| true)
    }

    /// Full evaluation with an optional shell executor callback `(display_id, enable, working_displays) -> ok`.
    /// Failed reconnects automatically schedule a retry after `RECONNECT_RETRY_INTERVAL_MS (250 ms)`.
    pub fn evaluate_with_executor<F>(
        input: &OffHostDisconnectInput,
        state: &mut OffHostDisconnectState,
        now_ms: i64,
        mut perform_set_display_enabled: F,
    ) -> OffHostDisconnectEvaluation
    where
        F: FnMut(u32, bool, &[SystemDisplayDescriptor]) -> bool,
    {
        let mut working_displays = input.current_displays.clone();
        let mut actions: Vec<OffHostDisconnectAction> = Vec::new();
        let mut next_delay_ms: Option<i64> = None;

        let schedule_min_delay = |next: &mut Option<i64>, candidate_ms: i64| {
            let clamped = candidate_ms.max(10);
            *next = Some(match *next {
                Some(cur) => cur.min(clamped),
                None => clamped,
            });
        };

        let ordered_auto_records = |st: &OffHostDisconnectState| -> Vec<(String, AutoDisconnectedRecord)> {
            let mut entries: Vec<(String, AutoDisconnectedRecord)> = st
                .auto_disconnected
                .iter()
                .map(|(k, &v)| (k.clone(), v))
                .collect();
            entries.sort_by(|a, b| {
                a.1.display_id
                    .cmp(&b.1.display_id)
                    .then_with(|| a.0.cmp(&b.0))
            });
            entries
        };

        // Helper closure macro-style via explicit function for reconnect execution
        let try_reconnect = |monitor_id: &str,
                             record: AutoDisconnectedRecord,
                             reason: OffHostReconnectReason,
                             st: &mut OffHostDisconnectState,
                             working: &mut [SystemDisplayDescriptor],
                             acts: &mut Vec<OffHostDisconnectAction>,
                             next_delay: &mut Option<i64>,
                             exec: &mut F| {
            let already_active = working
                .iter()
                .any(|d| d.display_id == record.display_id && d.is_active);
            let elapsed_since_disconnect = now_ms.saturating_sub(record.disconnected_at_ms);
            if already_active && elapsed_since_disconnect >= EXTERNAL_ACTIVE_GRACE_MS {
                st.auto_disconnected.remove(monitor_id);
                st.offline_since.remove(monitor_id);
                st.retry_after_ms.remove(monitor_id);
                return;
            }
            if let Some(&retry_at_ms) = st.retry_after_ms.get(monitor_id) {
                if now_ms < retry_at_ms {
                    schedule_min_delay(next_delay, retry_at_ms.saturating_sub(now_ms));
                    return;
                }
                st.retry_after_ms.remove(monitor_id);
            }
            if exec(record.display_id, true, working) {
                acts.push(OffHostDisconnectAction::Reconnect {
                    monitor_id: monitor_id.to_owned(),
                    display_id: record.display_id,
                    reason,
                });
                st.auto_disconnected.remove(monitor_id);
                st.offline_since.remove(monitor_id);
                st.retry_after_ms.remove(monitor_id);
                for d in working.iter_mut() {
                    if d.display_id == record.display_id {
                        d.is_active = true;
                    }
                }
            } else {
                schedule_min_delay(next_delay, RECONNECT_RETRY_INTERVAL_MS);
            }
        };

        // Phase 1a: Topology rebuild active -> immediately reconnect all auto-disconnected
        // displays and freeze new disconnects.
        if input.is_topology_rebuild_active {
            state.pending_off_host.clear();
            for (monitor_id, record) in ordered_auto_records(state) {
                try_reconnect(
                    &monitor_id,
                    record,
                    OffHostReconnectReason::TopologyRebuildRequested,
                    state,
                    &mut working_displays,
                    &mut actions,
                    &mut next_delay_ms,
                    &mut perform_set_display_enabled,
                );
            }
            return OffHostDisconnectEvaluation {
                actions,
                next_wakeup_delay_ms: next_delay_ms,
            };
        }

        // Phase 1b: Feature disabled -> reconnect all auto-disconnected displays (never touch manually disabled)
        if !input.feature_enabled {
            state.reset_transient_timers();
            for (monitor_id, record) in ordered_auto_records(state) {
                try_reconnect(
                    &monitor_id,
                    record,
                    OffHostReconnectReason::FeatureDisabled,
                    state,
                    &mut working_displays,
                    &mut actions,
                    &mut next_delay_ms,
                    &mut perform_set_display_enabled,
                );
            }
            return OffHostDisconnectEvaluation {
                actions,
                next_wakeup_delay_ms: next_delay_ms,
            };
        }

        let mut monitor_by_id: BTreeMap<&str, &OffHostMonitorSnapshot> = BTreeMap::new();
        for m in &input.monitors {
            monitor_by_id.entry(m.monitor_id.as_str()).or_insert(m);
        }

        // Prune stale transient timers for removed monitors
        state
            .pending_off_host
            .retain(|id, _| monitor_by_id.contains_key(id.as_str()));
        state
            .offline_since
            .retain(|id, _| monitor_by_id.contains_key(id.as_str()));
        state
            .manual_stay_on_source
            .retain(|id, _| monitor_by_id.contains_key(id.as_str()));
        state
            .retry_after_ms
            .retain(|id, _| state.auto_disconnected.contains_key(id));

        // Phase 1c: Removed or rebound auto-disconnected monitors -> 0 ms immediate reconnect
        for (monitor_id, record) in ordered_auto_records(state) {
            let still_bound = monitor_by_id
                .get(monitor_id.as_str())
                .is_some_and(|m| m.linked_display_id == Some(record.display_id));
            if !still_bound {
                state.pending_off_host.remove(&monitor_id);
                state.manual_stay_on_source.remove(&monitor_id);
                try_reconnect(
                    &monitor_id,
                    record,
                    OffHostReconnectReason::MonitorRemovedOrUnbound,
                    state,
                    &mut working_displays,
                    &mut actions,
                    &mut next_delay_ms,
                    &mut perform_set_display_enabled,
                );
                continue;
            }

            let externally_active = working_displays
                .iter()
                .any(|d| d.display_id == record.display_id && d.is_active);
            if externally_active
                && now_ms.saturating_sub(record.disconnected_at_ms) >= EXTERNAL_ACTIVE_GRACE_MS
            {
                state.auto_disconnected.remove(&monitor_id);
                state.offline_since.remove(&monitor_id);
                state.retry_after_ms.remove(&monitor_id);
            }
        }

        // Phase 1d: Classify all monitors, process 0 ms local-return & fail-open reconnects,
        // and collect offline auto-disconnected monitors for 15 s escape evaluation.
        let mut classification_by_display: BTreeMap<u32, OffHostClassification> = BTreeMap::new();
        let mut on_other_host_display_ids: BTreeSet<u32> = BTreeSet::new();
        let mut offline_auto_disconnected: Vec<(&OffHostMonitorSnapshot, AutoDisconnectedRecord)> =
            Vec::new();

        for monitor in &input.monitors {
            let monitor_id = monitor.monitor_id.as_str();
            let local_port = Self::effective_local_port(monitor, state);
            let src = Self::effective_source(monitor);

            // Clear manual_stay_on_source when effective source changes away or returns to local_port
            if let Some(&manual_source) = state.manual_stay_on_source.get(monitor_id) {
                if let Some(s) = src.filter(|&s| is_valid_port_host_source(s)) {
                    if s != manual_source || local_port == Some(s) {
                        state.manual_stay_on_source.remove(monitor_id);
                    }
                }
            }

            if !monitor.is_online {
                state.pending_off_host.remove(monitor_id);
                if let Some(record) = state.auto_disconnected_record(monitor_id) {
                    state
                        .offline_since
                        .entry(monitor_id.to_owned())
                        .or_insert(now_ms);
                    offline_auto_disconnected.push((monitor, record));
                } else {
                    state.offline_since.remove(monitor_id);
                }
                if let Some(display_id) = monitor.linked_display_id {
                    classification_by_display.insert(display_id, OffHostClassification::Unknown);
                    if monitor.peer_confirmed_active_on_peer {
                        on_other_host_display_ids.insert(display_id);
                    }
                }
                continue;
            }

            // Online: clear offline timer
            state.offline_since.remove(monitor_id);

            let Some(local_port) = local_port else {
                // Fail-open: lost local port attribution -> immediate reconnect if auto-disconnected
                state.pending_off_host.remove(monitor_id);
                if let Some(record) = state.auto_disconnected_record(monitor_id) {
                    try_reconnect(
                        monitor_id,
                        record,
                        OffHostReconnectReason::LostLocalPortAttribution,
                        state,
                        &mut working_displays,
                        &mut actions,
                        &mut next_delay_ms,
                        &mut perform_set_display_enabled,
                    );
                }
                if let Some(display_id) = monitor.linked_display_id {
                    classification_by_display.insert(display_id, OffHostClassification::Unknown);
                }
                continue;
            };

            let Some(src) = src.filter(|&s| is_valid_port_host_source(s)) else {
                state.pending_off_host.remove(monitor_id);
                if let Some(display_id) = monitor.linked_display_id {
                    classification_by_display.insert(display_id, OffHostClassification::Unknown);
                }
                continue;
            };

            if src == local_port {
                state.pending_off_host.remove(monitor_id);
                state.manual_stay_on_source.remove(monitor_id);
                if let Some(display_id) = monitor.linked_display_id {
                    classification_by_display.insert(
                        display_id,
                        OffHostClassification::OnLocalHost { local_port },
                    );
                }
                if let Some(record) = state.auto_disconnected_record(monitor_id) {
                    try_reconnect(
                        monitor_id,
                        record,
                        OffHostReconnectReason::ReturnedToLocalHost,
                        state,
                        &mut working_displays,
                        &mut actions,
                        &mut next_delay_ms,
                        &mut perform_set_display_enabled,
                    );
                }
            } else if let Some(display_id) = monitor.linked_display_id {
                classification_by_display.insert(
                    display_id,
                    OffHostClassification::OnOtherHost {
                        local_port,
                        remote_source: src,
                    },
                );
                on_other_host_display_ids.insert(display_id);
            }
        }

        // Phase 1e: 15,000 ms OfflineSafetyTimeout escape hatch
        // Suppressed iff peer_confirmed_active_on_peer == true AND host has >= 1 other active
        // locally visible physical display (not on other host).
        for (monitor, record) in offline_auto_disconnected {
            let monitor_id = monitor.monitor_id.as_str();
            let offline_since = state
                .offline_since
                .get(monitor_id)
                .copied()
                .unwrap_or(now_ms);
            let has_other_local_visible_physical = working_displays.iter().any(|other| {
                other.display_id != record.display_id
                    && other.is_active
                    && other.is_physical
                    && !on_other_host_display_ids.contains(&other.display_id)
            });
            if monitor.peer_confirmed_active_on_peer && has_other_local_visible_physical {
                continue;
            }
            let offline_elapsed = now_ms.saturating_sub(offline_since).max(0);
            if offline_elapsed >= OFFLINE_SAFETY_TIMEOUT_MS {
                try_reconnect(
                    monitor_id,
                    record,
                    OffHostReconnectReason::OfflineSafetyTimeout,
                    state,
                    &mut working_displays,
                    &mut actions,
                    &mut next_delay_ms,
                    &mut perform_set_display_enabled,
                );
            } else {
                schedule_min_delay(
                    &mut next_delay_ms,
                    OFFLINE_SAFETY_TIMEOUT_MS - offline_elapsed,
                );
            }
        }

        // Phase 1f: Online Clamshell lid-close anti-headless recovery.
        // If 0 active non-managed physical displays AND 0 active visible managed physical displays
        // remain while physical displays are in `auto_disconnected`, immediately force-reconnect
        // the deterministic first auto-disconnected display.
        if !state.auto_disconnected.is_empty() {
            let auto_disconnected_display_ids: BTreeSet<u32> = state
                .auto_disconnected
                .values()
                .map(|r| r.display_id)
                .collect();
            let has_active_local_visible_physical = working_displays.iter().any(|d| {
                d.is_active
                    && d.is_physical
                    && !auto_disconnected_display_ids.contains(&d.display_id)
                    && !on_other_host_display_ids.contains(&d.display_id)
            });
            if !has_active_local_visible_physical {
                for (monitor_id, record) in ordered_auto_records(state) {
                    let actions_before = actions.len();
                    try_reconnect(
                        &monitor_id,
                        record,
                        OffHostReconnectReason::AntiHeadlessRecovery,
                        state,
                        &mut working_displays,
                        &mut actions,
                        &mut next_delay_ms,
                        &mut perform_set_display_enabled,
                    );
                    if actions.len() > actions_before || !state.is_auto_disconnected(&monitor_id) {
                        break;
                    }
                }
            }
        }

        // Phase 2: Soft-Disconnect planning (900 ms debounce + Dual Anti-Headless Guard)
        for monitor in &input.monitors {
            let monitor_id = monitor.monitor_id.as_str();
            if state.is_auto_disconnected(monitor_id) {
                state.pending_off_host.remove(monitor_id);
                continue;
            }
            let Some(display_id) = monitor.linked_display_id else {
                state.pending_off_host.remove(monitor_id);
                continue;
            };
            let display_active = working_displays
                .iter()
                .any(|d| d.display_id == display_id && d.is_active);
            if !display_active {
                state.pending_off_host.remove(monitor_id);
                continue;
            }
            let Some(OffHostClassification::OnOtherHost {
                local_port,
                remote_source,
            }) = classification_by_display.get(&display_id).copied()
            else {
                state.pending_off_host.remove(monitor_id);
                continue;
            };

            if state.manual_stay_on_source.get(monitor_id) == Some(&remote_source) {
                state.pending_off_host.remove(monitor_id);
                continue;
            }

            let window = match state.pending_off_host.get(monitor_id).copied() {
                Some(existing) if existing.source == remote_source => existing,
                _ => {
                    let created = PendingOffHostWindow {
                        source: remote_source,
                        since_ms: now_ms,
                    };
                    state.pending_off_host.insert(monitor_id.to_owned(), created);
                    created
                }
            };

            let elapsed = now_ms.saturating_sub(window.since_ms).max(0);
            if elapsed < DISCONNECT_DEBOUNCE_MS {
                schedule_min_delay(&mut next_delay_ms, DISCONNECT_DEBOUNCE_MS - elapsed);
                continue;
            }

            // Anti-headless guard 1: Clamshell / single-display protection
            if !Self::can_disable_physical_display(display_id, &working_displays) {
                continue;
            }

            // Anti-headless guard 2: Batch anti-headless — preserve >= 1 active physical display
            // NOT on another host and NOT soft-disconnected.
            let has_other_local_visible_physical = working_displays.iter().any(|other| {
                other.display_id != display_id
                    && other.is_active
                    && other.is_physical
                    && !on_other_host_display_ids.contains(&other.display_id)
            });
            if !has_other_local_visible_physical {
                continue;
            }

            if perform_set_display_enabled(display_id, false, &working_displays) {
                actions.push(OffHostDisconnectAction::Disconnect {
                    monitor_id: monitor_id.to_owned(),
                    display_id,
                    local_port,
                    remote_source,
                });
                state.pending_off_host.remove(monitor_id);
                state.auto_disconnected.insert(
                    monitor_id.to_owned(),
                    AutoDisconnectedRecord {
                        display_id,
                        local_port,
                        disconnected_at_ms: now_ms,
                    },
                );
                // Immediately reflect inactive state in working_displays for subsequent batch guards
                for d in &mut working_displays {
                    if d.display_id == display_id {
                        d.is_active = false;
                    }
                }
            }
        }

        OffHostDisconnectEvaluation {
            actions,
            next_wakeup_delay_ms: next_delay_ms,
        }
    }

    /// Explicitly reconnects all auto-disconnected displays prior to manual topology rebuild.
    pub fn reconnect_all_for_topology_rebuild(
        current_displays: &[SystemDisplayDescriptor],
        state: &mut OffHostDisconnectState,
    ) -> Vec<OffHostDisconnectAction> {
        state.pending_off_host.clear();
        let mut entries: Vec<(String, AutoDisconnectedRecord)> = state
            .auto_disconnected
            .iter()
            .map(|(k, &v)| (k.clone(), v))
            .collect();
        entries.sort_by(|a, b| {
            a.1.display_id
                .cmp(&b.1.display_id)
                .then_with(|| a.0.cmp(&b.0))
        });

        let _ = current_displays;
        let mut actions = Vec::with_capacity(entries.len());
        for (monitor_id, record) in entries {
            actions.push(OffHostDisconnectAction::Reconnect {
                monitor_id: monitor_id.clone(),
                display_id: record.display_id,
                reason: OffHostReconnectReason::TopologyRebuildRequested,
            });
            state.auto_disconnected.remove(&monitor_id);
            state.offline_since.remove(&monitor_id);
            state.retry_after_ms.remove(&monitor_id);
        }
        actions
    }

    /// Records a user's manual re-enable of `monitor_id` (optionally still viewing `remote_source`),
    /// removing it from `auto_disconnected` and pinning `manual_stay_on_source` so subsequent ticks
    /// do not re-disconnect it after 900 ms.
    pub fn note_user_manual_enable(
        state: &mut OffHostDisconnectState,
        monitor_id: &str,
        remote_source: Option<u16>,
    ) {
        state.note_user_manual_enable(monitor_id, remote_source, None);
    }

    /// Records a user's manual disable of `monitor_id`, removing it from `auto_disconnected`
    /// without marking it as policy-managed.
    pub fn note_user_manual_disable(state: &mut OffHostDisconnectState, monitor_id: &str) {
        state.note_user_manual_disable(monitor_id);
    }

    /// Feeds back an OS shell execution failure so state stays consistent and failed reconnects
    /// keep `RECONNECT_RETRY_INTERVAL_MS (250 ms)` retry scheduling.
    pub fn note_action_failed(
        state: &mut OffHostDisconnectState,
        monitor_id: &str,
        was_reconnect: bool,
        original_record: Option<AutoDisconnectedRecord>,
        now_ms: i64,
    ) {
        state.note_action_failed(monitor_id, was_reconnect, original_record, now_ms);
    }
}
