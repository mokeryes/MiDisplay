#![forbid(unsafe_code)]

//! SIM-04 & SIM-08: Phase 3 Deterministic Simulation Suites for M5 Symmetric KVM
//! and Phase 5 Zero-Trust AI Agent Gate + Keyed-BLAKE3 Audit Chain
//! (RUST_CORE_SPEC §6.3, §8.1 `SIM-04` & `SIM-08`, §9.1–§9.3).
//!
//! Covers:
//! - `SIM-04`: 3-node (`Mac`, `WinA`, `WinB`) asymmetric-RTT mouse race determinism via `K(e)`,
//!   Mac tie-break, loser button rollback, 200-event >300 ms drag infinite freeze (100%
//!   swallowed, 0 leaks), 150,000 µs idle lease expiry + smooth challenger handoff,
//!   single-keyboard 0.00 ms fast path (>500 ms peer silence), dual-keyboard 500-keystroke
//!   co-active typing (250 Mac + 250 WinA, exact-timestamp ties & `LeftShift`/`LeftCtrl`
//!   modifier holds) with 100% bitwise-identical ordering across all 3 nodes, 1,500 ms
//!   disconnect anti-stuck-key watchdog preserving local human `LeftShift`, hardcoded `3xEsc`
//!   (800 ms window, ignoring `LOCAL_HID_FLAG_KEY_REPEAT`), `"MIDS"` (`0x4D494453`)
//!   pass-through immunity, and 1,000-event 1000 Hz mouse P99 < 1.5 ms.
//! - `SIM-08`: Factory `AgentAuthLevel::Off` default, zero Phase 5 capability bits (32–35),
//!   remote/agent/unconfirmed escalation rejection, AI input rejection in `Off` & `ObserveOnly`,
//!   50 Hz AI Agent click stream (10 clicks @ 20 ms) + `< 1.0 ms` wall-clock physical human
//!   preemption (`dx = 2, dy = 0`), Agent-only key/button sweep preserving human `LeftShift`,
//!   `PausedByHuman` lockdown until explicit `LocalUi + USER_CONFIRMED` resume, sensitive
//!   boundary freeze (`Winlogon`, `SecureEventInput`, `PasswordField`) -> `AwaitingConfirm`,
//!   and Keyed-BLAKE3 audit JSONL verification + 4-way tamper detection.

use midisplay_clock::MonotonicClockSource;
use midisplay_proto::{
    ActorId, ActorKind, AgentAuthLevel, AgentSessionState, CapabilityFlags, HostId, MdIntentKind,
    MdIntentOrigin, MD_INTENT_FLAG_USER_CONFIRMED,
};
use midisplay_runtime::{
    verify_audit_chain, AgentAuditEntry, AuditVerifyError, CoreRuntime, CoreRuntimeConfig,
    GrantAgentLeaseRequest, RuntimeError, RuntimeIntent, SensitiveBoundaryKind,
    AUDIT_GENESIS_PREV_HASH,
};
use midisplay_sim::{
    percentile_i64, JitterDistribution, LinkConfig, LinkDelivery, SimEventQueue, SimLink,
    SplitMix64, VirtualClock,
};
use midisplay_synergy::{
    HidUsage, HookDisposition, HostOsKind, HostPriorityRank, InjectEvent, KeyMergeOutcome,
    KeySourceId, KvmMouseButton, KvmOutboundEvent, KvmPoolMode, LocalHidEvent, MotionLeaseArbiter,
    RemoteKvmEvent, SymmetricArbitrationKey, SymmetricKvmEngine, UnifiedKeyMergeQueue,
    CO_ACTIVE_WINDOW_US, HID_MOD_LEFT_CTRL, HID_MOD_LEFT_SHIFT, HID_USAGE_ESCAPE,
    INJECT_KIND_KEY_HID, INJECT_KIND_MOUSE_BTN, INJECT_KIND_MOVE_REL, KVM_WATCHDOG_TIMEOUT_US,
    LOCAL_HID_FLAG_KEY_REPEAT, LOCAL_HID_KIND_KEY_DOWN, LOCAL_HID_KIND_KEY_UP,
    LOCAL_HID_KIND_MOUSE_BTN, LOCAL_HID_KIND_MOUSE_MOVE_REL, MD_SELF_INJECTED_MAGIC,
    MOTION_LEASE_IDLE_TIMEOUT_US,
};
use std::sync::Arc;
use std::time::{Duration, Instant};

const HOST_MAC_STR: &str = "11111111-1111-4111-8111-111111111111";
const HOST_WINA_STR: &str = "22222222-2222-4222-8222-222222222222";
const HOST_WINB_STR: &str = "33333333-3333-4333-8333-333333333333";

const HID_KEY_A: u16 = 0x0004;
const HID_KEY_B: u16 = 0x0005;
const HID_KEY_C: u16 = 0x0006;
const HID_KEY_D: u16 = 0x0007;
const HID_KEY_S: u16 = 0x0016;

fn host_mac() -> HostId {
    HostId::parse(HOST_MAC_STR).expect("valid mac uuid")
}

fn host_win_a() -> HostId {
    HostId::parse(HOST_WINA_STR).expect("valid win_a uuid")
}

fn host_win_b() -> HostId {
    HostId::parse(HOST_WINB_STR).expect("valid win_b uuid")
}

fn empty_inject_event() -> InjectEvent {
    InjectEvent {
        kind: 0,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(0),
        param1: 0,
        param2: 0,
        param3: 0,
        flags: 0,
        actor_id_short: 0,
    }
}

fn drain_engine_inject(engine: &mut SymmetricKvmEngine) -> Vec<InjectEvent> {
    let mut out = Vec::new();
    let mut buf = [empty_inject_event(); 64];
    loop {
        let n = engine.pop_inject_batch(&mut buf);
        if n == 0 {
            break;
        }
        out.extend_from_slice(&buf[..n]);
    }
    out
}

fn drain_runtime_inject(rt: &CoreRuntime) -> Vec<InjectEvent> {
    let mut out = Vec::new();
    let mut buf = [empty_inject_event(); 64];
    loop {
        let n = rt.kvm_pop_inject_batch(&mut buf).expect("pop inject batch");
        if n == 0 {
            break;
        }
        out.extend_from_slice(&buf[..n]);
    }
    out
}

const fn lossless_link(base_one_way_us: u32, max_jitter_us: u32) -> LinkConfig {
    LinkConfig {
        base_one_way_us,
        jitter: JitterDistribution::Uniform {
            max_us: max_jitter_us,
        },
        random_loss_prob: 0.0,
        burst_loss_trigger_prob: 0.0,
        burst_loss_min_len: 0,
        burst_loss_max_len: 0,
        awdl0_period_us: None,
        awdl0_spike_rtt_us: 0,
        awdl0_window_us: 0,
        awdl0_asymmetric: false,
        link_down: false,
    }
}

fn build_three_node_engines(
    focus: &HostId,
    rtt_mac_wina_us: i64,
    rtt_mac_winb_us: i64,
    rtt_wina_winb_us: i64,
    now_us: i64,
) -> (SymmetricKvmEngine, SymmetricKvmEngine, SymmetricKvmEngine) {
    let mac = host_mac();
    let win_a = host_win_a();
    let win_b = host_win_b();

    let mut eng_mac = SymmetricKvmEngine::new(mac.clone(), HostOsKind::MacOs);
    eng_mac.register_peer(win_a.clone(), HostOsKind::Windows);
    eng_mac.register_peer(win_b.clone(), HostOsKind::Windows);
    eng_mac.update_rtt_us(&win_a, rtt_mac_wina_us, true, 0);
    eng_mac.update_rtt_us(&win_b, rtt_mac_winb_us, true, 0);
    eng_mac.set_pool_mode(KvmPoolMode::PooledOpen, now_us);
    eng_mac.set_focus_host(focus.clone(), now_us);

    let mut eng_wina = SymmetricKvmEngine::new(win_a.clone(), HostOsKind::Windows);
    eng_wina.register_peer(mac.clone(), HostOsKind::MacOs);
    eng_wina.register_peer(win_b.clone(), HostOsKind::Windows);
    eng_wina.update_rtt_us(&mac, rtt_mac_wina_us, true, 0);
    eng_wina.update_rtt_us(&win_b, rtt_wina_winb_us, true, 0);
    eng_wina.set_pool_mode(KvmPoolMode::PooledOpen, now_us);
    eng_wina.set_focus_host(focus.clone(), now_us);

    let mut eng_winb = SymmetricKvmEngine::new(win_b.clone(), HostOsKind::Windows);
    eng_winb.register_peer(mac.clone(), HostOsKind::MacOs);
    eng_winb.register_peer(win_a.clone(), HostOsKind::Windows);
    eng_winb.update_rtt_us(&mac, rtt_mac_winb_us, true, 0);
    eng_winb.update_rtt_us(&win_a, rtt_wina_winb_us, true, 0);
    eng_winb.set_pool_mode(KvmPoolMode::PooledOpen, now_us);
    eng_winb.set_focus_host(focus.clone(), now_us);

    (eng_mac, eng_wina, eng_winb)
}

fn make_sim08_runtime(requested_caps: CapabilityFlags) -> (CoreRuntime, Arc<VirtualClock>) {
    let clock = Arc::new(VirtualClock::new(10_000_000));
    let mut cfg = CoreRuntimeConfig::with_defaults(host_mac(), "MacBook-Pro", "macos");
    cfg.capability_flags = requested_caps;
    let rt = CoreRuntime::new(cfg, Arc::clone(&clock) as Arc<dyn MonotonicClockSource>)
        .expect("create CoreRuntime");
    (rt, clock)
}

// ===========================================================================
// Part A: SIM-04 — 3-Node Symmetric KVM Arbitration, Drag Freeze,
//         Dual-Keyboard 500 Keys & Zero Stuck Keys
// ===========================================================================

#[test]
fn sim_04_three_node_mouse_race_determinism_and_drag_freeze() {
    let clock = VirtualClock::new(1_000_000);
    let mut rng = SplitMix64::new(0x51A0_0004_0001_BEEF);

    let mac = host_mac();
    let win_a = host_win_a();
    let win_b = host_win_b();

    // Asymmetric virtual RTTs across 3 nodes:
    // Mac <-> WinA ~2 ms, Mac <-> WinB ~8 ms, WinA <-> WinB ~10 ms.
    let (mut eng_mac, mut eng_wina, mut eng_winb) =
        build_three_node_engines(&win_b, 2_000, 8_000, 10_000, clock.now_us());

    // Asymmetric one-way links (forward != reverse) so each node observes a distinct arrival order.
    let mut link_mac_to_wina = SimLink::new(lossless_link(900, 200));
    let mut link_mac_to_winb = SimLink::new(lossless_link(4_200, 300));
    let mut link_wina_to_mac = SimLink::new(lossless_link(1_100, 200));
    let mut link_wina_to_winb = SimLink::new(lossless_link(2_800, 300));
    let mut link_winb_to_mac = SimLink::new(lossless_link(3_800, 300));
    let mut link_winb_to_wina = SimLink::new(lossless_link(4_500, 300));

    // Verify race window bounds match W_race = clamp(min_rtt + 4ms, 6ms, 60ms).
    assert_eq!(MotionLeaseArbiter::race_window_us(2_000), 6_000);
    assert_eq!(MotionLeaseArbiter::race_window_us(8_000), 12_000);

    // --- 1. Simultaneous 3-node mouse race inside W_race ---
    // WinA and WinB press mouse buttons optimistically at the exact same unified timestamp as Mac
    // (Mac timestamp is +300 µs later — still well within ε_step = 1_000 µs tie window).
    #[derive(Clone, Debug)]
    struct RacePacket {
        dst_idx: usize, // 0 = Mac, 1 = WinA, 2 = WinB
        src_host: HostId,
        event: RemoteKvmEvent,
    }

    let mut wire: SimEventQueue<RacePacket> = SimEventQueue::new();
    let t_race = clock.now_us();

    // WinB (local focus host) optimistically presses Left button (mask 0x01) at t_race.
    let winb_btn_ev = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_BTN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(KvmMouseButton::Left as u16),
        x: 1, // ButtonDown
        host_mono_us: t_race,
        ..Default::default()
    };
    let winb_local_out = eng_winb.on_local_hid_event(&winb_btn_ev, t_race);
    assert_eq!(winb_local_out.disposition, HookDisposition::PassThrough);
    assert_eq!(eng_winb.snapshot_summary().motion_lease_holder, Some(win_b.clone()));

    // WinA optimistically presses Left + Right buttons (mask 0x03) at t_race.
    let wina_btn_ev = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_BTN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(KvmMouseButton::Left as u16),
        x: 1,
        host_mono_us: t_race,
        ..Default::default()
    };
    let wina_local_out = eng_wina.on_local_hid_event(&wina_btn_ev, t_race);
    assert_eq!(wina_local_out.disposition, HookDisposition::Swallow);
    assert_eq!(eng_wina.snapshot_summary().motion_lease_holder, Some(win_a.clone()));

    // Mac initiates motion at t_race + 300 µs (indistinguishable inside ε_step = 1_000 µs).
    let mac_ts = t_race + 300;
    let mac_move_ev = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 6,
        dy: -3,
        host_mono_us: mac_ts,
        ..Default::default()
    };
    let mac_local_out = eng_mac.on_local_hid_event(&mac_move_ev, mac_ts);
    assert_eq!(mac_local_out.disposition, HookDisposition::Swallow);
    assert_eq!(eng_mac.snapshot_summary().motion_lease_holder, Some(mac.clone()));

    // Broadcast each node's optimistic event to the other 2 nodes via asymmetric SimLinks.
    let mut enqueue_net = |link: &mut SimLink,
                           send_t: i64,
                           dst_idx: usize,
                           src_host: HostId,
                           event: RemoteKvmEvent| {
        let LinkDelivery::Deliver { delay_us, .. } = link.sample_one_way(send_t, &mut rng) else {
            panic!("lossless race link must deliver");
        };
        wire.push(
            send_t + delay_us,
            RacePacket {
                dst_idx,
                src_host,
                event,
            },
        );
    };

    // WinB's button down -> Mac & WinA
    let winb_remote_btn = RemoteKvmEvent::MouseButton {
        button: KvmMouseButton::Left,
        is_down: true,
        buttons_mask_after: KvmMouseButton::Left.bit_mask(),
        unified_ts_us: t_race,
        source_seq: 0,
        actor: ActorId::HUMAN,
    };
    enqueue_net(&mut link_winb_to_mac, t_race, 0, win_b.clone(), winb_remote_btn.clone());
    enqueue_net(&mut link_winb_to_wina, t_race, 1, win_b.clone(), winb_remote_btn);

    // WinA's button down (holding Left + Right = 0x03) -> Mac & WinB
    let wina_remote_btn = RemoteKvmEvent::MouseButton {
        button: KvmMouseButton::Left,
        is_down: true,
        buttons_mask_after: KvmMouseButton::Left.bit_mask() | KvmMouseButton::Right.bit_mask(),
        unified_ts_us: t_race,
        source_seq: 0,
        actor: ActorId::HUMAN,
    };
    enqueue_net(&mut link_wina_to_mac, t_race, 0, win_a.clone(), wina_remote_btn.clone());
    enqueue_net(&mut link_wina_to_winb, t_race, 2, win_a.clone(), wina_remote_btn);

    // Mac's motion -> WinA & WinB
    let mac_remote_move = RemoteKvmEvent::MouseMoveRel {
        dx: 6,
        dy: -3,
        buttons_mask: 0,
        unified_ts_us: mac_ts,
        source_seq: 0,
        actor: ActorId::HUMAN,
    };
    enqueue_net(&mut link_mac_to_wina, mac_ts, 1, mac.clone(), mac_remote_move.clone());
    enqueue_net(&mut link_mac_to_winb, mac_ts, 2, mac.clone(), mac_remote_move);

    // Drain the wire chronologically across all 3 engines.
    let horizon = t_race + 20_000;
    while let Some((arr_us, pkt)) = wire.pop_due(horizon) {
        clock.set_us(arr_us);
        match pkt.dst_idx {
            0 => eng_mac.on_remote_input_event(&pkt.src_host, pkt.event, arr_us),
            1 => eng_wina.on_remote_input_event(&pkt.src_host, pkt.event, arr_us),
            2 => eng_winb.on_remote_input_event(&pkt.src_host, pkt.event, arr_us),
            _ => unreachable!(),
        }
    }

    // All 3 nodes MUST deterministically converge on Mac as the sole motion lease holder!
    assert_eq!(eng_mac.snapshot_summary().motion_lease_holder, Some(mac.clone()));
    assert_eq!(eng_wina.snapshot_summary().motion_lease_holder, Some(mac.clone()));
    assert_eq!(eng_winb.snapshot_summary().motion_lease_holder, Some(mac.clone()));

    // Verify losers' optimistically pressed buttons were cleanly rolled back on WinA and WinB.
    let wina_injected = drain_engine_inject(&mut eng_wina);
    assert!(
        wina_injected.iter().any(|e| {
            e.kind == INJECT_KIND_MOUSE_BTN
                && e.hid_usage == HidUsage(KvmMouseButton::Left as u16)
                && e.param1 == 0
        }),
        "WinA loser Left button must be rolled back when Mac wins race"
    );

    let winb_injected = drain_engine_inject(&mut eng_winb);
    // WinB rolled back WinB's Left button when WinA preempted, and rolled back WinA's Left+Right
    // buttons when Mac preempted WinA!
    let winb_left_rollbacks = winb_injected
        .iter()
        .filter(|e| {
            e.kind == INJECT_KIND_MOUSE_BTN
                && e.hid_usage == HidUsage(KvmMouseButton::Left as u16)
                && e.param1 == 0
        })
        .count();
    let winb_right_rollbacks = winb_injected
        .iter()
        .filter(|e| {
            e.kind == INJECT_KIND_MOUSE_BTN
                && e.hid_usage == HidUsage(KvmMouseButton::Right as u16)
                && e.param1 == 0
        })
        .count();
    assert!(winb_left_rollbacks >= 1, "WinB must roll back loser Left button");
    assert!(winb_right_rollbacks >= 1, "WinB must roll back WinA Right button");
    let _ = drain_engine_inject(&mut eng_mac);

    // --- 2. Drag Freeze (holder_buttons_mask != 0): 200 challenger moves across > 300 ms ---
    // Mac holds Left mouse button on focus host WinB.
    let t_drag_start = t_race + 30_000;
    clock.set_us(t_drag_start);
    eng_winb.on_remote_input_event(
        &mac,
        RemoteKvmEvent::MouseButton {
            button: KvmMouseButton::Left,
            is_down: true,
            buttons_mask_after: KvmMouseButton::Left.bit_mask(),
            unified_ts_us: t_drag_start,
            source_seq: 1,
            actor: ActorId::HUMAN,
        },
        t_drag_start,
    );
    let drag_down = drain_engine_inject(&mut eng_winb);
    assert_eq!(drag_down.len(), 1);
    assert_eq!(drag_down[0].kind, INJECT_KIND_MOUSE_BTN);
    assert_eq!(drag_down[0].param1, 1);

    // Send 200 challenger mouse moves across 400 ms (> 300 ms, past 150 ms idle timeout too!):
    // 100 from remote WinA + 100 local moves on focus host WinB.
    let mut local_swallowed = 0usize;
    let mut leaked_events = 0usize;
    let drag_step_us = 2_000i64; // 200 * 2 ms = 400 ms > 300 ms

    for i in 1..=200i64 {
        let t = t_drag_start + i * drag_step_us;
        clock.set_us(t);
        if i % 2 == 1 {
            // Remote challenger WinA relative mouse move
            eng_winb.on_remote_input_event(
                &win_a,
                RemoteKvmEvent::MouseMoveRel {
                    dx: 4,
                    dy: -2,
                    buttons_mask: 0,
                    unified_ts_us: t,
                    source_seq: 100 + i as u32,
                    actor: ActorId::HUMAN,
                },
                t,
            );
            leaked_events += drain_engine_inject(&mut eng_winb).len();
        } else {
            // Local challenger WinB relative mouse move
            let ev = LocalHidEvent {
                kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
                actor_kind: ActorKind::Human,
                dx: -3,
                dy: 5,
                host_mono_us: t,
                ..Default::default()
            };
            let out = eng_winb.on_local_hid_event(&ev, t);
            if out.disposition == HookDisposition::Swallow {
                local_swallowed += 1;
            }
            leaked_events += drain_engine_inject(&mut eng_winb).len();
        }
        eng_winb.tick(t, t);
    }

    let drag_elapsed_us = clock.now_us() - t_drag_start;
    assert!(drag_elapsed_us > 300_000, "drag freeze must span > 300 ms");
    assert_eq!(local_swallowed, 100, "100% of local challenger moves must be swallowed");
    assert_eq!(leaked_events, 0, "drag freeze must leak 0 challenger events");
    assert_eq!(
        eng_winb.snapshot_summary().motion_lease_holder,
        Some(mac.clone()),
        "holder must remain Mac throughout drag freeze"
    );

    // --- 3. Button release + 150,000 µs idle expiry + smooth challenger acquisition ---
    let t_release = clock.now_us() + 5_000;
    clock.set_us(t_release);
    eng_winb.on_remote_input_event(
        &mac,
        RemoteKvmEvent::MouseButton {
            button: KvmMouseButton::Left,
            is_down: false,
            buttons_mask_after: 0,
            unified_ts_us: t_release,
            source_seq: 2,
            actor: ActorId::HUMAN,
        },
        t_release,
    );
    let release_evs = drain_engine_inject(&mut eng_winb);
    assert_eq!(release_evs.len(), 1);
    assert_eq!(release_evs[0].param1, 0);

    // At +149,999 µs idle: Mac STILL holds lease; challenger is still swallowed.
    let t_before_expiry = t_release + MOTION_LEASE_IDLE_TIMEOUT_US - 1;
    clock.set_us(t_before_expiry);
    eng_winb.tick(t_before_expiry, t_before_expiry);
    assert_eq!(
        eng_winb.snapshot_summary().motion_lease_holder,
        Some(mac.clone())
    );

    // At +150,000 µs idle: lease expires cleanly!
    let t_expired = t_release + MOTION_LEASE_IDLE_TIMEOUT_US;
    clock.set_us(t_expired);
    eng_winb.tick(t_expired, t_expired);
    assert_eq!(eng_winb.snapshot_summary().motion_lease_holder, None);

    // Challenger WinA moves immediately -> acquires motion lock in 0 ms on first move!
    eng_winb.on_remote_input_event(
        &win_a,
        RemoteKvmEvent::MouseMoveRel {
            dx: 11,
            dy: 7,
            buttons_mask: 0,
            unified_ts_us: t_expired,
            source_seq: 500,
            actor: ActorId::HUMAN,
        },
        t_expired,
    );
    assert_eq!(
        eng_winb.snapshot_summary().motion_lease_holder,
        Some(win_a.clone())
    );
    let handoff = drain_engine_inject(&mut eng_winb);
    assert_eq!(handoff.len(), 1);
    assert_eq!(handoff[0].kind, INJECT_KIND_MOVE_REL);
    assert_eq!((handoff[0].param1, handoff[0].param2), (11, 7));
}

#[test]
fn sim_04_dual_keyboard_500_keys_bitwise_identical_and_single_kbd_fast_path() {
    let mac = host_mac();
    let win_a = host_win_a();
    let win_b = host_win_b();

    // --- 1. Single-keyboard 0.00 ms fast path verification ---
    {
        let nodes = vec![
            (mac.clone(), HostOsKind::MacOs),
            (win_a.clone(), HostOsKind::Windows),
            (win_b.clone(), HostOsKind::Windows),
        ];
        let mac_rank = HostPriorityRank::compute(&mac, &nodes);
        let wina_rank = HostPriorityRank::compute(&win_a, &nodes);
        let src_mac = KeySourceId::human(mac.clone());
        let src_wina = KeySourceId::human(win_a.clone());

        let mut q = UnifiedKeyMergeQueue::new();
        // Single active keyboard -> 0.00 ms DirectFastPath.
        let out_solo = q.enqueue(
            src_mac.clone(),
            HidUsage(HID_KEY_A),
            true,
            false,
            1_000_000,
            |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, 0, 1_000),
            1_000_000,
            8_000,
        );
        match out_solo {
            KeyMergeOutcome::DirectFastPath(e) => {
                assert_eq!(e.enqueue_mono_us, 1_000_000);
                assert_eq!(e.hid_usage, HidUsage(HID_KEY_A));
            }
            KeyMergeOutcome::Buffered(_) => panic!("expected 0.00 ms DirectFastPath"),
        }

        // Second keyboard becomes active within 500 ms -> enters co-active buffered mode.
        let out_co = q.enqueue(
            src_wina,
            HidUsage(HID_KEY_B),
            true,
            false,
            1_050_000,
            |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, wina_rank, 0, 1_000),
            1_050_000,
            8_000,
        );
        assert!(matches!(out_co, KeyMergeOutcome::Buffered(_)));
        let _ = q.drain_ready(1_060_000, 8_000);
        assert!(q.is_empty());

        // After WinA stays silent > 500 ms (500,001 µs), Mac automatically returns to 0.00 ms fast path!
        let t_after_silence = 1_050_000 + CO_ACTIVE_WINDOW_US + 1;
        let out_fast_again = q.enqueue(
            src_mac,
            HidUsage(HID_KEY_C),
            true,
            false,
            t_after_silence,
            |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, 1, 1_000),
            t_after_silence,
            8_000,
        );
        assert!(
            matches!(out_fast_again, KeyMergeOutcome::DirectFastPath(_)),
            "must return to 0.00 ms fast path when other keyboard silent > 500 ms"
        );

        // Also verify 0.00 ms immediate emission end-to-end on SymmetricKvmEngine.
        let mut solo_eng = SymmetricKvmEngine::new(win_b.clone(), HostOsKind::Windows);
        solo_eng.register_peer(mac.clone(), HostOsKind::MacOs);
        solo_eng.update_rtt_us(&mac, 8_000, true, 0);
        solo_eng.set_pool_mode(KvmPoolMode::PooledOpen, 1_000_000);
        solo_eng.on_remote_input_event(
            &mac,
            RemoteKvmEvent::Key {
                hid_usage: HidUsage(HID_KEY_A),
                is_down: true,
                is_repeat: false,
                unified_ts_us: 1_000_000,
                source_seq: 0,
                actor: ActorId::HUMAN,
            },
            1_000_000,
        );
        // Emitted immediately at the exact arrival timestamp with 0 tick/hold delay!
        let evs = drain_engine_inject(&mut solo_eng);
        assert_eq!(evs.len(), 1);
        assert_eq!(evs[0].kind, INJECT_KIND_KEY_HID);
        assert_eq!(evs[0].hid_usage, HidUsage(HID_KEY_A));
        assert_eq!(evs[0].param1, 1);
    }

    // --- 2. Dual-keyboard 500-keystroke co-active simulation across all 3 nodes ---
    // Each of the 3 nodes (Mac, WinA, WinB) runs its own SymmetricKvmEngine receiving the exact
    // same 500-keystroke stream (250 from Mac + 250 from WinA) over differently jittered links.
    // All 3 engines must converge to 100% bitwise-identical emitted InjectEvent sequences!
    let mut rng = SplitMix64::new(0x51A0_0004_0500_FEED);
    let clock = VirtualClock::new(2_000_000);

    // Configure 12 ms max RTT -> hold_window_us = clamp(6000 + 1500, 2000, 8000) = 7_500 µs.
    // Link one-way delays are 1.0–3.5 ms (strictly < 7.5 ms hold window), ensuring every
    // cross-link arrival falls inside the causal merge watermark while heavily reordering arrival!
    assert_eq!(UnifiedKeyMergeQueue::hold_window_us(12_000), 7_500);

    let mut eng_mac = SymmetricKvmEngine::new(mac.clone(), HostOsKind::MacOs);
    eng_mac.register_peer(win_a.clone(), HostOsKind::Windows);
    eng_mac.register_peer(win_b.clone(), HostOsKind::Windows);
    eng_mac.update_rtt_us(&win_a, 12_000, true, 0);
    eng_mac.update_rtt_us(&win_b, 12_000, true, 0);
    eng_mac.set_pool_mode(KvmPoolMode::PooledOpen, clock.now_us());
    eng_mac.set_focus_host(mac.clone(), clock.now_us());

    let mut eng_wina = SymmetricKvmEngine::new(win_a.clone(), HostOsKind::Windows);
    eng_wina.register_peer(mac.clone(), HostOsKind::MacOs);
    eng_wina.register_peer(win_b.clone(), HostOsKind::Windows);
    eng_wina.update_rtt_us(&mac, 12_000, true, 0);
    eng_wina.update_rtt_us(&win_b, 12_000, true, 0);
    eng_wina.set_pool_mode(KvmPoolMode::PooledOpen, clock.now_us());
    eng_wina.set_focus_host(win_a.clone(), clock.now_us());

    let mut eng_winb = SymmetricKvmEngine::new(win_b.clone(), HostOsKind::Windows);
    eng_winb.register_peer(mac.clone(), HostOsKind::MacOs);
    eng_winb.register_peer(win_a.clone(), HostOsKind::Windows);
    eng_winb.update_rtt_us(&mac, 12_000, true, 0);
    eng_winb.update_rtt_us(&win_a, 12_000, true, 0);
    eng_winb.set_pool_mode(KvmPoolMode::PooledOpen, clock.now_us());
    eng_winb.set_focus_host(win_b.clone(), clock.now_us());

    let mut link_mac_to_wina = SimLink::new(lossless_link(1_000, 2_000));
    let mut link_mac_to_winb = SimLink::new(lossless_link(1_500, 2_000));
    let mut link_wina_to_mac = SimLink::new(lossless_link(1_200, 2_000));
    let mut link_wina_to_winb = SimLink::new(lossless_link(800, 2_000));

    #[derive(Clone, Debug)]
    struct KeyDelivery {
        dst_idx: usize, // 0 = Mac, 1 = WinA, 2 = WinB
        from_mac: bool,
        hid_usage: HidUsage,
        is_down: bool,
        unified_ts_us: i64,
        source_seq: u32,
    }

    let mut queue: SimEventQueue<KeyDelivery> = SimEventQueue::new();
    let mut mac_seq = 0u32;
    let mut wina_seq = 0u32;

    // Warm up both keyboard sources into the 500 ms co-active state cleanly before the 500-key burst.
    let t_warm = clock.now_us();
    for &(from_mac, usage, is_down, ts) in &[
        (true, HidUsage(HID_KEY_A), true, t_warm),
        (true, HidUsage(HID_KEY_A), false, t_warm + 5_000),
        (false, HidUsage(HID_KEY_B), true, t_warm + 15_000),
        (false, HidUsage(HID_KEY_B), false, t_warm + 20_000),
    ] {
        let seq = if from_mac {
            let s = mac_seq;
            mac_seq += 1;
            s
        } else {
            let s = wina_seq;
            wina_seq += 1;
            s
        };
        for dst_idx in 0..3usize {
            let arr = if (from_mac && dst_idx == 0) || (!from_mac && dst_idx == 1) {
                ts
            } else {
                ts + 1_000
            };
            queue.push(
                arr,
                KeyDelivery {
                    dst_idx,
                    from_mac,
                    hid_usage: usage,
                    is_down,
                    unified_ts_us: ts,
                    source_seq: seq,
                },
            );
        }
    }

    let deliver_to_engine = |item: KeyDelivery,
                             arr_us: i64,
                             eng_mac: &mut SymmetricKvmEngine,
                             eng_wina: &mut SymmetricKvmEngine,
                             eng_winb: &mut SymmetricKvmEngine| {
        let src_host = if item.from_mac {
            host_mac()
        } else {
            host_win_a()
        };
        match (item.dst_idx, item.from_mac) {
            (0, true) => {
                let ev = LocalHidEvent {
                    kind: if item.is_down {
                        LOCAL_HID_KIND_KEY_DOWN
                    } else {
                        LOCAL_HID_KIND_KEY_UP
                    },
                    actor_kind: ActorKind::Human,
                    hid_usage: item.hid_usage,
                    host_mono_us: arr_us,
                    ..Default::default()
                };
                let _ = eng_mac.on_local_hid_event(&ev, item.unified_ts_us);
            }
            (1, false) => {
                let ev = LocalHidEvent {
                    kind: if item.is_down {
                        LOCAL_HID_KIND_KEY_DOWN
                    } else {
                        LOCAL_HID_KIND_KEY_UP
                    },
                    actor_kind: ActorKind::Human,
                    hid_usage: item.hid_usage,
                    host_mono_us: arr_us,
                    ..Default::default()
                };
                let _ = eng_wina.on_local_hid_event(&ev, item.unified_ts_us);
            }
            (0, false) => eng_mac.on_remote_input_event(
                &src_host,
                RemoteKvmEvent::Key {
                    hid_usage: item.hid_usage,
                    is_down: item.is_down,
                    is_repeat: false,
                    unified_ts_us: item.unified_ts_us,
                    source_seq: item.source_seq,
                    actor: ActorId::HUMAN,
                },
                arr_us,
            ),
            (1, true) => eng_wina.on_remote_input_event(
                &src_host,
                RemoteKvmEvent::Key {
                    hid_usage: item.hid_usage,
                    is_down: item.is_down,
                    is_repeat: false,
                    unified_ts_us: item.unified_ts_us,
                    source_seq: item.source_seq,
                    actor: ActorId::HUMAN,
                },
                arr_us,
            ),
            (2, _) => eng_winb.on_remote_input_event(
                &src_host,
                RemoteKvmEvent::Key {
                    hid_usage: item.hid_usage,
                    is_down: item.is_down,
                    is_repeat: false,
                    unified_ts_us: item.unified_ts_us,
                    source_seq: item.source_seq,
                    actor: ActorId::HUMAN,
                },
                arr_us,
            ),
            _ => unreachable!(),
        }
    };

    let t_warm_done = t_warm + 40_000;
    while let Some((arr_us, item)) = queue.pop_due(t_warm_done) {
        deliver_to_engine(item, arr_us, &mut eng_mac, &mut eng_wina, &mut eng_winb);
    }
    eng_mac.tick(t_warm_done, t_warm_done);
    eng_wina.tick(t_warm_done, t_warm_done);
    eng_winb.tick(t_warm_done, t_warm_done);
    let _ = drain_engine_inject(&mut eng_mac);
    let _ = drain_engine_inject(&mut eng_wina);
    let _ = drain_engine_inject(&mut eng_winb);

    // Build 500 interleaved keystrokes: 250 from Mac (125 pairs) + 250 from WinA (125 pairs).
    // Use disjoint letter ranges for Mac (0x04..0x10) vs WinA (0x11..0x1D) on ties so exact-tie
    // winner ordering is unambiguously verifiable, plus overlapping LeftShift/LeftCtrl holds!
    let t_burst_start = t_warm_done + 10_000;
    let mut exact_tie_pairs: Vec<(u16, u16)> = Vec::new();
    let mut mac_count = 0usize;
    let mut wina_count = 0usize;

    for pair_idx in 0..125usize {
        let base_t = t_burst_start + (pair_idx as i64) * 6_000;
        let is_exact_tie = pair_idx % 5 == 0;
        let is_shift_pair = pair_idx % 10 == 3;
        let is_ctrl_pair = pair_idx % 10 == 7;

        let mac_usage = if is_shift_pair {
            HidUsage(HID_MOD_LEFT_SHIFT)
        } else if is_ctrl_pair {
            HidUsage(HID_MOD_LEFT_CTRL)
        } else {
            HidUsage(0x0004 + (pair_idx % 13) as u16) // A..M
        };

        let wina_usage = if is_shift_pair {
            HidUsage(HID_MOD_LEFT_SHIFT)
        } else if is_ctrl_pair {
            HidUsage(HID_MOD_LEFT_CTRL)
        } else {
            HidUsage(0x0011 + (pair_idx % 13) as u16) // N..Z
        };

        let (mac_down_ts, wina_down_ts) = if is_exact_tie {
            exact_tie_pairs.push((mac_usage.0, wina_usage.0));
            (base_t, base_t)
        } else if pair_idx % 2 == 0 {
            (base_t, base_t + 2_200)
        } else {
            (base_t + 2_200, base_t)
        };
        let mac_up_ts = mac_down_ts + 2_500;
        let wina_up_ts = wina_down_ts + 2_800;

        let schedule_key = |queue: &mut SimEventQueue<KeyDelivery>,
                            from_mac: bool,
                            usage: HidUsage,
                            is_down: bool,
                            ts: i64,
                            seq: u32,
                            l_m2a: &mut SimLink,
                            l_m2b: &mut SimLink,
                            l_a2m: &mut SimLink,
                            l_a2b: &mut SimLink,
                            rng: &mut SplitMix64| {
            for dst_idx in 0..3usize {
                let arr_us = match (from_mac, dst_idx) {
                    (true, 0) | (false, 1) => ts,
                    (true, 1) => {
                        let LinkDelivery::Deliver { delay_us, .. } = l_m2a.sample_one_way(ts, rng)
                        else {
                            panic!("lossless link");
                        };
                        ts + delay_us
                    }
                    (true, 2) => {
                        let LinkDelivery::Deliver { delay_us, .. } = l_m2b.sample_one_way(ts, rng)
                        else {
                            panic!("lossless link");
                        };
                        ts + delay_us
                    }
                    (false, 0) => {
                        let LinkDelivery::Deliver { delay_us, .. } = l_a2m.sample_one_way(ts, rng)
                        else {
                            panic!("lossless link");
                        };
                        ts + delay_us
                    }
                    (false, 2) => {
                        let LinkDelivery::Deliver { delay_us, .. } = l_a2b.sample_one_way(ts, rng)
                        else {
                            panic!("lossless link");
                        };
                        ts + delay_us
                    }
                    _ => unreachable!(),
                };
                queue.push(
                    arr_us,
                    KeyDelivery {
                        dst_idx,
                        from_mac,
                        hid_usage: usage,
                        is_down,
                        unified_ts_us: ts,
                        source_seq: seq,
                    },
                );
            }
        };

        // Schedule Mac down & up
        let s_m_dn = mac_seq;
        mac_seq += 1;
        schedule_key(
            &mut queue,
            true,
            mac_usage,
            true,
            mac_down_ts,
            s_m_dn,
            &mut link_mac_to_wina,
            &mut link_mac_to_winb,
            &mut link_wina_to_mac,
            &mut link_wina_to_winb,
            &mut rng,
        );
        let s_m_up = mac_seq;
        mac_seq += 1;
        schedule_key(
            &mut queue,
            true,
            mac_usage,
            false,
            mac_up_ts,
            s_m_up,
            &mut link_mac_to_wina,
            &mut link_mac_to_winb,
            &mut link_wina_to_mac,
            &mut link_wina_to_winb,
            &mut rng,
        );
        mac_count += 2;

        // Schedule WinA down & up
        let s_a_dn = wina_seq;
        wina_seq += 1;
        schedule_key(
            &mut queue,
            false,
            wina_usage,
            true,
            wina_down_ts,
            s_a_dn,
            &mut link_mac_to_wina,
            &mut link_mac_to_winb,
            &mut link_wina_to_mac,
            &mut link_wina_to_winb,
            &mut rng,
        );
        let s_a_up = wina_seq;
        wina_seq += 1;
        schedule_key(
            &mut queue,
            false,
            wina_usage,
            false,
            wina_up_ts,
            s_a_up,
            &mut link_mac_to_wina,
            &mut link_mac_to_winb,
            &mut link_wina_to_mac,
            &mut link_wina_to_winb,
            &mut rng,
        );
        wina_count += 2;
    }

    assert_eq!(mac_count, 250);
    assert_eq!(wina_count, 250);
    assert_eq!(exact_tie_pairs.len(), 25);

    // Step through the entire burst chronologically with 2 ms periodic ticks and collect outputs.
    let mut emitted_mac: Vec<InjectEvent> = Vec::with_capacity(512);
    let mut emitted_wina: Vec<InjectEvent> = Vec::with_capacity(512);
    let mut emitted_winb: Vec<InjectEvent> = Vec::with_capacity(512);

    let burst_end = t_burst_start + 125 * 6_000 + 30_000;
    let mut tick_t = t_burst_start;
    while tick_t <= burst_end {
        while let Some((arr_us, item)) = queue.pop_due(tick_t) {
            deliver_to_engine(item, arr_us, &mut eng_mac, &mut eng_wina, &mut eng_winb);
        }
        eng_mac.tick(tick_t, tick_t);
        eng_wina.tick(tick_t, tick_t);
        eng_winb.tick(tick_t, tick_t);
        emitted_mac.extend(drain_engine_inject(&mut eng_mac));
        emitted_wina.extend(drain_engine_inject(&mut eng_wina));
        emitted_winb.extend(drain_engine_inject(&mut eng_winb));
        tick_t += 2_000;
    }
    assert!(queue.is_empty());

    // 100% bitwise-identical emitted InjectEvent sequence across ALL 3 nodes!
    assert_eq!(emitted_mac.len(), emitted_wina.len());
    assert_eq!(emitted_wina.len(), emitted_winb.len());
    assert_eq!(
        emitted_mac, emitted_wina,
        "Mac and WinA must emit bitwise-identical keystroke sequences"
    );
    assert_eq!(
        emitted_wina, emitted_winb,
        "WinA and WinB must emit bitwise-identical keystroke sequences"
    );

    // All 500 keystrokes accounted for (25 overlapping modifier pairs coalesce duplicate down/up
    // via OR ref-count, so emitted OS events = 500 - 2 * 25 = 450).
    assert_eq!(emitted_mac.len(), 450);

    // Verify all 25 exact-timestamp ties were won by Mac strictly before WinA!
    let mut scan_idx = 0usize;
    for (mac_u, wina_u) in &exact_tie_pairs {
        let mac_pos = emitted_mac[scan_idx..]
            .iter()
            .position(|e| e.hid_usage == HidUsage(*mac_u) && e.param1 == 1)
            .expect("Mac tie key-down present")
            + scan_idx;
        let wina_pos = emitted_mac[scan_idx..]
            .iter()
            .position(|e| e.hid_usage == HidUsage(*wina_u) && e.param1 == 1)
            .expect("WinA tie key-down present")
            + scan_idx;
        assert!(
            mac_pos < wina_pos,
            "Mac (0x{mac_u:02x} @ {mac_pos}) must strictly precede WinA (0x{wina_u:02x} @ {wina_pos}) on exact-timestamp tie"
        );
        scan_idx = wina_pos + 1;
    }

    // Zero stuck keys or residual modifiers on any node after burst completes.
    assert!(!eng_mac.key_tracker().has_any_held_keys());
    assert!(!eng_wina.key_tracker().has_any_held_keys());
    assert!(!eng_winb.key_tracker().has_any_held_keys());
}

#[test]
fn sim_04_disconnect_1500ms_watchdog_zero_stuck_keys_and_3x_esc_reclaim() {
    let mac = host_mac();
    let win_a = host_win_a();
    let src_mac = KeySourceId::human(mac.clone());
    let src_wina = KeySourceId::human(win_a.clone());

    let mut engine = SymmetricKvmEngine::new(win_a.clone(), HostOsKind::Windows);
    engine.register_peer(mac.clone(), HostOsKind::MacOs);
    engine.update_rtt_us(&mac, 1_000, true, 0);
    engine.set_pool_mode(KvmPoolMode::PooledOpen, 1_000_000);
    engine.set_focus_host(win_a.clone(), 1_000_000);

    // --- 1. 1,500 ms disconnect watchdog preserving local human LeftShift ---
    let t0 = 1_000_000i64;
    // Remote peer Mac holds A, S, and LeftShift.
    for (seq, usage) in [HID_KEY_A, HID_KEY_S, HID_MOD_LEFT_SHIFT]
        .into_iter()
        .enumerate()
    {
        engine.on_remote_input_event(
            &mac,
            RemoteKvmEvent::Key {
                hid_usage: HidUsage(usage),
                is_down: true,
                is_repeat: false,
                unified_ts_us: t0 + (seq as i64) * 100,
                source_seq: seq as u32,
                actor: ActorId::HUMAN,
            },
            t0 + (seq as i64) * 100,
        );
    }

    // Local human ALSO presses and holds LeftShift.
    let local_shift_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
        host_mono_us: t0 + 1_000,
        ..Default::default()
    };
    let _ = engine.on_local_hid_event(&local_shift_down, t0 + 1_000);

    // Flush co-active key merge queue and record final heartbeat from Mac at t_last_hb.
    let t_last_hb = t0 + 20_000;
    engine.tick(t_last_hb, t_last_hb);
    engine.on_remote_heartbeat(&mac, t_last_hb);
    let _ = drain_engine_inject(&mut engine);

    assert!(engine.key_tracker().is_held_by(&src_mac, HidUsage(HID_KEY_A)));
    assert!(engine.key_tracker().is_held_by(&src_mac, HidUsage(HID_KEY_S)));
    assert!(engine
        .key_tracker()
        .is_held_by(&src_mac, HidUsage(HID_MOD_LEFT_SHIFT)));
    assert!(engine
        .key_tracker()
        .is_held_by(&src_wina, HidUsage(HID_MOD_LEFT_SHIFT)));
    assert_eq!(
        engine
            .key_tracker()
            .modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)),
        2
    );

    // Drop peer heartbeats: at +1,499,000 µs peer keys MUST still be held.
    let t_pre_wd = t_last_hb + KVM_WATCHDOG_TIMEOUT_US - 1_000;
    engine.tick(t_pre_wd, t_pre_wd);
    assert_eq!(engine.inject_queue_len(), 0);
    assert_eq!(engine.snapshot_summary().watchdog_sweep_count, 0);
    assert!(engine.key_tracker().is_injected_in_os(HidUsage(HID_KEY_A)));
    assert!(engine.key_tracker().is_injected_in_os(HidUsage(HID_KEY_S)));

    // At +1,500,000 µs: watchdog fires per-source KeyUpSweep for Mac (A & S released, LeftShift kept!).
    let t_wd = t_last_hb + KVM_WATCHDOG_TIMEOUT_US;
    engine.tick(t_wd, t_wd);
    assert_eq!(engine.snapshot_summary().watchdog_sweep_count, 1);

    let swept = drain_engine_inject(&mut engine);
    let swept_usages: Vec<(u16, i32)> = swept.iter().map(|e| (e.hid_usage.0, e.param1)).collect();
    assert_eq!(
        swept_usages,
        vec![(HID_KEY_A, 0), (HID_KEY_S, 0)],
        "watchdog must release Mac's A and S while preserving human LeftShift"
    );
    assert!(!engine.key_tracker().is_injected_in_os(HidUsage(HID_KEY_A)));
    assert!(!engine.key_tracker().is_injected_in_os(HidUsage(HID_KEY_S)));
    assert!(!engine
        .key_tracker()
        .is_held_by(&src_mac, HidUsage(HID_MOD_LEFT_SHIFT)));
    assert!(
        engine
            .key_tracker()
            .is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)),
        "LeftShift must stay pressed while local human holds it"
    );
    assert_eq!(
        engine
            .key_tracker()
            .modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)),
        1
    );

    // Local human releases LeftShift -> aggregate OS modifier state returns to clean zero.
    let t_rel_shift = t_wd + 10_000;
    let local_shift_up = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_UP,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
        host_mono_us: t_rel_shift,
        ..Default::default()
    };
    let _ = engine.on_local_hid_event(&local_shift_up, t_rel_shift);
    assert_eq!(engine.key_tracker().union_modifiers_mask(), 0);
    assert!(!engine
        .key_tracker()
        .is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)));
    assert!(!engine.key_tracker().has_any_held_keys());

    // --- 2. Hardcoded 3xEsc within 800 ms (auto-repeats ignored) ---
    let t_esc_base = t_rel_shift + 100_000;
    // Have remote peer hold key 'D' so we verify full key sweep on 3xEsc.
    engine.on_remote_input_event(
        &mac,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(HID_KEY_D),
            is_down: true,
            is_repeat: false,
            unified_ts_us: t_esc_base - 10_000,
            source_seq: 99,
            actor: ActorId::HUMAN,
        },
        t_esc_base - 10_000,
    );
    let _ = drain_engine_inject(&mut engine);
    engine.set_focus_host(mac.clone(), t_esc_base - 5_000);

    // 1st physical Esc down
    let esc_1 = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_USAGE_ESCAPE),
        flags: 0,
        host_mono_us: t_esc_base,
        ..Default::default()
    };
    assert!(!engine.on_local_hid_event(&esc_1, t_esc_base).emergency_reclaim);

    // 5 auto-repeat Esc events -> MUST NOT falsely trigger reclaim!
    for r in 1..=5i64 {
        let rep = LocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: ActorKind::Human,
            hid_usage: HidUsage(HID_USAGE_ESCAPE),
            flags: LOCAL_HID_FLAG_KEY_REPEAT,
            host_mono_us: t_esc_base + r * 30_000,
            ..Default::default()
        };
        let out = engine.on_local_hid_event(&rep, t_esc_base + r * 30_000);
        assert!(
            !out.emergency_reclaim,
            "auto-repeat Esc #{r} must not trigger emergency reclaim"
        );
        assert_eq!(engine.snapshot_summary().pool_mode, KvmPoolMode::PooledOpen);
    }

    // 2nd distinct Esc down at +250 ms
    let esc_2 = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_USAGE_ESCAPE),
        flags: 0,
        host_mono_us: t_esc_base + 250_000,
        ..Default::default()
    };
    assert!(
        !engine
            .on_local_hid_event(&esc_2, t_esc_base + 250_000)
            .emergency_reclaim
    );

    // 3rd distinct Esc down at +500 ms (<= 800 ms window) -> immediate Locked + full key sweep!
    let esc_3 = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_USAGE_ESCAPE),
        flags: 0,
        host_mono_us: t_esc_base + 500_000,
        ..Default::default()
    };
    let out_3 = engine.on_local_hid_event(&esc_3, t_esc_base + 500_000);
    assert!(out_3.emergency_reclaim);
    assert_eq!(out_3.disposition, HookDisposition::PassThrough);
    assert!(matches!(
        out_3.outbound_event,
        Some(KvmOutboundEvent::KeyUpSweep { .. })
    ));
    assert_eq!(engine.snapshot_summary().pool_mode, KvmPoolMode::Locked);
    assert_eq!(engine.snapshot_summary().active_focus_host_id, win_a);
    assert!(!engine.key_tracker().has_any_held_keys());

    let esc_swept = drain_engine_inject(&mut engine);
    assert!(
        esc_swept
            .iter()
            .any(|e| e.kind == INJECT_KIND_KEY_HID && e.hid_usage == HidUsage(HID_KEY_D) && e.param1 == 0),
        "3xEsc must sweep all held keys including remote 'D'"
    );

    // --- 3. MD_SELF_INJECTED_MAGIC (0x4D494453) ALWAYS returns PassThrough ---
    let t_mids = t_esc_base + 1_000_000;
    engine.set_pool_mode(KvmPoolMode::PooledOpen, t_mids);
    engine.set_focus_host(mac.clone(), t_mids);

    for &(kind, usage, dx, dy) in &[
        (LOCAL_HID_KIND_MOUSE_MOVE_REL, 0u16, 12i32, -4i32),
        (LOCAL_HID_KIND_MOUSE_BTN, KvmMouseButton::Left as u16, 0, 0),
        (LOCAL_HID_KIND_KEY_DOWN, HID_KEY_A, 0, 0),
        (LOCAL_HID_KIND_KEY_DOWN, HID_USAGE_ESCAPE, 0, 0),
    ] {
        let ev = LocalHidEvent {
            kind,
            actor_kind: ActorKind::Human,
            hid_usage: HidUsage(usage),
            x: 1,
            dx,
            dy,
            flags: MD_SELF_INJECTED_MAGIC,
            host_mono_us: t_mids + 1_000,
            ..Default::default()
        };
        let out = engine.on_local_hid_event(&ev, t_mids + 1_000);
        assert_eq!(
            out.disposition,
            HookDisposition::PassThrough,
            "MD_SELF_INJECTED_MAGIC must always return PassThrough"
        );
        assert!(!out.emergency_reclaim);
        assert!(out.outbound_event.is_none());
    }

    // --- 4. Benchmark 1,000 consecutive 1000 Hz mouse events: P99 < 1,500 µs (1.5 ms) ---
    let mut sender = SymmetricKvmEngine::new(mac.clone(), HostOsKind::MacOs);
    sender.register_peer(win_a.clone(), HostOsKind::Windows);
    sender.update_rtt_us(&win_a, 800, true, 0);
    sender.set_pool_mode(KvmPoolMode::PooledOpen, 10_000_000);
    sender.set_focus_host(win_a.clone(), 10_000_000);

    let mut receiver = SymmetricKvmEngine::new(win_a.clone(), HostOsKind::Windows);
    receiver.register_peer(mac.clone(), HostOsKind::MacOs);
    receiver.update_rtt_us(&mac, 800, true, 0);
    receiver.set_pool_mode(KvmPoolMode::PooledOpen, 10_000_000);
    receiver.set_focus_host(win_a.clone(), 10_000_000);

    let mut latencies_us = Vec::with_capacity(1_000);
    let mut pop_buf = [empty_inject_event(); 8];
    let mut total_popped = 0usize;

    for i in 0..1_000i64 {
        let ts = 10_000_000 + i * 1_000; // 1000 Hz cadence
        let ev = LocalHidEvent {
            kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
            actor_kind: ActorKind::Human,
            dx: ((i % 7) - 3) as i32 | 1,
            dy: ((i % 5) - 2) as i32,
            flags: 0,
            host_mono_us: ts,
            ..Default::default()
        };

        let start = Instant::now();
        let out = sender.on_local_hid_event(&ev, ts);
        if let Some(KvmOutboundEvent::InputEvent {
            event,
            unified_ts_us,
            source_seq,
            ..
        }) = out.outbound_event
        {
            receiver.on_remote_input_event(
                &mac,
                RemoteKvmEvent::MouseMoveRel {
                    dx: event.val_x,
                    dy: event.val_y,
                    buttons_mask: 0,
                    unified_ts_us,
                    source_seq,
                    actor: ActorId::HUMAN,
                },
                ts,
            );
        }
        total_popped += receiver.pop_inject_batch(&mut pop_buf);
        let elapsed_us = start.elapsed().as_nanos() as i64 / 1_000;
        latencies_us.push(elapsed_us);
    }

    assert_eq!(total_popped, 1_000);
    let p99_us = percentile_i64(&mut latencies_us, 99.0);
    assert!(
        p99_us < 1_500,
        "1000 Hz mouse hot-path P99 latency {p99_us} µs exceeded 1,500 µs (1.5 ms) SLA"
    );
}

// ===========================================================================
// Part B: SIM-08 — Phase 5 Zero-Trust AI Agent Gate, < 1 ms Human Preemption,
//         Winlogon Freeze & Keyed-BLAKE3 Audit Chain
// ===========================================================================

#[test]
fn sim_08_factory_off_default_remote_escalation_blocked_and_zero_cap_bits() {
    // Request all Phase 5 bits (32..=35) in config to prove CoreRuntime strips them strictly to 0.
    let phase5_bits = CapabilityFlags::CAP_SCREEN_CAPTURE
        | CapabilityFlags::CAP_UI_TREE
        | CapabilityFlags::CAP_AGENT_CONTROL
        | CapabilityFlags::CAP_VIRTUAL_DISPLAY;
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3 | phase5_bits);

    let snap = rt.snapshot();
    assert_eq!(
        snap.active_agent_session.auth_level,
        AgentAuthLevel::Off as u8
    );
    assert_eq!(
        snap.active_agent_session.state,
        AgentSessionState::Idle as u8
    );
    assert_eq!(
        snap.capability_flags & phase5_bits.bits(),
        0,
        "Phase 5 capability bits 32-35 must be strictly 0"
    );

    // RemotePeer & AiAgent escalation intents (even with USER_CONFIRMED bit forged) MUST be blocked!
    for &origin in &[MdIntentOrigin::RemotePeer, MdIntentOrigin::AiAgent] {
        for &confirmed in &[0u32, MD_INTENT_FLAG_USER_CONFIRMED] {
            let intent = RuntimeIntent {
                kind: MdIntentKind::AgentSetAuthLevel,
                flags: (origin as u32) | confirmed,
                int_arg0: AgentAuthLevel::Interactive as i64,
                int_arg1: 0,
                payload: Vec::new(),
            };
            assert!(
                matches!(rt.dispatch_intent(&intent), Err(RuntimeError::PermissionDenied(_))),
                "escalation from {origin:?} (flags={confirmed:#x}) must be denied"
            );
        }
    }

    // LocalUi WITHOUT MD_INTENT_FLAG_USER_CONFIRMED must also be blocked.
    assert!(matches!(
        rt.dispatch_intent(&RuntimeIntent {
            kind: MdIntentKind::AgentSetAuthLevel,
            flags: MdIntentOrigin::LocalUi as u32,
            int_arg0: AgentAuthLevel::Interactive as i64,
            int_arg1: 0,
            payload: Vec::new(),
        }),
        Err(RuntimeError::PermissionDenied(_))
    ));
    assert_eq!(
        rt.snapshot().active_agent_session.auth_level,
        AgentAuthLevel::Off as u8
    );

    // AI input submission in Off -> PermissionDenied.
    let ai_click = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_BTN,
        actor_kind: ActorKind::AiAgent,
        hid_usage: HidUsage(KvmMouseButton::Left as u16),
        x: 1,
        host_mono_us: clock.now_us(),
        ..Default::default()
    };
    assert!(matches!(
        rt.agent_submit_input(1, 42, ai_click, clock.now_us()),
        Err(RuntimeError::PermissionDenied(_))
    ));

    // Raise to ObserveOnly via LocalUi + USER_CONFIRMED and grant observe-only lease.
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::ObserveOnly as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .expect("LocalUi confirmed ObserveOnly succeeds");

    let (obs_lease, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: Some(10),
                actor_short_id: Some(42),
                agent_id: "claude-agent".into(),
                agent_name: "Claude Agent".into(),
                source_host_id: Some(HOST_WINA_STR.into()),
                target_host_id: Some(HOST_MAC_STR.into()),
                target_display_key: "DEL-27".into(),
                interactive: false,
            },
            clock.now_us(),
        )
        .expect("grant ObserveOnly lease");
    assert_eq!(obs_lease.state, AgentSessionState::ObserveOnly);

    // AI input submission in ObserveOnly -> PermissionDenied!
    assert!(matches!(
        rt.agent_submit_input(10, 42, ai_click, clock.advance_us(1_000)),
        Err(RuntimeError::PermissionDenied(_))
    ));
    // Capability bits 32-35 remain strictly 0 even after ObserveOnly activation.
    assert_eq!(rt.snapshot().capability_flags & phase5_bits.bits(), 0);
}

#[test]
fn sim_08_50hz_agent_click_stream_human_preemption_sub_1ms_preserves_human_shift() {
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3);
    rt.kvm_register_peer(host_win_a(), HostOsKind::Windows)
        .expect("register peer");

    // 1. Human presses & holds LeftShift (0xE1) before AI lease activates.
    let t_shift = clock.now_us();
    let human_shift_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
        flags: 0,
        host_mono_us: t_shift,
        ..Default::default()
    };
    let shift_res = rt.kvm_on_local_hid_event(human_shift_down);
    assert_eq!(shift_res.disposition, HookDisposition::PassThrough);
    assert!(!shift_res.human_preemption);

    // 2. Local UI with USER_CONFIRMED enables Interactive and grants active AI lease (actor=42).
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::Interactive as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .expect("enable Interactive");

    let (lease, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: Some(100),
                actor_short_id: Some(42),
                agent_id: "claude-agent".into(),
                agent_name: "Claude Agent".into(),
                source_host_id: Some(HOST_WINA_STR.into()),
                target_host_id: Some(HOST_MAC_STR.into()),
                target_display_key: "DEL-27".into(),
                interactive: true,
            },
            clock.advance_us(1_000),
        )
        .expect("grant active Interactive lease");
    assert_eq!(lease.lease_id, 100);
    assert_eq!(lease.actor.short_id, 42);
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::Active as u8
    );
    assert_eq!(
        rt.snapshot().active_agent_session.agent_name,
        "Claude Agent"
    );

    // 3. AI Agent holds KeyC (0x06) + shared LeftShift (0xE1) and drives a 50 Hz click stream
    //    (10 clicks @ 20 ms intervals; click #10 remains held when human preempts!).
    let t_keyc = clock.advance_us(1_000);
    let agent_keyc_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::AiAgent,
        hid_usage: HidUsage(HID_KEY_C),
        host_mono_us: t_keyc,
        ..Default::default()
    };
    let (grew_c, _) = rt
        .agent_submit_input(100, 42, agent_keyc_down, t_keyc)
        .expect("agent KeyC down");
    assert!(grew_c);

    let t_agent_shift = clock.advance_us(500);
    let agent_shift_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::AiAgent,
        hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
        host_mono_us: t_agent_shift,
        ..Default::default()
    };
    let _ = rt
        .agent_submit_input(100, 42, agent_shift_down, t_agent_shift)
        .expect("agent LeftShift down");

    for click_idx in 0..10u32 {
        let t_down = clock.advance_us(20_000); // 50 Hz = 20 ms cadence
        let btn_down = LocalHidEvent {
            kind: LOCAL_HID_KIND_MOUSE_BTN,
            actor_kind: ActorKind::AiAgent,
            hid_usage: HidUsage(KvmMouseButton::Left as u16),
            x: 1, // ButtonDown
            host_mono_us: t_down,
            ..Default::default()
        };
        let (grew_dn, _) = rt
            .agent_submit_input(100, 42, btn_down, t_down)
            .expect("agent click down");
        assert!(grew_dn);

        // Release clicks 0..9 cleanly; keep click #9 (the 10th click) pressed to test button rollback!
        if click_idx < 9 {
            let t_up = t_down + 5_000;
            let btn_up = LocalHidEvent {
                kind: LOCAL_HID_KIND_MOUSE_BTN,
                actor_kind: ActorKind::AiAgent,
                hid_usage: HidUsage(KvmMouseButton::Left as u16),
                x: 0, // ButtonUp
                host_mono_us: t_up,
                ..Default::default()
            };
            let (grew_up, _) = rt
                .agent_submit_input(100, 42, btn_up, t_up)
                .expect("agent click up");
            assert!(grew_up);
        }
    }

    // Drain pre-preemption agent events so only the preemption sweep remains to inspect.
    let pre_events = drain_runtime_inject(&rt);
    assert!(pre_events.len() >= 20);

    // 4. Physical human mouse nudge (dx = 2, dy = 0) -> measure wall-clock preemption < 1.0 ms!
    let t_preempt = clock.advance_us(2_000);
    let human_nudge = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 2,
        dy: 0,
        flags: 0,
        host_mono_us: t_preempt,
        ..Default::default()
    };

    let wall_start = Instant::now();
    let preempt_res = rt.kvm_on_local_hid_event(human_nudge);
    let preempt_elapsed = wall_start.elapsed();

    assert!(
        preempt_elapsed < Duration::from_millis(1),
        "human preemption took {preempt_elapsed:?}, exceeding 1.0 ms hard SLA"
    );
    assert!(preempt_res.human_preemption);
    assert!(preempt_res.inject_queue_grew);
    assert_eq!(preempt_res.disposition, HookDisposition::PassThrough);
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::PausedByHuman as u8
    );

    // 5. Inspect swept batch: ONLY AI Agent's KeyC + held Left button released; human LeftShift preserved!
    let swept = drain_runtime_inject(&rt);
    assert!(
        swept.iter().any(|e| {
            e.kind == INJECT_KIND_KEY_HID
                && e.hid_usage == HidUsage(HID_KEY_C)
                && e.param1 == 0
                && e.actor_id_short == 42
        }),
        "AI Agent's KeyC must be swept on human preemption"
    );
    assert!(
        swept.iter().any(|e| {
            e.kind == INJECT_KIND_MOUSE_BTN
                && e.hid_usage == HidUsage(KvmMouseButton::Left as u16)
                && e.param1 == 0
                && e.actor_id_short == 42
        }),
        "AI Agent's held Left mouse button must be rolled back on human preemption"
    );
    assert!(
        !swept
            .iter()
            .any(|e| e.kind == INJECT_KIND_KEY_HID && e.hid_usage == HidUsage(HID_MOD_LEFT_SHIFT)),
        "human's held LeftShift MUST NOT be released when sweeping AI Agent!"
    );

    // 6. Subsequent AI inputs rejected until explicit LocalUi + USER_CONFIRMED resume.
    assert!(matches!(
        rt.agent_submit_input(100, 42, agent_keyc_down, clock.advance_us(1_000)),
        Err(RuntimeError::PermissionDenied(_))
    ));
    // Unconfirmed resume rejected.
    assert!(matches!(
        rt.dispatch_intent(&RuntimeIntent {
            kind: MdIntentKind::AgentResumeSession,
            flags: MdIntentOrigin::LocalUi as u32,
            int_arg0: 0,
            int_arg1: 0,
            payload: Vec::new(),
        }),
        Err(RuntimeError::PermissionDenied(_))
    ));
    // RemotePeer resume rejected.
    assert!(matches!(
        rt.dispatch_intent(&RuntimeIntent {
            kind: MdIntentKind::AgentResumeSession,
            flags: (MdIntentOrigin::RemotePeer as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: 0,
            int_arg1: 0,
            payload: Vec::new(),
        }),
        Err(RuntimeError::PermissionDenied(_))
    ));
    // Still rejected before confirmed resume.
    assert!(matches!(
        rt.agent_submit_input(100, 42, agent_keyc_down, clock.advance_us(1_000)),
        Err(RuntimeError::PermissionDenied(_))
    ));

    // LocalUi + USER_CONFIRMED explicitly resumes -> AI inputs work again!
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentResumeSession,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: 0,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .expect("confirmed LocalUi resume succeeds");
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::Active as u8
    );
    let (resumed_grew, _) = rt
        .agent_submit_input(100, 42, agent_keyc_down, clock.advance_us(1_000))
        .expect("AI input allowed after confirmed resume");
    assert!(resumed_grew);
}

#[test]
fn sim_08_sensitive_boundary_winlogon_freeze_and_blake3_audit_tamper_detection() {
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3);
    rt.kvm_register_peer(host_win_a(), HostOsKind::Windows)
        .expect("register peer");

    // Enable Interactive and grant active lease.
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::Interactive as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .expect("enable Interactive");

    let (lease, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: Some(77),
                actor_short_id: Some(99),
                agent_id: "claude-agent".into(),
                agent_name: "Claude Agent".into(),
                source_host_id: Some(HOST_WINA_STR.into()),
                target_host_id: Some(HOST_MAC_STR.into()),
                target_display_key: "DEL-27".into(),
                interactive: true,
            },
            clock.advance_us(1_000),
        )
        .expect("grant lease");
    assert_eq!(lease.lease_id, 77);

    // Helper: have AI hold `key_usage`, fire `boundary`, assert AwaitingConfirm + sweep + denial,
    // then optionally resume via LocalUi + USER_CONFIRMED.
    for &(boundary, detail, key_usage, resume_after) in &[
        (
            SensitiveBoundaryKind::Winlogon,
            "DesktopChanged(Winlogon UAC)",
            HID_KEY_A,
            true,
        ),
        (
            SensitiveBoundaryKind::SecureEventInput,
            "macOS IsSecureEventInputEnabled",
            HID_KEY_B,
            true,
        ),
        (
            SensitiveBoundaryKind::PasswordField,
            "UIA IsPassword=true",
            HID_KEY_D,
            false,
        ),
    ] {
        let t_key = clock.advance_us(2_000);
        let key_ev = LocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: ActorKind::AiAgent,
            hid_usage: HidUsage(key_usage),
            host_mono_us: t_key,
            ..Default::default()
        };
        let (grew_in, _) = rt
            .agent_submit_input(77, 99, key_ev, t_key)
            .expect("agent key down while Active");
        assert!(grew_in);
        let _ = drain_runtime_inject(&rt);

        // Fire sensitive boundary signal!
        let (grew_sweep, changed, _) = rt
            .agent_notify_sensitive_boundary(boundary, detail, clock.advance_us(1_000))
            .expect("notify sensitive boundary");
        assert!(grew_sweep, "{boundary:?} must sweep AI held keys");
        assert!(changed);
        assert_eq!(
            rt.snapshot().active_agent_session.state,
            AgentSessionState::AwaitingConfirm as u8,
            "{boundary:?} must freeze session into AwaitingConfirm"
        );

        let swept = drain_runtime_inject(&rt);
        assert!(
            swept.iter().any(|e| {
                e.kind == INJECT_KIND_KEY_HID
                    && e.hid_usage == HidUsage(key_usage)
                    && e.param1 == 0
                    && e.actor_id_short == 99
            }),
            "{boundary:?} must emit KeyUp for AI held key 0x{key_usage:02x}"
        );

        // Subsequent AI input rejected with PermissionDenied.
        assert!(matches!(
            rt.agent_submit_input(77, 99, key_ev, clock.advance_us(1_000)),
            Err(RuntimeError::PermissionDenied(_))
        ));

        if resume_after {
            // P0-4: Resume MUST be refused while sensitive boundary is still active!
            assert!(matches!(
                rt.dispatch_intent(&RuntimeIntent {
                    kind: MdIntentKind::AgentResumeSession,
                    flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
                    int_arg0: 0,
                    int_arg1: 0,
                    payload: Vec::new(),
                }),
                Err(RuntimeError::PermissionDenied(_))
            ));
            // OS explicitly clears the sensitive boundary first.
            let _ = rt
                .agent_notify_sensitive_boundary(
                    SensitiveBoundaryKind::Cleared,
                    "cleared",
                    clock.advance_us(500),
                )
                .expect("notify sensitive boundary cleared");
            rt.dispatch_intent(&RuntimeIntent {
                kind: MdIntentKind::AgentResumeSession,
                flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
                int_arg0: 0,
                int_arg1: 0,
                payload: Vec::new(),
            })
            .expect("confirmed LocalUi resume succeeds after Cleared");
            assert_eq!(
                rt.snapshot().active_agent_session.state,
                AgentSessionState::Active as u8
            );
        }
    }

    // --- Export and strictly verify Keyed-BLAKE3 audit JSONL chain ---
    let jsonl = rt.agent_export_audit_jsonl().expect("export audit jsonl");
    let mac_key = rt.agent_audit_mac_key().expect("read audit mac key");

    let entry_count = verify_audit_chain(&mac_key, &jsonl).expect("valid Keyed-BLAKE3 audit chain");
    assert_eq!(rt.agent_verify_audit_jsonl(&jsonl), Ok(entry_count));
    assert!(
        entry_count >= 4,
        "expected >= 4 audit entries, got {entry_count}"
    );

    let parsed: Vec<AgentAuditEntry> = jsonl
        .lines()
        .filter(|l| !l.trim().is_empty())
        .map(|l| serde_json::from_str(l).expect("valid audit json line"))
        .collect();
    assert_eq!(parsed.len(), entry_count);
    assert_eq!(parsed[0].seq, 1);
    assert_eq!(parsed[0].prev_hash_blake3, AUDIT_GENESIS_PREV_HASH);
    assert_eq!(AUDIT_GENESIS_PREV_HASH, "0".repeat(64));

    for (idx, entry) in parsed.iter().enumerate() {
        assert_eq!(entry.seq, (idx + 1) as u64, "strictly monotonic seq");
        if idx > 0 {
            assert_eq!(
                entry.prev_hash_blake3,
                parsed[idx - 1].entry_hash_blake3,
                "hash chain must link prev_hash_blake3 to prior entry_hash_blake3"
            );
        }
    }

    // Tamper test 1a: flip 1 char in `outcome` ("suspended_awaiting_confirm" -> "...confirn").
    let tampered_outcome = jsonl.replacen(
        "\"outcome\":\"suspended_awaiting_confirm\"",
        "\"outcome\":\"suspended_awaiting_confirn\"",
        1,
    );
    assert_ne!(tampered_outcome, jsonl);
    assert!(
        matches!(
            verify_audit_chain(&mac_key, &tampered_outcome),
            Err(AuditVerifyError::MacMismatch { .. })
        ),
        "1-char flip in outcome must fail Keyed-BLAKE3 MAC check"
    );

    // Tamper test 1b: flip 1 char in `action_kind` ("sensitive_boundary.winlogon" -> "...winlogom").
    let tampered_action = jsonl.replacen(
        "\"action_kind\":\"sensitive_boundary.winlogon\"",
        "\"action_kind\":\"sensitive_boundary.winlogom\"",
        1,
    );
    assert_ne!(tampered_action, jsonl);
    assert!(
        matches!(
            verify_audit_chain(&mac_key, &tampered_action),
            Err(AuditVerifyError::MacMismatch { .. })
        ),
        "1-char flip in action_kind must fail Keyed-BLAKE3 MAC check"
    );

    // Tamper test 2: delete a middle line.
    let lines: Vec<&str> = jsonl.lines().collect();
    assert!(lines.len() >= 4);
    let mid = lines.len() / 2;
    let deleted = format!(
        "{}\n",
        lines
            .iter()
            .enumerate()
            .filter(|&(i, _)| i != mid)
            .map(|(_, &l)| l)
            .collect::<Vec<_>>()
            .join("\n")
    );
    assert!(
        matches!(
            verify_audit_chain(&mac_key, &deleted),
            Err(AuditVerifyError::InvalidSequence { .. })
        ),
        "deleting a middle line must fail verification"
    );

    // Tamper test 3: swap two lines.
    let mut swapped_lines = lines.clone();
    swapped_lines.swap(1, 2);
    let swapped = format!("{}\n", swapped_lines.join("\n"));
    assert!(
        matches!(
            verify_audit_chain(&mac_key, &swapped),
            Err(AuditVerifyError::InvalidSequence { .. })
        ),
        "swapping two lines must fail verification"
    );

    // Tamper test 4: verify with wrong 32-byte MAC key (single bit flip).
    let mut wrong_key = mac_key;
    wrong_key[0] ^= 0x01;
    assert!(
        matches!(
            verify_audit_chain(&wrong_key, &jsonl),
            Err(AuditVerifyError::MacMismatch { line: 1, seq: 1 })
        ),
        "wrong 32-byte MAC key must fail verification"
    );
}

// ===========================================================================
// Part C: Wave 5B L4 Audit Regression Suites (P0-2..P0-4, P1-1, P1-7, P2-5)
// ===========================================================================

/// Encodes a single-event `0x32 KvmInputBatch` (optionally with `FLAG_HAS_ACTOR_EXT` trailer).
fn encode_0x32_single_event(
    session_id: u32,
    actor_short_id: Option<u64>,
    kind_u8: u8,
    event_flags: u8,
    code: u16,
    val_x: i32,
    val_y: i32,
) -> Vec<u8> {
    let mut out = Vec::with_capacity(28);
    out.extend_from_slice(&session_id.to_be_bytes());
    out.extend_from_slice(&1u16.to_be_bytes());
    let batch_flags: u16 = if actor_short_id.is_some() { 0x0002 } else { 0 };
    out.extend_from_slice(&batch_flags.to_be_bytes());
    out.push(kind_u8);
    out.push(event_flags);
    out.extend_from_slice(&code.to_be_bytes());
    out.extend_from_slice(&val_x.to_be_bytes());
    out.extend_from_slice(&val_y.to_be_bytes());
    if let Some(aid) = actor_short_id {
        out.extend_from_slice(&aid.to_be_bytes());
    }
    out
}

#[test]
fn sim_04_multi_packet_0x32_drag_freeze_and_ai_button_preemption_rollback() {
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3);
    let win_a = host_win_a();
    let win_b = host_win_b();

    rt.kvm_register_peer(win_a.clone(), HostOsKind::Windows)
        .expect("register win_a");
    rt.kvm_register_peer(win_b.clone(), HostOsKind::Windows)
        .expect("register win_b");
    rt.kvm_update_peer_rtt(&win_a, 2_000, true, 0).unwrap();
    rt.kvm_update_peer_rtt(&win_b, 2_000, true, 0).unwrap();

    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::KvmSetPoolMode,
        flags: MdIntentOrigin::LocalUi as u32,
        int_arg0: KvmPoolMode::PooledOpen as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .unwrap();

    // 1. Multi-packet 0x32 human drag: Packet 1 = Left Down, Packets 2..22 = MouseMoveRel across >300ms.
    let t0 = clock.now_us();
    let btn_down_pkt = encode_0x32_single_event(1, None, 3, 1, KvmMouseButton::Left as u16, 0, 0);
    assert!(rt
        .kvm_ingest_remote_batch(&win_a, &btn_down_pkt, t0)
        .expect("win_a left down"));
    let down_evs = drain_runtime_inject(&rt);
    assert_eq!(down_evs.len(), 1);
    assert_eq!(down_evs[0].kind, INJECT_KIND_MOUSE_BTN);
    assert_eq!(down_evs[0].param1, 1);

    let move_pkt = encode_0x32_single_event(1, None, 1, 0, 0, 4, 2);
    let challenger_pkt = encode_0x32_single_event(2, None, 1, 0, 0, -9, 9);
    let mut leaked = 0usize;
    for step in 1..=20i64 {
        let t = clock.advance_us(20_000); // 20 * 20 ms = 400 ms > 300 ms
        // WinA sends separate 0x32 move packet (no buttons_mask on wire!)
        assert!(rt
            .kvm_ingest_remote_batch(&win_a, &move_pkt, t)
            .expect("win_a drag move"));
        let evs = drain_runtime_inject(&rt);
        assert_eq!(evs.len(), 1);
        assert_eq!(evs[0].kind, INJECT_KIND_MOVE_REL);
        // Persisted Left button bit (0x01) MUST remain intact in param3!
        assert_eq!(
            evs[0].param3 & 0x01,
            0x01,
            "persisted Left button mask must survive multi-packet 0x32 move #{step}"
        );

        // Challenger WinB tries to hijack cursor mid-drag -> MUST be 100% swallowed!
        let _ = rt
            .kvm_ingest_remote_batch(&win_b, &challenger_pkt, t + 500)
            .expect("challenger batch");
        leaked += drain_runtime_inject(&rt).len();
        let _ = rt.kvm_tick(t + 1_000, t + 1_000).unwrap();
    }
    assert_eq!(leaked, 0, "multi-packet 0x32 drag freeze must leak 0 challenger events");

    // Release WinA button and expire idle lease.
    let t_rel = clock.advance_us(10_000);
    let btn_up_pkt = encode_0x32_single_event(1, None, 3, 0, KvmMouseButton::Left as u16, 0, 0);
    let _ = rt.kvm_ingest_remote_batch(&win_a, &btn_up_pkt, t_rel).unwrap();
    let _ = drain_runtime_inject(&rt);
    let t_exp = clock.advance_us(MOTION_LEASE_IDLE_TIMEOUT_US + 10_000);
    let _ = rt.kvm_tick(t_exp, t_exp).unwrap();

    // 2. Multi-packet 0x32 AI Agent drag + human preemption button rollback!
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::Interactive as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .unwrap();
    let (lease, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: None,
                actor_short_id: None,
                agent_id: "drag-agent".into(),
                agent_name: "Drag Agent".into(),
                source_host_id: Some(HOST_WINA_STR.into()),
                target_host_id: Some(HOST_MAC_STR.into()),
                target_display_key: "DEL-27".into(),
                interactive: true,
            },
            clock.advance_us(1_000),
        )
        .unwrap();
    let agent_actor_id = lease.actor.short_id;

    // Packet 1: AI Agent holds Left mouse button via 0x32 FLAG_HAS_ACTOR_EXT.
    let ai_down_pkt = encode_0x32_single_event(
        10,
        Some(agent_actor_id),
        3,
        1,
        KvmMouseButton::Left as u16,
        0,
        0,
    );
    assert!(rt
        .kvm_ingest_remote_batch(&win_a, &ai_down_pkt, clock.advance_us(1_000))
        .expect("ai left down"));
    // Packet 2: AI Agent sends separate 0x32 MouseMoveRel packet.
    let ai_move_pkt = encode_0x32_single_event(10, Some(agent_actor_id), 1, 0, 0, 12, -5);
    assert!(rt
        .kvm_ingest_remote_batch(&win_a, &ai_move_pkt, clock.advance_us(5_000))
        .expect("ai drag move"));
    let _ = drain_runtime_inject(&rt);

    // Physical human mouse nudge preempts AI Agent -> MUST roll back AI Agent's held Left button!
    let preempt_res = rt.kvm_on_local_hid_event(LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 3,
        dy: 0,
        host_mono_us: clock.advance_us(2_000),
        ..Default::default()
    });
    assert!(preempt_res.human_preemption);
    let swept = drain_runtime_inject(&rt);
    assert!(
        swept.iter().any(|e| {
            e.kind == INJECT_KIND_MOUSE_BTN
                && e.hid_usage == HidUsage(KvmMouseButton::Left as u16)
                && e.param1 == 0
                && e.actor_id_short == agent_actor_id
        }),
        "human preemption must roll back AI Agent Left button after multi-packet 0x32 move"
    );
}

#[test]
fn sim_08_three_node_cross_peer_ai_spoofing_and_zero_lease_id_rejected() {
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3);
    let win_a = host_win_a();
    let win_b = host_win_b();
    rt.kvm_register_peer(win_a.clone(), HostOsKind::Windows).unwrap();
    rt.kvm_register_peer(win_b.clone(), HostOsKind::Windows).unwrap();

    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::Interactive as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .unwrap();

    // Grant lease to Host A (WinA) with omitted `actor_short_id` -> random CSPRNG non-zero token!
    let (lease, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: None,
                actor_short_id: None,
                agent_id: "host-a-agent".into(),
                agent_name: "Host A Agent".into(),
                source_host_id: Some(HOST_WINA_STR.into()),
                target_host_id: Some(HOST_MAC_STR.into()),
                target_display_key: "DEL-27".into(),
                interactive: true,
            },
            clock.advance_us(1_000),
        )
        .unwrap();
    let actor_token = lease.actor.short_id;
    assert_ne!(actor_token, 0);

    // 3rd node (Host C = WinB) spoofs Host A's exact `actor_short_id` in 0x32 FLAG_HAS_ACTOR_EXT!
    let spoof_pkt = encode_0x32_single_event(99, Some(actor_token), 5, 1, HID_KEY_A, 0, 0);
    assert!(matches!(
        rt.kvm_ingest_remote_batch(&win_b, &spoof_pkt, clock.advance_us(1_000)),
        Err(RuntimeError::PermissionDenied(_))
    ));
    assert!(drain_runtime_inject(&rt).is_empty());

    // Audit log MUST record actual spoofing source host (`HOST_WINB_STR`) and denial reason!
    let jsonl = rt.agent_export_audit_jsonl().unwrap();
    assert!(jsonl.contains(HOST_WINB_STR));
    assert!(jsonl.contains("\"outcome\":\"denied_source_host_mismatch\""));

    // Local `agent_submit_input` with `lease_id == 0` MUST be rejected!
    let key_a = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::AiAgent,
        hid_usage: HidUsage(HID_KEY_A),
        host_mono_us: clock.advance_us(1_000),
        ..Default::default()
    };
    assert!(matches!(
        rt.agent_submit_input(0, actor_token, key_a, clock.now_us()),
        Err(RuntimeError::PermissionDenied(_))
    ));

    // Legitimate Host A sending the exact same 0x32 packet succeeds!
    assert!(rt
        .kvm_ingest_remote_batch(&win_a, &spoof_pkt, clock.advance_us(1_000))
        .expect("legitimate source host A succeeds"));
    let evs = drain_runtime_inject(&rt);
    assert_eq!(evs.len(), 1);
    assert_eq!(evs[0].hid_usage, HidUsage(HID_KEY_A));
    assert_eq!(evs[0].actor_id_short, actor_token);
}

#[test]
fn sim_08_leaseless_ai_intent_origin_matrix_and_paused_sensitive_boundary() {
    let (rt, clock) = make_sim08_runtime(CapabilityFlags::CAP_SYNC_PLAYOUT_V3);

    // Raise to Interactive WITHOUT granting any lease yet.
    rt.dispatch_intent(&RuntimeIntent {
        kind: MdIntentKind::AgentSetAuthLevel,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: AgentAuthLevel::Interactive as i64,
        int_arg1: 0,
        payload: Vec::new(),
    })
    .unwrap();

    // 1. Lease-less AiAgent intents (even read-only NoopPing!) MUST be rejected with audit record!
    let ai_ping = RuntimeIntent {
        kind: MdIntentKind::NoopPing,
        flags: MdIntentOrigin::AiAgent as u32,
        int_arg0: 0,
        int_arg1: 0,
        payload: Vec::new(),
    };
    assert!(matches!(
        rt.dispatch_intent(&ai_ping),
        Err(RuntimeError::PermissionDenied(_))
    ));
    let jsonl_leaseless = rt.agent_export_audit_jsonl().unwrap();
    assert!(jsonl_leaseless.contains("\"outcome\":\"denied_no_active_lease\""));

    // 2. Origin matrix blocks RemotePeer & AiAgent on PeerPairApprove, PeerUnpair,
    //    ClipboardSetEnabled, and all Agent* lifecycle intents.
    for &kind in &[
        MdIntentKind::PeerPairApprove,
        MdIntentKind::PeerUnpair,
        MdIntentKind::ClipboardSetEnabled,
        MdIntentKind::AgentSetAuthLevel,
        MdIntentKind::AgentPauseSession,
        MdIntentKind::AgentResumeSession,
        MdIntentKind::AgentRevokeSession,
    ] {
        for &origin in &[MdIntentOrigin::RemotePeer, MdIntentOrigin::AiAgent] {
            assert!(
                matches!(
                    rt.dispatch_intent(&RuntimeIntent {
                        kind,
                        flags: (origin as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
                        int_arg0: 0,
                        int_arg1: 0,
                        payload: Vec::new(),
                    }),
                    Err(RuntimeError::PermissionDenied(_))
                ),
                "{origin:?} must be denied for {kind:?}"
            );
        }
    }

    // 3. Grant active lease -> AiAgent NoopPing succeeds AND writes `"allowed"` audit record!
    let (_, _) = rt
        .agent_grant_lease(
            MdIntentOrigin::LocalUi,
            true,
            GrantAgentLeaseRequest {
                lease_id: Some(88),
                actor_short_id: Some(12345),
                agent_id: "intent-agent".into(),
                agent_name: "Intent Agent".into(),
                source_host_id: None,
                target_host_id: None,
                target_display_key: "DEL-27".into(),
                interactive: true,
            },
            clock.advance_us(1_000),
        )
        .unwrap();
    rt.dispatch_intent(&ai_ping)
        .expect("active-lease AI ping succeeds");
    let jsonl_allowed = rt.agent_export_audit_jsonl().unwrap();
    assert!(jsonl_allowed.contains("\"action_kind\":\"intent.NoopPing\""));
    assert!(jsonl_allowed.contains("\"outcome\":\"allowed\""));

    // 4. Human preemption -> PausedByHuman -> Winlogon arrives -> transitions to AwaitingConfirm!
    let preempt = rt.kvm_on_local_hid_event(LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 2,
        dy: 0,
        host_mono_us: clock.advance_us(1_000),
        ..Default::default()
    });
    assert!(preempt.human_preemption);
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::PausedByHuman as u8
    );

    let (_, changed, _) = rt
        .agent_notify_sensitive_boundary(
            SensitiveBoundaryKind::Winlogon,
            "UAC while PausedByHuman",
            clock.advance_us(1_000),
        )
        .unwrap();
    assert!(changed);
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::AwaitingConfirm as u8
    );

    // Resume MUST remain blocked while Winlogon is active!
    let resume_intent = RuntimeIntent {
        kind: MdIntentKind::AgentResumeSession,
        flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
        int_arg0: 0,
        int_arg1: 0,
        payload: Vec::new(),
    };
    assert!(matches!(
        rt.dispatch_intent(&resume_intent),
        Err(RuntimeError::PermissionDenied(_))
    ));
    assert!(matches!(
        rt.dispatch_intent(&ai_ping),
        Err(RuntimeError::PermissionDenied(_))
    ));

    // OS emits Cleared -> now resume succeeds and AI ping works again!
    let _ = rt
        .agent_notify_sensitive_boundary(
            SensitiveBoundaryKind::Cleared,
            "desktop restored",
            clock.advance_us(1_000),
        )
        .unwrap();
    rt.dispatch_intent(&resume_intent)
        .expect("resume succeeds after OS Cleared");
    assert_eq!(
        rt.snapshot().active_agent_session.state,
        AgentSessionState::Active as u8
    );
    rt.dispatch_intent(&ai_ping)
        .expect("AI ping works after Cleared + confirmed resume");
}

#[test]
fn sim_08_audit_restart_continuity_tail_truncation_deletion_and_csprng_key() {
    let tmp = std::env::temp_dir().join(format!(
        "midisplay_sim08_audit_restart_{}",
        std::process::id()
    ));
    let _ = std::fs::remove_dir_all(&tmp);
    let data_dir = tmp.to_string_lossy().into_owned();

    let make_disk_rt = |dir: &str| {
        let clock = Arc::new(VirtualClock::new(20_000_000));
        let mut cfg = CoreRuntimeConfig::with_defaults(host_mac(), "MacBook-Pro", "macos");
        cfg.data_dir = dir.to_owned();
        let rt = CoreRuntime::new(cfg, Arc::clone(&clock) as Arc<dyn MonotonicClockSource>)
            .expect("create disk CoreRuntime");
        (rt, clock)
    };

    // 1. Fresh runtime in Off mode -> ZERO audit directory / key I/O!
    let (rt_other, _) = make_disk_rt("");
    let (key1, count1) = {
        let (rt1, clock1) = make_disk_rt(&data_dir);
        assert!(!tmp.join("audit").exists(), "zero I/O in Off mode");

        // Escalate to Interactive -> lazily writes `.audit_key` (0600 on Unix) and starts chain.
        rt1.dispatch_intent(&RuntimeIntent {
            kind: MdIntentKind::AgentSetAuthLevel,
            flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: AgentAuthLevel::Interactive as i64,
            int_arg1: 0,
            payload: Vec::new(),
        })
        .unwrap();
        let (lease, _) = rt1
            .agent_grant_lease(
                MdIntentOrigin::LocalUi,
                true,
                GrantAgentLeaseRequest {
                    lease_id: Some(1),
                    actor_short_id: None,
                    agent_id: "persist-agent".into(),
                    agent_name: "Persist Agent".into(),
                    source_host_id: None,
                    target_host_id: None,
                    target_display_key: "DEL-27".into(),
                    interactive: true,
                },
                clock1.advance_us(1_000),
            )
            .unwrap();
        let _ = rt1
            .agent_submit_input(
                lease.lease_id,
                lease.actor.short_id,
                LocalHidEvent {
                    kind: LOCAL_HID_KIND_KEY_DOWN,
                    actor_kind: ActorKind::AiAgent,
                    hid_usage: HidUsage(HID_KEY_S),
                    host_mono_us: clock1.advance_us(1_000),
                    ..Default::default()
                },
                clock1.now_us(),
            )
            .unwrap();

        let key1 = rt1.agent_audit_mac_key().unwrap();
        let key_other = rt_other.agent_audit_mac_key().unwrap();
        assert_ne!(
            key1, key_other,
            "CSPRNG MAC key must not be deterministically derived from public HostId"
        );
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = std::fs::metadata(tmp.join("audit").join(".audit_key"))
                .unwrap()
                .permissions()
                .mode()
                & 0o777;
            assert_eq!(mode, 0o600, ".audit_key must have 0600 permissions on Unix");
        }

        let jsonl = rt1.agent_export_audit_jsonl().unwrap();
        let count1 = rt1.agent_verify_audit_jsonl(&jsonl).unwrap();
        assert!(count1 >= 3);
        (key1, count1)
    };

    // 2. Restart runtime on same `data_dir` -> loads `.audit_key`, resumes seq & hash seamlessly!
    {
        let (rt2, _clock2) = make_disk_rt(&data_dir);
        assert_eq!(rt2.agent_audit_mac_key().unwrap(), key1);
        rt2.dispatch_intent(&RuntimeIntent {
            kind: MdIntentKind::AgentSetAuthLevel,
            flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
            int_arg0: AgentAuthLevel::Interactive as i64,
            int_arg1: 0,
            payload: Vec::new(),
        })
        .unwrap();

        let jsonl2 = rt2.agent_export_audit_jsonl().unwrap();
        let count2 = rt2.agent_verify_audit_jsonl(&jsonl2).unwrap();
        assert_eq!(count2, count1 + 1, "restart must continue chain monotonically");

        // 3. Tail truncation (N - 1 lines) and full deletion ("") MUST be caught!
        let lines: Vec<&str> = jsonl2.lines().collect();
        let truncated_tail = format!("{}\n", lines[..lines.len() - 1].join("\n"));
        assert!(matches!(
            rt2.agent_verify_audit_jsonl(&truncated_tail),
            Err(AuditVerifyError::TailMismatch { .. })
        ));
        assert!(matches!(
            rt2.agent_verify_audit_jsonl(""),
            Err(AuditVerifyError::TailMismatch { .. })
        ));
    }

    // 4. Corrupt on-disk `agent_audit.jsonl` -> Runtime #3 MUST fail closed & stay in Off!
    let log_path = tmp.join("audit").join("agent_audit.jsonl");
    let corrupted = std::fs::read_to_string(&log_path)
        .unwrap()
        .replace("persist-agent", "forged-agent");
    std::fs::write(&log_path, corrupted).unwrap();
    {
        let (rt3, _) = make_disk_rt(&data_dir);
        assert!(matches!(
            rt3.dispatch_intent(&RuntimeIntent {
                kind: MdIntentKind::AgentSetAuthLevel,
                flags: (MdIntentOrigin::LocalUi as u32) | MD_INTENT_FLAG_USER_CONFIRMED,
                int_arg0: AgentAuthLevel::Interactive as i64,
                int_arg1: 0,
                payload: Vec::new(),
            }),
            Err(RuntimeError::Proto(_))
        ));
        assert_eq!(
            rt3.snapshot().active_agent_session.auth_level,
            AgentAuthLevel::Off as u8
        );
    }

    let _ = std::fs::remove_dir_all(&tmp);
}
