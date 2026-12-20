//! Comprehensive unit tests for M5 Symmetric KVM, 4-OS HID Map, and Phase 5 Preemption Hooks.

use super::*;
use crate::{AgentControlLease, HidUsage, HostOsKind, InjectEvent, KvmPoolMode};
use midisplay_proto::{ActorId, ActorKind, AgentSessionState, HostId};
use std::collections::HashSet;

fn host_mac() -> HostId {
    HostId::parse("11111111-1111-4111-8111-111111111111").unwrap()
}

fn host_win_a() -> HostId {
    HostId::parse("22222222-2222-4222-8222-222222222222").unwrap()
}

fn host_win_b() -> HostId {
    HostId::parse("33333333-3333-4333-8333-333333333333").unwrap()
}

fn host_linux() -> HostId {
    HostId::parse("44444444-4444-4444-8444-444444444444").unwrap()
}

// ---------------------------------------------------------------------------
// 1. Protocol Codecs (`0x30..=0x35`, `0x32` Human 0B vs Agent 8B, `"MDK1"`)
// ---------------------------------------------------------------------------

#[test]
fn kvm_msg_types_and_constants_match_contract() {
    assert_eq!(MD_SELF_INJECTED_MAGIC, 0x4D49_4453);
    assert_eq!(KVM_HEARTBEAT_INTERVAL_US, 100_000);
    assert_eq!(KVM_WATCHDOG_TIMEOUT_US, 1_500_000);
    assert_eq!(KVM_MAX_BATCH_EVENTS, 128);
    assert_eq!(FLAG_HAS_TIMING_TRAILER, 0x0001);
    assert_eq!(FLAG_HAS_ACTOR_EXT, 0x0002);

    for (byte, expected) in [
        (0x30, KvmMsgType::KvmCrossEnter),
        (0x31, KvmMsgType::KvmCrossLeave),
        (0x32, KvmMsgType::KvmInputBatch),
        (0x33, KvmMsgType::KvmKeyUpSweep),
        (0x34, KvmMsgType::KvmControlSync),
        (0x35, KvmMsgType::KvmClockSync),
    ] {
        assert_eq!(KvmMsgType::from_u8(byte), Some(expected));
        assert_eq!(expected.as_u8(), byte);
    }
    assert_eq!(KvmMsgType::from_u8(0x2F), None);
    assert_eq!(KvmMsgType::from_u8(0x36), None);
}

#[test]
fn kvm_input_batch_human_has_zero_actor_overhead_vs_agent_8b_extension() {
    let events = vec![
        KvmInputEvent::mouse_move_rel(12, -7),
        KvmInputEvent::mouse_button(KvmMouseButton::Left, true),
        KvmInputEvent::key(0x04, true, false),
    ];

    // Human without timing trailer: exact 8 + 3*12 = 44 bytes (0 extra bytes!)
    let human = KvmInputBatch::new_human(42, FLAG_SENDER_CLOCK_SYNCED, events.clone(), None);
    assert_eq!(human.actor_kind(), ActorKind::Human);
    assert_eq!(human.flags & FLAG_HAS_ACTOR_EXT, 0);
    let human_bytes = human.encode().unwrap();
    assert_eq!(human_bytes.len(), 8 + 3 * 12);
    let human_decoded = KvmInputBatch::decode(&human_bytes).unwrap();
    assert_eq!(human_decoded, human);
    assert_eq!(human_decoded.actor_id_short, None);

    // AI Agent without timing trailer: exact 44 + 8 = 52 bytes
    let agent = KvmInputBatch::new_ai_agent(
        42,
        FLAG_SENDER_CLOCK_SYNCED,
        events.clone(),
        None,
        0xCAFE_BABE_1234_5678,
    );
    assert_eq!(agent.actor_kind(), ActorKind::AiAgent);
    assert_ne!(agent.flags & FLAG_HAS_ACTOR_EXT, 0);
    let agent_bytes = agent.encode().unwrap();
    assert_eq!(agent_bytes.len(), human_bytes.len() + 8);
    let agent_decoded = KvmInputBatch::decode(&agent_bytes).unwrap();
    assert_eq!(agent_decoded, agent);
    assert_eq!(agent_decoded.actor_id_short, Some(0xCAFE_BABE_1234_5678));

    // With timing trailer: Human adds 20 + 4*3 = 32 bytes; Agent adds 32 + 8 = 40 bytes
    let trailer = KvmInputTimingTrailer {
        base_unified_ts_us: 1_700_000_000_000,
        lease_start_unified_ts_us: 1_699_999_990_000,
        first_source_seq: 900,
        rel_offset_us: vec![0, 500, 1200],
    };
    assert_eq!(trailer.event_unified_ts_us(2), 1_700_000_001_200);
    assert_eq!(trailer.event_source_seq(2), 902);

    let human_v2 = KvmInputBatch::new_human(99, 0, events.clone(), Some(trailer.clone()));
    let human_v2_bytes = human_v2.encode().unwrap();
    assert_eq!(human_v2_bytes.len(), 8 + 3 * 12 + (20 + 4 * 3));
    assert_eq!(KvmInputBatch::decode(&human_v2_bytes).unwrap(), human_v2);

    let agent_v2 = KvmInputBatch::new_ai_agent(99, 0, events, Some(trailer), 777);
    let agent_v2_bytes = agent_v2.encode().unwrap();
    assert_eq!(agent_v2_bytes.len(), human_v2_bytes.len() + 8);
    assert_eq!(KvmInputBatch::decode(&agent_v2_bytes).unwrap(), agent_v2);
}

#[test]
fn kvm_input_batch_bounds_checking_rejects_malformed_frames() {
    // Truncated header
    assert_eq!(
        KvmInputBatch::decode(&[0u8; 7]),
        Err(KvmProtocolError::TruncatedHeader {
            expected: 8,
            actual: 7
        })
    );

    // Too many events on encode (> 128)
    let too_many = KvmInputBatch::new_human(
        1,
        0,
        vec![KvmInputEvent::mouse_move_rel(1, 1); KVM_MAX_BATCH_EVENTS + 1],
        None,
    );
    assert_eq!(
        too_many.encode(),
        Err(KvmProtocolError::TooManyEvents {
            count: 129,
            max: 128
        })
    );

    // Too many events on decode
    let mut bad_count = vec![0u8; 8];
    bad_count[4..6].copy_from_slice(&129u16.to_be_bytes());
    assert_eq!(
        KvmInputBatch::decode(&bad_count),
        Err(KvmProtocolError::TooManyEvents {
            count: 129,
            max: 128
        })
    );

    // Length mismatch (header says 1 event, only 8 bytes provided)
    let mut bad_len = vec![0u8; 8];
    bad_len[4..6].copy_from_slice(&1u16.to_be_bytes());
    assert_eq!(
        KvmInputBatch::decode(&bad_len),
        Err(KvmProtocolError::LengthMismatch {
            expected: 20,
            actual: 8
        })
    );

    // Unknown event kind
    let mut bad_kind = vec![0u8; 20];
    bad_kind[4..6].copy_from_slice(&1u16.to_be_bytes());
    bad_kind[8] = 99;
    assert_eq!(
        KvmInputBatch::decode(&bad_kind),
        Err(KvmProtocolError::UnknownEventKind(99))
    );

    // Timing trailer offset count mismatch on encode
    let bad_trailer = KvmInputBatch::new_human(
        1,
        0,
        vec![KvmInputEvent::mouse_move_rel(1, 0)],
        Some(KvmInputTimingTrailer {
            base_unified_ts_us: 0,
            lease_start_unified_ts_us: 0,
            first_source_seq: 0,
            rel_offset_us: vec![0, 1],
        }),
    );
    assert_eq!(
        bad_trailer.encode(),
        Err(KvmProtocolError::TimingTrailerCountMismatch {
            events: 1,
            offsets: 2
        })
    );
}

#[test]
fn mdk1_micro_frame_and_clock_sync_roundtrip() {
    let frame = Mdk1MicroFrame {
        session_id: 0x0102_0304,
        source_short_id: 0x4679_AD09,
        seq: 123_456,
        unified_ts_us: 7_265_431_250,
        dx: -42,
        dy: 17,
        buttons_mask: KvmMouseButton::Left.bit_mask() | KvmMouseButton::Right.bit_mask(),
        flags: 0x05,
    };
    let wire = frame.encode();
    assert_eq!(&wire[0..4], b"MDK1");
    assert_eq!(wire.len(), MDK1_FRAME_SIZE);
    assert_eq!(Mdk1MicroFrame::decode(&wire).unwrap(), frame);

    let mut bad_magic = wire;
    bad_magic[3] = b'2';
    assert_eq!(
        Mdk1MicroFrame::decode(&bad_magic),
        Err(KvmProtocolError::InvalidMagic(*b"MDK2"))
    );
    assert!(matches!(
        Mdk1MicroFrame::decode(&wire[..10]),
        Err(KvmProtocolError::LengthMismatch { .. })
    ));

    let pkt = KvmClockSyncPacket {
        kind: KvmClockSyncPacket::KIND_PING,
        t1_us: 9_000_000_000,
        t2_us: 0,
        t3_us: 0,
    };
    let pkt_wire = pkt.encode();
    assert_eq!(pkt_wire.len(), KVM_CLOCK_SYNC_SIZE);
    assert_eq!(KvmClockSyncPacket::decode(&pkt_wire).unwrap(), pkt);
}

// ---------------------------------------------------------------------------
// 2. 3-Node Dual-Mouse Race Determinism, Drag Freeze & Button Rollback
// ---------------------------------------------------------------------------

#[test]
fn three_node_priority_ranking_and_dual_mouse_race_determinism() {
    let mac = host_mac();
    let win_a = host_win_a();
    let win_b = host_win_b();
    let linux = host_linux();

    // Order-independent deterministic priority: Mac (0) < WinA (1) < WinB (2) < Linux (3)
    let nodes_order_1 = vec![
        (linux.clone(), HostOsKind::Linux),
        (win_b.clone(), HostOsKind::Windows),
        (mac.clone(), HostOsKind::MacOs),
        (win_a.clone(), HostOsKind::Windows),
    ];
    let nodes_order_2 = vec![
        (win_a.clone(), HostOsKind::Windows),
        (mac.clone(), HostOsKind::MacOs),
        (linux.clone(), HostOsKind::Linux),
        (win_b.clone(), HostOsKind::Windows),
    ];
    let r1 = HostPriorityRank::rank_all(&nodes_order_1);
    let r2 = HostPriorityRank::rank_all(&nodes_order_2);
    assert_eq!(r1, r2);
    assert_eq!(r1[0].0, mac);
    assert_eq!(r1[0].2.rank, 0);
    assert_eq!(r1[1].0, win_a);
    assert_eq!(r1[1].2.rank, 1);
    assert_eq!(r1[2].0, win_b);
    assert_eq!(r1[2].2.rank, 2);
    assert_eq!(r1[3].0, linux);
    assert_eq!(r1[3].2.rank, 3);

    // Dual-mouse race within RTT window: WinA optimistically clicks (buttons = 0x03) at t = 10_000,
    // Mac moves at same unified_ts (within ε = 1000 µs) arriving 2 ms later (inside 6 ms race window).
    let nodes_3 = vec![
        (mac.clone(), HostOsKind::MacOs),
        (win_a.clone(), HostOsKind::Windows),
        (linux.clone(), HostOsKind::Linux),
    ];
    let mac_rank = HostPriorityRank::compute(&mac, &nodes_3);
    let win_rank = HostPriorityRank::compute(&win_a, &nodes_3);
    let key_mac = SymmetricArbitrationKey::new(ActorKind::Human, 1_000_500, mac_rank, 1, 1_000);
    let key_win = SymmetricArbitrationKey::new(ActorKind::Human, 1_000_000, win_rank, 1, 1_000);
    // Mac timestamp is 500 µs later (within ε = 1000 µs), so Mac still wins deterministically!
    assert!(key_mac < key_win);

    // Arrival order A: WinA first, then Mac arrives 2 ms later -> Mac preempts WinA & emits button rollback!
    let mut arbiter_a = MotionLeaseArbiter::new();
    let d1 = arbiter_a.try_acquire_or_continue(&win_a, key_win, 10_000, 0x03, true, 2_000);
    assert!(d1.is_granted());
    assert_eq!(d1.buttons_rollback(), 0);

    let d2 = arbiter_a.try_acquire_or_continue(&mac, key_mac, 12_000, 0x00, true, 2_000);
    assert_eq!(
        d2,
        MotionDecision::Granted {
            is_new_lease: true,
            preempted_holder: Some(win_a.clone()),
            preempted_loser_buttons_rollback: 0x03,
        }
    );
    assert_eq!(arbiter_a.active_holder(12_000), Some(&mac));

    // Arrival order B: Mac first, then WinA arrives 2 ms later -> WinA swallowed with sync notify!
    let mut arbiter_b = MotionLeaseArbiter::new();
    let d3 = arbiter_b.try_acquire_or_continue(&mac, key_mac, 10_000, 0x00, true, 2_000);
    assert!(d3.is_granted());
    let d4 = arbiter_b.try_acquire_or_continue(&win_a, key_win, 12_000, 0x03, true, 2_000);
    assert_eq!(
        d4,
        MotionDecision::Swallow {
            current_holder: Some(mac.clone()),
            should_notify_holder_sync: true,
        }
    );
    assert_eq!(arbiter_b.active_holder(12_000), Some(&mac));
}

#[test]
fn motion_lease_drag_infinite_freeze_and_150ms_idle_expiry() {
    let mac = host_mac();
    let win = host_win_a();
    let nodes = vec![
        (mac.clone(), HostOsKind::MacOs),
        (win.clone(), HostOsKind::Windows),
    ];
    let mac_rank = HostPriorityRank::compute(&mac, &nodes);
    let win_rank = HostPriorityRank::compute(&win, &nodes);

    let mut arbiter = MotionLeaseArbiter::new();
    // Win acquires and starts holding left mouse button (dragging) at t = 0
    let k_win = SymmetricArbitrationKey::new(ActorKind::Human, 1_000_000, win_rank, 1, 1_000);
    assert!(arbiter
        .try_acquire_or_continue(&win, k_win, 0, 0x01, true, 1_000)
        .is_granted());

    // 10 full seconds later (well past 150 ms and past 6 ms race window), Win is STILL holding button:
    // lease must be infinitely frozen and 100% swallow Mac even though Mac has higher OS rank!
    for i in 1..=20 {
        let t = 100_000 * i; // 100 ms .. 2000 ms
        let k_mac = SymmetricArbitrationKey::new(ActorKind::Human, 1_000_000 + t, mac_rank, i as u32, 1_000);
        let d = arbiter.try_acquire_or_continue(&mac, k_mac, t, 0x00, true, 1_000);
        assert!(d.is_swallowed(), "drag freeze must 100% swallow challenger at t={t}");
    }
    assert_eq!(arbiter.active_holder(10_000_000), Some(&win));

    // Win releases mouse button at t = 10_000_000
    assert!(arbiter
        .try_acquire_or_continue(&win, k_win, 10_000_000, 0x00, true, 1_000)
        .is_granted());

    // At +149_999 µs: still held by Win
    assert_eq!(arbiter.active_holder(10_149_999), Some(&win));
    // At +150_000 µs: expired automatically! Mac acquires in 0 ms!
    assert_eq!(arbiter.active_holder(10_150_000), None);
    let k_mac_after = SymmetricArbitrationKey::new(ActorKind::Human, 11_150_000, mac_rank, 99, 1_000);
    assert!(arbiter
        .try_acquire_or_continue(&mac, k_mac_after, 10_150_000, 0x00, true, 1_000)
        .is_granted());
    assert_eq!(arbiter.active_holder(10_150_000), Some(&mac));
}

// ---------------------------------------------------------------------------
// 3. Dual-Keyboard Co-Active Ordering, Mac Tie-Break & 0 ms Single Fast Path
// ---------------------------------------------------------------------------

#[test]
fn single_keyboard_zero_ms_fast_path_and_dual_keyboard_co_active_order() {
    let mac = host_mac();
    let win = host_win_a();
    let nodes = vec![
        (mac.clone(), HostOsKind::MacOs),
        (win.clone(), HostOsKind::Windows),
    ];
    let mac_rank = HostPriorityRank::compute(&mac, &nodes);
    let win_rank = HostPriorityRank::compute(&win, &nodes);
    let src_mac = KeySourceId::human(mac.clone());
    let src_win = KeySourceId::human(win.clone());

    let mut q = UnifiedKeyMergeQueue::new();

    // Single keyboard alone -> 0.00 ms DirectFastPath
    let out1 = q.enqueue(
        src_mac.clone(),
        HidUsage(0x04),
        true,
        false,
        1_000_000,
        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, 1, 1_000),
        100_000,
        2_000,
    );
    assert!(matches!(out1, KeyMergeOutcome::DirectFastPath(_)));
    assert!(q.is_empty());

    // Second keyboard types within 500 ms co-active window -> enters buffered merge mode
    let out2 = q.enqueue(
        src_win.clone(),
        HidUsage(0x05),
        true,
        false,
        2_000_000,
        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, win_rank, 1, 1_000),
        150_000,
        2_000,
    );
    assert!(matches!(out2, KeyMergeOutcome::Buffered(_)));
    assert!(q.is_co_active(150_000));

    // Mac types at same unified_ts (2_000_000) 500 µs later -> Mac tie-break strictly precedes Win!
    let out3 = q.enqueue(
        src_mac.clone(),
        HidUsage(0x06),
        true,
        false,
        2_000_000,
        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, 2, 1_000),
        150_500,
        2_000,
    );

    let mut emitted = Vec::new();
    if let KeyMergeOutcome::Buffered(v) = out2 {
        emitted.extend(v);
    }
    if let KeyMergeOutcome::Buffered(v) = out3 {
        emitted.extend(v);
    }
    // Advance past watermark hold window W_wm = clamp(2000/2 + 1500, 2000, 8000) = 2500 µs
    assert_eq!(UnifiedKeyMergeQueue::hold_window_us(2_000), 2_500);
    emitted.extend(q.drain_ready(160_000, 2_000));

    let usages: Vec<u16> = emitted.iter().map(|e| e.hid_usage.0).collect();
    // Mac (0x06) strictly precedes Win (0x05) at identical unified_ts!
    assert_eq!(usages, vec![0x06, 0x05]);

    // After > 500 ms idle on Win, Mac automatically returns to 0.00 ms DirectFastPath
    let out4 = q.enqueue(
        src_mac,
        HidUsage(0x07),
        true,
        false,
        3_000_000,
        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, 3, 1_000),
        700_000,
        2_000,
    );
    assert!(matches!(out4, KeyMergeOutcome::DirectFastPath(_)));
}

// ---------------------------------------------------------------------------
// 4. Modifier OR Ref-Count, Cross-OS Mapping, Agent-Only Sweep & 1500 ms Watchdog
// ---------------------------------------------------------------------------

#[test]
fn modifier_or_refcount_cross_os_map_agent_sweep_and_1500ms_watchdog() {
    let mac = host_mac();
    let win = host_win_a();
    let src_mac = KeySourceId::human(mac.clone());
    let src_win = KeySourceId::human(win.clone());
    let agent_actor = ActorId::ai_agent(77, "Claude Desktop");
    let src_agent = KeySourceId::new(mac.clone(), agent_actor);

    // Cross-OS modifier mapping checks
    assert_eq!(
        map_peer_modifier_usage(HidUsage(HID_MOD_LEFT_ALT), HostOsKind::MacOs, HostOsKind::MacOs, ModifierMapMode::AutoByOs),
        HidUsage(HID_MOD_LEFT_ALT)
    );
    assert_eq!(
        map_peer_modifier_usage(HidUsage(HID_MOD_LEFT_ALT), HostOsKind::MacOs, HostOsKind::Windows, ModifierMapMode::AutoByOs),
        HidUsage(HID_MOD_LEFT_GUI)
    );
    assert_eq!(
        map_peer_modifier_usage(HidUsage(HID_MOD_RIGHT_GUI), HostOsKind::Windows, HostOsKind::MacOs, ModifierMapMode::AutoByOs),
        HidUsage(HID_MOD_RIGHT_ALT)
    );
    assert_eq!(
        map_peer_modifier_usage(HidUsage(HID_MOD_LEFT_GUI), HostOsKind::MacOs, HostOsKind::Windows, ModifierMapMode::SwapCmdCtrl),
        HidUsage(HID_MOD_LEFT_CTRL)
    );

    // Modifier OR ref-count across two keyboards
    let mut tracker = PerSourceKeyTracker::new();
    let t1 = tracker.on_key(&src_win, HidUsage(HID_MOD_LEFT_SHIFT), true, 1_000);
    assert!(t1.should_emit_os_event && t1.emit_is_down);
    assert_eq!(tracker.modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)), 1);

    let t2 = tracker.on_key(&src_mac, HidUsage(HID_MOD_LEFT_SHIFT), true, 2_000);
    assert!(!t2.should_emit_os_event); // Already pressed in OS!
    assert_eq!(tracker.modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)), 2);

    // Keyboard Mac releases LShift -> MUST NOT release in OS while Win still holds it!
    let t3 = tracker.on_key(&src_mac, HidUsage(HID_MOD_LEFT_SHIFT), false, 3_000);
    assert!(!t3.should_emit_os_event);
    assert!(tracker.is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)));
    assert_eq!(tracker.modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)), 1);

    // Agent also holds LShift + A + LCtrl
    tracker.on_key(&src_agent, HidUsage(HID_MOD_LEFT_SHIFT), true, 4_000);
    tracker.on_key(&src_agent, HidUsage(0x04), true, 4_100);
    tracker.on_key(&src_agent, HidUsage(HID_MOD_LEFT_CTRL), true, 4_200);
    assert_eq!(tracker.modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)), 2);

    // Sweep Agent-only keys -> emits KeyUp ONLY for A (0x04) and LCtrl (0xE0), preserving human's LShift!
    let swept_agent = tracker.sweep_source(&mac, &agent_actor);
    let swept_usages: Vec<u16> = swept_agent.iter().map(|e| e.hid_usage.0).collect();
    assert_eq!(swept_usages, vec![0x04, HID_MOD_LEFT_CTRL]);
    assert!(tracker.is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)));
    assert_eq!(tracker.modifier_ref_count(HidUsage(HID_MOD_LEFT_SHIFT)), 1);

    // Remote peer Mac holds key 'K' (0x0E) at t = 10_000; test 1,500 ms watchdog
    tracker.on_key(&src_mac, HidUsage(0x0E), true, 10_000);
    // Heartbeat at t = 1_000_000 keeps it alive
    tracker.record_heartbeat(&mac, 1_000_000);
    assert!(tracker.poll_watchdog_sweeps(2_499_999, &win).is_empty());
    // At t = 2_500_000 (1,500,000 µs silent) -> watchdog sweeps Mac's key 'K', preserving local Win's LShift!
    let wd_sweeps = tracker.poll_watchdog_sweeps(2_500_000, &win);
    assert_eq!(wd_sweeps.len(), 1);
    assert_eq!(wd_sweeps[0].0, mac);
    assert_eq!(wd_sweeps[0].1.len(), 1);
    assert_eq!(wd_sweeps[0].1[0].hid_usage, HidUsage(0x0E));
    assert!(!tracker.is_injected_in_os(HidUsage(0x0E)));
    assert!(tracker.is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)));
}

// ---------------------------------------------------------------------------
// 5. 3×Esc Emergency Reclaim, "MIDS" Pass-Through & Phase 5 Human Preemption
// ---------------------------------------------------------------------------

#[test]
fn emergency_escape_detector_handles_repeats_and_800ms_window() {
    let mut det = EmergencyEscapeDetector::new();

    // Auto-repeats must never trigger even if 10 arrive rapidly
    assert!(!det.on_key_event(HidUsage(HID_USAGE_ESCAPE), true, false, 0));
    for i in 1..=10 {
        assert!(!det.on_key_event(HidUsage(HID_USAGE_ESCAPE), true, true, i * 10_000));
    }
    assert_eq!(det.recent_press_count(), 1);

    // Key-up does not count
    assert!(!det.on_key_event(HidUsage(HID_USAGE_ESCAPE), false, false, 150_000));

    // > 800 ms span does not trigger: t=0, t=400_000, t=800_001
    assert!(!det.on_key_event(HidUsage(HID_USAGE_ESCAPE), true, false, 400_000));
    assert!(!det.on_key_event(HidUsage(HID_USAGE_ESCAPE), true, false, 800_001));
    assert_eq!(det.recent_press_count(), 2);

    // Next press at 1_100_000 forms (400_000, 800_001, 1_100_000) -> span 700_000 <= 800_000 -> triggers & resets!
    assert!(det.on_key_event(HidUsage(HID_USAGE_ESCAPE), true, false, 1_100_000));
    assert_eq!(det.recent_press_count(), 0);
}

#[test]
fn engine_mids_passthrough_3xesc_and_human_preemption_preserves_shift() {
    let win = host_win_a();
    let mac = host_mac();
    let agent_actor = ActorId::ai_agent(909, "Antigravity");

    let mut engine = SymmetricKvmEngine::new(win.clone(), HostOsKind::Windows);
    engine.register_peer(mac.clone(), HostOsKind::MacOs);
    assert!(engine.inject_queue_capacity() >= INJECT_QUEUE_INITIAL_CAPACITY);

    // 1. Human presses LShift locally (while Locked)
    let shift_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
        host_mono_us: 10_000,
        ..Default::default()
    };
    let o_shift = engine.on_local_hid_event(&shift_down, 10_000);
    assert_eq!(o_shift.disposition, HookDisposition::PassThrough);
    assert!(!o_shift.human_preemption);

    // 2. Activate Phase 5 AI Agent lease
    engine.set_active_agent_lease(Some(AgentControlLease {
        lease_id: 55,
        actor: agent_actor,
        source_host_id: mac.clone(),
        target_host_id: win.clone(),
        target_display_key: "DISPLAY-1".to_owned(),
        state: AgentSessionState::Active,
        expires_mono_us: 5_000_000,
        action_count: 0,
    }));

    // 3. Agent injects LShift + A + MouseButton(Left)
    engine.on_remote_input_event(
        &mac,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(HID_MOD_LEFT_SHIFT),
            is_down: true,
            is_repeat: false,
            unified_ts_us: 20_000,
            source_seq: 1,
            actor: agent_actor,
        },
        20_000,
    );
    engine.on_remote_input_event(
        &mac,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(0x04),
            is_down: true,
            is_repeat: false,
            unified_ts_us: 21_000,
            source_seq: 2,
            actor: agent_actor,
        },
        21_000,
    );
    engine.on_remote_input_event(
        &mac,
        RemoteKvmEvent::MouseButton {
            button: KvmMouseButton::Left,
            is_down: true,
            buttons_mask_after: KvmMouseButton::Left.bit_mask(),
            unified_ts_us: 22_000,
            source_seq: 3,
            actor: agent_actor,
        },
        22_000,
    );
    // Drain agent's injected events before testing preemption sweep
    let mut drain_buf = [InjectEvent {
        kind: 0,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(0),
        param1: 0,
        param2: 0,
        param3: 0,
        flags: 0,
        actor_id_short: 0,
    }; 16];
    let _ = engine.pop_inject_batch(&mut drain_buf);

    // 4. Self-injected "MIDS" event MUST pass through and NEVER trigger preemption
    let mids_ev = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 5,
        dy: 5,
        flags: MD_SELF_INJECTED_MAGIC,
        host_mono_us: 25_000,
        ..Default::default()
    };
    let o_mids = engine.on_local_hid_event(&mids_ev, 25_000);
    assert_eq!(o_mids.disposition, HookDisposition::PassThrough);
    assert!(!o_mids.human_preemption);
    assert_eq!(
        engine.snapshot_summary().active_agent_state,
        AgentSessionState::Active
    );

    // 5. Real physical human 1 px mouse nudge -> < 1 ms preemption!
    let nudge = LocalHidEvent {
        kind: LOCAL_HID_KIND_MOUSE_MOVE_REL,
        actor_kind: ActorKind::Human,
        dx: 1,
        dy: 0,
        flags: 0,
        host_mono_us: 30_000,
        ..Default::default()
    };
    let o_preempt = engine.on_local_hid_event(&nudge, 30_000);
    assert!(o_preempt.human_preemption);
    assert_eq!(
        engine.snapshot_summary().active_agent_state,
        AgentSessionState::PausedByHuman
    );

    // Pop sweep events: must release Agent's key 'A' (0x04) and Agent's Left mouse button,
    // and MUST NOT release human's LShift (0xE1)!
    let n_swept = engine.pop_inject_batch(&mut drain_buf);
    let swept = &drain_buf[..n_swept];
    assert!(swept
        .iter()
        .any(|e| e.kind == INJECT_KIND_KEY_HID && e.hid_usage == HidUsage(0x04) && e.param1 == 0));
    assert!(swept.iter().any(|e| e.kind == INJECT_KIND_MOUSE_BTN
        && e.hid_usage == HidUsage(KvmMouseButton::Left as u16)
        && e.param1 == 0));
    assert!(!swept
        .iter()
        .any(|e| e.kind == INJECT_KIND_KEY_HID && e.hid_usage == HidUsage(HID_MOD_LEFT_SHIFT)));
    assert!(engine
        .key_tracker()
        .is_injected_in_os(HidUsage(HID_MOD_LEFT_SHIFT)));

    // Subsequent Agent input while PausedByHuman is rejected!
    engine.on_remote_input_event(
        &mac,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(0x05),
            is_down: true,
            is_repeat: false,
            unified_ts_us: 40_000,
            source_seq: 4,
            actor: agent_actor,
        },
        40_000,
    );
    assert_eq!(engine.inject_queue_len(), 0);

    // 6. Test 3×Esc emergency reclaim from PooledOpen: forces Locked + sweeps ALL keys + revokes lease
    engine.set_pool_mode(KvmPoolMode::PooledOpen, 100_000);
    engine.set_focus_host(mac.clone(), 100_000);
    for ts in [200_000, 400_000] {
        let esc = LocalHidEvent {
            kind: LOCAL_HID_KIND_KEY_DOWN,
            actor_kind: ActorKind::Human,
            hid_usage: HidUsage(HID_USAGE_ESCAPE),
            host_mono_us: ts,
            ..Default::default()
        };
        assert!(!engine.on_local_hid_event(&esc, ts).emergency_reclaim);
    }
    let esc3 = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_USAGE_ESCAPE),
        host_mono_us: 600_000,
        ..Default::default()
    };
    let o_esc3 = engine.on_local_hid_event(&esc3, 600_000);
    assert!(o_esc3.emergency_reclaim);
    assert_eq!(engine.snapshot_summary().pool_mode, KvmPoolMode::Locked);
    assert_eq!(engine.snapshot_summary().active_focus_host_id, win);
    assert_eq!(
        engine.snapshot_summary().active_agent_state,
        AgentSessionState::Idle
    );
    assert!(!engine.key_tracker().has_any_held_keys());
}

// ---------------------------------------------------------------------------
// 6. Adaptive 3-Tier Polling & Wheel Coalescer
// ---------------------------------------------------------------------------

#[test]
fn adaptive_polling_downgrade_upgrade_and_wheel_detent_cap() {
    let mut ctrl = AdaptivePollingController::new();
    assert_eq!(ctrl.active_tier(), PollingTier::Direct1000Hz);
    assert_eq!(ctrl.active_tier().coalesce_window_us(), 0);

    // RTT >= 40 ms -> immediate downgrade to 250 Hz
    assert_eq!(
        ctrl.on_link_sample(45_000, false, 0, 1_000_000),
        PollingTier::Wifi250Hz
    );

    // Stable wired < 2 ms, 0% loss starts 3 s stability timer
    assert_eq!(
        ctrl.on_link_sample(800, true, 0, 2_000_000),
        PollingTier::Wifi250Hz
    );
    assert_eq!(
        ctrl.on_link_sample(800, true, 0, 4_999_999),
        PollingTier::Wifi250Hz
    );
    // At exactly +3_000_000 µs -> upgrades back to 1000 Hz!
    assert_eq!(
        ctrl.on_link_sample(800, true, 0, 5_000_000),
        PollingTier::Direct1000Hz
    );

    // Relative mouse coalescer: 0 delay at 1000 Hz, sums inside 4000 µs at 250 Hz
    let mut mc = MouseMotionCoalescer::new();
    assert_eq!(mc.push(3, -2, 100, PollingTier::Direct1000Hz), Some((3, -2)));
    assert_eq!(mc.push(5, 1, 1_000, PollingTier::Wifi250Hz), None);
    assert_eq!(mc.push(7, -4, 3_000, PollingTier::Wifi250Hz), None);
    assert_eq!(
        mc.push(2, 6, 5_000, PollingTier::Wifi250Hz),
        Some((14, 3))
    );

    // Wheel coalescer: 16 ms window + <= 3 discrete detents (±360 units) cap
    let mut wc = WheelCoalescer::new();
    assert_eq!(wc.push(0, 240, false, 0), None);
    assert_eq!(wc.push(0, 240, false, 8_000), None);
    let emitted = wc.push(0, 240, false, 16_000).unwrap();
    assert!(!emitted.is_continuous);
    assert_eq!(emitted.dy, WHEEL_MAX_DISCRETE_UNITS); // 720 capped to 360 (3 detents)
}

// ---------------------------------------------------------------------------
// 7. Complete 116+ Key 4-OS HID Map Round-Trip Tests
// ---------------------------------------------------------------------------

#[test]
fn four_os_hid_map_covers_at_least_116_keys_and_roundtrips_cleanly() {
    assert!(
        HID_KEY_TABLE.len() >= 116,
        "expected >= 116 keys, got {}",
        HID_KEY_TABLE.len()
    );

    let mut seen_hid = HashSet::new();
    let mut seen_macos = HashSet::new();
    let mut seen_win_scan = HashSet::new();
    let mut seen_linux = HashSet::new();
    let mut seen_ohos = HashSet::new();

    for entry in HID_KEY_TABLE {
        let hid = HidUsage(entry.hid_usage);
        assert!(
            seen_hid.insert(entry.hid_usage),
            "duplicate HID usage 0x{:02X}",
            entry.hid_usage
        );
        assert_eq!(mapping_from_hid(hid), Some(entry));

        // 1. macOS CGKeyCode bidirectional round-trip
        if let Some(cg) = entry.macos_keycode {
            assert!(
                seen_macos.insert(cg),
                "duplicate macOS CGKeyCode 0x{:02X} for {}",
                cg,
                entry.name
            );
            assert_eq!(macos_keycode_from_hid(hid), Some(cg));
            assert_eq!(hid_from_macos_keycode(cg), Some(hid));
        }

        // 2. Windows Set-1 Scancode + Extended bidirectional round-trip
        assert!(
            seen_win_scan.insert((entry.windows.scancode, entry.windows.extended)),
            "duplicate Windows (scan, ext) ({:#X}, {}) for {}",
            entry.windows.scancode,
            entry.windows.extended,
            entry.name
        );
        assert_eq!(windows_key_from_hid(hid), Some(entry.windows));
        assert_eq!(
            hid_from_windows_scancode(entry.windows.scancode, entry.windows.extended),
            Some(hid)
        );
        // VK lookup returns a valid mapping (Return 0x28 and KeypadEnter 0x58 share VK_RETURN 0x0D)
        let vk_hid = hid_from_windows_vk(entry.windows.vk).unwrap();
        if entry.hid_usage == 0x58 {
            assert_eq!(vk_hid, HidUsage(0x28));
        } else {
            assert_eq!(vk_hid, hid, "Windows VK mismatch for {}", entry.name);
        }

        // 3. Linux evdev bidirectional round-trip
        assert!(
            seen_linux.insert(entry.linux_evdev),
            "duplicate Linux evdev {} for {}",
            entry.linux_evdev,
            entry.name
        );
        assert_eq!(linux_evdev_from_hid(hid), Some(entry.linux_evdev));
        assert_eq!(hid_from_linux_evdev(entry.linux_evdev), Some(hid));

        // 4. OpenHarmony OH_Input bidirectional round-trip
        assert!(
            seen_ohos.insert(entry.ohos_keycode),
            "duplicate OHOS keycode {} for {}",
            entry.ohos_keycode,
            entry.name
        );
        assert_eq!(ohos_keycode_from_hid(hid), Some(entry.ohos_keycode));
        assert_eq!(hid_from_ohos_keycode(entry.ohos_keycode), Some(hid));
    }

    // Verify macOS one-way aliases for PrintScreen/ScrollLock/Pause -> F13/F14/F15
    assert_eq!(macos_keycode_from_hid(HidUsage(0x46)), Some(0x69));
    assert_eq!(macos_keycode_from_hid(HidUsage(0x47)), Some(0x6B));
    assert_eq!(macos_keycode_from_hid(HidUsage(0x48)), Some(0x71));

    // Verify Windows RightShift extended driver quirk
    assert_eq!(hid_from_windows_scancode(0x36, true), Some(HidUsage(0xE5)));
    assert_eq!(hid_from_windows_scancode(0x36, false), Some(HidUsage(0xE5)));

    // Verify F1..F24 all mapped in Windows, Linux, and OpenHarmony
    for f_hid in 0x3A..=0x45u16 {
        assert!(windows_key_from_hid(HidUsage(f_hid)).is_some());
        assert!(linux_evdev_from_hid(HidUsage(f_hid)).is_some());
        assert!(ohos_keycode_from_hid(HidUsage(f_hid)).is_some());
    }
    for f_hid in 0x68..=0x73u16 {
        assert!(windows_key_from_hid(HidUsage(f_hid)).is_some());
        assert!(linux_evdev_from_hid(HidUsage(f_hid)).is_some());
        assert!(ohos_keycode_from_hid(HidUsage(f_hid)).is_some());
    }
}

// ---------------------------------------------------------------------------
// 8. Zero-Heap-Jitter 1000 Hz Steady-State Ring Buffer & Hard Cap
// ---------------------------------------------------------------------------

#[test]
fn inject_ring_zero_reallocation_steady_state_and_1024_hard_cap() {
    let win = host_win_a();
    let mac = host_mac();
    let mut engine = SymmetricKvmEngine::new(win, HostOsKind::Windows);
    engine.register_peer(mac.clone(), HostOsKind::MacOs);
    let initial_cap = engine.inject_queue_capacity();
    assert!(initial_cap >= INJECT_QUEUE_INITIAL_CAPACITY);

    let mut out = [InjectEvent {
        kind: 0,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(0),
        param1: 0,
        param2: 0,
        param3: 0,
        flags: 0,
        actor_id_short: 0,
    }; 32];

    // Steady-state 1000 Hz pumping: 2,000 events popped in batches of 16 -> zero reallocation!
    for i in 0..2_000u32 {
        let ts = i64::from(i) * 1_000;
        engine.on_remote_input_event(
            &mac,
            RemoteKvmEvent::MouseMoveRel {
                dx: 1,
                dy: -1,
                buttons_mask: 0,
                unified_ts_us: ts,
                source_seq: i,
                actor: ActorId::HUMAN,
            },
            ts,
        );
        if engine.inject_queue_len() >= 16 {
            let popped = engine.pop_inject_batch(&mut out);
            assert_eq!(popped, 16);
        }
    }
    assert_eq!(engine.inject_queue_capacity(), initial_cap);

    // Burst past 1024 without popping -> hard cap enforced
    let mut total_pushed = engine.inject_queue_len();
    for i in 2_000..3_500u32 {
        let ts = i64::from(i) * 1_000;
        engine.on_remote_input_event(
            &mac,
            RemoteKvmEvent::MouseMoveRel {
                dx: 2,
                dy: 0,
                buttons_mask: 0,
                unified_ts_us: ts,
                source_seq: i,
                actor: ActorId::HUMAN,
            },
            ts,
        );
        total_pushed += 1;
    }
    assert_eq!(engine.inject_queue_len(), INJECT_QUEUE_HARD_CAP);
    assert_eq!(
        engine.snapshot_summary().dropped_inject_events as usize,
        total_pushed - INJECT_QUEUE_HARD_CAP
    );
}

#[test]
fn engine_tick_watchdog_1500ms_and_remote_focus_routing_end_to_end() {
    let mac = host_mac();
    let win = host_win_a();
    let mut engine = SymmetricKvmEngine::new(mac.clone(), HostOsKind::MacOs);
    engine.register_peer(win.clone(), HostOsKind::Windows);
    engine.set_pool_mode(KvmPoolMode::PooledOpen, 0);

    // Remote Win presses 'S' (0x16) and Win-key (LeftGui 0xE3 -> mapped to LeftAlt 0xE2 on Mac)
    engine.on_remote_input_event(
        &win,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(0x16),
            is_down: true,
            is_repeat: false,
            unified_ts_us: 100_000,
            source_seq: 1,
            actor: ActorId::HUMAN,
        },
        100_000,
    );
    engine.on_remote_input_event(
        &win,
        RemoteKvmEvent::Key {
            hid_usage: HidUsage(HID_MOD_LEFT_GUI),
            is_down: true,
            is_repeat: false,
            unified_ts_us: 101_000,
            source_seq: 2,
            actor: ActorId::HUMAN,
        },
        101_000,
    );

    let mut buf = [InjectEvent {
        kind: 0,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(0),
        param1: 0,
        param2: 0,
        param3: 0,
        flags: 0,
        actor_id_short: 0,
    }; 16];
    let n = engine.pop_inject_batch(&mut buf);
    assert_eq!(n, 2);
    assert_eq!(buf[0].hid_usage, HidUsage(0x16));
    assert_eq!(buf[1].hid_usage, HidUsage(HID_MOD_LEFT_ALT));

    // Heartbeat keeps Win alive at 1_000_000 µs
    engine.on_remote_heartbeat(&win, 1_000_000);
    engine.tick(2_400_000, 2_400_000);
    assert_eq!(engine.inject_queue_len(), 0);
    assert_eq!(engine.snapshot_summary().watchdog_sweep_count, 0);

    // Silent past 1_500_000 µs -> tick fires anti-stuck-key watchdog releasing both keys!
    engine.tick(2_500_000, 2_500_000);
    assert_eq!(engine.snapshot_summary().watchdog_sweep_count, 1);
    let n_wd = engine.pop_inject_batch(&mut buf);
    assert_eq!(n_wd, 2);
    assert_eq!(buf[0].hid_usage, HidUsage(0x16));
    assert_eq!(buf[0].param1, 0);
    assert_eq!(buf[1].hid_usage, HidUsage(HID_MOD_LEFT_ALT));
    assert_eq!(buf[1].param1, 0);
    assert!(!engine.key_tracker().has_any_held_keys());

    // Focus remote Win: local Mac Cmd (0xE3) is remapped to Alt (0xE2) and swallowed locally
    engine.set_focus_host(win.clone(), 3_000_000);
    let cmd_down = LocalHidEvent {
        kind: LOCAL_HID_KIND_KEY_DOWN,
        actor_kind: ActorKind::Human,
        hid_usage: HidUsage(HID_MOD_LEFT_GUI),
        host_mono_us: 3_010_000,
        ..Default::default()
    };
    let out = engine.on_local_hid_event(&cmd_down, 3_010_000);
    assert_eq!(out.disposition, HookDisposition::Swallow);
    match out.outbound_event {
        Some(KvmOutboundEvent::InputEvent {
            target_host_id,
            event,
            ..
        }) => {
            assert_eq!(target_host_id, win);
            assert_eq!(event, KvmInputEvent::key(HID_MOD_LEFT_ALT, true, false));
        }
        other => panic!("expected remapped outbound key event, got {other:?}"),
    }
}

#[test]
fn key_merge_queue_monotonic_clamp_and_max_depth_force_drain() {
    let mac = host_mac();
    let win = host_win_a();
    let nodes = vec![
        (mac.clone(), HostOsKind::MacOs),
        (win.clone(), HostOsKind::Windows),
    ];
    let mac_rank = HostPriorityRank::compute(&mac, &nodes);
    let win_rank = HostPriorityRank::compute(&win, &nodes);
    let src_mac = KeySourceId::human(mac);
    let src_win = KeySourceId::human(win);

    let mut q = UnifiedKeyMergeQueue::new();
    // Activate co-active mode with both sources
    let _ = q.enqueue(
        src_win.clone(),
        HidUsage(0x04),
        true,
        false,
        5_000_000,
        |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, win_rank, 0, 1_000),
        1_000,
        4_000,
    );
    // Push 70 events from Mac with backward timestamp jitter -> monotonic clamper prevents reversal,
    // and MAX_QUEUE_DEPTH (64) force-drains oldest entries so queue never grows unbounded.
    let mut drained = Vec::new();
    for seq in 1..=70u32 {
        let jittered_ts = 5_000_000 - i64::from(seq % 5) * 100;
        let out = q.enqueue(
            src_mac.clone(),
            HidUsage(0x05),
            true,
            false,
            jittered_ts,
            |ts| SymmetricArbitrationKey::new(ActorKind::Human, ts, mac_rank, seq, 1_000),
            1_000 + i64::from(seq),
            4_000,
        );
        if let KeyMergeOutcome::Buffered(v) = out {
            drained.extend(v);
        }
        assert!(q.len() <= MAX_QUEUE_DEPTH);
    }
    drained.extend(q.flush_all());
    // All Mac events must remain strictly ordered by source_seq
    let mac_seqs: Vec<u32> = drained
        .iter()
        .filter(|e| e.source == src_mac)
        .map(|e| e.arb_key.source_seq)
        .collect();
    assert_eq!(mac_seqs, (1..=70u32).collect::<Vec<_>>());
}
