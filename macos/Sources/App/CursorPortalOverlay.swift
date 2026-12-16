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
    }
}

// MARK: - 1. 跟随光标的烟熏曜石门户胶囊（纯 CoreGraphics 绘制，支持 120/160Hz 零延迟跟随）

private final class CursorPortalHaloView: NSView {
    enum Style: Equatable {
        case armed(edge: PeerScreenEdge, subtitle: String)
        case blocked(reason: String)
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
    private static let jadeColor = NSColor(srgbRed: 26.0 / 255.0, green: 158.0 / 255.0, blue: 111.0 / 255.0, alpha: 1.0)
    private static let emberColor = NSColor(srgbRed: 217.0 / 255.0, green: 72.0 / 255.0, blue: 15.0 / 255.0, alpha: 1.0)
    private static let inkLight = NSColor(srgbRed: 244.0 / 255.0, green: 244.0 / 255.0, blue: 247.0 / 255.0, alpha: 0.96)
    private static let titaniumLight = NSColor(srgbRed: 184.0 / 255.0, green: 184.0 / 255.0, blue: 192.0 / 255.0, alpha: 0.88)

    func preferredSize() -> NSSize {
        switch style {
        case .armed:
            return NSSize(width: 68, height: 34)
        case .blocked(let reason):
            let textWidth = (reason as NSString).size(withAttributes: Self.labelAttributes(color: Self.inkLight)).width
            let pillWidth = ceil(max(78, 36 + textWidth + 14))
            return NSSize(width: pillWidth + 12, height: 34)
        }
    }

    private static func labelAttributes(color: NSColor) -> [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 11, weight: .semibold),
            .foregroundColor: color,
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
    private var haloPanel: ClickThroughPortalPanel?
    private var haloView: CursorPortalHaloView?

    private var seamPanels: [(panel: ClickThroughPortalPanel, view: EdgePortalSeamView)] = []
    private var cachedMainDisplayHeight: CGFloat?
    private var lastHaloOrigin: NSPoint?

    private(set) var currentMode: SoftKvmOverlayMode = .hidden

    /// 根据状态机输出更新视觉模式（并在必要时同步定位到当前鼠标 CG 坐标）
    func apply(mode: SoftKvmOverlayMode, cursorCGPoint: CGPoint? = nil) {
        currentMode = mode
        refreshMainDisplayHeight()
        switch mode {
        case .hidden:
            hideAll()

        case .armedLocal(let seams, let peerHostName):
            ensureHaloPanel()
            haloView?.style = .armed(edge: seams.first?.localEdge ?? .right, subtitle: peerHostName)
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
        guard currentMode != .hidden, haloPanel?.isVisible == true else { return }
        positionHalo(atCursorCGPoint: cgPoint)
    }

    func hideAll() {
        currentMode = .hidden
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
        guard let panel = haloPanel else { return }
        let cocoaCursor = cgPointToCocoa(cgPoint)
        let size = panel.frame.size

        // 默认锚定在光标热点右下方（不遮挡指针尖端）；临近屏幕右/下边时平滑翻转到左/上方
        var originX = cocoaCursor.x + 14.0
        var originY = cocoaCursor.y - size.height - 10.0

        if let screen = screenContaining(cocoaPoint: cocoaCursor) {
            let frame = screen.frame
            if originX + size.width > frame.maxX - 4 {
                originX = cocoaCursor.x - size.width - 10.0
            }
            if originY < frame.minY + 4 {
                originY = cocoaCursor.y + 14.0
            }
            originX = min(max(originX, frame.minX + 2), frame.maxX - size.width - 2)
            originY = min(max(originY, frame.minY + 2), frame.maxY - size.height - 2)
        }

        let nextOrigin = NSPoint(x: originX.rounded(), y: originY.rounded())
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
