import CoreAudio
import Foundation

// MARK: - OSStatus Formatting & Error Inspection

/// 允许 CoreAudio 错误类型向日志层暴露底层 `OSStatus`，统一输出 `0xHEX ('FourCC')`。
public protocol AudioOSStatusError: Error {
    var audioOSStatus: OSStatus? { get }
}

public enum AudioHalStatusFormatter {
    /// 将 CoreAudio `OSStatus` 格式化为 `0x73746F70 ('stop')`（若为 4 字节可打印 ASCII）或 `0xFFFFD59D (-10851)`。
    public static func formatOSStatus(_ status: OSStatus) -> String {
        let bits = UInt32(bitPattern: status)
        let hex = String(format: "0x%08X", bits)
        if let fourCC = printableFourCC(bits) {
            return "\(hex) ('\(fourCC)')"
        }
        return "\(hex) (\(status))"
    }

    public static func printableFourCC(_ bits: UInt32) -> String? {
        let b0 = UInt8((bits >> 24) & 0xFF)
        let b1 = UInt8((bits >> 16) & 0xFF)
        let b2 = UInt8((bits >> 8) & 0xFF)
        let b3 = UInt8(bits & 0xFF)
        let bytes = [b0, b1, b2, b3]
        guard bytes.allSatisfy({ $0 >= 0x20 && $0 <= 0x7E }) else {
            return nil
        }
        return String(bytes: bytes, encoding: .ascii)
    }

    public static func describeError(_ error: Error) -> String {
        if let statusErr = error as? AudioOSStatusError, let status = statusErr.audioOSStatus {
            let formatted = formatOSStatus(status)
            let base = String(describing: error)
            if base.contains(formatted) {
                return base
            }
            return "\(base) [status=\(formatted)]"
        }
        return String(describing: error)
    }

    /// 提取用于错误日志节流区分的稳定错误码/原因标签：优先返回格式化 `OSStatus`，否则返回稳定错误描述。
    public static func statusTag(for error: Error) -> String {
        if let statusErr = error as? AudioOSStatusError, let status = statusErr.audioOSStatus {
            return formatOSStatus(status)
        }
        return String(describing: error)
    }

    public static func elapsedMs(since startNanos: UInt64, nowNanos: UInt64 = DispatchTime.now().uptimeNanoseconds) -> Int {
        guard nowNanos >= startNanos else { return 0 }
        return Int((nowNanos - startNanos) / 1_000_000)
    }
}

// MARK: - Repeat-Failure Log Throttler & [Audio] Diagnostics Logger

public struct AudioLogThrottleDecision: Equatable, Sendable {
    public let shouldEmit: Bool
    public let suppressedCount: Int
}

/// 线程安全的重复日志节流器：首次立即放行，窗口期内相同 key 的重复失败计数折叠，窗口到期后携带折叠次数再次输出。
public final class AudioLogThrottler: @unchecked Sendable {
    private struct Bucket {
        var lastEmitTime: TimeInterval
        var suppressedCount: Int
    }

    private let lock = NSLock()
    private let nowProvider: () -> TimeInterval
    private var buckets: [String: Bucket] = [:]

    public init(nowProvider: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }) {
        self.nowProvider = nowProvider
    }

    public func evaluate(key: String, minInterval: TimeInterval) -> AudioLogThrottleDecision {
        let now = nowProvider()
        lock.lock()
        defer { lock.unlock() }

        guard var bucket = buckets[key] else {
            buckets[key] = Bucket(lastEmitTime: now, suppressedCount: 0)
            return AudioLogThrottleDecision(shouldEmit: true, suppressedCount: 0)
        }

        if now - bucket.lastEmitTime >= max(0.0, minInterval) {
            let suppressed = bucket.suppressedCount
            bucket.lastEmitTime = now
            bucket.suppressedCount = 0
            buckets[key] = bucket
            return AudioLogThrottleDecision(shouldEmit: true, suppressedCount: suppressed)
        }

        bucket.suppressedCount += 1
        buckets[key] = bucket
        return AudioLogThrottleDecision(shouldEmit: false, suppressedCount: bucket.suppressedCount)
    }

    public func reset(key: String) {
        lock.lock()
        buckets.removeValue(forKey: key)
        lock.unlock()
    }

    public func reset(prefix: String) {
        lock.lock()
        buckets = buckets.filter { !$0.key.hasPrefix(prefix) }
        lock.unlock()
    }

    public func resetAll() {
        lock.lock()
        buckets.removeAll()
        lock.unlock()
    }
}

/// 统一 `[Audio]` 诊断日志出口：默认写入 `AppLogger.shared`（落盘至 `midisplay.log` 并镜像 os.Logger），
/// 并支持测试注入 sink 与节流重复错误。
public enum AudioDiagnosticsLog {
    public enum Level: String, Equatable, Sendable {
        case info = "INFO"
        case warning = "WARN"
        case error = "ERROR"
    }

    public typealias Sink = @Sendable (Level, String) -> Void

    private static let lock = NSLock()
    private static var customSink: Sink?
    private static var defaultThrottler = AudioLogThrottler()

    public static func setCustomSink(_ sink: Sink?, throttler: AudioLogThrottler? = nil) {
        lock.lock()
        customSink = sink
        if let throttler {
            defaultThrottler = throttler
        } else {
            defaultThrottler.resetAll()
        }
        lock.unlock()
    }

    public static func resetThrottle(key: String) {
        lock.lock()
        let t = defaultThrottler
        lock.unlock()
        t.reset(key: key)
    }

    public static func resetThrottle(prefix: String) {
        lock.lock()
        let t = defaultThrottler
        lock.unlock()
        t.reset(prefix: prefix)
    }

    public static func info(_ message: @autoclosure () -> String) {
        emit(level: .info, message: message())
    }

    public static func warn(_ message: @autoclosure () -> String) {
        emit(level: .warning, message: message())
    }

    public static func error(_ message: @autoclosure () -> String) {
        emit(level: .error, message: message())
    }

    public static func throttledWarn(
        key: String,
        minInterval: TimeInterval = 15.0,
        _ messageBuilder: (Int) -> String
    ) {
        lock.lock()
        let throttler = defaultThrottler
        lock.unlock()

        let decision = throttler.evaluate(key: key, minInterval: minInterval)
        guard decision.shouldEmit else { return }
        emit(level: .warning, message: messageBuilder(decision.suppressedCount))
    }

    public static func throttledError(
        key: String,
        minInterval: TimeInterval = 15.0,
        _ messageBuilder: (Int) -> String
    ) {
        lock.lock()
        let throttler = defaultThrottler
        lock.unlock()

        let decision = throttler.evaluate(key: key, minInterval: minInterval)
        guard decision.shouldEmit else { return }
        emit(level: .error, message: messageBuilder(decision.suppressedCount))
    }

    private static func emit(level: Level, message: String) {
        let prefixed = message.hasPrefix("[Audio]") ? message : "[Audio] \(message)"
        lock.lock()
        let sink = customSink
        lock.unlock()

        if let sink {
            sink(level, prefixed)
            return
        }

        switch level {
        case .info:
            AppLogger.shared.info(prefixed, category: .app)
        case .warning:
            AppLogger.shared.warning(prefixed, category: .app)
        case .error:
            AppLogger.shared.error(prefixed, category: .app)
        }
    }
}

// MARK: - Exponential Failure Backoff Tracker

public struct AudioFailureBackoffOutcome: Equatable, Sendable {
    public let failureCount: Int
    public let cooldownSeconds: TimeInterval
}

/// 线程安全的音频端点/组件指数退避冷却追踪器（默认 `2s -> 4s -> 8s -> 16s -> 32s` 上限），
/// 避免休眠/未就绪 HAL 设备在周期性协调中被反复重试卡死。
public final class AudioFailureBackoffTracker: @unchecked Sendable {
    private struct Entry {
        var failureCount: Int
        var lastFailureTime: TimeInterval
        var nextAllowedTime: TimeInterval
        var lastErrorDescription: String
    }

    public let baseDelay: TimeInterval
    public let maxDelay: TimeInterval

    private let lock = NSLock()
    private let nowProvider: () -> TimeInterval
    private var entries: [String: Entry] = [:]

    public init(
        baseDelay: TimeInterval = 2.0,
        maxDelay: TimeInterval = 32.0,
        nowProvider: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }
    ) {
        self.baseDelay = max(0.1, baseDelay)
        self.maxDelay = max(self.baseDelay, maxDelay)
        self.nowProvider = nowProvider
    }

    public func canAttempt(key: String) -> Bool {
        let now = nowProvider()
        lock.lock()
        defer { lock.unlock() }
        guard let entry = entries[key] else { return true }
        return now >= entry.nextAllowedTime
    }

    public func remainingCooldownSeconds(key: String) -> TimeInterval {
        let now = nowProvider()
        lock.lock()
        defer { lock.unlock() }
        guard let entry = entries[key] else { return 0.0 }
        return max(0.0, entry.nextAllowedTime - now)
    }

    /// 返回给定组件 key 集合中最小的正剩余冷却时间（秒），供自动重试定时器精确调度；若均无冷却中项则返回 `nil`。
    public func minRemainingCooldown(for keys: [String], now: TimeInterval? = nil) -> TimeInterval? {
        let current = now ?? nowProvider()
        lock.lock()
        defer { lock.unlock() }
        var minRem: TimeInterval?
        for key in keys {
            guard let entry = entries[key] else { continue }
            let rem = entry.nextAllowedTime - current
            if rem > 0.0 {
                if let existing = minRem {
                    if rem < existing { minRem = rem }
                } else {
                    minRem = rem
                }
            }
        }
        return minRem
    }

    /// 返回给定组件 key 集合中是否存在“此前失败过且冷却已到期、待重试”的条目。
    public func hasExpiredDegradedEntry(for keys: [String], now: TimeInterval? = nil) -> Bool {
        let current = now ?? nowProvider()
        lock.lock()
        defer { lock.unlock() }
        for key in keys {
            if let entry = entries[key], current >= entry.nextAllowedTime {
                return true
            }
        }
        return false
    }

    public func failureCount(key: String) -> Int {
        lock.lock()
        defer { lock.unlock() }
        return entries[key]?.failureCount ?? 0
    }

    public func isDegraded(key: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return (entries[key]?.failureCount ?? 0) > 0
    }

    public func lastErrorDescription(key: String) -> String? {
        lock.lock()
        defer { lock.unlock() }
        return entries[key]?.lastErrorDescription
    }

    @discardableResult
    public func recordFailure(key: String, errorDescription: String) -> AudioFailureBackoffOutcome {
        let now = nowProvider()
        lock.lock()
        defer { lock.unlock() }

        let nextCount = (entries[key]?.failureCount ?? 0) + 1
        let exponent = min(nextCount - 1, 10)
        let cooldown = min(maxDelay, baseDelay * pow(2.0, Double(exponent)))
        entries[key] = Entry(
            failureCount: nextCount,
            lastFailureTime: now,
            nextAllowedTime: now + cooldown,
            lastErrorDescription: errorDescription
        )
        return AudioFailureBackoffOutcome(failureCount: nextCount, cooldownSeconds: cooldown)
    }

    /// 成功后清除退避状态；返回 `true` 表示此前处于降级/退避态（便于记录恢复日志）。
    @discardableResult
    public func recordSuccess(key: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return entries.removeValue(forKey: key) != nil
    }

    @discardableResult
    public func reset(key: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return entries.removeValue(forKey: key) != nil
    }

    @discardableResult
    public func reset(prefix: String) -> Int {
        lock.lock()
        defer { lock.unlock() }
        let matching = entries.keys.filter { $0.hasPrefix(prefix) }
        for key in matching {
            entries.removeValue(forKey: key)
        }
        return matching.count
    }

    public func resetAll() {
        lock.lock()
        entries.removeAll()
        lock.unlock()
    }
}

// MARK: - Dedicated Serial HAL Lifecycle Executor with Generation Guard

/// 专用串行音频 HAL 生命周期队列：
/// - 所有可能阻塞 CoreAudio HAL（`AudioOutputUnitStart/Stop`、`ProcessTap` 启停、设备重配）的操作均在专用串行队列执行，绝不阻塞调用线程（`@MainActor`）；
/// - 内置单调递增 `generation`（epoch）守卫：设备快速切换或退出时，排队中或执行中的旧代任务自动识别过期并安全丢弃/回滚，绝不覆盖新状态；
/// - `enqueueCleanup` 始终按序执行，确保旧资源与停止/退出清理无死锁、无竞态。
public final class AudioHalLifecycleExecutor: @unchecked Sendable {
    public let queue: DispatchQueue
    private let labelPrefix: String
    private let qos: DispatchQoS
    private let lock = NSLock()
    private var _generation: UInt64 = 0
    private var _isShutDown: Bool = false
    /// 按设备 UID 隔离的独立串行队列与代际，防止单个异常 HDMI/DP 设备的 10 秒 `AudioOutputUnitStart` 超时
    /// 阻塞 `ProcessTap`、麦克风或其他健康输出设备的启停。
    private var deviceQueues: [String: DispatchQueue] = [:]
    private var deviceGenerations: [String: UInt64] = [:]

    public init(
        label: String = "com.midisplay.audio-hal-lifecycle",
        qos: DispatchQoS = .userInitiated
    ) {
        self.labelPrefix = label
        self.qos = qos
        self.queue = DispatchQueue(label: label, qos: qos)
    }

    private func deviceQueueLocked(for deviceKey: String) -> DispatchQueue {
        if let existing = deviceQueues[deviceKey] {
            return existing
        }
        let sanitized = deviceKey.isEmpty ? "default" : deviceKey
        let q = DispatchQueue(label: "\(labelPrefix).dev.\(sanitized)", qos: qos)
        deviceQueues[deviceKey] = q
        return q
    }

    public var currentGeneration: UInt64 {
        lock.lock()
        defer { lock.unlock() }
        return _generation
    }

    public var isShutDown: Bool {
        lock.lock()
        defer { lock.unlock() }
        return _isShutDown
    }

    @discardableResult
    public func advanceGeneration() -> UInt64 {
        lock.lock()
        _generation &+= 1
        let gen = _generation
        lock.unlock()
        return gen
    }

    public func isCurrent(_ generation: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return !_isShutDown && _generation == generation
    }

    public func isDeviceCurrent(deviceKey: String, _ deviceGeneration: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return !_isShutDown && deviceGenerations[deviceKey] == deviceGeneration
    }

    /// 推进单设备 generation，使该设备所有排队中/在途的启动任务立即感知过期并丢弃。
    @discardableResult
    public func cancelDevice(deviceKey: String) -> UInt64 {
        lock.lock()
        let next = (deviceGenerations[deviceKey] ?? 0) &+ 1
        deviceGenerations[deviceKey] = next
        lock.unlock()
        return next
    }

    /// 推进全部已追踪设备的 generation（例如切入 DirectHardwareBypass）。
    public func cancelAllDevices() {
        lock.lock()
        for key in deviceGenerations.keys {
            deviceGenerations[key] = (deviceGenerations[key] ?? 0) &+ 1
        }
        lock.unlock()
    }

    /// 在设备专属串行队列派发最新启停任务：同一设备严格串行杜绝双 AUHAL 并发，不同设备互不阻塞。
    @discardableResult
    public func enqueueDeviceLatest(
        deviceKey: String,
        onSkippedStale: (@Sendable (UInt64) -> Void)? = nil,
        _ work: @escaping @Sendable (_ deviceGeneration: UInt64, _ isDeviceCurrent: @escaping @Sendable () -> Bool) -> Void
    ) -> UInt64 {
        lock.lock()
        if _isShutDown {
            let gen = deviceGenerations[deviceKey] ?? 0
            lock.unlock()
            onSkippedStale?(gen)
            return gen
        }
        let nextGen = (deviceGenerations[deviceKey] ?? 0) &+ 1
        deviceGenerations[deviceKey] = nextGen
        let devQueue = deviceQueueLocked(for: deviceKey)
        lock.unlock()

        devQueue.async { [weak self] in
            guard let self else { return }
            guard self.isDeviceCurrent(deviceKey: deviceKey, nextGen) else {
                onSkippedStale?(nextGen)
                return
            }
            let checkCurrent: @Sendable () -> Bool = { [weak self] in
                self?.isDeviceCurrent(deviceKey: deviceKey, nextGen) ?? false
            }
            work(nextGen, checkCurrent)
        }
        return nextGen
    }

    /// 在设备专属串行队列执行不可跳过的清理/停流任务，与同设备启动严格有序且不阻塞其他设备或全局队列。
    public func enqueueDeviceCleanup(deviceKey: String, _ work: @escaping @Sendable () -> Void) {
        lock.lock()
        let devQueue = deviceQueueLocked(for: deviceKey)
        lock.unlock()
        devQueue.async {
            work()
        }
    }

    /// 标记进入关闭态并推进 generation（使所有排队/在途任务失效），随后异步执行收尾清理，绝不阻塞调用方。
    @discardableResult
    public func shutdownAsync(cleanup: @escaping @Sendable () -> Void) -> UInt64 {
        lock.lock()
        _isShutDown = true
        _generation &+= 1
        for key in deviceGenerations.keys {
            deviceGenerations[key] = (deviceGenerations[key] ?? 0) &+ 1
        }
        let gen = _generation
        lock.unlock()

        queue.async {
            cleanup()
        }
        return gen
    }

    /// 退出关闭态（用于重新 `start()` 复用执行器）。
    @discardableResult
    public func reopen() -> UInt64 {
        lock.lock()
        _isShutDown = false
        _generation &+= 1
        let gen = _generation
        lock.unlock()
        return gen
    }

    /// 推进 generation 并向串行 HAL 队列派发最新协调任务；若轮到执行时已有更新代任务入队，则零成本跳过。
    @discardableResult
    public func enqueueLatest(
        onSkippedStale: (@Sendable (UInt64) -> Void)? = nil,
        _ work: @escaping @Sendable (_ generation: UInt64, _ isCurrent: @escaping @Sendable () -> Bool) -> Void
    ) -> UInt64 {
        lock.lock()
        if _isShutDown {
            let gen = _generation
            lock.unlock()
            onSkippedStale?(gen)
            return gen
        }
        _generation &+= 1
        let myGen = _generation
        lock.unlock()

        queue.async { [weak self] in
            guard let self else { return }
            guard self.isCurrent(myGen) else {
                onSkippedStale?(myGen)
                return
            }
            let checkCurrent: @Sendable () -> Bool = { [weak self] in
                self?.isCurrent(myGen) ?? false
            }
            work(myGen, checkCurrent)
        }
        return myGen
    }

    /// 派发不可跳过的异步清理/停止任务（始终在串行 HAL 队列有序执行，绝不阻塞调用方）。
    public func enqueueCleanup(_ work: @escaping @Sendable () -> Void) {
        queue.async {
            work()
        }
    }

    /// 仅用于单元测试等待队列排空；生产代码禁止在 `@MainActor` 调用。
    @discardableResult
    public func waitUntilIdle(timeout: TimeInterval = 5.0) -> Bool {
        let sem = DispatchSemaphore(value: 0)
        queue.async {
            sem.signal()
        }
        return sem.wait(timeout: .now() + timeout) == .success
    }
}

// MARK: - Hardware Topology Signature (Debounce Pure Gain Changes / Zero Generation Churn)

/// 单个目标定向输出 Sink 的硬件拓扑规格（不含纯软件音量/增益数值）。
public struct AudioHalSinkTopologySpec: Equatable, Hashable, Sendable {
    public let globalId: String
    public let deviceId: AudioDeviceID
    public let channelCount: Int
    public let isLoudspeaker: Bool

    public init(
        globalId: String,
        deviceId: AudioDeviceID,
        channelCount: Int,
        isLoudspeaker: Bool
    ) {
        self.globalId = globalId
        self.deviceId = deviceId
        self.channelCount = channelCount
        self.isLoudspeaker = isLoudspeaker
    }
}

/// CoreAudio HAL 硬件拓扑签名（不含纯软件音量/增益数值）：
/// 只要签名不变且无退避到期项，`AudioMixerCoordinator` 仅做无锁增益与 UDP 订阅更新，不推进 `halExecutor` generation。
public struct AudioHalTopologySignature: Equatable, Hashable, Sendable {
    public let bypass: Bool
    public let wantProcessTap: Bool
    public let suppressNativeDirectOut: Bool
    public let targetSinks: [AudioHalSinkTopologySpec]
    public let wantLocalMicCapture: Bool
    public let localMicDeviceId: AudioDeviceID?
    public let wantVirtualMicBridge: Bool
    public let virtualMicDeviceUid: String?

    public init(
        bypass: Bool,
        wantProcessTap: Bool,
        suppressNativeDirectOut: Bool,
        targetSinks: [AudioHalSinkTopologySpec],
        wantLocalMicCapture: Bool,
        localMicDeviceId: AudioDeviceID?,
        wantVirtualMicBridge: Bool,
        virtualMicDeviceUid: String?
    ) {
        self.bypass = bypass
        self.wantProcessTap = wantProcessTap
        self.suppressNativeDirectOut = suppressNativeDirectOut
        self.targetSinks = targetSinks.sorted {
            if $0.globalId != $1.globalId { return $0.globalId < $1.globalId }
            return $0.deviceId < $1.deviceId
        }
        self.wantLocalMicCapture = wantLocalMicCapture
        self.localMicDeviceId = localMicDeviceId
        self.wantVirtualMicBridge = wantVirtualMicBridge
        self.virtualMicDeviceUid = virtualMicDeviceUid
    }
}

// MARK: - Telemetry Heartbeat Formatter & Control-Plane Subscription Log Dedup

/// 活跃期 30s 周期音频遥测快照（只读数据载体，用于生成单行 `[Audio] telemetry 30s:` 日志）。
public struct AudioTelemetryHeartbeatSnapshot: Equatable, Sendable {
    public let mode: String
    public let boundPort: UInt16
    public let activeSinkCount: Int
    public let txPackets: UInt64
    public let rxPackets: UInt64
    public let txDtxHeartbeats: UInt64
    public let rxAuthDrops: UInt64
    public let rxUnknownPeerDrops: UInt64
    public let plcFrames: UInt64
    public let lateDrops: UInt64
    public let jitterMs: Double
    public let captureCallbacks: UInt64
    public let captureNonZeroCallbacks: UInt64
    public let sinkUnderruns: UInt64
    public let aecActive: Bool
    public let txMicPackets: UInt64
    public let rxMicPackets: UInt64
    public let micNonZeroFrames: UInt64
    public let micTotalFrames: UInt64

    public var isBypass: Bool {
        mode.lowercased() == "bypass"
    }

    public init(
        mode: String,
        boundPort: UInt16,
        activeSinkCount: Int,
        txPackets: UInt64,
        rxPackets: UInt64,
        txDtxHeartbeats: UInt64,
        rxAuthDrops: UInt64,
        rxUnknownPeerDrops: UInt64,
        plcFrames: UInt64,
        jitterMs: Double,
        captureCallbacks: UInt64,
        captureNonZeroCallbacks: UInt64,
        sinkUnderruns: UInt64,
        aecActive: Bool,
        txMicPackets: UInt64 = 0,
        rxMicPackets: UInt64 = 0,
        micNonZeroFrames: UInt64 = 0,
        micTotalFrames: UInt64 = 0,
        lateDrops: UInt64 = 0
    ) {
        self.mode = mode
        self.boundPort = boundPort
        self.activeSinkCount = activeSinkCount
        self.txPackets = txPackets
        self.rxPackets = rxPackets
        self.txDtxHeartbeats = txDtxHeartbeats
        self.rxAuthDrops = rxAuthDrops
        self.rxUnknownPeerDrops = rxUnknownPeerDrops
        self.plcFrames = plcFrames
        self.lateDrops = lateDrops
        self.jitterMs = jitterMs
        self.captureCallbacks = captureCallbacks
        self.captureNonZeroCallbacks = captureNonZeroCallbacks
        self.sinkUnderruns = sinkUnderruns
        self.aecActive = aecActive
        self.txMicPackets = txMicPackets
        self.rxMicPackets = rxMicPackets
        self.micNonZeroFrames = micNonZeroFrames
        self.micTotalFrames = micTotalFrames
    }
}

/// 纯逻辑 30s 遥测心跳格式化器：空闲期（bypass 且无任何活跃 Sink 或收发/丢包增量）返回 `nil` 保证零噪音。
public enum AudioTelemetryHeartbeatFormatter {
    public static func format(
        current: AudioTelemetryHeartbeatSnapshot,
        previous: AudioTelemetryHeartbeatSnapshot?
    ) -> String? {
        let deltaTx = counterDelta(current.txPackets, previous?.txPackets)
        let deltaRx = counterDelta(current.rxPackets, previous?.rxPackets)
        let deltaDtx = counterDelta(current.txDtxHeartbeats, previous?.txDtxHeartbeats)
        let deltaAuthDrop = counterDelta(current.rxAuthDrops, previous?.rxAuthDrops)
        let deltaUnknownDrop = counterDelta(current.rxUnknownPeerDrops, previous?.rxUnknownPeerDrops)
        let deltaMicFrames = counterDelta(current.micTotalFrames, previous?.micTotalFrames)
        let deltaLateDrops = counterDelta(current.lateDrops, previous?.lateDrops)

        let isActive = current.activeSinkCount > 0
            || deltaTx > 0
            || deltaRx > 0
            || deltaDtx > 0
            || deltaAuthDrop > 0
            || deltaUnknownDrop > 0
            || deltaMicFrames > 0
            || deltaLateDrops > 0
            || !current.isBypass
        guard isActive else { return nil }

        let jitterText = String(format: "%.2f", current.jitterMs.isFinite ? current.jitterMs : 0.0)
        return "telemetry 30s: mode=\(current.mode) port=\(current.boundPort) sinks=\(current.activeSinkCount) txPkt=\(current.txPackets)(+\(deltaTx)) rxPkt=\(current.rxPackets)(+\(deltaRx)) dtx=\(current.txDtxHeartbeats) authDrop=\(current.rxAuthDrops) unknownDrop=\(current.rxUnknownPeerDrops) plc=\(current.plcFrames) jitterMs=\(jitterText) lateDrop=\(current.lateDrops) capNonZero=\(current.captureNonZeroCallbacks)/\(current.captureCallbacks) sinkUnderrun=\(current.sinkUnderruns) aec=\(current.aecActive) micTx=\(current.txMicPackets) micRx=\(current.rxMicPackets) micNonZero=\(current.micNonZeroFrames)/\(current.micTotalFrames)"
    }

    private static func counterDelta(_ current: UInt64, _ previous: UInt64?) -> UInt64 {
        guard let previous, current >= previous else { return current }
        return current - previous
    }
}

public struct AudioSubscriptionLogKey: Equatable, Hashable, Sendable {
    public let peerId: String
    public let wantSystemAudio: Bool
    public let wantActiveMic: Bool

    public init(peerId: String, wantSystemAudio: Bool, wantActiveMic: Bool) {
        self.peerId = peerId
        self.wantSystemAudio = wantSystemAudio
        self.wantActiveMic = wantActiveMic
    }
}

/// 控制面 `0x45` 订阅变更去重辅助：仅当 `(peerId, wantSystemAudio, wantActiveMic)` 相对上次发送/接收变化时输出日志文本。
public struct AudioSubscriptionLogDeduplicator: Sendable {
    private var lastTxByPeer: [String: AudioSubscriptionLogKey] = [:]
    private var lastRxByPeer: [String: AudioSubscriptionLogKey] = [:]

    public init() {}

    public mutating func logMessageIfChanged(
        direction: String,
        peerId: String,
        wantSystemAudio: Bool,
        wantActiveMic: Bool
    ) -> String? {
        let key = AudioSubscriptionLogKey(
            peerId: peerId,
            wantSystemAudio: wantSystemAudio,
            wantActiveMic: wantActiveMic
        )
        if direction == "tx" {
            guard lastTxByPeer[peerId] != key else { return nil }
            lastTxByPeer[peerId] = key
        } else {
            guard lastRxByPeer[peerId] != key else { return nil }
            lastRxByPeer[peerId] = key
        }
        return "ctrl \(direction) 0x45 sub peer=\(peerId) wantSys=\(wantSystemAudio) wantMic=\(wantActiveMic)"
    }

    public mutating func reset() {
        lastTxByPeer.removeAll()
        lastRxByPeer.removeAll()
    }
}

// MARK: - Default Input Device Takeover, WAL Crash Recovery & Synchronous Restore (1.1)

public struct DefaultInputReconcileRequest: Equatable, Sendable {
    public let activeMicHostId: String?
    public let activeMicPlatformUid: String?
    public let localHostId: String
    public let micMuted: Bool
    public let localMacReceives: Bool
    public let virtualMicAvailable: Bool
    public let virtualMicRunning: Bool
    public let virtualMicUid: String?

    public init(
        activeMicHostId: String?,
        activeMicPlatformUid: String?,
        localHostId: String,
        micMuted: Bool,
        localMacReceives: Bool,
        virtualMicAvailable: Bool,
        virtualMicRunning: Bool,
        virtualMicUid: String?
    ) {
        self.activeMicHostId = activeMicHostId
        self.activeMicPlatformUid = activeMicPlatformUid
        self.localHostId = localHostId
        self.micMuted = micMuted
        self.localMacReceives = localMacReceives
        self.virtualMicAvailable = virtualMicAvailable
        self.virtualMicRunning = virtualMicRunning
        self.virtualMicUid = virtualMicUid
    }
}

public enum DefaultInputReconcileOutcome: Equatable, Sendable {
    case unchanged
    case switchedTo(targetUid: String, savedOriginalUid: String?)
    case restored(targetUid: String, usedFallback: Bool)
    case clearedWalOnly
}

/// 串行运行于 `hardwareControlQueue` 的 macOS 默认输入设备接管与 WAL 崩溃恢复状态机（纯 Core、可 100% 注入单测）：
/// - 远端麦给本机 Mac `+` 且本机有虚拟麦驱动时，接管系统默认输入为虚拟麦；
/// - 本机麦仅分发给远端时（`localMacReceives == false`）绝不乱切 macOS 默认输入；
/// - 首次接管将原非虚拟默认输入写入内存与 `UserDefaults("midisplay.audio.crashRecoveryDefaultInputUid")` WAL；
/// - 停用/静音/断连/退出同步还原原默认输入（原设备已拔出时回退首台在线非虚拟本机输入）并清 WAL；
/// - 启动时自动清理上次崩溃遗留虚拟默认输入。
public final class MacDefaultInputDeviceReconciler: @unchecked Sendable {
    public static let crashRecoveryWalKey = "midisplay.audio.crashRecoveryDefaultInputUid"

    private let lock = NSLock()
    private let readCurrentDefaultInputUid: () -> String?
    private let setDefaultInputUid: (String) -> Bool
    private let isVirtualLoopbackUid: (String) -> Bool
    private let onlineNonVirtualInputUids: () -> [String]
    private let walRead: () -> String?
    private let walWrite: (String?) -> Void

    private var _savedOriginalDefaultInputUid: String?
    public var savedOriginalDefaultInputUid: String? {
        lock.lock()
        defer { lock.unlock() }
        return _savedOriginalDefaultInputUid
    }

    public init(
        readCurrentDefaultInputUid: @escaping () -> String?,
        setDefaultInputUid: @escaping (String) -> Bool,
        isVirtualLoopbackUid: @escaping (String) -> Bool,
        onlineNonVirtualInputUids: @escaping () -> [String],
        walRead: @escaping () -> String? = {
            UserDefaults.standard.string(forKey: MacDefaultInputDeviceReconciler.crashRecoveryWalKey)
        },
        walWrite: @escaping (String?) -> Void = { value in
            if let value, !value.isEmpty {
                UserDefaults.standard.set(value, forKey: MacDefaultInputDeviceReconciler.crashRecoveryWalKey)
            } else {
                UserDefaults.standard.removeObject(forKey: MacDefaultInputDeviceReconciler.crashRecoveryWalKey)
            }
        }
    ) {
        self.readCurrentDefaultInputUid = readCurrentDefaultInputUid
        self.setDefaultInputUid = setDefaultInputUid
        self.isVirtualLoopbackUid = isVirtualLoopbackUid
        self.onlineNonVirtualInputUids = onlineNonVirtualInputUids
        self.walRead = walRead
        self.walWrite = walWrite
    }

    public static func computeDesiredInputUid(for request: DefaultInputReconcileRequest) -> String? {
        guard let micHostId = request.activeMicHostId,
              !micHostId.isEmpty,
              let micUid = request.activeMicPlatformUid,
              !micUid.isEmpty,
              request.localMacReceives,
              !request.micMuted else {
            return nil
        }
        if micHostId != request.localHostId {
            guard request.virtualMicAvailable,
                  let vUid = request.virtualMicUid,
                  !vUid.isEmpty else {
                return nil
            }
            return vUid
        } else {
            if request.virtualMicRunning,
               let vUid = request.virtualMicUid,
               !vUid.isEmpty {
                return vUid
            }
            return micUid
        }
    }

    /// 启动时检测上次进程异常崩溃遗留的 WAL：若当前系统默认输入仍为虚拟回环设备，立即自动还原并清 WAL。
    @discardableResult
    public func recoverFromCrashIfNeeded() -> DefaultInputReconcileOutcome {
        lock.lock()
        defer { lock.unlock() }
        guard let walUid = walRead(), !walUid.isEmpty else {
            return .unchanged
        }
        let currentUid = readCurrentDefaultInputUid()
        if let currentUid, isVirtualLoopbackUid(currentUid) {
            let outcome = restoreTargetLocked(preferredUid: walUid)
            _savedOriginalDefaultInputUid = nil
            walWrite(nil)
            return outcome
        }
        _savedOriginalDefaultInputUid = nil
        walWrite(nil)
        return .clearedWalOnly
    }

    /// 按最新路由快照协调 macOS 系统默认输入设备。
    @discardableResult
    public func reconcile(_ request: DefaultInputReconcileRequest) -> DefaultInputReconcileOutcome {
        lock.lock()
        defer { lock.unlock() }
        if let desiredUid = Self.computeDesiredInputUid(for: request) {
            let currentUid = readCurrentDefaultInputUid()
            if currentUid == desiredUid {
                return .unchanged
            }
            if _savedOriginalDefaultInputUid == nil,
               let currentUid,
               !currentUid.isEmpty,
               !isVirtualLoopbackUid(currentUid) {
                _savedOriginalDefaultInputUid = currentUid
                walWrite(currentUid)
            }
            if setDefaultInputUid(desiredUid) {
                return .switchedTo(targetUid: desiredUid, savedOriginalUid: _savedOriginalDefaultInputUid)
            }
            return .unchanged
        } else {
            return restoreOriginalIfTakenOverLocked()
        }
    }

    /// 停用/静音/断连/退出时同步还原被接管前的原始默认输入设备，并清空 WAL。
    @discardableResult
    public func restoreOriginalIfTakenOver() -> DefaultInputReconcileOutcome {
        lock.lock()
        defer { lock.unlock() }
        return restoreOriginalIfTakenOverLocked()
    }

    private func restoreOriginalIfTakenOverLocked() -> DefaultInputReconcileOutcome {
        if let originalUid = _savedOriginalDefaultInputUid {
            let outcome = restoreTargetLocked(preferredUid: originalUid)
            _savedOriginalDefaultInputUid = nil
            walWrite(nil)
            return outcome
        }
        if let walUid = walRead(), !walUid.isEmpty {
            let currentUid = readCurrentDefaultInputUid()
            if let currentUid, isVirtualLoopbackUid(currentUid) {
                let outcome = restoreTargetLocked(preferredUid: walUid)
                walWrite(nil)
                return outcome
            }
            walWrite(nil)
            return .clearedWalOnly
        }
        return .unchanged
    }

    private func restoreTargetLocked(preferredUid: String) -> DefaultInputReconcileOutcome {
        let onlinePhysical = onlineNonVirtualInputUids().filter { !$0.isEmpty && !isVirtualLoopbackUid($0) }
        if !isVirtualLoopbackUid(preferredUid),
           onlinePhysical.contains(preferredUid),
           setDefaultInputUid(preferredUid) {
            return .restored(targetUid: preferredUid, usedFallback: false)
        }
        if let fallback = onlinePhysical.first, setDefaultInputUid(fallback) {
            return .restored(targetUid: fallback, usedFallback: true)
        }
        // Best-effort attempt with preferredUid even if snapshot was momentarily stale
        if !isVirtualLoopbackUid(preferredUid), setDefaultInputUid(preferredUid) {
            return .restored(targetUid: preferredUid, usedFallback: false)
        }
        return .clearedWalOnly
    }
}

// MARK: - Bluetooth HFP/A2DP 3.0s Profile Transition Protection Guard (1.5)

/// 蓝牙耳机启停麦克风时 HFP <-> A2DP 切换 3.0s 保护窗（按蓝牙设备 UID/MAC 前缀精确匹配同副耳机）：
/// 在保护窗内抑制防外放耳机断连误杀，避免 AirPods/蓝牙耳机切 eSCO 瞬间触发静音挂起。
public struct BluetoothProfileTransitionGuard: Equatable, Sendable {
    public static let defaultProtectionWindowSeconds: TimeInterval = 3.0

    private var protectedUntilByPrefix: [String: TimeInterval] = [:]

    public init() {}

    /// 提取蓝牙设备的规范化身份前缀（去除 `:input` / `:output` / `-input` / `-output` 后缀并统一 6 字节 MAC 十六进制）。
    public static func canonicalBluetoothPrefix(for deviceUid: String) -> String? {
        let trimmed = deviceUid.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !trimmed.isEmpty else { return nil }

        // Extract 6-byte MAC address pattern (xx-xx-xx-xx-xx-xx or xx:xx:xx:xx:xx:xx) if present
        let chars = Array(trimmed)
        if chars.count >= 17 {
            for start in 0...(chars.count - 17) {
                let sep = chars[start + 2]
                guard sep == "-" || sep == ":" else { continue }
                var valid = true
                var hexPairs: [String] = []
                hexPairs.reserveCapacity(6)
                for octet in 0..<6 {
                    let base = start + octet * 3
                    let c0 = chars[base]
                    let c1 = chars[base + 1]
                    guard c0.isHexDigit, c1.isHexDigit else {
                        valid = false
                        break
                    }
                    if octet < 5 && chars[base + 2] != sep {
                        valid = false
                        break
                    }
                    hexPairs.append(String([c0, c1]))
                }
                if valid {
                    return hexPairs.joined(separator: "-")
                }
            }
        }

        var base = trimmed
        for suffix in [":input", ":output", "-input", "-output", "_input", "_output"] {
            if base.hasSuffix(suffix) {
                base = String(base.dropLast(suffix.count))
                break
            }
        }
        return base.isEmpty ? nil : base
    }

    public mutating func arm(
        bluetoothDeviceUid: String,
        nowUptime: TimeInterval,
        windowSeconds: TimeInterval = BluetoothProfileTransitionGuard.defaultProtectionWindowSeconds
    ) {
        guard let prefix = Self.canonicalBluetoothPrefix(for: bluetoothDeviceUid) else { return }
        let until = nowUptime + max(0.0, windowSeconds)
        if let existing = protectedUntilByPrefix[prefix] {
            protectedUntilByPrefix[prefix] = max(existing, until)
        } else {
            protectedUntilByPrefix[prefix] = until
        }
    }

    public func isProtected(outputDeviceUid: String, nowUptime: TimeInterval) -> Bool {
        guard let prefix = Self.canonicalBluetoothPrefix(for: outputDeviceUid),
              let until = protectedUntilByPrefix[prefix] else {
            return false
        }
        return nowUptime <= until
    }

    public mutating func pruneExpired(nowUptime: TimeInterval) {
        protectedUntilByPrefix = protectedUntilByPrefix.filter { $0.value >= nowUptime }
    }

    public mutating func reset() {
        protectedUntilByPrefix.removeAll()
    }
}

// MARK: - Calibration Temporary Mic Selection & Post-Start Latency Resolution (2.3)

public struct CalibrationMicPlanSelection: Equatable, Sendable {
    public let deviceId: AudioDeviceID
    public let deviceUid: String
    public let isCalibrationOnlyTemporaryMic: Bool

    public init(
        deviceId: AudioDeviceID,
        deviceUid: String,
        isCalibrationOnlyTemporaryMic: Bool
    ) {
        self.deviceId = deviceId
        self.deviceUid = deviceUid
        self.isCalibrationOnlyTemporaryMic = isCalibrationOnlyTemporaryMic
    }
}

public enum CalibrationMicPlanSelector {
    /// 20ms Log-Chirp 声学延迟标定用本机物理麦选择策略：
    /// - 若当前已有在线且非虚拟的本机激活麦，可直接沿用其采集流；
    /// - 否则（含 `activeMicGlobalId == nil`、当前激活麦在远端或已静音/未路由）自动临时借用本机内置麦或首台在线非虚拟物理麦，
    ///   且标记 `isCalibrationOnlyTemporaryMic = true`（不改 `activeMicGlobalId`、不切默认输入、不发远端）。
    public static func selectLocalMicForCalibration(
        activeMicGlobalId: String?,
        activeMicAlreadyCapturingNormally: Bool,
        catalog: [AudioEndpointDescriptor],
        localEndpoints: [LocalAudioEndpointSnapshot],
        localHostId: String
    ) -> CalibrationMicPlanSelection? {
        let onlinePhysicalInputs = localEndpoints.filter {
            $0.isInput && !$0.isVirtualLoopback && !$0.isPrivateAggregate
        }
        guard !onlinePhysicalInputs.isEmpty else { return nil }

        if let activeMicGlobalId,
           let activeDesc = catalog.first(where: {
               $0.globalId == activeMicGlobalId && $0.isInput && $0.hostId == localHostId && $0.isOnline
           }),
           let activeEp = onlinePhysicalInputs.first(where: { $0.deviceUid == activeDesc.platformUid }) {
            return CalibrationMicPlanSelection(
                deviceId: activeEp.deviceId,
                deviceUid: activeEp.deviceUid,
                isCalibrationOnlyTemporaryMic: !activeMicAlreadyCapturingNormally
            )
        }

        if let builtInDesc = catalog.first(where: {
            $0.isInput && $0.hostId == localHostId && $0.isOnline && $0.kind == .builtInMic
        }), let builtInEp = onlinePhysicalInputs.first(where: { $0.deviceUid == builtInDesc.platformUid }) {
            return CalibrationMicPlanSelection(
                deviceId: builtInEp.deviceId,
                deviceUid: builtInEp.deviceUid,
                isCalibrationOnlyTemporaryMic: true
            )
        }

        if let builtInEp = onlinePhysicalInputs.first(where: { $0.inputKind == .builtInMic }) {
            return CalibrationMicPlanSelection(
                deviceId: builtInEp.deviceId,
                deviceUid: builtInEp.deviceUid,
                isCalibrationOnlyTemporaryMic: true
            )
        }

        let firstEp = onlinePhysicalInputs[0]
        return CalibrationMicPlanSelection(
            deviceId: firstEp.deviceId,
            deviceUid: firstEp.deviceUid,
            isCalibrationOnlyTemporaryMic: true
        )
    }

    /// 防止 `commitStartedLocalOutputSink` 使用启动前陈旧 `preStartLatencyUs` 覆盖启动后或监听器已探测出的最新硬件延迟。
    public static func resolveEffectivePostStartLatencyUs(
        preStartLatencyUs: UInt32,
        postStartLatencyUs: UInt32?,
        latestObservedLatencyUs: UInt32?
    ) -> UInt32 {
        if let latest = latestObservedLatencyUs, latest > 0 {
            return latest
        }
        if let postStart = postStartLatencyUs, postStart > 0 {
            return postStart
        }
        return preStartLatencyUs
    }
}
