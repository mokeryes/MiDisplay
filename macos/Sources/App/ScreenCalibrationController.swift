import AppKit
import ApplicationServices
import Combine
import CoreGraphics
import Foundation

// MARK: - 方案 #1 macOS 实屏红/蓝光晕校准会话控制器（单机 ≥2 屏 + 双机互联通吃）

struct CalibrationOriginCompensation: Equatable {
    let displayId: CGDirectDisplayID
    let oldOrigin: CGPoint
    let newOrigin: CGPoint
    let size: CGSize
}

@MainActor
final class ScreenCalibrationController: ObservableObject {
    static let seamHotzonePt: Double = SoftKvmCalibrationPolicy.blueSeamCoreHotzonePt
    static let directSeamHitSlopPt: Double = 38.0
    static let seamHandleHotzoneDepthPt: Double = SoftKvmCalibrationPolicy.blueSeamHandleDepthPt
    static let seamHandleHotzoneHalfLengthPt: Double = SoftKvmCalibrationPolicy.blueSeamHandleHalfLengthPt
    static let cursorSyncIntervalMs: Int64 = 16 // 60Hz (16ms 节流)
    static let dragRenderIntervalMs: Int = 16 // 60Hz 拖拽合批渲染周期
    static let liveDraftPublishIntervalMs: Int64 = 50 // ~20Hz SwiftUI 画布预览节流
    static let inactivityTimeoutSeconds: TimeInterval = 600.0 // 10 分钟无操作自动安全退出
    static let inactivityPatrolIntervalSeconds: TimeInterval = 30.0 // 单一低频巡检周期（绝不每帧销毁重建 Timer）
    static let calibrationSuppressWindowMs: Int64 = 4000

    @Published private(set) var isActive: Bool = false
    @Published private(set) var isInitiator: Bool = false
    @Published private(set) var calibrationId: UInt32 = 0
    @Published private(set) var initiatorHostId: String = ""
    @Published private(set) var activeDriverHostId: String = ""
    @Published private(set) var hasIntraHostOriginChanges: Bool = false
    /// 实屏蓝边拖拽中用于同步刷新设置页画布预览的临时草稿（松手即清 nil）
    @Published private(set) var liveDraftDisplays: [UnifiedDisplayPlacement]?

    /// 由 `AppState` 注入：原地刷新 `systemDisplays` 与 `peerLink.localTopology`（防回环）
    var onRefreshLocalDisplays: (() -> Void)?
    /// Phase 3 RustSynergyBridge 共享弱引用（由 `AppState` 注入）
    weak var synergyBridge: RustSynergyBridge?
    private var lastSyncedRustDeltaMm: Double = 0.0

    private unowned let peerLink: PeerLinkController
    private unowned let softKvm: SoftKvmController
    private let overlay = ScreenCalibrationOverlayController()

    private var nextLocalCalibrationId: UInt32 = 0
    private var sessionTsMs: Int64 = 0
    private var startedWithConnectedPeer: Bool = false
    private var currentResolution = WorkspaceSeamResolution(seams: [], borders: [])
    #if GPUI_G3
    private var initialLayout: UnifiedWorkspaceLayout?
    private var initialOrigins: [(key: String, id: CGDirectDisplayID, bounds: CGRect)] = []
    private var initialCursor: CGPoint?
    private func captureBaseline() {
        initialLayout = lastCommittedLayout
        initialCursor = currentCursorCGPoint()
        initialOrigins = (AppState.current?.systemDisplays ?? [])
            .filter { $0.isActive && $0.isWorkspaceCalibratable }
            .map { ($0.stableSettingsKey, $0.id, CGDisplayBounds($0.id)) }
    }
    private func baselineIsCurrent() -> Bool {
        let now = (AppState.current?.systemDisplays ?? []).filter { $0.isActive && $0.isWorkspaceCalibratable }
        return now.count == initialOrigins.count && initialOrigins.allSatisfy { old in
            now.contains { $0.stableSettingsKey == old.key && $0.id == old.id && CGDisplayIsActive(old.id) != 0 &&
                CGDisplayBounds(old.id).size == old.bounds.size }
        }
    }
    private func reportLayoutFailure() {
        AppLogger.shared.warning("屏幕排列未能确认，需要重新核对", category: .peer)
        DispatchQueue.main.async {
            hardware?.notify(2, "屏幕排列需要核对", "显示器连接已变化或系统未接受写入", page: 2)
        }
    }

    // Restore the projection before ending the session so older peers also receive 0x11.
    private func restoreDraftOrigin(broadcast: Bool) {
        guard var layout = initialLayout, let current = lastCommittedLayout,
              Set(layout.displays.map(\.id)) == Set(current.displays.map(\.id)),
              layout.displays != current.displays else { return }
        let local = Set(peerLink.localTopology?.displays.filter(\.isActive).map(\.displayKey) ?? [])
        let expected = Set(layout.displays.filter { $0.hostId == peerLink.localHostId }.map(\.displayKey))
        guard local == expected, baselineIsCurrent() else { reportLayoutFailure(); return }
        layout.updatedAtMs = max(current.updatedAtMs + 1, peerLink.canonicalNowMs())
        layout.updatedByHostId = peerLink.localHostId
        layout.applyToSystem = true
        if hasIntraHostOriginChanges && local.count > 1 {
            let restore = initialOrigins.map { (displayId: $0.id, x: Int32($0.bounds.minX), y: Int32($0.bounds.minY)) }
            peerLink.suppressOsLayoutPush(for: 4)
            if !initialOrigins.allSatisfy({ CGDisplayBounds($0.id).origin == $0.bounds.origin }) {
                guard peerLink.onApplyLocalDisplayOrigins?(restore, .forSession) == true,
                      initialOrigins.allSatisfy({ CGDisplayBounds($0.id).origin == $0.bounds.origin })
                else { reportLayoutFailure(); return }
            }
        }
        if let cursor = initialCursor, isLocalDriver, initialOrigins.contains(where: { $0.bounds.contains(cursor) }) {
            softKvm.applyCalibrationCursorCompensation(to: cursor, isRemoteInjected: false)
        }
        peerLink.commitCalibrationUnifiedLayout(layout, broadcastToPeer: broadcast && peerLink.isConnected)
        onRefreshLocalDisplays?()
    }
    #endif
    private var lastCommittedLayout: UnifiedWorkspaceLayout?
    private var lastCursorSyncSentMs: Int64 = 0
    private var lastLocalCursorMm: CGPoint?
    private var lastActivityUptimeMs: Int64 = 0
    private var inactivityTimer: Timer?

    // 60Hz 拖拽合批渲染器 + ~20Hz SwiftUI 画布节流 + 1 帧观察者合批去抖
    private var dragRenderTimer: DispatchSourceTimer?
    private var dragFrameDirty: Bool = false
    private var lastLiveDraftPublishMs: Int64 = 0
    private var overlayRefreshScheduled: Bool = false
    private var pendingRefreshUpdateGuides: Bool = false
    private var pendingRefreshGuidePoint: CGPoint?
    private var pendingRefreshHoveredSeamId: String??

    // 免辅助功能（Zero-TCC）全局鼠标光学辅助线监视器 + 应用内鼠标/单按 ESC 监视器
    private var globalMouseMonitor: Any?
    private var localEscMonitor: Any?
    private var localEscInterceptor = KvmCalibrationEscInterceptor()
    private var localEscMonitorFallbackWorkItem: DispatchWorkItem?

    private var linkStatusCancellable: AnyCancellable?
    private var layoutCancellable: AnyCancellable?
    private var localTopoCancellable: AnyCancellable?
    private var peerTopoCancellable: AnyCancellable?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var distributedObservers: [NSObjectProtocol] = []
    private var screenParamsObserver: NSObjectProtocol?

    private struct BlueSeamHit {
        let seam: WorkspaceSeamDescriptor
        let display: PeerDisplayDescriptor
        let placement: UnifiedDisplayPlacement
        let edge: PeerScreenEdge
        let distanceToEdgePt: Double
    }

    private struct ActiveSeamDrag {
        let seam: WorkspaceSeamDescriptor
        let display: PeerDisplayDescriptor
        let placement: UnifiedDisplayPlacement
        let edge: PeerScreenEdge
        let startLayout: UnifiedWorkspaceLayout
        var draftLayout: UnifiedWorkspaceLayout
        let startCursorCGPoint: CGPoint
        var dragCursorCGPoint: CGPoint
        var accumulatedTangentPt: Double
        let draggedIsFixed: Bool
        var lastDeltaMm: Double
        let isRemoteInjected: Bool
    }

    private var activeSeamDrag: ActiveSeamDrag?

    init(peerLink: PeerLinkController, softKvm: SoftKvmController) {
        self.peerLink = peerLink
        self.softKvm = softKvm

        overlay.onDoneClicked = { [weak self] in
            Task { @MainActor [weak self] in
                self?.commitAndFinishCalibration()
            }
        }
        overlay.onDirectMouseMoved = { [weak self] cgPoint in
            guard let self, self.isActive, self.usesDirectAppKitCapture, !self.isSeamDragging else { return }
            self.handleCursorMoved(cgPoint: cgPoint, isRemoteInjected: false)
        }
        overlay.onDirectMouseDown = { [weak self] cgPoint in
            guard let self, self.isActive, self.usesDirectAppKitCapture else { return false }
            return self.handleLeftMouseDown(at: cgPoint, isRemoteInjected: false) != nil
        }
        overlay.onDirectMouseDragged = { [weak self] dx, dy in
            guard let self, self.isActive, self.usesDirectAppKitCapture else { return }
            _ = self.handleLeftMouseDragged(deltaX: dx, deltaY: dy, isRemoteInjected: false)
        }
        overlay.onDirectMouseUp = { [weak self] in
            guard let self, self.isActive, self.usesDirectAppKitCapture else { return }
            _ = self.handleLeftMouseUp(isRemoteInjected: false)
        }

        wirePeerCallbacks()
        wireObservers()
    }

    deinit {
        inactivityTimer?.invalidate()
        dragRenderTimer?.cancel()
        localEscMonitorFallbackWorkItem?.cancel()
        if let monitor = globalMouseMonitor {
            NSEvent.removeMonitor(monitor)
        }
        if let monitor = localEscMonitor {
            NSEvent.removeMonitor(monitor)
        }
        if let obs = screenParamsObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        for obs in workspaceObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
        for obs in distributedObservers {
            DistributedNotificationCenter.default().removeObserver(obs)
        }
    }

    /// 至少存在 2 块活跃屏（单机多屏或双机合计 ≥ 2 屏）即可启动实屏校准
    var canStartCalibration: Bool {
        let localActiveCount = (peerLink.localTopology?.displays.filter(\.isActive).count) ?? 0
        if localActiveCount >= 2 {
            return true
        }
        if peerLink.isConnected {
            let peerActiveCount = (peerLink.peerTopology?.displays.filter(\.isActive).count) ?? 0
            if localActiveCount + peerActiveCount >= 2 {
                return true
            }
        }
        return (peerLink.unifiedLayout?.displays.count ?? 0) >= 2
    }

    var isLocalDriver: Bool {
        isActive && activeDriverHostId == peerLink.localHostId
    }

    var isSeamDragging: Bool {
        activeSeamDrag != nil
    }

    /// 是否启用免辅助功能（Zero-TCC）AppKit 原生直拖与全局光学辅助线模式：
    /// - 未授辅助功能权限（`!AXIsProcessTrusted()`），或纯单机校准（`!startedWithConnectedPeer`）时为 `true`；
    /// - 双机联调且已授辅助功能权限时仍走原有 `CGEventTap` 跨机接管，两边零回归。
    var usesDirectAppKitCapture: Bool {
        isActive && (!AXIsProcessTrusted() || !startedWithConnectedPeer)
    }

    /// 发起端顶部 Liquid Glass「完成」轻浮层在 CG 全局坐标系中的热区矩形
    var donePillCGFrame: CGRect? {
        guard isActive && isInitiator else { return nil }
        return overlay.donePillCGFrame
    }

    // MARK: - 1. 校准会话生命周期（发起 / 提交完成 / 异常中止 / 退出清理）

    func startCalibrationFromLocal() {
        guard !isActive else { return }
        guard canStartCalibration else {
            AppLogger.shared.info("实屏校准未启动：当前活跃屏幕少于 2 块", category: .peer)
            return
        }

        nextLocalCalibrationId &+= 1
        if nextLocalCalibrationId == 0 {
            nextLocalCalibrationId = 1
        }
        let tsMs = peerLink.canonicalNowMs()
        let localHostId = peerLink.localHostId
        let peerHostId = peerLink.peerTopology?.hostId ?? peerLink.pairedPeer?.peerHostId
        let peerHasActiveDisplays = peerLink.isConnected
            && ((peerLink.peerTopology?.activeDisplayCount ?? 0) > 0)
            && (peerLink.peerTopology?.displays.contains(where: \.isActive) == true)
        let resolvedDriverHostId = SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
            localHostId: localHostId,
            peerHostId: peerHostId,
            peerConnected: peerHasActiveDisplays,
            currentState: softKvm.currentState,
            isKvmEnabled: softKvm.isEnabled,
            activeLeaseOwnerHostId: softKvm.activeLeaseOwnerHostId,
            activeFocusHostId: softKvm.activeFocusHostId
        )

        calibrationId = nextLocalCalibrationId
        initiatorHostId = localHostId
        activeDriverHostId = resolvedDriverHostId
        sessionTsMs = tsMs
        isInitiator = true
        isActive = true
        hasIntraHostOriginChanges = false
        startedWithConnectedPeer = peerHasActiveDisplays
        activeSeamDrag = nil
        liveDraftDisplays = nil
        lastCommittedLayout = effectiveCurrentLayout()
        #if GPUI_G3
        captureBaseline()
        #endif
        lastCursorSyncSentMs = 0

        if peerHasActiveDisplays {
            let payload = CalibrationStateSyncPayload(
                calibrationId: calibrationId,
                active: true,
                initiatorHostId: initiatorHostId,
                activeDriverHostId: activeDriverHostId,
                tsMs: tsMs,
                reason: "user_start"
            )
            peerLink.sendCalibrationStateSync(payload)
        }

        softKvm.enterCalibrationSession(asDriver: activeDriverHostId == localHostId)
        installDirectEventMonitorsIfNeeded()
        renderOverlayNow(preferredInitiatorScreenPoint: currentCursorCGPoint())
        syncRustCalibrationStart(driverHostId: activeDriverHostId, nowMs: tsMs)
        if let cursorPt = currentCursorCGPoint() {
            updateGuidesAndBroadcastCursor(cgPoint: cursorPt, dragging: false, forceSend: true)
        }
        resetInactivityTimer()

        AppLogger.shared.info(
            "实屏校准已启动 (id=#\(calibrationId), dualHost=\(startedWithConnectedPeer), directAppKit=\(usesDirectAppKitCapture), driver=\(activeDriverHostId == localHostId ? "local" : "peer"), kvmStateBefore=\(softKvm.currentState.logLabel))",
            category: .peer
        )
    }

    /// 单按 `ESC` 优雅退出校准：若正在拖蓝边未松手，先放弃半成品草稿并恢复光标（保留之前每次松手已提交的成果），
    /// 随后按正常提交路径持久化 `.permanently`、广播 `0x11`、发 `0x14(user_commit)` 并结束会话。
    func handleSingleEscapeExit() {
        guard isActive else { return }
        if let drag = activeSeamDrag {
            stopDragRenderTimer()
            activeSeamDrag = nil
            dragFrameDirty = false
            liveDraftDisplays = nil
            overlay.hideDragReadout()
            softKvm.finishCalibrationSeamDragVisualIfNeeded(warpTo: nil, isRemoteInjected: drag.isRemoteInjected)
        }
        #if GPUI_G3
        abortCalibration(reason: "abort_safety", notifyPeer: true)
        #else
        commitAndFinishCalibration(logReason: "user_commit_esc")
        #endif
    }

    func commitAndFinishCalibration(logReason: String = "user_commit") {
        guard isActive else { return }
        removeGlobalMouseMonitor()
        let finalId = calibrationId
        let finalInitiator = initiatorHostId
        let finalDriver = activeDriverHostId
        #if GPUI_G3
        guard baselineIsCurrent() else {
            reportLayoutFailure()
            abortCalibration(reason: "abort_safety", notifyPeer: true)
            return
        }
        #endif
        let hadIntraChanges = hasIntraHostOriginChanges

        // 若仍在拖蓝边时被外部按钮触发完成，先计算并落盘草稿
        stopDragRenderTimer()
        if dragFrameDirty {
            recomputeActiveDragDraftInMemory()
            dragFrameDirty = false
        }
        var finalLayout = activeSeamDrag?.draftLayout ?? effectiveCurrentLayout()
        let wasRemoteDrag = activeSeamDrag?.isRemoteInjected ?? false
        activeSeamDrag = nil
        liveDraftDisplays = nil
        overlay.hideDragReadout()
        softKvm.finishCalibrationSeamDragVisualIfNeeded(warpTo: nil, isRemoteInjected: wasRemoteDrag)

        if var layout = finalLayout {
            layout.updatedAtMs = peerLink.canonicalNowMs()
            layout.updatedByHostId = peerLink.localHostId
            layout.applyToSystem = false
            finalLayout = layout

            // 若校准期间发生过同机多屏原点改动，补提一次 `.permanently` 正式落盘并立即刷新本地拓扑
            if hadIntraChanges {
                let cursorBefore = currentCursorCGPoint()
                let changes = peerLink.applyUnifiedLayoutToLocalSystem(
                    layout,
                    configureOption: .permanently,
                    suppressWindowMs: Self.calibrationSuppressWindowMs,
                    forceApplyEvenIfUnchanged: true
                )
                #if GPUI_G3
                guard let confirmed = changes, confirmed.allSatisfy({ item in
                    let point = CGDisplayBounds(item.displayId).origin
                    return abs(point.x - item.newOrigin.x) <= 1 && abs(point.y - item.newOrigin.y) <= 1
                }) else {
                    reportLayoutFailure()
                    abortCalibration(reason: "abort_safety", notifyPeer: true)
                    return
                }
                #endif
                if let changes, !changes.isEmpty {
                    onRefreshLocalDisplays?()
                    if let cursorBefore {
                        compensateCursorAfterOriginChange(cursorBefore: cursorBefore, changes: changes, isRemoteInjected: false)
                    }
                }
            }

            peerLink.commitCalibrationUnifiedLayout(layout, broadcastToPeer: peerLink.isConnected)
        }

        if startedWithConnectedPeer && peerLink.isConnected {
            let payload = CalibrationStateSyncPayload(
                calibrationId: finalId,
                active: false,
                initiatorHostId: finalInitiator,
                activeDriverHostId: finalDriver,
                tsMs: peerLink.canonicalNowMs(),
                reason: "user_commit"
            )
            peerLink.sendCalibrationStateSync(payload)
        }

        syncRustCalibrationConfirm(nowMs: peerLink.canonicalNowMs())
        teardownCalibrationSession(logReason: logReason, preserveKvmSession: true, skipRustCancel: true)
    }

    func abortCalibration(reason: String, notifyPeer: Bool) {
        guard isActive else { return }
        let finalId = calibrationId
        let finalInitiator = initiatorHostId
        let finalDriver = activeDriverHostId

        #if GPUI_G3
        restoreDraftOrigin(broadcast: notifyPeer && startedWithConnectedPeer)
        #endif
        if notifyPeer && startedWithConnectedPeer && peerLink.isConnected {
            let payload = CalibrationStateSyncPayload(
                calibrationId: finalId,
                active: false,
                initiatorHostId: finalInitiator,
                activeDriverHostId: finalDriver,
                tsMs: peerLink.canonicalNowMs(),
                reason: reason
            )
            peerLink.sendCalibrationStateSync(payload)
        }

        teardownCalibrationSession(logReason: reason, preserveKvmSession: false)
    }

    func stop() {
        removeGlobalMouseMonitor()
        removeLocalEscMonitor(resetInterceptor: true)
        stopDragRenderTimer()
        if isActive {
            abortCalibration(reason: "abort_safety", notifyPeer: false)
        } else {
            overlay.hideAll()
            inactivityTimer?.invalidate()
            inactivityTimer = nil
        }
    }

    // MARK: - 2. 设置页画布粗排拖拽松手即时生效

    func applyCoarseArrangementChange(_ displays: [UnifiedDisplayPlacement]) {
        guard isActive, !displays.isEmpty else { return }
        resetInactivityTimer()

        let previousLayout = effectiveCurrentLayout()
        let localIntraChanged = previousLayout.map { localProjectedOriginsDiffer(old: $0, newDisplays: displays) } ?? false
        let peerIntraChanged = previousLayout.map { peerProjectedOriginsDiffer(old: $0, newDisplays: displays) } ?? false

        let stamped = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: peerLink.canonicalNowMs(),
            updatedByHostId: peerLink.localHostId,
            applyToSystem: peerIntraChanged,
            displays: displays
        )

        if localIntraChanged {
            let cursorBefore = currentCursorCGPoint()
            let changes = peerLink.applyUnifiedLayoutToLocalSystem(
                stamped,
                configureOption: .forSession,
                suppressWindowMs: Self.calibrationSuppressWindowMs,
                forceApplyEvenIfUnchanged: false
            )
            hasIntraHostOriginChanges = true
            onRefreshLocalDisplays?()
            if let cursorBefore, let changes, !changes.isEmpty {
                compensateCursorAfterOriginChange(cursorBefore: cursorBefore, changes: changes, isRemoteInjected: false)
            }
        }

        lastCommittedLayout = stamped
        peerLink.commitCalibrationUnifiedLayout(stamped, broadcastToPeer: peerLink.isConnected)
        renderOverlayNow()
        if let cursorMm = lastLocalCursorMm {
            overlay.updateCrossScreenGuides(cursorMm: cursorMm, visible: true, dragging: false)
        }
    }

    // MARK: - 3. SoftKvmController 钩子：Done Pill 放行、悬停高亮、蓝带拖拽仲裁、3×Esc 逃生

    func shouldPassThroughDonePill(at cgPoint: CGPoint) -> Bool {
        guard isActive && isInitiator, let rect = overlay.donePillCGFrame else { return false }
        return rect.contains(cgPoint)
    }

    /// 本地或受控屏常规移动（未按下左键拖蓝边时）：更新复合蓝带热区高亮 + 120/160Hz 平行辅助线 + 60Hz `0x15` 广播
    func handleCursorMoved(cgPoint: CGPoint, isRemoteInjected: Bool) {
        guard isActive, activeSeamDrag == nil else { return }
        resetInactivityTimer()

        let hit = shouldPassThroughDonePill(at: cgPoint) ? nil : hitTestBlueSeam(at: cgPoint)
        overlay.updateHoverAndDragState(hoveredSeamId: hit?.seam.seamId, draggingSeamId: nil)
        updateGuidesAndBroadcastCursor(cgPoint: cgPoint, dragging: false, forceSend: false)
    }

    /// 复合蓝带热区内按下左键：返回钳位后的起始点表示吞掉左键并进入 `SeamDragging`，返回 `nil` 表示放行
    func handleLeftMouseDown(at cgPoint: CGPoint, isRemoteInjected: Bool) -> CGPoint? {
        guard isActive else { return nil }
        if shouldPassThroughDonePill(at: cgPoint) {
            return nil
        }
        guard let hit = hitTestBlueSeam(at: cgPoint),
              let layout = effectiveCurrentLayout() else {
            return nil
        }

        resetInactivityTimer()
        let clampedStart = clampCursorToSeamRail(cgPoint, display: hit.display, edge: hit.edge)
        let draggedIsFixed = Self.isDraggedDisplayFixed(
            layout: layout,
            seam: hit.seam,
            draggedHostId: peerLink.localHostId,
            draggedDisplayKey: hit.display.displayKey,
            anchorHostId: initiatorHostId
        )

        activeSeamDrag = ActiveSeamDrag(
            seam: hit.seam,
            display: hit.display,
            placement: hit.placement,
            edge: hit.edge,
            startLayout: layout,
            draftLayout: layout,
            startCursorCGPoint: clampedStart,
            dragCursorCGPoint: clampedStart,
            accumulatedTangentPt: 0.0,
            draggedIsFixed: draggedIsFixed,
            lastDeltaMm: 0.0,
            isRemoteInjected: isRemoteInjected
        )
        dragFrameDirty = false
        lastLiveDraftPublishMs = currentUptimeMs()
        liveDraftDisplays = layout.displays

        softKvm.beginCalibrationSeamDragVisual()
        startDragRenderTimer()

        overlay.updateHoverAndDragState(hoveredSeamId: hit.seam.seamId, draggingSeamId: hit.seam.seamId)
        overlay.updateDragDeltaReadout(deltaMm: 0.0, cursorCGPoint: clampedStart, edge: hit.edge)
        updateGuidesAndBroadcastCursor(
            cgPoint: clampedStart,
            dragging: true,
            focusAxis: hit.seam.axis,
            forceSend: true,
            overrideLayout: layout
        )
        return clampedStart
    }

    /// 蓝带拖拽中（极速 O(1) Tap 热路径 < 0.05ms）：
    /// - 仅无截断累加切向位移（零 `fallbackCGPoint` 回跳、零 `CGWarpMouseCursorPosition`、零重绘、零 SwiftUI `@Published` 写入、零阻塞网络 IO）；
    /// - 全部视觉重绘、单次 `resolveAllWorkspaceSeams`、`~20Hz` 画布预览和异步 `0x15` 广播交由 60Hz 合批渲染器统一执行。
    func handleLeftMouseDragged(
        deltaX: Double,
        deltaY: Double,
        isRemoteInjected: Bool
    ) -> CGPoint? {
        guard isActive, var drag = activeSeamDrag, drag.isRemoteInjected == isRemoteInjected else {
            return nil
        }
        lastActivityUptimeMs = currentUptimeMs()

        let disp = drag.display
        let bounds = CGRect(x: disp.boundsX, y: disp.boundsY, width: disp.boundsW, height: disp.boundsH)
        let updated = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: drag.seam.axis,
            edge: drag.edge,
            displayBounds: bounds,
            startCursorCGPoint: drag.startCursorCGPoint,
            currentAccumulatedTangentPt: drag.accumulatedTangentPt,
            currentVisualPoint: drag.dragCursorCGPoint,
            deltaX: deltaX,
            deltaY: deltaY
        )
        if updated.moved {
            drag.accumulatedTangentPt = updated.accumulatedTangentPt
            drag.dragCursorCGPoint = updated.visualPoint
            activeSeamDrag = drag
            dragFrameDirty = true
        }
        return drag.dragCursorCGPoint
    }

    /// 蓝带拖动松手（Tap 内 `< 0.5ms` 收口）：
    /// - 立即结束拖拽态、停 60Hz 合批器、恢复光标并单次落点 Warp 至距屏边内缩 `6.0pt` 安全位；
    /// - 将 `CGCompleteDisplayConfiguration(.forSession)` + 拓扑刷新 + 光标补偿 + `0x11` 广播异步推迟到 `DispatchQueue.main.async`，
    ///   彻底消除 Tap 回调 425~453ms 慢帧与连发 3 次冗余全量重绘。
    func handleLeftMouseUp(isRemoteInjected: Bool) -> Bool {
        guard isActive, activeSeamDrag?.isRemoteInjected == isRemoteInjected else {
            return false
        }
        lastActivityUptimeMs = currentUptimeMs()
        stopDragRenderTimer()
        if dragFrameDirty {
            recomputeActiveDragDraftInMemory()
            dragFrameDirty = false
        }
        guard let drag = activeSeamDrag else { return false }

        activeSeamDrag = nil
        liveDraftDisplays = nil
        overlay.hideDragReadout()

        let safeReleasePt = SoftKvmCalibrationPolicy.safeReleasePoint(
            dragCursorCGPoint: drag.dragCursorCGPoint,
            display: drag.display,
            edge: drag.edge
        )
        softKvm.finishCalibrationSeamDragVisualIfNeeded(
            warpTo: safeReleasePt,
            isRemoteInjected: isRemoteInjected
        )

        let finalDisplays = drag.draftLayout.displays
        let layoutChanged = (finalDisplays != drag.startLayout.displays)
        let localIntraChanged = layoutChanged && localProjectedOriginsDiffer(old: drag.startLayout, newDisplays: finalDisplays)
        let peerIntraChanged = layoutChanged && peerProjectedOriginsDiffer(old: drag.startLayout, newDisplays: finalDisplays)

        var stampedLayout: UnifiedWorkspaceLayout?
        if layoutChanged {
            let stamped = UnifiedWorkspaceLayout(
                v: PeerWireConstants.protocolVersion,
                updatedAtMs: peerLink.canonicalNowMs(),
                updatedByHostId: peerLink.localHostId,
                applyToSystem: peerIntraChanged,
                displays: finalDisplays
            )
            lastCommittedLayout = stamped
            stampedLayout = stamped
        }

        let capturedSessionId = calibrationId
        #if GPUI_G3
        if localIntraChanged { hasIntraHostOriginChanges = true }
        #endif
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            #if GPUI_G3
            guard self.isActive, self.calibrationId == capturedSessionId,
                  stampedLayout == nil || stampedLayout == self.lastCommittedLayout else { return }
            #endif
            if let stamped = stampedLayout {
                if localIntraChanged {
                    let changes = self.peerLink.applyUnifiedLayoutToLocalSystem(
                        stamped,
                        configureOption: .forSession,
                        suppressWindowMs: Self.calibrationSuppressWindowMs,
                        forceApplyEvenIfUnchanged: false
                    )
                    if self.isActive && self.calibrationId == capturedSessionId {
                        self.hasIntraHostOriginChanges = true
                    }
                    self.onRefreshLocalDisplays?()
                    if let changes, !changes.isEmpty {
                        self.compensateCursorAfterOriginChange(
                            cursorBefore: safeReleasePt,
                            changes: changes,
                            isRemoteInjected: isRemoteInjected
                        )
                    }
                }
                self.peerLink.commitCalibrationUnifiedLayout(stamped, broadcastToPeer: self.peerLink.isConnected)
            }

            guard self.isActive, self.calibrationId == capturedSessionId, self.activeSeamDrag == nil else {
                return
            }
            let currentPt = isRemoteInjected
                ? self.softKvm.currentInjectedCursorPos
                : (self.currentCursorCGPoint() ?? safeReleasePt)
            let hoverHit = self.hitTestBlueSeam(at: currentPt)
            self.scheduleCoalescedOverlayRefresh(
                hoveredSeamId: .some(hoverHit?.seam.seamId),
                updateGuides: true,
                guidePoint: currentPt
            )
        }
        return true
    }

    /// `3×Esc` 紧急收回：无论本机处于驱动端/跨屏态/受控态/单机态，立即中止校准并复位
    func handleEmergencyEscape() {
        guard isActive else { return }
        AppLogger.shared.warning("实屏校准收到 3×Esc 紧急收回信号，立即安全退出", category: .peer)
        abortCalibration(reason: "abort_safety", notifyPeer: true)
    }

    // MARK: - 4. 入站 0x14 / 0x15 / 0x11 协议回调

    private func handleIncomingCalibrationStateSync(_ payload: CalibrationStateSyncPayload) {
        if payload.active {
            if !isActive {
                adoptRemoteCalibrationSession(payload)
                return
            }
            // 同会话重复包忽略
            if payload.calibrationId == calibrationId && payload.initiatorHostId == initiatorHostId {
                return
            }
            // 并发点击 LWW 仲裁：按 (tsMs, initiatorHostId) 严格收敛
            let remoteWins = Self.doesRemoteStartWinLWW(
                localTsMs: sessionTsMs,
                localInitiatorHostId: initiatorHostId,
                remoteTsMs: payload.tsMs,
                remoteInitiatorHostId: payload.initiatorHostId
            )
            if remoteWins {
                AppLogger.shared.info(
                    "实屏校准并发 LWW 仲裁：对端胜出 (remote=\(payload.initiatorHostId)@\(payload.tsMs) > local=\(initiatorHostId)@\(sessionTsMs))",
                    category: .peer
                )
                adoptRemoteCalibrationSession(payload)
            } else if peerLink.isConnected {
                // 本端胜出：重播本端 0x14 让对端收敛
                let winner = CalibrationStateSyncPayload(
                    calibrationId: calibrationId,
                    active: true,
                    initiatorHostId: initiatorHostId,
                    activeDriverHostId: activeDriverHostId,
                    tsMs: sessionTsMs,
                    reason: "user_start"
                )
                peerLink.sendCalibrationStateSync(winner)
            }
        } else {
            guard isActive else { return }
            let matchesSession = (payload.calibrationId == 0 || payload.calibrationId == calibrationId || payload.tsMs >= sessionTsMs)
            guard matchesSession else { return }

            // 若对端发起方正式点击「完成」，且本机期间存在同机多屏改动，则补提一次 `.permanently` 落盘并立即刷新本地拓扑
            let isNormalCommit = (payload.reason == "user_commit")
            #if GPUI_G3
            if !isNormalCommit { restoreDraftOrigin(broadcast: false) }
            #endif
            if isNormalCommit, hasIntraHostOriginChanges, let layout = effectiveCurrentLayout() {
                let changes = peerLink.applyUnifiedLayoutToLocalSystem(
                    layout,
                    configureOption: .permanently,
                    suppressWindowMs: Self.calibrationSuppressWindowMs,
                    forceApplyEvenIfUnchanged: true
                )
                if let changes, !changes.isEmpty {
                    onRefreshLocalDisplays?()
                }
            }
            teardownCalibrationSession(logReason: "peer_\(payload.reason)", preserveKvmSession: isNormalCommit)
        }
    }

    private func adoptRemoteCalibrationSession(_ payload: CalibrationStateSyncPayload) {
        let localHostId = peerLink.localHostId
        let localIsInitiator = (payload.initiatorHostId == localHostId)
        let localIsDriver = (payload.activeDriverHostId == localHostId)

        calibrationId = payload.calibrationId
        initiatorHostId = payload.initiatorHostId
        activeDriverHostId = payload.activeDriverHostId
        sessionTsMs = payload.tsMs
        isInitiator = localIsInitiator
        isActive = true
        hasIntraHostOriginChanges = false
        startedWithConnectedPeer = true
        activeSeamDrag = nil
        liveDraftDisplays = nil
        lastCommittedLayout = effectiveCurrentLayout()
        #if GPUI_G3
        captureBaseline()
        #endif
        lastCursorSyncSentMs = 0

        softKvm.enterCalibrationSession(asDriver: localIsDriver)
        installDirectEventMonitorsIfNeeded()
        renderOverlayNow(preferredInitiatorScreenPoint: localIsInitiator ? currentCursorCGPoint() : nil)
        syncRustCalibrationStart(driverHostId: activeDriverHostId, nowMs: payload.tsMs)
        resetInactivityTimer()

        AppLogger.shared.info(
            "实屏校准已同步进入对端会话 (id=#\(calibrationId), initiator=\(initiatorHostId), localIsDriver=\(localIsDriver))",
            category: .peer
        )
    }

    private func handleIncomingCalibrationCursorSync(_ payload: CalibrationCursorSyncPayload) {
        guard isActive else { return }
        guard payload.calibrationId == 0 || payload.calibrationId == calibrationId else { return }
        resetInactivityTimer()

        let mmPoint = CGPoint(x: Double(payload.cursorXMm), y: Double(payload.cursorYMm))
        lastLocalCursorMm = mmPoint
        overlay.updateCrossScreenGuides(
            cursorMm: mmPoint,
            visible: payload.visible,
            dragging: payload.dragging
        )
    }

    private func handleIncomingCalibrationLayout(_ layout: UnifiedWorkspaceLayout, applyToSystem: Bool) {
        guard isActive else { return }
        resetInactivityTimer()

        let previousLayout = lastCommittedLayout
        let localOriginsChanged = previousLayout.map { localProjectedOriginsDiffer(old: $0, newDisplays: layout.displays) } ?? false
        lastCommittedLayout = layout

        if applyToSystem || localOriginsChanged {
            let isRemoteDrivingCursor = softKvm.isPeerLeaseHoldingLocalCursor || softKvm.currentState.isControlledByPeer
            let cursorBefore = isRemoteDrivingCursor
                ? softKvm.currentInjectedCursorPos
                : currentCursorCGPoint()
            let changes = peerLink.applyUnifiedLayoutToLocalSystem(
                layout,
                configureOption: .forSession,
                suppressWindowMs: Self.calibrationSuppressWindowMs,
                forceApplyEvenIfUnchanged: false
            )
            if let changes, !changes.isEmpty {
                hasIntraHostOriginChanges = true
                onRefreshLocalDisplays?()
                if let cursorBefore {
                    compensateCursorAfterOriginChange(
                        cursorBefore: cursorBefore,
                        changes: changes,
                        isRemoteInjected: isRemoteDrivingCursor
                    )
                }
            }
        }
        renderOverlayNow()
    }

    // MARK: - 5. 内部渲染、几何判定、坐标补偿与观察者接线

    private func teardownCalibrationSession(
        logReason: String,
        preserveKvmSession: Bool,
        skipRustCancel: Bool = false
    ) {
        inactivityTimer?.invalidate()
        inactivityTimer = nil
        stopDragRenderTimer()
        dragFrameDirty = false
        overlayRefreshScheduled = false
        pendingRefreshUpdateGuides = false
        pendingRefreshGuidePoint = nil
        pendingRefreshHoveredSeamId = nil
        activeSeamDrag = nil
        liveDraftDisplays = nil
        #if GPUI_G3
        initialLayout = nil
        initialOrigins.removeAll()
        initialCursor = nil
        #endif
        lastCommittedLayout = nil
        lastLocalCursorMm = nil
        currentResolution = WorkspaceSeamResolution(seams: [], borders: [])

        isActive = false
        isInitiator = false
        calibrationId = 0
        initiatorHostId = ""
        activeDriverHostId = ""
        hasIntraHostOriginChanges = false
        startedWithConnectedPeer = false

        removeGlobalMouseMonitor()
        if !localEscInterceptor.isPendingUp {
            removeLocalEscMonitor(resetInterceptor: false)
        }

        overlay.hideAll()
        if !skipRustCancel {
            let cancelReason: RustCalibrationReason =
                (!logReason.hasPrefix("user_commit") && (logReason.contains("abort") || logReason.contains("esc")))
                ? .abortSafety
                : .userCancel
            syncRustCalibrationCancel(
                reason: cancelReason,
                nowMs: peerLink.canonicalNowMs()
            )
        }
        softKvm.exitCalibrationSession(preserveActiveSession: preserveKvmSession)

        AppLogger.shared.info("实屏校准已结束 (reason=\(logReason), preserveKvm=\(preserveKvmSession))", category: .peer)
    }

    // MARK: - Phase 3 RustSynergyBridge 校准状态同步

    private func syncRustCalibrationActiveIntent(_ active: Bool) {
        synergyBridge?.setCalibrationActive(active)
    }

    private func syncRustCalibrationStart(driverHostId: String, nowMs: Int64) {
        lastSyncedRustDeltaMm = 0.0
        syncRustCalibrationActiveIntent(true)
        guard let bridge = synergyBridge,
              let firstSeamId = currentResolution.seams.first?.seamId ?? activeSeamDrag?.seam.seamId else {
            return
        }
        _ = bridge.calibration(.start(
            calibrationId: calibrationId,
            activeDriverHostId: driverHostId,
            seamId: firstSeamId,
            nowMs: nowMs
        ))
    }

    private func syncRustCalibrationConfirm(nowMs: Int64) {
        if let bridge = synergyBridge {
            _ = bridge.calibration(.confirm(nowMs: nowMs))
        }
        syncRustCalibrationActiveIntent(false)
        lastSyncedRustDeltaMm = 0.0
    }

    private func syncRustCalibrationCancel(reason: RustCalibrationReason, nowMs: Int64) {
        if let bridge = synergyBridge {
            _ = bridge.calibration(.cancel(reason: reason, nowMs: nowMs))
        }
        syncRustCalibrationActiveIntent(false)
        lastSyncedRustDeltaMm = 0.0
    }

    private func effectiveCurrentLayout() -> UnifiedWorkspaceLayout? {
        if let committed = lastCommittedLayout, !committed.displays.isEmpty {
            if let existing = peerLink.unifiedLayout, !existing.displays.isEmpty,
               existing.updatedAtMs > committed.updatedAtMs {
                return existing
            }
            return committed
        }
        if let existing = peerLink.unifiedLayout, !existing.displays.isEmpty {
            return existing
        }
        guard let localTopo = peerLink.localTopology else { return nil }
        let localPlacements = PeerLayoutEngine.convertHostTopologyToMmPlacements(topology: localTopo, anchorOriginMm: .zero)
        guard !localPlacements.isEmpty else { return nil }
        return UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: peerLink.canonicalNowMs(),
            updatedByHostId: peerLink.localHostId,
            applyToSystem: false,
            displays: localPlacements
        )
    }

    // MARK: - 5a. 60Hz 拖拽合批渲染器、1 帧观察者去抖与无 AX ESC 本地兜底

    private func startDragRenderTimer() {
        stopDragRenderTimer()
        let timer = DispatchSource.makeTimerSource(flags: [], queue: .main)
        timer.schedule(
            deadline: .now() + .milliseconds(Self.dragRenderIntervalMs),
            repeating: .milliseconds(Self.dragRenderIntervalMs),
            leeway: .milliseconds(2)
        )
        timer.setEventHandler { [weak self] in
            MainActor.assumeIsolated {
                self?.flushDragFrameIfNeeded()
            }
        }
        timer.resume()
        dragRenderTimer = timer
    }

    private func stopDragRenderTimer() {
        dragRenderTimer?.cancel()
        dragRenderTimer = nil
    }

    @discardableResult
    private func recomputeActiveDragDraftInMemory() -> ActiveSeamDrag? {
        guard var drag = activeSeamDrag else { return nil }
        let pointerDeltaMm = SoftKvmCalibrationPolicy.pointerDeltaMm(
            accumulatedTangentPt: drag.accumulatedTangentPt,
            axis: drag.seam.axis,
            display: drag.display,
            placement: drag.placement
        )
        let signedDeltaMm = drag.draggedIsFixed ? pointerDeltaMm : -pointerDeltaMm
        let nextDraft = PeerLayoutEngine.applySeamTangentDelta(
            layout: drag.startLayout,
            seamId: drag.seam.seamId,
            deltaMm: signedDeltaMm,
            anchorHostId: initiatorHostId,
            preResolvedSeam: drag.seam
        )
        let actualSignedApplied = Self.actualAppliedSeamDeltaMm(
            oldLayout: drag.startLayout,
            newLayout: nextDraft,
            seam: drag.seam,
            anchorHostId: initiatorHostId
        )
        let displayReadoutMm = drag.draggedIsFixed ? actualSignedApplied : -actualSignedApplied
        drag.draftLayout = nextDraft
        drag.lastDeltaMm = displayReadoutMm
        activeSeamDrag = drag
        let deltaDiff = displayReadoutMm - lastSyncedRustDeltaMm
        if abs(deltaDiff) >= 0.5, let bridge = synergyBridge {
            _ = bridge.calibration(.adjustOffset(deltaMm: deltaDiff))
            lastSyncedRustDeltaMm = displayReadoutMm
        }
        return drag
    }

    private func flushDragFrameIfNeeded() {
        guard isActive, dragFrameDirty else { return }
        dragFrameDirty = false
        guard let drag = recomputeActiveDragDraftInMemory() else { return }

        let nowMs = currentUptimeMs()
        if (nowMs - lastLiveDraftPublishMs) >= Self.liveDraftPublishIntervalMs {
            lastLiveDraftPublishMs = nowMs
            liveDraftDisplays = drag.draftLayout.displays
        }

        // 单次 resolveAllWorkspaceSeams（由 renderOverlay 计算并直接复用），零网络写回、零 OS 调用
        renderOverlay(
            withLayout: drag.draftLayout,
            hoveredSeamId: drag.seam.seamId,
            draggingSeamId: drag.seam.seamId
        )
        overlay.updateDragDeltaReadout(
            deltaMm: drag.lastDeltaMm,
            cursorCGPoint: drag.dragCursorCGPoint,
            edge: drag.edge
        )
        updateGuidesAndBroadcastCursor(
            cgPoint: drag.dragCursorCGPoint,
            dragging: true,
            focusAxis: drag.seam.axis,
            forceSend: false,
            overrideLayout: drag.draftLayout
        )
    }

    private func scheduleCoalescedOverlayRefresh(
        hoveredSeamId: String?? = nil,
        updateGuides: Bool = false,
        guidePoint: CGPoint? = nil
    ) {
        if let hoveredSeamId {
            pendingRefreshHoveredSeamId = hoveredSeamId
        }
        if updateGuides {
            pendingRefreshUpdateGuides = true
        }
        if let guidePoint {
            pendingRefreshGuidePoint = guidePoint
        }
        guard !overlayRefreshScheduled else { return }
        overlayRefreshScheduled = true
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.overlayRefreshScheduled = false
            let shouldUpdateGuides = self.pendingRefreshUpdateGuides
            let guidePt = self.pendingRefreshGuidePoint
            let hoverOverride = self.pendingRefreshHoveredSeamId
            self.pendingRefreshUpdateGuides = false
            self.pendingRefreshGuidePoint = nil
            self.pendingRefreshHoveredSeamId = nil
            guard self.isActive, self.activeSeamDrag == nil else { return }
            if let hoverOverride {
                self.renderOverlayNow(hoveredSeamId: hoverOverride, draggingSeamId: nil)
            } else {
                self.renderOverlayNow()
            }
            if let pt = guidePt {
                self.updateGuidesAndBroadcastCursor(cgPoint: pt, dragging: false, forceSend: true)
            } else if shouldUpdateGuides, let mm = self.lastLocalCursorMm {
                self.overlay.updateCrossScreenGuides(cursorMm: mm, visible: true, dragging: false)
            }
        }
    }

    private func installDirectEventMonitorsIfNeeded() {
        removeGlobalMouseMonitor()
        removeLocalEscMonitor(resetInterceptor: true)

        let directMode = usesDirectAppKitCapture
        let axTrusted = AXIsProcessTrusted()
        guard directMode || !axTrusted else { return }

        // 免辅助功能全局鼠标监听：仅监听 mouseMoved / leftMouseDragged（macOS 无需 TCC 权限），驱动跨屏光学辅助线丝滑跟手
        if directMode {
            globalMouseMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.mouseMoved, .leftMouseDragged]) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self, self.isActive, self.usesDirectAppKitCapture, !self.isSeamDragging else { return }
                    let cgPt = self.currentCocoaMouseLocationInCG()
                    self.handleCursorMoved(cgPoint: cgPt, isRemoteInjected: false)
                }
            }
        }

        // 应用内事件监视：同步支持免权限光学辅助线实时跟踪 + 单按 ESC 优雅退出
        var localMask: NSEvent.EventTypeMask = []
        if directMode {
            localMask.formUnion([.mouseMoved, .leftMouseDragged])
        }
        if !axTrusted || directMode {
            localMask.formUnion([.keyDown, .keyUp])
        }
        guard !localMask.isEmpty else { return }

        localEscMonitor = NSEvent.addLocalMonitorForEvents(matching: localMask) { [weak self] event in
            guard let self else { return event }
            if event.type == .mouseMoved || event.type == .leftMouseDragged {
                if self.isActive && self.usesDirectAppKitCapture && !self.isSeamDragging {
                    let cgPt = self.currentCocoaMouseLocationInCG()
                    self.handleCursorMoved(cgPoint: cgPt, isRemoteInjected: false)
                }
                return event
            }
            // 若 CGEventTap 处于激活态，则交由 SoftKvmController 的全局 ESC 拦截器处理，避免重复吞键
            guard !AXIsProcessTrusted() || !self.softKvm.isTapActive else {
                return event
            }
            let isKeyDown = (event.type == .keyDown)
            let isAutorepeat = isKeyDown && event.isARepeat
            let decision = self.localEscInterceptor.handleKeyEvent(
                keyCode: event.keyCode,
                isKeyDown: isKeyDown,
                isAutorepeat: isAutorepeat,
                isCalibrationActive: self.isActive,
                nowMs: self.currentUptimeMs()
            )
            switch decision {
            case .passThrough:
                return event
            case .swallowOnly:
                return nil
            case .swallowAndExitCalibration:
                self.scheduleLocalEscMonitorFallback()
                DispatchQueue.main.async { [weak self] in
                    self?.handleSingleEscapeExit()
                }
                return nil
            case .swallowAndRefreshTap:
                self.removeLocalEscMonitor(resetInterceptor: true)
                return nil
            }
        }
    }

    private func removeGlobalMouseMonitor() {
        if let monitor = globalMouseMonitor {
            NSEvent.removeMonitor(monitor)
            globalMouseMonitor = nil
        }
    }

    private func scheduleLocalEscMonitorFallback() {
        localEscMonitorFallbackWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.localEscMonitorFallbackWorkItem = nil
                if self.localEscInterceptor.expireIfNeeded(nowMs: self.currentUptimeMs()) || !self.isActive {
                    self.removeLocalEscMonitor(resetInterceptor: true)
                }
            }
        }
        localEscMonitorFallbackWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.1, execute: work)
    }

    private func removeLocalEscMonitor(resetInterceptor: Bool) {
        localEscMonitorFallbackWorkItem?.cancel()
        localEscMonitorFallbackWorkItem = nil
        if let monitor = localEscMonitor {
            NSEvent.removeMonitor(monitor)
            localEscMonitor = nil
        }
        if resetInterceptor {
            localEscInterceptor.reset()
        }
    }

    private func renderOverlayNow(
        preferredInitiatorScreenPoint: CGPoint? = nil,
        hoveredSeamId: String? = nil,
        draggingSeamId: String? = nil
    ) {
        guard isActive else { return }
        guard let layout = activeSeamDrag?.draftLayout ?? effectiveCurrentLayout() else {
            overlay.hideAll()
            return
        }
        renderOverlay(
            withLayout: layout,
            preferredInitiatorScreenPoint: preferredInitiatorScreenPoint,
            hoveredSeamId: hoveredSeamId ?? activeSeamDrag?.seam.seamId,
            draggingSeamId: draggingSeamId ?? activeSeamDrag?.seam.seamId
        )
    }

    private func renderOverlay(
        withLayout layout: UnifiedWorkspaceLayout,
        preferredInitiatorScreenPoint: CGPoint? = nil,
        hoveredSeamId: String? = nil,
        draggingSeamId: String? = nil
    ) {
        let localTopo = peerLink.localTopology
        let peerTopo = peerLink.isConnected ? peerLink.peerTopology : nil
        let resolution = PeerLayoutEngine.resolveAllWorkspaceSeams(
            layout: layout,
            localTopology: localTopo,
            peerTopology: peerTopo
        )
        currentResolution = resolution

        let localDisplays = localTopo?.displays.filter(\.isActive) ?? []
        overlay.render(
            localHostId: peerLink.localHostId,
            localDisplays: localDisplays,
            layout: layout,
            resolution: resolution,
            showDonePill: isInitiator,
            preferredInitiatorScreenPoint: preferredInitiatorScreenPoint,
            hoveredSeamId: hoveredSeamId,
            draggingSeamId: draggingSeamId,
            directCaptureEnabled: usesDirectAppKitCapture
        )
    }

    private func updateGuidesAndBroadcastCursor(
        cgPoint: CGPoint,
        dragging: Bool,
        focusAxis: WorkspaceSeamAxis? = nil,
        forceSend: Bool,
        overrideLayout: UnifiedWorkspaceLayout? = nil
    ) {
        guard isActive,
              let layout = overrideLayout ?? activeSeamDrag?.draftLayout ?? effectiveCurrentLayout(),
              let localDisplays = peerLink.localTopology?.displays.filter(\.isActive),
              !localDisplays.isEmpty else {
            return
        }

        let matchedDisplay = SoftKvmCalibrationPolicy.matchDisplay(at: cgPoint, in: localDisplays)
            ?? localDisplays.min(by: { lhs, rhs in
                Self.distanceSquaredToDisplay(cgPoint, lhs) < Self.distanceSquaredToDisplay(cgPoint, rhs)
            })

        guard let disp = matchedDisplay,
              let placement = layout.displays.first(where: { $0.hostId == peerLink.localHostId && $0.displayKey == disp.displayKey }) else {
            return
        }

        let mmPoint = PeerLayoutEngine.logicalPointToPhysicalMm(
            display: disp,
            placement: placement,
            point: cgPoint
        )
        lastLocalCursorMm = mmPoint
        overlay.updateCrossScreenGuides(cursorMm: mmPoint, visible: true, dragging: dragging, focusAxis: focusAxis)

        guard peerLink.isConnected else { return }
        let nowMs = currentUptimeMs()
        if forceSend || (nowMs - lastCursorSyncSentMs) >= Self.cursorSyncIntervalMs {
            lastCursorSyncSentMs = nowMs
            // 蓝边拖拽中扣除对端当前屏幕在草稿中相对已提交布局发生的平移差 ΔpeerMm，避免对端辅助线未收 0x11 前漂移与松手跳变
            var remoteMmPoint = mmPoint
            if dragging,
               let drag = activeSeamDrag,
               let peerHostId = peerLink.peerTopology?.hostId ?? peerLink.pairedPeer?.peerHostId {
                let peerKey: String? = {
                    if drag.seam.anchorHostId == peerHostId { return drag.seam.anchorDisplayKey }
                    if drag.seam.targetHostId == peerHostId { return drag.seam.targetDisplayKey }
                    return drag.draftLayout.displays.first(where: { $0.hostId == peerHostId })?.displayKey
                }()
                if let peerKey,
                   let oldPeer = drag.startLayout.displays.first(where: { $0.hostId == peerHostId && $0.displayKey == peerKey }),
                   let newPeer = drag.draftLayout.displays.first(where: { $0.hostId == peerHostId && $0.displayKey == peerKey }) {
                    let dxPeerMm = newPeer.xMm - oldPeer.xMm
                    let dyPeerMm = newPeer.yMm - oldPeer.yMm
                    remoteMmPoint = CGPoint(x: mmPoint.x - dxPeerMm, y: mmPoint.y - dyPeerMm)
                }
            }
            let payload = CalibrationCursorSyncPayload(
                calibrationId: calibrationId,
                visible: true,
                dragging: dragging,
                cursorXMm: Float(remoteMmPoint.x),
                cursorYMm: Float(remoteMmPoint.y)
            )
            peerLink.sendCalibrationCursorSync(payload)
        }
    }

    private func hitTestBlueSeam(at cgPoint: CGPoint) -> BlueSeamHit? {
        guard let layout = activeSeamDrag?.draftLayout ?? effectiveCurrentLayout(),
              let localDisplays = peerLink.localTopology?.displays.filter(\.isActive) else {
            return nil
        }

        let localHostId = peerLink.localHostId
        guard let disp = SoftKvmCalibrationPolicy.matchDisplay(at: cgPoint, in: localDisplays),
              let placement = layout.displays.first(where: { $0.hostId == localHostId && $0.displayKey == disp.displayKey }),
              let border = currentResolution.border(hostId: localHostId, displayKey: disp.displayKey) else {
            return nil
        }

        var bestHit: BlueSeamHit?

        for edge in PeerScreenEdge.allCases {
            let inwardDist: Double
            let tangentPt: Double
            switch edge {
            case .left:
                inwardDist = Double(cgPoint.x) - disp.boundsX
                tangentPt = Double(cgPoint.y) - disp.boundsY
            case .right:
                inwardDist = (disp.boundsX + disp.boundsW) - Double(cgPoint.x)
                tangentPt = Double(cgPoint.y) - disp.boundsY
            case .top:
                inwardDist = Double(cgPoint.y) - disp.boundsY
                tangentPt = Double(cgPoint.x) - disp.boundsX
            case .bottom:
                inwardDist = (disp.boundsY + disp.boundsH) - Double(cgPoint.y)
                tangentPt = Double(cgPoint.x) - disp.boundsX
            }

            guard inwardDist >= -2.0 && inwardDist <= Self.seamHandleHotzoneDepthPt else { continue }

            for seg in border.segments(for: edge) where seg.isBlueSeam {
                guard let seamId = seg.seamId else { continue }
                let inStandardHotzone = SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(
                    inwardDistPt: inwardDist,
                    tangentPt: tangentPt,
                    segmentStartPt: seg.startLogical,
                    segmentEndPt: seg.endLogical
                )
                let inDirectSlop = usesDirectAppKitCapture
                    && inwardDist >= -2.0 && inwardDist <= Self.directSeamHitSlopPt
                    && tangentPt >= seg.startLogical - 2.0 && tangentPt <= seg.endLogical + 2.0
                guard inStandardHotzone || inDirectSlop else { continue }
                guard let seam = currentResolution.seams.first(where: { $0.seamId == seamId }) else { continue }

                let absDist = max(0.0, inwardDist)
                if bestHit == nil || absDist < bestHit!.distanceToEdgePt {
                    bestHit = BlueSeamHit(
                        seam: seam,
                        display: disp,
                        placement: placement,
                        edge: edge,
                        distanceToEdgePt: absDist
                    )
                }
            }
        }

        return bestHit
    }

    private func clampCursorToSeamRail(_ pt: CGPoint, display: PeerDisplayDescriptor, edge: PeerScreenEdge) -> CGPoint {
        let clampedX = PeerLayoutEngine.clamp(Double(pt.x), min: display.boundsX + 1.0, max: display.boundsX + max(display.boundsW - 1.0, 1.0))
        let clampedY = PeerLayoutEngine.clamp(Double(pt.y), min: display.boundsY + 1.0, max: display.boundsY + max(display.boundsH - 1.0, 1.0))
        switch edge {
        case .left:
            return CGPoint(x: display.boundsX + 2.0, y: clampedY)
        case .right:
            return CGPoint(x: display.boundsX + max(display.boundsW - 2.0, 0.0), y: clampedY)
        case .top:
            return CGPoint(x: clampedX, y: display.boundsY + 2.0)
        case .bottom:
            return CGPoint(x: clampedX, y: display.boundsY + max(display.boundsH - 2.0, 0.0))
        }
    }

    private func localProjectedOriginsDiffer(old: UnifiedWorkspaceLayout, newDisplays: [UnifiedDisplayPlacement]) -> Bool {
        let activeLocals = peerLink.localTopology?.displays.filter(\.isActive) ?? []
        guard activeLocals.count >= 2 else { return false }

        var sizes: [String: CGSize] = [:]
        for d in activeLocals {
            sizes[d.displayKey] = CGSize(width: max(d.boundsW, 1.0), height: max(d.boundsH, 1.0))
        }
        let primaryKey = activeLocals.first(where: \.isPrimary)?.displayKey
        var newLayout = old
        newLayout.displays = newDisplays

        let oldProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: old,
            hostId: peerLink.localHostId,
            localDisplaySizes: sizes,
            primaryDisplayKey: primaryKey
        )
        let newProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: newLayout,
            hostId: peerLink.localHostId,
            localDisplaySizes: sizes,
            primaryDisplayKey: primaryKey
        )
        return Self.projectedOriginsDiffer(oldProj, newProj)
    }

    private func peerProjectedOriginsDiffer(old: UnifiedWorkspaceLayout, newDisplays: [UnifiedDisplayPlacement]) -> Bool {
        guard peerLink.isConnected, let peerTopo = peerLink.peerTopology else { return false }
        let activePeers = peerTopo.displays.filter(\.isActive)
        guard activePeers.count >= 2 else { return false }

        var sizes: [String: CGSize] = [:]
        for d in activePeers {
            sizes[d.displayKey] = CGSize(width: max(d.boundsW, 1.0), height: max(d.boundsH, 1.0))
        }
        let primaryKey = activePeers.first(where: \.isPrimary)?.displayKey
        var newLayout = old
        newLayout.displays = newDisplays

        let oldProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: old,
            hostId: peerTopo.hostId,
            localDisplaySizes: sizes,
            primaryDisplayKey: primaryKey
        )
        let newProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: newLayout,
            hostId: peerTopo.hostId,
            localDisplaySizes: sizes,
            primaryDisplayKey: primaryKey
        )
        return Self.projectedOriginsDiffer(oldProj, newProj)
    }

    private func compensateCursorAfterOriginChange(
        cursorBefore: CGPoint,
        changes: [CalibrationOriginCompensation],
        isRemoteInjected: Bool
    ) {
        guard let matched = changes.first(where: { item in
            let oldRect = CGRect(origin: item.oldOrigin, size: item.size)
            return oldRect.insetBy(dx: -2.0, dy: -2.0).contains(cursorBefore)
        }) else {
            return
        }
        let dx = matched.newOrigin.x - matched.oldOrigin.x
        let dy = matched.newOrigin.y - matched.oldOrigin.y
        guard abs(dx) > 0.5 || abs(dy) > 0.5 else { return }

        let rawTarget = CGPoint(x: cursorBefore.x + dx, y: cursorBefore.y + dy)
        let newRect = CGRect(origin: matched.newOrigin, size: matched.size)
        let clamped = CGPoint(
            x: min(max(rawTarget.x, newRect.minX + 1.0), max(newRect.minX + 1.0, newRect.maxX - 1.0)),
            y: min(max(rawTarget.y, newRect.minY + 1.0), max(newRect.minY + 1.0, newRect.maxY - 1.0))
        )
        softKvm.applyCalibrationCursorCompensation(to: clamped, isRemoteInjected: isRemoteInjected)
    }

    private func wirePeerCallbacks() {
        peerLink.isCalibrationActiveProvider = { [weak self] in
            self?.isActive ?? false
        }
        peerLink.onIncomingCalibrationStateSync = { [weak self] payload in
            self?.handleIncomingCalibrationStateSync(payload)
        }
        peerLink.onIncomingCalibrationCursorSync = { [weak self] payload in
            self?.handleIncomingCalibrationCursorSync(payload)
        }
        peerLink.onIncomingCalibrationLayoutApplied = { [weak self] layout, applyToSystem in
            self?.handleIncomingCalibrationLayout(layout, applyToSystem: applyToSystem)
        }
        softKvm.calibrationController = self
    }

    private func wireObservers() {
        linkStatusCancellable = peerLink.$linkStatus.sink { [weak self] status in
            Task { @MainActor [weak self] in
                guard let self, self.isActive else { return }
                let connected: Bool
                if case .connected = status {
                    connected = true
                } else {
                    connected = false
                }
                if !connected && (!self.isInitiator || self.startedWithConnectedPeer) {
                    AppLogger.shared.warning("实屏校准期间对端断连，立即安全退出", category: .peer)
                    self.abortCalibration(reason: "abort_safety", notifyPeer: false)
                }
            }
        }

        layoutCancellable = peerLink.$unifiedLayout.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive, self.activeSeamDrag == nil else { return }
                self.scheduleCoalescedOverlayRefresh(updateGuides: true)
            }
        }

        localTopoCancellable = peerLink.$localTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive, self.activeSeamDrag == nil else { return }
                self.scheduleCoalescedOverlayRefresh()
            }
        }

        peerTopoCancellable = peerLink.$peerTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive, self.activeSeamDrag == nil else { return }
                self.scheduleCoalescedOverlayRefresh()
            }
        }

        let wsCenter = NSWorkspace.shared.notificationCenter
        let sleepNames: [NSNotification.Name] = [
            NSWorkspace.screensDidSleepNotification,
            NSWorkspace.willSleepNotification,
            NSWorkspace.sessionDidResignActiveNotification,
        ]
        for name in sleepNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self, self.isActive else { return }
                    self.abortCalibration(reason: "abort_safety", notifyPeer: true)
                }
            }
            workspaceObservers.append(obs)
        }

        let lockObs = DistributedNotificationCenter.default().addObserver(
            forName: NSNotification.Name("com.apple.screenIsLocked"),
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive else { return }
                self.abortCalibration(reason: "abort_safety", notifyPeer: true)
            }
        }
        distributedObservers.append(lockObs)

        screenParamsObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, self.isActive else { return }
                self.scheduleCoalescedOverlayRefresh()
            }
        }
    }

    private func resetInactivityTimer() {
        guard isActive else {
            inactivityTimer?.invalidate()
            inactivityTimer = nil
            return
        }
        lastActivityUptimeMs = currentUptimeMs()
        guard inactivityTimer == nil else { return }
        let timeoutMs = Int64((Self.inactivityTimeoutSeconds * 1000.0).rounded())
        let timer = Timer(timeInterval: Self.inactivityPatrolIntervalSeconds, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive else { return }
                if (self.currentUptimeMs() - self.lastActivityUptimeMs) >= timeoutMs {
                    AppLogger.shared.warning("实屏校准 10 分钟无操作超时，已自动安全退出", category: .peer)
                    self.abortCalibration(reason: "abort_safety", notifyPeer: true)
                }
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        inactivityTimer = timer
    }

    private func currentCursorCGPoint() -> CGPoint? {
        if usesDirectAppKitCapture {
            return currentCocoaMouseLocationInCG()
        }
        return CGEvent(source: nil)?.location ?? currentCocoaMouseLocationInCG()
    }

    private func currentCocoaMouseLocationInCG() -> CGPoint {
        CalibrationCoordinateTransform.cocoaScreenPointToCG(
            NSEvent.mouseLocation,
            primaryScreenHeight: Self.primaryScreenHeight()
        )
    }

    private static func primaryScreenHeight() -> CGFloat {
        if let primary = NSScreen.screens.first(where: { $0.frame.origin == .zero }), primary.frame.height > 0 {
            return primary.frame.height
        }
        let cgBounds = CGDisplayBounds(CGMainDisplayID())
        if cgBounds.height > 0 {
            return cgBounds.height
        }
        return NSScreen.main?.frame.height ?? 1080.0
    }

    private func currentUptimeMs() -> Int64 {
        Int64((ProcessInfo.processInfo.systemUptime * 1000.0).rounded())
    }

    // MARK: - 6. 纯几何静态辅助（与 PeerLayoutEngine.applySeamTangentDelta 严格同构）

    static func doesRemoteStartWinLWW(
        localTsMs: Int64,
        localInitiatorHostId: String,
        remoteTsMs: Int64,
        remoteInitiatorHostId: String
    ) -> Bool {
        if remoteTsMs != localTsMs {
            return remoteTsMs > localTsMs
        }
        return remoteInitiatorHostId > localInitiatorHostId
    }

    static func isDraggedDisplayFixed(
        layout: UnifiedWorkspaceLayout,
        seam: WorkspaceSeamDescriptor,
        draggedHostId: String,
        draggedDisplayKey: String,
        anchorHostId: String
    ) -> Bool {
        guard let dispA = layout.displays.first(where: { $0.hostId == seam.anchorHostId && $0.displayKey == seam.anchorDisplayKey }),
              let dispB = layout.displays.first(where: { $0.hostId == seam.targetHostId && $0.displayKey == seam.targetDisplayKey }) else {
            return true
        }
        let fixedIsA = resolveFixedIsA(layout: layout, dispA: dispA, dispB: dispB, anchorHostId: anchorHostId)
        let fixed = fixedIsA ? dispA : dispB
        return fixed.hostId == draggedHostId && fixed.displayKey == draggedDisplayKey
    }

    private static func actualAppliedSeamDeltaMm(
        oldLayout: UnifiedWorkspaceLayout,
        newLayout: UnifiedWorkspaceLayout,
        seam: WorkspaceSeamDescriptor,
        anchorHostId: String
    ) -> Double {
        guard let dispA = oldLayout.displays.first(where: { $0.hostId == seam.anchorHostId && $0.displayKey == seam.anchorDisplayKey }),
              let dispB = oldLayout.displays.first(where: { $0.hostId == seam.targetHostId && $0.displayKey == seam.targetDisplayKey }) else {
            return 0.0
        }
        let fixedIsA = resolveFixedIsA(layout: oldLayout, dispA: dispA, dispB: dispB, anchorHostId: anchorHostId)
        let movingOld = fixedIsA ? dispB : dispA
        guard let movingNew = newLayout.displays.first(where: { $0.hostId == movingOld.hostId && $0.displayKey == movingOld.displayKey }) else {
            return 0.0
        }
        switch seam.axis {
        case .vertical:
            return movingNew.yMm - movingOld.yMm
        case .horizontal:
            return movingNew.xMm - movingOld.xMm
        }
    }

    private static func resolveFixedIsA(
        layout: UnifiedWorkspaceLayout,
        dispA: UnifiedDisplayPlacement,
        dispB: UnifiedDisplayPlacement,
        anchorHostId: String
    ) -> Bool {
        if dispA.hostId != dispB.hostId {
            if !anchorHostId.isEmpty {
                if dispA.hostId == anchorHostId { return true }
                if dispB.hostId == anchorHostId { return false }
            }
            if dispA.isPrimary != dispB.isPrimary { return dispA.isPrimary }
            return true
        }
        if dispA.isPrimary != dispB.isPrimary {
            return dispA.isPrimary
        }
        if let hostPrimary = layout.displays.first(where: { $0.hostId == dispA.hostId && $0.isPrimary }) {
            let distA = hypot(dispA.midXMm - hostPrimary.midXMm, dispA.midYMm - hostPrimary.midYMm)
            let distB = hypot(dispB.midXMm - hostPrimary.midXMm, dispB.midYMm - hostPrimary.midYMm)
            if abs(distA - distB) > 1e-6 {
                return distA < distB
            }
        }
        return true
    }

    private static func projectedOriginsDiffer(
        _ lhs: [ProjectedOsDisplayOrigin],
        _ rhs: [ProjectedOsDisplayOrigin]
    ) -> Bool {
        guard lhs.count == rhs.count else { return true }
        let rhsByKey = Dictionary(uniqueKeysWithValues: rhs.map { ($0.displayKey, $0) })
        for item in lhs {
            guard let other = rhsByKey[item.displayKey] else { return true }
            if abs(item.osX - other.osX) > 1 || abs(item.osY - other.osY) > 1 {
                return true
            }
        }
        return false
    }

    private static func distanceSquaredToDisplay(_ pt: CGPoint, _ d: PeerDisplayDescriptor) -> Double {
        let cx = PeerLayoutEngine.clamp(Double(pt.x), min: d.boundsX, max: d.boundsX + max(d.boundsW, 1.0))
        let cy = PeerLayoutEngine.clamp(Double(pt.y), min: d.boundsY, max: d.boundsY + max(d.boundsH, 1.0))
        let dx = Double(pt.x) - cx
        let dy = Double(pt.y) - cy
        return dx * dx + dy * dy
    }
}
