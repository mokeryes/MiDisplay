#!/usr/bin/env swift
// 生成 MiDisplay 应用图标与项目 Logo：
//   - Assets/Logo.png（512×512 透明底高清项目 Logo & 图标母版）
//   - Assets/AppIcon.icns（macOS 全尺寸高清应用图标，含 10 组标准尺寸）
//   - windows/Assets/AppIcon.ico（传入 --source 时联动调用 windows/tools/make_icon.py 生成）
//
// 用法：
//   1. 从原始设计图抠图并导出全平台图标：
//      swift macos/tools/make_icon.swift --source /path/to/master.jpg
//   2. 无参数运行（直接从仓库内 Assets/Logo.png 重建 Assets/AppIcon.icns）：
//      swift macos/tools/make_icon.swift

import AppKit
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

struct SourceCutoutSpec {
    // 2000×2000 原图实测超椭圆几何参数（内缩 2.5px 彻底消除白底毛边）
    let refSize: Double = 2000.0
    let cx: Double = 999.5
    let cy: Double = 999.5
    let rx: Double = 602.0
    let ry: Double = 606.0
    let exponent: Double = 4.92
    let featherPx: Double = 1.2
}

let scriptURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
let repoRoot = scriptURL
    .deletingLastPathComponent() // tools
    .deletingLastPathComponent() // macos
    .deletingLastPathComponent() // repo root

let assetsDir = repoRoot.appendingPathComponent("Assets", isDirectory: true)
let logoURL = assetsDir.appendingPathComponent("Logo.png")
let icnsURL = assetsDir.appendingPathComponent("AppIcon.icns")
let windowsIconScriptURL = repoRoot
    .appendingPathComponent("windows", isDirectory: true)
    .appendingPathComponent("tools", isDirectory: true)
    .appendingPathComponent("make_icon.py")

func printUsage() {
    print("""
    用法:
      swift macos/tools/make_icon.swift [--source <原图路径.jpg/.png>]

    说明:
      --source <path>  从白底高分辨率设计原图按超椭圆精确抠图，生成 Assets/Logo.png、
                       Assets/AppIcon.icns，并调用 windows/tools/make_icon.py 生成 Windows .ico。
      (无参数)          直接读取仓库内 Assets/Logo.png 重建 Assets/AppIcon.icns。
    """)
}

func parseSourcePath() -> URL? {
    let args = Array(CommandLine.arguments.dropFirst())
    var idx = 0
    var sourcePath: String?
    while idx < args.count {
        let arg = args[idx]
        if arg == "-h" || arg == "--help" {
            printUsage()
            exit(0)
        } else if arg == "--source" {
            guard idx + 1 < args.count else {
                fputs("错误：--source 缺少文件路径参数\n", stderr)
                exit(1)
            }
            sourcePath = args[idx + 1]
            idx += 2
        } else if arg.hasPrefix("--source=") {
            sourcePath = String(arg.dropFirst("--source=".count))
            idx += 1
        } else {
            fputs("错误：未知参数 \(arg)\n", stderr)
            printUsage()
            exit(1)
        }
    }
    if let path = sourcePath {
        return URL(fileURLWithPath: path).standardizedFileURL
    }
    return nil
}

func loadCGImage(from url: URL) -> CGImage {
    guard let src = CGImageSourceCreateWithURL(url as CFURL, nil),
          let img = CGImageSourceCreateImageAtIndex(src, 0, nil)
    else {
        fputs("错误：无法读取图像文件 \(url.path)\n", stderr)
        exit(1)
    }
    return img
}

func savePNG(_ image: CGImage, to url: URL) throws {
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

func smoothstep(_ edge0: Double, _ edge1: Double, _ x: Double) -> Double {
    let t = max(0.0, min(1.0, (x - edge0) / (edge1 - edge0)))
    return t * t * (3.0 - 2.0 * t)
}

/// 从 2000×2000（或等比尺寸）原图精确抠出透明底圆角超椭圆图标主体（边缘 1.2px 亚像素羽化，零白边）
func extractSquircleSubject(from source: CGImage, spec: SourceCutoutSpec = SourceCutoutSpec()) -> CGImage {
    let width = source.width
    let height = source.height
    let bytesPerRow = width * 4
    var srcPixels = [UInt8](repeating: 0, count: height * bytesPerRow)

    let colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
    let bitmapInfo = CGBitmapInfo.byteOrder32Big.rawValue | CGImageAlphaInfo.premultipliedLast.rawValue

    guard let decodeCtx = CGContext(
        data: &srcPixels,
        width: width,
        height: height,
        bitsPerComponent: 8,
        bytesPerRow: bytesPerRow,
        space: colorSpace,
        bitmapInfo: bitmapInfo
    ) else {
        fatalError("无法创建源图像解码上下文")
    }
    decodeCtx.draw(source, in: CGRect(x: 0, y: 0, width: width, height: height))

    let scaleX = Double(width) / spec.refSize
    let scaleY = Double(height) / spec.refSize
    let cx = spec.cx * scaleX
    let cy = spec.cy * scaleY
    let rx = spec.rx * scaleX
    let ry = spec.ry * scaleY
    let n = spec.exponent
    let feather = spec.featherPx * 0.5 * (scaleX + scaleY)
    let halfFeather = feather * 0.5

    // 精确裁剪包围盒（含 2px 透明安全边）
    let minX = max(0, Int(floor(cx - rx - halfFeather - 2.0)))
    let maxX = min(width - 1, Int(ceil(cx + rx + halfFeather + 2.0)))
    let minY = max(0, Int(floor(cy - ry - halfFeather - 2.0)))
    let maxY = min(height - 1, Int(ceil(cy + ry + halfFeather + 2.0)))
    let outW = maxX - minX + 1
    let outH = maxY - minY + 1
    let outBytesPerRow = outW * 4
    var outPixels = [UInt8](repeating: 0, count: outH * outBytesPerRow)

    for oy in 0..<outH {
        let sy = minY + oy
        let dy = abs(Double(sy) - cy)
        let uy = dy / ry
        let uyPowN = pow(uy, n)
        let uyPowNm1 = uy > 0.0 ? pow(uy, n - 1.0) : 0.0

        for ox in 0..<outW {
            let sx = minX + ox
            let dx = abs(Double(sx) - cx)
            let ux = dx / rx
            let uxPowN = pow(ux, n)
            let sum = uxPowN + uyPowN

            let alpha: Double
            if sum <= 1e-12 {
                alpha = 1.0
            } else {
                let g = pow(sum, 1.0 / n)
                let uxPowNm1 = ux > 0.0 ? pow(ux, n - 1.0) : 0.0
                let gPow1mN = pow(g, 1.0 - n)
                let gx = (uxPowNm1 / rx) * gPow1mN
                let gy = (uyPowNm1 / ry) * gPow1mN
                let gradLen = hypot(gx, gy)
                let signedDist = gradLen > 1e-12 ? (g - 1.0) / gradLen : (g - 1.0) * min(rx, ry)

                if signedDist <= -halfFeather {
                    alpha = 1.0
                } else if signedDist >= halfFeather {
                    alpha = 0.0
                } else {
                    alpha = 1.0 - smoothstep(-halfFeather, halfFeather, signedDist)
                }
            }

            if alpha <= 0.0 {
                continue
            }

            let srcIdx = sy * bytesPerRow + sx * 4
            let dstIdx = oy * outBytesPerRow + ox * 4

            // 还原非预乘 RGB 后按新 alpha 预乘，保证边缘过渡纯净无白边
            let srcA = Double(srcPixels[srcIdx + 3]) / 255.0
            let r: Double
            let gCol: Double
            let b: Double
            if srcA > 1e-6 {
                r = min(255.0, Double(srcPixels[srcIdx]) / srcA)
                gCol = min(255.0, Double(srcPixels[srcIdx + 1]) / srcA)
                b = min(255.0, Double(srcPixels[srcIdx + 2]) / srcA)
            } else {
                r = 0; gCol = 0; b = 0
            }

            let finalA = alpha * srcA
            outPixels[dstIdx] = UInt8(max(0, min(255, Int((r * finalA).rounded()))))
            outPixels[dstIdx + 1] = UInt8(max(0, min(255, Int((gCol * finalA).rounded()))))
            outPixels[dstIdx + 2] = UInt8(max(0, min(255, Int((b * finalA).rounded()))))
            outPixels[dstIdx + 3] = UInt8(max(0, min(255, Int((finalA * 255.0).rounded()))))
        }
    }

    guard let outCtx = CGContext(
        data: &outPixels,
        width: outW,
        height: outH,
        bitsPerComponent: 8,
        bytesPerRow: outBytesPerRow,
        space: colorSpace,
        bitmapInfo: bitmapInfo
    ), let cropped = outCtx.makeImage() else {
        fatalError("无法创建抠图输出图像")
    }
    return cropped
}

/// 在 1024×1024 透明画布上按 Apple macOS Sequoia / HIG 规范合成（824×824 主体居中 + 原生柔和黑投影）
func composeMacOSMasterCanvas(subject: CGImage) -> CGImage {
    let canvasSize = 1024
    let colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
    let bitmapInfo = CGBitmapInfo.byteOrder32Big.rawValue | CGImageAlphaInfo.premultipliedLast.rawValue

    guard let ctx = CGContext(
        data: nil,
        width: canvasSize,
        height: canvasSize,
        bitsPerComponent: 8,
        bytesPerRow: canvasSize * 4,
        space: colorSpace,
        bitmapInfo: bitmapInfo
    ) else {
        fatalError("无法创建 1024×1024 合成画布")
    }

    ctx.clear(CGRect(x: 0, y: 0, width: canvasSize, height: canvasSize))
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high

    // 主体 824×824 居中于 (100, 100)，四周 100px 标准边距
    // 因 extractSquircleSubject 含约 2px 透明安全边，绘制矩形外扩等比 2px 以使实心主体精准落在 824×824
    let padRatioX = 2.6 / Double(subject.width)
    let padRatioY = 2.6 / Double(subject.height)
    let bodySize = 824.0
    let drawW = bodySize / (1.0 - 2.0 * padRatioX)
    let drawH = bodySize / (1.0 - 2.0 * padRatioY)
    let drawRect = CGRect(
        x: (Double(canvasSize) - drawW) * 0.5,
        y: (Double(canvasSize) - drawH) * 0.5,
        width: drawW,
        height: drawH
    )

    let shadowColor = CGColor(
        colorSpace: colorSpace,
        components: [0.0, 0.0, 0.0, 0.28]
    )!

    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -18), blur: 34, color: shadowColor)
    ctx.draw(subject, in: drawRect)
    ctx.restoreGState()

    guard let master = ctx.makeImage() else {
        fatalError("无法导出 1024×1024 合成画布")
    }
    return master
}

/// 高质量缩放至目标正方形像素尺寸（保持 sRGB + 透明通道）
func resizeImage(_ image: CGImage, pixelSize: Int) -> CGImage {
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
        fatalError("无法创建 \(pixelSize)×\(pixelSize) 缩放上下文")
    }

    ctx.clear(CGRect(x: 0, y: 0, width: pixelSize, height: pixelSize))
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high
    ctx.draw(image, in: CGRect(x: 0, y: 0, width: pixelSize, height: pixelSize))

    guard let resized = ctx.makeImage() else {
        fatalError("无法导出 \(pixelSize)×\(pixelSize) 缩放图像")
    }
    return resized
}

func buildICNS(from master: CGImage, to outputURL: URL) throws {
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

    for (name, size) in entries {
        let img = (master.width == size && master.height == size) ? master : resizeImage(master, pixelSize: size)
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

func runWindowsIconScript() throws {
    guard FileManager.default.fileExists(atPath: windowsIconScriptURL.path) else {
        fputs("警告：未找到 \(windowsIconScriptURL.path)，跳过 Windows 图标生成\n", stderr)
        return
    }
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    process.arguments = ["python3", windowsIconScriptURL.path]
    try process.run()
    process.waitUntilExit()
    guard process.terminationStatus == 0 else {
        fputs("windows/tools/make_icon.py failed with exit code \(process.terminationStatus)\n", stderr)
        exit(process.terminationStatus)
    }
}

try FileManager.default.createDirectory(at: assetsDir, withIntermediateDirectories: true)

if let sourceURL = parseSourcePath() {
    let sourceImg = loadCGImage(from: sourceURL)
    let subject = extractSquircleSubject(from: sourceImg)
    let master1024 = composeMacOSMasterCanvas(subject: subject)

    let logo512 = resizeImage(master1024, pixelSize: 512)
    try savePNG(logo512, to: logoURL)
    print("✅ 已生成 \(logoURL.path) (512×512)")

    try buildICNS(from: master1024, to: icnsURL)
    print("✅ 已生成 \(icnsURL.path) (1024×1024 icns)")

    try runWindowsIconScript()
} else {
    guard FileManager.default.fileExists(atPath: logoURL.path) else {
        fputs("错误：未找到 \(logoURL.path)，请先使用 --source <原图路径> 生成母版\n", stderr)
        exit(1)
    }
    let logoImg = loadCGImage(from: logoURL)
    try buildICNS(from: logoImg, to: icnsURL)
    print("✅ 已从 Assets/Logo.png 重建 \(icnsURL.path)")
}
