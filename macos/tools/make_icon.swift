#!/usr/bin/env swift
// 生成 macOS 应用图标 Assets/AppIcon.icns（零依赖，仅使用 macOS CoreGraphics + iconutil）。
// 用法：swift macos/tools/make_icon.swift

import AppKit
import CoreGraphics
import Foundation

let scriptURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
let repoRoot = scriptURL
    .deletingLastPathComponent() // tools
    .deletingLastPathComponent() // macos
    .deletingLastPathComponent() // repo root

let assetsDir = repoRoot.appendingPathComponent("Assets", isDirectory: true)
let icnsURL = assetsDir.appendingPathComponent("AppIcon.icns")
let iconsetURL = FileManager.default.temporaryDirectory
    .appendingPathComponent("MonitorSwitch-\(UUID().uuidString).iconset", isDirectory: true)

func makeContinuousRoundedRect(in rect: CGRect, radius: CGFloat) -> CGPath {
    CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)
}

func renderAppIcon(pixelSize: Int) -> NSBitmapImageRep {
    let s = CGFloat(pixelSize)
    guard let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil,
        pixelsWide: pixelSize,
        pixelsHigh: pixelSize,
        bitsPerSample: 8,
        samplesPerPixel: 4,
        hasAlpha: true,
        isPlanar: false,
        colorSpaceName: .deviceRGB,
        bytesPerRow: 0,
        bitsPerPixel: 0
    ) else {
        fatalError("Failed to create bitmap image rep")
    }
    rep.size = NSSize(width: s, height: s)

    guard let nsCtx = NSGraphicsContext(bitmapImageRep: rep) else {
        fatalError("Failed to create graphics context")
    }
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = nsCtx
    let ctx = nsCtx.cgContext
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    ctx.interpolationQuality = .high

    // Clear transparent canvas
    ctx.clear(CGRect(x: 0, y: 0, width: s, height: s))

    // macOS HIG standard icon tile bounds (~80.5% of canvas with soft outer shadow)
    let margin = s * 0.098
    let tileRect = CGRect(x: margin, y: margin, width: s - margin * 2, height: s - margin * 2)
    let tileRadius = tileRect.width * 0.225
    let tilePath = makeContinuousRoundedRect(in: tileRect, radius: tileRadius)

    // Subtle drop shadow under the tile
    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.018),
        blur: s * 0.036,
        color: CGColor(red: 0.02, green: 0.09, blue: 0.22, alpha: 0.34)
    )
    ctx.addPath(tilePath)
    ctx.setFillColor(CGColor(red: 0.07, green: 0.32, blue: 0.68, alpha: 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    // Background gradient clipped to squircle tile
    ctx.saveGState()
    ctx.addPath(tilePath)
    ctx.clip()

    let colorSpace = CGColorSpaceCreateDeviceRGB()
    let bgColors = [
        CGColor(red: 0.19, green: 0.56, blue: 0.96, alpha: 1.0), // Top bright cobalt
        CGColor(red: 0.09, green: 0.37, blue: 0.78, alpha: 1.0), // Mid rich blue
        CGColor(red: 0.04, green: 0.22, blue: 0.54, alpha: 1.0), // Bottom deep navy
    ] as CFArray
    if let gradient = CGGradient(colorsSpace: colorSpace, colors: bgColors, locations: [0.0, 0.52, 1.0]) {
        ctx.drawLinearGradient(
            gradient,
            start: CGPoint(x: s * 0.5, y: tileRect.maxY),
            end: CGPoint(x: s * 0.5, y: tileRect.minY),
            options: []
        )
    }

    // Subtle radial top-left glow
    let glowColors = [
        CGColor(red: 0.55, green: 0.82, blue: 1.0, alpha: 0.28),
        CGColor(red: 0.55, green: 0.82, blue: 1.0, alpha: 0.0),
    ] as CFArray
    if let radial = CGGradient(colorsSpace: colorSpace, colors: glowColors, locations: [0.0, 1.0]) {
        ctx.drawRadialGradient(
            radial,
            startCenter: CGPoint(x: tileRect.minX + tileRect.width * 0.32, y: tileRect.maxY - tileRect.height * 0.16),
            startRadius: 0,
            endCenter: CGPoint(x: tileRect.minX + tileRect.width * 0.32, y: tileRect.maxY - tileRect.height * 0.16),
            endRadius: tileRect.width * 0.72,
            options: []
        )
    }

    // Subtle inner top-edge highlight rim
    ctx.addPath(tilePath)
    ctx.setStrokeColor(CGColor(red: 1.0, green: 1.0, blue: 1.0, alpha: 0.22))
    ctx.setLineWidth(max(1.0, s * 0.008))
    ctx.strokePath()
    ctx.restoreGState()

    // Monitor glyph (CoreGraphics Y grows upward)
    let stroke = max(1.2, s * 0.048)
    let monitorWidth = tileRect.width * 0.65
    let monitorHeight = tileRect.height * 0.43
    let monitorRect = CGRect(
        x: s * 0.5 - monitorWidth * 0.5,
        y: tileRect.minY + tileRect.height * 0.345,
        width: monitorWidth,
        height: monitorHeight
    )
    let monitorRadius = monitorRect.height * 0.17
    let monitorPath = makeContinuousRoundedRect(in: monitorRect, radius: monitorRadius)

    // Subtle translucent screen glass fill
    ctx.saveGState()
    ctx.addPath(monitorPath)
    ctx.setFillColor(CGColor(red: 1.0, green: 1.0, blue: 1.0, alpha: 0.12))
    ctx.fillPath()
    ctx.restoreGState()

    // Drop shadow for crisp unified white glyph
    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.012),
        blur: s * 0.022,
        color: CGColor(red: 0.01, green: 0.09, blue: 0.25, alpha: 0.34)
    )
    ctx.beginTransparencyLayer(auxiliaryInfo: nil)

    let white = CGColor(red: 1.0, green: 1.0, blue: 1.0, alpha: 1.0)
    ctx.setStrokeColor(white)
    ctx.setFillColor(white)
    ctx.setLineCap(.round)
    ctx.setLineJoin(.round)

    // Screen bezel outline
    ctx.addPath(monitorPath)
    ctx.setLineWidth(stroke)
    ctx.strokePath()

    // Stand neck
    let standTop = monitorRect.minY - stroke * 0.25
    let standBottom = tileRect.minY + tileRect.height * 0.205
    ctx.setLineWidth(stroke)
    ctx.move(to: CGPoint(x: s * 0.5, y: standTop))
    ctx.addLine(to: CGPoint(x: s * 0.5, y: standBottom))
    ctx.strokePath()

    // Stand base
    let baseHalfWidth = tileRect.width * 0.175
    let baseY = tileRect.minY + tileRect.height * 0.195
    ctx.move(to: CGPoint(x: s * 0.5 - baseHalfWidth, y: baseY))
    ctx.addLine(to: CGPoint(x: s * 0.5 + baseHalfWidth, y: baseY))
    ctx.strokePath()

    // Bidirectional switch arrows inside the screen
    let arrowStroke = max(1.0, s * 0.032)
    let arrowHalfLen = monitorRect.width * 0.22
    let arrowHead = monitorRect.height * 0.125
    let upperY = monitorRect.midY + monitorRect.height * 0.135
    let lowerY = monitorRect.midY - monitorRect.height * 0.135

    ctx.setLineWidth(arrowStroke)

    // Upper arrow pointing right (->)
    let uStart = CGPoint(x: s * 0.5 - arrowHalfLen, y: upperY)
    let uEnd = CGPoint(x: s * 0.5 + arrowHalfLen, y: upperY)
    ctx.move(to: uStart)
    ctx.addLine(to: uEnd)
    ctx.move(to: CGPoint(x: uEnd.x - arrowHead, y: uEnd.y + arrowHead * 0.85))
    ctx.addLine(to: uEnd)
    ctx.addLine(to: CGPoint(x: uEnd.x - arrowHead, y: uEnd.y - arrowHead * 0.85))
    ctx.strokePath()

    // Lower arrow pointing left (<-)
    let lStart = CGPoint(x: s * 0.5 + arrowHalfLen, y: lowerY)
    let lEnd = CGPoint(x: s * 0.5 - arrowHalfLen, y: lowerY)
    ctx.move(to: lStart)
    ctx.addLine(to: lEnd)
    ctx.move(to: CGPoint(x: lEnd.x + arrowHead, y: lEnd.y + arrowHead * 0.85))
    ctx.addLine(to: lEnd)
    ctx.addLine(to: CGPoint(x: lEnd.x + arrowHead, y: lEnd.y - arrowHead * 0.85))
    ctx.strokePath()

    ctx.endTransparencyLayer()
    ctx.restoreGState()
    NSGraphicsContext.restoreGraphicsState()
    return rep
}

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

try FileManager.default.createDirectory(at: assetsDir, withIntermediateDirectories: true)
try FileManager.default.createDirectory(at: iconsetURL, withIntermediateDirectories: true)
defer { try? FileManager.default.removeItem(at: iconsetURL) }

for (name, size) in entries {
    let rep = renderAppIcon(pixelSize: size)
    guard let png = rep.representation(using: .png, properties: [:]) else {
        fatalError("Failed to encode PNG for \(name)")
    }
    try png.write(to: iconsetURL.appendingPathComponent(name))
}

let process = Process()
process.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
process.arguments = ["-c", "icns", iconsetURL.path, "-o", icnsURL.path]
try process.run()
process.waitUntilExit()
guard process.terminationStatus == 0 else {
    fputs("iconutil failed with exit code \(process.terminationStatus)\n", stderr)
    exit(process.terminationStatus)
}

print("✅ 已生成 \(icnsURL.path)")
