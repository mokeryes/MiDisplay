import SwiftUI
import AppKit

enum SettingsPane: String, CaseIterable, Identifiable {
    case monitors
    case general

    var id: String { rawValue }

    var title: String {
        switch self {
        case .monitors: return "显示器"
        case .general: return "通用与快捷键"
        }
    }

    var windowTitle: String {
        switch self {
        case .monitors: return "MiDisplay — 显示器"
        case .general: return "MiDisplay — 通用与快捷键"
        }
    }
}

@MainActor
final class SettingsPanelController: NSObject, NSWindowDelegate {
    static let shared = SettingsPanelController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    func show(state: AppState) {
        boundState = state
        let view = SettingsView(state: state) { [weak self] pane in
            self?.window?.title = pane.windowTitle
        }
        if let window {
            window.contentView = NSHostingView(rootView: view)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 720, height: 590),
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
        boundState?.stopBleDiscovery()
        boundState?.applyDockPolicy()
    }
}

struct SettingsView: View {
    @ObservedObject var state: AppState
    let onPaneChange: (SettingsPane) -> Void

    @AppStorage("MonitorSwitch.lastSettingsPane") private var savedPaneRaw = SettingsPane.monitors.rawValue
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    @State private var editingId: UUID?
    @State private var draftName = ""
    @State private var draftEnableBle = false
    @State private var draftBleToken = ""
    @State private var draftBleDeviceId = ""
    @State private var draftBlePeripheralUUID: UUID?
    @State private var draftEnableAdb = false
    @State private var draftAdbAddress = ""
    @State private var draftLinkedDisplayId: UInt32?

    @State private var errorMessage: String?
    @State private var savedBanner: String?
    @State private var adbTestStatus: String?
    @State private var adbNeedsLocalNetwork = false
    @State private var adbTesting = false
    @State private var confirmDeleteMonitor = false
    @State private var showInlineProvisionIp = false
    @State private var provisioning = false
    @State private var provisionStatus: String?
    @State private var provisionFailed = false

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

    private var editingController: MonitorController? {
        guard let editingId else { return nil }
        return state.controllers.first(where: { $0.id == editingId })
    }

    private var externalSystemDisplays: [SystemDisplayInfo] {
        state.systemDisplays.filter { !$0.isBuiltin }
    }

    var body: some View {
        ZStack {
            AirBackdrop()

            VStack(spacing: 14) {
                topHeaderBar
                    .padding(.top, 28)
                    .padding(.horizontal, 20)

                Group {
                    switch activePane {
                    case .monitors:
                        monitorsPaneView
                    case .general:
                        generalPaneView
                    }
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        }
        .frame(width: 720, height: 590)
        .onAppear {
            onPaneChange(activePane)
            state.refreshVolumeKeyCapture()
            state.refreshAdbDevices()
            state.refreshSystemDisplays()
            state.refreshLaunchAtLoginStatus()
            if editingId == nil {
                loadSelection(state.selectedMonitorId ?? state.controllers.first?.id)
            }
        }
        .onChange(of: editingController?.profile.linkedDisplayId) { latest in
            if draftLinkedDisplayId != latest {
                draftLinkedDisplayId = latest
            }
        }
        .onDisappear {
            state.stopBleDiscovery()
        }
    }

    // MARK: - 顶部标题与悬浮胶囊页签（无生硬分割线）

    private var topHeaderBar: some View {
        let p = palette
        return HStack(alignment: .center, spacing: 14) {
            VStack(alignment: .leading, spacing: 2) {
                Text("偏好与设备管理")
                    .font(.system(size: 11.5, weight: .medium))
                    .foregroundStyle(p.titanium)
                Text(activePane == .monitors ? "显示器设置" : "通用与快捷键")
                    .font(.system(size: 22, weight: .bold))
                    .foregroundStyle(p.ink)
            }

            Spacer()

            // 悬浮胶囊分段器（选中态为墨黑胶囊）
            HStack(spacing: 4) {
                ForEach(SettingsPane.allCases) { pane in
                    let selected = activePane == pane
                    Button {
                        savedPaneRaw = pane.rawValue
                        onPaneChange(pane)
                    } label: {
                        Text(pane.title)
                            .font(.system(size: 12.5, weight: selected ? .semibold : .medium))
                            .foregroundStyle(selected ? p.inkCapsuleText : p.titanium)
                            .padding(.horizontal, 14)
                            .frame(height: 30)
                            .background {
                                if selected {
                                    Capsule().fill(p.inkCapsuleFill)
                                }
                            }
                            .contentShape(Capsule())
                    }
                    .buttonStyle(.plain)
                    .animation(reduceMotion ? nil : .easeOut(duration: 0.16), value: selected)
                }
            }
            .padding(4)
            .background {
                Capsule().fill(p.glassFill)
            }
            .overlay {
                Capsule().strokeBorder(p.glassBorder, lineWidth: 0.85)
            }
            .overlay {
                Capsule().strokeBorder(p.glassOuterStroke, lineWidth: 0.5)
            }
            .shadow(color: p.cardShadow, radius: 10, x: 0, y: 3)
        }
    }

    // MARK: - 页签 1：显示器列表 + 详情配置

    private var monitorsPaneView: some View {
        HStack(alignment: .top, spacing: 14) {
            monitorSidebarCard
                .frame(width: 220)

            if editingId != nil {
                VStack(spacing: 12) {
                    ScrollView(showsIndicators: false) {
                        VStack(spacing: 12) {
                            identityAndDisplayCard
                            bluetoothChannelCard
                            adbChannelCard
                        }
                        .padding(.bottom, 4)
                    }
                    monitorActionFooter
                }
            } else {
                emptyMonitorsCard
            }
        }
        .padding(.horizontal, 20)
        .padding(.bottom, 18)
        .onAppear {
            if state.lanDiscoveredAddresses.isEmpty {
                state.scanLanForAdbMonitors()
            }
        }
    }

    private var monitorSidebarCard: some View {
        let p = palette
        return AirCard(padding: 12) {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    HStack(spacing: 5) {
                        Text("显示器")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Text("\(state.controllers.count) 台")
                            .font(.system(size: 12, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                    }
                    Spacer()
                    Button {
                        addNewMonitorDraft()
                    } label: {
                        Image(systemName: "plus")
                            .font(.system(size: 12, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .frame(width: 28, height: 28)
                            .background(p.tile, in: Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("添加显示器")
                    .help("添加一台新显示器")
                }

                ScrollView(showsIndicators: false) {
                    let mapping = state.displayIdentityMapping
                    VStack(spacing: 6) {
                        ForEach(state.controllers) { controller in
                            let linkedDisplay = mapping.displayIdByMonitorId[controller.id]
                                .flatMap { id in state.systemDisplays.first(where: { $0.id == id }) }
                            SidebarMonitorRow(
                                controller: controller,
                                linkedDisplay: linkedDisplay,
                                isSelected: editingId == controller.id
                            ) {
                                loadSelection(controller.id)
                            }
                        }
                    }
                }
            }
        }
    }

    private var identityAndDisplayCard: some View {
        let p = palette
        return AirCard(padding: 14) {
            VStack(alignment: .leading, spacing: 12) {
                HStack {
                    Text("基本信息")
                        .font(.system(size: 14, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Spacer()
                    if let controller = editingController {
                        StatusPill(
                            text: controller.online ? controller.statusSummary : "未连接",
                            isOnline: controller.online
                        )
                    }
                }

                VStack(alignment: .leading, spacing: 5) {
                    Text("显示名称")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium)
                    TextField("例如：左屏 / 右屏", text: $draftName)
                        .textFieldStyle(.roundedBorder)
                }

                VStack(alignment: .leading, spacing: 6) {
                    HStack(alignment: .center, spacing: 8) {
                        Text("关联 macOS 屏幕（亮度 / 音量键跟随鼠标）")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                        Spacer(minLength: 4)
                        if state.canSwapMonitorDisplayBindings {
                            Button("⇄ 互换两台绑定") {
                                state.swapMonitorDisplayBindings()
                                if let updated = editingController {
                                    draftLinkedDisplayId = updated.profile.linkedDisplayId
                                }
                                errorMessage = nil
                                savedBanner = "已互换屏幕绑定"
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                            .help("两台显示器亮度跟随反了？点击一键互换屏幕对应关系并立即生效")
                        }
                    }
                    HStack(spacing: 8) {
                        Picker("", selection: linkedDisplayPickerBinding) {
                            Text("自动匹配外接屏").tag(UInt32?.none)
                            ForEach(Array(externalSystemDisplays.enumerated()), id: \.element.id) { index, display in
                                Text(SystemDisplayLabelFormatter.pickerItemTitle(index: index, display: display))
                                    .tag(UInt32?.some(display.id))
                            }
                            if let savedId = draftLinkedDisplayId,
                               !externalSystemDisplays.contains(where: { $0.id == savedId }) {
                                Text("已保存屏幕（ID \(savedId)）").tag(UInt32?.some(savedId))
                            }
                        }
                        .labelsHidden()

                        Button("识别屏幕") {
                            state.identifyAllScreens(pulsing: editingController)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        .disabled(NSScreen.screens.isEmpty)
                    }

                    let canPulse = state.canPulseMonitorBacklight(editingController)
                    let isPulsing = state.isPulsingMonitorBacklight(editingController)
                    HStack(spacing: 8) {
                        Text(
                            isPulsing
                                ? "正在轻微闪烁当前显示器背光并自动恢复原亮度…"
                                : (canPulse
                                    ? "识别时在全部屏幕弹出 #序号，并轻微闪烁当前显示器背光"
                                    : "点击「识别屏幕」在所有活跃屏幕中央弹出对应 #序号与绑定状态")
                        )
                        .font(.system(size: 11.5))
                        .foregroundStyle(isPulsing ? p.jade : p.titanium)
                        .lineLimit(2)
                        .fixedSize(horizontal: false, vertical: true)

                        Spacer(minLength: 4)

                        if canPulse || isPulsing {
                            Button(isPulsing ? "闪烁中…" : "闪烁背光") {
                                if let controller = editingController {
                                    state.pulseMonitorBacklight(controller)
                                }
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                            .disabled(!canPulse || isPulsing)
                        }
                    }
                }
            }
        }
    }

    private var bluetoothChannelCard: some View {
        let p = palette
        return AirCard(padding: 14) {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("蓝牙（BLE）通道")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        if let controller = editingController, controller.profile.hasBluetooth {
                            let ms = controller.latencyText(for: .bluetooth)
                            let isAuthError = controller.bluetoothStatus == .authFailed || controller.bluetoothStatus == .invalidToken
                            Text(controller.bluetoothHealth.online ? "在线 · \(ms)" : controller.bluetoothStatus.label)
                                .font(.system(size: 11.5).monospacedDigit())
                                .foregroundStyle(
                                    controller.bluetoothHealth.online
                                        ? p.jade
                                        : (isAuthError ? p.ember : p.titanium)
                                )
                        } else {
                            Text("低延迟长连接，显示器可关闭 Wi-Fi 断网控制")
                                .font(.system(size: 11.5))
                                .foregroundStyle(p.titanium)
                        }
                    }
                    Spacer()
                    InkToggle(isOn: $draftEnableBle)
                }

                if let controller = editingController,
                   controller.profile.hasBluetooth,
                   controller.bluetoothStatus == .authFailed || state.bleRepairStates[controller.id] != nil {
                    bluetoothAuthRepairStrip(for: controller, p: p)
                }

                provisionRow

                if draftEnableBle {
                    Rectangle().fill(p.hairline).frame(height: 0.5)

                    HStack(spacing: 8) {
                        TextField("设备 ID（如 A3F9-1C02，留空自动匹配）", text: $draftBleDeviceId)
                            .textFieldStyle(.roundedBorder)
                            .font(.system(size: 12.5, design: .monospaced))
                        Button(state.isScanningBle ? "停止扫描" : "扫描设备") {
                            if state.isScanningBle {
                                state.stopBleDiscovery()
                            } else {
                                state.startBleDiscovery()
                            }
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                    }

                    if state.isScanningBle || !state.discoveredBleMonitors.isEmpty {
                        VStack(alignment: .leading, spacing: 6) {
                            if state.discoveredBleMonitors.isEmpty {
                                HStack(spacing: 6) {
                                    ProgressView().controlSize(.small)
                                    Text(state.bleCentralStatus == .scanning ? "正在搜索附近蓝牙显示器…" : state.bleCentralStatus.label)
                                        .font(.system(size: 12))
                                        .foregroundStyle(p.titanium)
                                }
                            } else {
                                ForEach(state.discoveredBleMonitors) { item in
                                    let isPicked = (item.deviceId != nil && Config.normalizeDeviceId(draftBleDeviceId) == item.deviceId)
                                        || (item.deviceId == nil && draftBlePeripheralUUID == item.peripheralUUID)
                                    Button {
                                        if let id = item.deviceId {
                                            draftBleDeviceId = Config.formatDeviceId(id)
                                        }
                                        draftBlePeripheralUUID = item.peripheralUUID
                                    } label: {
                                        HStack {
                                            Image(systemName: isPicked ? "checkmark.circle.fill" : "circle")
                                                .foregroundStyle(isPicked ? p.ink : p.titanium2)
                                            Text(item.name)
                                                .font(.system(size: 12.5, weight: .medium))
                                                .foregroundStyle(p.ink)
                                            Spacer()
                                            Text(item.displaySubtitle)
                                                .font(.system(size: 11.5).monospacedDigit())
                                                .foregroundStyle(p.titanium)
                                        }
                                        .padding(.horizontal, 10)
                                        .padding(.vertical, 6)
                                        .background(p.tile, in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
                                    }
                                    .buttonStyle(.plain)
                                }
                            }
                        }
                    }

                    HStack(spacing: 8) {
                        TextField("配对 Token（见显示器端 MiDisplay BLE 状态页）", text: $draftBleToken)
                            .autocorrectionDisabled()
                            .textFieldStyle(.roundedBorder)
                        if let controller = editingController, controller.profile.hasBluetooth {
                            Button("重连") {
                                saveEditingMonitor()
                                controller.refresh()
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        }
                    }
                }
            }
        }
    }

    @ViewBuilder
    private func bluetoothAuthRepairStrip(for controller: MonitorController, p: DS.Palette) -> some View {
        let repairState = state.bleRepairStates[controller.id]
        let canRepair = state.canRepairBluetoothAuthViaAdb(for: controller, draftAdbAddress: draftAdbAddress)
        let isSucceeded: Bool = {
            if case .succeeded = repairState { return true }
            return false
        }()

        VStack(alignment: .leading, spacing: 8) {
            switch repairState {
            case .repairing(let step):
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(step)
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.ink)
                        .fixedSize(horizontal: false, vertical: true)
                }
            case .succeeded(let deviceId):
                Label(
                    "已同步配对 Token（设备 ID \(Config.formatDeviceId(deviceId))）并自动落盘，正在重连蓝牙…",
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
                if canRepair {
                    Button("通过 ADB 同步修复配对") {
                        triggerBluetoothAuthRepair(for: controller)
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
                }
            case .none:
                HStack(alignment: .center, spacing: 8) {
                    Label(
                        canRepair
                            ? "蓝牙 Token 与显示器端不一致，可直接通过无线 ADB 同步修复。"
                            : "蓝牙 Token 验证失败，请核对显示器状态页 Token 或配置无线 ADB 后一键同步修复。",
                        systemImage: "exclamationmark.triangle.fill"
                    )
                    .font(.system(size: 11.5))
                    .foregroundStyle(p.ember)
                    .fixedSize(horizontal: false, vertical: true)

                    if canRepair {
                        Spacer(minLength: 4)
                        Button("通过 ADB 同步修复配对") {
                            triggerBluetoothAuthRepair(for: controller)
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
                        .fixedSize()
                    }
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

    private func triggerBluetoothAuthRepair(for controller: MonitorController) {
        let targetId = controller.id
        let overrideAddr = Config.normalize(draftAdbAddress)
        let trimmedDraftToken = draftBleToken.trimmingCharacters(in: .whitespacesAndNewlines)
        let overrideToken = trimmedDraftToken.isEmpty ? nil : trimmedDraftToken
        state.repairBluetoothAuthViaAdb(
            for: controller,
            overrideAddress: overrideAddr,
            overrideToken: overrideToken
        ) { outcome in
            guard editingId == targetId else { return }
            if case .success(let result) = outcome {
                draftEnableBle = true
                draftBleToken = result.token
                draftBleDeviceId = Config.formatDeviceId(result.deviceId)
                draftBlePeripheralUUID = nil
                savedBanner = "已同步修复"
            }
        }
    }

    /// 一键配置：经 ADB 安装显示器端 APK 并自动填好设备 ID 与 Token
    @ViewBuilder
    private var provisionRow: some View {
        let p = palette
        if state.canProvisionBluetooth {
            let hasAddress = Config.normalize(draftAdbAddress) != nil
            let needsInlineIp = showInlineProvisionIp || draftAdbAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            VStack(alignment: .leading, spacing: 8) {
                if needsInlineIp {
                    HStack(spacing: 8) {
                        TextField("显示器 IP（如 192.168.3.160）", text: $draftAdbAddress)
                            .textFieldStyle(.roundedBorder)
                            .onChange(of: draftAdbAddress) { _ in
                                adbTestStatus = nil
                                adbNeedsLocalNetwork = false
                                errorMessage = nil
                            }
                        Button(state.isScanningLan ? "扫描中…" : "扫描局域网") {
                            state.refreshAdbDevices()
                            state.scanLanForAdbMonitors()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        .disabled(state.isScanningLan)
                    }

                    discoveredAdbCapsulesView(activateAdbOnPick: true)
                }

                HStack(spacing: 8) {
                    Button(provisioning ? "正在配置…" : "通过 ADB 一键启用蓝牙") {
                        provisionViaAdb()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                    .disabled(provisioning || !hasAddress)
                    if provisioning {
                        ProgressView().controlSize(.small)
                    }
                    Spacer()
                }
                let succeeded = !provisionFailed && (provisionStatus?.hasPrefix("已完成") == true)
                Text(provisionStatus ?? (hasAddress
                    ? "自动在显示器上安装蓝牙服务并完成配对，无需手动填写设备 ID 与 Token"
                    : "请输入或点选上方局域网显示器 IP（需先在显示器开启网络 ADB 调试），即可一键完成蓝牙配对并自动保存"))
                    .font(.system(size: 11.5))
                    .foregroundStyle(provisionFailed ? p.ember : (succeeded ? p.jade : p.titanium))
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func provisionViaAdb() {
        guard let address = Config.normalize(draftAdbAddress), !provisioning else { return }
        let targetId = editingId
        let existing = editingController.flatMap { $0.profile.bluetooth.enabled ? $0.profile.bluetooth.token : nil }
        provisioning = true
        provisionFailed = false
        provisionStatus = "正在连接显示器…"
        state.provisionBluetooth(address: address, existingToken: existing, progress: { step in
            provisionStatus = step
        }) { outcome in
            provisioning = false
            switch outcome {
            case .success(let result):
                guard editingId == targetId else {
                    provisionStatus = nil
                    return
                }
                draftEnableBle = true
                draftBleToken = result.token
                draftBleDeviceId = Config.formatDeviceId(result.deviceId)
                draftBlePeripheralUUID = nil
                if Config.normalize(draftAdbAddress) == nil {
                    draftAdbAddress = address
                }
                if !draftEnableAdb { draftEnableAdb = true }
                showInlineProvisionIp = false
                saveEditingMonitor()
                savedBanner = "已自动保存"
                provisionStatus = "已完成并自动保存：设备 ID \(Config.formatDeviceId(result.deviceId)) 已绑定，几秒内自动连接"
            case .failure(let failure):
                provisionFailed = true
                provisionStatus = failure.message
            }
        }
    }

    @ViewBuilder
    private func discoveredAdbCapsulesView(activateAdbOnPick: Bool) -> some View {
        let p = palette
        if state.isScanningLan || !mergedDiscoveredAdbAddresses.isEmpty {
            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    if state.isScanningLan {
                        ProgressView().controlSize(.small)
                        if mergedDiscoveredAdbAddresses.isEmpty {
                            Text("正在扫描局域网显示器…")
                                .font(.system(size: 11.5))
                                .foregroundStyle(p.titanium)
                        }
                    }
                    if !mergedDiscoveredAdbAddresses.isEmpty {
                        Text("已发现")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(p.titanium)
                        ForEach(mergedDiscoveredAdbAddresses, id: \.self) { dev in
                            let isSelected = Config.normalize(draftAdbAddress) == dev
                            Button(dev) {
                                draftAdbAddress = dev
                                if activateAdbOnPick && !draftEnableAdb {
                                    draftEnableAdb = true
                                }
                                adbTestStatus = nil
                                adbNeedsLocalNetwork = false
                                errorMessage = nil
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: isSelected, height: 24))
                        }
                    }
                }
                .padding(.vertical, 1)
            }
        }
    }

    private var adbChannelCard: some View {
        let p = palette
        return AirCard(padding: 14) {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    VStack(alignment: .leading, spacing: 2) {
                        Text("无线 ADB 通道")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        if let controller = editingController, controller.profile.hasAdb {
                            let ms = controller.latencyText(for: .adb)
                            Text(controller.adbHealth.online ? "在线 · \(ms)" : (controller.adbMissing ? "未找到 adb" : "离线"))
                                .font(.system(size: 11.5).monospacedDigit())
                                .foregroundStyle(controller.adbHealth.online ? p.jade : p.titanium)
                        } else {
                            Text("免装显示器 APK，双通道均在线时自动按最低延迟择优")
                                .font(.system(size: 11.5))
                                .foregroundStyle(p.titanium)
                        }
                    }
                    Spacer()
                    InkToggle(isOn: $draftEnableAdb)
                }

                if draftEnableAdb {
                    Rectangle().fill(p.hairline).frame(height: 0.5)

                    HStack(spacing: 8) {
                        TextField("例如 192.168.3.160:5555", text: $draftAdbAddress)
                            .textFieldStyle(.roundedBorder)
                            .onChange(of: draftAdbAddress) { newValue in
                                adbTestStatus = nil
                                adbNeedsLocalNetwork = false
                                errorMessage = nil
                                if newValue.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                                    showInlineProvisionIp = true
                                }
                            }
                        Button(state.isScanningLan ? "扫描中…" : "扫描局域网") {
                            state.refreshAdbDevices()
                            state.scanLanForAdbMonitors()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        .disabled(state.isScanningLan)

                        Button(adbTesting ? "测速中…" : "测试连接") {
                            testDraftAdb()
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                        .disabled(adbTesting || Config.normalize(draftAdbAddress) == nil)
                    }

                    discoveredAdbCapsulesView(activateAdbOnPick: false)

                    if let statusText = adbTestStatus {
                        VStack(alignment: .leading, spacing: 6) {
                            Text(statusText)
                                .font(.system(size: 12))
                                .foregroundStyle(statusText.hasPrefix("已连通") ? p.jade : p.ember)
                                .fixedSize(horizontal: false, vertical: true)
                            if adbNeedsLocalNetwork {
                                HStack(spacing: 8) {
                                    Button("打开本地网络设置") {
                                        state.openLocalNetworkSettings()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 26))
                                    Button("重启 ADB 并重试") {
                                        restartAdbAndTest()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 26))
                                    .disabled(adbTesting)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    private var monitorActionFooter: some View {
        let p = palette
        return HStack(spacing: 10) {
            Button {
                confirmDeleteMonitor = true
            } label: {
                Text("删除显示器")
                    .font(.system(size: 12.5, weight: .medium))
                    .foregroundStyle(p.ember)
                    .padding(.horizontal, 12)
                    .frame(height: 32)
                    .background(p.emberWash, in: Capsule())
            }
            .buttonStyle(.plain)
            .confirmationDialog(
                "确定要删除「\(editingController?.profile.displayName ?? "此显示器")」吗？",
                isPresented: $confirmDeleteMonitor,
                titleVisibility: .visible
            ) {
                Button("删除", role: .destructive) {
                    deleteSelectedMonitor()
                }
                Button("取消", role: .cancel) {}
            } message: {
                Text("该显示器的蓝牙与 ADB 连接配置将被移除。")
            }

            Spacer()

            if let errorMessage {
                Text(errorMessage)
                    .font(.system(size: 12))
                    .foregroundStyle(p.ember)
                    .lineLimit(1)
            } else if let savedBanner {
                StatusPill(text: savedBanner, isOnline: true)
            }

            Button("保存配置") {
                saveEditingMonitor()
            }
            .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 34))
            .keyboardShortcut(.defaultAction)
        }
        .padding(.horizontal, 4)
    }

    private var emptyMonitorsCard: some View {
        let p = palette
        return AirCard(padding: 24) {
            VStack(spacing: 12) {
                Image(systemName: "display.2")
                    .font(.system(size: 34))
                    .foregroundStyle(p.titanium)
                Text("尚未添加显示器")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(p.ink)
                Text("点击左侧「+」或打开设置引导，为每台红米显示器配置蓝牙与无线 ADB 通道。")
                    .font(.system(size: 13))
                    .foregroundStyle(p.titanium)
                    .multilineTextAlignment(.center)
                    .frame(maxWidth: 320)
                HStack(spacing: 10) {
                    Button("添加显示器") {
                        addNewMonitorDraft()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 34))
                    Button("打开设置引导…") {
                        state.openOnboarding()
                    }
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 34))
                }
                .padding(.top, 4)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
    }

    // MARK: - 页签 2：通用与快捷键

    private var generalPaneView: some View {
        let p = palette
        return ScrollView(showsIndicators: false) {
            VStack(spacing: 12) {
                AirCard(padding: 16) {
                    VStack(alignment: .leading, spacing: 12) {
                        Text("启动与外观")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("登录时自动启动")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("进入 macOS 桌面后自动在菜单栏静默运行并连接显示器")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                            }
                            Spacer()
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
                                    "系统需要确认登录项权限：你曾在系统设置中手动关闭过自启，请在「系统设置 → 通用 → 登录项」中重新允许 MiDisplay。",
                                    systemImage: "exclamationmark.triangle.fill"
                                )
                                .font(.system(size: 12))
                                .foregroundStyle(p.ember)
                                .fixedSize(horizontal: false, vertical: true)

                                HStack(spacing: 8) {
                                    Button("打开登录项设置") {
                                        state.openLoginItemsSettings()
                                    }
                                    .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))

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

                        Rectangle().fill(p.hairline).frame(height: 0.5)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("在 Dock 中显示应用图标")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("点击 Dock 图标可随时打开独立主控制窗口")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                            }
                            Spacer()
                            InkToggle(isOn: $state.showDockIcon)
                        }

                        Rectangle().fill(p.hairline).frame(height: 0.5)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("首次设置引导")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("以分步向导方式重新扫描并添加多台显示器")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                            }
                            Spacer()
                            Button("打开引导…") {
                                state.openOnboarding()
                            }
                            .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 30))
                        }
                    }
                }

                AirCard(padding: 16) {
                    VStack(alignment: .leading, spacing: 12) {
                        Text("键盘快捷键")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("接管键盘亮度键（F1 / F2）")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("按鼠标指针所在屏幕自动调对应红米显示器背光；在 MacBook 内置屏或按住 ⌥ Option 时放行原生亮度")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer(minLength: 12)
                            InkToggle(isOn: $state.captureBrightnessKeys)
                        }

                        Rectangle().fill(p.hairline).frame(height: 0.5)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("接管键盘音量键（静音 / 音量±）")
                                    .font(.system(size: 13.5, weight: .medium))
                                    .foregroundStyle(p.ink)
                                Text("在 MacBook 内置屏上自动调节原生音量；按住 ⌥ Option 可临时调节系统音量")
                                    .font(.system(size: 12))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }
                            Spacer(minLength: 12)
                            InkToggle(isOn: $state.captureVolumeKeys)
                        }

                        if !state.controllers.isEmpty {
                            HStack {
                                Text("音量键控制目标")
                                    .font(.system(size: 13, weight: .medium))
                                    .foregroundStyle(p.titanium)
                                Spacer()
                                Picker("", selection: volumeTargetTagBinding) {
                                    Text("跟随鼠标所在屏幕").tag("cursor")
                                    Text("跟随面板当前选中").tag("selected")
                                    ForEach(state.controllers) { controller in
                                        Text("固定：\(controller.profile.displayName)").tag("monitor:\(controller.id.uuidString)")
                                    }
                                }
                                .labelsHidden()
                                .frame(width: 220)
                            }
                        }

                        Rectangle().fill(p.hairline).frame(height: 0.5)

                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text("显示显示器自带音量条")
                                    .font(.system(size: 13.5, weight: .medium))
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
                            Rectangle().fill(p.hairline).frame(height: 0.5)
                            permissionStatusView(p)
                        }
                    }
                }

                GlobalInputHotkeySettingsCard(state: state)

                AboutAndUpdateSettingsCard(state: state)
            }
            .padding(.horizontal, 20)
            .padding(.bottom, 20)
        }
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
    private func permissionStatusView(_ p: DS.Palette) -> some View {
        if state.volumeTapActive {
            HStack {
                Text("辅助功能权限")
                    .font(.system(size: 13, weight: .medium))
                    .foregroundStyle(p.titanium)
                Spacer()
                StatusPill(text: "已授权并生效", isOnline: true)
            }
        } else {
            VStack(alignment: .leading, spacing: 8) {
                Label(
                    state.accessibilityGranted ? "事件拦截未生效，请重新检测或重新勾选辅助功能权限。" : "需要授予「辅助功能」权限才能接管键盘亮度键与音量键。",
                    systemImage: "exclamationmark.triangle.fill"
                )
                .font(.system(size: 12))
                .foregroundStyle(p.ember)
                .fixedSize(horizontal: false, vertical: true)

                HStack(spacing: 8) {
                    Button("打开系统设置") { state.openAccessibilitySettings() }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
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
            AirCard(padding: 16) {
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .center, spacing: 8) {
                        Text("全局切源快捷键（软 KVM）")
                            .font(.system(size: 14, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Spacer()
                        Text("免辅助功能权限")
                            .font(.system(size: 11, weight: .medium))
                            .foregroundStyle(p.titanium)
                            .padding(.horizontal, 8)
                            .padding(.vertical, 3)
                            .background(p.tile, in: Capsule())
                    }

                    HStack(spacing: 12) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("快捷键控制目标")
                                .font(.system(size: 13.5, weight: .medium))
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
                                Text("指定：\(controller.profile.displayName)").tag("monitor:\(controller.id.uuidString)")
                            }
                        }
                        .labelsHidden()
                        .frame(width: 220)
                    }

                    Rectangle().fill(p.hairline).frame(height: 0.5)

                    VStack(spacing: 8) {
                        ForEach(InputSource.allCases) { source in
                            HotkeyRecorderRow(
                                source: source,
                                binding: state.inputHotkeys[source],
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
                    } else {
                        Text("点击右侧胶囊后按下带 ⌃、⌥ 或 ⌘ 的组合键（如 ⌃⌥1）即可保存，按 Esc 取消录制。")
                            .font(.system(size: 11.5))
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
                return "一键将所有已连接红米显示器联动切换至同一信号源"
            case .cursor:
                return "切换鼠标所在屏幕对应的显示器，内置屏自动回退当前选中"
            case .selected:
                return "仅切换菜单栏或主面板当前选中的显示器"
            case .monitor(let id):
                let name = state.controllers.first(where: { $0.id == id })?.profile.displayName ?? "所选显示器"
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
        let isRecording: Bool
        let palette: DS.Palette
        let reduceMotion: Bool
        let onToggleRecord: () -> Void
        let onClear: () -> Void

        @State private var hoveringButton = false
        @State private var hoveringClear = false

        var body: some View {
            let p = palette
            HStack(spacing: 10) {
                ZStack {
                    RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                        .fill(p.tile)
                    Image(systemName: source.symbolName)
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.ink)
                }
                .frame(width: 28, height: 28)

                Text(source.displayName)
                    .font(.system(size: 13.5, weight: .medium))
                    .foregroundStyle(p.ink)

                Spacer(minLength: 8)

                HStack(spacing: 6) {
                    Button(action: onToggleRecord) {
                        Text(buttonLabel)
                            .font(buttonFont)
                            .foregroundStyle(buttonTextColor(p))
                            .padding(.horizontal, 12)
                            .frame(minWidth: 112, minHeight: 28)
                            .background {
                                Capsule()
                                    .fill(buttonFill(p))
                            }
                            .overlay {
                                if !isRecording {
                                    Capsule()
                                        .strokeBorder(p.hairline, lineWidth: 0.75)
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
                                .font(.system(size: 9.5, weight: .bold))
                                .foregroundStyle(hoveringClear ? p.ink : p.titanium)
                                .frame(width: 24, height: 24)
                                .background(hoveringClear ? p.tileHover : p.tile, in: Circle())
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
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background {
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(p.tile.opacity(0.60))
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
                return .system(size: 11.5, weight: .semibold)
            }
            if binding != nil {
                return .system(size: 12.5, weight: .semibold).monospacedDigit()
            }
            return .system(size: 12, weight: .medium)
        }

        private func buttonFill(_ p: DS.Palette) -> Color {
            if isRecording {
                return p.inkCapsuleFill
            }
            return hoveringButton ? p.tileHover : p.surface
        }

        private func buttonTextColor(_ p: DS.Palette) -> Color {
            if isRecording {
                return p.inkCapsuleText
            }
            return binding != nil ? p.ink : p.titanium
        }
    }

    private struct AboutAndUpdateSettingsCard: View {
        @ObservedObject var state: AppState

        @Environment(\.colorScheme) private var colorScheme
        @Environment(\.colorSchemeContrast) private var colorContrast

        private var palette: DS.Palette {
            DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        }

        var body: some View {
            let p = palette
            AirCard(padding: 16) {
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .center, spacing: 12) {
                        VStack(alignment: .leading, spacing: 3) {
                            HStack(spacing: 8) {
                                Text("关于 MiDisplay")
                                    .font(.system(size: 14, weight: .semibold))
                                    .foregroundStyle(p.ink)

                                Text("v\(state.currentAppVersion)")
                                    .font(.system(size: 11.5, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(p.titanium)
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2.5)
                                    .background(p.tile, in: Capsule())
                            }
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
                            .disabled(state.isCheckingForUpdates)
                        }
                    }

                    switch state.updateState {
                    case .idle, .checking:
                        EmptyView()

                    case .upToDate(let current):
                        Rectangle().fill(p.hairline).frame(height: 0.5)
                        HStack {
                            Text("版本状态")
                                .font(.system(size: 13, weight: .medium))
                                .foregroundStyle(p.titanium)
                            Spacer()
                            StatusPill(text: "已是最新版本（v\(current)）", isOnline: true)
                        }

                    case .available(let version, let downloadURL, let releasePageURL):
                        HStack(alignment: .center, spacing: 12) {
                            VStack(alignment: .leading, spacing: 3) {
                                HStack(spacing: 6) {
                                    Image(systemName: "arrow.down.circle.fill")
                                        .font(.system(size: 12.5, weight: .semibold))
                                        .foregroundStyle(p.jade)
                                    Text("发现新版本 v\(version)")
                                        .font(.system(size: 13.5, weight: .semibold).monospacedDigit())
                                        .foregroundStyle(p.ink)
                                }
                                Text("下载解压后拖入「应用程序」替换即可保留现有配置升级")
                                    .font(.system(size: 11.5))
                                    .foregroundStyle(p.titanium)
                                    .fixedSize(horizontal: false, vertical: true)
                            }

                            Spacer(minLength: 8)

                            HStack(spacing: 8) {
                                Button("查看更新日志") {
                                    NSWorkspace.shared.open(releasePageURL)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))

                                Button("下载 v\(version)") {
                                    NSWorkspace.shared.open(downloadURL)
                                }
                                .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 28))
                            }
                        }
                        .padding(12)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background(
                            p.tile.opacity(0.78),
                            in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                        )
                        .overlay {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .strokeBorder(p.hairline, lineWidth: 0.6)
                        }

                    case .failed(let message):
                        Rectangle().fill(p.hairline).frame(height: 0.5)
                        Label(message, systemImage: "exclamationmark.triangle.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(p.ember)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }
        }
    }

    // MARK: - 表单数据读写

    private var linkedDisplayPickerBinding: Binding<UInt32?> {
        Binding<UInt32?>(
            get: { draftLinkedDisplayId },
            set: { newDisplayId in
                let previous = draftLinkedDisplayId
                draftLinkedDisplayId = newDisplayId
                guard newDisplayId != previous else { return }
                handleLinkedDisplaySelectionChanged(newDisplayId)
            }
        )
    }

    private func handleLinkedDisplaySelectionChanged(_ newDisplayId: UInt32?) {
        guard let id = editingId,
              state.controllers.contains(where: { $0.id == id }) else {
            return
        }
        _ = state.setLinkedDisplayId(newDisplayId, for: id)
        if let newDisplayId {
            state.identifySystemDisplay(newDisplayId)
        }
        errorMessage = nil
        savedBanner = "屏幕关联已自动保存"
    }

    private func loadSelection(_ id: UUID?) {
        editingId = id
        errorMessage = nil
        if !provisioning {
            provisionStatus = nil
            provisionFailed = false
        }
        savedBanner = nil
        adbTestStatus = nil
        adbNeedsLocalNetwork = false
        guard let id, let controller = state.controllers.first(where: { $0.id == id }) else {
            draftName = ""
            draftEnableBle = false
            draftBleToken = ""
            draftBleDeviceId = ""
            draftBlePeripheralUUID = nil
            draftEnableAdb = false
            draftAdbAddress = ""
            draftLinkedDisplayId = nil
            return
        }
        let p = controller.profile
        draftName = p.name
        draftEnableBle = p.bluetooth.enabled
        // 从未启用过蓝牙的显示器只带着旧版公开默认 Token 占位，不要预填：新版 APK 的 Token 是随机的
        let staleDefaultToken = p.bluetooth.token == Config.defaultBleToken
            && (!p.bluetooth.enabled || controller.bluetoothStatus == .authFailed)
        draftBleToken = staleDefaultToken ? "" : p.bluetooth.token
        draftBleDeviceId = p.bluetooth.deviceId.map(Config.formatDeviceId) ?? ""
        draftBlePeripheralUUID = p.bluetooth.peripheralUUID
        draftEnableAdb = p.adb.enabled
        draftAdbAddress = p.adb.address
        draftLinkedDisplayId = p.linkedDisplayId
        showInlineProvisionIp = p.adb.normalizedAddress == nil
    }

    private func addNewMonitorDraft() {
        let index = state.controllers.count + 1
        let defaultName = index == 1 ? "Redmi G Pro 27U" : "显示器 \(index)"
        let profile = MonitorProfile(
            name: defaultName,
            bluetooth: BluetoothConfig(enabled: false),
            adb: AdbConfig(enabled: false)
        )
        let added = state.addMonitor(profile)
        loadSelection(added.id)
    }

    private func deleteSelectedMonitor() {
        guard let id = editingId else { return }
        state.removeMonitor(id: id)
        loadSelection(state.selectedMonitorId ?? state.controllers.first?.id)
    }

    private func saveEditingMonitor() {
        guard let id = editingId else { return }
        errorMessage = nil
        savedBanner = nil

        guard draftEnableBle || draftEnableAdb else {
            errorMessage = "请至少启用蓝牙或无线 ADB 中的一种通道"
            return
        }

        var normalizedDeviceId: String? = nil
        if draftEnableBle {
            guard (try? BleProtocol.Command.auth(draftBleToken).encode()) != nil else {
                errorMessage = "请填写显示器端状态页显示的配对 Token（1–113 字节且不含控制字符）"
                return
            }
            let trimmedId = draftBleDeviceId.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmedId.isEmpty {
                guard let parsed = Config.normalizeDeviceId(trimmedId) else {
                    errorMessage = "蓝牙设备 ID 需为 8 位十六进制字符（如 A3F9-1C02）"
                    return
                }
                normalizedDeviceId = parsed
            }
        }

        var normalizedAdb = ""
        if draftEnableAdb {
            guard let addr = Config.normalize(draftAdbAddress) else {
                errorMessage = "ADB 地址无效，请输入局域网 IP"
                return
            }
            normalizedAdb = addr
        }

        let trimmedName = draftName.trimmingCharacters(in: .whitespacesAndNewlines)
        let updated = MonitorProfile(
            id: id,
            name: trimmedName.isEmpty ? "Redmi G Pro 27U" : trimmedName,
            bluetooth: BluetoothConfig(
                enabled: draftEnableBle,
                token: draftBleToken,
                deviceId: normalizedDeviceId,
                peripheralUUID: draftBlePeripheralUUID
            ),
            adb: AdbConfig(
                enabled: draftEnableAdb,
                address: normalizedAdb
            ),
            linkedDisplayId: draftLinkedDisplayId
        )
        if let boundId = draftLinkedDisplayId {
            for other in state.controllers where other.id != id && other.profile.linkedDisplayId == boundId {
                var cleared = other.profile
                cleared.linkedDisplayId = nil
                state.updateMonitor(cleared)
            }
        }
        state.updateMonitor(updated)
        draftAdbAddress = normalizedAdb
        if let normalizedDeviceId {
            draftBleDeviceId = Config.formatDeviceId(normalizedDeviceId)
        }
        savedBanner = "已保存"
    }

    private func testDraftAdb() {
        guard let normalized = Config.normalize(draftAdbAddress) else { return }
        adbTesting = true
        adbTestStatus = nil
        adbNeedsLocalNetwork = false
        DispatchQueue.global(qos: .userInitiated).async {
            let probe = Adb.probeDetailed(address: normalized)
            Task { @MainActor in
                adbTesting = false
                adbNeedsLocalNetwork = probe.needsLocalNetworkPermission
                if probe.online {
                    let ms = probe.latencyMs.map { " · 延迟 \($0)ms" } ?? ""
                    adbTestStatus = "已连通 \(normalized)\(ms)"
                } else {
                    adbTestStatus = probe.errorDetail ?? "连接失败，请确认显示器网络与 ADB 状态"
                }
            }
        }
    }

    private func restartAdbAndTest() {
        adbTesting = true
        adbTestStatus = "正在重启 ADB 守护进程…"
        state.restartAdbServerAndRefresh {
            testDraftAdb()
        }
    }
}

private struct SidebarMonitorRow: View {
    @ObservedObject var controller: MonitorController
    let linkedDisplay: SystemDisplayInfo?
    let isSelected: Bool
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            HStack(spacing: 9) {
                MonitorOrientationIcon(
                    isBuiltin: false,
                    isPortrait: linkedDisplay?.isPortrait ?? false,
                    rotationDegrees: linkedDisplay?.rotationDegrees ?? 0,
                    isActive: linkedDisplay?.isActive ?? controller.online,
                    size: 15
                )
                .foregroundStyle(
                    isSelected
                        ? p.inkCapsuleText
                        : (controller.online ? p.ink : p.titanium2)
                )
                .frame(width: 20, height: 20)

                VStack(alignment: .leading, spacing: 2) {
                    Text(controller.profile.displayName)
                        .font(.system(size: 13, weight: isSelected ? .semibold : .medium))
                        .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                        .lineLimit(1)
                        .truncationMode(.middle)
                    HStack(spacing: 4) {
                        Image(systemName: controller.online ? "circle.fill" : "circle.dashed")
                            .font(.system(size: 5.5, weight: .bold))
                            .foregroundStyle(
                                isSelected
                                    ? (controller.online ? p.jade : p.inkCapsuleText.opacity(0.6))
                                    : (controller.online ? p.jade : p.titanium2)
                            )
                        Text(subtitle)
                            .font(.system(size: 11).monospacedDigit())
                            .foregroundStyle(isSelected ? p.inkCapsuleText.opacity(0.75) : p.titanium)
                            .lineLimit(1)
                    }
                }
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 8)
            .background(
                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                    .fill(isSelected ? p.inkCapsuleFill : p.tile.opacity(0.65))
            )
            .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
        }
        .buttonStyle(.plain)
        .accessibilityLabel(controller.profile.displayName)
        .accessibilityValue(controller.online ? "在线，\(subtitle)" : "离线")
    }

    private var subtitle: String {
        if let active = controller.activeTransport {
            let ms = controller.latencyText(for: active)
            return ms.isEmpty ? active.displayName : "\(active.displayName) \(ms)"
        }
        if !controller.profile.hasAnyTransport {
            return "未配置通道"
        }
        return "离线"
    }
}
