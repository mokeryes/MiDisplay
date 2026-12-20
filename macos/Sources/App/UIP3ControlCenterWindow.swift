import AppKit
import Combine
import SwiftUI

// MARK: - Single Reused Control Center Window Controller (Shell-05, Shell-06, Shell-07, Display Detail)

@MainActor
final class UIP3ControlCenterWindowController: NSObject, NSWindowDelegate {
    static let shared = UIP3ControlCenterWindowController()

    private var window: UIP3ControlCenterNSWindow?
    private weak var boundAdapter: UITransitionAdapter?
    private weak var boundState: AppState?
    private var appearanceCancellable: AnyCancellable?
    private var appDidBecomeActiveObserver: NSObjectProtocol?

    private override init() {
        super.init()
    }

    deinit {
        if let observer = appDidBecomeActiveObserver {
            NotificationCenter.default.removeObserver(observer)
        }
    }

    private func installAppDidBecomeActiveObserverIfNeeded() {
        guard appDidBecomeActiveObserver == nil else { return }
        appDidBecomeActiveObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didBecomeActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, self.isVisible, let state = self.boundState else { return }
                state.refreshSystemPermissions(
                    reprobeLocalNetwork: state.permissionManager.hasStartedLocalNetworkProbe
                )
                state.refreshVolumeKeyCapture()
            }
        }
    }

    private func removeAppDidBecomeActiveObserver() {
        if let observer = appDidBecomeActiveObserver {
            NotificationCenter.default.removeObserver(observer)
            appDidBecomeActiveObserver = nil
        }
    }

    var isVisible: Bool {
        window?.isVisible == true
    }

    func show(
        adapter: UITransitionAdapter,
        state: AppState,
        route: UITransition.Route,
        fromQuickPanel: Bool
    ) {
        _ = route
        _ = fromQuickPanel

        // Collapse quick panel first when transitioning into Control Center.
        MenuBarController.shared?.closePanel()

        let needsNewHost = (boundAdapter !== adapter || boundState !== state || window == nil)
        boundAdapter = adapter
        boundState = state

        if let existing = window {
            if needsNewHost {
                let root = UIP3ControlCenterRootView(state: state, adapter: adapter)
                existing.contentViewController = NSHostingController(rootView: root)
                observeThemeAppearance(adapter: adapter)
            }
            syncWindowAppearance(adapter: adapter)
            state.setSettingsVisible(true)
            installAppDidBecomeActiveObserverIfNeeded()
            existing.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }

        let root = UIP3ControlCenterRootView(state: state, adapter: adapter)
        let hostingController = NSHostingController(rootView: root)

        let win = UIP3ControlCenterNSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 920, height: 680),
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = "MiDisplay 控制中心"
        win.titleVisibility = .visible
        win.titlebarAppearsTransparent = true
        win.minSize = NSSize(width: 780, height: 640)
        win.contentViewController = hostingController
        win.delegate = self
        win.isReleasedWhenClosed = false
        win.onEscape = { [weak self] in
            self?.handleEscapeKey()
        }
        win.center()
        self.window = win

        observeThemeAppearance(adapter: adapter)
        syncWindowAppearance(adapter: adapter)
        state.setSettingsVisible(true)
        installAppDidBecomeActiveObserverIfNeeded()

        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func windowWillClose(_ notification: Notification) {
        removeAppDidBecomeActiveObserver()
        boundAdapter?.cancelActiveBrightnessDrag(reason: .cancelled)
        boundAdapter?.cancelLayoutDraft()
        boundAdapter?.cancelKvmHotkeyRecording()
        boundAdapter?.stopKvmHotkeyMonitor()
        boundAdapter?.cancelPendingPeerConfirmations()
        boundState?.setSettingsVisible(false)
        boundState?.onPanelClosed()
        boundState?.applyDockPolicy()
    }

    private func handleEscapeKey() {
        let hasActiveDraft = (boundAdapter?.brightnessFlow.dragLock != nil)
            || (boundAdapter?.layoutDraftActive == true)
        let target = UIP3Shell.EscPriorityResolver.resolve(
            isCalibrationActive: boundState?.screenCalibration.isActive == true,
            isSystemDialogOrMenuOpen: NSApp.modalWindow != nil,
            isShortcutRecording: boundAdapter?.isKvmHotkeyRecording == true,
            hasActiveDragOrConfirm: hasActiveDraft || (boundAdapter?.hasPendingPeerConfirm == true),
            isQuickPanelOrMenuOpen: MenuBarController.shared?.isPanelVisible == true,
            isControlCenterOpen: isVisible,
            platform: .macOS
        )
        switch target {
        case .calibration, .systemDialog, .controlCenter, .none:
            // Preserve macOS native Cmd+W close behavior; Esc never closes Control Center or quits the app.
            return
        case .shortcutRecorder:
            boundAdapter?.cancelKvmHotkeyRecording()
        case .activeDragOrConfirm:
            boundAdapter?.cancelActiveBrightnessDrag(reason: .cancelled)
            boundAdapter?.cancelLayoutDraft()
            boundAdapter?.cancelPendingPeerConfirmations()
        case .quickPanelOrMenu:
            MenuBarController.shared?.closePanel()
        }
    }

    private func observeThemeAppearance(adapter: UITransitionAdapter) {
        appearanceCancellable = adapter.themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self, weak adapter] _ in
                Task { @MainActor [weak self, weak adapter] in
                    guard let self, let adapter else { return }
                    self.syncWindowAppearance(adapter: adapter)
                }
            }
    }

    private func syncWindowAppearance(adapter: UITransitionAdapter) {
        guard let window else { return }
        let mode = adapter.themeRuntime.resolvedMode
        let targetName: NSAppearance.Name = (mode == .dark) ? .darkAqua : .aqua
        if window.appearance?.name != targetName {
            window.appearance = NSAppearance(named: targetName)
        }
    }
}

private final class UIP3ControlCenterNSWindow: NSWindow {
    var onEscape: (() -> Void)?

    override func cancelOperation(_ sender: Any?) {
        if let onEscape {
            onEscape()
        } else {
            super.cancelOperation(sender)
        }
    }
}

// MARK: - Root Control Center View (Injects UIP3ThemeRuntime Environment)

private struct UIP3ControlCenterRootView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    var body: some View {
        UIP3ControlCenterContentView(state: state, adapter: adapter)
            .environment(\.uiTheme, adapter.themeRuntime.renderContext)
    }
}

private struct UIP3ControlCenterContentView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var activeRoute: UITransition.Route {
        adapter.currentRoute
    }

    private var activeMeta: UIP3Shell.ControlCenterNavState.NavTargetMeta {
        UIP3Shell.ControlCenterNavState.meta(for: activeRoute.page)
    }

    private var showReturnToSource: Bool {
        adapter.navState.openedFromQuickPanel || adapter.navState.sourceReturnRoute != nil
    }

    var body: some View {
        let p = theme.palette

        ZStack {
            UIThemeAirBackdrop()

            HStack(spacing: 0) {
                sidebar(palette: p)

                Rectangle()
                    .fill(p.effectiveContourColor)
                    .frame(width: p.effectiveContourWidth)

                VStack(spacing: 0) {
                    toolbar(palette: p)

                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    ScrollView {
                        VStack(alignment: .leading, spacing: p.spaceSection) {
                            if let missingNotice = adapter.navState.missingTargetNotice {
                                UIBaseInlineNotice(
                                    kind: .recoverable,
                                    title: "原目标设备不可用",
                                    reason: missingNotice,
                                    primaryActionTitle: "刷新设备列表",
                                    onPrimaryAction: {
                                        adapter.dismissMissingTargetNotice()
                                        _ = adapter.send(.refresh)
                                    },
                                    onDismiss: {
                                        adapter.dismissMissingTargetNotice()
                                    }
                                )
                            }

                            pageBody(palette: p)
                        }
                        .padding(p.spacePage)
                        .frame(maxWidth: .infinity, alignment: .topLeading)
                    }
                    .uiThemeSoftTopScrollEdge()
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        }
        .frame(minWidth: 780, minHeight: 640)
    }

    // MARK: - Shell-05 Left Sidebar (7 Groups & 15 Directly Addressable Targets)

    private func sidebar(palette p: UIThemePaletteBridge) -> some View {
        ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                VStack(alignment: .leading, spacing: 2) {
                    Text("MiDisplay")
                        .font(p.titleFont)
                        .foregroundStyle(p.ink)
                    Text("控制中心")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                }
                .padding(.horizontal, p.spaceInline)
                .padding(.top, p.spacePage)
                .padding(.bottom, p.spaceInline)

                ForEach(UIP3Shell.ControlCenterNavState.NavGroup.allCases, id: \.self) { group in
                    let targets = UIP3Shell.ControlCenterNavState.targets(in: group)
                    VStack(alignment: .leading, spacing: 4) {
                        Text(group.title)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                            .padding(.horizontal, p.spaceInline)
                            .padding(.top, 4)

                        ForEach(targets, id: \.page) { target in
                            sidebarItem(target: target, palette: p)
                        }
                    }
                }
            }
            .padding(.horizontal, p.spaceRow)
            .padding(.bottom, p.spacePage)
        }
        .frame(width: 224)
        .background(
            (p.reduceTransparency || p.isHighContrast || p.isEmergencyFallback || p.isHybridNeumorphism)
                ? p.surface
                : p.surface.opacity(p.isDark ? 0.52 : 0.62)
        )
    }

    private func sidebarItem(
        target: UIP3Shell.ControlCenterNavState.NavTargetMeta,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let isSelected = (activeRoute.page == target.page)
        let isMigrated = adapter.isPageMigratedInP3(target.page)

        return Button {
            _ = adapter.navigate(
                to: UITransition.Route(page: target.page),
                fromQuickPanel: false
            )
        } label: {
            HStack(spacing: p.spaceInline) {
                Image(systemName: target.symbolName)
                    .font(.system(size: 13, weight: isSelected ? .semibold : .medium))
                    .foregroundStyle(isSelected ? p.onSelected : p.ink)
                    .frame(width: 18)

                Text(target.title)
                    .font(p.snapshot.common.typeBody.swiftUIFont(
                        sizeOverride: 13,
                        weightOverride: isSelected ? .semibold : .medium
                    ))
                    .foregroundStyle(isSelected ? p.onSelected : p.ink)
                    .lineLimit(1)

                Spacer(minLength: 4)

                if !isMigrated {
                    Image(systemName: "arrow.up.forward.square")
                        .font(.system(size: 10.5, weight: .medium))
                        .foregroundStyle(isSelected ? p.onSelected.opacity(0.8) : p.muted)
                        .accessibilityHidden(true)
                }
            }
            .padding(.horizontal, p.spaceRow)
            .padding(.vertical, 7)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background {
                RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous)
                    .fill(isSelected ? p.selected : Color.clear)
            }
            .contentShape(RoundedRectangle(cornerRadius: p.radiusWell + 2, style: .continuous))
        }
        .buttonStyle(.plain)
        .accessibilityLabel(target.title)
        .accessibilityValue(isSelected ? "当前页面" : (isMigrated ? "控制中心页面" : "经典设置窗口页面"))
        .accessibilityAddTraits(isSelected ? [.isButton, .isSelected] : .isButton)
    }

    // MARK: - Shell-05 Top Navigation Toolbar

    private func toolbar(palette p: UIThemePaletteBridge) -> some View {
        HStack(spacing: p.spaceInline) {
            HStack(spacing: 6) {
                UIBaseActionButton(
                    title: "后退",
                    systemImage: "chevron.left",
                    variant: .standard,
                    isDisabled: !adapter.canGoBack,
                    usesFloatingMaterial: true,
                    compact: true,
                    accessibilityHintText: "返回上一页面"
                ) {
                    _ = adapter.send(.back)
                }

                UIBaseActionButton(
                    title: "前进",
                    systemImage: "chevron.right",
                    variant: .standard,
                    isDisabled: !adapter.canGoForward,
                    usesFloatingMaterial: true,
                    compact: true,
                    accessibilityHintText: "前进到下一页面"
                ) {
                    _ = adapter.send(.forward)
                }
            }

            if showReturnToSource {
                UIBaseActionButton(
                    title: adapter.navState.openedFromQuickPanel ? "返回快捷面板" : "返回来源",
                    systemImage: "arrow.uturn.backward",
                    variant: .outlined,
                    compact: true,
                    accessibilityHintText: "返回进入当前页面之前的入口"
                ) {
                    adapter.returnToSource()
                }
            }

            VStack(alignment: .leading, spacing: 1) {
                Text(activeMeta.title)
                    .font(p.sectionFont)
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                Text(activeMeta.group.title)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .lineLimit(1)
            }
            .padding(.leading, p.spaceInline)

            Spacer(minLength: p.spaceInline)

            UIBaseActionButton(
                title: "刷新",
                systemImage: "arrow.clockwise",
                variant: .standard,
                usesFloatingMaterial: true,
                compact: true,
                accessibilityHintText: "刷新显示器与协同状态"
            ) {
                _ = adapter.send(.refresh)
            }
        }
        .padding(.horizontal, p.spacePage)
        .padding(.top, p.spacePage)
        .padding(.bottom, p.spaceRow)
    }

    // MARK: - Page Router

    @ViewBuilder
    private func pageBody(palette p: UIThemePaletteBridge) -> some View {
        switch activeRoute.page {
        case .home:
            UIP3DesktopOverviewPage(state: state, adapter: adapter)
        case .display where adapter.isDisplayDetailEnabled:
            UIP4DisplayControlPage(state: state, adapter: adapter, routeObjectId: activeRoute.object)
        case .layout where adapter.isLayoutPageEnabled:
            UIP4LayoutCalibrationPage(state: state, adapter: adapter, routeObjectId: activeRoute.object)
        case .peer where adapter.isPeerPageEnabled:
            UIP4PeerPage(state: state, adapter: adapter)
        case .kvm where adapter.isKvmPageEnabled:
            UIP4KvmPage(state: state, adapter: adapter)
        case .clip where adapter.isClipFilesEnabled:
            UIP4ClipboardPage(state: state, adapter: adapter)
        case .files where adapter.isClipFilesEnabled:
            UIP4FilesPage(state: state, adapter: adapter)
        case .audio where adapter.isAudioPagesEnabled:
            UIP4AudioRoutingPage(state: state, adapter: adapter)
        case .io where adapter.isAudioPagesEnabled:
            UIP4AudioIOPage(state: state, adapter: adapter)
        case .startup where adapter.isSystemSettingsEnabled:
            UIP4StartupSettingsPage(state: state, adapter: adapter)
        case .keys where adapter.isSystemSettingsEnabled:
            UIP4KeysSettingsPage(state: state, adapter: adapter)
        case .permissions where adapter.isSystemSettingsEnabled:
            UIP4PermissionsSettingsPage(state: state, adapter: adapter)
        case .updates where adapter.isSystemSettingsEnabled:
            UIP4UpdatesSettingsPage(state: state, adapter: adapter)
        case .logs where adapter.isSystemSettingsEnabled:
            UIP4LogsDiagnosticsPage(state: state, adapter: adapter)
        case .theme:
            UIP3ThemeCenterSkeletonPage(state: state, adapter: adapter)
        default:
            unmigratedBridgeView(meta: activeMeta, palette: p)
        }
    }

    private func unmigratedBridgeView(
        meta: UIP3Shell.ControlCenterNavState.NavTargetMeta,
        palette p: UIThemePaletteBridge
    ) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            UIBaseGroup(
                title: meta.title,
                subtitle: "当前功能仍在经典设置窗口中承载"
            ) {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "已在经典设置窗口打开「\(meta.title)」",
                    reason: "该分组将在后续迁移批次接入新版控制中心，您可点击下方按钮重新聚焦经典设置窗口或返回桌面概览。",
                    primaryActionTitle: "打开经典设置窗口",
                    onPrimaryAction: {
                        _ = adapter.navigate(to: UITransition.Route(page: meta.page), fromQuickPanel: false)
                    },
                    secondaryActionTitle: "返回桌面概览",
                    onSecondaryAction: {
                        _ = adapter.navigate(to: UITransition.Route(page: .home), fromQuickPanel: false)
                    }
                )
            }

            // L09: Peer / Synergy direct jump into .layout preserving Return-to-Source
            if (meta.page == .peer || meta.page == .kvm) && adapter.isLayoutPageEnabled {
                UIBaseGroup(
                    title: "跨设备屏幕排列与实屏校准",
                    subtitle: "进入新版「排列与校准」后可一键返回当前多机协同入口"
                ) {
                    UIBaseSettingsRow(
                        title: "打开排列与校准",
                        summary: "调整跨设备物理毫米比例画布、物理尺寸与实屏标尺校准",
                        systemImage: "rectangle.on.rectangle.angled",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigateToLayoutFromSource(activeRoute)
                        }
                    )
                }
            }
        }
    }
}

// MARK: - Shell-06 Desktop Overview (Strictly Read-Only Navigation Summary)

private struct UIP3DesktopOverviewPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var projection: UIP3Shell.DesktopOverviewProjection {
        let peerName = state.peerLink.pairedPeer?.peerHostName
        let peerSummary: String = {
            if adapter.summary.connected {
                return peerName.map { "已连接 · \($0)" } ?? "已连接"
            }
            return peerName.map { "未连接 · \($0)" } ?? "未配对设备"
        }()
        return UIP3Shell.DesktopOverviewProjection(
            summary: adapter.summary,
            peerSummary: peerSummary
        )
    }

    var body: some View {
        let p = theme.palette
        let overview = projection

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Read-only KPI Readout Strip (ZERO sliders or write buttons)
            HStack(spacing: p.spaceRow) {
                UIBaseStatusReadout(
                    title: "屏幕状态",
                    valueText: overview.activeLayoutSummary,
                    status: overview.screens.contains(where: \.online) ? .positive : .unknown,
                    reason: "点击下方卡片进入显示器详情",
                    prominentNumber: false
                )

                UIBaseStatusReadout(
                    title: "多机协同",
                    valueText: overview.peerConnected ? "在线" : "离线",
                    status: overview.peerConnected ? .positive : .normal,
                    reason: overview.peerSummary,
                    prominentNumber: false
                )

                UIBaseStatusReadout(
                    title: "音频与传输",
                    valueText: "\(overview.audioOutputCount)",
                    unit: "路输出",
                    status: overview.audioOutputCount > 0 ? .normal : .unknown,
                    reason: "活跃传输 \(overview.activeTransferCount) 项",
                    prominentNumber: true
                )
            }

            // Layout-01 Read-Only Physical-mm Overview Canvas (strictly isReadOnly: true)
            UIP4LayoutCanvasCard(
                state: state,
                adapter: adapter,
                isReadOnly: true,
                onOpenLayoutPage: {
                    _ = adapter.navigate(to: overview.route(for: .openLayout), fromQuickPanel: false)
                }
            )

            // Screens Read-Only Navigation Cards
            UIBaseGroup(
                title: "显示器概览",
                subtitle: "只读总览 · 点按任意屏幕进入亮度控制与详情",
                isEmpty: overview.screens.isEmpty,
                emptyMessage: "当前未检测到已配置或在线的显示器，请刷新或前往排列与校准。"
            ) {
                VStack(spacing: p.spaceInline) {
                    ForEach(overview.screens, id: \.id) { card in
                        overviewScreenCard(card: card, overview: overview, palette: p)
                    }
                }
            }

            // Synergy / Layout / Audio / Files Read-Only Navigation Entries
            UIBaseGroup(
                title: "协同与系统入口",
                subtitle: "点按跳转至对应功能分区（不触发设备写入）"
            ) {
                VStack(spacing: p.spaceInline) {
                    UIBaseSettingsRow(
                        title: "排列与校准",
                        summary: overview.activeLayoutSummary,
                        systemImage: "rectangle.on.rectangle.angled",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(to: overview.route(for: .openLayout), fromQuickPanel: false)
                        }
                    )

                    UIBaseSettingsRow(
                        title: "设备与连接",
                        summary: overview.peerSummary,
                        systemImage: "rectangle.connected.to.line.below",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(to: overview.route(for: .openPeer), fromQuickPanel: false)
                        }
                    )

                    UIBaseSettingsRow(
                        title: "音频路由",
                        summary: "检测到 \(overview.audioOutputCount) 路可用音频输出",
                        systemImage: "waveform",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(to: overview.route(for: .openAudio), fromQuickPanel: false)
                        }
                    )

                    UIBaseSettingsRow(
                        title: "文件传输",
                        summary: overview.activeTransferCount > 0
                            ? "当前有 \(overview.activeTransferCount) 项传输任务"
                            : "当前无进行中的文件传输",
                        systemImage: "arrow.up.arrow.down.circle",
                        isNavigable: true,
                        onOpen: {
                            _ = adapter.navigate(to: overview.route(for: .openFiles), fromQuickPanel: false)
                        }
                    )
                }
            }
        }
    }

    private func overviewScreenCard(
        card: UIP3Shell.DesktopOverviewProjection.ScreenCard,
        overview: UIP3Shell.DesktopOverviewProjection,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let brightnessSummary: String = {
            if !card.online { return "离线" }
            if card.sleeping { return "休眠中 · 0%" }
            switch card.reading {
            case .value(let v): return "亮度 \(Int(v.rounded()))%"
            case .unknown: return "亮度 --（未知）"
            case .unsupported: return "不支持亮度读数"
            }
        }()

        let progressPhase: UIBaseProgressIndicator.Phase? = {
            guard card.online, !card.sleeping else { return nil }
            if case .value(let v) = card.reading {
                return .determinate(min(max(v / 100.0, 0), 1))
            }
            return nil
        }()

        return VStack(alignment: .leading, spacing: p.spaceInline) {
            UIBaseSettingsRow(
                title: card.name,
                summary: "\(brightnessSummary) · \(adapter.screenTransportLabel(for: card.id))",
                systemImage: card.isBuiltin ? "laptopcomputer" : "display",
                isNavigable: true,
                onOpen: {
                    _ = adapter.navigate(
                        to: overview.route(for: .openDisplay(card.id)),
                        fromQuickPanel: false
                    )
                }
            )

            if let phase = progressPhase {
                UIBaseProgressIndicator(
                    title: "当前背光读数（只读）",
                    phase: phase
                )
                .padding(.horizontal, p.spaceRow)
                .padding(.bottom, 4)
            }
        }
    }
}

// MARK: - Shell-07 Appearance & Theme Center Skeleton (E07 Shared Toggles + Read-Only Theme Skeleton)

private struct UIP3ThemeCenterSkeletonPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter

    @Environment(\.uiTheme) private var theme

    private var modulePrefs: UIP3Shell.ModuleVisibilityPrefs {
        UIP3Shell.ModuleVisibilityPrefs(
            pictureControls: state.showPictureControlsInPanel,
            audioMixer: state.showAudioMixerInPanel,
            displayPower: state.showDisplayPowerInPanel,
            topologyRebuild: state.showTopologyRebuildInPanel
        )
    }

    private var skeleton: UIP3Shell.ThemeCenterSkeletonState {
        adapter.themeRuntime.skeletonState(moduleVisibility: modulePrefs)
    }

    private var resolvedModeLabel: String {
        skeleton.resolvedMode == .dark ? "深色模式" : "浅色模式"
    }

    private var appearanceSettingLabel: String {
        switch skeleton.activeAppearance {
        case .system: return "跟随系统"
        case .light: return "固定浅色"
        case .dark: return "固定深色"
        }
    }

    var body: some View {
        let p = theme.palette
        let hasSmart = !state.controllers.isEmpty
        let supportsTopology = state.showTopologyRebuildControl

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Top Section: E07 Shared Panel Module Visibility Preferences (1:1 with Shell-04)
            UIBaseGroup(
                title: "面板模块显隐",
                subtitle: "与菜单栏右键菜单共用同一份持久化偏好，隐藏模块不会停止后台服务"
            ) {
                VStack(spacing: p.spaceInline) {
                    if hasSmart {
                        UIBaseSettingsRow(
                            title: "画面与控光",
                            summary: "在快捷面板中展示智能屏画面模式与局域控光",
                            systemImage: "slider.horizontal.3"
                        ) {
                            UIBaseToggle(
                                value: state.showPictureControlsInPanel,
                                label: "画面与控光"
                            ) { next in
                                state.showPictureControlsInPanel = next
                            }
                        }
                    }

                    UIBaseSettingsRow(
                        title: "音频路由",
                        summary: "在快捷面板中展示多设备音频混音与输出路由",
                        systemImage: "waveform"
                    ) {
                        UIBaseToggle(
                            value: state.showAudioMixerInPanel,
                            label: "音频路由"
                        ) { next in
                            state.showAudioMixerInPanel = next
                        }
                    }

                    UIBaseSettingsRow(
                        title: "屏幕开关",
                        summary: state.hasTrackedDisabledSystemDisplay
                            ? "当前存在由本应用软关闭的屏幕，退出应用时将自动恢复"
                            : "在快捷面板中展示本机与外接屏独立开关",
                        systemImage: "rectangle.on.rectangle"
                    ) {
                        UIBaseToggle(
                            value: state.showDisplayPowerInPanel,
                            label: "屏幕开关"
                        ) { next in
                            state.showDisplayPowerInPanel = next
                        }
                    }

                    UIBaseSettingsRow(
                        title: "显示拓扑",
                        summary: supportsTopology ? "在快捷面板中展示多屏拓扑重建入口" : "配置至少 2 台显示器后可用",
                        systemImage: "square.3.layers.3d"
                    ) {
                        UIBaseToggle(
                            value: supportsTopology && state.showTopologyRebuildInPanel,
                            label: "显示拓扑",
                            isDisabled: !supportsTopology
                        ) { next in
                            state.showTopologyRebuildInPanel = next
                        }
                    }
                }
            }

            // Bottom Section: Read-Only Theme Appearance Skeleton
            UIBaseGroup(
                title: "主题外观（只读骨架）",
                subtitle: "当前渲染由运行时主题协调器驱动，不在启动时写入持久化配置"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "当前主题",
                            valueText: adapter.themeRuntime.activeThemeDisplayName,
                            status: .positive,
                            reason: "标识：\(skeleton.activeThemeId)",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "外观模式",
                            valueText: resolvedModeLabel,
                            status: .normal,
                            reason: "策略：\(appearanceSettingLabel)",
                            prominentNumber: false
                        )
                    }

                    if skeleton.isPreviewOverrideActive {
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "预览覆写生效中（仅内存）",
                            reason: "已通过环境变量临时覆写主题或外观，本次会话不会修改本地持久化主题记录。"
                        )
                    }

                    VStack(spacing: p.spaceInline) {
                        ForEach(skeleton.availableThemes, id: \.id) { card in
                            let isCurrent = (card.id == skeleton.activeThemeId)
                            UIBaseSettingsRow(
                                title: card.displayName,
                                summary: "\(card.subtitle) · ID: \(card.id)",
                                systemImage: card.id == UITheme.BuiltinThemes.hybridNeumorphismID
                                    ? "square.on.square"
                                    : "sparkles.rectangle.stack"
                            ) {
                                UIBaseActionButton(
                                    title: isCurrent ? "当前生效" : "待 P5 开放",
                                    systemImage: isCurrent ? "checkmark.circle" : "lock",
                                    variant: isCurrent ? .prominent : .outlined,
                                    isDisabled: true,
                                    compact: true
                                ) {}
                            }
                        }
                    }

                    UIBaseInlineNotice(
                        kind: .empty,
                        title: "在线主题切换将在 P5 阶段开放",
                        reason: "当前阶段仅展示主题中心骨架与只读状态；开发者可通过启动环境变量临时预览双主题。"
                    )
                }
            }
        }
    }
}
