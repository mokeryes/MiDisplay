import CoreGraphics
import Foundation

private struct PeerTestError: Error, CustomStringConvertible {
    let description: String
}

private func peerExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw PeerTestError(description: message)
    }
}

private func peerExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw PeerTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func peerExpectClose(_ actual: Double, _ expected: Double, tolerance: Double = 0.05, _ message: String = "") throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw PeerTestError(
            description: "\(prefix)expected \(expected) (±\(tolerance)), got \(actual)"
        )
    }
}

func runPeerTests() {
    print("Peer Synergy v2 Core:")
    var passed = 0
    var failed = 0

    func test(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    // 1. MDH2 Handshake Framing + 12B Plaintext Binary Frame Stream Reassembly + MDP1 v2 UDP Codec
    test("v2 线协议：MDH2 握手帧、12B 大端明文二进制流粘包重组与 MDP1 v2 UDP discover/beacon 编解码") {
        let probeHello = PeerProbeHello(
            hostId: "mac-scanner",
            hostName: "MacBook Pro",
            os: "macos",
            ctrlPort: 49528,
            bulkPort: 49529,
            tsMs: 1_765_756_800_100
        )
        let probeAck = PeerProbeAck(
            ok: true,
            hostId: "win-server",
            hostName: "Moker-PC",
            os: "windows",
            ctrlPort: 49528,
            bulkPort: 49529,
            tsMs: 1_765_756_800_105
        )
        let f1 = try PeerHandshakeFraming.encode(probeHello)
        let f2 = try PeerHandshakeFraming.encode(probeAck)
        try peerExpectEqual(Data(f1.prefix(4)), Data("MDH2".utf8), "MDH2 magic")

        // 逐字节喂入检验任意分片粘包重组 + 后续明文二进制帧无缝交接
        let plainTrailing = try PeerPlaintextFrameCodec.encode(
            msgType: .heartbeatPing,
            flags: 0x00,
            streamId: 0,
            seqLow32: 1,
            payload: Data("hello".utf8)
        )
        try peerExpectEqual(plainTrailing.count, 12 + 5, "12B header + 5B raw plaintext (no GCM tag)")
        try peerExpectEqual(
            Data(plainTrailing.prefix(12)),
            Data([0x00, 0x00, 0x00, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01]),
            "exact 12B big-endian frame header"
        )

        let combined = f1 + f2 + plainTrailing
        var hsDecoder = PeerHandshakeFrameDecoder()
        var decodedHs: [Data] = []
        var consumedBytes = 0
        for byte in combined {
            if decodedHs.count < 2 {
                decodedHs.append(contentsOf: try hsDecoder.append(Data([byte])))
                consumedBytes += 1
            } else {
                break
            }
        }
        try peerExpectEqual(decodedHs.count, 2)
        try peerExpectEqual(try JSONDecoder().decode(PeerProbeHello.self, from: decodedHs[0]), probeHello)
        try peerExpectEqual(try JSONDecoder().decode(PeerProbeAck.self, from: decodedHs[1]), probeAck)

        let remainingStream = hsDecoder.drainRemainingBytes() + Data(combined.dropFirst(consumedBytes))
        let fBulk1 = try PeerPlaintextFrameCodec.encode(msgType: .remoteFileIndex, streamId: 1, seqLow32: 2, payload: Data("meta".utf8))
        let fBulk2 = try PeerPlaintextFrameCodec.encode(msgType: .fileChunkData, streamId: 1, seqLow32: 3, payload: Data(repeating: 0xCD, count: 4096))
        let fBulk3 = try PeerPlaintextFrameCodec.encode(msgType: .fileStreamEnd, streamId: 1, seqLow32: 4, payload: Data())
        let fullPlainStream = remainingStream + fBulk1 + fBulk2 + fBulk3

        var plainDecoder = PeerPlaintextFrameStreamDecoder()
        var recovered: [PeerPlaintextWireFrame] = []
        var offset = 0
        while offset < fullPlainStream.count {
            let step = min(137, fullPlainStream.count - offset)
            recovered.append(contentsOf: try plainDecoder.append(Data(fullPlainStream[offset..<(offset + step)])))
            offset += step
        }
        try peerExpectEqual(recovered.count, 4)
        try peerExpectEqual(recovered[0].header.messageType, .heartbeatPing)
        try peerExpectEqual(recovered[0].payload, Data("hello".utf8))
        try peerExpectEqual(recovered[1].header.messageType, .remoteFileIndex)
        try peerExpectEqual(recovered[1].payload, Data("meta".utf8))
        try peerExpectEqual(recovered[2].header.messageType, .fileChunkData)
        try peerExpectEqual(recovered[2].payload.count, 4096)
        try peerExpectEqual(recovered[3].header.messageType, .fileStreamEnd)
        try peerExpectEqual(recovered[3].payload.count, 0)

        // MDP1 v2 UDP beacon & discover
        let discover = PeerBeaconPacket(
            kind: "discover",
            hostId: "host-mac",
            hostName: "MacBook Pro",
            os: "macos",
            isLinkLocal: false,
            isWiredHint: true,
            tsMs: 1_765_756_800_000
        )
        let udpWire = try PeerUdpCodec.encode(discover)
        try peerExpectEqual(Data(udpWire.prefix(4)), PeerWireConstants.udpMagic)
        if case .discover(let decoded) = try PeerUdpCodec.decode(udpWire) {
            try peerExpectEqual(decoded, discover)
            try peerExpectEqual(decoded.v, 2)
        } else {
            throw PeerTestError(description: "expected discover packet")
        }
    }

    test("同一次 recv 收到 server_hello 和首个心跳时，握手只消费 MDH2 帧") {
        // 用本地数据报固定一次 recv 的边界，避免依赖 TCP 何时合并两次发送。
        var pair = [Int32](repeating: -1, count: 2)
        try peerExpect(Darwin.socketpair(AF_UNIX, SOCK_DGRAM, 0, &pair) == 0, "socketpair failed")
        defer {
            Darwin.close(pair[0])
            Darwin.close(pair[1])
        }
        let hello = PeerServerHello.accepted(hostId: "server", hostName: "Server", clientTsEchoMs: 1)
        let json = try JSONEncoder().encode(hello)
        let handshake = try PeerHandshakeFraming.encode(jsonData: json)
        let heartbeat = try PeerPlaintextFrameCodec.encode(
            msgType: .heartbeatPing, streamId: 0, seqLow32: 1, payload: Data("{}".utf8)
        )
        try peerExpect(PeerSocketHelpers.sendAll(fd: pair[0], data: handshake + heartbeat))
        var decoder = PeerHandshakeFrameDecoder()
        let data = try PeerSocketHelpers.readHandshakeFrame(fd: pair[1], decoder: &decoder)
        try peerExpectEqual(data, json)
        try peerExpectEqual(decoder.drainRemainingBytes(), heartbeat)
    }

    // 2. Zero-Code Loopback Probe + Trust Approval/Rejection + Dual-Channel Plaintext + 0x03 Unpair
    test("无码回环：MDH2 TCP 探测双向发现、首次审批允许/拒绝、双信道收发与 0x03 干净解绑") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-peer-v2-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let storeA = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostA.json"))
        let storeB = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostB.json"))

        let engineA = PeerConnectionEngine(
            identityStore: storeA,
            localHostNameProvider: { "MacBook Pro" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1",
            trustHoldTimeoutSeconds: 5.0
        )
        let engineB = PeerConnectionEngine(
            identityStore: storeB,
            localHostNameProvider: { "Moker-PC" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1",
            trustHoldTimeoutSeconds: 5.0
        )
        try engineA.startListeners()
        try engineB.startListeners()
        defer {
            engineA.stop()
            engineB.stop()
        }

        // 2a. 主动 TCP probe_hello -> probe_ack 双向发现
        let probeSeenSem = DispatchSemaphore(value: 0)
        var serverSawScannerHostId: String?
        engineB.onProbeReceived = { probe, _ in
            serverSawScannerHostId = probe.hostId
            probeSeenSem.signal()
        }
        let ack = PeerSubnetScanner.probeHost(
            ip: "127.0.0.1",
            port: engineB.boundCtrlPort,
            localHostId: storeA.hostId,
            localHostName: "MacBook Pro",
            localCtrlPort: engineA.boundCtrlPort,
            localBulkPort: engineA.boundBulkPort,
            timeoutMs: 1000
        )
        try peerExpect(ack != nil, "probeHost should receive probe_ack")
        try peerExpectEqual(ack?.hostId, storeB.hostId)
        try peerExpectEqual(ack?.hostName, "Moker-PC")
        try peerExpect(probeSeenSem.wait(timeout: .now() + 1.0) == .success, "server should record scanner via onProbeReceived")
        try peerExpectEqual(serverSawScannerHostId, storeA.hostId)

        // 2b. 首次入站连接：用户点击「拒绝」必须返回 rejected
        engineB.onPendingTrustRequestChanged = { req in
            if req != nil {
                engineB.rejectPendingTrustRequest()
            }
        }
        let rejectSem = DispatchSemaphore(value: 0)
        var rejectResult: Result<TrustedPeerRecord, Error>?
        engineA.connect(
            ip: "127.0.0.1",
            ctrlPort: engineB.boundCtrlPort,
            bulkPort: engineB.boundBulkPort,
            expectedHostId: storeB.hostId
        ) { res in
            rejectResult = res
            rejectSem.signal()
        }
        try peerExpect(rejectSem.wait(timeout: .now() + 3.0) == .success)
        if case .failure(let err) = rejectResult {
            try peerExpect(String(describing: err).contains("rejected"), "expected rejected error, got \(err)")
        } else {
            throw PeerTestError(description: "expected rejection failure, got \(String(describing: rejectResult))")
        }

        // 2c. 首次入站连接：用户点击「允许」后双方持久化信任并自动挂载 Bulk 通道
        engineB.onPendingTrustRequestChanged = { req in
            if req != nil {
                engineB.approvePendingTrustRequest()
            }
        }
        let approveSem = DispatchSemaphore(value: 0)
        var approveResult: Result<TrustedPeerRecord, Error>?
        engineA.connect(
            ip: "127.0.0.1",
            ctrlPort: engineB.boundCtrlPort,
            bulkPort: engineB.boundBulkPort,
            expectedHostId: storeB.hostId
        ) { res in
            approveResult = res
            approveSem.signal()
        }
        try peerExpect(approveSem.wait(timeout: .now() + 3.0) == .success, "connect should succeed after approval")
        guard case .success(let paired) = approveResult else {
            throw PeerTestError(description: "connect failed: \(String(describing: approveResult))")
        }
        try peerExpectEqual(paired.peerHostId, storeB.hostId)
        try peerExpectEqual(storeA.pairedPeer?.peerHostId, storeB.hostId)
        try peerExpectEqual(storeB.pairedPeer?.peerHostId, storeA.hostId)

        let bulkDeadline = Date().addingTimeInterval(2.0)
        while (!engineA.isBulkConnected || !engineB.isBulkConnected) && Date() < bulkDeadline {
            Thread.sleep(forTimeInterval: 0.02)
        }
        try peerExpect(engineA.isBulkConnected && engineB.isBulkConnected, "bulk channel should auto-attach")

        // 验证 Control JSON + Bulk 64KB 原始明文二进制收发
        let ctrlSem = DispatchSemaphore(value: 0)
        var recvRelay: DdcRelayRequest?
        engineB.registerControlHandler(for: .ddcRelayRequest) { _, payload in
            recvRelay = try? JSONDecoder().decode(DdcRelayRequest.self, from: payload)
            ctrlSem.signal()
        }
        try peerExpect(
            engineA.sendControlJSON(
                msgType: .ddcRelayRequest,
                value: DdcRelayRequest(requestId: "r-v2", pnpId: "DELA1B2", serialNumber: 99, targetInputCode: 15)
            ),
            "sendControlJSON should succeed"
        )
        try peerExpect(ctrlSem.wait(timeout: .now() + 2.0) == .success)
        try peerExpectEqual(recvRelay?.pnpId, "DELA1B2")

        let bulkSem = DispatchSemaphore(value: 0)
        var recvChunk = Data()
        engineB.registerBulkHandler(for: .fileChunkData) { _, payload in
            recvChunk = payload
            bulkSem.signal()
        }
        let sampleChunk = Data(repeating: 0x5A, count: 65_536)
        try peerExpect(engineA.sendBulk(msgType: .fileChunkData, streamId: 7, payload: sampleChunk))
        try peerExpect(bulkSem.wait(timeout: .now() + 2.0) == .success)
        try peerExpectEqual(recvChunk, sampleChunk)

        // 2d. 0x03 PeerUnpairNotify 通知对端同步干净解绑
        let unpairSem = DispatchSemaphore(value: 0)
        var peerGotUnpair = false
        engineB.onPeerUnpaired = {
            peerGotUnpair = true
            unpairSem.signal()
        }
        engineA.sendUnpairNotifyAndDisconnect()
        try peerExpect(unpairSem.wait(timeout: .now() + 2.0) == .success, "peer should receive 0x03 unpair notify")
        try peerExpectEqual(peerGotUnpair, true)
    }

    // 3. Backward-Safe v1 peer_identity.json Decoding
    test("向后兼容：旧版含 v1 sharedLayout 与 peerIdPubHex 的 peer_identity.json 无损加载") {
        let legacyJson = """
        {
          "hostId": "legacy-mac-001",
          "identityPrivateKeyRawHex": "00112233",
          "pairedPeer": {
            "peerHostId": "legacy-win-002",
            "peerHostName": "Old-PC",
            "peerOs": "windows",
            "peerIdPubHex": "04abcdef",
            "pairedAtMs": 1700000000000
          },
          "sharedLayout": {
            "revision": 5,
            "updatedByHostId": "legacy-mac-001",
            "updatedAtMs": 1700000001000,
            "adjacency": {
              "anchorHostId": "legacy-mac-001",
              "anchorDisplayKey": "mac-1",
              "peerHostId": "legacy-win-002",
              "peerDisplayKey": "win-1",
              "edgeOnAnchor": "right",
              "offsetMm": -130.5
            }
          }
        }
        """
        let decoded = try JSONDecoder().decode(PeerPersistedConfig.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(decoded.hostId, "legacy-mac-001")
        try peerExpectEqual(decoded.pairedPeer?.peerHostId, "legacy-win-002")
        try peerExpectEqual(decoded.unifiedLayout, nil)
        try peerExpectEqual(decoded.lastClockBiasMs, 0)
    }

    // 4. Network Interface Whitelist, /24 Subnet Target Enumeration & RTT 300us Hysteresis
    test("网卡白名单（169.254 + RFC 1918）、/24 子网扫描目标枚举与 RTT 300us 迟滞切路") {
        let rawIfaces = [
            PeerInterfaceInfo(name: "utun3", ipv4: "10.0.0.2", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true),
            PeerInterfaceInfo(name: "awdl0", ipv4: "169.254.10.2", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: false),
            PeerInterfaceInfo(name: "vmnet8", ipv4: "192.168.100.1", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true),
            PeerInterfaceInfo(name: "en0", ipv4: "192.168.3.10", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: false),
            PeerInterfaceInfo(name: "en5", ipv4: "169.254.42.10", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: true),
            PeerInterfaceInfo(name: "en6", ipv4: "169.254.0.10", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: true),
            PeerInterfaceInfo(name: "en7", ipv4: "8.8.8.8", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true),
        ]
        let filtered = PeerNetworkInterfaces.filterEligibleInterfaces(rawIfaces)
        try peerExpectEqual(filtered.map(\.name), ["en5", "en0"])
        try peerExpectEqual(filtered[0].broadcastIPv4, "169.254.255.255")
        try peerExpectEqual(filtered[1].broadcastIPv4, "192.168.3.255")

        // /24 仅扫描 RFC 1918 网卡并跳过本机 IP（254 - 1 = 253）
        let scanTargets = PeerSubnetScanner.enumerateScanTargets(interfaces: filtered)
        try peerExpectEqual(scanTargets.count, 253)
        try peerExpect(!scanTargets.contains(where: { $0.ip == "192.168.3.10" }), "must skip local IP")
        try peerExpect(scanTargets.contains(where: { $0.ip == "192.168.3.1" }), "must include .1")
        try peerExpect(scanTargets.contains(where: { $0.ip == "192.168.3.254" }), "must include .254")

        // RTT 迟滞选路状态机
        var selector = PeerEndpointSelector()
        selector.recordBeacon(ip: "192.168.3.20", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: false, nowMs: 1000)
        selector.recordRttSample(ip: "192.168.3.20", rttUs: 1200.0, nowMs: 1000)
        try peerExpectEqual(selector.selectEndpoint(nowMs: 1000).endpoint?.ip, "192.168.3.20")

        selector.recordBeacon(ip: "169.254.42.20", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: true, isWiredHint: true, nowMs: 1500)
        selector.recordRttSample(ip: "169.254.42.20", rttUs: 150.0, nowMs: 1500)
        try peerExpectEqual(selector.selectEndpoint(nowMs: 1500).endpoint?.ip, "192.168.3.20")

        selector.recordRttSample(ip: "169.254.42.20", rttUs: 150.0, nowMs: 2000)
        try peerExpectEqual(selector.selectEndpoint(nowMs: 2000).endpoint?.ip, "169.254.42.20")

        selector.markFailed(ip: "169.254.42.20")
        try peerExpectEqual(selector.selectEndpoint(nowMs: 2500).endpoint?.ip, "192.168.3.20")
    }

    // 5. Canonical Clock Calibration + Strict Latest-updatedAtMs-Wins Conflict Resolution
    test("规范时钟校准（小 hostId 为基准 + 单调递增）与严格 Latest-updatedAtMs-Wins 冲突仲裁") {
        // 小 hostId 作为基准时钟：bias == 0
        var calSmall = PeerClockCalibrator()
        let biasSmall = calSmall.recordSample(
            localSendTsMs: 1000,
            peerTsMs: 6010, // peer 领先 5000ms
            localRecvTsMs: 1020,
            localHostId: "aaaa-mac",
            peerHostId: "zzzz-win"
        )
        try peerExpectEqual(calSmall.peerMinusLocalOffsetMs, 5000)
        try peerExpectEqual(biasSmall, 0, "smaller hostId must have bias 0")

        // 大 hostId 对齐到小 hostId 时钟：bias == peerMinusLocalOffsetMs
        var calLarge = PeerClockCalibrator()
        let biasLarge = calLarge.recordSample(
            localSendTsMs: 6000,
            peerTsMs: 1010, // peer 落后 5000ms
            localRecvTsMs: 6020,
            localHostId: "zzzz-win",
            peerHostId: "aaaa-mac"
        )
        try peerExpectEqual(calLarge.peerMinusLocalOffsetMs, -5000)
        try peerExpectEqual(biasLarge, -5000, "larger hostId must align to smaller hostId")

        // 单调递增保护：即使本地时间回拨，新时间戳仍严格大于 currentLayout.updatedAtMs
        let mono = calLarge.canonicalNowMs(localEpochMs: 1000, currentLayoutUpdatedAtMs: 9000)
        try peerExpectEqual(mono, 9001)

        // Strict Latest-updatedAtMs-Wins：即使离线改了更多次但时间戳较旧，仍输给更新的时间戳！
        let dispA = UnifiedDisplayPlacement(
            hostId: "mac", hostOs: "macos", hostName: "Mac", displayKey: "m1",
            name: "Mac", widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 0
        )
        let older = UnifiedWorkspaceLayout(updatedAtMs: 1_765_757_000_100, updatedByHostId: "mac", displays: [dispA])
        let newer = UnifiedWorkspaceLayout(updatedAtMs: 1_765_757_000_500, updatedByHostId: "win", applyToSystem: true, displays: [dispA])
        try peerExpectEqual(PeerLayoutEngine.resolveConflict(local: older, remote: newer).updatedByHostId, "win")
        try peerExpectEqual(PeerLayoutEngine.resolveConflict(local: newer, remote: older).updatedByHostId, "win")

        // 同时间戳 tie-breaker：较大 updatedByHostId 胜出
        let tieA = UnifiedWorkspaceLayout(updatedAtMs: 5000, updatedByHostId: "host-a", displays: [dispA])
        let tieZ = UnifiedWorkspaceLayout(updatedAtMs: 5000, updatedByHostId: "host-z", displays: [dispA])
        try peerExpectEqual(PeerLayoutEngine.resolveConflict(local: tieA, remote: tieZ).updatedByHostId, "host-z")
    }

    // 6. Per-OS Filtered Projection: Ignore Windows Screens & Close Sandwich Gaps!
    test("按 OS 过滤系统排列投影：忽略 Windows 屏并自动闭合夹心缝隙 [Mac内置][Win竖屏][Mac外接]") {
        // 全局布局：[Mac Builtin (-302, 140, 302x196)] [Win Portrait (0, -130.5, 336x597)] [Mac External (336, 0, 597x336)]
        let macBuiltin = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
            name: "Built-in", isBuiltin: true, isPrimary: false,
            widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982,
            xMm: -302, yMm: 140
        )
        let winPortrait = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-portrait",
            name: "Xiaomi 27", isBuiltin: false, isPrimary: true, rotationDegrees: 90,
            widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560,
            xMm: 0, yMm: -130.5
        )
        let macExternal = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
            name: "DELL U2723QE", isBuiltin: false, isPrimary: true,
            widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440,
            xMm: 336, yMm: 0
        )
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 2000,
            updatedByHostId: "mac-1",
            applyToSystem: true,
            displays: [macBuiltin, winPortrait, macExternal]
        )

        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: layout,
            hostId: "mac-1",
            localDisplaySizes: [
                "mac-builtin": CGSize(width: 1512, height: 982),
                "mac-ext": CGSize(width: 2560, height: 1440),
            ],
            primaryDisplayKey: "mac-ext"
        )

        // 严格只包含 2 块 Mac 屏幕（完全忽略 Windows 竖屏）
        try peerExpectEqual(projected.count, 2)
        let pExt = projected.first(where: { $0.displayKey == "mac-ext" })!
        let pBuiltin = projected.first(where: { $0.displayKey == "mac-builtin" })!

        // Mac 外接主屏锚定在 (0, 0)
        try peerExpectEqual(pExt.osX, 0)
        try peerExpectEqual(pExt.osY, 0)

        // Mac 内置屏自动闭合中间 336mm 的 Windows 夹心缝隙，严丝合缝贴在 Mac 外接屏左侧（osX = -1512）！
        try peerExpectEqual(pBuiltin.osX, -1512, "sandwich gap must close cleanly to left edge")
        // 跨 PPI 重叠中点对齐 Y: ov=[140, 336] -> yRefMm=238 -> yRefOs=1020 -> rawY=round(1020 - 491)=529
        try peerExpectEqual(pBuiltin.osY, 529, "cross-PPI midpoint Y alignment preserved")

        // OS 布局变更 BFS：两块相邻 Mac 屏转为物理毫米并推开重叠的 Windows 屏
        let macTopo = PeerHostTopology(
            hostId: "mac-1",
            hostName: "MacBook Pro",
            os: "macos",
            activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-ext", name: "DELL", pnpId: "DELA1B2", serialNumber: 1,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 597, orientedHeightMm: 336,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
                PeerDisplayDescriptor(
                    displayKey: "mac-builtin", name: "Built-in", pnpId: "", serialNumber: 0,
                    boundsX: -1512, boundsY: 458, boundsW: 1512, boundsH: 982,
                    pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 302, orientedHeightMm: 196,
                    isActive: true, isBuiltin: true, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )
        let bfsPlacements = PeerLayoutEngine.convertHostTopologyToMmPlacements(topology: macTopo, anchorOriginMm: .zero)
        try peerExpectEqual(bfsPlacements.count, 2)
        let bfsBuiltin = bfsPlacements.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(bfsBuiltin.xMm, -302.0)
        // 跨 PPI 重叠中点反推: ovOs=[458, 1440] -> yRefOs=949 -> yRefMm=(949/1440)*336=221.433 -> yMm=221.433-98=123.4
        try peerExpectClose(bfsBuiltin.yMm, 123.4, tolerance: 0.2)
    }

    // 7. Cross-Host DDC Monitor Matching & Bidirectional Relay Routing
    test("跨机共享 DDC 显示器匹配（PnP+序列号 / 唯一 PnP 兜底 / 离线记忆屏）与双向切源中继路由") {
        let parsed = PeerDdcMatcher.parseEdidDisplayKey("10AC:A1B2:00BC614E")
        try peerExpectEqual(parsed?.pnpId, "DELA1B2")
        try peerExpectEqual(parsed?.serialNumber, 0x00BC614E)

        let localActiveDell = LocalDdcMonitorIdentity(
            displayKey: "mac-dell-1",
            displayName: "DELL U2723QE",
            pnpId: "DELA1B2",
            serialNumber: 12345678,
            isCurrentlyActiveLocally: true,
            anchoredLocalVcp60: 0x0F
        )
        let localOfflineLg = LocalDdcMonitorIdentity(
            displayKey: "mac-lg-offline",
            displayName: "LG UltraFine",
            pnpId: "GSM5B01",
            serialNumber: 0,
            isCurrentlyActiveLocally: false,
            anchoredLocalVcp60: 0x1B
        )

        let peerTopology = PeerHostTopology(
            hostId: "win-1",
            hostName: "Workstation-Win",
            os: "windows",
            activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-dell",
                    name: "DELL U2723QE",
                    pnpId: "DELA1B2",
                    serialNumber: 12345678,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5,
                    rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x11
                ),
                PeerDisplayDescriptor(
                    displayKey: "win-lg",
                    name: "LG 27UP850",
                    pnpId: "GSM5B01",
                    serialNumber: 999,
                    boundsX: 2560, boundsY: 0, boundsW: 1920, boundsH: 1080,
                    pixelWidth: 1920, pixelHeight: 1080, scaleFactor: 1.0,
                    rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x12
                ),
            ]
        )

        let matches = PeerDdcMatcher.matchMonitors(
            localMonitors: [localActiveDell, localOfflineLg],
            peerTopology: peerTopology
        )
        try peerExpectEqual(matches.count, 2)
        try peerExpectEqual(matches.first(where: { $0.local.displayKey == "mac-dell-1" })?.peerAnchoredVcp60, 0x11)
        try peerExpectEqual(matches.first(where: { $0.local.displayKey == "mac-lg-offline" })?.canPullBackViaPeerRelay, true)

        let incomingReq = DdcRelayRequest(
            requestId: "req-42",
            pnpId: "DELA1B2",
            serialNumber: 12345678,
            targetDisplayKey: "",
            vcpCode: DdcVcpCode.inputSource,
            targetInputCode: 0x11
        )
        let target = PeerDdcMatcher.matchIncomingRelayTarget(
            request: incomingReq,
            localActiveMonitors: [localActiveDell, localOfflineLg]
        )
        try peerExpectEqual(target?.displayKey, "mac-dell-1")
    }

    // 8. PeerHostTopology Backward-Compatible Transport Metadata JSON Codec
    test("PeerHostTopology 扩展字段（localTransport / localLinkLocal）编解码与旧版 JSON 向后兼容") {
        let withMeta = PeerHostTopology(
            hostId: "mac-1",
            hostName: "MacBook Pro",
            os: "macos",
            activeDisplayCount: 1,
            displays: [],
            localTransport: "wired",
            localLinkLocal: true
        )
        let encoded = try JSONEncoder().encode(withMeta)
        let decoded = try JSONDecoder().decode(PeerHostTopology.self, from: encoded)
        try peerExpectEqual(decoded, withMeta)
        try peerExpectEqual(decoded.localTransport, "wired")
        try peerExpectEqual(decoded.localLinkLocal, true)

        // 旧版本无 localTransport / localLinkLocal 字段 JSON 必须 100% 无损反序列化
        let legacyJson = """
        {
          "hostId": "win-legacy",
          "hostName": "Old-Win",
          "os": "windows",
          "activeDisplayCount": 0,
          "displays": []
        }
        """
        let decodedLegacy = try JSONDecoder().decode(PeerHostTopology.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(decodedLegacy.hostId, "win-legacy")
        try peerExpectEqual(decodedLegacy.localTransport, nil)
        try peerExpectEqual(decodedLegacy.localLinkLocal, nil)
    }

    // 9. Ghost Screen Eradication: updateLocalClusterFromOsChange + reconcileUnifiedLayout on SharedLayoutSync
    test("幽灵屏幕根治：updateLocalClusterFromOsChange 剔除已下线 XMI27B3 (serial=0) 幽灵屏 + SharedLayoutSync 裁剪") {
        let macBuiltin = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "Built-in", pnpId: "", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 302, orientedHeightMm: 196,
            isActive: true, isBuiltin: true, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        // 共享小米 27 寸屏（serialNumber == 0）刚切换到 Mac 竖屏模式
        let macSharedXmiVert = PeerDisplayDescriptor(
            displayKey: "mac-xmi", name: "XMI27B3", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 1512, boundsY: -300, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 336, orientedHeightMm: 597,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
        )
        let macTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 2, displays: [macBuiltin, macSharedXmiVert]
        )

        // Windows 侧：原来的 XMI27B3 横屏已软断开/下线（isActive = false），仅剩自己的另一块活跃屏 win-main
        let winMainDesc = PeerDisplayDescriptor(
            displayKey: "win-main", name: "DELL U2723QE", pnpId: "DELA1B2", serialNumber: 42,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
        )
        let winOfflineGhostDesc = PeerDisplayDescriptor(
            displayKey: "win-xmi-ghost", name: "XMI27B3", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 2560, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: false, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
        )
        let winTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Moker-PC", os: "windows",
            activeDisplayCount: 1, displays: [winMainDesc, winOfflineGhostDesc]
        )

        // 旧布局里残留了 win-xmi-ghost（serialNumber == 0 的横屏）
        let staleLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: "win-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    name: "Built-in", isBuiltin: true, isPrimary: true,
                    widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 0, yMm: 0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-main",
                    pnpId: "DELA1B2", serialNumber: 42, name: "DELL Old Name", isPrimary: true,
                    widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 700, yMm: -50
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-xmi-ghost",
                    pnpId: "XMI27B3", serialNumber: 0, name: "XMI27B3",
                    widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 1297, yMm: -50
                ),
            ]
        )

        // 9a. OS 变更时传入 peerTopology，必须彻底剔除 win-xmi-ghost 并保留 win-main 的用户坐标 (700, -50) 与刷新名称
        let updatedFromOs = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: staleLayout,
            localTopology: macTopo,
            peerTopology: winTopo,
            updatedAtMs: 2000
        )
        try peerExpect(!updatedFromOs.displays.contains(where: { $0.displayKey == "win-xmi-ghost" }), "offline XMI27B3 ghost must be pruned")
        try peerExpectEqual(updatedFromOs.displays.count, 3)
        let keptWinMain = updatedFromOs.displays.first(where: { $0.displayKey == "win-main" })
        try peerExpect(keptWinMain != nil, "active peer display must be preserved")
        try peerExpectClose(keptWinMain!.xMm, 700.0)
        try peerExpectClose(keptWinMain!.yMm, -50.0)
        try peerExpectEqual(keptWinMain!.name, "DELL U2723QE")

        // 9b. 收到赢得 LWW 但携带幽灵屏（旧本机屏 + 旧对端屏）的远端 SharedLayoutSync，经 reconcileUnifiedLayout 保留活跃坐标并裁剪幽灵屏
        let remoteWinningWithGhosts = UnifiedWorkspaceLayout(
            updatedAtMs: 3000,
            updatedByHostId: "win-1",
            applyToSystem: true,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    name: "Built-in", isBuiltin: true, isPrimary: true,
                    widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 10, yMm: 20
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-xmi",
                    pnpId: "XMI27B3", serialNumber: 0, name: "XMI27B3", rotationDegrees: 90,
                    widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: 312, yMm: -100
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-dead-ghost",
                    name: "Dead Mac Screen", widthMm: 500, heightMm: 300, logicalW: 1920, logicalH: 1080, xMm: -500, yMm: 0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-main",
                    pnpId: "DELA1B2", serialNumber: 42, name: "DELL U2723QE", isPrimary: true,
                    widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 648, yMm: 40
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-xmi-ghost",
                    pnpId: "XMI27B3", serialNumber: 0, name: "XMI27B3",
                    widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 1245, yMm: 40
                ),
            ]
        )
        let prunedRemote = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: remoteWinningWithGhosts,
            localTopology: macTopo,
            peerTopology: winTopo,
            updatedByHostId: remoteWinningWithGhosts.updatedByHostId,
            updatedAtMs: remoteWinningWithGhosts.updatedAtMs
        )
        try peerExpectEqual(prunedRemote.displays.count, 3)
        try peerExpect(!prunedRemote.displays.contains(where: { $0.displayKey == "mac-dead-ghost" }), "dead local ghost must be pruned")
        try peerExpect(!prunedRemote.displays.contains(where: { $0.displayKey == "win-xmi-ghost" }), "dead peer ghost must be pruned")
        let syncedWinMain = prunedRemote.displays.first(where: { $0.displayKey == "win-main" })!
        try peerExpectClose(syncedWinMain.xMm, 648.0, tolerance: 0.1, "active peer coordinate from remote must be kept")
        try peerExpectClose(syncedWinMain.yMm, 40.0, tolerance: 0.1, "active peer coordinate from remote must be kept")
    }

    // 10. Wired Auto-Discovery Source Interface Matching & isWiredHint Protection
    test("有线直连源网卡同网段匹配（优先 wired）与 TCP 握手不覆盖已知 isWiredHint") {
        let ifaces = [
            PeerInterfaceInfo(name: "en0", ipv4: "192.168.3.10", netmask: "255.255.255.0", broadcastIPv4: "192.168.3.255", isLinkLocal: false, isWiredHint: false),
            PeerInterfaceInfo(name: "en5", ipv4: "192.168.3.11", netmask: "255.255.255.0", broadcastIPv4: "192.168.3.255", isLinkLocal: false, isWiredHint: true),
            PeerInterfaceInfo(name: "en6", ipv4: "169.254.42.10", netmask: "255.255.0.0", broadcastIPv4: "169.254.255.255", isLinkLocal: true, isWiredHint: true),
        ]
        try peerExpectEqual(PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: "169.254.99.5", among: ifaces)?.name, "en6")
        try peerExpectEqual(PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: "192.168.3.53", among: ifaces)?.name, "en5", "same subnet should prefer wired interface")
        try peerExpectEqual(PeerNetworkInterfaces.matchingSourceInterface(forTargetIP: "10.0.0.5", among: ifaces), nil)

        var selector = PeerEndpointSelector()
        selector.recordBeacon(ip: "192.168.3.53", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: true, nowMs: 1000)
        try peerExpectEqual(selector.candidatesByIp["192.168.3.53"]?.isWiredHint, true)
        // 后续收到纯 TCP probe（isWiredHint == nil 或 preserveWiredHint: true + false）不可把已知 wired 覆盖成 false
        selector.recordBeacon(ip: "192.168.3.53", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: nil, preserveWiredHint: true, nowMs: 1200)
        try peerExpectEqual(selector.candidatesByIp["192.168.3.53"]?.isWiredHint, true)
        selector.recordBeacon(ip: "192.168.3.53", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: false, preserveWiredHint: true, nowMs: 1400)
        try peerExpectEqual(selector.candidatesByIp["192.168.3.53"]?.isWiredHint, true)
    }

    // 11. Transport Kind Race Fix (No wifiSnapshot) + Heterogeneous Transport Labels & Dual-IP Formatting
    test("介质识别防竞态（无 wifiSnapshot 不误判 Wi-Fi 为 wired）与异构连接文案/双端 IP 拼装") {
        // 无 wifiSnapshot 时：传入同步 SCNetworkInterface 提示 .wifi -> .wifi
        try peerExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(
                localInterfaceName: "en0",
                wifiInterfaceName: nil,
                remoteIP: "192.168.3.53",
                localInterfaceTransportHint: .wifi
            ),
            .wifi
        )
        // 无 wifiSnapshot 且无同步提示时：不可盲目把 en0 判成 .wired，应回退 .unknown
        try peerExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(
                localInterfaceName: "en0",
                wifiInterfaceName: nil,
                remoteIP: "192.168.3.53",
                localInterfaceTransportHint: nil
            ),
            .unknown
        )
        // 169.254 Link-Local 即使无 wifiSnapshot 也判定为 .wired
        try peerExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(
                localInterfaceName: "en5",
                wifiInterfaceName: nil,
                remoteIP: "169.254.42.20",
                localInterfaceTransportHint: nil
            ),
            .wired
        )

        // 异构介质文案与图标 + 双端 IP 拼装
        let directWired = PeerLinkDiagnosticReport(
            transport: .wired, activeInterfaceName: "en5",
            localIP: "169.254.42.10", remoteIP: "169.254.42.20",
            isLinkLocal: true, peerTransport: .wired, peerLinkLocal: true,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(directWired.displayTransportLabel, "有线直连")
        try peerExpectEqual(directWired.displayTransportSymbol, "cable.connector")
        try peerExpectEqual(directWired.connectionMetadataLine, "有线直连 · 对端 169.254.42.20 · 本机 169.254.42.10")

        let lanWired = PeerLinkDiagnosticReport(
            transport: .wired, activeInterfaceName: "en5",
            localIP: "192.168.3.10", remoteIP: "192.168.3.53",
            isLinkLocal: false, peerTransport: .wired, peerLinkLocal: false,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(lanWired.displayTransportLabel, "有线连接")
        try peerExpectEqual(lanWired.displayTransportSymbol, "cable.connector")
        try peerExpectEqual(lanWired.connectionMetadataLine, "有线连接 · 对端 192.168.3.53 · 本机 192.168.3.10")

        let bothWifi = PeerLinkDiagnosticReport(
            transport: .wifi, activeInterfaceName: "en0",
            localIP: "192.168.3.10", remoteIP: "192.168.3.53",
            isLinkLocal: false, peerTransport: .wifi, peerLinkLocal: false,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(bothWifi.displayTransportLabel, "无线连接")
        try peerExpectEqual(bothWifi.displayTransportSymbol, "wifi")
        try peerExpectEqual(bothWifi.connectionMetadataLine, "无线连接 · 对端 192.168.3.53 · 本机 192.168.3.10")

        let localWiredRemoteWifi = PeerLinkDiagnosticReport(
            transport: .wired, activeInterfaceName: "en5",
            localIP: "192.168.3.10", remoteIP: "192.168.3.53",
            isLinkLocal: false, peerTransport: .wifi, peerLinkLocal: false,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(localWiredRemoteWifi.displayTransportLabel, "本机有线/对端无线")
        try peerExpectEqual(localWiredRemoteWifi.displayTransportSymbol, "cable.connector")
        try peerExpectEqual(localWiredRemoteWifi.connectionMetadataLine, "本机有线/对端无线 · 对端 192.168.3.53 · 本机 192.168.3.10")

        let localWifiRemoteWired = PeerLinkDiagnosticReport(
            transport: .wifi, activeInterfaceName: "en0",
            localIP: "192.168.3.10", remoteIP: "192.168.3.53",
            isLinkLocal: false, peerTransport: .wired, peerLinkLocal: false,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(localWifiRemoteWired.displayTransportLabel, "本机无线/对端有线")
        try peerExpectEqual(localWifiRemoteWired.displayTransportSymbol, "wifi")
        try peerExpectEqual(localWifiRemoteWired.connectionMetadataLine, "本机无线/对端有线 · 对端 192.168.3.53 · 本机 192.168.3.10")

        // 未知介质与单侧 IP 缺失省略对应段
        let partialIp = PeerLinkDiagnosticReport(
            transport: .unknown, activeInterfaceName: nil,
            localIP: nil, remoteIP: "192.168.3.53",
            isLinkLocal: false, peerTransport: .unknown, peerLinkLocal: false,
            wifi: nil, rttSummary: "n/a", advisory: .none
        )
        try peerExpectEqual(partialIp.displayTransportLabel, "局域网连接")
        try peerExpectEqual(partialIp.displayTransportSymbol, "network")
        try peerExpectEqual(partialIp.connectionMetadataLine, "局域网连接 · 对端 192.168.3.53")

        try peerExpectEqual(PeerLinkDiagnosticReport.empty.connectionMetadataLine, nil)
    }

    // 12. Clamshell Close -> Reopen via updateLocalClusterFromOsChange (Zero Drift)
    test("盒盖开盖布局零漂移：updateLocalClusterFromOsChange 以存活参考屏平移对齐（3 屏真实拓扑）") {
        let winPortrait = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-portrait",
            pnpId: "XMI27B3", serialNumber: 101, name: "Win 竖屏", isBuiltin: false, isPrimary: true,
            rotationDegrees: 90, widthMm: 336.0, heightMm: 599.3, logicalW: 1440, logicalH: 2560,
            xMm: 600.1, yMm: -102.3
        )
        let macLandscape = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
            pnpId: "DELA1B2", serialNumber: 202, name: "Mac 横屏", isBuiltin: false, isPrimary: false,
            rotationDegrees: 0, widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: 936.1, yMm: -5.0
        )
        let macBuiltin = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
            pnpId: "", serialNumber: 0, name: "Mac 内置屏", isBuiltin: true, isPrimary: true,
            rotationDegrees: 0, widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
            xMm: 1535.4, yMm: 139.6
        )
        let initialLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: "mac-1",
            displays: [winPortrait, macLandscape, macBuiltin]
        )

        let winTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Moker-PC", os: "windows", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-portrait", name: "Win 竖屏", pnpId: "XMI27B3", serialNumber: 101,
                    boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 336.0, orientedHeightMm: 599.3,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )

        // 12a. 模拟合盖：Mac 内置屏消失，Mac 横屏升为主屏
        let closedMacTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-ext", name: "Mac 横屏", pnpId: "DELA1B2", serialNumber: 202,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
            ]
        )
        let closedLayout = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: initialLayout,
            localTopology: closedMacTopo,
            peerTopology: winTopo,
            updatedAtMs: 2000
        )
        try peerExpectEqual(closedLayout.displays.count, 2)
        let closedMacExt = closedLayout.displays.first(where: { $0.displayKey == "mac-ext" })!
        let closedWin = closedLayout.displays.first(where: { $0.displayKey == "win-portrait" })!
        try peerExpectClose(closedMacExt.xMm, 936.1, tolerance: 0.1)
        try peerExpectClose(closedMacExt.yMm, -5.0, tolerance: 0.1)
        try peerExpectClose(closedWin.xMm, 600.1, tolerance: 0.1)
        try peerExpectClose(closedWin.yMm, -102.3, tolerance: 0.1)

        // 12b. 模拟开盖：Mac 内置屏恢复为主屏，OS 中 Mac 横屏位于其左侧 dx = -599.3 mm, dy = -144.6 mm
        // (-723.0 / 1117.0) * 223.4 = -144.6 mm 精确对应
        let reopenedMacTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-builtin", name: "Mac 内置屏", pnpId: "", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 1728, boundsH: 1117,
                    pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 344.7, orientedHeightMm: 223.4,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: "mac-ext", name: "Mac 横屏", pnpId: "DELA1B2", serialNumber: 202,
                    boundsX: -2560, boundsY: -723, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
            ]
        )
        let reopenedLayout = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: closedLayout,
            localTopology: reopenedMacTopo,
            peerTopology: winTopo,
            updatedAtMs: 3000
        )
        try peerExpectEqual(reopenedLayout.displays.count, 3)
        let rWin = reopenedLayout.displays.first(where: { $0.displayKey == "win-portrait" })!
        let rExt = reopenedLayout.displays.first(where: { $0.displayKey == "mac-ext" })!
        let rBuiltin = reopenedLayout.displays.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(rWin.xMm, 600.1, tolerance: 0.1, "Win 竖屏不可被推离")
        try peerExpectClose(rWin.yMm, -102.3, tolerance: 0.1, "Win 竖屏不可被推离")
        try peerExpectClose(rExt.xMm, 936.1, tolerance: 0.1, "Mac 横屏坐标应零漂移")
        try peerExpectClose(rExt.yMm, -5.0, tolerance: 0.1, "Mac 横屏坐标应零漂移")
        try peerExpectClose(rBuiltin.xMm, 1535.4, tolerance: 0.1, "Mac 内置屏应精准复位")
        // 跨 PPI 重叠中点反推（boundsY=-723, ovOs=[0,717], yRefOs=358.5）：mac-ext 相对 mac-builtin 为 -180.7mm -> 175.7mm
        try peerExpectClose(rBuiltin.yMm, 175.7, tolerance: 0.1, "Mac 内置屏应按跨 PPI 重叠中点精准复位")
    }

    // 13. Clamshell Close -> Reopen via reconcileUnifiedLayout (Zero Drift)
    test("盒盖开盖布局零漂移：reconcileUnifiedLayout 本机主屏回归不回退原点撕裂集群") {
        let closedLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 2000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-portrait",
                    pnpId: "XMI27B3", serialNumber: 101, name: "Win 竖屏", isBuiltin: false, isPrimary: true,
                    rotationDegrees: 90, widthMm: 336.0, heightMm: 599.3, logicalW: 1440, logicalH: 2560,
                    xMm: 600.1, yMm: -102.3
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
                    pnpId: "DELA1B2", serialNumber: 202, name: "Mac 横屏", isBuiltin: false, isPrimary: true,
                    rotationDegrees: 0, widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 936.1, yMm: -5.0
                ),
            ]
        )
        let reopenedMacTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-builtin", name: "Mac 内置屏", pnpId: "", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 1728, boundsH: 1117,
                    pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 344.7, orientedHeightMm: 223.4,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: "mac-ext", name: "Mac 横屏", pnpId: "DELA1B2", serialNumber: 202,
                    boundsX: -2560, boundsY: -723, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
            ]
        )
        let winTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Moker-PC", os: "windows", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-portrait", name: "Win 竖屏", pnpId: "XMI27B3", serialNumber: 101,
                    boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 336.0, orientedHeightMm: 599.3,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )

        let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: closedLayout,
            localTopology: reopenedMacTopo,
            peerTopology: winTopo,
            updatedByHostId: "mac-1",
            updatedAtMs: 3000
        )
        try peerExpectEqual(reconciled.displays.count, 3)
        let rWin = reconciled.displays.first(where: { $0.displayKey == "win-portrait" })!
        let rExt = reconciled.displays.first(where: { $0.displayKey == "mac-ext" })!
        let rBuiltin = reconciled.displays.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(rBuiltin.xMm, 1535.4, tolerance: 0.1, "Mac 内置屏应精准回到 X=1535.4")
        try peerExpectClose(rBuiltin.yMm, 175.7, tolerance: 0.1, "Mac 内置屏应按跨 PPI 重叠中点精准回到 Y=175.7")
        try peerExpectClose(rExt.xMm, 936.1, tolerance: 0.1, "Mac 横屏应留在 (936.1, -5.0)")
        try peerExpectClose(rExt.yMm, -5.0, tolerance: 0.1, "Mac 横屏应留在 (936.1, -5.0)")
        try peerExpectClose(rWin.xMm, 600.1, tolerance: 0.1, "Win 竖屏应留在 (600.1, -102.3)")
        try peerExpectClose(rWin.yMm, -102.3, tolerance: 0.1, "Win 竖屏应留在 (600.1, -102.3)")
    }

    // 14. Peer Returning Display Reference Alignment
    test("对端回归屏参考对齐：对端主屏下线后恢复按对端 OS 相对偏移精准复位，而非盲目挂右侧居中") {
        // 现有布局中：本机在右侧 (1000, 0)，对端仅剩副屏 win-sub 在 (500, 50)
        let existingLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-main",
                    name: "Mac Main", isBuiltin: true, isPrimary: true,
                    widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
                    xMm: 1000.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-sub",
                    pnpId: "DEL0002", serialNumber: 2, name: "Win Sub", isBuiltin: false, isPrimary: true,
                    widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560,
                    xMm: 500.0, yMm: 50.0
                ),
            ]
        )
        let macTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-main", name: "Mac Main", pnpId: "", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 1728, boundsH: 1117,
                    pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 344.7, orientedHeightMm: 223.4,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )
        // 对端主屏 win-primary 回归，在 Windows OS 中位于 win-sub 左侧（win-sub 在 win-primary 右侧 boundsX = 2560, boundsY = 360）
        // 在 raw 中：win-primary @ (0, 0, 597x336)，win-sub @ (597.0, (360/1440)*336 = 84.0)
        // 以存活屏 win-sub @ (500.0, 50.0) 平移：dx = 500 - 597 = -97.0，dy = 50 - 84 = -34.0
        // 故 win-primary 应精准复位到 (-97.0, -34.0)，而非被扔到 baseBox.maxX (1344.7) 右侧！
        let winReopenedTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Moker-PC", os: "windows", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-primary", name: "Win Primary", pnpId: "DEL0001", serialNumber: 1,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
                    orientedWidthMm: 597.0, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
                PeerDisplayDescriptor(
                    displayKey: "win-sub", name: "Win Sub", pnpId: "DEL0002", serialNumber: 2,
                    boundsX: 2560, boundsY: 360, boundsW: 1440, boundsH: 2560,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 336.0, orientedHeightMm: 597.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )

        let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: existingLayout,
            localTopology: macTopo,
            peerTopology: winReopenedTopo,
            updatedByHostId: "win-1",
            updatedAtMs: 2000
        )
        try peerExpectEqual(reconciled.displays.count, 3)
        let pWinPrimary = reconciled.displays.first(where: { $0.displayKey == "win-primary" })!
        let pWinSub = reconciled.displays.first(where: { $0.displayKey == "win-sub" })!
        try peerExpectClose(pWinSub.xMm, 500.0, tolerance: 0.1, "存活对端副屏保持原坐标")
        try peerExpectClose(pWinSub.yMm, 50.0, tolerance: 0.1, "存活对端副屏保持原坐标")
        try peerExpectClose(pWinPrimary.xMm, -97.0, tolerance: 0.1, "回归对端主屏应按 OS 偏移精准复位到左侧")
        try peerExpectClose(pWinPrimary.yMm, -34.1, tolerance: 0.15, "回归对端主屏应按跨 PPI 重叠中点精准复位到左侧")

        // updateLocalClusterFromOsChange 的对端分支也应保持一致的参考屏平移对齐
        let updatedFromOs = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: existingLayout,
            localTopology: macTopo,
            peerTopology: winReopenedTopo,
            updatedAtMs: 2500
        )
        let osWinPrimary = updatedFromOs.displays.first(where: { $0.displayKey == "win-primary" })!
        try peerExpectClose(osWinPrimary.xMm, -97.0, tolerance: 0.1)
        try peerExpectClose(osWinPrimary.yMm, -34.1, tolerance: 0.15)
    }

    // 15. Complete Display Key Replacement Fallback
    test("全量换屏兜底：本地所有 displayKey 全部变更时仍锚定原本地旧坐标而非漂移到原点") {
        let existingLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "old-mac-1",
                    name: "Old Mac Screen", isBuiltin: false, isPrimary: true,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 820.5, yMm: -120.0
                ),
            ]
        )
        let brandNewLocalTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "new-mac-primary", name: "New Primary", pnpId: "GSM1111", serialNumber: 11,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 600.0, orientedHeightMm: 340.0,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
                PeerDisplayDescriptor(
                    displayKey: "new-mac-side", name: "New Side", pnpId: "GSM2222", serialNumber: 22,
                    boundsX: 2560, boundsY: 0, boundsW: 1920, boundsH: 1080,
                    pixelWidth: 1920, pixelHeight: 1080, scaleFactor: 1.0, rotationDegrees: 0,
                    orientedWidthMm: 500.0, orientedHeightMm: 280.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
            ]
        )

        let fromOs = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: existingLayout,
            localTopology: brandNewLocalTopo,
            peerTopology: nil,
            updatedAtMs: 2000
        )
        try peerExpectEqual(fromOs.displays.count, 2)
        let osNewPrimary = fromOs.displays.first(where: { $0.displayKey == "new-mac-primary" })!
        let osNewSide = fromOs.displays.first(where: { $0.displayKey == "new-mac-side" })!
        try peerExpectClose(osNewPrimary.xMm, 820.5, tolerance: 0.1)
        try peerExpectClose(osNewPrimary.yMm, -120.0, tolerance: 0.1)
        try peerExpectClose(osNewSide.xMm, 1420.5, tolerance: 0.1)
        // 跨 PPI 重叠中点反推: (540/1440)*340 - (540/1080)*280 = -12.5mm -> -120.0 - 12.5 = -132.5
        try peerExpectClose(osNewSide.yMm, -132.5, tolerance: 0.1)

        let fromReconcile = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: existingLayout,
            localTopology: brandNewLocalTopo,
            peerTopology: nil,
            updatedByHostId: "mac-1",
            updatedAtMs: 3000
        )
        try peerExpectEqual(fromReconcile.displays.count, 2)
        let recNewPrimary = fromReconcile.displays.first(where: { $0.displayKey == "new-mac-primary" })!
        let recNewSide = fromReconcile.displays.first(where: { $0.displayKey == "new-mac-side" })!
        try peerExpectClose(recNewPrimary.xMm, 820.5, tolerance: 0.1)
        try peerExpectClose(recNewPrimary.yMm, -120.0, tolerance: 0.1)
        try peerExpectClose(recNewSide.xMm, 1420.5, tolerance: 0.1)
        try peerExpectClose(recNewSide.yMm, -132.5, tolerance: 0.1)
    }

    // 16. AdvertisedEndpoints Wire Contract + Backward Compatibility
    test("线协议契约：PeerHostTopology.advertisedEndpoints JSON 字节对齐与旧版缺省兼容") {
        let eps = [
            PeerAdvertisedEndpoint(
                ip: "fe80::cd7:3884:9aec:e673",
                family: "ipv6",
                transport: "wired",
                isLinkLocal: true,
                ctrlPort: 49528,
                bulkPort: 49529
            ),
            PeerAdvertisedEndpoint(
                ip: "169.254.1.2",
                family: "ipv4",
                transport: "wired",
                isLinkLocal: true,
                ctrlPort: 49528,
                bulkPort: 49529
            ),
            PeerAdvertisedEndpoint(
                ip: "192.168.3.64",
                family: "ipv4",
                transport: "wifi",
                isLinkLocal: false,
                ctrlPort: 49528,
                bulkPort: 49529
            ),
        ]
        let topo = PeerHostTopology(
            hostId: "mac-1",
            hostName: "MacBook Pro",
            os: "macos",
            activeDisplayCount: 1,
            displays: [],
            localTransport: "wifi",
            localLinkLocal: false,
            advertisedEndpoints: eps
        )
        let data = try JSONEncoder().encode(topo)
        let jsonObj = try JSONSerialization.jsonObject(with: data) as? [String: Any]
        let rawEps = jsonObj?["advertisedEndpoints"] as? [[String: Any]]
        try peerExpectEqual(rawEps?.count, 3)
        try peerExpectEqual(rawEps?[0]["ip"] as? String, "fe80::cd7:3884:9aec:e673")
        try peerExpectEqual(rawEps?[0]["family"] as? String, "ipv6")
        try peerExpectEqual(rawEps?[0]["transport"] as? String, "wired")
        try peerExpectEqual(rawEps?[0]["isLinkLocal"] as? Bool, true)
        try peerExpectEqual(rawEps?[0]["ctrlPort"] as? Int, 49528)
        try peerExpectEqual(rawEps?[0]["bulkPort"] as? Int, 49529)

        let decoded = try JSONDecoder().decode(PeerHostTopology.self, from: data)
        try peerExpectEqual(decoded, topo)

        // 旧版无 advertisedEndpoints 字段 JSON 解码为 nil
        let legacyJson = """
        {"hostId":"win-old","hostName":"Old","os":"windows","activeDisplayCount":0,"displays":[]}
        """
        let decodedOld = try JSONDecoder().decode(PeerHostTopology.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(decodedOld.advertisedEndpoints, nil)
    }

    // 17. Strict Media Tiering (Wired Never Downgrades to Wi-Fi) & 6500ms Stale Tolerance
    test("严格介质分级铁律：有线绝不因 Wi-Fi RTT 更低而降级 + 6500ms 陈旧宽限与断线秒退回无线") {
        var selector = PeerEndpointSelector()
        // Wi-Fi RTT 仅 400us，有线直连 fe80:: RTT 高达 2500us
        selector.recordBeacon(ip: "192.168.3.64", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: false, nowMs: 1000)
        selector.recordRttSample(ip: "192.168.3.64", rttUs: 400.0, nowMs: 1000)
        try peerExpectEqual(selector.selectEndpoint(nowMs: 1000).endpoint?.ip, "192.168.3.64")

        // 有线直连 fe80:: 出现并连续 2 次探活健康 -> 即使 RTT 更高也必须升轨到有线！
        selector.recordBeacon(ip: "fe80::cd7:3884:9aec:e673%en8", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: true, isWiredHint: true, nowMs: 1500)
        selector.recordRttSample(ip: "fe80::cd7:3884:9aec:e673%en8", rttUs: 2500.0, nowMs: 1500)
        try peerExpectEqual(selector.selectEndpoint(nowMs: 1500).endpoint?.ip, "192.168.3.64", "1 probe not enough to preempt")
        selector.recordRttSample(ip: "fe80::cd7:3884:9aec:e673%en8", rttUs: 2500.0, nowMs: 2000)
        let upgraded = selector.selectEndpoint(nowMs: 2000)
        try peerExpectEqual(upgraded.switched, true)
        try peerExpectEqual(upgraded.endpoint?.ip, "fe80::cd7:3884:9aec:e673%en8", "wired tier must strictly beat faster Wi-Fi")

        // Wi-Fi 连续多次 100us 超低 RTT 探活 -> 绝对不可把健康有线踢回 Wi-Fi！
        for i in 1...5 {
            let ts = Int64(2000 + i * 500)
            selector.recordRttSample(ip: "192.168.3.64", rttUs: 100.0, nowMs: ts)
            let res = selector.selectEndpoint(nowMs: ts)
            try peerExpectEqual(res.switched, false, "healthy wired must never downgrade to wifi")
            try peerExpectEqual(res.endpoint?.ip, "fe80::cd7:3884:9aec:e673%en8")
        }

        // 5000ms（< 6500ms）单次丢包宽限：仍保持在有线
        let withinGrace = selector.selectEndpoint(nowMs: 7000)
        try peerExpectEqual(withinGrace.endpoint?.ip, "fe80::cd7:3884:9aec:e673%en8", "5000ms gap must stay healthy under 6500ms timeout")

        // 真正标记有线失败（支持按裸 IP 匹配带 %scope 的端点）-> 立即回退到健康 Wi-Fi
        selector.markFailed(ip: "fe80::cd7:3884:9aec:e673")
        let fallback = selector.selectEndpoint(nowMs: 7100)
        try peerExpectEqual(fallback.switched, true)
        try peerExpectEqual(fallback.endpoint?.ip, "192.168.3.64")
    }

    // 18. IPv6 Link-Local Diagnostics Display & No Wi-Fi AWDL Warning on Wired
    test("IPv6 链路本地诊断：紧凑单行展示与有线状态下彻底静默 Wi-Fi 44 信道 AWDL 告警") {
        try peerExpect(PeerLinkDiagnosticsEvaluator.isLinkLocalAddress("fe80::cd7:3884:9aec:e673%en8"))
        try peerExpect(PeerLinkDiagnosticsEvaluator.isLinkLocalAddress("169.254.1.2"))
        try peerExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(
                localInterfaceName: "en8",
                wifiInterfaceName: nil,
                remoteIP: "fe80::cd7:3884:9aec:e673",
                localInterfaceTransportHint: nil
            ),
            .wired
        )

        let wifiCh44Conflict = PeerWifiSnapshot(
            interfaceName: "en0",
            powerOn: true,
            channelNumber: 44,
            channelBand: .band5GHz,
            channelWidthMHz: 80,
            countryCode: "CN",
            rssiDbm: -55,
            txRateMbps: 866,
            awdlUpAndRunning: true
        )
        let wiredAdvisory = PeerLinkDiagnosticsEvaluator.evaluate(
            transport: .wired,
            wifi: wifiCh44Conflict,
            rtt: PeerRttTracker(),
            fallbackRegionCode: "CN"
        )
        try peerExpectEqual(wiredAdvisory, .none, "wired transport must not trigger Wi-Fi AWDL warning")

        let reportV6 = PeerLinkDiagnosticReport(
            transport: .wired,
            activeInterfaceName: "en8",
            localIP: "fe80::187f:1234:5678:abcd",
            remoteIP: "fe80::cd7:3884:9aec:e673%en8",
            isLinkLocal: true,
            peerTransport: .wired,
            peerLinkLocal: true,
            wifi: wifiCh44Conflict,
            rttSummary: "median=1ms max=2ms spikes=0/8",
            advisory: wiredAdvisory
        )
        try peerExpectEqual(reportV6.displayTransportLabel, "有线直连")
        try peerExpectEqual(reportV6.displayTransportSymbol, "cable.connector")
        try peerExpectEqual(
            reportV6.connectionMetadataLine,
            "有线直连 · 对端 fe80::...e673 · 本机 fe80::...abcd"
        )
    }

    // 19. Dual-Stack AF_INET6 (IPV6_V6ONLY=0) Listener Accepting Both IPv4 (127.0.0.1) & IPv6 (::1)
    test("双栈 TCP 监听 (AF_INET6 IPV6_V6ONLY=0)：同时接受 IPv4 与 IPv6 连接并剥离 ::ffff: 前缀") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-dualstack-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let storeSrv = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("srv.json"))
        let storeCli = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("cli.json"))

        // bindAddress == nil -> 双栈 AF_INET6 (IPV6_V6ONLY=0)
        let srv = PeerConnectionEngine(
            identityStore: storeSrv,
            localHostNameProvider: { "DualStack-Srv" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: nil,
            trustHoldTimeoutSeconds: 5.0
        )
        let cli = PeerConnectionEngine(
            identityStore: storeCli,
            localHostNameProvider: { "DualStack-Cli" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: nil,
            trustHoldTimeoutSeconds: 5.0
        )
        try srv.startListeners()
        try cli.startListeners()
        defer {
            srv.stop()
            cli.stop()
        }

        srv.onPendingTrustRequestChanged = { req in
            if req != nil { srv.approvePendingTrustRequest() }
        }

        // 19a. 通过 IPv4 127.0.0.1 接入双栈监听器，验证服务端看到的 remoteIP & localIP 均已剥离 ::ffff:
        let v4Sem = DispatchSemaphore(value: 0)
        var v4Err: Error?
        cli.connect(
            ip: "127.0.0.1",
            ctrlPort: srv.boundCtrlPort,
            bulkPort: srv.boundBulkPort,
            expectedHostId: storeSrv.hostId
        ) { res in
            if case .failure(let e) = res { v4Err = e }
            v4Sem.signal()
        }
        try peerExpect(v4Sem.wait(timeout: .now() + 3.0) == .success, "IPv4 connect to dual-stack listener should finish")
        try peerExpect(v4Err == nil, "IPv4 connect failed: \(String(describing: v4Err))")
        try peerExpectEqual(srv.activeControlRemoteIP, "127.0.0.1", "server must strip ::ffff: prefix")
        try peerExpectEqual(srv.activeControlLocalIP, "127.0.0.1", "server localEndpointInfo must strip ::ffff:")

        // 19b. 静默升轨测试：已有连接上通过 IPv6 ::1 平滑替换（suppressConnectingStatus = true，不断信任状态）
        let v6Sem = DispatchSemaphore(value: 0)
        var v6Err: Error?
        cli.connect(
            ip: "::1",
            ctrlPort: srv.boundCtrlPort,
            bulkPort: srv.boundBulkPort,
            expectedHostId: storeSrv.hostId,
            suppressConnectingStatus: true
        ) { res in
            if case .failure(let e) = res { v6Err = e }
            v6Sem.signal()
        }
        try peerExpect(v6Sem.wait(timeout: .now() + 3.0) == .success, "IPv6 ::1 connect to dual-stack listener should finish")
        try peerExpect(v6Err == nil, "IPv6 ::1 connect failed: \(String(describing: v6Err))")
        try peerExpectEqual(cli.activeControlRemoteIP, "::1")
        let srvSwapDeadline = Date().addingTimeInterval(2.0)
        while srv.activeControlRemoteIP != "::1" && Date() < srvSwapDeadline {
            Thread.sleep(forTimeInterval: 0.01)
        }
        try peerExpectEqual(srv.activeControlRemoteIP, "::1", "server should see native IPv6 ::1")
        try peerExpectEqual(srv.activeControlLocalIP, "::1", "server localEndpointInfo should resolve ::1")
    }

    // 20. 0x14 CalibrationStateSync JSON & 0x15 CalibrationCursorSync 16B Big-Endian Exact Vector
    test("校准协议 0x14 JSON 与 0x15 16B 大端二进制精确字节向量跨端对齐") {
        try peerExpectEqual(PeerMessageType.calibrationStateSync.rawValue, 0x14)
        try peerExpectEqual(PeerMessageType.calibrationCursorSync.rawValue, 0x15)

        // 0x14 JSON round-trip (含 > INT32_MAX 的 calibrationId 与全部 4 类 reason)
        for reason in ["user_start", "user_commit", "user_cancel", "abort_safety"] {
            let state = CalibrationStateSyncPayload(
                v: 2,
                calibrationId: 0x8000_0042,
                active: reason == "user_start",
                initiatorHostId: "mac-host-01",
                activeDriverHostId: "win-host-02",
                tsMs: 1_770_000_123_456,
                reason: reason
            )
            let encoded = try JSONEncoder().encode(state)
            let decoded = try JSONDecoder().decode(CalibrationStateSyncPayload.self, from: encoded)
            try peerExpectEqual(decoded, state)
        }

        // 解析 Windows 端生成的精确 JSON 字符串
        let winJson = #"{"active":true,"activeDriverHostId":"win-1","calibrationId":305419896,"initiatorHostId":"mac-1","reason":"user_start","tsMs":1770000123456,"v":2}"#
        let parsedFromWin = try JSONDecoder().decode(CalibrationStateSyncPayload.self, from: Data(winJson.utf8))
        try peerExpectEqual(parsedFromWin.v, 2)
        try peerExpectEqual(parsedFromWin.calibrationId, 0x1234_5678)
        try peerExpectEqual(parsedFromWin.active, true)
        try peerExpectEqual(parsedFromWin.initiatorHostId, "mac-1")
        try peerExpectEqual(parsedFromWin.activeDriverHostId, "win-1")
        try peerExpectEqual(parsedFromWin.reason, "user_start")

        // 0x15 16B BE 精确测试向量 #1:
        // calId=0x12345678, visible=true, dragging=true (flags=0x03), x=612.5f (0x44192000), y=-42.25f (0xC2290000)
        let cursor1 = CalibrationCursorSyncPayload(
            calibrationId: 0x1234_5678,
            visible: true,
            dragging: true,
            cursorXMm: 612.5,
            cursorYMm: -42.25
        )
        let raw1 = cursor1.encode()
        try peerExpectEqual(raw1.count, 16)
        try peerExpectEqual(raw1.peerHexLowercased, "123456780300000044192000c2290000")
        let dec1 = try CalibrationCursorSyncPayload.decode(raw1)
        try peerExpectEqual(dec1, cursor1)

        // 0x15 16B BE 精确测试向量 #2:
        // calId=0xDEADBEEF, visible=false, dragging=true (flags=0x02), x=0.0f (0x00000000), y=1024.75f (0x44801800)
        let cursor2 = CalibrationCursorSyncPayload(
            calibrationId: 0xDEAD_BEEF,
            visible: false,
            dragging: true,
            cursorXMm: 0.0,
            cursorYMm: 1024.75
        )
        let raw2 = cursor2.encode()
        try peerExpectEqual(raw2.peerHexLowercased, "deadbeef020000000000000044801800")
        let dec2 = try CalibrationCursorSyncPayload.decode(raw2)
        try peerExpectEqual(dec2, cursor2)

        // 非法长度与 NaN 拒绝
        for badLen in [0, 15, 17] {
            let bad = Data(repeating: 0, count: badLen)
            try peerExpect((try? CalibrationCursorSyncPayload.decode(bad)) == nil, "len \(badLen) must fail")
        }
        let nanPayload = Data([
            0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
            0x7F, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        ])
        try peerExpect((try? CalibrationCursorSyncPayload.decode(nanPayload)) == nil, "NaN float must fail")
    }

    // 21. 4-Screen Full-Seam Resolution + Red/Blue Complement Slicing (Mac Builtin+Ext <-> Win Portrait+Landscape)
    test("4 屏全接缝解析与红/蓝光晕补集切片：同机+跨机全覆盖、无重叠、无死区、无越界") {
        let macBuiltinDesc = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "MacBook Pro", pnpId: "", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 1728, boundsH: 1117,
            pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 344.7, orientedHeightMm: 223.4,
            isActive: true, isBuiltin: true, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let macExtDesc = PeerDisplayDescriptor(
            displayKey: "mac-ext", name: "Mac 27U", pnpId: "XMI27B3", serialNumber: 101,
            boundsX: 1728, boundsY: -563, boundsW: 2560, boundsH: 1440,
            pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29
        )
        let winPortDesc = PeerDisplayDescriptor(
            displayKey: "win-portrait", name: "Win Portrait", pnpId: "DEL2701", serialNumber: 201,
            boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 336.0, orientedHeightMm: 597.0,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
        )
        let winLandDesc = PeerDisplayDescriptor(
            displayKey: "win-land", name: "Win Landscape", pnpId: "DEL2702", serialNumber: 202,
            boundsX: 2160, boundsY: 480, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.75, rotationDegrees: 0,
            orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
        )

        let macTopo = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 2, displays: [macBuiltinDesc, macExtDesc]
        )
        let winTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Moker-PC", os: "windows",
            activeDisplayCount: 2, displays: [winPortDesc, winLandDesc]
        )

        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 5000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    name: "MacBook Pro", isBuiltin: true, isPrimary: true,
                    widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
                    xMm: 0.0, yMm: 112.6
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
                    pnpId: "XMI27B3", serialNumber: 101, name: "Mac 27U", isPrimary: false,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 344.7, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-portrait",
                    pnpId: "DEL2701", serialNumber: 201, name: "Win Portrait", isPrimary: true, rotationDegrees: 90,
                    widthMm: 336.0, heightMm: 597.0, logicalW: 2160, logicalH: 3840,
                    xMm: 941.7, yMm: -130.5
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Moker-PC", displayKey: "win-land",
                    pnpId: "DEL2702", serialNumber: 202, name: "Win Landscape", isPrimary: false,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160,
                    xMm: 1277.7, yMm: 0.0
                ),
            ]
        )

        let resolved = PeerLayoutEngine.resolveAllWorkspaceSeams(
            layout: layout,
            localTopology: macTopo,
            peerTopology: winTopo
        )

        try peerExpectEqual(resolved.seams.count, 3)
        try peerExpectEqual(resolved.borders.count, 4)

        let intraMac = resolved.seams.first { $0.seamId == "mac-1#mac-builtin:right->mac-1#mac-ext:left" }
        let crossMid = resolved.seams.first { $0.seamId == "mac-1#mac-ext:right->win-1#win-portrait:left" }
        let intraWin = resolved.seams.first { $0.seamId == "win-1#win-portrait:right->win-1#win-land:left" }
        try peerExpect(intraMac != nil && intraMac?.kind == .intraHost && intraMac?.axis == .vertical, "intraMac seam")
        try peerExpect(crossMid != nil && crossMid?.kind == .crossHost && crossMid?.axis == .vertical, "crossMid seam")
        try peerExpect(intraWin != nil && intraWin?.kind == .intraHost && intraWin?.axis == .vertical, "intraWin seam")
        try peerExpectClose(intraMac!.overlapLengthMm, 223.4, tolerance: 0.01)
        try peerExpectClose(crossMid!.overlapLengthMm, 336.0, tolerance: 0.01)
        try peerExpectClose(intraWin!.overlapLengthMm, 336.0, tolerance: 0.01)

        // 校验全部 4 块屏的 16 条边：严格 [0, span] 全覆盖、相邻无死区、无重叠、无越界
        let expectedSpans: [(String, String, Double, Double)] = [
            ("mac-1", "mac-builtin", 1728.0, 1117.0),
            ("mac-1", "mac-ext", 2560.0, 1440.0),
            ("win-1", "win-portrait", 2160.0, 3840.0),
            ("win-1", "win-land", 3840.0, 2160.0),
        ]
        for (hostId, key, w, h) in expectedSpans {
            guard let border = resolved.border(hostId: hostId, displayKey: key) else {
                throw PeerTestError(description: "missing border for \(hostId)#\(key)")
            }
            for (edge, span) in [(PeerScreenEdge.left, h), (.right, h), (.top, w), (.bottom, w)] {
                let segs = border.segments(for: edge)
                try peerExpect(!segs.isEmpty, "edge must have at least 1 segment")
                try peerExpectClose(segs.first!.startLogical, 0.0, tolerance: 1e-6)
                try peerExpectClose(segs.last!.endLogical, span, tolerance: 1e-6)
                var totalLen = 0.0
                for idx in segs.indices {
                    let seg = segs[idx]
                    try peerExpect(seg.endLogical > seg.startLogical, "segment must have positive length")
                    try peerExpect(seg.startLogical >= 0.0 && seg.endLogical <= span + 1e-6, "segment within bounds")
                    try peerExpectEqual(seg.isBlueSeam, seg.seamId != nil)
                    if idx > 0 {
                        try peerExpectClose(seg.startLogical, segs[idx - 1].endLogical, tolerance: 1e-9, "zero gap/overlap")
                    }
                    totalLen += (seg.endLogical - seg.startLogical)
                }
                try peerExpectClose(totalLen, span, tolerance: 1e-6)
            }
        }

        // mac-ext 左边：上半段红 [0, 482.57]，下半段蓝 [482.57, 1440]
        let macExtLeft = resolved.border(hostId: "mac-1", displayKey: "mac-ext")!.left
        try peerExpectEqual(macExtLeft.count, 2)
        try peerExpectEqual(macExtLeft[0].isBlueSeam, false)
        try peerExpectEqual(macExtLeft[1].isBlueSeam, true)
        try peerExpectClose(macExtLeft[0].endLogical, (112.6 / 336.0) * 1440.0, tolerance: 0.05)

        // win-portrait 左边与右边：上红 + 中蓝 + 下红（3 段）
        let winPortLeft = resolved.border(hostId: "win-1", displayKey: "win-portrait")!.left
        try peerExpectEqual(winPortLeft.count, 3)
        try peerExpectEqual(winPortLeft.map(\.isBlueSeam), [false, true, false])
        try peerExpectClose(winPortLeft[1].startLogical, (130.5 / 597.0) * 3840.0, tolerance: 0.05)
        try peerExpectClose(winPortLeft[1].endLogical, (466.5 / 597.0) * 3840.0, tolerance: 0.05)

        let winPortRight = resolved.border(hostId: "win-1", displayKey: "win-portrait")!.right
        try peerExpectEqual(winPortRight.count, 3)
        try peerExpectEqual(winPortRight.map(\.isBlueSeam), [false, true, false])

        // mac-builtin 左/上/下边为全红单段
        let macBuiltinBorder = resolved.border(hostId: "mac-1", displayKey: "mac-builtin")!
        try peerExpectEqual(macBuiltinBorder.left.count, 1)
        try peerExpectEqual(macBuiltinBorder.left[0].isBlueSeam, false)
        try peerExpectEqual(macBuiltinBorder.right.count, 1)
        try peerExpectEqual(macBuiltinBorder.right[0].isBlueSeam, true)
    }

    // 22. applySeamTangentDelta Tangent Shift + Overlap Push-Out
    test("applySeamTangentDelta 沿接缝切向平移目标屏、尊重锚点侧并自动推离重叠屏") {
        let baseLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 6000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-main",
                    name: "Mac Main", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-side",
                    name: "Win Side", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 500.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-below",
                    name: "Win Below", isPrimary: false,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 1920, logicalH: 1080,
                    xMm: 500.0, yMm: 300.0
                ),
            ]
        )

        let seamId = "mac-1#mac-main:right->win-1#win-side:left"
        // 向下平移 +50mm（锚点为 mac-1 -> mac-main 固定，win-side 移至 y=50，win-below 被推离至 y=350 防重叠）
        let shifted = PeerLayoutEngine.applySeamTangentDelta(
            layout: baseLayout,
            seamId: seamId,
            deltaMm: 50.0,
            anchorHostId: "mac-1"
        )
        let sMac = shifted.displays.first { $0.displayKey == "mac-main" }!
        let sWinSide = shifted.displays.first { $0.displayKey == "win-side" }!
        let sWinBelow = shifted.displays.first { $0.displayKey == "win-below" }!
        try peerExpectClose(sMac.xMm, 0.0, tolerance: 0.05)
        try peerExpectClose(sMac.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(sWinSide.xMm, 500.0, tolerance: 0.05, "vertical seam must not alter xMm")
        try peerExpectClose(sWinSide.yMm, 50.0, tolerance: 0.05)
        try peerExpectClose(sWinBelow.yMm, 350.0, tolerance: 0.05, "overlapping 3rd display must be pushed outward")

        // 验证任意两块屏重叠均 <= 1.0mm
        for i in 0..<(shifted.displays.count - 1) {
            for j in (i + 1)..<shifted.displays.count {
                let a = shifted.displays[i]
                let b = shifted.displays[j]
                let ox = min(a.maxXMm, b.maxXMm) - max(a.xMm, b.xMm)
                let oy = min(a.maxYMm, b.maxYMm) - max(a.yMm, b.yMm)
                try peerExpect(!(ox > 1.0 && oy > 1.0), "no pair may overlap > 1mm")
            }
        }

        // 横缝切向平移（仅改 xMm，不改 yMm）+ 超限夹紧（保持 >= 20mm 重叠）
        let hLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 7000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "top",
                    name: "Top", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "bottom",
                    name: "Bottom", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 0.0, yMm: 300.0
                ),
            ]
        )
        let hSeamId = "mac-1#top:bottom->win-1#bottom:top"
        let hShifted = PeerLayoutEngine.applySeamTangentDelta(
            layout: hLayout,
            seamId: hSeamId,
            deltaMm: 75.5,
            anchorHostId: "mac-1"
        )
        let hBottom = hShifted.displays.first { $0.displayKey == "bottom" }!
        try peerExpectClose(hBottom.xMm, 75.5, tolerance: 0.05)
        try peerExpectClose(hBottom.yMm, 300.0, tolerance: 0.05)

        let hClamped = PeerLayoutEngine.applySeamTangentDelta(
            layout: hLayout,
            seamId: hSeamId,
            deltaMm: 9999.0,
            anchorHostId: "mac-1"
        )
        let hClampedBottom = hClamped.displays.first { $0.displayKey == "bottom" }!
        try peerExpectClose(hClampedBottom.xMm, 480.0, tolerance: 0.05, "must keep >= 20mm overlap")
    }

    // 23. Mixed-DPI Physical mm <-> Logical Coordinate Bidirectional Projection (< 1.0 error + mapAnchorToPeer isomorphism)
    test("混合 DPI（macOS 2.0x pt <-> Win 150%/175% px）毫米↔逻辑双向投影误差 < 1.0 且与 mapAnchorToPeer 同构") {
        let macDesc = PeerDisplayDescriptor(
            displayKey: "mac-retina", name: "Mac 27U", pnpId: "XMI27B3", serialNumber: 1,
            boundsX: -2560, boundsY: -360, boundsW: 2560, boundsH: 1440,
            pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29
        )
        let macPlace = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-retina",
            name: "Mac 27U", widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: 0.0, yMm: 0.0
        )

        let win150Desc = PeerDisplayDescriptor(
            displayKey: "win-150", name: "Win 150%", pnpId: "DEL1500", serialNumber: 2,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
        )
        let win150Place = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-150",
            name: "Win 150%", widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: 597.0, yMm: -42.0
        )

        let win175Desc = PeerDisplayDescriptor(
            displayKey: "win-175", name: "Win 175%", pnpId: "DEL1750", serialNumber: 3,
            boundsX: 2560, boundsY: 120, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.75, rotationDegrees: 0,
            orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
        )
        let win175Place = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-175",
            name: "Win 175%", widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160,
            xMm: 1194.0, yMm: 30.0
        )

        // 1. 各自屏幕往返投影误差 < 1.0（含 float32 0x15 线缆量化后仍 < 1.0）
        let cases: [(PeerDisplayDescriptor, UnifiedDisplayPlacement, CGPoint)] = [
            (macDesc, macPlace, CGPoint(x: -1280.0, y: 360.0)),
            (win150Desc, win150Place, CGPoint(x: 1920.0, y: 987.0)),
            (win175Desc, win175Place, CGPoint(x: 4123.0, y: 1650.0)),
        ]
        for (desc, place, pt) in cases {
            let mm = PeerLayoutEngine.logicalPointToPhysicalMm(display: desc, placement: place, point: pt)
            let back = PeerLayoutEngine.physicalMmToLogicalPoint(display: desc, placement: place, pointMm: mm)
            try peerExpectClose(Double(back.x), Double(pt.x), tolerance: 1.0)
            try peerExpectClose(Double(back.y), Double(pt.y), tolerance: 1.0)

            // 模拟经过 0x15 float32 线缆编码后再投影回来
            let wire = CalibrationCursorSyncPayload(
                calibrationId: 7, visible: true, dragging: false,
                cursorXMm: Float(mm.x), cursorYMm: Float(mm.y)
            )
            let decoded = try CalibrationCursorSyncPayload.decode(wire.encode())
            let backAfterWire = PeerLayoutEngine.physicalMmToLogicalPoint(
                display: desc,
                placement: place,
                pointMm: CGPoint(x: Double(decoded.cursorXMm), y: Double(decoded.cursorYMm))
            )
            try peerExpectClose(Double(backAfterWire.x), Double(pt.x), tolerance: 1.0)
            try peerExpectClose(Double(backAfterWire.y), Double(pt.y), tolerance: 1.0)
        }

        // 2. 与 mapAnchorToPeer 严格零误差同构验证（mac-retina 右边 -> win-150 左边, offsetMm = -42.0）
        for macY in [-360.0, 0.0, 360.0, 720.0, 1079.0] {
            let edgePt = CGPoint(x: macDesc.boundsX + macDesc.boundsW - 1.0, y: macY)
            let expected = PeerLayoutEngine.mapAnchorToPeer(
                cursorPoint: edgePt,
                anchor: macDesc,
                peer: win150Desc,
                edgeOnAnchor: .right,
                offsetMm: win150Place.yMm - macPlace.yMm
            )
            let mm = PeerLayoutEngine.logicalPointToPhysicalMm(display: macDesc, placement: macPlace, point: edgePt)
            let projectedOnWin = PeerLayoutEngine.physicalMmToLogicalPoint(display: win150Desc, placement: win150Place, pointMm: mm)
            try peerExpectClose(Double(projectedOnWin.y), Double(expected.y), tolerance: 1e-6)
        }
    }

    // 24. Single-Host Multi-Display Calibration (L-Shape intraHost seams + OS origin projection)
    test("单机 L 型三屏实屏校准：同时解析纵横蓝缝、切向拖动仅平移副屏并正确投影 macOS 原点") {
        let localTopo = PeerHostTopology(
            hostId: "mac-solo",
            hostName: "MacBook Pro",
            os: "macos",
            activeDisplayCount: 3,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "primary", name: "Main 27U", pnpId: "XMI27B3", serialNumber: 10,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 597.0, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29
                ),
                PeerDisplayDescriptor(
                    displayKey: "right-ext", name: "Side 24", pnpId: "DEL2400", serialNumber: 11,
                    boundsX: 2560, boundsY: 0, boundsW: 1920, boundsH: 1080,
                    pixelWidth: 1920, pixelHeight: 1080, scaleFactor: 1.0, rotationDegrees: 0,
                    orientedWidthMm: 527.0, orientedHeightMm: 296.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
                PeerDisplayDescriptor(
                    displayKey: "bottom-builtin", name: "Built-in", pnpId: "APP0001", serialNumber: 12,
                    boundsX: 400, boundsY: 1440, boundsW: 1728, boundsH: 1117,
                    pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 344.7, orientedHeightMm: 223.4,
                    isActive: true, isBuiltin: true, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )

        let placements = PeerLayoutEngine.convertHostTopologyToMmPlacements(topology: localTopo, anchorOriginMm: .zero)
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 8000,
            updatedByHostId: "mac-solo",
            applyToSystem: false,
            displays: placements
        )

        let resolution = PeerLayoutEngine.resolveAllWorkspaceSeams(
            layout: layout,
            localTopology: localTopo,
            peerTopology: nil
        )
        try peerExpectEqual(resolution.seams.count, 2, "L-shape should produce 1 vertical + 1 horizontal intraHost seam")
        try peerExpect(resolution.seams.contains { $0.kind == .intraHost && $0.axis == .vertical }, "vertical intraHost seam")
        try peerExpect(resolution.seams.contains { $0.kind == .intraHost && $0.axis == .horizontal }, "horizontal intraHost seam")

        // 沿竖缝向下拖动副屏 +42mm：主屏保持 yMm=0，副屏相对初值（跨 PPI 重叠中点 -22.0mm）净移 +42.0mm 至 +20.0mm
        let sideBefore = layout.displays.first { $0.displayKey == "right-ext" }!
        let verticalSeam = resolution.seams.first { $0.axis == .vertical }!
        let shifted = PeerLayoutEngine.applySeamTangentDelta(
            layout: layout,
            seamId: verticalSeam.seamId,
            deltaMm: 42.0,
            anchorHostId: "mac-solo"
        )
        let primaryAfter = shifted.displays.first { $0.displayKey == "primary" }!
        let sideAfter = shifted.displays.first { $0.displayKey == "right-ext" }!
        try peerExpectClose(primaryAfter.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(sideAfter.yMm - sideBefore.yMm, 42.0, tolerance: 0.05)
        try peerExpectClose(sideAfter.yMm, 20.0, tolerance: 0.05)

        // 投影到 macOS OS 原点：主屏 (0,0)，副屏 Y 应偏移约 (42/336)*1440 = +180pt
        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: shifted,
            hostId: "mac-solo",
            localDisplaySizes: [
                "primary": CGSize(width: 2560, height: 1440),
                "right-ext": CGSize(width: 1920, height: 1080),
                "bottom-builtin": CGSize(width: 1728, height: 1117),
            ],
            primaryDisplayKey: "primary"
        )
        let projPrimary = projected.first { $0.displayKey == "primary" }!
        let projSide = projected.first { $0.displayKey == "right-ext" }!
        try peerExpectEqual(projPrimary.osX, 0)
        try peerExpectEqual(projPrimary.osY, 0)
        try peerExpectEqual(projSide.osX, 2560)
        try peerExpect(abs(projSide.osY - 180) <= 2, "secondary display OS Y should shift by ~180pt, got \(projSide.osY)")
    }

    // 25. Cross-Host Seam Drag Leaves Intra-Host OS Origins Untouched (0ms flicker-free 0x11)
    test("跨机蓝边拖动不改变本机同机多屏 OS 投影原点，确保 0x11(applyToSystem=false) 零闪烁") {
        let baseLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 9000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-left",
                    name: "Mac Left", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-right",
                    name: "Mac Right", isPrimary: false,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 1920, logicalH: 1080,
                    xMm: 500.0, yMm: 20.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-main",
                    name: "Win Main", isPrimary: true,
                    widthMm: 500.0, heightMm: 300.0, logicalW: 2560, logicalH: 1440,
                    xMm: 1000.0, yMm: 20.0
                ),
            ]
        )

        let sizes: [String: CGSize] = [
            "mac-left": CGSize(width: 2560, height: 1440),
            "mac-right": CGSize(width: 1920, height: 1080),
        ]
        let beforeProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: baseLayout,
            hostId: "mac-1",
            localDisplaySizes: sizes,
            primaryDisplayKey: "mac-left"
        )

        let crossSeamId = "mac-1#mac-right:right->win-1#win-main:left"
        let afterCrossShift = PeerLayoutEngine.applySeamTangentDelta(
            layout: baseLayout,
            seamId: crossSeamId,
            deltaMm: -65.0,
            anchorHostId: "mac-1"
        )
        let afterProj = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: afterCrossShift,
            hostId: "mac-1",
            localDisplaySizes: sizes,
            primaryDisplayKey: "mac-left"
        )
        try peerExpectEqual(afterProj, beforeProj, "cross-host drag must keep local OS origins identical")
        let winAfter = afterCrossShift.displays.first { $0.displayKey == "win-main" }!
        try peerExpectClose(winAfter.yMm, -45.0, tolerance: 0.05)
    }

    // 26. Cross-PPI OS Origin Projection Midpoint Alignment & Reverse Round-Trip (Bug 1B Core Fix)
    test("跨 PPI 原点投影中点对齐与逆向反推（实机 MacBook 14\" + 27\" 外接屏 osY == -516）") {
        let id1 = UnifiedDisplayPlacement(
            hostId: "mac-real", hostOs: "macos", hostName: "MacBook Pro", displayKey: "id=1",
            name: "Built-in", isBuiltin: true, isPrimary: true,
            widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982,
            xMm: 0.0, yMm: -54.9
        )
        let id3 = UnifiedDisplayPlacement(
            hostId: "mac-real", hostOs: "macos", hostName: "MacBook Pro", displayKey: "id=3",
            name: "27\" External", isBuiltin: false, isPrimary: false,
            widthMm: 599.3, heightMm: 340.2, logicalW: 2560, logicalH: 1440,
            xMm: -599.3, yMm: -195.1
        )
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 10000,
            updatedByHostId: "mac-real",
            displays: [id1, id3]
        )

        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: layout,
            hostId: "mac-real",
            localDisplaySizes: [
                "id=1": CGSize(width: 1512, height: 982),
                "id=3": CGSize(width: 2560, height: 1440),
            ],
            primaryDisplayKey: "id=1"
        )
        let proj1 = projected.first { $0.displayKey == "id=1" }!
        let proj3 = projected.first { $0.displayKey == "id=3" }!
        try peerExpectEqual(proj1.osX, 0)
        try peerExpectEqual(proj1.osY, 0)
        try peerExpectEqual(proj3.osX, -2560)
        try peerExpectEqual(proj3.osY, -516, "cross-PPI overlap midpoint projection must yield exact osY == -516")

        // 验证重叠中心点 yMm = +42.9 在两侧的 OS Y 误差 <= 1pt
        let yRefMm = 42.9
        let osYOn1 = Double(proj1.osY) + ((yRefMm - id1.yMm) / id1.heightMm) * Double(proj1.osH)
        let osYOn3 = Double(proj3.osY) + ((yRefMm - id3.yMm) / id3.heightMm) * Double(proj3.osH)
        try peerExpect(abs(osYOn1 - osYOn3) <= 1.0, "overlap midpoint OS Y must match within 1pt, got \(osYOn1) vs \(osYOn3)")

        // 逆向反推 convertHostTopologyToMmPlacements 误差 < 2mm
        let topo = PeerHostTopology(
            hostId: "mac-real", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "id=1", name: "Built-in", pnpId: "APPA04E", serialNumber: 1,
                    boundsX: Double(proj1.osX), boundsY: Double(proj1.osY), boundsW: 1512, boundsH: 982,
                    pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 301.2, orientedHeightMm: 195.6,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: "id=3", name: "27\" External", pnpId: "XMI27B3", serialNumber: 2,
                    boundsX: Double(proj3.osX), boundsY: Double(proj3.osY), boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 340.2,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29
                ),
            ]
        )
        let reversed = PeerLayoutEngine.convertHostTopologyToMmPlacements(
            topology: topo,
            anchorOriginMm: CGPoint(x: 0.0, y: -54.9)
        )
        let rev3 = reversed.first { $0.displayKey == "id=3" }!
        try peerExpect(abs(rev3.yMm - id3.yMm) < 2.0, "reverse mm projection error must be < 2mm, got \(rev3.yMm) vs \(id3.yMm)")
    }

    // 27. Cross-Host Blue Seam Rigid-Body Shift vs Intra-Host Single-Display Shift
    test("跨机蓝缝拖动同机多屏整机刚体保距平移 vs 同机蓝缝仅移单块副屏") {
        let winPrimary = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "WinPC", displayKey: "win-vert",
            name: "Win 27\" Portrait", isPrimary: true, rotationDegrees: 90,
            widthMm: 336.0, heightMm: 597.0, logicalW: 2160, logicalH: 3840,
            xMm: 0.0, yMm: -256.4
        )
        let macExt = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
            name: "Mac 27\"", isPrimary: false,
            widthMm: 599.3, heightMm: 340.2, logicalW: 2560, logicalH: 1440,
            xMm: -599.3, yMm: -195.1
        )
        let macBuiltin = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
            name: "Mac Builtin", isBuiltin: true, isPrimary: true,
            widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982,
            xMm: -900.5, yMm: -54.9
        )
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 11000,
            updatedByHostId: "win-1",
            displays: [winPrimary, macExt, macBuiltin]
        )

        let origRelX = macBuiltin.xMm - macExt.xMm
        let origRelY = macBuiltin.yMm - macExt.yMm

        // 1) CrossHost 蓝缝拖动（win-1 固定、mac-1 移动 +55mm）：mac-1 名下全部 2 块屏刚体同步平移，相对间距 0 变化
        let res = PeerLayoutEngine.resolveAllWorkspaceSeams(layout: layout, localTopology: nil, peerTopology: nil)
        let crossSeam = res.seams.first { $0.kind == .crossHost }!
        let afterCross = PeerLayoutEngine.applySeamTangentDelta(
            layout: layout,
            seamId: crossSeam.seamId,
            deltaMm: 55.0,
            anchorHostId: "win-1"
        )
        let winAfterCross = afterCross.displays.first { $0.displayKey == "win-vert" }!
        let macExtAfterCross = afterCross.displays.first { $0.displayKey == "mac-ext" }!
        let macBuiltinAfterCross = afterCross.displays.first { $0.displayKey == "mac-builtin" }!
        try peerExpectClose(winAfterCross.yMm, winPrimary.yMm, tolerance: 0.01, "anchor host display must remain fixed")
        try peerExpectClose(macExtAfterCross.yMm, macExt.yMm + 55.0, tolerance: 0.05, "moving seam display shifts by +55mm")
        try peerExpectClose(macBuiltinAfterCross.yMm, macBuiltin.yMm + 55.0, tolerance: 0.05, "sibling display on moving host must translate rigidly by +55mm")
        try peerExpectClose(macBuiltinAfterCross.xMm - macExtAfterCross.xMm, origRelX, tolerance: 0.01, "intra-host X spacing must remain 0 drift")
        try peerExpectClose(macBuiltinAfterCross.yMm - macExtAfterCross.yMm, origRelY, tolerance: 0.01, "intra-host Y spacing must remain 0 drift")

        // 2) IntraHost 蓝缝拖动（mac-builtin 为根锚点固定、mac-ext 移动 +25mm）：下游连通的 win-vert 同步刚体跟随，已校准跨机缝零漂移
        let intraSeam = res.seams.first { $0.kind == .intraHost }!
        let afterIntra = PeerLayoutEngine.applySeamTangentDelta(
            layout: layout,
            seamId: intraSeam.seamId,
            deltaMm: 25.0,
            anchorHostId: "mac-1"
        )
        let macBuiltinAfterIntra = afterIntra.displays.first { $0.displayKey == "mac-builtin" }!
        let macExtAfterIntra = afterIntra.displays.first { $0.displayKey == "mac-ext" }!
        let winAfterIntra = afterIntra.displays.first { $0.displayKey == "win-vert" }!
        try peerExpectClose(macBuiltinAfterIntra.yMm, macBuiltin.yMm, tolerance: 0.01, "intraHost primary stays fixed")
        try peerExpectClose(macExtAfterIntra.yMm, macExt.yMm + 25.0, tolerance: 0.05, "intraHost secondary shifts by +25mm")
        try peerExpectClose(winAfterIntra.yMm, winPrimary.yMm + 25.0, tolerance: 0.05, "downstream connected peer display must translate rigidly with moving subtree")
        try peerExpectClose(winAfterIntra.yMm - macExtAfterIntra.yMm, winPrimary.yMm - macExt.yMm, tolerance: 0.01, "cross-host seam alignment must remain 0 drift")
    }

    // 28. smartMonitorId JSON 编解码兼容与归一化
    test("PeerDisplayDescriptor 与 UnifiedDisplayPlacement smartMonitorId JSON 编解码兼容") {
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        // 1) PeerDisplayDescriptor: 存在（小写带连字符）-> 归一化为大写 8 位 hex
        let descWithId = PeerDisplayDescriptor(
            displayKey: "mac-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 340.2, orientedHeightMm: 599.3,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: " ea46-c887 "
        )
        try peerExpectEqual(descWithId.smartMonitorId, "EA46C887", "init should normalize smartMonitorId")
        let descData = try encoder.encode(descWithId)
        let descJson = String(data: descData, encoding: .utf8) ?? ""
        try peerExpect(descJson.contains("\"smartMonitorId\":\"EA46C887\""), "encoded JSON should contain normalized smartMonitorId")
        let decodedDesc = try decoder.decode(PeerDisplayDescriptor.self, from: descData)
        try peerExpectEqual(decodedDesc.smartMonitorId, "EA46C887", "decoded smartMonitorId should match")

        // 2) PeerDisplayDescriptor: 缺失与空串/非法串 -> 忽略不写，解码为 nil
        let descWithoutId = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "Built-in", pnpId: "APP0000", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 301.2, orientedHeightMm: 195.6,
            isActive: true, isBuiltin: true, isPrimary: true,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0,
            smartMonitorId: "   "
        )
        try peerExpect(descWithoutId.smartMonitorId == nil, "blank smartMonitorId should normalize to nil")
        let withoutData = try encoder.encode(descWithoutId)
        let withoutJson = String(data: withoutData, encoding: .utf8) ?? ""
        try peerExpect(!withoutJson.contains("smartMonitorId"), "nil/empty smartMonitorId must be omitted on encode")

        let legacyDescJson = """
        {"displayKey":"win-1","name":"Legacy Win","pnpId":"XMI27B3","serialNumber":0,"boundsX":0,"boundsY":0,"boundsW":2160,"boundsH":3840,"pixelWidth":2160,"pixelHeight":3840,"scaleFactor":1,"rotationDegrees":90,"orientedWidthMm":340.2,"orientedHeightMm":599.3,"isActive":true,"isSmartMonitor":true,"supportsDdcInput":false,"anchoredVcp60":0}
        """
        let decodedLegacy = try decoder.decode(PeerDisplayDescriptor.self, from: Data(legacyDescJson.utf8))
        try peerExpect(decodedLegacy.smartMonitorId == nil, "missing smartMonitorId in legacy JSON should decode as nil")

        let lowercaseDescJson = """
        {"displayKey":"win-2","name":"Win 27U","pnpId":"XMI27B3","serialNumber":0,"boundsX":0,"boundsY":0,"boundsW":2160,"boundsH":3840,"pixelWidth":2160,"pixelHeight":3840,"scaleFactor":1,"rotationDegrees":90,"orientedWidthMm":340.2,"orientedHeightMm":599.3,"isActive":true,"isSmartMonitor":true,"supportsDdcInput":false,"anchoredVcp60":0,"smartMonitorId":"877e-eaaf"}
        """
        let decodedLower = try decoder.decode(PeerDisplayDescriptor.self, from: Data(lowercaseDescJson.utf8))
        try peerExpectEqual(decodedLower.smartMonitorId, "877EEAAF", "hyphenated lowercase smartMonitorId should normalize on decode")

        // 3) UnifiedDisplayPlacement 编解码与空串剔除
        var placement = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-vert",
            pnpId: "XMI27B3", serialNumber: 0, name: "Redmi G Pro 27U",
            widthMm: 340.2, heightMm: 599.3, logicalW: 1440, logicalH: 2560,
            xMm: -1000, yMm: -100, smartMonitorId: "ea46-c887"
        )
        try peerExpectEqual(placement.smartMonitorId, "EA46C887", "UnifiedDisplayPlacement should normalize smartMonitorId")
        let plData = try encoder.encode(placement)
        let plJson = String(data: plData, encoding: .utf8) ?? ""
        try peerExpect(plJson.contains("\"smartMonitorId\":\"EA46C887\""), "placement JSON should contain smartMonitorId")
        let decodedPl = try decoder.decode(UnifiedDisplayPlacement.self, from: plData)
        try peerExpectEqual(decodedPl.smartMonitorId, "EA46C887", "decoded placement smartMonitorId should match")

        placement.smartMonitorId = ""
        let emptyPlData = try encoder.encode(placement)
        let emptyPlJson = String(data: emptyPlData, encoding: .utf8) ?? ""
        try peerExpect(!emptyPlJson.contains("smartMonitorId"), "empty mutated smartMonitorId must be omitted on encode")
    }

    // 29. 全 Mac 3 屏 + Windows 防无头残留 1 竖屏（双 XMI27B3 serialNumber == 0 去重）
    test("全 Mac 3 屏 + Windows 防无头残留 1 竖屏零幽灵屏且不误删另一台 27U") {
        let macVert = PeerDisplayDescriptor(
            displayKey: "mac-vert", name: "Redmi G Pro 27U (Portrait)", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: -400, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 340.2, orientedHeightMm: 599.3,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "EA46C887"
        )
        let macMain = PeerDisplayDescriptor(
            displayKey: "mac-main", name: "Redmi G Pro 27U (Landscape)", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 599.3, orientedHeightMm: 340.2,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "877EEAAF"
        )
        let macBuiltin = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "Built-in Retina", pnpId: "APP0000", serialNumber: 0,
            boundsX: 2560, boundsY: 458, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 301.2, orientedHeightMm: 195.6,
            isActive: true, isBuiltin: true, isPrimary: false,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let localAll3 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 3, displays: [macVert, macMain, macBuiltin]
        )

        // 场景 A: Windows 正确上报 activeDisplayCount == 0（竖屏 isActive == false）
        let winZeroActive = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 0,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: false, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "EA46C887"
                )
            ]
        )
        let reconciledA = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localAll3,
            peerTopology: winZeroActive,
            updatedByHostId: "mac-host",
            updatedAtMs: 20000
        )
        try peerExpectEqual(reconciledA.displays.count, 3, "Scenario A reconcile must output only 3 Mac displays")
        try peerExpect(reconciledA.displays.allSatisfy { $0.hostId == "mac-host" }, "Scenario A must have zero phantom peer displays")

        let osChangedA = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: reconciledA,
            localTopology: localAll3,
            peerTopology: winZeroActive,
            updatedAtMs: 20001
        )
        try peerExpectEqual(osChangedA.displays.count, 3, "Scenario A updateLocalClusterFromOsChange must output only 3 Mac displays")
        try peerExpect(osChangedA.displays.allSatisfy { $0.hostId == "mac-host" }, "Scenario A OS change must have zero phantom peer displays")

        // 场景 B: Windows 尚未更新拓扑（仍上报 activeDisplayCount == 1, isActive == true, smartMonitorId == "EA46C887"）
        let winStaleActive = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "ea46-c887"
                )
            ]
        )
        let reconciledB = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localAll3,
            peerTopology: winStaleActive,
            updatedByHostId: "mac-host",
            updatedAtMs: 20002
        )
        try peerExpectEqual(reconciledB.displays.count, 3, "Scenario B must deduplicate stale peer smartMonitorId even when peerTopologyKnown == true")
        try peerExpect(reconciledB.displays.allSatisfy { $0.hostId == "mac-host" }, "Scenario B must remove duplicate EA46C887 from peer")
        try peerExpect(reconciledB.displays.contains(where: { $0.smartMonitorId == "877EEAAF" }), "Scenario B must keep Mac 877EEAAF intact")

        // 补充校验：Mac 仅占 877EEAAF + 内置，Win 占 EA46C887 -> 不误删 Win 的 EA46C887
        let local2 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 2, displays: [macMain, macBuiltin]
        )
        let reconciledSplit = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: local2,
            peerTopology: winStaleActive,
            updatedByHostId: "mac-host",
            updatedAtMs: 20003
        )
        try peerExpectEqual(reconciledSplit.displays.count, 3, "Split ownership must keep both Mac displays and Win EA46C887")
        try peerExpect(reconciledSplit.displays.contains(where: { $0.hostId == "win-host" && $0.smartMonitorId == "EA46C887" }), "Win EA46C887 must not be deduplicated against Mac 877EEAAF")
    }

    // 30. rememberedOrigins 暂离屏幕坐标记忆恢复
    test("rememberedOrigins 恢复暂离竖屏 Windows 历史坐标 (-2097.5, 3.2) 而非扔到最右侧") {
        let macMain = PeerDisplayDescriptor(
            displayKey: "mac-main", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 599.3, orientedHeightMm: 340.2,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "877EEAAF"
        )
        let macBuiltin = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "Built-in", pnpId: "APP0000", serialNumber: 0,
            boundsX: 2560, boundsY: 458, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 301.2, orientedHeightMm: 195.6,
            isActive: true, isBuiltin: true, isPrimary: false,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let macVert = PeerDisplayDescriptor(
            displayKey: "mac-vert", name: "Redmi G Pro 27U (Portrait)", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: -400, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 340.2, orientedHeightMm: 599.3,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "EA46C887"
        )
        let winVertActive = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "EA46C887"
                )
            ]
        )
        let winVertInactive = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 0,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: false, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "EA46C887"
                )
            ]
        )

        // 初始布局：Win 竖屏位于最左侧 (-2097.5, 3.2)
        let initialLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 30000,
            updatedByHostId: "mac-host",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "win-host", hostOs: "windows", hostName: "WinPC", displayKey: "win-vert",
                    pnpId: "XMI27B3", serialNumber: 0, name: "Redmi G Pro 27U",
                    isPrimary: true, rotationDegrees: 90,
                    widthMm: 340.2, heightMm: 599.3, logicalW: 2160, logicalH: 3840,
                    xMm: -2097.5, yMm: 3.2, smartMonitorId: "EA46C887"
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-host", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-main",
                    pnpId: "XMI27B3", serialNumber: 0, name: "Redmi G Pro 27U",
                    isPrimary: true, widthMm: 599.3, heightMm: 340.2, logicalW: 2560, logicalH: 1440,
                    xMm: 0.0, yMm: 0.0, smartMonitorId: "877EEAAF"
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-host", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    pnpId: "APP0000", serialNumber: 0, name: "Built-in",
                    isBuiltin: true, widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982,
                    xMm: 599.3, yMm: 144.6
                ),
            ]
        )

        // 通过 PeerIdentityStore 持久化并验证 rememberedDisplayOrigins 自动记忆
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-peer-remember-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }
        let tmpUrl = tmpDir.appendingPathComponent("peer_identity.json", isDirectory: false)
        let store = PeerIdentityStore(storageURL: tmpUrl)
        store.saveUnifiedLayout(initialLayout)
        let remembered = store.rememberedDisplayOrigins
        try peerExpect(remembered["win-host#win-vert"] != nil, "store should remember win-host#win-vert origin")

        // Step 1: 全 Mac 3 屏，Win 竖屏暂离从布局中移除
        let localAll3 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 3, displays: [macVert, macMain, macBuiltin]
        )
        let allMacLayout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: initialLayout,
            localTopology: localAll3,
            peerTopology: winVertInactive,
            updatedByHostId: "mac-host",
            updatedAtMs: 30010,
            rememberedOrigins: remembered
        )
        try peerExpect(!allMacLayout.displays.contains(where: { $0.hostId == "win-host" }), "Win display must be removed during all-Mac 3-screen mode")
        store.saveUnifiedLayout(allMacLayout)

        // Step 2: 竖屏切回 Windows -> 从 rememberedOrigins 精确恢复 (-2097.5, 3.2)
        let localBackTo2 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 2, displays: [macMain, macBuiltin]
        )
        let restoredLayout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: allMacLayout,
            localTopology: localBackTo2,
            peerTopology: winVertActive,
            updatedByHostId: "mac-host",
            updatedAtMs: 30020,
            rememberedOrigins: store.rememberedDisplayOrigins
        )
        let restoredWin = restoredLayout.displays.first { $0.hostId == "win-host" && $0.displayKey == "win-vert" }
        try peerExpect(restoredWin != nil, "Win portrait display must reappear in restored layout")
        try peerExpectClose(restoredWin!.xMm, -2097.5, tolerance: 0.1, "Win portrait X must restore to -2097.5 instead of right side")
        try peerExpectClose(restoredWin!.yMm, 3.2, tolerance: 0.1, "Win portrait Y must restore to 3.2")
    }

    // 31. SoftKvmTopologyGate.allSharedScreensOwnedByLocal & evaluate
    test("SoftKvmTopologyGate 对 0 活跃屏、残留同 smartMonitorId 假活跃屏拦截，对独立屏放行") {
        let macVert = PeerDisplayDescriptor(
            displayKey: "mac-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
            orientedWidthMm: 340.2, orientedHeightMm: 599.3,
            isActive: true, isBuiltin: false, isPrimary: false,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "EA46C887"
        )
        let macMain = PeerDisplayDescriptor(
            displayKey: "mac-main", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
            orientedWidthMm: 599.3, orientedHeightMm: 340.2,
            isActive: true, isBuiltin: false, isPrimary: true,
            isSmartMonitor: true, supportsDdcInput: true, anchoredVcp60: 29,
            smartMonitorId: "877EEAAF"
        )
        let macBuiltin = PeerDisplayDescriptor(
            displayKey: "mac-builtin", name: "Built-in", pnpId: "APP0000", serialNumber: 0,
            boundsX: 2560, boundsY: 458, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0, rotationDegrees: 0,
            orientedWidthMm: 301.2, orientedHeightMm: 195.6,
            isActive: true, isBuiltin: true, isPrimary: false,
            isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )

        // 1) 对端 activeDisplayCount == 0 -> .noPeerActiveDisplay
        let peerZero = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 0,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: false, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "EA46C887"
                )
            ]
        )
        let localAll3 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 3, displays: [macVert, macMain, macBuiltin]
        )
        let gateZero = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "mac-host",
            smartMonitorPortLeases: [],
            localActiveDisplayKeys: Set(localAll3.displays.map(\.displayKey)),
            peerTopology: peerZero,
            localTopology: localAll3
        )
        try peerExpect(gateZero.allSharedOnLocal && gateZero.peerIndependentActiveCount == 0, "0 active peer displays must report allSharedOnLocal=true, count=0")
        let reasonZero = SoftKvmTopologyGate.evaluate(
            isPeerConnected: true,
            peerTopology: peerZero,
            portHostAllSharedDisplaysOnLocal: gateZero.allSharedOnLocal,
            peerIndependentActiveDisplayCount: gateZero.peerIndependentActiveCount
        )
        try peerExpectEqual(reasonZero, .noPeerActiveDisplay, "0 active peer displays must block with .noPeerActiveDisplay")

        // 2) 对端残留同 smartMonitorId (serialNumber == 0) 的假活跃竖屏 -> allSharedOnLocal=true, count=0 -> .noPeerActiveDisplay
        let peerStaleDup = PeerHostTopology(
            hostId: "win-host", hostName: "WinPC", os: "windows",
            activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-vert", name: "Redmi G Pro 27U", pnpId: "XMI27B3", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840,
                    pixelWidth: 2160, pixelHeight: 3840, scaleFactor: 1.5, rotationDegrees: 90,
                    orientedWidthMm: 340.2, orientedHeightMm: 599.3,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "ea46-c887"
                )
            ]
        )
        let gateDup = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "mac-host",
            smartMonitorPortLeases: [],
            localActiveDisplayKeys: Set(localAll3.displays.map(\.displayKey)),
            peerTopology: peerStaleDup,
            localTopology: localAll3
        )
        try peerExpect(gateDup.allSharedOnLocal && gateDup.peerIndependentActiveCount == 0, "stale duplicate smartMonitorId must yield allSharedOnLocal=true, count=0")
        let reasonDup = SoftKvmTopologyGate.evaluate(
            isPeerConnected: true,
            peerTopology: peerStaleDup,
            portHostAllSharedDisplaysOnLocal: gateDup.allSharedOnLocal,
            peerIndependentActiveDisplayCount: gateDup.peerIndependentActiveCount
        )
        try peerExpectEqual(reasonDup, .noPeerActiveDisplay, "stale duplicate smartMonitorId must block with .noPeerActiveDisplay")

        // 3) 组合 1：Mac 占 877EEAAF + 内置，Win 占 EA46C887 -> allSharedOnLocal=false, count=1 -> 放行 (nil)
        let localCombo1 = PeerHostTopology(
            hostId: "mac-host", hostName: "MacBook Pro", os: "macos",
            activeDisplayCount: 2, displays: [macMain, macBuiltin]
        )
        let gateCombo1 = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "mac-host",
            smartMonitorPortLeases: [],
            localActiveDisplayKeys: Set(localCombo1.displays.map(\.displayKey)),
            peerTopology: peerStaleDup,
            localTopology: localCombo1
        )
        try peerExpect(!gateCombo1.allSharedOnLocal && gateCombo1.peerIndependentActiveCount == 1, "Combo 1 must yield allSharedOnLocal=false, count=1")
        let reasonCombo1 = SoftKvmTopologyGate.evaluate(
            isPeerConnected: true,
            peerTopology: peerStaleDup,
            portHostAllSharedDisplaysOnLocal: gateCombo1.allSharedOnLocal,
            peerIndependentActiveDisplayCount: gateCombo1.peerIndependentActiveCount
        )
        try peerExpect(reasonCombo1 == nil, "Combo 1 must allow Soft KVM (nil block reason)")
    }

    test("Bulk 通道断开后按需自愈 (ensureBulkConnected) 与心跳自动恢复") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-bulk-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }
        let storeA = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostA.json"))
        let storeB = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostB.json"))
        let engineA = PeerConnectionEngine(
            identityStore: storeA,
            localHostNameProvider: { "Mac-BulkTest" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1",
            trustHoldTimeoutSeconds: 5.0
        )
        let engineB = PeerConnectionEngine(
            identityStore: storeB,
            localHostNameProvider: { "Win-BulkTest" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1",
            trustHoldTimeoutSeconds: 5.0
        )
        try engineA.startListeners()
        try engineB.startListeners()
        defer {
            engineA.stop()
            engineB.stop()
        }

        engineB.onPendingTrustRequestChanged = { req in
            if req != nil { engineB.approvePendingTrustRequest() }
        }
        let connSem = DispatchSemaphore(value: 0)
        var controlError: Error?
        engineA.connect(
            ip: "127.0.0.1",
            ctrlPort: engineB.boundCtrlPort,
            bulkPort: engineB.boundBulkPort,
            expectedHostId: storeB.hostId
        ) { result in
            if case .failure(let error) = result { controlError = error }
            connSem.signal()
        }
        try peerExpect(connSem.wait(timeout: .now() + 3.0) == .success)
        if let controlError { throw controlError }

        // 等待首次 Bulk 通道挂载完成
        let deadline1 = Date().addingTimeInterval(2.0)
        while (!engineA.isBulkConnected || !engineB.isBulkConnected) && Date() < deadline1 {
            Thread.sleep(forTimeInterval: 0.02)
        }
        try peerExpect(engineA.isBulkConnected && engineB.isBulkConnected, "initial Bulk must connect on both peers")

        // 模拟 Bulk 意外断开（Control 仍保持健康），立即通过 ensureBulkConnected 按需自愈
        engineA.closeBulkSessionOnly(reason: "simulated_bulk_drop")
        let dropWait = Date().addingTimeInterval(1.0)
        while engineA.isBulkConnected && Date() < dropWait {
            Thread.sleep(forTimeInterval: 0.01)
        }
        try peerExpect(engineA.isControlConnected, "Control must remain connected when Bulk drops")
        try peerExpect(!engineA.isBulkConnected, "Bulk should be closed after simulated drop")

        let healSem = DispatchSemaphore(value: 0)
        var healed = false
        engineA.ensureBulkConnected(timeoutMs: 1800) { ok in
            healed = ok
            healSem.signal()
        }
        try peerExpect(healSem.wait(timeout: .now() + 2.5) == .success, "ensureBulkConnected must complete before timeout")
        try peerExpect(healed && engineA.isBulkConnected, "ensureBulkConnected must self-heal Bulk while Control is alive")

        let deadline2 = Date().addingTimeInterval(1.5)
        while !engineB.isBulkConnected && Date() < deadline2 {
            Thread.sleep(forTimeInterval: 0.02)
        }
        try peerExpect(engineB.isBulkConnected, "peer side must accept healed Bulk session")
    }

    // 32. Off-Host Soft Disconnect / Reconnect Layout Guard (Incremental Reconcile Preserves Calibrated Peer Coordinates)
    test("异机自动软断开/恢复保护窗口：增量 reconcileUnifiedLayout 不推偏已校准的对端屏幕坐标") {
        // 用户已实屏校准的双机四屏布局：
        // - mac-shared（双机共享智能屏）在最左 (-599.3, 0.0)
        // - mac-builtin 在中左 (0.0, 0.0)
        // - win-fixed（对端 Windows 屏）夹在中间 (360.0, -50.0)
        // - mac-ext 在最右 (970.0, -50.0)
        // 注意：在 macOS OS 坐标系中 mac-ext 直接紧邻 mac-builtin（boundsX = 1728），
        // 若软断开误走 updateLocalClusterFromOsChange 会按 OS 边界把 mac-ext 拉回 xMm=344.7 并推飞 win-fixed！
        let calibratedLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 5000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-shared",
                    pnpId: "XMI27B3", serialNumber: 3003, name: "共享智能屏", isBuiltin: false, isPrimary: false,
                    widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: -599.3, yMm: 0.0,
                    smartMonitorId: "SM-SHARED-01"
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    name: "Mac 内置屏", isBuiltin: true, isPrimary: true,
                    widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
                    xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "win-1", hostOs: "windows", hostName: "Win-PC", displayKey: "win-fixed",
                    pnpId: "DEL1001", serialNumber: 1001, name: "Win 中屏", isBuiltin: false, isPrimary: true,
                    widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 360.0, yMm: -50.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
                    pnpId: "DEL2002", serialNumber: 2002, name: "Mac 右屏", isBuiltin: false, isPrimary: false,
                    widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 970.0, yMm: -50.0
                ),
            ]
        )

        // 阶段 1：mac-shared 切去 Windows 并触发自动软断开（isActive=false），Mac 仍保留 mac-builtin + mac-ext
        let macAfterSoftDisconnect = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "mac-builtin", name: "Mac 内置屏", pnpId: "", serialNumber: 0,
                    boundsX: 0, boundsY: 0, boundsW: 1728, boundsH: 1117,
                    pixelWidth: 3456, pixelHeight: 2234, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 344.7, orientedHeightMm: 223.4,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: "mac-ext", name: "Mac 右屏", pnpId: "DEL2002", serialNumber: 2002,
                    boundsX: 1728, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 15
                ),
                PeerDisplayDescriptor(
                    displayKey: "mac-shared", name: "共享智能屏", pnpId: "XMI27B3", serialNumber: 3003,
                    boundsX: -2560, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: false, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "SM-SHARED-01"
                ),
            ]
        )
        let winTopo = PeerHostTopology(
            hostId: "win-1", hostName: "Win-PC", os: "windows", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "win-fixed", name: "Win 中屏", pnpId: "DEL1001", serialNumber: 1001,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )

        // 对照：若未受保护而误走 updateLocalClusterFromOsChange，会重建本机集群并推飞 win-fixed
        let unguarded = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: calibratedLayout,
            localTopology: macAfterSoftDisconnect,
            peerTopology: winTopo,
            updatedAtMs: 5500
        )
        let unguardedWin = unguarded.displays.first(where: { $0.displayKey == "win-fixed" })!
        try peerExpect(abs(unguardedWin.xMm - 360.0) > 10.0 || abs(unguardedWin.yMm - (-50.0)) > 10.0, "对照场景下 updateLocalClusterFromOsChange 确实会推偏对端屏")

        // 保护窗口内走增量 reconcileUnifiedLayout：所有已校准坐标保持 0 漂移，对端 win-fixed 绝不被推飞
        let afterDisconnect = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: calibratedLayout,
            localTopology: macAfterSoftDisconnect,
            peerTopology: winTopo,
            updatedByHostId: calibratedLayout.updatedByHostId,
            updatedAtMs: calibratedLayout.updatedAtMs
        )
        try peerExpectEqual(afterDisconnect.displays.count, 3)
        try peerExpectEqual(afterDisconnect.updatedAtMs, 5000, "保护窗口增量合并不得虚抬布局时间戳")
        let dWin = afterDisconnect.displays.first(where: { $0.displayKey == "win-fixed" })!
        let dExt = afterDisconnect.displays.first(where: { $0.displayKey == "mac-ext" })!
        let dBuiltin = afterDisconnect.displays.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(dWin.xMm, 360.0, tolerance: 0.1, "自动软断开期间对端已校准屏 X 不可被推偏")
        try peerExpectClose(dWin.yMm, -50.0, tolerance: 0.1, "自动软断开期间对端已校准屏 Y 不可被推偏")
        try peerExpectClose(dExt.xMm, 970.0, tolerance: 0.1, "自动软断开期间本机保留屏 X 不可漂移")
        try peerExpectClose(dExt.yMm, -50.0, tolerance: 0.1, "自动软断开期间本机保留屏 Y 不可漂移")
        try peerExpectClose(dBuiltin.xMm, 0.0, tolerance: 0.1)
        try peerExpectClose(dBuiltin.yMm, 0.0, tolerance: 0.1)

        // 阶段 2：mac-shared 自动恢复重连（isActive=true）同样走增量 reconcileUnifiedLayout：
        // 已校准的 win-fixed 与 mac-ext 坐标仍保持 0 漂移，mac-shared 精准复位到左侧
        let macAfterReconnect = PeerHostTopology(
            hostId: "mac-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 3,
            displays: [
                macAfterSoftDisconnect.displays[0],
                macAfterSoftDisconnect.displays[1],
                PeerDisplayDescriptor(
                    displayKey: "mac-shared", name: "共享智能屏", pnpId: "XMI27B3", serialNumber: 3003,
                    boundsX: -2560, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 5120, pixelHeight: 2880, scaleFactor: 2.0, rotationDegrees: 0,
                    orientedWidthMm: 599.3, orientedHeightMm: 336.0,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0,
                    smartMonitorId: "SM-SHARED-01"
                ),
            ]
        )
        let afterReconnect = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: afterDisconnect,
            localTopology: macAfterReconnect,
            peerTopology: winTopo,
            updatedByHostId: afterDisconnect.updatedByHostId,
            updatedAtMs: afterDisconnect.updatedAtMs
        )
        try peerExpectEqual(afterReconnect.displays.count, 4)
        let rWin = afterReconnect.displays.first(where: { $0.displayKey == "win-fixed" })!
        let rExt = afterReconnect.displays.first(where: { $0.displayKey == "mac-ext" })!
        let rShared = afterReconnect.displays.first(where: { $0.displayKey == "mac-shared" })!
        try peerExpectClose(rWin.xMm, 360.0, tolerance: 0.1, "自动恢复期间对端已校准屏 X 不可被推偏")
        try peerExpectClose(rWin.yMm, -50.0, tolerance: 0.1, "自动恢复期间对端已校准屏 Y 不可被推偏")
        try peerExpectClose(rExt.xMm, 970.0, tolerance: 0.1, "自动恢复期间本机右屏 X 不可漂移")
        try peerExpectClose(rExt.yMm, -50.0, tolerance: 0.1, "自动恢复期间本机右屏 Y 不可漂移")
        try peerExpectClose(rShared.xMm, -599.3, tolerance: 0.1, "恢复的共享屏应回到左侧已校准位置")
    }

    // 33. DisplayWorkspaceStore: Lossless Idempotent Migration from Legacy peer_identity.json & Workspace APIs
    test("独立工作区 DisplayWorkspaceStore：旧版 peer_identity.json 无损幂等迁移与手动英寸校准读写") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-ws-migrate-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let identityURL = tmpDir.appendingPathComponent("peer_identity.json", isDirectory: false)
        let workspaceURL = tmpDir.appendingPathComponent("display_workspace.json", isDirectory: false)

        let legacyLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 123_456,
            updatedByHostId: "mac-legacy",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac-legacy", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
                    name: "Built-in", isBuiltin: true, isPrimary: true,
                    widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
                    xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "mac-legacy", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
                    pnpId: "DEL2723", serialNumber: 88, name: "DELL 27",
                    widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 352.5, yMm: -64.2
                ),
            ]
        )
        let legacyOrigins: [String: PeerRememberedOrigin] = [
            "mac-legacy#mac-builtin": PeerRememberedOrigin(xMm: 0.0, yMm: 0.0, updatedAtMs: 123_456),
            "mac-legacy#mac-ext": PeerRememberedOrigin(xMm: 352.5, yMm: -64.2, updatedAtMs: 123_456),
            "mac-legacy#mac-dock-offline": PeerRememberedOrigin(xMm: -605.0, yMm: -30.0, updatedAtMs: 123_000),
        ]
        let legacyConfig = PeerPersistedConfig(
            hostId: "mac-legacy",
            pairedPeer: TrustedPeerRecord(peerHostId: "win-old", peerHostName: "Win-Old", peerOs: "windows"),
            unifiedLayout: legacyLayout,
            lastClockBiasMs: 15,
            rememberedDisplayOrigins: legacyOrigins
        )
        let encodedLegacy = try JSONEncoder().encode(legacyConfig)
        try encodedLegacy.write(to: identityURL, options: .atomic)
        try peerExpect(!FileManager.default.fileExists(atPath: workspaceURL.path), "迁移前不应存在 display_workspace.json")

        // 启动 PeerIdentityStore 自动无损迁移至 display_workspace.json 并回填内存视图
        let store = PeerIdentityStore(storageURL: identityURL)
        try peerExpect(FileManager.default.fileExists(atPath: workspaceURL.path), "应自动生成 display_workspace.json")
        try peerExpectEqual(store.unifiedLayout, legacyLayout, "内存视图应无损保留旧版毫米校准布局")
        try peerExpectEqual(store.rememberedDisplayOrigins["mac-legacy#mac-dock-offline"], CGPoint(x: -605.0, y: -30.0))

        // 验证手动英寸校准与 upsertRememberedDisplayOrigins / saveRememberedDisplayOrigins
        store.setManualDiagonalInches(27.0, forDisplayKey: "mac-ext")
        store.upsertRememberedDisplayOrigins([
            "mac-legacy#mac-ext": PeerRememberedOrigin(xMm: 360.0, yMm: -70.0, updatedAtMs: 200_000),
            "mac-legacy#mac-extra": PeerRememberedOrigin(xMm: 960.0, yMm: 10.0, updatedAtMs: 200_001),
        ])
        try peerExpectEqual(store.manualDiagonalInches["mac-ext"], 27.0)
        try peerExpectEqual(store.rememberedDisplayOrigins["mac-legacy#mac-ext"], CGPoint(x: 360.0, y: -70.0))
        try peerExpectEqual(store.rememberedDisplayOrigins["mac-legacy#mac-extra"], CGPoint(x: 960.0, y: 10.0))

        // 幂等性校验：再次构造 DisplayWorkspaceStore 并传入陈旧 legacyConfig，不得覆盖已落盘的 display_workspace.json
        let wsReloaded = DisplayWorkspaceStore(storageURL: workspaceURL)
        let loaded = wsReloaded.loadWorkspace(legacyConfig: legacyConfig)
        try peerExpectEqual(loaded.version, 1)
        try peerExpectEqual(loaded.manualDiagonalInches["mac-ext"], 27.0)
        try peerExpectClose(loaded.rememberedDisplayOrigins["mac-legacy#mac-ext"]?.xMm ?? 0, 360.0, tolerance: 0.01)

        // 验证传入 nil 移除手动英寸覆盖
        wsReloaded.setManualDiagonalInches(nil, forDisplayKey: "mac-ext")
        try peerExpectEqual(wsReloaded.manualDiagonalInches["mac-ext"], nil)

        // 验证独立无参 loadWorkspace() 能从同目录 peer_identity.json 自动迁移
        let tmpDir2 = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-ws-sibling-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir2, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir2) }
        try encodedLegacy.write(to: tmpDir2.appendingPathComponent("peer_identity.json"), options: .atomic)
        let directWs = DisplayWorkspaceStore(storageURL: tmpDir2.appendingPathComponent("display_workspace.json"))
        let migratedDirect = directWs.loadWorkspace()
        try peerExpectEqual(migratedDirect.unifiedLayout, legacyLayout, "无参 loadWorkspace 应自动从同目录 peer_identity.json 迁移")
        try peerExpect(FileManager.default.fileExists(atPath: directWs.storageURL.path))
    }

    // 34. Unpair Preserves Local Multi-Screen Millimeter Calibration & Strips Only Remote Peer Entries
    test("解除双机配对（stripRemotePeerDisplaysOnUnpair + clearPairedPeer）保留本机多屏毫米校准并仅清除远端条目") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-unpair-preserve-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let identityURL = tmpDir.appendingPathComponent("peer_identity.json", isDirectory: false)
        let store = PeerIdentityStore(storageURL: identityURL)
        let localHostId = store.hostId

        store.savePairedPeer(TrustedPeerRecord(peerHostId: "win-peer-1", peerHostName: "Win-PC", peerOs: "windows"))

        let macBuiltin = UnifiedDisplayPlacement(
            hostId: localHostId, hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
            name: "Built-in", isBuiltin: true, isPrimary: true,
            widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
            xMm: 12.5, yMm: 88.3
        )
        let macExternal = UnifiedDisplayPlacement(
            hostId: localHostId, hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
            pnpId: "DELA1B2", serialNumber: 101, name: "DELL U2723QE",
            widthMm: 597.3, heightMm: 336.1, logicalW: 2560, logicalH: 1440,
            xMm: 365.4, yMm: -42.8
        )
        let winPrimary = UnifiedDisplayPlacement(
            hostId: "win-peer-1", hostOs: "windows", hostName: "Win-PC", displayKey: "win-main",
            pnpId: "XMI27B3", serialNumber: 202, name: "Redmi G Pro 27U", isPrimary: true,
            widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: -600.0, yMm: -40.0
        )
        let dualLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 500_000,
            updatedByHostId: localHostId,
            applyToSystem: true,
            displays: [winPrimary, macBuiltin, macExternal]
        )
        store.saveUnifiedLayout(dualLayout)
        store.upsertRememberedDisplayOrigins([
            "\(localHostId)#mac-offline-dock": PeerRememberedOrigin(xMm: 980.0, yMm: 15.0, updatedAtMs: 499_000),
            "win-peer-1#win-offline-vert": PeerRememberedOrigin(xMm: -940.0, yMm: -120.0, updatedAtMs: 499_500),
        ])

        // 解绑后：pairedPeer 清空，但本机两块屏的精确毫米坐标/尺寸与本机离线记忆原点必须 100% 保留，远端条目全部清除
        store.clearPairedPeer(nowMs: 600_000)
        try peerExpectEqual(store.pairedPeer, nil, "解绑后 pairedPeer 应为 nil")
        try peerExpectEqual(store.lastClockBiasMs, 0)

        guard let postLayout = store.unifiedLayout else {
            throw PeerTestError(description: "解绑后本机多屏校准布局不得被清空")
        }
        try peerExpectEqual(postLayout.updatedAtMs, 600_000)
        try peerExpectEqual(postLayout.updatedByHostId, localHostId)
        try peerExpectEqual(postLayout.displays.count, 2, "应仅保留 2 块本机屏幕")
        try peerExpect(!postLayout.displays.contains(where: { $0.hostId != localHostId }), "远端屏幕必须被剥离")

        let keptBuiltin = postLayout.displays.first(where: { $0.displayKey == "mac-builtin" })!
        let keptExt = postLayout.displays.first(where: { $0.displayKey == "mac-ext" })!
        try peerExpectClose(keptBuiltin.xMm, 12.5, tolerance: 0.001)
        try peerExpectClose(keptBuiltin.yMm, 88.3, tolerance: 0.001)
        try peerExpectClose(keptBuiltin.widthMm, 344.7, tolerance: 0.001)
        try peerExpectClose(keptBuiltin.heightMm, 223.4, tolerance: 0.001)
        try peerExpectClose(keptExt.xMm, 365.4, tolerance: 0.001)
        try peerExpectClose(keptExt.yMm, -42.8, tolerance: 0.001)
        try peerExpectClose(keptExt.widthMm, 597.3, tolerance: 0.001)
        try peerExpectClose(keptExt.heightMm, 336.1, tolerance: 0.001)

        let postOrigins = store.rememberedDisplayOriginRecords
        try peerExpect(postOrigins["\(localHostId)#mac-builtin"] != nil)
        try peerExpect(postOrigins["\(localHostId)#mac-ext"] != nil)
        try peerExpect(postOrigins["\(localHostId)#mac-offline-dock"] != nil, "本机离线记忆原点必须保留")
        try peerExpectEqual(postOrigins["win-peer-1#win-main"], nil, "远端活跃原点记录必须清除")
        try peerExpectEqual(postOrigins["win-peer-1#win-offline-vert"], nil, "远端离线原点记录必须清除")

        // 重启重载校验：从磁盘重新加载 PeerIdentityStore，本机校准布局依然完整存在
        let restarted = PeerIdentityStore(storageURL: identityURL)
        try peerExpectEqual(restarted.pairedPeer, nil)
        try peerExpectEqual(restarted.unifiedLayout?.displays.count, 2)
        try peerExpectClose(restarted.unifiedLayout?.displays.first(where: { $0.displayKey == "mac-ext" })?.xMm ?? 0, 365.4, tolerance: 0.001)

        // 纯函数边界条件：若现有布局中无任何本机屏幕，剥离后 layout 应返回 nil
        let remoteOnlyLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 500_000,
            updatedByHostId: "win-peer-1",
            displays: [winPrimary]
        )
        let strippedEmpty = PeerLayoutEngine.stripRemotePeerDisplaysOnUnpair(
            from: remoteOnlyLayout,
            localHostId: localHostId,
            rememberedOrigins: ["win-peer-1#win-main": PeerRememberedOrigin(xMm: 0, yMm: 0)],
            nowMs: 700_000
        )
        try peerExpectEqual(strippedEmpty.layout, nil, "无本机屏幕时 stripRemotePeerDisplaysOnUnpair 必须返回 nil")
        try peerExpect(strippedEmpty.rememberedOrigins.isEmpty)
    }

    // 35. WakeTopologyFreezeGate: 8.0s Wake Freeze Window & Partial Topology Broadcast Deferral
    test("休眠唤醒 8.0s 拓扑冻结门控器（WakeTopologyFreezeGate）：拦截临时 OS 坐标覆盖与残缺拓扑广播") {
        var gate = WakeTopologyFreezeGate()
        let rememberedLocal: Set<String> = ["builtin", "hdmi-1", "dp-1"]

        // 初始清醒态：不拦截
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 10_000), false)
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["builtin", "hdmi-1"],
                rememberedLocalDisplayKeys: rememberedLocal,
                nowMs: 10_000
            ),
            false
        )

        // 进入休眠：全程拦截破坏性 OS 重建与残缺广播
        gate.enterSleep(nowMs: 20_000)
        try peerExpectEqual(gate.isSleeping, true)
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 25_000), true)
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["builtin"],
                rememberedLocalDisplayKeys: rememberedLocal,
                nowMs: 25_000
            ),
            true
        )

        // 唤醒进入默认 8000ms 冻结窗 [30_000, 38_000)
        gate.handleWake(nowMs: 30_000)
        try peerExpectEqual(gate.isSleeping, false)
        try peerExpectEqual(gate.freezeUntilMs, 38_000)
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 30_000), true)
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 37_999), true)

        // 唤醒 2 秒时：HDMI 已醒、DP 慢醒未上线（真子集）-> 必须延迟残缺拓扑广播
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["builtin", "hdmi-1"],
                rememberedLocalDisplayKeys: rememberedLocal,
                nowMs: 32_000
            ),
            true,
            "DP 慢醒尚未上线时必须拦截残缺拓扑广播"
        )

        // 唤醒 3.5 秒时：全部记忆屏到齐 -> 即使仍在 8s 窗口内，立即放行广播收敛！
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["builtin", "hdmi-1", "dp-1"],
                rememberedLocalDisplayKeys: rememberedLocal,
                nowMs: 33_500
            ),
            false,
            "全部记忆屏到齐后必须立即放行收敛"
        )

        // 8.0s 窗口到期（nowMs == 38_000）：即使 DP 真的被拔掉未再上线，也立即放行收敛
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 38_000), false)
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["builtin", "hdmi-1"],
                rememberedLocalDisplayKeys: rememberedLocal,
                nowMs: 38_000
            ),
            false,
            "8 秒窗口到期后必须放行收敛"
        )

        // extendSuppression 单调延长且不缩短已有冻结截止时间
        gate.extendSuppression(durationMs: 5_000, nowMs: 40_000)
        try peerExpectEqual(gate.freezeUntilMs, 45_000)
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 44_999), true)
        gate.extendSuppression(durationMs: 1_000, nowMs: 41_000) // 42_000 < 45_000，不缩短
        try peerExpectEqual(gate.freezeUntilMs, 45_000)
        try peerExpectEqual(gate.shouldSuppressDestructiveOsResynthesis(nowMs: 45_000), false)
    }

    // 36. M5 Guard: Unwritable DisplayWorkspaceStore Must Never Strip Layout/Origins from peer_identity.json
    test("M5 防数据丢失：DisplayWorkspaceStore 写盘失败时 peer_identity.json 完整保留 sharedLayout、unifiedLayout 与 rememberedDisplayOrigins") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-ws-unwritable-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        // 构造一个已存在的普通文件作为父目录，使 display_workspace.json 必然写盘失败
        let blockingFile = tmpDir.appendingPathComponent("blocked_parent", isDirectory: false)
        try Data("not-a-directory".utf8).write(to: blockingFile, options: .atomic)
        let unwritableWorkspaceURL = blockingFile.appendingPathComponent("display_workspace.json", isDirectory: false)
        let identityURL = tmpDir.appendingPathComponent("peer_identity.json", isDirectory: false)

        let legacyShared = SharedPeerLayout(
            revision: 7,
            updatedByHostId: "mac-m5",
            updatedAtMs: 1_700_000_001_000,
            adjacency: PeerScreenAdjacency(
                anchorHostId: "mac-m5",
                anchorDisplayKey: "mac-builtin",
                peerHostId: "win-m5",
                peerDisplayKey: "win-main",
                edgeOnAnchor: .right,
                offsetMm: -25.0
            )
        )
        let macBuiltin = UnifiedDisplayPlacement(
            hostId: "mac-m5", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin",
            name: "Built-in", isBuiltin: true, isPrimary: true,
            widthMm: 344.7, heightMm: 223.4, logicalW: 1728, logicalH: 1117,
            xMm: 0.0, yMm: 0.0
        )
        let macExt = UnifiedDisplayPlacement(
            hostId: "mac-m5", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext",
            pnpId: "DELA1B2", serialNumber: 777, name: "DELL U2723QE",
            widthMm: 597.3, heightMm: 336.1, logicalW: 2560, logicalH: 1440,
            xMm: 350.0, yMm: -55.0
        )
        let winMain = UnifiedDisplayPlacement(
            hostId: "win-m5", hostOs: "windows", hostName: "Win-PC", displayKey: "win-main",
            pnpId: "XMI27B3", serialNumber: 888, name: "Redmi G Pro 27U", isPrimary: true,
            widthMm: 599.3, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: -600.0, yMm: -20.0
        )
        let initialLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 100_000,
            updatedByHostId: "mac-m5",
            applyToSystem: true,
            displays: [macBuiltin, macExt, winMain]
        )
        let initialOrigins: [String: PeerRememberedOrigin] = [
            "mac-m5#mac-builtin": PeerRememberedOrigin(xMm: 0.0, yMm: 0.0, updatedAtMs: 100_000),
            "mac-m5#mac-ext": PeerRememberedOrigin(xMm: 350.0, yMm: -55.0, updatedAtMs: 100_000),
            "mac-m5#mac-dock-offline": PeerRememberedOrigin(xMm: 950.0, yMm: 12.0, updatedAtMs: 99_000),
            "win-m5#win-main": PeerRememberedOrigin(xMm: -600.0, yMm: -20.0, updatedAtMs: 100_000),
        ]
        let seedConfig = PeerPersistedConfig(
            hostId: "mac-m5",
            pairedPeer: TrustedPeerRecord(peerHostId: "win-m5", peerHostName: "Win-PC", peerOs: "windows"),
            sharedLayout: legacyShared,
            unifiedLayout: initialLayout,
            lastClockBiasMs: 10,
            rememberedDisplayOrigins: initialOrigins
        )
        try JSONEncoder().encode(seedConfig).write(to: identityURL, options: .atomic)

        // 1) 初始化时迁移到不可写 workspace 路径失败：isPersistedOnDisk 必须为 false，save 返回 false
        let unwritableWorkspace = DisplayWorkspaceStore(storageURL: unwritableWorkspaceURL)
        let store = PeerIdentityStore(storageURL: identityURL, workspaceStore: unwritableWorkspace)
        try peerExpectEqual(unwritableWorkspace.isPersistedOnDisk, false, "不可写路径下 isPersistedOnDisk 必须为 false")
        try peerExpectEqual(unwritableWorkspace.save(unwritableWorkspace.currentWorkspace), false, "不可写路径下 save 必须返回 false")

        // 2) 调用 savePairedPeer / saveClockBiasMs 后，peer_identity.json 绝不可剥离 sharedLayout / unifiedLayout / rememberedDisplayOrigins
        store.savePairedPeer(TrustedPeerRecord(peerHostId: "win-m5", peerHostName: "Win-PC-Renamed", peerOs: "windows"))
        store.saveClockBiasMs(42)
        let afterMetaDisk = try JSONDecoder().decode(PeerPersistedConfig.self, from: Data(contentsOf: identityURL))
        try peerExpectEqual(afterMetaDisk.sharedLayout, legacyShared, "savePairedPeer/saveClockBiasMs 不得丢失 sharedLayout")
        try peerExpectEqual(afterMetaDisk.unifiedLayout, initialLayout, "工作区写盘失败时不得剥离 peer_identity.json 中的 unifiedLayout")
        try peerExpectEqual(afterMetaDisk.rememberedDisplayOrigins?["mac-m5#mac-dock-offline"], PeerRememberedOrigin(xMm: 950.0, yMm: 12.0, updatedAtMs: 99_000))
        try peerExpectEqual(afterMetaDisk.lastClockBiasMs, 42)

        // 3) 保存更新后的布局与记忆原点时，因 workspace 写盘失败应回退落盘至 peer_identity.json，且保留 sharedLayout
        var movedExt = macExt
        movedExt.xMm = 412.5
        movedExt.yMm = -88.0
        let updatedLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 200_000,
            updatedByHostId: "mac-m5",
            applyToSystem: true,
            displays: [macBuiltin, movedExt, winMain]
        )
        store.saveUnifiedLayout(updatedLayout)
        store.upsertRememberedDisplayOrigins([
            "mac-m5#mac-extra-offline": PeerRememberedOrigin(xMm: 1024.0, yMm: 33.0, updatedAtMs: 200_001),
        ])
        let afterLayoutDisk = try JSONDecoder().decode(PeerPersistedConfig.self, from: Data(contentsOf: identityURL))
        try peerExpectEqual(afterLayoutDisk.sharedLayout, legacyShared, "回退写入 peer_identity.json 时必须保留 sharedLayout")
        try peerExpectEqual(afterLayoutDisk.unifiedLayout, updatedLayout, "回退写入 peer_identity.json 时必须保留最新 unifiedLayout")
        try peerExpectEqual(
            afterLayoutDisk.rememberedDisplayOrigins?["mac-m5#mac-ext"],
            PeerRememberedOrigin(xMm: 412.5, yMm: -88.0, updatedAtMs: 200_000, widthMm: 597.3, heightMm: 336.1, rotationDegrees: 0, logicalWidth: 2560, logicalHeight: 1440)
        )
        try peerExpectEqual(
            afterLayoutDisk.rememberedDisplayOrigins?["mac-m5#mac-extra-offline"],
            PeerRememberedOrigin(xMm: 1024.0, yMm: 33.0, updatedAtMs: 200_001)
        )

        // 4) 解绑（clearPairedPeer）时 workspace 写盘失败，peer_identity.json 必须保留裁剪后的本机多屏校准与原点记忆
        store.clearPairedPeer(nowMs: 300_000)
        let afterUnpairDisk = try JSONDecoder().decode(PeerPersistedConfig.self, from: Data(contentsOf: identityURL))
        try peerExpectEqual(afterUnpairDisk.pairedPeer, nil)
        try peerExpectEqual(afterUnpairDisk.unifiedLayout?.displays.count, 2, "解绑写盘失败兜底时应保留 2 块本机屏")
        try peerExpectClose(
            afterUnpairDisk.unifiedLayout?.displays.first(where: { $0.displayKey == "mac-ext" })?.xMm ?? 0,
            412.5,
            tolerance: 0.001
        )
        try peerExpect(afterUnpairDisk.rememberedDisplayOrigins?["mac-m5#mac-extra-offline"] != nil)
        try peerExpectEqual(afterUnpairDisk.rememberedDisplayOrigins?["win-m5#win-main"], nil)

        // 5) 对照组：workspace 路径可写时，save 返回 true 且 peer_identity.json 正常精简剥离 unifiedLayout / rememberedDisplayOrigins
        let writableWorkspaceURL = tmpDir.appendingPathComponent("display_workspace_ok.json", isDirectory: false)
        let writableWorkspace = DisplayWorkspaceStore(storageURL: writableWorkspaceURL)
        let healthyStore = PeerIdentityStore(storageURL: identityURL, workspaceStore: writableWorkspace)
        try peerExpectEqual(writableWorkspace.isPersistedOnDisk, true)
        healthyStore.saveClockBiasMs(99)
        let healthyIdentityDisk = try JSONDecoder().decode(PeerPersistedConfig.self, from: Data(contentsOf: identityURL))
        try peerExpectEqual(healthyIdentityDisk.unifiedLayout, nil, "工作区已安全落盘时 peer_identity.json 应剥离 unifiedLayout")
        try peerExpectEqual(healthyIdentityDisk.rememberedDisplayOrigins, nil, "工作区已安全落盘时 peer_identity.json 应剥离 rememberedDisplayOrigins")
    }

    test("PeerSmartPortClaim Codable 编解码、OS 归一化、旧版 JSON 兼容、确定性排序与非法值过滤") {
        // 1) "macos"/"windows" 归一化 + smartMonitorId 归一化 + softDisconnected 缺省 false
        let rawJson = """
        {
          "hostId": "win-peer-01",
          "hostName": "Moker-PC",
          "os": "windows",
          "activeDisplayCount": 1,
          "displays": [],
          "smartPortClaims": [
            {"smartMonitorId": "deadbeef", "port": 29, "hostOs": "win", "softDisconnected": false},
            {"smartMonitorId": "deadbeef", "port": 29, "hostOs": "Windows", "softDisconnected": true},
            {"smartMonitorId": "01ab23cd", "port": 24, "hostOs": "macos"},
            {"smartMonitorId": "01ab23cd", "port": 23, "hostOs": "mac", "softDisconnected": false},
            {"smartMonitorId": "BAD_ID", "port": 23, "hostOs": "mac"},
            {"smartMonitorId": "deadbeef", "port": 99, "hostOs": "win"},
            {"smartMonitorId": "deadbeef", "port": 23, "hostOs": "linux"},
            {"smartMonitorId": "deadbeef", "port": 23, "hostOs": "darwin"},
            {"smartMonitorId": "deadbeef", "port": 23, "hostOs": "osx"},
            {"smartMonitorId": "deadbeef", "port": 23, "hostOs": "win32"},
            {"smartMonitorId": "deadbeef", "port": 23, "hostOs": "win64"}
          ]
        }
        """
        let decoded = try JSONDecoder().decode(PeerHostTopology.self, from: Data(rawJson.utf8))
        guard let claims = decoded.smartPortClaims else {
            throw PeerTestError(description: "应保留合法的 smartPortClaims")
        }
        try peerExpectEqual(claims.count, 3, "应过滤非法 smartMonitorId / port / hostOs 并按 (smartMonitorId, port) 去重保留最后一条")
        try peerExpectEqual(claims[0], PeerSmartPortClaim(smartMonitorId: "01AB23CD", port: 23, hostOs: "mac", softDisconnected: false))
        try peerExpectEqual(claims[1], PeerSmartPortClaim(smartMonitorId: "01AB23CD", port: 24, hostOs: "mac", softDisconnected: false))
        try peerExpectEqual(claims[2], PeerSmartPortClaim(smartMonitorId: "DEADBEEF", port: 29, hostOs: "win", softDisconnected: true))

        // 验证 normalizeHostOs 严格匹配 C++ 契约（仅接受 mac/macos 与 win/windows）
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("mac"), "mac")
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("MacOS"), "mac")
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("win"), "win")
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("WINDOWS"), "win")
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("darwin"), nil)
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("osx"), nil)
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("win32"), nil)
        try peerExpectEqual(PeerSmartPortClaim.normalizeHostOs("win64"), nil)

        // 验证 PeerHostTopology.canonicalizeSmartPortClaims 去重保留最后一条 + 升序排序
        let canonical = PeerHostTopology.canonicalizeSmartPortClaims([
            PeerSmartPortClaim(smartMonitorId: "ffff0001", port: 30, hostOs: "win", softDisconnected: false),
            PeerSmartPortClaim(smartMonitorId: "0000aaaa", port: 24, hostOs: "mac", softDisconnected: false),
            PeerSmartPortClaim(smartMonitorId: "ffff0001", port: 30, hostOs: "windows", softDisconnected: true),
            PeerSmartPortClaim(smartMonitorId: "0000aaaa", port: 23, hostOs: "macos", softDisconnected: false),
            PeerSmartPortClaim(smartMonitorId: "0000aaaa", port: 23, hostOs: "darwin", softDisconnected: true),
        ])
        try peerExpectEqual(canonical, [
            PeerSmartPortClaim(smartMonitorId: "0000AAAA", port: 23, hostOs: "mac", softDisconnected: false),
            PeerSmartPortClaim(smartMonitorId: "0000AAAA", port: 24, hostOs: "mac", softDisconnected: false),
            PeerSmartPortClaim(smartMonitorId: "FFFF0001", port: 30, hostOs: "win", softDisconnected: true),
        ])

        // 编码后再解码应完全一致
        let reEncoded = try JSONEncoder().encode(decoded)
        let reDecoded = try JSONDecoder().decode(PeerHostTopology.self, from: reEncoded)
        try peerExpectEqual(reDecoded, decoded)

        // 2) 旧版对端不含 smartPortClaims 键的向后兼容，以及空 claims 编码时省略该键
        let legacyJson = """
        {
          "hostId": "legacy-win",
          "hostName": "Old-PC",
          "os": "windows",
          "activeDisplayCount": 0,
          "displays": []
        }
        """
        let legacyDecoded = try JSONDecoder().decode(PeerHostTopology.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(legacyDecoded.smartPortClaims, nil)

        let emptyTopo = PeerHostTopology(
            hostId: "mac-local",
            hostName: "Mac",
            os: "macos",
            activeDisplayCount: 0,
            displays: [],
            smartPortClaims: []
        )
        try peerExpectEqual(emptyTopo.smartPortClaims, nil)
        let emptyJsonStr = String(data: try JSONEncoder().encode(emptyTopo), encoding: .utf8) ?? ""
        try peerExpect(!emptyJsonStr.contains("smartPortClaims"), "空 smartPortClaims 编码时应省略键以兼容旧版对端")
    }

    test("PeerSmartPortClaim.makePeerSyntheticPortHostId 合法且永不与 8 位 Hex Config.hostId 冲突") {
        let samples = [
            "a1b2c3d4",
            "AB",
            "x",
            "win-1234-5678-90abcdef-extra",
            "MAC_BOOK_PRO_2026_ULTRA",
            "---***---",
            "",
            "éüñ-9f0a"
        ]
        let hex8Pattern = try NSRegularExpression(pattern: "^[0-9A-F]{8}$")
        for sample in samples {
            let token = PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: sample)
            try peerExpect(BleProtocol.isValidHostToken(token), "token \(token) 必须通过 BleProtocol.isValidHostToken")
            try peerExpect(token.hasPrefix("PEER_"), "token \(token) 必须以 PEER_ 开头")
            try peerExpect(token.count >= 9 && token.count <= 16, "token \(token) 长度必须在 [9, 16]")
            let range = NSRange(location: 0, length: token.utf16.count)
            try peerExpect(hex8Pattern.firstMatch(in: token, range: range) == nil, "合成 token \(token) 绝不可与 8 位 Hex Config.hostId 冲突")
            try peerExpect(token != Config.hostId, "合成 token 绝不可等于本机 Config.hostId")
        }
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "AB"), "PEER_AB00")
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "x"), "PEER_X000")
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "win-1234-5678-90abcdef"), "PEER_WIN12345678")
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "---***---"), "PEER_LINK")
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: ""), "PEER_LINK")
        try peerExpectEqual(PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "éüñ-9f0a"), "PEER_9F0A")
    }

    test("PortHostAttributionEngine 联合合成 PeerLink 租约 + pluggedPorts 豁免（Win 软断开 DP 与同构 Mac↔Mac）") {
        // 场景 A：Windows 软断开 DP(29)，显示器硬件仅报 plugged=[23]，BLE 租约表因 hw.unplugged 已剪除 29
        // Mac 侧注入合成 PeerLink 租约 + 将 peerClaimedPorts(29) 并入 effectivePlugged
        let winPeerToken = PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "win-host-001")
        let winClaim = PeerSmartPortClaim(smartMonitorId: "A1B2C3D4", port: 29, hostOs: "win", softDisconnected: true)
        let winSyntheticLease = PortHostLease(port: winClaim.port, os: winClaim.connectedHostOS!, hostId: winPeerToken)
        let macHostId = "11223344"

        let hwPluggedOnlyHdmi1: Set<Int> = [23]
        let effectivePluggedWithPeer = hwPluggedOnlyHdmi1.union([winClaim.port])
        let outWinSoftDisc = PortHostAttributionEngine.evaluate(.init(
            localHostId: macHostId,
            localOS: .mac,
            linkedTransport: .connected(.hdmi),
            currentSource: 23,
            lockedLocalPort: 23,
            rawLeases: [PortHostLease(port: 23, os: .mac, hostId: macHostId), winSyntheticLease],
            pluggedPorts: effectivePluggedWithPeer,
            supportedPorts: [23, 24, 29],
            allowDpToHdmiFallback: false
        ))
        try peerExpectEqual(outWinSoftDisc.lockedLocalPort, 23)
        try peerExpectEqual(outWinSoftDisc.portHosts[23], .mac)
        try peerExpectEqual(outWinSoftDisc.portHosts[29], .win, "Windows 软断开 DP(29) 时 Mac 侧应通过合成租约 + plugged 豁免继续展示 .win")

        // 场景 B：同构 Mac↔Mac（Mac A 占用 HDMI 23，Mac B 通过 PeerLink 声明 DP 29 且 hostOs=="mac"）
        // 即使 Mac A 当前未锁定端口且物理链路未知，也不得误把 Mac B 声明的 29 认领为本机端口
        let macBPeerToken = PeerSmartPortClaim.makePeerSyntheticPortHostId(peerHostId: "mac-b-9988")
        let macBClaim = PeerSmartPortClaim(smartMonitorId: "A1B2C3D4", port: 29, hostOs: "mac", softDisconnected: false)
        let macBSyntheticLease = PortHostLease(port: macBClaim.port, os: macBClaim.connectedHostOS!, hostId: macBPeerToken)

        let outMacToMac = PortHostAttributionEngine.evaluate(.init(
            localHostId: macHostId,
            localOS: .mac,
            linkedTransport: .connected(nil),
            currentSource: 29,
            lockedLocalPort: nil,
            rawLeases: [macBSyntheticLease],
            pluggedPorts: [23, 29],
            supportedPorts: [23, 24, 29],
            allowDpToHdmiFallback: false
        ))
        try peerExpectEqual(outMacToMac.lockedLocalPort, 23, "同构 Mac↔Mac 中对端 Mac B 声明的 29 必须被排除，Mac A 应唯一锁定剩余已插口 23")
        try peerExpectEqual(outMacToMac.portHosts[23], .mac)
        try peerExpectEqual(outMacToMac.portHosts[29], .mac)
    }

    test("M3-Mac: PeerDiscoveryService setBeaconBroadcastEnabled 线程安全启停控制") {
        let discovery = PeerDiscoveryService(
            localHostId: "test-local-host-id",
            localHostNameProvider: { "TestMac" },
            ctrlPortProvider: { 49528 },
            bulkPortProvider: { 49529 },
            udpPort: 0
        )
        try peerExpectEqual(discovery.isBeaconBroadcastEnabled, true, "default beacon broadcast should be enabled")
        discovery.setBeaconBroadcastEnabled(false)
        try peerExpectEqual(discovery.isBeaconBroadcastEnabled, false, "setBeaconBroadcastEnabled(false) should pause broadcast flag")
        discovery.setBeaconBroadcastEnabled(true)
        try peerExpectEqual(discovery.isBeaconBroadcastEnabled, true, "setBeaconBroadcastEnabled(true) should re-enable broadcast flag")
        discovery.stop()
    }

    test("连续切换多屏输入源：跨系统 EDID 尺寸差与 OS 临时坐标漂移不导致布局错乱，并可从合并兄弟自愈") {
        let macId = "mac-host"
        let winId = "win-host"
        let cfg = PhysicalTopologyConfig(
            revision: 10,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-land",
                    endpointKeys: ["\(macId)|mac-land", "\(winId)|win-land"],
                    activePortId: "p-win-land",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac-land", kind: "hdmi", label: "HDMI", hostId: macId, endpointKey: "\(macId)|mac-land", confirmed: true),
                        PhysicalPortEntry(portId: "p-win-land", kind: "dp", label: "DP", hostId: winId, endpointKey: "\(winId)|win-land", confirmed: true),
                    ]
                ),
                PhysicalMergedGroup(
                    groupId: "grp-port",
                    endpointKeys: ["\(macId)|mac-port", "\(winId)|win-port"],
                    activePortId: "p-win-port",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac-port", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-port", confirmed: true),
                        PhysicalPortEntry(portId: "p-win-port", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-port", confirmed: true),
                    ]
                ),
            ]
        )

        func makeMacDesc(_ key: String, x: Double, y: Double, w: Double, h: Double, mmW: Double, mmH: Double, rot: Int, builtin: Bool, primary: Bool, active: Bool) -> PeerDisplayDescriptor {
            PeerDisplayDescriptor(
                displayKey: key, name: key, pnpId: builtin ? "APPA04E" : "XMI27B3", serialNumber: builtin ? 1 : 0,
                boundsX: x, boundsY: y, boundsW: w, boundsH: h,
                pixelWidth: Int(w * 2), pixelHeight: Int(h * 2), scaleFactor: 2.0, rotationDegrees: rot,
                orientedWidthMm: mmW, orientedHeightMm: mmH,
                isActive: active, isBuiltin: builtin, isPrimary: primary,
                isSmartMonitor: !builtin, supportsDdcInput: false, anchoredVcp60: 0
            )
        }
        func makeWinDesc(_ key: String, x: Double, y: Double, w: Double, h: Double, mmW: Double, mmH: Double, rot: Int, primary: Bool, active: Bool) -> PeerDisplayDescriptor {
            PeerDisplayDescriptor(
                displayKey: key, name: key, pnpId: "XMI27B3", serialNumber: 0,
                boundsX: x, boundsY: y, boundsW: w, boundsH: h,
                pixelWidth: Int(w), pixelHeight: Int(h), scaleFactor: 1.5, rotationDegrees: rot,
                orientedWidthMm: mmW, orientedHeightMm: mmH,
                isActive: active, isBuiltin: false, isPrimary: primary,
                isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
            )
        }

        // Tight 3-monitor desk: Builtin sits flush at 338.7 (Win landscape right edge),
        // so Mac landscape (598.4mm) overlaps Builtin by 1.4mm and Mac portrait (340.8mm) is 4.8mm wider than Win (336mm).
        var layout = UnifiedWorkspaceLayout(
            updatedAtMs: 10_000,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-port",
                    pnpId: "XMI27B3", serialNumber: 0, name: "竖屏", isBuiltin: false, isPrimary: true,
                    rotationDegrees: 90, widthMm: 336.0, heightMm: 597.0, logicalW: 2160, logicalH: 3840,
                    xMm: -594.3, yMm: 495.2
                ),
                UnifiedDisplayPlacement(
                    hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-land",
                    pnpId: "XMI27B3", serialNumber: 0, name: "横屏", isBuiltin: false, isPrimary: false,
                    rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160,
                    xMm: -258.3, yMm: 565.1
                ),
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin",
                    pnpId: "APPA04E", serialNumber: 1, name: "内置", isBuiltin: true, isPrimary: true,
                    rotationDegrees: 0, widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982,
                    xMm: 338.7, yMm: 699.2
                ),
            ],
            physicalTopology: cfg
        )
        var remembered: [String: CGPoint] = [
            "\(winId)#win-port": CGPoint(x: -594.3, y: 495.2),
            "\(winId)#win-land": CGPoint(x: -258.3, y: 565.1),
            "\(macId)#mac-port": CGPoint(x: -598.5, y: 494.1),
            // Intentionally inject corrupted stale Mac origin (+58.2mm Y error) to verify live sibling self-heal!
            "\(macId)#mac-land": CGPoint(x: -258.3, y: 623.3),
            "\(macId)#mac-builtin": CGPoint(x: 338.7, y: 699.2),
        ]

        // Switch 1: 横屏 Win -> Mac, macOS brings it up at stale (-1920, -59) 1920x1080
        var cfg1 = cfg
        cfg1.mergedGroups[0].activePortId = "p-mac-land"
        let macTopo1 = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                makeMacDesc("mac-builtin", x: 0, y: 0, w: 1512, h: 982, mmW: 301.2, mmH: 195.6, rot: 0, builtin: true, primary: true, active: true),
                makeMacDesc("mac-land", x: -1920, y: -59, w: 1920, h: 1080, mmW: 598.4, mmH: 340.8, rot: 0, builtin: false, primary: false, active: true),
            ]
        )
        let winTopo1 = PeerHostTopology(
            hostId: winId, hostName: "PC", os: "windows", activeDisplayCount: 1,
            displays: [
                makeWinDesc("win-port", x: 0, y: 0, w: 2160, h: 3840, mmW: 336.0, mmH: 597.0, rot: 90, primary: true, active: true),
            ]
        )
        layout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: layout, localTopology: macTopo1, peerTopology: winTopo1,
            updatedByHostId: macId, updatedAtMs: 10_000, rememberedOrigins: remembered, physicalTopology: cfg1
        )
        for d in layout.displays { remembered[d.id] = CGPoint(x: d.xMm, y: d.yMm) }
        let s1Land = layout.displays.first(where: { $0.displayKey == "mac-land" })!
        let s1Built = layout.displays.first(where: { $0.displayKey == "mac-builtin" })!
        let s1Port = layout.displays.first(where: { $0.displayKey == "win-port" })!
        try peerExpectClose(s1Land.xMm, -259.0, tolerance: 2.0, "横屏切到 Mac 应从实时 Win 兄弟自愈，不得被挤出三屏夹心")
        try peerExpectClose(s1Land.yMm, 562.7, tolerance: 2.0, "横屏切到 Mac 应自愈至 ~562.7mm，不得落到脏值 623.3mm")
        try peerExpectClose(s1Built.xMm, 338.7, tolerance: 0.1, "Mac 内置屏坐标不得漂移")
        try peerExpectClose(s1Port.xMm, -594.3, tolerance: 0.1, "对端 Win 竖屏不得被 1.4mm EDID 差异推飞")

        // Verify projected OS origin snaps stale (-1920, -59) back to ~(-1920, -250)
        let projected1 = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: layout,
            hostId: macId,
            localDisplaySizes: ["mac-builtin": CGSize(width: 1512, height: 982), "mac-land": CGSize(width: 1920, height: 1080)],
            primaryDisplayKey: "mac-builtin"
        )
        let projLand = projected1.first(where: { $0.displayKey == "mac-land" })!
        try peerExpectEqual(projLand.osX, -1920)
        try peerExpect(projLand.osY < -200 && projLand.osY > -280, "投影 OS Y 应自动修正回校准高度(~-250)，而非停留在 -59 (actual=\(projLand.osY))")

        // Switch 2: 竖屏 Win -> Mac (all 3 displays on Mac, with macOS stale bounds placing mac-port on wrong side!)
        var cfg2 = cfg1
        cfg2.mergedGroups[1].activePortId = "p-mac-port"
        let macTopo2 = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 3,
            displays: [
                makeMacDesc("mac-builtin", x: 0, y: 0, w: 1512, h: 982, mmW: 301.2, mmH: 195.6, rot: 0, builtin: true, primary: true, active: true),
                makeMacDesc("mac-land", x: -1920, y: -250, w: 1920, h: 1080, mmW: 598.4, mmH: 340.8, rot: 0, builtin: false, primary: false, active: true),
                makeMacDesc("mac-port", x: 1512, y: 0, w: 1440, h: 2560, mmW: 340.8, mmH: 598.4, rot: 90, builtin: false, primary: false, active: true),
            ]
        )
        let winTopo2 = PeerHostTopology(hostId: winId, hostName: "PC", os: "windows", activeDisplayCount: 0, displays: [])
        layout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: layout, localTopology: macTopo2, peerTopology: winTopo2,
            updatedByHostId: macId, updatedAtMs: 10_000, rememberedOrigins: remembered, physicalTopology: cfg2
        )
        for d in layout.displays { remembered[d.id] = CGPoint(x: d.xMm, y: d.yMm) }
        let s2Port = layout.displays.first(where: { $0.displayKey == "mac-port" })!
        let s2Land = layout.displays.first(where: { $0.displayKey == "mac-land" })!
        let s2Built = layout.displays.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(s2Port.xMm, -598.5, tolerance: 0.5, "竖屏切到 Mac 应忽略 OS 错放右侧并精确回到左侧记忆位置")
        try peerExpectClose(s2Land.xMm, s1Land.xMm, tolerance: 0.1, "横屏保持不动")
        try peerExpectClose(s2Built.xMm, 338.7, tolerance: 0.1, "内置屏保持不动")

        // Switch 3: 横屏 Mac -> Win (middle display moves back to Win while Mac retains left + right)
        var cfg3 = cfg2
        cfg3.mergedGroups[0].activePortId = "p-win-land"
        let macTopo3 = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                makeMacDesc("mac-builtin", x: 0, y: 0, w: 1512, h: 982, mmW: 301.2, mmH: 195.6, rot: 0, builtin: true, primary: true, active: true),
                // macOS closes the gap when middle monitor disappears
                makeMacDesc("mac-port", x: -1440, y: -400, w: 1440, h: 2560, mmW: 340.8, mmH: 598.4, rot: 90, builtin: false, primary: false, active: true),
            ]
        )
        let winTopo3 = PeerHostTopology(
            hostId: winId, hostName: "PC", os: "windows", activeDisplayCount: 1,
            displays: [
                makeWinDesc("win-land", x: 0, y: 0, w: 3840, h: 2160, mmW: 597.0, mmH: 336.0, rot: 0, primary: true, active: true),
            ]
        )
        layout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: layout, localTopology: macTopo3, peerTopology: winTopo3,
            updatedByHostId: macId, updatedAtMs: 10_000, rememberedOrigins: remembered, physicalTopology: cfg3
        )
        let s3Port = layout.displays.first(where: { $0.displayKey == "mac-port" })!
        let s3Land = layout.displays.first(where: { $0.displayKey == "win-land" })!
        let s3Built = layout.displays.first(where: { $0.displayKey == "mac-builtin" })!
        try peerExpectClose(s3Port.xMm, -598.5, tolerance: 0.5, "中屏切走后左屏仍留在最左，不被 OS 闭合缝隙拉偏")
        try peerExpectClose(s3Land.xMm, -258.3, tolerance: 0.5, "中屏回到 Win 后仍精确处于中间，不被 1-4mm EDID 差异踢飞")
        try peerExpectClose(s3Land.yMm, 565.1, tolerance: 0.5)
        try peerExpectClose(s3Built.xMm, 338.7, tolerance: 0.1)
    }

    test("PeerRememberedOrigin JSON 新旧格式编解码兼容与零值省略") {
        let legacyJson = #"{"xMm":-594.3,"yMm":495.2}"#
        let legacy = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(legacy, PeerRememberedOrigin(xMm: -594.3, yMm: 495.2, updatedAtMs: nil, widthMm: nil, heightMm: nil))

        let withZeroSizeJson = #"{"xMm":10.0,"yMm":20.0,"updatedAtMs":500,"widthMm":0,"heightMm":-1}"#
        let sanitized = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(withZeroSizeJson.utf8))
        try peerExpectEqual(sanitized, PeerRememberedOrigin(xMm: 10.0, yMm: 20.0, updatedAtMs: 500, widthMm: nil, heightMm: nil))

        let minimalEncoded = String(data: try JSONEncoder().encode(PeerRememberedOrigin(xMm: 1.0, yMm: 2.0, updatedAtMs: 3)), encoding: .utf8) ?? ""
        try peerExpect(!minimalEncoded.contains("widthMm") && !minimalEncoded.contains("heightMm"))

        let full = PeerRememberedOrigin(xMm: -598.5, yMm: 494.1, updatedAtMs: 200, widthMm: 340.8, heightMm: 598.4)
        let roundTripped = try JSONDecoder().decode(PeerRememberedOrigin.self, from: JSONEncoder().encode(full))
        try peerExpectEqual(roundTripped, full)
    }

    test("DisplayWorkspaceStore 同组兄弟共享槽位同步（永不抹除）、savePhysicalTopology 补种与保护键裁剪") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-origins-sync-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let macId = "mac-sync"
        let winId = "win-sync"
        let topo = PhysicalTopologyConfig(
            revision: 5,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-main",
                    endpointKeys: ["\(macId)|mac-port", "\(winId)|win-port"],
                    activePortId: "p-win",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-port", confirmed: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-port", confirmed: true),
                    ]
                ),
            ]
        )

        let store = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace.json"))
        // 1) 同组兄弟保留并中心对齐同步，绝不抹除
        store.saveRememberedDisplayOrigins([
            "\(winId)#win-port": PeerRememberedOrigin(xMm: -594.3, yMm: 495.2, updatedAtMs: 100, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 90),
            "\(macId)#mac-port": PeerRememberedOrigin(xMm: -598.5, yMm: 494.1, updatedAtMs: 90, widthMm: 340.8, heightMm: 598.4, rotationDegrees: 270),
        ])
        let winDisp = UnifiedDisplayPlacement(
            hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-port",
            pnpId: "XMI27B3", serialNumber: 0, name: "竖屏", isBuiltin: false, isPrimary: true,
            rotationDegrees: 90, widthMm: 336.0, heightMm: 597.0, logicalW: 2160, logicalH: 3840,
            xMm: -594.3, yMm: 495.2
        )
        let fineLayout = UnifiedWorkspaceLayout(updatedAtMs: 150, updatedByHostId: winId, displays: [winDisp], physicalTopology: topo)
        store.saveUnifiedLayout(fineLayout)
        try peerExpect(store.rememberedDisplayOrigins["\(macId)#mac-port"] != nil, "必须保留同组兄弟权威缓存")

        // 2) updatedAtMs <= 0 且坐标未变：不得伪造 currentEpochMs()，应保留原 updatedAtMs=150
        let uncalibratedLayout = UnifiedWorkspaceLayout(updatedAtMs: 0, updatedByHostId: winId, displays: [winDisp], physicalTopology: topo)
        store.saveUnifiedLayout(uncalibratedLayout)
        try peerExpectEqual(store.rememberedDisplayOrigins["\(winId)#win-port"]?.updatedAtMs, 150)

        // 3) 活跃端权威位移 > 1.0mm：绝不抹除兄弟缓存，而是中心对齐同步至共享物理槽位、强制同步旋转角并对齐物理尺寸奇偶性
        var movedWin = winDisp
        movedWin.xMm = -584.3 // +10mm
        store.saveUnifiedLayout(UnifiedWorkspaceLayout(updatedAtMs: 200, updatedByHostId: winId, displays: [movedWin], physicalTopology: topo))
        let syncedSib = store.rememberedDisplayOrigins["\(macId)#mac-port"]
        try peerExpect(syncedSib != nil, "权威保存不得抹除非活跃同组兄弟缓存")
        try peerExpectClose(syncedSib?.xMm ?? 0, -586.7, tolerance: 0.1)
        try peerExpectClose(syncedSib?.yMm ?? 0, 494.5, tolerance: 0.1)
        try peerExpectEqual(syncedSib?.widthMm, 340.8)
        try peerExpectEqual(syncedSib?.heightMm, 598.4)
        try peerExpectEqual(syncedSib?.rotationDegrees, 90, "Strict Display Custody: 同组兄弟强制同步共享物理旋转角")
        try peerExpectEqual(syncedSib?.updatedAtMs, 200)

        // 4) 同组兄弟偏差 > 15mm（旧位置 -855.3）：权威保存中心对齐同步并强制同步旋转角而非抹除
        store.saveRememberedDisplayOrigins([
            "\(winId)#win-port": PeerRememberedOrigin(xMm: -594.3, yMm: 495.2, updatedAtMs: 100, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 90),
            "\(macId)#mac-port": PeerRememberedOrigin(xMm: -855.3, yMm: 494.1, updatedAtMs: 90, widthMm: 340.8, heightMm: 598.4, rotationDegrees: 270),
        ])
        store.saveUnifiedLayout(UnifiedWorkspaceLayout(updatedAtMs: 250, updatedByHostId: winId, displays: [winDisp], physicalTopology: topo))
        let syncedFromStale = store.rememberedDisplayOrigins["\(macId)#mac-port"]
        try peerExpect(syncedFromStale != nil, "权威保存应同步而非抹除兄弟缓存")
        try peerExpectClose(syncedFromStale?.xMm ?? 0, -596.7, tolerance: 0.1)
        try peerExpectEqual(syncedFromStale?.rotationDegrees, 90)

        // 5) 不同方向兄弟按中心点同步：强制同步旋转角 0° 并将兄弟物理尺寸从 340x600 转置为 600x340
        let landDisp = UnifiedDisplayPlacement(
            hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-port",
            pnpId: "XMI27B3", serialNumber: 0, name: "横屏", isBuiltin: false, isPrimary: true,
            rotationDegrees: 0, widthMm: 600.0, heightMm: 340.0, logicalW: 3840, logicalH: 2160,
            xMm: 0.0, yMm: 0.0 // center = (300, 170)
        )
        store.saveRememberedDisplayOrigins([
            "\(winId)#win-port": PeerRememberedOrigin(xMm: 0.0, yMm: 0.0, updatedAtMs: 100, widthMm: 600.0, heightMm: 340.0, rotationDegrees: 0),
            "\(macId)#mac-port": PeerRememberedOrigin(xMm: 130.0, yMm: -130.0, updatedAtMs: 90, widthMm: 340.0, heightMm: 600.0, rotationDegrees: 90), // center = (300, 170)
        ])
        store.saveUnifiedLayout(UnifiedWorkspaceLayout(updatedAtMs: 260, updatedByHostId: winId, displays: [landDisp], physicalTopology: topo))
        let rotatedSib = store.rememberedDisplayOrigins["\(macId)#mac-port"]
        try peerExpect(rotatedSib != nil, "旋转兄弟中心一致时必须保留")
        try peerExpectClose(rotatedSib?.xMm ?? 0, 0.0, tolerance: 0.1)
        try peerExpectClose(rotatedSib?.yMm ?? 0, 0.0, tolerance: 0.1)
        try peerExpectEqual(rotatedSib?.widthMm, 600.0)
        try peerExpectEqual(rotatedSib?.heightMm, 340.0)
        try peerExpectEqual(rotatedSib?.rotationDegrees, 0)

        // 6) savePhysicalTopology 保存新合组时绝不抹除已有端点缓存，且若一端缺失则同步补种，且不修改活跃条目时间戳
        let store2 = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace_2.json"))
        store2.saveUnifiedLayout(UnifiedWorkspaceLayout(updatedAtMs: 300, updatedByHostId: winId, displays: [winDisp], physicalTopology: nil))
        store2.savePhysicalTopology(topo)
        try peerExpect(store2.rememberedDisplayOrigins["\(macId)#mac-port"] != nil, "savePhysicalTopology 应为缺失兄弟补种共享槽位")
        try peerExpectClose(store2.rememberedDisplayOrigins["\(macId)#mac-port"]?.xMm ?? 0, -594.3, tolerance: 0.1)
        try peerExpectEqual(store2.rememberedDisplayOrigins["\(winId)#win-port"]?.updatedAtMs, 300, "savePhysicalTopology 不得改动活跃条目时间戳")

        // 7) 超过 32 条上限时，即使活跃屏 updatedAtMs 为 0 也应优先保留活跃 key 及其同组兄弟 key
        let store3 = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace_3.json"))
        var many: [String: PeerRememberedOrigin] = [:]
        for i in 0..<35 {
            many["old#d\(i)"] = PeerRememberedOrigin(xMm: Double(i), yMm: 0.0, updatedAtMs: Int64(1000 + i))
        }
        store3.saveRememberedDisplayOrigins(many)
        let activeZeroTs = UnifiedDisplayPlacement(
            hostId: "active", hostOs: "macos", hostName: "Mac", displayKey: "main",
            pnpId: "APPA04E", serialNumber: 1, name: "Main", isBuiltin: true, isPrimary: true,
            rotationDegrees: 0, widthMm: 300.0, heightMm: 200.0, logicalW: 1500, logicalH: 1000,
            xMm: 0.0, yMm: 0.0
        )
        store3.saveUnifiedLayout(UnifiedWorkspaceLayout(updatedAtMs: 0, updatedByHostId: "active", displays: [activeZeroTs], physicalTopology: nil))
        try peerExpectEqual(store3.rememberedDisplayOrigins.count, DisplayWorkspaceStore.maxRememberedOriginEntries)
        try peerExpect(store3.rememberedDisplayOrigins["active#main"] != nil, "裁剪时必须优先保留当前活跃屏")
    }

    test("两步切源 (liveSib == nil) 自愈、方向守卫与 updateLocalClusterFromOsChange 同组恢复") {
        let macId = "mac-2s"
        let winId = "win-2s"
        let topo = PhysicalTopologyConfig(
            revision: 8,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-shared",
                    endpointKeys: ["\(macId)|mac-shared", "\(winId)|win-shared"],
                    activePortId: "p-win",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-shared", confirmed: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-shared", confirmed: true),
                    ]
                ),
            ]
        )

        func makeDesc(_ key: String, w: Double, h: Double, mmW: Double, mmH: Double, rot: Int, primary: Bool) -> PeerDisplayDescriptor {
            PeerDisplayDescriptor(
                displayKey: key, name: key, pnpId: "XMI27B3", serialNumber: 0,
                boundsX: 0, boundsY: 0, boundsW: w, boundsH: h,
                pixelWidth: Int(w), pixelHeight: Int(h), scaleFactor: 1.5, rotationDegrees: rot,
                orientedWidthMm: mmW, orientedHeightMm: mmH,
                isActive: true, isBuiltin: false, isPrimary: primary,
                isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
            )
        }

        // 1) 两步切源：旧端点先失活 (existingLayout 不含 win-shared，即 liveSib == nil)
        //    mac-shared 旧记忆 (-855.3, t=100) + 更新的同组兄弟 win-shared (-598.5, t=200) -> 应中心对齐回到 -599.2
        let recordsNewerSib: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-shared": PeerRememberedOrigin(xMm: -855.3, yMm: 500.0, updatedAtMs: 100, widthMm: 598.4, heightMm: 340.8),
            "\(winId)#win-shared": PeerRememberedOrigin(xMm: -598.5, yMm: 495.2, updatedAtMs: 200, widthMm: 597.0, heightMm: 336.0),
        ]
        let macSharedTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1,
            displays: [makeDesc("mac-shared", w: 1920, h: 1080, mmW: 598.4, mmH: 340.8, rot: 0, primary: true)]
        )
        let twoStep = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macSharedTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 300,
            rememberedOriginRecords: recordsNewerSib,
            physicalTopology: topo
        )
        let restored = twoStep.displays.first!
        try peerExpectClose(restored.xMm, -599.2, tolerance: 0.2, "两步切源应选用更新兄弟并中心对齐，不得回到脏值 -855.3")
        try peerExpectClose(restored.yMm, 492.8, tolerance: 0.2)

        // 2) 若偏差 <= 15mm，即使兄弟时间戳更新也应保留自身精细校准
        let fineRecords: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-shared": PeerRememberedOrigin(xMm: -594.3, yMm: 495.2, updatedAtMs: 100, widthMm: 336.0, heightMm: 597.0),
            "\(winId)#win-shared": PeerRememberedOrigin(xMm: -598.5, yMm: 494.1, updatedAtMs: 200, widthMm: 340.8, heightMm: 598.4),
        ]
        let macPortTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1,
            displays: [makeDesc("mac-shared", w: 1440, h: 2560, mmW: 336.0, mmH: 597.0, rot: 90, primary: true)]
        )
        let preserved = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macPortTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 300,
            rememberedOriginRecords: fineRecords,
            physicalTopology: topo
        )
        try peerExpectClose(preserved.displays.first!.xMm, -594.3, tolerance: 0.1, "<=15mm 精细校准不得被更新兄弟覆盖")

        // 3) 若兄弟时间戳更旧，不得覆盖自身记忆
        let olderSibRecords: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-shared": PeerRememberedOrigin(xMm: -855.3, yMm: 500.0, updatedAtMs: 300, widthMm: 598.4, heightMm: 340.8),
            "\(winId)#win-shared": PeerRememberedOrigin(xMm: -598.5, yMm: 495.2, updatedAtMs: 100, widthMm: 597.0, heightMm: 336.0),
        ]
        let keptOwn = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macSharedTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 350,
            rememberedOriginRecords: olderSibRecords,
            physicalTopology: topo
        )
        try peerExpectClose(keptOwn.displays.first!.xMm, -855.3, tolerance: 0.1, "更旧的兄弟记忆不得覆盖自身记录")

        // 4) 跨方向同组兄弟中心对齐兜底：无同方向记忆时按兄弟物理中心对齐，避免退化为 .osInferred
        let mismatchSibRecords: [String: PeerRememberedOrigin] = [
            "\(winId)#win-shared": PeerRememberedOrigin(xMm: -999.0, yMm: 123.0, updatedAtMs: 400, widthMm: 336.0, heightMm: 597.0),
        ]
        let alignedCrossOrientation = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macSharedTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 450,
            rememberedOriginRecords: mismatchSibRecords,
            physicalTopology: topo
        )
        // win-shared center = (-999 + 168, 123 + 298.5) = (-831.0, 421.5); macSharedTopo = 598.4 x 340.8 -> (-1130.2, 251.1)
        try peerExpectClose(alignedCrossOrientation.displays.first!.xMm, -1130.2, tolerance: 0.2, "跨方向同组兄弟应中心对齐而非退化为 osInferred")
        try peerExpectClose(alignedCrossOrientation.displays.first!.yMm, 251.1, tolerance: 0.2)

        // 5) updateLocalClusterFromOsChange 必须透传 existingDisplays 与 physicalTopology 以从同组实时兄弟恢复
        //    （此处刻意仅提供陈旧 ownRem 且不提供 remSib，严格证明恢复来自 liveSib = existingDisplays + physicalTopology）
        var topoMacActive = topo
        topoMacActive.mergedGroups[0].activePortId = "p-mac"
        let existingWithWin = UnifiedWorkspaceLayout(
            updatedAtMs: 500,
            updatedByHostId: winId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-shared",
                    pnpId: "XMI27B3", serialNumber: 0, name: "横屏", isBuiltin: false, isPrimary: true,
                    rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160,
                    xMm: -598.5, yMm: 495.2
                ),
            ],
            physicalTopology: topoMacActive
        )
        let staleOwnOnly: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-shared": PeerRememberedOrigin(xMm: -855.3, yMm: 500.0, updatedAtMs: 500, widthMm: 598.4, heightMm: 340.8),
        ]
        let afterOsChange = PeerLayoutEngine.updateLocalClusterFromOsChange(
            existingLayout: existingWithWin,
            localTopology: macSharedTopo,
            peerTopology: nil,
            updatedAtMs: 600,
            rememberedOriginRecords: staleOwnOnly,
            physicalTopology: topoMacActive
        )
        guard let osRestored = afterOsChange.displays.first(where: { $0.hostId == macId && $0.displayKey == "mac-shared" }) else {
            throw PeerTestError(description: "updateLocalClusterFromOsChange 后应保留已激活的 mac-shared")
        }
        try peerExpectClose(osRestored.xMm, -599.2, tolerance: 0.2, "updateLocalClusterFromOsChange 应借助 existingDisplays 与 physicalTopology 恢复同组坐标")
        try peerExpectClose(osRestored.yMm, 492.8, tolerance: 0.2)
    }

    test("单根锚点屏 + 蓝缝连通图下游子树平移：三明治拓扑解耦与 OS 闭隙投影联动") {
        let macL = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-l",
            name: "Mac 竖屏", isPrimary: false, rotationDegrees: 270,
            widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560,
            xMm: -336.0, yMm: 0.0
        )
        let winM = UnifiedDisplayPlacement(
            hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-m",
            name: "Win 横屏", isPrimary: true, rotationDegrees: 0,
            widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: 0.0, yMm: 130.0
        )
        let macR = UnifiedDisplayPlacement(
            hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-r",
            name: "Mac 内置屏", isBuiltin: true, isPrimary: true, rotationDegrees: 0,
            widthMm: 345.0, heightMm: 223.0, logicalW: 1512, logicalH: 982,
            xMm: 597.0, yMm: 243.0
        )
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 12000,
            updatedByHostId: "win-1",
            displays: [macL, winM, macR]
        )
        let res = PeerLayoutEngine.resolveAllWorkspaceSeams(layout: layout, localTopology: nil, peerTopology: nil)
        try peerExpectEqual(res.seams.count, 2, "sandwich topology should have exactly 2 seams")
        let e1 = res.seams.first {
            ($0.anchorDisplayKey == "mac-l" && $0.targetDisplayKey == "win-m")
                || ($0.anchorDisplayKey == "win-m" && $0.targetDisplayKey == "mac-l")
        }!
        let e2 = res.seams.first {
            ($0.anchorDisplayKey == "win-m" && $0.targetDisplayKey == "mac-r")
                || ($0.anchorDisplayKey == "mac-r" && $0.targetDisplayKey == "win-m")
        }!

        // 1) Win 发起（root = M）：拖 e1 仅动 L；拖 e2 仅动 R；resolveFixedIsA 与实际移动方向 100% 一致
        let winE1Resolved = PeerLayoutEngine.resolveSeamFixedAndMovingSubtree(layout: layout, seam: e1, anchorHostId: "win-1")!
        try peerExpectEqual(layout.displays[winE1Resolved.rootIdx].displayKey, "win-m")
        try peerExpectEqual(layout.displays[winE1Resolved.fixedIdx].displayKey, "win-m")
        try peerExpectEqual(layout.displays[winE1Resolved.movingIdx].displayKey, "mac-l")
        try peerExpectEqual(winE1Resolved.fixedIsA, PeerLayoutEngine.resolveFixedIsA(layout: layout, seam: e1, anchorHostId: "win-1"))

        let afterWinE1 = PeerLayoutEngine.applySeamTangentDelta(layout: layout, seamId: e1.seamId, deltaMm: 40.0, anchorHostId: "win-1")
        try peerExpectClose(afterWinE1.displays.first { $0.displayKey == "mac-l" }!.yMm, 40.0, tolerance: 0.05)
        try peerExpectClose(afterWinE1.displays.first { $0.displayKey == "win-m" }!.yMm, 130.0, tolerance: 0.05)
        try peerExpectClose(afterWinE1.displays.first { $0.displayKey == "mac-r" }!.yMm, 243.0, tolerance: 0.05)

        let winE2Resolved = PeerLayoutEngine.resolveSeamFixedAndMovingSubtree(layout: layout, seam: e2, anchorHostId: "win-1")!
        try peerExpectEqual(layout.displays[winE2Resolved.fixedIdx].displayKey, "win-m")
        try peerExpectEqual(layout.displays[winE2Resolved.movingIdx].displayKey, "mac-r")
        try peerExpectEqual(winE2Resolved.fixedIsA, PeerLayoutEngine.resolveFixedIsA(layout: layout, seam: e2, anchorHostId: "win-1"))

        let afterWinE2 = PeerLayoutEngine.applySeamTangentDelta(layout: layout, seamId: e2.seamId, deltaMm: -35.0, anchorHostId: "win-1")
        try peerExpectClose(afterWinE2.displays.first { $0.displayKey == "mac-l" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterWinE2.displays.first { $0.displayKey == "win-m" }!.yMm, 130.0, tolerance: 0.05)
        try peerExpectClose(afterWinE2.displays.first { $0.displayKey == "mac-r" }!.yMm, 208.0, tolerance: 0.05)

        // 2) Mac 发起（root = R）：拖 e2 动 {M, L} 且保持 e1 相对偏移；随后在结果上拖 e1 仅动 L 且保持 e2 对齐不变
        let origE1Offset = winM.yMm - macL.yMm
        let macE2Resolved = PeerLayoutEngine.resolveSeamFixedAndMovingSubtree(layout: layout, seam: e2, anchorHostId: "mac-1")!
        try peerExpectEqual(layout.displays[macE2Resolved.rootIdx].displayKey, "mac-r")
        try peerExpectEqual(layout.displays[macE2Resolved.fixedIdx].displayKey, "mac-r")
        try peerExpectEqual(layout.displays[macE2Resolved.movingIdx].displayKey, "win-m")
        try peerExpectEqual(macE2Resolved.fixedIsA, PeerLayoutEngine.resolveFixedIsA(layout: layout, seam: e2, anchorHostId: "mac-1"))

        let afterMacE2 = PeerLayoutEngine.applySeamTangentDelta(layout: layout, seamId: e2.seamId, deltaMm: 30.0, anchorHostId: "mac-1")
        let macLAfterE2 = afterMacE2.displays.first { $0.displayKey == "mac-l" }!
        let winMAfterE2 = afterMacE2.displays.first { $0.displayKey == "win-m" }!
        let macRAfterE2 = afterMacE2.displays.first { $0.displayKey == "mac-r" }!
        try peerExpectClose(macRAfterE2.yMm, 243.0, tolerance: 0.05)
        try peerExpectClose(winMAfterE2.yMm, 160.0, tolerance: 0.05)
        try peerExpectClose(macLAfterE2.yMm, 30.0, tolerance: 0.05)
        try peerExpectClose(winMAfterE2.yMm - macLAfterE2.yMm, origE1Offset, tolerance: 0.01)

        let alignedE2Offset = macRAfterE2.yMm - winMAfterE2.yMm
        let macE1Resolved = PeerLayoutEngine.resolveSeamFixedAndMovingSubtree(layout: afterMacE2, seam: e1, anchorHostId: "mac-1")!
        try peerExpectEqual(afterMacE2.displays[macE1Resolved.fixedIdx].displayKey, "win-m")
        try peerExpectEqual(afterMacE2.displays[macE1Resolved.movingIdx].displayKey, "mac-l")
        try peerExpectEqual(macE1Resolved.fixedIsA, PeerLayoutEngine.resolveFixedIsA(layout: afterMacE2, seam: e1, anchorHostId: "mac-1"))

        let afterMacE1 = PeerLayoutEngine.applySeamTangentDelta(layout: afterMacE2, seamId: e1.seamId, deltaMm: -50.0, anchorHostId: "mac-1")
        let macLAfterE1 = afterMacE1.displays.first { $0.displayKey == "mac-l" }!
        let winMAfterE1 = afterMacE1.displays.first { $0.displayKey == "win-m" }!
        let macRAfterE1 = afterMacE1.displays.first { $0.displayKey == "mac-r" }!
        try peerExpectClose(macLAfterE1.yMm, -20.0, tolerance: 0.05)
        try peerExpectClose(winMAfterE1.yMm, 160.0, tolerance: 0.05)
        try peerExpectClose(macRAfterE1.yMm, 243.0, tolerance: 0.05)
        try peerExpectClose(macRAfterE1.yMm - winMAfterE1.yMm, alignedE2Offset, tolerance: 0.01, "e2 alignment must stay intact when dragging e1")

        // 3) 独立平移 L 后，Mac 同机两屏闭隙 OS 投影随 L 平移发生预期更新
        let macSizes: [String: CGSize] = [
            "mac-l": CGSize(width: 1440, height: 2560),
            "mac-r": CGSize(width: 1512, height: 982),
        ]
        let projBefore = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: afterMacE2,
            hostId: "mac-1",
            localDisplaySizes: macSizes,
            primaryDisplayKey: "mac-r"
        )
        let projAfter = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: afterMacE1,
            hostId: "mac-1",
            localDisplaySizes: macSizes,
            primaryDisplayKey: "mac-r"
        )
        let lBefore = projBefore.first { $0.displayKey == "mac-l" }!
        let lAfter = projAfter.first { $0.displayKey == "mac-l" }!
        let rAfter = projAfter.first { $0.displayKey == "mac-r" }!
        try peerExpectEqual(rAfter.osX, 0)
        try peerExpectEqual(rAfter.osY, 0)
        try peerExpectEqual(lAfter.osX, -1440)
        try peerExpect(lAfter.osY < lBefore.osY, "shifting L upward by -50mm must move projected OS Y upward (\(lAfter.osY) vs \(lBefore.osY))")
    }

    test("单根锚点屏 + 蓝缝连通图：同侧多屏链与 2x2 田字格环路隔离") {
        // 1) 同侧多屏链：Win1 —[e1]— Win2(Win主屏) —[e2]— Mac1(Mac主屏) —[e3]— Mac2
        let chainLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 13000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-1", name: "Win1", isPrimary: false, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: -500, yMm: 0),
                UnifiedDisplayPlacement(hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "win-2", name: "Win2", isPrimary: true, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-1", name: "Mac1", isPrimary: true, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 500, yMm: 0),
                UnifiedDisplayPlacement(hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-2", name: "Mac2", isPrimary: false, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 1000, yMm: 0),
            ]
        )
        let chainRes = PeerLayoutEngine.resolveAllWorkspaceSeams(layout: chainLayout, localTopology: nil, peerTopology: nil)
        func findSeam(_ seams: [WorkspaceSeamDescriptor], _ k1: String, _ k2: String) -> WorkspaceSeamDescriptor {
            seams.first {
                ($0.anchorDisplayKey == k1 && $0.targetDisplayKey == k2)
                    || ($0.anchorDisplayKey == k2 && $0.targetDisplayKey == k1)
            }!
        }
        let ce1 = findSeam(chainRes.seams, "win-1", "win-2")
        let ce2 = findSeam(chainRes.seams, "win-2", "mac-1")
        let ce3 = findSeam(chainRes.seams, "mac-1", "mac-2")

        let afterChainE2 = PeerLayoutEngine.applySeamTangentDelta(layout: chainLayout, seamId: ce2.seamId, deltaMm: 40.0, anchorHostId: "mac-1")
        try peerExpectClose(afterChainE2.displays.first { $0.displayKey == "win-1" }!.yMm, 40.0, tolerance: 0.05)
        try peerExpectClose(afterChainE2.displays.first { $0.displayKey == "win-2" }!.yMm, 40.0, tolerance: 0.05)
        try peerExpectClose(afterChainE2.displays.first { $0.displayKey == "mac-1" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE2.displays.first { $0.displayKey == "mac-2" }!.yMm, 0.0, tolerance: 0.05)

        let afterChainE1 = PeerLayoutEngine.applySeamTangentDelta(layout: chainLayout, seamId: ce1.seamId, deltaMm: -25.0, anchorHostId: "mac-1")
        try peerExpectClose(afterChainE1.displays.first { $0.displayKey == "win-1" }!.yMm, -25.0, tolerance: 0.05)
        try peerExpectClose(afterChainE1.displays.first { $0.displayKey == "win-2" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE1.displays.first { $0.displayKey == "mac-1" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE1.displays.first { $0.displayKey == "mac-2" }!.yMm, 0.0, tolerance: 0.05)

        let afterChainE3 = PeerLayoutEngine.applySeamTangentDelta(layout: chainLayout, seamId: ce3.seamId, deltaMm: 30.0, anchorHostId: "mac-1")
        try peerExpectClose(afterChainE3.displays.first { $0.displayKey == "win-1" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE3.displays.first { $0.displayKey == "win-2" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE3.displays.first { $0.displayKey == "mac-1" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterChainE3.displays.first { $0.displayKey == "mac-2" }!.yMm, 30.0, tolerance: 0.05)

        // 2) 2x2 田字格环路：A(root) — B / C — D，拖 (A, B) 时 D 经 A — C — D 留在 anchoredSet，仅 B 移动
        let gridLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 14000,
            updatedByHostId: "mac-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "A", name: "A", isPrimary: true, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "B", name: "B", isPrimary: true, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 500, yMm: 0),
                UnifiedDisplayPlacement(hostId: "mac-1", hostOs: "macos", hostName: "Mac", displayKey: "C", name: "C", isPrimary: false, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 0, yMm: 300),
                UnifiedDisplayPlacement(hostId: "win-1", hostOs: "windows", hostName: "Win", displayKey: "D", name: "D", isPrimary: false, widthMm: 500, heightMm: 300, logicalW: 2000, logicalH: 1200, xMm: 500, yMm: 300),
            ]
        )
        let gridRes = PeerLayoutEngine.resolveAllWorkspaceSeams(layout: gridLayout, localTopology: nil, peerTopology: nil)
        let abSeam = findSeam(gridRes.seams, "A", "B")
        let abResolved = PeerLayoutEngine.resolveSeamFixedAndMovingSubtree(layout: gridLayout, seam: abSeam, anchorHostId: "mac-1")!
        try peerExpectEqual(abResolved.movingSubtree.count, 1, "cycle loop must keep D anchored via A-C-D")
        try peerExpectEqual(gridLayout.displays[abResolved.movingIdx].displayKey, "B")

        let afterAB = PeerLayoutEngine.applySeamTangentDelta(layout: gridLayout, seamId: abSeam.seamId, deltaMm: -40.0, anchorHostId: "mac-1")
        try peerExpectClose(afterAB.displays.first { $0.displayKey == "A" }!.yMm, 0.0, tolerance: 0.05)
        try peerExpectClose(afterAB.displays.first { $0.displayKey == "B" }!.yMm, -40.0, tolerance: 0.05)
        try peerExpectClose(afterAB.displays.first { $0.displayKey == "C" }!.yMm, 300.0, tolerance: 0.05)
        try peerExpectClose(afterAB.displays.first { $0.displayKey == "D" }!.yMm, 300.0, tolerance: 0.05, "D must remain fixed via A-C-D path")
    }

    // 49. Loop 3: Real-World Ratchet Regression (RedMi Portrait 90° <-> 0° Collapse + Mid-Sequence 0x11 Overwrite)
    test("Loop 3 实机棘轮回归：RedMi竖屏 (5.0, 574.4, 340.2x599.3, 90°) <-> 三屏塌缩 (598.4x340.7, 0°) 本地与对端双路径零漂移") {
        let macId = "mac-ratchet"
        let winId = "win-ratchet"
        let portraitKey = "REDMI-PORTRAIT"
        let landKey = "REDMI-LAND"
        let builtinKey = "MAC-BUILTIN"

        let canonicalOrigins: [String: PeerRememberedOrigin] = [
            "\(macId)#\(portraitKey)": PeerRememberedOrigin(
                xMm: 5.0, yMm: 574.4, updatedAtMs: 10_000,
                widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90,
                logicalWidth: 1440, logicalHeight: 2560
            ),
            "\(macId)#\(landKey)": PeerRememberedOrigin(
                xMm: 345.2, yMm: 700.0, updatedAtMs: 10_000,
                widthMm: 598.4, heightMm: 340.7, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440
            ),
            "\(macId)#\(builtinKey)": PeerRememberedOrigin(
                xMm: 943.6, yMm: 840.0, updatedAtMs: 10_000,
                widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0,
                logicalWidth: 1512, logicalHeight: 982
            ),
            "\(winId)#\(portraitKey)": PeerRememberedOrigin(
                xMm: 5.0, yMm: 574.4, updatedAtMs: 10_000,
                widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90,
                logicalWidth: 1440, logicalHeight: 2560
            ),
            "\(winId)#\(landKey)": PeerRememberedOrigin(
                xMm: 345.2, yMm: 700.0, updatedAtMs: 10_000,
                widthMm: 598.4, heightMm: 340.7, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440
            ),
        ]

        func makeHostTopo(hostId: String, os: String, portraitCollapsed: Bool, includeBuiltin: Bool) -> PeerHostTopology {
            var displays: [PeerDisplayDescriptor] = [
                PeerDisplayDescriptor(
                    displayKey: portraitKey, name: "RedMi竖屏", pnpId: "XMI27B3", serialNumber: 101,
                    boundsX: portraitCollapsed ? -1920 : -1440, boundsY: 0,
                    boundsW: portraitCollapsed ? 1920 : 1440, boundsH: portraitCollapsed ? 1080 : 2560,
                    pixelWidth: portraitCollapsed ? 1920 : 1440, pixelHeight: portraitCollapsed ? 1080 : 2560,
                    scaleFactor: 1.0,
                    rotationDegrees: portraitCollapsed ? 0 : 90,
                    orientedWidthMm: portraitCollapsed ? 598.4 : 340.2,
                    orientedHeightMm: portraitCollapsed ? 340.7 : 599.3,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: landKey, name: "RedMi横屏", pnpId: "XMI27B3", serialNumber: 102,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    pixelWidth: 2560, pixelHeight: 1440, scaleFactor: 1.0,
                    rotationDegrees: 0, orientedWidthMm: 598.4, orientedHeightMm: 340.7,
                    isActive: true, isBuiltin: false, isPrimary: !includeBuiltin,
                    isSmartMonitor: true, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
            if includeBuiltin {
                displays.append(PeerDisplayDescriptor(
                    displayKey: builtinKey, name: "MacBook", pnpId: "APPA04E", serialNumber: 103,
                    boundsX: 2560, boundsY: 200, boundsW: 1512, boundsH: 982,
                    pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
                    rotationDegrees: 0, orientedWidthMm: 302.0, orientedHeightMm: 196.0,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ))
            }
            return PeerHostTopology(
                hostId: hostId, hostName: hostId, os: os,
                activeDisplayCount: displays.count, displays: displays
            )
        }

        // A) Local-display survival path: multi-round 90° -> 0° -> mid-sequence 0x11 poisoned existing -> 90°
        var localExisting: UnifiedWorkspaceLayout? = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: makeHostTopo(hostId: macId, os: "macos", portraitCollapsed: false, includeBuiltin: true),
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 10_100,
            rememberedOriginRecords: canonicalOrigins
        )
        let initLocalP = localExisting!.displays.first { $0.displayKey == portraitKey }!
        try peerExpectClose(initLocalP.xMm, 5.0, tolerance: 0.001)
        try peerExpectClose(initLocalP.yMm, 574.4, tolerance: 0.001)

        for round in 1...4 {
            // Collapse to 0° (598.4 x 340.7) while ALL local displays survive in existing
            let collapsed = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: localExisting,
                localTopology: makeHostTopo(hostId: macId, os: "macos", portraitCollapsed: true, includeBuiltin: true),
                peerTopology: nil,
                updatedByHostId: macId,
                updatedAtMs: Int64(11_000 + round * 100),
                rememberedOriginRecords: canonicalOrigins
            )
            let pCollapsed = collapsed.displays.first { $0.displayKey == portraitKey }!
            try peerExpectClose(pCollapsed.xMm, -124.1, tolerance: 0.001, "Round \(round) local collapse xMm 必须精确为 -124.1")
            try peerExpectClose(pCollapsed.yMm, 703.7, tolerance: 0.001, "Round \(round) local collapse yMm 必须精确为 703.7")

            // Simulate mid-sequence 0x11 poisoning existing with drifted coordinates (-124.1, 644.3) or (134.1, 445.1)
            var poisoned = collapsed
            if let idx = poisoned.displays.firstIndex(where: { $0.displayKey == portraitKey }) {
                poisoned.displays[idx].xMm = (round % 2 == 1) ? -124.1 : 134.1
                poisoned.displays[idx].yMm = (round % 2 == 1) ? 644.3 : 445.1
            }

            // Recovery back to 90° (340.2 x 599.3) while ALL local displays survive in poisoned existing
            let recovered = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: poisoned,
                localTopology: makeHostTopo(hostId: macId, os: "macos", portraitCollapsed: false, includeBuiltin: true),
                peerTopology: nil,
                updatedByHostId: macId,
                updatedAtMs: Int64(11_050 + round * 100),
                rememberedOriginRecords: canonicalOrigins
            )
            let pRecovered = recovered.displays.first { $0.displayKey == portraitKey }!
            try peerExpectClose(pRecovered.xMm, 5.0, tolerance: 0.001, "Round \(round) local recovery xMm 必须 0.0mm 误差回到 5.0")
            try peerExpectClose(pRecovered.yMm, 574.4, tolerance: 0.001, "Round \(round) local recovery yMm 必须 0.0mm 误差回到 574.4")
            localExisting = recovered
        }

        // B) Peer-display survival path: peer RedMi portrait survives in existing across collapse/poison/recovery
        let macBuiltinOnly = PeerHostTopology(
            hostId: macId, hostName: macId, os: "macos", activeDisplayCount: 1,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: builtinKey, name: "MacBook", pnpId: "APPA04E", serialNumber: 103,
                    boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
                    pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
                    rotationDegrees: 0, orientedWidthMm: 302.0, orientedHeightMm: 196.0,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )
        var peerExisting: UnifiedWorkspaceLayout? = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: macBuiltinOnly,
            peerTopology: makeHostTopo(hostId: winId, os: "windows", portraitCollapsed: false, includeBuiltin: false),
            updatedByHostId: macId,
            updatedAtMs: 20_000,
            rememberedOriginRecords: canonicalOrigins
        )
        for round in 1...4 {
            let collapsed = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: peerExisting,
                localTopology: macBuiltinOnly,
                peerTopology: makeHostTopo(hostId: winId, os: "windows", portraitCollapsed: true, includeBuiltin: false),
                updatedByHostId: macId,
                updatedAtMs: Int64(21_000 + round * 100),
                rememberedOriginRecords: canonicalOrigins
            )
            let pCollapsed = collapsed.displays.first { $0.hostId == winId && $0.displayKey == portraitKey }!
            try peerExpectClose(pCollapsed.xMm, -124.1, tolerance: 0.001, "Round \(round) peer collapse xMm 必须精确为 -124.1")
            try peerExpectClose(pCollapsed.yMm, 703.7, tolerance: 0.001, "Round \(round) peer collapse yMm 必须精确为 703.7")

            var poisoned = collapsed
            if let idx = poisoned.displays.firstIndex(where: { $0.hostId == winId && $0.displayKey == portraitKey }) {
                poisoned.displays[idx].xMm = -124.1
                poisoned.displays[idx].yMm = 644.3
            }

            let recovered = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: poisoned,
                localTopology: macBuiltinOnly,
                peerTopology: makeHostTopo(hostId: winId, os: "windows", portraitCollapsed: false, includeBuiltin: false),
                updatedByHostId: macId,
                updatedAtMs: Int64(21_050 + round * 100),
                rememberedOriginRecords: canonicalOrigins
            )
            let pRecovered = recovered.displays.first { $0.hostId == winId && $0.displayKey == portraitKey }!
            try peerExpectClose(pRecovered.xMm, 5.0, tolerance: 0.001, "Round \(round) peer recovery xMm 必须 0.0mm 误差回到 5.0")
            try peerExpectClose(pRecovered.yMm, 574.4, tolerance: 0.001, "Round \(round) peer recovery yMm 必须 0.0mm 误差回到 574.4")
            peerExisting = recovered
        }
    }

    // 50. Loop 3 B2: Sizeless Legacy Sibling Must Never Pretend sameOrientation == true or Pollute ownRem
    test("Loop 3 B2：无尺寸旧兄弟 #UID4354 不得冒充同方向覆盖 ownRem，且三档优先级 bestSame > bestCrossWithSize > bestSizeless") {
        let macId = "mac-sizeless"
        let winId = "win-sizeless"
        let topo = PhysicalTopologyConfig(
            revision: 5,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-portrait",
                    endpointKeys: [
                        "\(macId)|MAC-PORTRAIT",
                        "\(winId)|UID4354",
                        "\(winId)|WIN-LAND-SIZED",
                    ],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|MAC-PORTRAIT", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|UID4354", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let portraitItem = UnifiedDisplayPlacement(
            hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "MAC-PORTRAIT",
            name: "RedMi竖屏", rotationDegrees: 90,
            widthMm: 340.2, heightMm: 599.3, logicalW: 1440, logicalH: 2560,
            xMm: 0, yMm: 0
        )
        let transientLandscapeItem = UnifiedDisplayPlacement(
            hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "MAC-PORTRAIT",
            name: "RedMi竖屏", rotationDegrees: 0,
            widthMm: 598.4, heightMm: 340.7, logicalW: 1920, logicalH: 1080,
            xMm: 0, yMm: 0
        )

        // 1) ownRem (valid size 340.2x599.3 @ 90°, t=1000) vs newer sizeless legacy sibling #UID4354 (t=2000)
        let recordsWithSizelessSib: [String: PeerRememberedOrigin] = [
            "\(macId)#MAC-PORTRAIT": PeerRememberedOrigin(
                xMm: 5.0, yMm: 574.4, updatedAtMs: 1000,
                widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90
            ),
            "\(winId)#UID4354": PeerRememberedOrigin(
                xMm: -888.0, yMm: 999.0, updatedAtMs: 2000,
                widthMm: nil, heightMm: nil
            ),
        ]
        let originPortrait = PeerLayoutEngine.resolveReturningOrigin(
            for: portraitItem,
            existingDisplays: [],
            rememberedOriginRecords: recordsWithSizelessSib,
            physicalTopology: topo
        )
        try peerExpectClose(Double(originPortrait?.x ?? 0), 5.0, tolerance: 0.001, "无尺寸兄弟不得污染同向 ownRem")
        try peerExpectClose(Double(originPortrait?.y ?? 0), 574.4, tolerance: 0.001)

        let originTransient = PeerLayoutEngine.resolveReturningOrigin(
            for: transientLandscapeItem,
            existingDisplays: [],
            rememberedOriginRecords: recordsWithSizelessSib,
            physicalTopology: topo
        )
        try peerExpectClose(Double(originTransient?.x ?? 0), -124.1, tolerance: 0.001, "瞬态异向帧也不得被无尺寸兄弟劫持，应无状态居中 ownRem")
        try peerExpectClose(Double(originTransient?.y ?? 0), 703.7, tolerance: 0.001)

        // 2) Without ownRem: bestCrossWithSize (older t=1500) beats bestSizeless (newer t=3000)
        let recordsNoOwn: [String: PeerRememberedOrigin] = [
            "\(winId)#UID4354": PeerRememberedOrigin(xMm: -888.0, yMm: 999.0, updatedAtMs: 3000, widthMm: nil, heightMm: nil),
            "\(winId)#WIN-LAND-SIZED": PeerRememberedOrigin(xMm: 0.0, yMm: 500.0, updatedAtMs: 1500, widthMm: 598.4, heightMm: 340.7),
        ]
        let crossAligned = PeerLayoutEngine.resolveReturningOrigin(
            for: portraitItem,
            existingDisplays: [],
            rememberedOriginRecords: recordsNoOwn,
            physicalTopology: topo
        )
        // center of WIN-LAND-SIZED = (299.2, 670.35), portrait 340.2x599.3 -> (129.1, 370.7)
        try peerExpectClose(Double(crossAligned?.x ?? 0), 129.1, tolerance: 0.1, "有尺寸异向兄弟优先级必须高于更新的无尺寸兄弟")
        try peerExpectClose(Double(crossAligned?.y ?? 0), 370.7, tolerance: 0.1)
    }

    // 51. Loop 4: Ghost Key Sanitization in DisplayWorkspaceStore + PeerLayoutEngine + WakeTopologyFreezeGate
    test("Loop 4 幽灵键清洗：DisplayWorkspaceStore 加载/写入剥离全零 UUID 与 EDID，WakeTopologyFreezeGate 3/3 实屏立即放行") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-ghost-clean-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let wsURL = tmpDir.appendingPathComponent("display_workspace.json", isDirectory: false)
        let dirtyJson = """
        {
          "version": 1,
          "rememberedDisplayOrigins": {
            "mac-host#REAL-BUILTIN": {"xMm": 0, "yMm": 0, "updatedAtMs": 1000},
            "mac-host#REAL-EXT-1": {"xMm": 345, "yMm": 0, "updatedAtMs": 1000},
            "mac-host#REAL-EXT-2": {"xMm": -340, "yMm": 10, "updatedAtMs": 1000},
            "mac-host#00000000-0000-0000-0000-000000000000": {"xMm": 100, "yMm": 200, "updatedAtMs": 1000},
            "mac-host#{00000000-0000-0000-0000-000000000000}": {"xMm": 101, "yMm": 201, "updatedAtMs": 1000},
            "mac-host#0000:0000:00000000": {"xMm": 102, "yMm": 202, "updatedAtMs": 1000},
            "no-hash-corrupt": {"xMm": 103, "yMm": 203, "updatedAtMs": 1000}
          },
          "manualDiagonalInches": {
            "REAL-EXT-1": 27.0,
            "00000000-0000-0000-0000-000000000000": 24.0,
            "0000:0000:00000000": 24.0,
            "   ": 22.0
          },
          "unifiedLayout": {
            "v": 2,
            "updatedAtMs": 1000,
            "updatedByHostId": "mac-host",
            "applyToSystem": false,
            "displays": [
              {"hostId": "mac-host", "hostOs": "macos", "hostName": "Mac", "displayKey": "REAL-BUILTIN", "name": "Built-in", "widthMm": 302, "heightMm": 196, "logicalW": 1512, "logicalH": 982, "xMm": 0, "yMm": 0},
              {"hostId": "mac-host", "hostOs": "macos", "hostName": "Mac", "displayKey": "00000000-0000-0000-0000-000000000000", "name": "Ghost", "widthMm": 598, "heightMm": 340, "logicalW": 1920, "logicalH": 1080, "xMm": 100, "yMm": 0}
            ],
            "canonicalOrigins": {
              "mac-host#REAL-BUILTIN": {"xMm": 0, "yMm": 0},
              "mac-host#0000:0000:00000000": {"xMm": 50, "yMm": 50}
            }
          }
        }
        """
        try Data(dirtyJson.utf8).write(to: wsURL, options: .atomic)

        // 1) Loading DisplayWorkspaceStore automatically strips ghost keys in memory AND rewrites cleaned file to disk
        let store = DisplayWorkspaceStore(storageURL: wsURL)
        try peerExpectEqual(store.rememberedDisplayOrigins.count, 3)
        try peerExpectEqual(store.rememberedDisplayOrigins["mac-host#00000000-0000-0000-0000-000000000000"], nil)
        try peerExpectEqual(store.rememberedDisplayOrigins["mac-host#0000:0000:00000000"], nil)
        try peerExpectEqual(store.manualDiagonalInches, ["REAL-EXT-1": 27.0])
        try peerExpectEqual(store.unifiedLayout?.displays.map(\.displayKey), ["REAL-BUILTIN"])
        try peerExpectEqual(store.unifiedLayout?.canonicalOrigins?.keys.sorted(), ["mac-host#REAL-BUILTIN"])

        let rewrittenRaw = try String(contentsOf: wsURL, encoding: .utf8)
        try peerExpect(!rewrittenRaw.contains("00000000-0000-0000-0000-000000000000"), "落盘文件应已自动清理全零 UUID")
        try peerExpect(!rewrittenRaw.contains("0000:0000:00000000"), "落盘文件应已自动清理全零 EDID")

        // 2) Write guards reject ghost keys on all mutation APIs
        try peerExpectEqual(store.setManualDiagonalInches(27.0, forDisplayKey: "00000000-0000-0000-0000-000000000000"), false)
        try peerExpectEqual(store.setManualDiagonalInches(27.0, forDisplayKey: "0000:0000:00000000"), false)
        store.upsertRememberedDisplayOrigins([
            "mac-host#00000000-0000-0000-0000-000000000000": PeerRememberedOrigin(xMm: 1, yMm: 2),
        ])
        try peerExpectEqual(store.rememberedDisplayOrigins.count, 3)

        var mergeStorage: [String: PeerRememberedOrigin] = [
            "mac-host#0000:0000:00000000": PeerRememberedOrigin(xMm: 1, yMm: 2),
        ]
        _ = DisplayWorkspaceStore.mergeCanonicalOriginMap([
            "mac-host#00000000-0000-0000-0000-000000000000": PeerRememberedOrigin(xMm: 3, yMm: 4),
            "mac-host#REAL-EXT-1": PeerRememberedOrigin(xMm: 350, yMm: 10, updatedAtMs: 2000),
        ], into: &mergeStorage)
        try peerExpectEqual(Array(mergeStorage.keys), ["mac-host#REAL-EXT-1"])

        // 3) PeerLayoutEngine key validators and topology conversion skip ghost displays
        try peerExpectEqual(PeerLayoutEngine.isInvalidDisplayKey("00000000-0000-0000-0000-000000000000"), true)
        try peerExpectEqual(PeerLayoutEngine.isInvalidCompositeOriginKey("mac#0000:0000:00000000"), true)
        try peerExpectEqual(PeerLayoutEngine.isInvalidCompositeOriginKey("#REAL-EXT-1"), true)
        try peerExpectEqual(PeerLayoutEngine.isInvalidEndpointKey("mac|00000000-0000-0000-0000-000000000000"), true)
        try peerExpectEqual(PeerLayoutEngine.isInvalidEndpointKey("mac|REAL-EXT-1"), false)

        let topoWithGhost = PeerHostTopology(
            hostId: "mac-host", hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                PeerDisplayDescriptor(
                    displayKey: "REAL-BUILTIN", name: "Built-in", pnpId: "APPA04E", serialNumber: 1,
                    boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
                    pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
                    rotationDegrees: 0, orientedWidthMm: 302, orientedHeightMm: 196,
                    isActive: true, isBuiltin: true, isPrimary: true,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
                PeerDisplayDescriptor(
                    displayKey: "00000000-0000-0000-0000-000000000000", name: "Ghost", pnpId: "", serialNumber: 0,
                    boundsX: 1512, boundsY: 0, boundsW: 1920, boundsH: 1080,
                    pixelWidth: 1920, pixelHeight: 1080, scaleFactor: 1.0,
                    rotationDegrees: 0, orientedWidthMm: 598, orientedHeightMm: 340,
                    isActive: true, isBuiltin: false, isPrimary: false,
                    isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
                ),
            ]
        )
        let converted = PeerLayoutEngine.convertHostTopologyToMmPlacements(topology: topoWithGhost)
        try peerExpectEqual(converted.map(\.displayKey), ["REAL-BUILTIN"])

        // 4) WakeTopologyFreezeGate with filtered rememberedLocalDisplayKeys (3 real displays) passes immediately when 3/3 online
        var gate = WakeTopologyFreezeGate()
        gate.handleWake(nowMs: 50_000)
        let rememberedLocalKeys = Set(
            store.rememberedDisplayOrigins.keys.compactMap { key -> String? in
                guard key.hasPrefix("mac-host#") else { return nil }
                return String(key.dropFirst("mac-host#".count))
            }
        )
        try peerExpectEqual(rememberedLocalKeys, ["REAL-BUILTIN", "REAL-EXT-1", "REAL-EXT-2"])
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["REAL-BUILTIN", "REAL-EXT-1", "REAL-EXT-2"],
                rememberedLocalDisplayKeys: rememberedLocalKeys,
                nowMs: 50_500
            ),
            false,
            "清洗幽灵键后 3/3 实屏在线必须立即放行，绝不卡死 8 秒"
        )
        // Defense-in-depth: even if caller passes a ghost key directly to WakeTopologyFreezeGate
        try peerExpectEqual(
            gate.shouldDeferPartialTopologyBroadcast(
                activeLocalDisplayKeys: ["REAL-BUILTIN", "REAL-EXT-1", "REAL-EXT-2"],
                rememberedLocalDisplayKeys: ["REAL-BUILTIN", "REAL-EXT-1", "REAL-EXT-2", "00000000-0000-0000-0000-000000000000"],
                nowMs: 50_500
            ),
            false,
            "WakeTopologyFreezeGate 内置防御过滤幽灵键后 3/3 实屏应立即放行"
        )
    }

    // 52. Loop 2B: PeerRememberedOrigin logicalWidth/logicalHeight Codable & LWW Merge/Sibling Preservation
    test("Loop 2B：PeerRememberedOrigin logicalWidth/Height 编解码向后兼容与 DisplayWorkspaceStore 合并/兄弟隔离") {
        // 1) Round-trip with logicalWidth & logicalHeight
        let withLogical = PeerRememberedOrigin(
            xMm: 5.0, yMm: 574.4, updatedAtMs: 5000,
            widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90,
            logicalWidth: 1440, logicalHeight: 2560
        )
        let encoded = try JSONEncoder().encode(withLogical)
        let decoded = try JSONDecoder().decode(PeerRememberedOrigin.self, from: encoded)
        try peerExpectEqual(decoded, withLogical)

        // 2) Legacy JSON without logicalWidth/logicalHeight decodes to nil cleanly
        let legacyJson = #"{"xMm":5.0,"yMm":574.4,"updatedAtMs":5000,"widthMm":340.2,"heightMm":599.3,"rotationDegrees":90}"#
        let decodedLegacy = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(decodedLegacy.logicalWidth, nil)
        try peerExpectEqual(decodedLegacy.logicalHeight, nil)

        // 3) Zero/negative logical dimensions sanitized to nil and omitted on encode
        let invalidLogicalJson = #"{"xMm":1.0,"yMm":2.0,"logicalWidth":0,"logicalHeight":-1080}"#
        let decodedInvalid = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(invalidLogicalJson.utf8))
        try peerExpectEqual(decodedInvalid.logicalWidth, nil)
        try peerExpectEqual(decodedInvalid.logicalHeight, nil)
        let encodedMinimal = String(data: try JSONEncoder().encode(decodedInvalid), encoding: .utf8) ?? ""
        try peerExpect(!encodedMinimal.contains("logicalWidth"))
        try peerExpect(!encodedMinimal.contains("logicalHeight"))

        // 4) mergeCanonicalOriginMap preserves local logical dims when incoming omits them & backfills on equal ts
        var merged: [String: PeerRememberedOrigin] = [
            "mac#disp1": PeerRememberedOrigin(xMm: 0, yMm: 0, updatedAtMs: 100, logicalWidth: 1440, logicalHeight: 2560),
            "mac#disp2": PeerRememberedOrigin(xMm: 10, yMm: 20, updatedAtMs: 200),
        ]
        let changed = DisplayWorkspaceStore.mergeCanonicalOriginMap([
            "mac#disp1": PeerRememberedOrigin(xMm: 5, yMm: 10, updatedAtMs: 300), // newer, omits logicalWidth/Height
            "mac#disp2": PeerRememberedOrigin(xMm: 10, yMm: 20, updatedAtMs: 200, logicalWidth: 2560, logicalHeight: 1440), // equal ts, backfills
        ], into: &merged)
        try peerExpectEqual(changed, true)
        try peerExpectEqual(merged["mac#disp1"]?.logicalWidth, 1440)
        try peerExpectEqual(merged["mac#disp1"]?.logicalHeight, 2560)
        try peerExpectEqual(merged["mac#disp2"]?.logicalWidth, 2560)
        try peerExpectEqual(merged["mac#disp2"]?.logicalHeight, 1440)

        // 5) applyAuthoritativeRememberedOrigins does NOT overwrite inactive sibling's logicalWidth/Height
        let topo = PhysicalTopologyConfig(
            revision: 1,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "g1",
                    endpointKeys: ["mac#shared".replacingOccurrences(of: "#", with: "|"), "win|shared"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: "mac", endpointKey: "mac|shared", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: "win", endpointKey: "win|shared", confirmed: true, detected: true),
                    ]
                ),
            ]
        )
        var storage: [String: PeerRememberedOrigin] = [
            "win#shared": PeerRememberedOrigin(xMm: 0, yMm: 0, updatedAtMs: 100, widthMm: 597, heightMm: 336, rotationDegrees: 0, logicalWidth: 3840, logicalHeight: 2160),
        ]
        let authLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 500,
            updatedByHostId: "mac",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac", hostOs: "macos", hostName: "Mac", displayKey: "shared",
                    name: "Shared", rotationDegrees: 0, widthMm: 599, heightMm: 338,
                    logicalW: 2560, logicalH: 1440, xMm: 10, yMm: 20
                ),
            ],
            physicalTopology: topo
        )
        DisplayWorkspaceStore.applyAuthoritativeRememberedOrigins(from: authLayout, canonicalStampMs: 500, physicalTopology: topo, into: &storage)
        try peerExpectEqual(storage["mac#shared"]?.logicalWidth, 2560)
        try peerExpectEqual(storage["mac#shared"]?.logicalHeight, 1440)
        try peerExpectEqual(storage["win#shared"]?.logicalWidth, 3840, "非活跃兄弟 logicalWidth 不得被活跃端覆写")
        try peerExpectEqual(storage["win#shared"]?.logicalHeight, 2160, "非活跃兄弟 logicalHeight 不得被活跃端覆写")
    }

    // 53. Strict Display Custody (Pillar A): Layer 2 JSON round-trip, mergedGroup cross-host rotation consistency & inbound 0x11 LWW propagation
    test("Strict Display Custody Pillar A：Layer 2 JSON 往返、mergedGroup 跨端旋转强一致与 0x11 LWW 传播转置") {
        // 1) Helpers check
        try peerExpectEqual(PeerRememberedOrigin.isPortraitRotation(0), false)
        try peerExpectEqual(PeerRememberedOrigin.isPortraitRotation(90), true)
        try peerExpectEqual(PeerRememberedOrigin.isPortraitRotation(180), false)
        try peerExpectEqual(PeerRememberedOrigin.isPortraitRotation(270), true)
        let alignedPortrait = PeerRememberedOrigin.alignedDimensions(3840, 2160, forRotation: 90)
        try peerExpectEqual(alignedPortrait.0, 2160)
        try peerExpectEqual(alignedPortrait.1, 3840)
        let alignedLandscape = PeerRememberedOrigin.alignedDimensions(1440, 2560, forRotation: 0)
        try peerExpectEqual(alignedLandscape.0, 2560)
        try peerExpectEqual(alignedLandscape.1, 1440)
        let alignedPhys = PeerRememberedOrigin.alignedPhysicalSize(597.0, 336.0, forRotation: 270)
        try peerExpectClose(alignedPhys.0, 336.0, tolerance: 0.01)
        try peerExpectClose(alignedPhys.1, 597.0, tolerance: 0.01)

        // 2) Full Layer 2 JSON round-trip + exact keys + legacy & invalid handling
        let fullOrigin = PeerRememberedOrigin(
            xMm: 43.0, yMm: 130.0, updatedAtMs: 8888,
            widthMm: 599.3, heightMm: 337.0, rotationDegrees: 0,
            logicalWidth: 2560, logicalHeight: 1440,
            pixelWidth: 5120, pixelHeight: 2880,
            preferHiDPI: true, refreshRateHz: 144
        )
        let fullData = try JSONEncoder().encode(fullOrigin)
        let fullJson = String(data: fullData, encoding: .utf8) ?? ""
        try peerExpect(fullJson.contains("\"pixelWidth\":5120"))
        try peerExpect(fullJson.contains("\"pixelHeight\":2880"))
        try peerExpect(fullJson.contains("\"preferHiDPI\":true"))
        try peerExpect(fullJson.contains("\"refreshRateHz\":144"))
        let decodedFull = try JSONDecoder().decode(PeerRememberedOrigin.self, from: fullData)
        try peerExpectEqual(decodedFull, fullOrigin)

        // Legacy JSON without Layer 2 fields + unknown future key tolerated
        let legacyJson = #"{"xMm":10.0,"yMm":20.0,"updatedAtMs":100,"rotationDegrees":90,"unknownExtra":"ok"}"#
        let decodedLegacy = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(legacyJson.utf8))
        try peerExpectEqual(decodedLegacy.pixelWidth, nil)
        try peerExpectEqual(decodedLegacy.pixelHeight, nil)
        try peerExpectEqual(decodedLegacy.preferHiDPI, nil)
        try peerExpectEqual(decodedLegacy.refreshRateHz, nil)
        try peerExpectEqual(decodedLegacy.rotationDegrees, 90)

        // Invalid <= 0 ints & negative rotation coerced to nil and omitted on encode
        let badJson = #"{"xMm":1.0,"yMm":2.0,"rotationDegrees":-90,"pixelWidth":0,"pixelHeight":-2160,"refreshRateHz":0}"#
        let decodedBad = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(badJson.utf8))
        try peerExpectEqual(decodedBad.rotationDegrees, nil)
        try peerExpectEqual(decodedBad.pixelWidth, nil)
        try peerExpectEqual(decodedBad.pixelHeight, nil)
        try peerExpectEqual(decodedBad.refreshRateHz, nil)
        let badEncoded = String(data: try JSONEncoder().encode(decodedBad), encoding: .utf8) ?? ""
        try peerExpect(!badEncoded.contains("pixelWidth"))
        try peerExpect(!badEncoded.contains("pixelHeight"))
        try peerExpect(!badEncoded.contains("refreshRateHz"))
        try peerExpect(!badEncoded.contains("rotationDegrees"))

        // 3) mergedGroup cross-host rotation strong consistency (0° -> 90°):
        // Active Mac endpoint (2560x1440 @ 144Hz HiDPI) rotates 0° -> 90°:
        // Inactive Win sibling (3840x2160 @ 160Hz non-HiDPI, 597x336mm) MUST:
        // - sync rotationDegrees -> 90
        // - flip physical widthMm <-> heightMm -> 336x597mm & center-align xMm/yMm
        // - preserve its independent resolution/Hz/HiDPI while transposing 3840x2160 -> 2160x3840 @ 160Hz (NEVER copying Mac's 1440x2560 @ 144Hz!)
        let topo = PhysicalTopologyConfig(
            revision: 7,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-shared",
                    endpointKeys: ["mac|shared", "win|shared"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: "mac", endpointKey: "mac|shared", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: "win", endpointKey: "win|shared", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        var storage: [String: PeerRememberedOrigin] = [
            "mac#shared": PeerRememberedOrigin(
                xMm: 0.0, yMm: 0.0, updatedAtMs: 1000,
                widthMm: 599.0, heightMm: 337.0, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440,
                pixelWidth: 5120, pixelHeight: 2880,
                preferHiDPI: true, refreshRateHz: 144
            ),
            "win#shared": PeerRememberedOrigin(
                xMm: 1.0, yMm: 0.5, updatedAtMs: 1000,
                widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0,
                logicalWidth: 3840, logicalHeight: 2160,
                pixelWidth: 3840, pixelHeight: 2160,
                preferHiDPI: false, refreshRateHz: 160
            ),
        ]

        // Mac rotates 0° -> 90° around center (299.5, 168.5) -> new origin (131.0, -131.0), phys 337x599
        let rotatedMacLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 2000,
            updatedByHostId: "mac",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "mac", hostOs: "macos", hostName: "Mac", displayKey: "shared",
                    name: "Shared", rotationDegrees: 90,
                    widthMm: 337.0, heightMm: 599.0,
                    logicalW: 1440, logicalH: 2560,
                    xMm: 131.0, yMm: -131.0
                ),
            ],
            physicalTopology: topo
        )
        let hints: [String: DisplayModeCustody] = [
            "mac#shared": DisplayModeCustody(
                logicalWidth: 1440, logicalHeight: 2560,
                pixelWidth: 2880, pixelHeight: 5120,
                preferHiDPI: true, refreshRateHz: 144
            ),
        ]
        DisplayWorkspaceStore.applyAuthoritativeRememberedOrigins(
            from: rotatedMacLayout,
            canonicalStampMs: 2000,
            physicalTopology: topo,
            modeHints: hints,
            into: &storage
        )

        let macRec = storage["mac#shared"]!
        try peerExpectEqual(macRec.rotationDegrees, 90)
        try peerExpectEqual(macRec.logicalWidth, 1440)
        try peerExpectEqual(macRec.logicalHeight, 2560)
        try peerExpectEqual(macRec.pixelWidth, 2880)
        try peerExpectEqual(macRec.pixelHeight, 5120)
        try peerExpectEqual(macRec.preferHiDPI, true)
        try peerExpectEqual(macRec.refreshRateHz, 144)

        let winRec = storage["win#shared"]!
        try peerExpectEqual(winRec.rotationDegrees, 90, "非活跃兄弟必须强制同步旋转角 90°")
        try peerExpectClose(winRec.widthMm ?? 0, 336.0, tolerance: 0.01, "兄弟物理宽度必须翻转为 336mm")
        try peerExpectClose(winRec.heightMm ?? 0, 597.0, tolerance: 0.01, "兄弟物理高度必须翻转为 597mm")
        // Mac center = (131 + 168.5, -131 + 299.5) = (299.5, 168.5); Win 336x597 -> (131.5, -130.0)
        try peerExpectClose(winRec.xMm, 131.5, tolerance: 0.1)
        try peerExpectClose(winRec.yMm, -130.0, tolerance: 0.1)
        try peerExpectEqual(winRec.updatedAtMs, 2000)
        try peerExpectEqual(winRec.logicalWidth, 2160, "兄弟独立分辨率必须转置为 2160x3840 而非混入 Mac 的 1440x2560")
        try peerExpectEqual(winRec.logicalHeight, 3840)
        try peerExpectEqual(winRec.pixelWidth, 2160)
        try peerExpectEqual(winRec.pixelHeight, 3840)
        try peerExpectEqual(winRec.preferHiDPI, false, "兄弟独立 preferHiDPI 不得被覆盖")
        try peerExpectEqual(winRec.refreshRateHz, 160, "兄弟独立刷新率 160Hz 不得被覆盖为 144Hz")

        // 4) Inbound 0x11 (applyToSystem=false) LWW merge propagates newer peer endpoint rotation & center to older local sibling
        // AND transposes local sibling's independent resolution even when incoming updates sibling key without Layer 2 fields!
        var lwwStorage: [String: PeerRememberedOrigin] = [
            "mac#shared": PeerRememberedOrigin(
                xMm: 0.0, yMm: 0.0, updatedAtMs: 1000,
                widthMm: 599.0, heightMm: 337.0, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440,
                pixelWidth: 5120, pixelHeight: 2880,
                preferHiDPI: true, refreshRateHz: 144
            ),
            "win#shared": PeerRememberedOrigin(
                xMm: 1.0, yMm: 0.5, updatedAtMs: 1000,
                widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0,
                logicalWidth: 3840, logicalHeight: 2160,
                pixelWidth: 3840, pixelHeight: 2160,
                preferHiDPI: false, refreshRateHz: 160
            ),
        ]

        // Case 4a: Peer sends newer win#shared rotated to 270° (does not even send mac#shared) -> post-LWW propagates to mac#shared!
        let changedA = DisplayWorkspaceStore.mergeCanonicalOriginMap(
            [
                "win#shared": PeerRememberedOrigin(
                    xMm: 131.5, yMm: -130.0, updatedAtMs: 3000,
                    widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270,
                    logicalWidth: 2160, logicalHeight: 3840,
                    pixelWidth: 2160, pixelHeight: 3840,
                    preferHiDPI: false, refreshRateHz: 160
                ),
            ],
            physicalTopology: topo,
            into: &lwwStorage
        )
        try peerExpectEqual(changedA, true)
        let propagatedMac = lwwStorage["mac#shared"]!
        try peerExpectEqual(propagatedMac.rotationDegrees, 270, "0x11 LWW 后必须向较旧同组兄弟传播旋转角 270°")
        try peerExpectClose(propagatedMac.widthMm ?? 0, 337.0, tolerance: 0.01)
        try peerExpectClose(propagatedMac.heightMm ?? 0, 599.0, tolerance: 0.01)
        try peerExpectClose(propagatedMac.xMm, 131.0, tolerance: 0.1)
        try peerExpectClose(propagatedMac.yMm, -131.0, tolerance: 0.1)
        try peerExpectEqual(propagatedMac.updatedAtMs, 3000)
        try peerExpectEqual(propagatedMac.logicalWidth, 1440, "兄弟独立分辨率自动转置为 1440x2560")
        try peerExpectEqual(propagatedMac.logicalHeight, 2560)
        try peerExpectEqual(propagatedMac.pixelWidth, 2880)
        try peerExpectEqual(propagatedMac.pixelHeight, 5120)
        try peerExpectEqual(propagatedMac.preferHiDPI, true)
        try peerExpectEqual(propagatedMac.refreshRateHz, 144)

        // Case 4b: Peer sends newer mac#shared directly rotated back to 0° WITHOUT Layer 2 fields -> carries over local Mac Layer 2 AND transposes 1440x2560 -> 2560x1440!
        let changedB = DisplayWorkspaceStore.mergeCanonicalOriginMap(
            [
                "mac#shared": PeerRememberedOrigin(
                    xMm: 0.0, yMm: 0.0, updatedAtMs: 4000,
                    widthMm: 599.0, heightMm: 337.0, rotationDegrees: 0
                ),
            ],
            physicalTopology: topo,
            into: &lwwStorage
        )
        try peerExpectEqual(changedB, true)
        let carriedMac = lwwStorage["mac#shared"]!
        try peerExpectEqual(carriedMac.rotationDegrees, 0)
        try peerExpectEqual(carriedMac.logicalWidth, 2560, "继承本机 Layer 2 时必须按胜出旋转角 0° 转置为 2560x1440")
        try peerExpectEqual(carriedMac.logicalHeight, 1440)
        try peerExpectEqual(carriedMac.pixelWidth, 5120)
        try peerExpectEqual(carriedMac.pixelHeight, 2880)
        try peerExpectEqual(carriedMac.preferHiDPI, true)
        try peerExpectEqual(carriedMac.refreshRateHz, 144)
        // And win#shared older (3000 < 4000) also propagates back to 0° + 3840x2160!
        let propagatedWin = lwwStorage["win#shared"]!
        try peerExpectEqual(propagatedWin.rotationDegrees, 0)
        try peerExpectEqual(propagatedWin.logicalWidth, 3840)
        try peerExpectEqual(propagatedWin.logicalHeight, 2160)
        try peerExpectEqual(propagatedWin.refreshRateHz, 160)
    }

    test("P1b-1：PeerLinkDiagnosticsUiChangeGate 选择性 UI 刷新去重门控") {
        func makeReport(
            transport: PeerTransportKind = .wired,
            activeInterfaceName: String? = "en5",
            localIP: String? = "169.254.1.10",
            remoteIP: String? = "169.254.1.20",
            isLinkLocal: Bool = true,
            peerTransport: PeerTransportKind = .wired,
            peerLinkLocal: Bool = true,
            rttStats: PeerRttStats = PeerRttStats(sampleCount: 4, latestMs: 10, medianMs: 10, maxMs: 12, spikeCount: 0),
            advisory: PeerLinkAdvisory = .none,
            peerSupportsSymmetricV2: Bool = true,
            clockSyncSynchronized: Bool = true,
            clockSyncMinRttUs: Int64? = 10_000,
            clockSyncEpsilonUs: Int64? = 1_500
        ) -> PeerLinkDiagnosticReport {
            PeerLinkDiagnosticReport(
                transport: transport,
                activeInterfaceName: activeInterfaceName,
                localIP: localIP,
                remoteIP: remoteIP,
                isLinkLocal: isLinkLocal,
                peerTransport: peerTransport,
                peerLinkLocal: peerLinkLocal,
                wifi: nil,
                rttSummary: "median=\(rttStats.medianMs)ms",
                rttStats: rttStats,
                advisory: advisory,
                peerSupportsSymmetricV2: peerSupportsSymmetricV2,
                clockSyncSynchronized: clockSyncSynchronized,
                clockSyncMinRttUs: clockSyncMinRttUs,
                clockSyncEpsilonUs: clockSyncEpsilonUs
            )
        }

        var gate = PeerLinkDiagnosticsUiChangeGate()
        let base = makeReport()

        // 1) UI 隐藏时：微小的 RTT / clockSync epsilon / minRtt 抖动全部静默
        let jittered = makeReport(
            rttStats: PeerRttStats(sampleCount: 4, latestMs: 14, medianMs: 13, maxMs: 18, spikeCount: 0),
            clockSyncMinRttUs: 13_400,
            clockSyncEpsilonUs: 1_950
        )
        try peerExpectEqual(
            gate.shouldNotifyUi(previous: base, current: jittered, isDiagnosticsUiVisible: false, nowUptime: 10.0),
            false,
            "UI 隐藏时仅 RTT / clockSync 抖动不得触发 UI 通知"
        )

        // 2) UI 隐藏时：所有实质 UI 可见字段变更都必须立即通知
        let conflictAdvisory = PeerLinkAdvisory(
            kind: .wifiAwdlChannelConflict(currentChannel: 36, recommendedChannel: 149),
            title: "Wi-Fi 信道 36 存在系统跳频干扰",
            suggestion: "建议改 5GHz 信道 149 或有线连接"
        )
        let substantiveVariants: [(String, PeerLinkDiagnosticReport)] = [
            ("transport", makeReport(transport: .wifi)),
            ("activeInterfaceName", makeReport(activeInterfaceName: "en0")),
            ("localIP", makeReport(localIP: "169.254.1.11")),
            ("remoteIP", makeReport(remoteIP: "169.254.1.21")),
            ("isLinkLocal", makeReport(isLinkLocal: false)),
            ("peerTransport", makeReport(peerTransport: .wifi)),
            ("peerLinkLocal", makeReport(peerLinkLocal: false)),
            ("advisory", makeReport(advisory: conflictAdvisory)),
            ("peerSupportsSymmetricV2", makeReport(peerSupportsSymmetricV2: false)),
            ("clockSyncSynchronized", makeReport(clockSyncSynchronized: false)),
        ]
        for (label, variant) in substantiveVariants {
            var localGate = PeerLinkDiagnosticsUiChangeGate()
            try peerExpectEqual(
                localGate.shouldNotifyUi(previous: base, current: variant, isDiagnosticsUiVisible: false, nowUptime: 5.0),
                true,
                "substantive field \(label) must notify even when UI is hidden"
            )
        }

        // 3) UI 可见时：RTT 节流阈值 (>= 2.0ms 且间隔 >= 3.0s)
        var visibleGate = PeerLinkDiagnosticsUiChangeGate()
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: .empty, current: base, isDiagnosticsUiVisible: true, nowUptime: 100.0),
            true,
            "首次建连实质变化必须通知并记录基线 medianRtt=10ms"
        )
        // delta = 1ms (< 2.0ms), elapsed = 5s (>= 3.0s) -> false
        let smallDelta = makeReport(rttStats: PeerRttStats(sampleCount: 4, latestMs: 11, medianMs: 11, maxMs: 12, spikeCount: 0))
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: base, current: smallDelta, isDiagnosticsUiVisible: true, nowUptime: 105.0),
            false,
            "RTT 变化 < 2.0ms 不得触发通知"
        )
        // delta = 3ms (>= 2.0ms), elapsed = 2.9s (< 3.0s) -> false
        let bigDeltaEarly = makeReport(rttStats: PeerRttStats(sampleCount: 4, latestMs: 13, medianMs: 13, maxMs: 14, spikeCount: 0))
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: base, current: bigDeltaEarly, isDiagnosticsUiVisible: true, nowUptime: 102.9),
            false,
            "间隔 < 3.0s 不得触发纯 RTT 通知"
        )
        // delta = 3ms (>= 2.0ms), elapsed = 3.0s (>= 3.0s) -> true
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: base, current: bigDeltaEarly, isDiagnosticsUiVisible: true, nowUptime: 103.0),
            true,
            "RTT 变化 >= 2.0ms 且间隔 >= 3.0s 必须触发通知"
        )
        // 刚刚通知过 -> 1s 后即使再变 5ms 也仍被节流
        let biggerDeltaTooSoon = makeReport(rttStats: PeerRttStats(sampleCount: 4, latestMs: 18, medianMs: 18, maxMs: 20, spikeCount: 0))
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: bigDeltaEarly, current: biggerDeltaTooSoon, isDiagnosticsUiVisible: true, nowUptime: 104.0),
            false
        )
        // 3s 后放行
        try peerExpectEqual(
            visibleGate.shouldNotifyUi(previous: bigDeltaEarly, current: biggerDeltaTooSoon, isDiagnosticsUiVisible: true, nowUptime: 106.0),
            true
        )

        // 4) sampleCount == 0 时回退使用 clockSyncMinRttUs，且 reset() 清空历史
        var fallbackGate = PeerLinkDiagnosticsUiChangeGate()
        let syncOnlyA = makeReport(rttStats: .empty, clockSyncMinRttUs: 5_000)
        let syncOnlyB = makeReport(rttStats: .empty, clockSyncMinRttUs: 6_500)
        let syncOnlyC = makeReport(rttStats: .empty, clockSyncMinRttUs: 7_200)
        try peerExpectEqual(
            fallbackGate.shouldNotifyUi(previous: syncOnlyA, current: syncOnlyA, isDiagnosticsUiVisible: true, nowUptime: 1.0),
            true,
            "基线为空且有 clockSyncMinRttUs 时首次可见应通知"
        )
        try peerExpectEqual(
            fallbackGate.shouldNotifyUi(previous: syncOnlyA, current: syncOnlyB, isDiagnosticsUiVisible: true, nowUptime: 5.0),
            false,
            "clockSyncMinRttUs 差 1.5ms (< 2.0ms) 不得通知"
        )
        try peerExpectEqual(
            fallbackGate.shouldNotifyUi(previous: syncOnlyA, current: syncOnlyC, isDiagnosticsUiVisible: true, nowUptime: 5.0),
            true,
            "clockSyncMinRttUs 差 2.2ms (>= 2.0ms) 必须通知"
        )
        fallbackGate.reset()
        try peerExpectEqual(
            fallbackGate.shouldNotifyUi(previous: syncOnlyC, current: syncOnlyC, isDiagnosticsUiVisible: true, nowUptime: 5.1),
            true,
            "reset 后应清空历史基线与节流时间"
        )
    }

    test("P1b-2：PeerDiscoveredHost.hasSubstantiveChange 忽略 lastSeenMs / ewmaRttUs / consecutiveHealthyProbes") {
        func makeEp(
            ip: String = "192.168.1.50",
            ctrlPort: UInt16 = 49528,
            bulkPort: UInt16 = 49529,
            isLinkLocal: Bool = false,
            isWiredHint: Bool = true,
            ewmaRttUs: Double? = 1200.0,
            consecutiveHealthyProbes: Int = 2,
            lastSeenMs: Int64 = 1000,
            isFailed: Bool = false
        ) -> PeerEndpointCandidate {
            PeerEndpointCandidate(
                ip: ip,
                ctrlPort: ctrlPort,
                bulkPort: bulkPort,
                isLinkLocal: isLinkLocal,
                isWiredHint: isWiredHint,
                ewmaRttUs: ewmaRttUs,
                consecutiveHealthyProbes: consecutiveHealthyProbes,
                lastSeenMs: lastSeenMs,
                isFailed: isFailed
            )
        }

        func makeHost(
            hostId: String = "peer-1",
            hostName: String = "Workstation",
            os: String = "windows",
            active: PeerEndpointCandidate = makeEp(),
            all: [PeerEndpointCandidate]? = nil,
            firstSeenMs: Int64 = 1000,
            lastSeenMs: Int64 = 1000
        ) -> PeerDiscoveredHost {
            PeerDiscoveredHost(
                hostId: hostId,
                hostName: hostName,
                os: os,
                activeEndpoint: active,
                allEndpoints: all ?? [active],
                firstSeenMs: firstSeenMs,
                lastSeenMs: lastSeenMs
            )
        }

        let baseline = [makeHost()]
        let heartbeatOnly = [
            makeHost(
                active: makeEp(ewmaRttUs: 2450.0, consecutiveHealthyProbes: 18, lastSeenMs: 99_000),
                all: [makeEp(ewmaRttUs: 2450.0, consecutiveHealthyProbes: 18, lastSeenMs: 99_000)],
                lastSeenMs: 99_000
            )
        ]
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: heartbeatOnly),
            false,
            "仅 lastSeenMs / ewmaRttUs / consecutiveHealthyProbes 递增不得视为实质变化"
        )
        try peerExpectEqual(PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: []), true, "移除主机")
        try peerExpectEqual(PeerDiscoveredHost.hasSubstantiveChange(from: [], to: baseline), true, "新增主机")
        try peerExpectEqual(PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(hostId: "peer-2")]), true, "hostId 变化")
        try peerExpectEqual(PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(hostName: "Office-PC")]), true, "hostName 变化")
        try peerExpectEqual(PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(os: "macos")]), true, "os 变化")
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(active: makeEp(ip: "169.254.1.2"))]),
            true,
            "activeEndpoint IP 变化"
        )
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(active: makeEp(isWiredHint: false))]),
            true,
            "activeEndpoint 介质变化"
        )
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(active: makeEp(isLinkLocal: true))]),
            true,
            "activeEndpoint Link-Local 变化"
        )
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(all: [makeEp(), makeEp(ip: "192.168.1.51")])]),
            true,
            "allEndpoints 数量变化"
        )
        try peerExpectEqual(
            PeerDiscoveredHost.hasSubstantiveChange(from: baseline, to: [makeHost(all: [makeEp(ctrlPort: 50000)])]),
            true,
            "allEndpoints 端口变化"
        )
    }

    if failed > 0 {
        fputs("❌ Peer Synergy v2 Core 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 Peer Synergy v2 Core 单元测试通过")
}
