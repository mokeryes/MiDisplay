import AppKit
import ApplicationServices
import Carbon.HIToolbox
import Combine
import CoreGraphics
import Foundation

// MARK: - macOS Toggle 模式 Soft KVM 主控器（CGEventTap 全态快捷键拦截 + 三档自适应回报率 + 窄带近边辉光 + 120Hz 拖拽随行徽标）

@MainActor
final class SoftKvmController: ObservableObject {
    @Published var isEnabled: Bool {
        didSet {
            guard isEnabled != oldValue else { return }
            Config.softKvmEnabled = isEnabled
            if !isEnabled {
                emergencyReleaseAndReset(reason: "user_disabled")
            }
            reconcileEventTap()
            AppLogger.shared.info("跨屏键鼠共享 (Soft KVM) 已\(isEnabled ? "开启" : "关闭")", category: .peer)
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
            syncOutboundKeepaliveBox()
        }
    }

    @Published var switchFocusFollow: Bool {
        didSet {
            guard switchFocusFollow != oldValue else { return }
            Config.softKvmSwitchFocusFollow = switchFocusFollow
        }
    }

    @Published var role: SoftKvmRole
    private var controllerHostId: String
    private var roleUpdatedAtMs: Int64
    private var wasPeerConnected: Bool = false

    @Published private(set) var currentState: SoftKvmState = .locked
    @Published private(set) var isCrossingActive: Bool = false
    @Published private(set) var isCursorLockedOnPeer: Bool = false
    @Published private(set) var effectiveMousePollingHz: Int = KvmPollingRateTier.wifi250Hz.nominalHz
    @Published private(set) var isAccessibilityTrusted: Bool = AXIsProcessTrusted()
    @Published private(set) var isTapActive: Bool = false
    @Published private(set) var lastStatusNotice: String?

    var lockedPeerDisplayName: String {
        peerLink.peerTopology?.hostName ?? peerLink.pairedPeer?.peerHostName ?? "对端设备"
    }

    static let windowsSecureDesktopUacNotice = "Windows 正在等待 UAC 授权或处于锁屏，键鼠控制权已自动收回"
    private var statusNoticeClearWorkItem: DispatchWorkItem?

    /// 设置页正在录制自定义跨屏快捷键时置 true，暂停本控制器拦截避免互相冲突
    var isRecordingCustomTrigger: Bool = false {
        didSet {
            if isRecordingCustomTrigger && (currentState != .locked || hasActiveSessionOrReverseDragState) {
                emergencyReleaseAndReset(reason: "recording_shortcut")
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

    private var isCalibrationSessionActive: Bool = false
    private var calibrationRoleOverride: SoftKvmRole?
    private var calibrationDonePillMouseDownActive: Bool = false
    private var calibrationEscInterceptor = KvmCalibrationEscInterceptor()
    private var calibrationEscPendingUpFallbackWorkItem: DispatchWorkItem?
    private var calibrationDragCursorHidden: Bool = false

    private var effectiveRole: SoftKvmRole { calibrationRoleOverride ?? role }
    private var effectiveEnabled: Bool { isEnabled || isCalibrationSessionActive }
    private var lastOutboundCrossingEpochMs: Int64 = 0
    private var hasActiveSessionOrReverseDragState: Bool {
        stateMachine.state != .locked
            || stateMachine.isCrossingToggleActive
            || stateMachine.isRemoteCrossingActive
            || stateMachine.lastCrossingSyncEpochMs > 0
            || suspendedReverseSourceDragSM.isSuspended
            || reverseInboundDragSM.isActive
            || reverseInboundDragSM.hasPendingSession
    }
    var liveStateMachineState: SoftKvmState { stateMachine.state }
    var currentInjectedCursorPos: CGPoint { injectedCursorPos }
    var currentDropTargetCGPoint: CGPoint {
        if stateMachine.state.isControlledByPeer {
            return injectedCursorPos
        }
        return lastLocalCursorPoint != .zero ? lastLocalCursorPoint : currentCursorCGPoint()
    }

    private unowned let peerLink: PeerLinkController
    private let overlay = CursorPortalOverlayController()
    private let dragMonitor = MacDragSessionMonitor()
    private var deferredDragSM = DeferredSourceDragStateMachine()
    private var reverseInboundDragSM = ReverseInboundDragStateMachine()
    private var lastCrossLeaveSessionId: UInt32 = 0
    private var lastCrossLeaveAtMs: Int64 = 0
    private var suspendedReverseSourceDragSM = SuspendedReverseSourceDragStateMachine()
    private var suspendedReverseDragParkPoint: CGPoint?
    private var lastSuspendedReverseDragCandidate: LocalDragCandidateIndex?
    private var resumedReverseSourceCandidate: LocalDragCandidateIndex?
    private var controlledDragStartPoint: CGPoint?
    private var controlledDragThresholdMet: Bool = false
    private var controlledDragGestureId: UInt64 = 0
    private var sourceDragCancelGeneration: UInt64 = 0
    private var preserveLocalDragOnNextRestore: Bool = false
    private var stateMachine = SoftKvmStateMachine()
    private var pollingController = KvmAdaptivePollingRateController()
    private var remoteAuthoritativePollingHz: Int?
    private var lastBroadcastControllerPollingHz: Int = 0
    private var mouseCoalescer = KvmMouseDeltaCoalescer(windowMs: SoftKvmWireConstants.mouseCoalesceWindowMs)
    private var wheelCoalescer = KvmWheelDeltaCoalescer(windowMs: SoftKvmWireConstants.wheelCoalesceWindowMs)
    private var wheelAccumulator = KvmScrollWheelAccumulator()

    // 窄带近边辉光缓存与量化去重状态（步长 0.02，杜绝高频无谓重绘）
    private var cachedActiveSeams: [SoftKvmResolvedSeam] = []
    private var lastDispatchedGlowVisible: Bool = false
    private var lastDispatchedGlowSeamId: String? = nil
    private var lastDispatchedGlowAlphaBucket: Int = -1
    private var edgeGlowDispatchGeneration: UInt64 = 0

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
        case controllerFull
        case controlledEscapeOnly
    }

    private var eventTap: CFMachPort?
    private var runLoopSource: CFRunLoopSource?
    private var currentTapMode: TapMode = .none
    private var currentTapLocationLabel: String = "none"
    private var coalesceTimer: DispatchSourceTimer?
    private var coalesceTimerDeadlineMs: Double?
    private var heartbeatTimer: DispatchSourceTimer?
    private var backgroundKeepaliveTimer: DispatchSourceTimer?
    private let keepalivePumpQueue = DispatchQueue(label: "com.midisplay.softkvm.keepalive", qos: .userInteractive)
    private let keepalivePumpBox: OutboundKeepalivePumpBox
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
    private var lastObservedState: SoftKvmState = .locked
    private var overlayApplyGeneration: UInt64 = 0
    private var cachedActiveDisplayRects: [CGRect] = []
    private var lastParkingPoint: CGPoint = .zero

    // 跨屏会话轻量分段遥测状态（仅计数与延迟分布，严禁记录任何按键字符/键码）
    private struct CrossedFirstFrameSample {
        let dtFromWarpMs: Double
        let dx: Int32
        let dy: Int32
        let loc: CGPoint
    }

    private var telemetryTracker = KvmSessionTelemetryTracker()
    private var telemetrySessionId: UInt32?
    private var telemetrySessionStartUptime: TimeInterval = 0
    private var telemetryWindowStartUptime: TimeInterval = 0
    private var enterWarpTimestampNs: UInt64 = 0
    private var lastAssociateErrorRaw: Int32 = 0
    private var pendingCrossOriginCursor: CGPoint?
    private var pendingCrossOriginDelta: CGVector = .zero
    private var firstFrameSamplesSessionId: UInt32?
    private var firstFrameSamples: [CrossedFirstFrameSample] = []
    private var firstWireMoves: [(dtMs: Double, dx: Int32, dy: Int32)] = []
    private var firstFrameSamplesLogged: Bool = false
    private var postWarpDeltaFilter = KvmPostWarpDeltaFilter()
    private var lastObservedCrossedCursorLocation: CGPoint?
    private var nonDragDriftReassertCount: Int = 0
    private var droppedPostWarpFrameCount: Int = 0

    // 本地物理输入追踪（Toggle 快捷键主键吞并 + 防粘键记账）
    private var localModifierFlags: CGEventFlags = []
    private var localHeldKeyCodes: Set<UInt16> = []
    private var localHeldMouseButtons: Set<KvmMouseButton> = []
    /// 在本地态未消费（已放行给 macOS 内核）的按键集合；跨屏后收到其抬起事件时必须放行，防止 macOS 粘键
    private var keysPassedToLocalOs: Set<UInt16> = []
    /// 命中 Toggle 跨屏快捷键的主键集合；吞掉其 keyDown/repeat 与随后匹配的 keyUp，严禁透传给被控端或本机应用
    private var suppressedToggleKeyCodes: Set<UInt16> = []
    /// 当前 `CrossedToPeer` 会话内实际已向对端发送过 `keyDown` 的键码集合（用于精确补发 `keyUp` 防粘键）
    private var forwardedRemoteKeyCodes: Set<UInt16> = []
    private var lastLocalCursorPoint: CGPoint = .zero
    /// 最近一次从跨屏态恢复并 `CGWarpMouseCursorPosition` 时的 Mach 单调纳秒时间戳，用于丢弃 Warp 前停泊点旧管道帧
    private var returnWarpTimestampNs: UInt64 = 0

    // 本地左键记账与纯内存 O(1) 拖拽手势跟踪（<5µs，100% 透传，服务方案 #2/#4 拖拽阻尼与 Wave 3 跨机拖文件）
    private var mouseLeftPassedToLocalOs: Bool = false
    private var localDragStartPoint: CGPoint?
    private var localDragThresholdMet: Bool = false
    private var activeDragGestureId: UInt64 = 0

    private static let standardModifierMask: UInt64 =
        CGEventFlags.maskControl.rawValue
        | CGEventFlags.maskAlternate.rawValue
        | CGEventFlags.maskShift.rawValue
        | CGEventFlags.maskCommand.rawValue

    // 本机光标捕获安全状态（退出/断连/休眠/锁屏/3×Esc 时无条件恢复）
    private var isMouseDissociated: Bool = false
    private var cursorHideBalanceCount: Int = 0
    private var capturedAnchorCenter: CGPoint = CGPoint(x: 640, y: 360)
    private var lastSlowTapWarnUptime: TimeInterval = 0
    private var cursorDriftGuard = KvmCursorDriftGuard()
    private var lastCursorDriftLogUptime: TimeInterval = 0

    // 受控态（ControlledByPeer）注入状态与零抑制 Warp 事件源
    private let injectedEventSource: CGEventSource? = CGEventSource(stateID: .privateState)
    private let combinedSessionEventSource: CGEventSource? = CGEventSource(stateID: .combinedSessionState)
    private let hidSystemEventSource: CGEventSource? = CGEventSource(stateID: .hidSystemState)
    private var cachedNaturalScrolling: Bool = SoftKvmController.queryNaturalScrollingSetting()
    private var lastNaturalScrollingRefreshMs: Int64 = 0
    private var defaultsObserver: NSObjectProtocol?
    private var injectedCursorPos: CGPoint = CGPoint(x: 640, y: 360)
    private var heldRemoteHidModifiers: Set<UInt16> = []
    private var heldRemoteMouseButtons: Set<KvmMouseButton> = []
    private var remoteCapsLockOn: Bool = false
    private var lastRemoteClickTimeMs: Int64 = 0
    private var lastRemoteClickPos: CGPoint = .zero
    private var lastRemoteClickButton: KvmMouseButton?
    private var remoteClickCount: Int64 = 0

    init(peerLink: PeerLinkController) {
        self.peerLink = peerLink
        self.keepalivePumpBox = OutboundKeepalivePumpBox(connection: peerLink.connection)
        self.isEnabled = Config.softKvmEnabled
        self.toggleHotkey = Config.softKvmToggleHotkey
        self.swapCmdCtrl = true
        self.switchFocusFollow = Config.softKvmSwitchFocusFollow
        self.role = Config.softKvmRole
        self.controllerHostId = Config.softKvmControllerHostId
        self.roleUpdatedAtMs = Config.softKvmRoleUpdatedAtMs
        self.isAccessibilityTrusted = AXIsProcessTrusted()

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
                self?.cachedNaturalScrolling = Self.queryNaturalScrollingSetting()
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
        refreshCachedDisplayRects()
        reconcileEventTap()
        startPermissionRefreshTimer()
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
                let safePark = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(
                    for: self.displayRectContaining(self.capturedAnchorCenter)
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
            if self.stateMachine.state.isControlledByPeer {
                pt = self.injectedCursorPos
            } else {
                pt = self.lastLocalCursorPoint != .zero ? self.lastLocalCursorPoint : self.currentCursorCGPoint()
            }
            self.overlay.setLocalDragOverlay(overlayState, cursorCGPoint: pt)
        }
    }

    /// 供 `ClipboardSyncController` 收到 `0x2B DragSessionSync` 时驱动目标端拖拽浮标显隐。
    func setInboundRemoteDragOverlay(_ state: CursorPortalOverlayController.DragOverlayState) {
        guard !isCalibrationSessionActive else {
            overlay.clearRemoteDragOverlay()
            return
        }
        let pt = currentDropTargetCGPoint
        switch state {
        case .fileDrag(let iconKind, let itemCount):
            overlay.showRemoteDragOverlay(iconKind: iconKind, itemCount: itemCount, cursorCGPoint: pt)
        case .none, .unsupportedPromise:
            overlay.clearRemoteDragOverlay(cursorCGPoint: pt)
        }
    }

    /// 供 `ClipboardSyncController` 路由反向跨设备拖拽入站与控制动作（`enter` / `cancel` / `resume_source` / `commit_source_cancel`）。
    func handleIncomingReverseDragSync(_ payload: DragSessionSyncPayload) {
        guard !isCalibrationSessionActive else { return }
        let nowMs = currentUptimeMs()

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
            } else if effectiveRole == .controller,
                      (stateMachine.state == .armedLocal || stateMachine.state == .locked) {
                // 容错兜底：若 0x2B(enter) 晚于 0x31 到达且在 500ms 窗口内，按当前快捷键与左键状态激活或回发取消
                let effects = reverseInboundDragSM.activateLateIfEligible(
                    payload,
                    recentLeftSessionId: lastCrossLeaveSessionId,
                    recentCrossLeaveAtMs: lastCrossLeaveAtMs,
                    nowMs: nowMs,
                    triggerStillHeld: stateMachine.state == .armedLocal && stateMachine.isLocalCrossingChannelOpen,
                    physicalLeftDown: localHeldMouseButtons.contains(.left),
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
        cursorReassertWorkItem?.cancel()
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        statusNoticeClearWorkItem?.cancel()
        if let obs = defaultsObserver {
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

    /// 供菜单栏/界面主动切换 Toggle 跨屏模式（支持开启、关闭、光标锁定被控端与解锁）。
    func toggleCrossingModeFromUI() {
        guard !isCalibrationSessionActive, !isRecordingCustomTrigger else { return }
        let nowMs = currentUptimeMs()
        let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPoint()
        executeToggleCrossingMode(cursor: cursor, nowMs: nowMs, fromEventTap: false)
    }

    /// 供菜单栏「收回光标至主控端」显式收回被控端光标并关闭跨屏通道。
    func reclaimCursorFromUI() {
        guard !isCalibrationSessionActive else { return }
        let nowMs = currentUptimeMs()
        abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
        abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
        abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
        let effects = stateMachine.performEmergencyReclaim(nowMs: nowMs, reason: "manual_reclaim")
        applyEffects(effects, fromEventTap: false)
    }

    /// 供 `AppState` 的 `LocalSeamWarpEngine` 查询：在 `.armedLocal` 下仅当光标命中跨机共享边时返回 `true` 让位，
    /// 其余本机双屏接缝保持正常重映射。
    func isCursorHittingCrossDeviceSeam(_ cursor: CGPoint) -> Bool {
        guard stateMachine.state == .armedLocal || isCalibrationSessionActive else {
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

    /// 执行 Toggle 跨屏模式切换，并在 `.crossedToPeer` 态下强制执行防远端卡键护栏（立即补发 `0x33 KvmKeyUpSweep`）。
    private func executeToggleCrossingMode(cursor: CGPoint, nowMs: Int64, fromEventTap: Bool) {
        let wasCrossedSessionId = stateMachine.state.activeSessionId
        let wasCrossed = stateMachine.state.isCrossedToPeer
        let wasChannelOpen = stateMachine.isLocalCrossingChannelOpen

        if wasCrossed {
            forwardedRemoteKeyCodes.removeAll()
        }

        var effects = stateMachine.toggleCrossingMode(
            context: buildContext(),
            cursor: cursor,
            nowMs: nowMs
        )

        // 防远端卡键护栏：无论 `.crossedToPeer` 是关闸锁定还是重新开闸，均确保立即下发 `0x33 KvmKeyUpSweep` 释放已转发修饰键
        if wasCrossed, let sessionId = wasCrossedSessionId {
            let alreadySweeps = effects.contains {
                if case .sendKeyUpSweep = $0 { return true }
                return false
            }
            if !alreadySweeps {
                effects.insert(
                    .sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sessionId, reason: "toggle_hotkey_sweep")),
                    at: 0
                )
            }
        }

        // 若 Toggle 刚关闭跨屏通道，安全中止在途跨机拖拽会话（Path B）
        if wasChannelOpen && !stateMachine.isLocalCrossingChannelOpen {
            if stateMachine.state.isCrossedToPeer && deferredDragSM.hasActiveSession {
                let dragEffects = deferredDragSM.handleTriggerReleasedWhileCrossed()
                mouseLeftPassedToLocalOs = false
                localDragStartPoint = nil
                localDragThresholdMet = false
                stateMachine.resetLocalDragSeamHysteresis()
                dragMonitor.cancelActiveGesture()
                if !dragEffects.isEmpty {
                    executeOutboundDragEffects(dragEffects, fromEventTap: fromEventTap)
                }
            }
            if reverseInboundDragSM.isActive {
                let revEffects = reverseInboundDragSM.handleTriggerReleased(
                    physicalLeftDown: localHeldMouseButtons.contains(.left),
                    localHostId: peerLink.localHostId
                )
                if !revEffects.isEmpty {
                    executeReverseInboundDragEffects(revEffects, dropPoint: cursor, fromEventTap: fromEventTap)
                }
            }
        }

        if !effects.isEmpty {
            applyEffects(effects, fromEventTap: fromEventTap)
        }

        if !isCalibrationSessionActive
            && !stateMachine.state.isCrossedToPeer
            && !stateMachine.state.isControlledByPeer
            && !reverseInboundDragSM.shouldInterceptLocalLeftDrag {
            let isArmedLocal = (stateMachine.state == .armedLocal)
            dragMonitor.onTriggerArmedChanged(
                gestureId: mouseLeftPassedToLocalOs ? activeDragGestureId : nil,
                isLocalDragThresholdMet: localDragThresholdMet,
                isTriggerArmed: isArmedLocal
            )
        }
    }

    func refreshAccessibilityStatus() {
        let trusted = AXIsProcessTrusted()
        if trusted != isAccessibilityTrusted {
            isAccessibilityTrusted = trusted
        }
        reconcileEventTap()
    }

    func requestAccessibilityPermission() {
        let options = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(options)
        PermissionManager.openAccessibilityPrivacySettings()
        refreshAccessibilityStatus()
    }

    /// 显式切换本机 Soft KVM 角色（主控 / 被控），原子落盘、向对端发送 `0x34 role_sync` 并重建最小化 CGEventTap。
    func setRole(_ newRole: SoftKvmRole) {
        guard newRole != role else { return }
        pendingSwitchFocusHandoff = nil
        if hasActiveSessionOrReverseDragState {
            emergencyReleaseAndReset(reason: "role_changed")
        }
        let nowEpochMs = PeerLayoutEngine.currentEpochMs()
        let nextUpdatedAtMs = max(nowEpochMs, roleUpdatedAtMs + 1)
        let nextControllerHostId: String
        switch newRole {
        case .controller:
            nextControllerHostId = peerLink.localHostId
        case .controlled:
            nextControllerHostId = peerLink.pairedPeer?.peerHostId ?? peerLink.peerTopology?.hostId ?? ""
        }

        role = newRole
        controllerHostId = nextControllerHostId
        roleUpdatedAtMs = nextUpdatedAtMs
        Config.softKvmRole = newRole
        Config.softKvmControllerHostId = nextControllerHostId
        Config.softKvmRoleUpdatedAtMs = nextUpdatedAtMs

        AppLogger.shared.info(
            "Soft KVM 角色切换: role=\(newRole.rawValue), controller=\(nextControllerHostId.isEmpty ? "<peer>" : nextControllerHostId), ts=\(nextUpdatedAtMs)",
            category: .peer
        )

        remoteAuthoritativePollingHz = nil
        lastBroadcastControllerPollingHz = 0
        sendRoleSyncToPeer()
        syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: effectiveRole == .controller, fromEventTap: false)
        reconcileEventTap()
    }

    /// 供 `AppState` 在主动将某块显示器切往对端时调用（开启「切源时自动跟随移交键鼠焦点」或切走本机全部可见屏导致本地 0 活跃屏时放行；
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
              effectiveRole == .controller,
              peerLink.isConnected,
              !isRecordingCustomTrigger,
              switchFocusFollow || effectiveForceZero,
              stateMachine.state == .locked else {
            return
        }
        let nowMs = currentUptimeMs()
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

    /// 供校准流程 / 免快捷键跨屏模式开启或关闭免按键自由跨屏（Wave 2 方案 #1 钩子）。
    func setCalibrationFreeCrossActive(_ active: Bool) {
        let effects = stateMachine.setCalibrationFreeCrossActive(
            active,
            context: buildContext(),
            cursor: currentCursorCGPoint(),
            nowMs: currentUptimeMs()
        )
        if !effects.isEmpty {
            applyEffects(effects)
        } else {
            syncOutboundKeepaliveBox()
        }
        reconcileEventTap()
    }

    /// 进入实屏校准会话：按需临时提权为驱动端/受控端（绝不覆盖持久化 `Config.softKvmRole` 或发送 `0x34 role_sync`），
    /// 隐藏常规门户浮层并启用免快捷键自由跨屏与相应 `CGEventTap`。
    func enterCalibrationSession(asDriver: Bool) {
        if (asDriver && stateMachine.state.isControlledByPeer) || (!asDriver && stateMachine.state.isCrossedToPeer) {
            emergencyReleaseAndReset(reason: "calibration_start")
        }
        isCalibrationSessionActive = true
        calibrationRoleOverride = asDriver ? .controller : .controlled
        calibrationDonePillMouseDownActive = false
        calibrationEscPendingUpFallbackWorkItem?.cancel()
        calibrationEscPendingUpFallbackWorkItem = nil
        calibrationEscInterceptor.reset()
        overlay.hideAll()
        setCalibrationFreeCrossActive(asDriver)
    }

    /// 退出实屏校准会话：恢复原始 Soft KVM 角色与 `CGEventTap` 最小化模式。
    /// - Parameter preserveActiveSession: 正常提交完成时为 `true`，当 Soft KVM 启用且未发生临时角色反转时，
    ///   不触发 `emergencyReleaseAndReset("calibration_end")`，平滑保留在途 `.crossedToPeer` / `.controlledByPeer` 会话，
    ///   仅关闭免快捷键自由跨屏（`.armedLocal` 无快捷键按住时自动退回 `.locked`）。
    /// - Note: 故意不重置 `calibrationEscInterceptor`，以便在 ESC 触发退出后继续保活 Tap 吞完配对 `keyUp`。
    func exitCalibrationSession(preserveActiveSession: Bool = false) {
        let wasActive = isCalibrationSessionActive
        let previousOverride = calibrationRoleOverride
        let shouldPreserve = SoftKvmCalibrationPolicy.shouldPreserveSessionOnCalibrationExit(
            preserveRequested: preserveActiveSession,
            isKvmEnabled: isEnabled,
            persistentRole: role,
            calibrationRoleOverride: previousOverride
        )
        finishCalibrationSeamDragVisualIfNeeded(warpTo: nil)
        isCalibrationSessionActive = false
        calibrationRoleOverride = nil
        calibrationDonePillMouseDownActive = false
        if !shouldPreserve && hasActiveSessionOrReverseDragState {
            emergencyReleaseAndReset(reason: "calibration_end")
        }
        setCalibrationFreeCrossActive(false)
        if wasActive {
            overlay.hideAll()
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
        calibrationEscInterceptor.reset()
        pendingSwitchFocusHandoff = nil
        finishCalibrationSeamDragVisualIfNeeded(warpTo: nil)
        emergencyReleaseAndReset(reason: "app_terminate")
        stopEventTap()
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
        for obs in workspaceObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        workspaceObservers.removeAll()
        for obs in distributedObservers {
            DistributedNotificationCenter.default().removeObserver(obs)
        }
        distributedObservers.removeAll()
        overlay.hideAll()
        // 退出兜底：无论状态机当前何态，强制恢复鼠标耦合与可见性
        restoreLocalCursorSafely(warpTo: nil)
    }

    // MARK: - 协议通道挂载（Control 0x30..0x34）

    private func wirePeerControlHandlers() {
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

        peerLink.connection.registerControlHandler(for: .kvmInputBatch) { [weak self] _, payload in
            guard let batch = try? KvmInputBatchCodec.decode(payload) else { return }
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingInputBatch(batch)
                }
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
        peerLinkCancellable = peerLink.$linkStatus.sink { [weak self] status in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if case .connected = status {
                    let newlyConnected = !self.wasPeerConnected
                    self.wasPeerConnected = true
                    self.reconcileEventTap()
                    if newlyConnected {
                        self.sendRoleSyncToPeer()
                        self.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: true, fromEventTap: false)
                    }
                } else {
                    self.wasPeerConnected = false
                    self.pollingController.reset()
                    self.remoteAuthoritativePollingHz = nil
                    self.lastBroadcastControllerPollingHz = 0
                    self.mouseCoalescer.setWindowMs(self.pollingController.activeWindowMs)
                    self.syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
                    self.cachedActiveSeams = []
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
                self?.handleLocalDisplayTopologyChanged(trigger: "local_topology")
            }
        }
        peerTopologyCancellable = peerLink.$peerTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                _ = self.reconcileActiveSessionForTopologyChange(trigger: "peer_topology")
                self.refreshCachedSeamsAndEdgeGlowIfNeeded()
            }
        }
        unifiedLayoutCancellable = peerLink.$unifiedLayout.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.refreshCachedSeamsAndEdgeGlowIfNeeded()
            }
        }
    }

    private func refreshCachedSeamsAndEdgeGlowIfNeeded() {
        guard !isCalibrationSessionActive else { return }
        if stateMachine.state == .armedLocal || stateMachine.state.isControlledByPeer {
            cachedActiveSeams = SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
            let cursor = stateMachine.state.isControlledByPeer ? injectedCursorPos : currentCursorCGPoint()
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
        cachedActiveDisplayRects = (0..<Int(displayCount)).map { CGDisplayBounds(activeIds[$0]) }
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
                    self?.emergencyReleaseAndReset(reason: "system_sleep")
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
            MainActor.assumeIsolated {
                self?.handleWorkspaceContextChange(reason: "app_activated", detail: detail)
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
                self?.emergencyReleaseAndReset(reason: "screen_locked")
            }
        }
        distributedObservers.append(lockObs)

        screenParametersObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.handleLocalDisplayTopologyChanged(trigger: "screen_parameters")
            }
        }
    }

    private func handleWorkspaceContextChange(reason: String, detail: String?) {
        guard case .crossedToPeer(let sessionId) = stateMachine.state else {
            return
        }
        if let tap = eventTap, !CGEvent.tapIsEnabled(tap: tap) {
            CGEvent.tapEnable(tap: tap, enable: true)
        }
        let contextWarpTarget = KvmCursorDriftGuard.reassertWarpTarget(
            lastParkingPoint: lastParkingPoint,
            hasActiveDeferredDrag: deferredDragSM.hasActiveSession
        )
        reassertCrossedCursorCapture(warpTo: contextWarpTarget)

        let detailPart = detail.map { ", app=\($0)" } ?? ""
        AppLogger.shared.info(
            "Soft KVM 系统上下文变更(\(reason)\(detailPart))，已重申跨屏光标捕获 (session=#\(sessionId))",
            category: .peer
        )

        cursorReassertWorkItem?.cancel()
        let workItem = DispatchWorkItem { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.cursorReassertWorkItem = nil
                guard case .crossedToPeer(let currentSessionId) = self.stateMachine.state,
                      currentSessionId == sessionId else {
                    return
                }
                if let tap = self.eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                    CGEvent.tapEnable(tap: tap, enable: true)
                }
                let delayedWarpTarget = KvmCursorDriftGuard.reassertWarpTarget(
                    lastParkingPoint: self.lastParkingPoint,
                    hasActiveDeferredDrag: self.deferredDragSM.hasActiveSession
                )
                self.reassertCrossedCursorCapture(warpTo: delayedWarpTarget)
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
        if refreshDisplayRects {
            refreshCachedDisplayRects()
        }
        let ctx = buildContext()
        let oldState = stateMachine.state
        let preferredReturnPoint = trackAndResolvePreferredReturnPoint(
            localTopology: ctx.localTopology,
            isCrossedToPeer: oldState.isCrossedToPeer
        )
        let nowMs = currentUptimeMs()

        let effects = stateMachine.reconcileTopology(
            context: ctx,
            preferredReturnPoint: preferredReturnPoint,
            nowMs: nowMs
        )
        if !effects.isEmpty {
            let newState = stateMachine.state
            let exitedActiveSession = (oldState.isCrossedToPeer || oldState.isControlledByPeer)
                && !newState.isCrossedToPeer
                && !newState.isControlledByPeer
            if exitedActiveSession {
                cursorReassertWorkItem?.cancel()
                cursorReassertWorkItem = nil
                recentlyAppearedLocalDisplayKeyInCrossed = nil
                abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
                abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
                abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
            }

            applyEffects(effects)

            let reason: String
            if oldState.isCrossedToPeer {
                reason = "peer_no_active_display"
            } else if oldState.isControlledByPeer {
                reason = "local_no_active_display"
            } else {
                reason = "topology_gate_blocked"
            }
            AppLogger.shared.info(
                "Soft KVM 在途拓扑门禁触发(\(trigger)): \(oldState.logLabel) -> \(newState.logLabel), reason=\(reason)",
                category: .peer
            )
            return true
        }

        if let pendingSnapshot = pendingSwitchFocusHandoff {
            if !effectiveEnabled || effectiveRole != .controller || !peerLink.isConnected || stateMachine.state != .locked || isRecordingCustomTrigger {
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
        refreshCachedDisplayRects()
        if let tap = eventTap, !CGEvent.tapIsEnabled(tap: tap) {
            CGEvent.tapEnable(tap: tap, enable: true)
        }

        if reconcileActiveSessionForTopologyChange(trigger: trigger, refreshDisplayRects: false) {
            return
        }

        if case .crossedToPeer(let sessionId) = stateMachine.state {
            capturedAnchorCenter = clampToActiveLocalDisplays(capturedAnchorCenter)
            lastLocalCursorPoint = capturedAnchorCenter
            let hiddenParkingPoint: CGPoint
            let topoWarpTarget: CGPoint?
            if deferredDragSM.hasActiveSession {
                hiddenParkingPoint = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(
                    for: displayRectContaining(capturedAnchorCenter)
                )
                topoWarpTarget = hiddenParkingPoint
            } else {
                hiddenParkingPoint = capturedAnchorCenter
                topoWarpTarget = nil
            }
            lastParkingPoint = hiddenParkingPoint

            reassertCrossedCursorCapture(warpTo: topoWarpTarget)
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
        if stateMachine.state == .armedLocal || stateMachine.state.isControlledByPeer {
            cachedActiveSeams = SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
            let cursor = stateMachine.state.isControlledByPeer ? injectedCursorPos : currentCursorCGPoint()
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

    private func startPermissionRefreshTimer() {
        permissionPollTimer?.invalidate()
        permissionPollTimer = Timer.scheduledTimer(withTimeInterval: 3.0, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                let trusted = AXIsProcessTrusted()
                if trusted != self.isAccessibilityTrusted {
                    self.isAccessibilityTrusted = trusted
                    self.reconcileEventTap()
                } else if trusted && self.desiredTapMode != self.currentTapMode {
                    self.reconcileEventTap()
                }
            }
        }
    }

    // MARK: - CGEventTap 按角色最小化启停（主控完整 HID Tap；被控空闲 0 Tap、受控期仅纯键盘 keyDown 监听 3×Esc，与 Mos.app 零摩擦）

    private var desiredTapMode: TapMode {
        _ = calibrationEscInterceptor.expireIfNeeded(nowMs: currentUptimeMs())
        if isCalibrationSessionActive || calibrationEscInterceptor.isPendingUp {
            guard AXIsProcessTrusted() else { return .none }
            // 校准期及 ESC 退出后等待吞完配对 keyUp 期间，无论本机角色或 KVM 开关状态，均保持 `.controllerFull`
            // （`.controlledByPeer` 已有 `selfInjectedMagicTag` 注入直通，不受影响）
            return .controllerFull
        }
        guard isEnabled, peerLink.pairedPeer != nil, AXIsProcessTrusted() else {
            return .none
        }
        switch role {
        case .controller:
            return .controllerFull
        case .controlled:
            return (stateMachine.state.isControlledByPeer || suspendedReverseSourceDragSM.isSuspended)
                ? .controlledEscapeOnly
                : .none
        }
    }

    private func reconcileEventTap() {
        isAccessibilityTrusted = AXIsProcessTrusted()
        let targetMode = desiredTapMode
        if targetMode == .none {
            stopEventTap()
            return
        }
        if eventTap != nil && currentTapMode == targetMode {
            return
        }
        if eventTap != nil || currentTapMode != .none {
            stopEventTap()
        }
        startEventTap(mode: targetMode)
    }

    private func startEventTap(mode: TapMode) {
        guard mode != .none, eventTap == nil else { return }
        guard AXIsProcessTrusted() else {
            isTapActive = false
            currentTapMode = .none
            return
        }

        let mask: CGEventMask
        let modeLabel: String
        switch mode {
        case .none:
            return
        case .controllerFull:
            modeLabel = "controllerFull"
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
        case .controlledEscapeOnly:
            modeLabel = "controlledEscapeOnly"
            // 被控端受控期仅挂载极轻量纯键盘 keyDown Tap（仅监听 3×Esc 紧急收回，绝对不含鼠标/滚轮/修饰键掩码）
            mask = (CGEventMask(1) << CGEventType.keyDown.rawValue)
        }

        let callback: CGEventTapCallBack = { _, type, event, userInfo in
            guard let userInfo else { return Unmanaged.passUnretained(event) }
            let controller = Unmanaged<SoftKvmController>.fromOpaque(userInfo).takeUnretainedValue()
            return MainActor.assumeIsolated {
                controller.handleTapEvent(type: type, event: event)
            }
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
            currentTapMode = .none
            AppLogger.shared.warning("Soft KVM CGEventTap 创建失败（mode=\(modeLabel)，返回 nil）", category: .peer)
            return
        }

        let source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0)
        CFRunLoopAddSource(CFRunLoopGetMain(), source, .commonModes)
        CGEvent.tapEnable(tap: tap, enable: true)
        eventTap = tap
        runLoopSource = source
        currentTapMode = mode
        currentTapLocationLabel = tapLocationLabel
        isTapActive = true
        AppLogger.shared.info("Soft KVM CGEventTap 已启动（层级: \(tapLocationLabel), 模式: \(modeLabel)）", category: .peer)
    }

    private func stopEventTap() {
        let wasRunning = (eventTap != nil || runLoopSource != nil)
        let prevMode = currentTapMode
        if let source = runLoopSource {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), source, .commonModes)
            runLoopSource = nil
        }
        if let tap = eventTap {
            CGEvent.tapEnable(tap: tap, enable: false)
            CFMachPortInvalidate(tap)
            eventTap = nil
        }
        currentTapMode = .none
        currentTapLocationLabel = "none"
        isTapActive = false
        localModifierFlags = []
        localHeldKeyCodes.removeAll()
        localHeldMouseButtons.removeAll()
        keysPassedToLocalOs.removeAll()
        suppressedToggleKeyCodes.removeAll()
        forwardedRemoteKeyCodes.removeAll()
        returnWarpTimestampNs = 0
        mouseLeftPassedToLocalOs = false
        localDragStartPoint = nil
        localDragThresholdMet = false
        controlledDragStartPoint = nil
        controlledDragThresholdMet = false
        controlledDragGestureId = 0
        resumedReverseSourceCandidate = nil
        dragMonitor.cancelActiveGesture()
        stateMachine.resetLocalDragSeamHysteresis()
        if wasRunning {
            AppLogger.shared.info("Soft KVM CGEventTap 已停止（原模式: \(prevMode)）", category: .peer)
        }
    }

    // MARK: - CGEventTap 核心事件路由（主线程 RunLoop 回调，零跳线程延迟）

    private func handleTapEvent(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        let tapStartUptime = ProcessInfo.processInfo.systemUptime
        defer {
            let elapsedMs = (ProcessInfo.processInfo.systemUptime - tapStartUptime) * 1000.0
            if elapsedMs >= 25.0 && (tapStartUptime - lastSlowTapWarnUptime) >= 2.0 {
                lastSlowTapWarnUptime = tapStartUptime
                AppLogger.shared.warning(
                    String(format: "Soft KVM CGEventTap 回调慢帧: %.1fms (type=%u, state=%@)", elapsedMs, type.rawValue, stateMachine.state.logLabel),
                    category: .peer
                )
            }
        }
        if type == .tapDisabledByTimeout || type == .tapDisabledByUserInput {
            if let tap = eventTap {
                CGEvent.tapEnable(tap: tap, enable: true)
            }
            let reason = (type == .tapDisabledByTimeout) ? "timeout" : "userInput"
            reconcileModifiersAfterTapRecovery()
            AppLogger.shared.warning("Soft KVM CGEventTap 被系统暂停（\(reason)），已自动恢复", category: .peer)
            return Unmanaged.passUnretained(event)
        }

        // CRITICAL: 无条件放行由本应用注入的事件（magic tag 0x4D494453 "MIDS"），杜绝自反馈循环
        if event.getIntegerValueField(.eventSourceUserData) == SoftKvmWireConstants.selfInjectedMagicTag {
            return Unmanaged.passUnretained(event)
        }

        // 最高优先级前置拦截：实屏校准态（及刚退出校准等待配对 keyUp 期间）单按 ESC 100% 截停，零泄漏给本机或对端
        if !isRecordingCustomTrigger && (type == .keyDown || type == .keyUp) {
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            let isKeyDown = (type == .keyDown)
            let isAutorepeat = isKeyDown && (event.getIntegerValueField(.keyboardEventAutorepeat) != 0)
            let escDecision = calibrationEscInterceptor.handleKeyEvent(
                keyCode: keyCode,
                isKeyDown: isKeyDown,
                isAutorepeat: isAutorepeat,
                isCalibrationActive: isCalibrationSessionActive,
                nowMs: currentUptimeMs()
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

        guard effectiveEnabled, !isRecordingCustomTrigger else {
            return Unmanaged.passUnretained(event)
        }

        // Toggle 跨屏快捷键全态边沿拦截（.locked / .armedLocal / .crossedToPeer 均生效，忽略 repeat，
        // 并在 .crossedToPeer 下吞掉主键 down/up + 立即发送 0x33 KeyUpSweep 彻底杜绝被控端卡键）
        if !isCalibrationSessionActive && effectiveRole == .controller && !stateMachine.state.isControlledByPeer {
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
                if toggleHotkey.matches(keyCode: keyCode, modifierFlags: event.flags) {
                    if isRepeat {
                        return nil
                    }
                    localModifierFlags = event.flags
                    localHeldKeyCodes.insert(keyCode)
                    suppressedToggleKeyCodes.insert(keyCode)
                    let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPoint()
                    executeToggleCrossingMode(cursor: cursor, nowMs: currentUptimeMs(), fromEventTap: true)
                    return nil
                }
            }
        }

        switch stateMachine.state {
        case .controlledByPeer:
            return handleEventWhileControlled(type: type, event: event)

        case .crossedToPeer:
            return handleEventWhileCrossed(type: type, event: event)

        case .locked, .armedLocal, .blockedNoPeerDisplay:
            return handleEventWhileLocal(type: type, event: event)
        }
    }

    // MARK: - 受控态（ControlledByPeer）极轻量纯键盘 Esc 监听（仅非校准态 3×Esc 紧急收回，零鼠标/滚轮侵入）

    private func handleEventWhileControlled(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        guard type == .keyDown else {
            return Unmanaged.passUnretained(event)
        }
        let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
        if !isCalibrationSessionActive && keyCode == UInt16(kVK_Escape) {
            let isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
            let effects = stateMachine.handleLocalEscapePress(isRepeat: isRepeat, nowMs: currentUptimeMs())
            if !effects.isEmpty {
                abortSuspendedReverseSourceDragIfNeeded(fromEventTap: true, synchronous: false)
                applyEffects(effects, fromEventTap: true)
                return nil
            }
        }
        return Unmanaged.passUnretained(event)
    }

    // MARK: - 本地态事件处理（0% 误触锁边；按住解锁键后 120Hz 同步更新门户光环并在命中重叠边时穿越）

    private func handleEventWhileLocal(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        // 实屏校准期（含本机为被控端 `.locked` 态）：优先处理 Done Pill 放行、蓝边拖拽及本地触控板辅助线/悬停
        // 当校准处于 Zero-TCC AppKit 原生直通模式（`usesDirectAppKitCapture == true`）时，禁止同帧二次把本地鼠标事件喂给校准控制器
        let calibrationUsesDirectAppKit = calibrationController?.usesDirectAppKitCapture ?? false
        if isCalibrationSessionActive && !calibrationUsesDirectAppKit {
            switch type {
            case .leftMouseDown:
                let loc = event.location
                lastLocalCursorPoint = loc
                if let cal = calibrationController {
                    if cal.shouldPassThroughDonePill(at: loc) {
                        calibrationDonePillMouseDownActive = true
                        return Unmanaged.passUnretained(event)
                    }
                    if let clampedStart = cal.handleLeftMouseDown(at: loc, isRemoteInjected: false) {
                        lastLocalCursorPoint = clampedStart
                        return nil
                    }
                }
                if effectiveRole != .controller {
                    return Unmanaged.passUnretained(event)
                }

            case .leftMouseUp:
                let loc = event.location
                lastLocalCursorPoint = loc
                if calibrationDonePillMouseDownActive {
                    calibrationDonePillMouseDownActive = false
                    return Unmanaged.passUnretained(event)
                }
                if calibrationController?.handleLeftMouseUp(isRemoteInjected: false) == true {
                    return nil
                }
                if effectiveRole != .controller {
                    return Unmanaged.passUnretained(event)
                }

            case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
                if calibrationDonePillMouseDownActive && type == .leftMouseDragged {
                    return Unmanaged.passUnretained(event)
                }
                if let cal = calibrationController, cal.isSeamDragging {
                    let dx = Double(event.getIntegerValueField(.mouseEventDeltaX))
                    let dy = Double(event.getIntegerValueField(.mouseEventDeltaY))
                    if let nextPt = cal.handleLeftMouseDragged(
                        deltaX: dx,
                        deltaY: dy,
                        isRemoteInjected: false
                    ) {
                        lastLocalCursorPoint = nextPt
                    }
                    return nil
                }
                if effectiveRole != .controller {
                    let loc = event.location
                    lastLocalCursorPoint = loc
                    calibrationController?.handleCursorMoved(cgPoint: loc, isRemoteInjected: false)
                    return Unmanaged.passUnretained(event)
                }

            default:
                break
            }
        }

        // 受控端挂起反向拖出（已退回 .locked 但 Finder 拖拽仍停泊在菜单栏）时，响应本机 3×Esc 紧急中止并同步关闭 Esc Tap
        if !isCalibrationSessionActive && suspendedReverseSourceDragSM.isSuspended && type == .keyDown {
            let keyCode = UInt16(event.getIntegerValueField(.keyboardEventKeycode))
            if keyCode == UInt16(kVK_Escape) {
                let isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
                let reclaimEffects = stateMachine.handleLocalEscapePress(isRepeat: isRepeat, nowMs: currentUptimeMs())
                if !reclaimEffects.isEmpty {
                    abortSuspendedReverseSourceDragIfNeeded(fromEventTap: true, synchronous: false)
                    applyEffects(reclaimEffects, fromEventTap: true)
                    return nil
                }
            }
        }

        guard effectiveRole == .controller else {
            return Unmanaged.passUnretained(event)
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
            if !isCalibrationSessionActive && reverseInboundDragSM.isActive && keyCode == UInt16(kVK_Escape) {
                let isRepeat = event.getIntegerValueField(.keyboardEventAutorepeat) != 0
                let reclaimEffects = stateMachine.handleLocalEscapePress(isRepeat: isRepeat, nowMs: currentUptimeMs())
                if !reclaimEffects.isEmpty {
                    abortActiveReverseInboundDragIfNeeded(fromEventTap: true)
                    applyEffects(reclaimEffects, fromEventTap: true)
                    return nil
                }
            }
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
            if stateMachine.state == .armedLocal || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEvent(event, cursor: loc, fromEventTap: true)
            }
            localHeldMouseButtons.insert(.left)
            if reverseInboundDragSM.isActive {
                abortActiveReverseInboundDragIfNeeded(fromEventTap: true)
            }
            reverseInboundDragSM.handlePhysicalLeftMouseDown()
            sourceDragCancelGeneration &+= 1
            deferredDragSM.handlePhysicalLeftMouseDown()
            mouseLeftPassedToLocalOs = true
            localDragStartPoint = loc
            localDragThresholdMet = false
            activeDragGestureId &+= 1
            stateMachine.resetLocalDragSeamHysteresis()
            if !isCalibrationSessionActive {
                dragMonitor.onLocalMouseDown(gestureId: activeDragGestureId)
            }
            return Unmanaged.passUnretained(event)

        case .leftMouseUp:
            let loc = event.location
            lastLocalCursorPoint = loc
            if stateMachine.state == .armedLocal || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEvent(event, cursor: loc, fromEventTap: true)
            }
            localHeldMouseButtons.remove(.left)
            let endedGestureId = activeDragGestureId
            mouseLeftPassedToLocalOs = false
            localDragStartPoint = nil
            localDragThresholdMet = false
            stateMachine.resetLocalDragSeamHysteresis()
            if reverseInboundDragSM.shouldInterceptLocalLeftDrag {
                let (consumedByReverse, revEffects) = reverseInboundDragSM.handlePhysicalLeftMouseUp(
                    triggerStillHeld: stateMachine.isLocalCrossingChannelOpen,
                    localHostId: peerLink.localHostId
                )
                if consumedByReverse {
                    if !revEffects.isEmpty {
                        executeReverseInboundDragEffects(revEffects, dropPoint: loc, fromEventTap: true)
                    }
                    return nil
                }
            }
            if deferredDragSM.handlePhysicalLeftMouseUpWhileLocal() {
                dragMonitor.cancelActiveGesture()
                return nil
            }
            // 未跨屏零干预：仅静默清空独立内存索引与浮标，不发任何 0x24/0x2B/0x2C，100% 保持 OS 原生拖拽结果
            dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
            return Unmanaged.passUnretained(event)

        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let nowNs = DispatchTime.now().uptimeNanoseconds
            let eventNs = KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(
                rawTimestamp: event.timestamp,
                nowNs: nowNs
            )
            let isPreWarpStaleFrame: Bool
            if returnWarpTimestampNs > 0 && eventNs > 0 {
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
                // CRITICAL: 主控端接收反向拖拽或 Path B 吞并期，严禁在 .cghidEventTap 返回 nil（会导致 macOS 光标冻结）；
                // 原地改写为纯悬停 .mouseMoved（压力清零），保持 120Hz 丝滑移动且完全不向访达/浏览器泄漏拖拽或框选！
                event.type = .mouseMoved
                event.setDoubleValueField(.mouseEventPressure, value: 0.0)
            }

            let loc = event.location
            if !isPreWarpStaleFrame {
                lastLocalCursorPoint = loc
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
                                dragMonitor.onLocalDragThresholdMet(
                                    gestureId: activeDragGestureId,
                                    isTriggerArmed: stateMachine.state == .armedLocal
                                )
                            }
                        }
                    }
                } else if type == .mouseMoved && mouseLeftPassedToLocalOs {
                    let endedGestureId = activeDragGestureId
                    mouseLeftPassedToLocalOs = false
                    localDragStartPoint = nil
                    localDragThresholdMet = false
                    stateMachine.resetLocalDragSeamHysteresis()
                    dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
                }
            }

            if stateMachine.state == .armedLocal || stateMachine.state == .blockedNoPeerDisplay {
                // 仅使用 HID 层纯硬件鼠标事件自带的 `event.flags` 清洗遗漏抬起的修饰键，不依赖 `.hidSystemState`
                reconcileModifiersFromHardwareMouseEvent(event, cursor: lastLocalCursorPoint, fromEventTap: true)
            }
            if !isPreWarpStaleFrame && isCalibrationSessionActive && !calibrationUsesDirectAppKit {
                calibrationController?.handleCursorMoved(cgPoint: loc, isRemoteInjected: false)
            }
            if !isPreWarpStaleFrame && !isCalibrationSessionActive {
                if overlay.hasActiveDragBadge {
                    // 同步更新 120/160Hz 文件拖拽随行徽标位置
                    overlay.updateCursorPosition(cgPoint: loc)
                }
                if stateMachine.state == .armedLocal {
                    // 驱动窄带近边辉光（28→4pt smoothstep，步长 0.02 量化去重）
                    updateEdgeGlow(for: loc, fromEventTap: true, immediateHide: false)
                }
            }
            if !isPreWarpStaleFrame && (stateMachine.state == .armedLocal || (stateMachine.state == .locked && isCalibrationSessionActive && !calibrationUsesDirectAppKit)) {
                let dx = Double(event.getIntegerValueField(.mouseEventDeltaX))
                let dy = Double(event.getIntegerValueField(.mouseEventDeltaY))
                let isLocalDragging = ((type == .leftMouseDragged) && localDragThresholdMet) || isActiveReverseDrag
                pendingCrossOriginCursor = loc
                pendingCrossOriginDelta = CGVector(dx: dx, dy: dy)
                let effects = stateMachine.handleLocalCursorMove(
                    to: loc,
                    delta: CGVector(dx: dx, dy: dy),
                    context: buildContext(),
                    nowMs: currentUptimeMs(),
                    isLocalDragging: isLocalDragging
                )
                if !effects.isEmpty {
                    applyEffects(effects, fromEventTap: true)
                    pendingCrossOriginCursor = nil
                    if stateMachine.state.isCrossedToPeer {
                        return nil
                    }
                } else {
                    pendingCrossOriginCursor = nil
                }
            }
            return Unmanaged.passUnretained(event)

        case .rightMouseDown, .rightMouseUp, .scrollWheel:
            if stateMachine.state == .armedLocal || stateMachine.state == .blockedNoPeerDisplay {
                reconcileModifiersFromHardwareMouseEvent(event, cursor: event.location, fromEventTap: true)
            }
            return Unmanaged.passUnretained(event)

        default:
            return Unmanaged.passUnretained(event)
        }
    }

    // MARK: - 跨屏态（CrossedToPeer）事件捕获与 0x32 压缩二进制转发

    private func handleEventWhileCrossed(type: CGEventType, event: CGEvent) -> Unmanaged<CGEvent>? {
        let nowMs = currentUptimeMs()
        let nowMsDouble = currentUptimeMsDouble()

        switch type {
        case .mouseMoved, .leftMouseDragged, .rightMouseDragged, .otherMouseDragged:
            let nowNs = DispatchTime.now().uptimeNanoseconds
            // 轻量硬件修饰键对账：防止跨屏期间 flagsChanged 抬起丢失导致 crossingArmedOnRemote 整段会话粘滞 true
            reconcileModifiersFromHardwareMouseEvent(event, cursor: capturedAnchorCenter, fromEventTap: true)
            let eventNs = KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(
                rawTimestamp: event.timestamp,
                nowNs: nowNs
            )
            telemetryTracker.recordMouseMoveEvent(eventTimestampNs: eventNs, nowNs: nowNs)

            // 被动坐标漂移兜底（零系统调用）：检测跨屏解耦态下 event.location 的帧间相对位移，
            // 若系统静默恢复鼠标-光标耦合导致指针跟手移动，按会话重申预算异步重申捕获（后台常规跨屏最多 1 次，杜绝 5Hz hidStall）
            let location = event.location
            lastObservedCrossedCursorLocation = location
            let nowUptime = ProcessInfo.processInfo.systemUptime
            if case .crossedToPeer(let expectedSessionId) = stateMachine.state,
               KvmCursorDriftGuard.shouldExecuteDriftReassert(
                   hasActiveDeferredDrag: deferredDragSM.hasActiveSession,
                   nonDragReassertCount: nonDragDriftReassertCount
               ),
               cursorDriftGuard.shouldReassert(
                   eventLocation: location,
                   nowUptime: nowUptime
               ) {
                DispatchQueue.main.async { [weak self] in
                    guard let self else { return }
                    guard self.stateMachine.state == .crossedToPeer(sessionId: expectedSessionId) else {
                        return
                    }
                    let isDeferredDrag = self.deferredDragSM.hasActiveSession
                    guard KvmCursorDriftGuard.shouldExecuteDriftReassert(
                        hasActiveDeferredDrag: isDeferredDrag,
                        nonDragReassertCount: self.nonDragDriftReassertCount
                    ) else {
                        return
                    }
                    if !isDeferredDrag {
                        self.nonDragDriftReassertCount += 1
                    }
                    if let tap = self.eventTap, !CGEvent.tapIsEnabled(tap: tap) {
                        CGEvent.tapEnable(tap: tap, enable: true)
                    }
                    let warpTarget = KvmCursorDriftGuard.reassertWarpTarget(
                        lastParkingPoint: self.lastParkingPoint,
                        hasActiveDeferredDrag: isDeferredDrag
                    )
                    self.reassertCrossedCursorCapture(warpTo: warpTarget)
                    let logNow = ProcessInfo.processInfo.systemUptime
                    if (logNow - self.lastCursorDriftLogUptime) >= 1.0 {
                        self.lastCursorDriftLogUptime = logNow
                        let modeNote = isDeferredDrag ? "dragPark" : "onceOnly"
                        AppLogger.shared.info(
                            "Soft KVM 检测到跨屏光标坐标漂移，已异步重申光标捕获 (session=#\(expectedSessionId), mode=\(modeNote))",
                            category: .peer
                        )
                    }
                }
            }

            let dx = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaX))
            let dy = Int32(clamping: event.getIntegerValueField(.mouseEventDeltaY))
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
                return nil
            }
            if dx != 0 || dy != 0 {
                if pollingController.recordMouseActivity(atMs: nowMs) != nil {
                    applyActivePollingWindow(fromEventTap: true)
                }
                if pollingController.activeWindowMs == 0.0 {
                    // 双端有线 1000Hz 原生直通：立即发送相对位移，不武装尾包定时器
                    var outEvents: [KvmInputEvent] = []
                    if let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                        let sumDx = Int32(clamping: Int64(pendingMove.dx) + Int64(dx))
                        let sumDy = Int32(clamping: Int64(pendingMove.dy) + Int64(dy))
                        outEvents.append(.mouseMove(dx: sumDx, dy: sumDy))
                    } else {
                        outEvents.append(.mouseMove(dx: dx, dy: dy))
                    }
                    if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowMsDouble) {
                        outEvents.append(.mouseWheel(
                            dx: coalescedWheel.wireX,
                            dy: coalescedWheel.wireY,
                            isContinuous: coalescedWheel.isContinuous
                        ))
                    }
                    transmitInputEvents(outEvents, nowMs: nowMs, nowMsDouble: nowMsDouble, mouseFlushSource: .push)
                    if wheelCoalescer.hasPending {
                        scheduleCoalescedFlushIfNeeded(nowMsDouble: nowMsDouble)
                    } else {
                        disarmCoalesceTimer()
                    }
                } else if let coalesced = mouseCoalescer.push(dx: dx, dy: dy, atMs: nowMsDouble) {
                    var outEvents: [KvmInputEvent] = [.mouseMove(dx: coalesced.dx, dy: coalesced.dy)]
                    if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowMsDouble) {
                        outEvents.append(.mouseWheel(
                            dx: coalescedWheel.wireX,
                            dy: coalescedWheel.wireY,
                            isContinuous: coalescedWheel.isContinuous
                        ))
                    }
                    transmitInputEvents(outEvents, nowMs: nowMs, nowMsDouble: nowMsDouble, mouseFlushSource: .push)
                    scheduleCoalescedFlushIfNeeded(nowMsDouble: nowMsDouble)
                } else {
                    scheduleCoalescedFlushIfNeeded(nowMsDouble: nowMsDouble)
                }
            }
            if !firstFrameSamplesLogged,
               let sid = firstFrameSamplesSessionId,
               firstFrameSamples.count >= 8 {
                firstFrameSamplesLogged = true
                let summaryLine = formatFirstFramesSummary(
                    sessionId: sid,
                    rawFrames: firstFrameSamples,
                    wireMoves: firstWireMoves
                )
                DispatchQueue.main.async {
                    AppLogger.shared.info(summaryLine, category: .peer)
                }
            }
            // 已通过 .cghidEventTap + SetsCursorInBackground + CGAssociateMouseAndMouseCursorPosition(0) + CGDisplayHideCursor
            // 冻结并隐藏硬件光标，严禁在每帧回调中调用 CGWarpMouseCursorPosition（否则会触发 WindowServer 250ms 全局硬件输入抑制导致滚轮卡顿）。
            return nil

        case .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp, .otherMouseDown, .otherMouseUp:
            reconcileModifiersFromHardwareMouseEvent(event, cursor: capturedAnchorCenter, fromEventTap: true)
            telemetryTracker.recordButtonEvent()
            let (button, isDown) = decodeMouseButtonEvent(type: type, event: event)
            if let button {
                if isDown {
                    localHeldMouseButtons.insert(button)
                } else {
                    localHeldMouseButtons.remove(button)
                }
                if button == .left && isDown {
                    reverseInboundDragSM.handlePhysicalLeftMouseDown()
                }
                if button == .left && !isDown {
                    if reverseInboundDragSM.consumePhysicalLeftMouseUpWhileCrossed() {
                        return nil
                    }
                    if deferredDragSM.hasActiveSession || deferredDragSM.consumeNextPhysicalLeftUp {
                        // 路径 C 投放前先冲刷在途微位移，确保目标端光标精准停在最终落点坐标
                        if deferredDragSM.hasActiveSession,
                           let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                            disarmCoalesceTimer()
                            transmitInputEvents(
                                [.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy)],
                                nowMs: nowMs,
                                nowMsDouble: nowMsDouble,
                                mouseFlushSource: .immediate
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
                            dragMonitor.cancelActiveGesture()
                            if !dragEffects.isEmpty {
                                executeOutboundDragEffects(dragEffects, fromEventTap: true)
                            }
                            return nil
                        }
                    }
                    // 非文件拖拽跨出后在跨屏态收到对应的本地 leftMouseUp：释放本机左键防粘滞，不向对端发送无配对的 up
                    if mouseLeftPassedToLocalOs {
                        let endedGestureId = activeDragGestureId
                        mouseLeftPassedToLocalOs = false
                        localDragStartPoint = nil
                        localDragThresholdMet = false
                        stateMachine.resetLocalDragSeamHysteresis()
                        dragMonitor.onLocalMouseUpWithoutCross(gestureId: endedGestureId)
                        return Unmanaged.passUnretained(event)
                    }
                }
                // 跨设备文件拖拽会话期间绝不向对端转发左键按下状态，防止目标端出现误框选/误拖副作用
                if button == .left && isDown && deferredDragSM.hasActiveSession {
                    return nil
                }
                flushPendingMouseDeltaAndTransmit(additional: [.mouseButton(button, isDown: isDown)], nowMs: nowMs, nowMsDouble: nowMsDouble)
            }
            return nil

        case .scrollWheel:
            telemetryTracker.recordWheelEvent()
            let isContinuous = event.getIntegerValueField(.scrollWheelEventIsContinuous) != 0
            if nowMs - lastNaturalScrollingRefreshMs >= 3000 {
                lastNaturalScrollingRefreshMs = nowMs
                cachedNaturalScrolling = Self.queryNaturalScrollingSetting()
            }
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
                if let coalescedWheel = wheelCoalescer.push(
                    wireX: wire.wireX,
                    wireY: wire.wireY,
                    isContinuous: isContinuous,
                    atMs: nowMsDouble
                ) {
                    var outEvents: [KvmInputEvent] = []
                    var flushedMouse = false
                    if let pendingMove = mouseCoalescer.flush(atMs: nowMsDouble) {
                        outEvents.append(.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy))
                        flushedMouse = true
                    }
                    outEvents.append(.mouseWheel(
                        dx: coalescedWheel.wireX,
                        dy: coalescedWheel.wireY,
                        isContinuous: coalescedWheel.isContinuous
                    ))
                    transmitInputEvents(
                        outEvents,
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble,
                        mouseFlushSource: flushedMouse ? .immediate : nil
                    )
                    scheduleCoalescedFlushIfNeeded(nowMsDouble: nowMsDouble)
                } else {
                    scheduleCoalescedFlushIfNeeded(nowMsDouble: nowMsDouble)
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

            // 非校准态下 800ms 内连按 3 次 Esc -> 强制紧急收回本机控制权
            if !isCalibrationSessionActive && isDown && keyCode == CGKeyCode(kVK_Escape) {
                let reclaimEffects = stateMachine.handleLocalEscapePress(isRepeat: isRepeat, nowMs: nowMs)
                if !reclaimEffects.isEmpty {
                    abortActiveOutboundDragIfNeeded(fromEventTap: true, synchronous: false)
                    abortActiveReverseInboundDragIfNeeded(fromEventTap: true)
                    applyEffects(reclaimEffects, fromEventTap: true)
                    return nil
                }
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
                    flushPendingMouseDeltaAndTransmit(
                        additional: [.key(hidUsage: hidUsage, isDown: true, isRepeat: isRepeat)],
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
                    flushPendingMouseDeltaAndTransmit(
                        additional: [.key(hidUsage: hidUsage, isDown: false, isRepeat: false)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                // 本机按下未被消费的键，在跨屏后抬起时必须放行给 macOS 内核，彻底杜绝粘键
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
                    flushPendingMouseDeltaAndTransmit(
                        additional: [.key(hidUsage: hidUsage, isDown: true, isRepeat: false)],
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
                    flushPendingMouseDeltaAndTransmit(
                        additional: [.key(hidUsage: hidUsage, isDown: false, isRepeat: false)],
                        nowMs: nowMs,
                        nowMsDouble: nowMsDouble
                    )
                }
                // 本机按下未被消费的修饰键，在跨屏后抬起时必须放行给 macOS 内核，彻底杜绝粘键
                return wasPassedToLocal ? Unmanaged.passUnretained(event) : nil
            }

        default:
            return nil
        }
    }

    // MARK: - 远端入站处理与本机 CGEvent 注入（ControlledByPeer）

    private func handleIncomingCrossEnter(_ payload: KvmCrossEnterPayload) {
        guard effectiveEnabled, AXIsProcessTrusted() else {
            AppLogger.shared.warning(
                "Soft KVM 拒收远端跨入 (#\(payload.sessionId)): enabled=\(effectiveEnabled), axTrusted=\(AXIsProcessTrusted())，已回发 emergency_reclaim 解锁对端",
                category: .peer
            )
            enqueueOutboundControlJSON(
                msgType: .kvmControlSync,
                value: KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionEmergencyReclaim,
                    targetDisplayKey: ""
                )
            )
            return
        }
        if effectiveRole == .controller {
            AppLogger.shared.warning(
                "Soft KVM 主控端拒收远端跨入 (#\(payload.sessionId))，已回发 emergency_reclaim 并补发 role_sync 纠偏对端",
                category: .peer
            )
            let effects = stateMachine.handleIncomingCrossEnter(
                payload,
                context: buildContext(),
                nowMs: currentUptimeMs()
            )
            applyEffects(effects)
            if !isCalibrationSessionActive {
                sendRoleSyncToPeer()
            }
            return
        }
        let nowMs = currentUptimeMs()
        let suspendEffects = suspendedReverseSourceDragSM.handleCrossEnterArrived()
        let isResumingSuspendedReverseDrag = suspendEffects.contains(.resumeSuspendedSourceDrag)
        if !isResumingSuspendedReverseDrag && !suspendEffects.isEmpty {
            executeSuspendedReverseSourceDragEffects(suspendEffects, fromEventTap: false)
        }

        wheelAccumulator.reset()
        heldRemoteHidModifiers.removeAll()
        heldRemoteMouseButtons.removeAll()
        remoteCapsLockOn = false
        injectedCursorPos = clampToActiveLocalDisplays(CGPoint(x: payload.entryX, y: payload.entryY))

        let effects = stateMachine.handleIncomingCrossEnter(
            payload,
            context: buildContext(),
            nowMs: nowMs
        )
        applyEffects(effects)

        if isResumingSuspendedReverseDrag, stateMachine.state.isControlledByPeer {
            // Path A 恢复：保持左键按下态并重新纳管挂起的原生 NSDraggingSession
            heldRemoteMouseButtons.insert(.left)
            stateMachine.restoreHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: nowMs)
            controlledDragStartPoint = injectedCursorPos
            controlledDragThresholdMet = true
            activeDragGestureId &+= 1
            controlledDragGestureId = activeDragGestureId
            resumedReverseSourceCandidate = lastSuspendedReverseDragCandidate
            lastSuspendedReverseDragCandidate = nil
            suspendedReverseDragParkPoint = nil

            // 补发一帧 .leftMouseDragged 将挂起的原生拖拽预览平滑拉回入口坐标
            if let cg = CGEvent(
                mouseEventSource: injectedEventSource,
                mouseType: .leftMouseDragged,
                mouseCursorPosition: injectedCursorPos,
                mouseButton: .left
            ) {
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn
                )
                cg.post(tap: .cghidEventTap)
            }
            AppLogger.shared.info(
                "受控端 Path A 收到 0x30 CrossEnter，已无缝恢复挂起的反向拖拽会话 (session=#\(payload.sessionId))",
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
    }

    private func handleIncomingCrossLeave(
        _ payload: KvmCrossLeavePayload,
        rawPayloadContainsSecureDesktopUac: Bool = false
    ) {
        let leavingSessionId = stateMachine.state.activeSessionId ?? payload.sessionId
        let nowMs = currentUptimeMs()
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
            // 路径 A：拖错拉回源设备（不松左键、保持按住快捷键经 0x31 CrossLeave 划回源端）
            let dragEffects = deferredDragSM.handleCrossLeaveReturnedToSource(sessionId: payload.sessionId)
            if !dragEffects.isEmpty {
                executeOutboundDragEffects(dragEffects, fromEventTap: false)
            }
        }
        let effects = stateMachine.handleIncomingCrossLeave(
            payload,
            context: buildContext(),
            nowMs: nowMs
        )
        applyEffects(effects)

        if leavingSessionId != 0 {
            lastCrossLeaveSessionId = leavingSessionId
            lastCrossLeaveAtMs = nowMs
        }

        if !isCalibrationSessionActive && reverseInboundDragSM.hasPendingSession {
            let revEffects = reverseInboundDragSM.activateOnCrossLeave(
                leavingSessionId: leavingSessionId,
                triggerStillHeld: stateMachine.state == .armedLocal && stateMachine.isLocalCrossingChannelOpen,
                physicalLeftDown: localHeldMouseButtons.contains(.left),
                localHostId: peerLink.localHostId
            )
            if !revEffects.isEmpty {
                executeReverseInboundDragEffects(revEffects, dropPoint: lastLocalCursorPoint, fromEventTap: false)
            }
        }

        if stateMachine.state == .armedLocal
            && !reverseInboundDragSM.shouldInterceptLocalLeftDrag
            && mouseLeftPassedToLocalOs
            && localDragThresholdMet
            && !isCalibrationSessionActive {
            dragMonitor.onTriggerArmedChanged(
                gestureId: activeDragGestureId,
                isLocalDragThresholdMet: true,
                isTriggerArmed: true
            )
        }
    }

    private func handleIncomingInputBatch(_ batch: KvmInputBatch) {
        let nowMs = currentUptimeMs()
        let prevArmedOnRemote = stateMachine.isCrossingArmedOnRemote
        let (events, effects) = stateMachine.handleIncomingInputBatch(
            batch,
            context: buildContext(),
            nowMs: nowMs
        )
        applyEffects(effects)

        guard stateMachine.state.isControlledByPeer else { return }

        if stateMachine.isCrossingArmedOnRemote != prevArmedOnRemote,
           !isCalibrationSessionActive,
           !overlay.hasActiveRemoteDragOverlay {
            if let resumed = resumedReverseSourceCandidate, heldRemoteMouseButtons.contains(.left) {
                let state: CursorPortalOverlayController.DragOverlayState = stateMachine.isCrossingArmedOnRemote
                    ? .fileDrag(iconKind: resumed.iconKind, itemCount: resumed.itemCount)
                    : .none
                overlay.setLocalDragOverlay(state, cursorCGPoint: injectedCursorPos)
            } else {
                dragMonitor.onTriggerArmedChanged(
                    gestureId: heldRemoteMouseButtons.contains(.left) ? controlledDragGestureId : nil,
                    isLocalDragThresholdMet: controlledDragThresholdMet,
                    isTriggerArmed: stateMachine.isCrossingArmedOnRemote
                )
            }
        }

        for ev in events {
            injectRemoteEvent(ev, nowMs: nowMs)
            // 若刚刚在移动过程中触发了返回穿越，立刻停止后续事件注入
            if !stateMachine.state.isControlledByPeer {
                break
            }
        }
    }

    private func handleIncomingKeyUpSweep(_ payload: KvmKeyUpSweepPayload) {
        let effects = stateMachine.handleIncomingKeyUpSweep(payload)
        applyEffects(effects)
    }

    private func handleIncomingControlSync(
        _ payload: KvmControlSyncPayload,
        rawPayloadContainsSecureDesktopUac: Bool = false
    ) {
        if rawPayloadContainsSecureDesktopUac
            || payload.action.contains("secure_desktop_uac")
            || payload.targetDisplayKey.contains("secure_desktop_uac") {
            recordSecureDesktopUacBounceNotice(source: "KvmControlSync(\(payload.action))")
        }
        if payload.action == KvmControlSyncPayload.actionRoleSync {
            handleIncomingRoleSync(payload)
            remoteAuthoritativePollingHz = nil
            lastBroadcastControllerPollingHz = 0
            syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: effectiveRole == .controller, fromEventTap: false)
            return
        }
        if let incomingHz = payload.pollingHz, Self.isValidPollingRateHz(incomingHz) {
            remoteAuthoritativePollingHz = incomingHz
            syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: false)
        }
        if payload.action == KvmControlSyncPayload.actionPollingRateSync {
            return
        }
        // 被控端本机关闭了跨屏键鼠时，收到主控端开启同步立即回发 crossing_mode_reject(peer_disabled)
        if payload.action == KvmControlSyncPayload.actionCrossingModeSync,
           effectiveRole == .controlled,
           !effectiveEnabled,
           payload.crossingActive == true {
            enqueueOutboundControlJSON(
                msgType: .kvmControlSync,
                value: KvmControlSyncPayload(
                    sessionId: payload.sessionId,
                    action: KvmControlSyncPayload.actionCrossingModeReject,
                    targetDisplayKey: "",
                    crossingActive: false,
                    cursorLockedOnPeer: false,
                    reason: SoftKvmToggleRejectReason.peerDisabled.rawValue,
                    epochMs: payload.epochMs
                )
            )
            return
        }
        let prevArmedOnRemote = stateMachine.isCrossingArmedOnRemote
        let ctx = buildContext()
        var preferredReturnPoint: CGPoint?
        if payload.action == KvmControlSyncPayload.actionEmergencyReclaim {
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
        let effects = stateMachine.handleIncomingControlSync(
            payload,
            context: ctx,
            nowMs: currentUptimeMs(),
            preferredReturnPoint: preferredReturnPoint
        )
        applyEffects(effects)
        if stateMachine.state.isControlledByPeer,
           stateMachine.isCrossingArmedOnRemote != prevArmedOnRemote,
           !isCalibrationSessionActive,
           !overlay.hasActiveRemoteDragOverlay {
            if let resumed = resumedReverseSourceCandidate, heldRemoteMouseButtons.contains(.left) {
                let state: CursorPortalOverlayController.DragOverlayState = stateMachine.isCrossingArmedOnRemote
                    ? .fileDrag(iconKind: resumed.iconKind, itemCount: resumed.itemCount)
                    : .none
                overlay.setLocalDragOverlay(state, cursorCGPoint: injectedCursorPos)
            } else {
                dragMonitor.onTriggerArmedChanged(
                    gestureId: heldRemoteMouseButtons.contains(.left) ? controlledDragGestureId : nil,
                    isLocalDragThresholdMet: controlledDragThresholdMet,
                    isTriggerArmed: stateMachine.isCrossingArmedOnRemote
                )
            }
        }
    }

    private func sendRoleSyncToPeer() {
        guard peerLink.isConnected else { return }
        let effectiveControllerId: String
        switch role {
        case .controller:
            effectiveControllerId = peerLink.localHostId
        case .controlled:
            if !controllerHostId.isEmpty && controllerHostId != peerLink.localHostId {
                effectiveControllerId = controllerHostId
            } else {
                effectiveControllerId = peerLink.pairedPeer?.peerHostId ?? peerLink.peerTopology?.hostId ?? ""
            }
        }
        let payload = KvmControlSyncPayload(
            sessionId: 0,
            action: KvmControlSyncPayload.actionRoleSync,
            targetDisplayKey: "",
            controllerHostId: effectiveControllerId,
            roleUpdatedAtMs: roleUpdatedAtMs
        )
        enqueueOutboundControlJSON(msgType: .kvmControlSync, value: payload)
    }

    private func handleIncomingRoleSync(_ payload: KvmControlSyncPayload) {
        let peerHostId = peerLink.pairedPeer?.peerHostId ?? peerLink.peerTopology?.hostId ?? ""
        let peerOs = peerLink.pairedPeer?.peerOs ?? peerLink.peerTopology?.os ?? "windows"
        let remoteControllerHostId = payload.controllerHostId ?? ""
        let remoteUpdatedAtMs = payload.roleUpdatedAtMs ?? 0

        let resolution = SoftKvmRoleSyncResolver.resolve(
            localHostId: peerLink.localHostId,
            localOs: "macos",
            localRole: role,
            localControllerHostId: controllerHostId,
            localUpdatedAtMs: roleUpdatedAtMs,
            peerHostId: peerHostId,
            peerOs: peerOs,
            remoteControllerHostId: remoteControllerHostId,
            remoteUpdatedAtMs: remoteUpdatedAtMs
        )

        let roleChanged = (resolution.nextLocalRole != role)
        let metaChanged = (resolution.nextControllerHostId != controllerHostId || resolution.nextUpdatedAtMs != roleUpdatedAtMs)

        if roleChanged && hasActiveSessionOrReverseDragState {
            emergencyReleaseAndReset(reason: "role_sync")
        }

        if roleChanged || metaChanged {
            role = resolution.nextLocalRole
            controllerHostId = resolution.nextControllerHostId
            roleUpdatedAtMs = resolution.nextUpdatedAtMs
            Config.softKvmRole = resolution.nextLocalRole
            Config.softKvmControllerHostId = resolution.nextControllerHostId
            Config.softKvmRoleUpdatedAtMs = resolution.nextUpdatedAtMs
            AppLogger.shared.info(
                "Soft KVM 角色对账更新: role=\(role.rawValue), controller=\(controllerHostId), ts=\(roleUpdatedAtMs), echo=\(resolution.shouldEchoRoleSync)",
                category: .peer
            )
        }

        if roleChanged {
            reconcileEventTap()
        }

        if resolution.shouldEchoRoleSync {
            sendRoleSyncToPeer()
        }
    }

    private func injectRemoteEvent(_ event: KvmInputEvent, nowMs: Int64) {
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
            let nextPos = clampToActiveLocalDisplays(CGPoint(
                x: injectedCursorPos.x + CGFloat(event.valX),
                y: injectedCursorPos.y + CGFloat(event.valY)
            ))
            injectedCursorPos = nextPos

            let moveType: CGEventType
            let dragButton: CGMouseButton
            if heldRemoteMouseButtons.contains(.left) {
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
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn
                )
                cg.post(tap: .cghidEventTap)
            }

            if isCalibrationSessionActive {
                calibrationController?.handleCursorMoved(cgPoint: nextPos, isRemoteInjected: true)
            } else {
                if overlay.hasActiveDragBadge {
                    // 同步更新受控端跨设备文件拖拽随行徽标位置
                    overlay.updateCursorPosition(cgPoint: nextPos)
                }
                // 驱动受控端窄带近边辉光（仅在 isRemoteCrossingActive / 返程武装时亮起）
                updateEdgeGlow(for: nextPos, fromEventTap: false, immediateHide: false)
            }

            if heldRemoteMouseButtons.contains(.left) && !isCalibrationSessionActive && !overlay.hasActiveRemoteDragOverlay {
                if controlledDragStartPoint == nil {
                    controlledDragStartPoint = nextPos
                }
                if !controlledDragThresholdMet, let start = controlledDragStartPoint {
                    let dist = hypot(Double(nextPos.x - start.x), Double(nextPos.y - start.y))
                    if dist >= 4.0 {
                        controlledDragThresholdMet = true
                        dragMonitor.onLocalDragThresholdMet(
                            gestureId: controlledDragGestureId,
                            isTriggerArmed: stateMachine.isCrossingArmedOnRemote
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

            let leavingSessionId = stateMachine.state.activeSessionId ?? 0
            let returnEffects = stateMachine.handleControlledCursorAt(
                nextPos,
                from: prevPos,
                delta: CGVector(dx: Double(event.valX), dy: Double(event.valY)),
                context: buildContext(),
                nowMs: nowMs,
                isLocalDragging: isControlledDragging,
                preserveLeftButtonInSweep: promotableControlledCandidate != nil
            )
            if !returnEffects.isEmpty {
                if !stateMachine.state.isControlledByPeer, let candidate = promotableControlledCandidate {
                    if let token = dragTokenAuthorizer?(candidate), !token.isEmpty {
                        // 受控端反向拖出：先将受控光标安全停泊到菜单栏顶边，再严格在 0x31 KvmCrossLeave 之前入队 0x2B(enter)
                        let safePark = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(
                            for: displayRectContaining(nextPos)
                        )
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
                            "受控端反向拖出跨过接缝，已先发 0x2B(enter) 并挂起源端拖拽: dragId=\(dragId), session=#\(leavingSessionId), items=\(candidate.itemCount)",
                            category: .peer
                        )
                    } else {
                        // 令牌签发失败兜底：补发左键抬起防止 Finder 拖拽粘滞
                        postSafeCancelSyntheticLeftUp(at: nextPos)
                    }
                    controlledDragStartPoint = nil
                    controlledDragThresholdMet = false
                    controlledDragGestureId = 0
                    resumedReverseSourceCandidate = nil
                    dragMonitor.cancelActiveGesture()
                }
                applyEffects(returnEffects)
            }

        case .mouseButton:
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
                // 多击计数（双击/三击判定：500ms 内且位移 <= 4pt）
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
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn
                )
                cg.post(tap: .cghidEventTap)
            }

        case .mouseWheel:
            guard let decoded = wheelAccumulator.decodeIncoming(
                wireX: event.valX,
                wireY: event.valY,
                isContinuous: event.isContinuousWheel
            ) else {
                return
            }
            let units: CGScrollEventUnit = decoded.usePixelUnits ? .pixel : .line
            if let cg = CGEvent(
                scrollWheelEvent2Source: injectedEventSource,
                units: units,
                wheelCount: 2,
                wheel1: decoded.deltaY,
                wheel2: decoded.deltaX,
                wheel3: 0
            ) {
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.flags = HidKeyMap.synthesizeEventFlags(
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn
                )
                cg.post(tap: .cghidEventTap)
            }

        case .keyEvent:
            let hidUsage = event.code
            if isCalibrationSessionActive && hidUsage == HidKeyMap.Usage.escape {
                return
            }
            guard let keyCode = HidKeyMap.cgKeyCode(for: hidUsage) else { return }
            let isDown = event.isKeyDown
            let isRepeat = event.isKeyRepeat

            if HidKeyMap.isModifier(hidUsage) {
                if isDown {
                    heldRemoteHidModifiers.insert(hidUsage)
                } else {
                    heldRemoteHidModifiers.remove(hidUsage)
                }
                if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: isDown) {
                    cg.type = .flagsChanged
                    cg.flags = HidKeyMap.applyingSynthesizedFlags(
                        to: cg.flags,
                        heldHidModifiers: heldRemoteHidModifiers,
                        capsLockOn: remoteCapsLockOn,
                        forKeyCode: keyCode
                    )
                    cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                    cg.post(tap: .cghidEventTap)
                }
                return
            }

            if hidUsage == HidKeyMap.Usage.capsLock && isDown && !isRepeat {
                remoteCapsLockOn.toggle()
            }

            if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: isDown) {
                cg.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: cg.flags,
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn,
                    forKeyCode: keyCode
                )
                if isDown,
                   let chars = HidKeyMap.translatePrintableUnicode(
                       for: keyCode,
                       heldHidModifiers: heldRemoteHidModifiers,
                       capsLockOn: remoteCapsLockOn
                   ) {
                    cg.keyboardSetUnicodeString(stringLength: chars.count, unicodeString: chars)
                }
                if isRepeat {
                    cg.setIntegerValueField(.keyboardEventAutorepeat, value: 1)
                }
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.post(tap: .cghidEventTap)
            }
        }
    }

    private func executeLocalKeyUpSweep(keys: [UInt16], buttons: [UInt16]) {
        // 先释放鼠标键，再释放普通键，最后释放修饰键（keys 已由 KeyUpSweepTracker 按此顺序排列）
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
                    cg.post(tap: .cghidEventTap)
                }
            }
        }

        for hidUsage in keys {
            guard let keyCode = HidKeyMap.cgKeyCode(for: hidUsage) else { continue }
            let isMod = HidKeyMap.isModifier(hidUsage)
            if isMod {
                heldRemoteHidModifiers.remove(hidUsage)
            }
            if let cg = CGEvent(keyboardEventSource: injectedEventSource, virtualKey: keyCode, keyDown: false) {
                if isMod {
                    cg.type = .flagsChanged
                }
                cg.flags = HidKeyMap.applyingSynthesizedFlags(
                    to: cg.flags,
                    heldHidModifiers: heldRemoteHidModifiers,
                    capsLockOn: remoteCapsLockOn,
                    forKeyCode: keyCode
                )
                cg.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
                cg.post(tap: .cghidEventTap)
            }
        }

        heldRemoteHidModifiers.removeAll()
        heldRemoteMouseButtons.removeAll()
    }

    // MARK: - 状态机 Effect 执行与定时器调度

    private func applyEffects(_ effects: [SoftKvmEffect], fromEventTap: Bool = false) {
        let oldState = lastObservedState
        let newState = stateMachine.state
        let stateChanged = (oldState != newState)
        let enteredCrossed = !oldState.isCrossedToPeer && newState.isCrossedToPeer
        let exitedCrossed = oldState.isCrossedToPeer && !newState.isCrossedToPeer

        if enteredCrossed || exitedCrossed {
            recentlyAppearedLocalDisplayKeyInCrossed = nil
        }
        if newState != .locked {
            pendingSwitchFocusHandoff = nil
        }

        if stateChanged {
            lastObservedState = newState
            if oldState.isControlledByPeer && !newState.isControlledByPeer {
                heldRemoteHidModifiers.removeAll()
                heldRemoteMouseButtons.removeAll()
                remoteCapsLockOn = false
                controlledDragStartPoint = nil
                controlledDragThresholdMet = false
                controlledDragGestureId = 0
                resumedReverseSourceCandidate = nil
                if isCalibrationSessionActive, calibrationController?.isSeamDragging == true {
                    _ = calibrationController?.handleLeftMouseUp(isRemoteInjected: true)
                }
                if fromEventTap {
                    DispatchQueue.main.async { [weak self] in
                        self?.overlay.clearRemoteDragOverlay()
                        self?.overlay.setLocalDragOverlay(.none)
                        self?.onControlledSessionEnded?()
                    }
                } else {
                    overlay.clearRemoteDragOverlay()
                    overlay.setLocalDragOverlay(.none)
                    onControlledSessionEnded?()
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
            if !firstFrameSamplesLogged, let sid = firstFrameSamplesSessionId ?? oldState.activeSessionId,
               (!firstFrameSamples.isEmpty || !firstWireMoves.isEmpty) {
                exitTelemetryLogs.append(formatFirstFramesSummary(
                    sessionId: sid,
                    rawFrames: firstFrameSamples,
                    wireMoves: firstWireMoves
                ))
            }
            firstFrameSamplesSessionId = nil
            firstFrameSamples.removeAll(keepingCapacity: true)
            firstWireMoves.removeAll(keepingCapacity: true)
            firstFrameSamplesLogged = false
            exitTelemetryLogs.append(contentsOf: finalizeCrossedTelemetry(exitingSessionId: oldState.activeSessionId))
        }

        var deferredOverlay: (mode: SoftKvmOverlayMode, cursor: CGPoint)?
        var deferredHudEvents: [SoftKvmEffect] = []
        var capturedAnchorCenter: CGPoint?
        var capturedCrossEnterPayload: KvmCrossEnterPayload?

        if enteredCrossed || exitedCrossed {
            if pollingController.applyPendingOnSessionBoundary() != nil {
                applyActivePollingWindow(fromEventTap: fromEventTap)
            } else {
                mouseCoalescer.setWindowMs(pollingController.activeWindowMs)
                if pollingController.activeWindowMs == 0.0 && !wheelCoalescer.hasPending {
                    disarmCoalesceTimer()
                }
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
                    resetAndHideEdgeGlow(fromEventTap: fromEventTap, immediateHide: true)
                }
                let cursor: CGPoint
                if stateMachine.state.isControlledByPeer {
                    cursor = injectedCursorPos
                } else {
                    cursor = lastLocalCursorPoint != .zero ? lastLocalCursorPoint : currentCursorCGPoint()
                }
                if fromEventTap {
                    deferredOverlay = (mode, cursor)
                } else {
                    overlayApplyGeneration &+= 1
                    overlay.apply(mode: mode, cursorCGPoint: cursor)
                    if case .armedLocal = mode {
                        updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
                    } else if case .armedRemoteReturn = mode {
                        updateEdgeGlow(for: cursor, fromEventTap: false, immediateHide: false)
                    }
                }

            case .captureLocalInput(let anchorCenter):
                capturedAnchorCenter = anchorCenter
                captureLocalCursor(
                    anchorCenter: anchorCenter,
                    useMenuBarSafeParking: promotedDragCandidate != nil
                )

            case .releaseLocalInput(let warpTo):
                let preserveDrag = preserveLocalDragOnNextRestore
                preserveLocalDragOnNextRestore = false
                restoreLocalCursorSafely(warpTo: warpTo, preservingActiveLocalDrag: preserveDrag)

            case .warpLocalCursor(let target):
                let clamped = clampToActiveLocalDisplays(target)
                injectedCursorPos = clamped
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
                    enqueueOutboundControlBinary(msgType: .kvmInputBatch, payload: encoded)
                }

            case .sendKeyUpSweep(let payload):
                enqueueOutboundControlJSON(msgType: .kvmKeyUpSweep, value: payload)

            case .sendControlSync(let payload):
                let wirePayload: KvmControlSyncPayload
                if payload.action == KvmControlSyncPayload.actionCrossingModeSync
                    || payload.action == KvmControlSyncPayload.actionCrossingModeReject
                {
                    let wallNow = PeerLayoutEngine.currentEpochMs()
                    let monotonicWall = max(wallNow, lastOutboundCrossingEpochMs + 1)
                    lastOutboundCrossingEpochMs = monotonicWall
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
                        pollingHz: (effectiveRole == .controller && payload.action == KvmControlSyncPayload.actionCrossingModeSync)
                            ? pollingController.activeTier.nominalHz
                            : payload.pollingHz
                    )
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
        }

        var enterSnapshot: CrossedEntrySnapshot?
        if enteredCrossed, case .crossedToPeer(let newSessionId) = newState {
            let nowUptime = ProcessInfo.processInfo.systemUptime
            telemetryTracker.reset()
            keepalivePumpBox.resetSendTelemetry()
            telemetrySessionId = newSessionId
            telemetrySessionStartUptime = nowUptime
            telemetryWindowStartUptime = nowUptime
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
                pollingTierLabel: pollingController.activeTier.rawValue,
                cursorHideBalance: cursorHideBalanceCount,
                crossCursor: pendingCrossOriginCursor ?? capturedAnchorCenter ?? lastLocalCursorPoint,
                crossDelta: pendingCrossOriginDelta,
                exitAnchor: capturedAnchorCenter,
                enterPayload: capturedCrossEnterPayload,
                assocErrRaw: lastAssociateErrorRaw
            )
        }

        if fromEventTap {
            // CRITICAL: 绝不在 CGEventTap 同步回调栈内执行 AppKit NSPanel orderOut/orderFront、TCC AXIsProcessTrusted XPC、
            // ProcessInfo.beginActivity 或 os_log 阻塞操作；全部推迟到下一个主 RunLoop 周期，消除跨入瞬间 29~59ms 回调慢帧。
            var overlayGen: UInt64 = 0
            if deferredOverlay != nil {
                overlayApplyGeneration &+= 1
                overlayGen = overlayApplyGeneration
            }
            let needsTapReconcile = stateChanged && (effectiveRole == .controlled || eventTap == nil)
            let snapshotToLog = enterSnapshot
            let exitLogsToEmit = exitTelemetryLogs
            let hudEventsToEmit = deferredHudEvents
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                if stateChanged {
                    if self.currentState != self.stateMachine.state {
                        self.currentState = self.stateMachine.state
                    }
                    AppLogger.shared.info("Soft KVM 状态切换: \(oldState.logLabel) -> \(newState.logLabel)", category: .peer)
                }
                self.syncPublishedToggleFlags()
                if let snapshotToLog {
                    self.logCrossedEntrySnapshot(snapshotToLog)
                }
                for line in exitLogsToEmit {
                    AppLogger.shared.info(line, category: .peer)
                }
                if let pending = deferredOverlay, self.overlayApplyGeneration == overlayGen {
                    self.overlay.apply(mode: pending.mode, cursorCGPoint: pending.cursor)
                    if case .armedLocal = pending.mode {
                        self.updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
                    } else if case .armedRemoteReturn = pending.mode {
                        self.updateEdgeGlow(for: pending.cursor, fromEventTap: false, immediateHide: false)
                    }
                }
                for hudEffect in hudEventsToEmit {
                    self.presentKvmHudEffect(hudEffect)
                }
                self.reconcileActiveSessionTimers()
                if needsTapReconcile {
                    self.reconcileEventTap()
                }
            }
            return
        }

        if stateChanged {
            currentState = newState
            AppLogger.shared.info("Soft KVM 状态切换: \(oldState.logLabel) -> \(newState.logLabel)", category: .peer)
        }
        syncPublishedToggleFlags()
        if let enterSnapshot {
            logCrossedEntrySnapshot(enterSnapshot)
        }
        for line in exitTelemetryLogs {
            AppLogger.shared.info(line, category: .peer)
        }
        reconcileActiveSessionTimers()
        if stateChanged && (effectiveRole == .controlled || eventTap == nil) {
            reconcileEventTap()
        }
    }

    private func captureLocalCursor(anchorCenter: CGPoint, useMenuBarSafeParking: Bool = false) {
        cursorReassertWorkItem?.cancel()
        cursorReassertWorkItem = nil

        let safeAnchor = clampToActiveLocalDisplays(anchorCenter)
        capturedAnchorCenter = safeAnchor
        lastLocalCursorPoint = safeAnchor
        mouseCoalescer.reset()
        wheelCoalescer.reset()
        wheelAccumulator.reset()
        disarmCoalesceTimer()
        forwardedRemoteKeyCodes.removeAll()

        // 跨设备文件拖拽期间必须停泊在菜单栏顶边安全点 (displayMinX + 2, displayMinY)，避免悬浮在访达/桌面文件夹上触发弹簧文件夹；
        // 常规跨屏原地隐藏停泊（严禁调用 CGWarpMouseCursorPosition 瞬移到屏幕中心，彻底杜绝 macOS 后台向首帧注入 (park - cross) 跳变位移与 20~43ms 跨入卡顿）。
        let preWarpOrigin = pendingCrossOriginCursor ?? safeAnchor
        let hiddenParkingPoint: CGPoint
        if useMenuBarSafeParking {
            hiddenParkingPoint = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(
                for: displayRectContaining(safeAnchor)
            )
        } else {
            hiddenParkingPoint = safeAnchor
        }
        lastParkingPoint = hiddenParkingPoint
        lastObservedCrossedCursorLocation = preWarpOrigin
        postWarpDeltaFilter.reset()
        nonDragDriftReassertCount = 0
        droppedPostWarpFrameCount = 0
        cursorDriftGuard.markCaptured(atUptime: ProcessInfo.processInfo.systemUptime)
        lastCursorDriftLogUptime = 0

        combinedSessionEventSource?.localEventsSuppressionInterval = 0
        hidSystemEventSource?.localEventsSuppressionInterval = 0
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        lastAssociateErrorRaw = CGAssociateMouseAndMouseCursorPosition(0).rawValue
        isMouseDissociated = true
        if useMenuBarSafeParking {
            warpCrossedCursorSafely(to: hiddenParkingPoint, from: preWarpOrigin)
        } else {
            enterWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
        }
        if cursorHideBalanceCount == 0 {
            if CGDisplayHideCursor(CGMainDisplayID()) == .success {
                cursorHideBalanceCount = 1
            }
        }
    }

    private func warpCrossedCursorSafely(to target: CGPoint, from preWarpPoint: CGPoint?) {
        let origin = preWarpPoint ?? lastObservedCrossedCursorLocation ?? currentCursorCGPoint()
        lastParkingPoint = target
        CGWarpMouseCursorPosition(target)
        let warpNs = DispatchTime.now().uptimeNanoseconds
        enterWarpTimestampNs = warpNs
        postWarpDeltaFilter.arm(from: origin, to: target, warpTimestampNs: warpNs)
        lastObservedCrossedCursorLocation = target
    }

    private func reassertCrossedCursorCapture(warpTo: CGPoint?) {
        combinedSessionEventSource?.localEventsSuppressionInterval = 0
        hidSystemEventSource?.localEventsSuppressionInterval = 0
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        CGAssociateMouseAndMouseCursorPosition(0)
        isMouseDissociated = true
        if let warpTo {
            warpCrossedCursorSafely(to: warpTo, from: lastObservedCrossedCursorLocation)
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
    }

    /// CRITICAL CURSOR SAFETY：无论任何原因离开跨屏态，无条件恢复鼠标与光标位置绑定并解除隐藏。
    private func restoreLocalCursorSafely(warpTo: CGPoint?, preservingActiveLocalDrag: Bool = false) {
        cursorReassertWorkItem?.cancel()
        cursorReassertWorkItem = nil
        cursorDriftGuard.reset()
        postWarpDeltaFilter.reset()
        lastObservedCrossedCursorLocation = nil
        nonDragDriftReassertCount = 0

        mouseCoalescer.reset()
        wheelCoalescer.reset()
        wheelAccumulator.reset()
        disarmCoalesceTimer()
        suppressedToggleKeyCodes.removeAll()
        forwardedRemoteKeyCodes.removeAll()
        if !preservingActiveLocalDrag {
            localDragStartPoint = nil
            localDragThresholdMet = false
        }
        stateMachine.resetLocalDragSeamHysteresis()

        let wasDissociated = isMouseDissociated
        MacBackgroundCursorBridge.enableBackgroundCursorControl()
        CGAssociateMouseAndMouseCursorPosition(1)
        isMouseDissociated = false
        let restorePoint = warpTo ?? (wasDissociated ? capturedAnchorCenter : nil)
        if let restorePoint {
            let clamped = clampToActiveLocalDisplays(restorePoint)
            CGWarpMouseCursorPosition(clamped)
            returnWarpTimestampNs = DispatchTime.now().uptimeNanoseconds
            lastLocalCursorPoint = clamped
        }
        if calibrationDragCursorHidden {
            CGDisplayShowCursor(CGMainDisplayID())
            calibrationDragCursorHidden = false
        }
        while cursorHideBalanceCount > 0 {
            CGDisplayShowCursor(CGMainDisplayID())
            cursorHideBalanceCount -= 1
        }
    }

    private func emergencyReleaseAndReset(reason: String) {
        pendingSwitchFocusHandoff = nil
        abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: reason == "app_terminate")
        abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
        abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: reason == "app_terminate")
        let effects = stateMachine.handleDisconnectOrSystemInterrupt(reason: reason, nowMs: currentUptimeMs())
        applyEffects(effects)
        cachedActiveSeams = []
        resetAndHideEdgeGlow(fromEventTap: false, immediateHide: true)
        overlay.clearRemoteDragOverlay()
        overlay.setLocalDragOverlay(.none)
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
    /// 1. 保持停泊在菜单栏顶边安全点 `(displayMinX + 2, displayMinY)` 防触发弹簧文件夹；
    /// 2. 使用 `.privateState` 事件源注入净空 `flags = []` 的 `kVK_Escape`（带自注入魔数 `0x4D494453`）；
    /// 3. `+12ms` 后在同一安全停泊点补发净空 `flags = []` 的合成 `leftMouseUp` 干净结束拖拽会话（源端文件 100% 留原位）。
    private func scheduleAtomicSourceDragCancelSequence(
        fromEventTap: Bool,
        synchronous: Bool,
        explicitParkPoint: CGPoint? = nil
    ) {
        sourceDragCancelGeneration &+= 1
        let gen = sourceDragCancelGeneration
        let safePark = explicitParkPoint ?? DeferredSourceDragStateMachine.safeMenuBarParkingPoint(
            for: displayRectContaining(capturedAnchorCenter)
        )

        if synchronous {
            postSafeCancelEscape(at: safePark)
            usleep(12_000)
            postSafeCancelSyntheticLeftUp(at: safePark)
            return
        }

        let runSequence: @MainActor () -> Void = { [weak self] in
            guard let self, self.sourceDragCancelGeneration == gen else { return }
            self.postSafeCancelEscape(at: safePark)
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(12)) { [weak self] in
                guard let self, self.sourceDragCancelGeneration == gen else { return }
                self.postSafeCancelSyntheticLeftUp(at: safePark)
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

    private func postSafeCancelEscape(at safePark: CGPoint) {
        MacBackgroundCursorBridge.clearLocalEventSuppressionInterval()
        if stateMachine.state.isCrossedToPeer {
            warpCrossedCursorSafely(to: safePark, from: lastObservedCrossedCursorLocation)
        } else {
            lastParkingPoint = safePark
            CGWarpMouseCursorPosition(safePark)
        }

        let source = injectedEventSource
        if let escDown = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_Escape), keyDown: true) {
            escDown.flags = []
            escDown.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            escDown.post(tap: .cghidEventTap)
        }
        if let escUp = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_Escape), keyDown: false) {
            escUp.flags = []
            escUp.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
            escUp.post(tap: .cghidEventTap)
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
            upEvent.post(tap: .cghidEventTap)
        }
    }

    // MARK: - 活跃会话定时器（独立高优先级严格 GCD 保活泵 + 防 App Nap 低延迟令牌，Locked 态 0% CPU 占用）

    private func syncOutboundKeepaliveBox() {
        guard case .crossedToPeer(let sessionId) = stateMachine.state else {
            keepalivePumpBox.update(encodedKeepalive: nil)
            return
        }
        var flags: KvmBatchFlags = [.keepalive]
        if swapCmdCtrl {
            flags.insert(.swapCmdCtrl)
        }
        if stateMachine.isEffectiveCrossingArmedOnRemote {
            flags.insert(.crossingArmedOnRemote)
        }
        let batch = KvmInputBatch(sessionId: sessionId, flags: flags, events: [])
        keepalivePumpBox.update(encodedKeepalive: try? KvmInputBatchCodec.encode(batch))
    }

    private func reconcileActiveSessionTimers() {
        let needsCoalesce = stateMachine.state.isCrossedToPeer
        let needsHeartbeat = (stateMachine.state != .locked)
            || suspendedReverseSourceDragSM.isSuspended
            || reverseInboundDragSM.hasPendingSession

        if needsHeartbeat && sessionActivityToken == nil {
            sessionActivityToken = ProcessInfo.processInfo.beginActivity(
                options: [.userInitiated, .latencyCritical],
                reason: "MiDisplay Soft KVM Active Session"
            )
        } else if !needsHeartbeat, let token = sessionActivityToken {
            ProcessInfo.processInfo.endActivity(token)
            sessionActivityToken = nil
        }

        if !needsCoalesce, let timer = coalesceTimer {
            timer.cancel()
            coalesceTimer = nil
            coalesceTimerDeadlineMs = nil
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

        if needsHeartbeat && heartbeatTimer == nil {
            let timer = DispatchSource.makeTimerSource(flags: .strict, queue: .main)
            timer.schedule(deadline: .now() + .milliseconds(50), repeating: .milliseconds(50), leeway: .milliseconds(5))
            timer.setEventHandler { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleSessionHeartbeatTick()
                }
            }
            timer.resume()
            heartbeatTimer = timer
        } else if !needsHeartbeat, let timer = heartbeatTimer {
            timer.cancel()
            heartbeatTimer = nil
        }
    }

    private func stopActiveSessionTimers() {
        keepalivePumpBox.update(encodedKeepalive: nil)
        coalesceTimer?.cancel()
        coalesceTimer = nil
        coalesceTimerDeadlineMs = nil
        backgroundKeepaliveTimer?.cancel()
        backgroundKeepaliveTimer = nil
        heartbeatTimer?.cancel()
        heartbeatTimer = nil
        if let token = sessionActivityToken {
            ProcessInfo.processInfo.endActivity(token)
            sessionActivityToken = nil
        }
    }

    /// 按需精确单次对齐调度尾包刷新定时器：
    /// - 仅在 `mouseCoalescer` 或 `wheelCoalescer` 存在缓冲尾包时按 `remainingDelayMs` 安排单次 `DispatchSourceTimer`（`leeway: 100µs`）；
    /// - 缓冲已清空时立刻 disarm，彻底消除常驻 2ms 周期定时器随机相位锁相拍频（4ms/6ms 交替）与空闲空转。
    private func scheduleCoalescedFlushIfNeeded(nowMsDouble: Double) {
        guard stateMachine.state.isCrossedToPeer else {
            disarmCoalesceTimer()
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
            disarmCoalesceTimer()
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
            let created = DispatchSource.makeTimerSource(flags: .strict, queue: .main)
            created.setEventHandler { [weak self] in
                MainActor.assumeIsolated {
                    self?.flushMouseCoalescerIfDue()
                }
            }
            created.resume()
            coalesceTimer = created
            timer = created
        }

        let delayUs = max(250, Int((scheduleDelayMs * 1000.0).rounded()))
        timer.schedule(deadline: .now() + .microseconds(delayUs), repeating: .never, leeway: .microseconds(100))
        coalesceTimerDeadlineMs = targetDeadlineMs
    }

    private func disarmCoalesceTimer() {
        guard coalesceTimerDeadlineMs != nil else { return }
        coalesceTimer?.schedule(deadline: .distantFuture, repeating: .never)
        coalesceTimerDeadlineMs = nil
    }

    private func flushMouseCoalescerIfDue() {
        coalesceTimerDeadlineMs = nil
        guard stateMachine.state.isCrossedToPeer else { return }
        let nowDouble = currentUptimeMsDouble()
        var outEvents: [KvmInputEvent] = []
        var flushedMouse = false
        if let coalescedMove = mouseCoalescer.flushIfDue(atMs: nowDouble) {
            outEvents.append(.mouseMove(dx: coalescedMove.dx, dy: coalescedMove.dy))
            flushedMouse = true
        }
        if let coalescedWheel = wheelCoalescer.flushIfDue(atMs: nowDouble) {
            outEvents.append(.mouseWheel(
                dx: coalescedWheel.wireX,
                dy: coalescedWheel.wireY,
                isContinuous: coalescedWheel.isContinuous
            ))
        }
        if !outEvents.isEmpty {
            transmitInputEvents(
                outEvents,
                nowMs: currentUptimeMs(),
                nowMsDouble: nowDouble,
                mouseFlushSource: flushedMouse ? .timer : nil
            )
        }
        scheduleCoalescedFlushIfNeeded(nowMsDouble: nowDouble)
    }

    private func handleSessionHeartbeatTick() {
        let nowMs = currentUptimeMs()
        let prevState = stateMachine.state
        let effects = stateMachine.tick(nowMs: nowMs, context: buildContext())
        if !effects.isEmpty {
            let newState = stateMachine.state
            if (prevState.isCrossedToPeer || prevState.isControlledByPeer)
                && !newState.isCrossedToPeer
                && !newState.isControlledByPeer {
                cursorReassertWorkItem?.cancel()
                cursorReassertWorkItem = nil
                recentlyAppearedLocalDisplayKeyInCrossed = nil
                abortActiveOutboundDragIfNeeded(fromEventTap: false, synchronous: false)
                abortActiveReverseInboundDragIfNeeded(fromEventTap: false)
                abortSuspendedReverseSourceDragIfNeeded(fromEventTap: false, synchronous: false)
            }
            applyEffects(effects)
        }
        if suspendedReverseSourceDragSM.isSuspended {
            let timeoutEffects = suspendedReverseSourceDragSM.checkTimeout(nowMs: nowMs)
            if !timeoutEffects.isEmpty {
                AppLogger.shared.warning(
                    "受控端挂起反向拖拽超时（30s 或等待 0x30 超过 1.5s），已自动吊销令牌并安全取消防卡死",
                    category: .peer
                )
                executeSuspendedReverseSourceDragEffects(timeoutEffects, fromEventTap: false)
            }
        }
        if reverseInboundDragSM.expirePendingIfNeeded(nowMs: nowMs) {
            reconcileActiveSessionTimers()
        }
        drainAndFeedSendDurationSamples()
        if pollingController.applyPendingIfIdle(nowMs: nowMs) != nil {
            applyActivePollingWindow(fromEventTap: false)
        }
        emitPeriodicTelemetryIfDue()
    }

    // MARK: - Toggle 状态同步、HUD 通知、窄带近边辉光与全自动三档回报率

    private func syncPublishedToggleFlags() {
        let nextCrossingActive = stateMachine.isCrossingToggleActive || stateMachine.isRemoteCrossingActive
        let nextLockedOnPeer = stateMachine.isCursorLockedOnPeer
        if isCrossingActive != nextCrossingActive {
            isCrossingActive = nextCrossingActive
        }
        if isCursorLockedOnPeer != nextLockedOnPeer {
            isCursorLockedOnPeer = nextLockedOnPeer
        }
    }

    private func presentKvmHudEffect(_ effect: SoftKvmEffect) {
        guard !isCalibrationSessionActive else { return }
        switch effect {
        case .notifyCrossingModeChanged(let active, let cursorLockedOnPeer, let reason):
            if active {
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已激活",
                    subtitle: nil,
                    active: true,
                    isWarning: false
                )
            } else {
                let subtitle: String?
                if cursorLockedOnPeer {
                    subtitle = "光标已锁定在 \(lockedPeerDisplayName)"
                } else if reason == "peer_disconnected" {
                    subtitle = "对端已断开连接"
                } else if reason == "no_active_peer_display" {
                    subtitle = "对端无活跃屏幕"
                } else if reason == "no_overlapping_seam" {
                    subtitle = "未配置相邻重叠边"
                } else {
                    subtitle = nil
                }
                InputSwitchHUD.shared.showKvmCrossingStatus(
                    title: "MiDisplay 跨屏已关闭",
                    subtitle: subtitle,
                    active: false,
                    isWarning: false
                )
            }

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
                subtitle = "仅主控端可切换跨屏模式"
            }
            InputSwitchHUD.shared.showKvmCrossingStatus(
                title: "无法激活跨屏",
                subtitle: subtitle,
                active: false,
                isWarning: true
            )

        case .notifyEmergencyReclaim(let reason):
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
            let subtitle: String
            switch reason {
            case "emergency_reclaim", "manual_reclaim", "controlled_idle_preempt":
                subtitle = "已收回光标至主控端"
            case "peer_disconnected":
                subtitle = "对端已断开连接"
            case "peer_no_active_display", "local_no_active_display":
                subtitle = "对端无活跃屏幕"
            case "watchdog_timeout":
                subtitle = "连接超时，已收回光标至主控端"
            default:
                subtitle = "已收回光标至主控端"
            }
            InputSwitchHUD.shared.showKvmCrossingStatus(
                title: "MiDisplay 跨屏已关闭",
                subtitle: subtitle,
                active: false,
                isWarning: false
            )

        default:
            break
        }
    }

    private func handleLinkDiagnosticsUpdated(_ report: PeerLinkDiagnosticReport) {
        let nowMs = currentUptimeMs()
        let input = KvmLinkPollingInput(report: report, nowMs: nowMs)
        let changed = pollingController.evaluate(input: input)
        if changed {
            applyActivePollingWindow(fromEventTap: false)
        }
    }

    private func drainAndFeedSendDurationSamples() {
        let samples = keepalivePumpBox.drainSendDurationSamples()
        guard !samples.isEmpty else { return }
        var downgraded = false
        for sample in samples {
            if pollingController.recordSendDuration(ms: sample.ms, nowMs: sample.nowMs) {
                downgraded = true
            }
        }
        if downgraded {
            applyActivePollingWindow(fromEventTap: false)
        }
    }

    private static func isValidPollingRateHz(_ hz: Int) -> Bool {
        hz == 250 || hz == 500 || hz == 1000
    }

    private func syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: Bool, fromEventTap: Bool) {
        let localHz = pollingController.activeTier.nominalHz
        let isControlledSide = (effectiveRole == .controlled || stateMachine.state.isControlledByPeer)
        let displayHz = (isControlledSide ? remoteAuthoritativePollingHz : nil) ?? localHz
        let shouldBroadcast = (effectiveRole == .controller)
            && peerLink.isConnected
            && (forceBroadcast || localHz != lastBroadcastControllerPollingHz)

        let applyUpdates = { [weak self] in
            guard let self else { return }
            if self.effectiveMousePollingHz != displayHz {
                self.effectiveMousePollingHz = displayHz
            }
            if shouldBroadcast {
                self.lastBroadcastControllerPollingHz = localHz
                let wallNow = PeerLayoutEngine.currentEpochMs()
                let monotonicWall = max(wallNow, self.lastOutboundCrossingEpochMs + 1)
                self.lastOutboundCrossingEpochMs = monotonicWall
                self.enqueueOutboundControlJSON(
                    msgType: .kvmControlSync,
                    value: KvmControlSyncPayload(
                        sessionId: self.stateMachine.state.activeSessionId ?? 0,
                        action: KvmControlSyncPayload.actionPollingRateSync,
                        targetDisplayKey: "",
                        epochMs: monotonicWall,
                        pollingHz: localHz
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

    private func applyActivePollingWindow(fromEventTap: Bool) {
        let windowMs = pollingController.activeWindowMs
        mouseCoalescer.setWindowMs(windowMs)
        if windowMs == 0.0 && !wheelCoalescer.hasPending {
            disarmCoalesceTimer()
        }
        syncEffectivePollingHzAndBroadcastIfNeeded(forceBroadcast: false, fromEventTap: fromEventTap)
        let tierLabel = pollingController.activeTier.rawValue
        let reason = pollingController.lastTransitionReason
        let logMsg = String(format: "Soft KVM 回报率切档: tier=%@ (window=%.1fms, reason=%@)", tierLabel, windowMs, reason)
        if fromEventTap {
            DispatchQueue.main.async {
                AppLogger.shared.info(logMsg, category: .peer)
            }
        } else {
            AppLogger.shared.info(logMsg, category: .peer)
        }
    }

    private func updateEdgeGlow(for cursor: CGPoint, fromEventTap: Bool, immediateHide: Bool) {
        let isGlowAllowed: Bool
        if isCalibrationSessionActive {
            isGlowAllowed = false
        } else if stateMachine.state == .armedLocal {
            isGlowAllowed = stateMachine.isCrossingToggleActive
        } else if stateMachine.state.isControlledByPeer {
            if stateMachine.lastCrossingSyncEpochMs > 0 {
                isGlowAllowed = stateMachine.isRemoteCrossingActive
            } else {
                isGlowAllowed = stateMachine.isRemoteCrossingActive || stateMachine.isCrossingArmedOnRemote
            }
        } else {
            isGlowAllowed = false
        }

        if isGlowAllowed && cachedActiveSeams.isEmpty {
            cachedActiveSeams = SoftKvmStateMachine.resolveActiveSeams(context: buildContext())
        }

        let evaluated = SoftKvmEdgeGlowEvaluator.evaluate(
            cursor: cursor,
            seams: cachedActiveSeams,
            isGlowAllowed: isGlowAllowed,
            activeSeamId: lastDispatchedGlowSeamId
        )

        let alphaBucket = evaluated.isVisible ? Int((evaluated.alpha / 0.02).rounded()) : 0
        let changed = (evaluated.isVisible != lastDispatchedGlowVisible)
            || (evaluated.seamId != lastDispatchedGlowSeamId)
            || (alphaBucket != lastDispatchedGlowAlphaBucket)
            || (immediateHide && lastDispatchedGlowVisible)
        guard changed else { return }

        lastDispatchedGlowVisible = evaluated.isVisible
        lastDispatchedGlowSeamId = evaluated.seamId
        lastDispatchedGlowAlphaBucket = alphaBucket

        let quantizedAlpha = evaluated.isVisible ? min(1.0, max(0.0, Double(alphaBucket) * 0.02)) : 0.0
        let quantizedGlow = SoftKvmEdgeGlowState(
            isVisible: evaluated.isVisible && quantizedAlpha > 0.001,
            seam: evaluated.seam,
            seamId: evaluated.seamId,
            alpha: quantizedAlpha,
            perpendicularDistancePt: evaluated.perpendicularDistancePt
        )

        edgeGlowDispatchGeneration &+= 1
        let expectedGen = edgeGlowDispatchGeneration
        if fromEventTap {
            DispatchQueue.main.async { [weak self] in
                guard let self, self.edgeGlowDispatchGeneration == expectedGen else { return }
                self.overlay.applyEdgeGlow(quantizedGlow, immediateHide: immediateHide)
            }
        } else {
            overlay.applyEdgeGlow(quantizedGlow, immediateHide: immediateHide)
        }
    }

    private func resetAndHideEdgeGlow(fromEventTap: Bool, immediateHide: Bool) {
        let wasVisible = lastDispatchedGlowVisible
        lastDispatchedGlowVisible = false
        lastDispatchedGlowSeamId = nil
        lastDispatchedGlowAlphaBucket = 0
        edgeGlowDispatchGeneration &+= 1
        let expectedGen = edgeGlowDispatchGeneration
        guard wasVisible || !fromEventTap else { return }
        if fromEventTap {
            DispatchQueue.main.async { [weak self] in
                guard let self, self.edgeGlowDispatchGeneration == expectedGen else { return }
                self.overlay.applyEdgeGlow(.hidden, immediateHide: immediateHide)
            }
        } else {
            overlay.applyEdgeGlow(.hidden, immediateHide: immediateHide)
        }
    }

    // MARK: - 内部工具方法

    /// 仅在 HID 层级 Tap 下依赖 `CGEventTap` 回调中纯硬件鼠标事件（`eventSourceUnixProcessID == 0`）自带的 `event.flags`
    /// 清洗本地遗漏抬起的修饰键，防止 Session Tap 退化模式下误判，且绝不调用 `CGEventSource.flagsState(.hidSystemState)`。
    private func reconcileModifiersFromHardwareMouseEvent(_ event: CGEvent, cursor: CGPoint, fromEventTap: Bool = false) {
        guard currentTapLocationLabel == "HID" else { return }
        let hasTrackedMods = (localModifierFlags.rawValue & Self.standardModifierMask) != 0
        guard hasTrackedMods else { return }
        guard event.getIntegerValueField(.eventSourceUnixProcessID) == 0 else { return }
        reconcileModifiers(against: event.flags, cursor: cursor, fromEventTap: fromEventTap)
    }

    /// 当 `CGEventTap` 因 `timeout` / `userInput` 被系统短暂暂停后恢复时，
    /// 主动以 `.combinedSessionState`（仅需辅助功能权限）做一次修饰键对账，防止停摆期内丢失修饰键抬起。
    private func reconcileModifiersAfterTapRecovery() {
        let sessionFlags = CGEventSource.flagsState(.combinedSessionState)
        let cursor = stateMachine.state.isCrossedToPeer ? capturedAnchorCenter : currentCursorCGPoint()
        reconcileModifiers(against: sessionFlags, cursor: cursor, fromEventTap: true)
    }

    private func reconcileModifiers(against referenceFlags: CGEventFlags, cursor _: CGPoint, fromEventTap _: Bool) {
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
                flushPendingMouseDeltaAndTransmit(
                    additional: syntheticRemoteUps,
                    nowMs: currentUptimeMs(),
                    nowMsDouble: currentUptimeMsDouble()
                )
            }
        }
    }

    private func flushPendingMouseDeltaAndTransmit(
        additional: [KvmInputEvent],
        nowMs: Int64,
        nowMsDouble: Double? = nil
    ) {
        let effectiveNowDouble = nowMsDouble ?? currentUptimeMsDouble()
        var events: [KvmInputEvent] = []
        var flushedMouse = false
        if let pendingMove = mouseCoalescer.flush(atMs: effectiveNowDouble) {
            events.append(.mouseMove(dx: pendingMove.dx, dy: pendingMove.dy))
            flushedMouse = true
        }
        if let pendingWheel = wheelCoalescer.flush() {
            events.append(.mouseWheel(
                dx: pendingWheel.wireX,
                dy: pendingWheel.wireY,
                isContinuous: pendingWheel.isContinuous
            ))
        }
        disarmCoalesceTimer()
        events.append(contentsOf: additional)
        transmitInputEvents(
            events,
            nowMs: nowMs,
            nowMsDouble: effectiveNowDouble,
            mouseFlushSource: flushedMouse ? .immediate : nil
        )
    }

    private func transmitInputEvents(
        _ events: [KvmInputEvent],
        nowMs: Int64,
        nowMsDouble: Double? = nil,
        mouseFlushSource: KvmMouseFlushSource? = nil
    ) {
        guard let batch = stateMachine.buildOutgoingBatch(
            events: events,
            swapCmdCtrl: swapCmdCtrl,
            nowMs: nowMs
        ) else {
            return
        }
        if let mouseFlushSource {
            telemetryTracker.recordMouseBatchEmit(
                atMs: nowMsDouble ?? currentUptimeMsDouble(),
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
            for ev in events where ev.kind == .mouseMoveRelative {
                if firstWireMoves.count < 8 {
                    firstWireMoves.append((dtMs: dtMs, dx: ev.valX, dy: ev.valY))
                }
            }
        }
        if let encoded = try? KvmInputBatchCodec.encode(batch) {
            enqueueOutboundControlBinary(msgType: .kvmInputBatch, payload: encoded)
        }
    }

    private func enqueueOutboundControlBinary(msgType: PeerMessageType, payload: Data) {
        let pumpBox = keepalivePumpBox
        let enqueuedNs = DispatchTime.now().uptimeNanoseconds
        keepalivePumpQueue.async {
            pumpBox.sendBinary(msgType: msgType, payload: payload, enqueuedNs: enqueuedNs)
        }
    }

    private func enqueueOutboundControlJSON<T: Encodable>(msgType: PeerMessageType, value: T) {
        guard let jsonData = try? JSONEncoder().encode(value) else { return }
        let pumpBox = keepalivePumpBox
        let enqueuedNs = DispatchTime.now().uptimeNanoseconds
        keepalivePumpQueue.async {
            pumpBox.sendRawJSON(msgType: msgType, jsonData: jsonData, enqueuedNs: enqueuedNs)
        }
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
        let pollingTierLabel: String
        let cursorHideBalance: Int
        let crossCursor: CGPoint
        let crossDelta: CGVector
        let exitAnchor: CGPoint?
        let enterPayload: KvmCrossEnterPayload?
        let assocErrRaw: Int32
    }

    private func logCrossedEntrySnapshot(_ snapshot: CrossedEntrySnapshot) {
        let displayInfo = parkingDisplayInfo(for: snapshot.parkingPoint)
        let diagSummary = formatLinkDiagnosticsCompact()
        let lowPower = ProcessInfo.processInfo.isLowPowerModeEnabled
        let hzLabel = displayInfo.refreshRateHz > 0
            ? String(format: "%.0fHz", displayInfo.refreshRateHz)
            : "unknown"
        let msg = String(
            format: "Soft KVM 跨入快照[#%u] tap=%@ parkingDisp=%u(%@) mods=0x%llX heldKeys=%d toggleActive=%@ armedOnRemote=%@ poll=%@ hideBal=%d lowPower=%@ link=[%@]",
            snapshot.sessionId,
            snapshot.tapLabel,
            displayInfo.displayId,
            hzLabel,
            snapshot.modifierMaskRaw,
            snapshot.heldKeysCount,
            snapshot.toggleActive ? "1" : "0",
            snapshot.armedOnRemote ? "1" : "0",
            snapshot.pollingTierLabel,
            snapshot.cursorHideBalance,
            lowPower ? "1" : "0",
            diagSummary
        )
        AppLogger.shared.info(msg, category: .peer)

        let ctx = buildContext()
        let seams = SoftKvmStateMachine.resolveActiveSeams(context: ctx)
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
            let lPos = ctx.unifiedLayout?.displays.first(where: { $0.hostId == ctx.localHostId && $0.displayKey == l.displayKey })
            let pPos = ctx.unifiedLayout?.displays.first(where: { $0.hostId == (ctx.peerTopology?.hostId ?? "") && $0.displayKey == p.displayKey })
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
        guard case .crossedToPeer(let sessionId) = stateMachine.state,
              telemetrySessionId == sessionId else {
            return
        }
        let nowUptime = ProcessInfo.processInfo.systemUptime
        let windowSec = nowUptime - telemetryWindowStartUptime
        guard windowSec >= 2.0 else { return }

        let drained = keepalivePumpBox.drainSendTelemetry()
        telemetryTracker.mergeSendTelemetry(queueWait: drained.queueWait, sendCall: drained.sendCall)
        if telemetryTracker.window.hasActivityOrAnomaly {
            let pollTag = formatPollingTelemetrySuffix()
            let summary = telemetryTracker.formatWindowSummary(sessionId: sessionId, windowSec: windowSec) + " " + pollTag
            AppLogger.shared.info(summary, category: .peer)
        }
        telemetryTracker.rotateWindow()
        telemetryWindowStartUptime = nowUptime
    }

    private func finalizeCrossedTelemetry(exitingSessionId: UInt32?) -> [String] {
        guard let sessionId = telemetrySessionId ?? exitingSessionId else {
            telemetryTracker.reset()
            keepalivePumpBox.resetSendTelemetry()
            return []
        }
        let nowUptime = ProcessInfo.processInfo.systemUptime
        let totalSec = max(0.0, nowUptime - telemetrySessionStartUptime)
        let windowSec = max(0.0, nowUptime - telemetryWindowStartUptime)

        let drained = keepalivePumpBox.drainSendTelemetry()
        telemetryTracker.mergeSendTelemetry(queueWait: drained.queueWait, sendCall: drained.sendCall)
        let pollTag = formatPollingTelemetrySuffix()

        var lines: [String] = []
        if totalSec > 2.0 && windowSec >= 0.1 && telemetryTracker.window.hasActivityOrAnomaly {
            lines.append(telemetryTracker.formatWindowSummary(sessionId: sessionId, windowSec: windowSec) + " " + pollTag)
        }
        lines.append(telemetryTracker.formatSessionSummary(sessionId: sessionId, totalSec: totalSec) + " " + pollTag)

        telemetryTracker.reset()
        telemetrySessionId = nil
        return lines
    }

    private func formatPollingTelemetrySuffix() -> String {
        let active = pollingController.activeTier.rawValue
        let reason = pollingController.lastTransitionReason
        if let pending = pollingController.pendingTier {
            return "poll=\(active)(\(reason),pending=\(pending.rawValue))"
        }
        return "poll=\(active)(\(reason))"
    }

    private func parkingDisplayInfo(for point: CGPoint) -> (displayId: CGDirectDisplayID, refreshRateHz: Double) {
        var displayCount: UInt32 = 0
        var activeIds = [CGDirectDisplayID](repeating: 0, count: 16)
        var targetId = CGMainDisplayID()
        if CGGetActiveDisplayList(16, &activeIds, &displayCount) == .success && displayCount > 0 {
            for i in 0..<Int(displayCount) {
                let candidate = activeIds[i]
                if CGDisplayBounds(candidate).contains(point) {
                    targetId = candidate
                    break
                }
            }
        }
        var hz = CGDisplayCopyDisplayMode(targetId)?.refreshRate ?? 0.0
        if hz <= 0.0 {
            if let screen = NSScreen.screens.first(where: {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == targetId
            }) {
                hz = Double(screen.maximumFramesPerSecond)
            }
        }
        return (targetId, hz)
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

    private func buildContext() -> SoftKvmContext {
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

        return SoftKvmContext(
            isEnabled: effectiveEnabled,
            isPeerConnected: peerLink.isConnected,
            role: effectiveRole,
            localHostId: peerLink.localHostId,
            peerHostName: peerName,
            localTopology: localTopo,
            peerTopology: peerTopo,
            sharedLayout: nil,
            unifiedLayout: peerLink.unifiedLayout,
            swapCmdCtrl: swapCmdCtrl,
            portHostAllSharedDisplaysOnLocal: portHostEval.allSharedOnLocal,
            peerIndependentActiveDisplayCount: portHostEval.peerIndependentActiveCount,
            isCalibrationFreeCrossActive: stateMachine.isCalibrationFreeCrossActive || (isCalibrationSessionActive && effectiveRole == .controller),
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
        if let first = rects.first {
            return first
        }
        return CGDisplayBounds(CGMainDisplayID())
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

    private static func queryNaturalScrollingSetting() -> Bool {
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
