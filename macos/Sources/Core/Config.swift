import Foundation

struct SourceItem: Identifiable, Equatable {
    let id: Int
    let name: String

    /// 完整物理输入源目录（含 USB-C 30，用于协议编解码、既有配置兼容及支持 USB-C 的机型）
    static let all: [SourceItem] = [
        SourceItem(id: 29, name: "DP"),
        SourceItem(id: 23, name: "HDMI 1"),
        SourceItem(id: 24, name: "HDMI 2"),
        SourceItem(id: 30, name: "USB-C"),
    ]

    /// 完整物理输入源目录别名（显式包含 USB-C 30）
    static let allIncludingUsbC: [SourceItem] = all

    /// 默认物理输入源 ID（Redmi G Pro 27U 仅具备 DP 29 / HDMI 1 23 / HDMI 2 24，剔除幽灵 USB-C 30）
    static let defaultPhysicalIds: [Int] = [29, 23, 24]

    /// 默认物理输入源（仅 DP / HDMI 1 / HDMI 2）
    static let defaultPhysical: [SourceItem] = all.filter { defaultPhysicalIds.contains($0.id) }

    /// 默认受支持输入源别名
    static let defaultSupported: [SourceItem] = defaultPhysical

    /// 按显示器上报的 `inputs` 过滤可展示输入源；未传、为空或无合法项时回退 `defaultPhysical`。
    static func items(for supportedIds: [Int]?) -> [SourceItem] {
        guard let supportedIds, !supportedIds.isEmpty else {
            return defaultPhysical
        }
        let validSet = Set(supportedIds)
        let filtered = all.filter { validSet.contains($0.id) }
        return filtered.isEmpty ? defaultPhysical : filtered
    }

    static func filtered(supportedIds: Set<Int>?) -> [SourceItem] {
        items(for: supportedIds.map(Array.init))
    }
}

// MARK: - 传输通道与多显示器配置

enum TransportKind: String, Codable, Equatable, CaseIterable, Identifiable {
    case bluetooth
    case adb

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .bluetooth: return "蓝牙"
        case .adb: return "ADB"
        }
    }
}

struct BluetoothConfig: Codable, Equatable {
    var enabled: Bool
    var token: String
    var deviceId: String?
    var peripheralUUID: UUID?

    init(
        enabled: Bool = false,
        token: String = Config.defaultBleToken,
        deviceId: String? = nil,
        peripheralUUID: UUID? = nil
    ) {
        self.enabled = enabled
        self.token = token
        self.deviceId = Config.normalizeDeviceId(deviceId)
        self.peripheralUUID = peripheralUUID
    }

    var hasValidToken: Bool {
        let trimmed = token.trimmingCharacters(in: .whitespacesAndNewlines)
        return !trimmed.isEmpty && (try? BleProtocol.Command.auth(token).encode()) != nil
    }

    /// 是否已保存过有效的蓝牙配对凭证（非默认占位 Token，或已绑定设备 ID/外设/开启态）
    var hasPairedCredentials: Bool {
        guard hasValidToken else { return false }
        let trimmed = token.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed != Config.defaultBleToken {
            return true
        }
        return enabled || deviceId != nil || peripheralUUID != nil
    }

    var isValid: Bool {
        enabled && hasValidToken
    }
}

struct AdbConfig: Codable, Equatable {
    var enabled: Bool
    var address: String

    init(enabled: Bool = false, address: String = "") {
        self.enabled = enabled
        self.address = address
    }

    var normalizedAddress: String? {
        Config.normalize(address)
    }

    var isValid: Bool {
        enabled && normalizedAddress != nil
    }
}

struct MonitorProfile: Identifiable, Codable, Equatable {
    let id: UUID
    var name: String
    var bluetooth: BluetoothConfig
    var adb: AdbConfig
    /// 关联的 macOS 物理显示器 ID（CGDirectDisplayID），用于按鼠标所在屏幕路由亮度键
    var linkedDisplayId: UInt32?
    /// 关联物理屏幕的稳定 CoreGraphics UUID（大写），跨插拔 / 重启 / DisplayID 复用保持不变
    var linkedDisplayUUID: String?
    /// 关联物理屏幕的 EDID 厂商 / 型号（便于诊断与后续迁移）
    var linkedVendorId: UInt32?
    var linkedModelId: UInt32?
    /// 关联物理屏幕的系统识别名称缓存（当 `name` 留空时回退展示，如 `Mi Monitor (2)`）
    var fallbackName: String?
    /// 用户是否通过“互换对应”显式覆盖了物理屏幕绑定（为 true 时禁止方向自愈自动撤销）
    var manualDisplayOverride: Bool?

    init(
        id: UUID = UUID(),
        name: String = "",
        bluetooth: BluetoothConfig = BluetoothConfig(),
        adb: AdbConfig = AdbConfig(),
        linkedDisplayId: UInt32? = nil,
        fallbackName: String? = nil,
        linkedDisplayUUID: String? = nil,
        linkedVendorId: UInt32? = nil,
        linkedModelId: UInt32? = nil,
        manualDisplayOverride: Bool? = nil
    ) {
        self.id = id
        self.name = name
        self.bluetooth = bluetooth
        self.adb = adb
        self.linkedDisplayId = linkedDisplayId
        self.fallbackName = fallbackName
        self.linkedDisplayUUID = linkedDisplayUUID
        self.linkedVendorId = linkedVendorId
        self.linkedModelId = linkedModelId
        self.manualDisplayOverride = manualDisplayOverride
    }

    /// 用户显式填写的自定义名称；留空时返回 nil（界面与全局回退到系统识别名）
    var customName: String? {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    /// 优先显示自定义名称，留空时依次回退实时系统屏幕名、缓存系统名与默认型号名
    func resolvedName(systemDisplayName: String?) -> String {
        if let customName {
            return customName
        }
        if let sys = systemDisplayName?.trimmingCharacters(in: .whitespacesAndNewlines), !sys.isEmpty {
            return sys
        }
        if let fallback = fallbackName?.trimmingCharacters(in: .whitespacesAndNewlines), !fallback.isEmpty {
            return fallback
        }
        return "Redmi G Pro 27U"
    }

    var displayName: String {
        resolvedName(systemDisplayName: nil)
    }

    var hasBluetooth: Bool { bluetooth.isValid }
    var hasAdb: Bool { adb.isValid }
    var hasAnyTransport: Bool { hasBluetooth || hasAdb }
    var hasDualTransport: Bool { hasBluetooth && hasAdb }
}

extension MonitorProfile {
    /// 把配置绑定到某块物理智能屏：同时固化会话内 DisplayID 与跨插拔稳定的 UUID / EDID 厂商型号。
    mutating func bindDisplayIdentity(to display: SystemDisplayInfo) {
        linkedDisplayId = display.id
        linkedDisplayUUID = display.displayUUID
        linkedVendorId = display.vendorId
        linkedModelId = display.modelId
    }

    /// 解除与物理屏的绑定（DisplayID 与稳定身份一并清除）
    mutating func clearDisplayIdentity() {
        linkedDisplayId = nil
        linkedDisplayUUID = nil
        linkedVendorId = nil
        linkedModelId = nil
        manualDisplayOverride = nil
    }
}

// MARK: - 屏幕列表与 IP 拖拽绑定纯逻辑引擎（与 SwiftUI 解耦，便于单测）

struct ScreenIpSlot: Equatable {
    let displayId: UInt32
    var isBuiltin: Bool
    var adbIp: String
    var adbEnabled: Bool
    var blePaired: Bool
    var bleEnabled: Bool

    init(
        displayId: UInt32,
        isBuiltin: Bool,
        adbIp: String = "",
        adbEnabled: Bool = false,
        blePaired: Bool = false,
        bleEnabled: Bool = false
    ) {
        self.displayId = displayId
        self.isBuiltin = isBuiltin
        self.adbIp = adbIp
        self.adbEnabled = adbEnabled
        self.blePaired = blePaired
        self.bleEnabled = bleEnabled
    }
}

enum ScreenIpDropSource: Equatable {
    case screen(displayId: UInt32)
    case pool(ip: String)

    var payloadString: String {
        switch self {
        case .screen(let displayId):
            return "midisplay-screen:\(displayId)"
        case .pool(let ip):
            return "midisplay-pool:\(ip)"
        }
    }

    static func parse(_ raw: String) -> ScreenIpDropSource? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.hasPrefix("midisplay-screen:"),
           let id = UInt32(trimmed.dropFirst("midisplay-screen:".count)) {
            return .screen(displayId: id)
        }
        if trimmed.hasPrefix("midisplay-pool:") {
            let ipPart = String(trimmed.dropFirst("midisplay-pool:".count))
            if let normalized = Config.normalize(ipPart) {
                return .pool(ip: normalized)
            }
            return nil
        }
        if let normalized = Config.normalize(trimmed) {
            return .pool(ip: normalized)
        }
        return nil
    }
}

struct ScreenIpAssignmentResult: Equatable {
    var slots: [ScreenIpSlot]
    var unassignedIps: [String]
    var changed: Bool
}

enum ScreenIpBindingEngine {
    /// 将新扫描发现的 IP 预分配到尚无 IP 的外接屏幕草稿槽位；超出外接屏数量或曾被用户主动解绑的 IP 归入 `unassignedIps`。
    static func reconcileDiscoveredIps(
        discoveredIps: [String],
        slots: [ScreenIpSlot],
        unassignedIps: [String],
        explicitlyUnboundIps: Set<String> = [],
        reservedIps: Set<String> = []
    ) -> ScreenIpAssignmentResult {
        var nextSlots = slots
        // 已配置在其他已保存显示器（如仅无线在线、未接视频线的离线项）上的 IP 绝不进入「待分配 IP」
        let reserved = Set(reservedIps.compactMap { Config.normalize($0) })
        var assignedIps = Set<String>()
        for slot in nextSlots where !slot.isBuiltin {
            if let normalized = Config.normalize(slot.adbIp) {
                assignedIps.insert(normalized)
            }
        }

        var nextUnassigned: [String] = []
        var seenUnassigned = Set<String>()
        for raw in unassignedIps {
            let normalized = Config.normalize(raw) ?? raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !normalized.isEmpty, !assignedIps.contains(normalized), !reserved.contains(normalized) else { continue }
            if seenUnassigned.insert(normalized).inserted {
                nextUnassigned.append(normalized)
            }
        }

        var changed = (nextUnassigned != unassignedIps)

        var normalizedDiscovered: [String] = []
        var seenDiscovered = Set<String>()
        for raw in discoveredIps {
            guard let normalized = Config.normalize(raw) else { continue }
            if seenDiscovered.insert(normalized).inserted {
                normalizedDiscovered.append(normalized)
            }
        }

        for ip in normalizedDiscovered {
            if assignedIps.contains(ip) || seenUnassigned.contains(ip) || reserved.contains(ip) {
                continue
            }
            if explicitlyUnboundIps.contains(ip) {
                nextUnassigned.append(ip)
                seenUnassigned.insert(ip)
                changed = true
                continue
            }
            if let freeIdx = nextSlots.firstIndex(where: {
                !$0.isBuiltin && $0.adbIp.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            }) {
                nextSlots[freeIdx].adbIp = ip
                nextSlots[freeIdx].adbEnabled = true
                assignedIps.insert(ip)
                changed = true
            } else {
                nextUnassigned.append(ip)
                seenUnassigned.insert(ip)
                changed = true
            }
        }

        return ScreenIpAssignmentResult(
            slots: nextSlots,
            unassignedIps: nextUnassigned,
            changed: changed
        )
    }

    /// 拖拽投放规则：
    /// - 屏幕 A -> 屏幕 B（均须为外接屏且 A != B）：若 B 原有 IP 则互换；若 B 原无 IP 则转移，并清空 A（未配对蓝牙时同步关闭 BLE）。
    /// - 待分配池 -> 屏幕 B：填入 B 并开启无线 ADB；若 B 原有不同 IP，则原 IP 退回待分配池。
    /// - 拖入内置屏或同屏拖放将被忽略。
    static func applyDrop(
        source: ScreenIpDropSource,
        targetDisplayId: UInt32,
        slots: [ScreenIpSlot],
        unassignedIps: [String]
    ) -> ScreenIpAssignmentResult {
        var nextSlots = slots
        var nextUnassigned = unassignedIps

        guard let targetIdx = nextSlots.firstIndex(where: { $0.displayId == targetDisplayId }),
              !nextSlots[targetIdx].isBuiltin else {
            return ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false)
        }

        switch source {
        case .screen(let fromDisplayId):
            guard fromDisplayId != targetDisplayId,
                  let sourceIdx = nextSlots.firstIndex(where: { $0.displayId == fromDisplayId }),
                  !nextSlots[sourceIdx].isBuiltin else {
                return ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false)
            }

            let sourceIp = nextSlots[sourceIdx].adbIp.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !sourceIp.isEmpty else {
                return ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false)
            }
            let targetIp = nextSlots[targetIdx].adbIp.trimmingCharacters(in: .whitespacesAndNewlines)

            if !targetIp.isEmpty {
                // 互换两块屏幕绑定的 IP
                nextSlots[targetIdx].adbIp = sourceIp
                nextSlots[targetIdx].adbEnabled = true
                nextSlots[sourceIdx].adbIp = targetIp
                nextSlots[sourceIdx].adbEnabled = true
            } else {
                // 转移 IP 到目标屏幕，源屏幕清空解绑还原为普通屏（若未配对蓝牙）
                nextSlots[targetIdx].adbIp = sourceIp
                nextSlots[targetIdx].adbEnabled = true
                nextSlots[sourceIdx].adbIp = ""
                nextSlots[sourceIdx].adbEnabled = false
                if !nextSlots[sourceIdx].blePaired {
                    nextSlots[sourceIdx].bleEnabled = false
                }
            }

            return ScreenIpAssignmentResult(slots: nextSlots, unassignedIps: nextUnassigned, changed: true)

        case .pool(let rawIp):
            guard let draggedIp = Config.normalize(rawIp) else {
                return ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false)
            }
            nextUnassigned.removeAll { (Config.normalize($0) ?? $0) == draggedIp }
            let existingTargetIp = nextSlots[targetIdx].adbIp.trimmingCharacters(in: .whitespacesAndNewlines)
            let normalizedExisting = Config.normalize(existingTargetIp) ?? existingTargetIp
            if !normalizedExisting.isEmpty && normalizedExisting != draggedIp && !nextUnassigned.contains(normalizedExisting) {
                nextUnassigned.append(normalizedExisting)
            }
            nextSlots[targetIdx].adbIp = draggedIp
            nextSlots[targetIdx].adbEnabled = true
            return ScreenIpAssignmentResult(slots: nextSlots, unassignedIps: nextUnassigned, changed: true)
        }
    }

    /// 解除某块外接屏幕的 IP 绑定：IP 退回 `unassignedIps`；若该屏也未配对启用蓝牙，`shouldRemoveProfile` 为 true。
    static func unbindIp(
        displayId: UInt32,
        slots: [ScreenIpSlot],
        unassignedIps: [String]
    ) -> (result: ScreenIpAssignmentResult, unboundIp: String?, shouldRemoveProfile: Bool) {
        var nextSlots = slots
        var nextUnassigned = unassignedIps

        guard let idx = nextSlots.firstIndex(where: { $0.displayId == displayId }),
              !nextSlots[idx].isBuiltin else {
            return (
                ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false),
                nil,
                false
            )
        }

        let rawIp = nextSlots[idx].adbIp.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !rawIp.isEmpty else {
            return (
                ScreenIpAssignmentResult(slots: slots, unassignedIps: unassignedIps, changed: false),
                nil,
                false
            )
        }

        let normalized = Config.normalize(rawIp) ?? rawIp
        if !nextUnassigned.contains(normalized) {
            nextUnassigned.append(normalized)
        }
        nextSlots[idx].adbIp = ""
        nextSlots[idx].adbEnabled = false

        let shouldRemoveProfile = !nextSlots[idx].blePaired && !nextSlots[idx].bleEnabled
        return (
            ScreenIpAssignmentResult(slots: nextSlots, unassignedIps: nextUnassigned, changed: true),
            normalized,
            shouldRemoveProfile
        )
    }

    /// 两阶段蓝牙前置门禁：已配对蓝牙凭证，或无线 ADB 已开启且连通验证通过时解锁。
    static func isBluetoothCardUnlocked(
        adbEnabled: Bool,
        adbVerified: Bool,
        blePaired: Bool
    ) -> Bool {
        blePaired || (adbEnabled && adbVerified)
    }
}

enum VolumeKeyTarget: Codable, Equatable {
    case cursor
    case selected
    case monitor(UUID)
}

// MARK: - 配置持久化（UserDefaults + 旧版单显示器自动迁移）

enum Config {
    static let defaultBleToken = "MonitorSwitchBLE"
    static let legacyBundleDomain = "com.wuhan.monitorswitch"
    private static let migratedLegacyDomainKey = "MiDisplay.migratedFromLegacyDomain.v1"

    // 新版多显示器配置键（保持键名不变以确保跨版本 100% 无损兼容）
    private static let monitorsKey = "MonitorSwitch.monitors.v2"
    static let hostIdKey = "MiDisplay.hostId"
    private static let selectedMonitorKey = "MonitorSwitch.selectedMonitorId"
    private static let captureVolumeKeysKey = "MonitorSwitch.captureVolumeKeys"
    private static let captureBrightnessKeysKey = "MonitorSwitch.captureBrightnessKeys"
    private static let volumeKeyTargetKey = "MonitorSwitch.volumeKeyTarget"
    static let brightnessKeyTargetKey = "MonitorSwitch.brightnessKeyTarget"
    private static let showDockIconKey = "MonitorSwitch.showDockIcon"
    private static let onboardingCompletedKey = "MonitorSwitch.onboardingCompleted"
    static let showMonitorVolumeOsdKey = "MiDisplay.showMonitorVolumeOsd"
    static let showScreenHudOverlayKey = "MiDisplay.showScreenHudOverlay"
    static let showPictureControlsInPanelKey = "MiDisplay.panel.showPictureControls"
    static let showDisplayPowerInPanelKey = "MiDisplay.panel.showDisplayPower"
    static let showTopologyRebuildInPanelKey = "MiDisplay.panel.showTopologyRebuild"
    static let showAudioMixerInPanelKey = "MiDisplay.showAudioMixerInPanel"
    static let autoSpeakerAecKey = "MiDisplay.audio.autoSpeakerAec"
    static let audioExpandedColumnKey = "MiDisplay.audioMixer.expandedCol"
    static let audioRouterExpandedKey = "MiDisplay.audioRouter.expanded"
    static let audioRouterViewModeKey = "MiDisplay.audioRouter.viewMode"
    static let audioMicExpandedKey = "MiDisplay.audioRouter.micExpanded"
    static let audioFocusedOutputIdKey = "MiDisplay.audioRouter.focusedOutputId"
    static let offHostAutoDisconnectEnabledKey = "MiDisplay.offHostAutoDisconnect.enabled"
    static let debugLoggingEnabledKey = "MiDisplay.diagnostics.debugLoggingEnabled"
    static let clipboardSyncEnabledKey = "MiDisplay.synergy.clipboardSyncEnabled"
    static let transferEngineV3EnabledKey = TransferEngineV3Config.userDefaultsKey
    static let kvmEngineV3EnabledKey = KvmEngineV3Config.userDefaultsKey
    static let defaultPasteDirectoryKey = "MiDisplay.synergy.defaultPasteDirectory"
    static let softKvmEnabledKey = "MiDisplay.synergy.softKvmEnabled"
    static let softKvmToggleHotkeyKey = "MiDisplay.synergy.softKvmToggleHotkey"
    /// 旧版 Hold-to-Cross 配置键（仅用于首次升级自动迁移为 Toggle 默认快捷键 `⌃ + ⌘ + K`）
    static let softKvmTriggerConfigKey = "MiDisplay.synergy.softKvmTriggerConfig"
    static let softKvmSwapCmdCtrlKey = "MiDisplay.synergy.softKvmSwapCmdCtrl"
    static let softKvmSwitchFocusFollowKey = "MiDisplay.synergy.softKvmSwitchFocusFollow"
    static let softKvmCrossMouseSpeedKeyPrefix = "MiDisplay.synergy.crossMouseSpeed."
    /// 旧版主从角色配置键（Soft KVM v2 已彻底对等无主从，仅保留只读兼容解码并静默忽略）
    static let softKvmRoleKey = "MiDisplay.synergy.softKvmRole"
    static let softKvmControllerHostIdKey = "MiDisplay.synergy.softKvmControllerHostId"
    static let softKvmRoleUpdatedAtMsKey = "MiDisplay.synergy.softKvmRoleUpdatedAtMs"

    // 旧版单显示器配置键（仅用于首次升级无损迁移）
    static let legacyDeviceAddressKey = "MonitorSwitch.deviceAddress"
    static let legacyConnectionModeKey = "MonitorSwitch.connectionMode"
    static let legacyBleTokenKey = "MonitorSwitch.bleToken"
    static let legacyBlePeripheralKey = "MonitorSwitch.blePeripheralUUID"

    /// 从旧版 `com.wuhan.monitorswitch` UserDefaults 域无损迁移全部配置（显示器、Token、快捷键、偏好开关等）。
    /// - 仅在首次切换到 `com.midisplay.app` 域时执行一次；
    /// - 已存在于目标域的键绝不被覆盖，确保老用户升级零丢失。
    @discardableResult
    static func migrateLegacyDomainIfNeeded(
        to target: UserDefaults = .standard,
        from legacySuiteName: String = legacyBundleDomain
    ) -> Bool {
        guard !target.bool(forKey: migratedLegacyDomainKey) else { return false }
        guard let legacy = UserDefaults(suiteName: legacySuiteName) else {
            target.set(true, forKey: migratedLegacyDomainKey)
            return false
        }
        return migrateLegacyDomainIfNeeded(to: target, from: legacy, domainName: legacySuiteName)
    }

    @discardableResult
    static func migrateLegacyDomainIfNeeded(
        to target: UserDefaults,
        from source: UserDefaults,
        domainName: String
    ) -> Bool {
        guard !target.bool(forKey: migratedLegacyDomainKey) else { return false }
        defer { target.set(true, forKey: migratedLegacyDomainKey) }

        guard let legacyDict = source.persistentDomain(forName: domainName), !legacyDict.isEmpty else {
            return false
        }
        var copiedAny = false
        for (key, value) in legacyDict where key.hasPrefix("MonitorSwitch.") {
            if target.object(forKey: key) == nil {
                target.set(value, forKey: key)
                copiedAny = true
            }
        }
        return copiedAny
    }

    static func loadMonitors(from defaults: UserDefaults = .standard) -> [MonitorProfile] {
        if let data = defaults.data(forKey: monitorsKey),
           let decoded = try? JSONDecoder().decode([MonitorProfile].self, from: data) {
            return decoded
        }

        // 检查是否存在旧版单设备配置；仅当用户确实配置过旧版时自动迁移
        let legacyAddress = defaults.string(forKey: legacyDeviceAddressKey).flatMap(normalize)
        let legacyMode = defaults.string(forKey: legacyConnectionModeKey)
        let legacyToken = defaults.string(forKey: legacyBleTokenKey)
        let legacyPeripheral = defaults.string(forKey: legacyBlePeripheralKey).flatMap(UUID.init(uuidString:))

        let hasLegacyConfig = legacyAddress != nil || legacyMode != nil || legacyToken != nil || legacyPeripheral != nil
        guard hasLegacyConfig else { return [] }

        let bleEnabled = legacyMode == "bluetooth" || (legacyMode == nil && legacyAddress == nil)
        let adbEnabled = legacyAddress != nil && (legacyMode == "adb" || legacyMode == nil || legacyMode == "bluetooth")
        // 如果旧版明确切到了 bluetooth 但之前也存过 ADB IP，保留两者并启用双通道主备
        let profile = MonitorProfile(
            name: "Redmi G Pro 27U",
            bluetooth: BluetoothConfig(
                enabled: bleEnabled,
                token: legacyToken ?? defaultBleToken,
                deviceId: nil,
                peripheralUUID: legacyPeripheral
            ),
            adb: AdbConfig(
                enabled: adbEnabled,
                address: legacyAddress ?? ""
            )
        )
        let migrated = profile.hasAnyTransport ? [profile] : []
        if !migrated.isEmpty {
            saveMonitors(migrated, to: defaults)
            defaults.set(true, forKey: onboardingCompletedKey)
        }
        return migrated
    }

    static func saveMonitors(_ monitors: [MonitorProfile], to defaults: UserDefaults = .standard) {
        if let data = try? JSONEncoder().encode(monitors) {
            defaults.set(data, forKey: monitorsKey)
        }
    }

    static var monitors: [MonitorProfile] {
        get { loadMonitors() }
        set { saveMonitors(newValue) }
    }

    static var selectedMonitorId: UUID? {
        get { UserDefaults.standard.string(forKey: selectedMonitorKey).flatMap(UUID.init(uuidString:)) }
        set {
            if let newValue {
                UserDefaults.standard.set(newValue.uuidString, forKey: selectedMonitorKey)
            } else {
                UserDefaults.standard.removeObject(forKey: selectedMonitorKey)
            }
        }
    }

    /// 本机持久端口租约身份：8 位大写十六进制，首次访问时生成并写入 UserDefaults（`MiDisplay.hostId`）
    static var hostId: String {
        hostId(in: .standard)
    }

    static func hostId(in defaults: UserDefaults) -> String {
        if let existing = defaults.string(forKey: hostIdKey), isValidHostId(existing) {
            return existing
        }
        let generated = generateHostId()
        defaults.set(generated, forKey: hostIdKey)
        return generated
    }

    static func isValidHostId(_ raw: String) -> Bool {
        raw.count == 8 && raw.unicodeScalars.allSatisfy {
            ($0.value >= 48 && $0.value <= 57) || ($0.value >= 65 && $0.value <= 70)
        }
    }

    static func generateHostId() -> String {
        String(format: "%08X", UInt32.random(in: 0...UInt32.max))
    }

    static var captureVolumeKeys: Bool {
        get { UserDefaults.standard.bool(forKey: captureVolumeKeysKey) }
        set { UserDefaults.standard.set(newValue, forKey: captureVolumeKeysKey) }
    }

    /// 键盘亮度键默认开启（未授辅助功能权限时静默待命，不弹窗打扰）
    static var captureBrightnessKeys: Bool {
        get {
            if UserDefaults.standard.object(forKey: captureBrightnessKeysKey) == nil {
                return true
            }
            return UserDefaults.standard.bool(forKey: captureBrightnessKeysKey)
        }
        set { UserDefaults.standard.set(newValue, forKey: captureBrightnessKeysKey) }
    }

    static var volumeKeyTarget: VolumeKeyTarget {
        get {
            guard let data = UserDefaults.standard.data(forKey: volumeKeyTargetKey),
                  let decoded = try? JSONDecoder().decode(VolumeKeyTarget.self, from: data) else {
                return .cursor
            }
            return decoded
        }
        set {
            if let data = try? JSONEncoder().encode(newValue) {
                UserDefaults.standard.set(data, forKey: volumeKeyTargetKey)
            }
        }
    }

    static func brightnessKeyTarget(in defaults: UserDefaults = .standard) -> VolumeKeyTarget {
        guard let data = defaults.data(forKey: brightnessKeyTargetKey),
              let decoded = try? JSONDecoder().decode(VolumeKeyTarget.self, from: data) else {
            return .cursor
        }
        return decoded
    }

    static func setBrightnessKeyTarget(_ target: VolumeKeyTarget, in defaults: UserDefaults = .standard) {
        if let data = try? JSONEncoder().encode(target) {
            defaults.set(data, forKey: brightnessKeyTargetKey)
        }
    }

    static var brightnessKeyTarget: VolumeKeyTarget {
        get { brightnessKeyTarget(in: .standard) }
        set { setBrightnessKeyTarget(newValue, in: .standard) }
    }

    /// 默认常驻 Dock（可在设置中关闭）
    static var showDockIcon: Bool {
        get {
            if UserDefaults.standard.object(forKey: showDockIconKey) == nil {
                return true
            }
            return UserDefaults.standard.bool(forKey: showDockIconKey)
        }
        set { UserDefaults.standard.set(newValue, forKey: showDockIconKey) }
    }

    static func isOnboardingCompleted(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: onboardingCompletedKey)
    }

    static func setOnboardingCompleted(_ completed: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(completed, forKey: onboardingCompletedKey)
    }

    static var onboardingCompleted: Bool {
        get { isOnboardingCompleted() }
        set { setOnboardingCompleted(newValue) }
    }

    static func showMonitorVolumeOsd(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: showMonitorVolumeOsdKey)
    }

    static func setShowMonitorVolumeOsd(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showMonitorVolumeOsdKey)
    }

    /// 默认关闭（仅显示 Mac 桌面原生音量浮层），开启后调音量/静音时同步弹出显示器自带 OSD
    static var showMonitorVolumeOsd: Bool {
        get { showMonitorVolumeOsd() }
        set { setShowMonitorVolumeOsd(newValue) }
    }

    static func showScreenHudOverlay(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: showScreenHudOverlayKey) == nil {
            return true
        }
        return defaults.bool(forKey: showScreenHudOverlayKey)
    }

    static func setShowScreenHudOverlay(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showScreenHudOverlayKey)
    }

    /// 默认开启（显示 MiDisplay 屏幕亮度/音量 HUD 浮层），与显示器原厂绿色 BLE OSD (`showMonitorVolumeOsd`) 彻底分离
    static var showScreenHudOverlay: Bool {
        get { showScreenHudOverlay() }
        set { setShowScreenHudOverlay(newValue) }
    }

    static func showPictureControlsInPanel(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: showPictureControlsInPanelKey) == nil {
            return true
        }
        return defaults.bool(forKey: showPictureControlsInPanelKey)
    }

    static func setShowPictureControlsInPanel(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showPictureControlsInPanelKey)
    }

    /// 默认显示菜单栏面板中的「画面与控光」卡片（右键菜单栏图标可开关）
    static var showPictureControlsInPanel: Bool {
        get { showPictureControlsInPanel() }
        set { setShowPictureControlsInPanel(newValue) }
    }

    static func showDisplayPowerInPanel(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: showDisplayPowerInPanelKey) == nil {
            return true
        }
        return defaults.bool(forKey: showDisplayPowerInPanelKey)
    }

    static func setShowDisplayPowerInPanel(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showDisplayPowerInPanelKey)
    }

    /// 默认显示菜单栏面板中的「屏幕开关」模块（右键菜单栏图标可开关）
    static var showDisplayPowerInPanel: Bool {
        get { showDisplayPowerInPanel() }
        set { setShowDisplayPowerInPanel(newValue) }
    }

    static func showTopologyRebuildInPanel(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: showTopologyRebuildInPanelKey) == nil {
            return true
        }
        return defaults.bool(forKey: showTopologyRebuildInPanelKey)
    }

    static func setShowTopologyRebuildInPanel(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showTopologyRebuildInPanelKey)
    }

    /// 默认显示菜单栏面板中的「显示拓扑」模块（多显示器可用，右键菜单栏图标可开关）
    static var showTopologyRebuildInPanel: Bool {
        get { showTopologyRebuildInPanel() }
        set { setShowTopologyRebuildInPanel(newValue) }
    }

    static func showAudioMixerInPanel(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: showAudioMixerInPanelKey) == nil {
            return true
        }
        return defaults.bool(forKey: showAudioMixerInPanelKey)
    }

    static func setShowAudioMixerInPanel(_ show: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(show, forKey: showAudioMixerInPanelKey)
    }

    /// 默认显示菜单栏面板中的「音频混合器」三栏手风琴卡片（右键菜单栏图标可开关）
    static var showAudioMixerInPanel: Bool {
        get { showAudioMixerInPanel() }
        set { setShowAudioMixerInPanel(newValue) }
    }

    static func autoSpeakerAec(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: autoSpeakerAecKey) == nil {
            return true
        }
        return defaults.bool(forKey: autoSpeakerAecKey)
    }

    static func setAutoSpeakerAec(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: autoSpeakerAecKey)
    }

    /// 外放时自动消除麦克风回声（WebRTC AEC3，默认开启）
    static var autoSpeakerAec: Bool {
        get { autoSpeakerAec() }
        set { setAutoSpeakerAec(newValue) }
    }

    static func audioExpandedColumn(in defaults: UserDefaults = .standard) -> String {
        guard let raw = defaults.string(forKey: audioExpandedColumnKey) else {
            return "mic"
        }
        switch raw {
        case "", "mic", "hosts", "outputs":
            return raw
        default:
            return "mic"
        }
    }

    static func setAudioExpandedColumn(_ col: String, in defaults: UserDefaults = .standard) {
        let normalized: String
        switch col {
        case "", "mic", "hosts", "outputs":
            normalized = col
        default:
            normalized = "mic"
        }
        defaults.set(normalized, forKey: audioExpandedColumnKey)
    }

    /// 三栏手风琴当前展开栏（"" / "mic" / "hosts" / "outputs"，默认 "mic"）
    static var audioExpandedColumn: String {
        get { audioExpandedColumn() }
        set { setAudioExpandedColumn(newValue) }
    }

    static func audioRouterExpanded(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: audioRouterExpandedKey)
    }

    static func setAudioRouterExpanded(_ expanded: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(expanded, forKey: audioRouterExpandedKey)
    }

    /// 托盘音频路由区展开态（默认 `false`，即折叠为经典音量条形态）
    static var audioRouterExpanded: Bool {
        get { audioRouterExpanded() }
        set { setAudioRouterExpanded(newValue) }
    }

    static func audioRouterViewMode(in defaults: UserDefaults = .standard) -> AudioRouterViewMode {
        guard let raw = defaults.string(forKey: audioRouterViewModeKey),
              let mode = AudioRouterViewMode(rawValue: raw) else {
            return .tape
        }
        return mode
    }

    static func setAudioRouterViewMode(_ mode: AudioRouterViewMode, in defaults: UserDefaults = .standard) {
        defaults.set(mode.rawValue, forKey: audioRouterViewModeKey)
    }

    /// 托盘音频路由视图模式（`.tape` / `.matrix` / `.dial`，默认 `.tape`，非法值回退 `.tape`）
    static var audioRouterViewMode: AudioRouterViewMode {
        get { audioRouterViewMode() }
        set { setAudioRouterViewMode(newValue) }
    }

    static func audioMicExpanded(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: audioMicExpandedKey) == nil {
            return true
        }
        return defaults.bool(forKey: audioMicExpandedKey)
    }

    static func setAudioMicExpanded(_ expanded: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(expanded, forKey: audioMicExpandedKey)
    }

    /// 托盘音频路由底部「音频输入」展开态（默认 `true`）
    static var audioMicExpanded: Bool {
        get { audioMicExpanded() }
        set { setAudioMicExpanded(newValue) }
    }

    static func audioFocusedOutputId(in defaults: UserDefaults = .standard) -> String {
        defaults.string(forKey: audioFocusedOutputIdKey) ?? ""
    }

    static func setAudioFocusedOutputId(_ outputId: String, in defaults: UserDefaults = .standard) {
        defaults.set(outputId, forKey: audioFocusedOutputIdKey)
    }

    /// 监听转盘视图当前聚焦输出设备 globalId（默认 `""`）
    static var audioFocusedOutputId: String {
        get { audioFocusedOutputId() }
        set { setAudioFocusedOutputId(newValue) }
    }

    static func offHostAutoDisconnectEnabled(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: offHostAutoDisconnectEnabledKey) == nil {
            return true
        }
        return defaults.bool(forKey: offHostAutoDisconnectEnabledKey)
    }

    static func setOffHostAutoDisconnectEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: offHostAutoDisconnectEnabledKey)
    }

    /// 异机分屏自动软断开拓扑开关（默认开启）
    static var offHostAutoDisconnectEnabled: Bool {
        get { offHostAutoDisconnectEnabled() }
        set { setOffHostAutoDisconnectEnabled(newValue) }
    }

    static func debugLoggingEnabled(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: debugLoggingEnabledKey)
    }

    static func setDebugLoggingEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: debugLoggingEnabledKey)
    }

    /// 诊断调试日志开关（默认关闭，仅记录 INFO/WARN/ERROR；开启后追加记录 DEBUG）
    static var debugLoggingEnabled: Bool {
        get { debugLoggingEnabled() }
        set { setDebugLoggingEnabled(newValue) }
    }

    static func clipboardSyncEnabled(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: clipboardSyncEnabledKey) == nil {
            return true
        }
        return defaults.bool(forKey: clipboardSyncEnabledKey)
    }

    static func setClipboardSyncEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(enabled, forKey: clipboardSyncEnabledKey)
    }

    /// 双机协同：剪贴板与跨机文件粘贴同步开关（已配对时默认开启）
    static var clipboardSyncEnabled: Bool {
        get { clipboardSyncEnabled() }
        set { setClipboardSyncEnabled(newValue) }
    }

    static func transferEngineV3Enabled(in defaults: UserDefaults = .standard) -> Bool {
        TransferEngineV3Config.resolve(defaults: defaults)
    }

    static func setTransferEngineV3Enabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        TransferEngineV3Config.setEnabled(enabled, in: defaults)
    }

    /// 双机协同：Rust Core M6 v3 文件传输引擎开关（默认开启，关闭可回退至 v2 旧版）
    static var transferEngineV3Enabled: Bool {
        get { transferEngineV3Enabled() }
        set { setTransferEngineV3Enabled(newValue) }
    }

    static func kvmEngineV3Enabled(in defaults: UserDefaults = .standard) -> Bool {
        KvmEngineV3Config.resolve(defaults: defaults)
    }

    static func setKvmEngineV3Enabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        KvmEngineV3Config.setEnabled(enabled, in: defaults)
    }

    /// 双机协同：Rust Core Phase 3 对称 KVM / DisplaySync 引擎开关（默认开启，关闭可回退至 legacy）
    static var kvmEngineV3Enabled: Bool {
        get { kvmEngineV3Enabled() }
        set { setKvmEngineV3Enabled(newValue) }
    }

    static var fallbackDefaultPasteDirectoryURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Downloads", isDirectory: true)
            .appendingPathComponent("MiDisplay", isDirectory: true)
    }

    static func defaultPasteDirectoryPath(in defaults: UserDefaults = .standard) -> String {
        if let saved = defaults.string(forKey: defaultPasteDirectoryKey)?.trimmingCharacters(in: .whitespacesAndNewlines),
           !saved.isEmpty {
            return (saved as NSString).expandingTildeInPath
        }
        return fallbackDefaultPasteDirectoryURL.path
    }

    static func setDefaultPasteDirectoryPath(_ path: String, in defaults: UserDefaults = .standard) {
        let trimmed = path.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            defaults.removeObject(forKey: defaultPasteDirectoryKey)
        } else {
            defaults.set((trimmed as NSString).expandingTildeInPath, forKey: defaultPasteDirectoryKey)
        }
    }

    static var defaultPasteDirectoryPath: String {
        get { defaultPasteDirectoryPath() }
        set { setDefaultPasteDirectoryPath(newValue) }
    }

    static var defaultPasteDirectoryURL: URL {
        URL(fileURLWithPath: defaultPasteDirectoryPath, isDirectory: true)
    }

    // MARK: - 双机协同：跨屏键鼠共享（Soft KVM）配置（默认常驻共享池，旧版 false 自动迁移为 true）

    static func softKvmEnabled(in defaults: UserDefaults = .standard) -> Bool {
        if defaults.object(forKey: softKvmEnabledKey) as? Bool != true {
            defaults.set(true, forKey: softKvmEnabledKey)
        }
        return true
    }

    static func setSoftKvmEnabled(_ enabled: Bool, in defaults: UserDefaults = .standard) {
        _ = enabled
        defaults.set(true, forKey: softKvmEnabledKey)
    }

    static var softKvmEnabled: Bool {
        get { softKvmEnabled() }
        set { setSoftKvmEnabled(newValue) }
    }

    /// 读取 Toggle 跨屏模式自定义快捷键（默认 `⌃ + ⌘ + K`）；
    /// 若命中旧版 `HoldToCrossTriggerConfig` JSON 或缺失/非法数据，自动平滑迁移为 `.defaultToggle`。
    static func softKvmToggleHotkey(in defaults: UserDefaults = .standard) -> SoftKvmToggleHotkeyConfig {
        if let data = defaults.data(forKey: softKvmToggleHotkeyKey) {
            let decoded = SoftKvmToggleHotkeyConfig.decodeOrMigrate(from: data)
            if decoded.isValid {
                return decoded
            }
        }
        if let legacyData = defaults.data(forKey: softKvmTriggerConfigKey) {
            let migrated = SoftKvmToggleHotkeyConfig.decodeOrMigrate(from: legacyData)
            setSoftKvmToggleHotkey(migrated, in: defaults)
            return migrated
        }
        return .defaultToggle
    }

    static func setSoftKvmToggleHotkey(
        _ hotkey: SoftKvmToggleHotkeyConfig,
        in defaults: UserDefaults = .standard
    ) {
        let toSave = hotkey.isValid ? hotkey : .defaultToggle
        if let data = try? JSONEncoder().encode(toSave) {
            defaults.set(data, forKey: softKvmToggleHotkeyKey)
        }
    }

    static var softKvmToggleHotkey: SoftKvmToggleHotkeyConfig {
        get { softKvmToggleHotkey() }
        set { setSoftKvmToggleHotkey(newValue) }
    }

    static func softKvmSwapCmdCtrl(in defaults: UserDefaults = .standard) -> Bool {
        _ = defaults
        return true
    }

    static func setSoftKvmSwapCmdCtrl(_ swap: Bool, in defaults: UserDefaults = .standard) {
        _ = swap
        defaults.set(true, forKey: softKvmSwapCmdCtrlKey)
    }

    static var softKvmSwapCmdCtrl: Bool {
        get { softKvmSwapCmdCtrl() }
        set { setSoftKvmSwapCmdCtrl(newValue) }
    }

    /// 切源自动跟随焦点（v2 双端完全对等，与旧 `role` 键解耦）
    static func softKvmSwitchFocusFollow(in defaults: UserDefaults = .standard) -> Bool {
        defaults.bool(forKey: softKvmSwitchFocusFollowKey)
    }

    static func setSoftKvmSwitchFocusFollow(_ follow: Bool, in defaults: UserDefaults = .standard) {
        defaults.set(follow, forKey: softKvmSwitchFocusFollowKey)
    }

    static var softKvmSwitchFocusFollow: Bool {
        get { softKvmSwitchFocusFollow() }
        set { setSoftKvmSwitchFocusFollow(newValue) }
    }

    private struct PersistedCrossMouseSpeedRecord: Codable {
        let crossMouseSpeedScale: Double
        let crossMouseSpeedUpdatedAtMs: Int64
        let crossMouseSpeedUpdatedBy: String
    }

    private static func hexEncodeHostId(_ value: String) -> String {
        value.utf8.map { String(format: "%02x", $0) }.joined()
    }

    static func crossMouseSpeedStorageKey(localHostId: String, peerHostId: String) -> String {
        "\(softKvmCrossMouseSpeedKeyPrefix)\(hexEncodeHostId(localHostId)).\(hexEncodeHostId(peerHostId))"
    }

    /// 跨屏鼠标速度倍率（按 `(localHostId, peerHostId)` 严格隔离持久化，未设置返回 `.unedited`）
    static func loadCrossMouseSpeed(
        localHostId: String,
        peerHostId: String,
        in defaults: UserDefaults = .standard
    ) -> CrossMouseSpeed {
        guard !localHostId.isEmpty, !peerHostId.isEmpty else { return .unedited }
        let key = crossMouseSpeedStorageKey(localHostId: localHostId, peerHostId: peerHostId)
        guard let raw = defaults.string(forKey: key),
              let data = raw.data(using: .utf8),
              let record = try? JSONDecoder().decode(PersistedCrossMouseSpeedRecord.self, from: data),
              let speed = CrossMouseSpeed.fromWire(
                  scale: record.crossMouseSpeedScale,
                  updatedAtMs: record.crossMouseSpeedUpdatedAtMs,
                  updatedBy: record.crossMouseSpeedUpdatedBy
              ),
              speed.shouldReplace(.unedited, localHostId: localHostId, peerHostId: peerHostId) else {
            return .unedited
        }
        return speed
    }

    @discardableResult
    static func saveCrossMouseSpeed(
        _ speed: CrossMouseSpeed,
        localHostId: String,
        peerHostId: String,
        in defaults: UserDefaults = .standard
    ) -> Bool {
        guard speed.shouldReplace(.unedited, localHostId: localHostId, peerHostId: peerHostId) else {
            return false
        }
        let record = PersistedCrossMouseSpeedRecord(
            crossMouseSpeedScale: speed.scale,
            crossMouseSpeedUpdatedAtMs: speed.updatedAtMs,
            crossMouseSpeedUpdatedBy: speed.updatedBy
        )
        guard let data = try? JSONEncoder().encode(record),
              let json = String(data: data, encoding: .utf8) else {
            return false
        }
        let key = crossMouseSpeedStorageKey(localHostId: localHostId, peerHostId: peerHostId)
        defaults.set(json, forKey: key)
        return true
    }

    /// 兼容旧版偏好存储中的 `softKvmRole` 键：v2 运行时彻底对等无主从，旧角色键仅静默兼容读取/保留，不再门控任何跨屏能力。
    static func softKvmRole(in defaults: UserDefaults = .standard) -> SoftKvmRole {
        guard let raw = defaults.string(forKey: softKvmRoleKey),
              let role = SoftKvmRole(rawValue: raw) else {
            return .controller
        }
        return role
    }

    static func setSoftKvmRole(_ role: SoftKvmRole, in defaults: UserDefaults = .standard) {
        defaults.set(role.rawValue, forKey: softKvmRoleKey)
    }

    static var softKvmRole: SoftKvmRole {
        get { softKvmRole() }
        set { setSoftKvmRole(newValue) }
    }

    static func softKvmControllerHostId(in defaults: UserDefaults = .standard) -> String {
        defaults.string(forKey: softKvmControllerHostIdKey) ?? ""
    }

    static func setSoftKvmControllerHostId(_ hostId: String, in defaults: UserDefaults = .standard) {
        defaults.set(hostId, forKey: softKvmControllerHostIdKey)
    }

    static var softKvmControllerHostId: String {
        get { softKvmControllerHostId() }
        set { setSoftKvmControllerHostId(newValue) }
    }

    static func softKvmRoleUpdatedAtMs(in defaults: UserDefaults = .standard) -> Int64 {
        guard let num = defaults.object(forKey: softKvmRoleUpdatedAtMsKey) as? NSNumber else {
            return 0
        }
        return num.int64Value
    }

    static func setSoftKvmRoleUpdatedAtMs(_ updatedAtMs: Int64, in defaults: UserDefaults = .standard) {
        defaults.set(NSNumber(value: updatedAtMs), forKey: softKvmRoleUpdatedAtMsKey)
    }

    static var softKvmRoleUpdatedAtMs: Int64 {
        get { softKvmRoleUpdatedAtMs() }
        set { setSoftKvmRoleUpdatedAtMs(newValue) }
    }

    /// 允许输入裸 IP，自动补 :5555
    static func normalize(_ raw: String) -> String? {
        let addr = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !addr.isEmpty, addr.contains(".") else { return nil }
        return addr.contains(":") ? addr : addr + ":5555"
    }

    /// 规范化 8 位十六进制蓝牙设备短 ID（兼容带连字符如 A3F9-1C02）
    static func normalizeDeviceId(_ raw: String?) -> String? {
        guard let raw else { return nil }
        let cleaned = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .replacingOccurrences(of: "-", with: "")
            .replacingOccurrences(of: ":", with: "")
            .replacingOccurrences(of: " ", with: "")
            .uppercased()
        guard cleaned.count == 8,
              cleaned.unicodeScalars.allSatisfy({
                  ($0.value >= 48 && $0.value <= 57) || ($0.value >= 65 && $0.value <= 70)
              }) else {
            return nil
        }
        return cleaned
    }

    static func formatDeviceId(_ id: String) -> String {
        guard let normalized = normalizeDeviceId(id) else { return id }
        let idx = normalized.index(normalized.startIndex, offsetBy: 4)
        return "\(normalized[..<idx])-\(normalized[idx...])"
    }
}
