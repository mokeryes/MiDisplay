import Foundation

/// 背光实时步进同步队列：
/// - 首帧 0ms 立即下发（Leading Edge），消除按键与滑块拖动的起步延迟；
/// - 在途期间连续收到新目标值时仅保留最新值（In-flight Coalescing），绝不排队积压；
/// - 上一帧完成后若存在与刚写完值不同的待发最新值，立即无缝下发（或按可选 minInterval 节流）；
/// - 全部写完空闲时触发 onSettled(confirmedValue)；
/// - cancel() 递增世代令牌（generation token），确保断开或重连后滞后的旧写入回调被安全忽略。
final class BacklightSyncQueue {
    typealias Writer = (_ target: Int, _ completion: @escaping (_ confirmedValue: Int?) -> Void) -> Void

    private let writer: Writer
    private let minInterval: TimeInterval
    private let timerQueue: DispatchQueue
    private let now: () -> TimeInterval

    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var inFlight = false
    private var dispatchedTarget: Int?
    private var pendingTarget: Int?
    private var lastDispatchAt: TimeInterval?
    private var delayWorkItem: DispatchWorkItem?

    /// 每次真正向硬件通道派发目标背光值时回调
    var onDispatch: ((_ target: Int) -> Void)?

    /// 队列无后续待发目标、回到空闲状态时回调（携带最后一帧写入的确认值）
    var onSettled: ((_ confirmedValue: Int?) -> Void)?

    init(
        minInterval: TimeInterval = 0,
        timerQueue: DispatchQueue = .main,
        now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
        writer: @escaping Writer
    ) {
        self.minInterval = max(0, minInterval)
        self.timerQueue = timerQueue
        self.now = now
        self.writer = writer
    }

    /// 是否有在途写入或等待最小帧间隔的待发帧
    var isInFlight: Bool {
        withLock { inFlight }
    }

    /// 是否有尚未派发的在途合并目标
    var hasPendingTarget: Bool {
        withLock { pendingTarget != nil }
    }

    /// 入队新的目标背光值：
    /// - 空闲时 0ms 立即派发（若配置了 minInterval 且距上次派发不足间隔，则仅等待剩余时间）；
    /// - 在途时覆盖保存最新目标值，自动丢弃过时的中间值。
    func enqueue(_ target: Int) {
        enum Action {
            case dispatch(target: Int, generation: UInt64)
            case schedule(delay: TimeInterval, generation: UInt64)
            case coalesce
        }

        let action: Action = withLock {
            if inFlight {
                pendingTarget = target
                return .coalesce
            }
            if minInterval > 0, let last = lastDispatchAt {
                let elapsed = now() - last
                if elapsed < minInterval {
                    inFlight = true
                    pendingTarget = target
                    return .schedule(delay: minInterval - elapsed, generation: generation)
                }
            }
            inFlight = true
            dispatchedTarget = target
            pendingTarget = nil
            lastDispatchAt = now()
            return .dispatch(target: target, generation: generation)
        }

        switch action {
        case .dispatch(let value, let gen):
            performDispatch(target: value, expectedGeneration: gen)
        case .schedule(let delay, let gen):
            scheduleDelayedDispatch(after: delay, expectedGeneration: gen)
        case .coalesce:
            break
        }
    }

    /// 清空待发队列并递增世代令牌，供断开连接或重连时安全屏蔽滞后的旧回调
    func cancel() {
        let workItem: DispatchWorkItem? = withLock {
            generation &+= 1
            inFlight = false
            dispatchedTarget = nil
            pendingTarget = nil
            let item = delayWorkItem
            delayWorkItem = nil
            return item
        }
        workItem?.cancel()
    }

    // MARK: - 内部状态机

    private func withLock<T>(_ body: () -> T) -> T {
        lock.lock()
        defer { lock.unlock() }
        return body()
    }

    private func performDispatch(target: Int, expectedGeneration: UInt64) {
        onDispatch?(target)

        // 防止单个 writer 意外多次调用 completion 破坏状态机
        let completionLock = NSLock()
        var completed = false

        writer(target) { [weak self] confirmedValue in
            completionLock.lock()
            let alreadyCompleted = completed
            completed = true
            completionLock.unlock()
            guard !alreadyCompleted else { return }
            self?.handleCompletion(
                dispatchedTarget: target,
                expectedGeneration: expectedGeneration,
                confirmedValue: confirmedValue
            )
        }
    }

    private func handleCompletion(
        dispatchedTarget finishedTarget: Int,
        expectedGeneration: UInt64,
        confirmedValue: Int?
    ) {
        enum NextStep {
            case ignore
            case dispatch(target: Int, generation: UInt64)
            case schedule(delay: TimeInterval, generation: UInt64)
            case settle(confirmed: Int?)
        }

        let nextStep: NextStep = withLock {
            guard generation == expectedGeneration, inFlight else {
                return .ignore
            }
            dispatchedTarget = nil

            if let next = pendingTarget {
                if next != finishedTarget {
                    if minInterval > 0, let last = lastDispatchAt {
                        let elapsed = now() - last
                        if elapsed < minInterval {
                            return .schedule(delay: minInterval - elapsed, generation: generation)
                        }
                    }
                    pendingTarget = nil
                    dispatchedTarget = next
                    lastDispatchAt = now()
                    return .dispatch(target: next, generation: generation)
                }
                // 待发最新值与刚写完的值相同，无需重复下发
                pendingTarget = nil
            }

            inFlight = false
            return .settle(confirmed: confirmedValue)
        }

        switch nextStep {
        case .ignore:
            break
        case .dispatch(let nextTarget, let gen):
            performDispatch(target: nextTarget, expectedGeneration: gen)
        case .schedule(let delay, let gen):
            scheduleDelayedDispatch(after: delay, expectedGeneration: gen)
        case .settle(let confirmed):
            onSettled?(confirmed)
        }
    }

    private func scheduleDelayedDispatch(after delay: TimeInterval, expectedGeneration: UInt64) {
        let work = DispatchWorkItem { [weak self] in
            self?.fireScheduledDispatch(expectedGeneration: expectedGeneration)
        }
        let previous: DispatchWorkItem? = withLock {
            guard generation == expectedGeneration else { return nil }
            let old = delayWorkItem
            delayWorkItem = work
            return old
        }
        previous?.cancel()
        if withLock({ generation == expectedGeneration && delayWorkItem === work }) {
            timerQueue.asyncAfter(deadline: .now() + max(0, delay), execute: work)
        }
    }

    private func fireScheduledDispatch(expectedGeneration: UInt64) {
        let nextTarget: Int? = withLock {
            guard generation == expectedGeneration, inFlight else { return nil }
            delayWorkItem = nil
            guard let target = pendingTarget else {
                inFlight = false
                return nil
            }
            pendingTarget = nil
            dispatchedTarget = target
            lastDispatchAt = now()
            return target
        }
        if let nextTarget {
            performDispatch(target: nextTarget, expectedGeneration: expectedGeneration)
        }
    }
}
