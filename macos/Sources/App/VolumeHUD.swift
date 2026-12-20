import SwiftUI
import AppKit

// MARK: - 光学精密音量 / 亮度 HUD（Level 2 悬浮 Liquid Glass 胶囊 + 墨黑等宽大字 + 单色进度条）

enum HUDMode: Equatable {
    case volume
    case brightness
    case brightnessHoldToOff
}

@MainActor
private final class VolumeHUDModel: ObservableObject {
    @Published var mode: HUDMode = .volume
    @Published var monitorName: String = "Redmi G Pro 27U"
    @Published var headerIconName: String = "display"
    @Published var showPercentSuffix: Bool = false
    @Published var value: Int = 0
    @Published var maxValue: Int = 100
    @Published var isMuted: Bool = false
    @Published var holdRemainingSeconds: Int = 3
    @Published var holdProgress: CGFloat = 1.0
    @Published var themePalette: UIThemePaletteBridge? = nil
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

    static let capsuleSize = NSSize(width: 288, height: 68)
    static let shadowInset: CGFloat = 18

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
        if let tp = model.themePalette {
            themedBody(tp)
        } else {
            legacyBody
        }
    }

    private var legacyBody: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        return FloatingHudSurface(cornerRadius: nil) {
            HStack(spacing: 14) {
                ZStack {
                    Circle()
                        .fill(p.tile.opacity(0.65))
                        .frame(width: 40, height: 40)
                    Image(systemName: symbolName)
                        .font(.system(size: 17, weight: .semibold))
                        .foregroundStyle(isDimmed ? p.titanium2 : p.ink)
                }

                VStack(alignment: .leading, spacing: 7) {
                    if model.mode == .brightnessHoldToOff {
                        Text("继续按住以熄屏")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                    } else {
                        HStack(spacing: 5) {
                            Image(systemName: model.headerIconName)
                                .font(.system(size: 10.5, weight: .semibold))
                            Text(model.monitorName)
                                .font(.system(size: 12, weight: .medium))
                                .lineLimit(1)
                                .truncationMode(.tail)
                        }
                        .foregroundStyle(p.titanium)
                    }

                    GeometryReader { geo in
                        let barWidth = max(1, geo.size.width)
                        ZStack(alignment: .leading) {
                            Capsule()
                                .fill(p.ink.opacity(colorScheme == .dark ? 0.16 : 0.10))
                                .frame(height: 5)
                            Capsule()
                                .fill(isDimmed ? p.titanium2.opacity(0.45) : p.ink)
                                .frame(width: progress > 0 ? max(5, barWidth * progress) : 0, height: 5)
                                .animation(reduceMotion ? nil : .easeOut(duration: 0.08), value: progress)
                        }
                        .frame(maxHeight: .infinity, alignment: .center)
                    }
                    .frame(height: 8)
                }
                .frame(maxWidth: .infinity, alignment: .leading)

                trailingMetric(p)
            }
            .padding(.horizontal, 14)
            .frame(width: Self.capsuleSize.width, height: Self.capsuleSize.height)
        }
        .padding(Self.shadowInset)
    }

    /// Read-only theme-token HUD body (Audio-09):
    /// - Respects macOS 26+ Liquid Glass native floating material when enabled;
    /// - Uses Hybrid Neumorphism opaque surface with restrained lit rim + soft shadow;
    /// - Preserves strictly flat Base-11 progress bar and zero interactive callbacks.
    private func themedBody(_ tp: UIThemePaletteBridge) -> some View {
        let slots = tp.slots(for: .audio09)
        let barHeight: CGFloat = tp.isHighContrast ? 8 : 6
        let shouldReduceMotion = reduceMotion || tp.reduceMotion
        let material = slots.material ?? tp.materialFloating
        let renderCtx = UIThemeRenderContext(
            snapshot: tp.snapshot,
            suppressShadows: tp.suppressShadows,
            reduceMotion: shouldReduceMotion
        )
        let customFill: Color? = {
            if tp.isHybridNeumorphism {
                return tp.surface
            }
            if tp.reduceTransparency || tp.isHighContrast || tp.isEmergencyFallback {
                return tp.surface
            }
            return nil
        }()

        return HStack(spacing: 14) {
            ZStack {
                Circle()
                    .fill(tp.tile)
                    .frame(width: 40, height: 40)
                Image(systemName: symbolName)
                    .font(.system(size: 17, weight: .semibold))
                    .foregroundStyle(isDimmed ? tp.muted : tp.ink)
            }

            VStack(alignment: .leading, spacing: 7) {
                if model.mode == .brightnessHoldToOff {
                    Text("继续按住以熄屏")
                        .font(tp.snapshot.common.typeBody.swiftUIFont(sizeOverride: 13, weightOverride: .semibold))
                        .foregroundStyle(tp.ink)
                        .lineLimit(1)
                } else {
                    HStack(spacing: 5) {
                        Image(systemName: model.headerIconName)
                            .font(.system(size: 10.5, weight: .semibold))
                        Text(model.monitorName)
                            .font(tp.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .medium))
                            .lineLimit(1)
                            .truncationMode(.tail)
                    }
                    .foregroundStyle(tp.secondary)
                }

                // Strictly flat Base-11 linear progress bar (zero shadows, zero slider thumb)
                GeometryReader { geo in
                    let barWidth = max(1, geo.size.width)
                    ZStack(alignment: .leading) {
                        Capsule()
                            .fill(tp.ink.opacity(tp.isDark ? 0.23 : 0.15))
                            .overlay {
                                if tp.isHighContrast {
                                    Capsule().strokeBorder(tp.ink, lineWidth: 1)
                                }
                            }
                            .frame(height: barHeight)
                        Capsule()
                            .fill(isDimmed ? tp.muted : tp.ink)
                            .frame(width: progress > 0 ? min(barWidth, max(barHeight, barWidth * progress)) : 0, height: barHeight)
                            .animation(shouldReduceMotion ? nil : .easeOut(duration: 0.08), value: progress)
                    }
                    .frame(maxHeight: .infinity, alignment: .center)
                }
                .frame(height: 8)
            }
            .frame(maxWidth: .infinity, alignment: .leading)

            themedTrailingMetric(tp)
        }
        .padding(.horizontal, 14)
        .frame(width: Self.capsuleSize.width, height: Self.capsuleSize.height)
        .uiThemeFloatingSurface(
            shape: Capsule(),
            material: material,
            isProminent: false,
            isPressed: false,
            isHovering: false,
            isInteractive: false,
            customFill: customFill
        )
        .environment(\.uiTheme, renderCtx)
        .padding(Self.shadowInset)
    }

    @ViewBuilder
    private func themedTrailingMetric(_ tp: UIThemePaletteBridge) -> some View {
        if model.mode == .brightnessHoldToOff {
            HStack(alignment: .firstTextBaseline, spacing: 2) {
                Text("\(model.holdRemainingSeconds)")
                    .font(tp.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 24, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(tp.ink)
                Text("s")
                    .font(tp.captionFont)
                    .foregroundStyle(tp.secondary)
            }
            .frame(minWidth: 42, alignment: .trailing)
        } else if model.mode == .volume && model.isMuted {
            Text("静音")
                .font(tp.snapshot.common.typeBody.swiftUIFont(sizeOverride: 14, weightOverride: .semibold))
                .foregroundStyle(tp.secondary)
                .frame(minWidth: 42, alignment: .trailing)
        } else {
            HStack(alignment: .firstTextBaseline, spacing: 1.5) {
                Text("\(model.value)")
                    .font(tp.snapshot.common.typeNumber.swiftUIFont(sizeOverride: 24, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(tp.ink)
                if model.mode == .brightness || model.showPercentSuffix {
                    Text("%")
                        .font(tp.captionFont)
                        .foregroundStyle(tp.secondary)
                }
            }
            .frame(minWidth: 46, alignment: .trailing)
        }
    }

    @ViewBuilder
    private func trailingMetric(_ p: DS.Palette) -> some View {
        if model.mode == .brightnessHoldToOff {
            HStack(alignment: .firstTextBaseline, spacing: 2) {
                Text("\(model.holdRemainingSeconds)")
                    .font(.system(size: 24, weight: .semibold).monospacedDigit())
                    .tracking(-0.5)
                    .foregroundStyle(p.ink)
                Text("s")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundStyle(p.titanium)
            }
            .frame(minWidth: 42, alignment: .trailing)
        } else if model.mode == .volume && model.isMuted {
            Text("静音")
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(p.titanium)
                .frame(minWidth: 42, alignment: .trailing)
        } else {
            HStack(alignment: .firstTextBaseline, spacing: 1.5) {
                Text("\(model.value)")
                    .font(.system(size: 24, weight: .semibold).monospacedDigit())
                    .tracking(-0.5)
                    .foregroundStyle(p.ink)
                if model.mode == .brightness || model.showPercentSuffix {
                    Text("%")
                        .font(.system(size: 12, weight: .medium))
                        .foregroundStyle(p.titanium)
                }
            }
            .frame(minWidth: 46, alignment: .trailing)
        }
    }
}

@MainActor
final class VolumeHUDController {
    static let shared = VolumeHUDController()

    /// Read-only theme palette hook injected by `UITransitionAdapter` when P4c batches are active.
    /// Strictly visual: nil restores legacy HUD styling 1:1 and never adds unmute or topology callbacks.
    var themePalette: UIThemePaletteBridge? = nil {
        didSet {
            if model.themePalette != themePalette {
                model.themePalette = themePalette
            }
            syncPanelAppearance()
        }
    }

    private let model = VolumeHUDModel()
    private var panel: HUDPanel?
    private var hideWorkItem: DispatchWorkItem?
    private var fadeGeneration: Int = 0

    private func syncPanelAppearance() {
        guard let panel else { return }
        if let palette = themePalette {
            let targetName: NSAppearance.Name = palette.isDark ? .darkAqua : .aqua
            if panel.appearance?.name != targetName {
                panel.appearance = NSAppearance(named: targetName)
            }
        } else if panel.appearance != nil {
            panel.appearance = nil
        }
    }

    func show(
        monitorName: String = "Redmi G Pro 27U",
        volume: Int,
        maxVolume: Int,
        isMuted: Bool,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .volume
        model.monitorName = monitorName
        model.headerIconName = "display"
        model.showPercentSuffix = false
        model.value = volume
        model.maxValue = max(maxVolume, 1)
        model.isMuted = isMuted
        present(targetDisplayId: targetDisplayId)
    }

    func showAudioMixer(
        title: String,
        volume: Int,
        isMuted: Bool,
        headerIconName: String = "speaker.wave.2",
        autoHideDelay: TimeInterval = 1.15,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .volume
        model.monitorName = title
        model.headerIconName = headerIconName
        model.showPercentSuffix = true
        model.value = max(0, min(100, volume))
        model.maxValue = 100
        model.isMuted = isMuted
        present(targetDisplayId: targetDisplayId, autoHide: true, autoHideDelay: autoHideDelay)
    }

    func showBrightness(
        monitorName: String = "Redmi G Pro 27U",
        brightness: Int,
        targetDisplayId: CGDirectDisplayID? = nil
    ) {
        model.mode = .brightness
        model.monitorName = monitorName
        model.headerIconName = "display"
        model.showPercentSuffix = true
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

    private func present(
        targetDisplayId: CGDirectDisplayID?,
        autoHide: Bool = true,
        autoHideDelay: TimeInterval = 1.15
    ) {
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
        DispatchQueue.main.asyncAfter(deadline: .now() + autoHideDelay, execute: item)
    }

    private func ensurePanel() -> HUDPanel {
        if let panel { return panel }

        let inset = VolumeHUDView.shadowInset
        let size = NSSize(
            width: VolumeHUDView.capsuleSize.width + inset * 2,
            height: VolumeHUDView.capsuleSize.height + inset * 2
        )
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
        newPanel.hasShadow = false
        newPanel.ignoresMouseEvents = true
        newPanel.hidesOnDeactivate = false
        newPanel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let hosting = NSHostingView(rootView: VolumeHUDView(model: model))
        hosting.frame = NSRect(origin: .zero, size: size)
        newPanel.contentView = hosting
        panel = newPanel
        syncPanelAppearance()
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
        let y = round(frame.minY + max(110, frame.height * 0.14) - VolumeHUDView.shadowInset)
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
private final class DisplayIdentifyThemeModel: ObservableObject {
    @Published var themePalette: UIThemePaletteBridge? = nil
}

@MainActor
final class DisplayIdentifyOverlayController {
    static let shared = DisplayIdentifyOverlayController()

    private let themeModel = DisplayIdentifyThemeModel()

    /// Read-only theme palette injected by `UITransitionAdapter` for live theme sync.
    var themePalette: UIThemePaletteBridge? = nil {
        didSet {
            if themeModel.themePalette != themePalette {
                themeModel.themePalette = themePalette
            }
            syncPanelAppearance()
        }
    }

    private var panel: HUDPanel?
    private var hideWorkItem: DispatchWorkItem?

    private func syncPanelAppearance() {
        guard let panel else { return }
        if let palette = themePalette {
            let targetName: NSAppearance.Name = palette.isDark ? .darkAqua : .aqua
            if panel.appearance?.name != targetName {
                panel.appearance = NSAppearance(named: targetName)
            }
        } else if panel.appearance != nil {
            panel.appearance = nil
        }
    }

    func flash(displayId: CGDirectDisplayID, title: String, subtitle: String) {
        guard let screen = NSScreen.screens.first(where: {
            ($0.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value == displayId
        }) else { return }

        hideWorkItem?.cancel()
        panel?.orderOut(nil)
        panel?.contentView = nil

        let cardSize = NSSize(width: 336, height: 112)
        let inset = DisplayIdentifyView.shadowInset
        let panelSize = NSSize(width: cardSize.width + inset * 2, height: cardSize.height + inset * 2)
        let overlay = HUDPanel(
            contentRect: NSRect(origin: .zero, size: panelSize),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        overlay.isFloatingPanel = true
        overlay.level = .statusBar
        overlay.backgroundColor = .clear
        overlay.isOpaque = false
        overlay.hasShadow = false
        overlay.ignoresMouseEvents = true
        overlay.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]
        if let palette = themePalette {
            overlay.appearance = NSAppearance(named: palette.isDark ? .darkAqua : .aqua)
        }

        let content = DisplayIdentifyView(
            title: title,
            subtitle: subtitle,
            size: cardSize,
            themeModel: themeModel
        )
        let hosting = NSHostingView(rootView: content)
        hosting.frame = NSRect(origin: .zero, size: panelSize)
        overlay.contentView = hosting

        let frame = screen.frame
        overlay.setFrameOrigin(NSPoint(
            x: round(frame.midX - panelSize.width / 2),
            y: round(frame.midY - panelSize.height / 2)
        ))
        overlay.alphaValue = 1
        overlay.orderFrontRegardless()
        panel = overlay

        let work = DispatchWorkItem { [weak self, weak overlay] in
            if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
                overlay?.orderOut(nil)
                overlay?.contentView = nil
                if self?.panel === overlay {
                    self?.panel = nil
                }
                return
            }
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.25
                overlay?.animator().alphaValue = 0
            }, completionHandler: {
                Task { @MainActor in
                    overlay?.orderOut(nil)
                    overlay?.contentView = nil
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
    @ObservedObject var themeModel: DisplayIdentifyThemeModel
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    static let shadowInset: CGFloat = 18

    var body: some View {
        if let tp = themeModel.themePalette {
            themedBody(tp)
        } else {
            legacyBody
        }
    }

    private var legacyBody: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let outerInset: CGFloat = 16
        return FloatingHudSurface(cornerRadius: DS.cardRadius) {
            HStack(spacing: 14) {
                AirIconWell(
                    systemImage: "display",
                    size: 46,
                    iconSize: 20,
                    weight: .semibold,
                    radius: DS.concentricRadius(outer: DS.cardRadius, inset: outerInset)
                )

                VStack(alignment: .leading, spacing: 5) {
                    Text(title)
                        .font(.system(size: 19, weight: .semibold))
                        .foregroundStyle(p.ink)
                        .lineLimit(1)
                        .minimumScaleFactor(0.78)
                    Text(subtitle)
                        .font(.system(size: 13, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(outerInset)
            .frame(width: size.width, height: size.height)
        }
        .padding(Self.shadowInset)
    }

    private func themedBody(_ tp: UIThemePaletteBridge) -> some View {
        let slots = tp.slots(for: .layout03)
        let cardRadius = CGFloat(slots.radius ?? Double(tp.radiusCard))
        let outerInset = tp.spaceCard
        let innerRadius = max(8, tp.concentricRadius(outer: cardRadius, inset: outerInset))
        let material = slots.material ?? tp.materialFloating
        let renderCtx = UIThemeRenderContext(
            snapshot: tp.snapshot,
            suppressShadows: tp.suppressShadows,
            reduceMotion: tp.reduceMotion
        )
        let customFill: Color? = (tp.isHybridNeumorphism || tp.reduceTransparency || tp.isHighContrast || tp.isEmergencyFallback)
            ? tp.surface
            : nil

        return HStack(spacing: 14) {
            ZStack {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .fill(tp.tile)
                    .overlay {
                        RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                            .strokeBorder(tp.effectiveContourColor, lineWidth: tp.effectiveContourWidth)
                    }
                    .frame(width: 46, height: 46)
                Image(systemName: "display")
                    .font(.system(size: 20, weight: .semibold))
                    .foregroundStyle(slots.text?.swiftUIColor ?? tp.ink)
            }

            VStack(alignment: .leading, spacing: 5) {
                Text(title)
                    .font(tp.snapshot.common.typeTitle.swiftUIFont(sizeOverride: 19, weightOverride: .semibold))
                    .foregroundStyle(slots.text?.swiftUIColor ?? tp.ink)
                    .lineLimit(1)
                    .minimumScaleFactor(0.78)
                Text(subtitle)
                    .font(tp.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 13, weightOverride: .medium, forceTabular: true))
                    .foregroundStyle(slots.detail?.swiftUIColor ?? tp.secondary)
                    .lineLimit(1)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .padding(outerInset)
        .frame(width: size.width, height: size.height)
        .uiThemeFloatingSurface(
            shape: RoundedRectangle(cornerRadius: cardRadius, style: .continuous),
            material: material,
            isProminent: false,
            isPressed: false,
            isHovering: false,
            isInteractive: false,
            customFill: customFill
        )
        .environment(\.uiTheme, renderCtx)
        .padding(Self.shadowInset)
    }
}
