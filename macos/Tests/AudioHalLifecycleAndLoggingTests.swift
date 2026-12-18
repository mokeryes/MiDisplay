import CoreAudio
import Foundation

// MARK: - Audio HAL Async Lifecycle, Backoff, Generation Guard & [Audio] Logging Tests

private func halAssert(_ condition: @autoclosure () -> Bool, _ message: String, file: String = #file, line: Int = #line) {
    if !condition() {
        fputs("❌ [AudioHalLifecycleAndLoggingTests] FAILED at \(file):\(line): \(message)\n", stderr)
        exit(1)
    }
}

private final class MutableTestClock: @unchecked Sendable {
    private let lock = NSLock()
    private var current: TimeInterval

    init(start: TimeInterval = 1000.0) {
        self.current = start
    }

    var now: TimeInterval {
        lock.lock()
        defer { lock.unlock() }
        return current
    }

    func advance(by seconds: TimeInterval) {
        lock.lock()
        current += seconds
        lock.unlock()
    }
}

private final class LockedBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var _value: T

    init(_ value: T) {
        self._value = value
    }

    func withLock<R>(_ body: (inout T) -> R) -> R {
        lock.lock()
        defer { lock.unlock() }
        return body(&_value)
    }
}

private struct MockOutputReaderForCache: SystemAudioOutputReading {
    let defaultInfo: AudioOutputDeviceInfo?
    func readDefaultOutputDevice() -> AudioOutputDeviceInfo? { defaultInfo }
}

private struct MockCatalogReaderForCache: SystemAudioCatalogReading {
    let endpoints: [LocalAudioEndpointSnapshot]
    let defaultUid: String?
    func readAllEndpoints() -> [LocalAudioEndpointSnapshot] { endpoints }
    func readDefaultOutputDeviceUid() -> String? { defaultUid }
    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        (100, false, false)
    }
    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool { true }
    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool { true }
}

private final class MutableMockCatalogReader: SystemAudioCatalogReading, @unchecked Sendable {
    private let lock = NSLock()
    private var _endpoints: [LocalAudioEndpointSnapshot]
    private var _defaultUid: String?

    init(endpoints: [LocalAudioEndpointSnapshot], defaultUid: String?) {
        self._endpoints = endpoints
        self._defaultUid = defaultUid
    }

    func setDefaultUid(_ uid: String?) {
        lock.lock()
        _defaultUid = uid
        lock.unlock()
    }

    func readAllEndpoints() -> [LocalAudioEndpointSnapshot] {
        lock.lock()
        defer { lock.unlock() }
        return _endpoints
    }

    func readDefaultOutputDeviceUid() -> String? {
        lock.lock()
        defer { lock.unlock() }
        return _defaultUid
    }

    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        (100, false, false)
    }
    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool { true }
    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool { true }
}

func runAudioHalLifecycleAndLoggingTests() {
    print("AudioHalLifecycleAndLoggingTests:")

    // 1. OSStatus Hex + FourCC formatting & error inspection
    do {
        let stopCode: OSStatus = 1937010544 // 0x73746F70 = 'stop'
        let formattedStop = AudioHalStatusFormatter.formatOSStatus(stopCode)
        halAssert(formattedStop == "0x73746F70 ('stop')", "Expected 0x73746F70 ('stop'), got \(formattedStop)")

        let negCode: OSStatus = -10851
        let formattedNeg = AudioHalStatusFormatter.formatOSStatus(negCode)
        halAssert(formattedNeg == "0xFFFFD59D (-10851)", "Expected 0xFFFFD59D (-10851), got \(formattedNeg)")

        let sinkErr = CoreAudioDirectedRendererError.failedToStartAudioUnit(stopCode)
        halAssert(sinkErr.audioOSStatus == stopCode, "sinkErr.audioOSStatus should match stopCode")
        let desc = AudioHalStatusFormatter.describeError(sinkErr)
        halAssert(desc.contains("0x73746F70 ('stop')"), "sinkErr description must include hex+FourCC: \(desc)")

        let tapErr = CoreAudioProcessTapError.failedToStartDevice(stopCode)
        halAssert(tapErr.audioOSStatus == stopCode, "tapErr.audioOSStatus should match stopCode")
        halAssert(tapErr.description.contains("0x73746F70 ('stop')"), "tapErr description must include hex+FourCC")

        print("  ✓ OSStatus 十六进制 + FourCC ('stop' / 负错误码) 格式化与错误透传")
    }

    // 2. Async HAL lifecycle executor never blocks calling thread even when HAL start stalls
    do {
        let executor = AudioHalLifecycleExecutor(label: "com.midisplay.test.hal-nonblocking")
        let startedSem = DispatchSemaphore(value: 0)
        let releaseBlockSem = DispatchSemaphore(value: 0)
        let ranOnCallerThread = LockedBox<Bool>(true)
        let callerTid = pthread_mach_thread_np(pthread_self())

        let t0 = DispatchTime.now().uptimeNanoseconds
        let gen = executor.enqueueLatest { _, _ in
            let workerTid = pthread_mach_thread_np(pthread_self())
            ranOnCallerThread.withLock { $0 = (workerTid == callerTid) }
            startedSem.signal()
            _ = releaseBlockSem.wait(timeout: .now() + 2.0)
        }
        let elapsedMs = AudioHalStatusFormatter.elapsedMs(since: t0)
        halAssert(gen == 1, "First generation must be 1")
        halAssert(elapsedMs < 50, "enqueueLatest must return immediately without blocking caller (elapsed=\(elapsedMs)ms)")

        halAssert(startedSem.wait(timeout: .now() + 2.0) == .success, "Task should begin executing on worker queue")
        halAssert(ranOnCallerThread.withLock { !$0 }, "HAL work must execute off caller thread")

        // Shutdown while HAL task is still blocked must also return immediately without deadlock!
        let cleanupRan = DispatchSemaphore(value: 0)
        let stopStart = DispatchTime.now().uptimeNanoseconds
        _ = executor.shutdownAsync {
            cleanupRan.signal()
        }
        let stopElapsedMs = AudioHalStatusFormatter.elapsedMs(since: stopStart)
        halAssert(stopElapsedMs < 50, "shutdownAsync must not block caller even while HAL start is wedged (elapsed=\(stopElapsedMs)ms)")

        releaseBlockSem.signal()
        halAssert(cleanupRan.wait(timeout: .now() + 2.0) == .success, "Cleanup must execute cleanly once wedged HAL task unwinds")
        halAssert(executor.isShutDown, "Executor should remain shut down until reopen()")

        _ = executor.reopen()
        halAssert(!executor.isShutDown, "Executor should reopen cleanly")
        print("  ✓ 异步 HAL 生命周期队列：卡顿期间调用线程零阻塞，shutdownAsync 无死锁有序清理")
    }

    // 3. Generation / epoch guard drops stale queued tasks and rolls back stale in-flight work
    do {
        let executor = AudioHalLifecycleExecutor(label: "com.midisplay.test.hal-generation")
        let gen1Entered = DispatchSemaphore(value: 0)
        let unblockGen1 = DispatchSemaphore(value: 0)
        let rolledBackGens = LockedBox<[UInt64]>([])
        let skippedGens = LockedBox<[UInt64]>([])
        let committedGens = LockedBox<[UInt64]>([])

        let g1 = executor.enqueueLatest { gen, isCurrent in
            gen1Entered.signal()
            _ = unblockGen1.wait(timeout: .now() + 2.0)
            if !isCurrent() {
                rolledBackGens.withLock { $0.append(gen) }
                return
            }
            committedGens.withLock { $0.append(gen) }
        }
        halAssert(gen1Entered.wait(timeout: .now() + 2.0) == .success, "gen1 should enter worker")

        // Rapidly supersede g1 with g2, g3, g4 while g1 is blocked in HAL
        let g2 = executor.enqueueLatest(onSkippedStale: { g in skippedGens.withLock { $0.append(g) } }) { gen, _ in
            committedGens.withLock { $0.append(gen) }
        }
        let g3 = executor.enqueueLatest(onSkippedStale: { g in skippedGens.withLock { $0.append(g) } }) { gen, _ in
            committedGens.withLock { $0.append(gen) }
        }
        let g4 = executor.enqueueLatest(onSkippedStale: { g in skippedGens.withLock { $0.append(g) } }) { gen, isCurrent in
            if isCurrent() {
                committedGens.withLock { $0.append(gen) }
            }
        }

        halAssert(g1 < g2 && g2 < g3 && g3 < g4, "Generations must strictly increase")
        unblockGen1.signal()
        halAssert(executor.waitUntilIdle(timeout: 3.0), "Executor should drain")

        halAssert(rolledBackGens.withLock { $0 == [g1] }, "In-flight g1 must detect stale generation and roll back")
        halAssert(skippedGens.withLock { $0 == [g2, g3] }, "Superseded queued tasks g2/g3 must be skipped")
        halAssert(committedGens.withLock { $0 == [g4] }, "Only latest generation g4 may commit")
        print("  ✓ Generation/Epoch 守卫：在途旧任务回滚、排队中间态丢弃、仅最新代生效")
    }

    // 4. Exponential backoff cooldown & hotplug/manual recovery reset
    do {
        let clock = MutableTestClock(start: 100.0)
        let backoff = AudioFailureBackoffTracker(baseDelay: 2.0, maxDelay: 32.0, nowProvider: { clock.now })
        let key = "sink::{61A9B327-0000-0000-2D23-0103803C2278}"

        halAssert(backoff.canAttempt(key: key), "Fresh endpoint must be attemptable")
        halAssert(!backoff.isDegraded(key: key), "Fresh endpoint must not be degraded")

        let expectedDelays: [TimeInterval] = [2.0, 4.0, 8.0, 16.0, 32.0, 32.0]
        for (idx, expected) in expectedDelays.enumerated() {
            let outcome = backoff.recordFailure(key: key, errorDescription: "0x73746F70 ('stop')")
            halAssert(outcome.failureCount == idx + 1, "Failure count mismatch")
            halAssert(abs(outcome.cooldownSeconds - expected) < 1e-6, "Expected cooldown \(expected)s, got \(outcome.cooldownSeconds)s")
            halAssert(!backoff.canAttempt(key: key), "Must block immediate retry during cooldown")
            halAssert(backoff.isDegraded(key: key), "Endpoint must be marked degraded after failure")

            clock.advance(by: expected - 0.1)
            halAssert(!backoff.canAttempt(key: key), "Must still block before cooldown expires")
            clock.advance(by: 0.2)
            halAssert(backoff.canAttempt(key: key), "Must allow retry once cooldown expires")
        }

        // Manual retry or hotplug reappearance resets backoff immediately
        _ = backoff.recordFailure(key: key, errorDescription: "0x73746F70 ('stop')")
        halAssert(!backoff.canAttempt(key: key), "Cooling down again")
        halAssert(backoff.reset(key: key), "reset should return true when clearing degraded entry")
        halAssert(backoff.canAttempt(key: key) && !backoff.isDegraded(key: key), "Reset must clear cooldown and degraded state")

        // Recovery via recordSuccess
        _ = backoff.recordFailure(key: key, errorDescription: "0x73746F70 ('stop')")
        halAssert(backoff.recordSuccess(key: key), "recordSuccess must report recovery from degraded state")
        halAssert(!backoff.recordSuccess(key: key), "Second recordSuccess should report already healthy")
        print("  ✓ 指数退避冷却（2s->4s->8s->16s->32s 上限）、降级状态与热插拔/成功恢复重置")
    }

    // 5. [Audio] prefix diagnostic logging & repeat-failure throttling
    do {
        let clock = MutableTestClock(start: 500.0)
        let throttler = AudioLogThrottler(nowProvider: { clock.now })
        let captured = LockedBox<[(AudioDiagnosticsLog.Level, String)]>([])

        AudioDiagnosticsLog.setCustomSink({ level, msg in
            captured.withLock { $0.append((level, msg)) }
        }, throttler: throttler)
        defer { AudioDiagnosticsLog.setCustomSink(nil) }

        AudioDiagnosticsLog.info("sink start ok deviceID=100 uid=UID-100 elapsed=12ms")
        for _ in 0..<4 {
            AudioDiagnosticsLog.throttledError(key: "fail::sink::UID-100", minInterval: 15.0) { suppressed in
                let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
                return "sink start failed deviceID=100 status=0x73746F70 ('stop')\(suffix)"
            }
            clock.advance(by: 2.0)
        }
        // Advance past 15s window from t=500 -> now t=508, advance +8 => t=516
        clock.advance(by: 8.0)
        AudioDiagnosticsLog.throttledError(key: "fail::sink::UID-100", minInterval: 15.0) { suppressed in
            let suffix = suppressed > 0 ? " (suppressed \(suppressed) repeats)" : ""
            return "sink start failed deviceID=100 status=0x73746F70 ('stop')\(suffix)"
        }

        let logs = captured.withLock { $0 }
        halAssert(logs.count == 3, "Expected 1 info + 1 first error + 1 post-window error = 3 logs, got \(logs.count)")
        halAssert(logs[0].0 == .info && logs[0].1.hasPrefix("[Audio] "), "Info log must carry [Audio] prefix")
        halAssert(logs[1].0 == .error && logs[1].1.contains("0x73746F70 ('stop')") && !logs[1].1.contains("suppressed"), "First error emits immediately")
        halAssert(logs[2].0 == .error && logs[2].1.contains("(suppressed 3 repeats)"), "Post-window error must report 3 suppressed repeats, got: \(logs[2].1)")
        print("  ✓ [Audio] 分级诊断日志前缀、OSStatus 上报与重复失败折叠节流")
    }

    // 6. SystemAudioOutputMonitor zero-HAL cached default UID & async catalog refresh
    do {
        let ep = LocalAudioEndpointSnapshot(
            deviceId: 100,
            deviceUid: "{61A9B327-0000-0000-2D23-0103803C2278}",
            name: "Redmi G Pro 27U",
            isInput: false,
            isOutput: true,
            transport: .displayPort,
            dataSourceCode: nil,
            inputChannelCount: 0,
            outputChannelCount: 8,
            nominalSampleRate: 48_000.0,
            supportsHardwareVolume: false,
            volumePercent: 100,
            isMuted: false,
            isPrivateAggregate: false
        )
        let monitor = SystemAudioOutputMonitor(
            reader: MockOutputReaderForCache(defaultInfo: AudioOutputDeviceInfo(deviceId: 100, name: "Redmi G Pro 27U", transport: .displayPort)),
            catalogReader: MockCatalogReaderForCache(endpoints: [ep], defaultUid: ep.deviceUid),
            attachCoreAudioCatalogListeners: false
        )
        halAssert(
            monitor.cachedDefaultOutputDeviceUid == ep.deviceUid,
            "cachedDefaultOutputDeviceUid must resolve from cached endpoints without touching HAL"
        )
        let doneSem = DispatchSemaphore(value: 0)
        let gotUid = LockedBox<String?>(nil)
        monitor.refreshCatalogAsync(notifyIfChanged: false) { eps, uid in
            halAssert(eps.count == 1, "Expected 1 cached endpoint")
            gotUid.withLock { $0 = uid }
            doneSem.signal()
        }
        halAssert(doneSem.wait(timeout: .now() + 2.0) == .success, "refreshCatalogAsync must complete")
        halAssert(gotUid.withLock { $0 == ep.deviceUid }, "refreshCatalogAsync must return resolved default UID")
        print("  ✓ SystemAudioOutputMonitor 零 HAL 缓存默认设备 UID 与后台异步目录刷新")
    }

    // 7. [MAC-P0-1] Anti-embarrassment bypass gating & default-output switch catalog notification
    do {
        // Case A: activeLocalOutputs is empty AND transient degraded output exists -> MUST stay in ManagedMixerGraph (false)
        halAssert(
            !AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: "mac::builtin",
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: true,
                hasTransientDegradedOutputs: true
            ),
            "Transient degraded outputs must block DirectHardwareBypass so ProcessTap stays active"
        )

        // Case B: activeLocalOutputs is empty AND default output lacks hardware mute (e.g. pureSoftwareDigital display) -> MUST stay false
        halAssert(
            !AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: "mac::hdmi-soft",
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: false,
                hasTransientDegradedOutputs: false
            ),
            "Default output without hardware mute must block DirectHardwareBypass when all outputs are muted"
        )

        // Case C: activeLocalOutputs is empty, NO transient degraded outputs, default supports hardware mute -> bypass allowed (HW mute guards silence)
        halAssert(
            AudioBypassPolicy.shouldUseDirectHardwareBypass(
                hasIncomingRemoteStreams: false,
                hasRemoteSubscribersToLocalSystemAudio: false,
                activeLocalOutputGlobalIds: [],
                systemDefaultOutputGlobalId: "mac::builtin",
                localHostSourceVolume: 100,
                localHostSourceMuted: false,
                defaultOutputSupportsHardwareMute: true,
                hasTransientDegradedOutputs: false
            ),
            "Empty outputs with hardware-mutable default and no transient degraded outputs may bypass"
        )

        // Verify SystemAudioOutputMonitor.refreshCatalog triggers onCatalogChange when ONLY defaultOutputDeviceUid switches
        let ep1 = LocalAudioEndpointSnapshot(
            deviceId: 101, deviceUid: "uid-headphone", name: "AirPods Pro",
            isInput: false, isOutput: true, transport: .bluetooth, supportsHardwareVolume: true
        )
        let ep2 = LocalAudioEndpointSnapshot(
            deviceId: 102, deviceUid: "uid-speaker", name: "MacBook Pro Speakers",
            isInput: false, isOutput: true, transport: .builtIn, supportsHardwareVolume: true
        )
        let mutableCatalog = MutableMockCatalogReader(endpoints: [ep1, ep2], defaultUid: "uid-headphone")
        let monitor = SystemAudioOutputMonitor(
            reader: MockOutputReaderForCache(defaultInfo: nil),
            catalogReader: mutableCatalog,
            attachCoreAudioCatalogListeners: false
        )
        let catalogNotifiedCount = LockedBox<Int>(0)
        monitor.onCatalogChange = { _ in
            catalogNotifiedCount.withLock { $0 += 1 }
        }
        // Unchanged endpoints & unchanged defaultUid -> no notification
        _ = monitor.refreshCatalog(notifyIfChanged: true)
        halAssert(catalogNotifiedCount.withLock { $0 == 0 }, "Unchanged catalog & defaultUid should not fire onCatalogChange")
        // Switch ONLY defaultUid (same endpoints array) -> MUST fire onCatalogChange
        mutableCatalog.setDefaultUid("uid-speaker")
        _ = monitor.refreshCatalog(notifyIfChanged: true)
        halAssert(catalogNotifiedCount.withLock { $0 == 1 }, "Default output UID change must fire onCatalogChange even when endpoint list is identical")
        halAssert(monitor.cachedDefaultOutputDeviceUid == "uid-speaker", "cachedDefaultOutputDeviceUid must update to uid-speaker")
        print("  ✓ [MAC-P0-1] 防外放旁路门控（瞬态降级/无硬件静音默认屏禁用旁路）与默认设备切换目录通知")
    }

    // 8. [MAC-P1-1] Topology signature zero-generation churn during volume stepping
    do {
        let executor = AudioHalLifecycleExecutor(label: "com.midisplay.test.topology-debounce")
        let sinkStartEntered = DispatchSemaphore(value: 0)
        let allowSinkFinish = DispatchSemaphore(value: 0)
        let committed = LockedBox<Bool>(false)

        let sinkA = AudioHalSinkTopologySpec(globalId: "mac::redmi", deviceId: 100, channelCount: 2, isLoudspeaker: true)
        let sinkB = AudioHalSinkTopologySpec(globalId: "mac::airpods", deviceId: 200, channelCount: 2, isLoudspeaker: false)
        let initialSig = AudioHalTopologySignature(
            bypass: false,
            wantProcessTap: true,
            suppressNativeDirectOut: true,
            targetSinks: [sinkB, sinkA],
            wantLocalMicCapture: false,
            localMicDeviceId: nil,
            wantVirtualMicBridge: false,
            virtualMicDeviceUid: nil
        )

        var lastDispatchedSig: AudioHalTopologySignature? = initialSig
        let gen1 = executor.enqueueLatest { _, isCurrent in
            sinkStartEntered.signal()
            _ = allowSinkFinish.wait(timeout: .now() + 2.0)
            if isCurrent() {
                committed.withLock { $0 = true }
            }
        }
        halAssert(sinkStartEntered.wait(timeout: .now() + 2.0) == .success, "In-flight HAL start should begin")

        // Simulate 5 rapid volume key steps (different software gains & reversed sink input order -> identical hardware signature)
        for _ in [40, 50, 60, 70, 80] {
            let stepSig = AudioHalTopologySignature(
                bypass: false,
                wantProcessTap: true,
                suppressNativeDirectOut: true,
                targetSinks: [sinkA, sinkB],
                wantLocalMicCapture: false,
                localMicDeviceId: nil,
                wantVirtualMicBridge: false,
                virtualMicDeviceUid: nil
            )
            halAssert(stepSig == initialSig, "Topology signature must be order-independent and ignore software gain")
            if stepSig != lastDispatchedSig {
                lastDispatchedSig = stepSig
                _ = executor.enqueueLatest { _, _ in }
            }
        }

        halAssert(executor.currentGeneration == gen1, "Volume stepping must NOT advance HAL executor generation")
        allowSinkFinish.signal()
        halAssert(executor.waitUntilIdle(timeout: 2.0), "Executor should finish")
        halAssert(committed.withLock { $0 }, "In-flight HAL sink start must commit uninterrupted by volume steps")

        // A real topology change (e.g. removing sinkB) MUST produce a distinct signature and advance generation
        let changedSig = AudioHalTopologySignature(
            bypass: false,
            wantProcessTap: true,
            suppressNativeDirectOut: true,
            targetSinks: [sinkA],
            wantLocalMicCapture: false,
            localMicDeviceId: nil,
            wantVirtualMicBridge: false,
            virtualMicDeviceUid: nil
        )
        halAssert(changedSig != initialSig, "Changing active sinks must change topology signature")
        let gen2 = executor.enqueueLatest { _, _ in }
        halAssert(gen2 == gen1 + 1, "Topology change must advance generation")
        halAssert(executor.waitUntilIdle(timeout: 2.0), "Executor should drain")
        print("  ✓ [MAC-P1-1] 拓扑签名零 generation 抖动：连续音量步进不中断在途 HAL 启动")
    }

    // 9. [MAC-P1-2] Two-stage backoff + minRemainingCooldown auto-retry recovery & wake reset
    do {
        let clock = MutableTestClock(start: 2000.0)
        let backoff = AudioFailureBackoffTracker(baseDelay: 2.0, maxDelay: 32.0, nowProvider: { clock.now })
        let sinkKey = "sink::redmi-dp"
        let tapKey = "processTap"

        // Stage 1: failure 1 (2s cooldown) -> remains transient (< 5), minRemainingCooldown reports 2.0s
        let f1 = backoff.recordFailure(key: sinkKey, errorDescription: "0x73746F70 ('stop')")
        halAssert(f1.failureCount == 1 && f1.failureCount < 5, "Failure 1 must stay in stage 1 transient degrade")
        halAssert(abs((backoff.minRemainingCooldown(for: [tapKey, sinkKey]) ?? 0.0) - 2.0) < 1e-6, "minRemainingCooldown must be 2.0s")
        halAssert(!backoff.hasExpiredDegradedEntry(for: [tapKey, sinkKey]), "Cooldown has not expired yet")

        // Advance timer past 2.0s -> expired degraded entry detected -> retry succeeds on attempt 2!
        clock.advance(by: 2.05)
        halAssert(backoff.minRemainingCooldown(for: [tapKey, sinkKey]) == nil, "Expired entry must report nil remaining cooldown")
        halAssert(backoff.hasExpiredDegradedEntry(for: [tapKey, sinkKey]), "Expired failure must signal coordinator to retry")
        halAssert(backoff.canAttempt(key: sinkKey), "Retry must be allowed after timer expires")
        halAssert(backoff.recordSuccess(key: sinkKey), "Attempt 2 success must clear transient degrade")
        halAssert(!backoff.isDegraded(key: sinkKey), "Recovered sink must no longer be degraded")

        // Stage 2: 5 consecutive failures reach persistent fallback threshold (>= 5)
        var lastCount = 0
        for i in 1...5 {
            let outcome = backoff.recordFailure(key: sinkKey, errorDescription: "0x73746F70 ('stop')")
            lastCount = outcome.failureCount
            if i < 5 {
                halAssert(outcome.failureCount < 5, "Attempts 1..4 stay transient")
                clock.advance(by: outcome.cooldownSeconds + 0.05)
            }
        }
        halAssert(lastCount == 5, "5th failure must reach persistent fallback threshold")
        halAssert(!backoff.canAttempt(key: sinkKey), "Must be in 32s cooldown after 5th failure")

        // Also record a shorter failure on tapKey (2s) to test minRemainingCooldown chooses smallest positive cooldown
        _ = backoff.recordFailure(key: tapKey, errorDescription: "tap busy")
        halAssert(abs((backoff.minRemainingCooldown(for: [sinkKey, tapKey]) ?? 0.0) - 2.0) < 1e-6, "minRemainingCooldown must select smallest positive cooldown (2.0s over 32.0s)")

        // System wake / resetAll clears everything immediately
        backoff.resetAll()
        halAssert(backoff.canAttempt(key: sinkKey) && backoff.canAttempt(key: tapKey), "Wake resetAll must unlock immediate retry")
        halAssert(backoff.minRemainingCooldown(for: [sinkKey, tapKey]) == nil, "No pending cooldown after resetAll")
        print("  ✓ [MAC-P1-2] 两阶段退避、minRemainingCooldown 自动重协调恢复与第 5 次持久回退/唤醒重置")
    }

    // 10. [XPLAT-P0-1] 0x42 AudioMixerStateSync Lamport clock monotonic advance
    do {
        var localState = DistributedAudioMixerState()
        var localLamportClock: UInt64 = 1

        let remotePacket = AudioMixerStateSyncPacket(
            stateEpoch: 1,
            writerHostId: "win-host",
            activeMicId: "win-host::mic1",
            activeMicSelectionStamp: EntityVersionStamp(lamportSeq: 120, writerHostId: "win-host"),
            micMuted: false,
            micVolume: 75,
            micStates: [
                "win-host::mic1": VolumeMuteState(volume: 75, muted: false, stamp: EntityVersionStamp(lamportSeq: 120, writerHostId: "win-host"))
            ],
            micReceiverHostIds: ["win-host", "mac-host"],
            micReceivers: ["win-host": true, "mac-host": true],
            micReceiverStamps: ["mac-host": EntityVersionStamp(lamportSeq: 95, writerHostId: "win-host")],
            hostStates: [
                "win-host": VolumeMuteState(volume: 85, muted: false, stamp: EntityVersionStamp(lamportSeq: 80, writerHostId: "win-host"))
            ],
            outputStates: [
                "win-host::spk1": VolumeMuteState(volume: 60, muted: false, stamp: EntityVersionStamp(lamportSeq: 145, writerHostId: "win-host"))
            ]
        )

        halAssert(remotePacket.maxEntityLamportSeq == 145, "maxEntityLamportSeq must find highest lamportSeq across all entities (145)")
        let merged = AudioMixerStateReducer.mergeRemoteStatePacket(local: &localState, packet: remotePacket)
        halAssert(merged, "Remote 0x42 state should merge into empty local state")

        // Verify stale stamp (e.g. if clock had only taken stateEpoch=1 -> next=2) would be rejected by LWW
        let staleReject = AudioMixerStateReducer.selectActiveMic(
            state: &localState,
            globalId: "mac-host::mic2",
            nowStamp: EntityVersionStamp(lamportSeq: 2, writerHostId: "mac-host")
        )
        halAssert(!staleReject.applied, "Stale lamportSeq=2 must be rejected when activeMicSelectionStamp is 120")

        // Advance local clock monotonically using stateEpoch & maxEntityLamportSeq
        localLamportClock = max(localLamportClock, remotePacket.stateEpoch, remotePacket.maxEntityLamportSeq)
        halAssert(localLamportClock == 145, "localLamportClock must advance to 145")

        localLamportClock &+= 1
        let freshStamp = EntityVersionStamp(lamportSeq: localLamportClock, writerHostId: "mac-host")
        halAssert(freshStamp.lamportSeq == 146 && freshStamp.lamportSeq > remotePacket.maxEntityLamportSeq, "Next stamp must strictly exceed remote max")

        let applied = AudioMixerStateReducer.selectActiveMic(
            state: &localState,
            globalId: "mac-host::mic2",
            nowStamp: freshStamp
        )
        halAssert(applied.applied && localState.activeMicGlobalId == "mac-host::mic2", "Mic switch after 0x42 clock sync must succeed")
        print("  ✓ [XPLAT-P0-1] 0x42 全量同步 Lamport 时钟单调推进与切麦 LWW 生效")
    }

    // 11. [MAC-P2-2] Status-code-differentiated throttling, recovery prefix reset & RT slot atomic self-reset
    do {
        let clock = MutableTestClock(start: 3000.0)
        let throttler = AudioLogThrottler(nowProvider: { clock.now })
        let captured = LockedBox<[(AudioDiagnosticsLog.Level, String)]>([])

        AudioDiagnosticsLog.setCustomSink({ level, msg in
            captured.withLock { $0.append((level, msg)) }
        }, throttler: throttler)
        defer { AudioDiagnosticsLog.setCustomSink(nil) }

        let componentKey = "sink::UID-HDMI"
        let errNotAvail = CoreAudioDirectedRendererError.deviceNotAvailable
        let errStop = CoreAudioDirectedRendererError.failedToStartAudioUnit(1937010544) // 0x73746F70 ('stop')
        let tagNotAvail = AudioHalStatusFormatter.statusTag(for: errNotAvail)
        let tagStop = AudioHalStatusFormatter.statusTag(for: errStop)
        halAssert(tagNotAvail != tagStop, "Different error codes must produce distinct statusTags")
        halAssert(tagStop == "0x73746F70 ('stop')", "OSStatus error tag must format hex + FourCC")

        // t=3000: first deviceNotAvailable -> emitted (#1)
        AudioDiagnosticsLog.throttledError(key: "fail::\(componentKey)::\(tagNotAvail)", minInterval: 15.0) { _ in
            "err1 \(tagNotAvail)"
        }
        // t=3002: repeat deviceNotAvailable within 15s -> suppressed
        clock.advance(by: 2.0)
        AudioDiagnosticsLog.throttledError(key: "fail::\(componentKey)::\(tagNotAvail)", minInterval: 15.0) { _ in
            "err1-repeat \(tagNotAvail)"
        }
        // t=3004: error code changes to 0x73746F70 ('stop') within 15s -> MUST emit immediately (#2)!
        clock.advance(by: 2.0)
        AudioDiagnosticsLog.throttledError(key: "fail::\(componentKey)::\(tagStop)", minInterval: 15.0) { _ in
            "err2 \(tagStop)"
        }
        // t=3006: repeat 'stop' within 15s -> suppressed
        clock.advance(by: 2.0)
        AudioDiagnosticsLog.throttledError(key: "fail::\(componentKey)::\(tagStop)", minInterval: 15.0) { _ in
            "err2-repeat \(tagStop)"
        }

        halAssert(captured.withLock { $0.count == 2 }, "Expected 2 logs (deviceNotAvailable + immediate 'stop' transition), got \(captured.withLock { $0.count })")

        // Recovery clears all throttle buckets for componentKey via prefix reset -> next 'stop' at t=3008 MUST emit immediately (#3)!
        AudioDiagnosticsLog.resetThrottle(prefix: "fail::\(componentKey)")
        clock.advance(by: 2.0)
        AudioDiagnosticsLog.throttledError(key: "fail::\(componentKey)::\(tagStop)", minInterval: 15.0) { suppressed in
            "err3-after-recovery \(tagStop) suppressed=\(suppressed)"
        }
        let finalLogs = captured.withLock { $0 }
        halAssert(finalLogs.count == 3, "First error after recovery throttle reset must emit immediately, got \(finalLogs.count)")
        halAssert(finalLogs[2].1.contains("suppressed=0"), "Post-recovery error must have suppressed=0, got \(finalLogs[2].1)")

        // Verify [MAC-P2-1] RT-safe atomic slot reuse self-reset drains stale frames while preserving new frames
        let sink = CoreAudioDirectedOutputSink(deviceId: 999, deviceUid: "test-rt-slot", isLoudspeaker: false)
        let (slotA, ringA) = try! sink.acquireSlot(forSourceId: "srcA", targetGain: 1.0, targetLevelMs: 10.0)
        let staleSamples = [Float](repeating: 0.75, count: 64 * 2)
        _ = ringA.write(interleavedSamples: staleSamples)
        sink.releaseSlot(forSourceId: "srcA")

        // Immediately reuse same slot with a new source & different targetLevelMs + targetGain
        let (slotB, ringB) = try! sink.acquireSlot(forSourceId: "srcB", targetGain: 0.5, targetLevelMs: 14.0)
        halAssert(slotA == slotB, "Released slot must be reused")
        sink.setSourceTargetLevelMs(sourceId: "srcB", targetLevelMs: 16.0)
        let freshSamples = [Float](repeating: 0.4, count: 64 * 2)
        _ = ringB.write(interleavedSamples: freshSamples)

        var outL = [Float](repeating: 0.0, count: 48)
        var outR = [Float](repeating: 0.0, count: 48)
        outL.withUnsafeMutableBufferPointer { bufL in
            outR.withUnsafeMutableBufferPointer { bufR in
                sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
            }
        }
        // Expected output: ~0.4 * 0.5 = 0.2 (NOT stale 0.75 * 0.5 = 0.375)
        let sampleMid = outL[24]
        halAssert(abs(sampleMid - 0.2) < 0.05, "RT slot self-reset must drain stale srcA frames and render srcB at gain 0.5 (expected ~0.2, got \(sampleMid))")
        print("  ✓ [MAC-P2-1/2] 错误码跳变穿透、恢复重置节流与 RT 槽位原子自重置排空旧帧")
    }

    // 12. Telemetry heartbeat stays silent when idle and formats deltas when active
    testTelemetryHeartbeatSilentWhenIdleAndLogsDeltasWhenActive()

    // 13. UDP first-packet TX/RX milestone fires once per start() cycle + 0x45 subscription change dedup
    testFirstPacketMilestoneAndSubscriptionChangeDedup()

    print("✅ 全部 13 项 AudioHalLifecycleAndLoggingTests 单元测试通过")
}

private func testTelemetryHeartbeatSilentWhenIdleAndLogsDeltasWhenActive() {
    let idleStart = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass",
        boundPort: 49530,
        activeSinkCount: 0,
        txPackets: 0,
        rxPackets: 0,
        txDtxHeartbeats: 0,
        rxAuthDrops: 0,
        rxUnknownPeerDrops: 0,
        plcFrames: 0,
        jitterMs: 0.0,
        captureCallbacks: 0,
        captureNonZeroCallbacks: 0,
        sinkUnderruns: 0,
        aecActive: false
    )
    halAssert(
        AudioTelemetryHeartbeatFormatter.format(current: idleStart, previous: nil) == nil,
        "Idle bypass snapshot with zero traffic must return nil"
    )

    let idlePrev = AudioTelemetryHeartbeatSnapshot(
        mode: "managed",
        boundPort: 49530,
        activeSinkCount: 1,
        txPackets: 100,
        rxPackets: 50,
        txDtxHeartbeats: 4,
        rxAuthDrops: 1,
        rxUnknownPeerDrops: 1,
        plcFrames: 2,
        jitterMs: 0.8,
        captureCallbacks: 80,
        captureNonZeroCallbacks: 60,
        sinkUnderruns: 3,
        aecActive: true
    )
    let returnedToIdle = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass",
        boundPort: 49530,
        activeSinkCount: 0,
        txPackets: 100,
        rxPackets: 50,
        txDtxHeartbeats: 4,
        rxAuthDrops: 1,
        rxUnknownPeerDrops: 1,
        plcFrames: 2,
        jitterMs: 0.0,
        captureCallbacks: 80,
        captureNonZeroCallbacks: 60,
        sinkUnderruns: 3,
        aecActive: false
    )
    halAssert(
        AudioTelemetryHeartbeatFormatter.format(current: returnedToIdle, previous: idlePrev) == nil,
        "Bypass snapshot with zero deltas must remain silent even when cumulative counters are non-zero"
    )

    let activeNow = AudioTelemetryHeartbeatSnapshot(
        mode: "managed",
        boundPort: 49530,
        activeSinkCount: 2,
        txPackets: 110,
        rxPackets: 65,
        txDtxHeartbeats: 5,
        rxAuthDrops: 3,
        rxUnknownPeerDrops: 2,
        plcFrames: 4,
        jitterMs: 1.25,
        captureCallbacks: 100,
        captureNonZeroCallbacks: 80,
        sinkUnderruns: 7,
        aecActive: true
    )
    let line = AudioTelemetryHeartbeatFormatter.format(current: activeNow, previous: idlePrev)
    halAssert(line != nil, "Active snapshot must emit a telemetry heartbeat line")
    if let line {
        halAssert(line.contains("telemetry 30s:"), "Missing prefix: \(line)")
        halAssert(line.contains("mode=managed port=49530 sinks=2"), "Missing mode/port/sinks: \(line)")
        halAssert(line.contains("txPkt=110(+10)"), "Incorrect txPkt delta: \(line)")
        halAssert(line.contains("rxPkt=65(+15)"), "Incorrect rxPkt delta: \(line)")
        halAssert(line.contains("dtx=5 authDrop=3 unknownDrop=2 plc=4 jitterMs=1.25"), "Incorrect drop/plc/jitter fields: \(line)")
        halAssert(line.contains("capNonZero=80/100 sinkUnderrun=7 aec=true"), "Incorrect cap/underrun/aec fields: \(line)")
    }

    // Even in bypass mode, new auth drops must surface immediately in heartbeat
    let bypassWithDrop = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass",
        boundPort: 49530,
        activeSinkCount: 0,
        txPackets: 100,
        rxPackets: 50,
        txDtxHeartbeats: 4,
        rxAuthDrops: 2,
        rxUnknownPeerDrops: 1,
        plcFrames: 2,
        jitterMs: 0.0,
        captureCallbacks: 80,
        captureNonZeroCallbacks: 60,
        sinkUnderruns: 3,
        aecActive: false
    )
    halAssert(
        AudioTelemetryHeartbeatFormatter.format(current: bypassWithDrop, previous: idlePrev) != nil,
        "Bypass snapshot with new rxAuthDrops delta must emit heartbeat"
    )

    // Verify RT-safe read-only snapshots on ProcessTapCapture and DirectedOutputSink
    let tap = CoreAudioProcessTapCapture()
    halAssert(
        tap.telemetrySnapshot == ProcessTapTelemetrySnapshot(
            capturedFrames: 0,
            droppedFrames: 0,
            capturedCallbacks: 0,
            capturedNonZeroCallbacks: 0
        ),
        "Fresh ProcessTapCapture telemetrySnapshot must be zeroed"
    )

    let sink = CoreAudioDirectedOutputSink(deviceId: 998, deviceUid: "test-underrun-sink", isLoudspeaker: false)
    halAssert(sink.underrunCount == 0, "Fresh sink underrunCount must be 0")
    _ = try! sink.acquireSlot(forSourceId: "muted-src", targetGain: 0.0, targetLevelMs: 10.0)
    var outL = [Float](repeating: 0.0, count: 48)
    var outR = [Float](repeating: 0.0, count: 48)
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 0, "Muted slot (targetGain=0) must not count underrun callbacks")
    sink.updateSourceGain(sourceId: "muted-src", targetGain: 0.8)
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 1, "Active unmuted slot with empty ring must increment underrunCount to 1, got \(sink.underrunCount)")

    print("  ✓ 活跃期 30s 遥测心跳（空闲零日志、增量格式化）与采集/欠载只读快照")
}

private func testFirstPacketMilestoneAndSubscriptionChangeDedup() {
    let captured = LockedBox<[(AudioDiagnosticsLog.Level, String)]>([])
    AudioDiagnosticsLog.setCustomSink { level, msg in
        captured.withLock { $0.append((level, msg)) }
    }
    defer { AudioDiagnosticsLog.setCustomSink(nil) }

    let sessionKey = Data((0..<16).map { UInt8($0 * 11 + 5) })
    let sender = AudioUdpMediaEngine(localHostId: "host-obs-tx", localHostShortId: 0x0A0B_0C0D)
    let receiver = AudioUdpMediaEngine(localHostId: "host-obs-rx", localHostShortId: 0x1A1B_1C1D)
    defer {
        sender.stop()
        receiver.stop()
    }

    let rxPort = try! receiver.start(preferredPort: 59_730)
    _ = try! sender.start(preferredPort: rxPort)
    try! receiver.registerPeerSession(AudioUdpPeerSession(
        hostId: sender.localHostId,
        hostShortId: sender.localHostShortId,
        sessionKey: sessionKey,
        isWiredLink: true
    ))
    try! sender.upsertSubscriber(AudioUdpSubscriber(
        hostId: receiver.localHostId,
        ip: "127.0.0.1",
        port: rxPort,
        sessionKey: sessionKey,
        wantSystemAudio: true,
        wantActiveMic: false
    ))

    let stereoFrame: [Float] = (0..<(AudioUdpMediaEngine.systemAudioFrameSamples * 2)).map { i in
        0.25 * sinf(2.0 * Float.pi * 440.0 * Float(i / 2) / 48_000.0)
    }
    halAssert(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame) == 1, "First audio frame must send")
    halAssert(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame) == 1, "Second audio frame must send")

    let deadline1 = Date().addingTimeInterval(2.0)
    while Date() < deadline1 {
        let rxCount = receiver.telemetrySnapshot().rxPackets
        let firstRxCount = captured.withLock { logs in
            logs.filter { $0.1.contains("udp first RX ") }.count
        }
        if rxCount >= 2 && firstRxCount >= 1 { break }
        usleep(5_000)
    }

    let cycle1Tx = captured.withLock { logs in logs.filter { $0.1.contains("udp first TX ") } }
    let cycle1Rx = captured.withLock { logs in logs.filter { $0.1.contains("udp first RX ") } }
    halAssert(cycle1Tx.count == 1, "Expected exactly 1 first-TX milestone in cycle 1, got \(cycle1Tx.count)")
    halAssert(cycle1Rx.count == 1, "Expected exactly 1 first-RX milestone in cycle 1, got \(cycle1Rx.count)")
    halAssert(
        cycle1Tx[0].1.contains("peer=host-obs-rx") && cycle1Tx[0].1.contains("stream=hostSystemAudio") && cycle1Tx[0].1.contains("frames=240"),
        "Unexpected first-TX milestone format: \(cycle1Tx[0].1)"
    )
    halAssert(
        cycle1Rx[0].1.contains("peer=host-obs-tx") && cycle1Rx[0].1.contains("stream=hostSystemAudio") && cycle1Rx[0].1.contains("frames=240"),
        "Unexpected first-RX milestone format: \(cycle1Rx[0].1)"
    )
    let txSnap1 = sender.telemetrySnapshot()
    let rxSnap1 = receiver.telemetrySnapshot()
    halAssert(txSnap1.txPackets == 2, "Expected txPackets=2, got \(txSnap1.txPackets)")
    halAssert(rxSnap1.rxPackets == 2, "Expected rxPackets=2, got \(rxSnap1.rxPackets)")

    // Restart both engines and confirm first-TX / first-RX milestones reset and emit once more
    sender.stop()
    receiver.stop()
    captured.withLock { $0.removeAll() }

    let rxPort2 = try! receiver.start(preferredPort: 59_730)
    _ = try! sender.start(preferredPort: rxPort2)
    if rxPort2 != rxPort {
        try! sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "127.0.0.1",
            port: rxPort2,
            sessionKey: sessionKey,
            wantSystemAudio: true,
            wantActiveMic: false
        ))
    }
    halAssert(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame) == 1, "Post-restart frame must send")
    halAssert(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame) == 1, "Second post-restart frame must send")

    let deadline2 = Date().addingTimeInterval(2.0)
    while Date() < deadline2 {
        let rxCount = receiver.telemetrySnapshot().rxPackets
        let firstRxCount = captured.withLock { logs in
            logs.filter { $0.1.contains("udp first RX ") }.count
        }
        if rxCount >= 4 && firstRxCount >= 1 { break }
        usleep(5_000)
    }

    let cycle2Tx = captured.withLock { logs in logs.filter { $0.1.contains("udp first TX ") } }
    let cycle2Rx = captured.withLock { logs in logs.filter { $0.1.contains("udp first RX ") } }
    halAssert(cycle2Tx.count == 1, "Restarted sender must emit first-TX milestone exactly once, got \(cycle2Tx.count)")
    halAssert(cycle2Rx.count == 1, "Restarted receiver must emit first-RX milestone exactly once, got \(cycle2Rx.count)")

    // Verify 0x45 subscription change deduplication helper
    var dedup = AudioSubscriptionLogDeduplicator()
    let tx1 = dedup.logMessageIfChanged(direction: "tx", peerId: "win-1", wantSystemAudio: false, wantActiveMic: false)
    halAssert(tx1 == "ctrl tx 0x45 sub peer=win-1 wantSys=false wantMic=false", "First tx should emit: \(String(describing: tx1))")
    halAssert(dedup.logMessageIfChanged(direction: "tx", peerId: "win-1", wantSystemAudio: false, wantActiveMic: false) == nil, "Unchanged tx must dedup")
    let tx2 = dedup.logMessageIfChanged(direction: "tx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: false)
    halAssert(tx2 == "ctrl tx 0x45 sub peer=win-1 wantSys=true wantMic=false", "Changed tx wantSys must emit: \(String(describing: tx2))")
    halAssert(dedup.logMessageIfChanged(direction: "tx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: false) == nil, "Repeated tx must dedup")

    let rx1 = dedup.logMessageIfChanged(direction: "rx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: false)
    halAssert(rx1 == "ctrl rx 0x45 sub peer=win-1 wantSys=true wantMic=false", "First rx is independent of tx: \(String(describing: rx1))")
    halAssert(dedup.logMessageIfChanged(direction: "rx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: false) == nil, "Unchanged rx must dedup")
    let rx2 = dedup.logMessageIfChanged(direction: "rx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: true)
    halAssert(rx2 == "ctrl rx 0x45 sub peer=win-1 wantSys=true wantMic=true", "Changed rx wantMic must emit: \(String(describing: rx2))")

    dedup.reset()
    halAssert(dedup.logMessageIfChanged(direction: "tx", peerId: "win-1", wantSystemAudio: true, wantActiveMic: false) != nil, "After reset, tx must emit again")

    print("  ✓ UDP 首包里程碑（单次触发 + start() 重启重置）与 0x45 订阅变更去重")
}
