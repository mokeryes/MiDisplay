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
}

@MainActor
private final class InputSwitchHUDModel: ObservableObject {
    @Published var symbolName: String = "display"
    @Published var title: String = ""
    @Published var subtitle: String?
    @Published var isOnline: Bool = true
}

private struct InputSwitchHUDView: View {
    @ObservedObject var model: InputSwitchHUDModel
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let shadowInset: CGFloat = 16

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        FloatingHudSurface(cornerRadius: nil) {
            HStack(spacing: 12) {
                ZStack {
                    Circle()
                        .fill(model.isOnline ? p.inkCapsuleFill : p.tile)
                        .frame(width: 36, height: 36)
                    Image(systemName: model.symbolName)
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(model.isOnline ? p.inkCapsuleText : p.titanium)
                }

                VStack(alignment: .leading, spacing: 2) {
                    Text(model.title)
                        .font(.system(size: 14, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                    if let subtitle = model.subtitle, !subtitle.isEmpty {
                        Text(subtitle)
                            .font(.system(size: 12, weight: .medium).monospacedDigit())
                            .foregroundStyle(p.titanium)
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

    private let model = InputSwitchHUDModel()
    private var panel: InputSwitchHUDPanel?
    private var hostingView: NSHostingView<InputSwitchHUDView>?
    private var hideWorkItem: DispatchWorkItem?
    private var fadeGeneration: Int = 0

    func show(
        symbolName: String,
        title: String,
        subtitle: String? = nil,
        isOnline: Bool = true,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.symbolName = symbolName
        model.title = title
        model.subtitle = subtitle
        model.isOnline = isOnline

        let panel = ensurePanel()
        let inset = InputSwitchHUDView.shadowInset
        hostingView?.layoutSubtreeIfNeeded()
        let fitting = hostingView?.fittingSize ?? NSSize(width: 256 + inset * 2, height: 58 + inset * 2)
        let size = NSSize(
            width: max(224 + inset * 2, ceil(fitting.width)),
            height: max(56 + inset * 2, ceil(fitting.height))
        )
        panel.setContentSize(size)
        hostingView?.frame = NSRect(origin: .zero, size: size)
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
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.25, execute: work)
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
        newPanel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let hosting = NSHostingView(rootView: InputSwitchHUDView(model: model))
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        newPanel.contentView = hosting

        panel = newPanel
        hostingView = hosting
        return newPanel
    }

    private func position(_ panel: InputSwitchHUDPanel, size: NSSize, targetDisplayId: CGDirectDisplayID?) {
        let targetScreen: NSScreen? = targetDisplayId.flatMap { id in
            NSScreen.screens.first {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == id
            }
        }
        let mouseScreen = NSScreen.screens.first { NSMouseInRect(NSEvent.mouseLocation, $0.frame, false) }
        guard let screen = targetScreen ?? mouseScreen ?? NSScreen.main ?? NSScreen.screens.first else { return }
        let frame = screen.frame
        let x = round(frame.midX - size.width / 2)
        let y = round(frame.minY + max(110, frame.height * 0.14) - InputSwitchHUDView.shadowInset)
        panel.setFrameOrigin(NSPoint(x: x, y: y))
    }

    private func fadeOut(expectedGeneration: Int) {
        guard let panel, fadeGeneration == expectedGeneration else { return }
        if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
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
