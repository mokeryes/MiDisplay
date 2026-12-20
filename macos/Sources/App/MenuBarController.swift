import AppKit
import Combine
import SwiftUI

/// 原生菜单栏控制器：
/// - 左键点击：紧贴顶栏弹出无边框圆角控制面板（解决 SwiftUI MenuBarExtra 顶部留白漂移问题）；
/// - 右键 / Control+左键点击：在同一位置弹出 268 pt Liquid Glass 模块浮层（画面与控光 / 屏幕开关 / 显示拓扑开关 + 刷新 / 设置 / 退出）；
/// - 两种浮层共用同一个无边框 NSPanel，左右键可无缝互相切换。
@MainActor
final class MenuBarController: NSObject, NSWindowDelegate {
    /// 当前浮层形态
    private enum PopoverMode: Hashable {
        case main
        case contextMenu
    }

    static weak var shared: MenuBarController?

    private let state: AppState
    let transition: UITransitionAdapter?
    private let statusItem: NSStatusItem
    private var panel: MenuBarPanel?
    private var hostingController: NSHostingController<AnyView>?
    private var activeMode: PopoverMode?
    private var stateCancellable: AnyCancellable?
    private var themePanelCancellable: AnyCancellable?
    private var globalClickMonitor: Any?
    private var localClickMonitor: Any?
    private var screenParamsObserver: NSObjectProtocol?
    private var lastRenderedIconKey: IconRenderKey?
    private var kvmBlinkTimer: Timer?
    private var kvmArrowBlinkOn: Bool = true
    private var cachedKvmBlinkImages: (on: NSImage, off: NSImage)?
    private static let kvmBlinkInterval: TimeInterval = 0.7
    private var currentMaxPanelHeight: CGFloat = 760
    private var lastAutoClosedUptime: TimeInterval = 0
    /// 最近一次被自动关闭（点外部 / 失焦）的浮层形态：去抖只针对「同形态」重开，切换形态永不被去抖拦截
    private var lastAutoClosedMode: PopoverMode?
    /// 各形态最近一次由真实（已挂载）SwiftUI 布局上报的内容自然高度；仅用于离屏测量不可信时的兜底
    private var lastReportedContentHeights: [PopoverMode: CGFloat] = [:]
    /// 每次弹出自增，作为 `MenuBarPanelShell` 的 identity，保证每次打开都会重新上报真实高度
    private var panelGeneration = 0

    private static let panelWidth: CGFloat = PanelContent.popupWidth
    private static let contextWidth: CGFloat = ContextPopoverMetrics.width
    private static let topGapBelowMenuBar: CGFloat = 4

    private struct IconRenderKey: Equatable {
        let state: MenuBarVisualState
        let transferBucket: Int?
        let runningCount: Int
        let pausedCount: Int
        let kvmCrossingActive: Bool
        let tooltip: String
    }

    init(state: AppState) {
        self.state = state
        let policy = UITransition.Policy(ProcessInfo.processInfo.environment)
        transition = policy.enabled ? UITransitionAdapter(state: state, policy: policy) : nil
        self.statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        super.init()
        Self.shared = self

        configureStatusButton()
        updateIcon(force: true)

        stateCancellable = state.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                self?.updateIcon(force: false)
            }

        if let adapter = transition {
            themePanelCancellable = adapter.themeRuntime.objectWillChange
                .receive(on: DispatchQueue.main)
                .sink { [weak self] _ in
                    Task { @MainActor [weak self] in
                        self?.syncVisiblePanelTheme()
                    }
                }
        }

        screenParamsObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.repositionPanelIfVisible()
            }
        }
    }

    deinit {
        themePanelCancellable?.cancel()
        themePanelCancellable = nil
        stateCancellable?.cancel()
        stateCancellable = nil
        kvmBlinkTimer?.invalidate()
        kvmBlinkTimer = nil
        if let screenParamsObserver {
            NotificationCenter.default.removeObserver(screenParamsObserver)
        }
    }

    private func syncVisiblePanelTheme() {
        guard let panel, panel.isVisible else { return }
        if let adapter = transition, adapter.isNewShellEnabled {
            let targetAppearance: NSAppearance.Name = (adapter.themeRuntime.resolvedMode == .dark) ? .darkAqua : .aqua
            if panel.appearance?.name != targetAppearance {
                panel.appearance = NSAppearance(named: targetAppearance)
            }
            let targetRadius = adapter.themeRuntime.renderContext.palette.radiusCard
            if let layer = panel.contentView?.layer, layer.cornerRadius != targetRadius {
                layer.cornerRadius = targetRadius
                layer.cornerCurve = .continuous
                panel.invalidateShadow()
            }
        } else {
            if panel.appearance != nil {
                panel.appearance = nil
            }
            if let layer = panel.contentView?.layer, layer.cornerRadius != DS.cardRadius {
                layer.cornerRadius = DS.cardRadius
                layer.cornerCurve = .continuous
                panel.invalidateShadow()
            }
        }
    }

    var isPanelVisible: Bool {
        panel?.isVisible == true
    }

    func openMainPanel() {
        if isPanelVisible, activeMode == .main {
            return
        }
        openPopover(.main)
    }

    func closePanel(recordAutoClose: Bool = false) {
        guard let panel, panel.isVisible else { return }
        if recordAutoClose {
            lastAutoClosedUptime = ProcessInfo.processInfo.systemUptime
            lastAutoClosedMode = activeMode
        }
        panel.orderOut(nil)
        activeMode = nil
        hostingController?.rootView = AnyView(EmptyView())
        if let adapter = transition, adapter.isNewShellEnabled {
            adapter.cancelActiveBrightnessDrag(reason: .cancelled)
            adapter.onQuickPanelDismissed()
        }
        state.onPanelClosed()
        statusItem.button?.highlight(false)
        removeDismissMonitors()
    }

    // MARK: - 状态栏图标与点击分发

    private func configureStatusButton() {
        guard let button = statusItem.button else { return }
        button.imagePosition = .imageOnly
        button.target = self
        button.action = #selector(handleStatusItemClick(_:))
        button.sendAction(on: [.leftMouseDown, .rightMouseDown])
        button.toolTip = "MiDisplay（左键打开控制面板，右键开关面板模块）"
    }

    private func updateIcon(force: Bool) {
        let sync = state.clipboardSync
        let runningCount = sync.runningTransferCount
        let pausedCount = sync.pausedTransferCount
        let transferProgress: Double?
        if sync.isMenuBarTransferIndicatorActive {
            if runningCount > 0 {
                transferProgress = sync.menuBarTransferProgress ?? 0.1
            } else if pausedCount > 0 {
                // 仅剩已暂停任务时展示静态暂停进度，不误报正在传输
                transferProgress = sync.menuBarTransferProgress ?? 0.08
            } else {
                transferProgress = nil
            }
        } else {
            transferProgress = nil
        }

        let bucket = transferProgress.map { Int(($0 * 10.0).rounded()) }
        let kvmCrossingActive = state.kvmCrossingActive
        let kvmCursorLockedOnPeer = state.kvmCursorLockedOnPeer
        let tooltip: String
        if let transferTip = sync.menuBarTransferTooltip {
            tooltip = transferTip
        } else if kvmCursorLockedOnPeer {
            tooltip = "MiDisplay · 共享光标已锁定在 \(state.kvmActiveFocusHostName)"
        } else if kvmCrossingActive {
            tooltip = "MiDisplay · 跨屏已激活（\(state.kvmToggleHotkey.displayString)）"
        } else {
            tooltip = "MiDisplay（左键打开控制面板，右键开关面板模块）"
        }
        let key = IconRenderKey(
            state: state.menuBarVisualState,
            transferBucket: bucket,
            runningCount: runningCount,
            pausedCount: pausedCount,
            kvmCrossingActive: kvmCrossingActive,
            tooltip: tooltip
        )
        guard force || key != lastRenderedIconKey else { return }
        let wasBlinking = (kvmBlinkTimer != nil)
        lastRenderedIconKey = key
        let shouldBlink = kvmCrossingActive && transferProgress == nil
        if shouldBlink {
            let frames = ensureCachedKvmBlinkImages()
            if !wasBlinking {
                kvmArrowBlinkOn = true
                startKvmBlinkTimer()
            }
            statusItem.button?.image = kvmArrowBlinkOn ? frames.on : frames.off
        } else {
            stopKvmBlinkTimer()
            statusItem.button?.image = MenuBarIcon.image(
                for: key.state,
                transferProgress: transferProgress,
                kvmCrossingActive: false
            )
        }
        statusItem.button?.toolTip = tooltip
    }

    private func ensureCachedKvmBlinkImages() -> (on: NSImage, off: NSImage) {
        if let cachedKvmBlinkImages {
            return cachedKvmBlinkImages
        }
        let pair = (
            on: MenuBarIcon.image(for: .online, transferProgress: nil, kvmCrossingActive: true, kvmArrowVisible: true),
            off: MenuBarIcon.image(for: .online, transferProgress: nil, kvmCrossingActive: true, kvmArrowVisible: false)
        )
        cachedKvmBlinkImages = pair
        return pair
    }

    private func startKvmBlinkTimer() {
        stopKvmBlinkTimer()
        let timer = Timer(timeInterval: Self.kvmBlinkInterval, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.kvmBlinkTimer != nil else { return }
                let frames = self.ensureCachedKvmBlinkImages()
                self.kvmArrowBlinkOn.toggle()
                self.statusItem.button?.image = self.kvmArrowBlinkOn ? frames.on : frames.off
            }
        }
        RunLoop.main.add(timer, forMode: .common)
        kvmBlinkTimer = timer
    }

    private func stopKvmBlinkTimer() {
        kvmBlinkTimer?.invalidate()
        kvmBlinkTimer = nil
        kvmArrowBlinkOn = true
    }

    @objc private func handleStatusItemClick(_ sender: Any?) {
        guard let event = NSApp.currentEvent else {
            togglePopover(.main)
            return
        }

        let isRightClick = event.type == .rightMouseDown
            || event.type == .rightMouseUp
            || event.modifierFlags.contains(.control)

        togglePopover(isRightClick ? .contextMenu : .main)
    }

    // MARK: - 浮层状态机（.main 376 pt ⇄ .contextMenu 268 pt）

    private func width(for mode: PopoverMode) -> CGFloat {
        switch mode {
        case .main: return Self.panelWidth
        case .contextMenu: return Self.contextWidth
        }
    }

    /// - 已关闭：打开请求的形态；
    /// - 已打开同形态：关闭；
    /// - 已打开另一形态：原地无缝切换（不经过关闭去抖）。
    private func togglePopover(_ mode: PopoverMode) {
        if isPanelVisible {
            if activeMode == mode {
                closePanel()
            } else {
                openPopover(mode)
            }
            return
        }
        // 防止点击状态栏图标关闭浮层时，resignKey/全局监听先一步关窗导致再次瞬间弹开（仅限同形态重开）
        if lastAutoClosedMode == mode,
           ProcessInfo.processInfo.systemUptime - lastAutoClosedUptime < 0.18 {
            return
        }
        openPopover(mode)
    }

    private func openPopover(_ mode: PopoverMode) {
        guard let button = statusItem.button, let anchorWindow = button.window else { return }

        let anchorRect = anchorWindow.frame
        let screen = anchorWindow.screen ?? NSScreen.main
        let visibleFrame = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 1440, height: 900)
        let maxHeight = MenuBarPanelPlacement.maxPanelHeight(
            anchorRect: anchorRect,
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )
        currentMaxPanelHeight = maxHeight
        activeMode = mode

        let panel = ensurePanel()
        guard let hostingController else { return }

        if let adapter = transition, adapter.isNewShellEnabled {
            adapter.cancelActiveBrightnessDrag(reason: .cancelled)
            if mode == .main {
                adapter.onQuickPanelOpened()
            }
            let targetAppearance: NSAppearance.Name = (adapter.themeRuntime.resolvedMode == .dark) ? .darkAqua : .aqua
            if panel.appearance?.name != targetAppearance {
                panel.appearance = NSAppearance(named: targetAppearance)
            }
            panel.contentView?.layer?.cornerRadius = adapter.themeRuntime.renderContext.palette.radiusCard
        } else {
            if panel.appearance != nil {
                panel.appearance = nil
            }
            panel.contentView?.layer?.cornerRadius = DS.cardRadius
        }

        // 内容为静态（非 Lazy）布局，离屏测量即可得到确定性高度；
        // 若测量异常偏小（未布局的离屏视图），回退到历史真实高度或安全兜底值，绝不以被裁切的切片打开
        let measured = measureContentHeight(for: mode)
        let contentHeight = resolvedHeight(measured: measured, mode: mode, maxHeight: maxHeight)
        let contentSize = CGSize(width: width(for: mode), height: contentHeight)

        // 销毁旧视图树前先释放可能残留的滑块拖动锁
        state.onPanelClosed()
        panelGeneration += 1
        hostingController.rootView = makeRootView(for: mode, maxHeight: maxHeight)

        let targetFrame = MenuBarPanelPlacement.frame(
            anchorRect: anchorRect,
            contentSize: contentSize,
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )

        panel.setFrame(targetFrame, display: false)
        panel.contentView?.frame = NSRect(origin: .zero, size: targetFrame.size)
        hostingController.view.frame = NSRect(origin: .zero, size: targetFrame.size)
        panel.contentView?.layoutSubtreeIfNeeded()
        panel.makeKeyAndOrderFront(nil)
        // 窗口显示后再布局一次，让 SwiftUI 以真实窗口尺寸上报自然高度（见 handlePanelContentSizeChange）
        hostingController.view.layoutSubtreeIfNeeded()
        panel.invalidateShadow()
        button.highlight(true)
        installDismissMonitors()

        if mode == .main {
            state.onPanelOpened()
        }
    }

    private func resolvedHeight(measured: CGFloat, mode: PopoverMode, maxHeight: CGFloat) -> CGFloat {
        switch mode {
        case .main:
            return MenuBarPanelPlacement.resolvedContentHeight(
                measured: measured,
                cached: lastReportedContentHeights[.main],
                maxHeight: maxHeight
            )
        case .contextMenu:
            return MenuBarPanelPlacement.resolvedContentHeight(
                measured: measured,
                cached: lastReportedContentHeights[.contextMenu],
                maxHeight: maxHeight,
                minimumTrusted: MenuBarPanelPlacement.contextMinimumTrustedContentHeight,
                fallback: MenuBarPanelPlacement.contextFallbackContentHeight
            )
        }
    }

    /// 以独立挂载的 NSHostingView 测量内容在固定宽度下的完整自然高度。
    /// 内容自身不包含 AirBackdrop / LazyVGrid，因此不会被 ignoresSafeArea 或惰性布局拉偏。
    private func measureContentHeight(for mode: PopoverMode) -> CGFloat {
        let measureWidth = width(for: mode)
        let rootView: AnyView
        if let adapter = transition, adapter.isNewShellEnabled {
            switch mode {
            case .main:
                rootView = AnyView(
                    UIP3QuickPanelView(
                        state: state,
                        adapter: adapter,
                        isStandaloneWindow: false,
                        onDismiss: nil
                    )
                    .environment(\.uiTheme, adapter.themeRuntime.renderContext)
                    .fixedSize(horizontal: false, vertical: true)
                )
            case .contextMenu:
                rootView = AnyView(
                    UIP3ContextMenuView(
                        state: state,
                        adapter: adapter,
                        onDismiss: {}
                    )
                    .environment(\.uiTheme, adapter.themeRuntime.renderContext)
                    .fixedSize(horizontal: false, vertical: true)
                )
            }
        } else {
            switch mode {
            case .main:
                rootView = AnyView(
                    PanelContent(state: state, isStandaloneWindow: false)
                        .fixedSize(horizontal: false, vertical: true)
                )
            case .contextMenu:
                rootView = AnyView(
                    ContextPopoverContent(state: state, onDismiss: {})
                        .fixedSize(horizontal: false, vertical: true)
                )
            }
        }
        let measureController = NSHostingController(rootView: rootView)
        let measureView = measureController.view
        measureView.frame = NSRect(x: 0, y: 0, width: measureWidth, height: 10)
        measureView.layoutSubtreeIfNeeded()
        let fitting = measureView.fittingSize.height
        let ideal = measureController.sizeThatFits(
            in: CGSize(width: measureWidth, height: CGFloat.greatestFiniteMagnitude)
        ).height
        return max(fitting, ideal)
    }

    private func ensurePanel() -> MenuBarPanel {
        if let panel {
            return panel
        }

        let newPanel = MenuBarPanel(
            contentRect: NSRect(x: 0, y: 0, width: Self.panelWidth, height: MenuBarPanelPlacement.fallbackContentHeight),
            styleMask: [.nonactivatingPanel, .borderless, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newPanel.isFloatingPanel = true
        newPanel.level = .statusBar
        newPanel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .ignoresCycle]
        newPanel.isOpaque = false
        newPanel.backgroundColor = .clear
        newPanel.hasShadow = true
        newPanel.isMovable = false
        newPanel.hidesOnDeactivate = false
        newPanel.delegate = self
        newPanel.onEscape = { [weak self] in
            guard let self else { return }
            if let adapter = self.transition, adapter.isNewShellEnabled {
                let target = UIP3Shell.EscPriorityResolver.resolve(
                    isCalibrationActive: self.state.screenCalibration.isActive,
                    isSystemDialogOrMenuOpen: NSApp.modalWindow != nil,
                    isShortcutRecording: false,
                    hasActiveDragOrConfirm: adapter.brightnessFlow.dragLock != nil,
                    isQuickPanelOrMenuOpen: self.isPanelVisible,
                    isControlCenterOpen: UIP3ControlCenterWindowController.shared.isVisible,
                    platform: .macOS
                )
                switch target {
                case .activeDragOrConfirm:
                    adapter.cancelActiveBrightnessDrag(reason: .cancelled)
                case .quickPanelOrMenu:
                    self.closePanel()
                default:
                    break
                }
            } else {
                self.closePanel()
            }
        }

        let controller = NSHostingController(rootView: AnyView(EmptyView()))
        controller.sizingOptions = []
        controller.view.translatesAutoresizingMaskIntoConstraints = true
        controller.view.autoresizingMask = [.width, .height]
        controller.view.wantsLayer = true
        controller.view.layer?.backgroundColor = NSColor.clear.cgColor

        // contentView 自身持有 26 pt continuous 圆角遮罩：窗口四角（含顶部）始终是圆角，
        // 与浮层外壳的外轮廓裁剪 + 细描边完全一致，不会出现方角或溢出窗口边界的内容
        let container = NSView(frame: NSRect(x: 0, y: 0, width: Self.panelWidth, height: MenuBarPanelPlacement.fallbackContentHeight))
        container.autoresizingMask = [.width, .height]
        container.wantsLayer = true
        if let layer = container.layer {
            layer.backgroundColor = NSColor.clear.cgColor
            layer.cornerRadius = DS.cardRadius
            layer.cornerCurve = .continuous
            layer.masksToBounds = true
        }
        controller.view.frame = container.bounds
        container.addSubview(controller.view)
        newPanel.contentView = container

        self.hostingController = controller
        self.panel = newPanel
        return newPanel
    }

    private func makeRootView(for mode: PopoverMode, maxHeight: CGFloat) -> AnyView {
        if let adapter = transition, adapter.isNewShellEnabled {
            switch mode {
            case .main:
                return AnyView(
                    UIP3MenuBarPanelShell(
                        state: state,
                        adapter: adapter,
                        width: Self.panelWidth,
                        maxHeight: maxHeight,
                        generation: panelGeneration,
                        onDismiss: { [weak self] in
                            self?.closePanel()
                        },
                        onContentSizeChange: { [weak self] newSize in
                            self?.handlePanelContentSizeChange(newSize, mode: .main)
                        }
                    )
                )
            case .contextMenu:
                return AnyView(
                    UIP3ContextPopoverShell(
                        state: state,
                        adapter: adapter,
                        width: Self.contextWidth,
                        generation: panelGeneration,
                        onDismiss: { [weak self] in
                            self?.closePanel()
                        },
                        onContentSizeChange: { [weak self] newSize in
                            self?.handlePanelContentSizeChange(newSize, mode: .contextMenu)
                        }
                    )
                )
            }
        }
        switch mode {
        case .main:
            return AnyView(
                MenuBarPanelShell(
                    state: state,
                    width: Self.panelWidth,
                    maxHeight: maxHeight,
                    generation: panelGeneration
                ) { [weak self] newSize in
                    self?.handlePanelContentSizeChange(newSize, mode: .main)
                }
            )
        case .contextMenu:
            return AnyView(
                ContextPopoverShell(
                    state: state,
                    width: Self.contextWidth,
                    generation: panelGeneration,
                    onDismiss: { [weak self] in
                        self?.closePanel()
                    },
                    onContentSizeChange: { [weak self] newSize in
                        self?.handlePanelContentSizeChange(newSize, mode: .contextMenu)
                    }
                )
            )
        }
    }

    /// 真实布局上报的内容高度。
    /// 注意：绝不以 `panel.isVisible` 作为门槛——`openPopover()` 在窗口可见之前就完成了首次布局，
    /// 偏好值此后不再变化，若在此丢弃就会永久停留在错误的初始高度。
    /// 仅忽略与当前形态不符的（切换前残留的）上报。
    private func handlePanelContentSizeChange(_ measuredSize: CGSize, mode: PopoverMode) {
        guard measuredSize.height > 0 else { return }
        lastReportedContentHeights[mode] = ceil(measuredSize.height)

        guard mode == activeMode, let panel else { return }
        let anchorWindow = statusItem.button?.window
        let screen = anchorWindow?.screen ?? panel.screen ?? NSScreen.main
        let visibleFrame = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 1440, height: 900)
        if let anchorRect = anchorWindow?.frame {
            currentMaxPanelHeight = MenuBarPanelPlacement.maxPanelHeight(
                anchorRect: anchorRect,
                visibleFrame: visibleFrame,
                topGap: Self.topGapBelowMenuBar
            )
        }
        let clampedHeight = max(120, min(ceil(measuredSize.height), currentMaxPanelHeight))
        guard abs(panel.frame.height - clampedHeight) >= 1 else { return }

        let resized = MenuBarPanelPlacement.resizedFramePreservingTop(
            currentFrame: panel.frame,
            contentSize: CGSize(width: width(for: mode), height: clampedHeight),
            visibleFrame: visibleFrame
        )
        panel.setFrame(resized, display: true, animate: false)
        panel.contentView?.frame = NSRect(origin: .zero, size: resized.size)
        hostingController?.view.frame = NSRect(origin: .zero, size: resized.size)
        panel.contentView?.layoutSubtreeIfNeeded()
        panel.invalidateShadow()
    }

    private func repositionPanelIfVisible() {
        guard let panel, panel.isVisible, let mode = activeMode,
              let anchorWindow = statusItem.button?.window else { return }

        let anchorRect = anchorWindow.frame
        let screen = anchorWindow.screen ?? NSScreen.main
        let visibleFrame = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 1440, height: 900)
        let maxHeight = MenuBarPanelPlacement.maxPanelHeight(
            anchorRect: anchorRect,
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )
        currentMaxPanelHeight = maxHeight

        let targetFrame = MenuBarPanelPlacement.frame(
            anchorRect: anchorRect,
            contentSize: CGSize(width: width(for: mode), height: min(panel.frame.height, maxHeight)),
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )
        panel.setFrame(targetFrame, display: true, animate: false)
        panel.contentView?.frame = NSRect(origin: .zero, size: targetFrame.size)
        hostingController?.view.frame = NSRect(origin: .zero, size: targetFrame.size)
        panel.invalidateShadow()
    }

    func windowDidResignKey(_ notification: Notification) {
        guard let resigning = notification.object as? NSWindow, resigning === panel else { return }
        if NSApp.currentEvent?.window === statusItem.button?.window {
            return
        }
        closePanel(recordAutoClose: true)
    }

    private func installDismissMonitors() {
        removeDismissMonitors()

        globalClickMonitor = NSEvent.addGlobalMonitorForEvents(
            matching: [.leftMouseDown, .rightMouseDown]
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.closePanel(recordAutoClose: true)
            }
        }

        localClickMonitor = NSEvent.addLocalMonitorForEvents(
            matching: [.leftMouseDown, .rightMouseDown]
        ) { [weak self] event in
            guard let self, let panel = self.panel, panel.isVisible else { return event }
            let eventWindow = event.window
            let statusButtonWindow = self.statusItem.button?.window
            if eventWindow !== panel && eventWindow !== statusButtonWindow {
                self.closePanel(recordAutoClose: true)
            }
            return event
        }
    }

    private func removeDismissMonitors() {
        if let globalClickMonitor {
            NSEvent.removeMonitor(globalClickMonitor)
            self.globalClickMonitor = nil
        }
        if let localClickMonitor {
            NSEvent.removeMonitor(localClickMonitor)
            self.localClickMonitor = nil
        }
    }
}

// MARK: - 无边框浮动控制面板窗口

private final class MenuBarPanel: NSPanel {
    var onEscape: (() -> Void)?

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }

    override func cancelOperation(_ sender: Any?) {
        onEscape?()
    }
}

// MARK: - 面板外观壳（单一有界 Air 画布 + 26 pt continuous 圆角裁剪 + 细描边 + 完整自然高度上报）

private struct PanelContentHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        let next = nextValue()
        if next > 0 {
            value = next
        }
    }
}

private struct MenuBarPanelShell: View {
    @ObservedObject var state: AppState
    let width: CGFloat
    let maxHeight: CGFloat
    /// 每次弹出自增：作为整棵面板视图的 identity，确保 `onPreferenceChange` 在每次打开后都会重新上报真实高度
    let generation: Int
    let onContentSizeChange: (CGSize) -> Void

    var body: some View {
        MenuBarPanelShellBody(
            state: state,
            width: width,
            maxHeight: maxHeight,
            onContentSizeChange: onContentSizeChange
        )
        .id(generation)
    }
}

private struct MenuBarPanelShellBody: View {
    @ObservedObject var state: AppState
    let width: CGFloat
    let maxHeight: CGFloat
    let onContentSizeChange: (CGSize) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var measuredHeight: CGFloat = 0

    private var needsScroll: Bool {
        measuredHeight > maxHeight + 1
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let shape = RoundedRectangle(cornerRadius: DS.cardRadius, style: .continuous)

        // 保持单一 ScrollView 树结构，仅在内容未超限时禁用滚动：
        // 避免音频路由动态展开/折叠跨越 maxHeight 时整棵 PanelContent 重建导致动画中断或状态丢失
        ScrollView(showsIndicators: false) {
            measuredPanelContent
        }
        .scrollDisabled(!needsScroll)
        .softTopScrollEdge()
        .frame(width: width)
        // 始终以顶部对齐铺满窗口：即使窗口暂时比内容矮 / 高，圆角与顶边都不会漂移，溢出只会发生在底部并被裁剪
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
        .background {
            // 整个面板唯一一块 Air 画布（PanelContent 自身不再绘制背景）；有界，绝不 ignoresSafeArea
            AirBackdrop(ignoresSafeArea: false)
        }
        .clipShape(shape)
        .overlay {
            shape
                .strokeBorder(
                    LinearGradient(
                        colors: [p.rimTop, p.rimBottom],
                        startPoint: .top,
                        endPoint: .bottom
                    ),
                    lineWidth: 0.75
                )
        }
        .overlay {
            shape
                .strokeBorder(p.hairline, lineWidth: 0.5)
        }
        .onPreferenceChange(PanelContentHeightKey.self) { height in
            guard height > 0 else { return }
            measuredHeight = height
            onContentSizeChange(CGSize(width: width, height: height))
        }
    }

    /// 始终以 `.fixedSize(horizontal: false, vertical: true)` 测出完整自然高度，避免被窗口裁切导致测高失真
    private var measuredPanelContent: some View {
        PanelContent(state: state, isStandaloneWindow: false)
            .fixedSize(horizontal: false, vertical: true)
            .background {
                GeometryReader { proxy in
                    Color.clear.preference(key: PanelContentHeightKey.self, value: proxy.size.height)
                }
            }
    }
}

// MARK: - 右键 · Liquid Glass 模块浮层（268 pt，与左键主面板共用同一无边框 NSPanel）

private enum ContextPopoverMetrics {
    static let width: CGFloat = 268
    static let outerPadding: CGFloat = 10
}

/// 浮层外壳：Air 画布（有界，hug 内容）+ 26 pt continuous 圆角裁剪 + 0.5 pt rim 描边 + 完整自然高度上报
private struct ContextPopoverShell: View {
    @ObservedObject var state: AppState
    let width: CGFloat
    /// 每次弹出自增：作为整棵视图的 identity，确保 `onPreferenceChange` 在每次打开 / 切换后都会重新上报真实高度
    let generation: Int
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    var body: some View {
        ContextPopoverShellBody(
            state: state,
            width: width,
            onDismiss: onDismiss,
            onContentSizeChange: onContentSizeChange
        )
        .id(generation)
    }
}

private struct ContextPopoverShellBody: View {
    @ObservedObject var state: AppState
    let width: CGFloat
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let shape = RoundedRectangle(cornerRadius: DS.cardRadius, style: .continuous)

        ContextPopoverContent(state: state, onDismiss: onDismiss)
            // 始终以 fixedSize 测出完整自然高度（不被窗口裁切影响），且不以可见性为门槛
            .fixedSize(horizontal: false, vertical: true)
            .background {
                GeometryReader { proxy in
                    Color.clear.preference(key: PanelContentHeightKey.self, value: proxy.size.height)
                }
            }
            .frame(width: width)
            // 顶部对齐：窗口暂时比内容矮 / 高时，圆角与顶边都不漂移
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
            .background {
                AirBackdrop(showAmbientGlow: false, ignoresSafeArea: false)
            }
            .clipShape(shape)
            .overlay {
                shape.strokeBorder(
                    LinearGradient(
                        colors: [p.rimTop, p.rimBottom],
                        startPoint: .top,
                        endPoint: .bottom
                    ),
                    lineWidth: 0.5
                )
            }
            .onPreferenceChange(PanelContentHeightKey.self) { height in
                guard height > 0 else { return }
                onContentSizeChange(CGSize(width: width, height: height))
            }
    }
}

private struct ContextPopoverContent: View {
    @ObservedObject var state: AppState
    let onDismiss: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var innerCardRadius: CGFloat {
        DS.concentricRadius(outer: DS.cardRadius, inset: ContextPopoverMetrics.outerPadding)
    }

    private var hasSmartControllers: Bool {
        !state.controllers.isEmpty
    }

    private var totalModuleCount: Int {
        hasSmartControllers ? 4 : 3
    }

    private var enabledCount: Int {
        (hasSmartControllers && state.showPictureControlsInPanel ? 1 : 0)
            + (state.showAudioMixerInPanel ? 1 : 0)
            + (state.showDisplayPowerInPanel ? 1 : 0)
            + ((state.showTopologyRebuildControl && state.showTopologyRebuildInPanel) ? 1 : 0)
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let supportsTopology = state.showTopologyRebuildControl
        let showPowerHint = !state.showDisplayPowerInPanel && state.hasTrackedDisabledSystemDisplay
        let canCalibrate = state.screenCalibration.canStartCalibration

        VStack(alignment: .leading, spacing: 10) {
            // 单行安静页眉（Air 上，无 eyebrow）
            HStack(alignment: .firstTextBaseline, spacing: 6) {
                Text("面板功能")
                    .font(.system(size: 16, weight: .bold))
                    .foregroundStyle(p.ink)
                Text("\(enabledCount) / \(totalModuleCount)")
                    .font(.system(size: 13, weight: .medium).monospacedDigit())
                    .foregroundStyle(p.titanium)
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 6)
            .padding(.top, 4)

            // Level 1 · 模块卡片（16 pt 同心圆角）
            AirCard(radius: innerCardRadius, padding: 0) {
                VStack(spacing: 0) {
                    if hasSmartControllers {
                        ContextModuleRow(
                            icon: "slider.horizontal.3",
                            title: "画面与控光",
                            hint: nil,
                            hintIsEmber: false,
                            hintHelp: nil,
                            isOn: state.showPictureControlsInPanel,
                            isDisabled: false
                        ) {
                            state.showPictureControlsInPanel.toggle()
                        }
                        rowDivider(p)
                    }
                    ContextModuleRow(
                        icon: "waveform",
                        title: "音频路由",
                        hint: nil,
                        hintIsEmber: false,
                        hintHelp: nil,
                        isOn: state.showAudioMixerInPanel,
                        isDisabled: false
                    ) {
                        state.showAudioMixerInPanel.toggle()
                    }
                    rowDivider(p)
                    ContextModuleRow(
                        icon: "rectangle.on.rectangle",
                        title: "屏幕开关",
                        hint: showPowerHint ? "有屏幕由本应用关闭" : nil,
                        hintIsEmber: false,
                        hintHelp: showPowerHint ? "当前存在由本应用软关闭的屏幕，隐藏此模块不影响后台状态，退出应用时会自动恢复" : nil,
                        isOn: state.showDisplayPowerInPanel,
                        isDisabled: false
                    ) {
                        state.showDisplayPowerInPanel.toggle()
                    }
                    rowDivider(p)
                    ContextModuleRow(
                        icon: "square.3.layers.3d",
                        title: "显示拓扑",
                        hint: supportsTopology ? nil : "需 ≥ 2 台显示器",
                        hintIsEmber: false,
                        hintHelp: supportsTopology ? nil : "配置至少 2 台显示器后可用",
                        isOn: supportsTopology && state.showTopologyRebuildInPanel,
                        isDisabled: !supportsTopology
                    ) {
                        state.showTopologyRebuildInPanel.toggle()
                    }
                }
                .clipShape(RoundedRectangle(cornerRadius: innerCardRadius, style: .continuous))
            }

            // Level 2 · 悬浮胶囊快捷操作
            VStack(spacing: 8) {
                if state.peerLink.pairedPeer != nil {
                    GlassControlGroup(spacing: 8) {
                        if state.kvmCrossingActive {
                            ContextActionCapsule(
                                icon: state.kvmCursorLockedOnPeer ? "lock.open" : "lock",
                                title: state.kvmCursorLockedOnPeer ? "解锁跨屏" : "锁定当前屏"
                            ) {
                                onDismiss()
                                state.toggleKvmCursorLock()
                            }
                        } else if state.peerLink.isConnected {
                            ContextActionCapsule(
                                icon: "arrow.left.arrow.right",
                                title: "恢复跨屏"
                            ) {
                                onDismiss()
                                state.toggleKvmCrossing()
                            }
                        } else {
                            ContextActionCapsule(
                                icon: "arrow.left.arrow.right",
                                title: "等待连接",
                                isDisabled: true
                            ) {}
                        }
                    }
                }

                GlassControlGroup(spacing: 8) {
                    HStack(spacing: 8) {
                        ContextActionCapsule(
                            icon: "ruler",
                            title: "实屏标尺校准",
                            isDisabled: !canCalibrate
                        ) {
                            onDismiss()
                            state.screenCalibration.startCalibrationFromLocal()
                        }
                        ContextActionCapsule(icon: "rectangle.connected.to.line.below", title: "多机协同设置…") {
                            onDismiss()
                            if let adapter = MenuBarController.shared?.transition {
                                adapter.send(.open(.init(page: .peer)))
                            } else {
                                state.openSettings(pane: .synergy)
                            }
                        }
                    }
                }

                GlassControlGroup(spacing: 8) {
                    HStack(spacing: 8) {
                        ContextActionCapsule(icon: "arrow.clockwise", title: "刷新") {
                            onDismiss()
                            if let adapter = MenuBarController.shared?.transition {
                                adapter.send(.refresh)
                            } else {
                                state.refreshAll()
                            }
                        }
                        ContextActionCapsule(icon: "gearshape", title: "设置") {
                            onDismiss()
                            state.openSettings()
                        }
                    }
                }
            }

            ContextQuitButton {
                onDismiss()
                NSApp.terminate(nil)
            }
        }
        .padding(ContextPopoverMetrics.outerPadding)
        .frame(width: ContextPopoverMetrics.width)
    }

    private func rowDivider(_ p: DS.Palette) -> some View {
        Rectangle()
            .fill(p.hairline)
            .frame(height: 0.5)
            .padding(.leading, 52)
            .padding(.trailing, 12)
    }
}

/// 模块行：整行可点切换（不关闭浮层），悬停淡底；开关仅作视觉，点击由整行统一处理
private struct ContextModuleRow: View {
    let icon: String
    let title: String
    let hint: String?
    let hintIsEmber: Bool
    let hintHelp: String?
    let isOn: Bool
    let isDisabled: Bool
    let onToggle: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isHovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)

        HStack(spacing: 10) {
            AirIconWell(
                systemImage: icon,
                size: 30,
                iconSize: 13.5,
                weight: .semibold,
                radius: 8
            )
            .opacity(isDisabled ? 0.5 : 1.0)

            VStack(alignment: .leading, spacing: 1.5) {
                Text(title)
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(isDisabled ? p.titanium : p.ink)
                if let hint {
                    Text(hint)
                        .font(.system(size: 11, weight: .medium))
                        .foregroundStyle(hintIsEmber ? p.ember : p.titanium2)
                        .lineLimit(1)
                }
            }

            Spacer(minLength: 8)

            InkToggle(isOn: .constant(isOn), useJadeWhenOn: false, isDisabled: isDisabled)
                .allowsHitTesting(false)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 10)
        .background {
            Rectangle()
                .fill(p.tileHover.opacity(isHovering && !isDisabled ? 0.6 : 0))
        }
        .contentShape(Rectangle())
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isHovering = hovering
            }
        }
        .onTapGesture {
            guard !isDisabled else { return }
            onToggle()
        }
        .help(hintHelp ?? "")
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(title)
        .accessibilityValue(isOn ? "已开启" : "已关闭")
        .accessibilityAddTraits(.isButton)
        .accessibilityAction {
            guard !isDisabled else { return }
            onToggle()
        }
    }
}

private struct ContextCapsuleButtonStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? 0.97 : 1.0)
            .opacity(configuration.isPressed ? 0.85 : 1.0)
            .animation(.easeOut(duration: 0.1), value: configuration.isPressed)
    }
}

/// 悬浮 Liquid Glass 胶囊按钮（macOS 26+ 原生玻璃，无额外描边 / 阴影；旧系统为半透明回退）
private struct ContextActionCapsule: View {
    let icon: String
    let title: String
    var isDisabled: Bool = false
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isHovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)

        Button(action: action) {
            HStack(spacing: 5) {
                Image(systemName: icon)
                    .font(.system(size: 12.5, weight: .semibold))
                Text(title)
                    .font(.system(size: 12.5, weight: .semibold))
                    .lineLimit(1)
                    .minimumScaleFactor(0.85)
            }
            .foregroundStyle(isDisabled ? p.titanium2 : p.ink)
            .frame(maxWidth: .infinity)
            .frame(height: 36)
            .padding(.horizontal, 6)
            .background {
                // macOS 26 的交互玻璃自带悬停 / 按压光效；旧系统补一层极淡悬停提亮
                if #unavailable(macOS 26.0) {
                    Capsule().fill(p.tileHover.opacity(!isDisabled && isHovering ? 0.5 : 0))
                }
            }
            .contentShape(Capsule())
        }
        .buttonStyle(ContextCapsuleButtonStyle())
        .floatingGlassCapsuleSurface(interactive: !isDisabled)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.55 : 1.0)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isHovering = hovering
            }
        }
        .accessibilityLabel(title)
    }
}

/// 安静居中的退出按钮：静止为 titanium，悬停转 ember
private struct ContextQuitButton: View {
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isHovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)

        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: "power")
                    .font(.system(size: 11, weight: .semibold))
                Text("退出 MiDisplay")
                    .font(.system(size: 12.5, weight: .medium))
            }
            .foregroundStyle(isHovering ? p.ember : p.titanium)
            .frame(maxWidth: .infinity)
            .padding(.vertical, 2)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .onHover { hovering in
            withAnimation(.easeOut(duration: 0.12)) {
                isHovering = hovering
            }
        }
    }
}

// MARK: - P3 Theme-Driven Popover Shells (Active Only When UITransitionAdapter.isNewShellEnabled)

private struct UIP3MenuBarPanelShell: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime
    let width: CGFloat
    let maxHeight: CGFloat
    let generation: Int
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    init(
        state: AppState,
        adapter: UITransitionAdapter,
        width: CGFloat,
        maxHeight: CGFloat,
        generation: Int,
        onDismiss: @escaping () -> Void,
        onContentSizeChange: @escaping (CGSize) -> Void
    ) {
        self.state = state
        self.adapter = adapter
        self.themeRuntime = adapter.themeRuntime
        self.width = width
        self.maxHeight = maxHeight
        self.generation = generation
        self.onDismiss = onDismiss
        self.onContentSizeChange = onContentSizeChange
    }

    var body: some View {
        UIP3MenuBarPanelShellBody(
            state: state,
            adapter: adapter,
            width: width,
            maxHeight: maxHeight,
            onDismiss: onDismiss,
            onContentSizeChange: onContentSizeChange
        )
        .environment(\.uiTheme, themeRuntime.renderContext)
        .id(generation)
    }
}

private struct UIP3MenuBarPanelShellBody: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let width: CGFloat
    let maxHeight: CGFloat
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let shape = RoundedRectangle(cornerRadius: p.radiusCard, style: .continuous)

        UIP3QuickPanelView(
            state: state,
            adapter: adapter,
            isStandaloneWindow: false,
            onDismiss: onDismiss,
            maxHeight: maxHeight
        )
        .frame(width: width)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
        .background {
            UIThemeAirBackdrop()
        }
        .clipShape(shape)
        .overlay {
            shape.strokeBorder(
                LinearGradient(
                    colors: [p.rim, p.effectiveContourColor],
                    startPoint: .top,
                    endPoint: .bottom
                ),
                lineWidth: p.effectiveContourWidth
            )
        }
        .onPreferenceChange(UIP3PanelContentHeightKey.self) { height in
            guard height > 0 else { return }
            onContentSizeChange(CGSize(width: width, height: height))
        }
    }
}

private struct UIP3ContextPopoverShell: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime
    let width: CGFloat
    let generation: Int
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    init(
        state: AppState,
        adapter: UITransitionAdapter,
        width: CGFloat,
        generation: Int,
        onDismiss: @escaping () -> Void,
        onContentSizeChange: @escaping (CGSize) -> Void
    ) {
        self.state = state
        self.adapter = adapter
        self.themeRuntime = adapter.themeRuntime
        self.width = width
        self.generation = generation
        self.onDismiss = onDismiss
        self.onContentSizeChange = onContentSizeChange
    }

    var body: some View {
        UIP3ContextPopoverShellBody(
            state: state,
            adapter: adapter,
            width: width,
            onDismiss: onDismiss,
            onContentSizeChange: onContentSizeChange
        )
        .environment(\.uiTheme, themeRuntime.renderContext)
        .id(generation)
    }
}

private struct UIP3ContextPopoverShellBody: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    let width: CGFloat
    let onDismiss: () -> Void
    let onContentSizeChange: (CGSize) -> Void

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        let shape = RoundedRectangle(cornerRadius: p.radiusCard, style: .continuous)

        UIP3ContextMenuView(
            state: state,
            adapter: adapter,
            onDismiss: onDismiss
        )
        .fixedSize(horizontal: false, vertical: true)
        .background {
            GeometryReader { proxy in
                Color.clear.preference(key: UIP3PanelContentHeightKey.self, value: proxy.size.height)
            }
        }
        .frame(width: width)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
        .background {
            UIThemeAirBackdrop(showAmbientGlow: false)
        }
        .clipShape(shape)
        .overlay {
            shape.strokeBorder(
                LinearGradient(
                    colors: [p.rim, p.effectiveContourColor],
                    startPoint: .top,
                    endPoint: .bottom
                ),
                lineWidth: p.effectiveContourWidth
            )
        }
        .onPreferenceChange(UIP3PanelContentHeightKey.self) { height in
            guard height > 0 else { return }
            onContentSizeChange(CGSize(width: width, height: height))
        }
    }
}
