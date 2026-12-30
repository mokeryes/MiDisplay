import Foundation

/// Source attribution for GPUI snapshot publish scheduling and execution.
public enum GpuiPublishTriggerSource: String, CaseIterable, Hashable, Sendable {
    case appState
    case audioMixer
    case peerLink
    case softKvm
    case clipboardSync
    case monitor
    case externalDisplay
    case command
    case windowPresent
    case force
    case capabilityCache
}

/// Low-overhead performance telemetry snapshot for GPUI snapshot publishing.
public struct GpuiPerfTelemetrySnapshot: Equatable, Sendable {
    public var publishCalls: Int
    public var publishEmitted: Int
    public var publishDeferredNoWindow: Int
    public var publishDurationP50Ms: Double
    public var publishDurationP95Ms: Double
    public var publishDurationMaxMs: Double
    public var publishTriggersBySource: [GpuiPublishTriggerSource: Int]

    public init(
        publishCalls: Int = 0,
        publishEmitted: Int = 0,
        publishDeferredNoWindow: Int = 0,
        publishDurationP50Ms: Double = 0.0,
        publishDurationP95Ms: Double = 0.0,
        publishDurationMaxMs: Double = 0.0,
        publishTriggersBySource: [GpuiPublishTriggerSource: Int] = [:]
    ) {
        self.publishCalls = publishCalls
        self.publishEmitted = publishEmitted
        self.publishDeferredNoWindow = publishDeferredNoWindow
        self.publishDurationP50Ms = publishDurationP50Ms
        self.publishDurationP95Ms = publishDurationP95Ms
        self.publishDurationMaxMs = publishDurationMaxMs
        self.publishTriggersBySource = publishTriggersBySource
    }

    /// Computes monotonic counter deltas and per-source trigger deltas since `baseline`.
    public func delta(
        since baseline: GpuiPerfTelemetrySnapshot,
        windowDurationStats: (p50: Double, p95: Double, max: Double)? = nil
    ) -> GpuiPerfTelemetrySnapshot {
        let dPublishCalls = max(0, publishCalls - baseline.publishCalls)
        let dPublishEmitted = max(0, publishEmitted - baseline.publishEmitted)
        let dPublishDeferred = max(0, publishDeferredNoWindow - baseline.publishDeferredNoWindow)

        var dTriggers: [GpuiPublishTriggerSource: Int] = [:]
        for (source, count) in publishTriggersBySource {
            let diff = max(0, count - (baseline.publishTriggersBySource[source] ?? 0))
            if diff > 0 {
                dTriggers[source] = diff
            }
        }

        let p50: Double
        let p95: Double
        let maxMs: Double
        if dPublishCalls == 0 {
            p50 = 0.0
            p95 = 0.0
            maxMs = 0.0
        } else if let stats = windowDurationStats {
            p50 = stats.p50
            p95 = stats.p95
            maxMs = stats.max
        } else {
            p50 = publishDurationP50Ms
            p95 = publishDurationP95Ms
            maxMs = publishDurationMaxMs
        }

        return GpuiPerfTelemetrySnapshot(
            publishCalls: dPublishCalls,
            publishEmitted: dPublishEmitted,
            publishDeferredNoWindow: dPublishDeferred,
            publishDurationP50Ms: p50,
            publishDurationP95Ms: p95,
            publishDurationMaxMs: maxMs,
            publishTriggersBySource: dTriggers
        )
    }
}

/// Thread-safe, bounded-memory GPUI snapshot publish & Soft KVM crossed-session perf telemetry tracker.
public final class GpuiPerfTelemetryTracker: @unchecked Sendable {
    private static let durationRingCapacity = 256
    private static let posixLocale = Locale(identifier: "en_US_POSIX")

    private struct DurationRing {
        var buffer: [Double] = Array(repeating: 0.0, count: GpuiPerfTelemetryTracker.durationRingCapacity)
        var writeIndex: Int = 0
        var count: Int = 0
        var maxMs: Double = 0.0

        mutating func record(_ durationMs: Double) {
            let clamped = (durationMs.isFinite && durationMs >= 0.0) ? durationMs : 0.0
            if clamped > maxMs {
                maxMs = clamped
            }
            buffer[writeIndex] = clamped
            writeIndex = (writeIndex + 1) % GpuiPerfTelemetryTracker.durationRingCapacity
            if count < GpuiPerfTelemetryTracker.durationRingCapacity {
                count += 1
            }
        }

        mutating func reset() {
            writeIndex = 0
            count = 0
            maxMs = 0.0
        }

        func copySamplesAndMax() -> (samples: [Double], maxMs: Double) {
            guard count > 0 else { return ([], 0.0) }
            var out: [Double] = []
            out.reserveCapacity(count)
            for idx in 0..<count {
                out.append(buffer[idx])
            }
            return (out, maxMs)
        }
    }

    private let lock = NSLock()
    private var publishCalls: Int = 0
    private var publishEmitted: Int = 0
    private var publishDeferredNoWindow: Int = 0
    private var publishTriggersBySource: [GpuiPublishTriggerSource: Int] = [:]
    private var cumulativeDurationRing = DurationRing()

    private var sessionActive: Bool = false
    private var sessionGpuiBaseline: GpuiPerfTelemetrySnapshot?
    private var sessionDisplayBaseline: DisplayPowerPerfSnapshot?
    private var sessionDurationRing = DurationRing()

    public init() {}

    public func recordTrigger(source: GpuiPublishTriggerSource) {
        lock.lock()
        publishTriggersBySource[source, default: 0] += 1
        lock.unlock()
    }

    public func recordDeferredNoWindow() {
        lock.lock()
        publishDeferredNoWindow += 1
        lock.unlock()
    }

    public func recordPublish(durationMs: Double, emitted: Bool) {
        lock.lock()
        publishCalls += 1
        if emitted {
            publishEmitted += 1
        }
        cumulativeDurationRing.record(durationMs)
        if sessionActive {
            sessionDurationRing.record(durationMs)
        }
        lock.unlock()
    }

    public func snapshot() -> GpuiPerfTelemetrySnapshot {
        lock.lock()
        let calls = publishCalls
        let emitted = publishEmitted
        let deferred = publishDeferredNoWindow
        let triggers = publishTriggersBySource
        let (samples, maxMs) = cumulativeDurationRing.copySamplesAndMax()
        lock.unlock()

        let stats = Self.computeStats(samples: samples, maxMs: maxMs)
        return GpuiPerfTelemetrySnapshot(
            publishCalls: calls,
            publishEmitted: emitted,
            publishDeferredNoWindow: deferred,
            publishDurationP50Ms: stats.p50,
            publishDurationP95Ms: stats.p95,
            publishDurationMaxMs: stats.max,
            publishTriggersBySource: triggers
        )
    }

    public func reset() {
        lock.lock()
        publishCalls = 0
        publishEmitted = 0
        publishDeferredNoWindow = 0
        publishTriggersBySource.removeAll(keepingCapacity: true)
        cumulativeDurationRing.reset()
        sessionActive = false
        sessionGpuiBaseline = nil
        sessionDisplayBaseline = nil
        sessionDurationRing.reset()
        lock.unlock()
    }

    public func beginSessionWindow(displayBaseline: DisplayPowerPerfSnapshot) {
        lock.lock()
        let baselineGpui = GpuiPerfTelemetrySnapshot(
            publishCalls: publishCalls,
            publishEmitted: publishEmitted,
            publishDeferredNoWindow: publishDeferredNoWindow,
            publishDurationP50Ms: 0.0,
            publishDurationP95Ms: 0.0,
            publishDurationMaxMs: 0.0,
            publishTriggersBySource: publishTriggersBySource
        )
        sessionGpuiBaseline = baselineGpui
        sessionDisplayBaseline = displayBaseline
        sessionDurationRing.reset()
        sessionActive = true
        lock.unlock()
    }

    public func buildSessionDeltaLine(currentDisplay: DisplayPowerPerfSnapshot) -> String? {
        lock.lock()
        guard sessionActive,
              let gpuiBaseline = sessionGpuiBaseline,
              let displayBaseline = sessionDisplayBaseline else {
            lock.unlock()
            return nil
        }
        let currentGpuiRaw = GpuiPerfTelemetrySnapshot(
            publishCalls: publishCalls,
            publishEmitted: publishEmitted,
            publishDeferredNoWindow: publishDeferredNoWindow,
            publishDurationP50Ms: 0.0,
            publishDurationP95Ms: 0.0,
            publishDurationMaxMs: 0.0,
            publishTriggersBySource: publishTriggersBySource
        )
        let (sessionSamples, sessionMaxMs) = sessionDurationRing.copySamplesAndMax()
        lock.unlock()

        let windowStats = Self.computeStats(samples: sessionSamples, maxMs: sessionMaxMs)
        let g = currentGpuiRaw.delta(since: gpuiBaseline, windowDurationStats: windowStats)
        let d = currentDisplay.delta(since: displayBaseline)

        let topSrc = Self.formatTopSources(g.publishTriggersBySource, limit: 3)
        let publishPart = "publish=\(g.publishCalls)(emit=\(g.publishEmitted),def=\(g.publishDeferredNoWindow),p50=\(Self.fmt1(g.publishDurationP50Ms))/p95=\(Self.fmt1(g.publishDurationP95Ms))/max=\(Self.fmt1(g.publishDurationMaxMs))ms)"
        let mpInitPart = "mpInit=\(d.mpDisplayMgrInitCount)(max=\(Self.fmt1(d.mpDisplayMgrInitMaxMs))ms)"
        let canRotPart = "canRot=\(d.canRotateCalls)(hit=\(d.canRotateCacheHits),hw=\(d.canRotateHwProbes),mainMax=\(Self.fmt2(d.canRotateMainThreadMaxMs))ms)"
        let modeEnumPart = "modeEnum=\(d.modeEnumCalls)(hit=\(d.modeEnumCacheHits),hw=\(d.modeEnumHwCalls),p95=\(Self.fmt1(d.modeEnumHwDurationP95Ms))ms)"

        return "[GPUI-PERF] \(publishPart) topSrc=\(topSrc) \(mpInitPart) \(canRotPart) \(modeEnumPart)"
    }

    public func formatDiagnosticHeaderBlock(display: DisplayPowerPerfSnapshot) -> String {
        let g = snapshot()
        let triggersDesc = Self.formatAllSources(g.publishTriggersBySource)
        let lines: [String] = [
            "[GPUI & Display Custody Perf Telemetry]",
            "  publish: calls=\(g.publishCalls), emitted=\(g.publishEmitted), deferredNoWindow=\(g.publishDeferredNoWindow), durationMs(p50=\(Self.fmt2(g.publishDurationP50Ms)), p95=\(Self.fmt2(g.publishDurationP95Ms)), max=\(Self.fmt2(g.publishDurationMaxMs)))",
            "  publishTriggersBySource: \(triggersDesc)",
            Self.formatCanRotateAndMpInitLine(display: display),
            Self.formatModeEnumLine(display: display),
        ]
        return lines.joined(separator: "\n")
    }

    public static func formatDisplayOnlyDiagnosticHeaderBlock(display: DisplayPowerPerfSnapshot) -> String {
        let lines: [String] = [
            "[GPUI & Display Custody Perf Telemetry]",
            "  publish: unavailable (non-GPUI host)",
            formatCanRotateAndMpInitLine(display: display),
            formatModeEnumLine(display: display),
        ]
        return lines.joined(separator: "\n")
    }

    private static func formatCanRotateAndMpInitLine(display d: DisplayPowerPerfSnapshot) -> String {
        "  canRotate: calls=\(d.canRotateCalls), cacheHits=\(d.canRotateCacheHits), hwProbes=\(d.canRotateHwProbes), mainThreadMaxMs=\(fmt2(d.canRotateMainThreadMaxMs)) | MPDisplayMgr.init: count=\(d.mpDisplayMgrInitCount), lastMs=\(fmt2(d.mpDisplayMgrInitLastMs)), maxMs=\(fmt2(d.mpDisplayMgrInitMaxMs))"
    }

    private static func formatModeEnumLine(display d: DisplayPowerPerfSnapshot) -> String {
        "  modeEnum: calls=\(d.modeEnumCalls), cacheHits=\(d.modeEnumCacheHits), hwCalls=\(d.modeEnumHwCalls), hwDurationMs(p50=\(fmt2(d.modeEnumHwDurationP50Ms)), p95=\(fmt2(d.modeEnumHwDurationP95Ms)), max=\(fmt2(d.modeEnumHwDurationMaxMs))), topologyEpoch=\(d.topologyEpoch)"
    }

    private static func formatTopSources(_ map: [GpuiPublishTriggerSource: Int], limit: Int) -> String {
        let sorted = map
            .filter { $0.value > 0 }
            .sorted { lhs, rhs in
                if lhs.value != rhs.value { return lhs.value > rhs.value }
                return lhs.key.rawValue < rhs.key.rawValue
            }
            .prefix(limit)
        if sorted.isEmpty { return "none" }
        return sorted.map { "\($0.key.rawValue):\($0.value)" }.joined(separator: ",")
    }

    private static func formatAllSources(_ map: [GpuiPublishTriggerSource: Int]) -> String {
        let sorted = map
            .filter { $0.value > 0 }
            .sorted { lhs, rhs in
                if lhs.value != rhs.value { return lhs.value > rhs.value }
                return lhs.key.rawValue < rhs.key.rawValue
            }
        if sorted.isEmpty { return "none" }
        return sorted.map { "\($0.key.rawValue)=\($0.value)" }.joined(separator: ", ")
    }

    private static func computeStats(samples: [Double], maxMs: Double) -> (p50: Double, p95: Double, max: Double) {
        guard !samples.isEmpty else { return (0.0, 0.0, 0.0) }
        let sorted = samples.sorted()
        let p50 = percentile(sorted: sorted, p: 0.50)
        let p95 = percentile(sorted: sorted, p: 0.95)
        let effectiveMax = max(maxMs, sorted.last ?? 0.0)
        return (p50, p95, effectiveMax)
    }

    private static func percentile(sorted: [Double], p: Double) -> Double {
        guard !sorted.isEmpty else { return 0.0 }
        let rank = Int(ceil(p * Double(sorted.count))) - 1
        let idx = min(max(rank, 0), sorted.count - 1)
        return sorted[idx]
    }

    private static func fmt1(_ value: Double) -> String {
        String(format: "%.1f", locale: posixLocale, value)
    }

    private static func fmt2(_ value: Double) -> String {
        String(format: "%.2f", locale: posixLocale, value)
    }
}
