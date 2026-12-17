#!/usr/bin/env swift
// 100% CoreGraphics 纯矢量生成 MiDisplay 应用图标「钛曜双屏 · 翡翠光缝（Obsidian Dual-Display & Jade Seam）」：
//   - Assets/Logo.png（1024×1024 透明底高清矢量母版，严格遵循 DESIGN.md 与 Apple HIG 824×824 安全区，零烘焙脏阴影）
//   - Assets/AppIcon.icns（macOS 全尺寸 10 档高清应用图标）
//
// 用法：
//   swift macos/tools/make_icon.swift
//   swift macos/tools/make_icon.swift --flat-master /path/to/flat.png   # 额外导出无外留白 1024×1024 矢量母版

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
let icnsURL = assetsDir.appendingPathComponent("AppIcon.icns")

struct CLIOptions {
    var flatMasterOutput: URL? = nil
}

func printUsage() {
    print("""
    用法:
      swift macos/tools/make_icon.swift [--flat-master <路径.png>]

    说明:
      (无参数)                  纯 CoreGraphics 矢量渲染 Assets/Logo.png (1024×1024) 与 Assets/AppIcon.icns。
      --flat-master <path>      额外导出无外留白的 1024×1024 满幅超椭圆矢量 PNG（供 Windows 或外部采样）。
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
func makeSquirclePath(in rect: CGRect, exponent n: CGFloat = 4.9, segments: Int = 256) -> CGPath {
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

/// 纯矢量绘制「钛曜双屏 · 翡翠光缝（Obsidian Dual-Display & Jade Seam）」
/// - Parameters:
///   - pixelSize: 画布边长（如 1024）
///   - flatFullBleed: `false` 时按 macOS HIG 将主体绘制在 824/1024 居中安全区（无死烘焙阴影）；`true` 时满幅绘制
func renderVectorIcon(pixelSize: Int = 1024, flatFullBleed: Bool = false) -> CGImage {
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

    let bodyRect: CGRect = flatFullBleed
        ? CGRect(x: 8, y: 8, width: 1008, height: 1008)
        : CGRect(x: 100, y: 100, width: 824, height: 824)

    // 内部坐标以 bodyRect 为基准归一化缩放（标准 824×824 = 1.0x）
    let bodyScale = bodyRect.width / 824.0
    let bodyPath = makeSquirclePath(in: bodyRect, exponent: 4.92)

    // 1. 深空钛曜底板（左上 #22242B → 右下 #111215），严禁任何高饱和蓝色或橙紫渐变
    ctx.saveGState()
    ctx.addPath(bodyPath)
    ctx.clip()

    if let bgGradient = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x22242B, alpha: 1.0, space: colorSpace),
            srgbColor(0x181A20, alpha: 1.0, space: colorSpace),
            srgbColor(0x111215, alpha: 1.0, space: colorSpace),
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

    // 中心偏上极淡银雾径向微光（#E4ECF4 @ 0.08）
    let mistCenter = CGPoint(x: bodyRect.midX - 24 * bodyScale, y: bodyRect.midY + 132 * bodyScale)
    if let mistGradient = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0xE4ECF4, alpha: 0.085, space: colorSpace),
            srgbColor(0xE4ECF4, alpha: 0.03, space: colorSpace),
            srgbColor(0xE4ECF4, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.48, 1.0]
    ) {
        ctx.drawRadialGradient(
            mistGradient,
            startCenter: mistCenter,
            startRadius: 0,
            endCenter: mistCenter,
            endRadius: 520 * bodyScale,
            options: []
        )
    }

    // 2. 前景：左右错落并置的两枚精密同心圆角银钛玻璃屏幕框（零支架、零 UI 滑块）
    // 将局部原点移至 bodyRect 左下角，按 824×824 基准坐标绘制
    ctx.saveGState()
    ctx.translateBy(x: bodyRect.minX, y: bodyRect.minY)
    ctx.scaleBy(x: bodyScale, y: bodyScale)

    // 左主屏（较大、略靠上）与右副屏（略紧凑、错落偏下），中间保留 28pt 光学接缝
    let leftScreen = CGRect(x: 112, y: 214, width: 326, height: 422)
    let rightScreen = CGRect(x: 466, y: 186, width: 246, height: 350)
    let leftRadius: CGFloat = 46
    let rightRadius: CGFloat = 40
    let seamX: CGFloat = (leftScreen.maxX + rightScreen.minX) * 0.5 // 452.0
    let seamBottom: CGFloat = max(leftScreen.minY, rightScreen.minY) + 34 // 248.0
    let seamTop: CGFloat = min(leftScreen.maxY, rightScreen.maxY) - 34    // 502.0
    let seamMidY: CGFloat = (seamBottom + seamTop) * 0.5                  // 375.0

    // 辅助函数：绘制一枚银钛液态玻璃屏框
    func drawGlassScreen(rect: CGRect, radius: CGFloat, fillAlpha: CGFloat, strokeAlpha: CGFloat, lineWidth: CGFloat) {
        let screenPath = makeRoundedRectPath(in: rect, radius: radius)

        // 基础半透银钛填充（#F4F4F7）
        ctx.saveGState()
        ctx.addPath(screenPath)
        ctx.clip()

        ctx.setFillColor(srgbColor(0xF4F4F7, alpha: fillAlpha, space: colorSpace))
        ctx.fill(rect)

        // 左上微弱斜向玻璃受光渐层，增加层次感而不过曝
        if let sheen = CGGradient(
            colorsSpace: colorSpace,
            colors: [
                srgbColor(0xFFFFFF, alpha: fillAlpha * 0.65, space: colorSpace),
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

        // 同心内嵌微光框线（内缩 16pt，内圆角 = 外圆角 - 16pt）
        let innerRect = rect.insetBy(dx: 16, dy: 16)
        let innerPath = makeRoundedRectPath(in: innerRect, radius: max(12, radius - 16))
        ctx.addPath(innerPath)
        ctx.setStrokeColor(srgbColor(0xFFFFFF, alpha: strokeAlpha * 0.22, space: colorSpace))
        ctx.setLineWidth(2.0)
        ctx.strokePath()
        ctx.restoreGState()

        // 顶光受光描边（顶部 strokeAlpha，底部收轻至 0.28 * strokeAlpha）
        ctx.saveGState()
        ctx.addPath(screenPath)
        ctx.setLineWidth(lineWidth)
        ctx.replacePathWithStrokedPath()
        ctx.clip()
        if let rimGrad = CGGradient(
            colorsSpace: colorSpace,
            colors: [
                srgbColor(0xFFFFFF, alpha: strokeAlpha, space: colorSpace),
                srgbColor(0xE4ECF4, alpha: strokeAlpha * 0.55, space: colorSpace),
                srgbColor(0xFFFFFF, alpha: strokeAlpha * 0.28, space: colorSpace),
            ] as CFArray,
            locations: [0.0, 0.45, 1.0]
        ) {
            ctx.drawLinearGradient(
                rimGrad,
                start: CGPoint(x: rect.midX, y: rect.maxY + lineWidth),
                end: CGPoint(x: rect.midX, y: rect.minY - lineWidth),
                options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
            )
        }
        ctx.restoreGState()
    }

    // 右副屏先绘，左主屏后绘
    drawGlassScreen(rect: rightScreen, radius: rightRadius, fillAlpha: 0.09, strokeAlpha: 0.28, lineWidth: 4.5)
    drawGlassScreen(rect: leftScreen, radius: leftRadius, fillAlpha: 0.14, strokeAlpha: 0.42, lineWidth: 5.2)

    // 3. 点睛光学接缝（面积占比 ≤ 2%）：#2CC28B 翡翠能量轨 + #6EE7B7 中心高光 + 跨缝几何菱形微光标
    // 3a. 极收敛翡翠局部漫反射微光（严格限定在光缝邻域）
    if let seamGlow = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x2CC28B, alpha: 0.32, space: colorSpace),
            srgbColor(0x2CC28B, alpha: 0.10, space: colorSpace),
            srgbColor(0x2CC28B, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.45, 1.0]
    ) {
        ctx.saveGState()
        ctx.translateBy(x: seamX, y: seamMidY)
        ctx.scaleBy(x: 0.45, y: 1.0)
        ctx.drawRadialGradient(
            seamGlow,
            startCenter: .zero,
            startRadius: 0,
            endCenter: .zero,
            endRadius: (seamTop - seamBottom) * 0.65,
            options: []
        )
        ctx.restoreGState()
    }

    // 3b. 翡翠主光学能量轨（两端圆头平滑渐隐）
    let railRect = CGRect(x: seamX - 4.0, y: seamBottom, width: 8.0, height: seamTop - seamBottom)
    let railPath = makeRoundedRectPath(in: railRect, radius: 4.0)
    ctx.saveGState()
    ctx.addPath(railPath)
    ctx.clip()
    if let railGrad = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x2CC28B, alpha: 0.0, space: colorSpace),
            srgbColor(0x2CC28B, alpha: 0.96, space: colorSpace),
            srgbColor(0x6EE7B7, alpha: 1.0, space: colorSpace),
            srgbColor(0x2CC28B, alpha: 0.96, space: colorSpace),
            srgbColor(0x2CC28B, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.18, 0.5, 0.82, 1.0]
    ) {
        ctx.drawLinearGradient(
            railGrad,
            start: CGPoint(x: seamX, y: seamBottom),
            end: CGPoint(x: seamX, y: seamTop),
            options: []
        )
    }
    ctx.restoreGState()

    // 3c. 翡翠轨中心极细高光芯（#6EE7B7）
    let coreRect = CGRect(x: seamX - 1.5, y: seamBottom + 36, width: 3.0, height: (seamTop - seamBottom) - 72)
    let corePath = makeRoundedRectPath(in: coreRect, radius: 1.5)
    ctx.saveGState()
    ctx.addPath(corePath)
    ctx.clip()
    if let coreGrad = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0x6EE7B7, alpha: 0.0, space: colorSpace),
            srgbColor(0xD1FAE5, alpha: 0.95, space: colorSpace),
            srgbColor(0x6EE7B7, alpha: 0.0, space: colorSpace),
        ] as CFArray,
        locations: [0.0, 0.5, 1.0]
    ) {
        ctx.drawLinearGradient(
            coreGrad,
            start: CGPoint(x: seamX, y: coreRect.minY),
            end: CGPoint(x: seamX, y: coreRect.maxY),
            options: []
        )
    }
    ctx.restoreGState()

    // 3d. 跨缝几何菱形微光标（清晰表达双屏无缝穿越，16×16 小尺寸依然醒目）
    let diamond = CGMutablePath()
    let dRx: CGFloat = 20.0
    let dRy: CGFloat = 26.0
    diamond.move(to: CGPoint(x: seamX, y: seamMidY + dRy))
    diamond.addLine(to: CGPoint(x: seamX + dRx, y: seamMidY))
    diamond.addLine(to: CGPoint(x: seamX, y: seamMidY - dRy))
    diamond.addLine(to: CGPoint(x: seamX - dRx, y: seamMidY))
    diamond.closeSubpath()

    ctx.saveGState()
    ctx.setShadow(
        offset: .zero,
        blur: 14.0 * bodyScale,
        color: srgbColor(0x2CC28B, alpha: 0.55, space: colorSpace)
    )
    ctx.addPath(diamond)
    ctx.setFillColor(srgbColor(0x6EE7B7, alpha: 1.0, space: colorSpace))
    ctx.fillPath()
    ctx.restoreGState()

    // 菱形内芯亮白高光，增强精密光学感
    let innerDiamond = CGMutablePath()
    innerDiamond.move(to: CGPoint(x: seamX, y: seamMidY + 13.0))
    innerDiamond.addLine(to: CGPoint(x: seamX + 10.0, y: seamMidY))
    innerDiamond.addLine(to: CGPoint(x: seamX, y: seamMidY - 13.0))
    innerDiamond.addLine(to: CGPoint(x: seamX - 10.0, y: seamMidY))
    innerDiamond.closeSubpath()
    ctx.addPath(innerDiamond)
    ctx.setFillColor(srgbColor(0xF4FBF8, alpha: 0.96, space: colorSpace))
    ctx.fillPath()

    ctx.restoreGState() // 退出 824×824 局部坐标系

    // 4. 外壳顶部极细受光内描边（Rim Light，保持图标边缘在深浅壁纸上都利落）
    ctx.saveGState()
    ctx.addPath(bodyPath)
    ctx.setLineWidth(3.0 * bodyScale)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    if let outerRim = CGGradient(
        colorsSpace: colorSpace,
        colors: [
            srgbColor(0xFFFFFF, alpha: 0.22, space: colorSpace),
            srgbColor(0xFFFFFF, alpha: 0.06, space: colorSpace),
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
            let rendered = renderVectorIcon(pixelSize: size, flatFullBleed: false)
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

let master1024 = renderVectorIcon(pixelSize: 1024, flatFullBleed: false)
try savePNG(master1024, to: logoURL)
print("✅ 已纯矢量生成 \(logoURL.path) (1024×1024)")

try buildICNS(to: icnsURL)
print("✅ 已纯矢量生成 \(icnsURL.path) (10 档全尺寸 icns)")

if let flatURL = options.flatMasterOutput {
    let flat1024 = renderVectorIcon(pixelSize: 1024, flatFullBleed: true)
    try savePNG(flat1024, to: flatURL)
    print("✅ 已导出无外留白母版 \(flatURL.path) (1024×1024)")
}
