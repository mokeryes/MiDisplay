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
        newWindow.title = "MonitorSwitch 设置引导"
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
    @State private var provisioning = false
    @State private var provisionStatus: String?
    @State private var provisionFailed = false

    private var palette: DS.Palette {
        DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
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
                            Text(addedCount == 0 ? "欢迎使用 MonitorSwitch" : "添加第 \(addedCount + 1) 台显示器")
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

                        AirCard(padding: 14) {
                            VStack(alignment: .leading, spacing: 6) {
                                Text("显示器名称")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(p.ink)
                                TextField("例如：左屏 / 主屏 / Redmi G Pro 27U", text: $monitorName)
                                    .textFieldStyle(.roundedBorder)
                            }
                        }

                        AirCard(padding: 14) {
                            VStack(alignment: .leading, spacing: 10) {
                                HStack {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text("蓝牙（BLE）通道")
                                            .font(.system(size: 14, weight: .semibold))
                                            .foregroundStyle(p.ink)
                                        Text("低延迟可断网，需在显示器安装 MonitorSwitchBLE.apk")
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
                                                    Text(state.bleCentralStatus == .scanning ? "正在搜索附近的 MonitorSwitchBLE 显示器…" : state.bleCentralStatus.label)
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

                                    TextField("配对 Token（见显示器端 MonitorSwitch BLE 状态页）", text: $bleToken)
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
                                            .onChange(of: adbAddress) { _ in
                                                adbTestStatus = nil
                                                adbNeedsLocalNetwork = false
                                                errorMessage = nil
                                            }
                                        Button(adbTesting ? "测速中…" : "测试连接") {
                                            testAdbConnection()
                                        }
                                        .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 28))
                                        .disabled(adbTesting || Config.normalize(adbAddress) == nil)
                                    }

                                    if !state.discoveredAdbDevices.isEmpty {
                                        HStack(spacing: 6) {
                                            Text("已发现")
                                                .font(.system(size: 11.5, weight: .medium))
                                                .foregroundStyle(p.titanium)
                                            ForEach(state.discoveredAdbDevices, id: \.self) { dev in
                                                Button(dev) {
                                                    adbAddress = dev
                                                    adbTestStatus = nil
                                                    adbNeedsLocalNetwork = false
                                                }
                                                .buttonStyle(InkCapsuleButtonStyle(prominent: false, height: 24))
                                            }
                                        }
                                    }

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
            state.refreshAdbDevices()
            if adbAddress.isEmpty, let first = state.discoveredAdbDevices.first {
                adbAddress = first
            }
        }
        .onChange(of: state.discoveredAdbDevices) { devices in
            if adbAddress.isEmpty, let first = devices.first {
                adbAddress = first
            }
        }
        .onDisappear {
            state.stopBleDiscovery()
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
            VStack(alignment: .leading, spacing: 6) {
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
                Text(provisionStatus ?? (hasAddress
                    ? "自动在显示器上安装蓝牙服务并完成配对，无需手动填写设备 ID 与 Token"
                    : "先在下方「无线 ADB」填写显示器 IP，即可自动安装并完成蓝牙配对"))
                    .font(.system(size: 11.5))
                    .foregroundStyle(provisionFailed ? p.ember : p.titanium)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private func provisionViaAdb() {
        guard let address = Config.normalize(adbAddress), !provisioning else { return }
        provisioning = true
        provisionFailed = false
        provisionStatus = "正在连接显示器…"
        state.provisionBluetooth(address: address, existingToken: nil, progress: { step in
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
                bleToken = result.token
                bleDeviceId = Config.formatDeviceId(result.deviceId)
                selectedBlePeripheralUUID = nil
                provisionStatus = "已完成：设备 ID 与 Token 已自动填好，继续下一步即可"
            case .failure(let failure):
                provisionFailed = true
                provisionStatus = failure.message
            }
        }
    }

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
        let profile = MonitorProfile(
            name: trimmedName.isEmpty ? defaultName : trimmedName,
            bluetooth: BluetoothConfig(
                enabled: enableBle,
                token: bleToken,
                deviceId: normalizedDeviceId,
                peripheralUUID: selectedBlePeripheralUUID
            ),
            adb: AdbConfig(
                enabled: enableAdb,
                address: normalizedAdb
            )
        )
        state.addMonitor(profile)
        addedCount += 1
        return true
    }

    private func resetForNextMonitor() {
        monitorName = "显示器 \(state.controllers.count + 1)"
        bleDeviceId = ""
        selectedBlePeripheralUUID = nil
        adbAddress = ""
        adbTestStatus = nil
        adbNeedsLocalNetwork = false
        errorMessage = nil
        bleToken = ""
        provisionStatus = nil
        provisionFailed = false
    }
}
