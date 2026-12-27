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

    // 14. [RC-1] IPv6 Link-Local UDP target requires scope_id and logs throttled error
    testIPv6LinkLocalUdpTargetRequiresScopeAndLogsError()

    // 15. [RC-3] Smart display audio matching enforces strict physical attachment to this Mac
    testSmartDisplayMatchingStrictPhysicalAttachment()

    // 16. [RC-4] Input hardware mute VolumeScalar=0 fallback & input/output echoGuard isolation
    testInputHardwareMuteFallbackAndEchoIsolation()

    // 17. [P2 + H11] Active-gated underrun & DTX silence ASRC freeze
    testActiveGatedUnderrunAndDtxSilence()

    // 18. [Wave 10] Independent per-stream first-TX/RX mic logs, txMicPackets/rxMicPackets & telemetry formatting
    testWave10IndependentMicUdpTelemetryAndDefaultInputRead()
    testBluetoothHfpMicFormatPriorityAndLinearResampling()
    testBluetoothHfpZeroStallDetectorAndRearmPolicy()
    testPerDeviceHalExecutorIsolationDoesNotBlockHealthyDevice()
    testSameModelDualDisplayAudioDisambiguationAndSoftDisconnectSuppression()
    testHdmiMultiChannelPhysicalFormatStereoNegotiation()
    testProcessTapSuppressionPolicyAndTopologySignatureConsistency()
    testHdmiDpProactivePacked16BitPhysicalFormatNegotiation()
    testStereoLinearResamplerZeroAllocAccuracy()
    testDefaultInputTakeoverWalAndBluetoothTransitionGuard()
    testOneWayHardwareInputUnmuteAndEchoGuardNeverSwallowsObservedMute()

    print("✅ 全部 24 项 AudioHalLifecycleAndLoggingTests 单元测试通过")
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
    let (_, slotRing) = try! sink.acquireSlot(forSourceId: "muted-src", targetGain: 0.0, targetLevelMs: 10.0)
    var outL = [Float](repeating: 0.0, count: 48)
    var outR = [Float](repeating: 0.0, count: 48)
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 0, "Muted slot (targetGain=0) must not count underrun callbacks")
    sink.updateSourceGain(sourceId: "muted-src", targetGain: 0.8)
    // Active-gated underrun: unprimed empty ring must NOT count underrun before first audio frame arrives
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 0, "Unprimed active slot with empty ring must remain 0, got \(sink.underrunCount)")
    // Prime with 51 frames (3 frames cubic-Hermite priming + 48 frames rendered) -> 0 underruns,
    // then pull one empty callback -> genuine mid-stream underrun == 1
    _ = slotRing.write(interleavedSamples: [Float](repeating: 0.25, count: 51 * 2))
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 1, "Primed active slot encountering genuine mid-stream empty ring must increment underrunCount to 1, got \(sink.underrunCount)")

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

// MARK: - Wave 9 Deterministic Unit Tests (RC-1 / RC-3 / RC-4 / P2)

private func testIPv6LinkLocalUdpTargetRequiresScopeAndLogsError() {
    let captured = LockedBox<[(AudioDiagnosticsLog.Level, String)]>([])
    AudioDiagnosticsLog.resetThrottle(prefix: "udp::tx::")
    AudioDiagnosticsLog.setCustomSink { level, msg in
        captured.withLock { $0.append((level, msg)) }
    }
    defer {
        AudioDiagnosticsLog.setCustomSink(nil)
        AudioDiagnosticsLog.resetThrottle(prefix: "udp::tx::")
    }

    let sessionKey = Data((0..<16).map { UInt8($0 * 7 + 3) })
    let sender = AudioUdpMediaEngine(localHostId: "host-v6-tx", localHostShortId: 0x2233_4455)
    let receiver = AudioUdpMediaEngine(localHostId: "host-v6-rx", localHostShortId: 0x6677_8899)
    defer {
        sender.stop()
        receiver.stop()
    }

    let rxPort = try! receiver.start(preferredPort: 59_760)
    _ = try! sender.start(preferredPort: rxPort)
    try! receiver.registerPeerSession(AudioUdpPeerSession(
        hostId: sender.localHostId,
        hostShortId: sender.localHostShortId,
        sessionKey: sessionKey,
        isWiredLink: true
    ))

    let stereoFrame: [Float] = (0..<(AudioUdpMediaEngine.systemAudioFrameSamples * 2)).map { i in
        0.3 * sinf(2.0 * Float.pi * 440.0 * Float(i / 2) / 48_000.0)
    }

    // 1. Bare fe80:: without %scope must be rejected and increment txSendErrors + log throttled warning
    try! sender.upsertSubscriber(AudioUdpSubscriber(
        hostId: receiver.localHostId,
        ip: "fe80::55db:c740:12e1:bf15",
        port: rxPort,
        sessionKey: sessionKey,
        wantSystemAudio: true,
        wantActiveMic: false
    ))
    let sentNoScope = sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame)
    halAssert(sentNoScope == 0, "Bare fe80:: without scope_id must be rejected, got sent=\(sentNoScope)")
    halAssert(sender.txSendErrors == 1, "txSendErrors must increment to 1 for missing scope, got \(sender.txSendErrors)")
    halAssert(sender.metricsSnapshot().txSendErrors == 1, "metricsSnapshot().txSendErrors must match 1")
    let hasMissingScopeWarn = captured.withLock { logs in
        logs.contains { $0.0 == .warning && $0.1.contains("without scope_id") }
    }
    halAssert(hasMissingScopeWarn, "Expected throttled warn for missing IPv6 link-local scope_id")

    // 2. Non-existent interface scope name must also be rejected and increment txSendErrors
    try! sender.upsertSubscriber(AudioUdpSubscriber(
        hostId: receiver.localHostId,
        ip: "fe80::55db:c740:12e1:bf15%nonexistent_iface_w9",
        port: rxPort,
        sessionKey: sessionKey,
        wantSystemAudio: true,
        wantActiveMic: false
    ))
    let sentBadScope = sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame)
    halAssert(sentBadScope == 0, "Unknown scope interface must be rejected, got sent=\(sentBadScope)")
    halAssert(sender.txSendErrors == 2, "txSendErrors must increment to 2 for unknown scope, got \(sender.txSendErrors)")
    let hasInvalidScopeWarn = captured.withLock { logs in
        logs.contains { $0.0 == .warning && $0.1.contains("unknown IPv6 scope interface") }
    }
    halAssert(hasInvalidScopeWarn, "Expected throttled warn for unknown IPv6 scope interface")

    // 3. Valid scoped IPv6 loopback (fe80::1%lo0) or IPv4 loopback must succeed and deliver cleanly
    let lo0Index = Darwin.if_nametoindex("lo0")
    if lo0Index != 0 {
        try! sender.upsertSubscriber(AudioUdpSubscriber(
            hostId: receiver.localHostId,
            ip: "fe80::1%lo0",
            port: rxPort,
            sessionKey: sessionKey,
            wantSystemAudio: true,
            wantActiveMic: false
        ))
        let sentScoped = sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame)
        halAssert(sentScoped == 1, "Scoped fe80::1%lo0 must send cleanly, got \(sentScoped)")
        halAssert(sender.txSendErrors == 2, "Scoped fe80::1%lo0 must not increment txSendErrors")
    }

    try! sender.upsertSubscriber(AudioUdpSubscriber(
        hostId: receiver.localHostId,
        ip: "127.0.0.1",
        port: rxPort,
        sessionKey: sessionKey,
        wantSystemAudio: true,
        wantActiveMic: false
    ))
    let sentV4 = sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame)
    halAssert(sentV4 == 1, "IPv4 loopback target must send cleanly, got \(sentV4)")

    let deadline = Date().addingTimeInterval(2.0)
    while Date() < deadline {
        if receiver.telemetrySnapshot().rxPackets >= 1 { break }
        usleep(5_000)
    }
    halAssert(receiver.telemetrySnapshot().rxPackets >= 1, "Receiver must decode loopback UDP audio frame")

    print("  ✓ [RC-1] IPv6 Link-Local 缺失 scope 强制拒发、错误计数/节流告警与合法目标收发闭环")
}

private func testSmartDisplayMatchingStrictPhysicalAttachment() {
    let portraitId = UUID()
    let landscapeId = UUID()

    let hdmiEndpoint = LocalAudioEndpointSnapshot(
        deviceId: 101,
        deviceUid: "61A9B327-0000-0000-2D23-0103803C2278",
        name: "Mi Monitor",
        isInput: false,
        isOutput: true,
        transport: .hdmi,
        outputChannelCount: 2,
        supportsHardwareVolume: false
    )

    // Case 1: Dual Redmi 27U — [1] 竖屏 unplugged+online (on Windows), [2] 横屏 linkedDisplay=2+online (on Mac)
    let offHostPortrait = SmartDisplayAudioCandidate(
        id: portraitId,
        displayName: "竖屏",
        linkedDisplayId: nil,
        linkedDisplayName: nil,
        linkedVendorId: 0x61A9,
        linkedModelId: 0x27B3,
        isAutoSoftDisconnected: false,
        online: true,
        hasKnownVolume: true
    )
    let localLandscape = SmartDisplayAudioCandidate(
        id: landscapeId,
        displayName: "横屏",
        linkedDisplayId: 2,
        linkedDisplayName: "Mi Monitor",
        linkedVendorId: 0x61A9,
        linkedModelId: 0x27B3,
        isAutoSoftDisconnected: false,
        online: true,
        hasKnownVolume: true
    )

    let matched = DisplayAudioControllerMatcher.matchSmartDisplay(
        for: hdmiEndpoint,
        candidates: [offHostPortrait, localLandscape]
    )
    halAssert(matched?.id == landscapeId, "Must strictly bind physically attached [2] 横屏, got \(String(describing: matched?.displayName))")

    // Case 2: Excluding already-bound [2] 横屏 must return nil (never fall back to unplugged [1] 竖屏)
    let secondMatch = DisplayAudioControllerMatcher.matchSmartDisplay(
        for: hdmiEndpoint,
        candidates: [offHostPortrait, localLandscape],
        excluding: [landscapeId]
    )
    halAssert(secondMatch == nil, "Must not fall back to unplugged [1] 竖屏 when [2] is already bound")

    // Case 3: Both unplugged -> must return nil
    let unpluggedLandscape = SmartDisplayAudioCandidate(
        id: landscapeId,
        displayName: "横屏",
        linkedDisplayId: nil,
        linkedVendorId: 0x61A9,
        linkedModelId: 0x27B3,
        isAutoSoftDisconnected: false,
        online: true,
        hasKnownVolume: true
    )
    let noneMatched = DisplayAudioControllerMatcher.matchSmartDisplay(
        for: hdmiEndpoint,
        candidates: [offHostPortrait, unpluggedLandscape]
    )
    halAssert(noneMatched == nil, "When all smart monitors are unplugged, matchSmartDisplay must return nil")

    // Case 4: Auto-soft-disconnected monitor must be excluded
    let softDisconnectedLandscape = SmartDisplayAudioCandidate(
        id: landscapeId,
        displayName: "横屏",
        linkedDisplayId: 2,
        linkedDisplayName: "Mi Monitor",
        linkedVendorId: 0x61A9,
        linkedModelId: 0x27B3,
        isAutoSoftDisconnected: true,
        online: true,
        hasKnownVolume: true
    )
    let softDiscMatch = DisplayAudioControllerMatcher.matchSmartDisplay(
        for: hdmiEndpoint,
        candidates: [offHostPortrait, softDisconnectedLandscape]
    )
    halAssert(softDiscMatch == nil, "Auto-soft-disconnected smart monitor must not be matched")

    print("  ✓ [RC-3] 双同型号智能屏严格物理归属过滤与 EDID 匹配（严禁回退他机/软断屏）")
}

private final class MockInputHardwareCatalogReader: SystemAudioCatalogReading, @unchecked Sendable {
    private let lock = NSLock()
    private var endpoints: [LocalAudioEndpointSnapshot]
    private var _writtenInputVolumes: [(AudioDeviceID, Int)] = []
    private var _writtenInputMutes: [(AudioDeviceID, Bool)] = []
    private var _writtenDefaultInputIds: [AudioDeviceID] = []
    private var _writtenOutputVolumes: [(AudioDeviceID, Int)] = []
    private let allowNativeInputMute: Bool

    init(endpoints: [LocalAudioEndpointSnapshot], allowNativeInputMute: Bool = false) {
        self.endpoints = endpoints
        self.allowNativeInputMute = allowNativeInputMute
    }

    var writtenInputVolumes: [(AudioDeviceID, Int)] {
        lock.lock(); defer { lock.unlock() }
        return _writtenInputVolumes
    }

    var writtenInputMutes: [(AudioDeviceID, Bool)] {
        lock.lock(); defer { lock.unlock() }
        return _writtenInputMutes
    }

    var writtenDefaultInputIds: [AudioDeviceID] {
        lock.lock(); defer { lock.unlock() }
        return _writtenDefaultInputIds
    }

    func readAllEndpoints() -> [LocalAudioEndpointSnapshot] {
        lock.lock(); defer { lock.unlock() }
        return endpoints
    }

    func readDefaultOutputDeviceUid() -> String? {
        endpoints.first(where: \.isOutput)?.deviceUid
    }

    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        (80, false, true)
    }

    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        lock.lock()
        _writtenOutputVolumes.append((deviceId, volumePercent))
        lock.unlock()
        return true
    }

    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        true
    }

    func readInputEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool, supportsHardwareMute: Bool) {
        (75, false, true, allowNativeInputMute)
    }

    func writeHardwareInputVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool {
        lock.lock()
        _writtenInputVolumes.append((deviceId, volumePercent))
        lock.unlock()
        return true
    }

    func writeHardwareInputMute(deviceId: AudioDeviceID, muted: Bool) -> Bool {
        lock.lock()
        _writtenInputMutes.append((deviceId, muted))
        lock.unlock()
        return allowNativeInputMute
    }

    func writeDefaultInputDevice(deviceId: AudioDeviceID) -> Bool {
        lock.lock()
        _writtenDefaultInputIds.append(deviceId)
        lock.unlock()
        return true
    }
}

private func testInputHardwareMuteFallbackAndEchoIsolation() {
    let builtInMic = LocalAudioEndpointSnapshot(
        deviceId: 501,
        deviceUid: "BuiltInMicrophoneDevice",
        name: "MacBook Pro Microphone",
        isInput: true,
        isOutput: false,
        transport: .builtIn,
        inputChannelCount: 1,
        outputChannelCount: 0,
        channelCount: 1,
        supportsHardwareInputVolume: true,
        supportsHardwareInputMute: false,
        inputVolumePercent: 78,
        isInputMuted: false
    )
    let btHeadset = LocalAudioEndpointSnapshot(
        deviceId: 502,
        deviceUid: "BT-AirPods-Shared-UID",
        name: "AirPods Pro",
        isInput: true,
        isOutput: true,
        transport: .bluetooth,
        inputChannelCount: 1,
        outputChannelCount: 2,
        channelCount: 2,
        supportsHardwareVolume: true,
        volumePercent: 60,
        isMuted: false,
        supportsHardwareInputVolume: true,
        supportsHardwareInputMute: false,
        inputVolumePercent: 80,
        isInputMuted: false
    )

    let catalogReader = MockInputHardwareCatalogReader(
        endpoints: [builtInMic, btHeadset],
        allowNativeInputMute: false
    )
    let outputReader = MockOutputReaderForCache(
        defaultInfo: AudioOutputDeviceInfo(deviceId: 502, name: "AirPods Pro", transport: .bluetooth)
    )
    let monitor = SystemAudioOutputMonitor(
        reader: outputReader,
        catalogReader: catalogReader,
        attachCoreAudioCatalogListeners: false
    )

    let externalInputEvents = LockedBox<[(String, Int, Bool)]>([])
    let externalOutputEvents = LockedBox<[(String, Int, Bool)]>([])
    monitor.onExternalHardwareInputVolumeChange = { uid, vol, muted in
        externalInputEvents.withLock { $0.append((uid, vol, muted)) }
    }
    monitor.onExternalHardwareVolumeChange = { uid, vol, muted in
        externalOutputEvents.withLock { $0.append((uid, vol, muted)) }
    }

    // 1. Default input switch calls writeDefaultInputDevice
    halAssert(monitor.setDefaultInputDevice(deviceUid: builtInMic.deviceUid), "setDefaultInputDevice must succeed")
    halAssert(catalogReader.writtenDefaultInputIds == [501], "Expected default input write to deviceId 501")

    // 2. Built-in mic without kAudioDevicePropertyMute: mute falls back to VolumeScalar=0
    halAssert(
        monitor.setHardwareInputMute(deviceUid: builtInMic.deviceUid, muted: true, restoreVolumePercent: 78, nowMs: 1_000),
        "Fallback input mute must succeed via VolumeScalar=0"
    )
    halAssert(catalogReader.writtenInputVolumes.last?.0 == 501 && catalogReader.writtenInputVolumes.last?.1 == 0,
              "Fallback mute must write input volume 0")

    // Self-write echo within 250ms must be suppressed
    let suppressedImmediate = !monitor.handleObservedHardwareInputVolumeChange(
        deviceUid: builtInMic.deviceUid,
        observedVolumePercent: 0,
        observedMuted: false,
        nowMs: 1_080
    )
    halAssert(suppressedImmediate, "Echo notification (vol=0, muted=false) within 250ms must be suppressed")

    // Delayed (vol=0, muted=false) while still in simulated mute must NOT clobber user micVolume
    let suppressedDelayed = !monitor.handleObservedHardwareInputVolumeChange(
        deviceUid: builtInMic.deviceUid,
        observedVolumePercent: 0,
        observedMuted: false,
        nowMs: 1_500
    )
    halAssert(suppressedDelayed, "Delayed (vol=0, muted=false) during simulated mute must stay suppressed")

    // 3. Unmute restores VolumeScalar=78 and suppresses its own echo within 250ms
    halAssert(
        monitor.setHardwareInputMute(deviceUid: builtInMic.deviceUid, muted: false, restoreVolumePercent: 78, nowMs: 2_000),
        "Fallback input unmute must succeed by restoring VolumeScalar=78"
    )
    halAssert(catalogReader.writtenInputVolumes.last?.0 == 501 && catalogReader.writtenInputVolumes.last?.1 == 78,
              "Fallback unmute must restore input volume 78")
    let suppressedRestore = !monitor.handleObservedHardwareInputVolumeChange(
        deviceUid: builtInMic.deviceUid,
        observedVolumePercent: 78,
        observedMuted: false,
        nowMs: 2_050
    )
    halAssert(suppressedRestore, "Restore echo (vol=78, muted=false) within 250ms must be suppressed")

    // Genuine external input change after window expires must fire callback
    let reportedExternal = monitor.handleObservedHardwareInputVolumeChange(
        deviceUid: builtInMic.deviceUid,
        observedVolumePercent: 64,
        observedMuted: false,
        nowMs: 2_400
    )
    halAssert(reportedExternal, "External input volume change after 250ms must be reported")
    halAssert(externalInputEvents.withLock { $0.count == 1 && $0[0].1 == 64 }, "Expected external input event vol=64")

    // 4. Same-UID output echoGuard vs inputEchoGuard strict isolation (Bluetooth headset)
    halAssert(monitor.setHardwareVolume(deviceUid: btHeadset.deviceUid, volumePercent: 65, nowMs: 3_000),
              "Output hardware volume write must succeed")
    // Output echo is suppressed
    halAssert(
        !monitor.handleObservedHardwareVolumeChange(deviceUid: btHeadset.deviceUid, observedVolumePercent: 65, observedMuted: false, nowMs: 3_040),
        "Output echo on shared UID must be suppressed by echoGuard"
    )
    // Input external event at exact same timestamp & volume on same UID must NOT be suppressed by output echoGuard!
    halAssert(
        monitor.handleObservedHardwareInputVolumeChange(deviceUid: btHeadset.deviceUid, observedVolumePercent: 65, observedMuted: false, nowMs: 3_040),
        "Input notification on same UID must NOT be suppressed by output echoGuard"
    )
    // Conversely, input self-write must NOT suppress output external notification on same UID
    halAssert(monitor.setHardwareInputVolume(deviceUid: btHeadset.deviceUid, volumePercent: 50, nowMs: 4_000),
              "Input hardware volume write must succeed")
    halAssert(
        !monitor.handleObservedHardwareInputVolumeChange(deviceUid: btHeadset.deviceUid, observedVolumePercent: 50, observedMuted: false, nowMs: 4_040),
        "Input echo on shared UID must be suppressed by inputEchoGuard"
    )
    halAssert(
        monitor.handleObservedHardwareVolumeChange(deviceUid: btHeadset.deviceUid, observedVolumePercent: 50, observedMuted: false, nowMs: 4_040),
        "Output notification on same UID must NOT be suppressed by inputEchoGuard"
    )
    halAssert(externalOutputEvents.withLock { $0.count == 1 && $0[0].1 == 50 }, "Expected external output event vol=50")

    print("  ✓ [RC-4] 无 Mute 内置麦 VolumeScalar=0 静音/恢复兜底与同 UID 输入/输出 EchoGuard 严格隔离")
}

private func testActiveGatedUnderrunAndDtxSilence() {
    // Part A: PiAsrcResampler active-gated underrun & PI freeze before prime
    let ring = LockFreeAudioRingBuffer(requestedFrameCapacity: 2048, channels: 2, sampleRate: 48_000.0)
    let asrc = PiAsrcResampler(channels: 2, sampleRate: 48_000.0, targetLevelMs: 10.0)
    var outStereo = [Float](repeating: 0.0, count: 48 * 2)

    for _ in 0..<100 {
        outStereo.withUnsafeMutableBufferPointer { buf in
            asrc.process(from: ring, into: buf.baseAddress!, outputFrameCount: 48, freezeIntegrator: false)
        }
    }
    halAssert(!asrc.isPrimed, "Unfed ASRC must remain isPrimed == false")
    halAssert(asrc.underrunCount == 0, "Unprimed empty ring must produce 0 underruns, got \(asrc.underrunCount)")
    halAssert(asrc.currentRatio == 1.0, "Unprimed empty ring must keep PI ratio frozen at 1.0, got \(asrc.currentRatio)")

    // Feed 51 frames (3 cubic-Hermite prime + 48 rendered) and consume -> primed, 0 underruns
    _ = ring.write(interleavedSamples: [Float](repeating: 0.3, count: 51 * 2))
    outStereo.withUnsafeMutableBufferPointer { buf in
        asrc.process(from: ring, into: buf.baseAddress!, outputFrameCount: 48, freezeIntegrator: false)
    }
    halAssert(asrc.isPrimed, "ASRC must be primed after receiving first audio frame")
    halAssert(asrc.underrunCount == 0, "Normal consumption must have 0 underruns, got \(asrc.underrunCount)")

    // Pull on now-empty ring with freezeIntegrator=false -> genuine mid-stream underrun == 1
    outStereo.withUnsafeMutableBufferPointer { buf in
        asrc.process(from: ring, into: buf.baseAddress!, outputFrameCount: 48, freezeIntegrator: false)
    }
    halAssert(asrc.underrunCount == 1, "Genuine mid-stream empty ring must count 1 underrun, got \(asrc.underrunCount)")

    // Pull with freezeIntegrator=true (DTX) -> underrunCount must NOT increase
    outStereo.withUnsafeMutableBufferPointer { buf in
        asrc.process(from: ring, into: buf.baseAddress!, outputFrameCount: 48, freezeIntegrator: true)
    }
    halAssert(asrc.underrunCount == 1, "DTX freezeIntegrator=true must not increment underrunCount, got \(asrc.underrunCount)")

    // Part B: CoreAudioDirectedOutputSink active-gated underrun & DTX sleep/wakeup
    let sink = CoreAudioDirectedOutputSink(deviceId: 997, deviceUid: "test-dtx-sink", isLoudspeaker: false)
    let (_, sinkRing) = try! sink.acquireSlot(forSourceId: "peer-win", targetGain: 0.9, targetLevelMs: 10.0)
    var outL = [Float](repeating: 0.0, count: 48)
    var outR = [Float](repeating: 0.0, count: 48)

    // Unprimed empty slot -> 0 underruns over 20 callbacks
    for _ in 0..<20 {
        outL.withUnsafeMutableBufferPointer { bufL in
            outR.withUnsafeMutableBufferPointer { bufR in
                sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
            }
        }
    }
    halAssert(sink.underrunCount == 0, "Unprimed sink slot must have 0 underruns, got \(sink.underrunCount)")

    // Feed 51 frames (3 prime + 48 rendered) -> render 48 frames (primed, 0 underruns) -> render 48 empty (genuine underrun == 1)
    _ = sinkRing.write(interleavedSamples: [Float](repeating: 0.5, count: 51 * 2))
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 1, "Genuine mid-stream underrun on primed sink must equal 1, got \(sink.underrunCount)")

    // DTX sleeping with empty ring -> 50 callbacks must produce 0 additional underruns
    sink.setSourceDtxSleeping(sourceId: "peer-win", sleeping: true)
    for _ in 0..<50 {
        outL.withUnsafeMutableBufferPointer { bufL in
            outR.withUnsafeMutableBufferPointer { bufR in
                sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
            }
        }
    }
    halAssert(sink.underrunCount == 1, "DTX sleeping slot with empty ring must keep underrunCount at 1, got \(sink.underrunCount)")

    // Wake up: write frame FIRST then clear dtxSleeping -> zero wakeup underrun
    _ = sinkRing.write(interleavedSamples: [Float](repeating: 0.4, count: 48 * 2))
    sink.setSourceDtxSleeping(sourceId: "peer-win", sleeping: false)
    outL.withUnsafeMutableBufferPointer { bufL in
        outR.withUnsafeMutableBufferPointer { bufR in
            sink.renderFramesForTesting(left: bufL.baseAddress!, right: bufR.baseAddress!, frameCount: 48, outputChannels: 2)
        }
    }
    halAssert(sink.underrunCount == 1, "DTX wakeup after frame written must produce 0 wakeup underruns, got \(sink.underrunCount)")

    print("  ✓ [P2 + H11] 活跃门控欠载（未 primed=0 / PI 冻结 1.0 / 真断流=1 / DTX 休眠与唤醒=0）")
}

private final class MockDefaultInputCatalogReader: SystemAudioCatalogReading, @unchecked Sendable {
    let endpoints: [LocalAudioEndpointSnapshot]
    let defaultInputUid: String?
    init(endpoints: [LocalAudioEndpointSnapshot], defaultInputUid: String?) {
        self.endpoints = endpoints
        self.defaultInputUid = defaultInputUid
    }
    func readAllEndpoints() -> [LocalAudioEndpointSnapshot] { endpoints }
    func readDefaultOutputDeviceUid() -> String? { nil }
    func readDefaultInputDeviceUid() -> String? { defaultInputUid }
    func readEndpointVolumeAndMute(deviceId: AudioDeviceID) -> (volumePercent: Int, isMuted: Bool, supportsHardwareVolume: Bool) {
        (100, false, false)
    }
    func writeHardwareVolume(deviceId: AudioDeviceID, volumePercent: Int) -> Bool { true }
    func writeHardwareMute(deviceId: AudioDeviceID, muted: Bool) -> Bool { true }
}

private func testWave10IndependentMicUdpTelemetryAndDefaultInputRead() {
    let captured = LockedBox<[(AudioDiagnosticsLog.Level, String)]>([])
    AudioDiagnosticsLog.setCustomSink { level, msg in
        captured.withLock { $0.append((level, msg)) }
    }
    defer { AudioDiagnosticsLog.setCustomSink(nil) }

    let sessionKey = Data((0..<16).map { UInt8($0 * 13 + 7) })
    let sender = AudioUdpMediaEngine(localHostId: "host-w10-tx", localHostShortId: 0x3A3B_3C3D)
    let receiver = AudioUdpMediaEngine(localHostId: "host-w10-rx", localHostShortId: 0x4A4B_4C4D)
    defer {
        sender.stop()
        receiver.stop()
    }

    let rxPort = try! receiver.start(preferredPort: 59_790)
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
        wantActiveMic: true
    ))

    // 1. Send hostSystemAudio first -> logs first TX/RX for hostSystemAudio, txMicPackets/rxMicPackets remain 0
    let stereoFrame: [Float] = (0..<(AudioUdpMediaEngine.systemAudioFrameSamples * 2)).map { i in
        0.25 * sinf(2.0 * Float.pi * 440.0 * Float(i / 2) / 48_000.0)
    }
    halAssert(sender.sendSystemAudioFrame(interleavedStereo240: stereoFrame) == 1, "System audio frame must send")
    let sysDeadline = Date().addingTimeInterval(2.0)
    while Date() < sysDeadline {
        if receiver.telemetrySnapshot().rxPackets >= 1 { break }
        usleep(5_000)
    }
    halAssert(sender.telemetrySnapshot().txMicPackets == 0, "System audio must not increment txMicPackets")
    halAssert(receiver.telemetrySnapshot().rxMicPackets == 0, "System audio must not increment rxMicPackets")

    // 2. Now send globalActiveMic frames -> MUST independently emit first TX/RX for globalActiveMic AND count txMicPackets/rxMicPackets
    let micFrame: [Float] = (0..<AudioUdpMediaEngine.micAudioFrameSamples).map { i in
        0.30 * sinf(2.0 * Float.pi * 300.0 * Float(i) / 48_000.0)
    }
    halAssert(sender.sendActiveMicFrame(mono480: micFrame) == 1, "First mic frame must send")
    halAssert(sender.sendActiveMicFrame(mono480: micFrame) == 1, "Second mic frame must send")

    let micDeadline = Date().addingTimeInterval(2.0)
    while Date() < micDeadline {
        let rxSnap = receiver.telemetrySnapshot()
        let micFirstRxCount = captured.withLock { logs in
            logs.filter { $0.1.contains("udp first RX ") && $0.1.contains("stream=globalActiveMic") }.count
        }
        if rxSnap.rxMicPackets >= 2 && micFirstRxCount >= 1 { break }
        usleep(5_000)
    }

    let txSnap = sender.telemetrySnapshot()
    let rxSnap = receiver.telemetrySnapshot()
    halAssert(txSnap.txPackets == 3 && txSnap.txMicPackets == 2, "Expected txPackets=3 txMicPackets=2, got \(txSnap.txPackets)/\(txSnap.txMicPackets)")
    halAssert(rxSnap.rxPackets == 3 && rxSnap.rxMicPackets == 2, "Expected rxPackets=3 rxMicPackets=2, got \(rxSnap.rxPackets)/\(rxSnap.rxMicPackets)")
    halAssert(sender.metricsSnapshot().txMicPackets == 2 && receiver.metricsSnapshot().rxMicPackets == 2, "metricsSnapshot mic counters must match")

    let sysTxLogs = captured.withLock { logs in logs.filter { $0.1.contains("udp first TX ") && $0.1.contains("stream=hostSystemAudio") } }
    let micTxLogs = captured.withLock { logs in logs.filter { $0.1.contains("udp first TX ") && $0.1.contains("stream=globalActiveMic") } }
    let sysRxLogs = captured.withLock { logs in logs.filter { $0.1.contains("udp first RX ") && $0.1.contains("stream=hostSystemAudio") } }
    let micRxLogs = captured.withLock { logs in logs.filter { $0.1.contains("udp first RX ") && $0.1.contains("stream=globalActiveMic") } }
    halAssert(sysTxLogs.count == 1 && sysRxLogs.count == 1, "Expected 1 first TX/RX for hostSystemAudio")
    halAssert(micTxLogs.count == 1 && micRxLogs.count == 1, "Expected 1 independent first TX/RX for globalActiveMic after hostSystemAudio")

    // 3. Telemetry 30s heartbeat includes micTx / micRx / micNonZero fields
    let hb = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass",
        boundPort: 49530,
        activeSinkCount: 0,
        txPackets: 2,
        rxPackets: 2,
        txDtxHeartbeats: 0,
        rxAuthDrops: 0,
        rxUnknownPeerDrops: 0,
        plcFrames: 0,
        jitterMs: 0.4,
        captureCallbacks: 0,
        captureNonZeroCallbacks: 0,
        sinkUnderruns: 0,
        aecActive: false,
        txMicPackets: 2,
        rxMicPackets: 2,
        micNonZeroFrames: 18,
        micTotalFrames: 20
    )
    let hbLine = AudioTelemetryHeartbeatFormatter.format(current: hb, previous: nil)
    halAssert(hbLine != nil, "Heartbeat must emit when mic traffic is active")
    if let hbLine {
        halAssert(hbLine.contains("micTx=2 micRx=2 micNonZero=18/20"), "Heartbeat missing mic telemetry: \(hbLine)")
    }

    // 4. CoreAudioMicCaptureEngine starts with zeroed micCaptureFrameStats
    let micEngine = CoreAudioMicCaptureEngine(aec: nil)
    let initStats = micEngine.micCaptureFrameStats()
    halAssert(initStats.nonZeroFrames == 0 && initStats.totalFrames == 0, "Fresh micCaptureFrameStats must be (0, 0)")

    // 5. SystemAudioOutputMonitor.readDefaultInputDeviceUid identifies BlackHole virtual mic
    let blackHole = LocalAudioEndpointSnapshot(
        deviceId: 701,
        deviceUid: "BlackHole64ch_UID",
        name: "BlackHole 64ch",
        isInput: true,
        isOutput: true,
        transport: .virtual,
        inputChannelCount: 64,
        outputChannelCount: 64
    )
    let mon = SystemAudioOutputMonitor(
        reader: MockOutputReaderForCache(defaultInfo: nil),
        catalogReader: MockDefaultInputCatalogReader(endpoints: [blackHole], defaultInputUid: "BlackHole64ch_UID"),
        attachCoreAudioCatalogListeners: false
    )
    halAssert(mon.readDefaultInputDeviceUid() == "BlackHole64ch_UID", "readDefaultInputDeviceUid must forward catalogReader value")
    halAssert(mon.endpointSnapshot(forUid: "BlackHole64ch_UID")?.isVirtualLoopback == true, "BlackHole 64ch must be recognized as virtual loopback")

    print("  ✓ [Wave 10] 独立麦克风首包 TX/RX 日志、micTx/micRx/micNonZero 遥测与虚拟麦默认输入探测")
}

private func testBluetoothHfpMicFormatPriorityAndLinearResampling() {
    // 1. Sony WH-1000XM6 HFP (16kHz, 1ch) MUST prefer 16000Hz first (TN2091: input-only AUHAL cannot SRC)
    let sonyCandidates = CoreAudioMicCaptureEngine.preferredFormatCandidates(hwRate: 16_000, hwChannels: 1)
    halAssert(sonyCandidates.count == 2, "Expected 2 candidates for 16kHz 1ch, got \(sonyCandidates.count)")
    halAssert(abs(sonyCandidates[0].rate - 16_000) < 0.1 && sonyCandidates[0].ch == 1, "16kHz HFP must try 16kHz 1ch first")
    halAssert(abs(sonyCandidates[1].rate - 48_000) < 0.1 && sonyCandidates[1].ch == 1, "16kHz HFP fallback must be 48kHz 1ch")

    // 2. AirPods Pro HFP (24kHz, 1ch) MUST prefer 24000Hz first
    let airpodsCandidates = CoreAudioMicCaptureEngine.preferredFormatCandidates(hwRate: 24_000, hwChannels: 1)
    halAssert(airpodsCandidates.count == 2, "Expected 2 candidates for 24kHz 1ch, got \(airpodsCandidates.count)")
    halAssert(abs(airpodsCandidates[0].rate - 24_000) < 0.1 && airpodsCandidates[0].ch == 1, "24kHz HFP must try 24kHz 1ch first")

    // 3. Standard 48kHz 2ch mic prefers (48kHz, 1ch) then (48kHz, 2ch), no duplicate 48kHz entry
    let usbCandidates = CoreAudioMicCaptureEngine.preferredFormatCandidates(hwRate: 48_000, hwChannels: 2)
    halAssert(usbCandidates.count == 2, "Expected 2 candidates for 48kHz 2ch, got \(usbCandidates.count)")
    halAssert(abs(usbCandidates[0].rate - 48_000) < 0.1 && usbCandidates[0].ch == 1, "48kHz 2ch must try (48kHz, 1ch) first")
    halAssert(abs(usbCandidates[1].rate - 48_000) < 0.1 && usbCandidates[1].ch == 2, "48kHz 2ch must fall back to (48kHz, 2ch)")

    // 4. Unknown hwRate falls back to 48kHz 1ch
    let unknownCandidates = CoreAudioMicCaptureEngine.preferredFormatCandidates(hwRate: 0, hwChannels: 0)
    halAssert(unknownCandidates.count == 1 && abs(unknownCandidates[0].rate - 48_000) < 0.1 && unknownCandidates[0].ch == 1, "Unknown rate must fall back to 48kHz 1ch")

    // 5. Continuous linear upsampling verification for 16kHz -> 48kHz (3x) and 24kHz -> 48kHz (2x)
    for srcRate in [16_000.0, 24_000.0] {
        let step = srcRate / 48_000.0
        let totalInputSamples = Int(srcRate * 0.12) // 120ms of 400Hz sine
        let inCap = 4096
        let inBuf = UnsafeMutablePointer<Float>.allocate(capacity: inCap)
        let outBuf = UnsafeMutablePointer<Float>.allocate(capacity: CoreAudioMicCaptureEngine.dspFrameSamples)
        defer {
            inBuf.deallocate()
            outBuf.deallocate()
        }
        for i in 0..<totalInputSamples {
            inBuf[i] = 0.5 * sinf(2.0 * Float.pi * 400.0 * Float(i) / Float(srcRate))
        }
        var bufferedCount = totalInputSamples
        var readPos: Double = 0.0
        var producedFrames = 0
        var maxSampleError: Float = 0.0
        var globalOutIdx = 0

        while CoreAudioMicCaptureEngine.resampleLinearFrame(
            inputBuffer: inBuf,
            capacity: inCap,
            bufferedCount: &bufferedCount,
            readPos: &readPos,
            step: step,
            into: outBuf,
            outputFrameCount: CoreAudioMicCaptureEngine.dspFrameSamples
        ) {
            producedFrames += 1
            for j in 0..<CoreAudioMicCaptureEngine.dspFrameSamples {
                let s = outBuf[j]
                halAssert(s.isFinite, "Resampled sample must be finite")
                let expected = 0.5 * sinf(2.0 * Float.pi * 400.0 * Float(globalOutIdx) / 48_000.0)
                maxSampleError = max(maxSampleError, abs(s - expected))
                globalOutIdx += 1
            }
        }
        halAssert(producedFrames >= 10, "Expected >= 10 continuous 10ms frames for \(Int(srcRate))Hz, got \(producedFrames)")
        halAssert(maxSampleError < 0.015, "Upsampled 400Hz sine error too large for \(Int(srcRate))Hz: \(maxSampleError)")
    }

    print("  ✓ [Bluetooth HFP] hwRate 优先匹配 (16kHz/24kHz TN2091) 与 16kHz/24kHz->48kHz 连续线性升采样")
}

private func testBluetoothHfpZeroStallDetectorAndRearmPolicy() {
    halAssert(
        BluetoothHfpZeroStallDetector.defaultThresholdFrames == [150, 250, 400],
        "defaultThresholdFrames must be [150, 250, 400] (1.5s / 2.5s / 4.0s)"
    )
    var detector = BluetoothHfpZeroStallDetector()

    // 1. Muted user mic must NEVER trigger re-arm even on sustained exact zeros
    for _ in 0..<500 {
        halAssert(detector.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: true) == nil, "Muted mic must never trigger eSCO re-arm")
    }
    halAssert(detector.attemptsUsed == 0 && detector.consecutiveExactZeroFrames == 0, "Muted frames must keep detector clean")

    // 2. Unmuted AirPods during bluetoothd Sniff-exit / eSCO setup (60..149 frames = 600ms..1.49s) must NEVER falsely trigger re-arm;
    //    Attempt #1 triggers strictly at frame 150 (1.5s).
    for f in 1..<150 {
        halAssert(detector.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == nil, "Must wait full 150 frames before attempt 1 (failed at frame \(f))")
    }
    halAssert(detector.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == 1, "Attempt #1 must trigger at frame 150")
    halAssert(detector.attemptsUsed == 1, "attemptsUsed must be 1")

    // 3. Reconstructed detector preserving attempt=1 triggers Attempt #2 at 250 frames, Attempt #3 at 400 frames, then stops
    var resumed = BluetoothHfpZeroStallDetector(initialAttemptsUsed: 1)
    for _ in 0..<249 {
        halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == nil, "Attempt 2 threshold is 250 frames")
    }
    halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == 2, "Attempt #2 must trigger at frame 250")
    for _ in 0..<399 {
        halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == nil, "Attempt 3 threshold is 400 frames")
    }
    halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == 3, "Attempt #3 must trigger at frame 400")
    for _ in 0..<1000 {
        halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == nil, "Must stop retrying after max 3 attempts")
    }

    // 4. Any non-zero live HFP sample resets both zero counter and retry budget (handles later eSCO drop recovery)
    halAssert(resumed.observeRawFrame(maxAbsRaw: 1e-4, isGloballyMuted: false) == nil, "Non-zero frame must not trigger")
    halAssert(resumed.attemptsUsed == 0 && resumed.consecutiveExactZeroFrames == 0, "Live audio must reset retry budget to 0")
    for _ in 0..<149 {
        halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == nil, "Fresh cycle waits 150 frames")
    }
    halAssert(resumed.observeRawFrame(maxAbsRaw: 0.0, isGloballyMuted: false) == 1, "Fresh eSCO drop must recover at attempt #1")

    print("  ✓ [AirPods TiPi] 蓝牙 HFP 精确零帧死锁自愈策略（静音豁免、150/250/400 退避上限 3 次、60~149 帧零误杀、有声自动重置）")
}

private func testPerDeviceHalExecutorIsolationDoesNotBlockHealthyDevice() {
    let executor = AudioHalLifecycleExecutor(label: "com.midisplay.test.per-device-isolation")
    let hdmiEntered = DispatchSemaphore(value: 0)
    let releaseHdmi = DispatchSemaphore(value: 0)
    let healthyDone = DispatchSemaphore(value: 0)
    let globalDone = DispatchSemaphore(value: 0)

    let hdmiGen = executor.enqueueDeviceLatest(deviceKey: "61A9B327-0000-0000-2D23-0103803C2278") { _, isCurrent in
        hdmiEntered.signal()
        _ = releaseHdmi.wait(timeout: .now() + 2.0)
        // Must observe cancellation after cancelDevice() was called while blocked
        halAssert(!isCurrent(), "Cancelled HDMI device start must observe isDeviceCurrent() == false")
    }
    halAssert(hdmiEntered.wait(timeout: .now() + 1.0) == .success, "HDMI device start should enter its device queue")

    // While HDMI device is blocked inside simulated 10s AudioOutputUnitStart, BOTH global queue AND another device queue MUST finish immediately!
    let t0 = DispatchTime.now().uptimeNanoseconds
    _ = executor.enqueueLatest { _, _ in
        globalDone.signal()
    }
    _ = executor.enqueueDeviceLatest(deviceKey: "BuiltInSpeakerDevice") { _, isCurrent in
        halAssert(isCurrent(), "Healthy BuiltInSpeakerDevice start must stay current")
        healthyDone.signal()
    }
    halAssert(globalDone.wait(timeout: .now() + 0.5) == .success, "Global HAL queue must NOT be blocked by slow HDMI device")
    halAssert(healthyDone.wait(timeout: .now() + 0.5) == .success, "Healthy speaker queue must NOT be blocked by slow HDMI device")
    let elapsedMs = Double(DispatchTime.now().uptimeNanoseconds - t0) / 1_000_000.0
    halAssert(elapsedMs < 300.0, "Healthy HAL ops took too long while HDMI stalled: \(elapsedMs)ms")

    // Cancel slow HDMI device and release semaphore
    let nextGen = executor.cancelDevice(deviceKey: "61A9B327-0000-0000-2D23-0103803C2278")
    halAssert(nextGen > hdmiGen, "cancelDevice must advance per-device generation")
    releaseHdmi.signal()
    halAssert(executor.waitUntilIdle(timeout: 2.0), "Executor idle wait failed")

    print("  ✓ [HAL 隔离] 故障 HDMI 设备阻塞 AudioOutputUnitStart 时不卡死全局队列与其他健康扬声器")
}

private func testSameModelDualDisplayAudioDisambiguationAndSoftDisconnectSuppression() {
    let portraitId = UUID()
    let landscapeId = UUID()

    // 真实双机场景：两台同型号 0x61A9:0x27B3 (Redmi G Pro 27U)：
    // - 竖屏 (id=2, DP, 2025 W19 = 0x1323) 已 Off-Host 自动软断连
    // - 横屏 (id=3, HDMI, 2025 W45 = 0x2D23) 活跃在线
    let candidates: [SmartDisplayAudioCandidate] = [
        SmartDisplayAudioCandidate(
            id: portraitId,
            displayName: "竖屏",
            linkedDisplayId: 2,
            linkedDisplayName: "Mi Monitor",
            linkedVendorId: 0x61A9,
            linkedModelId: 0x27B3,
            linkedManufactureWeek: 19,
            linkedManufactureYear: 2025,
            linkedTransportIsHdmi: false,
            isAutoSoftDisconnected: true,
            online: true,
            hasKnownVolume: true
        ),
        SmartDisplayAudioCandidate(
            id: landscapeId,
            displayName: "横屏",
            linkedDisplayId: 3,
            linkedDisplayName: "Mi Monitor",
            linkedVendorId: 0x61A9,
            linkedModelId: 0x27B3,
            linkedManufactureWeek: 45,
            linkedManufactureYear: 2025,
            linkedTransportIsHdmi: true,
            isAutoSoftDisconnected: false,
            online: true,
            hasKnownVolume: true
        ),
    ]

    let dpEndpoint = LocalAudioEndpointSnapshot(
        deviceId: 104,
        deviceUid: "61A9B327-0000-0000-1323-0104B53C2278",
        name: "Mi Monitor",
        isInput: false,
        isOutput: true,
        transport: .displayPort,
        outputChannelCount: 2
    )
    let hdmiEndpoint = LocalAudioEndpointSnapshot(
        deviceId: 119,
        deviceUid: "61A9B327-0000-0000-2D23-0103803C2278",
        name: "Mi Monitor",
        isInput: false,
        isOutput: true,
        transport: .hdmi,
        outputChannelCount: 8
    )

    // 1. EDID 生产周/年解码校验
    halAssert(
        DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(week: 19, year: 2025, deviceUid: dpEndpoint.deviceUid) == true,
        "2025 W19 must match 1323 UID"
    )
    halAssert(
        DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(week: 45, year: 2025, deviceUid: dpEndpoint.deviceUid) == false,
        "2025 W45 must conflict with 1323 UID"
    )
    halAssert(
        DisplayAudioControllerMatcher.edidDateMatchesDeviceUid(week: 45, year: 2025, deviceUid: hdmiEndpoint.deviceUid) == true,
        "2025 W45 must match 2D23 UID"
    )

    // 2. DP 端点（属于已软断连的竖屏）必须命中 matchSoftDisconnectedSmartDisplay，且绝不能被活跃的 HDMI 横屏劫持！
    let softMatch = DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(
        for: dpEndpoint,
        candidates: candidates
    )
    halAssert(softMatch?.id == portraitId, "DP 1323 endpoint must map to soft-disconnected portrait monitor")
    halAssert(
        DisplayAudioControllerMatcher.matchSmartDisplay(for: dpEndpoint, candidates: candidates) == nil,
        "DP 1323 endpoint must NEVER be misbound to active HDMI landscape monitor"
    )

    // 3. HDMI 端点（属于活跃横屏）必须精准匹配到横屏，且不命中软断连匹配器
    halAssert(
        DisplayAudioControllerMatcher.matchSoftDisconnectedSmartDisplay(for: hdmiEndpoint, candidates: candidates) == nil,
        "Active HDMI 2D23 endpoint must NOT match soft-disconnected portrait monitor"
    )
    let activeMatch = DisplayAudioControllerMatcher.matchSmartDisplay(
        for: hdmiEndpoint,
        candidates: candidates
    )
    halAssert(activeMatch?.id == landscapeId, "HDMI 2D23 endpoint must accurately bind to active landscape monitor")

    print("  ✓ [同型号双屏音频精准匹配] EDID 周/年 + HDMI/DP 区分双 0x61A9:0x27B3，杜绝软断连屏端点张冠李戴")
}

private func testHdmiMultiChannelPhysicalFormatStereoNegotiation() {
    func makeDesc(
        sr: Double,
        fmt: AudioFormatID = kAudioFormatLinearPCM,
        ch: UInt32,
        bits: UInt32,
        flags: UInt32 = 0x4
    ) -> AudioStreamBasicDescription {
        AudioStreamBasicDescription(
            mSampleRate: sr,
            mFormatID: fmt,
            mFormatFlags: flags,
            mBytesPerPacket: (bits / 8) * ch,
            mFramesPerPacket: 1,
            mBytesPerFrame: (bits / 8) * ch,
            mChannelsPerFrame: ch,
            mBitsPerChannel: bits,
            mReserved: 0
        )
    }
    func ranged(_ d: AudioStreamBasicDescription) -> AudioStreamRangedDescription {
        AudioStreamRangedDescription(
            mFormat: d,
            mSampleRateRange: AudioValueRange(mMinimum: d.mSampleRate, mMaximum: d.mSampleRate)
        )
    }

    let hdmi8ch24 = makeDesc(sr: 48_000, ch: 8, bits: 24)
    let avail: [AudioStreamRangedDescription] = [
        ranged(makeDesc(sr: 192_000, ch: 2, bits: 24)),
        ranged(makeDesc(sr: 48_000, ch: 8, bits: 24)),
        ranged(makeDesc(sr: 48_000, ch: 2, bits: 24)),
        ranged(makeDesc(sr: 48_000, ch: 2, bits: 16)),
        ranged(makeDesc(sr: 44_100, ch: 2, bits: 24)),
        ranged(makeDesc(sr: 48_000, fmt: kAudioFormatAC3, ch: 2, bits: 16)),
    ]

    // 1. 8ch 24-bit 48kHz HDMI -> 优先协商为 2ch 24-bit 48kHz LPCM
    let negotiated = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: hdmi8ch24,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false
    )
    halAssert(negotiated != nil, "8ch HDMI stream must negotiate down to 2ch LPCM")
    halAssert(negotiated?.mFormatID == kAudioFormatLinearPCM, "selected format must be LPCM")
    halAssert(negotiated?.mChannelsPerFrame == 2, "selected channel count must be 2")
    halAssert(negotiated?.mBitsPerChannel == 24, "should prefer 24-bit stereo over 16-bit by default")
    halAssert(abs((negotiated?.mSampleRate ?? 0) - 48_000.0) < 1.0, "selected sample rate must be 48kHz")

    // 2. 已是 2ch LPCM（如内置扬声器 / DP 2ch 屏）-> 返回 nil（零副作用）
    let stereo24 = makeDesc(sr: 48_000, ch: 2, bits: 24)
    halAssert(
        CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
            current: stereo24,
            available: avail,
            targetSampleRate: 48_000.0,
            prefer16Bit: false
        ) == nil,
        "already-2ch LPCM device must remain untouched"
    )

    // 3. 遇 'stop' 兜底切 16-bit 重试时，应从 2ch 24-bit 切到 2ch 16-bit 48kHz LPCM
    let fallback16 = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: stereo24,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: true
    )
    halAssert(fallback16?.mChannelsPerFrame == 2 && fallback16?.mBitsPerChannel == 16, "prefer16Bit fallback must pick 2ch 16-bit")

    // 4. 若当前已是 2ch 16-bit，不再重复切换
    let stereo16 = makeDesc(sr: 48_000, ch: 2, bits: 16)
    let noOp = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: stereo16,
        available: [ranged(stereo16)],
        targetSampleRate: 48_000.0,
        prefer16Bit: true
    )
    halAssert(noOp == nil, "identical format must return nil")

    print("  ✓ [HDMI 多声道物理流 2ch 协商] 8ch 24-bit HDMI 自动降维至 2ch 48kHz LPCM，2ch 设备零副作用且支持 16-bit 兜底")
}

private func testProcessTapSuppressionPolicyAndTopologySignatureConsistency() {
    // 1. healthyActiveLocalOutputs 为空且 !needSilenceSuppressionTap -> suppress=false（绝不静音 Mac 本机直出）
    let suppressWhenRemoteOnlyNoLocalSink = AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
        defaultOutputIsHealthyActiveLocalSink: false,
        needSilenceSuppressionTap: false
    )
    halAssert(!suppressWhenRemoteOnlyNoLocalSink, "Empty healthyActiveLocalOutputs without silence suppression must NOT suppress native direct output")

    let sigNoSuppress = AudioHalTopologySignature(
        bypass: false,
        wantProcessTap: true,
        suppressNativeDirectOut: suppressWhenRemoteOnlyNoLocalSink,
        targetSinks: [],
        wantLocalMicCapture: false,
        localMicDeviceId: nil,
        wantVirtualMicBridge: false,
        virtualMicDeviceUid: nil
    )

    // 2. 当需要静音抑制（或默认输出由本地 AUHAL sink 接管）时 -> suppress=true 且拓扑签名必然变化，驱动 HAL 动态更新
    let suppressWhenSilenceRequired = AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
        defaultOutputIsHealthyActiveLocalSink: false,
        needSilenceSuppressionTap: true
    )
    halAssert(suppressWhenSilenceRequired, "needSilenceSuppressionTap=true must suppress native direct output")

    let sigWithSuppress = AudioHalTopologySignature(
        bypass: false,
        wantProcessTap: true,
        suppressNativeDirectOut: suppressWhenSilenceRequired,
        targetSinks: [],
        wantLocalMicCapture: false,
        localMicDeviceId: nil,
        wantVirtualMicBridge: false,
        virtualMicDeviceUid: nil
    )
    halAssert(sigNoSuppress != sigWithSuppress, "Toggling suppressNativeDirectOut must change AudioHalTopologySignature so HAL reconfigures tap")

    let suppressWhenLocalSinkActive = AudioProcessTapPolicy.shouldSuppressNativeDirectOutput(
        defaultOutputIsHealthyActiveLocalSink: true,
        needSilenceSuppressionTap: false
    )
    halAssert(suppressWhenLocalSinkActive, "Healthy active local AUHAL sink on default output must suppress native direct output to avoid double playback")

    print("  ✓ [Fix 4 processTap 静音保护] 无本地活跃 sink 且无需抑制时 suppress=false，且与 AudioHalTopologySignature 严格联动")
}

private func testHdmiDpProactivePacked16BitPhysicalFormatNegotiation() {
    func makeDesc(
        sr: Double,
        ch: UInt32,
        bits: UInt32,
        flags: UInt32
    ) -> AudioStreamBasicDescription {
        let bytesPerSample: UInt32 = (flags & kAudioFormatFlagIsPacked) != 0 ? (bits / 8) : 4
        return AudioStreamBasicDescription(
            mSampleRate: sr,
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: flags,
            mBytesPerPacket: bytesPerSample * ch,
            mFramesPerPacket: 1,
            mBytesPerFrame: bytesPerSample * ch,
            mChannelsPerFrame: ch,
            mBitsPerChannel: bits,
            mReserved: 0
        )
    }
    func ranged(_ d: AudioStreamBasicDescription) -> AudioStreamRangedDescription {
        AudioStreamRangedDescription(
            mFormat: d,
            mSampleRateRange: AudioValueRange(mMinimum: d.mSampleRate, mMaximum: d.mSampleRate)
        )
    }

    let nonPackedFlags: UInt32 = kAudioFormatFlagIsSignedInteger // 0x4 (非紧缩 24-bit in 32-bit container)
    let packedFlags: UInt32 = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked // 0xC

    let miMonitorDefault24 = makeDesc(sr: 48_000, ch: 2, bits: 24, flags: nonPackedFlags)
    let packed16 = makeDesc(sr: 48_000, ch: 2, bits: 16, flags: packedFlags)
    let nonPacked16 = makeDesc(sr: 48_000, ch: 2, bits: 16, flags: nonPackedFlags)
    let avail = [
        ranged(miMonitorDefault24),
        ranged(nonPacked16),
        ranged(packed16),
    ]

    // 1. HDMI 2ch/24bit 非紧缩在 prefer16Bit=false（首次启动前）即主动协商至 2ch/16bit/48kHz 紧缩格式
    let hdmiPick = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: miMonitorDefault24,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeHDMI
    )
    halAssert(hdmiPick != nil, "HDMI 2ch/24bit non-packed must proactively negotiate to 16-bit packed")
    halAssert(hdmiPick?.mChannelsPerFrame == 2, "HDMI pick must be 2ch")
    halAssert(hdmiPick?.mBitsPerChannel == 16, "HDMI pick must be 16-bit")
    halAssert(((hdmiPick?.mFormatFlags ?? 0) & kAudioFormatFlagIsPacked) != 0, "HDMI pick must be packed LPCM")
    halAssert(abs((hdmiPick?.mSampleRate ?? 0) - 48_000.0) < 1.0, "HDMI pick must be 48kHz")

    // 2. DisplayPort 2ch/24bit 非紧缩在 prefer16Bit=false 同样主动协商至 2ch/16bit/48kHz 紧缩格式
    let dpPick = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: miMonitorDefault24,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeDisplayPort
    )
    halAssert(dpPick != nil && dpPick?.mBitsPerChannel == 16 && ((dpPick?.mFormatFlags ?? 0) & kAudioFormatFlagIsPacked) != 0,
              "DP 2ch/24bit non-packed must proactively negotiate to 16-bit packed")

    // 3. 非 HDMI/DP（如内置扬声器）不受影响，保持 nil 零副作用
    let builtInPick = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: miMonitorDefault24,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeBuiltIn
    )
    halAssert(builtInPick == nil, "Built-in speaker 2ch/24bit must remain untouched when prefer16Bit=false")

    // 4. HDMI 已处于 2ch/16bit/48kHz 紧缩格式时，默认冷启重武装（rearmHdmiDpDifferentFormat=true）必须主动切到 2ch/24bit/48kHz LPCM
    let rearmTo24 = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: packed16,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeHDMI
    )
    halAssert(rearmTo24 != nil, "Already-packed 2ch/16bit/48kHz HDMI stream must re-arm to another valid 2ch/48kHz format")
    halAssert(rearmTo24?.mChannelsPerFrame == 2 && rearmTo24?.mBitsPerChannel == 24 && abs((rearmTo24?.mSampleRate ?? 0) - 48_000.0) < 1.0,
              "HDMI re-arm from 16-bit packed must prefer 2ch/24bit/48kHz LPCM")

    // 4b. DisplayPort 16-bit packed 无 24-bit 时，回退切至其他 2ch/48kHz 合法格式（如 16-bit non-packed）
    let availNo24 = [
        ranged(packed16),
        ranged(nonPacked16),
        ranged(makeDesc(sr: 44_100, ch: 2, bits: 24, flags: nonPackedFlags)),
    ]
    let dpFallbackOther = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: packed16,
        available: availNo24,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeDisplayPort
    )
    halAssert(dpFallbackOther != nil && dpFallbackOther?.mFormatFlags == nonPackedFlags && abs((dpFallbackOther?.mSampleRate ?? 0) - 48_000.0) < 1.0,
              "DP re-arm without 24-bit must select another 2ch/48kHz format rather than 44.1kHz")

    // 4c. 设备仅暴露单一合法 2ch/48kHz LPCM 格式时（即使存在 44.1kHz），安全返回 nil 跳过
    let single48kOnly = [
        ranged(packed16),
        ranged(makeDesc(sr: 44_100, ch: 2, bits: 24, flags: nonPackedFlags)),
    ]
    let singleSkip = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: packed16,
        available: single48kOnly,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeHDMI
    )
    halAssert(singleSkip == nil, "HDMI device exposing only a single 2ch/48kHz format must safely return nil")

    // 4d. 显式关闭 rearmHdmiDpDifferentFormat=false（如热重配首轮防监听乒乓）时，已处于 16-bit packed 返回 nil
    let noRearm = CoreAudioPhysicalFormatSelector.selectPreferredStereoPhysicalFormat(
        current: packed16,
        available: avail,
        targetSampleRate: 48_000.0,
        prefer16Bit: false,
        transportType: kAudioDeviceTransportTypeHDMI,
        rearmHdmiDpDifferentFormat: false
    )
    halAssert(noRearm == nil, "rearmHdmiDpDifferentFormat=false must skip when already 2ch/16bit packed")

    // 4e. 外部取消回调 shouldAbort 返回 true 时，sink.start 立即返回 .cancelled
    do {
        let cancelSink = CoreAudioDirectedOutputSink(
            deviceId: AudioDeviceID(kAudioObjectUnknown),
            deviceUid: "test-cancel-sink",
            isLoudspeaker: false
        )
        var gotCancelled = false
        do {
            try cancelSink.start(shouldAbort: { true })
        } catch CoreAudioDirectedRendererError.cancelled {
            gotCancelled = true
        } catch {
            halAssert(false, "Expected .cancelled when shouldAbort returns true, got \(error)")
        }
        halAssert(gotCancelled, "sink.start(shouldAbort: { true }) must throw .cancelled immediately")
    }

    // 5. 30s 遥测格式化包含 lateDrop 字段且增量唤醒
    let hbPrev = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass", boundPort: 49530, activeSinkCount: 0,
        txPackets: 0, rxPackets: 0, txDtxHeartbeats: 0, rxAuthDrops: 0, rxUnknownPeerDrops: 0,
        plcFrames: 0, jitterMs: 0.0, captureCallbacks: 0, captureNonZeroCallbacks: 0,
        sinkUnderruns: 0, aecActive: false, lateDrops: 0
    )
    let hbWithLate = AudioTelemetryHeartbeatSnapshot(
        mode: "bypass", boundPort: 49530, activeSinkCount: 0,
        txPackets: 0, rxPackets: 0, txDtxHeartbeats: 0, rxAuthDrops: 0, rxUnknownPeerDrops: 0,
        plcFrames: 3, jitterMs: 2.5, captureCallbacks: 0, captureNonZeroCallbacks: 0,
        sinkUnderruns: 0, aecActive: false, lateDrops: 5
    )
    let formatted = AudioTelemetryHeartbeatFormatter.format(current: hbWithLate, previous: hbPrev)
    halAssert(formatted != nil && formatted!.contains("lateDrop=5"), "Heartbeat must include lateDrop=5: \(formatted ?? "nil")")

    print("  ✓ [HDMI/DP 16-bit 主动协商] 2ch/24bit 非紧缩启动前即切至 2ch/16bit/48kHz 紧缩，内置扬声器零副作用")
}

private func testStereoLinearResamplerZeroAllocAccuracy() {
    // 1. 44.1 kHz -> 48 kHz 流式分块重采样（100 块 * 441 帧 = 1.0 秒）
    do {
        var resampler = StereoLinearResampler(inputSampleRate: 44_100.0, outputSampleRate: 48_000.0)
        halAssert(!resampler.isPassthrough, "44.1k -> 48k must not be passthrough")

        let chunkInFrames = 441
        let numChunks = 100
        let freqL = 440.0
        let freqR = 1_000.0
        var inBuf = [Float](repeating: 0.0, count: chunkInFrames * 2)
        var outBuf = [Float](repeating: 0.0, count: 1024 * 2)
        var allOutL: [Float] = []
        var allOutR: [Float] = []
        allOutL.reserveCapacity(48_100)
        allOutR.reserveCapacity(48_100)

        for c in 0..<numChunks {
            let baseIdx = c * chunkInFrames
            for f in 0..<chunkInFrames {
                let t = Double(baseIdx + f) / 44_100.0
                inBuf[f * 2] = Float(sin(2.0 * Double.pi * freqL * t))
                inBuf[f * 2 + 1] = Float(cos(2.0 * Double.pi * freqR * t))
            }
            let produced = inBuf.withUnsafeBufferPointer { iPtr in
                outBuf.withUnsafeMutableBufferPointer { oPtr in
                    resampler.process(
                        input: iPtr.baseAddress!,
                        inputFrameCount: chunkInFrames,
                        output: oPtr.baseAddress!,
                        outputCapacityFrames: 1024
                    )
                }
            }
            for f in 0..<produced {
                allOutL.append(outBuf[f * 2])
                allOutR.append(outBuf[f * 2 + 1])
            }
        }

        halAssert(abs(allOutL.count - 48_000) <= 2, "44.1k->48k 1s output frames expected ~48000, got \(allOutL.count)")
        var maxErrL: Float = 0.0
        var maxErrR: Float = 0.0
        for f in 10..<(allOutL.count - 10) {
            let t = Double(f) / 48_000.0
            let expectedL = Float(sin(2.0 * Double.pi * freqL * t))
            let expectedR = Float(cos(2.0 * Double.pi * freqR * t))
            maxErrL = max(maxErrL, fabsf(allOutL[f] - expectedL))
            maxErrR = max(maxErrR, fabsf(allOutR[f] - expectedR))
        }
        halAssert(maxErrL < 0.005, "44.1k->48k L-ch 440Hz waveform error too high: \(maxErrL)")
        halAssert(maxErrR < 0.015, "44.1k->48k R-ch 1kHz waveform error too high: \(maxErrR)")
    }

    // 2. 96 kHz -> 48 kHz 流式分块降采样（100 块 * 960 帧 = 1.0 秒）
    do {
        var resampler = StereoLinearResampler(inputSampleRate: 96_000.0, outputSampleRate: 48_000.0)
        halAssert(!resampler.isPassthrough, "96k -> 48k must not be passthrough")

        let chunkInFrames = 960
        let numChunks = 100
        let freqL = 500.0
        let freqR = 1_200.0
        var inBuf = [Float](repeating: 0.0, count: chunkInFrames * 2)
        var outBuf = [Float](repeating: 0.0, count: 1024 * 2)
        var allOutL: [Float] = []
        var allOutR: [Float] = []
        allOutL.reserveCapacity(48_100)
        allOutR.reserveCapacity(48_100)

        for c in 0..<numChunks {
            let baseIdx = c * chunkInFrames
            for f in 0..<chunkInFrames {
                let t = Double(baseIdx + f) / 96_000.0
                inBuf[f * 2] = Float(sin(2.0 * Double.pi * freqL * t))
                inBuf[f * 2 + 1] = Float(cos(2.0 * Double.pi * freqR * t))
            }
            let produced = inBuf.withUnsafeBufferPointer { iPtr in
                outBuf.withUnsafeMutableBufferPointer { oPtr in
                    resampler.process(
                        input: iPtr.baseAddress!,
                        inputFrameCount: chunkInFrames,
                        output: oPtr.baseAddress!,
                        outputCapacityFrames: 1024
                    )
                }
            }
            for f in 0..<produced {
                allOutL.append(outBuf[f * 2])
                allOutR.append(outBuf[f * 2 + 1])
            }
        }

        halAssert(allOutL.count == 48_000, "96k->48k 1s output frames expected exact 48000, got \(allOutL.count)")
        var maxErrL: Float = 0.0
        var maxErrR: Float = 0.0
        for f in 0..<allOutL.count {
            let t = Double(f) / 48_000.0
            let expectedL = Float(sin(2.0 * Double.pi * freqL * t))
            let expectedR = Float(cos(2.0 * Double.pi * freqR * t))
            maxErrL = max(maxErrL, fabsf(allOutL[f] - expectedL))
            maxErrR = max(maxErrR, fabsf(allOutR[f] - expectedR))
        }
        halAssert(maxErrL < 1e-4, "96k->48k L-ch waveform error too high: \(maxErrL)")
        halAssert(maxErrR < 1e-4, "96k->48k R-ch waveform error too high: \(maxErrR)")
    }

    // 3. 48 kHz -> 48 kHz 零拷贝直通判定
    do {
        var passthrough = StereoLinearResampler(inputSampleRate: 48_000.0, outputSampleRate: 48_000.0)
        halAssert(passthrough.isPassthrough, "48k -> 48k must report isPassthrough=true")
        let input: [Float] = [0.25, -0.5, 0.75, -0.125]
        var output = [Float](repeating: 0.0, count: 4)
        let n = input.withUnsafeBufferPointer { iPtr in
            output.withUnsafeMutableBufferPointer { oPtr in
                passthrough.process(input: iPtr.baseAddress!, inputFrameCount: 2, output: oPtr.baseAddress!, outputCapacityFrames: 2)
            }
        }
        halAssert(n == 2 && output == input, "48k passthrough must preserve exact samples")
    }

    print("  ✓ [StereoLinearResampler] 44.1kHz/96kHz -> 48kHz 零分配流式重采样帧数与波形精度验证通过")
}

private func testDefaultInputTakeoverWalAndBluetoothTransitionGuard() {
    // 1. 远端麦接管默认输入、WAL 崩溃恢复、单机发远端不切系统输入、停用/静音/stop 还原及原设备拔出回退
    do {
        var currentDefaultUid: String? = "BuiltInMic_UID"
        var walStore: String? = nil
        var onlinePhysicalInputs: [String] = ["BuiltInMic_UID", "UsbMic_UID"]
        var setCalls: [String] = []

        let makeReconciler: () -> MacDefaultInputDeviceReconciler = {
            MacDefaultInputDeviceReconciler(
                readCurrentDefaultInputUid: { currentDefaultUid },
                setDefaultInputUid: { uid in
                    setCalls.append(uid)
                    currentDefaultUid = uid
                    return true
                },
                isVirtualLoopbackUid: { uid in
                    uid.lowercased().contains("blackhole")
                },
                onlineNonVirtualInputUids: { onlinePhysicalInputs },
                walRead: { walStore },
                walWrite: { walStore = $0 }
            )
        }

        let reconciler = makeReconciler()

        // A. 缺虚拟麦驱动时远端麦给本机 Mac + 必须拒绝接管，不修改默认输入也不写 WAL
        let noDriverOutcome = reconciler.reconcile(DefaultInputReconcileRequest(
            activeMicHostId: "win-host",
            activeMicPlatformUid: "win-usb-mic",
            localHostId: "mac-host",
            micMuted: false,
            localMacReceives: true,
            virtualMicAvailable: false,
            virtualMicRunning: false,
            virtualMicUid: nil
        ))
        halAssert(noDriverOutcome == .unchanged, "missing virtual mic must refuse takeover")
        halAssert(currentDefaultUid == "BuiltInMic_UID", "default input must remain unchanged without BlackHole")
        halAssert(walStore == nil, "WAL must stay nil when takeover is refused")

        // B. 本机麦仅分发给远端（localMacReceives == false）时绝不乱切 macOS 默认输入
        let localOnlyToRemote = reconciler.reconcile(DefaultInputReconcileRequest(
            activeMicHostId: "mac-host",
            activeMicPlatformUid: "UsbMic_UID",
            localHostId: "mac-host",
            micMuted: false,
            localMacReceives: false,
            virtualMicAvailable: true,
            virtualMicRunning: false,
            virtualMicUid: "BlackHole64ch_UID"
        ))
        halAssert(localOnlyToRemote == .unchanged, "local mic routed only to remote must not change macOS default input")
        halAssert(currentDefaultUid == "BuiltInMic_UID" && setCalls.isEmpty, "must not touch HAL default input")

        // C. 远端 Windows 麦点亮本机 Mac +（有 BlackHole 64ch）-> 记录原输入至内存与 WAL，切换默认输入为 BlackHole 64ch
        let takeover = reconciler.reconcile(DefaultInputReconcileRequest(
            activeMicHostId: "win-host",
            activeMicPlatformUid: "win-usb-mic",
            localHostId: "mac-host",
            micMuted: false,
            localMacReceives: true,
            virtualMicAvailable: true,
            virtualMicRunning: true,
            virtualMicUid: "BlackHole64ch_UID"
        ))
        halAssert(
            takeover == .switchedTo(targetUid: "BlackHole64ch_UID", savedOriginalUid: "BuiltInMic_UID"),
            "remote mic takeover should switch to BlackHole and save BuiltInMic_UID, got \(takeover)"
        )
        halAssert(currentDefaultUid == "BlackHole64ch_UID", "default input must now be BlackHole64ch_UID")
        halAssert(walStore == "BuiltInMic_UID", "WAL must persist original non-virtual input")

        // D. 静音或关闭本机 + -> 自动还原原始默认输入并清 WAL
        let mutedRestore = reconciler.reconcile(DefaultInputReconcileRequest(
            activeMicHostId: "win-host",
            activeMicPlatformUid: "win-usb-mic",
            localHostId: "mac-host",
            micMuted: true,
            localMacReceives: true,
            virtualMicAvailable: true,
            virtualMicRunning: false,
            virtualMicUid: "BlackHole64ch_UID"
        ))
        halAssert(mutedRestore == .restored(targetUid: "BuiltInMic_UID", usedFallback: false), "muting must restore BuiltInMic_UID")
        halAssert(currentDefaultUid == "BuiltInMic_UID", "default input must be restored")
        halAssert(walStore == nil, "WAL must be cleared after restore")

        // E. 模拟崩溃遗留 WAL（进程重启后新实例在 start() 检测当前默认输入仍为 BlackHole 64ch 且原 USB 麦已拔出 -> 回退首台在线物理麦并清 WAL）
        currentDefaultUid = "BlackHole64ch_UID"
        walStore = "UnpluggedUsbMic_UID"
        onlinePhysicalInputs = ["BuiltInMic_UID"]
        let crashedInstance = makeReconciler()
        let crashRecovery = crashedInstance.recoverFromCrashIfNeeded()
        halAssert(crashRecovery == .restored(targetUid: "BuiltInMic_UID", usedFallback: true), "crash recovery must fallback to BuiltInMic_UID")
        halAssert(currentDefaultUid == "BuiltInMic_UID", "crash recovery must restore physical input")
        halAssert(walStore == nil, "crash recovery must clear WAL")

        // F. stop() 同步还原路径
        _ = crashedInstance.reconcile(DefaultInputReconcileRequest(
            activeMicHostId: "win-host",
            activeMicPlatformUid: "win-usb-mic",
            localHostId: "mac-host",
            micMuted: false,
            localMacReceives: true,
            virtualMicAvailable: true,
            virtualMicRunning: true,
            virtualMicUid: "BlackHole64ch_UID"
        ))
        halAssert(currentDefaultUid == "BlackHole64ch_UID", "must be taken over before stop")
        let stopRestore = crashedInstance.restoreOriginalIfTakenOver()
        halAssert(stopRestore == .restored(targetUid: "BuiltInMic_UID", usedFallback: false), "stop() must synchronously restore original default input")
        halAssert(currentDefaultUid == "BuiltInMic_UID" && walStore == nil, "after stop(), default input must be restored and WAL empty")
    }

    // 2. 蓝牙耳机 3.0s HFP/A2DP 切换保护窗内抑制防外放断连静音判定
    do {
        var guardState = BluetoothProfileTransitionGuard()
        guardState.arm(bluetoothDeviceUid: "AA-BB-CC-DD-EE-FF:input", nowUptime: 100.0)

        // 2.5s 内同副蓝牙耳机（冒号或连字符 MAC 格式均应匹配）受保护 -> 抑制防外放静音
        halAssert(
            guardState.isProtected(outputDeviceUid: "AA-BB-CC-DD-EE-FF:output", nowUptime: 102.5),
            "same BT headset output within 3.0s window must suppress disconnect mute"
        )
        halAssert(
            guardState.isProtected(outputDeviceUid: "Bluetooth-aa:bb:cc:dd:ee:ff-output", nowUptime: 103.0),
            "normalized MAC match at 3.0s boundary must remain protected"
        )
        // 不同副蓝牙耳机绝不被误抑制
        halAssert(
            !guardState.isProtected(outputDeviceUid: "11-22-33-44-55-66:output", nowUptime: 101.0),
            "different BT headset must NOT be protected"
        )
        // 超过 3.0s 保护窗后恢复正常防外放断连保护
        halAssert(
            !guardState.isProtected(outputDeviceUid: "AA-BB-CC-DD-EE-FF:output", nowUptime: 103.01),
            "after 3.0s window expires, normal disconnect guard must resume"
        )
    }

    print("  ✓ [M5-AudioMicSync] 远端麦接管/WAL 崩溃恢复/stop 还原 与 蓝牙 3.0s 切换保护窗单测通过")
}

private func testOneWayHardwareInputUnmuteAndEchoGuardNeverSwallowsObservedMute() {
    let airpods = LocalAudioEndpointSnapshot(
        deviceId: 701,
        deviceUid: "BT-AirPods-HFP:input",
        name: "AirPods Pro",
        isInput: true,
        isOutput: false,
        transport: .bluetooth,
        inputChannelCount: 1,
        outputChannelCount: 0,
        channelCount: 1,
        supportsHardwareInputVolume: false,
        supportsHardwareInputMute: true,
        inputVolumePercent: 100,
        isInputMuted: true
    )
    let reader = MockInputHardwareCatalogReader(endpoints: [airpods], allowNativeInputMute: true)
    let monitor = SystemAudioOutputMonitor(
        reader: MockOutputReaderForCache(defaultInfo: nil),
        catalogReader: reader,
        attachCoreAudioCatalogListeners: false
    )

    let reportedEvents = LockedBox<[(String, Int, Bool)]>([])
    monitor.onExternalHardwareInputVolumeChange = { uid, vol, muted in
        reportedEvents.withLock { $0.append((uid, vol, muted)) }
    }

    // 1. AirPods one-way unmute writes writeHardwareInputMute(701, false) without touching writeHardwareInputVolume
    halAssert(
        monitor.setHardwareInputMute(deviceUid: airpods.deviceUid, muted: false, restoreVolumePercent: 85, nowMs: 1_000),
        "One-way hardware input unmute on AirPods must succeed"
    )
    halAssert(
        reader.writtenInputMutes.count == 1 && reader.writtenInputMutes[0].0 == 701 && reader.writtenInputMutes[0].1 == false,
        "Expected exactly one writeHardwareInputMute(701, false)"
    )
    halAssert(reader.writtenInputVolumes.isEmpty, "AirPods without input volume must not write hardware input volume")
    halAssert(
        monitor.cachedAllEndpoints.first(where: { $0.deviceUid == airpods.deviceUid })?.isInputMuted == false,
        "Cached endpoint isInputMuted must be updated to false after one-way unmute"
    )

    // 2. SelfWriteEchoGuard volume-only token (targetMuted == nil) must NEVER swallow observedMuted == true
    let echoGuard = SelfWriteEchoGuard(windowMs: 250, tolerancePercent: 2)
    echoGuard.recordSelfWrite(deviceUid: airpods.deviceUid, targetVolumePercent: 50, targetMuted: nil, nowMs: 2_000)
    halAssert(
        !echoGuard.shouldSuppressNotification(deviceUid: airpods.deviceUid, observedVolumePercent: 50, observedMuted: true, nowMs: 2_040),
        "Volume-only self-write token must NEVER swallow observedMuted == true"
    )
    halAssert(
        echoGuard.shouldSuppressNotification(deviceUid: airpods.deviceUid, observedVolumePercent: 50, observedMuted: false, nowMs: 2_040),
        "Volume-only self-write token must still suppress observedMuted == false within window"
    )

    // 3. Hardware input mute=true notification during unmute echo window must propagate for self-healing
    let propagated = monitor.handleObservedHardwareInputVolumeChange(
        deviceUid: airpods.deviceUid,
        observedVolumePercent: 100,
        observedMuted: true,
        nowMs: 1_200
    )
    halAssert(propagated, "Observed hardware mute=true must propagate to coordinator self-heal")
    halAssert(reportedEvents.withLock { $0.count == 1 && $0[0].2 == true }, "Expected muted=true callback")

    print("  ✓ [RC-3A] AirPods 单向硬件输入解静音、缓存同步与 EchoGuard 绝不吞没 observedMuted=true 单测通过")
}
