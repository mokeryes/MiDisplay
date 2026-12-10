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

// MARK: - 基于 Carbon RegisterEventHotKey 的免辅助功能权限全局热键管理器

@MainActor
final class GlobalHotkeyManager {
    private static let hotKeySignature: OSType = 0x4D53_484B // 'MSHK'

    var onTrigger: ((InputSource) -> Void)?

    private var eventHandlerRef: EventHandlerRef?
    private var registeredRefs: [UInt32: EventHotKeyRef] = [:]
    private var idToSource: [UInt32: InputSource] = [:]
    private var currentBindings: [InputSource: HotkeyBinding] = [:]
    private(set) var isSuspended = false

    init() {
        installHandlerIfNeeded()
    }

    deinit {
        for (_, ref) in registeredRefs {
            UnregisterEventHotKey(ref)
        }
        registeredRefs.removeAll()
        if let handler = eventHandlerRef {
            RemoveEventHandler(handler)
            eventHandlerRef = nil
        }
    }

    func apply(bindings: [InputSource: HotkeyBinding]) {
        currentBindings = bindings.filter { $0.value.isValid }
        guard !isSuspended else { return }
        rebuildCarbonRegistrations()
    }

    /// 录制新快捷键期间临时挂起并注销全局热键，避免录制已有组合键时被 Carbon 吞掉或自我触发
    func suspend() {
        guard !isSuspended else { return }
        isSuspended = true
        unregisterAll()
    }

    func resume() {
        guard isSuspended else { return }
        isSuspended = false
        rebuildCarbonRegistrations()
    }

    private func installHandlerIfNeeded() {
        guard eventHandlerRef == nil else { return }
        var eventSpec = EventTypeSpec(
            eventClass: OSType(kEventClassKeyboard),
            eventKind: UInt32(kEventHotKeyPressed)
        )
        let selfPtr = Unmanaged.passUnretained(self).toOpaque()
        let callback: EventHandlerUPP = { _, eventRef, userData -> OSStatus in
            guard let eventRef, let userData else {
                return OSStatus(eventNotHandledErr)
            }
            var hotKeyID = EventHotKeyID()
            let status = GetEventParameter(
                eventRef,
                EventParamName(kEventParamDirectObject),
                EventParamType(typeEventHotKeyID),
                nil,
                MemoryLayout<EventHotKeyID>.size,
                nil,
                &hotKeyID
            )
            guard status == noErr else { return status }
            guard hotKeyID.signature == GlobalHotkeyManager.hotKeySignature else {
                return OSStatus(eventNotHandledErr)
            }
            let manager = Unmanaged<GlobalHotkeyManager>.fromOpaque(userData).takeUnretainedValue()
            let id = hotKeyID.id
            MainActor.assumeIsolated {
                manager.dispatchHotKey(id: id)
            }
            return noErr
        }
        InstallEventHandler(
            GetApplicationEventTarget(),
            callback,
            1,
            &eventSpec,
            selfPtr,
            &eventHandlerRef
        )
    }

    private func dispatchHotKey(id: UInt32) {
        guard !isSuspended, let source = idToSource[id] else { return }
        onTrigger?(source)
    }

    private func rebuildCarbonRegistrations() {
        installHandlerIfNeeded()
        unregisterAll()

        for source in InputSource.allCases {
            guard let binding = currentBindings[source], binding.isValid else { continue }
            let hotKeyID = EventHotKeyID(signature: Self.hotKeySignature, id: source.carbonHotKeyId)
            var ref: EventHotKeyRef?
            let status = RegisterEventHotKey(
                binding.keyCode,
                binding.carbonModifiers,
                hotKeyID,
                GetApplicationEventTarget(),
                0,
                &ref
            )
            if status == noErr, let ref {
                registeredRefs[source.carbonHotKeyId] = ref
                idToSource[source.carbonHotKeyId] = source
            }
        }
    }

    private func unregisterAll() {
        for (_, ref) in registeredRefs {
            UnregisterEventHotKey(ref)
        }
        registeredRefs.removeAll()
        idToSource.removeAll()
    }
}

// MARK: - 全局切源轻量浮动提示（与 VolumeHUD 同源 Air 毛玻璃 + 单色墨黑视觉体系）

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
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        HStack(spacing: 12) {
            ZStack {
                Circle()
                    .fill(model.isOnline ? p.inkCapsuleFill : p.tile)
                    .frame(width: 34, height: 34)
                Image(systemName: model.symbolName)
                    .font(.system(size: 14.5, weight: .semibold))
                    .foregroundStyle(model.isOnline ? p.inkCapsuleText : p.titanium)
            }

            VStack(alignment: .leading, spacing: 2) {
                Text(model.title)
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
                if let subtitle = model.subtitle, !subtitle.isEmpty {
                    Text(subtitle)
                        .font(.system(size: 11.5, weight: .medium))
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }
            }
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .frame(minWidth: 224)
        .fixedSize()
        .background {
            Capsule()
                .fill(reduceTransparency ? p.airBase : p.surface)
        }
        .overlay {
            Capsule()
                .strokeBorder(
                    LinearGradient(colors: [p.rimTop, p.rimBottom], startPoint: .top, endPoint: .bottom),
                    lineWidth: 1
                )
        }
        .overlay {
            Capsule()
                .strokeBorder(p.hairline, lineWidth: 0.5)
        }
    }
}

@MainActor
final class InputSwitchHUD {
    static let shared = InputSwitchHUD()

    private let model = InputSwitchHUDModel()
    private var panel: InputSwitchHUDPanel?
    private var hostingView: NSHostingView<InputSwitchHUDView>?
    private var blurView: NSVisualEffectView?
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
        hostingView?.layoutSubtreeIfNeeded()
        let fitting = hostingView?.fittingSize ?? NSSize(width: 256, height: 58)
        let size = NSSize(width: max(224, ceil(fitting.width)), height: max(56, ceil(fitting.height)))
        panel.setContentSize(size)
        blurView?.frame = NSRect(origin: .zero, size: size)
        blurView?.layer?.cornerRadius = size.height / 2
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

        let initialSize = NSSize(width: 256, height: 58)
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
        newPanel.hasShadow = true
        newPanel.ignoresMouseEvents = true
        newPanel.hidesOnDeactivate = false
        newPanel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let blur = NSVisualEffectView(frame: NSRect(origin: .zero, size: initialSize))
        blur.material = .hudWindow
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.wantsLayer = true
        blur.layer?.cornerRadius = initialSize.height / 2
        blur.layer?.cornerCurve = .continuous
        blur.layer?.masksToBounds = true

        let hosting = NSHostingView(rootView: InputSwitchHUDView(model: model))
        hosting.frame = NSRect(origin: .zero, size: initialSize)
        blur.addSubview(hosting)

        newPanel.contentView = blur
        panel = newPanel
        blurView = blur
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
        let y = round(frame.minY + max(110, frame.height * 0.14))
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
