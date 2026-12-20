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
        boundAdapter?.themeRuntime.closePreview()
        boundAdapter?.cancelActiveBrightnessDrag(reason: .cancelled)
        boundAdapter?.cancelLayoutDraft()
        boundAdapter?.cancelKvmHotkeyRecording()
        boundAdapter?.stopKvmHotkeyMonitor()
        boundAdapter?.cancelPendingPeerConfirmations()
        if let adapter = boundAdapter, !adapter.externalUrlProvisionBusy {
            adapter.cancelExternalUrlProvision()
        }
        if let runtime = boundAdapter?.themeRuntime {
            runtime.endInteraction(token: "display.brightness.drag")
            runtime.endInteraction(token: "display.smart.volume")
            runtime.endInteraction(token: "display.external.contrast")
            runtime.endInteraction(token: "display.external.volume")
            runtime.endInteraction(token: "layout.canvas.drag")
        }
        boundState?.setSettingsVisible(false)
        boundState?.onPanelClosed()
        boundState?.applyDockPolicy()
    }

    private func handleEscapeKey() {
        let hasActiveDraft = (boundAdapter?.brightnessFlow.dragLock != nil)
            || (boundAdapter?.layoutDraftActive == true)
        let hasActiveConfirm = (boundAdapter?.hasPendingPeerConfirm == true)
            || (boundAdapter?.externalUrlConfirm.pending != nil && boundAdapter?.externalUrlProvisionBusy == false)
        let target = UIP3Shell.EscPriorityResolver.resolve(
            isCalibrationActive: boundState?.screenCalibration.isActive == true,
            isSystemDialogOrMenuOpen: NSApp.modalWindow != nil,
            isShortcutRecording: boundAdapter?.isKvmHotkeyRecording == true,
            hasActiveDragOrConfirm: hasActiveDraft || hasActiveConfirm,
            hasOpenThemePreview: boundAdapter?.themeRuntime.previewSnapshot != nil,
            hasPendingThemeSwitch: boundAdapter?.themeRuntime.pendingRequest != nil,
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
            boundAdapter?.cancelExternalUrlProvision()
        case .closeThemePreview:
            boundAdapter?.themeRuntime.closePreview()
        case .cancelPendingThemeSwitch:
            _ = boundAdapter?.themeRuntime.cancelPending()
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
    @ObservedObject var themeRuntime: UIP3ThemeRuntime

    init(state: AppState, adapter: UITransitionAdapter) {
        self.state = state
        self.adapter = adapter
        self.themeRuntime = adapter.themeRuntime
    }

    var body: some View {
        UIP3ControlCenterContentView(state: state, adapter: adapter, themeRuntime: themeRuntime)
            .environment(\.uiTheme, themeRuntime.renderContext)
    }
}

private struct UIP3ControlCenterContentView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime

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
        let isPreviewModalOpen = (themeRuntime.previewSnapshot != nil)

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
            .disabled(isPreviewModalOpen)
            .accessibilityHidden(isPreviewModalOpen)

            if let previewCtx = themeRuntime.previewRenderContext,
               let previewSnap = themeRuntime.previewSnapshot {
                UIP5ThemeIsolatedPreviewModal(
                    themeRuntime: themeRuntime,
                    previewSnapshot: previewSnap,
                    previewContext: previewCtx
                )
                .transition(.opacity)
                .zIndex(50)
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
            UIP3ThemeCenterPage(state: state, adapter: adapter, themeRuntime: themeRuntime)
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

// MARK: - Shell-07 Appearance & Live Theme Center (E07 Shared Toggles + P5 Dual-Theme Runtime)

private struct UIP3ThemeCenterPage: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime

    @Environment(\.uiTheme) private var theme

    private var modulePrefs: UIP3Shell.ModuleVisibilityPrefs {
        UIP3Shell.ModuleVisibilityPrefs(
            pictureControls: state.showPictureControlsInPanel,
            audioMixer: state.showAudioMixerInPanel,
            displayPower: state.showDisplayPowerInPanel,
            topologyRebuild: state.showTopologyRebuildInPanel
        )
    }

    private var centerState: UIP3Shell.ThemeCenterSkeletonState {
        themeRuntime.skeletonState(moduleVisibility: modulePrefs)
    }

    private var resolvedModeLabel: String {
        centerState.resolvedMode == .dark ? "深色模式" : "浅色模式"
    }

    private var appearanceSettingLabel: String {
        switch centerState.activeAppearance {
        case .system: return "跟随系统"
        case .light: return "浅色"
        case .dark: return "深色"
        }
    }

    private var effectiveStartupNotice: String? {
        centerState.startupFallbackNotice ?? themeRuntime.startupFallbackNotice
    }

    var body: some View {
        let p = theme.palette
        let hasSmart = !state.controllers.isEmpty
        let supportsTopology = state.showTopologyRebuildControl
        let shell = centerState

        VStack(alignment: .leading, spacing: p.spaceSection) {
            // Top Section: E07 Shared Panel Module Visibility Preferences (1:1 with Shell-04, untouched by Restore Default)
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

            // Bottom Section: Shell-07 Live Dual-Theme & Appearance Selector
            UIBaseGroup(
                title: "外观与主题",
                subtitle: "一键实时切换本机全部窗口、快捷面板与浮层，无需重启"
            ) {
                UIBaseActionButton(
                    title: "恢复默认",
                    systemImage: "arrow.counterclockwise",
                    variant: .outlined,
                    isDisabled: !shell.canRestoreDefault || !shell.liveSwitchingEnabled,
                    compact: true,
                    accessibilityHintText: "仅将主题恢复为液态玻璃并将外观设为跟随系统，保留面板模块显隐、辅助功能及音频视图偏好"
                ) {
                    _ = themeRuntime.restoreDefault()
                }
            } content: {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    // Active Summary Strip
                    HStack(spacing: p.spaceRow) {
                        UIBaseStatusReadout(
                            title: "当前主题",
                            valueText: themeRuntime.activeThemeDisplayName,
                            status: themeRuntime.activeSnapshot.isEmergencyFallback ? .error : .positive,
                            reason: "标识：\(shell.activeThemeId) · v\(themeRuntime.activeSnapshot.version.description)",
                            prominentNumber: false
                        )

                        UIBaseStatusReadout(
                            title: "外观模式",
                            valueText: resolvedModeLabel,
                            status: .normal,
                            reason: "当前策略：\(appearanceSettingLabel)",
                            prominentNumber: false
                        )
                    }

                    // Startup fallback notice (crash-loop skipped / unavailable / future-version or corrupted record)
                    if let fallbackNotice = effectiveStartupNotice {
                        let retryId = shell.retryThemeId
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: "启动时已安全回退主题",
                            reason: fallbackNotice,
                            primaryActionTitle: retryId != nil ? "重试原主题" : nil,
                            onPrimaryAction: retryId.map { id in
                                { _ = themeRuntime.applyTheme(id: id) }
                            },
                            onDismiss: {
                                themeRuntime.dismissStartupFallbackNotice()
                            }
                        )
                    }

                    // Startup environment preview override notice
                    if shell.isPreviewOverrideActive {
                        UIBaseInlineNotice(
                            kind: .empty,
                            title: "预览覆写生效中（仅内存）",
                            reason: "当前由启动环境变量临时覆写，未写入本地记录。点选下方任意主题、外观模式或恢复默认后将按正常流程保存。"
                        )
                    }

                    // Waiting for safe point banner + Cancel Pending action
                    if shell.isWaitingSafePoint || shell.canCancelPending {
                        let pendingName: String = {
                            if let pid = shell.pendingThemeId {
                                return themeRuntime.themeDisplayName(for: pid)
                            }
                            return themeRuntime.activeThemeDisplayName
                        }()
                        let pendingModeSuffix: String = {
                            guard let pa = shell.pendingAppearance else { return "" }
                            switch pa {
                            case .system: return "（跟随系统）"
                            case .light: return "（浅色）"
                            case .dark: return "（深色）"
                            }
                        }()
                        UIBaseInlineNotice(
                            kind: .recoverable,
                            title: shell.deferredMessage ?? "当前操作结束后应用",
                            reason: "已排队等待当前交互完成后切换至「\(pendingName)」\(pendingModeSuffix)，当前操作不会被中断。",
                            primaryActionTitle: "取消待应用",
                            onPrimaryAction: {
                                _ = themeRuntime.cancelPending()
                            }
                        )
                    }

                    // Last error / persistence failure banner + Retry action
                    if let errorText = shell.lastError {
                        UIBaseInlineNotice(
                            kind: .restricted,
                            title: "主题切换未完成",
                            reason: errorText,
                            primaryActionTitle: "重试",
                            onPrimaryAction: {
                                _ = themeRuntime.retryLastFailed()
                            },
                            secondaryActionTitle: shell.canRestoreDefault ? "恢复默认" : nil,
                            onSecondaryAction: shell.canRestoreDefault ? {
                                _ = themeRuntime.restoreDefault()
                            } : nil
                        )
                    }

                    // Independent Appearance Mode Selector (Base-05 — decoupled from Theme ID)
                    VStack(alignment: .leading, spacing: p.spaceInline) {
                        HStack(alignment: .firstTextBaseline, spacing: p.spaceInline) {
                            Text("外观模式")
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                            Text("独立于主题选择，点选后立即生效")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                            Spacer(minLength: 8)
                            Text("当前生效：\(resolvedModeLabel)")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                        }

                        UIBaseOptionGroup(
                            items: [
                                UIBaseOptionItem(
                                    id: UITheme.AppearanceMode.system,
                                    title: "跟随系统",
                                    systemImage: "circle.lefthalf.filled"
                                ),
                                UIBaseOptionItem(
                                    id: UITheme.AppearanceMode.light,
                                    title: "浅色",
                                    systemImage: "sun.max"
                                ),
                                UIBaseOptionItem(
                                    id: UITheme.AppearanceMode.dark,
                                    title: "深色",
                                    systemImage: "moon"
                                )
                            ],
                            mode: .single(
                                selected: shell.activeAppearance,
                                onSelect: { nextAppearance in
                                    _ = themeRuntime.applyAppearance(nextAppearance)
                                }
                            ),
                            height: 36
                        )
                        .accessibilityElement(children: .contain)
                        .accessibilityLabel("外观模式选择")
                    }

                    Rectangle()
                        .fill(p.effectiveContourColor)
                        .frame(height: p.effectiveContourWidth)

                    // Built-in & Valid Registered Theme Catalog Cards
                    VStack(alignment: .leading, spacing: p.spaceInline) {
                        HStack(alignment: .firstTextBaseline) {
                            Text("主题风格")
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13.5, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                            Spacer()
                            Text("点击主题即可应用，或打开隔离预览查看明暗效果")
                                .font(p.captionFont)
                                .foregroundStyle(p.secondary)
                        }

                        let cards = shell.availableThemes
                        let rows = stride(from: 0, to: cards.count, by: 2).map { idx in
                            Array(cards[idx..<min(idx + 2, cards.count)])
                        }

                        VStack(spacing: p.spaceRow) {
                            ForEach(Array(rows.enumerated()), id: \.offset) { _, row in
                                HStack(alignment: .top, spacing: p.spaceRow) {
                                    ForEach(row, id: \.id) { card in
                                        UIP5ThemeCatalogCard(
                                            card: card,
                                            themeRuntime: themeRuntime,
                                            resolvedMode: shell.resolvedMode
                                        )
                                    }
                                    if row.count == 1 {
                                        Spacer(minLength: 0)
                                            .frame(maxWidth: .infinity)
                                    }
                                }
                            }
                        }
                    }

                    Text("说明：「恢复默认」仅将主题重置为液态玻璃、外观设为跟随系统，不会更改面板模块显隐、辅助功能偏好或音频路由视图。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }
}

// MARK: - Shell-07 Theme Catalog Card & Built-In Vector Schematic Thumbnail

private struct UIP5ThemeCatalogCard: View {
    let card: UIP3Shell.ThemeCardMeta
    @ObservedObject var themeRuntime: UIP3ThemeRuntime
    let resolvedMode: UITheme.ResolvedMode

    @Environment(\.uiTheme) private var theme
    @FocusState private var cardFocused: Bool

    private var definition: UITheme.ThemeDefinition? {
        themeRuntime.coordinator.catalog.definition(for: card.id)
    }

    private var versionString: String {
        definition?.version.description ?? "1.0.0"
    }

    private var schematicSnapshot: UITheme.ThemeSnapshot {
        let previewAppearance: UITheme.AppearanceMode = (resolvedMode == .dark) ? .dark : .light
        if let def = definition {
            return UITheme.Resolver.resolve(
                definition: def,
                appearance: previewAppearance,
                environment: themeRuntime.coordinator.environment,
                sequence: 0
            )
        }
        return themeRuntime.activeSnapshot
    }

    private var isApplied: Bool {
        if case .applied = card.status { return true }
        return false
    }

    private var isPreparing: Bool {
        if case .preparing = card.status { return true }
        return false
    }

    private var isWaitingSafePoint: Bool {
        if case .waitingSafePoint = card.status { return true }
        return false
    }

    private var isUnavailable: Bool {
        if case .unavailable = card.status { return true }
        return false
    }

    private var statusBadge: (label: String, tone: UITheme.SemanticTone)? {
        switch card.status {
        case .applied:
            return ("当前生效", .positive)
        case .preparing:
            return ("准备中", .neutral)
        case .waitingSafePoint:
            return ("等待当前操作结束", .warning)
        case .unavailable:
            return ("不可用", .error)
        case .failed:
            return ("切换失败", .error)
        case .available:
            return nil
        }
    }

    private var statusReason: String? {
        switch card.status {
        case .unavailable(let reason), .failed(let reason):
            return reason
        default:
            return nil
        }
    }

    private var primaryButtonTitle: String {
        switch card.status {
        case .applied: return "当前生效"
        case .preparing: return "准备中"
        case .waitingSafePoint: return "等待应用"
        case .unavailable: return "不可用"
        case .failed: return "重试应用"
        case .available: return "应用主题"
        }
    }

    private var primaryButtonDisabled: Bool {
        switch card.status {
        case .applied, .preparing, .waitingSafePoint, .unavailable:
            return true
        case .available, .failed:
            return false
        }
    }

    var body: some View {
        let p = theme.palette
        let innerRadius = max(10, p.concentricRadius(outer: p.radiusCard, inset: p.spaceCard))
        let borderColor: Color = isApplied
            ? p.selected
            : (isWaitingSafePoint ? p.warning : p.effectiveContourColor)
        let borderWidth: CGFloat = isApplied ? max(1.5, p.effectiveContourWidth) : p.effectiveContourWidth

        VStack(alignment: .leading, spacing: p.spaceRow) {
            // Clicking the thumbnail or title body directly applies the theme when available/retryable (THEME.md §7).
            Button {
                guard !primaryButtonDisabled else { return }
                _ = themeRuntime.applyTheme(id: card.id)
            } label: {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    // Built-in vector schematic thumbnail (strictly fixed sample shapes from this theme's real tokens)
                    UIP5ThemeSchematicThumbnail(snapshot: schematicSnapshot)
                        .frame(height: 108)
                        .accessibilityHidden(true)

                    VStack(alignment: .leading, spacing: 4) {
                        HStack(alignment: .center, spacing: 6) {
                            Text(card.displayName)
                                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14.5, weightOverride: .semibold))
                                .foregroundStyle(p.ink)
                                .lineLimit(1)

                            Text("v\(versionString)")
                                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .medium, forceTabular: true))
                                .foregroundStyle(p.secondary)

                            Spacer(minLength: 4)

                            if let badge = statusBadge {
                                statusPill(label: badge.label, tone: badge.tone, palette: p)
                            }
                        }

                        Text(card.subtitle)
                            .font(p.captionFont)
                            .foregroundStyle(p.secondary)
                            .lineLimit(2)

                        if let reason = statusReason, !reason.isEmpty {
                            Text(reason)
                                .font(p.captionFont)
                                .foregroundStyle(p.errorText)
                                .lineLimit(2)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
                .frame(maxWidth: .infinity, alignment: .topLeading)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .disabled(primaryButtonDisabled)
            .focusable(!primaryButtonDisabled)
            .focused($cardFocused)
            .onChange(of: primaryButtonDisabled) { disabled in
                if disabled {
                    cardFocused = false
                }
            }
            .accessibilityLabel("\(card.displayName)，版本 \(versionString)")
            .accessibilityValue(statusBadge?.label ?? "可用")
            .accessibilityHint(primaryButtonDisabled ? "" : "点按直接应用「\(card.displayName)」主题")

            HStack(spacing: p.spaceInline) {
                UIBaseActionButton(
                    title: primaryButtonTitle,
                    systemImage: isApplied ? "checkmark.circle.fill" : (isWaitingSafePoint ? "clock" : nil),
                    variant: isApplied ? .standard : .prominent,
                    isBusy: isPreparing,
                    isDisabled: primaryButtonDisabled,
                    compact: true,
                    accessibilityHintText: isApplied
                        ? "该主题当前已生效"
                        : "直接应用「\(card.displayName)」主题，无需确认"
                ) {
                    guard !primaryButtonDisabled else { return }
                    _ = themeRuntime.applyTheme(id: card.id)
                }

                UIBaseActionButton(
                    title: "预览",
                    systemImage: "eye",
                    variant: .outlined,
                    isDisabled: !card.previewAvailable,
                    compact: true,
                    accessibilityHintText: "使用本地固定示例打开「\(card.displayName)」隔离预览，不修改当前设置"
                ) {
                    _ = themeRuntime.startPreview(themeId: card.id, mode: resolvedMode)
                }

                Spacer(minLength: 0)
            }
        }
        .padding(p.spaceCard)
        .frame(maxWidth: .infinity, alignment: .topLeading)
        .background {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .fill(p.tile.opacity(p.isHybridNeumorphism ? 0.55 : 0.72))
        }
        .overlay {
            RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                .strokeBorder(borderColor, lineWidth: borderWidth)
        }
        .uiThemeFocusRing(isFocused: cardFocused && !primaryButtonDisabled, cornerRadius: innerRadius)
        .accessibilityElement(children: .contain)
        .accessibilityLabel("\(card.displayName)，版本 \(versionString)")
        .accessibilityValue(statusBadge?.label ?? "可用")
    }

    private func statusPill(
        label: String,
        tone: UITheme.SemanticTone,
        palette p: UIThemePaletteBridge
    ) -> some View {
        let fg: Color
        let bg: Color
        switch tone {
        case .positive:
            fg = p.positiveText
            bg = p.positiveWash
        case .warning:
            fg = p.warningText
            bg = p.warningWash
        case .error:
            fg = p.errorText
            bg = p.errorWash
        case .neutral:
            fg = p.secondary
            bg = p.surface
        }

        return Text(label)
            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 10.5, weightOverride: .semibold))
            .foregroundStyle(fg)
            .padding(.horizontal, 7)
            .padding(.vertical, 2.5)
            .background { Capsule().fill(bg) }
            .overlay {
                Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.isHighContrast ? 1.0 : 0.5)
            }
            .fixedSize()
    }
}

/// Built-in vector schematic thumbnail drawn strictly from the candidate theme's resolved tokens.
/// Never captures desktop screenshots and never reads live devices, credentials, or user content.
private struct UIP5ThemeSchematicThumbnail: View {
    let snapshot: UITheme.ThemeSnapshot

    var body: some View {
        let p = UIThemePaletteBridge(snapshot: snapshot, suppressShadows: false)
        let cardCorner = max(6, min(14, p.radiusCard * 0.48))
        let wellCorner = max(4, min(9, p.radiusWell * 0.75))
        let showNeumorphic = p.isHybridNeumorphism && p.shadowsEnabled

        ZStack {
            // Mini backdrop (air mesh tint or solid hybrid canvas)
            if p.isHybridNeumorphism || p.isHighContrast || p.reduceTransparency {
                RoundedRectangle(cornerRadius: cardCorner, style: .continuous)
                    .fill(p.canvas)
            } else {
                RoundedRectangle(cornerRadius: cardCorner, style: .continuous)
                    .fill(
                        LinearGradient(
                            colors: [p.ice, p.canvas, p.mint],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        )
                    )
            }

            // Mini content card + toggle + slider + strictly flat progress bar
            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 6) {
                    RoundedRectangle(cornerRadius: 3, style: .continuous)
                        .fill(p.ink)
                        .frame(width: 48, height: 6)
                    RoundedRectangle(cornerRadius: 3, style: .continuous)
                        .fill(p.secondary.opacity(0.65))
                        .frame(width: 24, height: 5)
                    Spacer(minLength: 4)
                    // Mini tactile toggle (ON)
                    ZStack(alignment: .trailing) {
                        Capsule()
                            .fill(p.selected)
                            .frame(width: 24, height: 13)
                        Circle()
                            .fill(p.onSelected)
                            .frame(width: 9, height: 9)
                            .padding(.trailing, 2)
                    }
                }

                // Mini slider (interactive control: subtle rim/shadow in Hybrid Neumorphism)
                ZStack(alignment: .leading) {
                    Capsule()
                        .fill(p.tile)
                        .frame(height: p.isHybridNeumorphism ? 5 : 4)
                    Capsule()
                        .fill(p.ink)
                        .frame(width: 78, height: p.isHybridNeumorphism ? 5 : 4)
                    Circle()
                        .fill(p.surface)
                        .frame(width: 11, height: 11)
                        .overlay {
                            Circle().strokeBorder(
                                showNeumorphic ? p.rim : p.ink.opacity(0.30),
                                lineWidth: 1
                            )
                        }
                        .shadow(
                            color: showNeumorphic ? p.shadow : .clear,
                            radius: showNeumorphic ? 2.5 : 0,
                            x: showNeumorphic ? 1.5 : 0,
                            y: showNeumorphic ? 1.5 : 0
                        )
                        .offset(x: 72)
                }
                .frame(height: 12)

                // Mini strictly flat progress bar (zero shadows, zero thumb)
                HStack(spacing: 6) {
                    ZStack(alignment: .leading) {
                        RoundedRectangle(cornerRadius: 2, style: .continuous)
                            .fill(p.tile)
                            .frame(height: 4)
                        RoundedRectangle(cornerRadius: 2, style: .continuous)
                            .fill(p.positive)
                            .frame(width: 56, height: 4)
                    }
                    // Mini action capsule
                    Capsule()
                        .fill(p.selected)
                        .frame(width: 30, height: 12)
                        .overlay {
                            if showNeumorphic {
                                Capsule().strokeBorder(p.rim.opacity(0.6), lineWidth: 0.75)
                            }
                        }
                        .shadow(
                            color: showNeumorphic ? p.shadow : .clear,
                            radius: showNeumorphic ? 2 : 0,
                            x: showNeumorphic ? 1 : 0,
                            y: showNeumorphic ? 1.5 : 0
                        )
                }
            }
            .padding(10)
            .background {
                RoundedRectangle(cornerRadius: wellCorner + 2, style: .continuous)
                    .fill(p.surface)
            }
            .overlay {
                RoundedRectangle(cornerRadius: wellCorner + 2, style: .continuous)
                    .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
            }
            .shadow(
                color: (p.shadowsEnabled && !p.isHybridNeumorphism) ? p.shadow : .clear,
                radius: 6,
                x: 0,
                y: 3
            )
            .padding(10)
        }
        .clipShape(RoundedRectangle(cornerRadius: cardCorner, style: .continuous))
        .overlay {
            RoundedRectangle(cornerRadius: cardCorner, style: .continuous)
                .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
    }
}

// MARK: - Shell-07 Isolated Theme Preview Modal (Fixed Sample Data Only, Zero Business Commands, Zero Persistence)

private struct UIP5ThemeIsolatedPreviewModal: View {
    @ObservedObject var themeRuntime: UIP3ThemeRuntime
    let previewSnapshot: UITheme.ThemeSnapshot
    let previewContext: UIThemeRenderContext

    @FocusState private var isCloseButtonFocused: Bool
    @State private var sampleToggleOn: Bool = true
    @State private var sampleBrightness: Double = 72

    private var previewDisplayName: String {
        themeRuntime.themeDisplayName(for: previewSnapshot.themeId)
    }

    private var previewMode: UITheme.ResolvedMode {
        previewSnapshot.resolvedMode
    }

    var body: some View {
        ZStack {
            // Dimmed scrim over main Control Center (main window remains on active theme)
            Color.black.opacity(0.36)
                .ignoresSafeArea()
                .onTapGesture {
                    themeRuntime.closePreview()
                }

            isolatedPreviewSurface
                .environment(\.uiTheme, previewContext)
                .environment(\.colorScheme, previewMode == .dark ? .dark : .light)
                .frame(maxWidth: 560)
                .padding(24)
        }
        .onAppear {
            DispatchQueue.main.async {
                isCloseButtonFocused = true
            }
        }
        .accessibilityAddTraits(.isModal)
    }

    private var isolatedPreviewSurface: some View {
        let p = previewContext.palette
        let corner = p.radiusCard

        return VStack(alignment: .leading, spacing: p.spaceRow) {
            // Header
            HStack(alignment: .center, spacing: p.spaceInline) {
                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 8) {
                        Text("主题隔离预览 · \(previewDisplayName)")
                            .font(p.sectionFont)
                            .foregroundStyle(p.ink)
                        Text("v\(previewSnapshot.version.description)")
                            .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                            .foregroundStyle(p.secondary)
                            .padding(.horizontal, 7)
                            .padding(.vertical, 2)
                            .background { Capsule().fill(p.tile) }
                    }
                    Text("仅使用本地固定示例数据渲染，不读取真实设备、不发送命令、关闭不写入偏好。")
                        .font(p.captionFont)
                        .foregroundStyle(p.secondary)
                }

                Spacer(minLength: 8)

                Button {
                    themeRuntime.closePreview()
                } label: {
                    Image(systemName: "xmark")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.secondary)
                        .frame(width: 28, height: 28)
                        .background { Circle().fill(p.tile) }
                        .overlay { Circle().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth) }
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .focusable()
                .focused($isCloseButtonFocused)
                .uiThemeFocusRing(isFocused: isCloseButtonFocused, isCapsule: true)
                .accessibilityLabel("关闭预览")
                .accessibilityHint("关闭隔离预览并保持当前主题不变")
            }

            // Preview-Only Light / Dark Mode Switcher (never modifies user's persisted appearance)
            HStack(spacing: p.spaceRow) {
                Text("预览明暗")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12.5, weightOverride: .semibold))
                    .foregroundStyle(p.ink)

                UIBaseOptionGroup(
                    items: [
                        UIBaseOptionItem(id: UITheme.ResolvedMode.light, title: "浅色预览", systemImage: "sun.max"),
                        UIBaseOptionItem(id: UITheme.ResolvedMode.dark, title: "深色预览", systemImage: "moon")
                    ],
                    mode: .single(
                        selected: previewMode,
                        onSelect: { mode in
                            _ = themeRuntime.setPreviewMode(mode)
                        }
                    ),
                    height: 30
                )
                .frame(width: 220)

                Spacer()

                Text("仅作用于当前预览")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }

            // Fixed Sample Showcase Card (strictly static local @State — ZERO real device commands)
            UIBaseGroup(
                title: "示例主显示器 · 27 英寸 4K",
                subtitle: "固定示例设备 · 仅用于预览材质、对比度与控件触感"
            ) {
                Text("示例")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11, weightOverride: .semibold))
                    .foregroundStyle(p.positiveText)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 3)
                    .background { Capsule().fill(p.positiveWash) }
            } content: {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    UIBaseSettingsRow(
                        title: "示例开关（多屏同步）",
                        summary: "体验 \(previewDisplayName) 主题下的开关轨道与指示反馈",
                        systemImage: "switch.2"
                    ) {
                        UIBaseToggle(
                            value: sampleToggleOn,
                            label: "示例开关"
                        ) { next in
                            sampleToggleOn = next
                        }
                    }

                    UIBaseRangeSlider(
                        label: "示例背光亮度",
                        reading: .value(sampleBrightness),
                        range: 1...100,
                        step: 1,
                        unit: "%",
                        scrollWheelEnabled: false,
                        showStepButtons: true,
                        onPreview: { val in
                            sampleBrightness = val
                        },
                        onCommit: { val, _ in
                            sampleBrightness = val
                        }
                    )

                    UIBaseProgressIndicator(
                        title: "示例文件传输进度（扁平指示器）",
                        phase: .determinate(0.68),
                        completedAmount: "68 MB",
                        totalAmount: "100 MB",
                        detail: "静态示例数据 · 零真实任务"
                    )
                }
            }

            // Footer Actions
            HStack(spacing: p.spaceInline) {
                Text("应用此主题时将保留您当前的外观模式设置。")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)

                Spacer(minLength: 8)

                UIBaseActionButton(
                    title: "关闭",
                    variant: .outlined,
                    compact: false,
                    accessibilityHintText: "关闭预览且不修改主题设置"
                ) {
                    themeRuntime.closePreview()
                }

                UIBaseActionButton(
                    title: "应用此主题",
                    systemImage: "checkmark",
                    variant: .prominent,
                    compact: false,
                    accessibilityHintText: "应用「\(previewDisplayName)」主题，保留当前外观模式并关闭预览"
                ) {
                    _ = themeRuntime.applyActivePreview()
                }
            }
        }
        .padding(p.spacePage)
        .background {
            UIThemeAirBackdrop()
        }
        .clipShape(RoundedRectangle(cornerRadius: corner, style: .continuous))
        .overlay {
            RoundedRectangle(cornerRadius: corner, style: .continuous)
                .strokeBorder(
                    p.isHighContrast ? p.ink : p.effectiveContourColor,
                    lineWidth: max(1.0, p.effectiveContourWidth)
                )
        }
        .shadow(
            color: p.shadowsEnabled ? p.shadow.opacity(1.6) : .clear,
            radius: p.shadowsEnabled ? 24 : 0,
            x: 0,
            y: p.shadowsEnabled ? 12 : 0
        )
    }
}
