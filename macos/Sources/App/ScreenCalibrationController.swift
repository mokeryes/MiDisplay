import AppKit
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
    static let seamHandleHotzoneDepthPt: Double = SoftKvmCalibrationPolicy.blueSeamHandleDepthPt
    static let seamHandleHotzoneHalfLengthPt: Double = SoftKvmCalibrationPolicy.blueSeamHandleHalfLengthPt
    static let cursorSyncIntervalMs: Int64 = 16 // 60Hz (16ms 节流)
    static let inactivityTimeoutSeconds: TimeInterval = 600.0 // 10 分钟无操作自动安全退出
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

    private unowned let peerLink: PeerLinkController
    private unowned let softKvm: SoftKvmController
    private let overlay = ScreenCalibrationOverlayController()

    private var nextLocalCalibrationId: UInt32 = 0
    private var sessionTsMs: Int64 = 0
    private var startedWithConnectedPeer: Bool = false
    private var currentResolution = WorkspaceSeamResolution(seams: [], borders: [])
    private var lastCommittedLayout: UnifiedWorkspaceLayout?
    private var lastCursorSyncSentMs: Int64 = 0
    private var lastLocalCursorMm: CGPoint?
    private var inactivityTimer: Timer?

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

        wirePeerCallbacks()
        wireObservers()
    }

    deinit {
        inactivityTimer?.invalidate()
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
        let resolvedDriverHostId = SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
            localHostId: localHostId,
            peerHostId: peerHostId,
            peerConnected: peerLink.isConnected,
            currentState: softKvm.currentState,
            isKvmEnabled: softKvm.isEnabled,
            persistentRole: softKvm.role
        )

        calibrationId = nextLocalCalibrationId
        initiatorHostId = localHostId
        activeDriverHostId = resolvedDriverHostId
        sessionTsMs = tsMs
        isInitiator = true
        isActive = true
        hasIntraHostOriginChanges = false
        startedWithConnectedPeer = peerLink.isConnected
        activeSeamDrag = nil
        liveDraftDisplays = nil
        lastCommittedLayout = effectiveCurrentLayout()
        lastCursorSyncSentMs = 0

        if peerLink.isConnected {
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
        renderOverlayNow(preferredInitiatorScreenPoint: currentCursorCGPoint())
        if let cursorPt = currentCursorCGPoint() {
            updateGuidesAndBroadcastCursor(cgPoint: cursorPt, dragging: false, forceSend: true)
        }
        resetInactivityTimer()

        AppLogger.shared.info(
            "实屏校准已启动 (id=#\(calibrationId), dualHost=\(startedWithConnectedPeer), driver=\(activeDriverHostId == localHostId ? "local" : "peer"), localRoleBefore=\(softKvm.role.rawValue))",
            category: .peer
        )
    }

    func commitAndFinishCalibration() {
        guard isActive else { return }
        let finalId = calibrationId
        let finalInitiator = initiatorHostId
        let finalDriver = activeDriverHostId
        let hadIntraChanges = hasIntraHostOriginChanges

        // 若仍在拖蓝边时被外部按钮触发完成，先落盘草稿
        var finalLayout = activeSeamDrag?.draftLayout ?? effectiveCurrentLayout()
        activeSeamDrag = nil
        liveDraftDisplays = nil
        overlay.hideDragReadout()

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
                if let changes, !changes.isEmpty {
                    onRefreshLocalDisplays?()
                    if let cursorBefore {
                        compensateCursorAfterOriginChange(cursorBefore: cursorBefore, changes: changes, isRemoteInjected: false)
                    }
                }
            }

            peerLink.commitCalibrationUnifiedLayout(layout, broadcastToPeer: peerLink.isConnected)
        }

        if peerLink.isConnected {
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

        teardownCalibrationSession(logReason: "user_commit", preserveKvmSession: true)
    }

    func abortCalibration(reason: String, notifyPeer: Bool) {
        guard isActive else { return }
        let finalId = calibrationId
        let finalInitiator = initiatorHostId
        let finalDriver = activeDriverHostId

        if notifyPeer && peerLink.isConnected {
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
            draggedIsFixed: draggedIsFixed,
            lastDeltaMm: 0.0,
            isRemoteInjected: isRemoteInjected
        )
        liveDraftDisplays = layout.displays

        overlay.updateHoverAndDragState(hoveredSeamId: hit.seam.seamId, draggingSeamId: hit.seam.seamId)
        overlay.updateDragDeltaReadout(deltaMm: 0.0, cursorCGPoint: clampedStart, edge: hit.edge)
        updateGuidesAndBroadcastCursor(
            cgPoint: clampedStart,
            dragging: true,
            forceSend: true,
            overrideLayout: layout
        )
        return clampedStart
    }

    /// 蓝带拖拽中：忽略法向抖动，仅沿切向换算 `Δmm` 并实时内存预览（0 网络布局写回、0 OS 调用），返回钳位在边内 2pt 的新光标坐标
    func handleLeftMouseDragged(
        deltaX: Double,
        deltaY: Double,
        fallbackCGPoint: CGPoint?,
        isRemoteInjected: Bool
    ) -> CGPoint? {
        guard isActive, var drag = activeSeamDrag, drag.isRemoteInjected == isRemoteInjected else {
            return nil
        }
        resetInactivityTimer()

        let disp = drag.display
        var nextPt = drag.dragCursorCGPoint
        switch drag.seam.axis {
        case .vertical:
            let nextY: Double
            if abs(deltaY) > 1e-6 {
                nextY = Double(drag.dragCursorCGPoint.y) + deltaY
            } else if let fb = fallbackCGPoint {
                nextY = Double(fb.y)
            } else {
                nextY = Double(drag.dragCursorCGPoint.y)
            }
            nextPt.y = CGFloat(PeerLayoutEngine.clamp(nextY, min: disp.boundsY + 1.0, max: disp.boundsY + max(disp.boundsH - 1.0, 1.0)))
            nextPt.x = CGFloat(drag.edge == .left ? (disp.boundsX + 2.0) : (disp.boundsX + max(disp.boundsW - 2.0, 0.0)))

        case .horizontal:
            let nextX: Double
            if abs(deltaX) > 1e-6 {
                nextX = Double(drag.dragCursorCGPoint.x) + deltaX
            } else if let fb = fallbackCGPoint {
                nextX = Double(fb.x)
            } else {
                nextX = Double(drag.dragCursorCGPoint.x)
            }
            nextPt.x = CGFloat(PeerLayoutEngine.clamp(nextX, min: disp.boundsX + 1.0, max: disp.boundsX + max(disp.boundsW - 1.0, 1.0)))
            nextPt.y = CGFloat(drag.edge == .top ? (disp.boundsY + 2.0) : (disp.boundsY + max(disp.boundsH - 2.0, 0.0)))
        }

        let pointerDeltaMm: Double
        switch drag.seam.axis {
        case .vertical:
            let mmPerPt = drag.placement.heightMm / max(disp.boundsH, 1.0)
            pointerDeltaMm = Double(nextPt.y - drag.startCursorCGPoint.y) * mmPerPt
        case .horizontal:
            let mmPerPt = drag.placement.widthMm / max(disp.boundsW, 1.0)
            pointerDeltaMm = Double(nextPt.x - drag.startCursorCGPoint.x) * mmPerPt
        }

        let signedDeltaMm = drag.draggedIsFixed ? pointerDeltaMm : -pointerDeltaMm
        let nextDraft = PeerLayoutEngine.applySeamTangentDelta(
            layout: drag.startLayout,
            seamId: drag.seam.seamId,
            deltaMm: signedDeltaMm,
            anchorHostId: initiatorHostId
        )

        let actualSignedApplied = Self.actualAppliedSeamDeltaMm(
            oldLayout: drag.startLayout,
            newLayout: nextDraft,
            seam: drag.seam,
            anchorHostId: initiatorHostId
        )
        let displayReadoutMm = drag.draggedIsFixed ? actualSignedApplied : -actualSignedApplied

        drag.dragCursorCGPoint = nextPt
        drag.draftLayout = nextDraft
        drag.lastDeltaMm = displayReadoutMm
        activeSeamDrag = drag
        liveDraftDisplays = nextDraft.displays

        // 仅内存更新浮层红/蓝边界、读数胶囊与辅助线预览（0 网络布局写回、0 OS 调用）
        renderOverlay(withLayout: nextDraft, hoveredSeamId: drag.seam.seamId, draggingSeamId: drag.seam.seamId)
        overlay.updateDragDeltaReadout(deltaMm: displayReadoutMm, cursorCGPoint: nextPt, edge: drag.edge)
        updateGuidesAndBroadcastCursor(
            cgPoint: nextPt,
            dragging: true,
            forceSend: false,
            overrideLayout: nextDraft
        )
        return nextPt
    }

    /// 蓝带拖动松手瞬间即时生效：跨机边仅发 `0x11(applyToSystem: false)`；同机多屏立即 `.forSession` + 光标补偿 + 4000ms 防回环
    func handleLeftMouseUp(isRemoteInjected: Bool) -> Bool {
        guard isActive, let drag = activeSeamDrag, drag.isRemoteInjected == isRemoteInjected else {
            return false
        }
        resetInactivityTimer()
        activeSeamDrag = nil
        liveDraftDisplays = nil
        overlay.hideDragReadout()

        let finalDisplays = drag.draftLayout.displays
        let localIntraChanged = localProjectedOriginsDiffer(old: drag.startLayout, newDisplays: finalDisplays)
        let peerIntraChanged = peerProjectedOriginsDiffer(old: drag.startLayout, newDisplays: finalDisplays)
        let layoutChanged = (drag.draftLayout.displays != drag.startLayout.displays)

        if layoutChanged {
            let stamped = UnifiedWorkspaceLayout(
                v: PeerWireConstants.protocolVersion,
                updatedAtMs: peerLink.canonicalNowMs(),
                updatedByHostId: peerLink.localHostId,
                applyToSystem: peerIntraChanged,
                displays: finalDisplays
            )

            if localIntraChanged {
                let cursorBefore = drag.dragCursorCGPoint
                let changes = peerLink.applyUnifiedLayoutToLocalSystem(
                    stamped,
                    configureOption: .forSession,
                    suppressWindowMs: Self.calibrationSuppressWindowMs,
                    forceApplyEvenIfUnchanged: false
                )
                hasIntraHostOriginChanges = true
                onRefreshLocalDisplays?()
                if let changes, !changes.isEmpty {
                    compensateCursorAfterOriginChange(
                        cursorBefore: cursorBefore,
                        changes: changes,
                        isRemoteInjected: isRemoteInjected
                    )
                }
            }

            lastCommittedLayout = stamped
            peerLink.commitCalibrationUnifiedLayout(stamped, broadcastToPeer: peerLink.isConnected)
        }

        let currentPt = isRemoteInjected ? softKvm.currentInjectedCursorPos : (currentCursorCGPoint() ?? drag.dragCursorCGPoint)
        let hoverHit = hitTestBlueSeam(at: currentPt)
        renderOverlayNow(hoveredSeamId: hoverHit?.seam.seamId, draggingSeamId: nil)
        updateGuidesAndBroadcastCursor(cgPoint: currentPt, dragging: false, forceSend: true)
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
        lastCursorSyncSentMs = 0

        softKvm.enterCalibrationSession(asDriver: localIsDriver)
        renderOverlayNow(preferredInitiatorScreenPoint: localIsInitiator ? currentCursorCGPoint() : nil)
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
            let cursorBefore = softKvm.currentState.isControlledByPeer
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
                        isRemoteInjected: softKvm.currentState.isControlledByPeer
                    )
                }
            }
        }
        renderOverlayNow()
    }

    // MARK: - 5. 内部渲染、几何判定、坐标补偿与观察者接线

    private func teardownCalibrationSession(logReason: String, preserveKvmSession: Bool) {
        inactivityTimer?.invalidate()
        inactivityTimer = nil
        activeSeamDrag = nil
        liveDraftDisplays = nil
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

        overlay.hideAll()
        softKvm.exitCalibrationSession(preserveActiveSession: preserveKvmSession)

        AppLogger.shared.info("实屏校准已结束 (reason=\(logReason), preserveKvm=\(preserveKvmSession))", category: .peer)
    }

    private func effectiveCurrentLayout() -> UnifiedWorkspaceLayout? {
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
            draggingSeamId: draggingSeamId
        )
    }

    private func updateGuidesAndBroadcastCursor(
        cgPoint: CGPoint,
        dragging: Bool,
        forceSend: Bool,
        overrideLayout: UnifiedWorkspaceLayout? = nil
    ) {
        guard isActive,
              let layout = overrideLayout ?? activeSeamDrag?.draftLayout ?? effectiveCurrentLayout(),
              let localDisplays = peerLink.localTopology?.displays.filter(\.isActive),
              !localDisplays.isEmpty else {
            return
        }

        let matchedDisplay = localDisplays.first(where: { disp in
            let rect = CGRect(x: disp.boundsX, y: disp.boundsY, width: disp.boundsW, height: disp.boundsH)
            return rect.insetBy(dx: -1.5, dy: -1.5).contains(cgPoint)
        }) ?? localDisplays.min(by: { lhs, rhs in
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
        overlay.updateCrossScreenGuides(cursorMm: mmPoint, visible: true, dragging: dragging)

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
        guard let disp = localDisplays.first(where: { d in
            let rect = CGRect(x: d.boundsX, y: d.boundsY, width: d.boundsW, height: d.boundsH)
            return rect.insetBy(dx: -1.5, dy: -1.5).contains(cgPoint)
        }),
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
                guard SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(
                    inwardDistPt: inwardDist,
                    tangentPt: tangentPt,
                    segmentStartPt: seg.startLogical,
                    segmentEndPt: seg.endLogical
                ) else { continue }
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
                self.renderOverlayNow()
                if let mm = self.lastLocalCursorMm {
                    self.overlay.updateCrossScreenGuides(cursorMm: mm, visible: true, dragging: false)
                }
            }
        }

        localTopoCancellable = peerLink.$localTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive, self.activeSeamDrag == nil else { return }
                self.renderOverlayNow()
            }
        }

        peerTopoCancellable = peerLink.$peerTopology.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive, self.activeSeamDrag == nil else { return }
                self.renderOverlayNow()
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
                self.renderOverlayNow()
            }
        }
    }

    private func resetInactivityTimer() {
        inactivityTimer?.invalidate()
        guard isActive else {
            inactivityTimer = nil
            return
        }
        let timer = Timer(timeInterval: Self.inactivityTimeoutSeconds, repeats: false) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isActive else { return }
                AppLogger.shared.warning("实屏校准 10 分钟无操作超时，已自动安全退出", category: .peer)
                self.abortCalibration(reason: "abort_safety", notifyPeer: true)
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        inactivityTimer = timer
    }

    private func currentCursorCGPoint() -> CGPoint? {
        CGEvent(source: nil)?.location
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
