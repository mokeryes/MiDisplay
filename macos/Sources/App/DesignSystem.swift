import SwiftUI
import AppKit

// MARK: - 光学精密设计令牌（灵感源自 Liquid Glass 双层语言，兼容 macOS 13+，自动适配浅色/深色与高对比度）

enum DS {
    struct Palette {
        let isDark: Bool
        let highContrast: Bool

        // Air 氛围画布色阶（ΔL 极轻，避免纯白与死灰）
        var airBase: Color { isDark ? Color(hex: 0x111215) : Color(hex: 0xF3F4F6) }
        var airIce: Color { isDark ? Color(hex: 0x17202B) : Color(hex: 0xE4ECF4) }
        var airSilver: Color { isDark ? Color(hex: 0x1B1917) : Color(hex: 0xF1EEEA) }
        var airMint: Color { isDark ? Color(hex: 0x121F1B) : Color(hex: 0xE3F0EA) }

        // Content 层：近不透明白卡 / 深色曜石卡
        var surface: Color {
            isDark
                ? Color(hex: 0x1C1D22).opacity(highContrast ? 0.98 : 0.92)
                : Color.white.opacity(highContrast ? 0.96 : 0.90)
        }

        // 卡片内嵌同心区块
        var tile: Color {
            isDark ? Color(hex: 0x26282F) : Color(hex: 0xF4F4F6)
        }

        var tileHover: Color {
            isDark ? Color(hex: 0x2E3039) : Color(hex: 0xECEEF2)
        }

        // Ink / Titanium 文字与线条体系（绝不使用纯黑 #000000）
        var ink: Color { isDark ? Color(hex: 0xF4F4F7) : Color(hex: 0x111114) }
        var titanium: Color { isDark ? Color(hex: 0x9C9CA5) : Color(hex: 0x63636A) }
        var titanium2: Color { isDark ? Color(hex: 0x8E8E98) : Color(hex: 0x6E6E77) }
        var titaniumMuted: Color { isDark ? Color(hex: 0x6E6E76) : Color(hex: 0x9C9CA3) }

        // 主按钮 / 选中胶囊（墨黑胶囊，绝不使用饱和蓝）
        var inkCapsuleFill: Color {
            isDark ? Color(hex: 0xF4F4F7).opacity(0.95) : Color(hex: 0x111114).opacity(0.92)
        }
        var inkCapsuleText: Color {
            isDark ? Color(hex: 0x111114) : Color.white
        }

        // 细分割线与顶部受光 Rim Light
        var hairline: Color {
            isDark
                ? Color.white.opacity(highContrast ? 0.20 : 0.08)
                : Color(hex: 0x111114).opacity(highContrast ? 0.22 : 0.07)
        }

        var rimTop: Color {
            isDark ? Color.white.opacity(highContrast ? 0.28 : 0.16) : Color.white.opacity(0.90)
        }

        var rimBottom: Color {
            isDark ? Color.white.opacity(0.03) : Color.white.opacity(0.20)
        }

        var cardShadow: Color {
            isDark ? Color.black.opacity(0.36) : Color.black.opacity(0.05)
        }

        // 语义信号色：Jade 仅用于在线/健康低延迟（≤ 2% 面积），Ember 仅用于报错/删除，Amber 用于路径回退提醒
        var jade: Color { isDark ? Color(hex: 0x2CC28B) : Color(hex: 0x1A9E6F) }
        var jadeText: Color { isDark ? Color(hex: 0x2CC28B) : Color(hex: 0x0E6F4E) }
        var jadeWash: Color { jade.opacity(isDark ? 0.16 : 0.11) }
        var ember: Color { isDark ? Color(hex: 0xF26538) : Color(hex: 0xD9480F) }
        var emberText: Color { isDark ? Color(hex: 0xFF7A52) : Color(hex: 0xB33606) }
        var emberWash: Color { ember.opacity(isDark ? 0.16 : 0.10) }
        var amber: Color { isDark ? Color(hex: 0xF59E0B) : Color(hex: 0xD97706) }
        var amberText: Color { isDark ? Color(hex: 0xFBBF24) : Color(hex: 0x9A5200) }
        var amberWash: Color { amber.opacity(isDark ? 0.18 : 0.12) }

        // 双屏接缝语义色（跨机翡翠通道 / 本机单色微缝）
        var seamCrossHost: Color { isDark ? Color(hex: 0x2CC28B) : Color(hex: 0x1A9E6F) }
        var seamIntraHost: Color { ink.opacity(isDark ? 0.34 : 0.24) }

        // 烟熏墨黑 Liquid Glass 主操作着色（macOS 26 `.glassEffect(.regular.tint(...))`；深色模式反相为浅钛）
        var inkGlassTint: Color {
            isDark ? Color(hex: 0xF4F4F7).opacity(0.88) : Color(hex: 0x111114).opacity(0.86)
        }

        // 悬浮圆钮 / 胶囊轨道玻璃底色（macOS 13–25 回退与既有调用点兼容；macOS 26 由系统玻璃接管）
        var glassFill: Color {
            isDark ? Color(hex: 0x23252C).opacity(0.84) : Color.white.opacity(0.76)
        }
        var glassBorder: Color {
            isDark ? Color.white.opacity(highContrast ? 0.28 : 0.14) : Color.white.opacity(0.90)
        }
        var glassOuterStroke: Color {
            isDark ? Color.black.opacity(0.35) : Color(hex: 0x111114).opacity(0.06)
        }
    }

    // 同心圆角几何系统（外圆角 − 内边距 = 内圆角）
    static let cardRadius: CGFloat = 26
    static let heroCardRadius: CGFloat = 28
    static let cardPadding: CGFloat = 14
    static let heroCardPadding: CGFloat = 20
    static let innerTileRadius: CGFloat = 12 // 26 - 14 = 12
    static let largeInnerTileRadius: CGFloat = 16 // 26 - 10 = 16 / 28 - 12 = 16
    static let iconWellRadius: CGFloat = 9

    /// 同心圆角：内圆角 = 外圆角 − 内边距（下限 6 pt，避免内块退化为直角）
    static func concentricRadius(outer: CGFloat, inset: CGFloat) -> CGFloat {
        max(6, outer - inset)
    }
}

extension Color {
    init(hex: UInt32, opacity: Double = 1.0) {
        let r = Double((hex >> 16) & 0xFF) / 255.0
        let g = Double((hex >> 8) & 0xFF) / 255.0
        let b = Double(hex & 0xFF) / 255.0
        self.init(.sRGB, red: r, green: g, blue: b, opacity: opacity)
    }
}

// MARK: - Level 0 · Air 氛围背景（低对比微光场，绝非纯白或死灰）

struct AirBackdrop: View {
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    var showAmbientGlow: Bool = false
    /// 默认 `true` 以保持独立窗口（隐藏标题栏）中无缝铺满；
    /// 在有界弹窗 / 自行裁剪的容器里可传 `false`，让背景只填充其被提议的边界。
    var ignoresSafeArea: Bool = true

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        if ignoresSafeArea {
            field(p).ignoresSafeArea()
        } else {
            field(p)
        }
    }

    @ViewBuilder
    private func field(_ p: DS.Palette) -> some View {
        ZStack {
            if #available(macOS 15.0, *) {
                MeshGradient(
                    width: 3,
                    height: 3,
                    points: [
                        SIMD2<Float>(0.0, 0.0), SIMD2<Float>(0.5, 0.0), SIMD2<Float>(1.0, 0.0),
                        SIMD2<Float>(0.0, 0.5), SIMD2<Float>(0.55, 0.45), SIMD2<Float>(1.0, 0.5),
                        SIMD2<Float>(0.0, 1.0), SIMD2<Float>(0.5, 1.0), SIMD2<Float>(1.0, 1.0)
                    ],
                    colors: [
                        p.airIce, p.airIce, p.airBase,
                        p.airBase, p.airBase, p.airSilver,
                        p.airBase, p.airMint, p.airMint
                    ]
                )
            } else {
                p.airBase
                RadialGradient(
                    colors: [p.airIce.opacity(0.85), .clear],
                    center: .topLeading,
                    startRadius: 10,
                    endRadius: 340
                )
                RadialGradient(
                    colors: [p.airSilver.opacity(0.75), .clear],
                    center: .topTrailing,
                    startRadius: 10,
                    endRadius: 300
                )
                RadialGradient(
                    colors: [p.airMint.opacity(showAmbientGlow ? 0.85 : 0.55), .clear],
                    center: .bottomTrailing,
                    startRadius: 10,
                    endRadius: 320
                )
            }
        }
        .overlay(alignment: .bottomTrailing) {
            if showAmbientGlow {
                // 空气微光：300 pt 柔化薄荷圆（仅空态 / 引导页）
                Circle()
                    .fill(p.airMint.opacity(0.5))
                    .frame(width: 300, height: 300)
                    .blur(radius: 60)
                    .offset(x: 90, y: 90)
                    .allowsHitTesting(false)
            }
        }
        .clipped()
    }
}

// MARK: - Level 1 · Content 卡片（26 pt continuous 圆角 + 0.5 pt 顶部受光 Rim Light + 轻柔阴影；内容层绝不使用玻璃）

struct AirCard<Content: View>: View {
    var radius: CGFloat = DS.cardRadius
    var padding: CGFloat = DS.cardPadding
    @ViewBuilder let content: Content

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        content
            .padding(padding)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background {
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .fill(p.surface)
            }
            .overlay {
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .strokeBorder(
                        LinearGradient(
                            colors: [p.rimTop, p.rimBottom],
                            startPoint: .top,
                            endPoint: .bottom
                        ),
                        lineWidth: 0.5
                    )
            }
            .shadow(color: p.cardShadow, radius: 18, x: 0, y: 8)
    }
}

// MARK: - Level 1 · 同心内嵌区块（26 − 14 = 12 pt）

struct AirInnerTile<Content: View>: View {
    var radius: CGFloat = DS.innerTileRadius
    var padding: CGFloat = 10
    var isHovering: Bool = false
    var isSelected: Bool = false
    @ViewBuilder let content: Content

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        content
            .padding(padding)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background {
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .fill(isHovering && !isSelected ? p.tileHover : p.tile)
                    .overlay {
                        if isSelected {
                            RoundedRectangle(cornerRadius: radius, style: .continuous)
                                .fill(p.ink.opacity(0.05))
                        }
                    }
            }
            .overlay {
                if isSelected {
                    RoundedRectangle(cornerRadius: radius, style: .continuous)
                        .strokeBorder(p.ink.opacity(colorContrast == .increased ? 0.55 : 0.28), lineWidth: 1)
                }
            }
            .contentShape(RoundedRectangle(cornerRadius: radius, style: .continuous))
    }
}

// MARK: - Level 1 · 图标小井（32 pt，9 pt continuous，tile 底 + 墨色符号）

struct AirIconWell: View {
    let systemImage: String
    var size: CGFloat = 32
    var iconSize: CGFloat = 15
    var weight: Font.Weight = .medium
    var radius: CGFloat = DS.iconWellRadius

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        RoundedRectangle(cornerRadius: radius, style: .continuous)
            .fill(p.tile)
            .frame(width: size, height: size)
            .overlay {
                Image(systemName: systemImage)
                    .font(.system(size: iconSize, weight: weight))
                    .foregroundStyle(p.ink)
            }
            .accessibilityHidden(true)
    }
}

// MARK: - Level 1 · 双色分节标题（ink + titanium，同字号同基线）

struct AirSectionHeader: View {
    let title: String
    var subtitle: String? = nil
    var size: CGFloat = 20

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            Text(title)
                .foregroundStyle(p.ink)
            if let subtitle, !subtitle.isEmpty {
                Text(subtitle)
                    .foregroundStyle(p.titanium)
            }
        }
        .font(.system(size: size, weight: .semibold))
        .lineLimit(1)
        .accessibilityElement(children: .combine)
        .accessibilityAddTraits(.isHeader)
    }
}

// MARK: - Level 2 · 悬浮 Liquid Glass 基础设施
// macOS 26+：原生 `.glassEffect`，系统自行绘制折射 / 边缘高光 / 阴影，因此 **绝不** 叠加自绘阴影或描边。
// macOS 13–25：半透明填充 + 细描边 + 柔影回退。

private extension AnyShape {
    /// AnyShape 非 InsettableShape：用双倍线宽描边并裁回形状内部，等价 strokeBorder。
    func innerStroke(_ color: Color, lineWidth: CGFloat) -> some View {
        stroke(color, lineWidth: lineWidth * 2).clipShape(self)
    }
}

private struct GlassSurfaceModifier: ViewModifier {
    let shape: AnyShape
    var tint: Color? = nil
    var interactive: Bool = true
    var isTintActive: Bool = true

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    @ViewBuilder
    func body(content: Content) -> some View {
        if #available(macOS 26.0, *) {
            if let tint, isTintActive {
                content.glassEffect(.regular.tint(tint).interactive(interactive), in: shape)
            } else {
                content.glassEffect(.regular.interactive(interactive), in: shape)
            }
        } else {
            let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
            content
                .background {
                    shape
                        .fill(p.glassFill)
                        .overlay {
                            if tint != nil && isTintActive {
                                shape.fill(p.inkGlassTint)
                            }
                        }
                }
                .overlay {
                    shape.innerStroke(p.glassBorder, lineWidth: 0.85)
                }
                .overlay {
                    shape.innerStroke(p.glassOuterStroke, lineWidth: 0.5)
                }
                .shadow(color: p.cardShadow, radius: 8, x: 0, y: 3)
        }
    }
}

extension View {
    /// 通用悬浮玻璃胶囊（自定义控件使用）。macOS 26+ 为原生 regular glass，不额外加阴影 / 边框。
    func floatingGlassCapsuleSurface(interactive: Bool = true) -> some View {
        modifier(GlassSurfaceModifier(shape: AnyShape(Capsule()), interactive: interactive))
    }

    /// 通用悬浮玻璃圆形。
    func floatingGlassCircleSurface(interactive: Bool = true) -> some View {
        modifier(GlassSurfaceModifier(shape: AnyShape(Circle()), interactive: interactive))
    }

    /// 滚动内容在顶部玻璃栏下方柔和淡出（macOS 26+，旧系统无操作）。
    @ViewBuilder
    func softTopScrollEdge() -> some View {
        if #available(macOS 26.0, *) {
            self.scrollEdgeEffectStyle(.soft, for: .top)
        } else {
            self
        }
    }
}

// MARK: - Level 2 · 玻璃控件组（同一 GlassEffectContainer，共享光照并可融合）

struct GlassControlGroup<Content: View>: View {
    var spacing: CGFloat = 8
    @ViewBuilder let content: Content

    var body: some View {
        if #available(macOS 26.0, *) {
            GlassEffectContainer(spacing: spacing) {
                HStack(spacing: spacing) { content }
            }
        } else {
            HStack(spacing: spacing) { content }
        }
    }
}

// MARK: - Level 2 · 悬浮光学圆形按钮（对应规范右上角 34 pt 桌面圆钮）

struct GlassCircleButton: View {
    let systemImage: String
    let label: String
    var size: CGFloat = 34
    var isActive: Bool = false
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            if #available(macOS 26.0, *) {
                glyph(p)
                    .glassEffect(
                        isActive
                            ? .regular.tint(p.inkGlassTint).interactive()
                            : .regular.interactive(),
                        in: .circle
                    )
                    .contentShape(Circle())
            } else {
                glyph(p)
                    .background {
                        Circle()
                            .fill(isActive ? p.inkGlassTint : p.glassFill)
                            .overlay {
                                Circle()
                                    .fill(p.ink.opacity(hovering ? 0.06 : 0))
                            }
                    }
                    .overlay {
                        Circle()
                            .strokeBorder(p.glassBorder, lineWidth: 0.85)
                    }
                    .overlay {
                        Circle()
                            .strokeBorder(p.glassOuterStroke, lineWidth: 0.5)
                    }
                    .shadow(color: p.cardShadow, radius: 8, x: 0, y: 3)
                    .contentShape(Circle())
            }
        }
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: hovering)
        .accessibilityLabel(label)
        .help(label)
    }

    private func glyph(_ p: DS.Palette) -> some View {
        Image(systemName: systemImage)
            .font(.system(size: 13.5, weight: .medium))
            .foregroundStyle(isActive ? p.inkCapsuleText : p.ink)
            .frame(width: size, height: size)
    }
}

// MARK: - Level 2 · 玻璃分段胶囊（一条 regular glass 轨道；选中项为实心墨胶囊，绝无 glass-in-glass）

struct GlassSegmentedCapsule<SelectionValue: Hashable, OptionLabel: View>: View {
    @Binding var selection: SelectionValue
    let options: [SelectionValue]
    var height: CGFloat = 38
    let optionLabel: (SelectionValue) -> OptionLabel

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    init(
        selection: Binding<SelectionValue>,
        options: [SelectionValue],
        height: CGFloat = 38,
        @ViewBuilder label: @escaping (SelectionValue) -> OptionLabel
    ) {
        self._selection = selection
        self.options = options
        self.height = height
        self.optionLabel = label
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let inset: CGFloat = 3
        let spacing: CGFloat = 2
        let selectedIndex = options.firstIndex(of: selection)
        let slideAnimation: Animation? = reduceMotion ? nil : .spring(response: 0.30, dampingFraction: 0.82)
        let textAnimation: Animation? = reduceMotion ? nil : .easeInOut(duration: 0.18)

        HStack(spacing: spacing) {
            ForEach(options, id: \.self) { option in
                let isSelected = option == selection
                Button {
                    if reduceMotion {
                        selection = option
                    } else {
                        withAnimation(.spring(response: 0.30, dampingFraction: 0.82)) {
                            selection = option
                        }
                    }
                } label: {
                    optionLabel(option)
                        .font(.system(size: 13, weight: isSelected ? .semibold : .medium))
                        .foregroundStyle(isSelected ? p.inkCapsuleText : p.titanium)
                        .lineLimit(1)
                        .padding(.horizontal, 14)
                        .frame(maxWidth: .infinity)
                        .frame(height: height - inset * 2)
                        .contentShape(Capsule())
                        .animation(textAnimation, value: isSelected)
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(isSelected ? .isSelected : [])
            }
        }
        .background {
            GeometryReader { proxy in
                if let idx = selectedIndex, !options.isEmpty {
                    let count = CGFloat(options.count)
                    let segmentWidth = max(0, (proxy.size.width - spacing * (count - 1)) / count)
                    let xOffset = CGFloat(idx) * (segmentWidth + spacing)
                    Capsule()
                        .fill(p.inkCapsuleFill)
                        .frame(width: segmentWidth, height: proxy.size.height)
                        .offset(x: xOffset)
                        .animation(slideAnimation, value: idx)
                }
            }
            .allowsHitTesting(false)
        }
        .padding(inset)
        .frame(height: height)
        .floatingGlassCapsuleSurface(interactive: false)
    }
}

extension GlassSegmentedCapsule where OptionLabel == Text {
    /// 标题便捷初始化：`GlassSegmentedCapsule(selection: $tab, options: Tab.allCases) { $0.title }`
    init(
        selection: Binding<SelectionValue>,
        options: [SelectionValue],
        height: CGFloat = 38,
        title: @escaping (SelectionValue) -> String
    ) {
        self.init(selection: selection, options: options, height: height) { Text(title($0)) }
    }
}

// MARK: - Level 2 · 悬浮 HUD / 浮层共享玻璃容器（nil = 胶囊；数值 = continuous 圆角矩形）

struct FloatingHudSurface<Content: View>: View {
    var cornerRadius: CGFloat? = nil
    @ViewBuilder let content: Content

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    private var shape: AnyShape {
        if let cornerRadius {
            return AnyShape(RoundedRectangle(cornerRadius: cornerRadius, style: .continuous))
        }
        return AnyShape(Capsule())
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        if #available(macOS 26.0, *) {
            content
                .glassEffect(.regular, in: shape)
        } else {
            let hudOuterStroke = p.isDark ? p.glassOuterStroke : Color(hex: 0x111114).opacity(0.12)
            content
                .background { shape.fill(.ultraThinMaterial) }
                .overlay { shape.innerStroke(p.glassBorder, lineWidth: 0.85) }
                .overlay { shape.innerStroke(hudOuterStroke, lineWidth: 0.5) }
                .shadow(color: p.cardShadow, radius: 12, x: 0, y: 4)
        }
    }
}

// MARK: - 语义状态胶囊（仅在在线/健康信号时使用 Jade，绝不滥用色彩）

struct StatusPill: View {
    let text: String
    let isOnline: Bool
    var isError: Bool = false

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let dotColor: Color = isError ? p.ember : (isOnline ? p.jade : p.titanium2)
        let textColor: Color = isError ? p.emberText : (isOnline ? p.jadeText : p.titanium)
        let bgColor: Color = isError ? p.emberWash : (isOnline ? p.jadeWash : p.tile)
        HStack(spacing: 5) {
            Image(systemName: (isOnline || isError) ? "circle.fill" : "circle.dashed")
                .font(.system(size: 6.5, weight: .bold))
                .foregroundStyle(dotColor)
            Text(text)
                .font(.system(size: 11.5, weight: .semibold).monospacedDigit())
                .foregroundStyle(textColor)
                .lineLimit(1)
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 4)
        .background {
            Capsule()
                .fill(bgColor)
        }
        .fixedSize()
    }
}

// MARK: - 墨黑主操作胶囊按钮（绝不使用饱和蓝或全宽直角矩形）

struct InkCapsuleButtonStyle: ButtonStyle {
    var prominent: Bool = true
    var height: CGFloat = 34

    func makeBody(configuration: Configuration) -> some View {
        InkCapsuleButtonBody(configuration: configuration, prominent: prominent, height: height)
    }
}

private struct InkCapsuleButtonBody: View {
    let configuration: ButtonStyle.Configuration
    let prominent: Bool
    let height: CGFloat

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.isEnabled) private var isEnabled
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        let styledLabel = configuration.label
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(
                prominent
                    ? p.inkCapsuleText.opacity(isEnabled ? 1 : 0.45)
                    : p.ink.opacity(isEnabled ? 0.90 : 0.40)
            )
            .padding(.horizontal, 16)
            .frame(height: height)

        if #available(macOS 26.0, *) {
            // 原生 Liquid Glass：主操作为烟熏墨黑玻璃，次操作为 regular 玻璃；不叠加自绘阴影 / 描边。
            Group {
                if prominent {
                    styledLabel
                        .glassEffect(.regular.tint(p.inkGlassTint).interactive(isEnabled), in: .capsule)
                } else {
                    styledLabel
                        .glassEffect(.regular.interactive(isEnabled), in: .capsule)
                }
            }
            .opacity(isEnabled ? 1 : 0.55)
            .contentShape(Capsule())
        } else {
            styledLabel
                .background {
                    if prominent {
                        Capsule()
                            .fill(p.inkCapsuleFill.opacity(isEnabled ? (configuration.isPressed ? 0.80 : (hovering ? 0.96 : 1.0)) : 0.35))
                    } else {
                        Capsule()
                            .fill(hovering ? p.tileHover : p.tile)
                            .overlay {
                                Capsule().strokeBorder(p.hairline, lineWidth: 0.75)
                            }
                    }
                }
                .shadow(color: prominent && isEnabled ? p.cardShadow : .clear, radius: 8, x: 0, y: 3)
                .contentShape(Capsule())
                .onHover { hovering = $0 && isEnabled }
                .animation(reduceMotion ? nil : .easeOut(duration: 0.12), value: hovering)
        }
    }
}

// MARK: - 精密单色光学滑块（告别默认系统蓝条：单色墨黑进度条 + 清晰圆滑块）

struct PrecisionSlider: View {
    @Binding var value: Double
    let range: ClosedRange<Double>
    let isEnabled: Bool
    var onPreview: ((Double) -> Void)? = nil
    let onEditingChanged: (Bool) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isDragging = false
    @State private var isScrollEditing = false
    @State private var scrollCommitWorkItem: DispatchWorkItem?

    private var fraction: CGFloat {
        let span = range.upperBound - range.lowerBound
        guard span > 0 else { return 0 }
        return CGFloat(min(max((value - range.lowerBound) / span, 0), 1))
    }

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        GeometryReader { geo in
            let trackHeight: CGFloat = 6
            let thumbSize: CGFloat = isDragging ? 18 : 16
            let usableWidth = max(1, geo.size.width - thumbSize)
            let thumbCenterX = thumbSize / 2 + usableWidth * fraction

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(p.tile)
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: 0.5)
                    }
                    .frame(height: trackHeight)

                Capsule()
                    .fill(isEnabled ? p.ink : p.titanium2.opacity(0.45))
                    .frame(width: max(trackHeight, thumbCenterX), height: trackHeight)

                Circle()
                    .fill(Color.white)
                    .frame(width: thumbSize, height: thumbSize)
                    .overlay {
                        Circle()
                            .strokeBorder(p.ink.opacity(isEnabled ? 0.18 : 0.08), lineWidth: 0.75)
                    }
                    .shadow(color: Color.black.opacity(isEnabled ? 0.18 : 0.05), radius: 3, x: 0, y: 1.5)
                    .position(x: thumbCenterX, y: geo.size.height / 2)
            }
            .background {
                SliderScrollWheelBridge(
                    isEnabled: isEnabled,
                    isDragging: isDragging,
                    onStep: handleScrollStep
                )
            }
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { gesture in
                        guard isEnabled else { return }
                        scrollCommitWorkItem?.cancel()
                        scrollCommitWorkItem = nil
                        if !isDragging {
                            isDragging = true
                            if isScrollEditing {
                                isScrollEditing = false
                            } else {
                                onEditingChanged(true)
                            }
                        }
                        let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                        let newValue = range.lowerBound + Double(ratio) * (range.upperBound - range.lowerBound)
                        value = newValue
                        onPreview?(newValue)
                    }
                    .onEnded { _ in
                        guard isDragging else { return }
                        isDragging = false
                        onEditingChanged(false)
                    }
            )
        }
        .frame(height: 24)
        .opacity(isEnabled ? 1.0 : 0.55)
        .onChange(of: isEnabled) { enabled in
            if !enabled {
                endActiveInteractionIfNeeded()
            }
        }
        .onDisappear {
            endActiveInteractionIfNeeded()
        }
    }

    private func handleScrollStep(_ deltaSteps: Double) {
        guard isEnabled, !isDragging, deltaSteps != 0 else { return }
        let span = range.upperBound - range.lowerBound
        guard span > 0 else { return }
        let base = span >= 1 ? value.rounded() : value
        let next = min(max(base + deltaSteps, range.lowerBound), range.upperBound)
        guard next != value else { return }

        if !isScrollEditing {
            isScrollEditing = true
            onEditingChanged(true)
        }
        value = next
        onPreview?(next)

        scrollCommitWorkItem?.cancel()
        let work = DispatchWorkItem {
            guard isScrollEditing else { return }
            isScrollEditing = false
            scrollCommitWorkItem = nil
            onEditingChanged(false)
        }
        scrollCommitWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work)
    }

    private func endActiveInteractionIfNeeded() {
        scrollCommitWorkItem?.cancel()
        scrollCommitWorkItem = nil
        if isDragging || isScrollEditing {
            isDragging = false
            isScrollEditing = false
            onEditingChanged(false)
        }
    }
}

/// 滑块轨道悬停滚轮微调桥接：hitTest 返回 nil 绝不拦截 SwiftUI 拖动；仅在指针位于滑块热区且启用/非拖动时消费微调滚轮事件
private struct SliderScrollWheelBridge: NSViewRepresentable {
    let isEnabled: Bool
    let isDragging: Bool
    let onStep: (Double) -> Void

    func makeNSView(context: Context) -> SliderScrollWheelNSView {
        let view = SliderScrollWheelNSView()
        view.isInteractionEnabled = isEnabled
        view.isDragging = isDragging
        view.onStep = onStep
        return view
    }

    func updateNSView(_ nsView: SliderScrollWheelNSView, context: Context) {
        nsView.isInteractionEnabled = isEnabled
        nsView.isDragging = isDragging
        nsView.onStep = onStep
    }

    static func dismantleNSView(_ nsView: SliderScrollWheelNSView, coordinator: ()) {
        nsView.tearDownMonitor()
    }
}

private final class SliderScrollWheelNSView: NSView {
    var isInteractionEnabled = false
    var isDragging = false
    var onStep: ((Double) -> Void)?

    private var scrollMonitor: Any?
    private var preciseAccumulator: CGFloat = 0
    private var lastPreciseEventUptime: TimeInterval = 0

    override func hitTest(_ point: NSPoint) -> NSView? {
        nil
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        if window != nil {
            installMonitorIfNeeded()
        } else {
            tearDownMonitor()
        }
    }

    override func viewWillMove(toWindow newWindow: NSWindow?) {
        if newWindow == nil {
            tearDownMonitor()
        }
        super.viewWillMove(toWindow: newWindow)
    }

    deinit {
        if let scrollMonitor {
            NSEvent.removeMonitor(scrollMonitor)
        }
    }

    func tearDownMonitor() {
        if let scrollMonitor {
            NSEvent.removeMonitor(scrollMonitor)
            self.scrollMonitor = nil
        }
        preciseAccumulator = 0
    }

    private func installMonitorIfNeeded() {
        guard scrollMonitor == nil else { return }
        scrollMonitor = NSEvent.addLocalMonitorForEvents(matching: .scrollWheel) { [weak self] event in
            guard let self else { return event }
            return self.handleScrollEvent(event)
        }
    }

    private func handleScrollEvent(_ event: NSEvent) -> NSEvent? {
        guard isInteractionEnabled,
              !isDragging,
              let window,
              event.window === window,
              !isHiddenOrHasHiddenAncestor else {
            return event
        }

        let localPoint = convert(event.locationInWindow, from: nil)
        guard bounds.contains(localPoint) else {
            return event
        }

        if event.phase == .ended || event.phase == .cancelled {
            preciseAccumulator = 0
            return event
        }

        // 惯性滚动放行外层容器，避免滑块漂移
        if event.momentumPhase != [] {
            return event
        }

        let dx = event.scrollingDeltaX
        let dy = event.scrollingDeltaY
        let absX = abs(dx)
        let absY = abs(dy)
        guard absX > 0.001 || absY > 0.001 else {
            return event
        }

        // 垂直大幅滚动放行外层 ScrollView
        let isVerticalDominant = absY >= absX
        if isVerticalDominant {
            let passthroughThreshold: CGFloat = event.hasPreciseScrollingDeltas ? 28 : 10
            if absY >= passthroughThreshold && absY > absX * 1.5 {
                preciseAccumulator = 0
                return event
            }
        }

        let directionalDelta: CGFloat
        if isVerticalDominant {
            directionalDelta = event.isDirectionInvertedFromDevice ? -dy : dy
        } else {
            directionalDelta = event.isDirectionInvertedFromDevice ? dx : -dx
        }

        if event.hasPreciseScrollingDeltas {
            let now = ProcessInfo.processInfo.systemUptime
            if event.phase == .began || now - lastPreciseEventUptime > 0.25 {
                preciseAccumulator = 0
            }
            lastPreciseEventUptime = now
            preciseAccumulator += directionalDelta

            let unitThreshold: CGFloat = 8
            let steps = Int((preciseAccumulator / unitThreshold).rounded(.towardZero))
            if steps != 0 {
                preciseAccumulator -= CGFloat(steps) * unitThreshold
                onStep?(Double(steps))
            }
            return nil
        } else {
            preciseAccumulator = 0
            let stepSize: Double = event.modifierFlags.contains(.shift) ? 1.0 : 2.0
            let direction: Double = directionalDelta > 0 ? 1.0 : -1.0
            onStep?(direction * stepSize)
            return nil
        }
    }
}

// MARK: - 单色胶囊开关（选中态为墨黑或翡翠，摒弃饱和蓝）

struct InkToggle: View {
    @Binding var isOn: Bool
    var useJadeWhenOn: Bool = false
    var isDisabled: Bool = false

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button {
            guard !isDisabled else { return }
            isOn.toggle()
        } label: {
            let trackColor: Color = {
                if !isOn { return p.tile }
                return useJadeWhenOn ? p.jade : p.inkCapsuleFill
            }()
            let knobColor: Color = {
                if !isOn { return Color.white }
                return useJadeWhenOn ? Color.white : p.inkCapsuleText
            }()

            ZStack(alignment: isOn ? .trailing : .leading) {
                Capsule()
                    .fill(trackColor)
                    .overlay {
                        Capsule().strokeBorder(p.hairline, lineWidth: isOn ? 0 : 0.75)
                    }
                    .frame(width: 40, height: 24)

                Circle()
                    .fill(knobColor)
                    .frame(width: 18, height: 18)
                    .shadow(color: Color.black.opacity(0.16), radius: 2, x: 0, y: 1)
                    .padding(3)
            }
            .animation(reduceMotion ? nil : .spring(response: 0.22, dampingFraction: 0.85), value: isOn)
            .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .disabled(isDisabled)
        .opacity(isDisabled ? 0.45 : 1.0)
    }
}
