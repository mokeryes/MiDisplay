import CoreGraphics
import Foundation

// MARK: - macOS 旧配置全量只读导出器（Spec §2.5）与 Phase 1 短期 UI 键镜像

/// `appearance-v1` 位域编解码（与 `ui-gpui/src/model.rs` `Model::prefs()` 严格位对齐）：
/// - bits 0..6: `emboss_depth` (0..100)
/// - bit 7: `theme` (`0 = glass`, `1 = soft`)
/// - bit 8: `appearance` (`0 = light`, `1 = dark`)
/// - bits 9..12: panel modules bitmask (`bit0=picture, bit1=audio, bit2=power, bit3=topology`)
/// - bit 13: reduced motion / still (`flags & (1 << 12)`)
struct LegacyAppearanceBits: Codable, Equatable, Sendable {
    var embossDepth: Int
    var softTheme: Bool
    var darkAppearance: Bool
    var showPictureControls: Bool
    var showAudioMixer: Bool
    var showDisplayPower: Bool
    var showTopologyRebuild: Bool
    var reducedMotion: Bool

    static let maxValidRawValue: UInt32 = 16_383

    init(
        embossDepth: Int = 50,
        softTheme: Bool = false,
        darkAppearance: Bool = false,
        showPictureControls: Bool = true,
        showAudioMixer: Bool = true,
        showDisplayPower: Bool = true,
        showTopologyRebuild: Bool = true,
        reducedMotion: Bool = false
    ) {
        self.embossDepth = min(100, max(0, embossDepth))
        self.softTheme = softTheme
        self.darkAppearance = darkAppearance
        self.showPictureControls = showPictureControls
        self.showAudioMixer = showAudioMixer
        self.showDisplayPower = showDisplayPower
        self.showTopologyRebuild = showTopologyRebuild
        self.reducedMotion = reducedMotion
    }

    init?(rawValue: UInt32) {
        guard rawValue <= Self.maxValidRawValue else { return nil }
        let modules = (rawValue >> 9) & 0x0F
        self.embossDepth = min(100, Int(rawValue & 0x7F))
        self.softTheme = (rawValue & (1 << 7)) != 0
        self.darkAppearance = (rawValue & (1 << 8)) != 0
        self.showPictureControls = (modules & (1 << 0)) != 0
        self.showAudioMixer = (modules & (1 << 1)) != 0
        self.showDisplayPower = (modules & (1 << 2)) != 0
        self.showTopologyRebuild = (modules & (1 << 3)) != 0
        self.reducedMotion = (rawValue & (1 << 13)) != 0
    }

    var encodedRawValue: UInt32 {
        var modules: UInt32 = 0
        if showPictureControls { modules |= (1 << 0) }
        if showAudioMixer { modules |= (1 << 1) }
        if showDisplayPower { modules |= (1 << 2) }
        if showTopologyRebuild { modules |= (1 << 3) }
        return UInt32(min(100, max(0, embossDepth)))
            | (softTheme ? (1 << 7) : 0)
            | (darkAppearance ? (1 << 8) : 0)
            | (modules << 9)
            | (reducedMotion ? (1 << 13) : 0)
    }
}

/// 对应 Spec §2.2 / §2.3 / §2.5 的三层只读迁移快照（绝不修改或删除旧 `UserDefaults` / JSON 文件）。
struct LegacyMacConfigExport: Codable, Equatable, Sendable {
    struct DaemonConfig: Codable, Equatable, Sendable {
        var launchAtLogin: Bool
        var startupMode: String
        var debugLogging: Bool

        enum CodingKeys: String, CodingKey {
            case launchAtLogin = "launch_at_login"
            case startupMode = "startup_mode"
            case debugLogging = "debug_logging"
        }
    }

    struct UiPanelConfig: Codable, Equatable, Sendable {
        var showDisplayCard: Bool
        var showPictureControls: Bool
        var showDisplayPower: Bool
        var showTopologyRebuild: Bool
        var showAudioMixer: Bool

        enum CodingKeys: String, CodingKey {
            case showDisplayCard = "show_display_card"
            case showPictureControls = "show_picture_controls"
            case showDisplayPower = "show_display_power"
            case showTopologyRebuild = "show_topology_rebuild"
            case showAudioMixer = "show_audio_mixer"
        }
    }

    struct UiConfig: Codable, Equatable, Sendable {
        var showDockIcon: Bool
        var theme: String
        var appearance: String
        var embossDepth: Int
        var showHud: Bool
        var showMonitorVolumeOsd: Bool
        var notifyFiles: Bool
        var notifyDevices: Bool
        var panel: UiPanelConfig

        enum CodingKeys: String, CodingKey {
            case showDockIcon = "show_dock_icon"
            case theme
            case appearance
            case embossDepth = "emboss_depth"
            case showHud = "show_hud"
            case showMonitorVolumeOsd = "show_monitor_volume_osd"
            case notifyFiles = "notify_files"
            case notifyDevices = "notify_devices"
            case panel
        }
    }

    struct SmartMonitorAdbExport: Codable, Equatable, Sendable {
        var enabled: Bool
        var address: String
    }

    struct SmartMonitorBleExport: Codable, Equatable, Sendable {
        var enabled: Bool
        var deviceId: String
        var peripheralId: String
        var hasToken: Bool

        enum CodingKeys: String, CodingKey {
            case enabled
            case deviceId = "device_id"
            case peripheralId = "peripheral_id"
            case hasToken = "has_token"
        }
    }

    struct SmartMonitorExport: Codable, Equatable, Sendable {
        var id: String
        var name: String
        var linkedDisplayId: String
        var manualDisplayOverride: Bool
        var adb: SmartMonitorAdbExport
        var ble: SmartMonitorBleExport

        enum CodingKeys: String, CodingKey {
            case id
            case name
            case linkedDisplayId = "linked_display_id"
            case manualDisplayOverride = "manual_display_override"
            case adb
            case ble
        }
    }

    struct ExternalPortExport: Codable, Equatable, Sendable {
        var opcode: Int
        var code: Int
        var label: String
    }

    struct ExternalDisplayExport: Codable, Equatable, Sendable {
        var stableId: String
        var edidHardwareId: String
        var customName: String
        var brightnessBackend: String
        var captureVolumeKeys: Bool
        var ports: [ExternalPortExport]
        var hiddenPresetCodes: [Int]
        var lastAnchoredLocalInputCode: Int?

        enum CodingKeys: String, CodingKey {
            case stableId = "stable_id"
            case edidHardwareId = "edid_hardware_id"
            case customName = "custom_name"
            case brightnessBackend = "brightness_backend"
            case captureVolumeKeys = "capture_volume_keys"
            case ports
            case hiddenPresetCodes = "hidden_preset_codes"
            case lastAnchoredLocalInputCode = "last_anchored_local_input_code"
        }
    }

    struct DisplaysConfig: Codable, Equatable, Sendable {
        var selectedId: String
        var syncInputSwitch: Bool
        var offHostAutoDisconnect: Bool
        var manualDiagonalInches: [String: Double]
        var aliases: [String: String]
        var portHostOverrides: [String: [String: String]]
        var smartMonitors: [SmartMonitorExport]
        var external: [ExternalDisplayExport]

        enum CodingKeys: String, CodingKey {
            case selectedId = "selected_id"
            case syncInputSwitch = "sync_input_switch"
            case offHostAutoDisconnect = "off_host_auto_disconnect"
            case manualDiagonalInches = "manual_diagonal_inches"
            case aliases
            case portHostOverrides = "port_host_overrides"
            case smartMonitors = "smart_monitors"
            case external
        }
    }

    struct LayoutConfig: Codable, Equatable, Sendable {
        var localSeamWarp: Bool

        enum CodingKeys: String, CodingKey {
            case localSeamWarp = "local_seam_warp"
        }
    }

    struct PeerConfig: Codable, Equatable, Sendable {
        var lanDiscoveryAuthorized: Bool

        enum CodingKeys: String, CodingKey {
            case lanDiscoveryAuthorized = "lan_discovery_authorized"
        }
    }

    struct KvmConfig: Codable, Equatable, Sendable {
        var enabled: Bool
        var switchFocusFollow: Bool
        var toggleHotkey: String
        var crossMouseSpeed: [String: Double]

        enum CodingKeys: String, CodingKey {
            case enabled
            case switchFocusFollow = "switch_focus_follow"
            case toggleHotkey = "toggle_hotkey"
            case crossMouseSpeed = "cross_mouse_speed"
        }
    }

    struct ClipboardConfig: Codable, Equatable, Sendable {
        var enabled: Bool
        var defaultPasteDirectory: String

        enum CodingKeys: String, CodingKey {
            case enabled
            case defaultPasteDirectory = "default_paste_directory"
        }
    }

    struct AudioConfig: Codable, Equatable, Sendable {
        var captureVolumeKeys: Bool
        var volumeRoutingMode: String
        var volumeKeyTarget: String
        var autoSpeakerAec: Bool
        var routerViewMode: String
        var routerExpanded: Bool
        var micExpanded: Bool
        var expandedColumn: String
        var focusedOutputId: String
        var endpointAcousticOffsetsMs: [String: Double]

        enum CodingKeys: String, CodingKey {
            case captureVolumeKeys = "capture_volume_keys"
            case volumeRoutingMode = "volume_routing_mode"
            case volumeKeyTarget = "volume_key_target"
            case autoSpeakerAec = "auto_speaker_aec"
            case routerViewMode = "router_view_mode"
            case routerExpanded = "router_expanded"
            case micExpanded = "mic_expanded"
            case expandedColumn = "expanded_column"
            case focusedOutputId = "focused_output_id"
            case endpointAcousticOffsetsMs = "endpoint_acoustic_offsets_ms"
        }
    }

    struct HotkeysInputsConfig: Codable, Equatable, Sendable {
        var dp: String
        var hdmi1: String
        var hdmi2: String
        var usbc: String
    }

    struct HotkeysConfig: Codable, Equatable, Sendable {
        var captureBrightnessKeys: Bool
        var brightnessKeyTarget: String
        var brightnessUp: String
        var brightnessDown: String
        var inputSwitchTarget: String
        var inputs: HotkeysInputsConfig

        enum CodingKeys: String, CodingKey {
            case captureBrightnessKeys = "capture_brightness_keys"
            case brightnessKeyTarget = "brightness_key_target"
            case brightnessUp = "brightness_up"
            case brightnessDown = "brightness_down"
            case inputSwitchTarget = "input_switch_target"
            case inputs
        }
    }

    struct EngineOverridesConfig: Codable, Equatable, Sendable {
        var audioOpusFallback: Bool
        var kvmV3: Bool
        var transferV3: Bool

        enum CodingKeys: String, CodingKey {
            case audioOpusFallback = "audio_opus_fallback"
            case kvmV3 = "kvm_v3"
            case transferV3 = "transfer_v3"
        }
    }

    struct DeclarativeConfig: Codable, Equatable, Sendable {
        var schemaVersion: Int
        var daemon: DaemonConfig
        var ui: UiConfig
        var displays: DisplaysConfig
        var layout: LayoutConfig
        var peer: PeerConfig
        var kvm: KvmConfig
        var clipboard: ClipboardConfig
        var audio: AudioConfig
        var hotkeys: HotkeysConfig
        var engineOverrides: EngineOverridesConfig

        enum CodingKeys: String, CodingKey {
            case schemaVersion = "schema_version"
            case daemon
            case ui
            case displays
            case layout
            case peer
            case kvm
            case clipboard
            case audio
            case hotkeys
            case engineOverrides = "engine_overrides"
        }
    }

    struct TrustedPeerSlotExport: Codable, Equatable, Sendable {
        var peerHostId: String
        var peerHostName: String
        var peerOs: String
        var lastKnownIp: String?
        var lastConnectedAtMs: Int64

        enum CodingKeys: String, CodingKey {
            case peerHostId = "peer_host_id"
            case peerHostName = "peer_host_name"
            case peerOs = "peer_os"
            case lastKnownIp = "last_known_ip"
            case lastConnectedAtMs = "last_connected_at_ms"
        }
    }

    struct PeerRuntimeState: Codable, Equatable, Sendable {
        var pairedPeerHostId: String?
        var pairedPeerName: String?
        var pairedPeerOs: String?
        var lastClockBiasMs: Int64
        var trustedPeerSlots: [TrustedPeerSlotExport]

        enum CodingKeys: String, CodingKey {
            case pairedPeerHostId = "paired_peer_host_id"
            case pairedPeerName = "paired_peer_name"
            case pairedPeerOs = "paired_peer_os"
            case lastClockBiasMs = "last_clock_bias_ms"
            case trustedPeerSlots = "trusted_peer_slots"
        }
    }

    struct RecoveryWalState: Codable, Equatable, Sendable {
        var softDisabledDisplays: [UInt32]
        var knownBuiltinDisplayIds: [UInt32]
        var audioDefaultInputRecoveryUid: String?

        enum CodingKeys: String, CodingKey {
            case softDisabledDisplays = "soft_disabled_displays"
            case knownBuiltinDisplayIds = "known_builtin_display_ids"
            case audioDefaultInputRecoveryUid = "audio_default_input_recovery_uid"
        }
    }

    struct RuntimeState: Codable, Equatable, Sendable {
        var schemaVersion: Int
        var hostId: String
        var hasLaunchedBefore: Bool
        var onboardingCompleted: Bool
        var peerRuntime: PeerRuntimeState
        var workspace: PersistedDisplayWorkspace?
        var recoveryWal: RecoveryWalState

        enum CodingKeys: String, CodingKey {
            case schemaVersion = "schema_version"
            case hostId = "host_id"
            case hasLaunchedBefore = "has_launched_before"
            case onboardingCompleted = "onboarding_completed"
            case peerRuntime = "peer_runtime"
            case workspace
            case recoveryWal = "recovery_wal"
        }
    }

    struct PeerIdentitySecrets: Codable, Equatable, Sendable {
        var hostId: String
        var ed25519PrivateKeyHex: String
        var pairedPeerPublicKeys: [String: String]

        enum CodingKeys: String, CodingKey {
            case hostId = "host_id"
            case ed25519PrivateKeyHex = "ed25519_private_key_hex"
            case pairedPeerPublicKeys = "paired_peer_public_keys"
        }
    }

    struct SecretsBundle: Codable, Equatable, Sendable {
        var schemaVersion: Int
        var peerIdentity: PeerIdentitySecrets
        var bleTokens: [String: String]

        enum CodingKeys: String, CodingKey {
            case schemaVersion = "schema_version"
            case peerIdentity = "peer_identity"
            case bleTokens = "ble_tokens"
        }
    }

    var source: String
    var hasLegacyData: Bool
    var rawAppearanceV1: UInt32?
    var config: DeclarativeConfig
    var state: RuntimeState
    var secrets: SecretsBundle?

    enum CodingKeys: String, CodingKey {
        case source
        case hasLegacyData = "has_legacy_data"
        case rawAppearanceV1 = "raw_appearance_v1"
        case config
        case state
        case secrets
    }

    func redacted() -> LegacyMacConfigExport {
        var copy = self
        copy.secrets = nil
        return copy
    }
}

/// 严格只读导出 macOS 全部旧配置键（`UserDefaults` + `peer_identity.json` + `display_workspace.json`）。
/// 绝不对 `UserDefaults` 或旧磁盘文件执行任何写入/删除操作，保证旧版降级回滚 100% 完好。
enum LegacyMacConfigExporter {
    static let appearanceV1Key = "appearance-v1"
    static let displayAliasesKey = "g3-display-aliases"
    static let displayPortMapsKey = "g4-display-maps"
    static let gpuiHudKey = "gpui.hud"
    static let gpuiFilesKey = "gpui.files"
    static let gpuiDevicesKey = "gpui.devices"
    static let hasLaunchedBeforeKey = "MiDisplay.hasLaunchedBefore"
    static let trustedPeerSlotsKey = "MiDisplay.trustedPeerSlots.v1"
    static let audioVolumeRoutingModeKey = "MiDisplay.audioVolumeRoutingMode.v1"
    static let localSeamWarpEnabledKey = "MiDisplay.localSeamWarpEnabled.v1"
    static let lanDiscoveryAuthorizedKey = "peerLink.lanDiscoveryAuthorizedByUser"
    static let acousticOffsetPrefixPrimary = "com.midisplay.audio.userAcousticOffsetMs."
    static let acousticOffsetPrefixShort = "userOffsetMs."
    static let onboardingCompletedKey = "MonitorSwitch.onboardingCompleted"
    static let monitorsKey = "MonitorSwitch.monitors.v2"
    static let selectedMonitorKey = "MonitorSwitch.selectedMonitorId"
    static let captureVolumeKeysKey = "MonitorSwitch.captureVolumeKeys"
    static let captureBrightnessKeysKey = "MonitorSwitch.captureBrightnessKeys"
    static let volumeKeyTargetKey = "MonitorSwitch.volumeKeyTarget"
    static let showDockIconKey = "MonitorSwitch.showDockIcon"

    private struct LegacyCrossMouseSpeedRecord: Decodable {
        let crossMouseSpeedScale: Double
    }

    private struct LegacyTrustedPeerSlotRecord: Decodable {
        let peerHostId: String
        let peerHostName: String
        let peerOs: String
        let lastKnownIP: String?
        let lastConnectedAtMs: Int64
    }

    static func exportSnapshot(
        defaults: UserDefaults = .standard,
        peerIdentityURL: URL = PeerIdentityStore.defaultStorageURL,
        displayWorkspaceURL: URL = DisplayWorkspaceStore.defaultStorageURL,
        launchAtLoginProvider: () -> Bool = { LaunchAtLogin.currentStatus().isEnabled },
        includeSecrets: Bool = true
    ) -> LegacyMacConfigExport {
        var foundLegacy = false

        // 1. 读取 peer_identity.json 与 display_workspace.json（严格只读，绝不自动创建文件）
        let peerIdentity: PeerPersistedConfig? = {
            guard let data = try? Data(contentsOf: peerIdentityURL),
                  let decoded = try? JSONDecoder().decode(PeerPersistedConfig.self, from: data) else {
                return nil
            }
            foundLegacy = true
            return decoded
        }()

        let diskWorkspace: PersistedDisplayWorkspace? = {
            guard let data = try? Data(contentsOf: displayWorkspaceURL),
                  let decoded = try? JSONDecoder().decode(PersistedDisplayWorkspace.self, from: data) else {
                return nil
            }
            foundLegacy = true
            return decoded
        }()

        let effectiveWorkspace: PersistedDisplayWorkspace? = {
            if let diskWorkspace {
                return diskWorkspace
            }
            guard let peerIdentity else { return nil }
            let legacyOrigins = peerIdentity.rememberedDisplayOrigins ?? [:]
            if peerIdentity.unifiedLayout != nil || !legacyOrigins.isEmpty {
                return PersistedDisplayWorkspace(
                    version: 1,
                    unifiedLayout: peerIdentity.unifiedLayout,
                    rememberedDisplayOrigins: legacyOrigins,
                    manualDiagonalInches: [:],
                    physicalTopology: peerIdentity.unifiedLayout?.physicalTopology
                )
            }
            return nil
        }()

        // 2. 读取智能显示器列表（严格只读，含旧版单设备键只读回退；剥离 BLE Token 至 secrets）
        let monitors = readMonitorsReadOnly(from: defaults, foundLegacy: &foundLegacy)
        var smartMonitorExports: [LegacyMacConfigExport.SmartMonitorExport] = []
        var bleTokens: [String: String] = [:]
        for mon in monitors {
            let idStr = mon.id.uuidString
            let hasToken = mon.bluetooth.hasPairedCredentials
            if hasToken {
                bleTokens[idStr] = mon.bluetooth.token
            }
            let linkedStable = mon.linkedDisplayUUID?.uppercased() ?? ""
            smartMonitorExports.append(
                LegacyMacConfigExport.SmartMonitorExport(
                    id: idStr,
                    name: mon.name,
                    linkedDisplayId: linkedStable,
                    manualDisplayOverride: mon.manualDisplayOverride ?? false,
                    adb: LegacyMacConfigExport.SmartMonitorAdbExport(
                        enabled: mon.adb.enabled,
                        address: mon.adb.normalizedAddress ?? mon.adb.address
                    ),
                    ble: LegacyMacConfigExport.SmartMonitorBleExport(
                        enabled: mon.bluetooth.enabled,
                        deviceId: mon.bluetooth.deviceId ?? "",
                        peripheralId: mon.bluetooth.peripheralUUID?.uuidString ?? "",
                        hasToken: hasToken
                    )
                )
            )
        }

        // 3. 外部 DDC 显示器设置（只读）
        let externalDisplays: [LegacyMacConfigExport.ExternalDisplayExport] = {
            guard let data = defaults.data(forKey: DdcSettingsStore.storageKey),
                  let dict = try? JSONDecoder().decode([String: DdcDisplaySettings].self, from: data) else {
                return []
            }
            if !dict.isEmpty { foundLegacy = true }
            return dict.values
                .sorted(by: { $0.displayKey < $1.displayKey })
                .map { item in
                    let backend: String
                    if item.forceAlphaOverlay {
                        backend = "alpha"
                    } else if item.forceSoftwareGamma {
                        backend = "gamma"
                    } else {
                        backend = "auto"
                    }
                    let ports = item.customInputPorts.map {
                        LegacyMacConfigExport.ExternalPortExport(
                            opcode: Int($0.vcpOpcode),
                            code: Int($0.code),
                            label: $0.label
                        )
                    }
                    return LegacyMacConfigExport.ExternalDisplayExport(
                        stableId: item.displayKey,
                        edidHardwareId: item.edidDisplayKey,
                        customName: item.customName,
                        brightnessBackend: backend,
                        captureVolumeKeys: item.captureVolumeKeys,
                        ports: ports,
                        hiddenPresetCodes: item.hiddenPresetCodes.map(Int.init),
                        lastAnchoredLocalInputCode: item.lastAnchoredLocalInputCode.map(Int.init)
                    )
                }
        }()

        // 4. 隐藏 UI 键：g3-display-aliases / g4-display-maps / appearance-v1 / gpui.*
        let aliases: [String: String] = {
            guard let raw = defaults.dictionary(forKey: displayAliasesKey) as? [String: String] else {
                return [:]
            }
            if !raw.isEmpty { foundLegacy = true }
            return raw
        }()

        let portHostOverrides: [String: [String: String]] = {
            guard let raw = defaults.dictionary(forKey: displayPortMapsKey) as? [String: [String: Int]] else {
                return [:]
            }
            if !raw.isEmpty { foundLegacy = true }
            var mapped: [String: [String: String]] = [:]
            for (displayKey, ports) in raw {
                var inner: [String: String] = [:]
                for (portCode, hostInt) in ports {
                    switch hostInt {
                    case 1: inner[portCode] = "mac"
                    case 0: inner[portCode] = "win"
                    default: inner[portCode] = "auto"
                    }
                }
                if !inner.isEmpty {
                    mapped[displayKey] = inner
                }
            }
            return mapped
        }()

        var rawAppearanceV1: UInt32?
        var decodedAppearance: LegacyAppearanceBits?
        if let num = defaults.object(forKey: appearanceV1Key) as? NSNumber {
            foundLegacy = true
            let raw = num.uint32Value
            rawAppearanceV1 = raw
            decodedAppearance = LegacyAppearanceBits(rawValue: raw)
        }

        let theme = decodedAppearance.map { $0.softTheme ? "soft" : "glass" } ?? "glass"
        let appearance = decodedAppearance.map { $0.darkAppearance ? "dark" : "light" } ?? "system"
        let embossDepth = decodedAppearance?.embossDepth ?? 50

        let notifyFiles = readBool(defaults, key: gpuiFilesKey, defaultValue: true, foundLegacy: &foundLegacy)
        let notifyDevices = readBool(defaults, key: gpuiDevicesKey, defaultValue: true, foundLegacy: &foundLegacy)
        let showHud: Bool = {
            if defaults.object(forKey: Config.showScreenHudOverlayKey) != nil {
                foundLegacy = true
                return defaults.bool(forKey: Config.showScreenHudOverlayKey)
            }
            if defaults.object(forKey: gpuiHudKey) != nil {
                foundLegacy = true
                return defaults.bool(forKey: gpuiHudKey)
            }
            return true
        }()

        let showPictureControls = readBool(
            defaults,
            key: Config.showPictureControlsInPanelKey,
            defaultValue: decodedAppearance?.showPictureControls ?? true,
            foundLegacy: &foundLegacy
        )
        let showDisplayPower = readBool(
            defaults,
            key: Config.showDisplayPowerInPanelKey,
            defaultValue: decodedAppearance?.showDisplayPower ?? true,
            foundLegacy: &foundLegacy
        )
        let showTopologyRebuild = readBool(
            defaults,
            key: Config.showTopologyRebuildInPanelKey,
            defaultValue: decodedAppearance?.showTopologyRebuild ?? true,
            foundLegacy: &foundLegacy
        )
        let showAudioMixer = readBool(
            defaults,
            key: Config.showAudioMixerInPanelKey,
            defaultValue: decodedAppearance?.showAudioMixer ?? true,
            foundLegacy: &foundLegacy
        )

        // 5. 显示器选择、同步、异机断连、手动英寸、局域网发现、接缝畸变
        let selectedId: String = {
            if let raw = defaults.string(forKey: selectedMonitorKey), !raw.isEmpty {
                foundLegacy = true
                return raw
            }
            return ""
        }()
        let syncInputSwitch = readBool(defaults, key: InputHotkeyStore.syncPanelKey, defaultValue: false, foundLegacy: &foundLegacy)
        let offHostAutoDisconnect = readBool(
            defaults,
            key: Config.offHostAutoDisconnectEnabledKey,
            defaultValue: true,
            foundLegacy: &foundLegacy
        )
        let localSeamWarp = readBool(defaults, key: localSeamWarpEnabledKey, defaultValue: true, foundLegacy: &foundLegacy)
        let lanDiscoveryAuthorized = readBool(defaults, key: lanDiscoveryAuthorizedKey, defaultValue: false, foundLegacy: &foundLegacy)
        let manualDiagonalInches = effectiveWorkspace?.manualDiagonalInches ?? [:]

        // 6. KVM（含按对端隔离的跨屏鼠标速度）
        let kvmEnabled = readBool(defaults, key: Config.softKvmEnabledKey, defaultValue: true, foundLegacy: &foundLegacy)
        let kvmFocusFollow = readBool(defaults, key: Config.softKvmSwitchFocusFollowKey, defaultValue: false, foundLegacy: &foundLegacy)
        let kvmToggleHotkey = readSoftKvmToggleHotkeyString(from: defaults, foundLegacy: &foundLegacy)
        let crossMouseSpeed = readCrossMouseSpeeds(from: defaults, foundLegacy: &foundLegacy)

        // 7. Clipboard
        let clipboardEnabled = readBool(defaults, key: Config.clipboardSyncEnabledKey, defaultValue: true, foundLegacy: &foundLegacy)
        let defaultPasteDir: String = {
            if let raw = defaults.string(forKey: Config.defaultPasteDirectoryKey)?.trimmingCharacters(in: .whitespacesAndNewlines),
               !raw.isEmpty {
                foundLegacy = true
                return (raw as NSString).expandingTildeInPath
            }
            return ""
        }()

        // 8. Audio（含全部声学延迟补偿键）
        let captureVolumeKeys = readBool(defaults, key: captureVolumeKeysKey, defaultValue: true, foundLegacy: &foundLegacy)
        let volumeRoutingMode: String = {
            if let raw = defaults.string(forKey: audioVolumeRoutingModeKey) {
                foundLegacy = true
                switch raw {
                case AudioVolumeRoutingMode.alwaysControlCursorMonitor.rawValue, "always_cursor_monitor":
                    return "always_cursor_monitor"
                default:
                    return "follow_active_output"
                }
            }
            return "follow_active_output"
        }()
        let volumeKeyTarget = readVolumeKeyTargetString(from: defaults, key: volumeKeyTargetKey, foundLegacy: &foundLegacy)
        let autoSpeakerAec = readBool(defaults, key: Config.autoSpeakerAecKey, defaultValue: true, foundLegacy: &foundLegacy)
        let routerViewMode: String = {
            if let raw = defaults.string(forKey: Config.audioRouterViewModeKey),
               let mode = AudioRouterViewMode(rawValue: raw) {
                foundLegacy = true
                return mode.rawValue
            }
            return AudioRouterViewMode.tape.rawValue
        }()
        let routerExpanded = readBool(defaults, key: Config.audioRouterExpandedKey, defaultValue: false, foundLegacy: &foundLegacy)
        let micExpanded = readBool(defaults, key: Config.audioMicExpandedKey, defaultValue: true, foundLegacy: &foundLegacy)
        let expandedColumn: String = {
            if let raw = defaults.string(forKey: Config.audioExpandedColumnKey) {
                foundLegacy = true
                switch raw {
                case "", "mic", "hosts", "outputs": return raw
                default: return "mic"
                }
            }
            return "mic"
        }()
        let focusedOutputId: String = {
            if let raw = defaults.string(forKey: Config.audioFocusedOutputIdKey) {
                if !raw.isEmpty { foundLegacy = true }
                return raw
            }
            return ""
        }()
        let endpointAcousticOffsets = readEndpointAcousticOffsets(from: defaults, foundLegacy: &foundLegacy)

        // 9. Hotkeys
        let captureBrightnessKeys = readBool(defaults, key: captureBrightnessKeysKey, defaultValue: true, foundLegacy: &foundLegacy)
        let brightnessKeyTarget = readVolumeKeyTargetString(
            from: defaults,
            key: Config.brightnessKeyTargetKey,
            foundLegacy: &foundLegacy
        )
        let inputSwitchTarget = readInputHotkeyTargetString(from: defaults, foundLegacy: &foundLegacy)
        let inputHotkeys = readInputHotkeyStrings(from: defaults, foundLegacy: &foundLegacy)

        // 10. UI / Daemon / Engine Overrides
        let showDockIcon = readBool(defaults, key: showDockIconKey, defaultValue: false, foundLegacy: &foundLegacy)
        let showMonitorVolumeOsd = readBool(defaults, key: Config.showMonitorVolumeOsdKey, defaultValue: false, foundLegacy: &foundLegacy)
        let debugLogging = readBool(defaults, key: Config.debugLoggingEnabledKey, defaultValue: false, foundLegacy: &foundLegacy)
        let launchAtLogin = launchAtLoginProvider()
        let audioOpusFallback = readBool(
            defaults,
            key: AudioOpusFallbackConfig.userDefaultsKey,
            defaultValue: true,
            foundLegacy: &foundLegacy
        )
        let kvmV3 = readBool(defaults, key: KvmEngineV3Config.userDefaultsKey, defaultValue: true, foundLegacy: &foundLegacy)
        let transferV3: Bool = {
            if defaults.object(forKey: TransferEngineV3Config.userDefaultsKey) != nil {
                foundLegacy = true
                return defaults.bool(forKey: TransferEngineV3Config.userDefaultsKey)
            }
            if defaults.object(forKey: TransferEngineV3Config.legacyUserDefaultsKey) != nil {
                foundLegacy = true
                return defaults.bool(forKey: TransferEngineV3Config.legacyUserDefaultsKey)
            }
            return true
        }()

        // 11. Runtime state, Host ID, Trusted Peer Slots, WAL
        let hostIdFromDefaults = defaults.string(forKey: Config.hostIdKey)
        if let h = hostIdFromDefaults, !h.isEmpty { foundLegacy = true }
        let resolvedHostId = hostIdFromDefaults ?? peerIdentity?.hostId ?? ""
        let hasLaunchedBefore = readBool(defaults, key: hasLaunchedBeforeKey, defaultValue: false, foundLegacy: &foundLegacy)
        let onboardingCompleted = readBool(defaults, key: onboardingCompletedKey, defaultValue: false, foundLegacy: &foundLegacy)

        let trustedPeerSlots: [LegacyMacConfigExport.TrustedPeerSlotExport] = {
            guard let data = defaults.data(forKey: trustedPeerSlotsKey),
                  let decoded = try? JSONDecoder().decode([LegacyTrustedPeerSlotRecord].self, from: data) else {
                return []
            }
            if !decoded.isEmpty { foundLegacy = true }
            return decoded.map {
                LegacyMacConfigExport.TrustedPeerSlotExport(
                    peerHostId: $0.peerHostId,
                    peerHostName: $0.peerHostName,
                    peerOs: $0.peerOs,
                    lastKnownIp: $0.lastKnownIP,
                    lastConnectedAtMs: $0.lastConnectedAtMs
                )
            }
        }()

        let softDisabledIds: [UInt32] = {
            guard let raw = defaults.array(forKey: SystemDisplayManager.trackedDisabledKey) as? [Int] else {
                return []
            }
            if !raw.isEmpty { foundLegacy = true }
            return raw.compactMap { UInt32(exactly: $0) }.filter { $0 != 0 }.sorted()
        }()
        let knownBuiltinIds: [UInt32] = {
            guard let raw = defaults.array(forKey: SystemDisplayManager.knownBuiltinIdsKey) as? [Int] else {
                return []
            }
            if !raw.isEmpty { foundLegacy = true }
            return raw.compactMap { UInt32(exactly: $0) }.filter { $0 != 0 }.sorted()
        }()
        let audioCrashRecoveryUid: String? = {
            if let uid = defaults.string(forKey: MacDefaultInputDeviceReconciler.crashRecoveryWalKey), !uid.isEmpty {
                foundLegacy = true
                return uid
            }
            return nil
        }()

        // 12. Secrets bundle（仅在 includeSecrets == true 时装配）
        var pairedPeerPubKeys: [String: String] = [:]
        if let paired = peerIdentity?.pairedPeer, !paired.peerHostId.isEmpty, !paired.peerIdPubHex.isEmpty {
            pairedPeerPubKeys[paired.peerHostId] = paired.peerIdPubHex
        }
        let secrets: LegacyMacConfigExport.SecretsBundle? = includeSecrets
            ? LegacyMacConfigExport.SecretsBundle(
                schemaVersion: 1,
                peerIdentity: LegacyMacConfigExport.PeerIdentitySecrets(
                    hostId: peerIdentity?.hostId ?? resolvedHostId,
                    ed25519PrivateKeyHex: peerIdentity?.identityPrivateKeyRawHex ?? "",
                    pairedPeerPublicKeys: pairedPeerPubKeys
                ),
                bleTokens: bleTokens
            )
            : nil

        let config = LegacyMacConfigExport.DeclarativeConfig(
            schemaVersion: 1,
            daemon: .init(
                launchAtLogin: launchAtLogin,
                startupMode: "engine_and_tray",
                debugLogging: debugLogging
            ),
            ui: .init(
                showDockIcon: showDockIcon,
                theme: theme,
                appearance: appearance,
                embossDepth: embossDepth,
                showHud: showHud,
                showMonitorVolumeOsd: showMonitorVolumeOsd,
                notifyFiles: notifyFiles,
                notifyDevices: notifyDevices,
                panel: .init(
                    showDisplayCard: true,
                    showPictureControls: showPictureControls,
                    showDisplayPower: showDisplayPower,
                    showTopologyRebuild: showTopologyRebuild,
                    showAudioMixer: showAudioMixer
                )
            ),
            displays: .init(
                selectedId: selectedId,
                syncInputSwitch: syncInputSwitch,
                offHostAutoDisconnect: offHostAutoDisconnect,
                manualDiagonalInches: manualDiagonalInches,
                aliases: aliases,
                portHostOverrides: portHostOverrides,
                smartMonitors: smartMonitorExports,
                external: externalDisplays
            ),
            layout: .init(localSeamWarp: localSeamWarp),
            peer: .init(lanDiscoveryAuthorized: lanDiscoveryAuthorized),
            kvm: .init(
                enabled: kvmEnabled,
                switchFocusFollow: kvmFocusFollow,
                toggleHotkey: kvmToggleHotkey,
                crossMouseSpeed: crossMouseSpeed
            ),
            clipboard: .init(
                enabled: clipboardEnabled,
                defaultPasteDirectory: defaultPasteDir
            ),
            audio: .init(
                captureVolumeKeys: captureVolumeKeys,
                volumeRoutingMode: volumeRoutingMode,
                volumeKeyTarget: volumeKeyTarget,
                autoSpeakerAec: autoSpeakerAec,
                routerViewMode: routerViewMode,
                routerExpanded: routerExpanded,
                micExpanded: micExpanded,
                expandedColumn: expandedColumn,
                focusedOutputId: focusedOutputId,
                endpointAcousticOffsetsMs: endpointAcousticOffsets
            ),
            hotkeys: .init(
                captureBrightnessKeys: captureBrightnessKeys,
                brightnessKeyTarget: brightnessKeyTarget,
                brightnessUp: "",
                brightnessDown: "",
                inputSwitchTarget: inputSwitchTarget,
                inputs: inputHotkeys
            ),
            engineOverrides: .init(
                audioOpusFallback: audioOpusFallback,
                kvmV3: kvmV3,
                transferV3: transferV3
            )
        )

        let state = LegacyMacConfigExport.RuntimeState(
            schemaVersion: 1,
            hostId: resolvedHostId,
            hasLaunchedBefore: hasLaunchedBefore,
            onboardingCompleted: onboardingCompleted,
            peerRuntime: .init(
                pairedPeerHostId: peerIdentity?.pairedPeer?.peerHostId,
                pairedPeerName: peerIdentity?.pairedPeer?.peerHostName,
                pairedPeerOs: peerIdentity?.pairedPeer?.peerOs,
                lastClockBiasMs: peerIdentity?.lastClockBiasMs ?? 0,
                trustedPeerSlots: trustedPeerSlots
            ),
            workspace: effectiveWorkspace,
            recoveryWal: .init(
                softDisabledDisplays: softDisabledIds,
                knownBuiltinDisplayIds: knownBuiltinIds,
                audioDefaultInputRecoveryUid: audioCrashRecoveryUid
            )
        )

        return LegacyMacConfigExport(
            source: "macos_defaults",
            hasLegacyData: foundLegacy,
            rawAppearanceV1: rawAppearanceV1,
            config: config,
            state: state,
            secrets: secrets
        )
    }

    static func exportJSONData(
        defaults: UserDefaults = .standard,
        peerIdentityURL: URL = PeerIdentityStore.defaultStorageURL,
        displayWorkspaceURL: URL = DisplayWorkspaceStore.defaultStorageURL,
        launchAtLoginProvider: () -> Bool = { LaunchAtLogin.currentStatus().isEnabled },
        includeSecrets: Bool = true
    ) throws -> Data {
        let snapshot = exportSnapshot(
            defaults: defaults,
            peerIdentityURL: peerIdentityURL,
            displayWorkspaceURL: displayWorkspaceURL,
            launchAtLoginProvider: launchAtLoginProvider,
            includeSecrets: includeSecrets
        )
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        return try encoder.encode(snapshot)
    }

    /// 生成严格对齐 Rust `midisplay-control::migration::migrate_macos` 契约的 JSON 字节
    /// （结构：`{"defaults": {...}, "peer_identity": {...}, "display_workspace": {...}}`），
    /// 供 `md_control_config_migrate_legacy_json("macos_defaults", ...)` 直接消费；绝不修改或删除旧存储。
    static func exportRustMigrationPayloadJSONData(
        defaults: UserDefaults = .standard,
        peerIdentityURL: URL = PeerIdentityStore.defaultStorageURL,
        displayWorkspaceURL: URL = DisplayWorkspaceStore.defaultStorageURL,
        launchAtLoginProvider: () -> Bool = { LaunchAtLogin.currentStatus().isEnabled },
        includeSecrets: Bool = true
    ) throws -> Data {
        let snapshot = exportSnapshot(
            defaults: defaults,
            peerIdentityURL: peerIdentityURL,
            displayWorkspaceURL: displayWorkspaceURL,
            launchAtLoginProvider: launchAtLoginProvider,
            includeSecrets: includeSecrets
        )

        var defs: [String: AnyCodableValue] = [:]

        // 1. Smart monitors (`MonitorSwitch.monitors.v2`)
        if !snapshot.config.displays.smartMonitors.isEmpty {
            let monitorsArr: [AnyCodableValue] = snapshot.config.displays.smartMonitors.map { mon in
                var bleObj: [String: AnyCodableValue] = [
                    "enabled": .bool(mon.ble.enabled),
                    "deviceId": .string(mon.ble.deviceId),
                    "peripheralUUID": .string(mon.ble.peripheralId),
                ]
                if includeSecrets, let tok = snapshot.secrets?.bleTokens[mon.id], !tok.isEmpty {
                    bleObj["token"] = .string(tok)
                }
                return .object([
                    "id": .string(mon.id),
                    "name": .string(mon.name),
                    "linkedDisplayId": .string(mon.linkedDisplayId),
                    "manualDisplayOverride": .bool(mon.manualDisplayOverride),
                    "adb": .object([
                        "enabled": .bool(mon.adb.enabled),
                        "address": .string(mon.adb.address),
                    ]),
                    "bluetooth": .object(bleObj),
                ])
            }
            defs[monitorsKey] = .array(monitorsArr)
        }

        if !snapshot.config.displays.selectedId.isEmpty {
            defs[selectedMonitorKey] = .string(snapshot.config.displays.selectedId)
        }
        if !snapshot.state.hostId.isEmpty {
            defs[Config.hostIdKey] = .string(snapshot.state.hostId)
        }
        if !snapshot.state.peerRuntime.trustedPeerSlots.isEmpty,
           let slotsVal = try? AnyCodableValue.fromEncodable(snapshot.state.peerRuntime.trustedPeerSlots) {
            defs[trustedPeerSlotsKey] = slotsVal
        }

        // 6. DDC external displays
        if !snapshot.config.displays.external.isEmpty,
           let extVal = try? AnyCodableValue.fromEncodable(snapshot.config.displays.external) {
            defs[DdcSettingsStore.storageKey] = extVal
        }

        // 7. Hidden GPUI/display keys
        if !snapshot.config.displays.aliases.isEmpty {
            defs[displayAliasesKey] = .object(snapshot.config.displays.aliases.mapValues { .string($0) })
        }
        if !snapshot.config.displays.portHostOverrides.isEmpty {
            var mapsObj: [String: AnyCodableValue] = [:]
            for (dispKey, inner) in snapshot.config.displays.portHostOverrides {
                mapsObj[dispKey] = .object(inner.mapValues { .string($0) })
            }
            defs[displayPortMapsKey] = .object(mapsObj)
        }

        // 8. Display & layout & peer flags
        defs[Config.offHostAutoDisconnectEnabledKey] = .bool(snapshot.config.displays.offHostAutoDisconnect)
        defs[InputHotkeyStore.syncPanelKey] = .bool(snapshot.config.displays.syncInputSwitch)
        defs[localSeamWarpEnabledKey] = .bool(snapshot.config.layout.localSeamWarp)
        defs[lanDiscoveryAuthorizedKey] = .bool(snapshot.config.peer.lanDiscoveryAuthorized)

        // 9. KVM
        defs[Config.softKvmEnabledKey] = .bool(snapshot.config.kvm.enabled)
        defs[Config.softKvmToggleHotkeyKey] = .string(snapshot.config.kvm.toggleHotkey)
        defs[Config.softKvmSwitchFocusFollowKey] = .bool(snapshot.config.kvm.switchFocusFollow)
        for (pairKey, scale) in snapshot.config.kvm.crossMouseSpeed {
            defs["\(Config.softKvmCrossMouseSpeedKeyPrefix)\(pairKey)"] = .double(scale)
        }

        // 10. Clipboard
        defs[Config.clipboardSyncEnabledKey] = .bool(snapshot.config.clipboard.enabled)
        if !snapshot.config.clipboard.defaultPasteDirectory.isEmpty {
            defs[Config.defaultPasteDirectoryKey] = .string(snapshot.config.clipboard.defaultPasteDirectory)
        }

        // 11. Audio
        defs[captureVolumeKeysKey] = .bool(snapshot.config.audio.captureVolumeKeys)
        defs[volumeKeyTargetKey] = .string(snapshot.config.audio.volumeKeyTarget)
        defs[audioVolumeRoutingModeKey] = .string(snapshot.config.audio.volumeRoutingMode)
        defs[Config.autoSpeakerAecKey] = .bool(snapshot.config.audio.autoSpeakerAec)
        defs[Config.audioRouterViewModeKey] = .string(snapshot.config.audio.routerViewMode)
        defs[Config.audioRouterExpandedKey] = .bool(snapshot.config.audio.routerExpanded)
        defs[Config.audioMicExpandedKey] = .bool(snapshot.config.audio.micExpanded)
        defs[Config.audioExpandedColumnKey] = .string(snapshot.config.audio.expandedColumn)
        if !snapshot.config.audio.focusedOutputId.isEmpty {
            defs[Config.audioFocusedOutputIdKey] = .string(snapshot.config.audio.focusedOutputId)
        }
        for (endpointId, ms) in snapshot.config.audio.endpointAcousticOffsetsMs {
            defs["\(acousticOffsetPrefixPrimary)\(endpointId)"] = .double(ms)
        }

        // 12. Hotkeys
        defs[captureBrightnessKeysKey] = .bool(snapshot.config.hotkeys.captureBrightnessKeys)
        defs[Config.brightnessKeyTargetKey] = .string(snapshot.config.hotkeys.brightnessKeyTarget)
        defs[InputHotkeyStore.targetKey] = .string(snapshot.config.hotkeys.inputSwitchTarget)
        defs[InputHotkeyStore.bindingsKey] = .object([
            "dp": .string(snapshot.config.hotkeys.inputs.dp),
            "hdmi1": .string(snapshot.config.hotkeys.inputs.hdmi1),
            "hdmi2": .string(snapshot.config.hotkeys.inputs.hdmi2),
            "usbc": .string(snapshot.config.hotkeys.inputs.usbc),
        ])

        // 13. UI & appearance (`migrate_macos` expects decoded JSON object for `appearance-v1`)
        defs[appearanceV1Key] = .object([
            "theme": .string(snapshot.config.ui.theme),
            "appearance": .string(snapshot.config.ui.appearance),
            "emboss_depth": .int(Int64(snapshot.config.ui.embossDepth)),
            "show_picture_controls": .bool(snapshot.config.ui.panel.showPictureControls),
            "show_audio_mixer": .bool(snapshot.config.ui.panel.showAudioMixer),
            "show_display_power": .bool(snapshot.config.ui.panel.showDisplayPower),
            "show_topology_rebuild": .bool(snapshot.config.ui.panel.showTopologyRebuild),
        ])
        defs[showDockIconKey] = .bool(snapshot.config.ui.showDockIcon)
        defs[gpuiHudKey] = .bool(snapshot.config.ui.showHud)
        defs[gpuiFilesKey] = .bool(snapshot.config.ui.notifyFiles)
        defs[gpuiDevicesKey] = .bool(snapshot.config.ui.notifyDevices)
        defs["showMonitorVolumeOsd"] = .bool(snapshot.config.ui.showMonitorVolumeOsd)
        defs["panel.showDisplayCard"] = .bool(snapshot.config.ui.panel.showDisplayCard)
        defs["panel.showPictureControls"] = .bool(snapshot.config.ui.panel.showPictureControls)
        defs["panel.showDisplayPower"] = .bool(snapshot.config.ui.panel.showDisplayPower)
        defs["panel.showTopologyRebuild"] = .bool(snapshot.config.ui.panel.showTopologyRebuild)
        defs["showAudioMixerInPanel"] = .bool(snapshot.config.ui.panel.showAudioMixer)

        // 14. Daemon & diagnostics
        defs[Config.debugLoggingEnabledKey] = .bool(snapshot.config.daemon.debugLogging)
        defs["SMAppService.mainApp"] = .bool(snapshot.config.daemon.launchAtLogin)

        // 15. Engine overrides
        defs[AudioOpusFallbackConfig.userDefaultsKey] = .bool(snapshot.config.engineOverrides.audioOpusFallback)
        defs["kvmEngineV3Enabled"] = .bool(snapshot.config.engineOverrides.kvmV3)
        defs["transferEngineV3Enabled"] = .bool(snapshot.config.engineOverrides.transferV3)

        // 16. State flags & WAL
        defs[hasLaunchedBeforeKey] = .bool(snapshot.state.hasLaunchedBefore)
        defs["onboardingCompleted"] = .bool(snapshot.state.onboardingCompleted)
        if !snapshot.state.recoveryWal.softDisabledDisplays.isEmpty {
            defs["softDisabledDisplays"] = .array(snapshot.state.recoveryWal.softDisabledDisplays.map { .int(Int64($0)) })
        }

        var root: [String: AnyCodableValue] = ["defaults": .object(defs)]

        // 4. `peer_identity`
        if let rawPeerData = try? Data(contentsOf: peerIdentityURL),
           var peerObj = (try? JSONDecoder().decode([String: AnyCodableValue].self, from: rawPeerData)) {
            if !includeSecrets {
                peerObj.removeValue(forKey: "identityPrivateKeyRawHex")
                peerObj.removeValue(forKey: "ed25519PrivateKeyHex")
                peerObj.removeValue(forKey: "x25519PrivateKeyHex")
            }
            root["peer_identity"] = .object(peerObj)
        }

        // 5. `display_workspace`
        if let ws = snapshot.state.workspace,
           let wsVal = try? AnyCodableValue.fromEncodable(ws) {
            root["display_workspace"] = wsVal
        }

        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        return try encoder.encode(AnyCodableValue.object(root))
    }

    // MARK: - 内部只读解析辅助

    private static func readBool(
        _ defaults: UserDefaults,
        key: String,
        defaultValue: Bool,
        foundLegacy: inout Bool
    ) -> Bool {
        guard defaults.object(forKey: key) != nil else { return defaultValue }
        foundLegacy = true
        return defaults.bool(forKey: key)
    }

    private static func readMonitorsReadOnly(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> [MonitorProfile] {
        if let data = defaults.data(forKey: monitorsKey),
           let decoded = try? JSONDecoder().decode([MonitorProfile].self, from: data) {
            if !decoded.isEmpty { foundLegacy = true }
            return decoded
        }
        // 只读回退旧版单设备键（绝不写回 UserDefaults）
        let legacyAddress = defaults.string(forKey: Config.legacyDeviceAddressKey).flatMap(Config.normalize)
        let legacyMode = defaults.string(forKey: Config.legacyConnectionModeKey)
        let legacyToken = defaults.string(forKey: Config.legacyBleTokenKey)
        let legacyPeripheral = defaults.string(forKey: Config.legacyBlePeripheralKey).flatMap(UUID.init(uuidString:))
        guard legacyAddress != nil || legacyMode != nil || legacyToken != nil || legacyPeripheral != nil else {
            return []
        }
        foundLegacy = true
        let bleEnabled = legacyMode == "bluetooth" || (legacyMode == nil && legacyAddress == nil)
        let adbEnabled = legacyAddress != nil && (legacyMode == "adb" || legacyMode == nil || legacyMode == "bluetooth")
        let profile = MonitorProfile(
            name: "Redmi G Pro 27U",
            bluetooth: BluetoothConfig(
                enabled: bleEnabled,
                token: legacyToken ?? Config.defaultBleToken,
                deviceId: nil,
                peripheralUUID: legacyPeripheral
            ),
            adb: AdbConfig(enabled: adbEnabled, address: legacyAddress ?? "")
        )
        return profile.hasAnyTransport ? [profile] : []
    }

    private static func readVolumeKeyTargetString(
        from defaults: UserDefaults,
        key: String,
        foundLegacy: inout Bool
    ) -> String {
        guard let data = defaults.data(forKey: key),
              let target = try? JSONDecoder().decode(VolumeKeyTarget.self, from: data) else {
            return "cursor"
        }
        foundLegacy = true
        switch target {
        case .cursor: return "cursor"
        case .selected: return "selected"
        case .monitor(let uuid): return "monitor:\(uuid.uuidString)"
        }
    }

    private static func readInputHotkeyTargetString(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> String {
        guard let data = defaults.data(forKey: InputHotkeyStore.targetKey),
              let target = try? JSONDecoder().decode(InputHotkeyTarget.self, from: data) else {
            return "all"
        }
        foundLegacy = true
        switch target {
        case .cursor: return "cursor"
        case .selected: return "selected"
        case .allOnline: return "all"
        case .monitor(let uuid): return "monitor:\(uuid.uuidString)"
        }
    }

    private static func readInputHotkeyStrings(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> LegacyMacConfigExport.HotkeysInputsConfig {
        guard let data = defaults.data(forKey: InputHotkeyStore.bindingsKey),
              let rawMap = try? JSONDecoder().decode([String: HotkeyBinding].self, from: data) else {
            return .init(dp: "", hdmi1: "", hdmi2: "", usbc: "")
        }
        if !rawMap.isEmpty { foundLegacy = true }
        return .init(
            dp: rawMap[InputSource.dp.rawValue].map(canonicalHotkeyString(from:)) ?? "",
            hdmi1: rawMap[InputSource.hdmi1.rawValue].map(canonicalHotkeyString(from:)) ?? "",
            hdmi2: rawMap[InputSource.hdmi2.rawValue].map(canonicalHotkeyString(from:)) ?? "",
            usbc: rawMap[InputSource.usbc.rawValue].map(canonicalHotkeyString(from:)) ?? ""
        )
    }

    private static func readSoftKvmToggleHotkeyString(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> String {
        if let data = defaults.data(forKey: Config.softKvmToggleHotkeyKey) {
            foundLegacy = true
            let cfg = SoftKvmToggleHotkeyConfig.decodeOrMigrate(from: data)
            return canonicalSoftKvmHotkeyString(from: cfg)
        }
        if let legacyData = defaults.data(forKey: Config.softKvmTriggerConfigKey) {
            foundLegacy = true
            let cfg = SoftKvmToggleHotkeyConfig.decodeOrMigrate(from: legacyData)
            return canonicalSoftKvmHotkeyString(from: cfg)
        }
        return canonicalSoftKvmHotkeyString(from: .defaultToggle)
    }

    static func canonicalHotkeyString(from binding: HotkeyBinding) -> String {
        guard binding.isValid else { return "" }
        var parts: [String] = []
        if (binding.carbonModifiers & HotkeyBinding.controlMask) != 0 { parts.append("Ctrl") }
        if (binding.carbonModifiers & HotkeyBinding.optionMask) != 0 { parts.append("Alt") }
        if (binding.carbonModifiers & HotkeyBinding.shiftMask) != 0 { parts.append("Shift") }
        if (binding.carbonModifiers & HotkeyBinding.commandMask) != 0 { parts.append("Cmd") }
        parts.append(binding.keyDisplayString)
        return parts.joined(separator: "+")
    }

    static func canonicalSoftKvmHotkeyString(from config: SoftKvmToggleHotkeyConfig) -> String {
        let effective = config.isValid ? config : .defaultToggle
        var parts: [String] = []
        let flags = CGEventFlags(rawValue: effective.modifierFlagsRaw & SoftKvmToggleHotkeyConfig.standardModifierMask)
        if flags.contains(.maskControl) { parts.append("Ctrl") }
        if flags.contains(.maskAlternate) { parts.append("Alt") }
        if flags.contains(.maskShift) { parts.append("Shift") }
        if flags.contains(.maskCommand) { parts.append("Cmd") }
        parts.append(HotkeyBinding.keyName(for: UInt32(effective.keyCode)))
        return parts.joined(separator: "+")
    }

    private static func readCrossMouseSpeeds(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> [String: Double] {
        let prefix = Config.softKvmCrossMouseSpeedKeyPrefix
        let allEntries = defaults.dictionaryRepresentation()
        var result: [String: Double] = [:]
        for (key, value) in allEntries where key.hasPrefix(prefix) {
            let suffix = String(key.dropFirst(prefix.count))
            let parts = suffix.split(separator: ".", maxSplits: 1, omittingEmptySubsequences: false)
            guard parts.count == 2,
                  let localData = Data(peerHexString: String(parts[0])),
                  let peerData = Data(peerHexString: String(parts[1])),
                  let localId = String(data: localData, encoding: .utf8),
                  let peerId = String(data: peerData, encoding: .utf8),
                  !localId.isEmpty, !peerId.isEmpty else {
                continue
            }
            let scale: Double?
            if let jsonString = value as? String,
               let data = jsonString.data(using: .utf8),
               let rec = try? JSONDecoder().decode(LegacyCrossMouseSpeedRecord.self, from: data) {
                scale = rec.crossMouseSpeedScale
            } else if let num = value as? NSNumber {
                scale = num.doubleValue
            } else {
                scale = nil
            }
            if let scale, scale.isFinite {
                foundLegacy = true
                result["\(localId).\(peerId)"] = min(2.0, max(0.25, scale))
            }
        }
        return result
    }

    private static func readEndpointAcousticOffsets(
        from defaults: UserDefaults,
        foundLegacy: inout Bool
    ) -> [String: Double] {
        let allEntries = defaults.dictionaryRepresentation()
        var result: [String: Double] = [:]
        // 先读短前缀 `userOffsetMs.*`，再读主前缀 `com.midisplay.audio.userAcousticOffsetMs.*`（主前缀优先级更高）
        for (key, value) in allEntries where key.hasPrefix(acousticOffsetPrefixShort) {
            let endpointId = String(key.dropFirst(acousticOffsetPrefixShort.count))
            guard !endpointId.isEmpty, let num = value as? NSNumber, num.doubleValue.isFinite else { continue }
            foundLegacy = true
            result[endpointId] = num.doubleValue
        }
        for (key, value) in allEntries where key.hasPrefix(acousticOffsetPrefixPrimary) {
            let endpointId = String(key.dropFirst(acousticOffsetPrefixPrimary.count))
            guard !endpointId.isEmpty, let num = value as? NSNumber, num.doubleValue.isFinite else { continue }
            foundLegacy = true
            result[endpointId] = num.doubleValue
        }
        return result
    }
}

// MARK: - Phase 1 短期镜像工具（将规范配置写入同步镜像回进程内 GPUI 直读的 UserDefaults 键）

enum LegacyUiDefaultsMirror {
    static func mirrorUiSetting(
        key: String,
        value: Any,
        to defaults: UserDefaults = .standard
    ) {
        switch key {
        case "ui.theme":
            guard let str = value as? String, str == "glass" || str == "soft" else { return }
            updateAppearanceV1(in: defaults) { bits in
                bits.softTheme = (str == "soft")
            }
        case "ui.appearance":
            guard let str = value as? String, ["system", "light", "dark"].contains(str) else { return }
            if str == "light" || str == "dark" {
                updateAppearanceV1(in: defaults) { bits in
                    bits.darkAppearance = (str == "dark")
                }
            }
        case "ui.emboss_depth":
            if let depth = intValue(value) {
                updateAppearanceV1(in: defaults) { bits in
                    bits.embossDepth = min(100, max(0, depth))
                }
            }
        case "ui.show_hud":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: Config.showScreenHudOverlayKey)
                defaults.set(flag, forKey: LegacyMacConfigExporter.gpuiHudKey)
            }
        case "ui.notify_files":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: LegacyMacConfigExporter.gpuiFilesKey)
            }
        case "ui.notify_devices":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: LegacyMacConfigExporter.gpuiDevicesKey)
            }
        case "ui.panel.show_picture_controls":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: Config.showPictureControlsInPanelKey)
                updateAppearanceV1(in: defaults) { $0.showPictureControls = flag }
            }
        case "ui.panel.show_audio_mixer":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: Config.showAudioMixerInPanelKey)
                updateAppearanceV1(in: defaults) { $0.showAudioMixer = flag }
            }
        case "ui.panel.show_display_power":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: Config.showDisplayPowerInPanelKey)
                updateAppearanceV1(in: defaults) { $0.showDisplayPower = flag }
            }
        case "ui.panel.show_topology_rebuild":
            if let flag = value as? Bool {
                defaults.set(flag, forKey: Config.showTopologyRebuildInPanelKey)
                updateAppearanceV1(in: defaults) { $0.showTopologyRebuild = flag }
            }
        default:
            break
        }
    }

    static func mirrorDisplayAlias(
        displayToken: String,
        alias: String?,
        to defaults: UserDefaults = .standard
    ) {
        var map = defaults.dictionary(forKey: LegacyMacConfigExporter.displayAliasesKey) as? [String: String] ?? [:]
        if let alias, !alias.isEmpty {
            map[displayToken] = alias
        } else {
            map.removeValue(forKey: displayToken)
        }
        defaults.set(map, forKey: LegacyMacConfigExporter.displayAliasesKey)
    }

    static func mirrorPortHostOverride(
        displayToken: String,
        portCode: String,
        host: String,
        to defaults: UserDefaults = .standard
    ) {
        var outer = defaults.dictionary(forKey: LegacyMacConfigExporter.displayPortMapsKey)
            as? [String: [String: Int]] ?? [:]
        var inner = outer[displayToken] ?? [:]
        switch host {
        case "mac":
            inner[portCode] = 1
        case "win":
            inner[portCode] = 0
        default:
            inner.removeValue(forKey: portCode)
        }
        if inner.isEmpty {
            outer.removeValue(forKey: displayToken)
        } else {
            outer[displayToken] = inner
        }
        defaults.set(outer, forKey: LegacyMacConfigExporter.displayPortMapsKey)
    }

    private static func updateAppearanceV1(
        in defaults: UserDefaults,
        mutate: (inout LegacyAppearanceBits) -> Void
    ) {
        let existing = (defaults.object(forKey: LegacyMacConfigExporter.appearanceV1Key) as? NSNumber)
            .flatMap { LegacyAppearanceBits(rawValue: $0.uint32Value) } ?? LegacyAppearanceBits()
        var next = existing
        mutate(&next)
        defaults.set(Int(next.encodedRawValue), forKey: LegacyMacConfigExporter.appearanceV1Key)
    }

    private static func intValue(_ any: Any) -> Int? {
        if let i = any as? Int { return i }
        if let d = any as? Double { return Int(d.rounded()) }
        if let n = any as? NSNumber { return n.intValue }
        return nil
    }
}
