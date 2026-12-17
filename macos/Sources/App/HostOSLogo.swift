import SwiftUI

/// 主机系统纯单色文字标识（`mac` / `win`），彻底规避第三方图形商标，遵循 DESIGN.md 单色极简规范。
struct HostOSLogo: View {
    enum Style {
        /// 3 列紧凑信号源磁贴内的超紧凑胶囊徽标
        case micro
        /// 常规 1/2 列信号源磁贴内的胶囊徽标
        case badge
        /// 屏幕排列画布内的等宽字标
        case canvas(fontSize: CGFloat)
    }

    let os: ConnectedHostOS
    var style: Style = .badge
    var tint: Color? = nil

    private var label: String {
        switch os {
        case .mac:
            return "mac"
        case .win:
            return "win"
        }
    }

    var body: some View {
        switch style {
        case .micro:
            badgeView(fontSize: 8.5, hPad: 4, vPad: 1)
        case .badge:
            badgeView(fontSize: 9.5, hPad: 5, vPad: 1.5)
        case .canvas(let fontSize):
            Text(label)
                .font(.system(size: fontSize, weight: .bold, design: .monospaced))
                .tracking(0.5)
                .lineLimit(1)
                .fixedSize()
                .modifier(OptionalForegroundTint(tint: tint))
        }
    }

    @ViewBuilder
    private func badgeView(fontSize: CGFloat, hPad: CGFloat, vPad: CGFloat) -> some View {
        let resolved = tint ?? Color.primary
        Text(label)
            .font(.system(size: fontSize, weight: .semibold, design: .monospaced))
            .tracking(0.25)
            .lineLimit(1)
            .fixedSize()
            .foregroundStyle(resolved)
            .padding(.horizontal, hPad)
            .padding(.vertical, vPad)
            .background(Capsule().fill(resolved.opacity(0.10)))
            .overlay(Capsule().strokeBorder(resolved.opacity(0.36), lineWidth: 0.75))
    }
}

private struct OptionalForegroundTint: ViewModifier {
    let tint: Color?

    @ViewBuilder
    func body(content: Content) -> some View {
        if let tint {
            content.foregroundStyle(tint)
        } else {
            content
        }
    }
}
