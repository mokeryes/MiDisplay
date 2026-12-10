#!/usr/bin/env swift
// 生成 MiDisplay macOS 应用图标 Assets/AppIcon.icns（零依赖，仅使用 macOS CoreGraphics + iconutil）。
// 设计主题：小米活力橙（#FF6900 / #FF9500）× 澎湃 HyperOS 电光蓝青（#1664FF / #00D4FF）流体光感悬浮显示器。
// 用法：swift macos/tools/make_icon.swift

import AppKit
import CoreGraphics
import Foundation
import SwiftUI

let scriptURL = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
let repoRoot = scriptURL
    .deletingLastPathComponent() // tools
    .deletingLastPathComponent() // macos
    .deletingLastPathComponent() // repo root

let assetsDir = repoRoot.appendingPathComponent("Assets", isDirectory: true)
let icnsURL = assetsDir.appendingPathComponent("AppIcon.icns")
let iconsetURL = FileManager.default.temporaryDirectory
    .appendingPathComponent("MiDisplay-\(UUID().uuidString).iconset", isDirectory: true)

/// macOS Sequoia / HIG 原生连续曲率圆角矩形（与系统 Dock 图标轮廓 100% 像素级一致）
func makeSquirclePath(in rect: CGRect, radiusRatio: CGFloat = 0.2237) -> CGPath {
    let r = min(rect.width, rect.height) * radiusRatio
    return RoundedRectangle(cornerRadius: r, style: .continuous).path(in: rect).cgPath
}

func makeRoundedRect(in rect: CGRect, radius: CGFloat) -> CGPath {
    let r = min(radius, min(rect.width, rect.height) * 0.5)
    return CGPath(roundedRect: rect, cornerWidth: r, cornerHeight: r, transform: nil)
}

func rgba(_ r: CGFloat, _ g: CGFloat, _ b: CGFloat, _ a: CGFloat = 1.0) -> CGColor {
    CGColor(red: r / 255.0, green: g / 255.0, blue: b / 255.0, alpha: a)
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

    let colorSpace = CGColorSpaceCreateDeviceRGB()

    // 透明画布
    ctx.clear(CGRect(x: 0, y: 0, width: s, height: s))

    // macOS Sequoia / HIG 标准圆角超椭圆（约占画布 80.5%）
    let margin = s * 0.0975
    let tileRect = CGRect(x: margin, y: margin, width: s - margin * 2, height: s - margin * 2)
    let tilePath = makeSquirclePath(in: tileRect)

    // 1. 柔和立体外投影
    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.020),
        blur: s * 0.042,
        color: rgba(5, 12, 32, 0.42)
    )
    ctx.addPath(tilePath)
    ctx.setFillColor(rgba(12, 24, 52, 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    // 2. 澎湃星际深蓝基底 + 小米橙 × 澎湃电光蓝青交融流体光晕
    ctx.saveGState()
    ctx.addPath(tilePath)
    ctx.clip()

    // 深邃高级的澎湃星际深蓝渐变（#142850 / #1B4DFF → #091326）
    let baseColors = [
        rgba(24, 54, 118, 1.0), // 顶部星际钴蓝
        rgba(17, 36, 78, 1.0),  // 中上澎湃深蓝
        rgba(12, 23, 50, 1.0),  // 中下深海蓝
        rgba(9, 19, 38, 1.0),   // 底部 #091326
    ] as CFArray
    if let baseGrad = CGGradient(colorsSpace: colorSpace, colors: baseColors, locations: [0.0, 0.35, 0.72, 1.0]) {
        ctx.drawLinearGradient(
            baseGrad,
            start: CGPoint(x: tileRect.minX + tileRect.width * 0.35, y: tileRect.maxY),
            end: CGPoint(x: tileRect.maxX - tileRect.width * 0.25, y: tileRect.minY),
            options: [.drawsBeforeStartLocation, .drawsAfterEndLocation]
        )
    }

    // 左上方至中部的澎湃 OS 电光蓝青光晕（#1664FF → #00D4FF）
    let hyperBlueCenter = CGPoint(
        x: tileRect.minX + tileRect.width * 0.24,
        y: tileRect.maxY - tileRect.height * 0.22
    )
    let hyperBlueColors = [
        rgba(0, 212, 255, 0.62),  // #00D4FF
        rgba(22, 100, 255, 0.56), // #1664FF
        rgba(27, 77, 255, 0.20),  // #1B4DFF
        rgba(22, 100, 255, 0.0),
    ] as CFArray
    if let blueGlow = CGGradient(colorsSpace: colorSpace, colors: hyperBlueColors, locations: [0.0, 0.38, 0.72, 1.0]) {
        ctx.drawRadialGradient(
            blueGlow,
            startCenter: hyperBlueCenter,
            startRadius: 0,
            endCenter: hyperBlueCenter,
            endRadius: tileRect.width * 0.80,
            options: []
        )
    }

    // 右下方至中部的小米标志性活力橙光晕（#FF6900 → #FF9500）
    let miOrangeCenter = CGPoint(
        x: tileRect.maxX - tileRect.width * 0.17,
        y: tileRect.minY + tileRect.height * 0.22
    )
    let miOrangeColors = [
        rgba(255, 149, 0, 0.90),  // #FF9500
        rgba(255, 105, 0, 0.78),  // #FF6900
        rgba(235, 76, 12, 0.28),
        rgba(255, 105, 0, 0.0),
    ] as CFArray
    if let orangeGlow = CGGradient(colorsSpace: colorSpace, colors: miOrangeColors, locations: [0.0, 0.36, 0.68, 1.0]) {
        ctx.drawRadialGradient(
            orangeGlow,
            startCenter: miOrangeCenter,
            startRadius: 0,
            endCenter: miOrangeCenter,
            endRadius: tileRect.width * 0.78,
            options: []
        )
    }

    // 中心柔光交融点缀（让蓝青与橙色在显示器背后散发自然通透的光感）
    let centerBloom = CGPoint(x: tileRect.midX, y: tileRect.midY + tileRect.height * 0.02)
    let bloomColors = [
        rgba(170, 224, 255, 0.16),
        rgba(255, 175, 110, 0.08),
        rgba(255, 255, 255, 0.0),
    ] as CFArray
    if let bloom = CGGradient(colorsSpace: colorSpace, colors: bloomColors, locations: [0.0, 0.45, 1.0]) {
        ctx.drawRadialGradient(
            bloom,
            startCenter: centerBloom,
            startRadius: 0,
            endCenter: centerBloom,
            endRadius: tileRect.width * 0.56,
            options: []
        )
    }

    // 顶部玻璃高光反光层
    let topSheenColors = [
        rgba(255, 255, 255, 0.20),
        rgba(255, 255, 255, 0.03),
        rgba(255, 255, 255, 0.0),
    ] as CFArray
    if let sheen = CGGradient(colorsSpace: colorSpace, colors: topSheenColors, locations: [0.0, 0.28, 0.52]) {
        ctx.drawLinearGradient(
            sheen,
            start: CGPoint(x: tileRect.midX, y: tileRect.maxY),
            end: CGPoint(x: tileRect.midX, y: tileRect.minY),
            options: []
        )
    }

    // 精致玻璃高光内描边（上亮下柔）
    ctx.saveGState()
    let rimInset = max(0.8, s * 0.0055)
    let rimPath = makeSquirclePath(in: tileRect.insetBy(dx: rimInset, dy: rimInset))
    ctx.addPath(rimPath)
    ctx.setLineWidth(max(1.0, s * 0.011))
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    let rimColors = [
        rgba(255, 255, 255, 0.46),
        rgba(170, 220, 255, 0.20),
        rgba(255, 178, 115, 0.28),
    ] as CFArray
    if let rimGrad = CGGradient(colorsSpace: colorSpace, colors: rimColors, locations: [0.0, 0.55, 1.0]) {
        ctx.drawLinearGradient(
            rimGrad,
            start: CGPoint(x: tileRect.minX, y: tileRect.maxY),
            end: CGPoint(x: tileRect.maxX, y: tileRect.minY),
            options: []
        )
    }
    ctx.restoreGState()

    // 3. 主体视觉：居中悬浮超窄边微光显示器 + 流线型支架底座
    let monitorW = tileRect.width * 0.685
    let monitorH = tileRect.height * 0.45
    let monitorRect = CGRect(
        x: tileRect.midX - monitorW * 0.5,
        y: tileRect.minY + tileRect.height * 0.338,
        width: monitorW,
        height: monitorH
    )
    let bezelStroke = max(1.2, s * 0.0245)
    let monitorRadius = monitorH * 0.155
    let monitorPath = makeRoundedRect(in: monitorRect, radius: monitorRadius)

    // 3a. 流线型金属支架与底座（先画支架，使屏幕自然悬浮其上）
    let neckW = max(1.6, tileRect.width * 0.068)
    let neckTopY = monitorRect.minY + bezelStroke * 0.25
    let baseY = tileRect.minY + tileRect.height * 0.205
    let baseH = max(1.6, tileRect.height * 0.044)
    let baseW = tileRect.width * 0.33

    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.014),
        blur: s * 0.028,
        color: rgba(4, 8, 22, 0.48)
    )
    ctx.beginTransparencyLayer(auxiliaryInfo: nil)

    // 支架立柱（上窄下微宽流线梯形）
    let neckPath = CGMutablePath()
    let neckTopHalf = neckW * 0.44
    let neckBotHalf = neckW * 0.58
    neckPath.move(to: CGPoint(x: tileRect.midX - neckTopHalf, y: neckTopY))
    neckPath.addLine(to: CGPoint(x: tileRect.midX + neckTopHalf, y: neckTopY))
    neckPath.addLine(to: CGPoint(x: tileRect.midX + neckBotHalf, y: baseY + baseH * 0.35))
    neckPath.addLine(to: CGPoint(x: tileRect.midX - neckBotHalf, y: baseY + baseH * 0.35))
    neckPath.closeSubpath()

    ctx.saveGState()
    ctx.addPath(neckPath)
    ctx.clip()
    let neckColors = [
        rgba(195, 212, 236, 0.92),
        rgba(248, 251, 255, 0.98),
        rgba(216, 228, 244, 0.94),
    ] as CFArray
    if let neckGrad = CGGradient(colorsSpace: colorSpace, colors: neckColors, locations: [0.0, 0.48, 1.0]) {
        ctx.drawLinearGradient(
            neckGrad,
            start: CGPoint(x: tileRect.midX - neckBotHalf, y: neckTopY),
            end: CGPoint(x: tileRect.midX + neckBotHalf, y: baseY),
            options: []
        )
    }
    ctx.restoreGState()

    // 底座胶囊
    let baseRect = CGRect(x: tileRect.midX - baseW * 0.5, y: baseY - baseH * 0.5, width: baseW, height: baseH)
    let basePath = makeRoundedRect(in: baseRect, radius: baseH * 0.5)
    ctx.saveGState()
    ctx.addPath(basePath)
    ctx.clip()
    let standBaseColors = [
        rgba(255, 255, 255, 0.98),
        rgba(222, 232, 245, 0.96),
        rgba(182, 198, 222, 0.94),
    ] as CFArray
    if let baseGrad = CGGradient(colorsSpace: colorSpace, colors: standBaseColors, locations: [0.0, 0.55, 1.0]) {
        ctx.drawLinearGradient(
            baseGrad,
            start: CGPoint(x: baseRect.midX, y: baseRect.maxY),
            end: CGPoint(x: baseRect.midX, y: baseRect.minY),
            options: []
        )
    }
    ctx.restoreGState()

    ctx.endTransparencyLayer()
    ctx.restoreGState()

    // 3b. 显示器主体阴影
    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.018),
        blur: s * 0.036,
        color: rgba(3, 8, 24, 0.52)
    )
    ctx.addPath(monitorPath)
    ctx.setFillColor(rgba(11, 18, 34, 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    // 3c. 显示器屏幕内部：深邃黑曜石玻璃 + 小米橙 × 澎湃青蓝流体光带 + 精准亮度控制光轨
    let screenInset = bezelStroke * 0.45
    let screenRect = monitorRect.insetBy(dx: screenInset, dy: screenInset)
    let screenPath = makeRoundedRect(in: screenRect, radius: max(1.0, monitorRadius - screenInset * 0.7))

    ctx.saveGState()
    ctx.addPath(screenPath)
    ctx.clip()

    // 屏幕深色玻璃基底
    let screenBaseColors = [
        rgba(15, 27, 54, 1.0),
        rgba(10, 17, 34, 1.0),
        rgba(8, 13, 26, 1.0),
    ] as CFArray
    if let screenGrad = CGGradient(colorsSpace: colorSpace, colors: screenBaseColors, locations: [0.0, 0.52, 1.0]) {
        ctx.drawLinearGradient(
            screenGrad,
            start: CGPoint(x: screenRect.minX, y: screenRect.maxY),
            end: CGPoint(x: screenRect.maxX, y: screenRect.minY),
            options: []
        )
    }

    // 屏幕内左上澎湃青蓝流体光晕（#1664FF → #00C8FF）
    let scrBlueCenter = CGPoint(x: screenRect.minX + screenRect.width * 0.22, y: screenRect.maxY - screenRect.height * 0.24)
    let scrBlueColors = [
        rgba(0, 212, 255, 0.82),
        rgba(22, 100, 255, 0.56),
        rgba(22, 100, 255, 0.0),
    ] as CFArray
    if let scrBlue = CGGradient(colorsSpace: colorSpace, colors: scrBlueColors, locations: [0.0, 0.46, 1.0]) {
        ctx.drawRadialGradient(
            scrBlue,
            startCenter: scrBlueCenter,
            startRadius: 0,
            endCenter: scrBlueCenter,
            endRadius: screenRect.width * 0.66,
            options: []
        )
    }

    // 屏幕内右下小米活力橙流体光晕（#FF6900 → #FF9E2C）
    let scrOrangeCenter = CGPoint(x: screenRect.maxX - screenRect.width * 0.20, y: screenRect.minY + screenRect.height * 0.26)
    let scrOrangeColors = [
        rgba(255, 158, 44, 0.88),
        rgba(255, 105, 0, 0.66),
        rgba(255, 105, 0, 0.0),
    ] as CFArray
    if let scrOrange = CGGradient(colorsSpace: colorSpace, colors: scrOrangeColors, locations: [0.0, 0.44, 1.0]) {
        ctx.drawRadialGradient(
            scrOrange,
            startCenter: scrOrangeCenter,
            startRadius: 0,
            endCenter: scrOrangeCenter,
            endRadius: screenRect.width * 0.64,
            options: []
        )
    }

    // 屏幕内交织流体光带（S 型柔美丝带：澎湃青蓝过渡到小米橙）
    let ribbonPath = CGMutablePath()
    ribbonPath.move(to: CGPoint(x: screenRect.minX - screenRect.width * 0.08, y: screenRect.minY + screenRect.height * 0.28))
    ribbonPath.addCurve(
        to: CGPoint(x: screenRect.maxX + screenRect.width * 0.08, y: screenRect.maxY - screenRect.height * 0.16),
        control1: CGPoint(x: screenRect.minX + screenRect.width * 0.32, y: screenRect.maxY + screenRect.height * 0.05),
        control2: CGPoint(x: screenRect.minX + screenRect.width * 0.66, y: screenRect.minY + screenRect.height * 0.05)
    )
    ribbonPath.addLine(to: CGPoint(x: screenRect.maxX + screenRect.width * 0.08, y: screenRect.minY + screenRect.height * 0.42))
    ribbonPath.addCurve(
        to: CGPoint(x: screenRect.minX - screenRect.width * 0.08, y: screenRect.minY - screenRect.height * 0.04),
        control1: CGPoint(x: screenRect.minX + screenRect.width * 0.68, y: screenRect.minY - screenRect.height * 0.16),
        control2: CGPoint(x: screenRect.minX + screenRect.width * 0.30, y: screenRect.maxY - screenRect.height * 0.36)
    )
    ribbonPath.closeSubpath()

    ctx.saveGState()
    ctx.addPath(ribbonPath)
    ctx.clip()
    let ribbonColors = [
        rgba(0, 212, 255, 0.42),
        rgba(38, 128, 255, 0.34),
        rgba(255, 118, 24, 0.48),
        rgba(255, 168, 48, 0.44),
    ] as CFArray
    if let ribbonGrad = CGGradient(colorsSpace: colorSpace, colors: ribbonColors, locations: [0.0, 0.36, 0.72, 1.0]) {
        ctx.drawLinearGradient(
            ribbonGrad,
            start: CGPoint(x: screenRect.minX, y: screenRect.maxY),
            end: CGPoint(x: screenRect.maxX, y: screenRect.minY),
            options: []
        )
    }
    ctx.restoreGState()

    // 精准亮度控制光轨符号（居中悬浮光轨 + 蓝橙渐变能量填充 + 纯白高光控制球）
    let trackW = screenRect.width * 0.66
    let trackH = max(2.2, screenRect.height * 0.195)
    let trackRect = CGRect(
        x: screenRect.midX - trackW * 0.5,
        y: screenRect.midY - trackH * 0.5,
        width: trackW,
        height: trackH
    )
    let trackPath = makeRoundedRect(in: trackRect, radius: trackH * 0.5)

    // 轨道磨砂底槽
    ctx.saveGState()
    ctx.addPath(trackPath)
    ctx.setFillColor(rgba(255, 255, 255, 0.20))
    ctx.fillPath()
    ctx.restoreGState()

    // 轨道激活光带（澎湃电光蓝青 → 亮品过渡 → 小米活力橙，避免中段发灰）
    let fillFraction: CGFloat = 0.72
    let fillW = max(trackH, trackW * fillFraction)
    let fillRect = CGRect(x: trackRect.minX, y: trackRect.minY, width: fillW, height: trackH)
    let fillPath = makeRoundedRect(in: fillRect, radius: trackH * 0.5)

    ctx.saveGState()
    ctx.setShadow(
        offset: .zero,
        blur: max(1.5, s * 0.024),
        color: rgba(255, 118, 20, 0.72)
    )
    ctx.addPath(fillPath)
    ctx.setFillColor(rgba(255, 105, 0, 1.0))
    ctx.fillPath()
    ctx.restoreGState()

    ctx.saveGState()
    ctx.addPath(fillPath)
    ctx.clip()
    let barColors = [
        rgba(0, 224, 255, 1.0),   // 澎湃电光青 #00E0FF
        rgba(28, 128, 255, 1.0),  // 澎湃蓝 #1C80FF
        rgba(130, 108, 255, 1.0), // 澄澈紫蓝过渡（防止蓝橙直混发灰）
        rgba(255, 105, 0, 1.0),   // 小米橙 #FF6900
        rgba(255, 168, 38, 1.0),  // 暖橙高光 #FFA826
    ] as CFArray
    if let barGrad = CGGradient(colorsSpace: colorSpace, colors: barColors, locations: [0.0, 0.30, 0.54, 0.80, 1.0]) {
        ctx.drawLinearGradient(
            barGrad,
            start: CGPoint(x: fillRect.minX, y: fillRect.midY),
            end: CGPoint(x: fillRect.maxX, y: fillRect.midY),
            options: []
        )
    }
    ctx.restoreGState()

    // 轨道外微光描边
    ctx.saveGState()
    ctx.addPath(trackPath)
    ctx.setStrokeColor(rgba(255, 255, 255, 0.34))
    ctx.setLineWidth(max(0.6, s * 0.0045))
    ctx.strokePath()
    ctx.restoreGState()

    // 纯白高光控制球（居中位于能量条右端）
    let knobD = trackH * 1.44
    let knobCenter = CGPoint(x: fillRect.maxX - trackH * 0.45, y: trackRect.midY)
    let knobRect = CGRect(x: knobCenter.x - knobD * 0.5, y: knobCenter.y - knobD * 0.5, width: knobD, height: knobD)
    ctx.saveGState()
    ctx.setShadow(
        offset: CGSize(width: 0, height: -s * 0.005),
        blur: max(1.2, s * 0.018),
        color: rgba(15, 25, 55, 0.45)
    )
    ctx.setFillColor(rgba(255, 255, 255, 1.0))
    ctx.fillEllipse(in: knobRect)
    ctx.restoreGState()

    // 控制球内微橙呼吸点（高尺寸可见细节）
    if pixelSize >= 64 {
        let dotD = knobD * 0.34
        let dotRect = CGRect(x: knobCenter.x - dotD * 0.5, y: knobCenter.y - dotD * 0.5, width: dotD, height: dotD)
        ctx.setFillColor(rgba(255, 105, 0, 0.92))
        ctx.fillEllipse(in: dotRect)
    }

    // 屏幕顶部微弱玻璃斜向反光
    let glassPath = CGMutablePath()
    glassPath.move(to: CGPoint(x: screenRect.minX, y: screenRect.maxY))
    glassPath.addLine(to: CGPoint(x: screenRect.minX + screenRect.width * 0.58, y: screenRect.maxY))
    glassPath.addLine(to: CGPoint(x: screenRect.minX + screenRect.width * 0.24, y: screenRect.minY))
    glassPath.addLine(to: CGPoint(x: screenRect.minX, y: screenRect.minY))
    glassPath.closeSubpath()
    ctx.saveGState()
    ctx.addPath(glassPath)
    ctx.clip()
    let glassColors = [
        rgba(255, 255, 255, 0.14),
        rgba(255, 255, 255, 0.0),
    ] as CFArray
    if let glassGrad = CGGradient(colorsSpace: colorSpace, colors: glassColors, locations: [0.0, 1.0]) {
        ctx.drawLinearGradient(
            glassGrad,
            start: CGPoint(x: screenRect.minX, y: screenRect.maxY),
            end: CGPoint(x: screenRect.minX + screenRect.width * 0.42, y: screenRect.minY + screenRect.height * 0.18),
            options: []
        )
    }
    ctx.restoreGState()

    ctx.restoreGState() // 结束屏幕内容裁剪

    // 3d. 超窄金属银白/亮白高光边框
    ctx.saveGState()
    ctx.addPath(monitorPath)
    ctx.setLineWidth(bezelStroke)
    ctx.replacePathWithStrokedPath()
    ctx.clip()
    let bezelColors = [
        rgba(255, 255, 255, 1.0),
        rgba(234, 242, 255, 0.98),
        rgba(214, 224, 242, 0.96),
        rgba(255, 232, 212, 0.96),
    ] as CFArray
    if let bezelGrad = CGGradient(colorsSpace: colorSpace, colors: bezelColors, locations: [0.0, 0.45, 0.78, 1.0]) {
        ctx.drawLinearGradient(
            bezelGrad,
            start: CGPoint(x: monitorRect.minX, y: monitorRect.maxY),
            end: CGPoint(x: monitorRect.maxX, y: monitorRect.minY),
            options: []
        )
    }
    ctx.restoreGState()

    ctx.restoreGState() // 结束 Squircle 裁剪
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
