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
            isBuiltin = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(id))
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
        let isBuiltin = displayId.map { DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin($0)) } ?? false
        let isMain = displayId.map { DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsMain($0)) } ?? false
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
    let externalModeLabel: String?
    let externalModeIsHardware: Bool
    let isAirPlay: Bool
    let isBuiltin: Bool
    let isPortrait: Bool
    let rotationDegrees: Int

    init(
        displayId: CGDirectDisplayID?,
        title: String,
        subtitle: String,
        boundMonitorName: String?,
        autoMatchedMonitorName: String? = nil,
        externalModeLabel: String? = nil,
        externalModeIsHardware: Bool = false,
        isAirPlay: Bool = false,
        isBuiltin: Bool,
        isPortrait: Bool = false,
        rotationDegrees: Int = 0
    ) {
        self.displayId = displayId
        self.title = title
        self.subtitle = subtitle
        self.boundMonitorName = boundMonitorName
        self.autoMatchedMonitorName = autoMatchedMonitorName
        self.externalModeLabel = externalModeLabel
        self.externalModeIsHardware = externalModeIsHardware
        self.isAirPlay = isAirPlay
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
private final class DisplayIdentifierThemeModel: ObservableObject {
    @Published var themePalette: UIThemePaletteBridge? = nil
}

@MainActor
final class DisplayIdentifierOverlay {
    static let shared = DisplayIdentifierOverlay()

    static let holdDuration: TimeInterval = 2.6
    private static let fadeDuration: TimeInterval = 0.28
    private static let cardSize = NSSize(width: 416, height: 152)

    private let themeModel = DisplayIdentifierThemeModel()

    /// 当新版 UI 启用时由 `UITransitionAdapter` 注入当前主题快照；支持热切换时实时刷新所有可见识别卡。
    /// 经典模式下保持 `nil`（100% 经典外观）。
    var activeThemePalette: UIThemePaletteBridge? = nil {
        didSet {
            if themeModel.themePalette != activeThemePalette {
                themeModel.themePalette = activeThemePalette
            }
            syncActivePanelsAppearance()
        }
    }

    private var activePanels: [ScreenIdentifierPanel] = []
    private var dismissWorkItem: DispatchWorkItem?
    private var generation: Int = 0

    private func syncActivePanelsAppearance() {
        for panel in activePanels {
            if let palette = activeThemePalette {
                let targetName: NSAppearance.Name = palette.isDark ? .darkAqua : .aqua
                if panel.appearance?.name != targetName {
                    panel.appearance = NSAppearance(named: targetName)
                }
            } else if panel.appearance != nil {
                panel.appearance = nil
            }
        }
    }

    /// 在当前所有活跃的 `NSScreen.screens` 正中央同时弹出无边框置顶穿透点击的识别卡片（持续 2.6 秒自动淡出）
    func showAllScreens(
        systemDisplays: [SystemDisplayInfo],
        controllers: [MonitorController],
        externalControllers: [ExternalDisplayController] = [],
        themePalette: UIThemePaletteBridge? = nil
    ) {
        let screens = NSScreen.screens
        guard !screens.isEmpty else { return }
        presentScreens(
            screens,
            systemDisplays: systemDisplays,
            controllers: controllers,
            externalControllers: externalControllers,
            themePalette: themePalette ?? activeThemePalette
        )
    }

    /// 仅在指定 `displayId` 对应的物理屏幕中央弹出单屏识别卡片（点击穿透、不抢焦点、自动淡出）。
    func showSingleScreen(
        displayId: CGDirectDisplayID,
        systemDisplays: [SystemDisplayInfo],
        controllers: [MonitorController],
        externalControllers: [ExternalDisplayController] = [],
        themePalette: UIThemePaletteBridge? = nil
    ) {
        let matchedScreens = NSScreen.screens.filter { screen in
            let id = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value
            return id == displayId
        }
        guard !matchedScreens.isEmpty else { return }
        presentScreens(
            matchedScreens,
            systemDisplays: systemDisplays,
            controllers: controllers,
            externalControllers: externalControllers,
            themePalette: themePalette ?? activeThemePalette
        )
    }

    private func presentScreens(
        _ screens: [NSScreen],
        systemDisplays: [SystemDisplayInfo],
        controllers: [MonitorController],
        externalControllers: [ExternalDisplayController],
        themePalette: UIThemePaletteBridge?
    ) {

        generation &+= 1
        let currentGeneration = generation
        dismissWorkItem?.cancel()
        dismissAllImmediately()

        let identityEntries = controllers.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.id,
                displayName: $0.profile.displayName,
                linkedDisplayId: $0.profile.linkedDisplayId,
                isOnline: $0.online,
                linkedDisplayUUID: $0.profile.linkedDisplayUUID
            )
        }
        let identityMapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: systemDisplays,
            monitors: identityEntries
        )
        // 仅依据真实映射标注"已绑定"：陈旧 linkedDisplayId / 普通外接屏不会被误标为某台显示器
        var boundByDisplayId: [CGDirectDisplayID: String] = [:]
        for controller in controllers {
            if let displayId = identityMapping.displayIdByMonitorId[controller.id] {
                boundByDisplayId[displayId] = controller.profile.displayName
            }
        }

        for screen in screens {
            let displayId = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.uint32Value
            let matchedInfo = displayId.flatMap { id in systemDisplays.first(where: { $0.id == id }) }
            let isBuiltin: Bool
            if let info = matchedInfo {
                isBuiltin = info.isBuiltin
            } else if let id = displayId {
                isBuiltin = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(id))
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

            let isAirPlay = matchedInfo?.isAirPlay == true
            let externalMode: (label: String?, isHardware: Bool) = {
                guard boundName == nil, autoMatchedName == nil, !isBuiltin else {
                    return (nil, false)
                }
                if let id = displayId,
                   let ext = externalControllers.first(where: { $0.displayId == id }) {
                    switch ext.backendKind {
                    case .ddc:
                        if ext.capabilities.isBlindWriteBrightness {
                            return ("DDC 盲写模式", true)
                        }
                        return ("DDC/CI 硬件控制", true)
                    case .softwareGamma:
                        return ("软件调光模式", false)
                    case .smart:
                        return ("智能显示器", true)
                    }
                }
                if isAirPlay {
                    return ("无线扩展显示屏", false)
                }
                return (nil, false)
            }()

            let descriptor = ScreenOverlayDescriptor(
                displayId: displayId,
                title: title,
                subtitle: subtitle,
                boundMonitorName: boundName,
                autoMatchedMonitorName: autoMatchedName,
                externalModeLabel: externalMode.label,
                externalModeIsHardware: externalMode.isHardware,
                isAirPlay: isAirPlay,
                isBuiltin: isBuiltin,
                isPortrait: isPortrait,
                rotationDegrees: rotationDegrees
            )
            let panel = makePanel(for: screen, descriptor: descriptor, themePalette: themePalette)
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

    private func makePanel(
        for screen: NSScreen,
        descriptor: ScreenOverlayDescriptor,
        themePalette: UIThemePaletteBridge?
    ) -> ScreenIdentifierPanel {
        let cardSize = Self.cardSize
        let inset = DisplayIdentifierCardView.shadowInset
        let panelSize = NSSize(width: cardSize.width + inset * 2, height: cardSize.height + inset * 2)
        let panel = ScreenIdentifierPanel(
            contentRect: NSRect(origin: .zero, size: panelSize),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isFloatingPanel = true
        panel.level = .floating
        panel.backgroundColor = .clear
        panel.isOpaque = false
        panel.hasShadow = false
        panel.ignoresMouseEvents = true
        panel.hidesOnDeactivate = false
        panel.collectionBehavior = [.canJoinAllSpaces, .stationary, .ignoresCycle, .fullScreenAuxiliary]

        let effectivePalette = themePalette ?? activeThemePalette
        if let effectivePalette {
            let targetName: NSAppearance.Name = effectivePalette.isDark ? .darkAqua : .aqua
            panel.appearance = NSAppearance(named: targetName)
        }
        let hosting = NSHostingView(
            rootView: DisplayIdentifierDynamicCardView(
                descriptor: descriptor,
                size: cardSize,
                themeModel: themeModel,
                fallbackThemePalette: themePalette
            )
        )
        hosting.frame = NSRect(origin: .zero, size: panelSize)
        panel.contentView = hosting

        let frame = screen.frame
        panel.setFrameOrigin(
            NSPoint(
                x: round(frame.midX - panelSize.width / 2),
                y: round(frame.midY - panelSize.height / 2)
            )
        )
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
            panel.contentView = nil
        }
        activePanels.removeAll()
    }
}

private struct DisplayIdentifierDynamicCardView: View {
    let descriptor: ScreenOverlayDescriptor
    let size: NSSize
    @ObservedObject var themeModel: DisplayIdentifierThemeModel
    let fallbackThemePalette: UIThemePaletteBridge?

    var body: some View {
        if let palette = themeModel.themePalette ?? fallbackThemePalette {
            let renderCtx = UIThemeRenderContext(
                snapshot: palette.snapshot,
                suppressShadows: palette.suppressShadows,
                reduceMotion: palette.reduceMotion
            )
            ThemedDisplayIdentifierCardView(descriptor: descriptor, size: size)
                .environment(\.uiTheme, renderCtx)
        } else {
            DisplayIdentifierCardView(descriptor: descriptor, size: size)
        }
    }
}

private struct DisplayIdentifierCardView: View {
    let descriptor: ScreenOverlayDescriptor
    let size: NSSize

    static let shadowInset: CGFloat = 18

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    /// 若标题形如 `#1 Redmi G Pro 27U`，拆出大号序号 `1` 与纯名称 `Redmi G Pro 27U`。
    private var parsedHeading: (number: String?, name: String) {
        let trimmed = descriptor.title.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.hasPrefix("#") else { return (nil, trimmed) }
        let afterHash = trimmed.dropFirst()
        let digits = afterHash.prefix(while: { $0.isNumber })
        guard !digits.isEmpty else { return (nil, trimmed) }
        let remainder = afterHash.dropFirst(digits.count).trimmingCharacters(in: .whitespaces)
        return (String(digits), remainder.isEmpty ? trimmed : remainder)
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let outerInset: CGFloat = 16
        let innerRadius = DS.concentricRadius(outer: DS.heroCardRadius, inset: outerInset)
        let heading = parsedHeading

        FloatingHudSurface(cornerRadius: DS.heroCardRadius) {
            HStack(spacing: 16) {
                ZStack {
                    RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                        .fill(p.tile.opacity(0.65))
                        .frame(width: 60, height: 60)

                    if let number = heading.number {
                        Text(number)
                            .font(.system(size: 34, weight: .semibold).monospacedDigit())
                            .tracking(-1.0)
                            .foregroundStyle(p.ink)
                    } else {
                        MonitorOrientationIcon(
                            isBuiltin: descriptor.isBuiltin,
                            isPortrait: descriptor.isPortrait,
                            rotationDegrees: descriptor.rotationDegrees,
                            isActive: true,
                            size: 24
                        )
                        .foregroundStyle(p.ink)
                    }
                }

                VStack(alignment: .leading, spacing: 6) {
                    HStack(spacing: 8) {
                        if heading.number != nil {
                            MonitorOrientationIcon(
                                isBuiltin: descriptor.isBuiltin,
                                isPortrait: descriptor.isPortrait,
                                rotationDegrees: descriptor.rotationDegrees,
                                isActive: true,
                                size: 17
                            )
                            .foregroundStyle(p.titanium)
                        }

                        Text(heading.name)
                            .font(.system(size: 20, weight: .semibold))
                            .foregroundStyle(p.ink)
                            .lineLimit(1)
                            .minimumScaleFactor(0.75)
                    }

                    Text(descriptor.subtitle)
                        .font(.system(size: 13, weight: .medium).monospacedDigit())
                        .foregroundStyle(p.titanium)
                        .lineLimit(1)

                    statusBadge(p)
                        .padding(.top, 2)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(outerInset)
            .frame(width: size.width, height: size.height)
        }
        .padding(Self.shadowInset)
    }

    @ViewBuilder
    private func statusBadge(_ p: DS.Palette) -> some View {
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
            .padding(.horizontal, 11)
            .padding(.vertical, 4.5)
            .background {
                Capsule().fill(p.jadeWash)
            }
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
            .padding(.horizontal, 11)
            .padding(.vertical, 4.5)
            .background {
                Capsule().fill(p.tile.opacity(0.75))
            }
        } else if let modeLabel = descriptor.externalModeLabel {
            HStack(spacing: 6) {
                Image(systemName: descriptor.isAirPlay ? "airplayvideo" : (descriptor.externalModeIsHardware ? "slider.horizontal.3" : "sun.min"))
                    .font(.system(size: 11, weight: .semibold))
                Text(modeLabel)
                    .font(.system(size: 12, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(descriptor.externalModeIsHardware ? p.jadeText : p.titanium)
            .padding(.horizontal, 11)
            .padding(.vertical, 4.5)
            .background {
                Capsule().fill(descriptor.externalModeIsHardware ? p.jadeWash : p.tile.opacity(0.75))
            }
        }
    }
}

/// P2 主题化屏幕识别浮层卡片（Layout-03）：仅在新版 UI 启用时渲染，消费 `@Environment(\.uiTheme)`
/// 与 `.layout03` 部件部位，零硬编码色彩/圆角/字体，支持 Liquid Glass 与 Hybrid Neumorphism。
private struct ThemedDisplayIdentifierCardView: View {
    let descriptor: ScreenOverlayDescriptor
    let size: NSSize

    @Environment(\.uiTheme) private var theme

    private var parsedHeading: (number: String?, name: String) {
        let trimmed = descriptor.title.trimmingCharacters(in: .whitespacesAndNewlines)
        guard trimmed.hasPrefix("#") else { return (nil, trimmed) }
        let afterHash = trimmed.dropFirst()
        let digits = afterHash.prefix(while: { $0.isNumber })
        guard !digits.isEmpty else { return (nil, trimmed) }
        let remainder = afterHash.dropFirst(digits.count).trimmingCharacters(in: .whitespaces)
        return (String(digits), remainder.isEmpty ? trimmed : remainder)
    }

    var body: some View {
        let p = theme.palette
        let slots = p.slots(for: .layout03)
        let cardRadius = CGFloat(slots.radius ?? Double(p.radiusHero))
        let outerInset = p.spaceCard
        let innerRadius = max(8, p.concentricRadius(outer: cardRadius, inset: outerInset))
        let titleColor = slots.text?.swiftUIColor ?? p.ink
        let detailColor = slots.detail?.swiftUIColor ?? p.secondary
        let badgeFill = slots.fill?.swiftUIColor
        let material = slots.material ?? p.materialFloating
        let heading = parsedHeading

        HStack(spacing: p.spaceCard) {
            ZStack {
                RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                    .fill(p.tile.opacity(p.reduceTransparency ? 1.0 : 0.78))
                    .overlay {
                        RoundedRectangle(cornerRadius: innerRadius, style: .continuous)
                            .strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }
                    .frame(width: 60, height: 60)

                if let number = heading.number {
                    Text(number)
                        .font(p.snapshot.common.typeNumber.swiftUIFont(
                            sizeOverride: 32,
                            weightOverride: .semibold,
                            forceTabular: true
                        ))
                        .foregroundStyle(titleColor)
                } else {
                    MonitorOrientationIcon(
                        isBuiltin: descriptor.isBuiltin,
                        isPortrait: descriptor.isPortrait,
                        rotationDegrees: descriptor.rotationDegrees,
                        isActive: true,
                        size: 24
                    )
                    .foregroundStyle(titleColor)
                }
            }

            VStack(alignment: .leading, spacing: p.spaceInline) {
                HStack(spacing: p.spaceInline) {
                    if heading.number != nil {
                        MonitorOrientationIcon(
                            isBuiltin: descriptor.isBuiltin,
                            isPortrait: descriptor.isPortrait,
                            rotationDegrees: descriptor.rotationDegrees,
                            isActive: true,
                            size: 17
                        )
                        .foregroundStyle(detailColor)
                    }

                    Text(heading.name)
                        .font(p.snapshot.common.typeTitle.swiftUIFont(sizeOverride: 20, weightOverride: .semibold))
                        .foregroundStyle(titleColor)
                        .lineLimit(1)
                        .minimumScaleFactor(0.75)
                }

                Text(descriptor.subtitle)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(
                        sizeOverride: 13,
                        weightOverride: .medium,
                        forceTabular: true
                    ))
                    .foregroundStyle(detailColor)
                    .lineLimit(1)

                themedStatusBadge(palette: p)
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
            customFill: badgeFill
        )
        .padding(DisplayIdentifierCardView.shadowInset)
    }

    @ViewBuilder
    private func themedStatusBadge(palette p: UIThemePaletteBridge) -> some View {
        if let boundName = descriptor.boundMonitorName {
            HStack(spacing: 6) {
                Image(systemName: "checkmark.circle.fill")
                    .font(.system(size: 11.5, weight: .semibold))
                Text("已绑定：\(boundName)")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                    .lineLimit(1)
                    .truncationMode(.middle)
            }
            .foregroundStyle(p.positiveText)
            .padding(.horizontal, 10)
            .padding(.vertical, 4)
            .background { Capsule().fill(p.positiveWash) }
        } else if let autoName = descriptor.autoMatchedMonitorName {
            HStack(spacing: 6) {
                Image(systemName: "sparkles")
                    .font(.system(size: 11, weight: .semibold))
                Text("自动匹配：\(autoName)")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .medium))
                    .lineLimit(1)
                    .truncationMode(.middle)
            }
            .foregroundStyle(p.ink)
            .padding(.horizontal, 10)
            .padding(.vertical, 4)
            .background { Capsule().fill(p.tile) }
            .overlay { Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth) }
        } else if let modeLabel = descriptor.externalModeLabel {
            HStack(spacing: 6) {
                Image(systemName: descriptor.isAirPlay ? "airplayvideo" : (descriptor.externalModeIsHardware ? "slider.horizontal.3" : "sun.min"))
                    .font(.system(size: 11, weight: .semibold))
                Text(modeLabel)
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(descriptor.externalModeIsHardware ? p.positiveText : p.secondary)
            .padding(.horizontal, 10)
            .padding(.vertical, 4)
            .background { Capsule().fill(descriptor.externalModeIsHardware ? p.positiveWash : p.tile) }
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
            label: "com.midisplay.app.backlight-pulse.\(monitorId.uuidString)",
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
