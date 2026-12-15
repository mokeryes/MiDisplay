import CoreGraphics
import CryptoKit
import Foundation

private struct PeerTestError: Error, CustomStringConvertible {
    let description: String
}

private func peerExpect(_ condition: Bool, _ message: String) throws {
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
    print("Peer Link Core:")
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

    // 1. Mandatory Ground-Truth Crypto Test Vector (Wire Contract Section 2.5)
    test("强制密码学标准测试向量 (Section 2.5): P-256 X9.63 / ECDH / HKDF-96 / AES-256-GCM AAD 字节级对齐") {
        let privAHex = "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721"
        let expectedPubAHex = "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299"
        let privBHex = "d65a35e08177829024188b8730350c2b48c01d5b8e2f6a2068c89b1031d37162"
        let expectedPubBHex = "047285a32f877bbeac6a57b9b2f0b1fb5b828448d1a6f9cd40bf90c292d81fa7709772004bc97d336b146c3730f96f8559fb34874812a22dfc7a487bdecbf41a36"
        let expectedSharedXHex = "0412d929f0865b14c060aed74234232cbc6fb3a7544f76d47013eeb3afd0065a"
        let expectedSaltHex = "ac83ace902ea4347c4b73a0a93732f0875df70a301e261881765f581e962fdd2"
        let expectedOkmHex = "a66b13353cac5b226a6f792e504ba986e8e112bb65031035cd76db1efaf48ad1faa27aaee7a1884cf6e23ec6200a943fb857c262b6ce5b1a6da5da36884dadba5b0d87f07a3a2c309fa12a4739427daee501ba0146c604480a26f54c6ab3a4d8"
        let expectedHeaderHex = "000000050100000000000001"
        let expectedCiphertextHex = "f4ed6bd4cc"
        let expectedTagHex = "b8e254d841ecffbcc1cb2fdace1f68d0"

        let privAData = Data(peerHexString: privAHex)!
        let privBData = Data(peerHexString: privBHex)!
        let privA = try P256.KeyAgreement.PrivateKey(rawRepresentation: privAData)
        let privB = try P256.KeyAgreement.PrivateKey(rawRepresentation: privBData)

        let pubA = privA.publicKey.x963Representation
        let pubB = privB.publicKey.x963Representation
        try peerExpectEqual(pubA.peerHexLowercased, expectedPubAHex, "pubA_x963_65")
        try peerExpectEqual(pubB.peerHexLowercased, expectedPubBHex, "pubB_x963_65")

        let sharedAB = try PeerCrypto.ecdhSharedSecretX(privateKey: privA, peerPublicKeyX963: pubB)
        let sharedBA = try PeerCrypto.ecdhSharedSecretX(privateKey: privB, peerPublicKeyX963: pubA)
        try peerExpectEqual(sharedAB.peerHexLowercased, expectedSharedXHex, "shared_x_be32 (A->B)")
        try peerExpectEqual(sharedBA.peerHexLowercased, expectedSharedXHex, "shared_x_be32 (B->A)")

        let salt = PeerCrypto.pairingSalt(sixDigitCode: "123456")
        try peerExpectEqual(salt.peerHexLowercased, expectedSaltHex, "pairing salt")

        let keys = PeerCrypto.deriveSessionKeys(sharedSecretX: sharedAB, salt: salt, channel: "control")
        try peerExpectEqual(keys.okm96.peerHexLowercased, expectedOkmHex, "okm_96")
        try peerExpectEqual(
            keys.clientToServerKey.peerHexLowercased,
            "a66b13353cac5b226a6f792e504ba986e8e112bb65031035cd76db1efaf48ad1",
            "clientToServerKey"
        )

        let clientCipher = PeerFrameCipher(role: .client, keys: keys)
        let serverCipher = PeerFrameCipher(role: .server, keys: keys)
        let wire = try clientCipher.seal(msgType: PeerMessageType.heartbeatPing, payload: Data("hello".utf8))
        try peerExpectEqual(wire.count, 12 + 5 + 16, "wire length")

        let headerSlice = Data(wire[0..<12])
        let cipherSlice = Data(wire[12..<17])
        let tagSlice = Data(wire[17..<33])
        try peerExpectEqual(headerSlice.peerHexLowercased, expectedHeaderHex, "12B header AAD")
        try peerExpectEqual(cipherSlice.peerHexLowercased, expectedCiphertextHex, "AES-256-GCM ciphertext")
        try peerExpectEqual(tagSlice.peerHexLowercased, expectedTagHex, "16B GCM auth tag")

        var decoder = PeerEncryptedFrameStreamDecoder()
        let decodedFrames = try decoder.append(wire)
        try peerExpectEqual(decodedFrames.count, 1)
        let opened = try serverCipher.open(decodedFrames[0])
        try peerExpectEqual(opened, Data("hello".utf8), "decrypted plaintext")

        // 重放第 1 帧必须被防重放计数器拒绝
        var replayRejected = false
        do {
            _ = try serverCipher.open(decodedFrames[0])
        } catch let err as PeerCryptoError {
            if case .replayOrOutOfOrderCounter(let expected, let actual) = err {
                replayRejected = (expected == 2 && actual == 1)
            }
        }
        try peerExpect(replayRejected, "replayed frame counter=1 must be rejected when expecting 2")

        // 篡改 AAD（例如改 flags 字节）必须被 GCM 认证拒绝
        let wire2 = try clientCipher.seal(msgType: .heartbeatPong, payload: Data("world".utf8))
        var tampered = wire2
        tampered[5] ^= 0x01
        var tamperDecoder = PeerEncryptedFrameStreamDecoder()
        let tamperedFrames = try tamperDecoder.append(tampered)
        var tamperRejected = false
        do {
            _ = try serverCipher.open(tamperedFrames[0])
        } catch {
            tamperRejected = true
        }
        try peerExpect(tamperRejected, "tampered AAD header must fail GCM verification")
    }

    // 2. Pair (valid vs wrong 6-digit code) & Resume Handshake + Loopback Dual-Channel TCP
    test("双向 6 位配对码握手（正确码成功 / 错误码拒绝）与双信道 Control+Bulk 回环重连") {
        let tmpDir = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("midisplay-peer-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let storeA = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostA.json"))
        let storeB = PeerIdentityStore(storageURL: tmpDir.appendingPathComponent("hostB.json"))
        let codeMgrB = PeerPairingCodeManager()
        codeMgrB.setExplicitCode("654321")

        // 2a. 内存中检验错误配对码必失败
        let badClient = PeerHandshakeInitiator(
            mode: .pair,
            channel: .control,
            localHostId: storeA.hostId,
            localHostName: "Mac-A",
            localSigningKey: storeA.signingPrivateKey,
            pairingCode: "000000"
        )
        let responder = PeerHandshakeResponder(
            expectedChannel: .control,
            localHostId: storeB.hostId,
            localHostName: "Win-B",
            localSigningKey: storeB.signingPrivateKey,
            activePairingCodeProvider: { codeMgrB.activeCodeIfValid() },
            trustedPeerProvider: { storeB.pairedPeer }
        )
        let sHello = responder.processClientHello(badClient.makeClientHello())
        try peerExpectEqual(sHello.ok, true)
        var wrongCodeFailed = false
        do {
            _ = try badClient.processServerHello(sHello)
        } catch let err as PeerCryptoError {
            wrongCodeFailed = (err == .authenticationFailed)
        }
        try peerExpect(wrongCodeFailed, "wrong 6-digit code must fail HMAC authTag check")

        // 2b. 真实回环 TCP：Control + Bulk 双监听，配对成功后自动挂载 Bulk，并校验密文收发与 Resume 重连
        let engineA = PeerConnectionEngine(
            identityStore: storeA,
            localHostNameProvider: { "Mac-A" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1"
        )
        let engineB = PeerConnectionEngine(
            identityStore: storeB,
            pairingCodeManager: codeMgrB,
            localHostNameProvider: { "Win-B" },
            controlPort: 0,
            bulkPort: 0,
            bindAddress: "127.0.0.1"
        )
        try engineA.startListeners()
        try engineB.startListeners()
        defer {
            engineA.stop()
            engineB.stop()
        }

        let pairSem = DispatchSemaphore(value: 0)
        var pairResult: Result<TrustedPeerRecord, Error>?
        engineA.connectPair(
            ip: "127.0.0.1",
            ctrlPort: engineB.boundCtrlPort,
            bulkPort: engineB.boundBulkPort,
            sixDigitCode: "654321"
        ) { res in
            pairResult = res
            pairSem.signal()
        }
        try peerExpect(pairSem.wait(timeout: .now() + 3.0) == .success, "pair handshake should complete")
        guard case .success(let pairedRecord) = pairResult else {
            throw PeerTestError(description: "pair failed: \(String(describing: pairResult))")
        }
        try peerExpectEqual(pairedRecord.peerHostId, storeB.hostId)
        try peerExpectEqual(storeA.pairedPeer?.peerHostId, storeB.hostId)
        try peerExpectEqual(storeB.pairedPeer?.peerHostId, storeA.hostId)
        try peerExpect(codeMgrB.activeCodeIfValid() == nil, "one-time pairing code must be invalidated after pairing")

        // 等待 Bulk 信道自动挂载（最多 1.5s）
        let bulkDeadline = Date().addingTimeInterval(1.5)
        while (!engineA.isBulkConnected || !engineB.isBulkConnected) && Date() < bulkDeadline {
            Thread.sleep(forTimeInterval: 0.02)
        }
        try peerExpect(engineA.isBulkConnected && engineB.isBulkConnected, "bulk channel should auto-attach after control pair")

        // 验证 Control 信道 JSON 帧与 Bulk 信道大块密文帧双向收发
        let ctrlRecvSem = DispatchSemaphore(value: 0)
        var receivedRelay: DdcRelayRequest?
        engineB.registerControlHandler(for: .ddcRelayRequest) { _, payload in
            receivedRelay = try? JSONDecoder().decode(DdcRelayRequest.self, from: payload)
            ctrlRecvSem.signal()
        }
        let sentCtrl = engineA.sendControlJSON(
            msgType: .ddcRelayRequest,
            value: DdcRelayRequest(requestId: "r-1", pnpId: "DELA1B2", serialNumber: 99, targetInputCode: 15)
        )
        try peerExpect(sentCtrl, "sendControlJSON should succeed")
        try peerExpect(ctrlRecvSem.wait(timeout: .now() + 2.0) == .success, "server should receive encrypted control frame")
        try peerExpectEqual(receivedRelay?.pnpId, "DELA1B2")
        try peerExpectEqual(receivedRelay?.targetInputCode, 15)

        let bulkRecvSem = DispatchSemaphore(value: 0)
        var receivedBulkPayload = Data()
        engineB.registerBulkHandler(for: .fileChunkData) { _, payload in
            receivedBulkPayload = payload
            bulkRecvSem.signal()
        }
        let sampleChunk = Data(repeating: 0x5A, count: 65_536)
        try peerExpect(engineA.sendBulk(msgType: .fileChunkData, streamId: 7, payload: sampleChunk), "sendBulk should succeed")
        try peerExpect(bulkRecvSem.wait(timeout: .now() + 2.0) == .success, "server should receive 64KB bulk frame")
        try peerExpectEqual(receivedBulkPayload, sampleChunk)

        // 断开后验证免码 Resume 握手自动恢复
        engineA.disconnectActiveSessions()
        engineB.disconnectActiveSessions()
        Thread.sleep(forTimeInterval: 0.05)

        let resumeSem = DispatchSemaphore(value: 0)
        var resumeResult: Result<TrustedPeerRecord, Error>?
        engineA.connectResume(
            ip: "127.0.0.1",
            ctrlPort: engineB.boundCtrlPort,
            bulkPort: engineB.boundBulkPort
        ) { res in
            resumeResult = res
            resumeSem.signal()
        }
        try peerExpect(resumeSem.wait(timeout: .now() + 3.0) == .success, "resume handshake should complete")
        guard case .success(let resumed) = resumeResult else {
            throw PeerTestError(description: "resume failed: \(String(describing: resumeResult))")
        }
        try peerExpectEqual(resumed.peerHostId, storeB.hostId)
    }

    // 3. Multi-frame Stream Reassembly (MDH1 + 12B Encrypted Frames + MDP1 UDP)
    test("分片粘包流重组：MDH1 握手帧、12B 加密二进制多帧与 MDP1 UDP 编解码") {
        let h1 = try PeerHandshakeFraming.encode(PeerServerAck(ok: true))
        let h2 = try PeerHandshakeFraming.encode(PeerServerAck(ok: false, error: "busy"))
        let combinedHandshake = h1 + h2 + Data([0xAA, 0xBB])
        var hsDecoder = PeerHandshakeFrameDecoder()
        var decodedHs: [Data] = []
        // 逐字节喂入检验任意切分重组
        for byte in combinedHandshake {
            if decodedHs.count < 2 {
                decodedHs.append(contentsOf: try hsDecoder.append(Data([byte])))
            } else {
                // 后两字节属于切换加密帧后的 trailing bytes，不喂给握手解码器
                break
            }
        }
        try peerExpectEqual(decodedHs.count, 2)
        try peerExpectEqual(try JSONDecoder().decode(PeerServerAck.self, from: decodedHs[0]).ok, true)
        try peerExpectEqual(try JSONDecoder().decode(PeerServerAck.self, from: decodedHs[1]).error, "busy")

        // 多帧加密流（模拟 Control + Bulk 粘包与碎片重组）
        let keys = PeerCrypto.deriveSessionKeys(
            sharedSecretX: Data(repeating: 0x11, count: 32),
            salt: Data(repeating: 0x22, count: 32),
            channel: "bulk"
        )
        let sender = PeerFrameCipher(role: .client, keys: keys)
        let receiver = PeerFrameCipher(role: .server, keys: keys)
        let f1 = try sender.seal(msgType: .remoteFileIndex, streamId: 1, payload: Data("meta".utf8))
        let f2 = try sender.seal(msgType: .fileChunkData, streamId: 1, payload: Data(repeating: 0xCD, count: 4096))
        let f3 = try sender.seal(msgType: .fileStreamEnd, streamId: 1, payload: Data())
        let stream = f1 + f2 + f3

        var frameDecoder = PeerEncryptedFrameStreamDecoder()
        var recovered: [(PeerMessageType?, Data)] = []
        var offset = 0
        while offset < stream.count {
            let step = min(137, stream.count - offset)
            let chunk = Data(stream[offset..<(offset + step)])
            offset += step
            for wf in try frameDecoder.append(chunk) {
                let plain = try receiver.open(wf)
                recovered.append((wf.header.messageType, plain))
            }
        }
        try peerExpectEqual(recovered.count, 3)
        try peerExpectEqual(recovered[0].0, .remoteFileIndex)
        try peerExpectEqual(recovered[0].1, Data("meta".utf8))
        try peerExpectEqual(recovered[1].0, .fileChunkData)
        try peerExpectEqual(recovered[1].1.count, 4096)
        try peerExpectEqual(recovered[2].0, .fileStreamEnd)
        try peerExpectEqual(recovered[2].1.count, 0)

        // MDP1 UDP 编解码
        let beacon = PeerBeaconPacket(
            hostId: "host-1",
            hostName: "Moker-Mac",
            os: "macos",
            isLinkLocal: true,
            isWiredHint: true,
            pairingOpen: true,
            idFingerprint: "a1b2c3d4e5f60718",
            tsMs: 1_765_756_800_000
        )
        let udpWire = try PeerUdpCodec.encode(beacon)
        try peerExpectEqual(Data(udpWire.prefix(4)), PeerWireConstants.udpMagic)
        if case .beacon(let decoded) = try PeerUdpCodec.decode(udpWire) {
            try peerExpectEqual(decoded, beacon)
        } else {
            throw PeerTestError(description: "expected beacon packet")
        }
    }

    // 4. 169.254.0.0/16 Link-Local + RFC 1918 Interface Filter & RTT Hysteresis Selector
    test("网卡白名单（169.254.x.x 直连 + RFC 1918）与 RTT 300us 迟滞选路及断线瞬切") {
        let rawIfaces = [
            PeerInterfaceInfo(name: "utun3", ipv4: "10.0.0.2", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true),
            PeerInterfaceInfo(name: "awdl0", ipv4: "169.254.10.2", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: false),
            PeerInterfaceInfo(name: "vmnet8", ipv4: "192.168.100.1", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true),
            PeerInterfaceInfo(name: "en0", ipv4: "192.168.3.10", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: false),
            PeerInterfaceInfo(name: "en5", ipv4: "169.254.42.10", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: true),
            PeerInterfaceInfo(name: "en6", ipv4: "169.254.0.10", netmask: "255.255.0.0", broadcastIPv4: "", isLinkLocal: true, isWiredHint: true), // 保留段应过滤
            PeerInterfaceInfo(name: "en7", ipv4: "8.8.8.8", netmask: "255.255.255.0", broadcastIPv4: "", isLinkLocal: false, isWiredHint: true), // 公网应过滤
        ]
        let filtered = PeerNetworkInterfaces.filterEligibleInterfaces(rawIfaces)
        try peerExpectEqual(filtered.map(\.name), ["en5", "en0"], "direct link-local wired first, then Wi-Fi LAN")
        try peerExpectEqual(filtered[0].broadcastIPv4, "169.254.255.255")
        try peerExpectEqual(filtered[1].broadcastIPv4, "192.168.3.255")

        // RTT 迟滞选路状态机
        var selector = PeerEndpointSelector()
        selector.recordBeacon(ip: "192.168.3.20", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: false, isWiredHint: false, nowMs: 1000)
        selector.recordRttSample(ip: "192.168.3.20", rttUs: 1200.0, nowMs: 1000)
        let s1 = selector.selectEndpoint(nowMs: 1000)
        try peerExpectEqual(s1.endpoint?.ip, "192.168.3.20")
        try peerExpectEqual(s1.switched, true)

        // 插入直连网线（169.254.42.20），第 1 次探测尚不足 2 次连续健康，不应抖动抢占
        selector.recordBeacon(ip: "169.254.42.20", ctrlPort: 49528, bulkPort: 49529, isLinkLocal: true, isWiredHint: true, nowMs: 1500)
        selector.recordRttSample(ip: "169.254.42.20", rttUs: 150.0, nowMs: 1500)
        let s2 = selector.selectEndpoint(nowMs: 1500)
        try peerExpectEqual(s2.endpoint?.ip, "192.168.3.20", "must require >= 2 healthy probes before preempting")
        try peerExpectEqual(s2.switched, false)

        // 第 2 次直连探测健康：cost = 150 - 500 = -350，满足 -350 + 300 < 1200 -> 平滑切换至直连网线
        selector.recordRttSample(ip: "169.254.42.20", rttUs: 150.0, nowMs: 2000)
        let s3 = selector.selectEndpoint(nowMs: 2000)
        try peerExpectEqual(s3.endpoint?.ip, "169.254.42.20", "should switch to direct cable on 2nd healthy probe")
        try peerExpectEqual(s3.switched, true)

        // 若 Wi-Fi 偶发改善但不满足 300us 迟滞边际，保持直连网线不抖动
        selector.recordRttSample(ip: "192.168.3.20", rttUs: 800.0, nowMs: 2200)
        selector.recordRttSample(ip: "192.168.3.20", rttUs: 800.0, nowMs: 2400)
        let s4 = selector.selectEndpoint(nowMs: 2400)
        try peerExpectEqual(s4.endpoint?.ip, "169.254.42.20", "hysteresis must hold active cable")
        try peerExpectEqual(s4.switched, false)

        // 拔掉网线（失败或超时）-> 瞬间回落 Wi-Fi
        selector.markFailed(ip: "169.254.42.20")
        let s5 = selector.selectEndpoint(nowMs: 2500)
        try peerExpectEqual(s5.endpoint?.ip, "192.168.3.20", "instant failover to Wi-Fi on cable drop")
        try peerExpectEqual(s5.switched, true)

        // 确定性发起方规则
        try peerExpectEqual(
            PeerEndpointSelector.shouldInitiateResume(localHostId: "aaaa", peerHostId: "bbbb", elapsedSinceDiscoveredMs: 0),
            true
        )
        try peerExpectEqual(
            PeerEndpointSelector.shouldInitiateResume(localHostId: "bbbb", peerHostId: "aaaa", elapsedSinceDiscoveredMs: 1000),
            false
        )
        try peerExpectEqual(
            PeerEndpointSelector.shouldInitiateResume(localHostId: "bbbb", peerHostId: "aaaa", elapsedSinceDiscoveredMs: 2600),
            true
        )
    }

    // 5. Physical mm Display Metadata, Coordinate Mapping, Round-Trip Symmetry, Overlap Seam & Revision Conflict
    test("物理毫米坐标映射（横屏 597×336mm 200% <-> 竖屏 336×597mm 150%）、重叠接缝与版本仲裁") {
        // 5a. SystemDisplayInfo 物理尺寸归一化 + 兜底 + 7 字符 EISA PnP ID
        let portraitDisp = SystemDisplayInfo(
            id: 2,
            name: "DELL U2723QE",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 1440,
            height: 2560,
            rotationDegrees: 90,
            bounds: CGRect(x: 2560, y: 0, width: 1440, height: 2560),
            vendorId: 0x10AC, // "DEL"
            modelId: 0xA1B2,
            serialNumber: 12345678,
            widthMm: 597.0,   // 模拟 OS 未随旋转互换原始 mm
            heightMm: 336.0
        )
        try peerExpectEqual(portraitDisp.pnpHardwareId, "DELA1B2")
        try peerExpectClose(portraitDisp.orientedWidthMm, 336.0, "portrait orientedWidthMm <= orientedHeightMm")
        try peerExpectClose(portraitDisp.orientedHeightMm, 597.0)

        let zeroMmDisp = SystemDisplayInfo(
            id: 3,
            name: "Fallback",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 1920,
            height: 1080,
            bounds: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            widthMm: 0,
            heightMm: 0
        )
        try peerExpectClose(zeroMmDisp.orientedWidthMm, 1920.0 / 96.0 * 25.4)
        try peerExpectClose(zeroMmDisp.orientedHeightMm, 1080.0 / 96.0 * 25.4)

        // 5b. 横屏 Mac (597×336mm, 2560×1440 @ 200%) <-> 竖屏 Win (336×597mm, 1440×2560 @ 150%)
        let macDisp = PeerDisplayDescriptor(
            displayKey: "mac-1",
            name: "Mac 27\"",
            pnpId: "DELA1B2",
            serialNumber: 12345678,
            boundsX: 0,
            boundsY: 0,
            boundsW: 2560,
            boundsH: 1440,
            pixelWidth: 5120,
            pixelHeight: 2880,
            scaleFactor: 2.0,
            rotationDegrees: 0,
            orientedWidthMm: 597.0,
            orientedHeightMm: 336.0,
            isActive: true,
            isSmartMonitor: false,
            supportsDdcInput: true,
            anchoredVcp60: 15
        )
        let winDisp = PeerDisplayDescriptor(
            displayKey: "win-1",
            name: "Win 27\" Portrait",
            pnpId: "GSM5B01",
            serialNumber: 87654321,
            boundsX: 0,
            boundsY: 0,
            boundsW: 1440,
            boundsH: 2560,
            pixelWidth: 2160,
            pixelHeight: 3840,
            scaleFactor: 1.5,
            rotationDegrees: 90,
            orientedWidthMm: 336.0,
            orientedHeightMm: 597.0,
            isActive: true,
            isSmartMonitor: false,
            supportsDdcInput: true,
            anchoredVcp60: 17
        )

        // 默认垂直居中：offsetMm = (336 - 597) / 2 = -130.5mm
        let defAdj = PeerLayoutEngine.defaultAdjacency(
            anchorHostId: "mac",
            anchorDisplay: macDisp,
            peerHostId: "win",
            peerDisplay: winDisp
        )
        try peerExpectEqual(defAdj.edgeOnAnchor, .right)
        try peerExpectClose(defAdj.offsetMm, -130.5)

        // 从 Mac 右边缘中点 (y=720 -> p_mm=168mm) 穿越到 Win：
        // q_mm = 168 - (-130.5) = 298.5mm -> u = 298.5 / 597.0 = 0.5 -> y_peer = 1280.0
        let entryOnWin = PeerLayoutEngine.mapAnchorToPeer(
            cursorPoint: CGPoint(x: 2559, y: 720),
            anchor: macDisp,
            peer: winDisp,
            edgeOnAnchor: .right,
            offsetMm: -130.5
        )
        try peerExpectClose(Double(entryOnWin.x), 1.0, "entry 1pt inside peer left edge")
        try peerExpectClose(Double(entryOnWin.y), 1280.0, "physical vertical center alignment")

        // 反向穿越回 Mac：精确往返对称！
        let backToMac = PeerLayoutEngine.mapPeerToAnchor(
            cursorPoint: entryOnWin,
            anchor: macDisp,
            peer: winDisp,
            edgeOnAnchor: .right,
            offsetMm: -130.5
        )
        try peerExpectClose(Double(backToMac.x), 2559.0)
        try peerExpectClose(Double(backToMac.y), 720.0, "symmetric round-trip Y")

        // 非居中偏移测试（offsetMm = +100mm）：Mac [100..336mm] 重叠 Win [0..236mm]，重叠长度 236mm
        let seam = PeerLayoutEngine.computeOverlapSeam(
            anchor: macDisp,
            peer: winDisp,
            edgeOnAnchor: .right,
            offsetMm: 100.0
        )
        try peerExpect(seam != nil, "overlap seam should exist")
        try peerExpectClose(seam!.overlapLengthMm, 236.0)
        try peerExpectClose(seam!.anchorStartPt, (100.0 / 336.0) * 1440.0)
        try peerExpectClose(seam!.anchorEndPt, 1440.0)
        try peerExpectClose(seam!.peerStartPt, 0.0)
        try peerExpectClose(seam!.peerEndPt, (236.0 / 597.0) * 2560.0)

        // 完全错开（offsetMm = 400mm > 336mm）时无重叠接缝
        let noSeam = PeerLayoutEngine.computeOverlapSeam(
            anchor: macDisp,
            peer: winDisp,
            edgeOnAnchor: .right,
            offsetMm: 400.0
        )
        try peerExpect(noSeam == nil, "disjoint screens should have nil seam")

        // SharedPeerLayout 冲突仲裁
        let l1 = SharedPeerLayout(revision: 3, updatedByHostId: "host-a", updatedAtMs: 1000, adjacency: defAdj)
        let l2 = SharedPeerLayout(revision: 4, updatedByHostId: "host-b", updatedAtMs: 900, adjacency: defAdj)
        try peerExpectEqual(PeerLayoutEngine.resolveConflict(local: l1, remote: l2).revision, 4)

        let tie1 = SharedPeerLayout(revision: 4, updatedByHostId: "host-a", updatedAtMs: 2000, adjacency: defAdj)
        let tie2 = SharedPeerLayout(revision: 4, updatedByHostId: "host-z", updatedAtMs: 2000, adjacency: defAdj)
        try peerExpectEqual(PeerLayoutEngine.resolveConflict(local: tie1, remote: tie2).updatedByHostId, "host-z")
    }

    // 6. Cross-Host DDC Monitor Matching & Bidirectional Relay Routing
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
            anchoredLocalVcp60: 0x0F // DP 1
        )
        let localOfflineLg = LocalDdcMonitorIdentity(
            displayKey: "mac-lg-offline",
            displayName: "LG UltraFine",
            pnpId: "GSM5B01",
            serialNumber: 0, // 模拟无序列号，走唯一 PnP 兜底
            isCurrentlyActiveLocally: false,
            anchoredLocalVcp60: 0x1B // USB-C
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
                    isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x11 // HDMI 1
                ),
                PeerDisplayDescriptor(
                    displayKey: "win-lg",
                    name: "LG 27UP850",
                    pnpId: "GSM5B01",
                    serialNumber: 999,
                    boundsX: 2560, boundsY: 0, boundsW: 1920, boundsH: 1080,
                    pixelWidth: 1920, pixelHeight: 1080, scaleFactor: 1.0,
                    rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
                    isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x12 // HDMI 2
                ),
            ]
        )

        let matches = PeerDdcMatcher.matchMonitors(
            localMonitors: [localActiveDell, localOfflineLg],
            peerTopology: peerTopology
        )
        try peerExpectEqual(matches.count, 2)

        let dellMatch = matches.first(where: { $0.local.displayKey == "mac-dell-1" })!
        try peerExpectEqual(dellMatch.peerAnchoredVcp60, 0x11, "auto-learn peer HDMI1 port")
        try peerExpectEqual(dellMatch.canPullBackViaPeerRelay, false, "already active locally")

        let lgMatch = matches.first(where: { $0.local.displayKey == "mac-lg-offline" })!
        try peerExpectEqual(lgMatch.peerAnchoredVcp60, 0x12)
        try peerExpectEqual(lgMatch.canPullBackViaPeerRelay, true, "offline locally + active on peer -> pull back via relay!")

        // 收到对端发来的 DdcRelayRequest 定位本机活跃目标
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

    if failed > 0 {
        fputs("❌ Peer Link Core 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("✅ 全部 \(passed) 项 Peer Link Core 单元测试通过")
}
