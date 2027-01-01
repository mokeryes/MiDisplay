import ColorSync
import CoreGraphics
import Darwin
import Foundation
import IOKit
import ObjectiveC

/// 外接屏视频链路族：HDMI 输入口（23/24）或 DisplayPort / USB-C 输入口（29/30）
enum DisplayTransportFamily: String, Codable, Equatable, Sendable {
    case hdmi
    case dp
}

/// 视频链路族判定（纯函数，可单元测试）
enum DisplayTransportClassifier {
    /// - Parameters:
    ///   - isHDMISink: `IODisplayIsHDMISink`（键缺失为 nil）
    ///   - ioDisplayLocation: `IODisplayLocation` 注册表路径
    ///   - downstream: 匹配到的 `IOMobileFramebuffer` `Transport.Downstream`（`"HDMI"` / `"DP"`）
    static func classify(
        isHDMISink: Bool?,
        ioDisplayLocation: String?,
        downstream: String?
    ) -> DisplayTransportFamily? {
        if isHDMISink == true { return .hdmi }
        if let downstream {
            let upper = downstream.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
            if upper.contains("HDMI") { return .hdmi }
            if upper == "DP" || upper.contains("DISPLAYPORT") || upper.hasPrefix("DP") { return .dp }
        }
        let hasLocation = !(ioDisplayLocation?.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ?? true)
        if hasLocation, isHDMISink == false { return .dp }
        return nil
    }

    /// 是否由底层 `IOMobileFramebuffer` `Transport.Downstream` 明确确认为原生 DisplayPort 下游链路
    /// （若明确为原生 DP，则不应触发 `#02` USB-C/DP 转 HDMI 适配器回退）。
    static func isConfirmedDpDownstream(isHDMISink: Bool?, downstream: String?) -> Bool {
        if isHDMISink == true { return false }
        if let downstream {
            let upper = downstream.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
            return upper == "DP" || upper.contains("DISPLAYPORT") || upper.hasPrefix("DP")
        }
        return false
    }
}

/// 智能显示器 EDID 白名单：仅白名单内的外接屏才会参与 `MonitorProfile` 绑定，普通外接屏一律只读展示。
enum SmartMonitorCatalog {
    struct HardwareModel: Hashable, Sendable {
        let vendorId: UInt32
        let modelId: UInt32
    }

    /// 已支持的智能显示器（后续新增机型只需在此追加）
    static let supportedModels: Set<HardwareModel> = [
        HardwareModel(vendorId: 0x61A9, modelId: 0x27B3), // Redmi G Pro 27U
    ]

    static func isSupportedSmartMonitor(vendorId: UInt32, modelId: UInt32) -> Bool {
        supportedModels.contains(HardwareModel(vendorId: vendorId, modelId: modelId))
    }
}

/// 本机 macOS 物理显示器信息（包括外接屏与 MacBook 内置屏）
struct SystemDisplayInfo: Identifiable, Equatable {
    let id: CGDirectDisplayID
    let name: String
    let isBuiltin: Bool
    let isActive: Bool
    let isOnline: Bool
    let isMain: Bool
    let width: Int
    let height: Int
    /// 屏幕当前显示模式的原生像素宽度（来自 `CGDisplayCopyDisplayMode` 的 `pixelWidth`，Retina 下如 3024/5120；不可用时默认等于 `width`）
    let nativePixelWidth: Int
    /// 屏幕当前显示模式的原生像素高度（来自 `CGDisplayCopyDisplayMode` 的 `pixelHeight`，已随系统旋转；不可用时默认等于 `height`）
    let nativePixelHeight: Int
    /// 面板支持的最大原生像素宽高（来自所有可用桌面模式的最大像素尺寸；用于即使当前塌缩到 1080p 也能识别 2K/4K 面板）
    let panelMaxPixelWidth: Int?
    let panelMaxPixelHeight: Int?
    let rotationDegrees: Int
    let refreshRateHz: Int?
    let bounds: CGRect
    let isVirtual: Bool
    let isAirPlay: Bool
    let vendorId: UInt32
    let modelId: UInt32
    let serialNumber: UInt32
    /// EDID 生产周（`DisplayWeekManufacture`，1..54；不可用时为 nil，用于区分同型号多屏 HDMI/DP 音频端点）
    let manufactureWeek: Int?
    /// EDID 生产年（`DisplayYearManufacture`，如 2025；不可用时为 nil）
    let manufactureYear: Int?
    /// 规范化（大写）的 CoreGraphics 显示器 UUID，跨插拔 / 重启稳定
    let displayUUID: String?
    /// 视频链路族（HDMI / DP），无法判定时为 nil
    let transportFamily: DisplayTransportFamily?
    /// 是否由 `IOMobileFramebuffer` `Transport.Downstream` 明确确认为原生 DP 下游链路
    let isConfirmedDpDownstream: Bool
    /// 原始物理宽度（毫米，来自 `CGDisplayScreenSize`；不可用时为 0）
    let widthMm: Double
    /// 原始物理高度（毫米，来自 `CGDisplayScreenSize`；不可用时为 0）
    let heightMm: Double
    /// 方向归一化后的桌面物理宽度（毫米；竖屏时保证 `orientedWidthMm <= orientedHeightMm`，硬件报 0 时按 `bounds / 96 * 25.4` 兜底）
    let orientedWidthMm: Double
    /// 方向归一化后的桌面物理高度（毫米；竖屏时保证 `orientedWidthMm <= orientedHeightMm`，硬件报 0 时按 `bounds / 96 * 25.4` 兜底）
    let orientedHeightMm: Double
    /// 7 字符大写 EISA PnP 硬件标识（如 `"DELA1B2"`；无法解码厂商 3 字母码时为空串）
    let pnpHardwareId: String

    init(
        id: CGDirectDisplayID,
        name: String,
        isBuiltin: Bool,
        isActive: Bool,
        isOnline: Bool,
        isMain: Bool,
        width: Int,
        height: Int,
        rotationDegrees: Int = 0,
        refreshRateHz: Int? = nil,
        bounds: CGRect = .zero,
        isVirtual: Bool = false,
        isAirPlay: Bool = false,
        vendorId: UInt32 = 0,
        modelId: UInt32 = 0,
        serialNumber: UInt32 = 0,
        manufactureWeek: Int? = nil,
        manufactureYear: Int? = nil,
        displayUUID: String? = nil,
        transportFamily: DisplayTransportFamily? = nil,
        isConfirmedDpDownstream: Bool = false,
        widthMm: Double = 0,
        heightMm: Double = 0,
        nativePixelWidth: Int? = nil,
        nativePixelHeight: Int? = nil,
        panelMaxPixelWidth: Int? = nil,
        panelMaxPixelHeight: Int? = nil
    ) {
        self.id = id
        self.name = name
        self.isBuiltin = isBuiltin
        self.isActive = isActive
        self.isOnline = isOnline
        self.isMain = isMain
        self.width = width
        self.height = height
        self.nativePixelWidth = nativePixelWidth ?? width
        self.nativePixelHeight = nativePixelHeight ?? height
        self.panelMaxPixelWidth = panelMaxPixelWidth.flatMap { $0 > 0 ? $0 : nil }
        self.panelMaxPixelHeight = panelMaxPixelHeight.flatMap { $0 > 0 ? $0 : nil }
        let normalizedRotation = Self.normalizeRotation(rotationDegrees)
        self.rotationDegrees = normalizedRotation
        if let hz = refreshRateHz, hz > 0 {
            self.refreshRateHz = hz
        } else {
            self.refreshRateHz = nil
        }
        self.bounds = bounds
        self.isVirtual = isVirtual
        self.isAirPlay = isAirPlay
        self.vendorId = vendorId
        self.modelId = modelId
        self.serialNumber = serialNumber
        self.manufactureWeek = manufactureWeek
        self.manufactureYear = manufactureYear
        self.displayUUID = DisplayIdentityMapper.normalizeUUID(displayUUID)
        self.transportFamily = transportFamily
        self.isConfirmedDpDownstream = isConfirmedDpDownstream
        let cleanWidthMm = (widthMm.isFinite && widthMm > 0) ? widthMm : 0
        let cleanHeightMm = (heightMm.isFinite && heightMm > 0) ? heightMm : 0
        self.widthMm = cleanWidthMm
        self.heightMm = cleanHeightMm
        let oriented = Self.computeOrientedDimensionsMm(
            rawWidthMm: cleanWidthMm,
            rawHeightMm: cleanHeightMm,
            bounds: bounds,
            pixelWidth: width,
            pixelHeight: height,
            rotationDegrees: normalizedRotation
        )
        self.orientedWidthMm = oriented.widthMm
        self.orientedHeightMm = oriented.heightMm
        self.pnpHardwareId = Self.computePnpHardwareId(vendorId: vendorId, modelId: modelId)
    }

    /// 组合 3 字母 EISA 厂商码与 4 位大写十六进制产品码，生成 7 字符大写 PnP ID（如 `"DELA1B2"`）。
    static func computePnpHardwareId(vendorId: UInt32, modelId: UInt32) -> String {
        guard let vendorCode = DdcEdidVendor.decodePnpCode(vendorId: vendorId) else {
            return ""
        }
        return vendorCode + String(format: "%04X", modelId & 0xFFFF)
    }

    /// 计算与当前桌面方向一致的物理毫米尺寸（纯函数，可单元测试）：
    /// - 硬件返回 `<= 0` 或非有限值时按 `bounds / 96.0 * 25.4`（`bounds` 为空时按像素尺寸）兜底；
    /// - 竖屏桌面（`bounds.width < bounds.height`）始终保证 `orientedWidthMm <= orientedHeightMm`，横屏保证 `orientedWidthMm >= orientedHeightMm`。
    static func computeOrientedDimensionsMm(
        rawWidthMm: Double,
        rawHeightMm: Double,
        bounds: CGRect,
        pixelWidth: Int,
        pixelHeight: Int,
        rotationDegrees: Int
    ) -> (widthMm: Double, heightMm: Double) {
        let refW: Double
        let refH: Double
        if bounds.width > 0 && bounds.height > 0 {
            refW = Double(bounds.width)
            refH = Double(bounds.height)
        } else if pixelWidth > 0 && pixelHeight > 0 {
            refW = Double(pixelWidth)
            refH = Double(pixelHeight)
        } else {
            refW = 1920.0
            refH = 1080.0
        }

        var w = (rawWidthMm.isFinite && rawWidthMm > 0) ? rawWidthMm : (refW / 96.0 * 25.4)
        var h = (rawHeightMm.isFinite && rawHeightMm > 0) ? rawHeightMm : (refH / 96.0 * 25.4)

        let normRot = normalizeRotation(rotationDegrees)
        let desktopIsPortrait: Bool?
        if bounds.width > 0 && bounds.height > 0 && bounds.width != bounds.height {
            desktopIsPortrait = bounds.width < bounds.height
        } else if pixelWidth > 0 && pixelHeight > 0 && pixelWidth != pixelHeight {
            desktopIsPortrait = pixelWidth < pixelHeight
        } else if normRot == 90 || normRot == 270 {
            desktopIsPortrait = true
        } else {
            desktopIsPortrait = false
        }

        if let portrait = desktopIsPortrait {
            if portrait && w > h {
                swap(&w, &h)
            } else if !portrait && w < h {
                swap(&w, &h)
            }
        }

        return (widthMm: w, heightMm: h)
    }

    /// 规范化 EDID 跨端显示器标识键（`vendorId:productId:serial`，供 DDC 端口锚定与 Phase 2 Peer Link 中继共享）
    var edidDisplayKey: String {
        String(format: "%04X:%04X:%08X", vendorId & 0xFFFF, modelId & 0xFFFF, serialNumber)
    }

    /// 持久化设置稳定键：优先 CoreGraphics UUID，缺失时回退 EDID 键
    var stableSettingsKey: String {
        if let displayUUID, !displayUUID.isEmpty {
            return displayUUID
        }
        return edidDisplayKey
    }

    /// 是否为真实物理显示器（内置屏始终视为物理屏；外接屏需排除虚拟占位屏与 AirPlay/Sidecar 无线投屏）
    var isPhysical: Bool {
        isBuiltin || (!isVirtual && !isAirPlay)
    }

    /// 是否为真实物理外接显示器
    var isPhysicalExternal: Bool {
        !isBuiltin && isPhysical
    }

    /// 是否可纳入统一工作区排列与实屏标尺校准（包含真实物理屏，以及有效扩展分辨率的 iPad Sidecar / AirPlay 扩展屏，排除 TouchBar DFR 与无头虚拟占位屏）
    var isWorkspaceCalibratable: Bool {
        if isPhysical { return true }
        return isAirPlay && !isVirtual && bounds.width >= 320 && bounds.height >= 240
    }

    /// 是否为白名单内的智能显示器（物理外接屏 + EDID 命中 `SmartMonitorCatalog`）
    var isSmartMonitor: Bool {
        isPhysicalExternal && SmartMonitorCatalog.isSupportedSmartMonitor(vendorId: vendorId, modelId: modelId)
    }

    /// 规范化旋转角度为 0 / 90 / 180 / 270
    var normalizedRotation: Int {
        Self.normalizeRotation(rotationDegrees)
    }

    static func normalizeRotation(_ rawDegrees: Int) -> Int {
        let mod = ((rawDegrees % 360) + 360) % 360
        return (((mod + 45) / 90) * 90) % 360
    }

    static func normalizeRotation(_ rawDegrees: Double) -> Int {
        guard rawDegrees.isFinite else { return 0 }
        return normalizeRotation(Int(rawDegrees.rounded()))
    }

    /// 外接显示器是否处于竖屏方向（90° / 270°，或非内置屏且活跃高度大于宽度）
    var isPortrait: Bool {
        !isBuiltin && (rotationDegrees == 90 || rotationDegrees == 270 || (width > 0 && height > width))
    }

    /// 当前活跃显示模式是否为 HiDPI（2x 像素缓冲）
    var isCurrentModeHiDPI: Bool {
        let lw = (bounds.width.isFinite && bounds.width > 0) ? Int(bounds.width.rounded()) : width
        let lh = (bounds.height.isFinite && bounds.height > 0) ? Int(bounds.height.rounded()) : height
        guard lw > 0, lh > 0 else { return false }
        return nativePixelWidth >= lw * 2 && nativePixelHeight >= lh * 2
    }

    var subtitle: String {
        var parts: [String] = []
        if isBuiltin {
            parts.append("内置")
        } else if isMain {
            parts.append("主屏")
        } else {
            parts.append("外接")
        }
        if isPortrait {
            parts.append("竖屏")
        }
        if isActive && width > 0 && height > 0 {
            if let hz = refreshRateHz, hz > 0 {
                parts.append("\(width)×\(height) @ \(hz)Hz")
            } else {
                parts.append("\(width)×\(height)")
            }
        } else if !isActive {
            let status = isOnline ? "已关闭" : "已断开"
            if let hz = refreshRateHz, hz > 0 {
                parts.append("\(status) · \(hz)Hz")
            } else {
                parts.append(status)
            }
        }
        return parts.joined(separator: " · ")
    }

    /// 设置页下拉菜单可读标签（如 `Mi Monitor (2)（主屏 · 2560×1440 @ 160Hz）`）
    var pickerLabel: String {
        "\(name)（\(subtitle)）"
    }

    /// 多台外接屏时根据 `CGDisplayBounds` 相对位置计算直观方位标签（`"左屏"` / `"右屏"` 或 `"上屏"` / `"下屏"`）。
    /// - 仅在存在 `>= 2` 台有效几何区域的外接屏且屏幕位置存在区分度时返回；单外接屏、内置屏或镜像重合返回 `nil`。
    func spatialTag(among displays: [SystemDisplayInfo]) -> String? {
        guard !isBuiltin, bounds.width > 0, bounds.height > 0 else { return nil }
        let peers = displays.filter { !$0.isBuiltin && $0.bounds.width > 0 && $0.bounds.height > 0 }
        guard peers.count >= 2, peers.contains(where: { $0.id == id }) else { return nil }

        let midXs = peers.map(\.bounds.midX)
        let midYs = peers.map(\.bounds.midY)
        let xSpread = (midXs.max() ?? 0) - (midXs.min() ?? 0)
        let ySpread = (midYs.max() ?? 0) - (midYs.min() ?? 0)

        let minXs = peers.map(\.bounds.minX)
        let minYs = peers.map(\.bounds.minY)
        let minXSpread = (minXs.max() ?? 0) - (minXs.min() ?? 0)
        let minYSpread = (minYs.max() ?? 0) - (minYs.min() ?? 0)

        let effectiveXSpread = max(xSpread, minXSpread)
        let effectiveYSpread = max(ySpread, minYSpread)
        guard effectiveXSpread > 1 || effectiveYSpread > 1 else { return nil }

        if xSpread >= ySpread && effectiveXSpread > 1 {
            let ordered = peers.sorted { lhs, rhs in
                if abs(lhs.bounds.midX - rhs.bounds.midX) > 1 {
                    return lhs.bounds.midX < rhs.bounds.midX
                }
                if abs(lhs.bounds.minX - rhs.bounds.minX) > 1 {
                    return lhs.bounds.minX < rhs.bounds.minX
                }
                return lhs.id < rhs.id
            }
            guard let index = ordered.firstIndex(where: { $0.id == id }) else { return nil }
            if index == 0 { return "左屏" }
            if index == ordered.count - 1 { return "右屏" }
            if ordered.count == 3 && index == 1 { return "中屏" }
            return nil
        }

        if effectiveYSpread > 1 {
            let ordered = peers.sorted { lhs, rhs in
                if abs(lhs.bounds.midY - rhs.bounds.midY) > 1 {
                    return lhs.bounds.midY < rhs.bounds.midY
                }
                if abs(lhs.bounds.minY - rhs.bounds.minY) > 1 {
                    return lhs.bounds.minY < rhs.bounds.minY
                }
                return lhs.id < rhs.id
            }
            guard let index = ordered.firstIndex(where: { $0.id == id }) else { return nil }
            if index == 0 { return "上屏" }
            if index == ordered.count - 1 { return "下屏" }
            if ordered.count == 3 && index == 1 { return "中屏" }
            return nil
        }

        return nil
    }
}

/// 屏幕开关安全策略（纯函数，可单元测试）
enum DisplayPowerPolicy {
    /// 虚拟显示器判定常量（WindowServer 常见无头占位 / 虚拟设备标记）
    private static let unknownVendorFourCC: UInt32 = 0x756e6b6e // 'unkn'
    private static let virtualModelFourCC: UInt32 = 0x76697274  // 'virt'
    private static let invalidVendorSentinel: UInt32 = 0xffff_ffff

    /// 将跨架构 `boolean_t`（arm64 为 `Int32`，x86_64 为 `UInt32`）统一还原为有符号 `Int32`：
    /// 当显示器 ID 在无头过渡期从 WindowServer 活跃表临时摘除时，`CGDisplayIsActive` / `CGDisplayIsOnline` / `CGDisplayIsBuiltin`
    /// 会返回 `0xFFFFFFFF`（有符号 `-1`）而非 `0`；在 x86_64 下 `boolean_t` 为无符号 `UInt32.max`，直接 `!= 0` 或 `> 0` 均会误判为 `true`。
    static func signedCGBoolean<T: FixedWidthInteger>(_ raw: T) -> Int32 {
        Int32(bitPattern: UInt32(truncatingIfNeeded: raw))
    }

    static func isCGBooleanTrue<T: FixedWidthInteger>(_ raw: T) -> Bool {
        signedCGBoolean(raw) > 0
    }

    /// 结合实时 `CGDisplayIsBuiltin` 与持久化 `knownBuiltinIds` 判定是否为内置屏，同时防御 DisplayID 复用与 `-1` 摘除态：
    /// - `signedBuiltin > 0`：CoreGraphics 实时确认为内置屏，写入 `knownBuiltinIds` 并返回 `true`；
    /// - `signedBuiltin == 0`：CoreGraphics 实时确认为非内置屏（外接屏或虚拟屏），绝不因缓存覆盖身份；若当前在线或活跃则清理过期的 `knownBuiltinIds`；
    /// - `signedBuiltin < 0`：该 ID 处于 WindowServer 无头摘除态（返回 `-1` / `0xFFFFFFFF`），仅当此前已确认为内置屏时保底返回 `true`，绝不把未知 ID 写入 `knownBuiltinIds`。
    static func resolveBuiltinIdentity<T: FixedWidthInteger>(
        id: CGDirectDisplayID,
        rawCGBuiltin: T,
        isOnline: Bool,
        isActive: Bool,
        knownBuiltinIds: inout Set<CGDirectDisplayID>
    ) -> Bool {
        guard id != 0 else { return false }
        let signedBuiltin = signedCGBoolean(rawCGBuiltin)
        if signedBuiltin > 0 {
            knownBuiltinIds.insert(id)
            return true
        }
        if signedBuiltin == 0 {
            if isOnline || isActive {
                knownBuiltinIds.remove(id)
            }
            return false
        }
        return knownBuiltinIds.contains(id)
    }

    /// 清洗离线/摘除态 CoreGraphics 返回的 `0xFFFFFFFF` 哨兵厂商与型号（避免被误当作真实第三方 EDID 或污染日志）
    static func sanitizeVendorAndModel<T1: FixedWidthInteger, T2: FixedWidthInteger>(
        rawCGBuiltin: T1,
        rawCGActive: T2,
        vendorId: UInt32,
        modelId: UInt32
    ) -> (vendorId: UInt32, modelId: UInt32) {
        if signedCGBoolean(rawCGBuiltin) < 0 || signedCGBoolean(rawCGActive) < 0 {
            return (0, 0)
        }
        let cleanVendor = vendorId == invalidVendorSentinel ? 0 : vendorId
        let cleanModel = modelId == invalidVendorSentinel ? 0 : modelId
        return (cleanVendor, cleanModel)
    }

    /// 判断清洗后的 EDID 厂商/型号是否为可缓存的真实设备值（排除 0、`0xFFFFFFFF` 哨兵以及 `'unkn'` / `'virt'` 占位值）
    static func isValidCacheableEdid(vendorId: UInt32, modelId: UInt32) -> Bool {
        vendorId != 0
            && modelId != 0
            && vendorId != invalidVendorSentinel
            && modelId != invalidVendorSentinel
            && vendorId != unknownVendorFourCC
            && modelId != virtualModelFourCC
    }

    /// 结合实时清洗后的 EDID 与软关闭缓存解析 `vendorId` / `modelId`（纯函数，可单元测试）：
    /// - 实时 EDID 有效（非 0、非 `0xFFFFFFFF`、非 `'unkn'`/`'virt'`）时更新缓存并采用实时值；
    /// - 显示器处于本应用软关闭追踪态（`isTrackedDisabled`）且实时 EDID 丢失/退化时，回退至缓存的真实第三方 EDID，
    ///   防止 WindowServer 摘除管线或对端切源 HPD 脉冲期间 `isVirtual` 误翻转为 `true`、`isSmartMonitor` 丢失；
    /// - 活跃态（`isActive`）且非软关闭、实时 EDID 无效时（如 DisplayID 被无厂商虚拟屏复用），清除旧缓存避免串用。
    static func resolveVendorAndModel(
        sanitizedVendorId: UInt32,
        sanitizedModelId: UInt32,
        isBuiltin: Bool,
        isActive: Bool,
        isTrackedDisabled: Bool,
        cachedVendorId: UInt32?,
        cachedModelId: UInt32?
    ) -> (vendorId: UInt32, modelId: UInt32, updatedCachedVendorId: UInt32?, updatedCachedModelId: UInt32?) {
        if isValidCacheableEdid(vendorId: sanitizedVendorId, modelId: sanitizedModelId) {
            let nextCacheVendor: UInt32? = isBuiltin ? cachedVendorId : sanitizedVendorId
            let nextCacheModel: UInt32? = isBuiltin ? cachedModelId : sanitizedModelId
            return (sanitizedVendorId, sanitizedModelId, nextCacheVendor, nextCacheModel)
        }
        if !isBuiltin,
           isTrackedDisabled,
           let cVendor = cachedVendorId,
           let cModel = cachedModelId,
           isValidCacheableEdid(vendorId: cVendor, modelId: cModel) {
            return (cVendor, cModel, cVendor, cModel)
        }
        if isActive && !isTrackedDisabled {
            return (sanitizedVendorId, sanitizedModelId, nil, nil)
        }
        return (sanitizedVendorId, sanitizedModelId, cachedVendorId, cachedModelId)
    }

    /// 区分真实物理显示器与虚拟占位屏 / AirPlay / Sidecar 无线投屏（纯函数，可单元测试）
    static func classifyDisplayFlags(
        isBuiltin: Bool,
        isVirtualDeviceFlag: Bool,
        isAirPlayFlag: Bool,
        isDfrFlag: Bool,
        hasIODisplayLocation: Bool,
        vendorId: UInt32,
        modelId: UInt32
    ) -> (isVirtual: Bool, isAirPlay: Bool) {
        if isBuiltin {
            return (isVirtual: false, isAirPlay: false)
        }
        let isAirPlay = isAirPlayFlag
        let appleVendorId: UInt32 = 0x610
        let hasRealThirdPartyEdid = vendorId != 0
            && vendorId != unknownVendorFourCC
            && vendorId != appleVendorId
            && modelId != virtualModelFourCC
        let isVirtual = isDfrFlag
            || vendorId == unknownVendorFourCC
            || modelId == virtualModelFourCC
            || (isVirtualDeviceFlag && !hasRealThirdPartyEdid)
            || (!isAirPlay && !hasIODisplayLocation && vendorId == 0 && modelId == 0)
        return (isVirtual: isVirtual, isAirPlay: isAirPlay)
    }

    /// 防止用户关闭最后一台激活中的真实物理显示器导致全黑无法操作
    static func canDisable(displayId: CGDirectDisplayID, among displays: [SystemDisplayInfo]) -> Bool {
        let activeDisplays = displays.filter(\.isActive)
        guard let target = activeDisplays.first(where: { $0.id == displayId }) else {
            return false
        }
        if target.isPhysical {
            return activeDisplays.contains { $0.id != displayId && $0.isPhysical }
        }
        return activeDisplays.count > 1
    }

    /// 断开全部真实物理外接屏（忽略虚拟占位屏与 AirPlay/Sidecar）且未合盖、未重建拓扑时，是否应触发内置屏/物理屏自动恢复
    static func shouldAutoRecoverHeadless(
        displays: [SystemDisplayInfo],
        isTopologyRebuildBusy: Bool,
        isClamshellClosed: Bool = false,
        knownBuiltinIds: Set<CGDirectDisplayID> = []
    ) -> Bool {
        guard !isTopologyRebuildBusy, !isClamshellClosed else { return false }

        let hasActivePhysicalExternal = displays.contains { $0.isPhysicalExternal && $0.isActive }
        let hasActiveBuiltin = displays.contains { $0.isBuiltin && $0.isActive }

        // 规则 1（MacBook 内置屏防黑核心规则）：
        // 存在未激活的内置屏（或在当前快照中临时缺失但已知内置屏 ID），只要没有任何活跃的真实物理外接屏，立即触发恢复。
        let hasInactiveBuiltin = displays.contains { $0.isBuiltin && !$0.isActive }
            || (!hasActiveBuiltin && knownBuiltinIds.contains { $0 != 0 })
        if hasInactiveBuiltin && !hasActivePhysicalExternal {
            return true
        }

        // 规则 2（无内置屏桌面机型兜底）：
        // 不存在任何活跃的真实物理屏，但存在未激活的物理外接屏时触发恢复。
        if !hasActiveBuiltin && !hasActivePhysicalExternal
            && displays.contains(where: { $0.isPhysicalExternal && !$0.isActive }) {
            return true
        }

        return false
    }

    /// 无活跃真实物理屏时按优先级收集待恢复的物理显示器 ID（严格排除虚拟屏与 AirPlay/Sidecar，去重）：
    /// 1. `displays` 中未激活的内置屏；
    /// 2. `knownBuiltinIds` 中尚未出现且未激活的内置屏；
    /// 3. `trackedDisabledIds` 中在线的未激活物理屏；
    /// 4. 其余在线的未激活物理屏；
    /// 5. `trackedDisabledIds` 中离线的未激活物理屏（兜底）。
    static func headlessRecoveryTargets(
        displays: [SystemDisplayInfo],
        trackedDisabledIds: Set<CGDirectDisplayID>,
        knownBuiltinIds: Set<CGDirectDisplayID> = []
    ) -> [CGDirectDisplayID] {
        guard !displays.contains(where: { ($0.isBuiltin || $0.isPhysicalExternal) && $0.isActive }) else {
            return []
        }

        var seen = Set<CGDirectDisplayID>()
        var targets: [CGDirectDisplayID] = []

        func appendUnique(_ id: CGDirectDisplayID) {
            guard id != 0, !seen.contains(id) else { return }
            seen.insert(id)
            targets.append(id)
        }

        // 1. 优先恢复 displays 中所有未激活的内置屏（即使 trackedDisabledIds 曾被清空也能自愈点亮）
        for display in displays where display.isBuiltin && !display.isActive {
            appendUnique(display.id)
        }

        // 2. 补充 knownBuiltinIds 中尚未在 displays 出现（且未活跃）的内置屏 ID
        let activeDisplayIds = Set(displays.filter(\.isActive).map(\.id))
        for id in knownBuiltinIds.sorted() where !activeDisplayIds.contains(id) {
            appendUnique(id)
        }

        // 3. trackedDisabledIds 中在线且未激活的真实物理屏（在线屏优先于已离线外接屏）
        let inactiveOnlinePhysicalIds = Set(
            displays.filter { $0.isPhysical && $0.isOnline && !$0.isActive }.map(\.id)
        )
        for id in trackedDisabledIds.sorted() where inactiveOnlinePhysicalIds.contains(id) {
            appendUnique(id)
        }

        // 4. 其余在线但未激活的真实物理屏
        for display in displays where display.isPhysical && display.isOnline && !display.isActive {
            appendUnique(display.id)
        }

        // 5. trackedDisabledIds 中离线但未激活的真实物理屏（兼容已拔出/休眠外接屏兜底）
        let inactiveOfflinePhysicalIds = Set(
            displays.filter { $0.isPhysical && !$0.isOnline && !$0.isActive }.map(\.id)
        )
        for id in trackedDisabledIds.sorted() where inactiveOfflinePhysicalIds.contains(id) {
            appendUnique(id)
        }

        return targets
    }

    /// 过滤 `CGSGetDisplayList` 返回的未连接空显示管线 / 离线幽灵占位条目：
    /// - 活跃（`isActive`）或物理在线（`isOnline`）的屏幕始终保留；
    /// - 由本应用软关闭并记录在 `trackedDisabledIds` 中的屏幕始终保留（以便随时恢复）；
    /// - 内置屏仅在未合盖（`!isClamshellClosed`）时保留离线条目（兼容外部工具软关闭内屏与拔线防全黑自愈）；
    /// - 既不活跃、又不在线、又非内置屏、且非本应用软关闭的空端口 / 离线占位条目一律过滤（如 Mac mini 未插线的显示管线）。
    static func shouldIncludeDisplay(
        isBuiltin: Bool,
        isActive: Bool,
        isOnline: Bool,
        isTrackedDisabled: Bool,
        isClamshellClosed: Bool
    ) -> Bool {
        if isActive || isOnline || isTrackedDisabled {
            return true
        }
        if isBuiltin {
            return !isClamshellClosed
        }
        return false
    }

    /// 是否允许调用 `CGRestorePermanentDisplayConfiguration()` 撤销全局会话级配置：
    /// 必须同时满足「未合盖」且「全机当前无任何活跃真实物理屏」，杜绝在外接屏仍亮着时误重置其他工具的 `.forSession` 临时显示设置。
    static func shouldFallbackToRestorePermanentConfig(
        clamshellClosed: Bool,
        hasLiveActivePhysicalDisplay: Bool
    ) -> Bool {
        !clamshellClosed && !hasLiveActivePhysicalDisplay
    }

    /// 按各 ID 实时活跃状态精确剔除已点亮的受追踪屏幕，保留仍处于关闭/离线态的其余屏幕记录（替代粗暴 `removeAll()`）。
    static func prunedTrackedDisabledIds(
        _ trackedDisabledIds: Set<CGDirectDisplayID>,
        isActive: (CGDirectDisplayID) -> Bool
    ) -> Set<CGDirectDisplayID> {
        trackedDisabledIds.filter { !isActive($0) }
    }

    /// 内置屏排在最前或主屏优先：内置屏 → 主屏 → 其他外接屏（按 ID 稳定排序）
    static func sorted(_ displays: [SystemDisplayInfo]) -> [SystemDisplayInfo] {
        displays.sorted { lhs, rhs in
            if lhs.isBuiltin != rhs.isBuiltin {
                return lhs.isBuiltin
            }
            if lhs.isMain != rhs.isMain {
                return lhs.isMain
            }
            return lhs.id < rhs.id
        }
    }
}

/// 物理屏幕与用户自定义显示器配置的双向映射（纯函数，可单元测试）。
///
/// **硬门禁**：只有 EDID 白名单内的智能显示器（`SystemDisplayInfo.isSmartMonitor`）才可能参与任何绑定；
/// 普通外接屏（如 `0x61A9:0x27B2` Redmi 2K）永远不会被任何 `MonitorProfile` 劫持。
///
/// 1. `linkedDisplayUUID` 非空：仅精确匹配 UUID 相同的在线智能屏；找不到即视为该显示器**物理未连接本机**，
///    绝不回退到 `linkedDisplayId` / 刷新率 / 顺序兜底而误绑到其他屏幕；
/// 2. 旧版 / 未绑定（`linkedDisplayUUID == nil`）：
///    2a. 匹配 `linkedDisplayId`（仅限未被占用的智能屏）；
///    2b. 仅当 `linkedDisplayId == nil`：自定义名称中的唯一刷新率与未占用智能屏唯一 `refreshRateHz` 精准配对；
///    2c. 仅当 `linkedDisplayId == nil`：活跃优先 → 主屏优先 → DisplayID 稳定顺序一一兜底。
enum DisplayIdentityMapper {
    struct MonitorEntry: Equatable {
        let monitorId: UUID
        let displayName: String
        let linkedDisplayId: UInt32?
        let linkedDisplayUUID: String?
        let isOnline: Bool
        let manualDisplayOverride: Bool

        init(
            monitorId: UUID,
            displayName: String,
            linkedDisplayId: UInt32? = nil,
            isOnline: Bool = true,
            linkedDisplayUUID: String? = nil,
            manualDisplayOverride: Bool = false
        ) {
            self.monitorId = monitorId
            self.displayName = displayName
            self.linkedDisplayId = linkedDisplayId
            self.isOnline = isOnline
            self.linkedDisplayUUID = DisplayIdentityMapper.normalizeUUID(linkedDisplayUUID)
            self.manualDisplayOverride = manualDisplayOverride
        }
    }

    struct Mapping: Equatable {
        let monitorIdByDisplayId: [CGDirectDisplayID: UUID]
        let displayIdByMonitorId: [UUID: CGDirectDisplayID]
    }

    enum OrientationHint: Equatable, Sendable {
        case portrait
        case landscape
    }

    /// 从自定义显示器名称中提取明确的方向提示（竖屏 / 横屏）；同时出现或均未出现时返回 nil。
    static func extractOrientationHint(from name: String) -> OrientationHint? {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let lower = trimmed.lowercased()
        let portraitKeywords = ["竖屏", "竖向", "纵向", "竖放", "portrait", "vertical"]
        let landscapeKeywords = ["横屏", "横向", "横放", "landscape", "horizontal"]
        let hasPortrait = trimmed == "竖" || portraitKeywords.contains { lower.contains($0) }
        let hasLandscape = trimmed == "横" || landscapeKeywords.contains { lower.contains($0) }
        if hasPortrait == hasLandscape {
            return nil
        }
        return hasPortrait ? .portrait : .landscape
    }

    private static let hzPattern = try? NSRegularExpression(
        pattern: #"(?:^|[^0-9])([0-9]{2,3})\s*[hH][zZ](?:$|[^A-Za-z0-9])"#,
        options: []
    )

    /// 判定显示器标识键是否为全零/空串等非法幽灵键（纯函数，与 Windows 侧 1:1 对齐）。
    static func isInvalidDisplayKey(_ raw: String) -> Bool {
        var normalized = raw.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        if normalized.hasPrefix("{") && normalized.hasSuffix("}") && normalized.count >= 2 {
            normalized = String(normalized.dropFirst().dropLast())
                .trimmingCharacters(in: .whitespacesAndNewlines)
        }
        if normalized.isEmpty { return true }
        return normalized == "00000000-0000-0000-0000-000000000000"
            || normalized == "0000:0000:00000000"
    }

    /// 规范化 UUID（去空白 + 大写）；空串或全零幽灵 UUID 返回 nil（回退至 EDID 键）
    static func normalizeUUID(_ raw: String?) -> String? {
        guard let trimmed = raw?.trimmingCharacters(in: .whitespacesAndNewlines).uppercased(),
              !trimmed.isEmpty,
              !isInvalidDisplayKey(trimmed) else { return nil }
        return trimmed
    }

    /// 从自定义显示器名称中提取唯一明确的刷新率数字（例如 `"Redmi G Pro 27U 160hz"` -> `160`）。
    /// 若名称不含刷新率或出现多个不同刷新率，返回 nil。
    static func extractRefreshRateHz(from name: String) -> Int? {
        guard let regex = hzPattern else { return nil }
        let range = NSRange(name.startIndex..<name.endIndex, in: name)
        let matches = regex.matches(in: name, options: [], range: range)
        var detected = Set<Int>()
        for match in matches {
            guard match.numberOfRanges > 1,
                  let captureRange = Range(match.range(at: 1), in: name),
                  let hz = Int(name[captureRange]),
                  (24...1000).contains(hz) else {
                continue
            }
            detected.insert(hz)
        }
        return detected.count == 1 ? detected.first : nil
    }

    /// 可参与绑定的智能外接屏
    static func smartExternalDisplays(_ displays: [SystemDisplayInfo]) -> [SystemDisplayInfo] {
        displays.filter { !$0.isBuiltin && $0.isSmartMonitor }
    }

    static func resolvedMonitorMap(
        displays: [SystemDisplayInfo],
        monitors: [MonitorEntry],
        includeInactiveForFallback: Bool = true
    ) -> Mapping {
        let externalDisplays = smartExternalDisplays(displays)
        var monitorIdByDisplayId: [CGDirectDisplayID: UUID] = [:]
        var displayIdByMonitorId: [UUID: CGDirectDisplayID] = [:]
        var claimedDisplayIds = Set<CGDirectDisplayID>()
        var claimedMonitorIds = Set<UUID>()

        func bind(displayId: CGDirectDisplayID, monitorId: UUID) {
            monitorIdByDisplayId[displayId] = monitorId
            displayIdByMonitorId[monitorId] = displayId
            claimedDisplayIds.insert(displayId)
            claimedMonitorIds.insert(monitorId)
        }

        // 1. linkedDisplayUUID 精确匹配；UUID 已设置但无在线智能屏 -> 该显示器未物理连接本机，禁止任何回退
        var uuidPinnedMonitorIds = Set<UUID>()
        for monitor in monitors {
            guard let uuid = DisplayIdentityMapper.normalizeUUID(monitor.linkedDisplayUUID) else { continue }
            uuidPinnedMonitorIds.insert(monitor.monitorId)
            guard !claimedMonitorIds.contains(monitor.monitorId),
                  let display = externalDisplays.first(where: {
                      !claimedDisplayIds.contains($0.id) && $0.displayUUID == uuid
                  }) else {
                continue
            }
            bind(displayId: display.id, monitorId: monitor.monitorId)
        }

        // 2a. 旧版（无 UUID）显式 linkedDisplayId 精确匹配（仅未占用智能屏）
        for monitor in monitors where !uuidPinnedMonitorIds.contains(monitor.monitorId) {
            guard let linkedId = monitor.linkedDisplayId,
                  !claimedDisplayIds.contains(linkedId),
                  !claimedMonitorIds.contains(monitor.monitorId),
                  externalDisplays.contains(where: { $0.id == linkedId }) else {
                continue
            }
            bind(displayId: linkedId, monitorId: monitor.monitorId)
        }

        // 2a-heal. 交叉错绑自愈：若两台已绑定且具明确横/竖屏命名的显示器均与当前物理方向相反，且互换后双双匹配，自动互换映射
        // 若用户通过“互换对应”显式覆盖了绑定（manualDisplayOverride == true），跳过自愈以尊重用户意图
        let displayById = Dictionary(externalDisplays.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        let boundPairs: [(monitor: MonitorEntry, display: SystemDisplayInfo)] = monitors.compactMap { monitor in
            guard !monitor.manualDisplayOverride,
                  let displayId = displayIdByMonitorId[monitor.monitorId],
                  let display = displayById[displayId],
                  display.isActive || (display.width > 0 && display.height > 0) else {
                return nil
            }
            return (monitor, display)
        }
        var healedMonitorIds = Set<UUID>()
        for i in 0..<boundPairs.count {
            let (mA, dA) = boundPairs[i]
            guard !healedMonitorIds.contains(mA.monitorId),
                  let hintA = extractOrientationHint(from: mA.displayName),
                  (hintA == .portrait) != dA.isPortrait else {
                continue
            }
            for j in (i + 1)..<boundPairs.count {
                let (mB, dB) = boundPairs[j]
                guard !healedMonitorIds.contains(mB.monitorId),
                      let hintB = extractOrientationHint(from: mB.displayName),
                      hintA != hintB,
                      (hintB == .portrait) != dB.isPortrait,
                      (hintA == .portrait) == dB.isPortrait,
                      (hintB == .portrait) == dA.isPortrait else {
                    continue
                }
                monitorIdByDisplayId[dB.id] = mA.monitorId
                monitorIdByDisplayId[dA.id] = mB.monitorId
                displayIdByMonitorId[mA.monitorId] = dB.id
                displayIdByMonitorId[mB.monitorId] = dA.id
                healedMonitorIds.insert(mA.monitorId)
                healedMonitorIds.insert(mB.monitorId)
                break
            }
        }

        // 自动匹配候选集：既无 UUID 也无显式 DisplayID 的显示器 + 尚未被占用的智能屏
        let autoCandidates = monitors.filter {
            $0.linkedDisplayId == nil
                && !uuidPinnedMonitorIds.contains($0.monitorId)
                && !claimedMonitorIds.contains($0.monitorId)
        }
        let fallbackDisplaysPool = externalDisplays.filter { display in
            !claimedDisplayIds.contains(display.id) && (includeInactiveForFallback || display.isActive)
        }

        // 2b-orient. 方向感知配对：自定义名称含明确“竖屏/横屏”提示时，优先与物理方向一致的未占用智能屏配对
        let sortDisplays: (SystemDisplayInfo, SystemDisplayInfo) -> Bool = { lhs, rhs in
            if lhs.isActive != rhs.isActive { return lhs.isActive }
            if lhs.isMain != rhs.isMain { return lhs.isMain }
            return lhs.id < rhs.id
        }
        for targetHint in [OrientationHint.portrait, OrientationHint.landscape] {
            let matchingMonitors = autoCandidates.filter {
                !claimedMonitorIds.contains($0.monitorId) && extractOrientationHint(from: $0.displayName) == targetHint
            }
            let matchingDisplays = fallbackDisplaysPool
                .filter { !claimedDisplayIds.contains($0.id) && $0.isPortrait == (targetHint == .portrait) }
                .sorted(by: sortDisplays)
            if !matchingMonitors.isEmpty, matchingMonitors.count == matchingDisplays.count {
                for (display, monitor) in zip(matchingDisplays, matchingMonitors) {
                    bind(displayId: display.id, monitorId: monitor.monitorId)
                }
            }
        }

        // 2b. 智能刷新率感知配对：自定义名称里的唯一 Hz 与未绑定智能屏的唯一 refreshRateHz 精准匹配
        var monitorsByHintHz: [Int: [MonitorEntry]] = [:]
        for monitor in autoCandidates {
            if let hz = extractRefreshRateHz(from: monitor.displayName) {
                monitorsByHintHz[hz, default: []].append(monitor)
            }
        }
        for monitor in autoCandidates {
            guard !claimedMonitorIds.contains(monitor.monitorId),
                  let hz = extractRefreshRateHz(from: monitor.displayName),
                  monitorsByHintHz[hz]?.count == 1 else {
                continue
            }
            let matchingDisplays = fallbackDisplaysPool.filter {
                !claimedDisplayIds.contains($0.id) && $0.refreshRateHz == hz
            }
            if matchingDisplays.count == 1, let matchedDisplay = matchingDisplays.first {
                bind(displayId: matchedDisplay.id, monitorId: monitor.monitorId)
            }
        }

        // 2c. 稳定顺序兜底：活跃优先 → 主屏优先 → DisplayID 升序
        let remainingDisplays = fallbackDisplaysPool
            .filter { !claimedDisplayIds.contains($0.id) }
            .sorted { lhs, rhs in
                if lhs.isActive != rhs.isActive { return lhs.isActive }
                if lhs.isMain != rhs.isMain { return lhs.isMain }
                return lhs.id < rhs.id
            }
        let remainingMonitors = autoCandidates.filter { !claimedMonitorIds.contains($0.monitorId) }

        for (display, monitor) in zip(remainingDisplays, remainingMonitors) {
            bind(displayId: display.id, monitorId: monitor.monitorId)
        }

        return Mapping(
            monitorIdByDisplayId: monitorIdByDisplayId,
            displayIdByMonitorId: displayIdByMonitorId
        )
    }

    /// 解析物理屏幕面向用户的显示标题：若对应到用户配置的显示器且具非空名称则优先展示自定义名称，否则回退系统名称
    static func resolvedDisplayTitle(
        for display: SystemDisplayInfo,
        monitors: [MonitorEntry],
        mapping: Mapping
    ) -> String {
        guard !display.isBuiltin,
              let monitorId = mapping.monitorIdByDisplayId[display.id],
              let monitor = monitors.first(where: { $0.monitorId == monitorId }) else {
            return display.name
        }
        let trimmed = monitor.displayName.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? display.name : trimmed
    }

    /// 当存在 2 台已映射物理屏幕的显示器配置（或恰好 2 台智能外接屏与 2 台配置）时，
    /// 基于当前实际生效的映射关系，返回交叉互换后的显式绑定字典 `[monitorId: newDisplayId]`。
    static func swappedBindings(
        displays: [SystemDisplayInfo],
        monitors: [MonitorEntry]
    ) -> [UUID: CGDirectDisplayID]? {
        let externalDisplays = smartExternalDisplays(displays)
        guard externalDisplays.count >= 2, monitors.count >= 2 else {
            return nil
        }
        let mapping = resolvedMonitorMap(displays: displays, monitors: monitors)
        let mappedPairs: [(monitorId: UUID, displayId: CGDirectDisplayID)] = monitors.compactMap { monitor in
            guard let displayId = mapping.displayIdByMonitorId[monitor.monitorId] else { return nil }
            return (monitor.monitorId, displayId)
        }
        if mappedPairs.count == 2 {
            let first = mappedPairs[0]
            let second = mappedPairs[1]
            guard first.monitorId != second.monitorId, first.displayId != second.displayId else {
                return nil
            }
            return [
                first.monitorId: second.displayId,
                second.monitorId: first.displayId,
            ]
        }
        // 兜底：若恰好 2 台智能外接屏且 2 台配置，其中一台因陈旧 DisplayID 失配、另一台已映射，互换同时自愈绑定
        // （UUID 已固化且未在线的显示器属于"物理未连接"，不参与互换）
        if externalDisplays.count == 2,
           monitors.count == 2,
           mappedPairs.count == 1,
           let mapped = mappedPairs.first,
           let otherMonitor = monitors.first(where: { $0.monitorId != mapped.monitorId }),
           otherMonitor.linkedDisplayUUID == nil,
           let otherDisplay = externalDisplays.first(where: { $0.id != mapped.displayId }) {
            return [
                mapped.monitorId: otherDisplay.id,
                otherMonitor.monitorId: mapped.displayId,
            ]
        }
        return nil
    }

    /// 引导页自动预选：挑选第一块尚未被已保存显示器占用的智能外接屏幕（活跃优先 → 主屏优先 → DisplayID 升序）。
    static func preferredUnboundExternalDisplayId(
        displays: [SystemDisplayInfo],
        existingMonitors: [MonitorEntry],
        excludingMonitorId: UUID? = nil
    ) -> CGDirectDisplayID? {
        let externalDisplays = smartExternalDisplays(displays)
        guard !externalDisplays.isEmpty else { return nil }

        let otherMonitors = existingMonitors.filter { $0.monitorId != excludingMonitorId }
        let claimedUUIDs = Set(otherMonitors.compactMap(\.linkedDisplayUUID))
        let explicitClaimed = Set(otherMonitors.filter { $0.linkedDisplayUUID == nil }.compactMap(\.linkedDisplayId))
        let resolvedClaimed = Set(
            resolvedMonitorMap(displays: displays, monitors: otherMonitors).monitorIdByDisplayId.keys
        )

        let orderedExternal = externalDisplays.sorted { lhs, rhs in
            if lhs.isActive != rhs.isActive { return lhs.isActive }
            if lhs.isMain != rhs.isMain { return lhs.isMain }
            return lhs.id < rhs.id
        }
        func isUUIDClaimed(_ display: SystemDisplayInfo) -> Bool {
            display.displayUUID.map { claimedUUIDs.contains($0) } ?? false
        }

        if let untouched = orderedExternal.first(where: {
            !explicitClaimed.contains($0.id) && !resolvedClaimed.contains($0.id) && !isUUIDClaimed($0)
        }) {
            return untouched.id
        }
        if let notExplicitlyBound = orderedExternal.first(where: {
            !explicitClaimed.contains($0.id) && !isUUIDClaimed($0)
        }) {
            return notExplicitlyBound.id
        }
        return nil
    }
}

/// 根据鼠标所在 macOS 显示器决定亮度键目标（纯函数，可单元测试）
enum DisplayCursorResolver {
    struct MonitorBinding: Equatable {
        let monitorId: UUID
        let linkedDisplayId: UInt32?
        let linkedDisplayUUID: String?
        let isOnline: Bool
        let displayName: String
        let manualDisplayOverride: Bool

        init(
            monitorId: UUID,
            linkedDisplayId: UInt32?,
            isOnline: Bool,
            displayName: String = "",
            linkedDisplayUUID: String? = nil,
            manualDisplayOverride: Bool = false
        ) {
            self.monitorId = monitorId
            self.linkedDisplayId = linkedDisplayId
            self.linkedDisplayUUID = DisplayIdentityMapper.normalizeUUID(linkedDisplayUUID)
            self.isOnline = isOnline
            self.displayName = displayName
            self.manualDisplayOverride = manualDisplayOverride
        }
    }

    /// 光标所在物理屏幕的精细分类，供上层区分内置屏、在线智能屏、离线/未绑定智能屏与普通外接屏
    enum CursorScreenResolution: Equatable {
        case builtin
        case smartMonitor(UUID)
        case offlineOrUnboundSmartMonitor
        case ordinaryExternal
        case unknown
    }

    /// 对光标所在的物理屏幕进行精细分类
    static func classifyScreen(
        atDisplayId displayId: CGDirectDisplayID,
        displays: [SystemDisplayInfo],
        monitors: [MonitorBinding]
    ) -> CursorScreenResolution {
        guard let info = displays.first(where: { $0.id == displayId }) else {
            return .unknown
        }
        if info.isBuiltin {
            return .builtin
        }
        if info.isSmartMonitor {
            if let matchedId = resolveMonitor(atDisplayId: displayId, displays: displays, monitors: monitors) {
                return .smartMonitor(matchedId)
            }
            return .offlineOrUnboundSmartMonitor
        }
        return .ordinaryExternal
    }

    /// 返回应接管亮度键的显示器 ID；返回 nil 表示放行给 macOS 原生亮度调节（如内置屏、普通外接屏或目标离线）。
    static func resolveMonitor(
        atDisplayId displayId: CGDirectDisplayID,
        displays: [SystemDisplayInfo],
        monitors: [MonitorBinding]
    ) -> UUID? {
        // 仅白名单智能显示器才可能被接管；内置屏与普通外接屏始终放行给系统原生调节
        guard let info = displays.first(where: { $0.id == displayId }),
              !info.isBuiltin, info.isSmartMonitor else {
            return nil
        }

        let entries = monitors.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.monitorId,
                displayName: $0.displayName,
                linkedDisplayId: $0.linkedDisplayId,
                isOnline: $0.isOnline,
                linkedDisplayUUID: $0.linkedDisplayUUID,
                manualDisplayOverride: $0.manualDisplayOverride
            )
        }
        let mapping = DisplayIdentityMapper.resolvedMonitorMap(
            displays: displays,
            monitors: entries,
            includeInactiveForFallback: false
        )
        guard let matchedId = mapping.monitorIdByDisplayId[displayId],
              let candidate = monitors.first(where: { $0.monitorId == matchedId }) else {
            return nil
        }
        return candidate.isOnline ? candidate.monitorId : nil
    }
}

/// 键盘亮度键映射纯函数（外接 PC 键盘 F14/F15 与 HID Consumer 亮度事件，可单元测试）
enum BrightnessKeyMapper {
    /// macOS 标准虚拟键码：F14（降亮度）与 F15（升亮度）
    static let keyCodeF14: Int64 = 107
    static let keyCodeF15: Int64 = 113

    /// USB HID Consumer Page (0x0C) 亮度增减 Usage
    static let hidPageConsumer: UInt32 = 0x0C
    static let hidUsageBrightnessUp: UInt32 = 0x006F
    static let hidUsageBrightnessDown: UInt32 = 0x0070

    /// 将 CGEventFlags 提取为 VolumeKeyModifiers（仅保留用户主动按下的修饰键）
    static func extractModifiers(from flags: CGEventFlags) -> VolumeKeyModifiers {
        var modifiers: VolumeKeyModifiers = []
        if flags.contains(.maskAlternate) { modifiers.insert(.option) }
        if flags.contains(.maskShift) { modifiers.insert(.shift) }
        if flags.contains(.maskCommand) { modifiers.insert(.command) }
        if flags.contains(.maskControl) { modifiers.insert(.control) }
        return modifiers
    }

    /// 解码外接 PC/机械键盘发送的 F14/F15 标准键盘事件。
    /// 仅当 keyCode 为 107 (F14) 或 113 (F15) 且不含 Command/Control 时返回对应的亮度事件。
    static func decodeFunctionBrightnessKey(
        keyCode: Int64,
        isDown: Bool,
        isRepeat: Bool,
        modifiers: VolumeKeyModifiers
    ) -> VolumeKeyEvent? {
        let mappedKeyCode: Int32
        switch keyCode {
        case keyCodeF14:
            mappedKeyCode = VolumeKeyEvent.keyBrightnessDown
        case keyCodeF15:
            mappedKeyCode = VolumeKeyEvent.keyBrightnessUp
        default:
            return nil
        }
        guard !modifiers.contains(.command), !modifiers.contains(.control) else {
            return nil
        }
        return VolumeKeyEvent(
            keyCode: mappedKeyCode,
            state: isDown ? .down : .up,
            isRepeat: isDown && isRepeat,
            modifiers: modifiers
        )
    }

    /// 解码 HID Consumer Page (0x0C) 的亮度增减输入值（0x006F 升亮度 / 0x0070 降亮度）。
    static func decodeHIDConsumerBrightness(
        usagePage: UInt32,
        usage: UInt32,
        integerValue: Int,
        modifiers: VolumeKeyModifiers = []
    ) -> VolumeKeyEvent? {
        guard usagePage == hidPageConsumer else { return nil }
        let mappedKeyCode: Int32
        switch usage {
        case hidUsageBrightnessUp:
            mappedKeyCode = VolumeKeyEvent.keyBrightnessUp
        case hidUsageBrightnessDown:
            mappedKeyCode = VolumeKeyEvent.keyBrightnessDown
        default:
            return nil
        }
        return VolumeKeyEvent(
            keyCode: mappedKeyCode,
            state: integerValue != 0 ? .down : .up,
            isRepeat: false,
            modifiers: modifiers
        )
    }
}

/// CGEventTap 与 IOHIDManager 亮度键双向时间窗去重器（纯状态机，默认 40ms 窗口，可单元测试）
struct BrightnessKeyDeduplicator {
    struct KeyAction: Hashable {
        let keyCode: Int32
        let state: VolumeKeyState
    }

    let windowSeconds: TimeInterval
    private var lastCGEventTimestamps: [KeyAction: TimeInterval] = [:]
    private var lastHIDEventTimestamps: [KeyAction: TimeInterval] = [:]

    init(windowSeconds: TimeInterval = 0.040) {
        self.windowSeconds = windowSeconds
    }

    /// 记录 CGEventTap 捕获到的亮度键事件；
    /// 返回 `true` 表示应派发动作，`false` 表示同一按键动作刚在去重窗口内由 IOHID 派发过。
    mutating func recordCGEventAndShouldDispatch(
        keyCode: Int32,
        state: VolumeKeyState,
        isRepeat: Bool,
        at timestamp: TimeInterval
    ) -> Bool {
        let key = KeyAction(keyCode: keyCode, state: state)
        if !isRepeat,
           let hidTime = lastHIDEventTimestamps[key],
           timestamp >= hidTime,
           (timestamp - hidTime) <= windowSeconds {
            lastHIDEventTimestamps.removeValue(forKey: key)
            return false
        }
        lastCGEventTimestamps[key] = timestamp
        return true
    }

    /// 判定 IOHID 捕获到的亮度键事件是否应处理；
    /// 返回 `false` 表示同一按键动作刚在去重窗口内由 CGEventTap 处理过，应直接忽略。
    mutating func shouldAcceptHIDEvent(
        keyCode: Int32,
        state: VolumeKeyState,
        at timestamp: TimeInterval
    ) -> Bool {
        let key = KeyAction(keyCode: keyCode, state: state)
        if let cgTime = lastCGEventTimestamps[key],
           timestamp >= cgTime,
           (timestamp - cgTime) <= windowSeconds {
            lastCGEventTimestamps.removeValue(forKey: key)
            return false
        }
        lastHIDEventTimestamps[key] = timestamp
        return true
    }

    mutating func reset() {
        lastCGEventTimestamps.removeAll()
        lastHIDEventTimestamps.removeAll()
    }
}

/// 单次独立显示事务的恢复尝试记录（供上层重试与诊断日志观测）
struct DisplayRecoveryAttempt: Equatable {
    let displayId: CGDirectDisplayID
    let isBuiltin: Bool
    let scopeLabel: String            // "forSession" | "permanently"
    let configureStatus: Int32        // CGError.rawValue
    let commitStatus: Int32           // CGError.rawValue
    let isActiveAfterCommit: Bool
}

/// 防全黑自动恢复执行报告
struct HeadlessRecoveryReport: Equatable {
    let targets: [CGDirectDisplayID]
    let attempts: [DisplayRecoveryAttempt]
    let activatedDisplayId: CGDirectDisplayID?
    var succeeded: Bool { activatedDisplayId != nil }
}

/// CoreGraphics 显示模式候选摘要（纯值类型，供 `DisplayModeSelectionPolicy` 单元测试）。
struct DisplayModeCandidate: Equatable, Sendable {
    let index: Int
    let width: Int
    let height: Int
    let pixelWidth: Int
    let pixelHeight: Int
    let refreshRate: Double
    let isUsableForDesktopGUI: Bool
}

/// 面向 GPUI Inspector 的精简去重显示模式快照（纯 Core 值类型，可单元测试与 JSON 编码）。
struct DisplayModeOptionSnapshot: Codable, Equatable, Sendable {
    let id: UInt32
    let w: Int
    let h: Int
    let pxW: Int
    let pxH: Int
    let hidpi: Bool
    let rates: [Int]
    let active: Bool

    static func packId(width: Int, height: Int, hidpi: Bool) -> UInt32 {
        let wPart = UInt32(max(0, min(0x7FFF, width)))
        let hPart = UInt32(max(0, min(0x7FFF, height)))
        return (wPart << 16) | (hPart << 1) | (hidpi ? 1 : 0)
    }

    static func unpackId(_ id: UInt32) -> (width: Int, height: Int, hidpi: Bool) {
        let w = Int((id >> 16) & 0x7FFF)
        let h = Int((id >> 1) & 0x7FFF)
        let hidpi = (id & 1) != 0
        return (w, h, hidpi)
    }
}

/// 逻辑分辨率 / HiDPI / 刷新率托管的模式选择与精选策略（纯函数，可单元测试）：
/// 1. 自动按 `effectiveRotationDegrees` 对齐目标宽高奇偶性；
/// 2. 精确匹配 `(orientedW, orientedH)`（缺失且提供了像素尺寸时回退匹配像素尺寸）；
/// 3. 严格优先匹配 `preferHiDPI`（未指定时默认偏好 HiDPI 2x > 缩放 > 1x，不可用时优雅回退）；
/// 4. 若指定 `targetRefreshRateHz > 0`：优先精确匹配 `±1.0 Hz`，若当前线缆/带宽不可用则自动降级至同桶最高可用刷新率（绝不静默回落 60Hz 或 1080p）。
enum DisplayModeSelectionPolicy {
    static func hidpiRank(logicalW: Int, logicalH: Int, pixelW: Int, pixelH: Int) -> Int {
        if pixelW >= logicalW * 2 && pixelH >= logicalH * 2 {
            return 2
        }
        if pixelW > logicalW || pixelH > logicalH {
            return 1
        }
        return 0
    }

    private static func hidpiRank(_ c: DisplayModeCandidate) -> Int {
        hidpiRank(logicalW: c.width, logicalH: c.height, pixelW: c.pixelWidth, pixelH: c.pixelHeight)
    }

    private static func normalizedRefresh(_ rate: Double) -> Double {
        (rate.isFinite && rate > 0) ? rate : 0.0
    }

    static func selectBestModeIndex(
        from candidates: [DisplayModeCandidate],
        targetLogicalWidth: Int,
        targetLogicalHeight: Int,
        effectiveRotationDegrees: Int? = nil,
        targetPixelWidth: Int? = nil,
        targetPixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        targetRefreshRateHz: Int? = nil
    ) -> Int? {
        guard targetLogicalWidth > 0, targetLogicalHeight > 0 else { return nil }
        let usable = candidates.filter { $0.isUsableForDesktopGUI && $0.width > 0 && $0.height > 0 }
        guard !usable.isEmpty else { return nil }

        let (orientedW, orientedH): (Int, Int) = {
            guard let rot = effectiveRotationDegrees else {
                return (targetLogicalWidth, targetLogicalHeight)
            }
            return PeerRememberedOrigin.alignedDimensions(
                targetLogicalWidth,
                targetLogicalHeight,
                forRotation: rot
            )
        }()

        let orientedPx: (Int, Int)? = {
            guard let pw = targetPixelWidth, let ph = targetPixelHeight, pw > 0, ph > 0 else {
                return nil
            }
            if let rot = effectiveRotationDegrees {
                return PeerRememberedOrigin.alignedDimensions(pw, ph, forRotation: rot)
            }
            return (pw, ph)
        }()

        var matching = usable.filter { $0.width == orientedW && $0.height == orientedH }
        if matching.isEmpty, let px = orientedPx {
            matching = usable.filter { $0.pixelWidth == px.0 && $0.pixelHeight == px.1 }
        }
        guard !matching.isEmpty else { return nil }

        // HiDPI preference bucket selection:
        // - preferHiDPI == false: strictly prefer 1x (rank == 0), falling back to lowest available rank.
        // - preferHiDPI == true or nil: prefer highest available HiDPI rank (2 > 1 > 0).
        let wantHiDPI = preferHiDPI ?? true
        let hidpiBucket: [DisplayModeCandidate]
        if wantHiDPI {
            let maxRank = matching.map(hidpiRank).max() ?? 0
            hidpiBucket = matching.filter { hidpiRank($0) == maxRank }
        } else {
            let minRank = matching.map(hidpiRank).min() ?? 0
            hidpiBucket = matching.filter { hidpiRank($0) == minRank }
        }

        // If exact targetPixelWidth/Height matches inside the chosen HiDPI bucket, prefer it.
        let pixelPreferredBucket: [DisplayModeCandidate] = {
            guard let px = orientedPx else { return hidpiBucket }
            let exactPx = hidpiBucket.filter { $0.pixelWidth == px.0 && $0.pixelHeight == px.1 }
            return exactPx.isEmpty ? hidpiBucket : exactPx
        }()

        // Refresh rate matching:
        // If targetRefreshRateHz > 0, prefer exact match within ±1.0 Hz; otherwise fall back to highest available Hz in bucket.
        if let targetHz = targetRefreshRateHz, targetHz > 0 {
            let targetDouble = Double(targetHz)
            let exactRateMatches = pixelPreferredBucket.filter {
                let r = normalizedRefresh($0.refreshRate)
                return r > 0.5 && abs(r - targetDouble) <= 1.0
            }
            if !exactRateMatches.isEmpty {
                let bestExact = exactRateMatches.max { lhs, rhs in
                    let lDiff = abs(normalizedRefresh(lhs.refreshRate) - targetDouble)
                    let rDiff = abs(normalizedRefresh(rhs.refreshRate) - targetDouble)
                    if abs(lDiff - rDiff) > 0.01 { return lDiff > rDiff }

                    let lPixels = lhs.pixelWidth * lhs.pixelHeight
                    let rPixels = rhs.pixelWidth * rhs.pixelHeight
                    if lPixels != rPixels { return lPixels < rPixels }

                    return lhs.index > rhs.index
                }
                return bestExact?.index
            }
        }

        let best = pixelPreferredBucket.max { lhs, rhs in
            let lRate = normalizedRefresh(lhs.refreshRate)
            let rRate = normalizedRefresh(rhs.refreshRate)
            if abs(lRate - rRate) > 0.01 { return lRate < rRate }

            let lPixels = lhs.pixelWidth * lhs.pixelHeight
            let rPixels = rhs.pixelWidth * rhs.pixelHeight
            if lPixels != rPixels { return lPixels < rPixels }

            return lhs.index > rhs.index
        }
        return best?.index
    }

    /// 为 2K/4K 外接屏挑选最优默认桌面模式，彻底杜绝初次补种或回切时塌缩到 1920×1080 非 HiDPI：
    /// - 4K/2K 面板优先 `2560×1440`（竖屏自动转置为 `1440×2560`）HiDPI + 最高刷新率；
    /// - 若无 `2560×1440`，优先非塌缩 HiDPI 模式或 `>= 2560` 原生模式；
    /// - 原生 1080p 及以下面板回退至最大可用逻辑面积 + 最高刷新率。
    static func selectOptimalDefaultMode(
        from candidates: [DisplayModeCandidate],
        effectiveRotationDegrees: Int = 0
    ) -> Int? {
        let usable = candidates.filter { $0.isUsableForDesktopGUI && $0.width > 0 && $0.height > 0 }
        guard !usable.isEmpty else { return nil }

        let wantPortrait = PeerRememberedOrigin.isPortraitRotation(effectiveRotationDegrees)
        let orientedPool = usable.filter { ($0.height > $0.width) == wantPortrait }
        let pool = orientedPool.isEmpty ? usable : orientedPool

        let maxPanelPx = usable.map { max($0.pixelWidth, $0.pixelHeight) }.max() ?? 0
        if maxPanelPx >= 2560 {
            if let qhdIdx = selectBestModeIndex(
                from: pool,
                targetLogicalWidth: 2560,
                targetLogicalHeight: 1440,
                effectiveRotationDegrees: effectiveRotationDegrees,
                preferHiDPI: true
            ) {
                return qhdIdx
            }

            // Reject collapsed non-HiDPI <= 1920x1080 modes on >= 2K/4K panels.
            let nonCollapsed = pool.filter { c in
                let is1080OrSmaller = max(c.width, c.height) <= 1920 && min(c.width, c.height) <= 1080
                return !(is1080OrSmaller && hidpiRank(c) == 0)
            }
            let preferredPool = nonCollapsed.isEmpty ? pool : nonCollapsed
            let hidpiModes = preferredPool.filter { hidpiRank($0) > 0 }
            let rankPool = hidpiModes.isEmpty ? preferredPool : hidpiModes

            // Prefer logical area closest to 2560x1440 (3,686,400), breaking ties by higher HiDPI rank & refresh rate.
            let targetArea = 2560 * 1440
            let best = rankPool.max { lhs, rhs in
                let lDist = abs(lhs.width * lhs.height - targetArea)
                let rDist = abs(rhs.width * rhs.height - targetArea)
                if lDist != rDist { return lDist > rDist }

                let lRank = hidpiRank(lhs)
                let rRank = hidpiRank(rhs)
                if lRank != rRank { return lRank < rRank }

                let lRate = normalizedRefresh(lhs.refreshRate)
                let rRate = normalizedRefresh(rhs.refreshRate)
                if abs(lRate - rRate) > 0.01 { return lRate < rRate }

                return lhs.index > rhs.index
            }
            return best?.index
        }

        let best = pool.max { lhs, rhs in
            let lArea = lhs.width * lhs.height
            let rArea = rhs.width * rhs.height
            if lArea != rArea { return lArea < rArea }

            let lRank = hidpiRank(lhs)
            let rRank = hidpiRank(rhs)
            if lRank != rRank { return lRank < rRank }

            let lRate = normalizedRefresh(lhs.refreshRate)
            let rRate = normalizedRefresh(rhs.refreshRate)
            if abs(lRate - rRate) > 0.01 { return lRate < rRate }

            let lPx = lhs.pixelWidth * lhs.pixelHeight
            let rPx = rhs.pixelWidth * rhs.pixelHeight
            if lPx != rPx { return lPx < rPx }

            return lhs.index > rhs.index
        }
        return best?.index
    }

    /// 将所有 CoreGraphics 模式去重精选为最多 `maxModes`（默认 24）项供 Inspector 使用，始终保留当前激活模式。
    static func curateDisplayModes(
        from candidates: [DisplayModeCandidate],
        activeMode: DisplayModeCandidate?,
        maxModes: Int = 24,
        maxRatesPerMode: Int = 16
    ) -> [DisplayModeOptionSnapshot] {
        let usable = candidates.filter {
            $0.isUsableForDesktopGUI
                && $0.width > 0 && $0.height > 0
                && $0.width <= 0x7FFF && $0.height <= 0x7FFF
        }
        guard !usable.isEmpty else { return [] }

        let filtered: [DisplayModeCandidate] = {
            guard let active = activeMode, active.width > 0, active.height > 0, active.width != active.height else {
                return usable
            }
            let activePortrait = active.height > active.width
            let sameOrient = usable.filter { ($0.height > $0.width) == activePortrait }
            return sameOrient.isEmpty ? usable : sameOrient
        }()

        let activePackedId: UInt32? = activeMode.map {
            let isHi = $0.pixelWidth >= $0.width * 2 && $0.pixelHeight >= $0.height * 2
            return DisplayModeOptionSnapshot.packId(width: $0.width, height: $0.height, hidpi: isHi)
        }

        struct Bucket {
            let id: UInt32
            let w: Int
            let h: Int
            var pxW: Int
            var pxH: Int
            let hidpi: Bool
            var rates: Set<Int>
        }

        var buckets: [UInt32: Bucket] = [:]
        var maxNativePxArea = 0
        func insertCandidate(_ c: DisplayModeCandidate) {
            guard c.width > 0, c.height > 0, c.width <= 0x7FFF, c.height <= 0x7FFF else { return }
            let isHi = c.pixelWidth >= c.width * 2 && c.pixelHeight >= c.height * 2
            let packed = DisplayModeOptionSnapshot.packId(width: c.width, height: c.height, hidpi: isHi)
            let rateInt: Int = (c.refreshRate.isFinite && c.refreshRate >= 1.0 && c.refreshRate <= 65535.0)
                ? Int(c.refreshRate.rounded())
                : 0
            maxNativePxArea = max(maxNativePxArea, c.pixelWidth * c.pixelHeight)

            if var existing = buckets[packed] {
                if c.pixelWidth * c.pixelHeight > existing.pxW * existing.pxH {
                    existing.pxW = c.pixelWidth
                    existing.pxH = c.pixelHeight
                }
                if rateInt > 0 { existing.rates.insert(rateInt) }
                buckets[packed] = existing
            } else {
                var rateSet = Set<Int>()
                if rateInt > 0 { rateSet.insert(rateInt) }
                buckets[packed] = Bucket(
                    id: packed,
                    w: c.width,
                    h: c.height,
                    pxW: c.pixelWidth,
                    pxH: c.pixelHeight,
                    hidpi: isHi,
                    rates: rateSet
                )
            }
        }
        for c in filtered {
            insertCandidate(c)
        }
        if let active = activeMode, let activePackedId, buckets[activePackedId] == nil {
            insertCandidate(active)
        }

        let commonLongEdges: Set<Int> = [3840, 3360, 3200, 3008, 2560, 2304, 2048, 1920, 1728, 1680, 1600, 1512, 1440, 1280]
        var snapshots: [DisplayModeOptionSnapshot] = buckets.values.map { b in
            let sortedRates = Array(b.rates.sorted(by: >).prefix(maxRatesPerMode))
            return DisplayModeOptionSnapshot(
                id: b.id,
                w: b.w,
                h: b.h,
                pxW: b.pxW,
                pxH: b.pxH,
                hidpi: b.hidpi,
                rates: sortedRates,
                active: b.id == activePackedId
            )
        }

        if snapshots.count > maxModes {
            func priorityScore(_ s: DisplayModeOptionSnapshot) -> Int {
                var score = 0
                if s.active { score += 10_000 }
                if s.hidpi { score += 500 }
                if s.pxW * s.pxH == maxNativePxArea { score += 300 }
                if commonLongEdges.contains(max(s.w, s.h)) { score += 200 }
                return score
            }
            snapshots.sort { lhs, rhs in
                let ls = priorityScore(lhs)
                let rs = priorityScore(rhs)
                if ls != rs { return ls > rs }
                let la = lhs.w * lhs.h
                let ra = rhs.w * rhs.h
                if la != ra { return la > ra }
                if lhs.hidpi != rhs.hidpi { return lhs.hidpi }
                return lhs.id < rhs.id
            }
            snapshots = Array(snapshots.prefix(maxModes))
        }

        snapshots.sort { lhs, rhs in
            let la = lhs.w * lhs.h
            let ra = rhs.w * rhs.h
            if la != ra { return la > ra }
            if lhs.hidpi != rhs.hidpi { return lhs.hidpi }
            let lpx = lhs.pxW * lhs.pxH
            let rpx = rhs.pxW * rhs.pxH
            if lpx != rpx { return lpx > rpx }
            return lhs.id < rhs.id
        }
        return snapshots
    }
}

/// Pure ObjC runtime lifecycle helper for short-lived `MonitorPanel.framework` (`MPDisplayMgr`) instances.
/// Ensures `CGDisplayReconfiguration` observers are unregistered before release and probes orientation support
/// strictly through class metadata without instantiating `MPDisplayMgr`.
enum MonitorPanelLifecycleHelper {
    private static let monitorPanelLock = NSLock()
    private static var monitorPanelLoaded = false
    private static var monitorPanelHandle: UnsafeMutableRawPointer?

    static func loadMonitorPanelFramework() -> Bool {
        monitorPanelLock.lock()
        defer { monitorPanelLock.unlock() }
        if !monitorPanelLoaded {
            monitorPanelLoaded = true
            monitorPanelHandle = dlopen(
                "/System/Library/PrivateFrameworks/MonitorPanel.framework/MonitorPanel",
                RTLD_LAZY
            )
        }
        return monitorPanelHandle != nil
    }

    @discardableResult
    static func teardownMonitorPanelManager(_ manager: AnyObject) -> Bool {
        guard let cls = object_getClass(manager) else { return false }
        let sel = NSSelectorFromString("_removeNotifications")
        guard let method = class_getInstanceMethod(cls, sel) else { return false }
        typealias RemoveNotificationsFn = @convention(c) (AnyObject, Selector) -> Void
        let imp = unsafeBitCast(method_getImplementation(method), to: RemoveNotificationsFn.self)
        imp(manager, sel)
        return true
    }

    static func supportsMonitorPanelOrientationSelector() -> Bool {
        guard loadMonitorPanelFramework() else { return false }
        guard NSClassFromString("MPDisplayMgr") != nil,
              let mpDisplayClass = NSClassFromString("MPDisplay") else {
            return false
        }
        let setOrientationSel = NSSelectorFromString("setOrientation:")
        return class_getInstanceMethod(mpDisplayClass, setOrientationSel) != nil
    }
}

/// Pure rotation capability decision policy (zero `MPDisplayMgr` instantiation).
enum DisplayRotationCapabilityPolicy {
    static func canRotate(
        displayId: CGDirectDisplayID,
        isBuiltin: Bool,
        isOnline: Bool,
        isActive: Bool,
        isVirtualDisplay: Bool,
        hasAvailableModes: Bool,
        monitorPanelOrientationSupported: Bool
    ) -> Bool {
        displayId != 0
            && !isBuiltin
            && isOnline
            && isActive
            && !isVirtualDisplay
            && hasAvailableModes
            && monitorPanelOrientationSupported
    }
}

/// Detailed result returned by `SystemDisplayManager.restoreDisplayModeDetailed(...)`
/// so callers can detect refresh-rate degradation and schedule bounded retries.
struct DisplayModeRestoreResult: Equatable, Sendable {
    let succeeded: Bool
    let refreshRateDegraded: Bool
    let appliedConfigureOption: CGConfigureOption
    let chosenRefreshRateHz: Double?
    let targetRefreshRateHz: Int?
}

/// Pure refresh-rate degradation guard policy for `restoreDisplayModeDetailed`:
/// when a high-refresh target (e.g. 144Hz) is temporarily unavailable after HPD reconnect,
/// downgrades `.permanently` commits to `.forSession` so WindowServer's persistent config is never polluted.
enum DisplayModeRestorePolicy {
    static func isRefreshRateDegraded(
        targetRefreshRateHz: Int?,
        chosenRefreshRateHz: Double?
    ) -> Bool {
        guard let target = targetRefreshRateHz, target > 0 else {
            return false
        }
        guard let chosen = chosenRefreshRateHz, chosen.isFinite, chosen > 0.5 else {
            return true
        }
        return abs(chosen - Double(target)) > 1.0
    }

    static func effectiveConfigureOption(
        requested: CGConfigureOption,
        targetRefreshRateHz: Int?,
        chosenRefreshRateHz: Double?
    ) -> (option: CGConfigureOption, refreshRateDegraded: Bool) {
        if isRefreshRateDegraded(
            targetRefreshRateHz: targetRefreshRateHz,
            chosenRefreshRateHz: chosenRefreshRateHz
        ) {
            return (.forSession, true)
        }
        return (requested, false)
    }
}

/// Topology- and mode-signature-versioned cache key for display mode enumeration,
/// custody hints, and VRR refresh-rate fallback queries.
public struct DisplayModeCacheKey: Equatable, Hashable, Sendable {
    public var topologyEpoch: UInt64
    public var displayId: CGDirectDisplayID
    public var displayUUID: String
    public var vendorId: UInt32
    public var modelId: UInt32
    public var isActive: Bool
    public var isOnline: Bool
    public var normalizedRotation: Int
    public var width: Int
    public var height: Int
    public var nativePixelWidth: Int
    public var nativePixelHeight: Int
    public var refreshRateMillihz: Int

    public init(
        topologyEpoch: UInt64,
        displayId: CGDirectDisplayID,
        displayUUID: String,
        vendorId: UInt32,
        modelId: UInt32,
        isActive: Bool,
        isOnline: Bool,
        normalizedRotation: Int,
        width: Int,
        height: Int,
        nativePixelWidth: Int,
        nativePixelHeight: Int,
        refreshRateMillihz: Int
    ) {
        self.topologyEpoch = topologyEpoch
        self.displayId = displayId
        self.displayUUID = displayUUID
        self.vendorId = vendorId
        self.modelId = modelId
        self.isActive = isActive
        self.isOnline = isOnline
        self.normalizedRotation = normalizedRotation
        self.width = width
        self.height = height
        self.nativePixelWidth = nativePixelWidth
        self.nativePixelHeight = nativePixelHeight
        self.refreshRateMillihz = refreshRateMillihz
    }
}

/// Low-overhead performance telemetry snapshot for `SystemDisplayManager`
/// rotation capability probing and display mode caching.
public struct DisplayPowerPerfSnapshot: Equatable, Sendable {
    public var canRotateCalls: Int
    public var canRotateCacheHits: Int
    public var canRotateHwProbes: Int
    public var canRotateMainThreadMaxMs: Double
    public var mpDisplayMgrInitCount: Int
    public var mpDisplayMgrInitLastMs: Double
    public var mpDisplayMgrInitMaxMs: Double
    public var modeEnumCalls: Int
    public var modeEnumCacheHits: Int
    public var modeEnumHwCalls: Int
    public var modeEnumHwDurationP50Ms: Double
    public var modeEnumHwDurationP95Ms: Double
    public var modeEnumHwDurationMaxMs: Double
    public var topologyEpoch: UInt64

    public init(
        canRotateCalls: Int = 0,
        canRotateCacheHits: Int = 0,
        canRotateHwProbes: Int = 0,
        canRotateMainThreadMaxMs: Double = 0.0,
        mpDisplayMgrInitCount: Int = 0,
        mpDisplayMgrInitLastMs: Double = 0.0,
        mpDisplayMgrInitMaxMs: Double = 0.0,
        modeEnumCalls: Int = 0,
        modeEnumCacheHits: Int = 0,
        modeEnumHwCalls: Int = 0,
        modeEnumHwDurationP50Ms: Double = 0.0,
        modeEnumHwDurationP95Ms: Double = 0.0,
        modeEnumHwDurationMaxMs: Double = 0.0,
        topologyEpoch: UInt64 = 1
    ) {
        self.canRotateCalls = canRotateCalls
        self.canRotateCacheHits = canRotateCacheHits
        self.canRotateHwProbes = canRotateHwProbes
        self.canRotateMainThreadMaxMs = canRotateMainThreadMaxMs
        self.mpDisplayMgrInitCount = mpDisplayMgrInitCount
        self.mpDisplayMgrInitLastMs = mpDisplayMgrInitLastMs
        self.mpDisplayMgrInitMaxMs = mpDisplayMgrInitMaxMs
        self.modeEnumCalls = modeEnumCalls
        self.modeEnumCacheHits = modeEnumCacheHits
        self.modeEnumHwCalls = modeEnumHwCalls
        self.modeEnumHwDurationP50Ms = modeEnumHwDurationP50Ms
        self.modeEnumHwDurationP95Ms = modeEnumHwDurationP95Ms
        self.modeEnumHwDurationMaxMs = modeEnumHwDurationMaxMs
        self.topologyEpoch = topologyEpoch
    }

    /// Computes counter deltas and active-window latency stats relative to an earlier baseline.
    public func delta(since baseline: DisplayPowerPerfSnapshot) -> DisplayPowerPerfSnapshot {
        let dCanRotateCalls = max(0, canRotateCalls - baseline.canRotateCalls)
        let dCanRotateCacheHits = max(0, canRotateCacheHits - baseline.canRotateCacheHits)
        let dCanRotateHwProbes = max(0, canRotateHwProbes - baseline.canRotateHwProbes)
        let dMpInitCount = max(0, mpDisplayMgrInitCount - baseline.mpDisplayMgrInitCount)
        let dModeEnumCalls = max(0, modeEnumCalls - baseline.modeEnumCalls)
        let dModeEnumCacheHits = max(0, modeEnumCacheHits - baseline.modeEnumCacheHits)
        let dModeEnumHwCalls = max(0, modeEnumHwCalls - baseline.modeEnumHwCalls)
        let dTopologyEpoch = topologyEpoch >= baseline.topologyEpoch
            ? (topologyEpoch - baseline.topologyEpoch)
            : 0
        return DisplayPowerPerfSnapshot(
            canRotateCalls: dCanRotateCalls,
            canRotateCacheHits: dCanRotateCacheHits,
            canRotateHwProbes: dCanRotateHwProbes,
            canRotateMainThreadMaxMs: dCanRotateCalls > 0 ? canRotateMainThreadMaxMs : 0.0,
            mpDisplayMgrInitCount: dMpInitCount,
            mpDisplayMgrInitLastMs: dMpInitCount > 0 ? mpDisplayMgrInitLastMs : 0.0,
            mpDisplayMgrInitMaxMs: dMpInitCount > 0 ? mpDisplayMgrInitMaxMs : 0.0,
            modeEnumCalls: dModeEnumCalls,
            modeEnumCacheHits: dModeEnumCacheHits,
            modeEnumHwCalls: dModeEnumHwCalls,
            modeEnumHwDurationP50Ms: dModeEnumHwCalls > 0 ? modeEnumHwDurationP50Ms : 0.0,
            modeEnumHwDurationP95Ms: dModeEnumHwCalls > 0 ? modeEnumHwDurationP95Ms : 0.0,
            modeEnumHwDurationMaxMs: dModeEnumHwCalls > 0 ? modeEnumHwDurationMaxMs : 0.0,
            topologyEpoch: dTopologyEpoch
        )
    }
}

/// Hardware identity tuple for rotation capability caching (protects against CGDirectDisplayID reuse).
struct DisplayRotationIdentity: Equatable, Hashable, Sendable {
    let displayId: CGDirectDisplayID
    let vendorId: UInt32
    let modelId: UInt32
    let serialNumber: UInt32
}

/// Thread-safe, topology-versioned display capability & mode cache coordinator with bounded telemetry.
/// Used directly by `SystemDisplayManager` and unit-tested deterministically without physical monitors.
final class DisplayCapabilityCacheStore {
    enum RotationLookupResult: Equatable, Sendable {
        case hit(Bool)
        case missNoProbe(Bool)
        case missOptimistic(canRotate: Bool, shouldScheduleProbe: Bool, epoch: UInt64)
    }

    enum RefreshRateLookupResult: Equatable, Sendable {
        case hit(Int?)
        case miss
    }

    private struct RotationCapabilityEntry {
        let epoch: UInt64
        let identity: DisplayRotationIdentity
        let canRotate: Bool
        let isOptimistic: Bool
    }

    private struct InFlightProbeKey: Hashable {
        let displayId: CGDirectDisplayID
        let epoch: UInt64
        let identity: DisplayRotationIdentity
    }

    private static let durationRingCapacity = 256

    private let capabilityCacheLock = NSLock()
    private var topologyEpoch: UInt64 = 1

    private var rotationCapabilityCache: [CGDirectDisplayID: RotationCapabilityEntry] = [:]
    private var inFlightRotationProbes: Set<InFlightProbeKey> = []
    private var curatedModesCache: [CGDirectDisplayID: (key: DisplayModeCacheKey, value: [DisplayModeOptionSnapshot])] = [:]
    private var modeCustodyHintCache: [CGDirectDisplayID: (key: DisplayModeCacheKey, value: DisplayModeCustody)] = [:]
    private var refreshRateCache: [CGDirectDisplayID: (key: DisplayModeCacheKey, value: Int?)] = [:]
    private var panelMaxPixelSizes: [CGDirectDisplayID: (width: Int, height: Int)] = [:]
    private var _onCapabilityCacheUpdated: (() -> Void)?

    // Telemetry state (guarded by capabilityCacheLock)
    private var canRotateCalls: Int = 0
    private var canRotateCacheHits: Int = 0
    private var canRotateHwProbes: Int = 0
    private var canRotateMainThreadMaxMs: Double = 0.0
    private var mpDisplayMgrInitCount: Int = 0
    private var mpDisplayMgrInitLastMs: Double = 0.0
    private var mpDisplayMgrInitMaxMs: Double = 0.0
    private var modeEnumCalls: Int = 0
    private var modeEnumCacheHits: Int = 0
    private var modeEnumHwCalls: Int = 0
    private var modeEnumHwDurationMaxMs: Double = 0.0
    private var modeEnumHwDurationRing: [Double] = [Double](repeating: 0.0, count: durationRingCapacity)
    private var modeEnumHwDurationRingWriteIndex: Int = 0
    private var modeEnumHwDurationRingCount: Int = 0

    var currentTopologyEpoch: UInt64 {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        return topologyEpoch
    }

    var onCapabilityCacheUpdated: (() -> Void)? {
        get {
            capabilityCacheLock.lock()
            defer { capabilityCacheLock.unlock() }
            return _onCapabilityCacheUpdated
        }
        set {
            capabilityCacheLock.lock()
            _onCapabilityCacheUpdated = newValue
            capabilityCacheLock.unlock()
        }
    }

    func invalidate(for displayId: CGDirectDisplayID? = nil, bumpEpoch: Bool = true) {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        if bumpEpoch {
            topologyEpoch &+= 1
        }
        if let id = displayId {
            rotationCapabilityCache.removeValue(forKey: id)
            curatedModesCache.removeValue(forKey: id)
            modeCustodyHintCache.removeValue(forKey: id)
            refreshRateCache.removeValue(forKey: id)
            panelMaxPixelSizes.removeValue(forKey: id)
        } else {
            rotationCapabilityCache.removeAll()
            inFlightRotationProbes.removeAll()
            curatedModesCache.removeAll()
            modeCustodyHintCache.removeAll()
            refreshRateCache.removeAll()
            panelMaxPixelSizes.removeAll()
        }
    }

    func recordCanRotateEarlyReturn() {
        capabilityCacheLock.lock()
        canRotateCalls += 1
        capabilityCacheLock.unlock()
    }

    func recordCanRotateMainThreadDuration(ms: Double) {
        guard ms.isFinite, ms >= 0 else { return }
        capabilityCacheLock.lock()
        if ms > canRotateMainThreadMaxMs {
            canRotateMainThreadMaxMs = ms
        }
        capabilityCacheLock.unlock()
    }

    func recordMpDisplayMgrInit(durationMs: Double) {
        let clamped = (durationMs.isFinite && durationMs >= 0) ? durationMs : 0.0
        capabilityCacheLock.lock()
        mpDisplayMgrInitCount += 1
        mpDisplayMgrInitLastMs = clamped
        if clamped > mpDisplayMgrInitMaxMs {
            mpDisplayMgrInitMaxMs = clamped
        }
        capabilityCacheLock.unlock()
    }

    func beginRotationLookup(
        identity: DisplayRotationIdentity,
        isMonitorPanelAvailable: () -> Bool
    ) -> RotationLookupResult {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        canRotateCalls += 1
        let capturedEpoch = topologyEpoch
        if let cached = rotationCapabilityCache[identity.displayId],
           cached.epoch == capturedEpoch,
           cached.identity == identity {
            canRotateCacheHits += 1
            return .hit(cached.canRotate)
        }

        if !isMonitorPanelAvailable() {
            rotationCapabilityCache[identity.displayId] = RotationCapabilityEntry(
                epoch: capturedEpoch,
                identity: identity,
                canRotate: false,
                isOptimistic: false
            )
            return .missNoProbe(false)
        }

        rotationCapabilityCache[identity.displayId] = RotationCapabilityEntry(
            epoch: capturedEpoch,
            identity: identity,
            canRotate: true,
            isOptimistic: true
        )
        let flightKey = InFlightProbeKey(
            displayId: identity.displayId,
            epoch: capturedEpoch,
            identity: identity
        )
        let inserted = inFlightRotationProbes.insert(flightKey).inserted
        return .missOptimistic(canRotate: true, shouldScheduleProbe: inserted, epoch: capturedEpoch)
    }

    /// Commits a completed background rotation probe result.
    /// Returns `true` ONLY when `topologyEpoch` and cached display identity still match AND
    /// the real probed capability differs from the optimistic cached value (`true`).
    @discardableResult
    func completeRotationProbe(
        identity: DisplayRotationIdentity,
        capturedEpoch: UInt64,
        actualCanRotate: Bool
    ) -> Bool {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        let flightKey = InFlightProbeKey(
            displayId: identity.displayId,
            epoch: capturedEpoch,
            identity: identity
        )
        inFlightRotationProbes.remove(flightKey)
        canRotateHwProbes += 1

        guard topologyEpoch == capturedEpoch else {
            return false
        }
        guard let existing = rotationCapabilityCache[identity.displayId],
              existing.epoch == capturedEpoch,
              existing.identity == identity else {
            return false
        }

        let previousValue = existing.canRotate
        rotationCapabilityCache[identity.displayId] = RotationCapabilityEntry(
            epoch: capturedEpoch,
            identity: identity,
            canRotate: actualCanRotate,
            isOptimistic: false
        )
        return actualCanRotate != previousValue
    }

    func lookupCuratedModes(for key: DisplayModeCacheKey) -> [DisplayModeOptionSnapshot]? {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        modeEnumCalls += 1
        if let entry = curatedModesCache[key.displayId],
           entry.key == key,
           key.topologyEpoch == topologyEpoch {
            modeEnumCacheHits += 1
            return entry.value
        }
        return nil
    }

    func storeCuratedModes(
        _ modes: [DisplayModeOptionSnapshot],
        for key: DisplayModeCacheKey,
        hwDurationMs: Double
    ) {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        recordModeEnumHwSampleLocked(durationMs: hwDurationMs)
        if topologyEpoch == key.topologyEpoch {
            curatedModesCache[key.displayId] = (key: key, value: modes)
        }
    }

    func lookupModeCustodyHint(for key: DisplayModeCacheKey) -> DisplayModeCustody? {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        modeEnumCalls += 1
        if let entry = modeCustodyHintCache[key.displayId],
           entry.key == key,
           key.topologyEpoch == topologyEpoch {
            modeEnumCacheHits += 1
            return entry.value
        }
        return nil
    }

    func storeModeCustodyHint(
        _ custody: DisplayModeCustody,
        for key: DisplayModeCacheKey,
        hwDurationMs: Double
    ) {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        recordModeEnumHwSampleLocked(durationMs: hwDurationMs)
        if topologyEpoch == key.topologyEpoch {
            modeCustodyHintCache[key.displayId] = (key: key, value: custody)
        }
    }

    func lookupRefreshRate(for key: DisplayModeCacheKey) -> RefreshRateLookupResult {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        modeEnumCalls += 1
        if let entry = refreshRateCache[key.displayId],
           entry.key == key,
           key.topologyEpoch == topologyEpoch {
            modeEnumCacheHits += 1
            return .hit(entry.value)
        }
        return .miss
    }

    func storeRefreshRate(
        _ hz: Int?,
        for key: DisplayModeCacheKey,
        hwDurationMs: Double
    ) {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        recordModeEnumHwSampleLocked(durationMs: hwDurationMs)
        if topologyEpoch == key.topologyEpoch {
            refreshRateCache[key.displayId] = (key: key, value: hz)
        }
    }

    func panelMaxPixelSize(for displayId: CGDirectDisplayID) -> (width: Int, height: Int)? {
        capabilityCacheLock.lock()
        defer { capabilityCacheLock.unlock() }
        return panelMaxPixelSizes[displayId]
    }

    func setPanelMaxPixelSize(_ size: (width: Int, height: Int), for displayId: CGDirectDisplayID) {
        capabilityCacheLock.lock()
        panelMaxPixelSizes[displayId] = size
        capabilityCacheLock.unlock()
    }

    func retainPanelMaxPixelSizes(for retainedIds: Set<CGDirectDisplayID>) {
        capabilityCacheLock.lock()
        panelMaxPixelSizes = panelMaxPixelSizes.filter { retainedIds.contains($0.key) }
        capabilityCacheLock.unlock()
    }

    func perfTelemetrySnapshot() -> DisplayPowerPerfSnapshot {
        capabilityCacheLock.lock()
        let count = modeEnumHwDurationRingCount
        var samples: [Double] = []
        if count > 0 {
            samples.reserveCapacity(count)
            for idx in 0..<count {
                samples.append(modeEnumHwDurationRing[idx])
            }
        }
        let snapshot = DisplayPowerPerfSnapshot(
            canRotateCalls: canRotateCalls,
            canRotateCacheHits: canRotateCacheHits,
            canRotateHwProbes: canRotateHwProbes,
            canRotateMainThreadMaxMs: canRotateMainThreadMaxMs,
            mpDisplayMgrInitCount: mpDisplayMgrInitCount,
            mpDisplayMgrInitLastMs: mpDisplayMgrInitLastMs,
            mpDisplayMgrInitMaxMs: mpDisplayMgrInitMaxMs,
            modeEnumCalls: modeEnumCalls,
            modeEnumCacheHits: modeEnumCacheHits,
            modeEnumHwCalls: modeEnumHwCalls,
            modeEnumHwDurationP50Ms: 0.0,
            modeEnumHwDurationP95Ms: 0.0,
            modeEnumHwDurationMaxMs: modeEnumHwDurationMaxMs,
            topologyEpoch: topologyEpoch
        )
        capabilityCacheLock.unlock()

        if samples.isEmpty {
            return snapshot
        }
        samples.sort()
        var completed = snapshot
        completed.modeEnumHwDurationP50Ms = Self.percentile(sorted: samples, p: 0.50)
        completed.modeEnumHwDurationP95Ms = Self.percentile(sorted: samples, p: 0.95)
        return completed
    }

    func resetPerfTelemetry() {
        capabilityCacheLock.lock()
        canRotateCalls = 0
        canRotateCacheHits = 0
        canRotateHwProbes = 0
        canRotateMainThreadMaxMs = 0.0
        mpDisplayMgrInitCount = 0
        mpDisplayMgrInitLastMs = 0.0
        mpDisplayMgrInitMaxMs = 0.0
        modeEnumCalls = 0
        modeEnumCacheHits = 0
        modeEnumHwCalls = 0
        modeEnumHwDurationMaxMs = 0.0
        modeEnumHwDurationRingWriteIndex = 0
        modeEnumHwDurationRingCount = 0
        capabilityCacheLock.unlock()
    }

    private func recordModeEnumHwSampleLocked(durationMs: Double) {
        let clamped = (durationMs.isFinite && durationMs >= 0) ? durationMs : 0.0
        modeEnumHwCalls += 1
        if clamped > modeEnumHwDurationMaxMs {
            modeEnumHwDurationMaxMs = clamped
        }
        modeEnumHwDurationRing[modeEnumHwDurationRingWriteIndex] = clamped
        modeEnumHwDurationRingWriteIndex = (modeEnumHwDurationRingWriteIndex + 1) % Self.durationRingCapacity
        if modeEnumHwDurationRingCount < Self.durationRingCapacity {
            modeEnumHwDurationRingCount += 1
        }
    }

    private static func percentile(sorted: [Double], p: Double) -> Double {
        guard !sorted.isEmpty else { return 0.0 }
        let rank = Int(ceil(p * Double(sorted.count))) - 1
        let idx = min(max(rank, 0), sorted.count - 1)
        return sorted[idx]
    }
}

/// 基于 SkyLight / CoreGraphics 的独立显示器软开关（类似 BetterDisplay 的 Disconnect / Connect，支持外接屏与内置屏）
final class SystemDisplayManager {
    private typealias CGSConfigureDisplayEnabledFn = @convention(c) (
        CGDisplayConfigRef?,
        CGDirectDisplayID,
        Bool
    ) -> CGError

    private typealias CGSGetDisplayListFn = @convention(c) (
        UInt32,
        UnsafeMutablePointer<CGDirectDisplayID>?,
        UnsafeMutablePointer<UInt32>?
    ) -> CGError

    private typealias CoreDisplayInfoFn = @convention(c) (CGDirectDisplayID) -> Unmanaged<CFDictionary>?

    private let configureEnabledFn: CGSConfigureDisplayEnabledFn?
    private let getDisplayListFn: CGSGetDisplayListFn?
    private let coreDisplayInfoFn: CoreDisplayInfoFn?

    /// 缓存屏幕激活时的显示名称（如 "Mi Monitor (1)" / "Mi Monitor (2)"），断连后仍保持可区分的名称
    private var cachedNames: [CGDirectDisplayID: String] = [:]
    /// 缓存屏幕最后一次激活时的旋转角度、刷新率与桌面坐标，软件临时关闭后仍保持横竖屏图标方向、副标题与方位
    private var cachedRotations: [CGDirectDisplayID: Int] = [:]
    private var cachedRefreshRates: [CGDirectDisplayID: Int] = [:]
    private var cachedBounds: [CGDirectDisplayID: CGRect] = [:]
    private var cachedScreenSizesMm: [CGDirectDisplayID: CGSize] = [:]
    private var cachedNativePixelSizes: [CGDirectDisplayID: (width: Int, height: Int)] = [:]
    /// Dedicated serial queue for short-lived on-demand `MonitorPanel.framework` (`MPDisplayMgr`) rotation
    /// operations and background rotation-capability probing (zero persistent `MPDisplayMgr` caching).
    private let monitorPanelQueue = DispatchQueue(label: "com.midisplay.monitorpanel", qos: .utility)
    /// Thread-safe topology-versioned capability/mode cache & low-overhead perf telemetry coordinator.
    private let capabilityCache = DisplayCapabilityCacheStore()
    /// 缓存最近一次观测到的显示器 UUID / 视频链路族 / EDID 厂商型号（软关闭或临时离线时仍可保持智能屏身份）
    private var cachedUUIDs: [CGDirectDisplayID: String] = [:]
    private var cachedTransports: [CGDirectDisplayID: DisplayTransportFamily] = [:]
    private var cachedConfirmedDpDownstream: [CGDirectDisplayID: Bool] = [:]
    private var cachedVendorIds: [CGDirectDisplayID: UInt32] = [:]
    private var cachedModelIds: [CGDirectDisplayID: UInt32] = [:]
    private var cachedSerialNumbers: [CGDirectDisplayID: UInt32] = [:]
    private var cachedManufactureWeeks: [CGDirectDisplayID: Int] = [:]
    private var cachedManufactureYears: [CGDirectDisplayID: Int] = [:]
    /// 记录已观测到的内置显示器 ID（同步落盘），防止重启/更新或极端 macOS 版本软关闭内置屏后 `CGSGetDisplayList` 临时漏返该 ID
    private(set) var knownBuiltinDisplayIds: Set<CGDirectDisplayID> = [] {
        didSet {
            guard knownBuiltinDisplayIds != oldValue else { return }
            if knownBuiltinDisplayIds.isEmpty {
                defaults.removeObject(forKey: Self.knownBuiltinIdsKey)
            } else {
                defaults.set(knownBuiltinDisplayIds.map { Int($0) }.sorted(), forKey: Self.knownBuiltinIdsKey)
            }
        }
    }
    /// 记录被本应用软件关闭过的显示器 ID，避免某些系统版本关闭后不再返回该 ID 时无法再开启
    /// 同步落盘：应用崩溃或被强杀后，下次启动可据此把仍处于关闭状态的屏幕重新打开
    private var trackedDisabledIds: Set<CGDirectDisplayID> = [] {
        didSet {
            guard trackedDisabledIds != oldValue else { return }
            if trackedDisabledIds.isEmpty {
                defaults.removeObject(forKey: Self.trackedDisabledKey)
            } else {
                defaults.set(trackedDisabledIds.map { Int($0) }.sorted(), forKey: Self.trackedDisabledKey)
            }
        }
    }
    private let defaults: UserDefaults
    static let trackedDisabledKey = "MonitorSwitch.softDisabledDisplayIds"
    static let knownBuiltinIdsKey = "MonitorSwitch.knownBuiltinDisplayIds"

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
        let persistedBuiltin = (defaults.array(forKey: Self.knownBuiltinIdsKey) as? [Int]) ?? []
        knownBuiltinDisplayIds = Set(persistedBuiltin.compactMap { CGDirectDisplayID(exactly: $0) }.filter { $0 != 0 })
        let persisted = (defaults.array(forKey: Self.trackedDisabledKey) as? [Int]) ?? []
        trackedDisabledIds = Set(persisted.compactMap { CGDirectDisplayID(exactly: $0) }.filter { $0 != 0 })
        let skyLight = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY)
        let coreGraphics = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY)
        let coreDisplay = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY)

        if let sym = (skyLight.flatMap { dlsym($0, "CGSConfigureDisplayEnabled") })
            ?? (coreGraphics.flatMap { dlsym($0, "CGSConfigureDisplayEnabled") })
            ?? (skyLight.flatMap { dlsym($0, "SLSConfigureDisplayEnabled") }) {
            configureEnabledFn = unsafeBitCast(sym, to: CGSConfigureDisplayEnabledFn.self)
        } else {
            configureEnabledFn = nil
        }

        if let sym = (coreGraphics.flatMap { dlsym($0, "CGSGetDisplayList") })
            ?? (skyLight.flatMap { dlsym($0, "SLSGetDisplayList") }) {
            getDisplayListFn = unsafeBitCast(sym, to: CGSGetDisplayListFn.self)
        } else {
            getDisplayListFn = nil
        }

        let rtldDefault = UnsafeMutableRawPointer(bitPattern: -2)
        if let sym = coreDisplay.flatMap({ dlsym($0, "CoreDisplay_DisplayCreateInfoDictionary") })
            ?? dlsym(rtldDefault, "CoreDisplay_DisplayCreateInfoDictionary") {
            coreDisplayInfoFn = unsafeBitCast(sym, to: CoreDisplayInfoFn.self)
        } else {
            coreDisplayInfoFn = nil
        }
    }

    var isSupported: Bool {
        configureEnabledFn != nil
    }

    /// 枚举所有 macOS 已知显示器（包含已激活、已软关闭和合盖内置屏）
    func listDisplays(screenNames: [CGDirectDisplayID: String] = [:]) -> [SystemDisplayInfo] {
        for (id, name) in screenNames where !name.isEmpty {
            cachedNames[id] = name
        }

        var idSet = Set<CGDirectDisplayID>()
        var orderedIds: [CGDirectDisplayID] = []

        func appendUnique(_ id: CGDirectDisplayID) {
            guard id != 0, !idSet.contains(id) else { return }
            idSet.insert(id)
            orderedIds.append(id)
        }

        // 1. 优先使用 CGSGetDisplayList（能拿到已关闭/合盖的内置屏与外接屏）
        if let getDisplayListFn {
            var buffer = [CGDirectDisplayID](repeating: 0, count: 32)
            var count: UInt32 = 0
            if getDisplayListFn(32, &buffer, &count) == .success {
                for i in 0..<Int(count) {
                    appendUnique(buffer[i])
                }
            }
        }

        // 2. 补充 CGGetOnlineDisplayList
        var onlineCount: UInt32 = 0
        if CGGetOnlineDisplayList(0, nil, &onlineCount) == .success, onlineCount > 0 {
            var onlineIds = [CGDirectDisplayID](repeating: 0, count: Int(onlineCount))
            if CGGetOnlineDisplayList(onlineCount, &onlineIds, &onlineCount) == .success {
                for id in onlineIds.prefix(Int(onlineCount)) {
                    appendUnique(id)
                }
            }
        }

        // 3. 补充由本应用软关闭并记录下来的显示器，确保随时能重新打开
        for disabledId in trackedDisabledIds.sorted() {
            appendUnique(disabledId)
        }

        // 4. 补充本会话已观测到的内置显示器 ID，防止极端系统版本软关闭内置屏后临时不返回该 ID
        for builtinId in knownBuiltinDisplayIds.sorted() {
            appendUnique(builtinId)
        }

        let clamshellClosed = Self.isClamshellClosed()
        var results: [SystemDisplayInfo] = []
        for id in orderedIds {
            let rawBuiltin = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsBuiltin(id))
            let rawActive = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsActive(id))
            let rawOnline = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsOnline(id))
            let rawMain = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsMain(id))

            let isActive = DisplayPowerPolicy.isCGBooleanTrue(rawActive)
            let isOnline = DisplayPowerPolicy.isCGBooleanTrue(rawOnline)
            let isBuiltin = DisplayPowerPolicy.resolveBuiltinIdentity(
                id: id,
                rawCGBuiltin: rawBuiltin,
                isOnline: isOnline,
                isActive: isActive,
                knownBuiltinIds: &knownBuiltinDisplayIds
            )
            if isActive {
                trackedDisabledIds.remove(id)
            }
            let isTrackedDisabled = trackedDisabledIds.contains(id)
            guard DisplayPowerPolicy.shouldIncludeDisplay(
                isBuiltin: isBuiltin,
                isActive: isActive,
                isOnline: isOnline,
                isTrackedDisabled: isTrackedDisabled,
                isClamshellClosed: clamshellClosed
            ) else {
                continue
            }
            let isMain = DisplayPowerPolicy.isCGBooleanTrue(rawMain)
            let width = isActive ? Int(CGDisplayPixelsWide(id)) : 0
            let height = isActive ? Int(CGDisplayPixelsHigh(id)) : 0
            let nativePixelWidth: Int
            let nativePixelHeight: Int
            if isActive {
                let mode = CGDisplayCopyDisplayMode(id)
                var rawNativeW = mode?.pixelWidth ?? width
                var rawNativeH = mode?.pixelHeight ?? height
                if width > 0 && height > 0 && width != height
                    && rawNativeW > 0 && rawNativeH > 0 && rawNativeW != rawNativeH
                    && (width < height) != (rawNativeW < rawNativeH) {
                    swap(&rawNativeW, &rawNativeH)
                }
                if rawNativeW > 0 && rawNativeH > 0 {
                    cachedNativePixelSizes[id] = (rawNativeW, rawNativeH)
                    nativePixelWidth = rawNativeW
                    nativePixelHeight = rawNativeH
                } else if let cachedNative = cachedNativePixelSizes[id] {
                    nativePixelWidth = cachedNative.width
                    nativePixelHeight = cachedNative.height
                } else {
                    nativePixelWidth = width
                    nativePixelHeight = height
                }
            } else if let cachedNative = cachedNativePixelSizes[id] {
                nativePixelWidth = cachedNative.width
                nativePixelHeight = cachedNative.height
            } else {
                nativePixelWidth = 0
                nativePixelHeight = 0
            }
            let sanitizedEdid = DisplayPowerPolicy.sanitizeVendorAndModel(
                rawCGBuiltin: rawBuiltin,
                rawCGActive: rawActive,
                vendorId: CGDisplayVendorNumber(id),
                modelId: CGDisplayModelNumber(id)
            )
            let resolvedEdid = DisplayPowerPolicy.resolveVendorAndModel(
                sanitizedVendorId: sanitizedEdid.vendorId,
                sanitizedModelId: sanitizedEdid.modelId,
                isBuiltin: isBuiltin,
                isActive: isActive,
                isTrackedDisabled: isTrackedDisabled,
                cachedVendorId: cachedVendorIds[id],
                cachedModelId: cachedModelIds[id]
            )
            let vendorId = resolvedEdid.vendorId
            let modelId = resolvedEdid.modelId
            let rawSerial = (rawBuiltin < 0 || rawActive < 0) ? 0 : CGDisplaySerialNumber(id)
            let sanitizedSerial: UInt32 = rawSerial == 0xffff_ffff ? 0 : rawSerial
            let serialNumber: UInt32
            if sanitizedSerial != 0 {
                serialNumber = sanitizedSerial
                if !isBuiltin {
                    cachedSerialNumbers[id] = sanitizedSerial
                }
            } else if !isBuiltin && isTrackedDisabled, let cachedSerial = cachedSerialNumbers[id] {
                serialNumber = cachedSerial
            } else {
                serialNumber = 0
                if isActive && !isTrackedDisabled {
                    cachedSerialNumbers.removeValue(forKey: id)
                }
            }
            if let nextVendor = resolvedEdid.updatedCachedVendorId,
               let nextModel = resolvedEdid.updatedCachedModelId {
                cachedVendorIds[id] = nextVendor
                cachedModelIds[id] = nextModel
            } else {
                cachedVendorIds.removeValue(forKey: id)
                cachedModelIds.removeValue(forKey: id)
            }
            let infoDict = (rawBuiltin < 0 && rawActive < 0) ? nil : copyDisplayInfoDictionary(for: id)
            let flags = DisplayPowerPolicy.classifyDisplayFlags(
                isBuiltin: isBuiltin,
                isVirtualDeviceFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsVirtualDevice"),
                isAirPlayFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsAirPlay"),
                isDfrFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsDFR"),
                hasIODisplayLocation: Self.hasIODisplayLocation(in: infoDict),
                vendorId: vendorId,
                modelId: modelId
            )

            let rotationDegrees: Int
            let refreshRateHz: Int?
            let bounds: CGRect
            if isActive {
                let liveRotation = SystemDisplayInfo.normalizeRotation(CGDisplayRotation(id))
                cachedRotations[id] = liveRotation
                rotationDegrees = liveRotation

                let liveBounds = CGDisplayBounds(id)
                if liveBounds.width > 0 && liveBounds.height > 0 {
                    cachedBounds[id] = liveBounds
                    bounds = liveBounds
                } else {
                    bounds = cachedBounds[id] ?? .zero
                }

                if let liveHz = lookupRefreshRateHz(for: id) {
                    cachedRefreshRates[id] = liveHz
                    refreshRateHz = liveHz
                } else {
                    cachedRefreshRates.removeValue(forKey: id)
                    refreshRateHz = nil
                }
            } else {
                rotationDegrees = cachedRotations[id] ?? SystemDisplayInfo.normalizeRotation(CGDisplayRotation(id))
                refreshRateHz = cachedRefreshRates[id]
                bounds = cachedBounds[id] ?? .zero
            }

            var displayUUID: String?
            var transportFamily: DisplayTransportFamily?
            var isConfirmedDpDownstream = false
            if isActive || isOnline {
                displayUUID = Self.normalizedUUID(from: infoDict) ?? Self.systemUUIDString(for: id)
                if let displayUUID { cachedUUIDs[id] = displayUUID }
                if !isBuiltin {
                    let transportInfo = Self.resolveTransportInfo(infoDict: infoDict)
                    transportFamily = transportInfo.family
                    isConfirmedDpDownstream = transportInfo.confirmedDpDownstream
                    if let transportFamily {
                        cachedTransports[id] = transportFamily
                        cachedConfirmedDpDownstream[id] = isConfirmedDpDownstream
                    } else if isActive {
                        cachedTransports.removeValue(forKey: id)
                        cachedConfirmedDpDownstream[id] = false
                    }
                }
            }
            if displayUUID == nil { displayUUID = cachedUUIDs[id] }
            if !isBuiltin, transportFamily == nil, let dict = infoDict {
                let transportInfo = Self.resolveTransportInfo(infoDict: dict)
                transportFamily = transportInfo.family
                isConfirmedDpDownstream = transportInfo.confirmedDpDownstream
                if let transportFamily {
                    cachedTransports[id] = transportFamily
                    cachedConfirmedDpDownstream[id] = isConfirmedDpDownstream
                }
            }
            if !isBuiltin, !isActive, transportFamily == nil {
                transportFamily = cachedTransports[id]
                isConfirmedDpDownstream = cachedConfirmedDpDownstream[id] ?? false
            }

            let rawWeek = (infoDict?["DisplayWeekManufacture"] as? NSNumber)?.intValue
            let rawYear = (infoDict?["DisplayYearManufacture"] as? NSNumber)?.intValue
            let manufactureWeek: Int?
            if let w = rawWeek, w > 0, w <= 54 {
                cachedManufactureWeeks[id] = w
                manufactureWeek = w
            } else {
                manufactureWeek = cachedManufactureWeeks[id]
            }
            let manufactureYear: Int?
            if let y = rawYear, y >= 1990, y <= 2245 {
                cachedManufactureYears[id] = y
                manufactureYear = y
            } else {
                manufactureYear = cachedManufactureYears[id]
            }

            let screenSizeMm: CGSize
            if isActive || isOnline {
                let liveSizeMm = CGDisplayScreenSize(id)
                if liveSizeMm.width.isFinite, liveSizeMm.height.isFinite,
                   liveSizeMm.width > 0, liveSizeMm.height > 0 {
                    cachedScreenSizesMm[id] = liveSizeMm
                    screenSizeMm = liveSizeMm
                } else {
                    screenSizeMm = cachedScreenSizesMm[id] ?? .zero
                }
            } else {
                screenSizeMm = cachedScreenSizesMm[id] ?? .zero
            }

            let panelMaxSize: (width: Int, height: Int)? = {
                if isActive {
                    if let cached = capabilityCache.panelMaxPixelSize(for: id), cached.width > 0, cached.height > 0 {
                        return cached
                    }
                    if let computed = computePanelMaxPixelSize(for: id) {
                        capabilityCache.setPanelMaxPixelSize(computed, for: id)
                        return computed
                    }
                }
                return capabilityCache.panelMaxPixelSize(for: id)
            }()

            let name = resolveName(for: id, isBuiltin: isBuiltin, screenNames: screenNames, infoDict: infoDict)
            results.append(
                SystemDisplayInfo(
                    id: id,
                    name: name,
                    isBuiltin: isBuiltin,
                    isActive: isActive,
                    isOnline: isOnline,
                    isMain: isMain,
                    width: width,
                    height: height,
                    rotationDegrees: rotationDegrees,
                    refreshRateHz: refreshRateHz,
                    bounds: bounds,
                    isVirtual: flags.isVirtual,
                    isAirPlay: flags.isAirPlay,
                    vendorId: vendorId,
                    modelId: modelId,
                    serialNumber: serialNumber,
                    manufactureWeek: manufactureWeek,
                    manufactureYear: manufactureYear,
                    displayUUID: displayUUID,
                    transportFamily: transportFamily,
                    isConfirmedDpDownstream: isConfirmedDpDownstream,
                    widthMm: Double(screenSizeMm.width),
                    heightMm: Double(screenSizeMm.height),
                    nativePixelWidth: nativePixelWidth,
                    nativePixelHeight: nativePixelHeight,
                    panelMaxPixelWidth: panelMaxSize?.width,
                    panelMaxPixelHeight: panelMaxSize?.height
                )
            )
        }

        let retainedIds = Set(results.map(\.id))
            .union(trackedDisabledIds)
            .union(knownBuiltinDisplayIds)
        cachedNames = cachedNames.filter { retainedIds.contains($0.key) }
        cachedRotations = cachedRotations.filter { retainedIds.contains($0.key) }
        cachedRefreshRates = cachedRefreshRates.filter { retainedIds.contains($0.key) }
        cachedBounds = cachedBounds.filter { retainedIds.contains($0.key) }
        cachedScreenSizesMm = cachedScreenSizesMm.filter { retainedIds.contains($0.key) }
        cachedNativePixelSizes = cachedNativePixelSizes.filter { retainedIds.contains($0.key) }
        capabilityCache.retainPanelMaxPixelSizes(for: retainedIds)
        cachedUUIDs = cachedUUIDs.filter { retainedIds.contains($0.key) }
        cachedTransports = cachedTransports.filter { retainedIds.contains($0.key) }
        cachedConfirmedDpDownstream = cachedConfirmedDpDownstream.filter { retainedIds.contains($0.key) }
        cachedVendorIds = cachedVendorIds.filter { retainedIds.contains($0.key) }
        cachedModelIds = cachedModelIds.filter { retainedIds.contains($0.key) }
        cachedSerialNumbers = cachedSerialNumbers.filter { retainedIds.contains($0.key) }
        cachedManufactureWeeks = cachedManufactureWeeks.filter { retainedIds.contains($0.key) }
        cachedManufactureYears = cachedManufactureYears.filter { retainedIds.contains($0.key) }

        return DisplayPowerPolicy.sorted(results)
    }

    /// 单独开启或关闭指定显示器（使用 .forSession 提交，确保重启后系统一定能恢复全部屏幕）
    @discardableResult
    func setDisplayEnabled(_ displayId: CGDirectDisplayID, enabled: Bool, currentDisplays: [SystemDisplayInfo]) -> Bool {
        guard let configureEnabledFn else {
            AppLogger.shared.error("setDisplayEnabled 失败：SkyLight/CoreGraphics 符号不可用（displayId=\(displayId), enabled=\(enabled)）", category: .displayPower)
            return false
        }
        if !enabled && !DisplayPowerPolicy.canDisable(displayId: displayId, among: currentDisplays) {
            AppLogger.shared.warning("setDisplayEnabled 被防全黑策略拦截：拒绝关闭最后一台活跃物理屏（displayId=\(displayId)）", category: .displayPower)
            return false
        }

        var config: CGDisplayConfigRef?
        let beginStatus = CGBeginDisplayConfiguration(&config)
        guard beginStatus == .success, let config else {
            AppLogger.shared.error("setDisplayEnabled CGBeginDisplayConfiguration 失败: displayId=\(displayId) enabled=\(enabled) status=\(beginStatus.rawValue)", category: .displayPower)
            return false
        }
        let status = configureEnabledFn(config, displayId, enabled)
        guard status == .success else {
            CGCancelDisplayConfiguration(config)
            AppLogger.shared.error("setDisplayEnabled configure 失败: displayId=\(displayId) enabled=\(enabled) status=\(status.rawValue)", category: .displayPower)
            return false
        }
        let committed = CGCompleteDisplayConfiguration(config, .forSession)
        if committed == .success {
            if enabled {
                trackedDisabledIds.remove(displayId)
            } else {
                trackedDisabledIds.insert(displayId)
            }
            invalidateDisplayCaches(for: displayId, bumpEpoch: true)
            AppLogger.shared.info("setDisplayEnabled 成功: displayId=\(displayId) enabled=\(enabled)", category: .displayPower)
            return true
        }
        AppLogger.shared.error("setDisplayEnabled commit 失败: displayId=\(displayId) enabled=\(enabled) status=\(committed.rawValue)", category: .displayPower)
        return false
    }

    /// 探测 MacBook 当前是否处于合盖状态（通过 IOKit 读取 IOPMrootDomain 的 AppleClamshellState）
    static func isClamshellClosed() -> Bool {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"))
        guard service != 0 else { return false }
        defer { IOObjectRelease(service) }
        guard let prop = IORegistryEntryCreateCFProperty(
            service,
            "AppleClamshellState" as CFString,
            kCFAllocatorDefault,
            0
        )?.takeRetainedValue() else {
            return false
        }
        if CFGetTypeID(prop) == CFBooleanGetTypeID() {
            return CFBooleanGetValue((prop as! CFBoolean))
        }
        return (prop as? Bool) ?? false
    }

    /// 防全黑自动恢复：当无任何活跃真实物理屏时，逐个目标使用独立显示事务恢复内置屏或软关闭物理屏
    @MainActor
    @discardableResult
    func recoverFromHeadlessIfNeeded(
        currentDisplays: [SystemDisplayInfo]? = nil,
        allowPermanentBuiltinFallback: Bool = false
    ) async -> Bool {
        await performHeadlessRecovery(
            currentDisplays: currentDisplays,
            allowPermanentBuiltinFallback: allowPermanentBuiltinFallback
        ).succeeded
    }

    /// 执行逐目标独立事务的防全黑恢复，并返回详细可观测结果（供上层调度与诊断日志使用）
    @MainActor
    func performHeadlessRecovery(
        currentDisplays: [SystemDisplayInfo]? = nil,
        allowPermanentBuiltinFallback: Bool = false
    ) async -> HeadlessRecoveryReport {
        let displays = currentDisplays ?? listDisplays()
        for display in displays where display.isBuiltin && display.id != 0 {
            knownBuiltinDisplayIds.insert(display.id)
        }

        let targets = DisplayPowerPolicy.headlessRecoveryTargets(
            displays: displays,
            trackedDisabledIds: trackedDisabledIds,
            knownBuiltinIds: knownBuiltinDisplayIds
        )
        guard let configureEnabledFn, !targets.isEmpty else {
            if configureEnabledFn == nil && !targets.isEmpty {
                AppLogger.shared.error("performHeadlessRecovery 失败：CGSConfigureDisplayEnabled 不可用，targets=\(targets)", category: .displayPower)
            }
            return HeadlessRecoveryReport(targets: targets, attempts: [], activatedDisplayId: nil)
        }

        let clamshellClosed = Self.isClamshellClosed()
        AppLogger.shared.info(
            "performHeadlessRecovery 开始: targets=\(targets) allowPermanent=\(allowPermanentBuiltinFallback) clamshell=\(clamshellClosed ? "closed" : "open")",
            category: .displayPower
        )
        let displayById = Dictionary(displays.map { ($0.id, $0) }, uniquingKeysWith: { first, _ in first })
        var attempts: [DisplayRecoveryAttempt] = []
        var activatedDisplayId: CGDirectDisplayID?

        for id in targets {
            let rawBuiltin = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsBuiltin(id))
            let isBuiltin: Bool
            if let snapshotBuiltin = displayById[id]?.isBuiltin {
                isBuiltin = snapshotBuiltin
            } else if rawBuiltin > 0 {
                isBuiltin = true
            } else if rawBuiltin == 0 {
                isBuiltin = false
            } else {
                isBuiltin = knownBuiltinDisplayIds.contains(id)
            }
            // 合盖状态下绝不对内置屏发起开启事务，且保留 trackedDisabledIds 以便开盖后继续恢复
            if isBuiltin && clamshellClosed {
                AppLogger.shared.info("performHeadlessRecovery 跳过内置屏 id=\(id)：当前处于合盖状态", category: .displayPower)
                continue
            }

            let sessionAttempt = attemptEnableSingleDisplay(
                id,
                isBuiltin: isBuiltin,
                option: .forSession,
                scopeLabel: "forSession",
                configureEnabledFn: configureEnabledFn
            )
            attempts.append(sessionAttempt)
            if sessionAttempt.configureStatus != 0 || sessionAttempt.commitStatus != 0 {
                AppLogger.shared.warning(
                    "performHeadlessRecovery 事务异常: id=\(id) builtin=\(isBuiltin) scope=\(sessionAttempt.scopeLabel) cfg=\(sessionAttempt.configureStatus) commit=\(sessionAttempt.commitStatus) activeAfter=\(sessionAttempt.isActiveAfterCommit)",
                    category: .displayPower
                )
            }

            if sessionAttempt.isActiveAfterCommit {
                trackedDisabledIds.remove(id)
                activatedDisplayId = id
                break
            }
            if let liveActiveId = findLiveActivePhysicalDisplayId(preferBuiltin: isBuiltin) {
                trackedDisabledIds.remove(id)
                trackedDisabledIds.remove(liveActiveId)
                activatedDisplayId = liveActiveId
                break
            }
        }

        // 阶段 2（关键兜底）：当内置屏此前通过 .forSession 被软关闭、拔光外接屏后 WindowServer 切入虚拟占位屏并将内置屏 ID
        // 从活跃表临时摘除（CGDisplayIsActive 返回 -1）时，按单 ID 调用 CGSConfigureDisplayEnabled 可能无法重新挂载内屏。
        // 此时机器已无任何活跃物理屏且未合盖，直接调用公开 API CGRestorePermanentDisplayConfiguration() 撤销全部 .forSession 禁用态，
        // 让 WindowServer 立即按当前物理连接硬件重新挂载并点亮内置屏幕。
        if activatedDisplayId == nil && DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
            clamshellClosed: clamshellClosed,
            hasLiveActivePhysicalDisplay: findLiveActivePhysicalDisplayId(preferBuiltin: false) != nil
        ) {
            let builtinTargetId = targets.first(where: { id in
                displayById[id]?.isBuiltin == true || isKnownOrLiveBuiltin(id)
            }) ?? knownBuiltinDisplayIds.sorted().first

            let anchorId = builtinTargetId ?? targets.first ?? 0
            let anchorIsBuiltin = builtinTargetId != nil
            AppLogger.shared.info(
                "performHeadlessRecovery 阶段 1 未能点亮物理屏，调用 CGRestorePermanentDisplayConfiguration() 撤销会话级禁用态（anchorId=\(anchorId)）",
                category: .displayPower
            )
            CGRestorePermanentDisplayConfiguration()

            var restoredActiveId: CGDirectDisplayID?
            for _ in 0..<4 {
                if let liveId = findLiveActivePhysicalDisplayId(preferBuiltin: anchorIsBuiltin) {
                    restoredActiveId = liveId
                    break
                }
                if Task.isCancelled { break }
                try? await Task.sleep(nanoseconds: 60_000_000)
            }
            if restoredActiveId == nil {
                restoredActiveId = findLiveActivePhysicalDisplayId(preferBuiltin: anchorIsBuiltin)
            }

            attempts.append(
                DisplayRecoveryAttempt(
                    displayId: anchorId,
                    isBuiltin: anchorIsBuiltin,
                    scopeLabel: "restorePermanentConfig",
                    configureStatus: 0,
                    commitStatus: 0,
                    isActiveAfterCommit: restoredActiveId != nil
                )
            )

            if let restoredActiveId {
                let restoredIsBuiltin = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(restoredActiveId))
                if restoredIsBuiltin {
                    knownBuiltinDisplayIds.insert(restoredActiveId)
                }
                pruneActiveFromTrackedDisabled(
                    alsoRemoving: restoredActiveId,
                    clearKnownBuiltins: restoredIsBuiltin
                )
                activatedDisplayId = restoredActiveId
            }
        }

        // 阶段 3：仅当显式允许（第 3 轮起）、未合盖、且实时 CGDisplayIsBuiltin(id) > 0 确认为真实内置屏时，
        // 若 .forSession 与 CGRestorePermanentDisplayConfiguration 仍未点亮（例如第三方工具曾写入持久化禁用），才使用 .permanently 覆盖
        if activatedDisplayId == nil && allowPermanentBuiltinFallback && !clamshellClosed {
            let candidateIds = Set(targets).union(collectSystemKnownDisplayIds()).sorted()
            for id in candidateIds where DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(id)) && !DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id)) {
                let permanentAttempt = attemptEnableSingleDisplay(
                    id,
                    isBuiltin: true,
                    option: .permanently,
                    scopeLabel: "permanently",
                    configureEnabledFn: configureEnabledFn
                )
                attempts.append(permanentAttempt)
                if permanentAttempt.configureStatus != 0 || permanentAttempt.commitStatus != 0 {
                    AppLogger.shared.warning(
                        "performHeadlessRecovery 持久化兜底事务异常: id=\(id) scope=\(permanentAttempt.scopeLabel) cfg=\(permanentAttempt.configureStatus) commit=\(permanentAttempt.commitStatus) activeAfter=\(permanentAttempt.isActiveAfterCommit)",
                        category: .displayPower
                    )
                }

                if permanentAttempt.isActiveAfterCommit {
                    knownBuiltinDisplayIds.insert(id)
                    trackedDisabledIds.remove(id)
                    activatedDisplayId = id
                    break
                }
            }
        }

        if let activatedDisplayId {
            AppLogger.shared.info("performHeadlessRecovery 成功点亮屏幕 id=\(activatedDisplayId)（尝试次数=\(attempts.count)）", category: .displayPower)
        } else {
            AppLogger.shared.warning("performHeadlessRecovery 本轮未点亮任何目标（targets=\(targets), attempts=\(attempts.count)）", category: .displayPower)
        }

        return HeadlessRecoveryReport(
            targets: targets,
            attempts: attempts,
            activatedDisplayId: activatedDisplayId
        )
    }

    /// 在当前 CoreGraphics 活跃显示列表中查找任意真实活跃物理显示器（优先返回内置屏），严格排除虚拟占位屏与 AirPlay/Sidecar
    private func findLiveActivePhysicalDisplayId(preferBuiltin: Bool) -> CGDirectDisplayID? {
        var activeCount: UInt32 = 0
        guard CGGetActiveDisplayList(0, nil, &activeCount) == .success, activeCount > 0 else {
            return nil
        }
        var activeIds = [CGDirectDisplayID](repeating: 0, count: Int(activeCount))
        guard CGGetActiveDisplayList(activeCount, &activeIds, &activeCount) == .success else {
            return nil
        }

        var firstPhysicalExternal: CGDirectDisplayID?
        for id in activeIds.prefix(Int(activeCount)) where id != 0 {
            guard DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id)) else { continue }
            if DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(id)) {
                return id
            }
            let sanitized = DisplayPowerPolicy.sanitizeVendorAndModel(
                rawCGBuiltin: CGDisplayIsBuiltin(id),
                rawCGActive: CGDisplayIsActive(id),
                vendorId: CGDisplayVendorNumber(id),
                modelId: CGDisplayModelNumber(id)
            )
            let infoDict = copyDisplayInfoDictionary(for: id)
            let flags = DisplayPowerPolicy.classifyDisplayFlags(
                isBuiltin: false,
                isVirtualDeviceFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsVirtualDevice"),
                isAirPlayFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsAirPlay"),
                isDfrFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsDFR"),
                hasIODisplayLocation: Self.hasIODisplayLocation(in: infoDict),
                vendorId: sanitized.vendorId,
                modelId: sanitized.modelId
            )
            if !flags.isVirtual && !flags.isAirPlay && firstPhysicalExternal == nil {
                firstPhysicalExternal = id
                if !preferBuiltin {
                    return id
                }
            }
        }
        return firstPhysicalExternal
    }

    private func attemptEnableSingleDisplay(
        _ id: CGDirectDisplayID,
        isBuiltin: Bool,
        option: CGConfigureOption,
        scopeLabel: String,
        configureEnabledFn: CGSConfigureDisplayEnabledFn
    ) -> DisplayRecoveryAttempt {
        var config: CGDisplayConfigRef?
        let beginStatus = CGBeginDisplayConfiguration(&config)
        guard beginStatus == .success, let config else {
            return DisplayRecoveryAttempt(
                displayId: id,
                isBuiltin: isBuiltin,
                scopeLabel: scopeLabel,
                configureStatus: beginStatus.rawValue,
                commitStatus: CGError.cannotComplete.rawValue,
                isActiveAfterCommit: DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id))
            )
        }

        let configureStatus = configureEnabledFn(config, id, true)
        guard configureStatus == .success else {
            CGCancelDisplayConfiguration(config)
            return DisplayRecoveryAttempt(
                displayId: id,
                isBuiltin: isBuiltin,
                scopeLabel: scopeLabel,
                configureStatus: configureStatus.rawValue,
                commitStatus: CGError.cannotComplete.rawValue,
                isActiveAfterCommit: DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id))
            )
        }

        let commitStatus = CGCompleteDisplayConfiguration(config, option)
        let isActiveAfterCommit = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id))
        return DisplayRecoveryAttempt(
            displayId: id,
            isBuiltin: isBuiltin,
            scopeLabel: scopeLabel,
            configureStatus: configureStatus.rawValue,
            commitStatus: commitStatus.rawValue,
            isActiveAfterCommit: isActiveAfterCommit
        )
    }

    /// 输出单行紧凑诊断摘要（供日志与排障使用）
    func diagnosticSnapshotSummary(displays: [SystemDisplayInfo]? = nil) -> String {
        let snapshot = displays ?? listDisplays()
        let clamshellLabel = Self.isClamshellClosed() ? "closed" : "open"
        let displayItems = snapshot.map { d -> String in
            let kind: String
            if d.isBuiltin {
                kind = "builtin"
            } else if d.isAirPlay {
                kind = d.isVirtual ? "ext-airplay-virt" : "ext-airplay"
            } else if d.isVirtual {
                kind = "ext-virtual"
            } else {
                kind = "ext-phys"
            }
            var parts: [String] = [
                kind,
                "active=\(d.isActive ? 1 : 0)",
                "online=\(d.isOnline ? 1 : 0)",
            ]
            if d.width > 0 && d.height > 0 {
                parts.append("\(d.width)x\(d.height)")
            }
            if d.vendorId != 0 || d.modelId != 0 {
                parts.append(String(format: "vendor=0x%x model=0x%x", d.vendorId, d.modelId))
            }
            return "id=\(d.id)(\(parts.joined(separator: " ")))"
        }
        let trackedList = trackedDisabledIds.sorted().map(String.init).joined(separator: ",")
        let builtinList = knownBuiltinDisplayIds.sorted().map(String.init).joined(separator: ",")
        return "clamshell=\(clamshellLabel) displays=[\(displayItems.joined(separator: ", "))] trackedDisabled=[\(trackedList)] knownBuiltin=[\(builtinList)]"
    }

    /// 采集当前系统已知显示器 ID（CGS/SLS 全部已知列表 + CGGetOnlineDisplayList）
    private func collectSystemKnownDisplayIds() -> Set<CGDirectDisplayID> {
        var ids = Set<CGDirectDisplayID>()
        if let getDisplayListFn {
            var buffer = [CGDirectDisplayID](repeating: 0, count: 32)
            var count: UInt32 = 0
            if getDisplayListFn(32, &buffer, &count) == .success {
                for i in 0..<Int(count) where buffer[i] != 0 {
                    ids.insert(buffer[i])
                }
            }
        }
        var onlineCount: UInt32 = 0
        if CGGetOnlineDisplayList(0, nil, &onlineCount) == .success, onlineCount > 0 {
            var onlineIds = [CGDirectDisplayID](repeating: 0, count: Int(onlineCount))
            if CGGetOnlineDisplayList(onlineCount, &onlineIds, &onlineCount) == .success {
                for id in onlineIds.prefix(Int(onlineCount)) where id != 0 {
                    ids.insert(id)
                }
            }
        }
        return ids
    }

    /// 是否仍有由本应用关闭、尚未恢复的显示器
    var hasTrackedDisabledDisplays: Bool { !trackedDisabledIds.isEmpty }

    /// 指定显示器是否处于本应用记录的软关闭集合中
    func isTrackedDisabled(_ displayId: CGDirectDisplayID) -> Bool {
        trackedDisabledIds.contains(displayId)
    }

    private func isKnownOrLiveBuiltin(_ id: CGDirectDisplayID) -> Bool {
        let raw = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsBuiltin(id))
        if raw > 0 { return true }
        if raw == 0 { return false }
        return knownBuiltinDisplayIds.contains(id)
    }

    /// 仅从 `trackedDisabledIds` 中移除当前实测已恢复活跃（`CGDisplayIsActive > 0`）的屏幕，保留仍处于关闭/离线态的其他受追踪屏幕
    private func pruneActiveFromTrackedDisabled(
        alsoRemoving confirmedActiveId: CGDirectDisplayID? = nil,
        clearKnownBuiltins: Bool = false
    ) {
        let builtinIdsToClear = clearKnownBuiltins ? knownBuiltinDisplayIds : []
        let updated = DisplayPowerPolicy.prunedTrackedDisabledIds(trackedDisabledIds) { id in
            id == confirmedActiveId
                || builtinIdsToClear.contains(id)
                || DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id))
        }
        if updated != trackedDisabledIds {
            trackedDisabledIds = updated
        }
    }

    /// 重新打开所有由本应用关闭的显示器。
    /// 应用退出前调用（软关闭只能由本应用恢复，带着黑屏退出会让用户只能注销重登）；
    /// 启动时调用则用于收拾上次崩溃 / 被强杀遗留的黑屏。
    /// - Parameter allowUntrackedHeadlessBuiltinFallback: 仅退出路径传 `true`。当追踪记录意外为空且退出瞬间整机无任何活跃物理屏、未合盖时，兜底唤醒内置屏。
    @discardableResult
    func restoreTrackedDisabled(allowUntrackedHeadlessBuiltinFallback: Bool = false) -> Bool {
        let ids = trackedDisabledIds
        if ids.isEmpty {
            guard allowUntrackedHeadlessBuiltinFallback else { return true }
            let clamshellClosed = Self.isClamshellClosed()
            guard DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
                clamshellClosed: clamshellClosed,
                hasLiveActivePhysicalDisplay: findLiveActivePhysicalDisplayId(preferBuiltin: false) != nil
            ) else {
                return true
            }
            let builtinCandidates = knownBuiltinDisplayIds.union(
                collectSystemKnownDisplayIds().filter { DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin($0)) }
            ).sorted()
            if let configureEnabledFn {
                for id in builtinCandidates where id != 0 {
                    let attempt = attemptEnableSingleDisplay(
                        id,
                        isBuiltin: true,
                        option: .forSession,
                        scopeLabel: "forSession",
                        configureEnabledFn: configureEnabledFn
                    )
                    if attempt.isActiveAfterCommit || findLiveActivePhysicalDisplayId(preferBuiltin: true) != nil {
                        AppLogger.shared.info("restoreTrackedDisabled 退出无记录无头兜底：单目标唤醒成功 id=\(id)", category: .displayPower)
                        return true
                    }
                }
            }
            AppLogger.shared.info("restoreTrackedDisabled 退出无记录无头兜底：调用 CGRestorePermanentDisplayConfiguration()", category: .displayPower)
            CGRestorePermanentDisplayConfiguration()
            usleep(120_000)
            return findLiveActivePhysicalDisplayId(preferBuiltin: true) != nil
        }

        let knownIds = collectSystemKnownDisplayIds()
        var pendingRestore: [CGDirectDisplayID] = []
        for id in ids {
            if DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id)) {
                trackedDisabledIds.remove(id)
            } else if !knownIds.contains(id) && !isKnownOrLiveBuiltin(id) {
                trackedDisabledIds.remove(id)
            } else {
                pendingRestore.append(id)
            }
        }
        guard !pendingRestore.isEmpty else { return true }
        AppLogger.shared.info("restoreTrackedDisabled 开始恢复软关闭屏幕: pending=\(pendingRestore)", category: .displayPower)

        func finalizeFailure() {
            // 提交失败时，非内置屏直接清理；内置屏（如合盖瞬间被拒绝）保留以便后续开盖/唤醒重试
            for id in pendingRestore where !isKnownOrLiveBuiltin(id) {
                trackedDisabledIds.remove(id)
            }
        }

        guard let configureEnabledFn else {
            AppLogger.shared.error("restoreTrackedDisabled 失败：CGSConfigureDisplayEnabled 不可用", category: .displayPower)
            finalizeFailure()
            return false
        }

        let clamshellClosed = Self.isClamshellClosed()
        var allSucceeded = true
        for id in pendingRestore {
            let isBuiltin = isKnownOrLiveBuiltin(id)
            if isBuiltin && clamshellClosed {
                allSucceeded = false
                continue
            }
            let attempt = attemptEnableSingleDisplay(
                id,
                isBuiltin: isBuiltin,
                option: .forSession,
                scopeLabel: "forSession",
                configureEnabledFn: configureEnabledFn
            )
            if attempt.isActiveAfterCommit {
                trackedDisabledIds.remove(id)
            } else {
                allSucceeded = false
                if !isBuiltin {
                    trackedDisabledIds.remove(id)
                }
                AppLogger.shared.warning(
                    "restoreTrackedDisabled 单目标未激活: id=\(id) builtin=\(isBuiltin) cfg=\(attempt.configureStatus) commit=\(attempt.commitStatus)",
                    category: .displayPower
                )
            }
        }

        // 若存在待恢复的内置屏在无头摘除态未能被单 ID 事务唤醒，且当前未合盖、无任何活跃物理屏，兜底撤销会话禁用态
        if !allSucceeded && pendingRestore.contains(where: isKnownOrLiveBuiltin)
            && DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
                clamshellClosed: clamshellClosed,
                hasLiveActivePhysicalDisplay: findLiveActivePhysicalDisplayId(preferBuiltin: false) != nil
            ) {
            AppLogger.shared.info("restoreTrackedDisabled 调用 CGRestorePermanentDisplayConfiguration() 兜底恢复内置屏", category: .displayPower)
            CGRestorePermanentDisplayConfiguration()
            usleep(120_000)
            if let restoredId = findLiveActivePhysicalDisplayId(preferBuiltin: true) {
                let restoredIsBuiltin = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(restoredId))
                pruneActiveFromTrackedDisabled(
                    alsoRemoving: restoredId,
                    clearKnownBuiltins: restoredIsBuiltin
                )
                allSucceeded = pendingRestore.allSatisfy { id in
                    id == restoredId
                        || (restoredIsBuiltin && isKnownOrLiveBuiltin(id))
                        || DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(id))
                }
            }
        }

        return allSucceeded
    }

    /// 一键恢复所有已关闭的显示器（逐目标独立事务 + CGDisplayIsActive 实测校验 + 非阻塞异步等待）
    @MainActor
    @discardableResult
    func enableAllDisabled(currentDisplays: [SystemDisplayInfo]) async -> Bool {
        guard let configureEnabledFn else {
            AppLogger.shared.error("enableAllDisabled 失败：CGSConfigureDisplayEnabled 不可用", category: .displayPower)
            return false
        }
        let disabled = currentDisplays.filter { !$0.isActive }
        guard !disabled.isEmpty else { return true }
        let disabledIds = disabled.map(\.id)
        AppLogger.shared.info("enableAllDisabled 开始恢复: targets=\(disabledIds)", category: .displayPower)

        let clamshellClosed = Self.isClamshellClosed()
        var allActivated = true
        var hadFailedBuiltin = false
        for display in disabled {
            if display.isBuiltin && clamshellClosed {
                allActivated = false
                continue
            }
            let attempt = attemptEnableSingleDisplay(
                display.id,
                isBuiltin: display.isBuiltin,
                option: .forSession,
                scopeLabel: "forSession",
                configureEnabledFn: configureEnabledFn
            )
            if attempt.isActiveAfterCommit {
                trackedDisabledIds.remove(display.id)
            } else {
                allActivated = false
                if display.isBuiltin {
                    hadFailedBuiltin = true
                }
                AppLogger.shared.warning(
                    "enableAllDisabled 单目标未激活: id=\(display.id) builtin=\(display.isBuiltin) cfg=\(attempt.configureStatus) commit=\(attempt.commitStatus)",
                    category: .displayPower
                )
            }
        }

        // 仅在未合盖且当前全机无任何活跃真实物理屏时才允许调用全局 CGRestorePermanentDisplayConfiguration()，
        // 避免在外接屏亮着时因单次内屏开启失败而误重置外接屏上的会话级临时配置
        if hadFailedBuiltin && DisplayPowerPolicy.shouldFallbackToRestorePermanentConfig(
            clamshellClosed: clamshellClosed,
            hasLiveActivePhysicalDisplay: findLiveActivePhysicalDisplayId(preferBuiltin: false) != nil
        ) {
            AppLogger.shared.info("enableAllDisabled 调用 CGRestorePermanentDisplayConfiguration() 兜底恢复内置屏", category: .displayPower)
            CGRestorePermanentDisplayConfiguration()
            var restoredBuiltin: CGDirectDisplayID?
            for _ in 0..<4 {
                if let liveBuiltin = findLiveActivePhysicalDisplayId(preferBuiltin: true),
                   DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(liveBuiltin)) {
                    restoredBuiltin = liveBuiltin
                    break
                }
                if Task.isCancelled { break }
                try? await Task.sleep(nanoseconds: 60_000_000)
            }
            if restoredBuiltin == nil,
               let liveBuiltin = findLiveActivePhysicalDisplayId(preferBuiltin: true),
               DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(liveBuiltin)) {
                restoredBuiltin = liveBuiltin
            }
            if let liveBuiltin = restoredBuiltin {
                knownBuiltinDisplayIds.insert(liveBuiltin)
                pruneActiveFromTrackedDisabled(
                    alsoRemoving: liveBuiltin,
                    clearKnownBuiltins: true
                )
                allActivated = disabled.allSatisfy { d in
                    d.isBuiltin || DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(d.id))
                }
            }
        }

        if allActivated {
            AppLogger.shared.info("enableAllDisabled 成功: targets=\(disabledIds)", category: .displayPower)
        }
        return allActivated
    }

    /// 原子提交 macOS 多屏系统排列原点（仅作用于本机活跃显示器；默认 `.permanently`，实屏校准拖拽过程可传 `.forSession`）。
    @discardableResult
    func applyDisplayOrigins(
        _ origins: [(displayId: CGDirectDisplayID, x: Int32, y: Int32)],
        configureOption: CGConfigureOption = .permanently
    ) -> Bool {
        guard origins.count >= 2 else { return true }
        var configRef: CGDisplayConfigRef?
        let beginStatus = CGBeginDisplayConfiguration(&configRef)
        guard beginStatus == .success, let config = configRef else {
            AppLogger.shared.warning("applyDisplayOrigins CGBeginDisplayConfiguration 失败: \(beginStatus.rawValue)", category: .peer)
            return false
        }
        for item in origins {
            let rc = CGConfigureDisplayOrigin(config, item.displayId, item.x, item.y)
            if rc != .success {
                CGCancelDisplayConfiguration(config)
                AppLogger.shared.warning(
                    "applyDisplayOrigins CGConfigureDisplayOrigin(id=\(item.displayId), x=\(item.x), y=\(item.y)) 失败: \(rc.rawValue)",
                    category: .peer
                )
                return false
            }
        }
        let commitStatus = CGCompleteDisplayConfiguration(config, configureOption)
        if commitStatus == .success {
            let desc = origins.map { "id=\($0.displayId)->(\($0.x),\($0.y))" }.joined(separator: ", ")
            let optLabel: String
            switch configureOption {
            case .forSession: optLabel = "forSession"
            case .forAppOnly: optLabel = "forAppOnly"
            default: optLabel = "permanently"
            }
            AppLogger.shared.info("applyDisplayOrigins 已写入 macOS 显示排列(\(optLabel)): [\(desc)]", category: .peer)
            return true
        }
        AppLogger.shared.warning("applyDisplayOrigins CGCompleteDisplayConfiguration 失败: \(commitStatus.rawValue)", category: .peer)
        return false
    }

    private static func monotonicNowNs() -> UInt64 {
        DispatchTime.now().uptimeNanoseconds
    }

    private static func loadMonitorPanelFramework() -> Bool {
        MonitorPanelLifecycleHelper.loadMonitorPanelFramework()
    }

    /// Safely invokes `-[MPDisplayMgr _removeNotifications]` if present so short-lived instances
    /// unregister their `CGDisplayReconfiguration` observers before deallocation.
    @discardableResult
    static func teardownMonitorPanelManager(_ manager: AnyObject) -> Bool {
        MonitorPanelLifecycleHelper.teardownMonitorPanelManager(manager)
    }

    /// Pure ObjC class-metadata check for `MPDisplayMgr` and `-[MPDisplay setOrientation:]`
    /// without instantiating `MPDisplayMgr`.
    static func supportsMonitorPanelOrientationSelector() -> Bool {
        MonitorPanelLifecycleHelper.supportsMonitorPanelOrientationSelector()
    }

    /// Current monotonically increasing topology cache epoch (thread-safe read).
    var currentTopologyEpoch: UInt64 {
        capabilityCache.currentTopologyEpoch
    }

    /// Optional callback fired on `DispatchQueue.main.async` ONLY when an asynchronous background
    /// `canRotateDisplay` probe completes for the current `topologyEpoch` and corrects the optimistic value.
    var onDisplayCapabilityCacheUpdated: (() -> Void)? {
        get { capabilityCache.onCapabilityCacheUpdated }
        set { capabilityCache.onCapabilityCacheUpdated = newValue }
    }

    /// Invalidates cached rotation capabilities and display mode/custody/refresh-rate entries.
    /// - Parameters:
    ///   - displayId: Target display to evict, or `nil` to clear all entries and in-flight probes.
    ///   - bumpEpoch: When `true`, advances `topologyEpoch` so any older in-flight async probes are discarded.
    func invalidateDisplayCaches(for displayId: CGDirectDisplayID? = nil, bumpEpoch: Bool = true) {
        capabilityCache.invalidate(for: displayId, bumpEpoch: bumpEpoch)
    }

    /// Returns a low-overhead snapshot of display capability/mode caching & probing telemetry.
    func perfTelemetrySnapshot() -> DisplayPowerPerfSnapshot {
        capabilityCache.perfTelemetrySnapshot()
    }

    /// Resets telemetry counters and latency samples without clearing cached entries or `topologyEpoch`.
    func resetPerfTelemetry() {
        capabilityCache.resetPerfTelemetry()
    }

    private enum DisplayWithIDLookupResult {
        case found(AnyObject)
        case notFound
        case selectorUnsupported
    }

    private func invokeDisplayWithIDOnQueue(
        mgr: NSObject,
        displayId: CGDirectDisplayID
    ) -> DisplayWithIDLookupResult {
        dispatchPrecondition(condition: .onQueue(monitorPanelQueue))
        let displayWithIDSel = NSSelectorFromString("displayWithID:")
        guard let mgrCls = object_getClass(mgr),
              let displayWithIDMethod = class_getInstanceMethod(mgrCls, displayWithIDSel) else {
            return .selectorUnsupported
        }
        typealias DisplayWithIDFn = @convention(c) (AnyObject, Selector, Int32) -> AnyObject?
        let displayWithIDImp = unsafeBitCast(
            method_getImplementation(displayWithIDMethod),
            to: DisplayWithIDFn.self
        )
        if let mpDisplay = displayWithIDImp(mgr, displayWithIDSel, Int32(bitPattern: displayId)) {
            return .found(mpDisplay)
        }
        return .notFound
    }

    /// Pure CoreGraphics / IOKit + ObjC class-metadata rotation capability probe.
    /// Never instantiates `MPDisplayMgr`, keeping `mpDisplayMgrInitCount == 0` across all `canRotateDisplay` calls.
    private func probeCanRotateOnQueue(_ displayId: CGDirectDisplayID) -> Bool {
        dispatchPrecondition(condition: .onQueue(monitorPanelQueue))
        guard displayId != 0 else { return false }

        let rawBuiltin = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsBuiltin(displayId))
        let rawOnline = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsOnline(displayId))
        let rawActive = DisplayPowerPolicy.signedCGBoolean(CGDisplayIsActive(displayId))
        let isBuiltin = DisplayPowerPolicy.isCGBooleanTrue(rawBuiltin)
        let isOnline = DisplayPowerPolicy.isCGBooleanTrue(rawOnline)
        let isActive = DisplayPowerPolicy.isCGBooleanTrue(rawActive)

        let sanitizedEdid = DisplayPowerPolicy.sanitizeVendorAndModel(
            rawCGBuiltin: rawBuiltin,
            rawCGActive: rawActive,
            vendorId: CGDisplayVendorNumber(displayId),
            modelId: CGDisplayModelNumber(displayId)
        )
        let infoDict = (rawBuiltin < 0 && rawActive < 0) ? nil : copyDisplayInfoDictionary(for: displayId)
        let flags = DisplayPowerPolicy.classifyDisplayFlags(
            isBuiltin: isBuiltin,
            isVirtualDeviceFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsVirtualDevice"),
            isAirPlayFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsAirPlay"),
            isDfrFlag: Self.boolFlag(in: infoDict, key: "kCGDisplayIsDFR"),
            hasIODisplayLocation: Self.hasIODisplayLocation(in: infoDict),
            vendorId: sanitizedEdid.vendorId,
            modelId: sanitizedEdid.modelId
        )
        let isVirtualDisplay = flags.isVirtual || flags.isAirPlay

        let hasAvailableModes: Bool = {
            guard !isBuiltin, isOnline, isActive, !isVirtualDisplay else { return false }
            let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
            guard let allModes = CGDisplayCopyAllDisplayModes(displayId, options) as? [CGDisplayMode] else {
                return false
            }
            return allModes.contains { $0.isUsableForDesktopGUI() && $0.width > 0 && $0.height > 0 }
        }()

        let orientationSupported = Self.supportsMonitorPanelOrientationSelector()
        return DisplayRotationCapabilityPolicy.canRotate(
            displayId: displayId,
            isBuiltin: isBuiltin,
            isOnline: isOnline,
            isActive: isActive,
            isVirtualDisplay: isVirtualDisplay,
            hasAvailableModes: hasAvailableModes,
            monitorPanelOrientationSupported: orientationSupported
        )
    }

    /// 通过动态加载 `MonitorPanel.framework` (`MPDisplayMgr` / `MPDisplay`) 安全恢复外接屏旋转角度（0/90/180/270）；
    /// 采用短生命周期按需实例化 + `defer` 立即调用 `-_removeNotifications` 注销重配置通知，彻底杜绝常驻实例并发崩溃。
    /// 任意私有符号/类缺失时安全返回 `false`，绝不崩溃。
    @discardableResult
    func setDisplayRotation(_ displayId: CGDirectDisplayID, degrees: Int) -> Bool {
        guard displayId != 0 else { return false }
        let normalized = SystemDisplayInfo.normalizeRotation(Double(degrees))
        if SystemDisplayInfo.normalizeRotation(CGDisplayRotation(displayId)) == normalized {
            return true
        }
        guard Self.loadMonitorPanelFramework() else {
            AppLogger.shared.warning("setDisplayRotation: MonitorPanel.framework 加载失败", category: .displayPower)
            return false
        }
        let succeeded: Bool = monitorPanelQueue.sync {
            autoreleasepool {
                guard let mgrClass = NSClassFromString("MPDisplayMgr") as? NSObject.Type else {
                    AppLogger.shared.warning("setDisplayRotation: 未找到 MPDisplayMgr", category: .displayPower)
                    return false
                }
                let startNs = Self.monotonicNowNs()
                let mgr = mgrClass.init()
                let elapsedMs = Double(Self.monotonicNowNs() &- startNs) / 1_000_000.0
                self.capabilityCache.recordMpDisplayMgrInit(durationMs: elapsedMs)
                defer {
                    _ = Self.teardownMonitorPanelManager(mgr)
                }

                let mpDisplay: AnyObject
                switch self.invokeDisplayWithIDOnQueue(mgr: mgr, displayId: displayId) {
                case .found(let found):
                    mpDisplay = found
                case .selectorUnsupported:
                    AppLogger.shared.warning("setDisplayRotation: MPDisplayMgr 不支持 displayWithID:", category: .displayPower)
                    return false
                case .notFound:
                    AppLogger.shared.warning("setDisplayRotation: displayWithID(\(displayId)) 返回 nil", category: .displayPower)
                    return false
                }

                guard let dispCls = object_getClass(mpDisplay) else {
                    return false
                }
                let canChangeSel = NSSelectorFromString("canChangeOrientation")
                if let canChangeMethod = class_getInstanceMethod(dispCls, canChangeSel) {
                    typealias CanChangeFn = @convention(c) (AnyObject, Selector) -> Bool
                    let canChangeImp = unsafeBitCast(
                        method_getImplementation(canChangeMethod),
                        to: CanChangeFn.self
                    )
                    if !canChangeImp(mpDisplay, canChangeSel) {
                        AppLogger.shared.warning("setDisplayRotation: display=\(displayId) 不支持旋转 (canChangeOrientation=false)", category: .displayPower)
                        return false
                    }
                }
                let setOrientationSel = NSSelectorFromString("setOrientation:")
                guard let setOrientationMethod = class_getInstanceMethod(dispCls, setOrientationSel) else {
                    AppLogger.shared.warning("setDisplayRotation: MPDisplay 不支持 setOrientation:", category: .displayPower)
                    return false
                }
                typealias SetOrientationFn = @convention(c) (AnyObject, Selector, Int32) -> Void
                let setOrientationImp = unsafeBitCast(
                    method_getImplementation(setOrientationMethod),
                    to: SetOrientationFn.self
                )
                setOrientationImp(mpDisplay, setOrientationSel, Int32(normalized))
                return true
            }
        }
        if succeeded {
            invalidateDisplayCaches(for: displayId, bumpEpoch: true)
            AppLogger.shared.info("setDisplayRotation: display=\(displayId) 已设置旋转角 \(normalized)°", category: .displayPower)
        }
        return succeeded
    }

    /// O(1) non-blocking rotation capability check for an active online external display.
    /// Never instantiates `MPDisplayMgr`: on cache miss returns optimistic `true` and dispatches
    /// a deduplicated CoreGraphics/IOKit + ObjC metadata probe on `monitorPanelQueue`.
    func canRotateDisplay(_ displayId: CGDirectDisplayID) -> Bool {
        let onMain = Thread.isMainThread
        let startNs = onMain ? Self.monotonicNowNs() : 0
        defer {
            if onMain {
                let elapsedMs = Double(Self.monotonicNowNs() &- startNs) / 1_000_000.0
                capabilityCache.recordCanRotateMainThreadDuration(ms: elapsedMs)
            }
        }

        guard displayId != 0,
              !DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsBuiltin(displayId)),
              DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(displayId)),
              DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(displayId)) else {
            capabilityCache.recordCanRotateEarlyReturn()
            return false
        }

        let identity = DisplayRotationIdentity(
            displayId: displayId,
            vendorId: CGDisplayVendorNumber(displayId),
            modelId: CGDisplayModelNumber(displayId),
            serialNumber: CGDisplaySerialNumber(displayId)
        )
        let lookup = capabilityCache.beginRotationLookup(identity: identity) {
            Self.supportsMonitorPanelOrientationSelector()
        }
        switch lookup {
        case .hit(let cached):
            return cached
        case .missNoProbe(let value):
            return value
        case .missOptimistic(let optimisticValue, let shouldScheduleProbe, let capturedEpoch):
            if shouldScheduleProbe {
                monitorPanelQueue.async { [weak self] in
                    guard let self else { return }
                    let actualCanRotate = self.probeCanRotateOnQueue(displayId)
                    let shouldNotify = self.capabilityCache.completeRotationProbe(
                        identity: identity,
                        capturedEpoch: capturedEpoch,
                        actualCanRotate: actualCanRotate
                    )
                    if shouldNotify, let callback = self.capabilityCache.onCapabilityCacheUpdated {
                        DispatchQueue.main.async {
                            callback()
                        }
                    }
                }
            }
            return optimisticValue
        }
    }

    /// 校验 WindowServer 是否已经为目标旋转方向刷新出对应横/竖屏可用桌面模式（Stage 1 异步就绪探测）。
    func hasAvailableModeWithOrientation(_ displayId: CGDirectDisplayID, portrait: Bool) -> Bool {
        guard displayId != 0 else { return false }
        let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        guard let allModes = CGDisplayCopyAllDisplayModes(displayId, options) as? [CGDisplayMode] else {
            return false
        }
        return allModes.contains { mode in
            mode.isUsableForDesktopGUI()
                && mode.width > 0 && mode.height > 0
                && mode.width != mode.height
                && ((mode.height > mode.width) == portrait)
        }
    }

    /// 枚举当前方向下精简去重的桌面可用显示模式（`<= 24` 项，每项 `<= 16` 个降序整数 Hz），供 GPUI Inspector 展示与切换。
    func enumerateCuratedDisplayModes(for displayId: CGDirectDisplayID) -> [DisplayModeOptionSnapshot] {
        guard displayId != 0 else { return [] }
        let isActive = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsActive(displayId))
        let isOnline = DisplayPowerPolicy.isCGBooleanTrue(CGDisplayIsOnline(displayId))
        guard isActive, isOnline else {
            return []
        }

        let currentMode = CGDisplayCopyDisplayMode(displayId)
        let vendorId = CGDisplayVendorNumber(displayId)
        let modelId = CGDisplayModelNumber(displayId)
        let serialNumber = CGDisplaySerialNumber(displayId)
        let normalizedRotation = SystemDisplayInfo.normalizeRotation(CGDisplayRotation(displayId))
        let width = currentMode?.width ?? Int(CGDisplayPixelsWide(displayId))
        let height = currentMode?.height ?? Int(CGDisplayPixelsHigh(displayId))
        let nativePixelWidth = currentMode?.pixelWidth ?? width
        let nativePixelHeight = currentMode?.pixelHeight ?? height
        let refreshRateMillihz: Int = {
            guard let rate = currentMode?.refreshRate, rate.isFinite, rate > 0 else { return 0 }
            return Int((rate * 1000.0).rounded())
        }()
        let key = DisplayModeCacheKey(
            topologyEpoch: capabilityCache.currentTopologyEpoch,
            displayId: displayId,
            displayUUID: String(format: "%04X:%04X:%08X", vendorId, modelId, serialNumber),
            vendorId: vendorId,
            modelId: modelId,
            isActive: isActive,
            isOnline: isOnline,
            normalizedRotation: normalizedRotation,
            width: width,
            height: height,
            nativePixelWidth: nativePixelWidth,
            nativePixelHeight: nativePixelHeight,
            refreshRateMillihz: refreshRateMillihz
        )
        if let cached = capabilityCache.lookupCuratedModes(for: key) {
            return cached
        }

        let startNs = Self.monotonicNowNs()
        let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        let allModes = (CGDisplayCopyAllDisplayModes(displayId, options) as? [CGDisplayMode]) ?? []
        let elapsedMs = Double(Self.monotonicNowNs() &- startNs) / 1_000_000.0

        let curated: [DisplayModeOptionSnapshot]
        if allModes.isEmpty {
            curated = []
        } else {
            let candidates: [DisplayModeCandidate] = allModes.enumerated().map { idx, mode in
                DisplayModeCandidate(
                    index: idx,
                    width: mode.width,
                    height: mode.height,
                    pixelWidth: mode.pixelWidth,
                    pixelHeight: mode.pixelHeight,
                    refreshRate: mode.refreshRate,
                    isUsableForDesktopGUI: mode.isUsableForDesktopGUI()
                )
            }
            let activeCandidate: DisplayModeCandidate? = currentMode.map { mode in
                DisplayModeCandidate(
                    index: -1,
                    width: mode.width,
                    height: mode.height,
                    pixelWidth: mode.pixelWidth,
                    pixelHeight: mode.pixelHeight,
                    refreshRate: mode.refreshRate,
                    isUsableForDesktopGUI: mode.isUsableForDesktopGUI()
                )
            }
            curated = DisplayModeSelectionPolicy.curateDisplayModes(
                from: candidates,
                activeMode: activeCandidate
            )
        }
        capabilityCache.storeCuratedModes(curated, for: key, hwDurationMs: elapsedMs)
        return curated
    }

    /// 为缺失端点初次补种构造完整 `DisplayModeCustody`（附带面板最大原生像素与防塌缩最优默认 Hz）。
    func buildModeCustodyHint(for display: SystemDisplayInfo) -> DisplayModeCustody {
        let lw = (display.bounds.width.isFinite && display.bounds.width > 0)
            ? Int(display.bounds.width.rounded())
            : display.width
        let lh = (display.bounds.height.isFinite && display.bounds.height > 0)
            ? Int(display.bounds.height.rounded())
            : display.height
        let pw = display.nativePixelWidth > 0 ? display.nativePixelWidth : lw
        let ph = display.nativePixelHeight > 0 ? display.nativePixelHeight : lh
        let isHiDPI = lw > 0 && lh > 0 && pw >= lw * 2 && ph >= lh * 2

        var maxNativeW = display.panelMaxPixelWidth ?? pw
        var maxNativeH = display.panelMaxPixelHeight ?? ph
        var fallbackHz: Int? = nil

        guard display.isActive && !display.isBuiltin && display.id != 0 else {
            return DisplayModeCustody(
                logicalWidth: lw > 0 ? lw : nil,
                logicalHeight: lh > 0 ? lh : nil,
                pixelWidth: pw > 0 ? pw : nil,
                pixelHeight: ph > 0 ? ph : nil,
                preferHiDPI: isHiDPI,
                refreshRateHz: display.refreshRateHz,
                nativePixelWidth: maxNativeW > 0 ? maxNativeW : nil,
                nativePixelHeight: maxNativeH > 0 ? maxNativeH : nil,
                fallbackRefreshRateHz: fallbackHz
            )
        }

        let key = DisplayModeCacheKey(
            topologyEpoch: capabilityCache.currentTopologyEpoch,
            displayId: display.id,
            displayUUID: display.displayUUID ?? display.edidDisplayKey,
            vendorId: display.vendorId,
            modelId: display.modelId,
            isActive: display.isActive,
            isOnline: display.isOnline,
            normalizedRotation: display.normalizedRotation,
            width: lw,
            height: lh,
            nativePixelWidth: pw,
            nativePixelHeight: ph,
            refreshRateMillihz: (display.refreshRateHz ?? 0) * 1000
        )
        if let cached = capabilityCache.lookupModeCustodyHint(for: key) {
            return cached
        }

        let startNs = Self.monotonicNowNs()
        let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        let allModes = (CGDisplayCopyAllDisplayModes(display.id, options) as? [CGDisplayMode]) ?? []
        let elapsedMs = Double(Self.monotonicNowNs() &- startNs) / 1_000_000.0

        if !allModes.isEmpty {
            let candidates: [DisplayModeCandidate] = allModes.enumerated().map { idx, mode in
                DisplayModeCandidate(
                    index: idx,
                    width: mode.width,
                    height: mode.height,
                    pixelWidth: mode.pixelWidth,
                    pixelHeight: mode.pixelHeight,
                    refreshRate: mode.refreshRate,
                    isUsableForDesktopGUI: mode.isUsableForDesktopGUI()
                )
            }
            if let maxMode = candidates.filter(\.isUsableForDesktopGUI).max(by: {
                $0.pixelWidth * $0.pixelHeight < $1.pixelWidth * $1.pixelHeight
            }) {
                maxNativeW = max(maxNativeW, maxMode.pixelWidth)
                maxNativeH = max(maxNativeH, maxMode.pixelHeight)
            }
            if let optIdx = DisplayModeSelectionPolicy.selectOptimalDefaultMode(
                from: candidates,
                effectiveRotationDegrees: display.normalizedRotation
            ) {
                let opt = candidates[optIdx]
                if opt.refreshRate.isFinite && opt.refreshRate > 0.5 {
                    fallbackHz = Int(opt.refreshRate.rounded())
                }
            }
        }

        let result = DisplayModeCustody(
            logicalWidth: lw > 0 ? lw : nil,
            logicalHeight: lh > 0 ? lh : nil,
            pixelWidth: pw > 0 ? pw : nil,
            pixelHeight: ph > 0 ? ph : nil,
            preferHiDPI: isHiDPI,
            refreshRateHz: display.refreshRateHz,
            nativePixelWidth: maxNativeW > 0 ? maxNativeW : nil,
            nativePixelHeight: maxNativeH > 0 ? maxNativeH : nil,
            fallbackRefreshRateHz: fallbackHz
        )
        capabilityCache.storeModeCustodyHint(result, for: key, hwDurationMs: elapsedMs)
        return result
    }

    private func computePanelMaxPixelSize(for displayId: CGDirectDisplayID) -> (width: Int, height: Int)? {
        guard displayId != 0 else { return nil }
        let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        guard let allModes = CGDisplayCopyAllDisplayModes(displayId, options) as? [CGDisplayMode],
              !allModes.isEmpty else {
            return nil
        }
        var bestW = 0
        var bestH = 0
        for mode in allModes where mode.isUsableForDesktopGUI() {
            if mode.pixelWidth * mode.pixelHeight > bestW * bestH {
                bestW = mode.pixelWidth
                bestH = mode.pixelHeight
            }
        }
        guard bestW > 0, bestH > 0 else { return nil }
        return (bestW, bestH)
    }

    /// 按目标逻辑分辨率、HiDPI 偏好与刷新率恢复显示器模式，返回包含刷新率降级与实际提交级别的详细结果：
    /// - 若期望刷新率（`targetRefreshRateHz`）在当前模式表中尚未就绪导致候选刷新率降级，自动由 `.permanently` 降级为 `.forSession` 避免污染 WindowServer 持久配置；
    /// - 即使当前模式已与候选匹配而跳过切换，仍会如实返回 `refreshRateDegraded`，供上层安排有界高刷重试。
    @discardableResult
    func restoreDisplayModeDetailed(
        _ displayId: CGDirectDisplayID,
        targetLogicalWidth: Int,
        targetLogicalHeight: Int,
        targetPixelWidth: Int? = nil,
        targetPixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        targetRefreshRateHz: Int? = nil,
        effectiveRotationDegrees: Int? = nil,
        configureOption: CGConfigureOption = .permanently
    ) -> DisplayModeRestoreResult {
        let initialDecision = DisplayModeRestorePolicy.effectiveConfigureOption(
            requested: configureOption,
            targetRefreshRateHz: targetRefreshRateHz,
            chosenRefreshRateHz: nil
        )
        guard displayId != 0, targetLogicalWidth > 0, targetLogicalHeight > 0 else {
            return DisplayModeRestoreResult(
                succeeded: false,
                refreshRateDegraded: initialDecision.refreshRateDegraded,
                appliedConfigureOption: initialDecision.option,
                chosenRefreshRateHz: nil,
                targetRefreshRateHz: targetRefreshRateHz
            )
        }
        let options: CFDictionary = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue] as CFDictionary
        let allModes = (CGDisplayCopyAllDisplayModes(displayId, options) as? [CGDisplayMode]) ?? []
        let candidates: [DisplayModeCandidate] = allModes.enumerated().map { idx, mode in
            DisplayModeCandidate(
                index: idx,
                width: mode.width,
                height: mode.height,
                pixelWidth: mode.pixelWidth,
                pixelHeight: mode.pixelHeight,
                refreshRate: mode.refreshRate,
                isUsableForDesktopGUI: mode.isUsableForDesktopGUI()
            )
        }
        let bestIndex = DisplayModeSelectionPolicy.selectBestModeIndex(
            from: candidates,
            targetLogicalWidth: targetLogicalWidth,
            targetLogicalHeight: targetLogicalHeight,
            effectiveRotationDegrees: effectiveRotationDegrees,
            targetPixelWidth: targetPixelWidth,
            targetPixelHeight: targetPixelHeight,
            preferHiDPI: preferHiDPI,
            targetRefreshRateHz: targetRefreshRateHz
        )

        guard let bestIndex else {
            AppLogger.shared.warning(
                "restoreDisplayMode: display=\(displayId) 未找到可用模式 \(targetLogicalWidth)×\(targetLogicalHeight) (hidpi=\(String(describing: preferHiDPI)), hz=\(String(describing: targetRefreshRateHz)))",
                category: .displayPower
            )
            return DisplayModeRestoreResult(
                succeeded: false,
                refreshRateDegraded: initialDecision.refreshRateDegraded,
                appliedConfigureOption: initialDecision.option,
                chosenRefreshRateHz: nil,
                targetRefreshRateHz: targetRefreshRateHz
            )
        }

        let chosenMode = allModes[bestIndex]
        let chosenRate: Double = (chosenMode.refreshRate.isFinite && chosenMode.refreshRate > 0.5)
            ? chosenMode.refreshRate
            : 0.0
        let chosenRateOpt: Double? = chosenRate > 0.5 ? chosenRate : nil
        let (effectiveOption, degraded) = DisplayModeRestorePolicy.effectiveConfigureOption(
            requested: configureOption,
            targetRefreshRateHz: targetRefreshRateHz,
            chosenRefreshRateHz: chosenRateOpt
        )

        if let currentMode = CGDisplayCopyDisplayMode(displayId),
           currentMode.width == chosenMode.width,
           currentMode.height == chosenMode.height {
            let currentHiRank = DisplayModeSelectionPolicy.hidpiRank(
                logicalW: currentMode.width,
                logicalH: currentMode.height,
                pixelW: currentMode.pixelWidth,
                pixelH: currentMode.pixelHeight
            )
            let chosenHiRank = DisplayModeSelectionPolicy.hidpiRank(
                logicalW: chosenMode.width,
                logicalH: chosenMode.height,
                pixelW: chosenMode.pixelWidth,
                pixelH: chosenMode.pixelHeight
            )
            let pixelMatches: Bool = {
                if currentHiRank != chosenHiRank { return false }
                if targetPixelWidth != nil || targetPixelHeight != nil {
                    return currentMode.pixelWidth == chosenMode.pixelWidth
                        && currentMode.pixelHeight == chosenMode.pixelHeight
                }
                return true
            }()
            let currentRate: Double = {
                if currentMode.refreshRate.isFinite && currentMode.refreshRate > 0.5 {
                    return currentMode.refreshRate
                }
                if let fallback = lookupRefreshRateHz(for: displayId) {
                    return Double(fallback)
                }
                return 0.0
            }()
            let rateMatches: Bool = {
                if chosenRate <= 0.5 { return true }
                return currentRate > 0.5 && abs(currentRate - chosenRate) <= 1.0
            }()
            if pixelMatches && rateMatches {
                if degraded {
                    AppLogger.shared.info(
                        "restoreDisplayMode: display=\(displayId) 当前已匹配候选模式 \(chosenMode.width)×\(chosenMode.height) @ \(Int(chosenRate.rounded()))Hz，但刷新率降级(期望 \(targetRefreshRateHz ?? 0)Hz)，跳过切换并上报降级态",
                        category: .displayPower
                    )
                }
                return DisplayModeRestoreResult(
                    succeeded: true,
                    refreshRateDegraded: degraded,
                    appliedConfigureOption: effectiveOption,
                    chosenRefreshRateHz: chosenRateOpt,
                    targetRefreshRateHz: targetRefreshRateHz
                )
            }
        }

        var configRef: CGDisplayConfigRef?
        let beginStatus = CGBeginDisplayConfiguration(&configRef)
        guard beginStatus == .success, let config = configRef else {
            AppLogger.shared.warning(
                "restoreDisplayMode: CGBeginDisplayConfiguration 失败: \(beginStatus.rawValue)",
                category: .displayPower
            )
            return DisplayModeRestoreResult(
                succeeded: false,
                refreshRateDegraded: degraded,
                appliedConfigureOption: effectiveOption,
                chosenRefreshRateHz: chosenRateOpt,
                targetRefreshRateHz: targetRefreshRateHz
            )
        }
        let cfgStatus = CGConfigureDisplayWithDisplayMode(config, displayId, chosenMode, nil)
        guard cfgStatus == .success else {
            CGCancelDisplayConfiguration(config)
            AppLogger.shared.warning(
                "restoreDisplayMode: CGConfigureDisplayWithDisplayMode 失败: \(cfgStatus.rawValue)",
                category: .displayPower
            )
            return DisplayModeRestoreResult(
                succeeded: false,
                refreshRateDegraded: degraded,
                appliedConfigureOption: effectiveOption,
                chosenRefreshRateHz: chosenRateOpt,
                targetRefreshRateHz: targetRefreshRateHz
            )
        }
        let commitStatus = CGCompleteDisplayConfiguration(config, effectiveOption)
        if commitStatus == .success {
            invalidateDisplayCaches(for: displayId, bumpEpoch: true)
            let optLabel: String
            switch effectiveOption {
            case .forSession: optLabel = "forSession"
            case .forAppOnly: optLabel = "forAppOnly"
            default: optLabel = "permanently"
            }
            let degradeReason = degraded
                ? " [刷新率降级: 期望 \(targetRefreshRateHz ?? 0)Hz，候选 \(chosenRateOpt.map { "\(Int($0.rounded()))Hz" } ?? "未知")，已强制降级为 forSession 防止污染 WindowServer 持久配置]"
                : ""
            AppLogger.shared.info(
                "restoreDisplayMode: display=\(displayId) 已切换至 \(chosenMode.width)×\(chosenMode.height) (px \(chosenMode.pixelWidth)×\(chosenMode.pixelHeight) @ \(Int(chosenRate.rounded()))Hz, opt=\(optLabel))\(degradeReason)",
                category: .displayPower
            )
            return DisplayModeRestoreResult(
                succeeded: true,
                refreshRateDegraded: degraded,
                appliedConfigureOption: effectiveOption,
                chosenRefreshRateHz: chosenRateOpt,
                targetRefreshRateHz: targetRefreshRateHz
            )
        }
        AppLogger.shared.warning(
            "restoreDisplayMode: CGCompleteDisplayConfiguration 失败: \(commitStatus.rawValue)",
            category: .displayPower
        )
        return DisplayModeRestoreResult(
            succeeded: false,
            refreshRateDegraded: degraded,
            appliedConfigureOption: effectiveOption,
            chosenRefreshRateHz: chosenRateOpt,
            targetRefreshRateHz: targetRefreshRateHz
        )
    }

    /// 按目标逻辑分辨率、HiDPI 偏好与刷新率恢复显示器模式（默认 `.permanently` 覆盖 WindowServer 陈旧组合记忆）；
    /// 仅当当前模式的逻辑尺寸、HiDPI 状态与刷新率（`±1.0 Hz` 内）全部匹配最优候选时才跳过切换，避免刷新率或 HiDPI 退化漏切。
    @discardableResult
    func restoreDisplayMode(
        _ displayId: CGDirectDisplayID,
        targetLogicalWidth: Int,
        targetLogicalHeight: Int,
        targetPixelWidth: Int? = nil,
        targetPixelHeight: Int? = nil,
        preferHiDPI: Bool? = nil,
        targetRefreshRateHz: Int? = nil,
        effectiveRotationDegrees: Int? = nil,
        configureOption: CGConfigureOption = .permanently
    ) -> Bool {
        restoreDisplayModeDetailed(
            displayId,
            targetLogicalWidth: targetLogicalWidth,
            targetLogicalHeight: targetLogicalHeight,
            targetPixelWidth: targetPixelWidth,
            targetPixelHeight: targetPixelHeight,
            preferHiDPI: preferHiDPI,
            targetRefreshRateHz: targetRefreshRateHz,
            effectiveRotationDegrees: effectiveRotationDegrees,
            configureOption: configureOption
        ).succeeded
    }

    private func resolveName(
        for id: CGDirectDisplayID,
        isBuiltin: Bool,
        screenNames: [CGDirectDisplayID: String],
        infoDict: [String: Any]? = nil
    ) -> String {
        if isBuiltin {
            return "内置显示器"
        }
        if let live = screenNames[id], !live.isEmpty {
            cachedNames[id] = live
            return live
        }
        if let cached = cachedNames[id], !cached.isEmpty {
            return cached
        }
        if let product = lookupProductName(for: id, infoDict: infoDict), !product.isEmpty {
            return product
        }
        return "显示器 #\(id)"
    }

    private func lookupRefreshRateHz(for id: CGDirectDisplayID) -> Int? {
        guard let mode = CGDisplayCopyDisplayMode(id) else { return nil }
        if mode.refreshRate.isFinite && mode.refreshRate > 0.5 {
            let rounded = Int(mode.refreshRate.rounded())
            return rounded > 0 ? rounded : nil
        }

        let vendorId = CGDisplayVendorNumber(id)
        let modelId = CGDisplayModelNumber(id)
        let normalizedRotation = SystemDisplayInfo.normalizeRotation(CGDisplayRotation(id))
        let key = DisplayModeCacheKey(
            topologyEpoch: capabilityCache.currentTopologyEpoch,
            displayId: id,
            displayUUID: "mode:\(mode.ioDisplayModeID)",
            vendorId: vendorId,
            modelId: modelId,
            isActive: true,
            isOnline: true,
            normalizedRotation: normalizedRotation,
            width: mode.width,
            height: mode.height,
            nativePixelWidth: mode.pixelWidth,
            nativePixelHeight: mode.pixelHeight,
            refreshRateMillihz: 0
        )
        if case .hit(let cachedHz) = capabilityCache.lookupRefreshRate(for: key) {
            return cachedHz
        }

        // 可变刷新率（VRR/ProMotion）导致当前模式返回 0Hz 时，尝试在全部显示模式中匹配当前模式或唯一刷新率
        let startNs = Self.monotonicNowNs()
        let allModes = CGDisplayCopyAllDisplayModes(id, nil) as? [CGDisplayMode]
        let elapsedMs = Double(Self.monotonicNowNs() &- startNs) / 1_000_000.0

        let resolvedHz: Int?
        if let allModes {
            if let exact = allModes.first(where: {
                $0.ioDisplayModeID == mode.ioDisplayModeID && $0.refreshRate.isFinite && $0.refreshRate > 0.5
            }) {
                let rounded = Int(exact.refreshRate.rounded())
                resolvedHz = rounded > 0 ? rounded : nil
            } else {
                let matchingGeometryRates = Set(
                    allModes.compactMap { candidate -> Int? in
                        guard candidate.pixelWidth == mode.pixelWidth,
                              candidate.pixelHeight == mode.pixelHeight,
                              candidate.width == mode.width,
                              candidate.height == mode.height,
                              candidate.refreshRate.isFinite,
                              candidate.refreshRate > 0.5 else {
                            return nil
                        }
                        let rounded = Int(candidate.refreshRate.rounded())
                        return rounded > 0 ? rounded : nil
                    }
                )
                resolvedHz = matchingGeometryRates.count == 1 ? matchingGeometryRates.first : nil
            }
        } else {
            resolvedHz = nil
        }

        capabilityCache.storeRefreshRate(resolvedHz, for: key, hwDurationMs: elapsedMs)
        return resolvedHz
    }

    private func copyDisplayInfoDictionary(for id: CGDirectDisplayID) -> [String: Any]? {
        guard let coreDisplayInfoFn,
              let unmanaged = coreDisplayInfoFn(id) else {
            return nil
        }
        return unmanaged.takeRetainedValue() as? [String: Any]
    }

    /// 公开静态 IODisplayLocation 查询，供 DDC/CI 驱动复用精准 IORegistry 路径匹配
    static func ioDisplayLocation(for displayId: CGDirectDisplayID) -> String? {
        guard let dict = sharedCoreDisplayInfoDictionary(for: displayId) else { return nil }
        return dict["IODisplayLocation"] as? String
    }

    private static let sharedCoreDisplayInfoFn: CoreDisplayInfoFn? = {
        let coreDisplay = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY)
        let rtldDefault = UnsafeMutableRawPointer(bitPattern: -2)
        guard let sym = coreDisplay.flatMap({ dlsym($0, "CoreDisplay_DisplayCreateInfoDictionary") })
            ?? dlsym(rtldDefault, "CoreDisplay_DisplayCreateInfoDictionary") else {
            return nil
        }
        return unsafeBitCast(sym, to: CoreDisplayInfoFn.self)
    }()

    static func sharedCoreDisplayInfoDictionary(for id: CGDirectDisplayID) -> [String: Any]? {
        guard let fn = sharedCoreDisplayInfoFn,
              let unmanaged = fn(id) else {
            return nil
        }
        return unmanaged.takeRetainedValue() as? [String: Any]
    }

    private static func normalizedUUID(from dict: [String: Any]?) -> String? {
        DisplayIdentityMapper.normalizeUUID(dict?["kCGDisplayUUID"] as? String)
    }

    private static func systemUUIDString(for id: CGDirectDisplayID) -> String? {
        guard let uuid = CGDisplayCreateUUIDFromDisplayID(id)?.takeRetainedValue(),
              let string = CFUUIDCreateString(nil, uuid) as String? else {
            return nil
        }
        return DisplayIdentityMapper.normalizeUUID(string)
    }

    /// 综合 `IODisplayIsHDMISink`、`IODisplayLocation` 与 `IOMobileFramebuffer` `Transport.Downstream` 判定 HDMI / DP 及原生 DP 确认态
    private static func resolveTransportInfo(infoDict: [String: Any]?) -> (family: DisplayTransportFamily?, confirmedDpDownstream: Bool) {
        let sinkFlag = (infoDict?["IODisplayIsHDMISink"] as? NSNumber)?.boolValue
        let location = infoDict?["IODisplayLocation"] as? String
        var downstream: String?
        if let location, !location.isEmpty {
            downstream = framebufferDownstream(matchingLocation: location)
        }
        let family = DisplayTransportClassifier.classify(
            isHDMISink: sinkFlag,
            ioDisplayLocation: location,
            downstream: downstream
        )
        let confirmedDp = DisplayTransportClassifier.isConfirmedDpDownstream(
            isHDMISink: sinkFlag,
            downstream: downstream
        )
        return (family, confirmedDp)
    }

    /// 遍历 `IOMobileFramebuffer`，用注册表路径匹配 `IODisplayLocation`，读取 `Transport.Downstream`
    private static func framebufferDownstream(matchingLocation location: String) -> String? {
        guard let matching = IOServiceMatching("IOMobileFramebuffer") else { return nil }
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iterator) }

        let normalizedLocation = location.hasPrefix("IOService:") ? String(location.dropFirst("IOService:".count)) : location
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            var pathBuffer = [CChar](repeating: 0, count: 512)
            guard IORegistryEntryGetPath(service, kIOServicePlane, &pathBuffer) == KERN_SUCCESS else { continue }
            let path = String(cString: pathBuffer)
            let normalizedPath = path.hasPrefix("IOService:") ? String(path.dropFirst("IOService:".count)) : path
            guard !normalizedPath.isEmpty,
                  normalizedLocation.hasPrefix(normalizedPath) || normalizedPath.hasPrefix(normalizedLocation) else {
                continue
            }
            guard let prop = IORegistryEntryCreateCFProperty(service, "Transport" as CFString, kCFAllocatorDefault, 0)?
                .takeRetainedValue(),
                  let transport = prop as? [String: Any],
                  let downstream = transport["Downstream"] as? String else {
                continue
            }
            return downstream
        }
        return nil
    }

    private static func boolFlag(in dict: [String: Any]?, key: String) -> Bool {
        guard let raw = dict?[key] else { return false }
        if let boolValue = raw as? Bool {
            return boolValue
        }
        if let numberValue = raw as? NSNumber {
            return numberValue.intValue != 0
        }
        if let intValue = raw as? Int {
            return intValue != 0
        }
        return false
    }

    private static func hasIODisplayLocation(in dict: [String: Any]?) -> Bool {
        guard let raw = dict?["IODisplayLocation"] else { return false }
        if let str = raw as? String {
            return !str.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
        return true
    }

    private func lookupProductName(for id: CGDirectDisplayID, infoDict: [String: Any]? = nil) -> String? {
        guard let dict = infoDict ?? copyDisplayInfoDictionary(for: id),
              let names = dict["DisplayProductName"] as? [String: String],
              !names.isEmpty else {
            return nil
        }
        let preferredLocales = [
            Locale.current.identifier,
            "zh_CN",
            "zh-Hans",
            "en_US",
        ]
        for key in preferredLocales {
            if let value = names[key], !value.isEmpty {
                return value
            }
        }
        return names.values.first
    }
}

/// 单屏幕独立纯黑色彩传输曲线控制（绝不断开 DP 视频链路与 macOS 显示拓扑）：
/// - 熄屏时仅保存目标外接屏原 RGB Gamma 表，再将其传输曲线置为全 0 纯黑输出；
/// - 唤醒时仅恢复该屏幕保存的原 Gamma 表，确保多台显示器各自独立熄屏/唤醒互不干扰；
/// - 应用退出或切源时调用 `restoreAll()` 还原系统 ColorSync 曲线，杜绝残留黑屏。
final class DisplayBlankingTransfer {
    static let shared = DisplayBlankingTransfer()

    private struct SavedGammaTable {
        let sampleCount: UInt32
        let red: [CGGammaValue]
        let green: [CGGammaValue]
        let blue: [CGGammaValue]
    }

    private let lock = NSLock()
    private var savedTables: [CGDirectDisplayID: SavedGammaTable] = [:]
    private var blankedDisplayIds: Set<CGDirectDisplayID> = []

    @discardableResult
    static func blank(displayId: CGDirectDisplayID) -> Bool {
        shared.blank(displayId: displayId)
    }

    static func restore(displayId: CGDirectDisplayID) {
        shared.restore(displayId: displayId)
    }

    static func restoreAll() {
        shared.restoreAll()
    }

    func isBlanked(_ displayId: CGDirectDisplayID) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return blankedDisplayIds.contains(displayId)
    }

    var hasBlankedDisplays: Bool {
        lock.lock()
        defer { lock.unlock() }
        return !blankedDisplayIds.isEmpty
    }

    /// 对指定外接屏写入纯黑传输曲线（绝不触碰内置屏、不断开 DP 拓扑）
    @discardableResult
    func blank(displayId: CGDirectDisplayID) -> Bool {
        guard displayId != 0, CGDisplayIsBuiltin(displayId) == 0 else {
            return false
        }

        lock.lock()
        let needsSave = savedTables[displayId] == nil
        lock.unlock()

        if needsSave, let table = captureGammaTable(for: displayId) {
            lock.lock()
            if savedTables[displayId] == nil {
                savedTables[displayId] = table
            }
            lock.unlock()
        }

        let status = CGSetDisplayTransferByFormula(
            displayId,
            0, 0, 1,
            0, 0, 1,
            0, 0, 1
        )
        if status == .success {
            lock.lock()
            blankedDisplayIds.insert(displayId)
            lock.unlock()
            return true
        }
        return false
    }

    /// 仅恢复指定屏幕的原 RGB Gamma 表，不影响其他仍处于熄屏态的屏幕
    func restore(displayId: CGDirectDisplayID) {
        guard displayId != 0 else { return }

        lock.lock()
        let wasBlanked = blankedDisplayIds.remove(displayId) != nil
        let saved = savedTables.removeValue(forKey: displayId)
        let remainingBlanked = blankedDisplayIds
        lock.unlock()

        guard wasBlanked || saved != nil else { return }

        if let saved, saved.sampleCount > 0 {
            let status = saved.red.withUnsafeBufferPointer { rPtr in
                saved.green.withUnsafeBufferPointer { gPtr in
                    saved.blue.withUnsafeBufferPointer { bPtr in
                        CGSetDisplayTransferByTable(
                            displayId,
                            saved.sampleCount,
                            rPtr.baseAddress,
                            gPtr.baseAddress,
                            bPtr.baseAddress
                        )
                    }
                }
            }
            if status == .success {
                return
            }
        }

        CGDisplayRestoreColorSyncSettings()
        for otherId in remainingBlanked {
            _ = CGSetDisplayTransferByFormula(otherId, 0, 0, 1, 0, 0, 1, 0, 0, 1)
        }
    }

    /// 恢复全部屏幕色彩曲线（应用退出 / 切换信号源时调用，同步清理软件 Gamma 调光表）
    func restoreAll() {
        lock.lock()
        let hadAny = !blankedDisplayIds.isEmpty || !savedTables.isEmpty
        blankedDisplayIds.removeAll()
        savedTables.removeAll()
        lock.unlock()

        SoftwareGammaDimmer.shared.restoreAll()

        if hadAny {
            CGDisplayRestoreColorSyncSettings()
        }
    }

    private func captureGammaTable(for displayId: CGDirectDisplayID) -> SavedGammaTable? {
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
        return SavedGammaTable(
            sampleCount: sampleCount,
            red: Array(red.prefix(count)),
            green: Array(green.prefix(count)),
            blue: Array(blue.prefix(count))
        )
    }
}

/// 实屏校准 AppKit Cocoa 全局屏幕坐标（左下角原点、Y 向上）与 CoreGraphics 全局屏幕坐标（主屏左上角原点、Y 向下）纯转换辅助。
enum CalibrationCoordinateTransform {
    /// 将 Cocoa 全局屏幕坐标（如 `NSEvent.mouseLocation`）转换为 CoreGraphics 全局坐标（主屏左上角原点，Y 向下）。
    static func cocoaScreenPointToCG(_ cocoaPoint: CGPoint, primaryScreenHeight: CGFloat) -> CGPoint {
        CGPoint(x: cocoaPoint.x, y: primaryScreenHeight - cocoaPoint.y)
    }

    /// 将 CoreGraphics 全局坐标转换为 Cocoa 全局屏幕坐标（左下角原点，Y 向上）。
    static func cgPointToCocoaScreen(_ cgPoint: CGPoint, primaryScreenHeight: CGFloat) -> CGPoint {
        CGPoint(x: cgPoint.x, y: primaryScreenHeight - cgPoint.y)
    }

    /// 将 Cocoa 全局矩形转换为 CoreGraphics 全局矩形。
    static func cocoaScreenRectToCG(_ cocoaRect: CGRect, primaryScreenHeight: CGFloat) -> CGRect {
        CGRect(
            x: cocoaRect.origin.x,
            y: primaryScreenHeight - (cocoaRect.origin.y + cocoaRect.size.height),
            width: cocoaRect.size.width,
            height: cocoaRect.size.height
        )
    }

    /// 将 CoreGraphics 全局矩形转换为 Cocoa 全局矩形。
    static func cgRectToCocoaScreen(_ cgRect: CGRect, primaryScreenHeight: CGFloat) -> CGRect {
        CGRect(
            x: cgRect.origin.x,
            y: primaryScreenHeight - (cgRect.origin.y + cgRect.size.height),
            width: cgRect.size.width,
            height: cgRect.size.height
        )
    }

    /// 将 AppKit 鼠标拖拽增量（`NSEvent.deltaX` / `NSEvent.deltaY`，与 `CGEvent.mouseEventDeltaX/Y` 同向，向下为正）
    /// 规范化为 `(dx, dy)`；若事件增量为 0 且提供了前后 Cocoa 屏幕坐标，则对 Cocoa Y 差值取反得到向下为正的 CG 增量。
    static func appKitDragDeltaToCG(
        eventDeltaX: CGFloat,
        eventDeltaY: CGFloat,
        previousCocoaPoint: CGPoint? = nil,
        currentCocoaPoint: CGPoint? = nil
    ) -> (dx: Double, dy: Double) {
        let rawDx = Double(eventDeltaX)
        let rawDy = Double(eventDeltaY)
        if rawDx.isFinite && rawDy.isFinite && (abs(rawDx) > 1e-9 || abs(rawDy) > 1e-9) {
            return (dx: rawDx, dy: rawDy)
        }
        if let prev = previousCocoaPoint, let curr = currentCocoaPoint {
            return (dx: Double(curr.x - prev.x), dy: Double(-(curr.y - prev.y)))
        }
        return (dx: 0.0, dy: 0.0)
    }
}
