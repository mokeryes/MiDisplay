import SwiftUI
import AppKit

@MainActor
final class OnboardingPanelController: NSObject, NSWindowDelegate {
    static let shared = OnboardingPanelController()
    private var window: NSWindow?
    private weak var boundState: AppState?

    func show(state: AppState) {
        boundState = state
        let view = OnboardingView(state: state) { [weak self] in
            self?.close()
        }
        if let window {
            window.contentView = NSHostingView(rootView: view)
            window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let newWindow = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 520, height: 630),
            styleMask: [.titled, .closable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        newWindow.title = "MiDisplay 设置引导"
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

    func close() {
        boundState?.stopBleDiscovery()
        window?.close()
    }

    func windowWillClose(_ notification: Notification) {
        boundState?.stopBleDiscovery()
        boundState?.setOnboardingVisible(false)
        Config.onboardingCompleted = true
        boundState?.applyDockPolicy()
    }
}

struct OnboardingView: View {
    @ObservedObject var state: AppState
    let onFinish: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @State private var monitorName = "Redmi G Pro 27U"
    @State private var selectedLinkedDisplayId: UInt32?
    @State private var enableBle = false
    @State private var bleToken = ""
    @State private var bleDeviceId = ""
    @State private var selectedBlePeripheralUUID: UUID?

    @State private var enableAdb = true
    @State private var adbAddress = ""
    @State private var adbTestStatus: String?
    @State private var adbNeedsLocalNetwork = false
    @State private var adbTesting = false

    @State private var errorMessage: String?
    @State private var addedCount = 0
    @State private var currentSavedMonitorId: UUID?
    @State private var showInlineProvisionIp = true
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

    private var externalSystemDisplays: [SystemDisplayInfo] {
        state.systemDisplays.filter { !$0.isBuiltin }
    }

    var body: some View {
        let p = palette
        ZStack {
            AirBackdrop(showAmbientGlow: true)

            VStack(spacing: 0) {
                ScrollView(showsIndicators: false) {
                    VStack(alignment: .leading, spacing: 14) {
                        // 欢迎头（空气微光 + 双色标题）
                        VStack(spacing: 8) {
                            if let iconPath = Bundle.main.path(forResource: "AppIcon", ofType: "icns"),
                               let nsImage = NSImage(contentsOfFile: iconPath) {
                                Image(nsImage: nsImage)
                                    .resizable()
                                    .frame(width: 54, height: 54)
                                    .shadow(color: p.cardShadow, radius: 10, x: 0, y: 4)
                            }
                            Text(addedCount == 0 ? "欢迎使用 MiDisplay" : "添加第 \(addedCount + 1) 台显示器")
                                .font(.system(size: 22, weight: .bold))
                                .foregroundStyle(p.ink)
                            Text("每台显示器可独立或同时启用蓝牙与 ADB，均在线时自动走延迟更低的通道，另一通道作热备。")
                                .font(.system(size: 13))
                                .foregroundStyle(p.titanium)
                                .multilineTextAlignment(.center)
                                .fixedSize(horizontal: false, vertical: true)
                                .frame(maxWidth: 420)
                        }
                        .frame(maxWidth: .infinity)
                        .padding(.top, 28)
                        .padding(.bottom, 6)

                        permissionsReadinessCard

                        AirCard(padding: 14) {
                            VStack(alignment: .leading, spacing: 10) {
                                VStack(alignment: .leading, spacing: 6) {
                                    Text("显示器名称")
                                        .font(.system(size: 13, weight: .semibold))
                                        .foregroundStyle(p.ink)
                                    TextField("例如：左屏 / 主屏 / Redmi G Pro 27U", text: $monitorName)
                                        .textFieldStyle(.roundedBorder)
                                }

                                if externalSystemDisplays.count >= 2 {
                                    Rectangle().fill(p.hairline).frame(height: 0.5)
                                    physicalScreenPickerSection(p)
                                }
                            }
                        }

                        AirCard(padding: 14) {
                            VStack(alignment: .leading, spacing: 10) {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text("蓝牙（BLE）通道")
                                            .font(.system(size: 14, weight: .semibold))
                                            .foregroundStyle(p.ink)
                                        Text("低延迟可断网，需在显示器安装 MiDisplayBLE.apk")
                                            .font(.system(size: 11.5))
                                            .foregroundStyle(p.titanium)
                                    }
                                    Spacer()
                                    InkToggle(isOn: $enableBle)
                                }

                                provisionRow

                                if enableBle {
                                    Rectangle().fill(p.hairline).frame(height: 0.5)

                                    HStack(spacing: 8) {
                                        TextField("设备 ID（如 A3F9-1C02，留空自动匹配）", text: $bleDeviceId)
                                            .textFieldStyle(.roundedBorder)
                                            .font(.system(size: 12.5, design: .monospaced))
                                        Button(state.isScanningBle ? "停止扫描" : "扫描附近") {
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
                                                    Text(state.bleCentralStatus == .scanning ? "正在搜索附近的 MiDisplay BLE 显示器…" : state.bleCentralStatus.label)
                                                        .font(.system(size: 12))
                                                        .foregroundStyle(p.titanium)
                                                }
                                            } else {
                                                ForEach(state.discoveredBleMonitors) { item in
                                                    let isPicked = (item.deviceId != nil && Config.normalizeDeviceId(bleDeviceId) == item.deviceId)
                                                        || (item.deviceId == nil && selectedBlePeripheralUUID == item.peripheralUUID)
                                                    Button {
                                                        if let id = item.deviceId {
                                                            bleDeviceId = Config.formatDeviceId(id)
                                                        }
                                                        selectedBlePeripheralUUID = item.peripheralUUID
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

                                    TextField("配对 Token（见显示器端 MiDisplay BLE 状态页）", text: $bleToken)
                                        .autocorrectionDisabled()
                                        .textFieldStyle(.roundedBorder)
                                }
                            }
                        }

                        AirCard(padding: 14) {
                            VStack(alignment: .leading, spacing: 10) {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text("无线 ADB 通道")
                                            .font(.system(size: 14, weight: .semibold))
                                            .foregroundStyle(p.ink)
                                        Text("免装显示器 APK，需开启网络 ADB 调试并与 Mac 同局域网")
                                            .font(.system(size: 11.5))
                                            .foregroundStyle(p.titanium)
                                    }
                                    Spacer()
                                    InkToggle(isOn: $enableAdb)
                                }

                                if enableAdb {
                                    Rectangle().fill(p.hairline).frame(height: 0.5)

                                    HStack(spacing: 8) {
                                        TextField("例如 192.168.3.160:5555", text: $adbAddress)
                                            .textFieldStyle(.roundedBorder)
                                            .onChange(of: adbAddress) { newValue in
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
                                            testAdbConnection()
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                        .disabled(adbTesting || Config.normalize(adbAddress) == nil)
                                    }

                                    discoveredAdbCapsulesView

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
                                                        adbTesting = true
                                                        adbTestStatus = "正在重启 ADB 守护进程…"
                                                        state.restartAdbServerAndRefresh {
                                                            testAdbConnection()
                                                        }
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
                    .padding(.horizontal, 20)
                    .padding(.bottom, 16)
                }

                // 底部悬浮操作栏（墨黑主胶囊 CTA，绝无蓝色实心矩形）
                VStack(spacing: 8) {
                    if let errorMessage {
                        Text(errorMessage)
                            .font(.system(size: 12))
                            .foregroundStyle(p.ember)
                            .frame(maxWidth: .infinity, alignment: .leading)
                    }

                    HStack(spacing: 10) {
                        Button("稍后设置") {
                            Config.onboardingCompleted = true
                            onFinish()
                        }
                        .buttonStyle(.plain)
                        .font(.system(size: 13, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .padding(.horizontal, 8)

                        Spacer()

                        Button("保存并再添加一台") {
                            if saveCurrentMonitor() {
                                resetForNextMonitor()
                            }
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 36))

                        Button("完成设置") {
                            if saveCurrentMonitor() {
                                onFinish()
                            }
                        }
                        .buttonStyle(InkCapsuleButtonStyle(prominent: true, height: 36))
                        .keyboardShortcut(.defaultAction)
                    }
                }
                .padding(.horizontal, 20)
                .padding(.vertical, 14)
            }
        }
        .frame(width: 520, height: 630)
        .onAppear {
            state.setOnboardingVisible(true)
            state.refreshSystemDisplays()
            state.refreshAdbDevices()
            state.scanLanForAdbMonitors()
            preselectUnboundExternalDisplayIfNeeded(force: true)
            autoFillUnconfiguredDiscoveredAdbIfNeeded()
        }
        .onChange(of: state.systemDisplays) { _ in
            preselectUnboundExternalDisplayIfNeeded(force: false)
        }
        .onChange(of: state.discoveredAdbDevices) { _ in
            autoFillUnconfiguredDiscoveredAdbIfNeeded()
        }
        .onChange(of: state.lanDiscoveredAddresses) { _ in
            autoFillUnconfiguredDiscoveredAdbIfNeeded()
        }
        .onDisappear {
            state.setOnboardingVisible(false)
            state.stopBleDiscovery()
        }
    }

    // MARK: - 顶部系统权限就绪状态栏（Air 白卡 + 翡翠绿/琥珀红圆点 + 墨黑胶囊）

    @ViewBuilder
    private var permissionsReadinessCard: some View {
        let p = palette
        let snapshot = state.permissionSnapshot
        if snapshot.allGranted {
            AirCard(padding: 11) {
                HStack(spacing: 8) {
                    Circle()
                        .fill(p.jade)
                        .frame(width: 7, height: 7)
                    Text("✓ 本地网络、蓝牙与辅助功能权限已全部就绪")
                        .font(.system(size: 12.5, weight: .medium))
                        .foregroundStyle(p.ink)
                    Spacer()
                }
            }
        } else {
            AirCard(padding: 14) {
                VStack(alignment: .leading, spacing: 10) {
                    HStack {
                        Text("系统权限就绪")
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(p.ink)
                        Spacer()
                        Text("\(snapshot.grantedCount)/3 已就绪")
                            .font(.system(size: 11.5, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
                    }

                    Rectangle().fill(p.hairline).frame(height: 0.5)

                    VStack(spacing: 8) {
                        permissionStatusRow(
                            title: "本地网络",
                            subtitle: "用于自动发现显示器与 ADB 配对",
                            statusText: localNetworkStatusLabel(snapshot.localNetwork),
                            isGranted: snapshot.localNetwork == .granted,
                            isBlocked: snapshot.localNetwork == .blocked,
                            action: { state.openLocalNetworkSettings() }
                        )

                        permissionStatusRow(
                            title: "蓝牙",
                            subtitle: "用于日常低延迟断网控制",
                            statusText: bluetoothStatusLabel(snapshot.bluetooth),
                            isGranted: snapshot.bluetooth == .allowed,
                            isBlocked: snapshot.bluetooth == .denied || snapshot.bluetooth == .restricted,
                            action: { state.openBluetoothSettings() }
                        )

                        permissionStatusRow(
                            title: "辅助功能",
                            subtitle: "用于键盘亮度/音量键跟随鼠标屏幕",
                            statusText: snapshot.accessibility ? "已授权" : "未授权",
                            isGranted: snapshot.accessibility,
                            isBlocked: !snapshot.accessibility,
                            action: { state.openAccessibilitySettings() }
                        )
                    }
                }
            }
        }
    }

    private func localNetworkStatusLabel(_ status: LocalNetworkPermissionStatus) -> String {
        switch status {
        case .granted: return "已就绪"
        case .checking: return "待授权"
        case .blocked: return "未授权"
        }
    }

    private func bluetoothStatusLabel(_ status: BleAuthorizationStatus) -> String {
        switch status {
        case .allowed: return "已授权"
        case .notDetermined: return "待授权"
        case .denied, .restricted: return "未授权"
        }
    }

    @ViewBuilder
    private func permissionStatusRow(
        title: String,
        subtitle: String,
        statusText: String,
        isGranted: Bool,
        isBlocked: Bool,
        action: @escaping () -> Void
    ) -> some View {
        let p = palette
        HStack(spacing: 10) {
            Circle()
                .fill(isGranted ? p.jade : (isBlocked ? p.ember : p.titanium2))
                .frame(width: 7, height: 7)

            VStack(alignment: .leading, spacing: 1.5) {
                HStack(spacing: 6) {
                    Text(title)
                        .font(.system(size: 12.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                    Text(statusText)
                        .font(.system(size: 11, weight: .medium))
                        .foregroundStyle(isGranted ? p.jade : (isBlocked ? p.ember : p.titanium))
                }
                Text(subtitle)
                    .font(.system(size: 11))
                    .foregroundStyle(p.titanium)
                    .lineLimit(1)
            }

            Spacer(minLength: 8)

            if !isGranted {
                Button("打开设置", action: action)
                    .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 7)
        .background(p.tile, in: RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
    }

    // MARK: - 多外接屏可视化横/竖屏直选绑定

    @ViewBuilder
    private func physicalScreenPickerSection(_ p: DS.Palette) -> some View {
        let externals = externalSystemDisplays
        VStack(alignment: .leading, spacing: 8) {
            HStack(alignment: .firstTextBaseline) {
                Text("对应哪块物理屏幕（用于鼠标跟随调光）")
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(p.ink)
                Spacer(minLength: 6)
                Text("点击卡片立即闪屏确认")
                    .font(.system(size: 11))
                    .foregroundStyle(p.titanium)
            }

            LazyVGrid(
                columns: [
                    GridItem(.flexible(), spacing: 8),
                    GridItem(.flexible(), spacing: 8),
                ],
                spacing: 8
            ) {
                ForEach(Array(externals.enumerated()), id: \.element.id) { index, display in
                    let isSelected = selectedLinkedDisplayId == display.id
                    let spatialTag = display.spatialTag(among: externals)
                    let occupiedByName = occupiedMonitorName(for: display.id)
                    let roleText = display.isMain ? "主屏" : "副屏"
                    let orientationText = display.isPortrait ? "竖屏" : "横屏"
                    let resolutionText: String = {
                        if display.isActive && display.width > 0 && display.height > 0 {
                            if let hz = display.refreshRateHz, hz > 0 {
                                return "\(display.width)×\(display.height) @ \(hz)Hz"
                            }
                            return "\(display.width)×\(display.height)"
                        }
                        return display.isOnline ? "已关闭" : "已断开"
                    }()

                    Button {
                        selectedLinkedDisplayId = display.id
                        if let savedId = currentSavedMonitorId {
                            _ = state.setLinkedDisplayId(display.id, for: savedId)
                        }
                        state.identifySystemDisplay(display.id)
                    } label: {
                        HStack(spacing: 10) {
                            ZStack {
                                RoundedRectangle(cornerRadius: DS.iconWellRadius, style: .continuous)
                                    .fill(isSelected ? p.inkCapsuleText.opacity(0.14) : p.surface)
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

                            VStack(alignment: .leading, spacing: 2.5) {
                                HStack(spacing: 5) {
                                    Text("\(roleText) · \(orientationText)")
                                        .font(.system(size: 12.5, weight: .semibold))
                                        .foregroundStyle(isSelected ? p.inkCapsuleText : p.ink)
                                        .lineLimit(1)
                                    if let spatialTag {
                                        Text(spatialTag)
                                            .font(.system(size: 10.5, weight: .semibold))
                                            .foregroundStyle(isSelected ? p.inkCapsuleFill : p.ink)
                                            .padding(.horizontal, 5.5)
                                            .padding(.vertical, 1.5)
                                            .background(
                                                Capsule().fill(
                                                    isSelected ? p.inkCapsuleText.opacity(0.92) : p.surface
                                                )
                                            )
                                    }
                                }

                                Text(resolutionText)
                                    .font(.system(size: 11).monospacedDigit())
                                    .foregroundStyle(isSelected ? p.inkCapsuleText.opacity(0.78) : p.titanium)
                                    .lineLimit(1)

                                if let occupiedByName, !isSelected {
                                    Text("已被「\(occupiedByName)」绑定")
                                        .font(.system(size: 10.5))
                                        .foregroundStyle(p.titanium2)
                                        .lineLimit(1)
                                        .truncationMode(.middle)
                                }
                            }

                            Spacer(minLength: 2)

                            Image(systemName: isSelected ? "checkmark.circle.fill" : "circle")
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(isSelected ? p.inkCapsuleText : p.titanium2)
                        }
                        .padding(.horizontal, 10)
                        .padding(.vertical, 9)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background {
                            RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                .fill(isSelected ? p.inkCapsuleFill : p.tile)
                        }
                        .overlay {
                            if !isSelected {
                                RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous)
                                    .strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                        }
                        .contentShape(RoundedRectangle(cornerRadius: DS.innerTileRadius, style: .continuous))
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("#\(index + 1) \(roleText) \(orientationText) \(spatialTag ?? "") \(resolutionText)")
                    .accessibilityValue(isSelected ? "已选中" : "未选中")
                }
            }
        }
    }

    private func occupiedMonitorName(for displayId: CGDirectDisplayID) -> String? {
        state.controllers.first(where: {
            $0.id != currentSavedMonitorId && $0.profile.linkedDisplayId == displayId
        })?.profile.displayName
    }

    private func preselectUnboundExternalDisplayIfNeeded(force: Bool) {
        let externals = externalSystemDisplays
        guard externals.count >= 2 else {
            if force {
                selectedLinkedDisplayId = nil
            }
            return
        }
        let currentStillValid = selectedLinkedDisplayId.map { id in
            externals.contains(where: { $0.id == id })
        } ?? false
        guard force || !currentStillValid else { return }

        selectedLinkedDisplayId = DisplayIdentityMapper.preferredUnboundExternalDisplayId(
            displays: state.systemDisplays,
            existingMonitors: state.displayIdentityEntries,
            excludingMonitorId: currentSavedMonitorId
        ) ?? externals.first?.id
    }

    private func autoFillUnconfiguredDiscoveredAdbIfNeeded() {
        guard adbAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return }
        let configured = Set(state.controllers.compactMap { $0.profile.adb.normalizedAddress })
        if let candidate = mergedDiscoveredAdbAddresses.first(where: { !configured.contains($0) }) {
            adbAddress = candidate
        } else if state.controllers.isEmpty, let first = mergedDiscoveredAdbAddresses.first {
            adbAddress = first
        }
    }

    @ViewBuilder
    private var discoveredAdbCapsulesView: some View {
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
                            let isSelected = Config.normalize(adbAddress) == dev
                            Button(dev) {
                                adbAddress = dev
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

    private func testAdbConnection() {
        guard let normalized = Config.normalize(adbAddress) else { return }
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

    /// 一键配置：经 ADB 安装显示器端 APK 并自动填好设备 ID 与 Token
    @ViewBuilder
    private var provisionRow: some View {
        let p = palette
        if state.canProvisionBluetooth {
            let hasAddress = Config.normalize(adbAddress) != nil
            let needsInlineIp = showInlineProvisionIp || adbAddress.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            VStack(alignment: .leading, spacing: 8) {
                if needsInlineIp {
                    HStack(spacing: 8) {
                        TextField("显示器 IP（如 192.168.3.160）", text: $adbAddress)
                            .textFieldStyle(.roundedBorder)
                            .onChange(of: adbAddress) { _ in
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

                    discoveredAdbCapsulesView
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
                let succeededAndSaved = !provisionFailed && currentSavedMonitorId != nil && provisionStatus != nil
                Text(provisionStatus ?? (hasAddress
                    ? "自动在显示器上安装蓝牙服务并完成配对，无需手动填写设备 ID 与 Token"
                    : "请输入或点选上方局域网显示器 IP（需先在显示器开启网络 ADB 调试），即可一键完成蓝牙配对"))
                    .font(.system(size: 11.5))
                    .foregroundStyle(provisionFailed ? p.ember : (succeededAndSaved ? p.jade : p.titanium))
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func provisionViaAdb() {
        guard let address = Config.normalize(adbAddress), !provisioning else { return }
        let existingToken: String? = {
            if let savedId = currentSavedMonitorId,
               let saved = state.controllers.first(where: { $0.id == savedId }),
               saved.profile.bluetooth.enabled {
                return saved.profile.bluetooth.token
            }
            return bleToken.isEmpty ? nil : bleToken
        }()
        provisioning = true
        provisionFailed = false
        provisionStatus = "正在连接显示器…"
        state.provisionBluetooth(address: address, existingToken: existingToken, progress: { step in
            provisionStatus = step
        }) { outcome in
            provisioning = false
            switch outcome {
            case .success(let result):
                guard Config.normalize(adbAddress) == address else {
                    provisionStatus = nil
                    return
                }
                enableBle = true
                enableAdb = true
                adbAddress = address
                bleToken = result.token
                bleDeviceId = Config.formatDeviceId(result.deviceId)
                selectedBlePeripheralUUID = nil
                _ = saveCurrentMonitor()
                showInlineProvisionIp = false
                provisionStatus = "已完成并自动保存！可直接点击「完成设置」或关闭窗口，也可再添加一台"
            case .failure(let failure):
                provisionFailed = true
                provisionStatus = failure.message
            }
        }
    }

    @discardableResult
    private func saveCurrentMonitor() -> Bool {
        errorMessage = nil
        guard enableBle || enableAdb else {
            errorMessage = "请至少启用蓝牙或无线 ADB 中的一种连接通道"
            return false
        }

        var normalizedDeviceId: String? = nil
        if enableBle {
            guard (try? BleProtocol.Command.auth(bleToken).encode()) != nil else {
                errorMessage = "请填写显示器端状态页显示的配对 Token（1–113 字节且不含控制字符）"
                return false
            }
            let trimmedId = bleDeviceId.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmedId.isEmpty {
                guard let parsed = Config.normalizeDeviceId(trimmedId) else {
                    errorMessage = "蓝牙设备 ID 需为 8 位十六进制字符（如 A3F9-1C02），或留空"
                    return false
                }
                normalizedDeviceId = parsed
            }
        }

        var normalizedAdb = ""
        if enableAdb {
            guard let addr = Config.normalize(adbAddress) else {
                errorMessage = "ADB 地址无效，请输入局域网 IP（如 192.168.3.160）"
                return false
            }
            normalizedAdb = addr
        }

        let defaultName = addedCount == 0 ? "Redmi G Pro 27U" : "显示器 \(addedCount + 1)"
        let trimmedName = monitorName.trimmingCharacters(in: .whitespacesAndNewlines)
        let resolvedName = trimmedName.isEmpty ? defaultName : trimmedName
        let resolvedLinkedDisplayId: UInt32? = externalSystemDisplays.count >= 2 ? selectedLinkedDisplayId : nil

        if let boundId = resolvedLinkedDisplayId {
            state.clearConflictingLinkedDisplay(boundId, excluding: currentSavedMonitorId)
        }

        if let savedId = currentSavedMonitorId {
            let existingProfile = state.controllers.first(where: { $0.id == savedId })?.profile
            let preservedPeripheralUUID: UUID? = {
                if let selectedBlePeripheralUUID { return selectedBlePeripheralUUID }
                if let existingProfile, existingProfile.bluetooth.deviceId == normalizedDeviceId {
                    return existingProfile.bluetooth.peripheralUUID
                }
                return nil
            }()
            let updated = MonitorProfile(
                id: savedId,
                name: resolvedName,
                bluetooth: BluetoothConfig(
                    enabled: enableBle,
                    token: bleToken,
                    deviceId: normalizedDeviceId,
                    peripheralUUID: preservedPeripheralUUID
                ),
                adb: AdbConfig(
                    enabled: enableAdb,
                    address: normalizedAdb
                ),
                linkedDisplayId: resolvedLinkedDisplayId ?? existingProfile?.linkedDisplayId
            )
            state.updateMonitor(updated)
        } else {
            let profile = MonitorProfile(
                name: resolvedName,
                bluetooth: BluetoothConfig(
                    enabled: enableBle,
                    token: bleToken,
                    deviceId: normalizedDeviceId,
                    peripheralUUID: selectedBlePeripheralUUID
                ),
                adb: AdbConfig(
                    enabled: enableAdb,
                    address: normalizedAdb
                ),
                linkedDisplayId: resolvedLinkedDisplayId
            )
            state.addMonitor(profile)
            currentSavedMonitorId = profile.id
        }
        return true
    }

    private func resetForNextMonitor() {
        addedCount += 1
        currentSavedMonitorId = nil
        showInlineProvisionIp = true
        monitorName = "显示器 \(state.controllers.count + 1)"
        enableBle = false
        bleDeviceId = ""
        selectedBlePeripheralUUID = nil
        bleToken = ""
        enableAdb = true
        adbAddress = ""
        adbTestStatus = nil
        adbNeedsLocalNetwork = false
        errorMessage = nil
        provisionStatus = nil
        provisionFailed = false
        preselectUnboundExternalDisplayIfNeeded(force: true)
        autoFillUnconfiguredDiscoveredAdbIfNeeded()
    }
}
