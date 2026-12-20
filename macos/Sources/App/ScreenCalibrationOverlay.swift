import AppKit
import CoreGraphics
import Foundation

// MARK: - P2 主题视觉令牌桥接（仅替换色彩令牌；零改动物理坐标、标尺间距与接缝命中热区）

private struct CalibrationOverlayVisualPalette {
    let terracottaEdge: NSColor
    let terracottaGlow0: NSColor
    let terracottaGlowClear: NSColor
    let terracottaBracket: NSColor

    let tealRailNormal: NSColor
    let tealRailActive: NSColor
    let tealHaloKeyline: NSColor
    let iceCoreNormal: NSColor
    let iceCoreActive: NSColor

    let tealGlow0: NSColor
    let tealGlow1: NSColor
    let tealGlow2: NSColor
    let tealGlowClear: NSColor

    let tealActiveGlow0: NSColor
    let tealActiveGlow1: NSColor
    let tealActiveGlow2: NSColor

    let rulerDarkBacking: NSColor
    let rulerMajorNormal: NSColor
    let rulerMajorActive: NSColor
    let rulerMinorNormal: NSColor
    let rulerMinorActive: NSColor
    let rulerNumeralBacking: NSColor
    let tStopDarkBacking: NSColor
    let tStopNormal: NSColor
    let tStopActive: NSColor

    let handleBackingNormal: NSColor
    let handleBackingActive: NSColor
    let handleBorderNormal: NSColor
    let handleBorderActive: NSColor
    let handleInnerRim: NSColor
    let handleChevronNormal: NSColor
    let handleChevronActive: NSColor
    let handleKnurlNormal: NSColor
    let handleKnurlActive: NSColor

    let guideDarkBacking: NSColor
    let guideCoreNormal: NSColor
    let guideCoreEmphasized: NSColor
    let guideHaloEmphasized: NSColor

    let readoutFill: NSColor
    let readoutBorder: NSColor
    let readoutRim: NSColor
    let readoutDot: NSColor
    let readoutInk: NSColor

    let pillFill: NSColor
    let pillOuterBorder: NSColor
    let pillTopRim: NSColor
    let pillLegendBlocked: NSColor
    let pillLegendPassable: NSColor
    let pillHintInk: NSColor
    let pillDivider: NSColor
    let pillButtonFillNormal: NSColor
    let pillButtonFillHover: NSColor
    let pillButtonFillPressed: NSColor
    let pillButtonRimNormal: NSColor
    let pillButtonRimHover: NSColor
    let pillButtonLabel: NSColor

    static let legacy = CalibrationOverlayVisualPalette(
        terracottaEdge: NSColor(srgbRed: 166.0 / 255.0, green: 107.0 / 255.0, blue: 96.0 / 255.0, alpha: 0.72),
        terracottaGlow0: NSColor(srgbRed: 166.0 / 255.0, green: 107.0 / 255.0, blue: 96.0 / 255.0, alpha: 0.22),
        terracottaGlowClear: NSColor(srgbRed: 166.0 / 255.0, green: 107.0 / 255.0, blue: 96.0 / 255.0, alpha: 0.0),
        terracottaBracket: NSColor(srgbRed: 166.0 / 255.0, green: 107.0 / 255.0, blue: 96.0 / 255.0, alpha: 0.56),

        tealRailNormal: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.96),
        tealRailActive: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0),
        tealHaloKeyline: NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 14.0 / 255.0, alpha: 0.45),
        iceCoreNormal: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.94),
        iceCoreActive: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.98),

        tealGlow0: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.46),
        tealGlow1: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.14),
        tealGlow2: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.035),
        tealGlowClear: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.0),

        tealActiveGlow0: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.58),
        tealActiveGlow1: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.24),
        tealActiveGlow2: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.06),

        rulerDarkBacking: NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 14.0 / 255.0, alpha: 0.55),
        rulerMajorNormal: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.78),
        rulerMajorActive: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.90),
        rulerMinorNormal: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.44),
        rulerMinorActive: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.62),
        rulerNumeralBacking: NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 14.0 / 255.0, alpha: 0.85),
        tStopDarkBacking: NSColor(srgbRed: 12.0 / 255.0, green: 14.0 / 255.0, blue: 18.0 / 255.0, alpha: 0.55),
        tStopNormal: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0),
        tStopActive: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 1.0),

        handleBackingNormal: NSColor(srgbRed: 19.0 / 255.0, green: 21.0 / 255.0, blue: 24.0 / 255.0, alpha: 0.88),
        handleBackingActive: NSColor(srgbRed: 19.0 / 255.0, green: 21.0 / 255.0, blue: 24.0 / 255.0, alpha: 0.95),
        handleBorderNormal: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.82),
        handleBorderActive: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 0.98),
        handleInnerRim: NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.18),
        handleChevronNormal: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.92),
        handleChevronActive: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 1.0),
        handleKnurlNormal: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 1.0),
        handleKnurlActive: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0),

        guideDarkBacking: NSColor(srgbRed: 10.0 / 255.0, green: 12.0 / 255.0, blue: 16.0 / 255.0, alpha: 0.68),
        guideCoreNormal: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.96),
        guideCoreEmphasized: NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 1.0),
        guideHaloEmphasized: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 0.52),

        readoutFill: NSColor(srgbRed: 19.0 / 255.0, green: 21.0 / 255.0, blue: 24.0 / 255.0, alpha: 0.92),
        readoutBorder: NSColor(srgbRed: 42.0 / 255.0, green: 168.0 / 255.0, blue: 154.0 / 255.0, alpha: 0.58),
        readoutRim: NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.16),
        readoutDot: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0),
        readoutInk: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 1.0),

        pillFill: NSColor(srgbRed: 19.0 / 255.0, green: 21.0 / 255.0, blue: 24.0 / 255.0, alpha: 0.88),
        pillOuterBorder: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.28),
        pillTopRim: NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.18),
        pillLegendBlocked: NSColor(srgbRed: 166.0 / 255.0, green: 107.0 / 255.0, blue: 96.0 / 255.0, alpha: 0.85),
        pillLegendPassable: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 1.0),
        pillHintInk: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.90),
        pillDivider: NSColor(srgbRed: 232.0 / 255.0, green: 237.0 / 255.0, blue: 242.0 / 255.0, alpha: 0.16),
        pillButtonFillNormal: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.12),
        pillButtonFillHover: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 0.24),
        pillButtonFillPressed: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 0.34),
        pillButtonRimNormal: NSColor(srgbRed: 236.0 / 255.0, green: 254.0 / 255.0, blue: 255.0 / 255.0, alpha: 0.22),
        pillButtonRimHover: NSColor(srgbRed: 94.0 / 255.0, green: 234.0 / 255.0, blue: 212.0 / 255.0, alpha: 0.58),
        pillButtonLabel: NSColor(srgbRed: 244.0 / 255.0, green: 248.0 / 255.0, blue: 250.0 / 255.0, alpha: 1.0)
    )

    static func from(themePalette: UIThemePaletteBridge?) -> CalibrationOverlayVisualPalette {
        guard let themePalette else { return .legacy }
        let slots = themePalette.slots(for: .layout05)
        let pal = themePalette.snapshot.palette
        let passableBase = (slots.indicator ?? pal.positive).nsColor
        let passableBright = passableBase.blended(withFraction: 0.36, of: NSColor.white) ?? passableBase
        let blockedBase = pal.error.nsColor
        let darkSurface = themePalette.isDark
            ? (slots.fill ?? pal.surface).nsColor
            : (slots.fill ?? pal.selected).nsColor
        let lightInk = themePalette.isDark
            ? (slots.text ?? pal.ink).nsColor
            : (slots.text ?? pal.onSelected).nsColor
        let backingAlpha: CGFloat = (themePalette.reduceTransparency || themePalette.isHighContrast) ? 0.98 : 0.90
        let hcBoost: CGFloat = themePalette.isHighContrast ? 0.14 : 0.0
        let darkBacking = NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 14.0 / 255.0, alpha: min(0.85, 0.58 + hcBoost))

        return CalibrationOverlayVisualPalette(
            terracottaEdge: blockedBase.withAlphaComponent(min(0.95, 0.74 + hcBoost)),
            terracottaGlow0: blockedBase.withAlphaComponent(themePalette.reduceTransparency ? 0.12 : 0.22),
            terracottaGlowClear: blockedBase.withAlphaComponent(0.0),
            terracottaBracket: blockedBase.withAlphaComponent(min(0.90, 0.58 + hcBoost)),

            tealRailNormal: passableBase.withAlphaComponent(0.96),
            tealRailActive: passableBright.withAlphaComponent(1.0),
            tealHaloKeyline: darkBacking,
            iceCoreNormal: lightInk.withAlphaComponent(0.94),
            iceCoreActive: lightInk.withAlphaComponent(1.0),

            tealGlow0: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.24 : 0.44),
            tealGlow1: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.08 : 0.14),
            tealGlow2: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.02 : 0.035),
            tealGlowClear: passableBase.withAlphaComponent(0.0),

            tealActiveGlow0: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.30 : 0.56),
            tealActiveGlow1: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.12 : 0.24),
            tealActiveGlow2: passableBase.withAlphaComponent(themePalette.reduceTransparency ? 0.03 : 0.06),

            rulerDarkBacking: darkBacking,
            rulerMajorNormal: lightInk.withAlphaComponent(0.80),
            rulerMajorActive: lightInk.withAlphaComponent(0.94),
            rulerMinorNormal: lightInk.withAlphaComponent(0.46),
            rulerMinorActive: lightInk.withAlphaComponent(0.66),
            rulerNumeralBacking: NSColor(srgbRed: 8.0 / 255.0, green: 10.0 / 255.0, blue: 14.0 / 255.0, alpha: 0.86),
            tStopDarkBacking: darkBacking,
            tStopNormal: passableBright.withAlphaComponent(1.0),
            tStopActive: lightInk.withAlphaComponent(1.0),

            handleBackingNormal: darkSurface.withAlphaComponent(backingAlpha),
            handleBackingActive: darkSurface.withAlphaComponent(min(1.0, backingAlpha + 0.06)),
            handleBorderNormal: passableBase.withAlphaComponent(min(1.0, 0.84 + hcBoost)),
            handleBorderActive: passableBright.withAlphaComponent(1.0),
            handleInnerRim: pal.rim.nsColor.withAlphaComponent(0.24),
            handleChevronNormal: lightInk.withAlphaComponent(0.92),
            handleChevronActive: lightInk.withAlphaComponent(1.0),
            handleKnurlNormal: passableBase.withAlphaComponent(1.0),
            handleKnurlActive: passableBright.withAlphaComponent(1.0),

            guideDarkBacking: NSColor(srgbRed: 10.0 / 255.0, green: 12.0 / 255.0, blue: 16.0 / 255.0, alpha: 0.70),
            guideCoreNormal: lightInk.withAlphaComponent(0.96),
            guideCoreEmphasized: lightInk.withAlphaComponent(1.0),
            guideHaloEmphasized: passableBright.withAlphaComponent(0.52),

            readoutFill: darkSurface.withAlphaComponent(min(0.98, backingAlpha + 0.04)),
            readoutBorder: passableBase.withAlphaComponent(min(0.95, 0.62 + hcBoost)),
            readoutRim: pal.rim.nsColor.withAlphaComponent(0.20),
            readoutDot: passableBright.withAlphaComponent(1.0),
            readoutInk: lightInk.withAlphaComponent(1.0),

            pillFill: darkSurface.withAlphaComponent(backingAlpha),
            pillOuterBorder: (slots.line ?? pal.rim).nsColor.withAlphaComponent(min(0.85, 0.34 + hcBoost)),
            pillTopRim: pal.rim.nsColor.withAlphaComponent(0.22),
            pillLegendBlocked: blockedBase.withAlphaComponent(0.88),
            pillLegendPassable: passableBright.withAlphaComponent(1.0),
            pillHintInk: lightInk.withAlphaComponent(0.92),
            pillDivider: lightInk.withAlphaComponent(0.18),
            pillButtonFillNormal: lightInk.withAlphaComponent(0.14),
            pillButtonFillHover: passableBright.withAlphaComponent(0.26),
            pillButtonFillPressed: passableBright.withAlphaComponent(0.36),
            pillButtonRimNormal: lightInk.withAlphaComponent(0.26),
            pillButtonRimHover: passableBright.withAlphaComponent(0.64),
            pillButtonLabel: lightInk.withAlphaComponent(1.0)
        )
    }
}

// MARK: - 方案 C macOS 实屏校准浮层（哑光赤陶丝 + 冰川青光轨 + 物理世界对齐标尺 + 曜石游标滑块 + 双衬底光学准线 + 双色图例完成胶囊）

private final class CalibrationClickThroughPanel: NSPanel {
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
    }
}

private final class CalibrationInteractivePillPanel: NSPanel {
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
        level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 2)
        isOpaque = false
        backgroundColor = .clear
        hasShadow = false
        ignoresMouseEvents = false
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
    }
}

// MARK: - 1. 单边 76pt 哑光赤陶丝 / 冰川青光轨（45°斜接防混色）+ 物理世界对齐标尺 + T 形端点止点 + 曜石游标滑块视图（isFlipped = true）

private final class CalibrationEdgeStripView: NSView {
    struct RenderState: Equatable {
        var edge: PeerScreenEdge = .right
        var segments: [DisplayEdgeSegment] = []
        var hoveredSeamId: String? = nil
        var draggingSeamId: String? = nil
        var worldOriginMm: Double = 0.0
        var mmPerLogicalPt: Double = 0.0
    }

    var renderState = RenderState() {
        didSet {
            if renderState != oldValue {
                needsDisplay = true
            }
        }
    }

    /// 免辅助功能（Zero-TCC）原生直拖开关：仅当面板存在可通行蓝缝且处于直通模式时为 true
    var directCaptureEnabled: Bool = false {
        didSet {
            if directCaptureEnabled != oldValue {
                if !directCaptureEnabled {
                    isDirectDragging = false
                    lastDragCocoaPoint = nil
                }
                updateTrackingAreas()
            }
        }
    }

    var primaryScreenHeightProvider: (() -> CGFloat)?
    var onDirectMouseMoved: ((CGPoint) -> Void)?
    var onDirectMouseDown: ((CGPoint) -> Bool)?
    var onDirectMouseDragged: ((Double, Double) -> Void)?
    var onDirectMouseUp: (() -> Void)?

    private var trackingAreaRef: NSTrackingArea?
    private var isDirectDragging: Bool = false
    private var lastDragCocoaPoint: CGPoint?

    static let seamHitSlopPt: CGFloat = 38.0

    override var isOpaque: Bool { false }
    override var isFlipped: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { directCaptureEnabled }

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

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let existing = trackingAreaRef {
            removeTrackingArea(existing)
            trackingAreaRef = nil
        }
        guard directCaptureEnabled else { return }
        let area = NSTrackingArea(
            rect: .zero,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingAreaRef = area
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard directCaptureEnabled else { return nil }
        let local = convert(point, from: superview)
        guard bounds.contains(local) else { return nil }
        if isDirectDragging {
            return self
        }
        return isLocalPointInPassableSeam(local) ? self : nil
    }

    private func isLocalPointInPassableSeam(_ local: NSPoint) -> Bool {
        let edge = renderState.edge
        let inwardDist: Double
        let tangentPt: Double
        switch edge {
        case .left:
            inwardDist = Double(local.x)
            tangentPt = Double(local.y)
        case .right:
            inwardDist = Double(bounds.width - local.x)
            tangentPt = Double(local.y)
        case .top:
            inwardDist = Double(local.y)
            tangentPt = Double(local.x)
        case .bottom:
            inwardDist = Double(bounds.height - local.y)
            tangentPt = Double(local.x)
        }

        for seg in renderState.segments where seg.isBlueSeam {
            if SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(
                inwardDistPt: inwardDist,
                tangentPt: tangentPt,
                segmentStartPt: seg.startLogical,
                segmentEndPt: seg.endLogical
            ) {
                return true
            }
            if inwardDist >= -2.0 && inwardDist <= Double(Self.seamHitSlopPt)
                && tangentPt >= seg.startLogical - 2.0 && tangentPt <= seg.endLogical + 2.0 {
                return true
            }
        }
        return false
    }

    private func cgScreenPoint(for event: NSEvent) -> CGPoint {
        let cocoaPt: NSPoint
        if let win = window {
            cocoaPt = win.convertPoint(toScreen: event.locationInWindow)
        } else {
            cocoaPt = NSEvent.mouseLocation
        }
        let primaryH = primaryScreenHeightProvider?()
            ?? NSScreen.screens.first(where: { $0.frame.origin == .zero })?.frame.height
            ?? NSScreen.main?.frame.height
            ?? 1080.0
        return CalibrationCoordinateTransform.cocoaScreenPointToCG(cocoaPt, primaryScreenHeight: primaryH)
    }

    override func mouseMoved(with event: NSEvent) {
        guard directCaptureEnabled else {
            super.mouseMoved(with: event)
            return
        }
        onDirectMouseMoved?(cgScreenPoint(for: event))
    }

    override func mouseExited(with event: NSEvent) {
        guard directCaptureEnabled else {
            super.mouseExited(with: event)
            return
        }
        onDirectMouseMoved?(cgScreenPoint(for: event))
    }

    override func mouseDown(with event: NSEvent) {
        guard directCaptureEnabled else {
            super.mouseDown(with: event)
            return
        }
        let cgPt = cgScreenPoint(for: event)
        lastDragCocoaPoint = NSEvent.mouseLocation
        isDirectDragging = (onDirectMouseDown?(cgPt) == true)
        if !isDirectDragging {
            lastDragCocoaPoint = nil
        }
    }

    override func mouseDragged(with event: NSEvent) {
        guard directCaptureEnabled && isDirectDragging else {
            super.mouseDragged(with: event)
            return
        }
        let currentCocoa = NSEvent.mouseLocation
        let delta = CalibrationCoordinateTransform.appKitDragDeltaToCG(
            eventDeltaX: event.deltaX,
            eventDeltaY: event.deltaY,
            previousCocoaPoint: lastDragCocoaPoint,
            currentCocoaPoint: currentCocoa
        )
        lastDragCocoaPoint = currentCocoa
        onDirectMouseDragged?(delta.dx, delta.dy)
    }

    override func mouseUp(with event: NSEvent) {
        if isDirectDragging {
            isDirectDragging = false
            lastDragCocoaPoint = nil
            onDirectMouseUp?()
        } else {
            super.mouseUp(with: event)
        }
    }

    // 方案 C 与 Windows 端逐数值 1:1 对齐的几何常量（1 pt ≡ 1 DIP）
    private static let terracottaEdgeThickness: CGFloat = 3.0
    private static let terracottaGlowDepth: CGFloat = 16.0
    private static let cornerBracketInset: CGFloat = 7.5
    private static let cornerBracketArm: CGFloat = 9.0
    private static let cornerBracketLineWidth: CGFloat = 1.15

    private static let tealRailThickness: CGFloat = 5.0
    private static let tealCoreThickness: CGFloat = 1.5
    private static let tealHaloKeylineThickness: CGFloat = 1.5
    private static let tealGlowDepth: CGFloat = 38.0

    private static let tealActiveRailThickness: CGFloat = 7.0
    private static let tealActiveCoreThickness: CGFloat = 1.8
    private static let tealActiveGlowDepth: CGFloat = 46.0

    private static let badgeEdgeInset: CGFloat = 10.0
    private static let badgeFullSegmentMinPt: CGFloat = 96.0
    private static let badgeMinSegmentPt: CGFloat = 36.0
    private static let miterOverlapEps: CGFloat = 0.35

    // 方案 C 核心色板 Token（由 CalibrationOverlayVisualPalette 承载，nil 主题时 100% 保持原经典色值）
    var visualPalette: CalibrationOverlayVisualPalette = .legacy {
        didSet { needsDisplay = true }
    }

    private static let rulerFont = NSFont.monospacedDigitSystemFont(ofSize: 10.5, weight: .medium)

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        let vp = visualPalette
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let edge = renderState.edge
        let colorSpace = CGColorSpace(name: CGColorSpace.sRGB)

        // Pass 1：45° 斜接梯形裁剪内绘制全部赤陶丝 / 冰川青主轨与指数内晕（彻底杜绝四角叠加混色）
        ctx.saveGState()
        let miterPath = buildMiterClipPath(for: edge)
        ctx.addPath(miterPath)
        ctx.clip()

        for seg in renderState.segments {
            let start = CGFloat(seg.startLogical)
            let end = CGFloat(seg.endLogical)
            let length = end - start
            guard length > 0.5 else { continue }

            let isSeam = seg.isBlueSeam
            let isDragging = isSeam && seg.seamId != nil && seg.seamId == renderState.draggingSeamId
            let isActive = isSeam && seg.seamId != nil && (seg.seamId == renderState.hoveredSeamId || isDragging)

            if isSeam {
                let glowDepth = isActive ? Self.tealActiveGlowDepth : Self.tealGlowDepth
                let railDepth = isActive ? Self.tealActiveRailThickness : Self.tealRailThickness
                let coreDepth = isActive ? Self.tealActiveCoreThickness : Self.tealCoreThickness

                let segGlowRect = segmentRect(edge: edge, start: start, length: length, depth: glowDepth)
                let segRailRect = segmentRect(edge: edge, start: start, length: length, depth: railDepth)

                // 1. 高斯感指数内晕
                if let space = colorSpace {
                    let colors: [CGColor] = isActive
                        ? [vp.tealActiveGlow0.cgColor, vp.tealActiveGlow1.cgColor, vp.tealActiveGlow2.cgColor, vp.tealGlowClear.cgColor]
                        : [vp.tealGlow0.cgColor, vp.tealGlow1.cgColor, vp.tealGlow2.cgColor, vp.tealGlowClear.cgColor]
                    let locations: [CGFloat] = isActive ? [0.0, 0.28, 0.65, 1.0] : [0.0, 0.32, 0.70, 1.0]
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

                // 1.5. 青绿可通行光轨外侧 1.5pt 光学暗衬边（Halo Keyline: #080A0E @ 0.45），防止在纯青高饱和壁纸上融色
                let haloKeylineRect = railOuterHaloKeylineRect(
                    edge: edge,
                    start: start,
                    length: length,
                    railDepth: railDepth,
                    keylineDepth: Self.tealHaloKeylineThickness
                )
                ctx.setFillColor(vp.tealHaloKeyline.cgColor)
                ctx.fill(haloKeylineRect)

                // 2. 冰川青主轨（常态 5.0pt / 悬停拖动 7.0pt）
                ctx.setFillColor((isActive ? vp.tealRailActive : vp.tealRailNormal).cgColor)
                ctx.fill(segRailRect)

                // 3. 主轨中央光学冰白亮芯（常态 1.5pt / 激活 1.8pt）
                let coreRect = centeredFilamentRect(edge: edge, start: start, length: length, railDepth: railDepth, coreDepth: coreDepth)
                ctx.setFillColor((isActive ? vp.iceCoreActive : vp.iceCoreNormal).cgColor)
                ctx.fill(coreRect)
            } else {
                // 不可通行边：16.0pt 暖暗内晕 + 3.0pt 哑光赤陶实细边
                let segGlowRect = segmentRect(edge: edge, start: start, length: length, depth: Self.terracottaGlowDepth)
                let segEdgeRect = segmentRect(edge: edge, start: start, length: length, depth: Self.terracottaEdgeThickness)

                if let space = colorSpace,
                   let gradient = CGGradient(
                       colorsSpace: space,
                       colors: [vp.terracottaGlow0.cgColor, vp.terracottaGlowClear.cgColor] as CFArray,
                       locations: [0.0, 1.0]
                   ) {
                    let (gradStart, gradEnd) = gradientPoints(for: edge, in: segGlowRect)
                    ctx.saveGState()
                    ctx.clip(to: segGlowRect)
                    ctx.drawLinearGradient(gradient, start: gradStart, end: gradEnd, options: [])
                    ctx.restoreGState()
                }

                ctx.setFillColor(vp.terracottaEdge.cgColor)
                ctx.fill(segEdgeRect)
            }
        }

        ctx.restoreGState()

        // Pass 2：45° 裁切之外绘制四角 L 形折角标、物理世界对齐毫米标尺、建筑制图 T 形止点与熏黑曜石游标滑块
        drawCornerBracketsIfNeeded(in: ctx, edge: edge)

        for seg in renderState.segments where seg.isBlueSeam {
            let start = CGFloat(seg.startLogical)
            let end = CGFloat(seg.endLogical)
            let length = end - start
            guard length > 2.0 else { continue }

            let isDragging = seg.seamId != nil && seg.seamId == renderState.draggingSeamId
            let isActive = seg.seamId != nil && (seg.seamId == renderState.hoveredSeamId || isDragging)
            let railDepth = isActive ? Self.tealActiveRailThickness : Self.tealRailThickness

            // 物理世界对齐毫米刻度尺
            drawWorldAlignedMillimeterRuler(
                in: ctx,
                edge: edge,
                start: start,
                end: end,
                railDepth: railDepth,
                active: isActive
            )

            // 建筑制图 T 形端点止点
            drawArchitecturalTStops(
                in: ctx,
                edge: edge,
                start: start,
                end: end,
                railDepth: railDepth,
                active: isActive
            )

            // 熏黑曜石游标滑块手柄
            if length >= Self.badgeMinSegmentPt {
                let scale: CGFloat = length >= Self.badgeFullSegmentMinPt ? 1.0 : (length / Self.badgeFullSegmentMinPt)
                drawVernierDragHandle(
                    in: ctx,
                    edge: edge,
                    midpoint: (start + end) * 0.5,
                    scale: scale,
                    highlighted: isActive
                )
            }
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

    private func railOuterHaloKeylineRect(
        edge: PeerScreenEdge,
        start: CGFloat,
        length: CGFloat,
        railDepth: CGFloat,
        keylineDepth: CGFloat
    ) -> CGRect {
        switch edge {
        case .left:
            return CGRect(x: railDepth, y: start, width: keylineDepth, height: length)
        case .right:
            return CGRect(x: bounds.width - railDepth - keylineDepth, y: start, width: keylineDepth, height: length)
        case .top:
            return CGRect(x: start, y: railDepth, width: length, height: keylineDepth)
        case .bottom:
            return CGRect(x: start, y: bounds.height - railDepth - keylineDepth, width: length, height: keylineDepth)
        }
    }

    private func centeredFilamentRect(
        edge: PeerScreenEdge,
        start: CGFloat,
        length: CGFloat,
        railDepth: CGFloat,
        coreDepth: CGFloat
    ) -> CGRect {
        let inset = (railDepth - coreDepth) * 0.5
        switch edge {
        case .left:
            return CGRect(x: inset, y: start, width: coreDepth, height: length)
        case .right:
            return CGRect(x: bounds.width - inset - coreDepth, y: start, width: coreDepth, height: length)
        case .top:
            return CGRect(x: start, y: inset, width: length, height: coreDepth)
        case .bottom:
            return CGRect(x: start, y: bounds.height - inset - coreDepth, width: length, height: coreDepth)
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

    /// 四角精密 L 形折角标：仅在 `.top` 面板画左上/右上角、在 `.bottom` 面板画左下/右下角，防止横纵面板重叠双画
    private func drawCornerBracketsIfNeeded(in ctx: CGContext, edge: PeerScreenEdge) {
        guard edge == .top || edge == .bottom else { return }
        let w = bounds.width
        let h = bounds.height
        let inset = Self.cornerBracketInset
        let arm = Self.cornerBracketArm
        guard w > inset * 2.0 + arm, h > inset + arm else { return }

        ctx.saveGState()
        ctx.setStrokeColor(visualPalette.terracottaBracket.cgColor)
        ctx.setLineWidth(Self.cornerBracketLineWidth)
        ctx.setLineCap(.square)

        if edge == .top {
            // 左上角
            ctx.move(to: CGPoint(x: inset + arm, y: inset))
            ctx.addLine(to: CGPoint(x: inset, y: inset))
            ctx.addLine(to: CGPoint(x: inset, y: inset + arm))
            // 右上角
            ctx.move(to: CGPoint(x: w - inset - arm, y: inset))
            ctx.addLine(to: CGPoint(x: w - inset, y: inset))
            ctx.addLine(to: CGPoint(x: w - inset, y: inset + arm))
        } else {
            // 左下角
            ctx.move(to: CGPoint(x: inset + arm, y: h - inset))
            ctx.addLine(to: CGPoint(x: inset, y: h - inset))
            ctx.addLine(to: CGPoint(x: inset, y: h - inset - arm))
            // 右下角
            ctx.move(to: CGPoint(x: w - inset - arm, y: h - inset))
            ctx.addLine(to: CGPoint(x: w - inset, y: h - inset))
            ctx.addLine(to: CGPoint(x: w - inset, y: h - inset - arm))
        }

        ctx.strokePath()
        ctx.restoreGState()
    }

    /// 物理世界单向对齐毫米刻度尺（每 10mm 小刻度 / 每 50mm 主刻度与数字，双背景暗衬底保障纯白/纯黑均清晰）
    private func drawWorldAlignedMillimeterRuler(
        in ctx: CGContext,
        edge: PeerScreenEdge,
        start: CGFloat,
        end: CGFloat,
        railDepth: CGFloat,
        active: Bool
    ) {
        let mmPerPt = renderState.mmPerLogicalPt
        let originMm = renderState.worldOriginMm
        guard mmPerPt > 1e-6, mmPerPt.isFinite, originMm.isFinite else { return }
        guard end - start > 10.0 else { return }

        let startWorldMm = originMm + Double(start) * mmPerPt
        let endWorldMm = originMm + Double(end) * mmPerPt
        let firstTickMm = Int(ceil(startWorldMm / 10.0)) * 10
        let lastTickMm = Int(floor(endWorldMm / 10.0)) * 10
        guard firstTickMm <= lastTickMm, (lastTickMm - firstTickMm) / 10 <= 2000 else { return }

        let w = bounds.width
        let h = bounds.height
        let baseOffset = railDepth + 1.0
        let mid = (start + end) * 0.5
        let majorColor = active ? visualPalette.rulerMajorActive : visualPalette.rulerMajorNormal
        let minorColor = active ? visualPalette.rulerMinorActive : visualPalette.rulerMinorNormal
        let numeralAttrs: [NSAttributedString.Key: Any] = [
            .font: Self.rulerFont,
            .foregroundColor: majorColor,
        ]
        let backingNumeralAttrs: [NSAttributedString.Key: Any] = [
            .font: Self.rulerFont,
            .foregroundColor: visualPalette.rulerNumeralBacking,
        ]

        ctx.saveGState()
        ctx.setLineCap(.butt)

        var wMm = firstTickMm
        while wMm <= lastTickMm {
            let localPt = CGFloat((Double(wMm) - originMm) / mmPerPt)
            let alignedPos = localPt.rounded() + 0.5
            if alignedPos >= start + 5.0 && alignedPos <= end - 5.0 {
                let isMajor = ((wMm % 50) + 50) % 50 == 0
                let tickLen: CGFloat = isMajor ? 11.5 : 5.5
                let tickWidth: CGFloat = isMajor ? 1.15 : 0.9

                let p0: CGPoint
                let p1: CGPoint
                switch edge {
                case .left:
                    p0 = CGPoint(x: baseOffset, y: alignedPos)
                    p1 = CGPoint(x: baseOffset + tickLen, y: alignedPos)
                case .right:
                    p0 = CGPoint(x: w - baseOffset, y: alignedPos)
                    p1 = CGPoint(x: w - baseOffset - tickLen, y: alignedPos)
                case .top:
                    p0 = CGPoint(x: alignedPos, y: baseOffset)
                    p1 = CGPoint(x: alignedPos, y: baseOffset + tickLen)
                case .bottom:
                    p0 = CGPoint(x: alignedPos, y: h - baseOffset)
                    p1 = CGPoint(x: alignedPos, y: h - baseOffset - tickLen)
                }

                // 暗衬底（#080A0E @ 0.55，线宽 +1.0pt）
                ctx.setStrokeColor(visualPalette.rulerDarkBacking.cgColor)
                ctx.setLineWidth(tickWidth + 1.0)
                ctx.move(to: p0)
                ctx.addLine(to: p1)
                ctx.strokePath()

                // 精密亮刻度
                ctx.setStrokeColor((isMajor ? majorColor : minorColor).cgColor)
                ctx.setLineWidth(tickWidth)
                ctx.move(to: p0)
                ctx.addLine(to: p1)
                ctx.strokePath()

                // 50mm 主刻度数字（避开游标滑块中点 ±56pt 与端点 ±18pt）
                if isMajor && abs(alignedPos - mid) > 56.0 && alignedPos > start + 18.0 && alignedPos < end - 18.0 {
                    let label = "\(abs(wMm))"
                    let attrStr = NSAttributedString(string: label, attributes: numeralAttrs)
                    let strSize = attrStr.size()
                    let textOrigin: CGPoint
                    switch edge {
                    case .left:
                        textOrigin = CGPoint(x: baseOffset + tickLen + 4.0, y: alignedPos - strSize.height * 0.5)
                    case .right:
                        textOrigin = CGPoint(x: w - baseOffset - tickLen - 4.0 - strSize.width, y: alignedPos - strSize.height * 0.5)
                    case .top:
                        textOrigin = CGPoint(x: alignedPos - strSize.width * 0.5, y: baseOffset + tickLen + 4.0)
                    case .bottom:
                        textOrigin = CGPoint(x: alignedPos - strSize.width * 0.5, y: h - baseOffset - tickLen - 4.0 - strSize.height)
                    }

                    // 锐利 1pt 暗衬描边/偏移底字（#080A0E @ 0.85），零高斯模糊开销，纯白/纯黑背景均清晰
                    let backingStr = NSAttributedString(string: label, attributes: backingNumeralAttrs)
                    backingStr.draw(at: CGPoint(x: textOrigin.x + 0.8, y: textOrigin.y + 0.8))
                    backingStr.draw(at: CGPoint(x: textOrigin.x - 0.6, y: textOrigin.y))
                    attrStr.draw(at: textOrigin)
                }
            }
            wMm += 10
        }

        ctx.restoreGState()
    }

    /// 建筑制图 T 形端点止点（长 14pt 常态 / 18pt 悬停拖动，内端 ±3.5pt 短横帽，先暗衬 3.2pt 再冰川青亮丝 1.5pt）
    private func drawArchitecturalTStops(
        in ctx: CGContext,
        edge: PeerScreenEdge,
        start: CGFloat,
        end: CGFloat,
        railDepth: CGFloat,
        active: Bool
    ) {
        let w = bounds.width
        let h = bounds.height
        let tStopLen: CGFloat = active ? 18.0 : 14.0
        let totalReach = railDepth + tStopLen
        let tCapHalf: CGFloat = 3.5
        let span = edge.isVerticalBoundary ? h : w
        let endpoints: [CGFloat] = [
            max(1.5, min(span - 1.5, start)),
            max(1.5, min(span - 1.5, end)),
        ]

        ctx.saveGState()
        ctx.setLineCap(.butt)

        for pos in endpoints {
            let stemStart: CGPoint
            let stemEnd: CGPoint
            let capStart: CGPoint
            let capEnd: CGPoint
            switch edge {
            case .left:
                stemStart = CGPoint(x: 0, y: pos)
                stemEnd = CGPoint(x: totalReach, y: pos)
                capStart = CGPoint(x: totalReach, y: max(1.0, pos - tCapHalf))
                capEnd = CGPoint(x: totalReach, y: min(h - 1.0, pos + tCapHalf))
            case .right:
                stemStart = CGPoint(x: w, y: pos)
                stemEnd = CGPoint(x: w - totalReach, y: pos)
                capStart = CGPoint(x: w - totalReach, y: max(1.0, pos - tCapHalf))
                capEnd = CGPoint(x: w - totalReach, y: min(h - 1.0, pos + tCapHalf))
            case .top:
                stemStart = CGPoint(x: pos, y: 0)
                stemEnd = CGPoint(x: pos, y: totalReach)
                capStart = CGPoint(x: max(1.0, pos - tCapHalf), y: totalReach)
                capEnd = CGPoint(x: min(w - 1.0, pos + tCapHalf), y: totalReach)
            case .bottom:
                stemStart = CGPoint(x: pos, y: h)
                stemEnd = CGPoint(x: pos, y: h - totalReach)
                capStart = CGPoint(x: max(1.0, pos - tCapHalf), y: h - totalReach)
                capEnd = CGPoint(x: min(w - 1.0, pos + tCapHalf), y: h - totalReach)
            }

            // 暗衬底 3.2pt
            ctx.setStrokeColor(visualPalette.tStopDarkBacking.cgColor)
            ctx.setLineWidth(3.2)
            ctx.move(to: stemStart)
            ctx.addLine(to: stemEnd)
            ctx.move(to: capStart)
            ctx.addLine(to: capEnd)
            ctx.strokePath()

            // 冰川青亮丝 1.5pt
            ctx.setStrokeColor((active ? visualPalette.tStopActive : visualPalette.tStopNormal).cgColor)
            ctx.setLineWidth(1.5)
            ctx.move(to: stemStart)
            ctx.addLine(to: stemEnd)
            ctx.move(to: capStart)
            ctx.addLine(to: capEnd)
            ctx.strokePath()
        }

        ctx.restoreGState()
    }

    /// 熏黑曜石游标滑块手柄（长轴 94/102pt × 短轴 36/40pt，内缩 10pt，双翼纤细 chevron + 3 道防滑滚花短线）
    private func drawVernierDragHandle(
        in ctx: CGContext,
        edge: PeerScreenEdge,
        midpoint: CGFloat,
        scale: CGFloat,
        highlighted: Bool
    ) {
        ctx.saveGState()

        let badgeLong: CGFloat = (highlighted ? 102.0 : 94.0) * scale
        let badgeShort: CGFloat = (highlighted ? 40.0 : 36.0) * scale
        let insetFromEdge: CGFloat = Self.badgeEdgeInset
        let borderWidth: CGFloat = (highlighted ? 2.0 : 1.5) * scale
        let clampMargin = badgeLong * 0.5 + borderWidth + 2.0

        let badgeRect: CGRect
        switch edge {
        case .left:
            let clampedMidY = min(max(midpoint, clampMargin), max(clampMargin, bounds.height - clampMargin))
            badgeRect = CGRect(
                x: insetFromEdge,
                y: clampedMidY - badgeLong * 0.5,
                width: badgeShort,
                height: badgeLong
            )
        case .right:
            let clampedMidY = min(max(midpoint, clampMargin), max(clampMargin, bounds.height - clampMargin))
            badgeRect = CGRect(
                x: bounds.width - insetFromEdge - badgeShort,
                y: clampedMidY - badgeLong * 0.5,
                width: badgeShort,
                height: badgeLong
            )
        case .top:
            let clampedMidX = min(max(midpoint, clampMargin), max(clampMargin, bounds.width - clampMargin))
            badgeRect = CGRect(
                x: clampedMidX - badgeLong * 0.5,
                y: insetFromEdge,
                width: badgeLong,
                height: badgeShort
            )
        case .bottom:
            let clampedMidX = min(max(midpoint, clampMargin), max(clampMargin, bounds.width - clampMargin))
            badgeRect = CGRect(
                x: clampedMidX - badgeLong * 0.5,
                y: bounds.height - insetFromEdge - badgeShort,
                width: badgeLong,
                height: badgeShort
            )
        }

        let radius = min(badgeRect.width, badgeRect.height) * 0.5
        let pillPath = CGPath(roundedRect: badgeRect, cornerWidth: radius, cornerHeight: radius, transform: nil)

        // 1. 熏黑曜石底（#131518 @ 0.88 / 0.95）+ 轻阴影
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: 2), blur: 8.0 * scale, color: NSColor.black.withAlphaComponent(0.42).cgColor)
        ctx.addPath(pillPath)
        ctx.setFillColor((highlighted ? visualPalette.handleBackingActive : visualPalette.handleBackingNormal).cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 2. 冰川青外描边（常态 #2AA89A @ 0.82 线宽 1.5；激活 #5EEAD4 @ 0.98 线宽 2.0）
        ctx.addPath(pillPath)
        ctx.setStrokeColor((highlighted ? visualPalette.handleBorderActive : visualPalette.handleBorderNormal).cgColor)
        ctx.setLineWidth(borderWidth)
        ctx.strokePath()

        // 3. 内缘 1.0pt 镜面亮丝（#FFFFFF @ 0.18）
        let innerInset = borderWidth * 0.5 + 0.75 * scale
        let innerRect = badgeRect.insetBy(dx: innerInset, dy: innerInset)
        if innerRect.width > 2.0 && innerRect.height > 2.0 {
            let innerRadius = min(innerRect.width, innerRect.height) * 0.5
            let innerPath = CGPath(roundedRect: innerRect, cornerWidth: innerRadius, cornerHeight: innerRadius, transform: nil)
            ctx.addPath(innerPath)
            ctx.setStrokeColor(visualPalette.handleInnerRim.cgColor)
            ctx.setLineWidth(max(0.75, 1.0 * scale))
            ctx.strokePath()
        }

        let cx = badgeRect.midX
        let cy = badgeRect.midY

        // 4. 双翼纤细 chevron（竖缝 ⌃/⌄，横缝 ‹/›，线宽 2.2pt，激活向外舒张 1.5pt）
        ctx.setStrokeColor((highlighted ? visualPalette.handleChevronActive : visualPalette.handleChevronNormal).cgColor)
        ctx.setLineWidth(2.2 * scale)
        ctx.setLineCap(.round)
        ctx.setLineJoin(.round)

        let chevOffset: CGFloat = (22.0 + (highlighted ? 1.5 : 0.0)) * scale
        let chevHalfSpan: CGFloat = 5.5 * scale
        let chevHalfDepth: CGFloat = 2.75 * scale

        if edge.isVerticalBoundary {
            // 上翼 ⌃
            let topY = cy - chevOffset
            ctx.move(to: CGPoint(x: cx - chevHalfSpan, y: topY + chevHalfDepth))
            ctx.addLine(to: CGPoint(x: cx, y: topY - chevHalfDepth))
            ctx.addLine(to: CGPoint(x: cx + chevHalfSpan, y: topY + chevHalfDepth))
            // 下翼 ⌄
            let botY = cy + chevOffset
            ctx.move(to: CGPoint(x: cx - chevHalfSpan, y: botY - chevHalfDepth))
            ctx.addLine(to: CGPoint(x: cx, y: botY + chevHalfDepth))
            ctx.addLine(to: CGPoint(x: cx + chevHalfSpan, y: botY - chevHalfDepth))
        } else {
            // 左翼 ‹
            let leftX = cx - chevOffset
            ctx.move(to: CGPoint(x: leftX + chevHalfDepth, y: cy - chevHalfSpan))
            ctx.addLine(to: CGPoint(x: leftX - chevHalfDepth, y: cy))
            ctx.addLine(to: CGPoint(x: leftX + chevHalfDepth, y: cy + chevHalfSpan))
            // 右翼 ›
            let rightX = cx + chevOffset
            ctx.move(to: CGPoint(x: rightX - chevHalfDepth, y: cy - chevHalfSpan))
            ctx.addLine(to: CGPoint(x: rightX + chevHalfDepth, y: cy))
            ctx.addLine(to: CGPoint(x: rightX - chevHalfDepth, y: cy + chevHalfSpan))
        }
        ctx.strokePath()

        // 5. 中央 3 道精密防滑滚花短线（长 12pt，间距 4.5pt，线宽 1.6pt，冰川青）
        ctx.setStrokeColor((highlighted ? visualPalette.handleKnurlActive : visualPalette.handleKnurlNormal).cgColor)
        ctx.setLineWidth(1.6 * scale)
        ctx.setLineCap(.round)

        let knurlHalfLen: CGFloat = 6.0 * scale
        let knurlSpacing: CGFloat = 4.5 * scale
        for idx in -1...1 {
            let delta = CGFloat(idx) * knurlSpacing
            if edge.isVerticalBoundary {
                ctx.move(to: CGPoint(x: cx - knurlHalfLen, y: cy + delta))
                ctx.addLine(to: CGPoint(x: cx + knurlHalfLen, y: cy + delta))
            } else {
                ctx.move(to: CGPoint(x: cx + delta, y: cy - knurlHalfLen))
                ctx.addLine(to: CGPoint(x: cx + delta, y: cy + knurlHalfLen))
            }
        }
        ctx.strokePath()

        ctx.restoreGState()
    }
}

// MARK: - 2. 跨屏 4pt 双衬底光学冰白准线视图（两侧 1.2pt 熏黑暗衬 + 中央 1.2pt 冰白核心；拖动强调态轻晕冰川青微光；0 位图重绘快路径）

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

    var visualPalette: CalibrationOverlayVisualPalette = .legacy {
        didSet { needsDisplay = true }
    }

    init(frame: NSRect, isHorizontal: Bool) {
        self.isHorizontal = isHorizontal
        super.init(frame: frame)
        wantsLayer = true
        layer?.isOpaque = false
        layer?.backgroundColor = NSColor.clear.cgColor
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        let vp = visualPalette
        ctx.clear(bounds)

        // 两侧各 1.2pt 熏黑暗衬 (#0A0C10 @ 0.68) 包裹中央 1.2pt 光学冰白核心 (#ECFEFF @ 0.96)
        let coreThickness: CGFloat = 1.2
        let backingThickness: CGFloat = 1.2
        let haloThickness: CGFloat = 2.4

        if isHorizontal {
            let centerY = bounds.height * 0.5
            let coreMinY = centerY - coreThickness * 0.5

            ctx.setFillColor(vp.guideDarkBacking.cgColor)
            ctx.fill(CGRect(x: 0, y: coreMinY - backingThickness, width: bounds.width, height: backingThickness))
            ctx.fill(CGRect(x: 0, y: coreMinY + coreThickness, width: bounds.width, height: backingThickness))

            if isEmphasized {
                ctx.setFillColor(vp.guideHaloEmphasized.cgColor)
                ctx.fill(CGRect(x: 0, y: centerY - haloThickness * 0.5, width: bounds.width, height: haloThickness))
            }

            ctx.setFillColor((isEmphasized ? vp.guideCoreEmphasized : vp.guideCoreNormal).cgColor)
            ctx.fill(CGRect(x: 0, y: coreMinY, width: bounds.width, height: coreThickness))
        } else {
            let centerX = bounds.width * 0.5
            let coreMinX = centerX - coreThickness * 0.5

            ctx.setFillColor(vp.guideDarkBacking.cgColor)
            ctx.fill(CGRect(x: coreMinX - backingThickness, y: 0, width: backingThickness, height: bounds.height))
            ctx.fill(CGRect(x: coreMinX + coreThickness, y: 0, width: backingThickness, height: bounds.height))

            if isEmphasized {
                ctx.setFillColor(vp.guideHaloEmphasized.cgColor)
                ctx.fill(CGRect(x: centerX - haloThickness * 0.5, y: 0, width: haloThickness, height: bounds.height))
            }

            ctx.setFillColor((isEmphasized ? vp.guideCoreEmphasized : vp.guideCoreNormal).cgColor)
            ctx.fill(CGRect(x: coreMinX, y: 0, width: coreThickness, height: bounds.height))
        }
    }
}

// MARK: - 3. 拖动时跟随显示的毫米偏移读数胶囊（方案 C 熏黑曜石底 + 冰川青微圆点 + 等宽数字，高 32pt）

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

    var visualPalette: CalibrationOverlayVisualPalette = .legacy {
        didSet { needsDisplay = true }
    }

    private static let dotDiameter: CGFloat = 6.0
    private static let dotGap: CGFloat = 7.0

    private var textAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.monospacedDigitSystemFont(ofSize: 14.0, weight: .semibold),
            .foregroundColor: visualPalette.readoutInk,
        ]
    }

    func preferredSize() -> NSSize {
        let size = (text as NSString).size(withAttributes: textAttributes)
        let pillW = ceil(max(86.0, 12.0 + Self.dotDiameter + Self.dotGap + size.width + 13.0))
        return NSSize(
            width: pillW + Self.shadowInset * 2.0,
            height: Self.pillHeight + Self.shadowInset * 2.0
        )
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        let vp = visualPalette
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let pillRect = bounds.insetBy(dx: Self.shadowInset, dy: Self.shadowInset)
        let radius = pillRect.height * 0.5
        let path = CGPath(roundedRect: pillRect, cornerWidth: radius, cornerHeight: radius, transform: nil)

        // 1. 熏黑曜石底（#131518 @ 0.92）+ 柔和投影
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -2), blur: 6, color: NSColor.black.withAlphaComponent(0.36).cgColor)
        ctx.addPath(path)
        ctx.setFillColor(vp.readoutFill.cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 2. 1.0pt 冰川青微亮描边（#2AA89A @ 0.58）
        ctx.addPath(path)
        ctx.setStrokeColor(vp.readoutBorder.cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        // 3. 内缘 0.75pt 白亮丝（#FFFFFF @ 0.16）
        let innerRect = pillRect.insetBy(dx: 1.0, dy: 1.0)
        let innerPath = CGPath(
            roundedRect: innerRect,
            cornerWidth: max(1, innerRect.height * 0.5),
            cornerHeight: max(1, innerRect.height * 0.5),
            transform: nil
        )
        ctx.addPath(innerPath)
        ctx.setStrokeColor(vp.readoutRim.cgColor)
        ctx.setLineWidth(0.75)
        ctx.strokePath()

        // 4. 左侧 6pt 冰川青状态微圆点 + 右侧等宽数字 ±N mm
        let attrStr = NSAttributedString(string: text, attributes: textAttributes)
        let strSize = attrStr.size()
        let contentWidth = Self.dotDiameter + Self.dotGap + strSize.width
        let startX = pillRect.midX - contentWidth * 0.5

        let dotRect = CGRect(
            x: startX,
            y: pillRect.midY - Self.dotDiameter * 0.5,
            width: Self.dotDiameter,
            height: Self.dotDiameter
        )
        ctx.saveGState()
        ctx.setShadow(offset: .zero, blur: 4.0, color: vp.readoutDot.withAlphaComponent(0.55).cgColor)
        ctx.setFillColor(vp.readoutDot.cgColor)
        ctx.fillEllipse(in: dotRect)
        ctx.restoreGState()

        let textOrigin = CGPoint(
            x: startX + Self.dotDiameter + Self.dotGap,
            y: pillRect.midY - strSize.height * 0.5 - 0.5
        )
        attrStr.draw(at: textOrigin)
    }
}

// MARK: - 4. 发起端顶部方案 C 双色图例一体化液态玻璃「完成」胶囊（严格遵循 DESIGN.md，零蓝色、零 Emoji）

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

    private static let hintText = "可跨接缝 · 拖动滑块对齐"
    private static let doneText = "完成"

    var visualPalette: CalibrationOverlayVisualPalette = .legacy {
        didSet { needsDisplay = true }
    }

    private var hintAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 12.5, weight: .medium),
            .foregroundColor: visualPalette.pillHintInk,
        ]
    }

    private var buttonAttributes: [NSAttributedString.Key: Any] {
        [
            .font: NSFont.systemFont(ofSize: 12.5, weight: .semibold),
            .foregroundColor: visualPalette.pillButtonLabel,
        ]
    }

    private let outerShadowInset: CGFloat = 10.0
    private let pillHeight: CGFloat = 42.0
    private let dotDiameter: CGFloat = 6.0
    private let dotGap: CGFloat = 4.0
    private let buttonWidth: CGFloat = 60.0
    private let buttonHeight: CGFloat = 28.0

    func preferredSize() -> NSSize {
        let hintSize = (Self.hintText as NSString).size(withAttributes: hintAttributes)
        let pillWidth = ceil(15.0 + dotDiameter + dotGap + dotDiameter + 8.0 + hintSize.width + 12.0 + 1.0 + 10.0 + buttonWidth + 7.0)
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
            x: pill.maxX - 7.0 - buttonWidth,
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
        let vp = visualPalette
        ctx.clear(bounds)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)

        let pill = pillRect()
        let cornerRadius = pill.height * 0.5
        let pillPath = CGPath(roundedRect: pill, cornerWidth: cornerRadius, cornerHeight: cornerRadius, transform: nil)

        // 1. 熏黑曜石胶囊主体（#131518 @ 88%）+ 柔和投影
        ctx.saveGState()
        ctx.setShadow(offset: CGSize(width: 0, height: -4), blur: 12, color: NSColor.black.withAlphaComponent(0.40).cgColor)
        ctx.addPath(pillPath)
        ctx.setFillColor(vp.pillFill.cgColor)
        ctx.fillPath()
        ctx.restoreGState()

        // 2. 1.0pt 冰白柔边（#ECFEFF @ 0.28，暗壁纸下高可见度）
        ctx.addPath(pillPath)
        ctx.setStrokeColor(vp.pillOuterBorder.cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        // 3. 顶部内亮丝（#FFFFFF @ 0.18，AppKit 非翻转坐标 y 向上，裁切上半胶囊绘制顶部镜面高光）
        ctx.saveGState()
        ctx.clip(to: CGRect(x: pill.minX, y: pill.midY, width: pill.width, height: pill.height * 0.5))
        let innerRim = pill.insetBy(dx: 1.0, dy: 1.0)
        let innerRimPath = CGPath(
            roundedRect: innerRim,
            cornerWidth: max(1, innerRim.height * 0.5),
            cornerHeight: max(1, innerRim.height * 0.5),
            transform: nil
        )
        ctx.addPath(innerRimPath)
        ctx.setStrokeColor(vp.pillTopRim.cgColor)
        ctx.setLineWidth(0.85)
        ctx.strokePath()
        ctx.restoreGState()

        // 4. 左侧双色图例微圆点（哑光赤陶 #A66B60 @ 0.85 + 冰川青 #5EEAD4）
        let dot1X = pill.minX + 15.0
        let dotY = pill.midY - dotDiameter * 0.5
        ctx.setFillColor(vp.pillLegendBlocked.cgColor)
        ctx.fillEllipse(in: CGRect(x: dot1X, y: dotY, width: dotDiameter, height: dotDiameter))

        let dot2X = dot1X + dotDiameter + dotGap
        ctx.saveGState()
        ctx.setShadow(offset: .zero, blur: 4.0, color: vp.pillLegendPassable.withAlphaComponent(0.60).cgColor)
        ctx.setFillColor(vp.pillLegendPassable.cgColor)
        ctx.fillEllipse(in: CGRect(x: dot2X, y: dotY, width: dotDiameter, height: dotDiameter))
        ctx.restoreGState()

        // 5. 提示文案（可跨接缝 · 拖动滑块对齐）
        let hintAttr = NSAttributedString(string: Self.hintText, attributes: hintAttributes)
        let hintSize = hintAttr.size()
        let hintX = dot2X + dotDiameter + 8.0
        let hintOrigin = CGPoint(
            x: hintX,
            y: pill.midY - hintSize.height * 0.5 - 0.5
        )
        hintAttr.draw(at: hintOrigin)

        // 6. 1pt × 16pt 竖向分割线（#E8EDF2 @ 0.16）
        let dividerX = floor(hintX + hintSize.width + 12.0) + 0.5
        ctx.setFillColor(vp.pillDivider.cgColor)
        ctx.fill(CGRect(x: dividerX - 0.5, y: pill.midY - 8.0, width: 1.0, height: 16.0))

        // 7. 右侧「完成」胶囊按钮
        let btn = buttonRect()
        let btnPath = CGPath(roundedRect: btn, cornerWidth: btn.height * 0.5, cornerHeight: btn.height * 0.5, transform: nil)
        let btnFill: NSColor
        if isButtonPressed {
            btnFill = vp.pillButtonFillPressed
        } else if isButtonHovered {
            btnFill = vp.pillButtonFillHover
        } else {
            btnFill = vp.pillButtonFillNormal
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
        ctx.setStrokeColor((isButtonHovered ? vp.pillButtonRimHover : vp.pillButtonRimNormal).cgColor)
        ctx.setLineWidth(1.0)
        ctx.strokePath()

        let doneAttr = NSAttributedString(string: Self.doneText, attributes: buttonAttributes)
        let doneSize = doneAttr.size()
        let doneOrigin = CGPoint(
            x: btn.midX - doneSize.width * 0.5,
            y: btn.midY - doneSize.height * 0.5 - 0.5
        )
        doneAttr.draw(at: doneOrigin)
    }
}

// MARK: - 5. 实屏方案 C 校准边轨 + 光学准线 + 顶部「完成」轻浮层统一管理器

@MainActor
final class ScreenCalibrationOverlayController {
    static let edgeStripThicknessPt: CGFloat = 76.0
    static let guideLineThicknessPt: CGFloat = 4.0
    static let dragReadoutEdgeInsetPt: CGFloat = 86.0
    static let donePillPhysicalTopInsetPt: CGFloat = 84.0
    static let donePillVisibleTopInsetPt: CGFloat = 24.0

    private final class WeakOverlayBox {
        weak var value: ScreenCalibrationOverlayController?
        init(_ value: ScreenCalibrationOverlayController) { self.value = value }
    }

    private static var liveInstances: [WeakOverlayBox] = []

    /// 新版 UI 启用时由 `UITransitionAdapter` 推送当前 P2 主题快照（仅同步视觉色板，零改动物理坐标/刻度/命中热区）。
    /// 经典模式下保持 `nil`，100% 保持原经典视觉。
    static var activeThemePalette: UIThemePaletteBridge? = nil {
        didSet {
            liveInstances.removeAll { $0.value == nil }
            let resolved = CalibrationOverlayVisualPalette.from(themePalette: activeThemePalette)
            for box in liveInstances {
                box.value?.applyVisualPalette(resolved)
            }
        }
    }

    private var currentVisualPalette: CalibrationOverlayVisualPalette {
        CalibrationOverlayVisualPalette.from(themePalette: Self.activeThemePalette)
    }

    private func applyVisualPalette(_ palette: CalibrationOverlayVisualPalette) {
        for (_, pool) in borderPools {
            for (_, pair) in pool.panels {
                pair.view.visualPalette = palette
            }
        }
        for (_, pool) in guidePools {
            pool.horizontalView.visualPalette = palette
            pool.verticalView.visualPalette = palette
        }
        dragReadoutView?.visualPalette = palette
        donePillView?.visualPalette = palette
    }

    @MainActor
    private final class DisplayBorderPool {
        var panels: [PeerScreenEdge: (panel: CalibrationClickThroughPanel, view: CalibrationEdgeStripView)] = [:]

        func entry(
            for edge: PeerScreenEdge,
            initialPalette: CalibrationOverlayVisualPalette? = nil
        ) -> (panel: CalibrationClickThroughPanel, view: CalibrationEdgeStripView) {
            if let existing = panels[edge] {
                return existing
            }
            let palette = initialPalette
                ?? CalibrationOverlayVisualPalette.from(themePalette: ScreenCalibrationOverlayController.activeThemePalette)
            let t = ScreenCalibrationOverlayController.edgeStripThicknessPt
            let view = CalibrationEdgeStripView(frame: NSRect(x: 0, y: 0, width: t, height: t))
            view.visualPalette = palette
            let panel = CalibrationClickThroughPanel(contentRect: view.frame)
            panel.contentView = view
            let pair = (panel: panel, view: view)
            panels[edge] = pair
            return pair
        }

        func hideAll() {
            for (_, pair) in panels {
                pair.view.directCaptureEnabled = false
                pair.panel.ignoresMouseEvents = true
                pair.panel.acceptsMouseMovedEvents = false
                if pair.panel.isVisible {
                    pair.panel.orderOut(nil)
                }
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

        init(initialPalette: CalibrationOverlayVisualPalette? = nil) {
            let palette = initialPalette
                ?? CalibrationOverlayVisualPalette.from(themePalette: ScreenCalibrationOverlayController.activeThemePalette)
            let hView = CalibrationGuideLineView(frame: NSRect(x: 0, y: 0, width: 100, height: ScreenCalibrationOverlayController.guideLineThicknessPt), isHorizontal: true)
            hView.visualPalette = palette
            let hPanel = CalibrationClickThroughPanel(contentRect: hView.frame)
            hPanel.contentView = hView

            let vView = CalibrationGuideLineView(frame: NSRect(x: 0, y: 0, width: ScreenCalibrationOverlayController.guideLineThicknessPt, height: 100), isHorizontal: false)
            vView.visualPalette = palette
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
    private var screenParametersObserver: NSObjectProtocol?
    private var isVisible = false
    private var showDonePill = false
    private var directCaptureEnabled = false
    private var hasVerticalBlueSeam = false
    private var hasHorizontalBlueSeam = false
    private var currentLocalHostId: String = ""
    private var currentLocalDisplays: [PeerDisplayDescriptor] = []
    private var currentLayout: UnifiedWorkspaceLayout?
    private var currentPlacementsByKey: [String: UnifiedDisplayPlacement] = [:]
    private var currentResolution: WorkspaceSeamResolution = WorkspaceSeamResolution(seams: [], borders: [])
    private var hoveredSeamId: String?
    private var draggingSeamId: String?

    init() {
        Self.liveInstances.removeAll { $0.value == nil }
        Self.liveInstances.append(WeakOverlayBox(self))
        refreshMainDisplayHeight()
        screenParametersObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated {
                self?.handleScreenParametersChanged()
            }
        }
    }

    deinit {
        if let obs = screenParametersObserver {
            NotificationCenter.default.removeObserver(obs)
        }
        Task { @MainActor in
            Self.liveInstances.removeAll { $0.value == nil }
        }
    }

    private func handleScreenParametersChanged() {
        refreshMainDisplayHeight()
        guard isVisible, let layout = currentLayout else { return }
        render(
            localHostId: currentLocalHostId,
            localDisplays: currentLocalDisplays,
            layout: layout,
            resolution: currentResolution,
            showDonePill: showDonePill,
            preferredInitiatorScreenPoint: nil,
            hoveredSeamId: hoveredSeamId,
            draggingSeamId: draggingSeamId,
            directCaptureEnabled: directCaptureEnabled
        )
    }

    /// 发起端顶部「完成」轻浮层在 CG 全局屏幕坐标系中的矩形（供 `SoftKvmController` 优先放行点击事件）
    private(set) var donePillCGFrame: CGRect?

    var onDoneClicked: (() -> Void)? {
        didSet {
            donePillView?.onDoneClicked = onDoneClicked
        }
    }

    /// 免辅助功能（Zero-TCC）原生 AppKit 边缘直拖回调（参数已统一转换至 CoreGraphics 全局坐标系）
    var onDirectMouseMoved: ((CGPoint) -> Void)?
    var onDirectMouseDown: ((CGPoint) -> Bool)?
    var onDirectMouseDragged: ((Double, Double) -> Void)?
    var onDirectMouseUp: (() -> Void)?

    /// 展示或原地刷新全部活跃屏的红/蓝光晕边框、辅助线几何与发起端「完成」轻浮层（0 销毁重建）
    func render(
        localHostId: String,
        localDisplays: [PeerDisplayDescriptor],
        layout: UnifiedWorkspaceLayout,
        resolution: WorkspaceSeamResolution,
        showDonePill: Bool,
        preferredInitiatorScreenPoint: CGPoint? = nil,
        hoveredSeamId: String? = nil,
        draggingSeamId: String? = nil,
        directCaptureEnabled: Bool = false
    ) {
        if draggingSeamId == nil || !isVisible || cachedMainDisplayHeight <= 0 {
            refreshMainDisplayHeight()
        }
        self.isVisible = true
        self.showDonePill = showDonePill
        self.directCaptureEnabled = directCaptureEnabled
        self.currentLocalHostId = localHostId
        self.currentLocalDisplays = localDisplays.filter(\.isActive)
        self.currentLayout = layout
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
                let entry = pool.entry(for: edge, initialPalette: currentVisualPalette)
                let cgRect = edgeStripCGRect(for: disp, edge: edge)
                let cocoaRect = cgRectToCocoa(cgRect)

                let frameChanged = !framesNearlyEqual(entry.panel.frame, cocoaRect)
                if frameChanged {
                    entry.panel.setFrame(cocoaRect, display: true)
                    entry.view.frame = NSRect(origin: .zero, size: cocoaRect.size)
                }

                let segments: [DisplayEdgeSegment]
                if let b = borderLayout {
                    segments = b.segments(for: edge)
                } else {
                    let span = edge.isVerticalBoundary ? disp.boundsH : disp.boundsW
                    segments = [DisplayEdgeSegment(startLogical: 0, endLogical: span, isBlueSeam: false, seamId: nil)]
                }

                let placement = placementMap[disp.displayKey]
                let worldOriginMm: Double
                let mmPerLogicalPt: Double
                if let p = placement {
                    if edge.isVerticalBoundary {
                        worldOriginMm = p.yMm
                        mmPerLogicalPt = disp.boundsH > 0 ? (p.heightMm / max(1.0, disp.boundsH)) : 0.0
                    } else {
                        worldOriginMm = p.xMm
                        mmPerLogicalPt = disp.boundsW > 0 ? (p.widthMm / max(1.0, disp.boundsW)) : 0.0
                    }
                } else {
                    worldOriginMm = 0.0
                    mmPerLogicalPt = 0.0
                }

                entry.view.visualPalette = currentVisualPalette
                entry.view.renderState = CalibrationEdgeStripView.RenderState(
                    edge: edge,
                    segments: segments,
                    hoveredSeamId: hoveredSeamId,
                    draggingSeamId: draggingSeamId,
                    worldOriginMm: worldOriginMm,
                    mmPerLogicalPt: mmPerLogicalPt
                )

                // Zero-TCC 直拖模式：仅含可通行蓝缝的面板按需开启鼠标捕获，红边面板保持完全点击穿透
                let hasPassableSeam = segments.contains(where: \.isBlueSeam)
                let panelInteractive = directCaptureEnabled && hasPassableSeam
                entry.view.primaryScreenHeightProvider = { [weak self] in
                    self?.cachedMainDisplayHeight ?? 1080.0
                }
                entry.view.onDirectMouseMoved = { [weak self] cgPt in
                    self?.onDirectMouseMoved?(cgPt)
                }
                entry.view.onDirectMouseDown = { [weak self] cgPt in
                    self?.onDirectMouseDown?(cgPt) ?? false
                }
                entry.view.onDirectMouseDragged = { [weak self] dx, dy in
                    self?.onDirectMouseDragged?(dx, dy)
                }
                entry.view.onDirectMouseUp = { [weak self] in
                    self?.onDirectMouseUp?()
                }
                entry.view.directCaptureEnabled = panelInteractive
                entry.panel.ignoresMouseEvents = !panelInteractive
                entry.panel.acceptsMouseMovedEvents = panelInteractive

                if frameChanged || !entry.panel.isVisible {
                    entry.view.needsDisplay = true
                    entry.panel.displayIfNeeded()
                }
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

        // 2. 更新发起端顶部 Liquid Glass「完成」轻浮层（拖动期 Done Pill 位置不变时跳过重复扫描 NSScreen.screens）
        if showDonePill {
            if draggingSeamId == nil || donePillPanel?.isVisible != true || donePillCGFrame == nil {
                showOrUpdateDonePill(preferredCursorCGPoint: preferredInitiatorScreenPoint)
            }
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
    /// - Parameter focusAxis: 拖动单轴蓝缝时聚焦当前校准轴（横缝突出竖直铅垂线、竖缝突出水平准线；非拖动传 `nil` 保持原样）
    func updateCrossScreenGuides(
        cursorMm: CGPoint,
        visible: Bool,
        dragging: Bool,
        focusAxis: WorkspaceSeamAxis? = nil
    ) {
        guard isVisible else { return }
        let allowHorizontalGuide: Bool
        let allowVerticalGuide: Bool
        switch focusAxis {
        case .vertical:
            allowHorizontalGuide = hasVerticalBlueSeam
            allowVerticalGuide = false
        case .horizontal:
            allowHorizontalGuide = false
            allowVerticalGuide = hasHorizontalBlueSeam
        case nil:
            allowHorizontalGuide = hasVerticalBlueSeam
            allowVerticalGuide = hasHorizontalBlueSeam
        }
        if !visible || (!allowHorizontalGuide && !allowVerticalGuide) {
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
                let created = DisplayGuidePool(initialPalette: currentVisualPalette)
                guidePools[disp.displayKey] = created
                return created
            }()
            pool.horizontalView.visualPalette = currentVisualPalette
            pool.verticalView.visualPalette = currentVisualPalette

            let logicalPt = PeerLayoutEngine.physicalMmToLogicalPoint(
                display: disp,
                placement: placement,
                pointMm: cursorMm
            )

            // 存在竖向蓝缝 -> 显示跨屏水平辅助线（仅当物理 Y 落在该屏垂直物理区间内时显示）
            let withinY = Double(cursorMm.y) >= placement.yMm - 0.5 && Double(cursorMm.y) <= placement.maxYMm + 0.5
            if allowHorizontalGuide && withinY && disp.boundsW > 1 {
                let targetSize = CGSize(width: CGFloat(disp.boundsW).rounded(), height: lineThick)
                let cgOriginY = Double(logicalPt.y) - Double(halfThick)
                let cocoaOrigin = NSPoint(
                    x: CGFloat(disp.boundsX).rounded(),
                    y: (cachedMainDisplayHeight - CGFloat(cgOriginY + Double(lineThick))).rounded()
                )

                if pool.lastHorizontalSize != targetSize {
                    pool.lastHorizontalSize = targetSize
                    let rect = NSRect(origin: cocoaOrigin, size: targetSize)
                    pool.horizontalPanel.setFrame(rect, display: true)
                    pool.horizontalView.frame = NSRect(origin: .zero, size: targetSize)
                    pool.horizontalView.needsDisplay = true
                    pool.horizontalPanel.displayIfNeeded()
                    pool.lastHorizontalOrigin = cocoaOrigin
                } else if pool.lastHorizontalOrigin != cocoaOrigin {
                    pool.lastHorizontalOrigin = cocoaOrigin
                    pool.horizontalPanel.setFrameOrigin(cocoaOrigin)
                }

                pool.horizontalView.isEmphasized = dragging
                if !pool.horizontalPanel.isVisible {
                    pool.horizontalView.needsDisplay = true
                    pool.horizontalPanel.displayIfNeeded()
                }
                pool.horizontalPanel.orderFrontRegardless()
            } else if pool.horizontalPanel.isVisible {
                pool.horizontalPanel.orderOut(nil)
                pool.lastHorizontalOrigin = nil
            }

            // 存在横向蓝缝 -> 显示跨屏竖直辅助线（仅当物理 X 落在该屏水平物理区间内时显示）
            let withinX = Double(cursorMm.x) >= placement.xMm - 0.5 && Double(cursorMm.x) <= placement.maxXMm + 0.5
            if allowVerticalGuide && withinX && disp.boundsH > 1 {
                let targetSize = CGSize(width: lineThick, height: CGFloat(disp.boundsH).rounded())
                let cgOriginX = Double(logicalPt.x) - Double(halfThick)
                let cocoaOrigin = NSPoint(
                    x: CGFloat(cgOriginX).rounded(),
                    y: (cachedMainDisplayHeight - CGFloat(disp.boundsY + disp.boundsH)).rounded()
                )

                if pool.lastVerticalSize != targetSize {
                    pool.lastVerticalSize = targetSize
                    let rect = NSRect(origin: cocoaOrigin, size: targetSize)
                    pool.verticalPanel.setFrame(rect, display: true)
                    pool.verticalView.frame = NSRect(origin: .zero, size: targetSize)
                    pool.verticalView.needsDisplay = true
                    pool.verticalPanel.displayIfNeeded()
                    pool.lastVerticalOrigin = cocoaOrigin
                } else if pool.lastVerticalOrigin != cocoaOrigin {
                    pool.lastVerticalOrigin = cocoaOrigin
                    pool.verticalPanel.setFrameOrigin(cocoaOrigin)
                }

                pool.verticalView.isEmphasized = dragging
                if !pool.verticalPanel.isVisible {
                    pool.verticalView.needsDisplay = true
                    pool.verticalPanel.displayIfNeeded()
                }
                pool.verticalPanel.orderFrontRegardless()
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
            panel.level = NSWindow.Level(rawValue: NSWindow.Level.statusBar.rawValue + 2)
            panel.contentView = view
            dragReadoutPanel = panel
            dragReadoutView = view
        }
        guard let panel = dragReadoutPanel, let view = dragReadoutView else { return }
        view.visualPalette = currentVisualPalette
        view.text = formatted
        let size = view.preferredSize()
        let sizeChanged = panel.frame.size != size
        if sizeChanged {
            panel.setFrame(NSRect(origin: panel.frame.origin, size: size), display: true)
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
            panel.setFrame(NSRect(origin: nextOrigin, size: size), display: true)
        }
        view.needsDisplay = true
        panel.displayIfNeeded()
        panel.orderFrontRegardless()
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
        directCaptureEnabled = false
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
        view.visualPalette = currentVisualPalette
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
                view.frame = NSRect(origin: .zero, size: targetFrame.size)
            }
        }

        view.needsDisplay = true
        panel.displayIfNeeded()
        panel.orderFrontRegardless()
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
        if let primary = NSScreen.screens.first(where: { $0.frame.origin == .zero }), primary.frame.height > 0 {
            cachedMainDisplayHeight = primary.frame.height
            return
        }
        let bounds = CGDisplayBounds(CGMainDisplayID())
        if bounds.height > 0 {
            cachedMainDisplayHeight = bounds.height
        } else {
            cachedMainDisplayHeight = NSScreen.main?.frame.height ?? 1080
        }
    }

    private func cgPointToCocoa(_ pt: CGPoint) -> NSPoint {
        CalibrationCoordinateTransform.cgPointToCocoaScreen(pt, primaryScreenHeight: cachedMainDisplayHeight)
    }

    private func cgRectToCocoa(_ rect: CGRect) -> NSRect {
        CalibrationCoordinateTransform.cgRectToCocoaScreen(rect, primaryScreenHeight: cachedMainDisplayHeight)
    }

    private func cocoaRectToCG(_ rect: NSRect) -> CGRect {
        CalibrationCoordinateTransform.cocoaScreenRectToCG(rect, primaryScreenHeight: cachedMainDisplayHeight)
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
