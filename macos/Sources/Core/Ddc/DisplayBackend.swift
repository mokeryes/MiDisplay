import CoreGraphics
import Foundation

// MARK: - 3 级外接屏控制后端分类与持久化设置

/// macOS 外接显示器 3 级控制后端：
/// - `smart`：Tier 1（白名单智能屏，如 Redmi G Pro 27U，走 BLE + 无线 ADB）
/// - `ddc`：Tier 2（标准物理外接屏，走硬件 DDC/CI I2C）
/// - `softwareGamma`：Tier 3（回退软件 Gamma LUT 调光，界面标注「软件调光模式」）
enum DisplayControlBackendKind: String, Codable, Equatable, Sendable {
    case smart
    case ddc
    case softwareGamma

    var badgeLabel: String {
        switch self {
        case .smart: return "智能屏"
        case .ddc: return "DDC/CI"
        case .softwareGamma: return "软件调光"
        }
    }

    var detailedLabel: String {
        switch self {
        case .smart: return "智能显示器（BLE / ADB）"
        case .ddc: return "DDC/CI 硬件控制"
        case .softwareGamma: return "软件调光模式"
        }
    }
}

/// 单台 DDC/CI 显示器硬件能力探测摘要
struct DdcCapabilitiesSummary: Codable, Equatable, Sendable {
    var supportsBrightness: Bool
    var supportsVolume: Bool
    var supportsMuteVcp: Bool
    var supportsInputSwitch: Bool
    var isBlindWriteBrightness: Bool
    var isBlindWriteVolume: Bool
    var brightnessMax: Int
    var volumeMax: Int
    var detectedInputCodes: [UInt16]
    var anchoredLocalInputCode: UInt16?
    var modelName: String?

    init(
        supportsBrightness: Bool = false,
        supportsVolume: Bool = false,
        supportsMuteVcp: Bool = false,
        supportsInputSwitch: Bool = false,
        isBlindWriteBrightness: Bool = false,
        isBlindWriteVolume: Bool = false,
        brightnessMax: Int = 100,
        volumeMax: Int = 100,
        detectedInputCodes: [UInt16] = [],
        anchoredLocalInputCode: UInt16? = nil,
        modelName: String? = nil
    ) {
        self.supportsBrightness = supportsBrightness
        self.supportsVolume = supportsVolume
        self.supportsMuteVcp = supportsMuteVcp
        self.supportsInputSwitch = supportsInputSwitch
        self.isBlindWriteBrightness = isBlindWriteBrightness
        self.isBlindWriteVolume = isBlindWriteVolume
        self.brightnessMax = max(1, brightnessMax)
        self.volumeMax = max(1, volumeMax)
        self.detectedInputCodes = detectedInputCodes
        self.anchoredLocalInputCode = anchoredLocalInputCode
        self.modelName = modelName
    }

    static let none = DdcCapabilitiesSummary()
}

/// 异步硬件探测完整结果
struct DdcProbeResult: Equatable, Sendable {
    let displayId: CGDirectDisplayID
    let hasI2CTransport: Bool
    let capabilities: DdcCapabilitiesSummary
    let initialBrightnessPercent: Int?
    let initialVolumePercent: Int?
    let initialMuted: Bool?
    let localPortAnchor: DdcLocalPortAnchor

    var ddcBrightnessAvailable: Bool {
        hasI2CTransport && capabilities.supportsBrightness
    }
}

/// 单台非智能外接屏的持久化用户配置（按 `displayKey` 索引）
struct DdcDisplaySettings: Codable, Equatable, Sendable {
    var displayKey: String
    var edidDisplayKey: String
    var customName: String
    /// 手动强制使用软件 Gamma 调光模式（如 HDR 锁定硬件背光或转接线不兼容时）
    var forceSoftwareGamma: Bool
    /// 是否由 DDC 接管键盘音量/静音键（F10/F11/F12）；外接独立音箱用户可逐屏关闭
    var captureVolumeKeys: Bool
    /// 用户自定义 VCP 0x60 端口代码与标签（也可覆盖预设端口名称）
    var customInputPorts: [DdcCustomInputPort]
    /// 用户隐藏的预设端口代码
    var hiddenPresetCodes: [UInt16]
    /// 最近一次实测锚定的本机输入口代码（VCP 0x60），供 Phase 2 Peer Link 双向切源复用
    var lastAnchoredLocalInputCode: UInt16?

    init(
        displayKey: String,
        edidDisplayKey: String,
        customName: String = "",
        forceSoftwareGamma: Bool = false,
        captureVolumeKeys: Bool = true,
        customInputPorts: [DdcCustomInputPort] = [],
        hiddenPresetCodes: [UInt16] = [],
        lastAnchoredLocalInputCode: UInt16? = nil
    ) {
        self.displayKey = displayKey
        self.edidDisplayKey = edidDisplayKey
        self.customName = customName
        self.forceSoftwareGamma = forceSoftwareGamma
        self.captureVolumeKeys = captureVolumeKeys
        self.customInputPorts = customInputPorts
        self.hiddenPresetCodes = hiddenPresetCodes
        self.lastAnchoredLocalInputCode = lastAnchoredLocalInputCode
    }

    var trimmedCustomName: String? {
        let trimmed = customName.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    func resolvedDisplayName(systemName: String) -> String {
        trimmedCustomName ?? systemName
    }
}

/// 3 级外接屏后端路由器（纯函数，可 100% 确定性单元测试）
enum DisplayBackendClassifier {
    /// 判定给定系统显示器的控制后端级别：
    /// - 内置屏 / 虚拟占位屏 / AirPlay 无线屏 -> `nil`（放行给系统原生控制）
    /// - 白名单智能屏（`isSmartMonitor`）-> `.smart`（Tier 1）
    /// - 其余物理外接屏：若用户未强制软件调光且 DDC 探测到亮度可用（含盲写）-> `.ddc`（Tier 2），否则 `.softwareGamma`（Tier 3）
    static func classify(
        display: SystemDisplayInfo,
        probeResult: DdcProbeResult?,
        userForceSoftwareGamma: Bool = false
    ) -> DisplayControlBackendKind? {
        guard display.isPhysicalExternal else {
            return nil
        }
        if display.isSmartMonitor {
            return .smart
        }
        if userForceSoftwareGamma {
            return .softwareGamma
        }
        if let probeResult, probeResult.ddcBrightnessAvailable {
            return .ddc
        }
        return .softwareGamma
    }

    /// 判定非智能外接屏当前是否应接管键盘音量键：
    /// 仅当处于 `.ddc` 硬件模式、硬件支持音量（VCP 0x62）且该屏设置开启了「接管键盘音量键」时返回 `true`。
    static func shouldInterceptVolumeKeys(
        backend: DisplayControlBackendKind,
        capabilities: DdcCapabilitiesSummary,
        settings: DdcDisplaySettings
    ) -> Bool {
        backend == .ddc && capabilities.supportsVolume && settings.captureVolumeKeys
    }

    /// 判定非智能外接屏当前是否可接管键盘亮度键（`.ddc` 与 `.softwareGamma` 均支持）
    static func shouldInterceptBrightnessKeys(
        backend: DisplayControlBackendKind
    ) -> Bool {
        backend == .ddc || backend == .softwareGamma
    }
}

/// 非智能外接屏设置持久化仓库（UserDefaults）
final class DdcSettingsStore {
    static let shared = DdcSettingsStore()
    static let storageKey = "MiDisplay.ddcDisplaySettings.v1"

    private let defaults: UserDefaults
    private let lock = NSLock()
    private var cache: [String: DdcDisplaySettings]

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
        if let data = defaults.data(forKey: Self.storageKey),
           let decoded = try? JSONDecoder().decode([String: DdcDisplaySettings].self, from: data) {
            self.cache = decoded
        } else {
            self.cache = [:]
        }
    }

    func settings(for display: SystemDisplayInfo) -> DdcDisplaySettings {
        let key = display.stableSettingsKey
        lock.lock()
        defer { lock.unlock() }
        if var existing = cache[key] {
            if existing.edidDisplayKey != display.edidDisplayKey {
                existing.edidDisplayKey = display.edidDisplayKey
                cache[key] = existing
                persistLocked()
            }
            return existing
        }
        // 兼容按 EDID 键迁移（如更换线缆导致 UUID 变化但 EDID 序列号相同）
        if let byEdid = cache.values.first(where: {
            display.serialNumber != 0 && $0.edidDisplayKey == display.edidDisplayKey
        }) {
            var migrated = byEdid
            migrated.displayKey = key
            cache[key] = migrated
            persistLocked()
            return migrated
        }
        return DdcDisplaySettings(
            displayKey: key,
            edidDisplayKey: display.edidDisplayKey
        )
    }

    func save(_ settings: DdcDisplaySettings) {
        lock.lock()
        cache[settings.displayKey] = settings
        persistLocked()
        lock.unlock()
    }

    func allSettings() -> [DdcDisplaySettings] {
        lock.lock()
        defer { lock.unlock() }
        return Array(cache.values)
    }

    private func persistLocked() {
        if let data = try? JSONEncoder().encode(cache) {
            defaults.set(data, forKey: Self.storageKey)
        }
    }
}
