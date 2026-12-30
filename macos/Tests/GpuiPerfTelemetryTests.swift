import Foundation

private struct GpuiPerfTelemetryTestError: Error, CustomStringConvertible {
    let description: String
}

private func gpuiPerfExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw GpuiPerfTelemetryTestError(description: message)
    }
}

private func gpuiPerfExpectEqual<T: Equatable>(
    _ actual: T,
    _ expected: T,
    _ message: String = ""
) throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw GpuiPerfTelemetryTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func gpuiPerfExpectNear(
    _ actual: Double,
    _ expected: Double,
    tolerance: Double = 0.001,
    _ message: String = ""
) throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw GpuiPerfTelemetryTestError(
            description: "\(prefix)expected \(expected) ± \(tolerance), got \(actual)"
        )
    }
}

func runGpuiPerfTelemetryTests() {
    print("GPUI Perf Telemetry (GpuiPerfTelemetryTracker & Snapshot):")
    var passed = 0
    var failed = 0

    func test(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            print("  ✗ \(name): \(error)")
        }
    }

    test("recordTrigger accurately counts every GpuiPublishTriggerSource case") {
        let tracker = GpuiPerfTelemetryTracker()
        for (index, source) in GpuiPublishTriggerSource.allCases.enumerated() {
            let count = index + 1
            for _ in 0..<count {
                tracker.recordTrigger(source: source)
            }
        }
        let snap = tracker.snapshot()
        try gpuiPerfExpectEqual(
            snap.publishTriggersBySource.count,
            GpuiPublishTriggerSource.allCases.count,
            "all trigger sources should be recorded"
        )
        for (index, source) in GpuiPublishTriggerSource.allCases.enumerated() {
            try gpuiPerfExpectEqual(
                snap.publishTriggersBySource[source],
                index + 1,
                "count mismatch for \(source.rawValue)"
            )
        }
    }

    test("recordDeferredNoWindow and recordPublish track counters, percentiles, and >256 ring wraparound") {
        let tracker = GpuiPerfTelemetryTracker()
        for _ in 0..<5 {
            tracker.recordDeferredNoWindow()
        }

        // Record 300 samples: first 44 include an early 50.0ms spike that will be overwritten
        // in the 256-sample ring, followed by 256 samples 1.0...256.0ms.
        tracker.recordPublish(durationMs: 50.0, emitted: true)
        tracker.recordPublish(durationMs: -3.0, emitted: false) // clamped to 0.0
        tracker.recordPublish(durationMs: .nan, emitted: false) // clamped to 0.0
        for _ in 0..<41 {
            tracker.recordPublish(durationMs: 0.5, emitted: false)
        }
        // Now write 256 samples: 1.0, 2.0, ..., 256.0 (256.0 > 50.0 so max is 256.0)
        // Also verify cumulative max survives wraparound when an earlier spike is larger.
        let spikeTracker = GpuiPerfTelemetryTracker()
        spikeTracker.recordPublish(durationMs: 999.5, emitted: true)
        for i in 1...260 {
            spikeTracker.recordPublish(durationMs: Double(i), emitted: i % 2 == 0)
        }
        let spikeSnap = spikeTracker.snapshot()
        try gpuiPerfExpectEqual(spikeSnap.publishCalls, 261)
        try gpuiPerfExpectEqual(spikeSnap.publishEmitted, 131)
        // Ring holds 5...260 (256 values): p50 index = ceil(0.50*256)-1 = 127 -> 5+127 = 132.0
        // p95 index = ceil(0.95*256)-1 = 243 -> 5+243 = 248.0
        try gpuiPerfExpectNear(spikeSnap.publishDurationP50Ms, 132.0, tolerance: 0.01, "p50 after wraparound")
        try gpuiPerfExpectNear(spikeSnap.publishDurationP95Ms, 248.0, tolerance: 0.01, "p95 after wraparound")
        try gpuiPerfExpectNear(spikeSnap.publishDurationMaxMs, 999.5, tolerance: 0.01, "cumulative max preserved across wraparound")

        for i in 1...256 {
            tracker.recordPublish(durationMs: Double(i), emitted: i % 4 == 0)
        }
        let snap = tracker.snapshot()
        try gpuiPerfExpectEqual(snap.publishDeferredNoWindow, 5)
        try gpuiPerfExpectEqual(snap.publishCalls, 300)
        try gpuiPerfExpectEqual(snap.publishEmitted, 1 + 64)
        try gpuiPerfExpectNear(snap.publishDurationP50Ms, 128.0, tolerance: 0.01, "p50 of 1..256")
        try gpuiPerfExpectNear(snap.publishDurationP95Ms, 244.0, tolerance: 0.01, "p95 of 1..256")
        try gpuiPerfExpectNear(snap.publishDurationMaxMs, 256.0, tolerance: 0.01, "max of 1..256")
    }

    test("beginSessionWindow and buildSessionDeltaLine compute exact per-session deltas and format [GPUI-PERF]") {
        let tracker = GpuiPerfTelemetryTracker()
        // No session started yet -> nil
        let baselineDisplay = DisplayPowerPerfSnapshot(
            canRotateCalls: 10,
            canRotateCacheHits: 9,
            canRotateHwProbes: 1,
            canRotateMainThreadMaxMs: 0.05,
            mpDisplayMgrInitCount: 1,
            mpDisplayMgrInitLastMs: 12.0,
            mpDisplayMgrInitMaxMs: 12.0,
            modeEnumCalls: 10,
            modeEnumCacheHits: 8,
            modeEnumHwCalls: 2,
            modeEnumHwDurationP50Ms: 3.0,
            modeEnumHwDurationP95Ms: 4.5,
            modeEnumHwDurationMaxMs: 4.5,
            topologyEpoch: 2
        )
        try gpuiPerfExpectEqual(tracker.buildSessionDeltaLine(currentDisplay: baselineDisplay), nil)

        // Pre-session baseline noise (should be excluded from session delta!)
        for _ in 0..<10 {
            tracker.recordTrigger(source: .force)
            tracker.recordPublish(durationMs: 25.0, emitted: true)
        }
        tracker.recordDeferredNoWindow()

        tracker.beginSessionWindow(displayBaseline: baselineDisplay)

        // Activity during crossed session:
        // Triggers: peerLink:6, audioMixer:3, appState:2, monitor:1 (top 3 should exclude monitor)
        for _ in 0..<6 { tracker.recordTrigger(source: .peerLink) }
        for _ in 0..<3 { tracker.recordTrigger(source: .audioMixer) }
        for _ in 0..<2 { tracker.recordTrigger(source: .appState) }
        tracker.recordTrigger(source: .monitor)
        for _ in 0..<3 { tracker.recordDeferredNoWindow() }

        // 12 publishes in session: 4 emitted, 8 no-op; durations 0.1 ... 1.2
        let sessionDurations: [Double] = [0.1, 0.2, 0.2, 0.3, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1.2]
        for (idx, dur) in sessionDurations.enumerated() {
            tracker.recordPublish(durationMs: dur, emitted: idx < 4)
        }

        let endDisplay = DisplayPowerPerfSnapshot(
            canRotateCalls: 34,          // delta = 24
            canRotateCacheHits: 33,      // delta = 24
            canRotateHwProbes: 1,        // delta = 0
            canRotateMainThreadMaxMs: 0.03,
            mpDisplayMgrInitCount: 1,    // delta = 0
            mpDisplayMgrInitLastMs: 12.0,
            mpDisplayMgrInitMaxMs: 12.0,
            modeEnumCalls: 34,           // delta = 24
            modeEnumCacheHits: 32,       // delta = 24
            modeEnumHwCalls: 2,          // delta = 0
            modeEnumHwDurationP50Ms: 3.0,
            modeEnumHwDurationP95Ms: 4.5,
            modeEnumHwDurationMaxMs: 4.5,
            topologyEpoch: 2
        )

        guard let line = tracker.buildSessionDeltaLine(currentDisplay: endDisplay) else {
            throw GpuiPerfTelemetryTestError(description: "expected non-nil session delta line")
        }
        try gpuiPerfExpect(line.hasPrefix("[GPUI-PERF] "), "prefix check: \(line)")
        try gpuiPerfExpect(
            line.contains("publish=12(emit=4,def=3,p50=0.4/p95=1.2/max=1.2ms)"),
            "publish delta & exact session stats mismatch: \(line)"
        )
        try gpuiPerfExpect(
            line.contains("topSrc=peerLink:6,audioMixer:3,appState:2"),
            "topSrc mismatch: \(line)"
        )
        try gpuiPerfExpect(!line.contains("monitor:"), "4th source should not appear in top 3: \(line)")
        try gpuiPerfExpect(line.contains("mpInit=0(max=0.0ms)"), "mpInit delta mismatch: \(line)")
        try gpuiPerfExpect(line.contains("canRot=24(hit=24,hw=0,mainMax=0.03ms)"), "canRot delta mismatch: \(line)")
        try gpuiPerfExpect(line.contains("modeEnum=24(hit=24,hw=0,p95=0.0ms)"), "modeEnum delta mismatch: \(line)")

        // Empty session (no triggers, no publishes) -> topSrc=none and 0.0ms durations
        tracker.beginSessionWindow(displayBaseline: endDisplay)
        guard let emptyLine = tracker.buildSessionDeltaLine(currentDisplay: endDisplay) else {
            throw GpuiPerfTelemetryTestError(description: "expected non-nil empty session delta line")
        }
        try gpuiPerfExpect(emptyLine.contains("publish=0(emit=0,def=0,p50=0.0/p95=0.0/max=0.0ms)"), "empty publish: \(emptyLine)")
        try gpuiPerfExpect(emptyLine.contains("topSrc=none"), "empty topSrc: \(emptyLine)")
    }

    test("GpuiPerfTelemetrySnapshot.delta filters zero-diff sources and zeroes durations when publishCalls delta is 0") {
        let base = GpuiPerfTelemetrySnapshot(
            publishCalls: 5,
            publishEmitted: 2,
            publishDeferredNoWindow: 1,
            publishDurationP50Ms: 1.0,
            publishDurationP95Ms: 2.0,
            publishDurationMaxMs: 3.0,
            publishTriggersBySource: [.appState: 4, .peerLink: 2]
        )
        let sameCalls = GpuiPerfTelemetrySnapshot(
            publishCalls: 5,
            publishEmitted: 2,
            publishDeferredNoWindow: 4,
            publishDurationP50Ms: 1.0,
            publishDurationP95Ms: 2.0,
            publishDurationMaxMs: 3.0,
            publishTriggersBySource: [.appState: 4, .peerLink: 5]
        )
        let diff = sameCalls.delta(since: base, windowDurationStats: (9.0, 9.0, 9.0))
        try gpuiPerfExpectEqual(diff.publishCalls, 0)
        try gpuiPerfExpectEqual(diff.publishDeferredNoWindow, 3)
        try gpuiPerfExpectNear(diff.publishDurationP50Ms, 0.0)
        try gpuiPerfExpectNear(diff.publishDurationP95Ms, 0.0)
        try gpuiPerfExpectNear(diff.publishDurationMaxMs, 0.0)
        try gpuiPerfExpectEqual(diff.publishTriggersBySource, [.peerLink: 3])
    }

    test("formatDiagnosticHeaderBlock outputs complete GPUI and Display Custody perf telemetry") {
        let tracker = GpuiPerfTelemetryTracker()
        tracker.recordTrigger(source: .peerLink)
        tracker.recordTrigger(source: .peerLink)
        tracker.recordTrigger(source: .capabilityCache)
        tracker.recordDeferredNoWindow()
        tracker.recordPublish(durationMs: 0.45, emitted: true)
        tracker.recordPublish(durationMs: 1.25, emitted: false)

        let displaySnap = DisplayPowerPerfSnapshot(
            canRotateCalls: 18,
            canRotateCacheHits: 17,
            canRotateHwProbes: 1,
            canRotateMainThreadMaxMs: 0.04,
            mpDisplayMgrInitCount: 1,
            mpDisplayMgrInitLastMs: 14.20,
            mpDisplayMgrInitMaxMs: 14.20,
            modeEnumCalls: 20,
            modeEnumCacheHits: 18,
            modeEnumHwCalls: 2,
            modeEnumHwDurationP50Ms: 2.10,
            modeEnumHwDurationP95Ms: 3.80,
            modeEnumHwDurationMaxMs: 3.80,
            topologyEpoch: 4
        )

        let block = tracker.formatDiagnosticHeaderBlock(display: displaySnap)
        try gpuiPerfExpect(block.contains("[GPUI & Display Custody Perf Telemetry]"), "header missing: \(block)")
        try gpuiPerfExpect(block.contains("calls=2, emitted=1, deferredNoWindow=1"), "publish counters missing: \(block)")
        try gpuiPerfExpect(block.contains("peerLink=2, capabilityCache=1"), "trigger breakdown missing: \(block)")
        try gpuiPerfExpect(block.contains("canRotate: calls=18, cacheHits=17, hwProbes=1, mainThreadMaxMs=0.04"), "canRotate missing: \(block)")
        try gpuiPerfExpect(block.contains("MPDisplayMgr.init: count=1, lastMs=14.20, maxMs=14.20"), "MPDisplayMgr.init missing: \(block)")
        try gpuiPerfExpect(block.contains("modeEnum: calls=20, cacheHits=18, hwCalls=2, hwDurationMs(p50=2.10, p95=3.80, max=3.80), topologyEpoch=4"), "modeEnum missing: \(block)")

        let fallbackBlock = GpuiPerfTelemetryTracker.formatDisplayOnlyDiagnosticHeaderBlock(display: displaySnap)
        try gpuiPerfExpect(fallbackBlock.contains("[GPUI & Display Custody Perf Telemetry]"), "fallback header missing")
        try gpuiPerfExpect(fallbackBlock.contains("MPDisplayMgr.init: count=1"), "fallback mpInit missing")
        try gpuiPerfExpect(fallbackBlock.contains("topologyEpoch=4"), "fallback epoch missing")
    }

    test("reset clears all counters, triggers, duration rings, and active session window") {
        let tracker = GpuiPerfTelemetryTracker()
        let displaySnap = DisplayPowerPerfSnapshot(topologyEpoch: 1)
        tracker.beginSessionWindow(displayBaseline: displaySnap)
        tracker.recordTrigger(source: .softKvm)
        tracker.recordDeferredNoWindow()
        tracker.recordPublish(durationMs: 2.5, emitted: true)

        tracker.reset()

        let snap = tracker.snapshot()
        try gpuiPerfExpectEqual(snap, GpuiPerfTelemetrySnapshot(), "snapshot should be completely zeroed after reset")
        try gpuiPerfExpectEqual(tracker.buildSessionDeltaLine(currentDisplay: displaySnap), nil, "session window should be cleared after reset")
    }

    print("GPUI Perf Telemetry tests: \(passed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
