import AppKit
import Combine
import SwiftUI

/// 原生菜单栏控制器：
/// - 左键点击：紧贴顶栏弹出无边框圆角控制面板（解决 SwiftUI MenuBarExtra 顶部留白漂移问题）；
/// - 右键 / Control+左键点击：弹出原生 NSMenu，用于快捷开关面板模块（画面与控光 / 屏幕开关 / 显示拓扑）及常用操作。
@MainActor
final class MenuBarController: NSObject, NSMenuDelegate, NSWindowDelegate {
    static weak var shared: MenuBarController?

    private let state: AppState
    private let statusItem: NSStatusItem
    private var panel: MenuBarPanel?
    private var hostingController: NSHostingController<MenuBarPanelShell>?
    private var stateCancellable: AnyCancellable?
    private var globalClickMonitor: Any?
    private var localClickMonitor: Any?
    private var screenParamsObserver: NSObjectProtocol?
    private var lastRenderedIconKey: IconRenderKey?
    private var currentMaxPanelHeight: CGFloat = 760
    private var lastAutoClosedUptime: TimeInterval = 0
    /// 最近一次由真实（已挂载）SwiftUI 布局上报的内容自然高度；仅用于离屏测量不可信时的兜底
    private var lastReportedContentHeight: CGFloat?
    /// 每次弹出自增，作为 `MenuBarPanelShell` 的 identity，保证每次打开都会重新上报真实高度
    private var panelGeneration = 0

    private static let panelWidth: CGFloat = PanelContent.popupWidth
    private static let topGapBelowMenuBar: CGFloat = 4

    private struct IconRenderKey: Equatable {
        let state: MenuBarVisualState
        let isPortrait: Bool
    }

    init(state: AppState) {
        self.state = state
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
        if let screenParamsObserver {
            NotificationCenter.default.removeObserver(screenParamsObserver)
        }
    }

    var isPanelVisible: Bool {
        panel?.isVisible == true
    }

    func closePanel(recordAutoClose: Bool = false) {
        guard let panel, panel.isVisible else { return }
        if recordAutoClose {
            lastAutoClosedUptime = ProcessInfo.processInfo.systemUptime
        }
        panel.orderOut(nil)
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
        let key = IconRenderKey(
            state: state.menuBarVisualState,
            isPortrait: state.selectedMonitorIsPortrait
        )
        guard force || key != lastRenderedIconKey else { return }
        lastRenderedIconKey = key
        statusItem.button?.image = MenuBarIcon.image(
            for: key.state,
            isPortrait: key.isPortrait
        )
    }

    @objc private func handleStatusItemClick(_ sender: Any?) {
        guard let event = NSApp.currentEvent else {
            togglePanel()
            return
        }

        let isRightClick = event.type == .rightMouseDown
            || event.type == .rightMouseUp
            || event.modifierFlags.contains(.control)

        if isRightClick {
            closePanel()
            showContextMenu()
        } else {
            togglePanel()
        }
    }

    // MARK: - 左键：贴顶控制面板

    private func togglePanel() {
        if isPanelVisible {
            closePanel()
            return
        }
        // 防止点击状态栏图标关闭面板时，resignKey/全局监听先一步关窗导致再次瞬间弹开
        if ProcessInfo.processInfo.systemUptime - lastAutoClosedUptime < 0.18 {
            return
        }
        openPanel()
    }

    private func openPanel() {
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

        let panel = ensurePanel(maxHeight: maxHeight)
        guard let hostingController else { return }

        // 内容为静态（非 Lazy）布局，离屏测量即可得到确定性高度；
        // 若测量异常偏小（未布局的离屏视图），回退到历史真实高度或安全兜底值，绝不以 ~160 pt 切片打开
        let measured = measurePanelContentHeight()
        let contentHeight = MenuBarPanelPlacement.resolvedContentHeight(
            measured: measured,
            cached: lastReportedContentHeight,
            maxHeight: maxHeight
        )
        let contentSize = CGSize(width: Self.panelWidth, height: contentHeight)

        panelGeneration += 1
        hostingController.rootView = makePanelShell(maxHeight: maxHeight)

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
    }

    /// 以独立挂载的 NSHostingView 测量 `PanelContent` 在固定面板宽度下的完整自然高度。
    /// PanelContent 自身不再包含 AirBackdrop / LazyVGrid，因此不会被 ignoresSafeArea 或惰性布局拉偏。
    private func measurePanelContentHeight() -> CGFloat {
        let measureController = NSHostingController(
            rootView: PanelContent(state: state, isStandaloneWindow: false)
                .fixedSize(horizontal: false, vertical: true)
        )
        let measureView = measureController.view
        measureView.frame = NSRect(x: 0, y: 0, width: Self.panelWidth, height: 10)
        measureView.layoutSubtreeIfNeeded()
        let fitting = measureView.fittingSize.height
        let ideal = measureController.sizeThatFits(
            in: CGSize(width: Self.panelWidth, height: CGFloat.greatestFiniteMagnitude)
        ).height
        return max(fitting, ideal)
    }

    private func ensurePanel(maxHeight: CGFloat) -> MenuBarPanel {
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
            self?.closePanel()
        }

        let controller = NSHostingController(rootView: makePanelShell(maxHeight: maxHeight))
        controller.sizingOptions = []
        controller.view.translatesAutoresizingMaskIntoConstraints = true
        controller.view.autoresizingMask = [.width, .height]
        controller.view.wantsLayer = true
        controller.view.layer?.backgroundColor = NSColor.clear.cgColor

        // contentView 自身持有 26 pt continuous 圆角遮罩：窗口四角（含顶部）始终是圆角，
        // 与 MenuBarPanelShell 的外轮廓裁剪 + 细描边完全一致，不会出现方角或溢出窗口边界的内容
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

    private func makePanelShell(maxHeight: CGFloat) -> MenuBarPanelShell {
        MenuBarPanelShell(
            state: state,
            width: Self.panelWidth,
            maxHeight: maxHeight,
            generation: panelGeneration
        ) { [weak self] newSize in
            self?.handlePanelContentSizeChange(newSize)
        }
    }

    /// 真实布局上报的内容高度。
    /// 注意：绝不以 `panel.isVisible` 作为门槛——`openPanel()` 在窗口可见之前就完成了首次布局，
    /// 偏好值此后不再变化，若在此丢弃就会永久停留在错误的初始高度。
    private func handlePanelContentSizeChange(_ measuredSize: CGSize) {
        guard measuredSize.height > 0 else { return }
        lastReportedContentHeight = ceil(measuredSize.height)

        guard let panel else { return }
        let clampedHeight = max(120, min(ceil(measuredSize.height), currentMaxPanelHeight))
        guard abs(panel.frame.height - clampedHeight) >= 1 else { return }

        let screen = statusItem.button?.window?.screen ?? panel.screen ?? NSScreen.main
        let visibleFrame = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 1440, height: 900)
        let resized = MenuBarPanelPlacement.resizedFramePreservingTop(
            currentFrame: panel.frame,
            contentSize: CGSize(width: Self.panelWidth, height: clampedHeight),
            visibleFrame: visibleFrame
        )
        panel.setFrame(resized, display: true, animate: false)
        panel.contentView?.frame = NSRect(origin: .zero, size: resized.size)
        hostingController?.view.frame = NSRect(origin: .zero, size: resized.size)
        panel.invalidateShadow()
    }

    private func repositionPanelIfVisible() {
        guard let panel, panel.isVisible,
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
            contentSize: CGSize(width: Self.panelWidth, height: min(panel.frame.height, maxHeight)),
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

    // MARK: - 右键：面板功能模块开关菜单

    private func showContextMenu() {
        guard let button = statusItem.button else { return }

        let menu = NSMenu(title: "MiDisplay")
        menu.delegate = self
        menu.autoenablesItems = false

        if #available(macOS 14.0, *) {
            menu.addItem(.sectionHeader(title: "面板功能开关"))
        } else {
            let header = NSMenuItem(title: "面板功能开关", action: nil, keyEquivalent: "")
            header.isEnabled = false
            menu.addItem(header)
        }

        let pictureItem = NSMenuItem(
            title: "画面与控光",
            action: #selector(togglePictureControls(_:)),
            keyEquivalent: ""
        )
        pictureItem.target = self
        pictureItem.state = state.showPictureControlsInPanel ? .on : .off
        menu.addItem(pictureItem)

        let displayPowerItem = NSMenuItem(
            title: "屏幕开关",
            action: #selector(toggleDisplayPower(_:)),
            keyEquivalent: ""
        )
        displayPowerItem.target = self
        displayPowerItem.state = state.showDisplayPowerInPanel ? .on : .off
        if !state.showDisplayPowerInPanel && state.hasDisabledSystemDisplay {
            displayPowerItem.toolTip = "当前存在已关闭的屏幕，恢复全部屏幕后将自动隐藏"
        }
        menu.addItem(displayPowerItem)

        let topologyItem = NSMenuItem(
            title: "显示拓扑",
            action: #selector(toggleTopologyRebuild(_:)),
            keyEquivalent: ""
        )
        topologyItem.target = self
        let supportsTopology = state.showTopologyRebuildControl
        topologyItem.isEnabled = supportsTopology
        topologyItem.state = (supportsTopology && state.showTopologyRebuildInPanel) ? .on : .off
        if !supportsTopology {
            topologyItem.toolTip = "配置至少 2 台显示器后可用"
            if #available(macOS 14.4, *) {
                topologyItem.subtitle = "需配置 ≥2 台显示器"
            }
        }
        menu.addItem(topologyItem)

        menu.addItem(.separator())

        let refreshItem = NSMenuItem(
            title: "刷新状态",
            action: #selector(refreshAllAction(_:)),
            keyEquivalent: ""
        )
        refreshItem.target = self
        menu.addItem(refreshItem)

        let settingsItem = NSMenuItem(
            title: "设置…",
            action: #selector(openSettingsAction(_:)),
            keyEquivalent: ""
        )
        settingsItem.target = self
        menu.addItem(settingsItem)

        menu.addItem(.separator())

        let quitItem = NSMenuItem(
            title: "退出 MiDisplay",
            action: #selector(quitAction(_:)),
            keyEquivalent: ""
        )
        quitItem.target = self
        menu.addItem(quitItem)

        statusItem.menu = menu
        button.performClick(nil)
    }

    func menuDidClose(_ menu: NSMenu) {
        statusItem.menu = nil
    }

    @objc private func togglePictureControls(_ sender: Any?) {
        state.showPictureControlsInPanel.toggle()
    }

    @objc private func toggleDisplayPower(_ sender: Any?) {
        state.showDisplayPowerInPanel.toggle()
    }

    @objc private func toggleTopologyRebuild(_ sender: Any?) {
        state.showTopologyRebuildInPanel.toggle()
    }

    @objc private func refreshAllAction(_ sender: Any?) {
        state.refreshAll()
    }

    @objc private func openSettingsAction(_ sender: Any?) {
        state.openSettings()
    }

    @objc private func quitAction(_ sender: Any?) {
        NSApp.terminate(nil)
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

        Group {
            if needsScroll {
                // 内容超过屏幕可用高度：面板封顶，内部滚动；内容滚过顶部时柔和淡出
                ScrollView(showsIndicators: false) {
                    measuredPanelContent
                }
                .softTopScrollEdge()
            } else {
                measuredPanelContent
            }
        }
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
