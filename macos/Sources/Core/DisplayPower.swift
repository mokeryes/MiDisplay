import CoreGraphics
import Darwin
import Foundation
import IOKit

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
    let rotationDegrees: Int
    let refreshRateHz: Int?
    let bounds: CGRect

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
        bounds: CGRect = .zero
    ) {
        self.id = id
        self.name = name
        self.isBuiltin = isBuiltin
        self.isActive = isActive
        self.isOnline = isOnline
        self.isMain = isMain
        self.width = width
        self.height = height
        self.rotationDegrees = Self.normalizeRotation(rotationDegrees)
        if let hz = refreshRateHz, hz > 0 {
            self.refreshRateHz = hz
        } else {
            self.refreshRateHz = nil
        }
        self.bounds = bounds
    }

    /// 规范化旋转角度为 0 / 90 / 180 / 270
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
    /// 防止用户关闭最后一台激活中的显示器导致全黑无法操作
    static func canDisable(displayId: CGDirectDisplayID, among displays: [SystemDisplayInfo]) -> Bool {
        let activeDisplays = displays.filter(\.isActive)
        guard activeDisplays.contains(where: { $0.id == displayId }) else {
            return false
        }
        return activeDisplays.count > 1
    }

    /// 外接屏全部断开导致全机 0 台激活屏幕时，是否应触发防全黑自动恢复
    static func shouldAutoRecoverHeadless(displays: [SystemDisplayInfo], isTopologyRebuildBusy: Bool) -> Bool {
        guard !isTopologyRebuildBusy else { return false }
        guard !displays.isEmpty, !displays.contains(where: \.isActive) else { return false }
        return true
    }

    /// 全机 0 台激活屏幕时按优先级收集待恢复的显示器 ID（内置屏优先 → 已记录软关闭屏 → 其他在线软关闭屏，去重）
    static func headlessRecoveryTargets(
        displays: [SystemDisplayInfo],
        trackedDisabledIds: Set<CGDirectDisplayID>
    ) -> [CGDirectDisplayID] {
        guard !displays.contains(where: \.isActive) else { return [] }

        var seen = Set<CGDirectDisplayID>()
        var targets: [CGDirectDisplayID] = []

        func appendUnique(_ id: CGDirectDisplayID) {
            guard id != 0, !seen.contains(id) else { return }
            seen.insert(id)
            targets.append(id)
        }

        // 1. 优先恢复所有未激活的内置屏（即使 trackedDisabledIds 曾被清空也能自愈点亮）
        for display in displays where display.isBuiltin && !display.isActive {
            appendUnique(display.id)
        }

        // 2. 其次恢复 trackedDisabledIds 中已知仍存在于 displays 且未激活的屏幕（按升序稳定排列）
        let inactiveIds = Set(displays.filter { !$0.isActive }.map(\.id))
        for id in trackedDisabledIds.sorted() where inactiveIds.contains(id) {
            appendUnique(id)
        }

        // 3. 兜底恢复其余在线但未激活的软关闭屏幕
        for display in displays where display.isOnline && !display.isActive {
            appendUnique(display.id)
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

/// 物理屏幕与用户自定义显示器配置的双向映射（纯函数，可单元测试）：
/// 1. 显式设置了 `linkedDisplayId` 的显示器优先精确匹配；
/// 2. 未显式绑定时，若自定义名称中含唯一明确刷新率（如 `144hz` / `160hz`）且未绑定外接屏中存在唯一匹配的 `refreshRateHz`，优先精准配对；
/// 3. 其余未绑定项按活跃优先 → 主屏优先 → DisplayID 稳定顺序一一兜底对应。
enum DisplayIdentityMapper {
    struct MonitorEntry: Equatable {
        let monitorId: UUID
        let displayName: String
        let linkedDisplayId: UInt32?
        let isOnline: Bool

        init(
            monitorId: UUID,
            displayName: String,
            linkedDisplayId: UInt32? = nil,
            isOnline: Bool = true
        ) {
            self.monitorId = monitorId
            self.displayName = displayName
            self.linkedDisplayId = linkedDisplayId
            self.isOnline = isOnline
        }
    }

    struct Mapping: Equatable {
        let monitorIdByDisplayId: [CGDirectDisplayID: UUID]
        let displayIdByMonitorId: [UUID: CGDirectDisplayID]
    }

    private static let hzPattern = try? NSRegularExpression(
        pattern: #"(?:^|[^0-9])([0-9]{2,3})\s*[hH][zZ](?:$|[^A-Za-z0-9])"#,
        options: []
    )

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

    static func resolvedMonitorMap(
        displays: [SystemDisplayInfo],
        monitors: [MonitorEntry],
        includeInactiveForFallback: Bool = true
    ) -> Mapping {
        let externalDisplays = displays.filter { !$0.isBuiltin }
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

        // 1. 显式 linkedDisplayId 优先精确绑定（仅限外接屏）
        for monitor in monitors {
            guard let linkedId = monitor.linkedDisplayId,
                  !claimedDisplayIds.contains(linkedId),
                  !claimedMonitorIds.contains(monitor.monitorId),
                  externalDisplays.contains(where: { $0.id == linkedId }) else {
                continue
            }
            bind(displayId: linkedId, monitorId: monitor.monitorId)
        }

        // 2. 自动匹配候选集：仅尚未显式指定 linkedDisplayId 的显示器与尚未被占用的外接屏
        let autoCandidates = monitors.filter { $0.linkedDisplayId == nil && !claimedMonitorIds.contains($0.monitorId) }
        let fallbackDisplaysPool = externalDisplays.filter { display in
            !claimedDisplayIds.contains(display.id) && (includeInactiveForFallback || display.isActive)
        }

        // 2a. 智能刷新率感知配对：自定义名称里的唯一 Hz 与未绑定外接屏的唯一 refreshRateHz 精准匹配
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

        // 2b. 稳定顺序兜底：活跃优先 → 主屏优先 → DisplayID 升序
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

    /// 当存在 2 台已映射物理屏幕的显示器配置（或恰好 2 台外接屏与 2 台配置）时，
    /// 基于当前实际生效的映射关系，返回交叉互换后的显式绑定字典 `[monitorId: newDisplayId]`。
    static func swappedBindings(
        displays: [SystemDisplayInfo],
        monitors: [MonitorEntry]
    ) -> [UUID: CGDirectDisplayID]? {
        let externalDisplays = displays.filter { !$0.isBuiltin }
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
        // 兜底：若恰好 2 台外接屏且 2 台配置，其中一台因陈旧 DisplayID 失配、另一台已映射，互换同时自愈绑定
        if externalDisplays.count == 2,
           monitors.count == 2,
           mappedPairs.count == 1,
           let mapped = mappedPairs.first,
           let otherMonitor = monitors.first(where: { $0.monitorId != mapped.monitorId }),
           let otherDisplay = externalDisplays.first(where: { $0.id != mapped.displayId }) {
            return [
                mapped.monitorId: otherDisplay.id,
                otherMonitor.monitorId: mapped.displayId,
            ]
        }
        return nil
    }

    /// 引导页自动预选：挑选第一块尚未被已保存显示器占用的外接物理屏幕（活跃优先 → 主屏优先 → DisplayID 升序）。
    static func preferredUnboundExternalDisplayId(
        displays: [SystemDisplayInfo],
        existingMonitors: [MonitorEntry],
        excludingMonitorId: UUID? = nil
    ) -> CGDirectDisplayID? {
        let externalDisplays = displays.filter { !$0.isBuiltin }
        guard !externalDisplays.isEmpty else { return nil }

        let otherMonitors = existingMonitors.filter { $0.monitorId != excludingMonitorId }
        let explicitClaimed = Set(otherMonitors.compactMap(\.linkedDisplayId))
        let resolvedClaimed = Set(
            resolvedMonitorMap(displays: displays, monitors: otherMonitors).monitorIdByDisplayId.keys
        )

        let orderedExternal = externalDisplays.sorted { lhs, rhs in
            if lhs.isActive != rhs.isActive { return lhs.isActive }
            if lhs.isMain != rhs.isMain { return lhs.isMain }
            return lhs.id < rhs.id
        }

        if let untouched = orderedExternal.first(where: {
            !explicitClaimed.contains($0.id) && !resolvedClaimed.contains($0.id)
        }) {
            return untouched.id
        }
        if let notExplicitlyBound = orderedExternal.first(where: { !explicitClaimed.contains($0.id) }) {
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
        let isOnline: Bool
        let displayName: String

        init(
            monitorId: UUID,
            linkedDisplayId: UInt32?,
            isOnline: Bool,
            displayName: String = ""
        ) {
            self.monitorId = monitorId
            self.linkedDisplayId = linkedDisplayId
            self.isOnline = isOnline
            self.displayName = displayName
        }
    }

    /// 返回应接管亮度键的显示器 ID；返回 nil 表示放行给 macOS 原生亮度调节（如内置屏或目标离线）。
    static func resolveMonitor(
        atDisplayId displayId: CGDirectDisplayID,
        displays: [SystemDisplayInfo],
        monitors: [MonitorBinding]
    ) -> UUID? {
        // 鼠标在 MacBook 内置屏上时始终放行给系统原生亮度调节
        if let info = displays.first(where: { $0.id == displayId }), info.isBuiltin {
            return nil
        }

        // 1. 优先精确匹配已手动关联到该 macOS 屏幕的在线显示器
        if let exact = monitors.first(where: { $0.linkedDisplayId == displayId }) {
            return exact.isOnline ? exact.monitorId : nil
        }

        // 2. 自动兜底（含自定义名称刷新率智能配对 + 主屏/ID 稳定顺序兜底）
        let entries = monitors.map {
            DisplayIdentityMapper.MonitorEntry(
                monitorId: $0.monitorId,
                displayName: $0.displayName,
                linkedDisplayId: $0.linkedDisplayId,
                isOnline: $0.isOnline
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

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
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

        if let sym = coreDisplay.flatMap({ dlsym($0, "CoreDisplay_DisplayCreateInfoDictionary") }) {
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
        for disabledId in trackedDisabledIds {
            appendUnique(disabledId)
        }

        let clamshellClosed = Self.isClamshellClosed()
        var results: [SystemDisplayInfo] = []
        for id in orderedIds {
            let isBuiltin = CGDisplayIsBuiltin(id) != 0
            let isActive = CGDisplayIsActive(id) != 0
            let isOnline = CGDisplayIsOnline(id) != 0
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
            let isMain = CGDisplayIsMain(id) != 0
            let width = isActive ? Int(CGDisplayPixelsWide(id)) : 0
            let height = isActive ? Int(CGDisplayPixelsHigh(id)) : 0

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

            let name = resolveName(for: id, isBuiltin: isBuiltin, screenNames: screenNames)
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
                    bounds: bounds
                )
            )
        }

        return DisplayPowerPolicy.sorted(results)
    }

    /// 单独开启或关闭指定显示器（使用 .forSession 提交，确保重启后系统一定能恢复全部屏幕）
    @discardableResult
    func setDisplayEnabled(_ displayId: CGDirectDisplayID, enabled: Bool, currentDisplays: [SystemDisplayInfo]) -> Bool {
        guard let configureEnabledFn else { return false }
        if !enabled && !DisplayPowerPolicy.canDisable(displayId: displayId, among: currentDisplays) {
            return false
        }

        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else {
            return false
        }
        let status = configureEnabledFn(config, displayId, enabled)
        guard status == .success else {
            CGCancelDisplayConfiguration(config)
            return false
        }
        let committed = CGCompleteDisplayConfiguration(config, .forSession)
        if committed == .success {
            if enabled {
                trackedDisabledIds.remove(displayId)
            } else {
                trackedDisabledIds.insert(displayId)
            }
            return true
        }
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

    /// 防全黑自动恢复：当全机 0 台活跃屏幕时，按优先级重新开启内置屏或已软关闭的屏幕
    @discardableResult
    func recoverFromHeadlessIfNeeded(currentDisplays: [SystemDisplayInfo]? = nil) -> Bool {
        guard let configureEnabledFn else { return false }
        let displays = currentDisplays ?? listDisplays()
        let targets = DisplayPowerPolicy.headlessRecoveryTargets(
            displays: displays,
            trackedDisabledIds: trackedDisabledIds
        )
        guard !targets.isEmpty else { return false }

        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else {
            return false
        }
        var appliedTargets: [CGDirectDisplayID] = []
        for id in targets {
            if configureEnabledFn(config, id, true) == .success {
                appliedTargets.append(id)
            }
        }
        guard !appliedTargets.isEmpty else {
            CGCancelDisplayConfiguration(config)
            return false
        }
        let committed = CGCompleteDisplayConfiguration(config, .forSession)
        if committed == .success {
            for id in appliedTargets {
                trackedDisabledIds.remove(id)
            }
            return true
        }
        return false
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

    /// 重新打开所有由本应用关闭的显示器。
    /// 应用退出前调用（软关闭只能由本应用恢复，带着黑屏退出会让用户只能注销重登）；
    /// 启动时调用则用于收拾上次崩溃 / 被强杀遗留的黑屏。
    @discardableResult
    func restoreTrackedDisabled() -> Bool {
        let ids = trackedDisabledIds
        guard !ids.isEmpty else { return true }

        let knownIds = collectSystemKnownDisplayIds()
        var pendingRestore: [CGDirectDisplayID] = []
        for id in ids {
            if !knownIds.contains(id) || CGDisplayIsActive(id) != 0 {
                trackedDisabledIds.remove(id)
            } else {
                pendingRestore.append(id)
            }
        }
        guard !pendingRestore.isEmpty else { return true }

        func finalizeFailure() {
            // 提交失败时，非内置屏直接清理；内置屏（如合盖瞬间被拒绝）保留以便后续开盖/唤醒重试
            for id in pendingRestore where CGDisplayIsBuiltin(id) == 0 {
                trackedDisabledIds.remove(id)
            }
        }

        guard let configureEnabledFn else {
            finalizeFailure()
            return false
        }

        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else {
            finalizeFailure()
            return false
        }
        var appliedIds: [CGDirectDisplayID] = []
        var failedIds: [CGDirectDisplayID] = []
        for id in pendingRestore {
            if configureEnabledFn(config, id, true) == .success {
                appliedIds.append(id)
            } else {
                failedIds.append(id)
            }
        }
        guard !appliedIds.isEmpty else {
            CGCancelDisplayConfiguration(config)
            finalizeFailure()
            return false
        }
        let committed = CGCompleteDisplayConfiguration(config, .forSession) == .success
        if committed {
            for id in appliedIds {
                trackedDisabledIds.remove(id)
            }
            for id in failedIds where CGDisplayIsBuiltin(id) == 0 {
                trackedDisabledIds.remove(id)
            }
            return failedIds.isEmpty
        } else {
            finalizeFailure()
            return false
        }
    }

    /// 一键恢复所有已关闭的显示器
    @discardableResult
    func enableAllDisabled(currentDisplays: [SystemDisplayInfo]) -> Bool {
        guard let configureEnabledFn else { return false }
        let disabled = currentDisplays.filter { !$0.isActive }
        guard !disabled.isEmpty else { return true }

        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else {
            return false
        }
        var anyApplied = false
        for display in disabled {
            if configureEnabledFn(config, display.id, true) == .success {
                anyApplied = true
            }
        }
        guard anyApplied else {
            CGCancelDisplayConfiguration(config)
            return false
        }
        let committed = CGCompleteDisplayConfiguration(config, .forSession)
        if committed == .success {
            trackedDisabledIds.removeAll()
            return true
        }
        return false
    }

    private func resolveName(
        for id: CGDirectDisplayID,
        isBuiltin: Bool,
        screenNames: [CGDirectDisplayID: String]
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
        if let product = lookupProductName(for: id), !product.isEmpty {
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

        // 可变刷新率（VRR/ProMotion）导致当前模式返回 0Hz 时，尝试在全部显示模式中匹配当前模式或唯一刷新率
        guard let allModes = CGDisplayCopyAllDisplayModes(id, nil) as? [CGDisplayMode] else {
            return nil
        }
        if let exact = allModes.first(where: {
            $0.ioDisplayModeID == mode.ioDisplayModeID && $0.refreshRate.isFinite && $0.refreshRate > 0.5
        }) {
            let rounded = Int(exact.refreshRate.rounded())
            return rounded > 0 ? rounded : nil
        }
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
        return matchingGeometryRates.count == 1 ? matchingGeometryRates.first : nil
    }

    private func lookupProductName(for id: CGDirectDisplayID) -> String? {
        guard let coreDisplayInfoFn,
              let dict = coreDisplayInfoFn(id)?.takeRetainedValue() as? [String: Any],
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

    /// 恢复全部屏幕色彩曲线（应用退出 / 切换信号源时调用）
    func restoreAll() {
        lock.lock()
        let hadAny = !blankedDisplayIds.isEmpty || !savedTables.isEmpty
        blankedDisplayIds.removeAll()
        savedTables.removeAll()
        lock.unlock()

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
