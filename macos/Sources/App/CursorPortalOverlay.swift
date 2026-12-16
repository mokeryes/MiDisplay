import AppKit
import CoreGraphics
import Foundation

// MARK: - Option 1 零延迟点击穿透视觉反馈：烟熏曜石光标门户光环 + 屏幕边界 2pt 翡翠绿物理重叠接缝

private final class ClickThroughPortalPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        level = .screenSaver
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        ignoresMouseEvents = true
        hidesOnDeactivate = false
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

// MARK: - 1. 跟随光标的烟熏曜石门户胶囊（纯 CoreGraphics 绘制，支持 120/160Hz 零延迟跟随）

private final class CursorPortalHaloView: NSView {
    enum Style: Equatable {
        case armed(edge: PeerScreenEdge, subtitle: String)
        case armedDrag(iconKind: DragFileIconKind, itemCount: Int)
        case armedDragUnsupported
        case blocked(reason: String)

        var isDragStyle: Bool {
            switch self {
            case .armedDrag, .armedDragUnsupported:
                return true
            case .armed, .blocked:
                return false
            }
        }
    }

    var style: Style = .armed(edge: .right, subtitle: "") {
        didSet {
            if style != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }

    // DESIGN.md 严格单色 Liquid Glass 色板（严禁使用蓝色与 Emoji）
    private static let obsidianFill = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.86)
    private static let specularRim = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.18)
    private static let outerHairline = NSColor(srgbRed: 0.0, green: 0.0, blue: 0.0, alpha: 0.42)
    private static let dividerHairline = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.14)
    private static let badgeFill = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.13)
    private static let jadeColor = NSColor(srgbRed: 26.0 / 255.0, green: 158.0 / 255.0, blue: 111.0 / 255.0, alpha: 1.0)
    private static let emberColor = NSColor(srgbRed: 217.0 / 255.0, green: 72.0 / 255.0, blue: 15.0 / 255.0, alpha: 1.0)
    private static let inkLight = NSColor(srgbRed: 244.0 / 255.0, green: 244.0 / 255.0, blue: 247.0 / 255.0, alpha: 0.96)
    private static let titaniumLight = NSColor(srgbRed: 184.0 / 255.0, green: 184.0 / 255.0, blue: 192.0 / 255.0, alpha: 0.88)

    func preferredSize() -> NSSize {
        switch style {
        case .armed:
            return NSSize(width: 68, height: 34)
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
        case .blocked(let reason):
            let textWidth = (reason as NSString).size(withAttributes: Self.labelAttributes(color: Self.inkLight)).width
            let pillWidth = ceil(max(78, 36 + textWidth + 14))
            return NSSize(width: pillWidth + 12, height: 34)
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
        case .armed:
            // Jade 翡翠绿微光信号点（面积严格 <= 2%）
            let dotCenter = CGPoint(x: pillRect.minX + 14.5, y: centerY)
            drawSignalDot(in: ctx, center: dotCenter, color: Self.jadeColor)

            // 锐利单色矢量 ⇄ 双向跨屏图标
            let glyphRect = CGRect(x: pillRect.minX + 25.5, y: centerY - 6.0, width: 20.0, height: 12.0)
            drawBidirectionalCrossingGlyph(in: ctx, rect: glyphRect, color: Self.inkLight)

        case .armedDrag(let iconKind, let itemCount):
            // 1. Jade 翡翠绿信号点
            let dotCenter = CGPoint(x: pillRect.minX + 12.0, y: centerY)
            drawSignalDot(in: ctx, center: dotCenter, color: Self.jadeColor)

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

        case .blocked(let reason):
            // Ember 暖赤信号点 + 锁形矢量提示 + 紧凑文字（如「无活跃屏」）
            let dotCenter = CGPoint(x: pillRect.minX + 13.5, y: centerY)
            drawSignalDot(in: ctx, center: dotCenter, color: Self.emberColor)

            let lockRect = CGRect(x: pillRect.minX + 21.5, y: centerY - 5.0, width: 9.0, height: 10.0)
            drawLockGlyph(in: ctx, rect: lockRect, color: Self.titaniumLight)

            let attrs = Self.labelAttributes(color: Self.inkLight)
            let attrStr = NSAttributedString(string: reason, attributes: attrs)
            let textSize = attrStr.size()
            let textOrigin = CGPoint(
                x: lockRect.maxX + 5.5,
                y: centerY - textSize.height / 2.0 - 0.5
            )
            attrStr.draw(at: textOrigin)
        }
    }

    private func drawSignalDot(in ctx: CGContext, center: CGPoint, color: NSColor) {
        ctx.saveGState()
        // 柔和微光外圈
        let glowRadius: CGFloat = 5.5
        let glowRect = CGRect(x: center.x - glowRadius, y: center.y - glowRadius, width: glowRadius * 2, height: glowRadius * 2)
        ctx.setFillColor(color.withAlphaComponent(0.28).cgColor)
        ctx.fillEllipse(in: glowRect)

        // 核心信号点
        let coreRadius: CGFloat = 3.0
        let coreRect = CGRect(x: center.x - coreRadius, y: center.y - coreRadius, width: coreRadius * 2, height: coreRadius * 2)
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

    /// 手绘极简锁形矢量图标（无活跃屏 / 不可穿越态）
    private func drawLockGlyph(in ctx: CGContext, rect: CGRect, color: NSColor) {
        ctx.saveGState()
        ctx.setStrokeColor(color.cgColor)
        ctx.setLineWidth(1.2)
        ctx.setLineCap(.round)
        ctx.setLineJoin(.round)

        // 锁体
        let bodyRect = CGRect(x: rect.minX + 0.5, y: rect.minY + 0.5, width: rect.width - 1.0, height: rect.height * 0.54)
        let bodyPath = CGPath(roundedRect: bodyRect, cornerWidth: 1.5, cornerHeight: 1.5, transform: nil)
        ctx.addPath(bodyPath)
        ctx.strokePath()

        // 锁环
        let arcCenter = CGPoint(x: rect.midX, y: bodyRect.maxY)
        ctx.addArc(center: arcCenter, radius: rect.width * 0.28, startAngle: 0, endAngle: .pi, clockwise: false)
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

// MARK: - 2. 屏幕边缘 2pt 翡翠绿物理重叠门户导轨（Edge Portal Seam）

private final class EdgePortalSeamView: NSView {
    var edge: PeerScreenEdge = .right {
        didSet {
            if edge != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }

    private static let jadeCore = NSColor(srgbRed: 26.0 / 255.0, green: 158.0 / 255.0, blue: 111.0 / 255.0, alpha: 0.96)
    private static let jadeGlow = NSColor(srgbRed: 26.0 / 255.0, green: 158.0 / 255.0, blue: 111.0 / 255.0, alpha: 0.36)
    private static let jadeSpec = NSColor(srgbRed: 185.0 / 255.0, green: 245.0 / 255.0, blue: 222.0 / 255.0, alpha: 0.65)

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)

        let railThickness: CGFloat = 2.0
        let glowThickness: CGFloat = 6.0

        let coreRect: CGRect
        let glowRect: CGRect
        let gradStart: CGPoint
        let gradEnd: CGPoint

        switch edge {
        case .right:
            coreRect = CGRect(x: bounds.maxX - railThickness, y: 0, width: railThickness, height: bounds.height)
            glowRect = CGRect(x: bounds.maxX - glowThickness, y: 0, width: glowThickness, height: bounds.height)
            gradStart = CGPoint(x: glowRect.maxX, y: 0)
            gradEnd = CGPoint(x: glowRect.minX, y: 0)
        case .left:
            coreRect = CGRect(x: 0, y: 0, width: railThickness, height: bounds.height)
            glowRect = CGRect(x: 0, y: 0, width: glowThickness, height: bounds.height)
            gradStart = CGPoint(x: glowRect.minX, y: 0)
            gradEnd = CGPoint(x: glowRect.maxX, y: 0)
        case .top:
            // Cocoa Y 向上，屏幕顶部即 bounds.maxY
            coreRect = CGRect(x: 0, y: bounds.maxY - railThickness, width: bounds.width, height: railThickness)
            glowRect = CGRect(x: 0, y: bounds.maxY - glowThickness, width: bounds.width, height: glowThickness)
            gradStart = CGPoint(x: 0, y: glowRect.maxY)
            gradEnd = CGPoint(x: 0, y: glowRect.minY)
        case .bottom:
            coreRect = CGRect(x: 0, y: 0, width: bounds.width, height: railThickness)
            glowRect = CGRect(x: 0, y: 0, width: bounds.width, height: glowThickness)
            gradStart = CGPoint(x: 0, y: glowRect.minY)
            gradEnd = CGPoint(x: 0, y: glowRect.maxY)
        }

        // 1. 柔和向内扩散的翡翠微光带
        if let space = CGColorSpace(name: CGColorSpace.sRGB),
           let gradient = CGGradient(
               colorsSpace: space,
               colors: [Self.jadeGlow.cgColor, NSColor.clear.cgColor] as CFArray,
               locations: [0.0, 1.0]
           ) {
            ctx.saveGState()
            ctx.clip(to: glowRect)
            ctx.drawLinearGradient(gradient, start: gradStart, end: gradEnd, options: [])
            ctx.restoreGState()
        }

        // 2. 紧贴物理屏幕边缘的 2pt 翡翠绿高清晰门户导轨
        let railRadius = min(1.0, min(coreRect.width, coreRect.height) / 2.0)
        let corePath = CGPath(roundedRect: coreRect, cornerWidth: railRadius, cornerHeight: railRadius, transform: nil)
        ctx.addPath(corePath)
        ctx.setFillColor(Self.jadeCore.cgColor)
        ctx.fillPath()

        // 3. 0.5pt 中心光学亮丝，提升高分辨率屏下的精致度
        let specRect: CGRect
        if edge.isVerticalBoundary {
            specRect = CGRect(x: coreRect.midX - 0.25, y: 2, width: 0.5, height: max(0, coreRect.height - 4))
        } else {
            specRect = CGRect(x: 2, y: coreRect.midY - 0.25, width: max(0, coreRect.width - 4), height: 0.5)
        }
        ctx.setFillColor(Self.jadeSpec.cgColor)
        ctx.fill(specRect)
    }
}

// MARK: - 3. 统一控制器（同步 120/160Hz 光标定位 + 屏幕重叠接缝渲染）

@MainActor
final class CursorPortalOverlayController {
    enum DragOverlayState: Equatable {
        case none
        case fileDrag(iconKind: DragFileIconKind, itemCount: Int)
        case unsupportedPromise
    }

    private var haloPanel: ClickThroughPortalPanel?
    private var haloView: CursorPortalHaloView?

    private var seamPanels: [(panel: ClickThroughPortalPanel, view: EdgePortalSeamView)] = []
    private var cachedMainDisplayHeight: CGFloat?
    private var lastHaloOrigin: NSPoint?

    private(set) var currentMode: SoftKvmOverlayMode = .hidden
    private(set) var localDragOverlay: DragOverlayState = .none
    private(set) var remoteDragOverlay: DragOverlayState = .none

    var hasActiveRemoteDragOverlay: Bool {
        remoteDragOverlay != .none
    }

    /// 源端本地拖拽文件探测完成后设置/清理拖拽浮标覆盖（仅在 `.armedLocal` 态点亮，不干扰常规跨屏或远端拖拽浮标）。
    func setLocalDragOverlay(_ state: DragOverlayState, cursorCGPoint: CGPoint? = nil) {
        guard localDragOverlay != state else { return }
        localDragOverlay = state
        guard remoteDragOverlay == .none else { return }
        if case .armedLocal = currentMode {
            renderEffectiveOverlay(cursorCGPoint: cursorCGPoint)
        }
    }

    /// 目标端收到 `0x2B DragSessionSync(enter)` 时点亮跨设备拖拽浮标（在 `ControlledByPeer` 全程跟随远端注入光标）。
    func showRemoteDragOverlay(iconKind: DragFileIconKind, itemCount: Int, cursorCGPoint: CGPoint) {
        remoteDragOverlay = .fileDrag(iconKind: iconKind, itemCount: itemCount)
        refreshMainDisplayHeight()
        renderEffectiveOverlay(cursorCGPoint: cursorCGPoint)
    }

    /// 目标端收到 `0x2B(cancel)` / `0x2C(commit)` 或退出受控态时立即熄灭拖拽浮标。
    func clearRemoteDragOverlay(cursorCGPoint: CGPoint? = nil) {
        guard remoteDragOverlay != .none else { return }
        remoteDragOverlay = .none
        renderEffectiveOverlay(cursorCGPoint: cursorCGPoint)
    }

    /// 根据状态机输出更新视觉模式（并在必要时同步定位到当前鼠标 CG 坐标）
    func apply(mode: SoftKvmOverlayMode, cursorCGPoint: CGPoint? = nil) {
        currentMode = mode
        refreshMainDisplayHeight()
        renderEffectiveOverlay(cursorCGPoint: cursorCGPoint)
    }

    private func renderEffectiveOverlay(cursorCGPoint: CGPoint?) {
        // 优先处理目标端（被控端）正在进行的跨设备文件拖拽浮标
        if case .fileDrag(let iconKind, let itemCount) = remoteDragOverlay {
            ensureHaloPanel()
            haloView?.style = .armedDrag(iconKind: iconKind, itemCount: itemCount)
            resizeHaloPanel()
            if let pt = cursorCGPoint ?? currentCursorCGPoint() {
                positionHalo(atCursorCGPoint: pt)
            }
            haloPanel?.orderFrontRegardless()

            switch currentMode {
            case .armedRemoteReturn(let seams, _), .armedLocal(let seams, _):
                showEdgeSeams(for: seams)
            case .hidden, .blockedNoPeerDisplay:
                hideSeams()
            }
            return
        }

        switch currentMode {
        case .hidden:
            lastHaloOrigin = nil
            if haloPanel?.isVisible == true {
                haloPanel?.orderOut(nil)
            }
            hideSeams()

        case .armedLocal(let seams, let peerHostName):
            ensureHaloPanel()
            switch localDragOverlay {
            case .fileDrag(let iconKind, let itemCount):
                haloView?.style = .armedDrag(iconKind: iconKind, itemCount: itemCount)
            case .unsupportedPromise:
                haloView?.style = .armedDragUnsupported
            case .none:
                haloView?.style = .armed(edge: seams.first?.localEdge ?? .right, subtitle: peerHostName)
            }
            resizeHaloPanel()
            if let pt = cursorCGPoint ?? currentCursorCGPoint() {
                positionHalo(atCursorCGPoint: pt)
            }
            haloPanel?.orderFrontRegardless()
            showEdgeSeams(for: seams)

        case .armedRemoteReturn(let seams, let peerHostName):
            ensureHaloPanel()
            haloView?.style = .armed(edge: seams.first?.localEdge ?? .right, subtitle: peerHostName)
            resizeHaloPanel()
            if let pt = cursorCGPoint ?? currentCursorCGPoint() {
                positionHalo(atCursorCGPoint: pt)
            }
            haloPanel?.orderFrontRegardless()
            showEdgeSeams(for: seams)

        case .blockedNoPeerDisplay(let reasonText):
            hideSeams()
            ensureHaloPanel()
            haloView?.style = .blocked(reason: reasonText)
            resizeHaloPanel()
            if let pt = cursorCGPoint ?? currentCursorCGPoint() {
                positionHalo(atCursorCGPoint: pt)
            }
            haloPanel?.orderFrontRegardless()
        }
    }

    /// 高频光标移动热路径（直接在事件回调中同步更新 panel 原点，无动画延迟，匹配 120/160Hz ProMotion）
    func updateCursorPosition(cgPoint: CGPoint) {
        guard (currentMode != .hidden || remoteDragOverlay != .none), haloPanel?.isVisible == true else { return }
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
        hideSeams()
    }

    // MARK: - 内部布局与坐标转换（CG 左上角 <-> Cocoa 左下角）

    private func ensureHaloPanel() {
        if haloPanel != nil { return }
        let view = CursorPortalHaloView(frame: NSRect(x: 0, y: 0, width: 68, height: 34))
        let panel = ClickThroughPortalPanel(contentRect: view.frame)
        panel.contentView = view
        haloPanel = panel
        haloView = view
    }

    private func resizeHaloPanel() {
        guard let panel = haloPanel, let view = haloView else { return }
        let size = view.preferredSize()
        if panel.frame.size != size {
            panel.setContentSize(size)
            view.frame = NSRect(origin: .zero, size: size)
        }
        view.needsDisplay = true
    }

    private func positionHalo(atCursorCGPoint cgPoint: CGPoint) {
        guard let panel = haloPanel, let view = haloView else { return }
        let cocoaCursor = cgPointToCocoa(cgPoint)
        let size = panel.frame.size
        let screenFrame = screenContaining(cocoaPoint: cocoaCursor)?.frame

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

    private func showEdgeSeams(for seams: [SoftKvmResolvedSeam]) {
        while seamPanels.count < seams.count {
            let view = EdgePortalSeamView(frame: NSRect(x: 0, y: 0, width: 8, height: 100))
            let panel = ClickThroughPortalPanel(contentRect: view.frame)
            panel.contentView = view
            seamPanels.append((panel: panel, view: view))
        }

        let panelThickness: CGFloat = 8.0
        for (idx, seam) in seams.enumerated() {
            let entry = seamPanels[idx]
            let disp = seam.localDisplay
            let startPt = min(seam.localSeamStartPt, seam.localSeamEndPt)
            let endPt = max(seam.localSeamStartPt, seam.localSeamEndPt)
            let span = max(8.0, endPt - startPt)

            let cgRect: CGRect
            switch seam.localEdge {
            case .right:
                cgRect = CGRect(
                    x: disp.boundsX + disp.boundsW - Double(panelThickness),
                    y: startPt,
                    width: Double(panelThickness),
                    height: span
                )
            case .left:
                cgRect = CGRect(
                    x: disp.boundsX,
                    y: startPt,
                    width: Double(panelThickness),
                    height: span
                )
            case .top:
                cgRect = CGRect(
                    x: startPt,
                    y: disp.boundsY,
                    width: span,
                    height: Double(panelThickness)
                )
            case .bottom:
                cgRect = CGRect(
                    x: startPt,
                    y: disp.boundsY + disp.boundsH - Double(panelThickness),
                    width: span,
                    height: Double(panelThickness)
                )
            }

            let cocoaRect = cgRectToCocoa(cgRect)
            entry.view.edge = seam.localEdge
            entry.panel.setFrame(cocoaRect, display: true)
            entry.view.frame = NSRect(origin: .zero, size: cocoaRect.size)
            entry.view.needsDisplay = true
            entry.panel.orderFrontRegardless()
        }

        if seamPanels.count > seams.count {
            for idx in seams.count..<seamPanels.count {
                seamPanels[idx].panel.orderOut(nil)
            }
        }
    }

    private func hideSeams() {
        for entry in seamPanels where entry.panel.isVisible {
            entry.panel.orderOut(nil)
        }
    }

    private func refreshMainDisplayHeight() {
        let bounds = CGDisplayBounds(CGMainDisplayID())
        if bounds.height > 0 {
            cachedMainDisplayHeight = bounds.height
        } else {
            cachedMainDisplayHeight = NSScreen.screens.first(where: { $0.frame.origin == .zero })?.frame.height ?? 1080
        }
    }

    private func mainDisplayHeightCG() -> CGFloat {
        if let cached = cachedMainDisplayHeight, cached > 0 {
            return cached
        }
        refreshMainDisplayHeight()
        return cachedMainDisplayHeight ?? 1080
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

    private func screenContaining(cocoaPoint: NSPoint) -> NSScreen? {
        NSScreen.screens.first(where: { NSMouseInRect(cocoaPoint, $0.frame, false) }) ?? NSScreen.main
    }

    private func currentCursorCGPoint() -> CGPoint? {
        CGEvent(source: nil)?.location
    }
}
