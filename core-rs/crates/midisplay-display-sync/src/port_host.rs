//! M4 `PortHostSync` (45 s monotonic uptime leases, BLE/ADB wire codecs)
//! and Choice-B Sticky Port Attribution Engine.

use midisplay_proto::MonitorLeaseHostId;
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

/// `Settings.Global` key used by ADB `PortHostSync`.
pub const PORT_HOST_SETTINGS_KEY: &str = "midisplay_port_hosts";
/// Lease renewal cadence in seconds.
pub const RENEW_INTERVAL_SEC: u64 = 9;
/// Lease time-to-live in monotonic monitor uptime seconds.
pub const LEASE_TTL_SEC: u64 = 45;
/// All smart monitor physical port codes (`HDMI1=23, HDMI2=24, DP=29, USB-C=30`).
pub const ALL_SMART_MONITOR_PORTS: [u16; 4] = [23, 24, 29, 30];
/// Default supported physical ports (excluding phantom USB-C 30 on Redmi G Pro 27U).
pub const DEFAULT_SUPPORTED_PORTS: [u16; 3] = [23, 24, 29];
/// Ports detectable via `dumpsys tv_input` hotplug probe (`30` has no independent probe).
pub const DETECTABLE_PORTS: [u16; 3] = [23, 24, 29];
/// Sentinel value stored in `Settings.Global` when no leases are active.
pub const PORT_HOST_NONE_VALUE: &str = "none";

/// `dumpsys tv_input` input ID markers mapped to physical smart monitor ports.
pub const TV_INPUT_PORT_MARKERS: [(&str, u16); 3] = [
    ("HDMIInputService/HW5", 23),
    ("HDMIInputService/HW6", 24),
    ("DpInputService/HW9", 29),
];

/// Shell-implemented smart monitor BLE/ADB port-host lease backend.
pub trait PortLeaseBackend: Send {
    fn claim_port(&mut self, port_code: u16, lease_id: &MonitorLeaseHostId) -> Result<(), String>;
}

/// Host operating system tag carried in BLE/ADB `PORT_HOST` leases.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ConnectedHostOs {
    Mac,
    Win,
    Linux,
    Ohos,
}

impl ConnectedHostOs {
    #[inline]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Mac => "mac",
            Self::Win => "win",
            Self::Linux => "linux",
            Self::Ohos => "ohos",
        }
    }

    pub fn parse(raw: &str) -> Option<Self> {
        match raw {
            "mac" => Some(Self::Mac),
            "win" => Some(Self::Win),
            "linux" => Some(Self::Linux),
            "ohos" => Some(Self::Ohos),
            _ => None,
        }
    }
}

impl fmt::Display for ConnectedHostOs {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

/// Physical video transport family reported by the host GPU/OS.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum DisplayTransportFamily {
    Hdmi,
    Dp,
}

/// Physical video cable connection state between this host and a smart monitor.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum LinkedTransport {
    /// Not connected to this host via video cable.
    Disconnected,
    /// Physically connected, with optional known transport family.
    Connected(Option<DisplayTransportFamily>),
}

/// Errors returned while formatting or parsing `PORT_HOST` commands.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PortHostError {
    InvalidPort(u16),
    InvalidHostToken,
    InvalidCommandFormat,
    UnknownOs,
}

impl fmt::Display for PortHostError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidPort(p) => write!(f, "invalid smart monitor port code: {p}"),
            Self::InvalidHostToken => write!(f, "invalid PORT_HOST host token"),
            Self::InvalidCommandFormat => write!(f, "invalid PORT_HOST command format"),
            Self::UnknownOs => write!(f, "unknown host OS token in PORT_HOST command"),
        }
    }
}

impl std::error::Error for PortHostError {}

/// Returns `true` if `port` is a valid smart monitor physical port in `{23, 24, 29, 30}`.
#[inline]
pub const fn is_valid_port_host_source(port: u16) -> bool {
    matches!(port, 23 | 24 | 29 | 30)
}

/// Validates a `PORT_HOST` host token (`^[0-9A-Z_-]{4,16}$`, aligned with Android `PortHostRegistry`).
pub fn is_valid_host_token(token: &str) -> bool {
    let bytes = token.as_bytes();
    (4..=16).contains(&bytes.len())
        && bytes
            .iter()
            .all(|&b| b.is_ascii_digit() || b.is_ascii_uppercase() || b == b'_' || b == b'-')
}

/// BLE `PORT_HOST` wire command.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum BlePortHostCommand {
    Claim {
        source: u16,
        os: ConnectedHostOs,
        host_id: String,
    },
    Clear {
        /// `0` clears all ports owned by `host_id`, or a specific port in `{23, 24, 29, 30}`.
        source: u16,
        host_id: String,
    },
}

impl BlePortHostCommand {
    /// Formats as `"PORT_HOST <source> <os> <hostId>"` or `"PORT_HOST <source|0> clear <hostId>"`.
    pub fn format(&self) -> Result<String, PortHostError> {
        match self {
            Self::Claim {
                source,
                os,
                host_id,
            } => {
                if !is_valid_port_host_source(*source) {
                    return Err(PortHostError::InvalidPort(*source));
                }
                if !is_valid_host_token(host_id) {
                    return Err(PortHostError::InvalidHostToken);
                }
                Ok(format!("PORT_HOST {source} {} {host_id}", os.as_str()))
            }
            Self::Clear { source, host_id } => {
                if *source != 0 && !is_valid_port_host_source(*source) {
                    return Err(PortHostError::InvalidPort(*source));
                }
                if !is_valid_host_token(host_id) {
                    return Err(PortHostError::InvalidHostToken);
                }
                Ok(format!("PORT_HOST {source} clear {host_id}"))
            }
        }
    }

    /// Parses a BLE `PORT_HOST` command line.
    pub fn parse(line: &str) -> Result<Self, PortHostError> {
        let tokens: Vec<&str> = line.split_whitespace().collect();
        if tokens.len() != 4 || tokens[0] != "PORT_HOST" {
            return Err(PortHostError::InvalidCommandFormat);
        }
        let source: u16 = tokens[1]
            .parse()
            .map_err(|_| PortHostError::InvalidCommandFormat)?;
        let host_id = tokens[3];
        if !is_valid_host_token(host_id) {
            return Err(PortHostError::InvalidHostToken);
        }
        if tokens[2] == "clear" {
            if source != 0 && !is_valid_port_host_source(source) {
                return Err(PortHostError::InvalidPort(source));
            }
            Ok(Self::Clear {
                source,
                host_id: host_id.to_owned(),
            })
        } else {
            if !is_valid_port_host_source(source) {
                return Err(PortHostError::InvalidPort(source));
            }
            let os = ConnectedHostOs::parse(tokens[2]).ok_or(PortHostError::UnknownOs)?;
            Ok(Self::Claim {
                source,
                os,
                host_id: host_id.to_owned(),
            })
        }
    }
}

/// Single smart monitor port -> host lease entry.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PortHostLease {
    pub port: u16,
    pub os: ConnectedHostOs,
    /// Present on ADB & v2+ BLE responses; `None` on legacy BLE `STATE.ports`.
    pub host_id: Option<String>,
    /// Monitor `/proc/uptime` integer seconds (`None` on BLE path where monitor enforces TTL).
    pub uptime_sec: Option<u64>,
}

/// Snapshot obtained from a single ADB probe (`uptime` + `midisplay_port_hosts` + `tv_input`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortHostAdbSnapshot {
    pub uptime_sec: Option<u64>,
    pub raw_leases: Vec<PortHostLease>,
    pub plugged_ports: Option<BTreeSet<u16>>,
}

impl PortHostAdbSnapshot {
    /// Returns leases filtered by unplug status and `45 s` monotonic uptime TTL.
    pub fn active_leases(&self) -> Vec<PortHostLease> {
        PortHostSync::active_leases(
            &self.raw_leases,
            self.uptime_sec,
            self.plugged_ports.as_ref(),
        )
    }
}

/// Pure Sans-IO `PortHostSync` codec, TTL filter, and lease table mutator.
pub struct PortHostSync;

impl PortHostSync {
    /// Parses `Settings.Global` `midisplay_port_hosts` (`<port>:<os>:<hostId>:<uptimeSec>,...` or `"none"`).
    /// Malformed entries are skipped individually.
    pub fn parse_adb_leases(raw: &str) -> Vec<PortHostLease> {
        let trimmed = raw.trim();
        if trimmed.is_empty() || trimmed == PORT_HOST_NONE_VALUE || trimmed == "null" {
            return Vec::new();
        }
        let mut result = Vec::new();
        for entry in trimmed.split(',') {
            let parts: Vec<&str> = entry.trim().split(':').collect();
            if parts.len() != 4 {
                continue;
            }
            let Ok(port) = parts[0].parse::<u16>() else {
                continue;
            };
            if !is_valid_port_host_source(port) {
                continue;
            }
            let Some(os) = ConnectedHostOs::parse(parts[1]) else {
                continue;
            };
            if !is_valid_host_token(parts[2]) {
                continue;
            }
            let Ok(ts) = parts[3].parse::<u64>() else {
                continue;
            };
            result.push(PortHostLease {
                port,
                os,
                host_id: Some(parts[2].to_owned()),
                uptime_sec: Some(ts),
            });
        }
        result
    }

    /// Serializes leases for `Settings.Global` `midisplay_port_hosts` (sorted by port ascending,
    /// last entry per port wins, empty -> `"none"`).
    pub fn encode_adb_leases(leases: &[PortHostLease]) -> String {
        let mut by_port: BTreeMap<u16, &PortHostLease> = BTreeMap::new();
        for lease in leases {
            if !is_valid_port_host_source(lease.port) {
                continue;
            }
            let Some(ref host_id) = lease.host_id else {
                continue;
            };
            if !is_valid_host_token(host_id) || lease.uptime_sec.is_none() {
                continue;
            }
            by_port.insert(lease.port, lease);
        }
        if by_port.is_empty() {
            return PORT_HOST_NONE_VALUE.to_owned();
        }
        by_port
            .into_values()
            .filter_map(|lease| {
                let host_id = lease.host_id.as_deref()?;
                let ts = lease.uptime_sec?;
                Some(format!("{}:{}:{}:{}", lease.port, lease.os.as_str(), host_id, ts))
            })
            .collect::<Vec<_>>()
            .join(",")
    }

    /// Formats the `settings put global midisplay_port_hosts ...` ADB command.
    pub fn format_adb_put_command(leases: &[PortHostLease]) -> String {
        format!(
            "settings put global {PORT_HOST_SETTINGS_KEY} {}",
            Self::encode_adb_leases(leases)
        )
    }

    /// Parses the first field of `/proc/uptime` (e.g. `"18425.37 66000.12"` -> `Some(18425)`).
    pub fn parse_uptime_seconds(line: &str) -> Option<u64> {
        let fields: Vec<&str> = line.split_whitespace().collect();
        if fields.len() < 2 {
            return None;
        }
        if !fields
            .iter()
            .all(|f| f.parse::<f64>().is_ok_and(|v| v.is_finite() && v >= 0.0))
        {
            return None;
        }
        let val = fields[0].parse::<f64>().ok()?;
        Some(val.trunc() as u64)
    }

    /// Parses `dumpsys tv_input` lines into the set of still-plugged ports.
    /// `state: 0` = connected; any other state = disconnected; port 30 is never removed.
    pub fn parse_plugged_ports_from_tv_input(lines: &[&str]) -> Option<BTreeSet<u16>> {
        let mut connected_by_port: BTreeMap<u16, bool> = BTreeMap::new();
        for line in lines {
            let Some((_, port)) = TV_INPUT_PORT_MARKERS
                .iter()
                .find(|(marker, _)| line.contains(*marker))
            else {
                continue;
            };
            let Some(state) = parse_tv_input_state(line) else {
                continue;
            };
            let entry = connected_by_port.entry(*port).or_insert(false);
            *entry = *entry || (state == 0);
        }
        if connected_by_port.is_empty() {
            return None;
        }
        let mut plugged: BTreeSet<u16> = ALL_SMART_MONITOR_PORTS.into_iter().collect();
        for (port, connected) in connected_by_port {
            if !connected {
                plugged.remove(&port);
            }
        }
        Some(plugged)
    }

    /// Parses the combined ADB probe output (`cat /proc/uptime; settings get ...; dumpsys tv_input`).
    pub fn parse_adb_probe_output(output: &str) -> PortHostAdbSnapshot {
        let cleaned = output.replace('\r', "");
        let lines: Vec<&str> = cleaned
            .lines()
            .map(str::trim)
            .filter(|l| !l.is_empty())
            .collect();

        let mut uptime_sec = None;
        let mut uptime_idx = None;
        for (idx, line) in lines.iter().enumerate() {
            if let Some(parsed) = Self::parse_uptime_seconds(line) {
                uptime_sec = Some(parsed);
                uptime_idx = Some(idx);
                break;
            }
        }

        let tv_lines: Vec<&str> = lines
            .iter()
            .copied()
            .filter(|line| {
                TV_INPUT_PORT_MARKERS
                    .iter()
                    .any(|(marker, _)| line.contains(*marker))
            })
            .collect();

        let start = uptime_idx.map_or(0, |i| i + 1);
        let lease_raw = lines[start..]
            .iter()
            .copied()
            .find(|line| !tv_lines.contains(line));

        PortHostAdbSnapshot {
            uptime_sec,
            raw_leases: lease_raw.map_or_else(Vec::new, Self::parse_adb_leases),
            plugged_ports: Self::parse_plugged_ports_from_tv_input(&tv_lines),
        }
    }

    /// Filters leases, rejecting:
    /// - unplugged detectable ports (`23`, `24`, `29`),
    /// - expired or future-skewed timestamps outside `now_uptime >= ts && now_uptime - ts <= 45`.
    pub fn active_leases(
        leases: &[PortHostLease],
        now_uptime_sec: Option<u64>,
        plugged_ports: Option<&BTreeSet<u16>>,
    ) -> Vec<PortHostLease> {
        leases
            .iter()
            .filter(|lease| {
                if DETECTABLE_PORTS.contains(&lease.port) {
                    if let Some(plugged) = plugged_ports {
                        if !plugged.contains(&lease.port) {
                            return false;
                        }
                    }
                }
                if let (Some(now), Some(ts)) = (now_uptime_sec, lease.uptime_sec) {
                    if now < ts || (now - ts) > LEASE_TTL_SEC {
                        return false;
                    }
                }
                true
            })
            .cloned()
            .collect()
    }

    /// Writes or renews this host's lease on `source`, replacing any stale lease on `source`
    /// or held by `host_id` on another port.
    pub fn claiming(
        existing: &[PortHostLease],
        source: u16,
        os: ConnectedHostOs,
        host_id: &str,
        now_uptime_sec: u64,
        plugged_ports: Option<&BTreeSet<u16>>,
    ) -> Vec<PortHostLease> {
        if !is_valid_port_host_source(source) || !is_valid_host_token(host_id) {
            return Self::active_leases(existing, Some(now_uptime_sec), plugged_ports);
        }
        let mut next: Vec<PortHostLease> =
            Self::active_leases(existing, Some(now_uptime_sec), plugged_ports)
                .into_iter()
                .filter(|l| l.port != source && l.host_id.as_deref() != Some(host_id))
                .collect();
        next.push(PortHostLease {
            port: source,
            os,
            host_id: Some(host_id.to_owned()),
            uptime_sec: Some(now_uptime_sec),
        });
        next.sort_by_key(|l| l.port);
        next
    }

    /// Clears this host's lease (`source == 0` clears all ports owned by `host_id`; otherwise only `source`).
    pub fn clearing(
        existing: &[PortHostLease],
        source: u16,
        host_id: &str,
        now_uptime_sec: Option<u64>,
        plugged_ports: Option<&BTreeSet<u16>>,
    ) -> Vec<PortHostLease> {
        Self::active_leases(existing, now_uptime_sec, plugged_ports)
            .into_iter()
            .filter(|l| {
                if l.host_id.as_deref() != Some(host_id) {
                    return true;
                }
                source != 0 && l.port != source
            })
            .collect()
    }

    /// Converts leases to a UI `port -> ConnectedHostOs` map.
    pub fn host_map(leases: &[PortHostLease]) -> BTreeMap<u16, ConnectedHostOs> {
        let mut map = BTreeMap::new();
        for lease in leases {
            map.insert(lease.port, lease.os);
        }
        map
    }

    /// Returns `true` when it is time to renew the `45 s` lease (`>= 9 s` since last claim, or first claim).
    #[inline]
    pub fn should_renew(last_claimed_uptime_sec: Option<u64>, now_uptime_sec: u64) -> bool {
        match last_claimed_uptime_sec {
            None => true,
            Some(last) => now_uptime_sec < last || (now_uptime_sec - last) >= RENEW_INTERVAL_SEC,
        }
    }
}

fn parse_tv_input_state(line: &str) -> Option<i32> {
    let idx = line.find("state:")?;
    let rest = line[idx + "state:".len()..].trim_start();
    let mut end = 0;
    for (i, ch) in rest.char_indices() {
        if ch.is_ascii_digit() || (i == 0 && ch == '-') {
            end = i + ch.len_utf8();
        } else {
            break;
        }
    }
    if end == 0 {
        return None;
    }
    rest[..end].parse::<i32>().ok()
}

// ---------------------------------------------------------------------------
// Choice-B Sticky Port Attribution Engine (PortHostSync.swift parity)
// ---------------------------------------------------------------------------

/// Input to `PortHostAttributionEngine::evaluate`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortHostAttributionInput {
    pub local_host_id: String,
    pub local_os: ConnectedHostOs,
    pub linked_transport: LinkedTransport,
    pub current_source: Option<u16>,
    pub locked_local_port: Option<u16>,
    pub raw_leases: Vec<PortHostLease>,
    pub plugged_ports: Option<BTreeSet<u16>>,
    pub supported_ports: Option<BTreeSet<u16>>,
    pub allow_dp_to_hdmi_fallback: bool,
}

/// Output action emitted by `PortHostAttributionEngine`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PortHostAttributionAction {
    None,
    Claim { source: u16 },
    Clear,
}

/// Output of `PortHostAttributionEngine::evaluate`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortHostAttributionOutput {
    pub locked_local_port: Option<u16>,
    pub action: PortHostAttributionAction,
    pub lock_changed: bool,
    pub port_hosts: BTreeMap<u16, ConnectedHostOs>,
}

/// Pure Choice-B sticky port attribution state machine.
pub struct PortHostAttributionEngine;

impl PortHostAttributionEngine {
    /// Returns ordered candidate physical ports for a GPU transport family.
    pub fn candidate_ports(family: Option<DisplayTransportFamily>) -> &'static [u16] {
        match family {
            Some(DisplayTransportFamily::Hdmi) => &[23, 24],
            Some(DisplayTransportFamily::Dp) => &[29, 30],
            None => &[23, 24, 29, 30],
        }
    }

    /// Computes detectable ports known to be unplugged (`{23, 24, 29} \ plugged`).
    pub fn unplugged_ports(plugged: Option<&BTreeSet<u16>>) -> BTreeSet<u16> {
        let Some(plugged) = plugged else {
            return BTreeSet::new();
        };
        DETECTABLE_PORTS
            .into_iter()
            .filter(|p| !plugged.contains(p))
            .collect()
    }

    /// Evaluates Choice-B sticky attribution rules:
    /// - Rule 1: disconnected -> clear lock.
    /// - Rule 2: already locked to `P` -> stay sticky if `P` in strict candidates & not unplugged,
    ///   or valid DP-to-HDMI adapter fallback not unplugged & not occupied by another host.
    /// - Rule 3: unlocked -> filter unplugged & other-host leases; lock `current_source` if in
    ///   remaining candidates, else single remaining candidate, else `None`.
    pub fn evaluate(input: &PortHostAttributionInput) -> PortHostAttributionOutput {
        let all_valid: BTreeSet<u16> = ALL_SMART_MONITOR_PORTS.into_iter().collect();
        let effective_supported: BTreeSet<u16> = match &input.supported_ports {
            Some(explicit) => {
                let valid: BTreeSet<u16> = explicit.intersection(&all_valid).copied().collect();
                if valid.is_empty() {
                    DEFAULT_SUPPORTED_PORTS.into_iter().collect()
                } else {
                    valid
                }
            }
            None => all_valid,
        };

        let remote_leases: Vec<PortHostLease> = input
            .raw_leases
            .iter()
            .filter(|l| l.host_id.as_deref() != Some(input.local_host_id.as_str()))
            .cloned()
            .collect();

        // Leases definitely belonging to another host:
        // compare host_id when present; fall back to os != local_os for legacy BLE without host_id.
        let other_host_occupied: BTreeSet<u16> = input
            .raw_leases
            .iter()
            .filter(|lease| match &lease.host_id {
                Some(hid) => hid != &input.local_host_id,
                None => lease.os != input.local_os,
            })
            .map(|l| l.port)
            .collect();

        let own_raw_lease = input
            .raw_leases
            .iter()
            .any(|l| l.host_id.as_deref() == Some(input.local_host_id.as_str()));

        // Rule 1: Not physically connected to this host
        let LinkedTransport::Connected(family) = input.linked_transport else {
            let mut hosts = PortHostSync::host_map(&remote_leases);
            if let Some(held) = input.locked_local_port {
                if remote_leases
                    .iter()
                    .find(|l| l.port == held)
                    .is_some_and(|l| l.host_id.is_none())
                {
                    hosts.remove(&held);
                }
            }
            let had_lease = input.locked_local_port.is_some() || own_raw_lease;
            return PortHostAttributionOutput {
                locked_local_port: None,
                action: if had_lease {
                    PortHostAttributionAction::Clear
                } else {
                    PortHostAttributionAction::None
                },
                lock_changed: input.locked_local_port.is_some(),
                port_hosts: hosts,
            };
        };

        let unplugged = Self::unplugged_ports(input.plugged_ports.as_ref());
        let strict_candidates: Vec<u16> = Self::candidate_ports(family)
            .iter()
            .copied()
            .filter(|p| effective_supported.contains(p))
            .collect();
        let strict_remaining: Vec<u16> = strict_candidates
            .iter()
            .copied()
            .filter(|p| !unplugged.contains(p) && !other_host_occupied.contains(p))
            .collect();

        let is_dp_adapter_eligible =
            family == Some(DisplayTransportFamily::Dp) && input.allow_dp_to_hdmi_fallback;
        let fallback_hdmi_candidates: Vec<u16> = if is_dp_adapter_eligible {
            Self::candidate_ports(Some(DisplayTransportFamily::Hdmi))
                .iter()
                .copied()
                .filter(|p| effective_supported.contains(p))
                .collect()
        } else {
            Vec::new()
        };
        let fallback_hdmi_remaining: Vec<u16> = fallback_hdmi_candidates
            .iter()
            .copied()
            .filter(|p| !unplugged.contains(p) && !other_host_occupied.contains(p))
            .collect();

        // Rule 2: Already locked to P -> stay sticky if still valid
        if let Some(locked) = input.locked_local_port {
            let valid_strict = strict_candidates.contains(&locked) && !unplugged.contains(&locked);
            let valid_adapter_fallback = is_dp_adapter_eligible
                && fallback_hdmi_candidates.contains(&locked)
                && !unplugged.contains(&locked)
                && !other_host_occupied.contains(&locked);
            if valid_strict || valid_adapter_fallback {
                let filtered_remote: Vec<PortHostLease> = remote_leases
                    .iter()
                    .filter(|l| l.port != locked)
                    .cloned()
                    .collect();
                let mut hosts = PortHostSync::host_map(&filtered_remote);
                hosts.insert(locked, input.local_os);
                return PortHostAttributionOutput {
                    locked_local_port: Some(locked),
                    action: PortHostAttributionAction::Claim { source: locked },
                    lock_changed: false,
                    port_hosts: hosts,
                };
            }
        }

        // Rule 3: Unlocked (or previous lock invalidated)
        let remaining: &[u16] = if !strict_remaining.is_empty() {
            &strict_remaining
        } else if is_dp_adapter_eligible {
            &fallback_hdmi_remaining
        } else {
            &[]
        };

        let new_lock = if let Some(current) = input.current_source {
            if remaining.contains(&current) {
                Some(current)
            } else if remaining.len() == 1 {
                Some(remaining[0])
            } else {
                None
            }
        } else if remaining.len() == 1 {
            Some(remaining[0])
        } else {
            None
        };

        if let Some(lock_port) = new_lock {
            let filtered_remote: Vec<PortHostLease> = remote_leases
                .iter()
                .filter(|l| l.port != lock_port)
                .cloned()
                .collect();
            let mut hosts = PortHostSync::host_map(&filtered_remote);
            hosts.insert(lock_port, input.local_os);
            return PortHostAttributionOutput {
                locked_local_port: Some(lock_port),
                action: PortHostAttributionAction::Claim { source: lock_port },
                lock_changed: Some(lock_port) != input.locked_local_port,
                port_hosts: hosts,
            };
        }

        let had_stale_lock = input.locked_local_port.is_some();
        PortHostAttributionOutput {
            locked_local_port: None,
            action: if had_stale_lock || own_raw_lease {
                PortHostAttributionAction::Clear
            } else {
                PortHostAttributionAction::None
            },
            lock_changed: had_stale_lock,
            port_hosts: PortHostSync::host_map(&remote_leases),
        }
    }
}
