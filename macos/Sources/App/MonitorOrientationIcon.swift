import SwiftUI

/// 跟随物理屏幕旋转方向的原生矢量显示器图标：
/// - MacBook 内置屏保持笔记本符号；
/// - 外接横屏绘制宽屏 16:10 连续圆角外框 + 同心内屏 + 底部居中立柱与水平底座；
/// - 外接竖屏（90° / 270°）绘制竖立 10:16 连续圆角外框 + 同心内屏 + 底部居中短立柱与水平底座（底座绝不侧翻）；
/// - 默认遵循调用方单色前景着色（或可选 `tint`），按 `isActive` 呈现克制的墨色 / 钛灰光学层级，无硬编码蓝色。
struct MonitorOrientationIcon: View {
    let isBuiltin: Bool
    let isPortrait: Bool
    var rotationDegrees: Int = 0
    var isActive: Bool = true
    var size: CGFloat = 16
    var tint: Color? = nil

    private var effectivePortrait: Bool {
        let normalized = SystemDisplayInfo.normalizeRotation(rotationDegrees)
        return !isBuiltin && (isPortrait || normalized == 90 || normalized == 270)
    }

    var body: some View {
        Group {
            if let tint {
                iconBody.foregroundStyle(tint)
            } else {
                iconBody
            }
        }
        .accessibilityHidden(true)
    }

    @ViewBuilder
    private var iconBody: some View {
        if isBuiltin {
            Image(systemName: "laptopcomputer")
                .font(.system(size: size * 0.84, weight: .medium))
                .opacity(isActive ? 1.0 : 0.65)
                .frame(width: size, height: size * 1.125)
        } else {
            let portrait = effectivePortrait
            let canvasWidth = size
            let canvasHeight = size * 1.125
            let scale = size / 16.0
            let strokeWidth = max(1.15, 1.45 * scale)
            let frameOpacity: Double = isActive ? 1.0 : 0.65
            let innerFillOpacity: Double = isActive ? 0.12 : 0.04

            ZStack {
                // 同心内屏区块（连续超椭圆圆角，内圆角 = 外圆角 − 缩进）
                MonitorInnerScreenShape(isPortrait: portrait, scale: scale, inset: strokeWidth + 0.55 * scale)
                    .fill(.foreground)
                    .opacity(innerFillOpacity)

                // 外框连续圆角描边
                MonitorPanelShape(isPortrait: portrait, scale: scale)
                    .stroke(
                        .foreground,
                        style: StrokeStyle(
                            lineWidth: strokeWidth,
                            lineCap: .round,
                            lineJoin: .round
                        )
                    )
                    .opacity(frameOpacity)

                // 居中立柱与水平底座
                MonitorStandShape(isPortrait: portrait, scale: scale)
                    .stroke(
                        .foreground,
                        style: StrokeStyle(
                            lineWidth: strokeWidth,
                            lineCap: .round,
                            lineJoin: .round
                        )
                    )
                    .opacity(frameOpacity)
            }
            .frame(width: canvasWidth, height: canvasHeight)
        }
    }
}

private enum MonitorIconMetrics {
    static func panelRect(in rect: CGRect, isPortrait: Bool, scale: CGFloat) -> CGRect {
        let panelWidth: CGFloat = (isPortrait ? 8.8 : 14.0) * scale
        let panelHeight: CGFloat = (isPortrait ? 12.8 : 9.4) * scale
        let panelY: CGFloat = (isPortrait ? 1.0 : 2.8) * scale
        return CGRect(
            x: rect.midX - panelWidth / 2,
            y: panelY,
            width: panelWidth,
            height: panelHeight
        )
    }

    static func outerCornerRadius(isPortrait: Bool, scale: CGFloat) -> CGFloat {
        (isPortrait ? 2.0 : 2.2) * scale
    }
}

private struct MonitorPanelShape: Shape {
    let isPortrait: Bool
    let scale: CGFloat

    func path(in rect: CGRect) -> Path {
        let panelRect = MonitorIconMetrics.panelRect(in: rect, isPortrait: isPortrait, scale: scale)
        let cornerRadius = MonitorIconMetrics.outerCornerRadius(isPortrait: isPortrait, scale: scale)
        return Path(roundedRect: panelRect, cornerRadius: cornerRadius, style: .continuous)
    }
}

private struct MonitorInnerScreenShape: Shape {
    let isPortrait: Bool
    let scale: CGFloat
    let inset: CGFloat

    func path(in rect: CGRect) -> Path {
        let outerRect = MonitorIconMetrics.panelRect(in: rect, isPortrait: isPortrait, scale: scale)
        let clampedInset = min(inset, min(outerRect.width, outerRect.height) * 0.25)
        let innerRect = outerRect.insetBy(dx: clampedInset, dy: clampedInset)
        let outerRadius = MonitorIconMetrics.outerCornerRadius(isPortrait: isPortrait, scale: scale)
        let innerRadius = max(0.6 * scale, outerRadius - clampedInset * 0.75)
        return Path(roundedRect: innerRect, cornerRadius: innerRadius, style: .continuous)
    }
}

private struct MonitorStandShape: Shape {
    let isPortrait: Bool
    let scale: CGFloat

    func path(in rect: CGRect) -> Path {
        let panelRect = MonitorIconMetrics.panelRect(in: rect, isPortrait: isPortrait, scale: scale)
        let panelBottomY = panelRect.maxY
        let baseY: CGFloat = (isPortrait ? 16.6 : 15.2) * scale
        let baseHalfWidth: CGFloat = (isPortrait ? 3.0 : 3.4) * scale

        var path = Path()
        // 居中立柱：紧贴屏幕底部中点垂直向下连接底座
        path.move(to: CGPoint(x: rect.midX, y: panelBottomY))
        path.addLine(to: CGPoint(x: rect.midX, y: baseY))
        // 水平底座横条：始终稳稳水平置于正下方
        path.move(to: CGPoint(x: rect.midX - baseHalfWidth, y: baseY))
        path.addLine(to: CGPoint(x: rect.midX + baseHalfWidth, y: baseY))
        return path
    }
}
