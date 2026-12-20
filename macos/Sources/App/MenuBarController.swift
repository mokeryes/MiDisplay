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
    let transition: UITransitionAdapter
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
    /// 每次弹出自增，作为 `UIP3MenuBarPanelShell` 的 identity，保证每次打开都会重新上报真实高度
    private var panelGeneration = 0

    private static let panelWidth: CGFloat = UIP3QuickPanelView.popupWidth
    private static let contextWidth: CGFloat = 268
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
        let policy = UITransition.Policy(applicationEnvironment: ProcessInfo.processInfo.environment)
        transition = UITransitionAdapter(state: state, policy: policy)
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

        let adapter = transition
        themePanelCancellable = adapter.themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.syncVisiblePanelTheme()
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
        let adapter = transition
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
        transition.cancelActiveBrightnessDrag(reason: .cancelled)
        transition.onQuickPanelDismissed()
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

        let adapter = transition
        adapter.cancelActiveBrightnessDrag(reason: .cancelled)
        if mode == .main {
            adapter.onQuickPanelOpened()
        }
        let targetAppearance: NSAppearance.Name = (adapter.themeRuntime.resolvedMode == .dark) ? .darkAqua : .aqua
        if panel.appearance?.name != targetAppearance {
            panel.appearance = NSAppearance(named: targetAppearance)
        }
        panel.contentView?.layer?.cornerRadius = adapter.themeRuntime.renderContext.palette.radiusCard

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
        let adapter = transition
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
            let adapter = self.transition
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
        let adapter = transition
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

// MARK: - Theme-driven popover shells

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
