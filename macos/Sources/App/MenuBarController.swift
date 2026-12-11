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

    private static let panelWidth: CGFloat = 376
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
        let maxHeight = max(240, floor((anchorRect.minY - Self.topGapBelowMenuBar) - (visibleFrame.minY + 8)))
        currentMaxPanelHeight = maxHeight

        let panel = ensurePanel(maxHeight: maxHeight)
        guard let hostingController else { return }

        // 用独立测量容器 + fixedSize 精确计算当前真实内容高度，不受旧窗口尺寸或滚动状态影响
        let measureController = NSHostingController(
            rootView: PanelContent(state: state, isStandaloneWindow: false)
                .fixedSize(horizontal: false, vertical: true)
        )
        let measured = measureController.sizeThatFits(
            in: CGSize(width: Self.panelWidth, height: CGFloat.greatestFiniteMagnitude)
        )
        let contentHeight = max(120, min(ceil(measured.height), maxHeight))
        let contentSize = CGSize(width: Self.panelWidth, height: contentHeight)

        hostingController.rootView = makePanelShell(maxHeight: maxHeight)

        let targetFrame = MenuBarPanelPlacement.frame(
            anchorRect: anchorRect,
            contentSize: contentSize,
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )

        panel.setFrame(targetFrame, display: true)
        hostingController.view.frame = NSRect(origin: .zero, size: targetFrame.size)
        panel.invalidateShadow()
        panel.makeKeyAndOrderFront(nil)
        button.highlight(true)
        installDismissMonitors()
    }

    private func ensurePanel(maxHeight: CGFloat) -> MenuBarPanel {
        if let panel {
            return panel
        }

        let newPanel = MenuBarPanel(
            contentRect: NSRect(x: 0, y: 0, width: Self.panelWidth, height: 520),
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
        newPanel.contentView = controller.view

        self.hostingController = controller
        self.panel = newPanel
        return newPanel
    }

    private func makePanelShell(maxHeight: CGFloat) -> MenuBarPanelShell {
        MenuBarPanelShell(
            state: state,
            width: Self.panelWidth,
            maxHeight: maxHeight
        ) { [weak self] newSize in
            self?.handlePanelContentSizeChange(newSize)
        }
    }

    private func handlePanelContentSizeChange(_ measuredSize: CGSize) {
        guard let panel, panel.isVisible else { return }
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
        hostingController?.view.frame = NSRect(origin: .zero, size: resized.size)
        panel.invalidateShadow()
    }

    private func repositionPanelIfVisible() {
        guard let panel, panel.isVisible,
              let anchorWindow = statusItem.button?.window else { return }

        let anchorRect = anchorWindow.frame
        let screen = anchorWindow.screen ?? NSScreen.main
        let visibleFrame = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 1440, height: 900)
        let maxHeight = max(240, floor((anchorRect.minY - Self.topGapBelowMenuBar) - (visibleFrame.minY + 8)))
        currentMaxPanelHeight = maxHeight

        let targetFrame = MenuBarPanelPlacement.frame(
            anchorRect: anchorRect,
            contentSize: CGSize(width: Self.panelWidth, height: min(panel.frame.height, maxHeight)),
            visibleFrame: visibleFrame,
            topGap: Self.topGapBelowMenuBar
        )
        panel.setFrame(targetFrame, display: true, animate: false)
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

// MARK: - 面板外观壳（圆角裁剪 + 细边框 + 完整自然高度上报）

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
    let onContentSizeChange: (CGSize) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @State private var measuredHeight: CGFloat = 0

    private var needsScroll: Bool {
        measuredHeight > maxHeight + 1
    }

    var body: some View {
        let shape = RoundedRectangle(cornerRadius: 16, style: .continuous)

        Group {
            if needsScroll {
                ScrollView(showsIndicators: false) {
                    measuredPanelContent
                }
                .frame(width: width, height: maxHeight, alignment: .top)
            } else {
                measuredPanelContent
                    .frame(width: width, alignment: .top)
            }
        }
        .background {
            AirBackdrop()
        }
        .clipShape(shape)
        .overlay {
            shape
                .strokeBorder(
                    colorScheme == .dark ? Color.white.opacity(0.14) : Color.black.opacity(0.08),
                    lineWidth: 0.75
                )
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
