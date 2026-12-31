import Foundation

/// 独立核心回归测试：覆盖 `SYMMETRIC_KVM_SPEC.md` §5.2.1、`FORMAT.md`、`KvmBatchFlags.rawUnscaledMouseDelta`、
/// `CrossMouseSpeed` LWW、`PeerHostTopology`、`Config` 双 ID 隔离持久化、`KvmRelativeMouseScaler` 与 `GameMouseTrace.RawMove`。
func runKvmGameMouseMacTests() {
    var failed = false
    func expect(_ condition: Bool, _ message: String, line: Int = #line) {
        if !condition {
            fputs("❌ [KvmGameMouseMacTests:\(line)] \(message)\n", stderr)
            failed = true
        }
    }

    // 1. KvmBatchFlags.rawUnscaledMouseDelta == 0x0040 且与 0x0010 / 0x0020 无任何位冲突
    do {
        expect(KvmBatchFlags.rawUnscaledMouseDelta.rawValue == 0x0040, "rawUnscaledMouseDelta must be 0x0040")
        expect(KvmBatchFlags.motionLeaseClaim.rawValue == 0x0010, "motionLeaseClaim must remain 0x0010")
        expect(KvmBatchFlags.senderClockSynced.rawValue == 0x0020, "senderClockSynced must remain 0x0020")
        expect(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.motionLeaseClaim).isEmpty, "0x0040 must not collide with 0x0010")
        expect(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.senderClockSynced).isEmpty, "0x0040 must not collide with 0x0020")

        let rawCombined: KvmBatchFlags = [.hasTimingTrailer, .motionLeaseClaim, .senderClockSynced, .rawUnscaledMouseDelta]
        let legacyCombined: KvmBatchFlags = [.hasTimingTrailer, .motionLeaseClaim, .senderClockSynced]
        expect(rawCombined.rawValue == 0x0078, "raw combined flags should equal 0x0078, got 0x\(String(rawCombined.rawValue, radix: 16))")
        expect(legacyCombined.rawValue == 0x0038, "legacy combined flags should equal 0x0038, got 0x\(String(legacyCombined.rawValue, radix: 16))")

        let batch = KvmInputBatch(
            sessionId: 7,
            flags: [.motionLeaseClaim, .rawUnscaledMouseDelta],
            events: [.mouseMove(dx: 3, dy: -2), .mouseButton(.left, isDown: true)]
        )
        let encoded = try! KvmInputBatchCodec.encode(batch)
        expect(encoded.count == 32 && encoded[7] == 0x50, "encoded batch length=32 and flags byte=0x50")
        let decoded = try? KvmInputBatchCodec.decode(encoded)
        expect(decoded != nil, "batch decode should succeed")
        expect(decoded?.flags.contains(.rawUnscaledMouseDelta) == true, "decoded batch keeps 0x0040")
        expect(decoded?.flags.contains(.motionLeaseClaim) == true, "decoded batch keeps 0x0010")
    }

    // 2. CrossMouseSpeed 合法性与 LWW 仲裁
    do {
        expect(!CrossMouseSpeed.unedited.isValid, "unedited speed must not be valid")
        expect(CrossMouseSpeed.unedited.percent == 100 && CrossMouseSpeed.unedited.updatedAtMs == 0 && CrossMouseSpeed.unedited.updatedBy.isEmpty, "unedited defaults")

        let validMac = CrossMouseSpeed(percent: 69, updatedAtMs: 1_700_000_000_100, updatedBy: "mac-a")
        let validWinNewer = CrossMouseSpeed(percent: 125, updatedAtMs: 1_700_000_000_200, updatedBy: "win-b")
        let validWinTieWin = CrossMouseSpeed(percent: 130, updatedAtMs: 1_700_000_000_100, updatedBy: "win-b")
        let foreignAuthor = CrossMouseSpeed(percent: 150, updatedAtMs: 1_700_000_000_999, updatedBy: "other-c")
        let badPercentLow = CrossMouseSpeed(percent: 24, updatedAtMs: 100, updatedBy: "mac-a")
        let badPercentHigh = CrossMouseSpeed(percent: 201, updatedAtMs: 100, updatedBy: "mac-a")
        let badTimestampMax = CrossMouseSpeed(percent: 100, updatedAtMs: CrossMouseSpeed.maxUpdatedAtMs, updatedBy: "mac-a")
        let tooLongAuthor = CrossMouseSpeed(percent: 100, updatedAtMs: 100, updatedBy: String(repeating: "a", count: 129))

        expect(validMac.isValid, "validMac should be valid")
        expect(!badPercentLow.isValid && !badPercentHigh.isValid, "percent outside 25...200 invalid")
        expect(!badTimestampMax.isValid, "timestamp >= MAX_SAFE_INTEGER invalid")
        expect(!tooLongAuthor.isValid, "author > 128 UTF-8 bytes invalid")

        expect(validMac.shouldReplace(.unedited, localHostId: "mac-a", peerHostId: "win-b"), "valid replaces unedited")
        expect(validWinNewer.shouldReplace(validMac, localHostId: "mac-a", peerHostId: "win-b"), "newer timestamp wins")
        expect(!validMac.shouldReplace(validWinNewer, localHostId: "mac-a", peerHostId: "win-b"), "older timestamp loses")
        expect(validWinTieWin.shouldReplace(validMac, localHostId: "mac-a", peerHostId: "win-b"), "equal timestamp tie-breaks by lexicographical updatedBy ('win-b' > 'mac-a')")
        expect(!validMac.shouldReplace(validWinTieWin, localHostId: "mac-a", peerHostId: "win-b"), "equal timestamp tie-break loser rejected")
        expect(!validMac.shouldReplace(validMac, localHostId: "mac-a", peerHostId: "win-b"), "identical version does not replace")
        expect(!foreignAuthor.shouldReplace(validMac, localHostId: "mac-a", peerHostId: "win-b"), "foreign updatedBy rejected")
        expect(!validMac.shouldReplace(.unedited, localHostId: "", peerHostId: "win-b"), "empty localHostId rejected")

        // MouseSpeedMarker 换算（仅在 marker 换算时钳制到 0.25...2.00）
        expect(CrossMouseSpeed.mouseSpeedMarker(0.6875) == 69, "0.6875 -> 69")
        expect(CrossMouseSpeed.mouseSpeedMarker(0.125) == 25, "0.125 clamps to 25")
        expect(CrossMouseSpeed.mouseSpeedMarker(2.5) == 200, "2.5 clamps to 200")
        expect(CrossMouseSpeed.mouseSpeedMarker(0.0) == nil, "0.0 -> nil")
        expect(CrossMouseSpeed.mouseSpeedMarker(-1.0) == nil, "-1.0 -> nil")
        expect(CrossMouseSpeed.mouseSpeedMarker(Double.nan) == nil, "NaN -> nil")
        expect(CrossMouseSpeed.mouseSpeedMarker(nil) == nil, "nil -> nil")
    }

    // 3. PeerHostTopology 编解码对齐 §5.2.1
    do {
        // 默认未设置：省略 rawUnscaledMouseDeltaSupported 与 crossMouseSpeed 三项
        let legacyTopo = PeerHostTopology(
            hostId: "mac-1",
            hostName: "MacBook",
            os: "macos",
            activeDisplayCount: 0,
            displays: []
        )
        let legacyData = try! JSONEncoder().encode(legacyTopo)
        let legacyJson = String(data: legacyData, encoding: .utf8) ?? ""
        expect(!legacyJson.contains("rawUnscaledMouseDeltaSupported"), "false capability omitted")
        expect(!legacyJson.contains("crossMouseSpeedScale"), "unedited speed omitted")
        expect(!legacyJson.contains("crossMouseSpeedUpdatedAtMs"), "unedited timestamp omitted")
        expect(!legacyJson.contains("crossMouseSpeedUpdatedBy"), "unedited author omitted")

        // 完整编码：raw=true，未钳制正有限 systemMouseSpeedScale (0.125 / 2.5)，有效三元组
        let editedSpeed = CrossMouseSpeed(percent: 69, updatedAtMs: 1_700_000_000_123, updatedBy: "mac-1")
        let fullTopo = PeerHostTopology(
            hostId: "mac-1",
            hostName: "MacBook",
            os: "macos",
            activeDisplayCount: 0,
            displays: [],
            rawUnscaledMouseDeltaSupported: true,
            systemMouseSpeedScale: 2.5,
            crossMouseSpeed: editedSpeed
        )
        let fullData = try! JSONEncoder().encode(fullTopo)
        let fullDecoded = try! JSONDecoder().decode(PeerHostTopology.self, from: fullData)
        expect(fullDecoded.rawUnscaledMouseDeltaSupported == true, "raw capability round-trip")
        expect(fullDecoded.systemMouseSpeedScale == 2.5, "wire systemMouseSpeedScale must NOT pre-clamp to 2.0")
        expect(fullDecoded.crossMouseSpeed == editedSpeed, "crossMouseSpeed triple round-trip")

        // 残缺三元组或非法范围解码为 nil
        let partialJson = #"{"hostId":"win-1","hostName":"PC","os":"windows","activeDisplayCount":0,"displays":[],"rawUnscaledMouseDeltaSupported":true,"systemMouseSpeedScale":0.125,"crossMouseSpeedScale":0.69,"crossMouseSpeedUpdatedAtMs":100}"#
        let partialDecoded = try! JSONDecoder().decode(PeerHostTopology.self, from: Data(partialJson.utf8))
        expect(partialDecoded.rawUnscaledMouseDeltaSupported == true, "raw capability true")
        expect(partialDecoded.systemMouseSpeedScale == 0.125, "wire 0.125 preserved un-clamped")
        expect(partialDecoded.crossMouseSpeed == nil, "missing updatedBy rejects crossMouseSpeed")

        let outOfRangeJson = #"{"hostId":"win-1","hostName":"PC","os":"windows","activeDisplayCount":0,"displays":[],"systemMouseSpeedScale":-1.0,"crossMouseSpeedScale":2.5,"crossMouseSpeedUpdatedAtMs":100,"crossMouseSpeedUpdatedBy":"win-1"}"#
        let outDecoded = try! JSONDecoder().decode(PeerHostTopology.self, from: Data(outOfRangeJson.utf8))
        expect(outDecoded.systemMouseSpeedScale == nil, "negative systemMouseSpeedScale rejected")
        expect(outDecoded.crossMouseSpeed == nil, "crossMouseSpeedScale > 2.0 rejected")
    }

    // 4. Config 按 (localHostId, peerHostId) 严格隔离持久化（无全局兜底）
    do {
        let suiteName = "com.midisplay.test.crossMouseSpeed.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suiteName)!
        defer { defaults.removePersistentDomain(forName: suiteName) }

        expect(Config.loadCrossMouseSpeed(localHostId: "mac-A", peerHostId: "win-1", in: defaults) == .unedited, "default unedited")
        let s1 = CrossMouseSpeed(percent: 69, updatedAtMs: 1000, updatedBy: "mac-A")
        let s2 = CrossMouseSpeed(percent: 145, updatedAtMs: 2000, updatedBy: "win-2")
        expect(Config.saveCrossMouseSpeed(s1, localHostId: "mac-A", peerHostId: "win-1", in: defaults), "save pair (mac-A, win-1)")
        expect(Config.saveCrossMouseSpeed(s2, localHostId: "mac-A", peerHostId: "win-2", in: defaults), "save pair (mac-A, win-2)")

        expect(Config.loadCrossMouseSpeed(localHostId: "mac-A", peerHostId: "win-1", in: defaults) == s1, "load pair 1")
        expect(Config.loadCrossMouseSpeed(localHostId: "mac-A", peerHostId: "win-2", in: defaults) == s2, "load pair 2")
        expect(Config.loadCrossMouseSpeed(localHostId: "mac-A", peerHostId: "win-3", in: defaults) == .unedited, "unknown peer must NOT fallback globally")
        expect(Config.loadCrossMouseSpeed(localHostId: "mac-B", peerHostId: "win-1", in: defaults) == .unedited, "different localHostId isolated")

        let foreign = CrossMouseSpeed(percent: 80, updatedAtMs: 3000, updatedBy: "mac-X")
        expect(!Config.saveCrossMouseSpeed(foreign, localHostId: "mac-A", peerHostId: "win-1", in: defaults), "reject foreign updatedBy")
        expect(!Config.saveCrossMouseSpeed(.unedited, localHostId: "mac-A", peerHostId: "win-1", in: defaults), "reject unedited save")
    }

    // 5. KvmSystemMouseSpeed.normalizeRawScale（不预钳制正有限值）
    do {
        expect(KvmSystemMouseSpeed.normalizeRawScale(nil) == 1.0, "nil -> 1.0")
        expect(KvmSystemMouseSpeed.normalizeRawScale(-1.0) == 1.0, "-1 -> 1.0")
        expect(KvmSystemMouseSpeed.normalizeRawScale(0.0) == 1.0, "0 -> 1.0")
        expect(KvmSystemMouseSpeed.normalizeRawScale(.nan) == 1.0, "NaN -> 1.0")
        expect(KvmSystemMouseSpeed.normalizeRawScale(0.125) == 0.125, "0.125 preserved")
        expect(KvmSystemMouseSpeed.normalizeRawScale(0.6875) == 0.6875, "0.6875 preserved")
        expect(KvmSystemMouseSpeed.normalizeRawScale(3.5) == 3.5, "3.5 preserved")
    }

    // 6. KvmRelativeMouseScaler 全面对齐 windows/SoftKvmProtocol.h CrossMouseScaler & SoftKvmTests.cpp
    do {
        var scaler = KvmRelativeMouseScaler(scale: 0.6875)
        var sumX: Int32 = 0
        var sumY: Int32 = 0
        for i in 1...16 {
            let out = scaler.scaleDelta(sessionId: 7, dx: 1, dy: -1, isRawUnscaled: true, nowUs: UInt64(i) * 1_000)
            sumX += out.dx
            sumY += out.dy
        }
        expect(sumX == 11 && sumY == -11, "16 x (1,-1) @ 0.6875 must equal (11,-11), got (\(sumX),\(sumY))")

        // 0.25 倍率 + 静止轴零震荡 + 会话变更 + 250ms 静止重置 + 溢出饱和 + 非法倍率
        scaler.setScale(0.25)
        expect(scaler.scaleDelta(sessionId: 7, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 17_000).dx == 0, "first 0.25 -> 0 (rem=0.25)")
        expect(scaler.scaleDelta(sessionId: 7, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 18_000).dx == 1, "second 0.25 -> 1 (rem=-0.5)")
        // 此时 remX = -0.5，纯纵向移动 (0, -2) 绝不能让静止 X 轴蹦出非零值！
        let idleAxisOut = scaler.scaleDelta(sessionId: 7, dx: 0, dy: -2, isRawUnscaled: true, nowUs: 19_000)
        expect(idleAxisOut.dx == 0 && idleAxisOut.dy == -1, "idle X axis must stay 0, got (\(idleAxisOut.dx),\(idleAxisOut.dy))")
        expect(abs(scaler.remX - (-0.5)) < 1e-9, "idle X axis remainder must be untouched")

        // 会话切换清零余数
        expect(scaler.scaleDelta(sessionId: 8, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 20_000).dx == 0, "new session resets remainder")
        // 静止 >= 250_000 us 清零余数（再次 1*0.25 仍为 0 而非累计到 0.5 -> 1）
        expect(scaler.scaleDelta(sessionId: 8, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 20_000 + KvmRelativeMouseScaler.idleResetUs).dx == 0, ">= 250ms idle resets remainder")
        // 单调时间回退清零余数
        expect(scaler.scaleDelta(sessionId: 8, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 10_000).dx == 0, "clock regression resets remainder")

        // 切回旧式未置 0x0040 移动时清零余数并原样透传
        _ = scaler.scaleDelta(sessionId: 8, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 20_000)
        let legacyOut = scaler.scaleDelta(sessionId: 8, dx: 5, dy: -3, isRawUnscaled: false, nowUs: 21_000)
        expect(legacyOut.dx == 5 && legacyOut.dy == -3 && scaler.remX == 0 && scaler.remY == 0, "legacy move passes through and resets remainder")

        // 溢出饱和保护与非法倍率
        scaler.setScale(2.0)
        let sat = scaler.scaleDelta(sessionId: 9, dx: Int32.min, dy: Int32.max, isRawUnscaled: true, nowUs: 301_000)
        expect(sat.dx == Int32.min && sat.dy == Int32.max && scaler.remX == 0 && scaler.remY == 0, "Int32 saturation clears remainder")
        expect(scaler.scaleDelta(sessionId: 9, dx: 1, dy: 0, isRawUnscaled: true, nowUs: 302_000).dx == 2, "clean step after saturation")

        scaler.setScale(.nan)
        expect(scaler.scaleDelta(sessionId: 9, dx: 3, dy: 0, isRawUnscaled: true, nowUs: 303_000).dx == 3, "NaN scale normalizes to 1.0")
        scaler.setScale(0.0)
        expect(scaler.scaleDelta(sessionId: 9, dx: 16, dy: -16, isRawUnscaled: true, nowUs: 304_000).dx == 4, "0.0 clamps to 0.25")
        scaler.setScale(5.0)
        expect(scaler.scaleDelta(sessionId: 9, dx: 16, dy: -16, isRawUnscaled: true, nowUs: 305_000).dy == -32, "5.0 clamps to 2.0")

        // 全倍率 25..=200 × 2000 步确定性随机游走，每步累计误差 <= 0.500001
        var rngState: UInt64 = 1042
        func nextRand() -> UInt64 {
            rngState = rngState &* 6364136223846793005 &+ 1442695040888963407
            return rngState >> 33
        }
        var maxDrift = 0.0
        for factor in 25...200 {
            scaler.reset()
            scaler.setScale(Double(factor) / 100.0)
            var sum = 0
            var result = 0
            for stepIndex in 0..<2000 {
                let dx = Int32(Int(nextRand() % 51) - 25)
                sum += Int(dx)
                let out = scaler.scaleDelta(sessionId: 100, dx: dx, dy: 0, isRawUnscaled: true, nowUs: UInt64(stepIndex) * 1_000)
                result += Int(out.dx)
                let drift = abs(Double(result) - Double(sum) * Double(factor) / 100.0)
                if drift > maxDrift { maxDrift = drift }
            }
        }
        expect(maxDrift <= 0.500001, "25..=200 random walk max cumulative error must be <= 0.500001, got \(maxDrift)")
    }

    // 7. GameMouseTrace RawMove = 32 (0x0020) 标志位对齐 tools/game_mouse/FORMAT.md
    do {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("midisplay-mgt-raw-\(UUID().uuidString)")
        try! FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }

        let nowSec = Int64(Date().timeIntervalSince1970)
        let expiry = nowSec + 60
        try! "\(expiry)\n".write(to: dir.appendingPathComponent("active.txt"), atomically: true, encoding: .utf8)

        let trace = GameMouseTrace(directory: dir, capacity: 64)
        trace.pollOnce(now: nowSec)
        let clock = PeerClockSync()
        let time = trace.tapTime()!
        let rawTap = trace.capture(.mouseMove(dx: 2, dy: -1), session: 5, time: time, eventNs: time.uptimeNs, clock: clock, rawUnscaledMouseDelta: true)
        let legacyTap = trace.capture(.mouseMove(dx: 2, dy: -1), session: 5, time: time, eventNs: time.uptimeNs, clock: clock, rawUnscaledMouseDelta: false)
        _ = trace.capture(.mouseButton(.left, isDown: true), session: 5, time: time, eventNs: time.uptimeNs, clock: clock, rawUnscaledMouseDelta: true)

        let rawBatch = KvmInputBatch(
            sessionId: 5,
            flags: [.rawUnscaledMouseDelta],
            events: [.mouseMove(dx: 2, dy: -1), .mouseButton(.left, isDown: true)]
        )
        let d1 = trace.enqueue(rawBatch, clock: clock, buildStartUs: time.monoUs, directByIndex: [rawTap, nil])
        d1?.willSend()
        d1?.didSend(durationUs: 10, success: true)

        let legacyBatch = KvmInputBatch(
            sessionId: 5,
            flags: [],
            events: [.mouseMove(dx: 2, dy: -1)]
        )
        let d2 = trace.enqueue(legacyBatch, clock: clock, buildStartUs: time.monoUs, directByIndex: [legacyTap])
        d2?.willSend()
        d2?.didSend(durationUs: 10, success: true)

        trace.stopMonitoring()
        let data = try! Data(contentsOf: dir.appendingPathComponent("mac-\(expiry).mgt"))
        expect(data.count % 64 == 0 && data.count >= 64 * 12, "mgt file written in 64-byte records")

        func readU16(_ offset: Int) -> UInt16 {
            UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
        }
        var rawMoveStages: [UInt16] = []
        var legacyMoveStages: [UInt16] = []
        var buttonWithRawFlagCount = 0
        var offset = 0
        while offset + 64 <= data.count {
            let stage = readU16(offset + 4)
            let flags = readU16(offset + 6)
            if (1...4).contains(stage) {
                let isBtn = (flags & 8) != 0
                let isRaw = (flags & 32) != 0
                if isBtn {
                    if isRaw { buttonWithRawFlagCount += 1 }
                } else if isRaw {
                    rawMoveStages.append(stage)
                } else {
                    legacyMoveStages.append(stage)
                }
            }
            offset += 64
        }
        expect(rawMoveStages == [1, 2, 3, 4], "raw move must set bit 5 (32) across stages 1..4, got \(rawMoveStages)")
        expect(legacyMoveStages == [1, 2, 3, 4], "legacy move must NOT set bit 5 (32) across stages 1..4, got \(legacyMoveStages)")
        expect(buttonWithRawFlagCount == 0, "mouse button must NEVER set rawMove flag")
    }

    if failed {
        exit(1)
    }
    print("KvmGameMouseMac tests passed")
}
