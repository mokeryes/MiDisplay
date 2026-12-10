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
                : Color.white.opacity(highContrast ? 0.98 : 0.90)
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
        var titanium2: Color { isDark ? Color(hex: 0x6E6E76) : Color(hex: 0x9C9CA3) }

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
            isDark ? Color.white.opacity(highContrast ? 0.28 : 0.16) : Color.white.opacity(0.92)
        }

        var rimBottom: Color {
            isDark ? Color.white.opacity(0.03) : Color.white.opacity(0.22)
        }

        var cardShadow: Color {
            isDark ? Color.black.opacity(0.36) : Color(hex: 0x111114).opacity(0.055)
        }

        // 语义信号色：Jade 仅用于在线/健康低延迟（≤ 2% 面积），Ember 仅用于报错/删除
        var jade: Color { isDark ? Color(hex: 0x2CC28B) : Color(hex: 0x1A9E6F) }
        var jadeWash: Color { jade.opacity(isDark ? 0.16 : 0.11) }
        var ember: Color { isDark ? Color(hex: 0xF26538) : Color(hex: 0xD9480F) }
        var emberWash: Color { ember.opacity(isDark ? 0.16 : 0.10) }

        // 悬浮圆钮 / 胶囊轨道玻璃底色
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
    static let cardRadius: CGFloat = 22
    static let cardPadding: CGFloat = 12
    static let innerTileRadius: CGFloat = 10 // 22 - 12 = 10
    static let iconWellRadius: CGFloat = 9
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

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        ZStack {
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
        .ignoresSafeArea()
    }
}

// MARK: - Level 1 · Content 卡片（22 pt continuous 圆角 + 顶部受光 Rim Light + 轻柔阴影）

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
                        lineWidth: 0.9
                    )
            }
            .overlay {
                RoundedRectangle(cornerRadius: radius, style: .continuous)
                    .strokeBorder(p.hairline, lineWidth: 0.5)
            }
            .shadow(color: p.cardShadow, radius: 14, x: 0, y: 5)
    }
}

// MARK: - Level 2 · 悬浮光学圆形按钮（对应规范右上角 34 pt 桌面圆钮）

struct GlassCircleButton: View {
    let systemImage: String
    let label: String
    var size: CGFloat = 34
    let action: () -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var hovering = false

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        Button(action: action) {
            Image(systemName: systemImage)
                .font(.system(size: 13.5, weight: .medium))
                .foregroundStyle(p.ink)
                .frame(width: size, height: size)
                .background {
                    Circle()
                        .fill(p.glassFill)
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
        .buttonStyle(.plain)
        .onHover { hovering = $0 }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.14), value: hovering)
        .accessibilityLabel(label)
        .help(label)
    }
}

// MARK: - 语义状态胶囊（仅在在线/健康信号时使用 Jade，绝不滥用色彩）

struct StatusPill: View {
    let text: String
    let isOnline: Bool

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast

    var body: some View {
        let p = DS.Palette(isDark: colorScheme == .dark, highContrast: colorContrast == .increased)
        HStack(spacing: 5) {
            Image(systemName: isOnline ? "circle.fill" : "circle.dashed")
                .font(.system(size: 6.5, weight: .bold))
                .foregroundStyle(isOnline ? p.jade : p.titanium2)
            Text(text)
                .font(.system(size: 11.5, weight: .semibold).monospacedDigit())
                .foregroundStyle(isOnline ? p.jade : p.titanium)
                .lineLimit(1)
        }
        .padding(.horizontal, 9)
        .padding(.vertical, 4)
        .background {
            Capsule()
                .fill(isOnline ? p.jadeWash : p.tile)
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
        configuration.label
            .font(.system(size: 13, weight: .semibold))
            .foregroundStyle(
                prominent
                    ? p.inkCapsuleText.opacity(isEnabled ? 1 : 0.45)
                    : p.ink.opacity(isEnabled ? 0.90 : 0.40)
            )
            .padding(.horizontal, 16)
            .frame(height: height)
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

// MARK: - 精密单色光学滑块（告别默认系统蓝条：单色墨黑进度条 + 清晰圆滑块）

struct PrecisionSlider: View {
    @Binding var value: Double
    let range: ClosedRange<Double>
    let isEnabled: Bool
    let onEditingChanged: (Bool) -> Void

    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.colorSchemeContrast) private var colorContrast
    @State private var isDragging = false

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
            .contentShape(Rectangle())
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { gesture in
                        guard isEnabled else { return }
                        if !isDragging {
                            isDragging = true
                            onEditingChanged(true)
                        }
                        let ratio = min(max((gesture.location.x - thumbSize / 2) / usableWidth, 0), 1)
                        value = range.lowerBound + Double(ratio) * (range.upperBound - range.lowerBound)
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
