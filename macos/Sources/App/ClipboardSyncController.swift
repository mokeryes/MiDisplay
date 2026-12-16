import AppKit
import ApplicationServices
import Carbon.HIToolbox
import Combine
import Foundation

// MARK: - 双机剪贴板 & 无限文件流应用层控制器（Pasteboard 轮询 + 动态 Cmd+V 热键 + 250ms 聊天直贴回放 + 两级进度协调）

@MainActor
final class ClipboardSyncController: ObservableObject {
    private static let cmdVHotKeySignature: OSType = 0x4D53_4356 // 'MSCV'
    private static let cmdVHotKeyId: UInt32 = 1

    @Published var isEnabled: Bool {
        didSet {
            guard isEnabled != oldValue else { return }
            Config.clipboardSyncEnabled = isEnabled
            engine.isEnabled = isEnabled
            reconcilePasteboardTimer()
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
    @Published private(set) var activeTransfer: TransferProgressSnapshot?
    @Published private(set) var isMenuBarTransferIndicatorActive: Bool = false
    @Published private(set) var menuBarTransferProgress: Double?
    @Published private(set) var isCapsuleCollapsedToMenuBar: Bool = false

    let engine: ClipboardSyncEngine
    private unowned let peerLink: PeerLinkController
    private let capsuleController = TransferCapsuleController()
    private var visibilitySM = TransferCapsuleVisibilityStateMachine()

    private var pasteboardTimer: Timer?
    private var capsuleTickTimer: Timer?
    private var peerLinkCancellable: AnyCancellable?
    private var lastObservedChangeCount: Int
    private var isResolvingPasteTarget = false

    // 动态 Carbon Cmd+V 热键（仅当远程文件索引激活且链路在线时注册；平时 100% 不拦截原生 Cmd+V）
    private var cmdVEventHandlerRef: EventHandlerRef?
    private var cmdVHotKeyRef: EventHotKeyRef?
    private var isReplayDisarmed = false
    private var replayRearmWorkItem: DispatchWorkItem?
    private var panelCompletionClearWorkItem: DispatchWorkItem?

    private struct PendingPullContext {
        let transferId: String
        let targetKind: PasteTargetKind
        let startedAtUptime: TimeInterval
    }
    private var pendingPullContext: PendingPullContext?

    init(peerLink: PeerLinkController) {
        self.peerLink = peerLink
        let initialEnabled = Config.clipboardSyncEnabled
        self.isEnabled = initialEnabled
        self.defaultPasteDirectoryPath = Config.defaultPasteDirectoryPath
        self.lastObservedChangeCount = NSPasteboard.general.changeCount

        let transport = PeerConnectionSynergyTransport(engine: peerLink.connection)
        self.engine = ClipboardSyncEngine(
            localHostId: peerLink.localHostId,
            transport: transport
        )
        self.engine.isEnabled = initialEnabled

        wireEngineCallbacks()
        wireCapsuleCallbacks()
        wirePeerLinkObservers()
        engine.attach(to: peerLink.connection)
        Self.cleanupLegacyPasteStagingAsync()

        reconcilePasteboardTimer()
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
        pasteboardTimer?.invalidate()
        pasteboardTimer = nil
        capsuleTickTimer?.invalidate()
        capsuleTickTimer = nil
        replayRearmWorkItem?.cancel()
        replayRearmWorkItem = nil
        panelCompletionClearWorkItem?.cancel()
        panelCompletionClearWorkItem = nil
        unregisterCmdVHotKey()
        if let handler = cmdVEventHandlerRef {
            RemoveEventHandler(handler)
            cmdVEventHandlerRef = nil
        }
        capsuleController.hide()
    }

    // MARK: - 用户操作 API（供 PanelContent / PeerSettingsView / MenuBarController 调用）

    func pasteArmedFilesToDefaultDirectory() {
        guard let idx = armedRemoteFileIndex else { return }
        if activeTransfer?.phase.isActive == true {
            resurfaceCapsuleForActiveTransfer()
            return
        }
        let destURL = defaultPasteDirectoryURL
        try? FileManager.default.createDirectory(at: destURL, withIntermediateDirectories: true)
        startPull(index: idx, destinationURL: destURL, targetKind: .finderWindow)
    }

    func clearArmedRemoteFiles() {
        engine.clearArmedRemoteFileIndex()
    }

    func cancelActiveTransfer() {
        engine.fileStream.cancelActiveTransfer(reason: "user_cancelled")
    }

    func dismissFinishedTransfer() {
        panelCompletionClearWorkItem?.cancel()
        panelCompletionClearWorkItem = nil
        visibilitySM.dismiss()
        capsuleController.hide()
        if activeTransfer?.phase.isTerminal == true {
            activeTransfer = nil
        }
        syncCapsuleStateToUI()
    }

    func expandTransferCapsuleFromMenuBar() {
        guard let snap = activeTransfer, snap.phase.isActive else { return }
        let now = ProcessInfo.processInfo.systemUptime
        visibilitySM.onUserExpand(transferId: snap.transferId, at: now)
        capsuleController.show(snapshot: snap)
        syncCapsuleStateToUI()
        ensureCapsuleTickTimer()
    }

    func revealCompletedFilesInFinder() {
        guard let snap = activeTransfer else { return }
        if !snap.finalizedURLs.isEmpty {
            NSWorkspace.shared.activateFileViewerSelecting(snap.finalizedURLs)
        } else if let dir = snap.destinationURL {
            NSWorkspace.shared.open(dir)
        }
    }

    func chooseDefaultPasteDirectory() {
        let panel = NSOpenPanel()
        panel.title = "选择跨机文件默认接收目录"
        panel.message = "在微信、浏览器或聊天软件中按 ⌘V 粘贴对端文件时将默认保存到此目录。"
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = true
        panel.allowsMultipleSelection = false
        panel.directoryURL = defaultPasteDirectoryURL

        if panel.runModal() == .OK, let selected = panel.url {
            defaultPasteDirectoryPath = selected.path
        }
    }

    func openDefaultPasteDirectory() {
        let url = defaultPasteDirectoryURL
        try? FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
        NSWorkspace.shared.open(url)
    }

    // MARK: - 回调接线

    private func wireEngineCallbacks() {
        engine.onApplyRemoteText = { [weak self] text in
            Task { @MainActor [weak self] in
                self?.applyRemoteTextToPasteboard(text)
            }
        }

        engine.onApplyRemoteImage = { [weak self] pngData in
            Task { @MainActor [weak self] in
                self?.applyRemoteImageToPasteboard(pngData)
            }
        }

        engine.onArmedRemoteFileIndexChanged = { [weak self] index in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.armedRemoteFileIndex = index
                self.syncRemoteFileIndexToSystemPasteboard(index)
                self.reconcileCmdVInterception()
            }
        }

        engine.fileStream.onProgressUpdate = { [weak self] snapshot in
            Task { @MainActor [weak self] in
                self?.handleTransferProgress(snapshot)
            }
        }
    }

    private func wireCapsuleCallbacks() {
        capsuleController.onCollapse = { [weak self] in
            guard let self else { return }
            self.visibilitySM.onUserCollapse()
            self.capsuleController.hide()
            self.syncCapsuleStateToUI()
        }
        capsuleController.onCancel = { [weak self] in
            self?.cancelActiveTransfer()
        }
        capsuleController.onRevealInFinder = { [weak self] in
            self?.revealCompletedFilesInFinder()
        }
        capsuleController.onDismiss = { [weak self] in
            self?.dismissFinishedTransfer()
        }
    }

    private func wirePeerLinkObservers() {
        peerLinkCancellable = peerLink.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    self.reconcilePasteboardTimer()
                    self.reconcileCmdVInterception()
                    if !self.peerLink.isConnected {
                        self.engine.handleTransportDisconnected()
                    }
                }
            }

        let prevBulkDisconnect = peerLink.connection.onBulkDisconnected
        peerLink.connection.onBulkDisconnected = { [weak self] remoteIP, reason in
            prevBulkDisconnect?(remoteIP, reason)
            Task { @MainActor [weak self] in
                self?.engine.fileStream.handleTransportDisconnected()
            }
        }
    }

    // MARK: - NSPasteboard 250ms 轻量轮询

    private func reconcilePasteboardTimer() {
        let shouldPoll = isEnabled && (peerLink.pairedPeer != nil)
        if shouldPoll {
            if pasteboardTimer == nil {
                lastObservedChangeCount = NSPasteboard.general.changeCount
                let timer = Timer(timeInterval: 0.25, repeats: true) { [weak self] _ in
                    Task { @MainActor [weak self] in
                        self?.pollPasteboardIfNeeded()
                    }
                }
                RunLoop.main.add(timer, forMode: .common)
                pasteboardTimer = timer
            }
        } else {
            pasteboardTimer?.invalidate()
            pasteboardTimer = nil
        }
    }

    private func pollPasteboardIfNeeded() {
        guard isEnabled else { return }
        let pb = NSPasteboard.general
        let currentCount = pb.changeCount
        guard currentCount != lastObservedChangeCount else { return }
        lastObservedChangeCount = currentCount

        let typeNames = pb.types?.map(\.rawValue) ?? []
        if ClipboardPrivacyFilter.shouldSkip(pasteboardTypes: typeNames) {
            engine.clearArmedRemoteFileIndex()
            return
        }

        // 1. 优先识别文件/文件夹 URL（1B..10GB+ 全部仅发 <1KB 索引，绝不读文件内容）
        let urlReadOptions: [NSPasteboard.ReadingOptionKey: Any] = [.urlReadingFileURLsOnly: true]
        if let rawURLs = pb.readObjects(forClasses: [NSURL.self], options: urlReadOptions) as? [URL] {
            let fileURLs = rawURLs.filter(\.isFileURL)
            if !fileURLs.isEmpty {
                _ = engine.handleLocalCopy(
                    changeCount: currentCount,
                    pasteboardTypes: typeNames,
                    payload: .fileURLs(fileURLs)
                )
                return
            }
        }

        // 2. 其次识别内存图像（PNG 优先，否则 TIFF 转无损 PNG）
        if let pngData = pb.data(forType: .png), !pngData.isEmpty {
            _ = engine.handleLocalCopy(
                changeCount: currentCount,
                pasteboardTypes: typeNames,
                payload: .pngImage(pngData)
            )
            return
        }
        if let tiffData = pb.data(forType: .tiff),
           let rep = NSBitmapImageRep(data: tiffData),
           let pngData = rep.representation(using: .png, properties: [:]),
           !pngData.isEmpty {
            _ = engine.handleLocalCopy(
                changeCount: currentCount,
                pasteboardTypes: typeNames,
                payload: .pngImage(pngData)
            )
            return
        }

        // 3. 最后识别纯 UTF-8 文本
        if let text = pb.string(forType: .string), !text.isEmpty {
            _ = engine.handleLocalCopy(
                changeCount: currentCount,
                pasteboardTypes: typeNames,
                payload: .plainText(text)
            )
        }
    }

    // MARK: - 远端内容写入本地剪贴板（标记自写防回环）

    private func applyRemoteTextToPasteboard(_ text: String) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(text, forType: .string)
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(
            changeCount: cc,
            contentDigest: ClipboardSyncEngine.digestHex(forText: text)
        )
    }

    private func applyRemoteImageToPasteboard(_ pngData: Data) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setData(pngData, forType: .png)
        if let img = NSImage(data: pngData), let tiff = img.tiffRepresentation {
            pb.setData(tiff, forType: .tiff)
        }
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(
            changeCount: cc,
            contentDigest: ClipboardSyncEngine.digestHex(forData: pngData)
        )
    }

    /// 收到对端 `0x24 RemoteFileIndex` 时严格遵循「纯索引零预拉」原则：
    /// - 绝不向 `NSPasteboard.general` 写入 `public.file-url` Promise（访达在前台时会于 ~50ms 内主动探测并提前触发拉流）；
    /// - 仅调用 `pb.clearContents()` 清除本机剪贴板残留的旧文本/旧图片，避免用户在访达误贴旧文本产生「已粘贴 YYYY-MM-DD ...」；
    /// - 真正的文件/文件夹传输仅在用户显式按下 `Cmd + V` 时由动态热键按需流式触发。
    private func syncRemoteFileIndexToSystemPasteboard(_ index: RemoteFileIndexPayload?) {
        guard let index, !index.cleared, !index.items.isEmpty, !index.token.isEmpty else {
            return
        }
        let pb = NSPasteboard.general
        pb.clearContents()
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(changeCount: cc, contentDigest: nil)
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
        if activeTransfer?.phase.isActive == true {
            resurfaceCapsuleForActiveTransfer()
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
            guard self.activeTransfer?.phase.isActive != true,
                  let currentIdx = self.armedRemoteFileIndex,
                  currentIdx.token == armedToken else {
                return
            }
            self.startPull(index: currentIdx, destinationURL: resolution.directoryURL, targetKind: resolution.kind)
        }
    }

    private func startPull(index: RemoteFileIndexPayload, destinationURL: URL, targetKind: PasteTargetKind) {
        let now = ProcessInfo.processInfo.systemUptime
        guard let transferId = engine.fileStream.startPull(index: index, destinationDir: destinationURL, targetOs: "macos") else {
            return
        }
        pendingPullContext = PendingPullContext(
            transferId: transferId,
            targetKind: targetKind,
            startedAtUptime: now
        )
    }

    // MARK: - 传输进度协调、250ms 小文件直贴回放与胶囊状态机

    private func handleTransferProgress(_ snapshot: TransferProgressSnapshot) {
        let now = ProcessInfo.processInfo.systemUptime
        let prevTransferId = activeTransfer?.transferId
        activeTransfer = snapshot

        switch snapshot.phase {
        case .preparing, .active:
            panelCompletionClearWorkItem?.cancel()
            panelCompletionClearWorkItem = nil
            if prevTransferId != snapshot.transferId {
                visibilitySM.onTransferStarted(transferId: snapshot.transferId, at: now)
                ensureCapsuleTickTimer()
            }
            if visibilitySM.presentation.isCapsuleVisible {
                capsuleController.update(snapshot: snapshot)
            }

        case .completed:
            let elapsed = now - snapshot.startedAtUptime
            let isFast = elapsed <= TransferCapsuleVisibilityStateMachine.showDelaySeconds
            var didReplayChatPaste = false

            if snapshot.direction == .receiving,
               let ctx = pendingPullContext,
               ctx.transferId == snapshot.transferId {
                pendingPullContext = nil
                if ctx.targetKind == .otherApp && isFast && !snapshot.finalizedURLs.isEmpty {
                    performSmallFileDirectAppPasteReplay(urls: snapshot.finalizedURLs)
                    didReplayChatPaste = true
                }
            }

            visibilitySM.onTransferCompleted(
                transferId: snapshot.transferId,
                at: now,
                suppressFastToast: isFast || didReplayChatPaste
            )
            if visibilitySM.presentation.isCapsuleVisible {
                capsuleController.show(snapshot: snapshot)
                ensureCapsuleTickTimer()
            } else {
                capsuleController.hide()
            }

            // 面板常驻完成卡 3 秒后自动淡出清理（无论极速胶囊是否被抑制）
            panelCompletionClearWorkItem?.cancel()
            let completedId = snapshot.transferId
            let clearWork = DispatchWorkItem { [weak self] in
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    if self.activeTransfer?.transferId == completedId, self.activeTransfer?.phase == .completed {
                        self.activeTransfer = nil
                        self.syncCapsuleStateToUI()
                    }
                }
            }
            panelCompletionClearWorkItem = clearWork
            DispatchQueue.main.asyncAfter(
                deadline: .now() + TransferCapsuleVisibilityStateMachine.completionFadeSeconds,
                execute: clearWork
            )

        case .failed:
            if pendingPullContext?.transferId == snapshot.transferId {
                pendingPullContext = nil
            }
            visibilitySM.onTransferFailed(transferId: snapshot.transferId, at: now)
            capsuleController.show(snapshot: snapshot)
            ensureCapsuleTickTimer()

        case .cancelled:
            if pendingPullContext?.transferId == snapshot.transferId {
                pendingPullContext = nil
            }
            visibilitySM.onTransferCancelled()
            capsuleController.hide()
            activeTransfer = nil
        }

        syncCapsuleStateToUI()
    }

    /// `< 250ms` 在微信 / 飞书 / Slack / 浏览器等非访达应用中完成粘贴时：
    /// 将落盘后的本地文件 URL 写入剪贴板（标记自写防回环），临时卸载 `Cmd+V` 拦截并合成一次原生 `Cmd+V` 实现一步直贴。
    private func performSmallFileDirectAppPasteReplay(urls: [URL]) {
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.writeObjects(urls as [NSURL])
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        engine.markLocalSelfWrite(
            changeCount: cc,
            contentDigest: ClipboardSyncEngine.digestHex(forFileURLs: urls)
        )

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

    private func resurfaceCapsuleForActiveTransfer() {
        guard let snap = activeTransfer, snap.phase.isActive else { return }
        let now = ProcessInfo.processInfo.systemUptime
        visibilitySM.onRepeatPasteWhileActive(transferId: snap.transferId, at: now)
        capsuleController.flash(snapshot: snap)
        syncCapsuleStateToUI()
        ensureCapsuleTickTimer()
    }

    private func ensureCapsuleTickTimer() {
        guard capsuleTickTimer == nil else { return }
        let timer = Timer(timeInterval: 0.1, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.tickCapsuleVisibility()
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        capsuleTickTimer = timer
    }

    private func tickCapsuleVisibility() {
        let now = ProcessInfo.processInfo.systemUptime
        let prev = visibilitySM.presentation
        let next = visibilitySM.onTick(at: now)

        if prev != next {
            switch next {
            case .expanded:
                if let snap = activeTransfer {
                    capsuleController.show(snapshot: snap)
                }
            case .collapsedToMenuBar:
                capsuleController.hide()
            case .hidden:
                capsuleController.hide()
                if activeTransfer?.phase.isTerminal == true {
                    activeTransfer = nil
                }
            case .completedToast, .errorToast:
                if let snap = activeTransfer {
                    capsuleController.show(snapshot: snap)
                }
            case .pendingThreshold:
                break
            }
        }

        syncCapsuleStateToUI()

        if next == .hidden || (activeTransfer == nil && !next.isCapsuleVisible) {
            capsuleTickTimer?.invalidate()
            capsuleTickTimer = nil
        }
    }

    private func syncCapsuleStateToUI() {
        let active = visibilitySM.presentation.isMenuBarIndicatorActive && (activeTransfer?.phase.isActive == true)
        if isMenuBarTransferIndicatorActive != active {
            isMenuBarTransferIndicatorActive = active
        }
        let collapsed: Bool
        if case .collapsedToMenuBar = visibilitySM.presentation {
            collapsed = true
        } else {
            collapsed = false
        }
        if isCapsuleCollapsedToMenuBar != collapsed {
            isCapsuleCollapsedToMenuBar = collapsed
        }
        let progress = active ? activeTransfer?.fraction : nil
        if menuBarTransferProgress != progress {
            menuBarTransferProgress = progress
        }
    }
}
