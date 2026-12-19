#![forbid(unsafe_code)]

//! Deterministic clock simulation and cross-crate ABI layout integration tests.

use core::mem::{align_of, offset_of, size_of};
use midisplay_audio::{MdSpscAudioRing, TimestampedRingAnchor};
use midisplay_clock::{
    ClockConfig, ClockSnapshot, MonotonicClockSource, NodeClockDescriptor, ProbeSample,
    UnifiedClockEngine, UnifiedTimestampUs,
};
use midisplay_core::{
    MdActiveAgentSessionSummary, MdCoreSnapshotHeader, MdCoreSnapshotPod, MdInjectEvent,
    MdLocalHidEvent, MdRenderResult, MD_CORE_ABI_VERSION,
};
use midisplay_proto::HostId;
use midisplay_runtime::{CoreRuntime, CoreRuntimeConfig, CoreStateSnapshot};
use midisplay_sim::VirtualClock;
use std::sync::Arc;

#[test]
fn frozen_abi_and_ring_struct_sizes_match_spec() {
    assert_eq!(MD_CORE_ABI_VERSION, 0x0001_0000);
    assert_eq!(size_of::<ClockSnapshot>(), 40);
    assert_eq!(align_of::<ClockSnapshot>(), 8);

    assert_eq!(size_of::<TimestampedRingAnchor>(), 32);
    assert_eq!(align_of::<TimestampedRingAnchor>(), 8);
    assert_eq!(size_of::<MdSpscAudioRing>(), 192);
    assert_eq!(align_of::<MdSpscAudioRing>(), 64);
    assert_eq!(offset_of!(MdSpscAudioRing, write_frame_cursor), 64);
    assert_eq!(offset_of!(MdSpscAudioRing, read_frame_cursor), 128);

    assert_eq!(size_of::<MdLocalHidEvent>(), 32);
    assert_eq!(size_of::<MdInjectEvent>(), 32);
    assert_eq!(size_of::<MdRenderResult>(), 12);
    assert_eq!(size_of::<MdActiveAgentSessionSummary>(), 152);
    assert_eq!(size_of::<MdCoreSnapshotHeader>(), 32);
    assert_eq!(size_of::<MdCoreSnapshotPod>(), 240);
}

#[test]
fn deterministic_multi_node_clock_convergence_and_runtime_snapshot() {
    let vclock = Arc::new(VirtualClock::new(20_000_000));
    let mac_id = HostId::parse("3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e4b58").unwrap();
    let win_id = HostId::parse("a91c07d4-22be-4f6a-8d35-70e1b4c9f263").unwrap();

    let win_desc = NodeClockDescriptor {
        host_id: win_id.clone(),
        short_id: win_id.short_id(),
        os_clock_tier: 1,
        boot_stability_class: 0,
    };
    let mac_desc = NodeClockDescriptor {
        host_id: mac_id.clone(),
        short_id: mac_id.short_id(),
        os_clock_tier: 0,
        boot_stability_class: 0,
    };

    let (mut engine, reader) =
        UnifiedClockEngine::new(ClockConfig::default(), vclock.clone(), win_desc.clone());

    let t0 = vclock.advance_us(1_000_000);
    let u_before = reader.local_to_unified_us(t0);
    engine.on_membership(t0, &[win_desc, mac_desc.clone()]);
    let u_after = reader.local_to_unified_us(t0);
    assert_eq!(u_before, u_after, "Theorem 4.1 zero-step handover");

    // Feed 5 deterministic samples with +5000 us offset and 1000 us RTT.
    for i in 0..5 {
        let now = vclock.advance_us(500_000);
        let t1 = now - 1_000;
        let t2 = t1 + 5_000 + 500;
        let t3 = t2 + 10;
        let t4 = now;
        engine.on_probe_reply(
            mac_desc.short_id,
            ProbeSample {
                t1_us: t1,
                t2_us: t2,
                t3_us: t3,
                t4_us: t4,
            },
        );
        let snap = reader.snapshot();
        assert!(snap.generation >= (i + 3) as u32);
        assert!(snap.uncertainty_us() <= 1_000);
    }

    // Verify round-trip projection <= 1 us.
    let probe_local = vclock.now_us();
    let unified: UnifiedTimestampUs = reader.local_to_unified_us(probe_local);
    let back_local = reader.unified_to_local_us(unified);
    assert!((back_local - probe_local).abs() <= 1);

    // Verify runtime snapshot JSON schema v1 round-trip.
    let cfg = CoreRuntimeConfig::with_defaults(win_id, "DESKTOP-WIN", "windows");
    let rt = CoreRuntime::new(cfg, vclock).unwrap();
    let json = rt.snapshot_json(0).unwrap().unwrap();
    let decoded: CoreStateSnapshot = serde_json::from_str(&json).unwrap();
    assert_eq!(decoded.schema_version, 1);
    assert_eq!(decoded.generation, 1);
    assert_eq!(decoded.os_tag, "windows");
}
