import AppKit
import CoreGraphics

enum MenuBarVisualState: Equatable {
    case online
    case partial
    case offline
    case unconfigured
    case adbMissing
}

/// 矢量绘制的 macOS 菜单栏模板图标（18×18pt，自动适配浅色/深色菜单栏，彻底避免缺失 SF Symbol 问题）
enum MenuBarIcon {
    static func image(for state: MenuBarVisualState) -> NSImage {
        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size, flipped: false) { rect in
            guard let ctx = NSGraphicsContext.current?.cgContext else { return false }
            ctx.setAllowsAntialiasing(true)
            ctx.setShouldAntialias(true)

            let color = NSColor.labelColor.cgColor
            ctx.setStrokeColor(color)
            ctx.setFillColor(color)
            ctx.setLineCap(.round)
            ctx.setLineJoin(.round)

            // 显示器外框 + 底座（CoreGraphics 原点在左下）
            let bezel = CGRect(x: 1.75, y: 5.25, width: 14.5, height: 9.75)
            let bezelPath = CGPath(roundedRect: bezel, cornerWidth: 2.2, cornerHeight: 2.2, transform: nil)
            ctx.addPath(bezelPath)
            ctx.setLineWidth(1.5)
            ctx.strokePath()

            // 支架与底座
            ctx.move(to: CGPoint(x: 9.0, y: 5.0))
            ctx.addLine(to: CGPoint(x: 9.0, y: 2.75))
            ctx.move(to: CGPoint(x: 5.75, y: 2.5))
            ctx.addLine(to: CGPoint(x: 12.25, y: 2.5))
            ctx.strokePath()

            switch state {
            case .online:
                // 屏幕内简洁双向切换指示（呼应 Dock 图标）
                ctx.setLineWidth(1.25)
                ctx.move(to: CGPoint(x: 6.2, y: 11.4))
                ctx.addLine(to: CGPoint(x: 11.8, y: 11.4))
                ctx.move(to: CGPoint(x: 10.3, y: 12.6))
                ctx.addLine(to: CGPoint(x: 11.8, y: 11.4))
                ctx.addLine(to: CGPoint(x: 10.3, y: 10.2))

                ctx.move(to: CGPoint(x: 11.8, y: 8.6))
                ctx.addLine(to: CGPoint(x: 6.2, y: 8.6))
                ctx.move(to: CGPoint(x: 7.7, y: 9.8))
                ctx.addLine(to: CGPoint(x: 6.2, y: 8.6))
                ctx.addLine(to: CGPoint(x: 7.7, y: 7.4))
                ctx.strokePath()

            case .partial:
                // 部分显示器在线：屏幕内两个圆点（实心 + 空心）
                ctx.fillEllipse(in: CGRect(x: 5.4, y: 8.85, width: 2.6, height: 2.6))
                ctx.setLineWidth(1.2)
                ctx.strokeEllipse(in: CGRect(x: 10.0, y: 8.85, width: 2.6, height: 2.6))

            case .offline:
                // 离线：清晰斜杠穿透显示器（带细微间隙保持可读）
                ctx.saveGState()
                ctx.setBlendMode(.clear)
                ctx.setLineWidth(3.2)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()
                ctx.restoreGState()

                ctx.setStrokeColor(color)
                ctx.setLineWidth(1.6)
                ctx.move(to: CGPoint(x: 3.0, y: 3.4))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.4))
                ctx.strokePath()

            case .unconfigured:
                // 未配置：屏幕内问号圆点
                ctx.fillEllipse(in: CGRect(x: 8.15, y: 7.1, width: 1.7, height: 1.7))
                ctx.setLineWidth(1.35)
                ctx.move(to: CGPoint(x: 7.7, y: 11.6))
                ctx.addQuadCurve(to: CGPoint(x: 10.3, y: 11.4), control: CGPoint(x: 9.1, y: 13.0))
                ctx.addQuadCurve(to: CGPoint(x: 9.0, y: 9.6), control: CGPoint(x: 10.2, y: 10.2))
                ctx.strokePath()

            case .adbMissing:
                // 缺少 adb：屏幕内感叹号
                ctx.setLineWidth(1.5)
                ctx.move(to: CGPoint(x: 9.0, y: 12.6))
                ctx.addLine(to: CGPoint(x: 9.0, y: 9.5))
                ctx.strokePath()
                ctx.fillEllipse(in: CGRect(x: 8.15, y: 7.1, width: 1.7, height: 1.7))
            }

            return true
        }
        image.isTemplate = true
        return image
    }
}
