import AppKit
import Darwin
import Foundation
import MiDisplayCoreFFI

// MARK: - macOS LaunchServices Helper for `Contents/Helpers/MiDisplayUI.app`

enum MacUiHelperLauncher {
    static let uiBundleIdentifier = "com.midisplay.ui"

    /// Locates `MiDisplayUI.app` inside the current `MiDisplay.app/Contents/Helpers/` bundle
    /// (or sibling `build/MiDisplay.app/Contents/Helpers/MiDisplayUI.app` when invoked from CLI/dev).
    static func resolveUiHelperBundleURL(mainBundle: Bundle = .main) -> URL? {
        let fm = FileManager.default
        let bundleURL = mainBundle.bundleURL
        let helperInApp = bundleURL
            .appendingPathComponent("Contents", isDirectory: true)
            .appendingPathComponent("Helpers", isDirectory: true)
            .appendingPathComponent("MiDisplayUI.app", isDirectory: true)
        if fm.fileExists(atPath: helperInApp.path) {
            return helperInApp
        }
        if let execURL = mainBundle.executableURL {
            let contentsURL = execURL.deletingLastPathComponent().deletingLastPathComponent()
            let alt = contentsURL
                .appendingPathComponent("Helpers", isDirectory: true)
                .appendingPathComponent("MiDisplayUI.app", isDirectory: true)
            if fm.fileExists(atPath: alt.path) {
                return alt
            }
        }
        return nil
    }

    @MainActor
    static func launchUiHelper(
        configDir: String?,
        surface: String? = nil,
        trayOnly: Bool = false,
        background: Bool = false
    ) -> Result<URL, MacControlRpcError> {
        guard let helperURL = resolveUiHelperBundleURL() else {
            return .failure(.guiNotConnected(
                "MiDisplayUI.app helper bundle not found under Contents/Helpers/MiDisplayUI.app"
            ))
        }
        var args = ["--ipc"]
        if let configDir, !configDir.isEmpty {
            args += ["--config-dir", configDir]
        }
        if trayOnly {
            args.append("--tray")
        } else if let surface, !surface.isEmpty {
            args += ["--surface", surface]
        }
        let isIsolated = (configDir != nil && !(configDir?.isEmpty ?? true))
        let config = NSWorkspace.OpenConfiguration()
        config.arguments = args
        config.activates = !(background || trayOnly)
        config.createsNewApplicationInstance = isIsolated
        NSWorkspace.shared.openApplication(at: helperURL, configuration: config) { _, error in
            if let error {
                AppLogger.shared.error(
                    "LaunchServices 启动 MiDisplayUI.app 失败: \(error.localizedDescription)",
                    category: .app
                )
            }
        }
        return .success(helperURL)
    }
}

// MARK: - Phase 2 All 16 Domains + Canonical `state.snapshot` on `AppStateControlBackend`

extension AppStateControlBackend {
    // MARK: - Full Canonical 16-Domain `state.snapshot`

    func canonicalSnapshot(
        domains: Set<String>?,
        seq: UInt64,
        structuralRev: UInt64,
        redactSensitiveForAgent: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let nowMs = Int64((Date().timeIntervalSince1970 * 1000.0).rounded())
        let full = buildFullCanonicalSnapshot(
            seq: seq,
            structuralRev: structuralRev,
            tsUtcMs: nowMs,
            redactSensitiveForAgent: redactSensitiveForAgent
        )
        guard let encodedFull = try? AnyCodableValue.fromEncodable(full) else {
            return .failure(.internalError("Failed to encode CanonicalStateSnapshot"))
        }
        guard let domains, !domains.isEmpty, case .object(let dict) = encodedFull else {
            return .success(encodedFull)
        }
        let alwaysIncluded: Set<String> = [
            "schema_version", "host_id", "platform", "seq", "structural_rev", "ts_utc_ms",
        ]
        var filtered: [String: AnyCodableValue] = [:]
        for (k, v) in dict {
            if alwaysIncluded.contains(k) || domains.contains(k) {
                filtered[k] = v
            } else if domains.contains("displays") && (k == "displays_overflow" || k == "selected_display_id" || k == "sync_input_switch" || k == "hardware") {
                filtered[k] = v
            }
        }
        return .success(.object(filtered))
    }

    func buildFullCanonicalSnapshot(
        seq: UInt64,
        structuralRev: UInt64,
        tsUtcMs: Int64,
        redactSensitiveForAgent: Bool
    ) -> MacCanonicalStateSnapshot {
        let uiSnap = uiStatus()
        let daemonSnap = buildCanonicalDaemonSnapshot(uiConnected: uiSnap.connected)
        let (displays, overflow) = buildRichDisplaySnapshots()
        let topoSnap = topologyGet()
        let layoutSnap = layoutGet()
        let hardwareSnap = buildHardwareHandoffSnapshot()
        let peerSnap = peerStatus()
        let kvmSnap = kvmStatus()
        let clipSnap = clipboardStatus(redactSensitiveForAgent: redactSensitiveForAgent)
        let xferSnap = transferList(includeFinished: true)
        let audioSnap = audioStatus()
        let hotkeysSnap = hotkeyList()
        let prefsSnap = buildPreferencesSnapshot()
        let permsSnap = buildCanonicalPermissionsSnapshot()
        let updaterSnap = updateStatus()
        let diagSnap = buildDiagnosticsSnapshot()
        let agentSnap = agentStatus()

        return MacCanonicalStateSnapshot(
            schemaVersion: macCanonicalSnapshotSchemaVersion,
            hostId: MacStableIds.hostId(hostId),
            platform: "macos",
            seq: seq,
            structuralRev: structuralRev,
            tsUtcMs: tsUtcMs,
            daemon: daemonSnap,
            ui: uiSnap,
            displays: displays,
            displaysOverflow: overflow,
            selectedDisplayId: selectedDisplayId(),
            syncInputSwitch: state.syncInputSwitchInPanel,
            hardware: hardwareSnap,
            layout: layoutSnap,
            topology: topoSnap,
            peer: peerSnap,
            kvm: kvmSnap,
            clipboard: clipSnap,
            transfer: xferSnap,
            audio: audioSnap,
            hotkeys: hotkeysSnap,
            preferences: prefsSnap,
            permissions: permsSnap,
            updater: updaterSnap,
            diag: diagSnap,
            agent: agentSnap
        )
    }

    private func buildCanonicalDaemonSnapshot(uiConnected: Bool) -> MacCanonicalDaemonSnapshot {
        let uptime = UInt64(max(0, Int64((ProcessInfo.processInfo.systemUptime - startedAtUptime).rounded())))
        let abi = md_core_abi_version()
        let abiText = String(format: "%u.%u (0x%08X)", abi >> 16, abi & 0xFFFF, abi)
        let paths = controlBridge?.getPaths()
        return MacCanonicalDaemonSnapshot(
            pid: UInt32(max(0, getpid())),
            version: engineVersion,
            commit: engineCommit,
            hostId: MacStableIds.hostId(hostId),
            platform: "macos",
            uptimeS: uptime,
            mode: launchOptions.isDaemon ? "headless" : "desktop",
            uiConnected: uiConnected,
            configPath: paths?.configFile ?? launchOptions.effectiveConfigFileURL().path,
            statePath: paths?.stateFile ?? launchOptions.effectiveDataDirectoryURL().appendingPathComponent("state.json").path,
            ipcPath: paths?.controlEndpoint ?? "",
            agentIpcPath: paths?.agentEndpoint ?? "",
            memoryRssBytes: Self.currentResidentMemoryBytes(),
            rustCore: abiText
        )
    }

    private func buildCanonicalPermissionsSnapshot() -> MacCanonicalPermissionsSnapshot {
        let snap = state.permissionSnapshot
        let bleLabel: String
        let bleAuthorized: Bool
        switch snap.bluetooth {
        case .allowed:
            bleLabel = "authorized"
            bleAuthorized = true
        case .denied:
            bleLabel = "denied"
            bleAuthorized = false
        case .notDetermined:
            bleLabel = "not_determined"
            bleAuthorized = false
        case .restricted:
            bleLabel = "restricted"
            bleAuthorized = false
        }
        let netLabel: String
        switch snap.localNetwork {
        case .granted: netLabel = "granted"
        case .blocked: netLabel = "blocked"
        case .checking: netLabel = "checking"
        }
        return MacCanonicalPermissionsSnapshot(
            accessibility: snap.accessibility,
            mediaKeyTapActive: state.volumeTapActive,
            bluetooth: bleLabel,
            bluetoothAuthorized: bleAuthorized,
            localNetwork: netLabel,
            firewallAllowed: true,
            launchAtLogin: state.launchAtLoginEnabled,
            launchAtLoginRequiresApproval: state.launchAtLoginStatus.requiresApproval
        )
    }

    // MARK: - Domain 2: UI Session Status & Directives

    func uiStatus() -> MacUiStatusSnapshot {
        if let bridge = controlBridge,
           let data = bridge.uiStatusJson(),
           let decoded = try? JSONDecoder().decode(MacUiStatusSnapshot.self, from: data) {
            return decoded
        }
        return MacUiStatusSnapshot()
    }

    func launchUi(
        action: String?,
        surface: String?,
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        if let onLaunchUiRequested {
            return onLaunchUiRequested(action, surface, params)
        }
        switch MacUiHelperLauncher.launchUiHelper(
            configDir: launchOptions.configDir,
            surface: surface,
            background: false
        ) {
        case .success(let url):
            return .success(.object([
                "launched": .bool(true),
                "helper_path": .string(url.path),
                "surface": surface.map { .string($0) } ?? .null,
            ]))
        case .failure(let err):
            return .failure(err)
        }
    }

    func sendUiDirective(
        action: String,
        params: [String: AnyCodableValue]
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let bridge = controlBridge else {
            return .failure(.guiNotConnected("MiDisplayUI is not connected"))
        }
        let paramsData = (try? JSONEncoder().encode(AnyCodableValue.object(params))) ?? Data("{}".utf8)
        let outcome = bridge.sendUiDirective(action: action, paramsJson: paramsData)
        if outcome.status == Int32(MD_OK.rawValue),
           let data = outcome.data,
           let decoded = try? JSONDecoder().decode(AnyCodableValue.self, from: data) {
            return .success(decoded)
        }
        if outcome.status == Int32(MD_ERR_NOT_INITIALIZED.rawValue) {
            return .failure(.guiNotConnected("MiDisplayUI is not connected; start MiDisplayUI or pass --launch-ui"))
        }
        return .failure(.invalidParams("Failed to deliver UI directive '\(action)' (status=\(outcome.status))"))
    }

    // MARK: - Domain 3: Rich Displays Snapshot + Extended DDC / ADB / BLE / Handoff Ops

    private func buildRichDisplaySnapshots() -> ([MacDisplaySnapshot], Bool) {
        var aliases: [String: String] = [:]
        var portMaps: [String: [String: Int]] = [:]
        if let bridge = controlBridge,
           let cfgData = bridge.configGetJson(key: "displays"),
           let displaysObj = try? JSONDecoder().decode([String: AnyCodableValue].self, from: cfgData) {
            if let aliasObj = displaysObj["aliases"]?.objectValue {
                for (k, v) in aliasObj {
                    if let s = v.stringValue, !s.isEmpty { aliases[k] = s }
                }
            }
            if let overrideObj = displaysObj["port_host_overrides"]?.objectValue {
                for (dispKey, innerVal) in overrideObj {
                    guard let innerObj = innerVal.objectValue else { continue }
                    var encoded: [String: Int] = [:]
                    for (portCode, hostVal) in innerObj {
                        switch hostVal.stringValue?.lowercased() {
                        case "mac": encoded[portCode] = 1
                        case "win": encoded[portCode] = 0
                        default: break
                        }
                    }
                    if !encoded.isEmpty { portMaps[dispKey] = encoded }
                }
            }
        }
        let cursorId = cursorDisplayId()
        let selId = selectedDisplayId()

        let physical = state.systemDisplays.filter(\.isPhysical).sorted { a, b in
            if a.isBuiltin != b.isBuiltin { return !a.isBuiltin }
            if a.bounds.minX != b.bounds.minX { return a.bounds.minX < b.bounds.minX }
            return a.id < b.id
        }
        let virtuals = state.systemDisplays.filter { !$0.isPhysical }
        let offlineSmarts = state.offlineControllers
        let overflow = (physical.count + virtuals.count + offlineSmarts.count) > 16

        let takenAddresses = Set(state.controllers.compactMap { $0.profile.adb.normalizedAddress })
        let freeAddresses = Set((state.discoveredAdbDevices + state.lanDiscoveredAddresses).compactMap { Config.normalize($0) })
            .subtracting(takenAddresses)
            .sorted()
        let discoveredAddressChoices = freeAddresses.prefix(32).map {
            MacDisplayChoiceSnapshot(id: $0, label: $0)
        }
        let discoveredBleChoices = state.discoveredBleMonitors.prefix(24).map { dev in
            MacDisplayChoiceSnapshot(
                id: dev.deviceId ?? dev.id,
                label: "\(dev.name) · \(dev.deviceId ?? "蓝牙") · \(dev.rssi) dBm"
            )
        }

        var rows: [MacDisplaySnapshot] = []
        for disp in physical.prefix(16) {
            let stableId = MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
            let legacyToken = disp.displayUUID ?? disp.stableSettingsKey
            let smart = state.resolvedMonitor(for: disp.id)
            let ext = state.externalController(forDisplayId: disp.id)
            let off = state.displayManager.isTrackedDisabled(disp.id) || !disp.isActive
            let savedPortMap = portMaps[legacyToken] ?? portMaps[stableId] ?? [:]

            let endpointKey = PhysicalTopologyConfig.endpointKey(hostId: hostId, displayKey: disp.stableSettingsKey)
            let sharedName = disp.isBuiltin ? nil : state.peerLink.physicalTopology.sharedName(forEndpoint: endpointKey)
            let alias = sharedName ?? aliases[legacyToken] ?? aliases[stableId]
            let customName = alias
                ?? smart?.profile.customName
                ?? (ext.flatMap { $0.settings.customName.isEmpty ? nil : $0.settings.customName })
            let name = customName ?? ext?.displayName ?? state.resolvedDisplayName(for: disp)

            let kind: String = disp.isBuiltin ? "builtin" : ((disp.isSmartMonitor || smart != nil) ? "smart" : "external")
            var channel = "unavailable"
            var brightness: Int32?
            var contrast: Int32?
            var activeInput: UInt32?
            var supportsInput = false
            var ports: [MacDisplayPortSnapshot] = []
            var statusText = ""
            var pictureMode: String?
            var hdr = false
            var dimmingLevel: String?
            var probing = false
            var ddcTools: MacDisplayDdcToolsSnapshot?
            var smartTools: MacDisplaySmartToolsSnapshot?

            if disp.isBuiltin {
                channel = "builtin"
                if !off, let val = state.builtinBrightnessByDisplayId[disp.id] {
                    brightness = Int32(min(100, max(0, val)))
                }
            } else if disp.isSmartMonitor || smart != nil {
                if let smart {
                    let hasBle = smart.profile.bluetooth.enabled && smart.profile.bluetooth.hasPairedCredentials
                    let hasAdb = smart.profile.adb.enabled && smart.profile.adb.normalizedAddress != nil
                    channel = (hasBle && hasAdb) ? "ble+adb" : (hasBle ? "ble" : (hasAdb ? "adb" : "smart"))
                    if smart.online {
                        brightness = Int32(min(100, max(0, Int(smart.backlight.rounded()))))
                    }
                    activeInput = smart.currentSource.map { UInt32(max(0, $0)) }
                    supportsInput = smart.online
                    statusText = smart.statusSummary
                    pictureMode = smart.pictureMode?.rawValue
                    hdr = smart.isHdr
                    if let d = smart.localDimming {
                        switch d {
                        case .off: dimmingLevel = "off"
                        case .low: dimmingLevel = "low"
                        case .medium: dimmingLevel = "medium"
                        case .high: dimmingLevel = "high"
                        }
                    }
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
                        ports.append(MacDisplayPortSnapshot(
                            code: UInt32(item.id),
                            opcode: 0,
                            label: item.name,
                            host: hostLabel,
                            active: smart.currentSource == item.id,
                            detected: true
                        ))
                    }
                } else if let ext {
                    probing = ext.isProbing
                    statusText = ext.isProbing ? "正在检测…" : "未配对 · " + ext.statusSummary
                }
                let paired = smart?.profile.bluetooth.hasPairedCredentials ?? false
                smartTools = MacDisplaySmartToolsSnapshot(
                    adbEnabled: smart?.profile.adb.enabled ?? false,
                    adbAddress: smart?.profile.adb.normalizedAddress ?? "",
                    adbScanning: state.isScanningLan,
                    adbAvailable: state.canProvisionBluetooth,
                    discoveredAddresses: discoveredAddressChoices,
                    bleEnabled: smart?.profile.bluetooth.enabled ?? false,
                    blePaired: paired,
                    hasBleToken: paired,
                    bleDeviceId: paired ? (smart?.profile.bluetooth.deviceId ?? "") : "",
                    bleSearching: state.isScanningBle,
                    bleRepairAvailable: smart.map { state.canRepairBluetoothAuthViaAdb(for: $0) } ?? false,
                    discoveredBleDevices: discoveredBleChoices,
                    busy: false,
                    feedback: toolFeedbackByDisplayId[stableId] ?? ""
                )
            } else if let ext {
                probing = ext.isProbing
                statusText = ext.isProbing ? "正在检测…" : ext.displayName
                switch ext.controlTier {
                case .builtinDisplayServices: channel = "native"
                case .hardwareDdc: channel = ext.capabilities.isBrightnessReadable ? "ddc" : "ddc_blind"
                case .softwareGamma: channel = "gamma"
                case .alphaOverlay: channel = "alpha"
                case .smartMonitor: channel = "smart"
                }
                if ext.hasProbedOnce && !off {
                    brightness = Int32(min(100, max(0, Int(ext.brightness.rounded()))))
                }
                if ext.supportsContrast {
                    contrast = Int32(min(100, max(0, Int(ext.contrast.rounded()))))
                }
                if ext.controlTier == .hardwareDdc && ext.capabilities.supportsInputSwitch {
                    activeInput = ext.currentInputSpec.map { (UInt32($0.vcpOpcode) << 16) | UInt32($0.value) }
                    let peerMatch = state.peerLink.peerMatch(forDisplayKey: ext.displayKey)
                    supportsInput = disp.isActive || peerMatch != nil
                    ports = ext.inputOptions.prefix(32).map { opt in
                        let packed = (UInt32(opt.spec.vcpOpcode) << 16) | UInt32(opt.spec.value)
                        let overridden = savedPortMap[String(packed)] ?? savedPortMap[String(opt.code)]
                        let hostLabel: String
                        if let overridden {
                            hostLabel = overridden == 1 ? "mac" : (overridden == 0 ? "win" : "auto")
                        } else if opt.isAnchoredLocal {
                            hostLabel = "mac"
                        } else if opt.spec.isStandardInputVcp && peerMatch?.peerAnchoredVcp60 == opt.code {
                            hostLabel = "win"
                        } else {
                            hostLabel = "auto"
                        }
                        return MacDisplayPortSnapshot(
                            code: UInt32(opt.code),
                            opcode: opt.spec.vcpOpcode,
                            label: opt.label,
                            host: hostLabel,
                            active: ext.currentInputSpec == opt.spec,
                            detected: true
                        )
                    }
                }
                let caps = ext.capabilities
                let capText = [
                    caps.supportsBrightness ? (caps.isBlindWriteBrightness ? "亮度仅写" : "亮度") : nil,
                    ext.supportsContrast ? "对比度" : nil,
                    caps.supportsVolume ? "音量" : nil,
                    caps.supportsInputSwitch ? "切源" : nil,
                ].compactMap { $0 }.joined(separator: " · ")
                let backendName = ext.settings.forceAlphaOverlay ? "alpha" : (ext.settings.forceSoftwareGamma ? "gamma" : "auto")
                ddcTools = MacDisplayDdcToolsSnapshot(
                    backend: backendName,
                    backendLabel: ext.statusSummary,
                    capabilities: capText,
                    manualDiagonalInches: state.manualDiagonalInches(forDisplayKey: ext.displayKey),
                    gammaForced: ext.settings.forceSoftwareGamma,
                    alphaForced: ext.settings.forceAlphaOverlay,
                    peerPullAvailable: state.peerLink.isConnected && state.peerLink.peerMatch(forDisplayKey: ext.displayKey) != nil,
                    customPorts: ext.backendKind == .ddc ? ext.inputOptions.prefix(64).map {
                        MacDisplayChoiceSnapshot(
                            id: $0.spec.displayCodeString,
                            label: $0.label,
                            opcode: $0.spec.vcpOpcode,
                            code: $0.spec.value,
                            anchoredLocal: $0.isAnchoredLocal
                        )
                    } : [],
                    learnCandidates: ext.backendKind == .ddc ? ext.inputLearningCandidates.prefix(64).map {
                        MacDisplayChoiceSnapshot(
                            id: $0.spec.displayCodeString,
                            label: $0.suggestedLabel,
                            opcode: $0.spec.vcpOpcode,
                            code: $0.spec.value,
                            anchoredLocal: false
                        )
                    } : [],
                    feedback: toolFeedbackByDisplayId[stableId] ?? ""
                )
            }

            let cgMode = CGDisplayCopyDisplayMode(disp.id)
            let isLive = disp.isPhysical && disp.isActive && disp.isOnline && !off
            var curatedModes: [MacDisplayModeSnapshot] = []
            if isLive {
                for opt in state.displayManager.enumerateCuratedDisplayModes(for: disp.id) {
                    let suffix = opt.hidpi ? "@hidpi" : ""
                    let rates = opt.rates.compactMap { UInt16(exactly: $0) }
                    curatedModes.append(MacDisplayModeSnapshot(
                        id: "\(opt.w)x\(opt.h)\(suffix)",
                        width: UInt32(max(0, opt.w)),
                        height: UInt32(max(0, opt.h)),
                        pixelWidth: UInt32(max(0, opt.pxW)),
                        pixelHeight: UInt32(max(0, opt.pxH)),
                        hidpi: opt.hidpi,
                        ratesHz: rates,
                        active: opt.active
                    ))
                }
            }
            let phaseText = state.isPreparingTopologyRebuild ? "正在准备重建…" : state.topologyRebuildPhase.statusText

            rows.append(MacDisplaySnapshot(
                id: stableId,
                smartId: smart.map { MacStableIds.smartMonitorId($0.id) },
                name: name,
                alias: alias,
                kind: kind,
                isBuiltin: disp.isBuiltin,
                isPhysical: disp.isPhysical,
                isMain: disp.isMain,
                isSmart: disp.isSmartMonitor || smart != nil,
                isDdc: !disp.isBuiltin && !(disp.isSmartMonitor || smart != nil) && ext != nil,
                isOnline: smart?.online ?? disp.isOnline,
                isConnected: smart?.online ?? disp.isActive,
                isOff: off,
                canTurnOff: state.canDisableSystemDisplay(disp.id),
                isSelected: selId == stableId || (smart != nil && selId == MacStableIds.smartMonitorId(smart!.id)),
                isCursor: cursorId == stableId,
                width: UInt32(max(0, cgMode?.pixelWidth ?? disp.width)),
                height: UInt32(max(0, cgMode?.pixelHeight ?? disp.height)),
                refreshRateHz: UInt32(max(0, disp.refreshRateHz ?? 0)),
                mmW: UInt32(max(0, Int(disp.widthMm.rounded()))),
                mmH: UInt32(max(0, Int(disp.heightMm.rounded()))),
                channel: channel,
                brightness: brightness,
                contrast: contrast,
                activeInputCode: activeInput,
                supportsInputSwitch: supportsInput,
                rotationDegrees: UInt16(max(0, disp.normalizedRotation)),
                canRotate: isLive && !disp.isBuiltin && state.displayManager.canRotateDisplay(disp.id),
                statusText: statusText,
                phaseText: phaseText,
                pictureMode: pictureMode,
                hdr: hdr,
                dimmingLevel: dimmingLevel,
                probing: probing,
                syncInput: state.syncInputSwitchInPanel,
                multiDisplaySyncAvailable: state.canSyncSwitchAllDisplays,
                canSwap: state.canSwapMonitorDisplayBindings,
                canRebuild: state.showTopologyRebuildControl && !state.isTopologyRebuildBusy,
                ports: ports,
                modes: curatedModes,
                ddc: ddcTools,
                smart: smartTools
            ))
        }

        for virt in virtuals where rows.count < 16 {
            let vid = "disp:virtual:\(virt.id)"
            rows.append(MacDisplaySnapshot(
                id: vid,
                smartId: nil,
                name: String(virt.name.prefix(256)),
                alias: nil,
                kind: "virtual",
                isBuiltin: false,
                isPhysical: false,
                isMain: virt.isMain,
                isSmart: false,
                isDdc: false,
                isOnline: virt.isOnline,
                isConnected: virt.isActive,
                isOff: false,
                canTurnOff: false,
                isSelected: false,
                isCursor: false,
                width: UInt32(max(0, virt.width)),
                height: UInt32(max(0, virt.height)),
                refreshRateHz: UInt32(max(0, virt.refreshRateHz ?? 0)),
                mmW: 0,
                mmH: 0,
                channel: virt.isAirPlay ? "airplay" : "virtual",
                brightness: nil,
                contrast: nil,
                activeInputCode: nil,
                supportsInputSwitch: false,
                rotationDegrees: 0,
                canRotate: false,
                statusText: "",
                phaseText: "",
                pictureMode: nil,
                hdr: false,
                dimmingLevel: nil,
                probing: false,
                syncInput: state.syncInputSwitchInPanel,
                multiDisplaySyncAvailable: state.canSyncSwitchAllDisplays,
                canSwap: state.canSwapMonitorDisplayBindings,
                canRebuild: false,
                ports: [],
                modes: [],
                ddc: nil,
                smart: nil
            ))
        }

        for offline in offlineSmarts where rows.count < 16 {
            let sid = MacStableIds.smartMonitorId(offline.id)
            let paired = offline.profile.bluetooth.hasPairedCredentials
            rows.append(MacDisplaySnapshot(
                id: sid,
                smartId: sid,
                name: state.resolvedMonitorName(for: offline),
                alias: offline.profile.customName,
                kind: "offline",
                isBuiltin: false,
                isPhysical: false,
                isMain: false,
                isSmart: true,
                isDdc: false,
                isOnline: offline.online,
                isConnected: offline.online,
                isOff: true,
                canTurnOff: false,
                isSelected: selId == sid,
                isCursor: false,
                width: 0,
                height: 0,
                refreshRateHz: 0,
                mmW: 0,
                mmH: 0,
                channel: "smart_offline",
                brightness: offline.online ? Int32(min(100, max(0, Int(offline.backlight.rounded())))) : nil,
                contrast: nil,
                activeInputCode: offline.currentSource.map { UInt32(max(0, $0)) },
                supportsInputSwitch: offline.online,
                rotationDegrees: 0,
                canRotate: false,
                statusText: offline.statusSummary,
                phaseText: "",
                pictureMode: offline.pictureMode?.rawValue,
                hdr: offline.isHdr,
                dimmingLevel: nil,
                probing: false,
                syncInput: state.syncInputSwitchInPanel,
                multiDisplaySyncAvailable: state.canSyncSwitchAllDisplays,
                canSwap: state.canSwapMonitorDisplayBindings,
                canRebuild: false,
                ports: offline.availableSourceItems.filter { $0.id > 0 }.map {
                    MacDisplayPortSnapshot(code: UInt32($0.id), opcode: 0, label: $0.name, host: "auto", active: offline.currentSource == $0.id, detected: true)
                },
                modes: [],
                ddc: nil,
                smart: MacDisplaySmartToolsSnapshot(
                    adbEnabled: offline.profile.adb.enabled,
                    adbAddress: offline.profile.adb.normalizedAddress ?? "",
                    adbScanning: state.isScanningLan,
                    adbAvailable: state.canProvisionBluetooth,
                    discoveredAddresses: discoveredAddressChoices,
                    bleEnabled: offline.profile.bluetooth.enabled,
                    blePaired: paired,
                    hasBleToken: paired,
                    bleDeviceId: paired ? (offline.profile.bluetooth.deviceId ?? "") : "",
                    bleSearching: state.isScanningBle,
                    bleRepairAvailable: state.canRepairBluetoothAuthViaAdb(for: offline),
                    discoveredBleDevices: discoveredBleChoices,
                    busy: false,
                    feedback: toolFeedbackByDisplayId[sid] ?? ""
                )
            ))
        }

        return (rows, overflow)
    }

    private func buildHardwareHandoffSnapshot() -> MacHardwareHandoffSnapshot {
        let handoff = state.peerLink.handoff
        let offer = state.peerLink.rebuildOffer
        let panels = handoff.panels.map { panel in
            MacHardwarePanelSnapshot(
                id: "handoff:\(panel.key)",
                name: panel.name,
                inputCode: panel.source,
                online: panel.online,
                ports: panel.inputs,
                rebuildPorts: offer.ports[panel.key] ?? []
            )
        }
        return MacHardwareHandoffSnapshot(
            panels: panels,
            busy: handoff.transaction != nil,
            cancelId: handoff.cancelId > 0 ? String(handoff.cancelId) : nil,
            status: handoff.status,
            rebuildSupported: offer.supported,
            rebuildHint: offer.hint
        )
    }

    func identifyDisplaysBatch(targets: [(id: String, number: Int, name: String)]) -> Result<AnyCodableValue, MacControlRpcError> {
        let active = state.systemDisplays.filter { $0.isPhysical && $0.isActive }
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: active.count)
        var titles: [CGDirectDisplayID: String] = [:]
        var peerTargets: [(monitor: ResolvedPhysicalMonitor, number: Int, name: String)] = []

        for item in targets {
            if let disp = findSystemDisplay(byStableId: item.id),
               active.contains(where: { $0.id == disp.id }) {
                titles[disp.id] = "#\(item.number) \(item.name)"
            }
            if let mon = findTopologyMonitor(byId: item.id, in: resolved),
               !mon.builtin,
               state.peerLink.participatesInDisplayIdentify(mon) {
                peerTargets.append((mon, item.number, item.name))
            }
        }
        let relayed = state.peerLink.sendDisplayIdentify(peerTargets)
        state.showDisplayIdentifiers(titles)
        return .success(.object([
            "local_count": .int(Int64(titles.count)),
            "relayed_count": .int(Int64(relayed.count)),
        ]))
    }

    func setDisplayModeByString(targetId: String, modeId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let trimmed = modeId.trimmingCharacters(in: .whitespacesAndNewlines)
        if let numeric = UInt32(trimmed) {
            return setDisplayMode(targetId: targetId, modeId: numeric, width: nil, height: nil, hidpi: nil)
        }
        // Parse "<W>x<H>[@hidpi|@1x]"
        let parts = trimmed.lowercased().split(separator: "@", maxSplits: 1)
        let dims = parts[0].split(separator: "x")
        if dims.count == 2, let w = Int(dims[0]), let h = Int(dims[1]), w > 0, h > 0 {
            let hidpi: Bool
            if parts.count == 2 {
                hidpi = (parts[1] == "hidpi" || parts[1] == "2x")
            } else {
                hidpi = true
            }
            return setDisplayMode(targetId: targetId, modeId: nil, width: w, height: h, hidpi: hidpi)
        }
        return .failure(.invalidParams("Invalid display mode specification: '\(modeId)'"))
    }

    func handoffCancel(cancelId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let token: UInt32
        if let cancelId, !cancelId.isEmpty {
            guard let parsed = UInt32(cancelId) else {
                return .failure(.invalidParams("Invalid cancel_id '\(cancelId)'"))
            }
            token = parsed
        } else {
            token = state.peerLink.handoff.cancelId
        }
        guard token > 0 else {
            return .failure(.conflict("No active hardware handoff transaction to cancel"))
        }
        let ok = state.peerLink.cancelHardwareInput(token)
        guard ok else {
            return .failure(.conflict("Hardware handoff cancel rejected for id \(token)"))
        }
        return .success(.object(["cancelled": .bool(true), "cancel_id": .string(String(token))]))
    }

    private func requireExternalController(for targetId: String) -> Result<ExternalDisplayController, MacControlRpcError> {
        guard let disp = findSystemDisplay(byStableId: targetId),
              let ext = state.externalController(forDisplayId: disp.id) else {
            return .failure(.notFound("External DDC display '\(targetId)' not found"))
        }
        return .success(ext)
    }

    private func parseDdcSpec(raw: String, explicitOpcode: UInt8?) -> DdcInputPortSpec? {
        if let spec = DdcInputPortSpec.parse(raw) {
            if let explicitOpcode {
                return DdcInputPortSpec(vcpOpcode: explicitOpcode, value: spec.value)
            }
            return spec
        }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.lowercased().hasPrefix("0x"),
           let val = UInt16(trimmed.dropFirst(2), radix: 16), val > 0 {
            return DdcInputPortSpec(vcpOpcode: explicitOpcode ?? DdcVcpCode.inputSource, value: val)
        }
        if let val = UInt16(trimmed), val > 0 {
            return DdcInputPortSpec(vcpOpcode: explicitOpcode ?? DdcVcpCode.inputSource, value: val)
        }
        return nil
    }

    func ddcPortAdd(targetId: String, opcode: UInt8, code: UInt16, label: String) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            let spec = DdcInputPortSpec(vcpOpcode: opcode, value: code)
            ext.addOrUpdateCustomInputPort(spec: spec, label: label)
            return .success(.object([
                "display_id": .string(targetId),
                "port": .string(spec.displayCodeString),
                "label": .string(label),
            ]))
        }
    }

    func ddcPortEdit(
        targetId: String,
        port: String,
        opcode: UInt8?,
        code: UInt16?,
        label: String?
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            let existing = ext.inputOptions.first { opt in
                opt.spec.displayCodeString.caseInsensitiveCompare(port) == .orderedSame
                    || String(opt.code) == port
                    || opt.label.caseInsensitiveCompare(port) == .orderedSame
            }
            let targetSpec: DdcInputPortSpec
            if let code, code > 0 {
                targetSpec = DdcInputPortSpec(vcpOpcode: opcode ?? existing?.spec.vcpOpcode ?? DdcVcpCode.inputSource, value: code)
            } else if let existing {
                targetSpec = DdcInputPortSpec(vcpOpcode: opcode ?? existing.spec.vcpOpcode, value: existing.spec.value)
            } else if let parsed = parseDdcSpec(raw: port, explicitOpcode: opcode) {
                targetSpec = parsed
            } else {
                return .failure(.notFound("DDC port '\(port)' not found on '\(targetId)'"))
            }
            let nextLabel = (label?.isEmpty == false ? label! : existing?.label) ?? targetSpec.displayCodeString
            ext.addOrUpdateCustomInputPort(spec: targetSpec, label: nextLabel)
            return .success(.object([
                "display_id": .string(targetId),
                "port": .string(targetSpec.displayCodeString),
                "label": .string(nextLabel),
            ]))
        }
    }

    func ddcPortRemove(targetId: String, port: String) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            guard let opt = ext.inputOptions.first(where: {
                $0.spec.displayCodeString.caseInsensitiveCompare(port) == .orderedSame
                    || String($0.code) == port
                    || $0.label.caseInsensitiveCompare(port) == .orderedSame
            }) else {
                return .failure(.notFound("DDC port '\(port)' not found on '\(targetId)'"))
            }
            guard !opt.isAnchoredLocal else {
                return .failure(.conflict("Cannot remove the local anchored input port"))
            }
            ext.removeInputPort(spec: opt.spec)
            return .success(.object(["removed": .bool(true), "port": .string(opt.spec.displayCodeString)]))
        }
    }

    func ddcPortReset(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            ext.resetInputPortsToDefault()
            return .success(.object(["reset": .bool(true), "display_id": .string(targetId)]))
        }
    }

    func ddcLearn(targetId: String, candidate: String, opcode: UInt8?) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            let matched = ext.inputLearningCandidates.first {
                $0.spec.displayCodeString.caseInsensitiveCompare(candidate) == .orderedSame
                    || $0.hexCodeString.caseInsensitiveCompare(candidate) == .orderedSame
                    || String($0.spec.value) == candidate
            }
            guard let spec = matched?.spec ?? parseDdcSpec(raw: candidate, explicitOpcode: opcode) else {
                return .failure(.invalidParams("Unknown DDC learning candidate '\(candidate)'"))
            }
            state.switchExternalDisplayInput(ext, to: spec)
            return .success(.object(["display_id": .string(targetId), "candidate": .string(spec.displayCodeString)]))
        }
    }

    func ddcSavePort(targetId: String, candidate: String, opcode: UInt8?, label: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            let matched = ext.inputLearningCandidates.first {
                $0.spec.displayCodeString.caseInsensitiveCompare(candidate) == .orderedSame
                    || $0.hexCodeString.caseInsensitiveCompare(candidate) == .orderedSame
                    || String($0.spec.value) == candidate
            }
            guard let spec = matched?.spec ?? parseDdcSpec(raw: candidate, explicitOpcode: opcode) else {
                return .failure(.invalidParams("Unknown DDC port candidate '\(candidate)'"))
            }
            let effectiveLabel = (label?.isEmpty == false ? label! : matched?.suggestedLabel) ?? spec.displayCodeString
            ext.addOrUpdateCustomInputPort(spec: spec, label: effectiveLabel)
            return .success(.object([
                "display_id": .string(targetId),
                "port": .string(spec.displayCodeString),
                "label": .string(effectiveLabel),
            ]))
        }
    }

    func ddcPull(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        requireExternalController(for: targetId).flatMap { ext in
            guard state.peerLink.isConnected,
                  let match = state.peerLink.peerMatch(forDisplayKey: ext.displayKey) else {
                return .failure(.peerUnavailable("No connected peer match available to pull '\(targetId)'"))
            }
            state.pullBackDdcMonitorFromPeer(match)
            return .success(.object(["pulled": .bool(true), "display_id": .string(targetId)]))
        }
    }

    func smartScan(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.refreshAdbDevices()
        if !state.isScanningLan {
            state.scanLanForAdbMonitors()
        }
        return .success(.object([
            "scanning": .bool(true),
            "discovered_adb": .array(state.discoveredAdbDevices.map { .string($0) }),
            "discovered_lan": .array(state.lanDiscoveredAddresses.map { .string($0) }),
        ]))
    }

    private func validateNormalizedAdbAddress(_ raw: String, excluding monitorId: UUID?) -> Result<String, MacControlRpcError> {
        guard let target = Config.normalize(raw),
              target.range(of: "^[A-Za-z0-9][A-Za-z0-9.-]*:[0-9]{1,5}$", options: .regularExpression) != nil,
              let portStr = target.split(separator: ":").last,
              let port = UInt16(portStr), port > 0 else {
            return .failure(.invalidParams("Invalid ADB address '\(raw)'"))
        }
        if state.controllers.contains(where: { $0.id != monitorId && $0.profile.adb.normalizedAddress == target }) {
            return .failure(.conflict("ADB address '\(target)' is already bound to another monitor"))
        }
        return .success(target)
    }

    func adbSetAddress(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let smart = findSmartController(byStableId: targetId)
        let disp = findSystemDisplay(byStableId: targetId)
        guard smart != nil || disp?.isSmartMonitor == true else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        return validateNormalizedAdbAddress(address, excluding: smart?.id).map { normalized in
            if let smart {
                var p = smart.profile
                p.adb = AdbConfig(enabled: true, address: normalized)
                state.updateMonitor(p)
            } else if let disp {
                state.upsertProfile(for: disp) { $0.adb = AdbConfig(enabled: true, address: normalized) }
            }
            return .object(["display_id": .string(targetId), "address": .string(normalized)])
        }
    }

    func adbTest(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId),
              let address = smart.profile.adb.normalizedAddress else {
            return .failure(.notFound("No configured ADB address for '\(targetId)'"))
        }
        let probe = Adb.probeDetailed(address: address)
        if probe.online {
            state.permissionManager.reportLocalNetworkGranted()
        } else if probe.needsLocalNetworkPermission {
            state.permissionManager.reportLocalNetworkBlocked()
        }
        return .success(.object([
            "display_id": .string(targetId),
            "address": .string(address),
            "online": .bool(probe.online),
            "needs_local_network_permission": .bool(probe.needsLocalNetworkPermission),
            "detail": .string(probe.errorDetail ?? ""),
        ]))
    }

    func adbBind(targetId: String, address: String) -> Result<AnyCodableValue, MacControlRpcError> {
        adbSetAddress(targetId: targetId, address: address)
    }

    func adbMove(fromTargetId: String, toTargetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let srcDisp = findSystemDisplay(byStableId: fromTargetId), srcDisp.isSmartMonitor,
              let dstDisp = findSystemDisplay(byStableId: toTargetId), dstDisp.isSmartMonitor,
              let srcIp = state.resolvedMonitor(for: srcDisp.id)?.profile.adb.normalizedAddress else {
            return .failure(.notFound("Source or target smart display binding not found"))
        }
        let dstIp = state.resolvedMonitor(for: dstDisp.id)?.profile.adb.normalizedAddress
        state.persistScreenIpDrop(sourceDisplay: srcDisp, targetDisplay: dstDisp, sourceIp: srcIp, targetIp: dstIp)
        return .success(.object([
            "moved": .bool(true),
            "from_target": .string(fromTargetId),
            "to_target": .string(toTargetId),
        ]))
    }

    func adbUnbind(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        if let disp = findSystemDisplay(byStableId: targetId) {
            state.unbindScreenIp(for: disp)
            return .success(.object(["unbound": .bool(true), "display_id": .string(targetId)]))
        }
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        var p = smart.profile
        p.adb = AdbConfig(enabled: false, address: "")
        state.updateMonitor(p)
        return .success(.object(["unbound": .bool(true), "display_id": .string(targetId)]))
    }

    func adbSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        if enabled && smart.profile.adb.normalizedAddress == nil {
            return .failure(.conflict("Cannot enable ADB without a configured address"))
        }
        var p = smart.profile
        p.adb.enabled = enabled
        state.updateMonitor(p)
        return .success(.object(["display_id": .string(targetId), "adb_enabled": .bool(enabled)]))
    }

    func adbRestart(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.restartAdbServerAndRefresh()
        return .success(.object(["restarting": .bool(true)]))
    }

    func bleDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.startBleDiscovery()
        return .success(.object(["discovering": .bool(true)]))
    }

    func bleStopDiscover(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.stopBleDiscovery()
        return .success(.object(["discovering": .bool(false)]))
    }

    func blePair(
        targetId: String,
        deviceId: String,
        tokenSecret: String?,
        hasToken: Bool,
        dryRun: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let smart = findSmartController(byStableId: targetId)
        let disp = findSystemDisplay(byStableId: targetId)
        guard smart != nil || disp?.isSmartMonitor == true else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        if dryRun {
            return .success(.object([
                "dry_run": .bool(true),
                "display_id": .string(targetId),
                "device_id": .string(deviceId),
                "has_token": .bool(hasToken),
            ]))
        }
        guard let tokenSecret, !tokenSecret.isEmpty,
              (try? BleProtocol.Command.auth(tokenSecret).encode()) != nil else {
            return .failure(.invalidParams("Invalid BLE pairing token"))
        }
        let matchedPeripheral = state.discoveredBleMonitors.first { $0.deviceId == deviceId }?.peripheralUUID
        if let smart {
            var p = smart.profile
            p.bluetooth = BluetoothConfig(enabled: true, token: tokenSecret, deviceId: deviceId, peripheralUUID: matchedPeripheral)
            state.updateMonitor(p)
        } else if let disp {
            state.upsertProfile(for: disp) {
                $0.bluetooth = BluetoothConfig(enabled: true, token: tokenSecret, deviceId: deviceId, peripheralUUID: matchedPeripheral)
            }
        }
        state.stopBleDiscovery()
        syncSmartMonitorSecretsToControlBridge()
        // SECURITY (§4.3): NEVER echo token_secret!
        return .success(.object([
            "paired": .bool(true),
            "display_id": .string(targetId),
            "device_id": .string(deviceId),
            "has_token": .bool(true),
        ]))
    }

    func bleDeploy(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId),
              let address = smart.profile.adb.normalizedAddress else {
            return .failure(.notFound("Smart monitor '\(targetId)' has no configured ADB address"))
        }
        guard state.canProvisionBluetooth else {
            return .failure(.hardwareFailed("Bundled ADB/APK provisioning is unavailable"))
        }
        let monitorId = smart.id
        state.provisionBluetooth(
            address: address,
            existingToken: smart.profile.bluetooth.hasPairedCredentials ? smart.profile.bluetooth.token : nil,
            progress: { [weak self] step in
                self?.toolFeedbackByDisplayId[targetId] = step
            }
        ) { [weak self] result in
            guard let self else { return }
            switch result {
            case .success(let pair):
                if let current = self.state.controllers.first(where: { $0.id == monitorId }) {
                    var p = current.profile
                    p.bluetooth = BluetoothConfig(enabled: true, token: pair.token, deviceId: pair.deviceId, peripheralUUID: nil)
                    self.state.updateMonitor(p)
                    self.syncSmartMonitorSecretsToControlBridge()
                }
                self.toolFeedbackByDisplayId[targetId] = "蓝牙已配置"
            case .failure:
                self.toolFeedbackByDisplayId[targetId] = "配置失败，请检查 ADB 和设备授权"
            }
        }
        return .success(.object(["deploying": .bool(true), "display_id": .string(targetId)]))
    }

    func bleRepair(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        guard state.canRepairBluetoothAuthViaAdb(for: smart),
              !state.isRepairingBluetoothAuth(for: smart.id) else {
            return .failure(.conflict("BLE auth repair is unavailable or already running for '\(targetId)'"))
        }
        state.repairBluetoothAuthViaAdb(for: smart) { [weak self] result in
            switch result {
            case .success:
                self?.toolFeedbackByDisplayId[targetId] = "已同步蓝牙配对"
                self?.syncSmartMonitorSecretsToControlBridge()
            case .failure:
                self?.toolFeedbackByDisplayId[targetId] = "修复失败，请检查 ADB 连接"
            }
        }
        return .success(.object(["repairing": .bool(true), "display_id": .string(targetId)]))
    }

    func bleSetEnabled(targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart display '\(targetId)' not found"))
        }
        if enabled && !smart.profile.bluetooth.hasPairedCredentials {
            return .failure(.conflict("Cannot enable BLE before pairing credentials are stored"))
        }
        var p = smart.profile
        p.bluetooth.enabled = enabled
        state.updateMonitor(p)
        return .success(.object(["display_id": .string(targetId), "ble_enabled": .bool(enabled)]))
    }

    func smartForget(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let smart = findSmartController(byStableId: targetId) else {
            return .failure(.notFound("Smart monitor profile '\(targetId)' not found"))
        }
        state.removeMonitor(id: smart.id)
        syncSmartMonitorSecretsToControlBridge()
        return .success(.object(["forgotten": .bool(true), "display_id": .string(targetId)]))
    }

    // MARK: - Domain 4: Spatial Layout & Optical Calibration

    private func activeUnifiedPlacements() -> [UnifiedDisplayPlacement] {
        let p = state.peerLink
        var inactiveIds = Set<String>()
        if let lt = p.localTopology {
            for d in lt.displays where !d.isActive { inactiveIds.insert("\(lt.hostId)#\(d.displayKey)") }
        }
        if let pt = p.peerTopology {
            for d in pt.displays where !d.isActive { inactiveIds.insert("\(pt.hostId)#\(d.displayKey)") }
        }
        let incoming = (p.unifiedLayout?.displays ?? []).filter { !inactiveIds.contains($0.id) }
        guard incoming.count <= 32,
              incoming.allSatisfy({
                  abs($0.xMm) <= 1_000_000 && abs($0.yMm) <= 1_000_000
                      && (0...100_000).contains($0.widthMm) && (0...100_000).contains($0.heightMm)
              }) else {
            return []
        }
        return incoming
    }

    private func canonicalTileId(for placement: UnifiedDisplayPlacement) -> String {
        if placement.hostId == hostId,
           let disp = state.systemDisplays.first(where: {
               $0.stableSettingsKey == placement.displayKey || $0.displayUUID?.caseInsensitiveCompare(placement.displayKey) == .orderedSame
           }) {
            return MacStableIds.displayId(displayUUID: disp.displayUUID, stableSettingsKey: disp.stableSettingsKey)
        }
        return "topo:ep:\(placement.hostId):\(placement.displayKey)"
    }

    func layoutGet() -> MacLayoutSnapshot {
        let list = activeUnifiedPlacements()
        let cal = state.screenCalibration
        let tiles = list.map { d in
            MacLayoutTileSnapshot(
                id: canonicalTileId(for: d),
                name: String(d.name.prefix(64)),
                hostId: MacStableIds.hostId(d.hostId),
                hostIndex: d.hostOs.lowercased().contains("win") ? 0 : 1,
                xMm: Int32(d.xMm.rounded()),
                yMm: Int32(d.yMm.rounded()),
                wMm: Int32(max(1, Int(d.widthMm.rounded()))),
                hMm: Int32(max(1, Int(d.heightMm.rounded())))
            )
        }
        return MacLayoutSnapshot(
            tiles: tiles,
            localSeamWarp: state.localSeamWarpEnabled,
            seamWarpRecommended: state.isLocalSeamWarpRecommended,
            calibrationActive: cal.isActive,
            calibrationInitiator: cal.isInitiator,
            calibrationAvailable: !list.isEmpty && cal.canStartCalibration,
            canUndo: !layoutUndoStack.isEmpty
        )
    }

    private func matchPlacementIndex(for query: String, in list: [UnifiedDisplayPlacement]) -> Int? {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(trimmed)
        if let idx = list.firstIndex(where: {
            canonicalTileId(for: $0).caseInsensitiveCompare(trimmed) == .orderedSame
                || $0.id.caseInsensitiveCompare(trimmed) == .orderedSame
                || $0.displayKey.caseInsensitiveCompare(stripped) == .orderedSame
        }) {
            return idx
        }
        if let disp = findSystemDisplay(byStableId: trimmed) {
            return list.firstIndex(where: {
                $0.hostId == hostId && ($0.displayKey == disp.stableSettingsKey || $0.displayKey.caseInsensitiveCompare(disp.displayUUID ?? "") == .orderedSame)
            })
        }
        return list.firstIndex(where: { $0.name.caseInsensitiveCompare(trimmed) == .orderedSame })
    }

    private func commitLayoutList(_ nextList: [UnifiedDisplayPlacement], pushUndo: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let p = state.peerLink
        guard !state.screenCalibration.isActive, var layout = p.unifiedLayout else {
            return .failure(.conflict("Unified layout is unavailable or calibration is active"))
        }
        let previous = activeUnifiedPlacements()
        guard nextList != previous else {
            return .success(.object(["unchanged": .bool(true)]))
        }
        // Reject overlapping placements
        for i in 0..<nextList.count {
            let a = nextList[i]
            for j in (i + 1)..<nextList.count {
                let b = nextList[j]
                if min(a.maxXMm, b.maxXMm) - max(a.xMm, b.xMm) > 0.01
                    && min(a.maxYMm, b.maxYMm) - max(a.yMm, b.yMm) > 0.01 {
                    return .failure(.conflict("Layout placements overlap and cannot be committed"))
                }
            }
        }
        let localNext = nextList.filter { $0.hostId == p.localHostId }
        guard localNext.count == nextList.count || p.isConnected else {
            return .failure(.peerUnavailable("Peer must be connected to commit cross-host layout"))
        }
        layout.displays = nextList
        layout.updatedAtMs = p.canonicalNowMs()
        layout.updatedByHostId = p.localHostId
        layout.applyToSystem = true
        if localNext.count > 1 && localNext != previous.filter({ $0.hostId == p.localHostId }) {
            guard p.applyUnifiedLayoutToLocalSystem(layout, forceApplyEvenIfUnchanged: true) != nil else {
                return .failure(.hardwareFailed("System rejected display origin update"))
            }
        }
        if pushUndo {
            layoutUndoStack.append(previous)
            if layoutUndoStack.count > 20 {
                layoutUndoStack.removeFirst(layoutUndoStack.count - 20)
            }
        }
        p.commitCalibrationUnifiedLayout(layout, broadcastToPeer: p.isConnected)
        state.refreshSystemDisplays()
        return encodeLayoutResult()
    }

    private func encodeLayoutResult() -> Result<AnyCodableValue, MacControlRpcError> {
        guard let v = try? AnyCodableValue.fromEncodable(layoutGet()) else {
            return .failure(.internalError("Failed to encode LayoutSnapshot"))
        }
        return .success(v)
    }

    func layoutMove(moves: [(id: String, dxMm: Int?, dyMm: Int?, xMm: Int?, yMm: Int?)]) -> Result<AnyCodableValue, MacControlRpcError> {
        var list = activeUnifiedPlacements()
        guard !list.isEmpty else {
            return .failure(.notFound("No active unified layout tiles"))
        }
        for move in moves {
            guard let idx = matchPlacementIndex(for: move.id, in: list) else {
                return .failure(.notFound("Layout tile '\(move.id)' not found"))
            }
            var tile = list[idx]
            if let dx = move.dxMm, let dy = move.dyMm {
                tile.xMm += Double(dx)
                tile.yMm += Double(dy)
            } else if let x = move.xMm, let y = move.yMm {
                tile.xMm = Double(x)
                tile.yMm = Double(y)
            }
            // Magnetic 12mm snapping against neighbors
            let neighbors = list.enumerated().filter { $0.offset != idx }.map(\.element)
            var bestDx = 12.0
            var bestDy = 12.0
            var snappedX = tile.xMm
            var snappedY = tile.yMm
            for n in neighbors {
                for t in [n.maxXMm, n.xMm - tile.widthMm, n.xMm, n.maxXMm - tile.widthMm, n.midXMm - tile.widthMm / 2.0]
                where abs(t - tile.xMm) < bestDx {
                    bestDx = abs(t - tile.xMm)
                    snappedX = t
                }
                for t in [n.maxYMm, n.yMm - tile.heightMm, n.yMm, n.maxYMm - tile.heightMm, n.midYMm - tile.heightMm / 2.0]
                where abs(t - tile.yMm) < bestDy {
                    bestDy = abs(t - tile.yMm)
                    snappedY = t
                }
            }
            tile.xMm = snappedX
            tile.yMm = snappedY
            list[idx] = tile
        }
        return commitLayoutList(list, pushUndo: true)
    }

    func layoutCommit(moves: [(id: String, xMm: Int, yMm: Int)]) -> Result<AnyCodableValue, MacControlRpcError> {
        var list = activeUnifiedPlacements()
        guard !list.isEmpty else {
            return .failure(.notFound("No active unified layout tiles"))
        }
        for move in moves {
            guard let idx = matchPlacementIndex(for: move.id, in: list) else {
                return .failure(.notFound("Layout tile '\(move.id)' not found"))
            }
            list[idx].xMm = Double(move.xMm)
            list[idx].yMm = Double(move.yMm)
        }
        return commitLayoutList(list, pushUndo: true)
    }

    func layoutUndo() -> Result<AnyCodableValue, MacControlRpcError> {
        guard let previous = layoutUndoStack.popLast() else {
            return .failure(.conflict("No layout history available to undo"))
        }
        return commitLayoutList(previous, pushUndo: false)
    }

    func layoutSetSeamWarp(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        state.localSeamWarpEnabled = enabled
        return .success(.object(["local_seam_warp": .bool(enabled)]))
    }

    func layoutCalibrateStart() -> Result<AnyCodableValue, MacControlRpcError> {
        let cal = state.screenCalibration
        guard !cal.isActive else {
            return .failure(.conflict("Screen calibration is already active"))
        }
        guard cal.canStartCalibration else {
            return .failure(.conflict("Screen calibration is currently unavailable"))
        }
        cal.startCalibrationFromLocal()
        return .success(.object(["calibration_active": .bool(true)]))
    }

    func layoutCalibrateFinish() -> Result<AnyCodableValue, MacControlRpcError> {
        let cal = state.screenCalibration
        guard cal.isActive, cal.isInitiator else {
            return .failure(.conflict("No locally initiated calibration session is active"))
        }
        cal.commitAndFinishCalibration()
        return .success(.object(["calibration_active": .bool(false), "committed": .bool(true)]))
    }

    func layoutCalibrateCancel() -> Result<AnyCodableValue, MacControlRpcError> {
        let cal = state.screenCalibration
        guard cal.isActive else {
            return .failure(.conflict("No active calibration session to cancel"))
        }
        cal.handleSingleEscapeExit()
        return .success(.object(["calibration_active": .bool(false), "cancelled": .bool(true)]))
    }

    // MARK: - Domain 5: Physical Topology Graph

    private func canonicalTopologyMonitorId(for stableKey: String) -> String {
        if stableKey.hasPrefix("topo:") { return stableKey }
        return "topo:\(stableKey)"
    }

    private func stripTopologyMonitorPrefix(_ raw: String) -> String {
        if raw.hasPrefix("topo:") { return String(raw.dropFirst(5)) }
        return raw
    }

    private func findTopologyMonitor(byId rawId: String, in resolved: ResolvedPhysicalTopology) -> ResolvedPhysicalMonitor? {
        let key = stripTopologyMonitorPrefix(rawId)
        if let exact = resolved.monitors.first(where: {
            $0.stableKey == key || canonicalTopologyMonitorId(for: $0.stableKey) == rawId
        }) {
            return exact
        }
        if let disp = findSystemDisplay(byStableId: rawId) {
            return resolved.monitors.first(where: { $0.localDisplayKey == disp.stableSettingsKey || $0.localDisplayKey == disp.displayUUID })
        }
        return resolved.monitors.first(where: { $0.name.caseInsensitiveCompare(rawId) == .orderedSame })
    }

    private func stripTopologyPortId(_ rawPortId: String, monitorId: String) -> String {
        let prefix = "port:\(monitorId):"
        if rawPortId.hasPrefix(prefix) { return String(rawPortId.dropFirst(prefix.count)) }
        if rawPortId.hasPrefix("port:") {
            let parts = rawPortId.split(separator: ":")
            if let last = parts.last { return String(last) }
        }
        return rawPortId
    }

    func topologyGet() -> MacCanonicalTopologySnapshot {
        let activeLocalPhysicalCount = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: activeLocalPhysicalCount)

        let monitors = resolved.monitors.prefix(PhysicalTopologyEngine.maxMonitors).map { mon -> MacTopologyMonitorSnapshot in
            let monId = canonicalTopologyMonitorId(for: mon.stableKey)
            let localDispId: String? = mon.localDisplayKey.flatMap { rawKey in
                state.systemDisplays.first(where: {
                    $0.stableSettingsKey == rawKey || $0.displayUUID?.caseInsensitiveCompare(rawKey) == .orderedSame
                }).map { MacStableIds.displayId(displayUUID: $0.displayUUID, stableSettingsKey: $0.stableSettingsKey) }
            }
            let ports = mon.ports.prefix(PhysicalTopologyEngine.maxPortsPerMonitor).map { port -> MacTopologyPortSnapshot in
                let hostStr: String = port.host == 1 ? "mac" : (port.host == 0 ? "win" : "none")
                return MacTopologyPortSnapshot(
                    id: "port:\(monId):\(port.portId)",
                    label: port.label,
                    kind: port.kind,
                    host: hostStr,
                    confirmed: port.confirmed,
                    active: port.active,
                    detected: port.detected,
                    canActivate: port.canActivate
                )
            }
            let remoteSmart = state.peerLink.remoteController(for: mon)?.online == true
            return MacTopologyMonitorSnapshot(
                id: monId,
                displayId: localDispId,
                name: state.peerLink.physicalTopology.sharedName(for: mon) ?? mon.name,
                pnp: mon.pnp,
                week: mon.week,
                year: mon.year,
                mmW: mon.mmW,
                mmH: mon.mmH,
                pxW: mon.pxW,
                pxH: mon.pxH,
                hz: mon.hz,
                portrait: mon.portrait,
                builtin: mon.builtin,
                merged: mon.merged,
                needsActiveChoice: mon.needsActiveChoice,
                suspectGroupId: mon.suspectGroup > 0 ? String(mon.suspectGroup) : nil,
                suspectIsSplitPrompt: false,
                suspectHint: mon.suspectHint,
                off: mon.off,
                offline: mon.offline,
                activeOnLocal: mon.activeOnLocal,
                connectedLocally: state.peerLink.participatesInDisplayIdentify(mon),
                hardwareSwitchKind: remoteSmart ? HardwareSwitchKind.smart.rawValue : mon.hardwareSwitchKind.rawValue,
                needsSmartPairing: !remoteSmart && mon.needsSmartPairing,
                remoteBrightness: mon.remoteLight >= 0 ? mon.remoteLight : nil,
                desktopUm: nil,
                ports: ports
            )
        }

        let hosts = resolved.hosts.prefix(PhysicalTopologyEngine.maxHosts).map { h in
            MacTopologyHostSnapshot(
                id: MacStableIds.hostId(h.local ? hostId : (state.peerLink.pairedPeer?.peerHostId ?? String(h.id))),
                hostIndex: UInt8(h.id & 0xFF),
                name: h.name,
                local: h.local,
                online: h.online
            )
        }
        let undoId = state.peerLink.lastMergedTopologyGroupId.map { "topo:grp:\($0)" }
        return MacCanonicalTopologySnapshot(
            monitors: monitors,
            hosts: hosts,
            suspectCount: resolved.suspectCount,
            undoMergeId: undoId
        )
    }

    func topologyMerge(ids: [String]?, suspectId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        if let suspectId, let sid = UInt32(suspectId), sid > 0 {
            guard state.peerLink.mergePhysicalTopologySuspect(suspectGroupId: sid, activeLocalPhysicalCount: count) else {
                return .failure(.conflict("Failed to merge topology suspect \(suspectId)"))
            }
            return .success(.object(["merged": .bool(true), "suspect_id": .string(suspectId)]))
        }
        guard let ids, ids.count == 2,
              let monA = findTopologyMonitor(byId: ids[0], in: resolved),
              let monB = findTopologyMonitor(byId: ids[1], in: resolved) else {
            return .failure(.notFound("Topology monitors to merge were not found"))
        }
        guard state.peerLink.mergePhysicalTopologyMonitors(
            monitorKeyA: monA.stableKey,
            monitorKeyB: monB.stableKey,
            activeLocalPhysicalCount: count
        ) else {
            return .failure(.conflict("Cannot merge topology monitors '\(ids[0])' and '\(ids[1])'"))
        }
        return .success(.object(["merged": .bool(true)]))
    }

    func topologySeparate(suspectId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let sid = UInt32(suspectId), sid > 0 else {
            return .failure(.invalidParams("Invalid suspect_id '\(suspectId)'"))
        }
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        guard state.peerLink.separatePhysicalTopologySuspect(suspectGroupId: sid, activeLocalPhysicalCount: count) else {
            return .failure(.conflict("Failed to separate suspect group \(suspectId)"))
        }
        return .success(.object(["separated": .bool(true), "suspect_id": .string(suspectId)]))
    }

    func topologySplit(monitorId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        guard state.peerLink.splitPhysicalTopologyMonitor(monitorKey: mon.stableKey, activeLocalPhysicalCount: count) else {
            return .failure(.conflict("Cannot split topology monitor '\(monitorId)'"))
        }
        return .success(.object(["split": .bool(true), "monitor_id": .string(monitorId)]))
    }

    func topologyWire(monitorId: String, portId: String, host: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        let rawPortId = stripTopologyPortId(portId, monitorId: canonicalTopologyMonitorId(for: mon.stableKey))
        let targetUiId: UInt32
        switch host {
        case "win": targetUiId = 0
        case "mac": targetUiId = 1
        case "none": targetUiId = PhysicalTopologyEngine.unwireHostValue
        default: return .failure(.invalidParams("Invalid host '\(host)'"))
        }
        guard state.peerLink.wirePhysicalTopologyPort(
            monitorKey: mon.stableKey,
            portId: rawPortId,
            targetHostUiId: targetUiId,
            activeLocalPhysicalCount: count
        ) else {
            return .failure(.conflict("Failed to wire port '\(portId)' on '\(monitorId)'"))
        }
        return .success(.object(["wired": .bool(true), "monitor_id": .string(monitorId), "port_id": .string(portId), "host": .string(host)]))
    }

    func topologyActivate(monitorId: String, portId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        let rawPortId = stripTopologyPortId(portId, monitorId: canonicalTopologyMonitorId(for: mon.stableKey))
        let manualMarkOnly = (mode == "mark_only")
        switch state.peerLink.activatePhysicalTopologyPort(
            monitorKey: mon.stableKey,
            portId: rawPortId,
            activeLocalPhysicalCount: count,
            manualMarkOnly: manualMarkOnly
        ) {
        case .applied, .protected:
            return .success(.object(["activated": .bool(true), "monitor_id": .string(monitorId), "port_id": .string(portId)]))
        case .switchUnavailable(let needsSmartPairing):
            return .failure(.hardwareFailed(needsSmartPairing
                ? "Smart monitor pairing required for hardware input switching"
                : "DDC/CI hardware input switching is unavailable on this monitor"))
        case .denied:
            return .failure(.conflict("Topology port activation denied"))
        }
    }

    func topologySetBrightness(monitorId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        guard state.applyTopologySliderBrightness(monitor: mon, percent: value) else {
            return .failure(.hardwareFailed("Cannot set brightness on topology monitor '\(monitorId)'"))
        }
        return .success(.object(["monitor_id": .string(monitorId), "brightness": .int(Int64(value))]))
    }

    func topologyPortAdd(monitorId: String, kind: String, label: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        let kindCode: UInt32
        switch kind {
        case "dp": kindCode = 1
        case "hdmi": kindCode = 2
        case "usbc": kindCode = 3
        default: kindCode = 2
        }
        guard state.peerLink.addPhysicalTopologyManualPort(
            monitorKey: mon.stableKey,
            kindCode: kindCode,
            activeLocalPhysicalCount: count
        ) else {
            return .failure(.conflict("Failed to add manual port to '\(monitorId)'"))
        }
        if let label, !label.isEmpty {
            let after = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
            if let updatedMon = after.monitors.first(where: { $0.stableKey == mon.stableKey }),
               let newestPort = updatedMon.ports.last {
                _ = state.peerLink.setPhysicalTopologyPortLabel(
                    monitorKey: mon.stableKey,
                    portId: newestPort.portId,
                    label: label,
                    activeLocalPhysicalCount: count
                )
            }
        }
        return .success(.object(["added": .bool(true), "monitor_id": .string(monitorId), "kind": .string(kind)]))
    }

    func topologyPortLabel(monitorId: String, portId: String, label: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        let rawPortId = stripTopologyPortId(portId, monitorId: canonicalTopologyMonitorId(for: mon.stableKey))
        guard state.peerLink.setPhysicalTopologyPortLabel(
            monitorKey: mon.stableKey,
            portId: rawPortId,
            label: label,
            activeLocalPhysicalCount: count
        ) else {
            return .failure(.conflict("Failed to update port label on '\(monitorId)'"))
        }
        return .success(.object(["monitor_id": .string(monitorId), "port_id": .string(portId), "label": .string(label)]))
    }

    func topologyPortRemove(monitorId: String, portId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let count = state.systemDisplays.filter { $0.isPhysical && $0.isActive }.count
        let resolved = state.peerLink.resolvedPhysicalTopology(activeLocalPhysicalCount: count)
        guard let mon = findTopologyMonitor(byId: monitorId, in: resolved) else {
            return .failure(.notFound("Topology monitor '\(monitorId)' not found"))
        }
        let rawPortId = stripTopologyPortId(portId, monitorId: canonicalTopologyMonitorId(for: mon.stableKey))
        guard state.peerLink.removePhysicalTopologyManualPort(
            monitorKey: mon.stableKey,
            portId: rawPortId,
            activeLocalPhysicalCount: count
        ) else {
            return .failure(.conflict("Cannot remove topology port '\(portId)'"))
        }
        return .success(.object(["removed": .bool(true), "monitor_id": .string(monitorId), "port_id": .string(portId)]))
    }

    // MARK: - Domain 6: Peer Collaboration

    func peerStatus() -> MacPeerSnapshot {
        let p = state.peerLink
        let owner = p.pairedPeer?.peerHostId ?? ""
        var active: [MacPeerDeviceSnapshot] = []
        if let a = p.pairedPeer {
            let link = p.linkDiagnostics.transport
            let linkStr = p.isConnected ? (link == .wired ? "ethernet" : link == .wifi ? "wifi" : "unknown") : ""
            let isWin = a.peerOs.lowercased() == "windows"
            active.append(MacPeerDeviceSnapshot(
                id: MacStableIds.hostId(a.peerHostId),
                deviceId: MacStableIds.hostId(a.peerHostId),
                name: a.peerHostName,
                detail: p.isConnected ? (p.linkDiagnostics.connectionMetadataLine ?? p.connectionStatusText) : p.connectionStatusText,
                platform: isWin ? "windows" : "macos",
                hostIndex: isWin ? 0 : 1,
                address: p.connectedPeerIp,
                link: linkStr,
                connected: p.isConnected,
                trusted: true,
                actions: p.isConnected ? ["disconnect"] : ["reconnect", "disconnect"],
                permissionLabel: nil,
                rttUs: p.linkDiagnostics.clockSyncMinRttUs.map { Int32(clamping: $0) }
            ))
        }
        var pending: [MacPeerDeviceSnapshot] = []
        if let t = p.pendingTrustRequest {
            let isWin = t.os.lowercased() == "windows"
            pending.append(MacPeerDeviceSnapshot(
                id: MacStableIds.hostId(t.hostId),
                deviceId: MacStableIds.hostId(t.hostId),
                name: t.hostName,
                detail: "请求连接 · " + t.ip,
                platform: isWin ? "windows" : "macos",
                hostIndex: isWin ? 0 : 1,
                address: t.ip,
                link: "",
                connected: false,
                trusted: false,
                actions: ["reject", "approve"]
            ))
        }
        let trusted = state.trustedPeerSlots.prefix(20).map { slot -> MacPeerDeviceSnapshot in
            let isWin = slot.peerOs.lowercased() == "windows"
            return MacPeerDeviceSnapshot(
                id: MacStableIds.hostId(slot.peerHostId),
                deviceId: MacStableIds.hostId(slot.peerHostId),
                name: slot.peerHostName,
                detail: slot.peerHostId == owner ? "当前设备" : "已信任",
                platform: isWin ? "windows" : "macos",
                hostIndex: isWin ? 0 : 1,
                address: slot.lastKnownIP,
                link: "",
                connected: slot.peerHostId == owner && p.isConnected,
                trusted: true,
                actions: slot.peerHostId == owner ? ["forget"] : ["forget", "resumeSlot"]
            )
        }
        let nearby = p.discoveredHosts.filter { $0.hostId != owner }.prefix(24).map { host -> MacPeerDeviceSnapshot in
            let isWin = host.os.lowercased() == "windows"
            return MacPeerDeviceSnapshot(
                id: MacStableIds.hostId(host.hostId),
                deviceId: MacStableIds.hostId(host.hostId),
                name: host.hostName,
                detail: host.isDirectLinkLocal ? "有线直连" : "局域网",
                platform: isWin ? "windows" : "macos",
                hostIndex: isWin ? 0 : 1,
                address: host.activeEndpoint.ip,
                link: host.isWired ? "ethernet" : "wifi",
                connected: false,
                trusted: false,
                actions: p.isConnecting ? [] : ["connect"]
            )
        }
        let relay = p.matchedDdcMonitors.prefix(16).map { m in
            MacPeerRelayDisplaySnapshot(
                id: "disp:edid:\(m.local.displayKey)",
                title: m.local.displayName,
                detail: m.peerHostName,
                actions: m.canPullBackViaPeerRelay
                    ? ["pull"]
                    : (m.local.isCurrentlyActiveLocally && m.peerAnchoredVcp60 != nil ? ["push"] : [])
            )
        }

        return MacPeerSnapshot(
            localHostId: MacStableIds.hostId(hostId),
            localHostName: p.localHostName,
            localPlatform: "macos",
            scanning: p.isScanning,
            status: String((p.connectionError ?? p.lastRelayNotice ?? p.connectionStatusText).prefix(128)),
            connected: p.isConnected,
            active: active,
            nearby: nearby,
            trusted: trusted,
            pendingRequests: pending,
            relayDisplays: relay
        )
    }

    func peerScan() -> Result<MacPeerSnapshot, MacControlRpcError> {
        state.peerLink.scanNow()
        state.peerLink.refreshLinkDiagnostics()
        state.softKvm.refreshAccessibilityStatus()
        return .success(peerStatus())
    }

    func peerConnect(hostId rawHostId: String?, address: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let p = state.peerLink
        if let rawHostId, !rawHostId.isEmpty {
            let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(rawHostId)
            if let discovered = p.discoveredHosts.first(where: { $0.hostId.caseInsensitiveCompare(stripped) == .orderedSame }) {
                p.connect(to: discovered)
                return .success(.object(["connecting": .bool(true), "host_id": .string(MacStableIds.hostId(discovered.hostId))]))
            }
            if let slot = state.trustedPeerSlots.first(where: { $0.peerHostId.caseInsensitiveCompare(stripped) == .orderedSame }) {
                state.connectToTrustedPeerSlot(slot)
                return .success(.object(["connecting": .bool(true), "host_id": .string(MacStableIds.hostId(slot.peerHostId))]))
            }
            return .failure(.notFound("Peer host '\(rawHostId)' not found in discovered or trusted peers"))
        }
        guard let address, !address.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
            return .failure(.invalidParams("Provide 'host_id' or 'address'"))
        }
        p.connectToManualIP(address)
        return .success(.object(["connecting": .bool(true), "address": .string(address)]))
    }

    func peerApprove(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let pending = state.peerLink.pendingTrustRequest else {
            return .failure(.notFound("No pending peer trust request"))
        }
        if let hostId, !hostId.isEmpty {
            let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(hostId)
            guard pending.hostId.caseInsensitiveCompare(stripped) == .orderedSame else {
                return .failure(.notFound("No pending trust request matching '\(hostId)'"))
            }
        }
        state.peerLink.approvePendingTrustRequest()
        return .success(.object(["approved": .bool(true), "host_id": .string(MacStableIds.hostId(pending.hostId))]))
    }

    func peerReject(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let pending = state.peerLink.pendingTrustRequest else {
            return .failure(.notFound("No pending peer trust request"))
        }
        if let hostId, !hostId.isEmpty {
            let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(hostId)
            guard pending.hostId.caseInsensitiveCompare(stripped) == .orderedSame else {
                return .failure(.notFound("No pending trust request matching '\(hostId)'"))
            }
        }
        state.peerLink.rejectPendingTrustRequest()
        return .success(.object(["rejected": .bool(true), "host_id": .string(MacStableIds.hostId(pending.hostId))]))
    }

    func peerDisconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        state.disconnectActivePeerKeepingSlot()
        return .success(.object(["disconnected": .bool(true)]))
    }

    func peerReconnect(hostId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        guard state.peerLink.pairedPeer != nil else {
            return .failure(.notFound("No paired peer available to reconnect"))
        }
        state.peerLink.reconnectNow()
        return .success(.object(["reconnecting": .bool(true)]))
    }

    func peerResumeSlot(slot rawSlot: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(rawSlot)
        guard let slot = state.trustedPeerSlots.first(where: {
            $0.peerHostId.caseInsensitiveCompare(stripped) == .orderedSame
                || $0.peerHostName.caseInsensitiveCompare(rawSlot) == .orderedSame
        }) else {
            return .failure(.notFound("Trusted peer slot '\(rawSlot)' not found"))
        }
        state.connectToTrustedPeerSlot(slot)
        return .success(.object(["resuming": .bool(true), "host_id": .string(MacStableIds.hostId(slot.peerHostId))]))
    }

    func peerForget(hostId rawHostId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(rawHostId)
        guard let slot = state.trustedPeerSlots.first(where: {
            $0.peerHostId.caseInsensitiveCompare(stripped) == .orderedSame
                || $0.peerHostName.caseInsensitiveCompare(rawHostId) == .orderedSame
        }) else {
            return .failure(.notFound("Trusted peer '\(rawHostId)' not found"))
        }
        state.removeTrustedPeerSlot(slot)
        return .success(.object(["forgotten": .bool(true), "host_id": .string(MacStableIds.hostId(slot.peerHostId))]))
    }

    func peerDdcPull(displayId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(displayId)
        guard let match = state.peerLink.matchedDdcMonitors.first(where: {
            $0.local.displayKey.caseInsensitiveCompare(stripped) == .orderedSame
                || $0.local.displayName.caseInsensitiveCompare(displayId) == .orderedSame
        }) else {
            return .failure(.notFound("Matched peer DDC monitor '\(displayId)' not found"))
        }
        guard match.canPullBackViaPeerRelay else {
            return .failure(.peerUnavailable("Peer relay pull is unavailable for '\(displayId)'"))
        }
        state.pullBackDdcMonitorFromPeer(match)
        return .success(.object(["pulled": .bool(true), "display_id": .string(displayId)]))
    }

    func peerDdcPush(displayId: String, input: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(displayId)
        guard let match = state.peerLink.matchedDdcMonitors.first(where: {
            $0.local.displayKey.caseInsensitiveCompare(stripped) == .orderedSame
                || $0.local.displayName.caseInsensitiveCompare(displayId) == .orderedSame
        }) else {
            return .failure(.notFound("Matched peer DDC monitor '\(displayId)' not found"))
        }
        guard match.local.isCurrentlyActiveLocally,
              let ext = state.externalControllers.first(where: { $0.displayKey == match.local.displayKey }) else {
            return .failure(.conflict("Display '\(displayId)' is not currently active locally"))
        }
        let targetCode: UInt16?
        if let input, !input.isEmpty, let parsed = parseDdcSpec(raw: input, explicitOpcode: nil) {
            state.switchExternalDisplayInput(ext, to: parsed)
            return .success(.object(["pushed": .bool(true), "display_id": .string(displayId), "input": .string(parsed.displayCodeString)]))
        } else {
            targetCode = match.peerAnchoredVcp60
        }
        guard let code = targetCode else {
            return .failure(.conflict("No anchored peer VCP 0x60 input code known for '\(displayId)'"))
        }
        state.switchExternalDisplayInput(ext, to: code)
        return .success(.object(["pushed": .bool(true), "display_id": .string(displayId), "code": .int(Int64(code))]))
    }

    // MARK: - Domain 7: Software KVM

    private func readCachedLocalMouseSpeedScale() -> Double {
        let now = ProcessInfo.processInfo.systemUptime
        if (now - lastLocalMouseSpeedReadUptime) >= 1.0 {
            cachedLocalMouseSpeedScale = KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
            lastLocalMouseSpeedReadUptime = now
        }
        return cachedLocalMouseSpeedScale
    }

    func kvmStatus() -> MacKvmSnapshot {
        let p = state.peerLink
        let k = state.softKvm
        let mouseSpeed: UInt32? = p.isPeerRawUnscaledMouseDeltaSupported
            ? UInt32(max(25, min(200, p.crossMouseSpeed.percent)))
            : nil
        let isPeerMouseSource = p.isConnected && (k.currentState.isControlledByPeer || k.isPeerLeaseHoldingLocalCursor)
        let sourceSpeed: UInt32?
        if isPeerMouseSource {
            if let peerTopo = p.peerTopology, peerTopo.hostId == p.pairedPeer?.peerHostId,
               let marker = CrossMouseSpeed.mouseSpeedMarker(peerTopo.systemMouseSpeedScale) {
                sourceSpeed = UInt32(max(25, min(200, marker)))
            } else {
                sourceSpeed = nil
            }
        } else {
            sourceSpeed = CrossMouseSpeed.mouseSpeedMarker(readCachedLocalMouseSpeedScale()).map { UInt32(max(25, min(200, $0))) }
        }
        let rows: [MacCollaborationRowSnapshot] = [
            MacCollaborationRowSnapshot(
                id: "cross",
                title: "跨屏会话",
                detail: k.lastStatusNotice ?? "鼠标采样率 · \(k.effectiveMousePollingHz) Hz",
                actions: ["cross"],
                enabled: k.isCrossingActive && !k.isCursorLockedOnPeer
            ),
            MacCollaborationRowSnapshot(
                id: "cursor",
                title: "指针控制",
                detail: k.isCursorLockedOnPeer ? "已锁定在当前屏幕" : "在相邻屏幕间移动指针",
                actions: k.currentState.isPooled ? [k.isCursorLockedOnPeer ? "unlock" : "lock", "reclaim"] : ["reclaim"]
            ),
            MacCollaborationRowSnapshot(
                id: "shortcut",
                title: "跨屏快捷键",
                detail: k.toggleHotkey.displayString,
                actions: ["resetKey", "record"]
            ),
            MacCollaborationRowSnapshot(
                id: "follow",
                title: "切源跟随焦点",
                detail: "切换显示器信号源时同步键鼠焦点",
                actions: ["follow"],
                enabled: k.switchFocusFollow
            ),
            MacCollaborationRowSnapshot(
                id: "mapping",
                title: "按键映射",
                detail: p.pairedPeer?.peerOs == "windows"
                    ? "Windows 与 Alt 键对应 Mac 的 Option 与 Command 键"
                    : "按当前系统键位发送",
                actions: []
            ),
            MacCollaborationRowSnapshot(
                id: "permission",
                title: "设备控制和数据访问",
                detail: k.isAccessibilityTrusted ? (k.isTapActive ? "已授权 · 输入监听中" : "已授权") : "需要授权以共享键鼠",
                actions: k.isAccessibilityTrusted ? ["check"] : ["permission", "check"],
                permissionLabel: k.isAccessibilityTrusted ? "已授权" : "需要授权"
            ),
        ]
        return MacKvmSnapshot(
            enabled: k.isCrossingActive && !k.isCursorLockedOnPeer,
            locked: k.isCursorLockedOnPeer,
            switchFocusFollow: k.switchFocusFollow,
            activeFocusHostId: k.activeFocusHostId.map { MacStableIds.hostId($0) },
            toggleHotkey: MacCanonicalHotkeyCodec.format(kvmConfig: k.toggleHotkey),
            recordingHotkey: k.isRecordingCustomTrigger,
            mouseSpeedPercent: mouseSpeed,
            sourceMouseSpeedPercent: sourceSpeed,
            serviceStatus: k.isAccessibilityTrusted ? (k.isTapActive ? "active" : "trusted") : "permission_required",
            permissionOk: k.isAccessibilityTrusted,
            permissionLabel: k.isAccessibilityTrusted ? "已授权" : "需要授权",
            pollingHz: UInt32(max(0, k.effectiveMousePollingHz)),
            backend: k.kvmEngineBackend == .rustCoreV3 ? "rustCoreV3" : "legacy",
            rows: rows
        )
    }

    func kvmSetCrossing(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let k = state.softKvm
        if k.isCrossingActive != enabled {
            k.toggleCrossingModeFromUI()
        }
        return .success(.object(["enabled": .bool(k.isCrossingActive)]))
    }

    func kvmSetLock(locked: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let k = state.softKvm
        guard k.currentState.isPooled else {
            return .failure(.conflict("KVM crossing session is not currently pooled"))
        }
        if k.isCursorLockedOnPeer != locked {
            k.toggleCursorLock()
        }
        return .success(.object(["locked": .bool(k.isCursorLockedOnPeer)]))
    }

    func kvmReclaim() -> Result<AnyCodableValue, MacControlRpcError> {
        state.softKvm.reclaimCursorFromUI()
        return .success(.object(["reclaimed": .bool(true)]))
    }

    func kvmSetFocusFollow(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        state.softKvm.switchFocusFollow = enabled
        return .success(.object(["switch_focus_follow": .bool(enabled)]))
    }

    func kvmSetMouseSpeed(peerId: String?, percent: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        guard (25...200).contains(percent) else {
            return .failure(.invalidParams("Mouse speed percent must be in 25..200"))
        }
        if let peerId, !peerId.isEmpty {
            state.peerLink.selectMouseSpeedPeer(MacDisplaySelectorResolver.stripCanonicalPrefix(peerId))
        }
        let ok = state.softKvm.setCrossMouseSpeedPercentFromUI(percent)
        guard ok else {
            return .failure(.conflict("Cross-screen mouse speed is unsupported for the current peer"))
        }
        return .success(.object(["percent": .int(Int64(percent))]))
    }

    func kvmFocusHost(hostId rawHostId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(rawHostId)
        if stripped.caseInsensitiveCompare(hostId) == .orderedSame {
            state.softKvm.reclaimCursorFromUI()
            return .success(.object(["focused_host_id": .string(MacStableIds.hostId(hostId))]))
        }
        guard state.peerLink.isConnected,
              let peer = state.peerLink.pairedPeer,
              peer.peerHostId.caseInsensitiveCompare(stripped) == .orderedSame else {
            return .failure(.peerUnavailable("Target KVM host '\(rawHostId)' is not connected"))
        }
        if let bridge = state.softKvm.rustSynergyBridge {
            let payload = Data(peer.peerHostId.utf8)
            let flags = UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue) | UInt32(MD_INTENT_FLAG_CLI_ORIGIN)
            let rc = bridge.dispatchIntent(kind: UInt32(MD_INTENT_KVM_FOCUS_HOST.rawValue), flags: flags, payload: payload)
            guard rc == Int32(MD_OK.rawValue) else {
                return .failure(.conflict("KVM focus host rejected (status=\(rc))"))
            }
        }
        state.softKvm.notifyInputSourceSwitchedToPeer(forceIfLocalZeroDisplay: true)
        return .success(.object(["focused_host_id": .string(MacStableIds.hostId(peer.peerHostId))]))
    }

    // MARK: - Domain 8: Clipboard (Engine-Owned 10-Item History + Thumbnails)

    func clipboardStatus(redactSensitiveForAgent: Bool) -> MacClipboardSnapshot {
        let c = state.clipboardSync
        let p = state.peerLink
        c.syncHistoryOwner()
        let sharingRows = [
            MacCollaborationRowSnapshot(
                id: "sync",
                title: "剪贴板与文件同步",
                detail: "文字、图片、文件和文件夹共用此开关",
                actions: ["sync"],
                enabled: c.isEnabled
            ),
        ]
        let directoryRows = [
            MacCollaborationRowSnapshot(
                id: "directory",
                title: "默认接收目录",
                detail: c.displayDefaultPasteDirectoryPath,
                actions: ["open", "choose"]
            ),
        ]
        if redactSensitiveForAgent || !c.isEnabled {
            return MacClipboardSnapshot(
                enabled: c.isEnabled,
                defaultPasteDirectory: c.defaultPasteDirectoryPath,
                armedOffer: nil,
                history: [],
                sharingRows: sharingRows,
                directoryRows: directoryRows
            )
        }

        let owner = p.pairedPeer?.peerHostId ?? ""
        let remoteName = p.connectedPeerHostName ?? p.pairedPeer?.peerHostName ?? ""
        var armedOffer: MacClipboardArmedOfferSnapshot?
        var pendingEntryId: String?
        if let files = c.armedRemoteFileIndex, !files.cleared, files.originHostId == owner,
           let first = files.items.first {
            let clip = c.historyStore.clipboardItem(forOfferClock: files.clock)
            pendingEntryId = clip?.entryId
            var detail = clip?.source ?? remoteName
            if let clip { detail += " · " + clip.time.formatted(date: .omitted, time: .shortened) }
            let kind = ClipboardPreview.fileKind(first.name, folder: first.isDir, count: files.itemCount)
            armedOffer = MacClipboardArmedOfferSnapshot(
                id: clip?.entryId ?? "clip:offer-\(files.clock)",
                title: TransferAndClipboardHistoryStore.sanitizedFileName(files.primaryDisplayTitle),
                detail: detail + " · 待粘贴",
                kind: clip?.effectiveKind ?? kind,
                totalBytes: files.knownBytes,
                itemCount: UInt32(max(0, files.itemCount)),
                timestampMs: UInt64(max(0, Int64(((clip?.time ?? Date()).timeIntervalSince1970 * 1000.0).rounded()))),
                thumbnailJpegB64: clip?.thumbnailBase64
            )
        }

        let meta = c.clipboardHistoryMetadata(limit: TransferAndClipboardHistoryStore.maxClipboardItems, includeThumbnails: true)
        let history: [MacClipboardHistoryItemSnapshot] = meta.compactMap { entry in
            if let pendingEntryId, entry.id == pendingEntryId { return nil }
            let date = Date(timeIntervalSince1970: Double(entry.timestampMs) / 1000.0)
            let detail = entry.source + " · " + date.formatted(date: .omitted, time: .shortened)
            return MacClipboardHistoryItemSnapshot(
                id: entry.id,
                title: entry.title,
                detail: detail,
                kind: entry.kind,
                sourceHost: MacStableIds.hostId(entry.sourceHostId),
                timestampMs: UInt64(max(0, entry.timestampMs)),
                byteSize: 0,
                thumbnailJpegB64: entry.thumbnailBase64,
                actions: entry.canCopy ? ["copy"] : []
            )
        }
        return MacClipboardSnapshot(
            enabled: c.isEnabled,
            defaultPasteDirectory: c.defaultPasteDirectoryPath,
            armedOffer: armedOffer,
            history: history,
            sharingRows: sharingRows,
            directoryRows: directoryRows
        )
    }

    func clipboardHistory(limit: Int?) -> Result<AnyCodableValue, MacControlRpcError> {
        let c = state.clipboardSync
        let entries = c.clipboardHistoryMetadata(limit: limit, includeThumbnails: true)
        let items: [MacClipboardHistoryItemSnapshot] = entries.map { entry in
            let date = Date(timeIntervalSince1970: Double(entry.timestampMs) / 1000.0)
            return MacClipboardHistoryItemSnapshot(
                id: entry.id,
                title: entry.title,
                detail: entry.source + " · " + date.formatted(date: .omitted, time: .shortened),
                kind: entry.kind,
                sourceHost: MacStableIds.hostId(entry.sourceHostId),
                timestampMs: UInt64(max(0, entry.timestampMs)),
                byteSize: 0,
                thumbnailJpegB64: entry.thumbnailBase64,
                actions: entry.canCopy ? ["copy"] : []
            )
        }
        guard let encoded = try? AnyCodableValue.fromEncodable(items) else {
            return .failure(.internalError("Failed to encode clipboard history"))
        }
        return .success(.object(["items": encoded, "count": .int(Int64(items.count))]))
    }

    func clipboardSetEnabled(enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        state.clipboardSync.isEnabled = enabled
        return .success(.object(["enabled": .bool(enabled)]))
    }

    func clipboardSetPasteDir(path: String) -> Result<AnyCodableValue, MacControlRpcError> {
        state.clipboardSync.setDefaultPasteDirectory(path: path)
        return .success(.object(["default_paste_directory": .string(state.clipboardSync.defaultPasteDirectoryPath)]))
    }

    func clipboardPasteArmed(destDir: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let c = state.clipboardSync
        guard c.isEnabled, c.armedRemoteFileIndex != nil else {
            return .failure(.notFound("No armed remote file offer available to paste"))
        }
        // One-shot destination override: NEVER mutates persistent defaultPasteDirectoryPath!
        let customURL: URL? = destDir.flatMap { raw in
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { return nil }
            return URL(fileURLWithPath: (trimmed as NSString).expandingTildeInPath, isDirectory: true)
        }
        c.pasteArmedFiles(to: customURL)
        return .success(.object([
            "pasting": .bool(true),
            "dest_dir": .string((customURL ?? c.defaultPasteDirectoryURL).path),
        ]))
    }

    func clipboardDiscardArmed() -> Result<AnyCodableValue, MacControlRpcError> {
        state.clipboardSync.clearArmedRemoteFiles()
        return .success(.object(["discarded": .bool(true)]))
    }

    func clipboardCopyItem(entryId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        guard state.clipboardSync.copyHistoryItem(entryId: entryId) else {
            return .failure(.notFound("Copyable clipboard history item '\(entryId)' not found"))
        }
        return .success(.object(["copied": .bool(true), "entry_id": .string(entryId)]))
    }

    func clipboardClearHistory() -> Result<AnyCodableValue, MacControlRpcError> {
        state.clipboardSync.clearClipboardHistory()
        return .success(.object(["cleared": .bool(true)]))
    }

    func clipboardOpenPasteDir(path: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let trimmed = path?.trimmingCharacters(in: .whitespacesAndNewlines)
        let targetURL: URL
        if let trimmed, !trimmed.isEmpty {
            targetURL = URL(fileURLWithPath: (trimmed as NSString).expandingTildeInPath, isDirectory: true)
        } else {
            targetURL = state.clipboardSync.defaultPasteDirectoryURL
        }
        try? FileManager.default.createDirectory(at: targetURL, withIntermediateDirectories: true)
        NSWorkspace.shared.open(targetURL)
        return .success(.object(["opened": .bool(true), "path": .string(targetURL.path)]))
    }

    // MARK: - Domain 9: File Transfers (Engine-Owned 20-Item Archive)

    func transferList(includeFinished: Bool) -> MacTransferSnapshot {
        let c = state.clipboardSync
        let p = state.peerLink
        c.syncHistoryOwner()
        let proto: String = (c.negotiatedTransferProtocol == .v3RustBlake3Lz4) ? "v3-blake3-lz4" : "v2-legacy"
        let all = c.historyStore.combinedTransfers(liveTransfers: c.transfers, includeFinished: includeFinished)
        let remoteName = p.connectedPeerHostName ?? p.pairedPeer?.peerHostName ?? ""
        let localName = p.localHostName
        let nowUptime = ProcessInfo.processInfo.systemUptime
        var budget = TransferAndClipboardHistoryStore.maxSnapshotThumbnailBudgetBytes

        var activeList: [MacTransferItemSnapshot] = []
        var finishedList: [MacTransferItemSnapshot] = []

        for t in all {
            let sending = t.direction == .sending
            let started = Date(timeIntervalSinceNow: t.startedAtUptime - nowUptime)
            var info = [
                sending ? localName : remoteName,
                started.formatted(date: .omitted, time: .shortened),
                sending ? "发送" : "接收",
                t.sizeSummaryText,
            ]
            var actions = ["dismiss"]
            let stateStr: String
            switch t.phase {
            case .preparing:
                stateStr = "pending"
                info += ["\(t.percentageInt)%", t.speedText, t.etaText].compactMap { $0 }
                actions = ["pause", "cancel"]
            case .active:
                stateStr = "active"
                info += ["\(t.percentageInt)%", t.speedText, t.etaText].compactMap { $0 }
                actions = ["pause", "cancel"]
            case .paused:
                stateStr = "paused"
                info += ["已暂停", t.speedText, t.etaText].compactMap { $0 }
                actions = ["resume", "cancel"]
            case .completed:
                stateStr = "completed"
                info.append("已完成")
                if !sending { actions.append("reveal") }
            case .failed:
                stateStr = "failed"
                info.append("失败")
            case .cancelled:
                stateStr = "cancelled"
                info.append("已取消")
            }
            if t.isDropFallbackToDefault { info.append("已回退到默认目录") }
            var name = TransferAndClipboardHistoryStore.sanitizedFileName(t.title)
            if t.totalFiles > 1 || t.itemCount > 1 {
                let total = max(t.totalFiles, t.itemCount)
                name += " (\(min(t.completedFiles, total))/\(total))"
            }
            let preview = c.historyStore.preview(forTransferId: t.transferId)
            let kind = preview?.kind ?? ClipboardPreview.fileKind(t.title, folder: t.totalFiles > 1, count: t.itemCount)
            var thumb: String?
            if let jpeg = preview?.jpeg, jpeg.utf8.count <= budget {
                thumb = jpeg
                budget -= jpeg.utf8.count
            }
            let item = MacTransferItemSnapshot(
                id: "xfer:\(t.transferId)",
                title: name,
                detail: info.joined(separator: " · "),
                kind: kind,
                direction: sending ? "send" : "receive",
                state: stateStr,
                progressPercent: t.phase.isOngoing ? UInt8(min(100, max(0, t.percentageInt))) : nil,
                bytesTransferred: t.bytesDone,
                totalBytes: t.totalBytes,
                speedBps: UInt64(max(0, t.speedBytesPerSec.rounded())),
                timestampMs: UInt64(max(0, Int64((started.timeIntervalSince1970 * 1000.0).rounded()))),
                localPath: t.finalizedURLs.first?.path ?? t.destinationURL?.path,
                thumbnailJpegB64: thumb,
                actions: actions
            )
            if t.phase.isOngoing {
                activeList.append(item)
            } else if includeFinished && finishedList.count < TransferAndClipboardHistoryStore.maxFinishedTransfers {
                finishedList.append(item)
            }
        }

        return MacTransferSnapshot(
            active: activeList,
            finished: finishedList,
            defaultPasteDirectory: c.defaultPasteDirectoryPath,
            protocolName: proto
        )
    }

    private func stripTransferPrefix(_ raw: String) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.lowercased().hasPrefix("xfer:") ? String(trimmed.dropFirst(5)) : trimmed
    }

    func transferPause(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripTransferPrefix(transferId)
        state.clipboardSync.pauseTransfer(transferId: rawId)
        return .success(.object(["paused": .bool(true), "transfer_id": .string("xfer:\(rawId)")]))
    }

    func transferResume(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripTransferPrefix(transferId)
        state.clipboardSync.resumeTransfer(transferId: rawId)
        return .success(.object(["resumed": .bool(true), "transfer_id": .string("xfer:\(rawId)")]))
    }

    func transferCancel(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripTransferPrefix(transferId)
        state.clipboardSync.cancelTransfer(transferId: rawId)
        return .success(.object(["cancelled": .bool(true), "transfer_id": .string("xfer:\(rawId)")]))
    }

    func transferDismiss(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripTransferPrefix(transferId)
        state.clipboardSync.dismissTransfer(transferId: rawId, removeFromArchive: true)
        return .success(.object(["dismissed": .bool(true), "transfer_id": .string("xfer:\(rawId)")]))
    }

    func transferReveal(transferId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripTransferPrefix(transferId)
        guard state.clipboardSync.revealCompletedFilesInFinder(transferId: rawId) else {
            return .failure(.notFound("Completed transfer '\(transferId)' not found"))
        }
        return .success(.object(["revealed": .bool(true), "transfer_id": .string("xfer:\(rawId)")]))
    }

    // MARK: - Domain 10: Cross-Device Audio

    private func stripAudioPrefix(_ raw: String) -> String {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.lowercased().hasPrefix("audio:") ? String(trimmed.dropFirst(6)) : trimmed
    }

    func audioStatus() -> MacAudioSnapshot {
        let a = state.audioMixer
        let summary = a.collapsedMasterSummary
        let telemetry = a.currentSyncTelemetry()
        let syncSnap = MacAudioSyncTelemetrySnapshot(
            backend: telemetry.backend,
            mode: telemetry.mode,
            codec: telemetry.codec,
            secure: telemetry.secure,
            clockSynced: telemetry.clockSynced,
            clockOffsetUs: telemetry.clockOffsetUs,
            syncErrorUs: telemetry.syncErrorUs,
            calibration: telemetry.calibration,
            hint: telemetry.hint
        )
        let orderedHosts = [a.hosts.first { !$0.isLocal }, a.hosts.first { $0.isLocal }]
        let localHostId = orderedHosts[1]?.hostId
        let localHasVirtualMic = a.virtualMicStatus.isAvailable
        var receivers: UInt32 = 0
        var hostTracks: [MacAudioTrackSnapshot] = []
        for (idx, maybeHost) in orderedHosts.enumerated() {
            guard let h = maybeHost else { continue }
            if h.receivesActiveMic { receivers |= (1 << UInt32(idx)) }
            hostTracks.append(MacAudioTrackSnapshot(
                id: "audio:host:\(h.hostId)",
                name: h.name,
                icon: h.osLabel.contains("Win") ? "win" : "mac",
                volume: UInt32(min(100, max(1, h.volume))),
                muted: h.muted,
                routeBits: 0,
                routedHostIds: [],
                active: false,
                effectiveHostIndices: [],
                hint: h.captureUnavailableHint ?? h.osLabel,
                local: h.isLocal,
                hostIndex: UInt8(idx),
                acousticOffsetMs: 0.0
            ))
        }
        let outputTracks = a.outputs.filter(\.isOnline).prefix(30).map { o -> MacAudioTrackSnapshot in
            var bits: UInt32 = 0
            var eff: [UInt32] = []
            for (idx, maybeHost) in orderedHosts.enumerated() {
                if let h = maybeHost, o.routedHostIds.contains(h.hostId) {
                    bits |= (1 << UInt32(idx))
                    eff.append(UInt32(idx))
                }
            }
            let icon = o.kind == .headphones ? "ear" : (o.kind == .displaySpeaker ? "monitor" : (o.kind == .builtInSpeaker ? "laptop" : "speaker"))
            return MacAudioTrackSnapshot(
                id: "audio:\(o.globalId)",
                name: String(o.displayName.prefix(100)),
                icon: icon,
                volume: UInt32(min(100, max(0, o.volume))),
                muted: o.muted,
                routeBits: bits,
                routedHostIds: o.routedHostIds.sorted().map { MacStableIds.hostId($0) },
                active: a.focusedOutputId == o.globalId,
                effectiveHostIndices: eff,
                hint: (o.kind != .displaySpeaker && o.isSuspendedByDisconnect) ? "耳机断连保护" : o.hostShortName,
                local: o.isLocal,
                hostIndex: nil,
                acousticOffsetMs: a.userAcousticOffsetMs(for: o.globalId)
            )
        }
        let onlineMics = Array(a.mics.filter(\.isOnline).prefix(30))
        let focusedMicId = a.focusedMicGlobalId.flatMap { f in onlineMics.contains(where: { $0.globalId == f }) ? f : nil }
            ?? a.activeMicGlobalId.flatMap { act in onlineMics.contains(where: { $0.globalId == act }) ? act : nil }
            ?? onlineMics.first?.globalId
        let inputTracks = onlineMics.map { m -> MacAudioTrackSnapshot in
            let micSt = a.micState(for: m.globalId)
            let isRoutedActive = (m.globalId == a.activeMicGlobalId)
            var micBits: UInt32 = isRoutedActive ? receivers : 0
            if isRoutedActive, let localHostId, m.hostId != localHostId, !localHasVirtualMic {
                micBits &= ~(1 << 1)
            }
            return MacAudioTrackSnapshot(
                id: "audio:\(m.globalId)",
                name: String(m.displayName.prefix(100)),
                icon: "mic",
                volume: UInt32(min(100, max(0, micSt.volume))),
                muted: micSt.muted,
                routeBits: micBits,
                routedHostIds: [],
                active: m.globalId == focusedMicId,
                effectiveHostIndices: [],
                hint: m.hostShortName,
                local: m.hostId == localHostId,
                hostIndex: nil,
                acousticOffsetMs: 0.0
            )
        }
        let routingMode = (state.audioVolumeRoutingMode == .alwaysControlCursorMonitor)
            ? "always_cursor_monitor"
            : "follow_active_output"
        let volTarget = formatVolumeKeyTarget(state.volumeKeyTarget)
        return MacAudioSnapshot(
            hosts: hostTracks,
            outputs: outputTracks,
            inputs: inputTracks,
            master: MacAudioTrackSnapshot(
                id: "audio:master",
                name: a.collapsedMasterTargetTitle,
                icon: "sound",
                volume: UInt32(min(100, max(0, summary.volume))),
                muted: summary.muted
            ),
            routerViewMode: a.routerViewMode.rawValue,
            showInPanel: state.showAudioMixerInPanel,
            autoSpeakerAec: a.autoSpeakerAec,
            processing: a.aecCurrentlyActive,
            captureVolumeKeys: state.captureVolumeKeys,
            volumeRoutingMode: routingMode,
            volumeKeyTarget: volTarget,
            tapActive: state.volumeTapActive,
            bridgeStatus: a.virtualMicStatus.deviceName,
            focusedOutputId: a.focusedOutputId.isEmpty ? nil : "audio:\(a.focusedOutputId)",
            micLevel: min(1.0, max(0.0, a.micLevel)),
            micHint: a.micHint,
            sync: syncSnap
        )
    }

    private func resolveAudioHost(for raw: String) -> AudioMixerHostRow? {
        let noAudioPrefix = stripAudioPrefix(raw)
        let stripped = MacDisplaySelectorResolver.stripCanonicalPrefix(noAudioPrefix)
        let strippedLower = stripped.lowercased()
        for host in state.audioMixer.hosts {
            if host.hostId.caseInsensitiveCompare(stripped) == .orderedSame { return host }
            if "host:\(host.hostId)".caseInsensitiveCompare(noAudioPrefix) == .orderedSame { return host }
            if host.name.caseInsensitiveCompare(raw) == .orderedSame { return host }
            if strippedLower == "mac" && host.isLocal { return host }
            if strippedLower == "win" && !host.isLocal { return host }
        }
        return nil
    }

    func audioRescan() -> Result<AnyCodableValue, MacControlRpcError> {
        state.audioMixer.rescanVirtualMic()
        state.audioMixer.refreshDisplaysBinding()
        state.refreshVolumeKeyCapture()
        return .success(.object(["rescanned": .bool(true)]))
    }

    func audioCalibrate(endpointId: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let resolvedId = endpointId.map(stripAudioPrefix)
        if let resolvedId, !resolvedId.isEmpty,
           !state.audioMixer.outputs.contains(where: { $0.globalId == resolvedId }) {
            return .failure(.notFound("Audio output endpoint '\(endpointId!)' not found"))
        }
        state.audioMixer.triggerAcousticChirpCalibration(outputGlobalId: resolvedId)
        return .success(.object(["calibrating": .bool(true)]))
    }

    func audioDisconnectOutput(endpointId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let rawId = stripAudioPrefix(endpointId)
        guard state.audioMixer.outputs.contains(where: { $0.globalId == rawId }) else {
            return .failure(.notFound("Audio output '\(endpointId)' not found"))
        }
        state.audioMixer.disconnectAllOutputRoutes(outputGlobalId: rawId)
        return .success(.object(["disconnected": .bool(true), "endpoint_id": .string("audio:\(rawId)")]))
    }

    func audioSetRoute(sourceId: String, targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let a = state.audioMixer
        let srcRaw = stripAudioPrefix(sourceId)
        let dstRaw = stripAudioPrefix(targetId)
        // Case 1: host -> output
        if let host = resolveAudioHost(for: sourceId),
           let out = a.outputs.first(where: { $0.globalId == dstRaw || $0.displayName.caseInsensitiveCompare(dstRaw) == .orderedSame }) {
            a.focusedOutputId = out.globalId
            a.setOutputHostRoute(outputGlobalId: out.globalId, hostId: host.hostId, connected: enabled)
            return .success(.object(["routed": .bool(enabled), "source_id": .string(sourceId), "target_id": .string("audio:\(out.globalId)")]))
        }
        // Case 2: mic -> host (CLI canonical direction)
        if let mic = a.mics.first(where: { $0.globalId == srcRaw || $0.displayName.caseInsensitiveCompare(srcRaw) == .orderedSame }),
           let host = resolveAudioHost(for: targetId) {
            let currentlyEnabled = (a.activeMicGlobalId == mic.globalId && host.receivesActiveMic)
            if currentlyEnabled != enabled {
                a.toggleMicReceiver(micGlobalId: mic.globalId, hostId: host.hostId)
            }
            return .success(.object(["routed": .bool(enabled), "source_id": .string("audio:\(mic.globalId)"), "target_id": .string(targetId)]))
        }
        // Case 3: host -> mic (GPUI `ipc_adapter/commands.rs` mic route toggle direction)
        if let host = resolveAudioHost(for: sourceId),
           let mic = a.mics.first(where: { $0.globalId == dstRaw || $0.displayName.caseInsensitiveCompare(dstRaw) == .orderedSame }) {
            let currentlyEnabled = (a.activeMicGlobalId == mic.globalId && host.receivesActiveMic)
            if currentlyEnabled != enabled {
                a.toggleMicReceiver(micGlobalId: mic.globalId, hostId: host.hostId)
            }
            return .success(.object(["routed": .bool(enabled), "source_id": .string("audio:\(mic.globalId)"), "target_id": .string("audio:host:\(host.hostId)")]))
        }
        return .failure(.notFound("Audio route endpoints ('\(sourceId)' -> '\(targetId)') not found"))
    }

    func audioSetVolume(targetId: String, volume: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        let a = state.audioMixer
        let raw = stripAudioPrefix(targetId)
        if raw.lowercased() == "master" {
            let clamped = min(100, max(0, volume))
            a.commitCollapsedMasterVolume(clamped, showHud: false, hudDisplayId: nil)
            return .success(.object(["target_id": .string("audio:master"), "volume": .int(Int64(clamped))]))
        }
        if let host = resolveAudioHost(for: targetId) {
            a.commitHostVolume(hostId: host.hostId, volume: max(1, volume), showHud: false, hudDisplayId: nil)
            return .success(.object(["target_id": .string(targetId), "volume": .int(Int64(max(1, volume)))]))
        }
        if let out = a.outputs.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            a.commitOutputVolume(globalId: out.globalId, volume: volume, showHud: false, hudDisplayId: nil)
            return .success(.object(["target_id": .string("audio:\(out.globalId)"), "volume": .int(Int64(volume))]))
        }
        if let mic = a.mics.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            a.setMicVolume(globalId: mic.globalId, volume: volume)
            return .success(.object(["target_id": .string("audio:\(mic.globalId)"), "volume": .int(Int64(volume))]))
        }
        return .failure(.notFound("Audio target '\(targetId)' not found"))
    }

    func audioSetMute(targetId: String, muted: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let a = state.audioMixer
        let raw = stripAudioPrefix(targetId)
        if raw.lowercased() == "master" {
            if a.collapsedMasterSummary.muted != muted {
                a.toggleCollapsedMasterMute(showHud: false, hudDisplayId: nil)
            }
            return .success(.object(["target_id": .string("audio:master"), "muted": .bool(muted)]))
        }
        if let host = resolveAudioHost(for: targetId) {
            if host.muted != muted {
                a.toggleHostMute(hostId: host.hostId, showHud: false, hudDisplayId: nil)
            }
            return .success(.object(["target_id": .string(targetId), "muted": .bool(muted)]))
        }
        if let out = a.outputs.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            if out.muted != muted {
                a.toggleOutputMute(globalId: out.globalId, showHud: false, hudDisplayId: nil)
            }
            return .success(.object(["target_id": .string("audio:\(out.globalId)"), "muted": .bool(muted)]))
        }
        if let mic = a.mics.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            if a.micState(for: mic.globalId).muted != muted {
                a.toggleMicMute(globalId: mic.globalId)
            }
            return .success(.object(["target_id": .string("audio:\(mic.globalId)"), "muted": .bool(muted)]))
        }
        return .failure(.notFound("Audio target '\(targetId)' not found"))
    }

    func audioSetFocus(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> {
        let a = state.audioMixer
        let raw = stripAudioPrefix(targetId)
        if let out = a.outputs.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            a.focusedOutputId = out.globalId
            return .success(.object(["focused": .string("audio:\(out.globalId)")]))
        }
        if let mic = a.mics.first(where: { $0.globalId == raw || $0.displayName.caseInsensitiveCompare(raw) == .orderedSame }) {
            a.focusedMicGlobalId = mic.globalId
            return .success(.object(["focused": .string("audio:\(mic.globalId)")]))
        }
        return .failure(.notFound("Audio endpoint '\(targetId)' not found"))
    }

    func audioSetOptions(
        aec: Bool?,
        captureKeys: Bool?,
        routingMode: String?,
        viewMode: String?,
        showInPanel: Bool?,
        endpointId: String?,
        offsetMs: Double?
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        let a = state.audioMixer
        if let aec { a.autoSpeakerAec = aec }
        if let captureKeys {
            state.captureVolumeKeys = captureKeys
            state.refreshVolumeKeyCapture()
        }
        if let routingMode {
            state.audioVolumeRoutingMode = (routingMode == "always_cursor_monitor")
                ? .alwaysControlCursorMonitor
                : .followActiveOutputDevice
        }
        if let viewMode, let parsed = AudioRouterViewMode(rawValue: viewMode) {
            a.routerViewMode = parsed
        }
        if let showInPanel { state.showAudioMixerInPanel = showInPanel }
        if let offsetMs {
            guard let endpointId, !endpointId.isEmpty else {
                return .failure(.invalidParams("Parameter 'endpoint_id' is required when setting 'offset_ms'"))
            }
            let rawId = stripAudioPrefix(endpointId)
            a.setUserAcousticOffsetMs(outputGlobalId: rawId, offsetMs: offsetMs)
        }
        return .success(.object(["updated": .bool(true)]))
    }

    // MARK: - Domain 11: Global Hotkeys

    private func formatVolumeKeyTarget(_ target: VolumeKeyTarget) -> String {
        switch target {
        case .cursor: return "cursor"
        case .selected: return "selected"
        case .monitor(let id): return "monitor:\(id.uuidString)"
        }
    }

    private func formatInputHotkeyTarget(_ target: InputHotkeyTarget) -> String {
        switch target {
        case .cursor: return "cursor"
        case .selected: return "selected"
        case .allOnline: return "all"
        case .monitor(let id): return "monitor:\(id.uuidString)"
        }
    }

    private func parseVolumeKeyTarget(_ raw: String) -> VolumeKeyTarget? {
        let lower = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        switch lower {
        case "cursor", "@cursor": return .cursor
        case "selected", "@selected": return .selected
        default:
            if lower.hasPrefix("monitor:") {
                let idStr = String(raw.dropFirst(8))
                if let uuid = UUID(uuidString: idStr) { return .monitor(uuid) }
            }
            if let smart = findSmartController(byStableId: raw) { return .monitor(smart.id) }
            return nil
        }
    }

    func hotkeyList() -> MacHotkeysSnapshot {
        let bindings = state.inputHotkeyStore.allBindings()
        let kvmCombo = MacCanonicalHotkeyCodec.format(kvmConfig: state.softKvm.toggleHotkey)
        let kvmDefault = MacCanonicalHotkeyCodec.format(kvmConfig: .defaultToggle)
        let inputTarget = formatInputHotkeyTarget(state.inputHotkeyStore.inputHotkeyTarget)
        let slots: [MacHotkeySlotSnapshot] = [
            MacHotkeySlotSnapshot(
                slot: "kvm_toggle",
                combo: kvmCombo,
                defaultCombo: kvmDefault,
                target: nil,
                recording: state.softKvm.isRecordingCustomTrigger
            ),
            MacHotkeySlotSnapshot(slot: "brightness_up", combo: "", defaultCombo: "", target: formatVolumeKeyTarget(state.brightnessKeyTarget)),
            MacHotkeySlotSnapshot(slot: "brightness_down", combo: "", defaultCombo: "", target: formatVolumeKeyTarget(state.brightnessKeyTarget)),
            MacHotkeySlotSnapshot(slot: "input_dp", combo: bindings[.dp].map(MacCanonicalHotkeyCodec.format(binding:)) ?? "", defaultCombo: "", target: inputTarget),
            MacHotkeySlotSnapshot(slot: "input_hdmi1", combo: bindings[.hdmi1].map(MacCanonicalHotkeyCodec.format(binding:)) ?? "", defaultCombo: "", target: inputTarget),
            MacHotkeySlotSnapshot(slot: "input_hdmi2", combo: bindings[.hdmi2].map(MacCanonicalHotkeyCodec.format(binding:)) ?? "", defaultCombo: "", target: inputTarget),
            MacHotkeySlotSnapshot(slot: "input_usbc", combo: bindings[.usbc].map(MacCanonicalHotkeyCodec.format(binding:)) ?? "", defaultCombo: "", target: inputTarget),
        ]
        return MacHotkeysSnapshot(
            captureBrightnessKeys: state.captureBrightnessKeys,
            brightnessKeyTarget: formatVolumeKeyTarget(state.brightnessKeyTarget),
            captureVolumeKeys: state.captureVolumeKeys,
            volumeKeyTarget: formatVolumeKeyTarget(state.volumeKeyTarget),
            inputSwitchTarget: inputTarget,
            slots: slots
        )
    }

    func hotkeySet(slot: String, combo: String, target: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        switch slot {
        case "kvm_toggle":
            guard let parsed = MacCanonicalHotkeyCodec.parse(combo) else {
                return .failure(.invalidParams("Invalid hotkey combo '\(combo)'"))
            }
            let check = SoftKvmToggleHotkeyConfig.validate(keyCode: parsed.keyCode, modifierFlagsRaw: parsed.cgModifiersRaw)
            guard check.isValid else {
                return .failure(.invalidParams(check.errorMessage ?? "Invalid KVM toggle hotkey"))
            }
            let candidate = SoftKvmToggleHotkeyConfig(keyCode: parsed.keyCode, modifierFlagsRaw: parsed.cgModifiersRaw)
            if let conflict = KvmShortcutRules.detectConflict(for: candidate) {
                return .failure(.conflict(conflict))
            }
            state.softKvm.toggleHotkey = candidate
            return .success(.object(["slot": .string(slot), "combo": .string(parsed.canonicalString)]))

        case "brightness_up", "brightness_down":
            if let target, !target.isEmpty {
                guard let resolved = parseVolumeKeyTarget(target) else {
                    return .failure(.invalidParams("Invalid brightness target '\(target)'"))
                }
                state.brightnessKeyTarget = resolved
            }
            return .failure(.unsupportedPlatform("Custom brightness_up/brightness_down hotkeys are Windows-only (macOS uses native brightness keys)"))

        case "input_dp", "input_hdmi1", "input_hdmi2", "input_usbc":
            let sourceMap: [String: InputSource] = [
                "input_dp": .dp, "input_hdmi1": .hdmi1, "input_hdmi2": .hdmi2, "input_usbc": .usbc,
            ]
            guard let source = sourceMap[slot],
                  let parsed = MacCanonicalHotkeyCodec.parse(combo),
                  let binding = HotkeyBinding.makeValid(keyCode: UInt32(parsed.keyCode), carbonModifiers: parsed.carbonModifiers) else {
                return .failure(.invalidParams("Invalid input hotkey combo '\(combo)'"))
            }
            _ = state.inputHotkeyStore.setBinding(binding, for: source)
            if let target, !target.isEmpty {
                switch target.lowercased() {
                case "cursor", "@cursor": state.inputHotkeyStore.inputHotkeyTarget = .cursor
                case "selected", "@selected": state.inputHotkeyStore.inputHotkeyTarget = .selected
                case "all", "@all": state.inputHotkeyStore.inputHotkeyTarget = .allOnline
                default:
                    if let smart = findSmartController(byStableId: target) {
                        state.inputHotkeyStore.inputHotkeyTarget = .monitor(smart.id)
                    }
                }
            }
            return .success(.object(["slot": .string(slot), "combo": .string(MacCanonicalHotkeyCodec.format(binding: binding))]))

        default:
            return .failure(.invalidParams("Unknown hotkey slot '\(slot)'"))
        }
    }

    func hotkeyClear(slot: String) -> Result<AnyCodableValue, MacControlRpcError> {
        switch slot {
        case "kvm_toggle":
            state.softKvm.toggleHotkey = .defaultToggle
            return .success(.object(["slot": .string(slot), "reset_to_default": .bool(true)]))
        case "input_dp":
            _ = state.inputHotkeyStore.setBinding(nil, for: .dp)
        case "input_hdmi1":
            _ = state.inputHotkeyStore.setBinding(nil, for: .hdmi1)
        case "input_hdmi2":
            _ = state.inputHotkeyStore.setBinding(nil, for: .hdmi2)
        case "input_usbc":
            _ = state.inputHotkeyStore.setBinding(nil, for: .usbc)
        case "brightness_up", "brightness_down":
            return .failure(.unsupportedPlatform("Custom brightness hotkeys are Windows-only"))
        default:
            return .failure(.invalidParams("Unknown hotkey slot '\(slot)'"))
        }
        return .success(.object(["slot": .string(slot), "cleared": .bool(true)]))
    }

    func hotkeyReset(slot: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        if let slot, !slot.isEmpty {
            return hotkeyClear(slot: slot)
        }
        state.softKvm.toggleHotkey = .defaultToggle
        for source in InputSource.allCases {
            _ = state.inputHotkeyStore.setBinding(nil, for: source)
        }
        return .success(.object(["reset": .string("all")]))
    }

    // MARK: - Domain 12-15: Preferences, Diagnostics & Software Updater

    private func buildEngineDiagnosticsSnapshot() -> MacEngineDiagnosticsSnapshot {
        let abi = md_core_abi_version()
        let abiVersion = String(format: "%u.%u (0x%08X)", abi >> 16, abi & 0xFFFF, abi)
        let pod = state.softKvm.readCoreSnapshotPod() ?? state.audioMixer.readCoreSnapshotPod()
        let podPolling = pod.map { UInt32($0.header.kvm_polling_rate_hz) } ?? 0
        let pollingHz = podPolling > 0 ? podPolling : UInt32(max(0, state.softKvm.effectiveMousePollingHz))
        let peerRttUs: Int32 = state.peerLink.isConnected ? (pod?.header.min_peer_rtt_us ?? -1) : -1
        return MacEngineDiagnosticsSnapshot(
            abiVersion: abiVersion,
            audioBackend: state.audioMixer.audioBackend == .rustSyncV3 ? "rustSyncV3" : "legacy",
            kvmBackend: state.softKvm.kvmEngineBackend == .rustCoreV3 ? "rustCoreV3" : "legacy",
            transferBackend: state.clipboardSync.transferEngineBackend == .rustCoreV3 ? "rustCoreV3" : "legacy",
            transferProtocol: state.clipboardSync.negotiatedTransferProtocol == .v3RustBlake3Lz4 ? "v3-blake3-lz4" : "v2-legacy",
            kvmPollingHz: pollingHz,
            peerRttUs: peerRttUs
        )
    }

    private func buildDiagnosticsSnapshot() -> MacDiagnosticsSnapshot {
        MacDiagnosticsSnapshot(
            debugLogging: state.debugLoggingEnabled,
            logDirectory: AppLogger.shared.logDirectoryURL.path,
            engine: buildEngineDiagnosticsSnapshot()
        )
    }

    private func buildPreferencesSnapshot() -> MacPreferencesSnapshot {
        var theme = "glass"
        var appearance = "system"
        var embossDepth: UInt8 = 50
        var notifyFiles = true
        var notifyDevices = true
        var startupMode = "engine_and_tray"
        var showDisplayCard = true
        if let bridge = controlBridge,
           let cfgData = bridge.configGetJson(key: nil),
           let cfgObj = try? JSONDecoder().decode([String: AnyCodableValue].self, from: cfgData) {
            if let d = cfgObj["daemon"]?.objectValue, let sm = d["startup_mode"]?.stringValue { startupMode = sm }
            if let u = cfgObj["ui"]?.objectValue {
                if let t = u["theme"]?.stringValue { theme = t }
                if let a = u["appearance"]?.stringValue { appearance = a }
                if let e = u["emboss_depth"]?.intValue { embossDepth = UInt8(min(100, max(0, e))) }
                if let nf = u["notify_files"]?.boolValue { notifyFiles = nf }
                if let nd = u["notify_devices"]?.boolValue { notifyDevices = nd }
                if let panel = u["panel"]?.objectValue, let dc = panel["show_display_card"]?.boolValue {
                    showDisplayCard = dc
                }
            }
        }
        var targets: [MacLabeledTargetSnapshot] = [
            MacLabeledTargetSnapshot(id: "cursor", label: "跟随鼠标"),
            MacLabeledTargetSnapshot(id: "selected", label: "跟随面板"),
        ]
        for m in state.controllers {
            targets.append(MacLabeledTargetSnapshot(id: "monitor:\(m.id.uuidString)", label: state.resolvedMonitorName(for: m)))
        }
        for ext in state.externalControllers {
            targets.append(MacLabeledTargetSnapshot(id: "monitor:\(ext.id.uuidString)", label: ext.displayName))
        }
        return MacPreferencesSnapshot(
            launchAtLogin: state.launchAtLoginEnabled,
            launchAtLoginRequiresApproval: state.launchAtLoginStatus.requiresApproval,
            loginError: state.launchAtLoginError ?? "",
            startupMode: startupMode,
            showDockIcon: state.showDockIcon,
            theme: theme,
            appearance: appearance,
            embossDepth: embossDepth,
            showHud: state.showScreenHudOverlay,
            showMonitorVolumeOsd: state.showMonitorVolumeOsd,
            notifyFiles: notifyFiles,
            notifyDevices: notifyDevices,
            debugLogging: state.debugLoggingEnabled,
            captureBrightnessKeys: state.captureBrightnessKeys,
            brightnessUpKey: "",
            brightnessDownKey: "",
            brightnessTargets: targets,
            selectedBrightnessTargetId: formatVolumeKeyTarget(state.brightnessKeyTarget),
            panel: MacUiPanelSnapshot(
                showDisplayCard: showDisplayCard,
                showPictureControls: state.showPictureControlsInPanel,
                showDisplayPower: state.showDisplayPowerInPanel,
                showTopologyRebuild: state.showTopologyRebuildInPanel,
                showAudioMixer: state.showAudioMixerInPanel
            ),
            hudLevel: transientHudLevel,
            banner: transientBanner
        )
    }

    func diagReport(includeDisplayCompat: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let snap = buildDiagnosticsSnapshot()
        guard case .object(var dict) = try? AnyCodableValue.fromEncodable(snap) else {
            return .failure(.internalError("Failed to encode DiagnosticsSnapshot"))
        }
        dict["log_size"] = .string(state.logSizeDescription)
        if includeDisplayCompat {
            dict["display_compat_markdown"] = .string(state.buildSanitizedCompatibilityReportMarkdown())
        }
        return .success(.object(dict))
    }

    func diagExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let destURL: URL
        if let outputPath, !outputPath.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            destURL = URL(fileURLWithPath: (outputPath as NSString).expandingTildeInPath)
        } else {
            let formatter = DateFormatter()
            formatter.locale = Locale(identifier: "en_US_POSIX")
            formatter.dateFormat = "yyyyMMdd-HHmmss"
            destURL = AppLogger.shared.logDirectoryURL
                .appendingPathComponent("MiDisplay-Diagnostic-\(formatter.string(from: Date())).log")
        }
        do {
            try state.exportDiagnosticLog(to: destURL)
            let attrs = try? FileManager.default.attributesOfItem(atPath: destURL.path)
            let size = (attrs?[.size] as? NSNumber)?.int64Value ?? 0
            return .success(.object([
                "exported": .bool(true),
                "output_path": .string(destURL.path),
                "bytes": .int(size),
            ]))
        } catch {
            return .failure(.internalError("Failed to export diagnostic log: \(error.localizedDescription)"))
        }
    }

    func diagClearLogs() -> Result<AnyCodableValue, MacControlRpcError> {
        state.clearLogs()
        return .success(.object(["cleared": .bool(true)]))
    }

    func diagOpenLogs() -> Result<AnyCodableValue, MacControlRpcError> {
        state.openLogsInFinder()
        return .success(.object(["opened": .bool(true), "log_directory": .string(AppLogger.shared.logDirectoryURL.path)]))
    }

    func updateStatus() -> MacUpdaterSnapshot {
        var stateStr = "idle"
        var avail: String?
        var summary = "检查是否有新版本"
        var action = "check"
        var progress: UInt8?
        switch state.updateState {
        case .idle:
            break
        case .checking:
            stateStr = "checking"
            summary = "正在检查更新"
            action = ""
        case .upToDate(let v):
            stateStr = "up_to_date"
            summary = "已是最新版本 · \(v)"
        case .available(let v, _, _, _, _):
            stateStr = "available"
            avail = v
            summary = "可用版本 · \(v)"
            action = "install"
        case .downloading(let v, let p):
            stateStr = "downloading"
            avail = v
            progress = UInt8(min(100, max(0, Int((p * 100.0).rounded()))))
            summary = "正在下载 \(v) · \(progress!)%"
            action = "cancel"
        case .verifying(let v):
            stateStr = "verifying"
            avail = v
            summary = "正在校验 \(v)"
            action = ""
        case .installing(let v):
            stateStr = "installing"
            avail = v
            summary = "正在安装 \(v)"
            action = ""
        case .failed(let msg, _):
            stateStr = "error"
            summary = msg
        }
        return MacUpdaterSnapshot(
            currentVersion: state.currentAppVersion,
            state: stateStr,
            availableVersion: avail,
            summary: summary,
            actionLabel: action,
            sizeText: state.logSizeDescription,
            feedback: state.diagnosticLogNotice ?? "",
            progressPercent: progress,
            certChangeDetected: state.updateCertChangeDetected
        )
    }

    func updateCheck() -> Result<MacUpdaterSnapshot, MacControlRpcError> {
        if !state.isUpdateBusy {
            state.checkForUpdates()
        }
        return .success(updateStatus())
    }

    func updateInstall(allowCertChange: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        guard case .available(let version, _, _, _, _) = state.updateState else {
            return .failure(.conflict("No update is currently available to install (run update.check first)"))
        }
        state.installAvailableUpdate(allowCertChange: allowCertChange)
        return .success(.object(["installing": .bool(true), "version": .string(version)]))
    }

    func updateCancel() -> Result<AnyCodableValue, MacControlRpcError> {
        state.cancelUpdateDownload()
        return .success(.object(["cancelled": .bool(true)]))
    }

    // MARK: - Domain 16: AI Agent Gate & Keyed-BLAKE3 Audit Chain (STRICT §4.2)

    private func parseAuditTail(from jsonl: String) -> (entries: UInt64, tailSeq: UInt64, tailHash: String?) {
        let lines = jsonl.split(whereSeparator: \.isNewline).filter { !$0.trimmingCharacters(in: .whitespaces).isEmpty }
        guard let last = lines.last,
              let data = String(last).data(using: .utf8),
              let obj = try? JSONDecoder().decode([String: AnyCodableValue].self, from: data) else {
            return (UInt64(lines.count), UInt64(lines.count), nil)
        }
        let seq = obj["seq"]?.intValue.map { UInt64(max(0, $0)) } ?? UInt64(lines.count)
        let hash = obj["entry_hash"]?.stringValue ?? obj["hash"]?.stringValue
        return (UInt64(lines.count), seq, hash)
    }

    func agentStatus() -> MacAgentSnapshot {
        let pod = state.softKvm.readCoreSnapshotPod()
        let authLevel: String
        let sessionState: String
        if let agent = pod?.active_agent_session {
            switch UInt32(agent.auth_level) {
            case MD_AGENT_AUTH_OBSERVE_ONLY.rawValue: authLevel = "observe_only"
            case MD_AGENT_AUTH_INTERACTIVE.rawValue: authLevel = "interactive"
            default: authLevel = "off"
            }
            switch UInt32(agent.state) {
            case MD_AGENT_OBSERVE_ONLY.rawValue: sessionState = "observe_only"
            case MD_AGENT_ACTIVE.rawValue: sessionState = "active"
            case MD_AGENT_PAUSED_BY_HUMAN.rawValue: sessionState = "paused_by_human"
            case MD_AGENT_AWAITING_CONFIRM.rawValue: sessionState = "awaiting_confirm"
            default: sessionState = "idle"
            }
        } else {
            authLevel = "off"
            sessionState = "idle"
        }
        let auditJsonl = state.softKvm.rustSynergyBridge?.exportAuditJsonl() ?? ""
        let tail = parseAuditTail(from: auditJsonl)
        return MacAgentSnapshot(
            authLevel: authLevel,
            sessionState: sessionState,
            leaseId: nil,
            ttlRemainingMs: 0,
            sensitiveBoundary: nil,
            auditEntries: tail.entries,
            auditTailSeq: tail.tailSeq,
            auditTailHash: tail.tailHash
        )
    }

    func agentSetOff(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let flags = UInt32(MD_INTENT_ORIGIN_SYSTEM.rawValue) | UInt32(MD_INTENT_FLAG_CLI_ORIGIN)
        if let bridge = state.softKvm.rustSynergyBridge {
            let payload = reason.map { Data($0.utf8) } ?? Data()
            _ = bridge.dispatchIntent(
                kind: UInt32(MD_INTENT_AGENT_SET_AUTH_LEVEL.rawValue),
                flags: flags,
                intArg0: Int64(MD_AGENT_AUTH_OFF.rawValue),
                payload: payload
            )
        }
        return .success(.object(["auth_level": .string("off")]))
    }

    func agentPause(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let flags = UInt32(MD_INTENT_ORIGIN_SYSTEM.rawValue) | UInt32(MD_INTENT_FLAG_CLI_ORIGIN)
        if let bridge = state.softKvm.rustSynergyBridge {
            let payload = reason.map { Data($0.utf8) } ?? Data()
            _ = bridge.dispatchIntent(
                kind: UInt32(MD_INTENT_AGENT_PAUSE_SESSION.rawValue),
                flags: flags,
                payload: payload
            )
        }
        return .success(.object(["paused": .bool(true)]))
    }

    func agentRevoke(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        let flags = UInt32(MD_INTENT_ORIGIN_SYSTEM.rawValue) | UInt32(MD_INTENT_FLAG_CLI_ORIGIN)
        if let bridge = state.softKvm.rustSynergyBridge {
            let payload = reason.map { Data($0.utf8) } ?? Data()
            _ = bridge.dispatchIntent(
                kind: UInt32(MD_INTENT_AGENT_REVOKE_SESSION.rawValue),
                flags: flags,
                payload: payload
            )
        }
        return .success(.object(["revoked": .bool(true)]))
    }

    func agentRequestElevation(targetLevel: String, reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        // STRICT §4.2: NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED or elevate from RPC/CLI!
        AppLogger.shared.warning(
            "AgentGate 拦截非带外人工确认的提权请求: targetLevel=\(targetLevel)",
            category: .app
        )
        return .failure(.humanConfirmRequired(
            "Elevating AI Agent authorization to '\(targetLevel)' requires out-of-band physical human confirmation (CLI --yes cannot bypass AgentGate)"
        ))
    }

    func agentRequestResume(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        // STRICT §4.2: NEVER synthesize MD_INTENT_FLAG_USER_CONFIRMED or resume from RPC/CLI!
        AppLogger.shared.warning(
            "AgentGate 拦截非带外人工确认的租约恢复请求",
            category: .app
        )
        return .failure(.humanConfirmRequired(
            "Resuming an AI Agent lease requires out-of-band physical human confirmation (CLI --yes cannot bypass AgentGate)"
        ))
    }

    func agentAuditExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        guard let bridge = state.softKvm.rustSynergyBridge else {
            return .failure(.ipcUnavailable("Rust core AgentGate runtime is not initialized"))
        }
        guard let jsonl = bridge.exportAuditJsonl() else {
            return .failure(.internalError("Failed to export AgentGate audit chain"))
        }
        let tail = parseAuditTail(from: jsonl)
        if let outputPath, !outputPath.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            let url = URL(fileURLWithPath: (outputPath as NSString).expandingTildeInPath)
            do {
                try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
                try Data(jsonl.utf8).write(to: url, options: .atomic)
            } catch {
                return .failure(.internalError("Failed to write audit export to '\(url.path)': \(error.localizedDescription)"))
            }
            return .success(.object([
                "output_path": .string(url.path),
                "entries": .int(Int64(tail.entries)),
                "tail_seq": .int(Int64(tail.tailSeq)),
                "tail_hash": tail.tailHash.map { .string($0) } ?? .null,
            ]))
        }
        return .success(.object([
            "entries": .int(Int64(tail.entries)),
            "tail_seq": .int(Int64(tail.tailSeq)),
            "tail_hash": tail.tailHash.map { .string($0) } ?? .null,
            "jsonl": .string(jsonl),
        ]))
    }

    func agentAuditVerify(path: String?) -> Result<MacAgentAuditVerifyReport, MacControlRpcError> {
        guard let bridge = state.softKvm.rustSynergyBridge else {
            return .failure(.ipcUnavailable("Rust core AgentGate runtime is not initialized"))
        }
        let jsonl: String
        if let path, !path.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            let url = URL(fileURLWithPath: (path as NSString).expandingTildeInPath)
            guard let data = try? Data(contentsOf: url), let text = String(data: data, encoding: .utf8) else {
                return .failure(.notFound("Audit file '\(url.path)' not found or unreadable"))
            }
            jsonl = text
        } else {
            guard let live = bridge.exportAuditJsonl() else {
                return .failure(.internalError("Failed to export live AgentGate audit chain"))
            }
            jsonl = live
        }
        let tail = parseAuditTail(from: jsonl)
        if let verifiedCount = bridge.verifyAuditJsonl(jsonl) {
            return .success(MacAgentAuditVerifyReport(
                valid: true,
                entries: UInt64(verifiedCount),
                tailSeq: tail.tailSeq,
                tailHash: tail.tailHash,
                error: nil
            ))
        }
        return .success(MacAgentAuditVerifyReport(
            valid: false,
            entries: tail.entries,
            tailSeq: tail.tailSeq,
            tailHash: tail.tailHash,
            error: "Keyed-BLAKE3 audit chain integrity verification failed"
        ))
    }
}
