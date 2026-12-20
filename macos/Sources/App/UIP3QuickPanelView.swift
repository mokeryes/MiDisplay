import AppKit
import SwiftUI

/// Shared preference key reporting the natural content height of P3 popover shells.
struct UIP3PanelContentHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        let next = nextValue()
        if next > 0 {
            value = next
        }
    }
}

private struct UIP3QuickPanelHeaderHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        let next = nextValue()
        if next > 0 {
            value = next
        }
    }
}

private struct UIP3QuickPanelBodyHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        let next = nextValue()
        if next > 0 {
            value = next
        }
    }
}

private struct UIP3QuickPanelFooterHeightKey: PreferenceKey {
    static var defaultValue: CGFloat = 0
    static func reduce(value: inout CGFloat, nextValue: () -> CGFloat) {
        let next = nextValue()
        if next > 0 {
            value = next
        }
    }
}

/// Observes the enclosing scroll view / window viewport height in standalone window mode so the
/// pinned header + 3-tab bar and footer stay anchored inside the visible viewport while only the
/// middle tab body scrolls.
private struct UIP3StandaloneViewportObserver: NSViewRepresentable {
    let onHeightChange: (CGFloat) -> Void

    @MainActor
    final class Coordinator: NSObject {
        let onHeightChange: (CGFloat) -> Void
        private weak var observedView: NSView?
        private var frameObserver: NSObjectProtocol?
        private var lastReported: CGFloat = 0

        init(onHeightChange: @escaping (CGFloat) -> Void) {
            self.onHeightChange = onHeightChange
        }

        deinit {
            if let frameObserver {
                NotificationCenter.default.removeObserver(frameObserver)
            }
        }

        func attach(to view: NSView) {
            let targetView: NSView? = view.enclosingScrollView ?? view.window?.contentView
            guard let targetView else { return }
            if observedView !== targetView {
                if let frameObserver {
                    NotificationCenter.default.removeObserver(frameObserver)
                }
                observedView = targetView
                targetView.postsFrameChangedNotifications = true
                frameObserver = NotificationCenter.default.addObserver(
                    forName: NSView.frameDidChangeNotification,
                    object: targetView,
                    queue: .main
                ) { [weak self] _ in
                    MainActor.assumeIsolated {
                        self?.reportCurrentHeight()
                    }
                }
            }
            reportCurrentHeight()
        }

        func reportCurrentHeight() {
            guard let targetView = observedView else { return }
            let height: CGFloat
            if let scrollView = targetView as? NSScrollView {
                let insets = scrollView.contentInsets
                height = max(240, floor(scrollView.bounds.height - insets.top - insets.bottom))
            } else {
                height = max(240, floor(targetView.bounds.height))
            }
            guard height > 0, abs(height - lastReported) >= 1 else { return }
            lastReported = height
            DispatchQueue.main.async { [onHeightChange] in
                onHeightChange(height)
            }
        }
    }

    final class ProbeView: NSView {
        weak var coordinator: Coordinator?

        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            MainActor.assumeIsolated {
                coordinator?.attach(to: self)
            }
        }

        override func viewDidMoveToSuperview() {
            super.viewDidMoveToSuperview()
            MainActor.assumeIsolated {
                coordinator?.attach(to: self)
            }
        }
    }

    func makeCoordinator() -> Coordinator {
        Coordinator(onHeightChange: onHeightChange)
    }

    func makeNSView(context: Context) -> ProbeView {
        let view = ProbeView(frame: .zero)
        view.coordinator = context.coordinator
        return view
    }

    func updateNSView(_ nsView: ProbeView, context: Context) {
        nsView.coordinator = context.coordinator
        context.coordinator.attach(to: nsView)
    }
}

/// P3 Native Quick Panel (Shell-02, Shell-03, Display-01, Display-02, Base-06, E06, E07, E09, E10, T13).
///
/// Rendered inside both the menu bar popover (`isStandaloneWindow == false`) and the standalone
/// Dock main window (`isStandaloneWindow == true`) when `UITransitionAdapter.isNewShellEnabled` is true.
struct UIP3QuickPanelView: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    var isStandaloneWindow: Bool = false
    var onDismiss: (() -> Void)? = nil
    var maxHeight: CGFloat? = nil

    @Environment(\.uiTheme) private var theme
    @State private var measuredHeaderHeight: CGFloat = 0
    @State private var measuredBodyHeight: CGFloat = 0
    @State private var measuredFooterHeight: CGFloat = 0
    @State private var standaloneViewportHeight: CGFloat = 0

    static let popupWidth: CGFloat = 376

    private var summary: UITransition.Summary {
        adapter.summary
    }

    private var validScreens: [UITransition.Screen] {
        summary.screens.filter { !$0.id.isEmpty && summary.target($0.id) != nil }
    }

    private var selectedScreen: UITransition.Screen? {
        if let selectedId = summary.selected, let match = summary.target(selectedId) {
            return match
        }
        return validScreens.first
    }

    private var emptyGuidance: UIP3Shell.EmptyDisplayGuidance {
        let hasConfigured = !state.controllers.isEmpty || !state.externalControllers.isEmpty || !validScreens.isEmpty
        let hasOnlineExternal = validScreens.contains { !$0.id.hasPrefix("builtin:") && $0.online }
        let hasOnlineBuiltin = validScreens.contains { $0.id.hasPrefix("builtin:") && $0.online }
        let offlineReason: UIP3Shell.OfflineReason = {
            if state.hasTrackedDisabledSystemDisplay || validScreens.contains(where: \.sleeping) {
                return .softOff
            }
            return .unknown
        }()
        return UIP3Shell.EmptyDisplayGuidance.resolve(
            hasConfiguredDisplays: hasConfigured,
            hasOnlineExternal: hasOnlineExternal,
            hasOnlineBuiltin: hasOnlineBuiltin,
            offlineReason: offlineReason
        )
    }

    private var headerSubtitle: String {
        let count = validScreens.count
        let prefix = count >= 2 ? "\(count) 台显示器 · " : ""
        if let selected = selectedScreen {
            let status: String = {
                if !selected.online { return "离线" }
                if selected.sleeping { return "休眠中" }
                return adapter.screenTransportLabel(for: selected.id)
            }()
            return prefix + status
        }
        return "多显示器与协同控制"
    }

    private var chromeHeight: CGFloat {
        measuredHeaderHeight + measuredFooterHeight + (theme.palette.spaceRow * 2)
    }

    private var reportedNaturalHeight: CGFloat {
        guard measuredHeaderHeight > 0, measuredBodyHeight > 0, measuredFooterHeight > 0 else {
            return 0
        }
        return chromeHeight + measuredBodyHeight
    }

    private var effectiveMaxHeight: CGFloat? {
        if isStandaloneWindow {
            return standaloneViewportHeight > 0 ? standaloneViewportHeight : nil
        }
        return maxHeight
    }

    private func availableBodyHeight(for limit: CGFloat) -> CGFloat {
        let chrome = (measuredHeaderHeight > 0 && measuredFooterHeight > 0) ? chromeHeight : 180
        return max(80, limit - chrome)
    }

    var body: some View {
        let p = theme.palette
        let topPadding = isStandaloneWindow ? p.spacePage : p.spaceCard

        VStack(alignment: .leading, spacing: p.spaceRow) {
            // 1. Pinned Top: Header + fixed 3-Tab Bar (ALWAYS visible, never scrolled off)
            UIP3QuickPanelHeader(
                selection: adapter.shellSession.activeTab,
                onSelect: { adapter.selectQuickTab($0) },
                onRefresh: { _ = adapter.send(.refresh) },
                onOpenCenter: {
                    onDismiss?()
                    _ = adapter.openControlCenter(explicitRoute: nil, fromQuickPanel: true)
                }
            )
            .padding(.horizontal, p.spaceCard)
            .padding(.top, topPadding)
            .fixedSize(horizontal: false, vertical: true)
            .layoutPriority(1)
            .background {
                GeometryReader { proxy in
                    Color.clear.preference(key: UIP3QuickPanelHeaderHeightKey.self, value: proxy.size.height)
                }
            }

            // 2. Scrollable Middle: ONLY the active tab body content
            middleScrollableBody(palette: p)
                .environment(\.quickPanelDensity, !isStandaloneWindow)

            // 3. Pinned Bottom: Footer (Calibration + explicit Quit, ALWAYS visible & reachable)
            footerBar(palette: p)
                .padding(.horizontal, p.spaceCard)
                .padding(.bottom, p.spaceCard)
                .fixedSize(horizontal: false, vertical: true)
                .layoutPriority(1)
                .background {
                    GeometryReader { proxy in
                        Color.clear.preference(key: UIP3QuickPanelFooterHeightKey.self, value: proxy.size.height)
                    }
                }
        }
        .frame(width: isStandaloneWindow ? nil : Self.popupWidth, alignment: .topLeading)
        .frame(
            height: (isStandaloneWindow && standaloneViewportHeight > 0) ? standaloneViewportHeight : nil,
            alignment: .top
        )
        .background {
            if isStandaloneWindow {
                UIP3StandaloneViewportObserver { height in
                    if abs(standaloneViewportHeight - height) >= 1 {
                        standaloneViewportHeight = height
                    }
                }
            }
        }
        .onPreferenceChange(UIP3QuickPanelHeaderHeightKey.self) { height in
            if height > 0, abs(measuredHeaderHeight - height) >= 0.5 {
                measuredHeaderHeight = height
            }
        }
        .onPreferenceChange(UIP3QuickPanelBodyHeightKey.self) { height in
            if height > 0, abs(measuredBodyHeight - height) >= 0.5 {
                measuredBodyHeight = height
            }
        }
        .onPreferenceChange(UIP3QuickPanelFooterHeightKey.self) { height in
            if height > 0, abs(measuredFooterHeight - height) >= 0.5 {
                measuredFooterHeight = height
            }
        }
        .preference(key: UIP3PanelContentHeightKey.self, value: reportedNaturalHeight)
    }

    @ViewBuilder
    private func middleScrollableBody(palette p: UIThemePaletteBridge) -> some View {
        if !isStandaloneWindow && maxHeight == nil {
            // Off-screen natural height measurement (MenuBarController.measureContentHeight)
            activeTabBody(palette: p)
        } else {
            let limit = effectiveMaxHeight
            let availHeight = limit.map { availableBodyHeight(for: $0) }
            let needsScroll: Bool = {
                guard let availHeight else { return true }
                return measuredBodyHeight > availHeight + 1
            }()

            ScrollView(.vertical, showsIndicators: true) {
                activeTabBody(palette: p)
                    .fixedSize(horizontal: false, vertical: true)
                    .background {
                        GeometryReader { proxy in
                            Color.clear.preference(key: UIP3QuickPanelBodyHeightKey.self, value: proxy.size.height)
                        }
                    }
            }
            .id(adapter.shellSession.activeTab.rawValue)
            .scrollDisabled(!needsScroll)
            .uiThemeSoftTopScrollEdge()
            .frame(
                height: (!isStandaloneWindow && measuredBodyHeight > 0 && availHeight != nil)
                    ? min(measuredBodyHeight, availHeight!)
                    : nil
            )
            .frame(
                maxWidth: .infinity,
                maxHeight: isStandaloneWindow ? .infinity : availHeight,
                alignment: .top
            )
        }
    }

    private func activeTabBody(palette p: UIThemePaletteBridge) -> some View {
        VStack(alignment: .leading, spacing: p.spaceRow) {
            switch adapter.shellSession.activeTab {
            case .screen:
                screenTabContent(palette: p)
            case .synergy:
                synergyTabContent(palette: p)
            case .audio:
                audioTabContent(palette: p)
            }
        }
        .padding(.horizontal, p.spaceCard)
        .padding(.vertical, 2)
        .frame(maxWidth: .infinity, alignment: .topLeading)
    }

    // MARK: - 屏幕 Tab (M1/M2 Full Quick Controls: Display-01..05, D01-D12, D18, D21)

    private var quickDisplayItems: [UIP4DisplayLayout.DisplayIdentityItem] {
        let all = adapter.allDisplayIdentityItems()
        var items: [UIP4DisplayLayout.DisplayIdentityItem] = []
        for screen in validScreens {
            if let matched = all.first(where: { UITransitionAdapter.displayIdentityMatches($0.id, screen.id) }) {
                if matched.id == screen.id {
                    items.append(matched)
                } else {
                    items.append(
                        UIP4DisplayLayout.DisplayIdentityItem(
                            id: screen.id,
                            displayName: matched.displayName,
                            subtitle: matched.subtitle,
                            kind: matched.kind,
                            isPrimary: matched.isPrimary,
                            isOnline: screen.online,
                            isSleeping: screen.sleeping,
                            isReadOnly: matched.isReadOnly,
                            activeTransportLabel: matched.activeTransportLabel,
                            latencyText: matched.latencyText,
                            offlineReason: matched.offlineReason
                        )
                    )
                }
            } else {
                let kind: UIP4DisplayLayout.DisplayChannelKind = {
                    if screen.id.hasPrefix("smart:") { return .smart }
                    if screen.id.hasPrefix("builtin:") { return .builtin }
                    return .externalDdc
                }()
                items.append(
                    UIP4DisplayLayout.DisplayIdentityItem(
                        id: screen.id,
                        displayName: screen.name,
                        subtitle: adapter.screenTransportLabel(for: screen.id),
                        kind: kind,
                        isPrimary: adapter.systemDisplay(for: screen.id)?.isMain == true,
                        isOnline: screen.online,
                        isSleeping: screen.sleeping,
                        isReadOnly: false,
                        activeTransportLabel: adapter.screenTransportLabel(for: screen.id),
                        latencyText: nil,
                        offlineReason: screen.online ? nil : .unknown
                    )
                )
            }
        }
        return items
    }

    private var shouldShowDisplayPowerInQuickPanel: Bool {
        state.showDisplayPowerInPanel
            || state.hasDisabledSystemDisplay
            || state.hasTrackedDisabledSystemDisplay
    }

    private var shouldShowTopologyInQuickPanel: Bool {
        guard state.showTopologyRebuildControl else { return false }
        return state.showTopologyRebuildInPanel
            || state.hasMissingExternalDisplay
            || state.isTopologyRebuildBusy
    }

    @ViewBuilder
    private func screenTabContent(palette p: UIThemePaletteBridge) -> some View {
        if let dragNotice = adapter.activeDragNotice {
            UIBaseInlineNotice(
                kind: .recoverable,
                title: "亮度调节已中止",
                reason: dragNotice,
                primaryActionTitle: "刷新状态",
                onPrimaryAction: {
                    adapter.dismissActiveDragNotice()
                    _ = adapter.send(.refresh)
                },
                onDismiss: {
                    adapter.dismissActiveDragNotice()
                }
            )
        }

        // Surface BLE auth failure / local network banner for selected or any affected smart monitor (D18, D21)
        if let selected = selectedScreen, let smartCtrl = adapter.smartController(for: selected.id) {
            UIP4SmartStatusBanners(
                state: state,
                adapter: adapter,
                controller: smartCtrl,
                showOpenDetailAction: true,
                onDismissQuickPanel: onDismiss
            )
        } else if let firstAuthFailed = state.controllers.first(where: { $0.profile.hasBluetooth && $0.bluetoothStatus == .authFailed }) {
            UIP4SmartStatusBanners(
                state: state,
                adapter: adapter,
                controller: firstAuthFailed,
                showOpenDetailAction: true,
                onDismissQuickPanel: onDismiss
            )
        }

        switch emptyGuidance {
        case .hasExternal, .builtinOnly:
            if let selected = selectedScreen {
                // Display-01: Screen Selector
                displaySelectorGroup(selected: selected, palette: p)

                // Display-02: Adjustment Group (Brightness, Contrast D04, Volume D05 mutually exclusive with showAudioMixerInPanel when Batch 6 audio is enabled)
                UIP4DisplayAdjustmentCard(
                    state: state,
                    adapter: adapter,
                    screenId: selected.id,
                    hideVolumeControl: UIP4AudioSettings.AudioDeckVisibilityPolicy.shouldHideDisplayHardwareVolume(
                        showAudioMixerInPanel: state.showAudioMixerInPanel,
                        isAudioPagesEnabled: adapter.isAudioPagesEnabled
                    )
                )

                // Display-03: Picture Mode & Local Dimming (Smart displays ONLY, respecting showPictureControlsInPanel)
                if let smartCtrl = adapter.smartController(for: selected.id), state.showPictureControlsInPanel {
                    UIP4PictureModeDimmingCard(controller: smartCtrl, collapsible: true)
                }

                // Display-04: Input Source Selector (Smart & DDC + Sync toggle + Peer relay)
                if let smartCtrl = adapter.smartController(for: selected.id) {
                    UIP4SmartInputSourceCard(state: state, controller: smartCtrl)
                } else if let extCtrl = adapter.externalController(for: selected.id),
                          extCtrl.backendKind == .ddc,
                          extCtrl.capabilities.supportsInputSwitch,
                          !extCtrl.inputOptions.isEmpty {
                    UIP4ExternalInputSourceCard(state: state, controller: extCtrl)
                }

                // Peer DDC Pull-Back & Relay Notice (D09)
                UIP4PeerPullBackCard(state: state)

                // Display-05: Display Power & Topology Recovery (D10, D11, D12)
                if shouldShowDisplayPowerInQuickPanel || shouldShowTopologyInQuickPanel {
                    UIP4DisplayPowerTopologyCard(
                        state: state,
                        adapter: adapter,
                        showPowerSection: shouldShowDisplayPowerInQuickPanel,
                        showTopologySection: shouldShowTopologyInQuickPanel
                    )
                }

                moduleVisibilitySummaryHint(palette: p)
            }
            if case .builtinOnly = emptyGuidance {
                UIBaseInlineNotice(
                    kind: .empty,
                    title: "当前仅检测到内置屏幕",
                    reason: "可直接调节内置屏幕亮度；如需添加智能屏或外接显示器，请前往显示器控制或排列与校准。",
                    primaryActionTitle: "配置显示器",
                    onPrimaryAction: {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .display),
                            fromQuickPanel: true
                        )
                    }
                )
            }

        case .allOffline(let reason):
            let reasonText: String = {
                switch reason {
                case .softOff:
                    return "已配置的显示器当前处于关闭或休眠状态，可立即刷新或恢复屏幕。"
                case .brightnessZero:
                    return "显示器当前背光关闭，可尝试刷新或唤醒屏幕。"
                case .remoteOccupied:
                    return "显示器当前处于对端主机通道，请刷新状态或打开显示器配置。"
                case .unknown:
                    return "当前所有已配置显示器均离线，请检查供电、线缆或蓝牙连接后重试。"
                }
            }()
            UIBaseInlineNotice(
                kind: .offline,
                title: "显示器当前离线",
                reason: reasonText,
                primaryActionTitle: state.hasTrackedDisabledSystemDisplay ? "恢复屏幕" : "刷新状态",
                onPrimaryAction: {
                    if state.hasTrackedDisabledSystemDisplay {
                        state.enableAllSystemDisplays()
                    } else {
                        _ = adapter.send(.refresh)
                    }
                },
                secondaryActionTitle: "配置显示器",
                onSecondaryAction: {
                    onDismiss?()
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .display),
                        fromQuickPanel: true
                    )
                }
            )
            if let selected = selectedScreen {
                displaySelectorGroup(selected: selected, palette: p)
            }
            if shouldShowDisplayPowerInQuickPanel || shouldShowTopologyInQuickPanel {
                UIP4DisplayPowerTopologyCard(
                    state: state,
                    adapter: adapter,
                    showPowerSection: shouldShowDisplayPowerInQuickPanel,
                    showTopologySection: shouldShowTopologyInQuickPanel
                )
            }

        case .unconfigured:
            UIBaseInlineNotice(
                kind: .empty,
                title: "尚未配置显示器",
                reason: "可先刷新探测本机与外接显示器，或进入显示器控制页完成配对。",
                primaryActionTitle: "刷新探测",
                onPrimaryAction: {
                    _ = adapter.send(.refresh)
                },
                secondaryActionTitle: "配置显示器",
                onSecondaryAction: {
                    onDismiss?()
                    _ = adapter.navigate(
                        to: UITransition.Route(page: .display),
                        fromQuickPanel: true
                    )
                }
            )
        }
    }

    // MARK: - Display-01 Screen Selector (Strictly Keyed by Stable ID)

    private func displaySelectorGroup(
        selected: UITransition.Screen,
        palette p: UIThemePaletteBridge
    ) -> some View {
        UIBaseGroup(
            title: "显示器",
            subtitle: headerSubtitle
        ) {
            UIBaseActionButton(
                title: "详情",
                systemImage: "arrow.up.right",
                variant: .outlined,
                compact: true,
                accessibilityHintText: "在控制中心打开 \(selected.name) 的显示器详情"
            ) {
                onDismiss?()
                _ = adapter.navigate(
                    to: UITransition.Route(
                        page: .display,
                        object: selected.id,
                        anchor: "brightness"
                    ),
                    fromQuickPanel: true
                )
            }
        } content: {
            UIP4DisplaySelectorList(
                items: quickDisplayItems,
                selectedId: selected.id,
                compact: true
            ) { item in
                guard item.id != summary.selected else { return }
                _ = adapter.send(.selectScreen(item.id))
            }
        }
    }

    @ViewBuilder
    private func moduleVisibilitySummaryHint(palette p: UIThemePaletteBridge) -> some View {
        let hiddenModules: [String] = {
            var list: [String] = []
            if !state.controllers.isEmpty && !state.showPictureControlsInPanel { list.append("画面与控光") }
            if !state.showDisplayPowerInPanel { list.append("屏幕开关") }
            if state.showTopologyRebuildControl && !state.showTopologyRebuildInPanel { list.append("显示拓扑") }
            return list
        }()

        if !hiddenModules.isEmpty {
            HStack(spacing: p.spaceInline) {
                Image(systemName: "eye.slash")
                    .font(.system(size: 11, weight: .medium))
                    .foregroundStyle(p.secondary)
                Text("已隐藏\(hiddenModules.joined(separator: "、"))，可在「外观与主题」恢复")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(.horizontal, p.spaceInline)
        }
    }

    // MARK: - 协同 Tab (Per-Batch Gated P4b Controls with Clean P3/P4a Read-Only Fallback)

    @ViewBuilder
    private func synergyTabContent(palette p: UIThemePaletteBridge) -> some View {
        if !adapter.isPeerPageEnabled && !adapter.isKvmPageEnabled && !adapter.isClipFilesEnabled {
            // MIDISPLAY_UI_BATCHES=7: clean P3/P4a read-only summary + jump entries
            legacyP3SynergyReadOnlySummary(palette: p)
        } else {
            let transferSummary = adapter.transferQueueSummary()
            let peerConnected = summary.connected
            let peerName = state.peerLink.pairedPeer?.peerHostName ?? "未配对设备"
            let kvmStateText: String = {
                if state.kvmCursorLockedOnPeer { return "光标已锁定" }
                if state.kvmCrossingActive { return "跨屏已激活" }
                return peerConnected ? "待命" : "未连接"
            }()

            VStack(alignment: .leading, spacing: p.spaceRow) {
                // 1. Peer-02 (Batch 3 gated)
                if adapter.isPeerPageEnabled {
                    UIP4QuickPeerSummaryCard(state: state, adapter: adapter) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .peer),
                            fromQuickPanel: true
                        )
                    }
                } else {
                    UIBaseGroup(
                        title: "协同连接摘要",
                        subtitle: "在经典设置中管理连接"
                    ) {
                        VStack(alignment: .leading, spacing: p.spaceInline) {
                            UIBaseStatusReadout(
                                title: "协同连接",
                                valueText: peerConnected ? "已连接" : "未连接",
                                status: peerConnected ? .positive : .normal,
                                reason: peerName,
                                prominentNumber: false
                            )
                            UIBaseActionButton(
                                title: "打开多机协同设置",
                                systemImage: "rectangle.connected.to.line.below",
                                variant: .outlined,
                                compact: true
                            ) {
                                onDismiss?()
                                _ = adapter.navigate(
                                    to: UITransition.Route(page: .peer),
                                    fromQuickPanel: true
                                )
                            }
                        }
                    }
                }

                // 2. Peer-04 (Batch 4 gated)
                if adapter.isKvmPageEnabled {
                    UIP4KvmSessionControlCard(state: state, adapter: adapter, compact: true)
                } else {
                    UIBaseGroup(
                        title: "键鼠跨屏摘要",
                        subtitle: "在经典设置中管理键鼠共享"
                    ) {
                        VStack(alignment: .leading, spacing: p.spaceInline) {
                            UIBaseStatusReadout(
                                title: "键鼠跨屏",
                                valueText: kvmStateText,
                                status: state.kvmCrossingActive ? .positive : .normal,
                                reason: peerName,
                                prominentNumber: false
                            )
                            UIBaseActionButton(
                                title: "打开键鼠设置",
                                systemImage: "cursorarrow.and.square.on.square.dashed",
                                variant: .outlined,
                                compact: true
                            ) {
                                onDismiss?()
                                _ = adapter.navigate(
                                    to: UITransition.Route(page: .kvm),
                                    fromQuickPanel: true
                                )
                            }
                        }
                    }
                }

                // 3. File-01 / File-02 / File-05/06 (Batch 5 gated)
                if adapter.isClipFilesEnabled {
                    UIP4ClipboardShareSwitchCard(
                        state: state,
                        adapter: adapter,
                        isReadOnlySummary: false,
                        compact: true
                    )

                    UIP4ArmedFileIndexBanner(state: state, adapter: adapter, compact: true)

                    if !transferSummary.tasks.isEmpty || adapter.transferGuardNotice != nil {
                        UIP4TransferQueueCard(state: state, adapter: adapter, compact: true)
                    } else {
                        UIBaseSettingsRow(
                            title: "文件传输",
                            summary: "当前无活跃传输任务 · 点击管理接收目录与拖放说明",
                            systemImage: "arrow.up.arrow.down.circle",
                            isNavigable: true,
                            onOpen: {
                                onDismiss?()
                                _ = adapter.navigate(
                                    to: UITransition.Route(page: .files),
                                    fromQuickPanel: true
                                )
                            }
                        )
                    }
                } else {
                    UIBaseGroup(
                        title: "剪贴板与文件传输摘要",
                        subtitle: "在经典设置中管理文件传输"
                    ) {
                        VStack(alignment: .leading, spacing: p.spaceInline) {
                            UIBaseStatusReadout(
                                title: "正在传输",
                                valueText: "\(summary.transfers)",
                                unit: "项",
                                status: summary.transfers > 0 ? .positive : .normal,
                                reason: state.clipboardSync.isEnabled ? "共享已开启" : "共享已关闭",
                                prominentNumber: false
                            )
                            UIBaseActionButton(
                                title: "打开文件传输设置",
                                systemImage: "arrow.up.arrow.down.circle",
                                variant: .outlined,
                                compact: true
                            ) {
                                onDismiss?()
                                _ = adapter.navigate(
                                    to: UITransition.Route(page: .files),
                                    fromQuickPanel: true
                                )
                            }
                        }
                    }
                }

                // 4. 底部快捷入口：直达 .peer / .kvm / .files
                HStack(spacing: p.spaceInline) {
                    UIBaseActionButton(
                        title: "设备与连接",
                        systemImage: "rectangle.connected.to.line.below",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "前往控制中心设备与连接页"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .peer),
                            fromQuickPanel: true
                        )
                    }

                    UIBaseActionButton(
                        title: "键鼠共享",
                        systemImage: "cursorarrow.and.square.on.square.dashed",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "前往控制中心键鼠共享页"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .kvm),
                            fromQuickPanel: true
                        )
                    }

                    UIBaseActionButton(
                        title: "文件传输",
                        systemImage: "arrow.up.arrow.down.circle",
                        variant: .standard,
                        compact: true,
                        accessibilityHintText: "前往控制中心文件传输页"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .files),
                            fromQuickPanel: true
                        )
                    }
                }
            }
        }
    }

    private func legacyP3SynergyReadOnlySummary(palette p: UIThemePaletteBridge) -> some View {
        let peerConnected = summary.connected
        let peerName = state.peerLink.pairedPeer?.peerHostName ?? "未配对设备"
        let kvmStateText: String = {
            if state.kvmCursorLockedOnPeer {
                return "光标已锁定"
            }
            if state.kvmCrossingActive {
                return "跨屏已激活"
            }
            return peerConnected ? "待命" : "未连接"
        }()

        return UIBaseGroup(
            title: "多机协同状态",
            subtitle: "只读摘要 · 完整操作在控制中心"
        ) {
            VStack(alignment: .leading, spacing: p.spaceRow) {
                HStack(spacing: p.spaceInline) {
                    UIBaseStatusReadout(
                        title: "协同连接",
                        valueText: peerConnected ? "已连接" : "未连接",
                        status: peerConnected ? .positive : .normal,
                        reason: peerName,
                        prominentNumber: false
                    )
                    UIBaseStatusReadout(
                        title: "键鼠跨屏",
                        valueText: kvmStateText,
                        status: state.kvmCrossingActive ? .positive : .normal,
                        reason: "传输队列 \(summary.transfers) 项",
                        prominentNumber: false
                    )
                }

                HStack(spacing: p.spaceInline) {
                    UIBaseActionButton(
                        title: "打开排列与校准",
                        systemImage: "rectangle.on.rectangle.angled",
                        variant: .outlined,
                        compact: false,
                        accessibilityHintText: "前往控制中心的排列与校准页面"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .layout),
                            fromQuickPanel: true
                        )
                    }

                    UIBaseActionButton(
                        title: "打开多机协同",
                        systemImage: "rectangle.connected.to.line.below",
                        variant: .prominent,
                        compact: false,
                        accessibilityHintText: "前往控制中心的多机协同页面"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .peer),
                            fromQuickPanel: true
                        )
                    }
                }
            }
        }
    }

    // MARK: - 音频 Tab (Batch 6 Interactive Workbench with Clean P3 Read-Only Fallback)

    @ViewBuilder
    private func audioTabContent(palette p: UIThemePaletteBridge) -> some View {
        if adapter.isAudioPagesEnabled {
            UIP4QuickAudioTabView(
                state: state,
                adapter: adapter,
                onDismiss: onDismiss
            )
        } else {
            let outputCount = summary.outputs
            let activeOutputName = state.activeAudioOutput?.name
                ?? state.audioMixer.outputs.first(where: \.isDefaultSystemOutput)?.displayName
                ?? "系统默认输出"

            UIBaseGroup(
                title: "音频路由摘要",
                subtitle: state.showAudioMixerInPanel ? "只读摘要 · 完整混音在控制中心" : "已在面板隐藏音频混音模块"
            ) {
                VStack(alignment: .leading, spacing: p.spaceRow) {
                    UIBaseStatusReadout(
                        title: "可用音频输出",
                        valueText: "\(outputCount)",
                        unit: "台",
                        status: outputCount > 0 ? .positive : .unknown,
                        reason: activeOutputName,
                        prominentNumber: true
                    )

                    UIBaseActionButton(
                        title: "在控制中心打开音频路由",
                        systemImage: "waveform",
                        variant: .prominent,
                        compact: false,
                        accessibilityHintText: "前往控制中心的音频路由页面"
                    ) {
                        onDismiss?()
                        _ = adapter.navigate(
                            to: UITransition.Route(page: .audio),
                            fromQuickPanel: true
                        )
                    }
                }
            }
        }
    }

    // MARK: - Explicit Reachable Footer (Layout-04, E09, E10)

    private func footerBar(palette p: UIThemePaletteBridge) -> some View {
        VStack(alignment: .leading, spacing: p.spaceInline) {
            if state.hasTrackedDisabledSystemDisplay {
                Text("退出 MiDisplay 时将自动恢复由本应用软关闭的屏幕")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
            }

            HStack(spacing: p.spaceInline) {
                UIP4CalibrationEntryButton(
                    state: state,
                    adapter: adapter,
                    compact: true,
                    prominentWhenReady: false,
                    onBeforeStart: {
                        onDismiss?()
                    }
                )

                Spacer(minLength: p.spaceInline)

                UIBaseActionButton(
                    title: "退出 MiDisplay",
                    systemImage: "power",
                    variant: .destructive,
                    compact: true,
                    accessibilityHintText: "安全退出 MiDisplay 并自动恢复软关闭屏幕"
                ) {
                    onDismiss?()
                    NSApp.terminate(nil)
                }
            }
        }
        .padding(.top, 2)
    }
}

/// Presentation-only header, shared by the panel, Dock window and native rendering check.
struct UIP3QuickPanelHeader: View {
    let selection: UIP3Shell.QuickTab
    let onSelect: (UIP3Shell.QuickTab) -> Void
    let onRefresh: () -> Void
    let onOpenCenter: () -> Void
    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        VStack(alignment: .leading, spacing: p.spaceRow) {
            topHeaderBar(palette: p)
            tabBar()
        }
    }

    // MARK: - Shell-03 Top Header

    private func topHeaderBar(palette p: UIThemePaletteBridge) -> some View {
        HStack(alignment: .center, spacing: p.spaceInline) {
            Text("MiDisplay")
                .font(p.snapshot.common.typeBody.swiftUIFont(sizeOverride: 20, weightOverride: .bold))
                .foregroundStyle(p.ink)
                .lineLimit(1)
                .accessibilityAddTraits(.isHeader)

            Spacer(minLength: p.spaceInline)

            HStack(spacing: 4) {
                UIBaseActionButton(
                    title: "刷新",
                    systemImage: "arrow.clockwise",
                    variant: .standard,
                    usesFloatingMaterial: true,
                    iconOnly: true,
                    accessibilityHintText: "刷新所有显示器状态并保持当前选中屏幕"
                ) {
                    onRefresh()
                }
                .help("刷新")

                UIBaseActionButton(
                    title: "控制中心",
                    systemImage: "gearshape",
                    variant: .standard,
                    usesFloatingMaterial: true,
                    iconOnly: true,
                    accessibilityHintText: "在独立窗口打开控制中心"
                ) {
                    onOpenCenter()
                }
                .help("打开控制中心")
            }
        }
    }

    // MARK: - Shell-03 Fixed 3-Tab Navigation (Always Visible)

    private func tabBar() -> some View {
        let items = UIP3Shell.QuickTab.allCases.map { tab in
            UIBaseOptionItem(id: tab, title: tab.title, systemImage: tab.symbolName)
        }
        return UIBaseOptionGroup(
            items: items,
            mode: .single(
                selected: selection,
                onSelect: { tab in
                    onSelect(tab)
                }
            ),
            usesFloatingMaterial: true,
            height: 40
        )
        .accessibilityLabel("快捷面板分区")
    }
}
