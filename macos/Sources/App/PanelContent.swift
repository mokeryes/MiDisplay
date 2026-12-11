import SwiftUI
import AppKit

/// 点击 Dock 图标时唤出的主控制窗口（复用与菜单栏一致的 PanelContent，底层铺设 Air 光感画布）
@MainActor
final class MainWindowController: NSObject, NSWindowDelegate {
    static let shared = MainWindowController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    func show(state: AppState) {
        boundState = state
        let root = PanelWindowShell(state: state)

        if let window {
            window.contentView = NSHostingView(rootView: root)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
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
        newWindow.contentView = NSHostingView(rootView: root)
        newWindow.isReleasedWhenClosed = false
        newWindow.delegate = self
        newWindow.center()
        newWindow.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        window = newWindow
    }

    func windowWillClose(_ notification: Notification) {
        boundState?.applyDockPolicy()
    }
}

private struct PanelWindowShell: View {
    @ObservedObject var state: AppState

    var body: some View {
        ZStack {
            AirBackdrop()
            ScrollView(showsIndicators: false) {
                PanelContent(state: state, isStandaloneWindow: true)
            }
        }
    }
}

// MARK: - 主控制面板（菜单栏 .window 弹窗与 Dock 主窗口共用：Air 画布 + 22 pt 悬浮白卡 + 单色墨黑胶囊）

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

        VStack(alignment: .leading, spacing: 12) {
            topHeaderBar

            if state.controllers.count >= 2 {
                segmentedMonitorCapsule
            }

            if let controller = state.selectedController {
                MonitorPanelBody(
                    controller: controller,
                    showMultiMonitorSync: state.controllers.count >= 2,
                    hasAnyOnlineMonitor: state.controllers.contains(where: \.online),
                    showPictureControls: visibility.showPictureControls,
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
        .frame(width: isStandaloneWindow ? nil : 376, alignment: .topLeading)
        .background {
            if !isStandaloneWindow {
                AirBackdrop()
            }
        }
    }

    // MARK: - 顶部光学导航栏（左：眉标 + 粗体标题；右：双悬浮圆钮）

    private var topHeaderBar: some View {
        let p = palette
        return HStack(alignment: .center, spacing: 10) {
            VStack(alignment: .leading, spacing: 2) {
                Text(headerEyebrow)
                    .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                    .foregroundStyle(p.titanium)
                    .lineLimit(1)
                Text(state.selectedController.map { state.resolvedMonitorName(for: $0) } ?? "MiDisplay")
                    .font(.system(size: 20, weight: .bold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .truncationMode(.middle)
            }

            Spacer(minLength: 8)

            HStack(spacing: 8) {
                GlassCircleButton(systemImage: "arrow.clockwise", label: "刷新状态并测速（⌘R）") {
                    state.refreshSystemDisplays()
                    if let current = state.selectedController {
                        current.refresh()
                    } else {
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

    private var headerEyebrow: String {
        if let controller = state.selectedController {
            let prefix = state.controllers.count >= 2 ? "\(state.controllers.count) 台显示器 · " : ""
            return prefix + controller.statusSummary
        }
        return "多显示器硬件控制"
    }

    // MARK: - 悬浮胶囊多显示器切换器（选中为墨黑胶囊，绝非蓝色）

    private var segmentedMonitorCapsule: some View {
        let p = palette
        return HStack(spacing: 4) {
            ForEach(state.controllers) { controller in
                let selected = controller.id == state.selectedController?.id
                SegmentedMonitorTab(
                    controller: controller,
                    title: state.resolvedMonitorName(for: controller),
                    selected: selected
                ) {
                    state.selectMonitor(controller.id)
                }
            }
        }
        .padding(4)
        .background {
            Capsule()
                .fill(p.glassFill)
        }
        .overlay {
            Capsule()
                .strokeBorder(p.glassBorder, lineWidth: 0.85)
        }
        .overlay {
            Capsule()
                .strokeBorder(p.glassOuterStroke, lineWidth: 0.5)
        }
        .shadow(color: p.cardShadow, radius: 10, x: 0, y: 3)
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
                                Text("⇄ 互换对应")
                                    .font(.system(size: 11.5, weight: .semibold))
                                    .foregroundStyle(p.ink.opacity(0.90))
                                    .padding(.horizontal, 10)
                                    .frame(height: 24)
                                    .background(p.tile, in: Capsule())
                                    .overlay {
                                        Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                                    }
                                    .contentShape(Capsule())
                            }
                            .buttonStyle(.plain)
                            .accessibilityLabel("互换两台显示器屏幕对应关系")
                            .help("两台显示器亮度跟随反了？点击一键互换屏幕对应关系")
                        }
                        if state.hasDisabledSystemDisplay && state.displayPowerSupported {
                            Button("全部开启") {
                                state.enableAllSystemDisplays()
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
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
                        HStack(spacing: 10) {
                            ZStack {
                                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                                    .fill(p.tile)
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
                                    .font(.system(size: 11.5).monospacedDigit())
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
                        .padding(.horizontal, 10)
                        .padding(.vertical, 8)
                        .background {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .fill(p.tile.opacity(0.65))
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
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(p.ember)
                            .lineLimit(1)
                    }
                } else {
                    Text("显示拓扑")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                }

                Spacer(minLength: 6)

                Button(isBusy ? "重建中…" : "重建显示拓扑") {
                    state.rebuildDisplayTopology()
                }
                .buttonStyle(InkCapsuleButtonStyle(prominent: hasMissingExternalDisplay, height: 26))
                .disabled(isBusy)
                .fixedSize()
                .accessibilityLabel("重建显示拓扑")
                .help("手动释放带宽锁并重新握手唤醒未识别的外接显示器")
            }

            if case .failed(let reason) = phase, !isBusy {
                Text(reason)
                    .font(.system(size: 11.5))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    // MARK: - 极简克制的底部退出行

    private var quietFooter: some View {
        let p = palette
        return HStack {
            Text("MiDisplay")
                .font(.system(size: 11.5, weight: .medium))
                .foregroundStyle(p.titanium2)
            Spacer()
            Button("退出") {
                NSApplication.shared.terminate(nil)
            }
            .buttonStyle(.plain)
            .font(.system(size: 12, weight: .medium))
            .foregroundStyle(p.titanium)
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
            .contentShape(Capsule())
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
                        Text("尚未配置显示器")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("每台显示器可独立或同时启用蓝牙与无线 ADB，自动走延迟更低的通道。")
                            .font(.system(size: 12.5))
                            .foregroundStyle(p.titanium)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }

                HStack {
                    Spacer()
                    Button {
                        if state.permissionSnapshot.allGranted {
                            Config.onboardingCompleted = true
                            state.openSettings(pane: .monitors)
                        } else {
                            state.openOnboarding()
                        }
                    } label: {
                        Label(
                            state.permissionSnapshot.allGranted ? "去设置显示器" : "开始设置引导",
                            systemImage: "arrow.right"
                        )
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 36))
                }
            }
        }
    }
}

// MARK: - 多显示器切换胶囊项

private struct SegmentedMonitorTab: View {
    @ObservedObject var controller: MonitorController
    let title: String
    let selected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            HStack(spacing: 5) {
                Image(systemName: controller.online ? "circle.fill" : "circle.dashed")
                    .font(.system(size: 6, weight: .bold))
                    .foregroundStyle(
                        selected
                            ? (controller.online ? p.jade : p.inkCapsuleText.opacity(0.55))
                            : (controller.online ? p.jade : p.titanium2)
                    )
                Text(title)
                    .font(.system(size: 12.5, weight: selected ? .semibold : .medium))
                    .foregroundStyle(selected ? p.inkCapsuleText : p.titanium)
                    .lineLimit(1)
                    .truncationMode(.middle)
            }
            .frame(maxWidth: .infinity)
            .frame(height: 30)
            .padding(.horizontal, 8)
            .background {
                if selected {
                    Capsule()
                        .fill(p.inkCapsuleFill)
                }
            }
            .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .animation(reduceMotion ? nil : .easeOut(duration: 0.16), value: selected)
        .accessibilityLabel(title)
        .accessibilityValue(controller.online ? "在线" : "离线")
    }
}

// MARK: - 单台红米显示器控制卡片组

private struct MonitorPanelBody: View {
    @ObservedObject var controller: MonitorController
    let showMultiMonitorSync: Bool
    let hasAnyOnlineMonitor: Bool
    let showPictureControls: Bool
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
                        StatusPill(text: shortStatusBadge, isOnline: controller.online)
                    }

                    LazyVGrid(columns: [GridItem(.flexible(), spacing: 8), GridItem(.flexible(), spacing: 8)], spacing: 8) {
                        ForEach(SourceItem.all) { item in
                            let selected = controller.online && controller.currentSource == item.id
                            let canSwitch = controller.online || (showMultiMonitorSync && syncInputSwitch && hasAnyOnlineMonitor)
                            SourceTileButton(
                                item: item,
                                selected: selected,
                                isEnabled: canSwitch
                            ) {
                                if let source = InputSource.from(sourceId: item.id) {
                                    onSwitchInput(source)
                                } else {
                                    controller.switchSource(item.id)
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
                                    .font(.system(size: 22, weight: .semibold).monospacedDigit())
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
                                isEnabled: controller.online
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
                                    .font(.system(size: 22, weight: .semibold).monospacedDigit())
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
                                isEnabled: controller.online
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
                                if !dragging { sliderValue = controller.volume }
                            }
                            .onChange(of: controller.volume) { polled in
                                if !dragging { sliderValue = polled }
                            }

                            Image(systemName: "speaker.wave.3.fill")
                                .font(.system(size: 12))
                                .foregroundStyle(controller.online && !controller.isMuted ? p.ink : p.titanium2)
                                .frame(width: 22)
                        }
                    }
                }
            }

            // 卡片 3：画面与控光（默认收起，展开后为单色墨黑胶囊分段选择器；右键菜单栏可隐藏）
            if showPictureControls {
                pictureAndDimmingCard(p)
            }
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
                                .font(.system(size: 11.5))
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
            HStack(spacing: 4) {
                Image(systemName: "link")
                    .font(.system(size: 9.5, weight: .bold))
                Text("多屏同步")
                    .font(.system(size: 11, weight: isOn ? .semibold : .medium))
                    .lineLimit(1)
            }
            .foregroundStyle(isOn ? p.inkCapsuleText : p.titanium)
            .padding(.horizontal, 8.5)
            .padding(.vertical, 4)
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
        .help(isOn ? "已开启多屏同步：点击信号源将同时切换所有在线显示器" : "开启后，点击信号源将同时切换所有在线显示器")
    }
}

private struct SourceTileButton: View {
    let item: SourceItem
    let selected: Bool
    let isEnabled: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            HStack(spacing: 8) {
                Image(systemName: item.id == 30 ? "cable.connector" : "display")
                    .font(.system(size: 13, weight: .medium))
                    .frame(width: 18)
                Text(item.name)
                    .font(.system(size: 13, weight: selected ? .semibold : .medium))
                Spacer(minLength: 0)
                if selected {
                    Image(systemName: "checkmark")
                        .font(.system(size: 11, weight: .bold))
                }
            }
            .foregroundStyle(
                selected
                    ? p.inkCapsuleText
                    : (isEnabled ? p.ink : p.titanium2)
            )
            .padding(.horizontal, 12)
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
        .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        .accessibilityLabel("信号源 \(item.name)")
        .accessibilityValue(selected ? "当前信号源" : "")
        .help("切换至 \(item.name)")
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
