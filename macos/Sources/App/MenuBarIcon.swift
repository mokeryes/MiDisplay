import AppKit
import CoreGraphics

enum MenuBarVisualState: Equatable {
    case online
    case partial
    case offline
    case unconfigured
    case adbMissing
}

/// 矢量绘制的 MiDisplay macOS 菜单栏图标（18×18pt）：
/// - 采用 `isTemplate = false` + 动态 `NSColor.labelColor` / `NSColor.secondaryLabelColor` 绘制外框与底座，
///   在深色菜单栏下外框自动纯白、浅色菜单栏下自动深墨黑；
/// - 在线态在屏幕内点亮「左澎湃蓝（#1E6FFF / #26B8FF）+ 右小米活力橙（#FF6900）」双色活力内芯；
/// - 支持根据当前选中显示器方向切换横屏 / 底座朝下的竖屏造型。
enum MenuBarIcon {
    private static let hyperBlue = CGColor(red: 0x1E / 255.0, green: 0x6F / 255.0, blue: 1.0, alpha: 1.0)
    private static let hyperCyan = CGColor(red: 0x26 / 255.0, green: 0xB8 / 255.0, blue: 1.0, alpha: 1.0)
    private static let miOrange = CGColor(red: 1.0, green: 0x69 / 255.0, blue: 0.0, alpha: 1.0)
    private static let miAmber = CGColor(red: 1.0, green: 0x95 / 255.0, blue: 0.0, alpha: 1.0)

    static func image(for state: MenuBarVisualState, isPortrait: Bool = false) -> NSImage {
        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size, flipped: false) { _ in
            guard let ctx = NSGraphicsContext.current?.cgContext else { return false }
            ctx.setAllowsAntialiasing(true)
            ctx.setShouldAntialias(true)
            ctx.setLineCap(.round)
            ctx.setLineJoin(.round)

            let isActiveState = (state == .online || state == .partial)
            let frameColor = isActiveState
                ? NSColor.labelColor.cgColor
                : NSColor.secondaryLabelColor.cgColor
            let mutedColor = NSColor.secondaryLabelColor.cgColor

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

            // 1. 绘制显示器外框与支架底座（自适应深浅色菜单栏）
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

            // 2. 按状态绘制屏幕内部核心视觉
            let colorSpace = CGColorSpaceCreateDeviceRGB()

            switch state {
            case .online:
                // 屏幕内部点亮小米橙 × 澎湃蓝双色活力光带胶囊
                let pillRect: CGRect
                let startPoint: CGPoint
                let endPoint: CGPoint
                if isPortrait {
                    pillRect = CGRect(x: bezel.midX - 2.0, y: bezel.midY - 3.6, width: 4.0, height: 7.2)
                    startPoint = CGPoint(x: pillRect.midX, y: pillRect.maxY)
                    endPoint = CGPoint(x: pillRect.midX, y: pillRect.minY)
                } else {
                    pillRect = CGRect(x: bezel.midX - 4.85, y: bezel.midY - 2.05, width: 9.7, height: 4.1)
                    startPoint = CGPoint(x: pillRect.minX, y: pillRect.midY)
                    endPoint = CGPoint(x: pillRect.maxX, y: pillRect.midY)
                }
                let pillRadius = min(pillRect.width, pillRect.height) * 0.5
                let pillPath = CGPath(roundedRect: pillRect, cornerWidth: pillRadius, cornerHeight: pillRadius, transform: nil)

                ctx.saveGState()
                ctx.addPath(pillPath)
                ctx.clip()
                let colors = [hyperCyan, hyperBlue, miOrange, miAmber] as CFArray
                if let gradient = CGGradient(colorsSpace: colorSpace, colors: colors, locations: [0.0, 0.44, 0.56, 1.0]) {
                    ctx.drawLinearGradient(gradient, start: startPoint, end: endPoint, options: [])
                }
                ctx.restoreGState()

            case .partial:
                // 部分在线：一侧点亮澎湃蓝→小米橙实心状态点，另一侧为半透明空心圆
                let dotSize: CGFloat = 3.0
                let solidRect: CGRect
                let hollowRect: CGRect
                if isPortrait {
                    solidRect = CGRect(x: bezel.midX - dotSize * 0.5, y: bezel.midY + 0.7, width: dotSize, height: dotSize)
                    hollowRect = CGRect(x: bezel.midX - dotSize * 0.5, y: bezel.midY - 0.7 - dotSize, width: dotSize, height: dotSize)
                } else {
                    solidRect = CGRect(x: bezel.midX - 0.85 - dotSize, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)
                    hollowRect = CGRect(x: bezel.midX + 0.85, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)
                }

                ctx.saveGState()
                ctx.addEllipse(in: solidRect)
                ctx.clip()
                let dotColors = [hyperBlue, miOrange] as CFArray
                if let dotGrad = CGGradient(colorsSpace: colorSpace, colors: dotColors, locations: [0.0, 1.0]) {
                    ctx.drawLinearGradient(
                        dotGrad,
                        start: CGPoint(x: solidRect.minX, y: solidRect.maxY),
                        end: CGPoint(x: solidRect.maxX, y: solidRect.minY),
                        options: []
                    )
                }
                ctx.restoreGState()

                ctx.setStrokeColor(mutedColor)
                ctx.setLineWidth(1.2)
                ctx.strokeEllipse(in: hollowRect.insetBy(dx: 0.25, dy: 0.25))

            case .offline:
                // 离线：克制单色斜杠穿透显示器（带细微间隙保持可读）
                ctx.saveGState()
                ctx.setBlendMode(.clear)
                ctx.setLineWidth(3.2)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()
                ctx.restoreGState()

                ctx.setStrokeColor(mutedColor)
                ctx.setLineWidth(1.55)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()

            case .unconfigured:
                // 未配置：克制单色问号
                let cx = bezel.midX
                let cy = bezel.midY
                ctx.setFillColor(mutedColor)
                ctx.setStrokeColor(mutedColor)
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
                ctx.setFillColor(mutedColor)
                ctx.setStrokeColor(mutedColor)
                ctx.setLineWidth(1.5)
                ctx.move(to: CGPoint(x: cx, y: cy + 2.45))
                ctx.addLine(to: CGPoint(x: cx, y: cy - 0.65))
                ctx.strokePath()
                ctx.fillEllipse(in: CGRect(x: cx - 0.85, y: cy - 3.05, width: 1.7, height: 1.7))
            }

            return true
        }
        image.isTemplate = false
        return image
    }
}
