import AppKit
import Carbon.HIToolbox
import SwiftUI

extension HotkeyBinding {
    static func carbonModifiers(from flags: NSEvent.ModifierFlags) -> UInt32 {
        let relevant = flags.intersection(.deviceIndependentFlagsMask)
        var mask: UInt32 = 0
        if relevant.contains(.control) { mask |= Self.controlMask }
        if relevant.contains(.option) { mask |= Self.optionMask }
        if relevant.contains(.shift) { mask |= Self.shiftMask }
        if relevant.contains(.command) { mask |= Self.commandMask }
        return mask
    }
}

// MARK: - 全局切源热键已停用（仅保留空实现以兼容历史引用，不再注册任何 Carbon HotKey）

@MainActor
final class GlobalHotkeyManager {
    var onTrigger: ((InputSource) -> Void)?
    var onRegistrationStatusesChanged: (([InputSource: InputHotkeyRegistrationStatus]) -> Void)?

    private(set) var isSuspended = false

    var registrationStatuses: [InputSource: InputHotkeyRegistrationStatus] {
        [:]
    }

    init() {}

    func apply(bindings _: [InputSource: HotkeyBinding]) {
        onRegistrationStatusesChanged?([:])
    }

    func suspend() {
        isSuspended = true
    }

    func resume() {
        isSuspended = false
    }
}

// MARK: - 全局切源轻量浮动提示（Level 2 悬浮 Liquid Glass 胶囊 + 单色墨黑视觉体系）

private final class InputSwitchHUDPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        frameRect
    }
}

@MainActor
private final class InputSwitchHUDModel: ObservableObject {
    enum IconMode: Equatable {
        case sfSymbol(String)
        case kvmBidirectionalArrow
    }

    @Published var iconMode: IconMode = .sfSymbol("display")
    @Published var title: String = ""
    @Published var subtitle: String?
    @Published var isOnline: Bool = true
    @Published var isWarning: Bool = false
}

/// 纯单色矢量 `↔` 双向跨屏箭头（零 Emoji，严格遵循 DESIGN.md Smoked Obsidian Liquid Glass 规范）
private struct KvmBidirectionalArrowGlyph: View {
    var body: some View {
        Canvas { ctx, size in
            let midY = size.height * 0.5
            let leftX: CGFloat = 2.0
            let rightX = size.width - 2.0
            let wing: CGFloat = 3.2

            var path = Path()
            path.move(to: CGPoint(x: leftX, y: midY))
            path.addLine(to: CGPoint(x: rightX, y: midY))
            // 左箭头翼
            path.move(to: CGPoint(x: leftX + wing, y: midY - wing))
            path.addLine(to: CGPoint(x: leftX, y: midY))
            path.addLine(to: CGPoint(x: leftX + wing, y: midY + wing))
            // 右箭头翼
            path.move(to: CGPoint(x: rightX - wing, y: midY - wing))
            path.addLine(to: CGPoint(x: rightX, y: midY))
            path.addLine(to: CGPoint(x: rightX - wing, y: midY + wing))

            ctx.stroke(
                path,
                with: .foreground,
                style: StrokeStyle(lineWidth: 1.7, lineCap: .round, lineJoin: .round)
            )
        }
        .frame(width: 16, height: 14)
    }
}

private struct InputSwitchHUDView: View {
    @ObservedObject var model: InputSwitchHUDModel
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let shadowInset: CGFloat = 16

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let badgeFill: Color = {
            if model.isWarning {
                return p.emberWash
            }
            return model.isOnline ? p.inkCapsuleFill : p.tile
        }()
        let badgeIconColor: Color = {
            if model.isWarning {
                return p.ember
            }
            return model.isOnline ? p.inkCapsuleText : p.titanium
        }()

        FloatingHudSurface(cornerRadius: nil) {
            HStack(spacing: 12) {
                ZStack {
                    Circle()
                        .fill(badgeFill)
                        .frame(width: 36, height: 36)
                    switch model.iconMode {
                    case .sfSymbol(let symbolName):
                        Image(systemName: symbolName)
                            .font(.system(size: 14.5, weight: .semibold))
                            .foregroundStyle(badgeIconColor)
                    case .kvmBidirectionalArrow:
                        KvmBidirectionalArrowGlyph()
                            .foregroundStyle(badgeIconColor)
                    }
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(model.title)
                        .font(.system(size: 14, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                    if let subtitle = model.subtitle, !subtitle.isEmpty {
                        Text(subtitle)
                            .font(.system(size: 12, weight: .medium).monospacedDigit())
                            .foregroundStyle(model.isWarning ? p.emberText : p.titanium)
                            .lineLimit(1)
                    }
                }
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 11)
            .frame(minWidth: 224, alignment: .leading)
            .fixedSize()
        }
        .padding(Self.shadowInset)
    }
}

@MainActor
final class InputSwitchHUD {
    static let shared = InputSwitchHUD()

    /// 供外部 UI 宿主（Phase 1 GPUI `DisplaySession` 或 Phase 2 JSON-RPC 事件总线）接管输入切换/跨屏横幅通知。
    var onPresentExternalNotice: ((_ kind: Int, _ title: String, _ detail: String, _ page: Int) -> Void)?
    /// 纯无头引擎模式下禁止自行创建 `InputSwitchHUDPanel`，仅在注入 `onPresentExternalNotice` 时转发至已连 GUI。
    var isHeadlessEngineMode: Bool = false

    private struct ContentSignature: Equatable {
        let iconMode: InputSwitchHUDModel.IconMode
        let title: String
        let subtitle: String?
        let isOnline: Bool
        let isWarning: Bool
    }

    private let model = InputSwitchHUDModel()
    private var panel: InputSwitchHUDPanel?
    private var hostingView: NSHostingView<InputSwitchHUDView>?
    private var hideWorkItem: DispatchWorkItem?
    private var fadeGeneration: Int = 0

    private var cachedScreens: [(displayId: CGDirectDisplayID, frame: NSRect)] = []
    private var cachedPrimaryScreenFrame: NSRect?
    private var hasLoadedScreenCache = false
    private var cachedReduceMotion: Bool?
    private var lastContentSignature: ContentSignature?
    private var cachedFittingSize: NSSize?
    private var screenParametersObserver: NSObjectProtocol?
    private var accessibilityObserver: NSObjectProtocol?

    private init() {
        screenParametersObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshScreenCache()
            }
        }
        accessibilityObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshAccessibilityCache()
            }
        }
    }

    deinit {
        if let obs = screenParametersObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        if let obs = accessibilityObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
    }

    func show(
        symbolName: String,
        title: String,
        subtitle: String? = nil,
        isOnline: Bool = true,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        present(
            iconMode: .sfSymbol(symbolName),
            title: title,
            subtitle: subtitle,
            isOnline: isOnline,
            isWarning: false,
            duration: 1.25,
            targetDisplayId: targetDisplayId
        )
    }

    /// 双端统一 Liquid Glass 跨屏状态悬浮胶囊（方案 N2：单色矢量 `↔`、零 Emoji、零蓝、`1.5s` 自动淡出、原地刷新不堆叠）
    func showKvmCrossingStatus(
        title: String,
        subtitle: String? = nil,
        active: Bool,
        isWarning: Bool = false,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        present(
            iconMode: .kvmBidirectionalArrow,
            title: title,
            subtitle: subtitle,
            isOnline: active,
            isWarning: isWarning,
            duration: 1.5,
            targetDisplayId: targetDisplayId
        )
    }

    private func present(
        iconMode: InputSwitchHUDModel.IconMode,
        title: String,
        subtitle: String?,
        isOnline: Bool,
        isWarning: Bool,
        duration: TimeInterval,
        targetDisplayId: CGDirectDisplayID?
    ) {
        if let onPresentExternalNotice {
            if case .kvmBidirectionalArrow = iconMode {
                onPresentExternalNotice(1, title, subtitle ?? "", 4)
            } else {
                onPresentExternalNotice(2, title, subtitle ?? "", 1)
            }
            return
        }
        guard !isHeadlessEngineMode else { return }
        let normalizedSubtitle = subtitle.flatMap { $0.isEmpty ? nil : $0 }
        let signature = ContentSignature(
            iconMode: iconMode,
            title: title,
            subtitle: normalizedSubtitle,
            isOnline: isOnline,
            isWarning: isWarning
        )
        let contentChanged = (signature != lastContentSignature)
        if contentChanged {
            model.iconMode = iconMode
            model.title = title
            model.subtitle = normalizedSubtitle
            model.isOnline = isOnline
            model.isWarning = isWarning
        }

        let panel = ensurePanel()
        let inset = InputSwitchHUDView.shadowInset
        let size: NSSize
        if !contentChanged, let cachedFittingSize {
            size = cachedFittingSize
        } else {
            hostingView?.layoutSubtreeIfNeeded()
            let fitting = hostingView?.fittingSize ?? NSSize(width: 256 + inset * 2, height: 58 + inset * 2)
            size = NSSize(
                width: max(224 + inset * 2, ceil(fitting.width)),
                height: max(56 + inset * 2, ceil(fitting.height))
            )
            lastContentSignature = signature
            cachedFittingSize = size
        }
        if panel.frame.size != size {
            panel.setContentSize(size)
            hostingView?.frame = NSRect(origin: .zero, size: size)
        }
        position(panel, size: size, targetDisplayId: targetDisplayId)

        fadeGeneration &+= 1
        hideWorkItem?.cancel()

        NSAnimationContext.beginGrouping()
        NSAnimationContext.current.duration = 0
        panel.animator().alphaValue = 1
        NSAnimationContext.endGrouping()
        panel.alphaValue = 1
        panel.orderFrontRegardless()

        let currentGen = fadeGeneration
        let work = DispatchWorkItem { [weak self] in
            self?.fadeOut(expectedGeneration: currentGen)
        }
        hideWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + duration, execute: work)
    }

    private func ensurePanel() -> InputSwitchHUDPanel {
        if let panel { return panel }

        let inset = InputSwitchHUDView.shadowInset
        let initialSize = NSSize(width: 256 + inset * 2, height: 58 + inset * 2)
        let newPanel = InputSwitchHUDPanel(
            contentRect: NSRect(origin: .zero, size: initialSize),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        newPanel.isFloatingPanel = true
        newPanel.level = .statusBar
        newPanel.backgroundColor = .clear
        newPanel.isOpaque = false
        newPanel.hasShadow = false
        newPanel.ignoresMouseEvents = true
        newPanel.hidesOnDeactivate = false
        newPanel.canHide = false
        newPanel.worksWhenModal = true
        newPanel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let hosting = NSHostingView(rootView: InputSwitchHUDView(model: model))
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        hosting.wantsLayer = true
        hosting.layer?.isOpaque = false
        hosting.layer?.backgroundColor = NSColor.clear.cgColor
        newPanel.contentView = hosting

        panel = newPanel
        hostingView = hosting
        return newPanel
    }

    private func refreshScreenCache() {
        let screens = NSScreen.screens
        cachedScreens = screens.map { screen in
            let id = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value ?? 0
            return (displayId: id, frame: screen.frame)
        }
        cachedPrimaryScreenFrame = cachedScreens.first(where: { $0.frame.origin == .zero })?.frame
            ?? cachedScreens.first?.frame
        hasLoadedScreenCache = true
    }

    private func refreshAccessibilityCache() {
        cachedReduceMotion = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    }

    private func reduceMotionEnabled() -> Bool {
        if let cachedReduceMotion {
            return cachedReduceMotion
        }
        let value = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
        cachedReduceMotion = value
        return value
    }

    private func position(_ panel: InputSwitchHUDPanel, size: NSSize, targetDisplayId: CGDirectDisplayID?) {
        if !hasLoadedScreenCache {
            refreshScreenCache()
        }
        let targetFrame = targetDisplayId.flatMap { id in
            cachedScreens.first(where: { $0.displayId == id })?.frame
        }
        let mouseLocation = NSEvent.mouseLocation
        let mouseFrame = cachedScreens.first(where: { NSMouseInRect(mouseLocation, $0.frame, false) })?.frame
        guard let frame = targetFrame ?? mouseFrame ?? cachedPrimaryScreenFrame ?? cachedScreens.first?.frame else { return }
        let x = round(frame.midX - size.width / 2)
        let y = round(frame.minY + max(110, frame.height * 0.14) - InputSwitchHUDView.shadowInset)
        panel.setFrameOrigin(NSPoint(x: x, y: y))
    }

    private func fadeOut(expectedGeneration: Int) {
        guard let panel, fadeGeneration == expectedGeneration else { return }
        if reduceMotionEnabled() {
            panel.orderOut(nil)
            return
        }
        NSAnimationContext.runAnimationGroup({ context in
            context.duration = 0.25
            panel.animator().alphaValue = 0
        }, completionHandler: { [weak self, weak panel] in
            Task { @MainActor in
                guard let self, self.fadeGeneration == expectedGeneration else { return }
                panel?.orderOut(nil)
            }
        })
    }
}
