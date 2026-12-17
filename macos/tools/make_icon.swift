#!/usr/bin/env swift
// 100% CoreGraphics 纯矢量生成 MiDisplay 双端差异化应用图标「主客体焦距 · 方案 A 双屏 + 翡翠接缝辉光」：
//   - Assets/Logo.png          （macOS 版 1024×1024，824/1024 HIG 安全区：左高亮 macOS 方案 A 主屏 + 翡翠接缝辉光 + 右退隐 Windows 副屏）
//   - Assets/AppIcon.icns      （macOS 全尺寸 10 档纯矢量图标）
//   - Assets/Logo-Windows.png  （Windows 版 1024×1024，90.6% Windows 11 饱满占比：左高亮 Windows 方案 A 主屏 + 翡翠接缝辉光 + 右退隐 macOS 副屏）
//
// 用法：
//   swift macos/tools/make_icon.swift
//   swift macos/tools/make_icon.swift --flat-master /path/to/flat.png      # 额外导出满幅 macOS 母版
//   swift macos/tools/make_icon.swift --windows-master /path/to/win.png    # 自定义 Windows 母版导出路径

import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let scriptURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
let repoRoot = scriptURL
    .deletingLastPathComponent() // tools
    .deletingLastPathComponent() // macos
    .deletingLastPathComponent() // repo root

let assetsDir = repoRoot.appendingPathComponent("Assets", isDirectory: true)
let logoURL = assetsDir.appendingPathComponent("Logo.png")
let winLogoURL = assetsDir.appendingPathComponent("Logo-Windows.png")
let icnsURL = assetsDir.appendingPathComponent("AppIcon.icns")

enum IconEdition {
    case macOS
    case windows
}

enum ScreenOS {
    case mac
    case win
}

struct CLIOptions {
    var flatMasterOutput: URL? = nil
    var windowsMasterOutput: URL = winLogoURL
}

func printUsage() {
    print("""
    用法:
      swift macos/tools/make_icon.swift [--flat-master <路径.png>] [--windows-master <路径.png>]

    说明:
      (无参数)                     纯 CoreGraphics 矢量渲染 Assets/Logo.png、Assets/AppIcon.icns 与 Assets/Logo-Windows.png。
      --flat-master <path>         额外导出无外留白的 1024×1024 macOS 满幅超椭圆矢量 PNG。
      --windows-master <path>      指定 Windows 版 1024×1024 矢量母版输出路径（默认 Assets/Logo-Windows.png）。
    """)
}

func parseOptions() -> CLIOptions {
    let args = Array(CommandLine.arguments.dropFirst())
    var opts = CLIOptions()
    var idx = 0
    while idx < args.count {
        let arg = args[idx]
        if arg == "-h" || arg == "--help" {
            printUsage()
            exit(0)
        } else if arg == "--flat-master" {
            guard idx + 1 < args.count else {
                fputs("错误：--flat-master 缺少输出路径参数\n", stderr)
                exit(1)
            }
            opts.flatMasterOutput = URL(fileURLWithPath: args[idx + 1]).standardizedFileURL
            idx += 2
        } else if arg.hasPrefix("--flat-master=") {
            let path = String(arg.dropFirst("--flat-master=".count))
            opts.flatMasterOutput = URL(fileURLWithPath: path).standardizedFileURL
            idx += 1
        } else if arg == "--windows-master" {
            guard idx + 1 < args.count else {
                fputs("错误：--windows-master 缺少输出路径参数\n", stderr)
                exit(1)
            }
            opts.windowsMasterOutput = URL(fileURLWithPath: args[idx + 1]).standardizedFileURL
            idx += 2
        } else if arg.hasPrefix("--windows-master=") {
            let path = String(arg.dropFirst("--windows-master=".count))
            opts.windowsMasterOutput = URL(fileURLWithPath: path).standardizedFileURL
            idx += 1
        } else {
            fputs("错误：未知参数 \(arg)\n", stderr)
            printUsage()
            exit(1)
        }
    }
    return opts
}

func srgbColor(_ hex: UInt32, alpha: CGFloat = 1.0, space: CGColorSpace) -> CGColor {
    let r = CGFloat((hex >> 16) & 0xFF) / 255.0
    let g = CGFloat((hex >> 8) & 0xFF) / 255.0
    let b = CGFloat(hex & 0xFF) / 255.0
    return CGColor(colorSpace: space, components: [r, g, b, alpha])!
}

/// 构造 Apple HIG 风格的超椭圆（连续曲率 Squircle）闭合路径
func makeSquirclePath(in rect: CGRect, exponent n: CGFloat = 4.92, segments: Int = 256) -> CGPath {
    let path = CGMutablePath()
    let cx = rect.midX
    let cy = rect.midY
    let rx = rect.width * 0.5
    let ry = rect.height * 0.5
    let invN = 2.0 / n

    for i in 0...segments {
        let theta = (CGFloat(i) / CGFloat(segments)) * 2.0 * .pi
        let cosT = cos(theta)
        let sinT = sin(theta)
        let x = cx + rx * copysign(pow(abs(cosT), invN), cosT)
        let y = cy + ry * copysign(pow(abs(sinT), invN), sinT)
        if i == 0 {
            path.move(to: CGPoint(x: x, y: y))
        } else {
            path.addLine(to: CGPoint(x: x, y: y))
        }
    }
    path.closeSubpath()
    return path
}

/// 构造精密同心圆角矩形路径
func makeRoundedRectPath(in rect: CGRect, radius: CGFloat) -> CGPath {
    let r = min(radius, min(rect.width, rect.height) * 0.5)
    return CGPath(roundedRect: rect, cornerWidth: r, cornerHeight: r, transform: nil)
}

/// 将左上角为原点（256×256 设计坐标系）的矩形转换为 CoreGraphics 左下角原点 1024×1024 坐标系
func designRect(x: CGFloat, y: CGFloat, w: CGFloat, h: CGFloat) -> CGRect {
    let k: CGFloat = 4.0 // 1024 / 256
    return CGRect(x: x * k, y: (256.0 - y - h) * k, width: w * k, height: h * k)
}

/// 纯矢量绘制「主客体焦距（方案 1）：方案 A 双屏剪影 + 翡翠屏幕接缝辉光」
/// - Parameters:
///   - edition: `.macOS`（左 Mac 主焦 + 右 Win 副屏，824/1024 HIG 安全区）；`.windows`（左 Win 主焦 + 右 Mac 副屏，90.6% Windows 11 饱满占比）
///   - pixelSize: 画布边长（如 1024、512、32、16）
///   - flatFullBleed: 仅对 `.macOS` 有效，`true` 时满幅导出无外留白母版
func renderVectorIcon(edition: IconEdition, pixelSize: Int = 1024, flatFullBleed: Bool = false) -> CGImage {
    let colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
    let bitmapInfo = CGBitmapInfo.byteOrder32Big.rawValue | CGImageAlphaInfo.premultipliedLast.rawValue

    guard let ctx = CGContext(
        data: nil,
        width: pixelSize,
        height: pixelSize,
        bitsPerComponent: 8,
        bytesPerRow: pixelSize * 4,
        space: colorSpace,
        bitmapInfo: bitmapInfo
    ) else {
        fatalError("无法创建 \(pixelSize)×\(pixelSize) 矢量渲染上下文")
    }

    let canvas = CGRect(x: 0, y: 0, width: pixelSize, height: pixelSize)
    ctx.clear(canvas)
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high

    // 统一在 1024×1024 逻辑坐标系下绘制（原点左下角，Y 向上）
    let scale = CGFloat(pixelSize) / 1024.0
    ctx.scaleBy(x: scale, y: scale)

    // 小尺寸光学增粗系数（确保 16×16 / 32×32 Dock 与托盘小图标线条和骨架同样清晰锋利）
    let opticalStrokeBoost: CGFloat = pixelSize <= 24 ? 1.24 : (pixelSize <= 48 ? 1.12 : 1.0)
    let opticalElemBoost: CGFloat = pixelSize <= 24 ? 1.16 : (pixelSize <= 48 ? 1.08 : 1.0)

    let bodyRect: CGRect = {
        switch edition {
        case .macOS:
            return flatFullBleed
                ? CGRect(x: 8, y: 8, width: 1008, height: 1008)
                : CGRect(x: 100, y: 100, width: 824, height: 824) // Apple HIG 824/1024 安全区
        case .windows:
            return CGRect(x: 48, y: 48, width: 928, height: 928) // Windows 11 饱满 ~90.6% 占比
        }
    }()

    let bodyPath = makeSquirclePath(in: bodyRect, exponent: edition == .windows ? 4.75 : 4.92)
    let bodyScale = bodyRect.width / 824.0

    // 1. 深空钛曜底板（左上 #252830 → 中 #17191F → 右下 #0F1014，零蓝色与杂色）
    ctx.saveGState()
    ctx.addPath(bodyPath)
    ctx.clip()

    if let bgGradient = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x252830, alpha: 1.0, space: colorSpace),
            srgbColor(0x17191F, alpha: 1.0, space: colorSpace),
            srgbColor(0x0F1014, alpha: 1.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.52, 1.0]
    ) {
        ctx.drawLinearGradient(
            bgGradient,
            start: CGPoint(x: bodyRect.minX, y: bodyRect.maxY),
            end: CGPoint(x: bodyRect.maxX, y: bodyRect.minY),
            options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
        )
    }

    // 顶偏左极淡银雾径向微光（#E4ECF4 @ 0.11）
    let mistCenter = CGPoint(
        x: bodyRect.minX + bodyRect.width * 0.44,
        y: bodyRect.maxY - bodyRect.height * 0.22
    )
    if let mistGradient = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0xE4ECF4, alpha: 0.11, space: colorSpace),
            srgbColor(0xE4ECF4, alpha: 0.03, space: colorSpace),
            srgbColor(0xE4ECF4, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.52, 1.0]
    ) {
        ctx.drawRadialGradient(
            mistGradient,
            startCenter: mistCenter,
            startRadius: 0,
            endCenter: mistCenter,
            endRadius: bodyRect.width * 0.65,
            options: []
        )
    }

    // 2. 前景：方案 A（精工线框）双屏剪影 — 左主屏高亮 + 右副屏银钛退隐 + 临缝翡翠反光晕
    enum SeamEdge { case left, right }

    func drawPlanAScreen(
        rect: CGRect,
        cornerRadius: CGFloat,
        os: ScreenOS,
        strokeWidth: CGFloat,
        frameHex: UInt32,
        frameAlpha: CGFloat,
        fillHex: UInt32,
        fillAlpha: CGFloat,
        elemHex: UInt32,
        elemAlpha: CGFloat,
        menuAlpha: CGFloat,
        seamEdge: SeamEdge
    ) {
        let sw = strokeWidth * opticalStrokeBoost
        let outerPath = makeRoundedRectPath(in: rect, radius: cornerRadius)
        // 内屏裁切略微深入描边中心 1.5pt，彻底杜绝菜单栏/任务栏与外描边交界处的亚像素发丝暗缝
        let innerRect = rect.insetBy(dx: sw * 0.5, dy: sw * 0.5)
        let clipRect = rect.insetBy(dx: max(0, sw * 0.5 - 1.5), dy: max(0, sw * 0.5 - 1.5))
        let clipRadius = max(12.0, cornerRadius - max(0, sw * 0.5 - 1.5))
        let innerPath = makeRoundedRectPath(in: clipRect, radius: clipRadius)

        // 2a. 屏面柔和微光底
        ctx.saveGState()
        ctx.addPath(outerPath)
        ctx.clip()
        ctx.setFillColor(srgbColor(fillHex, alpha: fillAlpha, space: colorSpace))
        ctx.fill(rect)

        // 极细左上斜向受光玻璃质感
        if let sheen = CGGradient(
            colorsSpace: colorSpace,
            colors: [
                srgbColor(0xFFFFFF, alpha: fillAlpha * 0.55, space: colorSpace),
                srgbColor(0xFFFFFF, alpha: 0.0, space: colorSpace),
            ] as CFArray,
            locations: [0.0, 0.72]
        ) {
            ctx.drawLinearGradient(
                sheen,
                start: CGPoint(x: rect.minX, y: rect.maxY),
                end: CGPoint(x: rect.maxX, y: rect.minY),
                options: []
            )
        }
        ctx.restoreGState()

        // 2b. 内部桌面骨架 + 临缝光学反光晕（严格裁切于同心内屏）
        ctx.saveGState()
        ctx.addPath(innerPath)
        ctx.clip()

        // 临缝侧柔和翡翠反光（照亮玻璃屏内沿）
        if let edgeGlow = CGGradient(
            colorsSpace: colorSpace,
            colors: [
                srgbColor(0x34D399, alpha: 0.34, space: colorSpace),
                srgbColor(0x1A9E6F, alpha: 0.09, space: colorSpace),
                srgbColor(0x1A9E6F, alpha: 0.0, space: colorSpace),
            ] as CFArray,
            locations: [0.0, 0.34, 1.0]
        ) {
            let startPt = seamEdge == .right
                ? CGPoint(x: innerRect.maxX, y: innerRect.midY)
                : CGPoint(x: innerRect.minX, y: innerRect.midY)
            let endPt = seamEdge == .right
                ? CGPoint(x: innerRect.minX, y: innerRect.midY)
                : CGPoint(x: innerRect.maxX, y: innerRect.midY)
            ctx.drawLinearGradient(edgeGlow, start: startPt, end: endPt, options: [])
        }

        switch os {
        case .mac:
            // macOS：顶部通栏菜单栏 + 底部居中悬浮胶囊 Dock（1.35× 光学夸张比例）
            let menuH = min(innerRect.height * 0.23, max(28.0, innerRect.height * 0.158 * opticalElemBoost))
            let menuRect = CGRect(
                x: clipRect.minX,
                y: innerRect.maxY - menuH,
                width: clipRect.width,
                height: menuH + (clipRect.maxY - innerRect.maxY)
            )
            ctx.setFillColor(srgbColor(elemHex, alpha: menuAlpha, space: colorSpace))
            ctx.fill(menuRect)

            let dockH = min(innerRect.height * 0.24, max(30.0, innerRect.height * 0.172 * opticalElemBoost))
            let dockW = innerRect.width * 0.60
            let dockGap = max(22.0, innerRect.height * 0.118)
            let dockRect = CGRect(
                x: innerRect.midX - dockW * 0.5,
                y: innerRect.minY + dockGap,
                width: dockW,
                height: dockH
            )
            let dockPath = makeRoundedRectPath(in: dockRect, radius: dockH * 0.5)
            ctx.addPath(dockPath)
            ctx.setFillColor(srgbColor(elemHex, alpha: elemAlpha, space: colorSpace))
            ctx.fillPath()

        case .win:
            // Windows：顶部完全留空 + 底部贯穿左右边缘的实心任务栏（厚实稳重）
            let taskH = min(innerRect.height * 0.34, max(48.0, innerRect.height * 0.268 * opticalElemBoost))
            let taskRect = CGRect(
                x: clipRect.minX,
                y: clipRect.minY,
                width: clipRect.width,
                height: taskH + (innerRect.minY - clipRect.minY)
            )
            ctx.setFillColor(srgbColor(elemHex, alpha: elemAlpha, space: colorSpace))
            ctx.fill(taskRect)
        }
        ctx.restoreGState()

        // 2c. 精工线框外描边（顶光略亮、底光收束）
        ctx.saveGState()
        ctx.addPath(outerPath)
        ctx.setLineWidth(sw)
        ctx.replacePathWithStrokedPath()
        ctx.clip()
        if let rimGrad = CGGradient(
            colorsSpace: colorSpace,
            colors: [
                srgbColor(frameHex, alpha: frameAlpha, space: colorSpace),
                srgbColor(frameHex, alpha: frameAlpha * 0.86, space: colorSpace),
                srgbColor(frameHex, alpha: frameAlpha * 0.72, space: colorSpace),
            ] as CFArray,
            locations: [0.0, 0.55, 1.0]
        ) {
            ctx.drawLinearGradient(
                rimGrad,
                start: CGPoint(x: rect.midX, y: rect.maxY + sw),
                end: CGPoint(x: rect.midX, y: rect.minY - sw),
                options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
            )
        }
        ctx.restoreGState()
    }

    // 布局坐标严格对应 Mockup 方案 1（256 空间 × 4 = 1024 空间；macOS flatFullBleed 时等比放大）
    ctx.saveGState()
    if edition == .macOS && flatFullBleed {
        let s = bodyRect.width / 824.0
        ctx.translateBy(x: 512.0, y: 512.0)
        ctx.scaleBy(x: s, y: s)
        ctx.translateBy(x: -512.0, y: -512.0)
    }

    let leftRect: CGRect
    let rightRect: CGRect
    let leftOS: ScreenOS
    let rightOS: ScreenOS
    let leftStroke: CGFloat
    let rightStroke: CGFloat
    let leftRadius: CGFloat
    let rightRadius: CGFloat
    let seamX: CGFloat
    let seamBottom: CGFloat
    let seamTop: CGFloat
    let seamThickness: CGFloat
    let seamHaloRx: CGFloat

    switch edition {
    case .macOS:
        // macOS 版：左高亮 Mac 主屏 + 右错落退隐 Windows 副屏，中间留足精密光学接缝净空
        leftRect = designRect(x: 39, y: 84, w: 91, h: 78)
        rightRect = designRect(x: 144, y: 102, w: 73, h: 66)
        leftOS = .mac
        rightOS = .win
        leftStroke = 22.0
        rightStroke = 18.0
        leftRadius = 56.0
        rightRadius = 48.0
        seamX = 137.0 * 4.0
        seamTop = (256.0 - 85.0) * 4.0
        seamBottom = (256.0 - 171.0) * 4.0
        seamThickness = 18.0
        seamHaloRx = 104.0

    case .windows:
        // Windows 版：左高亮 Windows 主屏 + 右错落退隐 macOS 副屏（饱满 90.6% 适配 Windows 任务栏）
        leftRect = designRect(x: 31, y: 80, w: 101, h: 84)
        rightRect = designRect(x: 148, y: 102, w: 77, h: 70)
        leftOS = .win
        rightOS = .mac
        leftStroke = 23.6
        rightStroke = 18.8
        leftRadius = 56.0
        rightRadius = 48.0
        seamX = 140.0 * 4.0
        seamTop = (256.0 - 81.0) * 4.0
        seamBottom = (256.0 - 175.0) * 4.0
        seamThickness = 19.6
        seamHaloRx = 112.0
    }

    // 先绘右侧退隐副屏，再绘左侧高亮主屏
    drawPlanAScreen(
        rect: rightRect,
        cornerRadius: rightRadius,
        os: rightOS,
        strokeWidth: rightStroke,
        frameHex: 0xD8DCE6,
        frameAlpha: edition == .windows ? 0.48 : 0.46,
        fillHex: 0xE4ECF4,
        fillAlpha: 0.05,
        elemHex: 0xD8DCE6,
        elemAlpha: edition == .windows ? 0.52 : 0.48,
        menuAlpha: 0.44,
        seamEdge: .left
    )

    drawPlanAScreen(
        rect: leftRect,
        cornerRadius: leftRadius,
        os: leftOS,
        strokeWidth: leftStroke,
        frameHex: 0xF7F8FA,
        frameAlpha: 0.96,
        fillHex: 0xFFFFFF,
        fillAlpha: 0.11,
        elemHex: 0xFFFFFF,
        elemAlpha: 0.98,
        menuAlpha: 0.80,
        seamEdge: .right
    )

    // 3. 屏幕接缝处翡翠光学辉光（#1A9E6F → #34D399 → #C6FBE5 + 中心跨缝微光菱形）
    let seamLen = seamTop - seamBottom
    let seamMidY = (seamBottom + seamTop) * 0.5

    // 3a. 收敛椭圆形翡翠漫反射光晕
    if let seamGlow = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x34D399, alpha: 0.50, space: colorSpace),
            srgbColor(0x1A9E6F, alpha: 0.16, space: colorSpace),
            srgbColor(0x1A9E6F, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.48, 1.0]
    ) {
        ctx.saveGState()
        ctx.translateBy(x: seamX, y: seamMidY)
        ctx.scaleBy(x: seamHaloRx / (seamLen * 0.58), y: 1.0)
        ctx.drawRadialGradient(
            seamGlow,
            startCenter: .zero,
            startRadius: 0,
            endCenter: .zero,
            endRadius: seamLen * 0.58,
            options: []
        )
        ctx.restoreGState()
    }

    // 3b. 主接缝翡翠光柱（两端圆头平滑渐隐）
    let beamW = seamThickness * (pixelSize <= 24 ? 1.25 : 1.0)
    let railRect = CGRect(x: seamX - beamW * 0.5, y: seamBottom, width: beamW, height: seamLen)
    let railPath = makeRoundedRectPath(in: railRect, radius: beamW * 0.5)
    ctx.saveGState()
    ctx.addPath(railPath)
    ctx.clip()
    if let railGrad = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x1A9E6F, alpha: 0.0, space: colorSpace),
            srgbColor(0x34D399, alpha: 0.96, space: colorSpace),
            srgbColor(0xC6FBE5, alpha: 1.0, space: colorSpace),
            srgbColor(0x34D399, alpha: 0.96, space: colorSpace),
            srgbColor(0x1A9E6F, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.16, 0.5, 0.84, 1.0]
    ) {
        ctx.drawLinearGradient(
            railGrad,
            start: CGPoint(x: seamX, y: seamBottom),
            end: CGPoint(x: seamX, y: seamTop),
            options: []
        )
    }
    ctx.restoreGState()

    // 3c. 中心极细亮白高光芯
    let coreW = beamW * 0.44
    let coreRect = CGRect(
        x: seamX - coreW * 0.5,
        y: seamBottom + seamLen * 0.14,
        width: coreW,
        height: seamLen * 0.72
    )
    let corePath = makeRoundedRectPath(in: coreRect, radius: coreW * 0.5)
    ctx.addPath(corePath)
    ctx.setFillColor(srgbColor(0xC6FBE5, alpha: 0.92, space: colorSpace))
    ctx.fillPath()

    // 3d. 跨缝几何菱形微光标（表达双屏无缝穿越）
    let dRx: CGFloat = 26.0
    let dRy: CGFloat = 36.0
    let diamond = CGMutablePath()
    diamond.move(to: CGPoint(x: seamX, y: seamMidY + dRy))
    diamond.addLine(to: CGPoint(x: seamX + dRx, y: seamMidY))
    diamond.addLine(to: CGPoint(x: seamX, y: seamMidY - dRy))
    diamond.addLine(to: CGPoint(x: seamX - dRx, y: seamMidY))
    diamond.closeSubpath()

    ctx.saveGState()
    ctx.setShadow(
        offset: .zero,
        blur: 14.0 * bodyScale,
        color: srgbColor(0x1A9E6F, alpha: 0.55, space: colorSpace)
    )
    ctx.addPath(diamond)
    ctx.setFillColor(srgbColor(0x34D399, alpha: 1.0, space: colorSpace))
    ctx.fillPath()
    ctx.restoreGState()

    let innerDiamond = CGMutablePath()
    innerDiamond.move(to: CGPoint(x: seamX, y: seamMidY + 19.2))
    innerDiamond.addLine(to: CGPoint(x: seamX + 13.6, y: seamMidY))
    innerDiamond.addLine(to: CGPoint(x: seamX, y: seamMidY - 19.2))
    innerDiamond.addLine(to: CGPoint(x: seamX - 13.6, y: seamMidY))
    innerDiamond.closeSubpath()
    ctx.addPath(innerDiamond)
    ctx.setFillColor(srgbColor(0xECFEF6, alpha: 0.98, space: colorSpace))
    ctx.fillPath()

    ctx.restoreGState() // 退出 flatFullBleed 变换

    // 4. 外壳顶部受光内描边（Rim Light，深浅壁纸均利落清晰）
    ctx.saveGState()
    ctx.addPath(bodyPath)
    ctx.setLineWidth(4.0 * bodyScale)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    if let outerRim = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0xFFFFFF, alpha: 0.26, space: colorSpace),
            srgbColor(0xFFFFFF, alpha: 0.08, space: colorSpace),
            srgbColor(0xFFFFFF, alpha: 0.03, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.35, 1.0]
    ) {
        ctx.drawLinearGradient(
            outerRim,
            start: CGPoint(x: bodyRect.midX, y: bodyRect.maxY),
            end: CGPoint(x: bodyRect.midX, y: bodyRect.minY),
            options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
        )
    }
    ctx.restoreGState()

    ctx.restoreGState() // 退出 bodyPath 裁切

    guard let image = ctx.makeImage() else {
        fatalError("无法导出 \(pixelSize)×\(pixelSize) 矢量图标图像")
    }
    return image
}

func savePNG(_ image: CGImage, to url: URL) throws {
    let dir = url.deletingLastPathComponent()
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    guard let dest = CGImageDestinationCreateWithURL(
        url as CFURL,
        UTType.png.identifier as CFString,
        1,
        nil
    ) else {
        throw NSError(domain: "make_icon", code: 1, userInfo: [NSLocalizedDescriptionKey: "无法创建 PNG 写入目标"])
    }
    CGImageDestinationAddImage(dest, image, nil)
    guard CGImageDestinationFinalize(dest) else {
        throw NSError(domain: "make_icon", code: 2, userInfo: [NSLocalizedDescriptionKey: "PNG 写入失败"])
    }
}

func buildICNS(to outputURL: URL) throws {
    let iconsetURL = FileManager.default.temporaryDirectory
        .appendingPathComponent("MiDisplay-\(UUID().uuidString).iconset", isDirectory: true)
    try FileManager.default.createDirectory(at: iconsetURL, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: iconsetURL) }

    let entries: [(String, Int)] = [
        ("icon_16x16.png", 16),
        ("icon_16x16@2x.png", 32),
        ("icon_32x32.png", 32),
        ("icon_32x32@2x.png", 64),
        ("icon_128x128.png", 128),
        ("icon_128x128@2x.png", 256),
        ("icon_256x256.png", 256),
        ("icon_256x256@2x.png", 512),
        ("icon_512x512.png", 512),
        ("icon_512x512@2x.png", 1024),
    ]

    // 直接按目标像素尺寸纯矢量渲染每一档，避免小尺寸二次缩放糊边
    var cache: [Int: CGImage] = [:]
    for (name, size) in entries {
        let img = cache[size] ?? {
            let rendered = renderVectorIcon(edition: .macOS, pixelSize: size, flatFullBleed: false)
            cache[size] = rendered
            return rendered
        }()
        try savePNG(img, to: iconsetURL.appendingPathComponent(name))
    }

    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
    process.arguments = ["-c", "icns", iconsetURL.path, "-o", outputURL.path]
    try process.run()
    process.waitUntilExit()
    guard process.terminationStatus == 0 else {
        fputs("iconutil failed with exit code \(process.terminationStatus)\n", stderr)
        exit(process.terminationStatus)
    }
}

let options = parseOptions()
try FileManager.default.createDirectory(at: assetsDir, withIntermediateDirectories: true)

let macMaster1024 = renderVectorIcon(edition: .macOS, pixelSize: 1024, flatFullBleed: false)
try savePNG(macMaster1024, to: logoURL)
print("✅ 已纯矢量生成 macOS 母版 \(logoURL.path) (1024×1024)")

try buildICNS(to: icnsURL)
print("✅ 已纯矢量生成 macOS 图标 \(icnsURL.path) (10 档全尺寸 icns)")

let winMaster1024 = renderVectorIcon(edition: .windows, pixelSize: 1024, flatFullBleed: false)
try savePNG(winMaster1024, to: options.windowsMasterOutput)
print("✅ 已纯矢量生成 Windows 母版 \(options.windowsMasterOutput.path) (1024×1024)")

if let flatURL = options.flatMasterOutput {
    let flat1024 = renderVectorIcon(edition: .macOS, pixelSize: 1024, flatFullBleed: true)
    try savePNG(flat1024, to: flatURL)
    print("✅ 已导出 macOS 满幅母版 \(flatURL.path) (1024×1024)")
}
