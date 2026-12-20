#![forbid(unsafe_code)]

//! SIM-07: M3/M4 DisplaySync & Anti-Headless Chaos Simulation Suite
//! (RUST_CORE_SPEC §6.1, §6.2, §8.1 `SIM-07`).
//!
//! Deterministically verifies:
//! 1. M3 heterogeneous DPI + portrait (`90°`/`270°`) physical-mm topology, `> 5%` PPI
//!    recommendation threshold, exact bidirectional vertical/horizontal seam mapping (zero
//!    `NaN`/`Inf`), `100 ms` cooldown + `12 px` reverse hysteresis + 3rd-display latch reset,
//!    SoftKVM suppression gate, Monochrome Edge Portal Glow smoothstep hysteresis, `0x14`/`0x15`
//!    optical calibration `0.5 mm` convergence, 3-node Lamport LWW merge, and v2 2-node projection.
//! 2. M4 3-host shared external monitor matching (exact `(pnp, serial!=0)`, unique-PNP fallback,
//!    smart monitor exclusion, conflicting serial & duplicate PNP rejection), active video-path
//!    responder priority (preventing I2C bus contention), `0x12`/`0x13` DDC relay round-trip, and
//!    exact `2500 ms` timeout expiry under seeded packet drop chaos.
//! 3. M4 BLE/ADB `PortHostSync` across `{23, 24, 29, 30}` with `9 s` renew heartbeat & `45 s`
//!    monotonic uptime TTL, Choice-B sticky attribution under transient flickers, unplug clearing
//!    (`state != 0`), DP-to-HDMI adapter fallback without lease collisions, and `uptime > 45 s` expiry.
//! 4. M4 `OffHostDisconnectPolicy` chaos-fuzz rapid `< 900 ms` source flaps (`250` iterations,
//!    `0` false disconnects), exact `900 ms` disconnect trigger, and `0 ms` optimistic immediate
//!    reconnect on `local_port` / `pending_local_switch_target`.
//! 5. M4 Clamshell single-display & multi-display batch dual anti-headless guards (`0` disconnects
//!    of last remaining visible display), `manual_stay_on_source` override, and feature-off /
//!    topology-rebuild reconnects leaving manually disabled displays untouched.
//! 6. M4 dual-channel loss `15,000 ms` `OfflineSafetyTimeout` escape hatch (silent at `14,999 ms`,
//!    unconditional reconnect at `15,000 ms`) and `peer_confirmed_active_on_peer` suppression
//!    invariant (with immediate escape on Clamshell transition).

use midisplay_clock::MonotonicClockSource;
use midisplay_display_sync::{
    deduplicate_shared_monitors_for_seams, is_valid_host_token, resolve_cross_host_seams,
    resolve_shared_monitor_groups, resolve_workspace_seams, BlePortHostCommand,
    CalibrationCursorFrame, CalibrationError, CalibrationReason, CalibrationStateMachine,
    ConnectedHostOs, DdcExecutor, DdcMonitorDescriptor, DdcRelayAck, DdcRelayErrorCode,
    DdcRelayRequest, DisplayEdge, DisplaySyncCoordinator, DisplayTransportFamily,
    EdgePortalGlowEvaluator, EdgePortalGlowState, LinkedTransport, LocalSeamWarpConfig,
    LocalSeamWarpEngine, OffHostDisconnectAction, OffHostDisconnectInput, OffHostDisconnectPolicy,
    OffHostDisconnectState, OffHostMonitorSnapshot, OffHostReconnectReason,
    PortHostAttributionAction, PortHostAttributionEngine, PortHostAttributionInput, PortHostLease,
    PortHostSync, RectF64, ScreenPoint, SeamAxis, SeamKind, SharedMonitorMatcher,
    SmartMonitorPortBinding, SoftKvmSuppressionGate, SystemDisplayDescriptor, UnifiedDisplayNode,
    UnifiedWorkspaceLayout, CALIBRATION_CURSOR_FRAME_LEN, CALIBRATION_STEP_MM,
    DDC_RELAY_DEFAULT_TIMEOUT_MS, DISCONNECT_DEBOUNCE_MS, EDGE_GLOW_ENTER_DISTANCE_PT,
    EDGE_GLOW_EXIT_DISTANCE_PT, EDGE_GLOW_FULL_ALPHA_DISTANCE_PT, LEASE_TTL_SEC,
    LOCAL_WARP_COOLDOWN_MS, LOCAL_WARP_HYSTERESIS_PX, OFFLINE_SAFETY_TIMEOUT_MS,
    PORT_HOST_NONE_VALUE, PORT_HOST_SETTINGS_KEY, PPI_RECOMMENDATION_THRESHOLD, RENEW_INTERVAL_SEC,
    SEAM_MIN_OVERLAP_MM, VCP_AUDIO_MUTE, VCP_AUDIO_VOLUME, VCP_INPUT_SOURCE, VCP_LG_EXTENDED_INPUT,
};
use midisplay_proto::HostId;
use midisplay_sim::{
    JitterDistribution, LinkConfig, LinkDelivery, SimEventQueue, SimLink, SplitMix64, VirtualClock,
};
use std::collections::{BTreeMap, BTreeSet};

fn host_a() -> HostId {
    HostId::parse("11111111-2222-4333-8444-555555555501").expect("valid host A uuid")
}

fn host_b() -> HostId {
    HostId::parse("22222222-3333-4444-8555-666666666602").expect("valid host B uuid")
}

fn host_c() -> HostId {
    HostId::parse("33333333-4444-4555-8666-777777777603").expect("valid host C uuid")
}

#[allow(clippy::too_many_arguments)]
fn make_display(
    host_id: HostId,
    display_key: &str,
    pnp: [u8; 3],
    serial: u32,
    x_mm: f64,
    y_mm: f64,
    width_mm: f64,
    height_mm: f64,
    bounds_os: RectF64,
    pixel_size: (u32, u32),
    rotation_deg: u16,
    anchored_vcp60: Option<u16>,
) -> UnifiedDisplayNode {
    UnifiedDisplayNode {
        host_id,
        display_key: display_key.to_owned(),
        edid_pnp_id: pnp,
        edid_serial: serial,
        width_mm,
        height_mm,
        x_mm,
        y_mm,
        bounds_os,
        pixel_size,
        rotation_deg,
        anchored_vcp60,
        is_active: true,
    }
}

fn assert_approx_eq(actual: f64, expected: f64, tol: f64, msg: &str) {
    assert!(
        actual.is_finite() && expected.is_finite() && (actual - expected).abs() <= tol,
        "{msg}: actual={actual}, expected={expected}, tol={tol}"
    );
}

fn assert_half_mm_aligned(val: f64, label: &str) {
    assert!(val.is_finite(), "{label} must be finite, got {val}");
    let doubled = val / CALIBRATION_STEP_MM;
    assert!(
        (doubled - doubled.round()).abs() <= 1e-9,
        "{label} ({val}) must be snapped to {CALIBRATION_STEP_MM} mm"
    );
}

struct CountingDdcExecutor {
    writes: Vec<(String, u8, u16)>,
    fail_with: Option<String>,
}

impl CountingDdcExecutor {
    fn new() -> Self {
        Self {
            writes: Vec::new(),
            fail_with: None,
        }
    }

    fn failing(msg: &str) -> Self {
        Self {
            writes: Vec::new(),
            fail_with: Some(msg.to_owned()),
        }
    }
}

impl DdcExecutor for CountingDdcExecutor {
    fn set_vcp(&mut self, display_key: &str, vcp_code: u8, value: u16) -> Result<(), String> {
        if let Some(ref err) = self.fail_with {
            return Err(err.clone());
        }
        self.writes.push((display_key.to_owned(), vcp_code, value));
        Ok(())
    }
}

fn builtin_display(id: u32, active: bool) -> SystemDisplayDescriptor {
    SystemDisplayDescriptor {
        display_id: id,
        is_active: active,
        is_physical: true,
        is_builtin: true,
    }
}

fn external_display(id: u32, active: bool) -> SystemDisplayDescriptor {
    SystemDisplayDescriptor {
        display_id: id,
        is_active: active,
        is_physical: true,
        is_builtin: false,
    }
}

fn virtual_display(id: u32, active: bool) -> SystemDisplayDescriptor {
    SystemDisplayDescriptor {
        display_id: id,
        is_active: active,
        is_physical: false,
        is_builtin: false,
    }
}

fn make_off_host_monitor(
    monitor_id: &str,
    linked_display_id: Option<u32>,
    is_online: bool,
    current_source: Option<u16>,
    pending_local_switch_target: Option<u16>,
    locked_local_port: Option<u16>,
    peer_confirmed_active_on_peer: bool,
) -> OffHostMonitorSnapshot {
    OffHostMonitorSnapshot {
        monitor_id: monitor_id.to_owned(),
        linked_display_id,
        is_online,
        current_source,
        pending_local_switch_target,
        locked_local_port,
        pinned_local_port: None,
        peer_confirmed_active_on_peer,
    }
}

// ---------------------------------------------------------------------------
// 1. M3: Mixed DPI + Portrait Seam Warp, Anti-Bounce, Glow, Calibration & LWW
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m3_mixed_dpi_portrait_seam_warp_and_anti_bounce() {
    let clock = VirtualClock::new(10_000);
    let mut rng = SplitMix64::new(0x51A0_0007_0001_A3B1);
    let ha = host_a();
    let hb = host_b();
    let hc = host_c();

    // Host A (L-shaped heterogeneous DPI + portrait 90° layout):
    // - 27" 4K landscape (`0°`):   597 x 336 mm at (0, 0),       OS bounds (0, 0, 2560, 1440)  (~108.9 logical PPI)
    // - 14" MBP Retina (`0°`):     302 x 196 mm at (147.5, 336), OS bounds (700, 1440, 1512, 982) (~127.2 logical PPI)
    // - 24" 1080p portrait (`90°`): 299 x 531 mm at (597, -97.5), OS bounds (2560, -300, 1080, 1920) (~91.8 logical PPI)
    let a_4k = make_display(
        ha.clone(),
        "A-27-4K",
        *b"DEL",
        0x1001,
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
        Some(0x1B),
    );
    let a_mbp = make_display(
        ha.clone(),
        "A-14-MBP",
        *b"APP",
        0x2001,
        147.5,
        336.0,
        302.0,
        196.0,
        RectF64::new(700.0, 1440.0, 1512.0, 982.0),
        (3024, 1964),
        0,
        None,
    );
    let a_port90 = make_display(
        ha.clone(),
        "A-24-PORT90",
        *b"GSM",
        0x3001,
        597.0,
        -97.5,
        299.0,
        531.0,
        RectF64::new(2560.0, -300.0, 1080.0, 1920.0),
        (1080, 1920),
        90,
        Some(0x11),
    );

    // Host B (portrait 270° display touching A-24-PORT90 right edge + companion secondary panel):
    // - 27" 4K portrait (`270°`): 336 x 597 mm at (896, -130.5), OS bounds (0, 0, 1440, 2560)
    // - 16" secondary panel (`0°`): 345 x 216 mm at (1232, 250.5), OS bounds (1440, 800, 1728, 1080)
    let b_port270 = make_display(
        hb.clone(),
        "B-27-PORT270",
        *b"BEN",
        0x4001,
        896.0,
        -130.5,
        336.0,
        597.0,
        RectF64::new(0.0, 0.0, 1440.0, 2560.0),
        (2160, 3840),
        270,
        Some(0x0F),
    );
    let b_aux = make_display(
        hb.clone(),
        "B-16-AUX",
        *b"LEN",
        0x4002,
        1232.0,
        250.5,
        345.0,
        216.0,
        RectF64::new(1440.0, 800.0, 1728.0, 1080.0),
        (2560, 1600),
        0,
        None,
    );

    // Host C (3rd node for 3-node Lamport LWW convergence & v2 2-node projection).
    let c_main = make_display(
        hc.clone(),
        "C-27-MAIN",
        *b"ASU",
        0x5001,
        -597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (2560, 1440),
        0,
        None,
    );

    let local_nodes = vec![a_4k.clone(), a_mbp.clone(), a_port90.clone()];
    let all_nodes = vec![
        a_4k.clone(),
        a_mbp.clone(),
        a_port90.clone(),
        b_port270.clone(),
        b_aux.clone(),
        c_main.clone(),
    ];

    // --- 1a. PPI recommendation triggers iff max(diff_x, diff_y) > 5% ---
    assert!(LocalSeamWarpEngine::should_recommend_local_warp(
        &local_nodes,
        Some(&ha),
        PPI_RECOMMENDATION_THRESHOLD,
    ));

    let same_base = make_display(
        ha.clone(),
        "PPI-BASE",
        *b"DEL",
        1,
        0.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(0.0, 0.0, 1000.0, 1000.0),
        (1000, 1000),
        0,
        None,
    );
    let exact_5pct = make_display(
        ha.clone(),
        "PPI-EXACT5",
        *b"DEL",
        2,
        254.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(1000.0, 0.0, 950.0, 950.0), // |100 - 95| / 100 == 0.05 exact
        (950, 950),
        0,
        None,
    );
    assert!(
        !LocalSeamWarpEngine::should_recommend_local_warp(
            &[same_base.clone(), exact_5pct],
            Some(&ha),
            PPI_RECOMMENDATION_THRESHOLD,
        ),
        "exact 5.0% PPI diff must NOT trigger recommendation"
    );

    let below_5pct = make_display(
        ha.clone(),
        "PPI-499",
        *b"DEL",
        3,
        254.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(1000.0, 0.0, 950.2, 950.2),
        (950, 950),
        0,
        None,
    );
    assert!(!LocalSeamWarpEngine::should_recommend_local_warp(
        &[same_base.clone(), below_5pct],
        Some(&ha),
        PPI_RECOMMENDATION_THRESHOLD,
    ));

    let anisotropic_above_5pct = make_display(
        ha.clone(),
        "PPI-ANISO",
        *b"DEL",
        4,
        254.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(1000.0, 0.0, 960.0, 949.0), // diff_x=4% <= 5%, diff_y=5.1% > 5%
        (960, 949),
        0,
        None,
    );
    assert!(
        LocalSeamWarpEngine::should_recommend_local_warp(
            &[same_base, anisotropic_above_5pct],
            Some(&ha),
            PPI_RECOMMENDATION_THRESHOLD,
        ),
        "max(diff_x, diff_y) > 5% must trigger even when only Y exceeds threshold"
    );

    // --- 1b. Exact bidirectional physical-mm linear mapping (zero NaN/Inf) ---
    for _ in 0..64 {
        // Horizontal seam: MBP <-> 27" 4K (across MBP's full physical X range [147.5, 449.5] mm)
        let u = rng.next_f64();
        let src_x = a_mbp.bounds_os.x + u * a_mbp.bounds_os.width;
        let (fwd_mm, fwd_x) = LocalSeamWarpEngine::map_source_coord_to_target(
            src_x,
            a_mbp.bounds_os.x,
            a_mbp.bounds_os.width,
            a_mbp.x_mm,
            a_mbp.width_mm,
            a_4k.bounds_os.x,
            a_4k.bounds_os.width,
            a_4k.x_mm,
            a_4k.width_mm,
        )
        .expect("horizontal forward map");
        let (rev_mm, rev_x) = LocalSeamWarpEngine::map_source_coord_to_target(
            fwd_x,
            a_4k.bounds_os.x,
            a_4k.bounds_os.width,
            a_4k.x_mm,
            a_4k.width_mm,
            a_mbp.bounds_os.x,
            a_mbp.bounds_os.width,
            a_mbp.x_mm,
            a_mbp.width_mm,
        )
        .expect("horizontal reverse map");
        assert_approx_eq(fwd_mm, rev_mm, 1e-9, "horizontal mm round-trip");
        assert_approx_eq(rev_x, src_x, 1e-9, "horizontal OS px round-trip");

        // Vertical seam: 27" 4K <-> 24" portrait (across 27" 4K's physical Y range [0, 336] mm)
        let v = rng.next_f64();
        let src_y = a_4k.bounds_os.y + v * a_4k.bounds_os.height;
        let (v_fwd_mm, v_fwd_y) = LocalSeamWarpEngine::map_source_coord_to_target(
            src_y,
            a_4k.bounds_os.y,
            a_4k.bounds_os.height,
            a_4k.y_mm,
            a_4k.height_mm,
            a_port90.bounds_os.y,
            a_port90.bounds_os.height,
            a_port90.y_mm,
            a_port90.height_mm,
        )
        .expect("vertical forward map");
        let (v_rev_mm, v_rev_y) = LocalSeamWarpEngine::map_source_coord_to_target(
            v_fwd_y,
            a_port90.bounds_os.y,
            a_port90.bounds_os.height,
            a_port90.y_mm,
            a_port90.height_mm,
            a_4k.bounds_os.y,
            a_4k.bounds_os.height,
            a_4k.y_mm,
            a_4k.height_mm,
        )
        .expect("vertical reverse map");
        assert_approx_eq(v_fwd_mm, v_rev_mm, 1e-9, "vertical mm round-trip");
        assert_approx_eq(v_rev_y, src_y, 1e-9, "vertical OS px round-trip");
    }

    // Degenerate / non-finite guard -> strictly None, never NaN or Inf
    assert!(LocalSeamWarpEngine::map_physical_mm_to_target(f64::NAN, 0.0, 100.0, 0.0, 100.0).is_none());
    assert!(LocalSeamWarpEngine::map_physical_mm_to_target(50.0, 0.0, 0.0, 0.0, 100.0).is_none());
    assert!(LocalSeamWarpEngine::map_physical_mm_to_target(50.0, 0.0, 100.0, 0.0, -5.0).is_none());
    assert!(LocalSeamWarpEngine::map_source_coord_to_target(
        f64::INFINITY,
        0.0,
        100.0,
        0.0,
        100.0,
        0.0,
        100.0,
        0.0,
        100.0,
    )
    .is_none());

    // --- 1c. 100 ms cooldown + 12 px hysteresis anti-bounce & 3rd-display latch reset ---
    let mut warp = LocalSeamWarpEngine::new(
        Some(ha.clone()),
        local_nodes.clone(),
        LocalSeamWarpConfig::default(),
        true,
    );
    assert_eq!(warp.intra_host_seams().len(), 2);
    let clear_gate = SoftKvmSuppressionGate::default();

    // Seed on MBP midpoint (x=1456 -> u=0.5 -> 298.5 mm -> 4K midpoint x=1280.0).
    let t0 = clock.now_us() / 1_000;
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1450.0), t0, clear_gate)
        .is_none());

    // Cross horizontal seam upward MBP -> 27" 4K.
    let fwd = warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1439.0), t0 + 10, clear_gate)
        .expect("MBP -> 4K horizontal warp must fire");
    assert_eq!(fwd.axis, SeamAxis::Horizontal);
    assert_eq!(fwd.source_display_key, "A-14-MBP");
    assert_eq!(fwd.target_display_key, "A-27-4K");
    assert_approx_eq(fwd.mapped_physical_mm, 298.5, 1e-6, "MBP midpoint mm");
    assert_approx_eq(fwd.warped_point.x, 1280.0, 1e-6, "4K midpoint x");
    assert!(warp.active_latch().is_some());

    // Jitter back & forth 50 times within cooldown (< 100 ms) and shallow depth (< 12 px): 0 warps.
    let mut jitter_warps = 0usize;
    for i in 1..=50 {
        let jitter_t = t0 + 10 + i; // max 60 ms < 100 ms cooldown
        let pt = if i % 2 == 0 {
            ScreenPoint::new(1280.0, 1436.0) // depth 4 px < 12 px inside 4K
        } else {
            ScreenPoint::new(1280.0, 1443.0) // back onto MBP edge
        };
        if warp.process_cursor_move(pt, jitter_t, clear_gate).is_some() {
            jitter_warps += 1;
        }
    }
    assert_eq!(jitter_warps, 0, "cooldown + hysteresis must block all oscillation jitter");

    // Clear hysteresis depth (>= 12 px inside 4K), but still inside 100 ms cooldown (99 ms elapsed).
    let depth_clear_t = t0 + 10 + LOCAL_WARP_COOLDOWN_MS - 1;
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1420.0), depth_clear_t, clear_gate)
        .is_none());
    assert!(warp.active_latch().is_some_and(|l| l.has_cleared_hysteresis));
    assert!(
        warp.process_cursor_move(ScreenPoint::new(1280.0, 1445.0), depth_clear_t, clear_gate)
            .is_none(),
        "99 ms < 100 ms cooldown must still block reverse warp"
    );

    // Move back onto 4K midpoint after cooldown-blocked crossing left cursor on MBP, then cross 4K -> MBP cleanly.
    let t_fresh = t0 + 500;
    warp.reset_tracking();
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1420.0), t_fresh, clear_gate)
        .is_none());
    let rev = warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1445.0), t_fresh + 10, clear_gate)
        .expect("4K -> MBP reverse warp after reset must fire");
    assert_eq!(rev.target_display_key, "A-14-MBP");
    assert_approx_eq(rev.mapped_physical_mm, 298.5, 1e-6, "4K midpoint mm");
    assert_approx_eq(rev.warped_point.x, 1456.0, 1e-6, "MBP midpoint x round-trip");

    // Shallow entry (depth 5 px < 12 px) even 200 ms later must still block same-seam re-warp.
    let shallow_late_t = t_fresh + 10 + LOCAL_WARP_COOLDOWN_MS + 100;
    assert!(warp
        .process_cursor_move(
            ScreenPoint::new(1456.0, 1440.0 + LOCAL_WARP_HYSTERESIS_PX - 7.0),
            shallow_late_t,
            clear_gate,
        )
        .is_none());
    assert!(warp.active_latch().is_some_and(|l| !l.has_cleared_hysteresis));
    assert!(
        warp.process_cursor_move(ScreenPoint::new(1456.0, 1435.0), shallow_late_t + 1, clear_gate)
            .is_none(),
        "< 12 px reverse hysteresis must block re-warp even after cooldown"
    );

    // Entering the 3rd display (A-24-PORT90) must immediately reset the previous seam latch.
    let latch_before_3rd = warp.active_latch().cloned();
    assert!(latch_before_3rd.is_some());
    let third_res = warp.process_cursor_move(
        ScreenPoint::new(2600.0, 660.0), // inside A-24-PORT90
        shallow_late_t + 10,
        clear_gate,
    );
    assert!(third_res.is_some(), "crossing 4K -> 24\" portrait must succeed after latch reset");
    let new_latch = warp.active_latch().expect("new vertical seam latch");
    assert_eq!(new_latch.source_display_key, "A-27-4K");
    assert_eq!(new_latch.target_display_key, "A-24-PORT90");
    assert!(new_latch.seam_id != latch_before_3rd.unwrap().seam_id);

    // Also explicitly verify direct 3rd-display entry clears latch without triggering a warp:
    // Re-latch MBP <-> 4K, then jump directly into 24" portrait (no seam between MBP and portrait).
    let t_jump = shallow_late_t + 500;
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1500.0), t_jump, clear_gate)
        .is_none());
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1438.0), t_jump + 150, clear_gate)
        .is_some());
    assert!(warp.active_latch().is_some());
    // Teleport from 4K (skipping boundary) is tested via MBP->4K latch then landing on non-adjacent display:
    // Reset onto MBP after setting latch from 4K->MBP, then enter PORT90 directly (no seam to MBP).
    let t_jump2 = t_jump + 500;
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1400.0), t_jump2, clear_gate)
        .is_none());
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1450.0), t_jump2 + 150, clear_gate)
        .is_some());
    assert!(warp.active_latch().is_some());
    assert!(warp
        .process_cursor_move(ScreenPoint::new(2800.0, 500.0), t_jump2 + 160, clear_gate)
        .is_none());
    assert!(
        warp.active_latch().is_none(),
        "entering a 3rd non-seam display must clear the previous hysteresis latch"
    );

    // --- 1d. SoftKVM suppression gate ---
    // Full reset on crossed_to_peer / controlled_by_peer: clears last_point, last_display_key & active_latch.
    for gate in [
        SoftKvmSuppressionGate {
            crossed_to_peer: true,
            ..Default::default()
        },
        SoftKvmSuppressionGate {
            controlled_by_peer: true,
            ..Default::default()
        },
    ] {
        let ts = t_jump2 + 1000;
        assert!(warp
            .process_cursor_move(ScreenPoint::new(1456.0, 1500.0), ts, clear_gate)
            .is_none());
        assert!(warp
            .process_cursor_move(ScreenPoint::new(1456.0, 1438.0), ts + 10, clear_gate)
            .is_some());
        assert!(warp.active_latch().is_some());
        assert!(warp
            .process_cursor_move(ScreenPoint::new(1280.0, 1438.0), ts + 20, gate)
            .is_none());
        assert!(warp.last_point().is_none());
        assert!(warp.last_display_key().is_none());
        assert!(warp.active_latch().is_none());
    }

    // Brief hitting_cross_device_seam flicker: clears last_point / last_display_key ONLY,
    // preserving active_latch so anti-bounce cooldown/hysteresis still blocks immediate reverse bounce.
    let tf = t_jump2 + 2000;
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1500.0), tf, clear_gate)
        .is_none());
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1456.0, 1438.0), tf + 10, clear_gate)
        .is_some());
    let preserved_seam_id = warp
        .active_latch()
        .expect("active latch before cross-device seam flicker")
        .seam_id
        .clone();
    assert!(warp
        .process_cursor_move(
            ScreenPoint::new(1280.0, 1438.0),
            tf + 20,
            SoftKvmSuppressionGate {
                hitting_cross_device_seam: true,
                ..Default::default()
            },
        )
        .is_none());
    assert!(warp.last_point().is_none());
    assert!(warp.last_display_key().is_none());
    assert_eq!(
        warp.active_latch().map(|l| l.seam_id.as_str()),
        Some(preserved_seam_id.as_str()),
        "hitting_cross_device_seam must preserve active_latch"
    );
    // Returning to normal cursor moves inside cooldown must still suppress reverse bounce warp.
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1436.0), tf + 30, clear_gate)
        .is_none());
    assert!(warp
        .process_cursor_move(ScreenPoint::new(1280.0, 1445.0), tf + 40, clear_gate)
        .is_none());

    // --- 1e. Monochrome Edge Portal Glow smoothstep hysteresis (<=28 enter, >32 exit, <=4 alpha=1) ---
    let hidden_glow = EdgePortalGlowState::hidden();
    assert!(!hidden_glow.is_visible);
    assert_eq!(hidden_glow.perpendicular_distance_pt, 0.0);
    assert!(hidden_glow.perpendicular_distance_pt.is_finite());
    let hidden_json = serde_json::to_string(&hidden_glow).expect("serialize hidden glow");
    let hidden_roundtrip: EdgePortalGlowState =
        serde_json::from_str(&hidden_json).expect("deserialize hidden glow");
    assert_eq!(hidden_roundtrip, hidden_glow);
    assert!(hidden_roundtrip.perpendicular_distance_pt.is_finite());

    let cross_seams = resolve_cross_host_seams(&all_nodes);
    assert!(cross_seams.iter().any(|s| s.kind == SeamKind::CrossHost));
    let mut glow = EdgePortalGlowEvaluator::new();
    let right_edge_x = a_port90.bounds_os.max_x();
    let mid_y = 660.0;

    // Outside enter threshold (> 28 pt) -> hidden
    let g_far = glow.evaluate(
        ScreenPoint::new(right_edge_x - (EDGE_GLOW_ENTER_DISTANCE_PT + 1.0), mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(!g_far.is_visible);
    assert_approx_eq(g_far.alpha, 0.0, 1e-12, "hidden glow alpha");

    // Enter exactly at 28 pt -> visible, alpha == 0.0
    let g_enter = glow.evaluate(
        ScreenPoint::new(right_edge_x - EDGE_GLOW_ENTER_DISTANCE_PT, mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(g_enter.is_visible);
    assert_eq!(g_enter.edge, Some(DisplayEdge::Right));
    assert_approx_eq(g_enter.alpha, 0.0, 1e-12, "alpha at enter threshold 28pt");

    // While holding (fade_dist = 32 pt), 16 pt yields t = 16/28 = 4/7 -> 208/343.
    let g_hold_mid = glow.evaluate(
        ScreenPoint::new(right_edge_x - 16.0, mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(g_hold_mid.is_visible);
    assert_approx_eq(g_hold_mid.alpha, 208.0 / 343.0, 1e-12, "holding smoothstep alpha at 16pt");

    // Entering fresh at 16 pt (midpoint of [4, 28]) -> smoothstep(0.5) = 0.5 exact.
    glow.reset();
    let g_enter_mid = glow.evaluate(
        ScreenPoint::new(right_edge_x - 16.0, mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(g_enter_mid.is_visible);
    assert_approx_eq(g_enter_mid.alpha, 0.5, 1e-12, "entering smoothstep midpoint alpha");

    // Hold hysteresis band (28 < d <= 32 pt): remains active
    let g_hold_30 = glow.evaluate(
        ScreenPoint::new(right_edge_x - 30.0, mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(g_hold_30.is_visible, "must hold inside 28..=32 pt hysteresis band");
    assert!(g_hold_30.alpha > 0.0 && g_hold_30.alpha < 0.05);

    let g_hold_32 = glow.evaluate(
        ScreenPoint::new(right_edge_x - EDGE_GLOW_EXIT_DISTANCE_PT, mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(g_hold_32.is_visible, "exact 32 pt must still hold");
    assert_approx_eq(g_hold_32.alpha, 0.0, 1e-12, "alpha at exit threshold 32pt");

    // Cross > 32 pt -> extinguished
    let g_exit = glow.evaluate(
        ScreenPoint::new(right_edge_x - (EDGE_GLOW_EXIT_DISTANCE_PT + 0.1), mid_y),
        &a_port90,
        &cross_seams,
        true,
    );
    assert!(!g_exit.is_visible);
    assert!(glow.active_seam_id().is_none());

    // Re-approaching to 30 pt while hidden must stay hidden (requires <= 28 pt)
    assert!(
        !glow
            .evaluate(ScreenPoint::new(right_edge_x - 30.0, mid_y), &a_port90, &cross_seams, true)
            .is_visible
    );

    // Full alpha == 1.0 at <= 4 pt
    for dist in [EDGE_GLOW_FULL_ALPHA_DISTANCE_PT, 2.0, 0.0] {
        let g_full = glow.evaluate(
            ScreenPoint::new(right_edge_x - dist, mid_y),
            &a_port90,
            &cross_seams,
            true,
        );
        assert!(g_full.is_visible);
        assert_approx_eq(g_full.alpha, 1.0, 1e-12, "full alpha at <= 4 pt");
    }

    // Glow disallowed immediately resets
    assert!(
        !glow
            .evaluate(ScreenPoint::new(right_edge_x - 1.0, mid_y), &a_port90, &cross_seams, false)
            .is_visible
    );
    assert!(glow.active_seam_id().is_none());

    // --- 1f. 0x14/0x15 optical calibration 0.5 mm convergence ---
    let base_layout = UnifiedWorkspaceLayout {
        layout_revision: 10,
        origin_host_id: ha.clone(),
        updated_at_ms: 5_000,
        nodes: all_nodes.clone(),
    };
    let all_seams = resolve_workspace_seams(&base_layout.nodes);
    let cross_ab_seam = all_seams
        .iter()
        .find(|s| {
            s.kind == SeamKind::CrossHost
                && ((s.anchor_display_key == "A-24-PORT90" && s.target_display_key == "B-27-PORT270")
                    || (s.anchor_display_key == "B-27-PORT270" && s.target_display_key == "A-24-PORT90"))
        })
        .expect("cross-host A-24-PORT90 <-> B-27-PORT270 seam")
        .clone();

    let mut cal = CalibrationStateMachine::new();
    let start_sync = cal
        .start(77, ha.clone(), ha.clone(), &cross_ab_seam.seam_id, &base_layout, 5_100)
        .expect("start 0x14 calibration");
    assert!(start_sync.active);
    assert_eq!(start_sync.reason, CalibrationReason::UserStart);

    // 0x15 16-byte big-endian frame round-trip + error guards
    let frame = CalibrationCursorFrame {
        calibration_id: 77,
        visible: true,
        dragging: true,
        cursor_x_mm: 896.0,
        cursor_y_mm: 120.5,
    };
    let wire = frame.encode().expect("encode 0x15");
    assert_eq!(wire.len(), CALIBRATION_CURSOR_FRAME_LEN);
    assert_eq!(CalibrationCursorFrame::decode(&wire).expect("decode 0x15"), frame);
    assert_eq!(
        CalibrationCursorFrame::decode(&wire[..15]),
        Err(CalibrationError::InvalidFrameLength {
            expected: 16,
            actual: 15,
        })
    );
    assert_eq!(
        cal.update_cursor(CalibrationCursorFrame {
            calibration_id: 78,
            ..frame
        }),
        Err(CalibrationError::CalibrationIdMismatch {
            expected: 77,
            actual: 78,
        })
    );
    cal.update_cursor(frame).expect("accept matching 0x15 frame");

    // Fractional deltas converge strictly to 0.5 mm steps and translate all Host B nodes rigidly.
    let orig_b_main_y = b_port270.y_mm;
    let orig_b_aux_y = b_aux.y_mm;
    let mut cumulative = 0.0;
    for raw_delta in [1.24, -0.31, 3.76, -0.74, 2.22] {
        let applied = cal.apply_offset_delta_mm(raw_delta).expect("apply delta");
        assert_half_mm_aligned(applied, "applied delta");
        cumulative += applied;
    }
    let working = cal.working_layout().expect("active working layout");
    let w_b_main = working
        .nodes
        .iter()
        .find(|n| n.display_key == "B-27-PORT270")
        .unwrap();
    let w_b_aux = working
        .nodes
        .iter()
        .find(|n| n.display_key == "B-16-AUX")
        .unwrap();
    assert_half_mm_aligned(w_b_main.y_mm, "calibrated B-27-PORT270 y_mm");
    assert_half_mm_aligned(w_b_aux.y_mm, "calibrated B-16-AUX y_mm");
    assert_approx_eq(w_b_main.y_mm - orig_b_main_y, cumulative, 1e-9, "main delta");
    assert_approx_eq(w_b_aux.y_mm - orig_b_aux_y, cumulative, 1e-9, "rigid aux delta");

    // Extreme delta clamps to preserve >= SEAM_MIN_OVERLAP_MM (20.0 mm).
    cal.apply_offset_delta_mm(10_000.0).expect("clamped extreme delta");
    let clamped_b = cal
        .working_layout()
        .unwrap()
        .nodes
        .iter()
        .find(|n| n.display_key == "B-27-PORT270")
        .unwrap();
    let overlap_mm = a_port90.max_y_mm().min(clamped_b.max_y_mm()) - a_port90.y_mm.max(clamped_b.y_mm);
    assert!(
        overlap_mm >= SEAM_MIN_OVERLAP_MM - 1e-9,
        "clamped calibration overlap {overlap_mm} must stay >= {SEAM_MIN_OVERLAP_MM} mm"
    );

    // Cancel restores exact pre-calibration layout.
    let (restored, cancel_sync) = cal
        .cancel(CalibrationReason::UserCancel, 5_200)
        .expect("cancel calibration");
    assert!(!cancel_sync.active);
    assert_eq!(restored, base_layout);

    // Confirm commits bumped revision (+1) and updated_at_ms.
    let mut coord = DisplaySyncCoordinator::new(ha.clone());
    coord.set_layout(base_layout.clone());
    coord
        .start_calibration(79, ha.clone(), &cross_ab_seam.seam_id, 5_300)
        .expect("start confirmable calibration");
    coord.adjust_calibration_offset_mm(1.26).expect("snap to +1.5 mm");
    let commit_sync = coord.confirm_calibration(5_400).expect("confirm calibration");
    assert!(!commit_sync.active);
    assert_eq!(commit_sync.reason, CalibrationReason::UserCommit);
    assert_eq!(coord.layout().layout_revision, 11);
    assert_eq!(coord.layout().updated_at_ms, 5_400);

    // --- 1g. Lamport LWW layout_revision merge across 3 nodes + v2 2-node projection ---
    let layout_rev_11_a = UnifiedWorkspaceLayout {
        layout_revision: 11,
        origin_host_id: ha.clone(),
        updated_at_ms: 9_000,
        nodes: vec![a_4k.clone(), c_main.clone()],
    };
    let layout_rev_12_b = UnifiedWorkspaceLayout {
        layout_revision: 12,
        origin_host_id: hb.clone(),
        updated_at_ms: 6_000,
        nodes: all_nodes.clone(),
    };
    let layout_rev_12_c = UnifiedWorkspaceLayout {
        layout_revision: 12,
        origin_host_id: hc.clone(), // hc > hb wins same-revision tie
        updated_at_ms: 5_000,
        nodes: all_nodes.clone(),
    };

    let variants = [layout_rev_11_a, layout_rev_12_b, layout_rev_12_c];
    let perms: [[usize; 3]; 6] = [
        [0, 1, 2],
        [0, 2, 1],
        [1, 0, 2],
        [1, 2, 0],
        [2, 0, 1],
        [2, 1, 0],
    ];
    for perm in perms {
        let mut node_a = DisplaySyncCoordinator::new(ha.clone());
        let mut node_b = DisplaySyncCoordinator::new(hb.clone());
        let mut node_c = DisplaySyncCoordinator::new(hc.clone());
        for idx in perm {
            node_a.merge_layout(&variants[idx]);
            node_b.merge_layout(&variants[idx]);
            node_c.merge_layout(&variants[idx]);
        }
        assert_eq!(node_a.layout(), node_b.layout());
        assert_eq!(node_b.layout(), node_c.layout());
        assert_eq!(node_a.layout().layout_revision, 12);
        assert_eq!(node_a.layout().origin_host_id, hc);

        // v2 2-node projection keeps only A and B nodes, drops C.
        let v2_ab = node_a.layout().project_v2_two_node(&ha, &hb);
        assert_eq!(v2_ab.layout_revision, 12);
        assert_eq!(v2_ab.origin_host_id, hc);
        assert!(v2_ab.nodes.iter().all(|n| n.host_id == ha || n.host_id == hb));
        assert_eq!(v2_ab.nodes.len(), 5);
    }

    // Soft-deactivating a node removes its seams immediately.
    let seams_before = coord.seams().len();
    assert!(coord.set_node_active(&ha, "A-24-PORT90", false));
    assert!(coord.seams().len() < seams_before);
}

// ---------------------------------------------------------------------------
// 2. M4: 3-Host Shared Monitor Matching, Contention Guard & 2500 ms Timeout
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m4_ddc_relay_shared_monitor_contention_and_timeout() {
    let clock = VirtualClock::new(0);
    let mut rng = SplitMix64::new(0x51A0_0007_0002_DDC1);
    let ha = host_a();
    let hb = host_b();
    let hc = host_c();

    // Shared Dell U2723QE across 3 hosts (exact EDID (pnp, serial!=0), mixed case PNP).
    let d_a = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-DEL".into(),
        display_name: "Dell U2723QE".into(),
        pnp_id: "del".into(),
        serial_number: 0x1234_5678,
        is_active: false,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x0F),
    };
    let d_b = DdcMonitorDescriptor {
        host_id: hb.clone(),
        display_key: "B-DEL".into(),
        display_name: "Dell U2723QE".into(),
        pnp_id: "DEL".into(),
        serial_number: 0x1234_5678,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x1B),
    };
    let d_c = DdcMonitorDescriptor {
        host_id: hc.clone(),
        display_key: "C-DEL".into(),
        display_name: "Dell U2723QE".into(),
        pnp_id: "DEL".into(),
        serial_number: 0x1234_5678,
        is_active: false,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x11),
    };

    // Unique PNP fallback (serial = 0) -> matches in Stage 2.
    let pnp_local = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-GSM".into(),
        display_name: "LG UltraFine".into(),
        pnp_id: "GSM".into(),
        serial_number: 0,
        is_active: false,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x11),
    };
    let pnp_peer = DdcMonitorDescriptor {
        host_id: hb.clone(),
        display_key: "B-GSM".into(),
        display_name: "LG UltraFine".into(),
        pnp_id: "gsm".into(),
        serial_number: 0,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x1B),
    };

    // Smart monitor -> must be excluded from DDC matcher.
    let smart_local = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-SMART".into(),
        display_name: "Redmi G Pro 27U".into(),
        pnp_id: "XMI".into(),
        serial_number: 0x9999_0001,
        is_active: false,
        supports_ddc_input: false,
        is_smart_monitor: true,
        anchored_vcp60: None,
    };
    let smart_peer = DdcMonitorDescriptor {
        host_id: hb.clone(),
        display_key: "B-SMART".into(),
        display_name: "Redmi G Pro 27U".into(),
        pnp_id: "XMI".into(),
        serial_number: 0x9999_0001,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: true,
        anchored_vcp60: None,
    };

    // Conflicting non-zero serials with identical PNP -> must be rejected.
    let conflict_local = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-SAM".into(),
        display_name: "Samsung A".into(),
        pnp_id: "SAM".into(),
        serial_number: 111,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };
    let conflict_peer = DdcMonitorDescriptor {
        host_id: hb.clone(),
        display_key: "B-SAM".into(),
        display_name: "Samsung B".into(),
        pnp_id: "SAM".into(),
        serial_number: 222,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };

    // Ambiguous duplicate PNP (2 local vs 1 peer with serial=0) -> rejected in Stage 2.
    let dup_local_1 = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-ASU-1".into(),
        display_name: "ASUS 1".into(),
        pnp_id: "ASU".into(),
        serial_number: 0,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };
    let dup_local_2 = DdcMonitorDescriptor {
        host_id: ha.clone(),
        display_key: "A-ASU-2".into(),
        display_name: "ASUS 2".into(),
        pnp_id: "ASU".into(),
        serial_number: 0,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };
    let dup_peer = DdcMonitorDescriptor {
        host_id: hb.clone(),
        display_key: "B-ASU".into(),
        display_name: "ASUS Peer".into(),
        pnp_id: "ASU".into(),
        serial_number: 0,
        is_active: true,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };

    let matched = SharedMonitorMatcher::match_monitors(
        &[d_a.clone(), pnp_local, smart_local, conflict_local, dup_local_1, dup_local_2],
        &[d_b.clone(), pnp_peer, smart_peer, conflict_peer, dup_peer],
    );
    assert_eq!(matched.len(), 2, "only exact (DEL, serial) and unique (GSM) must match");
    let del_match = matched.iter().find(|m| m.local.display_key == "A-DEL").unwrap();
    assert!(del_match.can_pull_back_via_peer_relay());
    assert_eq!(del_match.peer_anchored_vcp60(), Some(0x1B));
    assert!(matched.iter().any(|m| m.local.display_key == "A-GSM"));

    // 3-host SharedMonitorGroup in topology solver.
    let topo_nodes = vec![
        make_display(ha.clone(), "A-DEL", *b"DEL", 0x1234_5678, 0.0, 0.0, 597.0, 336.0, RectF64::new(0.0, 0.0, 2560.0, 1440.0), (3840, 2160), 0, Some(0x0F)),
        make_display(hb.clone(), "B-DEL", *b"del", 0x1234_5678, 0.0, 0.0, 597.0, 336.0, RectF64::new(0.0, 0.0, 2560.0, 1440.0), (3840, 2160), 0, Some(0x1B)),
        make_display(hc.clone(), "C-DEL", *b"DEL", 0x1234_5678, 0.0, 0.0, 597.0, 336.0, RectF64::new(0.0, 0.0, 2560.0, 1440.0), (3840, 2160), 0, Some(0x11)),
    ];
    let groups = resolve_shared_monitor_groups(&topo_nodes, &[]);
    assert_eq!(groups.len(), 1);
    assert_eq!(groups[0].members.len(), 3);

    // Active video-path responder priority prevents I2C bus contention.
    let mut exec_a = CountingDdcExecutor::new();
    let mut exec_b = CountingDdcExecutor::new();
    let mut exec_c = CountingDdcExecutor::new();
    let candidates = [d_a.clone(), d_b.clone(), d_c.clone()];
    let responder = SharedMonitorMatcher::select_active_video_path_responder(&candidates)
        .expect("host B holds active DDC video path");
    assert_eq!(responder.host_id, hb);

    // Dispatch single relay exclusively to chosen responder.
    let req_pull = DdcRelayRequest::input_switch(0, "DEL", 0x1234_5678, "", 0x0F);
    let ack = if responder.host_id == ha {
        SharedMonitorMatcher::execute_incoming_relay(
            &req_pull,
            std::slice::from_ref(&d_a),
            &mut exec_a,
            14,
        )
    } else if responder.host_id == hb {
        SharedMonitorMatcher::execute_incoming_relay(
            &req_pull,
            std::slice::from_ref(&d_b),
            &mut exec_b,
            14,
        )
    } else {
        SharedMonitorMatcher::execute_incoming_relay(
            &req_pull,
            std::slice::from_ref(&d_c),
            &mut exec_c,
            14,
        )
    };
    assert!(ack.ok);
    assert_eq!(ack.matched_display_key.as_deref(), Some("B-DEL"));
    assert_eq!(ack.applied_value, Some(0x0F));
    assert_eq!(exec_a.writes.len() + exec_b.writes.len() + exec_c.writes.len(), 1);
    assert_eq!(exec_b.writes, vec![("B-DEL".to_owned(), VCP_INPUT_SOURCE, 0x0F)]);

    // Tie-break when 2 hosts both report active: host with anchored_vcp60 wins; then smaller host_id.
    let mut d_c_active_no_anchor = d_c.clone();
    d_c_active_no_anchor.is_active = true;
    d_c_active_no_anchor.anchored_vcp60 = None;
    let mut d_b_active_no_anchor = d_b.clone();
    d_b_active_no_anchor.anchored_vcp60 = None;
    let mut d_c_active_anchor = d_c.clone();
    d_c_active_anchor.is_active = true;
    assert_eq!(
        SharedMonitorMatcher::select_active_video_path_responder(&[
            d_b_active_no_anchor,
            d_c_active_anchor.clone(),
        ])
        .unwrap()
        .host_id,
        hc,
        "host holding anchored_vcp60 must win over unanchored active host"
    );
    assert_eq!(
        SharedMonitorMatcher::select_active_video_path_responder(&[d_c_active_no_anchor, d_b.clone()])
            .unwrap()
            .host_id,
        hb
    );
    assert_eq!(
        SharedMonitorMatcher::select_active_video_path_responder(&[d_c_active_anchor, d_b.clone()])
            .unwrap()
            .host_id,
        hb,
        "lexicographically smaller host_id wins tie deterministically"
    );

    // Structured error acks: TargetInactive, TargetNotFound, DdcNotSupported, BusWriteFailed.
    let ack_inactive = SharedMonitorMatcher::execute_incoming_relay(
        &req_pull,
        std::slice::from_ref(&d_a),
        &mut exec_a,
        5,
    );
    assert_eq!(ack_inactive.error_code, Some(DdcRelayErrorCode::TargetInactive));
    let ack_not_found = SharedMonitorMatcher::execute_incoming_relay(
        &DdcRelayRequest::input_switch(2, "ZZZ", 99, "", 0x0F),
        std::slice::from_ref(&d_b),
        &mut exec_b,
        5,
    );
    assert_eq!(ack_not_found.error_code, Some(DdcRelayErrorCode::TargetNotFound));
    let inactive_malformed = DdcMonitorDescriptor {
        pnp_id: "!".into(),
        ..d_a.clone()
    };
    let ack_malformed_pnp = SharedMonitorMatcher::execute_incoming_relay(
        &DdcRelayRequest::input_switch(3, "", 0, "", 0x0F),
        &[inactive_malformed],
        &mut exec_a,
        5,
    );
    assert_eq!(
        ack_malformed_pnp.error_code,
        Some(DdcRelayErrorCode::TargetNotFound),
        "empty/malformed pnp_id must not false-match None == None as TargetInactive"
    );
    let mut d_b_no_ddc = d_b.clone();
    d_b_no_ddc.supports_ddc_input = false;
    let ack_no_ddc =
        SharedMonitorMatcher::execute_incoming_relay(&req_pull, &[d_b_no_ddc], &mut exec_b, 5);
    assert_eq!(ack_no_ddc.error_code, Some(DdcRelayErrorCode::DdcNotSupported));
    let mut fail_exec = CountingDdcExecutor::failing("i2c NACK");
    let ack_bus = SharedMonitorMatcher::execute_incoming_relay(
        &req_pull,
        std::slice::from_ref(&d_b),
        &mut fail_exec,
        5,
    );
    assert_eq!(ack_bus.error_code, Some(DdcRelayErrorCode::BusWriteFailed));

    // Packet-drop chaos round-trip across SimLink + exact 2500 ms timeout expiry.
    let mut coord = DisplaySyncCoordinator::new(ha.clone());
    let mut link = SimLink::new(LinkConfig {
        base_one_way_us: 2_000,
        jitter: JitterDistribution::Uniform { max_us: 5_000 },
        random_loss_prob: 0.45,
        burst_loss_trigger_prob: 0.0,
        burst_loss_min_len: 0,
        burst_loss_max_len: 0,
        awdl0_period_us: None,
        awdl0_spike_rtt_us: 0,
        awdl0_window_us: 0,
        awdl0_asymmetric: false,
        link_down: false,
    });
    let mut ack_queue: SimEventQueue<DdcRelayAck> = SimEventQueue::new();
    let vcp_ops: [(u8, u16); 4] = [
        (VCP_INPUT_SOURCE, 0x0F),
        (VCP_AUDIO_VOLUME, 65),
        (VCP_AUDIO_MUTE, 1),
        (VCP_LG_EXTENDED_INPUT, 0x011B),
    ];

    let mut sent_times = Vec::new();
    let mut expected_successes = 0usize;
    let mut expected_timeouts = 0usize;
    let mut exec_chaos = CountingDdcExecutor::new();

    for i in 0..24 {
        let send_ms = i as i64 * 100;
        clock.set_us(send_ms * 1_000);
        let (vcp_code, target_value) = vcp_ops[i % vcp_ops.len()];
        let req = DdcRelayRequest {
            request_id: 0,
            pnp_id: "DEL".into(),
            serial_number: 0x1234_5678,
            target_display_key: String::new(),
            vcp_code,
            target_value,
            timeout_ms: DDC_RELAY_DEFAULT_TIMEOUT_MS,
        };
        let pending = coord.register_ddc_relay(hb.clone(), req, send_ms);
        assert_eq!(pending.deadline_ms, send_ms + i64::from(DDC_RELAY_DEFAULT_TIMEOUT_MS));
        sent_times.push((pending.request_id, send_ms));

        match link.sample_one_way(clock.now_us(), &mut rng) {
            LinkDelivery::Deliver { delay_us: fwd_us, .. } => {
                let elapsed_ms = (fwd_us / 1_000).max(1) as u32;
                let ack = SharedMonitorMatcher::execute_incoming_relay(
                    &pending.request,
                    std::slice::from_ref(&d_b),
                    &mut exec_chaos,
                    elapsed_ms,
                );
                assert!(ack.ok);
                match link.sample_one_way(clock.now_us() + fwd_us, &mut rng) {
                    LinkDelivery::Deliver { delay_us: back_us, .. } => {
                        expected_successes += 1;
                        ack_queue.push(clock.now_us() + fwd_us + back_us, ack);
                    }
                    _ => expected_timeouts += 1,
                }
            }
            _ => expected_timeouts += 1,
        }
    }
    assert!(expected_successes > 0, "chaos seed must exercise successful round-trips");
    assert!(expected_timeouts > 0, "chaos seed must exercise packet-drop timeouts");

    // Deliver all surviving acks well before their 2500 ms deadlines.
    let mut completed_ok = 0usize;
    while let Some((_, ack)) = ack_queue.pop_due(10_000_000) {
        let entry = coord.complete_ddc_relay(&ack).expect("pending relay entry");
        assert_eq!(entry.request_id, ack.request_id);
        assert!(ack.ok);
        completed_ok += 1;
    }
    assert_eq!(completed_ok, expected_successes);
    assert_eq!(coord.ddc_tracker().pending_count(), expected_timeouts);

    // Verify exact 2500 ms expiry boundary for every single dropped request.
    let mut timed_out_ids = Vec::new();
    for (req_id, sent_ms) in sent_times {
        let before = coord.poll_ddc_timeouts(sent_ms + i64::from(DDC_RELAY_DEFAULT_TIMEOUT_MS) - 1);
        assert!(
            !before.iter().any(|a| a.request_id == req_id),
            "request {req_id} must NOT expire at 2499 ms"
        );
        let at_exact = coord.poll_ddc_timeouts(sent_ms + i64::from(DDC_RELAY_DEFAULT_TIMEOUT_MS));
        for ack in at_exact {
            assert!(!ack.ok);
            assert_eq!(ack.error_code, Some(DdcRelayErrorCode::Timeout));
            assert_eq!(ack.elapsed_ms, DDC_RELAY_DEFAULT_TIMEOUT_MS);
            timed_out_ids.push(ack.request_id);
        }
    }
    assert_eq!(timed_out_ids.len(), expected_timeouts);
    assert_eq!(coord.ddc_tracker().pending_count(), 0);
}

// ---------------------------------------------------------------------------
// 3. M4: PortHostSync 9s/45s TTL & Choice-B Sticky Port Attribution
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m4_port_host_sync_ttl_and_choice_b_sticky_attribution() {
    let clock = VirtualClock::new(100_000_000); // start at 100 s uptime
    let ha_lease = host_a().to_synthetic_lease_id();
    let hb_lease = host_b().to_synthetic_lease_id();
    let hc_lease = host_c().to_synthetic_lease_id();
    assert!(is_valid_host_token(ha_lease.as_str()));
    assert!(is_valid_host_token(hb_lease.as_str()));
    assert!(is_valid_host_token(hc_lease.as_str()));

    // Verify BLE PORT_HOST codec round-trip across all 4 ports {23, 24, 29, 30} + Clear(0).
    for port in [23u16, 24, 29, 30] {
        let cmd = BlePortHostCommand::Claim {
            source: port,
            os: ConnectedHostOs::Mac,
            host_id: ha_lease.as_str().to_owned(),
        };
        let line = cmd.format().expect("format BLE claim");
        assert_eq!(BlePortHostCommand::parse(&line).expect("parse BLE claim"), cmd);
    }
    let clr = BlePortHostCommand::Clear {
        source: 0,
        host_id: ha_lease.as_str().to_owned(),
    };
    assert_eq!(BlePortHostCommand::parse(&clr.format().unwrap()).unwrap(), clr);
    assert!(BlePortHostCommand::Claim {
        source: 99,
        os: ConnectedHostOs::Win,
        host_id: hb_lease.as_str().to_owned(),
    }
    .format()
    .is_err());

    // Simulate ADB probe output and 9 s renew heartbeat keeping Host A alive while Host B expires.
    let mut leases: Vec<PortHostLease> = Vec::new();
    let plugged_all: BTreeSet<u16> = [23, 24, 29, 30].into_iter().collect();
    let mut renew_count_a = 0u32;

    let t_start = (clock.now_us() / 1_000_000) as u64;
    assert!(PortHostSync::should_renew(None, t_start));
    leases = PortHostSync::claiming(&leases, 23, ConnectedHostOs::Mac, ha_lease.as_str(), t_start, Some(&plugged_all));
    let mut last_claim_a = Some(t_start);
    leases = PortHostSync::claiming(&leases, 24, ConnectedHostOs::Win, hb_lease.as_str(), t_start, Some(&plugged_all));
    leases = PortHostSync::claiming(&leases, 30, ConnectedHostOs::Ohos, hc_lease.as_str(), t_start, Some(&plugged_all));

    // Step uptime 0..=45 s in 1 s increments: A renews every 9 s; B & C stop renewing.
    for sec in 1..=LEASE_TTL_SEC {
        clock.advance_us(1_000_000);
        let now_sec = (clock.now_us() / 1_000_000) as u64;
        if PortHostSync::should_renew(last_claim_a, now_sec) {
            assert_eq!(now_sec - last_claim_a.unwrap(), RENEW_INTERVAL_SEC);
            leases = PortHostSync::claiming(&leases, 23, ConnectedHostOs::Mac, ha_lease.as_str(), now_sec, Some(&plugged_all));
            last_claim_a = Some(now_sec);
            renew_count_a += 1;
        }
        let active = PortHostSync::active_leases(&leases, Some(now_sec), Some(&plugged_all));
        assert_eq!(
            active.len(),
            3,
            "at sec={sec} <= {LEASE_TTL_SEC}s all 3 leases (incl. port 30) must remain active"
        );
    }
    assert_eq!(renew_count_a, 5, "45 / 9 == 5 renewals for Host A");

    // Step to exact uptime + 46 s (> 45 s TTL): B (port 24) and C (port 30) expire; A stays alive.
    clock.advance_us(1_000_000);
    let now_46 = (clock.now_us() / 1_000_000) as u64;
    let active_46 = PortHostSync::active_leases(&leases, Some(now_46), Some(&plugged_all));
    assert_eq!(active_46.len(), 1);
    assert_eq!(active_46[0].port, 23);
    assert_eq!(active_46[0].host_id.as_deref(), Some(ha_lease.as_str()));

    // Future-skewed lease timestamp (ts > now_uptime) must be rejected.
    let future_lease = PortHostLease {
        port: 29,
        os: ConnectedHostOs::Linux,
        host_id: Some("LINX1234".into()),
        uptime_sec: Some(now_46 + 5),
    };
    assert!(PortHostSync::active_leases(&[future_lease], Some(now_46), Some(&plugged_all)).is_empty());

    // Verify full ADB probe round-trip encoding/decoding & tv_input unplug parsing.
    let encoded_cmd = PortHostSync::format_adb_put_command(&active_46);
    assert!(encoded_cmd.starts_with(&format!("settings put global {PORT_HOST_SETTINGS_KEY} ")));
    let probe_output = format!(
        "{now_46}.42 99999.10\n{}\n\
         HDMIInputService/HW5 state: 0\n\
         HDMIInputService/HW6 state: 1\n\
         DpInputService/HW9 state: 0\n",
        PortHostSync::encode_adb_leases(&active_46)
    );
    let snapshot = PortHostSync::parse_adb_probe_output(&probe_output);
    assert_eq!(snapshot.uptime_sec, Some(now_46));
    let plugged = snapshot.plugged_ports.as_ref().expect("plugged set");
    assert!(plugged.contains(&23));
    assert!(!plugged.contains(&24), "state: 1 must mark port 24 unplugged");
    assert!(plugged.contains(&29));
    assert!(plugged.contains(&30), "port 30 has no tv_input probe and is never evicted");
    assert_eq!(snapshot.active_leases().len(), 1);
    assert_eq!(PortHostSync::encode_adb_leases(&[]), PORT_HOST_NONE_VALUE);

    // Choice-B sticky attribution: survives transient source flickers, clears on unplug (`state != 0`).
    let mut coord = DisplaySyncCoordinator::new(host_a());
    let out_lock = coord.evaluate_port_host(
        "mon-redmi",
        &PortHostAttributionInput {
            local_host_id: ha_lease.as_str().to_owned(),
            local_os: ConnectedHostOs::Mac,
            linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Hdmi)),
            current_source: Some(23),
            locked_local_port: None,
            raw_leases: active_46.clone(),
            plugged_ports: Some([23, 24, 29, 30].into_iter().collect()),
            supported_ports: Some([23, 24, 29].into_iter().collect()),
            allow_dp_to_hdmi_fallback: false,
        },
    );
    assert_eq!(out_lock.locked_local_port, Some(23));
    assert_eq!(out_lock.action, PortHostAttributionAction::Claim { source: 23 });
    assert!(out_lock.lock_changed);
    assert_eq!(coord.locked_port_for_monitor("mon-redmi"), Some(23));

    for flicker_src in [Some(24), Some(29), None, Some(30), Some(24)] {
        let out_flicker = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
            local_host_id: ha_lease.as_str().to_owned(),
            local_os: ConnectedHostOs::Mac,
            linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Hdmi)),
            current_source: flicker_src,
            locked_local_port: Some(23),
            raw_leases: active_46.clone(),
            plugged_ports: Some([23, 24, 29, 30].into_iter().collect()),
            supported_ports: Some([23, 24, 29].into_iter().collect()),
            allow_dp_to_hdmi_fallback: false,
        });
        assert_eq!(out_flicker.locked_local_port, Some(23), "sticky lock must survive flicker {flicker_src:?}");
        assert!(!out_flicker.lock_changed);
        assert_eq!(out_flicker.action, PortHostAttributionAction::Claim { source: 23 });
    }

    // Cable unplug on port 23 (`state: 2` != 0) clears sticky lock immediately.
    let unplug_probe = PortHostSync::parse_plugged_ports_from_tv_input(&[
        "HDMIInputService/HW5 state: 2",
        "HDMIInputService/HW6 state: 0",
        "DpInputService/HW9 state: 0",
    ])
    .expect("unplug set");
    assert!(!unplug_probe.contains(&23));
    assert!(PortHostSync::active_leases(&active_46, Some(now_46), Some(&unplug_probe)).is_empty());

    let out_unplug = coord.evaluate_port_host(
        "mon-redmi",
        &PortHostAttributionInput {
            local_host_id: ha_lease.as_str().to_owned(),
            local_os: ConnectedHostOs::Mac,
            linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Hdmi)),
            current_source: Some(24),
            locked_local_port: Some(23),
            raw_leases: vec![PortHostLease {
                port: 24,
                os: ConnectedHostOs::Win,
                host_id: Some(hb_lease.as_str().to_owned()),
                uptime_sec: Some(now_46),
            }],
            plugged_ports: Some(unplug_probe),
            supported_ports: Some([23, 24, 29].into_iter().collect()),
            allow_dp_to_hdmi_fallback: false,
        },
    );
    assert_eq!(out_unplug.locked_local_port, None);
    assert_eq!(out_unplug.action, PortHostAttributionAction::Clear);
    assert!(out_unplug.lock_changed);
    assert_eq!(coord.locked_port_for_monitor("mon-redmi"), None);

    // DP-to-HDMI adapter fallback avoids colliding with Host B's active lease on HDMI1 (23).
    let host_b_on_23 = vec![PortHostLease {
        port: 23,
        os: ConnectedHostOs::Win,
        host_id: Some(hb_lease.as_str().to_owned()),
        uptime_sec: Some(now_46),
    }];
    let plugged_hdmi_only: BTreeSet<u16> = [23, 24].into_iter().collect();

    let no_fb = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: hc_lease.as_str().to_owned(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(24),
        locked_local_port: None,
        raw_leases: host_b_on_23.clone(),
        plugged_ports: Some(plugged_hdmi_only.clone()),
        supported_ports: Some([23, 24, 29].into_iter().collect()),
        allow_dp_to_hdmi_fallback: false,
    });
    assert_eq!(no_fb.locked_local_port, None, "fallback disabled must not claim HDMI");

    let fb_ok = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: hc_lease.as_str().to_owned(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(23), // currently viewing Host B's HDMI1
        locked_local_port: None,
        raw_leases: host_b_on_23.clone(),
        plugged_ports: Some(plugged_hdmi_only.clone()),
        supported_ports: Some([23, 24, 29].into_iter().collect()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(fb_ok.locked_local_port, Some(24), "DP-to-HDMI fallback must pick free HDMI2 (24)");
    assert_eq!(fb_ok.action, PortHostAttributionAction::Claim { source: 24 });

    // If another host subsequently occupies fallback port 24, Host C yields immediately (no collision).
    let both_hdmi_occupied = vec![
        PortHostLease {
            port: 23,
            os: ConnectedHostOs::Win,
            host_id: Some(hb_lease.as_str().to_owned()),
            uptime_sec: Some(now_46),
        },
        PortHostLease {
            port: 24,
            os: ConnectedHostOs::Linux,
            host_id: Some("LINX9999".into()),
            uptime_sec: Some(now_46),
        },
    ];
    let fb_yield = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: hc_lease.as_str().to_owned(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(24),
        locked_local_port: Some(24),
        raw_leases: both_hdmi_occupied,
        plugged_ports: Some(plugged_hdmi_only.clone()),
        supported_ports: Some([23, 24, 29].into_iter().collect()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(fb_yield.locked_local_port, None);
    assert_eq!(fb_yield.action, PortHostAttributionAction::Clear);

    // Once Host B's lease expires at uptime > 45 s, Host C can cleanly acquire port 23.
    let expired_filtered =
        PortHostSync::active_leases(&host_b_on_23, Some(now_46 + LEASE_TTL_SEC + 1), Some(&plugged_hdmi_only));
    assert!(expired_filtered.is_empty());
    let fb_reclaim = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: hc_lease.as_str().to_owned(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(23),
        locked_local_port: None,
        raw_leases: expired_filtered,
        plugged_ports: Some([23].into_iter().collect()),
        supported_ports: Some([23, 24, 29].into_iter().collect()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(fb_reclaim.locked_local_port, Some(23));
}

// ---------------------------------------------------------------------------
// 4. M4: OffHostDisconnectPolicy 900 ms Debounce Chaos & 0 ms Reconnect
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m4_off_host_debounce_zero_false_disconnect() {
    let clock = VirtualClock::new(1_000_000); // 1,000 ms
    let mut rng = SplitMix64::new(0x51A0_0007_0004_0900);
    let mut state = OffHostDisconnectState::new();
    let displays = vec![builtin_display(1, true), external_display(2, true)];
    let flap_durations_ms: [i64; 5] = [100, 250, 450, 700, 899];

    let mut false_disconnects = 0usize;
    for iter in 0..250usize {
        let on_remote_ms = if iter < flap_durations_ms.len() {
            flap_durations_ms[iter]
        } else {
            flap_durations_ms[rng.range_u64(0, (flap_durations_ms.len() - 1) as u64) as usize]
        };
        let remote_src = if iter % 2 == 0 { 23 } else { 24 };

        // Flip to remote port at t0.
        let t0 = clock.now_us() / 1_000;
        let ev_enter = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays.clone(),
                monitors: vec![make_off_host_monitor(
                    "mon-a",
                    Some(2),
                    true,
                    Some(remote_src),
                    None,
                    Some(29),
                    false,
                )],
            },
            &mut state,
            t0,
        );
        if ev_enter
            .actions
            .iter()
            .any(|a| matches!(a, OffHostDisconnectAction::Disconnect { .. }))
        {
            false_disconnects += 1;
        }
        assert_eq!(ev_enter.next_wakeup_delay_ms, Some(DISCONNECT_DEBOUNCE_MS));

        // Hold strictly less than 900 ms (including exact 899 ms boundary).
        clock.advance_us(on_remote_ms * 1_000);
        let t_hold = clock.now_us() / 1_000;
        let ev_hold = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays.clone(),
                monitors: vec![make_off_host_monitor(
                    "mon-a",
                    Some(2),
                    true,
                    Some(remote_src),
                    None,
                    Some(29),
                    false,
                )],
            },
            &mut state,
            t_hold,
        );
        if ev_hold
            .actions
            .iter()
            .any(|a| matches!(a, OffHostDisconnectAction::Disconnect { .. }))
        {
            false_disconnects += 1;
        }

        // Flip back to local port (29).
        clock.advance_us(20_000);
        let ev_back = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays.clone(),
                monitors: vec![make_off_host_monitor(
                    "mon-a",
                    Some(2),
                    true,
                    Some(29),
                    None,
                    Some(29),
                    false,
                )],
            },
            &mut state,
            clock.now_us() / 1_000,
        );
        assert!(ev_back.actions.is_empty());
        clock.advance_us(50_000);
    }
    assert_eq!(false_disconnects, 0, "0 false soft-disconnects allowed inside 900 ms window");

    // Remote-to-remote flap resets the 900 ms window cleanly (500 ms on 23 -> 500 ms on 24).
    let t_r = clock.now_us() / 1_000;
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut state,
        t_r,
    );
    let ev_rr = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(24), None, Some(29), false)],
        },
        &mut state,
        t_r + 500,
    );
    assert!(ev_rr.actions.is_empty());
    assert!(
        OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays.clone(),
                monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(24), None, Some(29), false)],
            },
            &mut state,
            t_r + 1_000,
        )
        .actions
        .is_empty(),
        "remote source change must restart debounce timer"
    );

    // Exact 900 ms continuous on_other_host emits Disconnect.
    let ev_disc = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(24), None, Some(29), false)],
        },
        &mut state,
        t_r + 500 + DISCONNECT_DEBOUNCE_MS,
    );
    assert_eq!(
        ev_disc.actions,
        vec![OffHostDisconnectAction::Disconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            local_port: 29,
            remote_source: 24,
        }]
    );
    assert!(state.is_auto_disconnected("mon-a"));

    // 0 ms optimistic immediate reconnect when switching back to local_port.
    let t_disc = t_r + 500 + DISCONNECT_DEBOUNCE_MS;
    let displays_ext_off = vec![builtin_display(1, true), external_display(2, false)];
    let ev_rec_local = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays_ext_off.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(29), None, Some(29), false)],
        },
        &mut state,
        t_disc, // 0 ms elapsed!
    );
    assert_eq!(
        ev_rec_local.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::ReturnedToLocalHost,
        }]
    );
    assert!(!state.is_auto_disconnected("mon-a"));

    // Repeat disconnect and verify 0 ms optimistic reconnect via pending_local_switch_target.
    let t2 = t_disc + 2_000;
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut state,
        t2,
    );
    let ev_disc2 = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays,
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut state,
        t2 + DISCONNECT_DEBOUNCE_MS,
    );
    assert_eq!(ev_disc2.actions.len(), 1);
    assert!(state.is_auto_disconnected("mon-a"));

    // Monitor still reports remote source 23, but pending_local_switch_target is 29 -> 0 ms reconnect.
    let ev_rec_pending = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: displays_ext_off,
            monitors: vec![make_off_host_monitor(
                "mon-a",
                Some(2),
                true,
                Some(23),
                Some(29),
                Some(29),
                false,
            )],
        },
        &mut state,
        t2 + DISCONNECT_DEBOUNCE_MS, // exact 0 ms latency
    );
    assert_eq!(
        ev_rec_pending.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::ReturnedToLocalHost,
        }]
    );
    assert!(!state.is_auto_disconnected("mon-a"));
}

// ---------------------------------------------------------------------------
// 5. M4: Clamshell & Dual Anti-Headless Guard + Manual Override + Feature Off
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m4_clamshell_and_dual_headless_guard() {
    // 5a. MacBook Clamshell mode (only 1 external physical display active, plus a virtual dummy).
    let mut state = OffHostDisconnectState::new();
    let clamshell_displays = vec![external_display(2, true), virtual_display(99, true)];
    assert!(!OffHostDisconnectPolicy::can_disable_physical_display(2, &clamshell_displays));

    for t in [0i64, 900, 1_500, 5_000, 15_000] {
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: clamshell_displays.clone(),
                monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
            },
            &mut state,
            t,
        );
        assert!(ev.actions.is_empty(), "Clamshell last visible display must NEVER disconnect (t={t})");
    }
    assert_eq!(state.auto_disconnected_count(), 0);

    // 5b. Multi-display batch where ALL physical displays simultaneously switch off-host.
    let mut batch_state = OffHostDisconnectState::new();
    let dual_ext = vec![external_display(2, true), external_display(3, true)];
    let dual_monitors = vec![
        make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false),
        make_off_host_monitor("mon-b", Some(3), true, Some(24), None, Some(23), false),
    ];
    for t in [0i64, 900, 2_000] {
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: dual_ext.clone(),
                monitors: dual_monitors.clone(),
            },
            &mut batch_state,
            t,
        );
        assert!(ev.actions.is_empty(), "batch anti-headless guard must never leave 0 visible displays");
    }
    assert_eq!(batch_state.auto_disconnected_count(), 0);

    // With builtin display open, both off-host externals safely disconnect while builtin stays visible.
    let mut tri_state = OffHostDisconnectState::new();
    let tri_displays = vec![builtin_display(1, true), external_display(2, true), external_display(3, true)];
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: tri_displays.clone(),
            monitors: dual_monitors.clone(),
        },
        &mut tri_state,
        0,
    );
    let ev_tri = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: tri_displays,
            monitors: dual_monitors,
        },
        &mut tri_state,
        DISCONNECT_DEBOUNCE_MS,
    );
    assert_eq!(ev_tri.actions.len(), 2);
    assert_eq!(tri_state.auto_disconnected_count(), 2);
    assert!(ev_tri.actions.iter().all(|a| matches!(a, OffHostDisconnectAction::Disconnect { display_id, .. } if *display_id != 1)));

    // 5c. manual_stay_on_source prevents re-disconnect after user manually re-enables display on remote source.
    let mut man_state = OffHostDisconnectState::new();
    let open_displays = vec![builtin_display(1, true), external_display(2, true)];
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut man_state,
        0,
    );
    assert_eq!(
        OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: open_displays.clone(),
                monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
            },
            &mut man_state,
            DISCONNECT_DEBOUNCE_MS,
        )
        .actions
        .len(),
        1
    );

    // User manually re-enables display 2 while still on remote source 23.
    man_state.note_user_manual_enable("mon-a", Some(23), Some(29));
    for t in [1_000i64, 2_000, 5_000, 10_000] {
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: open_displays.clone(),
                monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
            },
            &mut man_state,
            t,
        );
        assert!(ev.actions.is_empty(), "manual_stay_on_source must suppress re-disconnect on source 23");
    }

    // Switching to a different remote source (24) clears the override and disconnects after 900 ms.
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_displays.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(24), None, Some(29), false)],
        },
        &mut man_state,
        11_000,
    );
    let ev_new_src = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_displays,
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(24), None, Some(29), false)],
        },
        &mut man_state,
        11_000 + DISCONNECT_DEBOUNCE_MS,
    );
    assert_eq!(ev_new_src.actions.len(), 1);

    // 5d. Feature-off & topology-rebuild reconnect auto-disconnected displays WITHOUT touching manually disabled ones.
    let setup_auto_and_manual = || {
        let mut st = OffHostDisconnectState::new();
        let displays = vec![builtin_display(1, true), external_display(2, true), external_display(3, false)];
        st.note_user_manual_disable("mon-manual");
        let monitors = vec![
            make_off_host_monitor("mon-auto", Some(2), true, Some(23), None, Some(29), false),
            make_off_host_monitor("mon-manual", Some(3), true, Some(24), None, Some(23), false),
        ];
        let _ = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays.clone(),
                monitors: monitors.clone(),
            },
            &mut st,
            0,
        );
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: displays,
                monitors: monitors.clone(),
            },
            &mut st,
            DISCONNECT_DEBOUNCE_MS,
        );
        assert_eq!(ev.actions.len(), 1);
        assert!(st.is_auto_disconnected("mon-auto"));
        assert!(!st.is_auto_disconnected("mon-manual"));
        (st, monitors)
    };

    let (mut st_off, monitors_off) = setup_auto_and_manual();
    let displays_after = vec![builtin_display(1, true), external_display(2, false), external_display(3, false)];
    let ev_off = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: false,
            is_topology_rebuild_active: false,
            current_displays: displays_after.clone(),
            monitors: monitors_off,
        },
        &mut st_off,
        1_200,
    );
    assert_eq!(
        ev_off.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-auto".into(),
            display_id: 2,
            reason: OffHostReconnectReason::FeatureDisabled,
        }],
        "feature-off must NOT touch manually disabled mon-manual"
    );

    let (mut st_reb, monitors_reb) = setup_auto_and_manual();
    let ev_reb = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: true,
            current_displays: displays_after.clone(),
            monitors: monitors_reb,
        },
        &mut st_reb,
        1_200,
    );
    assert_eq!(
        ev_reb.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-auto".into(),
            display_id: 2,
            reason: OffHostReconnectReason::TopologyRebuildRequested,
        }],
        "topology-rebuild must NOT touch manually disabled mon-manual"
    );

    let (mut st_reb2, _) = setup_auto_and_manual();
    let direct_reb = OffHostDisconnectPolicy::reconnect_all_for_topology_rebuild(&displays_after, &mut st_reb2);
    assert_eq!(direct_reb, ev_reb.actions);
}

// ---------------------------------------------------------------------------
// 6. M4: 15 s OfflineSafetyTimeout Escape Hatch & Peer-Confirmed Suppression
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m4_offline_safety_timeout_15s_escape_and_peer_confirmed_suppression() {
    let clock = VirtualClock::new(1_000_000); // 1,000 ms
    let mut state = OffHostDisconnectState::new();
    let open_active = vec![builtin_display(1, true), external_display(2, true)];
    let open_ext_off = vec![builtin_display(1, true), external_display(2, false)];

    // Auto-disconnect display 2 at t = 1,900 ms.
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_active.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut state,
        clock.now_us() / 1_000,
    );
    clock.advance_us(DISCONNECT_DEBOUNCE_MS * 1_000);
    let ev_d = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_active,
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut state,
        clock.now_us() / 1_000,
    );
    assert_eq!(ev_d.actions.len(), 1);
    assert!(state.is_auto_disconnected("mon-a"));

    // 6a. Dual-channel loss (BLE/ADB & Peer TCP both down): silent through 14,999 ms, escape at 15,000 ms.
    clock.advance_us(100_000);
    let offline_start_ms = clock.now_us() / 1_000;
    let offline_unconfirmed = vec![make_off_host_monitor(
        "mon-a",
        Some(2),
        false,
        None,
        None,
        Some(29),
        false,
    )];

    for elapsed in [0i64, 5_000, 10_000, OFFLINE_SAFETY_TIMEOUT_MS - 2, OFFLINE_SAFETY_TIMEOUT_MS - 1] {
        let now_ms = offline_start_ms + elapsed;
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: open_ext_off.clone(),
                monitors: offline_unconfirmed.clone(),
            },
            &mut state,
            now_ms,
        );
        assert!(ev.actions.is_empty(), "must NOT reconnect before 15,000 ms (elapsed={elapsed} ms)");
        assert!(state.is_auto_disconnected("mon-a"));
        if elapsed == OFFLINE_SAFETY_TIMEOUT_MS - 1 {
            assert_eq!(ev.next_wakeup_delay_ms, Some(10));
        }
    }

    // Exact 15,000 ms: unconditional OfflineSafetyTimeout reconnect fires!
    let ev_escape = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: offline_unconfirmed,
        },
        &mut state,
        offline_start_ms + OFFLINE_SAFETY_TIMEOUT_MS,
    );
    assert_eq!(
        ev_escape.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }]
    );
    assert!(!state.is_auto_disconnected("mon-a"));

    // 6b. Channel recovery before 15,000 ms resets offline timer.
    let mut rec_state = OffHostDisconnectState::new();
    let t_b = 50_000i64;
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut rec_state,
        t_b,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut rec_state,
        t_b + DISCONNECT_DEBOUNCE_MS,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), false, None, None, Some(29), false)],
        },
        &mut rec_state,
        t_b + 1_000,
    );
    // Recover online at +14,000 ms -> clears offline timer.
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut rec_state,
        t_b + 15_000,
    );
    // Drop again at +16,000 ms: at +30,999 ms (14,999 ms into new outage) still suppressed!
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), false, None, None, Some(29), false)],
        },
        &mut rec_state,
        t_b + 16_000,
    );
    assert!(OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: vec![make_off_host_monitor("mon-a", Some(2), false, None, None, Some(29), false)],
        },
        &mut rec_state,
        t_b + 16_000 + OFFLINE_SAFETY_TIMEOUT_MS - 1,
    )
    .actions
    .is_empty());

    // 6c. Peer-confirmed suppression invariant:
    // While peer_confirmed_active_on_peer == true AND host has >= 1 other active locally visible
    // physical display, offline safety reconnect is suppressed (no flicker), and resumes immediately
    // if the other display disappears (Clamshell transition).
    let mut sup_state = OffHostDisconnectState::new();
    let t_c = 100_000i64;
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut sup_state,
        t_c,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut sup_state,
        t_c + DISCONNECT_DEBOUNCE_MS,
    );
    assert!(sup_state.is_auto_disconnected("mon-a"));

    let offline_peer_confirmed = vec![make_off_host_monitor(
        "mon-a",
        Some(2),
        false,
        None,
        None,
        Some(29),
        true,
    )];
    for elapsed in [0i64, OFFLINE_SAFETY_TIMEOUT_MS, 30_000, 60_000] {
        let ev = OffHostDisconnectPolicy::evaluate(
            &OffHostDisconnectInput {
                feature_enabled: true,
                is_topology_rebuild_active: false,
                current_displays: open_ext_off.clone(),
                monitors: offline_peer_confirmed.clone(),
            },
            &mut sup_state,
            t_c + 1_000 + elapsed,
        );
        assert!(
            ev.actions.is_empty(),
            "peer-confirmed suppression must hold while builtin display 1 is visible (elapsed={elapsed})"
        );
        assert!(sup_state.is_auto_disconnected("mon-a"));
    }

    // If the ONLY other physical display (3) is also confirmed active on peer (not locally visible),
    // suppression must NOT hold.
    let no_local_visible = vec![external_display(2, false), external_display(3, true)];
    let both_on_peer = vec![
        make_off_host_monitor("mon-a", Some(2), false, None, None, Some(29), true),
        make_off_host_monitor("mon-b", Some(3), false, None, None, Some(23), true),
    ];
    let ev_no_local = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: no_local_visible,
            monitors: both_on_peer,
        },
        &mut sup_state,
        t_c + 61_001,
    );
    assert_eq!(
        ev_no_local.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }],
        "suppression must end immediately once no other locally visible physical display remains"
    );

    // Repeat specifically for Clamshell transition (builtin lid closes -> disappears from display list).
    let mut clam_state = OffHostDisconnectState::new();
    let t_d = 200_000i64;
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut clam_state,
        t_d,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, true), external_display(2, true)],
            monitors: vec![make_off_host_monitor("mon-a", Some(2), true, Some(23), None, Some(29), false)],
        },
        &mut clam_state,
        t_d + DISCONNECT_DEBOUNCE_MS,
    );
    // Suppressed while lid is open through 20 s offline.
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off.clone(),
            monitors: offline_peer_confirmed.clone(),
        },
        &mut clam_state,
        t_d + 1_000,
    );
    assert!(OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: open_ext_off,
            monitors: offline_peer_confirmed.clone(),
        },
        &mut clam_state,
        t_d + 21_000,
    )
    .actions
    .is_empty());

    // Lid closes (Clamshell): builtin display 1 becomes inactive -> immediate OfflineSafetyTimeout!
    let ev_clamshell = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin_display(1, false), external_display(2, false)],
            monitors: offline_peer_confirmed,
        },
        &mut clam_state,
        t_d + 21_001,
    );
    assert_eq!(
        ev_clamshell.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }]
    );
    assert!(!clam_state.is_auto_disconnected("mon-a"));
}

// ---------------------------------------------------------------------------
// 7. M3/M4 Audit Regressions: Shared Monitor Dedup & Online Lid-Close Recovery
// ---------------------------------------------------------------------------

#[test]
fn sim_07_m3_shared_monitor_canvas_deduplication_no_phantom_seam() {
    let ha = host_a();
    let hb = host_b();
    let hc = host_c();

    // Same physical Dell monitor wired to A, B, and C with HPD still active on inactive ports.
    let shared_a = make_display(
        ha.clone(),
        "A-SHARED-DP",
        *b"DEL",
        0xCAFE_BABE,
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
        Some(0x0F),
    );
    let shared_b = make_display(
        hb.clone(),
        "B-SHARED-HDMI1",
        *b"DEL",
        0xCAFE_BABE,
        // Placed flush against A-SHARED-DP so un-deduplicated solving would emit a phantom seam.
        597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
        None,
    );
    let shared_c = make_display(
        hc.clone(),
        "C-SHARED-HDMI2",
        *b"del",
        0xCAFE_BABE,
        -597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
        None,
    );
    let sidecar_a = make_display(
        ha.clone(),
        "A-SIDECAR",
        *b"APP",
        0x0001_0002,
        597.0,
        0.0,
        302.0,
        196.0,
        RectF64::new(2560.0, 0.0, 1512.0, 982.0),
        (3024, 1964),
        0,
        None,
    );

    let smart_bindings = vec![
        SmartMonitorPortBinding {
            smart_monitor_id: "DEL-MAIN".into(),
            host_id: ha.clone(),
            display_key: "A-SHARED-DP".into(),
            port: 29,
        },
        SmartMonitorPortBinding {
            smart_monitor_id: "DEL-MAIN".into(),
            host_id: hb.clone(),
            display_key: "B-SHARED-HDMI1".into(),
            port: 23,
        },
        SmartMonitorPortBinding {
            smart_monitor_id: "DEL-MAIN".into(),
            host_id: hc.clone(),
            display_key: "C-SHARED-HDMI2".into(),
            port: 24,
        },
    ];

    let dedup = deduplicate_shared_monitors_for_seams(
        &[shared_a.clone(), shared_b.clone(), shared_c.clone()],
        &smart_bindings,
        &BTreeMap::new(),
    );
    assert_eq!(dedup.len(), 1);
    assert_eq!(dedup[0].display_key, "A-SHARED-DP");
    assert!(resolve_workspace_seams(&dedup).is_empty());

    let mut coord = DisplaySyncCoordinator::new(ha.clone());
    coord.set_smart_monitor_bindings(smart_bindings);
    coord.set_layout(UnifiedWorkspaceLayout {
        layout_revision: 1,
        origin_host_id: ha.clone(),
        updated_at_ms: 100,
        nodes: vec![shared_a.clone(), shared_b, shared_c, sidecar_a],
    });
    assert_eq!(
        coord.seams().len(),
        1,
        "only single seam A-SHARED-DP <-> A-SIDECAR must exist"
    );
    assert_eq!(coord.seams()[0].kind, SeamKind::IntraHost);
    assert_eq!(coord.seams()[0].anchor_display_key, "A-SHARED-DP");
    assert_eq!(coord.seams()[0].target_display_key, "A-SIDECAR");

    // Switching explicit owner to host C removes host A's duplicate and eliminates phantom seam to sidecar.
    let mut owners = BTreeMap::new();
    owners.insert("DEL-MAIN".to_owned(), hc);
    coord.set_active_shared_monitor_owners(owners);
    assert!(coord.seams().is_empty());
    assert!(coord.local_warp().displays().iter().all(|d| d.display_key != "A-SHARED-DP"));
}

#[test]
fn sim_07_m4_online_clamshell_lid_close_anti_headless_recovery_and_feedback() {
    let mut coord = DisplaySyncCoordinator::new(host_a());
    let lid_open = vec![
        builtin_display(1, true),
        external_display(2, true),
        external_display(3, true),
        virtual_display(99, true),
    ];
    let monitors = vec![
        make_off_host_monitor("mon-ext-1", Some(2), true, Some(23), None, Some(29), false),
        make_off_host_monitor("mon-ext-2", Some(3), true, Some(24), None, Some(29), false),
    ];
    let open_input = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: lid_open.clone(),
        monitors: monitors.clone(),
    };
    let _ = coord.evaluate_off_host(&open_input, 0);
    let ev_disc = coord.evaluate_off_host(&open_input, DISCONNECT_DEBOUNCE_MS);
    assert_eq!(ev_disc.actions.len(), 2);
    let saved_rec_1 = coord
        .off_host_state()
        .auto_disconnected_record("mon-ext-1")
        .expect("saved auto-disconnect record 1");
    let saved_rec_2 = coord
        .off_host_state()
        .auto_disconnected_record("mon-ext-2")
        .expect("saved auto-disconnect record 2");

    // Online Clamshell lid close: both externals are STILL online on Windows HDMI 1/2,
    // and only a virtual dummy remains active -> immediate AntiHeadlessRecovery on display 2.
    let lid_closed_input = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![
            builtin_display(1, false),
            external_display(2, false),
            external_display(3, false),
            virtual_display(99, true),
        ],
        monitors: monitors.clone(),
    };
    let ev_rec = coord.evaluate_off_host(&lid_closed_input, DISCONNECT_DEBOUNCE_MS + 50);
    assert_eq!(
        ev_rec.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-ext-1".into(),
            display_id: 2,
            reason: OffHostReconnectReason::AntiHeadlessRecovery,
        }]
    );
    assert!(!coord.off_host_state().is_auto_disconnected("mon-ext-1"));
    assert!(coord.off_host_state().is_auto_disconnected("mon-ext-2"));

    // Shell failure on display 2 restores record & backs it off for 250 ms, while immediately
    // failing over to display 3 so the host never stays headless during display 2's backoff.
    let t_fail = DISCONNECT_DEBOUNCE_MS + 50;
    coord.note_action_failed("mon-ext-1", true, Some(saved_rec_1), t_fail);
    assert!(coord.off_host_state().is_auto_disconnected("mon-ext-1"));
    let ev_failover = coord.evaluate_off_host(&lid_closed_input, t_fail + 100);
    assert_eq!(
        ev_failover.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-ext-2".into(),
            display_id: 3,
            reason: OffHostReconnectReason::AntiHeadlessRecovery,
        }]
    );
    assert_eq!(ev_failover.next_wakeup_delay_ms, Some(150));

    // If display 3 also fails at t_fail + 100, both respect their 250 ms retry schedules.
    coord.note_action_failed("mon-ext-2", true, Some(saved_rec_2), t_fail + 100);
    let ev_backoff = coord.evaluate_off_host(&lid_closed_input, t_fail + 150);
    assert!(ev_backoff.actions.is_empty());
    assert_eq!(ev_backoff.next_wakeup_delay_ms, Some(100));
    let ev_retry = coord.evaluate_off_host(&lid_closed_input, t_fail + 250);
    assert_eq!(
        ev_retry.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-ext-1".into(),
            display_id: 2,
            reason: OffHostReconnectReason::AntiHeadlessRecovery,
        }]
    );

    // Manual override via coordinator prevents re-disconnect after 900 ms on remote source 23.
    coord.note_user_manual_enable("mon-ext-1", Some(23));
    coord.note_user_manual_disable("mon-ext-2");
    assert!(!coord.off_host_state().is_auto_disconnected("mon-ext-2"));
    let _ = coord.evaluate_off_host(&open_input, 5_000);
    let ev_no_redisc = coord.evaluate_off_host(&open_input, 7_000);
    assert!(
        !ev_no_redisc.actions.iter().any(
            |a| matches!(a, OffHostDisconnectAction::Disconnect { monitor_id, .. } if monitor_id == "mon-ext-1")
        ),
        "manual enable override must prevent re-disconnect while on remote source 23"
    );
}
