import SwiftUI

/// 主机系统桌面布局剪影（方案 A · 精工线框，纯几何、零第三方图形商标）：
/// - macOS：外框顶部通栏菜单栏 + 底部居中悬浮 Dock 胶囊
/// - Windows：外框顶部留空 + 底部贯穿左右边缘的实心任务栏
///
/// 采用 4:3 显示器比例与小尺寸光学增粗补偿（~1.35× 内部夸张比例），
/// 确保从 19 pt 紧凑信号源磁贴到 52 pt 大卡片均保持高对比、一眼可辨的克制质感。
struct HostOSLogo: View {
    enum Style {
        /// 3 列紧凑信号源磁贴内的超紧凑桌面剪影（19 × 14.5 pt）
        case micro
        /// 常规 1/2 列信号源磁贴内的桌面剪影（22 × 16.5 pt）
        case badge
        /// 设备卡片 / 图标井内的独立桌面剪影
        case well(width: CGFloat = 24)
        /// 自由指定宽度的独立剪影（兼容大卡片 / 独立画布图标）
        case custom(width: CGFloat)
    }

    let os: ConnectedHostOS
    var style: Style = .badge
    var tint: Color? = nil

    private var targetWidth: CGFloat {
        switch style {
        case .micro:
            return 19.0
        case .badge:
            return 22.0
        case .well(let width):
            return width
        case .custom(let width):
            return width
        }
    }

    var body: some View {
        let w = targetWidth
        let h = w * 0.75
        let resolved = tint ?? Color.primary

        // 光学字号补偿：小尺寸自动增粗线宽与内部元素，防止发虚或糊成灰色
        let smallFactor: CGFloat = w <= 20.0 ? 1.20 : (w <= 26.0 ? 1.12 : (w <= 36.0 ? 1.04 : 0.96))
        let strokeW: CGFloat = max(1.25, w * (w <= 20.0 ? 0.072 : (w <= 26.0 ? 0.064 : 0.056)))
        let outerRadius: CGFloat = max(2.6, w * (w <= 22.0 ? 0.135 : 0.120))
        // 内屏略微探入 strokeBorder 内沿 0.25pt，避免菜单栏/任务栏与外框间出现亚像素缝隙
        let innerInset: CGFloat = max(0.0, strokeW - 0.25)
        let innerRadius: CGFloat = max(1.0, outerRadius - innerInset)
        let inW = max(2.0, w - innerInset * 2.0)
        let inH = max(2.0, h - innerInset * 2.0)

        let outerShape = RoundedRectangle(cornerRadius: outerRadius, style: .continuous)
        let innerShape = RoundedRectangle(cornerRadius: innerRadius, style: .continuous)

        ZStack {
            // 极淡屏面托底，增强与空白背景的空间层次
            outerShape
                .fill(resolved.opacity(0.04))

            // 内部桌面骨架（严格裁切于同心内圆角）
            ZStack {
                switch os {
                case .mac:
                    let menuH = min(inH * 0.27, max(2.0, inH * 0.175 * smallFactor))
                    let dockH = min(inH * 0.28, max(2.2, inH * 0.185 * smallFactor))
                    let dockW = min(inW * 0.66, max(7.0, inW * 0.60))
                    let dockGap = max(1.3, min(3.2, inH * 0.115))

                    VStack(spacing: 0) {
                        Rectangle()
                            .fill(resolved.opacity(0.78))
                            .frame(height: menuH)
                        Spacer(minLength: 0)
                        Capsule()
                            .fill(resolved.opacity(0.98))
                            .frame(width: dockW, height: dockH)
                            .padding(.bottom, dockGap)
                    }

                case .win:
                    let taskH = min(inH * 0.38, max(3.4, inH * 0.295 * smallFactor))

                    VStack(spacing: 0) {
                        Spacer(minLength: 0)
                        Rectangle()
                            .fill(resolved.opacity(0.96))
                            .frame(height: taskH)
                    }
                }
            }
            .frame(width: inW, height: inH)
            .clipShape(innerShape)

            // 精工高对比外框（向内描边，保持精确外尺寸）
            outerShape
                .strokeBorder(resolved.opacity(0.92), lineWidth: strokeW)
        }
        .frame(width: w, height: h)
        .drawingGroup(opaque: false)
    }
}

/// 融合式屏幕排列画布桌面骨架叠加层（4A 方案）：
/// 直接让画布里的屏幕矩形自身呈现方案 A 桌面特征（macOS 顶栏 + 悬浮 Dock / Windows 底部贯穿任务栏）。
struct DisplayDesktopSkeletonOverlay: View {
    let os: ConnectedHostOS
    let cornerRadius: CGFloat
    let borderWidth: CGFloat
    let tint: Color
    let isInverted: Bool

    var body: some View {
        GeometryReader { geo in
            let inset = max(0.0, borderWidth - 0.35)
            let inW = max(8.0, geo.size.width - inset * 2.0)
            let inH = max(8.0, geo.size.height - inset * 2.0)
            let innerRadius = max(1.5, cornerRadius - inset)

            ZStack {
                switch os {
                case .mac:
                    let menuH = min(8.0, max(4.0, inH * 0.092))
                    let dockH = min(8.0, max(4.2, inH * 0.098))
                    let dockW = min(inW * 0.62, max(18.0, inW * 0.54))
                    let dockGap = min(5.5, max(3.0, inH * 0.060))

                    VStack(spacing: 0) {
                        Rectangle()
                            .fill(tint.opacity(isInverted ? 0.78 : 0.72))
                            .frame(height: menuH)
                        Spacer(minLength: 0)
                        Capsule()
                            .fill(tint.opacity(isInverted ? 0.94 : 0.88))
                            .frame(width: dockW, height: dockH)
                            .padding(.bottom, dockGap)
                    }

                case .win:
                    let taskH = min(13.0, max(6.5, inH * 0.155))

                    VStack(spacing: 0) {
                        Spacer(minLength: 0)
                        Rectangle()
                            .fill(tint.opacity(isInverted ? 0.94 : 0.88))
                            .frame(height: taskH)
                    }
                }
            }
            .frame(width: inW, height: inH)
            .clipShape(RoundedRectangle(cornerRadius: innerRadius, style: .continuous))
            .position(x: geo.size.width * 0.5, y: geo.size.height * 0.5)
        }
        .allowsHitTesting(false)
    }
}
