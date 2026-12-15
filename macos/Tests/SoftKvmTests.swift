import Carbon.HIToolbox
import CoreGraphics
import Foundation

private struct SoftKvmTestError: Error, CustomStringConvertible {
    let description: String
}

private func kvmExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw SoftKvmTestError(description: message)
    }
}

private func kvmExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SoftKvmTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func kvmExpectNear(_ actual: Double, _ expected: Double, tolerance: Double = 0.5, _ message: String = "") throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SoftKvmTestError(
            description: "\(prefix)expected \(expected) ± \(tolerance), got \(actual)"
        )
    }
}

private func makeDisplay(
    key: String,
    name: String,
    boundsX: Double = 0,
    boundsY: Double = 0,
    boundsW: Double,
    boundsH: Double,
    widthMm: Double,
    heightMm: Double,
    isActive: Bool = true,
    isSmartMonitor: Bool = false
) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: key,
        name: name,
        pnpId: "XMI2701",
        serialNumber: 12345,
        boundsX: boundsX,
        boundsY: boundsY,
        boundsW: boundsW,
        boundsH: boundsH,
        pixelWidth: Int(boundsW * 2),
        pixelHeight: Int(boundsH * 2),
        scaleFactor: 2.0,
        rotationDegrees: heightMm > widthMm ? 90 : 0,
        orientedWidthMm: widthMm,
        orientedHeightMm: heightMm,
        isActive: isActive,
        isSmartMonitor: isSmartMonitor,
        supportsDdcInput: true,
        anchoredVcp60: 0x0F
    )
}

func runSoftKvmTests() {
    print("Soft KVM (Hold-to-Cross, HID KeyMap, Binary Codec & State Machine):")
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

    // 1. Wire Contract 0x30..0x34 enum alignment
    test("Wire Contract v1 消息号 0x30..0x34 与 JSON 载荷字段 100% 对齐") {
        try kvmExpectEqual(PeerMessageType.kvmCrossEnter.rawValue, 0x30)
        try kvmExpectEqual(PeerMessageType.kvmCrossLeave.rawValue, 0x31)
        try kvmExpectEqual(PeerMessageType.kvmInputBatch.rawValue, 0x32)
        try kvmExpectEqual(PeerMessageType.kvmKeyUpSweep.rawValue, 0x33)
        try kvmExpectEqual(PeerMessageType.kvmControlSync.rawValue, 0x34)
        try kvmExpectEqual(SoftKvmWireConstants.selfInjectedMagicTag, 0x4D494453)

        let enter = KvmCrossEnterPayload(
            sessionId: 42,
            fromHostId: "mac-host-1",
            targetDisplayKey: "win-disp-1",
            entryX: 2.0,
            entryY: 842.5,
            swapCmdCtrl: true,
            tsMs: 1_765_757_000_000
        )
        let enterData = try JSONEncoder().encode(enter)
        let enterDecoded = try JSONDecoder().decode(KvmCrossEnterPayload.self, from: enterData)
        try kvmExpectEqual(enterDecoded, enter)

        let leave = KvmCrossLeavePayload(
            sessionId: 42,
            returnDisplayKey: "mac-disp-1",
            returnX: 2557.0,
            returnY: 612.0,
            reason: "edge_return"
        )
        let leaveDecoded = try JSONDecoder().decode(KvmCrossLeavePayload.self, from: try JSONEncoder().encode(leave))
        try kvmExpectEqual(leaveDecoded, leave)

        let sweep = KvmKeyUpSweepPayload(sessionId: 42, reason: "transition")
        let sweepDecoded = try JSONDecoder().decode(KvmKeyUpSweepPayload.self, from: try JSONEncoder().encode(sweep))
        try kvmExpectEqual(sweepDecoded, sweep)

        let sync = KvmControlSyncPayload(sessionId: 42, action: "emergency_reclaim", targetDisplayKey: "")
        let syncDecoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: try JSONEncoder().encode(sync))
        try kvmExpectEqual(syncDecoded, sync)
    }

    // 2. HidKeyMap full bidirectional round-trip + swapCmdCtrl + CGEventFlags synthesizer
    test("HidKeyMap ~115 键双向往返、左右修饰键 0xE0..0xE7 与 swapCmdCtrl 映射") {
        try kvmExpect(HidKeyMap.primaryPairs.count >= 110, "primaryPairs count should be >= 110, got \(HidKeyMap.primaryPairs.count)")

        // Every primary pair round-trips cleanly CGKeyCode -> HID -> CGKeyCode
        var seenCg = Set<CGKeyCode>()
        var seenHid = Set<UInt16>()
        for pair in HidKeyMap.primaryPairs {
            try kvmExpect(seenCg.insert(pair.cgKeyCode).inserted, "duplicate CGKeyCode \(pair.cgKeyCode)")
            try kvmExpect(seenHid.insert(pair.hidUsage).inserted, "duplicate HID usage 0x\(String(pair.hidUsage, radix: 16))")
            try kvmExpectEqual(HidKeyMap.hidUsage(for: pair.cgKeyCode), pair.hidUsage)
            try kvmExpectEqual(HidKeyMap.cgKeyCode(for: pair.hidUsage), pair.cgKeyCode)
        }

        // Canonical spot checks across categories
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_A)), 0x04)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_Z)), 0x1D)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_1)), 0x1E)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_0)), 0x27)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Return)), 0x28)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Escape)), 0x29)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_F1)), 0x3A)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_F12)), 0x45)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_F13)), 0x68)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_F20)), 0x6F)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_RightArrow)), 0x4F)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_UpArrow)), 0x52)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_Keypad0)), 0x62)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_ANSI_KeypadEnter)), 0x58)

        // Windows PrintScreen / ScrollLock / Pause aliases decode to F13/F14/F15 on Mac
        try kvmExpectEqual(HidKeyMap.cgKeyCode(for: 0x46), CGKeyCode(kVK_F13))
        try kvmExpectEqual(HidKeyMap.cgKeyCode(for: 0x47), CGKeyCode(kVK_F14))
        try kvmExpectEqual(HidKeyMap.cgKeyCode(for: 0x48), CGKeyCode(kVK_F15))

        // All 8 left/right modifiers 0xE0..0xE7
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Control)), 0xE0)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Shift)), 0xE1)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Option)), 0xE2)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_Command)), 0xE3)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_RightControl)), 0xE4)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_RightShift)), 0xE5)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_RightOption)), 0xE6)
        try kvmExpectEqual(HidKeyMap.hidUsage(for: CGKeyCode(kVK_RightCommand)), 0xE7)

        // swapCmdCtrl transformation
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE3, swap: true), 0xE0)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE0, swap: true), 0xE3)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE7, swap: true), 0xE4)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE4, swap: true), 0xE7)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE1, swap: true), 0xE1)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0x04, swap: true), 0x04)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE3, swap: false), 0xE3)

        // Synthesize CGEventFlags from held modifiers
        let flags = HidKeyMap.synthesizeEventFlags(
            heldHidModifiers: [0xE3, 0xE5],
            capsLockOn: true,
            forKeyCode: CGKeyCode(kVK_RightArrow)
        )
        try kvmExpect(flags.contains(.maskCommand), "should set maskCommand")
        try kvmExpect(flags.contains(.maskShift), "should set maskShift")
        try kvmExpect(flags.contains(.maskAlphaShift), "should set maskAlphaShift")
        try kvmExpect(flags.contains(.maskNumericPad), "arrow key should set maskNumericPad")
        try kvmExpect(flags.contains(.maskSecondaryFn), "arrow key should set maskSecondaryFn")
        try kvmExpectEqual(HidKeyMap.modifierIsPressed(for: CGKeyCode(kVK_RightShift), flags: flags), true)
        try kvmExpectEqual(HidKeyMap.modifierIsPressed(for: CGKeyCode(kVK_Shift), flags: flags), false)
    }

    // 3. Binary 0x32 KvmInputBatch exact big-endian byte layout & round-trip
    test("0x32 KvmInputBatch 8B+N*12B 大端二进制精确布局与往返编解码") {
        let events: [KvmInputEvent] = [
            .mouseMove(dx: -15, dy: 42),
            .mouseButton(.left, isDown: true),
            .mouseWheel(dx: -30, dy: 120, isContinuous: true),
            .key(hidUsage: 0x0006, isDown: true, isRepeat: false),
            .key(hidUsage: 0x0006, isDown: true, isRepeat: true),
        ]
        let batch = KvmInputBatch(
            sessionId: 0x0102_0304,
            flags: [.swapCmdCtrl, .crossingArmedOnRemote],
            events: events
        )
        let encoded = try KvmInputBatchCodec.encode(batch)
        try kvmExpectEqual(encoded.count, 8 + 5 * 12)

        // Verify exact big-endian header bytes:
        // sessionId=0x01020304, eventCount=5 (0x0005), flags=0x0006 (swapCmdCtrl|crossingArmedOnRemote)
        try kvmExpectEqual(Data(encoded.prefix(8)), Data([0x01, 0x02, 0x03, 0x04, 0x00, 0x05, 0x00, 0x06]))

        // Verify first record (MouseMoveRelative dx=-15 (0xFFFFFFF1), dy=42 (0x0000002A))
        let rec0 = Data(encoded[8..<20])
        try kvmExpectEqual(rec0, Data([
            0x01, 0x00, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0xF1,
            0x00, 0x00, 0x00, 0x2A,
        ]))

        // Verify round-trip
        let decoded = try KvmInputBatchCodec.decode(encoded)
        try kvmExpectEqual(decoded, batch)

        // Pure keepalive batch (eventCount == 0, 8 bytes exact)
        let ka = KvmInputBatch(sessionId: 99, flags: [.keepalive], events: [])
        let kaBytes = try KvmInputBatchCodec.encode(ka)
        try kvmExpectEqual(kaBytes.count, 8)
        try kvmExpectEqual(try KvmInputBatchCodec.decode(kaBytes), ka)

        // Reject malformed length / unknown kind
        var corrupt = kaBytes
        corrupt.append(0x00)
        var threw = false
        do { _ = try KvmInputBatchCodec.decode(corrupt) } catch { threw = true }
        try kvmExpect(threw, "trailing byte should fail decode")
    }

    // 4. Hold-to-Cross StateMachine full lifecycle with Landscape Mac (597x336mm) <-> Portrait Win (336x597mm)
    test("SoftKvmStateMachine 完整生命周期（横屏 Mac 597×336mm <-> 竖屏 Win 336×597mm、零误触与返回）") {
        let macDisp = makeDisplay(
            key: "mac-disp-1", name: "Mac Landscape 27\"",
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
            widthMm: 597, heightMm: 336
        )
        let winDisp = makeDisplay(
            key: "win-disp-1", name: "Win Portrait 27\"",
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560,
            widthMm: 336, heightMm: 597
        )
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Windows PC", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        // Portrait Win placed on right edge of Landscape Mac, vertically centered: offsetMm = (336 - 597)/2 = -130.5mm
        let layout = PeerLayoutEngine.defaultLayout(
            anchorHostId: "MAC-1", anchorDisplay: macDisp,
            peerHostId: "WIN-1", peerDisplay: winDisp,
            updatedAtMs: 1000
        )

        let macCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-1",
            peerHostName: "Windows PC",
            localTopology: macTopo,
            peerTopology: winTopo,
            sharedLayout: layout,
            swapCmdCtrl: true
        )

        var macSM = SoftKvmStateMachine()
        try kvmExpectEqual(macSM.state, .locked)

        // Locked state: pushing right edge at y=720 must produce 0% crossing!
        let lockedEffects = macSM.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 8, dy: 0),
            context: macCtx,
            nowMs: 1000
        )
        try kvmExpect(lockedEffects.isEmpty, "locked state must never cross")
        try kvmExpectEqual(macSM.state, .locked)

        // Hold trigger -> armedLocal with Option 1 overlay seam
        let armEffects = macSM.setTriggerHeld(true, cursor: CGPoint(x: 1200, y: 720), context: macCtx, nowMs: 1050)
        try kvmExpectEqual(macSM.state, .armedLocal)
        guard case .updateOverlay(.armedLocal(let seams, _)) = armEffects.first,
              let seam = seams.first else {
            throw SoftKvmTestError(description: "expected armedLocal overlay")
        }
        try kvmExpectNear(seam.overlapLengthMm, 336.0, tolerance: 0.5)
        try kvmExpectNear(seam.localSeamStartPt, 0.0, tolerance: 0.5)
        try kvmExpectNear(seam.localSeamEndPt, 1440.0, tolerance: 0.5)

        // Slide onto right edge at vertical midpoint (y=720 on Mac = 168mm -> qMm=168 - (-130.5)=298.5mm = exact center of 597mm Win -> y=1280!)
        let crossEffects = macSM.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 4, dy: 0),
            context: macCtx,
            nowMs: 1100
        )
        guard case .crossedToPeer(let sid) = macSM.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer state")
        }
        var sentEnter: KvmCrossEnterPayload?
        var capturedAnchor: CGPoint?
        for e in crossEffects {
            if case .sendCrossEnter(let p) = e { sentEnter = p }
            if case .captureLocalInput(let center) = e { capturedAnchor = center }
        }
        try kvmExpect(capturedAnchor != nil, "should capture local input")
        guard let enter = sentEnter else {
            throw SoftKvmTestError(description: "expected sendCrossEnter effect")
        }
        try kvmExpectEqual(enter.sessionId, sid)
        try kvmExpectEqual(enter.targetDisplayKey, "win-disp-1")
        try kvmExpectNear(enter.entryX, 2.0, tolerance: 0.1, "entryX clamped 2pt inside left edge")
        try kvmExpectNear(enter.entryY, 1280.0, tolerance: 1.0, "physical mm vertical midpoint mapping")

        // Releasing trigger while crossed MUST keep control on Peer!
        let releaseTriggerEffects = macSM.setTriggerHeld(false, cursor: CGPoint(x: 1280, y: 720), context: macCtx, nowMs: 1150)
        try kvmExpectEqual(macSM.state, .crossedToPeer(sessionId: sid))
        try kvmExpect(!releaseTriggerEffects.isEmpty, "should transmit batch updating crossingArmedOnRemote=false")

        // Simulate peer side receiving CrossEnter, then Master holding trigger again to return!
        let winCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "WIN-1",
            peerHostName: "MacBook Pro",
            localTopology: winTopo,
            peerTopology: macTopo,
            sharedLayout: layout,
            swapCmdCtrl: true
        )
        var winSM = SoftKvmStateMachine()
        let winEnterEffects = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: 1110)
        try kvmExpectEqual(winSM.state, .controlledByPeer(sessionId: sid))
        try kvmExpect(winEnterEffects.contains(.warpLocalCursor(to: CGPoint(x: enter.entryX, y: enter.entryY))))

        // Master holds trigger again -> sends batch with crossingArmedOnRemote=true
        let rearmEffects = macSM.setTriggerHeld(true, cursor: CGPoint(x: 1280, y: 720), context: macCtx, nowMs: 1200)
        guard case .sendInputBatch(let rearmBatch) = rearmEffects.first else {
            throw SoftKvmTestError(description: "expected rearm input batch")
        }
        try kvmExpect(rearmBatch.flags.contains(.crossingArmedOnRemote), "batch should arm remote return")

        // Also press a key before returning to verify Key-Up Sweep on return
        let keyBatch = KvmInputBatch(
            sessionId: sid,
            flags: [.swapCmdCtrl, .crossingArmedOnRemote],
            events: [.key(hidUsage: HidKeyMap.Usage.leftGui, isDown: true), .mouseButton(.left, isDown: true)]
        )
        let (injected, batchEffects) = winSM.handleIncomingInputBatch(keyBatch, context: winCtx, nowMs: 1220)
        try kvmExpectEqual(injected.count, 2)
        // swapCmdCtrl converted LeftGui (0xE3) -> LeftControl (0xE0)
        try kvmExpectEqual(injected[0].code, HidKeyMap.Usage.leftControl)
        try kvmExpect(batchEffects.contains {
            if case .updateOverlay(.armedRemoteReturn) = $0 { return true }
            return false
        }, "controlled side should illuminate return portal halo & seam")

        // Controlled cursor reaches left return edge at y=1280 -> returns to Mac right edge at y=720!
        let returnEffects = winSM.handleControlledCursorAt(
            CGPoint(x: 0.5, y: 1280.0),
            delta: CGVector(dx: -5, dy: 0),
            context: winCtx,
            nowMs: 1250
        )
        try kvmExpectEqual(winSM.state, .locked)
        var sweptOnReturn = false
        var sentLeave: KvmCrossLeavePayload?
        for e in returnEffects {
            if case .executeLocalKeyUpSweep(let keys, let buttons) = e {
                sweptOnReturn = (keys == [HidKeyMap.Usage.leftControl] && buttons == [KvmMouseButton.left.rawValue])
            }
            if case .sendCrossLeave(let l) = e { sentLeave = l }
        }
        try kvmExpect(sweptOnReturn, "return transition must execute Key-Up Sweep on controlled host")
        guard let leave = sentLeave else {
            throw SoftKvmTestError(description: "expected KvmCrossLeave")
        }
        try kvmExpectEqual(leave.returnDisplayKey, "mac-disp-1")
        try kvmExpectNear(leave.returnX, 2558.0, tolerance: 0.5, "returnX clamped 2pt inside Mac right edge")
        try kvmExpectNear(leave.returnY, 720.0, tolerance: 1.0, "symmetric mm returnY")

        // Master receives KvmCrossLeave -> unlocks & warps cursor to return point
        let masterBackEffects = macSM.handleIncomingCrossLeave(leave, context: macCtx, nowMs: 1260)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpect(masterBackEffects.contains(.releaseLocalInput(warpTo: CGPoint(x: leave.returnX, y: leave.returnY))))
    }

    // 5. BlockedNoPeerDisplay guard (peer activeDisplayCount == 0 & PortHostSync all-screens-on-Mac)
    test("对端无活跃屏（activeDisplayCount == 0 与 PortHostSync 全屏在本机）触发 blockedNoPeerDisplay 门禁") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winInactiveDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: false)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winEmptyTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winInactiveDisp])

        let ctxZero = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: "MAC",
            localTopology: macTopo, peerTopology: winEmptyTopo, sharedLayout: nil
        )
        var sm = SoftKvmStateMachine()
        let blockedEffects = sm.setTriggerHeld(true, cursor: CGPoint(x: 2559, y: 720), context: ctxZero, nowMs: 2000)
        try kvmExpectEqual(sm.state, .blockedNoPeerDisplay)
        try kvmExpect(blockedEffects.contains(.updateOverlay(.blockedNoPeerDisplay(reasonText: "无活跃屏"))))

        // Moving to screen edge while blocked must NOT cross
        let moveEffects = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: ctxZero, nowMs: 2010)
        try kvmExpect(moveEffects.isEmpty)
        try kvmExpectEqual(sm.state, .blockedNoPeerDisplay)

        // PortHostSync helper: all smart monitors leased to Mac and peer has no non-smart displays
        let winSmartOnlyDisp = makeDisplay(key: "win-smart", name: "Redmi", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: true, isSmartMonitor: true)
        let winSmartTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winSmartOnlyDisp])
        let macOnlyLeases = [[PortHostLease(port: 29, os: .mac, hostId: "AABBCCDD", uptimeSec: 100)]]
        let gateEval = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "AABBCCDD",
            smartMonitorPortLeases: macOnlyLeases,
            localActiveDisplayKeys: ["mac-1"],
            peerTopology: winSmartTopo
        )
        try kvmExpectEqual(gateEval.allSharedOnLocal, true)
        try kvmExpectEqual(gateEval.peerIndependentActiveCount, 0)
        try kvmExpectEqual(
            SoftKvmTopologyGate.evaluate(
                isPeerConnected: true,
                peerTopology: winSmartTopo,
                portHostAllSharedDisplaysOnLocal: gateEval.allSharedOnLocal,
                peerIndependentActiveDisplayCount: gateEval.peerIndependentActiveCount
            ),
            .noPeerActiveDisplay
        )
    }

    // 6. 3x Esc emergency reclaim within 800ms
    test("3× Esc（800ms 内）紧急收回强制退出 Crossed 并发送 emergency_reclaim + KeyUpSweep") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: nil)

        var sm = SoftKvmStateMachine()
        _ = sm.setTriggerHeld(true, cursor: CGPoint(x: 2559, y: 720), context: ctx, nowMs: 100)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 120)
        try kvmExpect(sm.state.isCrossedToPeer)
        let sid = sm.state.activeSessionId!

        // Slow 2 presses outside window should NOT trigger
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: false, nowMs: 1000).isEmpty)
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: false, nowMs: 1900).isEmpty)
        // Auto-repeat must be ignored
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: true, nowMs: 1950).isEmpty)
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: false, nowMs: 2100).isEmpty)
        // 3rd press within 800ms of 1900ms (2400 - 1900 = 500ms <= 800ms) triggers reclaim!
        let reclaimEffects = sm.handleLocalEscapePress(isRepeat: false, nowMs: 2400)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(reclaimEffects.contains(.releaseLocalInput(warpTo: nil)))
        try kvmExpect(reclaimEffects.contains(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "emergency_reclaim"))))
        try kvmExpect(reclaimEffects.contains(.sendControlSync(KvmControlSyncPayload(sessionId: sid, action: "emergency_reclaim", targetDisplayKey: ""))))
    }

    // 7. 2.5ms mouse coalescer & 120-unit scroll wheel accumulator
    test("2.5ms 鼠标相对位移合并器与 120-刻度亚格滚轮小数累加器（不吞零）") {
        var coalescer = KvmMouseDeltaCoalescer(windowMs: 2.5)
        try kvmExpect(coalescer.push(dx: 3, dy: -2, atMs: 10.0) == nil)
        try kvmExpect(coalescer.push(dx: 4, dy: -1, atMs: 11.0) == nil)
        try kvmExpect(coalescer.push(dx: 2, dy: 5, atMs: 12.0) == nil)
        let emitted = coalescer.push(dx: 1, dy: 0, atMs: 12.6)
        try kvmExpectEqual(emitted?.dx, 10)
        try kvmExpectEqual(emitted?.dy, 2)
        try kvmExpect(!coalescer.hasPending)

        // Sub-notch wheel accumulator: sending 10 tiny +6 wire units (1.5px each) must never truncate to 0
        var wheel = KvmScrollWheelAccumulator()
        var totalIncomingPx: Int32 = 0
        for _ in 0..<10 {
            if let res = wheel.decodeIncoming(wireX: 0, wireY: 6, isContinuous: true) {
                totalIncomingPx += res.deltaY
                try kvmExpectEqual(res.usePixelUnits, true)
            }
        }
        // 10 * 6 / 4.0 = 15 pixels exact!
        try kvmExpectEqual(totalIncomingPx, 15)

        // Outgoing natural scrolling inversion normalization:
        // Natural scrolling ON flips polarity so wire is always traditional (+120 UP / -120 DOWN)
        wheel.reset()
        let outNotch = wheel.encodeOutgoing(deltaX: 0, deltaY: -1.0, isContinuous: false, isNaturalScrolling: true)
        try kvmExpectEqual(outNotch?.wireY, 120)

        // Small continuous fractional pixels (0.3 * 4 = 1.2 wire units each, 5 steps = 6 wire units exact)
        var totalWireY: Int32 = 0
        for _ in 0..<5 {
            if let out = wheel.encodeOutgoing(deltaX: 0, deltaY: 0.3, isContinuous: true, isNaturalScrolling: false) {
                totalWireY += out.wireY
            }
        }
        try kvmExpectEqual(totalWireY, 6)
    }

    // 8. KeyUpSweepTracker 450ms watchdog + disconnect + keepalive 150ms
    test("KeyUpSweepTracker 450ms 看门狗超时、150ms 保活与断连自动释放全部按住键") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: nil)

        // Master 150ms keepalive
        var masterSM = SoftKvmStateMachine()
        _ = masterSM.setTriggerHeld(true, cursor: CGPoint(x: 2559, y: 720), context: ctx, nowMs: 1000)
        _ = masterSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 1000)
        try kvmExpect(masterSM.tick(nowMs: 1140, context: ctx).isEmpty)
        let kaEffects = masterSM.tick(nowMs: 1150, context: ctx)
        guard case .sendInputBatch(let kaBatch) = kaEffects.first else {
            throw SoftKvmTestError(description: "expected 150ms keepalive batch")
        }
        try kvmExpect(kaBatch.flags.contains(.keepalive))
        try kvmExpect(kaBatch.events.isEmpty)

        // Controlled host > 450ms watchdog triggers Key-Up Sweep and exits controlled state
        var slaveSM = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 7, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 100, entryY: 100, swapCmdCtrl: false, tsMs: 2000)
        _ = slaveSM.handleIncomingCrossEnter(enter, context: ctx, nowMs: 2000)
        let batch = KvmInputBatch(
            sessionId: 7,
            flags: [],
            events: [
                .key(hidUsage: HidKeyMap.Usage.leftShift, isDown: true),
                .key(hidUsage: 0x04, isDown: true), // 'A'
                .mouseButton(.right, isDown: true),
            ]
        )
        _ = slaveSM.handleIncomingInputBatch(batch, context: ctx, nowMs: 2050)
        // 2499 - 2050 = 449ms (not expired yet)
        try kvmExpect(slaveSM.tick(nowMs: 2499, context: ctx).isEmpty)
        try kvmExpectEqual(slaveSM.state, .controlledByPeer(sessionId: 7))

        // 2501 - 2050 = 451ms (> 450ms -> watchdog triggers sweep: non-modifier 'A' first, then LeftShift, plus Right mouse button!)
        let wdEffects = slaveSM.tick(nowMs: 2501, context: ctx)
        try kvmExpectEqual(slaveSM.state, .locked)
        try kvmExpect(wdEffects.contains(.executeLocalKeyUpSweep(
            keys: [0x04, HidKeyMap.Usage.leftShift],
            buttons: [KvmMouseButton.right.rawValue]
        )))

        // HoldToCrossTriggerConfig preset & custom evaluation
        let ctrlOpt = HoldToCrossTriggerConfig.default
        try kvmExpectEqual(ctrlOpt.isTriggered(modifierFlags: [.maskControl, .maskAlternate], heldKeyCodes: [], heldMouseButtons: []), true)
        try kvmExpectEqual(ctrlOpt.isTriggered(modifierFlags: [.maskControl], heldKeyCodes: [], heldMouseButtons: []), false)
        let side4 = HoldToCrossTriggerConfig.mouseSide4Preset
        try kvmExpectEqual(side4.isTriggered(modifierFlags: [], heldKeyCodes: [], heldMouseButtons: [.back]), true)
        let custom = HoldToCrossTriggerConfig(preset: .custom, customModifierFlagsRaw: CGEventFlags.maskControl.rawValue, customKeyCode: UInt16(kVK_Space))
        try kvmExpectEqual(custom.isTriggered(modifierFlags: [.maskControl], heldKeyCodes: [UInt16(kVK_Space)], heldMouseButtons: []), true)
        try kvmExpectEqual(custom.isTriggered(modifierFlags: [.maskControl], heldKeyCodes: [], heldMouseButtons: []), false)
    }

    // 9. Config Soft KVM persistence defaults & round-trip
    test("Config Soft KVM 默认偏好与 UserDefaults 持久化往返") {
        let suite = "MiDisplayTests.softKvm.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        try kvmExpectEqual(Config.softKvmEnabled(in: defaults), true)
        try kvmExpectEqual(Config.softKvmTriggerConfig(in: defaults), .default)
        try kvmExpectEqual(Config.softKvmSwapCmdCtrl(in: defaults), true)
        try kvmExpectEqual(Config.softKvmSwitchFocusFollow(in: defaults), false)

        Config.setSoftKvmEnabled(false, in: defaults)
        Config.setSoftKvmSwapCmdCtrl(false, in: defaults)
        Config.setSoftKvmSwitchFocusFollow(true, in: defaults)
        let customCfg = HoldToCrossTriggerConfig(
            preset: .custom,
            customModifierFlagsRaw: CGEventFlags.maskControl.rawValue | CGEventFlags.maskShift.rawValue,
            customKeyCode: UInt16(kVK_ANSI_K)
        )
        Config.setSoftKvmTriggerConfig(customCfg, in: defaults)

        try kvmExpectEqual(Config.softKvmEnabled(in: defaults), false)
        try kvmExpectEqual(Config.softKvmSwapCmdCtrl(in: defaults), false)
        try kvmExpectEqual(Config.softKvmSwitchFocusFollow(in: defaults), true)
        try kvmExpectEqual(Config.softKvmTriggerConfig(in: defaults), customCfg)
    }

    // 10. Multi-screen UnifiedWorkspaceLayout Soft KVM seam resolution across built-in & external displays
    test("多屏 UnifiedWorkspaceLayout Soft KVM 全屏跨机接缝解析（内置屏 + 外接屏双接缝穿越）") {
        // Mac Builtin (-302, 140, 302x196) + Mac External (0, 0, 597x336)
        // Win Portrait (597, -130.5, 336x597) touches Mac External right edge
        // Win Laptop (-302, 336, 302x196) touches Mac Builtin bottom edge
        let macBuiltin = makeDisplay(key: "mac-builtin", name: "Built-in", boundsX: -1512, boundsY: 458, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196)
        let macExt = makeDisplay(key: "mac-ext", name: "DELL 27\"", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winPortrait = makeDisplay(key: "win-portrait", name: "Xiaomi 27", boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597)
        let winLaptop = makeDisplay(key: "win-laptop", name: "Win Laptop", boundsX: -1920, boundsY: 0, boundsW: 1920, boundsH: 1080, widthMm: 302, heightMm: 196)

        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2, displays: [macBuiltin, macExt])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Windows PC", os: "windows", activeDisplayCount: 2, displays: [winPortrait, winLaptop])

        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 5000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin", name: "Built-in", isBuiltin: true, isPrimary: false, widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: -302, yMm: 140),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-ext", name: "DELL 27\"", isBuiltin: false, isPrimary: true, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Windows PC", displayKey: "win-portrait", name: "Xiaomi 27", isBuiltin: false, isPrimary: true, rotationDegrees: 90, widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: 597, yMm: -130.5),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Windows PC", displayKey: "win-laptop", name: "Win Laptop", isBuiltin: true, isPrimary: false, widthMm: 302, heightMm: 196, logicalW: 1920, logicalH: 1080, xMm: -302, yMm: 336),
            ]
        )

        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-1",
            peerHostName: "Windows PC",
            localTopology: macTopo,
            peerTopology: winTopo,
            unifiedLayout: unified
        )

        let seams = SoftKvmStateMachine.resolveActiveSeams(context: ctx)
        try kvmExpectEqual(seams.count, 2, "must resolve both Mac External->Win Portrait and Mac Builtin->Win Laptop seams")

        // 从 Mac 内置屏底边中点穿越 -> 精准落到 Win Laptop 顶边中点!
        var sm = SoftKvmStateMachine()
        _ = sm.setTriggerHeld(true, cursor: CGPoint(x: -756, y: 1439.5), context: ctx, nowMs: 100)
        let crossEffects = sm.handleLocalCursorMove(
            to: CGPoint(x: -756, y: 1439.5),
            delta: CGVector(dx: 0, dy: 5),
            context: ctx,
            nowMs: 120
        )
        var sentEnter: KvmCrossEnterPayload?
        for e in crossEffects {
            if case .sendCrossEnter(let p) = e { sentEnter = p }
        }
        try kvmExpectEqual(sentEnter?.targetDisplayKey, "win-laptop")
        try kvmExpectNear(sentEnter?.entryX ?? 0, -960.0, tolerance: 2.0, "centered X on win-laptop")
        try kvmExpectNear(sentEnter?.entryY ?? 0, 2.0, tolerance: 0.5, "2pt inside top edge of win-laptop")
    }

    if failed > 0 {
        fputs("❌ Soft KVM 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("  (\(passed) 项 Soft KVM 核心测试通过)")
}
