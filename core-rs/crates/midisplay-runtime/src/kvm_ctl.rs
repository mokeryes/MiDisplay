//! M5 Symmetric KVM Runtime Control (`kvm_ctl.rs`).
//!
//! Wraps `midisplay_synergy::kvm::SymmetricKvmEngine` inside `RuntimeInner`,
//! coordinates Phase 5 `AgentGate` `< 1 ms` preemption & sensitive-boundary agent-only sweeps,
//! decodes inbound `0x32 KvmInputBatch` & `"MDK1"` 1000 Hz mouse micro-frames, and exposes
//! 4-OS USB HID Page `0x07` keymap lookups.

use crate::agent_gate::{AgentGate, PreemptionAction};
use crate::synergy_ctl::host_os_kind_from_tag;
use crate::{KvmSnapshotSection, RuntimeError};
use midisplay_proto::{ActorId, HostId};
use midisplay_synergy::{
    hid_from_linux_evdev, hid_from_macos_keycode, hid_from_ohos_keycode,
    hid_from_windows_scancode, hid_from_windows_vk, is_self_injected, macos_keycode_from_hid,
    mapping_from_hid, HidUsage, HookDisposition, HostOsKind, InjectEvent, KvmInputBatch,
    KvmInputEventKind, KvmMouseButton, KvmOutboundEvent, KvmPoolMode, LocalHidEvent,
    LocalHidOutcome, Mdk1MicroFrame, RemoteKvmEvent, SymmetricKvmEngine, LOCAL_HID_FLAG_KEY_REPEAT,
    LOCAL_HID_FLAG_TOUCHPAD_SMOOTH, LOCAL_HID_KIND_KEY_DOWN, LOCAL_HID_KIND_KEY_UP,
    LOCAL_HID_KIND_MOUSE_BTN, LOCAL_HID_KIND_MOUSE_MOVE_ABS, LOCAL_HID_KIND_MOUSE_MOVE_REL,
    LOCAL_HID_KIND_WHEEL,
};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

/// Outcome of processing a single 1000 Hz local HID event through `CoreRuntime`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KvmLocalHidResult {
    pub disposition: HookDisposition,
    pub emergency_reclaim: bool,
    pub human_preemption: bool,
    pub inject_queue_grew: bool,
    pub snapshot_changed: bool,
    pub new_generation: u64,
    pub outbound_event: Option<KvmOutboundEvent>,
}

/// Decodes an FFI `host_os_kind: u8` (`0=MacOs, 1=Windows, 2=Linux, 3=Ohos`).
#[inline]
pub const fn host_os_kind_from_u8(raw: u8) -> Option<HostOsKind> {
    match raw {
        0 => Some(HostOsKind::MacOs),
        1 => Some(HostOsKind::Windows),
        2 => Some(HostOsKind::Linux),
        3 => Some(HostOsKind::Ohos),
        _ => None,
    }
}

/// JSON request for `md_kvm_hid_map_lookup_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "from", rename_all = "snake_case")]
pub enum HidMapLookupRequest {
    Hid { usage: u16 },
    Macos { keycode: u16 },
    WindowsVk { vk: u16 },
    WindowsScancode {
        scancode: u16,
        #[serde(default)]
        extended: bool,
    },
    LinuxEvdev { code: u16 },
    Ohos { keycode: i32 },
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct WindowsKeySpecJson {
    pub scancode: u16,
    pub extended: bool,
    pub vk: u16,
}

/// JSON response for `md_kvm_hid_map_lookup_json`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HidMapLookupResponse {
    pub found: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub hid_usage: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub name: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub macos_keycode: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub windows: Option<WindowsKeySpecJson>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub linux_evdev: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub ohos_keycode: Option<i32>,
}

/// Performs an `O(1)` 4-OS USB HID Page `0x07` lookup and formats the JSON response.
pub fn hid_map_lookup_json(req_json: &str) -> Result<String, RuntimeError> {
    let req: HidMapLookupRequest = serde_json::from_str(req_json)
        .map_err(|e| RuntimeError::InvalidArg(format!("invalid HID map lookup JSON: {e}")))?;

    let hid_opt = match req {
        HidMapLookupRequest::Hid { usage } => Some(HidUsage(usage)),
        HidMapLookupRequest::Macos { keycode } => hid_from_macos_keycode(keycode),
        HidMapLookupRequest::WindowsVk { vk } => hid_from_windows_vk(vk),
        HidMapLookupRequest::WindowsScancode { scancode, extended } => {
            hid_from_windows_scancode(scancode, extended)
        }
        HidMapLookupRequest::LinuxEvdev { code } => hid_from_linux_evdev(code),
        HidMapLookupRequest::Ohos { keycode } => hid_from_ohos_keycode(keycode),
    };

    let resp = match hid_opt.and_then(|u| mapping_from_hid(u).map(|m| (u, m))) {
        Some((u, m)) => HidMapLookupResponse {
            found: true,
            hid_usage: Some(m.hid_usage),
            name: Some(m.name.to_owned()),
            macos_keycode: m.macos_keycode.or_else(|| macos_keycode_from_hid(u)),
            windows: Some(WindowsKeySpecJson {
                scancode: m.windows.scancode,
                extended: m.windows.extended,
                vk: m.windows.vk,
            }),
            linux_evdev: Some(m.linux_evdev),
            ohos_keycode: Some(m.ohos_keycode),
        },
        None => HidMapLookupResponse {
            found: false,
            hid_usage: None,
            name: None,
            macos_keycode: None,
            windows: None,
            linux_evdev: None,
            ohos_keycode: None,
        },
    };

    serde_json::to_string(&resp).map_err(|e| RuntimeError::Proto(e.to_string()))
}

/// Runtime-owned M5 Symmetric KVM control state.
pub(crate) struct KvmControlState {
    local_host_id: HostId,
    pub engine: SymmetricKvmEngine,
    pub engine_v3_enabled: bool,
    peer_rtts_us: BTreeMap<HostId, u32>,
    agent_source_seq: u32,
}

impl KvmControlState {
    pub fn new(local_host_id: HostId, os_tag: &str) -> Self {
        let local_os = host_os_kind_from_tag(os_tag);
        Self {
            engine: SymmetricKvmEngine::new(local_host_id.clone(), local_os),
            local_host_id,
            engine_v3_enabled: true,
            peer_rtts_us: BTreeMap::new(),
            agent_source_seq: 0,
        }
    }

    /// Synchronizes `AgentGate`'s lease state into `SymmetricKvmEngine`.
    ///
    /// When `action` is `PreemptionAction::SweepAgentOnly`, sweeps ALL AI Agent keys and mouse
    /// buttons across every host (`sweep_all_ai_agents()` defense-in-depth, preserving human held
    /// modifiers like `Shift`) before installing any updated paused/awaiting lease.
    pub fn apply_agent_preemption_and_sync(
        &mut self,
        agent_gate: &AgentGate,
        action: &PreemptionAction,
    ) -> bool {
        let prev_len = self.engine.inject_queue_len();
        if matches!(action, PreemptionAction::SweepAgentOnly { .. }) {
            let _ = self.engine.sweep_all_ai_agents();
            self.engine.set_active_agent_lease(None);
        }
        self.engine
            .set_active_agent_lease(agent_gate.active_lease().cloned());
        self.engine.inject_queue_len() > prev_len
    }

    /// Hot-path local HID event dispatch with `"MIDS"` immunity, `3xEsc` reclaim, and `< 1 ms`
    /// human preemption over AI Agent leases.
    pub fn on_local_hid_event(
        &mut self,
        agent_gate: &mut AgentGate,
        event: &LocalHidEvent,
        now_unified_us: i64,
    ) -> (LocalHidOutcome, bool) {
        if !self.engine_v3_enabled || is_self_injected(event.flags) {
            return (
                LocalHidOutcome {
                    disposition: HookDisposition::PassThrough,
                    emergency_reclaim: false,
                    human_preemption: false,
                    outbound_event: None,
                },
                false,
            );
        }

        let prev_inject_len = self.engine.inject_queue_len();
        let outcome = self.engine.on_local_hid_event(event, now_unified_us);

        if outcome.emergency_reclaim {
            let _ = agent_gate.revoke_session("emergency_reclaim_3x_esc", event.host_mono_us);
            let _ = self.engine.sweep_all_ai_agents();
            self.engine
                .set_active_agent_lease(agent_gate.active_lease().cloned());
        } else if outcome.human_preemption {
            let _ = agent_gate.on_human_physical_event(
                event.host_mono_us,
                &format!("kind={};usage=0x{:02x}", event.kind, event.hid_usage.0),
            );
            let _ = self.engine.sweep_all_ai_agents();
            self.engine
                .set_active_agent_lease(agent_gate.active_lease().cloned());
        }

        let inject_queue_grew = self.engine.inject_queue_len() > prev_inject_len;
        (outcome, inject_queue_grew)
    }

    /// Submits a single AI Agent input event into `SymmetricKvmEngine` under `ActorKind::AiAgent`,
    /// gated strictly by `AgentGate::authorize_agent_input` (rejecting `lease_id == 0`).
    pub fn submit_agent_input(
        &mut self,
        agent_gate: &mut AgentGate,
        lease_id: u64,
        actor_short_id: u64,
        event: &LocalHidEvent,
        now_mono_us: i64,
        now_unified_us: i64,
    ) -> Result<bool, RuntimeError> {
        let effective_source = if lease_id != 0 {
            agent_gate
                .active_lease()
                .filter(|l| l.lease_id == lease_id)
                .map(|l| l.source_host_id.clone())
                .unwrap_or_else(|| self.local_host_id.clone())
        } else {
            self.local_host_id.clone()
        };
        self.submit_agent_input_from_host(
            agent_gate,
            &effective_source,
            lease_id,
            actor_short_id,
            event,
            now_mono_us,
            now_unified_us,
        )
    }

    /// Submits a single AI Agent input event attributed to an explicit authenticated `source_host`.
    #[allow(clippy::too_many_arguments)]
    pub fn submit_agent_input_from_host(
        &mut self,
        agent_gate: &mut AgentGate,
        source_host: &HostId,
        lease_id: u64,
        actor_short_id: u64,
        event: &LocalHidEvent,
        now_mono_us: i64,
        now_unified_us: i64,
    ) -> Result<bool, RuntimeError> {
        let (action_kind, target_desc) = describe_local_hid_for_audit(event);
        let (actor, authorized_source_host) = agent_gate.authorize_agent_input(
            source_host,
            lease_id,
            actor_short_id,
            action_kind,
            &target_desc,
            now_mono_us,
        )?;

        // Ensure engine holds the refreshed active lease so `on_remote_input_event` admits the actor.
        self.engine
            .set_active_agent_lease(agent_gate.active_lease().cloned());

        let seq = self.next_agent_seq();
        let remote_ev = local_hid_to_remote_kvm(event, now_unified_us, seq, actor)?;
        let prev_len = self.engine.inject_queue_len();
        self.engine
            .on_remote_input_event(&authorized_source_host, remote_ev, now_mono_us);
        Ok(self.engine.inject_queue_len() > prev_len)
    }

    /// Registers a remote peer host in `SymmetricKvmEngine`.
    pub fn register_peer(&mut self, host_id: HostId, os: HostOsKind) {
        self.engine.register_peer(host_id, os);
    }

    /// Unregisters a remote peer host, sweeping any keys it still held.
    /// Returns `true` if synthetic key-up events were pushed into the injection queue.
    pub fn unregister_peer(&mut self, host_id: &HostId) -> bool {
        self.peer_rtts_us.remove(host_id);
        let prev_len = self.engine.inject_queue_len();
        self.engine.unregister_peer(host_id);
        self.engine.inject_queue_len() > prev_len
    }

    /// Updates peer RTT / wired / loss metrics and advances adaptive polling tier.
    pub fn update_peer_rtt(
        &mut self,
        host_id: &HostId,
        rtt_us: u32,
        wired: bool,
        loss_permille: u16,
    ) {
        self.peer_rtts_us.insert(host_id.clone(), rtt_us);
        self.engine
            .update_rtt_us(host_id, i64::from(rtt_us), wired, loss_permille);
    }

    /// Minimum known peer RTT in microseconds (0 when no peers have reported RTT yet).
    pub fn min_peer_rtt_us(&self) -> i32 {
        self.peer_rtts_us
            .values()
            .copied()
            .min()
            .map(|v| v.min(i32::MAX as u32) as i32)
            .unwrap_or(0)
    }

    /// Decodes and ingests a `0x32 KvmInputBatch` binary frame from `source_host`.
    /// Returns `true` if new synthetic injection events were pushed.
    pub fn ingest_remote_batch(
        &mut self,
        agent_gate: &mut AgentGate,
        source_host: &HostId,
        bytes: &[u8],
        now_mono_us: i64,
        now_unified_us: i64,
    ) -> Result<bool, RuntimeError> {
        let batch = KvmInputBatch::decode(bytes).map_err(|e| RuntimeError::Proto(e.to_string()))?;
        self.engine.on_remote_heartbeat(source_host, now_mono_us);

        let actor = match batch.actor_id_short {
            Some(short_id) => {
                // P0-3: Wire 0x32 frames with FLAG_HAS_ACTOR_EXT MUST bind the authenticated
                // transport `source_host` to `lease.source_host_id` and match `actor_short_id`.
                let (authorized_actor, _) = agent_gate.authorize_remote_wire_agent_input(
                    source_host,
                    short_id,
                    "inject_input.remote_batch",
                    &format!("source={source_host};events={}", batch.events.len()),
                    now_mono_us,
                )?;
                self.engine
                    .set_active_agent_lease(agent_gate.active_lease().cloned());
                authorized_actor
            }
            None => ActorId::HUMAN,
        };

        let prev_len = self.engine.inject_queue_len();
        for (idx, ev) in batch.events.iter().enumerate() {
            let ts = batch
                .timing_trailer
                .as_ref()
                .map_or(now_unified_us, |t| t.event_unified_ts_us(idx));
            let seq = batch
                .timing_trailer
                .as_ref()
                .map_or(idx as u32, |t| t.event_source_seq(idx));

            // P1-1: Pass `buttons_mask: 0` on move events so `SymmetricKvmEngine` preserves its
            // authoritative persisted per-(HostId, ActorId) held button mask across multi-packet
            // `0x32` drags and AI button-hold preemption rollbacks.
            let remote_ev = match ev.kind {
                KvmInputEventKind::MouseMoveRel => RemoteKvmEvent::MouseMoveRel {
                    dx: ev.val_x,
                    dy: ev.val_y,
                    buttons_mask: 0,
                    unified_ts_us: ts,
                    source_seq: seq,
                    actor,
                },
                KvmInputEventKind::MouseMoveAbs | KvmInputEventKind::ControlWarp => {
                    RemoteKvmEvent::MouseMoveAbs {
                        x: ev.val_x,
                        y: ev.val_y,
                        buttons_mask: 0,
                        unified_ts_us: ts,
                        source_seq: seq,
                        actor,
                    }
                }
                KvmInputEventKind::MouseButton => {
                    let button =
                        KvmMouseButton::from_u16(ev.code).unwrap_or(KvmMouseButton::Left);
                    let is_down = ev.is_button_down();
                    let buttons_mask_after = if is_down { button.bit_mask() } else { 0 };
                    RemoteKvmEvent::MouseButton {
                        button,
                        is_down,
                        buttons_mask_after,
                        unified_ts_us: ts,
                        source_seq: seq,
                        actor,
                    }
                }
                KvmInputEventKind::MouseWheel => RemoteKvmEvent::MouseWheel {
                    dx: ev.val_x,
                    dy: ev.val_y,
                    is_continuous: ev.is_continuous_wheel(),
                    unified_ts_us: ts,
                    source_seq: seq,
                    actor,
                },
                KvmInputEventKind::Key => RemoteKvmEvent::Key {
                    hid_usage: HidUsage(ev.code),
                    is_down: ev.is_key_down(),
                    is_repeat: ev.is_key_repeat(),
                    unified_ts_us: ts,
                    source_seq: seq,
                    actor,
                },
                KvmInputEventKind::KeyUpSweep => RemoteKvmEvent::KeyUpSweep {
                    actor: if batch.actor_id_short.is_some() {
                        Some(actor)
                    } else {
                        None
                    },
                },
                KvmInputEventKind::CursorVisibility => continue,
            };

            self.engine
                .on_remote_input_event(source_host, remote_ev, now_mono_us);
        }

        Ok(self.engine.inject_queue_len() > prev_len)
    }

    /// Decodes and ingests a 34-byte UDP `"MDK1"` relative mouse micro-frame.
    /// Returns `true` if a new synthetic injection event was pushed.
    pub fn ingest_remote_mdk1(
        &mut self,
        source_host: &HostId,
        bytes: &[u8],
        now_mono_us: i64,
    ) -> Result<bool, RuntimeError> {
        let frame =
            Mdk1MicroFrame::decode(bytes).map_err(|e| RuntimeError::Proto(e.to_string()))?;
        let prev_len = self.engine.inject_queue_len();
        self.engine.on_remote_input_event(
            source_host,
            RemoteKvmEvent::MouseMoveRel {
                dx: frame.dx,
                dy: frame.dy,
                buttons_mask: frame.buttons_mask,
                unified_ts_us: frame.unified_ts_us,
                source_seq: frame.seq,
                actor: ActorId::HUMAN,
            },
            now_mono_us,
        );
        Ok(self.engine.inject_queue_len() > prev_len)
    }

    /// Periodic tick: expires idle motion leases, drains co-active key merge queue, runs 1,500 ms
    /// anti-stuck-key watchdog, expires timed-out AI Agent leases, and updates adaptive polling.
    /// Returns `true` if new synthetic injection events were pushed.
    pub fn tick(
        &mut self,
        agent_gate: &mut AgentGate,
        now_mono_us: i64,
        now_unified_us: i64,
    ) -> bool {
        let prev_len = self.engine.inject_queue_len();
        let exp = agent_gate.tick(now_mono_us);
        if matches!(exp, PreemptionAction::SweepAgentOnly { .. }) {
            let _ = self.engine.sweep_all_ai_agents();
            self.engine.set_active_agent_lease(None);
        }
        self.engine.tick(now_mono_us, now_unified_us);
        self.engine.inject_queue_len() > prev_len
    }

    /// Pops up to `out.len()` synthetic injection events (zero heap allocation).
    pub fn pop_inject_batch(&mut self, out: &mut [InjectEvent]) -> usize {
        self.engine.pop_inject_batch(out)
    }

    /// Projects current KVM engine state into `KvmSnapshotSection`.
    pub fn snapshot_section(&self) -> KvmSnapshotSection {
        let summary = self.engine.snapshot_summary();
        KvmSnapshotSection {
            pool_mode: summary.pool_mode as u8,
            polling_rate_hz: summary.polling_rate_hz,
            active_focus_host_id: summary.active_focus_host_id.as_str().to_owned(),
        }
    }

    fn next_agent_seq(&mut self) -> u32 {
        let s = self.agent_source_seq;
        self.agent_source_seq = self.agent_source_seq.wrapping_add(1);
        s
    }
}

fn describe_local_hid_for_audit(ev: &LocalHidEvent) -> (&'static str, String) {
    match ev.kind {
        LOCAL_HID_KIND_MOUSE_MOVE_ABS => (
            "inject_input.mouse_move_abs",
            format!("x={},y={}", ev.x, ev.y),
        ),
        LOCAL_HID_KIND_MOUSE_MOVE_REL => (
            "inject_input.mouse_move_rel",
            format!("dx={},dy={}", ev.dx, ev.dy),
        ),
        LOCAL_HID_KIND_MOUSE_BTN => (
            "inject_input.mouse_click",
            format!("btn={};down={}", ev.hid_usage.0, ev.x != 0),
        ),
        LOCAL_HID_KIND_WHEEL => (
            "inject_input.mouse_wheel",
            format!("x={},y={}", ev.x, ev.y),
        ),
        LOCAL_HID_KIND_KEY_DOWN => (
            "inject_input.key_down",
            format!("hid=0x{:02x}", ev.hid_usage.0),
        ),
        LOCAL_HID_KIND_KEY_UP => (
            "inject_input.key_up",
            format!("hid=0x{:02x}", ev.hid_usage.0),
        ),
        other => ("inject_input.unknown", format!("kind={other}")),
    }
}

fn local_hid_to_remote_kvm(
    ev: &LocalHidEvent,
    unified_ts_us: i64,
    source_seq: u32,
    actor: ActorId,
) -> Result<RemoteKvmEvent, RuntimeError> {
    match ev.kind {
        LOCAL_HID_KIND_MOUSE_MOVE_ABS => Ok(RemoteKvmEvent::MouseMoveAbs {
            x: ev.x,
            y: ev.y,
            buttons_mask: 0,
            unified_ts_us,
            source_seq,
            actor,
        }),
        LOCAL_HID_KIND_MOUSE_MOVE_REL => Ok(RemoteKvmEvent::MouseMoveRel {
            dx: ev.dx,
            dy: ev.dy,
            buttons_mask: 0,
            unified_ts_us,
            source_seq,
            actor,
        }),
        LOCAL_HID_KIND_MOUSE_BTN => {
            let button = KvmMouseButton::from_u16(ev.hid_usage.0).unwrap_or(KvmMouseButton::Left);
            let is_down = ev.x != 0;
            let mask = if is_down { button.bit_mask() } else { 0 };
            Ok(RemoteKvmEvent::MouseButton {
                button,
                is_down,
                buttons_mask_after: mask,
                unified_ts_us,
                source_seq,
                actor,
            })
        }
        LOCAL_HID_KIND_WHEEL => Ok(RemoteKvmEvent::MouseWheel {
            dx: ev.x,
            dy: ev.y,
            is_continuous: (ev.flags & LOCAL_HID_FLAG_TOUCHPAD_SMOOTH) != 0,
            unified_ts_us,
            source_seq,
            actor,
        }),
        LOCAL_HID_KIND_KEY_DOWN | LOCAL_HID_KIND_KEY_UP => Ok(RemoteKvmEvent::Key {
            hid_usage: ev.hid_usage,
            is_down: ev.kind == LOCAL_HID_KIND_KEY_DOWN,
            is_repeat: (ev.flags & LOCAL_HID_FLAG_KEY_REPEAT) != 0,
            unified_ts_us,
            source_seq,
            actor,
        }),
        other => Err(RuntimeError::InvalidArg(format!(
            "unsupported HID event kind {other}"
        ))),
    }
}

/// Convenience helper for setting pool mode from `KvmControlState`.
pub(crate) fn set_pool_mode_helper(
    kvm: &mut KvmControlState,
    mode: KvmPoolMode,
    now_mono_us: i64,
) -> bool {
    let prev_len = kvm.engine.inject_queue_len();
    kvm.engine.set_pool_mode(mode, now_mono_us);
    kvm.engine.inject_queue_len() > prev_len
}
