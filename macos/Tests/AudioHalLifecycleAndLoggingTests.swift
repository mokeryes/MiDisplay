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

    print("✅ 全部 6 项 AudioHalLifecycleAndLoggingTests 单元测试通过")
}
