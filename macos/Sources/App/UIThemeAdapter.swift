import SwiftUI
import AppKit
import CoreText

// Load only this application's copy. The system font registry stays untouched.
enum UIReadingFont {
    static let descriptor: CTFontDescriptor? = {
        guard let url = Bundle.main.url(forResource: "NotoSansSC", withExtension: "ttf", subdirectory: "Fonts"),
              let descriptors = CTFontManagerCreateFontDescriptorsFromURL(url as CFURL) as? [CTFontDescriptor]
        else { return nil }
        return descriptors.first
    }()

    static func font(size: CGFloat, weight: Font.Weight) -> CTFont? {
        guard let descriptor else { return nil }
        let value: CGFloat = weight == .bold ? 700 : weight == .semibold ? 600 : weight == .medium ? 500 : 400
        // OpenType 'wght' axis.
        let variant = CTFontDescriptorCreateCopyWithVariation(descriptor, NSNumber(value: 0x77676874), value)
        return CTFontCreateWithFontDescriptor(variant, size, nil)
    }
}

// MARK: - Core Range Type Aliases

extension UITheme {
    typealias BaseRangeValue = BaseRangeController.Reading
    typealias RangeEndReason = BaseRangeController.CommitReason
}

// MARK: - Value Bridges (ColorValue & FontSpec)

extension UITheme.ColorValue {
    /// Exact sRGB SwiftUI Color bridge.
    var swiftUIColor: Color {
        Color(.sRGB, red: red, green: green, blue: blue, opacity: alpha)
    }

    /// Exact sRGB AppKit NSColor bridge.
    var nsColor: NSColor {
        NSColor(
            srgbRed: CGFloat(red),
            green: CGFloat(green),
            blue: CGFloat(blue),
            alpha: CGFloat(alpha)
        )
    }
}

extension UITheme.FontSpec {
    var swiftUIWeight: Font.Weight {
        switch weight {
        case ..<450: return .regular
        case 450..<550: return .medium
        case 550..<650: return .semibold
        default: return .bold
        }
    }

    var swiftUIDesign: Font.Design {
        switch family {
        case .system: return .default
        case .serif: return .serif
        case .mono: return .monospaced
        }
    }

    var nsFontWeight: NSFont.Weight {
        switch weight {
        case ..<450: return .regular
        case 450..<550: return .medium
        case 550..<650: return .semibold
        default: return .bold
        }
    }

    /// System font bridge — never hardcodes PingFang SC so macOS handles CJK fallback natively.
    var swiftUIFont: Font {
        swiftUIFont()
    }

    func swiftUIFont(
        sizeOverride: CGFloat? = nil,
        weightOverride: Font.Weight? = nil,
        forceTabular: Bool = false
    ) -> Font {
        if case .system = family,
           let face = UIReadingFont.font(size: sizeOverride ?? CGFloat(size), weight: weightOverride ?? swiftUIWeight) {
            let font = Font(face)
            return (tabular || forceTabular) ? font.monospacedDigit() : font
        }
        let base = Font.system(
            size: sizeOverride ?? CGFloat(size),
            weight: weightOverride ?? swiftUIWeight,
            design: swiftUIDesign
        )
        return (tabular || forceTabular) ? base.monospacedDigit() : base
    }
}

// MARK: - Palette Bridge

struct UIThemePaletteBridge: Equatable {
    let snapshot: UITheme.ThemeSnapshot
    let suppressShadows: Bool

    var isDark: Bool { snapshot.resolvedMode == .dark }
    var isHighContrast: Bool { snapshot.environment.highContrast }
    var reduceTransparency: Bool { snapshot.environment.reduceTransparency }
    var reduceMotion: Bool { snapshot.environment.reduceMotion }
    var supportsGlass: Bool { snapshot.environment.supportsGlass }
    var isHybridNeumorphism: Bool { snapshot.themeId == UITheme.BuiltinThemes.hybridNeumorphismID }
    var isEmergencyFallback: Bool { snapshot.isEmergencyFallback }
    var shadowsEnabled: Bool { !suppressShadows && !isHighContrast && !isEmergencyFallback }
    var neumorphicReliefEnabled: Bool { isHybridNeumorphism && shadowsEnabled && !reduceTransparency }

    var allowsNativeGlass: Bool {
        !reduceTransparency && !isHighContrast && supportsGlass && !isEmergencyFallback
    }

    // 23 Core Color Tokens
    var canvas: Color { snapshot.palette.canvas.swiftUIColor }
    var ice: Color { snapshot.palette.ice.swiftUIColor }
    var silver: Color { snapshot.palette.silver.swiftUIColor }
    var mint: Color { snapshot.palette.mint.swiftUIColor }
    var surface: Color { snapshot.palette.surface.swiftUIColor }
    var tile: Color { snapshot.palette.tile.swiftUIColor }
    var hover: Color { snapshot.palette.hover.swiftUIColor }
    var ink: Color { snapshot.palette.ink.swiftUIColor }
    var secondary: Color { snapshot.palette.secondary.swiftUIColor }
    var muted: Color { snapshot.palette.muted.swiftUIColor }
    var selected: Color { snapshot.palette.selected.swiftUIColor }
    var onSelected: Color { snapshot.palette.onSelected.swiftUIColor }
    var focus: Color { snapshot.palette.focus.swiftUIColor }
    var line: Color { snapshot.palette.line.swiftUIColor }
    var rim: Color { snapshot.palette.rim.swiftUIColor }
    var shadow: Color { snapshot.palette.shadow.swiftUIColor }
    var positive: Color { snapshot.palette.positive.swiftUIColor }
    var warning: Color { snapshot.palette.warning.swiftUIColor }
    var error: Color { snapshot.palette.error.swiftUIColor }
    var positiveText: Color { snapshot.palette.positiveText.swiftUIColor }
    var warningText: Color { snapshot.palette.warningText.swiftUIColor }
    var errorText: Color { snapshot.palette.errorText.swiftUIColor }
    var glassFallback: Color { snapshot.palette.glassFallback.swiftUIColor }

    // Subtle semantic washes (never decorative blue; emerald area stays minimal)
    var positiveWash: Color { positive.opacity(isDark ? 0.18 : 0.11) }
    var warningWash: Color { warning.opacity(isDark ? 0.20 : 0.12) }
    var errorWash: Color { error.opacity(isDark ? 0.18 : 0.11) }

    // Typography
    var titleFont: Font { snapshot.common.typeTitle.swiftUIFont }
    var sectionFont: Font { snapshot.common.typeSection.swiftUIFont }
    var bodyFont: Font { snapshot.common.typeBody.swiftUIFont }
    var captionFont: Font { snapshot.common.typeCaption.swiftUIFont }
    var numberFont: Font { snapshot.common.typeNumber.swiftUIFont }

    // Spacing
    var spaceInline: CGFloat { CGFloat(snapshot.common.spaceInline) }
    var spaceRow: CGFloat { CGFloat(snapshot.common.spaceRow) }
    var spaceCard: CGFloat { CGFloat(snapshot.common.spaceCard) }
    var spacePage: CGFloat { CGFloat(snapshot.common.spacePage) }
    var spaceSection: CGFloat { CGFloat(snapshot.common.spaceSection) }

    // Radii
    var radiusCard: CGFloat { CGFloat(snapshot.common.radiusCard) }
    var radiusHero: CGFloat { CGFloat(snapshot.common.radiusHero) }
    var radiusWell: CGFloat { CGFloat(snapshot.common.radiusWell) }

    func concentricRadius(outer: CGFloat, inset: CGFloat) -> CGFloat {
        CGFloat(snapshot.concentricRadius(outer: Double(outer), inset: Double(inset)))
    }

    // Strokes
    var strokeThin: CGFloat { CGFloat(snapshot.common.strokeThin) }
    var strokeFocus: CGFloat { CGFloat(snapshot.common.strokeFocus) }

    /// Guaranteed crisp contour width when shadows are off, transparency is reduced, or high contrast is enabled.
    var effectiveContourWidth: CGFloat {
        if isHighContrast {
            return max(strokeThin, 1.5)
        }
        if suppressShadows || reduceTransparency || isEmergencyFallback {
            return max(strokeThin, 1.0)
        }
        return strokeThin
    }

    var effectiveContourColor: Color {
        if isHighContrast {
            return ink.opacity(0.65)
        }
        if suppressShadows {
            return ink.opacity(isDark ? 0.28 : 0.22)
        }
        return line
    }

    // Materials
    var materialContent: UITheme.MaterialKind { snapshot.common.materialContent }
    var materialFloating: UITheme.MaterialKind { snapshot.common.materialFloating }
    var materialPrimary: UITheme.MaterialKind { snapshot.common.materialPrimary }

    // Motion
    var feedbackDuration: Double { Double(snapshot.common.motionFeedback) / 1000.0 }
    var transitionDuration: Double { Double(snapshot.common.motionTransition) / 1000.0 }

    var feedbackAnimation: Animation? {
        guard !reduceMotion && snapshot.common.motionFeedback > 0 else { return nil }
        return .easeOut(duration: feedbackDuration)
    }

    var transitionAnimation: Animation? {
        guard !reduceMotion && snapshot.common.motionTransition > 0 else { return nil }
        return .easeInOut(duration: transitionDuration)
    }

    var iconFamily: UITheme.IconFamily { snapshot.common.iconFamily }

    func slots(
        for component: UITheme.ComponentID,
        states: Set<UITheme.ControlState> = []
    ) -> UITheme.ResolvedComponentSlots {
        snapshot.resolvedSlots(for: component, activeStates: states)
    }
}

// MARK: - SwiftUI Environment Context

struct UIThemeRenderContext: Equatable {
    let snapshot: UITheme.ThemeSnapshot
    let suppressShadows: Bool
    let reduceMotion: Bool

    var palette: UIThemePaletteBridge {
        UIThemePaletteBridge(snapshot: snapshot, suppressShadows: suppressShadows)
    }

    static let `default`: UIThemeRenderContext = {
        let snap = UITheme.Resolver.resolve(
            definition: UITheme.BuiltinThemes.liquidGlass,
            appearance: .system,
            environment: UITheme.Environment(),
            sequence: 0
        )
        return UIThemeRenderContext(
            snapshot: snap,
            suppressShadows: false,
            reduceMotion: snap.environment.reduceMotion
        )
    }()
}

private struct UIThemeEnvironmentKey: EnvironmentKey {
    static let defaultValue: UIThemeRenderContext = .default
}

extension EnvironmentValues {
    var uiTheme: UIThemeRenderContext {
        get { self[UIThemeEnvironmentKey.self] }
        set { self[UIThemeEnvironmentKey.self] = newValue }
    }
}

// MARK: - Observable Theme Store (Single Coordinator Owner)

@MainActor
final class UIThemeObservableStore: ObservableObject {
    let coordinator: UITheme.Coordinator
    let isIsolatedPreview: Bool

    @Published private(set) var activeSnapshot: UITheme.ThemeSnapshot
    @Published private(set) var previewSnapshot: UITheme.ThemeSnapshot?
    @Published private(set) var lastDiagnostic: String?
    @Published private(set) var lastDiagnosticCategory: String?
    @Published private(set) var lastDiagnosticPath: String?
    @Published private(set) var isMinimalMonochromeOverride: Bool = false
    @Published var suppressShadowsForComparison: Bool = false

    private var corruptedSampleIndex: Int = 0
    private var minimalMonochromeSequence: UInt64 = 0

    init(
        isIsolatedPreview: Bool = true,
        initialEnvironment: UITheme.Environment? = nil,
        persistHandler: ((UITransition.Record) -> Bool)? = nil
    ) {
        self.isIsolatedPreview = isIsolatedPreview
        let resolvedEnv = initialEnvironment ?? Self.detectDefaultEnvironment()
        let catalog = Self.makeReadOnlyCatalog(
            appVersion: resolvedEnv.appVersion,
            includeWorkingDirectoryFallback: isIsolatedPreview
        )
        let effectivePersist = isIsolatedPreview ? nil : persistHandler
        let coord = UITheme.Coordinator(
            catalog: catalog,
            environment: resolvedEnv,
            initialRecord: nil,
            persistHandler: effectivePersist
        )
        self.coordinator = coord
        self.activeSnapshot = coord.active
        self.previewSnapshot = coord.preview

        coord.onActiveChanged = { [weak self] snapshot in
            guard let self else { return }
            self.activeSnapshot = snapshot
        }
        coord.onPreviewChanged = { [weak self] snapshot in
            guard let self else { return }
            self.previewSnapshot = snapshot
        }
    }

    var effectiveSnapshot: UITheme.ThemeSnapshot {
        if isMinimalMonochromeOverride {
            var env = coordinator.environment
            env.systemMode = effectiveResolvedMode
            return UITheme.BuiltinThemes.minimalMonochromeSnapshot(
                environment: env,
                sequence: max(activeSnapshot.sequence, minimalMonochromeSequence)
            )
        }
        return activeSnapshot
    }

    var effectiveResolvedMode: UITheme.ResolvedMode {
        UITheme.Resolver.effectiveMode(
            for: UITheme.AppearanceMode(transitionAppearance: coordinator.selection.appearance),
            systemMode: coordinator.environment.systemMode
        )
    }

    var renderContext: UIThemeRenderContext {
        let snap = effectiveSnapshot
        return UIThemeRenderContext(
            snapshot: snap,
            suppressShadows: suppressShadowsForComparison,
            reduceMotion: snap.environment.reduceMotion
        )
    }

    var currentThemeSelectionID: String {
        isMinimalMonochromeOverride ? UITheme.BuiltinThemes.minimalMonochromeID : activeSnapshot.themeId
    }

    var currentAppearance: UITheme.AppearanceMode {
        UITheme.AppearanceMode(transitionAppearance: coordinator.selection.appearance)
    }

    func selectTheme(id: String) {
        if id == UITheme.BuiltinThemes.minimalMonochromeID {
            isMinimalMonochromeOverride = true
            minimalMonochromeSequence = max(minimalMonochromeSequence + 1, activeSnapshot.sequence + 1)
            clearDiagnostic()
            objectWillChange.send()
            return
        }
        isMinimalMonochromeOverride = false
        let outcome = coordinator.apply(themeId: id)
        handleApplyOutcome(outcome)
        objectWillChange.send()
    }

    func setAppearance(_ appearance: UITheme.AppearanceMode) {
        let outcome = coordinator.applyAppearance(appearance)
        handleApplyOutcome(outcome)
        if isMinimalMonochromeOverride {
            objectWillChange.send()
        }
    }

    func updateEnvironment(_ mutate: (inout UITheme.Environment) -> Void) {
        var env = coordinator.environment
        mutate(&env)
        coordinator.updateEnvironment(env)
        if isMinimalMonochromeOverride {
            objectWillChange.send()
        }
    }

    /// Feeds an intentionally malformed v1 theme candidate into the real UITheme.Coordinator
    /// to verify that validation rejects it with a full field path while keeping the active snapshot intact.
    func simulateCorruptedCandidate() {
        let bannedBlueProbe = "#" + "0071" + "E3"
        let samples: [(label: String, json: String)] = [
            (
                "禁用饱和蓝校验拦截",
                """
                {
                  "schemaVersion": 1,
                  "id": "corrupted-blue-candidate",
                  "version": "1.0.0",
                  "minAppVersion": "2.8.0",
                  "name": { "zh-CN": "非法蓝候选", "en": "Corrupted Blue" },
                  "base": "liquid-glass",
                  "tokens": {
                    "common": {},
                    "light": { "color.selected": "\(bannedBlueProbe)" },
                    "dark": {}
                  }
                }
                """
            ),
            (
                "越权部位与非法变量引用拦截",
                """
                {
                  "schemaVersion": 1,
                  "id": "corrupted-slot-candidate",
                  "version": "1.0.0",
                  "minAppVersion": "2.8.0",
                  "name": { "zh-CN": "越权部位候选", "en": "Invalid Slot" },
                  "base": "liquid-glass",
                  "tokens": { "common": {}, "light": {}, "dark": {} },
                  "components": {
                    "Base-11": {
                      "slots": { "material": "$material.floating" }
                    }
                  }
                }
                """
            ),
            (
                "未知顶层字段与超前格式版本拦截",
                """
                {
                  "schemaVersion": 99,
                  "id": "future-schema-candidate",
                  "version": "1.0.0",
                  "minAppVersion": "2.8.0",
                  "name": { "zh-CN": "未来版本候选", "en": "Future Schema" },
                  "base": "liquid-glass",
                  "tokens": { "common": {}, "light": {}, "dark": {} }
                }
                """
            )
        ]

        let sample = samples[corruptedSampleIndex % samples.count]
        corruptedSampleIndex += 1
        let data = Data(sample.json.utf8)
        let outcome = coordinator.apply(candidateJSON: data)
        switch outcome {
        case .failed(let error):
            lastDiagnosticCategory = error.category.rawValue
            lastDiagnosticPath = error.path.isEmpty ? "<root>" : error.path
            lastDiagnostic = "\(sample.label) · \(error.description)"
        default:
            lastDiagnostic = "意外结果：损坏候选未被拒绝"
        }
    }

    func clearDiagnostic() {
        lastDiagnostic = nil
        lastDiagnosticCategory = nil
        lastDiagnosticPath = nil
    }

    private func handleApplyOutcome(_ outcome: UITheme.Coordinator.ApplyOutcome) {
        switch outcome {
        case .applied, .unchanged, .deferred:
            clearDiagnostic()
        case .failed(let error):
            lastDiagnosticCategory = error.category.rawValue
            lastDiagnosticPath = error.path.isEmpty ? "<root>" : error.path
            lastDiagnostic = error.description
        case .stale:
            lastDiagnostic = "忽略过期主题请求"
        case .persistenceFailed:
            lastDiagnostic = "主题设置未保存，已回滚至先前快照"
        }
    }

    static func detectDefaultEnvironment() -> UITheme.Environment {
        let isDark: Bool
        if let best = NSApp?.effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) {
            isDark = (best == .darkAqua)
        } else {
            isDark = false
        }
        let ws = NSWorkspace.shared
        return UITheme.Environment(
            systemMode: isDark ? .dark : .light,
            highContrast: ws.accessibilityDisplayShouldIncreaseContrast,
            reduceTransparency: ws.accessibilityDisplayShouldReduceTransparency,
            reduceMotion: ws.accessibilityDisplayShouldReduceMotion,
            supportsGlass: true,
            fontScale: 1.0,
            appVersion: UIP3ThemeRuntime.resolvedAppVersion()
        )
    }

    private static func makeReadOnlyCatalog(
        appVersion: UITheme.SemVer,
        includeWorkingDirectoryFallback: Bool
    ) -> UITheme.Catalog {
        let catalog = UITheme.Catalog.defaultBuiltin()
        var candidateDirs: [URL] = []
        if let bundleThemes = Bundle.main.resourceURL?.appendingPathComponent("themes", isDirectory: true) {
            candidateDirs.append(bundleThemes)
        }
        if includeWorkingDirectoryFallback {
            let cwdThemes = URL(fileURLWithPath: FileManager.default.currentDirectoryPath, isDirectory: true)
                .appendingPathComponent("themes", isDirectory: true)
            candidateDirs.append(cwdThemes)
        }

        for dir in candidateDirs where FileManager.default.fileExists(atPath: dir.path) {
            _ = catalog.loadDirectory(at: dir, appVersion: appVersion)
            break
        }
        return catalog
    }
}

// MARK: - Backdrop & Native Material / Neumorphism Modifiers

struct UIThemeAirBackdrop: View {
    @Environment(\.uiTheme) private var theme
    var showAmbientGlow: Bool = false

    var body: some View {
        let p = theme.palette
        let useMaterial = p.allowsNativeGlass && !p.isHybridNeumorphism && p.materialFloating != .solid
        ZStack {
            if useMaterial {
                Rectangle().fill(.ultraThinMaterial)
            }
            tint(p).opacity(useMaterial ? 0.68 : 1)
        }
        .allowsHitTesting(false)
    }

    private func tint(_ p: UIThemePaletteBridge) -> some View {
        ZStack {
            if p.isHybridNeumorphism || !p.allowsNativeGlass || p.materialFloating == .solid {
                p.canvas
            } else if #available(macOS 15.0, *) {
                MeshGradient(
                    width: 3,
                    height: 3,
                    points: [
                        SIMD2<Float>(0.0, 0.0), SIMD2<Float>(0.5, 0.0), SIMD2<Float>(1.0, 0.0),
                        SIMD2<Float>(0.0, 0.5), SIMD2<Float>(0.55, 0.45), SIMD2<Float>(1.0, 0.5),
                        SIMD2<Float>(0.0, 1.0), SIMD2<Float>(0.5, 1.0), SIMD2<Float>(1.0, 1.0)
                    ],
                    colors: [
                        p.ice, p.ice, p.canvas,
                        p.canvas, p.canvas, p.silver,
                        p.canvas, p.mint, p.mint
                    ]
                )
            } else {
                p.canvas
                RadialGradient(
                    colors: [p.ice.opacity(0.85), .clear],
                    center: .topLeading,
                    startRadius: 10,
                    endRadius: 380
                )
                RadialGradient(
                    colors: [p.silver.opacity(0.75), .clear],
                    center: .topTrailing,
                    startRadius: 10,
                    endRadius: 340
                )
                RadialGradient(
                    colors: [p.mint.opacity(showAmbientGlow ? 0.85 : 0.55), .clear],
                    center: .bottomTrailing,
                    startRadius: 10,
                    endRadius: 360
                )
            }
        }
        .clipped()
    }
}

private extension AnyShape {
    func uiThemeInnerStroke(_ color: Color, lineWidth: CGFloat) -> some View {
        stroke(color, lineWidth: lineWidth * 2).clipShape(self)
    }

    func uiThemeInnerStroke<S: ShapeStyle>(_ style: S, lineWidth: CGFloat) -> some View {
        stroke(style, lineWidth: lineWidth * 2).clipShape(self)
    }
}

struct UIThemeFloatingSurfaceModifier: ViewModifier {
    let shape: AnyShape
    let material: UITheme.MaterialKind
    var isProminent: Bool = false
    var isPressed: Bool = false
    var isHovering: Bool = false
    var isInteractive: Bool = true
    var customFill: Color? = nil

    @Environment(\.uiTheme) private var theme

    @ViewBuilder
    func body(content: Content) -> some View {
        let p = theme.palette
        let effectiveMaterial: UITheme.MaterialKind = {
            if !p.allowsNativeGlass || p.isHybridNeumorphism {
                return .solid
            }
            return material
        }()

        if effectiveMaterial == .glass || effectiveMaterial == .inkGlass {
            if #available(macOS 26.0, *) {
                if effectiveMaterial == .inkGlass || isProminent {
                    content.glassEffect(
                        .regular.tint(p.selected).interactive(isInteractive),
                        in: shape
                    )
                } else {
                    content.glassEffect(
                        .regular.interactive(isInteractive),
                        in: shape
                    )
                }
            } else {
                let fallbackFill: Color = {
                    if let customFill { return customFill }
                    if effectiveMaterial == .inkGlass || isProminent { return p.selected }
                    if isPressed { return p.tile }
                    if isHovering { return p.hover }
                    return p.glassFallback
                }()

                content
                    .background {
                        shape.fill(fallbackFill)
                    }
                    .overlay {
                        shape.uiThemeInnerStroke(
                            p.isHighContrast ? p.effectiveContourColor : p.rim,
                            lineWidth: p.isHighContrast ? p.effectiveContourWidth : max(0.75, p.strokeThin)
                        )
                    }
                    .overlay {
                        shape.uiThemeInnerStroke(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
                    }
                    .shadow(
                        color: p.shadowsEnabled ? p.shadow : .clear,
                        radius: p.shadowsEnabled ? 8 : 0,
                        x: 0,
                        y: p.shadowsEnabled ? 3 : 0
                    )
            }
        } else {
            let solidFill: Color = {
                if let customFill { return customFill }
                if isProminent {
                    return isPressed ? p.selected.opacity(0.84) : p.selected
                }
                if isPressed { return p.tile }
                if isHovering { return p.hover }
                return p.isHybridNeumorphism ? p.canvas : p.surface
            }()

            let showNeumorphicRelief = p.neumorphicReliefEnabled

            content
                .background {
                    shape.fill(solidFill)
                }
                .overlay {
                    if showNeumorphicRelief && !isProminent {
                        if isPressed {
                            // Recessed tactile inset bevel when pressed
                            shape.uiThemeInnerStroke(
                                LinearGradient(
                                    colors: [p.shadow.opacity(0.75), p.rim.opacity(0.80)],
                                    startPoint: .topLeading,
                                    endPoint: .bottomTrailing
                                ),
                                lineWidth: 1.4
                            )
                        } else {
                            // Raised tactile lit top-leading rim
                            shape.uiThemeInnerStroke(
                                LinearGradient(
                                    colors: [p.rim, p.shadow.opacity(0.32)],
                                    startPoint: .topLeading,
                                    endPoint: .bottomTrailing
                                ),
                                lineWidth: 1.1
                            )
                        }
                    }
                }
                .overlay {
                    shape.uiThemeInnerStroke(
                        p.effectiveContourColor,
                        lineWidth: p.effectiveContourWidth
                    )
                }
                .shadow(
                    color: (showNeumorphicRelief && !isPressed) ? p.rim.opacity(p.isDark ? 0.30 : 0.85) : .clear,
                    radius: (showNeumorphicRelief && !isPressed) ? 3.5 : 0,
                    x: (showNeumorphicRelief && !isPressed) ? -2 : 0,
                    y: (showNeumorphicRelief && !isPressed) ? -2 : 0
                )
                .shadow(
                    color: (showNeumorphicRelief && !isPressed) ? p.shadow : (p.shadowsEnabled && !p.isHybridNeumorphism ? p.shadow : .clear),
                    radius: (showNeumorphicRelief && !isPressed) ? 5.5 : (p.shadowsEnabled ? 6 : 0),
                    x: (showNeumorphicRelief && !isPressed) ? 2.5 : 0,
                    y: (showNeumorphicRelief && !isPressed) ? 3 : (p.shadowsEnabled ? 2.5 : 0)
                )
        }
    }
}

// Keep the outline of square icon buttons circular even when macOS draws
// a capsule at exactly equal width and height.
private struct UIThemePillOutline: Shape {
    let lineWidth: CGFloat

    func path(in rect: CGRect) -> Path {
        let bounds = rect.insetBy(dx: lineWidth / 2, dy: lineWidth / 2)
        guard bounds.width > 0, bounds.height > 0 else { return Path() }
        if abs(bounds.width - bounds.height) < 0.5 {
            return Path(ellipseIn: bounds)
        }
        let radius = min(bounds.width, bounds.height) / 2
        return Path(roundedRect: bounds, cornerRadius: radius, style: .circular)
    }
}

struct UIThemeFocusRingModifier: ViewModifier {
    let isFocused: Bool
    var cornerRadius: CGFloat = 10
    var isCapsule: Bool = false

    @Environment(\.uiTheme) private var theme

    func body(content: Content) -> some View {
        let p = theme.palette
        content.overlay {
            if isFocused {
                Group {
                    if isCapsule {
                        UIThemePillOutline(lineWidth: p.strokeFocus)
                            .stroke(p.focus, lineWidth: p.strokeFocus)
                    } else {
                        RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                            .strokeBorder(p.focus, lineWidth: p.strokeFocus)
                    }
                }
                .padding(-3)
                .allowsHitTesting(false)
            }
        }
    }
}

extension View {
    func uiThemeFloatingSurface<S: Shape>(
        shape: S,
        material: UITheme.MaterialKind,
        isProminent: Bool = false,
        isPressed: Bool = false,
        isHovering: Bool = false,
        isInteractive: Bool = true,
        customFill: Color? = nil
    ) -> some View {
        modifier(
            UIThemeFloatingSurfaceModifier(
                shape: AnyShape(shape),
                material: material,
                isProminent: isProminent,
                isPressed: isPressed,
                isHovering: isHovering,
                isInteractive: isInteractive,
                customFill: customFill
            )
        )
    }

    func uiThemeFocusRing(
        isFocused: Bool,
        cornerRadius: CGFloat = 10,
        isCapsule: Bool = false
    ) -> some View {
        modifier(
            UIThemeFocusRingModifier(
                isFocused: isFocused,
                cornerRadius: cornerRadius,
                isCapsule: isCapsule
            )
        )
    }

    @ViewBuilder
    func uiThemeSoftTopScrollEdge() -> some View {
        if #available(macOS 26.0, *) {
            self.scrollEdgeEffectStyle(.soft, for: .top)
        } else {
            self
        }
    }
}

// MARK: - D14 Forward-Looking Read-Only Status Badge Row (core-rs Alignment)

struct UIThemeD14BadgeRow: View {
    let peers: [UITheme.PeerNodeBadge]
    let audioSync: UITheme.AudioSyncBadge
    let agentSession: UITheme.AgentSessionBadge

    @Environment(\.uiTheme) private var theme

    var body: some View {
        let p = theme.palette
        VStack(alignment: .leading, spacing: p.spaceRow) {
            // 1. Multi-node peers (N >= 2)
            VStack(alignment: .leading, spacing: p.spaceInline) {
                Text("多节点协同拓扑（PeerNodeBadge）")
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)

                HStack(spacing: p.spaceInline) {
                    ForEach(peers, id: \.peerId) { peer in
                        peerChip(peer, palette: p)
                    }
                }
            }

            // 2. M7 Audio Solo <-> Sync & Bluetooth calibration + Phase 5 Agent session
            HStack(spacing: p.spaceRow) {
                audioSyncChip(audioSync, palette: p)
                agentSessionChip(agentSession, palette: p)
            }
        }
        .accessibilityElement(children: .contain)
    }

    private func peerChip(_ peer: UITheme.PeerNodeBadge, palette p: UIThemePaletteBridge) -> some View {
        let tone = UITheme.semanticTone(for: peer)
        let colors = UITheme.semanticColors(for: tone, in: p.snapshot.palette)
        let statusIcon: String = {
            switch peer.status {
            case .online: return "circle.fill"
            case .reconnecting: return "arrow.triangle.2.circlepath"
            case .offline: return "circle.dashed"
            }
        }()
        let statusLabel: String = {
            switch peer.status {
            case .online: return "在线"
            case .reconnecting: return "重连中"
            case .offline: return "离线"
            }
        }()

        return HStack(spacing: 6) {
            Image(systemName: statusIcon)
                .font(.system(size: 8.5, weight: .semibold))
                .foregroundStyle(colors.signal.swiftUIColor)

            Text(peer.displayName)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                .foregroundStyle(p.ink)

            Text(statusLabel)
                .font(p.captionFont)
                .foregroundStyle(colors.text.swiftUIColor)

            if let rtt = peer.rttMs {
                Text("\(rtt) ms")
                    .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 11.5, weightOverride: .semibold, forceTabular: true))
                    .foregroundStyle(p.secondary)
            }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 6)
        .background {
            Capsule().fill(washColor(for: tone, palette: p))
        }
        .overlay {
            Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(peer.displayName) \(statusLabel)" + (peer.rttMs.map { " 延迟 \($0) 毫秒" } ?? ""))
    }

    private func audioSyncChip(_ audio: UITheme.AudioSyncBadge, palette p: UIThemePaletteBridge) -> some View {
        let tone = UITheme.semanticTone(for: audio)
        let colors = UITheme.semanticColors(for: tone, in: p.snapshot.palette)
        let modeText = audio.mode == .sync ? "Sync 同步音频" : "Solo 单端音频"
        let calText = audio.bluetoothCalibrated ? "蓝牙已校准" : "蓝牙待校准"
        let delayPrefix = audio.delayMs > 0 ? "+\(audio.delayMs)" : "\(audio.delayMs)"

        return HStack(spacing: 7) {
            Image(systemName: audio.mode == .sync ? "waveform.badge.checkmark" : "speaker.wave.2")
                .font(.system(size: 12, weight: .semibold))
                .foregroundStyle(colors.signal.swiftUIColor)

            Text(modeText)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                .foregroundStyle(p.ink)

            Text("\(delayPrefix) ms")
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold, forceTabular: true))
                .foregroundStyle(colors.text.swiftUIColor)

            Text("·")
                .foregroundStyle(p.muted)

            Image(systemName: audio.bluetoothCalibrated ? "checkmark.seal" : "exclamationmark.triangle")
                .font(.system(size: 10.5, weight: .medium))
                .foregroundStyle(colors.text.swiftUIColor)

            Text(calText)
                .font(p.captionFont)
                .foregroundStyle(p.secondary)
        }
        .padding(.horizontal, 11)
        .padding(.vertical, 6)
        .background {
            Capsule().fill(washColor(for: tone, palette: p))
        }
        .overlay {
            Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("\(modeText)，延迟 \(audio.delayMs) 毫秒，\(calText)")
    }

    private func agentSessionChip(_ session: UITheme.AgentSessionBadge, palette p: UIThemePaletteBridge) -> some View {
        let tone = UITheme.semanticTone(for: session)
        let colors = UITheme.semanticColors(for: tone, in: p.snapshot.palette)
        let iconName: String
        let stateLabel: String
        switch session.state {
        case .idle:
            iconName = "pause.circle"
            stateLabel = "空闲"
        case .running:
            iconName = "bolt.circle.fill"
            stateLabel = "运行中"
        case .awaitingReview:
            iconName = "eye.circle"
            stateLabel = "待审"
        case .blocked:
            iconName = "hand.raised.circle.fill"
            stateLabel = "受阻"
        }

        return HStack(spacing: 6) {
            Image(systemName: iconName)
                .font(.system(size: 12, weight: .semibold))
                .foregroundStyle(colors.signal.swiftUIColor)

            Text("Agent")
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                .foregroundStyle(p.ink)

            Text(stateLabel)
                .font(p.snapshot.common.typeCaption.swiftUIFont(sizeOverride: 12, weightOverride: .semibold))
                .foregroundStyle(colors.text.swiftUIColor)

            if !session.summary.isEmpty {
                Text(session.summary)
                    .font(p.captionFont)
                    .foregroundStyle(p.secondary)
                    .lineLimit(1)
            }
        }
        .padding(.horizontal, 11)
        .padding(.vertical, 6)
        .background {
            Capsule().fill(washColor(for: tone, palette: p))
        }
        .overlay {
            Capsule().strokeBorder(p.effectiveContourColor, lineWidth: p.effectiveContourWidth)
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel("Agent 会话 \(stateLabel) \(session.summary)")
    }

    private func washColor(for tone: UITheme.SemanticTone, palette p: UIThemePaletteBridge) -> Color {
        switch tone {
        case .neutral: return p.tile
        case .positive: return p.positiveWash
        case .warning: return p.warningWash
        case .error: return p.errorWash
        }
    }
}
