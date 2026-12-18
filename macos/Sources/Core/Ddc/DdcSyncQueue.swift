import Foundation

// MARK: - DDC/CI 硬件 I2C 传输协议（支持单测内存桩与 arm64 / x86_64 双架构驱动）

protocol DdcI2CTransport: AnyObject {
    func writeI2C(chipAddress: UInt32, dataAddress: UInt32, data: [UInt8]) -> Bool
    func readI2C(chipAddress: UInt32, dataAddress: UInt32, length: Int) -> [UInt8]?
}

struct DdcSyncTiming: Equatable, Sendable {
    /// 同一显示器连续两次 I2C 操作之间的强制最小间隔（默认 50ms，严防 DDC 芯片锁死）
    var minOperationInterval: TimeInterval = 0.050
    /// GetVCP 发出后到读取应答前的稳定等待（MCCS 1.1 规范建议 ≥ 40ms）
    var readSettleDelay: TimeInterval = 0.040
    /// 单次 I2C 读操作的硬超时上限（默认 120ms，防挂死队列）
    var readTimeout: TimeInterval = 0.120
    /// SetVCP 写入重试次数
    var writeRetryCount: Int = 2
    /// GetVCP 读取重试次数
    var readRetryCount: Int = 2

    static let `default` = DdcSyncTiming()
}

enum DdcWriteOutcome: Equatable, Sendable {
    case succeeded(normalizedPercent: Int?, isBlindWrite: Bool)
    case superseded
    case failed
}

enum DdcReadOutcome: Equatable, Sendable {
    case reading(DdcVcpReading)
    case blindWriteCache(vcpCode: UInt8, normalizedPercent: Int)
    case unsupported(vcpCode: UInt8)
    case timedOut
    case failed
}

// MARK: - 盲写本地缓存降级状态机（纯逻辑，可 100% 确定性单测）

struct DdcBlindWriteState: Equatable, Sendable {
    /// 各 VCP 代码上报的最大值（默认 100；例如某些显示器亮度上限为 255 或 60）
    private(set) var reportedMaxValues: [UInt8: Int] = [:]
    /// 本地归一化缓存值（0...100），用于 GetVCP 超时/校验异常时无缝盲写降级
    private(set) var cachedNormalizedValues: [UInt8: Int] = [:]
    /// 已退化为盲写模式的 VCP 代码集合（SetVCP 成功但 GetVCP 失败/超时）
    private(set) var blindWriteVcpCodes: Set<UInt8> = []
    /// 连续 SetVCP I2C 写失败计数（用于判断是否需要整屏回退至软件 Gamma）
    private(set) var consecutiveWriteFailures: Int = 0

    func maxValue(for vcpCode: UInt8) -> Int {
        reportedMaxValues[vcpCode] ?? 100
    }

    func cachedValue(for vcpCode: UInt8) -> Int? {
        cachedNormalizedValues[vcpCode]
    }

    func isBlindWrite(for vcpCode: UInt8) -> Bool {
        blindWriteVcpCodes.contains(vcpCode)
    }

    @discardableResult
    mutating func recordReadSuccess(_ reading: DdcVcpReading) -> Int {
        let effectiveMax = reading.maxValue > 0 ? Int(reading.maxValue) : 100
        reportedMaxValues[reading.vcpCode] = effectiveMax
        let percent = DdcValueMapper.normalize(raw: Int(reading.currentValue), maxValue: effectiveMax)
        cachedNormalizedValues[reading.vcpCode] = percent
        blindWriteVcpCodes.remove(reading.vcpCode)
        consecutiveWriteFailures = 0
        return percent
    }

    mutating func recordReadFailure(for vcpCode: UInt8) -> Int? {
        if let cached = cachedNormalizedValues[vcpCode] {
            blindWriteVcpCodes.insert(vcpCode)
            return cached
        }
        return nil
    }

    @discardableResult
    mutating func recordWriteResult(
        vcpCode: UInt8,
        normalizedPercent: Int?,
        succeeded: Bool,
        readFailedOrUnsupported: Bool = false
    ) -> Bool {
        if succeeded {
            consecutiveWriteFailures = 0
            if let normalizedPercent {
                cachedNormalizedValues[vcpCode] = min(max(normalizedPercent, 0), 100)
            }
            if readFailedOrUnsupported {
                blindWriteVcpCodes.insert(vcpCode)
            }
            return true
        } else {
            consecutiveWriteFailures += 1
            return false
        }
    }
}

// MARK: - 单屏串行合并 DDC/CI 调度队列（最新值覆盖 + ≥50ms 强制限频 + 120ms 读超时 + 盲写降级）

final class DdcSyncQueue: @unchecked Sendable {
    private struct PendingWrite {
        let vcpCode: UInt8
        let rawValue: UInt16
        let normalizedPercent: Int?
        let completion: ((DdcWriteOutcome) -> Void)?
    }

    private struct PendingRead {
        let vcpCode: UInt8
        let completion: (DdcReadOutcome) -> Void
    }

    private let transport: DdcI2CTransport
    private let timing: DdcSyncTiming
    private let workerQueue: DispatchQueue
    private let readQueue: DispatchQueue
    private let callbackQueue: DispatchQueue
    private let nowProvider: () -> TimeInterval
    private let sleepProvider: (TimeInterval) -> Void

    private let lock = NSLock()
    private var pendingWrites: [UInt8: PendingWrite] = [:]
    private var pendingWriteOrder: [UInt8] = []
    private var pendingReads: [PendingRead] = []
    private var workerRunning = false
    private var isCancelled = false
    private var lastOperationTimestamp: TimeInterval = -.greatestFiniteMagnitude
    private var blindState = DdcBlindWriteState()

    /// I2C 连续写失败达到阈值时回调（可用于通知控制器回退软件 Gamma）
    var onPersistentWriteFailure: ((_ consecutiveFailures: Int) -> Void)?

    init(
        transport: DdcI2CTransport,
        timing: DdcSyncTiming = .default,
        label: String = "midisplay.ddc.sync",
        callbackQueue: DispatchQueue = .main,
        now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
        sleep: @escaping (TimeInterval) -> Void = { Thread.sleep(forTimeInterval: $0) }
    ) {
        self.transport = transport
        self.timing = timing
        self.workerQueue = DispatchQueue(label: "\(label).worker", qos: .userInitiated)
        self.readQueue = DispatchQueue(label: "\(label).read", qos: .userInitiated)
        self.callbackQueue = callbackQueue
        self.nowProvider = now
        self.sleepProvider = sleep
    }

    var currentBlindWriteState: DdcBlindWriteState {
        withLock { blindState }
    }

    func reportedMaxValue(for vcpCode: UInt8) -> Int {
        withLock { blindState.maxValue(for: vcpCode) }
    }

    func seedKnownMaxValue(_ maxValue: Int, for vcpCode: UInt8) {
        guard maxValue > 0 else { return }
        withLock {
            let existingPercent = blindState.cachedValue(for: vcpCode)
            let reading = DdcVcpReading(
                vcpCode: vcpCode,
                vcpType: 0,
                currentValue: DdcValueMapper.denormalize(percent: existingPercent ?? 50, maxValue: maxValue),
                maxValue: UInt16(min(maxValue, Int(UInt16.max)))
            )
            _ = blindState.recordReadSuccess(reading)
        }
    }

    func seedBlindWriteCache(vcpCode: UInt8, normalizedPercent: Int) {
        withLock {
            _ = blindState.recordWriteResult(
                vcpCode: vcpCode,
                normalizedPercent: normalizedPercent,
                succeeded: true,
                readFailedOrUnsupported: true
            )
        }
    }

    var isBusy: Bool {
        withLock { workerRunning || !pendingWriteOrder.isEmpty || !pendingReads.isEmpty }
    }

    /// 异步入队 SetVCP（同一 VCP 代码的新目标覆盖尚未执行的旧目标，彻底杜绝滑块/连按堆积 I2C）
    func enqueueSetVcp(
        code: UInt8,
        rawValue: UInt16,
        normalizedPercent: Int? = nil,
        completion: ((DdcWriteOutcome) -> Void)? = nil
    ) {
        var supersededCompletion: ((DdcWriteOutcome) -> Void)?
        let shouldStart: Bool = withLock {
            guard !isCancelled else { return false }
            if let existing = pendingWrites[code] {
                supersededCompletion = existing.completion
            } else {
                pendingWriteOrder.append(code)
            }
            pendingWrites[code] = PendingWrite(
                vcpCode: code,
                rawValue: rawValue,
                normalizedPercent: normalizedPercent,
                completion: completion
            )
            guard !workerRunning else { return false }
            workerRunning = true
            return true
        }

        if let supersededCompletion {
            notifyCallback { supersededCompletion(.superseded) }
        }
        if shouldStart {
            workerQueue.async { [weak self] in
                self?.drainLoop()
            }
        }
    }

    /// 异步入队百分比 SetVCP（自动按显示器上报的 maxValue 等比换算）
    func enqueueSetNormalized(
        code: UInt8,
        percent: Int,
        completion: ((DdcWriteOutcome) -> Void)? = nil
    ) {
        let clamped = min(max(percent, 0), 100)
        let maxVal = reportedMaxValue(for: code)
        let raw = DdcValueMapper.denormalize(percent: clamped, maxValue: maxVal)
        enqueueSetVcp(code: code, rawValue: raw, normalizedPercent: clamped, completion: completion)
    }

    /// 异步入队信号源切换（完整支持标准 0x60、16-bit 高位码及 LG 0xF4 专有 VCP）
    func enqueueSetInputPort(
        _ spec: DdcInputPortSpec,
        completion: ((DdcWriteOutcome) -> Void)? = nil
    ) {
        enqueueSetVcp(code: spec.vcpOpcode, rawValue: spec.value, normalizedPercent: nil, completion: completion)
    }

    /// 异步入队硬件对比度设置（VCP 0x12，自动按显示器上报的 maxValue 换算）
    func enqueueSetContrast(
        percent: Int,
        completion: ((DdcWriteOutcome) -> Void)? = nil
    ) {
        enqueueSetNormalized(code: DdcVcpCode.contrast, percent: percent, completion: completion)
    }

    /// 异步入队硬件对比度读取（VCP 0x12）
    func enqueueGetContrast(completion: @escaping (DdcReadOutcome) -> Void) {
        enqueueGetVcp(code: DdcVcpCode.contrast, completion: completion)
    }

    /// 异步入队 GetVCP（带 ≥50ms 限频、120ms 读超时与盲写缓存回退）
    func enqueueGetVcp(
        code: UInt8,
        completion: @escaping (DdcReadOutcome) -> Void
    ) {
        let shouldStart: Bool = withLock {
            guard !isCancelled else { return false }
            pendingReads.append(PendingRead(vcpCode: code, completion: completion))
            guard !workerRunning else { return false }
            workerRunning = true
            return true
        }
        if shouldStart {
            workerQueue.async { [weak self] in
                self?.drainLoop()
            }
        }
    }

    /// 同步在串行 workerQueue 上执行 GetVCP（供异步初始化探测调用，复用完全相同的限频与 120ms 读超时）
    func readVcpSync(code: UInt8) -> DdcReadOutcome {
        workerQueue.sync {
            guard !self.withLock({ self.isCancelled }) else { return .failed }
            return self.performGetVcp(code: code)
        }
    }

    /// 同步在串行 workerQueue 上执行 SetVCP（供探测/测试调用）
    func writeVcpSync(code: UInt8, rawValue: UInt16, normalizedPercent: Int? = nil) -> DdcWriteOutcome {
        workerQueue.sync {
            guard !self.withLock({ self.isCancelled }) else { return .failed }
            return self.performSetVcp(code: code, rawValue: rawValue, normalizedPercent: normalizedPercent)
        }
    }

    /// 同步写入 `DdcInputPortSpec`（完整支持 16-bit 高位码与 LG 0xF4 专有切源）
    func writeInputPortSync(_ spec: DdcInputPortSpec) -> DdcWriteOutcome {
        writeVcpSync(code: spec.vcpOpcode, rawValue: spec.value, normalizedPercent: nil)
    }

    /// 同步读取硬件对比度（VCP 0x12）
    func readContrastSync() -> DdcReadOutcome {
        readVcpSync(code: DdcVcpCode.contrast)
    }

    /// 同步在串行 workerQueue 上拉取并重组完整 MCCS Capabilities 字符串（0xF3 -> 0xE3 多分片）
    func readCapabilitiesSync(maxChunks: Int = 64) -> String? {
        workerQueue.sync {
            var assembler = DdcCapabilitiesAssembler()
            var chunkIndex = 0
            while chunkIndex < maxChunks && !assembler.isComplete {
                if self.withLock({ self.isCancelled }) { return nil }
                let offset = assembler.nextOffset
                let packet = DdcPacket.buildCapabilitiesRequest(offset: offset)

                var parsedChunk: DdcCapabilitiesChunk?
                let attempts = max(1, self.timing.readRetryCount)
                for _ in 0..<attempts {
                    if self.withLock({ self.isCancelled }) { return nil }
                    self.enforceMinInterval()
                    let wrote = self.transport.writeI2C(
                        chipAddress: DdcProtocolConstants.slaveAddress7Bit,
                        dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
                        data: packet
                    )
                    self.markOperationCompleted()
                    guard wrote else { continue }

                    if self.timing.readSettleDelay > 0 {
                        self.sleepProvider(self.timing.readSettleDelay)
                    }

                    guard let rawReply = self.readWithTimeout(length: DdcProtocolConstants.capabilitiesReplyReadLength) else {
                        continue
                    }
                    self.markOperationCompleted()

                    if case .success(let chunk) = DdcPacket.parseCapabilitiesReply(rawReply) {
                        parsedChunk = chunk
                        break
                    }
                }

                guard let chunk = parsedChunk else {
                    break
                }
                let shouldContinue = assembler.append(chunk)
                if !shouldContinue {
                    break
                }
                chunkIndex += 1
            }

            let text = assembler.assembledString.trimmingCharacters(in: .whitespacesAndNewlines)
            return text.isEmpty ? nil : text
        }
    }

    func cancel() {
        let abandonedWrites: [PendingWrite]
        let abandonedReads: [PendingRead]
        (abandonedWrites, abandonedReads) = withLock {
            isCancelled = true
            let w = Array(pendingWrites.values)
            let r = pendingReads
            pendingWrites.removeAll()
            pendingWriteOrder.removeAll()
            pendingReads.removeAll()
            return (w, r)
        }
        for w in abandonedWrites {
            if let completion = w.completion {
                notifyCallback { completion(.superseded) }
            }
        }
        for r in abandonedReads {
            notifyCallback { r.completion(.failed) }
        }
    }

    // MARK: - 串行执行主循环

    private enum NextJob {
        case write(PendingWrite)
        case read(PendingRead)
    }

    private func takeNextJob() -> NextJob? {
        withLock {
            if isCancelled {
                workerRunning = false
                return nil
            }
            if !pendingWriteOrder.isEmpty {
                let code = pendingWriteOrder.removeFirst()
                if let job = pendingWrites.removeValue(forKey: code) {
                    return .write(job)
                }
            }
            if !pendingReads.isEmpty {
                return .read(pendingReads.removeFirst())
            }
            workerRunning = false
            return nil
        }
    }

    private func drainLoop() {
        while let job = takeNextJob() {
            switch job {
            case .write(let write):
                let outcome = performSetVcp(
                    code: write.vcpCode,
                    rawValue: write.rawValue,
                    normalizedPercent: write.normalizedPercent
                )
                if let completion = write.completion {
                    notifyCallback { completion(outcome) }
                }

            case .read(let read):
                let outcome = performGetVcp(code: read.vcpCode)
                notifyCallback { read.completion(outcome) }
            }
        }
    }

    private func performSetVcp(
        code: UInt8,
        rawValue: UInt16,
        normalizedPercent: Int?
    ) -> DdcWriteOutcome {
        let packet = DdcPacket.buildSetVcp(code: code, value: rawValue)
        let attempts = max(1, timing.writeRetryCount)
        var succeeded = false

        for _ in 0..<attempts {
            if withLock({ isCancelled }) { return .superseded }
            enforceMinInterval()
            let ok = transport.writeI2C(
                chipAddress: DdcProtocolConstants.slaveAddress7Bit,
                dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
                data: packet
            )
            markOperationCompleted()
            if ok {
                succeeded = true
                break
            }
        }

        let (isBlind, consecutiveFailures): (Bool, Int) = withLock {
            let alreadyBlind = blindState.isBlindWrite(for: code)
            _ = blindState.recordWriteResult(
                vcpCode: code,
                normalizedPercent: normalizedPercent,
                succeeded: succeeded,
                readFailedOrUnsupported: alreadyBlind
            )
            return (blindState.isBlindWrite(for: code), blindState.consecutiveWriteFailures)
        }

        if succeeded {
            return .succeeded(normalizedPercent: normalizedPercent, isBlindWrite: isBlind)
        }
        if consecutiveFailures >= 3, let onFailure = onPersistentWriteFailure {
            notifyCallback { onFailure(consecutiveFailures) }
        }
        return .failed
    }

    private func performGetVcp(code: UInt8) -> DdcReadOutcome {
        let packet = DdcPacket.buildGetVcp(code: code)
        let attempts = max(1, timing.readRetryCount)
        var lastTimedOut = false

        for _ in 0..<attempts {
            if withLock({ isCancelled }) { return .failed }
            enforceMinInterval()
            let wrote = transport.writeI2C(
                chipAddress: DdcProtocolConstants.slaveAddress7Bit,
                dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
                data: packet
            )
            markOperationCompleted()
            guard wrote else { continue }

            if timing.readSettleDelay > 0 {
                sleepProvider(timing.readSettleDelay)
            }

            let readResult = readWithTimeoutDetailed(length: DdcProtocolConstants.getVcpReplyByteCount)
            markOperationCompleted()

            switch readResult {
            case .timedOut:
                lastTimedOut = true
                continue
            case .failed:
                continue
            case .bytes(let rawReply):
                switch DdcPacket.parseGetVcpReply(rawReply, expectedVcpCode: code) {
                case .success(let reading):
                    withLock {
                        _ = blindState.recordReadSuccess(reading)
                    }
                    return .reading(reading)
                case .failure(.unsupportedVcp(let unsupportedCode)):
                    return .unsupported(vcpCode: unsupportedCode)
                case .failure:
                    continue
                }
            }
        }

        // GetVCP 超时或校验异常时，若已有盲写缓存则优雅降级返回本地缓存值，避免将显示器判死
        if let cached = withLock({ blindState.recordReadFailure(for: code) }) {
            return .blindWriteCache(vcpCode: code, normalizedPercent: cached)
        }
        return lastTimedOut ? .timedOut : .failed
    }

    // MARK: - 限频与 120ms 读超时保护

    private func enforceMinInterval() {
        let minInterval = timing.minOperationInterval
        guard minInterval > 0 else { return }
        let last = withLock { lastOperationTimestamp }
        guard last.isFinite else { return }
        let elapsed = nowProvider() - last
        if elapsed < minInterval {
            let remaining = minInterval - elapsed
            if remaining > 0 {
                sleepProvider(remaining)
            }
        }
    }

    private func markOperationCompleted() {
        let ts = nowProvider()
        withLock { lastOperationTimestamp = ts }
    }

    private enum TimedReadResult {
        case bytes([UInt8])
        case timedOut
        case failed
    }

    private func readWithTimeout(length: Int) -> [UInt8]? {
        if case .bytes(let data) = readWithTimeoutDetailed(length: length) {
            return data
        }
        return nil
    }

    private func readWithTimeoutDetailed(length: Int) -> TimedReadResult {
        let timeout = max(0.005, timing.readTimeout)
        let semaphore = DispatchSemaphore(value: 0)
        let resultLock = NSLock()
        var replyBytes: [UInt8]?

        readQueue.async { [transport] in
            let bytes = transport.readI2C(
                chipAddress: DdcProtocolConstants.slaveAddress7Bit,
                dataAddress: UInt32(DdcProtocolConstants.hostSourceAddress),
                length: length
            )
            resultLock.lock()
            replyBytes = bytes
            resultLock.unlock()
            semaphore.signal()
        }

        let waitResult = semaphore.wait(timeout: .now() + timeout)
        if waitResult == .timedOut {
            return .timedOut
        }
        resultLock.lock()
        let bytes = replyBytes
        resultLock.unlock()
        if let bytes, !bytes.isEmpty {
            return .bytes(bytes)
        }
        return .failed
    }

    private func notifyCallback(_ block: @escaping () -> Void) {
        callbackQueue.async(execute: block)
    }

    private func withLock<T>(_ body: () -> T) -> T {
        lock.lock()
        defer { lock.unlock() }
        return body()
    }
}
