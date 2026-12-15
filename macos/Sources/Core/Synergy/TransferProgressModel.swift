import Foundation

// MARK: - 传输进度模型、EWMA 测速与悬浮胶囊时序状态机（100% 纯逻辑可单测）

enum TransferDirection: String, Equatable, Sendable {
    case sending
    case receiving

    var verbText: String {
        switch self {
        case .sending: return "正在发送"
        case .receiving: return "正在接收"
        }
    }
}

enum TransferPhase: Equatable, Sendable {
    case preparing
    case active
    case completed
    case failed(String)
    case cancelled

    var isTerminal: Bool {
        switch self {
        case .completed, .failed, .cancelled: return true
        case .preparing, .active: return false
        }
    }

    var isActive: Bool {
        switch self {
        case .preparing, .active: return true
        case .completed, .failed, .cancelled: return false
        }
    }
}

struct TransferProgressSnapshot: Equatable, Sendable {
    let transferId: String
    let direction: TransferDirection
    let title: String
    let itemCount: Int
    let completedFiles: Int
    let totalFiles: Int
    let bytesDone: UInt64
    let totalBytes: UInt64
    let manifestFinal: Bool
    let speedBytesPerSec: Double
    let etaSeconds: Double?
    let phase: TransferPhase
    let destinationURL: URL?
    let finalizedURLs: [URL]
    let startedAtUptime: TimeInterval

    var fraction: Double {
        switch phase {
        case .completed:
            return 1.0
        case .preparing, .active, .failed, .cancelled:
            guard manifestFinal else {
                return totalBytes > 0 ? min(0.95, Double(bytesDone) / Double(totalBytes)) : 0
            }
            if totalBytes == 0 {
                return totalFiles > 0 ? min(1.0, Double(completedFiles) / Double(totalFiles)) : 0
            }
            return min(1.0, max(0.0, Double(bytesDone) / Double(totalBytes)))
        }
    }

    var percentageInt: Int {
        Int((fraction * 100.0).rounded())
    }

    var displayTitleWithCount: String {
        if totalFiles > 1 || itemCount > 1 {
            let denom = max(totalFiles, itemCount)
            let done = min(completedFiles, denom)
            return "\(title) (\(done)/\(denom))"
        }
        return title
    }

    var sizeSummaryText: String {
        if !manifestFinal {
            if bytesDone > 0 {
                return "\(Self.formatByteCount(bytesDone)) · 正在计算大小…"
            }
            return "正在计算大小…"
        }
        return "\(Self.formatByteCount(bytesDone)) / \(Self.formatByteCount(totalBytes))"
    }

    var speedText: String? {
        guard speedBytesPerSec >= 1.0 else { return nil }
        return Self.formatSpeed(speedBytesPerSec)
    }

    var etaText: String? {
        guard manifestFinal, let etaSeconds, etaSeconds.isFinite, etaSeconds >= 0.5 else { return nil }
        return Self.formatEta(etaSeconds)
    }

    static func formatByteCount(_ bytes: UInt64) -> String {
        let kb: Double = 1024.0
        let mb: Double = kb * 1024.0
        let gb: Double = mb * 1024.0
        let d = Double(bytes)
        if d >= gb {
            return String(format: "%.2f GB", d / gb)
        }
        if d >= mb {
            return String(format: "%.1f MB", d / mb)
        }
        if d >= kb {
            return String(format: "%.0f KB", d / kb)
        }
        return "\(bytes) B"
    }

    static func formatSpeed(_ bytesPerSec: Double) -> String {
        let kb: Double = 1024.0
        let mb: Double = kb * 1024.0
        let gb: Double = mb * 1024.0
        if bytesPerSec >= gb {
            return String(format: "%.2f GB/s", bytesPerSec / gb)
        }
        if bytesPerSec >= mb {
            return String(format: "%.1f MB/s", bytesPerSec / mb)
        }
        if bytesPerSec >= kb {
            return String(format: "%.0f KB/s", bytesPerSec / kb)
        }
        return String(format: "%.0f B/s", max(0, bytesPerSec))
    }

    static func formatEta(_ seconds: Double) -> String {
        let total = max(1, Int(seconds.rounded()))
        if total < 60 {
            return "剩余 \(total) 秒"
        }
        let mins = total / 60
        let secs = total % 60
        if mins < 60 {
            return secs > 0 ? "剩余 \(mins) 分 \(secs) 秒" : "剩余 \(mins) 分钟"
        }
        let hours = mins / 60
        let remMins = mins % 60
        return "剩余 \(hours) 小时 \(remMins) 分"
    }
}

// MARK: - EWMA 速率与剩余时间估算器

struct TransferSpeedEstimator: Equatable, Sendable {
    let alpha: Double
    let minSampleInterval: TimeInterval

    private var lastSampleBytes: UInt64?
    private var lastSampleTime: TimeInterval?
    private(set) var ewmaBytesPerSec: Double = 0

    init(alpha: Double = 0.28, minSampleInterval: TimeInterval = 0.05) {
        self.alpha = min(max(alpha, 0.05), 0.95)
        self.minSampleInterval = max(0.005, minSampleInterval)
    }

    mutating func reset() {
        lastSampleBytes = nil
        lastSampleTime = nil
        ewmaBytesPerSec = 0
    }

    mutating func record(
        bytesDone: UInt64,
        totalBytes: UInt64,
        manifestFinal: Bool,
        at timestamp: TimeInterval
    ) -> (speedBytesPerSec: Double, etaSeconds: Double?) {
        if let prevBytes = lastSampleBytes, let prevTime = lastSampleTime {
            let dt = timestamp - prevTime
            if dt >= minSampleInterval {
                let deltaBytes = bytesDone >= prevBytes ? Double(bytesDone - prevBytes) : 0
                let instantRate = deltaBytes / dt
                if ewmaBytesPerSec <= 0 {
                    ewmaBytesPerSec = instantRate
                } else {
                    ewmaBytesPerSec = alpha * instantRate + (1.0 - alpha) * ewmaBytesPerSec
                }
                lastSampleBytes = bytesDone
                lastSampleTime = timestamp
            }
        } else {
            lastSampleBytes = bytesDone
            lastSampleTime = timestamp
        }

        let eta: Double?
        if manifestFinal && totalBytes > bytesDone && ewmaBytesPerSec > 1.0 {
            eta = Double(totalBytes - bytesDone) / ewmaBytesPerSec
        } else if manifestFinal && bytesDone >= totalBytes && totalBytes > 0 {
            eta = 0
        } else {
            eta = nil
        }

        return (ewmaBytesPerSec, eta)
    }
}

// MARK: - 悬浮进度胶囊显隐与自动折叠状态机（>250ms 显示、4.5s 自动折叠入菜单栏、完成 3s 淡出）

enum TransferCapsulePresentation: Equatable, Sendable {
    case hidden
    case pendingThreshold(transferId: String, startedAt: TimeInterval)
    case expanded(transferId: String, shownAt: TimeInterval)
    case collapsedToMenuBar(transferId: String)
    case completedToast(transferId: String, completedAt: TimeInterval)
    case errorToast(transferId: String, failedAt: TimeInterval)

    var isCapsuleVisible: Bool {
        switch self {
        case .expanded, .completedToast, .errorToast:
            return true
        case .hidden, .pendingThreshold, .collapsedToMenuBar:
            return false
        }
    }

    var isMenuBarIndicatorActive: Bool {
        switch self {
        case .expanded, .collapsedToMenuBar:
            return true
        case .hidden, .pendingThreshold, .completedToast, .errorToast:
            return false
        }
    }
}

struct TransferCapsuleVisibilityStateMachine: Equatable, Sendable {
    static let showDelaySeconds: TimeInterval = 0.25
    static let autoCollapseAfterShowSeconds: TimeInterval = 4.5
    static let completionFadeSeconds: TimeInterval = 3.0
    static let errorFadeSeconds: TimeInterval = 5.0

    private(set) var presentation: TransferCapsulePresentation = .hidden
    private(set) var flashGeneration: Int = 0

    mutating func onTransferStarted(transferId: String, at now: TimeInterval) {
        presentation = .pendingThreshold(transferId: transferId, startedAt: now)
    }

    /// 定时步进：
    /// - 传输超过 `250ms` 仍未完成 -> 弹出悬浮胶囊（`.expanded`）；
    /// - 胶囊展开达到 `4.5s` -> 自动折叠进菜单栏指示器（`.collapsedToMenuBar`）；
    /// - 完成提示达到 `3.0s` 或错误提示达到 `5.0s` -> 自动隐藏（`.hidden`）。
    @discardableResult
    mutating func onTick(at now: TimeInterval) -> TransferCapsulePresentation {
        switch presentation {
        case .pendingThreshold(let transferId, let startedAt):
            if now - startedAt >= Self.showDelaySeconds {
                presentation = .expanded(transferId: transferId, shownAt: now)
            }
        case .expanded(let transferId, let shownAt):
            if now - shownAt >= Self.autoCollapseAfterShowSeconds {
                presentation = .collapsedToMenuBar(transferId: transferId)
            }
        case .completedToast(_, let completedAt):
            if now - completedAt >= Self.completionFadeSeconds {
                presentation = .hidden
            }
        case .errorToast(_, let failedAt):
            if now - failedAt >= Self.errorFadeSeconds {
                presentation = .hidden
            }
        case .hidden, .collapsedToMenuBar:
            break
        }
        return presentation
    }

    mutating func onUserCollapse() {
        if case .expanded(let transferId, _) = presentation {
            presentation = .collapsedToMenuBar(transferId: transferId)
        }
    }

    mutating func onUserExpand(transferId: String, at now: TimeInterval) {
        presentation = .expanded(transferId: transferId, shownAt: now)
    }

    /// 传输进行中再次按下 Cmd+V 时重新唤出并轻闪悬浮胶囊（绝不重复开流）。
    mutating func onRepeatPasteWhileActive(transferId: String, at now: TimeInterval) {
        flashGeneration &+= 1
        presentation = .expanded(transferId: transferId, shownAt: now)
    }

    /// 传输完成：若此前未跨过 `250ms` 阈值且走直接粘贴回放则保持隐藏无闪烁；否则展示 `3s` 完成提示。
    mutating func onTransferCompleted(transferId: String, at now: TimeInterval, suppressFastToast: Bool) {
        switch presentation {
        case .pendingThreshold(let id, _) where id == transferId && suppressFastToast:
            presentation = .hidden
        case .hidden where suppressFastToast:
            presentation = .hidden
        default:
            presentation = .completedToast(transferId: transferId, completedAt: now)
        }
    }

    mutating func onTransferFailed(transferId: String, at now: TimeInterval) {
        presentation = .errorToast(transferId: transferId, failedAt: now)
    }

    mutating func onTransferCancelled() {
        presentation = .hidden
    }

    mutating func dismiss() {
        presentation = .hidden
    }
}
