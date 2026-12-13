import SwiftUI

/// 输入源磁贴右侧的单色主机 OS 标识（遵循 DESIGN.md：纯单色矢量，无蓝色 / 彩色，颜色由调用方的 `foregroundStyle` 决定）。
/// - `.mac`：系统 SF Symbol `apple.logo`（macOS 13+）
/// - `.win`：自绘 4 格 Windows 方阵标识（4 个圆角方块，1.4pt 间隙）
struct HostOSLogo: View {
    let os: ConnectedHostOS

    var body: some View {
        switch os {
        case .mac:
            Image(systemName: "apple.logo")
                .font(.system(size: 12.5, weight: .regular))
                .frame(width: 13, height: 13)
        case .win:
            WindowsLogoShape()
                .fill(style: FillStyle(eoFill: false))
                .frame(width: 13, height: 13)
        }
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
