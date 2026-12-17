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
    var tables: [CGDirectDisplayID: SoftwareGammaTable] = [:]
    var appliedHistory: [(displayId: CGDirectDisplayID, table: SoftwareGammaTable)] = []
    var restoreColorSyncCount = 0
    var failApplyForIds: Set<CGDirectDisplayID> = []

    func isBuiltin(displayId: CGDirectDisplayID) -> Bool {
        displayId == 0 || builtinIds.contains(displayId)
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

    if failed == 0 {
        print("✅ 全部 \(passed) 项 DDC/CI & SoftwareGamma 单元测试通过")
    } else {
        fputs("❌ DDC/CI & SoftwareGamma 单元测试失败 \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
}
