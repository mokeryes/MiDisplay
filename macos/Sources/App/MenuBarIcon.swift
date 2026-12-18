import AppKit
import CoreGraphics
import SwiftUI

enum MenuBarVisualState: Equatable {
    case online
    case partial
    case offline
    case unconfigured
    case adbMissing
}

/// 矢量绘制的 MiDisplay macOS 单色菜单栏模板图标（18×18 pt）：
/// - 采用 `isTemplate = true` 纯单色模板绘制，零色彩 / 零渐变，由 macOS 自动适配深浅菜单栏与非活跃屏幕调暗；
/// - 使用连续超椭圆圆角（`.continuous`）与 0.5 pt 视网膜像素对齐网格，保证 1x / 2x 锐利清晰；
/// - 统一使用经典横向宽屏显示器造型（已弃用竖向图标造型）；
/// - 全部 5 种状态（online / partial / offline / unconfigured / adbMissing）通过单色透明度层级与几何符号清晰区分。
enum MenuBarIcon {
    static func image(
        for state: MenuBarVisualState,
        isPortrait _: Bool = false,
        transferProgress: Double? = nil,
        kvmCrossingActive: Bool = false,
        kvmArrowVisible: Bool = true
    ) -> NSImage {
        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size, flipped: false) { _ in
            guard let ctx = NSGraphicsContext.current?.cgContext else { return false }
            ctx.setAllowsAntialiasing(true)
            ctx.setShouldAntialias(true)
            ctx.setLineCap(.round)
            ctx.setLineJoin(.round)

            let primaryColor = NSColor.black.cgColor
            let mutedColor = NSColor.black.withAlphaComponent(0.55).cgColor
            let isActiveState = (state == .online || state == .partial)
            // 优先级：1. 文件传输进度条 > 2. 跨屏激活态（强制全不透明 primary 外框） > 3. 常规状态
            let frameColor = (transferProgress != nil || kvmCrossingActive || isActiveState) ? primaryColor : mutedColor

            // 统一横向显示器光学对齐几何（CoreGraphics 原点在左下；关键边线对齐 0.5 pt 网格）
            let bezel = CGRect(x: 1.5, y: 5.0, width: 15.0, height: 10.0)
            let cornerRadius: CGFloat = 2.25
            let baseY: CGFloat = 2.5
            let baseHalfWidth: CGFloat = 3.5

            let centerX: CGFloat = 9.0
            let standTopY = bezel.minY

            // 1. 绘制连续圆角显示器外框与居中立柱底座（纯单色模板，由系统原生着色）
            ctx.setStrokeColor(frameColor)
            ctx.setFillColor(frameColor)
            let bezelPath = Path(roundedRect: bezel, cornerRadius: cornerRadius, style: .continuous).cgPath
            ctx.addPath(bezelPath)
            ctx.setLineWidth(1.5)
            ctx.strokePath()

            ctx.move(to: CGPoint(x: centerX, y: standTopY))
            ctx.addLine(to: CGPoint(x: centerX, y: baseY))
            ctx.move(to: CGPoint(x: centerX - baseHalfWidth, y: baseY))
            ctx.addLine(to: CGPoint(x: centerX + baseHalfWidth, y: baseY))
            ctx.strokePath()

            // 2. 按优先级绘制屏幕内部克制单色符号：1. 传输进度条 > 2. 跨屏激活 ↔ > 3. 常规显示状态
            if let progress = transferProgress {
                let clamped = min(max(progress, 0.08), 1.0)
                let trackRect = CGRect(x: bezel.minX + 2.5, y: bezel.midY - 1.25, width: bezel.width - 5.0, height: 2.5)
                let trackPath = Path(roundedRect: trackRect, cornerRadius: 1.25, style: .continuous).cgPath
                ctx.setFillColor(NSColor.black.withAlphaComponent(0.28).cgColor)
                ctx.addPath(trackPath)
                ctx.fillPath()

                let fillWidth = max(2.5, trackRect.width * CGFloat(clamped))
                let fillRect = CGRect(x: trackRect.minX, y: trackRect.minY, width: fillWidth, height: trackRect.height)
                let fillPath = Path(roundedRect: fillRect, cornerRadius: 1.25, style: .continuous).cgPath
                ctx.setFillColor(primaryColor)
                ctx.addPath(fillPath)
                ctx.fillPath()
            } else if kvmCrossingActive {
                // 跨屏激活态：外框常亮稳定，内屏居中高对比单行单色双向箭头 ↔ 按闪烁帧显隐（对齐 0.5pt 像素网格）
                if kvmArrowVisible {
                    let midY: CGFloat = 10.0
                    let leftX: CGFloat = 4.5
                    let rightX: CGFloat = 13.5
                    let wing: CGFloat = 2.0

                    ctx.setStrokeColor(primaryColor)
                    ctx.setLineWidth(1.35)
                    ctx.setLineCap(.round)
                    ctx.setLineJoin(.round)

                    // 主轴
                    ctx.move(to: CGPoint(x: leftX, y: midY))
                    ctx.addLine(to: CGPoint(x: rightX, y: midY))
                    // 左侧 45° 翼展
                    ctx.move(to: CGPoint(x: leftX + wing, y: midY + wing))
                    ctx.addLine(to: CGPoint(x: leftX, y: midY))
                    ctx.addLine(to: CGPoint(x: leftX + wing, y: midY - wing))
                    // 右侧 45° 翼展
                    ctx.move(to: CGPoint(x: rightX - wing, y: midY + wing))
                    ctx.addLine(to: CGPoint(x: rightX, y: midY))
                    ctx.addLine(to: CGPoint(x: rightX - wing, y: midY - wing))
                    ctx.strokePath()
                }
            } else {
                switch state {
            case .online:
                // 在线态：保持极简纯净的单色显示器轮廓
                break

            case .partial:
                // 部分在线：一颗实心主点 + 一颗柔和空心环，表达多屏部分就绪
                let dotSize: CGFloat = 2.6
                let solidRect = CGRect(x: bezel.midX - 0.9 - dotSize, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)
                let hollowRect = CGRect(x: bezel.midX + 0.9, y: bezel.midY - dotSize * 0.5, width: dotSize, height: dotSize)

                ctx.setFillColor(primaryColor)
                ctx.fillEllipse(in: solidRect)

                ctx.setStrokeColor(mutedColor)
                ctx.setLineWidth(1.2)
                ctx.strokeEllipse(in: hollowRect.insetBy(dx: 0.25, dy: 0.25))

            case .offline:
                // 离线：单色斜杠穿透显示器（带细微镂空间隙以保持轮廓可读）
                ctx.saveGState()
                ctx.setBlendMode(.clear)
                ctx.setLineWidth(3.0)
                ctx.move(to: CGPoint(x: 3.0, y: 3.0))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.0))
                ctx.strokePath()
                ctx.restoreGState()

                ctx.setStrokeColor(primaryColor)
                ctx.setLineWidth(1.5)
                ctx.move(to: CGPoint(x: 3.0, y: 3.0))
                ctx.addLine(to: CGPoint(x: 15.0, y: 15.0))
                ctx.strokePath()

            case .unconfigured:
                // 未配置：居中克制单色问号
                let cx = bezel.midX
                let cy = bezel.midY
                ctx.setFillColor(primaryColor)
                ctx.setStrokeColor(primaryColor)
                ctx.fillEllipse(in: CGRect(x: cx - 0.85, y: cy - 3.0, width: 1.7, height: 1.7))
                ctx.setLineWidth(1.35)
                ctx.move(to: CGPoint(x: cx - 1.3, y: cy + 1.4))
                ctx.addQuadCurve(to: CGPoint(x: cx + 1.3, y: cy + 1.2), control: CGPoint(x: cx + 0.1, y: cy + 2.8))
                ctx.addQuadCurve(to: CGPoint(x: cx, y: cy - 0.55), control: CGPoint(x: cx + 1.2, y: cy + 0.05))
                ctx.strokePath()

            case .adbMissing:
                // 缺少 adb：居中克制单色感叹号
                let cx = bezel.midX
                let cy = bezel.midY
                ctx.setFillColor(primaryColor)
                ctx.setStrokeColor(primaryColor)
                ctx.setLineWidth(1.5)
                ctx.move(to: CGPoint(x: cx, y: cy + 2.5))
                ctx.addLine(to: CGPoint(x: cx, y: cy - 0.6))
                ctx.strokePath()
                ctx.fillEllipse(in: CGRect(x: cx - 0.85, y: cy - 3.0, width: 1.7, height: 1.7))
                }
            }

            return true
        }
        image.isTemplate = true
        return image
    }
}
