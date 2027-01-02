import AppKit
import ApplicationServices
import Carbon.HIToolbox
import Combine
import Foundation
import ImageIO
import UniformTypeIdentifiers

// MARK: - 双机剪贴板 & 无限文件流应用层控制器（Pasteboard 轮询 + 动态 Cmd+V 热键 + 250ms 聊天直贴回放 + 两级进度协调）

@MainActor
final class ClipboardSyncController: ObservableObject {
    private static let cmdVHotKeySignature: OSType = 0x4D53_4356 // 'MSCV'
    private static let cmdVHotKeyId: UInt32 = 1
    private static let tombstoneTTLSeconds: TimeInterval = 60.0
    private static let maxActiveReceiveSlots: Int = 4
    private static let maxTotalOngoingTransfers: Int = 8
    private static let failedTransferFadeSeconds: TimeInterval = 4.5

    @Published var isEnabled: Bool {
        didSet {
            guard isEnabled != oldValue else { return }
            Config.clipboardSyncEnabled = isEnabled
            engine.isEnabled = isEnabled
            if transferEngineBackend == .rustCoreV3 {
                rustBridge?.setClipboardSyncEnabled(isEnabled)
            }
            if !isEnabled { clearPresentedFileIndex() }
            syncHistoryOwner()
            restartPasteboardPolling(refresh: true)
            reconcileCmdVInterception()
            AppLogger.shared.info("双机剪贴板与跨机文件粘贴同步已\(isEnabled ? "开启" : "关闭")", category: .peer)
        }
    }

    @Published var defaultPasteDirectoryPath: String {
        didSet {
            guard defaultPasteDirectoryPath != oldValue else { return }
            Config.defaultPasteDirectoryPath = defaultPasteDirectoryPath
        }
    }

    @Published private(set) var armedRemoteFileIndex: RemoteFileIndexPayload?
    @Published private(set) var transfers: [TransferProgressSnapshot] = []
    @Published private(set) var activeTransfer: TransferProgressSnapshot?
    @Published private(set) var historyRevision: UInt64 = 0
    @Published private(set) var isMenuBarTransferIndicatorActive: Bool = false
    @Published private(set) var menuBarTransferProgress: Double?
    @Published private(set) var transferEngineBackend: TransferEngineBackend
    @Published private(set) var negotiatedTransferProtocol: NegotiatedTransferProtocol

    var runningTransferCount: Int {
        transfers.filter { $0.phase.isRunning }.count
    }

    var pausedTransferCount: Int {
        transfers.filter { $0.phase.isPaused }.count
    }

    var menuBarTransferTooltip: String? {
        let running = transfers.filter { $0.phase.isRunning }
        let paused = transfers.filter { $0.phase.isPaused }

        if !running.isEmpty && !paused.isEmpty {
            return "MiDisplay · \(running.count) 项传输中，\(paused.count) 项已暂停"
        }
        if running.count > 1 {
            if let pct = Self.weightedPercentageInt(for: running) {
                return "MiDisplay · 正在传输 \(running.count) 项 · \(pct)%"
            }
            return "MiDisplay · 正在传输 \(running.count) 项"
        }
        if let only = running.first {
            let pct = only.manifestFinal ? " · \(only.percentageInt)%" : ""
            return "MiDisplay · \(only.direction.verbText) \(only.title)\(pct)"
        }
        if !paused.isEmpty {
            return "MiDisplay · 已暂停 \(paused.count) 项传输（点击面板继续）"
        }
        return nil
    }

    /// 跨设备拖拽回调（由 `AppState` 与 `SoftKvmController` 双向接线，与常规剪贴板状态机 100% 物理隔离）
    var onInboundDragOverlayChanged: (@MainActor (CursorPortalOverlayController.DragOverlayState) -> Void)?
    var onInboundRemoteDragTerminated: (@MainActor (String) -> Void)?
    var currentDropCursorProvider: (@MainActor () -> CGPoint)?
    var kvmStateProvider: (@MainActor () -> SoftKvmState)?
    var kvmActiveSessionIdProvider: (@MainActor () -> UInt32?)?
    var isReverseInboundDragEligibleProvider: (@MainActor () -> Bool)?
    var onReverseDragSyncReceived: (@MainActor (DragSessionSyncPayload) -> Void)?

    let engine: ClipboardSyncEngine
    let rustBridge: RustClipboardFileBridge?
    /// 引擎归属的剪贴板历史（10 条）、传输完成归档（20 条）与 4 KiB JPEG 缩略图元数据存储（跨 GUI 启停持久留存）
    let historyStore = TransferAndClipboardHistoryStore()
    private unowned let peerLink: PeerLinkController
    private let capsuleController = TransferCapsuleController()
    private var peerOwnerCancellable: AnyCancellable?
    private var isStopped = false
    private var activeInboundDragSession: DragSessionSyncPayload?
    private var rustTransferNumericIds: [String: UInt64] = [:]
    private var nextRustTransferNumericId: UInt64 = 1

    private var pasteboardTimer: Timer?
    private var clockGate = ClipboardClockGate()
    private var clockTimeout: Timer?
    private var pollingSession: UInt64 = 0
    private var waitingBulkChangeCount: Int?
    private var pendingEncodeChangeCount: Int?
    private var encodeGeneration: UInt64 = 0
    private var remoteImageApplyGeneration: UInt64 = 0
    private nonisolated let codecQueue = DispatchQueue(label: "com.midisplay.clipboard.codec", qos: .userInitiated)
    private var lastObservedChangeCount: Int
    private var isResolvingPasteTarget = false
    private let uiPromptDelegate: EngineUiPromptDelegate

    // 动态 Carbon Cmd+V 热键（仅当远程文件索引激活且链路在线时注册；平时 100% 不拦截原生 Cmd+V）
    private var cmdVEventHandlerRef: EventHandlerRef?
    private var cmdVHotKeyRef: EventHotKeyRef?
    private var isReplayDisarmed = false
    private var replayRearmWorkItem: DispatchWorkItem?

    // 多路并行传输状态、FIFO 序号防乱序、60s 终态墓碑防复活、独立淡出定时器
    private var transfersById: [String: TransferProgressSnapshot] = [:]
    private var transferOrderById: [String: UInt64] = [:]
    private var nextTransferOrder: UInt64 = 0
    private var lastSequenceByTransferId: [String: UInt64] = [:]
    private var terminatedTransferIds: [String: TimeInterval] = [:]
    private var autoFadeWorkItems: [String: DispatchWorkItem] = [:]

    private struct PendingPullContext {
        let transferId: String
        let targetKind: PasteTargetKind
        let startedAtUptime: TimeInterval
        let isDragDrop: Bool
        let isDropFallbackToDefault: Bool
        let fallbackPathSummary: String?
    }
    private var pendingPullContexts: [String: PendingPullContext] = [:]

    init(
        peerLink: PeerLinkController,
        uiPromptDelegate: EngineUiPromptDelegate? = nil
    ) {
        self.peerLink = peerLink
        self.uiPromptDelegate = uiPromptDelegate ?? AppKitEngineUiPromptDelegate()
        let initialEnabled = Config.clipboardSyncEnabled
        self.isEnabled = initialEnabled
        self.defaultPasteDirectoryPath = Config.defaultPasteDirectoryPath
        self.lastObservedChangeCount = NSPasteboard.general.changeCount

        let initialBackend = TransferEngineBackend.resolve()
        let initializedBridge: RustClipboardFileBridge?
        if initialBackend == .rustCoreV3 {
            initializedBridge = RustClipboardFileBridge(
                hostId: peerLink.localHostId,
                hostName: Host.current().localizedName ?? "MiDisplay-Mac",
                osTag: "macos",
                transferEngineV3Enabled: true
            )
            initializedBridge?.setClipboardSyncEnabled(initialEnabled)
        } else {
            initializedBridge = nil
        }
        self.rustBridge = initializedBridge
        self.transferEngineBackend = (initializedBridge != nil) ? .rustCoreV3 : .legacy
        self.negotiatedTransferProtocol = .v2Legacy

        let transport = PeerConnectionSynergyTransport(engine: peerLink.connection)
        self.engine = ClipboardSyncEngine(
            localHostId: peerLink.localHostId,
            transport: transport
        )
        self.engine.fileStream.supportsRustChunks = { [weak initializedBridge] in
            initializedBridge?.negotiateProtocol(peerCapabilityFlags: CAP_FILE_PULL_STREAM) == .v3RustBlake3Lz4
        }
        self.engine.fileStream.onChunkProtocol = { [weak self] selected in
            DispatchQueue.main.async { [weak self] in
                self?.negotiatePeerTransferProtocol(peerCapabilities: selected ? CAP_FILE_PULL_STREAM : 0)
            }
        }
        self.engine.isEnabled = initialEnabled
        // Old peers omit the watermark. Seed outgoing copies only, so their
        // first incoming copy can still be accepted after a local restart.
        let seed = Date().timeIntervalSince1970 * 1000
        if seed.isFinite, seed >= 0, seed <= Double(PeerHostTopology.maxClipboardClock) {
            engine.observeClock(UInt64(seed))
        }
        peerLink.clipboardClockProvider = { [weak engine] in engine?.clockWatermark ?? 0 }
        peerLink.onPeerClipboardClock = { [weak self] clock, reply in
            guard let self, self.engine.observeClock(clock), self.clockGate.receiveHello(reply: reply) else { return }
            self.clockTimeout?.invalidate()
            self.clockTimeout = nil
            self.pollPasteboardIfNeeded()
        }

        historyStore.onChange = { [weak self] in
            self?.historyRevision &+= 1
        }
        syncHistoryOwner()

        wireEngineCallbacks()
        wireCapsuleCallbacks()
        wirePeerLinkObservers()
        engine.attach(to: peerLink.connection)
        wireCrossDeviceDragHandlers()
        Self.cleanupLegacyPasteStagingAsync()

        restartPasteboardPolling(refresh: peerLink.isConnected)
        reconcileCmdVInterception()
    }

    deinit {
        if let ref = cmdVHotKeyRef {
            UnregisterEventHotKey(ref)
        }
        if let handler = cmdVEventHandlerRef {
            RemoveEventHandler(handler)
        }
    }

    var defaultPasteDirectoryURL: URL {
        URL(fileURLWithPath: defaultPasteDirectoryPath, isDirectory: true)
    }

    var displayDefaultPasteDirectoryPath: String {
        (defaultPasteDirectoryPath as NSString).abbreviatingWithTildeInPath
    }

    func stop() {
        isStopped = true
        peerOwnerCancellable?.cancel()
        peerOwnerCancellable = nil
        peerLink.onClipboardSessionChanged = nil
        peerLink.onPeerClipboardClock = nil
        peerLink.clipboardClockProvider = nil
        stopPasteboardPolling()
        remoteImageApplyGeneration &+= 1
        engine.isEnabled = false
        historyStore.resetAll()
        replayRearmWorkItem?.cancel()
        replayRearmWorkItem = nil
        for (_, work) in autoFadeWorkItems {
            work.cancel()
        }
        autoFadeWorkItems.removeAll()
        unregisterCmdVHotKey()
        if let handler = cmdVEventHandlerRef {
            RemoveEventHandler(handler)
            cmdVEventHandlerRef = nil
        }
        capsuleController.hide()
        clearInboundDragSession()
        rustBridge?.clearRemoteFileIndex()
        rustBridge?.revokeDrag(dragId: nil)
    }

    // MARK: - 引擎归属剪贴板历史（10 条）与传输归档（20 条）访问 API（CLI / RPC / GUI 共用）

    private var currentHistoryPeerContext: ClipboardHistoryPeerContext {
        ClipboardHistoryPeerContext(
            isEnabled: isEnabled && !isStopped,
            localHostId: peerLink.localHostId,
            localHostName: peerLink.localHostName,
            pairedPeerHostId: peerLink.pairedPeer?.peerHostId,
            pairedPeerHostName: peerLink.pairedPeer?.peerHostName,
            pairedPeerOs: peerLink.pairedPeer?.peerOs,
            connectedPeerHostId: peerLink.connectedPeerHostId,
            connectedPeerHostName: peerLink.connectedPeerHostName,
            connectedPeerOs: peerLink.connectedPeerOs
        )
    }

    func syncHistoryOwner() {
        _ = historyStore.syncOwner(
            isEnabled: isEnabled && !isStopped,
            pairedPeerHostId: peerLink.pairedPeer?.peerHostId
        )
    }

    func clearClipboardHistory() {
        syncHistoryOwner()
        historyStore.clearClipboardHistory()
    }

    @discardableResult
    func copyHistoryItem(entryId: String) -> Bool {
        syncHistoryOwner()
        guard isEnabled, !isStopped,
              let item = historyStore.clipboardItem(byEntryId: entryId),
              item.canCopy else {
            return false
        }
        copyReceived(item.text, item.png)
        return true
    }

    func clipboardHistoryMetadata(
        limit: Int? = nil,
        includeThumbnails: Bool = true
    ) -> [ClipboardHistoryEntryMetadata] {
        syncHistoryOwner()
        guard isEnabled, !isStopped else { return [] }
        return historyStore.clipboardHistoryMetadata(limit: limit, includeThumbnails: includeThumbnails)
    }

    func transferHistoryMetadata(
        includeFinished: Bool = true,
        includeThumbnails: Bool = true
    ) -> [TransferHistoryEntryMetadata] {
        syncHistoryOwner()
        guard isEnabled, !isStopped else { return [] }
        return historyStore.transferHistoryMetadata(
            liveTransfers: transfers,
            includeFinished: includeFinished,
            includeThumbnails: includeThumbnails
        )
    }

    // MARK: - TransferEngineV3 灰度切换与对端协议协商

    /// 运行时灰度切换 `TransferEngineV3`（保持 `Config.transferEngineV3Enabled` 与 `rustBridge` 状态同步）。
    func setTransferEngineV3Enabled(_ enabled: Bool) {
        Config.transferEngineV3Enabled = enabled
        rustBridge?.setTransferEngineV3Enabled(enabled)
        if enabled, let rustBridge, rustBridge.isTransferEngineV3Enabled() {
            transferEngineBackend = .rustCoreV3
            rustBridge.setClipboardSyncEnabled(isEnabled)
            if let armed = armedRemoteFileIndex {
                mirrorRemoteFileIndexToRust(armed)
            }
            negotiatedTransferProtocol = .v2Legacy
        } else {
            transferEngineBackend = .legacy
            negotiatedTransferProtocol = .v2Legacy
        }
        AppLogger.shared.info(
            "文件传输引擎后端已切换为 \(transferEngineBackend.rawValue) (protocol=\(negotiatedTransferProtocol.rawValue))",
            category: .peer
        )
    }

    /// 对端能力协商：旧对端缺失 `CAP_FILE_PULL_STREAM` 时自动降级为 `v2Legacy`。
    @discardableResult
    func negotiatePeerTransferProtocol(peerCapabilities: UInt64) -> NegotiatedTransferProtocol {
        guard transferEngineBackend == .rustCoreV3, let rustBridge else {
            negotiatedTransferProtocol = .v2Legacy
            return .v2Legacy
        }
        let negotiated = rustBridge.negotiateProtocol(peerCapabilityFlags: peerCapabilities)
        negotiatedTransferProtocol = negotiated
        return negotiated
    }

    // MARK: - 方案 #2/#4 跨设备文件拖拽令牌授权与 0x2B/0x2C 独立通道（绝不触碰 ClipboardSyncEngine 时钟与剪贴板）

    /// 源端跨过接缝时签发一次性 64hex `dragToken` 并仅写入 `FileStreamEngine` 独立拖拽令牌槽（30s TTL）。
    func authorizeOutboundDragToken(candidate: LocalDragCandidateIndex) -> String {
        let token = FileTreeWalker.generateCapabilityToken()
        let roots: [AuthorizedFileRoot]
        if candidate.fileURLs.count <= candidate.authorizedRoots.count && !candidate.authorizedRoots.isEmpty {
            roots = candidate.authorizedRoots
        } else if let built = FileTreeWalker.buildTopLevelIndex(
            urls: candidate.fileURLs,
            clock: 0,
            originHostId: peerLink.localHostId,
            explicitToken: token
        ) {
            roots = built.roots
        } else {
            roots = candidate.authorizedRoots
        }
        engine.fileStream.authorizeDragToken(token, roots: roots, expiresInSeconds: 30)
        return token
    }

    /// 源端取消跨设备拖拽（路径 A 拖回 / 路径 B 提前松快捷键 / 断连）时立即吊销一次性 `dragToken`。
    func revokeOutboundDragToken(_ token: String) {
        engine.fileStream.revokeDragToken(token)
    }

    /// 清理目标端在途的跨设备拖拽会话并熄灭远端浮标。
    func clearInboundDragSession() {
        let hadSession = (activeInboundDragSession != nil)
        activeInboundDragSession = nil
        if hadSession {
            onInboundDragOverlayChanged?(.none)
        }
    }

    private func wireCrossDeviceDragHandlers() {
        // 严格 FIFO 主线程派发（B1）：与 SoftKvmController 的 0x30/0x31/0x32 同走 DispatchQueue.main.async，
        // 杜绝非结构化 Task { @MainActor } 导致的 0x2B/0x31、0x2B/0x30、0x32/0x2C 乱序竞态。
        peerLink.connection.registerControlHandler(for: .dragSessionSync) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(DragSessionSyncPayload.self, from: payload) else {
                return
            }
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingDragSessionSync(decoded)
                }
            }
        }

        peerLink.connection.registerControlHandler(for: .dragDropCommit) { [weak self] _, payload in
            guard let decoded = try? JSONDecoder().decode(DragDropCommitPayload.self, from: payload) else {
                return
            }
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleIncomingDragDropCommit(decoded)
                }
            }
        }
    }

    private func handleIncomingDragSessionSync(_ payload: DragSessionSyncPayload) {
        let kvmState = kvmStateProvider?() ?? .locked
        switch payload.action {
        case DragSessionSyncPayload.actionEnter:
            guard !payload.dragId.isEmpty, !payload.token.isEmpty, !payload.items.isEmpty else {
                return
            }
            let isReverseEligible = isReverseInboundDragEligibleProvider?() ?? false
            if isReverseEligible {
                // 本机物理左键正从远端焦点会话将对端文件拖回本机 -> 路由至 ReverseInboundDrag 互斥处理
                onReverseDragSyncReceived?(payload)
            } else if kvmState.isPooledLocalFocus {
                // v2 对称正向入站（PooledLocalFocus / 兼容旧 ControlledByPeer）：校验活跃会话 ID，阻断过期幽灵浮标
                let activeSessionId = kvmActiveSessionIdProvider?() ?? kvmState.activeSessionId ?? 0
                if payload.kvmSessionId != 0 && activeSessionId != 0 && payload.kvmSessionId != activeSessionId {
                    AppLogger.shared.warning(
                        "忽略会话不匹配的跨设备文件拖拽入站: dragId=\(payload.dragId), payloadSession=#\(payload.kvmSessionId), activeSession=#\(activeSessionId)",
                        category: .peer
                    )
                    return
                }
                activeInboundDragSession = payload
                let count = max(payload.itemCount, payload.items.count)
                onInboundDragOverlayChanged?(.fileDrag(iconKind: payload.iconKind, itemCount: count))
                AppLogger.shared.info(
                    "跨设备文件拖拽入站开始: dragId=\(payload.dragId), session=#\(payload.kvmSessionId), icon=\(payload.iconKind.rawValue), items=\(count)",
                    category: .peer
                )
            } else {
                // 非 PooledLocalFocus 态（如 PooledRemoteFocus 暂存或 500ms 迟到窗口）：转交 SoftKvmController 判定，其余状态严禁点亮幽灵浮标
                onReverseDragSyncReceived?(payload)
            }

        case DragSessionSyncPayload.actionCancel:
            if DragSessionSyncPayload.takeMatchingInbound(
                &activeInboundDragSession,
                dragId: payload.dragId,
                kvmSessionId: payload.kvmSessionId,
                currentSessionId: kvmActiveSessionIdProvider?() ?? kvmState.activeSessionId,
                allowAnonymousCancel: true
            ) != nil {
                onInboundDragOverlayChanged?(.none)
                onInboundRemoteDragTerminated?("drag_sync_cancel")
                AppLogger.shared.info(
                    "跨设备文件拖拽已取消: dragId=\(payload.dragId), session=#\(payload.kvmSessionId)",
                    category: .peer
                )
            }
            onReverseDragSyncReceived?(payload)

        case DragSessionSyncPayload.actionResumeSource,
             DragSessionSyncPayload.actionCommitSourceCancel:
            onReverseDragSyncReceived?(payload)

        default:
            break
        }
    }

    private func handleIncomingDragDropCommit(_ payload: DragDropCommitPayload) {
        guard let session = DragSessionSyncPayload.takeMatchingInbound(
            &activeInboundDragSession,
            dragId: payload.dragId,
            kvmSessionId: payload.kvmSessionId,
            currentSessionId: kvmActiveSessionIdProvider?() ?? kvmStateProvider?().activeSessionId
        ) else {
            AppLogger.shared.warning(
                "忽略无匹配入站会话的投放提交: dragId=\(payload.dragId), payloadSession=#\(payload.kvmSessionId)",
                category: .peer
            )
            return
        }
        onInboundDragOverlayChanged?(.none)
        onInboundRemoteDragTerminated?("drag_drop_commit")

        let dropPoint = currentDropCursorProvider?() ?? CGEvent(source: nil)?.location ?? .zero
        executeDragDropPull(session: session, dropPoint: dropPoint)
    }

    /// 主控端反向接收拖拽 Path C 提交入口（绝不触碰 `ClipboardSyncEngine` 逻辑时钟与 `NSPasteboard.general`）。
    func commitReverseInboundDragDrop(_ session: DragSessionSyncPayload, at dropPoint: CGPoint) {
        executeDragDropPull(session: session, dropPoint: dropPoint)
    }

    private func executeDragDropPull(session: DragSessionSyncPayload, dropPoint: CGPoint) {
        if !canAcceptNewReceiveTransfer() {
            resurfaceCapsuleForCapacityLimit()
            AppLogger.shared.warning(
                "跨设备文件拖拽投放时并发传输已达上限，已忽略本次投放: dragId=\(session.dragId)",
                category: .peer
            )
            return
        }

        // B4：提交前预检 Bulk 数据通道连通性；若 Control 在线但 Bulk 暂未就绪，立即触发按需自愈补连（有线 ~3ms），
        // 避免误报「文件传输通道未连接」或让拉流卡死在 .preparing。
        if !peerLink.isBulkConnected {
            guard peerLink.isConnected else {
                surfaceBulkDisconnectedDragDropError(for: session)
                return
            }
            AppLogger.shared.info(
                "跨设备文件拖拽投放：Bulk 通道暂未就绪，正在按需补连 (dragId=\(session.dragId))",
                category: .peer
            )
            peerLink.connection.ensureBulkConnected(timeoutMs: 1800) { [weak self] ready in
                DispatchQueue.main.async {
                    MainActor.assumeIsolated {
                        guard let self else { return }
                        guard ready || self.peerLink.isBulkConnected else {
                            self.surfaceBulkDisconnectedDragDropError(for: session)
                            return
                        }
                        self.resolveAndPullDragDrop(session: session, dropPoint: dropPoint)
                    }
                }
            }
            return
        }

        resolveAndPullDragDrop(session: session, dropPoint: dropPoint)
    }

    private func resolveAndPullDragDrop(session: DragSessionSyncPayload, dropPoint: CGPoint) {
        if !canAcceptNewReceiveTransfer() {
            resurfaceCapsuleForCapacityLimit()
            return
        }

        let resolveStart = ProcessInfo.processInfo.systemUptime
        let itemCount = max(session.itemCount, session.items.count)

        PasteTargetResolver.resolveDropAt(
            cgPoint: dropPoint,
            defaultDirectory: defaultPasteDirectoryURL
        ) { [weak self] resolution in
            guard let self else { return }
            let elapsedMs = (ProcessInfo.processInfo.systemUptime - resolveStart) * 1000.0
            let summary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
                frontmostBundleId: resolution.frontmostBundleId,
                targetKindLabel: resolution.kind.logLabel,
                source: resolution.source,
                elapsedMs: elapsedMs,
                itemCount: itemCount,
                dropPoint: dropPoint,
                resolutionStage: resolution.resolutionStage
            )
            AppLogger.shared.info("跨设备拖拽落点解析 -> \(summary)", category: .peer)

            guard self.canAcceptNewReceiveTransfer() else {
                self.resurfaceCapsuleForCapacityLimit()
                return
            }
            guard self.peerLink.isBulkConnected else {
                self.surfaceBulkDisconnectedDragDropError(for: session)
                return
            }

            let ephemeralDragIndex = RemoteFileIndexPayload(
                clock: 0,
                originHostId: session.originHostId,
                cleared: false,
                token: session.token,
                itemCount: itemCount,
                hasDirectories: session.hasDirectories,
                knownBytes: session.knownBytes,
                items: session.items
            )
            let isFallback = (resolution.kind == .fallbackDefault)
            let fallbackPathSummary = isFallback
                ? (resolution.directoryURL.path as NSString).abbreviatingWithTildeInPath
                : nil
            self.startPull(
                index: ephemeralDragIndex,
                destinationURL: resolution.directoryURL,
                targetKind: resolution.kind,
                isDragDrop: true,
                isDropFallbackToDefault: isFallback,
                fallbackPathSummary: fallbackPathSummary
            )
        }
    }

    private func surfaceBulkDisconnectedDragDropError(for session: DragSessionSyncPayload) {
        let itemCount = max(session.itemCount, session.items.count)
        let title: String
        if let first = session.items.first {
            title = itemCount <= 1 ? first.name : "\(first.name) 等 \(itemCount) 个项目"
        } else {
            title = "\(itemCount) 个项目"
        }
        AppLogger.shared.warning(
            "跨设备文件拖拽投放失败：Bulk 文件通道未连通，已中止拉流避免卡死 (dragId=\(session.dragId))",
            category: .peer
        )
        let now = ProcessInfo.processInfo.systemUptime
        let failedSnapshot = TransferProgressSnapshot(
            transferId: "drag-err-\(session.dragId)",
            direction: .receiving,
            title: title,
            itemCount: itemCount,
            completedFiles: 0,
            totalFiles: itemCount,
            bytesDone: 0,
            totalBytes: session.knownBytes,
            manifestFinal: true,
            speedBytesPerSec: 0,
            etaSeconds: nil,
            phase: .failed("文件传输通道未连接，请稍后重试"),
            destinationURL: nil,
            finalizedURLs: [],
            startedAtUptime: now
        )
        handleTransferProgress(failedSnapshot)
    }

    // MARK: - 用户操作 API（供宿主控制中心与胶囊浮层调用）

    func pasteArmedFilesToDefaultDirectory() {
        pasteArmedFiles(to: nil)
    }

    func pasteArmedFiles(to customDirectoryURL: URL?) {
        guard let idx = armedRemoteFileIndex else { return }
        if !canAcceptNewReceiveTransfer() {
            resurfaceCapsuleForCapacityLimit()
            return
        }
        let destURL = customDirectoryURL ?? defaultPasteDirectoryURL
        try? FileManager.default.createDirectory(at: destURL, withIntermediateDirectories: true)
        if !peerLink.isBulkConnected && peerLink.isConnected {
            peerLink.connection.ensureBulkConnected(timeoutMs: 1800) { [weak self] ready in
                DispatchQueue.main.async {
                    MainActor.assumeIsolated {
                        guard let self, ready || self.peerLink.isBulkConnected,
                              self.canAcceptNewReceiveTransfer(),
                              let currentIdx = self.armedRemoteFileIndex,
                              currentIdx.token == idx.token else {
                            return
                        }
                        self.startPull(index: currentIdx, destinationURL: destURL, targetKind: .finderWindow)
                    }
                }
            }
            return
        }
        startPull(index: idx, destinationURL: destURL, targetKind: .finderWindow)
    }

    func clearArmedRemoteFiles() {
        engine.clearArmedRemoteFileIndex()
    }

    func pauseTransfer(transferId: String) {
        _ = engine.fileStream.pauseTransfer(transferId: transferId)
    }

    func resumeTransfer(transferId: String) {
        _ = engine.fileStream.resumeTransfer(transferId: transferId)
    }

    func cancelTransfer(transferId: String) {
        if transferEngineBackend == .rustCoreV3, let numericId = rustTransferNumericIds.removeValue(forKey: transferId) {
            rustBridge?.cancelTransfer(transferId: numericId)
        }
        let didCancel = engine.fileStream.cancelTransfer(
            transferId: transferId,
            reason: FileTransferControlPayload.reasonUserCancelled
        )
        if !didCancel {
            // 防御性兜底：底层已无该会话，立即写入墓碑并从 UI 列表移除，绝不留下关不掉的僵尸卡片
            let now = ProcessInfo.processInfo.systemUptime
            terminatedTransferIds[transferId] = now
            pendingPullContexts.removeValue(forKey: transferId)
            removeTransferFromUI(transferId: transferId)
        }
    }

    func cancelActiveTransfer() {
        let ongoingIds = transfers.filter { $0.phase.isOngoing }.map(\.transferId)
        if ongoingIds.isEmpty {
            engine.fileStream.cancelActiveTransfer(reason: FileTransferControlPayload.reasonUserCancelled)
            return
        }
        for id in ongoingIds {
            cancelTransfer(transferId: id)
        }
    }

    func dismissTransfer(transferId: String, removeFromArchive: Bool = true) {
        removeTransferFromUI(transferId: transferId)
        if removeFromArchive {
            _ = historyStore.dismissTransfer(transferId: transferId)
        }
    }

    func dismissFinishedTransfer() {
        let terminalIds = transfers.filter { $0.phase.isTerminal }.map(\.transferId)
        if terminalIds.isEmpty {
            if transfers.isEmpty {
                capsuleController.hide()
            }
            return
        }
        for id in terminalIds {
            autoFadeWorkItems.removeValue(forKey: id)?.cancel()
            transfersById.removeValue(forKey: id)
            transferOrderById.removeValue(forKey: id)
        }
        rebuildPublishedTransfersAndSyncUI()
    }

    @discardableResult
    func revealCompletedFilesInFinder(transferId: String) -> Bool {
        guard let snap = transfersById[transferId]
            ?? transfers.first(where: { $0.transferId == transferId })
            ?? historyStore.finishedTransfer(byId: transferId) else {
            return false
        }
        if !snap.finalizedURLs.isEmpty {
            NSWorkspace.shared.activateFileViewerSelecting(snap.finalizedURLs)
            return true
        } else if let dir = snap.destinationURL {
            NSWorkspace.shared.activateFileViewerSelecting([dir])
            return true
        }
        return false
    }

    func revealCompletedFilesInFinder() {
        if let activeId = activeTransfer?.transferId {
            revealCompletedFilesInFinder(transferId: activeId)
        } else if let completed = transfers.first(where: { $0.phase == .completed }) {
            revealCompletedFilesInFinder(transferId: completed.transferId)
        }
    }

    func setDefaultPasteDirectory(path: String) {
        let trimmed = path.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            defaultPasteDirectoryPath = Config.fallbackDefaultPasteDirectoryURL.path
            Config.setDefaultPasteDirectoryPath("")
        } else {
            defaultPasteDirectoryPath = (trimmed as NSString).expandingTildeInPath
        }
    }

    func chooseDefaultPasteDirectory() {
        let request = EngineDirectoryPanelRequest(
            identifier: "clipboard.default_paste_directory",
            title: "选择跨机文件默认接收目录",
            message: "在微信、浏览器或聊天软件中按 ⌘V 粘贴对端文件时将默认保存到此目录。",
            initialDirectoryURL: defaultPasteDirectoryURL,
            canCreateDirectories: true
        )
        uiPromptDelegate.chooseDirectory(request) { [weak self] selected in
            guard let self, let selected else { return }
            self.defaultPasteDirectoryPath = selected.path
        }
    }

    func openDefaultPasteDirectory() {
        let url = defaultPasteDirectoryURL
        try? FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        NSWorkspace.shared.open(url)
    }

    // MARK: - 回调接线

    private func wireEngineCallbacks() {
        engine.onApplyRemoteText = { [weak self] text, revision in
            DispatchQueue.main.async { [weak self] in
                guard let self, self.canApplyRemoteContent, self.engine.isCurrentRevision(revision) else { return }
                self.applyRemoteTextToPasteboard(text)
                self.historyStore.recordReceivedText(text, context: self.currentHistoryPeerContext)
            }
        }

        let codecQueue = self.codecQueue
        engine.onApplyRemoteImage = { [weak self] pngData, revision in
            codecQueue.async { [weak self] in
                guard self != nil else { return }
                let tiffData = Self.transcodePNGToTIFF(pngData)
                DispatchQueue.main.async { [weak self] in
                    guard let self, self.canApplyRemoteContent, self.engine.isCurrentRevision(revision) else { return }
                    self.applyRemoteImageToPasteboard(pngData, preencodedTiffData: tiffData)
                    self.historyStore.recordReceivedImage(pngData, context: self.currentHistoryPeerContext)
                }
            }
        }

        engine.onArmedRemoteFileIndexChanged = { [weak self] index in
            DispatchQueue.main.async { [weak self] in
                guard let self, self.engine.armedRemoteFileIndex == index else { return }
                if index != nil && !self.canApplyRemoteContent {
                    self.engine.clearArmedRemoteFileIndex()
                    return
                }
                self.armedRemoteFileIndex = index
                if self.transferEngineBackend == .rustCoreV3 {
                    self.mirrorRemoteFileIndexToRust(index)
                }
                self.syncRemoteFileIndexToSystemPasteboard(index)
                self.reconcileCmdVInterception()
                if let index {
                    self.historyStore.recordReceivedFileIndex(index, context: self.currentHistoryPeerContext)
                }
            }
        }

        // 严格 FIFO 主线程派发（铁律 3）：杜绝非结构化 Task { @MainActor } 导致的 .cancelled / .paused / .active 乱序竞态
        engine.fileStream.onProgressUpdate = { [weak self] snapshot in
            DispatchQueue.main.async { [weak self] in
                MainActor.assumeIsolated {
                    self?.handleTransferProgress(snapshot)
                }
            }
        }
    }

    private func wireCapsuleCallbacks() {
        capsuleController.onPause = { [weak self] transferId in
            self?.pauseTransfer(transferId: transferId)
        }
        capsuleController.onResume = { [weak self] transferId in
            self?.resumeTransfer(transferId: transferId)
        }
        capsuleController.onCancel = { [weak self] transferId in
            self?.cancelTransfer(transferId: transferId)
        }
        capsuleController.onReveal = { [weak self] transferId in
            self?.revealCompletedFilesInFinder(transferId: transferId)
        }
        capsuleController.onDismiss = { [weak self] transferId in
            self?.dismissTransfer(transferId: transferId, removeFromArchive: false)
        }
        capsuleController.onOpenPanel = { [weak self] in
            self?.onOpenFilesPanel?()
        }
    }

    private func wirePeerLinkObservers() {
        peerOwnerCancellable = peerLink.$pairedPeer.sink { [weak self] peer in
            guard let self else { return }
            _ = self.historyStore.syncOwner(
                isEnabled: self.isEnabled && !self.isStopped,
                pairedPeerHostId: peer?.peerHostId
            )
        }

        peerLink.onClipboardSessionChanged = { [weak self] connected in
            guard let self else { return }
            if connected && self.pollingSession != 0 {
                self.engine.handleControlSessionReplaced()
                self.clearPresentedFileIndex()
            } else if !connected {
                self.engine.handleTransportDisconnected()
                self.clearPresentedFileIndex()
                self.clearInboundDragSession()
                self.rustBridge?.revokeDrag(dragId: nil)
            }
            self.syncHistoryOwner()
            self.restartPasteboardPolling(refresh: false)
            self.reconcileCmdVInterception()
        }

        let prevBulkDisconnect = peerLink.connection.onBulkDisconnected
        peerLink.connection.onBulkDisconnected = { [weak engine] remoteIP, reason in
            prevBulkDisconnect?(remoteIP, reason)
            engine?.handleBulkDisconnected()
        }
    }

    private func clearPresentedFileIndex() {
        armedRemoteFileIndex = nil
        rustBridge?.clearRemoteFileIndex()
    }

    // MARK: - NSPasteboard polling and clock synchronization

    private func stopPasteboardPolling() {
        pollingSession = 0
        waitingBulkChangeCount = nil
        pendingEncodeChangeCount = nil
        encodeGeneration &+= 1
        pasteboardTimer?.invalidate()
        pasteboardTimer = nil
        clockTimeout?.invalidate()
        clockTimeout = nil
        clockGate.cancel()
    }

    private func restartPasteboardPolling(refresh: Bool) {
        stopPasteboardPolling()
        guard isEnabled, peerLink.isConnected else { return }
        pollingSession = peerLink.connection.activeControlSessionGeneration
        guard pollingSession != 0 else { return }

        // Ignore content copied while off. Keep this baseline fixed while
        // waiting so a new user copy is read once, with fresh privacy flags.
        lastObservedChangeCount = NSPasteboard.general.changeCount
        if refresh {
            let id = UInt64.random(in: 1...PeerHostTopology.maxClipboardClock)
            clockGate.requestRefresh(id)
            peerLink.requestClipboardClock(id)
        } else {
            clockGate.startSession()
        }

        // Older versions ignore request IDs, or omit the clock entirely.
        let timeout = Timer(timeInterval: 1.5, repeats: false) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.clockTimeout = nil
                self.clockGate.cancel()
                self.pollPasteboardIfNeeded()
            }
        }
        RunLoop.main.add(timeout, forMode: .common)
        clockTimeout = timeout

        let timer = Timer(timeInterval: 0.8, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.pollPasteboardIfNeeded() }
        }
        timer.tolerance = 0.35
        RunLoop.main.add(timer, forMode: .common)
        pasteboardTimer = timer
    }

    private var isPollingSessionCurrent: Bool {
        isEnabled && peerLink.isConnected && pollingSession != 0
            && pollingSession == peerLink.connection.activeControlSessionGeneration
    }

    private var canApplyRemoteContent: Bool {
        isPollingSessionCurrent && ((!clockGate.isWaiting && waitingBulkChangeCount == nil && pendingEncodeChangeCount == nil)
            || NSPasteboard.general.changeCount == lastObservedChangeCount)
    }

    private func scheduleBulkWait(for changeCount: Int) {
        waitingBulkChangeCount = changeCount
        // Never reserve the clipboard indefinitely on a Control-only
        // link, or publish an old image after a late Bulk reconnect.
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in
            guard let self, self.waitingBulkChangeCount == changeCount else { return }
            self.waitingBulkChangeCount = nil
            if !self.peerLink.connection.isBulkConnected {
                self.lastObservedChangeCount = changeCount
            }
            self.pollPasteboardIfNeeded()
        }
    }

    private func publishLocalClipboardPayload(
        _ payload: LocalClipboardPayload,
        changeCount: Int,
        pasteboardTypes: [String],
        needsBulk: Bool = false
    ) {
        guard NSPasteboard.general.changeCount == changeCount, isPollingSessionCurrent else { return }
        if needsBulk && !peerLink.connection.isBulkConnected {
            scheduleBulkWait(for: changeCount)
            return
        }
        lastObservedChangeCount = changeCount
        if engine.handleLocalCopy(changeCount: changeCount, pasteboardTypes: pasteboardTypes, payload: payload) {
            historyStore.recordLocalCopy(payload, context: currentHistoryPeerContext)
        }
    }

    private func pollPasteboardIfNeeded() {
        guard isPollingSessionCurrent, !clockGate.isWaiting else { return }
        let pb = NSPasteboard.general
        let currentCount = pb.changeCount
        guard currentCount != lastObservedChangeCount else { return }
        if pendingEncodeChangeCount == currentCount { return }
        if pendingEncodeChangeCount != nil {
            pendingEncodeChangeCount = nil
            encodeGeneration &+= 1
        }
        if waitingBulkChangeCount == currentCount, !peerLink.connection.isBulkConnected { return }
        waitingBulkChangeCount = nil
        engine.clearArmedRemoteFileIndex()
        let typeNames = pb.types?.map(\.rawValue) ?? []
        if ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: typeNames) {
            lastObservedChangeCount = currentCount
            return
        }

        let typeSet = Set(typeNames)
        let hasFileURLType = typeSet.contains(NSPasteboard.PasteboardType.fileURL.rawValue)
            || typeSet.contains("public.file-url")
            || typeSet.contains("NSFilenamesPboardType")
        let hasPNGType = typeSet.contains(NSPasteboard.PasteboardType.png.rawValue)
            || typeSet.contains("public.png")
        let hasTIFFType = typeSet.contains(NSPasteboard.PasteboardType.tiff.rawValue)
            || typeSet.contains("public.tiff")
        let hasTextType = typeSet.contains(NSPasteboard.PasteboardType.string.rawValue)
            || typeSet.contains("public.utf8-plain-text")
            || typeSet.contains("NSStringPboardType")
            || typeSet.contains("public.plain-text")

        // Hello can arrive before the Bulk socket. Leave the change count
        // pending instead of consuming a first image / large text too soon.
        if hasFileURLType {
            let options: [NSPasteboard.ReadingOptionKey: Any] = [.urlReadingFileURLsOnly: true]
            if let urls = pb.readObjects(forClasses: [NSURL.self], options: options) as? [URL] {
                let files = urls.filter(\.isFileURL)
                if !files.isEmpty {
                    publishLocalClipboardPayload(.fileURLs(files), changeCount: currentCount, pasteboardTypes: typeNames)
                    return
                }
            }
        }
        if hasPNGType, let png = pb.data(forType: .png), !png.isEmpty {
            publishLocalClipboardPayload(.pngImage(png), changeCount: currentCount, pasteboardTypes: typeNames, needsBulk: true)
            return
        }
        if hasTIFFType {
            if !peerLink.connection.isBulkConnected {
                scheduleBulkWait(for: currentCount)
                return
            }
            if let tiff = pb.data(forType: .tiff), !tiff.isEmpty {
                encodeGeneration &+= 1
                let gen = encodeGeneration
                pendingEncodeChangeCount = currentCount
                let codecQueue = self.codecQueue
                codecQueue.async { [weak self] in
                    let png = Self.transcodeTIFFToPNG(tiff)
                    DispatchQueue.main.async { [weak self] in
                        guard let self,
                              gen == self.encodeGeneration,
                              self.pendingEncodeChangeCount == currentCount else { return }
                        self.pendingEncodeChangeCount = nil
                        guard self.isEnabled,
                              self.peerLink.isConnected,
                              self.isPollingSessionCurrent,
                              NSPasteboard.general.changeCount == currentCount else { return }
                        if let png, !png.isEmpty {
                            if self.peerLink.connection.isBulkConnected {
                                self.lastObservedChangeCount = currentCount
                            }
                            self.publishLocalClipboardPayload(
                                .pngImage(png),
                                changeCount: currentCount,
                                pasteboardTypes: typeNames,
                                needsBulk: true
                            )
                        } else {
                            self.lastObservedChangeCount = currentCount
                        }
                    }
                }
                return
            }
        }
        if hasTextType, let text = pb.string(forType: .string), !text.isEmpty {
            publishLocalClipboardPayload(
                .plainText(text),
                changeCount: currentCount,
                pasteboardTypes: typeNames,
                needsBulk: text.utf8.count > SynergyWireConstants.inlineTextMaxBytes
            )
            return
        }
        lastObservedChangeCount = currentCount
    }

    // MARK: - 后台线程 ImageIO 编解码（避免主线程 TIFF↔PNG 同步阻塞）

    nonisolated private static func transcodeImageData(_ data: Data, to targetType: UTType) -> Data? {
        guard !data.isEmpty,
              let source = CGImageSourceCreateWithData(data as CFData, nil),
              let cgImage = CGImageSourceCreateImageAtIndex(source, 0, nil) else {
            return nil
        }
        let output = NSMutableData()
        guard let destination = CGImageDestinationCreateWithData(
            output as CFMutableData,
            targetType.identifier as CFString,
            1,
            nil
        ) else {
            return nil
        }
        CGImageDestinationAddImage(destination, cgImage, nil)
        guard CGImageDestinationFinalize(destination), output.length > 0 else {
            return nil
        }
        return output as Data
    }

    nonisolated private static func transcodeTIFFToPNG(_ tiffData: Data) -> Data? {
        if let png = transcodeImageData(tiffData, to: .png) {
            return png
        }
        guard let rep = NSBitmapImageRep(data: tiffData),
              let png = rep.representation(using: .png, properties: [:]),
              !png.isEmpty else {
            return nil
        }
        return png
    }

    nonisolated private static func transcodePNGToTIFF(_ pngData: Data) -> Data? {
        transcodeImageData(pngData, to: .tiff)
    }

    // MARK: - 远端内容写入本地剪贴板（标记自写防回环）

    var onOpenFilesPanel: (() -> Void)?
    func copyReceived(_ text: String?, _ png: Data?) {
        if let text {
            applyRemoteTextToPasteboard(text)
        } else if let png {
            let expectedChangeCount = NSPasteboard.general.changeCount
            remoteImageApplyGeneration &+= 1
            let gen = remoteImageApplyGeneration
            let codecQueue = self.codecQueue
            codecQueue.async { [weak self] in
                let tiffData = Self.transcodePNGToTIFF(png)
                DispatchQueue.main.async { [weak self] in
                    guard let self,
                          self.isEnabled,
                          self.remoteImageApplyGeneration == gen,
                          NSPasteboard.general.changeCount == expectedChangeCount else { return }
                    self.applyRemoteImageToPasteboard(png, preencodedTiffData: tiffData)
                }
            }
        }
    }

    private func applyRemoteTextToPasteboard(_ text: String) {
        remoteImageApplyGeneration &+= 1
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(text, forType: .string)
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(changeCount: cc)
    }

    private func applyRemoteImageToPasteboard(_ pngData: Data, preencodedTiffData: Data?) {
        remoteImageApplyGeneration &+= 1
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setData(pngData, forType: .png)
        if let tiff = preencodedTiffData, !tiff.isEmpty {
            pb.setData(tiff, forType: .tiff)
        }
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(changeCount: cc)
    }

    /// 收到对端 `0x24 RemoteFileIndex` 时严格遵循「纯索引零预拉」原则：
    /// - 绝不向 `NSPasteboard.general` 写入 `public.file-url` Promise（访达在前台时会于 ~50ms 内主动探测并提前触发拉流）；
    /// - 仅调用 `pb.clearContents()` 清除本机剪贴板残留的旧文本/旧图片，避免用户在访达误贴旧文本产生「已粘贴 YYYY-MM-DD ...」；
    /// - 真正的文件/文件夹传输仅在用户显式按下 `Cmd + V` 时由动态热键按需流式触发。
    private func syncRemoteFileIndexToSystemPasteboard(_ index: RemoteFileIndexPayload?) {
        guard let index, !index.cleared, !index.items.isEmpty, !index.token.isEmpty else {
            return
        }
        remoteImageApplyGeneration &+= 1
        let pb = NSPasteboard.general
        pb.clearContents()
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(changeCount: cc)
    }

    /// 清理旧版本遗留的 `PasteStaging` 缓存目录，确保磁盘零残留
    private static func cleanupLegacyPasteStagingAsync() {
        let base = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        let legacyRoot = base
            .appendingPathComponent("com.midisplay.app", isDirectory: true)
            .appendingPathComponent("PasteStaging", isDirectory: true)
        DispatchQueue.global(qos: .utility).async {
            try? FileManager.default.removeItem(at: legacyRoot)
        }
    }

    // MARK: - 动态 Cmd+V 拦截（仅远程文件索引武装时注册，平时零干扰）

    private func reconcileCmdVInterception() {
        let shouldArm = isEnabled
            && peerLink.isConnected
            && armedRemoteFileIndex != nil
            && !isReplayDisarmed

        if shouldArm {
            registerCmdVHotKeyIfNeeded()
        } else {
            unregisterCmdVHotKey()
        }
    }

    private func installCmdVEventHandlerIfNeeded() {
        guard cmdVEventHandlerRef == nil else { return }
        var eventSpec = EventTypeSpec(
            eventClass: OSType(kEventClassKeyboard),
            eventKind: UInt32(kEventHotKeyPressed)
        )
        let selfPtr = Unmanaged.passUnretained(self).toOpaque()
        let callback: EventHandlerUPP = { _, eventRef, userData -> OSStatus in
            guard let eventRef, let userData else {
                return OSStatus(eventNotHandledErr)
            }
            var hotKeyID = EventHotKeyID()
            let status = GetEventParameter(
                eventRef,
                EventParamName(kEventParamDirectObject),
                EventParamType(typeEventHotKeyID),
                nil,
                MemoryLayout<EventHotKeyID>.size,
                nil,
                &hotKeyID
            )
            guard status == noErr else { return status }
            guard hotKeyID.signature == ClipboardSyncController.cmdVHotKeySignature,
                  hotKeyID.id == ClipboardSyncController.cmdVHotKeyId else {
                return OSStatus(eventNotHandledErr)
            }
            let controller = Unmanaged<ClipboardSyncController>.fromOpaque(userData).takeUnretainedValue()
            MainActor.assumeIsolated {
                controller.handleCmdVHotKeyPressed()
            }
            return noErr
        }
        InstallEventHandler(
            GetApplicationEventTarget(),
            callback,
            1,
            &eventSpec,
            selfPtr,
            &cmdVEventHandlerRef
        )
    }

    private func registerCmdVHotKeyIfNeeded() {
        guard cmdVHotKeyRef == nil else { return }
        installCmdVEventHandlerIfNeeded()
        let hotKeyID = EventHotKeyID(signature: Self.cmdVHotKeySignature, id: Self.cmdVHotKeyId)
        var ref: EventHotKeyRef?
        let status = RegisterEventHotKey(
            UInt32(kVK_ANSI_V),
            UInt32(cmdKey),
            hotKeyID,
            GetApplicationEventTarget(),
            0,
            &ref
        )
        if status == noErr, let ref {
            cmdVHotKeyRef = ref
        }
    }

    private func unregisterCmdVHotKey() {
        if let ref = cmdVHotKeyRef {
            UnregisterEventHotKey(ref)
            cmdVHotKeyRef = nil
        }
    }

    private func handleCmdVHotKeyPressed() {
        if !canAcceptNewReceiveTransfer() {
            resurfaceCapsuleForCapacityLimit()
            return
        }
        guard !isResolvingPasteTarget else { return }
        guard let idx = armedRemoteFileIndex else {
            unregisterCmdVHotKey()
            return
        }
        let armedToken = idx.token
        let itemCount = idx.itemCount
        let resolveStart = ProcessInfo.processInfo.systemUptime
        isResolvingPasteTarget = true
        PasteTargetResolver.resolveAsync(defaultDirectory: defaultPasteDirectoryURL) { [weak self] resolution in
            guard let self else { return }
            self.isResolvingPasteTarget = false
            let elapsedMs = (ProcessInfo.processInfo.systemUptime - resolveStart) * 1000.0
            let summary = PasteTargetPolicy.formatPrivacySafeDiagnosticSummary(
                frontmostBundleId: resolution.frontmostBundleId,
                targetKindLabel: resolution.kind.logLabel,
                source: resolution.source,
                elapsedMs: elapsedMs,
                itemCount: itemCount
            )
            AppLogger.shared.info(summary, category: .peer)
            if resolution.source == .fallbackDesktopNoPermission {
                AppLogger.shared.warning(
                    "跨机文件粘贴因缺少访达自动化权限已回退至桌面，请在「系统设置 → 隐私与安全性 → 自动化」中允许 MiDisplay 控制访达",
                    category: .peer
                )
            }
            guard self.canAcceptNewReceiveTransfer() else {
                self.resurfaceCapsuleForCapacityLimit()
                return
            }
            guard let currentIdx = self.armedRemoteFileIndex,
                  currentIdx.token == armedToken else {
                return
            }
            if !self.peerLink.isBulkConnected && self.peerLink.isConnected {
                AppLogger.shared.info("跨机文件粘贴：Bulk 通道暂未就绪，正在按需补连", category: .peer)
                self.peerLink.connection.ensureBulkConnected(timeoutMs: 1800) { [weak self] ready in
                    DispatchQueue.main.async {
                        MainActor.assumeIsolated {
                            guard let self, ready || self.peerLink.isBulkConnected,
                                  self.canAcceptNewReceiveTransfer(),
                                  let latestIdx = self.armedRemoteFileIndex,
                                  latestIdx.token == armedToken else {
                                return
                            }
                            self.startPull(index: latestIdx, destinationURL: resolution.directoryURL, targetKind: resolution.kind)
                        }
                    }
                }
                return
            }
            self.startPull(index: currentIdx, destinationURL: resolution.directoryURL, targetKind: resolution.kind)
        }
    }

    private func startPull(
        index: RemoteFileIndexPayload,
        destinationURL: URL,
        targetKind: PasteTargetKind,
        isDragDrop: Bool = false,
        isDropFallbackToDefault: Bool = false,
        fallbackPathSummary: String? = nil
    ) {
        let now = ProcessInfo.processInfo.systemUptime
        guard let transferId = engine.fileStream.startPull(
            index: index,
            destinationDir: destinationURL,
            targetOs: "macos",
            isDragDrop: isDragDrop
        ) else {
            return
        }
        if !isDragDrop {
            historyStore.recordFilePaste(transferId: transferId, offerClock: index.clock)
        }
        pendingPullContexts[transferId] = PendingPullContext(
            transferId: transferId,
            targetKind: targetKind,
            startedAtUptime: now,
            isDragDrop: isDragDrop,
            isDropFallbackToDefault: isDropFallbackToDefault,
            fallbackPathSummary: fallbackPathSummary
        )
    }

    // MARK: - 并发容量、FIFO 序号防乱序、60s 终态墓碑与多任务进度协调

    private func canAcceptNewReceiveTransfer() -> Bool {
        let activeReceives = transfersById.values.filter { $0.direction == .receiving && $0.phase.isRunning }.count
        let totalOngoing = transfersById.values.filter { $0.phase.isOngoing }.count
        return activeReceives < Self.maxActiveReceiveSlots && totalOngoing < Self.maxTotalOngoingTransfers
    }

    private func pruneExpiredTombstones(now: TimeInterval) {
        guard !terminatedTransferIds.isEmpty else { return }
        terminatedTransferIds = terminatedTransferIds.filter { now - $0.value < Self.tombstoneTTLSeconds }
    }

    private func handleTransferProgress(_ snapshot: TransferProgressSnapshot) {
        let now = ProcessInfo.processInfo.systemUptime
        let id = snapshot.transferId
        pruneExpiredTombstones(now: now)

        // 1. 每 transferId 严格单调序号守卫：旧序号乱序帧一律丢弃
        if snapshot.sequence > 0, let lastSeq = lastSequenceByTransferId[id], snapshot.sequence < lastSeq {
            return
        }
        if snapshot.sequence > 0 {
            lastSequenceByTransferId[id] = snapshot.sequence
        }

        // 2. 60s 终态墓碑防复活守卫：已终结任务后续任何非终态（或重复终态）帧一律无条件丢弃
        if let terminatedAt = terminatedTransferIds[id], now - terminatedAt < Self.tombstoneTTLSeconds {
            if !snapshot.phase.isTerminal {
                return
            }
            // 已取消或已从 UI 移除的终态不再复活
            if snapshot.phase == .cancelled || transfersById[id] == nil {
                return
            }
        }

        let matchingContext = pendingPullContexts[id]
        let isDropFallback = matchingContext?.isDropFallbackToDefault ?? snapshot.isDropFallbackToDefault
        let effectiveSnapshot: TransferProgressSnapshot
        if isDropFallback && !snapshot.isDropFallbackToDefault {
            let pathSummary = matchingContext?.fallbackPathSummary
                ?? snapshot.destinationURL.map { ($0.path as NSString).abbreviatingWithTildeInPath }
                ?? displayDefaultPasteDirectoryPath
            effectiveSnapshot = snapshot.withDropFallbackNotice(
                title: "未识别落点目录，已存至默认目录",
                pathSummary: pathSummary
            )
        } else {
            effectiveSnapshot = snapshot
        }

        switch effectiveSnapshot.phase {
        case .preparing, .active:
            autoFadeWorkItems.removeValue(forKey: id)?.cancel()
            if transferOrderById[id] == nil {
                nextTransferOrder &+= 1
                transferOrderById[id] = nextTransferOrder
            }
            transfersById[id] = effectiveSnapshot
            mirrorTransferSummaryToRust(effectiveSnapshot)
            rebuildPublishedTransfersAndSyncUI()

        case .paused:
            // 已暂停任务永不自动隐藏
            autoFadeWorkItems.removeValue(forKey: id)?.cancel()
            if transferOrderById[id] == nil {
                nextTransferOrder &+= 1
                transferOrderById[id] = nextTransferOrder
            }
            transfersById[id] = effectiveSnapshot
            mirrorTransferSummaryToRust(effectiveSnapshot)
            rebuildPublishedTransfersAndSyncUI()

        case .completed:
            terminatedTransferIds[id] = now
            removeTransferSummaryFromRust(transferId: id)
            let elapsed = now - effectiveSnapshot.startedAtUptime
            let isFast = elapsed <= TransferCapsuleVisibilityStateMachine.fastTransferThresholdSeconds

            if effectiveSnapshot.direction == .receiving,
               let ctx = pendingPullContexts.removeValue(forKey: id) {
                // 仅常规剪贴板 Cmd+V 在非访达应用中触发 250ms 直贴回放；跨设备拖拽绝不触碰剪贴板！
                if !ctx.isDragDrop && ctx.targetKind == .otherApp && isFast && !effectiveSnapshot.finalizedURLs.isEmpty {
                    performSmallFileDirectAppPasteReplay(urls: effectiveSnapshot.finalizedURLs)
                }
            }

            if transferOrderById[id] == nil {
                nextTransferOrder &+= 1
                transferOrderById[id] = nextTransferOrder
            }
            transfersById[id] = effectiveSnapshot
            rebuildPublishedTransfersAndSyncUI()

            let holdDuration: TimeInterval
            if isDropFallback {
                holdDuration = TransferCapsuleVisibilityStateMachine.fallbackCompletionFadeSeconds
            } else {
                holdDuration = isFast
                    ? TransferCapsuleVisibilityStateMachine.fastCompletionFadeSeconds
                    : TransferCapsuleVisibilityStateMachine.completionFadeSeconds
            }
            scheduleIndependentAutoFade(for: id, after: holdDuration)

        case .failed:
            terminatedTransferIds[id] = now
            removeTransferSummaryFromRust(transferId: id)
            pendingPullContexts.removeValue(forKey: id)
            if transferOrderById[id] == nil {
                nextTransferOrder &+= 1
                transferOrderById[id] = nextTransferOrder
            }
            transfersById[id] = effectiveSnapshot
            rebuildPublishedTransfersAndSyncUI()
            scheduleIndependentAutoFade(for: id, after: Self.failedTransferFadeSeconds)

        case .cancelled:
            terminatedTransferIds[id] = now
            removeTransferSummaryFromRust(transferId: id)
            pendingPullContexts.removeValue(forKey: id)
            historyStore.discardPastedClock(forTransferId: id)
            removeTransferFromUI(transferId: id)
        }
    }

    private func scheduleIndependentAutoFade(for transferId: String, after delay: TimeInterval) {
        autoFadeWorkItems.removeValue(forKey: transferId)?.cancel()
        let work = DispatchWorkItem { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.autoFadeWorkItems.removeValue(forKey: transferId)
                // 仅在仍为终态时淡出，绝不误删已恢复或其它条目
                if self.transfersById[transferId]?.phase.isTerminal == true {
                    self.transfersById.removeValue(forKey: transferId)
                    self.transferOrderById.removeValue(forKey: transferId)
                    self.rebuildPublishedTransfersAndSyncUI()
                }
            }
        }
        autoFadeWorkItems[transferId] = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func removeTransferFromUI(transferId: String) {
        autoFadeWorkItems.removeValue(forKey: transferId)?.cancel()
        transfersById.removeValue(forKey: transferId)
        transferOrderById.removeValue(forKey: transferId)
        rebuildPublishedTransfersAndSyncUI()
    }

    private static func priorityRank(for phase: TransferPhase) -> Int {
        switch phase {
        case .preparing, .active: return 0
        case .paused: return 1
        case .completed, .failed: return 2
        case .cancelled: return 3
        }
    }

    private static func weightedProgress(for list: [TransferProgressSnapshot]) -> Double? {
        guard !list.isEmpty else { return nil }
        var totalBytesSum: UInt64 = 0
        var doneBytesSum: UInt64 = 0
        for item in list {
            totalBytesSum &+= item.totalBytes
            doneBytesSum &+= min(item.bytesDone, item.totalBytes > 0 ? item.totalBytes : item.bytesDone)
        }
        if totalBytesSum > 0 {
            return min(1.0, max(0.0, Double(doneBytesSum) / Double(totalBytesSum)))
        }
        let avg = list.reduce(0.0) { $0 + $1.fraction } / Double(list.count)
        return min(1.0, max(0.0, avg))
    }

    private static func weightedPercentageInt(for list: [TransferProgressSnapshot]) -> Int? {
        guard list.contains(where: { $0.manifestFinal || $0.totalBytes > 0 }) else { return nil }
        guard let frac = weightedProgress(for: list) else { return nil }
        return Int((frac * 100.0).rounded())
    }

    private func rebuildPublishedTransfersAndSyncUI() {
        let sorted = transfersById.values.sorted { lhs, rhs in
            let lRank = Self.priorityRank(for: lhs.phase)
            let rRank = Self.priorityRank(for: rhs.phase)
            if lRank != rRank {
                return lRank < rRank
            }
            let lOrder = transferOrderById[lhs.transferId] ?? 0
            let rOrder = transferOrderById[rhs.transferId] ?? 0
            if lOrder != rOrder {
                return lOrder < rOrder
            }
            return lhs.startedAtUptime < rhs.startedAtUptime
        }

        transfers = sorted
        activeTransfer = sorted.first
        _ = historyStore.archiveTransfers(
            sorted,
            isEnabled: isEnabled && !isStopped,
            pairedPeerHostId: peerLink.pairedPeer?.peerHostId
        )

        if sorted.isEmpty || !uiPromptDelegate.shouldPresentInteractiveOverlayPanels() {
            capsuleController.hide()
        } else {
            capsuleController.show(snapshots: sorted)
        }

        syncMenuBarTransferMetrics(sorted)
    }

    private func syncMenuBarTransferMetrics(_ sorted: [TransferProgressSnapshot]) {
        let running = sorted.filter { $0.phase.isRunning }
        let paused = sorted.filter { $0.phase.isPaused }
        let indicatorActive = !running.isEmpty || !paused.isEmpty

        if isMenuBarTransferIndicatorActive != indicatorActive {
            isMenuBarTransferIndicatorActive = indicatorActive
        }

        let progress: Double?
        if !running.isEmpty {
            progress = Self.weightedProgress(for: running)
        } else if !paused.isEmpty {
            progress = Self.weightedProgress(for: paused)
        } else {
            progress = nil
        }

        if menuBarTransferProgress != progress {
            menuBarTransferProgress = progress
        }
    }

    /// `< 250ms` 在微信 / 飞书 / Slack / 浏览器等非访达应用中完成粘贴时：
    /// 将落盘后的本地文件 URL 写入剪贴板（标记自写防回环），临时卸载 `Cmd+V` 拦截并合成一次原生 `Cmd+V` 实现一步直贴。
    private func performSmallFileDirectAppPasteReplay(urls: [URL]) {
        remoteImageApplyGeneration &+= 1
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.writeObjects(urls as [NSURL])
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(changeCount: cc)

        isReplayDisarmed = true
        reconcileCmdVInterception()

        if AXIsProcessTrusted(), let source = CGEventSource(stateID: .hidSystemState) {
            if let keyDown = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_ANSI_V), keyDown: true),
               let keyUp = CGEvent(keyboardEventSource: source, virtualKey: CGKeyCode(kVK_ANSI_V), keyDown: false) {
                keyDown.flags = .maskCommand
                keyUp.flags = .maskCommand
                keyDown.post(tap: .cghidEventTap)
                keyUp.post(tap: .cghidEventTap)
            }
        }

        replayRearmWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isReplayDisarmed = false
                self.reconcileCmdVInterception()
            }
        }
        replayRearmWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.18, execute: work)
    }

    private func mirrorRemoteFileIndexToRust(_ index: RemoteFileIndexPayload?) {
        guard let rustBridge else { return }
        guard let index, !index.cleared, !index.items.isEmpty, !index.token.isEmpty else {
            rustBridge.clearRemoteFileIndex()
            return
        }
        let nowUs = RustClipboardFileBridge.currentMonotonicUs()
        let items = index.items.map { item in
            RustFileIndexItem(
                name: item.name,
                sizeBytes: item.isDir ? nil : item.sizeBytes,
                isDir: item.isDir
            )
        }
        _ = rustBridge.ingestRemoteClipboard(
            .fileIndex(
                originHostId: index.originHostId,
                logicalClock: index.clock,
                tokenHex: index.token,
                itemCount: UInt32(max(0, index.itemCount)),
                totalKnownBytes: index.knownBytes,
                items: items,
                issuedMonoUs: nowUs,
                expiresMonoUs: nowUs &+ 600_000_000
            ),
            nowMonoUs: nowUs
        )
    }

    private func rustNumericTransferId(for transferId: String) -> UInt64 {
        if let existing = rustTransferNumericIds[transferId] {
            return existing
        }
        let assigned = nextRustTransferNumericId
        nextRustTransferNumericId &+= 1
        rustTransferNumericIds[transferId] = assigned
        return assigned
    }

    private func mirrorTransferSummaryToRust(_ snapshot: TransferProgressSnapshot) {
        guard transferEngineBackend == .rustCoreV3, let rustBridge else { return }
        let numericId = rustNumericTransferId(for: snapshot.transferId)
        rustBridge.upsertTransferSummary(
            transferId: numericId,
            itemCount: UInt32(max(0, snapshot.itemCount)),
            transferredBytes: snapshot.bytesDone,
            totalBytes: snapshot.totalBytes
        )
    }

    private func removeTransferSummaryFromRust(transferId: String) {
        guard let numericId = rustTransferNumericIds.removeValue(forKey: transferId) else { return }
        rustBridge?.removeTransferSummary(transferId: numericId)
    }

    private func resurfaceCapsuleForCapacityLimit() {
        guard !transfers.isEmpty else { return }
        AppLogger.shared.warning(
            "并发传输已达上限（活跃接收 >= \(Self.maxActiveReceiveSlots) 或未终结任务 >= \(Self.maxTotalOngoingTransfers)），请等待或暂停现有任务",
            category: .peer
        )
        guard uiPromptDelegate.shouldPresentInteractiveOverlayPanels() else { return }
        capsuleController.flash(snapshots: transfers)
    }
}
