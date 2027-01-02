import AppKit
import ApplicationServices
import Carbon.HIToolbox
import Combine
import CoreGraphics
import Foundation
import MiDisplayCoreFFI

// MARK: - macOS Toggle 模式 Soft KVM 主控器（CGEventTap 全态快捷键拦截 + 三档自适应回报率 + 窄带近边辉光 + 120Hz 拖拽随行徽标）

@MainActor
final class SoftKvmController: ObservableObject {
    @Published var isEnabled: Bool {
        didSet {
            if !isEnabled {
                isEnabled = true
                return
            }
            guard isEnabled != oldValue else { return }
            Config.softKvmEnabled = true
            withTapStateLock { cachedIsEnabled = isEnabled }
            refreshCachedKvmContext()
            reconcileEventTap()
            evaluateAutoPoolIfNeeded(trigger: "enabled")
            AppLogger.shared.info("跨屏键鼠共享 (Soft KVM) 已开启", category: .peer)
        }
    }

    @Published var toggleHotkey: SoftKvmToggleHotkeyConfig {
        didSet {
            let validated = toggleHotkey.isValid ? toggleHotkey : .defaultToggle
            if toggleHotkey != validated {
                toggleHotkey = validated
                return
            }
            guard toggleHotkey != oldValue else { return }
            Config.softKvmToggleHotkey = toggleHotkey
            withTapStateLock { cachedToggleHotkey = toggleHotkey }
            AppLogger.shared.info("Soft KVM 穿越快捷键已更新: \(toggleHotkey.displayString)", category: .peer)
        }
    }

    @Published var swapCmdCtrl: Bool = true {
        didSet {
            if !swapCmdCtrl {
                swapCmdCtrl = true
                return
            }
            Config.softKvmSwapCmdCtrl = true
            withTapStateLock { cachedSwapCmdCtrl = swapCmdCtrl }
            refreshCachedKvmContext()
            syncOutboundKeepaliveBox()
        }
    }

    @Published var switchFocusFollow: Bool {
        didSet {
            guard switchFocusFollow != oldValue else { return }
            Config.softKvmSwitchFocusFollow = switchFocusFollow
        }
    }

    private var wasPeerConnected: Bool = false

    @Published private(set) var currentState: SoftKvmState = .locked
    @Published private(set) var isCrossingActive: Bool = false
    @Published private(set) var isCursorLockedOnPeer: Bool = false
    @Published private(set) var effectiveMousePollingHz: Int = KvmPollingRateTier.wifi250Hz.nominalHz
    @Published private(set) var crossMouseSpeedScale: Double = 1.0
    @Published private(set) var isAccessibilityTrusted: Bool = false {
        didSet {
            withTapStateLock { cachedAccessibilityTrusted = isAccessibilityTrusted }
        }
    }
    @Published private(set) var isTapActive: Bool = false
    @Published private(set) var lastStatusNotice: String?
    @Published private(set) var kvmEngineBackend: KvmEngineBackend = .legacy {
        didSet {
            withTapStateLock { cachedKvmEngineBackend = kvmEngineBackend }
        }
    }

    /// 运行时切换后端（`.legacy` ↔ `.rustCoreV3`）时触发，通知 `AppState` 重新接线或解绑 DDC / PeerLink / 校准控制器。
    var onSynergyBridgeChanged: ((RustSynergyBridge?) -> Void)?
    private(set) var rustSynergyBridge: RustSynergyBridge? {
        didSet {
            withTapStateLock { cachedRustSynergyBridge = rustSynergyBridge }
        }
    }
    private var lastSecureEventInputEnabled: Bool = false
    private var lastSyncedRustPoolMode: UInt8 = KvmPoolModeCode.locked
    private var lastSyncedRustFocusHostId: String = ""
    private var lastSyncedRustPollingHz: UInt16 = 0
    private var lastRegisteredRustPeerHostId: String?

    var lockedPeerDisplayName: String {
        peerLink.peerTopology?.hostName ?? peerLink.pairedPeer?.peerHostName ?? "对端设备"
    }

    var activeFocusHostDisplayName: String {
        if withTapStateLock({ stateMachine.state.isPooledLocalFocus }) {
            return peerLink.localHostName
        }
        return lockedPeerDisplayName
    }

    var activeLeaseOwnerHostId: String? {
        withTapStateLock { motionLease.activeHolder(atMonoUs: PeerClockSync.monotonicNowUs()) }
    }

    var activeFocusHostId: String? {
        let id = withTapStateLock { stateMachine.ledger.activeFocusHostId }
        return id.isEmpty ? nil : id
    }

    var activeSessionId: UInt32? {
        withTapStateLock { stateMachine.activeSessionId }
    }

    var isPeerLeaseHoldingLocalCursor: Bool {
        withTapStateLock {
            guard stateMachine.state.isPooledLocalFocus else { return false }
            let peerId = cachedPeerHostId
            guard !peerId.isEmpty else { return false }
            return motionLease.isHeldByPeer(peerId, atMonoUs: PeerClockSync.monotonicNowUs())
        }
    }

    /// 本机物理鼠标左键是否正在远端焦点会话中按住不放（含刚跨回本机 500ms 迟到窗口）
    var isLocalPhysicalLeftHeldFromRemoteSession: Bool {
        withTapStateLock {
            if stateMachine.state.isPooledRemoteFocus {
                return physicalLeftHeldInRemoteSession || localHeldMouseButtons.contains(.left)
            }
            guard physicalLeftHeldInRemoteSession || localHeldMouseButtons.contains(.left) else {
                return false
            }
            guard lastCrossLeaveSessionId != 0 else { return false }
            let elapsed = currentStateMachineNowMsOffMain() - lastCrossLeaveAtMs
            return elapsed >= 0 && elapsed <= ReverseInboundDragStateMachine.lateArrivalWindowMs
        }
    }

    /// 供 `ClipboardSyncController` 区分 `0x2B(enter)` 应走反向拖回（`ReverseInboundDrag`）还是正向拖入（`activeInboundDragSession`）
    var isReverseInboundDragEligible: Bool {
        withTapStateLock {
            if stateMachine.state.isPooledRemoteFocus {
                return physicalLeftHeldInRemoteSession || localHeldMouseButtons.contains(.left)
            }
            if stateMachine.state.isPooledLocalFocus {
                return physicalLeftHeldInRemoteSession
                    && lastCrossLeaveSessionId != 0
                    && (currentStateMachineNowMsOffMain() - lastCrossLeaveAtMs) <= ReverseInboundDragStateMachine.lateArrivalWindowMs
            }
            return false
        }
    }

    static let windowsSecureDesktopUacNotice = "Windows 正在等待 UAC 授权或处于锁屏，已恢复独立光标控制"
    private var statusNoticeClearWorkItem: DispatchWorkItem?

    /// 设置页正在录制自定义跨屏快捷键时置 true，暂停本控制器拦截避免互相冲突
    var isRecordingCustomTrigger: Bool = false {
        didSet {
            withTapStateLock { cachedIsRecordingCustomTrigger = isRecordingCustomTrigger }
            if isRecordingCustomTrigger && (currentState != .locked || hasActiveSessionOrReverseDragState) {
                emergencyReleaseAndReset(reason: "recording_shortcut")
            } else if !isRecordingCustomTrigger && oldValue {
                evaluateAutoPoolIfNeeded(trigger: "shortcut_record_end")
            }
        }
    }

    /// 由 `AppState` 注入：提供当前智能显示器 `PortHostSync` 租约快照，用于判断对端是否确无活跃可见画面
    var smartMonitorPortLeasesProvider: () -> [[PortHostLease]] = { [] }
    /// 由 `ScreenCalibrationController` 注入：实屏红/蓝校准态的蓝带拖拽仲裁与 Done Pill 放行钩子
    weak var calibrationController: ScreenCalibrationController?
    /// 由 `AppState` 注入：方案 #2/#4 跨设备拖拽一次性令牌授权、吊销、受控态结束清理与主控反向落点提交
    var dragTokenAuthorizer: ((LocalDragCandidateIndex) -> String)?
    var dragTokenRevoker: ((String) -> Void)?
    var onControlledSessionEnded: (() -> Void)?
    var onReverseInboundDropCommit: (@MainActor (DragSessionSyncPayload, CGPoint) -> Void)?
    var onCrossedSessionTelemetryStarted: (() -> Void)?
    var onBuildGpuiPerfSessionDeltaLine: (() -> String?)?

    private nonisolated let tapStateLock = NSRecursiveLock()
    private nonisolated let coalesceQueue = DispatchQueue(label: "com.midisplay.softkvm.coalesce", qos: .userInteractive)
    private nonisolated let peerConnection: PeerConnectionEngine
    private nonisolated let localHostIdCached: String

    @inline(__always)
    nonisolated private func withTapStateLock<T>(_ body: () throws -> T) rethrows -> T {
        tapStateLock.lock()
        defer { tapStateLock.unlock() }
        return try body()
    }

    private nonisolated static let cgEventUnacceleratedPointerMovementX = CGEventField(rawValue: 170)!
    private nonisolated static let cgEventUnacceleratedPointerMovementY = CGEventField(rawValue: 171)!

    /// 独立 `.userInteractive` RunLoop 线程，彻底隔离 `CGEventTap` 回调与主线程 AppKit/GPUI 渲染。
    private final class EventTapRunLoopThread: @unchecked Sendable {
        private let lock = NSLock()
        private let readySemaphore = DispatchSemaphore(value: 0)
        private let exitSemaphore = DispatchSemaphore(value: 0)
        private var thread: Thread?
        private var _runLoop: CFRunLoop?
        private var keepAlivePort: Port?
        private var shouldStop: Bool = false
        private var started: Bool = false
        private var stopped: Bool = false

        var runLoop: CFRunLoop? {
            lock.lock()
            defer { lock.unlock() }
            return _runLoop
        }

        func startIfNeeded() -> CFRunLoop? {
            lock.lock()
            if started && !shouldStop && !stopped {
                let rl = _runLoop
                lock.unlock()
                return rl
            }
            started = true
            shouldStop = false
            stopped = false
            let worker = Thread {
                self.runLoopMain()
            }
            worker.name = "com.midisplay.softkvm.event-tap"
            worker.qualityOfService = .userInteractive
            thread = worker
            lock.unlock()

            worker.start()
            _ = readySemaphore.wait(timeout: .now() + .seconds(2))

            lock.lock()
            let rl = _runLoop
            lock.unlock()
            return rl
        }

        private func runLoopMain() {
            let rl = CFRunLoopGetCurrent()
            let port = NSMachPort()
            RunLoop.current.add(port, forMode: .common)

            lock.lock()
            _runLoop = rl
            keepAlivePort = port
            let stopImmediately = shouldStop
            lock.unlock()

            readySemaphore.signal()

            if !stopImmediately {
                while true {
                    lock.lock()
                    let stopNow = shouldStop
                    lock.unlock()
                    if stopNow { break }
                    CFRunLoopRun()
                }
            }

            RunLoop.current.remove(port, forMode: .common)
            port.invalidate()

            lock.lock()
            keepAlivePort = nil
            _runLoop = nil
            stopped = true
            thread = nil
            lock.unlock()

            exitSemaphore.signal()
        }

        func addSource(_ source: CFRunLoopSource) -> Bool {
            guard let rl = startIfNeeded() else { return false }
            CFRunLoopAddSource(rl, source, .commonModes)
            CFRunLoopWakeUp(rl)
            return true
        }

        func removeSource(_ source: CFRunLoopSource) {
            lock.lock()
            let rl = _runLoop
            lock.unlock()
            guard let rl else { return }
            CFRunLoopRemoveSource(rl, source, .commonModes)
            CFRunLoopWakeUp(rl)
        }

        func stop(waitForExit: Bool) {
            lock.lock()
            guard started, !stopped else {
                shouldStop = true
                lock.unlock()
                return
            }
            shouldStop = true
            let rl = _runLoop
            lock.unlock()

            if let rl {
                CFRunLoopPerformBlock(rl, CFRunLoopMode.commonModes.rawValue) {
                    CFRunLoopStop(rl)
                }
                CFRunLoopStop(rl)
                CFRunLoopWakeUp(rl)
            }
            if waitForExit {
                _ = exitSemaphore.wait(timeout: .now() + .milliseconds(500))
            }
        }

        deinit {
            stop(waitForExit: false)
        }
    }

    private nonisolated(unsafe) var isCalibrationSessionActive: Bool = false
    private nonisolated(unsafe) var calibrationIsDriver: Bool = false
    private nonisolated(unsafe) var calibrationDonePillMouseDownActive: Bool = false
    private nonisolated(unsafe) var cachedCalibrationUsesDirectAppKit: Bool = false
    private nonisolated(unsafe) var cachedCalibrationSeamDragging: Bool = false
    private nonisolated(unsafe) var cachedOverlayHasActiveDragBadge: Bool = false
    private nonisolated(unsafe) var calibrationEscInterceptor = KvmCalibrationEscInterceptor()
    private var calibrationEscPendingUpFallbackWorkItem: DispatchWorkItem?
    private nonisolated(unsafe) var calibrationDragCursorHidden: Bool = false

    private nonisolated(unsafe) var cachedIsEnabled: Bool = true
    private nonisolated(unsafe) var cachedToggleHotkey: SoftKvmToggleHotkeyConfig = .defaultToggle
    private nonisolated(unsafe) var cachedSwapCmdCtrl: Bool = true
    private nonisolated(unsafe) var cachedAccessibilityTrusted: Bool = false
    private nonisolated(unsafe) var cachedIsRecordingCustomTrigger: Bool = false
    private nonisolated(unsafe) var cachedPassThroughCrossedBrightnessKeys: Bool = false
    private nonisolated(unsafe) var cachedKvmEngineBackend: KvmEngineBackend = .legacy
    private nonisolated(unsafe) var cachedRustSynergyBridge: RustSynergyBridge? = nil
    private nonisolated(unsafe) var cachedPeerHostId: String = ""
    private nonisolated(unsafe) var cachedPeerOsTag: String = "windows"
    private nonisolated(unsafe) var cachedPeerIsConnected: Bool = false
    private nonisolated(unsafe) var cachedPeerSupportsRawUnscaledMouseDelta: Bool = false
    private nonisolated(unsafe) var cachedKvmContext: SoftKvmContext? = nil
    private nonisolated(unsafe) var cachedCanonicalEpochOffsetMs: Int64 = 0

    private var effectiveEnabled: Bool { isEnabled || isCalibrationSessionActive }
    private nonisolated var effectiveEnabledOffMain: Bool { cachedIsEnabled || isCalibrationSessionActive }
    private nonisolated(unsafe) var lastOutboundCrossingEpochMs: Int64 = 0
    private nonisolated(unsafe) var lastSyntheticHidPostNowMs: Int64 = 0
    private var lastRemoteFocusInboundBatchWarnMs: Int64 = 0
    private nonisolated(unsafe) var lastStateMachineNowMs: Int64 = 0
    private var autoPoolBackoffUntilMs: Int64 = 0
    private var calibrationAbortCooldownUntilMs: Int64 = 0
    private var calibrationAbortReevalWorkItem: DispatchWorkItem?
    private var isScreenLockedOrSessionInactive: Bool = false
    private var recentUnlockLocalFocusUntilMs: Int64 = 0
    private var isInCursorSafetyFallback: Bool = false
    private var lastPooledAxCheckUptime: TimeInterval = 0
    private nonisolated var hasActiveCrossDeviceDragOffMain: Bool {
        deferredDragSM.hasActiveSession
            || reverseInboundDragSM.isActive
            || reverseInboundDragSM.hasPendingSession
            || suspendedReverseSourceDragSM.isSuspended
    }
    private var hasActiveCrossDeviceDrag: Bool {
        withTapStateLock { hasActiveCrossDeviceDragOffMain }
    }
    private var hasActiveSessionOrReverseDragState: Bool {
        withTapStateLock {
            stateMachine.state != .locked
                || stateMachine.isCrossingToggleActive
                || stateMachine.isRemoteCrossingActive
                || stateMachine.ledger.poolMode != .locked
                || suspendedReverseSourceDragSM.isSuspended
                || reverseInboundDragSM.isActive
                || reverseInboundDragSM.hasPendingSession
        }
    }
    var liveStateMachineState: SoftKvmState { withTapStateLock { stateMachine.state } }
    var currentInjectedCursorPos: CGPoint { withTapStateLock { injectedCursorPos } }
    var currentDropTargetCGPoint: CGPoint {
        if isPeerLeaseHoldingLocalCursor || withTapStateLock({ stateMachine.state.isControlledByPeer }) {
            return withTapStateLock { injectedCursorPos }
        }
        let lastLocal = withTapStateLock { lastLocalCursorPoint }
        return lastLocal != .zero ? lastLocal : currentCursorCGPoint()
    }

    private unowned let peerLink: PeerLinkController
    private let overlay = CursorPortalOverlayController()
    private let dragMonitor = MacDragSessionMonitor()
    private nonisolated(unsafe) var deferredDragSM = DeferredSourceDragStateMachine()
    private nonisolated(unsafe) var reverseInboundDragSM = ReverseInboundDragStateMachine()
    private nonisolated(unsafe) var lastCrossLeaveSessionId: UInt32 = 0
    private nonisolated(unsafe) var lastCrossLeaveAtMs: Int64 = 0
    private nonisolated(unsafe) var suspendedReverseSourceDragSM = SuspendedReverseSourceDragStateMachine()
    private nonisolated(unsafe) var suspendedReverseDragParkPoint: CGPoint?
    private var lastSuspendedReverseDragCandidate: LocalDragCandidateIndex?
    private var resumedReverseSourceCandidate: LocalDragCandidateIndex?
    private var controlledDragStartPoint: CGPoint?
    private var controlledDragOriginCGPoint: CGPoint?
    private var controlledDragThresholdMet: Bool = false
    private var controlledDragGestureId: UInt64 = 0
    private var isInboundRemoteFileDragActive: Bool = false
    private var remoteLeftMouseDownInjectedToOs: Bool = false
    private var activeSourceDragOwner: SourceDragAppIdentity?
    private nonisolated(unsafe) var sourceDragCancelGeneration: UInt64 = 0
    private nonisolated(unsafe) var preserveLocalDragOnNextRestore: Bool = false
    private nonisolated var hasActiveParkedSourceDragOffMain: Bool {
        deferredDragSM.hasActiveSession || suspendedReverseSourceDragSM.isSuspended
    }
    private var hasActiveParkedSourceDrag: Bool {
        withTapStateLock { hasActiveParkedSourceDragOffMain }
    }
    private nonisolated var activeSourceDragSafeParkPointOffMain: CGPoint? {
        if suspendedReverseSourceDragSM.isSuspended {
            return suspendedReverseDragParkPoint ?? (lastParkingPoint != .zero ? lastParkingPoint : nil)
        }
        if deferredDragSM.hasActiveSession {
            return lastParkingPoint != .zero ? lastParkingPoint : nil
        }
        return nil
    }
    private var activeSourceDragSafeParkPoint: CGPoint? {
        withTapStateLock { activeSourceDragSafeParkPointOffMain }
    }
    private nonisolated(unsafe) var stateMachine = SoftKvmStateMachine()
    private nonisolated(unsafe) var inboundMouseScaler = KvmRelativeMouseScaler(scale: 1.0)
    private nonisolated(unsafe) var pollingController = KvmAdaptivePollingRateController()
    private var remoteAuthoritativePollingHz: Int?
    private var lastBroadcastControllerPollingHz: Int = 0
    private nonisolated(unsafe) var mouseCoalescer = KvmMouseDeltaCoalescer(windowMs: SoftKvmWireConstants.mouseCoalesceWindowMs)
    private nonisolated(unsafe) var wheelCoalescer = KvmWheelDeltaCoalescer(windowMs: SoftKvmWireConstants.wheelCoalesceWindowMs)
    private nonisolated(unsafe) var wheelAccumulator = KvmScrollWheelAccumulator()
    private nonisolated(unsafe) var wheelOptions = MacWheelOptions()
    private nonisolated(unsafe) var wheelPlayback = MacWheelPlayback()
    private nonisolated(unsafe) var wheelPlaybackTimer: DispatchSourceTimer?
    private nonisolated(unsafe) var pendingMouseIsRawUnscaled: Bool? = nil

    var wheelSettings: (options: MacWheelOptions, natural: Bool) {
        withTapStateLock { (wheelOptions, cachedNaturalScrolling) }
    }

    func setWheelReverseEnabled(_ enabled: Bool) {
        updateWheelOptions { $0.reverse = enabled }
    }

    func setTrackpadReverseEnabled(_ enabled: Bool) {
        updateWheelOptions { $0.trackpadReverse = enabled }
    }

    func setWheelSmoothEnabled(_ enabled: Bool) {
        updateWheelOptions { $0.smooth = enabled }
    }

    private func updateWheelOptions(_ change: (inout MacWheelOptions) -> Void) {
        var next = withTapStateLock { wheelOptions }
        change(&next)
        guard withTapStateLock({ wheelOptions != next }) else { return }
        objectWillChange.send()
        withTapStateLock {
            cancelWheelPlaybackLocked()
            wheelOptions = next
        }
        next.save()
        reconcileEventTap()
    }

    private func refreshNaturalScrolling() {
        let natural = Self.queryNaturalScrollingSetting()
        guard withTapStateLock({ cachedNaturalScrolling != natural }) else { return }
        objectWillChange.send()
        withTapStateLock { cachedNaturalScrolling = natural }
    }

    // 窄带近边辉光缓存与量化去重状态（步长 0.02，杜绝高频无谓重绘）
    private nonisolated(unsafe) var cachedActiveSeams: [SoftKvmResolvedSeam] = []
    private nonisolated(unsafe) var lastDispatchedGlowVisible: Bool = false
    private nonisolated(unsafe) var lastDispatchedGlowSeamId: String? = nil
    private nonisolated(unsafe) var lastDispatchedGlowAlphaBucket: Int = -1
    private nonisolated(unsafe) var lastGlowPosition: Double = -1
    private nonisolated(unsafe) var glowLanding: (seamId: String, farthest: Double)?
    private nonisolated(unsafe) var glowFrameCutoff: UInt64 = 0
    private typealias PendingGlowOverlay = (mode: SoftKvmOverlayMode, cursor: CGPoint, departingTo: String?)
    private nonisolated(unsafe) var pendingGlow: (sample: SoftKvmEdgeGlowState, generation: UInt64)?
    private nonisolated(unsafe) var edgeGlowDispatchGeneration: UInt64 = 0
    private let glowQueue = DispatchQueue(label: "com.midisplay.edge-glow", qos: .utility)
    private var outboundGlow: KvmEdgeGlowPacket = .hidden
    private var outboundGlowGeneration: UInt64 = 0
    private var glowSendInFlight = false
    private var glowSendScheduled = false
    private var lastGlowSend: UInt64 = 0
    private var glowPulse: DispatchSourceTimer?
    private var glowExpiry: DispatchSourceTimer?
    private nonisolated(unsafe) var previewSeams: [SoftKvmResolvedSeam] = []

    private final class OutboundKeepalivePumpBox: @unchecked Sendable {
        private let lock = NSLock()
        private weak var connection: PeerConnectionEngine?
        private var encodedKeepalive: Data?
        private var lastSlowSendWarnUptime: TimeInterval = 0
        private var sendQueueWaitStats = KvmLatencyStats(capacity: 512)
        private var sendCallStats = KvmLatencyStats(capacity: 512)
        private var pendingSendDurationSamples: [(ms: Double, nowMs: Int64)] = []
        var onSlowSendBlockingHint: (() -> Void)?

        init(connection: PeerConnectionEngine) {
            self.connection = connection
        }

        func update(encodedKeepalive: Data?) {
            lock.lock()
            self.encodedKeepalive = encodedKeepalive
            lock.unlock()
        }

        func resetSendTelemetry() {
            lock.lock()
            sendQueueWaitStats.reset()
            sendCallStats.reset()
            pendingSendDurationSamples.removeAll(keepingCapacity: true)
            lock.unlock()
        }

        func drainSendTelemetry() -> (queueWait: KvmLatencyStats, sendCall: KvmLatencyStats) {
            lock.lock()
            let qw = sendQueueWaitStats
            let sc = sendCallStats
            sendQueueWaitStats.reset()
            sendCallStats.reset()
            lock.unlock()
            return (qw, sc)
        }

        func drainSendDurationSamples() -> [(ms: Double, nowMs: Int64)] {
            lock.lock()
            let samples = pendingSendDurationSamples
            pendingSendDurationSamples.removeAll(keepingCapacity: true)
            lock.unlock()
            return samples
        }

        func pumpIfActive() {
            lock.lock()
            let payload = encodedKeepalive
            let conn = connection
            lock.unlock()
            guard let payload, let conn else { return }
            sendWithStallGuard(conn: conn, msgType: .kvmInputBatch, payload: payload, enqueuedNs: nil, recordTelemetry: false)
        }

        func sendBinary(msgType: PeerMessageType, payload: Data, enqueuedNs: UInt64? = nil) {
            lock.lock()
            let conn = connection
            lock.unlock()
            guard let conn else { return }
            sendWithStallGuard(
                conn: conn,
                msgType: msgType,
                payload: payload,
                enqueuedNs: enqueuedNs,
                recordTelemetry: msgType == .kvmInputBatch
            )
        }

        func sendRawJSON(msgType: PeerMessageType, jsonData: Data, enqueuedNs: UInt64? = nil) {
            lock.lock()
            let conn = connection
            lock.unlock()
            guard let conn else { return }
            sendWithStallGuard(conn: conn, msgType: msgType, payload: jsonData, enqueuedNs: enqueuedNs, recordTelemetry: false)
        }

        private func sendWithStallGuard(
            conn: PeerConnectionEngine,
            msgType: PeerMessageType,
            payload: Data,
            enqueuedNs: UInt64?,
            recordTelemetry: Bool
        ) {
            let t0Ns = DispatchTime.now().uptimeNanoseconds
            let queueWaitMs: Double? = enqueuedNs.map { enq in
                t0Ns >= enq ? Double(t0Ns - enq) / 1_000_000.0 : 0.0
            }
            _ = conn.sendControl(msgType: msgType, payload: payload)
            let t1Ns = DispatchTime.now().uptimeNanoseconds
            let elapsedMs = t1Ns >= t0Ns ? Double(t1Ns - t0Ns) / 1_000_000.0 : 0.0

            if recordTelemetry {
                let sampleNowMs = Int64(t1Ns / 1_000_000)
                var slowHintCallback: (() -> Void)?
                lock.lock()
                if let queueWaitMs {
                    sendQueueWaitStats.record(queueWaitMs)
                }
                sendCallStats.record(elapsedMs)
                if pendingSendDurationSamples.count >= 128 {
                    pendingSendDurationSamples.removeFirst(pendingSendDurationSamples.count - 127)
                }
                pendingSendDurationSamples.append((ms: elapsedMs, nowMs: sampleNowMs))
                if elapsedMs >= KvmAdaptivePollingRateController.slowSendThresholdMs {
                    slowHintCallback = onSlowSendBlockingHint
                }
                lock.unlock()
                if let slowHintCallback {
                    DispatchQueue.main.async {
                        slowHintCallback()
                    }
                }
            }

            if elapsedMs >= 25.0 {
                let now = ProcessInfo.processInfo.systemUptime
                lock.lock()
                let shouldWarn = (now - lastSlowSendWarnUptime) >= 2.0
                if shouldWarn {
                    lastSlowSendWarnUptime = now
                }
                lock.unlock()
                if shouldWarn {
                    AppLogger.shared.warning(
                        String(format: "Soft KVM Control TCP 发送慢帧: %.1fms (type=0x%02X, bytes=%d)", elapsedMs, msgType.rawValue, payload.count),
                        category: .peer
                    )
                }
            }
        }
    }

    private enum TapMode: Equatable {
        case none
        /// 未配对时不订阅热键，仅在平滑开启时订阅用来停止滚动的点击。
        case local(hotkeys: Bool, wheel: Bool, smooth: Bool)
        /// 合体激活态（`PooledLocalFocus` / `PooledRemoteFocus`）与校准态：全量 `.cghidEventTap`
        case pooledFull
    }

    // Soft KVM v2 对等外设池化仲裁器：双鼠 MotionLease、双盘 UnifiedKeyMergeQueue 与双源修饰键并集 PerSourceKeyTracker
    private nonisolated(unsafe) var motionLease = MotionLeaseArbiter()
    private nonisolated(unsafe) var keyMergeQueue = UnifiedKeyMergeQueue()
    private nonisolated(unsafe) var perSourceKeys = PerSourceKeyTracker()
    private var keyMergeTimer: DispatchSourceTimer?
    private var keyMergeTimerDeadlineMonoUs: Int64?
    private nonisolated(unsafe) var nextLocalKeySeq: UInt32 = 1
    private var nextRemoteFallbackKeySeq: UInt32 = 1
    private nonisolated(unsafe) var nextOutboundEventSeq: UInt32 = 1
    private nonisolated(unsafe) var lastOutboundUnifiedTsUs: Int64 = 0
    private nonisolated(unsafe) var pendingMouseCoalesceUnifiedTsUs: Int64?
    private nonisolated(unsafe) var pendingWheelCoalesceUnifiedTsUs: Int64?
    private nonisolated(unsafe) var nativePassthroughDownSet: Set<UInt16> = []
    private nonisolated(unsafe) var isLocalCursorDissociatedForPeerLease: Bool = false
    private nonisolated(unsafe) var physicalLeftHeldInRemoteSession: Bool = false
    private var lastBroadcastedPooledHighRate: Bool = false

    private nonisolated(unsafe) var eventTap: CFMachPort?
    private nonisolated(unsafe) var runLoopSource: CFRunLoopSource?
    private nonisolated(unsafe) var eventTapThread: EventTapRunLoopThread?
    private nonisolated(unsafe) var currentTapMode: TapMode = .none
    private nonisolated(unsafe) var currentTapLocationLabel: String = "none"
    private nonisolated(unsafe) var coalesceTimer: DispatchSourceTimer?
    private nonisolated(unsafe) var coalesceTimerDeadlineMs: Double?
    private var heartbeatTimer: DispatchSourceTimer?
    private var heartbeatTimerIntervalMs: Int = 0
    private var lastFastHeartbeatTickUptimeNs: UInt64?
    private let transportKeepaliveTracker = SoftKvmTransportKeepaliveTracker()
    private var heartbeatStallGuard = SoftKvmHeartbeatStallGuard()
    private var backgroundKeepaliveTimer: DispatchSourceTimer?
    private nonisolated let keepalivePumpQueue = DispatchQueue(label: "com.midisplay.softkvm.keepalive", qos: .userInteractive)
    private let axTrustProbeQueue = DispatchQueue(label: "com.midisplay.softkvm.ax-probe", qos: .utility)
    private let secureInputProbeQueue = DispatchQueue(label: "com.midisplay.softkvm.secure-input-probe", qos: .utility)
    private var isAxTrustProbeInFlight: Bool = false
    private var pendingAxTrustProbeCallbacks: [(Bool) -> Void] = []
    private var isSecureInputProbeInFlight: Bool = false
    private var pendingSecureInputForceNotify: Bool = false
    private var lastSecureInputProbeUptime: TimeInterval = 0
    private nonisolated let keepalivePumpBox: OutboundKeepalivePumpBox
    private var sessionActivityToken: NSObjectProtocol?
    private var permissionPollTimer: Timer?
    private var peerLinkCancellable: AnyCancellable?
    private var localTopologyCancellable: AnyCancellable?
    private var peerTopologyCancellable: AnyCancellable?
    private var unifiedLayoutCancellable: AnyCancellable?
    private var lastKnownActiveLocalDisplayKeys: Set<String> = []
    private var hasInitializedLocalDisplayKeys: Bool = false
    private var recentlyAppearedLocalDisplayKeyInCrossed: String?
    private var pendingSwitchFocusHandoff: PendingSwitchFocusHandoff?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var distributedObservers: [NSObjectProtocol] = []
    private var screenParametersObserver: NSObjectProtocol?
    private var cursorReassertWorkItem: DispatchWorkItem?
    private nonisolated(unsafe) var lastObservedState: SoftKvmState = .locked
    private nonisolated(unsafe) var lastObservedPoolMode: SoftKvmPoolMode = .locked
    private nonisolated(unsafe) var lastObservedCursorLocked: Bool = false
    private nonisolated(unsafe) var lastTapQueueWarnNs: UInt64 = 0
    private nonisolated(unsafe) var lastMainThreadPhase: StaticString = "idle"
    private nonisolated(unsafe) var lastMainThreadPhaseUptimeNs: UInt64 = 0
    private var overlayApplyGeneration: UInt64 = 0
    private var postCrossDeferredUiGeneration: UInt64 = 0
    private nonisolated(unsafe) var cachedActiveDisplayRects: [CGRect] = []
    private var cachedActiveDisplayInfos: [(rect: CGRect, displayId: CGDirectDisplayID, refreshRateHz: Double)] = []
    private nonisolated(unsafe) var cachedSafeMenuBarCandidates: [SafeMenuBarDisplayCandidate] = []
    private nonisolated(unsafe) var cachedScreensHaveSeparateSpaces: Bool = true
    private var cachedFrontmostAppIdentity: SourceDragAppIdentity?
    private nonisolated(unsafe) var lastParkingPoint: CGPoint = .zero

    // 跨屏会话轻量分段遥测状态（仅计数与延迟分布，严禁记录任何按键字符/键码）
    private struct CrossedFirstFrameSample {
        let dtFromWarpMs: Double
        let dx: Int32
        let dy: Int32
        let loc: CGPoint
    }

    private nonisolated(unsafe) var telemetryTracker = KvmSessionTelemetryTracker()
    private var telemetrySessionId: UInt32?
    private var telemetrySessionStartUptime: TimeInterval = 0
    private var telemetryWindowStartUptime: TimeInterval = 0
    private nonisolated(unsafe) var enterWarpTimestampNs: UInt64 = 0
    private nonisolated(unsafe) var lastAssociateErrorRaw: Int32 = 0
    private nonisolated(unsafe) var pendingCrossOriginCursor: CGPoint?
    private nonisolated(unsafe) var pendingCrossOriginDelta: CGVector = .zero
    private nonisolated(unsafe) var firstFrameSamplesSessionId: UInt32?
    private nonisolated(unsafe) var firstFrameSamples: [CrossedFirstFrameSample] = []
    private nonisolated(unsafe) var firstWireMoves: [(dtMs: Double, dx: Int32, dy: Int32)] = []
    private nonisolated(unsafe) var firstFrameSamplesLogged: Bool = false
    private nonisolated(unsafe) var postWarpDeltaFilter = KvmPostWarpDeltaFilter()
    private nonisolated(unsafe) var lastObservedCrossedCursorLocation: CGPoint?
    private nonisolated(unsafe) var nonDragDriftReassertCount: Int = 0
    private nonisolated(unsafe) var droppedPostWarpFrameCount: Int = 0
    private nonisolated(unsafe) var hadPriorPeerLeaseDissociationInSession: Bool = false
    private nonisolated(unsafe) var loggedPostEnterSpikeDropCountInSession: Int = 0

    // 本地物理输入追踪（Toggle 快捷键主键吞并 + 防粘键记账）
    private nonisolated(unsafe) var localModifierFlags: CGEventFlags = []
    private nonisolated(unsafe) var localHeldKeyCodes: Set<UInt16> = []
    private nonisolated(unsafe) var localHeldMouseButtons: Set<KvmMouseButton> = []
    /// 在本地态未消费（已放行给 macOS 内核）的按键集合；跨屏后收到其抬起事件时必须放行，防止 macOS 粘键
    private nonisolated(unsafe) var keysPassedToLocalOs: Set<UInt16> = []
    /// 跨机焦点态（`isPooledRemoteFocus`）下，是否放行裸/Shift F14/F15 给下层 `VolumeKeyInterceptor` 转为 `0x16`
    var shouldPassThroughCrossedBrightnessFunctionKeys: () -> Bool = { false } {
        didSet {
            let next = shouldPassThroughCrossedBrightnessFunctionKeys()
            withTapStateLock { cachedPassThroughCrossedBrightnessKeys = next }
        }
    }

    /// 命中 Toggle 跨屏快捷键的主键集合；吞掉其 keyDown/repeat 与随后匹配的 keyUp，严禁透传给被控端或本机应用
    private nonisolated(unsafe) var suppressedToggleKeyCodes: Set<UInt16> = []
    /// 跨机焦点态下已放行给 `VolumeKeyInterceptor` 的 F14/F15 亮度键集合（确保 keyDown/keyUp 成对透传不进 0x32）
    private nonisolated(unsafe) var passedThroughBrightnessKeyCodes: Set<UInt16> = []
    /// 当前 `CrossedToPeer` 会话内实际已向对端发送过 `keyDown` 的键码集合（用于精确补发 `keyUp` 防粘键）
    private nonisolated(unsafe) var forwardedRemoteKeyCodes: Set<UInt16> = []
    private nonisolated(unsafe) var lastLocalCursorPoint: CGPoint = .zero
    /// 最近一次从跨屏态恢复并 `CGWarpMouseCursorPosition` 时的 Mach 单调纳秒时间戳，用于丢弃 Warp 前停泊点旧管道帧
    private nonisolated(unsafe) var returnWarpTimestampNs: UInt64 = 0
    /// 跨屏返回或零跳变交接的有界空间收敛围栏（拦截 WindowServer 尚未生效 Warp 前仍位于旧屏锚点的在途帧）
    private nonisolated(unsafe) var returnWarpSpatialFence = KvmReturnWarpSpatialFence()
    /// 最近一次被物理挡墙钳位回本屏边缘时 `CGWarp` 引入的微小位移补偿（防止下一帧 `.mouseEventDeltaX/Y` 被反向冲抵）
    private nonisolated(unsafe) var lastBezelClampWarpOffset: (dx: Double, dy: Double, atNs: UInt64) = (0, 0, 0)

    // 本地左键记账与纯内存 O(1) 拖拽手势跟踪（<5µs，100% 透传，服务方案 #2/#4 拖拽阻尼与 Wave 3 跨机拖文件）
    private nonisolated(unsafe) var mouseLeftPassedToLocalOs: Bool = false
    private nonisolated(unsafe) var localDragStartPoint: CGPoint?
    private nonisolated(unsafe) var localDragOriginCGPoint: CGPoint?
    private nonisolated(unsafe) var localDragThresholdMet: Bool = false
    private nonisolated(unsafe) var activeDragGestureId: UInt64 = 0
    private nonisolated(unsafe) var lastRemoteWheelInjectMonoUs: Int64 = 0

    private nonisolated static let standardModifierMask: UInt64 =
        CGEventFlags.maskControl.rawValue
        | CGEventFlags.maskAlternate.rawValue
        | CGEventFlags.maskShift.rawValue
        | CGEventFlags.maskCommand.rawValue

    // 本机光标捕获安全状态（退出/断连/休眠/锁屏/3×Esc 时无条件恢复）
    private nonisolated(unsafe) var isMouseDissociated: Bool = false
    private nonisolated(unsafe) var cursorHideBalanceCount: Int = 0
    private nonisolated(unsafe) var capturedAnchorCenter: CGPoint = CGPoint(x: 640, y: 360)
    private nonisolated(unsafe) var lastSlowTapWarnUptime: TimeInterval = 0
    private nonisolated(unsafe) var cursorDriftGuard = KvmCursorDriftGuard()
    private var lastCursorDriftLogUptime: TimeInterval = 0

    // 受控态（ControlledByPeer）注入状态与零抑制 Warp 事件源
    private nonisolated let injectedEventSource: CGEventSource? = CGEventSource(stateID: .privateState)
    private nonisolated let combinedSessionEventSource: CGEventSource? = CGEventSource(stateID: .combinedSessionState)
    private nonisolated let hidSystemEventSource: CGEventSource? = CGEventSource(stateID: .hidSystemState)
    private nonisolated(unsafe) var cachedNaturalScrolling: Bool = SoftKvmController.queryNaturalScrollingSetting()
    private var defaultsObserver: NSObjectProtocol?
    private var appDidBecomeActiveObserver: NSObjectProtocol?
    private nonisolated(unsafe) var injectedCursorPos: CGPoint = CGPoint(x: 640, y: 360)
    private nonisolated(unsafe) var heldRemoteHidModifiers: Set<UInt16> = []
    private nonisolated(unsafe) var heldRemoteMouseButtons: Set<KvmMouseButton> = []
    private nonisolated(unsafe) var remoteCapsLockOn: Bool = false
    private var lastRemoteClickTimeMs: Int64 = 0
    private var lastRemoteClickPos: CGPoint = .zero
    private var lastRemoteClickButton: KvmMouseButton?
    private var remoteClickCount: Int64 = 0

    init(peerLink: PeerLinkController) {
        self.peerLink = peerLink
        self.peerConnection = peerLink.connection
        self.localHostIdCached = peerLink.localHostId
        self.keepalivePumpBox = OutboundKeepalivePumpBox(connection: peerLink.connection)
        self.isEnabled = Config.softKvmEnabled
        self.toggleHotkey = Config.softKvmToggleHotkey
        self.swapCmdCtrl = true
        self.switchFocusFollow = Config.softKvmSwitchFocusFollow
        let initialScale = peerLink.crossMouseSpeed.scale
        self.crossMouseSpeedScale = initialScale
        self.inboundMouseScaler = KvmRelativeMouseScaler(scale: initialScale)
        self.isAccessibilityTrusted = AXIsProcessTrusted()

        self.cachedIsEnabled = self.isEnabled
        self.cachedToggleHotkey = self.toggleHotkey
        self.cachedSwapCmdCtrl = self.swapCmdCtrl
        self.cachedAccessibilityTrusted = self.isAccessibilityTrusted
        self.cachedPeerHostId = peerLink.peerTopology?.hostId ?? peerLink.pairedPeer?.peerHostId ?? ""
        self.cachedPeerOsTag = PeerWireConstants.normalizeOsTag(peerLink.peerTopology?.os ?? peerLink.pairedPeer?.peerOs) ?? "windows"
        self.cachedPeerIsConnected = peerLink.isConnected
        self.cachedPeerSupportsRawUnscaledMouseDelta = peerLink.isPeerRawUnscaledMouseDeltaSupported

        let resolvedBackend = KvmEngineBackend.resolve()
        if resolvedBackend == .rustCoreV3,
           let bridge = RustSynergyBridge(
               hostId: peerLink.localHostId,
               hostName: Host.current().localizedName ?? "MiDisplay-Mac",
               osTag: "macos",
               engineV3Enabled: true
           ) {
            self.rustSynergyBridge = bridge
            self.kvmEngineBackend = .rustCoreV3
        } else {
            self.rustSynergyBridge = nil
            self.kvmEngineBackend = .legacy
            if resolvedBackend == .rustCoreV3 {
                AppLogger.shared.warning("RustSynergyBridge 初始化失败，自动回退至 legacy 后端", category: .peer)
            }
        }
        self.cachedKvmEngineBackend = self.kvmEngineBackend
        self.cachedRustSynergyBridge = self.rustSynergyBridge

        injectedEventSource?.localEventsSuppressionInterval = 0
        combinedSessionEventSource?.localEventsSuppressionInterval = 0
        hidSystemEventSource?.localEventsSuppressionInterval = 0
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        defaultsObserver = NotificationCenter.default.addObserver(
            forName: UserDefaults.didChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshNaturalScrolling()
            }
        }
        if let localTopo = peerLink.localTopology {
            lastKnownActiveLocalDisplayKeys = Set(localTopo.displays.filter(\.isActive).map(\.displayKey))
            hasInitializedLocalDisplayKeys = true
        }
        self.keepalivePumpBox.onSlowSendBlockingHint = { [weak self] in
            Task { @MainActor [weak self] in
                self?.drainAndFeedSendDurationSamples()
            }
        }
        peerLink.onLinkDiagnosticsUpdated = { [weak self] report in
            self?.handleLinkDiagnosticsUpdated(report)
        }
        handleLinkDiagnosticsUpdated(peerLink.linkDiagnostics)
        wirePeerControlHandlers()
        wirePeerLinkObservers()
        wireSystemLifecycleObservers()
        wireDragMonitorCallbacks()
        wireRustSynergyBridgeCallbacks()
        if let frontApp = NSWorkspace.shared.frontmostApplication,
           frontApp.processIdentifier != ProcessInfo.processInfo.processIdentifier {
            cachedFrontmostAppIdentity = SourceDragAppIdentity(
                pid: frontApp.processIdentifier,
                bundleId: frontApp.bundleIdentifier
            )
        }
        refreshCachedDisplayRects()
        refreshCachedKvmContext()
        probeSecureEventInputBoundaryAsync()
        reconcileEventTap()
        startPermissionRefreshTimer()
        evaluateAutoPoolIfNeeded(trigger: "init")
    }

    // MARK: - Phase 3 RustSynergyBridge 薄壳集成（保留完整 .legacy 回退）

    /// 运行时灰度切换 `KvmEngineV3` 后端（支持 AB 对比与一键回退 `.legacy`）。
    func setKvmEngineV3Enabled(_ enabled: Bool) {
        let previousBackend = kvmEngineBackend
        Config.kvmEngineV3Enabled = enabled
        if enabled {
            if rustSynergyBridge == nil,
               let bridge = RustSynergyBridge(
                   hostId: peerLink.localHostId,
                   hostName: Host.current().localizedName ?? "MiDisplay-Mac",
                   osTag: "macos",
                   engineV3Enabled: true
               ) {
                rustSynergyBridge = bridge
                wireRustSynergyBridgeCallbacks()
            }
            if let bridge = rustSynergyBridge, bridge.setEngineV3Enabled(true) {
                kvmEngineBackend = .rustCoreV3
                syncPeerRegistrationToRustBridge(connected: peerLink.isConnected)
                syncPoolAndFocusToRustBridge(force: true)
                probeSecureEventInputBoundaryAsync(forceNotify: true)
            } else {
                kvmEngineBackend = .legacy
            }
        } else {
            rustSynergyBridge?.setEngineV3Enabled(false)
            kvmEngineBackend = .legacy
        }
        if kvmEngineBackend != previousBackend {
            onSynergyBridgeChanged?(kvmEngineBackend == .rustCoreV3 ? rustSynergyBridge : nil)
        }
        AppLogger.shared.info("Soft KVM / DisplaySync 引擎后端已切换为 \(kvmEngineBackend.rawValue)", category: .peer)
    }

    private func wireRustSynergyBridgeCallbacks() {
        rustSynergyBridge?.onInjectReady = { [weak self] in
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.drainRustInjectBatch()
                }
            }
        }
    }

    private func syncPeerRegistrationToRustBridge(connected: Bool) {
        guard kvmEngineBackend == .rustCoreV3, let bridge = rustSynergyBridge else { return }
        if connected {
            let pId = peerHostId
            guard !pId.isEmpty else { return }
            if lastRegisteredRustPeerHostId != pId {
                if let prev = lastRegisteredRustPeerHostId {
                    bridge.unregisterPeer(hostId: prev)
                }
                bridge.registerPeer(hostId: pId, osKind: KvmHostOsKind.from(osTag: peerOsTag))
                lastRegisteredRustPeerHostId = pId
            }
        } else if let prev = lastRegisteredRustPeerHostId {
            bridge.unregisterPeer(hostId: prev)
            lastRegisteredRustPeerHostId = nil
        }
    }

    private func syncPoolAndFocusToRustBridge(force: Bool = false) {
        guard kvmEngineBackend == .rustCoreV3, let bridge = rustSynergyBridge else { return }
        let mode = stateMachine.ledger.poolMode.rawValue
        if force || mode != lastSyncedRustPoolMode {
            if bridge.setPoolMode(mode) {
                lastSyncedRustPoolMode = mode
            }
        }
        let focus = stateMachine.ledger.activeFocusHostId.isEmpty ? localHostId : stateMachine.ledger.activeFocusHostId
        if force || focus != lastSyncedRustFocusHostId {
            if bridge.focusHost(focus) {
                lastSyncedRustFocusHostId = focus
            }
        }
    }

    @inline(__always)
    private func recordMainThreadPhase(_ phase: StaticString) {
        withTapStateLock {
            lastMainThreadPhase = phase
            lastMainThreadPhaseUptimeNs = DispatchTime.now().uptimeNanoseconds
        }
    }

    private func probeSecureEventInputBoundaryAsync(
        forceNotify: Bool = false,
        minIntervalSec: TimeInterval = 0
    ) {
        let now = ProcessInfo.processInfo.systemUptime
        if !forceNotify && minIntervalSec > 0 && (now - lastSecureInputProbeUptime) < minIntervalSec {
            return
        }
        if isSecureInputProbeInFlight {
            if forceNotify {
                pendingSecureInputForceNotify = true
            }
            return
        }
        isSecureInputProbeInFlight = true
        lastSecureInputProbeUptime = now
        let shouldForce = forceNotify || pendingSecureInputForceNotify
        pendingSecureInputForceNotify = false
        secureInputProbeQueue.async { [weak self] in
            let isSecure = IsSecureEventInputEnabled()
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.isSecureInputProbeInFlight = false
                let changed = (isSecure != self.lastSecureEventInputEnabled)
                self.lastSecureEventInputEnabled = isSecure
                if changed {
                    self.refreshCachedKvmContext()
                }
                if self.kvmEngineBackend == .rustCoreV3,
                   let bridge = self.rustSynergyBridge,
                   (shouldForce || changed) {
                    let kind = isSecure ? MdSensitiveBoundaryKind.secureEventInput : MdSensitiveBoundaryKind.cleared
                    let detail = isSecure ? "IsSecureEventInputEnabled=true" : "IsSecureEventInputEnabled=false"
                    bridge.notifySensitiveBoundary(
                        kind: kind,
                        detail: detail,
                        nowMonoUs: PeerClockSync.monotonicNowUs()
                    )
                }
                if self.pendingSecureInputForceNotify {
                    self.pendingSecureInputForceNotify = false
                    self.probeSecureEventInputBoundaryAsync(forceNotify: true)
                }
            }
        }
    }

    private func probeAccessibilityTrustedAsync(
        trigger: String,
        onResult: ((Bool) -> Void)? = nil
    ) {
        _ = trigger
        if let onResult {
            pendingAxTrustProbeCallbacks.append(onResult)
        }
        guard !isAxTrustProbeInFlight else { return }
        isAxTrustProbeInFlight = true
        axTrustProbeQueue.async { [weak self] in
            let trusted = AXIsProcessTrusted()
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.isAxTrustProbeInFlight = false
                if trusted != self.isAccessibilityTrusted {
                    self.isAccessibilityTrusted = trusted
                }
                let callbacks = self.pendingAxTrustProbeCallbacks
                self.pendingAxTrustProbeCallbacks.removeAll(keepingCapacity: true)
                for cb in callbacks {
                    cb(trusted)
                }
            }
        }
    }

    nonisolated private func makeLocalHidEvent(type: CGEventType, event: CGEvent) -> MdLocalHidEvent? {
        let userData = event.getIntegerValueField(.eventSourceUserData)
        let isSelf = (userData == SoftKvmWireConstants.selfInjectedMagicTag)
        let monoUs = PeerClockSync.monotonicNowUs()
        switch type {
        case .flagsChanged:
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            guard let usage = HidKeyMap.hidUsage(for: keyCode),
                  let isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) else {
                return nil
            }
            return MdLocalHidEvent(
                kind: isDown ? MdLocalHidKind.keyDown : MdLocalHidKind.keyUp,
                actor_kind: 0,
                hid_usage: usage,
                x: 0, y: 0, dx: 0, dy: 0,
                flags: isSelf ? MdLocalHidFlag.selfInjectedMagic : 0,
                host_mono_us: monoUs
            )
        case .keyDown, .keyUp:
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            guard let usage = HidKeyMap.hidUsage(for: keyCode) else { return nil }
            let isRepeat = (type == .keyDown) && (event.getIntegerValueField(.keyboardEventAutorepeat) != 0)
            var flags: UInt32 = isSelf ? MdLocalHidFlag.selfInjectedMagic : 0
            if !isSelf && isRepeat {
                flags |= MdLocalHidFlag.keyRepeat
            }
            return MdLocalHidEvent(
                kind: type == .keyDown ? MdLocalHidKind.keyDown : MdLocalHidKind.keyUp,
                actor_kind: 0,
                hid_usage: usage,
                x: 0, y: 0, dx: 0, dy: 0,
                flags: flags,
                host_mono_us: monoUs
            )
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let loc = event.location
            let dx = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaX))
            let dy = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaY))
            return MdLocalHidEvent(
                kind: MdLocalHidKind.mouseMoveRel,
                actor_kind: 0,
                hid_usage: 0,
                x: Int32(loc.x.rounded()),
                y: Int32(loc.y.rounded()),
                dx: dx,
                dy: dy,
                flags: isSelf ? MdLocalHidFlag.selfInjectedMagic : 0,
                host_mono_us: monoUs
            )
        case .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp, .otherMouseDown, .otherMouseUp:
            let btn: UInt16
            let isDown: Int32
            switch type {
            case .leftMouseDown: btn = 1; isDown = 1
            case .leftMouseUp: btn = 1; isDown = 0
            case .rightMouseDown: btn = 2; isDown = 1
            case .rightMouseUp: btn = 2; isDown = 0
            default:
                let num = event.getIntegerValueField(.mouseEventButtonNumber)
                btn = (num == 3) ? 4 : ((num == 4) ? 5 : 3)
                isDown = (type == .otherMouseDown) ? 1 : 0
            }
            return MdLocalHidEvent(
                kind: MdLocalHidKind.mouseButton,
                actor_kind: 0,
                hid_usage: btn,
                x: isDown, y: 0, dx: 0, dy: 0,
                flags: isSelf ? MdLocalHidFlag.selfInjectedMagic : 0,
                host_mono_us: monoUs
            )
        case .scrollWheel:
            let isContinuous = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
            let dxField: CGEventField = isContinuous ? .scrollWheelEventPointDeltaAxis2 : .scrollWheelEventDeltaAxis2
            let dyField: CGEventField = isContinuous ? .scrollWheelEventPointDeltaAxis1 : .scrollWheelEventDeltaAxis1
            let dx = Int32(clamping: event.getIntegerValueField(dxField))
            let dy = Int32(clamping: event.getIntegerValueField(dyField))
            var flags: UInt32 = isSelf ? MdLocalHidFlag.selfInjectedMagic : 0
            if !isSelf && isContinuous {
                flags |= MdLocalHidFlag.touchpadSmooth
            }
            return MdLocalHidEvent(
                kind: MdLocalHidKind.wheel,
                actor_kind: 0,
                hid_usage: 0,
                x: dx, y: dy, dx: 0, dy: 0,
                flags: flags,
                host_mono_us: monoUs
            )
        default:
            return nil
        }
    }

    private func postSyntheticHidEvent(_ event: CGEvent) {
        let nowMs = currentStateMachineNowMs()
        if nowMs > lastSyntheticHidPostNowMs {
            lastSyntheticHidPostNowMs = nowMs
        }
        event.post(tap: .cghidEventTap)
    }

    /// 专用合成滚轮投递入口：投递至 `.cghidEventTap`（保留 `cg.location = injectedCursorPos` 与 `0x4D494453` magic tag，
    /// 本应用顶层直接短路放行），确保 WindowServer 完整执行 HID 阶段目标窗口命中标注，并自然兼容 Mos 4.4.1 等挂在
    /// `.cgAnnotatedSessionEventTap` 后回投 `.cghidEventTap` 的平滑滚轮工具（其 `sourceUnixPid != 0` 重投帧由策略免租约放行）。
    private func postSyntheticScrollWheelEvent(_ event: CGEvent) {
        withTapStateLock { lastRemoteWheelInjectMonoUs = PeerClockSync.monotonicNowUs() }
        postSyntheticHidEvent(event)
    }

    // 本机鼠标在 HID 阶段已经带有系统方向，跨屏滚轮也已完成线协议换算。
    // 仅在本机为焦点且通过双鼠仲裁后执行，避免对发往 Windows 的事件重复处理。
    nonisolated private func handleLocalWheelLocked(_ event: CGEvent) -> Unmanaged<CGEvent>? {
        guard !isCalibrationSessionActive, !cachedIsRecordingCustomTrigger,
              let frame = wheelOptions.prepareLocalScroll(event) else {
            if wheelPlaybackTimer != nil && event.getIntegerValueField(.eventSourceUnixProcessID) == 0 {
                cancelWheelPlaybackLocked()
            }
            return Unmanaged.passUnretained(event)
        }
        guard let first = prepareWheelFrameLocked(frame),
              let replacement = first.makeEvent(source: injectedEventSource) else {
            cancelWheelPlaybackLocked()
            return Unmanaged.passUnretained(event)
        }
        // 直接替换当前事件，保留它与相邻点击的顺序。系统负责释放替换事件。
        return Unmanaged.passRetained(replacement)
    }

    nonisolated private func prepareWheelFrameLocked(_ frame: KvmWheelFrame) -> KvmWheelFrame? {
        guard !isCalibrationSessionActive, !cachedIsRecordingCustomTrigger, eventTap != nil else {
            cancelWheelPlaybackLocked()
            return frame
        }
        let first = wheelPlayback.push(frame, options: wheelOptions, nowUs: PeerClockSync.monotonicNowUs())
        if !wheelPlayback.hasPending {
            cancelWheelPlaybackLocked()
        } else if wheelPlaybackTimer == nil {
            let timer = DispatchSource.makeTimerSource(queue: .main)
            timer.setEventHandler { [weak self] in
                MainActor.assumeIsolated { self?.tickWheelPlayback() }
            }
            let period = DispatchTimeInterval.microseconds(8_333)
            timer.schedule(deadline: .now() + period, repeating: period, leeway: .microseconds(500))
            wheelPlaybackTimer = timer
            timer.resume()
        }
        return first
    }

    private func tickWheelPlayback() {
        let frame: KvmWheelFrame? = withTapStateLock {
            guard wheelPlaybackTimer != nil, eventTap != nil, !stateMachine.state.isPooledRemoteFocus,
                  !isCalibrationSessionActive, !cachedIsRecordingCustomTrigger else {
                cancelWheelPlaybackLocked()
                return nil
            }
            let step = wheelPlayback.tick(nowUs: PeerClockSync.monotonicNowUs())
            if !wheelPlayback.hasPending { cancelWheelPlaybackLocked() }
            return step
        }
        guard let frame, let cg = frame.makeEvent(source: injectedEventSource) else { return }
        if frame.remote {
            postSyntheticScrollWheelEvent(cg)
        } else {
            postSyntheticHidEvent(cg)
        }
    }

    nonisolated private func cancelWheelPlaybackLocked() {
        wheelPlaybackTimer?.cancel()
        wheelPlaybackTimer = nil
        wheelPlayback.reset()
    }

    private func drainRustInjectBatch() {
        guard kvmEngineBackend == .rustCoreV3, let bridge = rustSynergyBridge else { return }
        let batch = bridge.popInjectBatch(maxCount: 128)
        guard !batch.isEmpty else { return }
        let aiActorKind = UInt8(MD_ACTOR_AI_AGENT.rawValue)
        for ev in batch {
            // Legacy Swift 仍托管人类 KVM 路由与 KeyUp sweep；此处仅注入 AI Agent 事件/清理，防止退回 Locked 时双重 KeyUp
            guard ev.actor_kind == aiActorKind else { continue }
            switch ev.kind {
            case MdInjectKind.keyHid:
                let isDown = (ev.param1 != 0)
                if !isDown {
                    postKeyUpEvents(for: [ev.hid_usage], clearAllTrackers: false)
                } else if let keyCode = HidKeyMap.cgKeyCode(for: ev.hid_usage),
                          let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: true) {
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    postSyntheticHidEvent(cg)
                }
            case MdInjectKind.keyUpSweep:
                executeLocalKeyUpSweep(keys: [], buttons: [])
            case MdInjectKind.moveRel:
                let nextPos = clampToActiveLocalDisplays(CGPoint(
                    x: injectedCursorPos.x + CGFloat(ev.param1),
                    y: injectedCursorPos.y + CGFloat(ev.param2)
                ))
                injectedCursorPos = nextPos
                lastLocalCursorPoint = nextPos
                if let cg = CGEvent(
                    mouseEventSource: injectedEventSource,
                    mouseType: .mouseMoved,
                    mouseCursorPosition: nextPos,
                    mouseButton: .left
                ) {
                    cg.setIntegerValueField(.mouseEventDeltaX, value: Int64(ev.param1))
                    cg.setIntegerValueField(.mouseEventDeltaY, value: Int64(ev.param2))
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    postSyntheticHidEvent(cg)
                }
            case MdInjectKind.moveAbsWarp:
                let target = clampToActiveLocalDisplays(CGPoint(x: CGFloat(ev.param1), y: CGFloat(ev.param2)))
                injectedCursorPos = target
                lastLocalCursorPoint = target
                MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                CGWarpMouseCursorPosition(target)
            case MdInjectKind.mouseButton:
                guard let button = KvmMouseButton(rawValue: ev.hid_usage) else { continue }
                let isDown = (ev.param1 != 0)
                let evType: CGEventType
                switch button {
                case .left: evType = isDown ? .leftMouseDown : .leftMouseUp
                case .right: evType = isDown ? .rightMouseDown : .rightMouseUp
                case .middle, .back, .forward: evType = isDown ? .otherMouseDown : .otherMouseUp
                }
                if let cg = CGEvent(
                    mouseEventSource: injectedEventSource,
                    mouseType: evType,
                    mouseCursorPosition: injectedCursorPos,
                    mouseButton: button.cgMouseButton
                ) {
                    cg.setIntegerValueField(.mouseEventButtonNumber, value: button.cgButtonNumber)
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    postSyntheticHidEvent(cg)
                }
            case MdInjectKind.wheel:
                let isSmooth = (ev.flags & MdLocalHidFlag.touchpadSmooth) != 0
                if let cg = CGEvent(
                    scrollWheelEvent2Source: injectedEventSource,
                    units: isSmooth ? .pixel : .line,
                    wheelCount: 2,
                    wheel1: ev.param2,
                    wheel2: ev.param1,
                    wheel3: 0
                ) {
                    cg.location = injectedCursorPos
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    postSyntheticScrollWheelEvent(cg)
                }
            default:
                break
            }
        }
    }

    private func wireDragMonitorCallbacks() {
        dragMonitor.onOverlayCandidateChanged = { [weak self] candidate in
            guard let self, !self.isCalibrationSessionActive else { return }

            // C1 正向 Mac -> Win 快跨补升：若 `.drag` 探测完成时主控已刚跨入 CrossedToPeer，
            // 且尚未激活 deferredDragSM、物理左键与触发快捷键仍按住且手势匹配，则立即补发 0x2B(enter) 并切换菜单栏安全停泊。
            if let candidate,
               candidate.isTransferableFileDrag,
               case .crossedToPeer(let activeSessionId) = self.stateMachine.state,
               !self.deferredDragSM.hasActiveSession,
               !self.reverseInboundDragSM.isActive,
               self.mouseLeftPassedToLocalOs,
               self.localDragThresholdMet,
               self.stateMachine.isLocalCrossingChannelOpen,
               candidate.gestureId == self.activeDragGestureId,
               let token = self.dragTokenAuthorizer?(candidate),
               !token.isEmpty {
                let dragOrigin = self.localDragOriginCGPoint ?? self.localDragStartPoint
                let safePark = self.resolveSafeMenuBarParkingPoint(
                    dragOriginPoint: dragOrigin,
                    fallbackPoint: self.capturedAnchorCenter
                )
                self.activeSourceDragOwner = self.resolveSourceDragAppIdentity(
                    at: dragOrigin ?? self.capturedAnchorCenter
                )
                self.warpCrossedCursorSafely(to: safePark, from: self.lastObservedCrossedCursorLocation)
                let dragId = "drag-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
                let dragEffects = self.deferredDragSM.beginOutboundDrag(
                    dragId: dragId,
                    kvmSessionId: activeSessionId,
                    gestureId: candidate.gestureId,
                    originHostId: self.peerLink.localHostId,
                    token: token,
                    candidate: candidate
                )
                if !dragEffects.isEmpty {
                    self.executeOutboundDragEffects(dragEffects, fromEventTap: false)
                }
                AppLogger.shared.info(
                    "跨设备文件拖拽快跨补升成功: dragId=\(dragId), session=#\(activeSessionId), items=\(candidate.itemCount)",
                    category: .peer
                )
                return
            }

            let overlayState: CursorPortalOverlayController.DragOverlayState
            if let candidate {
                if candidate.isUnsupportedPromise {
                    overlayState = .unsupportedPromise
                } else if candidate.isTransferableFileDrag {
                    overlayState = .fileDrag(iconKind: candidate.iconKind, itemCount: candidate.itemCount)
                } else {
                    overlayState = .none
                }
            } else {
                overlayState = .none
            }
            let pt: CGPoint
            if self.isPeerLeaseHoldingLocalCursor || self.stateMachine.state.isControlledByPeer {
                pt = self.injectedCursorPos
            } else {
                pt = self.lastLocalCursorPoint != .zero ? self.lastLocalCursorPoint : self.currentCursorCGPoint()
            }
            self.overlay.setLocalDragOverlay(overlayState, cursorCGPoint: pt)
            self.withTapStateLock { self.cachedOverlayHasActiveDragBadge = self.overlay.hasActiveDragBadge }
        }
    }

    /// 供 `ClipboardSyncController` 收到 `0x2B DragSessionSync` 时驱动目标端拖拽浮标显隐。
    func setInboundRemoteDragOverlay(_ state: CursorPortalOverlayController.DragOverlayState) {
        guard !isCalibrationSessionActive else {
            overlay.clearRemoteDragOverlay()
            withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            return
        }
        let pt = currentDropTargetCGPoint
        switch state {
        case .fileDrag(let iconKind, let itemCount):
            isInboundRemoteFileDragActive = true
            controlledDragStartPoint = nil
            controlledDragOriginCGPoint = nil
            controlledDragThresholdMet = false
            controlledDragGestureId = 0
            dragMonitor.cancelActiveGesture()
            overlay.showRemoteDragOverlay(iconKind: iconKind, itemCount: itemCount, cursorCGPoint: pt)
            withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
        case .none, .unsupportedPromise:
            let wasActive = isInboundRemoteFileDragActive
            overlay.clearRemoteDragOverlay(cursorCGPoint: pt)
            withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            if wasActive {
                finishInboundRemoteFileDragSession(reason: "overlay_cleared")
            }
        }
    }

    /// 跨设备入站文件拖拽以 0x2C(drop) / 0x2B(cancel) / 浮标清理终结时，释放由 0x30 继承的左键与 MotionLease 掩码，
    /// 并严格禁止在未向 macOS 注入过 `.leftMouseDown` 时补发孤立合成 `leftMouseUp`（防止落点误点击）。
    func finishInboundRemoteFileDragSession(reason: String) {
        let hadInboundActive = isInboundRemoteFileDragActive
        let hadInheritedLeftOnly = heldRemoteMouseButtons.contains(.left) && !remoteLeftMouseDownInjectedToOs
        guard hadInboundActive
            || hadInheritedLeftOnly
            || (reason == "drag_drop_commit" && heldRemoteMouseButtons.contains(.left)) else {
            return
        }
        isInboundRemoteFileDragActive = false
        let removedLeft = heldRemoteMouseButtons.remove(.left) != nil
        motionLease.releaseHeldButtonsMask(0x01, nowMonoUs: PeerClockSync.monotonicNowUs())
        stateMachine.clearHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: currentStateMachineNowMs())
        controlledDragStartPoint = nil
        controlledDragOriginCGPoint = nil
        controlledDragThresholdMet = false
        controlledDragGestureId = 0
        resumedReverseSourceCandidate = nil
        stateMachine.resetLocalDragSeamHysteresis()
        dragMonitor.cancelActiveGesture()

        if remoteLeftMouseDownInjectedToOs {
            remoteLeftMouseDownInjectedToOs = false
            let safePark = resolveSafeMenuBarParkingPoint(
                dragOriginPoint: injectedCursorPos,
                fallbackPoint: injectedCursorPos
            )
            postSafeCancelSyntheticLeftUp(at: safePark)
        } else if hadInboundActive || removedLeft {
            // 标准 0x30 继承左键跨入场景：macOS 从未收到过 .leftMouseDown，严禁补发孤立 leftMouseUp，仅投递零增量 .mouseMoved 刷新悬停态
            if let cg = CGEvent(
                mouseEventSource: injectedEventSource,
                mouseType: .mouseMoved,
                mouseCursorPosition: injectedCursorPos,
                mouseButton: .left
            ) {
                cg.setIntegerValueField(.mouseEventDeltaX, value: 0)
                cg.setIntegerValueField(.mouseEventDeltaY, value: 0)
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: perSourceKeys.unionHeldModifiers(),
                    capsLockOn: remoteCapsLockOn
                )
                postSyntheticHidEvent(cg)
            }
        }
        AppLogger.shared.info(
            "入站跨设备文件拖拽已收尾清理(reason=\(reason), hadActive=\(hadInboundActive), clearedLeft=\(removedLeft), leaseButtonsMask=0x\(String(format: "%02X", motionLease.holderButtonsMask)))",
            category: .peer
        )
    }

    /// 供 `ClipboardSyncController` 路由反向跨设备拖拽入站与控制动作（`enter` / `cancel` / `resume_source` / `commit_source_cancel`）。
    func handleIncomingReverseDragSync(_ payload: DragSessionSyncPayload) {
        guard !isCalibrationSessionActive else { return }
        let nowMs = currentStateMachineNowMs()

        switch payload.action {
        case DragSessionSyncPayload.actionEnter:
            if case .crossedToPeer(let currentSessionId) = stateMachine.state {
                let staged = reverseInboundDragSM.stagePending(
                    payload,
                    expectedSessionId: currentSessionId,
                    nowMs: nowMs
                )
                if staged {
                    AppLogger.shared.info(
                        "反向跨设备文件拖拽入站已暂存: dragId=\(payload.dragId), session=#\(payload.kvmSessionId), icon=\(payload.iconKind.rawValue), items=\(max(payload.itemCount, payload.items.count))",
                        category: .peer
                    )
                    reconcileActiveSessionTimers()
                } else {
                    AppLogger.shared.warning(
                        "忽略无效或会话不匹配的反向拖拽入站: dragId=\(payload.dragId), payloadSession=#\(payload.kvmSessionId), activeSession=#\(currentSessionId)",
                        category: .peer
                    )
                }
            } else if isLocalPhysicalLeftHeldFromRemoteSession,
                      (stateMachine.state.isPooledLocalFocus || stateMachine.state == .locked) {
                // 对称兜底（SYMMETRIC_KVM_SPEC §6.1.1）：若 0x2B(enter) 晚于 0x30/0x31 到达且在 500ms 窗口内，按物理左键与跨屏通道状态激活或回发取消
                let effects = reverseInboundDragSM.activateLateIfEligible(
                    payload,
                    recentLeftSessionId: lastCrossLeaveSessionId,
                    recentCrossLeaveAtMs: lastCrossLeaveAtMs,
                    nowMs: nowMs,
                    triggerStillHeld: stateMachine.state.isPooledLocalFocus && stateMachine.isLocalCrossingChannelOpen,
                    physicalLeftDown: localHeldMouseButtons.contains(.left) || physicalLeftHeldInRemoteSession,
                    localHostId: peerLink.localHostId
                )
                if !effects.isEmpty {
                    executeReverseInboundDragEffects(effects, dropPoint: currentDropTargetCGPoint, fromEventTap: false)
                } else {
                    AppLogger.shared.warning(
                        "忽略非活跃态/超时跨设备拖拽入站（防幽灵浮标）: dragId=\(payload.dragId), state=\(stateMachine.state.logLabel)",
                        category: .peer
                    )
                }
            } else {
                AppLogger.shared.warning(
                    "忽略当前状态下非法跨设备拖拽入站（防幽灵浮标）: dragId=\(payload.dragId), state=\(stateMachine.state.logLabel)",
                    category: .peer
                )
            }

        case DragSessionSyncPayload.actionCancel:
            let revEffects = reverseInboundDragSM.handleRemoteCancel(
                payload,
                physicalLeftDown: localHeldMouseButtons.contains(.left)
            )
            if !revEffects.isEmpty {
                executeReverseInboundDragEffects(revEffects, dropPoint: currentDropTargetCGPoint, fromEventTap: false)
                AppLogger.shared.info(
                    "主控反向入站拖拽已由对端取消: dragId=\(payload.dragId)",
                    category: .peer
                )
            }
            let srcEffects = suspendedReverseSourceDragSM.handleCancel(dragId: payload.dragId)
            if !srcEffects.isEmpty {
                executeSuspendedReverseSourceDragEffects(srcEffects, fromEventTap: false)
                AppLogger.shared.info(
                    "受控端挂起反向拖拽收到 Path B/取消: dragId=\(payload.dragId)",
                    category: .peer
                )
            }

        case DragSessionSyncPayload.actionResumeSource:
            let srcEffects = suspendedReverseSourceDragSM.handleResumeSource(dragId: payload.dragId, nowMs: nowMs)
            if !srcEffects.isEmpty {
                executeSuspendedReverseSourceDragEffects(srcEffects, fromEventTap: false)
                AppLogger.shared.info(
                    "受控端挂起反向拖拽收到 Path A resume_source，已吊销令牌等待 0x30 恢复: dragId=\(payload.dragId)",
                    category: .peer
                )
            }

        case DragSessionSyncPayload.actionCommitSourceCancel:
            let srcEffects = suspendedReverseSourceDragSM.handleCommitSourceCancel(dragId: payload.dragId)
            if !srcEffects.isEmpty {
                executeSuspendedReverseSourceDragEffects(srcEffects, fromEventTap: false)
                AppLogger.shared.info(
                    "受控端挂起反向拖拽收到 Path C commit_source_cancel，安全结束源端拖拽并保留令牌: dragId=\(payload.dragId)",
                    category: .peer
                )
            }

        default:
            break
        }
    }

    deinit {
        rustSynergyBridge?.onInjectReady = nil
        rustSynergyBridge?.ddcExecute = nil
        rustSynergyBridge?.shutdown()
        cursorReassertWorkItem?.cancel()
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        calibrationAbortReevalWorkItem?.cancel()
        statusNoticeClearWorkItem?.cancel()
        let threadToStop: EventTapRunLoopThread? = withTapStateLock {
            cancelWheelPlaybackLocked()
            if let source = runLoopSource {
                eventTapThread?.removeSource(source)
                runLoopSource = nil
            }
            if let tap = eventTap {
                CGEvent.tapEnable(tap: tap, enable: false)
                CFMachPortInvalidate(tap)
                eventTap = nil
            }
            currentTapMode = .none
            currentTapLocationLabel = "none"
            let t = eventTapThread
            eventTapThread = nil
            return t
        }
        threadToStop?.stop(waitForExit: true)
        if let obs = defaultsObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        if let obs = appDidBecomeActiveObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        if let obs = screenParametersObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        for obs in workspaceObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        for obs in distributedObservers {
            DistributedNotificationCenter.default().removeObserver(obs)
        }
        // 绝对防御：析构时确保本机鼠标绝不处于解耦或隐藏状态
        CGAssociateMouseAndMouseCursorPosition(1)
        if calibrationDragCursorHidden {
            CGDisplayShowCursor(CGMainDisplayID())
            calibrationDragCursorHidden = false
        }
        while cursorHideBalanceCount > 0 {
            CGDisplayShowCursor(CGMainDisplayID())
            cursorHideBalanceCount -= 1
        }
    }

    // MARK: - 生命周期与权限

    /// 供 GPUI / UI 设置跨屏鼠标相对速度倍率（`25...200` 对应 `0.25x...2.00x`），
    /// 经 `PeerLinkController` 按 §5.2.1 校验能力与 LWW 版本后走 `0x10 TopologyHello` 同步并落盘。
    func setCrossMouseSpeedPercentFromUI(_ percent: Int) -> Bool {
        peerLink.updateCrossMouseSpeedFromUI(percent: percent, kvmCrossingActive: isCrossingActive)
    }

    private func applyCrossMouseSpeed(_ speed: CrossMouseSpeed) {
        let scale = KvmRelativeMouseScaler.clampScale(speed.scale)
        if abs(crossMouseSpeedScale - scale) >= 1e-6 {
            crossMouseSpeedScale = scale
        }
        withTapStateLock {
            inboundMouseScaler.setScale(scale)
        }
    }

    /// 刷新供独立 EventTap 线程无锁读取的主线程元数据镜像（PeerId / OS / Context / BrightnessPassThrough）。
    private func refreshCachedKvmContext() {
        let ctx = buildContext()
        let pId = peerHostId
        let pOs = peerOsTag
        let connected = peerLink.isConnected
        // Resolve even an empty result once, outside the tap lock. Neither
        // physical moves nor injected mouse batches should rebuild topology.
        let seams = connected ? SoftKvmStateMachine.resolveActiveSeams(context: ctx) : []
        let peerSupportsRaw = peerLink.isPeerRawUnscaledMouseDeltaSupported
        let passBrightness = shouldPassThroughCrossedBrightnessFunctionKeys()
        let directAppKit = calibrationController?.usesDirectAppKitCapture ?? false
        let localEpoch = PeerLayoutEngine.currentEpochMs()
        let canonicalEpoch = peerLink.canonicalNowMs()
        let epochOffset = canonicalEpoch - localEpoch
        withTapStateLock {
            cachedKvmContext = ctx
            if previewSeams != seams {
                previewSeams = seams
                glowLanding = nil
                lastDispatchedGlowAlphaBucket = -1
                edgeGlowDispatchGeneration &+= 1
            }
            cachedPeerHostId = pId
            cachedPeerOsTag = pOs
            cachedPeerIsConnected = connected
            cachedPeerSupportsRawUnscaledMouseDelta = peerSupportsRaw
            cachedPassThroughCrossedBrightnessKeys = passBrightness
            cachedCalibrationUsesDirectAppKit = directAppKit
            cachedCanonicalEpochOffsetMs = epochOffset
        }
    }

    /// 供菜单栏/界面主动切换对称 Toggle 跨屏合体模式（Locked ↔ PooledOpen）。
    func toggleCrossingModeFromUI() {
        guard !isCalibrationSessionActive, !isRecordingCustomTrigger else { return }
        let nowMs = currentStateMachineNowMs()
        let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPoint()
        executeToggleCrossingMode(cursor: cursor, nowMs: nowMs, fromEventTap: false)
    }

    /// 供菜单栏锁屏胶囊与跨屏主快捷键（方案 A）对称切换共享光标锁屏（`PooledOpen ↔ PooledCursorLocked`）。
    func toggleCursorLock() {
        guard !isCalibrationSessionActive, !isRecordingCustomTrigger, stateMachine.state.isPooled else { return }
        executeToggleCursorLock(nowMs: currentStateMachineNowMs(), fromEventTap: false)
    }

    /// 供界面/紧急路径显式退出跨屏并恢复独立光标控制。
    func reclaimCursorFromUI() {
        guard !isCalibrationSessionActive else { return }
        let nowMs = currentStateMachineNowMs()
        abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
        abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
        abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
        let epochNowMs = currentCanonicalEpochNowMs()
        let effects = withTapStateLock {
            stateMachine.performEmergencyReclaim(
                nowMs: nowMs,
                reason: "manual_reclaim",
                epochNowMs: epochNowMs
            )
        }
        applyEffects(effects, fromEventTap: false)
    }

    /// 供 `AppState` 的 `LocalSeamWarpEngine` 查询：在 `.pooledLocalFocus` 自由穿越态下仅当光标命中跨机共享边时返回 `true` 让位，
    /// 其余本机双屏接缝保持正常重映射。
    func isCursorHittingCrossDeviceSeam(_ cursor: CGPoint) -> Bool {
        guard (stateMachine.state.isPooledLocalFocus && stateMachine.isLocalCrossingChannelOpen)
            || isCalibrationSessionActive else {
            return false
        }
        let seams = cachedActiveSeams.isEmpty
            ? SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
            : cachedActiveSeams
        guard !seams.isEmpty else { return false }
        let tolerance = SoftKvmWireConstants.edgeHitTolerancePt + 2.0
        for seam in seams {
            let inward = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: cursor,
                display: seam.localDisplay,
                edge: seam.localEdge
            )
            guard inward >= -tolerance && inward <= tolerance else { continue }
            let parallelCoord: Double = seam.localEdge.isVerticalBoundary ? Double(cursor.y) : Double(cursor.x)
            let pMin = min(seam.localSeamStartPt, seam.localSeamEndPt) - 2.0
            let pMax = max(seam.localSeamStartPt, seam.localSeamEndPt) + 2.0
            if parallelCoord >= pMin && parallelCoord <= pMax {
                return true
            }
        }
        return false
    }

    /// 执行对称 Cursor Lock 切换（`PooledOpen ↔ PooledCursorLocked`）。
    private func executeToggleCursorLock(nowMs: Int64, fromEventTap: Bool) {
        let ctx = buildContext()
        let epochNowMs = currentCanonicalEpochNowMs()
        let effects: [SoftKvmEffect] = withTapStateLock {
            let wasCrossed = stateMachine.state.isCrossedToPeer
            let wasSessionId = stateMachine.activeSessionId
            var fxs = stateMachine.toggleCursorLock(
                context: ctx,
                nowMs: nowMs,
                epochNowMs: epochNowMs
            )
            if wasCrossed, let sid = wasSessionId {
                forwardedRemoteKeyCodes.removeAll()
                fxs.insert(
                    .sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "cursor_lock_sweep")),
                    at: 0
                )
            }
            return fxs
        }
        if !effects.isEmpty {
            applyEffects(effects, fromEventTap: fromEventTap)
        }
    }

    /// 执行跨屏主快捷键（方案 A）：
    /// - 已在池中（`PooledOpen` 或 `PooledCursorLocked`，无论本机或远端焦点）：直接切换锁屏（`PooledOpen ↔ PooledCursorLocked`），
    ///   绝不释放焦点回物理鼠标机，也不恢复 `preParkCursorPt`；
    /// - 未入池（`.locked` / `.blockedNoPeerDisplay`，例如 `3×Esc` 紧急收回后）：清除暂停标志并重新进入 `PooledOpen`。
    private func executeToggleCrossingMode(cursor: CGPoint, nowMs: Int64, fromEventTap: Bool) {
        if withTapStateLock({ stateMachine.state.isPooled }) {
            executeToggleCursorLock(nowMs: nowMs, fromEventTap: fromEventTap)
            let snap = withTapStateLock {
                (
                    isLocalFocus: stateMachine.state.isPooledLocalFocus,
                    shouldIntercept: reverseInboundDragSM.shouldInterceptLocalLeftDrag,
                    isArmedLocal: stateMachine.isLocalCrossingChannelOpen,
                    leftPassed: mouseLeftPassedToLocalOs,
                    gestureId: activeDragGestureId,
                    thresholdMet: localDragThresholdMet
                )
            }
            if !isCalibrationSessionActive
                && snap.isLocalFocus
                && !isPeerLeaseHoldingLocalCursor
                && !snap.shouldIntercept {
                dragMonitor.onTriggerArmedChanged(
                    gestureId: snap.leftPassed ? snap.gestureId : nil,
                    isLocalDragThresholdMet: snap.thresholdMet,
                    isTriggerArmed: snap.isArmedLocal
                )
            }
            return
        }

        autoPoolBackoffUntilMs = 0
        calibrationAbortCooldownUntilMs = 0
        let ctx = buildContext()
        let epochNowMs = currentCanonicalEpochNowMs()
        let effects = withTapStateLock {
            stateMachine.toggleCrossingMode(
                context: ctx,
                cursor: cursor,
                nowMs: nowMs,
                epochNowMs: epochNowMs
            )
        }

        if !effects.isEmpty {
            applyEffects(effects, fromEventTap: fromEventTap)
        }

        let snap = withTapStateLock {
            (
                isLocalFocus: stateMachine.state.isPooledLocalFocus,
                shouldIntercept: reverseInboundDragSM.shouldInterceptLocalLeftDrag,
                isArmedLocal: stateMachine.isLocalCrossingChannelOpen,
                leftPassed: mouseLeftPassedToLocalOs,
                gestureId: activeDragGestureId,
                thresholdMet: localDragThresholdMet
            )
        }
        if !isCalibrationSessionActive
            && snap.isLocalFocus
            && !isPeerLeaseHoldingLocalCursor
            && !snap.shouldIntercept {
            dragMonitor.onTriggerArmedChanged(
                gestureId: snap.leftPassed ? snap.gestureId : nil,
                isLocalDragThresholdMet: snap.thresholdMet,
                isTriggerArmed: snap.isArmedLocal
            )
        }
    }

    func readCoreSnapshotPod() -> MdCoreSnapshotPod? {
        rustSynergyBridge?.readSnapshotPod()
    }

    func refreshAccessibilityStatus() {
        recheckAccessibilityStatus(trigger: "manual_refresh")
    }

    private func recheckAccessibilityStatus(trigger: String) {
        let wasTrusted = isAccessibilityTrusted
        probeAccessibilityTrustedAsync(trigger: trigger) { [weak self] trusted in
            guard let self else { return }
            let newlyTrusted = trusted && !wasTrusted
            self.reconcilePermissionRefreshTimer()
            self.reconcileEventTap()
            if trusted && (newlyTrusted || self.desiredTapMode != self.currentTapMode) {
                self.evaluateAutoPoolIfNeeded(trigger: newlyTrusted ? "ax_granted" : trigger)
            }
        }
    }

    func requestAccessibilityPermission() {
        let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
        PermissionManager.openAccessibilityPrivacySettings()
        refreshAccessibilityStatus()
    }

    /// 供 `AppState` 在主动将某块显示器切往对端时调用（双端完全对等：开启「切源时自动跟随移交键鼠焦点」或切走本机全部可见屏导致本地 0 活跃屏时放行；
    /// 若切源瞬间对端拓扑尚未刷新出活跃屏，则暂存 3s 短时待决移交，待拓扑上线后自动补发）
    func notifyInputSourceSwitchedToPeer(targetDisplayKey: String = "", forceIfLocalZeroDisplay: Bool = false) {
        let localHasZeroActiveDisplays: Bool = {
            if let localTopo = peerLink.localTopology {
                return localTopo.activeDisplayCount <= 0 || !localTopo.displays.contains(where: \.isActive)
            }
            return activeLocalDisplayRects().isEmpty
        }()
        let effectiveForceZero = forceIfLocalZeroDisplay || localHasZeroActiveDisplays
        guard isEnabled,
              peerLink.isConnected,
              !isRecordingCustomTrigger,
              switchFocusFollow || effectiveForceZero,
              stateMachine.state == .locked else {
            return
        }
        let nowMs = currentStateMachineNowMs()
        let effects = stateMachine.triggerSwitchFocusHandoff(
            targetDisplayKey: targetDisplayKey,
            localCursor: currentCursorCGPoint(),
            context: buildContext(),
            nowMs: nowMs
        )
        if !effects.isEmpty {
            applyEffects(effects)
        }
        if stateMachine.state.isCrossedToPeer {
            pendingSwitchFocusHandoff = nil
        } else if stateMachine.state == .locked {
            pendingSwitchFocusHandoff = PendingSwitchFocusHandoff(
                targetDisplayKey: targetDisplayKey,
                forceIfLocalZeroDisplay: effectiveForceZero,
                expiresAtMs: nowMs + PendingSwitchFocusHandoff.defaultWindowMs
            )
        }
    }

    /// 供校准流程开启或关闭免按键自由跨屏。
    func setCalibrationFreeCrossActive(_ active: Bool) {
        let effects = stateMachine.setCalibrationFreeCrossActive(
            active,
            context: buildContext(),
            cursor: currentCursorCGPoint(),
            nowMs: currentStateMachineNowMs()
        )
        if !effects.isEmpty {
            applyEffects(effects)
        } else {
            syncOutboundKeepaliveBox()
        }
        reconcileEventTap()
    }

    /// 进入实屏校准会话（v2 去角色化：仅记录 `calibrationIsDriver: Bool`，绝不写回或广播任何主从角色）。
    func enterCalibrationSession(asDriver: Bool) {
        if !asDriver && withTapStateLock({ stateMachine.state.isPooledRemoteFocus }) {
            emergencyReleaseAndReset(reason: "calibration_start")
        }
        withTapStateLock {
            isCalibrationSessionActive = true
            calibrationIsDriver = asDriver
            calibrationDonePillMouseDownActive = false
            cachedCalibrationSeamDragging = false
            cachedCalibrationUsesDirectAppKit = calibrationController?.usesDirectAppKitCapture ?? false
            calibrationEscInterceptor.reset()
        }
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        calibrationEscPendingUpFallbackWorkItem = nil
        calibrationAbortReevalWorkItem?.cancel()
        calibrationAbortReevalWorkItem = nil
        resetAndHideEdgeGlow(fromEventTap: false, immediateHide: true)
        overlay.hideAll()
        refreshCachedKvmContext()
        setCalibrationFreeCrossActive(asDriver)
    }

    /// 退出实屏校准会话：平滑保留在途合体态或安全恢复独立态。
    /// - 正常提交（`preserveActiveSession == true`）：保留在途会话并允许立即自动入池；
    /// - 异常退出 / `abort_safety`（`preserveActiveSession == false`）：禁止立即重入并设置 2.0s 退避与入站滞后 sync 抑制窗口，防止 3ms 瞬时吸回。
    func exitCalibrationSession(preserveActiveSession: Bool = false, reason: String = "calibration_end") {
        let wasActive = withTapStateLock { isCalibrationSessionActive }
        let plan = SoftKvmCalibrationPolicy.resolveCalibrationExitPoolPlan(
            preserveRequested: preserveActiveSession,
            isKvmEnabled: isEnabled
        )
        let nowMs = currentStateMachineNowMs()
        finishCalibrationSeamDragVisualIfNeeded(warpTo: nil)
        withTapStateLock {
            isCalibrationSessionActive = false
            calibrationIsDriver = false
            calibrationDonePillMouseDownActive = false
            cachedCalibrationSeamDragging = false
            cachedCalibrationUsesDirectAppKit = false
        }
        refreshCachedKvmContext()
        if !plan.shouldPreserveSession {
            if plan.autoPoolBackoffMs > 0 {
                autoPoolBackoffUntilMs = max(autoPoolBackoffUntilMs, nowMs + plan.autoPoolBackoffMs)
            }
            if plan.suppressIncomingPoolSyncMs > 0 {
                calibrationAbortCooldownUntilMs = max(
                    calibrationAbortCooldownUntilMs,
                    nowMs + plan.suppressIncomingPoolSyncMs
                )
            }
            if hasActiveSessionOrReverseDragState {
                emergencyReleaseAndReset(reason: "calibration_end")
            }
        }
        setCalibrationFreeCrossActive(false)
        if !plan.shouldPreserveSession && plan.autoPoolBackoffMs > 0 {
            stateMachine.armRecentLocalFocusGuard(
                untilMs: nowMs + plan.autoPoolBackoffMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs
            )
        }
        if wasActive {
            overlay.hideAll()
        }
        calibrationAbortReevalWorkItem?.cancel()
        calibrationAbortReevalWorkItem = nil
        if plan.shouldEvaluateAutoPoolImmediately {
            evaluateAutoPoolIfNeeded(trigger: "calibration_end")
        } else if plan.shouldAutoReevaluateAfterBackoff && plan.autoPoolBackoffMs > 0 {
            AppLogger.shared.info(
                "Soft KVM 实屏校准异常退出(\(reason))，已禁止立即重入自动合池并设置 \(plan.autoPoolBackoffMs)ms 冷却窗口",
                category: .peer
            )
            let delaySec = Double(plan.autoPoolBackoffMs + 50) / 1000.0
            let work = DispatchWorkItem { [weak self] in
                guard let self, !self.isCalibrationSessionActive else { return }
                self.calibrationAbortReevalWorkItem = nil
                self.evaluateAutoPoolIfNeeded(trigger: "calibration_abort_backoff_end")
            }
            calibrationAbortReevalWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + delaySec, execute: work)
        } else if plan.autoPoolBackoffMs > 0 {
            AppLogger.shared.info(
                "Soft KVM 实屏校准异常退出(\(reason))，已保持 .locked 不再冷却后自动重入，并武装 \(plan.autoPoolBackoffMs)ms 冷却与 \(plan.autoPoolBackoffMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs)ms 本地焦点保护窗",
                category: .peer
            )
        }
    }

    /// 蓝缝拖拽开始：独立平衡隐藏本机系统光标（避开高频 CGWarp 导致的 macOS 27 coupled stall 与 Sidecar 抖动）。
    func beginCalibrationSeamDragVisual() {
        guard !calibrationDragCursorHidden else { return }
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        if CGDisplayHideCursor(CGMainDisplayID()) == .success {
            calibrationDragCursorHidden = true
        }
    }

    /// 蓝缝拖拽结束/中止/ESC 退出：100% 恢复光标可见；若提供 `warpTo`，仅执行单次安全落点 Warp 并同步光标状态。
    func finishCalibrationSeamDragVisualIfNeeded(warpTo: CGPoint? = nil, isRemoteInjected: Bool = false) {
        if calibrationDragCursorHidden {
            CGDisplayShowCursor(CGMainDisplayID())
            calibrationDragCursorHidden = false
        }
        if let warpTo {
            let clamped = clampToActiveLocalDisplays(warpTo)
            MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
            CGWarpMouseCursorPosition(clamped)
            if isRemoteInjected {
                injectedCursorPos = clamped
                stateMachine.syncLocalCursorPosition(clamped)
            } else {
                returnWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
                returnWarpSpatialFence.reset()
                lastLocalCursorPoint = clamped
                stateMachine.syncLocalCursorPosition(clamped)
            }
        }
    }

    /// 同机副屏 `.forSession`/`.permanently` 平移后的光标坐标补偿（防止物理屏幕上光标跳变）。
    func applyCalibrationCursorCompensation(to cgPoint: CGPoint, isRemoteInjected: Bool) {
        refreshCachedDisplayRects()
        let clamped = clampToActiveLocalDisplays(cgPoint)
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        CGWarpMouseCursorPosition(clamped)
        if isRemoteInjected {
            injectedCursorPos = clamped
            stateMachine.syncLocalCursorPosition(clamped)
        } else {
            returnWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
            returnWarpSpatialFence.reset()
            lastLocalCursorPoint = clamped
            stateMachine.syncLocalCursorPosition(clamped)
        }
    }

    func updateEventTapState() {
        reconcileEventTap()
    }

    private func scheduleCalibrationEscPendingUpFallback() {
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.calibrationEscPendingUpFallbackWorkItem = nil
                if self.calibrationEscInterceptor.expireIfNeeded(nowMs: self.currentUptimeMs()) {
                    self.updateEventTapState()
                }
            }
        }
        calibrationEscPendingUpFallbackWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.1, execute: work)
    }

    func stop() {
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        calibrationEscPendingUpFallbackWorkItem = nil
        calibrationAbortReevalWorkItem?.cancel()
        calibrationAbortReevalWorkItem = nil
        calibrationEscInterceptor.reset()
        pendingSwitchFocusHandoff = nil
        finishCalibrationSeamDragVisualIfNeeded(warpTo: nil)
        emergencyReleaseAndReset(reason: "app_terminate")
        stopEventTap(clearKeyState: true, stopThread: true, waitForThreadExit: true)
        stopActiveSessionTimers()
        permissionPollTimer?.invalidate()
        permissionPollTimer = nil
        peerLinkCancellable?.cancel()
        peerLinkCancellable = nil
        localTopologyCancellable?.cancel()
        localTopologyCancellable = nil
        peerTopologyCancellable?.cancel()
        peerTopologyCancellable = nil
        unifiedLayoutCancellable?.cancel()
        unifiedLayoutCancellable = nil
        if let obs = screenParametersObserver {
            NotificationCenter.default.removeObserver(obs)
            screenParametersObserver = nil
        }
        if let obs = appDidBecomeActiveObserver {
            NotificationCenter.default.removeObserver(obs)
            appDidBecomeActiveObserver = nil
        }
        for obs in workspaceObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        workspaceObservers.removeAll()
        for obs in distributedObservers {
            DistributedNotificationCenter.default().removeObserver(obs)
        }
        distributedObservers.removeAll()
        resetAndHideEdgeGlow(fromEventTap: false, immediateHide: true)
        overlay.hideAll()
        // 退出兜底：无论状态机当前何态，强制恢复鼠标耦合与可见性
        restoreLocalCursorSafely(warpTo: nil)
    }

    // MARK: - 协议通道挂载（Control 0x30..0x36）

    private func wirePeerControlHandlers() {
        peerLink.connection.registerSessionControlHandler(for: .kvmEdgeGlow) { [weak self] _, payload, generation in
            guard let sample = KvmEdgeGlowPacket.decode(payload) else { return }
            let received = DispatchTime.now()
            DispatchQueue.main.async { [weak self] in
                self?.receiveGlow(sample, generation: generation, received: received)
            }
        }
        // 严格 FIFO 主线程派发（B1）：与 ClipboardSyncController 的 0x2B/0x2C 共用 DispatchQueue.main.async，
        // 保证同一 TCP Control 连接上的 0x2B/0x31、0x2B/0x30、0x32/0x2C 严格按字节流顺序执行，彻底消除竞态乱序。
        peerLink.connection.registerControlHandler(for: .kvmCrossEnter) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(KvmCrossEnterPayload.self, from: payload) else { return }
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingCrossEnter(decoded)
                }
            }
        }

        peerLink.connection.registerControlHandler(for: .kvmCrossLeave) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(KvmCrossLeavePayload.self, from: payload) else { return }
            let rawContainsSecureDesktopUac = String(data: payload, encoding: .utf8)?.contains("secure_desktop_uac") ?? false
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingCrossLeave(decoded, rawPayloadContainsSecureDesktopUac: rawContainsSecureDesktopUac)
                }
            }
        }

        peerLink.connection.registerControlHandler(for: .kvmInputBatch) { [weak self, transportKeepaliveTracker] _, payload in
            guard (8...(28 + 16 * SoftKvmWireConstants.maxBatchEvents)).contains(payload.count) else { return }
            let recvMonoMs = Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
            transportKeepaliveTracker.recordValidRawBatchPayload(payload, monoMs: recvMonoMs)
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                let decoded = self.kvmEngineBackend == .rustCoreV3
                    ? RustNativeKvmBatch.decode(payload)
                    : try? KvmInputBatchCodec.decode(payload)
                if let decoded { self.handleIncomingInputBatch(decoded) }
            }
        }

        peerLink.connection.registerControlHandler(for: .kvmKeyUpSweep) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(KvmKeyUpSweepPayload.self, from: payload) else { return }
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingKeyUpSweep(decoded)
                }
            }
        }

        peerLink.connection.registerControlHandler(for: .kvmControlSync) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(KvmControlSyncPayload.self, from: payload) else { return }
            let rawContainsSecureDesktopUac = String(data: payload, encoding: .utf8)?.contains("secure_desktop_uac") ?? false
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingControlSync(decoded, rawPayloadContainsSecureDesktopUac: rawContainsSecureDesktopUac)
                }
            }
        }
    }

    private func wirePeerLinkObservers() {
        peerLink.onCrossMouseSpeedChanged = { [weak self] speed in
            self?.applyCrossMouseSpeed(speed)
        }
        applyCrossMouseSpeed(peerLink.crossMouseSpeed)
        peerLinkCancellable = peerLink.$linkStatus.sink { [weak self] status in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if case .connected = status {
                    let newlyConnected = !self.wasPeerConnected
                    self.wasPeerConnected = true
                    self.refreshCachedKvmContext()
                    self.reconcileEventTap()
                    if newlyConnected {
                        self.withTapStateLock {
                            self.stateMachine.clearEmergencyReclaimPause()
                            self.inboundMouseScaler.reset()
                        }
                        self.autoPoolBackoffUntilMs = 0
                        self.calibrationAbortCooldownUntilMs = 0
                        self.syncPeerRegistrationToRustBridge(connected: true)
                        self.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                    }
                    self.evaluateAutoPoolIfNeeded(trigger: newlyConnected ? "peer_connected" : "peer_status")
                } else {
                    self.wasPeerConnected = false
                    self.transportKeepaliveTracker.reset()
                    self.heartbeatStallGuard.reset()
                    self.withTapStateLock {
                        self.stateMachine.clearEmergencyReclaimPause()
                        self.pollingController.reset()
                        self.mouseCoalescer.setWindowMs(self.pollingController.activeWindowMs)
                        self.pendingMouseIsRawUnscaled = nil
                        self.inboundMouseScaler.reset()
                        self.cachedActiveSeams = []
                    }
                    self.autoPoolBackoffUntilMs = 0
                    self.calibrationAbortCooldownUntilMs = 0
                    self.remoteAuthoritativePollingHz = nil
                    self.lastBroadcastControllerPollingHz = 0
                    self.refreshCachedKvmContext()
                    self.syncPeerRegistrationToRustBridge(connected: false)
                    self.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                    self.resetAndHideEdgeGlow(fromEventTap: false, immediateHide: true)
                    if self.hasActiveSessionOrReverseDragState {
                        self.emergencyReleaseAndReset(reason: "peer_disconnected")
                    }
                    self.syncPublishedToggleFlags()
                    self.reconcileEventTap()
                }
            }
        }
        localTopologyCancellable = peerLink.$localTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.refreshCachedKvmContext()
                self.handleLocalDisplayTopologyChanged(trigger: "local_topology")
            }
        }
        peerTopologyCancellable = peerLink.$peerTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.refreshCachedKvmContext()
                let exited = self.reconcileActiveSessionForTopologyChange(trigger: "peer_topology")
                self.refreshCachedSeamsAndEdgeGlowIfNeeded()
                if !exited {
                    self.evaluateAutoPoolIfNeeded(trigger: "peer_topology")
                }
            }
        }
        unifiedLayoutCancellable = peerLink.$unifiedLayout.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.refreshCachedKvmContext()
                self.refreshCachedSeamsAndEdgeGlowIfNeeded()
                self.evaluateAutoPoolIfNeeded(trigger: "unified_layout")
            }
        }
    }

    private func refreshCachedSeamsAndEdgeGlowIfNeeded() {
        guard !isCalibrationSessionActive else { return }
        if stateMachine.state.isPooledLocalFocus {
            cachedActiveSeams = SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
            let cursor = isPeerLeaseHoldingLocalCursor ? injectedCursorPos : currentCursorCGPoint()
            updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
        } else {
            cachedActiveSeams = []
        }
    }

    private func refreshCachedDisplayRects() {
        var displayCount: UInt32 = 0
        var activeIds = [CGDirectDisplayID](repeating: 0, count: 16)
        guard CGGetActiveDisplayList(16, &activeIds, &displayCount) == .success, displayCount > 0 else {
            return
        }
        let screens = NSScreen.screens
        var rects: [CGRect] = []
        var infos: [(rect: CGRect, displayId: CGDirectDisplayID, refreshRateHz: Double)] = []
        rects.reserveCapacity(Int(displayCount))
        infos.reserveCapacity(Int(displayCount))
        for i in 0..<Int(displayCount) {
            let did = activeIds[i]
            let rect = CGDisplayBounds(did)
            var hz = CGDisplayCopyDisplayMode(did)?.refreshRate ?? 0.0
            if hz <= 0.0,
               let screen = screens.first(where: {
                   ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == did
               }) {
                hz = Double(screen.maximumFramesPerSecond)
            }
            rects.append(rect)
            infos.append((rect: rect, displayId: did, refreshRateHz: hz))
        }
        let mainDisplayId = CGMainDisplayID()
        let screensHaveSeparateSpaces = NSScreen.screensHaveSeparateSpaces
        let safeMenuBarCandidates: [SafeMenuBarDisplayCandidate] = screens.map { screen in
            let did = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? mainDisplayId
            let cgBounds = CGDisplayBounds(did)
            let isPrimary = (did == mainDisplayId)
            let hasVisibleMenuBar = (screen.frame.maxY - screen.visibleFrame.maxY) >= 20.0
            let notchLeftMaxX: CGFloat? = {
                if let auxLeft = screen.auxiliaryTopLeftArea, auxLeft.width > 0 {
                    return cgBounds.minX + auxLeft.width
                }
                return nil
            }()
            return SafeMenuBarDisplayCandidate(
                cgBounds: cgBounds,
                isPrimary: isPrimary,
                hasVisibleMenuBar: hasVisibleMenuBar,
                notchLeftMaxX: notchLeftMaxX
            )
        }
        withTapStateLock {
            cachedActiveDisplayRects = rects
            cachedScreensHaveSeparateSpaces = screensHaveSeparateSpaces
            cachedSafeMenuBarCandidates = safeMenuBarCandidates
        }
        cachedActiveDisplayInfos = infos
    }

    private func wireSystemLifecycleObservers() {
        let wsCenter = NSWorkspace.shared.notificationCenter
        let sleepNames: [NSNotification.Name] = [
            NSWorkspace.screensDidSleepNotification,
            NSWorkspace.willSleepNotification,
            NSWorkspace.sessionDidResignActiveNotification,
        ]
        for name in sleepNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.isScreenLockedOrSessionInactive = true
                    self.clearLocalHeldInputState()
                    if self.kvmEngineBackend == .rustCoreV3 {
                        self.rustSynergyBridge?.notifySensitiveBoundary(
                            kind: MdSensitiveBoundaryKind.sessionLocked,
                            detail: name.rawValue,
                            nowMonoUs: PeerClockSync.monotonicNowUs()
                        )
                    }
                    self.emergencyReleaseAndReset(reason: "system_sleep")
                }
            }
            workspaceObservers.append(obs)
        }

        let wakeNames: [(NSNotification.Name, String)] = [
            (NSWorkspace.screensDidWakeNotification, "screens_did_wake"),
            (NSWorkspace.didWakeNotification, "system_did_wake"),
            (NSWorkspace.sessionDidBecomeActiveNotification, "session_did_become_active"),
        ]
        for (name, trigger) in wakeNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.handleSessionUnlockedOrWoke(trigger: trigger)
                }
            }
            workspaceObservers.append(obs)
        }

        let activateObs = wsCenter.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] notification in
            let app = notification.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let detail = app?.bundleIdentifier ?? app?.localizedName
            let pid = app?.processIdentifier
            let bundleId = app?.bundleIdentifier
            MainActor.assumeIsolated {
                guard let self else { return }
                if let pid, pid > 0, pid != ProcessInfo.processInfo.processIdentifier {
                    self.cachedFrontmostAppIdentity = SourceDragAppIdentity(pid: pid, bundleId: bundleId)
                }
                self.handleWorkspaceContextChange(reason: "app_activated", detail: detail)
            }
        }
        workspaceObservers.append(activateObs)

        let spaceObs = wsCenter.addObserver(
            forName: NSWorkspace.activeSpaceDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.handleWorkspaceContextChange(reason: "active_space_changed", detail: nil)
            }
        }
        workspaceObservers.append(spaceObs)

        let lockObs = DistributedNotificationCenter.default().addObserver(
            forName: NSNotification.Name("com.apple.screenIsLocked"),
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isScreenLockedOrSessionInactive = true
                self.clearLocalHeldInputState()
                if self.kvmEngineBackend == .rustCoreV3 {
                    self.rustSynergyBridge?.notifySensitiveBoundary(
                        kind: MdSensitiveBoundaryKind.sessionLocked,
                        detail: "com.apple.screenIsLocked",
                        nowMonoUs: PeerClockSync.monotonicNowUs()
                    )
                }
                self.emergencyReleaseAndReset(reason: "screen_locked")
            }
        }
        distributedObservers.append(lockObs)

        let unlockObs = DistributedNotificationCenter.default().addObserver(
            forName: NSNotification.Name("com.apple.screenIsUnlocked"),
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleSessionUnlockedOrWoke(trigger: "screen_unlocked")
            }
        }
        distributedObservers.append(unlockObs)

        screenParametersObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.handleLocalDisplayTopologyChanged(trigger: "screen_parameters")
            }
        }

        appDidBecomeActiveObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didBecomeActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.refreshNaturalScrolling()
                self?.recheckAccessibilityStatus(trigger: "app_became_active")
            }
        }
    }

    private func handleWorkspaceContextChange(reason: String, detail: String?) {
        recordMainThreadPhase("workspace_ctx")
        // 应用切换 / 空间切换时异步探测 SecureEventInput 敏感边界（主线程零 Carbon IPC 阻塞）
        probeSecureEventInputBoundaryAsync(minIntervalSec: 0.1)
        if case .crossedToPeer(let sessionId) = stateMachine.state {
            let axTrusted = isAccessibilityTrusted
            let hasTap = (eventTap != nil)
            guard SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                axTrusted: axTrusted,
                hasActiveEventTap: hasTap,
                activatedBundleId: detail
            ) else {
                cursorReassertWorkItem?.cancel()
                cursorReassertWorkItem = nil
                let detailPart = detail.map { ", app=\($0)" } ?? ""
                AppLogger.shared.warning(
                    "Soft KVM 系统上下文变更(\(reason)\(detailPart)) 触发光标捕获安全铁闸 (axTrusted=\(axTrusted), hasEventTap=\(hasTap))，跳过重申并立即安全释放光标 (session=#\(sessionId))",
                    category: .peer
                )
                triggerCursorCaptureSafetyFallback(
                    reason: !axTrusted ? "ax_untrusted" : "event_tap_unavailable",
                    fromEventTap: false
                )
                return
            }
            if let tap = eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                CGEvent.tapEnable(tap: tap, enable: true)
            }
            let contextWarpTarget = KvmCursorDriftGuard.reassertWarpTarget(
                lastParkingPoint: activeSourceDragSafeParkPoint ?? lastParkingPoint,
                hasActiveDeferredDrag: hasActiveParkedSourceDrag
            )
            guard reassertCrossedCursorCapture(warpTo: contextWarpTarget) else {
                return
            }

            let detailPart = detail.map { ", app=\($0)" } ?? ""
            AppLogger.shared.info(
                "Soft KVM 系统上下文变更(\(reason)\(detailPart))，已重申跨屏光标捕获 (session=#\(sessionId))",
                category: .peer
            )
            probeAccessibilityTrustedAsync(trigger: "workspace_\(reason)") { [weak self] trusted in
                guard let self, !trusted else { return }
                guard case .crossedToPeer = self.stateMachine.state else { return }
                AppLogger.shared.warning(
                    "Soft KVM 系统上下文变更(\(reason)\(detailPart)) 异步复核检测到辅助功能权限失效 (axTrusted=false)，立即安全释放光标",
                    category: .peer
                )
                self.triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
            }

            cursorReassertWorkItem?.cancel()
            let workItem = DispatchWorkItem { [weak self] in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.cursorReassertWorkItem = nil
                    guard case .crossedToPeer(let currentSessionId) = self.stateMachine.state,
                          currentSessionId == sessionId else {
                        return
                    }
                    let delayedAxTrusted = self.isAccessibilityTrusted
                    let delayedHasTap = (self.eventTap != nil)
                    guard SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                        axTrusted: delayedAxTrusted,
                        hasActiveEventTap: delayedHasTap,
                        activatedBundleId: detail
                    ) else {
                        AppLogger.shared.warning(
                            "Soft KVM 延迟重申触发安全铁闸 (axTrusted=\(delayedAxTrusted), hasEventTap=\(delayedHasTap)\(detailPart))，立即释放光标",
                            category: .peer
                        )
                        self.triggerCursorCaptureSafetyFallback(
                            reason: !delayedAxTrusted ? "ax_untrusted" : "event_tap_unavailable",
                            fromEventTap: false
                        )
                        return
                    }
                    if let tap = self.eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                        CGEvent.tapEnable(tap: tap, enable: true)
                    }
                    let delayedWarpTarget = KvmCursorDriftGuard.reassertWarpTarget(
                        lastParkingPoint: self.activeSourceDragSafeParkPoint ?? self.lastParkingPoint,
                        hasActiveDeferredDrag: self.hasActiveParkedSourceDrag
                    )
                    self.reassertCrossedCursorCapture(warpTo: delayedWarpTarget)
                    self.probeAccessibilityTrustedAsync(trigger: "workspace_\(reason)_delayed") { [weak self] trusted in
                        guard let self, !trusted else { return }
                        guard case .crossedToPeer = self.stateMachine.state else { return }
                        self.triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
                    }
                }
            }
            cursorReassertWorkItem = workItem
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: workItem)
            return
        }

        // 分支 B：非 .crossedToPeer 但处于反向挂起源端拖拽态（兼容 v1 对端 0x31 跨出后 .locked 挂起态）
        guard suspendedReverseSourceDragSM.isSuspended else {
            return
        }
        let axTrusted = isAccessibilityTrusted
        let hasTap = (eventTap != nil)
        guard SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
            axTrusted: axTrusted,
            hasActiveEventTap: hasTap,
            activatedBundleId: detail
        ) else {
            cursorReassertWorkItem?.cancel()
            cursorReassertWorkItem = nil
            let detailPart = detail.map { ", app=\($0)" } ?? ""
            AppLogger.shared.warning(
                "Soft KVM 挂起反向拖拽期间系统上下文变更(\(reason)\(detailPart)) 触发安全铁闸，立即吊销令牌并安全收尾",
                category: .peer
            )
            abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
            return
        }
        probeAccessibilityTrustedAsync(trigger: "workspace_reverse_drag_\(reason)") { [weak self] trusted in
            guard let self, !trusted, self.suspendedReverseSourceDragSM.isSuspended else { return }
            self.abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
        }
        guard !suspendedReverseSourceDragSM.isAwaitingCrossEnterForResume,
              let park = activeSourceDragSafeParkPoint else {
            return
        }
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        CGWarpMouseCursorPosition(park)

        cursorReassertWorkItem?.cancel()
        let workItem = DispatchWorkItem { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.cursorReassertWorkItem = nil
                guard self.suspendedReverseSourceDragSM.isSuspended,
                      !self.suspendedReverseSourceDragSM.isAwaitingCrossEnterForResume else {
                    return
                }
                let delayedAxTrusted = self.isAccessibilityTrusted
                guard SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                    axTrusted: delayedAxTrusted,
                    hasActiveEventTap: self.eventTap != nil,
                    activatedBundleId: detail
                ) else {
                    self.abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
                    return
                }
                if let delayedPark = self.activeSourceDragSafeParkPoint {
                    MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                    CGWarpMouseCursorPosition(delayedPark)
                }
                self.probeAccessibilityTrustedAsync(trigger: "workspace_reverse_drag_\(reason)_delayed") { [weak self] trusted in
                    guard let self, !trusted, self.suspendedReverseSourceDragSM.isSuspended else { return }
                    self.abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
                }
            }
        }
        cursorReassertWorkItem = workItem
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: workItem)
    }

    private func trackAndResolvePreferredReturnPoint(
        localTopology: PeerHostTopology?,
        isCrossedToPeer: Bool
    ) -> CGPoint? {
        let activeLocalDisplays = (localTopology?.displays ?? []).filter(\.isActive)
        let currentLocalKeys = Set(activeLocalDisplays.map(\.displayKey))
        let newlyAppearedKeys: Set<String>
        if hasInitializedLocalDisplayKeys {
            newlyAppearedKeys = currentLocalKeys.subtracting(lastKnownActiveLocalDisplayKeys)
        } else {
            newlyAppearedKeys = []
            hasInitializedLocalDisplayKeys = true
        }
        lastKnownActiveLocalDisplayKeys = currentLocalKeys

        guard isCrossedToPeer else {
            recentlyAppearedLocalDisplayKeyInCrossed = nil
            return nil
        }
        if let addedDisp = activeLocalDisplays.first(where: { newlyAppearedKeys.contains($0.displayKey) }) {
            recentlyAppearedLocalDisplayKeyInCrossed = addedDisp.displayKey
        }
        guard let targetKey = recentlyAppearedLocalDisplayKeyInCrossed,
              let targetDisp = activeLocalDisplays.first(where: { $0.displayKey == targetKey }) else {
            return nil
        }
        return CGPoint(
            x: (targetDisp.boundsX + targetDisp.boundsW / 2.0).rounded(),
            y: (targetDisp.boundsY + targetDisp.boundsH / 2.0).rounded()
        )
    }

    @discardableResult
    private func reconcileActiveSessionForTopologyChange(
        trigger: String,
        refreshDisplayRects: Bool = true
    ) -> Bool {
        recordMainThreadPhase("reconcile_topo")
        if refreshDisplayRects {
            refreshCachedDisplayRects()
        }
        let ctx = buildContext()
        let oldState = stateMachine.state
        let preferredReturnPoint = trackAndResolvePreferredReturnPoint(
            localTopology: ctx.localTopology,
            isCrossedToPeer: oldState.isCrossedToPeer
        )
        let nowMs = currentStateMachineNowMs()

        let (effects, prevState, newState): ([SoftKvmEffect], SoftKvmState, SoftKvmState) = withTapStateLock {
            let old = stateMachine.state
            let fxs = stateMachine.reconcileTopology(
                context: ctx,
                preferredReturnPoint: preferredReturnPoint,
                nowMs: nowMs,
                epochNowMs: currentCanonicalEpochNowMs()
            )
            return (fxs, old, stateMachine.state)
        }
        if !effects.isEmpty {
            let exitedActiveSession = prevState.isPooled && !newState.isPooled
            if exitedActiveSession {
                cursorReassertWorkItem?.cancel()
                cursorReassertWorkItem = nil
                recentlyAppearedLocalDisplayKeyInCrossed = nil
                abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
                abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
                abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
            }

            applyEffects(effects)

            let reason = SoftKvmStateMachine.extractReconcileReason(
                from: effects,
                oldState: prevState,
                context: ctx
            )
            AppLogger.shared.info(
                "Soft KVM 在途拓扑门禁触发(\(trigger)): \(prevState.logLabel) -> \(newState.logLabel), reason=\(reason)",
                category: .peer
            )
            return true
        }

        if let pendingSnapshot = pendingSwitchFocusHandoff {
            if !effectiveEnabled || !peerLink.isConnected || stateMachine.state != .locked || isRecordingCustomTrigger {
                pendingSwitchFocusHandoff = nil
            } else {
                let handoffEffects = stateMachine.consumePendingSwitchFocusHandoff(
                    &pendingSwitchFocusHandoff,
                    localCursor: currentCursorCGPoint(),
                    context: ctx,
                    switchFocusFollow: switchFocusFollow,
                    nowMs: nowMs
                )
                if !handoffEffects.isEmpty {
                    applyEffects(handoffEffects)
                    if stateMachine.state.isCrossedToPeer {
                        pendingSwitchFocusHandoff = nil
                        let targetLabel = pendingSnapshot.targetDisplayKey.isEmpty ? "<auto>" : pendingSnapshot.targetDisplayKey
                        AppLogger.shared.info(
                            "Soft KVM 待决切源移交补发成功(\(trigger)): target=\(targetLabel), state=\(stateMachine.state.logLabel)",
                            category: .peer
                        )
                        return true
                    }
                }
            }
        }

        return false
    }

    private func handleLocalDisplayTopologyChanged(trigger: String) {
        let previousActiveRects = cachedActiveDisplayRects
        refreshCachedDisplayRects()
        let activeDisplayGeometryChanged = (cachedActiveDisplayRects != previousActiveRects)
        if let tap = eventTap, !CGEvent.tapIsEnabled(tap: tap) {
            CGEvent.tapEnable(tap: tap, enable: true)
        }

        if reconcileActiveSessionForTopologyChange(trigger: trigger, refreshDisplayRects: false) {
            return
        }

        if stateMachine.state == .locked {
            evaluateAutoPoolIfNeeded(trigger: trigger)
        }

        // 仅当本机活跃屏幕几何真正变化（或系统显式派发 screen_parameters）时才重申跨屏光标捕获；
        // 纯端口声明/传输元数据刷新不应在跨屏态反复调用 CGAssociateMouseAndMouseCursorPosition(false) 诱发 WindowServer 输入停顿。
        if case .crossedToPeer(let sessionId) = stateMachine.state,
           (activeDisplayGeometryChanged || trigger == "screen_parameters") {
            capturedAnchorCenter = clampToActiveLocalDisplays(capturedAnchorCenter)
            lastLocalCursorPoint = capturedAnchorCenter
            let hiddenParkingPoint: CGPoint
            let topoWarpTarget: CGPoint?
            if hasActiveParkedSourceDrag {
                let dragOrigin = suspendedReverseSourceDragSM.isSuspended
                    ? (controlledDragOriginCGPoint ?? controlledDragStartPoint)
                    : (localDragOriginCGPoint ?? localDragStartPoint)
                hiddenParkingPoint = resolveSafeMenuBarParkingPoint(
                    dragOriginPoint: dragOrigin,
                    fallbackPoint: capturedAnchorCenter
                )
                if suspendedReverseSourceDragSM.isSuspended {
                    suspendedReverseDragParkPoint = hiddenParkingPoint
                }
                topoWarpTarget = hiddenParkingPoint
            } else {
                hiddenParkingPoint = capturedAnchorCenter
                topoWarpTarget = nil
            }
            lastParkingPoint = hiddenParkingPoint

            guard reassertCrossedCursorCapture(warpTo: topoWarpTarget) else {
                return
            }
            AppLogger.shared.info(
                "Soft KVM 显示拓扑变更(\(trigger))，已重申跨屏光标捕获 (session=#\(sessionId), parking=(\(Int(hiddenParkingPoint.x.rounded())),\(Int(hiddenParkingPoint.y.rounded()))))",
                category: .peer
            )

            cursorReassertWorkItem?.cancel()
            let workItem = DispatchWorkItem { [weak self] in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.cursorReassertWorkItem = nil
                    guard case .crossedToPeer(let currentSessionId) = self.stateMachine.state,
                          currentSessionId == sessionId,
                          self.isMouseDissociated else {
                        return
                    }
                    self.refreshCachedDisplayRects()
                    if self.reconcileActiveSessionForTopologyChange(trigger: "\(trigger)_delayed", refreshDisplayRects: false) {
                        return
                    }
                    guard case .crossedToPeer(let stillSessionId) = self.stateMachine.state,
                          stillSessionId == sessionId,
                          self.isMouseDissociated else {
                        return
                    }
                    self.capturedAnchorCenter = self.clampToActiveLocalDisplays(self.capturedAnchorCenter)
                    self.lastLocalCursorPoint = self.capturedAnchorCenter
                    if let tap = self.eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                        CGEvent.tapEnable(tap: tap, enable: true)
                    }
                    self.reassertCrossedCursorCapture(warpTo: nil)
                }
            }
            cursorReassertWorkItem = workItem
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.25, execute: workItem)
            return
        }

        guard !isCalibrationSessionActive else { return }
        if stateMachine.state.isPooledLocalFocus {
            cachedActiveSeams = SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
            let cursor = isPeerLeaseHoldingLocalCursor ? injectedCursorPos : currentCursorCGPoint()
            updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
        }
        guard overlay.currentMode != .hidden else { return }
        switch overlay.currentMode {
        case .hidden:
            break
        case .armedLocal(_, let peerHostName):
            let seams = cachedActiveSeams.isEmpty ? SoftKvmStateMachine.resolveActiveSeams(context: buildContext()) : cachedActiveSeams
            cachedActiveSeams = seams
            overlayApplyGeneration &+= 1
            overlay.apply(
                mode: .armedLocal(seams: seams, peerHostName: peerHostName),
                cursorCGPoint: currentCursorCGPoint()
            )
        case .armedRemoteReturn(let existingSeams, let peerHostName):
            let seams = cachedActiveSeams.isEmpty ? SoftKvmStateMachine.resolveActiveSeams(context: buildContext()) : cachedActiveSeams
            let resolved = seams.isEmpty ? existingSeams : seams
            cachedActiveSeams = resolved
            overlayApplyGeneration &+= 1
            overlay.apply(
                mode: .armedRemoteReturn(seams: resolved, peerHostName: peerHostName),
                cursorCGPoint: currentCursorCGPoint()
            )
        case .blockedNoPeerDisplay:
            overlayApplyGeneration &+= 1
            overlay.apply(mode: overlay.currentMode, cursorCGPoint: currentCursorCGPoint())
        }
    }

    private func handleSessionUnlockedOrWoke(trigger: String) {
        isScreenLockedOrSessionInactive = false
        refreshCachedKvmContext()
        probeSecureEventInputBoundaryAsync(forceNotify: true)
        restoreLocalCursorSafely(warpTo: nil)
        clearLocalHeldInputState()
        let nowMs = currentStateMachineNowMs()
        recentUnlockLocalFocusUntilMs = nowMs + SoftKvmSessionUnlockGate.defaultRecentUnlockLocalFocusWindowMs
        reconcileEventTap()
        evaluateAutoPoolIfNeeded(trigger: trigger)
    }

    private func evaluateAutoPoolIfNeeded(trigger: String) {
        guard !isCalibrationSessionActive,
              !isRecordingCustomTrigger,
              effectiveEnabled,
              peerLink.isConnected,
              isAccessibilityTrusted,
              stateMachine.state == .locked,
              !stateMachine.emergencyReclaimPausedAutoPool else {
            return
        }
        probeSecureEventInputBoundaryAsync(minIntervalSec: 0.25)
        let isSecureInput = lastSecureEventInputEnabled
        if SoftKvmSessionUnlockGate.shouldBlockAutoPool(
            isScreenLockedOrSessionInactive: isScreenLockedOrSessionInactive,
            isSecureEventInputEnabled: isSecureInput,
            isStateLocked: stateMachine.state == .locked
        ) {
            return
        }
        let nowMs = currentStateMachineNowMs()
        guard nowMs >= autoPoolBackoffUntilMs else { return }
        probeLocalHidPhysicalInputIfNeeded(nowMs: nowMs)
        let ctx = buildContext()
        let cursor = currentCursorCGPoint()
        let epochNowMs = currentCanonicalEpochNowMs()
        let effects = withTapStateLock {
            stateMachine.reconcileAutoPool(
                context: ctx,
                cursor: cursor,
                nowMs: nowMs,
                isCalibrating: isCalibrationSessionActive,
                axTrusted: true,
                epochNowMs: epochNowMs
            )
        }
        guard !effects.isEmpty else { return }
        AppLogger.shared.info("Soft KVM 自动入池(\(trigger))", category: .peer)
        applyEffects(effects, fromEventTap: false)
    }

    private func startPermissionRefreshTimer() {
        reconcilePermissionRefreshTimer()
    }

    private func reconcilePermissionRefreshTimer() {
        // 一旦辅助功能已授权，立即停掉 3s 轮询定时器（0 Hz 后台唤醒）；
        // 后续由 NSApplication.didBecomeActiveNotification 与 CGEvent.tapCreate 失败按需复核。
        if isAccessibilityTrusted {
            permissionPollTimer?.invalidate()
            permissionPollTimer = nil
            return
        }
        guard permissionPollTimer == nil else { return }
        let timer = Timer(timeInterval: 3.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let wasTrusted = self.isAccessibilityTrusted
                self.probeAccessibilityTrustedAsync(trigger: "permission_poll_timer") { [weak self] trusted in
                    guard let self else { return }
                    let newlyTrusted = trusted && !wasTrusted
                    if newlyTrusted || (trusted && self.desiredTapMode != self.currentTapMode) {
                        self.reconcilePermissionRefreshTimer()
                        self.reconcileEventTap()
                    }
                    if trusted {
                        self.evaluateAutoPoolIfNeeded(trigger: newlyTrusted ? "ax_granted" : "timer_fallback")
                    }
                }
            }
        }
        timer.tolerance = 0.5
        RunLoop.main.add(timer, forMode: .common)
        permissionPollTimer = timer
    }

    // MARK: - 全对称 CGEventTap 启停（独立 .userInteractive RunLoop 线程，按需订阅滚轮）

    private var desiredTapMode: TapMode {
        withTapStateLock {
            _ = calibrationEscInterceptor.expireIfNeeded(nowMs: currentUptimeMsOffMain())
            if isCalibrationSessionActive || calibrationEscInterceptor.isPendingUp {
                guard isAccessibilityTrusted else { return .none }
                return .pooledFull
            }
            guard isAccessibilityTrusted else { return .none }
            let hotkeys = isEnabled && peerLink.pairedPeer != nil
            if hotkeys && stateMachine.state.isPooled { return .pooledFull }
            guard hotkeys || wheelOptions.active else { return .none }
            return .local(hotkeys: hotkeys, wheel: wheelOptions.active, smooth: wheelOptions.smooth)
        }
    }

    private func reconcileEventTap() {
        recordMainThreadPhase("reconcile_tap")
        let cachedTargetMode = desiredTapMode
        let currentStateSnapshot = withTapStateLock {
            (hasTap: eventTap != nil, mode: currentTapMode, isRemoteFocus: stateMachine.state.isPooledRemoteFocus, dissociated: isMouseDissociated)
        }
        if cachedTargetMode != .none, currentStateSnapshot.hasTap, currentStateSnapshot.mode == cachedTargetMode {
            return
        }
        if cachedTargetMode == .none {
            stopEventTap(clearKeyState: true, stopThread: true, waitForThreadExit: false)
            reconcilePermissionRefreshTimer()
            if !isAccessibilityTrusted {
                probeAccessibilityTrustedAsync(trigger: "reconcile_tap_none") { [weak self] trusted in
                    guard let self, trusted else { return }
                    self.reconcilePermissionRefreshTimer()
                    self.reconcileEventTap()
                    self.evaluateAutoPoolIfNeeded(trigger: "ax_granted")
                }
            }
            if !isInCursorSafetyFallback && (currentStateSnapshot.isRemoteFocus || currentStateSnapshot.dissociated) {
                triggerCursorCaptureSafetyFallback(
                    reason: isAccessibilityTrusted ? "event_tap_unavailable" : "ax_untrusted",
                    fromEventTap: false
                )
            }
            return
        }
        // cachedTargetMode != .none 表示缓存 isAccessibilityTrusted == true，直接复用缓存切换 Tap（零 TCC XPC 阻塞）
        let preserveKeysAcrossModeSwitch = (currentStateSnapshot.hasTap && cachedTargetMode != .none)
        if currentStateSnapshot.hasTap || currentStateSnapshot.mode != .none {
            stopEventTap(clearKeyState: !preserveKeysAcrossModeSwitch, stopThread: false, waitForThreadExit: false)
        }
        startEventTap(mode: cachedTargetMode)
        let tapNowPresent = withTapStateLock { eventTap != nil }
        if !tapNowPresent {
            probeAccessibilityTrustedAsync(trigger: "tap_create_failed") { [weak self] trusted in
                guard let self else { return }
                self.reconcilePermissionRefreshTimer()
                let snap = self.withTapStateLock { (self.stateMachine.state.isPooledRemoteFocus, self.isMouseDissociated) }
                if !trusted && !self.isInCursorSafetyFallback && (snap.0 || snap.1) {
                    self.triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
                }
            }
            let snap = withTapStateLock { (stateMachine.state.isPooledRemoteFocus, isMouseDissociated) }
            if !isInCursorSafetyFallback && (snap.0 || snap.1) {
                triggerCursorCaptureSafetyFallback(
                    reason: isAccessibilityTrusted ? "event_tap_unavailable" : "ax_untrusted",
                    fromEventTap: false
                )
            }
        }
    }

    private func startEventTap(mode: TapMode) {
        guard mode != .none, withTapStateLock({ eventTap == nil }) else { return }
        if !isAccessibilityTrusted {
            isTapActive = false
            withTapStateLock { currentTapMode = .none }
            probeAccessibilityTrustedAsync(trigger: "start_tap_untrusted") { [weak self] trusted in
                guard let self, trusted else { return }
                self.reconcilePermissionRefreshTimer()
                self.reconcileEventTap()
            }
            return
        }

        let mask: CGEventMask
        let modeLabel: String
        switch mode {
        case .none:
            return
        case .pooledFull:
            modeLabel = "pooledFull"
            mask =
                (CGEventMask(1) << CGEventType.flagsChanged.rawValue)
                | (CGEventMask(1) << CGEventType.keyDown.rawValue)
                | (CGEventMask(1) << CGEventType.keyUp.rawValue)
                | (CGEventMask(1) << CGEventType.mouseMoved.rawValue)
                | (CGEventMask(1) << CGEventType.leftMouseDragged.rawValue)
                | (CGEventMask(1) << CGEventType.rightMouseDragged.rawValue)
                | (CGEventMask(1) << CGEventType.otherMouseDragged.rawValue)
                | (CGEventMask(1) << CGEventType.leftMouseDown.rawValue)
                | (CGEventMask(1) << CGEventType.leftMouseUp.rawValue)
                | (CGEventMask(1) << CGEventType.rightMouseDown.rawValue)
                | (CGEventMask(1) << CGEventType.rightMouseUp.rawValue)
                | (CGEventMask(1) << CGEventType.otherMouseDown.rawValue)
                | (CGEventMask(1) << CGEventType.otherMouseUp.rawValue)
                | (CGEventMask(1) << CGEventType.scrollWheel.rawValue)
        case .local(let hotkeys, let wheel, let smooth):
            modeLabel = wheel ? (hotkeys ? "lockedHotkeysAndWheel" : "wheelOnly") : "lockedHotkeyOnly"
            var localMask: CGEventMask = 0
            if hotkeys {
                localMask |= (CGEventMask(1) << CGEventType.flagsChanged.rawValue)
                    | (CGEventMask(1) << CGEventType.keyDown.rawValue)
                    | (CGEventMask(1) << CGEventType.keyUp.rawValue)
            }
            if wheel { localMask |= CGEventMask(1) << CGEventType.scrollWheel.rawValue }
            if smooth {
                localMask |= (CGEventMask(1) << CGEventType.leftMouseDown.rawValue)
                    | (CGEventMask(1) << CGEventType.rightMouseDown.rawValue)
                    | (CGEventMask(1) << CGEventType.otherMouseDown.rawValue)
            }
            mask = localMask
        }

        let callback: CGEventTapCallBack = { _, type, event, userInfo in
            guard let userInfo else { return Unmanaged.passUnretained(event) }
            let controller = Unmanaged<SoftKvmController>.fromOpaque(userInfo).takeUnretainedValue()
            return controller.handleTapEventOffMain(type: type, event: event)
        }

        let userInfoPtr = Unmanaged.passUnretained(self).toOpaque()
        var tapLocationLabel = "HID"
        var createdTap = CGEvent.tapCreate(
            tap: .cghidEventTap,
            place: .headInsertEventTap,
            options: .defaultTap,
            eventsOfInterest: mask,
            callback: callback,
            userInfo: userInfoPtr
        )
        if createdTap == nil {
            tapLocationLabel = "Session"
            createdTap = CGEvent.tapCreate(
                tap: .cgSessionEventTap,
                place: .headInsertEventTap,
                options: .defaultTap,
                eventsOfInterest: mask,
                callback: callback,
                userInfo: userInfoPtr
            )
        }
        guard let tap = createdTap else {
            isTapActive = false
            withTapStateLock { currentTapMode = .none }
            let cachedTrusted = isAccessibilityTrusted
            reconcilePermissionRefreshTimer()
            probeAccessibilityTrustedAsync(trigger: "tap_create_nil") { [weak self] _ in
                self?.reconcilePermissionRefreshTimer()
            }
            AppLogger.shared.warning("Soft KVM CGEventTap 创建失败（mode=\(modeLabel)，返回 nil，cachedAxTrusted=\(cachedTrusted)）", category: .peer)
            return
        }

        guard let source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0) else {
            CGEvent.tapEnable(tap: tap, enable: false)
            CFMachPortInvalidate(tap)
            isTapActive = false
            withTapStateLock { currentTapMode = .none }
            AppLogger.shared.warning("Soft KVM CGEventTap RunLoopSource 创建失败（mode=\(modeLabel)）", category: .peer)
            return
        }

        let tapThread: EventTapRunLoopThread = withTapStateLock {
            if let existing = eventTapThread {
                return existing
            }
            let created = EventTapRunLoopThread()
            eventTapThread = created
            return created
        }
        guard tapThread.addSource(source) else {
            CGEvent.tapEnable(tap: tap, enable: false)
            CFMachPortInvalidate(tap)
            isTapActive = false
            withTapStateLock { currentTapMode = .none }
            AppLogger.shared.warning("Soft KVM 独立 EventTap RunLoop 线程启动失败（mode=\(modeLabel)）", category: .peer)
            return
        }

        withTapStateLock {
            eventTap = tap
            runLoopSource = source
            currentTapMode = mode
            currentTapLocationLabel = tapLocationLabel
            CGEvent.tapEnable(tap: tap, enable: true)
        }
        isTapActive = true
        AppLogger.shared.info("Soft KVM CGEventTap 已启动（线程: com.midisplay.softkvm.event-tap, 层级: \(tapLocationLabel), 模式: \(modeLabel)）", category: .peer)
    }

    private func stopEventTap(clearKeyState: Bool = true, stopThread: Bool = true, waitForThreadExit: Bool = false) {
        let (wasRunning, prevMode, threadToStop): (Bool, TapMode, EventTapRunLoopThread?) = withTapStateLock {
            cancelWheelPlaybackLocked()
            let running = (eventTap != nil || runLoopSource != nil)
            let oldMode = currentTapMode
            if let source = runLoopSource {
                eventTapThread?.removeSource(source)
                runLoopSource = nil
            }
            if let tap = eventTap {
                CGEvent.tapEnable(tap: tap, enable: false)
                CFMachPortInvalidate(tap)
                eventTap = nil
            }
            currentTapMode = .none
            currentTapLocationLabel = "none"
            if clearKeyState {
                localModifierFlags = []
                localHeldKeyCodes.removeAll()
                localHeldMouseButtons.removeAll()
                keysPassedToLocalOs.removeAll()
                suppressedToggleKeyCodes.removeAll()
                passedThroughBrightnessKeyCodes.removeAll()
                forwardedRemoteKeyCodes.removeAll()
                nativePassthroughDownSet.removeAll()
                physicalLeftHeldInRemoteSession = false
                returnWarpTimestampNs = 0
                returnWarpSpatialFence.reset()
                lastBezelClampWarpOffset = (0, 0, 0)
                mouseLeftPassedToLocalOs = false
                localDragStartPoint = nil
                localDragOriginCGPoint = nil
                localDragThresholdMet = false
                stateMachine.resetLocalDragSeamHysteresis()
            }
            var detachedThread: EventTapRunLoopThread?
            if stopThread {
                detachedThread = eventTapThread
                eventTapThread = nil
            }
            return (running, oldMode, detachedThread)
        }
        if let threadToStop {
            threadToStop.stop(waitForExit: waitForThreadExit)
        }
        isTapActive = false
        if clearKeyState {
            controlledDragStartPoint = nil
            controlledDragOriginCGPoint = nil
            controlledDragThresholdMet = false
            controlledDragGestureId = 0
            resumedReverseSourceCandidate = nil
            isInboundRemoteFileDragActive = false
            remoteLeftMouseDownInjectedToOs = false
            dragMonitor.cancelActiveGesture()
        }
        if wasRunning {
            AppLogger.shared.info("Soft KVM CGEventTap 已停止（原模式: \(prevMode)）", category: .peer)
        }
    }

    // MARK: - CGEventTap 核心事件路由（独立 .userInteractive RunLoop 线程，细粒度 tapStateLock 零主线程耦合）

    nonisolated private func handleTapEventOffMain(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        // CRITICAL: 无条件放行由本应用注入的事件（magic tag 0x4D494453 "MIDS"），杜绝自反馈循环
        if event.getIntegerValueField(.eventSourceUserData) == SoftKvmWireConstants.selfInjectedMagicTag {
            return Unmanaged.passUnretained(event)
        }

        let tapStartUptime = ProcessInfo.processInfo.systemUptime
        return withTapStateLock {
            guard eventTap != nil || type == .tapDisabledByTimeout || type == .tapDisabledByUserInput else {
                return Unmanaged.passUnretained(event)
            }
            defer {
                let elapsedMs = (ProcessInfo.processInfo.systemUptime - tapStartUptime) * 1000.0
                if elapsedMs >= 25.0 && (tapStartUptime - lastSlowTapWarnUptime) >= 2.0 {
                    lastSlowTapWarnUptime = tapStartUptime
                    let stateLabel = stateMachine.state.logLabel
                    let typeRaw = type.rawValue
                    DispatchQueue.main.async {
                        AppLogger.shared.warning(
                            String(format: "Soft KVM CGEventTap 回调慢帧: %.1fms (type=%u, state=%@)", elapsedMs, typeRaw, stateLabel),
                            category: .peer
                        )
                    }
                }
            }

            if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
                cancelWheelPlaybackLocked()
                if let tap = eventTap {
                    CGEvent.tapEnable(tap: tap, enable: true)
                }
                let reason = (type == .tapDisabledByTimeout) ? "timeout" : "userInput"
                let tapEnabled = eventTap.map { CGEvent.tapIsEnabled(tap: $0) } ?? false
                let axTrusted = cachedAccessibilityTrusted
                let needsFallback = (!axTrusted || !tapEnabled) && (stateMachine.state.isPooledRemoteFocus || isMouseDissociated)
                if needsFallback {
                    let fallbackReason = !axTrusted ? "ax_untrusted" : "event_tap_disabled_\(reason)"
                    restoreLocalCursorSafelyOffMain(warpTo: nil)
                    DispatchQueue.main.async { [weak self] in
                        AppLogger.shared.warning(
                            "Soft KVM CGEventTap 恢复失败（reason=\(reason), axTrusted=\(axTrusted), tapEnabled=\(tapEnabled)），立即执行光标捕获安全回退",
                            category: .peer
                        )
                        self?.triggerCursorCaptureSafetyFallback(reason: fallbackReason, fromEventTap: false)
                    }
                    return Unmanaged.passUnretained(event)
                }
                reconcileModifiersAfterTapRecoveryOffMain()
                DispatchQueue.main.async { [weak self] in
                    if !tapEnabled {
                        self?.probeAccessibilityTrustedAsync(trigger: "tap_disabled_\(reason)") { [weak self] trusted in
                            guard let self, !trusted else { return }
                            let snap = self.withTapStateLock { (self.stateMachine.state.isPooledRemoteFocus, self.isMouseDissociated) }
                            if snap.0 || snap.1 {
                                self.triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
                            } else {
                                self.reconcilePermissionRefreshTimer()
                                self.reconcileEventTap()
                            }
                        }
                    }
                    AppLogger.shared.warning("Soft KVM CGEventTap 被系统暂停（\(reason)），已自动恢复", category: .peer)
                }
                return Unmanaged.passUnretained(event)
            }

            if wheelPlaybackTimer != nil {
                switch type {
                case .leftMouseDown, .rightMouseDown, .otherMouseDown, .flagsChanged, .keyDown:
                    cancelWheelPlaybackLocked()
                default: break
                }
            }
            if case .local = currentTapMode,
               type == .leftMouseDown || type == .rightMouseDown || type == .otherMouseDown {
                return Unmanaged.passUnretained(event)
            }
            // 记录真实本地物理键鼠输入时间戳，供 `.locked` 态下防对端 `auto_pool` 无故抢焦点使用
            switch type {
            case .mouseMoved, .leftMouseDown, .leftMouseUp, .leftMouseDragged,
                 .rightMouseDown, .rightMouseUp, .rightMouseDragged,
                 .otherMouseDown, .otherMouseUp, .otherMouseDragged,
                 .keyDown, .keyUp, .flagsChanged:
                stateMachine.recordLocalPhysicalInput(nowMs: currentStateMachineNowMsOffMain())
            case .scrollWheel:
                if classifyScrollWheelInPooledLocalFocusOffMain(
                    event: event,
                    nowMonoUs: PeerClockSync.monotonicNowUs()
                ) == .evaluateAsPhysicalAction {
                    stateMachine.recordLocalPhysicalInput(nowMs: currentStateMachineNowMsOffMain())
                }
            default:
                break
            }

            // 最高优先级前置拦截：实屏校准态（及刚退出校准等待配对 keyUp 期间）单按 ESC 100% 截停，零泄漏给本机或对端
            if !cachedIsRecordingCustomTrigger && (type == .keyDown || type == .keyUp) {
                let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                let isKeyDown = (type == .keyDown)
                let isAutorepeat = isKeyDown && (event.getIntegerValueField(.keyboardEventAutorepeat) != 0)
                let escDecision = calibrationEscInterceptor.handleKeyEvent(
                    keyCode: keyCode,
                    isKeyDown: isKeyDown,
                    isAutorepeat: isAutorepeat,
                    isCalibrationActive: isCalibrationSessionActive,
                    nowMs: currentUptimeMsOffMain()
                )
                switch escDecision {
                case .passThrough:
                    break
                case .swallowOnly:
                    return nil
                case .swallowAndExitCalibration:
                    DispatchQueue.main.async { [weak self] in
                        guard let self else { return }
                        self.scheduleCalibrationEscPendingUpFallback()
                        self.calibrationController?.handleSingleEscapeExit()
                    }
                    return nil
                case .swallowAndRefreshTap:
                    DispatchQueue.main.async { [weak self] in
                        guard let self else { return }
                        self.calibrationEscPendingUpFallbackWorkItem?.cancel()
                        self.calibrationEscPendingUpFallbackWorkItem = nil
                        self.updateEventTapState()
                    }
                    return nil
                }
            }

            if type == .scrollWheel && !stateMachine.state.isPooled && !isCalibrationSessionActive {
                return handleLocalWheelLocked(event)
            }
            guard effectiveEnabledOffMain, !cachedIsRecordingCustomTrigger else {
                return Unmanaged.passUnretained(event)
            }

            // 跨机焦点态下：若亮度键接管已启用，将裸/Shift F14/F15 放行给下层 CGSessionEventTap (VolumeKeyInterceptor)，
            // 避免 .cghidEventTap 将其当普通 0x32 HID 键发往对端而绕过 0x16 DisplayBrightnessStep。
            if !isCalibrationSessionActive && (type == .keyDown || type == .keyUp) {
                let rawKeyCode = event.getIntegerValueField(.keyboardEventKeycode)
                if rawKeyCode == BrightnessKeyMapper.keyCodeF14 || rawKeyCode == BrightnessKeyMapper.keyCodeF15 {
                    let keyCode16 = UInt16(truncatingIfNeeded: rawKeyCode)
                    if type == .keyUp {
                        if passedThroughBrightnessKeyCodes.remove(keyCode16) != nil {
                            localModifierFlags = event.flags
                            localHeldKeyCodes.remove(keyCode16)
                            return Unmanaged.passUnretained(event)
                        }
                    } else if stateMachine.state.isPooledRemoteFocus && cachedPassThroughCrossedBrightnessKeys {
                        let mods = BrightnessKeyMapper.extractModifiers(from: event.flags)
                        if !mods.contains(.option) && !mods.contains(.command) && !mods.contains(.control) {
                            passedThroughBrightnessKeyCodes.insert(keyCode16)
                            localModifierFlags = event.flags
                            return Unmanaged.passUnretained(event)
                        }
                    }
                }
            }

            // Phase 3 RustSynergyBridge: 转发真实物理 HID 事件至 Rust 对称引擎（零 Carbon IPC 阻塞）
            if cachedKvmEngineBackend == .rustCoreV3, let bridge = cachedRustSynergyBridge {
                if type == .keyDown || type == .keyUp || type == .flagsChanged {
                    DispatchQueue.main.async { [weak self] in
                        self?.probeSecureEventInputBoundaryAsync(minIntervalSec: 0.25)
                    }
                }
                if let localHid = makeLocalHidEvent(type: type, event: event) {
                    _ = bridge.onLocalHidEvent(localHid)
                }
            }

            // 全对称顶层快捷键与紧急退出拦截（方案 A：单快捷键锁屏，隐藏 3×Esc 紧急收回）
            if !isCalibrationSessionActive {
                if type == .keyUp {
                    let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                    if suppressedToggleKeyCodes.remove(keyCode) != nil {
                        localModifierFlags = event.flags
                        localHeldKeyCodes.remove(keyCode)
                        keysPassedToLocalOs.remove(keyCode)
                        forwardedRemoteKeyCodes.remove(keyCode)
                        return nil
                    }
                } else if type == .keyDown {
                    let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                    let isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
                    if suppressedToggleKeyCodes.contains(keyCode) && isRepeat {
                        return nil
                    }

                    // 任意合体态或挂起拖拽下 3×Esc 紧急释放
                    if keyCode == UInt16(kVK_Escape),
                       (stateMachine.state.isPooled || suspendedReverseSourceDragSM.isSuspended || reverseInboundDragSM.isActive) {
                        let hadActiveDrag = hasActiveCrossDeviceDragOffMain
                        let reclaimEffects = stateMachine.handleLocalEscapePress(
                            isRepeat: isRepeat,
                            nowMs: currentStateMachineNowMsOffMain(),
                            initiatorHostId: localHostIdCached,
                            initiatorOs: "macos",
                            hasActiveDrag: hadActiveDrag,
                            epochNowMs: currentCanonicalEpochNowMsOffMain()
                        )
                        if !reclaimEffects.isEmpty {
                            // 立即恢复光标与停止保活，避免等待主线程期间残留解耦态
                            keepalivePumpBox.update(encodedKeepalive: nil)
                            restoreLocalCursorSafelyOffMain(warpTo: nil)
                            DispatchQueue.main.async { [weak self] in
                                guard let self else { return }
                                self.abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
                                self.abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
                                self.abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
                                self.applyEffects(reclaimEffects, fromEventTap: false)
                            }
                            return nil
                        }
                    }

                    // 单一主快捷键（方案 A：池中锁定/解锁当前屏；收回后重新入池）
                    if cachedToggleHotkey.matches(keyCode: keyCode, modifierFlags: event.flags) {
                        if isRepeat {
                            return nil
                        }
                        localModifierFlags = event.flags
                        localHeldKeyCodes.insert(keyCode)
                        suppressedToggleKeyCodes.insert(keyCode)
                        let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPointOffMain()
                        let nowMs = currentStateMachineNowMsOffMain()
                        DispatchQueue.main.async { [weak self] in
                            self?.executeToggleCrossingMode(cursor: cursor, nowMs: nowMs, fromEventTap: false)
                        }
                        return nil
                    }
                }
            }

            switch stateMachine.state {
            case .crossedToPeer:
                return handleEventWhileCrossedOffMain(type: type, event: event)

            case .locked, .armedLocal, .controlledByPeer, .blockedNoPeerDisplay:
                return handleEventWhileLocalOffMain(type: type, event: event)
            }
        }
    }

    // MARK: - 本地焦点态（Locked / PooledLocalFocus）对称事件处理（双鼠 MotionLease 吞噬与无跳变重绑 + 双盘 UnifiedKeyMergeQueue）

    nonisolated private func handleEventWhileLocalOffMain(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        // 实屏校准期：异步派发至主线程校准控制器（严禁在 Tap 线程同步调主线程或 AppKit）
        if isCalibrationSessionActive && !cachedCalibrationUsesDirectAppKit {
            switch type {
            case .leftMouseDown:
                let loc = event.location
                lastLocalCursorPoint = loc
                DispatchQueue.main.async { [weak self] in
                    guard let self, let cal = self.calibrationController else { return }
                    if cal.shouldPassThroughDonePill(at: loc) {
                        self.withTapStateLock { self.calibrationDonePillMouseDownActive = true }
                        return
                    }
                    if let clampedStart = cal.handleLeftMouseDown(at: loc, isRemoteInjected: false) {
                        self.withTapStateLock {
                            self.lastLocalCursorPoint = clampedStart
                            self.cachedCalibrationSeamDragging = true
                        }
                    }
                }
                if !calibrationIsDriver {
                    return Unmanaged.passUnretained(event)
                }

            case .leftMouseUp:
                let loc = event.location
                lastLocalCursorPoint = loc
                if calibrationDonePillMouseDownActive {
                    calibrationDonePillMouseDownActive = false
                    return Unmanaged.passUnretained(event)
                }
                let wasDragging = cachedCalibrationSeamDragging
                cachedCalibrationSeamDragging = false
                DispatchQueue.main.async { [weak self] in
                    _ = self?.calibrationController?.handleLeftMouseUp(isRemoteInjected: false)
                }
                if wasDragging {
                    return nil
                }
                if !calibrationIsDriver {
                    return Unmanaged.passUnretained(event)
                }

            case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
                if calibrationDonePillMouseDownActive && type == .leftMouseDragged {
                    return Unmanaged.passUnretained(event)
                }
                if cachedCalibrationSeamDragging {
                    let dx = Double(event.getIntegerValueField(.mouseEventDeltaX))
                    let dy = Double(event.getIntegerValueField(.mouseEventDeltaY))
                    DispatchQueue.main.async { [weak self] in
                        guard let self, let cal = self.calibrationController, cal.isSeamDragging else { return }
                        if let nextPt = cal.handleLeftMouseDragged(deltaX: dx, deltaY: dy, isRemoteInjected: false) {
                            self.withTapStateLock { self.lastLocalCursorPoint = nextPt }
                        }
                    }
                    return nil
                }
                if !calibrationIsDriver {
                    let loc = event.location
                    lastLocalCursorPoint = loc
                    DispatchQueue.main.async { [weak self] in
                        self?.calibrationController?.handleCursorMoved(cgPoint: loc, isRemoteInjected: false)
                    }
                    return Unmanaged.passUnretained(event)
                }

            default:
                break
            }
        }

        // 独立 Locked 态（非校准）：仅跟踪修饰键/按键状态并 100% 放行
        if !stateMachine.state.isPooledLocalFocus && !isCalibrationSessionActive {
            switch type {
            case .flagsChanged:
                let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                localModifierFlags = event.flags
                if let isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) {
                    if isDown {
                        localHeldKeyCodes.insert(keyCode)
                        keysPassedToLocalOs.insert(keyCode)
                    } else {
                        localHeldKeyCodes.remove(keyCode)
                        keysPassedToLocalOs.remove(keyCode)
                    }
                }
            case .keyDown:
                let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                localModifierFlags = event.flags
                localHeldKeyCodes.insert(keyCode)
                keysPassedToLocalOs.insert(keyCode)
            case .keyUp:
                let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
                localModifierFlags = event.flags
                localHeldKeyCodes.remove(keyCode)
                keysPassedToLocalOs.remove(keyCode)
            default:
                break
            }
            return Unmanaged.passUnretained(event)
        }

        // PooledLocalFocus 键盘事件 -> 双键盘 UnifiedKeyMergeQueue + PerSourceKeyTracker
        if stateMachine.state.isPooledLocalFocus && !isCalibrationSessionActive {
            switch type {
            case .flagsChanged, .keyDown, .keyUp:
                return handleLocalPhysicalKeyInPooledLocalFocusOffMain(type: type, event: event)
            default:
                break
            }
        }

        // PooledLocalFocus 物理鼠标/触控板事件 -> 双鼠 MotionLease 仲裁
        var localMouseUnifiedTsUs: Int64?
        if stateMachine.state.isPooledLocalFocus && !isCalibrationSessionActive {
            switch type {
            case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged,
                 .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp,
                 .otherMouseDown, .otherMouseUp, .scrollWheel:
                guard let grantedTsUs = evaluateLocalMouseMotionLeaseInPooledLocalFocusOffMain(type: type, event: event) else {
                    return nil
                }
                localMouseUnifiedTsUs = grantedTsUs
                if !perSourceKeys.heldModifiers(for: .remote).isEmpty {
                    let unionMods = perSourceKeys.unionHeldModifiers()
                    event.flags = HidKeyMap.synthesizeEventFlags(
                        heldHidModifiers: unionMods,
                        capsLockOn: remoteCapsLockOn
                    )
                }
            default:
                break
            }
        }

        switch type {
        case .flagsChanged:
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            localModifierFlags = event.flags
            if let isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) {
                if isDown {
                    localHeldKeyCodes.insert(keyCode)
                    keysPassedToLocalOs.insert(keyCode)
                } else {
                    localHeldKeyCodes.remove(keyCode)
                    keysPassedToLocalOs.remove(keyCode)
                }
            }
            return Unmanaged.passUnretained(event)

        case .keyDown:
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            localModifierFlags = event.flags
            localHeldKeyCodes.insert(keyCode)
            keysPassedToLocalOs.insert(keyCode)
            return Unmanaged.passUnretained(event)

        case .keyUp:
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            localModifierFlags = event.flags
            localHeldKeyCodes.remove(keyCode)
            keysPassedToLocalOs.remove(keyCode)
            return Unmanaged.passUnretained(event)

        case .otherMouseDown:
            let btnNum = event.getIntegerValueField(.mouseEventButtonNumber)
            if let btn = KvmMouseButton.fromCGButtonNumber(btnNum) {
                localHeldMouseButtons.insert(btn)
            }
            return Unmanaged.passUnretained(event)

        case .otherMouseUp:
            let btnNum = event.getIntegerValueField(.mouseEventButtonNumber)
            if let btn = KvmMouseButton.fromCGButtonNumber(btnNum) {
                localHeldMouseButtons.remove(btn)
            }
            return Unmanaged.passUnretained(event)

        case .leftMouseDown:
            let loc = event.location
            lastLocalCursorPoint = loc
            injectedCursorPos = loc
            if stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: loc)
            }
            localHeldMouseButtons.insert(.left)
            physicalLeftHeldInRemoteSession = false
            if reverseInboundDragSM.isActive {
                let revEffects = reverseInboundDragSM.handleSafetyAbort(
                    physicalLeftDown: localHeldMouseButtons.contains(.left),
                    localHostId: localHostIdCached
                )
                if !revEffects.isEmpty {
                    DispatchQueue.main.async { [weak self] in
                        self?.executeReverseInboundDragEffects(revEffects, dropPoint: loc, fromEventTap: false)
                    }
                }
            }
            reverseInboundDragSM.handlePhysicalLeftMouseDown()
            sourceDragCancelGeneration &+= 1
            deferredDragSM.handlePhysicalLeftMouseDown()
            mouseLeftPassedToLocalOs = true
            localDragStartPoint = loc
            localDragOriginCGPoint = loc
            localDragThresholdMet = false
            activeDragGestureId &+= 1
            let gestureId = activeDragGestureId
            stateMachine.resetLocalDragSeamHysteresis()
            if !isCalibrationSessionActive {
                DispatchQueue.main.async { [weak self] in
                    self?.dragMonitor.onLocalMouseDown(gestureId: gestureId)
                }
            }
            return Unmanaged.passUnretained(event)

        case .leftMouseUp:
            let loc = event.location
            lastLocalCursorPoint = loc
            injectedCursorPos = loc
            if stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: loc)
            }
            localHeldMouseButtons.remove(.left)
            physicalLeftHeldInRemoteSession = false
            let endedGestureId = activeDragGestureId
            mouseLeftPassedToLocalOs = false
            localDragStartPoint = nil
            localDragOriginCGPoint = nil
            localDragThresholdMet = false
            stateMachine.resetLocalDragSeamHysteresis()
            if reverseInboundDragSM.shouldInterceptLocalLeftDrag {
                let (consumedByReverse, revEffects) = reverseInboundDragSM.handlePhysicalLeftMouseUp(
                    triggerStillHeld: stateMachine.isLocalCrossingChannelOpen,
                    localHostId: localHostIdCached
                )
                if consumedByReverse {
                    if !revEffects.isEmpty {
                        DispatchQueue.main.async { [weak self] in
                            self?.executeReverseInboundDragEffects(revEffects, dropPoint: loc, fromEventTap: false)
                        }
                    }
                    return nil
                }
            }
            if deferredDragSM.handlePhysicalLeftMouseUpWhileLocal() {
                DispatchQueue.main.async { [weak self] in
                    self?.dragMonitor.cancelActiveGesture()
                }
                return nil
            }
            DispatchQueue.main.async { [weak self] in
                self?.dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
            }
            return Unmanaged.passUnretained(event)

        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let nowNs = DispatchTime.now().uptimeNanoseconds
            let eventNs = KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(
                rawTimestamp: event.timestamp,
                nowNs: nowNs
            )
            let dxRaw = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaX))
            let dyRaw = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaY))
            if postWarpDeltaFilter.shouldDrop(dx: dxRaw, dy: dyRaw, eventTimestampNs: eventNs) {
                return nil
            }
            var loc = event.location
            let isPreWarpStaleFrame: Bool
            if returnWarpSpatialFence.isArmed {
                isPreWarpStaleFrame = returnWarpSpatialFence.shouldIgnoreStaleFrame(
                    location: loc,
                    eventTimestampNs: eventNs,
                    nowNs: nowNs
                )
                if !returnWarpSpatialFence.isArmed {
                    returnWarpTimestampNs = 0
                }
            } else if returnWarpTimestampNs > 0 && eventNs > 0 {
                if eventNs < returnWarpTimestampNs {
                    isPreWarpStaleFrame = true
                } else {
                    returnWarpTimestampNs = 0
                    isPreWarpStaleFrame = false
                }
            } else {
                isPreWarpStaleFrame = false
            }

            let isInterceptingReverseDrag = reverseInboundDragSM.shouldInterceptLocalLeftDrag
            let isActiveReverseDrag = reverseInboundDragSM.isActive
            if type == .leftMouseDragged && isInterceptingReverseDrag {
                event.type = .mouseMoved
                event.setDoubleValueField(.mouseEventPressure, value: 0.0)
            }

            if !isPreWarpStaleFrame {
                lastLocalCursorPoint = loc
                injectedCursorPos = loc
                if isInterceptingReverseDrag {
                    // 反向入站拖拽期间严禁污染 mouseLeftPassedToLocalOs 与本地 dragMonitor
                } else if type == .leftMouseDragged {
                    if !mouseLeftPassedToLocalOs {
                        mouseLeftPassedToLocalOs = true
                    }
                    if localDragStartPoint == nil {
                        localDragStartPoint = loc
                    }
                    if !localDragThresholdMet, let start = localDragStartPoint {
                        let dist = hypot(Double(loc.x - start.x), Double(loc.y - start.y))
                        if dist >= 4.0 {
                            localDragThresholdMet = true
                            if !isCalibrationSessionActive {
                                let gId = activeDragGestureId
                                let armed = stateMachine.state.isPooledLocalFocus && stateMachine.isLocalCrossingChannelOpen
                                DispatchQueue.main.async { [weak self] in
                                    self?.dragMonitor.onLocalDragThresholdMet(
                                        gestureId: gId,
                                        isTriggerArmed: armed
                                    )
                                }
                            }
                        }
                    }
                } else if type == .mouseMoved && mouseLeftPassedToLocalOs {
                    let endedGestureId = activeDragGestureId
                    mouseLeftPassedToLocalOs = false
                    localDragStartPoint = nil
                    localDragOriginCGPoint = nil
                    localDragThresholdMet = false
                    stateMachine.resetLocalDragSeamHysteresis()
                    DispatchQueue.main.async { [weak self] in
                        self?.dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
                    }
                }
            }

            if stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: lastLocalCursorPoint)
            }
            if !isPreWarpStaleFrame && isCalibrationSessionActive && !cachedCalibrationUsesDirectAppKit {
                DispatchQueue.main.async { [weak self] in
                    self?.calibrationController?.handleCursorMoved(cgPoint: loc, isRemoteInjected: false)
                }
            }
            if !isPreWarpStaleFrame && !isCalibrationSessionActive {
                if cachedOverlayHasActiveDragBadge || hasActiveCrossDeviceDragOffMain || localDragThresholdMet {
                    DispatchQueue.main.async { [weak self] in
                        guard let self, self.overlay.hasActiveDragBadge else { return }
                        self.overlay.updateCursorPosition(cgPoint: loc)
                    }
                }
                if stateMachine.state.isPooledLocalFocus {
                    updateEdgeGlowOffMain(for: loc, immediateHide: false)
                }
            }
            if !isPreWarpStaleFrame,
               (stateMachine.state.isPooledLocalFocus || (stateMachine.state == .locked && isCalibrationSessionActive && !cachedCalibrationUsesDirectAppKit)),
               let ctx = cachedKvmContext {
                var dx = Double(dxRaw)
                var dy = Double(dyRaw)
                if lastBezelClampWarpOffset.atNs > 0 {
                    if nowNs > lastBezelClampWarpOffset.atNs && (nowNs - lastBezelClampWarpOffset.atNs) <= 20_000_000 {
                        let unaccelDX = event.getIntegerValueField(Self.cgEventUnacceleratedPointerMovementX)
                        let unaccelDY = event.getIntegerValueField(Self.cgEventUnacceleratedPointerMovementY)
                        if unaccelDX != 0 || unaccelDY != 0 {
                            dx = Double(unaccelDX)
                            dy = Double(unaccelDY)
                        } else {
                            dx -= lastBezelClampWarpOffset.dx
                            dy -= lastBezelClampWarpOffset.dy
                        }
                    }
                    lastBezelClampWarpOffset = (0, 0, 0)
                }
                let isLocalDragging = ((type == .leftMouseDragged) && localDragThresholdMet) || isActiveReverseDrag
                let rawLocBeforeClamp = loc
                pendingCrossOriginCursor = loc
                pendingCrossOriginDelta = CGVector(dx: dx, dy: dy)
                let crossUnifiedTsUs = localMouseUnifiedTsUs ?? localMonoToUnifiedUsOffMain(PeerClockSync.monotonicNowUs())
                let effects = stateMachine.handleLocalCursorMove(
                    to: loc,
                    delta: CGVector(dx: dx, dy: dy),
                    context: ctx,
                    nowMs: currentStateMachineNowMsOffMain(),
                    isLocalDragging: isLocalDragging,
                    unifiedTsUs: crossUnifiedTsUs,
                    leaseOwnerHostId: localHostIdCached,
                    heldButtonsMask: buttonsMaskOffMain(from: localHeldMouseButtons),
                    epochNowMs: currentCanonicalEpochNowMsOffMain()
                )
                if !effects.isEmpty {
                    applyTapEffectsOffMain(effects)
                    pendingCrossOriginCursor = nil
                    for fx in effects {
                        if case .clampLocalCursorToBezel(let bezelTarget) = fx {
                            let clamped = clampToActiveLocalDisplaysOffMain(bezelTarget)
                            loc = clamped
                            event.location = clamped
                            lastBezelClampWarpOffset = (
                                dx: Double(clamped.x - rawLocBeforeClamp.x),
                                dy: Double(clamped.y - rawLocBeforeClamp.y),
                                atNs: DispatchTime.now().uptimeNanoseconds
                            )
                        }
                    }
                    if stateMachine.state.isCrossedToPeer {
                        return nil
                    }
                } else {
                    pendingCrossOriginCursor = nil
                }
            }
            return Unmanaged.passUnretained(event)

        case .rightMouseDown:
            let loc = event.location
            lastLocalCursorPoint = loc
            injectedCursorPos = loc
            localHeldMouseButtons.insert(.right)
            if stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: loc)
            }
            return Unmanaged.passUnretained(event)

        case .rightMouseUp:
            let loc = event.location
            lastLocalCursorPoint = loc
            injectedCursorPos = loc
            localHeldMouseButtons.remove(.right)
            if stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: loc)
            }
            return Unmanaged.passUnretained(event)

        case .scrollWheel:
            if event.getIntegerValueField(.eventSourceUnixProcessID) == 0,
               stateMachine.state.isPooledLocalFocus || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: event.location)
            }
            return handleLocalWheelLocked(event)

        default:
            return Unmanaged.passUnretained(event)
        }
    }

    // MARK: - 远端焦点态（PooledRemoteFocus）事件捕获与 0x32 v2 压缩二进制转发（100% 独立 Tap 线程原地完成）

    nonisolated private func handleEventWhileCrossedOffMain(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        let nowMs = currentStateMachineNowMsOffMain()
        let nowMsDouble = currentUptimeMsDoubleOffMain()
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let clockSnap = peerConnection.clockSyncSnapshot
        let eventMonoUs = PeerClockSync.cgEventTimestampToMonoUs(event.timestamp, nowMonoUs: nowMonoUs)
        let eventUnifiedTsUs = localMonoToUnifiedUsOffMain(eventMonoUs, clockSnap: clockSnap)

        switch type {
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let nowNs = DispatchTime.now().uptimeNanoseconds
            reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: capturedAnchorCenter)
            let eventNs = KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(
                rawTimestamp: event.timestamp,
                nowNs: nowNs
            )
            if let queueDelayMs = telemetryTracker.recordMouseMoveEvent(eventTimestampNs: eventNs, nowNs: nowNs),
               queueDelayMs >= 30.0,
               (lastTapQueueWarnNs == 0 || (nowNs >= lastTapQueueWarnNs && (nowNs - lastTapQueueWarnNs) >= 1_500_000_000)) {
                lastTapQueueWarnNs = nowNs
                let phase = lastMainThreadPhase
                let phaseNs = lastMainThreadPhaseUptimeNs
                let phaseAgeMs: Double = (phaseNs > 0 && nowNs >= phaseNs)
                    ? Double(nowNs - phaseNs) / 1_000_000.0
                    : -1.0
                let stateLabel = stateMachine.state.logLabel
                let poolModeLabel = stateMachine.ledger.poolMode.logLabel
                let armedOnRemote = stateMachine.isEffectiveCrossingArmedOnRemote
                DispatchQueue.main.async {
                    AppLogger.shared.warning(
                        String(
                            format: "Soft KVM 跨屏 tapQ 偏高: tapQ=%.1fms state=%@ poolMode=%@ armedOnRemote=%d lastMainThreadPhase=%@ phaseAgeMs=%.1f",
                            queueDelayMs,
                            stateLabel,
                            poolModeLabel,
                            armedOnRemote ? 1 : 0,
                            "\(phase)",
                            phaseAgeMs
                        ),
                        category: .peer
                    )
                }
            }

            let location = event.location
            lastObservedCrossedCursorLocation = location
            let nowUptime = ProcessInfo.processInfo.systemUptime
            let isDeferredDragActive = hasActiveParkedSourceDragOffMain
            if case .crossedToPeer(let expectedSessionId) = stateMachine.state,
               KvmCursorDriftGuard.shouldExecuteDriftReassert(
                   hasActiveDeferredDrag: isDeferredDragActive,
                   nonDragReassertCount: nonDragDriftReassertCount
               ),
               cursorDriftGuard.shouldReassert(
                   eventLocation: location,
                   nowUptime: nowUptime,
                   hasActiveDeferredDrag: isDeferredDragActive
               ) {
                DispatchQueue.main.async { [weak self] in
                    guard let self else { return }
                    let shouldProceed: (isDeferred: Bool, warpTarget: CGPoint?)? = self.withTapStateLock {
                        guard self.stateMachine.state == .crossedToPeer(sessionId: expectedSessionId) else {
                            return nil
                        }
                        let isDeferredDrag = self.hasActiveParkedSourceDragOffMain
                        guard KvmCursorDriftGuard.shouldExecuteDriftReassert(
                            hasActiveDeferredDrag: isDeferredDrag,
                            nonDragReassertCount: self.nonDragDriftReassertCount
                        ) else {
                            return nil
                        }
                        if !isDeferredDrag {
                            self.nonDragDriftReassertCount += 1
                        }
                        if let tap = self.eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                            CGEvent.tapEnable(tap: tap, enable: true)
                        }
                        let warpTarget = KvmCursorDriftGuard.reassertWarpTarget(
                            lastParkingPoint: self.activeSourceDragSafeParkPointOffMain ?? self.lastParkingPoint,
                            hasActiveDeferredDrag: isDeferredDrag
                        )
                        return (isDeferredDrag, warpTarget)
                    }
                    guard let info = shouldProceed else { return }
                    guard self.reassertCrossedCursorCapture(warpTo: info.warpTarget) else {
                        return
                    }
                    let logNow = ProcessInfo.processInfo.systemUptime
                    if (logNow - self.lastCursorDriftLogUptime) >= 1.0 {
                        self.lastCursorDriftLogUptime = logNow
                        let modeNote = info.isDeferred ? "dragPark" : "onceOnly"
                        AppLogger.shared.info(
                            "Soft KVM 检测到跨屏光标坐标漂移，已异步重申光标捕获 (session=#\(expectedSessionId), mode=\(modeNote))",
                            category: .peer
                        )
                    }
                }
            }

            // 原生 1:1 未缩放脉冲采集（CGEventField 170/171），严格遵守 §5.2.1 能力门禁：
            // 仅在对端本次连接已声明支持 rawUnscaledMouseDeltaSupported 且使用原生 v2 时发送未缩放增量并置 0x0040；
            // 旧版对端或触控板一律安全回退 .mouseEventDeltaX/Y 且不置 0x0040。
            let rawDX = Int32(clamping: event.getIntegerValueField(Self.cgEventUnacceleratedPointerMovementX))
            let rawDY = Int32(clamping: event.getIntegerValueField(Self.cgEventUnacceleratedPointerMovementY))
            let scaledDX = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaX))
            let scaledDY = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaY))
            let canSendRawUnscaled = cachedPeerIsConnected
                && peerConnection.peerSupportsSymmetricV2
                && cachedPeerSupportsRawUnscaledMouseDelta
            let dx: Int32
            let dy: Int32
            let isRawUnscaled: Bool
            if canSendRawUnscaled && (rawDX != 0 || rawDY != 0) {
                dx = rawDX
                dy = rawDY
                isRawUnscaled = true
            } else if scaledDX != 0 || scaledDY != 0 {
                dx = scaledDX
                dy = scaledDY
                isRawUnscaled = false
            } else {
                dx = 0
                dy = 0
                isRawUnscaled = false
            }

            if !firstFrameSamplesLogged,
               case .crossedToPeer(let expectedSid) = stateMachine.state,
               firstFrameSamplesSessionId == expectedSid,
               firstFrameSamples.count < 8 {
                let dtMs: Double
                if enterWarpTimestampNs == 0 {
                    dtMs = 0
                } else if eventNs >= enterWarpTimestampNs {
                    dtMs = Double(eventNs - enterWarpTimestampNs) / 1_000_000.0
                } else {
                    dtMs = -Double(enterWarpTimestampNs - eventNs) / 1_000_000.0
                }
                firstFrameSamples.append(CrossedFirstFrameSample(
                    dtFromWarpMs: dtMs,
                    dx: dx,
                    dy: dy,
                    loc: location
                ))
            }
            if postWarpDeltaFilter.shouldDrop(dx: dx, dy: dy, eventTimestampNs: eventNs) {
                droppedPostWarpFrameCount += 1
                if loggedPostEnterSpikeDropCountInSession < 2 {
                    loggedPostEnterSpikeDropCountInSession += 1
                    let dropIdx = loggedPostEnterSpikeDropCountInSession
                    let priorDissoc = hadPriorPeerLeaseDissociationInSession
                    let dtMs: Double = (enterWarpTimestampNs > 0 && eventNs >= enterWarpTimestampNs)
                        ? Double(eventNs - enterWarpTimestampNs) / 1_000_000.0
                        : 0.0
                    let sid = stateMachine.activeSessionId ?? 0
                    DispatchQueue.main.async {
                        AppLogger.shared.info(
                            "Soft KVM 熔断丢弃跨入伪跳变帧 (session=#\(sid), dropIdx=\(dropIdx), dt=+\(String(format: "%.1f", dtMs))ms, d=(\(dx),\(dy)), priorPeerDissoc=\(priorDissoc))",
                            category: .peer
                        )
                    }
                }
                return nil
            }
            if dx != 0 || dy != 0 {
                // 双鼠 MotionLease 源头抑制：若对端物理鼠正在持锁运动，静默吞掉不发跨网 0x32 包
                if !isCalibrationSessionActive {
                    let leaseDecision = tryAcquireLocalLeaseInRemoteFocusOffMain(
                        eventUnifiedTsUs: eventUnifiedTsUs,
                        nowMonoUs: nowMonoUs,
                        buttonsMaskAfter: buttonsMaskOffMain(from: localHeldMouseButtons),
                        isPhysicalAction: true
                    )
                    if leaseDecision.isSwallowed {
                        return nil
                    }
                    if case .granted(let isNewLease, _, _) = leaseDecision, isNewLease {
                        DispatchQueue.main.async { [weak self] in
                            self?.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: true, fromEventTap: false)
                        }
                    }
                }
                if pollingController.recordMouseActivity(atMs: nowMs) != nil {
                    applyActivePollingWindowOffMain()
                }
                // 严禁混装 rawUnscaledMouseDelta：若待发送缓冲的标志位与当前帧不同，先立即 flush 旧缓冲
                if mouseCoalescer.hasPending,
                   let prevRaw = pendingMouseIsRawUnscaled,
                   prevRaw != isRawUnscaled,
                   let flushedPending = mouseCoalescer.flush(atMs: nowMsDouble) {
                    let prevTs = pendingMouseCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                    pendingMouseCoalesceUnifiedTsUs = nil
                    pendingMouseIsRawUnscaled = nil
                    transmitTimedInputEventsOffMain(
                        [(.mouseMove(dx: flushedPending.dx, dy: flushedPending.dy), prevTs)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble,
                        mouseFlushSource: .immediate,
                        rawUnscaledMouseDelta: prevRaw
                    )
                }
                if pollingController.activeWindowMs == 0.0 {
                    var outEvents: [(event: KvmInputEvent, unifiedTsUs: Int64)] = []
                    if let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                        let sumDx = Int32(clamping: Int64(pendingMove.dx) + Int64(dx))
                        let sumDy = Int32(clamping: Int64(pendingMove.dy) + Int64(dy))
                        let ts = pendingMouseCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                        pendingMouseCoalesceUnifiedTsUs = nil
                        pendingMouseIsRawUnscaled = nil
                        outEvents.append((.mouseMove(dx: sumDx, dy: sumDy), ts))
                    } else {
                        pendingMouseIsRawUnscaled = nil
                        outEvents.append((.mouseMove(dx: dx, dy: dy), eventUnifiedTsUs))
                    }
                    if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowMsDouble) {
                        let ts = pendingWheelCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                        pendingWheelCoalesceUnifiedTsUs = nil
                        outEvents.append((.mouseWheel(
                            dx: coalescedWheel.wireX,
                            dy: coalescedWheel.wireY,
                            isContinuous: coalescedWheel.isContinuous
                        ), ts))
                    }
                    transmitTimedInputEventsOffMain(
                        outEvents,
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble,
                        mouseFlushSource: .push,
                        rawUnscaledMouseDelta: isRawUnscaled
                    )
                    if wheelCoalescer.hasPending {
                        scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
                    } else {
                        disarmCoalesceTimerOffMain()
                    }
                } else {
                    if pendingMouseCoalesceUnifiedTsUs == nil {
                        pendingMouseCoalesceUnifiedTsUs = eventUnifiedTsUs
                    }
                    pendingMouseIsRawUnscaled = isRawUnscaled
                    if let coalesced = mouseCoalescer.push(dx: dx, dy: dy, atMs: nowMsDouble) {
                        let moveTs = pendingMouseCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                        pendingMouseCoalesceUnifiedTsUs = nil
                        pendingMouseIsRawUnscaled = nil
                        var outEvents: [(event: KvmInputEvent, unifiedTsUs: Int64)] = [(.mouseMove(dx: coalesced.dx, dy: coalesced.dy), moveTs)]
                        if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowMsDouble) {
                            let wheelTs = pendingWheelCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                            pendingWheelCoalesceUnifiedTsUs = nil
                            outEvents.append((.mouseWheel(
                                dx: coalescedWheel.wireX,
                                dy: coalescedWheel.wireY,
                                isContinuous: coalescedWheel.isContinuous
                            ), wheelTs))
                        }
                        transmitTimedInputEventsOffMain(
                            outEvents,
                            nowMs: nowMs,
                            nowMsDouble: nowMsDouble,
                            mouseFlushSource: .push,
                            rawUnscaledMouseDelta: isRawUnscaled
                        )
                        scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
                    } else {
                        if !mouseCoalescer.hasPending {
                            pendingMouseIsRawUnscaled = nil
                            pendingMouseCoalesceUnifiedTsUs = nil
                        }
                        scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
                    }
                }
            }
            if !firstFrameSamplesLogged,
               let sid = firstFrameSamplesSessionId,
               firstFrameSamples.count >= 8 {
                firstFrameSamplesLogged = true
                let summaryLine = formatFirstFramesSummaryOffMain(
                    sessionId: sid,
                    rawFrames: firstFrameSamples,
                    wireMoves: firstWireMoves,
                    droppedCount: droppedPostWarpFrameCount
                )
                DispatchQueue.main.async {
                    AppLogger.shared.info(summaryLine, category: .peer)
                }
            }
            return nil

        case .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp, .otherMouseDown, .otherMouseUp:
            reconcileModifiersFromHardwareMouseEventOffMain(event, cursor: capturedAnchorCenter)
            telemetryTracker.recordButtonEvent()
            let (button, isDown) = decodeMouseButtonEventOffMain(type: type, event: event)
            if let button {
                var candidateHeld = localHeldMouseButtons
                if isDown {
                    candidateHeld.insert(button)
                } else {
                    candidateHeld.remove(button)
                }
                if !isCalibrationSessionActive {
                    let leaseDecision = tryAcquireLocalLeaseInRemoteFocusOffMain(
                        eventUnifiedTsUs: eventUnifiedTsUs,
                        nowMonoUs: nowMonoUs,
                        buttonsMaskAfter: buttonsMaskOffMain(from: candidateHeld),
                        isPhysicalAction: isDown
                    )
                    if leaseDecision.isSwallowed {
                        if !isDown {
                            localHeldMouseButtons.remove(button)
                            if button == .left { physicalLeftHeldInRemoteSession = false }
                        }
                        return nil
                    }
                    if case .granted(let isNewLease, _, _) = leaseDecision, isNewLease {
                        DispatchQueue.main.async { [weak self] in
                            self?.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: true, fromEventTap: false)
                        }
                    }
                }

                if isDown {
                    localHeldMouseButtons.insert(button)
                    if button == .left {
                        physicalLeftHeldInRemoteSession = true
                    }
                } else {
                    localHeldMouseButtons.remove(button)
                    if button == .left {
                        physicalLeftHeldInRemoteSession = false
                    }
                }
                if button == .left && isDown {
                    reverseInboundDragSM.handlePhysicalLeftMouseDown()
                }
                if button == .left && !isDown {
                    if reverseInboundDragSM.consumePhysicalLeftMouseUpWhileCrossed() {
                        return nil
                    }
                    if deferredDragSM.hasActiveSession || deferredDragSM.consumeNextPhysicalLeftUp {
                        if deferredDragSM.hasActiveSession,
                           let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                            let moveTs = pendingMouseCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                            pendingMouseCoalesceUnifiedTsUs = nil
                            let flushedRaw = pendingMouseIsRawUnscaled ?? false
                            pendingMouseIsRawUnscaled = nil
                            disarmCoalesceTimerOffMain()
                            transmitTimedInputEventsOffMain(
                                [(.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy), moveTs)],
                                nowMs: nowMs,
                                nowMsDouble: nowMsDouble,
                                mouseFlushSource: .immediate,
                                rawUnscaledMouseDelta: flushedRaw
                            )
                        }
                        let (consumedByDrag, dragEffects) = deferredDragSM.handlePhysicalLeftMouseUpWhileCrossed(
                            isTriggerStillHeld: stateMachine.isLocalCrossingChannelOpen
                        )
                        if consumedByDrag {
                            mouseLeftPassedToLocalOs = false
                            localDragStartPoint = nil
                            localDragThresholdMet = false
                            stateMachine.resetLocalDragSeamHysteresis()
                            DispatchQueue.main.async { [weak self] in
                                guard let self else { return }
                                self.dragMonitor.cancelActiveGesture()
                                if !dragEffects.isEmpty {
                                    self.executeOutboundDragEffects(dragEffects, fromEventTap: false)
                                }
                            }
                            return nil
                        }
                    }
                    if mouseLeftPassedToLocalOs {
                        let endedGestureId = activeDragGestureId
                        mouseLeftPassedToLocalOs = false
                        localDragStartPoint = nil
                        localDragThresholdMet = false
                        stateMachine.resetLocalDragSeamHysteresis()
                        DispatchQueue.main.async { [weak self] in
                            self?.dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
                        }
                        return Unmanaged.passUnretained(event)
                    }
                }
                if button == .left && isDown && deferredDragSM.hasActiveSession {
                    return nil
                }
                flushPendingMouseDeltaAndTransmitOffMain(
                    additional: [(.mouseButton(button, isDown: isDown), eventUnifiedTsUs)],
                    nowMs: nowMs,
                    nowMsDouble: nowMsDouble
                )
            }
            return nil

        case .scrollWheel:
            if event.getIntegerValueField(.eventSourceUnixProcessID) != 0 {
                return Unmanaged.passUnretained(event)
            }
            telemetryTracker.recordWheelEvent()
            let isContinuous = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
            let isNatural = cachedNaturalScrolling
            let deltaY: Double
            let deltaX: Double
            if isContinuous {
                deltaY = event.getDoubleValueField(.scrollWheelEventPointDeltaAxis1)
                deltaX = event.getDoubleValueField(.scrollWheelEventPointDeltaAxis2)
            } else {
                deltaY = Double(event.getIntegerValueField(.scrollWheelEventDeltaAxis1))
                deltaX = Double(event.getIntegerValueField(.scrollWheelEventDeltaAxis2))
            }
            if let wire = wheelAccumulator.encodeOutgoing(
                deltaX: deltaX,
                deltaY: deltaY,
                isContinuous: isContinuous,
                isNaturalScrolling: isNatural
            ) {
                if !isCalibrationSessionActive {
                    let scrollPhase = event.getIntegerValueField(.scrollWheelEventScrollPhase)
                    let momentumPhase = event.getIntegerValueField(.scrollWheelEventMomentumPhase)
                    let isInertialCoasting = (momentumPhase != 0 && scrollPhase == 0)
                    let leaseDecision = tryAcquireLocalLeaseInRemoteFocusOffMain(
                        eventUnifiedTsUs: eventUnifiedTsUs,
                        nowMonoUs: nowMonoUs,
                        buttonsMaskAfter: buttonsMaskOffMain(from: localHeldMouseButtons),
                        isPhysicalAction: !isInertialCoasting && (wire.wireX != 0 || wire.wireY != 0)
                    )
                    if leaseDecision.isSwallowed {
                        return nil
                    }
                }
                if pendingWheelCoalesceUnifiedTsUs == nil {
                    pendingWheelCoalesceUnifiedTsUs = eventUnifiedTsUs
                }
                if let coalescedWheel = wheelCoalescer.push(
                    wireX: wire.wireX,
                    wireY: wire.wireY,
                    isContinuous: isContinuous,
                    atMs: nowMsDouble
                ) {
                    var outEvents: [(event: KvmInputEvent, unifiedTsUs: Int64)] = []
                    var flushedMouse = false
                    var flushedMouseRawUnscaled = false
                    if let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                        let moveTs = pendingMouseCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                        pendingMouseCoalesceUnifiedTsUs = nil
                        flushedMouseRawUnscaled = pendingMouseIsRawUnscaled ?? false
                        pendingMouseIsRawUnscaled = nil
                        outEvents.append((.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy), moveTs))
                        flushedMouse = true
                    }
                    let wheelTs = pendingWheelCoalesceUnifiedTsUs ?? eventUnifiedTsUs
                    pendingWheelCoalesceUnifiedTsUs = nil
                    outEvents.append((.mouseWheel(
                        dx: coalescedWheel.wireX,
                        dy: coalescedWheel.wireY,
                        isContinuous: coalescedWheel.isContinuous
                    ), wheelTs))
                    transmitTimedInputEventsOffMain(
                        outEvents,
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble,
                        mouseFlushSource: flushedMouse ? .immediate : nil,
                        rawUnscaledMouseDelta: flushedMouseRawUnscaled
                    )
                    scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
                } else {
                    scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
                }
            }
            return nil

        case .keyDown, .keyUp:
            telemetryTracker.recordKeyEvent()
            let keyCode = CGKeyCode(event.getIntegerValueField(.keyboardEventKeycode))
            let isDown = (type == .keyDown)
            let isRepeat = isDown && (event.getIntegerValueField(.keyboardEventAutorepeat) != 0)
            localModifierFlags = event.flags
            if isDown {
                localHeldKeyCodes.insert(keyCode)
            } else {
                localHeldKeyCodes.remove(keyCode)
            }

            if isDown {
                if suppressedToggleKeyCodes.contains(keyCode) {
                    return nil
                }
                if isRepeat && keysPassedToLocalOs.contains(keyCode) && !forwardedRemoteKeyCodes.contains(keyCode) {
                    return nil
                }
                if let hidUsage = HidKeyMap.hidUsage(for: keyCode) {
                    forwardedRemoteKeyCodes.insert(keyCode)
                    flushPendingMouseDeltaAndTransmitOffMain(
                        additional: [(.key(hidUsage: hidUsage, isDown: true, isRepeat: isRepeat), eventUnifiedTsUs)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                return nil
            } else {
                let wasSuppressed = suppressedToggleKeyCodes.remove(keyCode) != nil
                let wasPassedToLocal = keysPassedToLocalOs.remove(keyCode) != nil
                let wasForwardedToPeer = forwardedRemoteKeyCodes.remove(keyCode) != nil
                if !wasSuppressed && wasForwardedToPeer,
                   let hidUsage = HidKeyMap.hidUsage(for: keyCode) {
                    flushPendingMouseDeltaAndTransmitOffMain(
                        additional: [(.key(hidUsage: hidUsage, isDown: false, isRepeat: false), eventUnifiedTsUs)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                return wasPassedToLocal ? Unmanaged.passUnretained(event) : nil
            }

        case .flagsChanged:
            telemetryTracker.recordKeyEvent()
            let keyCode = CGKeyCode(event.getIntegerValueField(.keyboardEventKeycode))
            localModifierFlags = event.flags
            let isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) ?? false
            if isDown {
                localHeldKeyCodes.insert(keyCode)
            } else {
                localHeldKeyCodes.remove(keyCode)
            }

            if isDown {
                if let hidUsage = HidKeyMap.hidUsage(for: keyCode) {
                    forwardedRemoteKeyCodes.insert(keyCode)
                    flushPendingMouseDeltaAndTransmitOffMain(
                        additional: [(.key(hidUsage: hidUsage, isDown: true, isRepeat: false), eventUnifiedTsUs)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                return nil
            } else {
                let wasPassedToLocal = keysPassedToLocalOs.remove(keyCode) != nil
                let wasForwardedToPeer = forwardedRemoteKeyCodes.remove(keyCode) != nil
                if wasForwardedToPeer,
                   let hidUsage = HidKeyMap.hidUsage(for: keyCode) {
                    flushPendingMouseDeltaAndTransmitOffMain(
                        additional: [(.key(hidUsage: hidUsage, isDown: false, isRepeat: false), eventUnifiedTsUs)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                return wasPassedToLocal ? Unmanaged.passUnretained(event) : nil
            }

        default:
            return nil
        }
    }

    // MARK: - Soft KVM v2 对称仲裁核心（双鼠 MotionLease / 无跳变重绑 / 双盘 UnifiedKeyMergeQueue / PerSourceKeyTracker）

    private var localHostId: String { peerLink.localHostId }

    private var peerHostId: String {
        peerLink.peerTopology?.hostId ?? peerLink.pairedPeer?.peerHostId ?? ""
    }

    private var peerOsTag: String {
        PeerWireConstants.normalizeOsTag(peerLink.peerTopology?.os ?? peerLink.pairedPeer?.peerOs) ?? "windows"
    }

    private nonisolated var isLocalPriorityHostOffMain: Bool {
        UnifiedEventPrecedence.isHighPriorityHost(
            localOrEventOs: "macos",
            otherOs: cachedPeerOsTag,
            eventHostId: localHostIdCached,
            otherHostId: cachedPeerHostId
        )
    }

    private var isLocalPriorityHost: Bool {
        UnifiedEventPrecedence.isHighPriorityHost(
            localOrEventOs: "macos",
            otherOs: peerOsTag,
            eventHostId: localHostId,
            otherHostId: peerHostId
        )
    }

    nonisolated private func localMonoToUnifiedUsOffMain(_ monoUs: Int64, clockSnap: PeerClockSync? = nil) -> Int64 {
        (clockSnap ?? peerConnection.clockSyncSnapshot).localToUnifiedUs(
            monoUs,
            localOs: "macos",
            peerOs: cachedPeerOsTag,
            localHostId: localHostIdCached,
            peerHostId: cachedPeerHostId
        )
    }

    private func localMonoToUnifiedUs(_ monoUs: Int64, clockSnap: PeerClockSync? = nil) -> Int64 {
        (clockSnap ?? peerLink.clockSyncSnapshot).localToUnifiedUs(
            monoUs,
            localOs: "macos",
            peerOs: peerOsTag,
            localHostId: localHostId,
            peerHostId: peerHostId
        )
    }

    /// 单调本地状态机时钟（纯 `systemUptime` ms），彻底与跨机墙钟偏移解耦，绝不因负向校准而冻结。
    nonisolated private func currentStateMachineNowMsOffMain() -> Int64 {
        let uptimeMs = currentUptimeMsOffMain()
        if uptimeMs > lastStateMachineNowMs {
            lastStateMachineNowMs = uptimeMs
        }
        return lastStateMachineNowMs
    }

    private func currentStateMachineNowMs() -> Int64 {
        withTapStateLock { currentStateMachineNowMsOffMain() }
    }

    /// 跨机对齐的权威 epoch 时钟（与 Windows 侧 `CanonicalNowMs()` 同轴），仅用于线上传输 `0x34.epochMs` 与 LWW 水位。
    private func currentCanonicalEpochNowMs() -> Int64 {
        peerLink.canonicalNowMs()
    }

    nonisolated private func currentCanonicalEpochNowMsOffMain() -> Int64 {
        PeerLayoutEngine.currentEpochMs() + cachedCanonicalEpochOffsetMs
    }

    nonisolated private func currentUptimeMsOffMain() -> Int64 {
        Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
    }

    nonisolated private func currentUptimeMsDoubleOffMain() -> Double {
        ProcessInfo.processInfo.systemUptime * 1000.0
    }

    nonisolated private func currentCursorCGPointOffMain() -> CGPoint {
        CGEvent(source: nil)?.location ?? lastLocalCursorPoint
    }

    nonisolated private func buttonsMaskOffMain(from set: Set<KvmMouseButton>) -> UInt8 {
        var mask: UInt8 = 0
        if set.contains(.left) { mask |= 0x01 }
        if set.contains(.right) { mask |= 0x02 }
        if set.contains(.middle) { mask |= 0x04 }
        if set.contains(.back) { mask |= 0x08 }
        if set.contains(.forward) { mask |= 0x10 }
        return mask
    }

    nonisolated private func decodeMouseButtonEventOffMain(type: CGEventType, event: CGEvent) -> (KvmMouseButton?, Bool) {
        switch type {
        case .leftMouseDown: return (.left, true)
        case .leftMouseUp: return (.left, false)
        case .rightMouseDown: return (.right, true)
        case .rightMouseUp: return (.right, false)
        case .otherMouseDown:
            return (KvmMouseButton.fromCGButtonNumber(event.getIntegerValueField(.mouseEventButtonNumber)), true)
        case .otherMouseUp:
            return (KvmMouseButton.fromCGButtonNumber(event.getIntegerValueField(.mouseEventButtonNumber)), false)
        default:
            return (nil, false)
        }
    }

    nonisolated private func clampToActiveLocalDisplaysOffMain(_ point: CGPoint) -> CGPoint {
        let rects = cachedActiveDisplayRects
        guard !rects.isEmpty else {
            return point
        }
        if rects.contains(where: { $0.contains(point) }) {
            return point
        }
        var bestPoint = point
        var bestDistSq = CGFloat.greatestFiniteMagnitude
        for r in rects {
            let cx = min(max(point.x, r.minX), max(r.minX, r.maxX - 1))
            let cy = min(max(point.y, r.minY), max(r.minY, r.maxY - 1))
            let dx = point.x - cx
            let dy = point.y - cy
            let dSq = dx * dx + dy * dy
            if dSq < bestDistSq {
                bestDistSq = dSq
                bestPoint = CGPoint(x: cx, y: cy)
            }
        }
        return bestPoint
    }

    nonisolated private func resolveSafeMenuBarParkingPointOffMain(
        dragOriginPoint: CGPoint?,
        fallbackPoint: CGPoint?
    ) -> CGPoint {
        guard !cachedSafeMenuBarCandidates.isEmpty else {
            let rects = cachedActiveDisplayRects
            let target = dragOriginPoint ?? fallbackPoint ?? capturedAnchorCenter
            let fallbackRect = rects.first(where: { $0.contains(target) }) ?? rects.first ?? CGDisplayBounds(CGMainDisplayID())
            return DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: fallbackRect)
        }
        return DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: dragOriginPoint,
            fallbackPoint: fallbackPoint,
            screensHaveSeparateSpaces: cachedScreensHaveSeparateSpaces,
            candidates: cachedSafeMenuBarCandidates
        )
    }

    nonisolated private func formatFirstFramesSummaryOffMain(
        sessionId: UInt32,
        rawFrames: [CrossedFirstFrameSample],
        wireMoves: [(dtMs: Double, dx: Int32, dy: Int32)],
        droppedCount: Int
    ) -> String {
        let rawDesc = rawFrames.enumerated().map { idx, f in
            String(format: "#%d(dt=%+.1fms d=(%d,%d) loc=(%.0f,%.0f))", idx + 1, f.dtFromWarpMs, f.dx, f.dy, f.loc.x, f.loc.y)
        }.joined(separator: " ")
        let wireDesc = wireMoves.enumerated().map { idx, w in
            String(format: "w%d(dt=%+.1fms d=(%d,%d))", idx + 1, w.dtMs, w.dx, w.dy)
        }.joined(separator: " ")
        let droppedSuffix = droppedCount > 0 ? " droppedWarp=\(droppedCount)" : ""
        return "Soft KVM 跨入首帧[#\(sessionId)] raw=[\(rawDesc)] wire=[\(wireDesc)]\(droppedSuffix)"
    }

    nonisolated private func dissociateLocalMouseForPeerLeaseIfNeededOffMain(preservingInjectedCursorPos: Bool = false) {
        guard stateMachine.state.isPooledLocalFocus else { return }
        guard !isLocalCursorDissociatedForPeerLease else { return }
        guard SoftKvmCursorCaptureGate.canCaptureCursor(
            axTrusted: cachedAccessibilityTrusted,
            hasActiveEventTap: eventTap != nil
        ) else {
            return
        }
        if preservingInjectedCursorPos {
            injectedCursorPos = clampToActiveLocalDisplaysOffMain(injectedCursorPos)
        } else {
            let livePos = CGEvent(source: nil)?.location ?? (lastLocalCursorPoint != .zero ? lastLocalCursorPoint : injectedCursorPos)
            injectedCursorPos = clampToActiveLocalDisplaysOffMain(livePos)
        }
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        CGAssociateMouseAndMouseCursorPosition(0)
        isMouseDissociated = true
        isLocalCursorDissociatedForPeerLease = true
    }

    nonisolated private func reassociateLocalMouseZeroJumpIfNeededOffMain(fromEventLocation origin: CGPoint) {
        guard isLocalCursorDissociatedForPeerLease || isMouseDissociated else { return }
        let handoffPos = clampToActiveLocalDisplaysOffMain(injectedCursorPos)
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        CGWarpMouseCursorPosition(handoffPos)
        let warpNs = DispatchTime.now().uptimeNanoseconds
        postWarpDeltaFilter.arm(from: origin, to: handoffPos, warpTimestampNs: warpNs)
        postWarpDeltaFilter.disarmPostEnterSpikeGuard()
        returnWarpTimestampNs = warpNs
        returnWarpSpatialFence.arm(from: origin, to: handoffPos, warpTimestampNs: warpNs)
        CGAssociateMouseAndMouseCursorPosition(1)
        isMouseDissociated = false
        isLocalCursorDissociatedForPeerLease = false
        lastLocalCursorPoint = handoffPos
        stateMachine.syncLocalCursorPosition(handoffPos)
    }

    nonisolated private func broadcastMotionLeaseSyncIfV2OffMain(ownerHostId: String, leaseStartUnifiedTsUs: Int64) {
        guard cachedPeerIsConnected, peerConnection.peerSupportsSymmetricV2 else { return }
        let sid = stateMachine.activeSessionId ?? 0
        enqueueOutboundControlJSONOffMain(
            msgType: .kvmControlSync,
            value: KvmControlSyncPayload(
                sessionId: sid,
                action: KvmControlSyncPayload.actionMotionLeaseSync,
                targetDisplayKey: "",
                epochMs: currentCanonicalEpochNowMsOffMain(),
                kvmSymVer: 2,
                writerHostId: localHostIdCached,
                leaseOwnerHostId: ownerHostId,
                leaseStartUnifiedTsUs: leaseStartUnifiedTsUs
            )
        )
    }

    nonisolated private func classifyScrollWheelInPooledLocalFocusOffMain(
        event: CGEvent,
        nowMonoUs: Int64
    ) -> SoftKvmScrollWheelLeasePolicy.LocalFocusWheelDisposition {
        let isCont = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
        let hasNonZeroDelta: Bool
        if isCont {
            hasNonZeroDelta = (event.getDoubleValueField(.scrollWheelEventPointDeltaAxis1) != 0.0
                || event.getDoubleValueField(.scrollWheelEventPointDeltaAxis2) != 0.0)
        } else {
            hasNonZeroDelta = (event.getIntegerValueField(.scrollWheelEventDeltaAxis1) != 0
                || event.getIntegerValueField(.scrollWheelEventDeltaAxis2) != 0)
        }
        let sourcePid = event.getIntegerValueField(.eventSourceUnixProcessID)
        let scrollPhase = event.getIntegerValueField(.scrollWheelEventScrollPhase)
        let momentumPhase = event.getIntegerValueField(.scrollWheelEventMomentumPhase)
        return SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
            hasNonZeroDelta: hasNonZeroDelta,
            sourceUnixPid: sourcePid,
            scrollPhase: scrollPhase,
            momentumPhase: momentumPhase,
            nowMonoUs: nowMonoUs,
            lastRemoteWheelInjectMonoUs: lastRemoteWheelInjectMonoUs
        )
    }

    nonisolated private func evaluateLocalMouseMotionLeaseInPooledLocalFocusOffMain(type: CGEventType, event: CGEvent) -> Int64? {
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let eventMonoUs = PeerClockSync.cgEventTimestampToMonoUs(event.timestamp, nowMonoUs: nowMonoUs)
        let clockSnap = peerConnection.clockSyncSnapshot
        let eventUnifiedTsUs = localMonoToUnifiedUsOffMain(eventMonoUs, clockSnap: clockSnap)
        let raceWindowUs = MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)

        let isPhysicalAction: Bool
        var nextLocalButtons = localHeldMouseButtons
        switch type {
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let dx = event.getIntegerValueField(.mouseEventDeltaX)
            let dy = event.getIntegerValueField(.mouseEventDeltaY)
            isPhysicalAction = (dx != 0 || dy != 0)
        case .leftMouseDown, .rightMouseDown, .otherMouseDown:
            if let btn = decodeMouseButtonEventOffMain(type: type, event: event).0 {
                nextLocalButtons.insert(btn)
            }
            isPhysicalAction = true
        case .leftMouseUp, .rightMouseUp, .otherMouseUp:
            if let btn = decodeMouseButtonEventOffMain(type: type, event: event).0 {
                nextLocalButtons.remove(btn)
            }
            isPhysicalAction = false
        case .scrollWheel:
            switch classifyScrollWheelInPooledLocalFocusOffMain(event: event, nowMonoUs: nowMonoUs) {
            case .evaluateAsPhysicalAction:
                isPhysicalAction = true
            case .zeroDeltaNonAction:
                isPhysicalAction = false
            case .inertialMomentumCoasting:
                let pId = cachedPeerHostId
                if (!pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs))
                    || isLocalCursorDissociatedForPeerLease {
                    return nil
                }
                return eventUnifiedTsUs
            case .passthroughSyntheticEchoWithoutLease:
                return eventUnifiedTsUs
            }
        default:
            isPhysicalAction = false
        }

        let pId = cachedPeerHostId
        if !pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs) && !isPhysicalAction {
            return nil
        }

        let decision = motionLease.tryAcquireOrContinue(
            candidateHostId: localHostIdCached,
            candidateOs: "macos",
            otherHostId: pId,
            otherOs: cachedPeerOsTag,
            eventUnifiedTsUs: eventUnifiedTsUs,
            nowMonoUs: nowMonoUs,
            buttonsMaskAfter: buttonsMaskOffMain(from: nextLocalButtons),
            isPhysicalAction: isPhysicalAction,
            epsilonUs: clockSnap.epsilonUs,
            raceWindowUs: raceWindowUs
        )

        switch decision {
        case .swallowIgnore:
            if !pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs) {
                dissociateLocalMouseForPeerLeaseIfNeededOffMain()
                return nil
            }
            if isLocalCursorDissociatedForPeerLease || isMouseDissociated {
                reassociateLocalMouseZeroJumpIfNeededOffMain(fromEventLocation: event.location)
            }
            return eventUnifiedTsUs

        case .granted(let isNewLease, let preemptedHostId, let buttonsToRelease):
            if preemptedHostId != nil && buttonsToRelease != 0 {
                let releasePos = injectedCursorPos
                DispatchQueue.main.async { [weak self] in
                    self?.releaseMouseButtonsMask(buttonsToRelease, at: releasePos, clearRemoteSet: true)
                }
            }
            if isLocalCursorDissociatedForPeerLease || isMouseDissociated {
                reassociateLocalMouseZeroJumpIfNeededOffMain(fromEventLocation: event.location)
            }
            if isNewLease {
                broadcastMotionLeaseSyncIfV2OffMain(
                    ownerHostId: localHostIdCached,
                    leaseStartUnifiedTsUs: motionLease.leaseStartUnifiedTsUs
                )
                DispatchQueue.main.async { [weak self] in
                    self?.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                }
            }
            return eventUnifiedTsUs
        }
    }

    nonisolated private func tryAcquireLocalLeaseInRemoteFocusOffMain(
        eventUnifiedTsUs: Int64,
        nowMonoUs: Int64,
        buttonsMaskAfter: UInt8,
        isPhysicalAction: Bool
    ) -> MotionLeaseDecision {
        let clockSnap = peerConnection.clockSyncSnapshot
        return motionLease.tryAcquireOrContinue(
            candidateHostId: localHostIdCached,
            candidateOs: "macos",
            otherHostId: cachedPeerHostId,
            otherOs: cachedPeerOsTag,
            eventUnifiedTsUs: eventUnifiedTsUs,
            nowMonoUs: nowMonoUs,
            buttonsMaskAfter: buttonsMaskAfter,
            isPhysicalAction: isPhysicalAction,
            epsilonUs: clockSnap.epsilonUs,
            raceWindowUs: MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)
        )
    }

    nonisolated private func handleLocalPhysicalKeyInPooledLocalFocusOffMain(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        let keyCode = CGKeyCode(event.getIntegerValueField(.keyboardEventKeycode))
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let eventMonoUs = PeerClockSync.cgEventTimestampToMonoUs(event.timestamp, nowMonoUs: nowMonoUs)
        let clockSnap = peerConnection.clockSyncSnapshot
        let eventUnifiedTsUs = localMonoToUnifiedUsOffMain(eventMonoUs, clockSnap: clockSnap)

        let isDown: Bool
        let isRepeat: Bool
        switch type {
        case .flagsChanged:
            localModifierFlags = event.flags
            isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) ?? false
            isRepeat = false
        case .keyDown:
            localModifierFlags = event.flags
            isDown = true
            isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
        case .keyUp:
            localModifierFlags = event.flags
            isDown = false
            isRepeat = false
        default:
            return Unmanaged.passUnretained(event)
        }

        if isDown {
            localHeldKeyCodes.insert(keyCode)
        } else {
            localHeldKeyCodes.remove(keyCode)
        }

        guard let hidUsage = HidKeyMap.hidUsage(for: keyCode) else {
            if isDown {
                keysPassedToLocalOs.insert(keyCode)
            } else {
                keysPassedToLocalOs.remove(keyCode)
            }
            return Unmanaged.passUnretained(event)
        }

        let seq = nextLocalKeySeq
        nextLocalKeySeq = (nextLocalKeySeq == UInt32.max) ? 1 : (nextLocalKeySeq &+ 1)

        if keyMergeQueue.isSingleSourceFastPath(for: .local, atMonoUs: nowMonoUs) {
            keyMergeQueue.noteDirectActivity(
                source: .local,
                unifiedTsUs: eventUnifiedTsUs,
                sourceSeq: seq,
                isPriorityHost: isLocalPriorityHostOffMain,
                nowMonoUs: nowMonoUs,
                epsilonUs: clockSnap.epsilonUs
            )
            let transition = perSourceKeys.onKey(source: .local, hidUsage: hidUsage, isDown: isDown)
            if isDown {
                nativePassthroughDownSet.insert(hidUsage)
                keysPassedToLocalOs.insert(keyCode)
            } else {
                nativePassthroughDownSet.remove(hidUsage)
                keysPassedToLocalOs.remove(keyCode)
            }

            if HidKeyMap.isModifier(hidUsage) && !transition.shouldEmitOsEvent {
                return nil
            }
            if !perSourceKeys.heldModifiers(for: .remote).isEmpty {
                event.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: event.flags,
                    heldHidModifiers: transition.unionModifiers,
                    capsLockOn: remoteCapsLockOn,
                    forKeyCode: keyCode
                )
            }
            return Unmanaged.passUnretained(event)
        }

        if !isDown {
            nativePassthroughDownSet.remove(hidUsage)
            keysPassedToLocalOs.remove(keyCode)
        }
        let enqueueResult = keyMergeQueue.enqueue(
            source: .local,
            hidUsage: hidUsage,
            isDown: isDown,
            isRepeat: isRepeat,
            unifiedTsUs: eventUnifiedTsUs,
            sourceSeq: seq,
            isPriorityHost: isLocalPriorityHostOffMain,
            nowMonoUs: nowMonoUs,
            epsilonUs: clockSnap.epsilonUs,
            minRttUs: clockSnap.minRttUs
        )
        switch enqueueResult {
        case .directPassthrough(let entry):
            DispatchQueue.main.async { [weak self] in
                self?.emitMergedKeyEntries([entry])
            }
        case .buffered(let ready):
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if !ready.isEmpty {
                    self.emitMergedKeyEntries(ready)
                }
                self.scheduleKeyMergeTimerIfNeeded()
            }
        }
        return nil
    }

    /// 独立 Tap 线程内执行跨屏跃迁（如本地接缝跨出至 `.crossedToPeer`）的实时部分（CoreGraphics 捕获 + 0x30/0x32 发送），
    /// 并异步派发 AppKit Overlay / `@Published` / 定时器 / 日志 / 拖拽晋升至主线程。
    nonisolated private func applyTapEffectsOffMain(_ effects: [SoftKvmEffect]) {
        let oldState = lastObservedState
        let newState = stateMachine.state
        let stateChanged = (oldState != newState)
        let oldPoolMode = lastObservedPoolMode
        let newPoolMode = stateMachine.ledger.poolMode
        let oldCursorLocked = lastObservedCursorLocked
        let newCursorLocked = stateMachine.isCursorLockedOnPeer
        let poolModeOrLockChanged = (oldPoolMode != newPoolMode) || (oldCursorLocked != newCursorLocked)
        if poolModeOrLockChanged {
            lastObservedPoolMode = newPoolMode
            lastObservedCursorLocked = newCursorLocked
        }
        let enteredCrossed = !oldState.isCrossedToPeer && newState.isCrossedToPeer
        let exitedCrossed = oldState.isCrossedToPeer && !newState.isCrossedToPeer
        let seamsSnapshotBeforeEffects = cachedActiveSeams
        var didExitLocalFocus = false

        if enteredCrossed || exitedCrossed || stateChanged {
            reconcileStaleHeldKeyCodesOffMain()
            inboundMouseScaler.reset()
        }

        if stateChanged {
            lastObservedState = newState
            let exitedLocalFocus = oldState.isPooledLocalFocus && !newState.isPooledLocalFocus
            let exitedPooled = oldState.isPooled && !newState.isPooled
            if exitedLocalFocus {
                keyMergeQueue.reset()
                if perSourceKeys.hasAnyHeldKeys {
                    let leftoverKeys = perSourceKeys.sweepAll()
                    if !leftoverKeys.isEmpty {
                        DispatchQueue.main.async { [weak self] in
                            self?.postKeyUpEvents(for: leftoverKeys, clearAllTrackers: true)
                        }
                    }
                }
                nativePassthroughDownSet.removeAll()
                heldRemoteHidModifiers.removeAll()
                heldRemoteMouseButtons.removeAll()
                remoteCapsLockOn = false
                isLocalCursorDissociatedForPeerLease = false
                didExitLocalFocus = true
            }
            if exitedPooled {
                motionLease.reset()
                keyMergeQueue.reset()
                lastOutboundUnifiedTsUs = 0
                physicalLeftHeldInRemoteSession = false
                isLocalCursorDissociatedForPeerLease = false
                pendingMouseCoalesceUnifiedTsUs = nil
                pendingMouseIsRawUnscaled = nil
                pendingWheelCoalesceUnifiedTsUs = nil
                if isMouseDissociated {
                    restoreLocalCursorSafelyOffMain(warpTo: nil)
                }
            }
        }

        var resumedReverseInboundDrag = false
        var deferredReverseEffects: [ReverseInboundDragStateMachine.Effect] = []
        let reverseDropPoint = lastLocalCursorPoint
        if enteredCrossed,
           case .crossedToPeer(let newSessionId) = newState,
           !isCalibrationSessionActive,
           reverseInboundDragSM.isActive {
            resumedReverseInboundDrag = true
            deferredReverseEffects = reverseInboundDragSM.handleRecrossToPeer(
                newSessionId: newSessionId,
                localHostId: localHostIdCached
            )
            localHeldMouseButtons.insert(.left)
            for revFx in deferredReverseEffects {
                switch revFx {
                case .sendDragSyncResumeSource(let p):
                    enqueueOutboundControlJSONOffMain(msgType: .dragSessionSync, value: p)
                case .sendDragSyncCancel(let p):
                    enqueueOutboundControlJSONOffMain(msgType: .dragSessionSync, value: p)
                case .sendDragSyncCommitSourceCancel(let p):
                    enqueueOutboundControlJSONOffMain(msgType: .dragSessionSync, value: p)
                default:
                    break
                }
            }
        }

        let shouldTryPromoteDrag = enteredCrossed
            && !resumedReverseInboundDrag
            && !isCalibrationSessionActive
            && mouseLeftPassedToLocalOs
            && localDragThresholdMet
        let promoteGestureId = activeDragGestureId
        let promoteSessionId = newState.activeSessionId ?? 0

        if !newState.isCrossedToPeer {
            keepalivePumpBox.update(encodedKeepalive: nil)
        } else if oldState.isCrossedToPeer {
            syncOutboundKeepaliveBoxOffMain()
        }

        if enteredCrossed || exitedCrossed {
            if pollingController.applyPendingOnSessionBoundary() != nil {
                applyActivePollingWindowOffMain()
            } else {
                mouseCoalescer.setWindowMs(pollingController.activeWindowMs)
                if pollingController.activeWindowMs == 0.0 && !wheelCoalescer.hasPending {
                    disarmCoalesceTimerOffMain()
                }
            }
        }

        var deferredOverlay: PendingGlowOverlay?
        var deferredHudEvents: [SoftKvmEffect] = []
        var capturedAnchor: CGPoint?
        var capturedCrossEnterPayload: KvmCrossEnterPayload?

        for effect in effects {
            switch effect {
            case .updateOverlay(let mode):
                if isCalibrationSessionActive {
                    cachedActiveSeams = []
                    invalidateGlowSample()
                    break
                }
                switch mode {
                case .armedLocal(let seams, _), .armedRemoteReturn(let seams, _):
                    cachedActiveSeams = seams
                case .hidden, .blockedNoPeerDisplay:
                    cachedActiveSeams = []
                    invalidateGlowSample()
                }
                let cursor = lastLocalCursorPoint != .zero ? lastLocalCursorPoint : currentCursorCGPointOffMain()
                deferredOverlay = (mode, cursor, Self.glowDeparture(effects, from: oldState, pool: oldPoolMode))

            case .captureLocalInput(let anchorCenter):
                capturedAnchor = anchorCenter
                guard captureLocalCursorOffMain(
                    anchorCenter: anchorCenter,
                    useMenuBarSafeParking: (shouldTryPromoteDrag || suspendedReverseSourceDragSM.isSuspended)
                ) else {
                    return
                }

            case .releaseLocalInput(let warpTo):
                let preserveDrag = preserveLocalDragOnNextRestore
                preserveLocalDragOnNextRestore = false
                restoreLocalCursorSafelyOffMain(warpTo: warpTo, preservingActiveLocalDrag: preserveDrag)

            case .warpLocalCursor(let target):
                let clamped = clampToActiveLocalDisplaysOffMain(target)
                injectedCursorPos = clamped
                lastLocalCursorPoint = clamped
                MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                CGWarpMouseCursorPosition(clamped)

            case .clampLocalCursorToBezel(let target):
                let clamped = clampToActiveLocalDisplaysOffMain(target)
                injectedCursorPos = clamped
                lastLocalCursorPoint = clamped
                MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                CGWarpMouseCursorPosition(clamped)

            case .sendCrossEnter(let payload):
                capturedCrossEnterPayload = payload
                enqueueOutboundControlJSONOffMain(msgType: .kvmCrossEnter, value: payload)
                syncOutboundKeepaliveBoxOffMain()

            case .sendCrossLeave(let payload):
                enqueueOutboundControlJSONOffMain(msgType: .kvmCrossLeave, value: payload)

            case .sendInputBatch(let batch):
                if newState.isCrossedToPeer && batch.flags.contains(.crossingArmedOnRemote) {
                    telemetryTracker.recordArmedFrame()
                }
                if let encoded = try? KvmInputBatchCodec.encode(batch) {
                    enqueueOutboundControlBinaryOffMain(payload: encoded)
                }

            case .sendKeyUpSweep(let payload):
                enqueueOutboundControlJSONOffMain(msgType: .kvmKeyUpSweep, value: payload)

            case .sendControlSync(let payload):
                let wirePayload: KvmControlSyncPayload
                if payload.action == KvmControlSyncPayload.actionCrossingModeSync
                    || payload.action == KvmControlSyncPayload.actionCrossingModeReject {
                    let baseEpoch = payload.epochMs ?? currentCanonicalEpochNowMsOffMain()
                    let monotonicWall = max(baseEpoch, lastOutboundCrossingEpochMs + 1)
                    lastOutboundCrossingEpochMs = monotonicWall
                    if payload.action == KvmControlSyncPayload.actionCrossingModeSync {
                        stateMachine.advancePoolEpochWatermark(monotonicWall)
                    }
                    let activeLease = motionLease.activeHolder(atMonoUs: PeerClockSync.monotonicNowUs())
                    wirePayload = KvmControlSyncPayload(
                        sessionId: payload.sessionId,
                        action: payload.action,
                        targetDisplayKey: payload.targetDisplayKey,
                        controllerHostId: payload.controllerHostId,
                        roleUpdatedAtMs: payload.roleUpdatedAtMs,
                        crossingActive: payload.crossingActive,
                        cursorLockedOnPeer: payload.cursorLockedOnPeer,
                        reason: payload.reason,
                        epochMs: monotonicWall,
                        pollingHz: (payload.action == KvmControlSyncPayload.actionCrossingModeSync)
                            ? (payload.pollingHz ?? pollingController.activeTier.nominalHz)
                            : payload.pollingHz,
                        kvmSymVer: payload.kvmSymVer ?? 2,
                        writerHostId: payload.writerHostId ?? localHostIdCached,
                        initiatorHostId: payload.initiatorHostId,
                        activeFocusHostId: payload.activeFocusHostId,
                        leaseOwnerHostId: payload.leaseOwnerHostId ?? activeLease,
                        leaseStartUnifiedTsUs: payload.leaseStartUnifiedTsUs
                            ?? (activeLease != nil ? motionLease.leaseStartUnifiedTsUs : nil),
                        initiatorOs: payload.initiatorOs,
                        cancelledItems: payload.cancelledItems,
                        senderIdleMs: payload.senderIdleMs
                    )
                } else {
                    wirePayload = payload
                }
                enqueueOutboundControlJSONOffMain(msgType: .kvmControlSync, value: wirePayload)

            case .executeLocalKeyUpSweep(let keys, let buttons):
                DispatchQueue.main.async { [weak self] in
                    self?.executeLocalKeyUpSweep(keys: keys, buttons: buttons)
                }

            case .notifyCrossingModeChanged, .notifyToggleRejected, .notifyEmergencyReclaim:
                deferredHudEvents.append(effect)
            }
        }

        syncOutboundKeepaliveBoxOffMain()

        var enterSnapshot: CrossedEntrySnapshot?
        if enteredCrossed, case .crossedToPeer(let newSessionId) = newState {
            telemetryTracker.reset()
            keepalivePumpBox.resetSendTelemetry()
            firstFrameSamplesSessionId = newSessionId
            firstFrameSamples.removeAll(keepingCapacity: true)
            firstWireMoves.removeAll(keepingCapacity: true)
            firstFrameSamplesLogged = false
            enterSnapshot = CrossedEntrySnapshot(
                sessionId: newSessionId,
                tapLabel: currentTapLocationLabel,
                parkingPoint: lastParkingPoint,
                modifierMaskRaw: localModifierFlags.rawValue & Self.standardModifierMask,
                heldKeysCount: localHeldKeyCodes.count,
                toggleActive: stateMachine.isCrossingToggleActive,
                armedOnRemote: stateMachine.isEffectiveCrossingArmedOnRemote,
                poolModeLabel: stateMachine.ledger.poolMode.logLabel,
                cursorLocked: stateMachine.isCursorLockedOnPeer,
                pollingTierLabel: pollingController.activeTier.rawValue,
                cursorHideBalance: cursorHideBalanceCount,
                crossCursor: pendingCrossOriginCursor ?? capturedAnchor ?? lastLocalCursorPoint,
                crossDelta: pendingCrossOriginDelta,
                exitAnchor: capturedAnchor,
                enterPayload: capturedCrossEnterPayload,
                assocErrRaw: lastAssociateErrorRaw,
                activeSeams: seamsSnapshotBeforeEffects
            )
        }

        let capturedExitedFrames: (sid: UInt32?, raw: [CrossedFirstFrameSample], wire: [(dtMs: Double, dx: Int32, dy: Int32)], dropped: Int)?
        if exitedCrossed {
            capturedExitedFrames = (
                sid: firstFrameSamplesSessionId ?? oldState.activeSessionId,
                raw: firstFrameSamples,
                wire: firstWireMoves,
                dropped: droppedPostWarpFrameCount
            )
            firstFrameSamplesSessionId = nil
            firstFrameSamples.removeAll(keepingCapacity: true)
            firstWireMoves.removeAll(keepingCapacity: true)
            firstFrameSamplesLogged = false
        } else {
            capturedExitedFrames = nil
        }

        let poolModeChangeLog: String? = poolModeOrLockChanged
            ? "Soft KVM 池化模式变更: poolMode=\(oldPoolMode.logLabel)->\(newPoolMode.logLabel), cursorLocked=\(oldCursorLocked ? 1 : 0)->\(newCursorLocked ? 1 : 0), armedOnRemote=\(stateMachine.isEffectiveCrossingArmedOnRemote ? 1 : 0), state=\(newState.logLabel), source=event_tap"
            : nil

        DispatchQueue.main.async { [weak self] in
            self?.completeTapTransitionOnMain(
                oldState: oldState,
                newState: newState,
                stateChanged: stateChanged,
                enteredCrossed: enteredCrossed,
                exitedCrossed: exitedCrossed,
                didExitLocalFocus: didExitLocalFocus,
                deferredOverlay: deferredOverlay,
                deferredHudEvents: deferredHudEvents,
                poolModeChangeLog: poolModeChangeLog,
                enterSnapshot: enterSnapshot,
                exitedFrames: capturedExitedFrames,
                shouldTryPromoteDrag: shouldTryPromoteDrag,
                promoteGestureId: promoteGestureId,
                promoteSessionId: promoteSessionId,
                capturedAnchor: capturedAnchor,
                deferredReverseEffects: deferredReverseEffects,
                reverseDropPoint: reverseDropPoint
            )
        }
    }

    private func completeTapTransitionOnMain(
        oldState: SoftKvmState,
        newState: SoftKvmState,
        stateChanged: Bool,
        enteredCrossed: Bool,
        exitedCrossed: Bool,
        didExitLocalFocus: Bool,
        deferredOverlay: PendingGlowOverlay?,
        deferredHudEvents: [SoftKvmEffect],
        poolModeChangeLog: String?,
        enterSnapshot: CrossedEntrySnapshot?,
        exitedFrames: (sid: UInt32?, raw: [CrossedFirstFrameSample], wire: [(dtMs: Double, dx: Int32, dy: Int32)], dropped: Int)?,
        shouldTryPromoteDrag: Bool,
        promoteGestureId: UInt64,
        promoteSessionId: UInt32,
        capturedAnchor: CGPoint?,
        deferredReverseEffects: [ReverseInboundDragStateMachine.Effect],
        reverseDropPoint: CGPoint
    ) {
        if enteredCrossed || exitedCrossed {
            recentlyAppearedLocalDisplayKeyInCrossed = nil
        }
        if newState != .locked {
            pendingSwitchFocusHandoff = nil
        }
        if stateChanged {
            syncPoolAndFocusToRustBridge()
        }
        if didExitLocalFocus {
            disarmKeyMergeTimer()
            isInboundRemoteFileDragActive = false
            remoteLeftMouseDownInjectedToOs = false
            controlledDragStartPoint = nil
            controlledDragOriginCGPoint = nil
            controlledDragThresholdMet = false
            controlledDragGestureId = 0
            resumedReverseSourceCandidate = nil
            if isCalibrationSessionActive, calibrationController?.isSeamDragging == true {
                _ = calibrationController?.handleLeftMouseUp(isRemoteInjected: true)
            }
            overlay.clearRemoteDragOverlay()
            overlay.setLocalDragOverlay(.none)
            withTapStateLock { cachedOverlayHasActiveDragBadge = false }
            onControlledSessionEnded?()
        }
        for revFx in deferredReverseEffects {
            switch revFx {
            case .showInboundDragOverlay(let iconKind, let itemCount):
                overlay.showRemoteDragOverlay(iconKind: iconKind, itemCount: itemCount, cursorCGPoint: reverseDropPoint)
                withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            case .clearInboundDragOverlay:
                overlay.clearRemoteDragOverlay(cursorCGPoint: reverseDropPoint)
                withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            case .commitLocalDrop(let session):
                onReverseInboundDropCommit?(session, reverseDropPoint)
            default:
                break
            }
        }
        if shouldTryPromoteDrag,
           promoteSessionId != 0,
           withTapStateLock({ stateMachine.state == .crossedToPeer(sessionId: promoteSessionId) && !deferredDragSM.hasActiveSession }),
           let candidate = dragMonitor.promoteOnSeamCrossed(gestureId: promoteGestureId, sessionId: promoteSessionId),
           let token = dragTokenAuthorizer?(candidate),
           !token.isEmpty {
            let dragOrigin = withTapStateLock { localDragOriginCGPoint ?? localDragStartPoint ?? capturedAnchor ?? lastLocalCursorPoint }
            activeSourceDragOwner = resolveSourceDragAppIdentity(at: dragOrigin, fromEventTap: false)
            let dragId = "drag-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
            let dragEffects = withTapStateLock {
                deferredDragSM.beginOutboundDrag(
                    dragId: dragId,
                    kvmSessionId: promoteSessionId,
                    gestureId: candidate.gestureId,
                    originHostId: peerLink.localHostId,
                    token: token,
                    candidate: candidate
                )
            }
            if !dragEffects.isEmpty {
                executeOutboundDragEffects(dragEffects, fromEventTap: false)
            }
        }
        if enteredCrossed, case .crossedToPeer(let sid) = newState {
            let nowUptime = ProcessInfo.processInfo.systemUptime
            lastFastHeartbeatTickUptimeNs = nil
            telemetrySessionId = sid
            telemetrySessionStartUptime = nowUptime
            telemetryWindowStartUptime = nowUptime
            onCrossedSessionTelemetryStarted?()
        }
        var exitLogsToEmit: [String] = []
        if exitedCrossed {
            if let ef = exitedFrames, let sid = ef.sid, (!ef.raw.isEmpty || !ef.wire.isEmpty) {
                exitLogsToEmit.append(formatFirstFramesSummaryOffMain(
                    sessionId: sid,
                    rawFrames: ef.raw,
                    wireMoves: ef.wire,
                    droppedCount: ef.dropped
                ))
            }
            exitLogsToEmit.append(contentsOf: finalizeCrossedTelemetry(exitingSessionId: oldState.activeSessionId))
        }

        if let pending = deferredOverlay,
           pending.departingTo == nil || withTapStateLock({ stateMachine.state == newState }) {
            overlayApplyGeneration &+= 1
            if case .hidden = pending.mode, !overlay.hasVisiblePanels, !overlay.hasActiveDragBadge {
                overlay.apply(mode: .hidden, cursorCGPoint: nil)
            } else {
                overlay.apply(mode: pending.mode, cursorCGPoint: pending.cursor, departingTo: pending.departingTo)
            }
            withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            if case .armedLocal = pending.mode {
                updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
            } else if case .armedRemoteReturn = pending.mode {
                updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
            } else {
                clearGlowRelay()
            }
        }

        postCrossDeferredUiGeneration &+= 1
        let deferredUiGen = postCrossDeferredUiGeneration
        reconcileActiveSessionTimers(deferActivityAssertion: enteredCrossed)
        if withTapStateLock({ eventTap == nil || currentTapMode != desiredTapMode }) {
            reconcileEventTap()
        }

        let runTier2: @MainActor (SoftKvmController) -> Void = { controller in
            let liveState = controller.withTapStateLock { controller.stateMachine.state }
            if stateChanged {
                if controller.currentState != liveState {
                    controller.currentState = liveState
                }
                AppLogger.shared.info("Soft KVM 状态切换: \(oldState.logLabel) -> \(newState.logLabel)", category: .peer)
            }
            if let poolModeChangeLog {
                AppLogger.shared.info(poolModeChangeLog, category: .peer)
            }
            controller.syncPublishedToggleFlags()
            let livePooledHighRate = liveState.isPooled
            if livePooledHighRate != controller.lastBroadcastedPooledHighRate {
                controller.lastBroadcastedPooledHighRate = livePooledHighRate
                controller.peerLink.setClockSyncHighRate(livePooledHighRate)
            }
            if enteredCrossed && controller.postCrossDeferredUiGeneration == deferredUiGen {
                controller.reconcileActiveSessionTimers(deferActivityAssertion: false)
            }
            for hudEffect in deferredHudEvents {
                controller.presentKvmHudEffect(hudEffect)
            }
            if let enterSnapshot {
                controller.logCrossedEntrySnapshot(enterSnapshot)
            }
            for line in exitLogsToEmit {
                AppLogger.shared.info(line, category: .peer)
            }
        }

        if enteredCrossed || !deferredHudEvents.isEmpty || poolModeChangeLog != nil {
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(25)) { [weak self] in
                guard let self else { return }
                runTier2(self)
            }
        } else {
            runTier2(self)
        }
    }

    /// 零轮询开销读取系统 HID 最近物理输入空闲时间，过滤本应用合成事件回声后刷新状态机物理输入时间戳。
    private func probeLocalHidPhysicalInputIfNeeded(nowMs: Int64) {
        let anyInputType = CGEventType(rawValue: ~0) ?? .mouseMoved
        let idleSec = CGEventSource.secondsSinceLastEventType(.hidSystemState, eventType: anyInputType)
        guard idleSec >= 0 && idleSec.isFinite else { return }
        let idleMsDouble = (idleSec * 1000.0).rounded()
        guard idleMsDouble.isFinite && idleMsDouble >= 0 && idleMsDouble < Double(Int64.max / 2) else { return }
        let idleMs = Int64(idleMsDouble)
        guard nowMs > idleMs else { return }
        let candidateMs = nowMs - idleMs
        if lastSyntheticHidPostNowMs == 0 || candidateMs > lastSyntheticHidPostNowMs + 50 {
            stateMachine.recordLocalPhysicalInput(nowMs: candidateMs)
        }
    }

    private func buttonsMask(from set: Set<KvmMouseButton>) -> UInt8 {
        var mask: UInt8 = 0
        if set.contains(.left) { mask |= 0x01 }
        if set.contains(.right) { mask |= 0x02 }
        if set.contains(.middle) { mask |= 0x04 }
        if set.contains(.back) { mask |= 0x08 }
        if set.contains(.forward) { mask |= 0x10 }
        return mask
    }

    private func buttonsFromMask(_ mask: UInt8) -> Set<KvmMouseButton> {
        var out = Set<KvmMouseButton>()
        if (mask & 0x01) != 0 { out.insert(.left) }
        if (mask & 0x02) != 0 { out.insert(.right) }
        if (mask & 0x04) != 0 { out.insert(.middle) }
        if (mask & 0x08) != 0 { out.insert(.back) }
        if (mask & 0x10) != 0 { out.insert(.forward) }
        return out
    }

    private func releaseMouseButtonsMask(_ mask: UInt8, at point: CGPoint, clearRemoteSet: Bool) {
        guard mask != 0 else { return }
        let ordered: [(UInt8, KvmMouseButton, CGEventType)] = [
            (0x01, .left, .leftMouseUp),
            (0x02, .right, .rightMouseUp),
            (0x04, .middle, .otherMouseUp),
            (0x08, .back, .otherMouseUp),
            (0x10, .forward, .otherMouseUp),
        ]
        for (bit, btn, upType) in ordered where (mask & bit) != 0 {
            if clearRemoteSet {
                heldRemoteMouseButtons.remove(btn)
                if btn == .left {
                    remoteLeftMouseDownInjectedToOs = false
                }
            }
            if let cg = CGEvent(
                mouseEventSource: injectedEventSource,
                mouseType: upType,
                mouseCursorPosition: point,
                mouseButton: btn.cgMouseButton
            ) {
                cg.setIntegerValueField(.mouseEventButtonNumber, value: btn.cgButtonNumber)
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                postSyntheticHidEvent(cg)
            }
        }
    }

    /// 焦点在 Mac（`PooledLocalFocus`）且 Windows 鼠持锁期间：
    /// 调用 `CGAssociateMouseAndMouseCursorPosition(0)` 阻止 Mac 物理鼠驱动光标，**绝不调用 `CGDisplayHideCursor`**（光标保持 100% 可见）。
    private func dissociateLocalMouseForPeerLeaseIfNeeded(preservingInjectedCursorPos: Bool = false) {
        guard stateMachine.state.isPooledLocalFocus else { return }
        guard !isLocalCursorDissociatedForPeerLease else { return }
        guard SoftKvmCursorCaptureGate.canCaptureCursor(
            axTrusted: isAccessibilityTrusted,
            hasActiveEventTap: eventTap != nil
        ) else {
            return
        }
        if preservingInjectedCursorPos {
            injectedCursorPos = clampToActiveLocalDisplays(injectedCursorPos)
        } else {
            let livePos = CGEvent(source: nil)?.location ?? (lastLocalCursorPoint != .zero ? lastLocalCursorPoint : injectedCursorPos)
            injectedCursorPos = clampToActiveLocalDisplays(livePos)
        }
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        CGAssociateMouseAndMouseCursorPosition(0)
        isMouseDissociated = true
        isLocalCursorDissociatedForPeerLease = true
    }

    /// 当 Windows 鼠停手 `>= 150ms` 且无按键按住、Mac 物理鼠首帧赢得 `MotionLease` 时：
    /// 先 `CGWarpMouseCursorPosition(injectedCursorPos)` → 武装 `postWarpDeltaFilter` → 再 `CGAssociateMouseAndMouseCursorPosition(1)`，
    /// 实现像素级原地 `0px` 零跳变交接（SYMMETRIC_KVM_SPEC §3.2.2）。
    private func reassociateLocalMouseZeroJumpIfNeeded(fromEventLocation origin: CGPoint) {
        guard isLocalCursorDissociatedForPeerLease || isMouseDissociated else { return }
        let handoffPos = clampToActiveLocalDisplays(injectedCursorPos)
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        CGWarpMouseCursorPosition(handoffPos)
        let warpNs = DispatchTime.now().uptimeNanoseconds
        postWarpDeltaFilter.arm(from: origin, to: handoffPos, warpTimestampNs: warpNs)
        postWarpDeltaFilter.disarmPostEnterSpikeGuard()
        returnWarpTimestampNs = warpNs
        returnWarpSpatialFence.arm(from: origin, to: handoffPos, warpTimestampNs: warpNs)
        CGAssociateMouseAndMouseCursorPosition(1)
        isMouseDissociated = false
        isLocalCursorDissociatedForPeerLease = false
        lastLocalCursorPoint = handoffPos
        stateMachine.syncLocalCursorPosition(handoffPos)
    }

    private func broadcastMotionLeaseSyncIfV2(ownerHostId: String, leaseStartUnifiedTsUs: Int64) {
        guard peerLink.isConnected, peerLink.peerSupportsSymmetricV2 else { return }
        let sid = stateMachine.activeSessionId ?? 0
        enqueueOutboundControlJSON(
            msgType: .kvmControlSync,
            value: KvmControlSyncPayload(
                sessionId: sid,
                action: KvmControlSyncPayload.actionMotionLeaseSync,
                targetDisplayKey: "",
                epochMs: currentCanonicalEpochNowMs(),
                kvmSymVer: 2,
                writerHostId: localHostId,
                leaseOwnerHostId: ownerHostId,
                leaseStartUnifiedTsUs: leaseStartUnifiedTsUs
            )
        )
    }

    private func classifyScrollWheelInPooledLocalFocus(
        event: CGEvent,
        nowMonoUs: Int64
    ) -> SoftKvmScrollWheelLeasePolicy.LocalFocusWheelDisposition {
        let isCont = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
        let hasNonZeroDelta: Bool
        if isCont {
            hasNonZeroDelta = (event.getDoubleValueField(.scrollWheelEventPointDeltaAxis1) != 0.0
                || event.getDoubleValueField(.scrollWheelEventPointDeltaAxis2) != 0.0)
        } else {
            hasNonZeroDelta = (event.getIntegerValueField(.scrollWheelEventDeltaAxis1) != 0
                || event.getIntegerValueField(.scrollWheelEventDeltaAxis2) != 0)
        }
        let sourcePid = event.getIntegerValueField(.eventSourceUnixProcessID)
        let scrollPhase = event.getIntegerValueField(.scrollWheelEventScrollPhase)
        let momentumPhase = event.getIntegerValueField(.scrollWheelEventMomentumPhase)
        return SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
            hasNonZeroDelta: hasNonZeroDelta,
            sourceUnixPid: sourcePid,
            scrollPhase: scrollPhase,
            momentumPhase: momentumPhase,
            nowMonoUs: nowMonoUs,
            lastRemoteWheelInjectMonoUs: lastRemoteWheelInjectMonoUs
        )
    }

    /// `PooledLocalFocus` 态下仲裁本机物理鼠标/触控板事件的 `MotionLease`：
    /// 返回获锁事件统一时间戳表示放行，返回 `nil` 表示对端持锁中须 `100%` 吞噬。
    private func evaluateLocalMouseMotionLeaseInPooledLocalFocus(type: CGEventType, event: CGEvent) -> Int64? {
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let eventMonoUs = PeerClockSync.cgEventTimestampToMonoUs(event.timestamp, nowMonoUs: nowMonoUs)
        let eventUnifiedTsUs = localMonoToUnifiedUs(eventMonoUs)
        let clockSnap = peerLink.clockSyncSnapshot
        let raceWindowUs = MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)

        let isPhysicalAction: Bool
        var nextLocalButtons = localHeldMouseButtons
        switch type {
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let dx = event.getIntegerValueField(.mouseEventDeltaX)
            let dy = event.getIntegerValueField(.mouseEventDeltaY)
            isPhysicalAction = (dx != 0 || dy != 0)
        case .leftMouseDown, .rightMouseDown, .otherMouseDown:
            if let btn = decodeMouseButtonEvent(type: type, event: event).0 {
                nextLocalButtons.insert(btn)
            }
            isPhysicalAction = true
        case .leftMouseUp, .rightMouseUp, .otherMouseUp:
            if let btn = decodeMouseButtonEvent(type: type, event: event).0 {
                nextLocalButtons.remove(btn)
            }
            isPhysicalAction = false
        case .scrollWheel:
            switch classifyScrollWheelInPooledLocalFocus(event: event, nowMonoUs: nowMonoUs) {
            case .evaluateAsPhysicalAction:
                isPhysicalAction = true
            case .zeroDeltaNonAction:
                isPhysicalAction = false
            case .inertialMomentumCoasting:
                let pId = peerHostId
                if (!pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs))
                    || isLocalCursorDissociatedForPeerLease {
                    return nil
                }
                return eventUnifiedTsUs
            case .passthroughSyntheticEchoWithoutLease:
                return eventUnifiedTsUs
            }
        default:
            isPhysicalAction = false
        }

        // 若当前本机已处于对端鼠持锁期且物理事件非有效动作（如零位移伪帧），直接吞掉
        let pId = peerHostId
        if !pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs) && !isPhysicalAction {
            return nil
        }

        let decision = motionLease.tryAcquireOrContinue(
            candidateHostId: localHostId,
            candidateOs: "macos",
            otherHostId: pId,
            otherOs: peerOsTag,
            eventUnifiedTsUs: eventUnifiedTsUs,
            nowMonoUs: nowMonoUs,
            buttonsMaskAfter: buttonsMask(from: nextLocalButtons),
            isPhysicalAction: isPhysicalAction,
            epsilonUs: clockSnap.epsilonUs,
            raceWindowUs: raceWindowUs
        )

        switch decision {
        case .swallowIgnore:
            // 若对端持锁中，确保持续解耦但不隐藏光标
            if !pId.isEmpty && motionLease.isHeldByPeer(pId, atMonoUs: nowMonoUs) {
                dissociateLocalMouseForPeerLeaseIfNeeded()
                return nil
            }
            // 对端租约已超时释放但本地仍滞留解耦态时，立即无跳变恢复耦合并放行，杜绝永久滞留解耦态
            if isLocalCursorDissociatedForPeerLease || isMouseDissociated {
                reassociateLocalMouseZeroJumpIfNeeded(fromEventLocation: event.location)
            }
            return eventUnifiedTsUs

        case .granted(let isNewLease, let preemptedHostId, let buttonsToRelease):
            if preemptedHostId != nil && buttonsToRelease != 0 {
                let releasePos = injectedCursorPos
                DispatchQueue.main.async { [weak self] in
                    self?.releaseMouseButtonsMask(buttonsToRelease, at: releasePos, clearRemoteSet: true)
                }
            }
            if isLocalCursorDissociatedForPeerLease || isMouseDissociated {
                reassociateLocalMouseZeroJumpIfNeeded(fromEventLocation: event.location)
            }
            if isNewLease {
                broadcastMotionLeaseSyncIfV2(
                    ownerHostId: localHostId,
                    leaseStartUnifiedTsUs: motionLease.leaseStartUnifiedTsUs
                )
                syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: true)
            }
            return eventUnifiedTsUs
        }
    }

    private func tryAcquireLocalLeaseInRemoteFocus(
        eventUnifiedTsUs: Int64,
        nowMonoUs: Int64,
        buttonsMaskAfter: UInt8,
        isPhysicalAction: Bool
    ) -> MotionLeaseDecision {
        let clockSnap = peerLink.clockSyncSnapshot
        return motionLease.tryAcquireOrContinue(
            candidateHostId: localHostId,
            candidateOs: "macos",
            otherHostId: peerHostId,
            otherOs: peerOsTag,
            eventUnifiedTsUs: eventUnifiedTsUs,
            nowMonoUs: nowMonoUs,
            buttonsMaskAfter: buttonsMaskAfter,
            isPhysicalAction: isPhysicalAction,
            epsilonUs: clockSnap.epsilonUs,
            raceWindowUs: MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)
        )
    }

    /// `PooledLocalFocus` 态下处理本机物理键盘事件：
    /// - 单盘 `> 500ms` 走 `0ms` 原生直通快径（若对端键盘正按住修饰键，原地叠加双源修饰键并集）；
    /// - 双盘 `500ms` 共现期吞掉本机原始物理键入 `UnifiedKeyMergeQueue`，按 `Δ_hold (2~8ms)` + 对立源水位超越严格定序后带 `0x4D494453` 注入。
    private func handleLocalPhysicalKeyInPooledLocalFocus(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        let keyCode = CGKeyCode(event.getIntegerValueField(.keyboardEventKeycode))
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let eventMonoUs = PeerClockSync.cgEventTimestampToMonoUs(event.timestamp, nowMonoUs: nowMonoUs)
        let eventUnifiedTsUs = localMonoToUnifiedUs(eventMonoUs)
        let clockSnap = peerLink.clockSyncSnapshot

        let isDown: Bool
        let isRepeat: Bool
        switch type {
        case .flagsChanged:
            localModifierFlags = event.flags
            isDown = HidKeyMap.modifierIsPressed(for: keyCode, flags: event.flags) ?? false
            isRepeat = false
        case .keyDown:
            localModifierFlags = event.flags
            isDown = true
            isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
        case .keyUp:
            localModifierFlags = event.flags
            isDown = false
            isRepeat = false
        default:
            return Unmanaged.passUnretained(event)
        }

        if isDown {
            localHeldKeyCodes.insert(keyCode)
        } else {
            localHeldKeyCodes.remove(keyCode)
        }

        guard let hidUsage = HidKeyMap.hidUsage(for: keyCode) else {
            if isDown {
                keysPassedToLocalOs.insert(keyCode)
            } else {
                keysPassedToLocalOs.remove(keyCode)
            }
            return Unmanaged.passUnretained(event)
        }

        let seq = nextLocalKeySeq
        nextLocalKeySeq = (nextLocalKeySeq == UInt32.max) ? 1 : (nextLocalKeySeq &+ 1)

        // 单盘 0ms 直通快径（对立盘 > 500ms 未活跃且队列为空）
        if keyMergeQueue.isSingleSourceFastPath(for: .local, atMonoUs: nowMonoUs) {
            keyMergeQueue.noteDirectActivity(
                source: .local,
                unifiedTsUs: eventUnifiedTsUs,
                sourceSeq: seq,
                isPriorityHost: isLocalPriorityHost,
                nowMonoUs: nowMonoUs,
                epsilonUs: clockSnap.epsilonUs
            )
            let transition = perSourceKeys.onKey(source: .local, hidUsage: hidUsage, isDown: isDown)
            if isDown {
                nativePassthroughDownSet.insert(hidUsage)
                keysPassedToLocalOs.insert(keyCode)
            } else {
                nativePassthroughDownSet.remove(hidUsage)
                keysPassedToLocalOs.remove(keyCode)
            }

            if HidKeyMap.isModifier(hidUsage) && !transition.shouldEmitOsEvent {
                // 另一把键盘正按住同一修饰键：吞掉冗余边沿避免提前抬起或重复按下
                return nil
            }
            if !perSourceKeys.heldModifiers(for: .remote).isEmpty {
                event.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: event.flags,
                    heldHidModifiers: transition.unionModifiers,
                    capsLockOn: remoteCapsLockOn,
                    forKeyCode: keyCode
                )
            }
            return Unmanaged.passUnretained(event)
        }

        // 双盘 500ms 共现微滑窗定序态：吞掉原始物理事件入 UnifiedKeyMergeQueue 严格排序后以 0x4D494453 注入
        if !isDown {
            nativePassthroughDownSet.remove(hidUsage)
            keysPassedToLocalOs.remove(keyCode)
        }
        let enqueueResult = keyMergeQueue.enqueue(
            source: .local,
            hidUsage: hidUsage,
            isDown: isDown,
            isRepeat: isRepeat,
            unifiedTsUs: eventUnifiedTsUs,
            sourceSeq: seq,
            isPriorityHost: isLocalPriorityHost,
            nowMonoUs: nowMonoUs,
            epsilonUs: clockSnap.epsilonUs,
            minRttUs: clockSnap.minRttUs
        )
        switch enqueueResult {
        case .directPassthrough(let entry):
            DispatchQueue.main.async { [weak self] in
                self?.emitMergedKeyEntries([entry])
            }
        case .buffered(let ready):
            if !ready.isEmpty {
                DispatchQueue.main.async { [weak self] in
                    self?.emitMergedKeyEntries(ready)
                }
            }
            scheduleKeyMergeTimerIfNeeded()
        }
        return nil
    }

    private func emitMergedKeyEntries(_ entries: [UnifiedKeyMergeQueue.Entry]) {
        guard stateMachine.state.isPooledLocalFocus || isCalibrationSessionActive else { return }
        for entry in entries {
            emitSingleMergedKeyEntry(entry)
        }
    }

    private func emitSingleMergedKeyEntry(_ entry: UnifiedKeyMergeQueue.Entry) {
        let hidUsage = entry.hidUsage
        if isCalibrationSessionActive && hidUsage == HidKeyMap.Usage.escape {
            return
        }
        let (transition, capsLockOn): (PerSourceKeyTracker.KeyTransition, Bool) = withTapStateLock {
            let t = perSourceKeys.onKey(source: entry.source, hidUsage: hidUsage, isDown: entry.isDown)
            heldRemoteHidModifiers = perSourceKeys.heldModifiers(for: .remote)
            if hidUsage == HidKeyMap.Usage.capsLock && entry.isDown && !entry.isRepeat {
                remoteCapsLockOn.toggle()
            }
            return (t, remoteCapsLockOn)
        }

        guard transition.shouldEmitOsEvent else { return }
        guard let keyCode = HidKeyMap.cgKeyCode(for: hidUsage) else { return }

        if HidKeyMap.isModifier(hidUsage) {
            if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: transition.emitIsDown) {
                cg.type = .flagsChanged
                cg.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: cg.flags,
                    heldHidModifiers: transition.unionModifiers,
                    capsLockOn: capsLockOn,
                    forKeyCode: keyCode
                )
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                postSyntheticHidEvent(cg)
            }
            return
        }

        if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: transition.emitIsDown) {
            cg.flags = HidKeyMap.applyingSynthesizedFlags(
                to: cg.flags,
                heldHidModifiers: transition.unionModifiers,
                capsLockOn: capsLockOn,
                forKeyCode: keyCode
            )
            if transition.emitIsDown,
               let chars = HidKeyMap.translatePrintableUnicode(
                   for: keyCode,
                   heldHidModifiers: transition.unionModifiers,
                   capsLockOn: capsLockOn
               ) {
                cg.keyboardSetUnicodeString(stringLength: chars.count, unicodeString: chars)
            }
            if entry.isRepeat {
                cg.setIntegerValueField(.keyboardEventAutorepeat, value: 1)
            }
            cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            postSyntheticHidEvent(cg)
        }
    }

    private func scheduleKeyMergeTimerIfNeeded() {
        let minRttUs = peerLink.clockSyncSnapshot.minRttUs
        guard let deadlineMonoUs = keyMergeQueue.nextDeadlineMonoUs(minRttUs: minRttUs) else {
            disarmKeyMergeTimer()
            return
        }
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        if let existing = keyMergeTimerDeadlineMonoUs,
           existing >= nowMonoUs,
           abs(existing - deadlineMonoUs) <= 200 {
            return
        }

        let timer: DispatchSourceTimer
        if let existing = keyMergeTimer {
            timer = existing
        } else {
            let created = DispatchSource.makeTimerSource(flags: .strict, queue: .main)
            created.setEventHandler { [weak self] in
                MainActor.assumeIsolated {
                    self?.drainKeyMergeQueueIfDue()
                }
            }
            created.resume()
            keyMergeTimer = created
            timer = created
        }

        let delayUs = max(500, Int(deadlineMonoUs - nowMonoUs))
        timer.schedule(deadline: .now() + .microseconds(delayUs), repeating: .never, leeway: .microseconds(250))
        keyMergeTimerDeadlineMonoUs = deadlineMonoUs
    }

    private func disarmKeyMergeTimer() {
        guard keyMergeTimerDeadlineMonoUs != nil else { return }
        keyMergeTimer?.schedule(deadline: .distantFuture, repeating: .never)
        keyMergeTimerDeadlineMonoUs = nil
    }

    private func drainKeyMergeQueueIfDue() {
        keyMergeTimerDeadlineMonoUs = nil
        let ready: [UnifiedKeyMergeQueue.Entry] = withTapStateLock {
            guard stateMachine.state.isPooledLocalFocus else {
                keyMergeQueue.reset()
                return []
            }
            return keyMergeQueue.drainReady(
                nowMonoUs: PeerClockSync.monotonicNowUs(),
                minRttUs: peerLink.clockSyncSnapshot.minRttUs
            )
        }
        if !ready.isEmpty {
            emitMergedKeyEntries(ready)
        }
        scheduleKeyMergeTimerIfNeeded()
    }

    // MARK: - 远端入站处理与本机 CGEvent 注入（PooledLocalFocus）

    private func handleIncomingCrossEnter(_ payload: KvmCrossEnterPayload) {
        recordMainThreadPhase("cross_enter")
        let axTrusted = isAccessibilityTrusted
        if !axTrusted {
            probeAccessibilityTrustedAsync(trigger: "incoming_cross_enter") { [weak self] trusted in
                guard let self, trusted else { return }
                self.reconcilePermissionRefreshTimer()
                self.reconcileEventTap()
                self.evaluateAutoPoolIfNeeded(trigger: "ax_granted")
            }
        }
        guard effectiveEnabled, axTrusted else {
            AppLogger.shared.warning(
                "Soft KVM 拒收远端跨入 (#\(payload.sessionId)): enabled=\(effectiveEnabled), axTrusted=\(axTrusted)，已回发 emergency_reclaim 解锁对端",
                category: .peer
            )
            enqueueOutboundControlJSON(
                msgType: .kvmControlSync,
                value: KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: "",
                    reason: effectiveEnabled ? "ax_untrusted" : "peer_disabled"
                )
            )
            return
        }

        let nowMs = currentStateMachineNowMs()
        if SoftKvmCalibrationPolicy.shouldSuppressIncomingPoolSyncDuringAbortCooldown(
            crossingActive: true,
            nowMs: nowMs,
            cooldownUntilMs: calibrationAbortCooldownUntilMs
        ) {
            AppLogger.shared.info(
                "Soft KVM 校准异常退出冷却期内拒收并发滞后远端跨入 (#\(payload.sessionId))，回发 emergency_reclaim 收敛",
                category: .peer
            )
            enqueueOutboundControlJSON(
                msgType: .kvmControlSync,
                value: KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: "",
                    reason: "calibration_end"
                )
            )
            return
        }
        let clockSnap = peerLink.clockSyncSnapshot
        let ctx = buildContext()
        let epochNowMs = currentCanonicalEpochNowMs()
        let (wasRemoteFocus, oldState, leavingSessionId, effects, afterState, didRestoreCursorInLock): (Bool, SoftKvmState, UInt32, [SoftKvmEffect], SoftKvmState, Bool) = withTapStateLock {
            let wasRemote = stateMachine.state.isPooledRemoteFocus
            let old = stateMachine.state
            let leavingSid = stateMachine.activeSessionId ?? 0
            let fxs = stateMachine.handleIncomingCrossEnter(
                payload,
                context: ctx,
                nowMs: nowMs,
                epsilonUs: clockSnap.epsilonUs,
                epochNowMs: epochNowMs
            )
            let nextState = stateMachine.state
            if nextState.isPooledLocalFocus {
                pendingCrossOriginCursor = nil
                pendingCrossOriginDelta = .zero
                wheelAccumulator.reset()
                cancelWheelPlaybackLocked()
                inboundMouseScaler.reset()
                keyMergeQueue.reset()
                heldRemoteHidModifiers.removeAll()
                heldRemoteMouseButtons.removeAll()
                remoteCapsLockOn = false
            }
            // CRITICAL RACE FIX (#564 -> #565): 在同一把 tapStateLock 临界区内原子完成光标恢复与 returnWarpSpatialFence 武装，
            // 绝不让独立 1000Hz CGEventTap 线程观测到「state 已切 .pooledLocalFocus 但 CGWarp 尚未执行」的微秒空窗。
            var remainingFxs: [SoftKvmEffect] = []
            remainingFxs.reserveCapacity(fxs.count)
            var restoredInLock = false
            for fx in fxs {
                switch fx {
                case .releaseLocalInput(let warpTo):
                    let preserveDrag = preserveLocalDragOnNextRestore
                    preserveLocalDragOnNextRestore = false
                    restoreLocalCursorSafelyOffMain(warpTo: warpTo, preservingActiveLocalDrag: preserveDrag)
                    restoredInLock = true
                case .warpLocalCursor(let target) where nextState.isPooledLocalFocus:
                    let preOrigin = lastLocalCursorPoint != .zero ? lastLocalCursorPoint : nil
                    let clamped = clampToActiveLocalDisplaysOffMain(target)
                    injectedCursorPos = clamped
                    lastLocalCursorPoint = clamped
                    MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                    CGWarpMouseCursorPosition(clamped)
                    let warpNs = DispatchTime.now().uptimeNanoseconds
                    returnWarpTimestampNs = warpNs
                    returnWarpSpatialFence.arm(from: preOrigin, to: clamped, warpTimestampNs: warpNs)
                    stateMachine.syncLocalCursorPosition(clamped)
                default:
                    remainingFxs.append(fx)
                }
            }
            return (wasRemote, old, leavingSid, remainingFxs, nextState, restoredInLock)
        }
        if didRestoreCursorInLock {
            cursorReassertWorkItem?.cancel()
            cursorReassertWorkItem = nil
        }
        if effects.isEmpty && !didRestoreCursorInLock && afterState.isPooledRemoteFocus {
            AppLogger.shared.info(
                "[KVM-GLARE] Mac 跨出优先，忽略对端并发 0x30 (peerSid=#\(payload.sessionId), activeSid=#\(activeSessionId ?? 0), peerUnifiedTsUs=\(payload.unifiedTsUs.map(String.init) ?? "nil"), prevSessionId=\(payload.prevSessionId.map(String.init) ?? "nil"))",
                category: .peer
            )
            return
        }
        guard afterState.isPooledLocalFocus else {
            if !effects.isEmpty || didRestoreCursorInLock {
                let reason = SoftKvmStateMachine.extractReconcileReason(
                    from: effects,
                    oldState: oldState,
                    context: ctx
                )
                applyEffects(effects)
                if wasRemoteFocus {
                    AppLogger.shared.info(
                        "Soft KVM 拓扑门禁拦截远端 0x30[sid=#\(payload.sessionId)]: 从 \(oldState.logLabel) 直接收敛至 state=\(stateMachine.state.logLabel) poolMode=\(stateMachine.ledger.poolMode.logLabel) reason=\(reason)",
                        category: .peer
                    )
                } else {
                    AppLogger.shared.info(
                        "Soft KVM 拓扑门禁拒收远端 0x30[sid=#\(payload.sessionId)]: 保持 state=\(stateMachine.state.logLabel) poolMode=\(stateMachine.ledger.poolMode.logLabel) reason=\(reason)（未切换 CGEventTap / 未解耦本地鼠标）",
                        category: .peer
                    )
                }
            }
            return
        }

        if wasRemoteFocus && deferredDragSM.hasActiveSession {
            // 路径 A：v2 对称 0x30 划回源设备，取消源端菜单栏停泊并续接原生拖拽
            let dragEffects = deferredDragSM.handleCrossLeaveReturnedToSource(sessionId: leavingSessionId)
            if !dragEffects.isEmpty {
                executeOutboundDragEffects(dragEffects, fromEventTap: false)
            }
        }

        let suspendEffects = suspendedReverseSourceDragSM.handleCrossEnterArrived()
        let isResumingSuspendedReverseDrag = suspendEffects.contains(.resumeSuspendedSourceDrag)
        if !isResumingSuspendedReverseDrag && !suspendEffects.isEmpty {
            executeSuspendedReverseSourceDragEffects(suspendEffects, fromEventTap: false)
        }

        disarmKeyMergeTimer()
        isInboundRemoteFileDragActive = false
        remoteLeftMouseDownInjectedToOs = false
        controlledDragOriginCGPoint = nil

        if wasRemoteFocus && didRestoreCursorInLock {
            finishGlowArrival(on: payload.targetDisplayKey, at: CGPoint(x: payload.entryX, y: payload.entryY))
        }
        applyEffects(effects)

        if wasRemoteFocus && leavingSessionId != 0 {
            lastCrossLeaveSessionId = leavingSessionId
            lastCrossLeaveAtMs = nowMs
        }

        // 继承 0x30 携带的 MotionLease 租约归属与按住按键，确保跨缝运动锁零中断（SYMMETRIC_KVM_SPEC §3.1.2.4）
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let fallbackUnifiedTsUs = localMonoToUnifiedUs(nowMonoUs)
        let effectiveLeaseOwner: String = withTapStateLock {
            if let leaseOwner = payload.leaseOwnerHostId, !leaseOwner.isEmpty {
                let isPeerOwner = (leaseOwner.lowercased() != localHostIdCached.lowercased())
                let ownerOs = isPeerOwner ? cachedPeerOsTag : "macos"
                let inheritedMask = payload.heldButtonsMask ?? 0
                motionLease.inheritLease(
                    holderHostId: leaseOwner,
                    holderOs: ownerOs,
                    leaseStartUnifiedTsUs: payload.unifiedTsUs ?? fallbackUnifiedTsUs,
                    nowMonoUs: nowMonoUs,
                    heldButtonsMask: inheritedMask
                )
                if isPeerOwner {
                    heldRemoteMouseButtons = buttonsFromMask(inheritedMask)
                    dissociateLocalMouseForPeerLeaseIfNeededOffMain(preservingInjectedCursorPos: true)
                } else {
                    isLocalCursorDissociatedForPeerLease = false
                    if isMouseDissociated {
                        CGAssociateMouseAndMouseCursorPosition(1)
                        isMouseDissociated = false
                    }
                }
            } else {
                motionLease.inheritLease(
                    holderHostId: cachedPeerHostId,
                    holderOs: cachedPeerOsTag,
                    leaseStartUnifiedTsUs: fallbackUnifiedTsUs,
                    nowMonoUs: nowMonoUs,
                    heldButtonsMask: payload.heldButtonsMask ?? 0
                )
                dissociateLocalMouseForPeerLeaseIfNeededOffMain(preservingInjectedCursorPos: true)
            }
            return motionLease.holderHostId.isEmpty
                ? (payload.leaseOwnerHostId ?? cachedPeerHostId)
                : motionLease.holderHostId
        }
        let inheritedMask = payload.heldButtonsMask ?? 0
        AppLogger.shared.info(
            String(
                format: "Soft KVM 收到远端跨入 0x30[sid=#%u prevSid=#%u] from=%@ targetDisplayKey=%@ entry=(%.1f,%.1f) clamped=(%.1f,%.1f) wasRemoteFocus=%@ leaseOwner=%@ heldMask=0x%02X",
                payload.sessionId,
                payload.prevSessionId ?? 0,
                payload.fromHostId,
                payload.targetDisplayKey,
                payload.entryX, payload.entryY,
                injectedCursorPos.x, injectedCursorPos.y,
                wasRemoteFocus ? "1" : "0",
                effectiveLeaseOwner,
                inheritedMask
            ),
            category: .peer
        )

        if wasRemoteFocus && !isCalibrationSessionActive && reverseInboundDragSM.hasPendingSession {
            let revEffects = reverseInboundDragSM.activateOnCrossLeave(
                leavingSessionId: leavingSessionId,
                triggerStillHeld: stateMachine.state.isPooledLocalFocus && stateMachine.isLocalCrossingChannelOpen,
                physicalLeftDown: localHeldMouseButtons.contains(.left) || physicalLeftHeldInRemoteSession,
                localHostId: peerLink.localHostId
            )
            if !revEffects.isEmpty {
                executeReverseInboundDragEffects(revEffects, dropPoint: lastLocalCursorPoint, fromEventTap: false)
            }
        }

        if isResumingSuspendedReverseDrag {
            heldRemoteMouseButtons.insert(.left)
            stateMachine.restoreHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: nowMs)
            controlledDragStartPoint = injectedCursorPos
            controlledDragThresholdMet = true
            activeDragGestureId &+= 1
            controlledDragGestureId = activeDragGestureId
            resumedReverseSourceCandidate = lastSuspendedReverseDragCandidate
            lastSuspendedReverseDragCandidate = nil
            suspendedReverseDragParkPoint = nil

            if let cg = CGEvent(
                mouseEventSource: injectedEventSource,
                mouseType: .leftMouseDragged,
                mouseCursorPosition: injectedCursorPos,
                mouseButton: .left
            ) {
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: perSourceKeys.unionHeldModifiers(),
                    capsLockOn: remoteCapsLockOn
                )
                postSyntheticHidEvent(cg)
            }
            AppLogger.shared.info(
                "Path A 收到 0x30 CrossEnter，已无缝恢复挂起的反向拖拽会话 (session=#\(payload.sessionId))",
                category: .peer
            )
        } else {
            controlledDragStartPoint = nil
            controlledDragThresholdMet = false
            controlledDragGestureId = 0
            resumedReverseSourceCandidate = nil
            lastSuspendedReverseDragCandidate = nil
            suspendedReverseDragParkPoint = nil
        }

        if stateMachine.state.isPooledLocalFocus
            && !isPeerLeaseHoldingLocalCursor
            && !reverseInboundDragSM.shouldInterceptLocalLeftDrag
            && mouseLeftPassedToLocalOs
            && localDragThresholdMet
            && !isCalibrationSessionActive {
            dragMonitor.onTriggerArmedChanged(
                gestureId: activeDragGestureId,
                isLocalDragThresholdMet: true,
                isTriggerArmed: stateMachine.isLocalCrossingChannelOpen
            )
        }
    }

    private func handleIncomingCrossLeave(
        _ payload: KvmCrossLeavePayload,
        rawPayloadContainsSecureDesktopUac: Bool = false
    ) {
        recordMainThreadPhase("cross_leave")
        let leavingSessionId = stateMachine.activeSessionId ?? payload.sessionId
        let nowMs = currentStateMachineNowMs()
        let rawReturn = CGPoint(x: payload.returnX, y: payload.returnY)
        let clampedReturn = clampToActiveLocalDisplays(rawReturn)
        if rawPayloadContainsSecureDesktopUac || payload.reason.contains("secure_desktop_uac") {
            recordSecureDesktopUacBounceNotice(source: "KvmCrossLeave(\(payload.reason))")
        }
        AppLogger.shared.info(
            String(
                format: "Soft KVM 跨回坐标[#%u] reason=%@ disp=%@ raw=(%.1f,%.1f) clamped=(%.1f,%.1f)",
                payload.sessionId,
                payload.reason,
                payload.returnDisplayKey,
                rawReturn.x, rawReturn.y,
                clampedReturn.x, clampedReturn.y
            ),
            category: .peer
        )
        if deferredDragSM.hasActiveSession {
            let dragEffects = deferredDragSM.handleCrossLeaveReturnedToSource(sessionId: payload.sessionId)
            if !dragEffects.isEmpty {
                executeOutboundDragEffects(dragEffects, fromEventTap: false)
            }
        }
        let ctx = buildContext()
        let (effects, didRestoreInLock): ([SoftKvmEffect], Bool) = withTapStateLock {
            let fxs = stateMachine.handleIncomingCrossLeave(
                payload,
                context: ctx,
                nowMs: nowMs
            )
            var remainingFxs: [SoftKvmEffect] = []
            remainingFxs.reserveCapacity(fxs.count)
            var restored = false
            for fx in fxs {
                if case .releaseLocalInput(let warpTo) = fx {
                    let preserveDrag = preserveLocalDragOnNextRestore
                    preserveLocalDragOnNextRestore = false
                    restoreLocalCursorSafelyOffMain(warpTo: warpTo, preservingActiveLocalDrag: preserveDrag)
                    restored = true
                } else {
                    remainingFxs.append(fx)
                }
            }
            return (remainingFxs, restored)
        }
        if didRestoreInLock {
            cursorReassertWorkItem?.cancel()
            cursorReassertWorkItem = nil
            if payload.reason == "edge_return" && !rawPayloadContainsSecureDesktopUac {
                finishGlowArrival(on: payload.returnDisplayKey, at: rawReturn)
            }
        }
        applyEffects(effects)

        if leavingSessionId != 0 {
            withTapStateLock {
                lastCrossLeaveSessionId = leavingSessionId
                lastCrossLeaveAtMs = nowMs
            }
        }

        if let leaseOwner = payload.leaseOwnerHostId, !leaseOwner.isEmpty, withTapStateLock({ stateMachine.state.isPooledLocalFocus }) {
            let nowMonoUs = PeerClockSync.monotonicNowUs()
            let fallbackTs = localMonoToUnifiedUs(nowMonoUs)
            withTapStateLock {
                let isPeerOwner = (leaseOwner.lowercased() != localHostIdCached.lowercased())
                motionLease.inheritLease(
                    holderHostId: leaseOwner,
                    holderOs: isPeerOwner ? cachedPeerOsTag : "macos",
                    leaseStartUnifiedTsUs: payload.unifiedTsUs ?? fallbackTs,
                    nowMonoUs: nowMonoUs,
                    heldButtonsMask: payload.heldButtonsMask ?? 0
                )
                if isPeerOwner {
                    dissociateLocalMouseForPeerLeaseIfNeededOffMain(preservingInjectedCursorPos: true)
                }
            }
        }

        if !isCalibrationSessionActive && reverseInboundDragSM.hasPendingSession {
            let revEffects = reverseInboundDragSM.activateOnCrossLeave(
                leavingSessionId: leavingSessionId,
                triggerStillHeld: stateMachine.state.isPooledLocalFocus && stateMachine.isLocalCrossingChannelOpen,
                physicalLeftDown: localHeldMouseButtons.contains(.left) || physicalLeftHeldInRemoteSession,
                localHostId: peerLink.localHostId
            )
            if !revEffects.isEmpty {
                executeReverseInboundDragEffects(revEffects, dropPoint: lastLocalCursorPoint, fromEventTap: false)
            }
        }

        if stateMachine.state.isPooledLocalFocus
            && !isPeerLeaseHoldingLocalCursor
            && !reverseInboundDragSM.shouldInterceptLocalLeftDrag
            && mouseLeftPassedToLocalOs
            && localDragThresholdMet
            && !isCalibrationSessionActive {
            dragMonitor.onTriggerArmedChanged(
                gestureId: activeDragGestureId,
                isLocalDragThresholdMet: true,
                isTriggerArmed: stateMachine.isLocalCrossingChannelOpen
            )
        }
    }

    private func handleIncomingInputBatch(_ batch: KvmInputBatch) {
        let nowMs = currentStateMachineNowMs()
        let ctx = buildContext()
        let (prevArmedOnRemote, events, effects, _, isPooledRemoteFocus, activeSid, currentArmedOnRemote): (Bool, [KvmInputEvent], [SoftKvmEffect], Bool, Bool, UInt32?, Bool) = withTapStateLock {
            let prevArmed = stateMachine.isCrossingArmedOnRemote
            let (evs, fxs) = stateMachine.handleIncomingInputBatch(
                batch,
                context: ctx,
                nowMs: nowMs
            )
            return (prevArmed, evs, fxs, stateMachine.state.isPooledLocalFocus, stateMachine.state.isPooledRemoteFocus, stateMachine.activeSessionId, stateMachine.isCrossingArmedOnRemote)
        }
        applyEffects(effects)

        guard withTapStateLock({ stateMachine.state.isPooledLocalFocus }) else {
            if isPooledRemoteFocus,
               !batch.events.isEmpty,
               nowMs - lastRemoteFocusInboundBatchWarnMs >= 2_000 {
                lastRemoteFocusInboundBatchWarnMs = nowMs
                AppLogger.shared.warning(
                    "[KVM-DIAG] 处于 PooledRemoteFocus(#\(activeSid ?? 0)) 时收到对端非空 0x32 实帧 (batchSid=#\(batch.sessionId), events=\(batch.events.count))，保持原状态静默忽略（不自动触发 emergency_reclaim）",
                    category: .peer
                )
            }
            return
        }

        if currentArmedOnRemote != prevArmedOnRemote,
           !isCalibrationSessionActive,
           !overlay.hasActiveRemoteDragOverlay {
            let leftHeld = withTapStateLock { heldRemoteMouseButtons.contains(.left) }
            if let resumed = resumedReverseSourceCandidate, leftHeld {
                let state: CursorPortalOverlayController.DragOverlayState = currentArmedOnRemote
                    ? .fileDrag(iconKind: resumed.iconKind, itemCount: resumed.itemCount)
                    : .none
                overlay.setLocalDragOverlay(state, cursorCGPoint: currentInjectedCursorPos)
                withTapStateLock { cachedOverlayHasActiveDragBadge = overlay.hasActiveDragBadge }
            } else {
                dragMonitor.onTriggerArmedChanged(
                    gestureId: leftHeld ? controlledDragGestureId : nil,
                    isLocalDragThresholdMet: controlledDragThresholdMet,
                    isTriggerArmed: currentArmedOnRemote
                )
            }
        }

        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let clockSnap = peerLink.clockSyncSnapshot
        let epsilonUs = clockSnap.epsilonUs
        let raceWindowUs = MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)
        let trailer = batch.timingTrailer
        let senderSynced = batch.flags.contains(.senderClockSynced)
        let isRawUnscaled = batch.flags.contains(.rawUnscaledMouseDelta)
        let pId = peerHostId
        let pOs = peerOsTag
        var didNotifyLeaseSyncForBatch = false

        func resolveRemoteEventTsUs(at index: Int, preferLeaseStart: Bool = false) -> Int64 {
            if let trailer {
                let rawTs = (preferLeaseStart && trailer.leaseStartUnifiedTsUs != 0)
                    ? trailer.leaseStartUnifiedTsUs
                    : trailer.eventUnifiedTsUs(at: index)
                if senderSynced {
                    return rawTs
                }
                return clockSnap.peerToUnifiedUs(
                    rawTs,
                    localOs: "macos",
                    peerOs: pOs,
                    localHostId: localHostId,
                    peerHostId: pId
                )
            }
            return localMonoToUnifiedUs(nowMonoUs)
        }

        for (idx, ev) in events.enumerated() {
            switch ev.kind {
            case .mouseMoveRelative, .mouseButton, .mouseWheel:
                let eventTsUs = resolveRemoteEventTsUs(at: idx, preferLeaseStart: false)
                let leaseCandidateTsUs = resolveRemoteEventTsUs(at: idx, preferLeaseStart: batch.flags.contains(.motionLeaseClaim))
                var nextRemoteButtons = withTapStateLock { heldRemoteMouseButtons }
                let isPhysicalAction: Bool
                switch ev.kind {
                case .mouseMoveRelative:
                    isPhysicalAction = (ev.valX != 0 || ev.valY != 0)
                case .mouseButton:
                    if let btn = KvmMouseButton(rawValue: ev.code) {
                        if ev.isMouseButtonDown {
                            nextRemoteButtons.insert(btn)
                        } else {
                            nextRemoteButtons.remove(btn)
                        }
                    }
                    isPhysicalAction = ev.isMouseButtonDown
                case .mouseWheel:
                    isPhysicalAction = (ev.valX != 0 || ev.valY != 0)
                case .keyEvent:
                    isPhysicalAction = false
                }

                if !isCalibrationSessionActive && !pId.isEmpty {
                    let decision = withTapStateLock {
                        motionLease.tryAcquireOrContinue(
                            candidateHostId: pId,
                            candidateOs: pOs,
                            otherHostId: localHostId,
                            otherOs: "macos",
                            eventUnifiedTsUs: leaseCandidateTsUs,
                            nowMonoUs: nowMonoUs,
                            buttonsMaskAfter: buttonsMask(from: nextRemoteButtons),
                            isPhysicalAction: isPhysicalAction,
                            epsilonUs: epsilonUs,
                            raceWindowUs: raceWindowUs
                        )
                    }
                    switch decision {
                    case .swallowIgnore(let currentHolder, let shouldNotify):
                        if shouldNotify && !didNotifyLeaseSyncForBatch && currentHolder.lowercased() == localHostId.lowercased() {
                            didNotifyLeaseSyncForBatch = true
                            let leaseStart = withTapStateLock { motionLease.leaseStartUnifiedTsUs }
                            broadcastMotionLeaseSyncIfV2(
                                ownerHostId: localHostId,
                                leaseStartUnifiedTsUs: leaseStart
                            )
                        }
                        continue
                    case .granted(let isNewLease, let preemptedHostId, let buttonsToRelease):
                        if preemptedHostId?.lowercased() == localHostId.lowercased() && buttonsToRelease != 0 {
                            releaseMouseButtonsMask(buttonsToRelease, at: currentInjectedCursorPos, clearRemoteSet: false)
                        }
                        withTapStateLock { dissociateLocalMouseForPeerLeaseIfNeededOffMain() }
                        if isNewLease {
                            syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                        }
                    }
                }

                let eventToInject: KvmInputEvent
                if ev.kind == .mouseMoveRelative {
                    let scaled = withTapStateLock {
                        inboundMouseScaler.scaleDelta(
                            sessionId: batch.sessionId,
                            dx: ev.valX,
                            dy: ev.valY,
                            isRawUnscaled: isRawUnscaled,
                            nowUs: UInt64(max(0, nowMonoUs))
                        )
                    }
                    if scaled.dx == 0 && scaled.dy == 0 {
                        continue
                    }
                    eventToInject = .mouseMove(dx: scaled.dx, dy: scaled.dy)
                } else {
                    eventToInject = ev
                }

                injectRemoteEvent(eventToInject, nowMs: nowMs, eventUnifiedTsUs: eventTsUs)
                if !withTapStateLock({ stateMachine.state.isPooledLocalFocus }) {
                    return
                }

            case .keyEvent:
                let eventTsUs = resolveRemoteEventTsUs(at: idx, preferLeaseStart: false)
                let sourceSeq: UInt32
                if let trailer {
                    sourceSeq = trailer.eventSourceSeq(at: idx)
                } else {
                    sourceSeq = nextRemoteFallbackKeySeq
                    nextRemoteFallbackKeySeq = (nextRemoteFallbackKeySeq == UInt32.max) ? 1 : (nextRemoteFallbackKeySeq &+ 1)
                }

                let enqueueResult = withTapStateLock {
                    keyMergeQueue.enqueue(
                        source: .remote,
                        hidUsage: ev.code,
                        isDown: ev.isKeyDown,
                        isRepeat: ev.isKeyRepeat,
                        unifiedTsUs: eventTsUs,
                        sourceSeq: sourceSeq,
                        isPriorityHost: !isLocalPriorityHost,
                        nowMonoUs: nowMonoUs,
                        epsilonUs: epsilonUs,
                        minRttUs: clockSnap.minRttUs
                    )
                }
                switch enqueueResult {
                case .directPassthrough(let entry):
                    emitSingleMergedKeyEntry(entry)
                case .buffered(let ready):
                    if !ready.isEmpty {
                        emitMergedKeyEntries(ready)
                    }
                    scheduleKeyMergeTimerIfNeeded()
                }
            }
        }
    }

    private func handleIncomingKeyUpSweep(_ payload: KvmKeyUpSweepPayload) {
        let (effects, remoteOnlyKeys): ([SoftKvmEffect], [UInt16]) = withTapStateLock {
            let fxs = stateMachine.handleIncomingKeyUpSweep(payload)
            let remoteOnly = perSourceKeys.sweepRemoteOnly()
            heldRemoteHidModifiers = perSourceKeys.heldModifiers(for: .remote)
            return (fxs, remoteOnly)
        }
        if !remoteOnlyKeys.isEmpty {
            postKeyUpEvents(for: remoteOnlyKeys, clearAllTrackers: false)
        }
        for fx in effects {
            if case .executeLocalKeyUpSweep(_, let buttons) = fx, !buttons.isEmpty {
                executeLocalKeyUpSweep(keys: [], buttons: buttons)
            }
        }
    }

    private func handleIncomingControlSync(
        _ payload: KvmControlSyncPayload,
        rawPayloadContainsSecureDesktopUac: Bool = false
    ) {
        recordMainThreadPhase("control_sync")
        if rawPayloadContainsSecureDesktopUac
            || payload.action.contains("secure_desktop_uac")
            || payload.targetDisplayKey.contains("secure_desktop_uac") {
            recordSecureDesktopUacBounceNotice(source: "KvmControlSync(\(payload.action))")
        }
        if payload.action == KvmControlSyncPayload.actionRoleSync {
            // Soft KVM v2 彻底废除主从角色：收到旧端 role_sync 静默忽略保兼容
            return
        }
        if payload.action == KvmControlSyncPayload.actionMotionLeaseSync {
            if let ownerId = payload.leaseOwnerHostId, !ownerId.isEmpty {
                let clockSnap = peerLink.clockSyncSnapshot
                let nowMonoUs = PeerClockSync.monotonicNowUs()
                let isPeerOwner = (ownerId.lowercased() != localHostId.lowercased())
                let ownerOs = isPeerOwner ? peerOsTag : "macos"
                let leaseTs = payload.leaseStartUnifiedTsUs ?? localMonoToUnifiedUs(nowMonoUs)
                let res = motionLease.applyRemoteLeaseSync(
                    leaseOwnerHostId: ownerId,
                    leaseOwnerOs: ownerOs,
                    leaseStartUnifiedTsUs: leaseTs,
                    localHostId: localHostId,
                    localOs: "macos",
                    nowMonoUs: nowMonoUs,
                    epsilonUs: clockSnap.epsilonUs,
                    raceWindowUs: MotionLeaseArbiter.raceWindowUs(minRttUs: clockSnap.minRttUs)
                )
                if res.accepted {
                    if res.buttonsToReleaseForLocal != 0 && stateMachine.state.isPooledLocalFocus {
                        releaseMouseButtonsMask(res.buttonsToReleaseForLocal, at: injectedCursorPos, clearRemoteSet: false)
                    }
                    if isPeerOwner && stateMachine.state.isPooledLocalFocus {
                        dissociateLocalMouseForPeerLeaseIfNeeded()
                    }
                    syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                }
            }
            return
        }
        if let incomingHz = payload.pollingHz, Self.isValidPollingRateHz(incomingHz) {
            remoteAuthoritativePollingHz = incomingHz
            syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
        }
        if payload.action == KvmControlSyncPayload.actionPollingRateSync {
            return
        }
        // Fix 1：入站 crossing_mode_sync(active=true) 开关与辅助功能权限门控
        // 严禁在 !AXIsProcessTrusted() 时调用 stateMachine.handleIncomingControlSync 进入 .pooledRemoteFocus；
        // 线上传输 reason 必须为 "peer_disabled"（兼容 Windows 端防重试风暴门控），本地日志记录 ax_untrusted。
        var axTrustedForStateMachine = isAccessibilityTrusted
        if payload.action == KvmControlSyncPayload.actionCrossingModeSync,
           payload.crossingActive == true {
            let axTrusted = isAccessibilityTrusted
            if !axTrusted {
                probeAccessibilityTrustedAsync(trigger: "incoming_control_sync") { [weak self] trusted in
                    guard let self, trusted else { return }
                    self.reconcilePermissionRefreshTimer()
                    self.reconcileEventTap()
                    self.evaluateAutoPoolIfNeeded(trigger: "ax_granted")
                }
            }
            axTrustedForStateMachine = axTrusted
            if case .reject(let wireReason, let diagnosticReason) = SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                effectiveEnabled: effectiveEnabled,
                axTrusted: axTrusted
            ) {
                if !axTrusted {
                    reconcilePermissionRefreshTimer()
                    if stateMachine.state.isPooled || isMouseDissociated {
                        triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
                    }
                    AppLogger.shared.warning(
                        "Soft KVM 拒收对端 crossing_mode_sync(active=true): diagnosticReason=\(diagnosticReason), wireReason=\(wireReason)，保持 .locked 并等待辅助功能权限",
                        category: .peer
                    )
                }
                enqueueOutboundControlJSON(
                    msgType: .kvmControlSync,
                    value: KvmControlSyncPayload(
                        sessionId: payload.sessionId,
                        action: KvmControlSyncPayload.actionCrossingModeReject,
                        targetDisplayKey: "",
                        crossingActive: false,
                        cursorLockedOnPeer: false,
                        reason: wireReason,
                        epochMs: payload.epochMs,
                        kvmSymVer: 2,
                        writerHostId: localHostId
                    )
                )
                return
            }

            // Fix 3：abort_safety（preserveKvm=false）异常退出冷却期内，抑制并发滞后的对端入池 sync 包防 3ms 瞬时重入
            let nowMs = currentStateMachineNowMs()
            if SoftKvmCalibrationPolicy.shouldSuppressIncomingPoolSyncDuringAbortCooldown(
                crossingActive: true,
                nowMs: nowMs,
                cooldownUntilMs: calibrationAbortCooldownUntilMs
            ) {
                AppLogger.shared.info(
                    "Soft KVM 实屏校准异常退出冷却期内抑制并发滞后 crossing_mode_sync(active=true) (remainingMs=\(calibrationAbortCooldownUntilMs - nowMs))，回发 emergency_reclaim 收敛对端",
                    category: .peer
                )
                enqueueOutboundControlJSON(
                    msgType: .kvmControlSync,
                    value: KvmControlSyncPayload(
                        sessionId: payload.sessionId,
                        action: KvmControlSyncPayload.actionEmergencyReclaim,
                        targetDisplayKey: "",
                        reason: "calibration_end"
                    )
                )
                return
            }

            // Fix 3 (P1)：锁屏 / 会话非活跃 / SecureEventInput / 刚解锁 2000ms 本地焦点保护窗拦截，
            // 防止解锁瞬间被对端 unsolicited auto_pool 强行带入 .pooledRemoteFocus 并在 entry=nil 处吞没本地光标
            probeSecureEventInputBoundaryAsync(minIntervalSec: 0.25)
            let isSecureInput = lastSecureEventInputEnabled
            if case .reject(let wireReason, let diagnosticReason) = SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: stateMachine.state == .locked,
                isScreenLockedOrSessionInactive: isScreenLockedOrSessionInactive,
                isSecureEventInputEnabled: isSecureInput,
                nowMs: nowMs,
                recentUnlockLocalFocusUntilMs: recentUnlockLocalFocusUntilMs,
                localHostId: localHostId,
                activeFocusHostId: payload.activeFocusHostId,
                reason: payload.reason
            ) {
                AppLogger.shared.info(
                    "Soft KVM 拦截入站 crossing_mode_sync(active=true): diagnosticReason=\(diagnosticReason), wireReason=\(wireReason)",
                    category: .peer
                )
                enqueueOutboundControlJSON(
                    msgType: .kvmControlSync,
                    value: KvmControlSyncPayload(
                        sessionId: payload.sessionId,
                        action: KvmControlSyncPayload.actionCrossingModeReject,
                        targetDisplayKey: "",
                        crossingActive: false,
                        cursorLockedOnPeer: false,
                        reason: wireReason,
                        epochMs: payload.epochMs,
                        kvmSymVer: 2,
                        writerHostId: localHostId
                    )
                )
                if wireReason == "recent_unlock_local_focus" {
                    evaluateAutoPoolIfNeeded(trigger: "screen_unlocked_reclaim")
                }
                return
            }

            // 收到对端 `auto_pool` / `auto_pool_keep_focus` 时（无论 `.locked` 还是 `.pooledLocalFocus`），补充一次零轮询开销的硬件空闲时间探查
            let normalizedIncomingReason = (payload.reason ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            if (stateMachine.state == .locked || stateMachine.state.isPooledLocalFocus),
               (normalizedIncomingReason == "auto_pool" || normalizedIncomingReason == "auto_pool_keep_focus") {
                probeLocalHidPhysicalInputIfNeeded(nowMs: nowMs)
            }
        }
        let prevState = stateMachine.state
        let prevEpochWatermark = max(stateMachine.ledger.poolEpochMs, stateMachine.lastCrossingSyncEpochMs)
        let prevArmedOnRemote = stateMachine.isCrossingArmedOnRemote
        if payload.action == KvmControlSyncPayload.actionCrossingModeSync {
            probeSecureEventInputBoundaryAsync(minIntervalSec: 0.25)
        }
        let ctx = buildContext()
        var preferredReturnPoint: CGPoint?
        var hadActiveDrag = false
        if payload.action == KvmControlSyncPayload.actionEmergencyReclaim {
            hadActiveDrag = hasActiveCrossDeviceDrag
            if stateMachine.state.isCrossedToPeer,
               let center = trackAndResolvePreferredReturnPoint(
                   localTopology: ctx.localTopology,
                   isCrossedToPeer: true
               ) {
                refreshCachedDisplayRects()
                preferredReturnPoint = center
            }
            abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
            abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
            abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
        }
        let controlSyncNowMs = currentStateMachineNowMs()
        let localCursor = currentCursorCGPoint()
        let epochNowMs = currentCanonicalEpochNowMs()
        if payload.action == KvmControlSyncPayload.actionCrossingModeReject {
            autoPoolBackoffUntilMs = controlSyncNowMs + 10_000
        }
        let (localIdleBefore, effects, afterState, afterPoolModeRaw): (Int64?, [SoftKvmEffect], SoftKvmState, UInt8) = withTapStateLock {
            let idleBefore = stateMachine.currentLocalInputIdleMs(nowMs: controlSyncNowMs)
            let fxs = stateMachine.handleIncomingControlSync(
                payload,
                context: ctx,
                nowMs: controlSyncNowMs,
                preferredReturnPoint: preferredReturnPoint,
                localCursor: localCursor,
                hasActiveDrag: hadActiveDrag,
                axTrusted: axTrustedForStateMachine,
                epochNowMs: epochNowMs
            )
            if stateMachine.lastCrossingSyncEpochMs > lastOutboundCrossingEpochMs {
                lastOutboundCrossingEpochMs = stateMachine.lastCrossingSyncEpochMs
            }
            return (idleBefore, fxs, stateMachine.state, stateMachine.ledger.poolMode.rawValue)
        }
        if payload.action == KvmControlSyncPayload.actionCrossingModeSync {
            if !prevState.isPooledRemoteFocus && afterState.isPooledRemoteFocus {
                AppLogger.shared.info(
                    "Soft KVM 入站 0x34 切入 PooledRemoteFocus: reason=\(payload.reason ?? "<nil>"), epochMs=\(payload.epochMs.map(String.init) ?? "nil"), localEpochMs=\(prevEpochWatermark), activeFocusHostId=\(payload.activeFocusHostId ?? "<nil>"), senderIdleMs=\(payload.senderIdleMs.map(String.init) ?? "nil"), localIdleMs=\(localIdleBefore.map(String.init) ?? "nil"), prevState=\(prevState.logLabel), poolMode=\(afterPoolModeRaw)",
                    category: .peer
                )
            }
            for fx in effects {
                if case .sendControlSync(let outPayload) = fx {
                    if outPayload.action == KvmControlSyncPayload.actionCrossingModeSync,
                       outPayload.reason == "auto_pool_keep_focus" {
                        AppLogger.shared.info(
                            "Soft KVM 入站 0x34 触发防抢焦点 (auto_pool_keep_focus): incomingReason=\(payload.reason ?? "<nil>"), incomingEpochMs=\(payload.epochMs.map(String.init) ?? "nil"), replyEpochMs=\(outPayload.epochMs.map(String.init) ?? "nil"), senderIdleMs=\(payload.senderIdleMs.map(String.init) ?? "nil"), localIdleMs=\(localIdleBefore.map(String.init) ?? "nil"), prevState=\(prevState.logLabel)",
                            category: .peer
                        )
                    } else if outPayload.action == KvmControlSyncPayload.actionCrossingModeReject {
                        AppLogger.shared.info(
                            "Soft KVM 入站 0x34 触发门禁拒收 (crossing_mode_reject): rejectReason=\(outPayload.reason ?? "<nil>"), incomingReason=\(payload.reason ?? "<nil>"), incomingEpochMs=\(payload.epochMs.map(String.init) ?? "nil"), localEpochMs=\(prevEpochWatermark), prevState=\(prevState.logLabel)",
                            category: .peer
                        )
                    }
                }
            }
        }
        applyEffects(effects)

        // 若 crossing_mode_sync 携带了租约持有者，顺带对账镜像
        if payload.action == KvmControlSyncPayload.actionCrossingModeSync,
           withTapStateLock({ stateMachine.state.isPooled }),
           let leaseOwner = payload.leaseOwnerHostId, !leaseOwner.isEmpty {
            let nowMonoUs = PeerClockSync.monotonicNowUs()
            let fallbackTs = localMonoToUnifiedUs(nowMonoUs)
            withTapStateLock {
                let isPeerOwner = (leaseOwner.lowercased() != localHostIdCached.lowercased())
                motionLease.inheritLease(
                    holderHostId: leaseOwner,
                    holderOs: isPeerOwner ? cachedPeerOsTag : "macos",
                    leaseStartUnifiedTsUs: payload.leaseStartUnifiedTsUs ?? fallbackTs,
                    nowMonoUs: nowMonoUs,
                    heldButtonsMask: 0
                )
                if isPeerOwner && stateMachine.state.isPooledLocalFocus {
                    dissociateLocalMouseForPeerLeaseIfNeededOffMain()
                }
            }
        }

        if stateMachine.state.isPooledLocalFocus,
           stateMachine.isCrossingArmedOnRemote != prevArmedOnRemote,
           !isCalibrationSessionActive,
           !overlay.hasActiveRemoteDragOverlay {
            if let resumed = resumedReverseSourceCandidate, heldRemoteMouseButtons.contains(.left) {
                let state: CursorPortalOverlayController.DragOverlayState = stateMachine.isCrossingArmedOnRemote
                    ? .fileDrag(iconKind: resumed.iconKind, itemCount: resumed.itemCount)
                    : .none
                overlay.setLocalDragOverlay(state, cursorCGPoint: injectedCursorPos)
            } else if isPeerLeaseHoldingLocalCursor {
                dragMonitor.onTriggerArmedChanged(
                    gestureId: heldRemoteMouseButtons.contains(.left) ? controlledDragGestureId : nil,
                    isLocalDragThresholdMet: controlledDragThresholdMet,
                    isTriggerArmed: stateMachine.isCrossingArmedOnRemote
                )
            }
        }
    }

    private func injectRemoteEvent(_ event: KvmInputEvent, nowMs: Int64, eventUnifiedTsUs: Int64) {
        switch event.kind {
        case .mouseMoveRelative:
            if isCalibrationSessionActive, let cal = calibrationController, cal.isSeamDragging {
                if let nextPt = cal.handleLeftMouseDragged(
                    deltaX: Double(event.valX),
                    deltaY: Double(event.valY),
                    isRemoteInjected: true
                ) {
                    injectedCursorPos = nextPt
                }
                return
            }
            let prevPos = injectedCursorPos
            let candidatePos = clampToActiveLocalDisplays(CGPoint(
                x: injectedCursorPos.x + CGFloat(event.valX),
                y: injectedCursorPos.y + CGFloat(event.valY)
            ))

            if heldRemoteMouseButtons.contains(.left) && !isCalibrationSessionActive && !overlay.hasActiveRemoteDragOverlay {
                if controlledDragStartPoint == nil {
                    controlledDragStartPoint = candidatePos
                }
                if !controlledDragThresholdMet, let start = controlledDragStartPoint {
                    let dist = hypot(Double(candidatePos.x - start.x), Double(candidatePos.y - start.y))
                    if dist >= 4.0 {
                        controlledDragThresholdMet = true
                        dragMonitor.onLocalDragThresholdMet(
                            gestureId: controlledDragGestureId,
                            isTriggerArmed: stateMachine.isLocalCrossingChannelOpen || stateMachine.isCrossingArmedOnRemote
                        )
                    }
                }
            }

            let isControlledDragging = heldRemoteMouseButtons.contains(.left)
                && controlledDragThresholdMet
                && !isCalibrationSessionActive
                && !overlay.hasActiveRemoteDragOverlay
            let promotableControlledCandidate: LocalDragCandidateIndex?
            if isControlledDragging {
                let candidate = dragMonitor.cachedCandidate(for: controlledDragGestureId) ?? resumedReverseSourceCandidate
                promotableControlledCandidate = (candidate?.isTransferableFileDrag == true) ? candidate : nil
            } else {
                promotableControlledCandidate = nil
            }

            let leavingSessionId = stateMachine.activeSessionId ?? 0
            let useSymmetricV2Cross = peerLink.peerSupportsSymmetricV2 || stateMachine.ledger.poolMode != .locked
            let crossEffects: [SoftKvmEffect]
            if useSymmetricV2Cross {
                // v2 对等接缝穿越（SYMMETRIC_KVM_SPEC §3.2.1）：
                // 远端鼠推动唯一共享光标越过接缝 -> 发 0x30(leaseOwnerHostId: peer, heldButtonsMask: ...) 并隐藏停泊进入 PooledRemoteFocus！
                crossEffects = stateMachine.handleLocalCursorMove(
                    to: candidatePos,
                    from: prevPos,
                    delta: CGVector(dx: Double(event.valX), dy: Double(event.valY)),
                    context: buildContext(),
                    nowMs: nowMs,
                    isLocalDragging: isControlledDragging,
                    unifiedTsUs: eventUnifiedTsUs,
                    leaseOwnerHostId: peerHostId,
                    heldButtonsMask: buttonsMask(from: heldRemoteMouseButtons),
                    preserveLeftButtonInSweep: promotableControlledCandidate != nil
                )
            } else {
                // 向后兼容旧版 v1 对端（0x31 KvmCrossLeave）
                crossEffects = stateMachine.handleControlledCursorAt(
                    candidatePos,
                    from: prevPos,
                    delta: CGVector(dx: Double(event.valX), dy: Double(event.valY)),
                    context: buildContext(),
                    nowMs: nowMs,
                    isLocalDragging: isControlledDragging,
                    preserveLeftButtonInSweep: promotableControlledCandidate != nil,
                    unifiedTsUs: eventUnifiedTsUs,
                    leaseOwnerHostId: peerHostId,
                    heldButtonsMask: buttonsMask(from: heldRemoteMouseButtons)
                )
            }

            var nextPos = candidatePos
            var nonClampEffects: [SoftKvmEffect] = []
            for fx in crossEffects {
                if case .clampLocalCursorToBezel(let bezelTarget) = fx {
                    nextPos = clampToActiveLocalDisplays(bezelTarget)
                } else {
                    nonClampEffects.append(fx)
                }
            }
            injectedCursorPos = nextPos
            lastLocalCursorPoint = nextPos

            if stateMachine.state.isPooledLocalFocus {
                let moveType: CGEventType
                let dragButton: CGMouseButton
                if isInboundRemoteFileDragActive {
                    // 对齐 ReverseInboundDrag 护栏：跨设备入站文件拖拽选位期间严禁向访达/终端泄漏 .leftMouseDragged 框选
                    moveType = .mouseMoved
                    dragButton = .left
                } else if heldRemoteMouseButtons.contains(.left) {
                    moveType = .leftMouseDragged
                    dragButton = .left
                } else if heldRemoteMouseButtons.contains(.right) {
                    moveType = .rightMouseDragged
                    dragButton = .right
                } else if let other = heldRemoteMouseButtons.first {
                    moveType = .otherMouseDragged
                    dragButton = other.cgMouseButton
                } else {
                    moveType = .mouseMoved
                    dragButton = .left
                }

                if let cg = CGEvent(
                    mouseEventSource: injectedEventSource,
                    mouseType: moveType,
                    mouseCursorPosition: nextPos,
                    mouseButton: dragButton
                ) {
                    cg.setIntegerValueField(.mouseEventDeltaX, value: Int64(event.valX))
                    cg.setIntegerValueField(.mouseEventDeltaY, value: Int64(event.valY))
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    cg.flags = HidKeyMap.synthesizeEventFlags(
                        heldHidModifiers: perSourceKeys.unionHeldModifiers(),
                        capsLockOn: remoteCapsLockOn
                    )
                    postSyntheticHidEvent(cg)
                }

                if isCalibrationSessionActive {
                    calibrationController?.handleCursorMoved(cgPoint: nextPos, isRemoteInjected: true)
                } else {
                    if overlay.hasActiveDragBadge {
                        overlay.updateCursorPosition(cgPoint: nextPos)
                    }
                    withTapStateLock { updateEdgeGlowOffMain(for: nextPos, immediateHide: false) }
                }
            }

            if !nonClampEffects.isEmpty {
                if !stateMachine.state.isPooledLocalFocus, let candidate = promotableControlledCandidate {
                    if let token = dragTokenAuthorizer?(candidate), !token.isEmpty {
                        let dragOrigin = controlledDragOriginCGPoint ?? controlledDragStartPoint
                        let safePark = resolveSafeMenuBarParkingPoint(
                            dragOriginPoint: dragOrigin,
                            fallbackPoint: nextPos
                        )
                        activeSourceDragOwner = resolveSourceDragAppIdentity(at: dragOrigin ?? nextPos)
                        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                        CGWarpMouseCursorPosition(safePark)
                        lastParkingPoint = safePark
                        suspendedReverseDragParkPoint = safePark
                        lastSuspendedReverseDragCandidate = candidate

                        let dragId = "drag-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
                        _ = suspendedReverseSourceDragSM.beginSuspended(
                            sessionId: leavingSessionId,
                            dragId: dragId,
                            token: token,
                            startedAtMs: nowMs
                        )
                        let enterPayload = DragSessionSyncPayload(
                            dragId: dragId,
                            kvmSessionId: leavingSessionId,
                            action: DragSessionSyncPayload.actionEnter,
                            originHostId: peerLink.localHostId,
                            token: token,
                            iconKind: candidate.iconKind,
                            itemCount: candidate.itemCount,
                            hasDirectories: candidate.hasDirectories,
                            knownBytes: candidate.knownBytes,
                            items: candidate.topEntries
                        )
                        enqueueOutboundControlJSON(msgType: .dragSessionSync, value: enterPayload)
                        AppLogger.shared.info(
                            "反向拖出跨过接缝，已先发 0x2B(enter) 并挂起源端拖拽: dragId=\(dragId), session=#\(leavingSessionId), items=\(candidate.itemCount)",
                            category: .peer
                        )
                    } else {
                        postSafeCancelSyntheticLeftUp(at: nextPos)
                    }
                    controlledDragStartPoint = nil
                    controlledDragOriginCGPoint = nil
                    controlledDragThresholdMet = false
                    controlledDragGestureId = 0
                    resumedReverseSourceCandidate = nil
                    dragMonitor.cancelActiveGesture()
                }
                applyEffects(nonClampEffects)
            }

        case .mouseButton:
            withTapStateLock { cancelWheelPlaybackLocked() }
            guard let button = KvmMouseButton(rawValue: event.code) else { return }
            let isDown = event.isMouseButtonDown
            if isCalibrationSessionActive && button == .left, let cal = calibrationController {
                if isDown {
                    if let clampedStart = cal.handleLeftMouseDown(at: injectedCursorPos, isRemoteInjected: true) {
                        injectedCursorPos = clampedStart
                        return
                    }
                } else {
                    if cal.handleLeftMouseUp(isRemoteInjected: true) {
                        return
                    }
                }
            }
            if isDown {
                heldRemoteMouseButtons.insert(button)
                let dist = hypot(injectedCursorPos.x - lastRemoteClickPos.x, injectedCursorPos.y - lastRemoteClickPos.y)
                if lastRemoteClickButton == button && (nowMs - lastRemoteClickTimeMs) <= 500 && dist <= 4.0 {
                    remoteClickCount = min(remoteClickCount + 1, 3)
                } else {
                    remoteClickCount = 1
                }
                lastRemoteClickTimeMs = nowMs
                lastRemoteClickPos = injectedCursorPos
                lastRemoteClickButton = button
                if button == .left {
                    sourceDragCancelGeneration &+= 1
                    controlledDragStartPoint = injectedCursorPos
                    controlledDragOriginCGPoint = injectedCursorPos
                    controlledDragThresholdMet = false
                    resumedReverseSourceCandidate = nil
                    activeDragGestureId &+= 1
                    controlledDragGestureId = activeDragGestureId
                    stateMachine.resetLocalDragSeamHysteresis()
                    if !isCalibrationSessionActive && !overlay.hasActiveRemoteDragOverlay {
                        dragMonitor.onLocalMouseDown(gestureId: controlledDragGestureId)
                    }
                }
            } else {
                heldRemoteMouseButtons.remove(button)
                if button == .left {
                    let endedId = controlledDragGestureId
                    controlledDragStartPoint = nil
                    controlledDragOriginCGPoint = nil
                    controlledDragThresholdMet = false
                    controlledDragGestureId = 0
                    resumedReverseSourceCandidate = nil
                    stateMachine.resetLocalDragSeamHysteresis()
                    dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedId)
                    overlay.setLocalDragOverlay(.none, cursorCGPoint: injectedCursorPos)
                }
            }

            let cgType: CGEventType
            switch button {
            case .left: cgType = isDown ? .leftMouseDown : .leftMouseUp
            case .right: cgType = isDown ? .rightMouseDown : .rightMouseUp
            case .middle, .back, .forward: cgType = isDown ? .otherMouseDown : .otherMouseUp
            }

            if let cg = CGEvent(
                mouseEventSource: injectedEventSource,
                mouseType: cgType,
                mouseCursorPosition: injectedCursorPos,
                mouseButton: button.cgMouseButton
            ) {
                cg.setIntegerValueField(.mouseEventButtonNumber, value: button.cgButtonNumber)
                cg.setIntegerValueField(.mouseEventClickState, value: max(1, remoteClickCount))
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: perSourceKeys.unionHeldModifiers(),
                    capsLockOn: remoteCapsLockOn
                )
                if button == .left {
                    remoteLeftMouseDownInjectedToOs = isDown
                }
                postSyntheticHidEvent(cg)
            }

        case .mouseWheel:
            let scroll: KvmWheelFrame? = withTapStateLock {
                guard stateMachine.state.isPooledLocalFocus else { return nil }
                let flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: perSourceKeys.unionHeldModifiers(),
                    capsLockOn: remoteCapsLockOn
                )
                guard let frame = KvmWheelFrame(
                    event: event,
                    accumulator: &wheelAccumulator, location: injectedCursorPos, flags: flags
                ) else { return nil }
                return prepareWheelFrameLocked(frame)
            }
            if let cg = scroll?.makeEvent(source: injectedEventSource) {
                postSyntheticScrollWheelEvent(cg)
            }

        case .keyEvent:
            // 按键已在 handleIncomingInputBatch 经 UnifiedKeyMergeQueue + PerSourceKeyTracker 定序发射
            break
        }
    }

    private func postKeyUpEvents(for keys: [UInt16], clearAllTrackers: Bool) {
        var remainingMods = clearAllTrackers ? Set<UInt16>() : perSourceKeys.unionHeldModifiers()
        for hidUsage in keys {
            guard let keyCode = HidKeyMap.cgKeyCode(for: hidUsage) else { continue }
            let isMod = HidKeyMap.isModifier(hidUsage)
            if isMod {
                remainingMods.remove(hidUsage)
                heldRemoteHidModifiers.remove(hidUsage)
            }
            if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: false) {
                if isMod {
                    cg.type = .flagsChanged
                }
                cg.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: cg.flags,
                    heldHidModifiers: remainingMods,
                    capsLockOn: remoteCapsLockOn,
                    forKeyCode: keyCode
                )
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                postSyntheticHidEvent(cg)
            }
        }
        if clearAllTrackers {
            heldRemoteHidModifiers.removeAll()
        }
    }

    private func executeLocalKeyUpSweep(keys: [UInt16], buttons: [UInt16]) {
        // 先释放鼠标键，再释放合并后的双源全部普通键与修饰键
        for btnCode in buttons {
            if let button = KvmMouseButton(rawValue: btnCode) {
                heldRemoteMouseButtons.remove(button)
                let upType: CGEventType
                switch button {
                case .left: upType = .leftMouseUp
                case .right: upType = .rightMouseUp
                case .middle, .back, .forward: upType = .otherMouseUp
                }
                if let cg = CGEvent(
                    mouseEventSource: injectedEventSource,
                    mouseType: upType,
                    mouseCursorPosition: injectedCursorPos,
                    mouseButton: button.cgMouseButton
                ) {
                    cg.setIntegerValueField(.mouseEventButtonNumber, value: button.cgButtonNumber)
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    postSyntheticHidEvent(cg)
                }
            }
        }

        let trackedKeys = perSourceKeys.sweepAll()
        var mergedKeysSet = Set<UInt16>(keys)
        mergedKeysSet.formUnion(trackedKeys)
        let sortedKeys = mergedKeysSet.sorted()
        postKeyUpEvents(for: sortedKeys, clearAllTrackers: true)

        nativePassthroughDownSet.removeAll()
        heldRemoteHidModifiers.removeAll()
        heldRemoteMouseButtons.removeAll()
        remoteLeftMouseDownInjectedToOs = false
        isInboundRemoteFileDragActive = false
    }

    // MARK: - 状态机 Effect 执行与定时器调度

    private func applyEffects(_ effects: [SoftKvmEffect], fromEventTap: Bool = false) {
        let (oldState, newState, oldPoolMode, newPoolMode, oldCursorLocked, newCursorLocked, armedOnRemoteSnap, seamsSnapshotBeforeEffects, lastPhase): (SoftKvmState, SoftKvmState, SoftKvmPoolMode, SoftKvmPoolMode, Bool, Bool, Bool, [SoftKvmResolvedSeam], StaticString) = withTapStateLock {
            let oState = lastObservedState
            let nState = stateMachine.state
            let oPool = lastObservedPoolMode
            let nPool = stateMachine.ledger.poolMode
            let oLocked = lastObservedCursorLocked
            let nLocked = stateMachine.isCursorLockedOnPeer
            if (oPool != nPool) || (oLocked != nLocked) {
                lastObservedPoolMode = nPool
                lastObservedCursorLocked = nLocked
            }
            return (oState, nState, oPool, nPool, oLocked, nLocked, stateMachine.isEffectiveCrossingArmedOnRemote, cachedActiveSeams, lastMainThreadPhase)
        }
        let stateChanged = (oldState != newState)
        let poolModeOrLockChanged = (oldPoolMode != newPoolMode) || (oldCursorLocked != newCursorLocked)
        let poolModeChangeLog: String? = {
            guard poolModeOrLockChanged else { return nil }
            var reason: String = "-"
            for fx in effects {
                if case .notifyCrossingModeChanged(_, _, let r) = fx, let r, !r.isEmpty {
                    reason = r
                    break
                }
                if case .notifyEmergencyReclaim(let r, _, _, _) = fx, !r.isEmpty {
                    reason = r
                    break
                }
                if case .sendControlSync(let p) = fx, let r = p.reason, !r.isEmpty {
                    reason = r
                    break
                }
            }
            let source = fromEventTap ? "event_tap" : "\(lastPhase)"
            return "Soft KVM 池化模式变更: poolMode=\(oldPoolMode.logLabel)->\(newPoolMode.logLabel), cursorLocked=\(oldCursorLocked ? 1 : 0)->\(newCursorLocked ? 1 : 0), armedOnRemote=\(armedOnRemoteSnap ? 1 : 0), state=\(newState.logLabel), reason=\(reason), source=\(source)"
        }()
        let enteredCrossed = !oldState.isCrossedToPeer && newState.isCrossedToPeer
        let exitedCrossed = oldState.isCrossedToPeer && !newState.isCrossedToPeer
        var didExitLocalFocus = false

        if enteredCrossed || exitedCrossed || newState != oldState {
            reconcileStaleHeldKeyCodes()
            withTapStateLock { inboundMouseScaler.reset() }
        }

        if enteredCrossed || exitedCrossed {
            recentlyAppearedLocalDisplayKeyInCrossed = nil
        }
        if newState != .locked {
            pendingSwitchFocusHandoff = nil
        }

        if stateChanged {
            withTapStateLock { lastObservedState = newState }
            syncPoolAndFocusToRustBridge()
            let exitedLocalFocus = oldState.isPooledLocalFocus && !newState.isPooledLocalFocus
            let exitedPooled = oldState.isPooled && !newState.isPooled
            if exitedLocalFocus {
                let leftoverKeys: [UInt16] = withTapStateLock {
                    keyMergeQueue.reset()
                    let leftover = perSourceKeys.hasAnyHeldKeys ? perSourceKeys.sweepAll() : []
                    nativePassthroughDownSet.removeAll()
                    heldRemoteHidModifiers.removeAll()
                    heldRemoteMouseButtons.removeAll()
                    remoteCapsLockOn = false
                    isLocalCursorDissociatedForPeerLease = false
                    inboundMouseScaler.reset()
                    return leftover
                }
                disarmKeyMergeTimer()
                if !leftoverKeys.isEmpty {
                    postKeyUpEvents(for: leftoverKeys, clearAllTrackers: true)
                }
                isInboundRemoteFileDragActive = false
                remoteLeftMouseDownInjectedToOs = false
                controlledDragStartPoint = nil
                controlledDragOriginCGPoint = nil
                controlledDragThresholdMet = false
                controlledDragGestureId = 0
                resumedReverseSourceCandidate = nil
                if isCalibrationSessionActive, calibrationController?.isSeamDragging == true {
                    _ = calibrationController?.handleLeftMouseUp(isRemoteInjected: true)
                }
                if fromEventTap {
                    didExitLocalFocus = true
                } else {
                    overlay.clearRemoteDragOverlay()
                    overlay.setLocalDragOverlay(.none)
                    withTapStateLock { cachedOverlayHasActiveDragBadge = false }
                    onControlledSessionEnded?()
                }
            }
            if exitedPooled {
                let needsRestore: Bool = withTapStateLock {
                    motionLease.reset()
                    keyMergeQueue.reset()
                    inboundMouseScaler.reset()
                    lastOutboundUnifiedTsUs = 0
                    physicalLeftHeldInRemoteSession = false
                    isLocalCursorDissociatedForPeerLease = false
                    pendingMouseCoalesceUnifiedTsUs = nil
                    pendingMouseIsRawUnscaled = nil
                    pendingWheelCoalesceUnifiedTsUs = nil
                    return isMouseDissociated
                }
                disarmKeyMergeTimer()
                if needsRestore {
                    restoreLocalCursorSafely(warpTo: nil)
                }
            }
        }

        // 反向 Path A（ArmedLocal -> CrossedToPeer 拖回对端）：
        // 必须在 0x30 KvmCrossEnter 之前入队 0x2B(resume_source)，不使用菜单栏安全停泊，并保持物理左键按下态！
        var resumedReverseInboundDrag = false
        if enteredCrossed,
           case .crossedToPeer(let newSessionId) = newState,
           !isCalibrationSessionActive,
           reverseInboundDragSM.isActive {
            resumedReverseInboundDrag = true
            let revEffects = reverseInboundDragSM.handleRecrossToPeer(
                newSessionId: newSessionId,
                localHostId: peerLink.localHostId
            )
            if !revEffects.isEmpty {
                executeReverseInboundDragEffects(revEffects, dropPoint: lastLocalCursorPoint, fromEventTap: fromEventTap)
            }
            localHeldMouseButtons.insert(.left)
        }

        // 跨过边界进入目标设备瞬间：O(1) 晋升已探测的本地拖拽文件索引，并决定源端隐藏光标是否停泊在菜单栏安全点（防弹簧文件夹）
        var promotedDragCandidate: LocalDragCandidateIndex?
        if enteredCrossed,
           !resumedReverseInboundDrag,
           case .crossedToPeer(let newSessionId) = newState,
           !isCalibrationSessionActive,
           mouseLeftPassedToLocalOs,
           localDragThresholdMet {
            promotedDragCandidate = dragMonitor.promoteOnSeamCrossed(
                gestureId: activeDragGestureId,
                sessionId: newSessionId
            )
        }

        // 修复竞态顺序：
        // 1. 离开 `.crossedToPeer` 时先清空 outboundKeepaliveBox 再执行可能阻塞的 `restoreLocalCursorSafely`，
        //    防止后台保活泵在恢复光标期间继续发旧会话/旧标志 0x32 帧；
        // 2. 保持 `.crossedToPeer` 期间（如 `crossingArmedOnRemote` 状态变更）先更新 keepaliveBox 再异步发出 0x32 帧。
        if !newState.isCrossedToPeer {
            keepalivePumpBox.update(encodedKeepalive: nil)
        } else if oldState.isCrossedToPeer {
            syncOutboundKeepaliveBox()
        }

        var exitTelemetryLogs: [String] = []
        if exitedCrossed {
            let firstFrameSummary: String? = withTapStateLock {
                let summary: String?
                if !firstFrameSamplesLogged, let sid = firstFrameSamplesSessionId ?? oldState.activeSessionId,
                   (!firstFrameSamples.isEmpty || !firstWireMoves.isEmpty) {
                    summary = formatFirstFramesSummaryOffMain(
                        sessionId: sid,
                        rawFrames: firstFrameSamples,
                        wireMoves: firstWireMoves,
                        droppedCount: droppedPostWarpFrameCount
                    )
                } else {
                    summary = nil
                }
                firstFrameSamplesSessionId = nil
                firstFrameSamples.removeAll(keepingCapacity: true)
                firstWireMoves.removeAll(keepingCapacity: true)
                firstFrameSamplesLogged = false
                return summary
            }
            if let firstFrameSummary {
                exitTelemetryLogs.append(firstFrameSummary)
            }
            exitTelemetryLogs.append(contentsOf: finalizeCrossedTelemetry(exitingSessionId: oldState.activeSessionId))
        }

        var deferredOverlay: PendingGlowOverlay?
        var deferredHudEvents: [SoftKvmEffect] = []
        var capturedAnchorCenter: CGPoint?
        var capturedCrossEnterPayload: KvmCrossEnterPayload?

        if enteredCrossed || exitedCrossed {
            let changedWindow = withTapStateLock { pollingController.applyPendingOnSessionBoundary() != nil }
            if changedWindow {
                applyActivePollingWindow(fromEventTap: fromEventTap)
            } else {
                withTapStateLock {
                    mouseCoalescer.setWindowMs(pollingController.activeWindowMs)
                    if pollingController.activeWindowMs == 0.0 && !wheelCoalescer.hasPending {
                        disarmCoalesceTimerOffMain()
                    }
                }
            }
        }

        let containsCaptureLocalInput = effects.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        }
        if containsCaptureLocalInput && !fromEventTap {
            // Fix 1：必须在执行 captureLocalCursor 之前同步拉起 .pooledFull CGEventTap，严禁无 tap 先藏死光标
            reconcileEventTap()
            if !stateMachine.state.isPooledRemoteFocus {
                return
            }
        }

        for effect in effects {
            switch effect {
            case .updateOverlay(let mode):
                if isCalibrationSessionActive {
                    cachedActiveSeams = []
                    resetAndHideEdgeGlow(fromEventTap: fromEventTap, immediateHide: true)
                    if !fromEventTap && overlay.currentMode != .hidden {
                        overlay.hideAll()
                    }
                    break
                }
                switch mode {
                case .armedLocal(let seams, _), .armedRemoteReturn(let seams, _):
                    cachedActiveSeams = seams
                case .hidden, .blockedNoPeerDisplay:
                    cachedActiveSeams = []
                    withTapStateLock { invalidateGlowSample() }
                    if !fromEventTap { clearGlowRelay() }
                }
                let cursor: CGPoint
                if isPeerLeaseHoldingLocalCursor || stateMachine.state.isControlledByPeer {
                    cursor = injectedCursorPos
                } else {
                    cursor = lastLocalCursorPoint != .zero ? lastLocalCursorPoint : currentCursorCGPoint()
                }
                let departure = Self.glowDeparture(effects, from: oldState, pool: oldPoolMode)
                if fromEventTap {
                    deferredOverlay = (mode, cursor, departure)
                } else {
                    overlayApplyGeneration &+= 1
                    overlay.apply(mode: mode, cursorCGPoint: cursor, departingTo: departure)
                    if case .armedLocal = mode {
                        updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
                    } else if case .armedRemoteReturn = mode {
                        updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
                    }
                }

            case .captureLocalInput(let anchorCenter):
                capturedAnchorCenter = anchorCenter
                guard captureLocalCursor(
                    anchorCenter: anchorCenter,
                    useMenuBarSafeParking: (promotedDragCandidate != nil || suspendedReverseSourceDragSM.isSuspended),
                    fromEventTap: fromEventTap
                ) else {
                    return
                }

            case .releaseLocalInput(let warpTo):
                let preserveDrag = preserveLocalDragOnNextRestore
                preserveLocalDragOnNextRestore = false
                restoreLocalCursorSafely(warpTo: warpTo, preservingActiveLocalDrag: preserveDrag)

            case .warpLocalCursor(let target):
                withTapStateLock { inboundMouseScaler.reset() }
                let clamped = clampToActiveLocalDisplays(target)
                injectedCursorPos = clamped
                lastLocalCursorPoint = clamped
                MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                CGWarpMouseCursorPosition(clamped)

            case .clampLocalCursorToBezel(let target):
                let clamped = clampToActiveLocalDisplays(target)
                injectedCursorPos = clamped
                lastLocalCursorPoint = clamped
                MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
                CGWarpMouseCursorPosition(clamped)

            case .sendCrossEnter(let payload):
                capturedCrossEnterPayload = payload
                enqueueOutboundControlJSON(msgType: .kvmCrossEnter, value: payload)
                syncOutboundKeepaliveBox()

            case .sendCrossLeave(let payload):
                enqueueOutboundControlJSON(msgType: .kvmCrossLeave, value: payload)

            case .sendInputBatch(let batch):
                if newState.isCrossedToPeer && batch.flags.contains(.crossingArmedOnRemote) {
                    telemetryTracker.recordArmedFrame()
                }
                if let encoded = try? KvmInputBatchCodec.encode(batch) {
                    enqueueOutboundControlBinary(payload: encoded)
                }

            case .sendKeyUpSweep(let payload):
                enqueueOutboundControlJSON(msgType: .kvmKeyUpSweep, value: payload)

            case .sendControlSync(let payload):
                let wirePayload: KvmControlSyncPayload
                if payload.action == KvmControlSyncPayload.actionCrossingModeSync
                    || payload.action == KvmControlSyncPayload.actionCrossingModeReject
                {
                    let baseEpoch = payload.epochMs ?? currentCanonicalEpochNowMs()
                    let nowMonoUs = PeerClockSync.monotonicNowUs()
                    wirePayload = withTapStateLock {
                        let monotonicWall = max(baseEpoch, lastOutboundCrossingEpochMs + 1)
                        lastOutboundCrossingEpochMs = monotonicWall
                        if payload.action == KvmControlSyncPayload.actionCrossingModeSync {
                            stateMachine.advancePoolEpochWatermark(monotonicWall)
                        }
                        let activeLease = motionLease.activeHolder(atMonoUs: nowMonoUs)
                        return KvmControlSyncPayload(
                            sessionId: payload.sessionId,
                            action: payload.action,
                            targetDisplayKey: payload.targetDisplayKey,
                            controllerHostId: payload.controllerHostId,
                            roleUpdatedAtMs: payload.roleUpdatedAtMs,
                            crossingActive: payload.crossingActive,
                            cursorLockedOnPeer: payload.cursorLockedOnPeer,
                            reason: payload.reason,
                            epochMs: monotonicWall,
                            pollingHz: (payload.action == KvmControlSyncPayload.actionCrossingModeSync)
                                ? (payload.pollingHz ?? pollingController.activeTier.nominalHz)
                                : payload.pollingHz,
                            kvmSymVer: payload.kvmSymVer ?? 2,
                            writerHostId: payload.writerHostId ?? localHostIdCached,
                            initiatorHostId: payload.initiatorHostId,
                            activeFocusHostId: payload.activeFocusHostId,
                            leaseOwnerHostId: payload.leaseOwnerHostId ?? activeLease,
                            leaseStartUnifiedTsUs: payload.leaseStartUnifiedTsUs
                                ?? (activeLease != nil ? motionLease.leaseStartUnifiedTsUs : nil),
                            initiatorOs: payload.initiatorOs,
                            cancelledItems: payload.cancelledItems,
                            senderIdleMs: payload.senderIdleMs
                        )
                    }
                } else {
                    wirePayload = payload
                }
                enqueueOutboundControlJSON(msgType: .kvmControlSync, value: wirePayload)

            case .executeLocalKeyUpSweep(let keys, let buttons):
                executeLocalKeyUpSweep(keys: keys, buttons: buttons)

            case .notifyCrossingModeChanged, .notifyToggleRejected, .notifyEmergencyReclaim:
                if fromEventTap {
                    deferredHudEvents.append(effect)
                } else {
                    presentKvmHudEffect(effect)
                }
            }
        }

        syncOutboundKeepaliveBox()

        // 严格在 0x30 KvmCrossEnter 之后入队 0x2B DragSessionSync(enter)，确保 TCP 严格有序到达目标端
        if let candidate = promotedDragCandidate,
           case .crossedToPeer(let newSessionId) = newState,
           let token = dragTokenAuthorizer?(candidate),
           !token.isEmpty {
            let dragOrigin = localDragOriginCGPoint ?? localDragStartPoint ?? capturedAnchorCenter ?? lastLocalCursorPoint
            activeSourceDragOwner = resolveSourceDragAppIdentity(at: dragOrigin, fromEventTap: fromEventTap)
            let dragId = "drag-\(UUID().uuidString.replacingOccurrences(of: "-", with: "").prefix(8).lowercased())"
            let dragEffects = deferredDragSM.beginOutboundDrag(
                dragId: dragId,
                kvmSessionId: newSessionId,
                gestureId: candidate.gestureId,
                originHostId: peerLink.localHostId,
                token: token,
                candidate: candidate
            )
            if !dragEffects.isEmpty {
                executeOutboundDragEffects(dragEffects, fromEventTap: fromEventTap)
            }
            if fromEventTap {
                let expectedGestureId = candidate.gestureId
                axTrustProbeQueue.async { [weak self] in
                    let resolved = Self.lookupWindowOwnerIdentity(at: dragOrigin)
                    guard let resolved else { return }
                    DispatchQueue.main.async { [weak self] in
                        guard let self,
                              self.deferredDragSM.hasActiveSession,
                              self.activeDragGestureId == expectedGestureId else {
                            return
                        }
                        self.activeSourceDragOwner = resolved
                    }
                }
            }
        }

        var enterSnapshot: CrossedEntrySnapshot?
        if enteredCrossed, case .crossedToPeer(let newSessionId) = newState {
            let nowUptime = ProcessInfo.processInfo.systemUptime
            lastFastHeartbeatTickUptimeNs = nil
            keepalivePumpBox.resetSendTelemetry()
            telemetrySessionId = newSessionId
            telemetrySessionStartUptime = nowUptime
            telemetryWindowStartUptime = nowUptime
            onCrossedSessionTelemetryStarted?()
            enterSnapshot = withTapStateLock {
                telemetryTracker.reset()
                firstFrameSamplesSessionId = newSessionId
                firstFrameSamples.removeAll(keepingCapacity: true)
                firstWireMoves.removeAll(keepingCapacity: true)
                firstFrameSamplesLogged = false
                return CrossedEntrySnapshot(
                    sessionId: newSessionId,
                    tapLabel: currentTapLocationLabel,
                    parkingPoint: lastParkingPoint,
                    modifierMaskRaw: localModifierFlags.rawValue & Self.standardModifierMask,
                    heldKeysCount: localHeldKeyCodes.count,
                    toggleActive: stateMachine.isCrossingToggleActive,
                    armedOnRemote: stateMachine.isEffectiveCrossingArmedOnRemote,
                    poolModeLabel: stateMachine.ledger.poolMode.logLabel,
                    cursorLocked: stateMachine.isCursorLockedOnPeer,
                    pollingTierLabel: pollingController.activeTier.rawValue,
                    cursorHideBalance: cursorHideBalanceCount,
                    crossCursor: pendingCrossOriginCursor ?? capturedAnchorCenter ?? lastLocalCursorPoint,
                    crossDelta: pendingCrossOriginDelta,
                    exitAnchor: capturedAnchorCenter,
                    enterPayload: capturedCrossEnterPayload,
                    assocErrRaw: lastAssociateErrorRaw,
                    activeSeams: seamsSnapshotBeforeEffects
                )
            }
        }

        if fromEventTap {
            // CRITICAL: 绝不在 CGEventTap 同步回调栈内执行 AppKit NSPanel orderOut/orderFront、TCC AXIsProcessTrusted XPC、
            // ProcessInfo.beginActivity、Combine @Published 重排或 os_log 阻塞操作；
            // Tier-1（首 Tick <0.3ms）仅处理轻量面板与保活定时器；跨入或 Cursor Lock / 模式切换 HUD 场景下
            // Tier-2 推迟 +25ms 避开 1000Hz HID 鼠标移动窗口。
            var overlayGen: UInt64 = 0
            if deferredOverlay != nil {
                overlayApplyGeneration &+= 1
                overlayGen = overlayApplyGeneration
            }
            postCrossDeferredUiGeneration &+= 1
            let deferredUiGen = postCrossDeferredUiGeneration
            let needsTapReconcile = (eventTap == nil) || (currentTapMode != desiredTapMode)
            let exitedLocalFocusFlag = didExitLocalFocus
            let snapshotToLog = enterSnapshot
            let exitLogsToEmit = exitTelemetryLogs
            let hudEventsToEmit = deferredHudEvents
            let poolChangeLogToEmit = poolModeChangeLog
            let shouldDeferTier2 = enteredCrossed || !hudEventsToEmit.isEmpty || poolModeOrLockChanged

            let runTier2UiAndLogs: @MainActor (SoftKvmController) -> Void = { controller in
                if stateChanged {
                    if controller.currentState != controller.stateMachine.state {
                        controller.currentState = controller.stateMachine.state
                    }
                    AppLogger.shared.info("Soft KVM 状态切换: \(oldState.logLabel) -> \(newState.logLabel)", category: .peer)
                }
                if let poolChangeLogToEmit {
                    AppLogger.shared.info(poolChangeLogToEmit, category: .peer)
                }
                controller.syncPublishedToggleFlags()
                let livePooledHighRate = controller.stateMachine.state.isPooled
                if livePooledHighRate != controller.lastBroadcastedPooledHighRate {
                    controller.lastBroadcastedPooledHighRate = livePooledHighRate
                    controller.peerLink.setClockSyncHighRate(livePooledHighRate)
                }
                if enteredCrossed && controller.postCrossDeferredUiGeneration == deferredUiGen {
                    controller.reconcileActiveSessionTimers(deferActivityAssertion: false)
                }
                for hudEffect in hudEventsToEmit {
                    controller.presentKvmHudEffect(hudEffect)
                }
                if let snapshotToLog {
                    controller.logCrossedEntrySnapshot(snapshotToLog)
                }
                for line in exitLogsToEmit {
                    AppLogger.shared.info(line, category: .peer)
                }
            }

            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if exitedLocalFocusFlag {
                    self.overlay.clearRemoteDragOverlay()
                    self.overlay.setLocalDragOverlay(.none)
                    self.onControlledSessionEnded?()
                }
                if let pending = deferredOverlay, self.overlayApplyGeneration == overlayGen {
                    if case .hidden = pending.mode, !self.overlay.hasVisiblePanels, !self.overlay.hasActiveDragBadge {
                        self.overlay.apply(mode: .hidden, cursorCGPoint: nil)
                    } else {
                        self.overlay.apply(mode: pending.mode, cursorCGPoint: pending.cursor, departingTo: pending.departingTo)
                    }
                    if case .armedLocal = pending.mode {
                        self.updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
                    } else if case .armedRemoteReturn = pending.mode {
                        self.updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
                    } else {
                        self.clearGlowRelay()
                    }
                }
                self.reconcileActiveSessionTimers(deferActivityAssertion: enteredCrossed)
                if needsTapReconcile {
                    self.reconcileEventTap()
                }
                if shouldDeferTier2 {
                    DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(25)) { [weak self] in
                        guard let self else { return }
                        runTier2UiAndLogs(self)
                    }
                } else {
                    runTier2UiAndLogs(self)
                }
            }
            return
        }

        if stateChanged {
            currentState = newState
            AppLogger.shared.info("Soft KVM 状态切换: \(oldState.logLabel) -> \(newState.logLabel)", category: .peer)
        }
        if let poolModeChangeLog {
            AppLogger.shared.info(poolModeChangeLog, category: .peer)
        }
        let targetPooledHighRate = newState.isPooled
        if targetPooledHighRate != lastBroadcastedPooledHighRate {
            lastBroadcastedPooledHighRate = targetPooledHighRate
            peerLink.setClockSyncHighRate(targetPooledHighRate)
        }
        syncPublishedToggleFlags()
        if let enterSnapshot {
            logCrossedEntrySnapshot(enterSnapshot)
        }
        for line in exitTelemetryLogs {
            AppLogger.shared.info(line, category: .peer)
        }
        reconcileActiveSessionTimers()
        if eventTap == nil || currentTapMode != desiredTapMode {
            reconcileEventTap()
        }
    }

    nonisolated private func captureLocalCursorOffMain(
        anchorCenter: CGPoint,
        useMenuBarSafeParking: Bool = false
    ) -> Bool {
        let axTrusted = cachedAccessibilityTrusted
        let hasTap = (eventTap != nil)
        guard SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: axTrusted, hasActiveEventTap: hasTap) else {
            let reason = !axTrusted ? "ax_untrusted" : "event_tap_unavailable"
            let warnMsg = "Soft KVM 光标捕获安全铁闸拦截 captureLocalCursor: axTrusted=\(axTrusted), hasEventTap=\(hasTap)，拒绝隐藏光标并立即安全回退"
            restoreLocalCursorSafelyOffMain(warpTo: nil)
            DispatchQueue.main.async { [weak self] in
                AppLogger.shared.warning(warnMsg, category: .peer)
                self?.triggerCursorCaptureSafetyFallback(reason: reason, fromEventTap: false)
            }
            return false
        }

        let safeAnchor = clampToActiveLocalDisplaysOffMain(anchorCenter)
        capturedAnchorCenter = safeAnchor
        lastLocalCursorPoint = safeAnchor
        mouseCoalescer.reset()
        pendingMouseIsRawUnscaled = nil
        pendingMouseCoalesceUnifiedTsUs = nil
        wheelCoalescer.reset()
        pendingWheelCoalesceUnifiedTsUs = nil
        wheelAccumulator.reset()
        cancelWheelPlaybackLocked()
        disarmCoalesceTimerOffMain()
        forwardedRemoteKeyCodes.removeAll()

        let preWarpOrigin = pendingCrossOriginCursor ?? safeAnchor
        let hiddenParkingPoint: CGPoint
        if useMenuBarSafeParking {
            if suspendedReverseSourceDragSM.isSuspended, let explicitPark = suspendedReverseDragParkPoint {
                hiddenParkingPoint = explicitPark
            } else {
                let dragOrigin = localDragOriginCGPoint ?? localDragStartPoint
                hiddenParkingPoint = resolveSafeMenuBarParkingPointOffMain(
                    dragOriginPoint: dragOrigin,
                    fallbackPoint: safeAnchor
                )
            }
        } else {
            hiddenParkingPoint = safeAnchor
        }
        lastParkingPoint = hiddenParkingPoint
        lastObservedCrossedCursorLocation = preWarpOrigin
        postWarpDeltaFilter.reset()
        nonDragDriftReassertCount = 0
        droppedPostWarpFrameCount = 0
        loggedPostEnterSpikeDropCountInSession = 0
        cursorDriftGuard.markCaptured(atUptime: ProcessInfo.processInfo.systemUptime)

        combinedSessionEventSource?.localEventsSuppressionInterval = 0
        hidSystemEventSource?.localEventsSuppressionInterval = 0
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        hadPriorPeerLeaseDissociationInSession = isLocalCursorDissociatedForPeerLease || isMouseDissociated
        lastAssociateErrorRaw = CGAssociateMouseAndMouseCursorPosition(0).rawValue
        isMouseDissociated = true
        isLocalCursorDissociatedForPeerLease = false
        if useMenuBarSafeParking {
            warpCrossedCursorSafelyOffMain(to: hiddenParkingPoint, from: preWarpOrigin)
        } else {
            enterWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
        }
        postWarpDeltaFilter.armPostEnterSpikeGuard(enterTimestampNs: enterWarpTimestampNs)
        if cursorHideBalanceCount == 0 {
            if CGDisplayHideCursor(CGMainDisplayID()) == .success {
                cursorHideBalanceCount = 1
            }
        }
        return true
    }

    nonisolated private func warpCrossedCursorSafelyOffMain(to target: CGPoint, from preWarpPoint: CGPoint?) {
        let origin = preWarpPoint ?? lastObservedCrossedCursorLocation ?? currentCursorCGPointOffMain()
        lastParkingPoint = target
        CGWarpMouseCursorPosition(target)
        let warpNs = DispatchTime.now().uptimeNanoseconds
        enterWarpTimestampNs = warpNs
        postWarpDeltaFilter.arm(from: origin, to: target, warpTimestampNs: warpNs)
        lastObservedCrossedCursorLocation = target
    }

    nonisolated private func restoreLocalCursorSafelyOffMain(warpTo: CGPoint?, preservingActiveLocalDrag: Bool = false) {
        let wasDissociated = isMouseDissociated
        let wasPeerLeaseDissociated = isLocalCursorDissociatedForPeerLease
        let preWarpOrigin: CGPoint? = lastObservedCrossedCursorLocation
            ?? CGEvent(source: nil)?.location
            ?? (wasDissociated ? lastParkingPoint : (lastLocalCursorPoint != .zero ? lastLocalCursorPoint : nil))

        cursorDriftGuard.reset()
        postWarpDeltaFilter.reset()
        lastObservedCrossedCursorLocation = nil
        nonDragDriftReassertCount = 0
        hadPriorPeerLeaseDissociationInSession = false
        loggedPostEnterSpikeDropCountInSession = 0

        mouseCoalescer.reset()
        pendingMouseIsRawUnscaled = nil
        pendingMouseCoalesceUnifiedTsUs = nil
        wheelCoalescer.reset()
        pendingWheelCoalesceUnifiedTsUs = nil
        wheelAccumulator.reset()
        cancelWheelPlaybackLocked()
        disarmCoalesceTimerOffMain()
        suppressedToggleKeyCodes.removeAll()
        forwardedRemoteKeyCodes.removeAll()
        reconcileStaleHeldKeyCodesOffMain()
        if !preservingActiveLocalDrag {
            localDragStartPoint = nil
            localDragOriginCGPoint = nil
            localDragThresholdMet = false
        }
        stateMachine.resetLocalDragSeamHysteresis()

        combinedSessionEventSource?.localEventsSuppressionInterval = 0
        hidSystemEventSource?.localEventsSuppressionInterval = 0
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()

        let restorePoint = warpTo ?? (wasPeerLeaseDissociated ? injectedCursorPos : (wasDissociated ? capturedAnchorCenter : nil))
        if let restorePoint {
            let clamped = clampToActiveLocalDisplaysOffMain(restorePoint)
            CGWarpMouseCursorPosition(clamped)
            let warpNs = DispatchTime.now().uptimeNanoseconds
            if let origin = preWarpOrigin {
                postWarpDeltaFilter.arm(from: origin, to: clamped, warpTimestampNs: warpNs)
            }
            postWarpDeltaFilter.disarmPostEnterSpikeGuard()
            returnWarpTimestampNs = warpNs
            returnWarpSpatialFence.arm(from: preWarpOrigin, to: clamped, warpTimestampNs: warpNs)
            lastLocalCursorPoint = clamped
            injectedCursorPos = clamped
            stateMachine.syncLocalCursorPosition(clamped)
        }

        CGAssociateMouseAndMouseCursorPosition(1)
        isMouseDissociated = false
        isLocalCursorDissociatedForPeerLease = false

        if calibrationDragCursorHidden {
            CGDisplayShowCursor(CGMainDisplayID())
            calibrationDragCursorHidden = false
        }
        while cursorHideBalanceCount > 0 {
            CGDisplayShowCursor(CGMainDisplayID())
            cursorHideBalanceCount -= 1
        }
    }

    nonisolated private func reconcileStaleHeldKeyCodesOffMain() {
        guard !localHeldKeyCodes.isEmpty || !keysPassedToLocalOs.isEmpty else { return }
        if !localHeldKeyCodes.isEmpty {
            let staleHeld = localHeldKeyCodes.filter { code in
                !CGEventSource.keyState(.combinedSessionState, key: CGKeyCode(code))
            }
            for code in staleHeld {
                localHeldKeyCodes.remove(code)
                keysPassedToLocalOs.remove(code)
                forwardedRemoteKeyCodes.remove(code)
            }
        }
        if !keysPassedToLocalOs.isEmpty {
            let stalePassed = keysPassedToLocalOs.filter { code in
                !CGEventSource.keyState(.combinedSessionState, key: CGKeyCode(code))
            }
            for code in stalePassed {
                keysPassedToLocalOs.remove(code)
            }
        }
    }

    @discardableResult
    private func captureLocalCursor(
        anchorCenter: CGPoint,
        useMenuBarSafeParking: Bool = false,
        fromEventTap: Bool = false
    ) -> Bool {
        // Fix 1 绝对安全铁闸（T.1 热路径零 TCC XPC）：读取缓存 isAccessibilityTrusted 与 eventTap 状态
        let axTrusted = isAccessibilityTrusted
        let hasTap = withTapStateLock { eventTap != nil }
        guard SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: axTrusted, hasActiveEventTap: hasTap) else {
            let reason = !axTrusted ? "ax_untrusted" : "event_tap_unavailable"
            let warnMsg = "Soft KVM 光标捕获安全铁闸拦截 captureLocalCursor: axTrusted=\(axTrusted), hasEventTap=\(hasTap)，拒绝隐藏光标并立即安全回退"
            if fromEventTap {
                DispatchQueue.main.async {
                    AppLogger.shared.warning(warnMsg, category: .peer)
                }
            } else {
                AppLogger.shared.warning(warnMsg, category: .peer)
            }
            triggerCursorCaptureSafetyFallback(reason: reason, fromEventTap: fromEventTap)
            return false
        }

        cursorReassertWorkItem?.cancel()
        cursorReassertWorkItem = nil
        lastCursorDriftLogUptime = 0
        lastPooledAxCheckUptime = ProcessInfo.processInfo.systemUptime

        return withTapStateLock {
            let safeAnchor = clampToActiveLocalDisplays(anchorCenter)
            capturedAnchorCenter = safeAnchor
            lastLocalCursorPoint = safeAnchor
            mouseCoalescer.reset()
            pendingMouseIsRawUnscaled = nil
            pendingMouseCoalesceUnifiedTsUs = nil
            wheelCoalescer.reset()
            pendingWheelCoalesceUnifiedTsUs = nil
            wheelAccumulator.reset()
            cancelWheelPlaybackLocked()
            disarmCoalesceTimerOffMain()
            forwardedRemoteKeyCodes.removeAll()

            let preWarpOrigin = pendingCrossOriginCursor ?? safeAnchor
            let hiddenParkingPoint: CGPoint
            if useMenuBarSafeParking {
                if suspendedReverseSourceDragSM.isSuspended, let explicitPark = suspendedReverseDragParkPoint {
                    hiddenParkingPoint = explicitPark
                } else {
                    let dragOrigin = suspendedReverseSourceDragSM.isSuspended
                        ? (controlledDragOriginCGPoint ?? controlledDragStartPoint)
                        : (localDragOriginCGPoint ?? localDragStartPoint)
                    hiddenParkingPoint = resolveSafeMenuBarParkingPoint(
                        dragOriginPoint: dragOrigin,
                        fallbackPoint: safeAnchor,
                        fromEventTap: fromEventTap
                    )
                }
            } else {
                hiddenParkingPoint = safeAnchor
            }
            lastParkingPoint = hiddenParkingPoint
            lastObservedCrossedCursorLocation = preWarpOrigin
            postWarpDeltaFilter.reset()
            nonDragDriftReassertCount = 0
            droppedPostWarpFrameCount = 0
            loggedPostEnterSpikeDropCountInSession = 0
            cursorDriftGuard.markCaptured(atUptime: ProcessInfo.processInfo.systemUptime)

            combinedSessionEventSource?.localEventsSuppressionInterval = 0
            hidSystemEventSource?.localEventsSuppressionInterval = 0
            MacBackgroundCursorBridge.enableBackgroundCursorControl()
            hadPriorPeerLeaseDissociationInSession = isLocalCursorDissociatedForPeerLease || isMouseDissociated
            lastAssociateErrorRaw = CGAssociateMouseAndMouseCursorPosition(0).rawValue
            isMouseDissociated = true
            isLocalCursorDissociatedForPeerLease = false
            if useMenuBarSafeParking {
                warpCrossedCursorSafelyOffMain(to: hiddenParkingPoint, from: preWarpOrigin)
            } else {
                enterWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
            }
            postWarpDeltaFilter.armPostEnterSpikeGuard(enterTimestampNs: enterWarpTimestampNs)
            if cursorHideBalanceCount == 0 {
                if CGDisplayHideCursor(CGMainDisplayID()) == .success {
                    cursorHideBalanceCount = 1
                }
            }
            return true
        }
    }

    private func warpCrossedCursorSafely(to target: CGPoint, from preWarpPoint: CGPoint?) {
        withTapStateLock {
            warpCrossedCursorSafelyOffMain(to: target, from: preWarpPoint)
        }
    }

    @discardableResult
    private func reassertCrossedCursorCapture(warpTo: CGPoint?) -> Bool {
        // Fix 1 绝对安全铁闸（T.1 热路径零 TCC XPC）：读取缓存 isAccessibilityTrusted 与 eventTap 状态
        let axTrusted = isAccessibilityTrusted
        let hasTap = withTapStateLock { eventTap != nil }
        guard SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: axTrusted, hasActiveEventTap: hasTap) else {
            AppLogger.shared.warning(
                "Soft KVM 光标捕获安全铁闸拦截 reassertCrossedCursorCapture: axTrusted=\(axTrusted), hasEventTap=\(hasTap)，拒绝隐藏光标并立即安全回退",
                category: .peer
            )
            triggerCursorCaptureSafetyFallback(
                reason: !axTrusted ? "ax_untrusted" : "event_tap_unavailable",
                fromEventTap: false
            )
            return false
        }

        return withTapStateLock {
            combinedSessionEventSource?.localEventsSuppressionInterval = 0
            hidSystemEventSource?.localEventsSuppressionInterval = 0
            MacBackgroundCursorBridge.enableBackgroundCursorControl()
            CGAssociateMouseAndMouseCursorPosition(0)
            isMouseDissociated = true
            if let warpTo {
                warpCrossedCursorSafelyOffMain(to: warpTo, from: lastObservedCrossedCursorLocation)
            }
            cursorDriftGuard.markReasserted(atUptime: ProcessInfo.processInfo.systemUptime)
            if cursorHideBalanceCount >= 16 {
                while cursorHideBalanceCount > 1 {
                    CGDisplayShowCursor(CGMainDisplayID())
                    cursorHideBalanceCount -= 1
                }
            }
            if CGDisplayHideCursor(CGMainDisplayID()) == .success {
                cursorHideBalanceCount = min(cursorHideBalanceCount + 1, 16)
            }
            return true
        }
    }

    /// 光标捕获安全铁闸触发后的统一防递归回退恢复入口：立即解除鼠标解耦/隐藏并将状态机收敛至 `.locked`。
    private func triggerCursorCaptureSafetyFallback(reason: String, fromEventTap: Bool) {
        restoreLocalCursorSafely(warpTo: nil)
        guard !isInCursorSafetyFallback else { return }
        let performReset: @MainActor () -> Void = { [weak self] in
            guard let self, !self.isInCursorSafetyFallback else { return }
            self.isInCursorSafetyFallback = true
            defer { self.isInCursorSafetyFallback = false }
            self.reconcilePermissionRefreshTimer()
            self.emergencyReleaseAndReset(reason: reason)
        }
        if fromEventTap {
            DispatchQueue.main.async {
                performReset()
            }
        } else {
            performReset()
        }
    }

    /// CRITICAL CURSOR SAFETY：无论任何原因离开跨屏态，严格按 6 步零跳变原子顺序恢复光标：
    /// 1. 快照解耦标志与 Warp 前真实基准点 -> 2. 清理漂移/合并器状态 -> 3. 清零 250ms Warp 抑制窗 ->
    /// 4. 保持解耦下先 Warp + 武装 postWarpDeltaFilter + 同步内部坐标 -> 5. 再恢复鼠标耦合 -> 6. 最后解除光标隐藏。
    private func restoreLocalCursorSafely(warpTo: CGPoint?, preservingActiveLocalDrag: Bool = false) {
        cursorReassertWorkItem?.cancel()
        cursorReassertWorkItem = nil
        withTapStateLock {
            restoreLocalCursorSafelyOffMain(warpTo: warpTo, preservingActiveLocalDrag: preservingActiveLocalDrag)
        }
    }

    private func clearLocalHeldInputState() {
        withTapStateLock {
            localHeldKeyCodes.removeAll()
            localModifierFlags = []
            keysPassedToLocalOs.removeAll()
            localHeldMouseButtons.removeAll()
            suppressedToggleKeyCodes.removeAll()
            forwardedRemoteKeyCodes.removeAll()
        }
    }

    /// 以 `.combinedSessionState` 实时硬件按键状态清理已抬起但漏掉 keyUp 的陈旧按住键码，消除 `heldKeys=1` 泄漏。
    private func reconcileStaleHeldKeyCodes() {
        withTapStateLock {
            reconcileStaleHeldKeyCodesOffMain()
        }
    }

    private func emergencyReleaseAndReset(reason: String) {
        transportKeepaliveTracker.reset()
        heartbeatStallGuard.reset()
        pendingSwitchFocusHandoff = nil
        abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: reason == "app_terminate")
        abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
        abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: reason == "app_terminate")
        clearLocalHeldInputState()
        disarmKeyMergeTimer()
        let (leftover, effects): ([UInt16], [SoftKvmEffect]) = withTapStateLock {
            keyMergeQueue.reset()
            let leftoverKeys = perSourceKeys.hasAnyHeldKeys ? perSourceKeys.sweepAll() : []
            motionLease.reset()
            inboundMouseScaler.reset()
            pendingMouseIsRawUnscaled = nil
            lastOutboundUnifiedTsUs = 0
            nativePassthroughDownSet.removeAll()
            physicalLeftHeldInRemoteSession = false
            let fxs = stateMachine.handleDisconnectOrSystemInterrupt(reason: reason, nowMs: currentStateMachineNowMsOffMain())
            cachedActiveSeams = []
            return (leftoverKeys, fxs)
        }
        if !leftover.isEmpty {
            postKeyUpEvents(for: leftover, clearAllTrackers: true)
        }
        isInboundRemoteFileDragActive = false
        remoteLeftMouseDownInjectedToOs = false
        applyEffects(effects)
        resetAndHideEdgeGlow(fromEventTap: false, immediateHide: true)
        overlay.clearRemoteDragOverlay()
        overlay.setLocalDragOverlay(.none)
        withTapStateLock { cachedOverlayHasActiveDragBadge = false }
        onControlledSessionEnded?()
        restoreLocalCursorSafely(warpTo: nil)
        syncPublishedToggleFlags()
    }

    // MARK: - 方案 #2/#4 延迟取消源端安全序列、双向反向拖拽与 0x2B/0x2C 执行器

    private func abortActiveReverseInboundDragIfNeeded(fromEventTap: Bool) {
        guard reverseInboundDragSM.isActive || reverseInboundDragSM.hasPendingSession else { return }
        let revEffects = reverseInboundDragSM.handleSafetyAbort(
            physicalLeftDown: localHeldMouseButtons.contains(.left),
            localHostId: peerLink.localHostId
        )
        if !revEffects.isEmpty {
            executeReverseInboundDragEffects(revEffects, dropPoint: currentDropTargetCGPoint, fromEventTap: fromEventTap)
        }
    }

    private func executeReverseInboundDragEffects(
        _ effects: [ReverseInboundDragStateMachine.Effect],
        dropPoint: CGPoint,
        fromEventTap: Bool
    ) {
        for effect in effects {
            switch effect {
            case .showInboundDragOverlay(let iconKind, let itemCount):
                if fromEventTap {
                    DispatchQueue.main.async { [weak self] in
                        self?.overlay.showRemoteDragOverlay(iconKind: iconKind, itemCount: itemCount, cursorCGPoint: dropPoint)
                    }
                } else {
                    overlay.showRemoteDragOverlay(iconKind: iconKind, itemCount: itemCount, cursorCGPoint: dropPoint)
                }

            case .clearInboundDragOverlay:
                if fromEventTap {
                    DispatchQueue.main.async { [weak self] in
                        self?.overlay.clearRemoteDragOverlay(cursorCGPoint: dropPoint)
                    }
                } else {
                    overlay.clearRemoteDragOverlay(cursorCGPoint: dropPoint)
                }

            case .sendDragSyncCancel(let payload):
                enqueueOutboundControlJSON(msgType: .dragSessionSync, value: payload)

            case .sendDragSyncResumeSource(let payload):
                enqueueOutboundControlJSON(msgType: .dragSessionSync, value: payload)

            case .sendDragSyncCommitSourceCancel(let payload):
                enqueueOutboundControlJSON(msgType: .dragSessionSync, value: payload)

            case .commitLocalDrop(let session):
                if fromEventTap {
                    DispatchQueue.main.async { [weak self] in
                        self?.onReverseInboundDropCommit?(session, dropPoint)
                    }
                } else {
                    onReverseInboundDropCommit?(session, dropPoint)
                }
            }
        }
        if !fromEventTap {
            reconcileActiveSessionTimers()
        }
    }

    private func abortSuspendedReverseSourceDragIfNeeded(fromEventTap: Bool, synchronous: Bool) {
        guard suspendedReverseSourceDragSM.isSuspended else { return }
        let srcEffects = suspendedReverseSourceDragSM.handleAbort()
        if !srcEffects.isEmpty {
            executeSuspendedReverseSourceDragEffects(srcEffects, fromEventTap: fromEventTap, synchronousCancel: synchronous)
        }
    }

    private func executeSuspendedReverseSourceDragEffects(
        _ effects: [SuspendedReverseSourceDragStateMachine.Effect],
        fromEventTap: Bool,
        synchronousCancel: Bool = false
    ) {
        for effect in effects {
            switch effect {
            case .revokeDragToken(let token):
                dragTokenRevoker?(token)

            case .performAtomicSourceCancelSequence:
                let park = suspendedReverseDragParkPoint
                suspendedReverseDragParkPoint = nil
                lastSuspendedReverseDragCandidate = nil
                scheduleAtomicSourceDragCancelSequence(
                    fromEventTap: fromEventTap,
                    synchronous: synchronousCancel,
                    explicitParkPoint: park
                )

            case .resumeSuspendedSourceDrag:
                break
            }
        }
        if fromEventTap {
            DispatchQueue.main.async { [weak self] in
                self?.reconcileActiveSessionTimers()
                self?.reconcileEventTap()
            }
        } else {
            reconcileActiveSessionTimers()
            reconcileEventTap()
        }
    }

    private func abortActiveOutboundDragIfNeeded(fromEventTap: Bool, synchronous: Bool) {
        guard deferredDragSM.hasActiveSession else { return }
        let dragEffects = deferredDragSM.handleAbortOrDisconnect(wasLeftButtonPhysicallyHeld: mouseLeftPassedToLocalOs)
        mouseLeftPassedToLocalOs = false
        localDragStartPoint = nil
        localDragThresholdMet = false
        stateMachine.resetLocalDragSeamHysteresis()
        dragMonitor.cancelActiveGesture()
        if !dragEffects.isEmpty {
            executeOutboundDragEffects(dragEffects, fromEventTap: fromEventTap, synchronousCancel: synchronous)
        }
    }

    private func executeOutboundDragEffects(
        _ effects: [DeferredSourceDragStateMachine.Effect],
        fromEventTap: Bool,
        synchronousCancel: Bool = false
    ) {
        for effect in effects {
            switch effect {
            case .sendDragSyncEnter(let payload):
                enqueueOutboundControlJSON(msgType: .dragSessionSync, value: payload)

            case .sendDragSyncCancel(let payload):
                enqueueOutboundControlJSON(msgType: .dragSessionSync, value: payload)

            case .sendDragDropCommit(let payload):
                enqueueOutboundControlJSON(msgType: .dragDropCommit, value: payload)

            case .revokeDragToken(let token):
                dragTokenRevoker?(token)

            case .preserveSourceDragForResume:
                // 路径 A：保留本地左键与拖拽手势状态，解冻光标后下一帧无缝续接源端原生 NSDraggingSession
                preserveLocalDragOnNextRestore = true

            case .performAtomicSourceCancelSequence:
                scheduleAtomicSourceDragCancelSequence(fromEventTap: fromEventTap, synchronous: synchronousCancel)
            }
        }
    }

    /// 原子安全取消源端挂起 `NSDraggingSession`（路径 B / 路径 C / 断连 / 3×Esc）：
    /// 1. 保持停泊在安全菜单栏空白区（避开刘海/热区/Apple菜单与副屏应用）；
    /// 2. 经 `SourceDragEscapeCancelPolicy` 门控校验：仅当前台应用 == 起拖源进程且非终端/模态编辑器黑名单时，
    ///    才以 `CGEvent.postToPid` 定向发送净空 `flags = []` 的 `kVK_Escape`（绝不向全局 HID 广播 `Esc` 泄漏至 Ghostty 等终端）；
    /// 3. `+12ms` 后再次锁定安全停泊点并补发净空 `flags = []` 的合成 `leftMouseUp` 干净终结 `CoreDrag` 会话（源端文件 100% 留原位）。
    private func scheduleAtomicSourceDragCancelSequence(
        fromEventTap: Bool,
        synchronous: Bool,
        explicitParkPoint: CGPoint? = nil
    ) {
        sourceDragCancelGeneration &+= 1
        let gen = sourceDragCancelGeneration
        let capturedOwner = activeSourceDragOwner
        let safePark = explicitParkPoint
            ?? activeSourceDragSafeParkPoint
            ?? resolveSafeMenuBarParkingPoint(
                dragOriginPoint: localDragOriginCGPoint ?? controlledDragOriginCGPoint,
                fallbackPoint: capturedAnchorCenter
            )

        if synchronous {
            postSafeCancelEscape(at: safePark, sourceOwner: capturedOwner)
            usleep(12_000)
            ensureParkedAtSafeMenuBarPoint(safePark)
            postSafeCancelSyntheticLeftUp(at: safePark)
            activeSourceDragOwner = nil
            return
        }

        let runSequence: @MainActor () -> Void = { [weak self] in
            guard let self, self.sourceDragCancelGeneration == gen else { return }
            self.postSafeCancelEscape(at: safePark, sourceOwner: capturedOwner)
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(12)) { [weak self] in
                guard let self, self.sourceDragCancelGeneration == gen else { return }
                self.ensureParkedAtSafeMenuBarPoint(safePark)
                self.postSafeCancelSyntheticLeftUp(at: safePark)
                self.activeSourceDragOwner = nil
            }
        }

        if fromEventTap {
            // 严禁在 CGEventTap 同步回调栈内直接 CGEvent.post，推迟到下一个主 RunLoop tick 避免 WindowServer 重入
            DispatchQueue.main.async {
                runSequence()
            }
        } else {
            runSequence()
        }
    }

    private func ensureParkedAtSafeMenuBarPoint(_ safePark: CGPoint) {
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        if stateMachine.state.isCrossedToPeer {
            warpCrossedCursorSafely(to: safePark, from: lastObservedCrossedCursorLocation)
        } else {
            lastParkingPoint = safePark
            CGWarpMouseCursorPosition(safePark)
        }
    }

    private func postSafeCancelEscape(at safePark: CGPoint, sourceOwner: SourceDragAppIdentity?) {
        ensureParkedAtSafeMenuBarPoint(safePark)

        let frontApp = NSWorkspace.shared.frontmostApplication
        let frontOwner = frontApp.map {
            SourceDragAppIdentity(pid: $0.processIdentifier, bundleId: $0.bundleIdentifier)
        }
        guard let targetPid = SourceDragEscapeCancelPolicy.targetPidForCancelEscape(
            sourceOwner: sourceOwner,
            frontmostOwner: frontOwner
        ) else {
            let skipReason: String
            if sourceOwner == nil {
                skipReason = "unknownSource"
            } else if sourceOwner?.pid != frontOwner?.pid {
                skipReason = "frontmostMismatch"
            } else {
                skipReason = "denylistedBundle"
            }
            AppLogger.shared.info(
                "源端拖拽取消已跳过 kVK_Escape 注入（仅用安全停泊区 leftMouseUp 收尾）: reason=\(skipReason), source=\(sourceOwner?.bundleId ?? "nil")(pid=\(sourceOwner?.pid ?? 0)), frontmost=\(frontOwner?.bundleId ?? "nil")(pid=\(frontOwner?.pid ?? 0))",
                category: .peer
            )
            return
        }

        let source = injectedEventSource
        if let escDown = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_Escape), keyDown: true) {
            escDown.flags = []
            escDown.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            escDown.postToPid(pid_t(targetPid))
        }
        if let escUp = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_Escape), keyDown: false) {
            escUp.flags = []
            escUp.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            escUp.postToPid(pid_t(targetPid))
        }
    }

    private func postSafeCancelSyntheticLeftUp(at safePark: CGPoint) {
        let source = injectedEventSource
        if let upEvent = CGEvent(
            mouseEventSource: source,
            mouseType: .leftMouseUp,
            mouseCursorPosition: safePark,
            mouseButton: .left
        ) {
            upEvent.flags = []
            upEvent.setIntegerValueField(.mouseEventButtonNumber, value: 0)
            upEvent.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            postSyntheticHidEvent(upEvent)
        }
    }

    // MARK: - 活跃会话定时器（独立高优先级严格 GCD 保活泵 + 独立 coalesceQueue + 防 App Nap 低延迟令牌，Locked 态 0% CPU 占用）

    nonisolated private func syncOutboundKeepaliveBoxOffMain() {
        guard case .crossedToPeer(let sessionId) = stateMachine.state else {
            keepalivePumpBox.update(encodedKeepalive: nil)
            return
        }
        var flags: KvmBatchFlags = [.keepalive]
        if cachedSwapCmdCtrl {
            flags.insert(.swapCmdCtrl)
        }
        if stateMachine.isEffectiveCrossingArmedOnRemote {
            flags.insert(.crossingArmedOnRemote)
        }
        let batch = KvmInputBatch(sessionId: sessionId, flags: flags, events: [])
        keepalivePumpBox.update(encodedKeepalive: try? KvmInputBatchCodec.encode(batch))
    }

    private func syncOutboundKeepaliveBox() {
        withTapStateLock {
            syncOutboundKeepaliveBoxOffMain()
        }
    }

    private func reconcileActiveSessionTimers(deferActivityAssertion: Bool = false) {
        let (needsCoalesce, needsFastHeartbeat, isLockedState): (Bool, Bool, Bool) = withTapStateLock {
            let coalesce = stateMachine.state.isCrossedToPeer
            let fast = stateMachine.state.isCrossedToPeer
                || stateMachine.state.isControlledByPeer
                || stateMachine.remoteSessionWatchdogArmed
                || suspendedReverseSourceDragSM.isSuspended
                || reverseInboundDragSM.hasPendingSession
            let locked = (stateMachine.state == .locked)
            if !coalesce, let timer = coalesceTimer {
                timer.cancel()
                coalesceTimer = nil
                coalesceTimerDeadlineMs = nil
            }
            return (coalesce, fast, locked)
        }
        let desiredHeartbeatIntervalMs: Int
        if needsFastHeartbeat {
            desiredHeartbeatIntervalMs = 50
        } else if !isLockedState {
            // 空闲 .armedLocal 态（未跨屏、无远端控制/看门狗、无拖拽）：断连与拓扑变更均为事件驱动，
            // 降频为可合并的 2s 轻巡检并释放 .latencyCritical，避免静置期产生 20Hz 严格定时器中断唤醒。
            desiredHeartbeatIntervalMs = 2_000
        } else {
            desiredHeartbeatIntervalMs = 0
        }

        if needsFastHeartbeat && sessionActivityToken == nil && !deferActivityAssertion {
            sessionActivityToken = ProcessInfo.processInfo.beginActivity(
                options: [.userInitiated, .latencyCritical],
                reason: "MiDisplay Soft KVM Active Session"
            )
        } else if !needsFastHeartbeat, let token = sessionActivityToken {
            ProcessInfo.processInfo.endActivity(token)
            sessionActivityToken = nil
        }

        if needsCoalesce && backgroundKeepaliveTimer == nil {
            let pumpBox = keepalivePumpBox
            let intervalMs = Int(SoftKvmWireConstants.keepaliveIntervalMs)
            let timer = DispatchSource.makeTimerSource(flags: .strict, queue: keepalivePumpQueue)
            timer.schedule(deadline: .now() + .milliseconds(intervalMs), repeating: .milliseconds(intervalMs), leeway: .milliseconds(5))
            timer.setEventHandler {
                pumpBox.pumpIfActive()
            }
            timer.resume()
            backgroundKeepaliveTimer = timer
        } else if !needsCoalesce, let timer = backgroundKeepaliveTimer {
            timer.cancel()
            backgroundKeepaliveTimer = nil
        }

        if desiredHeartbeatIntervalMs != heartbeatTimerIntervalMs {
            heartbeatTimer?.cancel()
            heartbeatTimer = nil
            heartbeatTimerIntervalMs = desiredHeartbeatIntervalMs
            lastFastHeartbeatTickUptimeNs = nil
            let isFastTimer = desiredHeartbeatIntervalMs > 0 && desiredHeartbeatIntervalMs <= 50
            heartbeatStallGuard.reset(nowMonoMs: isFastTimer ? currentUptimeMs() : 0)
            if desiredHeartbeatIntervalMs > 0 {
                let flags: DispatchSource.TimerFlags = desiredHeartbeatIntervalMs <= 50 ? .strict : []
                let leewayMs = desiredHeartbeatIntervalMs <= 50 ? 5 : 500
                let timer = DispatchSource.makeTimerSource(flags: flags, queue: .main)
                timer.schedule(
                    deadline: .now() + .milliseconds(desiredHeartbeatIntervalMs),
                    repeating: .milliseconds(desiredHeartbeatIntervalMs),
                    leeway: .milliseconds(leewayMs)
                )
                timer.setEventHandler { [weak self] in
                    MainActor.assumeIsolated {
                        self?.handleSessionHeartbeatTick()
                    }
                }
                timer.resume()
                heartbeatTimer = timer
            }
        }
    }

    private func stopActiveSessionTimers() {
        keepalivePumpBox.update(encodedKeepalive: nil)
        withTapStateLock {
            coalesceTimer?.cancel()
            coalesceTimer = nil
            coalesceTimerDeadlineMs = nil
        }
        keyMergeTimer?.cancel()
        keyMergeTimer = nil
        keyMergeTimerDeadlineMonoUs = nil
        backgroundKeepaliveTimer?.cancel()
        backgroundKeepaliveTimer = nil
        heartbeatTimer?.cancel()
        heartbeatTimer = nil
        heartbeatTimerIntervalMs = 0
        lastFastHeartbeatTickUptimeNs = nil
        heartbeatStallGuard.reset()
        if let token = sessionActivityToken {
            ProcessInfo.processInfo.endActivity(token)
            sessionActivityToken = nil
        }
    }

    /// 按需精确单次对齐调度尾包刷新定时器（运行于独立高优串行 `coalesceQueue`，经 `tapStateLock` 与 Tap 线程严格保序）：
    /// - 仅在 `mouseCoalescer` 或 `wheelCoalescer` 存在缓冲尾包时按 `remainingDelayMs` 安排单次 `DispatchSourceTimer`（`leeway: 100µs`）；
    /// - 缓冲已清空时立刻 disarm，彻底消除主线程耦合与拍频抖动。
    nonisolated private func scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: Double) {
        guard stateMachine.state.isCrossedToPeer else {
            disarmCoalesceTimerOffMain()
            return
        }
        let mouseDelay = mouseCoalescer.remainingDelayMs(atMs: nowMsDouble)
        let wheelDelay = wheelCoalescer.remainingDelayMs(atMs: nowMsDouble)
        let minDelay: Double?
        switch (mouseDelay, wheelDelay) {
        case (let m?, let w?):
            minDelay = min(m, w)
        case (let m?, nil):
            minDelay = m
        case (nil, let w?):
            minDelay = w
        case (nil, nil):
            minDelay = nil
        }
        guard let rawRemaining = minDelay else {
            disarmCoalesceTimerOffMain()
            return
        }

        // 留出 50µs 安全余量确保唤醒时满足 `>= windowMs`，并钳位下界为 0.25ms 避免忙等
        let scheduleDelayMs = max(0.25, rawRemaining + 0.05)
        let targetDeadlineMs = nowMsDouble + scheduleDelayMs
        if let existingDeadline = coalesceTimerDeadlineMs,
           existingDeadline >= nowMsDouble,
           abs(existingDeadline - targetDeadlineMs) <= 0.15 {
            return
        }

        let timer: DispatchSourceTimer
        if let existing = coalesceTimer {
            timer = existing
        } else {
            let created = DispatchSource.makeTimerSource(flags: .strict, queue: coalesceQueue)
            created.setEventHandler { [weak self] in
                self?.flushMouseCoalescerIfDueOffMain()
            }
            created.resume()
            coalesceTimer = created
            timer = created
        }

        let delayUs = max(250, Int((scheduleDelayMs * 1000.0).rounded()))
        timer.schedule(deadline: .now() + .microseconds(delayUs), repeating: .never, leeway: .microseconds(100))
        coalesceTimerDeadlineMs = targetDeadlineMs
    }

    nonisolated private func disarmCoalesceTimerOffMain() {
        guard coalesceTimerDeadlineMs != nil else { return }
        coalesceTimer?.schedule(deadline: .distantFuture, repeating: .never)
        coalesceTimerDeadlineMs = nil
    }

    nonisolated private func flushMouseCoalescerIfDueOffMain() {
        withTapStateLock {
            coalesceTimerDeadlineMs = nil
            guard stateMachine.state.isCrossedToPeer else { return }
            let nowDouble = currentUptimeMsDoubleOffMain()
            let fallbackTsUs = localMonoToUnifiedUsOffMain(PeerClockSync.monotonicNowUs())
            var outEvents: [(event: KvmInputEvent, unifiedTsUs: Int64)] = []
            var flushedMouse = false
            var flushedMouseRawUnscaled = false
            if let coalescedMove = mouseCoalescer.flushIfDue(atMs: nowDouble) {
                let moveTs = pendingMouseCoalesceUnifiedTsUs ?? fallbackTsUs
                pendingMouseCoalesceUnifiedTsUs = nil
                flushedMouseRawUnscaled = pendingMouseIsRawUnscaled ?? false
                pendingMouseIsRawUnscaled = nil
                outEvents.append((.mouseMove(dx: coalescedMove.dx, dy: coalescedMove.dy), moveTs))
                flushedMouse = true
            }
            if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowDouble) {
                let wheelTs = pendingWheelCoalesceUnifiedTsUs ?? fallbackTsUs
                pendingWheelCoalesceUnifiedTsUs = nil
                outEvents.append((.mouseWheel(
                    dx: coalescedWheel.wireX,
                    dy: coalescedWheel.wireY,
                    isContinuous: coalescedWheel.isContinuous
                ), wheelTs))
            }
            if !outEvents.isEmpty {
                transmitTimedInputEventsOffMain(
                    outEvents,
                    nowMs: currentStateMachineNowMsOffMain(),
                    nowMsDouble: nowDouble,
                    mouseFlushSource: flushedMouse ? .timer : nil,
                    rawUnscaledMouseDelta: flushedMouseRawUnscaled
                )
            }
            scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowDouble)
        }
    }

    private func scheduleCoalescedFlushIfNeeded(nowMsDouble: Double) {
        withTapStateLock {
            scheduleCoalescedFlushIfNeededOffMain(nowMsDouble: nowMsDouble)
        }
    }

    private func disarmCoalesceTimer() {
        withTapStateLock {
            disarmCoalesceTimerOffMain()
        }
    }

    private func flushMouseCoalescerIfDue() {
        flushMouseCoalescerIfDueOffMain()
    }

    private func handleSessionHeartbeatTick() {
        recordMainThreadPhase("heartbeat")
        let passBrightness = shouldPassThroughCrossedBrightnessFunctionKeys()
        withTapStateLock {
            cachedPassThroughCrossedBrightnessKeys = passBrightness
            if stateMachine.state.isCrossedToPeer && heartbeatTimer != nil && heartbeatTimerIntervalMs == 50 {
                let nowNs = DispatchTime.now().uptimeNanoseconds
                if let prevNs = lastFastHeartbeatTickUptimeNs, nowNs >= prevNs {
                    let actualDtMs = Double(nowNs &- prevNs) / 1_000_000.0
                    telemetryTracker.recordMainThreadHeartbeatInterval(actualDtMs: actualDtMs, expectedDtMs: 50.0)
                }
                lastFastHeartbeatTickUptimeNs = nowNs
            } else {
                lastFastHeartbeatTickUptimeNs = nil
            }
        }
        let nowMonoMs = currentUptimeMs()
        let nowMs = currentStateMachineNowMs()
        let heartbeatStateSnap = withTapStateLock {
            (
                isPooled: stateMachine.state.isPooled,
                isRemoteFocus: stateMachine.state.isPooledRemoteFocus,
                isLocalFocus: stateMachine.state.isPooledLocalFocus,
                dissociated: isMouseDissociated,
                hasActiveEventTap: eventTap.map { CGEvent.tapIsEnabled(tap: $0) } ?? false
            )
        }
        if heartbeatStateSnap.isPooled || heartbeatStateSnap.dissociated {
            let nowUptime = ProcessInfo.processInfo.systemUptime
            if (nowUptime - lastPooledAxCheckUptime) >= 0.5 && !isAxTrustProbeInFlight {
                lastPooledAxCheckUptime = nowUptime
                probeAccessibilityTrustedAsync(trigger: "heartbeat") { [weak self] trusted in
                    guard let self else { return }
                    let snap = self.withTapStateLock {
                        (self.stateMachine.state.isPooledRemoteFocus, self.isMouseDissociated, self.stateMachine.state.isPooled)
                    }
                    if !trusted && (snap.0 || snap.1) {
                        AppLogger.shared.warning(
                            "Soft KVM 后台巡检检测到辅助功能权限已撤销 (axTrusted=false, dissociated=\(snap.1))，立即安全回退恢复光标",
                            category: .peer
                        )
                        self.triggerCursorCaptureSafetyFallback(reason: "ax_untrusted", fromEventTap: false)
                    } else if !trusted && snap.2 {
                        self.reconcilePermissionRefreshTimer()
                        self.reconcileEventTap()
                    }
                }
            }
            if heartbeatStateSnap.isRemoteFocus || heartbeatStateSnap.dissociated {
                if !SoftKvmCursorCaptureGate.canCaptureCursor(
                    axTrusted: isAccessibilityTrusted,
                    hasActiveEventTap: heartbeatStateSnap.hasActiveEventTap
                ) {
                    let reason = !isAccessibilityTrusted ? "ax_untrusted" : "event_tap_unavailable"
                    AppLogger.shared.warning(
                        "Soft KVM 跨屏/对端租约态检测到权限或事件钩子失效 (axTrusted=\(isAccessibilityTrusted), hasActiveEventTap=\(heartbeatStateSnap.hasActiveEventTap), dissociated=\(heartbeatStateSnap.dissociated))，立即安全回退恢复光标",
                        category: .peer
                    )
                    triggerCursorCaptureSafetyFallback(reason: reason, fromEventTap: false)
                    return
                }
            }
        }
        if heartbeatStateSnap.isLocalFocus {
            let pId = peerHostId
            let (didReassoc, staleHideCount): (Bool, Int) = withTapStateLock {
                var reassoc = false
                if (isLocalCursorDissociatedForPeerLease || isMouseDissociated)
                    && (pId.isEmpty || !motionLease.isHeldByPeer(pId, atMonoUs: PeerClockSync.monotonicNowUs())) {
                    reassociateLocalMouseZeroJumpIfNeededOffMain(fromEventLocation: currentCursorCGPointOffMain())
                    reassoc = true
                }
                var stale = 0
                if cursorHideBalanceCount > 0 {
                    stale = cursorHideBalanceCount
                    while cursorHideBalanceCount > 0 {
                        CGDisplayShowCursor(CGMainDisplayID())
                        cursorHideBalanceCount -= 1
                    }
                }
                return (reassoc, stale)
            }
            if didReassoc {
                AppLogger.shared.info(
                    "Soft KVM 看门狗自愈：对端 MotionLease 已释放，已自动恢复本机鼠标耦合",
                    category: .peer
                )
            }
            if staleHideCount > 0 {
                AppLogger.shared.warning(
                    "Soft KVM 看门狗自愈：PooledLocalFocus 态检测到残留 cursorHideBalanceCount=\(staleHideCount)，已强制恢复光标可见",
                    category: .peer
                )
            }
        }
        let ctx = buildContext()
        let (prevState, isArmedWatchdog, activeSid): (SoftKvmState, Bool, UInt32) = withTapStateLock {
            (
                stateMachine.state,
                stateMachine.state.isPooledLocalFocus && stateMachine.remoteSessionWatchdogArmed,
                stateMachine.activeSessionId ?? 0
            )
        }
        let transportFresh: Bool
        let stallRecovered: Bool
        if isArmedWatchdog {
            transportFresh = transportKeepaliveTracker.hasFreshActivity(
                forSessionId: activeSid,
                nowMonoMs: nowMonoMs
            )
            stallRecovered = heartbeatStallGuard.observeFastWatchdogTick(nowMonoMs: nowMonoMs)
        } else {
            heartbeatStallGuard.reset()
            transportFresh = false
            stallRecovered = false
        }
        let epochNowMs = currentCanonicalEpochNowMs()
        let (effects, newState): ([SoftKvmEffect], SoftKvmState) = withTapStateLock {
            let fxs = stateMachine.tick(
                nowMs: nowMs,
                context: ctx,
                transportFreshForActiveSession: transportFresh,
                mainThreadStallRecovered: stallRecovered,
                epochNowMs: epochNowMs
            )
            return (fxs, stateMachine.state)
        }
        if !effects.isEmpty {
            if prevState.isPooled && !newState.isPooled {
                cursorReassertWorkItem?.cancel()
                cursorReassertWorkItem = nil
                recentlyAppearedLocalDisplayKeyInCrossed = nil
                abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
                abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
                abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
            }
            applyEffects(effects)
        }
        let suspendTimeoutEffects: [SuspendedReverseSourceDragStateMachine.Effect] = withTapStateLock {
            suspendedReverseSourceDragSM.isSuspended ? suspendedReverseSourceDragSM.checkTimeout(nowMs: nowMs) : []
        }
        if !suspendTimeoutEffects.isEmpty {
            AppLogger.shared.warning(
                "挂起反向拖拽超时（30s 或等待 0x30 超过 1.5s），已自动吊销令牌并安全取消防卡死",
                category: .peer
            )
            executeSuspendedReverseSourceDragEffects(suspendTimeoutEffects, fromEventTap: false)
        }
        if withTapStateLock({ reverseInboundDragSM.expirePendingIfNeeded(nowMs: nowMs) }) {
            reconcileActiveSessionTimers()
        }
        drainAndFeedSendDurationSamples()
        if withTapStateLock({ pollingController.applyPendingIfIdle(nowMs: nowMs) != nil }) {
            applyActivePollingWindow(fromEventTap: false)
        }
        emitPeriodicTelemetryIfDue()
    }

    // MARK: - Toggle 状态同步、HUD 通知、窄带近边辉光与全自动三档回报率

    private func syncPublishedToggleFlags() {
        let (nextCrossingActive, nextLockedOnPeer): (Bool, Bool) = withTapStateLock {
            (
                stateMachine.state.isPooled
                    || stateMachine.isCrossingToggleActive
                    || stateMachine.isRemoteCrossingActive,
                stateMachine.isCursorLockedOnPeer
            )
        }
        if isCrossingActive != nextCrossingActive {
            isCrossingActive = nextCrossingActive
        }
        if isCursorLockedOnPeer != nextLockedOnPeer {
            isCursorLockedOnPeer = nextLockedOnPeer
        }
    }

    private func presentKvmHudEffect(_ effect: SoftKvmEffect) {
        recordMainThreadPhase("hud_present")
        guard !isCalibrationSessionActive else { return }
        switch effect {
        case .notifyCrossingModeChanged(let active, let cursorLockedOnPeer, let reason):
            guard let decision = SoftKvmHudPolicy.resolveCrossingModeHud(
                active: active,
                cursorLockedOnPeer: cursorLockedOnPeer,
                reason: reason,
                isLocalInRemoteFocus: stateMachine.state.isPooledRemoteFocus,
                peerDisplayName: lockedPeerDisplayName,
                activeFocusHostDisplayName: activeFocusHostDisplayName
            ) else {
                return
            }
            InputSwitchHUD.shared.showKvmCrossingStatus(
                title: decision.title,
                subtitle: decision.subtitle,
                active: decision.active,
                isWarning: decision.isWarning
            )

        case .notifyToggleRejected(let reason):
            let subtitle: String
            switch reason {
            case .peerDisconnected:
                subtitle = "对端未连接"
            case .peerDisabled:
                subtitle = "对端已禁用跨屏键鼠"
            case .noActivePeerDisplay:
                subtitle = "对端无活跃屏幕"
            case .noOverlappingSeam:
                subtitle = "未配置相邻重叠边"
            case .localDisabled:
                subtitle = "本机已禁用跨屏键鼠"
            case .notController:
                subtitle = "当前无法切换跨屏模式"
            }
            InputSwitchHUD.shared.showKvmCrossingStatus(
                title: "无法激活跨屏",
                subtitle: subtitle,
                active: false,
                isWarning: true
            )

        case .notifyEmergencyReclaim(let reason, let initiatorHostId, let initiatorOs, let cancelledItems):
            let suppressedReasons: Set<String> = [
                "app_terminate",
                "user_disabled",
                "recording_shortcut",
                "role_changed",
                "role_sync",
                "calibration_start",
                "calibration_end",
            ]
            guard !suppressedReasons.contains(reason) else { return }
            switch reason {
            case "emergency_reclaim":
                let peerOsRaw = PeerWireConstants.normalizeOsTag(peerLink.peerTopology?.os ?? peerLink.pairedPeer?.peerOs)
                let copy = KvmEmergencyReclaimFormatter.notificationCopy(
                    initiatorHostId: initiatorHostId,
                    initiatorOs: initiatorOs,
                    cancelledItems: cancelledItems ?? [],
                    localHostId: localHostId,
                    localOs: "macos",
                    peerOs: peerOsRaw
                )
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: copy.title,
                    subtitle: copy.subtitle,
                    active: false,
                    isWarning: true
                )
            case "manual_reclaim":
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "已紧急退出跨屏",
                    subtitle: "已释放全部按键并恢复独立控制",
                    active: false,
                    isWarning: false
                )
            case "ax_untrusted":
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "无法接收跨屏",
                    subtitle: "缺少「设备控制和数据访问」权限",
                    active: false,
                    isWarning: true
                )
            case "peer_disconnected":
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已关闭",
                    subtitle: "对端已断开连接",
                    active: false,
                    isWarning: false
                )
            case "peer_no_active_display", "local_no_active_display":
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已关闭",
                    subtitle: "对端无活跃屏幕",
                    active: false,
                    isWarning: false
                )
            case "watchdog_timeout":
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已关闭",
                    subtitle: "连接超时，已恢复独立光标控制",
                    active: false,
                    isWarning: false
                )
            default:
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已关闭",
                    subtitle: "双端已恢复独立光标控制",
                    active: false,
                    isWarning: false
                )
            }

        default:
            break
        }
    }

    private func handleLinkDiagnosticsUpdated(_ report: PeerLinkDiagnosticReport) {
        let nowMs = currentStateMachineNowMs()
        let input = KvmLinkPollingInput(report: report, nowMs: nowMs)
        let changed = withTapStateLock { pollingController.evaluate(input: input) }
        if changed {
            applyActivePollingWindow(fromEventTap: false)
        }
    }

    private func drainAndFeedSendDurationSamples() {
        let samples = keepalivePumpBox.drainSendDurationSamples()
        guard !samples.isEmpty else { return }
        let downgraded: Bool = withTapStateLock {
            var didDowngrade = false
            for sample in samples {
                if pollingController.recordSendDuration(ms: sample.ms, nowMs: sample.nowMs) {
                    didDowngrade = true
                }
            }
            return didDowngrade
        }
        if downgraded {
            applyActivePollingWindow(fromEventTap: false)
        }
    }

    private static func isValidPollingRateHz(_ hz: Int) -> Bool {
        hz == 250 || hz == 500 || hz == 1000
    }

    /// 权威鼠标回报率同步（SYMMETRIC_KVM_SPEC §6.2.3）：
    /// - 在 `PooledRemoteFocus` 且本机鼠持有 `MotionLease` 发包时，本机即为权威 `pollingHz` 广播源；
    /// - 在 `PooledLocalFocus` 且对端鼠持有 `MotionLease` 驱动本机光标时，展示对端实测权威 `pollingHz`；
    /// - 其余情形（本机物理鼠直控或 `Locked` 待命态）展示本机链路就绪档位。
    private func syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: Bool, fromEventTap: Bool) {
        let nowMonoUs = PeerClockSync.monotonicNowUs()
        let (localHz, isLocalAuthoritativeSender, isPeerAuthoritativeSender): (Int, Bool, Bool) = withTapStateLock {
            let hz = pollingController.activeTier.nominalHz
            let holder = motionLease.activeHolder(atMonoUs: nowMonoUs)?.lowercased()
            let localSender = stateMachine.state.isPooledRemoteFocus
                && (holder == nil || holder == localHostIdCached.lowercased())
            let peerSender = stateMachine.state.isPooledLocalFocus
                && !cachedPeerHostId.isEmpty
                && holder == cachedPeerHostId.lowercased()
            return (hz, localSender, peerSender)
        }

        let displayHz = (isPeerAuthoritativeSender ? remoteAuthoritativePollingHz : nil) ?? localHz
        let shouldBroadcast = isLocalAuthoritativeSender
            && peerLink.isConnected
            && (forceBroadcast || localHz != lastBroadcastControllerPollingHz)

        let applyUpdates = { [weak self] in
            guard let self else { return }
            if self.effectiveMousePollingHz != displayHz {
                self.effectiveMousePollingHz = displayHz
            }
            if self.kvmEngineBackend == .rustCoreV3,
               let bridge = self.rustSynergyBridge,
               UInt16(clamping: displayHz) != self.lastSyncedRustPollingHz {
                let targetHz = UInt16(clamping: displayHz)
                if bridge.setPollingRateHz(targetHz) {
                    self.lastSyncedRustPollingHz = targetHz
                }
            }
            if shouldBroadcast {
                self.lastBroadcastControllerPollingHz = localHz
                let baseEpoch = self.currentCanonicalEpochNowMs()
                let (monotonicWall, sid): (Int64, UInt32) = self.withTapStateLock {
                    let wall = max(baseEpoch, self.lastOutboundCrossingEpochMs + 1)
                    self.lastOutboundCrossingEpochMs = wall
                    return (wall, self.stateMachine.activeSessionId ?? 0)
                }
                self.enqueueOutboundControlJSON(
                    msgType: .kvmControlSync,
                    value: KvmControlSyncPayload(
                        sessionId: sid,
                        action: KvmControlSyncPayload.actionPollingRateSync,
                        targetDisplayKey: "",
                        epochMs: monotonicWall,
                        pollingHz: localHz,
                        kvmSymVer: 2,
                        writerHostId: self.localHostId
                    )
                )
            }
        }

        if fromEventTap {
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    applyUpdates()
                }
            }
        } else {
            applyUpdates()
        }
    }

    nonisolated private func applyActivePollingWindowOffMain() {
        let windowMs = pollingController.activeWindowMs
        mouseCoalescer.setWindowMs(windowMs)
        if windowMs == 0.0 && !wheelCoalescer.hasPending {
            disarmCoalesceTimerOffMain()
        }
        let tierLabel = pollingController.activeTier.rawValue
        let reason = pollingController.lastTransitionReason
        let logMsg = String(format: "Soft KVM 回报率切档: tier=%@ (window=%.1fms, reason=%@)", tierLabel, windowMs, reason)
        DispatchQueue.main.async { [weak self] in
            self?.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
            AppLogger.shared.info(logMsg, category: .peer)
        }
    }

    private func applyActivePollingWindow(fromEventTap: Bool) {
        let (windowMs, tierLabel, reason): (Double, String, String) = withTapStateLock {
            let w = pollingController.activeWindowMs
            mouseCoalescer.setWindowMs(w)
            if w == 0.0 && !wheelCoalescer.hasPending {
                disarmCoalesceTimerOffMain()
            }
            return (w, pollingController.activeTier.rawValue, pollingController.lastTransitionReason)
        }
        syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: fromEventTap)
        let logMsg = String(format: "Soft KVM 回报率切档: tier=%@ (window=%.1fms, reason=%@)", tierLabel, windowMs, reason)
        if fromEventTap {
            DispatchQueue.main.async {
                AppLogger.shared.info(logMsg, category: .peer)
            }
        } else {
            AppLogger.shared.info(logMsg, category: .peer)
        }
    }

    // 0x30 is also used for a focus handoff to the middle of a display.
    // Only actual edge transfers may fade an existing preview.
    nonisolated private static func glowDeparture(_ effects: [SoftKvmEffect], from oldState: SoftKvmState,
                                                 pool: SoftKvmPoolMode) -> String? {
        guard oldState.isPooledLocalFocus, pool != .pooledCursorLocked else { return nil }
        var target: String?
        for effect in effects {
            switch effect {
            case .sendCrossEnter(let p) where pool == .pooledOpen: target = p.targetDisplayKey
            // A legacy v1 edge return has no v2 pool ledger.
            case .sendCrossLeave(let p) where p.reason == "edge_return": target = p.returnDisplayKey
            case .sendControlSync(let p) where p.action == KvmControlSyncPayload.actionSwitchFocusHandoff:
                return nil
            default: break
            }
        }
        return target
    }

    nonisolated private func invalidateGlowSample() {
        glowLanding = nil
        glowFrameCutoff = DispatchTime.now().uptimeNanoseconds
        lastDispatchedGlowVisible = false
        lastDispatchedGlowSeamId = nil
        lastDispatchedGlowAlphaBucket = 0
        edgeGlowDispatchGeneration &+= 1
    }

    // Called after cursor restoration. Even if the preview packet was lost,
    // landing a few points inside a seam must not start a new outgoing one.
    private func finishGlowArrival(on displayKey: String, at entry: CGPoint) {
        let seamId: String? = withTapStateLock {
            guard !isCalibrationSessionActive, cachedPeerIsConnected,
                  lastObservedPoolMode == .pooledOpen, stateMachine.ledger.poolMode == .pooledOpen,
                  stateMachine.state.isPooledLocalFocus else { return nil }
            let hit = SoftKvmEdgeGlowEvaluator.evaluate(cursor: entry, seams: previewSeams, isGlowAllowed: true)
            guard let id = hit.seamId, let seam = hit.seam, seam.localDisplay.displayKey == displayKey else { return nil }
            let landed = SoftKvmEntryBounceGuard.inwardNormalDistance(
                cursor: lastLocalCursorPoint, display: seam.localDisplay, edge: seam.localEdge
            )
            guard landed >= 0, landed < SoftKvmEdgeGlowEvaluator.enterDistancePt else { return nil }
            invalidateGlowSample()
            glowLanding = (id, landed)
            return id
        }
        guard let seamId else { return }
        clearGlowRelay()
        overlay.finishArrivalGlow(on: seamId)
    }

    // Runs under the existing tap lock. No network work, window updates
    // or queue waits are allowed here. At most one UI dispatch is pending.
    nonisolated private func sampleGlow(_ cursor: CGPoint) -> SoftKvmEdgeGlowState? {
        let allowed = cachedPeerIsConnected && !isCalibrationSessionActive && stateMachine.state.isPooledLocalFocus
            && stateMachine.isEdgeGlowAllowed
        let hit = SoftKvmEdgeGlowEvaluator.evaluate(
            cursor: cursor, seams: cachedActiveSeams.isEmpty ? previewSeams : cachedActiveSeams, isGlowAllowed: allowed,
            activeSeamId: lastDispatchedGlowSeamId
        )
        if let landing = glowLanding {
            let d = hit.perpendicularDistancePt
            if hit.seamId == landing.seamId && d < SoftKvmEdgeGlowEvaluator.enterDistancePt
                && d > landing.farthest - 2 {
                if d > landing.farthest { glowLanding = (landing.seamId, d) }
                return nil
            }
            glowLanding = nil
        }
        let alpha = hit.isVisible ? Int((hit.alpha * 50).rounded()) : 0
        let position = hit.seam.map { (hit.progress * abs($0.localSeamEndPt - $0.localSeamStartPt)).rounded() } ?? -1
        guard hit.isVisible != lastDispatchedGlowVisible || hit.seamId != lastDispatchedGlowSeamId
                || alpha != lastDispatchedGlowAlphaBucket || (alpha > 0 && position != lastGlowPosition) else { return nil }
        lastDispatchedGlowVisible = hit.isVisible
        lastDispatchedGlowSeamId = hit.seamId
        lastDispatchedGlowAlphaBucket = alpha
        lastGlowPosition = position
        edgeGlowDispatchGeneration &+= 1
        guard alpha > 0 else { return .hidden }
        return SoftKvmEdgeGlowState(
            isVisible: true, seam: hit.seam, seamId: hit.seamId, alpha: Double(alpha) / 50,
            perpendicularDistancePt: hit.perpendicularDistancePt, progress: hit.progress
        )
    }

    nonisolated private func updateEdgeGlowOffMain(for cursor: CGPoint, immediateHide: Bool) {
        guard let sample = sampleGlow(cursor) else { return }
        let scheduled = pendingGlow != nil
        pendingGlow = (sample, edgeGlowDispatchGeneration)
        guard !scheduled else { return }
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            let latest: SoftKvmEdgeGlowState? = self.withTapStateLock {
                defer { self.pendingGlow = nil }
                guard let pending = self.pendingGlow,
                      pending.generation == self.edgeGlowDispatchGeneration else { return nil }
                return pending.sample
            }
            if let latest { self.presentLocalGlow(latest, immediateHide: immediateHide) }
        }
    }

    private func updateEdgeGlow(for cursor: CGPoint, fromEventTap: Bool, immediateHide: Bool) {
        if fromEventTap {
            withTapStateLock { updateEdgeGlowOffMain(for: cursor, immediateHide: immediateHide) }
            return
        }
        if glowExpiry != nil && withTapStateLock({ stateMachine.state.isPooledLocalFocus }) {
            clearGlowRelay()
            overlay.applyEdgeGlow(.hidden, immediateHide: true)
        }
        if let sample = withTapStateLock({ sampleGlow(cursor) }) {
            presentLocalGlow(sample, immediateHide: immediateHide)
        }
    }

    private func presentLocalGlow(_ sample: SoftKvmEdgeGlowState, immediateHide: Bool) {
        glowExpiry?.cancel()
        glowExpiry = nil
        overlay.applyEdgeGlow(sample, immediateHide: immediateHide)
        scheduleGlow(sample.previewPacket)
    }

    // One main-queue timer coalesces updates at 60 Hz, renewing stationary
    // highlights at 150 ms. Encoding and socket writes stay off the input
    // pump and the event tap. A slow receiver cannot build a frame queue.
    private func scheduleGlow(_ packet: KvmEdgeGlowPacket) {
        if packet.alpha == 0 && outboundGlow.alpha == 0 { return }
        if packet.alpha > 0 {
            outboundGlowGeneration = peerConnection.activeControlSessionGeneration
        }
        outboundGlow = packet
        if glowPulse == nil {
            let timer = DispatchSource.makeTimerSource(queue: .main)
            timer.setEventHandler { [weak self] in
                MainActor.assumeIsolated { self?.flushGlow() }
            }
            glowPulse = timer
            timer.resume()
        }
        if !glowSendScheduled {
            glowSendScheduled = true
            let deadline = DispatchTime(uptimeNanoseconds: lastGlowSend &+ 16_666_667)
            glowPulse?.schedule(deadline: max(deadline, .now()))
        }
    }

    private func flushGlow() {
        guard let timer = glowPulse else { return }
        if glowSendInFlight {
            timer.schedule(deadline: .now() + .milliseconds(17))
            return
        }
        let generation = outboundGlowGeneration
        let allowed = withTapStateLock {
            !isCalibrationSessionActive && stateMachine.state.isPooledLocalFocus
                && stateMachine.ledger.poolMode == .pooledOpen
        }
        let packet: KvmEdgeGlowPacket = allowed ? outboundGlow : .hidden
        let current = generation != 0 && generation == peerConnection.activeControlSessionGeneration
        glowSendScheduled = false
        if packet.alpha == 0 || !current {
            timer.cancel()
            glowPulse = nil
            outboundGlow = .hidden
            outboundGlowGeneration = 0
        } else {
            timer.schedule(deadline: .now() + .milliseconds(150))
        }
        guard current else { return }
        glowSendInFlight = true
        lastGlowSend = DispatchTime.now().uptimeNanoseconds
        glowQueue.async { [weak self, peerConnection] in
            peerConnection.sendEdgeGlow(packet, requiringGeneration: generation)
            DispatchQueue.main.async { [weak self] in self?.glowSendInFlight = false }
        }
    }

    private func clearGlowRelay() {
        scheduleGlow(.hidden)
        glowExpiry?.cancel()
        glowExpiry = nil
    }

    private func receiveGlow(_ packet: KvmEdgeGlowPacket, generation: UInt64, received: DispatchTime) {
        let expiration = received + .milliseconds(450)
        guard generation == peerConnection.activeControlSessionGeneration, expiration > .now() else { return }
        let seams: [SoftKvmResolvedSeam]? = withTapStateLock {
            guard received.uptimeNanoseconds >= glowFrameCutoff,
                  !isCalibrationSessionActive, stateMachine.state.isPooledRemoteFocus,
                  stateMachine.ledger.poolMode == .pooledOpen else { return nil }
            return previewSeams
        }
        guard let seams else { return }
        let glow = SoftKvmEdgeGlowState.mirrored(packet, on: seams)
        guard glow.isVisible else {
            if glowExpiry != nil {
                glowExpiry?.cancel()
                glowExpiry = nil
                overlay.applyEdgeGlow(.hidden)
            }
            return
        }
        // Render directly. A reflected packet must never echo to its sender.
        overlay.applyEdgeGlow(glow)
        if glowExpiry == nil {
            let timer = DispatchSource.makeTimerSource(queue: .main)
            timer.setEventHandler { [weak self] in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    self.glowExpiry?.cancel()
                    self.glowExpiry = nil
                    self.overlay.applyEdgeGlow(.hidden, immediateHide: true)
                }
            }
            glowExpiry = timer
            timer.resume()
        }
        glowExpiry?.schedule(deadline: expiration)
    }

    private func resetAndHideEdgeGlow(fromEventTap: Bool, immediateHide: Bool) {
        let expectedGen = withTapStateLock {
            invalidateGlowSample()
            return edgeGlowDispatchGeneration
        }
        if fromEventTap {
            DispatchQueue.main.async { [weak self] in
                guard let self, self.withTapStateLock({ self.edgeGlowDispatchGeneration == expectedGen }) else { return }
                self.presentLocalGlow(.hidden, immediateHide: immediateHide)
            }
        } else {
            presentLocalGlow(.hidden, immediateHide: immediateHide)
        }
    }

    // MARK: - 内部工具方法

    /// 仅在 HID 层级 Tap 下依赖 `CGEventTap` 回调中纯硬件鼠标事件（`eventSourceUnixProcessID == 0`）自带的 `event.flags`
    /// 清洗本地遗漏抬起的修饰键，防止 Session Tap 退化模式下误判，且绝不调用 `CGEventSource.flagsState(.hidSystemState)`。
    nonisolated private func reconcileModifiersFromHardwareMouseEventOffMain(_ event: CGEvent, cursor: CGPoint) {
        guard currentTapLocationLabel == "HID" else { return }
        let hasTrackedMods = (localModifierFlags.rawValue & Self.standardModifierMask) != 0
        guard hasTrackedMods else { return }
        guard event.getIntegerValueField(.eventSourceUnixProcessID) == 0 else { return }
        reconcileModifiersOffMain(against: event.flags, cursor: cursor)
    }

    nonisolated private func reconcileModifiersAfterTapRecoveryOffMain() {
        let sessionFlags = CGEventSource.flagsState(.combinedSessionState)
        let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPointOffMain()
        reconcileModifiersOffMain(against: sessionFlags, cursor: cursor)
        reconcileStaleHeldKeyCodesOffMain()
    }

    nonisolated private func reconcileModifiersOffMain(against referenceFlags: CGEventFlags, cursor _: CGPoint) {
        let prevFlags = localModifierFlags
        let prevHeld = localHeldKeyCodes
        let wasCrossed = stateMachine.state.isCrossedToPeer

        localModifierFlags = HidKeyMap.reconcileModifierFlags(
            currentFlags: localModifierFlags,
            hardwareFlags: referenceFlags,
            heldKeyCodes: &localHeldKeyCodes
        )
        let releasedCodes = prevHeld.subtracting(localHeldKeyCodes)
        var syntheticRemoteUps: [KvmInputEvent] = []
        if !releasedCodes.isEmpty {
            for code in releasedCodes.sorted() {
                keysPassedToLocalOs.remove(code)
                let wasForwarded = forwardedRemoteKeyCodes.remove(code) != nil
                if wasCrossed,
                   wasForwarded,
                   let hidUsage = HidKeyMap.hidUsage(for: code) {
                    syntheticRemoteUps.append(.key(hidUsage: hidUsage, isDown: false, isRepeat: false))
                }
            }
        }

        let changed = (localModifierFlags != prevFlags || localHeldKeyCodes != prevHeld)
        if changed {
            if wasCrossed {
                telemetryTracker.recordModReconcileFix()
            }
            if !syntheticRemoteUps.isEmpty && stateMachine.state.isCrossedToPeer {
                let ts = localMonoToUnifiedUsOffMain(PeerClockSync.monotonicNowUs())
                flushPendingMouseDeltaAndTransmitOffMain(
                    additional: syntheticRemoteUps.map { ($0, ts) },
                    nowMs: currentStateMachineNowMsOffMain(),
                    nowMsDouble: currentUptimeMsDoubleOffMain()
                )
            }
        }
    }

    nonisolated private func flushPendingMouseDeltaAndTransmitOffMain(
        additional: [(event: KvmInputEvent, unifiedTsUs: Int64)],
        nowMs: Int64,
        nowMsDouble: Double? = nil
    ) {
        let effectiveNowDouble = nowMsDouble ?? currentUptimeMsDoubleOffMain()
        let fallbackTs = additional.first?.unifiedTsUs ?? localMonoToUnifiedUsOffMain(PeerClockSync.monotonicNowUs())
        var events: [(event: KvmInputEvent, unifiedTsUs: Int64)] = []
        var flushedMouse = false
        var flushedMouseRawUnscaled = false
        if let pendingMove = mouseCoalescer.flush(atMs: effectiveNowDouble) {
            let moveTs = pendingMouseCoalesceUnifiedTsUs ?? fallbackTs
            pendingMouseCoalesceUnifiedTsUs = nil
            flushedMouseRawUnscaled = pendingMouseIsRawUnscaled ?? false
            pendingMouseIsRawUnscaled = nil
            events.append((.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy), moveTs))
            flushedMouse = true
        }
        if let pendingWheel = wheelCoalescer.flush() {
            let wheelTs = pendingWheelCoalesceUnifiedTsUs ?? fallbackTs
            pendingWheelCoalesceUnifiedTsUs = nil
            events.append((.mouseWheel(
                dx: pendingWheel.wireX,
                dy: pendingWheel.wireY,
                isContinuous: pendingWheel.isContinuous
            ), wheelTs))
        }
        disarmCoalesceTimerOffMain()
        events.append(contentsOf: additional)
        transmitTimedInputEventsOffMain(
            events,
            nowMs: nowMs,
            nowMsDouble: effectiveNowDouble,
            mouseFlushSource: flushedMouse ? .immediate : nil,
            rawUnscaledMouseDelta: flushedMouseRawUnscaled
        )
    }

    nonisolated private func transmitTimedInputEventsOffMain(
        _ timedEvents: [(event: KvmInputEvent, unifiedTsUs: Int64)],
        nowMs: Int64,
        nowMsDouble: Double? = nil,
        mouseFlushSource: KvmMouseFlushSource? = nil,
        rawUnscaledMouseDelta: Bool = false
    ) {
        let rawEvents = timedEvents.map(\.event)
        let timingTrailer: KvmInputTimingTrailer?
        let motionLeaseClaim: Bool
        let senderClockSynced: Bool

        if peerConnection.peerSupportsSymmetricV2 {
            let clockSnap = peerConnection.clockSyncSnapshot
            senderClockSynced = clockSnap.isSynchronized
            let nowMonoUs = PeerClockSync.monotonicNowUs()

            var clampedTsList: [Int64] = []
            clampedTsList.reserveCapacity(timedEvents.count)
            for item in timedEvents {
                if lastOutboundUnifiedTsUs > 0 && item.unifiedTsUs + 1_000_000 < lastOutboundUnifiedTsUs {
                    lastOutboundUnifiedTsUs = item.unifiedTsUs
                }
                let ts = max(lastOutboundUnifiedTsUs, item.unifiedTsUs)
                lastOutboundUnifiedTsUs = ts
                clampedTsList.append(ts)
            }
            let baseTs: Int64
            if let first = clampedTsList.first {
                baseTs = first
            } else {
                let rawNowTs = localMonoToUnifiedUsOffMain(nowMonoUs, clockSnap: clockSnap)
                if lastOutboundUnifiedTsUs > 0 && rawNowTs + 1_000_000 < lastOutboundUnifiedTsUs {
                    lastOutboundUnifiedTsUs = rawNowTs
                }
                let nowTs = max(lastOutboundUnifiedTsUs, rawNowTs)
                lastOutboundUnifiedTsUs = nowTs
                baseTs = nowTs
            }
            let relOffsets: [UInt32] = clampedTsList.map { ts in
                UInt32(clamping: max(0, ts - baseTs))
            }
            let firstSeq = nextOutboundEventSeq
            nextOutboundEventSeq &+= UInt32(rawEvents.count)
            if nextOutboundEventSeq == 0 {
                nextOutboundEventSeq = 1
            }

            let hasMouseEvent = rawEvents.contains {
                $0.kind == .mouseMoveRelative || $0.kind == .mouseButton || $0.kind == .mouseWheel
            }
            let localHoldsLease = (motionLease.activeHolder(atMonoUs: nowMonoUs)?.lowercased() == localHostIdCached.lowercased())
            motionLeaseClaim = hasMouseEvent && localHoldsLease
            let leaseStartTs: Int64 = motionLeaseClaim ? motionLease.leaseStartUnifiedTsUs : 0

            timingTrailer = KvmInputTimingTrailer(
                baseUnifiedTsUs: baseTs,
                leaseStartUnifiedTsUs: leaseStartTs,
                firstSourceSeq: firstSeq,
                relOffsetUs: relOffsets
            )
        } else {
            timingTrailer = nil
            motionLeaseClaim = false
            senderClockSynced = false
        }

        guard let builtBatch = stateMachine.buildOutgoingBatch(
            events: rawEvents,
            swapCmdCtrl: cachedSwapCmdCtrl,
            nowMs: nowMs,
            context: cachedKvmContext,
            timingTrailer: timingTrailer,
            motionLeaseClaim: motionLeaseClaim,
            senderClockSynced: senderClockSynced
        ) else {
            return
        }
        let batch: KvmInputBatch
        if rawUnscaledMouseDelta && rawEvents.contains(where: { $0.kind == .mouseMoveRelative }) {
            var flags = builtBatch.flags
            flags.insert(.rawUnscaledMouseDelta)
            batch = KvmInputBatch(
                sessionId: builtBatch.sessionId,
                flags: flags,
                events: builtBatch.events,
                timingTrailer: builtBatch.timingTrailer
            )
        } else {
            batch = builtBatch
        }

        if let mouseFlushSource {
            telemetryTracker.recordMouseBatchEmit(
                atMs: nowMsDouble ?? currentUptimeMsDoubleOffMain(),
                source: mouseFlushSource
            )
        }
        if batch.flags.contains(.crossingArmedOnRemote) {
            telemetryTracker.recordArmedFrame()
        }
        if !firstFrameSamplesLogged, firstWireMoves.count < 8 {
            let nowNs = DispatchTime.now().uptimeNanoseconds
            let dtMs: Double
            if enterWarpTimestampNs == 0 {
                dtMs = 0
            } else if nowNs >= enterWarpTimestampNs {
                dtMs = Double(nowNs - enterWarpTimestampNs) / 1_000_000.0
            } else {
                dtMs = -Double(enterWarpTimestampNs - nowNs) / 1_000_000.0
            }
            for ev in rawEvents where ev.kind == .mouseMoveRelative {
                if firstWireMoves.count < 8 {
                    firstWireMoves.append((dtMs: dtMs, dx: ev.valX, dy: ev.valY))
                }
            }
        }
        if let encoded = try? KvmInputBatchCodec.encode(batch) {
            enqueueOutboundControlBinaryOffMain(payload: encoded)
        }
    }

    nonisolated private func enqueueOutboundControlBinaryOffMain(payload: Data) {
        let pumpBox = keepalivePumpBox
        let enqueuedNs = DispatchTime.now().uptimeNanoseconds
        keepalivePumpQueue.async {
            pumpBox.sendBinary(msgType: .kvmInputBatch, payload: payload, enqueuedNs: enqueuedNs)
        }
    }

    nonisolated private func enqueueOutboundControlJSONOffMain<T: Encodable>(msgType: PeerMessageType, value: T) {
        guard let jsonData = try? JSONEncoder().encode(value) else { return }
        let pumpBox = keepalivePumpBox
        let enqueuedNs = DispatchTime.now().uptimeNanoseconds
        keepalivePumpQueue.async {
            pumpBox.sendRawJSON(msgType: msgType, jsonData: jsonData, enqueuedNs: enqueuedNs)
        }
    }

    private func enqueueOutboundControlBinary(payload: Data) {
        enqueueOutboundControlBinaryOffMain(payload: payload)
    }

    private func enqueueOutboundControlJSON<T: Encodable>(msgType: PeerMessageType, value: T) {
        enqueueOutboundControlJSONOffMain(msgType: msgType, value: value)
    }

    // MARK: - 轻量跨屏分段遥测快照与周期汇总日志（无隐私键值内容）

    private struct CrossedEntrySnapshot {
        let sessionId: UInt32
        let tapLabel: String
        let parkingPoint: CGPoint
        let modifierMaskRaw: UInt64
        let heldKeysCount: Int
        let toggleActive: Bool
        let armedOnRemote: Bool
        let poolModeLabel: String
        let cursorLocked: Bool
        let pollingTierLabel: String
        let cursorHideBalance: Int
        let crossCursor: CGPoint
        let crossDelta: CGVector
        let exitAnchor: CGPoint?
        let enterPayload: KvmCrossEnterPayload?
        let assocErrRaw: Int32
        let activeSeams: [SoftKvmResolvedSeam]
    }

    private func logCrossedEntrySnapshot(_ snapshot: CrossedEntrySnapshot) {
        let displayInfo = parkingDisplayInfo(for: snapshot.parkingPoint)
        let diagSummary = formatLinkDiagnosticsCompact()
        let lowPower = ProcessInfo.processInfo.isLowPowerModeEnabled
        let hzLabel = displayInfo.refreshRateHz > 0
            ? String(format: "%.0fHz", displayInfo.refreshRateHz)
            : "unknown"
        let msg = String(
            format: "Soft KVM 跨入快照[#%u] tap=%@ parkingDisp=%u(%@) mods=0x%llX heldKeys=%d toggleActive=%@ armedOnRemote=%@ poolMode=%@ cursorLocked=%@ poll=%@ hideBal=%d lowPower=%@ link=[%@]",
            snapshot.sessionId,
            snapshot.tapLabel,
            displayInfo.displayId,
            hzLabel,
            snapshot.modifierMaskRaw,
            snapshot.heldKeysCount,
            snapshot.toggleActive ? "1" : "0",
            snapshot.armedOnRemote ? "1" : "0",
            snapshot.poolModeLabel,
            snapshot.cursorLocked ? "1" : "0",
            snapshot.pollingTierLabel,
            snapshot.cursorHideBalance,
            lowPower ? "1" : "0",
            diagSummary
        )
        AppLogger.shared.info(msg, category: .peer)

        let seams = snapshot.activeSeams
        let matchedSeam: SoftKvmResolvedSeam?
        if let payload = snapshot.enterPayload {
            matchedSeam = seams.first(where: { $0.peerDisplay.displayKey == payload.targetDisplayKey }) ?? seams.first
        } else {
            matchedSeam = seams.first
        }
        let seamDesc: String
        if let s = matchedSeam {
            let l = s.localDisplay
            let p = s.peerDisplay
            let unified = peerLink.unifiedLayout
            let peerId = peerHostId
            let lPos = unified?.displays.first(where: { $0.hostId == peerLink.localHostId && $0.displayKey == l.displayKey })
            let pPos = unified?.displays.first(where: { $0.hostId == peerId && $0.displayKey == p.displayKey })
            let lPosStr = lPos.map { String(format: "(%.1f,%.1f %.1fx%.1f)", $0.xMm, $0.yMm, $0.widthMm, $0.heightMm) } ?? "nil"
            let pPosStr = pPos.map { String(format: "(%.1f,%.1f %.1fx%.1f)", $0.xMm, $0.yMm, $0.widthMm, $0.heightMm) } ?? "nil"
            seamDesc = String(
                format: "edge=%@ offMm=%.1f seamPt=(%.1f..%.1f) local=(%.0f,%.0f %.0fx%.0f mm=%.1fx%.1f u=%@) peer=(%.0f,%.0f %.0fx%.0f mm=%.1fx%.1f u=%@)",
                s.localEdge.rawValue,
                s.offsetMm,
                s.localSeamStartPt, s.localSeamEndPt,
                l.boundsX, l.boundsY, l.boundsW, l.boundsH, l.orientedWidthMm, l.orientedHeightMm, lPosStr,
                p.boundsX, p.boundsY, p.boundsW, p.boundsH, p.orientedWidthMm, p.orientedHeightMm, pPosStr
            )
        } else {
            seamDesc = "none"
        }
        let anchorStr = snapshot.exitAnchor.map { String(format: "(%.1f,%.1f)", $0.x, $0.y) } ?? "nil"
        let entryStr = snapshot.enterPayload.map { String(format: "%@:(%.1f,%.1f)", $0.targetDisplayKey, $0.entryX, $0.entryY) } ?? "nil"
        let coordMsg = String(
            format: "Soft KVM 跨入坐标[#%u] cross=(%.1f,%.1f) d=(%.0f,%.0f) anchor=%@ -> entry=%@ park=(%.1f,%.1f) assocErr=%d seam=[%@]",
            snapshot.sessionId,
            snapshot.crossCursor.x, snapshot.crossCursor.y,
            snapshot.crossDelta.dx, snapshot.crossDelta.dy,
            anchorStr,
            entryStr,
            snapshot.parkingPoint.x, snapshot.parkingPoint.y,
            snapshot.assocErrRaw,
            seamDesc
        )
        AppLogger.shared.info(coordMsg, category: .peer)
    }

    private func formatFirstFramesSummary(
        sessionId: UInt32,
        rawFrames: [CrossedFirstFrameSample],
        wireMoves: [(dtMs: Double, dx: Int32, dy: Int32)]
    ) -> String {
        let rawDesc = rawFrames.enumerated().map { idx, f in
            String(format: "#%d(dt=%+.1fms d=(%d,%d) loc=(%.0f,%.0f))", idx + 1, f.dtFromWarpMs, f.dx, f.dy, f.loc.x, f.loc.y)
        }.joined(separator: " ")
        let wireDesc = wireMoves.enumerated().map { idx, w in
            String(format: "w%d(dt=%+.1fms d=(%d,%d))", idx + 1, w.dtMs, w.dx, w.dy)
        }.joined(separator: " ")
        let droppedSuffix = droppedPostWarpFrameCount > 0 ? " droppedWarp=\(droppedPostWarpFrameCount)" : ""
        return "Soft KVM 跨入首帧[#\(sessionId)] raw=[\(rawDesc)] wire=[\(wireDesc)]\(droppedSuffix)"
    }

    private func emitPeriodicTelemetryIfDue() {
        let activeSid: UInt32? = withTapStateLock {
            if case .crossedToPeer(let sid) = stateMachine.state { return sid }
            return nil
        }
        guard let sessionId = activeSid, telemetrySessionId == sessionId else {
            return
        }
        let nowUptime = ProcessInfo.processInfo.systemUptime
        let windowSec = nowUptime - telemetryWindowStartUptime
        guard windowSec >= 2.0 else { return }

        let drained = keepalivePumpBox.drainSendTelemetry()
        let summaryToLog: String? = withTapStateLock {
            telemetryTracker.mergeSendTelemetry(queueWait: drained.queueWait, sendCall: drained.sendCall)
            let summary: String?
            if telemetryTracker.window.hasActivityOrAnomaly {
                let pollTag = formatPollingTelemetrySuffix()
                summary = telemetryTracker.formatWindowSummary(sessionId: sessionId, windowSec: windowSec) + " " + pollTag
            } else {
                summary = nil
            }
            telemetryTracker.rotateWindow()
            return summary
        }
        if let summaryToLog {
            AppLogger.shared.info(summaryToLog, category: .peer)
        }
        telemetryWindowStartUptime = nowUptime
    }

    private func finalizeCrossedTelemetry(exitingSessionId: UInt32?) -> [String] {
        guard let sessionId = telemetrySessionId ?? exitingSessionId else {
            withTapStateLock { telemetryTracker.reset() }
            lastFastHeartbeatTickUptimeNs = nil
            keepalivePumpBox.resetSendTelemetry()
            return []
        }
        let nowUptime = ProcessInfo.processInfo.systemUptime
        let totalSec = max(0.0, nowUptime - telemetrySessionStartUptime)
        let windowSec = max(0.0, nowUptime - telemetryWindowStartUptime)

        let drained = keepalivePumpBox.drainSendTelemetry()
        var lines: [String] = withTapStateLock {
            telemetryTracker.mergeSendTelemetry(queueWait: drained.queueWait, sendCall: drained.sendCall)
            let pollTag = formatPollingTelemetrySuffix()
            var out: [String] = []
            if totalSec > 2.0 && windowSec >= 0.1 && telemetryTracker.window.hasActivityOrAnomaly {
                out.append(telemetryTracker.formatWindowSummary(sessionId: sessionId, windowSec: windowSec) + " " + pollTag)
            }
            out.append(telemetryTracker.formatSessionSummary(sessionId: sessionId, totalSec: totalSec) + " " + pollTag)
            telemetryTracker.reset()
            return out
        }
        if let gpuiPerfLine = onBuildGpuiPerfSessionDeltaLine?(), !gpuiPerfLine.isEmpty {
            lines.append(gpuiPerfLine)
        }

        lastFastHeartbeatTickUptimeNs = nil
        telemetrySessionId = nil
        return lines
    }

    private func formatPollingTelemetrySuffix() -> String {
        withTapStateLock {
            let active = pollingController.activeTier.rawValue
            let reason = pollingController.lastTransitionReason
            if let pending = pollingController.pendingTier {
                return "poll=\(active)(\(reason),pending=\(pending.rawValue))"
            }
            return "poll=\(active)(\(reason))"
        }
    }

    private func parkingDisplayInfo(for point: CGPoint) -> (displayId: CGDirectDisplayID, refreshRateHz: Double) {
        if cachedActiveDisplayInfos.isEmpty {
            refreshCachedDisplayRects()
        }
        if let matched = cachedActiveDisplayInfos.first(where: { $0.rect.contains(point) }) {
            return (matched.displayId, matched.refreshRateHz)
        }
        let clamped = clampToActiveLocalDisplays(point)
        if let matched = cachedActiveDisplayInfos.first(where: { $0.rect.contains(clamped) }) {
            return (matched.displayId, matched.refreshRateHz)
        }
        if let first = cachedActiveDisplayInfos.first {
            return (first.displayId, first.refreshRateHz)
        }
        return (CGMainDisplayID(), 0.0)
    }

    private func formatLinkDiagnosticsCompact() -> String {
        let diag = peerLink.linkDiagnostics
        let iface = diag.activeInterfaceName ?? "-"
        let transportPart: String
        if let wifi = diag.wifi, diag.transport == .wifi {
            let ch = wifi.channelNumber.map(String.init) ?? "-"
            transportPart = "wifi(\(iface),ch=\(ch))"
        } else {
            transportPart = "\(diag.transport.rawValue)(\(iface))"
        }
        let ipPart = diag.remoteIP ?? "-"
        let awdlPart = diag.wifi.map { $0.awdlUpAndRunning ? "up" : "down" } ?? "n/a"
        return "transport=\(transportPart) ip=\(ipPart) rtt=\(diag.rttSummary) awdl=\(awdlPart)"
    }

    private func buildContext(refreshSecureEventInput: Bool = false) -> SoftKvmContext {
        let localTopo = peerLink.localTopology
        let peerTopo = peerLink.peerTopology
        let localActiveKeys = Set((localTopo?.displays ?? []).filter(\.isActive).map(\.displayKey))
        let leases = smartMonitorPortLeasesProvider()
        let portHostEval = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: Config.hostId,
            smartMonitorPortLeases: leases,
            localActiveDisplayKeys: localActiveKeys,
            peerTopology: peerTopo,
            localTopology: localTopo
        )
        let peerName = peerTopo?.hostName ?? peerLink.pairedPeer?.peerHostName ?? "对端设备"
        if refreshSecureEventInput {
            probeSecureEventInputBoundaryAsync(minIntervalSec: 0.25)
        }

        return SoftKvmContext(
            isEnabled: effectiveEnabled,
            isPeerConnected: peerLink.isConnected,
            localHostId: peerLink.localHostId,
            peerHostName: peerName,
            localTopology: localTopo,
            peerTopology: peerTopo,
            sharedLayout: nil,
            unifiedLayout: peerLink.unifiedLayout,
            swapCmdCtrl: swapCmdCtrl,
            portHostAllSharedDisplaysOnLocal: portHostEval.allSharedOnLocal,
            peerIndependentActiveDisplayCount: portHostEval.peerIndependentActiveCount,
            isCalibrationFreeCrossActive: stateMachine.isCalibrationFreeCrossActive || (isCalibrationSessionActive && calibrationIsDriver),
            isCalibrationSessionActive: isCalibrationSessionActive || stateMachine.isCalibrationFreeCrossActive,
            isScreenLockedOrSessionInactive: isScreenLockedOrSessionInactive,
            isSecureEventInputEnabled: lastSecureEventInputEnabled,
            localOs: "macos",
            peerOs: peerTopo?.os ?? peerLink.pairedPeer?.peerOs
        )
    }

    private func recordSecureDesktopUacBounceNotice(source: String) {
        let message = Self.windowsSecureDesktopUacNotice
        lastStatusNotice = message
        statusNoticeClearWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if self.lastStatusNotice == message {
                    self.lastStatusNotice = nil
                }
            }
        }
        statusNoticeClearWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 6.0, execute: work)
        AppLogger.shared.warning("\(message) [source=\(source)]", category: .peer)
    }

    private func decodeMouseButtonEvent(type: CGEventType, event: CGEvent) -> (KvmMouseButton?, Bool) {
        switch type {
        case .leftMouseDown: return (.left, true)
        case .leftMouseUp: return (.left, false)
        case .rightMouseDown: return (.right, true)
        case .rightMouseUp: return (.right, false)
        case .otherMouseDown:
            return (KvmMouseButton.fromCGButtonNumber(event.getIntegerValueField(.mouseEventButtonNumber)), true)
        case .otherMouseUp:
            return (KvmMouseButton.fromCGButtonNumber(event.getIntegerValueField(.mouseEventButtonNumber)), false)
        default:
            return (nil, false)
        }
    }

    private func activeLocalDisplayRects() -> [CGRect] {
        if !cachedActiveDisplayRects.isEmpty {
            return cachedActiveDisplayRects
        }
        refreshCachedDisplayRects()
        return cachedActiveDisplayRects
    }

    private func clampToActiveLocalDisplays(_ point: CGPoint) -> CGPoint {
        let rects = activeLocalDisplayRects()
        guard !rects.isEmpty else {
            return point
        }
        if rects.contains(where: { $0.contains(point) }) {
            return point
        }
        // 找到距离最近的一块活跃屏并钳位到其边界内
        var bestPoint = point
        var bestDistSq = CGFloat.greatestFiniteMagnitude
        for r in rects {
            let cx = min(max(point.x, r.minX), max(r.minX, r.maxX - 1))
            let cy = min(max(point.y, r.minY), max(r.minY, r.maxY - 1))
            let dx = point.x - cx
            let dy = point.y - cy
            let dSq = dx * dx + dy * dy
            if dSq < bestDistSq {
                bestDistSq = dSq
                bestPoint = CGPoint(x: cx, y: cy)
            }
        }
        return bestPoint
    }

    private func displayRectContaining(_ point: CGPoint) -> CGRect {
        let rects = activeLocalDisplayRects()
        if let matched = rects.first(where: { $0.contains(point) }) {
            return matched
        }
        let clamped = clampToActiveLocalDisplays(point)
        if let matched = rects.first(where: { $0.contains(clamped) }) {
            return matched
        }
        if let first = rects.first {
            return first
        }
        return CGDisplayBounds(CGMainDisplayID())
    }

    private func resolveSafeMenuBarParkingPoint(
        dragOriginPoint: CGPoint?,
        fallbackPoint: CGPoint?,
        fromEventTap: Bool = false
    ) -> CGPoint {
        if cachedSafeMenuBarCandidates.isEmpty && !fromEventTap {
            refreshCachedDisplayRects()
        }
        guard !cachedSafeMenuBarCandidates.isEmpty else {
            let fallbackRect = displayRectContaining(dragOriginPoint ?? fallbackPoint ?? capturedAnchorCenter)
            return DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: fallbackRect)
        }
        return DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: dragOriginPoint,
            fallbackPoint: fallbackPoint,
            screensHaveSeparateSpaces: cachedScreensHaveSeparateSpaces,
            candidates: cachedSafeMenuBarCandidates
        )
    }

    private func resolveSourceDragAppIdentity(
        at originPoint: CGPoint,
        fromEventTap: Bool = false
    ) -> SourceDragAppIdentity? {
        if fromEventTap {
            return cachedFrontmostAppIdentity
        }
        return Self.lookupWindowOwnerIdentity(at: originPoint) ?? cachedFrontmostAppIdentity
    }

    private nonisolated static func lookupWindowOwnerIdentity(at originPoint: CGPoint) -> SourceDragAppIdentity? {
        guard let windowList = CGWindowListCopyWindowInfo([.optionOnScreenOnly], kCGNullWindowID) as? [[String: Any]] else {
            return nil
        }
        let myPid = ProcessInfo.processInfo.processIdentifier
        let maxNormalLayer = Int(CGWindowLevelForKey(.floatingWindow))
        for info in windowList {
            let ownerPid = (info[kCGWindowOwnerPID as String] as? NSNumber)?.int32Value ?? 0
            guard ownerPid > 0, ownerPid != myPid else { continue }
            let alpha = (info[kCGWindowAlpha as String] as? NSNumber)?.doubleValue ?? 1.0
            guard alpha > 0.01 else { continue }
            let layer = (info[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            guard layer <= maxNormalLayer else { continue }
            guard let boundsDict = info[kCGWindowBounds as String] as? NSDictionary,
                  let rect = CGRect(dictionaryRepresentation: boundsDict),
                  rect.contains(originPoint) else {
                continue
            }
            let bundleId = NSRunningApplication(processIdentifier: ownerPid)?.bundleIdentifier
            return SourceDragAppIdentity(pid: ownerPid, bundleId: bundleId)
        }
        return nil
    }

    private func centerOfDisplayContaining(_ point: CGPoint) -> CGPoint {
        let rects = activeLocalDisplayRects()
        guard !rects.isEmpty else {
            return point
        }
        if let matched = rects.first(where: { $0.contains(point) }) {
            return CGPoint(x: matched.midX.rounded(), y: matched.midY.rounded())
        }
        if let first = rects.first {
            return CGPoint(x: first.midX.rounded(), y: first.midY.rounded())
        }
        return point
    }

    private func currentCursorCGPoint() -> CGPoint {
        CGEvent(source: nil)?.location ?? lastLocalCursorPoint
    }

    private func currentUptimeMs() -> Int64 {
        Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
    }

    private func currentUptimeMsDouble() -> Double {
        ProcessInfo.processInfo.systemUptime * 1000.0
    }

    private nonisolated static func queryNaturalScrollingSetting() -> Bool {
        if let val = UserDefaults.standard.object(forKey: "com.apple.swipescrolldirection") as? Bool {
            return val
        }
        return true
    }
}

// MARK: - SkyLight / CGS 后台光标控制桥接（允许 LSUIElement 后台进程无焦点隐藏并解耦硬件光标，且清零 Warp 250ms 输入抑制窗口）

private enum MacBackgroundCursorBridge {
    private typealias DefaultConnectionFn = @convention(c) () -> UInt32
    private typealias SetConnectionPropertyFn = @convention(c) (UInt32, UInt32, CFString, CFTypeRef) -> Int32
    private typealias SetSuppressionIntervalFn = @convention(c) (Double) -> Int32

    private struct ResolvedSymbols: @unchecked Sendable {
        let defaultConnection: DefaultConnectionFn?
        let setConnectionProperty: SetConnectionPropertyFn?
        let setSuppressionInterval: SetSuppressionIntervalFn?
    }

    private static let symbols: ResolvedSymbols = {
        let paths = [
            "/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices",
            "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
        ]
        var handle: UnsafeMutableRawPointer?
        for path in paths {
            if let opened = dlopen(path, RTLD_LAZY) {
                handle = opened
                break
            }
        }
        guard let handle else {
            return ResolvedSymbols(defaultConnection: nil, setConnectionProperty: nil, setSuppressionInterval: nil)
        }
        let connPtr = dlsym(handle, "_CGSDefaultConnection") ?? dlsym(handle, "CGSMainConnectionID")
        let setPtr = dlsym(handle, "CGSSetConnectionProperty") ?? dlsym(handle, "SLSSetConnectionProperty")
        let suppPtr = dlsym(handle, "CGSetLocalEventsSuppressionInterval")
        return ResolvedSymbols(
            defaultConnection: connPtr.map { unsafeBitCast($0, to: DefaultConnectionFn.self) },
            setConnectionProperty: setPtr.map { unsafeBitCast($0, to: SetConnectionPropertyFn.self) },
            setSuppressionInterval: suppPtr.map { unsafeBitCast($0, to: SetSuppressionIntervalFn.self) }
        )
    }()

    static func enableBackgroundCursorControl() {
        if let connFn = symbols.defaultConnection,
           let setFn = symbols.setConnectionProperty {
            let cid = connFn()
            if cid != 0 {
                _ = setFn(cid, cid, "SetsCursorInBackground" as CFString, kCFBooleanTrue)
            }
        }
        clearLocalEventSuppressionInterval()
    }

    static func clearLocalEventSuppressionInterval() {
        if let suppFn = symbols.setSuppressionInterval {
            _ = suppFn(0.0)
        }
    }
}

enum KvmShortcutRules {
    static func cgEventFlags(from flags: NSEvent.ModifierFlags) -> CGEventFlags {
        let relevant = flags.intersection(.deviceIndependentFlagsMask)
        var out: CGEventFlags = []
        if relevant.contains(.control) { out.insert(.maskControl) }
        if relevant.contains(.option) { out.insert(.maskAlternate) }
        if relevant.contains(.shift) { out.insert(.maskShift) }
        if relevant.contains(.command) { out.insert(.maskCommand) }
        return out
    }

    static func detectConflict(for candidate: SoftKvmToggleHotkeyConfig) -> String? {
        let mods = CGEventFlags(rawValue: candidate.modifierFlagsRaw)
        let onlyCmd = (mods == .maskCommand)
        let reservedCmdKeyCodes: Set<UInt16> = [
            UInt16(kVK_ANSI_Q),
            UInt16(kVK_ANSI_W),
            UInt16(kVK_ANSI_H),
            UInt16(kVK_ANSI_M),
            UInt16(kVK_Tab),
            UInt16(kVK_Space),
        ]
        if onlyCmd && reservedCmdKeyCodes.contains(candidate.keyCode) {
            return "与系统常用快捷键 \(candidate.displayString) 冲突，请更换组合"
        }

        let carbonMods = carbonModifiers(from: mods)
        let inputBindings = InputHotkeyStore().allBindings()
        for (source, binding) in inputBindings {
            if binding.keyCode == UInt32(candidate.keyCode) && binding.carbonModifiers == carbonMods {
                return "与切源快捷键（\(source.displayName)）冲突，请更换组合"
            }
        }
        return nil
    }

    static func carbonModifiers(from flags: CGEventFlags) -> UInt32 {
        var mask: UInt32 = 0
        if flags.contains(.maskControl) { mask |= HotkeyBinding.controlMask }
        if flags.contains(.maskAlternate) { mask |= HotkeyBinding.optionMask }
        if flags.contains(.maskShift) { mask |= HotkeyBinding.shiftMask }
        if flags.contains(.maskCommand) { mask |= HotkeyBinding.commandMask }
        return mask
    }
}
