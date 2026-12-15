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
    private var armedPasteboardChangeCount: Int?
    private var activeRemotePasteSession: RemoteFilePasteboardSession?
    private var activeRemoteItemProviders: [RemoteFileItemPasteboardProvider] = []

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
        RemoteFilePasteboardSession.cleanupStaleStagingRootAsync()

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
        armedPasteboardChangeCount = nil
        activeRemotePasteSession?.invalidate()
        activeRemotePasteSession = nil
        activeRemoteItemProviders.removeAll()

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
        armedPasteboardChangeCount = nil
        activeRemotePasteSession?.invalidate()
        activeRemotePasteSession = nil
        activeRemoteItemProviders.removeAll()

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

    /// 收到对端 `0x24 RemoteFileIndex` 时同步接管 `NSPasteboard.general`：
    /// 1. 立即清除本地剪贴板残留的旧文本/旧图片，彻底杜绝访达右键「粘贴项目」误把旧文本存为「已粘贴 YYYY-MM-DD ...」；
    /// 2. 注入按需懒加载的 `public.file-url` `NSPasteboardItemDataProvider`（附带 `TransientType + AutoGeneratedType` 防第三方剪贴板历史软件后台偷拉）：
    ///    - 按 `Cmd + V` 时由 Carbon 热键拦截走零双写流式直传；
    ///    - 在访达中点鼠标右键「粘贴项目」时按需拉取到暂存目录并以原始文件名落入右键所在目录。
    private func syncRemoteFileIndexToSystemPasteboard(_ index: RemoteFileIndexPayload?) {
        let pb = NSPasteboard.general

        guard let index, !index.cleared, !index.items.isEmpty, !index.token.isEmpty else {
            activeRemotePasteSession?.invalidate()
            activeRemotePasteSession = nil
            activeRemoteItemProviders.removeAll()
            if let armedCC = armedPasteboardChangeCount, pb.changeCount == armedCC {
                pb.clearContents()
                let cc = pb.changeCount
                lastObservedChangeCount = cc
                engine.markLocalSelfWrite(changeCount: cc, contentDigest: nil)
            }
            armedPasteboardChangeCount = nil
            return
        }

        activeRemotePasteSession?.invalidate()
        let session = RemoteFilePasteboardSession(
            index: index,
            engine: engine,
            onFallbackLargeAsyncPaste: { [weak self] in
                Task { @MainActor [weak self] in
                    self?.handleCmdVHotKeyPressed()
                }
            }
        )

        var items: [NSPasteboardItem] = []
        var providers: [RemoteFileItemPasteboardProvider] = []
        let transientType = NSPasteboard.PasteboardType("org.nspasteboard.TransientType")
        let autoGenType = NSPasteboard.PasteboardType("org.nspasteboard.AutoGeneratedType")

        for (idx, entry) in index.items.enumerated() {
            let pbItem = NSPasteboardItem()
            let provider = RemoteFileItemPasteboardProvider(
                session: session,
                itemIndex: idx,
                expectedName: entry.name,
                onPromiseFulfilled: { [weak self] in
                    guard let self else { return }
                    let currentCC = NSPasteboard.general.changeCount
                    self.lastObservedChangeCount = currentCC
                    self.armedPasteboardChangeCount = currentCC
                    self.engine.markLocalSelfWrite(changeCount: currentCC, contentDigest: nil)
                }
            )
            pbItem.setDataProvider(provider, forTypes: [.fileURL])
            pbItem.setData(Data(), forType: transientType)
            pbItem.setData(Data(), forType: autoGenType)
            items.append(pbItem)
            providers.append(provider)
        }

        pb.clearContents()
        _ = pb.writeObjects(items)
        let cc = pb.changeCount
        lastObservedChangeCount = cc
        armedPasteboardChangeCount = cc
        activeRemotePasteSession = session
        activeRemoteItemProviders = providers
        engine.markLocalSelfWrite(changeCount: cc, contentDigest: nil)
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
        guard let idx = armedRemoteFileIndex else {
            unregisterCmdVHotKey()
            return
        }
        let resolution = PasteTargetResolver.resolve(defaultDirectory: defaultPasteDirectoryURL)
        startPull(index: idx, destinationURL: resolution.directoryURL, targetKind: resolution.kind)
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

// MARK: - 访达右键「粘贴项目」按需懒加载文件提供器（保留原始文件名，防第三方剪贴板工具后台预拉，超大文件自动转异步胶囊流）

private final class RemoteFilePasteboardSession: @unchecked Sendable {
    private static let maxSyncPasteboardStagingBytes: UInt64 = 256 * 1024 * 1024 // 256 MB
    private static let syncWaitTimeoutSeconds: TimeInterval = 15.0
    private static let multiItemCacheReuseWindowSeconds: TimeInterval = 4.0

    private let index: RemoteFileIndexPayload
    private weak var engine: ClipboardSyncEngine?
    private let onFallbackLargeAsyncPaste: @Sendable () -> Void
    private let lock = NSLock()
    private var isInvalidated = false
    private var cachedURLs: [URL] = []
    private var cachedAtUptime: TimeInterval = 0
    private var lastFallbackTriggeredUptime: TimeInterval = 0

    init(
        index: RemoteFileIndexPayload,
        engine: ClipboardSyncEngine,
        onFallbackLargeAsyncPaste: @escaping @Sendable () -> Void
    ) {
        self.index = index
        self.engine = engine
        self.onFallbackLargeAsyncPaste = onFallbackLargeAsyncPaste
    }

    func invalidate() {
        lock.lock()
        isInvalidated = true
        cachedURLs.removeAll()
        lock.unlock()
    }

    static var stagingRootDirectory: URL {
        let base = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        return base
            .appendingPathComponent("com.midisplay.app", isDirectory: true)
            .appendingPathComponent("PasteStaging", isDirectory: true)
    }

    static func cleanupStaleStagingRootAsync() {
        let root = stagingRootDirectory
        DispatchQueue.global(qos: .utility).async {
            try? FileManager.default.removeItem(at: root)
        }
    }

    @MainActor
    func provideFileURL(forItemIndex itemIndex: Int, expectedName: String) -> URL? {
        // 仅允许前台应用为访达（用户点击了访达右键「粘贴项目」或菜单栏「编辑 -> 粘贴项目」）时触发按需拉流；
        // 彻底拦截任何无视 TransientType 的后台剪贴板监控程序偷拉文件。
        guard NSWorkspace.shared.frontmostApplication?.bundleIdentifier == "com.apple.finder" else {
            return nil
        }

        lock.lock()
        if isInvalidated {
            lock.unlock()
            return nil
        }
        let now = ProcessInfo.processInfo.systemUptime
        if !cachedURLs.isEmpty, (now - cachedAtUptime) <= Self.multiItemCacheReuseWindowSeconds {
            let urls = cachedURLs
            lock.unlock()
            return Self.matchURL(in: urls, itemIndex: itemIndex, expectedName: expectedName)
        }
        lock.unlock()

        guard let engine, engine.armedRemoteFileIndex?.token == index.token else {
            return nil
        }

        // 超大文件（> 256MB）或未知体积目录树不阻塞访达主线程，自动无缝转入当前访达目录异步流式直传 + 悬浮胶囊进度条
        let isLargeOrUnboundedTree = index.knownBytes > Self.maxSyncPasteboardStagingBytes
            || (index.hasDirectories && index.knownBytes == 0)
        if isLargeOrUnboundedTree {
            lock.lock()
            let shouldTrigger = (now - lastFallbackTriggeredUptime) > 1.5
            if shouldTrigger {
                lastFallbackTriggeredUptime = now
            }
            lock.unlock()
            if shouldTrigger {
                onFallbackLargeAsyncPaste()
            }
            return nil
        }

        let batchDir = Self.stagingRootDirectory
            .appendingPathComponent(UUID().uuidString, isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: batchDir, withIntermediateDirectories: true)
        } catch {
            return nil
        }

        let semaphore = DispatchSemaphore(value: 0)
        let resultBox = LockedURLResultBox()

        guard engine.fileStream.startPull(
            index: index,
            destinationDir: batchDir,
            targetOs: "macos",
            onTerminal: { snapshot in
                if snapshot.phase == .completed {
                    resultBox.set(snapshot.finalizedURLs)
                }
                semaphore.signal()
            }
        ) != nil else {
            try? FileManager.default.removeItem(at: batchDir)
            return nil
        }

        let waitResult = semaphore.wait(timeout: .now() + Self.syncWaitTimeoutSeconds)
        guard waitResult == .success else {
            engine.fileStream.cancelActiveTransfer(reason: "pasteboard_timeout")
            return nil
        }

        let finalized = resultBox.get()
        guard !finalized.isEmpty else {
            try? FileManager.default.removeItem(at: batchDir)
            return nil
        }

        lock.lock()
        cachedURLs = finalized
        cachedAtUptime = ProcessInfo.processInfo.systemUptime
        lock.unlock()

        return Self.matchURL(in: finalized, itemIndex: itemIndex, expectedName: expectedName)
    }

    private static func matchURL(in urls: [URL], itemIndex: Int, expectedName: String) -> URL? {
        if let sanitized = SynergyPathSanitizer.sanitizeFilenameComponent(expectedName, forWindows: false),
           let exact = urls.first(where: { $0.lastPathComponent == sanitized }) {
            return exact
        }
        if let rawMatch = urls.first(where: { $0.lastPathComponent == expectedName }) {
            return rawMatch
        }
        if itemIndex >= 0 && itemIndex < urls.count {
            return urls[itemIndex]
        }
        return urls.first
    }
}

private final class LockedURLResultBox: @unchecked Sendable {
    private let lock = NSLock()
    private var urls: [URL] = []

    func set(_ value: [URL]) {
        lock.lock()
        urls = value
        lock.unlock()
    }

    func get() -> [URL] {
        lock.lock()
        defer { lock.unlock() }
        return urls
    }
}

private final class RemoteFileItemPasteboardProvider: NSObject, NSPasteboardItemDataProvider {
    private let session: RemoteFilePasteboardSession
    private let itemIndex: Int
    private let expectedName: String
    private let onPromiseFulfilled: () -> Void

    init(
        session: RemoteFilePasteboardSession,
        itemIndex: Int,
        expectedName: String,
        onPromiseFulfilled: @escaping () -> Void
    ) {
        self.session = session
        self.itemIndex = itemIndex
        self.expectedName = expectedName
        self.onPromiseFulfilled = onPromiseFulfilled
    }

    func pasteboard(_ pasteboard: NSPasteboard?, item: NSPasteboardItem, provideDataForType type: NSPasteboard.PasteboardType) {
        guard type == .fileURL else { return }
        MainActor.assumeIsolated {
            if let stagedURL = session.provideFileURL(forItemIndex: itemIndex, expectedName: expectedName) {
                item.setString(stagedURL.absoluteString, forType: .fileURL)
                onPromiseFulfilled()
            }
        }
    }
}
