import CoreGraphics
import Foundation
#if canImport(AppKit)
import AppKit
#endif

// MARK: - Tier 4: 点击穿透黑色 Alpha 遮罩调光策略（纯逻辑，零 AppKit 窗口依赖，100% 可单测）

enum AlphaDimmingTriggerReason: String, Codable, Equatable, Hashable, Sendable {
    /// 显示器当前处于 EDR / HDR 模式（`maximumExtendedDynamicRangeColorComponentValue > 1.0`）
    case edrOrHdrActive
    /// 软件 Gamma LUT 捕获或 `CGSetDisplayTransferByTable` 写入失败
    case gammaWriteFailed
    /// DisplayLink 或虚拟驱动屏
    case virtualOrDisplayLink
    /// 用户主动开启一键降级软件遮罩模式
    case userForced

    var summaryText: String {
        switch self {
        case .edrOrHdrActive:
            return "HDR / EDR 模式"
        case .gammaWriteFailed:
            return "Gamma 写入不可用"
        case .virtualOrDisplayLink:
            return "虚拟 / DisplayLink 显示器"
        case .userForced:
            return "手动切换软件遮罩"
        }
    }
}

struct AlphaDimmingPolicy: Equatable, Sendable {
    /// 常规滑块 / 快捷键调光的严格 Alpha 上限（`<= 0.88`），绝不让用户误拖至完全黑屏
    static let maxSliderAlpha: Double = 0.88
    /// 长按 3 秒软熄屏专用全黑 Alpha（`1.0`）
    static let softOffAlpha: Double = 1.0
    /// EDR / HDR 激活判定阈值（`maximumExtendedDynamicRangeColorComponentValue > 1.0`）
    static let edrActiveThreshold: Double = 1.0

    /// 收集应启用 Tier 4 点击穿透黑色 Alpha 遮罩的全部触发原因（空数组表示无需降级至 Tier 4）。
    static func triggerReasons(
        maximumExtendedDynamicRangeColorComponentValue: Double = 1.0,
        gammaWriteFailed: Bool = false,
        isVirtualOrDisplayLink: Bool = false,
        userForced: Bool = false
    ) -> [AlphaDimmingTriggerReason] {
        var reasons: [AlphaDimmingTriggerReason] = []
        if maximumExtendedDynamicRangeColorComponentValue.isFinite,
           maximumExtendedDynamicRangeColorComponentValue > edrActiveThreshold {
            reasons.append(.edrOrHdrActive)
        }
        if gammaWriteFailed {
            reasons.append(.gammaWriteFailed)
        }
        if isVirtualOrDisplayLink {
            reasons.append(.virtualOrDisplayLink)
        }
        if userForced {
            reasons.append(.userForced)
        }
        return reasons
    }

    /// 判定是否应启用 Tier 4 遮罩调光：EDR/HDR > 1.0、Gamma 写入失败、DisplayLink/虚拟驱动屏或用户手动指定。
    static func shouldUseAlphaOverlay(
        maximumExtendedDynamicRangeColorComponentValue: Double = 1.0,
        gammaWriteFailed: Bool = false,
        isVirtualOrDisplayLink: Bool = false,
        userForced: Bool = false
    ) -> Bool {
        !triggerReasons(
            maximumExtendedDynamicRangeColorComponentValue: maximumExtendedDynamicRangeColorComponentValue,
            gammaWriteFailed: gammaWriteFailed,
            isVirtualOrDisplayLink: isVirtualOrDisplayLink,
            userForced: userForced
        ).isEmpty
    }

    /// 判断 `SystemDisplayInfo` 是否为虚拟屏或 DisplayLink 外接适配器屏。
    static func isVirtualOrDisplayLink(_ display: SystemDisplayInfo) -> Bool {
        if display.isVirtual {
            return true
        }
        let lowerName = display.name.lowercased()
        return lowerName.contains("displaylink") || lowerName.contains("virtual")
    }

    /// 常规滑块调光映射：`alpha = clamp(1.0 - brightness, 0.0, 0.88)`（严格上限 `<= 0.88`）。
    static func sliderAlpha(forNormalizedBrightness brightness: Double) -> Double {
        guard brightness.isFinite else { return 0.0 }
        let clampedBrightness = min(max(brightness, 0.0), 1.0)
        let rawAlpha = 1.0 - clampedBrightness
        return min(max(rawAlpha, 0.0), maxSliderAlpha)
    }

    /// 百分比亮度（`0...100`）映射到常规滑块遮罩 Alpha（严格上限 `<= 0.88`）。
    static func sliderAlpha(forPercent percent: Int) -> Double {
        let clampedPercent = min(max(percent, 0), 100)
        return sliderAlpha(forNormalizedBrightness: Double(clampedPercent) / 100.0)
    }

    /// 统一计算目标遮罩 Alpha：长按 3 秒软熄屏返回 `softOffAlpha (1.0)`，常规调光严格不超过 `maxSliderAlpha (0.88)`。
    static func alpha(forPercent percent: Int, isSoftScreenOff: Bool) -> Double {
        if isSoftScreenOff {
            return softOffAlpha
        }
        return sliderAlpha(forPercent: percent)
    }
}

// MARK: - AppKit 全屏无边框点击穿透黑色遮罩管理器

#if canImport(AppKit)
@MainActor
final class AlphaDimmingOverlayManager {
    static let shared = AlphaDimmingOverlayManager()

    private var overlayWindows: [CGDirectDisplayID: NSWindow] = [:]
    private var currentBrightnessByDisplay: [CGDirectDisplayID: Int] = [:]
    private var currentAlphaByDisplay: [CGDirectDisplayID: Double] = [:]

    private init() {}

    /// 查询指定 `CGDirectDisplayID` 当前及潜在的 EDR/HDR 系数（未命中屏幕返回 `1.0`）。
    static func maximumEdrComponentValue(for displayId: CGDirectDisplayID) -> Double {
        guard let screen = screen(for: displayId) else { return 1.0 }
        let current = Double(screen.maximumExtendedDynamicRangeColorComponentValue)
        let potential = Double(screen.maximumPotentialExtendedDynamicRangeColorComponentValue)
        let best = max(current.isFinite ? current : 1.0, potential.isFinite ? potential : 1.0)
        return max(1.0, best)
    }

    static func screen(for displayId: CGDirectDisplayID) -> NSScreen? {
        NSScreen.screens.first { screen in
            guard let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
                return false
            }
            return CGDirectDisplayID(num.uint32Value) == displayId
        }
    }

    var hasActiveOverlays: Bool {
        !overlayWindows.isEmpty
    }

    func currentBrightness(for displayId: CGDirectDisplayID) -> Int? {
        currentBrightnessByDisplay[displayId]
    }

    func currentAlpha(for displayId: CGDirectDisplayID) -> Double {
        currentAlphaByDisplay[displayId] ?? 0.0
    }

    /// 应用目标亮度（`0...100`）到指定屏幕的点击穿透黑色遮罩窗口。
    /// - Parameter isSoftScreenOff: 为 `true` 时应用全黑 `1.0` Alpha（长按 3 秒软熄屏）；否则严格限制在 `0.0...0.88`。
    @discardableResult
    func setBrightness(
        _ percent: Int,
        for displayId: CGDirectDisplayID,
        isSoftScreenOff: Bool = false
    ) -> Bool {
        guard displayId != 0 else { return false }
        let clamped = min(max(percent, 0), 100)
        let alpha = AlphaDimmingPolicy.alpha(forPercent: clamped, isSoftScreenOff: isSoftScreenOff)

        if alpha <= 0.0001 {
            closeOverlayWindow(for: displayId)
            currentBrightnessByDisplay[displayId] = 100
            currentAlphaByDisplay[displayId] = 0.0
            return true
        }

        guard let screen = Self.screen(for: displayId) else {
            return false
        }

        let window = ensureOverlayWindow(for: displayId, frame: screen.frame)
        if window.frame != screen.frame {
            window.setFrame(screen.frame, display: false)
        }
        window.alphaValue = CGFloat(alpha)
        window.orderFrontRegardless()

        currentBrightnessByDisplay[displayId] = isSoftScreenOff ? 0 : clamped
        currentAlphaByDisplay[displayId] = alpha
        return true
    }

    /// 长按 3 秒软熄屏：全屏纯黑点击穿透遮罩（`alpha = 1.0`）。
    @discardableResult
    func setSoftScreenOff(for displayId: CGDirectDisplayID) -> Bool {
        setBrightness(0, for: displayId, isSoftScreenOff: true)
    }

    /// 同步所有已激活遮罩窗口的屏幕几何位置（显示器分辨率或排列变更后调用）。
    func syncOverlayFrames() {
        var staleIds: [CGDirectDisplayID] = []
        for (displayId, window) in overlayWindows {
            if let screen = Self.screen(for: displayId) {
                if window.frame != screen.frame {
                    window.setFrame(screen.frame, display: false)
                }
            } else {
                staleIds.append(displayId)
            }
        }
        for displayId in staleIds {
            restore(displayId: displayId)
        }
    }

    /// 恢复单块屏幕并彻底销毁其遮罩窗口（零窗口泄漏）。
    func restore(displayId: CGDirectDisplayID) {
        closeOverlayWindow(for: displayId)
        currentBrightnessByDisplay.removeValue(forKey: displayId)
        currentAlphaByDisplay.removeValue(forKey: displayId)
    }

    /// 恢复全部屏幕并销毁所有遮罩窗口（应用退出或重置时调用）。
    func restoreAll() {
        let windows = Array(overlayWindows.values)
        overlayWindows.removeAll()
        currentBrightnessByDisplay.removeAll()
        currentAlphaByDisplay.removeAll()
        for window in windows {
            window.orderOut(nil)
            window.close()
        }
    }

    private func ensureOverlayWindow(for displayId: CGDirectDisplayID, frame: NSRect) -> NSWindow {
        if let existing = overlayWindows[displayId] {
            return existing
        }
        let window = NSWindow(
            contentRect: frame,
            styleMask: [.borderless],
            backing: .buffered,
            defer: false
        )
        window.backgroundColor = .black
        window.isOpaque = false
        window.hasShadow = false
        window.ignoresMouseEvents = true
        window.level = .screenSaver
        window.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .stationary, .ignoresCycle]
        window.isReleasedWhenClosed = false
        window.animationBehavior = .none
        window.alphaValue = 0.0
        overlayWindows[displayId] = window
        return window
    }

    private func closeOverlayWindow(for displayId: CGDirectDisplayID) {
        if let window = overlayWindows.removeValue(forKey: displayId) {
            window.orderOut(nil)
            window.close()
        }
    }
}
#endif
