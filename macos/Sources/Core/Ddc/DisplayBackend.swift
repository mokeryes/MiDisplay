import CoreGraphics
import Foundation

// MARK: - 5 级显示控制能力模型（Tier 0 ~ Tier 4）与向后兼容后端分类

/// macOS 5 级显示控制能力分层（供 Core 路由、ExternalDisplayController 与 UI Portal 跨层消费）：
/// - `Tier 0` (`builtinDisplayServices`)：内屏 / Apple Studio Display / Pro Display XDR 原生 DisplayServices 控光
/// - `Tier 1` (`smartMonitor`)：白名单智能屏（如 Redmi G Pro 27U，走 BLE + 无线 ADB）
/// - `Tier 2` (`hardwareDdc`)：标准物理外接屏，走硬件 DDC/CI I2C（支持亮度 0x10 / 对比度 0x12 / 音量 0x62 / 切源 0x60|0xF4）
/// - `Tier 3` (`softwareGamma`)：SDR 软件 Gamma LUT 调光（仅 SDR 且 `CGSetDisplayTransferByTable` 成功时启用）
/// - `Tier 4` (`alphaOverlay`)：点击穿透黑色 Alpha 遮罩调光（EDR/HDR、Gamma 写入失败、DisplayLink/虚拟屏或手动降级）
enum DisplayControlTier: Int, Codable, Equatable, Hashable, Sendable {
    case builtinDisplayServices = 0
    case smartMonitor = 1
    case hardwareDdc = 2
    case softwareGamma = 3
    case alphaOverlay = 4

    var tierNumber: Int { rawValue }

    /// 映射到向后兼容的 3 级外接屏后端枚举（确保既有 App Views / Overlay 零编译错误）
    var legacyBackendKind: DisplayControlBackendKind? {
        switch self {
        case .builtinDisplayServices: return nil
        case .smartMonitor: return .smart
        case .hardwareDdc: return .ddc
        case .softwareGamma, .alphaOverlay: return .softwareGamma
        }
    }

    var isSoftwareDimming: Bool {
        self == .softwareGamma || self == .alphaOverlay
    }

    var badgeLabel: String {
        switch self {
        case .builtinDisplayServices: return "原生控光"
        case .smartMonitor: return "智能屏"
        case .hardwareDdc: return "DDC/CI"
        case .softwareGamma: return "软件调光"
        case .alphaOverlay: return "软件遮罩"
        }
    }

    var detailedLabel: String {
        switch self {
        case .builtinDisplayServices: return "Apple 原生亮度控制（DisplayServices）"
        case .smartMonitor: return "智能显示器（BLE / ADB）"
        case .hardwareDdc: return "DDC/CI 硬件控制"
        case .softwareGamma: return "软件调光模式（Gamma LUT）"
        case .alphaOverlay: return "软件遮罩模式（点击穿透 Alpha）"
        }
    }
}

/// macOS 外接显示器 3 级向后兼容控制后端枚举（保持既有调用方与 exhaustive switch 100% 兼容）：
/// - `smart`：Tier 1（白名单智能屏，如 Redmi G Pro 27U，走 BLE + 无线 ADB）
/// - `ddc`：Tier 2（标准物理外接屏，走硬件 DDC/CI I2C）
/// - `softwareGamma`：Tier 3 / Tier 4 软件调光回退（精细层级由 `DisplayControlTier` 区分）
enum DisplayControlBackendKind: String, Codable, Equatable, Sendable {
    case smart
    case ddc
    case softwareGamma

    var defaultTier: DisplayControlTier {
        switch self {
        case .smart: return .smartMonitor
        case .ddc: return .hardwareDdc
        case .softwareGamma: return .softwareGamma
        }
    }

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
    /// `GetVCP(0x10)` 实际可读（`false` 且 `supportsBrightness == true` 代表 MCCS 声明支持的 write-only 盲写模式）
    var isBrightnessReadable: Bool
    var supportsContrast: Bool
    var supportsVolume: Bool
    var supportsMuteVcp: Bool
    var supportsInputSwitch: Bool
    var isBlindWriteBrightness: Bool
    var isBlindWriteContrast: Bool
    var isBlindWriteVolume: Bool
    var brightnessMax: Int
    var contrastMax: Int
    var volumeMax: Int
    var detectedInputCodes: [UInt16]
    var anchoredLocalInputCode: UInt16?
    var modelName: String?
    /// 是否向 UI 暴露并推荐「降级软件遮罩」选项（如亮度仅支持盲写或不可读）
    var recommendsSoftwareOverlayFallback: Bool

    init(
        supportsBrightness: Bool = false,
        isBrightnessReadable: Bool? = nil,
        supportsContrast: Bool = false,
        supportsVolume: Bool = false,
        supportsMuteVcp: Bool = false,
        supportsInputSwitch: Bool = false,
        isBlindWriteBrightness: Bool = false,
        isBlindWriteContrast: Bool = false,
        isBlindWriteVolume: Bool = false,
        brightnessMax: Int = 100,
        contrastMax: Int = 100,
        volumeMax: Int = 100,
        detectedInputCodes: [UInt16] = [],
        anchoredLocalInputCode: UInt16? = nil,
        modelName: String? = nil,
        recommendsSoftwareOverlayFallback: Bool? = nil
    ) {
        self.supportsBrightness = supportsBrightness
        self.isBrightnessReadable = isBrightnessReadable ?? (supportsBrightness && !isBlindWriteBrightness)
        self.supportsContrast = supportsContrast
        self.supportsVolume = supportsVolume
        self.supportsMuteVcp = supportsMuteVcp
        self.supportsInputSwitch = supportsInputSwitch
        self.isBlindWriteBrightness = isBlindWriteBrightness
        self.isBlindWriteContrast = isBlindWriteContrast
        self.isBlindWriteVolume = isBlindWriteVolume
        self.brightnessMax = max(1, brightnessMax)
        self.contrastMax = max(1, contrastMax)
        self.volumeMax = max(1, volumeMax)
        self.detectedInputCodes = detectedInputCodes
        self.anchoredLocalInputCode = anchoredLocalInputCode
        self.modelName = modelName
        self.recommendsSoftwareOverlayFallback = recommendsSoftwareOverlayFallback ?? (!supportsBrightness || isBlindWriteBrightness)
    }

    private enum CodingKeys: String, CodingKey {
        case supportsBrightness
        case isBrightnessReadable
        case supportsContrast
        case supportsVolume
        case supportsMuteVcp
        case supportsInputSwitch
        case isBlindWriteBrightness
        case isBlindWriteContrast
        case isBlindWriteVolume
        case brightnessMax
        case contrastMax
        case volumeMax
        case detectedInputCodes
        case anchoredLocalInputCode
        case modelName
        case recommendsSoftwareOverlayFallback
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        let supportsBrightness = try c.decodeIfPresent(Bool.self, forKey: .supportsBrightness) ?? false
        let isBlindWriteBrightness = try c.decodeIfPresent(Bool.self, forKey: .isBlindWriteBrightness) ?? false
        self.supportsBrightness = supportsBrightness
        self.isBrightnessReadable = try c.decodeIfPresent(Bool.self, forKey: .isBrightnessReadable) ?? (supportsBrightness && !isBlindWriteBrightness)
        self.supportsContrast = try c.decodeIfPresent(Bool.self, forKey: .supportsContrast) ?? false
        self.supportsVolume = try c.decodeIfPresent(Bool.self, forKey: .supportsVolume) ?? false
        self.supportsMuteVcp = try c.decodeIfPresent(Bool.self, forKey: .supportsMuteVcp) ?? false
        self.supportsInputSwitch = try c.decodeIfPresent(Bool.self, forKey: .supportsInputSwitch) ?? false
        self.isBlindWriteBrightness = isBlindWriteBrightness
        self.isBlindWriteContrast = try c.decodeIfPresent(Bool.self, forKey: .isBlindWriteContrast) ?? false
        self.isBlindWriteVolume = try c.decodeIfPresent(Bool.self, forKey: .isBlindWriteVolume) ?? false
        self.brightnessMax = max(1, try c.decodeIfPresent(Int.self, forKey: .brightnessMax) ?? 100)
        self.contrastMax = max(1, try c.decodeIfPresent(Int.self, forKey: .contrastMax) ?? 100)
        self.volumeMax = max(1, try c.decodeIfPresent(Int.self, forKey: .volumeMax) ?? 100)
        self.detectedInputCodes = try c.decodeIfPresent([UInt16].self, forKey: .detectedInputCodes) ?? []
        self.anchoredLocalInputCode = try c.decodeIfPresent(UInt16.self, forKey: .anchoredLocalInputCode)
        self.modelName = try c.decodeIfPresent(String.self, forKey: .modelName)
        self.recommendsSoftwareOverlayFallback = try c.decodeIfPresent(Bool.self, forKey: .recommendsSoftwareOverlayFallback) ?? (!supportsBrightness || isBlindWriteBrightness)
    }

    static let none = DdcCapabilitiesSummary()
}

/// 异步硬件探测完整结果
struct DdcProbeResult: Equatable, Sendable {
    let displayId: CGDirectDisplayID
    let hasI2CTransport: Bool
    let capabilities: DdcCapabilitiesSummary
    let initialBrightnessPercent: Int?
    let initialContrastPercent: Int?
    let initialVolumePercent: Int?
    let initialMuted: Bool?
    let localPortAnchor: DdcLocalPortAnchor
    let rawCapabilitiesString: String?

    init(
        displayId: CGDirectDisplayID,
        hasI2CTransport: Bool,
        capabilities: DdcCapabilitiesSummary,
        initialBrightnessPercent: Int?,
        initialVolumePercent: Int?,
        initialMuted: Bool?,
        localPortAnchor: DdcLocalPortAnchor,
        initialContrastPercent: Int? = nil,
        rawCapabilitiesString: String? = nil
    ) {
        self.displayId = displayId
        self.hasI2CTransport = hasI2CTransport
        self.capabilities = capabilities
        self.initialBrightnessPercent = initialBrightnessPercent
        self.initialContrastPercent = initialContrastPercent
        self.initialVolumePercent = initialVolumePercent
        self.initialMuted = initialMuted
        self.localPortAnchor = localPortAnchor
        self.rawCapabilitiesString = rawCapabilitiesString
    }

    var ddcBrightnessAvailable: Bool {
        hasI2CTransport && capabilities.supportsBrightness
    }

    var supportsReadbackBrightness: Bool {
        hasI2CTransport && capabilities.supportsBrightness && capabilities.isBrightnessReadable && !capabilities.isBlindWriteBrightness
    }
}

/// 单台非智能外接屏的持久化用户配置（按 `displayKey` 索引）
struct DdcDisplaySettings: Codable, Equatable, Sendable {
    var displayKey: String
    var edidDisplayKey: String
    var customName: String
    /// 手动强制使用软件 Gamma 调光模式（如 HDR 锁定硬件背光或转接线不兼容时）
    var forceSoftwareGamma: Bool
    /// 手动强制使用 Tier 4 点击穿透黑色 Alpha 遮罩调光模式
    var forceAlphaOverlay: Bool
    /// 是否由 DDC 接管键盘音量/静音键（F10/F11/F12）；外接独立音箱用户可逐屏关闭
    var captureVolumeKeys: Bool
    /// 用户自定义 VCP 0x60 / 0xF4 端口代码与标签（也可覆盖预设端口名称）
    var customInputPorts: [DdcCustomInputPort]
    /// 用户隐藏的预设端口代码
    var hiddenPresetCodes: [UInt16]
    /// 最近一次实测锚定的本机输入口代码（VCP 0x60），供 Phase 2 Peer Link 双向切源复用
    var lastAnchoredLocalInputCode: UInt16?
    /// 最近记忆的亮度百分比（用于 MCCS 声明 0x10 时的无盲写探测记忆值恢复）
    var lastRememberedBrightnessPercent: Int?
    /// 最近记忆的对比度百分比（VCP 0x12）
    var lastRememberedContrastPercent: Int?

    init(
        displayKey: String,
        edidDisplayKey: String,
        customName: String = "",
        forceSoftwareGamma: Bool = false,
        forceAlphaOverlay: Bool = false,
        captureVolumeKeys: Bool = true,
        customInputPorts: [DdcCustomInputPort] = [],
        hiddenPresetCodes: [UInt16] = [],
        lastAnchoredLocalInputCode: UInt16? = nil,
        lastRememberedBrightnessPercent: Int? = nil,
        lastRememberedContrastPercent: Int? = nil
    ) {
        self.displayKey = displayKey
        self.edidDisplayKey = edidDisplayKey
        self.customName = customName
        self.forceSoftwareGamma = forceSoftwareGamma
        self.forceAlphaOverlay = forceAlphaOverlay
        self.captureVolumeKeys = captureVolumeKeys
        self.customInputPorts = customInputPorts
        self.hiddenPresetCodes = hiddenPresetCodes
        self.lastAnchoredLocalInputCode = lastAnchoredLocalInputCode
        self.lastRememberedBrightnessPercent = lastRememberedBrightnessPercent
        self.lastRememberedContrastPercent = lastRememberedContrastPercent
    }

    private enum CodingKeys: String, CodingKey {
        case displayKey
        case edidDisplayKey
        case customName
        case forceSoftwareGamma
        case forceAlphaOverlay
        case captureVolumeKeys
        case customInputPorts
        case hiddenPresetCodes
        case lastAnchoredLocalInputCode
        case lastRememberedBrightnessPercent
        case lastRememberedContrastPercent
    }

    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.displayKey = try c.decode(String.self, forKey: .displayKey)
        self.edidDisplayKey = try c.decode(String.self, forKey: .edidDisplayKey)
        self.customName = try c.decodeIfPresent(String.self, forKey: .customName) ?? ""
        self.forceSoftwareGamma = try c.decodeIfPresent(Bool.self, forKey: .forceSoftwareGamma) ?? false
        self.forceAlphaOverlay = try c.decodeIfPresent(Bool.self, forKey: .forceAlphaOverlay) ?? false
        self.captureVolumeKeys = try c.decodeIfPresent(Bool.self, forKey: .captureVolumeKeys) ?? true
        self.customInputPorts = try c.decodeIfPresent([DdcCustomInputPort].self, forKey: .customInputPorts) ?? []
        self.hiddenPresetCodes = try c.decodeIfPresent([UInt16].self, forKey: .hiddenPresetCodes) ?? []
        self.lastAnchoredLocalInputCode = try c.decodeIfPresent(UInt16.self, forKey: .lastAnchoredLocalInputCode)
        self.lastRememberedBrightnessPercent = try c.decodeIfPresent(Int.self, forKey: .lastRememberedBrightnessPercent)
        self.lastRememberedContrastPercent = try c.decodeIfPresent(Int.self, forKey: .lastRememberedContrastPercent)
    }

    var trimmedCustomName: String? {
        let trimmed = customName.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    func resolvedDisplayName(systemName: String) -> String {
        trimmedCustomName ?? systemName
    }
}

/// 5 级显示控制后端路由器（纯函数，可 100% 确定性单元测试）
enum DisplayBackendClassifier {
    /// 判定给定系统显示器的 5 级控制层级（Tier 0 ~ Tier 4）：
    /// - Tier 0: 内置屏，或 Apple Studio Display / XDR 且 `DisplayServices` 可用；
    /// - Tier 1: 白名单智能屏（`isSmartMonitor`，除非 `allowSmartFallback == true` 允许未配对时降级到 Tier 2/3/4）；
    /// - Tier 2: 物理外接屏，用户未强制软件调光/遮罩且 DDC 亮度可用；
    /// - Tier 3: SDR 且软件 Gamma 可用；
    /// - Tier 4: EDR/HDR (`> 1.0`)、Gamma 写入失败、DisplayLink/虚拟屏或用户强制遮罩。
    static func classifyTier(
        display: SystemDisplayInfo,
        probeResult: DdcProbeResult?,
        userForceSoftwareGamma: Bool = false,
        userForceAlphaOverlay: Bool = false,
        maximumEdrComponentValue: Double = 1.0,
        gammaWriteFailed: Bool = false,
        displayServicesAvailable: Bool = false,
        allowSmartFallback: Bool = false
    ) -> DisplayControlTier {
        if display.isBuiltin {
            return .builtinDisplayServices
        }
        if BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(display) && displayServicesAvailable && !userForceSoftwareGamma && !userForceAlphaOverlay {
            return .builtinDisplayServices
        }
        if display.isSmartMonitor && !allowSmartFallback {
            return .smartMonitor
        }
        if !display.isPhysicalExternal {
            return .alphaOverlay
        }
        if userForceAlphaOverlay {
            return .alphaOverlay
        }
        if !userForceSoftwareGamma, let probeResult, probeResult.ddcBrightnessAvailable {
            return .hardwareDdc
        }
        let needsAlpha = AlphaDimmingPolicy.shouldUseAlphaOverlay(
            maximumExtendedDynamicRangeColorComponentValue: maximumEdrComponentValue,
            gammaWriteFailed: gammaWriteFailed,
            isVirtualOrDisplayLink: AlphaDimmingPolicy.isVirtualOrDisplayLink(display),
            userForced: userForceAlphaOverlay
        )
        return needsAlpha ? .alphaOverlay : .softwareGamma
    }

    /// 判定给定系统显示器的向后兼容 3 级控制后端：
    /// - 内置屏 / 虚拟占位屏 / AirPlay 无线屏 -> `nil`（放行给系统原生控制）
    /// - 白名单智能屏（`isSmartMonitor`）-> `.smart`（Tier 1）
    /// - 其余物理外接屏：若用户未强制软件调光且 DDC 探测到亮度可用（含盲写）-> `.ddc`（Tier 2），否则 `.softwareGamma`（Tier 3/4）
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

    static func shouldInterceptVolumeKeys(
        tier: DisplayControlTier,
        capabilities: DdcCapabilitiesSummary,
        settings: DdcDisplaySettings
    ) -> Bool {
        tier == .hardwareDdc && capabilities.supportsVolume && settings.captureVolumeKeys
    }

    /// 判定非智能外接屏当前是否可接管键盘亮度键（`.ddc` 与 `.softwareGamma` 均支持）
    static func shouldInterceptBrightnessKeys(
        backend: DisplayControlBackendKind
    ) -> Bool {
        backend == .ddc || backend == .softwareGamma
    }

    /// 基于 5 级分层判定是否应拦截亮度媒体键（内屏及 Apple 原生控光屏必须放行以杜绝与系统原生步进叠加）
    static func shouldInterceptBrightnessKeys(
        tier: DisplayControlTier,
        display: SystemDisplayInfo
    ) -> Bool {
        if BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: display) {
            return false
        }
        switch tier {
        case .builtinDisplayServices, .smartMonitor:
            return false
        case .hardwareDdc, .softwareGamma, .alphaOverlay:
            return true
        }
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
