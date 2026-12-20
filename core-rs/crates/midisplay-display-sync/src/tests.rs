use super::*;
use midisplay_clock::ClockSnapshot;
use midisplay_proto::HostId;
use std::collections::{BTreeMap, BTreeSet};

fn host_a() -> HostId {
    HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap()
}

fn host_b() -> HostId {
    HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap()
}

fn host_c() -> HostId {
    HostId::parse("f1029384-11aa-4b2c-9d3e-1234567890ab").unwrap()
}

#[allow(clippy::too_many_arguments)]
fn make_node(
    host_id: HostId,
    display_key: &str,
    x_mm: f64,
    y_mm: f64,
    width_mm: f64,
    height_mm: f64,
    bounds_os: RectF64,
    pixel_size: (u32, u32),
    rotation_deg: u16,
) -> UnifiedDisplayNode {
    UnifiedDisplayNode {
        host_id,
        display_key: display_key.to_owned(),
        edid_pnp_id: *b"XMI",
        edid_serial: 0,
        width_mm,
        height_mm,
        x_mm,
        y_mm,
        bounds_os,
        pixel_size,
        rotation_deg,
        anchored_vcp60: None,
        is_active: true,
    }
}

// ---------------------------------------------------------------------------
// 1. Topology Tests (M3)
// ---------------------------------------------------------------------------

#[test]
fn shared_physical_monitor_matching_requires_nonzero_serial() {
    let mut node_a = UnifiedDisplayNode {
        host_id: host_a(),
        display_key: "XMI-1".into(),
        edid_pnp_id: *b"XMI",
        edid_serial: 12345,
        width_mm: 597.0,
        height_mm: 336.0,
        x_mm: 0.0,
        y_mm: 0.0,
        bounds_os: RectF64::default(),
        pixel_size: (3840, 2160),
        rotation_deg: 0,
        anchored_vcp60: Some(0x1B),
        is_active: true,
    };
    let mut node_b = node_a.clone();
    node_b.host_id = host_b();
    assert!(is_shared_physical_monitor(&node_a, &node_b));

    // Case-insensitive PNP matching
    node_b.edid_pnp_id = *b"xmi";
    assert!(is_shared_physical_monitor(&node_a, &node_b));

    node_a.edid_serial = 0;
    node_b.edid_serial = 0;
    assert!(!is_shared_physical_monitor(&node_a, &node_b));
}

#[test]
fn lww_layout_merge_is_deterministic_and_commutative() {
    let base = UnifiedWorkspaceLayout {
        layout_revision: 5,
        origin_host_id: host_a(),
        updated_at_ms: 1000,
        nodes: vec![make_node(
            host_a(),
            "D1",
            0.0,
            0.0,
            597.0,
            336.0,
            RectF64::new(0.0, 0.0, 2560.0, 1440.0),
            (3840, 2160),
            0,
        )],
    };
    // Higher revision wins
    let higher_rev = UnifiedWorkspaceLayout {
        layout_revision: 6,
        origin_host_id: host_a(),
        updated_at_ms: 900,
        nodes: vec![],
    };
    assert_eq!(merge_layout_lww(&base, &higher_rev).layout_revision, 6);
    assert_eq!(merge_layout_lww(&higher_rev, &base).layout_revision, 6);

    // Same revision: lexicographically greater origin_host_id wins (host_b > host_a)
    let same_rev_host_b = UnifiedWorkspaceLayout {
        layout_revision: 5,
        origin_host_id: host_b(),
        updated_at_ms: 500,
        nodes: vec![],
    };
    assert_eq!(
        merge_layout_lww(&base, &same_rev_host_b).origin_host_id,
        host_b()
    );
    assert_eq!(
        merge_layout_lww(&same_rev_host_b, &base).origin_host_id,
        host_b()
    );

    // Same revision & same origin: higher updated_at_ms wins
    let newer_ts = UnifiedWorkspaceLayout {
        layout_revision: 5,
        origin_host_id: host_a(),
        updated_at_ms: 2000,
        nodes: vec![],
    };
    assert_eq!(merge_layout_lww(&base, &newer_ts).updated_at_ms, 2000);
    assert_eq!(merge_layout_lww(&newer_ts, &base).updated_at_ms, 2000);
}

#[test]
fn project_v2_two_node_filters_third_host() {
    let layout = UnifiedWorkspaceLayout {
        layout_revision: 3,
        origin_host_id: host_a(),
        updated_at_ms: 1234,
        nodes: vec![
            make_node(
                host_a(),
                "A1",
                0.0,
                0.0,
                300.0,
                200.0,
                RectF64::new(0.0, 0.0, 1512.0, 982.0),
                (3024, 1964),
                0,
            ),
            make_node(
                host_b(),
                "B1",
                300.0,
                0.0,
                600.0,
                340.0,
                RectF64::new(0.0, 0.0, 2560.0, 1440.0),
                (3840, 2160),
                0,
            ),
            make_node(
                host_c(),
                "C1",
                900.0,
                0.0,
                500.0,
                300.0,
                RectF64::new(0.0, 0.0, 1920.0, 1080.0),
                (1920, 1080),
                0,
            ),
        ],
    };
    let v2 = layout.project_v2_two_node(&host_a(), &host_b());
    assert_eq!(v2.nodes.len(), 2);
    assert!(v2.nodes.iter().all(|n| n.host_id != host_c()));
}

#[test]
fn shared_monitor_groups_match_edid_and_smart_port_leases_and_recompute_seams_on_inactive() {
    let mut n_a_shared = make_node(
        host_a(),
        "REDMI-MAC",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    n_a_shared.edid_serial = 0; // relies on PortHostSync lease binding
    let mut n_b_shared = make_node(
        host_b(),
        "REDMI-WIN",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 3840.0, 2160.0),
        (3840, 2160),
        0,
    );
    n_b_shared.edid_serial = 0;

    let mut n_a_edid = make_node(
        host_a(),
        "DELL-MAC",
        597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(2560.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    n_a_edid.edid_pnp_id = *b"DEL";
    n_a_edid.edid_serial = 0x1122_3344;
    let mut n_b_edid = n_a_edid.clone();
    n_b_edid.host_id = host_b();
    n_b_edid.display_key = "DELL-WIN".into();
    n_b_edid.is_active = false;

    let bindings = vec![
        SmartMonitorPortBinding {
            smart_monitor_id: "GPRO27U-1".into(),
            host_id: host_a(),
            display_key: "REDMI-MAC".into(),
            port: 29,
        },
        SmartMonitorPortBinding {
            smart_monitor_id: "GPRO27U-1".into(),
            host_id: host_b(),
            display_key: "REDMI-WIN".into(),
            port: 23,
        },
        SmartMonitorPortBinding {
            smart_monitor_id: "INVALID-PORT".into(),
            host_id: host_c(),
            display_key: "NONE".into(),
            port: 99,
        },
    ];

    let mut layout = UnifiedWorkspaceLayout {
        layout_revision: 1,
        origin_host_id: host_a(),
        updated_at_ms: 100,
        nodes: vec![n_a_shared, n_b_shared, n_a_edid, n_b_edid],
    };

    let groups = layout.shared_monitor_groups(&bindings);
    assert_eq!(groups.len(), 2);
    assert!(groups.iter().any(|g| g.edid_serial == Some(0x1122_3344)));
    assert!(groups
        .iter()
        .any(|g| g.smart_monitor_id.as_deref() == Some("GPRO27U-1")));

    // Deactivating REDMI-MAC removes its seams immediately
    let seams_before = resolve_workspace_seams(&layout.nodes);
    assert!(seams_before
        .iter()
        .any(|s| s.anchor_display_key == "REDMI-MAC" || s.target_display_key == "REDMI-MAC"));
    assert!(layout.set_node_active(&host_a(), "REDMI-MAC", false));
    let seams_after = resolve_workspace_seams(&layout.nodes);
    assert!(!seams_after
        .iter()
        .any(|s| s.anchor_display_key == "REDMI-MAC" || s.target_display_key == "REDMI-MAC"));
}

#[test]
fn ppi_math_guards_against_nan_inf_and_non_positive_inputs() {
    assert!((effective_ppi(2540.0, 254.0) - 254.0).abs() < 1e-9);
    assert_eq!(effective_ppi(0.0, 254.0), 0.0);
    assert_eq!(effective_ppi(-100.0, 254.0), 0.0);
    assert_eq!(effective_ppi(1920.0, 0.0), 0.0);
    assert_eq!(effective_ppi(f64::NAN, 254.0), 0.0);
    assert_eq!(effective_ppi(f64::INFINITY, 254.0), 0.0);
    assert_eq!(effective_ppi(1920.0, f64::NAN), 0.0);

    assert!((relative_ppi_diff(100.0, 125.0) - 0.2).abs() < 1e-9);
    assert_eq!(relative_ppi_diff(0.0, 100.0), 0.0);
    assert_eq!(relative_ppi_diff(f64::NAN, 100.0), 0.0);
    assert_eq!(relative_ppi_diff(f64::INFINITY, 100.0), 0.0);
}

#[test]
fn layout_event_unified_us_uses_clock_snapshot() {
    let snap = ClockSnapshot {
        epoch_id: 1,
        leader_short_id: 1,
        flags: 1,
        uncertainty_us: 250,
        local_ref_us: 1_000_000,
        unified_ref_us: 4_000_000,
        skew_ppb: 37_500,
        generation: 1,
    };
    assert_eq!(layout_event_unified_us(&snap, 11_000_000), 14_000_375);
}

// ---------------------------------------------------------------------------
// 2. Seam Solver, LocalSeamWarpEngine, Edge Glow & Calibration Tests (M3)
// ---------------------------------------------------------------------------

#[test]
fn local_seam_warp_mixed_dpi_and_portrait_linear_mapping() {
    // Left display: 27" 4K landscape (597mm x 336mm), OS bounds (0, 0, 2560, 1440) -> ~109 PPI logical
    let d_4k = make_node(
        host_a(),
        "4K-27",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    // Right display: 24" portrait (rotation 90 deg, 298mm wide x 530mm tall), placed vertically shifted -100mm
    // OS bounds (2560, -200, 1080, 1920) -> ~92 PPI logical (> 15% PPI diff)
    let d_portrait = make_node(
        host_a(),
        "PORTRAIT-24",
        597.0,
        -100.0,
        298.0,
        530.0,
        RectF64::new(2560.0, -200.0, 1080.0, 1920.0),
        (1080, 1920),
        90,
    );

    assert!(LocalSeamWarpEngine::should_recommend_local_warp(
        &[d_4k.clone(), d_portrait.clone()],
        Some(&host_a()),
        PPI_RECOMMENDATION_THRESHOLD
    ));

    let mut engine = LocalSeamWarpEngine::new(
        Some(host_a()),
        vec![d_4k, d_portrait],
        LocalSeamWarpConfig::default(),
        true,
    );

    let gate = SoftKvmSuppressionGate::default();
    // Start at vertical midpoint of 4K display (y = 720 -> physical 168.0 mm)
    assert!(engine
        .process_cursor_move(ScreenPoint::new(2550.0, 720.0), 1000, gate)
        .is_none());

    // Cross into portrait display at raw OS y = 720 (unwarped OS coordinate)
    let warped = engine
        .process_cursor_move(ScreenPoint::new(2565.0, 720.0), 1010, gate)
        .expect("must warp on mixed-DPI portrait seam crossing");

    // Expected physical Y at crossing: 168.0 mm
    // Portrait display covers [-100, 430] mm -> ratio = (168 - (-100)) / 530 = 268 / 530
    // Expected OS Y = -200 + (268 / 530) * 1920 = 770.8679...
    let expected_y = -200.0 + (268.0 / 530.0) * 1920.0;
    assert!((warped.mapped_physical_mm - 168.0).abs() < 1e-3);
    assert!((warped.warped_point.y - expected_y).abs() < 1e-3);
    assert!(warped.warped_point.x >= 2561.0); // respects 1.0px entry inset
}

#[test]
fn local_seam_warp_antibounce_cooldown_hysteresis_third_display_and_softkvm_gate() {
    let d1 = make_node(
        host_a(),
        "D1",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (3000, 2000),
        0,
    );
    let d2 = make_node(
        host_a(),
        "D2",
        300.0,
        0.0,
        600.0,
        340.0,
        RectF64::new(1500.0, 0.0, 2000.0, 1200.0),
        (3840, 2160),
        0,
    );
    let d3 = make_node(
        host_a(),
        "D3",
        900.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(3500.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );

    let mut engine = LocalSeamWarpEngine::new(
        Some(host_a()),
        vec![d1, d2, d3],
        LocalSeamWarpConfig::default(),
        true,
    );
    let gate = SoftKvmSuppressionGate::default();

    // Cross D1 -> D2 at t=1000
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1495.0, 500.0), 1000, gate)
        .is_none());
    let first = engine
        .process_cursor_move(ScreenPoint::new(1502.0, 500.0), 1005, gate)
        .expect("initial crossing warps");
    assert_eq!(first.target_display_key, "D2");
    assert!(!engine.active_latch().unwrap().has_cleared_hysteresis);

    // Immediate bounce back D2 -> D1 inside 100ms cooldown -> suppressed
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1498.0, 500.0), 1050, gate)
        .is_none());

    // Even after 100ms cooldown (t=1200), still within 12px hysteresis on D1 -> suppressed
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1502.0, 500.0), 1200, gate)
        .is_none());

    // Move >= 12px deep into D2 -> clears hysteresis
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1520.0, 500.0), 1250, gate)
        .is_none());
    assert!(engine.active_latch().unwrap().has_cleared_hysteresis);

    // Cross back D2 -> D1 after cooldown & hysteresis cleared -> warps!
    let back = engine
        .process_cursor_move(ScreenPoint::new(1495.0, 500.0), 1300, gate)
        .expect("crossing back after hysteresis clearance warps");
    assert_eq!(back.target_display_key, "D1");

    // Entering a 3rd display clears the previous seam latch immediately
    assert!(engine
        .process_cursor_move(ScreenPoint::new(3600.0, 500.0), 1310, gate)
        .is_none());
    assert!(engine.active_latch().is_none());

    // SoftKVM suppression gate returns None and resets tracking
    let suppressed_gate = SoftKvmSuppressionGate {
        crossed_to_peer: true,
        controlled_by_peer: false,
        hitting_cross_device_seam: false,
    };
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1495.0, 500.0), 1400, suppressed_gate)
        .is_none());
    assert!(engine.last_point().is_none());
    assert!(engine.last_display_key().is_none());
}

#[test]
fn local_warp_recommendation_threshold_boundary() {
    // Same PPI -> not recommended
    let a = make_node(
        host_a(),
        "A",
        0.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(0.0, 0.0, 1000.0, 1000.0),
        (1000, 1000),
        0,
    );
    // Exactly 5.0% difference: 950 vs 1000 -> relative diff = 0.05 (NOT strictly > 0.05)
    let b_exact = make_node(
        host_a(),
        "B",
        254.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(1000.0, 0.0, 950.0, 950.0),
        (950, 950),
        0,
    );
    assert!(!LocalSeamWarpEngine::should_recommend_local_warp(
        &[a.clone(), b_exact],
        Some(&host_a()),
        PPI_RECOMMENDATION_THRESHOLD
    ));

    // 6% difference -> recommended
    let b_diff = make_node(
        host_a(),
        "B",
        254.0,
        0.0,
        254.0,
        254.0,
        RectF64::new(1000.0, 0.0, 940.0, 940.0),
        (940, 940),
        0,
    );
    assert!(LocalSeamWarpEngine::should_recommend_local_warp(
        &[a, b_diff],
        Some(&host_a()),
        PPI_RECOMMENDATION_THRESHOLD
    ));
}

#[test]
fn cross_host_seam_mapping_corner_deadzone_dwell_and_drag_hysteresis() {
    let mac = make_node(
        host_a(),
        "MAC-MAIN",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (3000, 2000),
        0,
    );
    let win = make_node(
        host_b(),
        "WIN-4K",
        300.0,
        -50.0,
        600.0,
        340.0,
        RectF64::new(0.0, 0.0, 3840.0, 2160.0),
        (3840, 2160),
        0,
    );
    let seams = resolve_cross_host_seams(&[mac.clone(), win.clone()]);
    assert_eq!(seams.len(), 1);
    let seam = &seams[0];
    assert_eq!(seam.overlap_start_mm, 0.0);
    assert_eq!(seam.overlap_end_mm, 200.0);

    // Corner deadzone blocks top 12pt (y=5pt) on 1000pt seam (>= 60pt)
    assert!(cross_host_hit_point(
        &mac,
        DisplayEdge::Right,
        seam.anchor_start_pt,
        seam.anchor_end_pt,
        Some(ScreenPoint::new(1498.0, 5.0)),
        ScreenPoint::new(1500.0, 5.0),
        ScreenVector::new(2.0, 0.0),
        true
    )
    .is_none());

    // Middle of seam hits and maps with 6.0 pt entry inset
    let hit = cross_host_hit_point(
        &mac,
        DisplayEdge::Right,
        seam.anchor_start_pt,
        seam.anchor_end_pt,
        Some(ScreenPoint::new(1498.0, 500.0)),
        ScreenPoint::new(1500.0, 500.0),
        ScreenVector::new(2.0, 0.0),
        true,
    )
    .expect("midpoint hits seam");
    let entry = map_cross_host_seam_entry(
        seam,
        &mac,
        &win,
        DisplayEdge::Right,
        DisplayEdge::Left,
        hit,
    )
    .expect("valid mapping");
    assert!((entry.x - EDGE_ENTRY_INSET_PT).abs() < 1e-6);
    // Physical Y = 100mm -> win covers [-50, 290]mm -> ratio = 150 / 340
    let expected_win_y = (150.0 / 340.0) * 2160.0;
    assert!((entry.y - expected_win_y).abs() < 1e-3);

    // 28ms re-cross dwell guard blocks immediate pullback
    let mut bounce = CrossHostBounceGuard::new("WIN-4K", DisplayEdge::Left, 1000);
    assert!(bounce.update_and_should_block(
        &win,
        DisplayEdge::Left,
        ScreenPoint::new(6.0, 500.0),
        ScreenVector::new(-20.0, 0.0),
        1020
    ));
    // After moving >= 14pt inside & >= 28ms dwell, guard allows crossing
    assert!(!bounce.update_and_should_block(
        &win,
        DisplayEdge::Left,
        ScreenPoint::new(20.0, 500.0),
        ScreenVector::new(-1.0, 0.0),
        1035
    ));

    // Drag hysteresis outer edge: requires |d_perp| <= 0.5 and 14.0pt within 150ms
    let mut drag = DragSeamHysteresis::default();
    assert!(drag
        .evaluate(
            &mac,
            &seams,
            Some(ScreenPoint::new(1499.6, 500.0)),
            ScreenPoint::new(1499.8, 500.0),
            ScreenVector::new(8.0, 0.0),
            2000,
            true
        )
        .is_none());
    let triggered = drag
        .evaluate(
            &mac,
            &seams,
            Some(ScreenPoint::new(1499.8, 500.0)),
            ScreenPoint::new(1500.0, 500.0),
            ScreenVector::new(7.0, 0.0),
            2050,
            true
        )
        .expect("15pt push within 150ms triggers outer drag crossing");
    assert_eq!(triggered.0, seam.seam_id);

    // Drag hysteresis inner sandwiched seam: overshoot 4pt blocked, 6pt triggers
    assert!(drag
        .evaluate(
            &mac,
            &seams,
            Some(ScreenPoint::new(1498.0, 500.0)),
            ScreenPoint::new(1504.0, 500.0),
            ScreenVector::new(6.0, 0.0),
            2100,
            true
        )
        .is_none());
    assert!(drag
        .evaluate(
            &mac,
            &seams,
            Some(ScreenPoint::new(1504.0, 500.0)),
            ScreenPoint::new(1506.0, 500.0),
            ScreenVector::new(2.0, 0.0),
            2110,
            true
        )
        .is_some());
}

#[test]
fn edge_portal_glow_hysteresis_smoothstep_and_parallel_padding() {
    let mac = make_node(
        host_a(),
        "MAC",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (3000, 2000),
        0,
    );
    // Win overlaps vertical range [50, 150] mm -> [250, 750] pt on Mac
    let win = make_node(
        host_b(),
        "WIN",
        300.0,
        50.0,
        300.0,
        100.0,
        RectF64::new(0.0, 0.0, 1920.0, 1080.0),
        (1920, 1080),
        0,
    );
    let seams = resolve_workspace_seams(&[mac.clone(), win]);
    let mut glow = EdgePortalGlowEvaluator::new();

    // Outside enter threshold (30pt > 28pt) -> hidden
    let s0 = glow.evaluate(ScreenPoint::new(1470.0, 500.0), &mac, &seams, true);
    assert!(!s0.is_visible);
    assert_eq!(s0.alpha, 0.0);

    // Inside enter threshold (20pt <= 28pt) -> visible with smoothstep alpha in (0, 1)
    let s1 = glow.evaluate(ScreenPoint::new(1480.0, 500.0), &mac, &seams, true);
    assert!(s1.is_visible);
    assert!(s1.alpha > 0.0 && s1.alpha < 1.0);

    // At 30pt (between 28pt and 32pt) -> stays visible due to 4pt hysteresis!
    let s2 = glow.evaluate(ScreenPoint::new(1470.0, 500.0), &mac, &seams, true);
    assert!(s2.is_visible);
    assert!(s2.alpha > 0.0);

    // At 3pt (<= 4pt) -> full intensity 1.0
    let s_full = glow.evaluate(ScreenPoint::new(1497.0, 500.0), &mac, &seams, true);
    assert!(s_full.is_visible);
    assert!((s_full.alpha - 1.0).abs() < 1e-9);

    // Parallel padding ±8pt: seam is [250, 750], so y=243 (7pt outside) still glows, y=241 does not
    let s_pad_in = glow.evaluate(ScreenPoint::new(1496.0, 243.0), &mac, &seams, true);
    assert!(s_pad_in.is_visible);
    let s_pad_out = glow.evaluate(ScreenPoint::new(1496.0, 241.0), &mac, &seams, true);
    assert!(!s_pad_out.is_visible);

    // Re-activate then extinguish beyond 32pt
    let _ = glow.evaluate(ScreenPoint::new(1496.0, 500.0), &mac, &seams, true);
    let s_exit = glow.evaluate(ScreenPoint::new(1467.0, 500.0), &mac, &seams, true);
    assert!(!s_exit.is_visible);
    assert_eq!(s_exit.alpha, 0.0);
}

#[test]
fn calibration_0x15_codec_and_fsm_lifecycle() {
    let frame = CalibrationCursorFrame {
        calibration_id: 0x0102_0304,
        visible: true,
        dragging: true,
        cursor_x_mm: 123.5,
        cursor_y_mm: -45.25,
    };
    let encoded = frame.encode().expect("valid frame");
    assert_eq!(encoded.len(), 16);
    assert_eq!(&encoded[0..4], &[0x01, 0x02, 0x03, 0x04]);
    assert_eq!(encoded[4], 0x03);
    assert_eq!(&encoded[5..8], &[0, 0, 0]);
    let decoded = CalibrationCursorFrame::decode(&encoded).expect("decode ok");
    assert_eq!(decoded, frame);

    // Reject wrong length & non-finite floats
    assert!(CalibrationCursorFrame::decode(&encoded[..15]).is_err());
    let bad = CalibrationCursorFrame {
        calibration_id: 1,
        visible: true,
        dragging: false,
        cursor_x_mm: f32::NAN,
        cursor_y_mm: 0.0,
    };
    assert_eq!(bad.encode(), Err(CalibrationError::NonFiniteCoordinate));

    // FSM: start -> 0.5mm quantized delta -> confirm bumps layout_revision
    let mac = make_node(
        host_a(),
        "MAC",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (3000, 2000),
        0,
    );
    let win = make_node(
        host_b(),
        "WIN",
        300.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let layout = UnifiedWorkspaceLayout {
        layout_revision: 10,
        origin_host_id: host_a(),
        updated_at_ms: 1000,
        nodes: vec![mac, win],
    };
    let seam_id = resolve_workspace_seams(&layout.nodes)[0].seam_id.clone();

    let mut fsm = CalibrationStateMachine::new();
    let start_sync = fsm
        .start(42, host_a(), host_a(), &seam_id, &layout, 2000)
        .expect("start calibration");
    assert!(start_sync.active);
    assert!(fsm.is_active());

    fsm.update_cursor(CalibrationCursorFrame {
        calibration_id: 42,
        visible: true,
        dragging: true,
        cursor_x_mm: 300.0,
        cursor_y_mm: 100.0,
    })
    .expect("cursor update");

    // 12.3 mm snaps to 12.5 mm precision
    let applied = fsm.apply_offset_delta_mm(12.3).expect("apply offset");
    assert!((applied - 12.5).abs() < 1e-9);

    let (committed, commit_sync) = fsm.confirm(2500).expect("confirm");
    assert!(!fsm.is_active());
    assert!(!commit_sync.active);
    assert_eq!(commit_sync.reason, CalibrationReason::UserCommit);
    assert_eq!(committed.layout_revision, 11);
    let win_node = committed
        .nodes
        .iter()
        .find(|n| n.display_key == "WIN")
        .unwrap();
    assert!((win_node.y_mm - 12.5).abs() < 1e-9);
}

// ---------------------------------------------------------------------------
// 3. DDC Relay Tests (M4)
// ---------------------------------------------------------------------------

struct MockDdcExecutor {
    calls: Vec<(String, u8, u16)>,
    fail_with: Option<String>,
}

impl DdcExecutor for MockDdcExecutor {
    fn set_vcp(&mut self, display_key: &str, vcp_code: u8, value: u16) -> Result<(), String> {
        self.calls.push((display_key.to_owned(), vcp_code, value));
        if let Some(ref err) = self.fail_with {
            Err(err.clone())
        } else {
            Ok(())
        }
    }
}

#[test]
fn ddc_two_stage_matching_excludes_smart_and_handles_timeout() {
    let local = vec![
        DdcMonitorDescriptor {
            host_id: host_a(),
            display_key: "L-EXACT".into(),
            display_name: "Dell U2723QE".into(),
            pnp_id: "dela0f1".into(),
            serial_number: 9999,
            is_active: false,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x0F),
        },
        DdcMonitorDescriptor {
            host_id: host_a(),
            display_key: "L-FALLBACK".into(),
            display_name: "LG UltraFine".into(),
            pnp_id: "GSM5B7F".into(),
            serial_number: 0,
            is_active: false,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x11),
        },
        DdcMonitorDescriptor {
            host_id: host_a(),
            display_key: "L-CONFLICT".into(),
            display_name: "Acer".into(),
            pnp_id: "ACR1234".into(),
            serial_number: 111,
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x0F),
        },
        DdcMonitorDescriptor {
            host_id: host_a(),
            display_key: "L-SMART".into(),
            display_name: "Redmi G Pro 27U".into(),
            pnp_id: "XMI2700".into(),
            serial_number: 7777,
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: true,
            anchored_vcp60: Some(29),
        },
    ];

    let peer = vec![
        DdcMonitorDescriptor {
            host_id: host_b(),
            display_key: "P-EXACT".into(),
            display_name: "Dell U2723QE".into(),
            pnp_id: "DELA0F1".into(),
            serial_number: 9999,
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x11),
        },
        DdcMonitorDescriptor {
            host_id: host_b(),
            display_key: "P-FALLBACK".into(),
            display_name: "LG UltraFine".into(),
            pnp_id: "gsm5b7f".into(),
            serial_number: 54321,
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x0F),
        },
        DdcMonitorDescriptor {
            host_id: host_b(),
            display_key: "P-CONFLICT".into(),
            display_name: "Acer".into(),
            pnp_id: "ACR1234".into(),
            serial_number: 222, // conflicts with local 111!
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: false,
            anchored_vcp60: Some(0x11),
        },
        DdcMonitorDescriptor {
            host_id: host_b(),
            display_key: "P-SMART".into(),
            display_name: "Redmi G Pro 27U".into(),
            pnp_id: "XMI2700".into(),
            serial_number: 7777,
            is_active: true,
            supports_ddc_input: true,
            is_smart_monitor: true,
            anchored_vcp60: Some(23),
        },
    ];

    let matched = SharedMonitorMatcher::match_monitors(&local, &peer);
    assert_eq!(matched.len(), 2);
    assert!(matched.iter().any(|m| {
        m.local.display_key == "L-EXACT"
            && m.peer.display_key == "P-EXACT"
            && m.can_pull_back_via_peer_relay()
    }));
    assert!(matched
        .iter()
        .any(|m| m.local.display_key == "L-FALLBACK" && m.peer.display_key == "P-FALLBACK"));

    // Active video-path host priority picks host_b (active) over host_a (inactive)
    let candidates = [local[0].clone(), peer[0].clone()];
    let responder = SharedMonitorMatcher::select_active_video_path_responder(&candidates)
        .expect("active responder");
    assert_eq!(responder.host_id, host_b());

    // Execute incoming relay on peer
    let req = DdcRelayRequest::input_switch(7, "DELA0F1", 9999, "", 0x0F);
    assert_eq!(req.timeout_ms, DDC_RELAY_DEFAULT_TIMEOUT_MS);
    let mut exec = MockDdcExecutor {
        calls: vec![],
        fail_with: None,
    };
    let ack = SharedMonitorMatcher::execute_incoming_relay(&req, &peer, &mut exec, 18);
    assert!(ack.ok);
    assert_eq!(ack.matched_display_key.as_deref(), Some("P-EXACT"));
    assert_eq!(ack.applied_value, Some(0x0F));
    assert_eq!(exec.calls, vec![("P-EXACT".into(), VCP_INPUT_SOURCE, 0x0F)]);

    // Timeout tracker
    let mut tracker = DdcRelayTracker::new();
    let pending = tracker.register_outgoing(host_b(), req, 10_000);
    assert_eq!(pending.deadline_ms, 12_500);
    assert_eq!(tracker.pending_count(), 1);
    assert!(tracker.poll_timeouts(12_499).is_empty());
    let timed_out = tracker.poll_timeouts(12_500);
    assert_eq!(timed_out.len(), 1);
    assert!(!timed_out[0].ok);
    assert_eq!(timed_out[0].error_code, Some(DdcRelayErrorCode::Timeout));
    assert_eq!(tracker.pending_count(), 0);
}

// ---------------------------------------------------------------------------
// 4. PortHostSync & Choice-B Attribution Tests (M4)
// ---------------------------------------------------------------------------

#[test]
fn port_host_ble_adb_codecs_and_45s_ttl_filter() {
    let claim = BlePortHostCommand::Claim {
        source: 29,
        os: ConnectedHostOs::Mac,
        host_id: "MAC_01AB".into(),
    };
    let wire = claim.format().expect("valid BLE claim");
    assert_eq!(wire, "PORT_HOST 29 mac MAC_01AB");
    assert_eq!(BlePortHostCommand::parse(&wire), Ok(claim));

    let clear = BlePortHostCommand::Clear {
        source: 0,
        host_id: "MAC_01AB".into(),
    };
    let clear_wire = clear.format().expect("valid BLE clear");
    assert_eq!(clear_wire, "PORT_HOST 0 clear MAC_01AB");
    assert_eq!(BlePortHostCommand::parse(&clear_wire), Ok(clear));

    // Invalid port rejected
    assert!(BlePortHostCommand::parse("PORT_HOST 99 mac MAC_01AB").is_err());

    // ADB Settings.Global codec + 45s TTL + future-skew rejection
    let raw = "29:mac:MAC_01AB:1000,23:win:WIN_99CD:950,24:win:FUTURE01:1050";
    let parsed = PortHostSync::parse_adb_leases(raw);
    assert_eq!(parsed.len(), 3);

    // At now=1045: port 29 (age 45) valid; port 23 (age 95) expired; port 24 (ts > now) future-skewed
    let active = PortHostSync::active_leases(&parsed, Some(1045), None);
    assert_eq!(active.len(), 1);
    assert_eq!(active[0].port, 29);

    let encoded = PortHostSync::encode_adb_leases(&active);
    assert_eq!(encoded, "29:mac:MAC_01AB:1000");
    assert_eq!(PortHostSync::encode_adb_leases(&[]), "none");

    // Probe output parsing with dumpsys tv_input unplug detection
    let probe = "\
1040.55 3000.12
29:mac:MAC_01AB:1035,23:win:WIN_99CD:1035
HDMIInputService/HW5 state: 2
HDMIInputService/HW6 state: 0
DpInputService/HW9 state: 0
";
    let snap = PortHostSync::parse_adb_probe_output(probe);
    assert_eq!(snap.uptime_sec, Some(1040));
    let active_snap = snap.active_leases();
    // Port 23 is unplugged (state: 2), only port 29 survives
    assert_eq!(active_snap.len(), 1);
    assert_eq!(active_snap[0].port, 29);

    // 9s renewal cadence
    assert!(PortHostSync::should_renew(None, 100));
    assert!(!PortHostSync::should_renew(Some(100), 108));
    assert!(PortHostSync::should_renew(Some(100), 109));
}

#[test]
fn port_host_choice_b_sticky_and_dp_to_hdmi_adapter_fallback() {
    let supported: BTreeSet<u16> = DEFAULT_SUPPORTED_PORTS.into_iter().collect();
    let plugged: BTreeSet<u16> = [23, 24, 29].into_iter().collect();

    // Rule 3: Unlocked DP host locks port 29 (single remaining DP candidate in {23, 24, 29})
    let out1 = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: "MAC_0001".into(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(23), // currently showing Windows on HDMI1
        locked_local_port: None,
        raw_leases: vec![],
        plugged_ports: Some(plugged.clone()),
        supported_ports: Some(supported.clone()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(out1.locked_local_port, Some(29));
    assert_eq!(out1.action, PortHostAttributionAction::Claim { source: 29 });
    assert!(out1.lock_changed);

    // Rule 2: Stays sticky on 29 while plugged even if source changes to 24
    let out2 = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: "MAC_0001".into(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(24),
        locked_local_port: Some(29),
        raw_leases: vec![],
        plugged_ports: Some(plugged),
        supported_ports: Some(supported.clone()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(out2.locked_local_port, Some(29));
    assert!(!out2.lock_changed);

    // DP-to-HDMI adapter fallback: DP port 29 is unplugged, HDMI1 (23) occupied by Win -> locks HDMI2 (24)
    let plugged_no_dp: BTreeSet<u16> = [23, 24].into_iter().collect();
    let out_adapter = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: "MAC_0001".into(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(23),
        locked_local_port: None,
        raw_leases: vec![PortHostLease {
            port: 23,
            os: ConnectedHostOs::Win,
            host_id: Some("WIN_0002".into()),
            uptime_sec: Some(100),
        }],
        plugged_ports: Some(plugged_no_dp.clone()),
        supported_ports: Some(supported.clone()),
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(out_adapter.locked_local_port, Some(24));
    assert_eq!(
        out_adapter.action,
        PortHostAttributionAction::Claim { source: 24 }
    );

    // Native DP (allow_dp_to_hdmi_fallback = false) must NOT fall back to HDMI
    let out_no_fallback = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: "MAC_0001".into(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Connected(Some(DisplayTransportFamily::Dp)),
        current_source: Some(24),
        locked_local_port: None,
        raw_leases: vec![],
        plugged_ports: Some(plugged_no_dp),
        supported_ports: Some(supported),
        allow_dp_to_hdmi_fallback: false,
    });
    assert_eq!(out_no_fallback.locked_local_port, None);

    // Rule 1: Disconnected clears lock
    let out_disc = PortHostAttributionEngine::evaluate(&PortHostAttributionInput {
        local_host_id: "MAC_0001".into(),
        local_os: ConnectedHostOs::Mac,
        linked_transport: LinkedTransport::Disconnected,
        current_source: Some(23),
        locked_local_port: Some(29),
        raw_leases: vec![],
        plugged_ports: None,
        supported_ports: None,
        allow_dp_to_hdmi_fallback: true,
    });
    assert_eq!(out_disc.locked_local_port, None);
    assert_eq!(out_disc.action, PortHostAttributionAction::Clear);
    assert!(out_disc.lock_changed);
}

// ---------------------------------------------------------------------------
// 5. OffHostDisconnectPolicy Tests (M4)
// ---------------------------------------------------------------------------

#[test]
fn off_host_900ms_debounce_optimistic_0ms_reconnect_and_clamshell_guard() {
    let builtin = SystemDisplayDescriptor {
        display_id: 1,
        is_active: true,
        is_physical: true,
        is_builtin: true,
    };
    let ext = SystemDisplayDescriptor {
        display_id: 2,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let mon_off_host = OffHostMonitorSnapshot {
        monitor_id: "M1".into(),
        linked_display_id: Some(2),
        is_online: true,
        current_source: Some(23),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };

    let mut state = OffHostDisconnectState::new();

    // t=1000: starts 900ms debounce window
    let ev0 = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext.clone()],
            monitors: vec![mon_off_host.clone()],
        },
        &mut state,
        1000,
    );
    assert!(ev0.actions.is_empty());
    assert_eq!(ev0.next_wakeup_delay_ms, Some(900));

    // t=1899: still inside 900ms debounce -> zero disconnect
    let ev1 = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext.clone()],
            monitors: vec![mon_off_host.clone()],
        },
        &mut state,
        1899,
    );
    assert!(ev1.actions.is_empty());

    // t=1900: debounce satisfied -> Disconnect emitted
    let ev2 = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext.clone()],
            monitors: vec![mon_off_host.clone()],
        },
        &mut state,
        1900,
    );
    assert_eq!(
        ev2.actions,
        vec![OffHostDisconnectAction::Disconnect {
            monitor_id: "M1".into(),
            display_id: 2,
            local_port: 29,
            remote_source: 23,
        }]
    );
    assert!(state.is_auto_disconnected("M1"));

    // Optimistic 0ms immediate reconnect when pending_local_switch_target == 29
    let mut mon_switching_back = mon_off_host.clone();
    mon_switching_back.pending_local_switch_target = Some(29);
    let mut ext_inactive = ext.clone();
    ext_inactive.is_active = false;
    let ev3 = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin, ext_inactive],
            monitors: vec![mon_switching_back],
        },
        &mut state,
        2000,
    );
    assert_eq!(
        ev3.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "M1".into(),
            display_id: 2,
            reason: OffHostReconnectReason::ReturnedToLocalHost,
        }]
    );
    assert!(!state.is_auto_disconnected("M1"));

    // Clamshell single-display guard: ONLY ext active (no builtin) -> NEVER disconnect even after 5000ms
    let mut clamshell_state = OffHostDisconnectState::new();
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![ext.clone()],
            monitors: vec![mon_off_host.clone()],
        },
        &mut clamshell_state,
        10_000,
    );
    let ev_clamshell = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![ext],
            monitors: vec![mon_off_host],
        },
        &mut clamshell_state,
        15_000,
    );
    assert!(ev_clamshell.actions.is_empty());
    assert!(!clamshell_state.is_auto_disconnected("M1"));
}

#[test]
fn off_host_15s_offline_escape_and_peer_confirmed_suppression() {
    let builtin = SystemDisplayDescriptor {
        display_id: 1,
        is_active: true,
        is_physical: true,
        is_builtin: true,
    };
    let ext_active = SystemDisplayDescriptor {
        display_id: 2,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let ext_inactive = SystemDisplayDescriptor {
        display_id: 2,
        is_active: false,
        is_physical: true,
        is_builtin: false,
    };
    let mon_online = OffHostMonitorSnapshot {
        monitor_id: "M1".into(),
        linked_display_id: Some(2),
        is_online: true,
        current_source: Some(23),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };

    let mut state = OffHostDisconnectState::new();
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_active.clone()],
            monitors: vec![mon_online.clone()],
        },
        &mut state,
        1000,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_active],
            monitors: vec![mon_online],
        },
        &mut state,
        2000,
    );
    assert!(state.is_auto_disconnected("M1"));

    // Monitor goes offline at t=3000, but PeerLink confirms peer is actively using it AND builtin is active
    let mon_offline_peer_confirmed = OffHostMonitorSnapshot {
        monitor_id: "M1".into(),
        linked_display_id: Some(2),
        is_online: false,
        current_source: None,
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: true,
    };
    let ev_suppressed = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_inactive.clone()],
            monitors: vec![mon_offline_peer_confirmed.clone()],
        },
        &mut state,
        3000,
    );
    assert!(ev_suppressed.actions.is_empty());
    // Even after 20s (t=23000), suppressed because peer_confirmed && builtin visible
    let ev_still_suppressed = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_inactive.clone()],
            monitors: vec![mon_offline_peer_confirmed],
        },
        &mut state,
        23_000,
    );
    assert!(ev_still_suppressed.actions.is_empty());
    assert!(state.is_auto_disconnected("M1"));

    // Once PeerLink confirmation drops (t=23100, offline_since=3000 -> elapsed 20.1s >= 15s), immediate escape!
    let mon_offline_unconfirmed = OffHostMonitorSnapshot {
        monitor_id: "M1".into(),
        linked_display_id: Some(2),
        is_online: false,
        current_source: None,
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let ev_escape = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin, ext_inactive],
            monitors: vec![mon_offline_unconfirmed],
        },
        &mut state,
        23_100,
    );
    assert_eq!(
        ev_escape.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "M1".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }]
    );
    assert!(!state.is_auto_disconnected("M1"));
}

#[test]
fn off_host_phase1_runs_before_phase2_and_topology_rebuild_reconnects_all() {
    let builtin = SystemDisplayDescriptor {
        display_id: 1,
        is_active: true,
        is_physical: true,
        is_builtin: true,
    };
    let ext_a_inactive = SystemDisplayDescriptor {
        display_id: 2,
        is_active: false,
        is_physical: true,
        is_builtin: false,
    };
    let ext_b_active = SystemDisplayDescriptor {
        display_id: 3,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };

    let mut state = OffHostDisconnectState::new();
    // Pre-disconnect M1 and start M2 debounce
    let m1_off = OffHostMonitorSnapshot {
        monitor_id: "M1".into(),
        linked_display_id: Some(2),
        is_online: true,
        current_source: Some(23),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let m2_off = OffHostMonitorSnapshot {
        monitor_id: "M2".into(),
        linked_display_id: Some(3),
        is_online: true,
        current_source: Some(24),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let ext_a_active = SystemDisplayDescriptor {
        display_id: 2,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_a_active.clone(), ext_b_active.clone()],
            monitors: vec![m1_off.clone()],
        },
        &mut state,
        1000,
    );
    let _ = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_a_active, ext_b_active.clone()],
            monitors: vec![m1_off.clone(), m2_off.clone()],
        },
        &mut state,
        2000,
    );
    assert!(state.is_auto_disconnected("M1"));
    assert!(!state.is_auto_disconnected("M2"));

    // At t=3000: M1 returns to local port (29) AND M2 finishes 900ms debounce -> Reconnect MUST come BEFORE Disconnect
    let mut m1_back = m1_off;
    m1_back.current_source = Some(29);
    let ev = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: false,
            current_displays: vec![builtin.clone(), ext_a_inactive, ext_b_active.clone()],
            monitors: vec![m1_back, m2_off.clone()],
        },
        &mut state,
        3000,
    );
    assert_eq!(ev.actions.len(), 2);
    assert!(matches!(
        ev.actions[0],
        OffHostDisconnectAction::Reconnect {
            display_id: 2,
            reason: OffHostReconnectReason::ReturnedToLocalHost,
            ..
        }
    ));
    assert!(matches!(
        ev.actions[1],
        OffHostDisconnectAction::Disconnect { display_id: 3, .. }
    ));

    // Topology rebuild active -> immediately reconnects M2 and freezes new disconnects
    let mut ext_b_inactive = ext_b_active;
    ext_b_inactive.is_active = false;
    let ev_rebuild = OffHostDisconnectPolicy::evaluate(
        &OffHostDisconnectInput {
            feature_enabled: true,
            is_topology_rebuild_active: true,
            current_displays: vec![builtin, ext_b_inactive],
            monitors: vec![m2_off],
        },
        &mut state,
        3500,
    );
    assert_eq!(
        ev_rebuild.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "M2".into(),
            display_id: 3,
            reason: OffHostReconnectReason::TopologyRebuildRequested,
        }]
    );
    assert_eq!(state.auto_disconnected_count(), 0);
}

// ---------------------------------------------------------------------------
// 6. Coordinator Facade & JSON Snapshot Tests
// ---------------------------------------------------------------------------

#[test]
fn coordinator_facade_integrates_all_subsystems_and_serializes_summary() {
    let mut coord = DisplaySyncCoordinator::new(host_a());

    let layout = UnifiedWorkspaceLayout {
        layout_revision: 2,
        origin_host_id: host_a(),
        updated_at_ms: 5000,
        nodes: vec![
            make_node(
                host_a(),
                "MAC-14",
                0.0,
                0.0,
                302.0,
                196.0,
                RectF64::new(0.0, 0.0, 1512.0, 982.0),
                (3024, 1964),
                0,
            ),
            make_node(
                host_a(),
                "EXT-27",
                302.0,
                0.0,
                597.0,
                336.0,
                RectF64::new(1512.0, 0.0, 2560.0, 1440.0),
                (3840, 2160),
                0,
            ),
            make_node(
                host_b(),
                "WIN-27",
                899.0,
                0.0,
                597.0,
                336.0,
                RectF64::new(0.0, 0.0, 3840.0, 2160.0),
                (3840, 2160),
                0,
            ),
        ],
    };

    assert!(coord.merge_layout(&layout));
    let summary = coord.snapshot_summary();
    assert_eq!(summary.layout_revision, 2);
    assert_eq!(summary.active_node_count, 3);
    assert_eq!(summary.seam_count, 2);
    assert!(summary.recommended_local_warp);
    assert!(!summary.calibration_active);
    assert_eq!(summary.pending_ddc_relays, 0);
    assert_eq!(summary.auto_disconnected_count, 0);

    // Register a DDC relay and start calibration
    let req = DdcRelayRequest::input_switch(0, "DELA0F1", 1234, "", 0x0F);
    let pending = coord.register_ddc_relay(host_b(), req, 6000);
    assert_eq!(pending.request_id, 1);

    let cross_seam_id = coord
        .seams()
        .iter()
        .find(|s| s.kind == SeamKind::CrossHost)
        .unwrap()
        .seam_id
        .clone();
    coord
        .start_calibration(99, host_a(), &cross_seam_id, 6100)
        .expect("start cal");
    coord.adjust_calibration_offset_mm(5.0).expect("adjust");

    let summary_mid = coord.snapshot_summary();
    assert!(summary_mid.calibration_active);
    assert_eq!(summary_mid.pending_ddc_relays, 1);

    // Verify serde Serialize + Deserialize bounds for JSON wire/snapshot models
    fn assert_serde_bounds<T: serde::Serialize + for<'de> serde::Deserialize<'de>>() {}
    assert_serde_bounds::<DisplaySyncSnapshotSummary>();
    assert_serde_bounds::<UnifiedWorkspaceLayout>();
    assert_serde_bounds::<WorkspaceSeam>();
    assert_serde_bounds::<CalibrationStateSync>();
    assert_serde_bounds::<DdcRelayRequest>();
    assert_serde_bounds::<DdcRelayAck>();
    assert_serde_bounds::<PortHostLease>();
    assert_serde_bounds::<OffHostDisconnectAction>();

    // Confirm calibration bumps layout_revision to 3
    coord.confirm_calibration(6200).expect("confirm cal");
    assert_eq!(coord.snapshot_summary().layout_revision, 3);
    assert!(!coord.snapshot_summary().calibration_active);
}

// ---------------------------------------------------------------------------
// 7. Additional Edge-Case & Regression Tests
// ---------------------------------------------------------------------------

#[test]
fn seam_solver_gap_and_overlap_boundaries_and_tie_breaking() {
    // Gap 15.0 mm & overlap 20.0 mm -> included
    let a = make_node(
        host_a(),
        "A",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    let b_ok = make_node(
        host_b(),
        "B",
        315.0, // gap = 15.0 mm
        180.0, // overlap = 200 - 180 = 20.0 mm
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    let seams_ok = resolve_workspace_seams(&[a.clone(), b_ok]);
    assert_eq!(seams_ok.len(), 1);
    assert!((seams_ok[0].gap_mm - 15.0).abs() < 1e-9);
    assert!((seams_ok[0].overlap_mm - 20.0).abs() < 1e-9);

    // Gap 15.1 mm -> rejected
    let b_too_far = make_node(
        host_b(),
        "B",
        315.1,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    assert!(resolve_workspace_seams(&[a.clone(), b_too_far]).is_empty());

    // Overlap 19.9 mm -> rejected
    let b_short_overlap = make_node(
        host_b(),
        "B",
        300.0,
        180.1,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    assert!(resolve_workspace_seams(&[a, b_short_overlap]).is_empty());
}

#[test]
fn local_seam_warp_horizontal_seam_and_non_finite_guards() {
    // Top display (wide 27") above bottom display (14" laptop)
    let top = make_node(
        host_a(),
        "TOP",
        0.0,
        0.0,
        600.0,
        340.0,
        RectF64::new(0.0, 0.0, 2400.0, 1360.0),
        (3840, 2160),
        0,
    );
    let bottom = make_node(
        host_a(),
        "BOT",
        150.0,
        340.0,
        300.0,
        200.0,
        RectF64::new(400.0, 1360.0, 1500.0, 1000.0),
        (3000, 2000),
        0,
    );
    let mut engine = LocalSeamWarpEngine::new(
        Some(host_a()),
        vec![top, bottom],
        LocalSeamWarpConfig::default(),
        true,
    );
    let gate = SoftKvmSuppressionGate::default();

    // Non-finite cursor safely returns None
    assert!(engine
        .process_cursor_move(ScreenPoint::new(f64::NAN, 100.0), 100, gate)
        .is_none());

    // Start at horizontal center of TOP (x = 1200 -> 300.0 mm)
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1200.0, 1355.0), 1000, gate)
        .is_none());
    // Cross downward into BOT
    let res = engine
        .process_cursor_move(ScreenPoint::new(1200.0, 1365.0), 1010, gate)
        .expect("horizontal seam must warp");
    assert_eq!(res.axis, SeamAxis::Horizontal);
    // 300mm is midpoint of BOT [150, 450]mm -> OS X = 400 + 0.5 * 1500 = 1150.0
    assert!((res.mapped_physical_mm - 300.0).abs() < 1e-3);
    assert!((res.warped_point.x - 1150.0).abs() < 1e-3);

    // Zero extent guard in static helpers
    assert!(LocalSeamWarpEngine::map_physical_mm_to_target(10.0, 0.0, 0.0, 0.0, 100.0).is_none());
    assert!(LocalSeamWarpEngine::map_physical_mm_to_target(10.0, 0.0, 100.0, 0.0, 0.0).is_none());
    assert!(
        LocalSeamWarpEngine::map_physical_mm_to_target(f64::INFINITY, 0.0, 100.0, 0.0, 100.0)
            .is_none()
    );
}

#[test]
fn calibration_horizontal_seam_clamp_and_cancel_restores_layout() {
    let top = make_node(
        host_a(),
        "TOP",
        0.0,
        0.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    let bottom = make_node(
        host_b(),
        "BOT",
        0.0,
        200.0,
        300.0,
        200.0,
        RectF64::new(0.0, 0.0, 1500.0, 1000.0),
        (1500, 1000),
        0,
    );
    let layout = UnifiedWorkspaceLayout {
        layout_revision: 4,
        origin_host_id: host_a(),
        updated_at_ms: 100,
        nodes: vec![top, bottom],
    };
    let seam_id = resolve_workspace_seams(&layout.nodes)[0].seam_id.clone();

    let mut fsm = CalibrationStateMachine::new();
    fsm.start(7, host_a(), host_a(), &seam_id, &layout, 200)
        .expect("start horizontal cal");
    // Try shifting +500 mm -> clamped to max_x = 300 - 20 = 280.0 mm
    let applied = fsm.apply_offset_delta_mm(500.0).expect("clamp");
    assert!((applied - 280.0).abs() < 1e-9);
    let bot_working = fsm
        .working_layout()
        .unwrap()
        .nodes
        .iter()
        .find(|n| n.display_key == "BOT")
        .unwrap();
    assert!((bot_working.x_mm - 280.0).abs() < 1e-9);

    // Cancel restores original x_mm = 0.0 and keeps layout_revision = 4
    let (restored, cancel_sync) = fsm
        .cancel(CalibrationReason::UserCancel, 300)
        .expect("cancel");
    assert_eq!(cancel_sync.reason, CalibrationReason::UserCancel);
    assert_eq!(restored.layout_revision, 4);
    assert_eq!(
        restored
            .nodes
            .iter()
            .find(|n| n.display_key == "BOT")
            .unwrap()
            .x_mm,
        0.0
    );
}

#[test]
fn off_host_batch_anti_headless_manual_override_feature_disable_and_retry() {
    // Two smart monitors, BOTH on_other_host, NO other local physical display -> batch guard blocks BOTH
    let ext1 = SystemDisplayDescriptor {
        display_id: 10,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let ext2 = SystemDisplayDescriptor {
        display_id: 20,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let m1 = OffHostMonitorSnapshot {
        monitor_id: "S1".into(),
        linked_display_id: Some(10),
        is_online: true,
        current_source: Some(23),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let m2 = OffHostMonitorSnapshot {
        monitor_id: "S2".into(),
        linked_display_id: Some(20),
        is_online: true,
        current_source: Some(24),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let mut state = OffHostDisconnectState::new();
    let input_headless = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![ext1.clone(), ext2.clone()],
        monitors: vec![m1.clone(), m2.clone()],
    };
    let _ = OffHostDisconnectPolicy::evaluate(&input_headless, &mut state, 1000);
    let ev = OffHostDisconnectPolicy::evaluate(&input_headless, &mut state, 3000);
    assert!(
        ev.actions.is_empty(),
        "batch anti-headless guard must block disconnecting all on_other_host monitors when no local visible display remains"
    );

    // Add a builtin display -> now S1 can disconnect; user manually disables S2 -> FeatureDisabled only reconnects S1
    let builtin = SystemDisplayDescriptor {
        display_id: 1,
        is_active: true,
        is_physical: true,
        is_builtin: true,
    };
    state.note_user_manual_disable("S2");
    let mut ext2_manual_off = ext2;
    ext2_manual_off.is_active = false;
    let input_with_builtin = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![builtin.clone(), ext1.clone(), ext2_manual_off.clone()],
        monitors: vec![m1.clone(), m2.clone()],
    };
    // S1 was already continuously on_other_host since t=1000 (>= 900ms), so adding builtin at t=4000
    // immediately allows S1 to disconnect; manually disabled S2 stays untouched.
    let ev_disc = OffHostDisconnectPolicy::evaluate(&input_with_builtin, &mut state, 4000);
    assert_eq!(ev_disc.actions.len(), 1);
    assert!(state.is_auto_disconnected("S1"));
    assert!(!state.is_auto_disconnected("S2"));

    // FeatureDisabled with failing executor schedules 250ms retry
    let mut ext1_off = ext1.clone();
    ext1_off.is_active = false;
    let input_disabled = OffHostDisconnectInput {
        feature_enabled: false,
        is_topology_rebuild_active: false,
        current_displays: vec![builtin.clone(), ext1_off.clone(), ext2_manual_off.clone()],
        monitors: vec![m1.clone(), m2.clone()],
    };
    let ev_retry =
        OffHostDisconnectPolicy::evaluate_with_executor(&input_disabled, &mut state, 5000, |_, _, _| {
            false
        });
    assert!(ev_retry.actions.is_empty());
    assert_eq!(ev_retry.next_wakeup_delay_ms, Some(RECONNECT_RETRY_INTERVAL_MS));
    assert!(state.is_auto_disconnected("S1"));

    // Succeeding reconnect on FeatureDisabled touches ONLY S1 (never manually disabled S2)
    let ev_reconn = OffHostDisconnectPolicy::evaluate(&input_disabled, &mut state, 5250);
    assert_eq!(
        ev_reconn.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "S1".into(),
            display_id: 10,
            reason: OffHostReconnectReason::FeatureDisabled,
        }]
    );

    // Manual enable override (`manual_stay_on_source`) blocks re-disconnect while still on remote source 23
    state.note_user_manual_enable("S1", Some(23), Some(29));
    let _ = OffHostDisconnectPolicy::evaluate(&input_with_builtin, &mut state, 6000);
    let ev_stay = OffHostDisconnectPolicy::evaluate(&input_with_builtin, &mut state, 8000);
    assert!(ev_stay.actions.is_empty());
    assert!(!state.is_auto_disconnected("S1"));

    // Once source switches to another remote source (24), manual override clears and 900ms debounce starts
    let mut m1_src24 = m1;
    m1_src24.current_source = Some(24);
    let input_src24 = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![builtin, ext1, ext2_manual_off],
        monitors: vec![m1_src24, m2],
    };
    let _ = OffHostDisconnectPolicy::evaluate(&input_src24, &mut state, 9000);
    let ev_new_disc = OffHostDisconnectPolicy::evaluate(&input_src24, &mut state, 9900);
    assert_eq!(
        ev_new_disc.actions,
        vec![OffHostDisconnectAction::Disconnect {
            monitor_id: "S1".into(),
            display_id: 10,
            local_port: 29,
            remote_source: 24,
        }]
    );
}

#[test]
fn ddc_relay_default_timeout_and_error_paths() {
    let parsed = DdcRelayRequest::input_switch(9, "DELA0F1", 123, "", 15);
    assert_eq!(parsed.timeout_ms, DDC_RELAY_DEFAULT_TIMEOUT_MS);
    assert_eq!(parsed.vcp_code, VCP_INPUT_SOURCE);
    assert!(parsed.target_display_key.is_empty());

    let inactive_mon = DdcMonitorDescriptor {
        host_id: host_b(),
        display_key: "B-1".into(),
        display_name: "Dell".into(),
        pnp_id: "DELA0F1".into(),
        serial_number: 123,
        is_active: false,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: Some(0x0F),
    };
    let mut exec = MockDdcExecutor {
        calls: vec![],
        fail_with: Some("I2C NACK".into()),
    };

    // Inactive target -> TargetInactive
    let ack_inactive = SharedMonitorMatcher::execute_incoming_relay(
        &parsed,
        std::slice::from_ref(&inactive_mon),
        &mut exec,
        5,
    );
    assert!(!ack_inactive.ok);
    assert_eq!(ack_inactive.error_code, Some(DdcRelayErrorCode::TargetInactive));

    // Active target with bus failure -> BusWriteFailed
    let mut active_mon = inactive_mon;
    active_mon.is_active = true;
    let ack_bus_err =
        SharedMonitorMatcher::execute_incoming_relay(&parsed, &[active_mon], &mut exec, 12);
    assert!(!ack_bus_err.ok);
    assert_eq!(ack_bus_err.error_code, Some(DdcRelayErrorCode::BusWriteFailed));
    assert_eq!(ack_bus_err.error_message.as_deref(), Some("I2C NACK"));
}

#[test]
fn edge_portal_glow_hidden_is_finite_and_handles_non_finite_coords() {
    let hidden = EdgePortalGlowState::hidden();
    assert!(!hidden.is_visible);
    assert_eq!(hidden.alpha, 0.0);
    assert_eq!(hidden.perpendicular_distance_pt, 0.0);
    assert!(hidden.perpendicular_distance_pt.is_finite());

    let a = make_node(
        host_a(),
        "A-1",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let b = make_node(
        host_b(),
        "B-1",
        597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let seams = resolve_workspace_seams(&[a.clone(), b]);
    let mut glow = EdgePortalGlowEvaluator::new();
    for bad_cursor in [
        ScreenPoint::new(f64::NAN, 720.0),
        ScreenPoint::new(2555.0, f64::INFINITY),
        ScreenPoint::new(f64::NEG_INFINITY, 720.0),
    ] {
        let state = glow.evaluate(bad_cursor, &a, &seams, true);
        assert!(!state.is_visible);
        assert!(state.alpha.is_finite());
        assert_eq!(state.perpendicular_distance_pt, 0.0);
        assert!(state.perpendicular_distance_pt.is_finite());
    }
}

#[test]
fn deduplicate_shared_monitors_prevents_phantom_seam_and_respects_active_owner() {
    let mut port_a = make_node(
        host_a(),
        "MAC-DP",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    port_a.edid_pnp_id = *b"DEL";
    port_a.edid_serial = 0x55AA_1234;
    port_a.anchored_vcp60 = Some(0x0F);

    let mut port_b = port_a.clone();
    port_b.host_id = host_b();
    port_b.display_key = "WIN-HDMI1".into();
    // Place port_b touching port_a so un-deduplicated seam solving would invent a phantom CrossHost seam.
    port_b.x_mm = 597.0;
    port_b.anchored_vcp60 = None;

    let aux_b = make_node(
        host_b(),
        "WIN-AUX",
        597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(2560.0, 0.0, 2560.0, 1440.0),
        (2560, 1440),
        0,
    );

    // Without explicit active_owners, anchored_vcp60 owner (host_a / MAC-DP) wins over port_b.
    let dedup_default =
        deduplicate_shared_monitors_for_seams(&[port_a.clone(), port_b.clone()], &[], &BTreeMap::new());
    assert_eq!(dedup_default.len(), 1);
    assert_eq!(dedup_default[0].display_key, "MAC-DP");
    assert!(resolve_workspace_seams(&dedup_default).is_empty());

    // Coordinator integrates deduplication automatically and flips ownership when active_owners updates.
    let mut coord = DisplaySyncCoordinator::new(host_a());
    coord.set_layout(UnifiedWorkspaceLayout {
        layout_revision: 1,
        origin_host_id: host_a(),
        updated_at_ms: 10,
        nodes: vec![port_a.clone(), port_b.clone(), aux_b.clone()],
    });
    assert_eq!(coord.seams().len(), 1, "must have exactly 1 seam to WIN-AUX, no phantom port seam");
    assert_eq!(coord.seams()[0].kind, SeamKind::CrossHost);
    assert_eq!(coord.seams()[0].anchor_display_key, "MAC-DP");
    assert_eq!(coord.seams()[0].target_display_key, "WIN-AUX");

    // Flip explicit active owner via smart monitor binding + smart_monitor_id key.
    let bindings = vec![
        SmartMonitorPortBinding {
            smart_monitor_id: "SMART-1".into(),
            host_id: host_a(),
            display_key: "MAC-DP".into(),
            port: 29,
        },
        SmartMonitorPortBinding {
            smart_monitor_id: "SMART-1".into(),
            host_id: host_b(),
            display_key: "WIN-HDMI1".into(),
            port: 23,
        },
    ];
    coord.set_smart_monitor_bindings(bindings);
    let mut owners = BTreeMap::new();
    owners.insert("SMART-1".to_owned(), host_b());
    coord.set_active_shared_monitor_owners(owners);
    assert!(
        coord.seams().is_empty(),
        "port_b and aux_b overlap at x_mm=597 (gap=597mm), so zero phantom seam with MAC-DP remains"
    );
    assert!(
        coord.local_warp().displays().is_empty(),
        "suppressed local duplicate MAC-DP must be excluded from local_warp"
    );

    // Move port_b to x_mm=0.0: now single IntraHost seam WIN-HDMI1 <-> WIN-AUX exists.
    let mut port_b_aligned = port_b;
    port_b_aligned.x_mm = 0.0;
    coord.set_layout(UnifiedWorkspaceLayout {
        layout_revision: 2,
        origin_host_id: host_b(),
        updated_at_ms: 20,
        nodes: vec![port_a, port_b_aligned, aux_b],
    });
    assert_eq!(coord.seams().len(), 1);
    assert_eq!(coord.seams()[0].kind, SeamKind::IntraHost);
    assert_eq!(coord.seams()[0].anchor_display_key, "WIN-AUX");
    assert_eq!(coord.seams()[0].target_display_key, "WIN-HDMI1");
}

#[test]
fn local_seam_warp_preserves_latch_on_cross_device_seam_suppression() {
    let ha = host_a();
    let a = make_node(
        ha.clone(),
        "A-4K",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let b = make_node(
        ha.clone(),
        "B-MBP",
        147.5,
        336.0,
        302.0,
        196.0,
        RectF64::new(700.0, 1440.0, 1512.0, 982.0),
        (3024, 1964),
        0,
    );
    let mut engine =
        LocalSeamWarpEngine::new(Some(ha), vec![a, b], LocalSeamWarpConfig::default(), true);
    let clear = SoftKvmSuppressionGate::default();
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1456.0, 1450.0), 1000, clear)
        .is_none());
    assert!(engine
        .process_cursor_move(ScreenPoint::new(1456.0, 1438.0), 1010, clear)
        .is_some());
    let latch_id = engine
        .active_latch()
        .expect("latch must be active after warp")
        .seam_id
        .clone();

    // Brief hitting_cross_device_seam clears cursor tracking ONLY, preserving active_latch.
    assert!(engine
        .process_cursor_move(
            ScreenPoint::new(1280.0, 1438.0),
            1020,
            SoftKvmSuppressionGate {
                hitting_cross_device_seam: true,
                ..Default::default()
            },
        )
        .is_none());
    assert!(engine.last_point().is_none());
    assert!(engine.last_display_key().is_none());
    assert_eq!(
        engine.active_latch().map(|l| l.seam_id.as_str()),
        Some(latch_id.as_str())
    );

    // crossed_to_peer and controlled_by_peer perform full reset including active_latch.
    for full_reset_gate in [
        SoftKvmSuppressionGate {
            crossed_to_peer: true,
            hitting_cross_device_seam: true,
            ..Default::default()
        },
        SoftKvmSuppressionGate {
            controlled_by_peer: true,
            ..Default::default()
        },
    ] {
        assert!(engine
            .process_cursor_move(ScreenPoint::new(1280.0, 1438.0), 1030, full_reset_gate)
            .is_none());
        assert!(engine.last_point().is_none());
        assert!(engine.last_display_key().is_none());
        assert!(engine.active_latch().is_none());

        // Re-seed latch for next iteration.
        assert!(engine
            .process_cursor_move(ScreenPoint::new(1456.0, 1450.0), 2000, clear)
            .is_none());
        assert!(engine
            .process_cursor_move(ScreenPoint::new(1456.0, 1438.0), 2200, clear)
            .is_some());
        assert!(engine.active_latch().is_some());
    }
}

#[test]
fn ddc_relay_empty_or_malformed_pnp_returns_target_not_found() {
    let inactive_empty = DdcMonitorDescriptor {
        host_id: host_b(),
        display_key: "B-EMPTY".into(),
        display_name: "Unknown Empty".into(),
        pnp_id: String::new(),
        serial_number: 0,
        is_active: false,
        supports_ddc_input: true,
        is_smart_monitor: false,
        anchored_vcp60: None,
    };
    let inactive_bad = DdcMonitorDescriptor {
        display_key: "B-BAD".into(),
        pnp_id: "!".into(),
        ..inactive_empty.clone()
    };
    let mut exec = MockDdcExecutor {
        calls: vec![],
        fail_with: None,
    };

    for bad_pnp in ["", "   ", "!", "AB"] {
        let req = DdcRelayRequest::input_switch(1, bad_pnp, 0, "", 0x0F);
        let ack = SharedMonitorMatcher::execute_incoming_relay(
            &req,
            &[inactive_empty.clone(), inactive_bad.clone()],
            &mut exec,
            3,
        );
        assert!(!ack.ok);
        assert_eq!(
            ack.error_code,
            Some(DdcRelayErrorCode::TargetNotFound),
            "empty/malformed pnp_id={bad_pnp:?} must not false-match None == None"
        );
    }

    // Explicit target_display_key still identifies TargetInactive even with empty pnp_id.
    let req_by_key = DdcRelayRequest::input_switch(2, "", 0, "B-EMPTY", 0x0F);
    let ack_by_key = SharedMonitorMatcher::execute_incoming_relay(
        &req_by_key,
        &[inactive_empty],
        &mut exec,
        3,
    );
    assert_eq!(ack_by_key.error_code, Some(DdcRelayErrorCode::TargetInactive));
}

#[test]
fn off_host_anti_headless_recovery_manual_override_and_action_failed() {
    let builtin = SystemDisplayDescriptor {
        display_id: 1,
        is_active: true,
        is_physical: true,
        is_builtin: true,
    };
    let ext_a = SystemDisplayDescriptor {
        display_id: 2,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let ext_b = SystemDisplayDescriptor {
        display_id: 3,
        is_active: true,
        is_physical: true,
        is_builtin: false,
    };
    let dummy = SystemDisplayDescriptor {
        display_id: 99,
        is_active: true,
        is_physical: false,
        is_builtin: false,
    };
    let mon_a = OffHostMonitorSnapshot {
        monitor_id: "mon-a".into(),
        linked_display_id: Some(2),
        is_online: true,
        current_source: Some(23),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };
    let mon_b = OffHostMonitorSnapshot {
        monitor_id: "mon-b".into(),
        linked_display_id: Some(3),
        is_online: true,
        current_source: Some(24),
        pending_local_switch_target: None,
        locked_local_port: Some(29),
        pinned_local_port: None,
        peer_confirmed_active_on_peer: false,
    };

    let mut coord = DisplaySyncCoordinator::new(host_a());
    let open_input = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![builtin.clone(), ext_a.clone(), ext_b.clone(), dummy.clone()],
        monitors: vec![mon_a.clone(), mon_b.clone()],
    };
    let _ = coord.evaluate_off_host(&open_input, 1_000);
    let ev_disc = coord.evaluate_off_host(&open_input, 1_000 + DISCONNECT_DEBOUNCE_MS);
    assert_eq!(ev_disc.actions.len(), 2);
    assert!(coord.off_host_state().is_auto_disconnected("mon-a"));
    assert!(coord.off_host_state().is_auto_disconnected("mon-b"));
    let rec_a = coord
        .off_host_state()
        .auto_disconnected_record("mon-a")
        .expect("mon-a record");

    // Failed disconnect reverts optimistic state immediately.
    coord.note_action_failed("mon-b", false, None, 1_900);
    assert!(!coord.off_host_state().is_auto_disconnected("mon-b"));

    // Lid closes while mon-a is auto-disconnected and STILL online on HDMI1 -> AntiHeadlessRecovery!
    let lid_closed_input = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![
            SystemDisplayDescriptor {
                is_active: false,
                ..builtin.clone()
            },
            SystemDisplayDescriptor {
                is_active: false,
                ..ext_a.clone()
            },
            SystemDisplayDescriptor {
                is_active: false,
                ..ext_b.clone()
            },
            dummy,
        ],
        monitors: vec![mon_a.clone(), mon_b.clone()],
    };
    let ev_recover = coord.evaluate_off_host(&lid_closed_input, 2_000);
    assert_eq!(
        ev_recover.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::AntiHeadlessRecovery,
        }]
    );
    assert!(!coord.off_host_state().is_auto_disconnected("mon-a"));

    // Simulate shell failure for that reconnect -> restores record and enforces 250 ms retry delay.
    coord.note_action_failed("mon-a", true, Some(rec_a), 2_000);
    assert!(coord.off_host_state().is_auto_disconnected("mon-a"));
    let ev_wait = coord.evaluate_off_host(&lid_closed_input, 2_100);
    assert!(ev_wait.actions.is_empty());
    assert_eq!(ev_wait.next_wakeup_delay_ms, Some(150));
    let ev_retry = coord.evaluate_off_host(&lid_closed_input, 2_250);
    assert_eq!(
        ev_retry.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::AntiHeadlessRecovery,
        }]
    );

    // Manual override via coordinator suppresses re-disconnect on remote source 23 even with lid open.
    coord.note_user_manual_enable("mon-a", Some(23));
    coord.note_user_manual_disable("mon-b");
    let _ = coord.evaluate_off_host(&open_input, 3_000);
    let ev_after_override = coord.evaluate_off_host(&open_input, 5_000);
    assert!(
        !ev_after_override
            .actions
            .iter()
            .any(|a| matches!(a, OffHostDisconnectAction::Disconnect { monitor_id, .. } if monitor_id == "mon-a")),
        "manual enable on remote source 23 must suppress re-disconnect"
    );

    // Failed OfflineSafetyTimeout reconnect retries after 250 ms, NOT another 15_000 ms.
    let mut off_state = OffHostDisconnectState::new();
    let offline_mon = OffHostMonitorSnapshot {
        is_online: false,
        current_source: None,
        ..mon_a
    };
    let online_one = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![builtin.clone(), ext_a.clone()],
        monitors: vec![OffHostMonitorSnapshot {
            is_online: true,
            current_source: Some(23),
            ..offline_mon.clone()
        }],
    };
    let _ = OffHostDisconnectPolicy::evaluate(&online_one, &mut off_state, 10_000);
    let _ = OffHostDisconnectPolicy::evaluate(&online_one, &mut off_state, 10_900);
    let saved_rec = off_state.auto_disconnected_record("mon-a").unwrap();
    let offline_input = OffHostDisconnectInput {
        feature_enabled: true,
        is_topology_rebuild_active: false,
        current_displays: vec![
            builtin,
            SystemDisplayDescriptor {
                is_active: false,
                ..ext_a
            },
        ],
        monitors: vec![offline_mon],
    };
    let _ = OffHostDisconnectPolicy::evaluate(&offline_input, &mut off_state, 11_000);
    let ev_to = OffHostDisconnectPolicy::evaluate(&offline_input, &mut off_state, 26_000);
    assert_eq!(
        ev_to.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }]
    );
    OffHostDisconnectPolicy::note_action_failed(&mut off_state, "mon-a", true, Some(saved_rec), 26_000);
    assert!(
        OffHostDisconnectPolicy::evaluate(&offline_input, &mut off_state, 26_100)
            .actions
            .is_empty()
    );
    let ev_to_retry = OffHostDisconnectPolicy::evaluate(&offline_input, &mut off_state, 26_250);
    assert_eq!(
        ev_to_retry.actions,
        vec![OffHostDisconnectAction::Reconnect {
            monitor_id: "mon-a".into(),
            display_id: 2,
            reason: OffHostReconnectReason::OfflineSafetyTimeout,
        }]
    );
}

#[test]
fn calibration_extreme_delta_stays_finite() {
    let a = make_node(
        host_a(),
        "A-1",
        0.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let b = make_node(
        host_b(),
        "B-1",
        597.0,
        0.0,
        597.0,
        336.0,
        RectF64::new(0.0, 0.0, 2560.0, 1440.0),
        (3840, 2160),
        0,
    );
    let layout = UnifiedWorkspaceLayout {
        layout_revision: 1,
        origin_host_id: host_a(),
        updated_at_ms: 1,
        nodes: vec![a, b],
    };
    let seam_id = resolve_workspace_seams(&layout.nodes)[0].seam_id.clone();
    let mut cal = CalibrationStateMachine::new();
    cal.start(1, host_a(), host_a(), &seam_id, &layout, 10)
        .expect("start");
    for extreme in [f64::MAX, -f64::MAX] {
        let applied = cal
            .apply_offset_delta_mm(extreme)
            .expect("clamped extreme delta");
        assert!(applied.is_finite());
        for node in &cal.working_layout().unwrap().nodes {
            assert!(node.x_mm.is_finite() && node.y_mm.is_finite());
        }
    }
}
