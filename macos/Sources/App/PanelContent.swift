import SwiftUI
import AppKit
import Combine

/// 点击 Dock 图标时唤出的主控制窗口（复用与菜单栏一致的 PanelContent，底层铺设 Air 光感画布）
@MainActor
final class MainWindowController: NSObject, NSWindowDelegate {
    static let shared = MainWindowController()
    private var window: NSWindow?
    private weak var boundState: AppState?
    private var themeAppearanceCancellable: AnyCancellable?

    deinit {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
    }

    private func observeThemeAppearance(adapter: UITransitionAdapter?) {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
        guard let adapter else { return }
        themeAppearanceCancellable = adapter.themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self, weak adapter] _ in
                Task { @MainActor [weak self, weak adapter] in
                    guard let self, let adapter else { return }
                    self.syncWindowAppearance(adapter: adapter)
                }
            }
    }

    private func syncWindowAppearance(adapter: UITransitionAdapter?) {
        guard let window else { return }
        if let adapter {
            let targetName: NSAppearance.Name = (adapter.themeRuntime.resolvedMode == .dark) ? .darkAqua : .aqua
            if window.appearance?.name != targetName {
                window.appearance = NSAppearance(named: targetName)
            }
        } else if window.appearance != nil {
            window.appearance = nil
        }
    }

    func show(state: AppState) {
        boundState = state
        let p3Adapter: UITransitionAdapter? = {
            guard let adapter = MenuBarController.shared?.transition, adapter.isNewShellEnabled else {
                return nil
            }
            return adapter
        }()

        let rootView: AnyView
        if let adapter = p3Adapter {
            adapter.onQuickPanelOpened()
            rootView = AnyView(UIP3StandaloneWindowShell(state: state, adapter: adapter))
        } else {
            rootView = AnyView(PanelWindowShell(state: state))
        }

        if let window {
            observeThemeAppearance(adapter: p3Adapter)
            syncWindowAppearance(adapter: p3Adapter)
            window.contentView = NSHostingView(rootView: rootView)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            state.onPanelOpened()
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 380, height: 610),
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newWindow.minSize = NSSize(width: 376, height: 480)
        newWindow.maxSize = NSSize(width: 430, height: 860)
        newWindow.title = "MiDisplay"
        newWindow.titlebarAppearsTransparent = true
        newWindow.titleVisibility = .hidden
        newWindow.isMovableByWindowBackground = true
        newWindow.contentView = NSHostingView(rootView: rootView)
        newWindow.isReleasedWhenClosed = false
        newWindow.delegate = self
        newWindow.center()
        window = newWindow
        observeThemeAppearance(adapter: p3Adapter)
        syncWindowAppearance(adapter: p3Adapter)
        newWindow.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        state.onPanelOpened()
    }

    func windowWillClose(_ notification: Notification) {
        themeAppearanceCancellable?.cancel()
        themeAppearanceCancellable = nil
        if let adapter = MenuBarController.shared?.transition, adapter.isNewShellEnabled {
            adapter.cancelActiveBrightnessDrag(reason: .cancelled)
        }
        boundState?.onPanelClosed()
        boundState?.applyDockPolicy()
    }
}

private struct UIP3StandaloneWindowShell: View {
    @ObservedObject var state: AppState
    @ObservedObject var adapter: UITransitionAdapter
    @ObservedObject var themeRuntime: UIP3ThemeRuntime

    init(state: AppState, adapter: UITransitionAdapter) {
        self.state = state
        self.adapter = adapter
        self.themeRuntime = adapter.themeRuntime
    }

    var body: some View {
        ZStack {
            UIThemeAirBackdrop()
            ScrollView(showsIndicators: false) {
                UIP3QuickPanelView(
                    state: state,
                    adapter: adapter,
                    isStandaloneWindow: true,
                    onDismiss: nil
                )
            }
            .uiThemeSoftTopScrollEdge()
        }
        .environment(\.uiTheme, themeRuntime.renderContext)
    }
}

private struct PanelWindowShell: View {
    @ObservedObject var state: AppState

    var body: some View {
        // 独立窗口：全幅 Air 画布（铺满标题栏区域）+ 可滚动内容层；内容滚过顶部时柔和淡出
        ZStack {
            AirBackdrop()
            ScrollView(showsIndicators: false) {
                PanelContent(state: state, isStandaloneWindow: true)
            }
            .softTopScrollEdge()
        }
    }
}

// MARK: - 主控制面板（菜单栏弹窗与 Dock 主窗口共用）
// 两层永不混用：内容层 = 26 pt 连续圆角白卡 + 12 pt 同心内嵌瓷片（置于 Air 画布之上）；
// 玻璃层 = 顶部悬浮圆钮 / 多显示器分段胶囊（Liquid Glass）。
// 画布由宿主持有：菜单栏弹窗由 MenuBarPanelShell 铺设单一有界 AirBackdrop，独立窗口由 PanelWindowShell 铺设。

struct PanelContent: View {
    @ObservedObject var state: AppState
    var isStandaloneWindow: Bool = false

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let visibility = state.panelVisibility
        let panelSelections = state.allPanelSelections

        VStack(alignment: .leading, spacing: 12) {
            topHeaderBar

            if !state.clipboardSync.transfers.isEmpty {
                synergyTransferListSection(state.clipboardSync.transfers)
            }

            if state.peerLink.isConnected, let armed = state.clipboardSync.armedRemoteFileIndex {
                armedRemoteFileStrip(armed)
            }

            if panelSelections.count >= 2 {
                monitorSwitcher(selections: panelSelections)
            }

            switch state.activePanelSelection {
            case .smart(let smartId):
                if let controller = state.controllers.first(where: { $0.id == smartId }) {
                    MonitorPanelBody(
                        controller: controller,
                        showMultiMonitorSync: state.canSyncSwitchAllDisplays,
                        hasAnyOnlineMonitor: state.controllers.contains(where: \.online)
                            || state.externalControllers.contains(where: { $0.display.isActive && $0.backendKind == .ddc && $0.capabilities.supportsInputSwitch }),
                        showPictureControls: visibility.showPictureControls,
                        hideVolumeControl: visibility.showAudioMixer,
                        syncInputSwitch: $state.syncInputSwitchInPanel,
                        canRepairBleViaAdb: state.canRepairBluetoothAuthViaAdb(for: controller),
                        bleRepairState: state.bleRepairStates[controller.id],
                        onSwitchInput: { source in
                            state.setInputFromPanel(source, for: controller)
                        },
                        onOpenLocalNetwork: { state.openLocalNetworkSettings() },
                        onRestartAdb: { state.restartAdbServerAndRefresh() },
                        onRepairBleViaAdb: {
                            state.repairBluetoothAuthViaAdb(for: controller)
                        }
                    )
                    .id(controller.id)
                } else {
                    emptyStateCard
                }

            case .external(let displayId):
                if let ext = state.externalController(forDisplayId: displayId) {
                    ExternalDisplayPanelBody(
                        controller: ext,
                        peerMatch: state.peerLink.peerMatch(forDisplayKey: ext.displayKey),
                        peerConnected: state.peerLink.isConnected,
                        showMultiMonitorSync: state.canSyncSwitchAllDisplays,
                        hideVolumeControl: visibility.showAudioMixer,
                        syncInputSwitch: $state.syncInputSwitchInPanel,
                        onSwitchInputSpec: { spec in
                            if state.syncInputSwitchInPanel && state.canSyncSwitchAllDisplays {
                                state.syncSwitchAllDisplays(initiatedBy: ext, to: spec)
                            } else {
                                state.switchExternalDisplayInput(ext, to: spec)
                            }
                        }
                    )
                    .id(ext.id)
                } else {
                    emptyStateCard
                }

            case .builtin(let displayId):
                if let builtinDisplay = state.builtinNativeDisplays.first(where: { $0.id == displayId }) {
                    BuiltinDisplayPanelBody(
                        display: builtinDisplay,
                        brightness: state.builtinBrightnessPercent(for: displayId),
                        onSetBrightness: { pct in
                            state.setBuiltinDisplayBrightness(pct, for: displayId)
                        }
                    )
                    .id(displayId)
                } else {
                    emptyStateCard
                }

            case nil:
                emptyStateCard
            }

            if state.peerLink.isConnected && !state.peerLink.pullBackCandidates.isEmpty {
                peerDdcPullBackCard
            }

            if let relayNotice = state.peerLink.lastRelayNotice, !relayNotice.isEmpty {
                AirCard(padding: 10) {
                    Label(
                        relayNotice,
                        systemImage: state.peerLink.lastRelayNoticeIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill"
                    )
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(state.peerLink.lastRelayNoticeIsError ? palette.ember : palette.jade)
                    .fixedSize(horizontal: false, vertical: true)
                }
            }

            if visibility.showAudioMixer {
                AudioMixerDeckView(
                    coordinator: state.audioMixer,
                    onOpenAudioSettings: { state.openSettings(pane: .audio) }
                )
            }

            if visibility.showDisplayPowerSection {
                displayPowerCard(includeTopologyFooter: visibility.showTopologyInDisplayPowerCard)
            } else if visibility.showStandaloneTopologyCard {
                topologyRebuildCard
            }

            quietFooter
        }
        .padding(.horizontal, 16)
        .padding(.top, isStandaloneWindow ? 32 : 14)
        .padding(.bottom, 14)
        .frame(width: isStandaloneWindow ? nil : Self.popupWidth, alignment: .topLeading)
    }

    /// 菜单栏弹窗固定宽度（与 MenuBarController 的面板宽度保持一致）
    static let popupWidth: CGFloat = 376

    // MARK: - 顶部悬浮玻璃层（左：眉标 + 粗体标题；右：同一玻璃容器内的双圆钮）

    private var topHeaderBar: some View {
        let p = palette
        return HStack(alignment: .center, spacing: 10) {
            VStack(alignment: .leading, spacing: 2) {
                Text(headerEyebrow)
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.titanium)
                    .lineLimit(1)
                Text(headerTitle)
                    .font(.system(size: 22, weight: .bold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)
            }

            Spacer(minLength: 8)

            GlassControlGroup(spacing: 8) {
                GlassCircleButton(systemImage: "arrow.clockwise", label: "刷新状态并测速（⌘R）") {
                    state.refreshSystemDisplays()
                    switch state.activePanelSelection {
                    case .smart(let id):
                        if let current = state.controllers.first(where: { $0.id == id }) {
                            current.refresh()
                        } else {
                            state.refreshAll()
                        }
                    case .external(let displayId):
                        if let ext = state.externalController(forDisplayId: displayId) {
                            ext.refresh()
                        } else {
                            state.refreshAll()
                        }
                    case .builtin:
                        state.refreshBuiltinDisplayBrightness()
                    case nil:
                        state.refreshAll()
                    }
                }
                GlassCircleButton(systemImage: "gearshape", label: "打开设置（⌘,）") {
                    state.openSettings()
                }
            }
        }
        .padding(.horizontal, 2)
    }

    private var headerTitle: String {
        switch state.activePanelSelection {
        case .smart(let id):
            if let controller = state.controllers.first(where: { $0.id == id }) {
                return state.resolvedMonitorName(for: controller)
            }
        case .external(let displayId):
            if let ext = state.externalController(forDisplayId: displayId) {
                return ext.displayName
            }
        case .builtin(let displayId):
            if let display = state.builtinNativeDisplays.first(where: { $0.id == displayId }) {
                return display.name
            }
        case nil:
            break
        }
        return "MiDisplay"
    }

    private var headerEyebrow: String {
        let totalCount = state.allPanelSelections.count
        let prefix = totalCount >= 2 ? "\(totalCount) 台显示器 · " : ""
        switch state.activePanelSelection {
        case .smart(let id):
            if let controller = state.controllers.first(where: { $0.id == id }) {
                return prefix + controller.statusSummary
            }
        case .external(let displayId):
            if let ext = state.externalController(forDisplayId: displayId) {
                return prefix + ext.statusSummary
            }
        case .builtin:
            return prefix + DisplayControlTier.builtinDisplayServices.badgeLabel
        case nil:
            break
        }
        return "多显示器硬件控制"
    }

    // MARK: - 多显示器玻璃分段胶囊（一条 regular glass 轨道 + 实心墨黑选中胶囊，绝非蓝色）

    private func monitorSelectionBinding(fallback: AppState.PanelMonitorSelection) -> Binding<AppState.PanelMonitorSelection> {
        Binding(
            get: { state.activePanelSelection ?? fallback },
            set: { state.selectPanelMonitor($0) }
        )
    }

    private func monitorSwitcher(selections: [AppState.PanelMonitorSelection]) -> some View {
        let p = palette
        let fallback = selections.first ?? .smart(UUID())
        let iconOnly = selections.count >= 3

        return GlassSegmentedCapsule(
            selection: monitorSelectionBinding(fallback: fallback),
            options: selections,
            height: 38
        ) { item in
            let isOnline: Bool
            let isBuiltin: Bool
            let title: String
            switch item {
            case .smart(let id):
                let c = state.controllers.first(where: { $0.id == id })
                isOnline = c?.online ?? false
                isBuiltin = false
                title = c.map { state.resolvedMonitorName(for: $0) } ?? "显示器"
            case .external(let displayId):
                let ext = state.externalController(forDisplayId: displayId)
                isOnline = ext?.online ?? false
                isBuiltin = false
                title = ext?.displayName ?? "外接屏"
            case .builtin(let displayId):
                let disp = state.builtinNativeDisplays.first(where: { $0.id == displayId })
                isOnline = disp?.isActive ?? false
                isBuiltin = true
                title = disp?.name ?? "内置屏幕"
            }
            return HStack(spacing: 5) {
                Image(systemName: isOnline ? "circle.fill" : "circle.dashed")
                    .font(.system(size: 6, weight: .bold))
                    .foregroundStyle(isOnline ? p.jade : p.titanium2)
                MonitorOrientationIcon(
                    isBuiltin: isBuiltin,
                    isActive: isOnline,
                    size: iconOnly ? 15 : 14
                )
                if !iconOnly {
                    Text(title)
                        .lineLimit(1)
                        .truncationMode(.tail)
                }
            }
            .help("\(title)（\(isOnline ? "在线" : "离线")）")
            .accessibilityLabel("\(title)，\(isOnline ? "在线" : "离线")")
        }
    }

    // MARK: - 屏幕开关卡片（本机外接屏 + MacBook 内置屏）

    private func displayPowerCard(includeTopologyFooter: Bool) -> some View {
        let p = palette
        let activeCount = state.systemDisplays.filter(\.isActive).count
        let identityEntries = state.displayIdentityEntries
        let identityMapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: state.systemDisplays,
            monitors: identityEntries
        )

        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 6) {
                    HStack(spacing: 6) {
                        Text("屏幕开关")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("\(activeCount) / \(state.systemDisplays.count) 台开启")
                            .font(.system(size: 12.5, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                    }
                    Spacer(minLength: 4)
                    HStack(spacing: 6) {
                        if state.canSwapMonitorDisplayBindings {
                            Button {
                                state.swapMonitorDisplayBindings()
                            } label: {
                                Image(systemName: "arrow.left.arrow.right")
                                    .font(.system(size: 12, weight: .semibold))
                                    .foregroundStyle(p.ink.opacity(0.90))
                                    .frame(width: 28, height: 24)
                                    .background(p.tile, in: Capsule())
                                    .overlay {
                                        Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                                    }
                                    .contentShape(Capsule())
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("互换两台显示器屏幕对应关系")
                            .help("互换两台显示器屏幕对应关系")
                        }
                        if state.hasDisabledSystemDisplay && state.displayPowerSupported {
                            Button {
                                state.enableAllSystemDisplays()
                            } label: {
                                Image(systemName: "power")
                                    .font(.system(size: 12, weight: .semibold))
                                    .foregroundStyle(p.ink.opacity(0.90))
                                    .frame(width: 28, height: 24)
                                    .background(p.tile, in: Capsule())
                                    .overlay {
                                        Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                                    }
                                    .contentShape(Capsule())
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("全部开启")
                            .help("开启全部显示器")
                        }
                    }
                }

                VStack(spacing: 8) {
                    ForEach(state.systemDisplays) { display in
                        let isLastActive = display.isActive && !state.canDisableSystemDisplay(display.id)
                        let displayTitle = DisplayIdentityMapper.resolvedDisplayTitle(
                            for: display,
                            monitors: identityEntries,
                            mapping: identityMapping
                        )
                        AirInnerTile(radius: DS.innerTileRadius, padding: 8) {
                            HStack(spacing: 10) {
                                ZStack {
                                    RoundedRectangle(
                                        cornerRadius: DS.concentricRadius(outer: DS.innerTileRadius, inset: 8),
                                        style: .continuous
                                    )
                                        .fill(p.surface)
                                    MonitorOrientationIcon(
                                        isBuiltin: display.isBuiltin,
                                        isPortrait: display.isPortrait,
                                        rotationDegrees: display.rotationDegrees,
                                        isActive: display.isActive,
                                        size: 16
                                    )
                                    .foregroundStyle(display.isActive ? p.ink : p.titanium2)
                                }
                                .frame(width: 32, height: 32)

                                VStack(alignment: .leading, spacing: 2) {
                                    Text(displayTitle)
                                        .font(.system(size: 13.5, weight: .medium))
                                        .foregroundStyle(display.isActive ? p.ink : p.titanium)
                                        .lineLimit(1)
                                        .truncationMode(.middle)
                                    Text(display.subtitle)
                                        .font(.system(size: 12).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                        .lineLimit(1)
                                }

                                Spacer(minLength: 6)

                                InkToggle(
                                    isOn: Binding(
                                        get: { display.isActive },
                                        set: { enabled in
                                            state.setSystemDisplayEnabled(display.id, enabled: enabled)
                                        }
                                    ),
                                    useJadeWhenOn: false,
                                    isDisabled: !state.displayPowerSupported || isLastActive
                                )
                                .accessibilityLabel("\(displayTitle)屏幕开关")
                                .accessibilityValue(display.isActive ? "已开启" : "已关闭")
                                .help(
                                    isLastActive
                                        ? "至少需保留一台开启的显示器"
                                        : (display.isActive ? "关闭（断开）\(displayTitle)" : "开启（重连）\(displayTitle)")
                                )
                            }
                        }
                    }
                }

                if let error = state.displayPowerError {
                    Label(error, systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 12))
                        .foregroundStyle(p.ember)
                }

                if includeTopologyFooter {
                    topologyRebuildFooter(p)
                }
            }
        }
    }

    /// 当「屏幕开关」关闭但「显示拓扑」保持开启时，以独立卡片展示拓扑重建入口
    private var topologyRebuildCard: some View {
        let p = palette
        return AirCard {
            topologyRebuildContent(p)
        }
    }

    private func topologyRebuildFooter(_ p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Rectangle()
                .fill(p.hairline)
                .frame(height: 0.5)

            topologyRebuildContent(p)
        }
    }

    private func topologyRebuildContent(_ p: DS.Palette) -> some View {
        let phase = state.topologyRebuildPhase
        let isBusy = state.isTopologyRebuildBusy
        let hasMissingExternalDisplay = state.hasMissingExternalDisplay

        return VStack(alignment: .leading, spacing: 6) {
            HStack(alignment: .center, spacing: 8) {
                if state.isPreparingTopologyRebuild {
                    HStack(spacing: 6) {
                        ProgressView()
                            .controlSize(.small)
                        Text("正在探测显示器连接…")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.tail)
                    }
                } else if phase.isRunning {
                    HStack(spacing: 6) {
                        ProgressView()
                            .controlSize(.small)
                        Text(phase.statusText)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.tail)
                    }
                } else if phase == .succeeded {
                    Text(phase.statusText)
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.jade)
                        .lineLimit(1)
                        .truncationMode(.tail)
                } else if hasMissingExternalDisplay {
                    VStack(alignment: .leading, spacing: 1) {
                        Text("显示拓扑")
                            .font(.system(size: 12.5, weight: .medium))
                            .foregroundStyle(p.ink)
                        Text("检测到外接屏未就绪")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.ember)
                            .lineLimit(1)
                    }
                } else {
                    Text("显示拓扑")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                }

                Spacer(minLength: 6)

                Button {
                    state.rebuildDisplayTopology()
                } label: {
                    Group {
                        if isBusy {
                            ProgressView()
                                .controlSize(.small)
                                .scaleEffect(0.72)
                        } else {
                            Image(systemName: "arrow.triangle.2.circlepath")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(hasMissingExternalDisplay ? p.inkCapsuleText : p.ink.opacity(0.90))
                        }
                    }
                    .frame(width: 32, height: 26)
                    .background(
                        Capsule().fill(hasMissingExternalDisplay ? p.inkCapsuleFill : p.tile)
                    )
                    .overlay {
                        if !hasMissingExternalDisplay {
                            Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                        }
                    }
                    .contentShape(Capsule())
                }
                .buttonStyle(.plain)
                .disabled(isBusy)
                .accessibilityLabel("重建显示拓扑")
                .help("重建显示拓扑 · 重新握手唤醒未识别的外接显示器")
            }

            if case .failed(let reason) = phase, !isBusy {
                Text(reason)
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    // MARK: - 跨机剪贴板文件待粘贴条与实时传输进度卡（Layer 2 常驻）

    private func armedRemoteFileStrip(_ index: RemoteFileIndexPayload) -> some View {
        let p = palette
        let subtitle: String = {
            if index.hasDirectories {
                return "\(index.itemCount) 个项目（含文件夹）· 按 ⌘V 立即粘贴"
            }
            return "\(index.itemCount) 个文件 · \(TransferProgressSnapshot.formatByteCount(index.knownBytes)) · 按 ⌘V 粘贴"
        }()

        return AirCard(padding: 12) {
            VStack(alignment: .leading, spacing: 9) {
                HStack(alignment: .center, spacing: 9) {
                    AirIconWell(
                        systemImage: index.hasDirectories ? "folder" : "doc.on.clipboard",
                        size: 30,
                        iconSize: 13.5,
                        radius: 9
                    )

                    VStack(alignment: .leading, spacing: 1.5) {
                        Text("待粘贴跨机文件")
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(p.titanium)
                        Text(index.primaryDisplayTitle)
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }

                    Spacer(minLength: 6)

                    Button {
                        state.clipboardSync.clearArmedRemoteFiles()
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(p.titanium)
                            .frame(width: 22, height: 22)
                            .background(p.tile, in: Circle())
                    }
                    .buttonStyle(.plain)
                    .help("清除待粘贴文件索引")
                }

                HStack(alignment: .center, spacing: 8) {
                    Text(subtitle)
                        .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)

                    Spacer(minLength: 6)

                    Button("粘贴至默认目录") {
                        state.clipboardSync.pasteArmedFilesToDefaultDirectory()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
                }
            }
        }
    }

    @ViewBuilder
    private func synergyTransferListSection(_ transfers: [TransferProgressSnapshot]) -> some View {
        let cards = VStack(spacing: 8) {
            ForEach(transfers, id: \.transferId) { transfer in
                synergyTransferCard(transfer)
            }
        }
        if transfers.count > 4 {
            ScrollView(showsIndicators: true) {
                cards
            }
            .frame(maxHeight: 340)
        } else {
            cards
        }
    }

    private func synergyTransferCard(_ snap: TransferProgressSnapshot) -> some View {
        let p = palette
        return AirCard(padding: 12) {
            switch snap.phase {
            case .preparing, .active:
                VStack(alignment: .leading, spacing: 8) {
                    HStack(alignment: .center, spacing: 9) {
                        AirIconWell(
                            systemImage: snap.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc",
                            size: 30,
                            iconSize: 13.5,
                            radius: 9
                        )

                        VStack(alignment: .leading, spacing: 1.5) {
                            HStack(spacing: 6) {
                                Text(snap.displayTitleWithCount)
                                    .font(.system(size: 13.5, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                Spacer(minLength: 4)
                                if snap.manifestFinal {
                                    Text("\(snap.percentageInt)%")
                                        .font(.system(size: 12.5, weight: .bold).monospacedDigit())
                                        .foregroundStyle(p.jade)
                                }
                            }

                            HStack(spacing: 6) {
                                Text(snap.sizeSummaryText)
                                    .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                                    .lineLimit(1)
                                if let speed = snap.speedText {
                                    Text("· \(speed)")
                                        .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                }
                                if let eta = snap.etaText {
                                    Text("· \(eta)")
                                        .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                }
                            }
                            .lineLimit(1)
                        }
                    }

                    GeometryReader { geo in
                        let fillWidth = max(6, geo.size.width * CGFloat(snap.fraction))
                        ZStack(alignment: .leading) {
                            Capsule()
                                .fill(p.tile)
                            Capsule()
                                .fill(p.jade)
                                .frame(width: snap.manifestFinal ? fillWidth : max(28, fillWidth))
                        }
                    }
                    .frame(height: 5)

                    HStack(spacing: 6) {
                        Text(snap.direction.verbText)
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(p.titanium)
                        Spacer()
                        Button {
                            state.clipboardSync.pauseTransfer(transferId: snap.transferId)
                        } label: {
                            Label("暂停", systemImage: "pause.fill")
                                .font(.system(size: 11.5, weight: .semibold))
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                        .help("暂停传输")

                        Button {
                            state.clipboardSync.cancelTransfer(transferId: snap.transferId)
                        } label: {
                            Label("取消", systemImage: "xmark")
                                .font(.system(size: 11.5, weight: .semibold))
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                        .help("取消传输")
                    }
                }

            case .paused:
                VStack(alignment: .leading, spacing: 8) {
                    HStack(alignment: .center, spacing: 9) {
                        AirIconWell(
                            systemImage: snap.direction == .receiving ? "arrow.down.doc" : "arrow.up.doc",
                            size: 30,
                            iconSize: 13.5,
                            radius: 9
                        )
                        .opacity(0.72)

                        VStack(alignment: .leading, spacing: 1.5) {
                            HStack(spacing: 6) {
                                Text(snap.displayTitleWithCount)
                                    .font(.system(size: 13.5, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                Spacer(minLength: 4)
                                if snap.manifestFinal {
                                    Text("\(snap.percentageInt)%")
                                        .font(.system(size: 12.5, weight: .bold).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                }
                            }

                            Text("已暂停 · \(snap.sizeSummaryText)")
                                .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                    }

                    GeometryReader { geo in
                        let fillWidth = max(6, geo.size.width * CGFloat(snap.fraction))
                        ZStack(alignment: .leading) {
                            Capsule()
                                .fill(p.tile)
                            Capsule()
                                .fill(p.titanium.opacity(0.65))
                                .frame(width: snap.manifestFinal ? fillWidth : max(28, fillWidth))
                        }
                    }
                    .frame(height: 5)

                    HStack(spacing: 6) {
                        Text("已暂停")
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(p.titanium)
                        Spacer()
                        Button {
                            state.clipboardSync.resumeTransfer(transferId: snap.transferId)
                        } label: {
                            Label("继续", systemImage: "play.fill")
                                .font(.system(size: 11.5, weight: .semibold))
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 24))
                        .help("继续传输")

                        Button {
                            state.clipboardSync.cancelTransfer(transferId: snap.transferId)
                        } label: {
                            Label("取消", systemImage: "xmark")
                                .font(.system(size: 11.5, weight: .semibold))
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                        .help("取消传输")
                    }
                }

            case .completed:
                HStack(alignment: .center, spacing: 9) {
                    ZStack {
                        Circle()
                            .fill(p.jadeWash)
                            .frame(width: 30, height: 30)
                        Image(systemName: "checkmark")
                            .font(.system(size: 12.5, weight: .bold))
                            .foregroundStyle(p.jade)
                    }

                    VStack(alignment: .leading, spacing: 1.5) {
                        Text(
                            snap.isDropFallbackToDefault
                                ? (snap.fallbackNoticeTitle ?? "未识别落点目录，已存至默认目录")
                                : (snap.direction == .receiving ? "跨机文件接收完成" : "跨机文件发送完成")
                        )
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(p.jade)
                            .lineLimit(1)
                        Text("\(snap.title) · \(TransferProgressSnapshot.formatByteCount(snap.totalBytes))")
                            .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }

                    Spacer(minLength: 6)

                    if snap.direction == .receiving && (!snap.finalizedURLs.isEmpty || snap.destinationURL != nil) {
                        Button("在访达中显示") {
                            state.clipboardSync.revealCompletedFilesInFinder(transferId: snap.transferId)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                    }

                    Button {
                        state.clipboardSync.dismissTransfer(transferId: snap.transferId)
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(p.titanium)
                            .frame(width: 22, height: 22)
                    }
                    .buttonStyle(.plain)
                    .help("关闭提示")
                }

            case .failed(let reason):
                HStack(alignment: .center, spacing: 9) {
                    ZStack {
                        Circle()
                            .fill(p.emberWash)
                            .frame(width: 30, height: 30)
                        Image(systemName: "exclamationmark.triangle.fill")
                            .font(.system(size: 12.5, weight: .semibold))
                            .foregroundStyle(p.ember)
                    }

                    VStack(alignment: .leading, spacing: 1.5) {
                        Text(snap.title)
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                        Text(reason)
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(p.ember)
                            .fixedSize(horizontal: false, vertical: true)
                    }

                    Spacer(minLength: 6)

                    Button {
                        state.clipboardSync.dismissTransfer(transferId: snap.transferId)
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(p.titanium)
                            .frame(width: 22, height: 22)
                    }
                    .buttonStyle(.plain)
                    .help("关闭提示")
                }

            case .cancelled:
                EmptyView()
            }
        }
    }

    // MARK: - 极简克制的底部退出行

    private var peerDdcPullBackCard: some View {
        let p = palette
        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(spacing: 6) {
                    Text("双机接力切回")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Spacer()
                    PanelStatusPill(
                        icon: "link",
                        tooltip: state.peerLink.connectionStatusText,
                        isOnline: true
                    )
                }

                VStack(spacing: 8) {
                    ForEach(state.peerLink.pullBackCandidates) { match in
                        AirInnerTile(radius: DS.innerTileRadius, padding: 8) {
                            HStack(spacing: 8) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(match.local.displayName)
                                        .font(.system(size: 13, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                        .lineLimit(1)
                                    Text("当前位于 \(match.peerHostName)")
                                        .font(.system(size: 11.5))
                                        .foregroundStyle(p.titanium)
                                        .lineLimit(1)
                                }
                                Spacer(minLength: 6)
                                Button("切回本机 (经 \(match.peerHostName) 接力)") {
                                    state.pullBackDdcMonitorFromPeer(match)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                            }
                        }
                    }
                }
            }
        }
    }

    private var quietFooter: some View {
        let p = palette
        let canCalibrate = state.screenCalibration.canStartCalibration
        return HStack(spacing: 8) {
            Text("MiDisplay")
                .font(.system(size: 12, weight: .medium))
                .foregroundStyle(p.titanium2)

            Spacer()

            Button {
                if canCalibrate {
                    MenuBarController.shared?.closePanel()
                    state.screenCalibration.startCalibrationFromLocal()
                } else {
                    state.openSettings(pane: .monitors)
                }
            } label: {
                Image(systemName: "rectangle.split.2x1")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.ink.opacity(0.90))
                    .frame(width: 28, height: 24)
                    .background(p.tile, in: Capsule())
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                    }
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .accessibilityLabel("校准排列")
            .help(canCalibrate ? "校准多屏物理排列" : "前往「显示器与排列」查看屏幕布局")

            Button {
                NSApplication.shared.terminate(nil)
            } label: {
                Image(systemName: "power")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.titanium)
                    .frame(width: 28, height: 24)
                    .background(p.tile, in: Capsule())
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                    }
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .accessibilityLabel("退出 MiDisplay")
            .help("退出 MiDisplay（⌘Q）")
        }
        .padding(.horizontal, 4)
        .padding(.top, 2)
    }

    private var emptyStateCard: some View {
        let p = palette
        return AirCard(padding: 18) {
            VStack(alignment: .leading, spacing: 14) {
                HStack(spacing: 12) {
                    if let iconPath = Bundle.main.path(forResource: "AppIcon", ofType: "icns"),
                       let nsImage = NSImage(contentsOfFile: iconPath) {
                        Image(nsImage: nsImage)
                            .resizable()
                            .frame(width: 44, height: 44)
                    }
                    VStack(alignment: .leading, spacing: 3) {
                        Text("尚未检测到外接显示器")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("接入外接显示器即可即插即控亮度与音量，也可打开设置配置多机协同与智能屏。")
                            .font(.system(size: 12.5))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }

                let canOpenSettingsDirectly = Config.onboardingCompleted || state.permissionSnapshot.allGranted
                HStack(alignment: .center, spacing: 8) {
                    if canOpenSettingsDirectly && !state.permissionSnapshot.allGranted {
                        Button {
                            state.openOnboarding()
                        } label: {
                            HStack(spacing: 4) {
                                Text("补授权限（还差 \(state.permissionSnapshot.pendingCount) 项）")
                                Image(systemName: "chevron.right")
                                    .font(.system(size: 10, weight: .semibold))
                            }
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                            .padding(.vertical, 4)
                            .contentShape(Capsule())
                        }
                        .buttonStyle(.plain)
                        .help("查看或补授本地网络、蓝牙与辅助功能权限")
                    }
                    Spacer(minLength: 4)
                    Button {
                        if canOpenSettingsDirectly {
                            Config.onboardingCompleted = true
                            state.openSettings(pane: .monitors)
                        } else {
                            state.openOnboarding()
                        }
                    } label: {
                        Label(
                            canOpenSettingsDirectly ? "去设置显示器" : "开始设置引导",
                            systemImage: "arrow.right"
                        )
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 36))
                }
            }
        }
    }
}

// MARK: - 单台红米显示器控制卡片组

private struct MonitorPanelBody: View {
    @ObservedObject var controller: MonitorController
    let showMultiMonitorSync: Bool
    let hasAnyOnlineMonitor: Bool
    let showPictureControls: Bool
    let hideVolumeControl: Bool
    @Binding var syncInputSwitch: Bool
    let canRepairBleViaAdb: Bool
    let bleRepairState: AppState.BleRepairState?
    let onSwitchInput: (InputSource) -> Void
    let onOpenLocalNetwork: () -> Void
    let onRestartAdb: () -> Void
    let onRepairBleViaAdb: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @AppStorage("MonitorSwitch.expandPictureControls") private var expandPictureControls = false
    @State private var sliderValue: Double = 0
    @State private var dragging = false
    @State private var backlightSlider: Double = 1
    @State private var backlightDragging = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private struct SourceRow: Identifiable {
        let id: Int
        let items: [SourceItem]
    }

    /// 仅渲染当前显示器物理支持的输入源：3 项时采用单行 3 列等宽排布，其余按每行 2 项静态分组
    private var sourceRows: [SourceRow] {
        let items = controller.availableSourceItems
        if items.count == 3 {
            return [SourceRow(id: 0, items: items)]
        }
        return stride(from: 0, to: items.count, by: 2).map { start in
            SourceRow(id: start, items: Array(items[start..<min(start + 2, items.count)]))
        }
    }

    private var displayedBacklightValue: Int {
        if controller.isScreenOff && !backlightDragging {
            return 0
        }
        return Int(backlightSlider.rounded())
    }

    var body: some View {
        let p = palette
        VStack(alignment: .leading, spacing: 12) {
            if !controller.online && controller.adbNeedsLocalNetwork {
                localNetworkBanner(p)
            }

            if controller.profile.hasBluetooth && (controller.bluetoothStatus == .authFailed || bleRepairState != nil) {
                bluetoothAuthRepairBanner(p)
            }

            // 卡片 1：信号源（22 pt 白卡 + 10 pt 同心内嵌瓷片，选中态为墨黑）
            AirCard {
                VStack(alignment: .leading, spacing: 10) {
                    HStack(alignment: .center, spacing: 6) {
                        HStack(spacing: 6) {
                            Text("信号源")
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(p.ink)
                            if controller.online, controller.currentSource != nil {
                                Text(controller.currentSourceName)
                                    .font(.system(size: 12.5, weight: .medium))
                                    .foregroundStyle(p.titanium)
                            }
                        }
                        Spacer(minLength: 4)
                        if showMultiMonitorSync {
                            SyncInputCapsuleToggle(isOn: $syncInputSwitch)
                        }
                        PanelStatusPill(
                            icon: transportStatusIcon,
                            tooltip: shortStatusBadge,
                            isOnline: controller.online
                        )
                    }

                    // 静态排布（非 Lazy）：3 接口时单行 3 列等宽，其余 2 列分组，确保菜单栏弹窗离屏测高确定性准确
                    let canSwitch = controller.online || (showMultiMonitorSync && syncInputSwitch && hasAnyOnlineMonitor)
                    let rows = sourceRows
                    VStack(spacing: 8) {
                        ForEach(rows) { row in
                            HStack(spacing: 8) {
                                ForEach(row.items) { item in
                                    SourceTileButton(
                                        item: item,
                                        selected: controller.online && controller.currentSource == item.id,
                                        isSwitching: controller.online && controller.switchingTargetSource == item.id,
                                        isEnabled: canSwitch,
                                        compact: row.items.count >= 3,
                                        hostOS: controller.portHosts[item.id]
                                    ) {
                                        if let source = InputSource.from(sourceId: item.id) {
                                            onSwitchInput(source)
                                        } else {
                                            controller.switchSource(item.id)
                                        }
                                    }
                                }
                                if rows.count > 1 && row.items.count < 2 {
                                    Color.clear.frame(maxWidth: .infinity, maxHeight: 0)
                                }
                            }
                        }
                    }
                }
            }

            // 卡片 2：背光与音量（大号等宽数值作为主视觉 + 精密单色滑块）
            AirCard {
                VStack(spacing: 12) {
                    // 背光块
                    VStack(alignment: .leading, spacing: 8) {
                        HStack(alignment: .firstTextBaseline) {
                            Text("背光")
                                .font(.system(size: 13, weight: .medium))
                                .foregroundStyle(p.titanium)
                            Spacer()
                            HStack(alignment: .firstTextBaseline, spacing: 2) {
                                Text(controller.online ? "\(displayedBacklightValue)" : "—")
                                    .font(.system(size: 26, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(controller.online ? p.ink : p.titanium2)
                                if controller.online {
                                    Text("%")
                                        .font(.system(size: 12, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                }
                            }
                        }

                        HStack(spacing: 8) {
                            Image(systemName: "sun.min.fill")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium2)
                                .frame(width: 22)
                            PrecisionSlider(
                                value: $backlightSlider,
                                range: 1...100,
                                isEnabled: controller.online,
                                onPreview: { val in
                                    controller.previewBacklight(Int(val.rounded()))
                                }
                            ) { editing in
                                backlightDragging = editing
                                if editing {
                                    controller.beginBacklightDrag()
                                } else {
                                    controller.setBacklight(Int(backlightSlider.rounded()))
                                }
                            }
                            .accessibilityLabel("背光")
                            .accessibilityValue("\(displayedBacklightValue)%")
                            .onAppear {
                                if !backlightDragging { backlightSlider = max(1, controller.backlight) }
                            }
                            .onChange(of: controller.backlight) { polled in
                                if !backlightDragging { backlightSlider = max(1, polled) }
                            }
                            Image(systemName: "sun.max.fill")
                                .font(.system(size: 13))
                                .foregroundStyle(controller.online ? p.ink : p.titanium2)
                                .frame(width: 22)
                        }
                    }

                    if !hideVolumeControl {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)

                        // 音量块
                        VStack(alignment: .leading, spacing: 8) {
                            HStack(alignment: .firstTextBaseline) {
                                Text("音量")
                                    .font(.system(size: 13, weight: .medium))
                                    .foregroundStyle(p.titanium)
                                Spacer()
                                if controller.online && controller.isMuted {
                                    Text("静音")
                                        .font(.system(size: 15, weight: .semibold))
                                        .foregroundStyle(p.titanium)
                                } else {
                                    Text(controller.online ? "\(Int(sliderValue.rounded()))" : "—")
                                        .font(.system(size: 26, weight: .semibold).monospacedDigit())
                                        .foregroundStyle(controller.online ? p.ink : p.titanium2)
                                }
                            }

                            HStack(spacing: 8) {
                                Button {
                                    controller.toggleMute()
                                } label: {
                                    Image(systemName: volumeIcon)
                                        .font(.system(size: 12.5, weight: .medium))
                                        .foregroundStyle(controller.isMuted ? p.titanium2 : p.ink)
                                        .frame(width: 28, height: 28)
                                        .background(p.tile, in: Circle())
                                        .contentShape(Circle())
                                }
                                .buttonStyle(.plain)
                                .disabled(!controller.online)
                                .accessibilityLabel(controller.isMuted ? "取消静音" : "静音")
                                .help(controller.isMuted ? "取消静音" : "静音")

                                PrecisionSlider(
                                    value: $sliderValue,
                                    range: 0...max(controller.volumeMax, 1),
                                    isEnabled: controller.online,
                                    onPreview: { val in
                                        controller.previewVolume(Int(val.rounded()))
                                    }
                                ) { editing in
                                    dragging = editing
                                    if editing {
                                        controller.beginVolumeDrag()
                                    } else {
                                        controller.setVolume(Int(sliderValue.rounded()))
                                    }
                                }
                                .accessibilityLabel("音量")
                                .accessibilityValue("\(Int(sliderValue.rounded()))，最大 \(Int(controller.volumeMax))")
                                .onAppear {
                                    if !dragging { sliderValue = max(0, controller.volume) }
                                }
                                .onChange(of: controller.volume) { polled in
                                    if !dragging { sliderValue = max(0, polled) }
                                }
                                .onChange(of: controller.volumeRollbackRevision) { _ in
                                    dragging = false
                                    sliderValue = max(0, controller.volume)
                                }

                                Image(systemName: "speaker.wave.3.fill")
                                    .font(.system(size: 12))
                                    .foregroundStyle(controller.online && !controller.isMuted ? p.ink : p.titanium2)
                                    .frame(width: 22)
                            }
                        }
                    }
                }
            }

            // 卡片 3：画面与控光（默认收起，展开后为单色墨黑胶囊分段选择器；右键菜单栏可隐藏）
            if showPictureControls {
                pictureAndDimmingCard(p)
            }
        }
        .onDisappear {
            backlightDragging = false
            dragging = false
            controller.cancelActiveDrags()
        }
    }

    private func pictureAndDimmingCard(_ p: DS.Palette) -> some View {
        let summary = controller.online ? controller.pictureControlsSummary : ""

        return AirCard {
            VStack(alignment: .leading, spacing: 11) {
                Button {
                    if reduceMotion {
                        expandPictureControls.toggle()
                    } else {
                        withAnimation(.easeInOut(duration: 0.18)) {
                            expandPictureControls.toggle()
                        }
                    }
                } label: {
                    HStack(alignment: .center, spacing: 8) {
                        Text("画面与控光")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)

                        Spacer(minLength: 6)

                        if !summary.isEmpty {
                            Text(summary)
                                .font(.system(size: 12, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }

                        Image(systemName: "chevron.right")
                            .font(.system(size: 11, weight: .semibold))
                            .foregroundStyle(p.titanium2)
                            .rotationEffect(.degrees(expandPictureControls ? 90 : 0))
                            .frame(width: 14, height: 14)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("画面与控光")
                .accessibilityValue(
                    [expandPictureControls ? "已展开" : "已收起", summary]
                        .filter { !$0.isEmpty }
                        .joined(separator: "，")
                )

                if expandPictureControls {
                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)

                    VStack(alignment: .leading, spacing: 11) {
                        // 第 1 行：画面模式（标准 / 游戏 / 电影）+ HDR 徽标
                        VStack(alignment: .leading, spacing: 6) {
                            HStack(alignment: .center, spacing: 6) {
                                Text("画面模式")
                                    .font(.system(size: 12.5, weight: .medium))
                                    .foregroundStyle(p.titanium)

                                if controller.online && controller.isHdr {
                                    Text("HDR")
                                        .font(.system(size: 10, weight: .bold, design: .rounded))
                                        .tracking(0.4)
                                        .foregroundStyle(p.ink)
                                        .padding(.horizontal, 6)
                                        .padding(.vertical, 2)
                                        .background {
                                            Capsule()
                                                .fill(p.tile)
                                        }
                                        .overlay {
                                            Capsule()
                                                .strokeBorder(p.hairline, lineWidth: 0.75)
                                        }
                                        .accessibilityLabel("当前处于 HDR 信号模式")
                                }
                            }

                            HStack(spacing: 4) {
                                ForEach(PictureMode.allCases) { mode in
                                    PictureCapsuleOptionButton(
                                        title: mode.label,
                                        selected: controller.online && controller.pictureMode == mode,
                                        isEnabled: controller.online,
                                        accessibilityGroup: "画面模式"
                                    ) {
                                        controller.setPictureMode(mode)
                                    }
                                }
                            }
                            .padding(3)
                            .background {
                                Capsule()
                                    .fill(p.tile)
                            }
                            .overlay {
                                Capsule()
                                    .strokeBorder(p.hairline, lineWidth: 0.5)
                            }
                        }

                        // 第 2 行：精密控光（关 / 低 / 中 / 高）
                        VStack(alignment: .leading, spacing: 6) {
                            Text("精密控光")
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)

                            HStack(spacing: 4) {
                                ForEach(LocalDimmingLevel.allCases) { level in
                                    PictureCapsuleOptionButton(
                                        title: level.label,
                                        selected: controller.online && controller.localDimming == level,
                                        isEnabled: controller.online,
                                        accessibilityGroup: "精密控光"
                                    ) {
                                        controller.setLocalDimming(level)
                                    }
                                }
                            }
                            .padding(3)
                            .background {
                                Capsule()
                                    .fill(p.tile)
                            }
                            .overlay {
                                Capsule()
                                    .strokeBorder(p.hairline, lineWidth: 0.5)
                            }
                        }

                        if controller.online,
                           controller.activeTransport == .bluetooth,
                           let bleError = controller.bluetoothError {
                            Label(bleError, systemImage: "info.circle")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                    }
                }
            }
        }
    }

    private var shortStatusBadge: String {
        guard let active = controller.activeTransport else { return "离线" }
        let ms = controller.latencyText(for: active)
        return ms.isEmpty ? "\(active.displayName)在线" : "\(active.displayName) \(ms)"
    }

    private var transportStatusIcon: String {
        guard let active = controller.activeTransport else { return "bolt.slash" }
        switch active {
        case .bluetooth: return "antenna.radiowaves.left.and.right"
        case .adb: return "cable.connector"
        }
    }

    private func localNetworkBanner(_ p: DS.Palette) -> some View {
        AirCard(padding: 12) {
            VStack(alignment: .leading, spacing: 8) {
                Label("本地网络权限被拦截（No route to host），允许后点击重启 ADB 即可恢复。", systemImage: "network.slash")
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)
                HStack(spacing: 8) {
                    Button("打开本地网络设置", action: onOpenLocalNetwork)
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                    Button("重启 ADB", action: onRestartAdb)
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                }
            }
        }
    }

    private func bluetoothAuthRepairBanner(_ p: DS.Palette) -> some View {
        AirCard(padding: 12) {
            VStack(alignment: .leading, spacing: 8) {
                switch bleRepairState {
                case .repairing(let step):
                    HStack(spacing: 8) {
                        ProgressView()
                            .controlSize(.small)
                        Text(step)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.ink)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                case .succeeded(let deviceId):
                    Label(
                        "已通过 ADB 同步配对 Token（设备 ID \(Config.formatDeviceId(deviceId))），正在自动重连蓝牙…",
                        systemImage: "checkmark.circle.fill"
                    )
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.jade)
                    .fixedSize(horizontal: false, vertical: true)
                case .failed(let message):
                    Label(message, systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 12))
                        .foregroundStyle(p.ember)
                        .fixedSize(horizontal: false, vertical: true)
                    if canRepairBleViaAdb {
                        Button("通过 ADB 同步修复配对", action: onRepairBleViaAdb)
                            .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                    }
                case .none:
                    Label(
                        canRepairBleViaAdb
                            ? "蓝牙 Token 验证失败，可通过已配置的无线 ADB 将当前 Token 重新写入显示器并自动重连。"
                            : controller.bluetoothStatus.label,
                        systemImage: "exclamationmark.triangle.fill"
                    )
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)
                    if canRepairBleViaAdb {
                        Button("通过 ADB 同步修复配对", action: onRepairBleViaAdb)
                            .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                    }
                }
            }
        }
    }

    private var volumeIcon: String {
        if controller.isMuted || sliderValue <= 0 { return "speaker.slash.fill" }
        if sliderValue < controller.volumeMax * 0.4 { return "speaker.wave.1.fill" }
        return "speaker.wave.2.fill"
    }
}

/// 在线状态胶囊（图标优先 + 在线绿/灰点 + Hover 悬浮完整连接状态与延迟）
private struct PanelStatusPill: View {
    let icon: String
    let tooltip: String
    let isOnline: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        HStack(spacing: 5) {
            Image(systemName: icon)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(isOnline ? p.jade : p.titanium)
            Image(systemName: isOnline ? "circle.fill" : "circle.dashed")
                .font(.system(size: 6, weight: .bold))
                .foregroundStyle(isOnline ? p.jade : p.titanium2)
        }
        .padding(.horizontal, 8)
        .frame(height: 24)
        .background {
            Capsule()
                .fill(isOnline ? p.jadeWash : p.tile)
        }
        .fixedSize()
        .help(tooltip)
        .accessibilityLabel(tooltip)
    }
}

private struct SyncInputCapsuleToggle: View {
    @Binding var isOn: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button {
            isOn.toggle()
        } label: {
            Image(systemName: "rectangle.on.rectangle")
                .font(.system(size: 11.5, weight: .semibold))
                .foregroundStyle(isOn ? p.inkCapsuleText : p.titanium)
                .frame(width: 30, height: 24)
                .background {
                    Capsule()
                        .fill(isOn ? p.inkCapsuleFill : (hovering ? p.tileHover : p.tile))
                }
                .overlay {
                    if !isOn {
                        Capsule()
                            .strokeBorder(p.hairline, lineWidth: 0.75)
                    }
                }
                .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .fixedSize()
        .onHover { hovering = $0 }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: isOn)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        .accessibilityLabel("多屏同步切源")
        .accessibilityValue(isOn ? "已开启" : "已关闭")
        .help(isOn ? "多屏同步切换信号源（已开启 · 点击同步切换所有在线显示器）" : "多屏同步切换信号源（开启后一键同步切换所有在线显示器）")
    }
}

private func concisePortCode(for rawName: String, isUsbC: Bool = false) -> String {
    let trimmed = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
    let upper = trimmed.uppercased()
    if isUsbC || upper.contains("TYPE-C") || upper.contains("USB-C") || upper == "USBC" {
        return "C"
    }
    if upper.hasPrefix("DISPLAYPORT") {
        let suffix = trimmed.dropFirst("DisplayPort".count).trimmingCharacters(in: .whitespaces)
        return suffix.isEmpty ? "DP" : "DP \(suffix)"
    }
    return trimmed
}

private extension ConnectedHostOS {
    /// 面向用户的连接说明（`.help` / VoiceOver）
    var connectedHostDescription: String {
        switch self {
        case .mac: return "已连接 Mac"
        case .win: return "已连接 Windows"
        }
    }
}

private struct SourceTileButton: View {
    let item: SourceItem
    let selected: Bool
    var isSwitching: Bool = false
    let isEnabled: Bool
    var compact: Bool = false
    /// 该物理输入口当前连接的主机 OS（来自端口租约同步）；nil 时不显示任何标识
    var hostOS: ConnectedHostOS? = nil
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    private static func accessibilityValue(selected: Bool, isSwitching: Bool, hostOS: ConnectedHostOS?) -> String {
        [
            isSwitching ? "正在切换" : (selected ? "当前信号源" : nil),
            hostOS?.connectedHostDescription
        ]
        .compactMap { $0 }
        .joined(separator: "，")
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let isUsbC = item.id == 30 || item.name.uppercased().contains("USB") || item.name.uppercased().contains("TYPE-C")
        let portCode = concisePortCode(for: item.name, isUsbC: isUsbC)
        Button(action: action) {
            HStack(spacing: compact ? 5 : 7) {
                Image(systemName: isUsbC ? "cable.connector" : "display")
                    .font(.system(size: compact ? 12 : 13, weight: .medium))
                    .frame(width: compact ? 14 : 16)
                Text(portCode)
                    .font(.system(size: 12.5, weight: selected ? .semibold : .medium))
                    .lineLimit(1)
                    .minimumScaleFactor(0.85)
                Spacer(minLength: 0)
                if let hostOS {
                    HostOSLogo(
                        os: hostOS,
                        style: .micro,
                        tint: selected
                            ? p.inkCapsuleText.opacity(0.96)
                            : (isEnabled ? p.ink.opacity(0.86) : p.titanium2)
                    )
                    .accessibilityHidden(true)
                }
                if isSwitching {
                    MonochromeMiniSpinner(
                        tint: selected ? p.inkCapsuleText : p.ink,
                        reduceMotion: reduceMotion
                    )
                    .frame(width: 11, height: 11)
                    .accessibilityHidden(true)
                } else if selected {
                    Image(systemName: "checkmark")
                        .font(.system(size: 11, weight: .bold))
                }
            }
            .foregroundStyle(
                selected
                    ? p.inkCapsuleText
                    : (isEnabled ? p.ink : p.titanium2)
            )
            .padding(.horizontal, compact ? 9 : 11)
            .frame(maxWidth: .infinity)
            .frame(height: 40)
            .background {
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(
                        selected
                            ? p.inkCapsuleFill
                            : (hovering && isEnabled ? p.tileHover : p.tile)
                    )
            }
            .overlay {
                if !selected {
                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        .strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
            .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        }
        .buttonStyle(.plain)
        .disabled(!isEnabled)
        .onHover { hovering = $0 && isEnabled }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: selected)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        .accessibilityLabel("信号源 \(item.name)")
        .accessibilityValue(Self.accessibilityValue(selected: selected, isSwitching: isSwitching, hostOS: hostOS))
        .help(hostOS.map { "切换至 \(item.name)（\($0.connectedHostDescription)）" } ?? "切换至 \(item.name)")
    }
}

/// 单色微动效切源指示器（严格遵循单色规范，绝不使用系统蓝色，且适配浅/深色墨黑反相胶囊）
private struct MonochromeMiniSpinner: View {
    let tint: Color
    let reduceMotion: Bool
    @State private var rotating = false

    var body: some View {
        if reduceMotion {
            Circle()
                .fill(tint.opacity(0.75))
                .frame(width: 6, height: 6)
        } else {
            Circle()
                .trim(from: 0, to: 0.72)
                .stroke(tint, style: StrokeStyle(lineWidth: 1.6, lineCap: .round))
                .rotationEffect(.degrees(rotating ? 360 : 0))
                .onAppear {
                    withAnimation(.linear(duration: 0.75).repeatForever(autoreverses: false)) {
                        rotating = true
                    }
                }
        }
    }
}

private struct PictureCapsuleOptionButton: View {
    let title: String
    let selected: Bool
    let isEnabled: Bool
    let accessibilityGroup: String
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            Text(title)
                .font(.system(size: 12.5, weight: selected ? .semibold : .medium))
                .foregroundStyle(
                    selected
                        ? p.inkCapsuleText
                        : (isEnabled ? (hovering ? p.ink : p.titanium) : p.titanium2)
                )
                .frame(maxWidth: .infinity)
                .frame(height: 28)
                .background {
                    if selected {
                        Capsule()
                            .fill(p.inkCapsuleFill)
                    } else if hovering && isEnabled {
                        Capsule()
                            .fill(p.tileHover)
                    }
                }
                .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .disabled(!isEnabled)
        .onHover { hovering = $0 && isEnabled }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: selected)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        .accessibilityLabel("\(accessibilityGroup) \(title)")
        .accessibilityValue(selected ? "已选中" : "")
    }
}

// MARK: - Tier 0 内置屏 / Apple 原生控光控制卡片组

private struct BuiltinDisplayPanelBody: View {
    let display: SystemDisplayInfo
    let brightness: Int
    let onSetBrightness: (Int) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var brightnessSlider: Double = 50
    @State private var isDragging = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    var body: some View {
        let p = palette
        AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 8) {
                    Text("亮度")
                        .font(.system(size: 13, weight: .medium))
                        .foregroundStyle(p.titanium)

                    PanelStatusPill(
                        icon: "laptopcomputer",
                        tooltip: DisplayControlTier.builtinDisplayServices.badgeLabel,
                        isOnline: display.isActive
                    )

                    Spacer()

                    HStack(alignment: .firstTextBaseline, spacing: 2) {
                        Text("\(Int(brightnessSlider.rounded()))")
                            .font(.system(size: 26, weight: .semibold).monospacedDigit())
                            .foregroundStyle(p.ink)
                        Text("%")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                    }
                }

                HStack(spacing: 8) {
                    Image(systemName: "sun.min.fill")
                        .font(.system(size: 12))
                        .foregroundStyle(p.titanium2)
                        .frame(width: 22)

                    PrecisionSlider(
                        value: $brightnessSlider,
                        range: 0...100,
                        isEnabled: display.isActive,
                        onPreview: { val in
                            onSetBrightness(Int(val.rounded()))
                        }
                    ) { editing in
                        isDragging = editing
                        if !editing {
                            onSetBrightness(Int(brightnessSlider.rounded()))
                        }
                    }
                    .accessibilityLabel("内置屏亮度")
                    .accessibilityValue("\(Int(brightnessSlider.rounded()))%")
                    .onAppear {
                        brightnessSlider = Double(brightness)
                    }
                    .onChange(of: brightness) { updated in
                        if !isDragging {
                            brightnessSlider = Double(updated)
                        }
                    }

                    Image(systemName: "sun.max.fill")
                        .font(.system(size: 13))
                        .foregroundStyle(display.isActive ? p.ink : p.titanium2)
                        .frame(width: 22)
                }

                Text("原生 DisplayServices 控光 · 键盘亮度键由 macOS 原生响应，避免双重步进")
                    .font(.system(size: 11.5))
                    .foregroundStyle(p.titanium)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }
}

// MARK: - DDC/CI 硬件控制与软件调光外接屏控制卡片组

private struct ExternalDisplayPanelBody: View {
    @ObservedObject var controller: ExternalDisplayController
    var peerMatch: PeerMatchedDdcMonitor? = nil
    var peerConnected: Bool = false
    var showMultiMonitorSync: Bool = false
    var hideVolumeControl: Bool = false
    @Binding var syncInputSwitch: Bool
    var onSwitchInputSpec: ((DdcInputPortSpec) -> Void)? = nil

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var brightnessSlider: Double = 100
    @State private var brightnessDragging = false
    @State private var contrastSlider: Double = 50
    @State private var contrastDragging = false
    @State private var volumeSlider: Double = 50
    @State private var volumeDragging = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var displayedBrightness: Int {
        if controller.isScreenOff && !brightnessDragging {
            return 0
        }
        return Int(brightnessSlider.rounded())
    }

    private struct InputRow: Identifiable {
        let id: Int
        let items: [DdcInputSourceOption]
    }

    private var inputRows: [InputRow] {
        let items = controller.inputOptions
        if items.count == 3 {
            return [InputRow(id: 0, items: items)]
        }
        return stride(from: 0, to: items.count, by: 2).map { start in
            InputRow(id: start, items: Array(items[start..<min(start + 2, items.count)]))
        }
    }

    private var volumeIcon: String {
        if controller.isMuted || volumeSlider <= 0 { return "speaker.slash.fill" }
        if volumeSlider < 40 { return "speaker.wave.1.fill" }
        return "speaker.wave.2.fill"
    }

    private var shouldShowAlphaOverlayQuickToggle: Bool {
        controller.controlTier.isSoftwareDimming
            || controller.recommendsSoftwareOverlayFallback
            || !controller.alphaOverlayTriggerReasons.isEmpty
    }

    var body: some View {
        let p = palette
        VStack(alignment: .leading, spacing: 12) {
            if let error = controller.lastError, !error.isEmpty {
                AirCard(padding: 12) {
                    Label(error, systemImage: "exclamationmark.triangle.fill")
                        .font(.system(size: 12))
                        .foregroundStyle(p.ember)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            // DDC 模式且支持 VCP 0x60 切源时展示信号源切换卡片（软件调光模式下自动隐藏）
            if controller.backendKind == .ddc,
               controller.capabilities.supportsInputSwitch,
               !controller.inputOptions.isEmpty {
                inputSourceCard(p)
            }

            // 亮度、可选硬件对比度（VCP 0x12）与可选 DDC 音量卡片
            AirCard {
                VStack(spacing: 12) {
                    brightnessBlock(p)

                    if controller.supportsContrast {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)

                        contrastBlock(p)
                    }

                    if !hideVolumeControl && controller.backendKind == .ddc && controller.capabilities.supportsVolume {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)

                        volumeBlock(p)
                    }
                }
            }
        }
        .onDisappear {
            brightnessDragging = false
            contrastDragging = false
            volumeDragging = false
            controller.cancelActiveDrags()
        }
    }

    private func triggerInputSwitch(_ spec: DdcInputPortSpec) {
        if let onSwitchInputSpec {
            onSwitchInputSpec(spec)
        } else {
            controller.switchInputSource(to: spec)
        }
    }

    private var tierStatusIcon: String {
        switch controller.controlTier {
        case .builtinDisplayServices: return "laptopcomputer"
        case .smartMonitor: return "antenna.radiowaves.left.and.right"
        case .hardwareDdc: return "display"
        case .softwareGamma: return "sun.max"
        case .alphaOverlay: return "circle.lefthalf.filled"
        }
    }

    private var tierStatusTooltip: String {
        "\(controller.shortBadgeText) · \(controller.statusSummary)"
    }

    private func inputSourceCard(_ p: DS.Palette) -> some View {
        let rows = inputRows
        return AirCard {
            VStack(alignment: .leading, spacing: 10) {
                HStack(alignment: .center, spacing: 6) {
                    HStack(spacing: 6) {
                        Text("信号源")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        if let anchored = controller.anchoredInputLabel {
                            Text(concisePortCode(for: anchored))
                                .font(.system(size: 12.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                                .help("当前信号源：\(anchored)")
                        }
                    }
                    Spacer(minLength: 4)
                    if showMultiMonitorSync {
                        SyncInputCapsuleToggle(isOn: $syncInputSwitch)
                    }
                    PanelStatusPill(
                        icon: tierStatusIcon,
                        tooltip: tierStatusTooltip,
                        isOnline: controller.online
                    )
                }

                if peerConnected, let match = peerMatch, let peerPort = match.peerAnchoredVcp60 {
                    Button {
                        triggerInputSwitch(DdcInputPortSpec(value: peerPort))
                    } label: {
                        HStack(spacing: 8) {
                            Image(systemName: "arrow.left.arrow.right")
                                .font(.system(size: 12, weight: .semibold))
                            Text("切换至 \(match.peerHostName)")
                                .font(.system(size: 13, weight: .semibold))
                            Spacer()
                            Text(String(format: "0x%02X", peerPort))
                                .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                                .opacity(0.75)
                        }
                        .foregroundStyle(p.inkCapsuleText)
                        .padding(.horizontal, 12)
                        .frame(maxWidth: .infinity)
                        .frame(height: 36)
                        .background(p.inkCapsuleFill, in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .help("自动已识别对端端口 0x\(String(format: "%02X", peerPort))，点击一键切换至 \(match.peerHostName)")
                }

                VStack(spacing: 8) {
                    ForEach(rows) { row in
                        HStack(spacing: 8) {
                            ForEach(row.items) { option in
                                let peerTag: String? = (peerConnected && option.vcpOpcode == DdcVcpCode.inputSource && peerMatch?.peerAnchoredVcp60 == option.code)
                                    ? peerMatch?.peerHostName
                                    : nil
                                let isSelected = controller.currentInputSpec == option.spec
                                    || (controller.currentInputSpec == nil && option.vcpOpcode == DdcVcpCode.inputSource && controller.currentInputCode == option.code)
                                DdcInputTileButton(
                                    option: option,
                                    isSelected: isSelected,
                                    compact: row.items.count >= 3,
                                    peerHostLabel: peerTag
                                ) {
                                    triggerInputSwitch(option.spec)
                                }
                            }
                            if rows.count > 1 && row.items.count < 2 {
                                Color.clear.frame(maxWidth: .infinity, maxHeight: 0)
                            }
                        }
                    }
                }

                if peerConnected, let match = peerMatch {
                    Text("已连接 \(match.peerHostName) · 支持双向 DDC 接力切回")
                        .font(.system(size: 11.5))
                        .foregroundStyle(p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                } else {
                    Text("切离本机为单向切换；配对对端设备后可双向切回")
                        .font(.system(size: 11.5))
                        .foregroundStyle(p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private func brightnessBlock(_ p: DS.Palette) -> some View {
        let isHardwareTier = controller.controlTier == .hardwareDdc || controller.controlTier == .builtinDisplayServices
        return VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .center, spacing: 8) {
                Text("亮度")
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(p.titanium)

                PanelStatusPill(
                    icon: tierStatusIcon,
                    tooltip: tierStatusTooltip,
                    isOnline: isHardwareTier && controller.online
                )

                Spacer()

                HStack(alignment: .firstTextBaseline, spacing: 2) {
                    Text("\(displayedBrightness)")
                        .font(.system(size: 26, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.ink)
                    Text("%")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium)
                }
            }

            HStack(spacing: 8) {
                Image(systemName: "sun.min.fill")
                    .font(.system(size: 12))
                    .foregroundStyle(p.titanium2)
                    .frame(width: 22)

                PrecisionSlider(
                    value: $brightnessSlider,
                    range: 1...100,
                    isEnabled: controller.display.isActive,
                    onPreview: { val in
                        controller.previewBrightness(Int(val.rounded()))
                    }
                ) { editing in
                    brightnessDragging = editing
                    if editing {
                        controller.beginBrightnessDrag()
                    } else {
                        controller.setBrightness(Int(brightnessSlider.rounded()))
                    }
                }
                .accessibilityLabel("亮度")
                .accessibilityValue("\(displayedBrightness)%")
                .onAppear {
                    if !brightnessDragging { brightnessSlider = max(1, controller.brightness) }
                }
                .onChange(of: controller.brightness) { updated in
                    if !brightnessDragging { brightnessSlider = max(1, updated) }
                }

                Image(systemName: "sun.max.fill")
                    .font(.system(size: 13))
                    .foregroundStyle(controller.display.isActive ? p.ink : p.titanium2)
                    .frame(width: 22)
            }

            if shouldShowAlphaOverlayQuickToggle {
                HStack(alignment: .center, spacing: 8) {
                    VStack(alignment: .leading, spacing: 1) {
                        Text(controller.isUsingAlphaOverlay ? "当前使用 Tier 4 软件遮罩" : "可切换 Tier 4 软件遮罩")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(p.ink)
                        if !controller.alphaOverlayTriggerReasons.isEmpty {
                            Text(controller.alphaOverlayTriggerReasons.map(\.summaryText).joined(separator: " · "))
                                .font(.system(size: 11))
                                .foregroundStyle(p.titanium)
                                .lineLimit(1)
                        }
                    }

                    Spacer(minLength: 6)

                    Button(controller.isUsingAlphaOverlay ? "退出遮罩" : "切换遮罩") {
                        controller.setForceAlphaOverlay(!controller.isUsingAlphaOverlay)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                    .help(controller.isUsingAlphaOverlay ? "恢复硬件 DDC 或软件 Gamma 调光" : "启用点击穿透黑色 Alpha 遮罩调暗（适合 HDR 或硬件调光异常）")
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 7)
                .background(p.tile, in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
                .overlay {
                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        .strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
        }
    }

    private func contrastBlock(_ p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .firstTextBaseline) {
                Text("对比度")
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(p.titanium)
                Spacer()
                HStack(alignment: .firstTextBaseline, spacing: 2) {
                    Text("\(Int(contrastSlider.rounded()))")
                        .font(.system(size: 22, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.ink)
                    Text("%")
                        .font(.system(size: 11.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                }
            }

            HStack(spacing: 8) {
                Image(systemName: "circle.lefthalf.filled")
                    .font(.system(size: 12))
                    .foregroundStyle(p.titanium2)
                    .frame(width: 22)

                PrecisionSlider(
                    value: $contrastSlider,
                    range: 0...100,
                    isEnabled: controller.display.isActive,
                    onPreview: { val in
                        controller.previewContrast(Int(val.rounded()))
                    }
                ) { editing in
                    contrastDragging = editing
                    if editing {
                        controller.beginContrastDrag()
                    } else {
                        controller.setContrast(Int(contrastSlider.rounded()))
                    }
                }
                .accessibilityLabel("对比度")
                .accessibilityValue("\(Int(contrastSlider.rounded()))%")
                .onAppear {
                    if !contrastDragging { contrastSlider = min(max(controller.contrast, 0), 100) }
                }
                .onChange(of: controller.contrast) { updated in
                    if !contrastDragging { contrastSlider = min(max(updated, 0), 100) }
                }

                Image(systemName: "circle.righthalf.filled")
                    .font(.system(size: 12))
                    .foregroundStyle(controller.display.isActive ? p.ink : p.titanium2)
                    .frame(width: 22)
            }
        }
    }

    private func volumeBlock(_ p: DS.Palette) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .firstTextBaseline) {
                Text("音量")
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(p.titanium)
                Spacer()
                if controller.isMuted {
                    Text("静音")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(p.titanium)
                } else {
                    Text("\(Int(volumeSlider.rounded()))")
                        .font(.system(size: 26, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.ink)
                }
            }

            HStack(spacing: 8) {
                Button {
                    controller.toggleMute()
                } label: {
                    Image(systemName: volumeIcon)
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(controller.isMuted ? p.titanium2 : p.ink)
                        .frame(width: 28, height: 28)
                        .background(p.tile, in: Circle())
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel(controller.isMuted ? "取消静音" : "静音")
                .help(controller.isMuted ? "取消静音" : "静音")

                PrecisionSlider(
                    value: $volumeSlider,
                    range: 0...100,
                    isEnabled: controller.display.isActive,
                    onPreview: { val in
                        controller.previewVolume(Int(val.rounded()))
                    }
                ) { editing in
                    volumeDragging = editing
                    if editing {
                        controller.beginVolumeDrag()
                    } else {
                        controller.setVolume(Int(volumeSlider.rounded()))
                    }
                }
                .accessibilityLabel("音量")
                .accessibilityValue("\(Int(volumeSlider.rounded()))")
                .onAppear {
                    if !volumeDragging { volumeSlider = max(0, controller.volume) }
                }
                .onChange(of: controller.volume) { updated in
                    if !volumeDragging { volumeSlider = max(0, updated) }
                }

                Image(systemName: "speaker.wave.3.fill")
                    .font(.system(size: 12))
                    .foregroundStyle(!controller.isMuted ? p.ink : p.titanium2)
                    .frame(width: 22)
            }
        }
    }
}

private struct DdcInputTileButton: View {
    let option: DdcInputSourceOption
    let isSelected: Bool
    var compact: Bool = false
    var peerHostLabel: String? = nil
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let isUsbC = option.label.uppercased().contains("USB") || option.label.uppercased().contains("TYPE-C")
        let portCode = concisePortCode(for: option.label, isUsbC: isUsbC)
        Button(action: action) {
            HStack(spacing: compact ? 5 : 7) {
                Image(systemName: isUsbC ? "cable.connector" : "display")
                    .font(.system(size: compact ? 11.5 : 12.5, weight: .medium))
                    .frame(width: compact ? 14 : 16)
                Text(portCode)
                    .font(.system(size: 12.5, weight: isSelected ? .semibold : .medium))
                    .lineLimit(1)
                    .minimumScaleFactor(0.82)
                Spacer(minLength: 0)
                if peerHostLabel != nil {
                    HostOSLogo(
                        os: .win,
                        style: .micro,
                        tint: isSelected ? p.inkCapsuleText.opacity(0.95) : p.ink.opacity(0.84)
                    )
                    .accessibilityHidden(true)
                }
                if option.isAnchoredLocal {
                    Image(systemName: "checkmark")
                        .font(.system(size: 10.5, weight: .bold))
                }
            }
            .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
            .padding(.horizontal, compact ? 9 : 11)
            .frame(maxWidth: .infinity)
            .frame(height: 38)
            .background {
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(isSelected ? p.inkCapsuleFill : (hovering ? p.tileHover : p.tile))
            }
            .overlay {
                if !isSelected {
                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        .strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
            .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: isSelected)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        .accessibilityLabel("信号源 \(option.label)（\(option.hexCodeString)）")
        .accessibilityValue(option.isAnchoredLocal ? "本机当前输入口" : "")
        .help(
            peerHostLabel.map { "切换至 \(option.label)（已连接 \($0) · VCP 0x60 = \(option.hexCodeString)）" }
                ?? "切换至 \(option.label)（VCP 0x60 = \(option.hexCodeString)）"
        )
    }
}
