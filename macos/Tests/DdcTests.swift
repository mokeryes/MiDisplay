import CoreGraphics
import Foundation

private struct DdcTestError: Error, CustomStringConvertible {
    let description: String
}

private func ddcExpect(_ condition: Bool, _ message: String) throws {
    if !condition {
        throw DdcTestError(description: message)
    }
}

private func ddcExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw DdcTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func makeGetVcpReplyFrame(
    vcpCode: UInt8,
    resultCode: UInt8 = 0x00,
    vcpType: UInt8 = 0x00,
    maxValue: UInt16 = 100,
    currentValue: UInt16 = 50,
    corruptChecksum: Bool = false
) -> [UInt8] {
    var frame: [UInt8] = [
        0x6E,
        0x88,
        0x02,
        resultCode,
        vcpCode,
        vcpType,
        UInt8((maxValue >> 8) & 0xFF),
        UInt8(maxValue & 0xFF),
        UInt8((currentValue >> 8) & 0xFF),
        UInt8(currentValue & 0xFF),
    ]
    var chk = DdcPacket.replyChecksum(forFrameWithoutChecksum: frame)
    if corruptChecksum {
        chk ^= 0xFF
    }
    frame.append(chk)
    return frame
}

private func makeCapabilitiesReplyFrame(offset: UInt16, text: String) -> [UInt8] {
    let chunkBytes = Array(text.utf8)
    let bodyLen = UInt8(3 + chunkBytes.count)
    var frame: [UInt8] = [
        0x6E,
        0x80 | bodyLen,
        0xE3,
        UInt8((offset >> 8) & 0xFF),
        UInt8(offset & 0xFF),
    ]
    frame.append(contentsOf: chunkBytes)
    frame.append(DdcPacket.replyChecksum(forFrameWithoutChecksum: frame))
    return frame
}

private final class MockDdcTransport: DdcI2CTransport {
    let lock = NSLock()
    var writes: [[UInt8]] = []
    var writeHandler: ((_ chip: UInt32, _ dataAddr: UInt32, _ data: [UInt8]) -> Bool)?
    var readHandler: ((_ chip: UInt32, _ dataAddr: UInt32, _ length: Int) -> [UInt8]?)?

    func writeI2C(chipAddress: UInt32, dataAddress: UInt32, data: [UInt8]) -> Bool {
        lock.lock()
        writes.append(data)
        let handler = writeHandler
        lock.unlock()
        return handler?(chipAddress, dataAddress, data) ?? true
    }

    func readI2C(chipAddress: UInt32, dataAddress: UInt32, length: Int) -> [UInt8]? {
        lock.lock()
        let handler = readHandler
        lock.unlock()
        return handler?(chipAddress, dataAddress, length)
    }
}

private final class MockGammaHardware: SoftwareGammaHardware {
    var builtinIds: Set<CGDirectDisplayID> = [1]
    var edrHeadroomByDisplay: [CGDirectDisplayID: Double] = [:]
    var tables: [CGDirectDisplayID: SoftwareGammaTable] = [:]
    var appliedHistory: [(displayId: CGDirectDisplayID, table: SoftwareGammaTable)] = []
    var restoreColorSyncCount = 0
    var failApplyForIds: Set<CGDirectDisplayID> = []

    func isBuiltin(displayId: CGDirectDisplayID) -> Bool {
        displayId == 0 || builtinIds.contains(displayId)
    }

    func maximumEdrComponentValue(for displayId: CGDirectDisplayID) -> Double {
        edrHeadroomByDisplay[displayId] ?? 1.0
    }

    func captureTable(for displayId: CGDirectDisplayID) -> SoftwareGammaTable? {
        tables[displayId]
    }

    func applyTable(_ table: SoftwareGammaTable, to displayId: CGDirectDisplayID) -> Bool {
        if failApplyForIds.contains(displayId) {
            return false
        }
        tables[displayId] = table
        appliedHistory.append((displayId, table))
        return true
    }

    func restoreColorSyncSettings() {
        restoreColorSyncCount += 1
    }
}

func runDdcTests() {
    setbuf(stdout, nil)
    var passed = 0
    var failed = 0

    func check(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            fputs("  ✗ \(name): \(error)\n", stderr)
        }
    }

    print("DDC/CI & SoftwareGamma:")

    // MARK: 1. Packet building, XOR checksum, GetVCP reply parsing, normalization & blind-write state

    check("DDC/CI 帧构造与 XOR 校验和：GetVCP / SetVCP / CapabilitiesRequest 精确符合 MCCS 1.1") {
        // GetVCP(0x10): [0x82, 0x01, 0x10, 0x6E^0x51^0x82^0x01^0x10]
        let getLum = DdcPacket.buildGetVcp(code: DdcVcpCode.luminance)
        let expectedGetChk: UInt8 = 0x6E ^ 0x51 ^ 0x82 ^ 0x01 ^ 0x10
        try ddcExpectEqual(getLum, [0x82, 0x01, 0x10, expectedGetChk])

        // SetVCP(0x10, 0x00C8=200): [0x84, 0x03, 0x10, 0x00, 0xC8, chk]
        let setLum = DdcPacket.buildSetVcp(code: DdcVcpCode.luminance, value: 0x00C8)
        let expectedSetChk: UInt8 = 0x6E ^ 0x51 ^ 0x84 ^ 0x03 ^ 0x10 ^ 0x00 ^ 0xC8
        try ddcExpectEqual(setLum, [0x84, 0x03, 0x10, 0x00, 0xC8, expectedSetChk])

        // SetVCP(0x60, 0x000F=DP1)
        let setInput = DdcPacket.buildSetVcp(code: DdcVcpCode.inputSource, value: 0x000F)
        let expectedInputChk: UInt8 = 0x6E ^ 0x51 ^ 0x84 ^ 0x03 ^ 0x60 ^ 0x00 ^ 0x0F
        try ddcExpectEqual(setInput, [0x84, 0x03, 0x60, 0x00, 0x0F, expectedInputChk])

        // CapabilitiesRequest(offset=0x0020)
        let capReq = DdcPacket.buildCapabilitiesRequest(offset: 0x0020)
        let expectedCapChk: UInt8 = 0x6E ^ 0x51 ^ 0x83 ^ 0xF3 ^ 0x00 ^ 0x20
        try ddcExpectEqual(capReq, [0x83, 0xF3, 0x00, 0x20, expectedCapChk])
    }

    check("GetVCP 应答解析：校验和验证、正常读值、不支持码、VCP 失配与畸形包拒绝") {
        let okFrame = makeGetVcpReplyFrame(vcpCode: 0x10, maxValue: 255, currentValue: 128)
        try ddcExpect(DdcPacket.verifyReplyChecksum(okFrame), "合法应答校验和应通过")
        let parsed = DdcPacket.parseGetVcpReply(okFrame, expectedVcpCode: 0x10)
        guard case .success(let reading) = parsed else {
            throw DdcTestError(description: "应成功解析 GetVCP 应答，实际: \(parsed)")
        }
        try ddcExpectEqual(reading.vcpCode, 0x10)
        try ddcExpectEqual(reading.maxValue, 255)
        try ddcExpectEqual(reading.currentValue, 128)
        try ddcExpectEqual(reading.normalizedPercent, 50)

        let badChk = makeGetVcpReplyFrame(vcpCode: 0x10, corruptChecksum: true)
        try ddcExpect(!DdcPacket.verifyReplyChecksum(badChk), "篡改校验和应拒绝")
        if case .failure(.checksumMismatch) = DdcPacket.parseGetVcpReply(badChk, expectedVcpCode: 0x10) {
            // ok
        } else {
            throw DdcTestError(description: "篡改校验和应返回 checksumMismatch")
        }

        let unsupported = makeGetVcpReplyFrame(vcpCode: 0x62, resultCode: 0x01)
        try ddcExpectEqual(
            DdcPacket.parseGetVcpReply(unsupported, expectedVcpCode: 0x62),
            .failure(.unsupportedVcp(0x62))
        )

        let mismatched = makeGetVcpReplyFrame(vcpCode: 0x62)
        try ddcExpectEqual(
            DdcPacket.parseGetVcpReply(mismatched, expectedVcpCode: 0x10),
            .failure(.vcpCodeMismatch(expected: 0x10, actual: 0x62))
        )

        try ddcExpectEqual(DdcPacket.parseGetVcpReply([0x6E, 0x88, 0x02]), .failure(.tooShort))
    }

    check("数值归一化 DdcValueMapper：0..100 <-> 0..255 / 0..60 / 0..100 四舍五入与边界钳位") {
        // maxValue = 255
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 0, maxValue: 255), 0)
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 128, maxValue: 255), 50)
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 255, maxValue: 255), 100)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 0, maxValue: 255), 0)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 50, maxValue: 255), 128)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 100, maxValue: 255), 255)

        // maxValue = 60
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 30, maxValue: 60), 50)
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 60, maxValue: 60), 100)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 50, maxValue: 60), 30)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 25, maxValue: 60), 15)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 100, maxValue: 60), 60)

        // 越界钳位
        try ddcExpectEqual(DdcValueMapper.normalize(raw: 300, maxValue: 255), 100)
        try ddcExpectEqual(DdcValueMapper.normalize(raw: -5, maxValue: 100), 0)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: 150, maxValue: 60), 60)
        try ddcExpectEqual(DdcValueMapper.denormalize(percent: -10, maxValue: 60), 0)
    }

    check("静音控制状态机：支持 VCP 0x8D 发 1/2，不支持时回退音量归零并记忆原音量恢复") {
        var nativeMute = DdcAudioMuteState(supportsMuteVcp: true, isMuted: false, lastVolumePercent: 40)
        try ddcExpectEqual(nativeMute.toggleMute(), .writeMuteVcp(1, nextMuted: true))
        try ddcExpectEqual(nativeMute.toggleMute(), .writeMuteVcp(2, nextMuted: false))

        var softMute = DdcAudioMuteState(supportsMuteVcp: false, isMuted: false, lastVolumePercent: 64)
        try ddcExpectEqual(softMute.toggleMute(), .writeVolumePercent(0, nextMuted: true))
        try ddcExpectEqual(softMute.lastVolumePercent, 0)
        try ddcExpectEqual(softMute.toggleMute(), .writeVolumePercent(64, nextMuted: false))
        try ddcExpectEqual(softMute.lastVolumePercent, 64)
    }

    check("盲写本地缓存状态机：GetVCP 失败后由 SetVCP 维持盲写态，恢复可读后自动退出盲写") {
        var state = DdcBlindWriteState()
        try ddcExpectEqual(state.recordReadFailure(for: 0x10), nil)
        _ = state.recordWriteResult(vcpCode: 0x10, normalizedPercent: 72, succeeded: true, readFailedOrUnsupported: true)
        try ddcExpectEqual(state.isBlindWrite(for: 0x10), true)
        try ddcExpectEqual(state.cachedValue(for: 0x10), 72)
        try ddcExpectEqual(state.recordReadFailure(for: 0x10), 72)

        // 后续一旦 GetVCP 成功，自动退出盲写并更新 maxValue
        let reading = DdcVcpReading(vcpCode: 0x10, vcpType: 0, currentValue: 180, maxValue: 255)
        let norm = state.recordReadSuccess(reading)
        try ddcExpectEqual(norm, 71)
        try ddcExpectEqual(state.isBlindWrite(for: 0x10), false)
        try ddcExpectEqual(state.maxValue(for: 0x10), 255)
    }

    // MARK: 2. Capabilities chunk reassembly, 60(...) extraction, EDID vendor presets, custom ports & port anchoring

    check("MCCS Capabilities 多分片重组、model 与 60(...) 候选输入源解析") {
        let fullCap = "(prot(monitor)type(lcd)model(U2723QE)cmds(01 02 03 E3 F3)vcp(02 04 10 12 14(05 08 0B) 60(0F 10 11 12 1B) 62 8D))"
        let chunkSize = 24
        var assembler = DdcCapabilitiesAssembler()
        var offset = 0
        while offset < fullCap.count {
            let startIdx = fullCap.index(fullCap.startIndex, offsetBy: offset)
            let endIdx = fullCap.index(startIdx, offsetBy: min(chunkSize, fullCap.count - offset))
            let slice = String(fullCap[startIdx..<endIdx])
            let frame = makeCapabilitiesReplyFrame(offset: UInt16(offset), text: slice)
            guard case .success(let chunk) = DdcPacket.parseCapabilitiesReply(frame) else {
                throw DdcTestError(description: "Capabilities 分片解析失败 offset=\(offset)")
            }
            let keepGoing = assembler.append(chunk)
            try ddcExpect(keepGoing, "非空分片应继续拉取")
            offset += slice.utf8.count
        }
        // 空分片终止
        let eofFrame = makeCapabilitiesReplyFrame(offset: UInt16(offset), text: "")
        guard case .success(let eofChunk) = DdcPacket.parseCapabilitiesReply(eofFrame) else {
            throw DdcTestError(description: "EOF 分片解析失败")
        }
        try ddcExpectEqual(assembler.append(eofChunk), false)
        try ddcExpectEqual(assembler.isComplete, true)
        try ddcExpectEqual(assembler.assembledString, fullCap)

        let parsed = DdcCapabilitiesParser.parse(assembler.assembledString)
        try ddcExpectEqual(parsed.modelName, "U2723QE")
        try ddcExpect(parsed.supportedVcpCodes.contains(0x10), "应识别 0x10 亮度")
        try ddcExpect(parsed.supportedVcpCodes.contains(0x60), "应识别 0x60 输入源")
        try ddcExpect(parsed.supportedVcpCodes.contains(0x62), "应识别 0x62 音量")
        try ddcExpect(parsed.supportedVcpCodes.contains(0x8D), "应识别 0x8D 静音")
        try ddcExpect(!parsed.supportedVcpCodes.contains(0x05), "不应把 14(05 08 0B) 嵌套值误判为顶层 VCP")
        try ddcExpectEqual(parsed.inputSourceCodes, [0x0F, 0x10, 0x11, 0x12, 0x1B])
    }

    check("EDID 品牌识别、预设兜底、自定义端口代码覆盖与本地端口自动锚定") {
        // EDID PNP 解码
        try ddcExpectEqual(DdcEdidVendor.decodePnpCode(vendorId: 0x10AC), "DEL")
        try ddcExpectEqual(DdcEdidVendor.decodePnpCode(vendorId: 0x1E6D), "GSM")
        try ddcExpectEqual(DdcEdidVendor.decodePnpCode(vendorId: 0x09D1), "BNQ")
        try ddcExpectEqual(DdcEdidVendor.decodePnpCode(vendorId: 0x4C2D), "SAM")
        try ddcExpectEqual(DdcEdidVendor.decodePnpCode(vendorId: 0x61A9), "XMI")

        // 用户自定义输入码解析（hex 与 decimal）
        try ddcExpectEqual(DdcCustomInputPort.parseCode("0x1B"), 0x1B)
        try ddcExpectEqual(DdcCustomInputPort.parseCode("1B"), 0x1B)
        try ddcExpectEqual(DdcCustomInputPort.parseCode("0x0f"), 0x0F)
        try ddcExpectEqual(DdcCustomInputPort.parseCode("27"), 27)
        try ddcExpectEqual(DdcCustomInputPort.parseCode("invalid"), nil)

        // Capabilities 缺失时回退品牌预设 + 覆盖标签 + 新增自定义端口 + 锚定本机口
        let customPorts = [
            DdcCustomInputPort(code: 0x0F, label: "Mac Studio (DP)"),
            DdcCustomInputPort(code: 0xD0, label: "雷电 USB-C"),
        ]
        let options = DdcInputPresetCatalog.resolveInputOptions(
            vendorId: 0x1E6D, // LG
            capabilityInputCodes: [],
            anchoredLocalCode: 0x0F,
            transportFamily: .dp,
            customPorts: customPorts,
            hiddenPresetCodes: [0x12]
        )
        try ddcExpectEqual(options.map(\.code), [0x0F, 0x11, 0x1B, 0xD0])
        try ddcExpectEqual(options[0].label, "Mac Studio (DP)")
        try ddcExpectEqual(options[0].isAnchoredLocal, true)
        try ddcExpectEqual(options[3].label, "雷电 USB-C")
        try ddcExpectEqual(options[3].isCustom, true)

        // EDID 标识与本机端口锚定（过滤高字节标志位，如 0x010F -> 0x0F）
        let anchor = DdcLocalPortAnchor.build(
            vendorId: 0x10AC,
            modelId: 0x41F2,
            serialNumber: 0x001234AB,
            observedVcp60: 0x010F,
            previouslyAnchoredCode: nil,
            transportFamily: .dp
        )
        try ddcExpectEqual(anchor.edidDisplayKey, "10AC:41F2:001234AB")
        try ddcExpectEqual(anchor.anchoredLocalInputCode, 0x0F)
        try ddcExpectEqual(anchor.transportFamily, .dp)
    }

    // MARK: 3. DdcSyncQueue coalescing, >= 50ms pacing & 120ms read timeout fallback

    check("DdcSyncQueue 同 VCP 最新值合并：连续滑动只写最新值，不同 VCP 互不覆盖") {
        let transport = MockDdcTransport()
        let firstWriteStarted = DispatchSemaphore(value: 0)
        let releaseFirstWrite = DispatchSemaphore(value: 0)
        let allDone = DispatchSemaphore(value: 0)
        var outcomes: [(code: UInt8, outcome: DdcWriteOutcome)] = []
        let outcomeLock = NSLock()
        var writeCount = 0

        transport.writeHandler = { _, _, _ in
            outcomeLock.lock()
            writeCount += 1
            let isFirst = (writeCount == 1)
            outcomeLock.unlock()
            if isFirst {
                firstWriteStarted.signal()
                _ = releaseFirstWrite.wait(timeout: .now() + 2.0)
            }
            return true
        }

        let timing = DdcSyncTiming(minOperationInterval: 0.001, readSettleDelay: 0.001, readTimeout: 0.05, writeRetryCount: 1, readRetryCount: 1)
        let cbQueue = DispatchQueue(label: "test.ddc.coalesce.cb")
        let queue = DdcSyncQueue(transport: transport, timing: timing, label: "test.ddc.coalesce", callbackQueue: cbQueue, sleep: { _ in })

        queue.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: 20)
        try ddcExpect(firstWriteStarted.wait(timeout: .now() + 1.0) == .success, "第一笔 I2C 写入应开始")

        // 第一笔执行中，连续入队 3 次亮度与 1 次音量：亮度应合并为最终 85，音量 45 独立保留
        var supersededCount = 0
        queue.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: 40) { outcome in
            if outcome == .superseded { outcomeLock.lock(); supersededCount += 1; outcomeLock.unlock() }
        }
        queue.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: 60) { outcome in
            if outcome == .superseded { outcomeLock.lock(); supersededCount += 1; outcomeLock.unlock() }
        }
        queue.enqueueSetNormalized(code: DdcVcpCode.luminance, percent: 85) { outcome in
            outcomeLock.lock()
            outcomes.append((DdcVcpCode.luminance, outcome))
            let done = outcomes.count == 2
            outcomeLock.unlock()
            if done { allDone.signal() }
        }
        queue.enqueueSetNormalized(code: DdcVcpCode.audioVolume, percent: 45) { outcome in
            outcomeLock.lock()
            outcomes.append((DdcVcpCode.audioVolume, outcome))
            let done = outcomes.count == 2
            outcomeLock.unlock()
            if done { allDone.signal() }
        }

        releaseFirstWrite.signal()
        try ddcExpect(allDone.wait(timeout: .now() + 2.0) == .success, "合并后的亮度与音量写入应全部完成")

        // 总 I2C 写入次数应为 3（首笔 20 + 合并后亮度 85 + 独立音量 45），中间值 40/60 被彻底合并
        transport.lock.lock()
        let sentPackets = transport.writes
        transport.lock.unlock()
        try ddcExpectEqual(sentPackets.count, 3)
        try ddcExpectEqual(sentPackets[0], DdcPacket.buildSetVcp(code: 0x10, value: 20))
        try ddcExpectEqual(sentPackets[1], DdcPacket.buildSetVcp(code: 0x10, value: 85))
        try ddcExpectEqual(sentPackets[2], DdcPacket.buildSetVcp(code: 0x62, value: 45))
        try ddcExpectEqual(supersededCount, 2)
    }

    check("DdcSyncQueue 强制 ≥50ms 操作间隔与 120ms 读超时盲写缓存回退") {
        // 1. 虚拟时钟精确验证默认 50ms 最小操作间隔
        let clockLock = NSLock()
        var virtualNow: TimeInterval = 100.0
        var sleepIntervals: [TimeInterval] = []
        var writeTimestamps: [TimeInterval] = []

        let pacedTransport = MockDdcTransport()
        pacedTransport.writeHandler = { _, _, _ in
            clockLock.lock()
            writeTimestamps.append(virtualNow)
            virtualNow += 0.005 // 模拟 5ms I2C 写入耗时
            clockLock.unlock()
            return true
        }

        let pacedQueue = DdcSyncQueue(
            transport: pacedTransport,
            timing: DdcSyncTiming(minOperationInterval: 0.050, readSettleDelay: 0.040, readTimeout: 0.120, writeRetryCount: 1, readRetryCount: 1),
            label: "test.ddc.pacing",
            callbackQueue: DispatchQueue(label: "test.ddc.pacing.cb"),
            now: {
                clockLock.lock(); defer { clockLock.unlock() }
                return virtualNow
            },
            sleep: { dt in
                clockLock.lock()
                sleepIntervals.append(dt)
                virtualNow += dt
                clockLock.unlock()
            }
        )

        _ = pacedQueue.writeVcpSync(code: 0x10, rawValue: 30, normalizedPercent: 30)
        _ = pacedQueue.writeVcpSync(code: 0x10, rawValue: 60, normalizedPercent: 60)
        _ = pacedQueue.writeVcpSync(code: 0x62, rawValue: 50, normalizedPercent: 50)

        try ddcExpectEqual(writeTimestamps.count, 3)
        try ddcExpect(writeTimestamps[1] - writeTimestamps[0] >= 0.050 - 0.0001, "连续 I2C 操作间隔必须 ≥ 50ms")
        try ddcExpect(writeTimestamps[2] - writeTimestamps[1] >= 0.050 - 0.0001, "第三次 I2C 操作间隔必须 ≥ 50ms")
        try ddcExpect(sleepIntervals.allSatisfy { $0 >= 0.049 }, "限频等待应补足 50ms 间隔")

        // 2. 模拟挂死读操作触发 120ms 硬超时，并在有盲写缓存时优雅回退
        let hangingTransport = MockDdcTransport()
        hangingTransport.writeHandler = { _, _, _ in true }
        hangingTransport.readHandler = { _, _, _ in
            Thread.sleep(forTimeInterval: 0.35) // 远超 120ms 超时阈值
            return nil
        }

        let timeoutQueue = DdcSyncQueue(
            transport: hangingTransport,
            timing: DdcSyncTiming(minOperationInterval: 0.005, readSettleDelay: 0.005, readTimeout: 0.120, writeRetryCount: 1, readRetryCount: 1),
            label: "test.ddc.timeout",
            callbackQueue: DispatchQueue(label: "test.ddc.timeout.cb")
        )

        let t0 = ProcessInfo.processInfo.systemUptime
        let firstRead = timeoutQueue.readVcpSync(code: DdcVcpCode.luminance)
        let elapsed = ProcessInfo.processInfo.systemUptime - t0
        try ddcExpectEqual(firstRead, .timedOut)
        try ddcExpect(elapsed >= 0.10 && elapsed < 0.30, "读超时应在 ~120ms 附近熔断而非死等 350ms（实测 \(elapsed)s）")

        // 盲写成功后，再次读取超时应返回本地盲写缓存值
        let writeRes = timeoutQueue.writeVcpSync(code: DdcVcpCode.luminance, rawValue: 66, normalizedPercent: 66)
        guard case .succeeded(let pct, _) = writeRes else {
            throw DdcTestError(description: "盲写 SetVCP 应成功，实际: \(writeRes)")
        }
        try ddcExpectEqual(pct, 66)

        let secondRead = timeoutQueue.readVcpSync(code: DdcVcpCode.luminance)
        try ddcExpectEqual(secondRead, .blindWriteCache(vcpCode: DdcVcpCode.luminance, normalizedPercent: 66))
    }

    // MARK: 4. 3-tier backend routing, IORegistry dual-monitor isolation & SoftwareGamma LUT round-trip

    check("3 级后端路由分类与音量键按屏接管策略：Smart vs DDC vs SoftwareGamma") {
        let builtin = SystemDisplayInfo(id: 1, name: "内置显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964)
        let virtualExt = SystemDisplayInfo(id: 2, name: "Virtual", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, isVirtual: true)
        let smartExt = SystemDisplayInfo(id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 3840, height: 2160, vendorId: 0x61A9, modelId: 0x27B3)
        let genericExt = SystemDisplayInfo(id: 4, name: "DELL U2723QE", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 3840, height: 2160, vendorId: 0x10AC, modelId: 0x41F2, serialNumber: 0x00001234, transportFamily: .dp)

        try ddcExpectEqual(DisplayBackendClassifier.classify(display: builtin, probeResult: nil), nil)
        try ddcExpectEqual(DisplayBackendClassifier.classify(display: virtualExt, probeResult: nil), nil)
        try ddcExpectEqual(DisplayBackendClassifier.classify(display: smartExt, probeResult: nil), .smart)

        let anchor = DdcLocalPortAnchor(edidDisplayKey: genericExt.edidDisplayKey, anchoredLocalInputCode: 0x0F, transportFamily: .dp)
        let ddcOkProbe = DdcProbeResult(
            displayId: 4,
            hasI2CTransport: true,
            capabilities: DdcCapabilitiesSummary(supportsBrightness: true, supportsVolume: true, supportsMuteVcp: true, supportsInputSwitch: true),
            initialBrightnessPercent: 60,
            initialVolumePercent: 30,
            initialMuted: false,
            localPortAnchor: anchor
        )
        let ddcDeadProbe = DdcProbeResult(
            displayId: 4,
            hasI2CTransport: false,
            capabilities: .none,
            initialBrightnessPercent: nil,
            initialVolumePercent: nil,
            initialMuted: nil,
            localPortAnchor: anchor
        )

        try ddcExpectEqual(DisplayBackendClassifier.classify(display: genericExt, probeResult: ddcOkProbe), .ddc)
        try ddcExpectEqual(DisplayBackendClassifier.classify(display: genericExt, probeResult: ddcOkProbe, userForceSoftwareGamma: true), .softwareGamma)
        try ddcExpectEqual(DisplayBackendClassifier.classify(display: genericExt, probeResult: ddcDeadProbe), .softwareGamma)
        try ddcExpectEqual(DisplayBackendClassifier.classify(display: genericExt, probeResult: nil), .softwareGamma)

        var settings = DdcDisplaySettings(displayKey: genericExt.stableSettingsKey, edidDisplayKey: genericExt.edidDisplayKey)
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptVolumeKeys(backend: .ddc, capabilities: ddcOkProbe.capabilities, settings: settings), true)
        settings.captureVolumeKeys = false
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptVolumeKeys(backend: .ddc, capabilities: ddcOkProbe.capabilities, settings: settings), false)
        settings.captureVolumeKeys = true
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptVolumeKeys(backend: .softwareGamma, capabilities: ddcOkProbe.capabilities, settings: settings), false)
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptBrightnessKeys(backend: .ddc), true)
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptBrightnessKeys(backend: .softwareGamma), true)
    }

    check("IORegistry 双同款显示器隔离匹配：dispext0/dcpext0 与 dispext1/dcpext1 绝不串扰且排除 Embedded") {
        let candidates = [
            DdcRegistryProxyCandidate(
                index: 0,
                path: "IOService:/AppleARMPE/arm-io@10F00000/AppleT600xIO/dcp@231C00000/DCPAVServiceProxy",
                locationProperty: "Embedded",
                vendorId: 0x0610,
                productId: 0xA050,
                serialNumber: 0
            ),
            DdcRegistryProxyCandidate(
                index: 1,
                path: "IOService:/AppleARMPE/arm-io@10F00000/AppleT600xIO/dcpext0@28DC00000/AppleDCPLink/DCPAVServiceProxy",
                locationProperty: "External",
                vendorId: 0x10AC,
                productId: 0x41F2,
                serialNumber: 0
            ),
            DdcRegistryProxyCandidate(
                index: 2,
                path: "IOService:/AppleARMPE/arm-io@10F00000/AppleT600xIO/dcpext1@28FC00000/AppleDCPLink/DCPAVServiceProxy",
                locationProperty: "External",
                vendorId: 0x10AC,
                productId: 0x41F2,
                serialNumber: 0
            ),
        ]

        let loc0 = "IOService:/AppleARMPE/arm-io@10F00000/AppleT600xIO/dispext0@288000000/AppleCLCD2"
        let loc1 = "IOService:/AppleARMPE/arm-io@10F00000/AppleT600xIO/dispext1@28A000000/AppleCLCD2"

        let match0 = DdcRegistryPathMatcher.matchCandidateIndex(
            ioDisplayLocation: loc0, vendorId: 0x10AC, modelId: 0x41F2, serialNumber: 0, candidates: candidates
        )
        let match1 = DdcRegistryPathMatcher.matchCandidateIndex(
            ioDisplayLocation: loc1, vendorId: 0x10AC, modelId: 0x41F2, serialNumber: 0, candidates: candidates
        )
        try ddcExpectEqual(match0, 1, "dispext0 必须精准匹配 dcpext0")
        try ddcExpectEqual(match1, 2, "dispext1 必须精准匹配 dcpext1")
    }

    check("SoftwareGammaDimmer：原始 LUT 单次捕获、0..100 平滑缩放、软熄屏与 restoreAll() 100% 往返还原") {
        let hw = MockGammaHardware()
        let original = SoftwareGammaTable(
            red: [0.0, 0.25, 0.50, 0.80, 1.0],
            green: [0.0, 0.20, 0.45, 0.75, 0.95],
            blue: [0.0, 0.15, 0.40, 0.70, 0.90]
        )
        hw.tables[1] = SoftwareGammaTable.identity(count: 5) // 内置屏
        hw.tables[4] = original

        let dimmer = SoftwareGammaDimmer(hardware: hw)

        // 拒绝触碰内置屏
        try ddcExpectEqual(dimmer.setBrightness(50, for: 1), false)
        try ddcExpectEqual(hw.appliedHistory.count, 0)

        // 连续多次调光（60 -> 1 -> 0 软熄屏 -> 10 唤醒 -> 100 满亮）必须始终基于 original 缩放，无累积误差
        try ddcExpectEqual(dimmer.setBrightness(60, for: 4), true)
        try ddcExpectEqual(dimmer.currentBrightness(for: 4), 60)
        let at60 = hw.tables[4]!
        try ddcExpect(at60.red[4] > 0.5 && at60.red[4] < 0.8, "60% 亮度应处于中间缩放区间")

        try ddcExpectEqual(dimmer.setBrightness(1, for: 4), true)
        let at1 = hw.tables[4]!
        try ddcExpect(at1.red[4] > 0.05 && at1.red[4] < 0.2, "1% 亮度应保留可读底光而非纯黑")

        // 3 秒长按软熄屏：全 0 纯黑
        try ddcExpectEqual(dimmer.setBrightness(0, for: 4), true)
        let at0 = hw.tables[4]!
        try ddcExpectEqual(at0.red, [0, 0, 0, 0, 0])
        try ddcExpectEqual(at0.green, [0, 0, 0, 0, 0])
        try ddcExpectEqual(at0.blue, [0, 0, 0, 0, 0])

        // 100% 必须精确还原至原始未修改基线 LUT
        try ddcExpectEqual(dimmer.setBrightness(100, for: 4), true)
        try ddcExpectEqual(hw.tables[4], original)

        // 再次压暗后调用 restoreAll()：100% 恢复原始基线 LUT 并清空状态
        try ddcExpectEqual(dimmer.setBrightness(35, for: 4), true)
        try ddcExpectEqual(dimmer.hasModifiedDisplays, true)
        dimmer.restoreAll()
        try ddcExpectEqual(hw.tables[4], original)
        try ddcExpectEqual(dimmer.hasModifiedDisplays, false)
        try ddcExpectEqual(dimmer.currentBrightness(for: 4), nil)
    }

    check("DdcDriverMac.probe 端到端探测：完整能力读取 + 盲写降级 + DdcSettingsStore 持久化往返") {
        let transport = MockDdcTransport()
        let capStr = "(prot(monitor)model(DELL U2723QE)vcp(10 60(0F 11 12 1B) 62 8D))"
        var lastRequestedVcp: UInt8 = 0
        var lastRequestedCapOffset: UInt16?

        transport.writeHandler = { _, _, data in
            // data = [len|0x80, opcode, ...]
            if data.count >= 3 && data[1] == DdcProtocolConstants.opcodeGetVcp {
                lastRequestedVcp = data[2]
                lastRequestedCapOffset = nil
            } else if data.count >= 4 && data[1] == DdcProtocolConstants.opcodeCapabilitiesRequest {
                lastRequestedCapOffset = (UInt16(data[2]) << 8) | UInt16(data[3])
            }
            return true
        }
        transport.readHandler = { _, _, _ in
            if let off = lastRequestedCapOffset {
                let bytes = Array(capStr.utf8)
                let start = Int(off)
                if start >= bytes.count {
                    return makeCapabilitiesReplyFrame(offset: off, text: "")
                }
                let end = min(start + 24, bytes.count)
                let slice = String(decoding: bytes[start..<end], as: UTF8.self)
                return makeCapabilitiesReplyFrame(offset: off, text: slice)
            }
            switch lastRequestedVcp {
            case DdcVcpCode.luminance:
                return makeGetVcpReplyFrame(vcpCode: 0x10, maxValue: 255, currentValue: 204) // 80%
            case DdcVcpCode.audioVolume:
                return makeGetVcpReplyFrame(vcpCode: 0x62, maxValue: 60, currentValue: 30)   // 50%
            case DdcVcpCode.audioMute:
                return makeGetVcpReplyFrame(vcpCode: 0x8D, maxValue: 2, currentValue: 2)     // Unmuted
            case DdcVcpCode.inputSource:
                return makeGetVcpReplyFrame(vcpCode: 0x60, maxValue: 0xFF, currentValue: 0x0F) // DP1
            default:
                return makeGetVcpReplyFrame(vcpCode: lastRequestedVcp, resultCode: 0x01)
            }
        }

        let display = SystemDisplayInfo(
            id: 42,
            name: "DELL U2723QE",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: true,
            width: 3840,
            height: 2160,
            vendorId: 0x10AC,
            modelId: 0x41F2,
            serialNumber: 0x00AABBCC,
            displayUUID: "DELL-UUID-01",
            transportFamily: .dp
        )

        let queue = DdcSyncQueue(
            transport: transport,
            timing: DdcSyncTiming(minOperationInterval: 0.001, readSettleDelay: 0.001, readTimeout: 0.1, writeRetryCount: 1, readRetryCount: 1),
            label: "test.ddc.probe",
            callbackQueue: DispatchQueue(label: "test.ddc.probe.cb"),
            sleep: { _ in }
        )

        let probe = DdcDriverMac.probe(display: display, queue: queue)
        try ddcExpectEqual(probe.ddcBrightnessAvailable, true)
        try ddcExpectEqual(probe.capabilities.supportsBrightness, true)
        try ddcExpectEqual(probe.capabilities.brightnessMax, 255)
        try ddcExpectEqual(probe.initialBrightnessPercent, 80)
        try ddcExpectEqual(probe.capabilities.supportsVolume, true)
        try ddcExpectEqual(probe.capabilities.volumeMax, 60)
        try ddcExpectEqual(probe.initialVolumePercent, 50)
        try ddcExpectEqual(probe.capabilities.supportsMuteVcp, true)
        try ddcExpectEqual(probe.initialMuted, false)
        try ddcExpectEqual(probe.capabilities.supportsInputSwitch, true)
        try ddcExpectEqual(probe.capabilities.detectedInputCodes, [0x0F, 0x11, 0x12, 0x1B])
        try ddcExpectEqual(probe.localPortAnchor.edidDisplayKey, "10AC:41F2:00AABBCC")
        try ddcExpectEqual(probe.localPortAnchor.anchoredLocalInputCode, 0x0F)

        // DdcSettingsStore 持久化往返
        let suite = "com.midisplay.test.ddcSettings.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let store = DdcSettingsStore(defaults: defaults)
        var settings = store.settings(for: display)
        settings.customName = "办公主屏"
        settings.captureVolumeKeys = false
        settings.forceSoftwareGamma = true
        settings.customInputPorts = [DdcCustomInputPort(code: 0x1B, label: "MacBook USB-C")]
        settings.lastAnchoredLocalInputCode = 0x0F
        store.save(settings)

        let reloaded = DdcSettingsStore(defaults: defaults).settings(for: display)
        try ddcExpectEqual(reloaded, settings)
    }

    // MARK: 5. Tier 0 DisplayServices, No-75-Blind-Write Probe, VCP 0x12 Contrast, Intel Bus Scan, Tier 3/4 Policy & 16-bit/0xF4 Spec

    check("Tier 0 BuiltinDisplayServicesDriver：符号缺失回退、成功读写与防双重步进判定") {
        // 1. 符号缺失 / 不可用时优雅回退且零崩溃
        let missingTransport = ClosureDisplayServicesTransport(isAvailable: false, getter: nil, setter: nil)
        let missingDriver = BuiltinDisplayServicesDriver(transport: missingTransport)
        try ddcExpectEqual(missingDriver.isAvailable, false)
        try ddcExpectEqual(missingDriver.readBrightness(for: 1), nil)
        try ddcExpectEqual(missingDriver.readBrightnessPercent(for: 1), nil)
        try ddcExpectEqual(missingDriver.writeBrightness(0.5, for: 1), false)
        try ddcExpectEqual(missingDriver.writeBrightnessPercent(50, for: 1), false)

        // 2. 动态绑定非零错误码优雅回退
        let failingTransport = ClosureDisplayServicesTransport(
            isAvailable: true,
            getter: { _, _ in -536870212 },
            setter: { _, _ in -536870212 }
        )
        let failingDriver = BuiltinDisplayServicesDriver(transport: failingTransport)
        try ddcExpectEqual(failingDriver.readBrightness(for: 1), nil)
        try ddcExpectEqual(failingDriver.writeBrightnessPercent(60, for: 1), false)

        // 3. 正常读写与 0..1 / 0..100 边界钳位
        var storedBrightness: [CGDirectDisplayID: Float] = [10: 0.64]
        let okTransport = ClosureDisplayServicesTransport(
            isAvailable: true,
            getter: { id, outPtr in
                guard let v = storedBrightness[id] else { return -1 }
                outPtr.pointee = v
                return 0
            },
            setter: { id, val in
                storedBrightness[id] = val
                return 0
            }
        )
        let okDriver = BuiltinDisplayServicesDriver(transport: okTransport)
        try ddcExpectEqual(okDriver.isAvailable, true)
        try ddcExpectEqual(okDriver.readBrightnessPercent(for: 10), 64)
        try ddcExpectEqual(okDriver.probeBrightnessControl(for: 10), 64)
        try ddcExpectEqual(okDriver.writeBrightnessPercent(120, for: 10), true)
        try ddcExpectEqual(okDriver.readBrightnessPercent(for: 10), 100)
        try ddcExpectEqual(okDriver.writeBrightnessPercent(-5, for: 10), true)
        try ddcExpectEqual(okDriver.readBrightnessPercent(for: 10), 0)
        try ddcExpectEqual(okDriver.writeBrightnessPercent(42, for: 10), true)
        try ddcExpectEqual(okDriver.readBrightnessPercent(for: 10), 42)
        // 无效 displayId == 0 拒绝
        try ddcExpectEqual(okDriver.readBrightness(for: 0), nil)
        try ddcExpectEqual(okDriver.writeBrightnessPercent(50, for: 0), false)

        // 4. 内屏与 Apple Studio Display / XDR 防双重步进判定
        let builtin = SystemDisplayInfo(id: 1, name: "内置视网膜显示器", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964, vendorId: 0x0610)
        let studioDisplay = SystemDisplayInfo(id: 2, name: "Studio Display", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 5120, height: 2880, vendorId: 0x0610, modelId: 0xAE2F)
        let dellDisplay = SystemDisplayInfo(id: 3, name: "DELL U2723QE", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 3840, height: 2160, vendorId: 0x10AC, modelId: 0x41F2)

        try ddcExpectEqual(BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(builtin), true)
        try ddcExpectEqual(BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(studioDisplay), true)
        try ddcExpectEqual(BuiltinDisplayServicesDriver.isBuiltinOrAppleNativeBrightnessDisplay(dellDisplay), false)
        try ddcExpectEqual(BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: builtin), true)
        try ddcExpectEqual(BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: studioDisplay), true)
        try ddcExpectEqual(BuiltinDisplayServicesDriver.shouldAvoidDoubleBrightnessStep(for: dellDisplay), false)
    }

    check("DdcDriverMac.probe 严禁盲写 SetVCP(0x10, 75)：仅 MCCS 含 10 时基于记忆值开放盲写，无 10 时拒绝盲写") {
        let display = SystemDisplayInfo(
            id: 50,
            name: "Portable USB-C Monitor",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 2560,
            height: 1600,
            vendorId: 0x1E6D,
            modelId: 0x5B11,
            serialNumber: 0x00007777,
            transportFamily: .dp
        )

        func runProbeWithCapabilities(_ capString: String?, rememberedBrightness: Int? = nil) -> (DdcProbeResult, [[UInt8]]) {
            let transport = MockDdcTransport()
            var lastCapOffset: UInt16?
            transport.writeHandler = { _, _, data in
                if data.count >= 4 && data[1] == DdcProtocolConstants.opcodeCapabilitiesRequest {
                    lastCapOffset = (UInt16(data[2]) << 8) | UInt16(data[3])
                } else {
                    lastCapOffset = nil
                }
                return true
            }
            transport.readHandler = { _, _, _ in
                if let off = lastCapOffset, let capString {
                    let bytes = Array(capString.utf8)
                    let start = Int(off)
                    if start >= bytes.count {
                        return makeCapabilitiesReplyFrame(offset: off, text: "")
                    }
                    let end = min(start + 24, bytes.count)
                    let slice = String(decoding: bytes[start..<end], as: UTF8.self)
                    return makeCapabilitiesReplyFrame(offset: off, text: slice)
                }
                // 所有 GetVCP 读取全部返回 nil（模拟只写屏或无 DDC 屏）
                return nil
            }
            let queue = DdcSyncQueue(
                transport: transport,
                timing: DdcSyncTiming(minOperationInterval: 0.001, readSettleDelay: 0.001, readTimeout: 0.05, writeRetryCount: 1, readRetryCount: 1),
                label: "test.ddc.noblind75",
                callbackQueue: DispatchQueue(label: "test.ddc.noblind75.cb"),
                sleep: { _ in }
            )
            let result = DdcDriverMac.probe(
                display: display,
                queue: queue,
                rememberedBrightnessPercent: rememberedBrightness
            )
            transport.lock.lock()
            let writes = transport.writes
            transport.lock.unlock()
            return (result, writes)
        }

        // Case A: GetVCP(0x10) 失败，但 MCCS Capabilities 明确包含 10 -> 开放基于记忆值的盲写，但严禁发送 SetVCP(0x10, 75)
        let (with10Result, with10Writes) = runProbeWithCapabilities(
            "(prot(monitor)model(LG-WO)vcp(10 12 60(0F 11 1B)))",
            rememberedBrightness: 62
        )
        let setVcpPacketsA = with10Writes.filter { $0.count >= 2 && $0[1] == DdcProtocolConstants.opcodeSetVcp }
        try ddcExpectEqual(setVcpPacketsA.count, 0, "probe 绝不允许发送任何 SetVCP（严禁盲写 75%）")
        try ddcExpectEqual(with10Result.ddcBrightnessAvailable, true)
        try ddcExpectEqual(with10Result.capabilities.supportsBrightness, true)
        try ddcExpectEqual(with10Result.capabilities.isBrightnessReadable, false)
        try ddcExpectEqual(with10Result.capabilities.isBlindWriteBrightness, true)
        try ddcExpectEqual(with10Result.capabilities.recommendsSoftwareOverlayFallback, true)
        try ddcExpectEqual(with10Result.initialBrightnessPercent, 62, "应使用记忆亮度值而非硬编码 75")
        try ddcExpectEqual(with10Result.capabilities.supportsContrast, true)
        try ddcExpectEqual(with10Result.capabilities.isBlindWriteContrast, true)

        // Case B: GetVCP(0x10) 失败，且 MCCS Capabilities 不含 10 -> 拒绝开放盲写，且严禁发送 SetVCP
        let (without10Result, without10Writes) = runProbeWithCapabilities(
            "(prot(monitor)model(NoLum)vcp(04 60(0F 11)))"
        )
        let setVcpPacketsB = without10Writes.filter { $0.count >= 2 && $0[1] == DdcProtocolConstants.opcodeSetVcp }
        try ddcExpectEqual(setVcpPacketsB.count, 0, "无 0x10 能力时也绝不允许发送 SetVCP")
        try ddcExpectEqual(without10Result.ddcBrightnessAvailable, false)
        try ddcExpectEqual(without10Result.capabilities.supportsBrightness, false)
        try ddcExpectEqual(without10Result.capabilities.isBlindWriteBrightness, false)
        try ddcExpectEqual(without10Result.capabilities.recommendsSoftwareOverlayFallback, true)

        // Case C: GetVCP(0x10) 与 Capabilities 均失败 -> 拒绝开放盲写，且严禁发送 SetVCP
        let (deadResult, deadWrites) = runProbeWithCapabilities(nil)
        let setVcpPacketsC = deadWrites.filter { $0.count >= 2 && $0[1] == DdcProtocolConstants.opcodeSetVcp }
        try ddcExpectEqual(setVcpPacketsC.count, 0)
        try ddcExpectEqual(deadResult.ddcBrightnessAvailable, false)
        try ddcExpectEqual(deadResult.capabilities.supportsBrightness, false)
    }

    check("VCP 0x12 硬件对比度包构造、探测与 DdcSyncQueue 读写 + Intel 多总线选择") {
        // 1. VCP 0x12 帧构造与校验和
        try ddcExpectEqual(DdcVcpCode.contrast, 0x12)
        let getContrast = DdcPacket.buildGetVcp(code: DdcVcpCode.contrast)
        try ddcExpectEqual(getContrast, [0x82, 0x01, 0x12, 0x6E ^ 0x51 ^ 0x82 ^ 0x01 ^ 0x12])
        let setContrast = DdcPacket.buildSetVcp(code: DdcVcpCode.contrast, value: 0x0046) // 70
        try ddcExpectEqual(setContrast, [0x84, 0x03, 0x12, 0x00, 0x46, 0x6E ^ 0x51 ^ 0x84 ^ 0x03 ^ 0x12 ^ 0x00 ^ 0x46])

        // 2. 端到端探测 VCP 0x12 与通过 DdcSyncQueue 写入对比度（支持非 100 上限缩放）
        let transport = MockDdcTransport()
        var lastVcp: UInt8 = 0
        var contrastRaw: UInt16 = 150 // max=200 -> 75%
        transport.writeHandler = { _, _, data in
            if data.count >= 3 && data[1] == DdcProtocolConstants.opcodeGetVcp {
                lastVcp = data[2]
            } else if data.count >= 5 && data[1] == DdcProtocolConstants.opcodeSetVcp && data[2] == DdcVcpCode.contrast {
                contrastRaw = (UInt16(data[3]) << 8) | UInt16(data[4])
            }
            return true
        }
        transport.readHandler = { _, _, _ in
            switch lastVcp {
            case DdcVcpCode.luminance:
                return makeGetVcpReplyFrame(vcpCode: 0x10, maxValue: 100, currentValue: 80)
            case DdcVcpCode.contrast:
                return makeGetVcpReplyFrame(vcpCode: 0x12, maxValue: 200, currentValue: contrastRaw)
            default:
                return makeGetVcpReplyFrame(vcpCode: lastVcp, resultCode: 0x01)
            }
        }
        let queue = DdcSyncQueue(
            transport: transport,
            timing: DdcSyncTiming(minOperationInterval: 0.001, readSettleDelay: 0.001, readTimeout: 0.1, writeRetryCount: 1, readRetryCount: 1),
            label: "test.ddc.contrast",
            callbackQueue: DispatchQueue(label: "test.ddc.contrast.cb"),
            sleep: { _ in }
        )
        let display = SystemDisplayInfo(id: 60, name: "DELL", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 3840, height: 2160, vendorId: 0x10AC, modelId: 0x41F2)
        let probe = DdcDriverMac.probe(display: display, queue: queue)
        try ddcExpectEqual(probe.capabilities.supportsContrast, true)
        try ddcExpectEqual(probe.capabilities.contrastMax, 200)
        try ddcExpectEqual(probe.initialContrastPercent, 75)

        let writeDone = DispatchSemaphore(value: 0)
        var writeOutcome: DdcWriteOutcome?
        queue.enqueueSetContrast(percent: 50) { outcome in
            writeOutcome = outcome
            writeDone.signal()
        }
        try ddcExpect(writeDone.wait(timeout: .now() + 1.0) == .success, "对比度写入应完成")
        try ddcExpectEqual(writeOutcome, .succeeded(normalizedPercent: 50, isBlindWrite: false))
        try ddcExpectEqual(contrastRaw, 100, "50% 对应 max=200 的原始值 100")
        if case .reading(let afterRead) = queue.readContrastSync() {
            try ddcExpectEqual(afterRead.normalizedPercent, 50)
        } else {
            throw DdcTestError(description: "读取更新后的对比度应成功")
        }

        // 3. Intel 多总线遍历选择器（跳过不可用 bus 0，优先命中返回有效 DDC 应答的 bus 2）
        var probedBuses: [Int] = []
        let picked = IntelI2CBusSelector.selectBus(busCount: 4) { bus in
            probedBuses.append(bus)
            switch bus {
            case 0: return .unavailable
            case 1: return .writeAckOnly
            case 2: return .ddcReplyValid
            default: return .unavailable
            }
        }
        try ddcExpectEqual(picked, 2)
        try ddcExpectEqual(probedBuses, [0, 1, 2])

        // 仅 ACK 总线时退回首个 ACK 总线
        let ackOnlyPicked = IntelI2CBusSelector.selectBus(busCount: 3) { bus in
            bus == 1 ? .writeAckOnly : .unavailable
        }
        try ddcExpectEqual(ackOnlyPicked, 1)
        try ddcExpectEqual(IntelI2CBusSelector.selectBus(busCount: 2) { _ in .unavailable }, nil)
    }

    check("Tier 3 SoftwareGamma 守卫与 Tier 4 AlphaDimmingPolicy：EDR/HDR > 1.0、Gamma 失败、滑块上限 <= 0.88 与软熄屏 1.0") {
        // 1. AlphaDimmingPolicy 触发判定
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(), false)
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(maximumExtendedDynamicRangeColorComponentValue: 1.0), false)
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(maximumExtendedDynamicRangeColorComponentValue: 1.6), true)
        try ddcExpectEqual(
            AlphaDimmingPolicy.triggerReasons(maximumExtendedDynamicRangeColorComponentValue: 2.0),
            [.edrOrHdrActive]
        )
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(gammaWriteFailed: true), true)
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(isVirtualOrDisplayLink: true), true)
        try ddcExpectEqual(AlphaDimmingPolicy.shouldUseAlphaOverlay(userForced: true), true)

        // 2. 滑块调光映射严格 <= 0.88，绝不误拖全黑；长按软熄屏为 1.0
        try ddcExpectEqual(AlphaDimmingPolicy.maxSliderAlpha, 0.88)
        try ddcExpectEqual(AlphaDimmingPolicy.softOffAlpha, 1.0)
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: 1.0) - 0.0) < 0.0001, "100% 亮度 alpha=0")
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: 0.5) - 0.5) < 0.0001, "50% 亮度 alpha=0.5")
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: 0.12) - 0.88) < 0.0001, "12% 亮度 alpha=0.88")
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: 0.05) - 0.88) < 0.0001, "5% 亮度必须钳位在 0.88")
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: 0.0) - 0.88) < 0.0001, "0% 滑块仍严格 <= 0.88")
        try ddcExpect(abs(AlphaDimmingPolicy.sliderAlpha(forNormalizedBrightness: -0.5) - 0.88) < 0.0001, "负值仍严格 <= 0.88")
        try ddcExpectEqual(AlphaDimmingPolicy.alpha(forPercent: 0, isSoftScreenOff: false), 0.88)
        try ddcExpectEqual(AlphaDimmingPolicy.alpha(forPercent: 0, isSoftScreenOff: true), 1.0)

        // 3. Tier 3 SoftwareGammaDimmer 守卫：HDR/EDR 阻塞并自动还原 LUT；写入失败返回 writeFailed 触发降级
        let hw = MockGammaHardware()
        let original = SoftwareGammaTable.identity(count: 5)
        hw.tables[4] = original
        let dimmer = SoftwareGammaDimmer(hardware: hw)

        // SDR 写入成功
        try ddcExpectEqual(dimmer.setBrightnessWithResult(60, for: 4, edrHeadroom: 1.0), .applied)
        try ddcExpectEqual(dimmer.currentBrightness(for: 4), 60)

        // 切入 EDR/HDR（> 1.0）立即拦截、还原原厂 LUT 并提示降级 Tier 4
        let hdrRes = dimmer.setBrightnessWithResult(50, for: 4, edrHeadroom: 1.8)
        try ddcExpectEqual(hdrRes, .blockedByEdrOrHdr(edrHeadroom: 1.8))
        try ddcExpectEqual(hdrRes.shouldFallbackToAlphaOverlay, true)
        try ddcExpectEqual(hw.tables[4], original, "拦截 EDR 后必须还原之前压暗的 Gamma 表")
        try ddcExpectEqual(dimmer.canUseSoftwareGamma(for: 4, edrHeadroom: 1.8), false)

        // CGSetDisplayTransferByTable 写入失败返回 writeFailed 并触发降级 Tier 4
        hw.failApplyForIds.insert(4)
        let writeFailRes = dimmer.setBrightnessWithResult(40, for: 4, edrHeadroom: 1.0)
        try ddcExpectEqual(writeFailRes, .writeFailed)
        try ddcExpectEqual(writeFailRes.shouldFallbackToAlphaOverlay, true)

        // 4. 5 级 DisplayBackendClassifier.classifyTier 完整路由验证
        let builtin = SystemDisplayInfo(id: 1, name: "Built-in", isBuiltin: true, isActive: true, isOnline: true, isMain: false, width: 3024, height: 1964, vendorId: 0x0610)
        let studio = SystemDisplayInfo(id: 2, name: "Studio Display", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 5120, height: 2880, vendorId: 0x0610, modelId: 0xAE2F)
        let smart = SystemDisplayInfo(id: 3, name: "Redmi G Pro 27U", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 3840, height: 2160, vendorId: 0x61A9, modelId: 0x27B3)
        let generic = SystemDisplayInfo(id: 4, name: "DELL U2723QE", isBuiltin: false, isActive: true, isOnline: true, isMain: true, width: 3840, height: 2160, vendorId: 0x10AC, modelId: 0x41F2)
        let displayLink = SystemDisplayInfo(id: 5, name: "DisplayLink USB Adapter", isBuiltin: false, isActive: true, isOnline: true, isMain: false, width: 1920, height: 1080, vendorId: 0x17E9, modelId: 0x0001)

        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: builtin, probeResult: nil), .builtinDisplayServices)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: studio, probeResult: nil, displayServicesAvailable: true), .builtinDisplayServices)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: smart, probeResult: nil), .smartMonitor)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: generic, probeResult: nil, maximumEdrComponentValue: 1.0), .softwareGamma)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: generic, probeResult: nil, maximumEdrComponentValue: 1.5), .alphaOverlay)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: generic, probeResult: nil, gammaWriteFailed: true), .alphaOverlay)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: generic, probeResult: nil, userForceAlphaOverlay: true), .alphaOverlay)
        try ddcExpectEqual(DisplayBackendClassifier.classifyTier(display: displayLink, probeResult: nil), .alphaOverlay)
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptBrightnessKeys(tier: .builtinDisplayServices, display: studio), false)
        try ddcExpectEqual(DisplayBackendClassifier.shouldInterceptBrightnessKeys(tier: .alphaOverlay, display: generic), true)
    }

    check("DdcInputPortSpec 16-bit / 0xF4 编码、旧配置兼容解码、统一端口解析器与端口学习候选") {
        // 1. 统一端口文本解析器（与 Windows 端 100% 对齐）
        try ddcExpectEqual(DdcInputPortSpec.parse("27"), DdcInputPortSpec(vcpOpcode: 0x60, value: 27))
        try ddcExpectEqual(DdcInputPortSpec.parse("0x1B"), DdcInputPortSpec(vcpOpcode: 0x60, value: 27))
        try ddcExpectEqual(DdcInputPortSpec.parse("0X1b"), DdcInputPortSpec(vcpOpcode: 0x60, value: 27))
        try ddcExpectEqual(DdcInputPortSpec.parse("0x27"), DdcInputPortSpec(vcpOpcode: 0x60, value: 0x27)) // 39 != 27
        try ddcExpectEqual(DdcInputPortSpec.parse("0x0F01"), DdcInputPortSpec(vcpOpcode: 0x60, value: 0x0F01))
        try ddcExpectEqual(DdcInputPortSpec.parse("0xF4:0x90"), DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090))
        try ddcExpectEqual(DdcInputPortSpec.parse("0xF4:0x0090"), DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090))
        try ddcExpectEqual(DdcInputPortSpec.parse(" 244 : 144 "), DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090))
        try ddcExpectEqual(DdcInputPortSpec.parse("0x60:0x1B01"), DdcInputPortSpec(vcpOpcode: 0x60, value: 0x1B01))
        try ddcExpectEqual(DdcInputPortSpec.parse(""), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse("0x"), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse("0xF4:"), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse(":0x90"), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse("0x100:0x90"), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse("0x00:0x90"), nil)
        try ddcExpectEqual(DdcInputPortSpec.parse("0xF4:0x10:0x20"), nil)

        // 2. 16-bit 高位码与 LG 0xF4 SetVCP 包构造 + DdcSyncQueue 实际写入验证
        let spec16Bit = DdcInputPortSpec(vcpOpcode: 0x60, value: 0x0F01)
        let pkt16Bit = DdcPacket.buildSetVcp(spec: spec16Bit)
        let expected16Chk: UInt8 = 0x6E ^ 0x51 ^ 0x84 ^ 0x03 ^ 0x60 ^ 0x0F ^ 0x01
        try ddcExpectEqual(pkt16Bit, [0x84, 0x03, 0x60, 0x0F, 0x01, expected16Chk])

        let specLgF4 = DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090)
        let pktLgF4 = DdcPacket.buildSetVcp(spec: specLgF4)
        let expectedF4Chk: UInt8 = 0x6E ^ 0x51 ^ 0x84 ^ 0x03 ^ 0xF4 ^ 0x00 ^ 0x90
        try ddcExpectEqual(pktLgF4, [0x84, 0x03, 0xF4, 0x00, 0x90, expectedF4Chk])
        try ddcExpectEqual(specLgF4.displayCodeString, "0xF4:0x90")

        let transport = MockDdcTransport()
        let queue = DdcSyncQueue(
            transport: transport,
            timing: DdcSyncTiming(minOperationInterval: 0.001, readSettleDelay: 0.001, readTimeout: 0.05, writeRetryCount: 1, readRetryCount: 1),
            label: "test.ddc.specwrite",
            callbackQueue: DispatchQueue(label: "test.ddc.specwrite.cb"),
            sleep: { _ in }
        )
        _ = queue.writeInputPortSync(spec16Bit)
        _ = queue.writeInputPortSync(specLgF4)
        transport.lock.lock()
        let sent = transport.writes
        transport.lock.unlock()
        try ddcExpectEqual(sent, [pkt16Bit, pktLgF4])

        // 3. 旧配置兼容解码：单字节/整数 JSON -> DdcInputPortSpec；旧 DdcCustomInputPort / DdcDisplaySettings 缺字段无损解码
        let legacyIntSpec = try JSONDecoder().decode(DdcInputPortSpec.self, from: Data("27".utf8))
        try ddcExpectEqual(legacyIntSpec, DdcInputPortSpec(vcpOpcode: 0x60, value: 27))
        let legacyStringSpec = try JSONDecoder().decode(DdcInputPortSpec.self, from: Data(#""0xF4:0x0090""#.utf8))
        try ddcExpectEqual(legacyStringSpec, DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090))
        let encodedSpec = try JSONEncoder().encode(specLgF4)
        let decodedSpec = try JSONDecoder().decode(DdcInputPortSpec.self, from: encodedSpec)
        try ddcExpectEqual(decodedSpec, specLgF4)

        let legacyCustomPortJson = #"{"code":27,"label":"MacBook USB-C"}"#
        let decodedLegacyPort = try JSONDecoder().decode(DdcCustomInputPort.self, from: Data(legacyCustomPortJson.utf8))
        try ddcExpectEqual(decodedLegacyPort.vcpOpcode, 0x60)
        try ddcExpectEqual(decodedLegacyPort.code, 27)
        try ddcExpectEqual(decodedLegacyPort.label, "MacBook USB-C")

        let legacySettingsJson = """
        {"displayKey":"UUID-1","edidDisplayKey":"10AC:41F2:00000001","customName":"旧主屏","forceSoftwareGamma":false,"captureVolumeKeys":true,"customInputPorts":[{"code":15,"label":"DP1"}],"hiddenPresetCodes":[]}
        """
        let decodedLegacySettings = try JSONDecoder().decode(DdcDisplaySettings.self, from: Data(legacySettingsJson.utf8))
        try ddcExpectEqual(decodedLegacySettings.customName, "旧主屏")
        try ddcExpectEqual(decodedLegacySettings.forceAlphaOverlay, false)
        try ddcExpectEqual(decodedLegacySettings.lastRememberedBrightnessPercent, nil)
        try ddcExpectEqual(decodedLegacySettings.customInputPorts.first?.vcpOpcode, 0x60)

        // 4. 端口学习候选列表：自动过滤本机锚定口，LG 品牌包含 0xF4 专有候选
        let lgCandidates = DdcInputPresetCatalog.learningCandidates(
            vendorId: 0x1E6D, // LG
            capabilityInputCodes: [0x0F, 0x11, 0x12],
            anchoredLocalCode: 0x0F
        )
        try ddcExpect(!lgCandidates.contains(where: { $0.spec == DdcInputPortSpec(value: 0x0F) }), "必须过滤已锚定本机口 0x0F")
        try ddcExpect(lgCandidates.contains(where: { $0.spec == DdcInputPortSpec(value: 0x11) }), "应包含 Capabilities 声明的 0x11")
        try ddcExpect(lgCandidates.contains(where: { $0.spec == DdcInputPortSpec(vcpOpcode: 0xF4, value: 0x0090) }), "LG 品牌应提供 0xF4 专有切源候选")
    }

    check("未配对智能屏 allowSmartFallback Tier 降级路由") {
        let smart = SystemDisplayInfo(
            id: 30,
            name: "Redmi G Pro 27U",
            isBuiltin: false,
            isActive: true,
            isOnline: true,
            isMain: false,
            width: 3840,
            height: 2160,
            vendorId: 0x61A9,
            modelId: 0x27B3
        )
        let anchor = DdcLocalPortAnchor(
            edidDisplayKey: smart.edidDisplayKey,
            anchoredLocalInputCode: 0x0F,
            transportFamily: .dp
        )
        let ddcOkProbe = DdcProbeResult(
            displayId: smart.id,
            hasI2CTransport: true,
            capabilities: DdcCapabilitiesSummary(supportsBrightness: true),
            initialBrightnessPercent: 50,
            initialVolumePercent: nil,
            initialMuted: nil,
            localPortAnchor: anchor
        )
        let noDdcProbe = DdcProbeResult(
            displayId: smart.id,
            hasI2CTransport: false,
            capabilities: .none,
            initialBrightnessPercent: nil,
            initialVolumePercent: nil,
            initialMuted: nil,
            localPortAnchor: anchor
        )

        // 默认 allowSmartFallback = false 保持既有 .smartMonitor 语义
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: nil),
            .smartMonitor
        )
        // allowSmartFallback = true 时按 DDC / SDR Gamma / EDR·强制·写入失败 Alpha 遮罩降级
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: ddcOkProbe, allowSmartFallback: true),
            .hardwareDdc
        )
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: noDdcProbe, allowSmartFallback: true),
            .softwareGamma
        )
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: noDdcProbe, maximumEdrComponentValue: 2.0, allowSmartFallback: true),
            .alphaOverlay
        )
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: noDdcProbe, userForceAlphaOverlay: true, allowSmartFallback: true),
            .alphaOverlay
        )
        try ddcExpectEqual(
            DisplayBackendClassifier.classifyTier(display: smart, probeResult: noDdcProbe, gammaWriteFailed: true, allowSmartFallback: true),
            .alphaOverlay
        )
    }

    if failed == 0 {
        print("✅ 全部 \(passed) 项 DDC/CI & SoftwareGamma 单元测试通过")
    } else {
        fputs("❌ DDC/CI & SoftwareGamma 单元测试失败 \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
}
