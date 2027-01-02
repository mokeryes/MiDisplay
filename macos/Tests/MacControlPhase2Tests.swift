import Carbon.HIToolbox
import Darwin
import Foundation
import MiDisplayCoreFFI

private struct MacControlPhase2Failure: Error, CustomStringConvertible {
    let description: String
}

private func p2Expect(_ condition: Bool, _ message: String = "assertion failed") throws {
    if !condition {
        throw MacControlPhase2Failure(description: message)
    }
}

private func p2ExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw MacControlPhase2Failure(description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))")
    }
}

private func p2DecodeObject(_ data: Data) throws -> [String: AnyCodableValue] {
    let value = try JSONDecoder().decode(AnyCodableValue.self, from: data)
    guard case .object(let dict) = value else {
        throw MacControlPhase2Failure(description: "Expected JSON object, got \(value)")
    }
    return dict
}

@MainActor
private final class Phase2MockBackend: MacControlBackend {
    var hostId: String = "MAC-P2-HOST"
    var engineVersion: String = "2.0.0"
    var engineCommit: String = "abc1234"

    var displays: [MacCanonicalDisplaySummary]
    var cursorId: String?
    var selectedId: String?
    var recordedCalls: [String] = []
    var lastRedactForAgent: Bool?
    var defaultPasteDir: String = "/Users/tester/Downloads"
    var lastPasteDestDir: String?
    var lastBlePairDryRun: Bool?
    var lastBlePairTokenReceived: String?
    var lastModeRequest: (UInt32?, Int?, Int?, Bool?)?
    var lastRefreshHz: Int?

    init() {
        self.displays = [
            MacCanonicalDisplaySummary(
                id: "disp:uuid:AAAA-1111",
                smartId: "smart:11111111-2222-3333-4444-555555555555",
                legacyToken: "1",
                name: "Redmi G Pro 27U",
                alias: "Main27U",
                isBuiltin: false,
                isPhysical: true,
                isSmart: true,
                isOnline: true,
                isActive: true,
                isMain: true,
                isOff: false,
                canTurnOff: true,
                width: 3840,
                height: 2160,
                refreshRateHz: 160,
                rotationDegrees: 0,
                canRotate: true,
                channel: "ble+adb",
                brightness: 72,
                contrast: 50,
                activeInputCode: 29,
                supportsInputSwitch: true,
                ports: []
            ),
            MacCanonicalDisplaySummary(
                id: "disp:uuid:BBBB-2222",
                smartId: nil,
                legacyToken: "2",
                name: "Dell U2723QE",
                alias: nil,
                isBuiltin: false,
                isPhysical: true,
                isSmart: false,
                isOnline: true,
                isActive: true,
                isMain: false,
                isOff: false,
                canTurnOff: true,
                width: 3840,
                height: 2160,
                refreshRateHz: 60,
                rotationDegrees: 0,
                canRotate: true,
                channel: "ddc",
                brightness: 60,
                contrast: 75,
                activeInputCode: 15,
                supportsInputSwitch: true,
                ports: []
            ),
        ]
        self.cursorId = "disp:uuid:AAAA-1111"
        self.selectedId = "disp:uuid:AAAA-1111"
    }

    // Phase 1 required stubs
    func daemonStatus() -> MacDaemonStatusPayload {
        MacDaemonStatusPayload(
            pid: 9001, version: engineVersion, commit: engineCommit,
            uptimeSeconds: 42, mode: "headless", uiConnected: false,
            configPath: "/tmp/p2/config.toml", ipcPath: "/tmp/p2/control.sock",
            memoryRssBytes: 16_000_000, rustCoreAbi: "1.0"
        )
    }
    func requestDaemonStop(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("daemon.stop")
        return .success(.object(["stopping": .bool(true)]))
    }
    func requestDaemonRestart(graceful: Bool, restoreDisplays: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("daemon.restart")
        return .success(.object(["restarting": .bool(true)]))
    }
    func daemonPermissions(refresh: Bool) -> MacPermissionsPayload {
        MacPermissionsPayload(
            accessibility: true, mediaKeyTapActive: true,
            bluetooth: "allowed", localNetwork: "granted",
            launchAtLogin: false, launchAtLoginRequiresApproval: false
        )
    }
    func openPermissionSettings(kind: String) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("daemon.open_permission_settings:\(kind)")
        return .success(.object(["opened": .string(kind)]))
    }
    func configGet(key: String?) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object([:])) }
    func configSet(entries: [String: AnyCodableValue], dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func configUnset(keys: [String]) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func configValidate(tomlText: String?) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["valid": .bool(true)])) }
    func configReload() -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["reloaded": .bool(true)])) }
    func configExport(format: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["format": .string(format)])) }
    func configMigrate(checkOnly: Bool, force: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("config.migrate:\(checkOnly)")
        return .success(.object(["check_only": .bool(checkOnly)]))
    }
    func listDisplays() -> [MacCanonicalDisplaySummary] { displays }
    func cursorDisplayId() -> String? { cursorId }
    func selectedDisplayId() -> String? { selectedId }
    func refreshDisplays(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func selectDisplay(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { selectedId = targetId; return .success(.object(["id": .string(targetId)])) }
    func setDisplayBrightness(targetId: String, value: Int) -> Result<Int, MacControlRpcError> { .success(value) }
    func setDisplayPower(targetId: String, on: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["on": .bool(on)])) }
    func wakeAllDisplays() -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func setDisplayInput(targetId: String, input: String, sync: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["input": .string(input)])) }
    func setDisplayPicture(targetId: String, mode: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["mode": .string(mode)])) }
    func setDisplayDimming(targetId: String, level: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["level": .string(level)])) }
    func setDisplayContrast(targetId: String, value: Int) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["contrast": .int(Int64(value))])) }
    func setDisplayRotation(targetId: String, degrees: Int) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["degrees": .int(Int64(degrees))])) }
    func setDisplayMode(targetId: String, modeId: UInt32?, width: Int?, height: Int?, hidpi: Bool?) -> Result<AnyCodableValue, MacControlRpcError> {
        lastModeRequest = (modeId, width, height, hidpi)
        recordedCalls.append("display.set_mode")
        return .success(.object(["ok": .bool(true)]))
    }
    func setDisplayRefreshRate(targetId: String, hz: Int) -> Result<AnyCodableValue, MacControlRpcError> {
        lastRefreshHz = hz
        recordedCalls.append("display.set_refresh_rate:\(hz)")
        return .success(.object(["hz": .int(Int64(hz))]))
    }
    func identifyDisplay(targetId: String?) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func renameDisplay(targetId: String, name: String) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("display.rename:\(targetId):\(name)")
        return .success(.object(["display_id": .string(targetId), "name": .string(name)]))
    }
    func setDisplayPortHost(targetId: String, port: String, host: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func setDisplayBackend(targetId: String, backend: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func setDisplayInches(targetId: String, inches: Double?) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func probeDisplayDdc(targetId: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func swapDisplayBindings(targetAId: String, targetBId: String) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }
    func rebuildDisplayTopology(targetId: String?, proxyViaPeer: Bool) -> Result<AnyCodableValue, MacControlRpcError> { .success(.object(["ok": .bool(true)])) }

    // Phase 2 overrides
    func canonicalSnapshot(
        domains: Set<String>?,
        seq: UInt64,
        structuralRev: UInt64,
        redactSensitiveForAgent: Bool
    ) -> Result<AnyCodableValue, MacControlRpcError> {
        lastRedactForAgent = redactSensitiveForAgent
        let clipHistory: [MacClipboardHistoryItemSnapshot] = redactSensitiveForAgent ? [] : [
            MacClipboardHistoryItemSnapshot(
                id: "clip:1",
                title: "Screenshot.png",
                detail: "Mac · 19:00",
                kind: "image",
                sourceHost: "host:\(hostId)",
                timestampMs: 1_700_000_000_000,
                byteSize: 2048,
                thumbnailJpegB64: "/9j/4AAQSkZJRg==",
                actions: ["copy"]
            ),
        ]
        let snap = MacCanonicalStateSnapshot(
            schemaVersion: macCanonicalSnapshotSchemaVersion,
            hostId: "host:\(hostId)",
            platform: "macos",
            seq: seq,
            structuralRev: structuralRev,
            tsUtcMs: 1_700_000_000_123,
            daemon: MacCanonicalDaemonSnapshot(
                pid: 9001, version: engineVersion, commit: engineCommit,
                hostId: "host:\(hostId)", platform: "macos", uptimeS: 42,
                mode: "headless", uiConnected: false,
                configPath: "/tmp/p2/config.toml", statePath: "/tmp/p2/state.json",
                ipcPath: "/tmp/p2/control.sock", agentIpcPath: "/tmp/p2/agent.sock",
                memoryRssBytes: 16_000_000, rustCore: "1.0"
            ),
            ui: MacUiStatusSnapshot(
                connected: true,
                clients: [MacUiClientInfo(pid: 9002, clientVersion: "2.0.0", openWindows: ["center"], activePage: "displays")],
                openWindows: ["center"],
                activePage: "displays"
            ),
            displays: [
                MacDisplaySnapshot(
                    id: "disp:uuid:AAAA-1111",
                    smartId: "smart:11111111-2222-3333-4444-555555555555",
                    name: "Redmi G Pro 27U",
                    alias: "Main27U",
                    kind: "smart",
                    isBuiltin: false,
                    isPhysical: true,
                    isMain: true,
                    isSmart: true,
                    isDdc: false,
                    isOnline: true,
                    isConnected: true,
                    isOff: false,
                    canTurnOff: true,
                    isSelected: true,
                    isCursor: true,
                    width: 3840,
                    height: 2160,
                    refreshRateHz: 160,
                    mmW: 600,
                    mmH: 340,
                    channel: "ble+adb",
                    brightness: 72,
                    contrast: 50,
                    activeInputCode: 29,
                    supportsInputSwitch: true,
                    rotationDegrees: 0,
                    canRotate: true,
                    statusText: "已连接",
                    phaseText: "",
                    pictureMode: "standard",
                    hdr: true,
                    dimmingLevel: "medium",
                    probing: false,
                    syncInput: false,
                    multiDisplaySyncAvailable: true,
                    canSwap: false,
                    canRebuild: true,
                    ports: [MacDisplayPortSnapshot(code: 29, opcode: 0x60, label: "DP", host: "mac", active: true, detected: true)],
                    modes: [MacDisplayModeSnapshot(id: "3840x2160@hidpi", width: 1920, height: 1080, pixelWidth: 3840, pixelHeight: 2160, hidpi: true, ratesHz: [60, 120, 160], active: true)],
                    ddc: nil,
                    smart: MacDisplaySmartToolsSnapshot(
                        adbEnabled: true,
                        adbAddress: "192.168.1.50:5555",
                        adbScanning: false,
                        adbAvailable: true,
                        discoveredAddresses: [],
                        bleEnabled: true,
                        blePaired: true,
                        hasBleToken: true,
                        bleDeviceId: "A1B2C3D4",
                        bleSearching: false,
                        bleRepairAvailable: false,
                        discoveredBleDevices: [],
                        busy: false,
                        feedback: ""
                    )
                ),
            ],
            displaysOverflow: false,
            selectedDisplayId: selectedId,
            syncInputSwitch: false,
            hardware: MacHardwareHandoffSnapshot(
                panels: [MacHardwarePanelSnapshot(id: "smart:11111111-2222-3333-4444-555555555555", name: "Redmi G Pro 27U", inputCode: 29, online: true, ports: [23, 24, 29, 30], rebuildPorts: [29])],
                busy: false,
                cancelId: nil,
                status: "",
                rebuildSupported: true,
                rebuildHint: ""
            ),
            layout: MacLayoutSnapshot(
                tiles: [
                    MacLayoutTileSnapshot(
                        id: "disp:uuid:AAAA-1111",
                        name: "Redmi G Pro 27U",
                        hostId: "host:\(hostId)",
                        hostIndex: 1,
                        xMm: 0,
                        yMm: 0,
                        wMm: 600,
                        hMm: 340
                    ),
                ],
                localSeamWarp: true,
                seamWarpRecommended: false,
                calibrationActive: false,
                calibrationInitiator: false,
                calibrationAvailable: true,
                canUndo: false
            ),
            topology: MacCanonicalTopologySnapshot(
                monitors: [
                    MacTopologyMonitorSnapshot(
                        id: "topo:1",
                        displayId: "disp:uuid:AAAA-1111",
                        name: "Redmi G Pro 27U",
                        pnp: "XMI",
                        week: 12,
                        year: 2025,
                        mmW: 600,
                        mmH: 340,
                        pxW: 3840,
                        pxH: 2160,
                        hz: 160,
                        portrait: false,
                        builtin: false,
                        merged: false,
                        needsActiveChoice: false,
                        suspectGroupId: nil,
                        suspectIsSplitPrompt: false,
                        suspectHint: "",
                        off: false,
                        offline: false,
                        activeOnLocal: true,
                        connectedLocally: true,
                        hardwareSwitchKind: "smart",
                        needsSmartPairing: false,
                        remoteBrightness: nil,
                        desktopUm: [0, 0, 600_000, 340_000],
                        ports: [
                            MacTopologyPortSnapshot(
                                id: "port:topo:1:dp",
                                label: "DP",
                                kind: "dp",
                                host: "mac",
                                confirmed: true,
                                active: true,
                                detected: true,
                                canActivate: true
                            ),
                        ]
                    ),
                ],
                hosts: [MacTopologyHostSnapshot(id: "host:\(hostId)", hostIndex: 1, name: "Mac", local: true, online: true)],
                suspectCount: 0,
                undoMergeId: nil
            ),
            peer: peerStatus(),
            kvm: kvmStatus(),
            clipboard: MacClipboardSnapshot(
                enabled: true,
                defaultPasteDirectory: defaultPasteDir,
                armedOffer: nil,
                history: clipHistory
            ),
            transfer: MacTransferSnapshot(
                active: [],
                finished: [
                    MacTransferItemSnapshot(
                        id: "xfer:7",
                        title: "report.pdf",
                        detail: "Mac · 19:01 · 接收 · 12 KB · 已完成",
                        kind: "document",
                        direction: "receive",
                        state: "completed",
                        progressPercent: nil,
                        bytesTransferred: 12_288,
                        totalBytes: 12_288,
                        speedBps: 1_048_576,
                        timestampMs: 1_700_000_000_500,
                        localPath: "/Users/tester/Downloads/report.pdf",
                        thumbnailJpegB64: nil,
                        actions: ["dismiss", "reveal"]
                    ),
                ],
                defaultPasteDirectory: defaultPasteDir,
                protocolName: "v3-blake3-lz4"
            ),
            audio: MacAudioSnapshot(
                hosts: [MacAudioTrackSnapshot(id: "audio:host:\(hostId)", name: "Mac", icon: "mac", volume: 80, muted: false, routeBits: 0, routedHostIds: [], active: false, effectiveHostIndices: [], hint: "macOS", local: true, hostIndex: 1, acousticOffsetMs: 0.0)],
                outputs: [MacAudioTrackSnapshot(id: "audio:out-1", name: "Built-in", icon: "laptop", volume: 65, muted: false, routeBits: 2, routedHostIds: ["host:\(hostId)"], active: true, effectiveHostIndices: [1], hint: "Mac", local: true, hostIndex: nil, acousticOffsetMs: 0.0)],
                inputs: [],
                master: MacAudioTrackSnapshot(id: "audio:master", name: "主音量", icon: "sound", volume: 65, muted: false),
                routerViewMode: "matrix",
                showInPanel: true,
                autoSpeakerAec: true,
                processing: false,
                captureVolumeKeys: true,
                volumeRoutingMode: "follow_active_output",
                volumeKeyTarget: "cursor",
                tapActive: true,
                bridgeStatus: "",
                focusedOutputId: "audio:out-1",
                micLevel: 0.0,
                micHint: "",
                sync: MacAudioSyncTelemetrySnapshot(backend: "rustSyncV3", mode: "solo", codec: "pcm16", secure: true, clockSynced: true, clockOffsetUs: 0, syncErrorUs: 0, calibration: "idle", hint: "")
            ),
            hotkeys: MacHotkeysSnapshot(
                captureBrightnessKeys: true,
                brightnessKeyTarget: "cursor",
                captureVolumeKeys: true,
                volumeKeyTarget: "cursor",
                inputSwitchTarget: "cursor",
                slots: [MacHotkeySlotSnapshot(slot: "kvm_toggle", combo: "Ctrl+Cmd+K", defaultCombo: "Ctrl+Cmd+K", target: nil, recording: false)]
            ),
            preferences: MacPreferencesSnapshot(),
            permissions: MacCanonicalPermissionsSnapshot(
                accessibility: true,
                mediaKeyTapActive: true,
                bluetooth: "authorized",
                bluetoothAuthorized: true,
                localNetwork: "granted",
                firewallAllowed: true,
                launchAtLogin: false,
                launchAtLoginRequiresApproval: false
            ),
            updater: updateStatus(),
            diag: MacDiagnosticsSnapshot(),
            agent: agentStatus()
        )
        guard let encoded = try? AnyCodableValue.fromEncodable(snap) else {
            return .failure(.internalError("encode failed"))
        }
        return .success(encoded)
    }

    func uiStatus() -> MacUiStatusSnapshot {
        MacUiStatusSnapshot(connected: false, clients: [], openWindows: [], activePage: nil)
    }
    func launchUi(action: String?, surface: String?, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("ui.launch:\(action ?? ""):\(surface ?? "")")
        return .success(.object(["launched": .bool(true)]))
    }
    func sendUiDirective(action: String, params: [String: AnyCodableValue]) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("ui.directive:\(action)")
        return .success(.object(["delivered": .bool(true), "action": .string(action)]))
    }

    func blePair(targetId: String, deviceId: String, tokenSecret: String?, hasToken: Bool, dryRun: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        lastBlePairDryRun = dryRun
        lastBlePairTokenReceived = tokenSecret
        recordedCalls.append("display.ble_pair")
        return .success(.object([
            "display_id": .string(targetId),
            "device_id": .string(deviceId),
            "dry_run": .bool(dryRun),
            "has_token": .bool(hasToken),
            "paired": .bool(!dryRun),
        ]))
    }

    func clipboardPasteArmed(destDir: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        lastPasteDestDir = destDir
        recordedCalls.append("clipboard.paste_armed")
        // Verify one-shot override never mutates defaultPasteDir!
        return .success(.object([
            "pasting": .bool(true),
            "dest_dir": .string(destDir ?? defaultPasteDir),
        ]))
    }

    func clipboardHistory(limit: Int?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("clipboard.history")
        return .success(.object(["items": .array([]), "count": .int(0)]))
    }

    func clipboardOpenPasteDir(path: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("clipboard.open_paste_dir:\(path ?? "default")")
        return .success(.object(["opened": .bool(true), "path": .string(path ?? defaultPasteDir)]))
    }

    func audioSetRoute(sourceId: String, targetId: String, enabled: Bool) -> Result<AnyCodableValue, MacControlRpcError> {
        let isMicToHost = sourceId.contains("mic-1") && targetId.contains("host:")
        let isHostToMic = sourceId.contains("host:") && targetId.contains("mic-1")
        let isHostToOut = sourceId.contains("host:") && targetId.contains("out-1")
        guard isMicToHost || isHostToMic || isHostToOut else {
            return .failure(.notFound("Audio route endpoints ('\(sourceId)' -> '\(targetId)') not found"))
        }
        recordedCalls.append("audio.set_route:\(sourceId)->\(targetId):\(enabled)")
        return .success(.object(["routed": .bool(enabled), "source_id": .string(sourceId), "target_id": .string(targetId)]))
    }

    func agentSetOff(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.set_off")
        return .success(.object(["auth_level": .string("off")]))
    }
    func agentPause(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.pause")
        return .success(.object(["paused": .bool(true)]))
    }
    func agentRevoke(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.revoke")
        return .success(.object(["revoked": .bool(true)]))
    }
    func agentRequestElevation(targetLevel: String, reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.request_elevation:\(targetLevel)")
        return .failure(.humanConfirmRequired("Agent elevation to '\(targetLevel)' requires explicit physical confirmation"))
    }
    func agentRequestResume(reason: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.request_resume")
        return .failure(.humanConfirmRequired("Resuming AI Agent requires explicit physical confirmation"))
    }
    func agentAuditExport(outputPath: String?) -> Result<AnyCodableValue, MacControlRpcError> {
        recordedCalls.append("agent.audit_export:\(outputPath ?? "inband")")
        return .success(.object(["entries": .int(0), "jsonl": .string("")]))
    }
    func agentAuditVerify(path: String?) -> Result<MacAgentAuditVerifyReport, MacControlRpcError> {
        recordedCalls.append("agent.audit_verify")
        return .success(MacAgentAuditVerifyReport(valid: true, entries: 0, tailSeq: 0, tailHash: nil, error: nil))
    }
}

/// Connect to a POSIX Unix Domain Socket, send a single JSON-RPC line, and read one line back.
private final class SimpleUdsJsonRpcClient {
    let fd: Int32
    private var readBuffer = Data()

    init(socketPath: String) throws {
        let sock = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard sock >= 0 else {
            throw MacControlPhase2Failure(description: "socket() failed: errno=\(errno)")
        }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = Array(socketPath.utf8)
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path) - 1
        guard pathBytes.count <= maxLen else {
            Darwin.close(sock)
            throw MacControlPhase2Failure(description: "UDS path too long: \(socketPath)")
        }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: UInt8.self, capacity: maxLen + 1) { dst in
                for i in 0..<pathBytes.count {
                    dst[i] = pathBytes[i]
                }
                dst[pathBytes.count] = 0
            }
        }
        let addrLen = socklen_t(MemoryLayout<sockaddr_un>.size)
        let rc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(sock, sa, addrLen)
            }
        }
        guard rc == 0 else {
            let err = errno
            Darwin.close(sock)
            throw MacControlPhase2Failure(description: "connect(\(socketPath)) failed: errno=\(err)")
        }
        var tv = timeval(tv_sec: 3, tv_usec: 0)
        _ = setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        _ = setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        self.fd = sock
    }

    deinit {
        Darwin.close(fd)
    }

    func sendLine(_ text: String) throws {
        let data = Data((text + "\n").utf8)
        try data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var offset = 0
            while offset < raw.count {
                let n = Darwin.write(fd, base.advanced(by: offset), raw.count - offset)
                if n <= 0 {
                    throw MacControlPhase2Failure(description: "write() failed: errno=\(errno)")
                }
                offset += n
            }
        }
    }

    func readLine() throws -> String {
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            if let nlIdx = readBuffer.firstIndex(of: 0x0A) {
                let lineData = readBuffer.subdata(in: 0..<nlIdx)
                readBuffer.removeSubrange(0...nlIdx)
                return String(data: lineData, encoding: .utf8) ?? ""
            }
            let n = Darwin.read(fd, &chunk, chunk.count)
            if n <= 0 {
                throw MacControlPhase2Failure(description: "read() failed or EOF: n=\(n), errno=\(errno)")
            }
            readBuffer.append(contentsOf: chunk[0..<n])
        }
    }
}

func runMacControlPhase2Tests() {
    var passed = 0
    var failed = 0

    func check(_ name: String, _ block: @MainActor () throws -> Void) {
        do {
            try MainActor.assumeIsolated {
                try block()
            }
            passed += 1
        } catch {
            failed += 1
            fputs("FAIL [MacControlPhase2]: \(name) -> \(error)\n", stderr)
        }
    }

    // 1. AgentGate fail-closed allowlist parity (Spec §§3.2, 3.3, 4.2)
    check("AgentGate: fail-closed deny on clipboard.history, ui.*, mutating methods, and output_path writes") {
        let backend = Phase2MockBackend()
        let dispatcher = MacControlRpcDispatcher(backend: backend)

        // Read-only methods allowed on agent channel
        for method in [
            "rpc.hello", "daemon.status", "daemon.permissions", "ui.status",
            "state.snapshot", "display.list", "layout.get", "topology.get",
            "peer.status", "peer.scan", "kvm.status", "clipboard.status",
            "transfer.list", "audio.status", "hotkey.list", "diag.report",
            "update.check", "update.status", "agent.status", "agent.audit_verify",
        ] {
            try p2Expect(
                MacControlRpcDispatcher.isAgentReadOnlyMethod(method, params: [:]),
                "\(method) should be agent read-only"
            )
        }

        // clipboard.history MUST be denied on agent channel (sensitive user clipboard content)
        try p2Expect(
            !MacControlRpcDispatcher.isAgentReadOnlyMethod("clipboard.history", params: [:]),
            "clipboard.history must NOT be agent read-only"
        )
        let clipRes = dispatcher.dispatchMethod(
            method: "clipboard.history",
            paramsData: Data("{}".utf8),
            channel: .agent,
            effectiveActor: .agent
        )
        guard case .rpcError(let errData) = clipRes else {
            throw MacControlPhase2Failure(description: "Expected rpcError for agent clipboard.history")
        }
        let errObj = try p2DecodeObject(errData)
        try p2ExpectEqual(errObj["code"]?.intValue, -32003)
        try p2ExpectEqual(errObj["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

        // agent.audit_export: in-band allowed, filesystem output_path DENIED for agent
        try p2Expect(MacControlRpcDispatcher.isAgentReadOnlyMethod("agent.audit_export", params: [:]))
        try p2Expect(MacControlRpcDispatcher.isAgentReadOnlyMethod("agent.audit_export", params: ["output_path": .null]))
        try p2Expect(MacControlRpcDispatcher.isAgentReadOnlyMethod("agent.audit_export", params: ["output_path": .string("  ")]))
        try p2Expect(!MacControlRpcDispatcher.isAgentReadOnlyMethod("agent.audit_export", params: ["output_path": .string("/tmp/out.jsonl")]))

        // config.migrate: check_only allowed, mutating denied
        try p2Expect(MacControlRpcDispatcher.isAgentReadOnlyMethod("config.migrate", params: ["check_only": .bool(true)]))
        try p2Expect(!MacControlRpcDispatcher.isAgentReadOnlyMethod("config.migrate", params: ["check_only": .bool(false)]))
        try p2Expect(!MacControlRpcDispatcher.isAgentReadOnlyMethod("config.migrate", params: [:]))

        // All UI directives + mutating domain ops MUST be denied for agent
        let deniedForAgent = [
            "ui.open", "ui.close", "ui.toggle", "ui.quit", "ui.preview_hud", "ui.test_notice", "ui.launch",
            "display.ble_pair", "display.adb_set_address", "display.ddc_reprobe", "display.handoff_switch",
            "layout.set_positions", "layout.undo", "topology.merge", "topology.set_port_host",
            "peer.connect", "peer.forget", "kvm.set_enabled", "kvm.focus_host",
            "clipboard.paste_armed", "clipboard.clear_history", "transfer.cancel", "transfer.reveal",
            "audio.set_volume", "audio.set_route", "hotkey.set", "diag.clear_logs",
            "update.download", "agent.set_off", "agent.pause", "agent.revoke",
            "agent.request_elevation", "agent.request_resume",
        ]
        for method in deniedForAgent {
            try p2Expect(
                !MacControlRpcDispatcher.isAgentReadOnlyMethod(method, params: [:]),
                "\(method) must be denied for unprivileged agent"
            )
        }
    }

    // 2. Strict §4.2 agent.* non-escalation (human channel still returns HUMAN_CONFIRM_REQUIRED)
    check("Agent §4.2: request_elevation accepts observe/observe_only/interactive and fails closed with -32003 HUMAN_CONFIRM_REQUIRED") {
        let backend = Phase2MockBackend()
        let dispatcher = MacControlRpcDispatcher(backend: backend)

        for level in ["observe", "observe_only", "interactive"] {
            let res = dispatcher.dispatchMethod(
                method: "agent.request_elevation",
                paramsData: Data("{\"target_level\":\"\(level)\"}".utf8),
                channel: .control,
                effectiveActor: .human
            )
            guard case .rpcError(let data) = res else {
                throw MacControlPhase2Failure(description: "Expected HUMAN_CONFIRM_REQUIRED for level \(level)")
            }
            let obj = try p2DecodeObject(data)
            try p2ExpectEqual(obj["code"]?.intValue, -32003, "code for \(level)")
            try p2ExpectEqual(obj["data"]?.objectValue?["code"]?.stringValue, "HUMAN_CONFIRM_REQUIRED", "machine code for \(level)")
        }

        // Invalid target_level rejected with -32602 INVALID_PARAMS
        let badRes = dispatcher.dispatchMethod(
            method: "agent.request_elevation",
            paramsData: Data("{\"target_level\":\"root\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .rpcError(let badData) = badRes else {
            throw MacControlPhase2Failure(description: "Expected INVALID_PARAMS for unknown target_level")
        }
        try p2ExpectEqual(try p2DecodeObject(badData)["code"]?.intValue, -32602)

        // agent.request_resume also returns -32003 HUMAN_CONFIRM_REQUIRED
        let resumeRes = dispatcher.dispatchMethod(
            method: "agent.request_resume",
            paramsData: Data("{}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .rpcError(let resumeData) = resumeRes else {
            throw MacControlPhase2Failure(description: "Expected HUMAN_CONFIRM_REQUIRED for agent.request_resume")
        }
        try p2ExpectEqual(try p2DecodeObject(resumeData)["data"]?.objectValue?["code"]?.stringValue, "HUMAN_CONFIRM_REQUIRED")

        // De-escalation (set_off / pause / revoke) succeeds on human control channel
        for method in ["agent.set_off", "agent.pause", "agent.revoke"] {
            let res = dispatcher.dispatchMethod(method: method, paramsData: Data("{}".utf8), channel: .control, effectiveActor: .human)
            guard case .result = res else {
                throw MacControlPhase2Failure(description: "Expected success for human \(method)")
            }
        }
    }

    // 3. Canonical 16-domain state.snapshot schema, clipboard/transfer field names, redaction, and structural_rev invariance
    check("CanonicalStateSnapshot: 16 domains, exact field names, zero secrets, agent redaction, structural_rev invariance") {
        let backend = Phase2MockBackend()
        let dispatcher = MacControlRpcDispatcher(backend: backend)

        // Emit dynamic non-structural events -> seq advances, structural_rev MUST stay 0!
        dispatcher.emitEvent(topic: "display", kind: "display.brightness_changed", structural: false, payload: .object(["brightness": .int(50)]))
        dispatcher.emitEvent(topic: "audio", kind: "audio.volume_changed", structural: false, payload: .object(["volume": .int(40)]))
        try p2ExpectEqual(dispatcher.lastEventSeq, 2)
        try p2ExpectEqual(dispatcher.structuralRev, 0, "dynamic events must never bump structural_rev")

        // Emit structural event -> structural_rev increments to 1
        dispatcher.emitEvent(topic: "topology", kind: "topology.changed", structural: true, payload: .object([:]))
        try p2ExpectEqual(dispatcher.lastEventSeq, 3)
        try p2ExpectEqual(dispatcher.structuralRev, 1, "structural event must bump structural_rev")

        // Human snapshot contains full clipboard history + transfer archive with frozen field names
        let humanRes = dispatcher.dispatchMethod(method: "state.snapshot", paramsData: Data("{}".utf8), channel: .control, effectiveActor: .human)
        guard case .result(let humanBytes) = humanRes else {
            throw MacControlPhase2Failure(description: "Human state.snapshot failed")
        }
        if let dumpPath = ProcessInfo.processInfo.environment["MIDISPLAY_DUMP_SNAPSHOT_JSON_PATH"], !dumpPath.isEmpty {
            try humanBytes.write(to: URL(fileURLWithPath: dumpPath))
        }
        try p2ExpectEqual(backend.lastRedactForAgent, false)
        let rawText = String(data: humanBytes, encoding: .utf8) ?? ""
        for forbiddenSecret in ["\"token_secret\":", "\"ble_token\":", "\"shared_secret\":", "\"private_key\":"] {
            try p2Expect(!rawText.contains(forbiddenSecret), "Snapshot must NEVER contain secret key \(forbiddenSecret)")
        }

        let snapObj = try p2DecodeObject(humanBytes)
        try p2ExpectEqual(snapObj["schema_version"]?.intValue, 1)
        try p2ExpectEqual(snapObj["seq"]?.intValue, 3)
        try p2ExpectEqual(snapObj["structural_rev"]?.intValue, 1)
        for requiredDomain in [
            "daemon", "ui", "displays", "hardware", "layout", "topology",
            "peer", "kvm", "clipboard", "transfer", "audio", "hotkeys",
            "preferences", "permissions", "updater", "diag", "agent",
        ] {
            try p2Expect(snapObj[requiredDomain] != nil, "Snapshot missing domain key '\(requiredDomain)'")
        }

        // Verify frozen clipboard/transfer field names (per verifier-2 #65)
        let clipHist = snapObj["clipboard"]?.objectValue?["history"]?.arrayValue ?? []
        try p2ExpectEqual(clipHist.count, 1)
        try p2ExpectEqual(clipHist[0].objectValue?["thumbnail_jpeg_b64"]?.stringValue, "/9j/4AAQSkZJRg==")
        let xferFin = snapObj["transfer"]?.objectValue?["finished"]?.arrayValue ?? []
        try p2ExpectEqual(xferFin.count, 1)
        let x0 = xferFin[0].objectValue ?? [:]
        try p2ExpectEqual(x0["state"]?.stringValue, "completed")
        try p2ExpectEqual(x0["bytes_transferred"]?.intValue, 12_288)
        try p2ExpectEqual(x0["speed_bps"]?.intValue, 1_048_576)
        try p2ExpectEqual(x0["local_path"]?.stringValue, "/Users/tester/Downloads/report.pdf")

        // Agent snapshot triggers redaction (clipboard history emptied)
        let agentRes = dispatcher.dispatchMethod(method: "state.snapshot", paramsData: Data("{}".utf8), channel: .agent, effectiveActor: .agent)
        guard case .result(let agentBytes) = agentRes else {
            throw MacControlPhase2Failure(description: "Agent state.snapshot failed")
        }
        try p2ExpectEqual(backend.lastRedactForAgent, true)
        let agentSnap = try p2DecodeObject(agentBytes)
        let agentClips = agentSnap["clipboard"]?.objectValue?["history"]?.arrayValue ?? []
        try p2ExpectEqual(agentClips.count, 0, "Agent state.snapshot must redact clipboard history")
    }

    // 4. BLE secret non-echo, one-shot paste_armed, display.set_mode string mode_id & float hz, ui surface validation
    check("Domain contracts: ble_pair secret hygiene, one-shot paste_armed, mode_id string & float hz, ui surface check") {
        let backend = Phase2MockBackend()
        let dispatcher = MacControlRpcDispatcher(backend: backend)

        // display.ble_pair must NEVER echo token_secret in response (and supports dry_run with has_token: true)
        let secret = "SUPER_SECRET_BLE_TOKEN_XYZ"
        let pairRes = dispatcher.dispatchMethod(
            method: "display.ble_pair",
            paramsData: Data("{\"target\":\"@selected\",\"device_id\":\"A1B2C3D4\",\"has_token\":true,\"dry_run\":true}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result(let pairBytes) = pairRes else {
            throw MacControlPhase2Failure(description: "ble_pair dry_run failed")
        }
        let pairText = String(data: pairBytes, encoding: .utf8) ?? ""
        try p2Expect(!pairText.contains(secret), "ble_pair response must NEVER echo token_secret")
        try p2ExpectEqual(backend.lastBlePairDryRun, true)

        // Live display.ble_pair with token_secret must ALSO never echo the secret
        let livePairRes = dispatcher.dispatchMethod(
            method: "display.ble_pair",
            paramsData: Data("{\"target\":\"@selected\",\"device_id\":\"A1B2C3D4\",\"token_secret\":\"\(secret)\",\"dry_run\":false}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result(let livePairBytes) = livePairRes else {
            throw MacControlPhase2Failure(description: "ble_pair live failed")
        }
        let livePairText = String(data: livePairBytes, encoding: .utf8) ?? ""
        try p2Expect(!livePairText.contains(secret), "live ble_pair response must NEVER echo token_secret")
        try p2ExpectEqual(backend.lastBlePairDryRun, false)

        // clipboard.paste_armed one-shot dest_dir must NOT mutate defaultPasteDir
        let pasteRes = dispatcher.dispatchMethod(
            method: "clipboard.paste_armed",
            paramsData: Data("{\"dest_dir\":\"/tmp/one-shot-drop\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result(let pasteBytes) = pasteRes else {
            throw MacControlPhase2Failure(description: "clipboard.paste_armed failed")
        }
        try p2ExpectEqual(try p2DecodeObject(pasteBytes)["dest_dir"]?.stringValue, "/tmp/one-shot-drop")
        try p2ExpectEqual(backend.defaultPasteDir, "/Users/tester/Downloads", "one-shot dest_dir must not mutate default")

        // clipboard.open_paste_dir: human allowed, agent fail-closed denied
        let openDirHuman = dispatcher.dispatchMethod(
            method: "clipboard.open_paste_dir",
            paramsData: Data("{\"path\":\"/tmp/inbox\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result(let openDirBytes) = openDirHuman else {
            throw MacControlPhase2Failure(description: "Human clipboard.open_paste_dir failed")
        }
        try p2ExpectEqual(try p2DecodeObject(openDirBytes)["path"]?.stringValue, "/tmp/inbox")

        let openDirAgent = dispatcher.dispatchMethod(
            method: "clipboard.open_paste_dir",
            paramsData: Data("{}".utf8),
            channel: .agent,
            effectiveActor: .agent
        )
        guard case .rpcError(let openDirErr) = openDirAgent else {
            throw MacControlPhase2Failure(description: "Agent clipboard.open_paste_dir must be denied")
        }
        try p2ExpectEqual(try p2DecodeObject(openDirErr)["data"]?.objectValue?["code"]?.stringValue, "AGENT_GATE_DENIED")

        // display.rename supports topo:... monitor IDs directly (gpui-ipc TOPOLOGY_HANDLE_FLAG interop)
        let topoRenameRes = dispatcher.dispatchMethod(
            method: "display.rename",
            paramsData: Data("{\"target\":\"topo:grp:1\",\"name\":\"工作主屏\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result(let topoRenameBytes) = topoRenameRes else {
            throw MacControlPhase2Failure(description: "topo:... display.rename failed")
        }
        try p2ExpectEqual(try p2DecodeObject(topoRenameBytes)["display_id"]?.stringValue, "topo:grp:1")
        try p2Expect(backend.recordedCalls.contains("display.rename:topo:grp:1:工作主屏"), "topo rename must reach backend")

        // audio.set_route supports BOTH CLI (mic -> host) and GPUI (host -> mic) directions
        let micToHost = dispatcher.dispatchMethod(
            method: "audio.set_route",
            paramsData: Data("{\"source_id\":\"audio:mic-1\",\"target_id\":\"audio:host:MAC-P2-HOST\",\"enabled\":true}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result = micToHost else {
            throw MacControlPhase2Failure(description: "audio.set_route mic->host failed")
        }
        let hostToMic = dispatcher.dispatchMethod(
            method: "audio.set_route",
            paramsData: Data("{\"source_id\":\"audio:host:MAC-P2-HOST\",\"target_id\":\"audio:mic-1\",\"enabled\":false}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result = hostToMic else {
            throw MacControlPhase2Failure(description: "audio.set_route host->mic failed")
        }
        try p2Expect(backend.recordedCalls.contains("audio.set_route:audio:mic-1->audio:host:MAC-P2-HOST:true"))
        try p2Expect(backend.recordedCalls.contains("audio.set_route:audio:host:MAC-P2-HOST->audio:mic-1:false"))

        // hud.level & ui.notice event payload schemas match ui-gpui HudLevelSnapshot / NoticeBannerSnapshot
        let hudSnap = MacHudLevelSnapshot(label: "主屏亮度", value: 64, isVolume: false, muted: false, detail: "DDC")
        let hudData = try JSONEncoder().encode(hudSnap)
        let hudObj = try p2DecodeObject(hudData)
        try p2ExpectEqual(hudObj["label"]?.stringValue, "主屏亮度")
        try p2ExpectEqual(hudObj["value"]?.intValue, 64)
        try p2ExpectEqual(hudObj["is_volume"]?.boolValue, false)
        try p2ExpectEqual(hudObj["detail"]?.stringValue, "DDC")

        let noticeSnap = MacNoticeBannerSnapshot(kind: 1, title: "已连接", detail: "有线直连", page: 3, displayId: nil)
        let noticeData = try JSONEncoder().encode(noticeSnap)
        let noticeObj = try p2DecodeObject(noticeData)
        try p2ExpectEqual(noticeObj["kind"]?.intValue, 1)
        try p2ExpectEqual(noticeObj["title"]?.stringValue, "已连接")
        try p2ExpectEqual(noticeObj["page"]?.intValue, 3)

        // display.set_mode parses string mode_id ("3840x2160@hidpi")
        let modeRes = dispatcher.dispatchMethod(
            method: "display.set_mode",
            paramsData: Data("{\"target\":\"@selected\",\"mode_id\":\"3840x2160@hidpi\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result = modeRes else {
            throw MacControlPhase2Failure(description: "display.set_mode string mode_id failed")
        }
        try p2ExpectEqual(backend.lastModeRequest?.1, 3840)
        try p2ExpectEqual(backend.lastModeRequest?.2, 2160)
        try p2ExpectEqual(backend.lastModeRequest?.3, true)

        // display.set_refresh_rate accepts float hz (e.g. 120.0)
        let hzRes = dispatcher.dispatchMethod(
            method: "display.set_refresh_rate",
            paramsData: Data("{\"target\":\"@selected\",\"hz\":120.0}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .result = hzRes else {
            throw MacControlPhase2Failure(description: "display.set_refresh_rate float hz failed")
        }
        try p2ExpectEqual(backend.lastRefreshHz, 120)

        // ui.open rejects invalid surface with -32602
        let badUi = dispatcher.dispatchMethod(
            method: "ui.open",
            paramsData: Data("{\"surface\":\"nonexistent\"}".utf8),
            channel: .control,
            effectiveActor: .human
        )
        guard case .rpcError(let badUiData) = badUi else {
            throw MacControlPhase2Failure(description: "Expected INVALID_PARAMS for invalid ui surface")
        }
        try p2ExpectEqual(try p2DecodeObject(badUiData)["code"]?.intValue, -32602)

        // rpc.hello advertises Phase 2 capabilities
        let helloRes = dispatcher.dispatchMethod(method: "rpc.hello", paramsData: Data("{\"protocol_version\":1}".utf8), channel: .control, effectiveActor: .human)
        guard case .result(let helloBytes) = helloRes else {
            throw MacControlPhase2Failure(description: "rpc.hello failed")
        }
        let caps = try p2DecodeObject(helloBytes)["capabilities"]?.arrayValue?.compactMap(\.stringValue) ?? []
        try p2Expect(caps.contains("ui_directives"), "rpc.hello must advertise ui_directives")
        try p2Expect(caps.contains("snapshot_v1"), "rpc.hello must advertise snapshot_v1")
        try p2Expect(caps.contains("audio") && caps.contains("topology") && caps.contains("agent"))
    }

    // 5. MacCanonicalHotkeyCodec & DaemonLaunchOptions Phase 2 flags
    check("MacCanonicalHotkeyCodec & DaemonLaunchOptions: round-trip combos and --launch-ui/--tray parsing") {
        let parsedKvm = try p2Unwrap(MacCanonicalHotkeyCodec.parse("Ctrl+Cmd+K"), "parse Ctrl+Cmd+K")
        let kvmCfg = SoftKvmToggleHotkeyConfig(keyCode: parsedKvm.keyCode, modifierFlagsRaw: parsedKvm.cgModifiersRaw)
        try p2ExpectEqual(MacCanonicalHotkeyCodec.format(kvmConfig: kvmCfg), "Ctrl+Cmd+K")
        try p2Expect(MacCanonicalHotkeyCodec.parse("NotAKey") == nil, "unknown key token must fail")

        let parsedInput = try p2Unwrap(MacCanonicalHotkeyCodec.parse("Cmd+Opt+1"), "parse Cmd+Opt+1")
        let binding = HotkeyBinding(keyCode: UInt32(parsedInput.keyCode), carbonModifiers: parsedInput.carbonModifiers)
        try p2ExpectEqual(MacCanonicalHotkeyCodec.format(binding: binding), "Option+Cmd+1")

        let opts = try DaemonLaunchOptions.parse(
            arguments: ["MiDisplay", "--launch-ui", "--no-lan-bind", "--config-dir", "/tmp/p2-opts"],
            environment: [:]
        )
        try p2Expect(!opts.isDaemon)
        try p2Expect(opts.launchUi)
        try p2Expect(!opts.trayOnly)
        try p2Expect(opts.noLanBind)
        try p2ExpectEqual(opts.configDir, "/tmp/p2-opts")

        let trayOpts = try DaemonLaunchOptions.parse(arguments: ["MiDisplay", "--tray"], environment: [:])
        try p2Expect(trayOpts.trayOnly)
    }

    // 6. Live Rust MacControlBridge FFI: uiStatusJson + sendUiDirective over real UDS GUI client
    check("Live MacControlBridge FFI: uiStatusJson & sendUiDirective deliver to connected UDS GUI client") {
        let tempDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-p2-\(getpid())-\(UUID().uuidString.prefix(8))", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tempDir) }

        let bridge = try MacControlBridge(
            configDirOverride: tempDir.path,
            engineVersion: "2.0.0-test",
            hostId: "MAC-P2-LIVE",
            headlessMode: true,
            enableFileWatcher: false,
            onRpcDispatch: { _, _, _ in
                .result(Data("{\"ok\":true}".utf8))
            },
            onConfigReload: nil
        )
        defer {
            bridge.stopIpc()
            bridge.destroy()
        }
        try bridge.startIpc()
        let paths = try p2Unwrap(bridge.getPaths(), "bridge.getPaths()")

        // Before any GUI connects: connected == false and sendUiDirective returns NOT_INITIALIZED
        let beforeData = try p2Unwrap(bridge.uiStatusJson(), "uiStatusJson before connect")
        let beforeStatus = try JSONDecoder().decode(MacUiStatusSnapshot.self, from: beforeData)
        try p2ExpectEqual(beforeStatus.connected, false)
        try p2ExpectEqual(beforeStatus.clients.count, 0)

        let noGuiOutcome = bridge.sendUiDirective(action: "ui.open", paramsJson: Data("{\"surface\":\"center\"}".utf8))
        try p2ExpectEqual(noGuiOutcome.status, Int32(MD_ERR_NOT_INITIALIZED.rawValue), "Expected MD_ERR_NOT_INITIALIZED when no GUI connected")

        // Connect a real UDS GUI client and send rpc.hello(client_kind="gui")
        let guiClient = try SimpleUdsJsonRpcClient(socketPath: paths.controlEndpoint)
        try guiClient.sendLine(
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.hello\",\"params\":{\"protocol_version\":1,\"client_kind\":\"gui\",\"client_name\":\"MiDisplayUI-Test\",\"pid\":\(getpid())}}"
        )
        let helloLine = try guiClient.readLine()
        try p2Expect(helloLine.contains("\"result\""), "GUI rpc.hello failed: \(helloLine)")

        // Now uiStatusJson must report connected == true, clients.count == 1
        let afterData = try p2Unwrap(bridge.uiStatusJson(), "uiStatusJson after connect")
        let afterStatus = try JSONDecoder().decode(MacUiStatusSnapshot.self, from: afterData)
        try p2ExpectEqual(afterStatus.connected, true)
        try p2ExpectEqual(afterStatus.clients.count, 1)

        // Push a directive from Engine -> Rust IPC -> GUI UDS socket
        let dirOutcome = bridge.sendUiDirective(action: "ui.open", paramsJson: Data("{\"surface\":\"center\"}".utf8))
        try p2ExpectEqual(dirOutcome.status, Int32(MD_OK.rawValue), "sendUiDirective should succeed when GUI connected")
        let pushedLine = try guiClient.readLine()
        let pushedObj = try p2DecodeObject(Data(pushedLine.utf8))
        try p2ExpectEqual(pushedObj["method"]?.stringValue, "ui.directive")
        let pushedParams = pushedObj["params"]?.objectValue ?? [:]
        try p2ExpectEqual(pushedParams["action"]?.stringValue, "ui.open")
        try p2ExpectEqual(pushedParams["surface"]?.stringValue, "center")
    }

    print("MacControlPhase2Tests: \(passed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}

private func p2Unwrap<T>(_ value: T?, _ label: String) throws -> T {
    guard let value else {
        throw MacControlPhase2Failure(description: "Unexpected nil for \(label)")
    }
    return value
}
