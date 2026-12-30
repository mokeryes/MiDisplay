import Foundation

func runKvmGameMouseMacTests() {
    do {
        try testBatchFlagsRawUnscaledMouseDelta()
        try testControlSyncMouseSpeedRoundTrip()
        try testPeerHostTopologyMouseSpeedRoundTrip()
        testConfigCrossMouseSpeedPersistence()
        testSystemMouseSpeedNormalization()
        testRelativeMouseScaler()
        print("KvmGameMouseMac tests passed")
    } catch {
        fatalError("KvmGameMouseMac tests failed: \(error)")
    }
}

private func assertEqual<T: Equatable>(_ actual: T, _ expected: T, _ label: String) {
    precondition(actual == expected, "\(label): expected \(expected), got \(actual)")
}

private func assertClose(_ actual: Double, _ expected: Double, tol: Double = 1e-9, _ label: String) {
    precondition(abs(actual - expected) <= tol, "\(label): expected \(expected), got \(actual)")
}

private func testBatchFlagsRawUnscaledMouseDelta() throws {
    assertEqual(KvmBatchFlags.motionLeaseClaim.rawValue, 0x0010, "motionLeaseClaim")
    assertEqual(KvmBatchFlags.senderClockSynced.rawValue, 0x0020, "senderClockSynced")
    assertEqual(KvmBatchFlags.rawUnscaledMouseDelta.rawValue, 0x0040, "rawUnscaledMouseDelta")

    let combined: KvmBatchFlags = [.motionLeaseClaim, .senderClockSynced, .rawUnscaledMouseDelta]
    assertEqual(combined.rawValue, 0x0070, "no bit collision")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.motionLeaseClaim).isEmpty, "disjoint from motionLeaseClaim")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.senderClockSynced).isEmpty, "disjoint from senderClockSynced")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.keepalive).isEmpty, "disjoint from keepalive")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.swapCmdCtrl).isEmpty, "disjoint from swapCmdCtrl")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.crossingArmedOnRemote).isEmpty, "disjoint from crossingArmedOnRemote")
    precondition(KvmBatchFlags.rawUnscaledMouseDelta.intersection(.hasTimingTrailer).isEmpty, "disjoint from hasTimingTrailer")

    let batch = KvmInputBatch(
        sessionId: 7,
        flags: [.senderClockSynced, .rawUnscaledMouseDelta],
        events: [KvmInputEvent.mouseMove(dx: 3, dy: -2)]
    )
    let encoded = try KvmInputBatchCodec.encode(batch)
    let decoded = try KvmInputBatchCodec.decode(encoded)
    precondition(decoded.flags.contains(.rawUnscaledMouseDelta), "codec preserves rawUnscaledMouseDelta")
    precondition(decoded.flags.contains(.senderClockSynced), "codec preserves senderClockSynced")
}

private func testControlSyncMouseSpeedRoundTrip() throws {
    assertEqual(KvmControlSyncPayload.actionMouseSpeedSync, "mouse_speed_sync", "action constant")

    let payload = KvmControlSyncPayload(
        sessionId: 42,
        action: KvmControlSyncPayload.actionMouseSpeedSync,
        targetDisplayKey: "WIN-1:DISPLAY1",
        crossMouseSpeedScale: 0.69
    )
    let encoded = try JSONEncoder().encode(payload)
    let decoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: encoded)
    assertEqual(decoded.action, "mouse_speed_sync", "decoded action")
    assertEqual(decoded.sessionId, 42, "decoded sessionId")
    precondition(decoded.crossMouseSpeedScale != nil, "crossMouseSpeedScale present")
    assertClose(decoded.crossMouseSpeedScale!, 0.69, "decoded crossMouseSpeedScale")

    let legacyJson = """
    {"sessionId":9,"action":"crossing_mode_sync","targetDisplayKey":"MAC-1:1","crossingActive":true}
    """
    let legacyDecoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: Data(legacyJson.utf8))
    precondition(legacyDecoded.crossMouseSpeedScale == nil, "legacy payload decodes nil crossMouseSpeedScale")

    let omitted = try JSONEncoder().encode(legacyDecoded)
    let omittedObj = try JSONSerialization.jsonObject(with: omitted) as? [String: Any]
    precondition(omittedObj?["crossMouseSpeedScale"] == nil, "nil crossMouseSpeedScale omitted on encode")
}

private func testPeerHostTopologyMouseSpeedRoundTrip() throws {
    let topology = PeerHostTopology(
        hostId: "AABBCCDD",
        hostName: "MacBook Pro",
        os: "macos",
        activeDisplayCount: 1,
        displays: [],
        systemMouseSpeedScale: 0.6875
    )
    let encoded = try JSONEncoder().encode(topology)
    let decoded = try JSONDecoder().decode(PeerHostTopology.self, from: encoded)
    precondition(decoded.systemMouseSpeedScale != nil, "systemMouseSpeedScale present")
    assertClose(decoded.systemMouseSpeedScale!, 0.6875, "decoded systemMouseSpeedScale")

    let legacyJson = """
    {"hostId":"11223344","hostName":"WinPC","os":"windows","activeDisplayCount":0,"displays":[]}
    """
    let legacyDecoded = try JSONDecoder().decode(PeerHostTopology.self, from: Data(legacyJson.utf8))
    precondition(legacyDecoded.systemMouseSpeedScale == nil, "legacy topology decodes nil systemMouseSpeedScale")

    let omitted = try JSONEncoder().encode(legacyDecoded)
    let omittedObj = try JSONSerialization.jsonObject(with: omitted) as? [String: Any]
    precondition(omittedObj?["systemMouseSpeedScale"] == nil, "nil systemMouseSpeedScale omitted on encode")
}

private func testConfigCrossMouseSpeedPersistence() {
    let suiteName = "com.midisplay.tests.kvm-mouse-speed.\(UUID().uuidString)"
    let defaults = UserDefaults(suiteName: suiteName)!
    defaults.removePersistentDomain(forName: suiteName)
    defer { defaults.removePersistentDomain(forName: suiteName) }

    assertClose(Config.crossMouseSpeedScale(forPeerId: nil, in: defaults), 1.0, "default nil peer")
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-A", in: defaults), 1.0, "default unknown peer")

    Config.setCrossMouseSpeedScale(0.6875, forPeerId: "PEER-A", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-A", in: defaults), 0.6875, "peer A persisted")
    assertClose(Config.crossMouseSpeedScale(forPeerId: " PEER-A ", in: defaults), 0.6875, "peer A trimmed")
    assertClose(Config.crossMouseSpeedScale(forPeerId: nil, in: defaults), 0.6875, "global updated")
    assertClose(Config.crossMouseSpeedScale(forPeerId: "   ", in: defaults), 0.6875, "blank peer uses global")
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-B", in: defaults), 0.6875, "unseen peer falls back to global")

    Config.setCrossMouseSpeedScale(1.45, forPeerId: "PEER-B", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-A", in: defaults), 0.6875, "peer A isolated")
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-B", in: defaults), 1.45, "peer B persisted")
    assertClose(Config.crossMouseSpeedScale(forPeerId: nil, in: defaults), 1.45, "global follows latest write")

    Config.setCrossMouseSpeedScale(0.10, forPeerId: "PEER-LOW", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-LOW", in: defaults), 0.25, "low clamped")
    Config.setCrossMouseSpeedScale(3.50, forPeerId: "PEER-HIGH", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-HIGH", in: defaults), 2.00, "high clamped")
    Config.setCrossMouseSpeedScale(.nan, forPeerId: "PEER-NAN", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-NAN", in: defaults), 1.0, "nan resets to 1.0")
    Config.setCrossMouseSpeedScale(.infinity, forPeerId: "PEER-INF", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-INF", in: defaults), 1.0, "inf resets to 1.0")

    Config.setCrossMouseSpeedScale(0.85, forPeerId: "", in: defaults)
    assertClose(Config.crossMouseSpeedScale(forPeerId: nil, in: defaults), 0.85, "empty peer updates global")
    assertClose(Config.crossMouseSpeedScale(forPeerId: "PEER-A", in: defaults), 0.6875, "empty peer preserves peer A")

    assertEqual(Config.mouseSpeedPercent(from: 0.6875), 69, "percent rounding")
    assertEqual(Config.mouseSpeedPercent(from: 0.05), 25, "percent low clamp")
    assertEqual(Config.mouseSpeedPercent(from: 5.0), 200, "percent high clamp")
    assertEqual(Config.mouseSpeedPercent(from: .nan), 100, "percent nan")
    assertClose(Config.mouseSpeedScale(fromPercent: 69), 0.69, "scale from 69%")
    assertClose(Config.mouseSpeedScale(fromPercent: 10), 0.25, "scale low clamp from percent")
    assertClose(Config.mouseSpeedScale(fromPercent: 999), 2.00, "scale high clamp from percent")
}

private func testSystemMouseSpeedNormalization() {
    assertClose(KvmSystemMouseSpeed.normalizeScale(nil), 1.0, "nil -> 1.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(-1.0), 1.0, "-1 -> 1.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(0.0), 1.0, "0 -> 1.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(.nan), 1.0, "NaN -> 1.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(.infinity), 1.0, "Inf -> 1.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(0.1), 0.25, "0.1 -> 0.25")
    assertClose(KvmSystemMouseSpeed.normalizeScale(3.5), 2.0, "3.5 -> 2.0")
    assertClose(KvmSystemMouseSpeed.normalizeScale(0.6875), 0.6875, "0.6875 -> 0.6875")

    let live = KvmSystemMouseSpeed.readMacSystemMouseSpeedScale()
    precondition(live.isFinite && live >= 0.25 && live <= 2.0, "live Mac mouse speed in 0.25...2.0: got \(live)")
}

private func testRelativeMouseScaler() {
    // 1. 连续 16 次 dx = 1 在 scale = 0.6875 (11/16) 下严格累计输出 11，且被吞的 0 脉冲保留余数
    var scaler = KvmRelativeMouseScaler(scale: 0.6875)
    var sumX: Int32 = 0
    var sumY: Int32 = 0
    var sawZeroPulse = false
    for i in 0..<16 {
        let out = scaler.scaleDelta(dx: 1, dy: -1, isRawUnscaled: true, nowMs: UInt64(1000 + i * 4))
        if out.dx == 0 {
            sawZeroPulse = true
            precondition(scaler.remX > 0.0, "zero pulse preserves positive remX")
            precondition(scaler.remY < 0.0, "zero pulse preserves negative remY")
        }
        sumX += out.dx
        sumY += out.dy
    }
    precondition(sawZeroPulse, "expected at least one sub-pixel zero pulse")
    assertEqual(sumX, 11, "16 * 1 * 0.6875 sumX")
    assertEqual(sumY, -11, "16 * -1 * 0.6875 sumY")
    assertClose(scaler.remX, 0.0, "remX exact zero after 16 steps")
    assertClose(scaler.remY, 0.0, "remY exact zero after 16 steps")

    // 2. 负方向单独累计验证
    var negScaler = KvmRelativeMouseScaler(scale: 0.6875)
    var negSum: Int32 = 0
    for i in 0..<16 {
        negSum += negScaler.scaleDelta(dx: -1, dy: 0, isRawUnscaled: true, nowMs: UInt64(2000 + i * 8)).dx
    }
    assertEqual(negSum, -11, "negative symmetry")

    // 3. 间隔 > 250 ms 自动清零残留余数
    var idleScaler = KvmRelativeMouseScaler(scale: 0.5)
    let first = idleScaler.scaleDelta(dx: 1, dy: -1, isRawUnscaled: true, nowMs: 1000)
    assertEqual(first.dx, 0, "first 0.5 pulse dx")
    assertEqual(first.dy, 0, "first 0.5 pulse dy")
    assertClose(idleScaler.remX, 0.5, "remX retained before idle")
    assertClose(idleScaler.remY, -0.5, "remY retained before idle")
    // 250ms 边界不重置
    let boundary = idleScaler.scaleDelta(dx: 1, dy: -1, isRawUnscaled: true, nowMs: 1250)
    assertEqual(boundary.dx, 1, "250ms boundary keeps remainder dx")
    assertEqual(boundary.dy, -1, "250ms boundary keeps remainder dy")
    // 再产生 0.5 余数后等待 251ms -> 清零
    let prime = idleScaler.scaleDelta(dx: 1, dy: 1, isRawUnscaled: true, nowMs: 1300)
    assertEqual(prime.dx, 0, "prime dx")
    let afterIdle = idleScaler.scaleDelta(dx: 1, dy: 1, isRawUnscaled: true, nowMs: 1551)
    assertEqual(afterIdle.dx, 0, "251ms idle resets remX")
    assertEqual(afterIdle.dy, 0, "251ms idle resets remY")
    assertClose(idleScaler.remX, 0.5, "remX rebuilt after idle reset")

    // 4. isRawUnscaled == false 时原样透传并清零余数
    var legacyScaler = KvmRelativeMouseScaler(scale: 0.5)
    _ = legacyScaler.scaleDelta(dx: 1, dy: 1, isRawUnscaled: true, nowMs: 100)
    assertClose(legacyScaler.remX, 0.5, "primed before legacy packet")
    let pass = legacyScaler.scaleDelta(dx: 7, dy: -9, isRawUnscaled: false, nowMs: 104)
    assertEqual(pass.dx, 7, "legacy packet passthrough dx")
    assertEqual(pass.dy, -9, "legacy packet passthrough dy")
    assertClose(legacyScaler.remX, 0.0, "legacy packet clears remX")
    assertClose(legacyScaler.remY, 0.0, "legacy packet clears remY")
    precondition(legacyScaler.lastMoveMs == nil, "legacy packet clears lastMoveMs")

    // 5. scale == 1.0 原样透传并清零余数
    var unitScaler = KvmRelativeMouseScaler(scale: 1.0)
    let unitOut = unitScaler.scaleDelta(dx: -5, dy: 13, isRawUnscaled: true, nowMs: 500)
    assertEqual(unitOut.dx, -5, "unit scale passthrough dx")
    assertEqual(unitOut.dy, 13, "unit scale passthrough dy")
    precondition(unitScaler.lastMoveMs == nil, "unit scale clears lastMoveMs")

    // 6. setScale 变值与 reset() 清零余数
    var resetScaler = KvmRelativeMouseScaler(scale: 0.5)
    _ = resetScaler.scaleDelta(dx: 1, dy: 1, isRawUnscaled: true, nowMs: 100)
    // 设置相同值不重置
    resetScaler.setScale(0.5)
    assertClose(resetScaler.remX, 0.5, "same setScale preserves remainder")
    // 设置新值重置
    resetScaler.setScale(0.75)
    assertClose(resetScaler.scale, 0.75, "updated scale")
    assertClose(resetScaler.remX, 0.0, "changed setScale clears remX")
    assertClose(resetScaler.remY, 0.0, "changed setScale clears remY")
    precondition(resetScaler.lastMoveMs == nil, "changed setScale clears lastMoveMs")

    _ = resetScaler.scaleDelta(dx: 1, dy: -1, isRawUnscaled: true, nowMs: 200)
    resetScaler.reset()
    assertClose(resetScaler.remX, 0.0, "reset clears remX")
    assertClose(resetScaler.remY, 0.0, "reset clears remY")
    precondition(resetScaler.lastMoveMs == nil, "reset clears lastMoveMs")

    // 7. Int32 溢出保护
    var maxScaler = KvmRelativeMouseScaler(scale: 2.0)
    let overflowPos = maxScaler.scaleDelta(dx: Int32.max, dy: Int32.min, isRawUnscaled: true, nowMs: 10)
    assertEqual(overflowPos.dx, Int32.max, "overflow positive clamped")
    assertEqual(overflowPos.dy, Int32.min, "overflow negative clamped")
    assertClose(maxScaler.remX, 0.0, "overflow clears remX")
    assertClose(maxScaler.remY, 0.0, "overflow clears remY")
}
