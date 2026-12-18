import CoreGraphics
import Foundation
#if canImport(AppKit)
import AppKit
#endif

// MARK: - 软件 Gamma 调光表（纯数值模型 + 硬件抽象，可 100% 确定性单元测试）

/// Tier 3 软件 Gamma 调光应用结果：用于判断是否应自动降级至 Tier 4 点击穿透黑色 Alpha 遮罩。
enum SoftwareGammaApplyResult: Equatable, Sendable {
    /// SDR 且 `CGSetDisplayTransferByTable` 写入成功
    case applied
    /// 目标为内置屏或无效 displayId（拒绝触碰）
    case rejectedBuiltin
    /// 检测到 EDR / HDR 活跃（`maximumExtendedDynamicRangeColorComponentValue > 1.0`），阻止 Gamma 破坏 HDR 色调并触发降级至 Tier 4
    case blockedByEdrOrHdr(edrHeadroom: Double)
    /// 捕获原厂基线 Gamma LUT 失败，应触发降级至 Tier 4
    case captureFailed
    /// `CGSetDisplayTransferByTable` 写入失败，应触发降级至 Tier 4
    case writeFailed

    var succeeded: Bool {
        if case .applied = self { return true }
        return false
    }

    var shouldFallbackToAlphaOverlay: Bool {
        switch self {
        case .blockedByEdrOrHdr, .captureFailed, .writeFailed:
            return true
        case .applied, .rejectedBuiltin:
            return false
        }
    }
}

struct SoftwareGammaTable: Equatable, Sendable {
    let red: [Float]
    let green: [Float]
    let blue: [Float]

    var sampleCount: UInt32 {
        UInt32(min(red.count, min(green.count, blue.count)))
    }

    var isValid: Bool {
        sampleCount > 0 && red.count == green.count && green.count == blue.count
    }

    /// 按目标亮度（`0...100`）缩放原始未修改 RGB Gamma 传输表：
    /// - `0`：纯黑全 0（支持长按 3 秒软熄屏）；
    /// - `100`：无损返回原始基线 LUT（1.0 倍率）；
    /// - `1...99`：从 `minGain`（默认 0.10，保证 1% 仍清晰可读而非全黑）平滑线性递增至 `1.0`。
    func scaled(brightness: Int, minGain: Float = 0.10) -> SoftwareGammaTable {
        let clamped = min(max(brightness, 0), 100)
        if clamped == 100 {
            return self
        }
        let gain: Float
        if clamped == 0 {
            gain = 0.0
        } else {
            let floor = min(max(minGain, 0.01), 0.5)
            let ratio = Float(clamped - 1) / 99.0
            gain = floor + (1.0 - floor) * ratio
        }
        return SoftwareGammaTable(
            red: red.map { min(max($0 * gain, 0.0), 1.0) },
            green: green.map { min(max($0 * gain, 0.0), 1.0) },
            blue: blue.map { min(max($0 * gain, 0.0), 1.0) }
        )
    }

    /// 生成线性恒等表（主要用于单测与容错）
    static func identity(count: Int = 256) -> SoftwareGammaTable {
        let n = max(2, count)
        let ramp = (0..<n).map { Float($0) / Float(n - 1) }
        return SoftwareGammaTable(red: ramp, green: ramp, blue: ramp)
    }
}

/// CoreGraphics Gamma 硬件访问抽象（测试时可注入内存桩，零真机副作用）
protocol SoftwareGammaHardware: AnyObject {
    func isBuiltin(displayId: CGDirectDisplayID) -> Bool
    func maximumEdrComponentValue(for displayId: CGDirectDisplayID) -> Double
    func captureTable(for displayId: CGDirectDisplayID) -> SoftwareGammaTable?
    @discardableResult
    func applyTable(_ table: SoftwareGammaTable, to displayId: CGDirectDisplayID) -> Bool
    func restoreColorSyncSettings()
}

extension SoftwareGammaHardware {
    func maximumEdrComponentValue(for displayId: CGDirectDisplayID) -> Double {
        1.0
    }
}

final class CoreGraphicsSoftwareGammaHardware: SoftwareGammaHardware {
    static let shared = CoreGraphicsSoftwareGammaHardware()

    func isBuiltin(displayId: CGDirectDisplayID) -> Bool {
        displayId == 0 || DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(displayId))
    }

    func maximumEdrComponentValue(for displayId: CGDirectDisplayID) -> Double {
        #if canImport(AppKit)
        guard Thread.isMainThread else { return 1.0 }
        let matched = NSScreen.screens.first { screen in
            guard let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber else {
                return false
            }
            return CGDirectDisplayID(num.uint32Value) == displayId
        }
        guard let matched else { return 1.0 }
        let current = Double(matched.maximumExtendedDynamicRangeColorComponentValue)
        let potential = Double(matched.maximumPotentialExtendedDynamicRangeColorComponentValue)
        let best = max(current.isFinite ? current : 1.0, potential.isFinite ? potential : 1.0)
        return max(1.0, best)
        #else
        return 1.0
        #endif
    }

    func captureTable(for displayId: CGDirectDisplayID) -> SoftwareGammaTable? {
        let rawCapacity = CGDisplayGammaTableCapacity(displayId)
        let capacity = rawCapacity > 0 ? rawCapacity : 256
        var red = [CGGammaValue](repeating: 0, count: Int(capacity))
        var green = [CGGammaValue](repeating: 0, count: Int(capacity))
        var blue = [CGGammaValue](repeating: 0, count: Int(capacity))
        var sampleCount: UInt32 = 0

        let status = red.withUnsafeMutableBufferPointer { rPtr in
            green.withUnsafeMutableBufferPointer { gPtr in
                blue.withUnsafeMutableBufferPointer { bPtr in
                    CGGetDisplayTransferByTable(
                        displayId,
                        capacity,
                        rPtr.baseAddress,
                        gPtr.baseAddress,
                        bPtr.baseAddress,
                        &sampleCount
                    )
                }
            }
        }
        guard status == .success, sampleCount > 0 else { return nil }
        let count = Int(sampleCount)
        return SoftwareGammaTable(
            red: Array(red.prefix(count)),
            green: Array(green.prefix(count)),
            blue: Array(blue.prefix(count))
        )
    }

    @discardableResult
    func applyTable(_ table: SoftwareGammaTable, to displayId: CGDirectDisplayID) -> Bool {
        guard table.isValid else { return false }
        let status = table.red.withUnsafeBufferPointer { rPtr in
            table.green.withUnsafeBufferPointer { gPtr in
                table.blue.withUnsafeBufferPointer { bPtr in
                    CGSetDisplayTransferByTable(
                        displayId,
                        table.sampleCount,
                        rPtr.baseAddress,
                        gPtr.baseAddress,
                        bPtr.baseAddress
                    )
                }
            }
        }
        return status == .success
    }

    func restoreColorSyncSettings() {
        CGDisplayRestoreColorSyncSettings()
    }
}

/// 软件 Gamma 调光器（Tier 3：适用于 M1 HDMI / DisplayLink / HDR 锁背光或无 DDC 支持的外接屏）：
/// - 每块外接屏首次调光或软熄屏前仅采集一次**原始未修改**基线 LUT，后续任意次亮度调节均基于原始基线缩放，杜绝精度劣化；
/// - 绝不触碰内置屏；
/// - 支持与 `BrightnessScreenOffStateMachine` 软熄屏（brightness == 0）协同，退出或 `restoreAll()` 时 100% 还原原 LUT。
final class SoftwareGammaDimmer {
    static let shared = SoftwareGammaDimmer()

    private let hardware: SoftwareGammaHardware
    private let lock = NSLock()
    private var baselineTables: [CGDirectDisplayID: SoftwareGammaTable] = [:]
    private var currentBrightnessByDisplay: [CGDirectDisplayID: Int] = [:]

    init(hardware: SoftwareGammaHardware = CoreGraphicsSoftwareGammaHardware.shared) {
        self.hardware = hardware
    }

    func currentBrightness(for displayId: CGDirectDisplayID) -> Int? {
        lock.lock()
        defer { lock.unlock() }
        return currentBrightnessByDisplay[displayId]
    }

    var hasModifiedDisplays: Bool {
        lock.lock()
        defer { lock.unlock() }
        return !baselineTables.isEmpty
    }

    /// 对指定非内置外接屏应用软件 Gamma 亮度（`0...100`，`0` 为纯黑软熄屏，`100` 为原始基线）
    /// 仅在 SDR（`edrHeadroom <= 1.0`）且 `CGSetDisplayTransferByTable` 写入成功时返回 `true`。
    @discardableResult
    func setBrightness(_ brightness: Int, for displayId: CGDirectDisplayID) -> Bool {
        setBrightnessWithResult(brightness, for: displayId).succeeded
    }

    /// 带详细守卫结果的 Tier 3 软件 Gamma 调光：
    /// - 检测到 EDR/HDR（`> 1.0`）时立即还原已有 Gamma 修改并返回 `.blockedByEdrOrHdr`，供上层降级至 Tier 4；
    /// - 捕获或 `CGSetDisplayTransferByTable` 写入失败时返回 `.captureFailed` / `.writeFailed`，供上层降级至 Tier 4。
    func setBrightnessWithResult(
        _ brightness: Int,
        for displayId: CGDirectDisplayID,
        edrHeadroom: Double? = nil
    ) -> SoftwareGammaApplyResult {
        guard displayId != 0, !hardware.isBuiltin(displayId: displayId) else {
            return .rejectedBuiltin
        }

        let effectiveEdr = edrHeadroom ?? hardware.maximumEdrComponentValue(for: displayId)
        if effectiveEdr.isFinite && effectiveEdr > AlphaDimmingPolicy.edrActiveThreshold {
            // 若该屏在进入 HDR 前曾被 Gamma 压暗，立即恢复原厂 LUT 避免色彩异常
            _ = restore(displayId: displayId)
            return .blockedByEdrOrHdr(edrHeadroom: effectiveEdr)
        }

        let clamped = min(max(brightness, 0), 100)

        lock.lock()
        var baseline = baselineTables[displayId]
        lock.unlock()

        if baseline == nil {
            guard let captured = hardware.captureTable(for: displayId), captured.isValid else {
                return .captureFailed
            }
            lock.lock()
            if let existing = baselineTables[displayId] {
                baseline = existing
            } else {
                baselineTables[displayId] = captured
                baseline = captured
            }
            lock.unlock()
        }

        guard let baseline else { return .captureFailed }
        let scaledTable = baseline.scaled(brightness: clamped)
        let ok = hardware.applyTable(scaledTable, to: displayId)
        if ok {
            lock.lock()
            currentBrightnessByDisplay[displayId] = clamped
            lock.unlock()
            return .applied
        }
        return .writeFailed
    }

    /// 预检指定屏幕当前是否满足 Tier 3 SDR 软件 Gamma 启用条件（非内置、非 HDR/EDR、可捕获有效基线 LUT）
    func canUseSoftwareGamma(for displayId: CGDirectDisplayID, edrHeadroom: Double? = nil) -> Bool {
        guard displayId != 0, !hardware.isBuiltin(displayId: displayId) else {
            return false
        }
        let effectiveEdr = edrHeadroom ?? hardware.maximumEdrComponentValue(for: displayId)
        if effectiveEdr.isFinite && effectiveEdr > AlphaDimmingPolicy.edrActiveThreshold {
            return false
        }
        lock.lock()
        let hasBaseline = baselineTables[displayId] != nil
        lock.unlock()
        if hasBaseline { return true }
        return hardware.captureTable(for: displayId)?.isValid == true
    }

    /// 恢复单台显示器的原始未修改 Gamma 表并释放缓存
    @discardableResult
    func restore(displayId: CGDirectDisplayID) -> Bool {
        guard displayId != 0 else { return false }
        lock.lock()
        let saved = baselineTables.removeValue(forKey: displayId)
        currentBrightnessByDisplay.removeValue(forKey: displayId)
        lock.unlock()

        guard let saved else { return true }
        return hardware.applyTable(saved, to: displayId)
    }

    /// 恢复所有受软件调光影响的显示器到原始基线 LUT（应用退出、断开连接或重置时调用）
    func restoreAll() {
        lock.lock()
        let snapshot = baselineTables
        baselineTables.removeAll()
        currentBrightnessByDisplay.removeAll()
        lock.unlock()

        guard !snapshot.isEmpty else { return }
        var anyFailed = false
        for (displayId, table) in snapshot {
            if !hardware.applyTable(table, to: displayId) {
                anyFailed = true
            }
        }
        if anyFailed {
            hardware.restoreColorSyncSettings()
        }
    }
}
