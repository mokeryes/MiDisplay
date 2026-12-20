//! M5 `SymmetricKvmEngine` — Zero-Heap-Jitter 1000 Hz Sans-IO Hot Path
//! (RUST_CORE_SPEC §6.3, §7.2, §9.1).

use crate::kvm::arbitration::{
    HostPriorityRank, MotionDecision, MotionLeaseArbiter, SymmetricArbitrationKey,
};
use crate::kvm::escape::{
    is_human_preemption_trigger, is_self_injected, EmergencyEscapeDetector,
    LOCAL_HID_FLAG_KEY_REPEAT, LOCAL_HID_FLAG_TOUCHPAD_SMOOTH, LOCAL_HID_KIND_KEY_DOWN,
    LOCAL_HID_KIND_KEY_UP, LOCAL_HID_KIND_MOUSE_BTN, LOCAL_HID_KIND_MOUSE_MOVE_ABS,
    LOCAL_HID_KIND_MOUSE_MOVE_REL, LOCAL_HID_KIND_WHEEL,
};
use crate::kvm::keyboard::{
    map_peer_modifier_usage, KeyMergeEntry, KeyMergeOutcome, KeySourceId, ModifierMapMode,
    PerSourceKeyTracker, UnifiedKeyMergeQueue, INJECT_KIND_KEY_HID,
};
use crate::kvm::polling::{AdaptivePollingController, MouseMotionCoalescer, WheelCoalescer};
use crate::kvm::protocol::{
    KvmInputEvent, KvmMouseButton, PooledLedger, MD_SELF_INJECTED_MAGIC,
};
use crate::{AgentControlLease, HidUsage, HostOsKind, InjectEvent, KvmPoolMode};
use midisplay_proto::{ActorId, ActorKind, AgentSessionState, HostId};
use std::collections::VecDeque;

/// Pre-allocated capacity of the synthetic injection ring buffer (`512` slots, zero alloc on 1000 Hz steady state).
pub const INJECT_QUEUE_INITIAL_CAPACITY: usize = 512;

/// Hard maximum capacity of the synthetic injection ring buffer (`1024` slots).
pub const INJECT_QUEUE_HARD_CAP: usize = 1024;

/// Default unified-clock tie-break tolerance step (`ε_step = 1_000 µs`).
pub const DEFAULT_EPSILON_STEP_US: i64 = 1_000;

/// InjectEvent `kind` discriminants matching `MdInjectEvent` (RUST_CORE_SPEC §7.1).
pub const INJECT_KIND_MOVE_REL: u8 = 1;
pub const INJECT_KIND_MOVE_ABS_WARP: u8 = 2;
pub const INJECT_KIND_MOUSE_BTN: u8 = 3;
pub const INJECT_KIND_WHEEL: u8 = 4;
pub const INJECT_KIND_KEY_UP_SWEEP: u8 = 6;
pub const INJECT_KIND_CURSOR_VIS: u8 = 7;

/// Local physical HID event entering `SymmetricKvmEngine::on_local_hid_event`
/// (mirrors C ABI `MdLocalHidEvent`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct LocalHidEvent {
    pub kind: u8,
    pub actor_kind: ActorKind,
    pub hid_usage: HidUsage,
    pub x: i32,
    pub y: i32,
    pub dx: i32,
    pub dy: i32,
    pub flags: u32,
    pub host_mono_us: i64,
}

impl LocalHidEvent {
    /// For `LOCAL_HID_KIND_MOUSE_BTN`, `x != 0` denotes button-down (`param` convention matching FFI).
    #[inline]
    pub const fn is_button_down(&self) -> bool {
        self.x != 0
    }

    #[inline]
    pub const fn is_key_repeat(&self) -> bool {
        (self.flags & LOCAL_HID_FLAG_KEY_REPEAT) != 0
    }

    #[inline]
    pub const fn is_touchpad_smooth(&self) -> bool {
        (self.flags & LOCAL_HID_FLAG_TOUCHPAD_SMOOTH) != 0
    }
}

/// Disposition returned synchronously to the OS HID capture hook.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HookDisposition {
    /// Allow the OS to process this physical event natively.
    PassThrough,
    /// Swallow this event in the hook (e.g. forwarded to remote host or non-holder mouse suppressed).
    Swallow,
    /// Event was transformed (e.g. modifier remapped or redirected) by the KVM engine.
    Transform,
}

/// Outbound wire action emitted by `on_local_hid_event` for the runtime transport to transmit.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum KvmOutboundEvent {
    /// Forward a single KVM input event to the active remote focus host.
    InputEvent {
        target_host_id: HostId,
        event: KvmInputEvent,
        unified_ts_us: i64,
        source_seq: u32,
        motion_lease_claim: bool,
        lease_start_unified_ts_us: i64,
    },
    /// Broadcast a global `0x33 KvmKeyUpSweep` (e.g. on `3×Esc` emergency reclaim).
    KeyUpSweep { reason: String },
    /// Notify peer/coordinator that an AI Agent lease was preempted by local human input.
    AgentPreempted { lease_id: u64, actor_id_short: u64 },
}

/// Result of processing a single local physical HID event.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LocalHidOutcome {
    pub disposition: HookDisposition,
    pub emergency_reclaim: bool,
    pub human_preemption: bool,
    pub outbound_event: Option<KvmOutboundEvent>,
}

/// Inbound remote KVM event fed into `SymmetricKvmEngine::on_remote_input_event`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RemoteKvmEvent {
    MouseMoveRel {
        dx: i32,
        dy: i32,
        buttons_mask: u8,
        unified_ts_us: i64,
        source_seq: u32,
        actor: ActorId,
    },
    MouseMoveAbs {
        x: i32,
        y: i32,
        buttons_mask: u8,
        unified_ts_us: i64,
        source_seq: u32,
        actor: ActorId,
    },
    MouseButton {
        button: KvmMouseButton,
        is_down: bool,
        buttons_mask_after: u8,
        unified_ts_us: i64,
        source_seq: u32,
        actor: ActorId,
    },
    MouseWheel {
        dx: i32,
        dy: i32,
        is_continuous: bool,
        unified_ts_us: i64,
        source_seq: u32,
        actor: ActorId,
    },
    Key {
        hid_usage: HidUsage,
        is_down: bool,
        is_repeat: bool,
        unified_ts_us: i64,
        source_seq: u32,
        actor: ActorId,
    },
    KeyUpSweep {
        actor: Option<ActorId>,
    },
}

/// Read-only diagnostic and snapshot summary of `SymmetricKvmEngine`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KvmSnapshotSummary {
    pub pool_mode: KvmPoolMode,
    pub active_focus_host_id: HostId,
    pub initiator_host_id: HostId,
    pub focus_epoch: u64,
    pub polling_rate_hz: u16,
    pub motion_lease_holder: Option<HostId>,
    pub inject_queue_len: usize,
    pub peer_count: usize,
    pub active_agent_state: AgentSessionState,
    pub active_agent_lease_id: Option<u64>,
    pub emergency_reclaim_count: u64,
    pub human_preemption_count: u64,
    pub watchdog_sweep_count: u64,
    pub dropped_inject_events: u64,
}

#[derive(Clone, Debug)]
struct PeerInfo {
    host_id: HostId,
    os: HostOsKind,
    rtt_us: i64,
    wired: bool,
    loss_permille: u16,
}

/// Complete Sans-IO M5 Symmetric KVM & Phase 5 AI Agent Preemption Engine.
pub struct SymmetricKvmEngine {
    local_host_id: HostId,
    local_os: HostOsKind,
    peers: Vec<PeerInfo>,
    ledger: PooledLedger,
    motion_arbiter: MotionLeaseArbiter,
    key_merge_queue: UnifiedKeyMergeQueue,
    key_tracker: PerSourceKeyTracker,
    polling: AdaptivePollingController,
    mouse_coalescer: MouseMotionCoalescer,
    wheel_coalescer: WheelCoalescer,
    escape_detector: EmergencyEscapeDetector,
    modifier_map_mode: ModifierMapMode,
    epsilon_step_us: i64,
    local_source_seq: u32,
    local_buttons_mask: u8,
    last_tick_mono_us: i64,
    inject_queue: VecDeque<InjectEvent>,
    emergency_reclaim_count: u64,
    human_preemption_count: u64,
    watchdog_sweep_count: u64,
    dropped_inject_events: u64,
}

impl SymmetricKvmEngine {
    /// Creates a new `SymmetricKvmEngine` with a pre-allocated 512-slot injection ring buffer.
    pub fn new(local_host_id: HostId, local_os: HostOsKind) -> Self {
        let ledger = PooledLedger::new(local_host_id.clone());
        Self {
            local_host_id,
            local_os,
            peers: Vec::with_capacity(8),
            ledger,
            motion_arbiter: MotionLeaseArbiter::new(),
            key_merge_queue: UnifiedKeyMergeQueue::new(),
            key_tracker: PerSourceKeyTracker::new(),
            polling: AdaptivePollingController::new(),
            mouse_coalescer: MouseMotionCoalescer::new(),
            wheel_coalescer: WheelCoalescer::new(),
            escape_detector: EmergencyEscapeDetector::new(),
            modifier_map_mode: ModifierMapMode::AutoByOs,
            epsilon_step_us: DEFAULT_EPSILON_STEP_US,
            local_source_seq: 0,
            local_buttons_mask: 0,
            last_tick_mono_us: 0,
            inject_queue: VecDeque::with_capacity(INJECT_QUEUE_INITIAL_CAPACITY),
            emergency_reclaim_count: 0,
            human_preemption_count: 0,
            watchdog_sweep_count: 0,
            dropped_inject_events: 0,
        }
    }

    /// Registers or updates an online peer host in the N-node mesh.
    pub fn register_peer(&mut self, host_id: HostId, os: HostOsKind) {
        if host_id == self.local_host_id {
            self.local_os = os;
            return;
        }
        if let Some(peer) = self.peers.iter_mut().find(|p| p.host_id == host_id) {
            peer.os = os;
        } else {
            self.peers.push(PeerInfo {
                host_id,
                os,
                rtt_us: 1_000,
                wired: true,
                loss_permille: 0,
            });
        }
    }

    /// Unregisters a disconnected peer host, sweeping any keys it still held.
    pub fn unregister_peer(&mut self, host_id: &HostId) {
        self.peers.retain(|p| p.host_id != *host_id);
        self.key_merge_queue.remove_host(host_id);
        let swept = self.key_tracker.remove_host(host_id);
        for ev in swept {
            self.push_inject_event(ev);
        }
        if self.ledger.active_focus_host_id == *host_id {
            let local = self.local_host_id.clone();
            self.ledger.set_focus(local.clone(), local);
        }
        if self
            .motion_arbiter
            .active_holder(self.last_tick_mono_us)
            .is_some_and(|h| h == host_id)
        {
            self.motion_arbiter.reset();
        }
    }

    /// Updates link telemetry (RTT, wired flag, loss permille) for a peer and updates adaptive polling.
    pub fn update_rtt_us(
        &mut self,
        host_id: &HostId,
        rtt_us: i64,
        wired: bool,
        loss_permille: u16,
    ) {
        let clamped = rtt_us.max(0);
        if let Some(peer) = self.peers.iter_mut().find(|p| p.host_id == *host_id) {
            peer.rtt_us = clamped;
            peer.wired = wired;
            peer.loss_permille = loss_permille;
        }
        let (worst_rtt, all_wired, worst_loss) = self.aggregate_link_health();
        self.polling
            .on_link_sample(worst_rtt, all_wired, worst_loss, self.last_tick_mono_us);
    }

    /// Sets the symmetric KVM pool mode. Transitioning to `Locked` sweeps all held keys and returns focus locally.
    pub fn set_pool_mode(&mut self, mode: KvmPoolMode, now_mono_us: i64) {
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);
        let local = self.local_host_id.clone();
        self.ledger.set_mode(mode, local.clone());
        if mode == KvmPoolMode::Locked {
            self.ledger.active_focus_host_id = local;
            let swept = self.key_tracker.sweep_all();
            for ev in swept {
                self.push_inject_event(ev);
            }
            self.motion_arbiter.reset();
            self.key_merge_queue.reset();
            self.mouse_coalescer.reset();
            self.wheel_coalescer.reset();
            self.local_buttons_mask = 0;
        }
    }

    /// Moves active input focus to `host_id` (flushing pending key merge queue safely).
    pub fn set_focus_host(&mut self, host_id: HostId, now_mono_us: i64) {
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);
        let drained = self.key_merge_queue.flush_all();
        for entry in drained {
            self.apply_merged_key_entry(entry, now_mono_us);
        }
        let local = self.local_host_id.clone();
        self.ledger.set_focus(host_id, local);
    }

    /// Locks the polling rate to the normalized tier of `hz` (250 / 500 / 1000 Hz).
    pub fn set_polling_rate_hz(&mut self, hz: u16) {
        self.polling.set_manual_override_hz(Some(hz));
    }

    /// Restores automatic 3-tier adaptive polling rate control.
    pub fn clear_polling_rate_override(&mut self) {
        self.polling.set_manual_override_hz(None);
    }

    /// Configures cross-OS modifier mapping strategy.
    pub fn set_modifier_map_mode(&mut self, mode: ModifierMapMode) {
        self.modifier_map_mode = mode;
    }

    /// Configures the unified-clock tie-break tolerance step `ε_step` (µs).
    pub fn set_epsilon_step_us(&mut self, epsilon_step_us: i64) {
        self.epsilon_step_us = epsilon_step_us.max(0);
    }

    /// Installs or clears the Phase 5 active AI Agent control lease slot.
    pub fn set_active_agent_lease(&mut self, lease: Option<AgentControlLease>) {
        if lease.is_none() {
            if let Some(prev) = self.ledger.active_agent_lease.take() {
                let swept = self
                    .key_tracker
                    .sweep_source(&prev.source_host_id, &prev.actor);
                for ev in swept {
                    self.push_inject_event(ev);
                }
                let rollback = self.motion_arbiter.force_release_agent_lease();
                self.enqueue_button_rollback(rollback, prev.actor);
            }
            return;
        }
        self.ledger.active_agent_lease = lease;
    }

    /// Returns a reference to the current `PooledLedger`.
    #[inline]
    pub fn ledger(&self) -> &PooledLedger {
        &self.ledger
    }

    /// Returns a reference to the `PerSourceKeyTracker`.
    #[inline]
    pub fn key_tracker(&self) -> &PerSourceKeyTracker {
        &self.key_tracker
    }

    /// 1000 Hz local HID hot path: handles `"MIDS"` pass-through, `3×Esc` emergency reclaim,
    /// `< 1 ms` human preemption over AI Agent, motion lease arbitration, and keyboard routing.
    pub fn on_local_hid_event(
        &mut self,
        event: &LocalHidEvent,
        now_unified_us: i64,
    ) -> LocalHidOutcome {
        let now_mono_us = event.host_mono_us;
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);

        // 1. Self-injected "MIDS" loopback immunity: ALWAYS pass through untouched.
        if is_self_injected(event.flags) {
            return LocalHidOutcome {
                disposition: HookDisposition::PassThrough,
                emergency_reclaim: false,
                human_preemption: false,
                outbound_event: None,
            };
        }

        // 2. Hard-coded 3×Esc (800 ms window, ignoring auto-repeats) emergency reclaim.
        if event.kind == LOCAL_HID_KIND_KEY_DOWN
            && self
                .escape_detector
                .on_key_event(event.hid_usage, true, event.is_key_repeat(), now_mono_us)
        {
            let was_agent_active = self.ledger.active_agent_lease.is_some();
            self.trigger_emergency_reclaim(now_mono_us);
            return LocalHidOutcome {
                disposition: HookDisposition::PassThrough,
                emergency_reclaim: true,
                human_preemption: was_agent_active,
                outbound_event: Some(KvmOutboundEvent::KeyUpSweep {
                    reason: "emergency_reclaim".to_owned(),
                }),
            };
        }

        // 3. Phase 5 `< 1 ms` human hard preemption over any active AI Agent lease.
        let mut human_preemption = false;
        let mut preempt_outbound: Option<KvmOutboundEvent> = None;
        if let Some(ref mut lease) = self.ledger.active_agent_lease {
            let lease_active = matches!(
                lease.state,
                AgentSessionState::Active | AgentSessionState::AwaitingConfirm
            );
            if lease_active
                && is_human_preemption_trigger(
                    event.kind,
                    event.actor_kind,
                    event.dx,
                    event.dy,
                    event.is_button_down(),
                    event.flags,
                )
            {
                lease.state = AgentSessionState::PausedByHuman;
                let source_host = lease.source_host_id.clone();
                let agent_actor = lease.actor;
                let lease_id = lease.lease_id;
                human_preemption = true;
                self.human_preemption_count = self.human_preemption_count.saturating_add(1);

                // Sweep ONLY keys held by the AI Agent; human's held Shift/modifiers remain intact!
                let swept = self.key_tracker.sweep_source(&source_host, &agent_actor);
                for ev in swept {
                    self.push_inject_event(ev);
                }
                let rollback = self.motion_arbiter.force_release_agent_lease();
                self.enqueue_button_rollback(rollback, agent_actor);

                preempt_outbound = Some(KvmOutboundEvent::AgentPreempted {
                    lease_id,
                    actor_id_short: agent_actor.short_id,
                });
            }
        }

        // Track local human key state even in Locked mode so Agent-only sweep preserves human Shift.
        if matches!(event.kind, LOCAL_HID_KIND_KEY_DOWN | LOCAL_HID_KIND_KEY_UP)
            && self.ledger.mode == KvmPoolMode::Locked
        {
            let local_src = KeySourceId::human(self.local_host_id.clone());
            let is_down = event.kind == LOCAL_HID_KIND_KEY_DOWN;
            let _ = self
                .key_tracker
                .on_key(&local_src, event.hid_usage, is_down, now_mono_us);
            return LocalHidOutcome {
                disposition: HookDisposition::PassThrough,
                emergency_reclaim: false,
                human_preemption,
                outbound_event: preempt_outbound,
            };
        }

        // 4. Locked mode: all non-key local physical events pass through natively.
        if self.ledger.mode == KvmPoolMode::Locked {
            return LocalHidOutcome {
                disposition: HookDisposition::PassThrough,
                emergency_reclaim: false,
                human_preemption,
                outbound_event: preempt_outbound,
            };
        }

        // 5. PooledOpen / PooledCursorLocked routing.
        let focus_is_local = self.ledger.active_focus_host_id == self.local_host_id;
        let target_host = self.ledger.active_focus_host_id.clone();

        match event.kind {
            LOCAL_HID_KIND_MOUSE_MOVE_REL | LOCAL_HID_KIND_MOUSE_MOVE_ABS => {
                let seq = self.next_local_seq();
                let key = self.make_arb_key(&self.local_host_id, ActorKind::Human, now_unified_us, seq);
                let is_phys = event.dx != 0 || event.dy != 0 || event.kind == LOCAL_HID_KIND_MOUSE_MOVE_ABS;
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    &self.local_host_id.clone(),
                    key,
                    now_mono_us,
                    self.local_buttons_mask,
                    is_phys,
                    self.min_peer_rtt_us(),
                );
                match decision {
                    MotionDecision::Swallow { current_holder, .. } => LocalHidOutcome {
                        disposition: if current_holder.is_none() && focus_is_local {
                            HookDisposition::PassThrough
                        } else {
                            HookDisposition::Swallow
                        },
                        emergency_reclaim: false,
                        human_preemption,
                        outbound_event: preempt_outbound,
                    },
                    MotionDecision::Granted {
                        is_new_lease,
                        preempted_loser_buttons_rollback,
                        ..
                    } => {
                        self.enqueue_button_rollback(preempted_loser_buttons_rollback, ActorId::HUMAN);
                        if focus_is_local {
                            return LocalHidOutcome {
                                disposition: HookDisposition::PassThrough,
                                emergency_reclaim: false,
                                human_preemption,
                                outbound_event: preempt_outbound,
                            };
                        }
                        let outbound = if event.kind == LOCAL_HID_KIND_MOUSE_MOVE_REL {
                            let tier = self.polling.active_tier();
                            self.mouse_coalescer
                                .push(event.dx, event.dy, now_mono_us, tier)
                                .map(|(dx, dy)| KvmOutboundEvent::InputEvent {
                                    target_host_id: target_host,
                                    event: KvmInputEvent::mouse_move_rel(dx, dy),
                                    unified_ts_us: now_unified_us,
                                    source_seq: seq,
                                    motion_lease_claim: is_new_lease,
                                    lease_start_unified_ts_us: now_unified_us,
                                })
                        } else {
                            Some(KvmOutboundEvent::InputEvent {
                                target_host_id: target_host,
                                event: KvmInputEvent::mouse_move_abs(event.x, event.y),
                                unified_ts_us: now_unified_us,
                                source_seq: seq,
                                motion_lease_claim: is_new_lease,
                                lease_start_unified_ts_us: now_unified_us,
                            })
                        };
                        LocalHidOutcome {
                            disposition: HookDisposition::Swallow,
                            emergency_reclaim: false,
                            human_preemption,
                            outbound_event: outbound.or(preempt_outbound),
                        }
                    }
                }
            }
            LOCAL_HID_KIND_MOUSE_BTN => {
                let button = KvmMouseButton::from_u16(event.hid_usage.0)
                    .unwrap_or(KvmMouseButton::Left);
                let is_down = event.is_button_down();
                let next_mask = if is_down {
                    self.local_buttons_mask | button.bit_mask()
                } else {
                    self.local_buttons_mask & !button.bit_mask()
                };
                let seq = self.next_local_seq();
                let key = self.make_arb_key(&self.local_host_id, ActorKind::Human, now_unified_us, seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    &self.local_host_id.clone(),
                    key,
                    now_mono_us,
                    next_mask,
                    true,
                    self.min_peer_rtt_us(),
                );
                match decision {
                    MotionDecision::Swallow { current_holder, .. } => LocalHidOutcome {
                        disposition: if current_holder.is_none() && focus_is_local {
                            HookDisposition::PassThrough
                        } else {
                            HookDisposition::Swallow
                        },
                        emergency_reclaim: false,
                        human_preemption,
                        outbound_event: preempt_outbound,
                    },
                    MotionDecision::Granted {
                        is_new_lease,
                        preempted_loser_buttons_rollback,
                        ..
                    } => {
                        self.local_buttons_mask = next_mask;
                        self.enqueue_button_rollback(preempted_loser_buttons_rollback, ActorId::HUMAN);
                        if focus_is_local {
                            return LocalHidOutcome {
                                disposition: HookDisposition::PassThrough,
                                emergency_reclaim: false,
                                human_preemption,
                                outbound_event: preempt_outbound,
                            };
                        }
                        LocalHidOutcome {
                            disposition: HookDisposition::Swallow,
                            emergency_reclaim: false,
                            human_preemption,
                            outbound_event: Some(KvmOutboundEvent::InputEvent {
                                target_host_id: target_host,
                                event: KvmInputEvent::mouse_button(button, is_down),
                                unified_ts_us: now_unified_us,
                                source_seq: seq,
                                motion_lease_claim: is_new_lease,
                                lease_start_unified_ts_us: now_unified_us,
                            }),
                        }
                    }
                }
            }
            LOCAL_HID_KIND_WHEEL => {
                let seq = self.next_local_seq();
                let key = self.make_arb_key(&self.local_host_id, ActorKind::Human, now_unified_us, seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    &self.local_host_id.clone(),
                    key,
                    now_mono_us,
                    self.local_buttons_mask,
                    true,
                    self.min_peer_rtt_us(),
                );
                match decision {
                    MotionDecision::Swallow { current_holder, .. } => LocalHidOutcome {
                        disposition: if current_holder.is_none() && focus_is_local {
                            HookDisposition::PassThrough
                        } else {
                            HookDisposition::Swallow
                        },
                        emergency_reclaim: false,
                        human_preemption,
                        outbound_event: preempt_outbound,
                    },
                    MotionDecision::Granted { is_new_lease, .. } => {
                        if focus_is_local {
                            return LocalHidOutcome {
                                disposition: HookDisposition::PassThrough,
                                emergency_reclaim: false,
                                human_preemption,
                                outbound_event: preempt_outbound,
                            };
                        }
                        let outbound = self
                            .wheel_coalescer
                            .push(event.x, event.y, event.is_touchpad_smooth(), now_mono_us)
                            .map(|w| KvmOutboundEvent::InputEvent {
                                target_host_id: target_host,
                                event: KvmInputEvent::mouse_wheel(w.dx, w.dy, w.is_continuous),
                                unified_ts_us: now_unified_us,
                                source_seq: seq,
                                motion_lease_claim: is_new_lease,
                                lease_start_unified_ts_us: now_unified_us,
                            });
                        LocalHidOutcome {
                            disposition: HookDisposition::Swallow,
                            emergency_reclaim: false,
                            human_preemption,
                            outbound_event: outbound.or(preempt_outbound),
                        }
                    }
                }
            }
            LOCAL_HID_KIND_KEY_DOWN | LOCAL_HID_KIND_KEY_UP => {
                let is_down = event.kind == LOCAL_HID_KIND_KEY_DOWN;
                let seq = self.next_local_seq();
                if focus_is_local {
                    let local_src = KeySourceId::human(self.local_host_id.clone());
                    let prio = self.host_priority(&self.local_host_id);
                    let eps = self.epsilon_step_us;
                    let max_rtt = self.max_peer_rtt_us();
                    let outcome = self.key_merge_queue.enqueue(
                        local_src.clone(),
                        event.hid_usage,
                        is_down,
                        event.is_key_repeat(),
                        now_unified_us,
                        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, prio, seq, eps),
                        now_mono_us,
                        max_rtt,
                    );
                    match outcome {
                        KeyMergeOutcome::DirectFastPath(_) => {
                            let _ = self.key_tracker.on_key(
                                &local_src,
                                event.hid_usage,
                                is_down,
                                now_mono_us,
                            );
                            LocalHidOutcome {
                                disposition: HookDisposition::PassThrough,
                                emergency_reclaim: false,
                                human_preemption,
                                outbound_event: preempt_outbound,
                            }
                        }
                        KeyMergeOutcome::Buffered(ready) => {
                            for entry in ready {
                                self.apply_merged_key_entry(entry, now_mono_us);
                            }
                            LocalHidOutcome {
                                disposition: HookDisposition::Swallow,
                                emergency_reclaim: false,
                                human_preemption,
                                outbound_event: preempt_outbound,
                            }
                        }
                    }
                } else {
                    let target_os = self.peer_os(&target_host).unwrap_or(self.local_os);
                    let mapped = map_peer_modifier_usage(
                        event.hid_usage,
                        self.local_os,
                        target_os,
                        self.modifier_map_mode,
                    );
                    let local_src = KeySourceId::human(self.local_host_id.clone());
                    let _ = self
                        .key_tracker
                        .on_key(&local_src, event.hid_usage, is_down, now_mono_us);
                    LocalHidOutcome {
                        disposition: HookDisposition::Swallow,
                        emergency_reclaim: false,
                        human_preemption,
                        outbound_event: Some(KvmOutboundEvent::InputEvent {
                            target_host_id: target_host,
                            event: KvmInputEvent::key(mapped.0, is_down, event.is_key_repeat()),
                            unified_ts_us: now_unified_us,
                            source_seq: seq,
                            motion_lease_claim: false,
                            lease_start_unified_ts_us: 0,
                        }),
                    }
                }
            }
            _ => LocalHidOutcome {
                disposition: HookDisposition::PassThrough,
                emergency_reclaim: false,
                human_preemption,
                outbound_event: preempt_outbound,
            },
        }
    }

    /// Processes an inbound remote KVM event from `source_host`, enforcing motion lease /
    /// drag freeze, feeding `UnifiedKeyMergeQueue` + `PerSourceKeyTracker`, and enqueueing
    /// synthetic events into the pre-allocated injection ring.
    pub fn on_remote_input_event(
        &mut self,
        source_host: &HostId,
        event: RemoteKvmEvent,
        now_mono_us: i64,
    ) {
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);
        self.key_tracker.record_heartbeat(source_host, now_mono_us);

        // Enforce Phase 5 AI Agent lease gating (reject AI events when paused/inactive).
        let actor_opt = match &event {
            RemoteKvmEvent::MouseMoveRel { actor, .. }
            | RemoteKvmEvent::MouseMoveAbs { actor, .. }
            | RemoteKvmEvent::MouseButton { actor, .. }
            | RemoteKvmEvent::MouseWheel { actor, .. }
            | RemoteKvmEvent::Key { actor, .. } => Some(*actor),
            RemoteKvmEvent::KeyUpSweep { actor } => *actor,
        };
        if let Some(actor) = actor_opt {
            if actor.kind == ActorKind::AiAgent && !self.is_agent_actor_allowed(&actor, now_mono_us)
            {
                return;
            }
        }

        match event {
            RemoteKvmEvent::MouseMoveRel {
                dx,
                dy,
                buttons_mask,
                unified_ts_us,
                source_seq,
                actor,
            } => {
                let key = self.make_arb_key(source_host, actor.kind, unified_ts_us, source_seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    source_host,
                    key,
                    now_mono_us,
                    buttons_mask,
                    dx != 0 || dy != 0,
                    self.min_peer_rtt_us(),
                );
                if let MotionDecision::Granted {
                    preempted_loser_buttons_rollback,
                    ..
                } = decision
                {
                    self.enqueue_button_rollback(preempted_loser_buttons_rollback, actor);
                    self.push_inject_event(InjectEvent {
                        kind: INJECT_KIND_MOVE_REL,
                        actor_kind: actor.kind,
                        hid_usage: HidUsage(0),
                        param1: dx,
                        param2: dy,
                        param3: i32::from(buttons_mask),
                        flags: MD_SELF_INJECTED_MAGIC,
                        actor_id_short: actor.short_id,
                    });
                }
            }
            RemoteKvmEvent::MouseMoveAbs {
                x,
                y,
                buttons_mask,
                unified_ts_us,
                source_seq,
                actor,
            } => {
                let key = self.make_arb_key(source_host, actor.kind, unified_ts_us, source_seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    source_host,
                    key,
                    now_mono_us,
                    buttons_mask,
                    true,
                    self.min_peer_rtt_us(),
                );
                if let MotionDecision::Granted {
                    preempted_loser_buttons_rollback,
                    ..
                } = decision
                {
                    self.enqueue_button_rollback(preempted_loser_buttons_rollback, actor);
                    self.push_inject_event(InjectEvent {
                        kind: INJECT_KIND_MOVE_ABS_WARP,
                        actor_kind: actor.kind,
                        hid_usage: HidUsage(0),
                        param1: x,
                        param2: y,
                        param3: i32::from(buttons_mask),
                        flags: MD_SELF_INJECTED_MAGIC,
                        actor_id_short: actor.short_id,
                    });
                }
            }
            RemoteKvmEvent::MouseButton {
                button,
                is_down,
                buttons_mask_after,
                unified_ts_us,
                source_seq,
                actor,
            } => {
                let key = self.make_arb_key(source_host, actor.kind, unified_ts_us, source_seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    source_host,
                    key,
                    now_mono_us,
                    buttons_mask_after,
                    true,
                    self.min_peer_rtt_us(),
                );
                if let MotionDecision::Granted {
                    preempted_loser_buttons_rollback,
                    ..
                } = decision
                {
                    self.enqueue_button_rollback(preempted_loser_buttons_rollback, actor);
                    self.push_inject_event(InjectEvent {
                        kind: INJECT_KIND_MOUSE_BTN,
                        actor_kind: actor.kind,
                        hid_usage: HidUsage(button as u16),
                        param1: if is_down { 1 } else { 0 },
                        param2: i32::from(buttons_mask_after),
                        param3: 0,
                        flags: MD_SELF_INJECTED_MAGIC,
                        actor_id_short: actor.short_id,
                    });
                }
            }
            RemoteKvmEvent::MouseWheel {
                dx,
                dy,
                is_continuous,
                unified_ts_us,
                source_seq,
                actor,
            } => {
                let key = self.make_arb_key(source_host, actor.kind, unified_ts_us, source_seq);
                let decision = self.motion_arbiter.try_acquire_or_continue(
                    source_host,
                    key,
                    now_mono_us,
                    self.motion_arbiter.holder_buttons_mask(),
                    true,
                    self.min_peer_rtt_us(),
                );
                if decision.is_granted() {
                    self.push_inject_event(InjectEvent {
                        kind: INJECT_KIND_WHEEL,
                        actor_kind: actor.kind,
                        hid_usage: HidUsage(0),
                        param1: dx,
                        param2: dy,
                        param3: if is_continuous { 1 } else { 0 },
                        flags: MD_SELF_INJECTED_MAGIC,
                        actor_id_short: actor.short_id,
                    });
                }
            }
            RemoteKvmEvent::Key {
                hid_usage,
                is_down,
                is_repeat,
                unified_ts_us,
                source_seq,
                actor,
            } => {
                let src_os = self.peer_os(source_host).unwrap_or(self.local_os);
                let mapped = map_peer_modifier_usage(
                    hid_usage,
                    src_os,
                    self.local_os,
                    self.modifier_map_mode,
                );
                let key_src = KeySourceId::new(source_host.clone(), actor);
                let prio = self.host_priority(source_host);
                let eps = self.epsilon_step_us;
                let max_rtt = self.max_peer_rtt_us();
                let outcome = self.key_merge_queue.enqueue(
                    key_src,
                    mapped,
                    is_down,
                    is_repeat,
                    unified_ts_us,
                    |ts| SymmetricArbitrationKey::new(actor.kind, ts, prio, source_seq, eps),
                    now_mono_us,
                    max_rtt,
                );
                match outcome {
                    KeyMergeOutcome::DirectFastPath(entry) => {
                        self.apply_merged_key_entry(entry, now_mono_us);
                    }
                    KeyMergeOutcome::Buffered(ready) => {
                        for entry in ready {
                            self.apply_merged_key_entry(entry, now_mono_us);
                        }
                    }
                }
            }
            RemoteKvmEvent::KeyUpSweep { actor } => {
                let swept = match actor {
                    Some(actor_id) => self.key_tracker.sweep_source(source_host, &actor_id),
                    None => self.key_tracker.sweep_host(source_host),
                };
                for ev in swept {
                    self.push_inject_event(ev);
                }
            }
        }
    }

    /// Records a keepalive heartbeat from `source_host`, refreshing its 1,500 ms watchdog timer.
    pub fn on_remote_heartbeat(&mut self, source_host: &HostId, now_mono_us: i64) {
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);
        self.key_tracker.record_heartbeat(source_host, now_mono_us);
    }

    /// Periodic Sans-IO timer step:
    /// - Expires idle motion leases (`>= 150 ms` with `buttons_mask == 0`)
    /// - Drains ready keystrokes from `UnifiedKeyMergeQueue` past watermark
    /// - Runs 1,500 ms anti-stuck-key watchdog for silent/disconnected peers
    /// - Expires stale AI Agent leases
    /// - Updates adaptive 3-tier polling controller
    pub fn tick(&mut self, now_mono_us: i64, _now_unified_us: i64) {
        self.last_tick_mono_us = self.last_tick_mono_us.max(now_mono_us);

        // 1. Expire idle motion lease.
        self.motion_arbiter.expire_if_idle(now_mono_us);

        // 2. Drain ready co-active keystrokes past watermark.
        let ready = self
            .key_merge_queue
            .drain_ready(now_mono_us, self.max_peer_rtt_us());
        for entry in ready {
            self.apply_merged_key_entry(entry, now_mono_us);
        }

        // 3. 1,500 ms anti-stuck-key watchdog for dead/silent remote peers.
        let local_id = self.local_host_id.clone();
        let sweeps = self.key_tracker.poll_watchdog_sweeps(now_mono_us, &local_id);
        for (_host_id, events) in sweeps {
            self.watchdog_sweep_count = self.watchdog_sweep_count.saturating_add(1);
            for ev in events {
                self.push_inject_event(ev);
            }
        }

        // 4. Expire timed-out AI Agent lease.
        let agent_expired = self
            .ledger
            .active_agent_lease
            .as_ref()
            .is_some_and(|l| now_mono_us >= l.expires_mono_us);
        if agent_expired {
            self.set_active_agent_lease(None);
        }

        // 5. Advance adaptive polling tier stability timer.
        self.polling.tick(now_mono_us);
    }

    /// Pops up to `out.len()` synthetic `InjectEvent`s into caller-provided stack buffer
    /// (zero heap allocation).
    pub fn pop_inject_batch(&mut self, out: &mut [InjectEvent]) -> usize {
        let mut count = 0usize;
        for slot in out.iter_mut() {
            let Some(ev) = self.inject_queue.pop_front() else {
                break;
            };
            *slot = ev;
            count += 1;
        }
        count
    }

    /// Returns the number of queued synthetic injection events awaiting `pop_inject_batch`.
    #[inline]
    pub fn inject_queue_len(&self) -> usize {
        self.inject_queue.len()
    }

    /// Returns the allocated capacity of the pre-allocated injection ring buffer.
    #[inline]
    pub fn inject_queue_capacity(&self) -> usize {
        self.inject_queue.capacity()
    }

    /// Returns an immutable summary snapshot of engine state for `MdCoreSnapshotPod`.
    pub fn snapshot_summary(&self) -> KvmSnapshotSummary {
        let (active_agent_state, active_agent_lease_id) = match &self.ledger.active_agent_lease {
            Some(l) => (l.state, Some(l.lease_id)),
            None => (AgentSessionState::Idle, None),
        };
        KvmSnapshotSummary {
            pool_mode: self.ledger.mode,
            active_focus_host_id: self.ledger.active_focus_host_id.clone(),
            initiator_host_id: self.ledger.initiator_host_id.clone(),
            focus_epoch: self.ledger.focus_epoch,
            polling_rate_hz: self.polling.active_hz(),
            motion_lease_holder: self
                .motion_arbiter
                .active_holder(self.last_tick_mono_us)
                .cloned(),
            inject_queue_len: self.inject_queue.len(),
            peer_count: self.peers.len(),
            active_agent_state,
            active_agent_lease_id,
            emergency_reclaim_count: self.emergency_reclaim_count,
            human_preemption_count: self.human_preemption_count,
            watchdog_sweep_count: self.watchdog_sweep_count,
            dropped_inject_events: self.dropped_inject_events,
        }
    }

    // -----------------------------------------------------------------------
    // Internal helpers
    // -----------------------------------------------------------------------

    fn trigger_emergency_reclaim(&mut self, now_mono_us: i64) {
        self.emergency_reclaim_count = self.emergency_reclaim_count.saturating_add(1);
        let local = self.local_host_id.clone();
        self.ledger.mode = KvmPoolMode::Locked;
        self.ledger.active_focus_host_id = local.clone();
        self.ledger.initiator_host_id = local;
        self.ledger.focus_epoch = self.ledger.focus_epoch.saturating_add(1);

        if let Some(prev_lease) = self.ledger.active_agent_lease.take() {
            let rollback = self.motion_arbiter.force_release_agent_lease();
            self.enqueue_button_rollback(rollback, prev_lease.actor);
        }

        let swept = self.key_tracker.sweep_all();
        for ev in swept {
            self.push_inject_event(ev);
        }
        self.motion_arbiter.reset();
        self.key_merge_queue.reset();
        self.mouse_coalescer.reset();
        self.wheel_coalescer.reset();
        self.local_buttons_mask = 0;
        let _ = now_mono_us;
    }

    fn apply_merged_key_entry(&mut self, entry: KeyMergeEntry, now_mono_us: i64) {
        let transition =
            self.key_tracker
                .on_key(&entry.source, entry.hid_usage, entry.is_down, now_mono_us);
        if transition.should_emit_os_event {
            self.push_inject_event(InjectEvent {
                kind: INJECT_KIND_KEY_HID,
                actor_kind: entry.source.actor_id.kind,
                hid_usage: entry.hid_usage,
                param1: if transition.emit_is_down { 1 } else { 0 },
                param2: i32::from(transition.union_modifiers_mask),
                param3: if entry.is_repeat { 1 } else { 0 },
                flags: MD_SELF_INJECTED_MAGIC,
                actor_id_short: entry.source.actor_id.short_id,
            });
        }
    }

    fn enqueue_button_rollback(&mut self, rollback_mask: u8, actor: ActorId) {
        if rollback_mask == 0 {
            return;
        }
        for bit in 0..5u8 {
            if (rollback_mask & (1u8 << bit)) != 0 {
                if let Some(btn) = KvmMouseButton::from_bit_index(bit) {
                    self.push_inject_event(InjectEvent {
                        kind: INJECT_KIND_MOUSE_BTN,
                        actor_kind: actor.kind,
                        hid_usage: HidUsage(btn as u16),
                        param1: 0, // ButtonUp
                        param2: 0,
                        param3: 0,
                        flags: MD_SELF_INJECTED_MAGIC,
                        actor_id_short: actor.short_id,
                    });
                }
            }
        }
    }

    fn push_inject_event(&mut self, ev: InjectEvent) {
        if self.inject_queue.len() >= INJECT_QUEUE_HARD_CAP {
            let _ = self.inject_queue.pop_front();
            self.dropped_inject_events = self.dropped_inject_events.saturating_add(1);
        }
        self.inject_queue.push_back(ev);
    }

    fn is_agent_actor_allowed(&self, actor: &ActorId, now_mono_us: i64) -> bool {
        let Some(ref lease) = self.ledger.active_agent_lease else {
            return false;
        };
        lease.state == AgentSessionState::Active
            && lease.actor.short_id == actor.short_id
            && now_mono_us < lease.expires_mono_us
    }

    fn host_priority(&self, target: &HostId) -> HostPriorityRank {
        let mut nodes = Vec::with_capacity(self.peers.len() + 1);
        nodes.push((self.local_host_id.clone(), self.local_os));
        for p in &self.peers {
            nodes.push((p.host_id.clone(), p.os));
        }
        HostPriorityRank::compute(target, &nodes)
    }

    fn make_arb_key(
        &self,
        host_id: &HostId,
        actor_kind: ActorKind,
        unified_ts_us: i64,
        source_seq: u32,
    ) -> SymmetricArbitrationKey {
        let prio = self.host_priority(host_id);
        SymmetricArbitrationKey::new(actor_kind, unified_ts_us, prio, source_seq, self.epsilon_step_us)
    }

    fn peer_os(&self, host_id: &HostId) -> Option<HostOsKind> {
        if *host_id == self.local_host_id {
            return Some(self.local_os);
        }
        self.peers
            .iter()
            .find(|p| p.host_id == *host_id)
            .map(|p| p.os)
    }

    fn min_peer_rtt_us(&self) -> i64 {
        self.peers.iter().map(|p| p.rtt_us).min().unwrap_or(1_000)
    }

    fn max_peer_rtt_us(&self) -> i64 {
        self.peers.iter().map(|p| p.rtt_us).max().unwrap_or(1_000)
    }

    fn aggregate_link_health(&self) -> (i64, bool, u16) {
        if self.peers.is_empty() {
            return (0, true, 0);
        }
        let mut worst_rtt = 0i64;
        let mut all_wired = true;
        let mut worst_loss = 0u16;
        for p in &self.peers {
            worst_rtt = worst_rtt.max(p.rtt_us);
            all_wired &= p.wired;
            worst_loss = worst_loss.max(p.loss_permille);
        }
        (worst_rtt, all_wired, worst_loss)
    }

    fn next_local_seq(&mut self) -> u32 {
        let seq = self.local_source_seq;
        self.local_source_seq = self.local_source_seq.wrapping_add(1);
        seq
    }
}
