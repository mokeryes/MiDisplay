import CoreGraphics
import Foundation
import MiDisplayCoreFFI

private struct RustSynergyBridgeTestFailure: Error, CustomStringConvertible {
    let description: String
}

private func rsExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw RustSynergyBridgeTestFailure(description: message)
    }
}

private func rsExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw RustSynergyBridgeTestFailure(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func rsExpectClose(_ actual: Double, _ expected: Double, tol: Double = 0.05, _ message: String = "") throws {
    if abs(actual - expected) > tol {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw RustSynergyBridgeTestFailure(
            description: "\(prefix)expected \(expected) ± \(tol), got \(actual)"
        )
    }
}

private func rsMakeBridge(
    hostSuffix: String = "0001",
    engineV3Enabled: Bool = true,
    onInjectReady: (() -> Void)? = nil,
    ddcExecute: ((String, UInt8, UInt16) -> Int32)? = nil
) throws -> RustSynergyBridge {
    let tempDir = FileManager.default.temporaryDirectory
        .appendingPathComponent("MiDisplaySynergyBridgeTest-\(UUID().uuidString)")
        .path
    guard let bridge = RustSynergyBridge(
        hostId: "3f2b8c1e-5a7d-4e90-9b3c-6d1f0a2e\(hostSuffix)",
        hostName: "macOS-Synergy-Test",
        osTag: "macos",
        dataDir: tempDir,
        engineV3Enabled: engineV3Enabled,
        onInjectReady: onInjectReady,
        ddcExecute: ddcExecute
    ) else {
        throw RustSynergyBridgeTestFailure(description: "Failed to initialize RustSynergyBridge")
    }
    return bridge
}

private func rsEncodeKvmKeyDownBatch(sessionId: UInt32, hidUsage: UInt16) -> Data {
    var data = Data()
    func appendBE<T: FixedWidthInteger>(_ value: T) {
        var be = value.bigEndian
        withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
    }
    // Header: session_id(4), count(2), flags(2)
    appendBE(sessionId)
    appendBE(UInt16(1))
    appendBE(UInt16(0))
    // Record: kind(1=Key), arg(1=is_down), code(2=hid_usage), val_x(4), val_y(4)
    data.append(5)
    data.append(1)
    appendBE(hidUsage)
    appendBE(Int32(0))
    appendBE(Int32(0))
    return data
}

public func runRustSynergyBridgeTests() {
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

    print("RustSynergyBridge:")

    check("Rust v2 解码保持键鼠、交换修饰键、时间尾部与心跳语义") {
        let trailer = KvmInputTimingTrailer(baseUnifiedTsUs: 1000, leaseStartUnifiedTsUs: 900,
                                            firstSourceSeq: 41, relOffsetUs: [0, 1, 2, 3])
        let batch = KvmInputBatch(sessionId: 7, flags: [.swapCmdCtrl, .crossingArmedOnRemote],
            events: [.mouseMove(dx: -12, dy: 20), .mouseButton(.left, isDown: true),
                     .mouseWheel(dx: 0, dy: -1, isContinuous: true), .key(hidUsage: 4, isDown: true)],
            timingTrailer: trailer)
        let bytes = try KvmInputBatchCodec.encode(batch)
        try rsExpect(RustNativeKvmBatch.decode(bytes) == batch, "native v2 parity")
        try rsExpect(RustNativeKvmBatch.decode(bytes.dropLast()) == nil, "truncated timing")
        let keepalive = KvmInputBatch(sessionId: 7, flags: [.keepalive])
        try rsExpect(RustNativeKvmBatch.decode(try KvmInputBatchCodec.encode(keepalive)) == keepalive, "keepalive")
    }

    check("KvmEngineBackend 默认 .rustCoreV3、环境变量覆盖与 UserDefaults 持久化") {
        let suiteName = "com.midisplay.test.kvmBackend.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suiteName) else {
            throw RustSynergyBridgeTestFailure(description: "Unable to create UserDefaults suite")
        }
        defer { defaults.removePersistentDomain(forName: suiteName) }

        try rsExpectEqual(
            KvmEngineV3Config.resolveBackend(defaults: defaults, env: [:]),
            .rustCoreV3,
            "default backend must be rustCoreV3"
        )
        try rsExpectEqual(Config.kvmEngineV3Enabled(in: defaults), true, "Config default true")

        // UserDefaults 切换为 legacy
        Config.setKvmEngineV3Enabled(false, in: defaults)
        try rsExpectEqual(Config.kvmEngineV3Enabled(in: defaults), false, "Config persisted false")
        try rsExpectEqual(
            KvmEngineV3Config.resolveBackend(defaults: defaults, env: [:]),
            .legacy,
            "defaults false resolves legacy"
        )

        // 环境变量优先级高于 UserDefaults
        for raw in ["rust", "rust_core_v3", "v3", "1", "true"] {
            let env = [KvmEngineV3Config.environmentVariableName: raw]
            try rsExpectEqual(
                KvmEngineV3Config.resolveBackend(defaults: defaults, env: env),
                .rustCoreV3,
                "env \(raw) overrides defaults false"
            )
        }

        // UserDefaults 恢复 true，环境变量切回 legacy
        Config.setKvmEngineV3Enabled(true, in: defaults)
        try rsExpectEqual(KvmEngineV3Config.resolveBackend(defaults: defaults, env: [:]), .rustCoreV3)
        for raw in ["legacy", "v2", "0", "false"] {
            let env = [KvmEngineV3Config.environmentVariableName: raw]
            try rsExpectEqual(
                KvmEngineV3Config.resolveBackend(defaults: defaults, env: env),
                .legacy,
                "env \(raw) overrides defaults true"
            )
        }
    }

    check("M3 localSeamWarp 异构 PPI 与防回弹同 Swift LocalSeamWarpEngine 数学一致") {
        let bridge = try rsMakeBridge(hostSuffix: "0011")
        defer { bridge.shutdown() }
        let hostId = bridge.hostId

        // 左侧 27" 4K (600x340mm, 1920x1080 logical) + 右侧 14" (300x200mm, 1512x982 logical, yMm=70 居中)
        let leftNode = RustUnifiedDisplayNode(
            hostId: hostId,
            displayKey: "disp-left",
            edidPnpId: [0x44, 0x45, 0x4C],
            edidSerial: 1001,
            widthMm: 600.0,
            heightMm: 340.0,
            xMm: 0.0,
            yMm: 0.0,
            boundsOs: RustRectF64(x: 0.0, y: 0.0, width: 1920.0, height: 1080.0),
            pixelWidth: 3840,
            pixelHeight: 2160
        )
        let rightNode = RustUnifiedDisplayNode(
            hostId: hostId,
            displayKey: "disp-right",
            edidPnpId: [0x41, 0x50, 0x50],
            edidSerial: 2002,
            widthMm: 300.0,
            heightMm: 200.0,
            xMm: 600.0,
            yMm: 70.0,
            boundsOs: RustRectF64(x: 1920.0, y: 0.0, width: 1512.0, height: 982.0),
            pixelWidth: 3024,
            pixelHeight: 1964
        )
        let layout = RustUnifiedWorkspaceLayout(
            layoutRevision: 1,
            originHostId: hostId,
            updatedAtMs: 1_000,
            nodes: [leftNode, rightNode]
        )
        let topoResp = bridge.applyTopology(layout: layout, mergeLww: false)
        try rsExpect(topoResp != nil, "applyTopology succeeded")

        var legacyEngine = LocalSeamWarpEngine(isEnabled: true)
        legacyEngine.updateDisplays([
            LocalSeamDisplay(
                hostId: hostId,
                displayKey: "disp-left",
                boundsX: 0.0, boundsY: 0.0, boundsW: 1920.0, boundsH: 1080.0,
                xMm: 0.0, yMm: 0.0, widthMm: 600.0, heightMm: 340.0,
                pixelWidth: 3840, pixelHeight: 2160
            ),
            LocalSeamDisplay(
                hostId: hostId,
                displayKey: "disp-right",
                boundsX: 1920.0, boundsY: 0.0, boundsW: 1512.0, boundsH: 982.0,
                xMm: 600.0, yMm: 70.0, widthMm: 300.0, heightMm: 200.0,
                pixelWidth: 3024, pixelHeight: 1964
            ),
        ], localHostId: hostId)

        // 先落在左屏内部建立来源跟踪
        try rsExpect(
            bridge.localSeamWarpDecoded(point: RustScreenPoint(x: 1850.0, y: 540.0), nowMs: 100)?.warp == nil,
            "initial left screen point does not warp in Rust"
        )
        try rsExpect(
            legacyEngine.processCursorMove(to: CGPoint(x: 1850.0, y: 540.0), nowMs: 100, isSuppressedBySoftKvm: false) == nil,
            "initial left screen point does not warp in legacy"
        )

        // 跨越至右屏 y=540 (uMm = 170mm -> 右屏 (170-70)/200 * 982 = 491.0)
        let rustCross = bridge.localSeamWarpDecoded(point: RustScreenPoint(x: 1922.0, y: 540.0), nowMs: 120)
        let legacyCross = legacyEngine.processCursorMove(to: CGPoint(x: 1922.0, y: 540.0), nowMs: 120, isSuppressedBySoftKvm: false)

        guard let rustWarp = rustCross?.warp, let legacyWarp = legacyCross else {
            throw RustSynergyBridgeTestFailure(
                description: "Expected both Rust and legacy warp: rust=\(String(describing: rustCross)), legacy=\(String(describing: legacyCross))"
            )
        }
        try rsExpectEqual(rustCross?.recommendedLocalWarp, true, "mixed PPI recommends local warp")
        try rsExpectEqual(rustWarp.sourceDisplayKey, legacyWarp.sourceDisplayKey, "source display match")
        try rsExpectEqual(rustWarp.targetDisplayKey, legacyWarp.targetDisplayKey, "target display match")
        try rsExpectClose(rustWarp.mappedPhysicalMm, legacyWarp.mappedPhysicalMm, tol: 0.01, "mappedPhysicalMm parity")
        try rsExpectClose(rustWarp.warpedPoint.x, Double(legacyWarp.warpedPoint.x), tol: 0.01, "warped x parity")
        try rsExpectClose(rustWarp.warpedPoint.y, Double(legacyWarp.warpedPoint.y), tol: 0.01, "warped y parity")

        // 防回弹：100ms 冷却窗内立即往回跨必须被拦截
        let rustBounce = bridge.localSeamWarpDecoded(point: RustScreenPoint(x: 1918.0, y: 491.0), nowMs: 150)
        let legacyBounce = legacyEngine.processCursorMove(to: CGPoint(x: 1918.0, y: 491.0), nowMs: 150, isSuppressedBySoftKvm: false)
        try rsExpectEqual(rustBounce?.warp, nil, "Rust anti-bounce suppresses immediate reversal")
        try rsExpectEqual(legacyBounce, nil, "legacy anti-bounce suppresses immediate reversal")

        // 冷却窗与方向滞回未解除时仍应抑制
        let rustShallow = bridge.localSeamWarpDecoded(point: RustScreenPoint(x: 1925.0, y: 491.0), nowMs: 250)
        let legacyShallow = legacyEngine.processCursorMove(to: CGPoint(x: 1925.0, y: 491.0), nowMs: 250, isSuppressedBySoftKvm: false)
        try rsExpectEqual(rustShallow?.warp, nil, "Rust hysteresis latch holds while shallow")
        try rsExpectEqual(legacyShallow, nil, "legacy hysteresis latch holds while shallow")

        // 验证 summary 报告 1 条活跃接缝
        let summary = bridge.summaryDecoded()
        try rsExpectEqual(summary?.activeNodeCount, 2, "summary activeNodeCount")
        try rsExpectEqual(summary?.seamCount, 1, "summary seamCount")
        try rsExpectEqual(summary?.recommendedLocalWarp, true, "summary recommendedLocalWarp")
    }

    check("M4 offHostEval（900ms 防抖 / 合盖护盾 / 15s 离线逃生）、portHostEval 与 DDC MdShellVTable 回调") {
        var recordedDdc: [(displayKey: String, vcpCode: UInt8, value: UInt16)] = []
        let bridge = try rsMakeBridge(
            hostSuffix: "0012",
            ddcExecute: { key, vcp, val in
                recordedDdc.append((key, vcp, val))
                return 0
            }
        )
        defer { bridge.shutdown() }

        // 1. portHostEval: Mac DP 29 锁定并续约
        let portEval = bridge.portHostEvalDecoded(
            monitorId: "mon-1",
            localHostId: "A1B2C3D4",
            localOs: .mac,
            linkedTransport: .connected(.dp),
            currentSource: 29,
            lockedLocalPort: nil,
            rawLeases: [],
            pluggedPorts: [29, 23],
            supportedPorts: [29, 23, 24],
            allowDpToHdmiFallback: false
        )
        guard let portEval else {
            throw RustSynergyBridgeTestFailure(description: "portHostEval returned nil")
        }
        try rsExpectEqual(portEval.lockedLocalPort, 29, "locked local port DP 29")
        try rsExpectEqual(portEval.action, .claim(source: 29), "action claim 29")
        try rsExpectEqual(portEval.portHosts[29], .mac, "port 29 attributed to mac")

        // 2. offHostEval: 双屏 -> 切到 HDMI 23，t=0 处于 900ms 防抖期，t=950 软断开
        let dualDisplays = [
            RustSystemDisplayDescriptor(displayId: 1, isActive: true, isPhysical: true, isBuiltin: true),
            RustSystemDisplayDescriptor(displayId: 2, isActive: true, isPhysical: true, isBuiltin: false),
        ]
        let offHostSnap = [
            RustOffHostMonitorSnapshot(
                monitorId: "mon-1",
                linkedDisplayId: 2,
                isOnline: true,
                currentSource: 23,
                lockedLocalPort: 29
            ),
        ]
        let ev0 = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: offHostSnap,
            nowMs: 1_000
        )
        try rsExpectEqual(ev0?.actions, [], "debounce suppresses instant disconnect at t=1000")
        try rsExpect(ev0?.nextWakeupDelayMs != nil, "schedules wakeup for 900ms debounce")

        let ev900 = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: offHostSnap,
            nowMs: 1_950
        )
        try rsExpectEqual(
            ev900?.actions,
            [.disconnect(monitorId: "mon-1", displayId: 2, localPort: 29, remoteSource: 23)],
            "soft-disconnect fires after 900ms debounce"
        )
        try rsExpectEqual(ev900?.autoDisconnectedCount, 1, "autoDisconnectedCount == 1")

        // 3. 15s 离线安全逃生阀（无对端佐证时）
        let disconnectedDisplays = [
            RustSystemDisplayDescriptor(displayId: 1, isActive: true, isPhysical: true, isBuiltin: true),
            RustSystemDisplayDescriptor(displayId: 2, isActive: false, isPhysical: true, isBuiltin: false),
        ]
        let offlineSnap = [
            RustOffHostMonitorSnapshot(
                monitorId: "mon-1",
                linkedDisplayId: 2,
                isOnline: false,
                currentSource: 23,
                lockedLocalPort: 29,
                pinnedLocalPort: 29,
                peerConfirmedActiveOnPeer: false
            ),
        ]
        let offStart = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: disconnectedDisplays,
            monitors: offlineSnap,
            nowMs: 2_000
        )
        try rsExpectEqual(offStart?.actions, [], "offline escape waits 15s")
        let offEscape = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: disconnectedDisplays,
            monitors: offlineSnap,
            nowMs: 17_100
        )
        try rsExpectEqual(
            offEscape?.actions,
            [.reconnect(monitorId: "mon-1", displayId: 2, reason: .offlineSafetyTimeout)],
            "15s offline escape reconnects monitor"
        )
        try rsExpectEqual(offEscape?.autoDisconnectedCount, 0, "autoDisconnectedCount returns to 0")

        // 4. Clamshell 合盖防黑屏保护：仅剩唯一活跃外接屏时禁止软断开
        let clamshellDisplays = [
            RustSystemDisplayDescriptor(displayId: 1, isActive: false, isPhysical: true, isBuiltin: true),
            RustSystemDisplayDescriptor(displayId: 2, isActive: true, isPhysical: true, isBuiltin: false),
        ]
        let _ = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: clamshellDisplays,
            monitors: offHostSnap,
            nowMs: 20_000
        )
        let clamshellAfter = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: clamshellDisplays,
            monitors: offHostSnap,
            nowMs: 22_000
        )
        try rsExpectEqual(clamshellAfter?.actions, [], "clamshell single-display guard blocks soft-disconnect")
        try rsExpectEqual(clamshellAfter?.autoDisconnectedCount, 0, "no display disconnected in clamshell mode")

        // 5. DDC Relay 经由 MdShellVTable.ddc_execute 回调 Swift 执行器
        let req = RustDdcRelayRequest(
            requestId: 42,
            pnpId: "DEL41A2",
            serialNumber: 778899,
            targetDisplayKey: "DEL-1",
            vcpCode: 0x60,
            targetValue: 15,
            timeoutMs: 2_500
        )
        let localMons = [
            RustDdcMonitorDescriptor(
                hostId: bridge.hostId,
                displayKey: "DEL-1",
                displayName: "Dell U2723QE",
                pnpId: "DEL41A2",
                serialNumber: 778899,
                isActive: true,
                supportsDdcInput: true,
                isSmartMonitor: false,
                anchoredVcp60: 15
            ),
        ]
        guard let ackData = bridge.ddcRelay(.handleIncoming(request: req, localMonitors: localMons, elapsedMs: 11)) else {
            throw RustSynergyBridgeTestFailure(description: "ddcRelay handleIncoming returned nil")
        }
        let ack = try JSONDecoder().decode(RustDdcRelayAck.self, from: ackData)
        try rsExpectEqual(ack.ok, true, "DDC relay ack ok")
        try rsExpectEqual(ack.appliedValue, 15, "DDC relay appliedValue")
        try rsExpectEqual(recordedDdc.count, 1, "Swift ddcExecute invoked once")
        try rsExpectEqual(recordedDdc[0].displayKey, "DEL-1", "ddcExecute displayKey")
        try rsExpectEqual(recordedDdc[0].vcpCode, 0x60, "ddcExecute vcpCode")
        try rsExpectEqual(recordedDdc[0].value, 15, "ddcExecute value")
    }

    check("M5 KVM：registerPeer、0x4D494453 免疫放行、3×Esc 紧急收回 + onInjectReady/popInjectBatch 与 hidMapLookup") {
        let lock = NSLock()
        var injectWakeCount = 0
        var poppedInsideCallback: [MdInjectEvent] = []
        weak var weakBridge: RustSynergyBridge?

        let bridge = try rsMakeBridge(
            hostSuffix: "0013",
            onInjectReady: {
                lock.lock()
                injectWakeCount += 1
                lock.unlock()
                // 验证重入安全：回调内同步调用 popInjectBatch 不得死锁
                if let batch = weakBridge?.popInjectBatch(maxCount: 32), !batch.isEmpty {
                    lock.lock()
                    poppedInsideCallback.append(contentsOf: batch)
                    lock.unlock()
                }
            }
        )
        weakBridge = bridge
        defer { bridge.shutdown() }

        let peerId = "9f8e7d6c-5b4a-4321-8765-001122334455"
        try rsExpect(bridge.registerPeer(hostId: peerId, osKind: KvmHostOsKind.windows), "registerPeer windows")
        try rsExpect(bridge.updatePeerRtt(hostId: peerId, rttUs: 1_200, wired: true, lossPermille: 0), "updatePeerRtt")
        try rsExpect(bridge.setPoolMode(KvmPoolModeCode.pooledOpen), "setPoolMode PooledOpen")
        try rsExpect(bridge.setPollingRateHz(1000), "setPollingRateHz 1000")
        try rsExpectEqual(bridge.readSnapshotPod()?.header.kvm_pool_mode, KvmPoolModeCode.pooledOpen, "POD pooledOpen")

        // "MIDS" 魔数事件必须无条件放行（不得触发吞并或紧急收回）
        let selfInjected = MdLocalHidEvent(
            kind: MdLocalHidKind.keyDown,
            actor_kind: 0,
            hid_usage: 0x04,
            x: 0, y: 0, dx: 0, dy: 0,
            flags: MdLocalHidFlag.selfInjectedMagic,
            host_mono_us: 10_000
        )
        try rsExpectEqual(
            bridge.onLocalHidEvent(selfInjected),
            Int32(MD_HOOK_PASS_THROUGH.rawValue),
            "0x4D494453 self-injected event must pass through"
        )

        // 先模拟远端按住 'A' (HID 0x04)，随后在 800ms 内连按 3 次物理 Esc (HID 0x29)
        let batch = rsEncodeKvmKeyDownBatch(sessionId: 1, hidUsage: 0x04)
        try rsExpect(bridge.ingestRemoteBatch(sourceHostId: peerId, bytes: batch, nowMonoUs: 20_000), "ingestRemoteBatch keyDown")
        // 清空 keyDown 注入队列，仅观察 3xEsc sweep 产出的 KeyUp + onInjectReady
        _ = bridge.popInjectBatch(maxCount: 32)
        lock.lock()
        injectWakeCount = 0
        poppedInsideCallback.removeAll()
        lock.unlock()

        for offsetUs: Int64 in [0, 150_000, 300_000] {
            let esc = MdLocalHidEvent(
                kind: MdLocalHidKind.keyDown,
                actor_kind: 0,
                hid_usage: 0x29,
                x: 0, y: 0, dx: 0, dy: 0,
                flags: 0,
                host_mono_us: 30_000 + offsetUs
            )
            _ = bridge.onLocalHidEvent(esc)
        }

        try rsExpectEqual(
            bridge.readSnapshotPod()?.header.kvm_pool_mode,
            KvmPoolModeCode.locked,
            "3xEsc within 800ms returns pool_mode to Locked"
        )
        lock.lock()
        let wakes = injectWakeCount
        let callbackEvents = poppedInsideCallback
        lock.unlock()
        try rsExpect(wakes >= 1, "onInjectReady fired on 3xEsc sweep")
        let residual = bridge.popInjectBatch(maxCount: 32)
        let allSwept = callbackEvents + residual
        try rsExpect(
            allSwept.contains(where: { $0.kind == MdInjectKind.keyHid && $0.hid_usage == 0x04 && $0.param1 == 0 }),
            "popInjectBatch contains swept KeyUp for HID 0x04"
        )

        // hidMapLookup round-trip
        let lookupReq = Data(#"{"from":"hid","usage":4}"#.utf8)
        guard let lookup = bridge.hidMapLookupDecoded(requestJSON: lookupReq) else {
            throw RustSynergyBridgeTestFailure(description: "hidMapLookup returned nil")
        }
        try rsExpectEqual(lookup.found, true, "HID 0x04 found")
        try rsExpectEqual(lookup.name, "A", "HID 0x04 name A")
        try rsExpectEqual(lookup.macosKeycode, 0, "macOS keycode for A == 0")
    }

    check("Phase 5 AI Agent Gate：出厂默认 Off、SecureEventInput 挂起与 BLAKE3 审计链校验/防篡改") {
        let bridge = try rsMakeBridge(hostSuffix: "0014")
        defer { bridge.shutdown() }

        // 出厂默认必须为 Off (0) / Idle (0)
        guard let defaultPod = bridge.readSnapshotPod() else {
            throw RustSynergyBridgeTestFailure(description: "readSnapshotPod returned nil")
        }
        try rsExpectEqual(defaultPod.active_agent_session.auth_level, 0, "factory default auth_level Off")
        try rsExpectEqual(defaultPod.active_agent_session.state, 0, "factory default session state Idle")

        // 本地 UI + USER_CONFIRMED 提升至 Interactive 并授予租约
        let leaseJSON = """
        {"lease_id":42,"actor_short_id":7,"agent_id":"test-agent","agent_name":"TestAgent","source_host_id":"\(bridge.hostId)","target_host_id":"\(bridge.hostId)","target_display_key":"DEL-1","interactive":true}
        """.data(using: .utf8)!
        let raiseStatus = bridge.dispatchIntent(
            kind: UInt32(MD_INTENT_AGENT_SET_AUTH_LEVEL.rawValue),
            flags: UInt32(MD_INTENT_ORIGIN_LOCAL_UI.rawValue) | UInt32(MD_INTENT_FLAG_USER_CONFIRMED),
            intArg0: Int64(MD_AGENT_AUTH_INTERACTIVE.rawValue),
            payload: leaseJSON
        )
        try rsExpectEqual(raiseStatus, Int32(MD_OK.rawValue), "raise AgentAuthLevel to Interactive")
        try rsExpectEqual(
            bridge.readSnapshotPod()?.active_agent_session.state,
            UInt8(MD_AGENT_ACTIVE.rawValue),
            "lease active after local confirmed grant"
        )

        // SecureEventInput 敏感边界立即将租约挂起至 AwaitingConfirm (4)
        try rsExpect(
            bridge.notifySensitiveBoundary(
                kind: MdSensitiveBoundaryKind.secureEventInput,
                detail: "IsSecureEventInputEnabled=true",
                nowMonoUs: 50_000
            ),
            "notifySensitiveBoundary(SecureEventInput)"
        )
        try rsExpectEqual(
            bridge.readSnapshotPod()?.active_agent_session.state,
            UInt8(MD_AGENT_AWAITING_CONFIRM.rawValue),
            "sensitive boundary moves session to AwaitingConfirm"
        )

        // 导出并校验 Keyed-BLAKE3 审计链
        guard let auditJsonl = bridge.exportAuditJsonl(), !auditJsonl.isEmpty else {
            throw RustSynergyBridgeTestFailure(description: "exportAuditJsonl returned empty")
        }
        guard let validCount = bridge.verifyAuditJsonl(auditJsonl) else {
            throw RustSynergyBridgeTestFailure(description: "verifyAuditJsonl failed on valid log")
        }
        try rsExpect(validCount >= 2, "audit chain contains >= 2 entries (got \(validCount))")
        try rsExpect(auditJsonl.contains("secure_event_input"), "audit log records secure_event_input")

        // 篡改任一字符必须被拒绝
        let tampered = auditJsonl.replacingOccurrences(of: "secure_event_input", with: "tampered_boundary_")
        try rsExpectEqual(bridge.verifyAuditJsonl(tampered), nil, "tampered audit JSONL must fail verification")
    }

    check("M4 offHostNoteManualOverride、offHostActionOutcome(reconnect failed) 与 edgeGlow hidden 解码") {
        let bridge = try rsMakeBridge(hostSuffix: "0015")
        defer { bridge.shutdown() }

        let dualDisplays = [
            RustSystemDisplayDescriptor(displayId: 1, isActive: true, isPhysical: true, isBuiltin: true),
            RustSystemDisplayDescriptor(displayId: 2, isActive: true, isPhysical: true, isBuiltin: false),
        ]

        // 1. offHostNoteManualOverride: 手动重启用后处于远端源 23 超过 900ms 也不得再次软断开
        let overrideSnap = [
            RustOffHostMonitorSnapshot(
                monitorId: "mon-override",
                linkedDisplayId: 2,
                isOnline: true,
                currentSource: 23,
                lockedLocalPort: 29
            ),
        ]
        let ov0 = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: overrideSnap,
            nowMs: 1_000
        )
        try rsExpectEqual(ov0?.actions, [], "debounce before disconnect for mon-override")
        let ovDisc = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: overrideSnap,
            nowMs: 1_950
        )
        try rsExpectEqual(
            ovDisc?.actions,
            [.disconnect(monitorId: "mon-override", displayId: 2, localPort: 29, remoteSource: 23)],
            "mon-override soft-disconnects after 900ms"
        )
        try rsExpectEqual(ovDisc?.autoDisconnectedCount, 1, "mon-override disconnected count == 1")

        let manualAck = bridge.offHostNoteManualOverrideDecoded(
            monitorId: "mon-override",
            displayId: 2,
            enabled: true,
            effectiveSource: 23,
            effectiveLocalPort: 29
        )
        try rsExpectEqual(manualAck?.ok, true, "manual override ack ok")
        try rsExpectEqual(manualAck?.autoDisconnectedCount, 0, "manual override clears autoDisconnectedCount")

        let ovStay0 = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: overrideSnap,
            nowMs: 2_000
        )
        try rsExpectEqual(ovStay0?.actions, [], "manual stay-on-source blocks disconnect at t=2000")
        let ovStayLate = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: overrideSnap,
            nowMs: 3_500
        )
        try rsExpectEqual(ovStayLate?.actions, [], "manual stay-on-source prevents re-disconnect after 900ms")
        try rsExpectEqual(ovStayLate?.autoDisconnectedCount, 0, "autoDisconnectedCount remains 0")

        // 2. offHostActionOutcome(wasReconnect: true, succeeded: false): 恢复 auto-disconnected 状态并按 250ms 重试
        let retrySnapOffHost = [
            RustOffHostMonitorSnapshot(
                monitorId: "mon-retry",
                linkedDisplayId: 2,
                isOnline: true,
                currentSource: 23,
                lockedLocalPort: 29
            ),
        ]
        _ = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: retrySnapOffHost,
            nowMs: 10_000
        )
        let retryDisc = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: retrySnapOffHost,
            nowMs: 10_950
        )
        try rsExpectEqual(retryDisc?.autoDisconnectedCount, 1, "mon-retry disconnected count == 1")

        let retrySnapLocal = [
            RustOffHostMonitorSnapshot(
                monitorId: "mon-retry",
                linkedDisplayId: 2,
                isOnline: true,
                currentSource: 29,
                lockedLocalPort: 29
            ),
        ]
        let retryEmit = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: retrySnapLocal,
            nowMs: 12_000
        )
        try rsExpectEqual(
            retryEmit?.actions,
            [.reconnect(monitorId: "mon-retry", displayId: 2, reason: .returnedToLocalHost)],
            "mon-retry emits reconnect when returned to local host"
        )
        try rsExpectEqual(retryEmit?.autoDisconnectedCount, 0, "tentatively cleared before outcome")

        let failAck = bridge.offHostActionOutcomeDecoded(
            monitorId: "mon-retry",
            wasReconnect: true,
            succeeded: false,
            displayId: 2,
            nowMs: 12_000
        )
        try rsExpectEqual(failAck?.ok, true, "action outcome ack ok")
        try rsExpectEqual(failAck?.autoDisconnectedCount, 1, "failed reconnect restores auto-disconnected state")

        let waitRetry = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: retrySnapLocal,
            nowMs: 12_100
        )
        try rsExpectEqual(waitRetry?.actions, [], "waits inside 250ms retry backoff")
        try rsExpectEqual(waitRetry?.nextWakeupDelayMs, 150, "remaining retry wakeup delay == 150ms")

        let doRetry = bridge.offHostEvalDecoded(
            featureEnabled: true,
            currentDisplays: dualDisplays,
            monitors: retrySnapLocal,
            nowMs: 12_250
        )
        try rsExpectEqual(
            doRetry?.actions,
            [.reconnect(monitorId: "mon-retry", displayId: 2, reason: .returnedToLocalHost)],
            "retries reconnect after 250ms backoff"
        )

        // 3. edgeGlow hidden state 解码且 perpendicular_distance_pt 为有限值 0.0
        guard let glow = bridge.edgeGlowDecoded(
            cursor: RustScreenPoint(x: 500.0, y: 500.0),
            localDisplayKey: "disp-left",
            isGlowAllowed: false
        ) else {
            throw RustSynergyBridgeTestFailure(description: "edgeGlowDecoded returned nil for hidden state")
        }
        try rsExpectEqual(glow.isVisible, false, "edgeGlow hidden isVisible == false")
        try rsExpectEqual(glow.seamId, nil, "edgeGlow hidden seamId == nil")
        try rsExpectEqual(glow.edge, nil, "edgeGlow hidden edge == nil")
        try rsExpectEqual(glow.alpha, 0.0, "edgeGlow hidden alpha == 0.0")
        try rsExpect(glow.perpendicularDistancePt.isFinite, "edgeGlow hidden perpendicularDistancePt must be finite")
        try rsExpectEqual(glow.perpendicularDistancePt, 0.0, "edgeGlow hidden perpendicularDistancePt == 0.0")
    }

    if failed == 0 {
        print("✅ 全部 \(total) 项 RustSynergyBridge 测试通过")
    } else {
        fputs("❌ \(failed)/\(total) 项 RustSynergyBridge 测试失败\n", stderr)
        exit(1)
    }
}
