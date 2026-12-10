import SwiftUI
import AppKit

// MARK: - 光学精密音量 / 亮度 HUD（墨黑等宽大字 + 单色进度胶囊 + 就地弹出）

enum HUDMode: Equatable {
    case volume
    case brightness
    case brightnessHoldToOff
}

@MainActor
private final class VolumeHUDModel: ObservableObject {
    @Published var mode: HUDMode = .volume
    @Published var monitorName: String = "Redmi G Pro 27U"
    @Published var value: Int = 0
    @Published var maxValue: Int = 100
    @Published var isMuted: Bool = false
    @Published var holdRemainingSeconds: Int = 3
    @Published var holdProgress: CGFloat = 1.0
}

private final class HUDPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }
}

private struct VolumeHUDView: View {
    @ObservedObject var model: VolumeHUDModel
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency

    private var progress: CGFloat {
        if model.mode == .brightnessHoldToOff {
            return min(max(model.holdProgress, 0), 1)
        }
        guard model.maxValue > 0 else { return 0 }
        return min(max(CGFloat(model.value) / CGFloat(model.maxValue), 0), 1)
    }

    private var symbolName: String {
        switch model.mode {
        case .volume:
            if model.isMuted || model.value <= 0 { return "speaker.slash.fill" }
            if progress < 0.34 { return "speaker.wave.1.fill" }
            if progress < 0.67 { return "speaker.wave.2.fill" }
            return "speaker.wave.3.fill"
        case .brightness:
            if progress < 0.40 { return "sun.min.fill" }
            return "sun.max.fill"
        case .brightnessHoldToOff:
            return "moon.fill"
        }
    }

    private var isDimmed: Bool {
        model.mode == .volume && model.isMuted
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        VStack(spacing: 0) {
            HStack(spacing: 5) {
                Image(systemName: "display")
                    .font(.system(size: 10, weight: .semibold))
                Text(model.monitorName)
                    .font(.system(size: 11.5, weight: .medium))
                    .lineLimit(1)
                    .truncationMode(.tail)
            }
            .foregroundStyle(p.titanium)
            .padding(.horizontal, 14)
            .padding(.top, 16)

            Spacer(minLength: 6)

            if model.mode == .brightnessHoldToOff {
                Image(systemName: symbolName)
                    .font(.system(size: 36, weight: .regular))
                    .foregroundStyle(p.ink)
                    .frame(height: 42)

                VStack(spacing: 3) {
                    Text("继续按住以熄屏")
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                        .minimumScaleFactor(0.85)
                    Text("\(model.holdRemainingSeconds)s")
                        .font(.system(size: 20, weight: .semibold).monospacedDigit())
                        .foregroundStyle(p.titanium)
                }
                .padding(.horizontal, 12)
                .padding(.top, 4)
            } else {
                Image(systemName: symbolName)
                    .font(.system(size: 46, weight: .regular))
                    .foregroundStyle(isDimmed ? p.titanium2 : p.ink)
                    .frame(height: 54)

                HStack(alignment: .firstTextBaseline, spacing: 2) {
                    Text(model.mode == .volume && model.isMuted ? "静音" : "\(model.value)")
                        .font(.system(size: 22, weight: .semibold).monospacedDigit())
                        .foregroundStyle(isDimmed ? p.titanium : p.ink)
                    if model.mode == .brightness {
                        Text("%")
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(p.titanium)
                    }
                }
                .padding(.top, 4)
            }

            Spacer(minLength: 10)

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(p.tile)
                    .frame(width: 144, height: 6)
                Capsule()
                    .fill(isDimmed ? p.titanium2.opacity(0.45) : p.ink)
                    .frame(width: progress > 0 ? max(6, 144 * progress) : 0, height: 6)
                    .animation(reduceMotion ? nil : .easeOut(duration: 0.08), value: progress)
            }
            .padding(.bottom, 20)
        }
        .frame(width: 186, height: 186)
        .background {
            RoundedRectangle(cornerRadius: 26, style: .continuous)
                .fill(reduceTransparency ? p.airBase : p.surface)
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

@MainActor
final class VolumeHUDController {
    static let shared = VolumeHUDController()

    private let model = VolumeHUDModel()
    private var panel: HUDPanel?
    private var hideWorkItem: DispatchWorkItem?
    private var fadeGeneration: Int = 0

    func show(
        monitorName: String = "Redmi G Pro 27U",
        volume: Int,
        maxVolume: Int,
        isMuted: Bool,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .volume
        model.monitorName = monitorName
        model.value = volume
        model.maxValue = max(maxVolume, 1)
        model.isMuted = isMuted
        present(targetDisplayId: targetDisplayId)
    }

    func showBrightness(
        monitorName: String = "Redmi G Pro 27U",
        brightness: Int,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .brightness
        model.monitorName = monitorName
        model.value = min(max(brightness, 1), 100)
        model.maxValue = 100
        model.isMuted = false
        present(targetDisplayId: targetDisplayId)
    }

    func showHoldToScreenOff(
        monitorName: String = "Redmi G Pro 27U",
        remainingSeconds: Int,
        progress: CGFloat,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .brightnessHoldToOff
        model.monitorName = monitorName
        model.holdRemainingSeconds = max(1, remainingSeconds)
        model.holdProgress = min(max(progress, 0), 1)
        model.isMuted = false
        present(targetDisplayId: targetDisplayId, autoHide: false)
    }

    func hideImmediately() {
        fadeGeneration &+= 1
        hideWorkItem?.cancel()
        hideWorkItem = nil
        panel?.orderOut(nil)
    }

    private func present(targetDisplayId: CGDirectDisplayID?, autoHide: Bool = true) {
        let panel = ensurePanel()
        position(panel, targetDisplayId: targetDisplayId)

        fadeGeneration &+= 1
        hideWorkItem?.cancel()
        hideWorkItem = nil

        NSAnimationContext.beginGrouping()
        NSAnimationContext.current.duration = 0
        panel.animator().alphaValue = 1
        NSAnimationContext.endGrouping()
        panel.alphaValue = 1
        panel.orderFrontRegardless()

        guard autoHide else { return }

        let currentGen = fadeGeneration
        let item = DispatchWorkItem { [weak self] in
            self?.fadeOut(expectedGeneration: currentGen)
        }
        hideWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.15, execute: item)
    }

    private func ensurePanel() -> HUDPanel {
        if let panel { return panel }

        let size = NSSize(width: 186, height: 186)
        let newPanel = HUDPanel(
            contentRect: NSRect(origin: .zero, size: size),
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

        let blur = NSVisualEffectView(frame: NSRect(origin: .zero, size: size))
        blur.material = .hudWindow
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.wantsLayer = true
        blur.layer?.cornerRadius = 26
        blur.layer?.cornerCurve = .continuous
        blur.layer?.masksToBounds = true

        let hosting = NSHostingView(rootView: VolumeHUDView(model: model))
        hosting.translatesAutoresizingMaskIntoConstraints = false
        blur.addSubview(hosting)
        NSLayoutConstraint.activate([
            hosting.leadingAnchor.constraint(equalTo: blur.leadingAnchor),
            hosting.trailingAnchor.constraint(equalTo: blur.trailingAnchor),
            hosting.topAnchor.constraint(equalTo: blur.topAnchor),
            hosting.bottomAnchor.constraint(equalTo: blur.bottomAnchor),
        ])

        newPanel.contentView = blur
        newPanel.invalidateShadow()
        panel = newPanel
        return newPanel
    }

    private func position(_ panel: HUDPanel, targetDisplayId: CGDirectDisplayID?) {
        let targetScreen: NSScreen? = targetDisplayId.flatMap { id in
            NSScreen.screens.first {
                ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == id
            }
        }
        let mouseScreen = NSScreen.screens.first { NSMouseInRect(NSEvent.mouseLocation, $0.frame, false) }
        guard let screen = targetScreen ?? mouseScreen ?? NSScreen.main ?? NSScreen.screens.first else { return }
        let frame = screen.frame
        let size = panel.frame.size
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

// MARK: - 屏幕识别浮标（点击设置中的「识别」时在对应物理屏幕居中闪烁 1.3s）

@MainActor
final class DisplayIdentifyOverlayController {
    static let shared = DisplayIdentifyOverlayController()
    private var panel: HUDPanel?
    private var hideWorkItem: DispatchWorkItem?

    func flash(displayId: CGDirectDisplayID, title: String, subtitle: String) {
        guard let screen = NSScreen.screens.first(where: {
            ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayId
        }) else { return }

        hideWorkItem?.cancel()
        panel?.orderOut(nil)

        let size = NSSize(width: 332, height: 118)
        let overlay = HUDPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        overlay.isFloatingPanel = true
        overlay.level = .statusBar
        overlay.backgroundColor = .clear
        overlay.isOpaque = false
        overlay.hasShadow = true
        overlay.ignoresMouseEvents = true
        overlay.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let blur = NSVisualEffectView(frame: NSRect(origin: .zero, size: size))
        blur.material = .hudWindow
        blur.blendingMode = .behindWindow
        blur.state = .active
        blur.wantsLayer = true
        blur.layer?.cornerRadius = 26
        blur.layer?.cornerCurve = .continuous
        blur.layer?.masksToBounds = true

        let content = DisplayIdentifyView(title: title, subtitle: subtitle, size: size)
        let hosting = NSHostingView(rootView: content)
        hosting.frame = NSRect(origin: .zero, size: size)
        blur.addSubview(hosting)
        overlay.contentView = blur

        let frame = screen.frame
        overlay.setFrameOrigin(NSPoint(
            x: round(frame.midX - size.width / 2),
            y: round(frame.midY - size.height / 2)
        ))
        overlay.alphaValue = 1
        overlay.orderFrontRegardless()
        panel = overlay

        let work = DispatchWorkItem { [weak self, weak overlay] in
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.25
                overlay?.animator().alphaValue = 0
            }, completionHandler: {
                Task { @MainActor in
                    overlay?.orderOut(nil)
                    if self?.panel === overlay {
                        self?.panel = nil
                    }
                }
            })
        }
        hideWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.3, execute: work)
    }
}

private struct DisplayIdentifyView: View {
    let title: String
    let subtitle: String
    let size: NSSize
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        VStack(spacing: 6) {
            HStack(spacing: 8) {
                Image(systemName: "display")
                    .font(.system(size: 19, weight: .semibold))
                    .foregroundStyle(p.ink)
                Text(title)
                    .font(.system(size: 20, weight: .bold))
                    .foregroundStyle(p.ink)
                    .lineLimit(1)
            }
            Text(subtitle)
                .font(.system(size: 13, weight: .medium).monospacedDigit())
                .foregroundStyle(p.titanium)
        }
        .padding(.horizontal, 20)
        .frame(width: size.width, height: size.height)
        .background(p.surface)
        .overlay {
            RoundedRectangle(cornerRadius: 26, style: .continuous)
                .strokeBorder(
                    LinearGradient(colors: [p.rimTop, p.rimBottom], startPoint: .top, endPoint: .bottom),
                    lineWidth: 1
                )
        }
    }
}
