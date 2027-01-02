import AppKit
import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - Live AppState -> MacControlBackend 桥接实现（Phase 1）

@MainActor
final class AppStateControlBackend: MacControlBackend {
    unowned let state: AppState
    let launchOptions: DaemonLaunchOptions
    let startedAtUptime: TimeInterval
    let defaults: UserDefaults
    private let isolatedSuiteName: String?
    weak var controlBridge: MacControlBridge?
    private var syncedBleMonitorIds: Set<String> = []
    private let onStopRequested: ((Bool, Bool) -> Void)?
    private let onRestartRequested: ((Bool, Bool) -> Void)?
    private let uiConnectedProvider: () -> Bool
    private let ipcPathProvider: () -> String

    // Phase 2 engine-owned transient state (layout undo stack, tool feedback, HUD/banner for GUI push)
    var layoutUndoStack: [[UnifiedDisplayPlacement]] = []
    var toolFeedbackByDisplayId: [String: String] = [:]
    var transientHudLevel: MacHudLevelSnapshot?
    var transientBanner: MacNoticeBannerSnapshot?
    var cachedLocalMouseSpeedScale: Double = 1.0
    var lastLocalMouseSpeedReadUptime: TimeInterval = -10.0
    var onLaunchUiRequested: ((String?, String?, [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError>)?

    init(
        state: AppState,
        launchOptions: DaemonLaunchOptions,
        defaults: UserDefaults? = nil,
        uiConnectedProvider: @escaping () -> Bool = { false },
        ipcPathProvider: @escaping () -> String = { "" },
        onStopRequested: ((Bool, Bool) -> Void)? = nil,
        onRestartRequested: ((Bool, Bool) -> Void)? = nil
    ) {
        self.state = state
        self.launchOptions = launchOptions
        self.startedAtUptime = ProcessInfo.processInfo.systemUptime
        if let defaults {
            self.defaults = defaults
            self.isolatedSuiteName = nil
        } else if launchOptions.isIsolatedConfigDir {
            let suite = "com.midisplay.isolated.\(getpid()).\(UUID().uuidString)"
            self.defaults = UserDefaults(suiteName: suite) ?? .standard
            self.isolatedSuiteName = suite
        } else {
            self.defaults = .standard
            self.isolatedSuiteName = nil
        }
        self.uiConnectedProvider = uiConnectedProvider
        self.ipcPathProvider = ipcPathProvider
        self.onStopRequested = onStopRequested
        self.onRestartRequested = onRestartRequested
    }

    func attachControlBridge(_ bridge: MacControlBridge?) {
        self.controlBridge = bridge
    }

    func cleanupIsolatedDefaultsIfNeeded() {
        if let suite = isolatedSuiteName {
            defaults.removePersistentDomain(forName: suite)
        }
    }

    /// 同步智能显示器 BLE Token 至 Rust `secrets.json`（含空 Token 删除与已删除显示器孤儿密钥清理）。
    func syncSmartMonitorSecretsToControlBridge() {
        guard let bridge = controlBridge else { return }
        var currentIds = Set<String>()
        for controller in state.controllers {
            let id = controller.id.uuidString
            currentIds.insert(id)
            let token: String? = controller.profile.bluetooth.hasPairedCredentials
                ? controller.profile.bluetooth.token
                : nil
            _ = bridge.setBleToken(monitorId: id, token: token)
        }
        for staleId in syncedBleMonitorIds.subtracting(currentIds) {
            _ = bridge.setBleToken(monitorId: staleId, token: nil)
        }
        syncedBleMonitorIds = currentIds
    }

    /// 处理 Rust `on_config_reload` 回调（磁盘热重载或 CLI `config.set`/`config.unset` 后同步内存 `AppState` 与 Phase 1 UI 镜像）。
    func applyConfigReloadPayload(_ payloadData: Data) {
        guard let root = try? JSONDecoder().decode([String: AnyCodableValue].self, from: payloadData),
              let cfg = root["config"]?.objectValue else {
            return
        }
        let isolated = launchOptions.isIsolatedConfigDir

        if let daemon = cfg["daemon"]?.objectValue {
            if let dbg = daemon["debug_logging"]?.boolValue {
                if isolated { defaults.set(dbg, forKey: Config.debugLoggingEnabledKey) }
                else if state.debugLoggingEnabled != dbg { state.debugLoggingEnabled = dbg }
            }
            if !isolated, let login = daemon["launch_at_login"]?.boolValue,
               state.launchAtLoginEnabled != login {
                state.setLaunchAtLogin(login)
            }
        }

        if let ui = cfg["ui"]?.objectValue {
            if let dock = ui["show_dock_icon"]?.boolValue {
                if isolated { defaults.set(dock, forKey: LegacyMacConfigExporter.showDockIconKey) }
                else if state.showDockIcon != dock { state.showDockIcon = dock }
            }
            if let theme = ui["theme"]?.stringValue {
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.theme", value: theme, to: defaults)
            }
            if let appearance = ui["appearance"]?.stringValue {
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.appearance", value: appearance, to: defaults)
            }
            if let depth = ui["emboss_depth"]?.intValue {
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.emboss_depth", value: depth, to: defaults)
            }
            if let hud = ui["show_hud"]?.boolValue {
                if !isolated && state.showScreenHudOverlay != hud { state.showScreenHudOverlay = hud }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.show_hud", value: hud, to: defaults)
            }
            if let osd = ui["show_monitor_volume_osd"]?.boolValue {
                if isolated { defaults.set(osd, forKey: Config.showMonitorVolumeOsdKey) }
                else if state.showMonitorVolumeOsd != osd { state.showMonitorVolumeOsd = osd }
            }
            if let nf = ui["notify_files"]?.boolValue {
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.notify_files", value: nf, to: defaults)
            }
            if let nd = ui["notify_devices"]?.boolValue {
                LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.notify_devices", value: nd, to: defaults)
            }
            if let panel = ui["panel"]?.objectValue {
                if let pic = panel["show_picture_controls"]?.boolValue {
                    if !isolated && state.showPictureControlsInPanel != pic { state.showPictureControlsInPanel = pic }
                    LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_picture_controls", value: pic, to: defaults)
                }
                if let pwr = panel["show_display_power"]?.boolValue {
                    if !isolated && state.showDisplayPowerInPanel != pwr { state.showDisplayPowerInPanel = pwr }
                    LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_display_power", value: pwr, to: defaults)
                }
                if let topo = panel["show_topology_rebuild"]?.boolValue {
                    if !isolated && state.showTopologyRebuildInPanel != topo { state.showTopologyRebuildInPanel = topo }
                    LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_topology_rebuild", value: topo, to: defaults)
                }
                if let mix = panel["show_audio_mixer"]?.boolValue {
                    if !isolated && state.showAudioMixerInPanel != mix { state.showAudioMixerInPanel = mix }
                    LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_audio_mixer", value: mix, to: defaults)
                }
            }
        }

        if let displays = cfg["displays"]?.objectValue {
            if let sync = displays["sync_input_switch"]?.boolValue {
                if isolated { defaults.set(sync, forKey: InputHotkeyStore.syncPanelKey) }
                else if state.syncInputSwitchInPanel != sync { state.syncInputSwitchInPanel = sync }
            }
            if let aliasesObj = displays["aliases"]?.objectValue {
                var aliasMap: [String: String] = [:]
                for (k, v) in aliasesObj {
                    if let s = v.stringValue, !s.isEmpty { aliasMap[k] = s }
                }
                defaults.set(aliasMap, forKey: LegacyMacConfigExporter.displayAliasesKey)
            }
            if let overridesObj = displays["port_host_overrides"]?.objectValue {
                var portMap: [String: [String: Int]] = [:]
                for (dispKey, innerVal) in overridesObj {
                    guard let innerObj = innerVal.objectValue else { continue }
                    var encoded: [String: Int] = [:]
                    for (portCode, hostVal) in innerObj {
                        switch hostVal.stringValue?.lowercased() {
                        case "mac": encoded[portCode] = 1
                        case "win": encoded[portCode] = 0
                        default: break
                        }
                    }
                    if !encoded.isEmpty { portMap[dispKey] = encoded }
                }
                defaults.set(portMap, forKey: LegacyMacConfigExporter.displayPortMapsKey)
            }
        }

        if let layout = cfg["layout"]?.objectValue,
           let warp = layout["local_seam_warp"]?.boolValue {
            if isolated { defaults.set(warp, forKey: LegacyMacConfigExporter.localSeamWarpEnabledKey) }
            else if state.localSeamWarpEnabled != warp { state.localSeamWarpEnabled = warp }
        }

        if let clip = cfg["clipboard"]?.objectValue {
            if let en = clip["enabled"]?.boolValue {
                if isolated { defaults.set(en, forKey: Config.clipboardSyncEnabledKey) }
                else if state.clipboardSync.isEnabled != en { state.clipboardSync.isEnabled = en }
            }
            if let dir = clip["default_paste_directory"]?.stringValue {
                if isolated { defaults.set(dir, forKey: Config.defaultPasteDirectoryKey) }
                else { state.clipboardSync.setDefaultPasteDirectory(path: dir) }
            }
        }

        if let audio = cfg["audio"]?.objectValue {
            if let cap = audio["capture_volume_keys"]?.boolValue {
                if isolated { defaults.set(cap, forKey: LegacyMacConfigExporter.captureVolumeKeysKey) }
                else if state.captureVolumeKeys != cap { state.captureVolumeKeys = cap }
            }
            if let aec = audio["auto_speaker_aec"]?.boolValue {
                if isolated { defaults.set(aec, forKey: Config.autoSpeakerAecKey) }
                else if state.audioMixer.autoSpeakerAec != aec { state.audioMixer.autoSpeakerAec = aec }
            }
            if let modeStr = audio["volume_routing_mode"]?.stringValue {
                let mode: AudioVolumeRoutingMode = (modeStr == "always_cursor_monitor")
                    ? .alwaysControlCursorMonitor
                    : .followActiveOutputDevice
                if isolated { defaults.set(mode.rawValue, forKey: LegacyMacConfigExporter.audioVolumeRoutingModeKey) }
                else if state.audioVolumeRoutingMode != mode { state.audioVolumeRoutingMode = mode }
            }
        }

        if let hotkeys = cfg["hotkeys"]?.objectValue,
           let capBright = hotkeys["capture_brightness_keys"]?.boolValue {
            if isolated { defaults.set(capBright, forKey: LegacyMacConfigExporter.captureBrightnessKeysKey) }
            else if state.captureBrightnessKeys != capBright { state.captureBrightnessKeys = capBright }
        }
    }

    var hostId: String {
        state.peerLink.localHostId
    }

    var engineVersion: String {
        AppBuildInfo.appVersion()
    }

    var engineCommit: String {
        AppBuildInfo.gitCommit()
    }

    // MARK: - Daemon

    func daemonStatus() -> MacDaemonStatusPayload {
        let uptime = max(0, Int64((ProcessInfo.processInfo.systemUptime - startedAtUptime).rounded()))
        let abi = md_core_abi_version()
        let abiText = String(format: "%u.%u", abi >> 16, abi & 0xFFFF)
        let paths = controlBridge?.getPaths()
        let resolvedConfigPath = paths?.configFile ?? launchOptions.effectiveConfigFileURL().path
        let resolvedIpcPath = paths?.controlEndpoint ?? ipcPathProvider()
        return MacDaemonStatusPayload(
            pid: getpid(),
            version: engineVersion,
            commit: engineCommit,
            uptimeSeconds: uptime,
            mode: launchOptions.isDaemon ? "headless" : "engine_and_gui",
            uiConnected: uiConnectedProvider(),
            configPath: resolvedConfigPath,
            ipcPath: resolvedIpcPath,
            memoryRssBytes: Self.currentResidentMemoryBytes(),
            rustCoreAbi: abiText
        )
    }

    func requestDaemonStop(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        AppLogger.shared.info(
            "RPC daemon.stop (graceful=\(graceful), restoreDisplays=\(restoreDisplays))",
            category: .app
        )
        if let onStopRequested {
            DispatchQueue.main.async {
                onStopRequested(graceful, restoreDisplays)
            }
            return .success(.object(["stopping": .bool(true)]))
        }
        return .failure(.internalError("Daemon stop handler is not configured"))
    }

    func requestDaemonRestart(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        AppLogger.shared.info(
            "RPC daemon.restart (graceful=\(graceful), restoreDisplays=\(restoreDisplays))",
            category: .app
        )
        if let onRestartRequested {
            DispatchQueue.main.async {
                onRestartRequested(graceful, restoreDisplays)
            }
            return .success(.object(["restarting": .bool(true)]))
        }
        return .failure(.unsupportedPlatform("In-place restart handler not configured in Phase 1"))
    }

    func daemonPermissions(refresh: Bool) -> MacPermissionsPayload {
        if refresh {
            state.refreshSystemPermissions(reprobeLocalNetwork: true)
            state.refreshLaunchAtLoginStatus()
            state.refreshVolumeKeyCapture()
        }
        let snap = state.permissionSnapshot
        let bleLabel: String
        switch snap.bluetooth {
        case .allowed: bleLabel = "allowed"
        case .denied: bleLabel = "denied"
        case .notDetermined: bleLabel = "not_determined"
        case .restricted: bleLabel = "restricted"
        }
        let netLabel: String
        switch snap.localNetwork {
        case .granted: netLabel = "granted"
        case .blocked: netLabel = "blocked"
        case .checking: netLabel = "checking"
        }
        return MacPermissionsPayload(
            accessibility: snap.accessibility,
            mediaKeyTapActive: state.volumeTapActive,
            bluetooth: bleLabel,
            localNetwork: netLabel,
            launchAtLogin: state.launchAtLoginEnabled,
            launchAtLoginRequiresApproval: state.launchAtLoginStatus.requiresApproval
        )
    }

    func openPermissionSettings(kind: String) -> Result<AnyCodableValue, MacControlRpcError> {
        switch kind.lowercased() {
        case "accessibility":
            state.openAccessibilitySettings()
        case "bluetooth":
            state.openBluetoothSettings()
        case "network":
            state.openLocalNetworkSettings()
        case "login_approval":
            state.openLoginItemsSettings()
        case "input_service":
            return .failure(.unsupportedPlatform("input_service is Windows-only"))
        default:
            return .failure(.invalidParams("Unknown permission settings kind: \(kind)"))
        }
        return .success(.object(["opened": .string(kind.lowercased())]))
    }

    // MARK: - Config（脱敏只读 + Phase 1 短期 UI 键镜像）

    func configGet(key: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge {
            guard let data = bridge.configGetJson(key: key),
                  let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) else {
                if let key, !key.isEmpty {
                    return .failure(.notFound("Config key '\(key)' not found"))
                }
                return .failure(.internalError("Failed to read config from md_control"))
            }
            if let key, !key.isEmpty {
                return .success(.object(["key": .string(key), "value": decoded]))
            }
            return .success(decoded)
        }
        let export = exportRedactedLegacySnapshot()
        guard let root = try? AnyCodableValue.fromEncodable(export.config) else {
            return .failure(.internalError("Failed to serialize config snapshot"))
        }
        guard let key, !key.isEmpty else {
            return .success(root)
        }
        let segments = key.split(separator: ".").map(String.init)
        var cursor: AnyCodableValue = root
        for segment in segments {
            guard case .object(let dict) = cursor, let next = dict[segment] else {
                return .failure(.notFound("Config key '\(key)' not found"))
            }
            cursor = next
        }
        return .success(.object([
            "key": .string(key),
            "value": cursor,
        ]))
    }

    func configSet(
        entries: [String: AnyCodableValue],
        dryRun: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge,
           let entriesData = try? JSONEncoder().encode(AnyCodableValue.object(entries)) {
            let outcome = bridge.configSetJson(entriesJson: entriesData, dryRun: dryRun)
            if outcome.status != Int32(MD_OK.rawValue) {
                let msg = outcome.data.flatMap { String(data: $0, encoding: .utf8) } ?? "Invalid config update"
                return .failure(.invalidConfig(msg))
            }
            if !dryRun {
                for (key, value) in entries.sorted(by: { $0.key < $1.key }) {
                    applyConfigEntry(key: key, value: value)
                }
            }
            if let data = outcome.data,
               let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
                return .success(decoded)
            }
            return .success(.object([
                "dry_run": .bool(dryRun),
                "updated": .array(entries.keys.sorted().map { .string($0) }),
            ]))
        }
        // 先校验所有键值类型，确保原子拒绝非法输入
        for (key, value) in entries {
            if let validationError = validateConfigEntry(key: key, value: value) {
                return .failure(validationError)
            }
        }
        if dryRun {
            return .success(.object([
                "dry_run": .bool(true),
                "validated_keys": .array(entries.keys.sorted().map { .string($0) }),
            ]))
        }
        var appliedKeys: [String] = []
        for (key, value) in entries.sorted(by: { $0.key < $1.key }) {
            applyConfigEntry(key: key, value: value)
            appliedKeys.append(key)
        }
        return .success(.object([
            "updated": .array(appliedKeys.map { .string($0) }),
        ]))
    }

    func configUnset(keys: [String]) -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge,
           let keysData = try? JSONEncoder().encode(keys) {
            let outcome = bridge.configUnsetJson(keysJson: keysData)
            if outcome.status != Int32(MD_OK.rawValue) {
                let msg = outcome.data.flatMap { String(data: $0, encoding: .utf8) } ?? "Invalid config unset"
                return .failure(.invalidParams(msg))
            }
            if let data = outcome.data,
               let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
                return .success(decoded)
            }
            return .success(.object(["unset": .array(keys.map { .string($0) })]))
        }
        let isolated = launchOptions.isIsolatedConfigDir
        var unsetKeys: [String] = []
        for key in keys {
            switch key {
            case "daemon.debug_logging":
                if isolated { defaults.set(false, forKey: Config.debugLoggingEnabledKey) } else { state.debugLoggingEnabled = false }
            case "ui.show_dock_icon":
                if isolated { defaults.set(false, forKey: LegacyMacConfigExporter.showDockIconKey) } else { state.showDockIcon = false }
            case "ui.show_hud":
                if !isolated { state.showScreenHudOverlay = true }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.show_monitor_volume_osd":
                if isolated { defaults.set(false, forKey: Config.showMonitorVolumeOsdKey) } else { state.showMonitorVolumeOsd = false }
            case "ui.notify_files":
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.notify_devices":
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.theme":
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: "glass", to: defaults)
            case "ui.appearance":
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: "light", to: defaults)
            case "ui.emboss_depth":
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: 50, to: defaults)
            case "ui.panel.show_picture_controls":
                if !isolated { state.showPictureControlsInPanel = true }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.panel.show_display_power":
                if !isolated { state.showDisplayPowerInPanel = true }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.panel.show_topology_rebuild":
                if !isolated { state.showTopologyRebuildInPanel = true }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "ui.panel.show_audio_mixer":
                if !isolated { state.showAudioMixerInPanel = true }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: true, to: defaults)
            case "displays.sync_input_switch":
                if isolated { defaults.set(false, forKey: InputHotkeyStore.syncPanelKey) } else { state.syncInputSwitchInPanel = false }
            case "layout.local_seam_warp":
                if isolated { defaults.set(true, forKey: LegacyMacConfigExporter.localSeamWarpEnabledKey) } else { state.localSeamWarpEnabled = true }
            case "clipboard.enabled":
                if isolated { defaults.set(true, forKey: Config.clipboardSyncEnabledKey) } else { state.clipboardSync.isEnabled = true }
            case "clipboard.default_paste_directory":
                if isolated { defaults.removeObject(forKey: Config.defaultPasteDirectoryKey) } else { state.clipboardSync.setDefaultPasteDirectory(path: "") }
            case "audio.capture_volume_keys":
                if isolated { defaults.set(true, forKey: LegacyMacConfigExporter.captureVolumeKeysKey) } else { state.captureVolumeKeys = true }
            case "audio.auto_speaker_aec":
                if isolated { defaults.set(true, forKey: Config.autoSpeakerAecKey) } else { state.audioMixer.autoSpeakerAec = true }
            case "hotkeys.capture_brightness_keys":
                if isolated { defaults.set(true, forKey: LegacyMacConfigExporter.captureBrightnessKeysKey) } else { state.captureBrightnessKeys = true }
            default:
                return .failure(.invalidParams("Unsupported or non-resettable config key: \(key)"))
            }
            unsetKeys.append(key)
        }
        return .success(.object(["unset": .array(unsetKeys.map { .string($0) })]))
    }

    func configValidate(tomlText: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let tomlText {
            if let reportData = MacControlBridge.configValidateToml(tomlText),
               let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: reportData) {
                return .success(decoded)
            }
            return .success(.object([
                "valid": .bool(false),
                "errors": .array([.string("TOML validation failed")]),
            ]))
        }
        return .success(.object([
            "valid": .bool(true),
            "errors": .array([]),
        ]))
    }

    func configReload() -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge {
            let outcome = bridge.configReload()
            guard outcome.status == Int32(MD_OK.rawValue) else {
                let msg = outcome.data.flatMap { String(data: $0, encoding: .utf8) } ?? "Config reload failed"
                return .failure(.invalidConfig(msg))
            }
            if let data = outcome.data,
               let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
                return .success(decoded)
            }
        }
        state.refreshSystemDisplays()
        state.refreshLaunchAtLoginStatus()
        return .success(.object(["reloaded": .bool(true)]))
    }

    func configExport(format: String) -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge,
           let data = bridge.configGetJson(key: nil),
           let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
            return .success(.object([
                "format": .string(format),
                "redacted": .bool(true),
                "config": decoded,
            ]))
        }
        let export = exportRedactedLegacySnapshot()
        guard let configVal = try? AnyCodableValue.fromEncodable(export.config) else {
            return .failure(.internalError("Failed to serialize config export"))
        }
        return .success(.object([
            "format": .string(format),
            "redacted": .bool(true),
            "config": configVal,
        ]))
    }

    func configMigrate(checkOnly: Bool, force: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        if let bridge = controlBridge {
            let payloadData: Data
            if launchOptions.isIsolatedConfigDir {
                payloadData = Data("{\"defaults\":{}}".utf8)
            } else {
                let baseDir = launchOptions.effectiveDataDirectoryURL()
                let peerURL = baseDir.appendingPathComponent("peer_identity.json", isDirectory: false)
                let wsURL = baseDir.appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false)
                do {
                    payloadData = try LegacyMacConfigExporter.exportRustMigrationPayloadJSONData(
                        defaults: defaults,
                        peerIdentityURL: peerURL,
                        displayWorkspaceURL: wsURL,
                        launchAtLoginProvider: { [weak self] in self?.state.launchAtLoginEnabled ?? false },
                        includeSecrets: !checkOnly
                    )
                } catch {
                    return .failure(.internalError("Failed to export macOS legacy snapshot: \(error.localizedDescription)"))
                }
            }
            let outcome = bridge.migrateLegacyJson(
                source: "macos_defaults",
                legacyJson: payloadData,
                checkOnly: checkOnly,
                force: force
            )
            if outcome.status != Int32(MD_OK.rawValue) {
                let msg = outcome.data.flatMap { String(data: $0, encoding: .utf8) } ?? "Legacy migration failed"
                return .failure(.invalidConfig(msg))
            }
            if let data = outcome.data,
               let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
                return .success(decoded)
            }
        }
        let export = exportRedactedLegacySnapshot()
        return .success(.object([
            "source": .string(export.source),
            "has_legacy_data": .bool(export.hasLegacyData),
            "check_only": .bool(checkOnly),
            "force": .bool(force),
            "legacy_preserved": .bool(true),
            "smart_monitor_count": .int(Int64(export.config.displays.smartMonitors.count)),
            "external_display_count": .int(Int64(export.config.displays.external.count)),
            "alias_count": .int(Int64(export.config.displays.aliases.count)),
            "port_override_count": .int(Int64(export.config.displays.portHostOverrides.count)),
        ]))
    }

    // MARK: - Displays

    func listDisplays() -> [MacCanonicalDisplaySummary] {
        let aliases = defaults.dictionary(forKey: LegacyMacConfigExporter.displayAliasesKey) as? [String: String] ?? [:]
        let portMaps = defaults.dictionary(forKey: LegacyMacConfigExporter.displayPortMapsKey) as? [String: [String: Int]] ?? [:]

        let physical = state.systemDisplays.filter(\.isPhysical).sorted { a, b in
            if a.isBuiltin != b.isBuiltin { return !a.isBuiltin }
            if a.bounds.minX != b.bounds.minX { return a.bounds.minX < b.bounds.minX }
            return a.id < b.id
        }

        var rows: [MacCanonicalDisplaySummary] = []
        for disp in physical {
            let stableId = MacStableIds.displayId(
                displayUUID: disp.displayUUID,
                stableSettingsKey: disp.stableSettingsKey
            )
            let legacyToken = disp.displayUUID ?? disp.stableSettingsKey
            let smart = state.resolvedMonitor(for: disp.id)
            let ext = state.externalController(forDisplayId: disp.id)
            let off = state.displayManager.isTrackedDisabled(disp.id) || !disp.isActive
            let savedPortMap = portMaps[legacyToken] ?? portMaps[stableId] ?? [:]

            let alias = aliases[legacyToken] ?? aliases[stableId]
            let customName = alias
                ?? smart?.profile.customName
                ?? (ext.flatMap { $0.settings.customName.isEmpty ? nil : $0.settings.customName })
            let name = customName ?? ext?.displayName ?? state.resolvedDisplayName(for: disp)

            var channel = "unavailable"
            var brightness: Int?
            var contrast: Int?
            var activeInput: Int?
            var supportsInput = false
            var ports: [MacCanonicalDisplayPort] = []

            if disp.isBuiltin {
                channel = "builtin"
                if !off, let val = state.builtinBrightnessByDisplayId[disp.id] {
                    brightness = min(100, max(0, val))
                }
            } else if let smart {
                channel = "smart"
                if smart.online {
                    brightness = min(100, max(0, Int(smart.backlight.rounded())))
                }
                activeInput = smart.currentSource
                supportsInput = smart.online
                for item in smart.availableSourceItems where item.id > 0 {
                    let overridden = savedPortMap[String(item.id)]
                    let hostLabel: String
                    if let overridden {
                        hostLabel = overridden == 1 ? "mac" : (overridden == 0 ? "win" : "auto")
                    } else if let ph = smart.portHosts[item.id] {
                        hostLabel = ph == .win ? "win" : (ph == .mac ? "mac" : "auto")
                    } else if smart.effectiveLocalPort == item.id {
                        hostLabel = "mac"
                    } else {
                        hostLabel = "auto"
                    }
                    ports.append(MacCanonicalDisplayPort(
                        code: item.id,
                        opcode: 0,
                        label: item.name,
                        host: hostLabel
                    ))
                }
            } else if let ext {
                switch ext.controlTier {
                case .builtinDisplayServices: channel = "native"
                case .hardwareDdc: channel = ext.capabilities.isBrightnessReadable ? "ddc" : "ddc_blind"
                case .softwareGamma: channel = "gamma"
                case .alphaOverlay: channel = "alpha"
                case .smartMonitor: channel = "smart"
                }
                if ext.hasProbedOnce && !off {
                    brightness = min(100, max(0, Int(ext.brightness.rounded())))
                }
                if ext.supportsContrast {
                    contrast = min(100, max(0, Int(ext.contrast.rounded())))
                }
                if ext.controlTier == .hardwareDdc && ext.capabilities.supportsInputSwitch {
                    activeInput = ext.currentInputSpec.map { Int($0.value) }
                    supportsInput = disp.isActive || state.peerLink.peerMatch(forDisplayKey: ext.displayKey) != nil
                    ports = ext.inputOptions.map { opt in
                        let packedCode = Int((UInt32(opt.spec.vcpOpcode) << 16) | UInt32(opt.spec.value))
                        let overridden = savedPortMap[String(packedCode)] ?? savedPortMap[String(opt.code)]
                        let hostLabel: String
                        if let overridden {
                            hostLabel = overridden == 1 ? "mac" : (overridden == 0 ? "win" : "auto")
                        } else if opt.isAnchoredLocal {
                            hostLabel = "mac"
                        } else {
                            hostLabel = "auto"
                        }
                        return MacCanonicalDisplayPort(
                            code: Int(opt.code),
                            opcode: Int(opt.spec.vcpOpcode),
                            label: opt.label,
                            host: hostLabel
                        )
                    }
                }
            }

            let mode = CGDisplayCopyDisplayMode(disp.id)
            let isLivePhysical = disp.isPhysical && disp.isActive && disp.isOnline && !off
            let canRotate = isLivePhysical && !disp.isBuiltin && state.displayManager.canRotateDisplay(disp.id)

            rows.append(MacCanonicalDisplaySummary(
                id: stableId,
                smartId: smart.map { MacStableIds.smartMonitorId($0.id) },
                legacyToken: legacyToken,
                name: name,
                alias: alias,
                isBuiltin: disp.isBuiltin,
                isPhysical: disp.isPhysical,
                isSmart: disp.isSmartMonitor || smart != nil,
                isOnline: smart?.online ?? disp.isOnline,
                isActive: disp.isActive,
                isMain: disp.isMain,
                isOff: off,
                canTurnOff: state.canDisableSystemDisplay(disp.id),
                width: mode?.pixelWidth ?? disp.width,
                height: mode?.pixelHeight ?? disp.height,
                refreshRateHz: disp.refreshRateHz ?? 0,
                rotationDegrees: disp.normalizedRotation,
                canRotate: canRotate,
                channel: channel,
                brightness: brightness,
                contrast: contrast,
                activeInputCode: activeInput,
                supportsInputSwitch: supportsInput,
                ports: ports
            ))
        }

        // 追加未接视频线的离线智能显示器配置
        for offline in state.offlineControllers {
            let smartId = MacStableIds.smartMonitorId(offline.id)
            rows.append(MacCanonicalDisplaySummary(
                id: smartId,
                smartId: smartId,
                legacyToken: "profile-\(offline.id.uuidString)",
                name: state.resolvedMonitorName(for: offline),
                alias: offline.profile.customName,
                isBuiltin: false,
                isPhysical: false,
                isSmart: true,
                isOnline: offline.online,
                isActive: false,
                isMain: false,
                isOff: true,
                canTurnOff: false,
                width: 0,
                height: 0,
                refreshRateHz: 0,
                rotationDegrees: 0,
                canRotate: false,
                channel: "smart_offline",
                brightness: offline.online ? min(100, max(0, Int(offline.backlight.rounded()))) : nil,
                contrast: nil,
                activeInputCode: offline.currentSource,
                supportsInputSwitch: offline.online,
                ports: offline.availableSourceItems.filter { $0.id > 0 }.map {
                    MacCanonicalDisplayPort(code: $0.id, opcode: 0, label: $0.name, host: "auto")
                }
            ))
        }

        return rows
    }

    func cursorDisplayId() -> String? {
        guard let cgId = state.displayIdUnderMouse(),
              let disp = state.systemDisplays.first(where: { $0.id == cgId && $0.isActive }) else {
            return nil
        }
        return MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
    }

    func selectedDisplayId() -> String? {
        if let selection = state.activePanelSelection {
            switch selection {
            case .smart(let uuid):
                if let controller = state.controllers.first(where: { $0.id == uuid }),
                   let linkedUUID = controller.profile.linkedDisplayUUID,
                   let disp = state.systemDisplays.first(where: { $0.displayUUID?.caseInsensitiveCompare(linkedUUID) == .orderedSame }) {
                    return MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
                }
                return MacStableIds.smartMonitorId(uuid)
            case .external(let cgId), .builtin(let cgId):
                if let disp = state.systemDisplays.first(where: { $0.id == cgId }) {
                    return MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
                }
            }
        }
        if let selected = state.selectedMonitorId {
            return MacStableIds.smartMonitorId(selected)
        }
        return nil
    }

    func refreshDisplays(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.refreshSystemDisplays()
        state.refreshBuiltinDisplayBrightness()
        if let targetId {
            if let disp = findSystemDisplay(byStableId: targetId) {
                state.resolvedMonitor(for: disp.id)?.refresh()
                state.externalController(forDisplayId: disp.id)?.refresh()
            } else if let smart = findSmartController(byStableId: targetId) {
                smart.refresh()
            } else {
                return .failure(.notFound("Display '\(targetId)' not found"))
            }
        } else {
            state.controllers.forEach { $0.refresh() }
            state.externalControllers.forEach { $0.refresh() }
        }
        return .success(.object(["refreshed": .bool(true)]))
    }

    func selectDisplay(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        if let smart = findSmartController(byStableId: targetId) {
            state.selectPanelMonitor(.smart(smart.id))
            return .success(.object(["selected_id": .string(targetId)]))
        }
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        if let smart = state.resolvedMonitor(for: disp.id) {
            state.selectPanelMonitor(.smart(smart.id))
        } else if let ext = state.externalController(forDisplayId: disp.id) {
            state.selectPanelMonitor(.external(ext.displayId))
        } else if disp.isBuiltin {
            state.selectPanelMonitor(.builtin(disp.id))
        } else {
            return .failure(.notFound("Display '\(targetId)' cannot be selected"))
        }
        return .success(.object(["selected_id": .string(targetId)]))
    }

    func setDisplayBrightness(targetId: String, value: Int) -> Result<Int, MacControlRpcError> {
        let clamped = min(100, max(0, value))
        if let disp = findSystemDisplay(byStableId: targetId) {
            if disp.isBuiltin {
                state.setBuiltinDisplayBrightness(clamped, for: disp.id)
                return .success(clamped)
            }
            if let smart = state.resolvedMonitor(for: disp.id), smart.online {
                smart.setBacklight(clamped)
                state.schedulePeerTopologyBrightnessSync()
                return .success(clamped)
            }
            if let ext = state.externalController(forDisplayId: disp.id) {
                ext.setBrightness(clamped)
                state.schedulePeerTopologyBrightnessSync()
                return .success(clamped)
            }
            return .failure(.hardwareFailed("Display '\(targetId)' has no writable brightness channel"))
        }
        if let smart = findSmartController(byStableId: targetId) {
            guard smart.online else {
                return .failure(.hardwareFailed("Smart monitor '\(targetId)' is offline"))
            }
            smart.setBacklight(clamped)
            return .success(clamped)
        }
        return .failure(.notFound("Display '\(targetId)' not found"))
    }

    func setDisplayPower(targetId: String, on: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Physical display '\(targetId)' not found"))
        }
        if !on && !state.canDisableSystemDisplay(disp.id) {
            return .failure(.conflict("Cannot turn off the last active physical display"))
        }
        state.setSystemDisplayEnabled(disp.id, enabled: on)
        if let err = state.displayPowerError {
            return .failure(.hardwareFailed(err))
        }
        return .success(.object([
            "display_id": .string(targetId),
            "on": .bool(on),
        ]))
    }

    func wakeAllDisplays() -> Result<AnyCodableValue, MacControlRpcError> {
        state.enableAllSystemDisplays()
        return .success(.object(["woke_all": .bool(true)]))
    }

    func setDisplayInput(targetId: String, input: String, sync: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let normalizedInput = input.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        let namedSource: InputSource? = {
            switch normalizedInput {
            case "dp", "29": return .dp
            case "hdmi1", "hdmi-1", "hdmi_1", "23": return .hdmi1
            case "hdmi2", "hdmi-2", "hdmi_2", "24": return .hdmi2
            case "usbc", "usb-c", "usb_c", "30": return .usbc
            default: return nil
            }
        }()

        if let smart = findSmartController(byStableId: targetId) {
            guard smart.online else {
                return .failure(.hardwareFailed("Smart monitor '\(targetId)' is offline"))
            }
            guard let source = namedSource else {
                return .failure(.invalidParams("Unknown smart monitor input: '\(input)'"))
            }
            if sync {
                let prev = state.syncInputSwitchInPanel
                state.syncInputSwitchInPanel = true
                state.setInputFromPanel(source, for: smart)
                state.syncInputSwitchInPanel = prev
            } else {
                state.setInputFromPanel(source, for: smart)
            }
            return .success(.object(["input": .string(source.rawValue), "code": .int(Int64(source.sourceId))]))
        }

        guard let disp = findSystemDisplay(byStableId: targetId),
              let ext = state.externalController(forDisplayId: disp.id) else {
            return .failure(.notFound("Display '\(targetId)' does not support input switching"))
        }

        let matchedSpec: DdcInputPortSpec? = {
            if let spec = DdcInputPortSpec.parse(input) {
                return spec
            }
            if let rawCode = UInt16(normalizedInput) {
                return ext.inputOptions.first(where: { $0.code == rawCode })?.spec
                    ?? DdcInputPortSpec(vcpOpcode: DdcVcpCode.inputSource, value: rawCode)
            }
            return ext.inputOptions.first(where: {
                $0.label.replacingOccurrences(of: " ", with: "").lowercased() == normalizedInput
            })?.spec
        }()

        guard let spec = matchedSpec else {
            return .failure(.invalidParams("Could not parse DDC input '\(input)'"))
        }
        if sync && state.canSyncSwitchAllDisplays {
            state.syncSwitchAllDisplays(initiatedBy: ext, to: spec)
        } else {
            state.switchExternalDisplayInput(ext, to: spec)
        }
        return .success(.object([
            "input": .string(spec.displayCodeString),
            "opcode": .int(Int64(spec.vcpOpcode)),
            "code": .int(Int64(spec.value)),
        ]))
    }

    func setDisplayPicture(targetId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart monitor '\(targetId)' not found"))
        }
        guard smart.online else {
            return .failure(.hardwareFailed("Smart monitor '\(targetId)' is offline"))
        }
        guard let pictureMode = PictureMode(rawValue: mode.lowercased()) else {
            return .failure(.invalidParams("Invalid picture mode: \(mode)"))
        }
        smart.setPictureMode(pictureMode)
        return .success(.object(["mode": .string(pictureMode.rawValue)]))
    }

    func setDisplayDimming(targetId: String, level: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart monitor '\(targetId)' not found"))
        }
        guard smart.online else {
            return .failure(.hardwareFailed("Smart monitor '\(targetId)' is offline"))
        }
        let dimming: LocalDimmingLevel
        switch level.lowercased() {
        case "off": dimming = .off
        case "low": dimming = .low
        case "medium": dimming = .medium
        case "high": dimming = .high
        default: return .failure(.invalidParams("Invalid dimming level: \(level)"))
        }
        smart.setLocalDimming(dimming)
        return .success(.object(["level": .string(level.lowercased())]))
    }

    func setDisplayContrast(targetId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId),
              let ext = state.externalController(forDisplayId: disp.id) else {
            return .failure(.notFound("External display '\(targetId)' not found"))
        }
        guard ext.supportsContrast else {
            return .failure(.hardwareFailed("Display '\(targetId)' does not support DDC contrast"))
        }
        let clamped = min(100, max(0, value))
        ext.setContrast(clamped)
        return .success(.object(["contrast": .int(Int64(clamped))]))
    }

    func setDisplayRotation(targetId: String, degrees: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        let ok = state.setDisplayRotationFromInspector(displayId: disp.id, degrees: degrees)
        guard ok else {
            return .failure(.hardwareFailed("Display '\(targetId)' cannot rotate to \(degrees)°"))
        }
        return .success(.object(["degrees": .int(Int64(degrees))]))
    }

    func setDisplayMode(
        targetId: String,
        modeId: UInt32?,
        width: Int?,
        height: Int?,
        hidpi: Bool?
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        let packed: UInt32
        if let modeId {
            packed = modeId
        } else if let width, let height, width > 0, height > 0 {
            packed = DisplayModeOptionSnapshot.packId(width: width, height: height, hidpi: hidpi ?? true)
        } else {
            return .failure(.invalidParams("Invalid mode dimensions"))
        }
        let ok = state.setDisplayModeFromInspector(displayId: disp.id, packedModeId: packed)
        guard ok else {
            return .failure(.hardwareFailed("Failed to apply display mode to '\(targetId)'"))
        }
        return .success(.object(["mode_id": .int(Int64(packed))]))
    }

    func setDisplayRefreshRate(targetId: String, hz: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        let ok = state.setDisplayRefreshRateFromInspector(displayId: disp.id, hz: hz)
        guard ok else {
            return .failure(.hardwareFailed("Failed to apply refresh rate \(hz) Hz to '\(targetId)'"))
        }
        return .success(.object(["hz": .int(Int64(hz))]))
    }

    func identifyDisplay(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let targetId {
            guard let disp = findSystemDisplay(byStableId: targetId) else {
                return .failure(.notFound("Display '\(targetId)' not found"))
            }
            state.identifySystemDisplay(disp.id)
            return .success(.object(["identified": .string(targetId)]))
        }
        let titles: [CGDirectDisplayID: String] = Dictionary(
            uniqueKeysWithValues: state.systemDisplays
                .filter { $0.isPhysical && $0.isActive }
                .enumerated()
                .map { idx, disp in (disp.id, "\(idx + 1) · \(state.resolvedDisplayName(for: disp))") }
        )
        state.showDisplayIdentifiers(titles)
        return .success(.object(["identified_count": .int(Int64(titles.count))]))
    }

    func renameDisplay(targetId: String, name: String) -> Result<AnyCodableValue, MacControlRpcError> {
        if let smart = findSmartController(byStableId: targetId) {
            var profile = smart.profile
            profile.name = name
            state.updateMonitor(profile)
            return .success(.object(["display_id": .string(targetId), "name": .string(name)]))
        }
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        let token = disp.displayUUID ?? disp.stableSettingsKey
        if let ext = state.externalController(forDisplayId: disp.id) {
            ext.setCustomName(name)
        }
        LegacyUiDefaultsMirror.mirrorDisplayAlias(displayToken: token, alias: name, to: defaults)
        return .success(.object(["display_id": .string(targetId), "name": .string(name)]))
    }

    func setDisplayPortHost(targetId: String, port: String, host: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        let token = disp.displayUUID ?? disp.stableSettingsKey
        LegacyUiDefaultsMirror.mirrorPortHostOverride(
            displayToken: token,
            portCode: port,
            host: host,
            to: defaults
        )
        return .success(.object([
            "display_id": .string(targetId),
            "port": .string(port),
            "host": .string(host),
        ]))
    }

    func setDisplayBackend(targetId: String, backend: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId),
              let ext = state.externalController(forDisplayId: disp.id) else {
            return .failure(.notFound("External display '\(targetId)' not found"))
        }
        switch backend {
        case "auto":
            ext.setForceAlphaOverlay(false)
            ext.setForceSoftwareGamma(false)
            ext.startProbe(force: true)
        case "gamma":
            ext.setForceSoftwareGamma(true)
            ext.setForceAlphaOverlay(false)
        case "alpha":
            ext.setForceAlphaOverlay(true)
        default:
            return .failure(.invalidParams("Unknown backend: \(backend)"))
        }
        return .success(.object(["display_id": .string(targetId), "backend": .string(backend)]))
    }

    func setDisplayInches(targetId: String, inches: Double?) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId) else {
            return .failure(.notFound("Display '\(targetId)' not found"))
        }
        state.setManualDiagonalInches(inches, forDisplayKey: disp.stableSettingsKey)
        return .success(.object([
            "display_id": .string(targetId),
            "inches": inches.map { .double($0) } ?? .null,
        ]))
    }

    func probeDisplayDdc(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId),
              let ext = state.externalController(forDisplayId: disp.id) else {
            return .failure(.notFound("External display '\(targetId)' not found"))
        }
        ext.startProbe(force: true)
        return .success(.object(["probing": .bool(true), "display_id": .string(targetId)]))
    }

    func swapDisplayBindings(targetAId: String, targetBId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard state.canSwapMonitorDisplayBindings else {
            return .failure(.conflict("Swap display bindings requires at least 2 mapped smart monitors"))
        }
        state.swapMonitorDisplayBindings()
        return .success(.object([
            "swapped": .bool(true),
            "target_a": .string(targetAId),
            "target_b": .string(targetBId),
        ]))
    }

    func rebuildDisplayTopology(targetId: String?, proxyViaPeer: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard !state.isTopologyRebuildBusy else {
            return .failure(.conflict("Topology rebuild is already in progress"))
        }
        guard state.showTopologyRebuildControl else {
            return .failure(.conflict("Topology rebuild requires multiple monitors or an active external smart display"))
        }
        state.rebuildDisplayTopology()
        var out: [String: AnyCodableValue] = [
            "started": .bool(true),
            "proxy_via_peer": .bool(proxyViaPeer),
        ]
        if let targetId {
            out["target"] = .string(targetId)
        }
        return .success(.object(out))
    }

    // MARK: - 内部查找与校验辅助

    private func exportRedactedLegacySnapshot() -> LegacyMacConfigExport {
        let baseDir = launchOptions.effectiveDataDirectoryURL()
        let peerURL = baseDir.appendingPathComponent("peer_identity.json", isDirectory: false)
        let wsURL = baseDir.appendingPathComponent(DisplayWorkspaceStore.defaultFilename, isDirectory: false)
        return LegacyMacConfigExporter.exportSnapshot(
            defaults: defaults,
            peerIdentityURL: peerURL,
            displayWorkspaceURL: wsURL,
            launchAtLoginProvider: { [weak self] in self?.state.launchAtLoginEnabled ?? false },
            includeSecrets: false
        )
    }

    func findSystemDisplay(byStableId stableId: String) -> SystemDisplayInfo? {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(stableId)
        return state.systemDisplays.first { disp in
            let id = MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
            if id.caseInsensitiveCompare(stableId) == .orderedSame { return true }
            if disp.stableSettingsKey.caseInsensitiveCompare(stripped) == .orderedSame { return true }
            if let uuid = disp.displayUUID, uuid.caseInsensitiveCompare(stripped) == .orderedSame { return true }
            if let smart = state.resolvedMonitor(for: disp.id),
               MacStableIds.smartMonitorId(smart.id).caseInsensitiveCompare(stableId) == .orderedSame {
                return true
            }
            return false
        }
    }

    func findSmartController(byStableId stableId: String) -> MonitorController? {
        if let disp = findSystemDisplay(byStableId: stableId),
           let smart = state.resolvedMonitor(for: disp.id) {
            return smart
        }
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(stableId)
        return state.controllers.first {
            MacStableIds.smartMonitorId($0.id).caseInsensitiveCompare(stableId) == .orderedSame
                || $0.id.uuidString.caseInsensitiveCompare(stripped) == .orderedSame
        }
    }

    private func validateConfigEntry(key: String, value: AnyCodableValue) -> MacControlRpcError? {
        switch key {
        case "daemon.launch_at_login", "daemon.debug_logging",
             "ui.show_dock_icon", "ui.show_hud", "ui.show_monitor_volume_osd",
             "ui.notify_files", "ui.notify_devices",
             "ui.panel.show_picture_controls", "ui.panel.show_display_power",
             "ui.panel.show_topology_rebuild", "ui.panel.show_audio_mixer",
             "displays.sync_input_switch", "layout.local_seam_warp",
             "clipboard.enabled", "audio.capture_volume_keys", "audio.auto_speaker_aec",
             "hotkeys.capture_brightness_keys":
            guard value.boolValue != nil else {
                return .invalidConfig("Key '\(key)' requires a boolean value")
            }
        case "ui.theme":
            guard let s = value.stringValue, s == "glass" || s == "soft" else {
                return .invalidConfig("Key 'ui.theme' must be 'glass' or 'soft'")
            }
        case "ui.appearance":
            guard let s = value.stringValue, ["system", "light", "dark"].contains(s) else {
                return .invalidConfig("Key 'ui.appearance' must be 'system', 'light', or 'dark'")
            }
        case "ui.emboss_depth":
            guard let n = value.intValue, (0...100).contains(n) else {
                return .invalidConfig("Key 'ui.emboss_depth' must be an integer in 0..100")
            }
        case "clipboard.default_paste_directory":
            guard value.stringValue != nil else {
                return .invalidConfig("Key 'clipboard.default_paste_directory' requires a string path")
            }
        case "audio.volume_routing_mode":
            guard let s = value.stringValue,
                  ["follow_active_output", "always_cursor_monitor"].contains(s) else {
                return .invalidConfig("Key 'audio.volume_routing_mode' must be 'follow_active_output' or 'always_cursor_monitor'")
            }
        default:
            return .invalidConfig("Unknown or read-only config key: '\(key)'")
        }
        return nil
    }

    private func applyConfigEntry(key: String, value: AnyCodableValue) {
        let isolated = launchOptions.isIsolatedConfigDir
        switch key {
        case "daemon.launch_at_login":
            if !isolated, let b = value.boolValue { state.setLaunchAtLogin(b) }
        case "daemon.debug_logging":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: Config.debugLoggingEnabledKey) } else { state.debugLoggingEnabled = b }
            }
        case "ui.show_dock_icon":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: LegacyMacConfigExporter.showDockIconKey) } else { state.showDockIcon = b }
            }
        case "ui.theme", "ui.appearance", "ui.emboss_depth", "ui.notify_files", "ui.notify_devices":
            LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: value.foundationValue, to: defaults)
        case "ui.show_hud":
            if let b = value.boolValue {
                if !isolated { state.showScreenHudOverlay = b }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: b, to: defaults)
            }
        case "ui.show_monitor_volume_osd":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: Config.showMonitorVolumeOsdKey) } else { state.showMonitorVolumeOsd = b }
            }
        case "ui.panel.show_picture_controls":
            if let b = value.boolValue {
                if !isolated { state.showPictureControlsInPanel = b }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: b, to: defaults)
            }
        case "ui.panel.show_display_power":
            if let b = value.boolValue {
                if !isolated { state.showDisplayPowerInPanel = b }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: b, to: defaults)
            }
        case "ui.panel.show_topology_rebuild":
            if let b = value.boolValue {
                if !isolated { state.showTopologyRebuildInPanel = b }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: b, to: defaults)
            }
        case "ui.panel.show_audio_mixer":
            if let b = value.boolValue {
                if !isolated { state.showAudioMixerInPanel = b }
                LegacyUiDefaultsMirror.mirrorUiSetting(key: key, value: b, to: defaults)
            }
        case "displays.sync_input_switch":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: InputHotkeyStore.syncPanelKey) } else { state.syncInputSwitchInPanel = b }
            }
        case "layout.local_seam_warp":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: LegacyMacConfigExporter.localSeamWarpEnabledKey) } else { state.localSeamWarpEnabled = b }
            }
        case "clipboard.enabled":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: Config.clipboardSyncEnabledKey) } else { state.clipboardSync.isEnabled = b }
            }
        case "clipboard.default_paste_directory":
            if let s = value.stringValue {
                if isolated { defaults.set(s, forKey: Config.defaultPasteDirectoryKey) } else { state.clipboardSync.setDefaultPasteDirectory(path: s) }
            }
        case "audio.capture_volume_keys":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: LegacyMacConfigExporter.captureVolumeKeysKey) } else { state.captureVolumeKeys = b }
            }
        case "audio.auto_speaker_aec":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: Config.autoSpeakerAecKey) } else { state.audioMixer.autoSpeakerAec = b }
            }
        case "audio.volume_routing_mode":
            if let s = value.stringValue {
                let mode: AudioVolumeRoutingMode = (s == "always_cursor_monitor")
                    ? .alwaysControlCursorMonitor
                    : .followActiveOutputDevice
                if isolated { defaults.set(mode.rawValue, forKey: LegacyMacConfigExporter.audioVolumeRoutingModeKey) } else { state.audioVolumeRoutingMode = mode }
            }
        case "hotkeys.capture_brightness_keys":
            if let b = value.boolValue {
                if isolated { defaults.set(b, forKey: LegacyMacConfigExporter.captureBrightnessKeysKey) } else { state.captureBrightnessKeys = b }
            }
        default:
            break
        }
    }

    static func currentResidentMemoryBytes() -> UInt64 {
        var info = mach_task_basic_info()
        var count = mach_msg_type_number_t(MemoryLayout<mach_task_basic_info>.size / MemoryLayout<integer_t>.size)
        let kerr: kern_return_t = withUnsafeMutablePointer(to: &info) { ptr in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) { intPtr in
                task_info(mach_task_self_, task_flavor_t(MACH_TASK_BASIC_INFO), intPtr, &count)
            }
        }
        return kerr == KERN_SUCCESS ? UInt64(info.resident_size) : 0
    }
}
