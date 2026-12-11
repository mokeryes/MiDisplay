import AppKit
import CoreGraphics

enum MenuBarVisualState: Equatable {
    case online
    case partial
    case offline
    case unconfigured
    case adbMissing
}

/// 矢量绘制的 MiDisplay macOS 单色菜单栏模板图标（18×18pt）：
/// - 采用 `isTemplate = true` 单色模板绘制，由系统自动适配深/浅色菜单栏、壁纸透明质感与非活跃屏幕调暗；
/// - 在线态呈现极简单色显示器轮廓，部分在线/离线/未配置/缺 ADB 均以克制单色符号区分；
/// - 支持根据当前选中显示器方向切换横屏 / 底座朝下的竖屏造型。
enum MenuBarIcon {
    static func image(for state: MenuBarVisualState, isPortrait: Bool = false) -> NSImage {
        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size, flipped: false) { _ in
            guard let ctx = NSGraphicsContext.current?.cgContext else { return false }
            ctx.setAllowsAntialiasing(true)
            ctx.setShouldAntialias(true)
            ctx.setLineCap(.round)
            ctx.setLineJoin(.round)

            let primaryColor = NSColor.black.cgColor
            let mutedColor = NSColor.black.withAlphaComponent(0.58).cgColor
            let isActiveState = (state == .online || state == .partial)
            let frameColor = isActiveState ? primaryColor : mutedColor

            // 横屏 / 竖屏几何（CoreGraphics 原点在左下，竖屏底座始终稳稳水平朝下）
            let bezel: CGRect
            let cornerRadius: CGFloat
            let standTopY: CGFloat
            let standBottomY: CGFloat
            let baseY: CGFloat
            let baseHalfWidth: CGFloat

            if isPortrait {
                bezel = CGRect(x: 4.5, y: 4.4, width: 9.0, height: 12.1)
                cornerRadius = 1.9
                standTopY = 4.25
                standBottomY = 2.45
                baseY = 2.2
                baseHalfWidth = 2.85
            } else {
                bezel = CGRect(x: 1.5, y: 5.25, width: 15.0, height: 9.8)
                cornerRadius = 2.2
                standTopY = 5.1
                standBottomY = 2.85
                baseY = 2.55
                baseHalfWidth = 3.25
            }

            // 1. 绘制显示器外框与支架底座（单色模板，由 macOS 原生着色）
            ctx.setStrokeColor(frameColor)
            ctx.setFillColor(frameColor)
            let bezelPath = CGPath(roundedRect: bezel, cornerWidth: cornerRadius, cornerHeight: cornerRadius, transform: nil)
            ctx.addPath(bezelPath)
            ctx.setLineWidth(1.5)
            ctx.strokePath()

            ctx.move(to: CGPoint(x: 9.0, y: standTopY))
            ctx.addLine(to: CGPoint(x: 9.0, y: standBottomY))
            ctx.move(to: CGPoint(x: 9.0 - baseHalfWidth, y: baseY))
            ctx.addLine(to: CGPoint(x: 9.0 + baseHalfWidth, y: baseY))
            ctx.strokePath()

            // 2. 按状态绘制屏幕内部克制单色符号
            switch state {
            case .online:
                // 在线态保持极简干净的纯单色显示器轮廓
                break

            case .partial:
                // 部分在线：一侧为单色实心圆点，另一侧为柔和空心圆
                let dotSize: CGFloat = 2.8
                let solidRect: CGRect
                let hollowRect: CGRect
                if isPortrait {
                    solidRect = CGRect(x: bezel.midX - dotSize * 0.5, y: bezel.midY + 0.75, width: dotSize, height: dotSize)
                    hollowRect = CGRect(x: bezel.midX - dotSize * 0.5, y: bezel.midY - 0.75 - dotSize, width: dotSize, height: dotSize)
                } else {
                    solidRect = CGRect(x: bezel.midX - 0.85 - dotSize, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)
                    hollowRect = CGRect(x: bezel.midX + 0.85, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)
                }

                ctx.setFillColor(primaryColor)
                ctx.fillEllipse(in: solidRect)

                ctx.setStrokeColor(mutedColor)
                ctx.setLineWidth(1.2)
                ctx.strokeEllipse(in: hollowRect.insetBy(dx: 0.25, dy: 0.25))

            case .offline:
                // 离线：克制单色斜杠穿透显示器（带细微镂空间隙保持可读）
                ctx.saveGState()
                ctx.setBlendMode(.clear)
                ctx.setLineWidth(3.2)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()
                ctx.restoreGState()

                ctx.setStrokeColor(primaryColor)
                ctx.setLineWidth(1.55)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()

            case .unconfigured:
                // 未配置：克制单色问号
                let cx = bezel.midX
                let cy = bezel.midY
                ctx.setFillColor(primaryColor)
                ctx.setStrokeColor(primaryColor)
                ctx.fillEllipse(in: CGRect(x: cx - 0.85, y: cy - 3.05, width: 1.7, height: 1.7))
                ctx.setLineWidth(1.35)
                ctx.move(to: CGPoint(x: cx - 1.3, y: cy + 1.45))
                ctx.addQuadCurve(to: CGPoint(x: cx + 1.3, y: cy + 1.25), control: CGPoint(x: cx + 0.1, y: cy + 2.85))
                ctx.addQuadCurve(to: CGPoint(x: cx, y: cy - 0.55), control: CGPoint(x: cx + 1.2, y: cy + 0.05))
                ctx.strokePath()

            case .adbMissing:
                // 缺少 adb：克制单色感叹号
                let cx = bezel.midX
                let cy = bezel.midY
                ctx.setFillColor(primaryColor)
                ctx.setStrokeColor(primaryColor)
                ctx.setLineWidth(1.5)
                ctx.move(to: CGPoint(x: cx, y: cy + 2.45))
                ctx.addLine(to: CGPoint(x: cx, y: cy - 0.65))
                ctx.strokePath()
                ctx.fillEllipse(in: CGRect(x: cx - 0.85, y: cy - 3.05, width: 1.7, height: 1.7))
            }

            return true
        }
        image.isTemplate = true
        return image
    }
}
