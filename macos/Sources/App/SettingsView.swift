import SwiftUI
import AppKit
import UniformTypeIdentifiers

enum SettingsPane: String, CaseIterable, Identifiable {
    case monitors
    case synergy
    case general

    var id: String { rawValue }

    var title: String {
        switch self {
        case .monitors: return "显示器与排列"
        case .synergy: return "多机协同"
        case .general: return "通用与快捷键"
        }
    }

    var windowTitle: String {
        switch self {
        case .monitors: return "MiDisplay — 显示器与排列"
        case .synergy: return "MiDisplay — 多机协同"
        case .general: return "MiDisplay — 通用与快捷键"
        }
    }
}

@MainActor
final class SettingsPanelController: NSObject, NSWindowDelegate {
    static let shared = SettingsPanelController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    private static let windowSize = NSSize(width: 780, height: 640)

    func show(state: AppState) {
        boundState = state
        let view = SettingsView(state: state) { [weak self] pane in
            self?.window?.title = pane.windowTitle
        }
        if let window {
            window.setContentSize(Self.windowSize)
            window.contentView = NSHostingView(rootView: view)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(origin: .zero, size: Self.windowSize),
            styleMask: [.titled, .closable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newWindow.title = SettingsPane.monitors.windowTitle
        newWindow.titlebarAppearsTransparent = true
        newWindow.titleVisibility = .hidden
        newWindow.isMovableByWindowBackground = true
        newWindow.contentView = NSHostingView(rootView: view)
        newWindow.isReleasedWhenClosed = false
        newWindow.delegate = self
        newWindow.center()
        newWindow.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        window = newWindow
    }

    func windowWillClose(_ notification: Notification) {
        boundState?.setSettingsVisible(false)
        boundState?.stopBleDiscovery()
        boundState?.applyDockPolicy()
    }
}

// MARK: - 屏幕草稿状态模型

private enum ScreenSidebarSelection: Equatable {
    case display(CGDirectDisplayID)
    case ddcDisplay(CGDirectDisplayID)
    case offlineMonitor(UUID)
}

private enum ScreenAdbVisualState: Equatable {
    case off
    case unverified
    case connecting
    case connected
    case failed
}

private enum ScreenBleSetupMode: Equatable {
    case none
    case auto
    case manual
}

private struct ScreenDraftState: Equatable {
    var customName: String = ""
    var adbEnabled: Bool = false
    var adbIp: String = ""
    var adbState: ScreenAdbVisualState = .off
    var adbMessage: String?
    var adbNeedsLocalNetwork: Bool = false
    var bleEnabled: Bool = false
    var blePaired: Bool = false
    var bleMode: ScreenBleSetupMode = .none
    var bleProvisioning: Bool = false
    var bleDeviceId: String = ""
    var bleToken: String = ""
    var blePeripheralUUID: UUID?
    var bleStatus: String?
    var bleStatusIsError: Bool = false
}

// MARK: - 设置主视图

struct SettingsView: View {
    @ObservedObject var state: AppState
    let onPaneChange: (SettingsPane) -> Void

    @AppStorage("MonitorSwitch.lastSettingsPane") private var savedPaneRaw = SettingsPane.monitors.rawValue
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var selection: ScreenSidebarSelection?
    @State private var draftsByDisplayId: [CGDirectDisplayID: ScreenDraftState] = [:]
    /// 「无线在线 / 未接视频线」显示器卡片的名称与 ADB 地址编辑草稿（回车或关窗时落盘）
    @State private var offlineNameDrafts: [UUID: String] = [:]
    @State private var offlineAdbIpDrafts: [UUID: String] = [:]
    @State private var unassignedIps: [String] = []
    @State private var explicitlyUnboundIps: Set<String> = []
    @State private var dropTargetedDisplayId: CGDirectDisplayID?
    @State private var showBleMenu = false
    @State private var confirmDeleteOfflineId: UUID?
    @State private var showSmartMonitorConnectSection = false

    private var mergedDiscoveredAdbAddresses: [String] {
        var seen = Set<String>()
        var result: [String] = []
        for raw in state.discoveredAdbDevices + state.lanDiscoveredAddresses {
            let normalized = Config.normalize(raw) ?? raw
            if seen.insert(normalized).inserted {
                result.append(normalized)
            }
        }
        return result
    }

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
    }

    private var activePane: SettingsPane {
        SettingsPane(rawValue: savedPaneRaw) ?? .monitors
    }

    private var activePaneBinding: Binding<SettingsPane> {
        Binding(
            get: { activePane },
            set: { pane in
                savedPaneRaw = pane.rawValue
                onPaneChange(pane)
            }
        )
    }

    /// 白名单智能显示器（创建 IP 槽位 / 参与 IP 绑定与无线 ADB/BLE 配置）
    private var configurableExternalDisplays: [SystemDisplayInfo] {
        state.systemDisplays.filter { !$0.isBuiltin && $0.isSmartMonitor }
    }

    /// 非智能物理外接显示器（支持 DDC/CI 硬件控制与软件调光模式配置）
    private var ddcConfigurableExternalDisplays: [SystemDisplayInfo] {
        state.systemDisplays.filter { $0.isPhysicalExternal && !$0.isSmartMonitor }
    }

    /// 已保存配置的 ADB 地址：这些 IP 不得再泄漏进「待分配 IP」
    private var reservedAdbAddresses: Set<String> {
        Set(state.controllers.compactMap { $0.profile.hasAdb ? $0.profile.adb.normalizedAddress : nil })
    }

    private var selectedExternalDisplay: SystemDisplayInfo? {
        if case .display(let id) = selection {
            return configurableExternalDisplays.first(where: { $0.id == id })
        }
        return nil
    }

    private var selectedDdcExternalController: ExternalDisplayController? {
        if case .ddcDisplay(let id) = selection {
            return state.externalController(forDisplayId: id)
        }
        return nil
    }

    private var selectedOfflineController: MonitorController? {
        if case .offlineMonitor(let id) = selection {
            return state.offlineControllers.first(where: { $0.id == id })
        }
        return nil
    }

    var body: some View {
        ZStack {
            AirBackdrop(showAmbientGlow: false, ignoresSafeArea: true)

            Group {
                switch activePane {
                case .monitors:
                    monitorsPaneView
                case .synergy:
                    PeerSettingsView(
                        state: state,
                        peerLink: state.peerLink,
                        onOpenMonitorsArrangement: {
                            activePaneBinding.wrappedValue = .monitors
                        }
                    )
                case .general:
                    generalPaneView
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .safeAreaInset(edge: .top, spacing: 0) {
                topHeaderBar
            }
        }
        .tint(palette.ink)
        .frame(width: 780, height: 640)
        .onAppear {
            onPaneChange(activePane)
            state.refreshVolumeKeyCapture()
            state.refreshSystemDisplays()
            state.refreshLaunchAtLoginStatus()
            syncDraftsAndSelection(reconcileDiscovered: true)
            let hasSmartMonitor = !state.controllers.isEmpty || state.systemDisplays.contains(where: \.isSmartMonitor)
            if hasSmartMonitor {
                state.refreshAdbDevices()
                if state.lanDiscoveredAddresses.isEmpty {
                    state.scanLanForAdbMonitors()
                }
            }
        }
        .onChange(of: state.systemDisplays) { _ in
            syncDraftsAndSelection(reconcileDiscovered: true)
        }
        .onChange(of: mergedDiscoveredAdbAddresses) { _ in
            reconcileDiscoveredIpsIntoDrafts()
        }
        .onChange(of: state.controllers.count) { _ in
            syncDraftsAndSelection(reconcileDiscovered: false)
        }
        .onDisappear {
            flushUnsavedDrafts()
            state.stopBleDiscovery()
        }
    }

    // MARK: - 顶部悬浮玻璃标题栏（透明底、无硬分割线，内容层在其下方贯通滚动）

    private var topHeaderBar: some View {
        let p = palette
        let headerTitle = activePane.title
        return HStack(alignment: .center, spacing: 12) {
            Text(headerTitle)
                .font(.system(size: 22, weight: .bold))
                .foregroundStyle(p.ink)

            Spacer(minLength: 12)

            GlassSegmentedCapsule(
                selection: activePaneBinding,
                options: SettingsPane.allCases,
                height: 36
            ) { pane in
                pane.title
            }
            .frame(width: 344)

            GlassControlGroup(spacing: 8) {
                if activePane == .monitors {
                    GlassCircleButton(
                        systemImage: "arrow.clockwise",
                        label: state.isScanningLan ? "正在扫描局域网设备" : "刷新屏幕与扫描 IP",
                        size: 36,
                        isActive: state.isScanningLan
                    ) {
                        guard !state.isScanningLan else { return }
                        reconcileDiscoveredIpsIntoDrafts()
                        state.refreshSystemDisplays()
                        state.refreshAdbDevices()
                        state.scanLanForAdbMonitors()
                    }
                } else if activePane == .synergy {
                    GlassCircleButton(
                        systemImage: "arrow.clockwise",
                        label: "扫描附近设备",
                        size: 36,
                        isActive: state.peerLink.isScanning
                    ) {
                        state.refreshSystemDisplays()
                        state.peerLink.scanNow()
                    }
                } else {
                    GlassCircleButton(
                        systemImage: "arrow.down.circle",
                        label: state.isCheckingForUpdates ? "正在检查更新" : "检查更新",
                        size: 36,
                        isActive: state.isCheckingForUpdates
                    ) {
                        guard !state.isCheckingForUpdates else { return }
                        state.checkForUpdates()
                    }
                }

                GlassCircleButton(
                    systemImage: "checkmark.shield",
                    label: "系统权限引导",
                    size: 36
                ) {
                    state.openOnboarding()
                }
            }
        }
        .padding(.top, 28)
        .padding(.bottom, 12)
        .padding(.horizontal, 20)
        .background {
            // 毛玻璃底衬：杜绝下方卡片上滚时文字穿透标题栏重叠
            Rectangle()
                .fill(.ultraThinMaterial)
                .ignoresSafeArea(edges: .top)
        }
        .overlay(alignment: .bottom) {
            Rectangle()
                .fill(p.hairline)
                .frame(height: 0.5)
        }
    }

    // MARK: - 页签 1：显示器与排列（4A 融合画布 + 左栏屏幕列表 + 右栏详情）

    private var monitorsPaneView: some View {
        ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: 14) {
                UnifiedArrangementCanvasCard(
                    peerLink: state.peerLink,
                    calibration: state.screenCalibration
                )

                localSeamWarpCard

                HStack(alignment: .top, spacing: 14) {
                    screenSidebarCard
                        .frame(width: 272)

                    Group {
                        if let display = selectedExternalDisplay {
                            detailStack(for: display)
                        } else if let ddcController = selectedDdcExternalController {
                            ExternalDisplaySettingsDetailView(
                                controller: ddcController,
                                peerMatch: state.peerLink.peerMatch(forDisplayKey: ddcController.displayKey),
                                peerConnected: state.peerLink.isConnected,
                                manualDiagonalInches: state.manualDiagonalInches(forDisplayKey: ddcController.displayKey),
                                onUpdateManualDiagonalInches: { inches in
                                    state.setManualDiagonalInches(inches, forDisplayKey: ddcController.displayKey)
                                },
                                onSwitchInput: { code in
                                    state.switchExternalDisplayInput(ddcController, to: code)
                                },
                                onSwitchInputSpec: { spec in
                                    state.switchExternalDisplayInput(ddcController, to: spec)
                                },
                                onPullBackViaPeer: { match in
                                    state.pullBackDdcMonitorFromPeer(match)
                                },
                                onCopyDiagnosticReport: {
                                    _ = state.copySanitizedCompatibilityReportToPasteboard()
                                }
                            )
                            .id(ddcController.id)
                        } else if let offline = selectedOfflineController {
                            offlineMonitorDetailStack(for: offline)
                        } else {
                            noExternalDisplayCard
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .topLeading)
                }
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 22)
        }
        .softTopScrollEdge()
    }

    private var localSeamWarpCard: some View {
        let p = palette
        return AirCard(padding: 12) {
            HStack(alignment: .center, spacing: 12) {
                AirIconWell(systemImage: "arrow.left.and.right", size: 30, iconSize: 13.5, radius: 9)

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 6) {
                        Text("本地异构 PPI 接缝重映射")
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(p.ink)

                        if state.isLocalSeamWarpRecommended {
                            Text("推荐开启 · PPI 差 > 5%")
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(p.jade)
                                .padding(.horizontal, 7)
                                .padding(.vertical, 2)
                                .background(p.jadeWash, in: Capsule())
                        }
                    }

                    Text("跨不同尺寸或缩放比例的本机屏幕边界时，按物理毫米平滑映射光标高度；多机 Soft KVM 穿越时自动静默让位")
                        .font(.system(size: 11.5))
                        .foregroundStyle(p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                }

                Spacer(minLength: 10)

                InkToggle(isOn: $state.localSeamWarpEnabled)
                    .accessibilityLabel("本地异构 PPI 接缝重映射")
            }
        }
    }

    // MARK: - 左栏：「屏幕」列表 + 可拖拽 IP + 条件显示「待分配 IP」

    private var screenSidebarCard: some View {
        let p = palette
        let offlineMonitors = state.offlineControllers
        let externalCount = configurableExternalDisplays.count + ddcConfigurableExternalDisplays.count
        let hasSmartMonitor = !state.controllers.isEmpty || state.systemDisplays.contains(where: \.isSmartMonitor)
        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 8) {
                    AirSectionHeader(
                        title: "屏幕",
                        subtitle: externalCount > 0 ? "\(externalCount) 台外接" : nil,
                        size: 16
                    )
                    .monospacedDigit()

                    Spacer(minLength: 4)

                    if hasSmartMonitor || showSmartMonitorConnectSection {
                        Button(state.isScanningLan ? "扫描中…" : "扫描 IP") {
                            reconcileDiscoveredIpsIntoDrafts()
                            state.refreshAdbDevices()
                            state.scanLanForAdbMonitors()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                        .disabled(state.isScanningLan)
                    }
                }

                Button("识别屏幕") {
                    state.identifyAllScreens(
                        pulsing: selectedExternalDisplay.flatMap { state.controller(forDisplayId: $0.id) }
                            ?? selectedOfflineController
                    )
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                .help("在所有屏幕上浮现编号，并让当前选中的显示器背光脉冲闪烁")

                VStack(alignment: .leading, spacing: 8) {
                    ForEach(state.systemDisplays) { display in
                        if display.isBuiltin || !display.isPhysical {
                            readOnlyScreenRow(display: display, p: p)
                        } else if !display.isSmartMonitor {
                            ddcExternalScreenRow(display: display, p: p)
                        } else {
                            externalScreenRow(display: display, p: p)
                        }
                    }

                    if !offlineMonitors.isEmpty {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)
                            .padding(.vertical, 2)

                        ForEach(offlineMonitors) { controller in
                            offlineMonitorRow(controller: controller, p: p)
                        }
                    }
                }

                if !hasSmartMonitor {
                    VStack(alignment: .leading, spacing: 8) {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)

                        Button {
                            withAnimation(.easeInOut(duration: 0.16)) {
                                showSmartMonitorConnectSection.toggle()
                            }
                        } label: {
                            HStack(spacing: 5) {
                                Text("＋ 连接小米 / 红米无线智能显示器…")
                                    .font(.system(size: 11.5, weight: .medium))
                                    .foregroundStyle(p.titanium)
                                    .lineLimit(1)
                                    .truncationMode(.tail)
                                Spacer(minLength: 4)
                                Image(systemName: showSmartMonitorConnectSection ? "chevron.up" : "chevron.down")
                                    .font(.system(size: 10, weight: .semibold))
                                    .foregroundStyle(p.titanium2)
                            }
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)

                        if showSmartMonitorConnectSection {
                            HStack(spacing: 8) {
                                Text("扫描局域网无线 ADB 智能屏")
                                    .font(.system(size: 11.5))
                                    .foregroundStyle(p.titanium2)
                                    .lineLimit(1)
                                Spacer(minLength: 4)
                                Button(state.isScanningLan ? "扫描中…" : "扫描 IP") {
                                    reconcileDiscoveredIpsIntoDrafts()
                                    state.refreshAdbDevices()
                                    state.scanLanForAdbMonitors()
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                                .disabled(state.isScanningLan)
                            }
                        }
                    }
                }

                if !unassignedIps.isEmpty {
                    VStack(alignment: .leading, spacing: 6) {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)
                            .padding(.bottom, 2)

                        Text("待分配 IP")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(p.titanium)

                        VStack(spacing: 6) {
                            ForEach(unassignedIps, id: \.self) { ip in
                                ScreenIpPillView(
                                    ip: ip,
                                    state: .neutral,
                                    onUnlink: nil
                                )
                                .onDrag {
                                    NSItemProvider(object: ScreenIpDropSource.pool(ip: ip).payloadString as NSString)
                                }
                                .help("拖动到上方外接屏幕以绑定")
                            }
                        }
                    }
                }
            }
        }
    }

    private func builtinScreenRow(display: SystemDisplayInfo, p: DS.Palette) -> some View {
        readOnlyScreenRow(display: display, p: p)
    }

    /// 只读灰显行：MacBook 内置屏与非白名单的普通外接屏（如 Redmi 2K `0x27B2`）共用——虚线描边、整体降亮、不可选中、不接收 IP 拖放。
    private func readOnlyScreenRow(display: SystemDisplayInfo, p: DS.Palette) -> some View {
        let statusText = display.isBuiltin
            ? "内置屏幕"
            : (display.isAirPlay ? "随航 / 无线扩展" : "虚拟扩展屏")
        return HStack(spacing: 10) {
            ZStack {
                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                    .fill(p.surface)
                    .overlay {
                        RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                            .strokeBorder(p.hairline, lineWidth: 0.75)
                    }
                MonitorOrientationIcon(
                    isBuiltin: display.isBuiltin,
                    isPortrait: display.isPortrait,
                    rotationDegrees: display.isBuiltin ? 0 : display.rotationDegrees,
                    isActive: display.isActive,
                    size: 17
                )
                .foregroundStyle(p.ink)
            }
            .frame(width: 32, height: 32)

            HStack(spacing: 6) {
                Text(display.name)
                    .font(.system(size: 13.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.tail)

                if display.isMain {
                    mainDisplayBadge(p)
                }
            }

            Spacer(minLength: 4)

            Text(statusText)
                .font(.system(size: 12, weight: .medium))
                .foregroundStyle(p.titanium)
                .fixedSize()
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 10)
        .overlay {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .strokeBorder(
                    p.titanium2.opacity(0.42),
                    style: StrokeStyle(lineWidth: 1, dash: [4, 3])
                )
        }
        .opacity(0.65)
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(display.name)，\(statusText)")
    }

    /// 非智能物理外接屏行（Tier 2 DDC/CI 或 Tier 3 软件调光）：可选中进入专属设置，不参与智能屏 IP 拖放
    private func ddcExternalScreenRow(display: SystemDisplayInfo, p: DS.Palette) -> some View {
        let isSelected = selection == .ddcDisplay(display.id)
        let ext = state.externalController(forDisplayId: display.id)
        let title = ext?.displayName ?? display.name
        let badgeText = ext?.shortBadgeText ?? "软件调光"
        let isHardwareActive = ext.map { $0.controlTier == .hardwareDdc || $0.controlTier == .builtinDisplayServices } ?? false

        return VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 10) {
                ZStack {
                    RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                        .fill(isSelected ? p.inkCapsuleFill : p.surface)
                        .overlay {
                            if !isSelected {
                                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                        }
                    MonitorOrientationIcon(
                        isBuiltin: false,
                        isPortrait: display.isPortrait,
                        rotationDegrees: display.rotationDegrees,
                        isActive: display.isActive,
                        size: 17
                    )
                    .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                }
                .frame(width: 32, height: 32)

                VStack(alignment: .leading, spacing: 2) {
                    HStack(spacing: 5) {
                        Text(title)
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .truncationMode(.tail)

                        if display.isMain {
                            mainDisplayBadge(p)
                        }
                    }

                    HStack(spacing: 5) {
                        Image(systemName: isHardwareActive ? "circle.fill" : "circle.dashed")
                            .font(.system(size: 5.5, weight: .bold))
                            .foregroundStyle(isHardwareActive ? p.jade : p.titanium2)
                        Text(badgeText)
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(isHardwareActive ? p.jade : p.titanium)
                            .lineLimit(1)
                    }
                }

                Spacer(minLength: 4)
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 9)
        .background {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .fill(isSelected ? p.tileHover : p.tile)
        }
        .overlay {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .strokeBorder(
                    isSelected ? p.ink.opacity(0.32) : p.hairline,
                    lineWidth: isSelected ? 1 : 0.65
                )
        }
        .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        .onTapGesture {
            selection = .ddcDisplay(display.id)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(title)，\(badgeText)")
    }

    private func externalScreenRow(display: SystemDisplayInfo, p: DS.Palette) -> some View {
        let isSelected = selection == .display(display.id)
        let isDropTargeted = dropTargetedDisplayId == display.id
        let draft = resolvedDraft(for: display)
        let controller = state.controller(forDisplayId: display.id)
        let title = resolvedRowTitle(for: display, draft: draft, controller: controller)
        let ipText = draft.adbIp.trimmingCharacters(in: .whitespacesAndNewlines)
        let isAdbConnected = draft.adbEnabled && (draft.adbState == .connected || controller?.adbHealth.online == true)
        let isFailed = draft.adbEnabled && draft.adbState == .failed
        let ipPillState: ScreenIpPillView.PillState = isFailed ? .failed : (isAdbConnected ? .connected : .neutral)

        return VStack(alignment: .leading, spacing: 7) {
            HStack(spacing: 10) {
                ZStack {
                    RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                        .fill(isSelected ? p.inkCapsuleFill : p.surface)
                        .overlay {
                            if !isSelected {
                                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                        }
                    MonitorOrientationIcon(
                        isBuiltin: false,
                        isPortrait: display.isPortrait,
                        rotationDegrees: display.rotationDegrees,
                        isActive: display.isActive,
                        size: 17
                    )
                    .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                }
                .frame(width: 32, height: 32)

                HStack(spacing: 6) {
                    Text(title)
                        .font(.system(size: 13.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                        .truncationMode(.tail)

                    if display.isMain {
                        mainDisplayBadge(p)
                    }
                }

                Spacer(minLength: 0)
            }

            if draft.adbEnabled && !ipText.isEmpty {
                ScreenIpPillView(
                    ip: ipText,
                    state: ipPillState,
                    onUnlink: {
                        handleUnbindIp(for: display)
                    }
                )
                .onDrag {
                    NSItemProvider(object: ScreenIpDropSource.screen(displayId: display.id).payloadString as NSString)
                }
                .help("拖动可与其他外接屏互换或转移 IP")
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 10)
        .background {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .fill(
                    isDropTargeted
                        ? p.ink.opacity(colorScheme == .dark ? 0.14 : 0.08)
                        : (isSelected ? p.surface : p.tile)
                )
        }
        .overlay {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .strokeBorder(
                    isDropTargeted
                        ? p.ink
                        : (isSelected ? p.inkCapsuleFill : Color.clear),
                    lineWidth: isDropTargeted ? 1.5 : 1.25
                )
        }
        .shadow(color: isSelected ? p.cardShadow : .clear, radius: 10, x: 0, y: 4)
        .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        .onTapGesture {
            selection = .display(display.id)
            showBleMenu = false
        }
        .onDrop(
            of: [UTType.plainText],
            isTargeted: Binding(
                get: { dropTargetedDisplayId == display.id },
                set: { targeted in
                    if targeted {
                        dropTargetedDisplayId = display.id
                    } else if dropTargetedDisplayId == display.id {
                        dropTargetedDisplayId = nil
                    }
                }
            ),
            perform: { providers in
                handleIpDrop(providers: providers, targetDisplay: display)
            }
        )
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: isSelected)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: isDropTargeted)
        .accessibilityElement(children: .contain)
        .accessibilityLabel(display.isMain ? "\(title)，主屏" : title)
    }

    private func offlineMonitorRow(controller: MonitorController, p: DS.Palette) -> some View {
        let isSelected = selection == .offlineMonitor(controller.id)
        let title = state.resolvedMonitorName(for: controller)
        return HStack(spacing: 10) {
            ZStack {
                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                    .fill(isSelected ? p.inkCapsuleFill : p.surface)
                    .overlay {
                        if !isSelected {
                            RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.75)
                        }
                    }
                MonitorOrientationIcon(
                    isBuiltin: false,
                    isPortrait: false,
                    rotationDegrees: 0,
                    isActive: false,
                    size: 17
                )
                .foregroundStyle(isSelected ? p.inkCapsuleText : p.titanium)
            }
            .frame(width: 32, height: 32)

            Text(title)
                .font(.system(size: 13.5, weight: .semibold))
                .foregroundStyle(p.ink)
                .lineLimit(1)
                .truncationMode(.tail)

            Spacer(minLength: 4)

            if controller.online {
                // 未插视频线但经 Wi-Fi ADB / BLE 在线：翠绿「无线在线」状态胶囊
                HStack(spacing: 4) {
                    Circle().fill(p.jade).frame(width: 6, height: 6)
                    Text("无线在线")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(p.jade)
                        .fixedSize()
                }
                .padding(.horizontal, 8)
                .padding(.vertical, 2)
                .background(p.jadeWash, in: Capsule())
                .accessibilityLabel("无线在线")
            } else {
                Text("离线")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.titanium)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 2)
                    .background(p.surface, in: Capsule())
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 10)
        .background {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .fill(isSelected ? p.surface : p.tile.opacity(0.75))
        }
        .overlay {
            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                .strokeBorder(isSelected ? p.inkCapsuleFill : Color.clear, lineWidth: 1.25)
        }
        .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        .onTapGesture {
            selection = .offlineMonitor(controller.id)
            showBleMenu = false
        }
    }

    private func mainDisplayBadge(_ p: DS.Palette) -> some View {
        Text("主屏")
            .font(.system(size: 12, weight: .semibold))
            .foregroundStyle(p.inkCapsuleText)
            .padding(.horizontal, 7)
            .padding(.vertical, 1.5)
            .background(p.inkCapsuleFill, in: Capsule())
            .fixedSize()
    }

    // MARK: - 右栏 3 张精简卡片：1. 显示器名称 -> 2. 无线 ADB -> 3. 蓝牙（BLE）

    private func detailStack(for display: SystemDisplayInfo) -> some View {
        VStack(spacing: 12) {
            monitorNameCard(for: display)
            adbChannelCard(for: display)
            bluetoothChannelCard(for: display)
        }
    }

    // 卡片 1：显示器名称（系统识别名作为 Placeholder）
    private func monitorNameCard(for display: SystemDisplayInfo) -> some View {
        let p = palette
        let draft = resolvedDraft(for: display)
        let controller = state.controller(forDisplayId: display.id)
        let status = connectionBadge(for: display, draft: draft, controller: controller)

        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(alignment: .center, spacing: 10) {
                    AirIconWell(systemImage: "display")

                    Text("显示器名称")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(p.ink)

                    Spacer(minLength: 8)

                    ScreenStatusPill(text: status.text, style: status.style)

                    Button("识别") {
                        state.identifySystemDisplay(display.id)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                }

                AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                    TextField(display.name, text: customNameBinding(for: display))
                        .textFieldStyle(.plain)
                        .font(.system(size: 13.5))
                        .foregroundStyle(p.ink)
                }
                .overlay {
                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        .strokeBorder(p.hairline, lineWidth: 0.5)
                }
            }
        }
    }

    // 卡片 2：无线 ADB（排在蓝牙上方）
    private func adbChannelCard(for display: SystemDisplayInfo) -> some View {
        let p = palette
        let draft = resolvedDraft(for: display)
        let controller = state.controller(forDisplayId: display.id)
        let isConnecting = draft.adbState == .connecting
        let canConnect = !isConnecting && Config.normalize(draft.adbIp) != nil
        let showManualBle = draft.bleEnabled && draft.bleMode == .manual
        let showAuthRepair = controller.map {
            $0.profile.hasBluetooth && ($0.bluetoothStatus == .authFailed || state.bleRepairStates[$0.id] != nil)
        } ?? false
        let adbConnectIsProminent = draft.adbState != .connected && !showManualBle && !showAuthRepair

        return AirCard {
            VStack(alignment: .leading, spacing: 0) {
                HStack(alignment: .center, spacing: 10) {
                    AirIconWell(systemImage: "wifi")

                    Text("无线 ADB")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(p.ink)

                    Spacer()

                    InkToggle(isOn: adbEnabledBinding(for: display))
                        .accessibilityLabel("启用无线 ADB")
                }

                if draft.adbEnabled {
                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)
                        .padding(.vertical, 12)

                    HStack(spacing: 8) {
                        AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                            TextField("192.168.3.160:5555", text: adbIpBinding(for: display))
                                .textFieldStyle(.plain)
                                .font(.system(size: 13, design: .monospaced))
                                .foregroundStyle(p.ink)
                                .onSubmit {
                                    persistDraftIfMeaningful(for: display, overwriteExisting: true)
                                    if canConnect {
                                        connectAdb(for: display)
                                    }
                                }
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                        Button(isConnecting ? "连接中…" : "连接") {
                            connectAdb(for: display)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: adbConnectIsProminent, height: 34))
                        .disabled(!canConnect)
                    }

                    if let message = draft.adbMessage, !message.isEmpty {
                        VStack(alignment: .leading, spacing: 8) {
                            Label(
                                message,
                                systemImage: draft.adbState == .connected
                                    ? "checkmark.circle.fill"
                                    : (draft.adbState == .connecting ? "arrow.triangle.2.circlepath" : "exclamationmark.triangle.fill")
                            )
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(
                                draft.adbState == .connected
                                    ? p.jade
                                    : (draft.adbState == .connecting ? p.titanium : p.ember)
                            )
                            .fixedSize(horizontal: false, vertical: true)

                            if draft.adbNeedsLocalNetwork {
                                HStack(spacing: 8) {
                                    Button("打开本地网络设置") {
                                        state.openLocalNetworkSettings()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                                    Button("重启 ADB 并重试") {
                                        restartAdbAndConnect(for: display)
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                    .disabled(isConnecting)
                                }
                            }
                        }
                        .padding(.top, 10)
                    }
                }
            }
        }
    }

    // 卡片 3：蓝牙（BLE）（两阶段依赖遮罩 + 点击开关弹出菜单，无底部大按钮）
    private func bluetoothChannelCard(for display: SystemDisplayInfo) -> some View {
        let p = palette
        let draft = resolvedDraft(for: display)
        let controller = state.controller(forDisplayId: display.id)
        let adbReady = isAdbReadyForBle(draft: draft, controller: controller)
        let blePaired = isBlePaired(draft: draft, controller: controller)
        let cardUnlocked = ScreenIpBindingEngine.isBluetoothCardUnlocked(
            adbEnabled: draft.adbEnabled,
            adbVerified: adbReady,
            blePaired: blePaired
        )
        let showManualFields = draft.bleEnabled && draft.bleMode == .manual
        let showAuthRepair = controller.map {
            $0.profile.hasBluetooth && ($0.bluetoothStatus == .authFailed || state.bleRepairStates[$0.id] != nil)
        } ?? false

        return ZStack {
            AirCard {
                VStack(alignment: .leading, spacing: 0) {
                    HStack(alignment: .center, spacing: 10) {
                        AirIconWell(systemImage: "dot.radiowaves.left.and.right")

                        Text("蓝牙（BLE）")
                            .font(.system(size: 15, weight: .semibold))
                            .foregroundStyle(p.ink)

                        Spacer()

                        BleSwitchControl(
                            isOn: draft.bleEnabled,
                            isDisabled: !cardUnlocked || draft.bleProvisioning
                        ) {
                            handleBleToggleTap(
                                for: display,
                                draft: draft,
                                adbReady: adbReady,
                                blePaired: blePaired
                            )
                        }
                        .accessibilityLabel("启用蓝牙")
                        .accessibilityValue(draft.bleEnabled ? "已开启" : "已关闭")
                        .popover(isPresented: $showBleMenu, arrowEdge: .bottom) {
                            BleSetupPopoverMenu(
                                onOneClick: {
                                    showBleMenu = false
                                    startOneClickBleProvision(for: display)
                                },
                                onManual: {
                                    showBleMenu = false
                                    enterManualBleSetup(for: display)
                                }
                            )
                        }
                    }

                    if let controller, showAuthRepair {
                        bluetoothAuthRepairStrip(for: controller, display: display, p: p)
                            .padding(.top, 10)
                    }

                    if showManualFields {
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)
                            .padding(.vertical, 12)

                        VStack(alignment: .leading, spacing: 8) {
                            HStack(spacing: 8) {
                                AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                                    TextField("设备 ID（如 651A-EBBB）", text: bleDeviceIdBinding(for: display))
                                        .textFieldStyle(.plain)
                                        .font(draft.bleDeviceId.isEmpty ? .system(size: 13) : .system(size: 13, design: .monospaced))
                                        .foregroundStyle(p.ink)
                                }
                                .overlay {
                                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                        .strokeBorder(p.hairline, lineWidth: 0.5)
                                }

                                Button(state.isScanningBle ? "停止" : "扫描") {
                                    if state.isScanningBle {
                                        state.stopBleDiscovery()
                                    } else {
                                        state.startBleDiscovery()
                                    }
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 34))
                            }

                            if state.isScanningBle || !state.discoveredBleMonitors.isEmpty {
                                VStack(alignment: .leading, spacing: 6) {
                                    if state.discoveredBleMonitors.isEmpty {
                                        HStack(spacing: 6) {
                                            ProgressView().controlSize(.small)
                                            Text("正在扫描…")
                                                .font(.system(size: 12))
                                                .foregroundStyle(p.titanium)
                                        }
                                    } else {
                                        ForEach(state.discoveredBleMonitors) { item in
                                            let isPicked = (item.deviceId != nil && Config.normalizeDeviceId(draft.bleDeviceId) == item.deviceId)
                                                || (item.deviceId == nil && draft.blePeripheralUUID == item.peripheralUUID)
                                            Button {
                                                mutateDraft(for: display.id) { d in
                                                    if let id = item.deviceId {
                                                        d.bleDeviceId = Config.formatDeviceId(id)
                                                    }
                                                    d.blePeripheralUUID = item.peripheralUUID
                                                }
                                            } label: {
                                                AirInnerTile(radius: DS.innerTileRadius, padding: 8, isSelected: isPicked) {
                                                    HStack {
                                                        Image(systemName: isPicked ? "checkmark.circle.fill" : "circle")
                                                            .foregroundStyle(isPicked ? p.ink : p.titanium2)
                                                        Text(item.name)
                                                            .font(.system(size: 13, weight: .medium))
                                                            .foregroundStyle(p.ink)
                                                        Spacer()
                                                        Text(item.displaySubtitle)
                                                            .font(.system(size: 12).monospacedDigit())
                                                            .foregroundStyle(p.titanium)
                                                    }
                                                }
                                            }
                                            .buttonStyle(.plain)
                                        }
                                    }
                                }
                            }

                            HStack(spacing: 8) {
                                AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                                    TextField("配对 Token", text: bleTokenBinding(for: display))
                                        .autocorrectionDisabled()
                                        .textFieldStyle(.plain)
                                        .font(draft.bleToken.isEmpty ? .system(size: 13) : .system(size: 13, design: .monospaced))
                                        .foregroundStyle(p.ink)
                                        .onSubmit {
                                            saveManualBleConfig(for: display)
                                        }
                                }
                                .overlay {
                                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                        .strokeBorder(p.hairline, lineWidth: 0.5)
                                }

                                Button("保存") {
                                    saveManualBleConfig(for: display)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: !showAuthRepair, height: 34))
                            }
                        }
                    }

                    if draft.bleProvisioning {
                        HStack(spacing: 6) {
                            ProgressView().controlSize(.small)
                            Text("正在配置…")
                                .font(.system(size: 12, weight: .medium))
                                .foregroundStyle(p.titanium)
                        }
                        .padding(.top, 10)
                    } else if let statusText = draft.bleStatus, !statusText.isEmpty,
                              (draft.bleEnabled || draft.bleStatusIsError) {
                        Label(
                            statusText,
                            systemImage: draft.bleStatusIsError ? "exclamationmark.triangle.fill" : "checkmark.circle.fill"
                        )
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(draft.bleStatusIsError ? p.ember : p.jade)
                        .fixedSize(horizontal: false, vertical: true)
                        .padding(.top, 10)
                    }
                }
                .frame(minHeight: 32)
                .opacity(cardUnlocked ? 1.0 : 0.30)
                .saturation(cardUnlocked ? 1.0 : 0.0)
                .allowsHitTesting(cardUnlocked)
                .animation(reduceMotion ? nil : .easeOut(duration: 0.18), value: cardUnlocked)
            }

            if !cardUnlocked {
                bleLockMaskOverlay(p)
                    .transition(.opacity)
            }
        }
    }

    private func bleLockMaskOverlay(_ p: DS.Palette) -> some View {
        ZStack {
            RoundedRectangle(cornerRadius: DS.cardRadius, style: .continuous)
                .fill(p.airBase.opacity(0.76))

            HStack(spacing: 7) {
                Image(systemName: "lock.fill")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(p.ink)
                Text("需要首先启用无线 ADB")
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .fixedSize(horizontal: true, vertical: false)
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 8)
            .floatingGlassCapsuleSurface(interactive: false)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("需要首先启用无线 ADB")
    }

    @ViewBuilder
    private func bluetoothAuthRepairStrip(
        for controller: MonitorController,
        display: SystemDisplayInfo,
        p: DS.Palette
    ) -> some View {
        let repairState = state.bleRepairStates[controller.id]
        let draftIp = draftsByDisplayId[display.id]?.adbIp
        let canRepair = state.canRepairBluetoothAuthViaAdb(for: controller, draftAdbAddress: draftIp)
        let isSucceeded: Bool = {
            if case .succeeded = repairState { return true }
            return false
        }()

        HStack(alignment: .center, spacing: 8) {
            switch repairState {
            case .repairing(let step):
                ProgressView().controlSize(.small)
                Text(step)
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
            case .succeeded:
                Label("已同步修复配对", systemImage: "checkmark.circle.fill")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.jade)
            case .failed(let message):
                Label(message, systemImage: "exclamationmark.triangle.fill")
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .lineLimit(2)
                if canRepair {
                    Spacer(minLength: 4)
                    Button("ADB 同步修复") {
                        triggerBluetoothAuthRepair(for: controller, display: display)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                }
            case .none:
                Label("蓝牙配对 Token 失效", systemImage: "exclamationmark.triangle.fill")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.ember)
                if canRepair {
                    Spacer(minLength: 4)
                    Button("ADB 同步修复") {
                        triggerBluetoothAuthRepair(for: controller, display: display)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                }
            }
        }
        .padding(10)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(
            isSucceeded ? p.jadeWash : p.emberWash,
            in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
        )
    }

    private func triggerBluetoothAuthRepair(for controller: MonitorController, display: SystemDisplayInfo) {
        let overrideAddr = draftsByDisplayId[display.id].flatMap { Config.normalize($0.adbIp) }
        state.repairBluetoothAuthViaAdb(
            for: controller,
            overrideAddress: overrideAddr,
            overrideToken: nil
        ) { outcome in
            if case .success(let result) = outcome {
                mutateDraft(for: display.id) { d in
                    d.bleEnabled = true
                    d.blePaired = true
                    d.bleToken = result.token
                    d.bleDeviceId = Config.formatDeviceId(result.deviceId)
                    d.blePeripheralUUID = nil
                    d.bleStatus = "已完成"
                    d.bleStatusIsError = false
                }
            }
        }
    }

    // 兜底：历史离线显示器查看与删除
    private func offlineMonitorDetailStack(for controller: MonitorController) -> some View {
        let p = palette
        let title = state.resolvedMonitorName(for: controller)
        let hasAdb = controller.profile.hasAdb
        let adbEnabled = controller.profile.adb.enabled
        let hasBle = controller.profile.bluetooth.hasPairedCredentials
        let nameBinding = Binding<String>(
            get: { offlineNameDrafts[controller.id] ?? controller.profile.name },
            set: { newValue in
                offlineNameDrafts[controller.id] = newValue
                let trimmed = newValue.trimmingCharacters(in: .whitespacesAndNewlines)
                state.upsertMonitorProfile(id: controller.id) { profile in
                    profile.name = trimmed
                }
            }
        )
        let adbToggleBinding = Binding<Bool>(
            get: { controller.profile.adb.enabled },
            set: { enabled in
                let draftAddress = offlineAdbIpDrafts[controller.id].flatMap { Config.normalize($0) }
                state.upsertMonitorProfile(id: controller.id) { profile in
                    profile.adb.enabled = enabled
                    if enabled, let draftAddress {
                        profile.adb.address = draftAddress
                    }
                }
                if enabled, draftAddress != nil {
                    offlineAdbIpDrafts[controller.id] = nil
                }
            }
        )
        let adbIpBinding = Binding<String>(
            get: { offlineAdbIpDrafts[controller.id] ?? controller.profile.adb.address },
            set: { offlineAdbIpDrafts[controller.id] = $0 }
        )
        let bleToggleBinding = Binding<Bool>(
            get: { controller.profile.bluetooth.enabled },
            set: { enabled in
                state.upsertMonitorProfile(id: controller.id) { profile in
                    profile.bluetooth.enabled = enabled
                }
            }
        )
        return AirCard {
            VStack(alignment: .leading, spacing: 12) {
                HStack(spacing: 10) {
                    AirIconWell(systemImage: "display")
                    Text(title)
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                    Spacer()
                    ScreenStatusPill(
                        text: controller.online ? "无线在线" : "未连接屏幕",
                        style: controller.online ? .online : .neutral
                    )
                }

                Label {
                    Text(
                        controller.online
                            ? "该显示器当前未接入本机视频信号（例如视频源已切到其他设备），正通过无线通道受控"
                            : "显示器当前离线：未通过视频线连接此 Mac，且无线通道暂不可达"
                    )
                    .font(.system(size: 12.5))
                    .foregroundStyle(p.titanium)
                    .fixedSize(horizontal: false, vertical: true)
                } icon: {
                    Image(systemName: controller.online ? "wifi" : "wifi.slash")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(controller.online ? p.jade : p.titanium2)
                }

                AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                    TextField(
                        controller.profile.fallbackName ?? "显示器名称",
                        text: nameBinding
                    )
                    .textFieldStyle(.plain)
                    .font(.system(size: 13.5))
                    .foregroundStyle(p.ink)
                }
                .overlay {
                    RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        .strokeBorder(p.hairline, lineWidth: 0.5)
                }

                Rectangle().fill(p.hairline).frame(height: 0.5)
                HStack(spacing: 12) {
                    AirIconWell(systemImage: "wifi")
                    Text("无线 ADB")
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(p.ink)
                    Spacer()
                    // 仅在 ADB 已启用时展示在线/离线状态，关闭后不再残留误导性旧 IP 状态
                    if hasAdb {
                        ScreenStatusPill(
                            text: controller.adbHealth.online ? "已连接" : "未连接",
                            style: controller.adbHealth.online ? .online : .neutral
                        )
                    }
                    InkToggle(isOn: adbToggleBinding)
                        .accessibilityLabel("启用无线 ADB")
                }

                if adbEnabled {
                    AirInnerTile(radius: DS.innerTileRadius, padding: 9) {
                        TextField("192.168.3.160:5555", text: adbIpBinding)
                            .textFieldStyle(.plain)
                            .font(.system(size: 13, design: .monospaced))
                            .foregroundStyle(p.ink)
                            .onSubmit {
                                commitOfflineAdbIp(for: controller)
                                controller.refresh()
                            }
                    }
                    .overlay {
                        RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                            .strokeBorder(p.hairline, lineWidth: 0.5)
                    }
                }

                if hasBle {
                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)
                        .padding(.leading, 44)
                    HStack(spacing: 12) {
                        AirIconWell(systemImage: "dot.radiowaves.left.and.right")
                        VStack(alignment: .leading, spacing: 2) {
                            Text("蓝牙（BLE）")
                                .font(.system(size: 14, weight: .medium))
                                .foregroundStyle(p.ink)
                            if let deviceId = controller.profile.bluetooth.deviceId {
                                Text(Config.formatDeviceId(deviceId))
                                    .font(.system(size: 12, weight: .medium, design: .monospaced))
                                    .foregroundStyle(p.titanium)
                            } else {
                                Text("已配对")
                                    .font(.system(size: 12, weight: .medium))
                                    .foregroundStyle(p.titanium)
                            }
                        }
                        Spacer()
                        if controller.profile.bluetooth.enabled {
                            ScreenStatusPill(
                                text: controller.bluetoothHealth.online ? "已连接" : "未连接",
                                style: controller.bluetoothHealth.online ? .online : .neutral
                            )
                            if !controller.bluetoothHealth.online {
                                Button("重新连接") {
                                    controller.refresh()
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                            }
                        }
                        InkToggle(isOn: bleToggleBinding)
                            .accessibilityLabel("启用蓝牙通道")
                    }
                }

                Rectangle().fill(p.hairline).frame(height: 0.5)

                HStack {
                    Spacer()
                    Button {
                        confirmDeleteOfflineId = controller.id
                    } label: {
                        Text("删除配置")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(p.ember)
                            .padding(.horizontal, 14)
                            .frame(height: 30)
                            .background(p.emberWash, in: Capsule())
                    }
                    .buttonStyle(.plain)
                    .confirmationDialog(
                        "确定要删除「\(title)」的配置吗？",
                        isPresented: Binding(
                            get: { confirmDeleteOfflineId == controller.id },
                            set: { if !$0 { confirmDeleteOfflineId = nil } }
                        ),
                        titleVisibility: .visible
                    ) {
                        Button("删除", role: .destructive) {
                            state.removeMonitor(id: controller.id)
                            confirmDeleteOfflineId = nil
                            syncDraftsAndSelection(reconcileDiscovered: false)
                        }
                        Button("取消", role: .cancel) {}
                    }
                }
            }
        }
    }

    private var noExternalDisplayCard: some View {
        let p = palette
        return AirCard(padding: DS.heroCardPadding) {
            VStack(spacing: 14) {
                Image(systemName: "display")
                    .font(.system(size: 24, weight: .medium))
                    .foregroundStyle(p.ink)
                    .frame(width: 60, height: 60)
                    .background(Circle().fill(p.tile))
                    .overlay(Circle().strokeBorder(p.hairline, lineWidth: 0.5))
                    .accessibilityHidden(true)

                Text("未检测到外接显示器")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(p.ink)

                Button("刷新屏幕") {
                    state.refreshSystemDisplays()
                    state.refreshAdbDevices()
                    state.scanLanForAdbMonitors()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 34))
            }
            .frame(maxWidth: .infinity, minHeight: 240)
        }
    }

    // MARK: - 数据绑定与交互逻辑

    private func resolvedDraft(for display: SystemDisplayInfo) -> ScreenDraftState {
        if let existing = draftsByDisplayId[display.id] {
            return existing
        }
        return makeInitialDraft(for: display)
    }

    private func makeInitialDraft(for display: SystemDisplayInfo) -> ScreenDraftState {
        guard let controller = state.controller(forDisplayId: display.id) else {
            return ScreenDraftState()
        }
        let profile = controller.profile
        let blePaired = profile.bluetooth.hasPairedCredentials
        let staleDefaultToken = profile.bluetooth.token == Config.defaultBleToken
            && (!blePaired || controller.bluetoothStatus == .authFailed)
        let adbOnline = controller.adbHealth.online
        let adbAddr = profile.adb.address
        let adbState: ScreenAdbVisualState = {
            if !profile.adb.enabled { return .off }
            if adbOnline { return .connected }
            if adbAddr.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty { return .off }
            if controller.adbError != nil || controller.adbNeedsLocalNetwork { return .failed }
            return .unverified
        }()

        return ScreenDraftState(
            customName: profile.customName ?? "",
            adbEnabled: profile.adb.enabled,
            adbIp: adbAddr,
            adbState: adbState,
            adbMessage: adbOnline ? "已连接" : nil,
            adbNeedsLocalNetwork: controller.adbNeedsLocalNetwork,
            bleEnabled: profile.bluetooth.enabled,
            blePaired: blePaired,
            bleMode: blePaired ? .auto : .none,
            bleProvisioning: false,
            bleDeviceId: profile.bluetooth.deviceId.map(Config.formatDeviceId) ?? "",
            bleToken: staleDefaultToken ? "" : profile.bluetooth.token,
            blePeripheralUUID: profile.bluetooth.peripheralUUID,
            bleStatus: (blePaired && profile.bluetooth.enabled) ? "已完成" : nil,
            bleStatusIsError: false
        )
    }

    private func mutateDraft(for displayId: CGDirectDisplayID, _ body: (inout ScreenDraftState) -> Void) {
        var current = draftsByDisplayId[displayId] ?? {
            if let display = configurableExternalDisplays.first(where: { $0.id == displayId }) {
                return makeInitialDraft(for: display)
            }
            return ScreenDraftState()
        }()
        body(&current)
        draftsByDisplayId[displayId] = current
    }

    /// 将草稿中已有实质内容（自定义名称、已启用且有效的 ADB IP）落盘到 `MonitorProfile`。
    /// - `overwriteExisting == false` 时对已存在的档案仅补全空缺字段，不覆盖其他入口已写入的值。
    private func persistDraftIfMeaningful(for display: SystemDisplayInfo, overwriteExisting: Bool) {
        let draft = resolvedDraft(for: display)
        let name = draft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
        let adbAddress = draft.adbEnabled ? Config.normalize(draft.adbIp) : nil

        if let controller = state.controller(forDisplayId: display.id) {
            let profile = controller.profile
            let nameChanged = !name.isEmpty
                && name != profile.name
                && (overwriteExisting || profile.customName == nil)
            let adbChanged = adbAddress.map { address in
                let differs = !profile.adb.enabled || profile.adb.normalizedAddress != address
                return differs && (overwriteExisting || profile.adb.normalizedAddress == nil)
            } ?? false
            guard nameChanged || adbChanged else { return }
            state.upsertProfile(for: display) { updated in
                if nameChanged { updated.name = name }
                if adbChanged, let adbAddress {
                    updated.adb = AdbConfig(enabled: true, address: adbAddress)
                }
            }
        } else {
            guard !name.isEmpty || adbAddress != nil else { return }
            state.upsertProfile(for: display) { created in
                if !name.isEmpty { created.name = name }
                if let adbAddress {
                    created.adb = AdbConfig(enabled: true, address: adbAddress)
                }
            }
        }
    }

    /// 关窗 / 视图销毁时收敛尚未失焦提交的草稿，防止未按回车直接关窗丢失输入
    private func flushUnsavedDrafts() {
        for display in configurableExternalDisplays {
            persistDraftIfMeaningful(for: display, overwriteExisting: false)
        }
        for controller in state.offlineControllers {
            commitOfflineAdbIp(for: controller)
        }
    }

    private func commitOfflineAdbIp(for controller: MonitorController) {
        guard let raw = offlineAdbIpDrafts[controller.id] else { return }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let normalized = Config.normalize(trimmed),
              state.controllers.contains(where: { $0.id == controller.id }) else { return }
        offlineAdbIpDrafts[controller.id] = nil
        state.upsertMonitorProfile(id: controller.id) { profile in
            profile.adb = AdbConfig(enabled: true, address: normalized)
        }
    }

    private func resolvedRowTitle(
        for display: SystemDisplayInfo,
        draft: ScreenDraftState,
        controller: MonitorController?
    ) -> String {
        let draftTrimmed = draft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
        if !draftTrimmed.isEmpty {
            return draftTrimmed
        }
        if let custom = controller?.profile.customName {
            return custom
        }
        return display.name
    }

    private func isAdbReadyForBle(draft: ScreenDraftState, controller: MonitorController?) -> Bool {
        guard draft.adbEnabled, Config.normalize(draft.adbIp) != nil else { return false }
        return draft.adbState == .connected || (controller?.adbHealth.online == true)
    }

    private func isBlePaired(draft: ScreenDraftState, controller: MonitorController?) -> Bool {
        draft.blePaired || (controller?.profile.bluetooth.hasPairedCredentials == true)
    }

    private func connectionBadge(
        for display: SystemDisplayInfo,
        draft: ScreenDraftState,
        controller: MonitorController?
    ) -> (text: String, style: ScreenStatusPill.Style) {
        let blePaired = isBlePaired(draft: draft, controller: controller)
        let bleActive = blePaired && draft.bleEnabled
        // 真实在线检测：配对且开关开启不等于蓝牙已连接，绝不以翡翠绿误导用户
        let bleOnline = controller?.bluetoothHealth.online == true
        let adbOnline = (controller?.adbHealth.online == true) || (draft.adbEnabled && draft.adbState == .connected)

        if bleActive && controller?.bluetoothStatus == .authFailed {
            return ("蓝牙鉴权失败", .error)
        }
        if bleOnline && adbOnline {
            return ("蓝牙 · Wi-Fi", .online)
        }
        if bleOnline {
            return ("蓝牙已连接", .online)
        }
        if adbOnline {
            return ("ADB 已连接", .online)
        }
        if bleActive && !bleOnline {
            return ("蓝牙未连接", .neutral)
        }
        if draft.adbEnabled && draft.adbState == .failed {
            return ("连接失败", .error)
        }
        return ("未连接", .neutral)
    }

    private func customNameBinding(for display: SystemDisplayInfo) -> Binding<String> {
        Binding(
            get: { resolvedDraft(for: display).customName },
            set: { newValue in
                mutateDraft(for: display.id) { d in
                    d.customName = newValue
                }
                let trimmedName = newValue.trimmingCharacters(in: .whitespacesAndNewlines)
                // 无对应控制器且名称为空时无内容可落盘；否则一律落盘（含首次命名新建档案），防止关窗丢稿
                if state.controller(forDisplayId: display.id) != nil || !trimmedName.isEmpty {
                    state.upsertProfile(for: display) { profile in
                        profile.name = trimmedName
                    }
                }
            }
        )
    }

    private func adbEnabledBinding(for display: SystemDisplayInfo) -> Binding<Bool> {
        Binding(
            get: { resolvedDraft(for: display).adbEnabled },
            set: { enabled in
                let controller = state.controller(forDisplayId: display.id)
                let blePaired = isBlePaired(draft: resolvedDraft(for: display), controller: controller)

                mutateDraft(for: display.id) { d in
                    d.adbEnabled = enabled
                    if !enabled {
                        d.adbMessage = nil
                        d.adbNeedsLocalNetwork = false
                        if !blePaired {
                            d.bleEnabled = false
                            d.bleMode = .none
                            showBleMenu = false
                        }
                    } else if !d.adbIp.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && d.adbState == .off {
                        d.adbState = .unverified
                    }
                }

                // 仅更新 ADB 开关，绝不联动关闭已配对开启的蓝牙通道
                // 无控制器时仅在开启且已有有效 IP 时才新建档案落盘
                let latestDraft = resolvedDraft(for: display)
                let normalizedIp = Config.normalize(latestDraft.adbIp)
                if controller != nil || (enabled && normalizedIp != nil) {
                    let draftName = latestDraft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
                    state.upsertProfile(for: display) { profile in
                        if controller == nil, !draftName.isEmpty {
                            profile.name = draftName
                        }
                        profile.adb.enabled = enabled
                        if enabled, let normalizedIp {
                            profile.adb.address = normalizedIp
                        }
                    }
                }
            }
        )
    }

    private func adbIpBinding(for display: SystemDisplayInfo) -> Binding<String> {
        Binding(
            get: { resolvedDraft(for: display).adbIp },
            set: { newValue in
                let trimmed = newValue.trimmingCharacters(in: .whitespacesAndNewlines)
                mutateDraft(for: display.id) { d in
                    d.adbIp = trimmed
                    d.adbState = trimmed.isEmpty ? .off : .unverified
                    d.adbMessage = nil
                    d.adbNeedsLocalNetwork = false
                }
                if let normalized = Config.normalize(trimmed) {
                    unassignedIps.removeAll { (Config.normalize($0) ?? $0) == normalized }
                    explicitlyUnboundIps.remove(normalized)
                }
            }
        )
    }

    private func bleDeviceIdBinding(for display: SystemDisplayInfo) -> Binding<String> {
        Binding(
            get: { resolvedDraft(for: display).bleDeviceId },
            set: { newValue in
                mutateDraft(for: display.id) { d in
                    d.bleDeviceId = newValue
                }
            }
        )
    }

    private func bleTokenBinding(for display: SystemDisplayInfo) -> Binding<String> {
        Binding(
            get: { resolvedDraft(for: display).bleToken },
            set: { newValue in
                mutateDraft(for: display.id) { d in
                    d.bleToken = newValue
                }
            }
        )
    }

    private func syncDraftsAndSelection(reconcileDiscovered: Bool) {
        let externals = configurableExternalDisplays
        let activeExternalIds = Set(externals.map(\.id))

        for display in externals {
            if draftsByDisplayId[display.id] == nil {
                draftsByDisplayId[display.id] = makeInitialDraft(for: display)
            } else if let controller = state.controller(forDisplayId: display.id) {
                mutateDraft(for: display.id) { d in
                    if controller.profile.bluetooth.hasPairedCredentials {
                        d.blePaired = true
                    }
                    if controller.adbHealth.online && d.adbEnabled {
                        d.adbState = .connected
                        if d.adbMessage == nil {
                            d.adbMessage = "已连接"
                        }
                    }
                    if !d.bleProvisioning && d.bleMode != .manual {
                        d.bleEnabled = controller.profile.bluetooth.enabled
                    }
                }
            }
        }

        // 移除已拔出的外接屏草稿
        draftsByDisplayId = draftsByDisplayId.filter { activeExternalIds.contains($0.key) }

        if reconcileDiscovered {
            reconcileDiscoveredIpsIntoDrafts()
        }

        // 维护选中项：默认自动选中第一块外接屏（优先智能屏，其次普通 DDC/软件调光外接屏）
        let activeDdcIds = Set(ddcConfigurableExternalDisplays.map(\.id))
        switch selection {
        case .display(let id) where activeExternalIds.contains(id):
            break
        case .ddcDisplay(let id) where activeDdcIds.contains(id):
            break
        case .offlineMonitor(let id) where state.offlineControllers.contains(where: { $0.id == id }):
            break
        default:
            if let firstExternal = externals.first {
                selection = .display(firstExternal.id)
            } else if let firstDdc = ddcConfigurableExternalDisplays.first {
                selection = .ddcDisplay(firstDdc.id)
            } else if let firstOffline = state.offlineControllers.first {
                selection = .offlineMonitor(firstOffline.id)
            } else {
                selection = nil
            }
        }
    }

    private func currentIpSlots() -> [ScreenIpSlot] {
        state.systemDisplays.map { display in
            // 内置屏与普通外接屏一律不可配置：不创建可分配 IP 的槽位
            if display.isBuiltin || !display.isSmartMonitor {
                return ScreenIpSlot(displayId: display.id, isBuiltin: true)
            }
            let draft = resolvedDraft(for: display)
            let controller = state.controller(forDisplayId: display.id)
            return ScreenIpSlot(
                displayId: display.id,
                isBuiltin: false,
                adbIp: draft.adbIp,
                adbEnabled: draft.adbEnabled,
                blePaired: isBlePaired(draft: draft, controller: controller),
                bleEnabled: draft.bleEnabled
            )
        }
    }

    private func reconcileDiscoveredIpsIntoDrafts() {
        let slots = currentIpSlots()
        let result = ScreenIpBindingEngine.reconcileDiscoveredIps(
            discoveredIps: mergedDiscoveredAdbAddresses,
            slots: slots,
            unassignedIps: unassignedIps,
            explicitlyUnboundIps: explicitlyUnboundIps,
            reservedIps: reservedAdbAddresses.subtracting(
                Set(slots.compactMap { Config.normalize($0.adbIp) })
            )
        )
        guard result.changed else { return }

        unassignedIps = result.unassignedIps
        for slot in result.slots where !slot.isBuiltin {
            let oldDraft = draftsByDisplayId[slot.displayId] ?? ScreenDraftState()
            if oldDraft.adbIp != slot.adbIp || oldDraft.adbEnabled != slot.adbEnabled {
                mutateDraft(for: slot.displayId) { d in
                    d.adbIp = slot.adbIp
                    d.adbEnabled = slot.adbEnabled
                    if !slot.adbIp.isEmpty && d.adbState == .off {
                        d.adbState = .unverified
                    }
                }
                // 自动发现为智能外接屏匹配到唯一候选 IP：立即落盘，避免重开窗口后丢失
                if let display = configurableExternalDisplays.first(where: { $0.id == slot.displayId }) {
                    persistDraftIfMeaningful(for: display, overwriteExisting: true)
                }
            }
        }
    }

    // MARK: - 拖拽投放与解绑 IP

    private func handleIpDrop(providers: [NSItemProvider], targetDisplay: SystemDisplayInfo) -> Bool {
        guard !targetDisplay.isBuiltin, targetDisplay.isSmartMonitor,
              let provider = providers.first(where: { $0.canLoadObject(ofClass: NSString.self) }) else {
            return false
        }
        provider.loadObject(ofClass: NSString.self) { item, _ in
            guard let raw = item as? String,
                  let source = ScreenIpDropSource.parse(raw) else {
                return
            }
            Task { @MainActor in
                applyParsedIpDrop(source: source, targetDisplay: targetDisplay)
            }
        }
        return true
    }

    private func applyParsedIpDrop(source: ScreenIpDropSource, targetDisplay: SystemDisplayInfo) {
        let slots = currentIpSlots()
        let oldTargetDraft = resolvedDraft(for: targetDisplay)

        let result = ScreenIpBindingEngine.applyDrop(
            source: source,
            targetDisplayId: targetDisplay.id,
            slots: slots,
            unassignedIps: unassignedIps
        )
        guard result.changed else { return }

        unassignedIps = result.unassignedIps

        switch source {
        case .screen(let fromDisplayId):
            guard let sourceDisplay = configurableExternalDisplays.first(where: { $0.id == fromDisplayId }) else {
                return
            }
            let oldSourceDraft = resolvedDraft(for: sourceDisplay)
            let oldSourceIp = oldSourceDraft.adbIp.trimmingCharacters(in: .whitespacesAndNewlines)
            let oldTargetIp = oldTargetDraft.adbIp.trimmingCharacters(in: .whitespacesAndNewlines)

            if !oldTargetIp.isEmpty {
                // 互换两块屏幕的 IP 与蓝牙配对草稿状态，确保同一台显示器的双通道绝不拆散串台
                mutateDraft(for: targetDisplay.id) { d in
                    d.adbIp = oldSourceIp
                    d.adbEnabled = true
                    d.adbState = oldSourceDraft.adbState
                    d.adbMessage = oldSourceDraft.adbMessage
                    d.adbNeedsLocalNetwork = oldSourceDraft.adbNeedsLocalNetwork
                    d.bleEnabled = oldSourceDraft.bleEnabled
                    d.blePaired = oldSourceDraft.blePaired
                    d.bleMode = oldSourceDraft.bleMode
                    d.bleProvisioning = oldSourceDraft.bleProvisioning
                    d.bleDeviceId = oldSourceDraft.bleDeviceId
                    d.bleToken = oldSourceDraft.bleToken
                    d.blePeripheralUUID = oldSourceDraft.blePeripheralUUID
                    d.bleStatus = oldSourceDraft.bleStatus
                    d.bleStatusIsError = oldSourceDraft.bleStatusIsError
                }
                mutateDraft(for: sourceDisplay.id) { d in
                    d.adbIp = oldTargetIp
                    d.adbEnabled = true
                    d.adbState = oldTargetDraft.adbState
                    d.adbMessage = oldTargetDraft.adbMessage
                    d.adbNeedsLocalNetwork = oldTargetDraft.adbNeedsLocalNetwork
                    d.bleEnabled = oldTargetDraft.bleEnabled
                    d.blePaired = oldTargetDraft.blePaired
                    d.bleMode = oldTargetDraft.bleMode
                    d.bleProvisioning = oldTargetDraft.bleProvisioning
                    d.bleDeviceId = oldTargetDraft.bleDeviceId
                    d.bleToken = oldTargetDraft.bleToken
                    d.blePeripheralUUID = oldTargetDraft.blePeripheralUUID
                    d.bleStatus = oldTargetDraft.bleStatus
                    d.bleStatusIsError = oldTargetDraft.bleStatusIsError
                }
                state.persistScreenIpDrop(
                    sourceDisplay: sourceDisplay,
                    targetDisplay: targetDisplay,
                    sourceIp: oldSourceIp,
                    targetIp: oldTargetIp,
                    sourceCustomName: oldSourceDraft.customName,
                    targetCustomName: oldTargetDraft.customName
                )
            } else {
                // 转移 IP（以及同属该显示器的蓝牙凭证）给目标屏幕，清空源屏幕还原为普通屏
                let moveSourceBle = oldSourceDraft.blePaired || oldSourceDraft.bleEnabled
                mutateDraft(for: targetDisplay.id) { d in
                    d.adbIp = oldSourceIp
                    d.adbEnabled = true
                    d.adbState = oldSourceDraft.adbState
                    d.adbMessage = oldSourceDraft.adbMessage
                    d.adbNeedsLocalNetwork = oldSourceDraft.adbNeedsLocalNetwork
                    if moveSourceBle {
                        d.bleEnabled = oldSourceDraft.bleEnabled
                        d.blePaired = oldSourceDraft.blePaired
                        d.bleMode = oldSourceDraft.bleMode
                        d.bleProvisioning = oldSourceDraft.bleProvisioning
                        d.bleDeviceId = oldSourceDraft.bleDeviceId
                        d.bleToken = oldSourceDraft.bleToken
                        d.blePeripheralUUID = oldSourceDraft.blePeripheralUUID
                        d.bleStatus = oldSourceDraft.bleStatus
                        d.bleStatusIsError = oldSourceDraft.bleStatusIsError
                    }
                }
                mutateDraft(for: sourceDisplay.id) { d in
                    d.adbIp = ""
                    d.adbEnabled = false
                    d.adbState = .off
                    d.adbMessage = nil
                    d.adbNeedsLocalNetwork = false
                    d.bleEnabled = false
                    d.blePaired = false
                    d.bleMode = .none
                    d.bleProvisioning = false
                    d.bleDeviceId = ""
                    d.bleToken = ""
                    d.blePeripheralUUID = nil
                    d.bleStatus = nil
                    d.bleStatusIsError = false
                }
                state.persistScreenIpDrop(
                    sourceDisplay: sourceDisplay,
                    targetDisplay: targetDisplay,
                    sourceIp: oldSourceIp,
                    targetIp: nil,
                    sourceCustomName: oldSourceDraft.customName,
                    targetCustomName: oldTargetDraft.customName
                )
            }
            selection = .display(targetDisplay.id)
            showBleMenu = false

        case .pool(let ip):
            explicitlyUnboundIps.remove(ip)
            mutateDraft(for: targetDisplay.id) { d in
                d.adbIp = ip
                d.adbEnabled = true
                d.adbState = .unverified
                d.adbMessage = nil
                d.adbNeedsLocalNetwork = false
            }
            let poolDraftName = resolvedDraft(for: targetDisplay).customName
                .trimmingCharacters(in: .whitespacesAndNewlines)
            let hadController = state.controller(forDisplayId: targetDisplay.id) != nil
            state.upsertProfile(for: targetDisplay) { profile in
                if !hadController, !poolDraftName.isEmpty {
                    profile.name = poolDraftName
                }
                profile.adb = AdbConfig(enabled: true, address: ip)
            }
            selection = .display(targetDisplay.id)
            showBleMenu = false
            // 拖入后立即自动执行一次真实连接校验
            connectAdb(for: targetDisplay)
        }
    }

    private func handleUnbindIp(for display: SystemDisplayInfo) {
        let slots = currentIpSlots()
        let outcome = ScreenIpBindingEngine.unbindIp(
            displayId: display.id,
            slots: slots,
            unassignedIps: unassignedIps
        )
        guard outcome.result.changed else { return }

        unassignedIps = outcome.result.unassignedIps
        if let unboundIp = outcome.unboundIp {
            explicitlyUnboundIps.insert(unboundIp)
        }

        mutateDraft(for: display.id) { d in
            d.adbIp = ""
            d.adbEnabled = false
            d.adbState = .off
            d.adbMessage = nil
            d.adbNeedsLocalNetwork = false
            if outcome.shouldRemoveProfile {
                d.bleEnabled = false
                d.blePaired = false
                d.bleMode = .none
                d.bleStatus = nil
                d.bleStatusIsError = false
            }
        }

        state.unbindScreenIp(for: display)
        showBleMenu = false
    }

    // MARK: - 无线 ADB 连接与持久化

    private func connectAdb(for display: SystemDisplayInfo) {
        let draft = resolvedDraft(for: display)
        guard let normalized = Config.normalize(draft.adbIp) else { return }

        mutateDraft(for: display.id) { d in
            d.adbEnabled = true
            d.adbIp = normalized
            d.adbState = .connecting
            d.adbMessage = nil
            d.adbNeedsLocalNetwork = false
        }

        let targetDisplay = display
        DispatchQueue.global(qos: .userInitiated).async {
            let probe = Adb.probeDetailed(address: normalized)
            Task { @MainActor in
                let latestDraft = resolvedDraft(for: targetDisplay)
                guard Config.normalize(latestDraft.adbIp) == normalized else { return }

                if probe.online {
                    state.permissionManager.reportLocalNetworkGranted()
                    unassignedIps.removeAll { (Config.normalize($0) ?? $0) == normalized }
                    explicitlyUnboundIps.remove(normalized)

                    mutateDraft(for: targetDisplay.id) { d in
                        d.adbEnabled = true
                        d.adbIp = normalized
                        d.adbState = .connected
                        d.adbMessage = "已连接"
                        d.adbNeedsLocalNetwork = false
                    }

                    state.upsertProfile(for: targetDisplay) { profile in
                        profile.name = latestDraft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
                        profile.adb = AdbConfig(enabled: true, address: normalized)
                    }
                } else {
                    if probe.needsLocalNetworkPermission {
                        state.permissionManager.reportLocalNetworkBlocked()
                    }
                    let blePaired = isBlePaired(
                        draft: latestDraft,
                        controller: state.controller(forDisplayId: targetDisplay.id)
                    )
                    mutateDraft(for: targetDisplay.id) { d in
                        d.adbState = .failed
                        d.adbNeedsLocalNetwork = probe.needsLocalNetworkPermission
                        d.adbMessage = probe.needsLocalNetworkPermission
                            ? "连接失败（需允许本地网络权限）"
                            : "连接失败"
                        if !blePaired {
                            d.bleEnabled = false
                            d.bleMode = .none
                        }
                    }
                }
            }
        }
    }

    private func restartAdbAndConnect(for display: SystemDisplayInfo) {
        mutateDraft(for: display.id) { d in
            d.adbState = .connecting
            d.adbMessage = "正在重启 ADB…"
        }
        state.restartAdbServerAndRefresh {
            connectAdb(for: display)
        }
    }

    // MARK: - 蓝牙开关弹出菜单与一键/自行配置

    private func handleBleToggleTap(
        for display: SystemDisplayInfo,
        draft: ScreenDraftState,
        adbReady: Bool,
        blePaired: Bool
    ) {
        guard !draft.bleProvisioning else { return }
        guard adbReady || blePaired else { return }

        // 当前已开启 -> 直接关闭蓝牙通道并持久化（保留配对凭证，不锁定卡片）
        if draft.bleEnabled {
            showBleMenu = false
            state.stopBleDiscovery()
            mutateDraft(for: display.id) { d in
                d.bleEnabled = false
                if d.bleMode == .manual {
                    d.bleMode = blePaired ? .auto : .none
                }
            }
            if let existing = state.controller(forDisplayId: display.id) {
                var updated = existing.profile
                updated.bindDisplayIdentity(to: display)
                updated.fallbackName = display.name
                updated.bluetooth.enabled = false
                state.updateMonitor(updated)
            }
            return
        }

        // 当前已关闭 + 无线 ADB 已连接验证 -> 弹出精简两项菜单
        if adbReady {
            showBleMenu.toggle()
            return
        }

        // 当前已关闭 + 断网/无线 ADB 关闭但已保存过配对凭证 -> 直接恢复开启已保存的蓝牙通道
        if blePaired {
            mutateDraft(for: display.id) { d in
                d.bleEnabled = true
                d.bleMode = .auto
                d.bleStatus = nil
                d.bleStatusIsError = false
            }
            if let existing = state.controller(forDisplayId: display.id) {
                var updated = existing.profile
                updated.bindDisplayIdentity(to: display)
                updated.fallbackName = display.name
                updated.bluetooth.enabled = true
                state.updateMonitor(updated)
            }
        }
    }

    private func startOneClickBleProvision(for display: SystemDisplayInfo) {
        let draft = resolvedDraft(for: display)
        guard let address = Config.normalize(draft.adbIp), !draft.bleProvisioning else { return }
        let existingController = state.controller(forDisplayId: display.id)
        let existingToken = existingController.flatMap {
            $0.profile.bluetooth.hasPairedCredentials ? $0.profile.bluetooth.token : nil
        }

        mutateDraft(for: display.id) { d in
            d.bleMode = .auto
            d.bleEnabled = true
            d.bleProvisioning = true
            d.bleStatus = nil
            d.bleStatusIsError = false
        }

        let targetDisplay = display
        state.provisionBluetooth(address: address, existingToken: existingToken, progress: { _ in }) { outcome in
            switch outcome {
            case .success(let result):
                let formattedId = Config.formatDeviceId(result.deviceId)
                mutateDraft(for: targetDisplay.id) { d in
                    d.bleProvisioning = false
                    d.bleEnabled = true
                    d.blePaired = true
                    d.bleMode = .auto
                    d.bleDeviceId = formattedId
                    d.bleToken = result.token
                    d.blePeripheralUUID = nil
                    d.bleStatus = "已完成"
                    d.bleStatusIsError = false
                }
                let latestDraft = resolvedDraft(for: targetDisplay)
                state.upsertProfile(for: targetDisplay) { profile in
                    profile.name = latestDraft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
                    profile.bluetooth = BluetoothConfig(
                        enabled: true,
                        token: result.token,
                        deviceId: result.deviceId,
                        peripheralUUID: nil
                    )
                    profile.adb = AdbConfig(enabled: true, address: address)
                }

            case .failure(let failure):
                let stillPaired = state.controller(forDisplayId: targetDisplay.id)?.profile.bluetooth.hasPairedCredentials == true
                mutateDraft(for: targetDisplay.id) { d in
                    d.bleProvisioning = false
                    d.bleEnabled = stillPaired ? d.bleEnabled : false
                    d.bleStatus = failure.message
                    d.bleStatusIsError = true
                }
            }
        }
    }

    private func enterManualBleSetup(for display: SystemDisplayInfo) {
        mutateDraft(for: display.id) { d in
            d.bleMode = .manual
            d.bleEnabled = true
            d.bleStatus = nil
            d.bleStatusIsError = false
        }
    }

    private func saveManualBleConfig(for display: SystemDisplayInfo) {
        let draft = resolvedDraft(for: display)
        let trimmedToken = draft.bleToken.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmedToken.isEmpty,
              (try? BleProtocol.Command.auth(trimmedToken).encode()) != nil else {
            mutateDraft(for: display.id) { d in
                d.bleStatus = "请输入有效的配对 Token"
                d.bleStatusIsError = true
            }
            return
        }

        let trimmedId = draft.bleDeviceId.trimmingCharacters(in: .whitespacesAndNewlines)
        var normalizedDeviceId: String? = nil
        if !trimmedId.isEmpty {
            guard let parsed = Config.normalizeDeviceId(trimmedId) else {
                mutateDraft(for: display.id) { d in
                    d.bleStatus = "设备 ID 需为 8 位十六进制（如 651A-EBBB）"
                    d.bleStatusIsError = true
                }
                return
            }
            normalizedDeviceId = parsed
        }

        state.stopBleDiscovery()

        let normalizedAdb = Config.normalize(draft.adbIp) ?? ""
        state.upsertProfile(for: display) { profile in
            profile.name = draft.customName.trimmingCharacters(in: .whitespacesAndNewlines)
            profile.bluetooth = BluetoothConfig(
                enabled: true,
                token: trimmedToken,
                deviceId: normalizedDeviceId,
                peripheralUUID: draft.blePeripheralUUID
            )
            if draft.adbEnabled && !normalizedAdb.isEmpty {
                profile.adb = AdbConfig(enabled: true, address: normalizedAdb)
            }
        }

        mutateDraft(for: display.id) { d in
            d.bleEnabled = true
            d.blePaired = true
            d.bleMode = .auto
            d.bleToken = trimmedToken
            if let normalizedDeviceId {
                d.bleDeviceId = Config.formatDeviceId(normalizedDeviceId)
            }
            d.bleStatus = "已完成"
            d.bleStatusIsError = false
        }
    }

    // MARK: - 页签 2：通用与快捷键

    private var generalPaneView: some View {
        let p = palette
        let needsAccessibility = state.wantsMediaKeyTap && !state.volumeTapActive
        let needsLoginApproval = state.launchAtLoginStatus.requiresApproval
        let hasUpdateAvailable: Bool = {
            if case .available = state.updateState { return true }
            return false
        }()
        // 全屏最多仅保留 1 枚主操作墨黑玻璃胶囊，按紧急程度排优
        let accessibilityIsProminent = needsAccessibility
        let loginApprovalIsProminent = !needsAccessibility && needsLoginApproval
        let downloadUpdateIsProminent = !needsAccessibility && !needsLoginApproval && hasUpdateAvailable

        return ScrollView(showsIndicators: false) {
            VStack(alignment: .leading, spacing: 20) {
                // 分组 1：启动与外观
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "启动与外观", subtitle: "系统集成", size: 17)
                        .padding(.horizontal, 4)

                    AirCard {
                        VStack(alignment: .leading, spacing: 12) {
                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "power")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("登录时自动启动")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("进入 macOS 桌面后自动在菜单栏静默运行并连接显示器")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                }
                                Spacer(minLength: 12)
                                InkToggle(
                                    isOn: Binding(
                                        get: { state.launchAtLoginEnabled },
                                        set: { state.setLaunchAtLogin($0) }
                                    )
                                )
                            }

                            if state.launchAtLoginStatus.requiresApproval {
                                VStack(alignment: .leading, spacing: 8) {
                                    Label(
                                        "系统需要确认登录项权限：请在「系统设置 → 通用 → 登录项」中允许 MiDisplay。",
                                        systemImage: "exclamationmark.triangle.fill"
                                    )
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.ember)
                                    .fixedSize(horizontal: false, vertical: true)

                                    HStack(spacing: 8) {
                                        Button("打开登录项设置") {
                                            state.openLoginItemsSettings()
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: loginApprovalIsProminent, height: 28))

                                        Button("重新检测") {
                                            state.refreshLaunchAtLoginStatus()
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                    }
                                }
                                .padding(10)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .background(
                                    p.emberWash,
                                    in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                )
                            } else if let loginError = state.launchAtLoginError {
                                Label(loginError, systemImage: "exclamationmark.circle.fill")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.ember)
                                    .fixedSize(horizontal: false, vertical: true)
                            }

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)

                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "dock.rectangle")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("在 Dock 中显示应用图标")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("点击 Dock 图标可随时打开独立主控制窗口")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                }
                                Spacer(minLength: 12)
                                InkToggle(isOn: $state.showDockIcon)
                            }

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)

                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "checkmark.shield")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("系统权限引导")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("检查本地网络、蓝牙与辅助功能授权状态")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                }
                                Spacer(minLength: 12)
                                Button("打开权限引导") {
                                    state.openOnboarding()
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))
                            }
                        }
                    }
                }

                // 分组 2：键盘快捷键
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "键盘快捷键", subtitle: "亮度与音量", size: 17)
                        .padding(.horizontal, 4)

                    AirCard {
                        VStack(alignment: .leading, spacing: 12) {
                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "sun.max")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("接管键盘亮度键（F1 / F2）")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("按鼠标指针所在屏幕自动调对应外接显示器亮度；在 MacBook 内置屏或按住 ⌥ Option 时放行原生亮度")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                        .fixedSize(horizontal: false, vertical: true)
                                }
                                Spacer(minLength: 12)
                                InkToggle(isOn: $state.captureBrightnessKeys)
                            }

                            if !state.controllers.isEmpty || !state.externalControllers.isEmpty {
                                HStack(spacing: 12) {
                                    Text("亮度键控制目标")
                                        .font(.system(size: 13.5, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                        .padding(.leading, 44)
                                    Spacer()
                                    Picker("", selection: brightnessTargetTagBinding) {
                                        Text("跟随鼠标所在屏幕").tag("cursor")
                                        Text("跟随面板当前选中").tag("selected")
                                        ForEach(state.controllers) { controller in
                                            Text("固定：\(state.resolvedMonitorName(for: controller))").tag("monitor:\(controller.id.uuidString)")
                                        }
                                        ForEach(state.externalControllers) { ext in
                                            Text("固定：\(ext.displayName)").tag("monitor:\(ext.id.uuidString)")
                                        }
                                    }
                                    .labelsHidden()
                                    .frame(width: 220)
                                }
                            }

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)

                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "speaker.wave.2")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("接管键盘音量键（静音 / 音量 ±）")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("在 MacBook 内置屏上自动调节原生音量；按住 ⌥ Option 可临时调节系统音量")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                        .fixedSize(horizontal: false, vertical: true)
                                }
                                Spacer(minLength: 12)
                                InkToggle(isOn: $state.captureVolumeKeys)
                            }

                            if !state.controllers.isEmpty || !state.externalControllers.isEmpty {
                                HStack(spacing: 12) {
                                    Text("音量键控制目标")
                                        .font(.system(size: 13.5, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                        .padding(.leading, 44)
                                    Spacer()
                                    Picker("", selection: volumeTargetTagBinding) {
                                        Text("跟随鼠标所在屏幕").tag("cursor")
                                        Text("跟随面板当前选中").tag("selected")
                                        ForEach(state.controllers) { controller in
                                            Text("固定：\(state.resolvedMonitorName(for: controller))").tag("monitor:\(controller.id.uuidString)")
                                        }
                                        ForEach(state.externalControllers) { ext in
                                            Text("固定：\(ext.displayName)").tag("monitor:\(ext.id.uuidString)")
                                        }
                                    }
                                    .labelsHidden()
                                    .frame(width: 220)
                                }
                            }

                            HStack(spacing: 12) {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("智能音频输出路由")
                                        .font(.system(size: 13.5, weight: .medium))
                                        .foregroundStyle(p.titanium)
                                    Text(activeAudioOutputSummary)
                                        .font(.system(size: 11.5))
                                        .foregroundStyle(p.titanium2)
                                        .fixedSize(horizontal: false, vertical: true)
                                }
                                .padding(.leading, 44)
                                Spacer(minLength: 10)
                                Picker("", selection: $state.audioVolumeRoutingMode) {
                                    Text("跟随当前音频输出设备").tag(AudioVolumeRoutingMode.followActiveOutputDevice)
                                    Text("始终控制光标所在显示器").tag(AudioVolumeRoutingMode.alwaysControlCursorMonitor)
                                }
                                .labelsHidden()
                                .frame(width: 220)
                            }

                            Rectangle()
                                .fill(p.hairline)
                                .frame(height: 0.5)
                                .padding(.leading, 44)

                            HStack(spacing: 12) {
                                AirIconWell(systemImage: "rectangle.on.rectangle")
                                VStack(alignment: .leading, spacing: 2) {
                                    Text("显示显示器自带音量条")
                                        .font(.system(size: 14, weight: .medium))
                                        .foregroundStyle(p.ink)
                                    Text("默认关闭，仅显示 Mac 桌面原生音量浮层；开启后调音量时同步弹出显示器 OSD")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                        .fixedSize(horizontal: false, vertical: true)
                                }
                                Spacer(minLength: 12)
                                InkToggle(isOn: $state.showMonitorVolumeOsd)
                            }

                            if state.wantsMediaKeyTap {
                                Rectangle()
                                    .fill(p.hairline)
                                    .frame(height: 0.5)
                                    .padding(.leading, 44)
                                permissionStatusView(p, isProminent: accessibilityIsProminent)
                            }
                        }
                    }
                }

                // 分组 3：全局切源快捷键
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "全局切源快捷键", subtitle: "软 KVM · 免辅助功能权限", size: 17)
                        .padding(.horizontal, 4)

                    GlobalInputHotkeySettingsCard(state: state)
                }

                // 分组 4：异机分屏防越界
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "异机分屏防越界", subtitle: "双机多屏 · 原生拓扑隔离", size: 17)
                        .padding(.horizontal, 4)

                    AirCard {
                        HStack(spacing: 12) {
                            AirIconWell(systemImage: "display.2")
                            VStack(alignment: .leading, spacing: 2) {
                                Text("异机分屏自动软断开拓扑")
                                    .font(.system(size: 14, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("显示器切至其他电脑且本机仍有可见屏时，自动从系统显示拓扑临时断开该屏幕，彻底消除鼠标越界与隐身窗口，切回本机时自动重连恢复")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer(minLength: 12)
                            InkToggle(isOn: $state.offHostAutoDisconnectEnabled)
                                .accessibilityLabel("异机分屏自动软断开拓扑")
                        }
                    }
                }

                // 分组 5：关于与更新
                VStack(alignment: .leading, spacing: 10) {
                    AirSectionHeader(title: "关于 MiDisplay", subtitle: "v\(state.currentAppVersion)", size: 17)
                        .monospacedDigit()
                        .padding(.horizontal, 4)

                    AboutAndUpdateSettingsCard(
                        state: state,
                        downloadIsProminent: downloadUpdateIsProminent
                    )

                    DiagnosticsLogCard(state: state)
                }

                Text("MiDisplay · v\(state.currentAppVersion)")
                    .font(.system(size: 12, weight: .medium).monospacedDigit())
                    .foregroundStyle(p.titanium2)
                    .frame(maxWidth: .infinity, alignment: .center)
                    .padding(.top, 2)
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 24)
        }
        .softTopScrollEdge()
    }

    private var activeAudioOutputSummary: String {
        guard let output = state.activeAudioOutput else {
            return "未检测到默认音频输出设备；跟随模式下蓝牙耳机或内置扬声器活跃时自动放行系统音量键"
        }
        let transportLabel: String = {
            switch output.transport {
            case .hdmi: return "HDMI 显示器音频"
            case .displayPort: return "DisplayPort 显示器音频"
            case .thunderbolt: return "Thunderbolt 显示器音频"
            case .bluetooth: return "蓝牙音频"
            case .usb: return "USB 音频设备"
            case .builtIn: return "内置扬声器 / 耳机"
            case .virtual: return "虚拟音频设备"
            case .unknown: return "其他音频设备"
            }
        }()
        if state.audioVolumeRoutingMode == .followActiveOutputDevice {
            return output.isExternalDisplayAudio
                ? "当前输出：\(transportLabel)（已自动接管外接显示器音量）"
                : "当前输出：\(transportLabel)（自动放行 macOS 原生音量键）"
        }
        return "当前输出：\(transportLabel)（已强制控制光标所在显示器音量）"
    }

    private var brightnessTargetTagBinding: Binding<String> {
        Binding<String>(
            get: {
                switch state.brightnessKeyTarget {
                case .cursor: return "cursor"
                case .selected: return "selected"
                case .monitor(let id): return "monitor:\(id.uuidString)"
                }
            },
            set: { tag in
                if tag == "cursor" {
                    state.brightnessKeyTarget = .cursor
                } else if tag == "selected" {
                    state.brightnessKeyTarget = .selected
                } else if tag.hasPrefix("monitor:"),
                          let uuid = UUID(uuidString: String(tag.dropFirst("monitor:".count))) {
                    state.brightnessKeyTarget = .monitor(uuid)
                }
            }
        )
    }

    private var volumeTargetTagBinding: Binding<String> {
        Binding<String>(
            get: {
                switch state.volumeKeyTarget {
                case .cursor: return "cursor"
                case .selected: return "selected"
                case .monitor(let id): return "monitor:\(id.uuidString)"
                }
            },
            set: { tag in
                if tag == "cursor" {
                    state.volumeKeyTarget = .cursor
                } else if tag == "selected" {
                    state.volumeKeyTarget = .selected
                } else if tag.hasPrefix("monitor:"),
                          let uuid = UUID(uuidString: String(tag.dropFirst("monitor:".count))) {
                    state.volumeKeyTarget = .monitor(uuid)
                }
            }
        )
    }

    @ViewBuilder
    private func permissionStatusView(_ p: DS.Palette, isProminent: Bool) -> some View {
        if state.volumeTapActive {
            HStack(spacing: 12) {
                AirIconWell(systemImage: "hand.raised")
                Text("辅助功能权限")
                    .font(.system(size: 14, weight: .medium))
                    .foregroundStyle(p.ink)
                Spacer()
                StatusPill(text: "已授权并生效", isOnline: true)
            }
        } else {
            VStack(alignment: .leading, spacing: 8) {
                Label(
                    state.accessibilityGranted
                        ? "事件拦截未生效，请重新检测或在「辅助功能 / 设备控制和数据访问」中重新勾选。"
                        : "需要授予「辅助功能」（macOS 27 为「设备控制和数据访问」）权限才能接管键盘亮度键与音量键。",
                    systemImage: "exclamationmark.triangle.fill"
                )
                .font(.system(size: 12))
                .foregroundStyle(p.ember)
                .fixedSize(horizontal: false, vertical: true)

                HStack(spacing: 8) {
                    Button("打开系统设置") { state.openAccessibilitySettings() }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: isProminent, height: 28))
                    Button("重新检测") { state.refreshVolumeKeyCapture() }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                }
            }
            .padding(10)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(p.emberWash, in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        }
    }

    private struct GlobalInputHotkeySettingsCard: View {
        @ObservedObject var state: AppState

        @Environment(\.colorScheme) private var colorScheme
        @Environment(\.colorSchemeContrast) private var colorContrast
        @Environment(\.accessibilityReduceMotion) private var reduceMotion

        @State private var recordingSource: InputSource?
        @State private var recordingHint: String?
        @State private var keyMonitor: Any?

        private var palette: DS.Palette {
            DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        }

        var body: some View {
            let p = palette
            AirCard {
                VStack(alignment: .leading, spacing: 12) {
                    HStack(spacing: 12) {
                        AirIconWell(systemImage: "arrow.triangle.swap")
                        VStack(alignment: .leading, spacing: 2) {
                            Text("快捷键控制目标")
                                .font(.system(size: 14, weight: .medium))
                                .foregroundStyle(p.ink)
                            Text(targetDescription)
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                        Spacer(minLength: 10)
                        Picker("", selection: targetTagBinding) {
                            Text("全部显示器同步切源").tag("allOnline")
                            Text("跟随鼠标所在屏幕").tag("cursor")
                            Text("跟随面板当前选中").tag("selected")
                            ForEach(state.controllers) { controller in
                                Text("指定：\(state.resolvedMonitorName(for: controller))").tag("monitor:\(controller.id.uuidString)")
                            }
                        }
                        .labelsHidden()
                        .frame(width: 220)
                    }

                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)
                        .padding(.leading, 44)

                    VStack(spacing: 8) {
                        ForEach(InputSource.supportedCases(for: state.unionSupportedInputSourceIds)) { source in
                            HotkeyRecorderRow(
                                source: source,
                                binding: state.inputHotkeys[source],
                                registrationStatus: state.inputHotkeyStatuses[source],
                                isRecording: recordingSource == source,
                                palette: p,
                                reduceMotion: reduceMotion,
                                onToggleRecord: {
                                    if recordingSource == source {
                                        stopRecording()
                                    } else {
                                        startRecording(for: source)
                                    }
                                },
                                onClear: {
                                    if recordingSource == source {
                                        stopRecording()
                                    }
                                    state.setInputHotkey(nil, for: source)
                                }
                            )
                        }
                    }

                    if let recordingHint {
                        Label(recordingHint, systemImage: "info.circle.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(p.ember)
                            .fixedSize(horizontal: false, vertical: true)
                    } else if state.inputHotkeyStatuses.values.contains(where: \.hasError) {
                        Label(
                            "部分快捷键已被系统或其他应用占用，请点击高亮项改绑其他组合键。",
                            systemImage: "exclamationmark.triangle.fill"
                        )
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.ember)
                        .fixedSize(horizontal: false, vertical: true)
                    } else {
                        Text("点击右侧胶囊后按下带 ⌃、⌥ 或 ⌘ 的组合键（如 ⌃⌥1）即可保存，按 Esc 取消录制。")
                            .font(.system(size: 12))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }
            .onDisappear {
                stopRecording()
            }
        }

        private var targetDescription: String {
            switch state.inputHotkeyTarget {
            case .allOnline:
                return "一键将所有已连接外接显示器联动切换至同一信号源"
            case .cursor:
                return "切换鼠标所在屏幕对应的显示器，内置屏自动回退当前选中"
            case .selected:
                return "仅切换菜单栏或主面板当前选中的显示器"
            case .monitor(let id):
                let name = state.controllers.first(where: { $0.id == id }).map { state.resolvedMonitorName(for: $0) } ?? "所选显示器"
                return "始终固定切换「\(name)」的信号源"
            }
        }

        private var targetTagBinding: Binding<String> {
            Binding<String>(
                get: {
                    switch state.inputHotkeyTarget {
                    case .allOnline: return "allOnline"
                    case .cursor: return "cursor"
                    case .selected: return "selected"
                    case .monitor(let id):
                        if state.controllers.contains(where: { $0.id == id }) {
                            return "monitor:\(id.uuidString)"
                        }
                        return "allOnline"
                    }
                },
                set: { tag in
                    if tag == "allOnline" {
                        state.inputHotkeyTarget = .allOnline
                    } else if tag == "cursor" {
                        state.inputHotkeyTarget = .cursor
                    } else if tag == "selected" {
                        state.inputHotkeyTarget = .selected
                    } else if tag.hasPrefix("monitor:"),
                              let uuid = UUID(uuidString: String(tag.dropFirst("monitor:".count))) {
                        state.inputHotkeyTarget = .monitor(uuid)
                    }
                }
            )
        }

        private func startRecording(for source: InputSource) {
            removeMonitorOnly()
            recordingSource = source
            recordingHint = nil
            state.suspendGlobalHotkeys()
            NSApp.keyWindow?.makeFirstResponder(nil)

            keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { event in
                guard recordingSource != nil else { return event }
                if event.keyCode == HotkeyBinding.escapeKeyCode {
                    stopRecording()
                    return nil
                }

                let mods = HotkeyBinding.carbonModifiers(from: event.modifierFlags)
                let keyCode = UInt32(event.keyCode)

                guard let valid = HotkeyBinding.makeValid(keyCode: keyCode, carbonModifiers: mods) else {
                    if !HotkeyBinding.isBindableKeyCode(keyCode) {
                        return nil
                    }
                    recordingHint = "组合键需至少包含 ⌃ Control、⌥ Option 或 ⌘ Command 之一（按 Esc 取消）"
                    return nil
                }

                if let targetSource = recordingSource {
                    state.setInputHotkey(valid, for: targetSource)
                }
                stopRecording()
                return nil
            }
        }

        private func removeMonitorOnly() {
            if let keyMonitor {
                NSEvent.removeMonitor(keyMonitor)
                self.keyMonitor = nil
            }
        }

        private func stopRecording() {
            let wasRecording = recordingSource != nil || keyMonitor != nil
            removeMonitorOnly()
            recordingSource = nil
            recordingHint = nil
            if wasRecording {
                state.resumeGlobalHotkeys()
            }
        }
    }

    private struct HotkeyRecorderRow: View {
        let source: InputSource
        let binding: HotkeyBinding?
        let registrationStatus: InputHotkeyRegistrationStatus?
        let isRecording: Bool
        let palette: DS.Palette
        let reduceMotion: Bool
        let onToggleRecord: () -> Void
        let onClear: () -> Void

        @State private var hoveringButton = false
        @State private var hoveringClear = false

        private var conflictReason: String? {
            guard !isRecording, let status = registrationStatus, status.hasError else {
                return nil
            }
            return status.errorReason
        }

        var body: some View {
            let p = palette
            let hasConflict = conflictReason != nil
            AirInnerTile(radius: DS.innerTileRadius, padding: 8) {
                VStack(alignment: .leading, spacing: 6) {
                    HStack(spacing: 10) {
                        AirIconWell(systemImage: source.symbolName)

                        Text(source.displayName)
                            .font(.system(size: 14, weight: .medium))
                            .foregroundStyle(p.ink)

                        if hasConflict {
                            Text(registrationStatus?.isConflict == true ? "快捷键冲突" : "注册失败")
                                .font(.system(size: 11, weight: .semibold))
                                .foregroundStyle(p.ember)
                                .padding(.horizontal, 7)
                                .padding(.vertical, 2)
                                .background(p.emberWash, in: Capsule())
                        }

                        Spacer(minLength: 8)

                        HStack(spacing: 6) {
                            Button(action: onToggleRecord) {
                                Text(buttonLabel)
                                    .font(buttonFont)
                                    .foregroundStyle(buttonTextColor(p, hasConflict: hasConflict))
                                    .padding(.horizontal, 12)
                                    .frame(minWidth: 112, minHeight: 28)
                                    .background {
                                        Capsule()
                                            .fill(buttonFill(p, hasConflict: hasConflict))
                                    }
                                    .overlay {
                                        if !isRecording {
                                            Capsule()
                                                .strokeBorder(
                                                    hasConflict ? p.ember.opacity(0.55) : p.hairline,
                                                    lineWidth: hasConflict ? 1 : 0.75
                                                )
                                        }
                                    }
                                    .contentShape(Capsule())
                            }
                            .buttonStyle(.plain)
                            .onHover { hoveringButton = $0 }
                            .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hoveringButton)
                            .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: isRecording)
                            .accessibilityLabel("\(source.displayName) 切源快捷键")
                            .accessibilityValue(isRecording ? "正在录制" : (binding?.displayString ?? "未绑定"))

                            if binding != nil {
                                Button(action: onClear) {
                                    Image(systemName: "xmark")
                                        .font(.system(size: 10, weight: .bold))
                                        .foregroundStyle(hoveringClear ? p.ink : p.titanium)
                                        .frame(width: 24, height: 24)
                                        .background(hoveringClear ? p.tileHover : p.surface, in: Circle())
                                        .overlay {
                                            Circle().strokeBorder(p.hairline, lineWidth: 0.5)
                                        }
                                        .contentShape(Circle())
                                }
                                .buttonStyle(.plain)
                                .onHover { hoveringClear = $0 }
                                .accessibilityLabel("清除 \(source.displayName) 快捷键")
                                .help("清除 \(source.displayName) 快捷键")
                            }
                        }
                    }

                    if let conflictReason {
                        Label(conflictReason, systemImage: "exclamationmark.triangle.fill")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(p.ember)
                            .fixedSize(horizontal: false, vertical: true)
                            .padding(.leading, 42)
                    }
                }
            }
        }

        private var buttonLabel: String {
            if isRecording {
                return "按下组合键（Esc 取消）"
            }
            return binding?.displayString ?? "点击录制…"
        }

        private var buttonFont: Font {
            if isRecording {
                return .system(size: 12, weight: .semibold)
            }
            if binding != nil {
                return .system(size: 12.5, weight: .semibold).monospacedDigit()
            }
            return .system(size: 12, weight: .medium)
        }

        private func buttonFill(_ p: DS.Palette, hasConflict: Bool) -> Color {
            if isRecording {
                return p.inkCapsuleFill
            }
            if hasConflict {
                return p.emberWash
            }
            return hoveringButton ? p.tileHover : p.surface
        }

        private func buttonTextColor(_ p: DS.Palette, hasConflict: Bool) -> Color {
            if isRecording {
                return p.inkCapsuleText
            }
            if hasConflict {
                return p.ember
            }
            return binding != nil ? p.ink : p.titanium
        }
    }

    private struct AboutAndUpdateSettingsCard: View {
        @ObservedObject var state: AppState
        let downloadIsProminent: Bool

        @Environment(\.colorScheme) private var colorScheme
        @Environment(\.colorSchemeContrast) private var colorContrast
        @State private var copiedCompatNotice = false

        private var palette: DS.Palette {
            DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        }

        var body: some View {
            let p = palette
            AirCard {
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .center, spacing: 12) {
                        AirIconWell(systemImage: "arrow.down.circle")

                        VStack(alignment: .leading, spacing: 2) {
                            Text("软件更新")
                                .font(.system(size: 14, weight: .medium))
                                .foregroundStyle(p.ink)
                            Text("从 GitHub Releases 检查最新 macOS 通用版（Apple Silicon + Intel）")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                        }

                        Spacer(minLength: 8)

                        HStack(spacing: 8) {
                            if state.isCheckingForUpdates {
                                ProgressView()
                                    .controlSize(.small)
                            }
                            Button(state.isCheckingForUpdates ? "检查中…" : "检查更新") {
                                state.checkForUpdates()
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))
                            .disabled(state.isUpdateBusy)
                        }
                    }

                    switch state.updateState {
                    case .idle, .checking:
                        EmptyView()

                    case .upToDate(let current):
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)
                            .padding(.leading, 44)
                        HStack {
                            Text("版本状态")
                                .font(.system(size: 13.5, weight: .medium))
                                .foregroundStyle(p.titanium)
                                .padding(.leading, 44)
                            Spacer()
                            StatusPill(text: "已是最新版本（v\(current)）", isOnline: true)
                        }

                    case .available(let version, _, _, _, let releasePageURL):
                        AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                            HStack(alignment: .center, spacing: 12) {
                                VStack(alignment: .leading, spacing: 3) {
                                    Text("发现新版本 v\(version)")
                                        .font(.system(size: 14, weight: .semibold).monospacedDigit())
                                        .foregroundStyle(p.ink)
                                    Text("无需卸载旧版，点击即可自动下载、校验并覆盖重启")
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                        .fixedSize(horizontal: false, vertical: true)
                                }

                                Spacer(minLength: 8)

                                HStack(spacing: 8) {
                                    Button("更新日志") {
                                        NSWorkspace.shared.open(releasePageURL)
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                                    Button("一键更新 v\(version)") {
                                        state.installAvailableUpdate()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: downloadIsProminent, height: 28))
                                }
                            }
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                    case .downloading(let version, let progress):
                        AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                            VStack(alignment: .leading, spacing: 8) {
                                HStack(alignment: .center, spacing: 10) {
                                    Text("正在下载 v\(version)")
                                        .font(.system(size: 13.5, weight: .semibold).monospacedDigit())
                                        .foregroundStyle(p.ink)
                                    Spacer(minLength: 8)
                                    Text("\(Int((progress * 100).rounded()))%")
                                        .font(.system(size: 12.5, weight: .semibold).monospacedDigit())
                                        .foregroundStyle(p.titanium)
                                    Button("取消") {
                                        state.cancelUpdateDownload()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                                }

                                GeometryReader { proxy in
                                    ZStack(alignment: .leading) {
                                        Capsule(style: .continuous)
                                            .fill(p.hairline)
                                        Capsule(style: .continuous)
                                            .fill(p.ink)
                                            .frame(width: max(6, proxy.size.width * CGFloat(progress)))
                                    }
                                }
                                .frame(height: 5)
                            }
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                    case .verifying(let version):
                        AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                            HStack(spacing: 10) {
                                ProgressView()
                                    .controlSize(.small)
                                Text("正在校验 v\(version) 签名与完整性…")
                                    .font(.system(size: 13, weight: .medium).monospacedDigit())
                                    .foregroundStyle(p.ink)
                                Spacer(minLength: 0)
                            }
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                    case .installing(let version):
                        AirInnerTile(radius: DS.innerTileRadius, padding: 12) {
                            HStack(spacing: 10) {
                                ProgressView()
                                    .controlSize(.small)
                                Text("正在覆盖安装 v\(version) 并重启应用…")
                                    .font(.system(size: 13, weight: .medium).monospacedDigit())
                                    .foregroundStyle(p.ink)
                                Spacer(minLength: 0)
                            }
                        }
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.5)
                        }

                    case .failed(let message, let fallbackURL):
                        Rectangle()
                            .fill(p.hairline)
                            .frame(height: 0.5)
                            .padding(.leading, 44)
                        HStack(alignment: .center, spacing: 10) {
                            Label(message, systemImage: "exclamationmark.triangle.fill")
                                .font(.system(size: 12))
                                .foregroundStyle(p.ember)
                                .fixedSize(horizontal: false, vertical: true)
                            Spacer(minLength: 8)
                            if let fallbackURL {
                                Button("手动下载") {
                                    NSWorkspace.shared.open(fallbackURL)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                            }
                        }
                        .padding(.leading, 44)
                    }
                }
            }
        }
    }

    private struct DiagnosticsLogCard: View {
        @ObservedObject var state: AppState

        @Environment(\.colorScheme) private var colorScheme
        @Environment(\.colorSchemeContrast) private var colorContrast
        @State private var copiedCompatNotice = false

        private var palette: DS.Palette {
            DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        }

        var body: some View {
            let p = palette
            AirCard {
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .center, spacing: 12) {
                        AirIconWell(systemImage: "doc.text.magnifyingglass")

                        VStack(alignment: .leading, spacing: 2) {
                            Text("诊断与日志")
                                .font(.system(size: 14, weight: .medium))
                                .foregroundStyle(p.ink)
                            Text("已记录 \(state.logSizeDescription) · 最多保留 \(AppLogger.formattedByteSize(AppLogger.defaultMaxTotalSizeBytes))（自动轮转脱敏）")
                                .font(.system(size: 12).monospacedDigit())
                                .foregroundStyle(p.titanium)
                        }

                        Spacer(minLength: 0)
                    }

                    Rectangle()
                        .fill(p.hairline)
                        .frame(height: 0.5)
                        .padding(.leading, 44)

                    HStack(alignment: .center, spacing: 12) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("详细调试日志")
                                .font(.system(size: 13.5, weight: .medium))
                                .foregroundStyle(p.ink)
                            Text("记录屏幕重配标志与高频通道细节，排障时按需开启")
                                .font(.system(size: 12))
                                .foregroundStyle(p.titanium)
                                .fixedSize(horizontal: false, vertical: true)
                        }

                        Spacer(minLength: 12)

                        InkToggle(isOn: $state.debugLoggingEnabled)
                            .accessibilityLabel("详细调试日志")
                    }
                    .padding(.leading, 44)

                    if let notice = state.diagnosticLogNotice, !notice.isEmpty {
                        Label(
                            notice,
                            systemImage: state.diagnosticLogNoticeIsError
                                ? "exclamationmark.triangle.fill"
                                : "checkmark.circle"
                        )
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(state.diagnosticLogNoticeIsError ? p.ember : p.titanium)
                        .fixedSize(horizontal: false, vertical: true)
                        .padding(.leading, 44)
                    }

                    if copiedCompatNotice {
                        Label("已复制脱敏兼容报告至剪贴板（不含 IP / 序列号 / 用户名）", systemImage: "checkmark.circle.fill")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.jade)
                            .fixedSize(horizontal: false, vertical: true)
                            .padding(.leading, 44)
                    }

                    HStack(spacing: 8) {
                        Button("打开日志目录") {
                            state.openLogsInFinder()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Button("导出诊断日志") {
                            state.exportDiagnosticLog()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Button("复制脱敏兼容报告") {
                            _ = state.copySanitizedCompatibilityReportToPasteboard()
                            copiedCompatNotice = true
                            DispatchQueue.main.asyncAfter(deadline: .now() + 3.5) {
                                copiedCompatNotice = false
                            }
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Button("清空日志") {
                            state.clearLogs()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                        Spacer(minLength: 0)
                    }
                    .padding(.leading, 44)
                }
            }
            .onAppear {
                state.refreshLogSize()
            }
        }
    }
}

// MARK: - 屏幕设置专用子组件

private struct DragGripDots: View {
    var body: some View {
        HStack(spacing: 2) {
            VStack(spacing: 2) {
                Circle().frame(width: 2, height: 2)
                Circle().frame(width: 2, height: 2)
                Circle().frame(width: 2, height: 2)
            }
            VStack(spacing: 2) {
                Circle().frame(width: 2, height: 2)
                Circle().frame(width: 2, height: 2)
                Circle().frame(width: 2, height: 2)
            }
        }
        .opacity(0.78)
        .accessibilityHidden(true)
    }
}

private struct ScreenIpPillView: View {
    enum PillState {
        case connected
        case neutral
        case failed
    }

    let ip: String
    let state: PillState
    let onUnlink: (() -> Void)?

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hoveringUnlink = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let fg: Color = {
            switch state {
            case .connected: return p.jade
            case .neutral: return p.ink
            case .failed: return p.ember
            }
        }()
        let bg: Color = {
            switch state {
            case .connected: return p.jadeWash
            case .neutral: return p.surface
            case .failed: return p.emberWash
            }
        }()
        let border: Color = {
            switch state {
            case .connected: return p.jade.opacity(0.28)
            case .neutral: return p.hairline
            case .failed: return p.ember.opacity(0.28)
            }
        }()
        let pillRadius = DS.concentricRadius(outer: DS.innerTileRadius, inset: 4)

        HStack(spacing: 6) {
            DragGripDots()
                .foregroundStyle(state == .neutral ? p.titanium : fg)

            Text(ip)
                .font(.system(size: 12, weight: .semibold, design: .monospaced))
                .foregroundStyle(fg)
                .lineLimit(1)
                .truncationMode(.middle)

            Spacer(minLength: 2)

            if let onUnlink {
                Button(action: onUnlink) {
                    Image(systemName: "xmark")
                        .font(.system(size: 9.5, weight: .bold))
                        .foregroundStyle(state == .neutral ? p.titanium : fg)
                        .frame(width: 20, height: 20)
                        .background(
                            hoveringUnlink ? p.ink.opacity(colorScheme == .dark ? 0.16 : 0.08) : Color.clear,
                            in: Circle()
                        )
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .onHover { hoveringUnlink = $0 }
                .accessibilityLabel("解绑 IP")
                .help("解除该屏幕的 IP 绑定")
            }
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(bg, in: RoundedRectangle(cornerRadius: pillRadius, style: .continuous))
        .overlay {
            RoundedRectangle(cornerRadius: pillRadius, style: .continuous)
                .strokeBorder(border, lineWidth: 0.75)
        }
        .contentShape(RoundedRectangle(cornerRadius: pillRadius, style: .continuous))
    }
}

private struct ScreenStatusPill: View {
    enum Style {
        case online
        case error
        case neutral
    }

    let text: String
    let style: Style

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let fg: Color = {
            switch style {
            case .online: return p.jade
            case .error: return p.ember
            case .neutral: return p.titanium
            }
        }()
        let bg: Color = {
            switch style {
            case .online: return p.jadeWash
            case .error: return p.emberWash
            case .neutral: return p.tile
            }
        }()

        HStack(spacing: 5) {
            if style != .neutral {
                Circle()
                    .fill(fg)
                    .frame(width: 6, height: 6)
            }
            Text(text)
                .font(.system(size: 12, weight: .semibold).monospacedDigit())
                .foregroundStyle(fg)
                .lineLimit(1)
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 4)
        .background(bg, in: Capsule())
        .fixedSize()
    }
}

private struct BleSwitchControl: View {
    let isOn: Bool
    let isDisabled: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: {
            guard !isDisabled else { return }
            action()
        }) {
            let trackColor = isOn ? p.inkCapsuleFill : p.tile
            let knobColor = isOn ? p.inkCapsuleText : Color.white

            ZStack(alignment: isOn ? .trailing : .leading) {
                Capsule()
                    .fill(trackColor)
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: isOn ? 0 : 0.75)
                    }
                    .frame(width: 40, height: 24)

                Circle()
                    .fill(knobColor)
                    .frame(width: 18, height: 18)
                    .shadow(color: Color.black.opacity(0.16), radius: 2, x: 0, y: 1)
                    .padding(3)
            }
            .animation(reduceMotion ? nil : .spring(response: 0.22, dampingFraction: 0.85), value: isOn)
            .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.45 : 1.0)
    }
}

/// 点击蓝牙开关弹出的精简配置菜单（严格单行不换行）
private struct BleSetupPopoverMenu: View {
    let onOneClick: () -> Void
    let onManual: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var hoveringOneClick = false
    @State private var hoveringManual = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        VStack(alignment: .leading, spacing: 2) {
            Button(action: onOneClick) {
                HStack(spacing: 12) {
                    Text("通过 ADB 一键配置")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(hoveringOneClick ? p.inkCapsuleText : p.ink)
                        .lineLimit(1)
                        .fixedSize(horizontal: true, vertical: false)

                    Spacer(minLength: 8)

                    Text("推荐")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(hoveringOneClick ? p.inkCapsuleText : p.ink)
                        .padding(.horizontal, 7)
                        .padding(.vertical, 2)
                        .background {
                            Capsule().fill(
                                hoveringOneClick
                                    ? p.inkCapsuleText.opacity(0.18)
                                    : p.tile
                            )
                        }
                        .fixedSize(horizontal: true, vertical: false)
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
                .background(
                    hoveringOneClick ? p.inkCapsuleFill : Color.clear,
                    in: RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                )
                .contentShape(RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous))
            }
            .buttonStyle(.plain)
            .onHover { hoveringOneClick = $0 }

            Button(action: onManual) {
                HStack(spacing: 12) {
                    Text("自行配置")
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(hoveringManual ? p.inkCapsuleText : p.ink)
                        .lineLimit(1)
                        .fixedSize(horizontal: true, vertical: false)

                    Spacer(minLength: 8)
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
                .background(
                    hoveringManual ? p.inkCapsuleFill : Color.clear,
                    in: RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                )
                .contentShape(RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous))
            }
            .buttonStyle(.plain)
            .onHover { hoveringManual = $0 }
        }
        .padding(6)
        .frame(minWidth: 218)
        .fixedSize(horizontal: true, vertical: true)
    }
}
