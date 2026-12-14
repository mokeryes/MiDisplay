import CoreGraphics
import Foundation

// MARK: - 软件 Gamma 调光表（纯数值模型 + 硬件抽象，可 100% 确定性单元测试）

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
    func captureTable(for displayId: CGDirectDisplayID) -> SoftwareGammaTable?
    @discardableResult
    func applyTable(_ table: SoftwareGammaTable, to displayId: CGDirectDisplayID) -> Bool
    func restoreColorSyncSettings()
}

final class CoreGraphicsSoftwareGammaHardware: SoftwareGammaHardware {
    static let shared = CoreGraphicsSoftwareGammaHardware()

    func isBuiltin(displayId: CGDirectDisplayID) -> Bool {
        displayId == 0 || DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(displayId))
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
    @discardableResult
    func setBrightness(_ brightness: Int, for displayId: CGDirectDisplayID) -> Bool {
        guard displayId != 0, !hardware.isBuiltin(displayId: displayId) else {
            return false
        }
        let clamped = min(max(brightness, 0), 100)

        lock.lock()
        var baseline = baselineTables[displayId]
        lock.unlock()

        if baseline == nil {
            guard let captured = hardware.captureTable(for: displayId), captured.isValid else {
                return false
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

        guard let baseline else { return false }
        let scaledTable = baseline.scaled(brightness: clamped)
        let ok = hardware.applyTable(scaledTable, to: displayId)
        if ok {
            lock.lock()
            currentBrightnessByDisplay[displayId] = clamped
            lock.unlock()
        }
        return ok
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
