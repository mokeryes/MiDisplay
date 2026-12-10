import CoreGraphics
import Darwin
import Foundation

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

    var subtitle: String {
        var parts: [String] = []
        if isBuiltin {
            parts.append("内置")
        } else if isMain {
            parts.append("主屏")
        } else {
            parts.append("外接")
        }
        if isActive && width > 0 && height > 0 {
            parts.append("\(width)×\(height)")
        } else if !isActive {
            parts.append(isOnline ? "已关闭" : "已断开")
        }
        return parts.joined(separator: " · ")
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

/// 根据鼠标所在 macOS 显示器决定亮度键目标（纯函数，可单元测试）
enum DisplayCursorResolver {
    struct MonitorBinding: Equatable {
        let monitorId: UUID
        let linkedDisplayId: UInt32?
        let isOnline: Bool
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

        // 2. 自动兜底：对尚未手动关联的外接活跃屏幕与尚未关联的已配置显示器按稳定顺序一一对应
        let explicitlyBoundDisplayIds = Set(monitors.compactMap(\.linkedDisplayId))
        let unlinkedExternalDisplays = displays
            .filter { !$0.isBuiltin && $0.isActive && !explicitlyBoundDisplayIds.contains($0.id) }
            .sorted {
                if $0.isMain != $1.isMain { return $0.isMain }
                return $0.id < $1.id
            }
        let unlinkedMonitors = monitors.filter { $0.linkedDisplayId == nil }

        guard let displayIndex = unlinkedExternalDisplays.firstIndex(where: { $0.id == displayId }),
              displayIndex < unlinkedMonitors.count else {
            return nil
        }
        let candidate = unlinkedMonitors[displayIndex]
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

        var results: [SystemDisplayInfo] = []
        for id in orderedIds {
            let isBuiltin = CGDisplayIsBuiltin(id) != 0
            let isActive = CGDisplayIsActive(id) != 0
            let isOnline = CGDisplayIsOnline(id) != 0
            let isMain = CGDisplayIsMain(id) != 0
            let width = isActive ? Int(CGDisplayPixelsWide(id)) : 0
            let height = isActive ? Int(CGDisplayPixelsHigh(id)) : 0

            if isActive {
                trackedDisabledIds.remove(id)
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
                    height: height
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

    /// 是否仍有由本应用关闭、尚未恢复的显示器
    var hasTrackedDisabledDisplays: Bool { !trackedDisabledIds.isEmpty }

    /// 重新打开所有由本应用关闭的显示器。
    /// 应用退出前调用（软关闭只能由本应用恢复，带着黑屏退出会让用户只能注销重登）；
    /// 启动时调用则用于收拾上次崩溃 / 被强杀遗留的黑屏。
    @discardableResult
    func restoreTrackedDisabled() -> Bool {
        let ids = trackedDisabledIds
        guard !ids.isEmpty else { return true }
        // 无论成败都清空记录：重启或重新登录后 ID 可能失效，不能让陈旧记录永久残留
        defer { trackedDisabledIds.removeAll() }
        guard let configureEnabledFn else { return false }

        var config: CGDisplayConfigRef?
        guard CGBeginDisplayConfiguration(&config) == .success, let config else {
            return false
        }
        var anyApplied = false
        for id in ids where CGDisplayIsActive(id) == 0 {
            if configureEnabledFn(config, id, true) == .success {
                anyApplied = true
            }
        }
        guard anyApplied else {
            CGCancelDisplayConfiguration(config)
            return true
        }
        return CGCompleteDisplayConfiguration(config, .forSession) == .success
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
