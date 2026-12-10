import SwiftUI
import AppKit

// MARK: - 屏幕名称与序号统一格式化（确保下拉列表与物理屏幕大号浮层 100% 一致）

enum SystemDisplayLabelFormatter {
    /// 生成与设置页下拉菜单完全一致的屏幕标题：
    /// - 外接屏：`#1 Redmi G Pro 27U`、`#2 Redmi G Pro 27U (2)`
    /// - 内置屏：`内置视网膜显示器`（优先采用 NSScreen 本地化名称）
    static func screenTitle(
        displayId: CGDirectDisplayID?,
        screenLocalizedName: String?,
        systemDisplays: [SystemDisplayInfo]
    ) -> String {
        let externalDisplays = systemDisplays.filter { !$0.isBuiltin }
        let matchedInfo = displayId.flatMap { id in
            systemDisplays.first(where: { $0.id == id })
        }
        let isBuiltin: Bool
        if let info = matchedInfo {
            isBuiltin = info.isBuiltin
        } else if let id = displayId {
            isBuiltin = CGDisplayIsBuiltin(id) != 0
        } else {
            isBuiltin = false
        }

        if isBuiltin {
            if let live = screenLocalizedName?.trimmingCharacters(in: .whitespacesAndNewlines),
               !live.isEmpty {
                return live
            }
            return matchedInfo?.name ?? "内置视网膜显示器"
        }

        let baseName: String = {
            if let infoName = matchedInfo?.name, !infoName.isEmpty {
                return infoName
            }
            if let live = screenLocalizedName?.trimmingCharacters(in: .whitespacesAndNewlines),
               !live.isEmpty {
                return live
            }
            if let displayId {
                return "显示器 #\(displayId)"
            }
            return "外接显示器"
        }()

        if let displayId,
           let extIndex = externalDisplays.firstIndex(where: { $0.id == displayId }) {
            return "#\(extIndex + 1) \(baseName)"
        }
        return baseName
    }

    /// 设置页下拉列表单行文案（如 `#1 Mi Monitor (2)（主屏 · 2560×1440 @ 160Hz）`）
    static func pickerItemTitle(index: Int, display: SystemDisplayInfo) -> String {
        "#\(index + 1) \(display.pickerLabel)"
    }

    /// 浮层副标题：角色 + 分辨率（与下拉列表括号内信息一致）
    static func screenSubtitle(
        displayId: CGDirectDisplayID?,
        fallbackPointSize: NSSize,
        backingScaleFactor: CGFloat,
        systemDisplays: [SystemDisplayInfo]
    ) -> String {
        if let displayId,
           let info = systemDisplays.first(where: { $0.id == displayId }),
           info.width > 0, info.height > 0 {
            return info.subtitle
        }
        let isBuiltin = displayId.map { CGDisplayIsBuiltin($0) != 0 } ?? false
        let isMain = displayId.map { CGDisplayIsMain($0) != 0 } ?? false
        let role = isBuiltin ? "内置" : (isMain ? "主屏" : "外接")
        let w = max(1, Int(round(fallbackPointSize.width)))
        let h = max(1, Int(round(fallbackPointSize.height)))
        if backingScaleFactor > 1.0 {
            let pw = Int(round(fallbackPointSize.width * backingScaleFactor))
            let ph = Int(round(fallbackPointSize.height * backingScaleFactor))
            return "\(role) · \(w)×\(h)（\(pw)×\(ph) px）"
        }
        return "\(role) · \(w)×\(h)"
    }
}

// MARK: - 多屏幕物理位置一键「识别屏幕」大号 Air 毛玻璃浮层

struct ScreenOverlayDescriptor: Equatable {
    let displayId: CGDirectDisplayID?
    let title: String
    let subtitle: String
    let boundMonitorName: String?
    let autoMatchedMonitorName: String?
    let isBuiltin: Bool
    let isPortrait: Bool
    let rotationDegrees: Int

    init(
        displayId: CGDirectDisplayID?,
        title: String,
        subtitle: String,
        boundMonitorName: String?,
        autoMatchedMonitorName: String? = nil,
        isBuiltin: Bool,
        isPortrait: Bool = false,
        rotationDegrees: Int = 0
    ) {
        self.displayId = displayId
        self.title = title
        self.subtitle = subtitle
        self.boundMonitorName = boundMonitorName
        self.autoMatchedMonitorName = autoMatchedMonitorName
        self.isBuiltin = isBuiltin
        self.isPortrait = isPortrait
        self.rotationDegrees = rotationDegrees
    }
}

private final class ScreenIdentifierPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

@MainActor
final class DisplayIdentifierOverlay {
    static let shared = DisplayIdentifierOverlay()

    static let holdDuration: TimeInterval = 2.6
    private static let fadeDuration: TimeInterval = 0.28
    private static let cardSize = NSSize(width: 404, height: 158)

    private var activePanels: [ScreenIdentifierPanel] = []
    private var dismissWorkItem: DispatchWorkItem?
    private var generation: Int = 0

    /// 在当前所有活跃的 `NSScreen.screens` 正中央同时弹出无边框置顶穿透点击的 Air 毛玻璃识别卡片（持续 2.6 秒自动淡出）
    func showAllScreens(
        systemDisplays: [SystemDisplayInfo],
        controllers: [MonitorController]
    ) {
        let screens = NSScreen.screens
        guard !screens.isEmpty else { return }

        generation &+= 1
        let currentGeneration = generation
        dismissWorkItem?.cancel()
        dismissAllImmediately()

        var boundByDisplayId: [CGDirectDisplayID: String] = [:]
        for controller in controllers {
            if let linkedId = controller.profile.linkedDisplayId {
                boundByDisplayId[linkedId] = controller.profile.displayName
            }
        }
        let identityEntries = controllers.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.id,
                displayName: $0.profile.displayName,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online
            )
        }
        let identityMapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: systemDisplays,
            monitors: identityEntries
        )

        for screen in screens {
            let displayId = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value
            let matchedInfo = displayId.flatMap { id in systemDisplays.first(where: { $0.id == id }) }
            let isBuiltin: Bool
            if let info = matchedInfo {
                isBuiltin = info.isBuiltin
            } else if let id = displayId {
                isBuiltin = CGDisplayIsBuiltin(id) != 0
            } else {
                isBuiltin = false
            }
            let rotationDegrees: Int
            let isPortrait: Bool
            if let info = matchedInfo {
                rotationDegrees = info.rotationDegrees
                isPortrait = info.isPortrait
            } else if let id = displayId {
                let normalized = SystemDisplayInfo.normalizeRotation(CGDisplayRotation(id))
                rotationDegrees = normalized
                isPortrait = !isBuiltin && (normalized == 90 || normalized == 270 || screen.frame.height > screen.frame.width)
            } else {
                rotationDegrees = 0
                isPortrait = !isBuiltin && screen.frame.height > screen.frame.width
            }
            let title = SystemDisplayLabelFormatter.screenTitle(
                displayId: displayId,
                screenLocalizedName: screen.localizedName,
                systemDisplays: systemDisplays
            )
            let subtitle = SystemDisplayLabelFormatter.screenSubtitle(
                displayId: displayId,
                fallbackPointSize: screen.frame.size,
                backingScaleFactor: screen.backingScaleFactor,
                systemDisplays: systemDisplays
            )
            let boundName = displayId.flatMap { boundByDisplayId[$0] }
            let autoMatchedName: String? = {
                guard boundName == nil,
                      let id = displayId,
                      let monitorId = identityMapping.monitorIdByDisplayId[id],
                      let controller = controllers.first(where: { $0.id == monitorId }) else {
                    return nil
                }
                return controller.profile.displayName
            }()

            let descriptor = ScreenOverlayDescriptor(
                displayId: displayId,
                title: title,
                subtitle: subtitle,
                boundMonitorName: boundName,
                autoMatchedMonitorName: autoMatchedName,
                isBuiltin: isBuiltin,
                isPortrait: isPortrait,
                rotationDegrees: rotationDegrees
            )
            let panel = makePanel(for: screen, descriptor: descriptor)
            panel.alphaValue = 1
            panel.orderFrontRegardless()
            activePanels.append(panel)
        }

        let work = DispatchWorkItem { [weak self] in
            self?.fadeOutAll(expectedGeneration: currentGeneration)
        }
        dismissWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.holdDuration, execute: work)
    }

    private func makePanel(for screen: NSScreen, descriptor: ScreenOverlayDescriptor) -> ScreenIdentifierPanel {
        let size = Self.cardSize
        let panel = ScreenIdentifierPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isFloatingPanel = true
        panel.level = .floating
        panel.backgroundColor = .clear
        panel.isOpaque = false
        panel.hasShadow = true
        panel.ignoresMouseEvents = true
        panel.hidesOnDeactivate = false
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let blur = NSVisualEffectView(frame: NSRect(origin: .zero, size: size))
        blur.material = .hudWindow
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.wantsLayer = true
        blur.layer?.cornerRadius = 26
        blur.layer?.cornerCurve = .continuous
        blur.layer?.masksToBounds = true

        let hosting = NSHostingView(
            rootView: DisplayIdentifierCardView(descriptor: descriptor, size: size)
        )
        hosting.translatesAutoresizingMaskIntoConstraints = false
        blur.addSubview(hosting)
        NSLayoutConstraint.activate([
            hosting.leadingAnchor.constraint(equalTo: blur.leadingAnchor),
            hosting.trailingAnchor.constraint(equalTo: blur.trailingAnchor),
            hosting.topAnchor.constraint(equalTo: blur.topAnchor),
            hosting.bottomAnchor.constraint(equalTo: blur.bottomAnchor),
        ])

        panel.contentView = blur
        let frame = screen.frame
        panel.setFrameOrigin(
            NSPoint(
                x: round(frame.midX - size.width / 2),
                y: round(frame.midY - size.height / 2)
            )
        )
        panel.invalidateShadow()
        return panel
    }

    private func fadeOutAll(expectedGeneration: Int) {
        guard generation == expectedGeneration else { return }
        let panelsToClose = activePanels
        guard !panelsToClose.isEmpty else { return }

        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
            dismissAllImmediately()
            return
        }

        NSAnimationContext.runAnimationGroup({ context in
            context.duration = Self.fadeDuration
            for panel in panelsToClose {
                panel.animator().alphaValue = 0
            }
        }, completionHandler: { [weak self] in
            Task { @MainActor in
                guard let self, self.generation == expectedGeneration else {
                    for panel in panelsToClose {
                        panel.orderOut(nil)
                    }
                    return
                }
                self.dismissAllImmediately()
            }
        })
    }

    private func dismissAllImmediately() {
        for panel in activePanels {
            panel.orderOut(nil)
        }
        activePanels.removeAll()
    }
}

private struct DisplayIdentifierCardView: View {
    let descriptor: ScreenOverlayDescriptor
    let size: NSSize

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        VStack(spacing: 9) {
            HStack(spacing: 10) {
                MonitorOrientationIcon(
                    isBuiltin: descriptor.isBuiltin,
                    isPortrait: descriptor.isPortrait,
                    rotationDegrees: descriptor.rotationDegrees,
                    isActive: true,
                    size: 24
                )
                .foregroundStyle(p.ink)

                Text(descriptor.title)
                    .font(.system(size: 25, weight: .bold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                    .minimumScaleFactor(0.72)
            }

            Text(descriptor.subtitle)
                .font(.system(size: 13.5, weight: .medium).monospacedDigit())
                .foregroundStyle(p.titanium)
                .lineLimit(1)

            if let boundName = descriptor.boundMonitorName {
                HStack(spacing: 6) {
                    Image(systemName: "checkmark.circle.fill")
                        .font(.system(size: 11.5, weight: .semibold))
                    Text("已绑定：\(boundName)")
                        .font(.system(size: 12.5, weight: .semibold))
                        .lineLimit(1)
                        .truncationMode(.middle)
                }
                .foregroundStyle(p.jade)
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background {
                    Capsule().fill(p.jadeWash)
                }
                .padding(.top, 2)
            } else if let autoName = descriptor.autoMatchedMonitorName {
                HStack(spacing: 6) {
                    Image(systemName: "sparkles")
                        .font(.system(size: 11, weight: .semibold))
                    Text("自动匹配：\(autoName)")
                        .font(.system(size: 12, weight: .medium))
                        .lineLimit(1)
                        .truncationMode(.middle)
                }
                .foregroundStyle(p.ink)
                .padding(.horizontal, 12)
                .padding(.vertical, 4.5)
                .background {
                    Capsule().fill(p.tile.opacity(0.9))
                }
                .padding(.top, 2)
            } else if !descriptor.isBuiltin {
                Text("尚未手动绑定显示器配置")
                    .font(.system(size: 11.5, weight: .medium))
                    .foregroundStyle(p.titanium2)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 4)
                    .background {
                        Capsule().fill(p.tile.opacity(0.85))
                    }
                    .padding(.top, 2)
            }
        }
        .padding(.horizontal, 24)
        .padding(.vertical, 18)
        .frame(width: size.width, height: size.height)
        .background {
            RoundedRectangle(cornerRadius: 26, style: .continuous)
                .fill(reduceTransparency ? p.airBase : p.surface.opacity(0.88))
        }
        .overlay {
            RoundedRectangle(cornerRadius: 26, style: .continuous)
                .strokeBorder(
                    LinearGradient(colors: [p.rimTop, p.rimBottom], startPoint: .top, endPoint: .bottom),
                    lineWidth: 1
                )
        }
        .overlay {
            RoundedRectangle(cornerRadius: 26, style: .continuous)
                .strokeBorder(p.hairline, lineWidth: 0.5)
        }
    }
}

// MARK: - 目标显示器轻微背光闪烁定位（每台控制器专属串行队列，确保 350ms 后 100% 恢复原亮度）

@MainActor
final class MonitorBacklightPulser {
    static let shared = MonitorBacklightPulser()

    nonisolated static let offsetDelta: Int = 12
    nonisolated static let holdDuration: TimeInterval = 0.35

    private var serialQueues: [UUID: DispatchQueue] = [:]
    private(set) var pulsingMonitorIds: Set<UUID> = []

    /// 背光偏移算法：当前值 > 20 则减 12，否则加 12（严格限制在 1...100 范围内）
    nonisolated static func pulsedBacklightValue(from original: Int) -> Int {
        let clamped = min(max(original, 1), 100)
        if clamped > 20 {
            return max(1, clamped - offsetDelta)
        } else {
            return min(100, clamped + offsetDelta)
        }
    }

    func isPulsing(_ monitorId: UUID) -> Bool {
        pulsingMonitorIds.contains(monitorId)
    }

    func canPulse(_ controller: MonitorController?) -> Bool {
        guard let controller else { return false }
        let current = Int(controller.backlight.rounded())
        return controller.online
            && (1...100).contains(current)
            && !controller.isDraggingBacklight
    }

    private func serialQueue(for monitorId: UUID) -> DispatchQueue {
        if let existing = serialQueues[monitorId] {
            return existing
        }
        let queue = DispatchQueue(
            label: "com.wuhan.monitorswitch.backlight-pulse.\(monitorId.uuidString)",
            qos: .userInitiated
        )
        serialQueues[monitorId] = queue
        return queue
    }

    /// 串行执行「临时偏移 12 点 → 保持 350ms → 恢复原背光值」
    @discardableResult
    func pulse(
        controller: MonitorController,
        bleManager: BleManager,
        onStateChange: (() -> Void)? = nil
    ) -> Bool {
        guard canPulse(controller), !pulsingMonitorIds.contains(controller.id) else {
            return false
        }
        guard let primary = controller.activeTransport else {
            return false
        }

        let monitorId = controller.id
        let original = min(max(Int(controller.backlight.rounded()), 1), 100)
        let pulsed = Self.pulsedBacklightValue(from: original)
        let adbAddress = controller.profile.adb.normalizedAddress
        let adbStandbyOnline = controller.adbHealth.online
        let queue = serialQueue(for: monitorId)

        pulsingMonitorIds.insert(monitorId)
        onStateChange?()

        let finishPulse: @MainActor () -> Void = { [weak self, weak controller] in
            self?.pulsingMonitorIds.remove(monitorId)
            if let controller, !controller.isDraggingBacklight {
                if Int(controller.backlight.rounded()) != original {
                    controller.setBacklight(original)
                } else {
                    controller.backlight = Double(original)
                }
            }
            onStateChange?()
        }

        switch primary {
        case .bluetooth:
            // BleManager 本身在主线程按每个 monitorId 的 FIFO 队列串行发送请求
            bleManager.send(monitorId: monitorId, command: .backlight(pulsed)) { [weak bleManager] reply in
                MainActor.assumeIsolated {
                    if reply?.ok == true {
                        DispatchQueue.main.asyncAfter(deadline: .now() + Self.holdDuration) {
                            MainActor.assumeIsolated {
                                guard let bleManager else {
                                    if let address = adbAddress {
                                        queue.async {
                                            if Adb.connect(address: address) {
                                                Self.restoreBacklightViaAdb(original, address: address)
                                            }
                                            Task { @MainActor in finishPulse() }
                                        }
                                    } else {
                                        finishPulse()
                                    }
                                    return
                                }
                                bleManager.send(monitorId: monitorId, command: .backlight(original)) { restoreReply in
                                    MainActor.assumeIsolated {
                                        if restoreReply?.ok == true {
                                            finishPulse()
                                        } else {
                                            // 重试一次 BLE，若仍未成功且配置了 ADB 则通过串行队列兜底恢复
                                            bleManager.send(monitorId: monitorId, command: .backlight(original)) { retryReply in
                                                MainActor.assumeIsolated {
                                                    if retryReply?.ok != true, let address = adbAddress {
                                                        queue.async {
                                                            if Adb.connect(address: address) {
                                                                Self.restoreBacklightViaAdb(original, address: address)
                                                            }
                                                            Task { @MainActor in finishPulse() }
                                                        }
                                                    } else {
                                                        finishPulse()
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } else if adbStandbyOnline, let address = adbAddress {
                        Self.runAdbPulseOnQueue(
                            queue: queue,
                            address: address,
                            pulsed: pulsed,
                            original: original,
                            finish: finishPulse
                        )
                    } else {
                        finishPulse()
                    }
                }
            }

        case .adb:
            guard let address = adbAddress else {
                finishPulse()
                return false
            }
            Self.runAdbPulseOnQueue(
                queue: queue,
                address: address,
                pulsed: pulsed,
                original: original,
                finish: finishPulse
            )
        }
        return true
    }

    private static func runAdbPulseOnQueue(
        queue: DispatchQueue,
        address: String,
        pulsed: Int,
        original: Int,
        finish: @escaping @MainActor () -> Void
    ) {
        queue.async {
            if Adb.connect(address: address) {
                Mtk.setBacklight(pulsed, address: address)
                Mtk.refreshPQ(address: address)
                Thread.sleep(forTimeInterval: Self.holdDuration)
                Self.restoreBacklightViaAdb(original, address: address)
            }
            Task { @MainActor in
                finish()
            }
        }
    }

    private nonisolated static func restoreBacklightViaAdb(_ original: Int, address: String) {
        if Mtk.setBacklight(original, address: address) == nil {
            _ = Adb.connect(address: address)
            _ = Mtk.setBacklight(original, address: address)
        }
        Mtk.refreshPQ(address: address)
        _ = Adb.shell("settings put global picture_backlight \(original)", address: address)
        _ = Adb.shell("settings put global xiaomi_picture_backlight \(original)", address: address)
    }
}
