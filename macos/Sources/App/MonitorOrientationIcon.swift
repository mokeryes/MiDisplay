import SwiftUI

/// 跟随物理屏幕旋转方向的原生矢量显示器图标：
/// - MacBook 内置屏保持笔记本图标；
/// - 外接横屏绘制宽屏 16:10 屏幕面板 + 底部居中立柱与水平底座；
/// - 外接竖屏（90° / 270°）绘制竖立 10:16 屏幕面板 + 底部居中短立柱与水平底座（底座绝不侧翻）。
struct MonitorOrientationIcon: View {
    let isBuiltin: Bool
    let isPortrait: Bool
    var rotationDegrees: Int = 0
    var isActive: Bool = true
    var size: CGFloat = 16

    private var effectivePortrait: Bool {
        let normalized = SystemDisplayInfo.normalizeRotation(rotationDegrees)
        return !isBuiltin && (isPortrait || normalized == 90 || normalized == 270)
    }

    var body: some View {
        if isBuiltin {
            Image(systemName: "laptopcomputer")
                .font(.system(size: size * 0.84, weight: .medium))
                .frame(width: size, height: size * 1.125)
                .accessibilityHidden(true)
        } else {
            let portrait = effectivePortrait
            let canvasWidth = size
            let canvasHeight = size * 1.125
            let scale = size / 16.0
            let strokeWidth = max(1.15, 1.45 * scale)

            ZStack {
                if isActive {
                    MonitorPanelShape(isPortrait: portrait, scale: scale)
                        .fill(.foreground)
                        .opacity(0.10)
                }
                MonitorPanelShape(isPortrait: portrait, scale: scale)
                    .stroke(
                        .foreground,
                        style: StrokeStyle(
                            lineWidth: strokeWidth,
                            lineCap: .round,
                            lineJoin: .round
                        )
                    )
                MonitorStandShape(isPortrait: portrait, scale: scale)
                    .stroke(
                        .foreground,
                        style: StrokeStyle(
                            lineWidth: strokeWidth,
                            lineCap: .round,
                            lineJoin: .round
                        )
                    )
            }
            .frame(width: canvasWidth, height: canvasHeight)
            .accessibilityHidden(true)
        }
    }
}

private struct MonitorPanelShape: Shape {
    let isPortrait: Bool
    let scale: CGFloat

    func path(in rect: CGRect) -> Path {
        let panelWidth: CGFloat = (isPortrait ? 8.6 : 14.0) * scale
        let panelHeight: CGFloat = (isPortrait ? 13.2 : 9.0) * scale
        let cornerRadius: CGFloat = (isPortrait ? 1.9 : 2.0) * scale
        let panelY: CGFloat = (isPortrait ? 0.8 : 3.1) * scale
        let panelRect = CGRect(
            x: rect.midX - panelWidth / 2,
            y: panelY,
            width: panelWidth,
            height: panelHeight
        )
        return Path(roundedRect: panelRect, cornerRadius: cornerRadius, style: .continuous)
    }
}

private struct MonitorStandShape: Shape {
    let isPortrait: Bool
    let scale: CGFloat

    func path(in rect: CGRect) -> Path {
        let panelBottomY: CGFloat = (isPortrait ? (0.8 + 13.2) : (3.1 + 9.0)) * scale
        let baseY: CGFloat = (isPortrait ? 16.8 : 15.4) * scale
        let baseHalfWidth: CGFloat = (isPortrait ? 3.2 : 3.4) * scale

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
