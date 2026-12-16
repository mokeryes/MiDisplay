import AppKit
import CoreGraphics
import Foundation

// MARK: - 方案 #1 macOS 实屏红/蓝光晕校准浮层（每屏 4 条 76pt 45°斜接面板池 + 4pt 穿屏平行辅助线池 + 发起端顶部「完成」液态玻璃胶囊）

private final class CalibrationClickThroughPanel: NSPanel {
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

private final class CalibrationInteractivePillPanel: NSPanel {
    override var canBecomeKey: Bool { false }
    override var canBecomeMain: Bool { false }

    init(contentRect: NSRect) {
        super.init(
            contentRect: contentRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        level = NSWindow.Level(rawValue: NSWindow.Level.screenSaver.rawValue + 1)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        ignoresMouseEvents = false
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

// MARK: - 1. 单边 76pt 红/蓝分段光晕（45°斜接防紫块）与蓝色中点双向拖动曜石胶囊视图（isFlipped = true，坐标直接对齐 CG 逻辑点）

private final class CalibrationEdgeStripView: NSView {
    struct RenderState: Equatable {
        var edge: PeerScreenEdge = .right
        var segments: [DisplayEdgeSegment] = []
        var hoveredSeamId: String? = nil
        var draggingSeamId: String? = nil
    }

    var renderState = RenderState() {
        didSet {
            if renderState != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }
    override var isFlipped: Bool { true }

    // 与 Windows 端 100% 逐数值对齐的 ≥4× 物理光晕几何常量（1 pt ≡ 1 DIP）
    private static let redGlowDepth: CGFloat = 52.0
    private static let redCoreDepth: CGFloat = 10.0
    private static let redSpecularDepth: CGFloat = 1.5

    private static let blueGlowDepth: CGFloat = 56.0
    private static let blueCoreDepth: CGFloat = 12.0

    private static let blueActiveGlowDepth: CGFloat = 72.0
    private static let blueActiveCoreDepth: CGFloat = 18.0
    private static let blueActiveSpecularDepth: CGFloat = 2.5

    private static let badgeEdgeInset: CGFloat = 8.0
    private static let badgeFullSegmentMinPt: CGFloat = 96.0
    private static let badgeMinSegmentPt: CGFloat = 36.0
    private static let miterOverlapEps: CGFloat = 0.35

    // 实屏红/蓝校准专属物理光晕色板（#E03E2D 不可通行红 / #2E7CF6 可通行蓝 / #70AEFF 高亮蓝）
    private static let redCore = NSColor(srgbRed: 224.0 / 255.0, green: 62.0 / 255.0, blue: 45.0 / 255.0, alpha: 0.92)
    private static let redSpecular = NSColor(srgbRed: 1.0, green: 146.0 / 255.0, blue: 134.0 / 255.0, alpha: 0.58)
    private static let redGlow0 = NSColor(srgbRed: 224.0 / 255.0, green: 62.0 / 255.0, blue: 45.0 / 255.0, alpha: 0.62)
    private static let redGlow1 = NSColor(srgbRed: 224.0 / 255.0, green: 62.0 / 255.0, blue: 45.0 / 255.0, alpha: 0.34)
    private static let redGlow2 = NSColor(srgbRed: 224.0 / 255.0, green: 62.0 / 255.0, blue: 45.0 / 255.0, alpha: 0.12)

    private static let blueCore = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.95)
    private static let blueGlow0 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.68)
    private static let blueGlow1 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.38)
    private static let blueGlow2 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.14)

    private static let blueActiveCore = NSColor(srgbRed: 112.0 / 255.0, green: 174.0 / 255.0, blue: 1.0, alpha: 1.0)
    private static let blueActiveGlow0 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.86)
    private static let blueActiveGlow1 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.52)
    private static let blueActiveGlow2 = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.22)
    private static let blueActiveSpecular = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.72)

    private static let glyphBacking = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.84)
    private static let glyphActiveBacking = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.94)
    private static let glyphBorderNormal = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.80)
    private static let glyphBorderActive = NSColor(srgbRed: 112.0 / 255.0, green: 174.0 / 255.0, blue: 1.0, alpha: 0.98)
    private static let glyphInnerRim = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.22)
    private static let glyphStroke = NSColor(srgbRed: 248.0 / 255.0, green: 249.0 / 255.0, blue: 1.0, alpha: 0.98)

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let edge = renderState.edge
        let colorSpace = CGColorSpace(name: CGColorSpace.sRGB)

        // Pass 1：45° 斜接梯形裁剪内绘制全部红/蓝光晕、主核与贴边亮丝（彻底杜绝四角红蓝叠色紫块）
        ctx.saveGState()
        let miterPath = buildMiterClipPath(for: edge)
        ctx.addPath(miterPath)
        ctx.clip()

        for seg in renderState.segments {
            let start = CGFloat(seg.startLogical)
            let end = CGFloat(seg.endLogical)
            let length = end - start
            guard length > 0.5 else { continue }

            let isBlue = seg.isBlueSeam
            let isDragging = isBlue && seg.seamId != nil && seg.seamId == renderState.draggingSeamId
            let isHovered = isBlue && seg.seamId != nil && (seg.seamId == renderState.hoveredSeamId || isDragging)

            let glowDepth: CGFloat = isBlue ? (isHovered ? Self.blueActiveGlowDepth : Self.blueGlowDepth) : Self.redGlowDepth
            let coreDepth: CGFloat = isBlue ? (isHovered ? Self.blueActiveCoreDepth : Self.blueCoreDepth) : Self.redCoreDepth

            let segGlowRect = segmentRect(edge: edge, start: start, length: length, depth: glowDepth)
            let segCoreRect = segmentRect(edge: edge, start: start, length: length, depth: coreDepth)

            // 1. 边缘向内 4 段指数感渐变光晕
            if let space = colorSpace {
                let colors: [CGColor]
                let locations: [CGFloat]
                if isBlue {
                    colors = isHovered
                        ? [Self.blueActiveGlow0.cgColor, Self.blueActiveGlow1.cgColor, Self.blueActiveGlow2.cgColor, NSColor.clear.cgColor]
                        : [Self.blueGlow0.cgColor, Self.blueGlow1.cgColor, Self.blueGlow2.cgColor, NSColor.clear.cgColor]
                    locations = [0.0, 0.24, 0.58, 1.0]
                } else {
                    colors = [Self.redGlow0.cgColor, Self.redGlow1.cgColor, Self.redGlow2.cgColor, NSColor.clear.cgColor]
                    locations = [0.0, 0.22, 0.55, 1.0]
                }
                if let gradient = CGGradient(
                    colorsSpace: space,
                    colors: colors as CFArray,
                    locations: locations
                ) {
                    let (gradStart, gradEnd) = gradientPoints(for: edge, in: segGlowRect)
                    ctx.saveGState()
                    ctx.clip(to: segGlowRect)
                    ctx.drawLinearGradient(gradient, start: gradStart, end: gradEnd, options: [])
                    ctx.restoreGState()
                }
            }

            // 2. 贴边高清晰光带主核
            ctx.setFillColor((isBlue ? (isHovered ? Self.blueActiveCore : Self.blueCore) : Self.redCore).cgColor)
            ctx.fill(segCoreRect)

            // 3. 贴边高亮芯 / 悬停拖拽态蓝边纯白镜面亮丝
            if !isBlue {
                let redSpecRect = segmentRect(edge: edge, start: start, length: length, depth: Self.redSpecularDepth)
                ctx.setFillColor(Self.redSpecular.cgColor)
                ctx.fill(redSpecRect)
            } else if isHovered {
                let specRect = segmentRect(edge: edge, start: start, length: length, depth: Self.blueActiveSpecularDepth)
                ctx.setFillColor(Self.blueActiveSpecular.cgColor)
                ctx.fill(specRect)
            }
        }

        ctx.restoreGState()

        // Pass 2：45° 裁切外绘制蓝段中点高对比曜石双向拖动胶囊（确保短边胶囊永不被斜切）
        for seg in renderState.segments where seg.isBlueSeam {
            let start = CGFloat(seg.startLogical)
            let end = CGFloat(seg.endLogical)
            let length = end - start
            guard length >= Self.badgeMinSegmentPt else { continue }

            let isDragging = seg.seamId != nil && seg.seamId == renderState.draggingSeamId
            let isHovered = seg.seamId != nil && (seg.seamId == renderState.hoveredSeamId || isDragging)
            let scale: CGFloat = length >= Self.badgeFullSegmentMinPt ? 1.0 : (length / Self.badgeFullSegmentMinPt)
            drawBidirectionalDragGlyph(
                in: ctx,
                edge: edge,
                midpoint: (start + end) * 0.5,
                scale: scale,
                highlighted: isHovered
            )
        }
    }

    /// 构造 45° 斜接梯形裁剪路径（`isFlipped == true`：x 向右、y 向下；外边全长，内边两端各内缩 `T`；
    /// Top/Bottom 两条 45° 斜边外扩 `0.35pt` 消除相邻面板间 1px 抗锯齿暗丝）
    private func buildMiterClipPath(for edge: PeerScreenEdge) -> CGPath {
        let w = bounds.width
        let h = bounds.height
        let eps = Self.miterOverlapEps
        let path = CGMutablePath()

        switch edge {
        case .left:
            // 外边 x = 0（全高 h），内边 x = w（两端内缩 t）
            let t = min(w, h * 0.5)
            path.move(to: CGPoint(x: 0, y: 0))
            path.addLine(to: CGPoint(x: w, y: t))
            path.addLine(to: CGPoint(x: w, y: h - t))
            path.addLine(to: CGPoint(x: 0, y: h))
            path.closeSubpath()

        case .right:
            // 外边 x = w（全高 h），内边 x = 0（两端内缩 t）
            let t = min(w, h * 0.5)
            path.move(to: CGPoint(x: w, y: 0))
            path.addLine(to: CGPoint(x: w, y: h))
            path.addLine(to: CGPoint(x: 0, y: h - t))
            path.addLine(to: CGPoint(x: 0, y: t))
            path.closeSubpath()

        case .top:
            // 外边 y = 0（全宽 w），内边 y = h（两端内缩 t，并沿斜边微扩 0.35pt 消暗丝）
            let t = min(h, w * 0.5)
            let leftInnerX = max(0, t - eps)
            let rightInnerX = min(w, w - t + eps)
            path.move(to: CGPoint(x: 0, y: 0))
            path.addLine(to: CGPoint(x: w, y: 0))
            path.addLine(to: CGPoint(x: rightInnerX, y: h))
            path.addLine(to: CGPoint(x: leftInnerX, y: h))
            path.closeSubpath()

        case .bottom:
            // 外边 y = h（全宽 w），内边 y = 0（两端内缩 t，并沿斜边微扩 0.35pt 消暗丝）
            let t = min(h, w * 0.5)
            let leftInnerX = max(0, t - eps)
            let rightInnerX = min(w, w - t + eps)
            path.move(to: CGPoint(x: 0, y: h))
            path.addLine(to: CGPoint(x: w, y: h))
            path.addLine(to: CGPoint(x: rightInnerX, y: 0))
            path.addLine(to: CGPoint(x: leftInnerX, y: 0))
            path.closeSubpath()
        }

        return path
    }

    private func segmentRect(edge: PeerScreenEdge, start: CGFloat, length: CGFloat, depth: CGFloat) -> CGRect {
        let clampedDepth = min(depth, edge.isVerticalBoundary ? bounds.width : bounds.height)
        switch edge {
        case .left:
            return CGRect(x: 0, y: start, width: clampedDepth, height: length)
        case .right:
            return CGRect(x: bounds.width - clampedDepth, y: start, width: clampedDepth, height: length)
        case .top:
            return CGRect(x: start, y: 0, width: length, height: clampedDepth)
        case .bottom:
            return CGRect(x: start, y: bounds.height - clampedDepth, width: length, height: clampedDepth)
        }
    }

    private func gradientPoints(for edge: PeerScreenEdge, in rect: CGRect) -> (CGPoint, CGPoint) {
        switch edge {
        case .left:
            return (CGPoint(x: rect.minX, y: rect.midY), CGPoint(x: rect.maxX, y: rect.midY))
        case .right:
            return (CGPoint(x: rect.maxX, y: rect.midY), CGPoint(x: rect.minX, y: rect.midY))
        case .top:
            // isFlipped == true: y = 0 为屏幕顶边，向内增加 y
            return (CGPoint(x: rect.midX, y: rect.minY), CGPoint(x: rect.midX, y: rect.maxY))
        case .bottom:
            // isFlipped == true: y = bounds.height 为屏幕底边，向内减小 y
            return (CGPoint(x: rect.midX, y: rect.maxY), CGPoint(x: rect.midX, y: rect.minY))
        }
    }

    private func drawBidirectionalDragGlyph(
        in ctx: CGContext,
        edge: PeerScreenEdge,
        midpoint: CGFloat,
        scale: CGFloat,
        highlighted: Bool
    ) {
        ctx.saveGState()

        let badgeLong: CGFloat = (highlighted ? 88.0 : 76.0) * scale
        let badgeShort: CGFloat = (highlighted ? 52.0 : 44.0) * scale
        let insetFromEdge: CGFloat = Self.badgeEdgeInset
        let borderWidth: CGFloat = (highlighted ? 4.4 : 3.2) * scale

        let badgeRect: CGRect
        switch edge {
        case .left:
            let clampedMidY = min(max(midpoint, badgeLong * 0.5 + borderWidth), max(badgeLong * 0.5 + borderWidth, bounds.height - badgeLong * 0.5 - borderWidth))
            badgeRect = CGRect(
                x: insetFromEdge,
                y: clampedMidY - badgeLong * 0.5,
                width: badgeShort,
                height: badgeLong
            )
        case .right:
            let clampedMidY = min(max(midpoint, badgeLong * 0.5 + borderWidth), max(badgeLong * 0.5 + borderWidth, bounds.height - badgeLong * 0.5 - borderWidth))
            badgeRect = CGRect(
                x: bounds.width - insetFromEdge - badgeShort,
                y: clampedMidY - badgeLong * 0.5,
                width: badgeShort,
                height: badgeLong
            )
        case .top:
            let clampedMidX = min(max(midpoint, badgeLong * 0.5 + borderWidth), max(badgeLong * 0.5 + borderWidth, bounds.width - badgeLong * 0.5 - borderWidth))
            badgeRect = CGRect(
                x: clampedMidX - badgeLong * 0.5,
                y: insetFromEdge,
                width: badgeLong,
                height: badgeShort
            )
        case .bottom:
            let clampedMidX = min(max(midpoint, badgeLong * 0.5 + borderWidth), max(badgeLong * 0.5 + borderWidth, bounds.width - badgeLong * 0.5 - borderWidth))
            badgeRect = CGRect(
                x: clampedMidX - badgeLong * 0.5,
                y: bounds.height - insetFromEdge - badgeShort,
                width: badgeLong,
                height: badgeShort
            )
        }

        let radius = min(badgeRect.width, badgeRect.height) * 0.5
        let pillPath = CGPath(roundedRect: badgeRect, cornerWidth: radius, cornerHeight: radius, transform: nil)

        // 1. 曜石底 + 轻阴影
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: 2), blur: 8 * scale, color: NSColor.black.withAlphaComponent(0.38).cgColor)
        ctx.addPath(pillPath)
        ctx.setFillColor((highlighted ? Self.glyphActiveBacking : Self.glyphBacking).cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 2. 外描边（常态 #2E7CF6 @ 0.80 线宽 3.2；高亮 #70AEFF @ 0.98 线宽 4.4）
        ctx.addPath(pillPath)
        ctx.setStrokeColor((highlighted ? Self.glyphBorderActive : Self.glyphBorderNormal).cgColor)
        ctx.setLineWidth(borderWidth)
        ctx.strokePath()

        // 3. 内缘 1.0pt 镜面高光
        let innerInset = borderWidth * 0.5 + 0.75 * scale
        let innerRect = badgeRect.insetBy(dx: innerInset, dy: innerInset)
        if innerRect.width > 2.0 && innerRect.height > 2.0 {
            let innerRadius = min(innerRect.width, innerRect.height) * 0.5
            let innerPath = CGPath(roundedRect: innerRect, cornerWidth: innerRadius, cornerHeight: innerRadius, transform: nil)
            ctx.addPath(innerPath)
            ctx.setStrokeColor(Self.glyphInnerRim.cgColor)
            ctx.setLineWidth(max(0.75, 1.0 * scale))
            ctx.strokePath()
        }

        // 4. 矢量双向箭头（竖缝 ↕ / 横缝 ↔）：箭杆总长 42/50，翼长 10/12，线宽 5.6/6.6，#F8F9FF @ 0.98
        ctx.setStrokeColor(Self.glyphStroke.cgColor)
        ctx.setLineWidth((highlighted ? 6.6 : 5.6) * scale)
        ctx.setLineCap(.round)
        ctx.setLineJoin(.round)

        let cx = badgeRect.midX
        let cy = badgeRect.midY
        let halfStem: CGFloat = (highlighted ? 25.0 : 21.0) * scale
        let head: CGFloat = (highlighted ? 12.0 : 10.0) * scale
        if edge.isVerticalBoundary {
            // 中轴
            ctx.move(to: CGPoint(x: cx, y: cy - halfStem))
            ctx.addLine(to: CGPoint(x: cx, y: cy + halfStem))
            // 上箭头
            ctx.move(to: CGPoint(x: cx - head, y: cy - halfStem + head))
            ctx.addLine(to: CGPoint(x: cx, y: cy - halfStem))
            ctx.addLine(to: CGPoint(x: cx + head, y: cy - halfStem + head))
            // 下箭头
            ctx.move(to: CGPoint(x: cx - head, y: cy + halfStem - head))
            ctx.addLine(to: CGPoint(x: cx, y: cy + halfStem))
            ctx.addLine(to: CGPoint(x: cx + head, y: cy + halfStem - head))
        } else {
            // 中轴
            ctx.move(to: CGPoint(x: cx - halfStem, y: cy))
            ctx.addLine(to: CGPoint(x: cx + halfStem, y: cy))
            // 左箭头
            ctx.move(to: CGPoint(x: cx - halfStem + head, y: cy - head))
            ctx.addLine(to: CGPoint(x: cx - halfStem, y: cy))
            ctx.addLine(to: CGPoint(x: cx - halfStem + head, y: cy + head))
            // 右箭头
            ctx.move(to: CGPoint(x: cx + halfStem - head, y: cy - head))
            ctx.addLine(to: CGPoint(x: cx + halfStem, y: cy))
            ctx.addLine(to: CGPoint(x: cx + halfStem - head, y: cy + head))
        }
        ctx.strokePath()
        ctx.restoreGState()
    }
}

// MARK: - 2. 跨屏 4pt 平行辅助线视图（蓝晕 4.0 + 核心亮白丝 1.2；初始化绘制一次，拖动/移动仅调用 setFrameOrigin，0 位图重绘）

private final class CalibrationGuideLineView: NSView {
    let isHorizontal: Bool
    var isEmphasized: Bool = false {
        didSet {
            if isEmphasized != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }

    private static let outerShadow = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.36)
    private static let coreLine = NSColor(srgbRed: 46.0 / 255.0, green: 124.0 / 255.0, blue: 246.0 / 255.0, alpha: 0.90)
    private static let coreLineEmphasized = NSColor(srgbRed: 112.0 / 255.0, green: 174.0 / 255.0, blue: 1.0, alpha: 0.98)
    private static let whiteCenter = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.92)

    init(frame: NSRect, isHorizontal: Bool) {
        self.isHorizontal = isHorizontal
        super.init(frame: frame)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)

        // 4.0pt 蓝晕主带（含轻暗衬底保障浅色壁纸对比度）+ 1.2pt 核心亮白丝
        ctx.setFillColor(Self.outerShadow.cgColor)
        ctx.fill(bounds)

        let coreColor = isEmphasized ? Self.coreLineEmphasized : Self.coreLine
        let whiteCoreThickness: CGFloat = 1.2
        if isHorizontal {
            let blueBand = CGRect(x: 0, y: 0.4, width: bounds.width, height: max(1.0, bounds.height - 0.8))
            ctx.setFillColor(coreColor.cgColor)
            ctx.fill(blueBand)

            let spec = CGRect(x: 0, y: (bounds.height - whiteCoreThickness) * 0.5, width: bounds.width, height: whiteCoreThickness)
            ctx.setFillColor(Self.whiteCenter.cgColor)
            ctx.fill(spec)
        } else {
            let blueBand = CGRect(x: 0.4, y: 0, width: max(1.0, bounds.width - 0.8), height: bounds.height)
            ctx.setFillColor(coreColor.cgColor)
            ctx.fill(blueBand)

            let spec = CGRect(x: (bounds.width - whiteCoreThickness) * 0.5, y: 0, width: whiteCoreThickness, height: bounds.height)
            ctx.setFillColor(Self.whiteCenter.cgColor)
            ctx.fill(spec)
        }
    }
}

// MARK: - 3. 拖动时跟随显示的毫米偏移读数胶囊（Smoked Obsidian Liquid Glass，高 32pt，字号 14pt Semibold Tabular）

private final class CalibrationDragReadoutView: NSView {
    static let shadowInset: CGFloat = 5.0
    static let pillHeight: CGFloat = 32.0

    var text: String = "0 mm" {
        didSet {
            if text != oldValue {
                needsDisplay = true
            }
        }
    }

    override var isOpaque: Bool { false }

    private static let obsidianFill = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.90)
    private static let specularRim = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.22)
    private static let outerHairline = NSColor(srgbRed: 0.0, green: 0.0, blue: 0.0, alpha: 0.45)
    private static let inkLight = NSColor(srgbRed: 244.0 / 255.0, green: 244.0 / 255.0, blue: 247.0 / 255.0, alpha: 0.98)

    private static var textAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 14.0, weight: .semibold),
            .foregroundColor: inkLight,
        ]
    }

    func preferredSize() -> NSSize {
        let size = (text as NSString).size(withAttributes: Self.textAttributes)
        let pillW = ceil(max(74.0, size.width + 26.0))
        return NSSize(
            width: pillW + Self.shadowInset * 2.0,
            height: Self.pillHeight + Self.shadowInset * 2.0
        )
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let pillRect = bounds.insetBy(dx: Self.shadowInset, dy: Self.shadowInset)
        let radius = pillRect.height * 0.5
        let path = CGPath(roundedRect: pillRect, cornerWidth: radius, cornerHeight: radius, transform: nil)

        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -2), blur: 6, color: NSColor.black.withAlphaComponent(0.32).cgColor)
        ctx.addPath(path)
        ctx.setFillColor(Self.obsidianFill.cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        ctx.addPath(path)
        ctx.setStrokeColor(Self.outerHairline.cgColor)
        ctx.setLineWidth(0.5)
        ctx.strokePath()

        let innerRect = pillRect.insetBy(dx: 0.75, dy: 0.75)
        let innerPath = CGPath(
            roundedRect: innerRect,
            cornerWidth: max(1, innerRect.height * 0.5),
            cornerHeight: max(1, innerRect.height * 0.5),
            transform: nil
        )
        ctx.addPath(innerPath)
        ctx.setStrokeColor(Self.specularRim.cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        let attrStr = NSAttributedString(string: text, attributes: Self.textAttributes)
        let strSize = attrStr.size()
        let origin = CGPoint(
            x: pillRect.midX - strSize.width * 0.5,
            y: pillRect.midY - strSize.height * 0.5 - 0.5
        )
        attrStr.draw(at: origin)
    }
}

// MARK: - 4. 发起端顶部 Smoked Obsidian Liquid Glass「完成」轻浮层（严格遵循 DESIGN.md，零蓝色、零 Emoji）

private final class CalibrationDonePillView: NSView {
    var onDoneClicked: (() -> Void)?

    private var isButtonHovered = false {
        didSet {
            if isButtonHovered != oldValue {
                needsDisplay = true
            }
        }
    }

    private var isButtonPressed = false {
        didSet {
            if isButtonPressed != oldValue {
                needsDisplay = true
            }
        }
    }

    private var trackingAreaRef: NSTrackingArea?

    override var isOpaque: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private static let hintText = "拖动蓝边校准 · 划过自由跨屏"
    private static let doneText = "完成"

    // DESIGN.md Smoked Obsidian Liquid Glass 色板
    private static let obsidianFill = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.86)
    private static let specularRim = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.18)
    private static let outerHairline = NSColor(srgbRed: 0.0, green: 0.0, blue: 0.0, alpha: 0.45)
    private static let titaniumHint = NSColor(srgbRed: 184.0 / 255.0, green: 184.0 / 255.0, blue: 192.0 / 255.0, alpha: 0.92)

    // 墨黑主胶囊按钮（#111114 深黑底 + 锐利亮白边与纯白文字，零饱和蓝）
    private static let buttonFillNormal = NSColor(srgbRed: 17.0 / 255.0, green: 17.0 / 255.0, blue: 20.0 / 255.0, alpha: 0.96)
    private static let buttonFillHover = NSColor(srgbRed: 38.0 / 255.0, green: 38.0 / 255.0, blue: 44.0 / 255.0, alpha: 0.98)
    private static let buttonFillPressed = NSColor(srgbRed: 52.0 / 255.0, green: 52.0 / 255.0, blue: 60.0 / 255.0, alpha: 1.0)
    private static let buttonRimNormal = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.28)
    private static let buttonRimHover = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.46)
    private static let buttonLabelColor = NSColor(srgbRed: 248.0 / 255.0, green: 248.0 / 255.0, blue: 250.0 / 255.0, alpha: 0.98)

    private static var hintAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 12.5, weight: .medium),
            .foregroundColor: titaniumHint,
        ]
    }

    private static var buttonAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 12.5, weight: .semibold),
            .foregroundColor: buttonLabelColor,
        ]
    }

    private let outerShadowInset: CGFloat = 10.0
    private let pillHeight: CGFloat = 40.0
    private let buttonWidth: CGFloat = 60.0
    private let buttonHeight: CGFloat = 28.0

    func preferredSize() -> NSSize {
        let hintSize = (Self.hintText as NSString).size(withAttributes: Self.hintAttributes)
        let pillWidth = ceil(18.0 + hintSize.width + 14.0 + buttonWidth + 7.0)
        return NSSize(
            width: pillWidth + outerShadowInset * 2.0,
            height: pillHeight + outerShadowInset * 2.0
        )
    }

    private func pillRect() -> CGRect {
        bounds.insetBy(dx: outerShadowInset, dy: outerShadowInset)
    }

    private func buttonRect() -> CGRect {
        let pill = pillRect()
        return CGRect(
            x: pill.maxX - 6.0 - buttonWidth,
            y: pill.midY - buttonHeight * 0.5,
            width: buttonWidth,
            height: buttonHeight
        )
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let existing = trackingAreaRef {
            removeTrackingArea(existing)
        }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingAreaRef = area
    }

    override func mouseMoved(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        isButtonHovered = buttonRect().contains(pt)
    }

    override func mouseExited(with event: NSEvent) {
        isButtonHovered = false
        isButtonPressed = false
    }

    override func mouseDown(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        if buttonRect().contains(pt) {
            isButtonPressed = true
        }
    }

    override func mouseDragged(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        isButtonHovered = buttonRect().contains(pt)
    }

    override func mouseUp(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        let shouldFire = isButtonPressed && buttonRect().contains(pt)
        isButtonPressed = false
        isButtonHovered = buttonRect().contains(pt)
        if shouldFire {
            onDoneClicked?()
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let pill = pillRect()
        let cornerRadius = pill.height * 0.5
        let pillPath = CGPath(roundedRect: pill, cornerWidth: cornerRadius, cornerHeight: cornerRadius, transform: nil)

        // 1. 烟熏曜石胶囊主体（#111114 @ 86%）+ 轻阴影
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -4), blur: 10, color: NSColor.black.withAlphaComponent(0.36).cgColor)
        ctx.addPath(pillPath)
        ctx.setFillColor(Self.obsidianFill.cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 2. 外缘细暗边 + 内缘 1pt 镜面高光 Rim Light (#FFFFFF @ 18%)
        ctx.addPath(pillPath)
        ctx.setStrokeColor(Self.outerHairline.cgColor)
        ctx.setLineWidth(0.5)
        ctx.strokePath()

        let innerRim = pill.insetBy(dx: 0.75, dy: 0.75)
        let innerRimPath = CGPath(
            roundedRect: innerRim,
            cornerWidth: max(1, innerRim.height * 0.5),
            cornerHeight: max(1, innerRim.height * 0.5),
            transform: nil
        )
        ctx.addPath(innerRimPath)
        ctx.setStrokeColor(Self.specularRim.cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        // 3. 钛灰提示文案
        let hintAttr = NSAttributedString(string: Self.hintText, attributes: Self.hintAttributes)
        let hintSize = hintAttr.size()
        let hintOrigin = CGPoint(
            x: pill.minX + 16.0,
            y: pill.midY - hintSize.height * 0.5 - 0.5
        )
        hintAttr.draw(at: hintOrigin)

        // 4. 墨黑主胶囊按钮「完成」
        let btn = buttonRect()
        let btnPath = CGPath(roundedRect: btn, cornerWidth: btn.height * 0.5, cornerHeight: btn.height * 0.5, transform: nil)
        let btnFill: NSColor
        if isButtonPressed {
            btnFill = Self.buttonFillPressed
        } else if isButtonHovered {
            btnFill = Self.buttonFillHover
        } else {
            btnFill = Self.buttonFillNormal
        }
        ctx.addPath(btnPath)
        ctx.setFillColor(btnFill.cgColor)
        ctx.fillPath()

        let btnInner = btn.insetBy(dx: 0.5, dy: 0.5)
        let btnInnerPath = CGPath(
            roundedRect: btnInner,
            cornerWidth: max(1, btnInner.height * 0.5),
            cornerHeight: max(1, btnInner.height * 0.5),
            transform: nil
        )
        ctx.addPath(btnInnerPath)
        ctx.setStrokeColor((isButtonHovered ? Self.buttonRimHover : Self.buttonRimNormal).cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        let doneAttr = NSAttributedString(string: Self.doneText, attributes: Self.buttonAttributes)
        let doneSize = doneAttr.size()
        let doneOrigin = CGPoint(
            x: btn.midX - doneSize.width * 0.5,
            y: btn.midY - doneSize.height * 0.5 - 0.5
        )
        doneAttr.draw(at: doneOrigin)
    }
}

// MARK: - 5. 实屏红/蓝光晕 + 穿屏辅助线 + 顶部「完成」轻浮层统一管理器

@MainActor
final class ScreenCalibrationOverlayController {
    static let edgeStripThicknessPt: CGFloat = 76.0
    static let guideLineThicknessPt: CGFloat = 4.0
    static let dragReadoutEdgeInsetPt: CGFloat = 86.0
    static let donePillPhysicalTopInsetPt: CGFloat = 84.0
    static let donePillVisibleTopInsetPt: CGFloat = 24.0

    @MainActor
    private final class DisplayBorderPool {
        var panels: [PeerScreenEdge: (panel: CalibrationClickThroughPanel, view: CalibrationEdgeStripView)] = [:]

        func entry(for edge: PeerScreenEdge) -> (panel: CalibrationClickThroughPanel, view: CalibrationEdgeStripView) {
            if let existing = panels[edge] {
                return existing
            }
            let t = ScreenCalibrationOverlayController.edgeStripThicknessPt
            let view = CalibrationEdgeStripView(frame: NSRect(x: 0, y: 0, width: t, height: t))
            let panel = CalibrationClickThroughPanel(contentRect: view.frame)
            panel.contentView = view
            let pair = (panel: panel, view: view)
            panels[edge] = pair
            return pair
        }

        func hideAll() {
            for (_, pair) in panels where pair.panel.isVisible {
                pair.panel.orderOut(nil)
            }
        }
    }

    @MainActor
    private final class DisplayGuidePool {
        let horizontalPanel: CalibrationClickThroughPanel
        let horizontalView: CalibrationGuideLineView
        let verticalPanel: CalibrationClickThroughPanel
        let verticalView: CalibrationGuideLineView
        var lastHorizontalSize: CGSize = .zero
        var lastVerticalSize: CGSize = .zero
        var lastHorizontalOrigin: NSPoint?
        var lastVerticalOrigin: NSPoint?

        init() {
            let hView = CalibrationGuideLineView(frame: NSRect(x: 0, y: 0, width: 100, height: ScreenCalibrationOverlayController.guideLineThicknessPt), isHorizontal: true)
            let hPanel = CalibrationClickThroughPanel(contentRect: hView.frame)
            hPanel.contentView = hView

            let vView = CalibrationGuideLineView(frame: NSRect(x: 0, y: 0, width: ScreenCalibrationOverlayController.guideLineThicknessPt, height: 100), isHorizontal: false)
            let vPanel = CalibrationClickThroughPanel(contentRect: vView.frame)
            vPanel.contentView = vView

            self.horizontalPanel = hPanel
            self.horizontalView = hView
            self.verticalPanel = vPanel
            self.verticalView = vView
        }

        func hideAll() {
            if horizontalPanel.isVisible {
                horizontalPanel.orderOut(nil)
            }
            if verticalPanel.isVisible {
                verticalPanel.orderOut(nil)
            }
            lastHorizontalOrigin = nil
            lastVerticalOrigin = nil
        }
    }

    private var borderPools: [String: DisplayBorderPool] = [:]
    private var guidePools: [String: DisplayGuidePool] = [:]

    private var donePillPanel: CalibrationInteractivePillPanel?
    private var donePillView: CalibrationDonePillView?
    private var donePillScreenId: CGDirectDisplayID?

    private var dragReadoutPanel: CalibrationClickThroughPanel?
    private var dragReadoutView: CalibrationDragReadoutView?
    private var lastReadoutOrigin: NSPoint?

    private var cachedMainDisplayHeight: CGFloat = 1080
    private var isVisible = false
    private var showDonePill = false
    private var hasVerticalBlueSeam = false
    private var hasHorizontalBlueSeam = false
    private var currentLocalHostId: String = ""
    private var currentLocalDisplays: [PeerDisplayDescriptor] = []
    private var currentPlacementsByKey: [String: UnifiedDisplayPlacement] = [:]
    private var currentResolution: WorkspaceSeamResolution = WorkspaceSeamResolution(seams: [], borders: [])
    private var hoveredSeamId: String?
    private var draggingSeamId: String?

    /// 发起端顶部「完成」轻浮层在 CG 全局屏幕坐标系中的矩形（供 `SoftKvmController` 优先放行点击事件）
    private(set) var donePillCGFrame: CGRect?

    var onDoneClicked: (() -> Void)? {
        didSet {
            donePillView?.onDoneClicked = onDoneClicked
        }
    }

    /// 展示或原地刷新全部活跃屏的红/蓝光晕边框、辅助线几何与发起端「完成」轻浮层（0 销毁重建）
    func render(
        localHostId: String,
        localDisplays: [PeerDisplayDescriptor],
        layout: UnifiedWorkspaceLayout,
        resolution: WorkspaceSeamResolution,
        showDonePill: Bool,
        preferredInitiatorScreenPoint: CGPoint? = nil,
        hoveredSeamId: String? = nil,
        draggingSeamId: String? = nil
    ) {
        refreshMainDisplayHeight()
        self.isVisible = true
        self.showDonePill = showDonePill
        self.currentLocalHostId = localHostId
        self.currentLocalDisplays = localDisplays.filter(\.isActive)
        self.currentResolution = resolution
        self.hoveredSeamId = hoveredSeamId
        self.draggingSeamId = draggingSeamId

        var placementMap: [String: UnifiedDisplayPlacement] = [:]
        for p in layout.displays where p.hostId == localHostId {
            placementMap[p.displayKey] = p
        }
        self.currentPlacementsByKey = placementMap

        self.hasVerticalBlueSeam = resolution.seams.contains { $0.axis == .vertical }
        self.hasHorizontalBlueSeam = resolution.seams.contains { $0.axis == .horizontal }

        let activeKeys = Set(currentLocalDisplays.map(\.displayKey))

        // 1. 原地更新每块活跃屏的 4 条 16pt 红/蓝窄条面板
        for disp in currentLocalDisplays {
            let pool = borderPools[disp.displayKey] ?? {
                let created = DisplayBorderPool()
                borderPools[disp.displayKey] = created
                return created
            }()
            let borderLayout = resolution.border(hostId: localHostId, displayKey: disp.displayKey)

            for edge in PeerScreenEdge.allCases {
                let entry = pool.entry(for: edge)
                let cgRect = edgeStripCGRect(for: disp, edge: edge)
                let cocoaRect = cgRectToCocoa(cgRect)

                if !framesNearlyEqual(entry.panel.frame, cocoaRect) {
                    entry.panel.setFrame(cocoaRect, display: false)
                    entry.view.frame = NSRect(origin: .zero, size: cocoaRect.size)
                }

                let segments: [DisplayEdgeSegment]
                if let b = borderLayout {
                    segments = b.segments(for: edge)
                } else {
                    let span = edge.isVerticalBoundary ? disp.boundsH : disp.boundsW
                    segments = [DisplayEdgeSegment(startLogical: 0, endLogical: span, isBlueSeam: false, seamId: nil)]
                }

                entry.view.renderState = CalibrationEdgeStripView.RenderState(
                    edge: edge,
                    segments: segments,
                    hoveredSeamId: hoveredSeamId,
                    draggingSeamId: draggingSeamId
                )
                entry.panel.orderFrontRegardless()
            }
        }

        // 隐藏已下线/非活跃屏幕的池化面板（保留池对象避免闪烁）
        for (key, pool) in borderPools where !activeKeys.contains(key) {
            pool.hideAll()
        }
        for (key, pool) in guidePools where !activeKeys.contains(key) {
            pool.hideAll()
        }

        // 2. 更新发起端顶部 Liquid Glass「完成」轻浮层
        if showDonePill {
            showOrUpdateDonePill(preferredCursorCGPoint: preferredInitiatorScreenPoint)
        } else {
            hideDonePill()
        }
    }

    /// 轻量更新悬停 / 拖拽蓝边高亮状态（仅重绘涉及的 16pt 窄条）
    func updateHoverAndDragState(hoveredSeamId: String?, draggingSeamId: String?) {
        guard isVisible else { return }
        guard self.hoveredSeamId != hoveredSeamId || self.draggingSeamId != draggingSeamId else { return }
        self.hoveredSeamId = hoveredSeamId
        self.draggingSeamId = draggingSeamId

        for disp in currentLocalDisplays {
            guard let pool = borderPools[disp.displayKey] else { continue }
            for edge in PeerScreenEdge.allCases {
                guard let entry = pool.panels[edge] else { continue }
                var next = entry.view.renderState
                next.hoveredSeamId = hoveredSeamId
                next.draggingSeamId = draggingSeamId
                entry.view.renderState = next
            }
        }
    }

    /// 120/160Hz 高频穿屏平行辅助线定位热路径（通过 `physicalMmToLogicalPoint` 投影并仅调用 `setFrameOrigin`，0 位图重绘）
    func updateCrossScreenGuides(cursorMm: CGPoint, visible: Bool, dragging: Bool) {
        guard isVisible else { return }
        if !visible || (!hasVerticalBlueSeam && !hasHorizontalBlueSeam) {
            hideAllGuides()
            return
        }

        let lineThick = Self.guideLineThicknessPt
        let halfThick = lineThick * 0.5

        for disp in currentLocalDisplays {
            guard let placement = currentPlacementsByKey[disp.displayKey] else {
                guidePools[disp.displayKey]?.hideAll()
                continue
            }

            let pool = guidePools[disp.displayKey] ?? {
                let created = DisplayGuidePool()
                guidePools[disp.displayKey] = created
                return created
            }()

            let logicalPt = PeerLayoutEngine.physicalMmToLogicalPoint(
                display: disp,
                placement: placement,
                pointMm: cursorMm
            )

            // 存在竖向蓝缝 -> 显示跨屏水平辅助线（仅当物理 Y 落在该屏垂直物理区间内时显示）
            let withinY = Double(cursorMm.y) >= placement.yMm - 0.5 && Double(cursorMm.y) <= placement.maxYMm + 0.5
            if hasVerticalBlueSeam && withinY && disp.boundsW > 1 {
                let targetSize = CGSize(width: CGFloat(disp.boundsW).rounded(), height: lineThick)
                let cgOriginY = Double(logicalPt.y) - Double(halfThick)
                let cocoaOrigin = NSPoint(
                    x: CGFloat(disp.boundsX).rounded(),
                    y: (cachedMainDisplayHeight - CGFloat(cgOriginY + Double(lineThick))).rounded()
                )

                if pool.lastHorizontalSize != targetSize {
                    pool.lastHorizontalSize = targetSize
                    let rect = NSRect(origin: cocoaOrigin, size: targetSize)
                    pool.horizontalPanel.setFrame(rect, display: false)
                    pool.horizontalView.frame = NSRect(origin: .zero, size: targetSize)
                    pool.horizontalView.needsDisplay = true
                    pool.lastHorizontalOrigin = cocoaOrigin
                } else if pool.lastHorizontalOrigin != cocoaOrigin {
                    pool.lastHorizontalOrigin = cocoaOrigin
                    pool.horizontalPanel.setFrameOrigin(cocoaOrigin)
                }

                pool.horizontalView.isEmphasized = dragging
                if !pool.horizontalPanel.isVisible {
                    pool.horizontalPanel.orderFrontRegardless()
                }
            } else if pool.horizontalPanel.isVisible {
                pool.horizontalPanel.orderOut(nil)
                pool.lastHorizontalOrigin = nil
            }

            // 存在横向蓝缝 -> 显示跨屏竖直辅助线（仅当物理 X 落在该屏水平物理区间内时显示）
            let withinX = Double(cursorMm.x) >= placement.xMm - 0.5 && Double(cursorMm.x) <= placement.maxXMm + 0.5
            if hasHorizontalBlueSeam && withinX && disp.boundsH > 1 {
                let targetSize = CGSize(width: lineThick, height: CGFloat(disp.boundsH).rounded())
                let cgOriginX = Double(logicalPt.x) - Double(halfThick)
                let cocoaOrigin = NSPoint(
                    x: CGFloat(cgOriginX).rounded(),
                    y: (cachedMainDisplayHeight - CGFloat(disp.boundsY + disp.boundsH)).rounded()
                )

                if pool.lastVerticalSize != targetSize {
                    pool.lastVerticalSize = targetSize
                    let rect = NSRect(origin: cocoaOrigin, size: targetSize)
                    pool.verticalPanel.setFrame(rect, display: false)
                    pool.verticalView.frame = NSRect(origin: .zero, size: targetSize)
                    pool.verticalView.needsDisplay = true
                    pool.lastVerticalOrigin = cocoaOrigin
                } else if pool.lastVerticalOrigin != cocoaOrigin {
                    pool.lastVerticalOrigin = cocoaOrigin
                    pool.verticalPanel.setFrameOrigin(cocoaOrigin)
                }

                pool.verticalView.isEmphasized = dragging
                if !pool.verticalPanel.isVisible {
                    pool.verticalPanel.orderFrontRegardless()
                }
            } else if pool.verticalPanel.isVisible {
                pool.verticalPanel.orderOut(nil)
                pool.lastVerticalOrigin = nil
            }
        }
    }

    /// 拖动蓝边时跟随显示毫米偏移读数（如 `+18 mm` / `-12 mm`）
    func updateDragDeltaReadout(deltaMm: Double?, cursorCGPoint: CGPoint, edge: PeerScreenEdge) {
        guard isVisible, let deltaMm else {
            hideDragReadout()
            return
        }
        let rounded = Int(deltaMm.rounded())
        let formatted: String
        if rounded > 0 {
            formatted = "+\(rounded) mm"
        } else {
            formatted = "\(rounded) mm"
        }

        if dragReadoutPanel == nil {
            let view = CalibrationDragReadoutView(frame: NSRect(x: 0, y: 0, width: 84, height: 42))
            let panel = CalibrationClickThroughPanel(contentRect: view.frame)
            panel.level = NSWindow.Level(rawValue: NSWindow.Level.screenSaver.rawValue + 1)
            panel.contentView = view
            dragReadoutPanel = panel
            dragReadoutView = view
        }
        guard let panel = dragReadoutPanel, let view = dragReadoutView else { return }
        view.text = formatted
        let size = view.preferredSize()
        if panel.frame.size != size {
            panel.setContentSize(size)
            view.frame = NSRect(origin: .zero, size: size)
        }

        let cocoaCursor = cgPointToCocoa(cursorCGPoint)
        // 拖动时 cursorCGPoint 钳位在距屏边 2pt 处；读数胶囊视觉边缘距物理屏边内缩 86.0pt（避让 76pt 光晕与双向胶囊）
        let cursorRailInset: CGFloat = 2.0
        let panelGapFromCursor = Self.dragReadoutEdgeInsetPt - cursorRailInset - CalibrationDragReadoutView.shadowInset
        var originX: CGFloat
        var originY: CGFloat
        switch edge {
        case .right:
            originX = cocoaCursor.x - size.width - panelGapFromCursor
            originY = cocoaCursor.y - size.height * 0.5
        case .left:
            originX = cocoaCursor.x + panelGapFromCursor
            originY = cocoaCursor.y - size.height * 0.5
        case .top:
            originX = cocoaCursor.x - size.width * 0.5
            originY = cocoaCursor.y - size.height - panelGapFromCursor
        case .bottom:
            originX = cocoaCursor.x - size.width * 0.5
            originY = cocoaCursor.y + panelGapFromCursor
        }

        if let screen = screenContaining(cocoaPoint: cocoaCursor) {
            let f = screen.frame
            originX = min(max(originX, f.minX + 4), f.maxX - size.width - 4)
            originY = min(max(originY, f.minY + 4), f.maxY - size.height - 4)
        }

        let nextOrigin = NSPoint(x: originX.rounded(), y: originY.rounded())
        if lastReadoutOrigin != nextOrigin {
            lastReadoutOrigin = nextOrigin
            panel.setFrameOrigin(nextOrigin)
        }
        if !panel.isVisible {
            panel.orderFrontRegardless()
        }
    }

    func hideDragReadout() {
        lastReadoutOrigin = nil
        if dragReadoutPanel?.isVisible == true {
            dragReadoutPanel?.orderOut(nil)
        }
    }

    func hideAll() {
        isVisible = false
        showDonePill = false
        hoveredSeamId = nil
        draggingSeamId = nil
        donePillScreenId = nil
        for (_, pool) in borderPools {
            pool.hideAll()
        }
        hideAllGuides()
        hideDragReadout()
        hideDonePill()
    }

    // MARK: - 内部面板定位与坐标转换

    private func hideAllGuides() {
        for (_, pool) in guidePools {
            pool.hideAll()
        }
    }

    private func showOrUpdateDonePill(preferredCursorCGPoint: CGPoint?) {
        if donePillPanel == nil {
            let view = CalibrationDonePillView(frame: NSRect(x: 0, y: 0, width: 320, height: 60))
            view.onDoneClicked = onDoneClicked
            let size = view.preferredSize()
            view.frame = NSRect(origin: .zero, size: size)
            let panel = CalibrationInteractivePillPanel(contentRect: view.frame)
            panel.contentView = view
            donePillPanel = panel
            donePillView = view
        }

        guard let panel = donePillPanel, let view = donePillView else { return }
        let size = view.preferredSize()
        if panel.frame.size != size {
            panel.setContentSize(size)
            view.frame = NSRect(origin: .zero, size: size)
        }

        let targetScreen: NSScreen? = {
            if let screenId = donePillScreenId,
               let matched = NSScreen.screens.first(where: { Self.displayId(for: $0) == screenId }) {
                return matched
            }
            if let pt = preferredCursorCGPoint,
               let containing = screenContaining(cocoaPoint: cgPointToCocoa(pt)) {
                donePillScreenId = Self.displayId(for: containing)
                return containing
            }
            let fallback = NSScreen.main ?? NSScreen.screens.first
            if let fallback {
                donePillScreenId = Self.displayId(for: fallback)
            }
            return fallback
        }()

        if let screen = targetScreen {
            let sf = screen.frame
            let vf = screen.visibleFrame
            // AppKit y 向上坐标系：视觉顶边须距屏幕物理顶边至少 84.0pt（避让 76pt 顶边蓝带与双向胶囊），且距工作区顶边至少 24.0pt
            let pillVisualTopInset: CGFloat = 10.0 // outerShadowInset
            let targetVisualTopY = min(
                sf.maxY - Self.donePillPhysicalTopInsetPt,
                vf.maxY - Self.donePillVisibleTopInsetPt
            )
            let originX = (vf.midX - size.width * 0.5).rounded()
            let rawOriginY = (targetVisualTopY - size.height + pillVisualTopInset).rounded()
            let originY = max(vf.minY + 8.0, rawOriginY)
            let targetFrame = NSRect(origin: NSPoint(x: originX, y: originY), size: size)
            if !framesNearlyEqual(panel.frame, targetFrame) {
                panel.setFrame(targetFrame, display: true)
            }
        }

        if !panel.isVisible {
            panel.orderFrontRegardless()
        }
        // 暴露精确可点区域（去掉透明阴影边距）的 CG 坐标供 SoftKvmController 钩子放行
        let visualCocoaRect = panel.frame.insetBy(dx: 8.0, dy: 8.0)
        donePillCGFrame = cocoaRectToCG(visualCocoaRect)
    }

    private func hideDonePill() {
        donePillCGFrame = nil
        if donePillPanel?.isVisible == true {
            donePillPanel?.orderOut(nil)
        }
    }

    private func edgeStripCGRect(for disp: PeerDisplayDescriptor, edge: PeerScreenEdge) -> CGRect {
        let t = Double(Self.edgeStripThicknessPt)
        switch edge {
        case .left:
            return CGRect(x: disp.boundsX, y: disp.boundsY, width: t, height: disp.boundsH)
        case .right:
            return CGRect(x: disp.boundsX + disp.boundsW - t, y: disp.boundsY, width: t, height: disp.boundsH)
        case .top:
            return CGRect(x: disp.boundsX, y: disp.boundsY, width: disp.boundsW, height: t)
        case .bottom:
            return CGRect(x: disp.boundsX, y: disp.boundsY + disp.boundsH - t, width: disp.boundsW, height: t)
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

    private func cgPointToCocoa(_ pt: CGPoint) -> NSPoint {
        NSPoint(x: pt.x, y: cachedMainDisplayHeight - pt.y)
    }

    private func cgRectToCocoa(_ rect: CGRect) -> NSRect {
        NSRect(
            x: rect.origin.x,
            y: cachedMainDisplayHeight - (rect.origin.y + rect.size.height),
            width: rect.size.width,
            height: rect.size.height
        )
    }

    private func cocoaRectToCG(_ rect: NSRect) -> CGRect {
        CGRect(
            x: rect.origin.x,
            y: cachedMainDisplayHeight - (rect.origin.y + rect.size.height),
            width: rect.size.width,
            height: rect.size.height
        )
    }

    private func screenContaining(cocoaPoint: NSPoint) -> NSScreen? {
        NSScreen.screens.first(where: { NSMouseInRect(cocoaPoint, $0.frame, false) }) ?? NSScreen.main
    }

    private func framesNearlyEqual(_ a: NSRect, _ b: NSRect) -> Bool {
        abs(a.origin.x - b.origin.x) < 0.5
            && abs(a.origin.y - b.origin.y) < 0.5
            && abs(a.size.width - b.size.width) < 0.5
            && abs(a.size.height - b.size.height) < 0.5
    }

    private static func displayId(for screen: NSScreen) -> CGDirectDisplayID? {
        guard let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
            return nil
        }
        return CGDirectDisplayID(num.uint32Value)
    }
}
