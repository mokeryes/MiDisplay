import SwiftUI

/// 输入源磁贴右侧的单色主机 OS 标识（遵循 DESIGN.md：纯单色几何矢量，零商标图形、无蓝色 / 彩色，颜色由调用方的 `foregroundStyle` 决定）。
/// - `.mac`：纯几何极简笔记本硬件轮廓（圆角屏幕框 + 底部超薄一体底座，13×13pt）
/// - `.win`：自绘 4 格 Windows 方阵标识（4 个圆角方块，1.4pt 间隙）
struct HostOSLogo: View {
    let os: ConnectedHostOS

    var body: some View {
        switch os {
        case .mac:
            MacLaptopGlyphShape()
                .fill(style: FillStyle(eoFill: true))
                .frame(width: 13, height: 13)
        case .win:
            WindowsLogoShape()
                .fill(style: FillStyle(eoFill: false))
                .frame(width: 13, height: 13)
        }
    }
}

/// 纯几何笔记本硬件轮廓（13×13pt 居中：圆角屏幕外框 + 镂空屏面 + 底部超薄一体底座）
struct MacLaptopGlyphShape: Shape {
    func path(in rect: CGRect) -> Path {
        let side = min(rect.width, rect.height)
        let originX = rect.midX - side / 2
        let originY = rect.midY - side / 2
        let unit = side / 20.0

        var path = Path()

        // 屏幕外框（2.5..17.5 × 3.5..13.5）
        let outerScreen = CGRect(
            x: originX + 2.5 * unit,
            y: originY + 3.5 * unit,
            width: 15.0 * unit,
            height: 10.0 * unit
        )
        let outerRadius = 1.6 * unit
        path.addRoundedRect(in: outerScreen, cornerSize: CGSize(width: outerRadius, height: outerRadius))

        // 屏幕内框镂空（even-odd 填充形成利落细边框）
        let bezel = 1.6 * unit
        let innerScreen = outerScreen.insetBy(dx: bezel, dy: bezel)
        let innerRadius = max(0.5 * unit, outerRadius - bezel * 0.5)
        path.addRoundedRect(in: innerScreen, cornerSize: CGSize(width: innerRadius, height: innerRadius))

        // 底部超薄一体底座横条（1.0..19.0 × 15.0..16.6）
        let baseBar = CGRect(
            x: originX + 1.0 * unit,
            y: originY + 15.0 * unit,
            width: 18.0 * unit,
            height: 1.6 * unit
        )
        let baseRadius = 0.8 * unit
        path.addRoundedRect(in: baseBar, cornerSize: CGSize(width: baseRadius, height: baseRadius))

        return path
    }
}

/// 4 格 Windows 方阵（13×13pt 时间隙 1.4pt）
struct WindowsLogoShape: Shape {
    var gapRatio: CGFloat = 1.4 / 13

    func path(in rect: CGRect) -> Path {
        let side = min(rect.width, rect.height)
        let gap = side * gapRatio
        let pane = (side - gap) / 2
        let originX = rect.midX - side / 2
        let originY = rect.midY - side / 2
        var path = Path()
        let radius = pane * 0.08
        for row in 0..<2 {
            for col in 0..<2 {
                let frame = CGRect(
                    x: originX + CGFloat(col) * (pane + gap),
                    y: originY + CGFloat(row) * (pane + gap),
                    width: pane,
                    height: pane
                )
                path.addRoundedRect(in: frame, cornerSize: CGSize(width: radius, height: radius))
            }
        }
        return path
    }
}
