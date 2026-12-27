import CoreGraphics
import Foundation

// MARK: - 传输进度模型、EWMA 测速与悬浮胶囊时序状态机（100% 纯逻辑可单测）

public enum TransferDirection: String, Equatable, Sendable {
    case sending
    case receiving

    public var verbText: String {
        switch self {
        case .sending: return "正在发送"
        case .receiving: return "正在接收"
        }
    }
}

public enum TransferPhase: Equatable, Sendable {
    case preparing
    case active
    case paused
    case completed
    case failed(String)
    case cancelled

    public var isRunning: Bool {
        switch self {
        case .preparing, .active: return true
        case .paused, .completed, .failed, .cancelled: return false
        }
    }

    public var isPaused: Bool {
        if case .paused = self { return true }
        return false
    }

    public var isOngoing: Bool {
        switch self {
        case .preparing, .active, .paused: return true
        case .completed, .failed, .cancelled: return false
        }
    }

    public var isTerminal: Bool {
        switch self {
        case .completed, .failed, .cancelled: return true
        case .preparing, .active, .paused: return false
        }
    }

    public var isActive: Bool {
        switch self {
        case .preparing, .active: return true
        case .paused, .completed, .failed, .cancelled: return false
        }
    }
}

public struct TransferProgressSnapshot: Equatable, Sendable {
    public let transferId: String
    public let direction: TransferDirection
    public let title: String
    public let itemCount: Int
    public let completedFiles: Int
    public let totalFiles: Int
    public let bytesDone: UInt64
    public let totalBytes: UInt64
    public let manifestFinal: Bool
    public let speedBytesPerSec: Double
    public let etaSeconds: Double?
    public let phase: TransferPhase
    public let destinationURL: URL?
    public let finalizedURLs: [URL]
    public let startedAtUptime: TimeInterval
    /// 跨设备拖拽落点未能识别为有效访达目录/桌面时，已自动回退保存至默认接收目录
    public let isDropFallbackToDefault: Bool
    public let fallbackNoticeTitle: String?
    public let fallbackNoticePathSummary: String?
    /// 每个 `transferId` 严格单调递增序号，供上层丢弃乱序旧帧
    public var sequence: UInt64
    /// 是否来源于跨屏拖拽传输（支持每路任务独立跟踪）
    public var isDragDrop: Bool

    public init(
        transferId: String,
        direction: TransferDirection,
        title: String,
        itemCount: Int,
        completedFiles: Int,
        totalFiles: Int,
        bytesDone: UInt64,
        totalBytes: UInt64,
        manifestFinal: Bool,
        speedBytesPerSec: Double,
        etaSeconds: Double?,
        phase: TransferPhase,
        destinationURL: URL?,
        finalizedURLs: [URL],
        startedAtUptime: TimeInterval,
        isDropFallbackToDefault: Bool = false,
        fallbackNoticeTitle: String? = nil,
        fallbackNoticePathSummary: String? = nil,
        sequence: UInt64 = 0,
        isDragDrop: Bool = false
    ) {
        self.transferId = transferId
        self.direction = direction
        self.title = title
        self.itemCount = itemCount
        self.completedFiles = completedFiles
        self.totalFiles = totalFiles
        self.bytesDone = bytesDone
        self.totalBytes = totalBytes
        self.manifestFinal = manifestFinal
        self.speedBytesPerSec = speedBytesPerSec
        self.etaSeconds = etaSeconds
        self.phase = phase
        self.destinationURL = destinationURL
        self.finalizedURLs = finalizedURLs
        self.startedAtUptime = startedAtUptime
        self.isDropFallbackToDefault = isDropFallbackToDefault
        self.fallbackNoticeTitle = fallbackNoticeTitle
        self.fallbackNoticePathSummary = fallbackNoticePathSummary
        self.sequence = sequence
        self.isDragDrop = isDragDrop
    }

    public func withDropFallbackNotice(title: String, pathSummary: String) -> TransferProgressSnapshot {
        TransferProgressSnapshot(
            transferId: transferId,
            direction: direction,
            title: titleOverrideIfNeeded(self.title),
            itemCount: itemCount,
            completedFiles: completedFiles,
            totalFiles: totalFiles,
            bytesDone: bytesDone,
            totalBytes: totalBytes,
            manifestFinal: manifestFinal,
            speedBytesPerSec: speedBytesPerSec,
            etaSeconds: etaSeconds,
            phase: phase,
            destinationURL: destinationURL,
            finalizedURLs: finalizedURLs,
            startedAtUptime: startedAtUptime,
            isDropFallbackToDefault: true,
            fallbackNoticeTitle: title,
            fallbackNoticePathSummary: pathSummary,
            sequence: sequence,
            isDragDrop: isDragDrop
        )
    }

    private func titleOverrideIfNeeded(_ current: String) -> String {
        current
    }

    public var fraction: Double {
        switch phase {
        case .completed:
            return 1.0
        case .preparing, .active, .paused, .failed, .cancelled:
            guard manifestFinal else {
                return totalBytes > 0 ? min(0.95, Double(bytesDone) / Double(totalBytes)) : 0
            }
            if totalBytes == 0 {
                return totalFiles > 0 ? min(1.0, Double(completedFiles) / Double(totalFiles)) : 0
            }
            return min(1.0, max(0.0, Double(bytesDone) / Double(totalBytes)))
        }
    }

    public var percentageInt: Int {
        Int((fraction * 100.0).rounded())
    }

    public var displayTitleWithCount: String {
        if totalFiles > 1 || itemCount > 1 {
            let denom = max(totalFiles, itemCount)
            let done = min(completedFiles, denom)
            return "\(title) (\(done)/\(denom))"
        }
        return title
    }

    public var sizeSummaryText: String {
        if !manifestFinal {
            if bytesDone > 0 {
                return "\(Self.formatByteCount(bytesDone)) · 正在计算大小…"
            }
            return "正在计算大小…"
        }
        return "\(Self.formatByteCount(bytesDone)) / \(Self.formatByteCount(totalBytes))"
    }

    public var speedText: String? {
        guard speedBytesPerSec >= 1.0 else { return nil }
        return Self.formatSpeed(speedBytesPerSec)
    }

    public var etaText: String? {
        guard manifestFinal, let etaSeconds, etaSeconds.isFinite, etaSeconds >= 0.5 else { return nil }
        return Self.formatEta(etaSeconds)
    }

    public static func formatByteCount(_ bytes: UInt64) -> String {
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

    public static func formatSpeed(_ bytesPerSec: Double) -> String {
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

    public static func formatEta(_ seconds: Double) -> String {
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

// MARK: - 悬浮进度胶囊显隐状态机（全程常驻直至完成、极速小文件完成显示 1s、普通文件显示 3s、无自动/手动折叠）

enum TransferCapsulePresentation: Equatable, Sendable {
    case hidden
    case expanded(transferId: String, startedAt: TimeInterval)
    case completedToast(transferId: String, completedAt: TimeInterval, holdDuration: TimeInterval)
    case errorToast(transferId: String, failedAt: TimeInterval)

    var isCapsuleVisible: Bool {
        switch self {
        case .expanded, .completedToast, .errorToast:
            return true
        case .hidden:
            return false
        }
    }

    var isMenuBarIndicatorActive: Bool {
        switch self {
        case .expanded:
            return true
        case .hidden, .completedToast, .errorToast:
            return false
        }
    }
}

struct TransferCapsuleVisibilityStateMachine: Equatable, Sendable {
    static let fastTransferThresholdSeconds: TimeInterval = 0.25
    static let fastCompletionFadeSeconds: TimeInterval = 1.0
    static let completionFadeSeconds: TimeInterval = 3.0
    static let fallbackCompletionFadeSeconds: TimeInterval = 6.0
    static let errorFadeSeconds: TimeInterval = 5.0

    private(set) var presentation: TransferCapsulePresentation = .hidden
    private(set) var flashGeneration: Int = 0

    mutating func onTransferStarted(transferId: String, at now: TimeInterval) {
        presentation = .expanded(transferId: transferId, startedAt: now)
    }

    /// 定时步进：
    /// - 传输进行中（`.expanded`）全程常驻，绝不自动隐藏或折叠；
    /// - 完成提示达到 `holdDuration`（极速小文件 `1.0s` / 普通文件 `3.0s`）或错误提示达到 `5.0s` -> 自动隐藏（`.hidden`）。
    @discardableResult
    mutating func onTick(at now: TimeInterval) -> TransferCapsulePresentation {
        switch presentation {
        case .expanded:
            break
        case .completedToast(_, let completedAt, let holdDuration):
            if now - completedAt >= holdDuration {
                presentation = .hidden
            }
        case .errorToast(_, let failedAt):
            if now - failedAt >= Self.errorFadeSeconds {
                presentation = .hidden
            }
        case .hidden:
            break
        }
        return presentation
    }

    /// 传输进行中再次按下 Cmd+V 时轻闪悬浮胶囊（绝不重复开流）。
    mutating func onRepeatPasteWhileActive(transferId: String, at now: TimeInterval) {
        flashGeneration &+= 1
        if case .expanded(let existingId, _) = presentation, existingId == transferId {
            return
        }
        presentation = .expanded(transferId: transferId, startedAt: now)
    }

    /// 传输完成：
    /// - 跨设备拖拽回退至默认目录时强制停留 `6.0s` 确保用户清晰感知文件去向；
    /// - 其余极速小文件（`<= 250ms`）停留 `1.0s`，普通/大文件停留 `3.0s`，绝不静默抑制提示。
    @discardableResult
    mutating func onTransferCompleted(
        transferId: String,
        at now: TimeInterval,
        isFastTransfer: Bool,
        isDropFallbackToDefault: Bool = false
    ) -> TimeInterval {
        let holdDuration: TimeInterval
        if isDropFallbackToDefault {
            holdDuration = Self.fallbackCompletionFadeSeconds
        } else {
            holdDuration = isFastTransfer ? Self.fastCompletionFadeSeconds : Self.completionFadeSeconds
        }
        presentation = .completedToast(transferId: transferId, completedAt: now, holdDuration: holdDuration)
        return holdDuration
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

// MARK: - 方案 #2/#4 跨设备文件拖拽纯内存索引、防风暴状态机、延迟取消状态机与浮标避让几何（100% 纯逻辑可单测）

/// 护栏一 & 三：独立于常规剪贴板 `ClipboardSyncEngine` 的本地起拖纯内存候选索引。
struct LocalDragCandidateIndex: Equatable, Sendable {
    let gestureId: UInt64
    let fileURLs: [URL]
    let topEntries: [RemoteFileTopEntry]
    let authorizedRoots: [AuthorizedFileRoot]
    let iconKind: DragFileIconKind
    let itemCount: Int
    let hasDirectories: Bool
    let knownBytes: UInt64
    /// 当 `.drag` 仅包含未落盘 `com.apple.pasteboard.promised-file-url` 时置 `true`（绝不触发 Promise 落盘）
    let isUnsupportedPromise: Bool

    init(
        gestureId: UInt64,
        fileURLs: [URL],
        topEntries: [RemoteFileTopEntry],
        authorizedRoots: [AuthorizedFileRoot] = [],
        iconKind: DragFileIconKind,
        itemCount: Int,
        hasDirectories: Bool,
        knownBytes: UInt64,
        isUnsupportedPromise: Bool = false
    ) {
        self.gestureId = gestureId
        self.fileURLs = fileURLs
        self.topEntries = topEntries
        self.authorizedRoots = authorizedRoots
        self.iconKind = iconKind
        self.itemCount = itemCount
        self.hasDirectories = hasDirectories
        self.knownBytes = knownBytes
        self.isUnsupportedPromise = isUnsupportedPromise
    }

    /// 是否为可跨机传输的已落盘本地文件/文件夹拖拽
    var isTransferableFileDrag: Bool {
        !isUnsupportedPromise && !fileURLs.isEmpty && !topEntries.isEmpty
    }
}

/// `<5µs` 非阻塞单向契约：供 `CGEventTap` 热路径向后台拖拽探测监控器上报生命周期信号。
@MainActor
protocol LocalDragLifecycleSink: AnyObject {
    func onLocalMouseDown(gestureId: UInt64)
    func onLocalDragThresholdMet(gestureId: UInt64, isTriggerArmed: Bool)
    func onTriggerArmedChanged(gestureId: UInt64?, isLocalDragThresholdMet: Bool, isTriggerArmed: Bool)
    func onLocalMouseUpWithoutCross(gestureId: UInt64)
    func promoteOnSeamCrossed(gestureId: UInt64, sessionId: UInt32) -> LocalDragCandidateIndex?
    func cachedCandidate(for gestureId: UInt64) -> LocalDragCandidateIndex?
    func cancelActiveGesture()
}

/// 源端 `.drag` 探测幂等防风暴协调器（确保同一 `gestureId` 最多单次后台探测，10× 按放快捷键 O(1) 复用内存缓存、0 IO/0 IPC/0 网络包）。
struct LocalDragProbeCoordinator: Equatable, Sendable {
    enum Action: Equatable, Sendable {
        case none
        case captureBaselineAsync(gestureId: UInt64)
        case startProbeAsync(gestureId: UInt64, expectedBaseline: Int?)
        case reuseCachedOverlay(LocalDragCandidateIndex)
        case hideOverlay
    }

    private(set) var currentGestureId: UInt64 = 0
    private(set) var baselineDragChangeCount: Int?
    private(set) var probedGestureId: UInt64?
    private(set) var probeInFlightGestureId: UInt64?
    private(set) var cachedCandidate: LocalDragCandidateIndex?
    private(set) var isTriggerArmed: Bool = false
    private(set) var probeDispatchCount: Int = 0
    private(set) var cacheReuseCount: Int = 0

    mutating func onLocalMouseDown(gestureId: UInt64) -> Action {
        currentGestureId = gestureId
        baselineDragChangeCount = nil
        probedGestureId = nil
        probeInFlightGestureId = nil
        cachedCandidate = nil
        return .captureBaselineAsync(gestureId: gestureId)
    }

    mutating func recordBaseline(gestureId: UInt64, changeCount: Int) {
        guard gestureId == currentGestureId else { return }
        baselineDragChangeCount = changeCount
    }

    mutating func evaluate(
        gestureId: UInt64?,
        isLocalDragThresholdMet: Bool,
        isTriggerArmed: Bool
    ) -> Action {
        self.isTriggerArmed = isTriggerArmed
        guard isTriggerArmed else {
            // 松开跨屏快捷键时仅隐藏浮标，保留当前手势的内存缓存以便再次按下时 O(1) 复用
            return .hideOverlay
        }
        guard let gestureId, gestureId == currentGestureId, isLocalDragThresholdMet else {
            return .none
        }
        if let cached = cachedCandidate, cached.gestureId == gestureId {
            cacheReuseCount += 1
            return .reuseCachedOverlay(cached)
        }
        if probedGestureId == gestureId || probeInFlightGestureId == gestureId {
            // 同一手势已探测完成（非文件拖拽）或探测在途，严禁重复派发
            return .none
        }
        probedGestureId = gestureId
        probeInFlightGestureId = gestureId
        probeDispatchCount += 1
        return .startProbeAsync(gestureId: gestureId, expectedBaseline: baselineDragChangeCount)
    }

    /// 后台单次探测完成后回填结果；返回若当前仍处于武装态则应点亮的候选索引。
    mutating func completeProbe(
        gestureId: UInt64,
        candidate: LocalDragCandidateIndex?
    ) -> LocalDragCandidateIndex? {
        guard gestureId == currentGestureId else {
            return nil
        }
        if probeInFlightGestureId == gestureId {
            probeInFlightGestureId = nil
        }
        cachedCandidate = candidate
        guard isTriggerArmed else { return nil }
        return candidate
    }

    /// 未跨屏即松开左键：静默清空独立内存域，0 网络包、0 剪贴板变动、100% 保持 OS 原生拖拽。
    mutating func onLocalMouseUpWithoutCross(gestureId: UInt64) -> Action {
        if gestureId == currentGestureId || currentGestureId == 0 {
            baselineDragChangeCount = nil
            probedGestureId = nil
            probeInFlightGestureId = nil
            cachedCandidate = nil
        }
        return .hideOverlay
    }

    /// 跨过边界时 O(1) 晋升为有效跨设备文件拖拽；仅在已落盘可传输时返回非空候选。
    func promoteOnSeamCrossed(gestureId: UInt64) -> LocalDragCandidateIndex? {
        guard gestureId == currentGestureId,
              let cached = cachedCandidate,
              cached.gestureId == gestureId,
              cached.isTransferableFileDrag else {
            return nil
        }
        return cached
    }

    func candidate(for gestureId: UInt64) -> LocalDragCandidateIndex? {
        guard gestureId == currentGestureId,
              let cached = cachedCandidate,
              cached.gestureId == gestureId else {
            return nil
        }
        return cached
    }

    mutating func resetAll() {
        currentGestureId = 0
        baselineDragChangeCount = nil
        probedGestureId = nil
        probeInFlightGestureId = nil
        cachedCandidate = nil
        isTriggerArmed = false
    }
}

/// 多屏菜单栏安全停泊候选显示器描述（纯几何模型，便于核心策略单测覆盖）。
public struct SafeMenuBarDisplayCandidate: Equatable, Sendable {
    public let cgBounds: CGRect
    public let isPrimary: Bool
    public let hasVisibleMenuBar: Bool
    public let notchLeftMaxX: CGFloat?

    public init(
        cgBounds: CGRect,
        isPrimary: Bool,
        hasVisibleMenuBar: Bool,
        notchLeftMaxX: CGFloat? = nil
    ) {
        self.cgBounds = cgBounds
        self.isPrimary = isPrimary
        self.hasVisibleMenuBar = hasVisibleMenuBar
        self.notchLeftMaxX = notchLeftMaxX
    }
}

/// 跨屏挂起源端拖拽的应用身份快照（用于定向 `postToPid` 取消与终端/编辑器防误杀门控）。
public struct SourceDragAppIdentity: Equatable, Sendable {
    public let pid: Int32
    public let bundleId: String?

    public init(pid: Int32, bundleId: String?) {
        self.pid = pid
        self.bundleId = bundleId
    }
}

/// 源端拖拽取消时的 `kVK_Escape` 零泄漏安全门控：
/// 仅当起拖源进程与当前前台进程完全一致且不在终端/模态编辑器黑名单中时，才允许向源进程定向 `postToPid(Esc)`。
public enum SourceDragEscapeCancelPolicy {
    public static let terminalAndModalEditorBundleIds: Set<String> = [
        "com.mitchellh.ghostty",
        "com.apple.terminal",
        "com.googlecode.iterm2",
        "dev.warp.warp-stable",
        "io.alacritty",
        "net.kovidgoyal.kitty",
        "com.github.wez.wezterm",
        "co.zeit.hyper",
        "org.tabby",
        "com.microsoft.vscode",
        "com.todesktop.230313mzl4w4u92", // Cursor
        "dev.zed.zed",
        "com.apple.dt.xcode",
    ]

    /// 返回允许定向发送 `postToPid` `kVK_Escape` 的目标 PID；返回 `nil` 表示严禁发送任何 `Esc`（仅用安全停泊区 `leftMouseUp` 收尾）。
    public static func targetPidForCancelEscape(
        sourceOwner: SourceDragAppIdentity?,
        frontmostOwner: SourceDragAppIdentity?
    ) -> Int32? {
        guard let src = sourceOwner, let front = frontmostOwner,
              src.pid > 0, src.pid == front.pid else {
            return nil
        }
        let srcBundle = (src.bundleId ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let frontBundle = (front.bundleId ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !srcBundle.isEmpty && !frontBundle.isEmpty && srcBundle != frontBundle {
            return nil
        }
        let checkBundle = !frontBundle.isEmpty ? frontBundle : srcBundle
        if terminalAndModalEditorBundleIds.contains(checkBundle)
            || checkBundle.contains("ghostty")
            || checkBundle.contains("terminal")
            || checkBundle.contains("iterm") {
            return nil
        }
        return src.pid
    }
}

extension DragSessionSyncPayload {
    /// 先匹配并取走对应的入站拖拽，再清理浮标和继承的左键。旧端的会话号 0 表示未知。
    static func takeMatchingInbound(
        _ pending: inout Self?,
        dragId: String,
        kvmSessionId: UInt32,
        currentSessionId: UInt32?,
        allowAnonymousCancel: Bool = false
    ) -> Self? {
        guard let session = pending else { return nil }
        if dragId.isEmpty {
            // 兼容省略 dragId 的取消帧，但它至少要能定位到本次穿屏。
            guard allowAnonymousCancel, kvmSessionId != 0, kvmSessionId == session.kvmSessionId else { return nil }
        } else if dragId != session.dragId {
            return nil
        }
        guard kvmSessionId == 0 || session.kvmSessionId == 0 || session.kvmSessionId == kvmSessionId else {
            return nil
        }
        let effectiveSessionId = kvmSessionId == 0 ? session.kvmSessionId : kvmSessionId
        if let currentSessionId, currentSessionId != 0, effectiveSessionId != 0, currentSessionId != effectiveSessionId {
            return nil
        }
        pending = nil
        return session
    }
}

/// 延迟取消（Deferred Source-Drag Cancellation）源端三路闭环纯逻辑状态机。
struct DeferredSourceDragStateMachine: Equatable, Sendable {
    struct ActiveOutboundDragSession: Equatable, Sendable {
        let dragId: String
        let kvmSessionId: UInt32
        let gestureId: UInt64
        let originHostId: String
        let token: String
        let candidate: LocalDragCandidateIndex
    }

    enum Effect: Equatable, Sendable {
        case sendDragSyncEnter(DragSessionSyncPayload)
        case sendDragSyncCancel(DragSessionSyncPayload)
        case sendDragDropCommit(DragDropCommitPayload)
        case revokeDragToken(String)
        /// 净空 `flags = []` 注入 `kVK_Escape` -> 保持停泊在菜单栏安全点 -> `+12ms` 合成 `leftMouseUp`
        case performAtomicSourceCancelSequence
        /// 路径 A：保留 `mouseLeftPassedToLocalOs = true` 与拖拽手势状态，无缝续接源端原生 `NSDraggingSession`
        case preserveSourceDragForResume
    }

    private(set) var activeSession: ActiveOutboundDragSession?
    /// 路径 B（或断连时左键仍按下）标记：吞掉用户后续真正松开物理左键的孤立 `leftMouseUp`，绝不泄漏到任何一端
    private(set) var consumeNextPhysicalLeftUp: Bool = false

    var hasActiveSession: Bool {
        activeSession != nil
    }

    /// 跨屏挂起源端原生拖拽时的菜单栏顶边安全停泊点（避开四角触发角、Apple/访达菜单、刘海区与右上状态栏图标）。
    static func safeMenuBarParkingPoint(
        for displayRect: CGRect,
        notchLeftMaxX: CGFloat? = nil
    ) -> CGPoint {
        let y = displayRect.minY + 1.0
        if let notchLeftMaxX,
           notchLeftMaxX > displayRect.minX + 120.0,
           notchLeftMaxX <= displayRect.midX {
            let x = min(max((notchLeftMaxX - 24.0).rounded(), displayRect.minX + 96.0), displayRect.maxX - 96.0)
            return CGPoint(x: x, y: y)
        }
        let margin = min(96.0, max(16.0, (displayRect.width * 0.25).rounded()))
        let offsetLeftOfCenter = min(130.0, (displayRect.width * 0.12).rounded())
        let rawX = (displayRect.midX - offsetLeftOfCenter).rounded()
        let minSafeX = min(displayRect.midX.rounded(), displayRect.minX + margin)
        let maxSafeX = max(displayRect.midX.rounded(), displayRect.maxX - margin)
        let x = min(max(rawX, minSafeX), maxSafeX)
        return CGPoint(x: x, y: y)
    }

    /// 多屏菜单栏安全停泊选屏策略：
    /// 1. 关闭「显示器具有单独的空间」时强制停泊主屏菜单栏；
    /// 2. 开启时优先停泊包含起拖点 `dragOriginPoint` 且存在可见菜单栏的屏幕（同 Space 零跨屏焦点切换），
    ///    若起拖屏全屏无菜单栏则回退主屏可见菜单栏 -> 任意可见菜单栏屏 -> 主屏兜底。
    static func resolveSafeMenuBarParkingPoint(
        dragOriginPoint: CGPoint?,
        fallbackPoint: CGPoint?,
        screensHaveSeparateSpaces: Bool,
        candidates: [SafeMenuBarDisplayCandidate]
    ) -> CGPoint {
        guard !candidates.isEmpty else {
            if let fallback = fallbackPoint {
                return CGPoint(x: fallback.x, y: fallback.y + 1.0)
            }
            if let origin = dragOriginPoint {
                return CGPoint(x: origin.x, y: origin.y + 1.0)
            }
            return CGPoint(x: 96.0, y: 1.0)
        }

        func candidateContaining(_ point: CGPoint) -> SafeMenuBarDisplayCandidate? {
            if let exact = candidates.first(where: { $0.cgBounds.contains(point) }) {
                return exact
            }
            return candidates.first(where: { r in
                point.x >= r.cgBounds.minX && point.x <= r.cgBounds.maxX
                    && point.y >= r.cgBounds.minY && point.y <= r.cgBounds.maxY
            })
        }

        let chosen: SafeMenuBarDisplayCandidate
        if !screensHaveSeparateSpaces {
            chosen = candidates.first(where: { $0.isPrimary }) ?? candidates[0]
        } else if let origin = dragOriginPoint,
                  let originCandidate = candidateContaining(origin),
                  originCandidate.hasVisibleMenuBar {
            chosen = originCandidate
        } else if dragOriginPoint == nil,
                  let fallback = fallbackPoint,
                  let fallbackCandidate = candidateContaining(fallback),
                  fallbackCandidate.hasVisibleMenuBar {
            chosen = fallbackCandidate
        } else if let primaryVisible = candidates.first(where: { $0.isPrimary && $0.hasVisibleMenuBar }) {
            chosen = primaryVisible
        } else if let anyVisible = candidates.first(where: { $0.hasVisibleMenuBar }) {
            chosen = anyVisible
        } else if let primary = candidates.first(where: { $0.isPrimary }) {
            chosen = primary
        } else {
            chosen = candidates[0]
        }

        return safeMenuBarParkingPoint(for: chosen.cgBounds, notchLeftMaxX: chosen.notchLeftMaxX)
    }

    mutating func beginOutboundDrag(
        dragId: String,
        kvmSessionId: UInt32,
        gestureId: UInt64,
        originHostId: String,
        token: String,
        candidate: LocalDragCandidateIndex
    ) -> [Effect] {
        guard candidate.isTransferableFileDrag, !dragId.isEmpty, !token.isEmpty else {
            return []
        }
        consumeNextPhysicalLeftUp = false
        activeSession = ActiveOutboundDragSession(
            dragId: dragId,
            kvmSessionId: kvmSessionId,
            gestureId: gestureId,
            originHostId: originHostId,
            token: token,
            candidate: candidate
        )
        let payload = DragSessionSyncPayload(
            dragId: dragId,
            kvmSessionId: kvmSessionId,
            action: "enter",
            originHostId: originHostId,
            token: token,
            iconKind: candidate.iconKind,
            itemCount: candidate.itemCount,
            hasDirectories: candidate.hasDirectories,
            knownBytes: candidate.knownBytes,
            items: candidate.topEntries
        )
        return [.sendDragSyncEnter(payload)]
    }

    /// 路径 A：拖错拉回源设备（不松左键、保持按住快捷键经 `0x31 CrossLeave` 划回源端）。
    mutating func handleCrossLeaveReturnedToSource(sessionId: UInt32) -> [Effect] {
        guard let session = activeSession else { return [] }
        guard sessionId == 0 || session.kvmSessionId == sessionId else { return [] }
        activeSession = nil
        consumeNextPhysicalLeftUp = false
        return [
            .sendDragSyncCancel(makeCancelPayload(for: session)),
            .revokeDragToken(session.token),
            .preserveSourceDragForResume,
        ]
    }

    /// 路径 B：跨入对端后在松左键前先松开跨屏快捷键（反悔放弃）。
    mutating func handleTriggerReleasedWhileCrossed() -> [Effect] {
        guard let session = activeSession else { return [] }
        activeSession = nil
        consumeNextPhysicalLeftUp = true
        return [
            .sendDragSyncCancel(makeCancelPayload(for: session)),
            .revokeDragToken(session.token),
            .performAtomicSourceCancelSequence,
        ]
    }

    /// 路径 C（或路径 B 后续物理左键松开吞并）：在 `CrossedToPeer` 中收到物理 `leftMouseUp`。
    mutating func handlePhysicalLeftMouseUpWhileCrossed(
        isTriggerStillHeld: Bool
    ) -> (consumeEvent: Bool, effects: [Effect]) {
        if consumeNextPhysicalLeftUp {
            consumeNextPhysicalLeftUp = false
            return (true, [])
        }
        guard let session = activeSession else {
            return (false, [])
        }
        activeSession = nil
        consumeNextPhysicalLeftUp = false
        if isTriggerStillHeld {
            let commit = DragDropCommitPayload(
                dragId: session.dragId,
                kvmSessionId: session.kvmSessionId
            )
            return (true, [
                .sendDragDropCommit(commit),
                .performAtomicSourceCancelSequence,
            ])
        } else {
            return (true, [
                .sendDragSyncCancel(makeCancelPayload(for: session)),
                .revokeDragToken(session.token),
                .performAtomicSourceCancelSequence,
            ])
        }
    }

    /// 断连 / `3×Esc` / 异常收回兜底。
    mutating func handleAbortOrDisconnect(wasLeftButtonPhysicallyHeld: Bool) -> [Effect] {
        guard let session = activeSession else {
            return []
        }
        activeSession = nil
        consumeNextPhysicalLeftUp = wasLeftButtonPhysicallyHeld
        return [
            .sendDragSyncCancel(makeCancelPayload(for: session)),
            .revokeDragToken(session.token),
            .performAtomicSourceCancelSequence,
        ]
    }

    /// 若此前路径 B 或异常中断已通过合成取消结束源端拖拽，但用户稍后回到本地态才松开物理左键，则吞并该孤立抬起。
    mutating func handlePhysicalLeftMouseUpWhileLocal() -> Bool {
        guard consumeNextPhysicalLeftUp else { return false }
        consumeNextPhysicalLeftUp = false
        return true
    }

    /// 新的物理左键按下总是清理历史吞并标记，避免任何陈旧状态残留。
    mutating func handlePhysicalLeftMouseDown() {
        consumeNextPhysicalLeftUp = false
    }

    private func makeCancelPayload(for session: ActiveOutboundDragSession) -> DragSessionSyncPayload {
        DragSessionSyncPayload(
            dragId: session.dragId,
            kvmSessionId: session.kvmSessionId,
            action: "cancel",
            originHostId: session.originHostId,
            token: "",
            iconKind: .generic,
            itemCount: 0,
            hasDirectories: false,
            knownBytes: 0,
            items: []
        )
    }
}

/// 护栏二：拖拽浮标右上象限锚定 + 贴边单轴翻转 + `>= 12pt` 光标热点绝对净空计算器（纯逻辑可单测）。
enum DragHaloPlacementPolicy {
    static let dragOffsetX: CGFloat = 18.0
    static let dragOffsetY: CGFloat = 14.0
    static let dragFlipOffsetX: CGFloat = 14.0
    static let dragFlipOffsetY: CGFloat = 14.0
    static let minimumHotspotClearancePt: CGFloat = 12.0

    static func computeOrigin(
        cocoaCursor: CGPoint,
        haloSize: CGSize,
        screenFrame: CGRect?,
        isDragStyle: Bool
    ) -> CGPoint {
        if !isDragStyle {
            // 常规跨屏门户光环沿用原有右下方锚定
            var originX = cocoaCursor.x + 14.0
            var originY = cocoaCursor.y - haloSize.height - 10.0
            if let frame = screenFrame {
                if originX + haloSize.width > frame.maxX - 4.0 {
                    originX = cocoaCursor.x - haloSize.width - 10.0
                }
                if originY < frame.minY + 4.0 {
                    originY = cocoaCursor.y + 14.0
                }
                originX = min(max(originX, frame.minX + 2.0), frame.maxX - haloSize.width - 2.0)
                originY = min(max(originY, frame.minY + 2.0), frame.maxY - haloSize.height - 2.0)
            }
            return CGPoint(x: originX.rounded(), y: originY.rounded())
        }

        // 拖拽文件浮标：默认锚定光标右上方（Cocoa Y 向上，避开 Finder 右下角绿 `+` 拷贝角标）
        var originX = cocoaCursor.x + dragOffsetX
        var originY = cocoaCursor.y + dragOffsetY
        var flippedX = false
        var flippedY = false

        if let frame = screenFrame {
            if originX + haloSize.width > frame.maxX - 4.0 {
                originX = cocoaCursor.x - haloSize.width - dragFlipOffsetX
                flippedX = true
            }
            if originY + haloSize.height > frame.maxY - 4.0 {
                originY = cocoaCursor.y - haloSize.height - dragFlipOffsetY
                flippedY = true
            }

            let minAllowedX = frame.minX + 2.0
            let maxAllowedX = max(minAllowedX, frame.maxX - haloSize.width - 2.0)
            let minAllowedY = frame.minY + 2.0
            let maxAllowedY = max(minAllowedY, frame.maxY - haloSize.height - 2.0)

            originX = min(max(originX, minAllowedX), maxAllowedX)
            originY = min(max(originY, minAllowedY), maxAllowedY)

            // 强制不变量：无论翻转或钳位，浮标矩形与光标精确热点 (x, y) 保持 >= 12pt 绝对净空
            let candidateRect = CGRect(origin: CGPoint(x: originX, y: originY), size: haloSize)
            if distanceFromPoint(cocoaCursor, to: candidateRect) < minimumHotspotClearancePt {
                let candidates: [(CGFloat, CGFloat)] = [
                    (flippedX ? (cocoaCursor.x + dragOffsetX) : (cocoaCursor.x - haloSize.width - dragFlipOffsetX), originY),
                    (originX, flippedY ? (cocoaCursor.y + dragOffsetY) : (cocoaCursor.y - haloSize.height - dragFlipOffsetY)),
                    (cocoaCursor.x - haloSize.width - dragFlipOffsetX, cocoaCursor.y - haloSize.height - dragFlipOffsetY),
                    (cocoaCursor.x + dragOffsetX, cocoaCursor.y - haloSize.height - dragFlipOffsetY),
                    (cocoaCursor.x - haloSize.width - dragFlipOffsetX, cocoaCursor.y + dragOffsetY),
                    (cocoaCursor.x + dragOffsetX, cocoaCursor.y + dragOffsetY),
                ]
                var bestOrigin = CGPoint(x: originX, y: originY)
                var bestDist = distanceFromPoint(cocoaCursor, to: candidateRect)
                for (cx, cy) in candidates {
                    let clampedX = min(max(cx, minAllowedX), maxAllowedX)
                    let clampedY = min(max(cy, minAllowedY), maxAllowedY)
                    let rect = CGRect(origin: CGPoint(x: clampedX, y: clampedY), size: haloSize)
                    let dist = distanceFromPoint(cocoaCursor, to: rect)
                    if dist > bestDist {
                        bestDist = dist
                        bestOrigin = CGPoint(x: clampedX, y: clampedY)
                    }
                    if dist >= minimumHotspotClearancePt {
                        break
                    }
                }
                originX = bestOrigin.x
                originY = bestOrigin.y
            }
        }

        return CGPoint(x: originX.rounded(), y: originY.rounded())
    }

    /// 点到矩形边界的欧氏距离（点在矩形内时返回 0）。
    static func distanceFromPoint(_ point: CGPoint, to rect: CGRect) -> CGFloat {
        let dx: CGFloat
        if point.x < rect.minX {
            dx = rect.minX - point.x
        } else if point.x > rect.maxX {
            dx = point.x - rect.maxX
        } else {
            dx = 0
        }
        let dy: CGFloat
        if point.y < rect.minY {
            dy = rect.minY - point.y
        } else if point.y > rect.maxY {
            dy = point.y - rect.maxY
        } else {
            dy = 0
        }
        return hypot(dx, dy)
    }
}

// MARK: - 双向跨设备文件拖拽状态机（主控端反向接收 + 受控端对称反向拖出，100% 纯逻辑可单测）

/// 主控端作为反向跨设备拖拽接收方（`CrossedToPeer -> ArmedLocal`）的纯逻辑状态机：
/// - 在 `CrossedToPeer` 收到受控端发来的 `0x2B(enter)` 时暂存 `pendingSession`；
/// - 紧随其后的 `0x31 KvmCrossLeave` 到达时决定激活（点亮文件徽标）或因飞行中已松键/松左键立即发 `0x2B(cancel)`；
/// - 容错兜底：若 `0x2B(enter)` 晚于 `0x31` 到达且在 500ms 窗口内，允许延迟激活；
/// - 完整驱动延迟取消三路径：Path A（拖回对端 `resume_source`）、Path B（松快捷键 `cancel` + 吞下一次物理左键抬起）、Path C（按住快捷键松物理左键落点提交 + `commit_source_cancel`）。
struct ReverseInboundDragStateMachine: Equatable, Sendable {
    static let lateArrivalWindowMs: Int64 = 500
    static let pendingExpiryMs: Int64 = 5_000

    struct PendingSession: Equatable, Sendable {
        let payload: DragSessionSyncPayload
        let stagedAtMs: Int64
    }

    enum Effect: Equatable, Sendable {
        case showInboundDragOverlay(iconKind: DragFileIconKind, itemCount: Int)
        case clearInboundDragOverlay
        case sendDragSyncCancel(DragSessionSyncPayload)
        case sendDragSyncResumeSource(DragSessionSyncPayload)
        case sendDragSyncCommitSourceCancel(DragSessionSyncPayload)
        case commitLocalDrop(DragSessionSyncPayload)
    }

    private(set) var pendingSession: PendingSession?
    private(set) var activeSession: DragSessionSyncPayload?
    /// 路径 B 或异常中止时物理左键仍按住：置 `true` 以在本地态持续改写 `.leftMouseDragged -> .mouseMoved` 并吞掉孤立 `.leftMouseUp`
    private(set) var consumeNextPhysicalLeftUp: Bool = false

    var hasPendingSession: Bool { pendingSession != nil }
    var isActive: Bool { activeSession != nil }
    var shouldInterceptLocalLeftDrag: Bool { isActive || consumeNextPhysicalLeftUp }

    /// 在 `CrossedToPeer` 态收到对端受控端发来的 `0x2B(enter)` 时暂存，等待紧随其后的 `0x31 KvmCrossLeave` 激活。
    @discardableResult
    mutating func stagePending(
        _ payload: DragSessionSyncPayload,
        expectedSessionId: UInt32,
        nowMs: Int64 = 0
    ) -> Bool {
        guard payload.action == DragSessionSyncPayload.actionEnter,
              !payload.dragId.isEmpty,
              !payload.token.isEmpty,
              !payload.items.isEmpty else {
            return false
        }
        if expectedSessionId != 0 && payload.kvmSessionId != 0 && payload.kvmSessionId != expectedSessionId {
            return false
        }
        pendingSession = PendingSession(payload: payload, stagedAtMs: nowMs)
        return true
    }

    /// 收到 `0x31 KvmCrossLeave` 跨回本地态时结算暂存会话：
    /// - 若快捷键与物理左键均仍按住 -> 激活反向入站拖拽并点亮文件浮标；
    /// - 否则（飞行中松快捷键或松左键）-> 立即发 `0x2B(cancel)` 通知受控源端取消，并按物理左键状态决定是否吞掉后续孤立抬起。
    mutating func activateOnCrossLeave(
        leavingSessionId: UInt32,
        triggerStillHeld: Bool,
        physicalLeftDown: Bool,
        localHostId: String = ""
    ) -> [Effect] {
        guard let pending = pendingSession else { return [] }
        pendingSession = nil

        if leavingSessionId != 0 && pending.payload.kvmSessionId != 0 && pending.payload.kvmSessionId != leavingSessionId {
            return []
        }

        return activateOrReject(
            pending.payload,
            sessionId: leavingSessionId != 0 ? leavingSessionId : pending.payload.kvmSessionId,
            triggerStillHeld: triggerStillHeld,
            physicalLeftDown: physicalLeftDown,
            localHostId: localHostId
        )
    }

    /// 兜底：若 `0x2B(enter)` 晚于 `0x31 KvmCrossLeave` 到达且在 500ms 窗口内、会话匹配，则立即激活或发取消。
    mutating func activateLateIfEligible(
        _ payload: DragSessionSyncPayload,
        recentLeftSessionId: UInt32,
        recentCrossLeaveAtMs: Int64,
        nowMs: Int64,
        triggerStillHeld: Bool,
        physicalLeftDown: Bool,
        localHostId: String = ""
    ) -> [Effect] {
        guard !isActive,
              payload.action == DragSessionSyncPayload.actionEnter,
              !payload.dragId.isEmpty,
              !payload.token.isEmpty,
              !payload.items.isEmpty,
              recentLeftSessionId != 0 else {
            return []
        }
        let elapsed = nowMs - recentCrossLeaveAtMs
        guard elapsed >= 0 && elapsed <= Self.lateArrivalWindowMs else {
            return []
        }
        if payload.kvmSessionId != 0 && payload.kvmSessionId != recentLeftSessionId {
            return []
        }

        return activateOrReject(
            payload,
            sessionId: recentLeftSessionId,
            triggerStillHeld: triggerStillHeld,
            physicalLeftDown: physicalLeftDown,
            localHostId: localHostId
        )
    }

    /// 收到对端主动发来的 `0x2B(cancel)`（例如受控端 30s 超时或源端异常中止）。
    mutating func handleRemoteCancel(
        _ payload: DragSessionSyncPayload,
        physicalLeftDown: Bool
    ) -> [Effect] {
        if let pending = pendingSession,
           payload.dragId.isEmpty || pending.payload.dragId == payload.dragId {
            pendingSession = nil
        }
        guard let active = activeSession,
              payload.dragId.isEmpty || active.dragId == payload.dragId else {
            return []
        }
        activeSession = nil
        if physicalLeftDown {
            consumeNextPhysicalLeftUp = true
        }
        return [.clearInboundDragOverlay]
    }

    /// 本地态收到物理 `.leftMouseUp`：
    /// - 若处于 `consumeNextPhysicalLeftUp` -> 静默吞并；
    /// - 若处于激活态且快捷键仍按住 -> **Path C**：清理状态 + 发 `0x2B(commit_source_cancel)` + 本地落点拉流提交；
    /// - 若处于激活态但快捷键已松开 -> **Path B 兜底**：清理状态 + 发 `0x2B(cancel)`。
    mutating func handlePhysicalLeftMouseUp(
        triggerStillHeld: Bool,
        localHostId: String = ""
    ) -> (consumeEvent: Bool, effects: [Effect]) {
        if consumeNextPhysicalLeftUp {
            consumeNextPhysicalLeftUp = false
            return (true, [])
        }
        guard let session = activeSession else {
            return (false, [])
        }
        activeSession = nil
        consumeNextPhysicalLeftUp = false

        if triggerStillHeld {
            let cancelSource = DragSessionSyncPayload.makeControlAction(
                dragId: session.dragId,
                kvmSessionId: session.kvmSessionId,
                action: DragSessionSyncPayload.actionCommitSourceCancel,
                originHostId: localHostId
            )
            return (true, [
                .clearInboundDragOverlay,
                .sendDragSyncCommitSourceCancel(cancelSource),
                .commitLocalDrop(session),
            ])
        } else {
            let cancel = DragSessionSyncPayload.makeControlAction(
                dragId: session.dragId,
                kvmSessionId: session.kvmSessionId,
                action: DragSessionSyncPayload.actionCancel,
                originHostId: localHostId
            )
            return (true, [
                .clearInboundDragOverlay,
                .sendDragSyncCancel(cancel),
            ])
        }
    }

    /// **Path B**：主控接收端在松开物理左键前松开跨屏快捷键（`ArmedLocal -> Locked`）。
    mutating func handleTriggerReleased(
        physicalLeftDown: Bool,
        localHostId: String = ""
    ) -> [Effect] {
        guard let session = activeSession else { return [] }
        activeSession = nil
        consumeNextPhysicalLeftUp = physicalLeftDown
        let cancel = DragSessionSyncPayload.makeControlAction(
            dragId: session.dragId,
            kvmSessionId: session.kvmSessionId,
            action: DragSessionSyncPayload.actionCancel,
            originHostId: localHostId
        )
        return [
            .clearInboundDragOverlay,
            .sendDragSyncCancel(cancel),
        ]
    }

    /// **Path A**：主控接收端保持按住快捷键与物理左键再次跨回受控端（`ArmedLocal -> CrossedToPeer(newSessionId)`）。
    /// 必须在 `0x30 KvmCrossEnter` 之前发送 `0x2B(resume_source)`，并保持物理左键按住供对端续接。
    mutating func handleRecrossToPeer(
        newSessionId: UInt32,
        localHostId: String = ""
    ) -> [Effect] {
        guard let session = activeSession else { return [] }
        activeSession = nil
        consumeNextPhysicalLeftUp = false
        let resume = DragSessionSyncPayload.makeControlAction(
            dragId: session.dragId,
            kvmSessionId: newSessionId,
            action: DragSessionSyncPayload.actionResumeSource,
            originHostId: localHostId
        )
        return [
            .clearInboundDragOverlay,
            .sendDragSyncResumeSource(resume),
        ]
    }

    /// 断连 / 睡眠 / `setEnabled(false)` / `3×Esc` / 角色切换等安全中止。
    mutating func handleSafetyAbort(
        physicalLeftDown: Bool,
        localHostId: String = ""
    ) -> [Effect] {
        let aborted = activeSession ?? pendingSession?.payload
        activeSession = nil
        pendingSession = nil
        guard let session = aborted else {
            consumeNextPhysicalLeftUp = false
            return []
        }
        consumeNextPhysicalLeftUp = physicalLeftDown
        let cancel = DragSessionSyncPayload.makeControlAction(
            dragId: session.dragId,
            kvmSessionId: session.kvmSessionId,
            action: DragSessionSyncPayload.actionCancel,
            originHostId: localHostId
        )
        return [
            .clearInboundDragOverlay,
            .sendDragSyncCancel(cancel),
        ]
    }

    /// 新的物理左键按下总是清理历史吞并标记，避免陈旧状态残留。
    mutating func handlePhysicalLeftMouseDown() {
        consumeNextPhysicalLeftUp = false
    }

    /// 若 Path B / 异常中止武装了 `consumeNextPhysicalLeftUp` 后，用户未松左键又重新按快捷键跨入 `CrossedToPeer`
    /// 并在对端松开物理左键，则消费该孤立抬起并清零标记，避免向对端发送无配对的 `MouseButton(Left, up)` 与状态残留。
    mutating func consumePhysicalLeftMouseUpWhileCrossed() -> Bool {
        guard consumeNextPhysicalLeftUp else { return false }
        consumeNextPhysicalLeftUp = false
        return true
    }

    /// 清理超期未配对 `0x31` 的陈旧 `pendingSession`。
    @discardableResult
    mutating func expirePendingIfNeeded(nowMs: Int64) -> Bool {
        guard let pending = pendingSession else { return false }
        if nowMs - pending.stagedAtMs >= Self.pendingExpiryMs {
            pendingSession = nil
            return true
        }
        return false
    }

    private mutating func activateOrReject(
        _ payload: DragSessionSyncPayload,
        sessionId: UInt32,
        triggerStillHeld: Bool,
        physicalLeftDown: Bool,
        localHostId: String
    ) -> [Effect] {
        if triggerStillHeld && physicalLeftDown {
            activeSession = payload
            consumeNextPhysicalLeftUp = false
            let count = max(payload.itemCount, payload.items.count)
            return [.showInboundDragOverlay(iconKind: payload.iconKind, itemCount: count)]
        } else {
            activeSession = nil
            consumeNextPhysicalLeftUp = physicalLeftDown
            let cancel = DragSessionSyncPayload.makeControlAction(
                dragId: payload.dragId,
                kvmSessionId: sessionId,
                action: DragSessionSyncPayload.actionCancel,
                originHostId: localHostId
            )
            return [
                .clearInboundDragOverlay,
                .sendDragSyncCancel(cancel),
            ]
        }
    }
}

/// 受控端作为反向跨设备拖拽拖出源（`ControlledByPeer -> Locked`，对称支持 Windows 当主控时从 Mac 拖回）的纯逻辑挂起状态机：
/// - 跨出时保持源端 `NSDraggingSession` 挂起于菜单栏安全停泊点，启动 30s 超时守卫；
/// - 收到 `commit_source_cancel`（Path C）-> 执行源端安全取消、**严禁吊销 token**；
/// - 收到 `cancel`（Path B / 安全中止）-> 吊销 token + 执行源端安全取消；
/// - 收到 `resume_source`（Path A）-> 吊销 token、切入 1.5s 等待 `0x30` 保护态、**不取消源端拖拽**；
/// - 收到 `0x30` -> 清除等待态并指示无缝恢复左键与拖拽；若 1.5s 内未收到 `0x30` 或总时长超过 30s -> 吊销 token + 执行安全取消防卡死。
struct SuspendedReverseSourceDragStateMachine: Equatable, Sendable {
    static let defaultSuspendTimeoutMs: Int64 = 30_000
    static let resumeCrossEnterGraceMs: Int64 = 1_500

    struct Session: Equatable, Sendable {
        let kvmSessionId: UInt32
        let dragId: String
        let token: String
        let startedAtMs: Int64
        var awaitingCrossEnterSinceMs: Int64?
    }

    enum Effect: Equatable, Sendable {
        case revokeDragToken(String)
        case performAtomicSourceCancelSequence
        case resumeSuspendedSourceDrag
    }

    private(set) var session: Session?

    var isSuspended: Bool { session != nil }
    var isAwaitingCrossEnterForResume: Bool { session?.awaitingCrossEnterSinceMs != nil }

    @discardableResult
    mutating func beginSuspended(
        sessionId: UInt32,
        dragId: String,
        token: String,
        startedAtMs: Int64
    ) -> Bool {
        guard !dragId.isEmpty, !token.isEmpty else { return false }
        session = Session(
            kvmSessionId: sessionId,
            dragId: dragId,
            token: token,
            startedAtMs: startedAtMs,
            awaitingCrossEnterSinceMs: nil
        )
        return true
    }

    /// **Path C**：对端主控已落点提交，受控源端执行安全取消并**保留 token**（30s TTL 供 `0x25` 拉流）。
    mutating func handleCommitSourceCancel(dragId: String) -> [Effect] {
        guard let current = session else { return [] }
        guard dragId.isEmpty || current.dragId == dragId else { return [] }
        session = nil
        return [.performAtomicSourceCancelSequence]
    }

    /// **Path B / 异常取消**：吊销 token 并执行源端安全取消。
    mutating func handleCancel(dragId: String) -> [Effect] {
        guard let current = session else { return [] }
        guard dragId.isEmpty || current.dragId == dragId else { return [] }
        session = nil
        return [
            .revokeDragToken(current.token),
            .performAtomicSourceCancelSequence,
        ]
    }

    /// **Path A**：对端主控拖回本机，在 `0x30` 之前收到 `resume_source`：
    /// 吊销 token、启动 1500ms 等待 `0x30` 保护窗口、**不取消**挂起的源端拖拽。
    mutating func handleResumeSource(dragId: String, nowMs: Int64) -> [Effect] {
        guard var current = session else { return [] }
        guard dragId.isEmpty || current.dragId == dragId else { return [] }
        current.awaitingCrossEnterSinceMs = nowMs
        session = current
        return [.revokeDragToken(current.token)]
    }

    /// 收到 `0x30 KvmCrossEnter`：
    /// - 若正等待 Path A 恢复 -> 清除挂起态并指示恢复左键与拖拽；
    /// - 若此前挂起但未收到 `resume_source` -> 安全兜底吊销 token 并结束旧挂起拖拽，避免残留。
    mutating func handleCrossEnterArrived() -> [Effect] {
        guard let current = session else { return [] }
        session = nil
        if current.awaitingCrossEnterSinceMs != nil {
            return [.resumeSuspendedSourceDrag]
        }
        return [
            .revokeDragToken(current.token),
            .performAtomicSourceCancelSequence,
        ]
    }

    /// 心跳定时巡检：挂起总时长 `>= 30s` 或等待 `0x30` `>= 1500ms` 自动吊销 token 并安全取消，防止源端拖拽永久卡死。
    mutating func checkTimeout(nowMs: Int64) -> [Effect] {
        guard let current = session else { return [] }
        if let resumeAt = current.awaitingCrossEnterSinceMs {
            guard nowMs - resumeAt >= Self.resumeCrossEnterGraceMs else { return [] }
            session = nil
            return [
                .revokeDragToken(current.token),
                .performAtomicSourceCancelSequence,
            ]
        }
        guard nowMs - current.startedAtMs >= Self.defaultSuspendTimeoutMs else { return [] }
        session = nil
        return [
            .revokeDragToken(current.token),
            .performAtomicSourceCancelSequence,
        ]
    }

    /// 断连 / 退出 / 禁用 / `3×Esc` / 角色切换安全中止。
    mutating func handleAbort() -> [Effect] {
        guard let current = session else { return [] }
        session = nil
        return [
            .revokeDragToken(current.token),
            .performAtomicSourceCancelSequence,
        ]
    }
}
