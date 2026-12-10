// 离屏渲染 MiDisplay macOS 主面板 @2x Retina 暗色模式截图（纯内存预览状态，零系统副作用）
//
// 特性：
// - 直接链接仓库内真实 SwiftUI 界面源码（PanelContent / DesignSystem / MonitorOrientationIcon / MonitorController / Core），
//   100% 还原真实产品视觉，绝不修改任何业务源码。
// - 提供纯内存、零副作用的 AppState 预览实现：绝不读写 com.midisplay.app / com.monitorswitch.app / com.wuhan.monitorswitch
//   UserDefaults，绝不启动 adb，绝不触发蓝牙或局域网扫描/权限请求。
// - 使用隔离的临时 UserDefaults suite 展开「画面与控光」卡片，导出后立即清理，不残留任何偏好文件。
//
// 运行示例（在仓库根目录执行，编译产物仅放 /tmp 并在结束后自动清理）：
//   TMP_BIN="$(mktemp /tmp/midisplay_shot.XXXXXX)"
//   swiftc -O -swift-version 5 -parse-as-library \
//     -target "$(uname -m)-apple-macos13.0" \
//     macos/Sources/Core/*.swift \
//     macos/Sources/App/DesignSystem.swift \
//     macos/Sources/App/MonitorOrientationIcon.swift \
//     macos/Sources/App/VolumeHUD.swift \
//     macos/Sources/App/MonitorController.swift \
//     macos/Sources/App/PanelContent.swift \
//     macos/tools/make_screenshot.swift \
//     -o "$TMP_BIN" && "$TMP_BIN" screenshot-macos.png && rm -f "$TMP_BIN"

import AppKit
import CoreGraphics
import Foundation
import ImageIO
import SwiftUI
import UniformTypeIdentifiers

// MARK: - 纯内存预览 AppState（与 PanelContent 所需接口完全一致，零副作用）

@MainActor
final class AppState: ObservableObject {
    enum BleRepairState: Equatable {
        case repairing(step: String)
        case succeeded(deviceId: String)
        case failed(String)
    }

    @Published var controllers: [MonitorController] = []
    @Published var selectedMonitorId: UUID?
    @Published var systemDisplays: [SystemDisplayInfo] = []
    @Published var displayPowerError: String?
    @Published var syncInputSwitchInPanel: Bool = true
    @Published var bleRepairStates: [UUID: BleRepairState] = [:]

    /// 预览态启用屏幕开关交互视觉，避免开关呈现灰色禁用态
    var displayPowerSupported: Bool = true

    /// 仅作为 MonitorController 依赖占位；永不调用任何会创建 CBCentralManager 的方法
    let bleManager = BleManager()

    init() {}

    var selectedController: MonitorController? {
        if let selectedMonitorId,
           let match = controllers.first(where: { $0.id == selectedMonitorId }) {
            return match
        }
        return controllers.first
    }

    var displayIdentityEntries: [DisplayIdentityMapper.MonitorEntry] {
        controllers.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.id,
                displayName: $0.profile.displayName,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online
            )
        }
    }

    var canSwapMonitorDisplayBindings: Bool {
        DisplayIdentityMapper.swappedBindings(
            displays: systemDisplays,
            monitors: displayIdentityEntries
        ) != nil
    }

    var hasDisabledSystemDisplay: Bool {
        systemDisplays.contains { !$0.isActive }
    }

    func canDisableSystemDisplay(_ displayId: CGDirectDisplayID) -> Bool {
        DisplayPowerPolicy.canDisable(displayId: displayId, among: systemDisplays)
    }

    func canRepairBluetoothAuthViaAdb(for controller: MonitorController) -> Bool {
        false
    }

    // 预览态空操作桩，避免触碰任何系统服务或 UserDefaults
    func applyDockPolicy() {}
    func selectMonitor(_ id: UUID) { selectedMonitorId = id }
    func setInputFromPanel(_ source: InputSource, for controller: MonitorController) {}
    func openLocalNetworkSettings() {}
    func restartAdbServerAndRefresh() {}
    func repairBluetoothAuthViaAdb(for controller: MonitorController) {}
    func refreshSystemDisplays() {}
    func refreshAll() {}
    func openSettings() {}
    func swapMonitorDisplayBindings() {}
    func enableAllSystemDisplays() {}
    func setSystemDisplayEnabled(_ displayId: CGDirectDisplayID, enabled: Bool) {}
    func openOnboarding() {}
}

// MARK: - 面板展示外框（无标题栏红黄绿按钮，388pt 面板 + 20pt 连续圆角 + 透明外边距立体投影）

private struct ScreenshotPanelFrame: View {
    @ObservedObject var state: AppState
    let panelWidth: CGFloat
    let cornerRadius: CGFloat
    let paddingH: CGFloat
    let paddingTop: CGFloat
    let paddingBottom: CGFloat

    var body: some View {
        ZStack {
            // 投影底层：仅负责绘制精致双层 macOS 窗口投影
            RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                .fill(Color(hex: 0x111215))
                .shadow(color: Color.black.opacity(0.32), radius: 6, x: 0, y: 2)
                .shadow(color: Color.black.opacity(0.46), radius: 22, x: 0, y: 12)

            // 真实主面板内容：使用 isStandaloneWindow = true 让卡片自适应 388pt，
            // 并由外层统一铺设无接缝 AirBackdrop，同时抵消 standalone 顶部 16pt 交通灯留白
            ZStack {
                AirBackdrop(showAmbientGlow: false)
                PanelContent(state: state, isStandaloneWindow: true)
                    .padding(.top, -16)
            }
            .clipShape(RoundedRectangle(cornerRadius: cornerRadius, style: .continuous))
            .overlay {
                RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                    .strokeBorder(
                        LinearGradient(
                            colors: [
                                Color.white.opacity(0.22),
                                Color.white.opacity(0.09),
                                Color.white.opacity(0.05),
                            ],
                            startPoint: .top,
                            endPoint: .bottom
                        ),
                        lineWidth: 0.75
                    )
            }
            .overlay {
                RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                    .strokeBorder(Color.black.opacity(0.45), lineWidth: 0.5)
            }
        }
        .frame(width: panelWidth)
        .fixedSize(horizontal: false, vertical: true)
        .padding(.horizontal, paddingH)
        .padding(.top, paddingTop)
        .padding(.bottom, paddingBottom)
    }
}

// MARK: - 离屏渲染主入口

@main
@MainActor
struct MiDisplayScreenshotGenerator {
    static func main() {
        let outputPath: String
        if CommandLine.arguments.count >= 2 && !CommandLine.arguments[1].isEmpty {
            outputPath = CommandLine.arguments[1]
        } else {
            outputPath = "screenshot-macos.png"
        }

        // 以纯后台无界面模式初始化 AppKit，不抢焦点、不在 Dock 闪现
        let app = NSApplication.shared
        app.setActivationPolicy(.prohibited)

        // 构造纯内存隔离的临时 UserDefaults suite 展开「画面与控光」（仅使用 register(defaults:) 避免 cfprefsd 落盘 plist）
        let tempSuiteName = "com.midisplay.ephemeral.screenshot.\(UUID().uuidString)"
        guard let isolatedDefaults = UserDefaults(suiteName: tempSuiteName) else {
            fputs("❌ 无法创建临时隔离 UserDefaults suite\n", stderr)
            exit(1)
        }
        isolatedDefaults.register(defaults: [
            "MonitorSwitch.expandPictureControls": true,
        ])

        let state = buildPreviewState()

        let panelWidth: CGFloat = 388
        let cornerRadius: CGFloat = 20
        let paddingH: CGFloat = 44
        let paddingTop: CGFloat = 44
        let paddingBottom: CGFloat = 48
        let totalWidth = panelWidth + paddingH * 2 // 476pt -> @2x = 952px

        let rootView = ScreenshotPanelFrame(
            state: state,
            panelWidth: panelWidth,
            cornerRadius: cornerRadius,
            paddingH: paddingH,
            paddingTop: paddingTop,
            paddingBottom: paddingBottom
        )
        .defaultAppStorage(isolatedDefaults)
        .environment(\.colorScheme, .dark)

        let darkAppearance = NSAppearance(named: .darkAqua)
        NSApp.appearance = darkAppearance

        let hostingView = NSHostingView(rootView: rootView)
        hostingView.appearance = darkAppearance
        hostingView.wantsLayer = true
        hostingView.layer?.backgroundColor = NSColor.clear.cgColor

        // 首次粗测内容高度
        hostingView.frame = NSRect(x: 0, y: 0, width: totalWidth, height: 1200)
        hostingView.layoutSubtreeIfNeeded()
        var measuredHeight = ceil(hostingView.fittingSize.height)
        if measuredHeight < 400 {
            measuredHeight = 900
        }

        // 放入屏幕外的透明无边框 NSWindow，确保 SwiftUI .onAppear 与 GeometryReader 真实执行
        let window = NSWindow(
            contentRect: NSRect(x: -10000, y: -10000, width: totalWidth, height: measuredHeight),
            styleMask: [.borderless],
            backing: .buffered,
            defer: false
        )
        window.appearance = darkAppearance
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        window.contentView = hostingView
        window.orderBack(nil)

        // 跑一小段主 RunLoop 让 @AppStorage 展开、.onAppear 同步背光(68%)/音量(42) 与滑块布局完全收敛
        RunLoop.main.run(until: Date().addingTimeInterval(0.20))
        hostingView.layoutSubtreeIfNeeded()

        let finalHeight = ceil(hostingView.fittingSize.height)
        if abs(finalHeight - measuredHeight) > 0.5 {
            window.setContentSize(NSSize(width: totalWidth, height: finalHeight))
            hostingView.frame = NSRect(x: 0, y: 0, width: totalWidth, height: finalHeight)
            hostingView.layoutSubtreeIfNeeded()
            RunLoop.main.run(until: Date().addingTimeInterval(0.15))
            hostingView.layoutSubtreeIfNeeded()
        }

        let targetSize = NSSize(width: totalWidth, height: finalHeight)
        guard let cgImage = renderAt2x(view: hostingView, size: targetSize, appearance: darkAppearance) else {
            fputs("❌ 离屏 @2x 渲染失败\n", stderr)
            window.orderOut(nil)
            exit(1)
        }

        window.orderOut(nil)

        let outputURL = URL(fileURLWithPath: outputPath).standardizedFileURL
        guard writePNG(cgImage: cgImage, to: outputURL, dpi: 144) else {
            fputs("❌ 写出 PNG 失败: \(outputURL.path)\n", stderr)
            exit(1)
        }

        let fileSize = (try? FileManager.default.attributesOfItem(atPath: outputURL.path)[.size] as? Int) ?? 0
        print("✅ 已生成 @2x 暗色模式主面板截图: \(outputURL.path)")
        print("   尺寸: \(cgImage.width)×\(cgImage.height) px（逻辑 \(Int(targetSize.width))×\(Int(targetSize.height)) pt，面板宽 \(Int(panelWidth)) pt）")
        print("   体积: \(fileSize) bytes (\(String(format: "%.1f", Double(fileSize) / 1024.0)) KB)")
    }

    private static func buildPreviewState() -> AppState {
        let state = AppState()

        let primaryDisplayId: CGDirectDisplayID = 2
        let portraitDisplayId: CGDirectDisplayID = 3

        let primaryProfile = MonitorProfile(
            name: "Redmi G Pro 27U 160hz",
            bluetooth: BluetoothConfig(enabled: true, token: "MiDisplayBLE", deviceId: "A3F91C02"),
            adb: AdbConfig(enabled: true, address: "192.168.31.101:5555"),
            linkedDisplayId: primaryDisplayId
        )

        let secondaryProfile = MonitorProfile(
            name: "Redmi G Pro 27U 144hz",
            bluetooth: BluetoothConfig(enabled: true, token: "MiDisplayBLE", deviceId: "B7D42E19"),
            adb: AdbConfig(enabled: true, address: "192.168.31.102:5555"),
            linkedDisplayId: portraitDisplayId
        )

        let primary = MonitorController(profile: primaryProfile, bleManager: state.bleManager)
        primary.bluetoothStatus = .ready
        primary.bluetoothHealth = TransportHealth(configured: true, online: true, latencyMs: 18, detail: "蓝牙已连接")
        primary.adbHealth = TransportHealth(configured: true, online: true, latencyMs: 36, detail: "在线")
        primary.selection = TransportRouter.select(bluetooth: primary.bluetoothHealth, adb: primary.adbHealth)
        primary.currentSource = 29 // DP
        primary.backlight = 68
        primary.volume = 42
        primary.volumeMax = 100
        primary.isMuted = false
        primary.pictureMode = .standard
        primary.rawPictureMode = 14
        primary.isHdr = false
        primary.localDimming = .high

        let secondary = MonitorController(profile: secondaryProfile, bleManager: state.bleManager)
        secondary.bluetoothStatus = .ready
        secondary.bluetoothHealth = TransportHealth(configured: true, online: true, latencyMs: 21, detail: "蓝牙已连接")
        secondary.adbHealth = TransportHealth(configured: true, online: true, latencyMs: 41, detail: "在线")
        secondary.selection = TransportRouter.select(bluetooth: secondary.bluetoothHealth, adb: secondary.adbHealth)
        secondary.currentSource = 29 // DP
        secondary.backlight = 68
        secondary.volume = 35
        secondary.volumeMax = 100
        secondary.isMuted = false
        secondary.pictureMode = .standard
        secondary.rawPictureMode = 14
        secondary.isHdr = false
        secondary.localDimming = .high

        state.controllers = [primary, secondary]
        state.selectedMonitorId = primary.id
        state.syncInputSwitchInPanel = true
        state.displayPowerSupported = true

        state.systemDisplays = [
            SystemDisplayInfo(
                id: 1,
                name: "内置显示器",
                isBuiltin: true,
                isActive: true,
                isOnline: true,
                isMain: false,
                width: 1512,
                height: 982,
                rotationDegrees: 0,
                refreshRateHz: nil,
                bounds: CGRect(x: -1512, y: 458, width: 1512, height: 982)
            ),
            SystemDisplayInfo(
                id: primaryDisplayId,
                name: "Mi Monitor (2)",
                isBuiltin: false,
                isActive: true,
                isOnline: true,
                isMain: true,
                width: 2560,
                height: 1440,
                rotationDegrees: 0,
                refreshRateHz: 160,
                bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440)
            ),
            SystemDisplayInfo(
                id: portraitDisplayId,
                name: "Mi Monitor (1)",
                isBuiltin: false,
                isActive: true,
                isOnline: true,
                isMain: false,
                width: 1440,
                height: 2560,
                rotationDegrees: 90,
                refreshRateHz: 144,
                bounds: CGRect(x: 2560, y: -560, width: 1440, height: 2560)
            ),
        ]

        return state
    }

    private static func renderAt2x(view: NSView, size: NSSize, appearance: NSAppearance?) -> CGImage? {
        let scale = 2
        let pixelsWide = Int(size.width) * scale
        let pixelsHigh = Int(size.height) * scale

        guard let rep = NSBitmapImageRep(
            bitmapDataPlanes: nil,
            pixelsWide: pixelsWide,
            pixelsHigh: pixelsHigh,
            bitsPerSample: 8,
            samplesPerPixel: 4,
            hasAlpha: true,
            isPlanar: false,
            colorSpaceName: .calibratedRGB,
            bytesPerRow: 0,
            bitsPerPixel: 0
        ) else {
            return nil
        }
        rep.size = size

        var result: CGImage?
        let drawBlock = {
            view.cacheDisplay(in: NSRect(origin: .zero, size: size), to: rep)
            result = rep.cgImage
        }

        if let appearance {
            appearance.performAsCurrentDrawingAppearance {
                drawBlock()
            }
        } else {
            drawBlock()
        }

        return result
    }

    private static func writePNG(cgImage: CGImage, to url: URL, dpi: Double) -> Bool {
        guard let dest = CGImageDestinationCreateWithURL(
            url as CFURL,
            UTType.png.identifier as CFString,
            1,
            nil
        ) else {
            return false
        }
        let properties: [CFString: Any] = [
            kCGImagePropertyDPIWidth: dpi,
            kCGImagePropertyDPIHeight: dpi,
        ]
        CGImageDestinationAddImage(dest, cgImage, properties as CFDictionary)
        return CGImageDestinationFinalize(dest)
    }
}
