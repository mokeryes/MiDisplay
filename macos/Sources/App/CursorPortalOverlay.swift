import AppKit
import CoreGraphics
import Foundation
import QuartzCore

// MARK: - 零延迟点击穿透视觉反馈：跨设备拖拽随行徽标 + 方案 C 冰川青窄带近边辉光

private final class ClickThroughPortalPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        frameRect
    }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        isFloatingPanel = true
        level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 1)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        ignoresMouseEvents = true
        hidesOnDeactivate = false
        canHide = false
        worksWhenModal = true
        isReleasedWhenClosed = false
        animationBehavior = .none
        collectionBehavior = [
            .canJoinAllSpaces,
            .stationary,
            .ignoresCycle,
            .fullScreenAuxiliary,
        ]
        unregisterDraggedTypes()
    }
}

// MARK: - 1. 跨设备文件拖拽随行徽标（纯 CoreGraphics 绘制，支持 120/160Hz 零延迟跟随；常态不显示跟手药丸）

private final class CursorPortalHaloView: NSView {
    enum Style: Equatable {
        case armedDrag(iconKind: DragFileIconKind, itemCount: Int)
        case armedDragUnsupported

        var isDragStyle: Bool { true }
    }

    var style: Style = .armedDrag(iconKind: .generic, itemCount: 1) {
        didSet {
            if style != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.isOpaque = false
        layer?.backgroundColor = NSColor.clear.cgColor
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    // DESIGN.md 严格单色 Liquid Glass 色板（严禁使用蓝色与 Emoji）
    private static let obsidianFill = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.86)
    private static let specularRim = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.18)
    private static let outerHairline = NSColor(srgbRed: 0.0, green: 0.0, blue: 0.0, alpha: 0.42)
    private static let dividerHairline = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.14)
    private static let badgeFill = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.13)
    private static let glacierTealDot = NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0)
    private static let glacierTealGlow = NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.55)
    private static let inkLight = NSColor(srgbRed: 244.0 / 255.0, green: 244.0 / 255.0, blue: 247.0 / 255.0, alpha: 0.96)
    private static let titaniumLight = NSColor(srgbRed: 184.0 / 255.0, green: 184.0 / 255.0, blue: 192.0 / 255.0, alpha: 0.88)

    func preferredSize() -> NSSize {
        switch style {
        case .armedDrag(let iconKind, let itemCount):
            let showCountBadge = (iconKind == .multi || itemCount > 1)
            if showCountBadge {
                let badgeText = Self.formatDragCountBadge(itemCount)
                let textWidth = (badgeText as NSString).size(withAttributes: Self.countBadgeAttributes()).width
                let badgeWidth = ceil(max(22, textWidth + 9))
                // 左侧信号点+⇄+分隔线+16×16图标(63pt) + 间距(5) + 角标 + 右边距(9) + 外阴影边距(10)
                let pillWidth = 63 + 5 + badgeWidth + 9
                return NSSize(width: ceil(pillWidth + 10), height: 38)
            }
            // 左侧信号点+⇄+分隔线+16×16图标(63pt) + 右边距(11) + 外阴影边距(10)
            return NSSize(width: 84, height: 38)
        case .armedDragUnsupported:
            let text = "暂不支持云端项"
            let textWidth = (text as NSString).size(withAttributes: Self.labelAttributes(color: Self.titaniumLight)).width
            let pillWidth = ceil(max(114, 46 + textWidth + 12))
            return NSSize(width: pillWidth + 10, height: 36)
        }
    }

    private static func formatDragCountBadge(_ count: Int) -> String {
        let clamped = max(2, count)
        return clamped > 99 ? "×99+" : "×\(clamped)"
    }

    private static func labelAttributes(color: NSColor) -> [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 11, weight: .semibold),
            .foregroundColor: color,
        ]
    }

    private static func countBadgeAttributes() -> [NSAttributedString.Key: Any] {
        [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 10.5, weight: .semibold),
            .foregroundColor: Self.inkLight,
        ]
    }

    private static func pdfMicroAttributes() -> [NSAttributedString.Key: Any] {
        [
            .font: NSFont.monospacedSystemFont(ofSize: 5.0, weight: .bold),
            .foregroundColor: Self.obsidianFill,
        ]
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let inset: CGFloat = 5
        let pillRect = bounds.insetBy(dx: inset, dy: inset)
        let cornerRadius = pillRect.height / 2.0
        let pillPath = CGPath(roundedRect: pillRect, cornerWidth: cornerRadius, cornerHeight: cornerRadius, transform: nil)

        // 柔和阴影增强浅色桌面上的对比度
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -2), blur: 6, color: NSColor.black.withAlphaComponent(0.32).cgColor)
        ctx.addPath(pillPath)
        ctx.setFillColor(Self.obsidianFill.cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 外缘极细暗边 + 内缘 1pt 镜面高光 Rim Light (#FFFFFF @ 18%)
        ctx.addPath(pillPath)
        ctx.setStrokeColor(Self.outerHairline.cgColor)
        ctx.setLineWidth(0.5)
        ctx.strokePath()

        let innerRimRect = pillRect.insetBy(dx: 0.75, dy: 0.75)
        let innerRimPath = CGPath(
            roundedRect: innerRimRect,
            cornerWidth: max(1, innerRimRect.height / 2.0),
            cornerHeight: max(1, innerRimRect.height / 2.0),
            transform: nil
        )
        ctx.addPath(innerRimPath)
        ctx.setStrokeColor(Self.specularRim.cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        let centerY = pillRect.midY
        switch style {
        case .armedDrag(let iconKind, let itemCount):
            // 1. 方案 C 冰川青信号点
            let dotCenter = CGPoint(x: pillRect.minX + 12.0, y: centerY)
            drawSignalDot(in: ctx, center: dotCenter, color: Self.glacierTealDot, glowColor: Self.glacierTealGlow)

            // 2. 紧凑单色矢量 ⇄ 跨屏箭头
            let glyphRect = CGRect(x: pillRect.minX + 20.0, y: centerY - 5.5, width: 16.0, height: 11.0)
            drawBidirectionalCrossingGlyph(in: ctx, rect: glyphRect, color: Self.titaniumLight)

            // 3. 1pt 垂直镜面微分割线
            let divX = pillRect.minX + 41.0
            ctx.saveGState()
            ctx.setStrokeColor(Self.dividerHairline.cgColor)
            ctx.setLineWidth(1.0)
            ctx.move(to: CGPoint(x: divX, y: centerY - 6.0))
            ctx.addLine(to: CGPoint(x: divX, y: centerY + 6.0))
            ctx.strokePath()
            ctx.restoreGState()

            // 4. 双端统一 16×16 纯 CoreGraphics 矢量文件图标（10 类全覆盖）
            let iconRect = CGRect(x: pillRect.minX + 47.0, y: centerY - 8.0, width: 16.0, height: 16.0)
            drawDragFileVectorIcon(iconKind, in: ctx, rect: iconRect)

            // 5. 多项目等宽数字角标（×N）
            if iconKind == .multi || itemCount > 1 {
                let badgeText = Self.formatDragCountBadge(itemCount)
                let attrs = Self.countBadgeAttributes()
                let attrStr = NSAttributedString(string: badgeText, attributes: attrs)
                let textSize = attrStr.size()
                let badgeWidth = ceil(max(22.0, textSize.width + 9.0))
                let badgeHeight: CGFloat = 16.0
                let badgeRect = CGRect(
                    x: iconRect.maxX + 5.0,
                    y: centerY - badgeHeight / 2.0,
                    width: badgeWidth,
                    height: badgeHeight
                )
                let badgePath = CGPath(
                    roundedRect: badgeRect,
                    cornerWidth: badgeHeight / 2.0,
                    cornerHeight: badgeHeight / 2.0,
                    transform: nil
                )
                ctx.saveGState()
                ctx.addPath(badgePath)
                ctx.setFillColor(Self.badgeFill.cgColor)
                ctx.fillPath()
                ctx.restoreGState()

                let textOrigin = CGPoint(
                    x: badgeRect.midX - textSize.width / 2.0,
                    y: badgeRect.midY - textSize.height / 2.0 - 0.5
                )
                attrStr.draw(at: textOrigin)
            }

        case .armedDragUnsupported:
            let dotCenter = CGPoint(x: pillRect.minX + 12.0, y: centerY)
            drawSignalDot(in: ctx, center: dotCenter, color: Self.titaniumLight)

            let glyphRect = CGRect(x: pillRect.minX + 20.0, y: centerY - 5.5, width: 16.0, height: 11.0)
            drawBidirectionalCrossingGlyph(in: ctx, rect: glyphRect, color: Self.titaniumLight)

            let divX = pillRect.minX + 40.5
            ctx.saveGState()
            ctx.setStrokeColor(Self.dividerHairline.cgColor)
            ctx.setLineWidth(1.0)
            ctx.move(to: CGPoint(x: divX, y: centerY - 5.5))
            ctx.addLine(to: CGPoint(x: divX, y: centerY + 5.5))
            ctx.strokePath()
            ctx.restoreGState()

            let attrs = Self.labelAttributes(color: Self.titaniumLight)
            let attrStr = NSAttributedString(string: "暂不支持云端项", attributes: attrs)
            let textSize = attrStr.size()
            attrStr.draw(at: CGPoint(x: divX + 6.0, y: centerY - textSize.height / 2.0 - 0.5))
        }
    }

    private func drawSignalDot(in ctx: CGContext, center: CGPoint, color: NSColor, glowColor: NSColor? = nil) {
        ctx.saveGState()
        // 柔和微光外圈
        let glowRadius: CGFloat = 5.5
        let glowRect = CGRect(x: center.x - glowRadius, y: center.y - glowRadius, width: glowRadius * 2, height: glowRadius * 2)
        if let glowColor {
            ctx.setFillColor(glowColor.withAlphaComponent(0.32).cgColor)
        } else {
            ctx.setFillColor(color.withAlphaComponent(0.28).cgColor)
        }
        ctx.fillEllipse(in: glowRect)

        // 核心信号点（冰川青态叠加 #2AA89A @ 0.55 柔和辉光）
        let coreRadius: CGFloat = 3.0
        let coreRect = CGRect(x: center.x - coreRadius, y: center.y - coreRadius, width: coreRadius * 2, height: coreRadius * 2)
        if let glowColor {
            ctx.setShadow(offset: .zero, blur: 4.5, color: glowColor.cgColor)
        }
        ctx.setFillColor(color.cgColor)
        ctx.fillEllipse(in: coreRect)
        ctx.restoreGState()
    }

    /// 手绘矢量 ⇄ 双向穿越符号（零 Emoji，高 DPI 下像素级锐利）
    private func drawBidirectionalCrossingGlyph(in ctx: CGContext, rect: CGRect, color: NSColor) {
        ctx.saveGState()
        ctx.setStrokeColor(color.cgColor)
        ctx.setLineWidth(1.45)
        ctx.setLineCap(.round)
        ctx.setLineJoin(.round)

        // 上箭头 ->（向右）
        let topY = rect.midY + 2.8
        let leftX = rect.minX + 1.5
        let rightX = rect.maxX - 1.5
        ctx.move(to: CGPoint(x: leftX, y: topY))
        ctx.addLine(to: CGPoint(x: rightX, y: topY))
        ctx.move(to: CGPoint(x: rightX - 3.2, y: topY + 2.6))
        ctx.addLine(to: CGPoint(x: rightX, y: topY))
        ctx.addLine(to: CGPoint(x: rightX - 3.2, y: topY - 2.6))

        // 下箭头 <-（向左）
        let botY = rect.midY - 2.8
        ctx.move(to: CGPoint(x: rightX, y: botY))
        ctx.addLine(to: CGPoint(x: leftX, y: botY))
        ctx.move(to: CGPoint(x: leftX + 3.2, y: botY + 2.6))
        ctx.addLine(to: CGPoint(x: leftX, y: botY))
        ctx.addLine(to: CGPoint(x: leftX + 3.2, y: botY - 2.6))

        ctx.strokePath()
        ctx.restoreGState()
    }

    // MARK: - 双端统一 10 类 16×16 纯 CoreGraphics 矢量图标（零蓝色、零 Emoji、零系统异构图标）

    private func drawDragFileVectorIcon(_ kind: DragFileIconKind, in ctx: CGContext, rect: CGRect) {
        ctx.saveGState()
        ctx.setStrokeColor(Self.inkLight.cgColor)
        ctx.setFillColor(Self.inkLight.cgColor)
        ctx.setLineWidth(1.25)
        ctx.setLineCap(.round)
        ctx.setLineJoin(.round)

        switch kind {
        case .folder:
            drawFolderIcon(in: ctx, rect: rect)
        case .multi:
            drawMultiStackIcon(in: ctx, rect: rect)
        case .image:
            drawImageIcon(in: ctx, rect: rect)
        case .video:
            drawVideoIcon(in: ctx, rect: rect)
        case .audio:
            drawAudioIcon(in: ctx, rect: rect)
        case .archive:
            drawArchiveIcon(in: ctx, rect: rect)
        case .pdf:
            drawPdfIcon(in: ctx, rect: rect)
        case .doc:
            drawDocIcon(in: ctx, rect: rect)
        case .code:
            drawCodeIcon(in: ctx, rect: rect)
        case .generic:
            drawGenericPageIcon(in: ctx, rect: rect)
        }
        ctx.restoreGState()
    }

    /// 1. folder：带顶舌的极简单色文件夹轮廓（Cocoa Y 向上）
    private func drawFolderIcon(in ctx: CGContext, rect: CGRect) {
        let minX = rect.minX + 1.0
        let maxX = rect.maxX - 1.0
        let minY = rect.minY + 2.0
        let maxY = rect.maxY - 2.0
        let tabRight = minX + 5.2
        let tabDropY = maxY - 2.2
        let r: CGFloat = 1.6

        let path = CGMutablePath()
        path.move(to: CGPoint(x: minX + r, y: minY))
        path.addLine(to: CGPoint(x: maxX - r, y: minY))
        path.addQuadCurve(to: CGPoint(x: maxX, y: minY + r), control: CGPoint(x: maxX, y: minY))
        path.addLine(to: CGPoint(x: maxX, y: tabDropY - r))
        path.addQuadCurve(to: CGPoint(x: maxX - r, y: tabDropY), control: CGPoint(x: maxX, y: tabDropY))
        path.addLine(to: CGPoint(x: tabRight + 1.4, y: tabDropY))
        path.addLine(to: CGPoint(x: tabRight, y: maxY))
        path.addLine(to: CGPoint(x: minX + r, y: maxY))
        path.addQuadCurve(to: CGPoint(x: minX, y: maxY - r), control: CGPoint(x: minX, y: maxY))
        path.addLine(to: CGPoint(x: minX, y: minY + r))
        path.addQuadCurve(to: CGPoint(x: minX + r, y: minY), control: CGPoint(x: minX, y: minY))
        path.closeSubpath()

        ctx.addPath(path)
        ctx.strokePath()
    }

    /// 2. multi：错落叠放双文档轮廓
    private func drawMultiStackIcon(in ctx: CGContext, rect: CGRect) {
        // 后层偏移纸张（低一阶亮度）
        ctx.saveGState()
        ctx.setStrokeColor(Self.titaniumLight.cgColor)
        ctx.setLineWidth(1.1)
        let backPath = CGMutablePath()
        backPath.move(to: CGPoint(x: rect.minX + 4.5, y: rect.maxY - 1.5))
        backPath.addLine(to: CGPoint(x: rect.maxX - 2.0, y: rect.maxY - 1.5))
        backPath.addLine(to: CGPoint(x: rect.maxX - 2.0, y: rect.minY + 4.0))
        ctx.addPath(backPath)
        ctx.strokePath()
        ctx.restoreGState()

        // 前层主文档
        let frontRect = CGRect(x: rect.minX + 1.5, y: rect.minY + 1.2, width: 9.8, height: 11.6)
        drawFoldedSheet(in: ctx, rect: frontRect, fold: 3.0)
    }

    /// 3. image：圆角画框 + 山峰折线 + 左上微太阳圆点
    private func drawImageIcon(in ctx: CGContext, rect: CGRect) {
        let frame = rect.insetBy(dx: 1.2, dy: 1.8)
        let framePath = CGPath(roundedRect: frame, cornerWidth: 2.0, cornerHeight: 2.0, transform: nil)
        ctx.addPath(framePath)
        ctx.strokePath()

        // 左上角太阳点
        let sunRect = CGRect(x: frame.minX + 2.5, y: frame.maxY - 4.8, width: 2.2, height: 2.2)
        ctx.fillEllipse(in: sunRect)

        // 山峰折线
        ctx.move(to: CGPoint(x: frame.minX + 1.5, y: frame.minY + 2.2))
        ctx.addLine(to: CGPoint(x: frame.minX + 5.2, y: frame.minY + 6.4))
        ctx.addLine(to: CGPoint(x: frame.minX + 8.0, y: frame.minY + 4.0))
        ctx.addLine(to: CGPoint(x: frame.minX + 10.4, y: frame.minY + 6.8))
        ctx.addLine(to: CGPoint(x: frame.maxX - 1.5, y: frame.minY + 2.2))
        ctx.strokePath()
    }

    /// 4. video：圆角影框 + 实心三角播放键
    private func drawVideoIcon(in ctx: CGContext, rect: CGRect) {
        let frame = rect.insetBy(dx: 1.2, dy: 2.2)
        let framePath = CGPath(roundedRect: frame, cornerWidth: 2.2, cornerHeight: 2.2, transform: nil)
        ctx.addPath(framePath)
        ctx.strokePath()

        let tri = CGMutablePath()
        tri.move(to: CGPoint(x: rect.midX - 1.8, y: rect.midY + 3.0))
        tri.addLine(to: CGPoint(x: rect.midX + 3.2, y: rect.midY))
        tri.addLine(to: CGPoint(x: rect.midX - 1.8, y: rect.midY - 3.0))
        tri.closeSubpath()
        ctx.addPath(tri)
        ctx.fillPath()
    }

    /// 5. audio：双连音符（音符头 + 符干 + 顶梁）
    private func drawAudioIcon(in ctx: CGContext, rect: CGRect) {
        // 两个音符头
        ctx.fillEllipse(in: CGRect(x: rect.minX + 2.2, y: rect.minY + 1.8, width: 3.6, height: 3.0))
        ctx.fillEllipse(in: CGRect(x: rect.maxX - 6.0, y: rect.minY + 3.0, width: 3.6, height: 3.0))

        // 符干 + 顶梁
        ctx.move(to: CGPoint(x: rect.minX + 5.3, y: rect.minY + 3.6))
        ctx.addLine(to: CGPoint(x: rect.minX + 5.3, y: rect.maxY - 2.6))
        ctx.addLine(to: CGPoint(x: rect.maxX - 2.9, y: rect.maxY - 1.4))
        ctx.addLine(to: CGPoint(x: rect.maxX - 2.9, y: rect.minY + 4.8))
        ctx.strokePath()
    }

    /// 6. archive：压缩包方盒 + 中轴拉链齿纹与拉头
    private func drawArchiveIcon(in ctx: CGContext, rect: CGRect) {
        let box = rect.insetBy(dx: 1.8, dy: 1.2)
        let boxPath = CGPath(roundedRect: box, cornerWidth: 2.0, cornerHeight: 2.0, transform: nil)
        ctx.addPath(boxPath)
        ctx.strokePath()

        // 中轴交错拉链齿
        ctx.setLineWidth(1.1)
        let midX = rect.midX
        for i in 0..<3 {
            let y = box.maxY - 2.6 - CGFloat(i) * 2.4
            let xOffset: CGFloat = (i % 2 == 0) ? -1.4 : 0.2
            ctx.move(to: CGPoint(x: midX + xOffset, y: y))
            ctx.addLine(to: CGPoint(x: midX + xOffset + 1.4, y: y))
        }
        ctx.strokePath()

        // 底部拉链滑块
        let slider = CGRect(x: midX - 1.6, y: box.minY + 2.0, width: 3.2, height: 2.8)
        let sliderPath = CGPath(roundedRect: slider, cornerWidth: 0.8, cornerHeight: 0.8, transform: nil)
        ctx.addPath(sliderPath)
        ctx.fillPath()
    }

    /// 7. pdf：折角文档 + 醒目单色反白 PDF 徽带
    private func drawPdfIcon(in ctx: CGContext, rect: CGRect) {
        let sheet = CGRect(x: rect.minX + 2.2, y: rect.minY + 1.0, width: 11.6, height: 14.0)
        drawFoldedSheet(in: ctx, rect: sheet, fold: 3.4)

        let band = CGRect(x: sheet.minX + 1.2, y: sheet.minY + 2.2, width: sheet.width - 2.4, height: 5.4)
        let bandPath = CGPath(roundedRect: band, cornerWidth: 1.2, cornerHeight: 1.2, transform: nil)
        ctx.addPath(bandPath)
        ctx.fillPath()

        let pdfStr = NSAttributedString(string: "PDF", attributes: Self.pdfMicroAttributes())
        let sz = pdfStr.size()
        pdfStr.draw(at: CGPoint(x: band.midX - sz.width / 2.0, y: band.midY - sz.height / 2.0))
    }

    /// 8. doc：折角文档 + 三行对齐正文短线
    private func drawDocIcon(in ctx: CGContext, rect: CGRect) {
        let sheet = CGRect(x: rect.minX + 2.2, y: rect.minY + 1.0, width: 11.6, height: 14.0)
        drawFoldedSheet(in: ctx, rect: sheet, fold: 3.4)

        ctx.setLineWidth(1.1)
        let left = sheet.minX + 2.4
        let right = sheet.maxX - 2.4
        let ys: [CGFloat] = [sheet.minY + 8.0, sheet.minY + 5.6, sheet.minY + 3.2]
        for (idx, y) in ys.enumerated() {
            let lineEnd = (idx == 2) ? (right - 2.2) : right
            ctx.move(to: CGPoint(x: left, y: y))
            ctx.addLine(to: CGPoint(x: lineEnd, y: y))
        }
        ctx.strokePath()
    }

    /// 9. code：锐利单色 `< / >` 代码尖括号
    private func drawCodeIcon(in ctx: CGContext, rect: CGRect) {
        ctx.setLineWidth(1.35)
        let midY = rect.midY
        // 左尖括号 `<`
        ctx.move(to: CGPoint(x: rect.minX + 5.2, y: midY + 3.8))
        ctx.addLine(to: CGPoint(x: rect.minX + 1.6, y: midY))
        ctx.addLine(to: CGPoint(x: rect.minX + 5.2, y: midY - 3.8))

        // 右尖括号 `>`
        ctx.move(to: CGPoint(x: rect.maxX - 5.2, y: midY + 3.8))
        ctx.addLine(to: CGPoint(x: rect.maxX - 1.6, y: midY))
        ctx.addLine(to: CGPoint(x: rect.maxX - 5.2, y: midY - 3.8))

        // 中间斜杠 `/`
        ctx.move(to: CGPoint(x: rect.midX - 1.2, y: midY - 4.4))
        ctx.addLine(to: CGPoint(x: rect.midX + 1.2, y: midY + 4.4))
        ctx.strokePath()
    }

    /// 10. generic：纯净单色折角文件纸张
    private func drawGenericPageIcon(in ctx: CGContext, rect: CGRect) {
        let sheet = CGRect(x: rect.minX + 2.2, y: rect.minY + 1.0, width: 11.6, height: 14.0)
        drawFoldedSheet(in: ctx, rect: sheet, fold: 3.6)
    }

    private func drawFoldedSheet(in ctx: CGContext, rect: CGRect, fold: CGFloat) {
        let r: CGFloat = 1.4
        let path = CGMutablePath()
        path.move(to: CGPoint(x: rect.minX + r, y: rect.minY))
        path.addLine(to: CGPoint(x: rect.maxX - r, y: rect.minY))
        path.addQuadCurve(to: CGPoint(x: rect.maxX, y: rect.minY + r), control: CGPoint(x: rect.maxX, y: rect.minY))
        path.addLine(to: CGPoint(x: rect.maxX, y: rect.maxY - fold))
        path.addLine(to: CGPoint(x: rect.maxX - fold, y: rect.maxY))
        path.addLine(to: CGPoint(x: rect.minX + r, y: rect.maxY))
        path.addQuadCurve(to: CGPoint(x: rect.minX, y: rect.maxY - r), control: CGPoint(x: rect.minX, y: rect.maxY))
        path.addLine(to: CGPoint(x: rect.minX, y: rect.minY + r))
        path.addQuadCurve(to: CGPoint(x: rect.minX + r, y: rect.minY), control: CGPoint(x: rect.minX, y: rect.minY))
        path.closeSubpath()
        ctx.addPath(path)
        ctx.strokePath()

        // 折角内折线
        ctx.move(to: CGPoint(x: rect.maxX - fold, y: rect.maxY))
        ctx.addLine(to: CGPoint(x: rect.maxX - fold, y: rect.maxY - fold))
        ctx.addLine(to: CGPoint(x: rect.maxX, y: rect.maxY - fold))
        ctx.strokePath()
    }
}

// Both overlays slide three small compositor layers over a stationary strip.
// Only the strip's frame and opacity change on a new sample; neither the
// desktop-length ruler nor the window backing image follows the pointer.
@MainActor
final class EdgeSpotlight {
    enum Style { case portal, calibration, dragging }

    private let clip = CALayer()
    private let halo = CAGradientLayer()
    private let filament = CAGradientLayer()
    private let tip = CALayer()
    private let rail = CAGradientLayer()
    private var lastEdge: PeerScreenEdge?

    init() {
        let jade = NSColor(srgbRed: 0.21, green: 0.92, blue: 0.75, alpha: 1)
        let ice = NSColor(srgbRed: 0.94, green: 1, blue: 0.99, alpha: 1)
        let clear = jade.withAlphaComponent(0).cgColor
        clip.masksToBounds = true
        halo.type = .radial
        halo.startPoint = CGPoint(x: 0.5, y: 0.5)
        halo.endPoint = CGPoint(x: 1, y: 1)
        halo.colors = [0.85, 0.45, 0.13, 0.0].map { jade.withAlphaComponent($0).cgColor }
        halo.locations = [0, 0.2, 0.52, 1]
        filament.colors = [clear, jade.cgColor, ice.cgColor, ice.cgColor, jade.cgColor, clear]
        filament.locations = [0, 0.28, 0.47, 0.53, 0.72, 1]
        rail.colors = [clear, jade.cgColor, jade.cgColor, clear]
        rail.locations = [0, 0.08, 0.92, 1]
        rail.opacity = 0.24
        tip.backgroundColor = ice.cgColor
        tip.cornerRadius = 1.5
        clip.addSublayer(rail)
        clip.addSublayer(halo)
        clip.addSublayer(filament)
        clip.addSublayer(tip)
    }

    func hide() {
        guard clip.opacity != 0 else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        clip.opacity = 0
        CATransaction.commit()
    }

    func show(in view: NSView, edge: PeerScreenEdge, start: CGFloat, end: CGFloat,
              position: CGFloat, intensity: Double, style: Style) {
        guard let host = view.layer, end > start, intensity > 0 else { hide(); return }
        let vertical = edge.isVerticalBoundary
        let far = edge == .right || edge == .bottom
        let extent = vertical ? view.bounds.width : view.bounds.height
        let span = end - start
        let t = min(span, max(0, position - start)).rounded()
        let depth: CGFloat = style == .portal ? 46 : (style == .dragging ? 47 : 76)
        let length: CGFloat = style == .portal ? 168 : (style == .dragging ? 90 : 184)
        let core: CGFloat = style == .portal ? 112 : (style == .dragging ? 62 : 126)
        let thickness: CGFloat = style == .dragging ? 2 : 3
        func rect(_ inset: CGFloat, _ center: CGFloat, _ width: CGFloat, _ height: CGFloat) -> CGRect {
            let n = far ? extent - inset - width : inset
            let p = center - height / 2
            return vertical ? CGRect(x: n, y: p, width: width, height: height)
                            : CGRect(x: p, y: n, width: height, height: width)
        }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        defer { CATransaction.commit() }
        if clip.superlayer !== host { host.addSublayer(clip) }
        clip.frame = rect(0, (start + end) / 2, extent, span)
        if lastEdge != edge {
            lastEdge = edge
            let axis = vertical ? CGPoint(x: 0, y: 1) : CGPoint(x: 1, y: 0)
            for strip in [filament, rail] {
                strip.startPoint = .zero
                strip.endPoint = axis
            }
        }
        rail.isHidden = style != .portal
        rail.frame = rect(0, span / 2, 1, span)
        halo.frame = rect(-depth, t, depth * 2, length)
        filament.frame = rect(0, t, thickness, core)
        tip.frame = style == .portal ? rect(0, t, 4, 8) : rect(0, t, 18, 3)
        clip.opacity = Float(min(1, intensity))
    }
}

private final class EdgePortalSeamView: NSView {
    private let spotlight = EdgeSpotlight()
    override var isOpaque: Bool { false }
    override var isFlipped: Bool { true }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.isOpaque = false
        layer?.backgroundColor = NSColor.clear.cgColor
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    func highlight(edge: PeerScreenEdge, start: CGFloat, end: CGFloat, progress: Double) {
        spotlight.show(in: self, edge: edge, start: start, end: end,
                       position: start + CGFloat(progress) * (end - start), intensity: 1, style: .portal)
    }
}

// MARK: - 3. 统一控制器（窄带近边按需淡入淡出辉光 + 跨屏激活态文件拖拽随行徽标）

@MainActor
final class CursorPortalOverlayController {
    enum DragOverlayState: Equatable {
        case none
        case fileDrag(iconKind: DragFileIconKind, itemCount: Int)
        case unsupportedPromise
    }

    private var haloPanel: ClickThroughPortalPanel?
    private var haloView: CursorPortalHaloView?

    private var edgeGlowPanel: ClickThroughPortalPanel?
    private var edgeGlowView: EdgePortalSeamView?
    private var currentGlowState: SoftKvmEdgeGlowState = .hidden
    private var glowFadeGeneration: UInt64 = 0

    private var cachedMainDisplayHeight: CGFloat?
    private var cachedScreenFrames: [NSRect] = []
    private var hasLoadedScreenMetrics = false
    private var cachedReduceMotion: Bool?
    private var screenParametersObserver: NSObjectProtocol?
    private var accessibilityObserver: NSObjectProtocol?
    private var lastHaloOrigin: NSPoint?

    private(set) var currentMode: SoftKvmOverlayMode = .hidden
    private(set) var localDragOverlay: DragOverlayState = .none
    private(set) var remoteDragOverlay: DragOverlayState = .none

    var hasActiveRemoteDragOverlay: Bool {
        remoteDragOverlay != .none
    }

    var hasVisiblePanels: Bool {
        haloPanel?.isVisible == true || edgeGlowPanel?.isVisible == true
    }

    var hasActiveDragBadge: Bool {
        if case .fileDrag = remoteDragOverlay {
            return true
        }
        switch currentMode {
        case .armedLocal, .armedRemoteReturn:
            return localDragOverlay != .none
        case .hidden, .blockedNoPeerDisplay:
            return false
        }
    }

    init() {
        refreshScreenMetricsCache()
        refreshAccessibilityCache()
        screenParametersObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.handleScreenParametersChanged()
            }
        }
        accessibilityObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.accessibilityDisplayOptionsDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.refreshAccessibilityCache()
            }
        }
    }

    deinit {
        if let obs = screenParametersObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        if let obs = accessibilityObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(obs)
        }
    }

    private func handleScreenParametersChanged() {
        refreshScreenMetricsCache()
        if currentGlowState.isVisible {
            applyEdgeGlow(currentGlowState, immediateHide: false)
        }
        if hasActiveDragBadge, let pt = currentCursorCGPoint() {
            positionHalo(atCursorCGPoint: pt)
            haloPanel?.orderFrontRegardless()
        }
    }

    /// 源端本地拖拽文件探测完成后设置/清理拖拽浮标覆盖（仅在 `.armedLocal` 与受控端 `.armedRemoteReturn` 态点亮）。
    func setLocalDragOverlay(_ state: DragOverlayState, cursorCGPoint: CGPoint? = nil) {
        guard localDragOverlay != state else { return }
        localDragOverlay = state
        guard remoteDragOverlay == .none else { return }
        renderDragBadge(cursorCGPoint: cursorCGPoint)
    }

    /// 目标端收到 `0x2B DragSessionSync(enter)` 时点亮跨设备拖拽浮标（在 `ControlledByPeer` 全程跟随远端注入光标）。
    func showRemoteDragOverlay(iconKind: DragFileIconKind, itemCount: Int, cursorCGPoint: CGPoint) {
        remoteDragOverlay = .fileDrag(iconKind: iconKind, itemCount: itemCount)
        renderDragBadge(cursorCGPoint: cursorCGPoint)
    }

    /// 目标端收到 `0x2B(cancel)` / `0x2C(commit)` 或退出受控态时立即熄灭拖拽浮标。
    func clearRemoteDragOverlay(cursorCGPoint: CGPoint? = nil) {
        guard remoteDragOverlay != .none else { return }
        remoteDragOverlay = .none
        renderDragBadge(cursorCGPoint: cursorCGPoint)
    }

    /// 只有已确认的跨缝才保留上次光斑原位淡出。其他关闭路径立即清除。
    func apply(mode: SoftKvmOverlayMode, cursorCGPoint: CGPoint? = nil, departingTo peerKey: String? = nil) {
        currentMode = mode
        switch mode {
        case .hidden:
            if !hasVisiblePanels && !hasActiveDragBadge {
                currentGlowState = .hidden
                glowFadeGeneration &+= 1
                return
            }
            let fade = peerKey != nil && (!currentGlowState.isVisible || currentGlowState.seam?.peerDisplay.displayKey == peerKey)
            applyEdgeGlow(.hidden, immediateHide: !fade)
        case .blockedNoPeerDisplay:
            applyEdgeGlow(.hidden, immediateHide: true)
        case .armedLocal, .armedRemoteReturn:
            break
        }
        renderDragBadge(cursorCGPoint: cursorCGPoint)
    }

    func finishArrivalGlow(on seamId: String) {
        guard currentGlowState.isVisible else { return }
        applyEdgeGlow(.hidden, immediateHide: currentGlowState.seamId != seamId)
    }

    /// 窄带近边辉光按需更新：
    /// - `glow.isVisible == true`：仅点亮当前接近的那一条跨设备接缝，按 smoothstep `alpha` 平滑更新 `panel.alphaValue`；
    /// - `glow.isVisible == false`：`immediateHide == true`（过光门/切关闭）时瞬间 `orderOut(nil)` 无拖影；
    ///   常规离区时以约 `140ms` 平滑淡出至 `0` 并在 completion 立即 `orderOut(nil)`，非感应带内保持 `orderOut` 零合成开销。
    func applyEdgeGlow(_ glow: SoftKvmEdgeGlowState, immediateHide: Bool = false) {
        if glow.isVisible, let seam = glow.seam, glow.alpha > 0.001 {
            let wasHidden = !currentGlowState.isVisible
            glowFadeGeneration &+= 1
            currentGlowState = glow
            ensureEdgeGlowPanel()
            guard let panel = edgeGlowPanel, let view = edgeGlowView else { return }

            let (cocoaRect, seamStartOffset, seamEndOffset) = computeEdgeSeamGeometry(for: seam)
            let frameChanged = !framesNearlyEqual(panel.frame, cocoaRect)
            if frameChanged {
                panel.setFrame(cocoaRect, display: false)
                view.frame = NSRect(origin: .zero, size: cocoaRect.size)
            }
            view.highlight(edge: seam.localEdge, start: seamStartOffset, end: seamEndOffset, progress: glow.progress)

            let targetAlpha = CGFloat(min(max(glow.alpha, 0.0), 1.0))
            if wasHidden || panel.alphaValue != targetAlpha || !panel.isVisible {
                NSAnimationContext.beginGrouping()
                NSAnimationContext.current.duration = 0
                panel.animator().alphaValue = targetAlpha
                NSAnimationContext.endGrouping()
                panel.alphaValue = targetAlpha
            }
            if !panel.isVisible { panel.orderFrontRegardless() }
            return
        }

        // 避免重复隐藏帧重启动画。快速折返会递增 generation，取消旧的 orderOut。
        if !immediateHide && !currentGlowState.isVisible { return }
        let wasVisible = edgeGlowPanel?.isVisible == true
        currentGlowState = .hidden
        glowFadeGeneration &+= 1
        let expectedGen = glowFadeGeneration

        guard let panel = edgeGlowPanel, wasVisible else {
            edgeGlowPanel?.alphaValue = 0.0
            edgeGlowPanel?.orderOut(nil)
            return
        }

        if immediateHide || reduceMotionEnabled() {
            NSAnimationContext.beginGrouping()
            NSAnimationContext.current.duration = 0
            panel.animator().alphaValue = 0.0
            NSAnimationContext.endGrouping()
            panel.alphaValue = 0.0
            panel.orderOut(nil)
            return
        }

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.14
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            panel.animator().alphaValue = 0.0
        }, completionHandler: { [weak self, weak panel] in
            Task { @MainActor in
                guard let self, self.glowFadeGeneration == expectedGen else { return }
                panel?.orderOut(nil)
                panel?.alphaValue = 0.0
            }
        })
    }

    private func renderDragBadge(cursorCGPoint: CGPoint?) {
        let effectiveStyle: CursorPortalHaloView.Style?
        if case .fileDrag(let iconKind, let itemCount) = remoteDragOverlay {
            effectiveStyle = .armedDrag(iconKind: iconKind, itemCount: itemCount)
        } else {
            switch currentMode {
            case .armedLocal, .armedRemoteReturn:
                switch localDragOverlay {
                case .fileDrag(let iconKind, let itemCount):
                    effectiveStyle = .armedDrag(iconKind: iconKind, itemCount: itemCount)
                case .unsupportedPromise:
                    effectiveStyle = .armedDragUnsupported
                case .none:
                    effectiveStyle = nil
                }
            case .hidden, .blockedNoPeerDisplay:
                effectiveStyle = nil
            }
        }

        guard let style = effectiveStyle else {
            lastHaloOrigin = nil
            if haloPanel?.isVisible == true {
                haloPanel?.orderOut(nil)
            }
            return
        }

        ensureHaloPanel()
        haloView?.style = style
        resizeHaloPanel()
        if let pt = cursorCGPoint ?? currentCursorCGPoint() {
            positionHalo(atCursorCGPoint: pt)
        }
        haloView?.needsDisplay = true
        haloPanel?.orderFrontRegardless()
    }

    /// 高频光标移动热路径（仅在拖拽随行徽标可见时同步更新 panel 原点，无动画延迟，匹配 120/160Hz ProMotion）
    func updateCursorPosition(cgPoint: CGPoint) {
        guard hasActiveDragBadge, haloPanel?.isVisible == true else { return }
        positionHalo(atCursorCGPoint: cgPoint)
    }

    func hideAll() {
        currentMode = .hidden
        localDragOverlay = .none
        remoteDragOverlay = .none
        lastHaloOrigin = nil
        if haloPanel?.isVisible == true {
            haloPanel?.orderOut(nil)
        }
        applyEdgeGlow(.hidden, immediateHide: true)
    }

    // MARK: - 内部布局与坐标转换（CG 左上角 <-> Cocoa 左下角）

    private func ensureHaloPanel() {
        if haloPanel != nil { return }
        let view = CursorPortalHaloView(frame: NSRect(x: 0, y: 0, width: 84, height: 38))
        let panel = ClickThroughPortalPanel(contentRect: view.frame)
        panel.contentView = view
        haloPanel = panel
        haloView = view
    }

    private func ensureEdgeGlowPanel() {
        if edgeGlowPanel != nil { return }
        let view = EdgePortalSeamView(frame: NSRect(x: 0, y: 0, width: 46, height: 100))
        let panel = ClickThroughPortalPanel(contentRect: view.frame)
        panel.alphaValue = 0.0
        panel.contentView = view
        edgeGlowPanel = panel
        edgeGlowView = view
    }

    private func resizeHaloPanel() {
        guard let panel = haloPanel, let view = haloView else { return }
        let size = view.preferredSize()
        if panel.frame.size != size {
            panel.setFrame(NSRect(origin: panel.frame.origin, size: size), display: false)
            view.frame = NSRect(origin: .zero, size: size)
        }
        view.needsDisplay = true
    }

    private func positionHalo(atCursorCGPoint cgPoint: CGPoint) {
        guard let panel = haloPanel, let view = haloView else { return }
        let cocoaCursor = cgPointToCocoa(cgPoint)
        let size = panel.frame.size
        let screenFrame = screenFrameContaining(cocoaPoint: cocoaCursor)

        let computed = DragHaloPlacementPolicy.computeOrigin(
            cocoaCursor: cocoaCursor,
            haloSize: size,
            screenFrame: screenFrame,
            isDragStyle: view.style.isDragStyle
        )
        let nextOrigin = NSPoint(x: computed.x, y: computed.y)
        if lastHaloOrigin != nextOrigin {
            lastHaloOrigin = nextOrigin
            panel.setFrameOrigin(nextOrigin)
        }
    }

    private func computeEdgeSeamGeometry(for seam: SoftKvmResolvedSeam) -> (cocoaRect: NSRect, seamStartOffset: CGFloat, seamEndOffset: CGFloat) {
        let panelThickness: Double = 46.0
        let endPadding: Double = 6.0
        let disp = seam.localDisplay
        let rawStart = min(seam.localSeamStartPt, seam.localSeamEndPt)
        let rawEnd = max(seam.localSeamStartPt, seam.localSeamEndPt)

        let cgRect: CGRect
        let seamStartOffset: CGFloat
        let seamEndOffset: CGFloat

        switch seam.localEdge {
        case .right, .left:
            let edgeMin = disp.boundsY
            let edgeMax = disp.boundsY + max(disp.boundsH, 8.0)
            let clampedStart = min(max(rawStart, edgeMin), edgeMax)
            let clampedEnd = min(max(rawEnd, clampedStart + 2.0), edgeMax)
            let panelStart = max(edgeMin, clampedStart - endPadding)
            let panelEnd = min(edgeMax, clampedEnd + endPadding)
            let panelSpan = max(8.0, panelEnd - panelStart)
            let depth = min(panelThickness, max(8.0, disp.boundsW))
            let originX = (seam.localEdge == .right)
                ? (disp.boundsX + disp.boundsW - depth)
                : disp.boundsX
            cgRect = CGRect(x: originX, y: panelStart, width: depth, height: panelSpan)
            seamStartOffset = CGFloat(max(0.0, clampedStart - panelStart))
            seamEndOffset = CGFloat(min(panelSpan, max(clampedStart - panelStart + 2.0, clampedEnd - panelStart)))

        case .top, .bottom:
            let edgeMin = disp.boundsX
            let edgeMax = disp.boundsX + max(disp.boundsW, 8.0)
            let clampedStart = min(max(rawStart, edgeMin), edgeMax)
            let clampedEnd = min(max(rawEnd, clampedStart + 2.0), edgeMax)
            let panelStart = max(edgeMin, clampedStart - endPadding)
            let panelEnd = min(edgeMax, clampedEnd + endPadding)
            let panelSpan = max(8.0, panelEnd - panelStart)
            let depth = min(panelThickness, max(8.0, disp.boundsH))
            let originY = (seam.localEdge == .bottom)
                ? (disp.boundsY + disp.boundsH - depth)
                : disp.boundsY
            cgRect = CGRect(x: panelStart, y: originY, width: panelSpan, height: depth)
            seamStartOffset = CGFloat(max(0.0, clampedStart - panelStart))
            seamEndOffset = CGFloat(min(panelSpan, max(clampedStart - panelStart + 2.0, clampedEnd - panelStart)))
        }

        return (cgRectToCocoa(cgRect), seamStartOffset, seamEndOffset)
    }

    private func framesNearlyEqual(_ a: NSRect, _ b: NSRect) -> Bool {
        abs(a.origin.x - b.origin.x) < 0.5
            && abs(a.origin.y - b.origin.y) < 0.5
            && abs(a.size.width - b.size.width) < 0.5
            && abs(a.size.height - b.size.height) < 0.5
    }

    private func refreshScreenMetricsCache() {
        let screens = NSScreen.screens
        cachedScreenFrames = screens.map(\.frame)
        hasLoadedScreenMetrics = true
        if let primary = screens.first(where: { $0.frame.origin == .zero }), primary.frame.height > 0 {
            cachedMainDisplayHeight = primary.frame.height
            return
        }
        let bounds = CGDisplayBounds(CGMainDisplayID())
        if bounds.height > 0 {
            cachedMainDisplayHeight = bounds.height
        } else {
            cachedMainDisplayHeight = screens.first?.frame.height ?? 1080
        }
    }

    private func refreshAccessibilityCache() {
        cachedReduceMotion = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    }

    private func reduceMotionEnabled() -> Bool {
        if let cachedReduceMotion {
            return cachedReduceMotion
        }
        let value = NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
        cachedReduceMotion = value
        return value
    }

    private func mainDisplayHeightCG() -> CGFloat {
        if !hasLoadedScreenMetrics {
            refreshScreenMetricsCache()
        }
        if let cached = cachedMainDisplayHeight, cached > 0 {
            return cached
        }
        return 1080
    }

    private func cgPointToCocoa(_ pt: CGPoint) -> NSPoint {
        let mainH = mainDisplayHeightCG()
        return NSPoint(x: pt.x, y: mainH - pt.y)
    }

    private func cgRectToCocoa(_ rect: CGRect) -> NSRect {
        let mainH = mainDisplayHeightCG()
        return NSRect(
            x: rect.origin.x,
            y: mainH - (rect.origin.y + rect.size.height),
            width: rect.size.width,
            height: rect.size.height
        )
    }

    private func screenFrameContaining(cocoaPoint: NSPoint) -> NSRect? {
        if !hasLoadedScreenMetrics {
            refreshScreenMetricsCache()
        }
        return cachedScreenFrames.first(where: { NSMouseInRect(cocoaPoint, $0, false) })
            ?? cachedScreenFrames.first(where: { $0.origin == .zero })
            ?? cachedScreenFrames.first
    }

    private func currentCursorCGPoint() -> CGPoint? {
        CGEvent(source: nil)?.location
    }
}
