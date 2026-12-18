import CoreGraphics
import Darwin
import Foundation

// MARK: - Tier 0: 内屏 / Apple Studio Display / Pro Display XDR 原生 DisplayServices 弱绑定驱动

/// `DisplayServices.framework` 亮度读写传输抽象（支持单测注入桩，零私库链接）。
protocol BuiltinDisplayServicesTransport: AnyObject {
    var isAvailable: Bool { get }
    func getBrightness(displayId: CGDirectDisplayID, outBrightness: UnsafeMutablePointer<Float>) -> Int32
    func setBrightness(displayId: CGDirectDisplayID, brightness: Float) -> Int32
}

/// 闭包注入式传输实现（用于单测或模拟符号缺失 / 错误码回退）。
final class ClosureDisplayServicesTransport: BuiltinDisplayServicesTransport {
    private let availabilityProvider: () -> Bool
    private let getter: ((CGDirectDisplayID, UnsafeMutablePointer<Float>) -> Int32)?
    private let setter: ((CGDirectDisplayID, Float) -> Int32)?

    init(
        isAvailable: Bool = true,
        getter: ((CGDirectDisplayID, UnsafeMutablePointer<Float>) -> Int32)? = nil,
        setter: ((CGDirectDisplayID, Float) -> Int32)? = nil
    ) {
        self.availabilityProvider = { isAvailable && getter != nil && setter != nil }
        self.getter = getter
        self.setter = setter
    }

    var isAvailable: Bool {
        availabilityProvider()
    }

    func getBrightness(displayId: CGDirectDisplayID, outBrightness: UnsafeMutablePointer<Float>) -> Int32 {
        guard let getter else { return -1 }
        return getter(displayId, outBrightness)
    }

    func setBrightness(displayId: CGDirectDisplayID, brightness: Float) -> Int32 {
        guard let setter else { return -1 }
        return setter(displayId, brightness)
    }
}

/// 运行时 `dlopen` + `dlsym` 弱绑定 `DisplayServices.framework`（严禁静态/动态链接私有库）。
final class DynamicDisplayServicesTransport: BuiltinDisplayServicesTransport {
    static let shared = DynamicDisplayServicesTransport()
    static let frameworkPath = "/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices"

    private typealias GetBrightnessFn = @convention(c) (CGDirectDisplayID, UnsafeMutablePointer<Float>) -> Int32
    private typealias SetBrightnessFn = @convention(c) (CGDirectDisplayID, Float) -> Int32

    private let handle: UnsafeMutableRawPointer?
    private let getBrightnessFn: GetBrightnessFn?
    private let setBrightnessFn: SetBrightnessFn?

    init(frameworkPath: String = DynamicDisplayServicesTransport.frameworkPath) {
        let opened = dlopen(frameworkPath, RTLD_LAZY)
        self.handle = opened

        if let opened, let getSym = dlsym(opened, "DisplayServicesGetBrightness") {
            self.getBrightnessFn = unsafeBitCast(getSym, to: GetBrightnessFn.self)
        } else {
            self.getBrightnessFn = nil
        }

        if let opened, let setSym = dlsym(opened, "DisplayServicesSetBrightness") {
            self.setBrightnessFn = unsafeBitCast(setSym, to: SetBrightnessFn.self)
        } else {
            self.setBrightnessFn = nil
        }
    }

    deinit {
        if let handle {
            dlclose(handle)
        }
    }

    var isAvailable: Bool {
        getBrightnessFn != nil && setBrightnessFn != nil
    }

    func getBrightness(displayId: CGDirectDisplayID, outBrightness: UnsafeMutablePointer<Float>) -> Int32 {
        guard let getBrightnessFn else { return -1 }
        return getBrightnessFn(displayId, outBrightness)
    }

    func setBrightness(displayId: CGDirectDisplayID, brightness: Float) -> Int32 {
        guard let setBrightnessFn else { return -1 }
        return setBrightnessFn(displayId, brightness)
    }
}

/// Tier 0 原生亮度控制器：
/// - 覆盖 MacBook 内置屏及 Apple Studio Display / Pro Display XDR 等 Apple 原生控光外接屏；
/// - 完全基于 `dlopen` / `dlsym` 动态弱绑定，符号缺失或调用返回非 0 时优雅回退、零崩溃；
/// - 暴露 `shouldAvoidDoubleBrightnessStep(for:)` 辅助标记，防止内屏/Apple 原生屏媒体键与 macOS 原生调光产生双重步进。
final class BuiltinDisplayServicesDriver {
    static let shared = BuiltinDisplayServicesDriver()

    /// Apple Inc. EDID PNP 厂商编号（`"APP"` -> `0x0610`）
    static let appleVendorId: UInt32 = 0x0610

    private let transport: BuiltinDisplayServicesTransport

    init(transport: BuiltinDisplayServicesTransport = DynamicDisplayServicesTransport.shared) {
        self.transport = transport
    }

    /// 动态符号是否全部绑定成功
    var isAvailable: Bool {
        transport.isAvailable
    }

    /// 读取目标屏幕当前原生亮度（归一化 `0.0...1.0`）；符号缺失、无效屏幕或返回非 0 时返回 `nil`。
    func readBrightness(for displayId: CGDirectDisplayID) -> Float? {
        guard displayId != 0, transport.isAvailable else { return nil }
        var rawValue: Float = 0
        let status = transport.getBrightness(displayId: displayId, outBrightness: &rawValue)
        guard status == 0, rawValue.isFinite else { return nil }
        return min(max(rawValue, 0.0), 1.0)
    }

    /// 读取目标屏幕当前原生亮度百分比（`0...100`）；不可用时返回 `nil`。
    func readBrightnessPercent(for displayId: CGDirectDisplayID) -> Int? {
        guard let normalized = readBrightness(for: displayId) else { return nil }
        return min(max(Int((normalized * 100.0).rounded()), 0), 100)
    }

    /// 写入目标屏幕原生亮度（归一化 `0.0...1.0`）；符号缺失或返回非 0 时优雅返回 `false`。
    @discardableResult
    func writeBrightness(_ brightness: Float, for displayId: CGDirectDisplayID) -> Bool {
        guard displayId != 0, transport.isAvailable, brightness.isFinite else { return false }
        let clamped = min(max(brightness, 0.0), 1.0)
        return transport.setBrightness(displayId: displayId, brightness: clamped) == 0
    }

    /// 写入目标屏幕原生亮度百分比（`0...100`）；符号缺失或返回非 0 时优雅返回 `false`。
    @discardableResult
    func writeBrightnessPercent(_ percent: Int, for displayId: CGDirectDisplayID) -> Bool {
        let clamped = min(max(percent, 0), 100)
        return writeBrightness(Float(clamped) / 100.0, for: displayId)
    }

    /// 无副作用探测目标屏幕是否支持 DisplayServices 原生亮度读取（不写入任何亮度值）。
    func probeBrightnessControl(for displayId: CGDirectDisplayID) -> Int? {
        readBrightnessPercent(for: displayId)
    }

    // MARK: - 内屏 / Apple 原生控光屏识别与防双重步进策略

    /// 判定给定 `CGDirectDisplayID` 是否为 MacBook 内置屏或 Apple Studio Display / XDR 等 Apple 原生控光显示器。
    static func isBuiltinOrAppleNativeBrightnessDisplay(_ displayId: CGDirectDisplayID) -> Bool {
        guard displayId != 0 else { return false }
        if DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(displayId)) {
            return true
        }
        return (CGDisplayVendorNumber(displayId) & 0xFFFF) == appleVendorId
    }

    /// 纯数据模型判定（便于单测与跨层路由消费）：是否为内置屏或 Apple 原生控光物理外接屏。
    static func isBuiltinOrAppleNativeBrightnessDisplay(_ display: SystemDisplayInfo) -> Bool {
        if display.isBuiltin {
            return true
        }
        return display.isPhysicalExternal && (display.vendorId & 0xFFFF) == appleVendorId
    }

    /// 是否应放行系统亮度媒体键以防止与 macOS 原生调光叠加产生双重步进：
    /// 内置屏与 Apple Studio Display / XDR 均由 macOS 原生响应亮度按键，MiDisplay 媒体键拦截层必须放行（仅在面板滑块中主动调用 Tier 0）。
    static func shouldAvoidDoubleBrightnessStep(for display: SystemDisplayInfo) -> Bool {
        isBuiltinOrAppleNativeBrightnessDisplay(display)
    }

    static func shouldAvoidDoubleBrightnessStep(for displayId: CGDirectDisplayID) -> Bool {
        isBuiltinOrAppleNativeBrightnessDisplay(displayId)
    }
}
