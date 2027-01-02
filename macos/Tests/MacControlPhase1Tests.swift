import Carbon.HIToolbox
import CoreGraphics
import Foundation
import MiDisplayCoreFFI

private struct MacControlPhase1Failure: Error, CustomStringConvertible {
    let description: String
}

private func mcExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw MacControlPhase1Failure(description: message)
    }
}

private func mcExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw MacControlPhase1Failure(description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))")
    }
}

@MainActor
private final class MockMacControlBackend: MacControlBackend {
    var hostId: String = "A1B2C3D4"
    var engineVersion: String = "1.9.0"
    var engineCommit: String = "deadbee"

    var displays: [MacCanonicalDisplaySummary]
    var cursorId: String?
    var selectedId: String?
    var stopCalls: [(Bool, Bool)] = []
    var configStore: [String: AnyCodableValue] = [
        "daemon.debug_logging": .bool(false),
        "ui.theme": .string("glass"),
        "ui.appearance": .string("light"),
        "ui.emboss_depth": .int(50),
        "ui.show_hud": .bool(true),
    ]
    var brightnessUpdates: [(String, Int)] = []
    var inputUpdates: [(String, String, Bool)] = []
    var renamedDisplays: [(String, String)] = []
    var portHostUpdates: [(String, String, String)] = []
    var backendUpdates: [(String, String)] = []
    var inchesUpdates: [(String, Double?)] = []

    init(displays: [MacCanonicalDisplaySummary]) {
        self.displays = displays
    }

    func daemonStatus() -> MacDaemonStatusPayload {
        MacDaemonStatusPayload(
            pid: 4242,
            version: engineVersion,
            commit: engineCommit,
            uptimeSeconds: 120,
            mode: "headless",
            uiConnected: false,
            configPath: "/tmp/midisplay/config.toml",
            ipcPath: "/tmp/midisplay-501/abc12345.sock",
            memoryRssBytes: 12 * 1024 * 1024,
            rustCoreAbi: "1.0"
        )
    }

    func requestDaemonStop(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        stopCalls.append((graceful, restoreDisplays))
        return .success(.object(["stopping": .bool(true)]))
    }

    func requestDaemonRestart(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["restarting": .bool(true)]))
    }

    func daemonPermissions(refresh: Bool) -> MacPermissionsPayload {
        MacPermissionsPayload(
            accessibility: true,
            mediaKeyTapActive: true,
            bluetooth: "allowed",
            localNetwork: "granted",
            launchAtLogin: false,
            launchAtLoginRequiresApproval: false
        )
    }

    func openPermissionSettings(kind: String) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["opened": .string(kind)]))
    }

    func configGet(key: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let key, !key.isEmpty {
            guard let val = configStore[key] else {
                return .failure(.notFound("Config key '\(key)' not found"))
            }
            return .success(.object(["key": .string(key), "value": val]))
        }
        return .success(.object(configStore))
    }

    func configSet(entries: [String: AnyCodableValue], dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        for (k, v) in entries {
            if k == "ui.emboss_depth" {
                guard let n = v.intValue, (0...100).contains(n) else {
                    return .failure(.invalidConfig("ui.emboss_depth out of range"))
                }
            } else if k == "unknown.key" {
                return .failure(.invalidConfig("Unknown config key"))
            }
        }
        if !dryRun {
            for (k, v) in entries {
                configStore[k] = v
            }
        }
        return .success(.object([
            "dry_run": .bool(dryRun),
            "updated": .array(entries.keys.sorted().map { .string($0) }),
        ]))
    }

    func configUnset(keys: [String]) -> Result<AnyCodableValue, MacControlRpcError> {
        for k in keys { configStore.removeValue(forKey: k) }
        return .success(.object(["unset": .array(keys.map { .string($0) })]))
    }

    func configValidate(tomlText: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let tomlText, tomlText.contains("INVALID") {
            return .success(.object(["valid": .bool(false), "errors": .array([.string("syntax error")])]))
        }
        return .success(.object(["valid": .bool(true), "errors": .array([])]))
    }

    func configReload() -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["reloaded": .bool(true)]))
    }

    func configExport(format: String) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["format": .string(format), "redacted": .bool(true), "config": .object(configStore)]))
    }

    func configMigrate(checkOnly: Bool, force: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["source": .string("macos_defaults"), "check_only": .bool(checkOnly), "legacy_preserved": .bool(true)]))
    }

    func listDisplays() -> [MacCanonicalDisplaySummary] { displays }
    func cursorDisplayId() -> String? { cursorId }
    func selectedDisplayId() -> String? { selectedId }

    func refreshDisplays(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["refreshed": .bool(true)]))
    }

    func selectDisplay(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        selectedId = targetId
        return .success(.object(["selected_id": .string(targetId)]))
    }

    func setDisplayBrightness(targetId: String, value: Int) -> Result<Int, MacControlRpcError> {
        brightnessUpdates.append((targetId, value))
        if let idx = displays.firstIndex(where: { $0.id == targetId }) {
            let old = displays[idx]
            displays[idx] = MacCanonicalDisplaySummary(
                id: old.id, smartId: old.smartId, legacyToken: old.legacyToken, name: old.name,
                alias: old.alias, isBuiltin: old.isBuiltin, isPhysical: old.isPhysical, isSmart: old.isSmart,
                isOnline: old.isOnline, isActive: old.isActive, isMain: old.isMain, isOff: old.isOff,
                canTurnOff: old.canTurnOff, width: old.width, height: old.height,
                refreshRateHz: old.refreshRateHz, rotationDegrees: old.rotationDegrees, canRotate: old.canRotate,
                channel: old.channel, brightness: value, contrast: old.contrast,
                activeInputCode: old.activeInputCode, supportsInputSwitch: old.supportsInputSwitch, ports: old.ports
            )
        }
        return .success(value)
    }

    func setDisplayPower(targetId: String, on: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let disp = displays.first(where: { $0.id == targetId }) else {
            return .failure(.notFound("Display not found"))
        }
        if !on && !disp.canTurnOff {
            return .failure(.conflict("Cannot disable last active display"))
        }
        return .success(.object(["display_id": .string(targetId), "on": .bool(on)]))
    }

    func wakeAllDisplays() -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["woke_all": .bool(true)]))
    }

    func setDisplayInput(targetId: String, input: String, sync: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        inputUpdates.append((targetId, input, sync))
        return .success(.object(["input": .string(input)]))
    }

    func setDisplayPicture(targetId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["mode": .string(mode)]))
    }

    func setDisplayDimming(targetId: String, level: String) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["level": .string(level)]))
    }

    func setDisplayContrast(targetId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["contrast": .int(Int64(value))]))
    }

    func setDisplayRotation(targetId: String, degrees: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["degrees": .int(Int64(degrees))]))
    }

    func setDisplayMode(targetId: String, modeId: UInt32?, width: Int?, height: Int?, hidpi: Bool?) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["ok": .bool(true)]))
    }

    func setDisplayRefreshRate(targetId: String, hz: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["hz": .int(Int64(hz))]))
    }

    func identifyDisplay(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["identified": targetId.map { .string($0) } ?? .string("all")]))
    }

    func renameDisplay(targetId: String, name: String) -> Result<AnyCodableValue, MacControlRpcError> {
        renamedDisplays.append((targetId, name))
        return .success(.object(["display_id": .string(targetId), "name": .string(name)]))
    }

    func setDisplayPortHost(targetId: String, port: String, host: String) -> Result<AnyCodableValue, MacControlRpcError> {
        portHostUpdates.append((targetId, port, host))
        return .success(.object(["port": .string(port), "host": .string(host)]))
    }

    func setDisplayBackend(targetId: String, backend: String) -> Result<AnyCodableValue, MacControlRpcError> {
        backendUpdates.append((targetId, backend))
        return .success(.object(["backend": .string(backend)]))
    }

    func setDisplayInches(targetId: String, inches: Double?) -> Result<AnyCodableValue, MacControlRpcError> {
        inchesUpdates.append((targetId, inches))
        return .success(.object(["inches": inches.map { .double($0) } ?? .null]))
    }

    func probeDisplayDdc(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        .success(.object(["probing": .bool(true)]))
    }

    var swapCalls: [(String, String)] = []
    var rebuildCalls: [(String?, Bool)] = []

    func swapDisplayBindings(targetAId: String, targetBId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        swapCalls.append((targetAId, targetBId))
        return .success(.object(["swapped": .bool(true), "target_a": .string(targetAId), "target_b": .string(targetBId)]))
    }

    func rebuildDisplayTopology(targetId: String?, proxyViaPeer: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        rebuildCalls.append((targetId, proxyViaPeer))
        return .success(.object(["started": .bool(true), "proxy_via_peer": .bool(proxyViaPeer)]))
    }
}

private func decodeJsonObject(_ data: Data) throws -> [String: AnyCodableValue] {
    try JSONDecoder().decode([String: AnyCodableValue].self, from: data)
}

func runMacControlPhase1Tests() {
    setbuf(stdout, nil)
    var total = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        total += 1
        do {
            try body()
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("MacControlPhase1:")

    // MARK: 1. --daemon 参数解析与路径隔离

    check("DaemonLaunchOptions: 默认无参保留 GPUI menubar 模式，--daemon 启用纯无头及隔离路径") {
        let defaultOpts = try DaemonLaunchOptions.parse(arguments: ["MiDisplay"], environment: [:])
        try mcExpectEqual(defaultOpts.isDaemon, false)
        try mcExpectEqual(defaultOpts.noLanBind, false)
        try mcExpectEqual(defaultOpts.configDir, nil)
        try mcExpectEqual(defaultOpts.guiMode, "--menubar")
        try mcExpectEqual(defaultOpts.isAutomaticGuiMode, false)

        let daemonOpts = try DaemonLaunchOptions.parse(
            arguments: ["MiDisplay", "--daemon", "--no-lan-bind", "--config-dir", "/tmp/md-iso-1"],
            environment: [:]
        )
        try mcExpectEqual(daemonOpts.isDaemon, true)
        try mcExpectEqual(daemonOpts.noLanBind, true)
        try mcExpectEqual(daemonOpts.configDir, "/tmp/md-iso-1")
        try mcExpectEqual(daemonOpts.guiMode, "--daemon")
        try mcExpectEqual(daemonOpts.isIsolatedConfigDir, true)
        try mcExpectEqual(daemonOpts.instanceLockURL().path, "/tmp/md-iso-1/instance.lock")
        try mcExpectEqual(daemonOpts.effectiveConfigFileURL(environment: [:]).path, "/tmp/md-iso-1/config.toml")

        // CLI --config-dir= 优先级高于环境变量 MIDISPLAY_CONFIG_DIR
        let overrideOpts = try DaemonLaunchOptions.parse(
            arguments: ["MiDisplay", "--daemon", "--config-dir=/tmp/cli-wins"],
            environment: ["MIDISPLAY_CONFIG_DIR": "/tmp/env-loses", "MIDISPLAY_NO_LAN_BIND": "1"]
        )
        try mcExpectEqual(overrideOpts.configDir, "/tmp/cli-wins")
        try mcExpectEqual(overrideOpts.noLanBind, true)

        // XDG_CONFIG_HOME 默认配置路径解析
        let xdgHome = URL(fileURLWithPath: "/Users/tester", isDirectory: true)
        let xdgConfig = defaultOpts.effectiveConfigFileURL(
            environment: ["XDG_CONFIG_HOME": "/tmp/xdg-root"],
            homeDirectory: xdgHome
        )
        try mcExpectEqual(xdgConfig.path, "/tmp/xdg-root/midisplay/config.toml")
    }

    check("DaemonLaunchOptions: 缺失 --config-dir 参数值报错，既有 GPUI 模式保持兼容") {
        var threwMissingTrailing = false
        do {
            _ = try DaemonLaunchOptions.parse(arguments: ["MiDisplay", "--daemon", "--config-dir"], environment: [:])
        } catch let err as DaemonLaunchParseError {
            threwMissingTrailing = (err == .missingOptionValue("--config-dir"))
        }
        try mcExpect(threwMissingTrailing, "trailing --config-dir must fail")

        var threwFlagAsValue = false
        do {
            _ = try DaemonLaunchOptions.parse(arguments: ["MiDisplay", "--config-dir", "--daemon"], environment: [:])
        } catch let err as DaemonLaunchParseError {
            threwFlagAsValue = (err == .missingOptionValue("--config-dir"))
        }
        try mcExpect(threwFlagAsValue, "--config-dir followed by flag must fail")

        let centerOpts = try DaemonLaunchOptions.parse(arguments: ["MiDisplay", "--center"], environment: [:])
        try mcExpectEqual(centerOpts.isDaemon, false)
        try mcExpectEqual(centerOpts.guiMode, "--center")

        let profileOpts = try DaemonLaunchOptions.parse(arguments: ["MiDisplay"], environment: ["MIDISPLAY_PROFILE": "bench"])
        try mcExpectEqual(profileOpts.guiMode, "--bench")
        try mcExpectEqual(profileOpts.isAutomaticGuiMode, true)
    }

    // MARK: 2. 无头提示委托隔离（零 NSAlert / NSOpenPanel / NSSavePanel）

    check("HeadlessEngineUiPromptDelegate: 默认 fail-closed 拦截弹窗与面板并记录事件，支持可注入路径覆盖") {
        try MainActor.assumeIsolated {
            let delegate = HeadlessEngineUiPromptDelegate()
            try mcExpectEqual(delegate.isHeadless, true)
            try mcExpectEqual(delegate.shouldPresentInteractiveOverlayPanels(), false)

            let confirmReq = EngineConfirmPrompt(
                identifier: "provision.url_confirm",
                title: "Confirm",
                message: "Allow provision?"
            )
            try mcExpectEqual(delegate.confirm(confirmReq), false, "headless confirm must fail closed")

            let alertReq = EngineAlertPrompt(
                identifier: "provision.failed",
                title: "Failed",
                message: "ADB unavailable"
            )
            delegate.showAlert(alertReq)

            var saveResult: URL? = URL(fileURLWithPath: "/sentinel")
            delegate.chooseSaveURL(EngineSavePanelRequest(identifier: "diag.export", title: "Export", defaultFileName: "diag.log")) { url in
                saveResult = url
            }
            try mcExpectEqual(saveResult, nil)

            var dirResult: URL? = URL(fileURLWithPath: "/sentinel")
            delegate.chooseDirectory(EngineDirectoryPanelRequest(identifier: "clip.dir", title: "Dir", message: "Pick")) { url in
                dirResult = url
            }
            try mcExpectEqual(dirResult, nil)
            try mcExpectEqual(delegate.recordedEvents.count, 4)

            // 注入显式路径回调（供测试/参数化路径复用）
            let expectedDir = URL(fileURLWithPath: "/tmp/custom-paste-dir", isDirectory: true)
            delegate.directoryURLHandler = { _ in expectedDir }
            delegate.chooseDirectory(EngineDirectoryPanelRequest(identifier: "clip.dir", title: "Dir", message: "Pick")) { url in
                dirResult = url
            }
            try mcExpectEqual(dirResult, expectedDir)
        }
    }

    // MARK: 3. Legacy macOS 配置全量只读导出 + Phase 1 UI 镜像

    check("LegacyMacConfigExporter: 覆盖全部 §2.5 macOS 键（含隐藏 UI 键与 JSON 文件）、剥离密钥且严格只读") {
        let suiteName = "com.midisplay.test.legacyexport.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-legacy-export-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer {
            defaults.removePersistentDomain(forName: suiteName)
            try? FileManager.default.removeItem(at: tempDir)
        }

        let monitorId = UUID()
        let peripheralId = UUID()
        let secretBleToken = "SuperSecretBleTok_9912"
        let profile = MonitorProfile(
            id: monitorId,
            name: "主屏 27U",
            bluetooth: BluetoothConfig(
                enabled: true,
                token: secretBleToken,
                deviceId: "A3F9-1C02",
                peripheralUUID: peripheralId
            ),
            adb: AdbConfig(enabled: true, address: "192.168.3.160"),
            linkedDisplayId: 7,
            linkedDisplayUUID: "37D8832A-1111-2222-3333-444455556666",
            manualDisplayOverride: true
        )
        Config.saveMonitors([profile], to: defaults)
        defaults.set(monitorId.uuidString, forKey: LegacyMacConfigExporter.selectedMonitorKey)
        defaults.set("A1B2C3D4", forKey: Config.hostIdKey)

        // 外部 DDC 显示器设置
        let ddcStore = DdcSettingsStore(defaults: defaults)
        ddcStore.save(DdcDisplaySettings(
            displayKey: "edid:1234:5678:ABCD",
            edidDisplayKey: "1234:5678:ABCD",
            customName: "副屏 4K",
            forceSoftwareGamma: false,
            forceAlphaOverlay: true,
            captureVolumeKeys: false,
            customInputPorts: [DdcCustomInputPort(code: 0x0F, label: "DP 1", vcpOpcode: 0x60)],
            hiddenPresetCodes: [0x11],
            lastAnchoredLocalInputCode: 0x0F
        ))

        // 隐藏 UI 键：g3-display-aliases / g4-display-maps / appearance-v1 / gpui.*
        defaults.set(["edid:1234:5678:ABCD": "创作主屏"], forKey: LegacyMacConfigExporter.displayAliasesKey)
        defaults.set(["edid:1234:5678:ABCD": ["29": 1, "23": 0, "24": -1]], forKey: LegacyMacConfigExporter.displayPortMapsKey)
        let appearanceBits = LegacyAppearanceBits(
            embossDepth: 72,
            softTheme: true,
            darkAppearance: true,
            showPictureControls: true,
            showAudioMixer: false,
            showDisplayPower: true,
            showTopologyRebuild: false,
            reducedMotion: true
        )
        defaults.set(Int(appearanceBits.encodedRawValue), forKey: LegacyMacConfigExporter.appearanceV1Key)
        defaults.set(false, forKey: LegacyMacConfigExporter.gpuiFilesKey)
        defaults.set(true, forKey: LegacyMacConfigExporter.gpuiDevicesKey)
        defaults.set(false, forKey: LegacyMacConfigExporter.gpuiHudKey)

        // 展示、拓扑、KVM、剪贴板、音频、快捷键、覆盖与 WAL
        defaults.set(false, forKey: Config.offHostAutoDisconnectEnabledKey)
        defaults.set(true, forKey: InputHotkeyStore.syncPanelKey)
        defaults.set(false, forKey: LegacyMacConfigExporter.localSeamWarpEnabledKey)
        defaults.set(true, forKey: LegacyMacConfigExporter.lanDiscoveryAuthorizedKey)
        defaults.set(true, forKey: Config.softKvmEnabledKey)
        defaults.set(true, forKey: Config.softKvmSwitchFocusFollowKey)
        Config.setSoftKvmToggleHotkey(.defaultToggle, in: defaults)
        if let speed = CrossMouseSpeed.fromWire(scale: 1.35, updatedAtMs: 1000, updatedBy: "A1B2C3D4") {
            _ = Config.saveCrossMouseSpeed(
                speed,
                localHostId: "A1B2C3D4",
                peerHostId: "E5F60718",
                in: defaults
            )
        }
        defaults.set(false, forKey: Config.clipboardSyncEnabledKey)
        defaults.set("/tmp/midisplay-paste", forKey: Config.defaultPasteDirectoryKey)
        defaults.set(true, forKey: LegacyMacConfigExporter.captureVolumeKeysKey)
        defaults.set(AudioVolumeRoutingMode.alwaysControlCursorMonitor.rawValue, forKey: LegacyMacConfigExporter.audioVolumeRoutingModeKey)
        if let vt = try? JSONEncoder().encode(VolumeKeyTarget.monitor(monitorId)) {
            defaults.set(vt, forKey: LegacyMacConfigExporter.volumeKeyTargetKey)
        }
        Config.setAutoSpeakerAec(false, in: defaults)
        Config.setAudioRouterViewMode(.matrix, in: defaults)
        Config.setAudioRouterExpanded(true, in: defaults)
        Config.setAudioMicExpanded(false, in: defaults)
        Config.setAudioExpandedColumn("outputs", in: defaults)
        Config.setAudioFocusedOutputId("local:Speaker1", in: defaults)
        defaults.set(18.5, forKey: "userOffsetMs.local:ShortEndpoint")
        defaults.set(-12.0, forKey: "com.midisplay.audio.userAcousticOffsetMs.local:Speaker1")

        defaults.set(false, forKey: LegacyMacConfigExporter.captureBrightnessKeysKey)
        Config.setBrightnessKeyTarget(.selected, in: defaults)
        let hotkeyStore = InputHotkeyStore(defaults: defaults)
        hotkeyStore.inputHotkeyTarget = .cursor
        hotkeyStore.setBinding(
            HotkeyBinding(keyCode: UInt32(kVK_ANSI_1), carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.commandMask),
            for: .dp
        )

        defaults.set(true, forKey: LegacyMacConfigExporter.showDockIconKey)
        defaults.set(true, forKey: Config.showMonitorVolumeOsdKey)
        defaults.set(true, forKey: Config.debugLoggingEnabledKey)
        AudioOpusFallbackConfig.setEnabled(false, in: defaults)
        KvmEngineV3Config.setEnabled(false, in: defaults)
        TransferEngineV3Config.setEnabled(false, in: defaults)

        defaults.set(true, forKey: LegacyMacConfigExporter.hasLaunchedBeforeKey)
        defaults.set(true, forKey: LegacyMacConfigExporter.onboardingCompletedKey)
        defaults.set([11, 22], forKey: SystemDisplayManager.trackedDisabledKey)
        defaults.set([1], forKey: SystemDisplayManager.knownBuiltinIdsKey)
        defaults.set("BuiltInMicUID", forKey: MacDefaultInputDeviceReconciler.crashRecoveryWalKey)

        // 写入 peer_identity.json 与 display_workspace.json
        let peerURL = tempDir.appendingPathComponent("peer_identity.json")
        let wsURL = tempDir.appendingPathComponent("display_workspace.json")
        let peerCfg = PeerPersistedConfig(
            hostId: "A1B2C3D4",
            identityPrivateKeyRawHex: "0123456789abcdef0123456789abcdef",
            pairedPeer: TrustedPeerRecord(
                peerHostId: "E5F60718",
                peerHostName: "Workstation-Win",
                peerOs: "windows",
                peerIdPubHex: "fedcba9876543210",
                pairedAtMs: 12345
            ),
            lastClockBiasMs: -4
        )
        try JSONEncoder().encode(peerCfg).write(to: peerURL)
        let ws = PersistedDisplayWorkspace(
            version: 1,
            unifiedLayout: nil,
            rememberedDisplayOrigins: ["A1B2C3D4::disp1": PeerRememberedOrigin(xMm: 10, yMm: 20)],
            manualDiagonalInches: ["edid:1234:5678:ABCD": 27.0],
            physicalTopology: nil
        )
        try JSONEncoder().encode(ws).write(to: wsURL)

        let beforeKeys = Set(defaults.persistentDomain(forName: suiteName)?.keys ?? Dictionary<String, Any>().keys)
        let export = LegacyMacConfigExporter.exportSnapshot(
            defaults: defaults,
            peerIdentityURL: peerURL,
            displayWorkspaceURL: wsURL,
            launchAtLoginProvider: { true },
            includeSecrets: true
        )
        let afterKeys = Set(defaults.persistentDomain(forName: suiteName)?.keys ?? Dictionary<String, Any>().keys)
        try mcExpectEqual(afterKeys, beforeKeys, "exporter must remain strictly read-only on UserDefaults")
        try mcExpectEqual(export.hasLegacyData, true)

        // 核验配置节完整性
        try mcExpectEqual(export.config.daemon.launchAtLogin, true)
        try mcExpectEqual(export.config.daemon.debugLogging, true)
        try mcExpectEqual(export.config.ui.showDockIcon, true)
        try mcExpectEqual(export.config.ui.theme, "soft")
        try mcExpectEqual(export.config.ui.appearance, "dark")
        try mcExpectEqual(export.config.ui.embossDepth, 72)
        try mcExpectEqual(export.config.ui.showHud, false)
        try mcExpectEqual(export.config.ui.showMonitorVolumeOsd, true)
        try mcExpectEqual(export.config.ui.notifyFiles, false)
        try mcExpectEqual(export.config.ui.notifyDevices, true)
        try mcExpectEqual(export.config.ui.panel.showAudioMixer, false)
        try mcExpectEqual(export.config.ui.panel.showTopologyRebuild, false)

        try mcExpectEqual(export.config.displays.selectedId, monitorId.uuidString)
        try mcExpectEqual(export.config.displays.syncInputSwitch, true)
        try mcExpectEqual(export.config.displays.offHostAutoDisconnect, false)
        try mcExpectEqual(export.config.displays.manualDiagonalInches["edid:1234:5678:ABCD"], 27.0)
        try mcExpectEqual(export.config.displays.aliases["edid:1234:5678:ABCD"], "创作主屏")
        try mcExpectEqual(export.config.displays.portHostOverrides["edid:1234:5678:ABCD"]?["29"], "mac")
        try mcExpectEqual(export.config.displays.portHostOverrides["edid:1234:5678:ABCD"]?["23"], "win")
        try mcExpectEqual(export.config.displays.portHostOverrides["edid:1234:5678:ABCD"]?["24"], "auto")
        try mcExpectEqual(export.config.displays.smartMonitors.count, 1)
        try mcExpectEqual(export.config.displays.smartMonitors[0].ble.deviceId, "A3F91C02")
        try mcExpectEqual(export.config.displays.smartMonitors[0].ble.hasToken, true)
        try mcExpectEqual(export.config.displays.smartMonitors[0].adb.address, "192.168.3.160:5555")
        try mcExpectEqual(export.config.displays.external.count, 1)
        try mcExpectEqual(export.config.displays.external[0].brightnessBackend, "alpha")
        try mcExpectEqual(export.config.displays.external[0].ports.first?.label, "DP 1")

        try mcExpectEqual(export.config.layout.localSeamWarp, false)
        try mcExpectEqual(export.config.peer.lanDiscoveryAuthorized, true)
        try mcExpectEqual(export.config.kvm.toggleHotkey, "Ctrl+Cmd+K")
        try mcExpectEqual(export.config.kvm.switchFocusFollow, true)
        try mcExpectEqual(export.config.kvm.crossMouseSpeed["A1B2C3D4.E5F60718"], 1.35)
        try mcExpectEqual(export.config.clipboard.enabled, false)
        try mcExpectEqual(export.config.clipboard.defaultPasteDirectory, "/tmp/midisplay-paste")

        try mcExpectEqual(export.config.audio.volumeRoutingMode, "always_cursor_monitor")
        try mcExpectEqual(export.config.audio.volumeKeyTarget, "monitor:\(monitorId.uuidString)")
        try mcExpectEqual(export.config.audio.autoSpeakerAec, false)
        try mcExpectEqual(export.config.audio.routerViewMode, "matrix")
        try mcExpectEqual(export.config.audio.routerExpanded, true)
        try mcExpectEqual(export.config.audio.micExpanded, false)
        try mcExpectEqual(export.config.audio.expandedColumn, "outputs")
        try mcExpectEqual(export.config.audio.focusedOutputId, "local:Speaker1")
        try mcExpectEqual(export.config.audio.endpointAcousticOffsetsMs["local:ShortEndpoint"], 18.5)
        try mcExpectEqual(export.config.audio.endpointAcousticOffsetsMs["local:Speaker1"], -12.0)

        try mcExpectEqual(export.config.hotkeys.captureBrightnessKeys, false)
        try mcExpectEqual(export.config.hotkeys.brightnessKeyTarget, "selected")
        try mcExpectEqual(export.config.hotkeys.inputSwitchTarget, "cursor")
        try mcExpectEqual(export.config.hotkeys.inputs.dp, "Ctrl+Cmd+1")

        try mcExpectEqual(export.config.engineOverrides.audioOpusFallback, false)
        try mcExpectEqual(export.config.engineOverrides.kvmV3, false)
        try mcExpectEqual(export.config.engineOverrides.transferV3, false)

        // 核验运行态与密钥严格隔离
        try mcExpectEqual(export.state.hostId, "A1B2C3D4")
        try mcExpectEqual(export.state.hasLaunchedBefore, true)
        try mcExpectEqual(export.state.onboardingCompleted, true)
        try mcExpectEqual(export.state.peerRuntime.pairedPeerHostId, "E5F60718")
        try mcExpectEqual(export.state.peerRuntime.lastClockBiasMs, -4)
        try mcExpectEqual(export.state.recoveryWal.softDisabledDisplays, [11, 22])
        try mcExpectEqual(export.state.recoveryWal.knownBuiltinDisplayIds, [1])
        try mcExpectEqual(export.state.recoveryWal.audioDefaultInputRecoveryUid, "BuiltInMicUID")
        try mcExpectEqual(export.secrets?.bleTokens[monitorId.uuidString], secretBleToken)
        try mcExpectEqual(export.secrets?.peerIdentity.ed25519PrivateKeyHex, "0123456789abcdef0123456789abcdef")

        // 脱敏 JSON 绝不含任何 BLE Token 或 Ed25519 私钥原文
        let redactedData = try LegacyMacConfigExporter.exportJSONData(
            defaults: defaults,
            peerIdentityURL: peerURL,
            displayWorkspaceURL: wsURL,
            launchAtLoginProvider: { true },
            includeSecrets: false
        )
        let redactedText = String(data: redactedData, encoding: .utf8) ?? ""
        try mcExpect(!redactedText.contains(secretBleToken), "redacted export must never contain BLE token")
        try mcExpect(!redactedText.contains("0123456789abcdef0123456789abcdef"), "redacted export must never contain private key")
    }

    check("LegacyAppearanceBits & LegacyUiDefaultsMirror: appearance-v1 位域与别名/端口映射双向无损") {
        let suiteName = "com.midisplay.test.mirror.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.theme", value: "soft", to: defaults)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.appearance", value: "dark", to: defaults)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.emboss_depth", value: 64, to: defaults)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_audio_mixer", value: false, to: defaults)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.notify_files", value: false, to: defaults)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.show_hud", value: false, to: defaults)
        LegacyUiDefaultsMirror.mirrorDisplayAlias(displayToken: "UUID-1", alias: "左主屏", to: defaults)
        LegacyUiDefaultsMirror.mirrorPortHostOverride(displayToken: "UUID-1", portCode: "29", host: "mac", to: defaults)
        LegacyUiDefaultsMirror.mirrorPortHostOverride(displayToken: "UUID-1", portCode: "23", host: "win", to: defaults)

        let raw = UInt32(defaults.integer(forKey: LegacyMacConfigExporter.appearanceV1Key))
        let bits = LegacyAppearanceBits(rawValue: raw)
        try mcExpectEqual(bits?.softTheme, true)
        try mcExpectEqual(bits?.darkAppearance, true)
        try mcExpectEqual(bits?.embossDepth, 64)
        try mcExpectEqual(bits?.showAudioMixer, false)
        try mcExpectEqual(defaults.object(forKey: LegacyMacConfigExporter.gpuiFilesKey) as? Bool, false)
        try mcExpectEqual(defaults.object(forKey: LegacyMacConfigExporter.gpuiHudKey) as? Bool, false)
        try mcExpectEqual((defaults.dictionary(forKey: LegacyMacConfigExporter.displayAliasesKey) as? [String: String])?["UUID-1"], "左主屏")
        let portMaps = defaults.dictionary(forKey: LegacyMacConfigExporter.displayPortMapsKey) as? [String: [String: Int]]
        try mcExpectEqual(portMaps?["UUID-1"]?["29"], 1)
        try mcExpectEqual(portMaps?["UUID-1"]?["23"], 0)

        // 部分 UI 键更新绝不覆盖已有 appearance-v1 的其他位（含 reducedMotion 位 13）
        let seeded = LegacyAppearanceBits(
            embossDepth: 77,
            softTheme: true,
            darkAppearance: true,
            showPictureControls: true,
            showAudioMixer: true,
            showDisplayPower: false,
            showTopologyRebuild: true,
            reducedMotion: true
        )
        defaults.set(Int(seeded.encodedRawValue), forKey: LegacyMacConfigExporter.appearanceV1Key)
        LegacyUiDefaultsMirror.mirrorUiSetting(key: "ui.panel.show_audio_mixer", value: false, to: defaults)
        let afterPartial = LegacyAppearanceBits(rawValue: UInt32(defaults.integer(forKey: LegacyMacConfigExporter.appearanceV1Key)))
        try mcExpectEqual(afterPartial?.embossDepth, 77)
        try mcExpectEqual(afterPartial?.softTheme, true)
        try mcExpectEqual(afterPartial?.darkAppearance, true)
        try mcExpectEqual(afterPartial?.showDisplayPower, false)
        try mcExpectEqual(afterPartial?.showAudioMixer, false)
        try mcExpectEqual(afterPartial?.reducedMotion, true)

        // 将单端口设为 "auto" 仅移除该端口键，保留同屏其他端口覆盖；全部清除后才删除屏幕键
        LegacyUiDefaultsMirror.mirrorPortHostOverride(displayToken: "UUID-1", portCode: "23", host: "auto", to: defaults)
        let afterSingleReset = defaults.dictionary(forKey: LegacyMacConfigExporter.displayPortMapsKey) as? [String: [String: Int]]
        try mcExpectEqual(afterSingleReset?["UUID-1"]?["29"], 1)
        try mcExpectEqual(afterSingleReset?["UUID-1"]?["23"], nil)
        LegacyUiDefaultsMirror.mirrorPortHostOverride(displayToken: "UUID-1", portCode: "29", host: "auto", to: defaults)
        let afterAllReset = defaults.dictionary(forKey: LegacyMacConfigExporter.displayPortMapsKey) as? [String: [String: Int]]
        try mcExpect(afterAllReset?["UUID-1"] == nil, "display entry should be removed only when last override is cleared")
    }

    // MARK: 4. Phase 1 JSON-RPC 2.0 分发与选择器解析

    check("MacControlRpcDispatcher: rpc.hello / daemon / config / display / events / state.snapshot 完整闭环与选择器规则") {
        try MainActor.assumeIsolated {
            let builtin = MacCanonicalDisplaySummary(
                id: "disp:uuid:AAAA1111-0000-0000-0000-000000000001",
                smartId: nil,
                legacyToken: "AAAA1111-0000-0000-0000-000000000001",
                name: "Built-in Retina Display",
                alias: "内屏",
                isBuiltin: true, isPhysical: true, isSmart: false, isOnline: true, isActive: true,
                isMain: false, isOff: false, canTurnOff: true, width: 3024, height: 1964,
                refreshRateHz: 120, rotationDegrees: 0, canRotate: false, channel: "builtin",
                brightness: 60, contrast: nil, activeInputCode: nil, supportsInputSwitch: false, ports: []
            )
            let smartLeft = MacCanonicalDisplaySummary(
                id: "disp:uuid:BBBB2222-0000-0000-0000-000000000002",
                smartId: "smart:550E8400-E29B-41D4-A716-446655440001",
                legacyToken: "BBBB2222-0000-0000-0000-000000000002",
                name: "Redmi G Pro 27U",
                alias: "左屏",
                isBuiltin: false, isPhysical: true, isSmart: true, isOnline: true, isActive: true,
                isMain: true, isOff: false, canTurnOff: false, width: 3840, height: 2160,
                refreshRateHz: 160, rotationDegrees: 0, canRotate: true, channel: "smart",
                brightness: 70, contrast: nil, activeInputCode: 29, supportsInputSwitch: true,
                ports: [MacCanonicalDisplayPort(code: 29, opcode: 0, label: "DP", host: "mac")]
            )
            let smartRight = MacCanonicalDisplaySummary(
                id: "disp:uuid:BBBB2222-9999-0000-0000-000000000003",
                smartId: "smart:550E8400-E29B-41D4-A716-446655440002",
                legacyToken: "BBBB2222-9999-0000-0000-000000000003",
                name: "Redmi G Pro 27U",
                alias: "右屏",
                isBuiltin: false, isPhysical: true, isSmart: true, isOnline: true, isActive: true,
                isMain: false, isOff: false, canTurnOff: true, width: 3840, height: 2160,
                refreshRateHz: 160, rotationDegrees: 0, canRotate: true, channel: "smart",
                brightness: 80, contrast: nil, activeInputCode: 23, supportsInputSwitch: true,
                ports: [MacCanonicalDisplayPort(code: 23, opcode: 0, label: "HDMI 1", host: "win")]
            )

            let backend = MockMacControlBackend(displays: [builtin, smartLeft, smartRight])
            backend.selectedId = smartLeft.id
            let dispatcher = MacControlRpcDispatcher(backend: backend)

            var deliveredEvents: [(String, [String: AnyCodableValue])] = []
            dispatcher.onEventNotification = { clientId, data in
                if let obj = try? decodeJsonObject(data) {
                    deliveredEvents.append((clientId, obj))
                }
            }

            @MainActor func call(
                _ method: String,
                params: [String: AnyCodableValue] = [:],
                channel: MacControlChannel = .control,
                actor: MacControlActor? = nil
            ) throws -> [String: AnyCodableValue] {
                let req: [String: AnyCodableValue] = [
                    "jsonrpc": .string("2.0"),
                    "id": .int(1),
                    "method": .string(method),
                    "params": .object(params),
                ]
                let data = try JSONEncoder().encode(req)
                let resp = dispatcher.dispatch(jsonData: data, channel: channel, effectiveActor: actor, subscriberId: "cli-1")
                return try decodeJsonObject(resp)
            }

            // 1. rpc.hello（区分 control 与 agent 通道）
            let helloCtrl = try call("rpc.hello", params: ["protocol_version": .int(1), "client_kind": .string("cli")], channel: .control)
            try mcExpectEqual(helloCtrl["result"]?.objectValue?["channel"]?.stringValue, "control")
            try mcExpectEqual(helloCtrl["result"]?.objectValue?["host_id"]?.stringValue, "host:A1B2C3D4")

            let helloAgent = try call("rpc.hello", params: ["protocol_version": .int(1)], channel: .agent)
            try mcExpectEqual(helloAgent["result"]?.objectValue?["channel"]?.stringValue, "agent")

            // 2. events.subscribe 含初始快照
            let sub = try call("events.subscribe", params: [
                "topics": .array([.string("display"), .string("config")]),
                "include_snapshot": .bool(true),
            ])
            try mcExpect(sub["result"]?.objectValue?["snapshot"] != nil, "subscribe include_snapshot should attach snapshot")

            // 3. @cursor 无可用光标时必须返回 CURSOR_UNAVAILABLE，绝不静默回退屏幕 0
            backend.cursorId = nil
            let cursorErr = try call("display.get", params: ["target": .string("@cursor")])
            try mcExpectEqual(cursorErr["error"]?.objectValue?["code"]?.intValue, -32002)
            try mcExpectEqual(cursorErr["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "CURSOR_UNAVAILABLE")

            // 4. 歧义名称与歧义短前缀必须返回 AMBIGUOUS_TARGET + data.details.candidates[]（对齐 Rust RpcErrorData）
            let ambigName = try call("display.get", params: ["target": .string("Redmi G Pro 27U")])
            try mcExpectEqual(ambigName["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AMBIGUOUS_TARGET")
            try mcExpectEqual(
                ambigName["error"]?.objectValue?["data"]?.objectValue?["details"]?.objectValue?["candidates"]?.arrayValue?.count,
                2
            )

            let ambigPrefix = try call("display.get", params: ["target": .string("BBBB2222")])
            try mcExpectEqual(ambigPrefix["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AMBIGUOUS_TARGET")
            try mcExpectEqual(
                ambigPrefix["error"]?.objectValue?["data"]?.objectValue?["details"]?.objectValue?["candidates"]?.arrayValue?.count,
                2
            )

            // 5. 唯一别名、@builtin、@selected、唯一前缀精准命中
            let byAlias = try call("display.get", params: ["target": .string("左屏")])
            try mcExpectEqual(byAlias["result"]?.objectValue?["id"]?.stringValue, smartLeft.id)

            let byBuiltin = try call("display.get", params: ["target": .string("@builtin")])
            try mcExpectEqual(byBuiltin["result"]?.objectValue?["id"]?.stringValue, builtin.id)

            let bySelected = try call("display.get", params: ["target": .string("@selected")])
            try mcExpectEqual(bySelected["result"]?.objectValue?["id"]?.stringValue, smartLeft.id)

            let byPrefix = try call("display.get", params: ["target": .string("AAAA1111")])
            try mcExpectEqual(byPrefix["result"]?.objectValue?["id"]?.stringValue, builtin.id)

            // 6. @all 在非批量方法（display.get）拒绝，在批量方法（display.set_brightness）生效且触发非结构化事件
            let allGetErr = try call("display.get", params: ["target": .string("@all")])
            try mcExpectEqual(allGetErr["error"]?.objectValue?["code"]?.intValue, -32602)

            let batchBright = try call("display.set_brightness", params: ["target": .string("@all"), "delta": .int(5)])
            try mcExpectEqual(batchBright["result"]?.objectValue?["updated"]?.arrayValue?.count, 3)
            try mcExpectEqual(backend.brightnessUpdates.map(\.1), [65, 75, 85])
            try mcExpectEqual(deliveredEvents.count, 3)
            let firstEventParams = deliveredEvents[0].1["params"]?.objectValue
            try mcExpectEqual(firstEventParams?["topic"]?.stringValue, "display")
            try mcExpectEqual(firstEventParams?["kind"]?.stringValue, "display.brightness_changed")
            try mcExpectEqual(firstEventParams?["structural"]?.boolValue, false)

            // 7. 抗全黑保护返回 -32005 CONFLICT
            let powerConflict = try call("display.set_power", params: ["target": .string("左屏"), "on": .bool(false)])
            try mcExpectEqual(powerConflict["error"]?.objectValue?["code"]?.intValue, -32005)
            try mcExpectEqual(powerConflict["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "CONFLICT")

            // 8. config.set 校验失败返回 INVALID_CONFIG，合法修改推送 config.changed
            let badCfg = try call("config.set", params: ["entries": .object(["ui.emboss_depth": .int(999)])])
            try mcExpectEqual(badCfg["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "INVALID_CONFIG")

            let okCfg = try call("config.set", params: ["entries": .object(["ui.emboss_depth": .int(42)])])
            try mcExpect(okCfg["result"] != nil, "valid config.set should succeed")
            try mcExpectEqual(backend.configStore["ui.emboss_depth"]?.intValue, 42)
            try mcExpectEqual(deliveredEvents.last?.1["params"]?.objectValue?["topic"]?.stringValue, "config")

            // 9. 超长帧（>4 MiB）返回 -32600 且不崩溃
            let huge = Data(repeating: 0x20, count: MacControlRpcDispatcher.maxFrameBytes + 1)
            let hugeResp = try decodeJsonObject(dispatcher.dispatch(jsonData: huge))
            try mcExpectEqual(hugeResp["error"]?.objectValue?["code"]?.intValue, -32600)

            // 10. display.swap_binding 与 display.rebuild_topology（structural == true 事件）
            let swapResp = try call("display.swap_binding", params: [
                "target_a": .string("左屏"),
                "target_b": .string("右屏"),
            ])
            try mcExpectEqual(swapResp["result"]?.objectValue?["swapped"]?.boolValue, true)
            try mcExpectEqual(backend.swapCalls.count, 1)
            try mcExpectEqual(deliveredEvents.last?.1["params"]?.objectValue?["kind"]?.stringValue, "display.binding_swapped")
            try mcExpectEqual(deliveredEvents.last?.1["params"]?.objectValue?["structural"]?.boolValue, true)

            let rebuildResp = try call("display.rebuild_topology", params: ["proxy_via_peer": .bool(true)])
            try mcExpectEqual(rebuildResp["result"]?.objectValue?["started"]?.boolValue, true)
            try mcExpectEqual(backend.rebuildCalls.count, 1)
            try mcExpectEqual(deliveredEvents.last?.1["params"]?.objectValue?["kind"]?.stringValue, "display.topology_rebuilt")
            try mcExpectEqual(deliveredEvents.last?.1["params"]?.objectValue?["structural"]?.boolValue, true)

            // 11. Agent 通道与 effectiveActor == .agent 严格零信任拒绝写/高危命令（-32003 AGENT_GATE_DENIED），仅放行只读查询
            let agentStop = try call("daemon.stop", params: [:], channel: .agent)
            try mcExpectEqual(agentStop["error"]?.objectValue?["code"]?.intValue, -32003)
            try mcExpectEqual(agentStop["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

            let agentBright = try call("display.set_brightness", params: ["target": .string("左屏"), "value": .int(10)], channel: .agent)
            try mcExpectEqual(agentBright["error"]?.objectValue?["code"]?.intValue, -32003)
            try mcExpectEqual(agentBright["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

            let actorAgentPower = try call("display.set_power", params: ["target": .string("右屏"), "on": .bool(false)], channel: .control, actor: .agent)
            try mcExpectEqual(actorAgentPower["error"]?.objectValue?["code"]?.intValue, -32003)
            try mcExpectEqual(actorAgentPower["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

            let agentMigrateWrite = try call("config.migrate", params: ["check_only": .bool(false)], channel: .agent)
            try mcExpectEqual(agentMigrateWrite["error"]?.objectValue?["code"]?.intValue, -32003)
            try mcExpectEqual(agentMigrateWrite["error"]?.objectValue?["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

            let agentReadDisplays = try call("display.list", params: [:], channel: .agent)
            try mcExpect(agentReadDisplays["result"] != nil, "agent read-only display.list should be permitted")

            let agentMigrateCheck = try call("config.migrate", params: ["check_only": .bool(true)], channel: .agent)
            try mcExpect(agentMigrateCheck["result"] != nil, "agent read-only config.migrate(check_only=true) should be permitted")

            // 12. 人类控制面 daemon.stop 正常触发回调
            let stopResp = try call("daemon.stop", params: ["graceful": .bool(true), "restore_displays": .bool(true)])
            try mcExpectEqual(stopResp["result"]?.objectValue?["stopping"]?.boolValue, true)
            try mcExpectEqual(backend.stopCalls.count, 1)
        }
    }

    // MARK: 5. Step B: 实链 `md_control_*` C ABI 端到端集成测试

    check("MacControlBridge (md_control_* live FFI): 隔离短哈希路径、macOS 旧配置迁移、密钥隔离与删除、IPC 与事件广播") {
        let suiteName = "com.midisplay.test.stepb.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-stepb-ffi-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer {
            defaults.removePersistentDomain(forName: suiteName)
            try? FileManager.default.removeItem(at: tempDir)
        }

        // 准备包含隐藏 UI 键与敏感密钥的 macOS 旧配置源（测试只读迁移契约）
        let monitorId = UUID()
        let bleSecret = "StepB_SecretToken_7788"
        let mon = MonitorProfile(
            id: monitorId,
            name: "测试主屏",
            bluetooth: BluetoothConfig(enabled: true, token: bleSecret, deviceId: "A3F9-1C02"),
            adb: AdbConfig(enabled: true, address: "192.168.10.22"),
            linkedDisplayUUID: "11223344-5566-7788-99AA-BBCCDDEEFF00"
        )
        Config.saveMonitors([mon], to: defaults)
        defaults.set(["disp:edid:1234": "书房主屏"], forKey: LegacyMacConfigExporter.displayAliasesKey)
        defaults.set(["disp:edid:1234": ["29": 1, "23": 0]], forKey: LegacyMacConfigExporter.displayPortMapsKey)
        let bits = LegacyAppearanceBits(embossDepth: 68, softTheme: true, darkAppearance: true)
        defaults.set(Int(bits.encodedRawValue), forKey: LegacyMacConfigExporter.appearanceV1Key)
        defaults.set(14.5, forKey: "com.midisplay.audio.userAcousticOffsetMs.local:Spk")
        let hotkeyStore = InputHotkeyStore(defaults: defaults)
        hotkeyStore.setBinding(
            HotkeyBinding(keyCode: UInt32(kVK_ANSI_2), carbonModifiers: HotkeyBinding.controlMask | HotkeyBinding.commandMask),
            for: .hdmi1
        )

        let peerURL = tempDir.appendingPathComponent("legacy_peer_identity.json")
        let wsURL = tempDir.appendingPathComponent("legacy_display_workspace.json")
        let peerCfg = PeerPersistedConfig(
            hostId: "CAFEBABE",
            identityPrivateKeyRawHex: "aabbccddeeff00112233445566778899",
            pairedPeer: TrustedPeerRecord(
                peerHostId: "12345678",
                peerHostName: "WinPeer",
                peerOs: "windows",
                peerIdPubHex: "9988776655443322",
                pairedAtMs: 5000
            ),
            lastClockBiasMs: 2
        )
        try JSONEncoder().encode(peerCfg).write(to: peerURL)

        let migrationPayload = try LegacyMacConfigExporter.exportRustMigrationPayloadJSONData(
            defaults: defaults,
            peerIdentityURL: peerURL,
            displayWorkspaceURL: wsURL,
            launchAtLoginProvider: { false },
            includeSecrets: true
        )

        let isoConfigDir = tempDir.appendingPathComponent("iso_cfg", isDirectory: true)
        try FileManager.default.createDirectory(at: isoConfigDir, withIntermediateDirectories: true)

        let bridge = try MacControlBridge(
            configDirOverride: isoConfigDir.path,
            engineVersion: "2.8.0-test",
            hostId: "CAFEBABE",
            headlessMode: true,
            enableFileWatcher: false,
            onRpcDispatch: { _, method, _ in
                if method == "daemon.status" {
                    return .result(Data("{\"pid\":1,\"mode\":\"headless\"}".utf8))
                }
                return .code(-32601, "Unknown method \(method)")
            },
            onConfigReload: nil
        )
        defer { bridge.destroy() }

        // 1. 验证隔离路径与 SUN_LEN < 104B 短哈希 UDS 路径
        guard let paths = bridge.getPaths() else {
            throw MacControlPhase1Failure(description: "getPaths returned nil")
        }
        try mcExpectEqual(paths.isolated, true)
        try mcExpectEqual(paths.hash8?.count, 8, "hash8 must be 8 hex chars")
        try mcExpect(paths.controlEndpoint.utf8.count < 104, "control UDS path must stay < 104 bytes")
        try mcExpect(paths.agentEndpoint.utf8.count < 104, "agent UDS path must stay < 104 bytes")

        // 2. 迁移 macOS 旧配置并校验 config.toml 脱敏 + secrets.json 准确写入
        let migOut = bridge.migrateLegacyJson(
            source: "macos_defaults",
            legacyJson: migrationPayload,
            checkOnly: false,
            force: false
        )
        try mcExpectEqual(migOut.status, Int32(MD_OK.rawValue), "migrateLegacyJson should succeed")

        guard let fullCfgData = bridge.configGetJson(key: nil),
              let fullCfgText = String(data: fullCfgData, encoding: .utf8),
              let fullCfgObj = try? decodeJsonObject(fullCfgData) else {
            throw MacControlPhase1Failure(description: "configGetJson returned invalid JSON")
        }
        try mcExpect(!fullCfgText.contains(bleSecret), "config.toml / config_get must NEVER contain BLE token")
        try mcExpect(!fullCfgText.contains("aabbccddeeff00112233445566778899"), "config_get must NEVER contain Ed25519 private key")
        try mcExpectEqual(fullCfgObj["ui"]?.objectValue?["theme"]?.stringValue, "soft")
        try mcExpectEqual(fullCfgObj["ui"]?.objectValue?["appearance"]?.stringValue, "dark")
        try mcExpectEqual(fullCfgObj["ui"]?.objectValue?["emboss_depth"]?.intValue, 68)
        try mcExpectEqual(fullCfgObj["displays"]?.objectValue?["aliases"]?.objectValue?["disp:edid:1234"]?.stringValue, "书房主屏")
        try mcExpectEqual(fullCfgObj["displays"]?.objectValue?["port_host_overrides"]?.objectValue?["disp:edid:1234"]?.objectValue?["29"]?.stringValue, "mac")
        try mcExpectEqual(fullCfgObj["hotkeys"]?.objectValue?["inputs"]?.objectValue?["hdmi1"]?.stringValue, "Ctrl+Cmd+2")

        // 3. 验证 secrets.json 读取与删除语义
        try mcExpectEqual(bridge.getBleToken(monitorId: monitorId.uuidString), bleSecret)
        try mcExpectEqual(bridge.setBleToken(monitorId: monitorId.uuidString, token: nil), true)
        try mcExpectEqual(bridge.getBleToken(monitorId: monitorId.uuidString), nil, "setting nil token must remove it from secrets.json")

        // 4. 启动双通道 IPC、设置配置、校验 TOML、广播事件、冲刷并优雅关闭
        try bridge.startIpc()
        let setRes = bridge.configSetJson(entriesJson: Data("{\"ui.emboss_depth\":33}".utf8), dryRun: false)
        try mcExpectEqual(setRes.status, Int32(MD_OK.rawValue))
        try mcExpectEqual(bridge.configFlush(), true)
        if let depthData = bridge.configGetJson(key: "ui.emboss_depth"),
           let depthVal = try? JSONDecoder().decode(AnyCodableValue.self, from: depthData) {
            try mcExpectEqual(depthVal.intValue, 33)
        } else {
            throw MacControlPhase1Failure(description: "failed to read updated ui.emboss_depth")
        }

        guard let validateData = MacControlBridge.configValidateToml("schema_version = 1\n[ui]\ntheme = \"glass\"\n"),
              let validObj = try? decodeJsonObject(validateData) else {
            throw MacControlPhase1Failure(description: "configValidateToml should return JSON report for valid TOML")
        }
        try mcExpectEqual(validObj["valid"]?.boolValue, true)

        guard let invalidData = MacControlBridge.configValidateToml("[[broken toml =\n"),
              let invalidObj = try? decodeJsonObject(invalidData) else {
            throw MacControlPhase1Failure(description: "configValidateToml should return JSON report even when Rust returns MD_ERR_PROTO")
        }
        try mcExpectEqual(invalidObj["valid"]?.boolValue, false, "invalid TOML must report valid == false")
        try mcExpect(!(invalidObj["errors"]?.arrayValue?.isEmpty ?? true), "invalid TOML must include parse errors")

        let seq = bridge.broadcastEvent(
            topic: "display",
            kind: "display.brightness_changed",
            structural: false,
            payloadJson: Data("{\"display_id\":\"disp:uuid:1\",\"brightness\":55}".utf8)
        )
        try mcExpect((seq ?? 0) > 0, "broadcastEvent should return monotonic seq > 0")

        // 5. 验证 md_control_resolve_target_json 规范解析
        let candidatesJson = Data("[{\"id\":\"disp:uuid:1111\",\"name\":\"Main\",\"alias\":\"主屏\",\"channel\":\"smart\",\"is_builtin\":false,\"is_cursor\":false,\"is_selected\":true}]".utf8)
        let resolved = MacControlBridge.resolveTargetJson(
            selector: "@selected",
            candidatesJson: candidatesJson,
            allowAll: false,
            cursorAvailable: false
        )
        try mcExpectEqual(resolved.status, Int32(MD_OK.rawValue))

        bridge.stopIpc()
    }

    print("MacControlPhase1 summary: \(total - failed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
