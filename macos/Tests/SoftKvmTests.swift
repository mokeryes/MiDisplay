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
    pnpId: String = "XMI2701",
    serialNumber: UInt32 = 12345,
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
        pnpId: pnpId,
        serialNumber: serialNumber,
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
    print("Soft KVM (Toggle Crossing, HID KeyMap, Binary Codec, Adaptive Polling & State Machine):")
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

        // Cross-OS modifier mapping: Option (0xE2/0xE6) <-> Win (0xE3/0xE7), Cmd (0xE3/0xE7) <-> Alt (0xE2/0xE6), Ctrl (0xE0/0xE4) unchanged
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE2), 0xE3) // Option -> Win
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE3), 0xE2) // Cmd -> Alt
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE6), 0xE7) // RightOption -> RightWin
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE7), 0xE6) // RightCmd -> RightAlt
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE0), 0xE0) // LeftCtrl unchanged
        try kvmExpectEqual(HidKeyMap.applyCrossOsModifierMap(0xE4), 0xE4) // RightCtrl unchanged
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE3, swap: true), 0xE2)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE2, swap: true), 0xE3)
        try kvmExpectEqual(HidKeyMap.applySwapCmdCtrl(0xE0, swap: true), 0xE0)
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

        // Toggle ON -> armedLocal with Option 1 overlay seam & 0x34 crossing_mode_sync
        let armEffects = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1050)
        try kvmExpectEqual(macSM.state, .armedLocal)
        try kvmExpectEqual(macSM.isCrossingToggleActive, true)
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
        try kvmExpectEqual(macSM.isCrossingToggleActive, true)
        try kvmExpectEqual(macSM.isCrossingArmedOnRemote, true)
        var sentEnter: KvmCrossEnterPayload?
        var capturedAnchor: CGPoint?
        for e in crossEffects {
            if case .sendCrossEnter(let p) = e { sentEnter = p }
            if case .captureLocalInput(let center) = e { capturedAnchor = center }
        }
        // Verify exit anchor stays 1pt inside Mac right edge at y=720 (NEVER jumps to center 1280,720!)
        guard let anchor = capturedAnchor else {
            throw SoftKvmTestError(description: "should capture local input")
        }
        try kvmExpectNear(Double(anchor.x), 2559.0, tolerance: 0.1, "exit anchor X must stay 1pt inside right edge")
        try kvmExpectNear(Double(anchor.y), 720.0, tolerance: 0.5, "exit anchor Y must match exit height")
        guard let enter = sentEnter else {
            throw SoftKvmTestError(description: "expected sendCrossEnter effect")
        }
        try kvmExpectEqual(enter.sessionId, sid)
        try kvmExpectEqual(enter.targetDisplayKey, "win-disp-1")
        try kvmExpectNear(enter.entryX, 6.0, tolerance: 0.1, "entryX clamped 6pt inside left edge")
        try kvmExpectNear(enter.entryY, 1280.0, tolerance: 1.0, "physical mm vertical midpoint mapping")

        // In v2 symmetric mode, Cursor Lock freezes seam crossing while keeping focus on Peer!
        let lockOnPeerEffects = macSM.toggleCursorLock(context: macCtx, nowMs: 1150)
        try kvmExpectEqual(macSM.state, .crossedToPeer(sessionId: sid))
        try kvmExpectEqual(macSM.isCrossingToggleActive, false)
        try kvmExpectEqual(macSM.isCursorLockedOnPeer, true)
        try kvmExpect(lockOnPeerEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync && p.cursorLockedOnPeer == true
            }
            return false
        }, "cursor lock must broadcast crossing_mode_sync(cursorLockedOnPeer: true)")

        // Simulate peer side receiving CrossEnter, then unlocking cursor lock!
        let winCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            role: .controlled,
            localHostId: "WIN-1",
            peerHostName: "MacBook Pro",
            localTopology: winTopo,
            peerTopology: macTopo,
            sharedLayout: layout,
            swapCmdCtrl: true
        )
        var winSM = SoftKvmStateMachine()
        let winEnterEffects = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: 1110)
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.activeSessionId, sid)
        try kvmExpect(winEnterEffects.contains(.warpLocalCursor(to: CGPoint(x: enter.entryX, y: enter.entryY))))

        // Unlock cursor lock -> unlocks shared seam & emits crossing_mode_sync + keepalive batch
        let rearmEffects = macSM.toggleCursorLock(context: macCtx, nowMs: 1200)
        try kvmExpectEqual(macSM.isCrossingToggleActive, true)
        try kvmExpectEqual(macSM.isCursorLockedOnPeer, false)
        guard let rearmBatch = rearmEffects.compactMap({ effect -> KvmInputBatch? in
            if case .sendInputBatch(let b) = effect { return b }
            return nil
        }).first else {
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
        // Cross-OS modifier map converted LeftGui (Cmd 0xE3) -> LeftAlt (0xE2)
        try kvmExpectEqual(injected[0].code, HidKeyMap.Usage.leftAlt)
        try kvmExpect(batchEffects.contains {
            if case .updateOverlay(.armedRemoteReturn) = $0 { return true }
            return false
        }, "controlled side should illuminate return portal halo & seam")

        // Move inward >= 14pt to clear entry bounce guard (Path A), then return across left edge at y=1280!
        _ = winSM.handleControlledCursorAt(
            CGPoint(x: 30.0, y: 1280.0),
            delta: CGVector(dx: 24, dy: 0),
            context: winCtx,
            nowMs: 1230
        )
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
                sweptOnReturn = (keys == [HidKeyMap.Usage.leftAlt] && buttons == [KvmMouseButton.left.rawValue])
            }
            if case .sendCrossLeave(let l) = e { sentLeave = l }
        }
        try kvmExpect(sweptOnReturn, "return transition must execute Key-Up Sweep on controlled host")
        guard let leave = sentLeave else {
            throw SoftKvmTestError(description: "expected KvmCrossLeave")
        }
        try kvmExpectEqual(leave.returnDisplayKey, "mac-disp-1")
        try kvmExpectNear(leave.returnX, 2554.0, tolerance: 0.5, "returnX clamped 6pt inside Mac right edge")
        try kvmExpectNear(leave.returnY, 720.0, tolerance: 1.0, "symmetric mm returnY")

        // Master still holds trigger on CrossLeave -> directly transitions to .armedLocal with [releaseLocalInput, updateOverlay] order!
        let masterBackEffects = macSM.handleIncomingCrossLeave(leave, context: macCtx, nowMs: 1260)
        try kvmExpectEqual(macSM.state, .armedLocal)
        try kvmExpectEqual(masterBackEffects.count, 2)
        try kvmExpectEqual(masterBackEffects[0], .releaseLocalInput(warpTo: CGPoint(x: leave.returnX, y: leave.returnY)))
        if case .updateOverlay(.armedLocal) = masterBackEffects[1] {
            // ok
        } else {
            throw SoftKvmTestError(description: "expected updateOverlay(.armedLocal) after releaseLocalInput")
        }

        // Toggling OFF after return cleanly transitions back to .locked
        let unlockEffects = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: leave.returnX, y: leave.returnY), nowMs: 1280)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpectEqual(macSM.isCrossingToggleActive, false)
        try kvmExpect(unlockEffects.contains(.updateOverlay(.hidden)))
    }

    // 5. Toggle precondition guard when peer has no active display
    test("对端无活跃屏（activeDisplayCount == 0 与 PortHostSync 全屏在本机）拒绝 Toggle 开启并保持 .locked") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winInactiveDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: false)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winEmptyTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winInactiveDisp])

        let ctxZero = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: "MAC",
            localTopology: macTopo, peerTopology: winEmptyTopo, sharedLayout: nil
        )
        var sm = SoftKvmStateMachine()
        let blockedEffects = sm.toggleCrossingMode(context: ctxZero, cursor: CGPoint(x: 2559, y: 720), nowMs: 2000)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpect(blockedEffects.contains(.notifyToggleRejected(.noActivePeerDisplay)))

        // Moving to screen edge while rejected/locked must NOT cross
        let moveEffects = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: ctxZero, nowMs: 2010)
        try kvmExpect(moveEffects.isEmpty)
        try kvmExpectEqual(sm.state, .locked)

        // Inactive shared monitor with identical non-empty pnpId & non-zero serialNumber -> blocked
        let macSharedDisp = makeDisplay(
            key: "mac-shared", name: "Redmi Shared", pnpId: "XMI27B3", serialNumber: 987654,
            boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: true, isSmartMonitor: true
        )
        let winInactiveShared = makeDisplay(
            key: "win-shared", name: "Redmi Shared", pnpId: "XMI27B3", serialNumber: 987654,
            boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: false, isSmartMonitor: true
        )
        let macSharedTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macSharedDisp])
        let winInactiveSharedTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winInactiveShared])
        let macOnlyLeases = [[PortHostLease(port: 29, os: .mac, hostId: "AABBCCDD", uptimeSec: 100)]]
        let blockedEval = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "AABBCCDD",
            smartMonitorPortLeases: macOnlyLeases,
            localActiveDisplayKeys: ["mac-shared"],
            peerTopology: winInactiveSharedTopo,
            localTopology: macSharedTopo
        )
        try kvmExpectEqual(blockedEval.allSharedOnLocal, true)
        try kvmExpectEqual(blockedEval.peerIndependentActiveCount, 0)
        try kvmExpectEqual(
            SoftKvmTopologyGate.evaluate(
                isPeerConnected: true,
                peerTopology: winInactiveSharedTopo,
                portHostAllSharedDisplaysOnLocal: blockedEval.allSharedOnLocal,
                peerIndependentActiveDisplayCount: blockedEval.peerIndependentActiveCount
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
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 100)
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
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpectEqual(sm.isCrossingArmedOnRemote, false)
        try kvmExpect(reclaimEffects.contains(.releaseLocalInput(warpTo: nil)))
        try kvmExpect(reclaimEffects.contains(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "emergency_reclaim"))))
        try kvmExpect(reclaimEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == sid && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })
        try kvmExpect(reclaimEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync && p.crossingActive == false && p.cursorLockedOnPeer == false
            }
            return false
        })
        try kvmExpect(reclaimEffects.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: nil,
            initiatorOs: "macos",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))
    }

    // 7. Leading-edge mouse coalescer & 120-unit scroll wheel accumulator
    test("前沿即时鼠标相对位移合并器与 120-刻度亚格滚轮小数累加器（不吞零）") {
        var coalescer = KvmMouseDeltaCoalescer(windowMs: 2.5)
        // 首包 0ms 前沿即发，消除低频/慢速移动时的尾部定时等待
        let first = coalescer.push(dx: 3, dy: -2, atMs: 10.0)
        try kvmExpectEqual(first?.dx, 3)
        try kvmExpectEqual(first?.dy, -2)
        try kvmExpect(!coalescer.hasPending)
        // 窗口内 (11.0, 12.0 < 12.5) 合并累加不抢发，12.6ms (>= 12.5) 精确吐出合并值
        try kvmExpect(coalescer.push(dx: 4, dy: -1, atMs: 11.0) == nil)
        try kvmExpect(coalescer.push(dx: 2, dy: 5, atMs: 12.0) == nil)
        let emitted = coalescer.push(dx: 1, dy: 0, atMs: 12.6)
        try kvmExpectEqual(emitted?.dx, 7)
        try kvmExpectEqual(emitted?.dy, 4)
        try kvmExpect(!coalescer.hasPending)
        // 尾包延迟到期后由 flushIfDue 吐出
        try kvmExpect(coalescer.push(dx: 2, dy: 3, atMs: 13.5) == nil)
        try kvmExpect(coalescer.flushIfDue(atMs: 14.9) == nil)
        let tail = coalescer.flushIfDue(atMs: 15.1)
        try kvmExpectEqual(tail?.dx, 2)
        try kvmExpectEqual(tail?.dy, 3)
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

        // Discrete wheel exponential acceleration damping: a burst of -24 notches is damped to <= 3 notches (+360)
        let dampedBurst = wheel.encodeOutgoing(deltaX: 0, deltaY: -24.0, isContinuous: false, isNaturalScrolling: true)
        try kvmExpectEqual(dampedBurst?.wireY, 360)

        // Incoming Windows discrete wheel (-120) decodes as pixel units (-30px).
        wheel.reset()
        let winNotch = wheel.decodeIncoming(wireX: 0, wireY: -120, isContinuous: false)
        try kvmExpectEqual(winNotch?.usePixelUnits, true)
        try kvmExpectEqual(winNotch?.deltaY, -30)

        // Small continuous fractional pixels (0.3 * 4 = 1.2 wire units each, 5 steps = 6 wire units exact)
        var totalWireY: Int32 = 0
        for _ in 0..<5 {
            if let out = wheel.encodeOutgoing(deltaX: 0, deltaY: 0.3, isContinuous: true, isNaturalScrolling: false) {
                totalWireY += out.wireY
            }
        }
        try kvmExpectEqual(totalWireY, 6)
    }

    // 8. KeyUpSweepTracker 1500ms watchdog + disconnect + keepalive 100ms + watchdog emergency_reclaim
    test("KeyUpSweepTracker 1500ms 看门狗超时、100ms 保活、看门狗回发 emergency_reclaim 与断连自动释放全部按住键") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: nil)

        // Master 100ms keepalive + immediate initial keepalive on CrossEnter
        var masterSM = SoftKvmStateMachine()
        _ = masterSM.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 1000)
        let crossEffects = masterSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 1000)
        try kvmExpect(crossEffects.contains {
            if case .sendInputBatch(let b) = $0 { return b.flags.contains(.keepalive) && b.events.isEmpty }
            return false
        }, "entering crossedToPeer must immediately emit initial keepalive batch")
        try kvmExpect(masterSM.tick(nowMs: 1090, context: ctx).isEmpty)
        let kaEffects = masterSM.tick(nowMs: 1100, context: ctx)
        guard case .sendInputBatch(let kaBatch) = kaEffects.first else {
            throw SoftKvmTestError(description: "expected 100ms keepalive batch")
        }
        try kvmExpect(kaBatch.flags.contains(.keepalive))
        try kvmExpect(kaBatch.events.isEmpty)

        // Controlled host > 1500ms watchdog triggers Key-Up Sweep, sends emergency_reclaim, and exits controlled state
        let slaveCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: nil)
        var slaveSM = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 7, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 100, entryY: 100, swapCmdCtrl: false, tsMs: 2000)
        _ = slaveSM.handleIncomingCrossEnter(enter, context: slaveCtx, nowMs: 2000)
        let batch = KvmInputBatch(
            sessionId: 7,
            flags: [],
            events: [
                .key(hidUsage: HidKeyMap.Usage.leftShift, isDown: true),
                .key(hidUsage: 0x04, isDown: true), // 'A'
                .mouseButton(.right, isDown: true),
            ]
        )
        _ = slaveSM.handleIncomingInputBatch(batch, context: slaveCtx, nowMs: 2050)
        // 3550 - 2050 = 1500ms (not expired yet)
        try kvmExpect(slaveSM.tick(nowMs: 3550, context: slaveCtx).isEmpty)
        try kvmExpectEqual(slaveSM.state, .pooledLocalFocus)
        try kvmExpectEqual(slaveSM.activeSessionId, 7)

        // 3551 - 2050 = 1501ms (> 1500ms -> watchdog triggers sweep + emergency_reclaim to rescue peer cursor!)
        let wdEffects = slaveSM.tick(nowMs: 3551, context: slaveCtx)
        try kvmExpectEqual(slaveSM.state, .locked)
        try kvmExpect(wdEffects.contains(.executeLocalKeyUpSweep(
            keys: [0x04, HidKeyMap.Usage.leftShift],
            buttons: [KvmMouseButton.right.rawValue]
        )))
        try kvmExpect(wdEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == 7 && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        }, "watchdog expiry must emit emergency_reclaim so master unlocks hidden cursor")

        // SoftKvmToggleHotkeyConfig default (⌃ + ⌘ + K) & KvmWheelDeltaCoalescer 8ms coalescing
        let toggleDefault = SoftKvmToggleHotkeyConfig.defaultToggle
        try kvmExpectEqual(toggleDefault.keyCode, UInt16(kVK_ANSI_K))
        try kvmExpectEqual(toggleDefault.displayString, "⌃ + ⌘ + K")
        try kvmExpectEqual(toggleDefault.matches(keyCode: UInt16(kVK_ANSI_K), modifierFlags: [.maskControl, .maskCommand]), true)
        try kvmExpectEqual(toggleDefault.matches(keyCode: UInt16(kVK_ANSI_K), modifierFlags: [.maskControl, .maskCommand, .maskAlphaShift, .maskNonCoalesced]), true)
        try kvmExpectEqual(toggleDefault.matches(keyCode: UInt16(kVK_ANSI_K), modifierFlags: [.maskControl, .maskAlternate]), false)

        var wheelCoal = KvmWheelDeltaCoalescer(windowMs: 8.0)
        try kvmExpect(wheelCoal.push(wireX: 0, wireY: 12, isContinuous: true, atMs: 100.0) == nil)
        try kvmExpect(wheelCoal.push(wireX: 0, wireY: 18, isContinuous: true, atMs: 104.0) == nil)
        let flushedWheel = wheelCoal.push(wireX: 0, wireY: 30, isContinuous: true, atMs: 108.5)
        try kvmExpectEqual(flushedWheel?.wireY, 60)
        try kvmExpectEqual(flushedWheel?.isContinuous, true)
    }

    // 9. Config Soft KVM Toggle hotkey persistence & smooth legacy migration
    test("Config Soft KVM 默认偏好、自定义 Toggle 快捷键持久化与老配置平滑迁移") {
        let suite = "MiDisplayTests.softKvm.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        try kvmExpectEqual(Config.softKvmEnabled(in: defaults), true)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), .defaultToggle)
        try kvmExpectEqual(Config.softKvmSwapCmdCtrl(in: defaults), true)
        try kvmExpectEqual(Config.softKvmSwitchFocusFollow(in: defaults), false)

        // 写入旧版 HoldToCrossTriggerConfig JSON 到旧 key -> 自动平滑迁移为默认 ⌃ + ⌘ + K
        let legacyJson = #"{"preset":"controlCommand","customModifierFlagsRaw":0}"#.data(using: .utf8)!
        defaults.set(legacyJson, forKey: Config.softKvmTriggerConfigKey)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), .defaultToggle)

        // 保存自定义合法 Toggle 快捷键（如 ⌥ + ⇧ + X）-> 持久化并准确读回，不再强制覆写！
        let customHotkey = SoftKvmToggleHotkeyConfig(
            keyCode: UInt16(kVK_ANSI_X),
            modifierFlagsRaw: CGEventFlags.maskAlternate.rawValue | CGEventFlags.maskShift.rawValue
        )
        Config.setSoftKvmToggleHotkey(customHotkey, in: defaults)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), customHotkey)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults).displayString, "⌥ + ⇧ + X")

        Config.setSoftKvmEnabled(false, in: defaults)
        Config.setSoftKvmSwapCmdCtrl(false, in: defaults)
        Config.setSoftKvmSwitchFocusFollow(true, in: defaults)
        try kvmExpectEqual(Config.softKvmEnabled(in: defaults), true)
        try kvmExpectEqual(Config.softKvmSwapCmdCtrl(in: defaults), true)
        try kvmExpectEqual(Config.softKvmSwitchFocusFollow(in: defaults), true)
        // 旧版 UserDefaults 若持久化了 false，读取时自动迁移回 true 并覆写持久化
        defaults.set(false, forKey: Config.softKvmEnabledKey)
        try kvmExpectEqual(Config.softKvmEnabled(in: defaults), true)
        try kvmExpectEqual(defaults.bool(forKey: Config.softKvmEnabledKey), true)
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
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: -756, y: 1439.5), nowMs: 100)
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
        try kvmExpectNear(sentEnter?.entryY ?? 0, 6.0, tolerance: 0.5, "6pt inside top edge of win-laptop")
    }

    // 11. Fix 1: Dual independent Smart Monitor (XMI27B3, serialNumber: 0) must NOT falsely block crossing
    test("Fix 1: 双独立智能屏 XMI27B3（Mac 内置+竖屏 XMI27B3 <-> Windows 横屏 XMI27B3, serial=0）正常武装并跨屏") {
        let macBuiltin = makeDisplay(
            key: "mac-builtin", name: "Built-in", pnpId: "APP0001", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196, isActive: true, isSmartMonitor: false
        )
        let macSmartVert = makeDisplay(
            key: "mac-xmi-vert", name: "XMI27B3", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: -600, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597, isActive: true, isSmartMonitor: true
        )
        let winSmartHoriz = makeDisplay(
            key: "win-xmi-horiz", name: "XMI27B3", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isActive: true, isSmartMonitor: true
        )
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2, displays: [macBuiltin, macSmartVert])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Windows PC", os: "windows", activeDisplayCount: 1, displays: [winSmartHoriz])

        // 即使 Mac 侧智能屏租约仅含 Mac 条目，Windows 侧仍有独立活跃的 XMI27B3，绝不能误判为“无活跃屏”
        let macOnlyLeases = [[PortHostLease(port: 29, os: .mac, hostId: "MAC-1", uptimeSec: 120)]]
        let gateEval = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "MAC-1",
            smartMonitorPortLeases: macOnlyLeases,
            localActiveDisplayKeys: ["mac-builtin", "mac-xmi-vert"],
            peerTopology: winTopo,
            localTopology: macTopo
        )
        try kvmExpectEqual(gateEval.allSharedOnLocal, false, "second independent XMI27B3 on Windows must not be marked owned by local")
        try kvmExpectEqual(gateEval.peerIndependentActiveCount, 1, "peer has 1 active XMI27B3")
        try kvmExpectEqual(
            SoftKvmTopologyGate.evaluate(
                isPeerConnected: true,
                peerTopology: winTopo,
                portHostAllSharedDisplaysOnLocal: gateEval.allSharedOnLocal,
                peerIndependentActiveDisplayCount: gateEval.peerIndependentActiveCount
            ),
            nil
        )

        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 6000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-xmi-vert", name: "XMI27B3", isBuiltin: false, isPrimary: false, rotationDegrees: 90, widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: -336, yMm: -130.5),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Windows PC", displayKey: "win-xmi-horiz", name: "XMI27B3", isBuiltin: false, isPrimary: true, rotationDegrees: 0, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "MacBook Pro", displayKey: "mac-builtin", name: "Built-in", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 597, yMm: 140),
            ]
        )
        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-1",
            peerHostName: "Windows PC",
            localTopology: macTopo,
            peerTopology: winTopo,
            unifiedLayout: unified,
            portHostAllSharedDisplaysOnLocal: gateEval.allSharedOnLocal,
            peerIndependentActiveDisplayCount: gateEval.peerIndependentActiveCount
        )
        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: -10, y: 680), nowMs: 100)
        try kvmExpectEqual(sm.state, .armedLocal, "dual XMI27B3 setup must enter armedLocal")
        let effects = sm.handleLocalCursorMove(to: CGPoint(x: 15, y: 680), delta: CGVector(dx: 25, dy: 0), context: ctx, nowMs: 110)
        try kvmExpect(sm.state.isCrossedToPeer, "dual XMI27B3 setup must cross cleanly")
        try kvmExpect(effects.contains {
            if case .sendCrossEnter(let enter) = $0 { return enter.targetDisplayKey == "win-xmi-horiz" }
            return false
        })
    }

    // 12. Fix 2 & Fix 5: Sandwich multi-display internal seam segment crossing (-12 -> +18) & exit-edge resting anchor
    test("Fix 2 & Fix 5: 夹心多屏单帧跨内接缝线段穿越（-12 -> +18）与精确退出点锚定（不跳回屏幕中心）") {
        // 物理排列：[Mac 竖屏 (-1440..0)] | [Windows (0..2560)] | [Mac 内置 (0..1512)]
        // macOS 系统空间自动闭合夹心缝隙，因此 Mac 竖屏与 Mac 内置在 x=0 处无系统阻挡墙
        let macVert = makeDisplay(
            key: "mac-vert", name: "Mac Vertical", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597, isSmartMonitor: true
        )
        let macBuiltin = makeDisplay(
            key: "mac-builtin", name: "Built-in", pnpId: "APP0001", serialNumber: 0,
            boundsX: 0, boundsY: 800, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196
        )
        let winCenter = makeDisplay(
            key: "win-center", name: "Win Horizontal", pnpId: "XMI27B3", serialNumber: 0,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336, isSmartMonitor: true
        )
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macVert, macBuiltin])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winCenter])

        // 物理坐标：Mac Vertical x=[-336..0], y=[0..597]; Win Center x=[0..597], y=[130.5..466.5]; Mac Builtin x=[597..899], y=[270.5..466.5]
        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 7000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-vert", name: "Mac Vertical", isBuiltin: false, isPrimary: false, rotationDegrees: 90, widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: -336, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Win", displayKey: "win-center", name: "Win Horizontal", isBuiltin: false, isPrimary: true, rotationDegrees: 0, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 130.5),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin", name: "Built-in", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 597, yMm: 270.5),
            ]
        )
        let macCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: "MAC-1", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified
        )

        var sm = SoftKvmStateMachine()
        // 开启跨屏模式时指针停在 Mac Vertical 内侧 (-12, 1270)
        _ = sm.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: -12, y: 1270), nowMs: 100)
        try kvmExpectEqual(sm.state, .armedLocal)

        // 单帧高速越过内部无缝边界 x=0：(-12, 1270) -> (+18, 1295), delta=(+30, +25)
        // t = (0 - (-12)) / (18 - (-12)) = 12/30 = 0.4 => crossY = 1270 + 0.4 * 25 = 1280.0（精确对应 Win 垂直中点 y=720!）
        let crossEffects = sm.handleLocalCursorMove(
            to: CGPoint(x: 18, y: 1295),
            delta: CGVector(dx: 30, dy: 25),
            context: macCtx,
            nowMs: 116
        )
        try kvmExpect(sm.state.isCrossedToPeer, "single-frame internal seam jump -12 -> +18 must cross")
        var sentEnter: KvmCrossEnterPayload?
        var anchorPoint: CGPoint?
        for e in crossEffects {
            if case .sendCrossEnter(let p) = e { sentEnter = p }
            if case .captureLocalInput(let pt) = e { anchorPoint = pt }
        }
        try kvmExpectEqual(sentEnter?.targetDisplayKey, "win-center")
        try kvmExpectNear(sentEnter?.entryX ?? -1, 6.0, tolerance: 0.1, "entryX 6pt inside Win left edge")
        try kvmExpectNear(sentEnter?.entryY ?? -1, 720.0, tolerance: 1.5, "linearly interpolated crossY=1280 maps to Win vertical center y=720")

        // Fix 5: 本机锚定停放点必须是 (-1.0, 1280.0)，1pt 位于 Mac Vertical 内侧，绝不跳到中心 (-720, 1280) 或越界到 Mac Builtin (+18)
        guard let anchor = anchorPoint else {
            throw SoftKvmTestError(description: "expected captureLocalInput anchor")
        }
        try kvmExpectNear(Double(anchor.x), -1.0, tolerance: 0.1, "exit anchor must stay 1pt inside Mac Vertical, not jump to Built-in or center")
        try kvmExpectNear(Double(anchor.y), 1280.0, tolerance: 0.5, "exit anchor Y must match interpolated crossY")

        // 同样验证受控态（ControlledByPeer）单帧越过夹心内接缝 (-12 -> +18) 也能精准返回（越过 28ms 驻留冷却窗）
        let controlledCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "MAC-1", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified
        )
        var controlledSM = SoftKvmStateMachine()
        let incoming = KvmCrossEnterPayload(sessionId: 88, fromHostId: "WIN-1", targetDisplayKey: "mac-vert", entryX: -20, entryY: 1270, swapCmdCtrl: true, tsMs: 200)
        _ = controlledSM.handleIncomingCrossEnter(incoming, context: controlledCtx, nowMs: 200)
        _ = controlledSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 88, flags: [.crossingArmedOnRemote], events: []),
            context: controlledCtx,
            nowMs: 210
        )
        _ = controlledSM.handleControlledCursorAt(CGPoint(x: -12, y: 1270), delta: CGVector(dx: 8, dy: 0), context: controlledCtx, nowMs: 220)
        try kvmExpectEqual(controlledSM.state, .pooledLocalFocus)
        try kvmExpectEqual(controlledSM.activeSessionId, 88)
        let returnEffects = controlledSM.handleControlledCursorAt(CGPoint(x: 18, y: 1295), delta: CGVector(dx: 30, dy: 25), context: controlledCtx, nowMs: 235)
        try kvmExpectEqual(controlledSM.state, .locked, "controlled single-frame internal seam jump must return cleanly")
        try kvmExpect(returnEffects.contains {
            if case .sendCrossLeave(let leave) = $0 {
                return leave.returnDisplayKey == "win-center" && abs(leave.returnY - 720.0) <= 1.5
            }
            return false
        })
    }

    // 13. Fix 3 (migrated to Toggle mode): Continuous crossing, lock-on-peer, unlock-on-peer & Hardware Modifier Reconciliation
    test("Fix 3 / Toggle 连续跨屏、被控端光标锁定/解锁及硬件修饰键残留清洗") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2558, y: 720), nowMs: 100)
        let crossEffects = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 110)
        guard case .crossedToPeer(let sid) = sm.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }

        try kvmExpectEqual(sm.isCrossingToggleActive, true)
        try kvmExpectEqual(sm.isCrossingArmedOnRemote, true)
        try kvmExpectEqual(sm.isEffectiveCrossingArmedOnRemote, true)
        try kvmExpect(crossEffects.contains {
            if case .sendInputBatch(let b) = $0 {
                return b.flags.contains(.keepalive) && b.flags.contains(.crossingArmedOnRemote)
            }
            return false
        }, "initial keepalive must carry crossingArmedOnRemote when toggle is active")
        let moveBatchWhileOpen = sm.buildOutgoingBatch(events: [.mouseMove(dx: 10, dy: 0)], swapCmdCtrl: true, nowMs: 120)
        try kvmExpectEqual(moveBatchWhileOpen?.flags.contains(.crossingArmedOnRemote), true)

        // 跨屏中触发 Cursor Lock -> 不拉回光标，锁定在当前屏并发出 crossing_mode_sync + keepalive
        let disarmedEffects = sm.toggleCursorLock(context: ctx, nowMs: 350)
        try kvmExpectEqual(sm.state, .crossedToPeer(sessionId: sid))
        try kvmExpectEqual(sm.isCursorLockedOnPeer, true)
        try kvmExpectEqual(sm.isEffectiveCrossingArmedOnRemote, false)
        guard let disarmBatch = disarmedEffects.compactMap({ fx -> KvmInputBatch? in
            if case .sendInputBatch(let b) = fx { return b }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected immediate batch on lock-on-peer")
        }
        try kvmExpectEqual(disarmBatch.flags.contains(.crossingArmedOnRemote), false)

        // 再次触发 Cursor Lock 解锁 -> 重新解锁共享边允许推回！
        let rearmEffects = sm.toggleCursorLock(context: ctx, nowMs: 400)
        try kvmExpectEqual(sm.isCursorLockedOnPeer, false)
        try kvmExpectEqual(sm.isEffectiveCrossingArmedOnRemote, true)
        guard let rearmBatch = rearmEffects.compactMap({ fx -> KvmInputBatch? in
            if case .sendInputBatch(let b) = fx { return b }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected immediate batch on unlock-on-peer")
        }
        try kvmExpect(rearmBatch.flags.contains(.crossingArmedOnRemote), "unlock toggle must arm remote return")

        // 返回本机时跨屏开关仍开 -> 直接进入 .armedLocal 并挂载 entryBounceGuard！
        let leave = KvmCrossLeavePayload(sessionId: sid, returnDisplayKey: "mac-1", returnX: 2554, returnY: 720, reason: "edge_return")
        let backEffects = sm.handleIncomingCrossLeave(leave, context: ctx, nowMs: 450)
        try kvmExpectEqual(sm.state, .armedLocal)
        try kvmExpectEqual(sm.isCrossingToggleActive, true)
        try kvmExpect(sm.entryBounceGuard != nil, "returning into .armedLocal must mount entryBounceGuard")
        try kvmExpectEqual(backEffects.first, .releaseLocalInput(warpTo: CGPoint(x: 2554, y: 720)))

        // 再次 Toggle 关闭切回 .locked
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2554, y: 720), nowMs: 500)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)

        // 验证 .hidSystemState 硬件修饰键对账清洗残留修饰位与键码
        var staleKeys: Set<UInt16> = [UInt16(kVK_Control), UInt16(kVK_Option), UInt16(kVK_RightOption), UInt16(kVK_ANSI_A)]
        let reconciled = HidKeyMap.reconcileModifierFlags(
            currentFlags: [.maskControl, .maskAlternate],
            hardwareFlags: [],
            heldKeyCodes: &staleKeys
        )
        try kvmExpect(!reconciled.contains(.maskControl), "stale Control flag must be cleared")
        try kvmExpect(!reconciled.contains(.maskAlternate), "stale Option flag must be cleared")
        try kvmExpect(!staleKeys.contains(UInt16(kVK_Control)))
        try kvmExpect(!staleKeys.contains(UInt16(kVK_Option)))
        try kvmExpect(!staleKeys.contains(UInt16(kVK_RightOption)))
        try kvmExpect(staleKeys.contains(UInt16(kVK_ANSI_A)), "non-modifier keys remain untouched by modifier flag reconciliation")
    }

    // 14. Fix 4: Accurate macOS keyboard injection (preserve non-mod CGEventFlags + UCKeyTranslate Shift+A / Shift+1)
    test("Fix 4: 键盘注入保留内部 CGEventFlags 并通过 UCKeyTranslate 精确翻译 Shift+A / Shift+1") {
        // 1) 保留 CGEvent 自身内部非修饰标志位（0x20000000 与 0x100），仅替换修饰位
        let baseFlags = CGEventFlags(rawValue: 0x2000_0100 | CGEventFlags.maskCommand.rawValue)
        let merged = HidKeyMap.applyingSynthesizedFlags(
            to: baseFlags,
            heldHidModifiers: [HidKeyMap.Usage.leftShift],
            capsLockOn: false,
            forKeyCode: CGKeyCode(kVK_ANSI_A)
        )
        try kvmExpect((merged.rawValue & 0x2000_0100) == 0x2000_0100, "internal non-modifier CGEventFlags bits must be preserved")
        try kvmExpect(merged.contains(.maskShift), "Shift bit must be applied")
        try kvmExpect(!merged.contains(.maskCommand), "stale Command bit must be cleared")

        // 2) Shift + A -> "A"
        let shiftA = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_A),
            heldHidModifiers: [HidKeyMap.Usage.leftShift],
            capsLockOn: false
        )
        try kvmExpectEqual(shiftA.map { String(utf16CodeUnits: $0, count: $0.count) }, "A")

        // 3) Shift + 1 -> "!"（英文键盘布局）或 "！"（当前系统激活中文全角标点键盘布局时）
        let shift1 = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_1),
            heldHidModifiers: [HidKeyMap.Usage.leftShift],
            capsLockOn: false
        )
        let shift1Str = shift1.map { String(utf16CodeUnits: $0, count: $0.count) }
        try kvmExpect(shift1Str == "!" || shift1Str == "！", "Shift+1 expected ! or ！, got \(String(describing: shift1Str))")

        // 4) CapsLock + A -> "A"
        let capsA = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_A),
            heldHidModifiers: [],
            capsLockOn: true
        )
        try kvmExpectEqual(capsA.map { String(utf16CodeUnits: $0, count: $0.count) }, "A")

        // 5) 普通无修饰按键返回 nil，不干扰 macOS 原生拼音输入法
        let plainA = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_A),
            heldHidModifiers: [],
            capsLockOn: false
        )
        try kvmExpectEqual(plainA, nil)

        // 6) Command / Control 快捷键组合返回 nil，保证 ⌘⇧A / ⌃⇧C 快捷键正常触发
        let cmdShiftA = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_A),
            heldHidModifiers: [HidKeyMap.Usage.leftGui, HidKeyMap.Usage.leftShift],
            capsLockOn: false
        )
        try kvmExpectEqual(cmdShiftA, nil)
        let ctrlShiftA = HidKeyMap.translatePrintableUnicode(
            for: CGKeyCode(kVK_ANSI_A),
            heldHidModifiers: [HidKeyMap.Usage.leftControl, HidKeyMap.Usage.leftShift],
            capsLockOn: false
        )
        try kvmExpectEqual(ctrlShiftA, nil)

        // 7) 非可打印导航/控制键返回 nil，保证 Shift+Tab / Shift+Arrow / Option+Backspace 行为正常
        try kvmExpectEqual(
            HidKeyMap.translatePrintableUnicode(for: CGKeyCode(kVK_Tab), heldHidModifiers: [HidKeyMap.Usage.leftShift], capsLockOn: false),
            nil
        )
        try kvmExpectEqual(
            HidKeyMap.translatePrintableUnicode(for: CGKeyCode(kVK_LeftArrow), heldHidModifiers: [HidKeyMap.Usage.leftShift], capsLockOn: false),
            nil
        )
        try kvmExpectEqual(
            HidKeyMap.translatePrintableUnicode(for: CGKeyCode(kVK_Delete), heldHidModifiers: [HidKeyMap.Usage.leftAlt], capsLockOn: false),
            nil
        )
    }

    // 15. v2 Symmetric Peer: legacy role=.controlled has full parity for Toggle OFF & 3×Esc reclaim
    test("Fix 6 (v2 对等无主从): 旧 role=.controlled 亦具备完整对称 Toggle OFF 与 3×Esc 紧急收回能力") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 3840, boundsH: 2160, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let peerCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var macSM = SoftKvmStateMachine()
        // 1) Windows 跨入 Mac，持续发送空 keepalive + 按住 Shift 键
        let enter = KvmCrossEnterPayload(sessionId: 51, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 400, entryY: 500, swapCmdCtrl: true, tsMs: 1000)
        _ = macSM.handleIncomingCrossEnter(enter, context: peerCtx, nowMs: 1000)
        _ = macSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 51, flags: [.swapCmdCtrl], events: [.key(hidUsage: HidKeyMap.Usage.leftShift, isDown: true)]),
            context: peerCtx,
            nowMs: 1050
        )
        _ = macSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 51, flags: [.keepalive, .swapCmdCtrl], events: []),
            context: peerCtx,
            nowMs: 1200
        )
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpectEqual(macSM.activeSessionId, 51)

        // 2) v2 对等无主从：3×Esc 紧急收回立即生效并清理按住的远端修饰键
        _ = macSM.handleLocalEscapePress(isRepeat: false, nowMs: 1220)
        _ = macSM.handleLocalEscapePress(isRepeat: false, nowMs: 1320)
        let escReclaim = macSM.handleLocalEscapePress(isRepeat: false, nowMs: 1420)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpect(escReclaim.contains(.executeLocalKeyUpSweep(keys: [HidKeyMap.Usage.leftShift], buttons: [])))
        try kvmExpect(escReclaim.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == 51 && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })

        // 3) 即使传入旧 role=.controlled，本机也可直接 Toggle ON 进入 .pooledLocalFocus 再 Toggle OFF 退回 .locked
        let toggleOnFx = macSM.toggleCrossingMode(context: peerCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 2000)
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpect(toggleOnFx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on")))
        let toggleOffFx = macSM.toggleCrossingMode(context: peerCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 2050)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpect(toggleOffFx.contains(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "toggle_off")))
    }

    // 16. Real 3-screen physical overlap seam strictness (no blind full-edge expansion, Bug 1B Core Fix)
    test("真实三屏物理重叠非盲扩测试：Win 27\" 竖屏 + Mac 27\" 横屏有效边缝严格 [394.3, 2582.5]、非重叠死区不误跨、往返物理高度差 < 0.5mm") {
        let macBuiltin = makeDisplay(
            key: "MAC-BUILTIN", name: "内置显示器", pnpId: "APPA04E", serialNumber: 1,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982, widthMm: 301.2, heightMm: 195.6
        )
        let macHoriz = makeDisplay(
            key: "MAC-27-HORIZ", name: "Mac 27\"", pnpId: "XMI27B3", serialNumber: 2,
            boundsX: -2560, boundsY: -516, boundsW: 2560, boundsH: 1440, widthMm: 599.3, heightMm: 340.2, isSmartMonitor: true
        )
        let winVert = makeDisplay(
            key: "WIN-27-VERT", name: "Win 27\" Portrait", pnpId: "XMI27B3", serialNumber: 3,
            boundsX: 0, boundsY: 0, boundsW: 2160, boundsH: 3840, widthMm: 336.0, heightMm: 597.0, isSmartMonitor: true
        )
        let macTopo = PeerHostTopology(hostId: "MAC-REAL", hostName: "MacBook Pro", os: "macos", activeDisplayCount: 2, displays: [macBuiltin, macHoriz])
        let winTopo = PeerHostTopology(hostId: "WIN-REAL", hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winVert])
        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 9000,
            updatedByHostId: "WIN-REAL",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-REAL", hostOs: "macos", hostName: "MacBook Pro", displayKey: macBuiltin.displayKey, pnpId: "APPA04E", serialNumber: 1, name: "内置显示器", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982, xMm: -900.5, yMm: -54.9),
                UnifiedDisplayPlacement(hostId: "MAC-REAL", hostOs: "macos", hostName: "MacBook Pro", displayKey: macHoriz.displayKey, pnpId: "XMI27B3", serialNumber: 2, name: "Mac 27\"", isBuiltin: false, isPrimary: false, rotationDegrees: 0, widthMm: 599.3, heightMm: 340.2, logicalW: 2560, logicalH: 1440, xMm: -599.3, yMm: -195.1),
                UnifiedDisplayPlacement(hostId: "WIN-REAL", hostOs: "windows", hostName: "mpc", displayKey: winVert.displayKey, pnpId: "XMI27B3", serialNumber: 3, name: "Win 27\" Portrait", isBuiltin: false, isPrimary: true, rotationDegrees: 90, widthMm: 336.0, heightMm: 597.0, logicalW: 2160, logicalH: 3840, xMm: 0.0, yMm: -256.4),
            ]
        )

        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "WIN-REAL", peerHostName: "MacBook Pro", localTopology: winTopo, peerTopology: macTopo, unifiedLayout: unified)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "MAC-REAL", peerHostName: "mpc", localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified)

        // 1) Win 侧有效边缝必须严格为 [394.3, 2582.5] (±1px)，绝不盲扩至 [0, 3840]
        let winSeams = SoftKvmStateMachine.resolveActiveSeams(context: winCtx)
        try kvmExpectEqual(winSeams.count, 1, "expected 1 cross-host seam on Win vertical left edge")
        let winSeam = winSeams[0]
        try kvmExpectEqual(winSeam.localEdge, .left)
        try kvmExpectNear(winSeam.localSeamStartPt, 394.3, tolerance: 1.0, "Win seam start must strictly match physical overlap 394.3px")
        try kvmExpectNear(winSeam.localSeamEndPt, 2582.5, tolerance: 1.0, "Win seam end must strictly match physical overlap 2582.5px")

        // 2) 非重叠死区 y_win=100 与 y_win=3400 必须 crossingHitPoint == nil
        try kvmExpect(
            winSeam.crossingHitPoint(from: CGPoint(x: 10, y: 100), to: CGPoint(x: 0.2, y: 100), delta: CGVector(dx: -10, dy: 0)) == nil,
            "upper non-overlap dead zone y_win=100 must NOT cross"
        )
        try kvmExpect(
            winSeam.crossingHitPoint(from: CGPoint(x: 10, y: 3400), to: CGPoint(x: 0.2, y: 3400), delta: CGVector(dx: -10, dy: 0)) == nil,
            "lower non-overlap dead zone y_win=3400 must NOT cross"
        )

        // 3) 重叠区内双向 CrossEnter <-> CrossLeave 物理高度差 < 0.5mm
        let testWinY = 1488.0 // 重叠区中段
        let winStartMmY = -256.4 + (testWinY / 3840.0) * 597.0

        var winSM = SoftKvmStateMachine()
        var macSM = SoftKvmStateMachine()
        _ = winSM.toggleCrossingMode(context: winCtx, cursor: CGPoint(x: 12, y: testWinY), nowMs: 100)
        let enterFx = winSM.handleLocalCursorMove(to: CGPoint(x: 0.2, y: testWinY), delta: CGVector(dx: -12, dy: 0), context: winCtx, nowMs: 112)
        var enterPayload: KvmCrossEnterPayload?
        var initKa: KvmInputBatch?
        for e in enterFx {
            if case .sendCrossEnter(let p) = e { enterPayload = p }
            if case .sendInputBatch(let b) = e { initKa = b }
        }
        guard let enter = enterPayload, let ka = initKa else {
            throw SoftKvmTestError(description: "expected CrossEnter and initial keepalive within overlap zone")
        }
        try kvmExpectEqual(enter.targetDisplayKey, "MAC-27-HORIZ")
        let macEntryMmY = -195.1 + ((enter.entryY - (-516.0)) / 1440.0) * 340.2
        try kvmExpect(abs(macEntryMmY - winStartMmY) < 0.5, "CrossEnter physical height delta must be < 0.5mm, got \(abs(macEntryMmY - winStartMmY))")

        // 从 Mac 同一高度返程回 Win，验证 CrossLeave 物理高度差同样 < 0.5mm
        _ = macSM.handleIncomingCrossEnter(enter, context: macCtx, nowMs: 115)
        _ = macSM.handleIncomingInputBatch(ka, context: macCtx, nowMs: 115)
        _ = macSM.handleControlledCursorAt(CGPoint(x: -30, y: enter.entryY), delta: CGVector(dx: -24, dy: 0), context: macCtx, nowMs: 130)
        let leaveFx = macSM.handleControlledCursorAt(CGPoint(x: -0.2, y: enter.entryY), delta: CGVector(dx: 10, dy: 0), context: macCtx, nowMs: 160)
        var leavePayload: KvmCrossLeavePayload?
        for e in leaveFx {
            if case .sendCrossLeave(let l) = e { leavePayload = l }
        }
        guard let leave = leavePayload else {
            throw SoftKvmTestError(description: "expected CrossLeave on return within overlap zone")
        }
        try kvmExpectEqual(leave.returnDisplayKey, "WIN-27-VERT")
        let winReturnMmY = -256.4 + (leave.returnY / 3840.0) * 597.0
        try kvmExpect(abs(winReturnMmY - winStartMmY) < 0.5, "round-trip CrossEnter<->CrossLeave physical height delta must be < 0.5mm, got \(abs(winReturnMmY - winStartMmY))")
    }

    // 17. Bidirectional desync self-healing: disabled CrossEnter & orphaned 0x32 KvmInputBatch auto-rescue master via emergency_reclaim
    test("Fix 8: 双端状态失步强自愈（未开启拒收 CrossEnter 与 Locked 态收到孤儿 0x32 包自动回发 emergency_reclaim 解锁主控光标）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let disabledCtx = SoftKvmContext(isEnabled: false, isPeerConnected: true, role: .controlled, localHostId: "WIN", localTopology: winTopo, peerTopology: macTopo)
        let enabledCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", localTopology: winTopo, peerTopology: macTopo)

        // (a) 受控端被关闭时收到 0x30 CrossEnter -> 必须回发 emergency_reclaim，绝不把主控端困在隐藏光标态
        var winSM = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 88, fromHostId: "MAC", targetDisplayKey: "win-1", entryX: 2, entryY: 720, swapCmdCtrl: true, tsMs: 100)
        let rejectFx = winSM.handleIncomingCrossEnter(enter, context: disabledCtx, nowMs: 100)
        try kvmExpectEqual(winSM.state, .locked)
        try kvmExpect(rejectFx.contains(.sendControlSync(KvmControlSyncPayload(
            sessionId: 88,
            action: KvmControlSyncPayload.actionEmergencyReclaim,
            targetDisplayKey: ""
        ))))

        // (b) 300ms 宽限期内的在途尾包静默丢弃不重发，超出 300ms 后若主控端仍卡在 crossedToPeer 发 0x32 -> 自动回发 emergency_reclaim 解救主控端！
        let (_, withinGraceFx) = winSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 88, flags: [], events: [.mouseMove(dx: 5, dy: 0)]),
            context: enabledCtx,
            nowMs: 250
        )
        try kvmExpect(withinGraceFx.isEmpty, "in-flight tail packet within 300ms grace window should not spam duplicate reclaim")

        var macMaster = SoftKvmStateMachine()
        _ = macMaster.toggleCrossingMode(context: SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo), cursor: CGPoint(x: 2558, y: 720), nowMs: 400)
        _ = macMaster.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 6, dy: 0), context: SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo), nowMs: 410)
        try kvmExpect(macMaster.state.isCrossedToPeer)
        let activeCrossSid = macMaster.activeSessionId!

        // 假设对端处于 Locked 且超出 300ms 宽限期（t = 500ms）收到 Mac 发来的孤儿 0x32 包：
        let (_, orphanFx) = winSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: activeCrossSid, flags: [], events: [.mouseMove(dx: 10, dy: 2)]),
            context: enabledCtx,
            nowMs: 500
        )
        var rescuePayload: KvmControlSyncPayload?
        for e in orphanFx {
            if case .sendControlSync(let p) = e { rescuePayload = p }
        }
        try kvmExpectEqual(rescuePayload?.action, KvmControlSyncPayload.actionEmergencyReclaim)

        // Mac 收到该自愈帧后立即恢复本地光标显示并回到 .locked！
        if let rescuePayload {
            let macRescueFx = macMaster.handleIncomingControlSync(
                rescuePayload,
                context: SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo),
                nowMs: 505
            )
            try kvmExpectEqual(macMaster.state, .locked)
            try kvmExpect(macRescueFx.contains(.releaseLocalInput(warpTo: nil)))
        }
    }

    // 18. Leading-edge 250Hz (4ms) mouse coalescing + concurrent move/wheel same-frame batch packing
    test("前沿即时 250Hz 鼠标移动节流（4ms）与并发移动+滚轮同帧合并打包") {
        try kvmExpectEqual(SoftKvmWireConstants.mouseCoalesceWindowMs, 4.0)
        try kvmExpectEqual(SoftKvmWireConstants.wheelCoalesceWindowMs, 16.0)

        var mouseCoal = KvmMouseDeltaCoalescer()
        var wheelCoal = KvmWheelDeltaCoalescer()

        // t=100.0ms 首帧 0ms 前沿即时发出；100..104ms 窗口内持续 1000Hz 移动累加，t=104.2ms 锁定 4ms 节拍吐出
        let lead = mouseCoal.push(dx: 2, dy: -1, atMs: 100.0)
        try kvmExpectEqual(lead?.dx, 2)
        try kvmExpectEqual(lead?.dy, -1)
        try kvmExpect(wheelCoal.push(wireX: 0, wireY: 120, isContinuous: false, atMs: 101.0) == nil)
        try kvmExpect(mouseCoal.push(dx: 3, dy: 2, atMs: 102.0) == nil)
        try kvmExpect(mouseCoal.push(dx: 4, dy: 0, atMs: 103.5) == nil)
        let move1 = mouseCoal.push(dx: 1, dy: 1, atMs: 104.2)
        try kvmExpectEqual(move1?.dx, 8)
        try kvmExpectEqual(move1?.dy, 3)
        // t=104.2ms 滚轮尚未到期（16ms 窗口），不拆包提前抢发
        try kvmExpect(wheelCoal.flushIfDue(atMs: 104.2) == nil)

        // 120/125Hz 低频移动（间隔 >= 4ms）每帧均 0ms 零延迟即时发出，绝不落入尾部等待拍频
        let move125Hz = mouseCoal.push(dx: 5, dy: -3, atMs: 113.0)
        try kvmExpectEqual(move125Hz?.dx, 5)
        try kvmExpectEqual(move125Hz?.dy, -3)

        // t=117.5ms 距 113.0ms >= 4ms，鼠标前沿吐出同时滚轮 16ms 窗口也已到期 -> 可在同一帧 0x32 中打包发出
        let move2 = mouseCoal.push(dx: 6, dy: -2, atMs: 117.5)
        let wheel2 = wheelCoal.flushIfDue(atMs: 117.5)
        try kvmExpectEqual(move2?.dx, 6)
        try kvmExpectEqual(move2?.dy, -2)
        try kvmExpectEqual(wheel2?.wireY, 120)
        try kvmExpectEqual(wheel2?.isContinuous, false)
    }

    // 19. SoftKvmRole persistence, 0x34 role_sync backward-compatible codec, and deterministic LWW resolver
    test("SoftKvmRole 配置持久化、0x34 role_sync 兼容编解码与确定性 LWW 角色裁决") {
        let suite = "MiDisplayTests.softKvmRole.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        // 默认值：Mac 首次默认主控，controllerHostId=""，updatedAtMs=0
        try kvmExpectEqual(Config.softKvmRole(in: defaults), .controller)
        try kvmExpectEqual(Config.softKvmControllerHostId(in: defaults), "")
        try kvmExpectEqual(Config.softKvmRoleUpdatedAtMs(in: defaults), 0)

        Config.setSoftKvmRole(.controlled, in: defaults)
        Config.setSoftKvmControllerHostId("WIN-HOST", in: defaults)
        Config.setSoftKvmRoleUpdatedAtMs(1_765_800_000_123, in: defaults)
        try kvmExpectEqual(Config.softKvmRole(in: defaults), .controlled)
        try kvmExpectEqual(Config.softKvmControllerHostId(in: defaults), "WIN-HOST")
        try kvmExpectEqual(Config.softKvmRoleUpdatedAtMs(in: defaults), 1_765_800_000_123)

        // 旧版 0x34 JSON（无 controllerHostId / roleUpdatedAtMs 字段）必须向后兼容解码
        let legacyJson = Data(#"{"sessionId":9,"action":"emergency_reclaim","targetDisplayKey":""}"#.utf8)
        let legacyDecoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: legacyJson)
        try kvmExpectEqual(legacyDecoded.sessionId, 9)
        try kvmExpectEqual(legacyDecoded.action, KvmControlSyncPayload.actionEmergencyReclaim)
        try kvmExpectEqual(legacyDecoded.controllerHostId, nil)
        try kvmExpectEqual(legacyDecoded.roleUpdatedAtMs, nil)

        // 新版 0x34 role_sync 往返编解码
        let roleSync = KvmControlSyncPayload(
            sessionId: 0,
            action: KvmControlSyncPayload.actionRoleSync,
            targetDisplayKey: "",
            controllerHostId: "MAC-AAAA",
            roleUpdatedAtMs: 1_765_800_000_555
        )
        let roleSyncData = try JSONEncoder().encode(roleSync)
        let roleSyncDecoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: roleSyncData)
        try kvmExpectEqual(roleSyncDecoded, roleSync)

        // LWW Rule 1a: remoteUpdatedAtMs > localUpdatedAtMs（非空远端主控 ID）
        let r1a = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-1", localOs: "macos", localRole: .controller,
            localControllerHostId: "MAC-1", localUpdatedAtMs: 100,
            peerHostId: "WIN-1", peerOs: "windows",
            remoteControllerHostId: "WIN-1", remoteUpdatedAtMs: 200
        )
        try kvmExpectEqual(r1a, SoftKvmRoleSyncResolution(
            nextLocalRole: .controlled, nextControllerHostId: "WIN-1", nextUpdatedAtMs: 200, shouldEchoRoleSync: false
        ))

        // LWW Rule 1b: remoteUpdatedAtMs > localUpdatedAtMs 且 remoteControllerHostId 为空（对端离线时手动选了被控）-> 本机成为主控
        let r1b = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-1", localOs: "macos", localRole: .controlled,
            localControllerHostId: "WIN-1", localUpdatedAtMs: 100,
            peerHostId: "WIN-1", peerOs: "windows",
            remoteControllerHostId: "", remoteUpdatedAtMs: 250
        )
        try kvmExpectEqual(r1b, SoftKvmRoleSyncResolution(
            nextLocalRole: .controller, nextControllerHostId: "MAC-1", nextUpdatedAtMs: 250, shouldEchoRoleSync: false
        ))

        // LWW Rule 2a: localUpdatedAtMs > remoteUpdatedAtMs（本机为主控）-> 维持并回发
        let r2a = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-1", localOs: "macos", localRole: .controller,
            localControllerHostId: "", localUpdatedAtMs: 300,
            peerHostId: "WIN-1", peerOs: "windows",
            remoteControllerHostId: "WIN-1", remoteUpdatedAtMs: 200
        )
        try kvmExpectEqual(r2a, SoftKvmRoleSyncResolution(
            nextLocalRole: .controller, nextControllerHostId: "MAC-1", nextUpdatedAtMs: 300, shouldEchoRoleSync: true
        ))

        // LWW Rule 2b: localUpdatedAtMs > remoteUpdatedAtMs（本机离线选了被控、controllerHostId 为空）-> 补齐 peerHostId 并回发
        let r2b = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-1", localOs: "macos", localRole: .controlled,
            localControllerHostId: "", localUpdatedAtMs: 350,
            peerHostId: "WIN-1", peerOs: "windows",
            remoteControllerHostId: "MAC-1", remoteUpdatedAtMs: 200
        )
        try kvmExpectEqual(r2b, SoftKvmRoleSyncResolution(
            nextLocalRole: .controlled, nextControllerHostId: "WIN-1", nextUpdatedAtMs: 350, shouldEchoRoleSync: true
        ))

        // LWW Rule 3a: 同时间戳 (> 0) 且 controllerHostId 冲突 -> 字典序较小者胜出（两端裁决 100% 一致）
        let r3aMac = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-B", localOs: "macos", localRole: .controller,
            localControllerHostId: "MAC-B", localUpdatedAtMs: 500,
            peerHostId: "WIN-A", peerOs: "windows",
            remoteControllerHostId: "WIN-A", remoteUpdatedAtMs: 500
        )
        // "MAC-B" < "WIN-A" lexicographically -> MAC-B wins on both sides
        try kvmExpectEqual(r3aMac, SoftKvmRoleSyncResolution(
            nextLocalRole: .controller, nextControllerHostId: "MAC-B", nextUpdatedAtMs: 500, shouldEchoRoleSync: false
        ))
        let r3aWin = SoftKvmRoleSyncResolver.resolve(
            localHostId: "WIN-A", localOs: "windows", localRole: .controller,
            localControllerHostId: "WIN-A", localUpdatedAtMs: 500,
            peerHostId: "MAC-B", peerOs: "macos",
            remoteControllerHostId: "MAC-B", remoteUpdatedAtMs: 500
        )
        try kvmExpectEqual(r3aWin, SoftKvmRoleSyncResolution(
            nextLocalRole: .controlled, nextControllerHostId: "MAC-B", nextUpdatedAtMs: 500, shouldEchoRoleSync: false
        ))

        // LWW Rule 3b: 双方均为 0（从未手动选过）-> macOS 主控、Windows 被控；同 OS 按字典序较小 hostId 主控
        let r3bMac = SoftKvmRoleSyncResolver.resolve(
            localHostId: "ZZZ-MAC", localOs: "macos", localRole: .controlled,
            localControllerHostId: "", localUpdatedAtMs: 0,
            peerHostId: "AAA-WIN", peerOs: "windows",
            remoteControllerHostId: "AAA-WIN", remoteUpdatedAtMs: 0
        )
        try kvmExpectEqual(r3bMac, SoftKvmRoleSyncResolution(
            nextLocalRole: .controller, nextControllerHostId: "ZZZ-MAC", nextUpdatedAtMs: 0, shouldEchoRoleSync: false
        ))
        let r3bSameOs = SoftKvmRoleSyncResolver.resolve(
            localHostId: "MAC-2", localOs: "macos", localRole: .controller,
            localControllerHostId: "", localUpdatedAtMs: 0,
            peerHostId: "MAC-1", peerOs: "macos",
            remoteControllerHostId: "", remoteUpdatedAtMs: 0
        )
        try kvmExpectEqual(r3bSameOs, SoftKvmRoleSyncResolution(
            nextLocalRole: .controlled, nextControllerHostId: "MAC-1", nextUpdatedAtMs: 0, shouldEchoRoleSync: false
        ))
    }

    // 20. v2 Roleless Parity in SoftKvmStateMachine (both legacy .controller and .controlled have 100% symmetric capabilities)
    test("SoftKvmStateMachine v2 去角色化对等能力（任意角色均允许入站 CrossEnter、InputBatch、Toggle、跨出与切源移交）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])

        let legacyCtrlCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC-1", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo
        )
        let legacySlaveCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled,
            localHostId: "MAC-1", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo
        )

        // (a) 即使传入旧 role=.controller，亦完全接受入站 CrossEnter + InputBatch（不再拒收）
        var peerA = SoftKvmStateMachine()
        let incomingEnter = KvmCrossEnterPayload(
            sessionId: 77, fromHostId: "WIN-1", targetDisplayKey: "mac-1",
            entryX: 10, entryY: 720, swapCmdCtrl: true, tsMs: 1000
        )
        let enterEffects = peerA.handleIncomingCrossEnter(incomingEnter, context: legacyCtrlCtx, nowMs: 1000)
        try kvmExpectEqual(peerA.state, .pooledLocalFocus)
        try kvmExpectEqual(peerA.activeSessionId, 77)
        try kvmExpect(enterEffects.contains(.warpLocalCursor(to: CGPoint(x: 10, y: 720))))

        let (injectedEvents, _) = peerA.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 77, flags: [], events: [.mouseMove(dx: 12, dy: 5), .key(hidUsage: 0x04, isDown: true)]),
            context: legacyCtrlCtx,
            nowMs: 1500
        )
        try kvmExpectEqual(injectedEvents.count, 2)

        // (b) 即使传入旧 role=.controlled，亦完全允许 Toggle ON、跨出、切源移交与返回边缝
        var peerB = SoftKvmStateMachine()
        let toggleOnFx = peerB.toggleCrossingMode(context: legacySlaveCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 2000)
        try kvmExpectEqual(peerB.state, .pooledLocalFocus)
        try kvmExpect(toggleOnFx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on")))
        let crossOutFx = peerB.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: legacySlaveCtx, nowMs: 2010)
        try kvmExpect(peerB.state.isPooledRemoteFocus)
        try kvmExpect(crossOutFx.contains {
            if case .sendCrossEnter = $0 { return true }
            return false
        })

        var peerC = SoftKvmStateMachine()
        let handoffFx = peerC.triggerSwitchFocusHandoff(targetDisplayKey: "win-1", localCursor: CGPoint(x: 500, y: 500), context: legacySlaveCtx, nowMs: 2020)
        try kvmExpect(peerC.state.isPooledRemoteFocus)
        try kvmExpect(handoffFx.contains {
            if case .sendControlSync(let p) = $0 { return p.action == KvmControlSyncPayload.actionSwitchFocusHandoff }
            return false
        })

        // (c) role_sync 控制报文静默忽略保兼容
        let roleSyncFx = peerB.handleIncomingControlSync(
            KvmControlSyncPayload(sessionId: 0, action: KvmControlSyncPayload.actionRoleSync, targetDisplayKey: "", controllerHostId: "WIN-1", roleUpdatedAtMs: 9999),
            context: legacySlaveCtx,
            nowMs: 2030
        )
        try kvmExpect(roleSyncFx.isEmpty, "legacy role_sync must be silently ignored in v2")
    }

    // 21. Control TCP Socket QoS options (SO_NET_SERVICE_TYPE = NET_SERVICE_TYPE_AV & IP_TOS = IPTOS_LOWDELAY)
    test("PeerSocketHelpers Control 通道 TCP Socket 开启低延迟无线 QoS（NET_SERVICE_TYPE_AV + IPTOS_LOWDELAY）") {
        let ctrl = try PeerSocketHelpers.createTcpListener(port: 0, bindAddress: "127.0.0.1", noDelay: true, bufferSize: nil)
        defer { Darwin.close(ctrl.fd) }

        var tcpNoDelay: Int32 = 0
        var optLen = socklen_t(MemoryLayout<Int32>.size)
        try kvmExpectEqual(Darwin.getsockopt(ctrl.fd, IPPROTO_TCP, TCP_NODELAY, &tcpNoDelay, &optLen), 0)
        try kvmExpect(tcpNoDelay != 0, "control socket must enable TCP_NODELAY")

        var serviceType: Int32 = -1
        optLen = socklen_t(MemoryLayout<Int32>.size)
        if Darwin.getsockopt(ctrl.fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &serviceType, &optLen) == 0 {
            try kvmExpectEqual(serviceType, NET_SERVICE_TYPE_AV, "control socket should set NET_SERVICE_TYPE_AV")
        }

        var tos: Int32 = 0
        optLen = socklen_t(MemoryLayout<Int32>.size)
        if Darwin.getsockopt(ctrl.fd, IPPROTO_IP, IP_TOS, &tos, &optLen) == 0 {
            try kvmExpectEqual(tos & IPTOS_LOWDELAY, IPTOS_LOWDELAY, "control socket should set IPTOS_LOWDELAY")
        }
    }

    // 22. Wi-Fi 5GHz AWDL channel conflict & Control RTT jitter diagnostics
    test("PeerLinkDiagnosticsEvaluator Wi-Fi 5GHz/AWDL 跳频冲突判定与控制 RTT 抖动统计") {
        // 监管区域 AWDL 社交信道映射（CN/US -> 149，DE/GB/JP -> 44）
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: "CN"), 149)
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: "US"), 149)
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: nil), 149)
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: "JP"), 44)
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: "DE"), 44)
        try kvmExpectEqual(PeerLinkDiagnosticsEvaluator.recommendedAwdlSocialChannel(regionCode: "GB"), 44)

        // 传输介质判定（Wi-Fi vs 有线 vs 169.254 链路本地直连）
        try kvmExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(localInterfaceName: "en0", wifiInterfaceName: "en0", remoteIP: "192.168.3.53"),
            .wifi
        )
        try kvmExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(localInterfaceName: "en4", wifiInterfaceName: "en0", remoteIP: "192.168.3.53"),
            .wired
        )
        try kvmExpectEqual(
            PeerLinkDiagnosticsEvaluator.resolveTransportKind(localInterfaceName: nil, wifiInterfaceName: "en0", remoteIP: "169.254.12.34"),
            .wired
        )

        // Wi-Fi 5GHz Ch44 + CN + awdl0=up -> 触发跳频冲突告警（建议改信道 149）
        let ch44Wifi = PeerWifiSnapshot(
            interfaceName: "en0",
            powerOn: true,
            channelNumber: 44,
            channelBand: .band5GHz,
            channelWidthMHz: 160,
            countryCode: nil,
            rssiDbm: -32,
            txRateMbps: 1921,
            awdlUpAndRunning: true
        )
        let emptyRtt = PeerRttTracker()
        let conflict = PeerLinkDiagnosticsEvaluator.evaluate(
            transport: .wifi,
            wifi: ch44Wifi,
            rtt: emptyRtt,
            fallbackRegionCode: "CN"
        )
        try kvmExpectEqual(conflict.kind, .wifiAwdlChannelConflict(currentChannel: 44, recommendedChannel: 149))
        try kvmExpect(conflict.isWarning)

        // 同信道 149 或有线连接：零误报
        let ch149Wifi = PeerWifiSnapshot(
            interfaceName: "en0",
            powerOn: true,
            channelNumber: 149,
            channelBand: .band5GHz,
            channelWidthMHz: 80,
            countryCode: "CN",
            rssiDbm: -32,
            txRateMbps: 1200,
            awdlUpAndRunning: true
        )
        let okSameCh = PeerLinkDiagnosticsEvaluator.evaluate(
            transport: .wifi,
            wifi: ch149Wifi,
            rtt: emptyRtt,
            fallbackRegionCode: "CN"
        )
        try kvmExpectEqual(okSameCh.kind, .none)

        let okWired = PeerLinkDiagnosticsEvaluator.evaluate(
            transport: .wired,
            wifi: ch44Wifi,
            rtt: emptyRtt,
            fallbackRegionCode: "CN"
        )
        try kvmExpectEqual(okWired.kind, .none)

        // 即使同信道，当单调控制 RTT 出现持续毛刺（>=3 次 >=25ms 且峰值 >=40ms）也给出延迟抖动提示
        var jitterRtt = PeerRttTracker(capacity: 8, spikeThresholdMs: 25)
        for sample in [2, 3, 45, 2, 62, 1, 83, 2] {
            jitterRtt.record(rttMs: sample)
        }
        try kvmExpectEqual(jitterRtt.spikeCount, 3)
        try kvmExpectEqual(jitterRtt.maxMs, 83)
        let jitterAdv = PeerLinkDiagnosticsEvaluator.evaluate(
            transport: .wifi,
            wifi: ch149Wifi,
            rtt: jitterRtt,
            fallbackRegionCode: "CN"
        )
        try kvmExpectEqual(jitterAdv.kind, .highControlJitter(maxRttMs: 83, spikeCount: 3, sampleCount: 8))
    }

    // 23. KvmMouseDeltaCoalescer anti-phase-locking (250Hz jitter, 500Hz, 1000Hz) & remainingDelayMs
    test("KvmMouseDeltaCoalescer 抗相位锁相（250Hz 抖动/500Hz/1000Hz 零 4ms/6ms 拍频与零位移丢失）及 remainingDelayMs") {
        // (a) 250Hz USB 鼠标 ±0.12ms 抖动序列：3.88ms, 3.95ms, 4.05ms, 3.92ms 循环
        var coal250 = KvmMouseDeltaCoalescer(windowMs: 4.0)
        try kvmExpectNear(coal250.earlyEmitToleranceMs, 0.25, tolerance: 0.001)
        try kvmExpect(coal250.remainingDelayMs(atMs: 0.0) == nil, "empty coalescer must return nil remainingDelayMs")

        let jitterSteps: [Double] = [3.88, 3.95, 4.05, 3.92]
        var t250 = 100.0
        var totalInX250: Int32 = 0
        var totalInY250: Int32 = 0
        var totalOutX250: Int32 = 0
        var totalOutY250: Int32 = 0
        var emitTimes250: [Double] = []

        for i in 0..<40 {
            let dx: Int32 = Int32((i % 5) + 1)
            let dy: Int32 = Int32(((i % 3) - 1) * 2)
            totalInX250 += dx
            totalInY250 += dy
            let emitted = coal250.push(dx: dx, dy: dy, atMs: t250)
            try kvmExpect(emitted != nil, "250Hz jitter frame #\(i) at \(t250)ms must emit on leading edge without falling into timer")
            if let e = emitted {
                totalOutX250 += e.dx
                totalOutY250 += e.dy
                emitTimes250.append(t250)
            }
            t250 += jitterSteps[i % jitterSteps.count]
        }
        try kvmExpectEqual(totalOutX250, totalInX250, "250Hz total dx must match with zero loss")
        try kvmExpectEqual(totalOutY250, totalInY250, "250Hz total dy must match with zero loss")
        try kvmExpect(!coal250.hasPending)
        for idx in 1..<emitTimes250.count {
            let gap = emitTimes250[idx] - emitTimes250[idx - 1]
            try kvmExpect(gap >= 3.75 && gap <= 4.30, "250Hz emit gap \(gap)ms must stay locked near 4ms (no 5..7.5ms beat)")
        }

        // (b) 500Hz (2ms 步进含抖动与单次 +0.35ms 瞬时晚到) 稳定锁定 ~4ms，不触发 6ms 拍频
        var coal500 = KvmMouseDeltaCoalescer(windowMs: 4.0)
        let timestamps500: [Double] = [
            0.0, 2.02, 3.94, 6.01, 7.92, 10.03, 12.35, // 12.35ms 晚到 +0.35ms，锚点固定步进至 11.92ms，防止下帧 16.0ms 失锁
            14.0, 16.0, 18.0, 20.0, 22.0, 24.0,
        ]
        var inX500: Int32 = 0
        var outX500: Int32 = 0
        var emitTimes500: [Double] = []
        for (i, ts) in timestamps500.enumerated() {
            let dx: Int32 = Int32(i + 1)
            inX500 += dx
            if let e = coal500.push(dx: dx, dy: 0, atMs: ts) {
                outX500 += e.dx
                emitTimes500.append(ts)
            }
        }
        if let tail = coal500.flush(atMs: 28.0) {
            outX500 += tail.dx
        }
        try kvmExpectEqual(outX500, inX500, "500Hz total dx must match with zero loss")
        for idx in 1..<emitTimes500.count {
            let gap = emitTimes500[idx] - emitTimes500[idx - 1]
            try kvmExpect(gap < 5.0, "500Hz emit gap \(gap)ms must not fall into 5..7.5ms beat")
        }

        // (c) 1000Hz (1ms 步进) 精确合并至 250Hz (~4ms) 且位移总和零丢失
        var coal1000 = KvmMouseDeltaCoalescer(windowMs: 4.0)
        var inX1000: Int32 = 0
        var outX1000: Int32 = 0
        var emitTimes1000: [Double] = []
        for ms in 0...40 {
            inX1000 += 2
            if let e = coal1000.push(dx: 2, dy: 0, atMs: Double(ms)) {
                outX1000 += e.dx
                emitTimes1000.append(Double(ms))
            }
        }
        if let tail = coal1000.flushIfDue(atMs: 44.0) {
            outX1000 += tail.dx
        }
        try kvmExpectEqual(outX1000, inX1000, "1000Hz total dx must match with zero loss")
        try kvmExpectEqual(emitTimes1000.count, 11, "0,4,8,...,40ms should produce 11 steady 250Hz batches")
        for idx in 1..<emitTimes1000.count {
            try kvmExpectNear(emitTimes1000[idx] - emitTimes1000[idx - 1], 4.0, tolerance: 0.01)
        }

        // (d) remainingDelayMs 精准计算 & windowMs == 0 即时吐出
        var coalDelay = KvmMouseDeltaCoalescer(windowMs: 4.0)
        _ = coalDelay.push(dx: 5, dy: 0, atMs: 10.0)
        try kvmExpect(coalDelay.remainingDelayMs(atMs: 11.0) == nil, "no pending after emit")
        try kvmExpect(coalDelay.push(dx: 3, dy: 1, atMs: 11.5) == nil)
        try kvmExpectNear(coalDelay.remainingDelayMs(atMs: 11.5) ?? -1, 2.5, tolerance: 0.001)
        try kvmExpectNear(coalDelay.remainingDelayMs(atMs: 13.8) ?? -1, 0.2, tolerance: 0.001)
        try kvmExpectNear(coalDelay.remainingDelayMs(atMs: 14.0) ?? -1, 0.0, tolerance: 0.001)
        try kvmExpectNear(coalDelay.remainingDelayMs(atMs: 15.2) ?? -1, 0.0, tolerance: 0.001)

        var zeroWin = KvmMouseDeltaCoalescer(windowMs: 0.0)
        try kvmExpectEqual(zeroWin.earlyEmitToleranceMs, 0.0)
        try kvmExpectEqual(zeroWin.push(dx: 1, dy: 2, atMs: 1.0)?.dx, 1)
        try kvmExpectEqual(zeroWin.push(dx: 3, dy: 4, atMs: 1.1)?.dx, 3)

        var wheelDelay = KvmWheelDeltaCoalescer(windowMs: 16.0)
        try kvmExpect(wheelDelay.remainingDelayMs(atMs: 10.0) == nil)
        try kvmExpect(wheelDelay.push(wireX: 0, wireY: 12, isContinuous: true, atMs: 10.0) == nil)
        try kvmExpectNear(wheelDelay.remainingDelayMs(atMs: 14.0) ?? -1, 12.0, tolerance: 0.001)
        try kvmExpectNear(wheelDelay.remainingDelayMs(atMs: 26.5) ?? -1, 0.0, tolerance: 0.001)
    }

    // 24. KvmLatencyStats & KvmSessionTelemetryTracker stats, thresholds, ring window & formatting
    test("KvmLatencyStats 与 KvmSessionTelemetryTracker 分段遥测统计（p50/p95/max、>8/>16、beat5-7、单行格式）") {
        // (a) KvmLatencyStats percentiles, thresholds & bounded ring eviction
        var stats = KvmLatencyStats(capacity: 10)
        try kvmExpectEqual(stats.count, 0)
        try kvmExpectEqual(stats.p50, 0.0)
        try kvmExpectEqual(stats.p95, 0.0)
        try kvmExpectEqual(stats.max, 0.0)

        for v in [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.5, 12.0, 20.0] {
            stats.record(v)
        }
        try kvmExpectEqual(stats.count, 10)
        try kvmExpectEqual(stats.sampleCount, 10)
        try kvmExpectNear(stats.p50, 5.0, tolerance: 0.01)
        try kvmExpectNear(stats.p95, 20.0, tolerance: 0.01)
        try kvmExpectNear(stats.max, 20.0, tolerance: 0.01)
        try kvmExpectEqual(stats.countOver(8.0), 3, "8.5, 12.0, 20.0 > 8.0")
        try kvmExpectEqual(stats.countOver(16.0), 1, "20.0 > 16.0")

        // Eviction: recording 5 more small values keeps sampleCount capped at 10 while preserving true count=15 and max=20.0
        for _ in 0..<5 {
            stats.record(4.0)
        }
        try kvmExpectEqual(stats.count, 15)
        try kvmExpectEqual(stats.sampleCount, 10)
        try kvmExpectNear(stats.max, 20.0, tolerance: 0.01)

        // Merge from background pump stats
        var bg = KvmLatencyStats(capacity: 10)
        bg.record(0.2)
        bg.record(28.5)
        stats.merge(bg)
        try kvmExpectEqual(stats.count, 17)
        try kvmExpectNear(stats.max, 28.5, tolerance: 0.01)

        stats.reset()
        try kvmExpectEqual(stats.count, 0)
        try kvmExpectEqual(stats.sampleCount, 0)
        try kvmExpectEqual(stats.max, 0.0)

        // (b) KvmSessionTelemetryTracker full pipeline & window rotation
        var tracker = KvmSessionTelemetryTracker()
        let idleLine = tracker.formatWindowSummary(sessionId: 7, windowSec: 2.0)
        try kvmExpectEqual(idleLine, "Soft KVM 遥测[#7 2.0s] idle")
        try kvmExpect(!tracker.window.hasActivityOrAnomaly)

        // Simulate mouse move events: 4ms, 4ms, 10ms (>8), 20ms (>16), then 500ms idle pause (ignored as hand pause), then 4ms
        var evNs: UInt64 = 1_000_000_000
        let gapsMs: [Double] = [0.0, 4.0, 4.0, 10.0, 20.0, 500.0, 4.0]
        for gap in gapsMs {
            evNs += UInt64((gap * 1_000_000.0).rounded())
            // Tap queue delay = 0.5ms
            tracker.recordMouseMoveEvent(eventTimestampNs: evNs, nowNs: evNs + 500_000)
        }
        try kvmExpectEqual(tracker.window.mouseMoveEvents, 7)
        try kvmExpectEqual(tracker.window.hidGapMs.count, 5, "500ms idle pause must be excluded from active hidGapMs")
        try kvmExpectEqual(tracker.window.hidGapOver8Count, 2, "10ms and 20ms > 8ms")
        try kvmExpectEqual(tracker.window.hidGapOver16Count, 1, "20ms > 16ms")
        try kvmExpectNear(tracker.window.hidGapMs.max, 20.0, tolerance: 0.05)
        try kvmExpectNear(tracker.window.tapQueueDelayMs.p50, 0.5, tolerance: 0.05)
        try kvmExpect(tracker.window.effectiveInputHz > 100.0 && tracker.window.effectiveInputHz < 130.0)

        // Simulate emit batches: 0ms (push), 4.0ms (push), 10.0ms (timer, gap=6.0 -> beat5to7!), 14.0ms (push), 19.5ms (timer, gap=5.5 -> beat5to7!)
        tracker.recordMouseBatchEmit(atMs: 0.0, source: .push)
        tracker.recordMouseBatchEmit(atMs: 4.0, source: .push)
        tracker.recordMouseBatchEmit(atMs: 10.0, source: .timer)
        tracker.recordMouseBatchEmit(atMs: 14.0, source: .push)
        tracker.recordMouseBatchEmit(atMs: 19.5, source: .timer)
        try kvmExpectEqual(tracker.window.pushFlushCount, 3)
        try kvmExpectEqual(tracker.window.timerFlushCount, 2)
        try kvmExpectEqual(tracker.window.beat5to7Count, 2, "6.0ms and 5.5ms fall in [5.0, 7.5]ms")

        tracker.recordSendSample(queueWaitMs: 0.2, sendCallMs: 0.1)
        tracker.recordSendSample(queueWaitMs: 0.6, sendCallMs: 0.4)
        tracker.recordArmedFrame()
        tracker.recordModReconcileFix()
        tracker.recordKeyEvent()
        tracker.recordKeyEvent()
        tracker.recordButtonEvent()
        tracker.recordWheelEvent()

        let line = tracker.formatWindowSummary(sessionId: 12, windowSec: 2.0)
        try kvmExpect(!line.contains("\n"), "window summary must be a single compact line")
        try kvmExpect(line.contains("Soft KVM 遥测[#12 2.0s]"), "missing prefix: \(line)")
        try kvmExpect(line.contains("tapQ=0.5/0.5/0.5/0.5ms"), "tapQ must output P50/P95/P99/Max: \(line)")
        try kvmExpect(line.contains("mainStall(>16/40/80/max)=0/0/0/0.0ms"), "missing mainStall in window summary: \(line)")
        try kvmExpect(line.contains(">8=2 >16=1"), "missing >8/>16 counts: \(line)")
        try kvmExpect(line.contains("push=3,tmr=2,imm=0,beat5-7=2"), "missing emit breakdown: \(line)")
        try kvmExpect(line.contains("armed=1 modFix=1 ev=k:2,b:1,w:1"), "missing counters: \(line)")

        // Rotate window: window resets cleanly while sessionTotal keeps cumulative data
        tracker.rotateWindow()
        try kvmExpect(!tracker.window.hasActivityOrAnomaly)
        try kvmExpectEqual(tracker.sessionTotal.pushFlushCount, 3)
        try kvmExpectEqual(tracker.sessionTotal.timerFlushCount, 2)
        try kvmExpectEqual(tracker.sessionTotal.beat5to7Count, 2)
        try kvmExpectEqual(tracker.sessionTotal.armedFrames, 1)
        try kvmExpectEqual(tracker.sessionTotal.modReconcileFixes, 1)

        let totalLine = tracker.formatSessionSummary(sessionId: 12, totalSec: 6.4)
        try kvmExpect(totalLine.contains("Soft KVM 遥测汇总[#12 6.4s]"), "missing session summary prefix: \(totalLine)")
        try kvmExpect(totalLine.contains("tapQ=0.5/0.5/0.5/0.5ms"), "session tapQ must output P50/P95/P99/Max: \(totalLine)")
        try kvmExpect(totalLine.contains("mainStall(>16/40/80/max)=0/0/0/0.0ms"), "missing mainStall in session summary: \(totalLine)")
        try kvmExpect(totalLine.contains("push=3,tmr=2,imm=0,beat5-7=2"), "session summary must retain totals: \(totalLine)")
    }

    // 24b. KvmLatencyStats.p99 (>=100 samples + ring eviction) and tapQ P50/P95/P99/Max formatting
    test("KvmLatencyStats p99 计算（>=100 样本与环形驱逐）与 tapQ 四值格式化") {
        var stats = KvmLatencyStats(capacity: 100)
        try kvmExpectEqual(stats.p99, 0.0)
        for v in 1...100 {
            stats.record(Double(v))
        }
        try kvmExpectEqual(stats.count, 100)
        try kvmExpectEqual(stats.sampleCount, 100)
        try kvmExpectNear(stats.p50, 50.0, tolerance: 0.01)
        try kvmExpectNear(stats.p95, 95.0, tolerance: 0.01)
        try kvmExpectNear(stats.p99, 99.0, tolerance: 0.01)
        try kvmExpectNear(stats.max, 100.0, tolerance: 0.01)

        // Partial ring eviction: overwrite 1...50 with 2.0 -> 51...100 remain, so p99 is still 99.0
        for _ in 0..<50 {
            stats.record(2.0)
        }
        try kvmExpectEqual(stats.count, 150)
        try kvmExpectEqual(stats.sampleCount, 100)
        try kvmExpectNear(stats.p99, 99.0, tolerance: 0.01)
        try kvmExpectNear(stats.max, 100.0, tolerance: 0.01)

        // Full ring eviction: overwrite remaining 51...100 with 2.0 -> p99 drops to 2.0 while true max stays 100.0
        for _ in 0..<50 {
            stats.record(2.0)
        }
        try kvmExpectEqual(stats.count, 200)
        try kvmExpectEqual(stats.sampleCount, 100)
        try kvmExpectNear(stats.p99, 2.0, tolerance: 0.01)
        try kvmExpectNear(stats.max, 100.0, tolerance: 0.01)

        // Verify tapQ=P50/P95/P99/Max in both window and session summaries
        var tracker = KvmSessionTelemetryTracker(sampleCapacity: 100)
        var evNs: UInt64 = 10_000_000_000
        for i in 1...100 {
            evNs += 1_000_000
            let delayNs = UInt64(i) * 100_000 // 0.1ms ... 10.0ms
            tracker.recordMouseMoveEvent(eventTimestampNs: evNs, nowNs: evNs + delayNs)
        }
        let winLine = tracker.formatWindowSummary(sessionId: 42, windowSec: 2.0)
        try kvmExpect(winLine.contains("tapQ=5.0/9.5/9.9/10.0ms"), "expected 4-value tapQ in window summary: \(winLine)")
        tracker.rotateWindow()
        let totalLine = tracker.formatSessionSummary(sessionId: 42, totalSec: 4.0)
        try kvmExpect(totalLine.contains("tapQ=5.0/9.5/9.9/10.0ms"), "expected 4-value tapQ in session summary: \(totalLine)")
    }

    // 24c. Main-thread 50ms heartbeat stall telemetry
    test("KvmSessionTelemetryTracker 主线程心跳停顿统计（mainStall >16/40/80/max、休眠跳变过滤与窗口滚动）") {
        var tracker = KvmSessionTelemetryTracker()

        // Normal 50ms / 55ms ticks (and faster-than-expected 45ms + invalid inputs) -> 0 stalls, stays idle
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 50.0, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 55.0, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 45.0, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: .nan, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: .infinity, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: -10.0, expectedDtMs: 50.0)
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 80.0, expectedDtMs: 0.0)
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 0)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 0)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 0)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 5.0, tolerance: 0.001)
        try kvmExpect(!tracker.window.hasActivityOrAnomaly)
        try kvmExpectEqual(tracker.formatWindowSummary(sessionId: 5, windowSec: 2.0), "Soft KVM 遥测[#5 2.0s] idle")

        // 70ms (+20ms stall) -> >16 increments
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 70.0, expectedDtMs: 50.0)
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 1)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 0)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 0)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 20.0, tolerance: 0.001)
        try kvmExpect(tracker.window.hasActivityOrAnomaly)

        // 100ms (+50ms stall) -> >16 and >40 increment
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 100.0, expectedDtMs: 50.0)
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 2)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 1)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 0)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 50.0, tolerance: 0.001)

        // 195ms (+145ms stall) -> >16, >40, >80 increment, max = 145.0
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 195.0, expectedDtMs: 50.0)
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 3)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 2)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 1)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 145.0, tolerance: 0.001)

        // 15_000ms sleep/wake jump -> ignored
        tracker.recordMainThreadHeartbeatInterval(actualDtMs: 15_000.0, expectedDtMs: 50.0)
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 3)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 2)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 1)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 145.0, tolerance: 0.001)

        let winLine = tracker.formatWindowSummary(sessionId: 5, windowSec: 2.0)
        try kvmExpect(winLine.contains("mainStall(>16/40/80/max)=3/2/1/145.0ms"), "missing mainStall in window line: \(winLine)")

        // rotateWindow resets window counters while preserving sessionTotal
        tracker.rotateWindow()
        try kvmExpectEqual(tracker.window.mainStallOver16Count, 0)
        try kvmExpectEqual(tracker.window.mainStallOver40Count, 0)
        try kvmExpectEqual(tracker.window.mainStallOver80Count, 0)
        try kvmExpectNear(tracker.window.mainStallMaxMs, 0.0, tolerance: 0.001)
        try kvmExpect(!tracker.window.hasActivityOrAnomaly)

        try kvmExpectEqual(tracker.sessionTotal.mainStallOver16Count, 3)
        try kvmExpectEqual(tracker.sessionTotal.mainStallOver40Count, 2)
        try kvmExpectEqual(tracker.sessionTotal.mainStallOver80Count, 1)
        try kvmExpectNear(tracker.sessionTotal.mainStallMaxMs, 145.0, tolerance: 0.001)

        let sessionLine = tracker.formatSessionSummary(sessionId: 5, totalSec: 6.0)
        try kvmExpect(sessionLine.contains("mainStall(>16/40/80/max)=3/2/1/145.0ms"), "missing mainStall in session line: \(sessionLine)")

        // reset clears both window and sessionTotal
        tracker.reset()
        try kvmExpectEqual(tracker.sessionTotal.mainStallOver16Count, 0)
        try kvmExpectEqual(tracker.sessionTotal.mainStallOver40Count, 0)
        try kvmExpectEqual(tracker.sessionTotal.mainStallOver80Count, 0)
        try kvmExpectNear(tracker.sessionTotal.mainStallMaxMs, 0.0, tolerance: 0.001)
    }

    // 25. KvmCursorDriftGuard relative frame-delta detection, fixed offset zero false positives, grace period, cooldown & reset semantics
    test("KvmCursorDriftGuard 固定偏移零误报、微小抖动过滤、真实鬼影位移捕获与沉降重锚/冷却语义") {
        var guardState = KvmCursorDriftGuard()
        try kvmExpectNear(guardState.driftThresholdPoints, 2.0, tolerance: 0.0001)
        try kvmExpectNear(guardState.reassertCooldownSeconds, 0.20, tolerance: 0.0001)
        try kvmExpectNear(guardState.enterGraceSeconds, 0.08, tolerance: 0.0001)

        // 场景 1（核心回归）：固定偏移零误报
        // 进入跨屏后，event.location 始终停留在 (-500, 300)（远离任意停泊点），连续喂入 20 帧横跨 80ms 宽限期与数秒时间，全程必须 0 误报
        guardState.markCaptured(atUptime: 100.0)
        let fixedAnchor = CGPoint(x: -500.0, y: 300.0)
        for i in 0..<20 {
            let t = 100.0 + Double(i) * 0.25 // 100.00s .. 104.75s
            try kvmExpectEqual(
                guardState.shouldReassert(eventLocation: fixedAnchor, nowUptime: t),
                false,
                "fixed stationary offset at frame \(i) (t=\(t)) must never false-trigger"
            )
        }
        try kvmExpectEqual(guardState.anchorEventLocation, fixedAnchor)

        // 非有限数坐标安全忽略
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: Double.nan, y: 300.0), nowUptime: 105.0),
            false,
            "NaN coordinate must be ignored"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: -500.0, y: Double.infinity), nowUptime: 105.01),
            false,
            "infinite coordinate must be ignored"
        )

        // 场景 2：微小抖动（<= 2.0pt）零误报
        guardState.markCaptured(atUptime: 200.0)
        // 进入宽限期 (< 0.08s) 内即使坐标剧烈跳变也不锁定锚点、不误触发
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 10.0, y: 10.0), nowUptime: 200.0),
            false,
            "should not trigger at t+0.00s"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 900.0, y: 900.0), nowUptime: 200.079),
            false,
            "should not trigger at t+0.079s"
        )
        try kvmExpectEqual(guardState.anchorEventLocation, nil, "anchor must stay nil during grace period")

        // 宽限期过后首帧锁定锚点 (100, 100)
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 100.0, y: 100.0), nowUptime: 200.08),
            false,
            "first post-grace frame locks anchor without triggering"
        )
        try kvmExpectEqual(guardState.anchorEventLocation, CGPoint(x: 100.0, y: 100.0))

        // 锚点附近 ±1.5pt 与边界 2.0pt 内抖动均不触发
        let microJitters: [CGPoint] = [
            CGPoint(x: 101.5, y: 100.0),
            CGPoint(x: 98.5, y: 100.0),
            CGPoint(x: 100.0, y: 101.5),
            CGPoint(x: 100.0, y: 98.5),
            CGPoint(x: 101.0, y: 101.0), // ~1.414pt
            CGPoint(x: 101.5, y: 101.25), // ~1.95pt
            CGPoint(x: 102.0, y: 100.0), // exact 2.0pt
        ]
        for (idx, pt) in microJitters.enumerated() {
            try kvmExpectEqual(
                guardState.shouldReassert(eventLocation: pt, nowUptime: 200.10 + Double(idx) * 0.01),
                false,
                "micro-jitter \(idx) at \(pt) within <= 2.0pt must not trigger"
            )
        }

        // 场景 3：真实鬼影跟手移动（> 2.0pt）立即捕获
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 103.0, y: 100.0), nowUptime: 200.20),
            true,
            "3.0pt real ghost cursor movement must trigger immediately"
        )
        try kvmExpectEqual(guardState.anchorEventLocation, nil, "trigger must clear anchor for post-reassert re-anchoring")

        // 场景 4：触发后 80ms 沉降重锚 + 200ms 冷却
        // 4a. 触发后 80ms 沉降期内（200.20 ..< 200.28）不重复触发，也不锁定锚点
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 500.0, y: 500.0), nowUptime: 200.24),
            false,
            "must stay suppressed during post-trigger 80ms settling grace"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 600.0, y: 600.0), nowUptime: 200.279),
            false,
            "must stay suppressed at 79ms into settling grace"
        )
        try kvmExpectEqual(guardState.anchorEventLocation, nil)

        // 4b. 沉降期过后（>= 200.28）第一帧重新锁定新锚点，即使新坐标 (400, 400) 远离旧锚点 (100, 100) 也不误报
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 400.0, y: 400.0), nowUptime: 200.285),
            false,
            "first frame after 80ms settling must re-anchor to new location without false trigger"
        )
        try kvmExpectEqual(guardState.anchorEventLocation, CGPoint(x: 400.0, y: 400.0))

        // 4c. 在新锚点上移动 > 2.0pt，但仍在 200ms 冷却期内（200.35 - 200.20 = 0.15 < 0.20）不触发
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 410.0, y: 400.0), nowUptime: 200.35),
            false,
            "must respect 200ms cooldown even when moved > 2.0pt from new anchor"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 410.0, y: 400.0), nowUptime: 200.399),
            false,
            "must respect 200ms cooldown at 199ms"
        )

        // 4d. 满足 >= 200ms 冷却后（200.40 - 200.20 = 0.20），在新锚点上偏离 > 2.0pt 再次触发
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 410.0, y: 400.0), nowUptime: 200.401),
            true,
            "must trigger again once >= 200ms cooldown elapsed and > 2.0pt from new anchor"
        )

        // 场景 5：markReasserted、markCaptured、reset 完整行为覆盖
        // 5a. 主动 markReasserted（如应用切换/空间切换/拓扑变更后 warp 光标）进入 80ms 沉降期，清空旧锚点但保留冷却，新位置保持静止零误报
        guardState.markReasserted(atUptime: 200.45)
        try kvmExpectEqual(guardState.anchorEventLocation, nil)
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 900.0, y: 100.0), nowUptime: 200.50),
            false,
            "during markReasserted 80ms grace must not trigger"
        )
        // 超过 80ms（200.45 + 0.08 = 200.53）后，光标停在全新位置 (1280, 720) 保持静止 -> 首帧重锚 + 后续全 false
        for i in 0..<5 {
            try kvmExpectEqual(
                guardState.shouldReassert(eventLocation: CGPoint(x: 1280.0, y: 720.0), nowUptime: 200.54 + Double(i) * 0.05),
                false,
                "stationary cursor at new location after markReasserted must never trigger (step \(i))"
            )
        }
        // 在新锚点上再次发生真实鬼影漂移（且已过 200ms 冷却）-> 立即捕获
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 1285.0, y: 720.0), nowUptime: 200.80),
            true,
            "real drift after markReasserted re-anchor must still be detected"
        )

        // 5b. reset() 清空全部内部状态（grace/anchor/cooldown）
        guardState.reset()
        try kvmExpectEqual(guardState.graceUntilUptime, nil)
        try kvmExpectEqual(guardState.anchorEventLocation, nil)
        try kvmExpectEqual(guardState.lastReassertUptime, nil)
        // reset 后无宽限期：首帧立刻锁定锚点，紧接着下一帧移动 > 2.0pt 立即触发（不受旧冷却阻拦）
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 50.0, y: 50.0), nowUptime: 200.81),
            false,
            "first frame after reset locks anchor"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 60.0, y: 50.0), nowUptime: 200.82),
            true,
            "after reset(), old cooldown must no longer block real drift"
        )

        // 5c. markCaptured() 重置冷却、清空锚点并启用全新 80ms 宽限期
        guardState.markCaptured(atUptime: 300.0)
        try kvmExpectEqual(guardState.lastReassertUptime, nil)
        try kvmExpectEqual(guardState.anchorEventLocation, nil)
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 10.0, y: 10.0), nowUptime: 300.04),
            false,
            "re-entering markCaptured must enforce fresh enterGraceSeconds"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 10.0, y: 10.0), nowUptime: 300.09),
            false,
            "first frame after fresh grace locks new anchor"
        )
        try kvmExpectEqual(
            guardState.shouldReassert(eventLocation: CGPoint(x: 15.0, y: 10.0), nowUptime: 300.10),
            true,
            "real drift after fresh markCaptured anchor must trigger immediately"
        )
    }

    // 26. P0-2: KvmMachTimebase Apple Silicon ticks conversion, overflow safety & 1000Hz telemetry accuracy
    test("KvmMachTimebase Apple Silicon 125/3 换算防溢出与 1000Hz 遥测回报率/tapQ 精确性") {
        // Apple Silicon (24MHz: numer=125, denom=3): 24,000 ticks == 1,000,000 ns (1.0ms)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(24_000, numer: 125, denom: 3), 1_000_000)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(24_000_000, numer: 125, denom: 3), 1_000_000_000)

        // Overflow safety: 2e17 * 125 = 2.5e19 > UInt64.max, but / 3 = 8,333,333,333,333,333,333 < UInt64.max
        let hugeTicks: UInt64 = 200_000_000_000_000_000
        try kvmExpectEqual(
            KvmMachTimebase.ticksToNanoseconds(hugeTicks, numer: 125, denom: 3),
            8_333_333_333_333_333_333,
            "full-width multiply/divide must not overflow 64-bit intermediate product"
        )
        // Saturation when true quotient exceeds UInt64.max
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(UInt64.max, numer: 125, denom: 3), UInt64.max)

        // Boundary cases: rawTimestamp == 0, denom == 0, numer == 0, Intel (1/1)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(0, numer: 125, denom: 3), 0)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(12_345, numer: 125, denom: 0), 0)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(12_345, numer: 0, denom: 3), 0)
        try kvmExpectEqual(KvmMachTimebase.ticksToNanoseconds(987_654_321, numer: 1, denom: 1), 987_654_321)

        try kvmExpectEqual(
            KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(rawTimestamp: 0, nowNs: 50_000_000_000, numer: 125, denom: 3),
            0
        )
        try kvmExpectEqual(
            KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(rawTimestamp: 99_999, nowNs: 50_000_000_000, numer: 125, denom: 0),
            99_999
        )
        try kvmExpectEqual(
            KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(rawTimestamp: 49_999_500_000, nowNs: 50_000_000_000, numer: 1, denom: 1),
            49_999_500_000
        )

        // Forward compatibility: if a future OS or synthetic CGEvent already delivers nanoseconds, keep rawTimestamp
        let alreadyNs: UInt64 = 500_000_000_000
        let nowNsFuture: UInt64 = alreadyNs + 400_000 // +0.4ms
        try kvmExpectEqual(
            KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(rawTimestamp: alreadyNs, nowNs: nowNsFuture, numer: 125, denom: 3),
            alreadyNs,
            "already-nanosecond timestamp closer to nowNs must not be multiplied by 125/3"
        )

        // Simulate 1000Hz Apple Silicon mouse (24,000 ticks/frame, ~0.4ms tap queue delay)
        var tracker = KvmSessionTelemetryTracker()
        let baseTicks: UInt64 = 24_000_000_000 // 1000s uptime in 24MHz ticks -> 1_000_000_000_000 ns
        for i in 0..<100 {
            let rawTicks = baseTicks + UInt64(i) * 24_000
            let trueEventNs = KvmMachTimebase.ticksToNanoseconds(rawTicks, numer: 125, denom: 3)
            let nowNs = trueEventNs + 400_000 // 0.4ms queue delay
            let normalizedNs = KvmMachTimebase.normalizeCGEventTimestampToNanoseconds(
                rawTimestamp: rawTicks,
                nowNs: nowNs,
                numer: 125,
                denom: 3
            )
            try kvmExpectEqual(normalizedNs, trueEventNs)
            tracker.recordMouseMoveEvent(eventTimestampNs: normalizedNs, nowNs: nowNs)
        }
        try kvmExpectEqual(tracker.window.mouseMoveEvents, 100)
        try kvmExpectEqual(tracker.window.hidGapMs.count, 99)
        try kvmExpectNear(tracker.window.hidGapMs.p50, 1.0, tolerance: 0.05, "1000Hz p50 must be ~1.0ms")
        try kvmExpectNear(tracker.window.effectiveInputHz, 1000.0, tolerance: 10.0, "1000Hz input must report ~1000Hz, not 41667Hz")
        try kvmExpectEqual(tracker.window.tapQueueDelayMs.count, 100, "tapQueueDelayMs must be populated (not n/a)")
        try kvmExpectNear(tracker.window.tapQueueDelayMs.p50, 0.4, tolerance: 0.05)
        let summary = tracker.formatWindowSummary(sessionId: 9, windowSec: 2.0)
        try kvmExpect(!summary.contains("tapQ=n/a"), "tapQ must not be n/a after Apple Silicon timebase fix: \(summary)")

        // Rounding skew check: eventTimestampNs slightly > nowNs (<= 1ms) clamps to 0.0ms instead of dropping; > 1ms is dropped
        var skewTracker = KvmSessionTelemetryTracker()
        skewTracker.recordMouseMoveEvent(eventTimestampNs: 10_000_500_000, nowNs: 10_000_000_000) // +0.5ms ahead -> clamp 0.0
        try kvmExpectEqual(skewTracker.window.tapQueueDelayMs.count, 1)
        try kvmExpectNear(skewTracker.window.tapQueueDelayMs.p50, 0.0, tolerance: 0.001)
        skewTracker.recordMouseMoveEvent(eventTimestampNs: 10_005_000_000, nowNs: 10_000_000_000) // +5.0ms ahead -> dropped
        try kvmExpectEqual(skewTracker.window.tapQueueDelayMs.count, 1, "future timestamp > 1ms ahead must be discarded")
    }

    // 27. P0-2: Independent active stall telemetry (250ms..1500ms captured, >1500ms excluded, hidGapMs/emitGapMs unpolluted)
    test("KvmSessionTelemetryTracker 长停顿统计（50/100/420ms 准确计入，2500ms 停手排除，连续直方图零污染）") {
        try kvmExpectNear(KvmSessionTelemetryTracker.maxActiveStallGapMs, 1_500.0, tolerance: 0.001)

        var tracker = KvmSessionTelemetryTracker()
        // HID gaps: 4ms, 50ms (>40), 100ms (>40, >80), 420ms (>40, >80, >150, excluded from hidGapMs), 2500ms (idle >1500ms), 4ms
        var evNs: UInt64 = 10_000_000_000
        let hidGapsMs: [Double] = [0.0, 4.0, 50.0, 100.0, 420.0, 2_500.0, 4.0]
        for gap in hidGapsMs {
            evNs += UInt64((gap * 1_000_000.0).rounded())
            tracker.recordMouseMoveEvent(eventTimestampNs: evNs, nowNs: evNs + 200_000)
        }

        // Continuous hidGapMs must exclude both 420ms (>250ms) and 2500ms (>250ms): 4, 50, 100, 4 -> 4 samples, max=100ms
        try kvmExpectEqual(tracker.window.hidGapMs.count, 4, "420ms and 2500ms must not pollute hidGapMs")
        try kvmExpectNear(tracker.window.hidGapMs.max, 100.0, tolerance: 0.05)

        // Active stall bucket captures 50, 100, 420ms and ignores 2500ms
        try kvmExpectEqual(tracker.window.hidStallOver40Count, 3, "50, 100, 420 > 40ms")
        try kvmExpectEqual(tracker.window.hidStallOver80Count, 2, "100, 420 > 80ms")
        try kvmExpectEqual(tracker.window.hidStallOver150Count, 1, "420 > 150ms")
        try kvmExpectNear(tracker.window.hidMaxActiveGapMs, 420.0, tolerance: 0.05, "2500ms idle must not raise hidMaxActiveGapMs")

        // Emit gaps: 4ms, 50ms, 100ms, 420ms, 2500ms, 4ms
        var emitMs: Double = 1_000.0
        let emitGapsMs: [Double] = [0.0, 4.0, 50.0, 100.0, 420.0, 2_500.0, 4.0]
        for gap in emitGapsMs {
            emitMs += gap
            tracker.recordMouseBatchEmit(atMs: emitMs, source: .push)
        }

        try kvmExpectEqual(tracker.window.emitGapMs.count, 4, "420ms and 2500ms must not pollute emitGapMs")
        try kvmExpectNear(tracker.window.emitGapMs.max, 100.0, tolerance: 0.05)
        try kvmExpectEqual(tracker.window.emitStallOver40Count, 3, "50, 100, 420 > 40ms")
        try kvmExpectEqual(tracker.window.emitStallOver80Count, 2, "100, 420 > 80ms")
        try kvmExpectEqual(tracker.window.emitStallOver150Count, 1, "420 > 150ms")
        try kvmExpectNear(tracker.window.emitMaxActiveGapMs, 420.0, tolerance: 0.05, "2500ms idle must not raise emitMaxActiveGapMs")

        let winLine = tracker.formatWindowSummary(sessionId: 33, windowSec: 2.0)
        try kvmExpect(winLine.contains("hidStall(>40/80/150/max)=3/2/1/420.0ms"), "missing hidStall in: \(winLine)")
        try kvmExpect(winLine.contains("emitStall(>40/80/150/max)=3/2/1/420.0ms"), "missing emitStall in: \(winLine)")

        // Rotate window resets window stall counters while preserving sessionTotal
        tracker.rotateWindow()
        try kvmExpectEqual(tracker.window.hidStallOver40Count, 0)
        try kvmExpectEqual(tracker.window.hidMaxActiveGapMs, 0.0)
        try kvmExpectEqual(tracker.window.emitStallOver150Count, 0)
        try kvmExpectEqual(tracker.window.emitMaxActiveGapMs, 0.0)

        try kvmExpectEqual(tracker.sessionTotal.hidStallOver40Count, 3)
        try kvmExpectEqual(tracker.sessionTotal.hidStallOver80Count, 2)
        try kvmExpectEqual(tracker.sessionTotal.hidStallOver150Count, 1)
        try kvmExpectNear(tracker.sessionTotal.hidMaxActiveGapMs, 420.0, tolerance: 0.05)
        try kvmExpectEqual(tracker.sessionTotal.emitStallOver40Count, 3)
        try kvmExpectEqual(tracker.sessionTotal.emitStallOver80Count, 2)
        try kvmExpectEqual(tracker.sessionTotal.emitStallOver150Count, 1)
        try kvmExpectNear(tracker.sessionTotal.emitMaxActiveGapMs, 420.0, tolerance: 0.05)

        let sessionLine = tracker.formatSessionSummary(sessionId: 33, totalSec: 5.0)
        try kvmExpect(sessionLine.contains("hidStall(>40/80/150/max)=3/2/1/420.0ms"), "missing session hidStall in: \(sessionLine)")
        try kvmExpect(sessionLine.contains("emitStall(>40/80/150/max)=3/2/1/420.0ms"), "missing session emitStall in: \(sessionLine)")
    }

    // 28. V1: Fast single crossing lands at inset=6.0pt + 15ms -3pt kickback yields 0 single-frame bounce + cross-to-other-seam unrestricted
    test("方案 #3 V1: 高速单次跨屏落地 inset=6.0pt、15ms 内 -3pt 回跳 0 单帧反弹且跨向其它边缝零限制") {
        try kvmExpectNear(SoftKvmWireConstants.edgeEntryInsetPt, 6.0, tolerance: 0.001)
        try kvmExpectEqual(SoftKvmWireConstants.reCrossMinDwellMs, 28)
        try kvmExpectNear(SoftKvmWireConstants.rearmClearancePt, 14.0, tolerance: 0.001)
        try kvmExpectNear(SoftKvmWireConstants.shallowPullbackPushPt, 10.0, tolerance: 0.001)

        let macLeft = makeDisplay(key: "mac-left", name: "Mac Left", boundsX: -2560, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macRight = makeDisplay(key: "mac-right", name: "Mac Right", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winMid = makeDisplay(key: "win-mid", name: "Win Mid", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macLeft, macRight])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winMid])
        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 10_000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-left", name: "Mac Left", isBuiltin: false, isPrimary: false, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: -597, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Win", displayKey: "win-mid", name: "Win Mid", isBuiltin: false, isPrimary: true, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-right", name: "Mac Right", isBuiltin: false, isPrimary: true, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 597, yMm: 0),
            ]
        )
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC-1", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN-1", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, unifiedLayout: unified)

        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: -10, y: 720), nowMs: 1000)
        let crossFx = macSM.handleLocalCursorMove(to: CGPoint(x: 20, y: 720), delta: CGVector(dx: 30, dy: 0), context: macCtx, nowMs: 1005)
        var enterPayload: KvmCrossEnterPayload?
        var initBatch: KvmInputBatch?
        for e in crossFx {
            if case .sendCrossEnter(let p) = e { enterPayload = p }
            if case .sendInputBatch(let b) = e { initBatch = b }
        }
        guard let enter = enterPayload, let batch = initBatch else {
            throw SoftKvmTestError(description: "expected enter and initial keepalive batch")
        }
        try kvmExpectNear(enter.entryX, 6.0, tolerance: 0.1, "must land at inset=6.0pt")
        try kvmExpect(batch.flags.contains(.crossingArmedOnRemote), "initial keepalive must arm remote return immediately")

        let winEnterFx = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: 1010)
        try kvmExpect(winEnterFx.contains(.warpLocalCursor(to: CGPoint(x: 6.0, y: 720.0))))
        _ = winSM.handleIncomingInputBatch(batch, context: winCtx, nowMs: 1011)

        // 15ms 后发生 -3pt 轻微回跳（到 x=3.0）及再推 -3pt（到 x=0.0）：仍在 28ms 冷却窗内，0 单帧反弹！
        let kick1 = winSM.handleControlledCursorAt(CGPoint(x: 3.0, y: 720.0), delta: CGVector(dx: -3, dy: 0), context: winCtx, nowMs: 1025)
        try kvmExpect(kick1.isEmpty, "15ms -3pt kickback must be blocked by 28ms dwell guard")
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.activeSessionId, enter.sessionId)

        let kick2 = winSM.handleControlledCursorAt(CGPoint(x: 0.0, y: 720.0), delta: CGVector(dx: -3, dy: 0), context: winCtx, nowMs: 1030)
        try kvmExpect(kick2.isEmpty, "20ms kickback to x=0 must still be blocked by 28ms dwell guard")
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.activeSessionId, enter.sessionId)

        // 但若跨向另一侧（win-mid 右边界 -> mac-right），即使 < 28ms 也零限制立刻放行！
        let otherSideFx = winSM.handleControlledCursorAt(CGPoint(x: 2559.5, y: 720.0), delta: CGVector(dx: 10, dy: 0), context: winCtx, nowMs: 1026)
        try kvmExpectEqual(winSM.state, .locked, "crossing to a DIFFERENT edge must have zero dwell restriction")
        try kvmExpect(otherSideFx.contains {
            if case .sendCrossLeave(let l) = $0 { return l.returnDisplayKey == "mac-right" }
            return false
        })
    }

    // 29. V2: Continuous 5 round-trips (10 crossings) within 1 second while holding trigger uninterrupted
    test("方案 #3 V2: 全程按住触发键 1s 内连续 5 次往返（10 次穿越，越过 14pt 且 >=28ms）全通") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout)

        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        var t: Int64 = 1000

        // 开启跨屏模式后 1s 内连续 5 次往返（10 次穿越）！
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: t)
        try kvmExpectEqual(macSM.state, .armedLocal)

        for round in 1...5 {
            // --- Outbound: Mac -> Win ---
            t += 10
            let crossFx = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 12, dy: 0), context: macCtx, nowMs: t)
            guard case .crossedToPeer(let sid) = macSM.state else {
                throw SoftKvmTestError(description: "round \(round): Mac failed to cross to Win")
            }
            try kvmExpectEqual(sid, UInt32(round + 1))
            var enterPayload: KvmCrossEnterPayload?
            var initKeepalive: KvmInputBatch?
            for e in crossFx {
                if case .sendCrossEnter(let p) = e { enterPayload = p }
                if case .sendInputBatch(let b) = e { initKeepalive = b }
            }
            guard let enter = enterPayload, let ka = initKeepalive else {
                throw SoftKvmTestError(description: "round \(round): missing enter or keepalive")
            }
            try kvmExpectNear(enter.entryX, 6.0, tolerance: 0.1)
            try kvmExpect(ka.flags.contains(.crossingArmedOnRemote))

            t += 5
            _ = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: t)
            _ = winSM.handleIncomingInputBatch(ka, context: winCtx, nowMs: t)
            try kvmExpectEqual(winSM.state, .pooledLocalFocus)
            try kvmExpectEqual(winSM.activeSessionId, sid)

            // Move >14pt into Win screen, then wait >=28ms and slide back to left edge
            t += 15
            _ = winSM.handleControlledCursorAt(CGPoint(x: 24.0, y: 720.0), delta: CGVector(dx: 18, dy: 0), context: winCtx, nowMs: t)
            t += 20 // 35ms since land >= 28ms
            let returnFx = winSM.handleControlledCursorAt(CGPoint(x: 0.5, y: 720.0), delta: CGVector(dx: -8, dy: 0), context: winCtx, nowMs: t)
            try kvmExpectEqual(winSM.state, .locked, "round \(round): Win must return to locked")
            var leavePayload: KvmCrossLeavePayload?
            for e in returnFx {
                if case .sendCrossLeave(let l) = e { leavePayload = l }
            }
            guard let leave = leavePayload else {
                throw SoftKvmTestError(description: "round \(round): missing KvmCrossLeave")
            }
            try kvmExpectNear(leave.returnX, 2554.0, tolerance: 0.1)

            // --- Inbound: Win -> Mac (auto-arms directly to .armedLocal) ---
            t += 5
            let backFx = macSM.handleIncomingCrossLeave(leave, context: macCtx, nowMs: t)
            try kvmExpectEqual(macSM.state, .armedLocal, "round \(round): Mac must return directly into .armedLocal")
            try kvmExpectEqual(backFx.count, 2)
            try kvmExpectEqual(backFx[0], .releaseLocalInput(warpTo: CGPoint(x: 2554.0, y: 720.0)))
            if case .updateOverlay(.armedLocal) = backFx[1] {
                // ok
            } else {
                throw SoftKvmTestError(description: "round \(round): expected armedLocal overlay second")
            }

            // Move >14pt inward on Mac (x=2554 -> 2536, dPerp=24 >= 14), then wait >=28ms before next round
            t += 15
            let inwardFx = macSM.handleLocalCursorMove(to: CGPoint(x: 2536.0, y: 720.0), delta: CGVector(dx: -18, dy: 0), context: macCtx, nowMs: t)
            try kvmExpect(inwardFx.isEmpty)
            t += 20 // 35ms since return land >= 28ms
        }
        try kvmExpect(t - 1000 < 1000, "5 full round-trips (10 crossings) completed within 1s (elapsed=\(t - 1000)ms)")
    }

    // 30. V3: Shallow cross stopping at x=8pt (<14pt), then after 40ms pushing -12pt outward smoothly returns via Path B (10pt)
    test("方案 #3 V3: 浅跨停在 x=8pt (<14pt)，40ms 后外推 -12pt 通过路径 B（10pt）顺滑穿回 .armedLocal") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout)

        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)
        let crossFx = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: macCtx, nowMs: 1000)
        var enterPayload: KvmCrossEnterPayload?
        var initKa: KvmInputBatch?
        for e in crossFx {
            if case .sendCrossEnter(let p) = e { enterPayload = p }
            if case .sendInputBatch(let b) = e { initKa = b }
        }
        guard let enter = enterPayload, let ka = initKa else {
            throw SoftKvmTestError(description: "expected enter & keepalive")
        }
        _ = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: 1000)
        _ = winSM.handleIncomingInputBatch(ka, context: winCtx, nowMs: 1000)

        // 浅跨停在 x = 8pt (< 14pt)
        _ = winSM.handleControlledCursorAt(CGPoint(x: 8.0, y: 720.0), delta: CGVector(dx: 2, dy: 0), context: winCtx, nowMs: 1010)
        try kvmExpectEqual(winSM.entryBounceGuard?.spatialCleared, false)

        // 40ms 后（>= 28ms），先轻推 -5pt（不够 10pt）-> 拦截；再回退 +1pt -> 清零累积；再连续外推 -4pt/-4pt/-4pt（共 -12pt >= 10pt）-> 顺滑穿回！
        let tooWeak = winSM.handleControlledCursorAt(CGPoint(x: 3.0, y: 720.0), delta: CGVector(dx: -5, dy: 0), context: winCtx, nowMs: 1040)
        try kvmExpect(tooWeak.isEmpty, "-5pt shallow push must remain blocked (< 10pt)")
        try kvmExpectNear(winSM.entryBounceGuard?.outwardAccumPt ?? -1, 5.0, tolerance: 0.01)

        // 向内回退 +1pt 立即清零累积
        _ = winSM.handleControlledCursorAt(CGPoint(x: 4.0, y: 720.0), delta: CGVector(dx: 1, dy: 0), context: winCtx, nowMs: 1044)
        try kvmExpectNear(winSM.entryBounceGuard?.outwardAccumPt ?? -1, 0.0, tolerance: 0.01)

        // 连续外推总计 -12pt（-4, -4, -4）
        try kvmExpect(winSM.handleControlledCursorAt(CGPoint(x: 0.5, y: 720.0), delta: CGVector(dx: -4, dy: 0), context: winCtx, nowMs: 1048).isEmpty)
        try kvmExpect(winSM.handleControlledCursorAt(CGPoint(x: 0.0, y: 720.0), delta: CGVector(dx: -4, dy: 0), context: winCtx, nowMs: 1052).isEmpty)
        let returnFx = winSM.handleControlledCursorAt(CGPoint(x: 0.0, y: 720.0), delta: CGVector(dx: -4, dy: 0), context: winCtx, nowMs: 1056)
        try kvmExpectEqual(winSM.state, .locked, "-12pt cumulative shallow push must smoothly return via Path B")

        var leavePayload: KvmCrossLeavePayload?
        for e in returnFx {
            if case .sendCrossLeave(let l) = e { leavePayload = l }
        }
        guard let leave = leavePayload else {
            throw SoftKvmTestError(description: "expected KvmCrossLeave on Path B return")
        }
        _ = macSM.handleIncomingCrossLeave(leave, context: macCtx, nowMs: 1060)
        try kvmExpectEqual(macSM.state, .armedLocal, "Mac must smoothly re-enter .armedLocal on Path B return")
    }

    // 31. V4: 10,000 frames of +-3pt edge jitter produces 0 false crossings
    test("方案 #3 V4: 边缘静置 10,000 帧 ±3pt 往复抖动 0 误跨（受控端与主控端双侧验证）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout)

        // (a) 受控端落地 x=6pt，然后紧贴边缘 (x=3pt <-> x=0pt, ±3pt 抖动) 10,000 帧 0 误跨
        var winSM = SoftKvmStateMachine()
        _ = winSM.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 1, fromHostId: "MAC", targetDisplayKey: "win-1", entryX: 6.0, entryY: 720.0, swapCmdCtrl: true, tsMs: 1000),
            context: winCtx,
            nowMs: 1000
        )
        _ = winSM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 1, flags: [.crossingArmedOnRemote], events: []),
            context: winCtx,
            nowMs: 1001
        )
        var t: Int64 = 1050
        for i in 0..<10_000 {
            let goingOut = (i % 2 == 0)
            let x: Double = goingOut ? 3.0 : 6.0
            let dx: Double = goingOut ? -3.0 : 3.0
            let fx = winSM.handleControlledCursorAt(CGPoint(x: x, y: 720.0), delta: CGVector(dx: dx, dy: 0), context: winCtx, nowMs: t)
            try kvmExpect(fx.isEmpty, "controlled jitter frame \(i) must never false-cross")
            t += 4
        }
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.activeSessionId, 1)

        // (b) 主控端返回 .armedLocal 落地 x=2554pt，±3pt 贴边往复抖动 10,000 帧 0 误跨
        var macSM = SoftKvmStateMachine()
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)
        _ = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: macCtx, nowMs: 1004)
        let sid = macSM.state.activeSessionId!
        _ = macSM.handleIncomingCrossLeave(
            KvmCrossLeavePayload(sessionId: sid, returnDisplayKey: "mac-1", returnX: 2554.0, returnY: 720.0, reason: "edge_return"),
            context: macCtx,
            nowMs: 1050
        )
        try kvmExpectEqual(macSM.state, .armedLocal)
        t = 1100
        for i in 0..<10_000 {
            let goingOut = (i % 2 == 0)
            let x: Double = goingOut ? 2557.0 : 2554.0
            let dx: Double = goingOut ? 3.0 : -3.0
            let fx = macSM.handleLocalCursorMove(to: CGPoint(x: x, y: 720.0), delta: CGVector(dx: dx, dy: 0), context: macCtx, nowMs: t)
            try kvmExpect(fx.isEmpty, "armedLocal jitter frame \(i) must never false-cross")
            t += 4
        }
        try kvmExpectEqual(macSM.state, .armedLocal)
    }

    // 32. V5: Legacy peer sending 2.0pt entry/return is automatically clamped to 6.0pt on inbound
    test("方案 #3 V5: 旧版对端发来 2.0pt 落点入站（CrossEnter & CrossLeave）自动钳位至 6.0pt") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout)

        // (a) Legacy CrossEnter with entryX=2.0 -> clamped to 6.0
        var winSM = SoftKvmStateMachine()
        let legacyEnter = KvmCrossEnterPayload(sessionId: 10, fromHostId: "MAC", targetDisplayKey: "win-1", entryX: 2.0, entryY: 720.0, swapCmdCtrl: true, tsMs: 1000)
        let winFx = winSM.handleIncomingCrossEnter(legacyEnter, context: winCtx, nowMs: 1000)
        try kvmExpect(winFx.contains(.warpLocalCursor(to: CGPoint(x: 6.0, y: 720.0))), "legacy 2.0pt CrossEnter must clamp to 6.0pt")
        try kvmExpectEqual(winSM.entryBounceGuard?.enteredEdge, .left)
        try kvmExpectEqual(winSM.entryBounceGuard?.spatialCleared, false)

        // (b) Deep interior CrossEnter (e.g., switchFocusHandoff center x=1280) remains untouched
        let centerEnter = KvmCrossEnterPayload(sessionId: 11, fromHostId: "MAC", targetDisplayKey: "win-1", entryX: 1280.0, entryY: 720.0, swapCmdCtrl: true, tsMs: 1100)
        let centerFx = winSM.handleIncomingCrossEnter(centerEnter, context: winCtx, nowMs: 1100)
        try kvmExpect(centerFx.contains(.warpLocalCursor(to: CGPoint(x: 1280.0, y: 720.0))), "interior CrossEnter must not be clamped to edge")

        // (c) Legacy CrossLeave with returnX=2558.0 (2pt from right edge 2560) -> clamped to 2554.0 (6pt inside)
        var macSM = SoftKvmStateMachine()
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)
        _ = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: macCtx, nowMs: 1010)
        let sid = macSM.state.activeSessionId!
        let legacyLeave = KvmCrossLeavePayload(sessionId: sid, returnDisplayKey: "mac-1", returnX: 2558.0, returnY: 720.0, reason: "edge_return")
        let backFx = macSM.handleIncomingCrossLeave(legacyLeave, context: macCtx, nowMs: 1060)
        try kvmExpectEqual(macSM.state, .armedLocal)
        try kvmExpectEqual(backFx.first, .releaseLocalInput(warpTo: CGPoint(x: 2554.0, y: 720.0)), "legacy 2.0pt CrossLeave must clamp to 6.0pt inside right edge")
    }

    // 33. V6: Stale sessionId emergency_reclaim dropped; matching sessionId & 3x Esc reclaim cleanly reset Toggle state
    test("方案 #3 V6: 过期 sessionId emergency_reclaim 丢弃；匹配异常收回与 3×Esc 彻底复位 Toggle 状态") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: ctx, nowMs: 1010)
        let sid1 = sm.state.activeSessionId! // 1
        // Return & enter session #2
        _ = sm.handleIncomingCrossLeave(KvmCrossLeavePayload(sessionId: sid1, returnDisplayKey: "mac-1", returnX: 2554, returnY: 720, reason: "edge_return"), context: ctx, nowMs: 1050)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2530, y: 720), delta: CGVector(dx: -24, dy: 0), context: ctx, nowMs: 1065)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 30, dy: 0), context: ctx, nowMs: 1090)
        let sid2 = sm.state.activeSessionId!
        try kvmExpectEqual(sid2, sid1 + 1)

        // (a) 过期 sessionId=1 的延迟 emergency_reclaim 必须被静默丢弃，绝不误杀新会话 #2！
        let staleFx = sm.handleIncomingControlSync(
            KvmControlSyncPayload(sessionId: sid1, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: ""),
            context: ctx,
            nowMs: 1100
        )
        try kvmExpect(staleFx.isEmpty, "stale sessionId emergency_reclaim must be dropped")
        try kvmExpectEqual(sm.state, .crossedToPeer(sessionId: sid2))
        try kvmExpectEqual(sm.isCrossingToggleActive, true)

        // (b) 匹配 sessionId=2 的 emergency_reclaim 触发异常收回并关闭 Toggle 开关
        let matchFx = sm.handleIncomingControlSync(
            KvmControlSyncPayload(sessionId: sid2, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: ""),
            context: ctx,
            nowMs: 1120
        )
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpectEqual(sm.isCrossingArmedOnRemote, false)
        try kvmExpect(matchFx.contains(.releaseLocalInput(warpTo: nil)))
        try kvmExpect(matchFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN",
            initiatorOs: "windows",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))

        // 异常收回后，用户可显式再次按 Toggle 重新进入 .armedLocal
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1170)
        try kvmExpectEqual(sm.state, .armedLocal)
        try kvmExpectEqual(sm.isCrossingToggleActive, true)

        // (c) 本地 3×Esc 异常收回同样彻底关闭 Toggle 并退回 .locked
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: ctx, nowMs: 1180)
        try kvmExpect(sm.state.isCrossedToPeer)
        _ = sm.handleLocalEscapePress(isRepeat: false, nowMs: 1200)
        _ = sm.handleLocalEscapePress(isRepeat: false, nowMs: 1250)
        _ = sm.handleLocalEscapePress(isRepeat: false, nowMs: 1300)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpectEqual(sm.isCrossingArmedOnRemote, false)
    }

    // 34. V7: isCalibrationFreeCrossActive=true allows free round-trip crossing without holding any shortcut
    test("方案 #3 V7 / 方案 #1 钩子: isCalibrationFreeCrossActive=true 无需按键自由往返") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, isCalibrationFreeCrossActive: false)
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout)

        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()

        // 无需按下任何触发快捷键，仅开启免快捷键校准跨屏模式即进入 .armedLocal
        let armFx = macSM.setCalibrationFreeCrossActive(true, context: macCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1000)
        try kvmExpectEqual(macSM.isCrossingToggleActive, false)
        try kvmExpectEqual(macSM.isLocalCrossingChannelOpen, true)
        try kvmExpectEqual(macSM.state, .armedLocal)
        try kvmExpect(armFx.contains {
            if case .updateOverlay(.armedLocal) = $0 { return true }
            return false
        })

        // 校准期贴边需顶边外推 >= 36pt 穿过阻尼墙后自由跨入 Win，且首帧 keepalive 自动带 crossingArmedOnRemote=true
        let crossFx = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 40, dy: 0), context: macCtx, nowMs: 1010)
        guard case .crossedToPeer(let sid) = macSM.state else {
            throw SoftKvmTestError(description: "calibration-free mode must cross without trigger key")
        }
        try kvmExpectEqual(macSM.isEffectiveCrossingArmedOnRemote, true)
        var enterPayload: KvmCrossEnterPayload?
        var initKa: KvmInputBatch?
        for e in crossFx {
            if case .sendCrossEnter(let p) = e { enterPayload = p }
            if case .sendInputBatch(let b) = e { initKa = b }
        }
        guard let enter = enterPayload, let ka = initKa else {
            throw SoftKvmTestError(description: "expected enter & keepalive")
        }
        try kvmExpect(ka.flags.contains(.crossingArmedOnRemote))

        // Win 端无需按键自由返回，Mac 端自动重新进入 .armedLocal
        _ = winSM.handleIncomingCrossEnter(enter, context: winCtx, nowMs: 1015)
        _ = winSM.handleIncomingInputBatch(ka, context: winCtx, nowMs: 1015)
        _ = winSM.handleControlledCursorAt(CGPoint(x: 30, y: 720), delta: CGVector(dx: 24, dy: 0), context: winCtx, nowMs: 1030)
        let returnFx = winSM.handleControlledCursorAt(CGPoint(x: 0.5, y: 720), delta: CGVector(dx: -8, dy: 0), context: winCtx, nowMs: 1055)
        var leavePayload: KvmCrossLeavePayload?
        for e in returnFx {
            if case .sendCrossLeave(let l) = e { leavePayload = l }
        }
        guard let leave = leavePayload else {
            throw SoftKvmTestError(description: "expected KvmCrossLeave")
        }
        _ = macSM.handleIncomingCrossLeave(leave, context: macCtx, nowMs: 1060)
        try kvmExpectEqual(macSM.state, .armedLocal, "calibration-free return must stay .armedLocal without trigger key")

        // 关闭免快捷键模式立即退回 .locked 并隐藏浮层
        let offFx = macSM.setCalibrationFreeCrossActive(false, context: macCtx, cursor: CGPoint(x: 2554, y: 720), nowMs: 1100)
        try kvmExpectEqual(macSM.isLocalCrossingChannelOpen, false)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpect(offFx.contains(.updateOverlay(.hidden)))
        _ = sid
    }

    // 35. V8 + Drag Seam Hysteresis: Outer edge (<=0.5pt + 150ms >=14pt), Inner sandwich seam (>=6.0pt), & reset on drag end
    test("方案 #3 V8 / 方案 #4 钩子: 拖拽态外物理边缝（<=0.5pt 且 150ms 内外推 >=14pt）与夹心内接缝（>=6.0pt）防误跨阻尼") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)

        // (a) 拖拽态贴边 ±2pt 微动（x=2558.0, 距边 2pt > 0.5pt）：即使推挤 20pt 也绝不误跨！
        let nearEdge1 = sm.handleLocalCursorMove(to: CGPoint(x: 2558.0, y: 720), delta: CGVector(dx: 20, dy: 0), context: ctx, nowMs: 1010, isLocalDragging: true)
        try kvmExpect(nearEdge1.isEmpty, "dragging at 2pt from edge (>0.5pt) must NOT cross")
        try kvmExpectEqual(sm.state, .armedLocal)

        // (b) 紧贴边界 (x=2559.5, <=0.5pt) 但 150ms 内累积外推 < 14pt（4 + 4 + 4 = 12pt）：不误跨
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 4, dy: 0), context: ctx, nowMs: 1020, isLocalDragging: true).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 4, dy: 0), context: ctx, nowMs: 1060, isLocalDragging: true).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 4, dy: 0), context: ctx, nowMs: 1100, isLocalDragging: true).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)

        // (c) 超过 150ms 滑窗后旧样本失效（t=1260 时 1020/1060/1100 均 < 1110），再推 5pt 仍 < 14pt 不误跨
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 1260, isLocalDragging: true).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)

        // (d) isLocalDragging true -> false 或 resetLocalDragSeamHysteresis() 立即清空累积窗口
        sm.resetLocalDragSeamHysteresis()
        try kvmExpect(sm.dragSeamHysteresis.pushSamples.isEmpty)

        // (e) 紧贴边界 (<=0.5pt) 且 150ms 内外推 >= 14pt（6 + 5 + 4 = 15pt）：精准跨屏！
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.6, y: 720), delta: CGVector(dx: 6, dy: 0), context: ctx, nowMs: 1300, isLocalDragging: true).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 1340, isLocalDragging: true).isEmpty)
        let dragCrossFx = sm.handleLocalCursorMove(to: CGPoint(x: 2559.9, y: 720), delta: CGVector(dx: 4, dy: 0), context: ctx, nowMs: 1380, isLocalDragging: true)
        try kvmExpect(sm.state.isCrossedToPeer, "tight <=0.5pt and >=14pt push within 150ms must cross")
        try kvmExpect(dragCrossFx.contains {
            if case .sendCrossEnter = $0 { return true }
            return false
        })

        // (f) 夹心内接缝拖拽：越界 < 6.0pt 不误跨，越界 >= 6.0pt 精准跨屏！
        let macVert = makeDisplay(key: "mac-vert", name: "Mac Vertical", boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597)
        let macBuiltin = makeDisplay(key: "mac-builtin", name: "Built-in", boundsX: 0, boundsY: 800, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196)
        let winCenter = makeDisplay(key: "win-center", name: "Win Horizontal", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let sandwichMacTopo = PeerHostTopology(hostId: "MAC-1", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macVert, macBuiltin])
        let sandwichWinTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winCenter])
        let sandwichUnified = UnifiedWorkspaceLayout(
            updatedAtMs: 7000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-vert", name: "Mac Vertical", isBuiltin: false, isPrimary: false, rotationDegrees: 90, widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: -336, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Win", displayKey: "win-center", name: "Win Horizontal", isBuiltin: false, isPrimary: true, rotationDegrees: 0, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 130.5),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin", name: "Built-in", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 597, yMm: 270.5),
            ]
        )
        let sandwichCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC-1", peerHostName: "Win", localTopology: sandwichMacTopo, peerTopology: sandwichWinTopo, unifiedLayout: sandwichUnified)

        var sandwichSM = SoftKvmStateMachine()
        _ = sandwichSM.toggleCrossingMode(context: sandwichCtx, cursor: CGPoint(x: -5, y: 1280), nowMs: 2000)
        // 拖拽仅越界 +4.0pt (< 6.0pt) -> 拦截
        let shallowInner = sandwichSM.handleLocalCursorMove(to: CGPoint(x: 4.0, y: 1280), delta: CGVector(dx: 9, dy: 0), context: sandwichCtx, nowMs: 2010, isLocalDragging: true)
        try kvmExpect(shallowInner.isEmpty, "sandwich inner seam drag overshoot 4pt (<6pt) must NOT cross")
        try kvmExpectEqual(sandwichSM.state, .armedLocal)
        // 继续拖拽越界至 +7.0pt (>= 6.0pt) -> 精准跨屏！
        let deepInner = sandwichSM.handleLocalCursorMove(to: CGPoint(x: 7.0, y: 1280), delta: CGVector(dx: 3, dy: 0), context: sandwichCtx, nowMs: 2020, isLocalDragging: true)
        try kvmExpect(sandwichSM.state.isCrossedToPeer, "sandwich inner seam drag overshoot 7pt (>=6pt) must cross")
        try kvmExpect(deepInner.contains {
            if case .sendCrossEnter(let p) = $0 { return p.targetDisplayKey == "win-center" }
            return false
        })
    }

    // 36. Calibration role decoupling, exit session preservation vs emergency reclaim, 600ms backoff & composite hotzone
    test("校准角色解耦、退出会话保留 vs 紧急回收、免按键 600ms 拒收退避冷却与复合蓝边热区") {
        // 1) startCalibrationFromLocal 的 activeDriverHostId 仲裁覆盖全场景
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: false,
                currentState: .locked, isKvmEnabled: true, persistentRole: .controlled
            ),
            "MAC", "disconnected must drive locally"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .controlledByPeer(sessionId: 7), isKvmEnabled: true, persistentRole: .controller
            ),
            "WIN", "remote mouse clicking local button in .controlledByPeer must keep peer as driver"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .crossedToPeer(sessionId: 8), isKvmEnabled: true, persistentRole: .controlled
            ),
            "MAC", ".crossedToPeer must keep local as driver"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .locked, isKvmEnabled: true, persistentRole: .controlled
            ),
            "MAC", "v2 roleless idle Locked state always uses local host that clicked calibrate"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .pooledLocalFocus, isKvmEnabled: true,
                activeLeaseOwnerHostId: "WIN", activeFocusHostId: "MAC"
            ),
            "WIN", "pooled state prefers active MotionLease owner as calibration driver"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .pooledLocalFocus, isKvmEnabled: true,
                activeLeaseOwnerHostId: nil, activeFocusHostId: "WIN"
            ),
            "WIN", "pooled state without active lease falls back to activeFocusHostId"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.resolveActiveDriverHostId(
                localHostId: "MAC", peerHostId: "WIN", peerConnected: true,
                currentState: .locked, isKvmEnabled: false, persistentRole: .controlled
            ),
            "MAC", "idle with KVM disabled falls back to local driver"
        )

        // 2) exitCalibrationSession 会话保留判定（v2 去角色化：仅 normal commit + KVM enabled）
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldPreserveSessionOnCalibrationExit(
                preserveRequested: true, isKvmEnabled: true
            ),
            true
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldPreserveSessionOnCalibrationExit(
                preserveRequested: true, isKvmEnabled: true, persistentRole: .controller, calibrationRoleOverride: .controller
            ),
            true
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldPreserveSessionOnCalibrationExit(
                preserveRequested: false, isKvmEnabled: true, persistentRole: .controller, calibrationRoleOverride: .controller
            ),
            false, "abort/cancel must trigger emergency release"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldPreserveSessionOnCalibrationExit(
                preserveRequested: true, isKvmEnabled: false, persistentRole: .controller, calibrationRoleOverride: .controller
            ),
            false, "disabled KVM must not preserve session"
        )

        // 3) .crossedToPeer 正常退出关闭免按键：保留 .crossedToPeer 并下发 crossingArmedOnRemote=false 的 0x32
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, isCalibrationFreeCrossActive: false)

        var sm = SoftKvmStateMachine()
        _ = sm.setCalibrationFreeCrossActive(true, context: macCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1000)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 40, dy: 0), context: macCtx, nowMs: 1010)
        try kvmExpect(sm.state.isCrossedToPeer, "entered .crossedToPeer during calibration")

        let preserveOffFx = sm.setCalibrationFreeCrossActive(false, context: macCtx, cursor: CGPoint(x: 2559.5, y: 720), nowMs: 1200)
        try kvmExpect(sm.state.isCrossedToPeer, "normal calibration commit must preserve active .crossedToPeer session")
        var offKeepalive: KvmInputBatch?
        for e in preserveOffFx {
            if case .sendInputBatch(let b) = e { offKeepalive = b }
        }
        try kvmExpect(offKeepalive != nil && !offKeepalive!.flags.contains(.crossingArmedOnRemote), "closing free-cross while crossed must disarm remote return")

        // 4) .locked 免按键收到 emergency_reclaim 后强制 600ms 退避冷却防 250Hz 乒乓风暴
        let freeCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, isCalibrationFreeCrossActive: true)
        let reclaimPayload = KvmControlSyncPayload(sessionId: sm.state.activeSessionId ?? 0, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: "")
        _ = sm.handleIncomingControlSync(reclaimPayload, context: freeCtx, nowMs: 2000)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.lastEmergencyReclaimAtMs, 2000)

        // < 600ms 内撞边即使推满 >= 36pt 也必须静默抑制，绝不重跨
        let storm1 = sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 40, dy: 0), context: freeCtx, nowMs: 2100)
        try kvmExpect(storm1.isEmpty && sm.state == .locked, "must suppress free-cross at +100ms (<600ms) after emergency_reclaim")
        let storm2 = sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 40, dy: 0), context: freeCtx, nowMs: 2599)
        try kvmExpect(storm2.isEmpty && sm.state == .locked, "must suppress free-cross at +599ms (<600ms) after emergency_reclaim")

        // >= 600ms 后推满 >= 36pt 自动恢复可跨
        let recovered = sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 40, dy: 0), context: freeCtx, nowMs: 2600)
        try kvmExpect(sm.state.isCrossedToPeer && !recovered.isEmpty, "free-cross must recover once 600ms backoff elapses")

        // 5) 复合蓝边热区：[0..32pt] 全边核心轨 ∪ [0..64pt]×[mid-52, mid+52] 胶囊热区 + 短缝按比例收窄
        try kvmExpect(SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 30.0, tangentPt: 110.0, segmentStartPt: 100.0, segmentEndPt: 400.0))
        try kvmExpect(!SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 40.0, tangentPt: 110.0, segmentStartPt: 100.0, segmentEndPt: 400.0))
        try kvmExpect(SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 60.0, tangentPt: 250.0, segmentStartPt: 100.0, segmentEndPt: 400.0))
        try kvmExpect(!SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 66.0, tangentPt: 250.0, segmentStartPt: 100.0, segmentEndPt: 400.0))
        // 短蓝缝 48pt (< 96pt, scale = 0.5): 胶囊手柄深度与半高按比例收窄
        try kvmExpect(SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 35.0, tangentPt: 124.0, segmentStartPt: 100.0, segmentEndPt: 148.0))
        try kvmExpect(!SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 50.0, tangentPt: 124.0, segmentStartPt: 100.0, segmentEndPt: 148.0))
        // 超短蓝缝 30pt (< 36pt): 无手柄胶囊，仅保留 32pt 核心轨
        try kvmExpect(SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 30.0, tangentPt: 115.0, segmentStartPt: 100.0, segmentEndPt: 130.0))
        try kvmExpect(!SoftKvmCalibrationPolicy.isPointInBlueSeamHotzone(inwardDistPt: 40.0, tangentPt: 115.0, segmentStartPt: 100.0, segmentEndPt: 130.0))
    }

    // 37. Crossed-state drift reassert must NOT trigger periodic CGWarpMouseCursorPosition during normal crossing
    test("常规跨屏态漂移重申不触发周期性 Warp（仅延迟文件拖拽挂起态按需停泊）") {
        let parking = CGPoint(x: 1280, y: 12)
        // 非拖拽常规跨屏态：严禁 warp（返回 nil），彻底根除 150~230ms WindowServer hidStall
        try kvmExpectEqual(
            KvmCursorDriftGuard.reassertWarpTarget(lastParkingPoint: parking, hasActiveDeferredDrag: false),
            nil,
            "normal crossed-state drift reassert must NOT warp cursor"
        )
        // 延迟文件拖拽挂起态：返回安全停泊点，防止本地拖拽预览误投放
        try kvmExpectEqual(
            KvmCursorDriftGuard.reassertWarpTarget(lastParkingPoint: parking, hasActiveDeferredDrag: true),
            parking,
            "deferred drag suspended state should warp to parking point on demand"
        )
        try kvmExpectEqual(
            KvmCursorDriftGuard.reassertWarpTarget(lastParkingPoint: nil, hasActiveDeferredDrag: true),
            nil
        )
        // 后台常规跨屏单次会话最多重申 1 次，杜绝 5Hz CGAssociateMouseAndMouseCursorPosition(0) 导致 150~700ms hidStall
        try kvmExpectEqual(
            KvmCursorDriftGuard.shouldExecuteDriftReassert(hasActiveDeferredDrag: false, nonDragReassertCount: 0),
            true
        )
        try kvmExpectEqual(
            KvmCursorDriftGuard.shouldExecuteDriftReassert(hasActiveDeferredDrag: false, nonDragReassertCount: 1),
            false
        )
        try kvmExpectEqual(
            KvmCursorDriftGuard.shouldExecuteDriftReassert(hasActiveDeferredDrag: true, nonDragReassertCount: 5),
            true
        )
    }

    // 38. KvmPostWarpDeltaFilter real-device Mac->Win warp-contaminated delta suppression & zero false positives
    test("KvmPostWarpDeltaFilter 精准吸收 macOS Warp 首帧跳变（上下半区/菜单栏停泊/旧残帧）且真解耦零误杀") {
        let tWarp: UInt64 = 10_000_000_000

        // 1) 上半区实测样本：(-2558.2, -223.7) -> (-1280, 190)，首帧 d=(+1277, +414) (+0.1ms) 必须丢弃并解除武装
        var fUpper = KvmPostWarpDeltaFilter()
        fUpper.arm(from: CGPoint(x: -2558.2, y: -223.7), to: CGPoint(x: -1280.0, y: 190.0), warpTimestampNs: tWarp)
        try kvmExpect(fUpper.isArmed, "filter should be armed for large warp")
        // Warp 前旧管线残帧必须丢弃且保持武装
        try kvmExpectEqual(fUpper.shouldDrop(dx: -2, dy: 0, eventTimestampNs: tWarp - 500_000), true)
        try kvmExpect(fUpper.isArmed, "pre-warp stale frame must keep filter armed")
        // Warp 污染首帧必须丢弃并立刻解除武装
        try kvmExpectEqual(fUpper.shouldDrop(dx: 1277, dy: 414, eventTimestampNs: tWarp + 100_000), true)
        try kvmExpect(!fUpper.isArmed, "filter must disarm immediately after catching warp frame")
        // 后续真实移动放行
        try kvmExpectEqual(fUpper.shouldDrop(dx: -1, dy: 0, eventTimestampNs: tWarp + 3_000_000), false)

        // 2) 下半区实测样本：(-2557.4, 676.6) -> (-1280, 190)，首帧 d=(+1276, -486) (+2.4ms) 必须丢弃
        var fLower = KvmPostWarpDeltaFilter()
        fLower.arm(from: CGPoint(x: -2557.4, y: 676.6), to: CGPoint(x: -1280.0, y: 190.0), warpTimestampNs: tWarp)
        try kvmExpectEqual(fLower.shouldDrop(dx: 1276, dy: -486, eventTimestampNs: tWarp + 2_400_000), true)
        try kvmExpect(!fLower.isArmed)
        try kvmExpectEqual(fLower.shouldDrop(dx: -1, dy: 0, eventTimestampNs: tWarp + 5_000_000), false)

        // 3) 跨设备文件拖拽菜单栏顶边停泊：(-2558, 676) -> (-2558, -530)，纯垂直跳变 (0, -1205) 必须丢弃
        var fDragPark = KvmPostWarpDeltaFilter()
        fDragPark.arm(from: CGPoint(x: -2558.0, y: 676.0), to: CGPoint(x: -2558.0, y: -530.0), warpTimestampNs: tWarp)
        try kvmExpectEqual(fDragPark.shouldDrop(dx: -1, dy: -1205, eventTimestampNs: tWarp + 1_200_000), true)
        try kvmExpect(!fDragPark.isArmed)

        // 4) 前台真解耦态（macOS 未注入 Warp 跳变）：真实小位移零误杀，4 帧后自动解除武装
        var fClean = KvmPostWarpDeltaFilter()
        fClean.arm(from: CGPoint(x: -2558.0, y: 676.0), to: CGPoint(x: -2558.0, y: -530.0), warpTimestampNs: tWarp)
        for i in 1...4 {
            try kvmExpectEqual(
                fClean.shouldDrop(dx: -3, dy: 1, eventTimestampNs: tWarp + UInt64(i) * 1_000_000),
                false,
                "genuine post-warp move #\(i) must not be dropped"
            )
        }
        try kvmExpect(!fClean.isArmed, "filter must auto-disarm after 4 clean post-warp moves")

        // 5) 超过 120ms 窗口自动解除武装；原地停泊 (<4pt) 不武装
        var fTimeout = KvmPostWarpDeltaFilter()
        fTimeout.arm(from: CGPoint(x: -2558.0, y: 676.0), to: CGPoint(x: -1280.0, y: 190.0), warpTimestampNs: tWarp)
        try kvmExpectEqual(fTimeout.shouldDrop(dx: 1276, dy: -486, eventTimestampNs: tWarp + 150_000_000), false)
        try kvmExpect(!fTimeout.isArmed)

        var fInPlace = KvmPostWarpDeltaFilter()
        fInPlace.arm(from: CGPoint(x: -2558.0, y: 676.0), to: CGPoint(x: -2559.0, y: 676.0), warpTimestampNs: tWarp)
        try kvmExpect(!fInPlace.isArmed, "in-place parking (<4pt) must not arm filter")
    }

    // 39. KvmCalibrationEscInterceptor full state coverage
    test("KvmCalibrationEscInterceptor 校准态单按 ESC 100% 截停、吞完配对 keyUp 与 2s 超时自清") {
        var esc = KvmCalibrationEscInterceptor()
        let escCode = UInt16(kVK_Escape)
        let aCode = UInt16(kVK_ANSI_A)

        // 非校准态正常放行
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: false, nowMs: 1000),
            .passThrough
        )
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: false, isAutorepeat: false, isCalibrationActive: false, nowMs: 1050),
            .passThrough
        )
        try kvmExpect(!esc.isPendingUp)

        // 校准态非 ESC 键放行
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: aCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: true, nowMs: 2000),
            .passThrough
        )

        // 校准态首次 ESC keyDown -> 吞掉并触发退出，置 isPendingUp = true
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: true, nowMs: 3000),
            .swallowAndExitCalibration
        )
        try kvmExpect(esc.isPendingUp)
        try kvmExpectEqual(esc.armedAtMs, 3000)

        // 长按 autorepeat（仍在校准态或已退出校准态）均吞掉不重复触发
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: true, isCalibrationActive: true, nowMs: 3200),
            .swallowOnly
        )
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: true, isCalibrationActive: false, nowMs: 3400),
            .swallowOnly
        )
        // 待抬起期间非 ESC 键仍放行
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: aCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: false, nowMs: 3450),
            .passThrough
        )

        // 退出校准后配对 ESC keyUp 吞掉并触发刷新 Tap，清 isPendingUp
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: false, isAutorepeat: false, isCalibrationActive: false, nowMs: 3500),
            .swallowAndRefreshTap
        )
        try kvmExpect(!esc.isPendingUp)

        // 完成后后续 ESC 恢复正常放行
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: false, nowMs: 3600),
            .passThrough
        )

        // 丢 keyUp 2000ms 超时自清（边界 2000ms 仍有效，2001ms 自清放行）
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: true, nowMs: 5000),
            .swallowAndExitCalibration
        )
        try kvmExpectEqual(esc.expireIfNeeded(nowMs: 7000), false)
        try kvmExpect(esc.isPendingUp)
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: false, nowMs: 7001),
            .passThrough
        )
        try kvmExpect(!esc.isPendingUp)

        // expireIfNeeded 主动清理与 reset
        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: true, nowMs: 9000),
            .swallowAndExitCalibration
        )
        try kvmExpectEqual(esc.expireIfNeeded(nowMs: 11001), true)
        try kvmExpect(!esc.isPendingUp)
        try kvmExpectEqual(esc.expireIfNeeded(nowMs: 11500), false)

        try kvmExpectEqual(
            esc.handleKeyEvent(keyCode: escCode, isKeyDown: true, isAutorepeat: false, isCalibrationActive: true, nowMs: 12000),
            .swallowAndExitCalibration
        )
        esc.reset()
        try kvmExpect(!esc.isPendingUp)
        try kvmExpectEqual(esc.armedAtMs, 0)
    }

    // 40. Blue seam unclamped tangent accumulation, zero-delta zero-snapback, 6pt release inset & strict display matching
    test("蓝缝拖拽无截断切向累加、delta=0 零回弹、6pt 安全松手落点与同机上下屏严格命中") {
        let macDisp = makeDisplay(
            key: "mac-main",
            name: "Studio Display",
            boundsX: 0,
            boundsY: 0,
            boundsW: 2560,
            boundsH: 1440,
            widthMm: 600.0,
            heightMm: 337.5
        )
        let ipadDisp = makeDisplay(
            key: "ipad-sidecar",
            name: "iPad Pro",
            boundsX: 700,
            boundsY: 1440,
            boundsW: 1149,
            boundsH: 800,
            widthMm: 268.0,
            heightMm: 186.6
        )
        let ipadPlacement = UnifiedDisplayPlacement(
            hostId: "mac-1",
            hostOs: "macos",
            hostName: "Mac",
            displayKey: "ipad-sidecar",
            name: "iPad Pro",
            isPrimary: false,
            rotationDegrees: 0,
            widthMm: 268.0,
            heightMm: 186.6,
            logicalW: 1149,
            logicalH: 800,
            xMm: 166.0,
            yMm: 337.5
        )

        // 1) 同机上下紧邻屏：iPad 顶边下方 0.5pt 必须严格匹配 iPad，绝不被上方 Mac 的 -1.5pt 容差抢走
        let matchedIpad = SoftKvmCalibrationPolicy.matchDisplay(
            at: CGPoint(x: 1000.0, y: 1440.5),
            in: [macDisp, ipadDisp]
        )
        try kvmExpectEqual(matchedIpad?.displayKey, "ipad-sidecar")
        // 仅当无屏幕严格包含时才退回 -1.5pt 容差
        let matchedEdgeFallback = SoftKvmCalibrationPolicy.matchDisplay(
            at: CGPoint(x: 1000.0, y: -1.0),
            in: [macDisp, ipadDisp]
        )
        try kvmExpectEqual(matchedEdgeFallback?.displayKey, "mac-main")

        // 2) 横缝无截断切向累加（窄屏 iPad 1149pt 上从靠近右端起步，一次累加 +1500pt 不截断）
        let ipadRect = CGRect(x: ipadDisp.boundsX, y: ipadDisp.boundsY, width: ipadDisp.boundsW, height: ipadDisp.boundsH)
        let startPt = CGPoint(x: 1750.0, y: 1442.0)
        var accum = 0.0
        var visPt = startPt

        // 先拖 +200pt（超出 iPad 右边 1849pt，视觉点钳位在 1848pt，但累加位移保持精确 +200pt）
        let step1 = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: .horizontal,
            edge: .top,
            displayBounds: ipadRect,
            startCursorCGPoint: startPt,
            currentAccumulatedTangentPt: accum,
            currentVisualPoint: visPt,
            deltaX: 200.0,
            deltaY: 18.0
        )
        try kvmExpect(step1.moved)
        try kvmExpectNear(step1.accumulatedTangentPt, 200.0, tolerance: 1e-6)
        try kvmExpectNear(Double(step1.visualPoint.x), 1848.0, tolerance: 1e-6)
        try kvmExpectNear(Double(step1.visualPoint.y), 1442.0, tolerance: 1e-6)
        accum = step1.accumulatedTangentPt
        visPt = step1.visualPoint

        // deltaX == 0 伴随法向抖动 deltaY == -25：零回弹、零移动
        let stepZero = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: .horizontal,
            edge: .top,
            displayBounds: ipadRect,
            startCursorCGPoint: startPt,
            currentAccumulatedTangentPt: accum,
            currentVisualPoint: visPt,
            deltaX: 0.0,
            deltaY: -25.0
        )
        try kvmExpect(!stepZero.moved)
        try kvmExpectNear(stepZero.accumulatedTangentPt, 200.0, tolerance: 1e-6)
        try kvmExpectEqual(stepZero.visualPoint, visPt)

        // 继续拖 +1300pt（总计 +1500pt，远超 1149pt 窄屏宽度，mm 偏移线性无截断）
        let step2 = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: .horizontal,
            edge: .top,
            displayBounds: ipadRect,
            startCursorCGPoint: startPt,
            currentAccumulatedTangentPt: accum,
            currentVisualPoint: visPt,
            deltaX: 1300.0,
            deltaY: 0.0
        )
        try kvmExpect(step2.moved)
        try kvmExpectNear(step2.accumulatedTangentPt, 1500.0, tolerance: 1e-6)
        let mmDelta = SoftKvmCalibrationPolicy.pointerDeltaMm(
            accumulatedTangentPt: step2.accumulatedTangentPt,
            axis: .horizontal,
            display: ipadDisp,
            placement: ipadPlacement
        )
        try kvmExpectNear(mmDelta, 1500.0 * (268.0 / 1149.0), tolerance: 1e-4)

        // 3) 竖缝累加 deltaY 且 deltaY == 0 时忽略 deltaX
        let macRect = CGRect(x: macDisp.boundsX, y: macDisp.boundsY, width: macDisp.boundsW, height: macDisp.boundsH)
        let vStart = CGPoint(x: 2558.0, y: 700.0)
        let vZero = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: .vertical,
            edge: .right,
            displayBounds: macRect,
            startCursorCGPoint: vStart,
            currentAccumulatedTangentPt: 0.0,
            currentVisualPoint: vStart,
            deltaX: -40.0,
            deltaY: 0.0
        )
        try kvmExpect(!vZero.moved)
        try kvmExpectEqual(vZero.visualPoint, vStart)
        let vMove = SoftKvmCalibrationPolicy.accumulateSeamDrag(
            axis: .vertical,
            edge: .right,
            displayBounds: macRect,
            startCursorCGPoint: vStart,
            currentAccumulatedTangentPt: 0.0,
            currentVisualPoint: vStart,
            deltaX: -40.0,
            deltaY: 120.0
        )
        try kvmExpect(vMove.moved)
        try kvmExpectNear(vMove.accumulatedTangentPt, 120.0, tolerance: 1e-6)
        try kvmExpectNear(Double(vMove.visualPoint.x), 2558.0, tolerance: 1e-6)
        try kvmExpectNear(Double(vMove.visualPoint.y), 820.0, tolerance: 1e-6)

        // 4) 松手安全落点默认距物理屏边内缩 calibrationSeamReleaseInsetPt = 12.0pt（落于蓝带热区内便于微调，且受阻尼墙保护不误跨屏）
        let relTop = SoftKvmCalibrationPolicy.safeReleasePoint(dragCursorCGPoint: CGPoint(x: 1200, y: 1442), display: ipadDisp, edge: .top)
        try kvmExpectNear(Double(relTop.y), ipadDisp.boundsY + 12.0, tolerance: 1e-6)
        let relBottom = SoftKvmCalibrationPolicy.safeReleasePoint(dragCursorCGPoint: CGPoint(x: 1200, y: 1438), display: macDisp, edge: .bottom)
        try kvmExpectNear(Double(relBottom.y), macDisp.boundsY + macDisp.boundsH - 12.0, tolerance: 1e-6)
        let relLeft = SoftKvmCalibrationPolicy.safeReleasePoint(dragCursorCGPoint: CGPoint(x: 2, y: 500), display: macDisp, edge: .left)
        try kvmExpectNear(Double(relLeft.x), macDisp.boundsX + 12.0, tolerance: 1e-6)
        let relRight = SoftKvmCalibrationPolicy.safeReleasePoint(dragCursorCGPoint: CGPoint(x: 2558, y: 500), display: macDisp, edge: .right)
        try kvmExpectNear(Double(relRight.x), macDisp.boundsX + macDisp.boundsW - 12.0, tolerance: 1e-6)
    }

    test("双向跨设备拖拽线协议 0x2B 四种 action 编解码与空字段容错") {
        let items = [RemoteFileTopEntry(name: "design.pdf", isDir: false, sizeBytes: 4096)]
        let enterPayload = DragSessionSyncPayload(
            dragId: "drag-rev-001",
            kvmSessionId: 42,
            action: DragSessionSyncPayload.actionEnter,
            originHostId: "win-peer",
            token: "aabbccdd",
            iconKind: .pdf,
            itemCount: 1,
            hasDirectories: false,
            knownBytes: 4096,
            items: items
        )
        let enterDecoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: try JSONEncoder().encode(enterPayload))
        try kvmExpectEqual(enterDecoded, enterPayload)
        try kvmExpectEqual(enterDecoded.action, "enter")

        for action in [
            DragSessionSyncPayload.actionCancel,
            DragSessionSyncPayload.actionResumeSource,
            DragSessionSyncPayload.actionCommitSourceCancel,
        ] {
            let p = DragSessionSyncPayload.makeControlAction(
                dragId: "drag-rev-001",
                kvmSessionId: 42,
                action: action,
                originHostId: "mac-host"
            )
            let decoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: try JSONEncoder().encode(p))
            try kvmExpectEqual(decoded, p)
            try kvmExpectEqual(decoded.action, action)
        }

        // 最小载荷空字段容错（省略可选字段与未知 iconKind 回退 .generic）
        let minimalJSON = #"{"action":"resume_source"}"#.data(using: .utf8)!
        let minimalDecoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: minimalJSON)
        try kvmExpectEqual(minimalDecoded.dragId, "")
        try kvmExpectEqual(minimalDecoded.kvmSessionId, 0)
        try kvmExpectEqual(minimalDecoded.action, "resume_source")
        try kvmExpectEqual(minimalDecoded.originHostId, "")
        try kvmExpectEqual(minimalDecoded.token, "")
        try kvmExpectEqual(minimalDecoded.iconKind, .generic)
        try kvmExpectEqual(minimalDecoded.itemCount, 0)
        try kvmExpectEqual(minimalDecoded.hasDirectories, false)
        try kvmExpectEqual(minimalDecoded.knownBytes, 0)
        try kvmExpect(minimalDecoded.items.isEmpty)

        let unknownKindJSON = #"{"dragId":"d-x","action":"commit_source_cancel","iconKind":"future_type","items":[{"name":"a.txt","isDir":false,"sizeBytes":10}]}"#.data(using: .utf8)!
        let unknownDecoded = try JSONDecoder().decode(DragSessionSyncPayload.self, from: unknownKindJSON)
        try kvmExpectEqual(unknownDecoded.iconKind, .generic)
        try kvmExpectEqual(unknownDecoded.itemCount, 1)
    }

    test("ReverseInboundDragStateMachine 主控反向接收全路径（Path A/B/C、飞行中松键、延迟兜底与安全中止）") {
        let enter = DragSessionSyncPayload(
            dragId: "rev-drag-1",
            kvmSessionId: 7,
            action: DragSessionSyncPayload.actionEnter,
            originHostId: "win-peer",
            token: "tok-123456",
            iconKind: .folder,
            itemCount: 3,
            hasDirectories: true,
            knownBytes: 8192,
            items: [RemoteFileTopEntry(name: "Projects", isDir: true, sizeBytes: 0)]
        )

        // 1) 会话不匹配拒绝暂存；匹配后在 CrossLeave 激活 -> Path C 松物理左键提交
        do {
            var sm = ReverseInboundDragStateMachine()
            try kvmExpect(!sm.stagePending(enter, expectedSessionId: 99, nowMs: 1000))
            try kvmExpect(!sm.hasPendingSession)

            try kvmExpect(sm.stagePending(enter, expectedSessionId: 7, nowMs: 1000))
            try kvmExpect(sm.hasPendingSession)
            try kvmExpect(!sm.isActive)

            let actEffects = sm.activateOnCrossLeave(
                leavingSessionId: 7,
                triggerStillHeld: true,
                physicalLeftDown: true,
                localHostId: "mac-host"
            )
            try kvmExpectEqual(actEffects, [.showInboundDragOverlay(iconKind: .folder, itemCount: 3)])
            try kvmExpect(sm.isActive)
            try kvmExpect(sm.shouldInterceptLocalLeftDrag)

            let (consumed, upEffects) = sm.handlePhysicalLeftMouseUp(triggerStillHeld: true, localHostId: "mac-host")
            try kvmExpect(consumed)
            try kvmExpect(!sm.isActive)
            try kvmExpect(!sm.consumeNextPhysicalLeftUp)
            try kvmExpectEqual(upEffects.count, 3)
            try kvmExpectEqual(upEffects[0], .clearInboundDragOverlay)
            if case .sendDragSyncCommitSourceCancel(let p) = upEffects[1] {
                try kvmExpectEqual(p.action, "commit_source_cancel")
                try kvmExpectEqual(p.dragId, "rev-drag-1")
                try kvmExpectEqual(p.kvmSessionId, 7)
            } else {
                throw SoftKvmTestError(description: "Path C 缺少 commit_source_cancel")
            }
            try kvmExpectEqual(upEffects[2], .commitLocalDrop(enter))
        }

        // 2) Path A：保持按住左键与快捷键拖回受控端 -> resume_source 且不吞后续左键抬起
        do {
            var sm = ReverseInboundDragStateMachine()
            _ = sm.stagePending(enter, expectedSessionId: 7, nowMs: 1000)
            _ = sm.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: true, physicalLeftDown: true, localHostId: "mac-host")
            let recrossEffects = sm.handleRecrossToPeer(newSessionId: 8, localHostId: "mac-host")
            try kvmExpect(!sm.isActive)
            try kvmExpect(!sm.consumeNextPhysicalLeftUp)
            try kvmExpectEqual(recrossEffects.count, 2)
            try kvmExpectEqual(recrossEffects[0], .clearInboundDragOverlay)
            if case .sendDragSyncResumeSource(let p) = recrossEffects[1] {
                try kvmExpectEqual(p.action, "resume_source")
                try kvmExpectEqual(p.dragId, "rev-drag-1")
                try kvmExpectEqual(p.kvmSessionId, 8)
            } else {
                throw SoftKvmTestError(description: "Path A 缺少 resume_source")
            }
        }

        // 3) Path B：先松快捷键 -> 发 cancel + 武装 consumeNextPhysicalLeftUp，随后物理左键松开被静默吞并
        do {
            var sm = ReverseInboundDragStateMachine()
            _ = sm.stagePending(enter, expectedSessionId: 7, nowMs: 1000)
            _ = sm.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: true, physicalLeftDown: true, localHostId: "mac-host")
            let releaseEffects = sm.handleTriggerReleased(physicalLeftDown: true, localHostId: "mac-host")
            try kvmExpect(!sm.isActive)
            try kvmExpect(sm.consumeNextPhysicalLeftUp)
            try kvmExpect(sm.shouldInterceptLocalLeftDrag)
            try kvmExpectEqual(releaseEffects.count, 2)
            try kvmExpectEqual(releaseEffects[0], .clearInboundDragOverlay)
            if case .sendDragSyncCancel(let p) = releaseEffects[1] {
                try kvmExpectEqual(p.action, "cancel")
                try kvmExpectEqual(p.dragId, "rev-drag-1")
            } else {
                throw SoftKvmTestError(description: "Path B 缺少 cancel")
            }

            let (consumed, upEffects) = sm.handlePhysicalLeftMouseUp(triggerStillHeld: false, localHostId: "mac-host")
            try kvmExpect(consumed)
            try kvmExpect(upEffects.isEmpty)
            try kvmExpect(!sm.consumeNextPhysicalLeftUp)
        }

        // 3b) Path B 后未松左键又重新跨入 CrossedToPeer：在跨屏态消费孤立 leftMouseUp，或遇新 leftMouseDown 清零防残留
        do {
            var sm = ReverseInboundDragStateMachine()
            _ = sm.stagePending(enter, expectedSessionId: 7, nowMs: 1000)
            _ = sm.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: true, physicalLeftDown: true, localHostId: "mac-host")
            _ = sm.handleTriggerReleased(physicalLeftDown: true, localHostId: "mac-host")
            try kvmExpect(sm.consumeNextPhysicalLeftUp)
            try kvmExpect(sm.consumePhysicalLeftMouseUpWhileCrossed())
            try kvmExpect(!sm.consumeNextPhysicalLeftUp)
            try kvmExpect(!sm.consumePhysicalLeftMouseUpWhileCrossed())

            // 若在跨屏态收到新的物理 leftMouseDown，同样必须清零 consumeNextPhysicalLeftUp
            _ = sm.stagePending(enter, expectedSessionId: 7, nowMs: 2000)
            _ = sm.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: true, physicalLeftDown: true, localHostId: "mac-host")
            _ = sm.handleTriggerReleased(physicalLeftDown: true, localHostId: "mac-host")
            try kvmExpect(sm.consumeNextPhysicalLeftUp)
            sm.handlePhysicalLeftMouseDown()
            try kvmExpect(!sm.consumeNextPhysicalLeftUp)
            try kvmExpect(!sm.consumePhysicalLeftMouseUpWhileCrossed())
        }

        // 4) 飞行中提前松快捷键（左键仍按下）与飞行中提前松左键
        do {
            var sm1 = ReverseInboundDragStateMachine()
            _ = sm1.stagePending(enter, expectedSessionId: 7, nowMs: 1000)
            let eff1 = sm1.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: false, physicalLeftDown: true, localHostId: "mac-host")
            try kvmExpect(!sm1.isActive)
            try kvmExpect(sm1.consumeNextPhysicalLeftUp)
            try kvmExpectEqual(eff1.count, 2)
            if case .sendDragSyncCancel(let p) = eff1[1] {
                try kvmExpectEqual(p.action, "cancel")
            } else {
                throw SoftKvmTestError(description: "飞行中松快捷键未发 cancel")
            }

            var sm2 = ReverseInboundDragStateMachine()
            _ = sm2.stagePending(enter, expectedSessionId: 7, nowMs: 1000)
            let eff2 = sm2.activateOnCrossLeave(leavingSessionId: 7, triggerStillHeld: true, physicalLeftDown: false, localHostId: "mac-host")
            try kvmExpect(!sm2.isActive)
            try kvmExpect(!sm2.consumeNextPhysicalLeftUp)
            try kvmExpectEqual(eff2.count, 2)
        }

        // 5) 迟到容错窗口（<=500ms 激活，>500ms 丢弃）与安全中止
        do {
            var sm = ReverseInboundDragStateMachine()
            let tooLate = sm.activateLateIfEligible(
                enter,
                recentLeftSessionId: 7,
                recentCrossLeaveAtMs: 1000,
                nowMs: 1501,
                triggerStillHeld: true,
                physicalLeftDown: true
            )
            try kvmExpect(tooLate.isEmpty)
            try kvmExpect(!sm.isActive)

            let onTime = sm.activateLateIfEligible(
                enter,
                recentLeftSessionId: 7,
                recentCrossLeaveAtMs: 1000,
                nowMs: 1450,
                triggerStillHeld: true,
                physicalLeftDown: true
            )
            try kvmExpectEqual(onTime, [.showInboundDragOverlay(iconKind: .folder, itemCount: 3)])
            try kvmExpect(sm.isActive)

            let abortEffects = sm.handleSafetyAbort(physicalLeftDown: true, localHostId: "mac-host")
            try kvmExpect(!sm.isActive)
            try kvmExpect(sm.consumeNextPhysicalLeftUp)
            try kvmExpectEqual(abortEffects.count, 2)
            try kvmExpectEqual(abortEffects[0], .clearInboundDragOverlay)
            if case .sendDragSyncCancel(let p) = abortEffects[1] {
                try kvmExpectEqual(p.action, "cancel")
                try kvmExpectEqual(p.dragId, "rev-drag-1")
            } else {
                throw SoftKvmTestError(description: "安全中止未发 cancel")
            }
        }
    }

    test("SuspendedReverseSourceDragStateMachine 受控端拖出全路径（Path A/B/C、30s 与 1.5s 超时保护）") {
        // 1) Path C：commit_source_cancel -> 仅安全取消、严禁吊销 token
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            try kvmExpect(sm.beginSuspended(sessionId: 10, dragId: "d-1", token: "tok-keep", startedAtMs: 1000))
            try kvmExpect(sm.isSuspended)
            // 不匹配 dragId 忽略
            try kvmExpect(sm.handleCommitSourceCancel(dragId: "other").isEmpty)
            try kvmExpect(sm.isSuspended)

            let eff = sm.handleCommitSourceCancel(dragId: "d-1")
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(eff, [.performAtomicSourceCancelSequence])
        }

        // 2) Path B：cancel -> 吊销 token + 安全取消
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            _ = sm.beginSuspended(sessionId: 10, dragId: "d-2", token: "tok-revoke", startedAtMs: 1000)
            let eff = sm.handleCancel(dragId: "d-2")
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(eff, [.revokeDragToken("tok-revoke"), .performAtomicSourceCancelSequence])
        }

        // 3) Path A：resume_source -> 吊销 token 不取消，随后 0x30 到达恢复拖拽
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            _ = sm.beginSuspended(sessionId: 10, dragId: "d-3", token: "tok-a", startedAtMs: 1000)
            let resumeEff = sm.handleResumeSource(dragId: "d-3", nowMs: 2000)
            try kvmExpectEqual(resumeEff, [.revokeDragToken("tok-a")])
            try kvmExpect(sm.isSuspended)
            try kvmExpect(sm.isAwaitingCrossEnterForResume)

            // 1499ms 内不超时
            try kvmExpect(sm.checkTimeout(nowMs: 3499).isEmpty)

            let enterEff = sm.handleCrossEnterArrived()
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(enterEff, [.resumeSuspendedSourceDrag])
        }

        // 4) Path A 保护：收到 resume_source 后 1500ms 未收到 0x30 -> 自动安全取消防卡死
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            _ = sm.beginSuspended(sessionId: 10, dragId: "d-4", token: "tok-a-timeout", startedAtMs: 1000)
            _ = sm.handleResumeSource(dragId: "d-4", nowMs: 2000)
            let timeoutEff = sm.checkTimeout(nowMs: 3500)
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(timeoutEff, [.revokeDragToken("tok-a-timeout"), .performAtomicSourceCancelSequence])
        }

        // 5) 30s 总挂起超时保护
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            _ = sm.beginSuspended(sessionId: 10, dragId: "d-5", token: "tok-30s", startedAtMs: 5000)
            try kvmExpect(sm.checkTimeout(nowMs: 34_999).isEmpty)
            let timeoutEff = sm.checkTimeout(nowMs: 35_000)
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(timeoutEff, [.revokeDragToken("tok-30s"), .performAtomicSourceCancelSequence])
        }

        // 6) .locked 挂起期间遭遇断连 / 角色切换 / 3×Esc 紧急中止：立即吊销 token 并执行源端安全取消（幂等）
        do {
            var sm = SuspendedReverseSourceDragStateMachine()
            _ = sm.beginSuspended(sessionId: 11, dragId: "d-6", token: "tok-abort", startedAtMs: 6000)
            try kvmExpect(sm.isSuspended)
            let abortEff = sm.handleAbort()
            try kvmExpect(!sm.isSuspended)
            try kvmExpectEqual(abortEff, [.revokeDragToken("tok-abort"), .performAtomicSourceCancelSequence])
            try kvmExpect(sm.handleAbort().isEmpty)
        }
    }

    test("SoftKvmStateMachine.handleControlledCursorAt 拖拽接缝滞回与 preserveLeftButtonInSweep") {
        let localDisp = makeDisplay(
            key: "mac-local",
            name: "Mac 27",
            boundsW: 1920,
            boundsH: 1080,
            widthMm: 597,
            heightMm: 336
        )
        let peerDisp = makeDisplay(
            key: "win-peer",
            name: "Win 27",
            boundsW: 1920,
            boundsH: 1080,
            widthMm: 597,
            heightMm: 336
        )
        let localTopo = PeerHostTopology(hostId: "mac", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [localDisp])
        let peerTopo = PeerHostTopology(hostId: "win", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [peerDisp])
        let layout = PeerLayoutEngine.defaultLayout(
            anchorHostId: "mac",
            anchorDisplay: localDisp,
            peerHostId: "win",
            peerDisplay: peerDisp,
            updatedAtMs: 100
        )
        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            role: .controlled,
            localHostId: "mac",
            peerHostName: "Win",
            localTopology: localTopo,
            peerTopology: peerTopo,
            sharedLayout: layout,
            swapCmdCtrl: true
        )

        var sm = SoftKvmStateMachine()
        _ = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 5,
                fromHostId: "win",
                targetDisplayKey: "mac-local",
                entryX: 1900,
                entryY: 500,
                swapCmdCtrl: true,
                tsMs: 1000
            ),
            context: ctx,
            nowMs: 1000
        )

        // 先向屏内移动脱离防反弹护栏，再按下左键 + 右键 + 普通键并开启 crossingArmedOnRemote
        _ = sm.handleControlledCursorAt(CGPoint(x: 1850, y: 500), delta: CGVector(dx: -50, dy: 0), context: ctx, nowMs: 1050)
        let batch = KvmInputBatch(
            sessionId: 5,
            flags: [.crossingArmedOnRemote],
            events: [
                .mouseButton(.left, isDown: true),
                .mouseButton(.right, isDown: true),
                .key(hidUsage: 0x04, isDown: true, isRepeat: false),
            ]
        )
        _ = sm.handleIncomingInputBatch(batch, context: ctx, nowMs: 1100)

        // 拖拽态轻触外物理右边缘（1918.5pt 距边 1.5pt > 0.5pt）：应被滞回阻尼挡住，不误返回
        let blockedLightTouch = sm.handleControlledCursorAt(
            CGPoint(x: 1918.5, y: 500),
            delta: CGVector(dx: 5, dy: 0),
            context: ctx,
            nowMs: 1120,
            isLocalDragging: true,
            preserveLeftButtonInSweep: true
        )
        try kvmExpect(blockedLightTouch.isEmpty)
        try kvmExpect(sm.state.isPooledLocalFocus)

        // 紧贴右边（1919.8pt, dPerp=0.2 <= 0.5pt）单次小推 6pt (< 14pt)：仍被阻尼拦截
        let blockedSmallPush = sm.handleControlledCursorAt(
            CGPoint(x: 1919.8, y: 500),
            delta: CGVector(dx: 6, dy: 0),
            context: ctx,
            nowMs: 1140,
            isLocalDragging: true,
            preserveLeftButtonInSweep: true
        )
        try kvmExpect(blockedSmallPush.isEmpty)
        try kvmExpect(sm.state.isPooledLocalFocus)

        // 150ms 窗口内再推 10pt（累计 16pt >= 14pt）：放行返回，且 Sweep 必须跳过 .left 仅释放 .right 与 A 键
        let crossedEffects = sm.handleControlledCursorAt(
            CGPoint(x: 1920.0, y: 500),
            delta: CGVector(dx: 10, dy: 0),
            context: ctx,
            nowMs: 1160,
            isLocalDragging: true,
            preserveLeftButtonInSweep: true
        )
        try kvmExpectEqual(sm.state, .locked)
        var foundSweep = false
        var foundCrossLeave = false
        for effect in crossedEffects {
            switch effect {
            case .executeLocalKeyUpSweep(let keys, let buttons):
                foundSweep = true
                try kvmExpect(!buttons.contains(KvmMouseButton.left.rawValue))
                try kvmExpect(buttons.contains(KvmMouseButton.right.rawValue))
                try kvmExpect(keys.contains(0x04))
            case .sendCrossLeave(let leave):
                foundCrossLeave = true
                try kvmExpectEqual(leave.sessionId, 5)
                try kvmExpectEqual(leave.reason, "edge_return")
            default:
                break
            }
        }
        try kvmExpect(foundSweep)
        try kvmExpect(foundCrossLeave)

        // 验证 Path A 重入恢复 .left 记账后，断连 Sweep 会准确补发 .left 释放
        _ = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 6,
                fromHostId: "win",
                targetDisplayKey: "mac-local",
                entryX: 1900,
                entryY: 500,
                swapCmdCtrl: true,
                tsMs: 1300
            ),
            context: ctx,
            nowMs: 1300
        )
        sm.restoreHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: 1300)
        let discEffects = sm.handleDisconnectOrSystemInterrupt(reason: "peer_disconnected", nowMs: 1400)
        let sweptLeftOnDisc = discEffects.contains { effect in
            if case .executeLocalKeyUpSweep(_, let buttons) = effect {
                return buttons.contains(KvmMouseButton.left.rawValue)
            }
            return false
        }
        try kvmExpect(sweptLeftOnDisc, "Path A 恢复的左键记账应在断连 Sweep 时正确释放")
    }

    // MARK: - 0 活跃屏在途拓扑门禁与对称退让测试

    test("主控 .crossedToPeer 遇到对端 0 活跃屏：reconcileTopology 立即收回、释放光标并同步关闭 Toggle") {
        let macLandscape = makeDisplay(
            key: "mac-land", name: "Mac Landscape", pnpId: "XMI27B3", serialNumber: 1001,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336
        )
        let winPortrait = makeDisplay(
            key: "win-port", name: "Win Portrait", pnpId: "DEL2723", serialNumber: 2002,
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597
        )
        let macTopoBefore = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 1, displays: [macLandscape]
        )
        let winTopoBefore = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 1, displays: [winPortrait]
        )
        let initialCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopoBefore, peerTopology: winTopoBefore
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: initialCtx, cursor: CGPoint(x: 2559, y: 720), nowMs: 1000)
        _ = sm.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 6, dy: 0),
            context: initialCtx,
            nowMs: 1010
        )
        guard case .crossedToPeer(let sid) = sm.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer state, got \(sm.state)")
        }

        // 竖屏切回 Mac 后，Windows 上报 activeDisplayCount == 0
        let macPortrait = makeDisplay(
            key: "mac-port", name: "Mac Portrait", pnpId: "DEL2723", serialNumber: 2002,
            boundsX: -1440, boundsY: -500, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597
        )
        let macTopoAfter = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 2, displays: [macLandscape, macPortrait]
        )
        let winTopoZero = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 0, displays: []
        )
        let zeroPeerCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopoAfter, peerTopology: winTopoZero
        )
        let preferredPt = CGPoint(x: -720, y: 780)
        let effects = sm.reconcileTopology(context: zeroPeerCtx, preferredReturnPoint: preferredPt, nowMs: 1500)

        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpectEqual(sm.isCrossingArmedOnRemote, false)
        try kvmExpect(effects.contains(.updateOverlay(.hidden)))
        try kvmExpect(effects.contains(.releaseLocalInput(warpTo: preferredPt)))
        try kvmExpect(effects.contains(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "peer_no_active_display"))))
        try kvmExpect(effects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == sid && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })
        try kvmExpect(effects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync && p.crossingActive == false && p.cursorLockedOnPeer == false
            }
            return false
        })
        try kvmExpect(effects.contains(.notifyEmergencyReclaim(reason: "peer_no_active_display")))
    }

    test("主控 .crossedToPeer 遇到 DDC/假活跃同物理屏（对端仍报 activeDisplayCount == 1 但已全部归本机）：reconcileTopology 立即收回") {
        let macLandscape = makeDisplay(
            key: "mac-land", name: "Mac Landscape", pnpId: "XMI27B3", serialNumber: 1001,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336
        )
        let winPortrait = makeDisplay(
            key: "win-port", name: "Win Portrait", pnpId: "DEL2723", serialNumber: 2002,
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597
        )
        let macTopoBefore = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 1, displays: [macLandscape]
        )
        let winTopoStaleActive = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 1, displays: [winPortrait]
        )
        let initialCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopoBefore, peerTopology: winTopoStaleActive
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: initialCtx, cursor: CGPoint(x: 2559, y: 720), nowMs: 2000)
        _ = sm.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 6, dy: 0),
            context: initialCtx,
            nowMs: 2010
        )
        guard case .crossedToPeer(let sid) = sm.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }

        // 竖屏物理上已切回 Mac，但 Windows 因 DDC/HDMI 假活跃仍报 activeDisplayCount == 1
        let macPortrait = makeDisplay(
            key: "mac-port", name: "Mac Portrait", pnpId: "DEL2723", serialNumber: 2002,
            boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597
        )
        let macTopoAfter = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 2, displays: [macLandscape, macPortrait]
        )
        let sharedEval = SoftKvmTopologyGate.allSharedScreensOwnedByLocal(
            localHostId: "MAC",
            smartMonitorPortLeases: [],
            localActiveDisplayKeys: ["mac-land", "mac-port"],
            peerTopology: winTopoStaleActive,
            localTopology: macTopoAfter
        )
        try kvmExpectEqual(sharedEval.allSharedOnLocal, true)
        try kvmExpectEqual(sharedEval.peerIndependentActiveCount, 0)

        let stalePeerCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopoAfter, peerTopology: winTopoStaleActive,
            portHostAllSharedDisplaysOnLocal: sharedEval.allSharedOnLocal,
            peerIndependentActiveDisplayCount: sharedEval.peerIndependentActiveCount
        )
        let effects = sm.reconcileTopology(context: stalePeerCtx, preferredReturnPoint: CGPoint(x: -720, y: 1280), nowMs: 2200)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.isCrossingToggleActive, false)
        try kvmExpect(effects.contains(.releaseLocalInput(warpTo: CGPoint(x: -720, y: 1280))))
        try kvmExpect(effects.contains(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "peer_no_active_display"))))
        try kvmExpect(effects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == sid && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })
    }

    test("主控 .crossedToPeer 在 tick 100ms 兜底路径：对端 0 屏时直接收回且不再发送 keepalive") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 3000)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 3000)
        guard case .crossedToPeer(let sid) = sm.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }

        // 到 3150ms（已满足 >= 100ms keepalive 间隔），但此时对端已无活跃屏 -> 必须优先收回，禁止发送 keepalive
        let winZeroTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [])
        let zeroCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winZeroTopo
        )
        let tickEffects = sm.tick(nowMs: 3150, context: zeroCtx)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(!tickEffects.contains {
            if case .sendInputBatch = $0 { return true }
            return false
        }, "对端 0 屏时 tick 不得继续发送 keepalive 批次")
        try kvmExpect(tickEffects.contains(.updateOverlay(.hidden)))
        try kvmExpect(tickEffects.contains(.releaseLocalInput(warpTo: nil)))
        try kvmExpect(tickEffects.contains(.sendKeyUpSweep(KvmKeyUpSweepPayload(sessionId: sid, reason: "peer_no_active_display"))))
        try kvmExpect(tickEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == sid && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })
    }

    test("主控 .crossedToPeer 本机 0 活跃屏但对端仍有活跃屏：reconcileTopology 返回空、不误退出") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 4000)
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 4000)
        guard case .crossedToPeer(let sid) = sm.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }

        // 本机 Mac 失去全部活跃屏（如合盖或唯一外接屏切给 Win），但 Win 仍有 1 块活跃屏 -> 合法 0 屏主控，绝不退出
        let macZeroTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [])
        let headlessMasterCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macZeroTopo, peerTopology: winTopo
        )
        let effects = sm.reconcileTopology(context: headlessMasterCtx, preferredReturnPoint: nil, nowMs: 4050)
        try kvmExpect(effects.isEmpty, "本机 0 屏但对端有屏时不得退出 crossedToPeer")
        try kvmExpectEqual(sm.state, .crossedToPeer(sessionId: sid))

        // tick 仍正常发 keepalive
        let kaEffects = sm.tick(nowMs: 4120, context: headlessMasterCtx)
        try kvmExpectEqual(sm.state, .crossedToPeer(sessionId: sid))
        try kvmExpect(kaEffects.contains {
            if case .sendInputBatch(let b) = $0 { return b.flags.contains(.keepalive) }
            return false
        })
    }

    test("受控 .controlledByPeer 本机失去全部活跃屏：reconcileTopology 排空按住键并发送 emergency_reclaim 对称退让") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let slaveCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo
        )

        var sm = SoftKvmStateMachine()
        _ = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 19,
                fromHostId: "WIN",
                targetDisplayKey: "mac-1",
                entryX: 200,
                entryY: 300,
                swapCmdCtrl: true,
                tsMs: 5000
            ),
            context: slaveCtx,
            nowMs: 5000
        )
        _ = sm.handleIncomingInputBatch(
            KvmInputBatch(
                sessionId: 19,
                flags: [.swapCmdCtrl],
                events: [
                    .key(hidUsage: 0x04, isDown: true), // 'A'
                    .mouseButton(.left, isDown: true),
                ]
            ),
            context: slaveCtx,
            nowMs: 5020
        )
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.activeSessionId, 19)

        // 本机 Mac 失去最后一块活跃屏 -> 立即排空按住键 + 发送 emergency_reclaim + 退回 locked
        let macZeroTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [])
        let zeroLocalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled,
            localHostId: "MAC", localTopology: macZeroTopo, peerTopology: winTopo
        )
        let yieldEffects = sm.reconcileTopology(context: zeroLocalCtx, nowMs: 5100)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(yieldEffects.contains(.updateOverlay(.hidden)))
        try kvmExpect(yieldEffects.contains(.executeLocalKeyUpSweep(keys: [0x04], buttons: [KvmMouseButton.left.rawValue])))
        try kvmExpect(yieldEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == 19 && p.action == KvmControlSyncPayload.actionEmergencyReclaim
            }
            return false
        })
    }

    test(".armedLocal 遇到对端 0 活跃屏：Toggle 态与免按键校准态均安全退回 .locked 并隐藏浮层") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let winZeroTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [])

        let activeCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo
        )
        let zeroPeerCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winZeroTopo
        )

        // 场景 A：Toggle 模式进入 .armedLocal，对端变为 0 活跃屏 -> 退回 .locked 并同步关闸
        var toggleSM = SoftKvmStateMachine()
        _ = toggleSM.toggleCrossingMode(context: activeCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 6000)
        try kvmExpectEqual(toggleSM.state, .armedLocal)
        try kvmExpectEqual(toggleSM.isCrossingToggleActive, true)
        let toggleEffects = toggleSM.reconcileTopology(context: zeroPeerCtx, nowMs: 6050)
        try kvmExpectEqual(toggleSM.state, .locked)
        try kvmExpectEqual(toggleSM.isCrossingToggleActive, false)
        try kvmExpect(toggleEffects.contains(.updateOverlay(.hidden)))
        try kvmExpect(toggleEffects.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync && p.crossingActive == false
            }
            return false
        })

        // 场景 B：免快捷键校准自由跨屏进入 .armedLocal，对端变为 0 活跃屏 -> 退回 .locked + hidden
        var freeCrossSM = SoftKvmStateMachine()
        _ = freeCrossSM.setCalibrationFreeCrossActive(true, context: activeCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 7000)
        try kvmExpectEqual(freeCrossSM.state, .armedLocal)
        let freeEffects = freeCrossSM.reconcileTopology(context: zeroPeerCtx, nowMs: 7050)
        try kvmExpectEqual(freeCrossSM.state, .locked)
        try kvmExpectEqual(freeEffects, [.updateOverlay(.hidden)])
    }

    test("P1-2 单共享屏待决切源移交：3s 内对端上线自动补发消费，超时 3s 后丢弃不误触") {
        let sharedMacDisp = makeDisplay(
            key: "mac-shared", name: "Shared 27\"", pnpId: "XMI27B3", serialNumber: 9001,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336
        )
        let sharedWinDisp = makeDisplay(
            key: "win-shared", name: "Shared 27\"", pnpId: "XMI27B3", serialNumber: 9001,
            boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336
        )
        let macOneTopo = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 1, displays: [sharedMacDisp]
        )
        let macZeroTopo = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 0, displays: []
        )
        let winZeroTopo = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 0, displays: []
        )
        let winOneTopo = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 1, displays: [sharedWinDisp]
        )

        // 1. 切源瞬间（t=1000ms）：对端仍报 0 屏，首次直接移交失败，暂存 3s 待决
        var sm = SoftKvmStateMachine()
        let initialCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macOneTopo, peerTopology: winZeroTopo
        )
        let immediateEffects = sm.triggerSwitchFocusHandoff(
            targetDisplayKey: "win-shared",
            localCursor: CGPoint(x: 1280, y: 720),
            context: initialCtx,
            nowMs: 1000
        )
        try kvmExpect(immediateEffects.isEmpty)
        try kvmExpectEqual(sm.state, .locked)

        var pending: PendingSwitchFocusHandoff? = PendingSwitchFocusHandoff(
            targetDisplayKey: "win-shared",
            forceIfLocalZeroDisplay: true,
            expiresAtMs: 1000 + PendingSwitchFocusHandoff.defaultWindowMs
        )

        // 2. t=1600ms：对端已上报同物理屏，但 Mac 本地尚未归零（switchFocusFollow == false）-> 继续等待，不清空、不误移交
        let overlappingCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macOneTopo, peerTopology: winOneTopo,
            portHostAllSharedDisplaysOnLocal: true,
            peerIndependentActiveDisplayCount: 0
        )
        let waitEffects1 = sm.consumePendingSwitchFocusHandoff(
            &pending,
            localCursor: CGPoint(x: 1280, y: 720),
            context: overlappingCtx,
            switchFocusFollow: false,
            nowMs: 1600
        )
        try kvmExpect(waitEffects1.isEmpty)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(pending != nil, "对端尚处重叠过渡态时应保留 pending 等待本地归零")

        // 3. t=2200ms（仍在 3s 窗口内）：Mac 本地已归零，对端独占活跃屏 -> 自动补发移交成功并清空 pending
        let readyCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macZeroTopo, peerTopology: winOneTopo,
            portHostAllSharedDisplaysOnLocal: false,
            peerIndependentActiveDisplayCount: 1
        )
        let handoffEffects = sm.consumePendingSwitchFocusHandoff(
            &pending,
            localCursor: CGPoint(x: 1280, y: 720),
            context: readyCtx,
            switchFocusFollow: false,
            nowMs: 2200
        )
        try kvmExpect(sm.state.isCrossedToPeer, "3s 内条件就绪应自动进入 crossedToPeer")
        try kvmExpect(pending == nil, "补发成功后必须清空 pending")
        try kvmExpect(handoffEffects.contains {
            if case .sendCrossEnter(let enter) = $0 { return enter.targetDisplayKey == "win-shared" }
            return false
        })
        try kvmExpect(handoffEffects.contains {
            if case .sendControlSync(let sync) = $0 {
                return sync.action == KvmControlSyncPayload.actionSwitchFocusHandoff && sync.targetDisplayKey == "win-shared"
            }
            return false
        })

        // 4. 超时场景：t=4001ms（超过 1000 + 3000 = 4000ms）后即便对端已就绪也必须丢弃清空，绝不误触
        var expiredSM = SoftKvmStateMachine()
        var expiredPending: PendingSwitchFocusHandoff? = PendingSwitchFocusHandoff(
            targetDisplayKey: "win-shared",
            forceIfLocalZeroDisplay: true,
            expiresAtMs: 4000
        )
        let expiredEffects = expiredSM.consumePendingSwitchFocusHandoff(
            &expiredPending,
            localCursor: CGPoint(x: 1280, y: 720),
            context: readyCtx,
            switchFocusFollow: true,
            nowMs: 4001
        )
        try kvmExpect(expiredEffects.isEmpty, "超过 3s 窗口后绝不可误触补发移交")
        try kvmExpectEqual(expiredSM.state, .locked)
        try kvmExpect(expiredPending == nil, "超时后必须自动清空 pending")
    }

    test("P2-4 handleIncomingControlSync(actionEmergencyReclaim) 复用新出现本地屏中心落点且默认 nil 保持原行为") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo
        )

        // 1. 指定 preferredReturnPoint（例如刚切回本机的竖屏中心）
        var smWithPoint = SoftKvmStateMachine()
        _ = smWithPoint.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 8000)
        _ = smWithPoint.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 8000)
        guard case .crossedToPeer(let sid1) = smWithPoint.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }
        let newScreenCenter = CGPoint(x: -720, y: 1280)
        let effectsWithPoint = smWithPoint.handleIncomingControlSync(
            KvmControlSyncPayload(sessionId: sid1, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: ""),
            context: ctx,
            nowMs: 8100,
            preferredReturnPoint: newScreenCenter
        )
        try kvmExpectEqual(smWithPoint.state, .locked)
        try kvmExpect(effectsWithPoint.contains(.updateOverlay(.hidden)))
        try kvmExpect(effectsWithPoint.contains(.releaseLocalInput(warpTo: newScreenCenter)))
        try kvmExpect(effectsWithPoint.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN",
            initiatorOs: "windows",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))

        // 2. 缺省 preferredReturnPoint（默认 nil）保持原有 .releaseLocalInput(warpTo: nil) 行为
        var smDefault = SoftKvmStateMachine()
        _ = smDefault.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2559, y: 720), nowMs: 9000)
        _ = smDefault.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: ctx, nowMs: 9000)
        guard case .crossedToPeer(let sid2) = smDefault.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }
        let effectsDefault = smDefault.handleIncomingControlSync(
            KvmControlSyncPayload(sessionId: sid2, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: ""),
            context: ctx,
            nowMs: 9100
        )
        try kvmExpectEqual(smDefault.state, .locked)
        try kvmExpect(effectsDefault.contains(.updateOverlay(.hidden)))
        try kvmExpect(effectsDefault.contains(.releaseLocalInput(warpTo: nil)))
        try kvmExpect(effectsDefault.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN",
            initiatorOs: "windows",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))
    }

    test("P0 Mac ↔ Mac 同构配对修饰键直通（HidKeyMap.applyPeerModifierMap + 收发双向不互换 Cmd/Opt）") {
        // 1. 纯函数 HidKeyMap.applyPeerModifierMap：同构直通、异构互换、nil 兼容回退异构
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftGui, localOs: "macos", peerOs: "macos"), HidKeyMap.Usage.leftGui)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.rightGui, localOs: "MacOS", peerOs: " macOS "), HidKeyMap.Usage.rightGui)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftAlt, localOs: "macos", peerOs: "darwin"), HidKeyMap.Usage.leftAlt)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.rightAlt, localOs: "macos", peerOs: "macos"), HidKeyMap.Usage.rightAlt)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftControl, localOs: "macos", peerOs: "macos"), HidKeyMap.Usage.leftControl)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(0x06, localOs: "macos", peerOs: "macos"), 0x06) // 'c'

        // Windows ↔ Windows 同构直通
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftGui, localOs: "windows", peerOs: "Win"), HidKeyMap.Usage.leftGui)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftAlt, localOs: "windows", peerOs: "windows"), HidKeyMap.Usage.leftAlt)

        // Mac ↔ Windows 异构互换
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftGui, localOs: "macos", peerOs: "windows"), HidKeyMap.Usage.leftAlt)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftAlt, localOs: "macos", peerOs: "windows"), HidKeyMap.Usage.leftGui)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.rightGui, localOs: "macos", peerOs: "windows"), HidKeyMap.Usage.rightAlt)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.rightAlt, localOs: "macos", peerOs: "windows"), HidKeyMap.Usage.rightGui)

        // peerOs == nil（旧握手兼容）默认回退跨系统互换
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftGui, localOs: "macos", peerOs: nil), HidKeyMap.Usage.leftAlt)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftAlt, localOs: "macos", peerOs: nil), HidKeyMap.Usage.leftGui)
        try kvmExpectEqual(HidKeyMap.applyPeerModifierMap(HidKeyMap.Usage.leftGui, localOs: "macos", peerOs: "  "), HidKeyMap.Usage.leftAlt)

        // 2. Mac ↔ Mac 同构配对端到端：发送端不附带 .swapCmdCtrl，接收端 ⌘+C 直通为 LeftGui (0xE3) + C (0x06)
        let macADisp = makeDisplay(key: "macA-1", name: "Mac A", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macBDisp = makeDisplay(key: "macB-1", name: "Mac B", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macATopo = PeerHostTopology(hostId: "MAC-A", hostName: "Mac A", os: "macos", activeDisplayCount: 1, displays: [macADisp])
        let macBTopo = PeerHostTopology(hostId: "MAC-B", hostName: "Mac B", os: "macos", activeDisplayCount: 1, displays: [macBDisp])

        let macACtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC-A", peerHostName: "Mac B",
            localTopology: macATopo, peerTopology: macBTopo,
            swapCmdCtrl: true
        )
        try kvmExpectEqual(macACtx.localOs, "macos")
        try kvmExpectEqual(macACtx.effectivePeerOs, "macos")
        try kvmExpectEqual(macACtx.isHomogeneousOsPeer, true)
        try kvmExpectEqual(macACtx.effectiveSwapCmdCtrl, false)

        var macASM = SoftKvmStateMachine()
        _ = macASM.toggleCrossingMode(context: macACtx, cursor: CGPoint(x: 2559, y: 720), nowMs: 1000)
        let enterEffects = macASM.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 5, dy: 0),
            context: macACtx,
            nowMs: 1000
        )
        var crossEnter: KvmCrossEnterPayload?
        var initialKeepalive: KvmInputBatch?
        for fx in enterEffects {
            if case .sendCrossEnter(let payload) = fx { crossEnter = payload }
            if case .sendInputBatch(let batch) = fx { initialKeepalive = batch }
        }
        guard let enter = crossEnter, let ka = initialKeepalive else {
            throw SoftKvmTestError(description: "expected CrossEnter and initial keepalive")
        }
        try kvmExpectEqual(enter.swapCmdCtrl, false, "Mac↔Mac CrossEnter must not set swapCmdCtrl")
        try kvmExpect(!ka.flags.contains(.swapCmdCtrl), "Mac↔Mac initial keepalive must not include .swapCmdCtrl")

        // 发送端 buildOutgoingBatch（不传 context，模拟 SoftKvmController 调用）仍须抑制 .swapCmdCtrl
        guard let cmdCBatch = macASM.buildOutgoingBatch(
            events: [
                .key(hidUsage: HidKeyMap.Usage.leftGui, isDown: true),
                .key(hidUsage: 0x06, isDown: true),
                .key(hidUsage: HidKeyMap.Usage.leftAlt, isDown: true),
            ],
            swapCmdCtrl: true,
            nowMs: 1020
        ) else {
            throw SoftKvmTestError(description: "expected outgoing batch while crossedToPeer")
        }
        try kvmExpect(!cmdCBatch.flags.contains(.swapCmdCtrl), "Mac↔Mac outgoing input batch must not carry .swapCmdCtrl")

        // 100ms keepalive 与触发键翻转保活同样不得附带 .swapCmdCtrl
        let tickFx = macASM.tick(nowMs: 1150, context: macACtx)
        guard case .sendInputBatch(let tickKa) = tickFx.first else {
            throw SoftKvmTestError(description: "expected tick keepalive")
        }
        try kvmExpect(!tickKa.flags.contains(.swapCmdCtrl), "Mac↔Mac tick keepalive must not carry .swapCmdCtrl")

        // Mac B 接收端：注入事件保持 ⌘ (0xE3)、'c' (0x06) 与 ⌥ (0xE2) 原样直通，且 Sweep 按原码 0xE3/0xE2 准确记账
        let macBCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled,
            localHostId: "MAC-B", peerHostName: "Mac A",
            localTopology: macBTopo, peerTopology: macATopo,
            swapCmdCtrl: true
        )
        var macBSM = SoftKvmStateMachine()
        _ = macBSM.handleIncomingCrossEnter(enter, context: macBCtx, nowMs: 1010)
        let (injectedHomo, _) = macBSM.handleIncomingInputBatch(cmdCBatch, context: macBCtx, nowMs: 1025)
        try kvmExpectEqual(injectedHomo.count, 3)
        try kvmExpectEqual(injectedHomo[0].code, HidKeyMap.Usage.leftGui, "Mac↔Mac Left Command (0xE3) must pass through unchanged")
        try kvmExpectEqual(injectedHomo[1].code, 0x06, "Mac↔Mac 'c' key must pass through unchanged")
        try kvmExpectEqual(injectedHomo[2].code, HidKeyMap.Usage.leftAlt, "Mac↔Mac Left Option (0xE2) must pass through unchanged")

        let sweepFx = macBSM.handleDisconnectOrSystemInterrupt(reason: "test_end", nowMs: 1050)
        guard case .executeLocalKeyUpSweep(let sweptKeys, _) = sweepFx.first(where: {
            if case .executeLocalKeyUpSweep = $0 { return true }
            return false
        }) else {
            throw SoftKvmTestError(description: "expected key up sweep on disconnect")
        }
        try kvmExpect(sweptKeys.contains(HidKeyMap.Usage.leftGui), "Sweep tracker must record unswapped Left Command (0xE3)")
        try kvmExpect(sweptKeys.contains(HidKeyMap.Usage.leftAlt), "Sweep tracker must record unswapped Left Option (0xE2)")

        // 3. 对照 Mac ↔ Windows 异构配对与 legacy peerOs == nil：继续执行 Cmd ↔ Alt 互换且外发附带 .swapCmdCtrl
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let heteroCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC-A", peerHostName: "Win",
            localTopology: macATopo, peerTopology: winTopo,
            swapCmdCtrl: true
        )
        try kvmExpectEqual(heteroCtx.isHomogeneousOsPeer, false)
        try kvmExpectEqual(heteroCtx.effectiveSwapCmdCtrl, true)

        var heteroSM = SoftKvmStateMachine()
        _ = heteroSM.toggleCrossingMode(context: heteroCtx, cursor: CGPoint(x: 2559, y: 720), nowMs: 2000)
        _ = heteroSM.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: heteroCtx, nowMs: 2000)
        guard let heteroBatch = heteroSM.buildOutgoingBatch(
            events: [.key(hidUsage: HidKeyMap.Usage.leftGui, isDown: true)],
            swapCmdCtrl: true,
            nowMs: 2020
        ) else {
            throw SoftKvmTestError(description: "expected hetero outgoing batch")
        }
        try kvmExpect(heteroBatch.flags.contains(.swapCmdCtrl), "Mac↔Win outgoing batch must keep .swapCmdCtrl")

        // 旧握手（无 peerTopology 且 peerOs == nil）接收端回退异构互换
        let legacyRecvCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled,
            localHostId: "MAC-B", peerHostName: "Legacy Peer",
            localTopology: macBTopo, peerTopology: nil,
            swapCmdCtrl: true
        )
        var legacySM = SoftKvmStateMachine()
        _ = legacySM.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 99, fromHostId: "LEGACY", targetDisplayKey: "macB-1", entryX: 100, entryY: 100, swapCmdCtrl: true, tsMs: 3000),
            context: legacyRecvCtx,
            nowMs: 3000
        )
        let (injectedLegacy, _) = legacySM.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 99, flags: [.swapCmdCtrl], events: [.key(hidUsage: HidKeyMap.Usage.leftGui, isDown: true)]),
            context: legacyRecvCtx,
            nowMs: 3010
        )
        try kvmExpectEqual(injectedLegacy.first?.code, HidKeyMap.Usage.leftAlt, "Legacy peer without peerOs must fall back to cross-OS modifier swap")
    }

    // MARK: - Toggle 跨屏模式、0x34 同步、边角死区、窄带辉光、三档自适应回报率与本地接缝门控全矩阵测试

    test("Toggle 快捷键校验（禁纯修饰键、禁裸 Esc、允许修饰+主键、允许 F1–F12、忽略 CapsLock/Fn、默认 ⌃ + ⌘ + K）") {
        // 默认快捷键：⌃ + ⌘ + K (kVK_ANSI_K = 40)
        let def = SoftKvmToggleHotkeyConfig.defaultToggle
        try kvmExpectEqual(def.keyCode, 40)
        try kvmExpectEqual(def.isValid, true)
        try kvmExpectEqual(def.displayString, "⌃ + ⌘ + K")

        // 1. 禁止纯修饰键（Control/Option/Shift/Command/CapsLock/Fn）
        let forbiddenModKeys: [UInt16] = [
            UInt16(kVK_Command), UInt16(kVK_RightCommand),
            UInt16(kVK_Shift), UInt16(kVK_RightShift),
            UInt16(kVK_Option), UInt16(kVK_RightOption),
            UInt16(kVK_Control), UInt16(kVK_RightControl),
            UInt16(kVK_CapsLock), UInt16(kVK_Function),
        ]
        for mk in forbiddenModKeys {
            try kvmExpectEqual(
                SoftKvmToggleHotkeyConfig.validate(keyCode: mk, modifierFlagsRaw: CGEventFlags.maskCommand.rawValue),
                .modifierOnlyKey,
                "modifier-only keyCode \(mk) must be rejected"
            )
            try kvmExpectEqual(SoftKvmToggleHotkeyConfig(keyCode: mk, modifierFlagsRaw: 0).isValid, false)
        }

        // 2. 禁止单按 Esc（保护 3×Esc 紧急收回），带修饰键的 Esc 允许
        try kvmExpectEqual(
            SoftKvmToggleHotkeyConfig.validate(keyCode: UInt16(kVK_Escape), modifierFlagsRaw: 0),
            .bareEscapeForbidden
        )
        try kvmExpectEqual(
            SoftKvmToggleHotkeyConfig.validate(keyCode: UInt16(kVK_Escape), modifierFlagsRaw: CGEventFlags.maskControl.rawValue),
            .valid
        )

        // 3. 普通主键必须带至少一个有效修饰键
        try kvmExpectEqual(
            SoftKvmToggleHotkeyConfig.validate(keyCode: UInt16(kVK_ANSI_K), modifierFlagsRaw: 0),
            .missingModifier
        )
        try kvmExpectEqual(
            SoftKvmToggleHotkeyConfig.validate(keyCode: UInt16(kVK_ANSI_K), modifierFlagsRaw: CGEventFlags.maskAlphaShift.rawValue),
            .missingModifier,
            "CapsLock alone does not count as valid modifier"
        )
        try kvmExpectEqual(
            SoftKvmToggleHotkeyConfig.validate(keyCode: UInt16(kVK_ANSI_K), modifierFlagsRaw: CGEventFlags.maskShift.rawValue),
            .valid
        )

        // 4. F1–F12 允许裸按或带修饰键
        let fKeys: [UInt16] = [122, 120, 99, 118, 96, 97, 98, 100, 101, 109, 103, 111]
        for fk in fKeys {
            try kvmExpectEqual(SoftKvmToggleHotkeyConfig.validate(keyCode: fk, modifierFlagsRaw: 0), .valid)
            try kvmExpectEqual(SoftKvmToggleHotkeyConfig.validate(keyCode: fk, modifierFlagsRaw: CGEventFlags.maskCommand.rawValue), .valid)
        }
        let f8Bare = SoftKvmToggleHotkeyConfig(keyCode: UInt16(kVK_F8), modifierFlagsRaw: 0)
        try kvmExpectEqual(f8Bare.displayString, "F8")
        try kvmExpectEqual(f8Bare.matches(keyCode: UInt16(kVK_F8), modifierFlags: [.maskSecondaryFn, .maskAlphaShift]), true)
        try kvmExpectEqual(f8Bare.matches(keyCode: UInt16(kVK_F8), modifierFlags: [.maskCommand]), false)

        // 5. 匹配忽略 CapsLock / NumLock / Fn / NonCoalesced，仅比对 4 个标准修饰键
        try kvmExpectEqual(
            def.matches(keyCode: 40, modifierFlags: [.maskControl, .maskCommand, .maskAlphaShift, .maskNumericPad, .maskSecondaryFn, .maskNonCoalesced]),
            true
        )
        try kvmExpectEqual(
            def.matches(keyCode: 40, modifierFlags: [.maskControl, .maskCommand, .maskShift]),
            false,
            "extra Shift must not match ⌃+⌘+K"
        )
    }

    test("老配置平滑迁移为默认 ⌃ + ⌘ + K 与非法配置兜底") {
        let suite = "MiDisplayTests.toggleMigration.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }

        // 1. 缺失配置 -> 默认 ⌃ + ⌘ + K
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), .defaultToggle)

        // 2. 老版 HoldToCrossTriggerConfig JSON 存在旧键 -> 自动迁移并持久化为默认 ⌃ + ⌘ + K
        let legacyHoldJson = #"{"preset":"controlOption","customModifierFlagsRaw":0,"customKeyCode":null}"#.data(using: .utf8)!
        defaults.set(legacyHoldJson, forKey: Config.softKvmTriggerConfigKey)
        let migrated = Config.softKvmToggleHotkey(in: defaults)
        try kvmExpectEqual(migrated, .defaultToggle)
        try kvmExpect(defaults.data(forKey: Config.softKvmToggleHotkeyKey) != nil, "migrated toggle hotkey should be persisted to new key")

        // 3. 损坏或非法 JSON -> 回退默认 ⌃ + ⌘ + K
        let invalidBareEsc = try JSONEncoder().encode(SoftKvmToggleHotkeyConfig(keyCode: UInt16(kVK_Escape), modifierFlagsRaw: 0))
        defaults.set(invalidBareEsc, forKey: Config.softKvmToggleHotkeyKey)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), .defaultToggle)

        defaults.set(Data("not-json".utf8), forKey: Config.softKvmToggleHotkeyKey)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), .defaultToggle)

        // 4. 合法自定义快捷键（如 F9）持久化读回
        let customF9 = SoftKvmToggleHotkeyConfig(keyCode: UInt16(kVK_F9), modifierFlagsRaw: 0)
        Config.setSoftKvmToggleHotkey(customF9, in: defaults)
        try kvmExpectEqual(Config.softKvmToggleHotkey(in: defaults), customF9)
    }

    test("Toggle 状态机 7 条全矩阵转移：前置拒绝、开闸穿越、被控端光标锁定/解锁、3×Esc 强制收回与断线复位") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let winZeroTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)

        let masterCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, isPeerSoftKvmEnabled: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout
        )
        let slaveCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, isPeerSoftKvmEnabled: true, role: .controlled,
            localHostId: "WIN", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout
        )

        var master = SoftKvmStateMachine()
        var slave = SoftKvmStateMachine()

        // 前置拒绝 1..4：对端未连接 / 对端禁用跨屏 / 对端无活跃屏 / 无有效重叠边
        let disconnectedCtx = SoftKvmContext(isEnabled: true, isPeerConnected: false, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        try kvmExpectEqual(master.toggleCrossingMode(context: disconnectedCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 100), [.notifyToggleRejected(.peerDisconnected)])
        try kvmExpectEqual(master.state, .locked)

        let peerDisabledCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, isPeerSoftKvmEnabled: false, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)
        try kvmExpectEqual(master.toggleCrossingMode(context: peerDisabledCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 110), [.notifyToggleRejected(.peerDisabled)])
        try kvmExpectEqual(master.state, .locked)

        let noDisplayCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winZeroTopo, sharedLayout: layout)
        try kvmExpectEqual(master.toggleCrossingMode(context: noDisplayCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 120), [.notifyToggleRejected(.noActivePeerDisplay)])
        try kvmExpectEqual(master.state, .locked)

        // 构造无重叠边的统一布局（间距 100mm > 15mm）
        let farUnified = UnifiedWorkspaceLayout(
            updatedAtMs: 1000, updatedByHostId: "MAC",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "mac-1", name: "Mac", isBuiltin: false, isPrimary: true, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN", hostOs: "windows", hostName: "Win", displayKey: "win-1", name: "Win", isBuiltin: false, isPrimary: true, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 900, yMm: 0),
            ]
        )
        let noSeamCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo, unifiedLayout: farUnified)
        try kvmExpectEqual(master.toggleCrossingMode(context: noSeamCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 130), [.notifyToggleRejected(.noOverlappingSeam)])
        try kvmExpectEqual(master.state, .locked)

        // 转移 1：.locked + Toggle -> .armedLocal + 0x34 crossing_mode_sync(active=true, locked=false) + notify
        let t1Fx = master.toggleCrossingMode(context: masterCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1000)
        try kvmExpectEqual(master.state, .armedLocal)
        try kvmExpectEqual(master.isCrossingToggleActive, true)
        guard let syncOn = t1Fx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected 0x34 crossing_mode_sync on toggle ON")
        }
        try kvmExpectEqual(syncOn.crossingActive, true)
        try kvmExpectEqual(syncOn.cursorLockedOnPeer, false)
        try kvmExpectEqual(syncOn.epochMs, 1000)
        try kvmExpect(t1Fx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on")))

        // 被控端同步收到 crossing_mode_sync(active=true)
        let slaveSyncOnFx = slave.handleIncomingControlSync(syncOn, context: slaveCtx, nowMs: 1005)
        try kvmExpectEqual(slave.isRemoteCrossingActive, true)
        try kvmExpect(slaveSyncOnFx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on")))

        // 转移 3：.armedLocal + Toggle -> .locked + 0x34(active=false) + notify，随后再次打开进入后续测试
        let t3Fx = master.toggleCrossingMode(context: masterCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1100)
        try kvmExpectEqual(master.state, .locked)
        try kvmExpectEqual(master.isCrossingToggleActive, false)
        try kvmExpect(t3Fx.contains(.notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "toggle_off")))
        if let syncOffLocal = t3Fx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first {
            _ = slave.handleIncomingControlSync(syncOffLocal, context: slaveCtx, nowMs: 1105)
            try kvmExpectEqual(slave.isRemoteCrossingActive, false)
        }

        // 重新打开进入 .armedLocal，然后执行转移 2：推过共享边 -> .crossedToPeer（无重复 notifyCrossingModeChanged）
        let reopenFx = master.toggleCrossingMode(context: masterCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1200)
        if let reopenSync = reopenFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first {
            _ = slave.handleIncomingControlSync(reopenSync, context: slaveCtx, nowMs: 1205)
        }
        let t2Fx = master.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: masterCtx, nowMs: 1220)
        guard case .crossedToPeer(let sid) = master.state else {
            throw SoftKvmTestError(description: "expected crossedToPeer")
        }
        try kvmExpectEqual(master.isCrossingToggleActive, true)
        try kvmExpectEqual(master.isCrossingArmedOnRemote, true)
        try kvmExpectEqual(master.isCursorLockedOnPeer, false)
        try kvmExpect(!t2Fx.contains {
            if case .notifyCrossingModeChanged = $0 { return true }
            return false
        }, "crossing edge must not emit duplicate crossing mode notification")

        guard let enterPayload = t2Fx.compactMap({ fx -> KvmCrossEnterPayload? in
            if case .sendCrossEnter(let p) = fx { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected CrossEnter")
        }
        _ = slave.handleIncomingCrossEnter(enterPayload, context: slaveCtx, nowMs: 1225)
        try kvmExpectEqual(slave.state, .pooledLocalFocus)
        try kvmExpectEqual(slave.activeSessionId, sid)
        // 向内移动 30pt 清掉防反弹门控
        _ = slave.handleControlledCursorAt(CGPoint(x: 36, y: 720), delta: CGVector(dx: 30, dy: 0), context: slaveCtx, nowMs: 1260)

        // 转移 5 (v2 对称 Cursor Lock)：不拉回光标！锁定在当前屏幕 + 0x34(crossingActive=true, cursorLockedOnPeer=true)
        let t5Fx = master.toggleCursorLock(context: masterCtx, nowMs: 1300)
        try kvmExpectEqual(master.state, .crossedToPeer(sessionId: sid), "must NOT pull cursor back when locking on peer")
        try kvmExpectEqual(master.isCrossingToggleActive, false)
        try kvmExpectEqual(master.isCrossingArmedOnRemote, false)
        try kvmExpectEqual(master.isCursorLockedOnPeer, true)
        try kvmExpect(t5Fx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: true, reason: "cursor_lock")))
        guard let lockSync = t5Fx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected 0x34 crossing_mode_sync on cursor lock")
        }
        try kvmExpectEqual(lockSync.crossingActive, true)
        try kvmExpectEqual(lockSync.cursorLockedOnPeer, true)

        // 对端收到锁定同步后，即使光标大力推向共享边也绝不触发穿越！
        let slaveLockFx = slave.handleIncomingControlSync(lockSync, context: slaveCtx, nowMs: 1305)
        try kvmExpectEqual(slave.isCursorLockedOnPeer, true)
        try kvmExpect(slaveLockFx.contains(.updateOverlay(.hidden)))
        try kvmExpect(slaveLockFx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: true, reason: "cursor_lock")))
        let blockedPushFx = slave.handleControlledCursorAt(CGPoint(x: 0.2, y: 720), delta: CGVector(dx: -20, dy: 0), context: slaveCtx, nowMs: 1320)
        try kvmExpect(blockedPushFx.isEmpty, "cursor locked on screen must NOT cross back when pushing seam")
        try kvmExpectEqual(slave.state, .pooledLocalFocus)

        // 转移 6 (v2 解锁 Cursor Lock)：保持焦点不变，重新解锁共享边！
        let t6Fx = master.toggleCursorLock(context: masterCtx, nowMs: 1400)
        try kvmExpectEqual(master.state, .crossedToPeer(sessionId: sid))
        try kvmExpectEqual(master.isCrossingToggleActive, true)
        try kvmExpectEqual(master.isCrossingArmedOnRemote, true)
        try kvmExpectEqual(master.isCursorLockedOnPeer, false)
        try kvmExpect(t6Fx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "cursor_unlock")))
        guard let unlockSync = t6Fx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected 0x34 crossing_mode_sync on cursor unlock")
        }
        try kvmExpectEqual(unlockSync.crossingActive, true)
        try kvmExpectEqual(unlockSync.cursorLockedOnPeer, false)
        _ = slave.handleIncomingControlSync(unlockSync, context: slaveCtx, nowMs: 1405)
        try kvmExpectEqual(slave.isCursorLockedOnPeer, false)
        try kvmExpectEqual(slave.isEdgeGlowAllowed, true)

        // 转移 4：解锁后推回共享边 -> 被控端发 CrossLeave，主控端回到 .armedLocal 且保持 isCrossingToggleActive=true（无重复通知）
        let returnFx = slave.handleControlledCursorAt(CGPoint(x: 0.2, y: 720), delta: CGVector(dx: -15, dy: 0), context: slaveCtx, nowMs: 1420)
        try kvmExpectEqual(slave.state, .locked)
        guard let leavePayload = returnFx.compactMap({ fx -> KvmCrossLeavePayload? in
            if case .sendCrossLeave(let l) = fx { return l }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected CrossLeave after unlock")
        }
        let t4Fx = master.handleIncomingCrossLeave(leavePayload, context: masterCtx, nowMs: 1425)
        try kvmExpectEqual(master.state, .armedLocal)
        try kvmExpectEqual(master.isCrossingToggleActive, true)
        try kvmExpect(!t4Fx.contains {
            if case .notifyCrossingModeChanged = $0 { return true }
            return false
        }, "returning across seam must not emit duplicate crossing mode notification")

        // 转移 7：再次跨过去后 3×Esc 紧急收回 -> 强制回到 .locked，关闭 Toggle 并下发同步与显式收回通知
        _ = master.handleLocalCursorMove(to: CGPoint(x: 2530, y: 720), delta: CGVector(dx: -24, dy: 0), context: masterCtx, nowMs: 1450)
        _ = master.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 30, dy: 0), context: masterCtx, nowMs: 1480)
        try kvmExpect(master.state.isCrossedToPeer)
        _ = master.handleLocalEscapePress(isRepeat: false, nowMs: 1500)
        _ = master.handleLocalEscapePress(isRepeat: false, nowMs: 1550)
        let escFx = master.handleLocalEscapePress(isRepeat: false, nowMs: 1600)
        try kvmExpectEqual(master.state, .locked)
        try kvmExpectEqual(master.isCrossingToggleActive, false)
        try kvmExpectEqual(master.isCrossingArmedOnRemote, false)
        try kvmExpect(escFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: nil,
            initiatorOs: "macos",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))

        // 断线复位：双方彻底清空 isCrossingToggleActive / isRemoteCrossingActive / isCrossingArmedOnRemote / lastCrossingSyncEpochMs
        _ = master.toggleCrossingMode(context: masterCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 2000)
        _ = master.handleDisconnectOrSystemInterrupt(reason: "link_closed", nowMs: 2100)
        try kvmExpectEqual(master.state, .locked)
        try kvmExpectEqual(master.isCrossingToggleActive, false)
        try kvmExpectEqual(master.isRemoteCrossingActive, false)
        try kvmExpectEqual(master.isCrossingArmedOnRemote, false)
        try kvmExpectEqual(master.lastCrossingSyncEpochMs, 0)

        _ = slave.handleDisconnectOrSystemInterrupt(reason: "link_closed", nowMs: 2100)
        try kvmExpectEqual(slave.state, .locked)
        try kvmExpectEqual(slave.isRemoteCrossingActive, false)
        try kvmExpectEqual(slave.lastCrossingSyncEpochMs, 0)
    }

    test("0x34 KvmControlSync JSON 编解码精确键名、向后兼容与乱序 epochMs 丢弃") {
        // 1. 精确 JSON 键名验证（与 Windows 字节级一致）
        let payload = KvmControlSyncPayload(
            sessionId: 88,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: false,
            cursorLockedOnPeer: true,
            reason: "toggle_off",
            epochMs: 1_765_757_123_456,
            pollingHz: 500
        )
        let data = try JSONEncoder().encode(payload)
        let dict = try JSONSerialization.jsonObject(with: data) as? [String: Any]
        try kvmExpectEqual(dict?["action"] as? String, "crossing_mode_sync")
        try kvmExpectEqual(dict?["crossingActive"] as? Bool, false)
        try kvmExpectEqual(dict?["cursorLockedOnPeer"] as? Bool, true)
        try kvmExpectEqual(dict?["reason"] as? String, "toggle_off")
        try kvmExpectEqual((dict?["epochMs"] as? NSNumber)?.int64Value, 1_765_757_123_456)
        try kvmExpectEqual((dict?["pollingHz"] as? NSNumber)?.intValue, 500)
        try kvmExpectEqual(try JSONDecoder().decode(KvmControlSyncPayload.self, from: data), payload)
        try kvmExpectEqual(KvmControlSyncPayload.actionCrossingModeReject, "crossing_mode_reject")
        try kvmExpectEqual(KvmControlSyncPayload.actionPollingRateSync, "polling_rate_sync")

        // 1b. polling_rate_sync 专用负载编解码
        let pollSync = KvmControlSyncPayload(
            sessionId: 0,
            action: KvmControlSyncPayload.actionPollingRateSync,
            targetDisplayKey: "",
            epochMs: 1_765_757_123_999,
            pollingHz: 1000
        )
        let pollSyncData = try JSONEncoder().encode(pollSync)
        let decodedPollSync = try JSONDecoder().decode(KvmControlSyncPayload.self, from: pollSyncData)
        try kvmExpectEqual(decodedPollSync, pollSync)
        try kvmExpectEqual(decodedPollSync.pollingHz, 1000)

        // 2. 向后兼容：旧版 JSON 缺省所有新可选字段必须正常解码不崩
        let legacyJson = #"{"sessionId":9,"action":"emergency_reclaim","targetDisplayKey":""}"#.data(using: .utf8)!
        let decodedLegacy = try JSONDecoder().decode(KvmControlSyncPayload.self, from: legacyJson)
        try kvmExpectEqual(decodedLegacy.sessionId, 9)
        try kvmExpectEqual(decodedLegacy.action, "emergency_reclaim")
        try kvmExpectEqual(decodedLegacy.crossingActive, nil)
        try kvmExpectEqual(decodedLegacy.cursorLockedOnPeer, nil)
        try kvmExpectEqual(decodedLegacy.reason, nil)
        try kvmExpectEqual(decodedLegacy.epochMs, nil)
        try kvmExpectEqual(decodedLegacy.pollingHz, nil)

        // 3. 被控端乱序旧包（epochMs < lastCrossingSyncEpochMs）必须静默丢弃
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let slaveCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controlled, localHostId: "WIN",
            localTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp]),
            peerTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        )
        var slave = SoftKvmStateMachine()
        let newer = KvmControlSyncPayload(
            sessionId: 0, action: KvmControlSyncPayload.actionCrossingModeSync, targetDisplayKey: "",
            crossingActive: true, cursorLockedOnPeer: false, reason: "toggle_on", epochMs: 5000
        )
        _ = slave.handleIncomingControlSync(newer, context: slaveCtx, nowMs: 5000)
        try kvmExpectEqual(slave.isRemoteCrossingActive, true)
        try kvmExpectEqual(slave.lastCrossingSyncEpochMs, 5000)

        let stale = KvmControlSyncPayload(
            sessionId: 0, action: KvmControlSyncPayload.actionCrossingModeSync, targetDisplayKey: "",
            crossingActive: false, cursorLockedOnPeer: true, reason: "stale_off", epochMs: 4999
        )
        let staleFx = slave.handleIncomingControlSync(stale, context: slaveCtx, nowMs: 5010)
        try kvmExpect(staleFx.isEmpty, "out-of-order stale crossing_mode_sync must be ignored")
        try kvmExpectEqual(slave.isRemoteCrossingActive, true)
        try kvmExpectEqual(slave.lastCrossingSyncEpochMs, 5000)
    }

    test("边角防误触死区：重叠边 >= 60pt 两端各留 12pt 死区；< 60pt 短缝与校准模式不设死区") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let longSeam = SoftKvmResolvedSeam(
            localDisplay: macDisp, peerDisplay: winDisp,
            localEdge: .right, localSeamStartPt: 100.0, localSeamEndPt: 1300.0,
            localIsAnchor: true, edgeOnAnchor: .right, offsetMm: 0, overlapLengthMm: 280
        )

        // 两端 12pt 内（[100..111.9] 与 [1288.1..1300]）不触发跨屏
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 105), to: CGPoint(x: 2559.5, y: 105), delta: CGVector(dx: 10, dy: 0)) == nil)
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 111.5), to: CGPoint(x: 2559.5, y: 111.5), delta: CGVector(dx: 10, dy: 0)) == nil)
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 1288.5), to: CGPoint(x: 2559.5, y: 1288.5), delta: CGVector(dx: 10, dy: 0)) == nil)
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 1295), to: CGPoint(x: 2559.5, y: 1295), delta: CGVector(dx: 10, dy: 0)) == nil)

        // [112.0..1288.0] 内正常触发跨屏
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 112.0), to: CGPoint(x: 2559.5, y: 112.0), delta: CGVector(dx: 10, dy: 0)) != nil)
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 1288.0), to: CGPoint(x: 2559.5, y: 1288.0), delta: CGVector(dx: 10, dy: 0)) != nil)

        // 校准模式（applyCornerDeadzone: false）允许靠近端点穿越
        try kvmExpect(longSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 105), to: CGPoint(x: 2559.5, y: 105), delta: CGVector(dx: 10, dy: 0), applyCornerDeadzone: false) != nil)

        // 短缝 (< 60pt，如 50pt) 不设 12pt 死区
        let shortSeam = SoftKvmResolvedSeam(
            localDisplay: macDisp, peerDisplay: winDisp,
            localEdge: .right, localSeamStartPt: 500.0, localSeamEndPt: 550.0,
            localIsAnchor: true, edgeOnAnchor: .right, offsetMm: 0, overlapLengthMm: 22
        )
        try kvmExpect(shortSeam.crossingHitPoint(from: CGPoint(x: 2550, y: 505), to: CGPoint(x: 2559.5, y: 505), delta: CGVector(dx: 10, dy: 0)) != nil)
    }

    test("双侧预亮 0x36 大端进度、UTF-8 键长、严格隐藏帧与畸形报文") {
        try kvmExpectEqual(PeerMessageType.kvmEdgeGlow.rawValue, 0x36)
        let windows = KvmEdgeGlowPacket(source: "win-1", target: "mac-1", edge: .right, alpha: 255, progress: 32768)
        let vector = Data([1, 255, 0, 0, 128, 0, 5, 5]) + Data("win-1mac-1".utf8)
        try kvmExpectEqual(windows.encode(), vector)
        let slice = (Data([0, 0]) + vector).dropFirst(2)
        try kvmExpectEqual(KvmEdgeGlowPacket.decode(slice), windows)
        let packet = KvmEdgeGlowPacket(source: "M", target: "屏", edge: .top, alpha: 127, progress: 0x1234)
        let wire = Data([1, 127, 2, 0, 0x12, 0x34, 1, 3, 0x4d, 0xe5, 0xb1, 0x8f])
        try kvmExpectEqual(packet.encode(), wire)
        try kvmExpectEqual(KvmEdgeGlowPacket.decode(wire), packet)
        let clear = Data([1, 0, 0, 0, 0, 0, 0, 0])
        try kvmExpectEqual(KvmEdgeGlowPacket.hidden.encode(), clear)
        try kvmExpectEqual(KvmEdgeGlowPacket.decode(clear), .hidden)
        try kvmExpect(KvmEdgeGlowPacket.decode(wire.dropLast()) == nil)
        try kvmExpect(KvmEdgeGlowPacket.decode(clear + Data([0])) == nil)
        for (index, value) in [(0, 2), (1, 0), (2, 4), (3, 1), (6, 0), (7, 2), (8, 0), (9, 255)] {
            var invalid = wire
            invalid[index] = UInt8(value)
            try kvmExpect(KvmEdgeGlowPacket.decode(invalid) == nil)
        }
        let oversized = KvmEdgeGlowPacket(source: String(repeating: "屏", count: 86), target: "B",
                                          edge: .left, alpha: 255, progress: 65535)
        try kvmExpect(oversized.encode() == nil)
    }

    test("校准聚光按两侧物理屏边计算，避开无重叠区并在拖动时锁定") {
        let layout = UnifiedWorkspaceLayout(updatedAtMs: 2000, updatedByHostId: "MAC", displays: [
            UnifiedDisplayPlacement(hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "A",
                name: "A", isBuiltin: false, isPrimary: true, widthMm: 500, heightMm: 300,
                logicalW: 2000, logicalH: 1200, xMm: 0, yMm: 0),
            UnifiedDisplayPlacement(hostId: "WIN", hostOs: "windows", hostName: "Win", displayKey: "B",
                name: "B", isBuiltin: false, isPrimary: true, widthMm: 600, heightMm: 200,
                logicalW: 1800, logicalH: 600, xMm: 510, yMm: 50)
        ])
        let resolution = PeerLayoutEngine.resolveAllWorkspaceSeams(layout: layout, localTopology: nil, peerTopology: nil)
        let bands = resolution.seams.compactMap { CalibrationFocusBand(seam: $0, layout: layout) }
        try kvmExpectEqual(bands.count, 1)
        func alpha(_ x: CGFloat, _ y: CGFloat, dragging: Bool = false) -> Double {
            CalibrationFocusBand.nearest(in: bands, cursorMm: CGPoint(x: x, y: y), dragging: dragging,
                                         selected: dragging ? bands.first?.seam.seamId : nil)?.alpha ?? 0
        }
        try kvmExpectNear(alpha(482, 100), 0.5, tolerance: 1e-6)
        try kvmExpectNear(alpha(528, 100), 0.5, tolerance: 1e-6)
        try kvmExpectEqual(alpha(500, 20), 0)
        try kvmExpectEqual(alpha(470, 100), 0)
        try kvmExpectEqual(alpha(470, 100, dragging: true), 1)
    }

    test("纯函数窄带近边辉光判定器（28→4pt smoothstep、4pt 滞回、±8pt 平行段、关闭/锁定恒为 0、多接缝仅亮最近一条）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winRight = makeDisplay(key: "win-right", name: "Win Right", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winBottom = makeDisplay(key: "win-bottom", name: "Win Bottom", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)

        let rightSeam = SoftKvmResolvedSeam(
            localDisplay: macDisp, peerDisplay: winRight,
            localEdge: .right, localSeamStartPt: 200.0, localSeamEndPt: 1200.0,
            localIsAnchor: true, edgeOnAnchor: .right, offsetMm: 0, overlapLengthMm: 233
        )
        let bottomSeam = SoftKvmResolvedSeam(
            localDisplay: macDisp, peerDisplay: winBottom,
            localEdge: .bottom, localSeamStartPt: 2000.0, localSeamEndPt: 2560.0,
            localIsAnchor: true, edgeOnAnchor: .bottom, offsetMm: 0, overlapLengthMm: 130
        )
        let rightId = SoftKvmEdgeGlowEvaluator.seamId(for: rightSeam)
        let bottomId = SoftKvmEdgeGlowEvaluator.seamId(for: bottomSeam)

        // 1. 关闭态 / 锁定在被控端（isGlowAllowed == false）恒返回隐藏 alpha = 0
        let offState = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2558, y: 700), seams: [rightSeam], isGlowAllowed: false)
        try kvmExpectEqual(offState.isVisible, false)
        try kvmExpectEqual(offState.alpha, 0.0)

        // 2. smoothstep 曲线：dist=4 -> 1.0, dist=16 -> 0.5, dist=28 -> 0.0 (visible), dist=29(未激活) -> hidden
        let d4 = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2556, y: 700), seams: [rightSeam], isGlowAllowed: true)
        try kvmExpectEqual(d4.isVisible, true)
        try kvmExpectEqual(d4.seamId, rightId)
        try kvmExpectNear(d4.alpha, 1.0, tolerance: 1e-6)
        let reversed = SoftKvmResolvedSeam(
            localDisplay: winRight, peerDisplay: macDisp,
            localEdge: .left, localSeamStartPt: -350, localSeamEndPt: 1850,
            localIsAnchor: false, edgeOnAnchor: .right, offsetMm: 0, overlapLengthMm: 233
        )
        let preview = d4.previewPacket
        try kvmExpectEqual(preview.progress, 32768)
        let reflected = SoftKvmEdgeGlowState.mirrored(preview, on: [rightSeam, reversed])
        try kvmExpectEqual(reflected.seam, reversed)
        try kvmExpectNear(reflected.alpha, 0.57, tolerance: 1e-6)
        try kvmExpectNear(reflected.progress, 0.5, tolerance: 1.0 / 65535)
        try kvmExpectEqual(SoftKvmEdgeGlowState.mirrored(preview, on: [rightSeam]), .hidden)
        let wrongEdge = KvmEdgeGlowPacket(source: "mac-1", target: "win-right", edge: .bottom, alpha: 255, progress: 0)
        try kvmExpectEqual(SoftKvmEdgeGlowState.mirrored(wrongEdge, on: [reversed]), .hidden)
        let horizontal = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2140, y: 1438), seams: [bottomSeam], isGlowAllowed: true)
        try kvmExpectNear(horizontal.progress, 0.25, tolerance: 1e-6)

        let d16 = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2544, y: 700), seams: [rightSeam], isGlowAllowed: true)
        try kvmExpectEqual(d16.isVisible, true)
        try kvmExpectNear(d16.alpha, 0.5, tolerance: 1e-6)

        let d28 = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2532, y: 700), seams: [rightSeam], isGlowAllowed: true)
        try kvmExpectEqual(d28.isVisible, true)
        try kvmExpectNear(d28.alpha, 0.0, tolerance: 1e-6)

        // 3. 4pt 防抖滞回：未激活时 dist=30pt 不进入；已激活同一接缝时 dist=30pt/32pt 保持，32.5pt 离区隐藏
        let d30Fresh = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2530, y: 700), seams: [rightSeam], isGlowAllowed: true, activeSeamId: nil)
        try kvmExpectEqual(d30Fresh.isVisible, false)
        let d30Held = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2530, y: 700), seams: [rightSeam], isGlowAllowed: true, activeSeamId: rightId)
        try kvmExpectEqual(d30Held.isVisible, true)
        try kvmExpectEqual(d30Held.seamId, rightId)
        let d32Held = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2528, y: 700), seams: [rightSeam], isGlowAllowed: true, activeSeamId: rightId)
        try kvmExpectEqual(d32Held.isVisible, true)
        let d33Exit = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2527, y: 700), seams: [rightSeam], isGlowAllowed: true, activeSeamId: rightId)
        try kvmExpectEqual(d33Exit.isVisible, false)

        // 4. 平行重叠段 ±8pt 限制：[192..1208] 内亮，191 与 1209 不亮
        try kvmExpectEqual(SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2555, y: 192), seams: [rightSeam], isGlowAllowed: true).isVisible, true)
        try kvmExpectEqual(SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2555, y: 191), seams: [rightSeam], isGlowAllowed: true).isVisible, false)
        try kvmExpectEqual(SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2555, y: 1208), seams: [rightSeam], isGlowAllowed: true).isVisible, true)
        try kvmExpectEqual(SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2555, y: 1209), seams: [rightSeam], isGlowAllowed: true).isVisible, false)

        // 5. 多条接缝时仅返回垂直距离最近的一条（右下角同时靠近 rightSeam 和 bottomSeam）
        let rightFull = SoftKvmResolvedSeam(
            localDisplay: macDisp, peerDisplay: winRight,
            localEdge: .right, localSeamStartPt: 200.0, localSeamEndPt: 1440.0,
            localIsAnchor: true, edgeOnAnchor: .right, offsetMm: 0, overlapLengthMm: 280
        )
        // 距右边 6pt (x=2554)，距底边 18pt (y=1422) -> 仅亮 rightFull
        let closerRight = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2554, y: 1422), seams: [bottomSeam, rightFull], isGlowAllowed: true)
        try kvmExpectEqual(closerRight.seamId, rightId)
        // 距右边 20pt (x=2540)，距底边 5pt (y=1435) -> 仅亮 bottomSeam
        let closerBottom = SoftKvmEdgeGlowEvaluator.evaluate(cursor: CGPoint(x: 2540, y: 1435), seams: [rightFull, bottomSeam], isGlowAllowed: true)
        try kvmExpectEqual(closerBottom.seamId, bottomId)
    }

    test("全自动三档自适应回报率决策器、PeerRttStats 与 KvmMouseDeltaCoalescer 热更新位移守恒") {
        // 1. PeerRttTracker.stats & PeerLinkDiagnosticReport.rttStats 向后兼容
        var rtt = PeerRttTracker(capacity: 16, spikeThresholdMs: 25)
        try kvmExpectEqual(rtt.stats, .empty)
        for sample in [3, 4, 5, 4, 6, 5] {
            rtt.record(rttMs: sample)
        }
        try kvmExpectEqual(rtt.stats.sampleCount, 6)
        try kvmExpectEqual(rtt.stats.latestMs, 5)
        try kvmExpectEqual(rtt.stats.medianMs, 5)
        try kvmExpectEqual(rtt.stats.maxMs, 6)
        try kvmExpectEqual(rtt.stats.spikeCount, 0)

        let defaultReport = PeerLinkDiagnosticReport(
            transport: .wifi, activeInterfaceName: "en0", wifi: nil, rttSummary: rtt.diagnosticSummary, advisory: .none
        )
        try kvmExpectEqual(defaultReport.rttStats, .empty)
        let statsReport = PeerLinkDiagnosticReport(
            transport: .wifi, activeInterfaceName: "en0", wifi: nil, rttSummary: rtt.diagnosticSummary, rttStats: rtt.stats, advisory: .none
        )
        try kvmExpectEqual(statsReport.rttStats, rtt.stats)

        // 2. 双端有线 -> direct1000Hz (0.0ms)；未知对端但 link-local 直连同样 direct1000Hz
        var ctrl = KvmAdaptivePollingRateController()
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wired, peerTransport: .wired, nowMs: 1000))
        try kvmExpectEqual(ctrl.activeTier, .direct1000Hz)
        try kvmExpectEqual(ctrl.activeWindowMs, 0.0)

        ctrl.reset()
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wired, peerTransport: .unknown, isLinkLocal: true, nowMs: 1000))
        try kvmExpectEqual(ctrl.activeTier, .direct1000Hz)

        // 3. 无线起步（sampleCount < 6）保持 250Hz；达标（>=6, median<=6, max<=15, spikes==0, 5GHz, 无 AWDL, RSSI>=-72）慢升 500Hz
        ctrl.reset()
        let warmupStats = PeerRttStats(sampleCount: 5, latestMs: 4, medianMs: 4, maxMs: 6, spikeCount: 0)
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -60, rttStats: warmupStats, nowMs: 2000))
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)

        let cleanStats = PeerRttStats(sampleCount: 6, latestMs: 5, medianMs: 5, maxMs: 12, spikeCount: 0)
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -72, rttStats: cleanStats, nowMs: 3000))
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)
        try kvmExpectEqual(ctrl.activeWindowMs, 2.0)

        // 4. 活跃移动期常规降档（median > 10）挂起为 pendingTier，等 150ms 停顿间隙才切档；冷却 30s 内禁止升回 500Hz
        ctrl.recordMouseActivity(atMs: 10_000)
        let highMedianStats = PeerRttStats(sampleCount: 8, latestMs: 14, medianMs: 12, maxMs: 18, spikeCount: 0)
        let immediateApplied = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -60, rttStats: highMedianStats, nowMs: 10_050))
        try kvmExpectEqual(immediateApplied, false, "non-extreme downgrade during active mouse stroke must defer to pause")
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)
        try kvmExpectEqual(ctrl.pendingTier, .wifi250Hz)
        try kvmExpectEqual(ctrl.applyPendingIfIdle(nowMs: 10_149), nil, "149ms < 150ms pause threshold")
        try kvmExpectEqual(ctrl.applyPendingIfIdle(nowMs: 10_150), .wifi250Hz, "150ms pause applies pending tier")
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)
        try kvmExpectEqual(ctrl.pendingTier, nil)

        // 30s 冷却期内（10_050 + 29_999 = 40_049）即使 RTT 完美仍保持 250Hz
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -55, rttStats: cleanStats, nowMs: 40_049))
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)
        // 满 30s（40_050）恢复升档 500Hz
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -55, rttStats: cleanStats, nowMs: 40_050))
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)

        // 5. 物理层退化（2.4GHz / AWDL 冲突 / RSSI < -72）与 spikeCount >= 2 触发降档 250Hz，且会话边界可立即生效
        ctrl.recordMouseActivity(atMs: 50_000)
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wifi, isWifi24GHz: true, rttStats: cleanStats, nowMs: 50_020))
        try kvmExpectEqual(ctrl.pendingTier, .wifi250Hz)
        try kvmExpectEqual(ctrl.applyPendingOnSessionBoundary(), .wifi250Hz)
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)

        // AWDL & weak RSSI (< -72) 阻止升档
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wifi, hasAwdlConflict: true, wifiRssiDbm: -55, rttStats: cleanStats, nowMs: 90_000))
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wifi, wifiRssiDbm: -73, rttStats: cleanStats, nowMs: 130_000))
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)

        // 6. 极端止损即时切档（不等 150ms 停顿）：(a) latestMs >= 40；(b) 1s 内连续 3 次 send() >= 8.0ms
        ctrl.reset()
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -55, rttStats: cleanStats, nowMs: 1000))
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)
        ctrl.recordMouseActivity(atMs: 2000)
        let extremeSpikeStats = PeerRttStats(sampleCount: 8, latestMs: 42, medianMs: 5, maxMs: 42, spikeCount: 1)
        let droppedBySpike = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -55, rttStats: extremeSpikeStats, nowMs: 2010))
        try kvmExpectEqual(droppedBySpike, true, "latestMs >= 40 must downgrade immediately without waiting for mouse pause")
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)

        ctrl.reset()
        _ = ctrl.evaluate(input: KvmLinkPollingInput(localTransport: .wifi, peerTransport: .wired, wifiRssiDbm: -55, rttStats: cleanStats, nowMs: 1000))
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)
        ctrl.recordMouseActivity(atMs: 2000)
        // 连续 2 次慢发送 + 1 次快发送（重置连击）不会触发
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 9.0, nowMs: 2010), false)
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 8.5, nowMs: 2020), false)
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 1.2, nowMs: 2030), false)
        try kvmExpectEqual(ctrl.activeTier, .wifi500Hz)
        // 连续 3 次 >= 8.0ms 在 1s 窗口内 -> 立即快降 250Hz
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 8.0, nowMs: 2040), false)
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 10.0, nowMs: 2050), false)
        try kvmExpectEqual(ctrl.recordSendDuration(ms: 12.0, nowMs: 2060), true)
        try kvmExpectEqual(ctrl.activeTier, .wifi250Hz)

        // 7. KvmMouseDeltaCoalescer.setWindowMs 热更新：绝不清空 pendingDx/pendingDy 或丢弃 lastEmitMs，总位移 100% 守恒
        var coal = KvmMouseDeltaCoalescer(windowMs: 4.0)
        var totalInX: Int32 = 0
        var totalInY: Int32 = 0
        var totalOutX: Int32 = 0
        var totalOutY: Int32 = 0

        func feed(_ dx: Int32, _ dy: Int32, at t: Double) {
            totalInX += dx
            totalInY += dy
            if let out = coal.push(dx: dx, dy: dy, atMs: t) {
                totalOutX += out.dx
                totalOutY += out.dy
            }
        }

        feed(5, -2, at: 10.0) // emits immediately (lastEmitMs = 10.0)
        feed(3, 4, at: 11.0)  // pending (3, 4)
        try kvmExpectEqual(coal.pendingDx, 3)
        try kvmExpectEqual(coal.pendingDy, 4)
        try kvmExpectEqual(coal.lastEmitMs, 10.0)

        // 热切档 4.0 -> 2.0ms：pending 与 lastEmitMs 完整保留！
        coal.setWindowMs(2.0)
        try kvmExpectEqual(coal.pendingDx, 3)
        try kvmExpectEqual(coal.pendingDy, 4)
        try kvmExpectEqual(coal.lastEmitMs, 10.0)
        feed(2, 1, at: 12.0) // 12.0 - 10.0 == 2.0 -> emits accumulated (5, 5)
        try kvmExpectEqual(coal.hasPending, false)

        // 再攒一笔后热切档 2.0 -> 0.0ms（1000Hz 原生直通）
        feed(4, -3, at: 12.5) // pending (4, -3)
        coal.setWindowMs(0.0)
        try kvmExpectEqual(coal.pendingDx, 4)
        try kvmExpectEqual(coal.pendingDy, -3)
        feed(1, 2, at: 12.6) // emits (5, -1) immediately
        try kvmExpectEqual(coal.remainingDelayMs(atMs: 12.6), nil, "0ms direct passthrough leaves no pending delay")
        feed(7, -1, at: 12.7) // emits (7, -1) immediately
        try kvmExpectEqual(coal.remainingDelayMs(atMs: 12.7), nil)

        if let tail = coal.flush() {
            totalOutX += tail.dx
            totalOutY += tail.dy
        }
        try kvmExpectEqual(totalOutX, totalInX, "hot setWindowMs must conserve 100% of dx")
        try kvmExpectEqual(totalOutY, totalInY, "hot setWindowMs must conserve 100% of dy")
    }

    test("LocalSeamWarpEngine 门控精修：.armedLocal 不再静音本机接缝重映射，仅跨机边让位与 Crossed/Controlled 静音") {
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .locked), false)
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .blockedNoPeerDisplay), false)
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .armedLocal), false, "Toggle mode .armedLocal must NOT suppress local multi-display seam warp")
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .armedLocal, isHittingCrossDeviceSeam: true), true, "hitting cross-device seam must yield local warp")
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .crossedToPeer(sessionId: 1)), true)
        try kvmExpectEqual(LocalSeamWarpEngine.isSuppressed(by: .controlledByPeer(sessionId: 1)), true)
    }

    // MARK: - Symmetric KVM v2 (SYMMETRIC_KVM_SPEC §5.4 & §8.3 黄金向量与核心仲裁全量单测)

    test("Golden Vector 1: 0x35 KvmClockSync 12B帧头+25B负载逐字节对齐、0x01/0x02心跳扩展与校准数学期望") {
        let pong = PeerKvmClockSyncPacket.pong(
            t1MonoUs: 1_000_000_000,
            t2MonoUs: 1_500_000_220,
            t3MonoUs: 1_500_000_240
        )
        let payload = pong.encode()
        let expectedPayload = Data([
            0x01,
            0x00, 0x00, 0x00, 0x00, 0x3B, 0x9A, 0xCA, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x59, 0x68, 0x2F, 0xDC,
            0x00, 0x00, 0x00, 0x00, 0x59, 0x68, 0x2F, 0xF0,
        ])
        try kvmExpectEqual(payload.count, 25)
        try kvmExpectEqual(payload, expectedPayload, "0x35 25B payload must match Golden Vector 1 byte-for-byte")

        let wireFrame = try PeerPlaintextFrameCodec.encode(
            msgType: .kvmClockSync,
            flags: 0,
            streamId: 0,
            seqLow32: 42,
            payload: payload
        )
        let expectedHeader = Data([0x00, 0x00, 0x00, 0x19, 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2A])
        try kvmExpectEqual(wireFrame.count, 37)
        try kvmExpectEqual(Data(wireFrame.prefix(12)), expectedHeader, "0x35 12B header must match Golden Vector 1")
        try kvmExpectEqual(Data(wireFrame.dropFirst(12)), expectedPayload)

        let decodedPong = try PeerKvmClockSyncPacket.decode(payload)
        try kvmExpectEqual(decodedPong, pong)

        // Ping 往返与非法长度/类型拒绝
        let ping = PeerKvmClockSyncPacket.ping(t1MonoUs: 987_654_321)
        try kvmExpectEqual(try PeerKvmClockSyncPacket.decode(ping.encode()), ping)
        do {
            _ = try PeerKvmClockSyncPacket.decode(Data(repeating: 0, count: 24))
            throw SoftKvmTestError(description: "expected invalidLength for 24B 0x35 payload")
        } catch let err as PeerWireError {
            try kvmExpectEqual(err, .invalidLength(24))
        }

        // Golden Vector 1 校准数学期望：t4 = 1_000_000_460 -> rtt = 440, offset = +500_000_000, ε = 250
        var clock = PeerClockSync()
        try kvmExpectEqual(clock.isSynchronized, false)
        try kvmExpectEqual(clock.epsilonUs, 2_000, "bootstrap unsynchronized epsilon must be 2000us")
        let accepted = clock.recordPong(
            t1MonoUs: decodedPong.t1MonoUs,
            t2MonoUs: decodedPong.t2MonoUs,
            t3MonoUs: decodedPong.t3MonoUs,
            t4MonoUs: 1_000_000_460
        )
        try kvmExpectEqual(accepted, true)
        try kvmExpectEqual(clock.isSynchronized, true)
        try kvmExpectEqual(clock.minRttUs, 440)
        try kvmExpectEqual(clock.peerMinusLocalOffsetUs, 500_000_000)
        try kvmExpectEqual(clock.epsilonUs, 250)

        // 0x01/0x02 心跳 JSON 可选字段向后兼容
        let legacyHbJson = Data(#"{"tsMs":1700000000000,"echoTsMs":1699999999990}"#.utf8)
        let decodedLegacyHb = try JSONDecoder().decode(PeerHeartbeatPacket.self, from: legacyHbJson)
        try kvmExpectEqual(decodedLegacyHb.tsMs, 1_700_000_000_000)
        try kvmExpectEqual(decodedLegacyHb.kvmSymVer, nil)
        try kvmExpectEqual(decodedLegacyHb.t1MonoUs, nil)

        let v2Hb = PeerHeartbeatPacket(
            tsMs: 1_700_000_000_100,
            echoTsMs: 1_700_000_000_090,
            kvmSymVer: 2,
            t1MonoUs: 1_000_000_000,
            t2MonoUs: 1_500_000_220,
            t3MonoUs: 1_500_000_240
        )
        let decodedV2Hb = try JSONDecoder().decode(PeerHeartbeatPacket.self, from: try JSONEncoder().encode(v2Hb))
        try kvmExpectEqual(decodedV2Hb, v2Hb)
    }

    test("Golden Vector 2: 0x32 KvmInputBatch v2 (60B 含时标与租约尾部) 逐字节对齐与 v1 (8+12N) 严格兼容") {
        let trailer = KvmInputTimingTrailer(
            baseUnifiedTsUs: 2_400_500_000,
            leaseStartUnifiedTsUs: 2_400_500_000,
            firstSourceSeq: 1024,
            relOffsetUs: [0, 350]
        )
        let batch = KvmInputBatch(
            sessionId: 0x0001_0007,
            flags: [.swapCmdCtrl, .crossingArmedOnRemote, .hasTimingTrailer, .motionLeaseClaim, .senderClockSynced],
            events: [
                .mouseMove(dx: 12, dy: -5),
                .key(hidUsage: 0x0004, isDown: true),
            ],
            timingTrailer: trailer
        )
        try kvmExpectEqual(batch.flags.rawValue, 0x003E)

        let encodedPayload = try KvmInputBatchCodec.encode(batch)
        let expectedPayload = Data([
            // BatchHdr (8B)
            0x00, 0x01, 0x00, 0x07, 0x00, 0x02, 0x00, 0x3E,
            // Event 0 (12B): MouseMoveRelative dx=+12, dy=-5
            0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0xFF, 0xFF, 0xFF, 0xFB,
            // Event 1 (12B): KeyEvent Down 'a' (0x0004)
            0x04, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            // Trailer (28B): baseUnifiedTsUs, leaseStartUnifiedTsUs, firstSourceSeq, relOffsetUs[0..1]
            0x00, 0x00, 0x00, 0x00, 0x8F, 0x14, 0xB9, 0x20,
            0x00, 0x00, 0x00, 0x00, 0x8F, 0x14, 0xB9, 0x20,
            0x00, 0x00, 0x04, 0x00,
            0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x5E,
        ])
        try kvmExpectEqual(encodedPayload.count, 60)
        try kvmExpectEqual(encodedPayload, expectedPayload, "0x32 v2 60B payload must match Golden Vector 2 byte-for-byte")

        let wireFrame = try PeerPlaintextFrameCodec.encode(
            msgType: .kvmInputBatch,
            flags: 0,
            streamId: 0,
            seqLow32: 108,
            payload: encodedPayload
        )
        let expectedHeader = Data([0x00, 0x00, 0x00, 0x3C, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6C])
        try kvmExpectEqual(Data(wireFrame.prefix(12)), expectedHeader, "0x32 v2 12B header must match Golden Vector 2")

        let decoded = try KvmInputBatchCodec.decode(expectedPayload)
        try kvmExpectEqual(decoded, batch)
        try kvmExpectEqual(decoded.events[0].valX, 12)
        try kvmExpectEqual(decoded.events[0].valY, -5)
        try kvmExpectEqual(decoded.events[1].code, 0x0004)
        try kvmExpectEqual(decoded.events[1].isKeyDown, true)
        try kvmExpectEqual(decoded.timingTrailer?.eventUnifiedTsUs(at: 0), 2_400_500_000)
        try kvmExpectEqual(decoded.timingTrailer?.eventSourceSeq(at: 0), 1024)
        try kvmExpectEqual(decoded.timingTrailer?.eventUnifiedTsUs(at: 1), 2_400_500_350)
        try kvmExpectEqual(decoded.timingTrailer?.eventSourceSeq(at: 1), 1025)

        // v1 (0x0008 == 0) 严格 8 + 12N 兼容 + 错长拒绝
        let v1Batch = KvmInputBatch(sessionId: 9, flags: [.swapCmdCtrl], events: [.mouseMove(dx: 3, dy: -4)])
        let v1Data = try KvmInputBatchCodec.encode(v1Batch)
        try kvmExpectEqual(v1Data.count, 20)
        let v1Decoded = try KvmInputBatchCodec.decode(v1Data)
        try kvmExpectEqual(v1Decoded.timingTrailer, nil)
        try kvmExpectEqual(v1Decoded, v1Batch)

        // 带 0x0008 但截断尾部的畸形帧必须抛出 lengthMismatch
        var truncatedV2 = expectedPayload
        truncatedV2.removeLast(4)
        do {
            _ = try KvmInputBatchCodec.decode(truncatedV2)
            throw SoftKvmTestError(description: "expected lengthMismatch for truncated v2 batch")
        } catch let err as KvmCodecError {
            try kvmExpectEqual(err, .lengthMismatch(expected: 60, actual: 56))
        }
    }

    test("Golden Vector 3: 0x34 KvmControlSync 对称合体开启 JSON 与 Mac 一步切入 PooledRemoteFocus 收敛") {
        let gv3Json = Data("""
        {
          "sessionId": 19,
          "action": "crossing_mode_sync",
          "targetDisplayKey": "",
          "crossingActive": true,
          "cursorLockedOnPeer": false,
          "reason": "toggle_on",
          "epochMs": 1766047512340,
          "pollingHz": 1000,
          "kvmSymVer": 2,
          "writerHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455",
          "initiatorHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455",
          "activeFocusHostId": "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        }
        """.utf8)
        let decoded = try JSONDecoder().decode(KvmControlSyncPayload.self, from: gv3Json)
        try kvmExpectEqual(decoded.sessionId, 19)
        try kvmExpectEqual(decoded.action, KvmControlSyncPayload.actionCrossingModeSync)
        try kvmExpectEqual(decoded.crossingActive, true)
        try kvmExpectEqual(decoded.cursorLockedOnPeer, false)
        try kvmExpectEqual(decoded.reason, "toggle_on")
        try kvmExpectEqual(decoded.epochMs, 1_766_047_512_340)
        try kvmExpectEqual(decoded.pollingHz, 1000)
        try kvmExpectEqual(decoded.kvmSymVer, 2)
        try kvmExpectEqual(decoded.writerHostId, "b8c4e1a0-72f1-4d9a-9c10-001122334455")
        try kvmExpectEqual(decoded.initiatorHostId, "b8c4e1a0-72f1-4d9a-9c10-001122334455")
        try kvmExpectEqual(decoded.activeFocusHostId, "b8c4e1a0-72f1-4d9a-9c10-001122334455")

        // 0x34 motion_lease_sync + 0x30/0x31 v2 可选字段往返编解码
        let leaseSync = KvmControlSyncPayload(
            sessionId: 19,
            action: KvmControlSyncPayload.actionMotionLeaseSync,
            targetDisplayKey: "",
            kvmSymVer: 2,
            leaseOwnerHostId: "a1111111-1111-4111-8111-111111111111",
            leaseStartUnifiedTsUs: 2_400_500_000
        )
        try kvmExpectEqual(try JSONDecoder().decode(KvmControlSyncPayload.self, from: try JSONEncoder().encode(leaseSync)), leaseSync)

        let v2Enter = KvmCrossEnterPayload(
            sessionId: 20, fromHostId: "a111", targetDisplayKey: "win-1",
            entryX: 6.0, entryY: 500.0, swapCmdCtrl: true, tsMs: 1_766_047_512_500,
            unifiedTsUs: 2_400_500_000, leaseOwnerHostId: "a111", heldButtonsMask: 0x01
        )
        try kvmExpectEqual(try JSONDecoder().decode(KvmCrossEnterPayload.self, from: try JSONEncoder().encode(v2Enter)), v2Enter)

        // 收敛断言：Mac (a111...) 在 Locked 收到 Win (b8c4...) 的 Golden Vector 3 -> 立即一步切入 PooledRemoteFocus 并隐藏停泊光标！
        let macId = "a1111111-1111-4111-8111-111111111111"
        let winId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: winId, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: macId, peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var macSM = SoftKvmStateMachine()
        let savedCursor = CGPoint(x: 912, y: 640)
        let fx = macSM.handleIncomingControlSync(decoded, context: macCtx, nowMs: 1_766_047_512_345, localCursor: savedCursor)
        try kvmExpectEqual(macSM.state, .pooledRemoteFocus(sessionId: 19))
        try kvmExpectEqual(macSM.ledger.poolMode, .pooledOpen)
        try kvmExpectEqual(macSM.ledger.activeFocusHostId, winId)
        try kvmExpectEqual(macSM.ledger.initiatorHostId, winId)
        try kvmExpectEqual(macSM.ledger.preParkCursorPoint, savedCursor)
        try kvmExpect(fx.contains(.captureLocalInput(anchorCenter: savedCursor)), "Mac must immediately hide and park cursor on peer Toggle ON")
        try kvmExpect(fx.contains(.notifyCrossingModeChanged(active: true, cursorLockedOnPeer: false, reason: "toggle_on")))
    }

    test("PeerClockSync 16 样本最低 RTT 滤波、三档 ε (100/1600/20000us)、异构/同构基准轴与单调时钟桥") {
        // 1. 16 样本环形窗 + 随机正向排队尖峰 (+500..+18000us) -> 精确锁定最小 RTT 样本
        var sync = PeerClockSync()
        let trueOffset: Int64 = -123_456_789
        let syntheticSpikes: [(rtt: Int64, extraSkew: Int64)] = [
            (8_400, 3_200), (4_200, 1_100), (15_000, 6_000), (2_400, 400),
            (18_000, -7_500), (1_800, 200), (6_000, 1_800), (700, 15),   // index 7: min rtt = 700
            (9_500, -2_000), (1_100, 90), (5_500, 900), (12_000, 4_000),
            (3_300, -500), (900, 40), (7_100, 1_500), (1_400, -100),
        ]
        var baseT1: Int64 = 10_000_000
        for item in syntheticSpikes {
            let t1 = baseT1
            let half = item.rtt / 2
            let t2 = t1 + half + trueOffset + item.extraSkew
            let t3 = t2 + 20
            let t4 = t1 + item.rtt + 20
            let ok = sync.recordPong(t1MonoUs: t1, t2MonoUs: t2, t3MonoUs: t3, t4MonoUs: t4)
            try kvmExpectEqual(ok, true)
            baseT1 += 25_000
        }
        try kvmExpectEqual(sync.sampleCount, 16)
        try kvmExpectEqual(sync.minRttUs, 700)
        try kvmExpectEqual(sync.peerMinusLocalOffsetUs, trueOffset + 15)
        try kvmExpectEqual(sync.epsilonUs, 350) // floor(700 / 2) = 350

        // 同最小 RTT 取最新到达样本
        let newestT1: Int64 = baseT1
        let okTie = sync.recordPong(
            t1MonoUs: newestT1,
            t2MonoUs: newestT1 + 350 + trueOffset + 2,
            t3MonoUs: newestT1 + 370 + trueOffset + 2,
            t4MonoUs: newestT1 + 720
        )
        try kvmExpectEqual(okTie, true)
        try kvmExpectEqual(sync.minRttUs, 700)
        try kvmExpectEqual(sync.peerMinusLocalOffsetUs, trueOffset + 2, "tie on minRtt must pick newest sample")

        // 非法样本过滤：rtt < 0 / dwell < 0 / rtt > 200_000（窗非空）；窗空时允许 <= 500_000
        try kvmExpectEqual(sync.recordPong(t1MonoUs: 1000, t2MonoUs: 2000, t3MonoUs: 1990, t4MonoUs: 1500), false, "t3 < t2 must drop")
        try kvmExpectEqual(sync.recordPong(t1MonoUs: 1000, t2MonoUs: 2000, t3MonoUs: 2600, t4MonoUs: 1500), false, "negative rtt must drop")
        try kvmExpectEqual(sync.recordPong(t1MonoUs: 1000, t2MonoUs: 1000, t3MonoUs: 1010, t4MonoUs: 201_011), false, "rtt > 200ms on non-empty window must drop")

        var cold = PeerClockSync()
        try kvmExpectEqual(cold.recordPong(t1MonoUs: 1000, t2MonoUs: 200_000, t3MonoUs: 200_010, t4MonoUs: 401_010), true, "bootstrap allows rtt <= 500ms")
        try kvmExpectEqual(cold.minRttUs, 400_000)
        try kvmExpectEqual(cold.epsilonUs, 4_000)

        // 2. 三档 ε 断言：100us -> 250, 1600us -> 800, 20_000us -> 4000
        for (rtt, expectedEps) in [(Int64(100), Int64(250)), (Int64(1_600), Int64(800)), (Int64(20_000), Int64(4_000))] {
            var c = PeerClockSync()
            _ = c.recordPong(t1MonoUs: 1_000_000, t2MonoUs: 1_000_000 + rtt / 2, t3MonoUs: 1_000_010 + rtt / 2, t4MonoUs: 1_000_010 + rtt)
            try kvmExpectEqual(c.minRttUs, rtt)
            try kvmExpectEqual(c.epsilonUs, expectedEps)
        }

        // 3. 权威统一时间轴映射：异构固定 Mac 为基准轴；同构小写 hostId 字典序较小为基准轴
        var winClock = PeerClockSync()
        _ = winClock.recordPong(t1MonoUs: 1_000_000, t2MonoUs: 6_000_200, t3MonoUs: 6_000_210, t4MonoUs: 1_000_410) // peer(Mac) - local(Win) = +5_000_000
        try kvmExpectEqual(winClock.peerMinusLocalOffsetUs, 5_000_000)
        // Win -> unified (Mac axis): local + 5_000_000
        try kvmExpectEqual(winClock.localToUnifiedUs(2_000_000, localOs: "windows", peerOs: "macos", localHostId: "aaa-win", peerHostId: "zzz-mac"), 7_000_000)
        // Mac -> unified (Mac axis): local + 0
        try kvmExpectEqual(winClock.localToUnifiedUs(7_000_000, localOs: "macos", peerOs: "windows", localHostId: "zzz-mac", peerHostId: "aaa-win"), 7_000_000)
        // 同构 Mac <-> Mac：小写 hostId 较小者为基准轴
        try kvmExpectEqual(winClock.localToUnifiedUs(2_000_000, localOs: "macos", peerOs: "macos", localHostId: "AAA-MAC", peerHostId: "bbb-mac"), 2_000_000)
        try kvmExpectEqual(winClock.localToUnifiedUs(2_000_000, localOs: "macos", peerOs: "macos", localHostId: "BBB-MAC", peerHostId: "aaa-mac"), 7_000_000)

        // 4. monotonicNowUs() 单调非减与 cgEventTimestampToMonoUs 钳位 [now - 50_000, now]
        let m1 = PeerClockSync.monotonicNowUs()
        let m2 = PeerClockSync.monotonicNowUs()
        try kvmExpect(m2 >= m1 && m1 > 0)
        let clampedOld = PeerClockSync.cgEventTimestampToMonoUs(100_000_000, contNowNs: 5_000_000_000, absNowNs: 4_000_000_000, nowMonoUs: 5_000_000)
        try kvmExpectEqual(clampedOld, 4_950_000, "old CGEvent timestamp must clamp to now - 50ms")
        let clampedFuture = PeerClockSync.cgEventTimestampToMonoUs(4_900_000_000, contNowNs: 5_000_000_000, absNowNs: 4_000_000_000, nowMonoUs: 5_000_000)
        try kvmExpectEqual(clampedFuture, 5_000_000, "future CGEvent timestamp must clamp to now")
        let exactBridge = PeerClockSync.cgEventTimestampToMonoUs(3_995_000_000, contNowNs: 5_000_000_000, absNowNs: 4_000_000_000, nowMonoUs: 5_000_000)
        try kvmExpectEqual(exactBridge, 4_995_000, "5ms-ago CGEvent timestamp must bridge exact cont-abs delta")
    }

    test("UnifiedEventPrecedence 异构 Mac-First 边界、同构小写 hostId 决胜与 500 组随机序列三元组严格全序等价性") {
        let eps: Int64 = 300
        // 1. 异构 Mac <-> Win：0, +ε, -ε 全部 Mac 优先；t_Win = t_Mac - (ε + 1) 时 Win 严格优先
        for delta in [Int64(0), eps, -eps] {
            let tMac: Int64 = 10_000 + delta
            let tWin: Int64 = 10_000
            let cmp = UnifiedEventPrecedence.compare(
                tsA: tMac, osA: "macos", hostIdA: "zzz-mac", seqA: 5,
                tsB: tWin, osB: "windows", hostIdB: "aaa-win", seqB: 1,
                epsilonUs: eps
            )
            try kvmExpectEqual(cmp, .orderedAscending, "heterogeneous delta=\(delta) within ±ε must favor Mac")
            let kMac = UnifiedEventPrecedence.sortKey(unifiedTsUs: tMac, isPriorityHost: true, sourceSeq: 5, epsilonUs: eps)
            let kWin = UnifiedEventPrecedence.sortKey(unifiedTsUs: tWin, isPriorityHost: false, sourceSeq: 1, epsilonUs: eps)
            try kvmExpect(UnifiedEventPrecedence.isSortKeyLess(kMac, kWin), "sortKey must match Mac-First at delta=\(delta)")
        }

        // t_Win = t_Mac - (ε + 1) -> Win strictly precedes Mac!
        let cmpWinEarlier = UnifiedEventPrecedence.compare(
            tsA: 10_000, osA: "macos", hostIdA: "zzz-mac", seqA: 1,
            tsB: 10_000 - (eps + 1), osB: "windows", hostIdB: "aaa-win", seqB: 9,
            epsilonUs: eps
        )
        try kvmExpectEqual(cmpWinEarlier, .orderedDescending, "t_Win = t_Mac - (ε+1) must strictly favor Win")
        let kMacLate = UnifiedEventPrecedence.sortKey(unifiedTsUs: 10_000, isPriorityHost: true, sourceSeq: 1, epsilonUs: eps)
        let kWinEarly = UnifiedEventPrecedence.sortKey(unifiedTsUs: 10_000 - (eps + 1), isPriorityHost: false, sourceSeq: 9, epsilonUs: eps)
        try kvmExpect(UnifiedEventPrecedence.isSortKeyLess(kWinEarly, kMacLate))

        // 2. 同构 Mac <-> Mac 与 Win <-> Win：<= ε 内按归一化小写 hostId 字典序决胜
        try kvmExpectEqual(
            UnifiedEventPrecedence.compare(
                tsA: 5_200, osA: "macos", hostIdA: "AAA-MAC", seqA: 2,
                tsB: 5_000, osB: "macos", hostIdB: "bbb-mac", seqB: 1,
                epsilonUs: eps
            ),
            .orderedAscending
        )
        try kvmExpectEqual(
            UnifiedEventPrecedence.compare(
                tsA: 5_200, osA: "windows", hostIdA: "win-z", seqA: 1,
                tsB: 5_000, osB: "windows", hostIdB: "WIN-A", seqB: 2,
                epsilonUs: eps
            ),
            .orderedDescending
        )

        // 3. 500 组确定性伪随机双源交错事件序列：验证三元组严格全序（反自反/反对称/传递性）、与 compare 100% 等价及单源保序
        var prng: UInt64 = 0x5EED_CAFE_1234_5678
        func nextRand() -> UInt64 {
            prng = prng &* 6364136223846793005 &+ 1442695040888963407
            return prng
        }
        struct TestEv {
            let isMac: Bool
            let ts: Int64
            let seq: UInt32
            let key: (effectiveTsUs: Int64, prioRank: UInt8, seq: UInt32)
        }
        for round in 0..<500 {
            let testEps = Int64(250 + (nextRand() % 3_751))
            var macTs: Int64 = 1_000_000
            var winTs: Int64 = 1_000_000
            var macSeq: UInt32 = 1
            var winSeq: UInt32 = 1
            var events: [TestEv] = []
            events.reserveCapacity(16)
            for _ in 0..<16 {
                let isMac = (nextRand() & 1) == 0
                let step = Int64(nextRand() % 1_200)
                if isMac {
                    macTs += step
                    let k = UnifiedEventPrecedence.sortKey(unifiedTsUs: macTs, isPriorityHost: true, sourceSeq: macSeq, epsilonUs: testEps)
                    events.append(TestEv(isMac: true, ts: macTs, seq: macSeq, key: k))
                    macSeq += 1
                } else {
                    winTs += step
                    let k = UnifiedEventPrecedence.sortKey(unifiedTsUs: winTs, isPriorityHost: false, sourceSeq: winSeq, epsilonUs: testEps)
                    events.append(TestEv(isMac: false, ts: winTs, seq: winSeq, key: k))
                    winSeq += 1
                }
            }
            let sorted = events.sorted { UnifiedEventPrecedence.isSortKeyLess($0.key, $1.key) }

            // 验证单源严格保序
            var lastMacSeq: UInt32 = 0
            var lastWinSeq: UInt32 = 0
            for e in sorted {
                if e.isMac {
                    try kvmExpect(e.seq > lastMacSeq, "round \(round): Mac per-source seq must strictly increase")
                    lastMacSeq = e.seq
                } else {
                    try kvmExpect(e.seq > lastWinSeq, "round \(round): Win per-source seq must strictly increase")
                    lastWinSeq = e.seq
                }
            }

            // 验证排序后任意相邻及跨越对满足反自反、反对称、传递性，且与 compare() 100% 等价
            for i in 0..<sorted.count {
                try kvmExpect(!UnifiedEventPrecedence.isSortKeyLess(sorted[i].key, sorted[i].key), "irreflexivity")
                for j in (i + 1)..<sorted.count {
                    let a = sorted[i]
                    let b = sorted[j]
                    try kvmExpect(UnifiedEventPrecedence.isSortKeyLess(a.key, b.key), "transitivity/strict total order")
                    try kvmExpect(!UnifiedEventPrecedence.isSortKeyLess(b.key, a.key), "antisymmetry")
                    let pairCmp = UnifiedEventPrecedence.compare(
                        tsA: a.ts, osA: a.isMac ? "macos" : "windows", hostIdA: a.isMac ? "mac" : "win", seqA: a.seq,
                        tsB: b.ts, osB: b.isMac ? "macos" : "windows", hostIdB: b.isMac ? "mac" : "win", seqB: b.seq,
                        epsilonUs: testEps
                    )
                    try kvmExpectEqual(pairCmp, .orderedAscending, "round \(round): sortKey order must be 100% equivalent to pairwise compare")
                }
            }
        }
    }

    test("MotionLeaseArbiter 静止 0ms 获锁、飞行 RTT 窗内 Mac 抢占清理乐观键、<150ms 互斥与 2000ms 拖拽永不过期") {
        var arbiter = MotionLeaseArbiter()
        let eps: Int64 = 300
        let raceWin: Int64 = 10_000

        // 1. 静止态 Win 鼠 0ms 乐观获锁并按住左键 (buttonsMask = 0x01)
        let d1 = arbiter.tryAcquireOrContinue(
            candidateHostId: "WIN", candidateOs: "windows",
            otherHostId: "MAC", otherOs: "macos",
            eventUnifiedTsUs: 1_000, nowMonoUs: 50_000,
            buttonsMaskAfter: 0x01, isPhysicalAction: true,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        try kvmExpectEqual(d1, .granted(isNewLease: true, preemptedHostId: nil, buttonsToReleaseForPreempted: 0))
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: 50_000), "WIN")

        // 2. 2ms 后 (52_000, 在 10ms 飞行 RTT 抢占窗内) 收到 Mac 起动包 t_Mac = 1_150 (|1150-1000| = 150 <= ε=300)
        //    -> Mac 无感抢占并触发 Win 乐观左键 (0x01) 清理！
        let d2 = arbiter.tryAcquireOrContinue(
            candidateHostId: "MAC", candidateOs: "macos",
            otherHostId: "WIN", otherOs: "windows",
            eventUnifiedTsUs: 1_150, nowMonoUs: 52_000,
            buttonsMaskAfter: 0x00, isPhysicalAction: true,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        try kvmExpectEqual(d2, .granted(isNewLease: true, preemptedHostId: "WIN", buttonsToReleaseForPreempted: 0x01))
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: 52_000), "MAC")

        // 3. Mac 持续每 100ms (< 150ms) 移动，期间 Win 鼠的移动/点击/滚轮 100% 返回 .swallowIgnore
        for step in 1...5 {
            let tMac = Int64(52_000 + step * 100_000)
            let cont = arbiter.tryAcquireOrContinue(
                candidateHostId: "MAC", candidateOs: "macos",
                otherHostId: "WIN", otherOs: "windows",
                eventUnifiedTsUs: tMac, nowMonoUs: tMac,
                buttonsMaskAfter: 0x00, isPhysicalAction: true,
                epsilonUs: eps, raceWindowUs: raceWin
            )
            try kvmExpect(cont.isGranted)

            let winBlocked = arbiter.tryAcquireOrContinue(
                candidateHostId: "WIN", candidateOs: "windows",
                otherHostId: "MAC", otherOs: "macos",
                eventUnifiedTsUs: tMac + 20_000, nowMonoUs: tMac + 20_000,
                buttonsMaskAfter: 0x01, isPhysicalAction: true,
                epsilonUs: eps, raceWindowUs: raceWin
            )
            try kvmExpect(winBlocked.isSwallowed, "non-holder mouse must be 100% swallowed during active <150ms motion")
        }

        // 4. 拖拽保锁：Mac 按住左键 (mask=0x01) 并静止停顿 2000ms (> 150ms) -> 租约绝不到期，Win 鼠仍被 100% 吞掉
        let dragStartMono: Int64 = 1_000_000
        _ = arbiter.tryAcquireOrContinue(
            candidateHostId: "MAC", candidateOs: "macos",
            otherHostId: "WIN", otherOs: "windows",
            eventUnifiedTsUs: dragStartMono, nowMonoUs: dragStartMono,
            buttonsMaskAfter: 0x01, isPhysicalAction: true,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        let duringLongDrag = dragStartMono + 2_000_000
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: duringLongDrag), "MAC", "held button must keep lease alive indefinitely")
        let winBlockedDuringDrag = arbiter.tryAcquireOrContinue(
            candidateHostId: "WIN", candidateOs: "windows",
            otherHostId: "MAC", otherOs: "macos",
            eventUnifiedTsUs: duringLongDrag, nowMonoUs: duringLongDrag,
            buttonsMaskAfter: 0x00, isPhysicalAction: true,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        try kvmExpect(winBlockedDuringDrag.isSwallowed)

        // 5. 松开左键 (mask=0x00)，静默 149ms 仍保持持锁，满 150ms 后 Win 鼠首帧 0ms 无缝接棒！
        _ = arbiter.tryAcquireOrContinue(
            candidateHostId: "MAC", candidateOs: "macos",
            otherHostId: "WIN", otherOs: "windows",
            eventUnifiedTsUs: duringLongDrag, nowMonoUs: duringLongDrag,
            buttonsMaskAfter: 0x00, isPhysicalAction: false,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: duringLongDrag + 149_999), "MAC")
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: duringLongDrag + 150_000), nil)

        let winTakeover = arbiter.tryAcquireOrContinue(
            candidateHostId: "WIN", candidateOs: "windows",
            otherHostId: "MAC", otherOs: "macos",
            eventUnifiedTsUs: duringLongDrag + 150_000, nowMonoUs: duringLongDrag + 150_000,
            buttonsMaskAfter: 0x00, isPhysicalAction: true,
            epsilonUs: eps, raceWindowUs: raceWin
        )
        try kvmExpectEqual(winTakeover, .granted(isNewLease: true, preemptedHostId: nil, buttonsToReleaseForPreempted: 0))
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: duringLongDrag + 150_000), "WIN")

        // 6. 跨屏显式继承 inheritLease 与 reset()
        arbiter.inheritLease(holderHostId: "WIN", holderOs: "windows", leaseStartUnifiedTsUs: 9_000_000, nowMonoUs: 9_000_000, heldButtonsMask: 0x01)
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: 15_000_000), "WIN")
        arbiter.reset()
        try kvmExpectEqual(arbiter.activeHolder(atMonoUs: 15_000_000), nil)
    }

    test("UnifiedKeyMergeQueue & PerSourceKeyTracker: 单盘 0ms 直通、双盘微滑窗定序、水位冲刷、跨盘修饰键 OR-Gate 与分源 Sweep") {
        // 1. 动态 Δ_hold 预算断言：400us -> 2000us, 3000us -> 3000us, 20000us -> 8000us
        try kvmExpectEqual(UnifiedKeyMergeQueue.holdWindowUs(minRttUs: 400), 2_000)
        try kvmExpectEqual(UnifiedKeyMergeQueue.holdWindowUs(minRttUs: 3_000), 3_000)
        try kvmExpectEqual(UnifiedKeyMergeQueue.holdWindowUs(minRttUs: 20_000), 8_000)

        var queue = UnifiedKeyMergeQueue()
        let eps: Int64 = 300
        let rtt: Int64 = 1_000 // Δ_hold = 2_000us

        // 2. 单盘快径：本机独自敲击 -> 0ms directPassthrough
        let fast1 = queue.enqueue(
            source: .local, hidUsage: 0x04, isDown: true,
            unifiedTsUs: 1_000_000, sourceSeq: 1, isPriorityHost: true,
            nowMonoUs: 1_000_000, epsilonUs: eps, minRttUs: rtt
        )
        guard case .directPassthrough(let p1) = fast1 else {
            throw SoftKvmTestError(description: "single-keyboard first press must take 0ms directPassthrough")
        }
        try kvmExpectEqual(p1.hidUsage, 0x04)
        try kvmExpect(queue.isEmpty)

        // 间隔 > 500ms (600_000us) 后远端独自敲击 -> 同样 0ms directPassthrough！
        let fast2 = queue.enqueue(
            source: .remote, hidUsage: 0x05, isDown: true,
            unifiedTsUs: 1_600_001, sourceSeq: 1, isPriorityHost: false,
            nowMonoUs: 1_600_001, epsilonUs: eps, minRttUs: rtt
        )
        guard case .directPassthrough(let p2) = fast2 else {
            throw SoftKvmTestError(description: "remote key >500ms after local must take 0ms directPassthrough")
        }
        try kvmExpectEqual(p2.hidUsage, 0x05)

        // 3. 双盘 500ms 共现微滑窗定序：
        //    先到达远端 Win 按键 'b' (0x05, t=2_000_000)，100us 后到达本机 Mac 按键 'a' (0x04, t=2_000_200, 落在 ε=300 内!)
        //    -> 必须排为 Mac 'a' 在前，Win 'b' 在后！
        let co1 = queue.enqueue(
            source: .local, hidUsage: 0x06, isDown: true, // 'c' at 1_700_000 (within 500ms of remote 1_600_001)
            unifiedTsUs: 1_700_000, sourceSeq: 2, isPriorityHost: true,
            nowMonoUs: 1_700_000, epsilonUs: eps, minRttUs: rtt
        )
        guard case .buffered = co1 else {
            throw SoftKvmTestError(description: "co-active local key within 500ms must enter merge queue")
        }
        _ = queue.drainReady(nowMonoUs: 1_703_000, minRttUs: rtt) // flush 'c'

        let winB = queue.enqueue(
            source: .remote, hidUsage: 0x05, isDown: true,
            unifiedTsUs: 2_000_000, sourceSeq: 2, isPriorityHost: false,
            nowMonoUs: 2_000_000, epsilonUs: eps, minRttUs: rtt
        )
        guard case .buffered(let ready0) = winB, ready0.isEmpty else {
            throw SoftKvmTestError(description: "Win 'b' should wait in micro-window")
        }
        let macA = queue.enqueue(
            source: .local, hidUsage: 0x04, isDown: true,
            unifiedTsUs: 2_000_200, sourceSeq: 3, isPriorityHost: true,
            nowMonoUs: 2_000_100, epsilonUs: eps, minRttUs: rtt
        )
        // 注意：Mac 'a' 的 sortKey=(1_999_900, 0, 3) < Win 'b' 水位 (2_000_000, 1, 2) -> 对立源水位超越提前 0 等待冲刷出 Mac 'a'！
        guard case .buffered(let earlyFlushed) = macA else {
            throw SoftKvmTestError(description: "expected buffered result on Mac 'a'")
        }
        try kvmExpectEqual(earlyFlushed.map(\.hidUsage), [0x04], "opposite-source watermark overtake must flush Mac 'a' immediately ahead of Win 'b'")

        // 到期 Δ_hold=2000us 后冲刷出 Win 'b'
        try kvmExpect(queue.drainReady(nowMonoUs: 2_001_999, minRttUs: rtt).isEmpty)
        let expiredFlushed = queue.drainReady(nowMonoUs: 2_002_000, minRttUs: rtt)
        try kvmExpectEqual(expiredFlushed.map(\.hidUsage), [0x05])

        // 4. PerSourceKeyTracker 跨盘修饰键 OR-Gate 并集与分源/全量 Sweep
        var tracker = PerSourceKeyTracker()
        // 盘 A 按住 LeftShift -> 发射 OS Down(Shift)
        let s1 = tracker.onKey(source: .local, hidUsage: HidKeyMap.Usage.leftShift, isDown: true)
        try kvmExpectEqual(s1.shouldEmitOsEvent, true)
        try kvmExpectEqual(s1.emitIsDown, true)
        try kvmExpectEqual(s1.unionModifiers, [HidKeyMap.Usage.leftShift])

        // 盘 B 敲 'a' -> unionModifiers 仍含 LeftShift，可合成大写 'A'
        let s2 = tracker.onKey(source: .remote, hidUsage: 0x04, isDown: true)
        try kvmExpectEqual(s2.shouldEmitOsEvent, true)
        try kvmExpectEqual(s2.unionModifiers, [HidKeyMap.Usage.leftShift])

        // 盘 B 也按住 LeftShift -> OR-Gate 抑制重复 OS Shift Down！
        let s3 = tracker.onKey(source: .remote, hidUsage: HidKeyMap.Usage.leftShift, isDown: true)
        try kvmExpectEqual(s3.shouldEmitOsEvent, false, "second keyboard pressing same modifier must not emit duplicate OS Down")

        // 盘 A 先松开 LeftShift -> 盘 B 仍按住，绝不发 OS Shift Up！
        let s4 = tracker.onKey(source: .local, hidUsage: HidKeyMap.Usage.leftShift, isDown: false)
        try kvmExpectEqual(s4.shouldEmitOsEvent, false, "releasing modifier on one keyboard while other holds it must NOT emit OS Up")
        try kvmExpectEqual(s4.unionModifiers, [HidKeyMap.Usage.leftShift])

        // 盘 B 也松开 LeftShift -> 此时双盘均已松开，发出唯一一次 OS Shift Up！
        let s5 = tracker.onKey(source: .remote, hidUsage: HidKeyMap.Usage.leftShift, isDown: false)
        try kvmExpectEqual(s5.shouldEmitOsEvent, true)
        try kvmExpectEqual(s5.emitIsDown, false)
        try kvmExpectEqual(s5.unionModifiers, [])

        // 分源 sweepRemoteOnly：盘 A 按住 Ctrl + 'x'，盘 B 按住 Ctrl + 'a' -> sweepRemoteOnly 仅放 'a'，保留盘 A 的 Ctrl 与 'x'！
        _ = tracker.onKey(source: .local, hidUsage: HidKeyMap.Usage.leftControl, isDown: true)
        _ = tracker.onKey(source: .local, hidUsage: 0x1B, isDown: true) // 'x'
        _ = tracker.onKey(source: .remote, hidUsage: HidKeyMap.Usage.leftControl, isDown: true)
        let remoteSweep = tracker.sweepRemoteOnly()
        try kvmExpectEqual(remoteSweep, [0x04], "sweepRemoteOnly must release only heldRemote \\ heldLocal ('a'), preserving local Ctrl & 'x'")
        try kvmExpectEqual(tracker.isHeld(HidKeyMap.Usage.leftControl, source: .local), true)
        try kvmExpectEqual(tracker.isInjectedInOs(HidKeyMap.Usage.leftControl), true)

        // 全量 sweepAll：清零所有位图并释放剩余 'x' 与 Ctrl
        let fullSweep = tracker.sweepAll()
        try kvmExpectEqual(fullSweep, [0x1B, HidKeyMap.Usage.leftControl])
        try kvmExpectEqual(tracker.hasAnyHeldKeys, false)
    }

    test("对称合体状态机：任一端 Toggle ON 一步合体、双端同毫秒 Toggle LWW 收敛、双端同跨 0x30 Glare 零双隐光标、Cursor Lock、3×Esc 与四象限 0x2B 路由") {
        let macId = "a1111111-1111-4111-8111-111111111111"
        let winId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: winId, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: macId, anchorDisplay: macDisp, peerHostId: winId, peerDisplay: winDisp, updatedAtMs: 1000)

        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: macId, peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, localOs: "macos", peerOs: "windows")
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: winId, peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout, localOs: "windows", peerOs: "macos")

        // 1. 场景 A：Windows 端发起 Toggle ON -> Win 进 PooledLocalFocus，Mac 收到 0x34 一步进 PooledRemoteFocus 且 Mac 立即能发 0x32 操控 Win！
        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        let winOnFx = winSM.toggleCrossingMode(context: winCtx, cursor: CGPoint(x: 600, y: 720), nowMs: 1_000)
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.ledger.activeFocusHostId, winId)
        guard let winSyncOn = winOnFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected v2 crossing_mode_sync from Win")
        }
        let macRecvOnFx = macSM.handleIncomingControlSync(winSyncOn, context: macCtx, nowMs: 1_002, localCursor: CGPoint(x: 800, y: 500))
        try kvmExpectEqual(macSM.state, .pooledRemoteFocus(sessionId: winSyncOn.sessionId))
        try kvmExpect(macRecvOnFx.contains(.captureLocalInput(anchorCenter: CGPoint(x: 800, y: 500))))

        // Mac 物理鼠标立刻打包 0x32 发往 Win，Win 处于 PooledLocalFocus 立即接纳注入！
        guard let macBatch = macSM.buildOutgoingBatch(events: [.mouseMove(dx: 15, dy: -4)], swapCmdCtrl: true, nowMs: 1_005, context: macCtx) else {
            throw SoftKvmTestError(description: "Mac in PooledRemoteFocus must build outgoing 0x32 batch")
        }
        let (winInjected, _) = winSM.handleIncomingInputBatch(macBatch, context: winCtx, nowMs: 1_006)
        try kvmExpectEqual(winInjected.count, 1)
        try kvmExpectEqual(winInjected[0].valX, 15)

        // 2. 场景 B：双端同毫秒按 Toggle ON (LWW 并发冲突) -> 确定性收敛为唯一 Mac 焦点（零双光标）
        var macRace = SoftKvmStateMachine()
        var winRace = SoftKvmStateMachine()
        let macRaceFx = macRace.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 500, y: 500), nowMs: 5_000)
        let winRaceFx = winRace.toggleCrossingMode(context: winCtx, cursor: CGPoint(x: 700, y: 500), nowMs: 5_000)
        let macRaceSync = macRaceFx.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p } else { return nil }
        }.first!
        let winRaceSync = winRaceFx.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p } else { return nil }
        }.first!
        // 双方互相收到对方同毫秒 0x34：Mac 赢（保持 PooledLocalFocus），Win 退让（一步切入 PooledRemoteFocus 并隐藏光标）
        let macAfterPeer = macRace.handleIncomingControlSync(winRaceSync, context: macCtx, nowMs: 5_002)
        let winAfterPeer = winRace.handleIncomingControlSync(macRaceSync, context: winCtx, nowMs: 5_002, localCursor: CGPoint(x: 700, y: 500))
        try kvmExpect(macAfterPeer.isEmpty, "Mac winning same-ms LWW must ignore losing Win sync")
        try kvmExpectEqual(macRace.state, .pooledLocalFocus)
        try kvmExpectEqual(macRace.ledger.activeFocusHostId, macId)
        try kvmExpect(winRace.state.isPooledRemoteFocus, "Win losing same-ms LWW must converge to PooledRemoteFocus")
        try kvmExpectEqual(winRace.ledger.activeFocusHostId, macId)
        try kvmExpect(winAfterPeer.contains(.captureLocalInput(anchorCenter: CGPoint(x: 700, y: 500))))

        // 3. 场景 C：双端同毫秒互发 0x30 KvmCrossEnter（Glare 碰撞）-> 确定性收敛零双隐光标！
        var macGlare = SoftKvmStateMachine()
        var winGlare = SoftKvmStateMachine()
        _ = macGlare.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 6_000)
        _ = winGlare.toggleCrossingMode(context: winCtx, cursor: CGPoint(x: 10, y: 720), nowMs: 6_000)
        let macCrossFx = macGlare.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 6_010, unifiedTsUs: 6_010_000, leaseOwnerHostId: macId
        )
        let winCrossFx = winGlare.handleLocalCursorMove(
            to: CGPoint(x: 0.5, y: 720), delta: CGVector(dx: -10, dy: 0),
            context: winCtx, nowMs: 6_010, unifiedTsUs: 6_010_100, leaseOwnerHostId: winId // 晚 100us <= ε=300
        )
        let macEnter = macCrossFx.compactMap { fx -> KvmCrossEnterPayload? in
            if case .sendCrossEnter(let p) = fx { return p } else { return nil }
        }.first!
        let winEnter = winCrossFx.compactMap { fx -> KvmCrossEnterPayload? in
            if case .sendCrossEnter(let p) = fx { return p } else { return nil }
        }.first!
        try kvmExpect(macGlare.state.isPooledRemoteFocus && winGlare.state.isPooledRemoteFocus)

        // 双方互收对方 0x30：Mac 先发/Mac 优先 -> Mac 维持 PooledRemoteFocus，Win 撤回跨屏进入 PooledLocalFocus（显形光标）！
        let macGlareRes = macGlare.handleIncomingCrossEnter(winEnter, context: macCtx, nowMs: 6_012, epsilonUs: 300)
        let winGlareRes = winGlare.handleIncomingCrossEnter(macEnter, context: winCtx, nowMs: 6_012, epsilonUs: 300)
        try kvmExpect(macGlareRes.isEmpty, "Glare winner Mac stays in PooledRemoteFocus")
        try kvmExpect(macGlare.state.isPooledRemoteFocus)
        try kvmExpectEqual(winGlare.state, .pooledLocalFocus, "Glare loser Win must withdraw cross and show cursor")
        try kvmExpectEqual(winGlare.activeSessionId, macEnter.sessionId)
        try kvmExpect(winGlareRes.contains(.releaseLocalInput(warpTo: CGPoint(x: macEnter.entryX, y: macEnter.entryY))))
        try kvmExpect(!winGlareRes.contains {
            if case .warpLocalCursor = $0 { return true }
            return false
        }, "PooledRemoteFocus -> PooledLocalFocus 0x30 must not emit duplicate .warpLocalCursor")

        // 4. 场景 D：四象限 0x2B(enter) 零角色门控路由谓词（Mac/Win 鼠 × Mac→Win / Win→Mac）
        // 象限 1 & 2（正向跨入：对端鼠标拖对端文件进入本机 -> localPhysicalLeftDownInRemote == false）
        try kvmExpectEqual(
            SymmetricDragRoutingPolicy.routeIncomingDragEnter(
                state: .pooledLocalFocus, localPhysicalLeftDownInRemote: false, nowMs: 1000, lastInboundFocusReturnMs: 900
            ),
            .forwardClipboardAndFileSync, "forward drag from peer mouse into local focus must go to ClipboardAndFileSync"
        )
        try kvmExpectEqual(
            SymmetricDragRoutingPolicy.routeIncomingDragEnter(
                state: .pooledRemoteFocus(sessionId: 5), localPhysicalLeftDownInRemote: false, nowMs: 1000, lastInboundFocusReturnMs: 0
            ),
            .forwardClipboardAndFileSync, "peer mouse dragging on peer while local physical left is not held must route forward"
        )
        // 象限 3 & 4（反向拖回：本机物理左键在远端拖拽并将远端文件拖回本机 -> ReverseInboundDrag）
        try kvmExpectEqual(
            SymmetricDragRoutingPolicy.routeIncomingDragEnter(
                state: .pooledRemoteFocus(sessionId: 5), localPhysicalLeftDownInRemote: true, nowMs: 1000, lastInboundFocusReturnMs: 0
            ),
            .reverseInboundDrag, "local physical left held in remote session must route to ReverseInboundDrag"
        )
        try kvmExpectEqual(
            SymmetricDragRoutingPolicy.routeIncomingDragEnter(
                state: .pooledLocalFocus, localPhysicalLeftDownInRemote: true, nowMs: 1400, lastInboundFocusReturnMs: 1000
            ),
            .reverseInboundDrag, "late 0x2B(enter) within 500ms after inbound focus return must still route to ReverseInboundDrag"
        )
        try kvmExpectEqual(
            SymmetricDragRoutingPolicy.routeIncomingDragEnter(
                state: .pooledLocalFocus, localPhysicalLeftDownInRemote: true, nowMs: 1600, lastInboundFocusReturnMs: 1000
            ),
            .forwardClipboardAndFileSync, "stale >500ms after focus return must not hijack forward drag"
        )

        // 5. Config 旧 role 键兼容忽略，softKvmSwitchFocusFollow 双端独立读写对齐
        let suite = "MiDisplayTests.symmetricConfig.\(UUID().uuidString)"
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "无法创建测试用 UserDefaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }
        defaults.set("unknown_legacy_role", forKey: Config.softKvmRoleKey)
        try kvmExpectEqual(Config.softKvmRole(in: defaults), .controller, "unknown legacy role string must safely fallback")
        Config.setSoftKvmSwitchFocusFollow(true, in: defaults)
        try kvmExpectEqual(Config.softKvmSwitchFocusFollow(in: defaults), true)
    }

    test("对称合体全入口高水位 sessionId 同步与连续 10 次往返零撞号") {
        let macId = "a1111111-1111-4111-8111-111111111111"
        let winId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: winId, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: macId, anchorDisplay: macDisp, peerHostId: winId, peerDisplay: winDisp, updatedAtMs: 1_000)

        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: macId, peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, localOs: "macos", peerOs: "windows")
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: winId, peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, sharedLayout: layout, localOs: "windows", peerOs: "macos")

        // 1. Win 发起 0x34(#8) -> Win→Mac 0x30(#9) -> Mac→Win 推缝跨出，断言 Mac 分配 sid == #10 且 prevSessionId == 9
        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        let winSync8 = KvmControlSyncPayload(
            sessionId: 8,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "toggle_on",
            epochMs: 2_000,
            kvmSymVer: 2,
            writerHostId: winId,
            initiatorHostId: winId,
            activeFocusHostId: winId
        )
        _ = macSM.handleIncomingControlSync(winSync8, context: macCtx, nowMs: 2_001, localCursor: CGPoint(x: 1200, y: 720))
        try kvmExpectEqual(macSM.nextSessionId, 9, "0x34(#8) must advance nextSessionId watermark to 9")

        let winEnter9 = KvmCrossEnterPayload(
            sessionId: 9,
            fromHostId: winId,
            targetDisplayKey: "mac-1",
            entryX: 2550,
            entryY: 720,
            swapCmdCtrl: true,
            tsMs: 2_050,
            unifiedTsUs: 2_050_000,
            leaseOwnerHostId: winId,
            prevSessionId: 8
        )
        _ = macSM.handleIncomingCrossEnter(winEnter9, context: macCtx, nowMs: 2_051)
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpectEqual(macSM.activeSessionId, 9)
        try kvmExpectEqual(macSM.nextSessionId, 10, "0x30(#9) must advance nextSessionId watermark to 10")

        // 跳过防反弹驻留窗（+40ms）后，Mac 推缝跨回 Win
        _ = macSM.handleLocalCursorMove(to: CGPoint(x: 2520, y: 720), delta: CGVector(dx: -30, dy: 0), context: macCtx, nowMs: 2_090)
        let macCrossFx = macSM.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 40, dy: 0),
            context: macCtx,
            nowMs: 2_100,
            unifiedTsUs: 2_100_000,
            leaseOwnerHostId: macId
        )
        guard let macEnter10 = macCrossFx.compactMap({ fx -> KvmCrossEnterPayload? in
            if case .sendCrossEnter(let p) = fx { return p } else { return nil }
        }).first else {
            throw SoftKvmTestError(description: "Mac must emit 0x30 KvmCrossEnter")
        }
        try kvmExpectEqual(macEnter10.sessionId, 10, "Mac must allocate sid=10 strictly greater than peer sid=9")
        try kvmExpectEqual(macEnter10.prevSessionId, 9, "Mac outbound 0x30 must carry prevSessionId=9")

        // 2. 连续 10 次双向往返推缝，断言 sessionId 严格单调递增、零撞号且 prevSessionId 精确衔接
        _ = winSM.handleIncomingCrossEnter(macEnter10, context: winCtx, nowMs: 2_102)
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        var lastSid: UInt32 = macEnter10.sessionId
        var nowMs: Int64 = 2_200
        for round in 0..<10 {
            // Win -> Mac
            _ = winSM.handleLocalCursorMove(to: CGPoint(x: 40, y: 720), delta: CGVector(dx: 34, dy: 0), context: winCtx, nowMs: nowMs)
            nowMs += 40
            let w2mFx = winSM.handleLocalCursorMove(
                to: CGPoint(x: 0.5, y: 720),
                delta: CGVector(dx: -40, dy: 0),
                context: winCtx,
                nowMs: nowMs,
                unifiedTsUs: nowMs * 1_000,
                leaseOwnerHostId: winId
            )
            guard let w2mEnter = w2mFx.compactMap({ fx -> KvmCrossEnterPayload? in
                if case .sendCrossEnter(let p) = fx { return p } else { return nil }
            }).first else {
                throw SoftKvmTestError(description: "round \(round): Win->Mac must emit 0x30")
            }
            try kvmExpect(w2mEnter.sessionId > lastSid, "round \(round): Win->Mac sid must strictly increase")
            try kvmExpectEqual(w2mEnter.prevSessionId, lastSid, "round \(round): Win->Mac prevSessionId must match lastSid")
            _ = macSM.handleIncomingCrossEnter(w2mEnter, context: macCtx, nowMs: nowMs + 2)
            try kvmExpectEqual(macSM.state, .pooledLocalFocus)
            try kvmExpectEqual(macSM.activeSessionId, w2mEnter.sessionId)
            lastSid = w2mEnter.sessionId

            // Mac -> Win
            nowMs += 40
            _ = macSM.handleLocalCursorMove(to: CGPoint(x: 2520, y: 720), delta: CGVector(dx: -34, dy: 0), context: macCtx, nowMs: nowMs)
            nowMs += 40
            let m2wFx = macSM.handleLocalCursorMove(
                to: CGPoint(x: 2559.5, y: 720),
                delta: CGVector(dx: 40, dy: 0),
                context: macCtx,
                nowMs: nowMs,
                unifiedTsUs: nowMs * 1_000,
                leaseOwnerHostId: macId
            )
            guard let m2wEnter = m2wFx.compactMap({ fx -> KvmCrossEnterPayload? in
                if case .sendCrossEnter(let p) = fx { return p } else { return nil }
            }).first else {
                throw SoftKvmTestError(description: "round \(round): Mac->Win must emit 0x30")
            }
            try kvmExpect(m2wEnter.sessionId > lastSid, "round \(round): Mac->Win sid must strictly increase")
            try kvmExpectEqual(m2wEnter.prevSessionId, lastSid, "round \(round): Mac->Win prevSessionId must match lastSid")
            _ = winSM.handleIncomingCrossEnter(m2wEnter, context: winCtx, nowMs: nowMs + 2)
            try kvmExpectEqual(winSM.state, .pooledLocalFocus)
            try kvmExpectEqual(winSM.activeSessionId, m2wEnter.sessionId)
            lastSid = m2wEnter.sessionId
            nowMs += 40
        }

        // 3. LWW 同毫秒 Toggle 竞败包同样推进 nextSessionId
        var lwwMac = SoftKvmStateMachine()
        _ = lwwMac.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 500, y: 500), nowMs: 9_000)
        let losingWinSync = KvmControlSyncPayload(
            sessionId: 25,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "toggle_on",
            epochMs: 9_000,
            kvmSymVer: 2,
            writerHostId: winId,
            initiatorHostId: winId,
            activeFocusHostId: winId
        )
        let lwwFx = lwwMac.handleIncomingControlSync(losingWinSync, context: macCtx, nowMs: 9_001)
        try kvmExpect(lwwFx.isEmpty, "Mac must win same-ms LWW")
        try kvmExpectEqual(lwwMac.nextSessionId, 26, "losing same-ms 0x34 must still advance nextSessionId watermark")

        // 4. 0x31 / 0x32 / 0x33 全部入口高水位推进
        _ = lwwMac.handleIncomingCrossLeave(
            KvmCrossLeavePayload(sessionId: 30, returnDisplayKey: "mac-1", returnX: 2550, returnY: 720, reason: "edge_return"),
            context: macCtx,
            nowMs: 9_010
        )
        try kvmExpectEqual(lwwMac.nextSessionId, 31, "0x31 CrossLeave must advance nextSessionId watermark")

        _ = lwwMac.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 35, flags: [.keepalive], events: []),
            context: macCtx,
            nowMs: 9_020
        )
        try kvmExpectEqual(lwwMac.nextSessionId, 36, "0x32 InputBatch must advance nextSessionId watermark")

        _ = lwwMac.handleIncomingKeyUpSweep(KvmKeyUpSweepPayload(sessionId: 40, reason: "transition"))
        try kvmExpectEqual(lwwMac.nextSessionId, 41, "0x33 KeyUpSweep must advance nextSessionId watermark")
    }

    test("有界 Glare 单次令牌消费、无 unifiedTsUs 零墙钟混用、<25ms 因果快返、>25ms 顺序返程不被丢弃") {
        let macId = "a1111111-1111-4111-8111-111111111111"
        let winId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: winId, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: macId, anchorDisplay: macDisp, peerHostId: winId, peerDisplay: winDisp, updatedAtMs: 1_000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: macId, peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, localOs: "macos", peerOs: "windows")

        // (a) Mac Glare 胜出后单次消费 Glare 令牌：lastOutboundCrossUnifiedTsUs 与 lastOutboundCrossLocalMs 均归零
        var smA = SoftKvmStateMachine()
        _ = smA.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 10_000)
        _ = smA.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 10_010, unifiedTsUs: 10_010_000, leaseOwnerHostId: macId
        )
        try kvmExpect(smA.state.isPooledRemoteFocus)
        try kvmExpectEqual(smA.ledger.lastOutboundCrossUnifiedTsUs, 10_010_000)
        try kvmExpectEqual(smA.lastOutboundCrossLocalMs, 10_010)

        let peerGlareLose = KvmCrossEnterPayload(
            sessionId: 2, fromHostId: winId, targetDisplayKey: "mac-1",
            entryX: 2550, entryY: 720, swapCmdCtrl: true, tsMs: 10_010,
            unifiedTsUs: 10_010_100, leaseOwnerHostId: winId, prevSessionId: 1
        )
        let glareWinRes = smA.handleIncomingCrossEnter(peerGlareLose, context: macCtx, nowMs: 10_015, epsilonUs: 300)
        try kvmExpect(glareWinRes.isEmpty, "Mac winning Glare must ignore concurrent peer 0x30")
        try kvmExpect(smA.state.isPooledRemoteFocus)
        try kvmExpectEqual(smA.ledger.lastOutboundCrossUnifiedTsUs, 0, "Glare winner must consume lastOutboundCrossUnifiedTsUs token")
        try kvmExpectEqual(smA.lastOutboundCrossLocalMs, 0, "Glare winner must consume lastOutboundCrossLocalMs token")

        // 令牌已消费后，即便在 25ms 窗内再收到新的合法 0x30 也绝不会再次被 Glare 误杀
        let followUpEnter = KvmCrossEnterPayload(
            sessionId: 3, fromHostId: winId, targetDisplayKey: "mac-1",
            entryX: 2550, entryY: 720, swapCmdCtrl: true, tsMs: 10_018,
            unifiedTsUs: 10_010_150, leaseOwnerHostId: winId
        )
        let followUpRes = smA.handleIncomingCrossEnter(followUpEnter, context: macCtx, nowMs: 10_018, epsilonUs: 300)
        try kvmExpect(!followUpRes.isEmpty, "consumed Glare token must NOT drop a subsequent 0x30")
        try kvmExpectEqual(smA.state, .pooledLocalFocus)

        // (b) unifiedTsUs == nil 时绝不回退写入墙钟 nowMs * 1000
        var smB = SoftKvmStateMachine()
        _ = smB.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 20_000)
        let crossNilFx = smB.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 20_010, unifiedTsUs: nil, leaseOwnerHostId: macId
        )
        let crossNilEnter = crossNilFx.compactMap { fx -> KvmCrossEnterPayload? in
            if case .sendCrossEnter(let p) = fx { return p } else { return nil }
        }.first!
        try kvmExpectEqual(crossNilEnter.unifiedTsUs, nil, "nil unifiedTsUs must stay nil on wire")
        try kvmExpectEqual(smB.ledger.lastOutboundCrossUnifiedTsUs, 0, "nil unifiedTsUs must NOT fallback to nowMs * 1000")
        try kvmExpectEqual(smB.lastOutboundCrossLocalMs, 20_010)
        let peerEnterB = KvmCrossEnterPayload(
            sessionId: 5, fromHostId: winId, targetDisplayKey: "mac-1",
            entryX: 2550, entryY: 720, swapCmdCtrl: true, tsMs: 20_012,
            unifiedTsUs: 20_010_050, leaseOwnerHostId: winId
        )
        let resB = smB.handleIncomingCrossEnter(peerEnterB, context: macCtx, nowMs: 20_012, epsilonUs: 300)
        try kvmExpect(!resB.isEmpty, "without unifiedTsUs, Mac must NOT mix wall clock to drop peer 0x30")
        try kvmExpectEqual(smB.state, .pooledLocalFocus)

        // (c) 因果快返：prevSessionId == activeSessionId 在 10ms 内（<25ms）合法快返不被丢弃
        var smC = SoftKvmStateMachine()
        _ = smC.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 30_000)
        let crossCFx = smC.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 30_010, unifiedTsUs: 30_010_000, leaseOwnerHostId: macId
        )
        let macSidC = crossCFx.compactMap { fx -> UInt32? in
            if case .sendCrossEnter(let p) = fx { return p.sessionId } else { return nil }
        }.first!
        let causalReturn10ms = KvmCrossEnterPayload(
            sessionId: macSidC + 1, fromHostId: winId, targetDisplayKey: "mac-1",
            entryX: 2550, entryY: 720, swapCmdCtrl: true, tsMs: 30_020,
            unifiedTsUs: 30_010_100, // 故意给在 25_000us 内且晚于 Mac
            leaseOwnerHostId: winId,
            prevSessionId: macSidC
        )
        let resC = smC.handleIncomingCrossEnter(causalReturn10ms, context: macCtx, nowMs: 30_020, epsilonUs: 300)
        try kvmExpect(!resC.isEmpty, "causal return with prevSessionId == activeSessionId within 10ms must bypass Glare")
        try kvmExpectEqual(smC.state, .pooledLocalFocus)
        try kvmExpectEqual(smC.activeSessionId, macSidC + 1)
        try kvmExpectEqual(smC.ledger.lastOutboundCrossUnifiedTsUs, 0)
        try kvmExpectEqual(smC.lastOutboundCrossLocalMs, 0)

        // (d) 超过 25ms 单调窗（+26ms）的顺序返程，即使 unifiedTsUs 异常接近且无 prevSessionId 也绝不误触发 Glare 丢弃
        var smD = SoftKvmStateMachine()
        _ = smD.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 40_000)
        _ = smD.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 40_010, unifiedTsUs: 40_010_000, leaseOwnerHostId: macId
        )
        let lateReturn26ms = KvmCrossEnterPayload(
            sessionId: 9, fromHostId: winId, targetDisplayKey: "mac-1",
            entryX: 2550, entryY: 720, swapCmdCtrl: true, tsMs: 40_036,
            unifiedTsUs: 40_010_100, // 异常接近 unifiedTsUs
            leaseOwnerHostId: winId,
            prevSessionId: nil
        )
        let resD = smD.handleIncomingCrossEnter(lateReturn26ms, context: macCtx, nowMs: 40_036, epsilonUs: 300)
        try kvmExpect(!resD.isEmpty, "inbound 0x30 after >25ms local monotonic window must NEVER be dropped as Glare")
        try kvmExpectEqual(smD.state, .pooledLocalFocus)
        try kvmExpectEqual(smD.ledger.lastOutboundCrossUnifiedTsUs, 0)
        try kvmExpectEqual(smD.lastOutboundCrossLocalMs, 0)
    }

    test("反例断言（用户决策 #2）：PooledRemoteFocus 收到非空 0x32 实帧（含 >500ms）绝不自动 emergency_reclaim") {
        let macId = "a1111111-1111-4111-8111-111111111111"
        let winId = "b8c4e1a0-72f1-4d9a-9c10-001122334455"
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: winId, hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: macId, anchorDisplay: macDisp, peerHostId: winId, peerDisplay: winDisp, updatedAtMs: 1_000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: macId, peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout, localOs: "macos", peerOs: "windows")

        var macSM = SoftKvmStateMachine()
        _ = macSM.toggleCrossingMode(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 50_000)
        _ = macSM.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0),
            context: macCtx, nowMs: 50_010, unifiedTsUs: 50_010_000, leaseOwnerHostId: macId
        )
        guard case .crossedToPeer(let activeSid) = macSM.state else {
            throw SoftKvmTestError(description: "expected Mac in pooledRemoteFocus")
        }

        for ts in [Int64(50_020), Int64(50_600), Int64(51_200)] {
            let batch = KvmInputBatch(
                sessionId: activeSid + 1,
                flags: [],
                events: [.mouseMove(dx: 12, dy: -8)]
            )
            let (events, fx) = macSM.handleIncomingInputBatch(batch, context: macCtx, nowMs: ts)
            try kvmExpect(events.isEmpty, "PooledRemoteFocus must not inject peer 0x32 events")
            try kvmExpect(fx.isEmpty, "PooledRemoteFocus must NEVER emit emergency_reclaim on incoming 0x32 (even >500ms)")
            try kvmExpectEqual(macSM.state, .pooledRemoteFocus(sessionId: activeSid), "state must remain pooledRemoteFocus")
        }
    }

    test("KvmCrossEnterPayload prevSessionId 编解码与旧版 JSON 向后兼容") {
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        // 1. 带 prevSessionId 的编码/解码往返一致
        let withPrev = KvmCrossEnterPayload(
            sessionId: 10,
            fromHostId: "mac-host",
            targetDisplayKey: "win-1",
            entryX: 6.0,
            entryY: 720.0,
            swapCmdCtrl: true,
            tsMs: 123_456,
            unifiedTsUs: 123_456_000,
            leaseOwnerHostId: "mac-host",
            heldButtonsMask: 0,
            prevSessionId: 9
        )
        let withPrevData = try encoder.encode(withPrev)
        let withPrevJson = String(data: withPrevData, encoding: .utf8) ?? ""
        try kvmExpect(withPrevJson.contains("\"prevSessionId\":9"), "encoded JSON must contain exact key \"prevSessionId\":9")
        let decodedWithPrev = try decoder.decode(KvmCrossEnterPayload.self, from: withPrevData)
        try kvmExpectEqual(decodedWithPrev, withPrev)
        try kvmExpectEqual(decodedWithPrev.prevSessionId, 9)

        // 2. prevSessionId == nil（及 0 归一化）时不序列化 "prevSessionId" 键
        let withoutPrev = KvmCrossEnterPayload(
            sessionId: 11,
            fromHostId: "mac-host",
            targetDisplayKey: "win-1",
            entryX: 6.0,
            entryY: 720.0,
            swapCmdCtrl: true,
            tsMs: 123_500,
            prevSessionId: nil
        )
        let withoutPrevData = try encoder.encode(withoutPrev)
        let withoutPrevJson = String(data: withoutPrevData, encoding: .utf8) ?? ""
        try kvmExpect(!withoutPrevJson.contains("prevSessionId"), "nil prevSessionId must omit \"prevSessionId\" key in JSON")

        let zeroPrev = KvmCrossEnterPayload(
            sessionId: 12,
            fromHostId: "mac-host",
            targetDisplayKey: "win-1",
            entryX: 6.0,
            entryY: 720.0,
            swapCmdCtrl: true,
            tsMs: 123_550,
            prevSessionId: 0
        )
        try kvmExpectEqual(zeroPrev.prevSessionId, nil, "0 prevSessionId must normalize to nil")
        let zeroPrevJson = String(data: try encoder.encode(zeroPrev), encoding: .utf8) ?? ""
        try kvmExpect(!zeroPrevJson.contains("prevSessionId"), "0 prevSessionId must omit \"prevSessionId\" key in JSON")

        // 3. 旧版 JSON（无 prevSessionId 键）可正常解码为 nil
        let legacyJson = Data(#"{"sessionId":42,"fromHostId":"win-old","targetDisplayKey":"mac-1","entryX":100,"entryY":200,"swapCmdCtrl":true,"tsMs":9999}"#.utf8)
        let decodedLegacy = try decoder.decode(KvmCrossEnterPayload.self, from: legacyJson)
        try kvmExpectEqual(decodedLegacy.sessionId, 42)
        try kvmExpectEqual(decodedLegacy.prevSessionId, nil)
    }

    // Wave 6: 默认常驻共享池 auto-pool、emergencyReclaimPausedAutoPool、方案 A 锁屏快捷键、3×Esc 扩展契约与全端显式通知
    test("Wave 6: reconcileAutoPool 自动入池与 3×Esc 暂停/手动恢复/对端同步/断连重连解除门控") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        // 缺少 AX 权限、校准中或对端未连接时绝不自动入池
        try kvmExpect(sm.reconcileAutoPool(context: ctx, nowMs: 100, isCalibrating: false, axTrusted: false).isEmpty)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(sm.reconcileAutoPool(context: ctx, nowMs: 110, isCalibrating: true, axTrusted: true).isEmpty)
        try kvmExpectEqual(sm.state, .locked)
        let offlineCtx = SoftKvmContext(isEnabled: true, isPeerConnected: false, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo)
        try kvmExpect(sm.reconcileAutoPool(context: offlineCtx, nowMs: 120, isCalibrating: false, axTrusted: true).isEmpty)

        // 满足全部客观条件 -> 自动进入 PooledOpen 并发送 v2 crossing_mode_sync(crossingActive: true)
        let autoFx = sm.reconcileAutoPool(context: ctx, cursor: CGPoint(x: 1000, y: 720), nowMs: 200, isCalibrating: false, axTrusted: true)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.ledger.poolMode, .pooledOpen)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)
        try kvmExpect(autoFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync
                    && p.crossingActive == true
                    && p.cursorLockedOnPeer == false
                    && p.kvmSymVer == 2
                    && p.reason == "auto_pool"
            }
            return false
        })

        // 触发 3×Esc -> 置 emergencyReclaimPausedAutoPool = true，阻止自动重入
        let escFx = sm.performEmergencyReclaim(nowMs: 300, reason: "emergency_reclaim", initiatorHostId: "MAC", initiatorOs: "macos")
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, true)
        try kvmExpect(escFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "MAC",
            initiatorOs: "macos",
            cancelledItems: [KvmControlSyncPayload.cancelledCrossing]
        )))
        try kvmExpect(sm.reconcileAutoPool(context: ctx, nowMs: 400, isCalibrating: false, axTrusted: true).isEmpty)
        try kvmExpectEqual(sm.state, .locked)

        // 恢复路径 1：用户手动 toggleCrossingMode 入池 -> 清暂停标志
        _ = sm.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1000, y: 720), nowMs: 500)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)

        // 恢复路径 2：再次 3×Esc 后收到对端 crossing_mode_sync(crossingActive: true) -> 清暂停标志
        _ = sm.performEmergencyReclaim(nowMs: 600, reason: "emergency_reclaim", initiatorHostId: "MAC", initiatorOs: "macos")
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, true)
        _ = sm.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 9,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: false,
                reason: "toggle_on",
                epochMs: 650,
                kvmSymVer: 2,
                writerHostId: "WIN",
                initiatorHostId: "WIN",
                activeFocusHostId: "WIN"
            ),
            context: ctx,
            nowMs: 650
        )
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)
        try kvmExpect(sm.state.isPooledRemoteFocus)

        // 恢复路径 3：再次 3×Esc 后断连重连 -> 清暂停标志并允许再次自动入池
        _ = sm.performEmergencyReclaim(nowMs: 700, reason: "emergency_reclaim", initiatorHostId: "MAC", initiatorOs: "macos")
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, true)
        _ = sm.handleDisconnectOrSystemInterrupt(reason: "peer_disconnected", nowMs: 750)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)
        let rePooledFx = sm.reconcileAutoPool(context: ctx, nowMs: 800, isCalibrating: false, axTrusted: true)
        try kvmExpect(!rePooledFx.isEmpty && sm.state == .pooledLocalFocus)

        // 非 3×Esc 内部原因绝不置 emergencyReclaimPausedAutoPool
        _ = sm.performEmergencyReclaim(nowMs: 850, reason: "calibration_start", initiatorHostId: "MAC", initiatorOs: "macos")
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)
        _ = sm.handleDisconnectOrSystemInterrupt(reason: "system_sleep", nowMs: 860)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, false)
    }

    test("Wave 6: 方案 A toggleCursorLock 在 PooledRemoteFocus 与 PooledLocalFocus 均保留焦点与 sessionId 且不弹回光标") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        // 1) PooledLocalFocus 锁定/解锁
        _ = sm.reconcileAutoPool(context: ctx, cursor: CGPoint(x: 1200, y: 720), nowMs: 100)
        let localSid = sm.activeSessionId
        let localFocusId = sm.ledger.activeFocusHostId
        let lockLocalFx = sm.toggleCursorLock(context: ctx, nowMs: 120)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.ledger.poolMode, .pooledCursorLocked)
        try kvmExpectEqual(sm.activeSessionId, localSid)
        try kvmExpectEqual(sm.ledger.activeFocusHostId, localFocusId)
        try kvmExpectEqual(sm.isEdgeGlowAllowed, false)
        try kvmExpect(lockLocalFx.contains(.updateOverlay(.hidden)))
        try kvmExpect(!lockLocalFx.contains { if case .releaseLocalInput = $0 { return true }; return false })

        let unlockLocalFx = sm.toggleCursorLock(context: ctx, nowMs: 140)
        try kvmExpectEqual(sm.ledger.poolMode, .pooledOpen)
        try kvmExpectEqual(sm.isEdgeGlowAllowed, true)
        try kvmExpect(unlockLocalFx.contains { if case .updateOverlay(.armedLocal) = $0 { return true }; return false })

        // 2) PooledRemoteFocus 锁定/解锁（绝不发射 releaseLocalInput，焦点与 sid 原封不动）
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: ctx, nowMs: 200)
        try kvmExpect(sm.state.isPooledRemoteFocus)
        let remoteSid = sm.activeSessionId
        let remoteFocusId = sm.ledger.activeFocusHostId
        let prePark = sm.ledger.preParkCursorPoint

        let lockRemoteFx = sm.toggleCursorLock(context: ctx, nowMs: 220)
        try kvmExpectEqual(sm.state, .pooledRemoteFocus(sessionId: remoteSid!))
        try kvmExpectEqual(sm.ledger.poolMode, .pooledCursorLocked)
        try kvmExpectEqual(sm.activeSessionId, remoteSid)
        try kvmExpectEqual(sm.ledger.activeFocusHostId, remoteFocusId)
        try kvmExpectEqual(sm.ledger.preParkCursorPoint, prePark)
        try kvmExpectEqual(sm.isEdgeGlowAllowed, false)
        try kvmExpect(!lockRemoteFx.contains { if case .releaseLocalInput = $0 { return true }; return false })
        try kvmExpect(lockRemoteFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync
                    && p.crossingActive == true
                    && p.cursorLockedOnPeer == true
                    && p.activeFocusHostId == remoteFocusId
                    && p.sessionId == remoteSid
            }
            return false
        })

        let unlockRemoteFx = sm.toggleCursorLock(context: ctx, nowMs: 240)
        try kvmExpectEqual(sm.state, .pooledRemoteFocus(sessionId: remoteSid!))
        try kvmExpectEqual(sm.ledger.poolMode, .pooledOpen)
        try kvmExpectEqual(sm.isEdgeGlowAllowed, true)
        try kvmExpect(!unlockRemoteFx.contains { if case .releaseLocalInput = $0 { return true }; return false })
    }

    test("Wave 6: 0x34 emergency_reclaim 扩展 JSON 编解码、旧包兼容、全端取消项合并及 PooledLocalFocus 不丢包") {
        let encoder = JSONEncoder()
        let decoder = JSONDecoder()

        // 1) 新字段 initiatorOs + cancelledItems 往返一致
        let payload = KvmControlSyncPayload(
            sessionId: 77,
            action: KvmControlSyncPayload.actionEmergencyReclaim,
            targetDisplayKey: "",
            reason: "emergency_reclaim",
            epochMs: 99999,
            kvmSymVer: 2,
            writerHostId: "MAC00001",
            initiatorHostId: "MAC00001",
            initiatorOs: "macos",
            cancelledItems: ["crossing", "cursor_lock", "held_inputs", "drag"]
        )
        let encoded = try encoder.encode(payload)
        let jsonStr = String(data: encoded, encoding: .utf8) ?? ""
        try kvmExpect(jsonStr.contains("\"initiatorOs\":\"macos\""))
        try kvmExpect(jsonStr.contains("\"cancelledItems\":[\"crossing\",\"cursor_lock\",\"held_inputs\",\"drag\"]"))
        let decoded = try decoder.decode(KvmControlSyncPayload.self, from: encoded)
        try kvmExpectEqual(decoded, payload)

        // 2) 旧包缺失 initiatorOs / cancelledItems 向后兼容
        let legacyData = Data(#"{"sessionId":12,"action":"emergency_reclaim","targetDisplayKey":"","reason":"emergency_reclaim"}"#.utf8)
        let legacy = try decoder.decode(KvmControlSyncPayload.self, from: legacyData)
        try kvmExpectEqual(legacy.initiatorOs, nil)
        try kvmExpectEqual(legacy.cancelledItems, nil)

        // 3) 发起端与接收端通知文案格式校验（无 Emoji）
        let selfCopy = KvmEmergencyReclaimFormatter.notificationCopy(
            initiatorHostId: "MAC00001",
            initiatorOs: "macos",
            cancelledItems: ["drag", "crossing", "held_inputs", "cursor_lock"],
            localHostId: "MAC00001",
            localOs: "macos",
            peerOs: "windows"
        )
        try kvmExpectEqual(selfCopy.title, "Mac（本机） 已触发 3×Esc 紧急收回")
        try kvmExpectEqual(selfCopy.subtitle, "已取消：共享键鼠跨屏、当前屏幕锁定、按住的键鼠按键、跨设备拖拽；按快捷键可恢复跨屏")

        let winCopy = KvmEmergencyReclaimFormatter.notificationCopy(
            initiatorHostId: "WIN00001",
            initiatorOs: "windows",
            cancelledItems: ["crossing"],
            localHostId: "MAC00001",
            localOs: "macos",
            peerOs: "windows"
        )
        try kvmExpectEqual(winCopy.title, "Windows 已触发 3×Esc 紧急收回")
        try kvmExpectEqual(winCopy.subtitle, "已取消：共享键鼠跨屏；按快捷键可恢复跨屏")

        let unknownEmptyCopy = KvmEmergencyReclaimFormatter.notificationCopy(
            initiatorHostId: nil,
            initiatorOs: nil,
            cancelledItems: [],
            localHostId: "MAC00001",
            localOs: "macos",
            peerOs: nil
        )
        try kvmExpectEqual(unknownEmptyCopy.title, "对端设备 已触发 3×Esc 紧急收回")
        try kvmExpectEqual(unknownEmptyCopy.subtitle, "无进行中的跨屏状态，已保持独立控制")

        // 4) PooledRemoteFocus + cursorLocked + held_inputs + drag 本地 3×Esc 完整发射
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC00001", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN00001", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC00001", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo)

        var initiator = SoftKvmStateMachine()
        _ = initiator.reconcileAutoPool(context: macCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 100)
        _ = initiator.handleLocalCursorMove(to: CGPoint(x: 2559.5, y: 720), delta: CGVector(dx: 10, dy: 0), context: macCtx, nowMs: 120)
        _ = initiator.toggleCursorLock(context: macCtx, nowMs: 140)
        let fullEscFx = initiator.performEmergencyReclaim(
            nowMs: 160,
            reason: "emergency_reclaim",
            initiatorHostId: "MAC00001",
            initiatorOs: "macos",
            hasActiveDrag: true
        )
        try kvmExpect(fullEscFx.contains {
            if case .sendControlSync(let p) = $0, p.action == KvmControlSyncPayload.actionEmergencyReclaim {
                return p.initiatorHostId == "MAC00001"
                    && p.initiatorOs == "macos"
                    && p.cancelledItems == ["crossing", "cursor_lock", "drag"]
            }
            return false
        })
        try kvmExpect(fullEscFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "MAC00001",
            initiatorOs: "macos",
            cancelledItems: ["crossing", "cursor_lock", "drag"]
        )))

        // 5) PooledLocalFocus(activeSessionId == nil) 收到对端带非零 sessionId 的 emergency_reclaim 绝不丢弃，且合并自身 held_inputs + drag！
        var idleReceiver = SoftKvmStateMachine()
        _ = idleReceiver.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 0,
                fromHostId: "WIN00001",
                targetDisplayKey: "mac-1",
                entryX: 1200,
                entryY: 720,
                swapCmdCtrl: true,
                tsMs: 210
            ),
            context: macCtx,
            nowMs: 210
        )
        try kvmExpectEqual(idleReceiver.state, .pooledLocalFocus)
        try kvmExpectEqual(idleReceiver.activeSessionId, nil)
        idleReceiver.restoreHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: 220)
        let incomingWithSid = KvmControlSyncPayload(
            sessionId: 88,
            action: KvmControlSyncPayload.actionEmergencyReclaim,
            targetDisplayKey: "",
            reason: "emergency_reclaim",
            epochMs: 250,
            kvmSymVer: 2,
            writerHostId: "WIN00001",
            initiatorHostId: "WIN00001",
            initiatorOs: "windows",
            cancelledItems: ["crossing"]
        )
        let recvFx = idleReceiver.handleIncomingControlSync(
            incomingWithSid,
            context: macCtx,
            nowMs: 250,
            hasActiveDrag: true
        )
        try kvmExpectEqual(idleReceiver.state, .locked)
        try kvmExpectEqual(idleReceiver.emergencyReclaimPausedAutoPool, true)
        try kvmExpect(recvFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN00001",
            initiatorOs: "windows",
            cancelledItems: ["crossing", "held_inputs", "drag"]
        )))

        // 6) PooledLocalFocus(activeSessionId == 1 来自 auto_pool) 收到对端跨计数器显式 3×Esc (sid=88) 也不丢弃
        var autoPooledReceiver = SoftKvmStateMachine()
        _ = autoPooledReceiver.reconcileAutoPool(context: macCtx, nowMs: 260)
        try kvmExpectEqual(autoPooledReceiver.state, .pooledLocalFocus)
        try kvmExpect(autoPooledReceiver.activeSessionId != nil)
        let raceRecvFx = autoPooledReceiver.handleIncomingControlSync(
            incomingWithSid,
            context: macCtx,
            nowMs: 270
        )
        try kvmExpectEqual(autoPooledReceiver.state, .locked)
        try kvmExpectEqual(autoPooledReceiver.emergencyReclaimPausedAutoPool, true)
        try kvmExpect(raceRecvFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN00001",
            initiatorOs: "windows",
            cancelledItems: ["crossing"]
        )))

        // 7) 旧包缺失 cancelledItems 时，接收端基于当时真实状态（cursorLocked + held_inputs + drag）回退构建
        var receiver = SoftKvmStateMachine()
        _ = receiver.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 55,
                fromHostId: "WIN00001",
                targetDisplayKey: "mac-1",
                entryX: 1200,
                entryY: 720,
                swapCmdCtrl: true,
                tsMs: 290
            ),
            context: macCtx,
            nowMs: 290
        )
        _ = receiver.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 55, flags: [], events: [.key(hidUsage: 0x04, isDown: true)]),
            context: macCtx,
            nowMs: 295
        )
        _ = receiver.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 55,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: true,
                reason: "cursor_lock",
                epochMs: 300,
                kvmSymVer: 2,
                writerHostId: "WIN00001",
                initiatorHostId: "WIN00001",
                activeFocusHostId: "MAC00001"
            ),
            context: macCtx,
            nowMs: 300
        )
        let legacyRecvFx = receiver.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 55,
                action: KvmControlSyncPayload.actionEmergencyReclaim,
                targetDisplayKey: "",
                reason: "emergency_reclaim"
            ),
            context: macCtx,
            nowMs: 320,
            hasActiveDrag: true
        )
        try kvmExpect(legacyRecvFx.contains(.notifyEmergencyReclaim(
            reason: "emergency_reclaim",
            initiatorHostId: "WIN00001",
            initiatorOs: "windows",
            cancelledItems: ["crossing", "cursor_lock", "held_inputs", "drag"]
        )))
    }

    // M5 Fix 1: 无辅助功能权限 crossing_mode_sync 拒绝入池 + 光标捕获安全铁闸
    test("Fix 1: 无辅助功能权限 crossing_mode_sync(active=true) 拒绝入池且光标捕获铁闸严防无 tap/无权限藏死光标") {
        // 1) 纯策略光标捕获铁闸：仅 axTrusted && hasActiveEventTap 同时为真时允许捕获
        try kvmExpectEqual(SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: false, hasActiveEventTap: false), false)
        try kvmExpectEqual(SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: false, hasActiveEventTap: true), false)
        try kvmExpectEqual(SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: true, hasActiveEventTap: false), false)
        try kvmExpectEqual(SoftKvmCursorCaptureGate.canCaptureCursor(axTrusted: true, hasActiveEventTap: true), true)

        // 2) 系统上下文切换门控：系统设置补授权或无权限/无 tap 严禁重申捕获
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                axTrusted: false,
                hasActiveEventTap: true,
                activatedBundleId: SoftKvmCursorCaptureGate.systemSettingsBundleId
            ),
            false
        )
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                axTrusted: true,
                hasActiveEventTap: false,
                activatedBundleId: "com.apple.finder"
            ),
            false
        )
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.canReassertOnWorkspaceContextChange(
                axTrusted: true,
                hasActiveEventTap: true,
                activatedBundleId: "com.apple.finder"
            ),
            true
        )

        // 3) 入站 crossing_mode_sync 门控判定：无权限回发 wireReason="peer_disabled" 防 Windows 重试风暴，本地日志诊断为 "ax_untrusted"
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                effectiveEnabled: true,
                axTrusted: false
            ),
            .reject(wireReason: SoftKvmToggleRejectReason.peerDisabled.rawValue, diagnosticReason: "ax_untrusted")
        )
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                effectiveEnabled: false,
                axTrusted: true
            ),
            .reject(wireReason: SoftKvmToggleRejectReason.peerDisabled.rawValue, diagnosticReason: "peer_disabled")
        )
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: false,
                effectiveEnabled: true,
                axTrusted: false
            ),
            .accept,
            "crossingActive=false must always be accepted even without AX permission"
        )
        try kvmExpectEqual(
            SoftKvmCursorCaptureGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                effectiveEnabled: true,
                axTrusted: true
            ),
            .accept
        )

        // 4) 状态机纵深防御：axTrusted == false 收到对端 v2 crossing_mode_sync(active=true) 停留在 .locked 并回发 peer_disabled
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC00001", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN00001", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC00001", anchorDisplay: macDisp, peerHostId: "WIN00001", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, role: .controller, localHostId: "MAC00001", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout)

        var sm = SoftKvmStateMachine()
        let incomingPoolOn = KvmControlSyncPayload(
            sessionId: 77,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 5000,
            kvmSymVer: 2,
            writerHostId: "WIN00001",
            initiatorHostId: "WIN00001",
            activeFocusHostId: "WIN00001"
        )
        let blockedFx = sm.handleIncomingControlSync(
            incomingPoolOn,
            context: macCtx,
            nowMs: 5000,
            axTrusted: false
        )
        try kvmExpectEqual(sm.state, .locked, "untrusted AX must stay in .locked and never enter .pooledRemoteFocus")
        try kvmExpect(
            blockedFx.contains {
                if case .sendControlSync(let p) = $0 {
                    return p.action == KvmControlSyncPayload.actionCrossingModeReject
                        && p.reason == SoftKvmToggleRejectReason.peerDisabled.rawValue
                }
                return false
            },
            "untrusted AX must reply crossing_mode_reject(peer_disabled)"
        )
        try kvmExpect(
            !blockedFx.contains {
                if case .captureLocalInput = $0 { return true }
                return false
            },
            "untrusted AX must never emit .captureLocalInput"
        )
    }

    // M5 Fix 3: 非安全停泊跨入首帧巨幅跳变熔断 + abort_safety 退出退避 + 原地停泊初期惯性零误重申
    test("Fix 3: 非安全停泊首帧巨幅伪跳变熔断、正常高速手扫零延迟放行、abort_safety 防 3ms 重入与初期惯性零误判") {
        // 1) 非安全停泊跨入后 dt=+363ms 首帧 (1788, -897) 必须被熔断丢弃
        let tEnter: UInt64 = 20_000_000_000
        var spikeFilter = KvmPostWarpDeltaFilter()
        spikeFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        try kvmExpect(!spikeFilter.isArmed, "in-place post-enter guard does not arm pendingWarp")
        try kvmExpect(spikeFilter.isPostEnterSpikeGuardArmed, "post-enter spike guard must be armed")
        try kvmExpectEqual(
            spikeFilter.shouldDrop(dx: 1788, dy: -897, eventTimestampNs: tEnter + 363_000_000),
            true,
            "first frame (1788, -897) at dt=+363ms must be dropped"
        )
        // 紧随其后的正常手扫立即零延迟放行
        try kvmExpectEqual(
            spikeFilter.shouldDrop(dx: -15, dy: 2, eventTimestampNs: tEnter + 367_000_000),
            false,
            "normal swipe (-15, 2) immediately after spike drop must pass"
        )
        try kvmExpectEqual(
            spikeFilter.shouldDrop(dx: -60, dy: 10, eventTimestampNs: tEnter + 371_000_000),
            false,
            "fast swipe (-60, 10) must pass"
        )

        // 2) 无伪跳变场景：跨入后正常高速物理手扫（abs <= 120 及边界 250）100% 零延迟放行，超时后自动解防
        var cleanFilter = KvmPostWarpDeltaFilter()
        cleanFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        let normalSwipes: [(Int32, Int32, UInt64)] = [
            (-15, 2, 10_000_000),
            (-60, 10, 18_000_000),
            (120, -90, 26_000_000),
            (-250, 250, 34_000_000),
        ]
        for (dx, dy, dt) in normalSwipes {
            try kvmExpectEqual(
                cleanFilter.shouldDrop(dx: dx, dy: dy, eventTimestampNs: tEnter + dt),
                false,
                "normal physical swipe (\(dx),\(dy)) must pass without delay"
            )
        }
        // 未观测过任何非零帧时，超过 600ms 窗口的首帧巨幅尖峰 (400, 0) 仍须拦截
        var delayedFirstFilter = KvmPostWarpDeltaFilter()
        delayedFirstFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        try kvmExpectEqual(
            delayedFirstFilter.shouldDrop(dx: 400, dy: 0, eventTimestampNs: tEnter + 650_000_000),
            true,
            "delayed first non-zero spike after 600ms with observedNonZeroFrames == 0 must be dropped"
        )
        try kvmExpect(delayedFirstFilter.isPostEnterSpikeGuardArmed)

        // 已观测至少 1 帧正常非零帧后，超过 600ms 窗口的大幅甩鼠 (400, 0) 必须放行并撤防
        var expiredFilter = KvmPostWarpDeltaFilter()
        expiredFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        try kvmExpectEqual(
            expiredFilter.shouldDrop(dx: -12, dy: 3, eventTimestampNs: tEnter + 20_000_000),
            false,
            "initial normal non-zero frame must pass"
        )
        try kvmExpectEqual(
            expiredFilter.shouldDrop(dx: 400, dy: 0, eventTimestampNs: tEnter + 650_000_000),
            false,
            "post-enter spike guard must auto-expire after 600ms once at least one non-zero frame was observed"
        )
        try kvmExpect(!expiredFilter.isPostEnterSpikeGuardArmed)

        // 3) abort_safety（preserveKvm=false）退出禁止立即重入自动合池，并建立 2.0s 冷却拦截滞后 sync；正常提交无缝续接
        let abortPlan = SoftKvmCalibrationPolicy.resolveCalibrationExitPoolPlan(
            preserveRequested: false,
            isKvmEnabled: true
        )
        try kvmExpectEqual(abortPlan.shouldPreserveSession, false)
        try kvmExpectEqual(abortPlan.shouldEvaluateAutoPoolImmediately, false, "abort_safety must not immediately re-evaluate auto-pool")
        try kvmExpect(abortPlan.autoPoolBackoffMs >= 1_500 && abortPlan.autoPoolBackoffMs <= 2_500, "abort_safety backoff must be 1.5s-2.5s")
        try kvmExpectEqual(abortPlan.suppressIncomingPoolSyncMs, abortPlan.autoPoolBackoffMs)

        let cooldownUntil: Int64 = 10_000 + abortPlan.suppressIncomingPoolSyncMs
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldSuppressIncomingPoolSyncDuringAbortCooldown(
                crossingActive: true,
                nowMs: 10_003,
                cooldownUntilMs: cooldownUntil
            ),
            true,
            "stale crossing_mode_sync(active=true) 3ms after abort_safety must be suppressed"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldSuppressIncomingPoolSyncDuringAbortCooldown(
                crossingActive: false,
                nowMs: 10_003,
                cooldownUntilMs: cooldownUntil
            ),
            false,
            "crossing_mode_sync(active=false) must never be suppressed"
        )
        try kvmExpectEqual(
            SoftKvmCalibrationPolicy.shouldSuppressIncomingPoolSyncDuringAbortCooldown(
                crossingActive: true,
                nowMs: cooldownUntil,
                cooldownUntilMs: cooldownUntil
            ),
            false,
            "incoming pool sync must recover once cooldown elapses"
        )

        let commitPlan = SoftKvmCalibrationPolicy.resolveCalibrationExitPoolPlan(
            preserveRequested: true,
            isKvmEnabled: true
        )
        try kvmExpectEqual(commitPlan.shouldPreserveSession, true)
        try kvmExpectEqual(commitPlan.shouldEvaluateAutoPoolImmediately, true)
        try kvmExpectEqual(commitPlan.autoPoolBackoffMs, 0)
        try kvmExpectEqual(commitPlan.suppressIncomingPoolSyncMs, 0)

        // 4) 原地停泊（非拖拽）跨入初期 <= 150ms 且 2~5pt（<= 16pt）边缘惯性零误重申，超过宽限窗且真正大幅漂移 (> 24pt) 正常触发
        var drift = KvmCursorDriftGuard()
        drift.markCaptured(atUptime: 500.0)
        // t+60ms: 初始停泊边 (-2557, 500)
        try kvmExpectEqual(
            drift.shouldReassert(eventLocation: CGPoint(x: -2557.0, y: 500.0), nowUptime: 500.060, hasActiveDeferredDrag: false),
            false
        )
        // t+95ms: WindowServer 残余惯性推到屏边 (-2560, 502)（位移 ~3.6pt <= 16pt）-> 不重申且平滑刷新基准
        try kvmExpectEqual(
            drift.shouldReassert(eventLocation: CGPoint(x: -2560.0, y: 502.0), nowUptime: 500.095, hasActiveDeferredDrag: false),
            false,
            "60-110ms edge inertia drift of 3.6pt must not trigger reassert"
        )
        // t+110ms: 再偏移 2pt 到 (-2560, 504)（距初基准 ~5pt <= 16pt）-> 仍不重申且基准平滑更新
        try kvmExpectEqual(
            drift.shouldReassert(eventLocation: CGPoint(x: -2560.0, y: 504.0), nowUptime: 500.110, hasActiveDeferredDrag: false),
            false,
            "110ms edge inertia drift of 5pt must not trigger reassert"
        )
        try kvmExpectEqual(drift.anchorEventLocation, CGPoint(x: -2560.0, y: 504.0))

        // t+180ms（超过 150ms 宽限窗）：距新基准仅移动 10pt（<= 24pt）-> 不触发
        try kvmExpectEqual(
            drift.shouldReassert(eventLocation: CGPoint(x: -2550.0, y: 504.0), nowUptime: 500.180, hasActiveDeferredDrag: false),
            false,
            "post-grace <= 24pt drift in in-place parking must not trigger"
        )
        // t+210ms（超过 150ms 宽限窗）：真正大幅离开停泊区 30pt（> 24pt）-> 触发一次 mode=onceOnly 重申
        try kvmExpectEqual(
            drift.shouldReassert(eventLocation: CGPoint(x: -2530.0, y: 504.0), nowUptime: 500.210, hasActiveDeferredDrag: false),
            true,
            "post-grace > 24pt real drift must trigger onceOnly reassert"
        )
        // 拖拽停泊模式（hasActiveDeferredDrag: true）仍保留 2.0pt / 80ms 严格保护
        var dragDrift = KvmCursorDriftGuard()
        dragDrift.markCaptured(atUptime: 600.0)
        try kvmExpectEqual(
            dragDrift.shouldReassert(eventLocation: CGPoint(x: -2558.0, y: 12.0), nowUptime: 600.090, hasActiveDeferredDrag: true),
            false
        )
        try kvmExpectEqual(
            dragDrift.shouldReassert(eventLocation: CGPoint(x: -2555.0, y: 12.0), nowUptime: 600.100, hasActiveDeferredDrag: true),
            true,
            "deferred drag parking must retain strict 2.0pt / 80ms drift protection"
        )
    }

    // Fix 3 (P1): Lock / SecureEventInput / Recent-Unlock 2000ms Local Focus Gate
    test("Fix 3 (P1): 锁屏、SecureEventInput 与解锁后 2000ms 本地焦点保护窗拦截对端 auto_pool（防 entry=nil 吞光标）") {
        // 1) Auto-pool blocking while locked/inactive or SecureEventInput enabled in .locked state
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.shouldBlockAutoPool(
                isScreenLockedOrSessionInactive: true,
                isSecureEventInputEnabled: false,
                isStateLocked: true
            ),
            true,
            "screen locked/session inactive must block auto-pool"
        )
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.shouldBlockAutoPool(
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: true,
                isStateLocked: true
            ),
            true,
            "IsSecureEventInputEnabled while .locked must block auto-pool"
        )
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.shouldBlockAutoPool(
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: false,
                isStateLocked: true
            ),
            false
        )

        // 2) Incoming crossing_mode_sync(active=true) rejected while screen is locked or SecureEventInput active
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: true,
                isSecureEventInputEnabled: false,
                nowMs: 10_000,
                recentUnlockLocalFocusUntilMs: 0,
                localHostId: "MAC-1",
                activeFocusHostId: "WIN-1",
                reason: "auto_pool"
            ),
            .reject(wireReason: "screen_locked", diagnosticReason: "screen_locked_or_session_inactive")
        )
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: true,
                nowMs: 10_000,
                recentUnlockLocalFocusUntilMs: 0,
                localHostId: "MAC-1",
                activeFocusHostId: "WIN-1",
                reason: "auto_pool"
            ),
            .reject(wireReason: "secure_input", diagnosticReason: "secure_event_input_enabled")
        )

        // 3) Within 2000ms after unlock, unsolicited peer auto_pool with activeFocusHostId=peer MUST be rejected
        let unlockAtMs: Int64 = 50_000
        let guardUntilMs = unlockAtMs + SoftKvmSessionUnlockGate.defaultRecentUnlockLocalFocusWindowMs
        try kvmExpectEqual(guardUntilMs, 52_000)
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: false,
                nowMs: 50_150,
                recentUnlockLocalFocusUntilMs: guardUntilMs,
                localHostId: "MAC-1",
                activeFocusHostId: "WIN-1",
                reason: "auto_pool"
            ),
            .reject(wireReason: "recent_unlock_local_focus", diagnosticReason: "recent_unlock_local_focus_guard")
        )

        // 4) Sync claiming focus for local Mac (or crossingActive=false, or after 2000ms window expires) MUST be allowed
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: false,
                nowMs: 50_150,
                recentUnlockLocalFocusUntilMs: guardUntilMs,
                localHostId: "MAC-1",
                activeFocusHostId: "MAC-1",
                reason: "auto_pool"
            ),
            .allow
        )
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: false,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: true,
                isSecureEventInputEnabled: true,
                nowMs: 50_150,
                recentUnlockLocalFocusUntilMs: guardUntilMs,
                localHostId: "MAC-1",
                activeFocusHostId: "WIN-1",
                reason: "auto_pool"
            ),
            .allow
        )
        try kvmExpectEqual(
            SoftKvmSessionUnlockGate.evaluateIncomingCrossingModeSync(
                crossingActive: true,
                isStateLocked: true,
                isScreenLockedOrSessionInactive: false,
                isSecureEventInputEnabled: false,
                nowMs: 52_000,
                recentUnlockLocalFocusUntilMs: guardUntilMs,
                localHostId: "MAC-1",
                activeFocusHostId: "WIN-1",
                reason: "auto_pool"
            ),
            .allow
        )
    }

    // M5-1: Transport-level 0x32 keepalive tracker immunizes watchdog against main-queue stalls
    test("M5-1: 传输层鲜活 0x32 保活追踪器解析与免疫主队列卡顿误触发 watchdog_timeout") {
        let tracker = SoftKvmTransportKeepaliveTracker()

        // Short / malformed / zero-session / truncated-event payloads must be rejected
        try kvmExpectEqual(tracker.recordValidRawBatchPayload(Data([0x00, 0x00, 0x00, 0x07]), monoMs: 1_000), nil)
        let zeroSessionPayload = try KvmInputBatchCodec.encode(KvmInputBatch(sessionId: 0, flags: [.keepalive], events: []))
        try kvmExpectEqual(tracker.recordValidRawBatchPayload(zeroSessionPayload, monoMs: 1_000), nil)
        var truncatedEventPayload = Data([0x00, 0x00, 0x00, 0x09, 0x00, 0x02, 0x00, 0x00]) // claims 2 events (24 bytes) but only header
        truncatedEventPayload.append(Data(repeating: 0, count: 12)) // only 1 event
        try kvmExpectEqual(tracker.recordValidRawBatchPayload(truncatedEventPayload, monoMs: 1_000), nil)
        try kvmExpectEqual(tracker.hasFreshActivity(forSessionId: 9, nowMonoMs: 1_050), false)

        // Valid BE sessionId payload succeeds (including Data slice with non-zero startIndex)
        let validKeepalive = try KvmInputBatchCodec.encode(KvmInputBatch(sessionId: 42, flags: [.keepalive], events: []))
        var prefixed = Data([0xDE, 0xAD])
        prefixed.append(validKeepalive)
        let slice = prefixed.dropFirst(2)
        try kvmExpectEqual(tracker.recordValidRawBatchPayload(slice, monoMs: 5_000), 42)
        try kvmExpectEqual(tracker.hasFreshActivity(forSessionId: 42, nowMonoMs: 6_500), true)
        try kvmExpectEqual(tracker.hasFreshActivity(forSessionId: 42, nowMonoMs: 6_501), false)
        try kvmExpectEqual(tracker.hasFreshActivity(forSessionId: 41, nowMonoMs: 5_100), false)

        // State machine tick: > 1500ms stale in sweep tracker, but transportFreshForActiveSession=true keeps pooledLocalFocus
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 42, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 120, entryY: 120, swapCmdCtrl: false, tsMs: 10_000)
        _ = sm.handleIncomingCrossEnter(enter, context: ctx, nowMs: 10_000)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.remoteSessionWatchdogArmed, true)

        // 2200ms elapsed (> 1500ms), but transport layer has fresh 0x32 for session 42 -> must NOT trigger watchdog_timeout
        let fx = sm.tick(nowMs: 12_200, context: ctx, transportFreshForActiveSession: true, mainThreadStallRecovered: false)
        try kvmExpect(fx.isEmpty, "transport-fresh 0x32 must prevent watchdog_timeout")
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        try kvmExpectEqual(sm.controlledSweepTracker.lastActivityMs, 12_200, "transport-fresh tick must touch sweep tracker")
    }

    // M5-2: Main-thread stall recovery guard prevents false timeout on first tick and during grace window, then still catches true disconnect
    test("M5-2: 主线程长阻塞刚恢复时首帧与宽限窗内不误杀，宽限窗满后真实断联仍触发 watchdog_timeout") {
        var guardState = SoftKvmHeartbeatStallGuard()
        // First tick after init/reset must never report stall
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 10_000), false)
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 10_050), false)
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 10_550), false) // exactly 500ms -> not > 500ms
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 11_051), true)  // 501ms -> stall recovered!
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 11_100), false)
        // Resetting clears previous timestamp so idle 2000ms gap does not false-trigger
        guardState.reset()
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 20_000), false)
        // Resetting with explicit baseline catches stall immediately on first tick
        guardState.reset(nowMonoMs: 30_000)
        try kvmExpectEqual(guardState.observeFastWatchdogTick(nowMonoMs: 31_800), true)

        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 11, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 100, entryY: 100, swapCmdCtrl: false, tsMs: 1_000)
        _ = sm.handleIncomingCrossEnter(enter, context: ctx, nowMs: 1_000)
        _ = sm.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 11, flags: [], events: [.key(hidUsage: 0x04, isDown: true)]),
            context: ctx,
            nowMs: 1_050
        )

        // Main thread stalled for 2000ms until nowMs=3050 (> 1500ms); stall recovery opens 1500ms grace window until 4550
        let firstTickFx = sm.tick(nowMs: 3_050, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: true)
        try kvmExpect(firstTickFx.isEmpty, "stall-recovered first tick must not false-kill")
        try kvmExpectEqual(sm.state, .pooledLocalFocus)

        // Still inside grace window -> must not kill
        let midGraceFx = sm.tick(nowMs: 4_500, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: false)
        try kvmExpect(midGraceFx.isEmpty, "tick within grace window must wait for queued 0x32")
        try kvmExpectEqual(sm.state, .pooledLocalFocus)

        // After grace window expires with still no 0x32 -> true disconnect must trigger watchdog_timeout + KeyUpSweep
        let expiredFx = sm.tick(nowMs: 4_551, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: false)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(expiredFx.contains(.executeLocalKeyUpSweep(keys: [0x04], buttons: [])), "expired grace must sweep held keys")
        try kvmExpect(expiredFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionEmergencyReclaim && p.reason == "watchdog_timeout"
            }
            return false
        }, "expired grace must send watchdog_timeout emergency_reclaim")
    }

    // M5-3: True disconnect > 1500ms without 0x32 still triggers watchdog_timeout + KeyUpSweep + sets local focus guard
    test("M5-3: 真实断联 > 1500ms 无 0x32 准确触发 watchdog_timeout、防粘键释放并置位本地焦点保护窗") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC", localTopology: macTopo, peerTopology: winTopo)

        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 19, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 120, entryY: 120, swapCmdCtrl: false, tsMs: 5_000)
        _ = sm.handleIncomingCrossEnter(enter, context: ctx, nowMs: 5_000)
        _ = sm.handleIncomingInputBatch(
            KvmInputBatch(sessionId: 19, flags: [], events: [
                .key(hidUsage: HidKeyMap.Usage.leftControl, isDown: true),
                .key(hidUsage: 0x06, isDown: true), // 'C'
                .mouseButton(.left, isDown: true),
            ]),
            context: ctx,
            nowMs: 5_100
        )

        let fx = sm.tick(nowMs: 6_601, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: false)
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpect(fx.contains(.executeLocalKeyUpSweep(
            keys: [0x06, HidKeyMap.Usage.leftControl],
            buttons: [KvmMouseButton.left.rawValue]
        )))
        try kvmExpect(fx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.sessionId == 19
                    && p.action == KvmControlSyncPayload.actionEmergencyReclaim
                    && p.reason == "watchdog_timeout"
            }
            return false
        })
        try kvmExpectEqual(sm.recentLocalFocusGuardUntilMs, 6_601 + SoftKvmWireConstants.autoPoolLocalFocusGuardMs)
    }

    // M5-4: auto_pool focus-steal prevention in .locked state + dual-host 0-ping-pong convergence
    test("M5-4: .locked 保护窗与本地物理活跃态拦截对端 auto_pool(focus=peer) 并与对端零乒乓收敛") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "WIN-HOST", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, localOs: "windows", peerOs: "macos")

        // 4a) Mac falls back from pooledLocalFocus via watchdog_timeout; 1.1s later peer sends auto_pool(focus=peer)
        var macSM = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(sessionId: 30, fromHostId: "WIN-HOST", targetDisplayKey: "mac-1", entryX: 120, entryY: 120, swapCmdCtrl: false, tsMs: 10_000)
        _ = macSM.handleIncomingCrossEnter(enter, context: macCtx, nowMs: 10_000)
        let wdFx = macSM.tick(nowMs: 11_600, context: macCtx)
        try kvmExpectEqual(macSM.state, .locked)
        try kvmExpect(!wdFx.isEmpty)

        // Simulate peer echoing crossing_mode_sync(active=false, reason="watchdog_timeout") before auto_pool
        _ = macSM.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 30,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: false,
                cursorLockedOnPeer: false,
                reason: "watchdog_timeout",
                epochMs: 11_610,
                kvmSymVer: 2,
                writerHostId: "WIN-HOST",
                initiatorHostId: "",
                activeFocusHostId: ""
            ),
            context: macCtx,
            nowMs: 11_620
        )

        // Peer (Windows) auto-pools itself at 12_700 (1.1s after watchdog fallback)
        var winSM = SoftKvmStateMachine()
        let winAutoFx = winSM.reconcileAutoPool(context: winCtx, cursor: CGPoint(x: 500, y: 500), nowMs: 12_700)
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        guard let peerAutoSync = winAutoFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected peer auto_pool crossing_mode_sync")
        }
        try kvmExpectEqual(peerAutoSync.reason, "auto_pool")
        try kvmExpectEqual(peerAutoSync.activeFocusHostId, "WIN-HOST")

        // Feed peer's auto_pool to Mac -> Mac MUST keep local focus, emit NO .captureLocalInput, reply auto_pool_keep_focus
        let macReplyFx = macSM.handleIncomingControlSync(peerAutoSync, context: macCtx, nowMs: 12_710)
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpectEqual(macSM.ledger.activeFocusHostId, "MAC-HOST")
        try kvmExpect(!macReplyFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        }, "protected local focus must NOT capture/hide local cursor")
        guard let keepFocusSync = macReplyFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected auto_pool_keep_focus reply")
        }
        try kvmExpectEqual(keepFocusSync.reason, "auto_pool_keep_focus")
        try kvmExpectEqual(keepFocusSync.activeFocusHostId, "MAC-HOST")
        try kvmExpectEqual(keepFocusSync.crossingActive, true)
        try kvmExpect((keepFocusSync.epochMs ?? 0) >= (peerAutoSync.epochMs ?? 0) + 1)

        // 4c) Feed Mac's auto_pool_keep_focus back to Windows -> Windows converges to pooledRemoteFocus with 0 ping-pong
        let winConvergeFx = winSM.handleIncomingControlSync(keepFocusSync, context: winCtx, nowMs: 12_720)
        try kvmExpect(winSM.state.isPooledRemoteFocus, "peer must converge to pooledRemoteFocus on auto_pool_keep_focus")
        try kvmExpect(!winConvergeFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync
            }
            return false
        }, "peer must NOT bounce back another crossing_mode_sync (0 ping-pong)")

        // 4b) Mac in .locked with recent local physical input within 5s also intercepts peer auto_pool
        var activeMacSM = SoftKvmStateMachine()
        activeMacSM.recordLocalPhysicalInput(nowMs: 20_000)
        let incomingAuto = KvmControlSyncPayload(
            sessionId: 55,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 23_000,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST"
        )
        let activeReplyFx = activeMacSM.handleIncomingControlSync(incomingAuto, context: macCtx, nowMs: 23_000)
        try kvmExpectEqual(activeMacSM.state, .pooledLocalFocus)
        try kvmExpect(!activeReplyFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })
        try kvmExpect(activeReplyFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync
                    && p.reason == "auto_pool_keep_focus"
                    && p.activeFocusHostId == "MAC-HOST"
                    && (p.epochMs ?? 0) >= 23_001
            }
            return false
        })
    }

    // M5-5: Boundary exemptions (0 active local display, explicit toggle_on, locked/secure input)
    test("M5-5: 边界豁免（0 活跃本机屏、显式 toggle_on、锁屏或 SecureEventInput）不误触发防抢焦点") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let headlessMacTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])

        // 1) Headless 0-display Mac MUST NOT intercept peer auto_pool even with recent physical input
        let headlessCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", localTopology: headlessMacTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")
        var headlessSM = SoftKvmStateMachine()
        headlessSM.recordLocalPhysicalInput(nowMs: 10_000)
        let peerAuto = KvmControlSyncPayload(
            sessionId: 71,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 10_500,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST"
        )
        let headlessFx = headlessSM.handleIncomingControlSync(peerAuto, context: headlessCtx, nowMs: 10_500)
        try kvmExpect(headlessSM.state.isPooledRemoteFocus, "headless 0-display host must enter pooledRemoteFocus")
        try kvmExpect(headlessFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })

        // 2) Explicit toggle_on MUST NOT be intercepted even inside local focus guard window
        let normalCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")
        var toggleSM = SoftKvmStateMachine()
        toggleSM.recordLocalPhysicalInput(nowMs: 10_000)
        let explicitToggleOn = KvmControlSyncPayload(
            sessionId: 72,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "toggle_on",
            epochMs: 10_500,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST"
        )
        let toggleFx = toggleSM.handleIncomingControlSync(explicitToggleOn, context: normalCtx, nowMs: 10_500)
        try kvmExpect(toggleSM.state.isPooledRemoteFocus, "explicit toggle_on must not be intercepted")
        try kvmExpect(!toggleFx.contains {
            if case .sendControlSync(let p) = $0 { return p.reason == "auto_pool_keep_focus" }
            return false
        })

        // 3) Screen locked or SecureEventInput enabled MUST NOT steal focus into pooledLocalFocus
        let lockedCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-HOST",
            localTopology: macTopo,
            peerTopology: winTopo,
            isScreenLockedOrSessionInactive: true,
            isSecureEventInputEnabled: false,
            localOs: "macos",
            peerOs: "windows"
        )
        var lockedSM = SoftKvmStateMachine()
        lockedSM.recordLocalPhysicalInput(nowMs: 10_000)
        let lockedFx = lockedSM.handleIncomingControlSync(peerAuto, context: lockedCtx, nowMs: 10_500)
        try kvmExpect(!lockedSM.state.isPooledLocalFocus, "screen-locked host must not steal focus into pooledLocalFocus")
        try kvmExpect(!lockedFx.contains {
            if case .sendControlSync(let p) = $0 { return p.reason == "auto_pool_keep_focus" }
            return false
        })

        let secureCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-HOST",
            localTopology: macTopo,
            peerTopology: winTopo,
            isScreenLockedOrSessionInactive: false,
            isSecureEventInputEnabled: true,
            localOs: "macos",
            peerOs: "windows"
        )
        var secureSM = SoftKvmStateMachine()
        secureSM.recordLocalPhysicalInput(nowMs: 10_000)
        let secureFx = secureSM.handleIncomingControlSync(peerAuto, context: secureCtx, nowMs: 10_500)
        try kvmExpect(!secureSM.state.isPooledLocalFocus, "SecureEventInput host must not steal focus into pooledLocalFocus")
        try kvmExpect(!secureFx.contains {
            if case .sendControlSync(let p) = $0 { return p.reason == "auto_pool_keep_focus" }
            return false
        })
    }

    // M5-6: MainRunLoopDispatcher.performOnMainRunLoop does NOT block DispatchQueue.main during nested modalPanel RunLoop
    test("M5-6: MainRunLoopDispatcher.performOnMainRunLoop 在模态 RunLoop 期间不阻塞 DispatchQueue.main 与主队列定时器") {
        let modalMode = CFRunLoopMode("NSModalPanelRunLoopMode" as CFString)
        CFRunLoopAddCommonMode(CFRunLoopGetMain(), modalMode)

        var modalFinished = false
        var asyncRanDuringModal = false
        var timerFiresDuringModal = 0
        var queuedCommandRanDuringModal = false
        var queuedCommandRanAfterModal = false
        var timerRef: DispatchSourceTimer?

        MainRunLoopDispatcher.performOnMainRunLoop {
            // Queue a second defaultMode UI command; it must serialize AFTER modal exits (no reentrancy)
            MainRunLoopDispatcher.performOnMainRunLoop {
                if !modalFinished {
                    queuedCommandRanDuringModal = true
                } else {
                    queuedCommandRanAfterModal = true
                }
            }

            // Enqueue DispatchQueue.main.async work and a strict main-queue DispatchSourceTimer
            DispatchQueue.main.async {
                if !modalFinished {
                    asyncRanDuringModal = true
                }
            }
            let timer = DispatchSource.makeTimerSource(flags: .strict, queue: .main)
            timer.schedule(deadline: .now() + .milliseconds(20), repeating: .milliseconds(20), leeway: .milliseconds(2))
            timer.setEventHandler {
                if !modalFinished {
                    timerFiresDuringModal += 1
                }
            }
            timerRef = timer
            timer.resume()

            // Simulate NSAlert.runModal() running the .modalPanel RunLoop until main queue & timer progress
            let minModalEnd = CFAbsoluteTimeGetCurrent() + 0.06
            let maxModalEnd = CFAbsoluteTimeGetCurrent() + 1.0
            while CFAbsoluteTimeGetCurrent() < maxModalEnd {
                if CFAbsoluteTimeGetCurrent() >= minModalEnd && asyncRanDuringModal && timerFiresDuringModal >= 2 {
                    break
                }
                let remaining = min(0.02, max(0.005, maxModalEnd - CFAbsoluteTimeGetCurrent()))
                _ = CFRunLoopRunInMode(modalMode, remaining, true)
            }
            modalFinished = true
            timer.cancel()
            timerRef = nil
        }

        // Pump defaultMode RunLoop until both outer modal block and serialized follow-up command finish
        let waitDeadline = CFAbsoluteTimeGetCurrent() + 1.0
        while (!modalFinished || !queuedCommandRanAfterModal) && CFAbsoluteTimeGetCurrent() < waitDeadline {
            _ = CFRunLoopRunInMode(.defaultMode, 0.02, true)
        }
        _ = timerRef

        try kvmExpect(modalFinished, "modal RunLoop block must have completed")
        try kvmExpect(asyncRanDuringModal, "DispatchQueue.main.async must run while .modalPanel RunLoop is active")
        try kvmExpect(timerFiresDuringModal >= 2, "DispatchSourceTimer(queue: .main) must fire repeatedly during .modalPanel RunLoop, got \(timerFiresDuringModal)")
        try kvmExpect(!queuedCommandRanDuringModal, "follow-up defaultMode command must not reenter during .modalPanel")
        try kvmExpect(queuedCommandRanAfterModal, "follow-up defaultMode command must execute after .modalPanel exits")
    }

    test("M5-7: Repeated mainThreadStallRecovered does not infinitely renew watchdog grace & advancePoolEpochWatermark blocks stale peer sync") {
        // 1) Repeated mainThreadStallRecovered cannot infinitely postpone real watchdog_timeout
        var sm = SoftKvmStateMachine()
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "mac-a", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "win-b", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "mac-a",
            peerHostName: "Win",
            localTopology: macTopo,
            peerTopology: winTopo,
            localOs: "macos",
            peerOs: "windows"
        )
        let enter = KvmCrossEnterPayload(
            sessionId: 77,
            fromHostId: "win-b",
            targetDisplayKey: "mac-1",
            entryX: 100,
            entryY: 100,
            swapCmdCtrl: true,
            tsMs: 10_000
        )
        _ = sm.handleIncomingCrossEnter(enter, context: ctx, nowMs: 10_000)
        // First stall recovery at 12_000 opens a single 1500ms grace window (until 13_500)
        let fx1 = sm.tick(nowMs: 12_000, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: true)
        try kvmExpect(fx1.isEmpty, "first stall recovery tick must grant grace window")
        // Second stall recovery at 12_800 must NOT renew grace window beyond 13_500
        let fx2 = sm.tick(nowMs: 12_800, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: true)
        try kvmExpect(fx2.isEmpty, "still inside original grace window at 12_800")
        // Past 13_500 with no fresh 0x32 (even if stallRecovered repeats): real watchdog_timeout MUST fire
        let fx3 = sm.tick(nowMs: 13_501, context: ctx, transportFreshForActiveSession: false, mainThreadStallRecovered: true)
        try kvmExpectEqual(sm.state, .locked, "watchdog_timeout must fire after single grace window expires")
        let hasTimeout = fx3.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionEmergencyReclaim && p.reason == "watchdog_timeout"
            }
            return false
        }
        try kvmExpect(hasTimeout, "must emit watchdog_timeout after unrenewed grace expires")

        // 2) advancePoolEpochWatermark prevents split-brain from stale in-flight peer sync
        _ = sm.reconcileAutoPool(context: ctx, cursor: CGPoint(x: 500, y: 500), nowMs: 20_000, isCalibrating: false, axTrusted: true)
        sm.advancePoolEpochWatermark(50_000)
        try kvmExpectEqual(sm.ledger.poolEpochMs, 50_000)
        try kvmExpectEqual(sm.lastCrossingSyncEpochMs, 50_000)
        let stalePeerSync = KvmControlSyncPayload(
            sessionId: 88,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 49_999,
            kvmSymVer: 2,
            writerHostId: "win-b",
            initiatorHostId: "win-b",
            activeFocusHostId: "win-b"
        )
        let staleFx = sm.handleIncomingControlSync(stalePeerSync, context: ctx, nowMs: 20_050, preferredReturnPoint: nil, localCursor: nil)
        try kvmExpect(staleFx.isEmpty, "stale epoch < advanced watermark must be ignored")
        try kvmExpect(sm.state.isPooledLocalFocus, "local focus must stay intact after stale sync")
    }

    // M5 Fix: PendingPostEnterSpikeGuard 首帧解绑尖峰跨时保护（Case M1 / M2 / M3 / M4）
    test("Case M1: >600ms（1751.7ms / 30s / 300s，含零位移帧）延迟首帧解绑尖峰精准拦截并随后立即撤防") {
        let tEnter: UInt64 = 50_000_000_000
        let cases: [(delayNs: UInt64, dx: Int32, dy: Int32, label: String)] = [
            (1_751_700_000, -282, -13, "1751.7ms"),
            (30_000_000_000, -530, 205, "30s"),
            (300_000_000_000, -921, 1051, "300s"),
        ]
        for c in cases {
            var filter = KvmPostWarpDeltaFilter()
            filter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
            try kvmExpectEqual(filter.shouldDrop(dx: 0, dy: 0, eventTimestampNs: tEnter + 500_000_000), false, "\(c.label) zero frame at 500ms")
            try kvmExpectEqual(filter.shouldDrop(dx: 0, dy: 0, eventTimestampNs: tEnter + c.delayNs - 2_000_000), false, "\(c.label) zero frame before spike")
            try kvmExpect(filter.isPostEnterSpikeGuardArmed, "\(c.label) zero frames must not disarm guard")

            try kvmExpectEqual(
                filter.shouldDrop(dx: c.dx, dy: c.dy, eventTimestampNs: tEnter + c.delayNs),
                true,
                "\(c.label) delayed first spike (\(c.dx), \(c.dy)) must be dropped"
            )
            try kvmExpect(filter.isPostEnterSpikeGuardArmed, "\(c.label) tail window must remain armed after first delayed spike")

            try kvmExpectEqual(
                filter.shouldDrop(dx: -1, dy: -1, eventTimestampNs: tEnter + c.delayNs + 4_000_000),
                false,
                "\(c.label) normal frame (-1, -1) at +4ms must pass"
            )
            try kvmExpect(!filter.isPostEnterSpikeGuardArmed, "\(c.label) normal frame after delayed spike must immediately disarm guard")

            try kvmExpectEqual(
                filter.shouldDrop(dx: -360, dy: 45, eventTimestampNs: tEnter + c.delayNs + 12_000_000),
                false,
                "\(c.label) fast flick (-360, 45) at +12ms must pass without false drop"
            )
        }
    }

    test("Case M2: >600ms（2s / 5s）首帧即为正常小位移立即放行并当场撤防，紧接甩鼠零误杀") {
        let tEnter: UInt64 = 60_000_000_000
        for delayNs: UInt64 in [2_000_000_000, 5_000_000_000] {
            var filter = KvmPostWarpDeltaFilter()
            filter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
            try kvmExpectEqual(filter.shouldDrop(dx: 0, dy: 0, eventTimestampNs: tEnter + 1_000_000_000), false)
            try kvmExpectEqual(
                filter.shouldDrop(dx: -8, dy: 3, eventTimestampNs: tEnter + delayNs),
                false,
                "first normal frame (-8, 3) must pass"
            )
            try kvmExpect(!filter.isPostEnterSpikeGuardArmed, "first normal frame past 600ms must immediately disarm guard")
            try kvmExpectEqual(
                filter.shouldDrop(dx: 320, dy: -40, eventTimestampNs: tEnter + delayNs + 8_000_000),
                false,
                "fast flick (320, -40) at +8ms must pass"
            )
        }
    }

    test("Case M3: >600ms 首帧尖峰后 80ms 内第 2 帧回弹尖峰被吞并达上限撤防，超 80ms 尾窗自动到期") {
        let tEnter: UInt64 = 70_000_000_000
        // 1) 80ms 尾窗内第 2 帧连续尖峰被吞，达到 maxConsecutivePostWindowSpikes=2 后自动撤防
        var reboundFilter = KvmPostWarpDeltaFilter()
        reboundFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        try kvmExpectEqual(
            reboundFilter.shouldDrop(dx: -921, dy: 1051, eventTimestampNs: tEnter + 1_800_000_000),
            true,
            "first delayed spike must be dropped"
        )
        try kvmExpect(reboundFilter.isPostEnterSpikeGuardArmed)
        try kvmExpectEqual(
            reboundFilter.shouldDrop(dx: 410, dy: -330, eventTimestampNs: tEnter + 1_806_000_000),
            true,
            "second rebound spike within 80ms tail window must be dropped"
        )
        try kvmExpect(!reboundFilter.isPostEnterSpikeGuardArmed, "guard must disarm after 2 consecutive post-window spikes")
        try kvmExpectEqual(
            reboundFilter.shouldDrop(dx: 500, dy: 0, eventTimestampNs: tEnter + 1_812_000_000),
            false,
            "third frame after hitting consecutive cap must pass"
        )

        // 2) 首帧尖峰后超过 80ms（100ms）尾窗自动到期撤防
        var expiredTailFilter = KvmPostWarpDeltaFilter()
        expiredTailFilter.armPostEnterSpikeGuard(enterTimestampNs: tEnter)
        try kvmExpectEqual(
            expiredTailFilter.shouldDrop(dx: -921, dy: 1051, eventTimestampNs: tEnter + 1_800_000_000),
            true
        )
        try kvmExpect(expiredTailFilter.isPostEnterSpikeGuardArmed)
        try kvmExpectEqual(
            expiredTailFilter.shouldDrop(dx: 410, dy: -330, eventTimestampNs: tEnter + 1_900_000_000),
            false,
            "spike arriving 100ms (> 80ms tail window) after first delayed spike must pass"
        )
        try kvmExpect(!expiredTailFilter.isPostEnterSpikeGuardArmed, "tail window must auto-expire after 80ms")
    }

    test("Case M4: arm 与 armPostEnterSpikeGuard 互不覆盖，disarmPostEnterSpikeGuard 仅卸除跨入尖峰守卫") {
        let t0: UInt64 = 80_000_000_000
        var filter = KvmPostWarpDeltaFilter()
        filter.arm(from: CGPoint(x: 1000, y: 500), to: CGPoint(x: 2, y: 0), warpTimestampNs: t0)
        filter.armPostEnterSpikeGuard(enterTimestampNs: t0)
        try kvmExpect(filter.isArmed, "armPostEnterSpikeGuard must not clear pendingWarp")
        try kvmExpect(filter.isPostEnterSpikeGuardArmed, "post-enter spike guard must remain armed")

        // 模拟漂移重申再次调用 arm(...)
        filter.arm(from: CGPoint(x: 100, y: 100), to: CGPoint(x: 2, y: 0), warpTimestampNs: t0 + 100_000_000)
        try kvmExpect(filter.isArmed)
        try kvmExpect(filter.isPostEnterSpikeGuardArmed, "arm must not clear pendingPostEnterSpike")
        try kvmExpectEqual(filter.pendingPostEnterSpike?.enterTimestampNs, t0)

        filter.disarmPostEnterSpikeGuard()
        try kvmExpect(!filter.isPostEnterSpikeGuardArmed, "disarmPostEnterSpikeGuard must clear pendingPostEnterSpike")
        try kvmExpect(filter.isArmed, "disarmPostEnterSpikeGuard must not clear pendingWarp")
        try kvmExpectEqual(
            filter.shouldDrop(dx: -98, dy: -100, eventTimestampNs: t0 + 102_000_000),
            true,
            "pendingWarp must still drop its expected warp jump after disarmPostEnterSpikeGuard"
        )
        try kvmExpect(!filter.isArmed)
    }

    // MARK: - Mission 2 (W / R / D) 全链路回归测试

    test("Mac 滚轮与触控板可分别反转，平滑只影响离散滚轮，不改动系统设置") {
        let suite = "MiDisplay.WheelTests." + UUID().uuidString
        guard let defaults = UserDefaults(suiteName: suite) else {
            throw SoftKvmTestError(description: "cannot create wheel test defaults")
        }
        defer { defaults.removePersistentDomain(forName: suite) }
        defaults.set(true, forKey: "com.apple.swipescrolldirection")
        var options = MacWheelOptions(defaults: defaults)
        try kvmExpect(!options.active)
        var playback = MacWheelPlayback()
        let local = KvmWheelFrame(localX: 8, localY: -30, location: .zero, flags: [])!
        var accumulator = KvmScrollWheelAccumulator()
        let remote = KvmWheelFrame(
            event: .mouseWheel(dx: 0, dy: 120, isContinuous: false),
            accumulator: &accumulator, location: .zero, flags: []
        )!
        let pad = KvmWheelFrame(
            event: .mouseWheel(dx: 8, dy: -40, isContinuous: true),
            accumulator: &accumulator, location: .zero, flags: []
        )!
        try kvmExpectEqual(playback.push(local, options: options, nowUs: 0)?.deltaY, -30)
        try kvmExpectEqual(playback.push(remote, options: options, nowUs: 1)?.deltaY, 30)
        for reverse in [false, true] {
            for trackpadReverse in [false, true] {
                options.reverse = reverse
                options.trackpadReverse = trackpadReverse
                options.save(to: defaults)
                try kvmExpectEqual(MacWheelOptions(defaults: defaults), options)
                try kvmExpectEqual(options.active, reverse || trackpadReverse)
                let mouse = playback.push(local, options: options, nowUs: 2)
                let touch = playback.push(pad, options: options, nowUs: 3)
                try kvmExpectEqual(mouse?.deltaX, 8)
                try kvmExpectEqual(mouse?.deltaY, reverse ? 30 : -30)
                try kvmExpectEqual(touch?.deltaX, 2)
                try kvmExpectEqual(touch?.deltaY, trackpadReverse ? 10 : -10)
                try kvmExpectEqual(playback.push(remote, options: options, nowUs: 3)?.deltaY, reverse ? -30 : 30)
                try kvmExpect(!playback.hasPending)
            }
        }
        options.reverse = true
        options.trackpadReverse = false
        options.smooth = true
        options.save(to: defaults)
        try kvmExpectEqual(MacWheelOptions(defaults: defaults), options)
        try kvmExpect(defaults.bool(forKey: "com.apple.swipescrolldirection"))
        let first = playback.push(remote, options: options, nowUs: 4)!
        try kvmExpect(first.deltaY < 0 && first.deltaY > -30 && playback.hasPending)
        // 接管时不能把上一只鼠标的余量带到新目标。
        let handoff = playback.push(local, options: options, nowUs: 5)!
        let end = playback.tick(nowUs: 150_000)!
        try kvmExpectEqual(handoff.deltaY + end.deltaY, 30)
        try kvmExpect(!playback.hasPending)
        _ = playback.push(remote, options: options, nowUs: 160_000)
        try kvmExpectEqual(playback.push(pad, options: options, nowUs: 161_000)?.deltaY, -10)
        try kvmExpect(!playback.hasPending)
        options.trackpadReverse = true
        try kvmExpectEqual(playback.push(pad, options: options, nowUs: 161_500)?.deltaY, 10)
        try kvmExpect(!playback.hasPending)
        for modifier in [CGEventFlags.maskControl, .maskCommand, .maskAlternate, .maskShift] {
            let zoom = KvmWheelFrame(localX: 0, localY: 30, location: .zero, flags: modifier)!
            try kvmExpectEqual(playback.push(zoom, options: options, nowUs: 162_000)?.deltaY, 30)
            try kvmExpect(!options.shouldReverse(continuous: true, flags: modifier))
            try kvmExpect(!playback.hasPending)
        }
        options.reverse = false
        let smoothOnly = playback.push(local, options: options, nowUs: 163_000)!
        try kvmExpect(smoothOnly.deltaY < 0 && smoothOnly.deltaY > -30)
        playback.reset()
        try kvmExpect(playback.tick(nowUs: 300_000) == nil)
    }

    test("Mac 原生反转保留触控板横向增量、相位、计数和精度，忽略本应用回投") {
        guard let event = CGEvent(
            scrollWheelEvent2Source: CGEventSource(stateID: .privateState), units: .pixel,
            wheelCount: 2, wheel1: -12, wheel2: 6, wheel3: 0
        ) else { throw SoftKvmTestError(description: "missing trackpad CGEvent") }
        event.flags = []
        event.setIntegerValueField(.scrollWheelEventDeltaAxis1, value: -1)
        event.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: -1.25)
        // CoreGraphics 修改 DeltaAxis1 会联动覆写 FixedPt/PointDeltaAxis1，需在之后恢复像素增量。
        event.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: -12)
        event.setIntegerValueField(.scrollWheelEventScrollCount, value: 7)
        event.setIntegerValueField(.scrollWheelEventMomentumPhase, value: 2)
        let fixed = event.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1)
        MacWheelOptions.reverseVerticalScroll(event, continuous: true)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventDeltaAxis1), 1)
        try kvmExpectEqual(event.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1), -fixed)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventPointDeltaAxis1), 12)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventPointDeltaAxis2), 6)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventScrollCount), 7)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventMomentumPhase), 2)
        event.setIntegerValueField(.eventSourceUserData, value: SoftKvmWireConstants.selfInjectedMagicTag)
        var options = MacWheelOptions()
        options.reverse = true
        options.trackpadReverse = true
        options.smooth = true
        try kvmExpect(options.prepareLocalScroll(event) == nil)
        try kvmExpectEqual(event.getIntegerValueField(.scrollWheelEventPointDeltaAxis1), 12)
    }

    test("Windows 0x32 v2 滚轮经两套解码器生成带滚动计数的像素事件") {
        // 与 Windows TestCrossedWheelRelayAndNativeBatch 的实际编码逐字节配对。
        let packet = Data([
            0,0,0,42, 0,3,0,0x38,
            3,0,0,0, 0,0,0,0, 0,0,0,120,
            3,0,0,0, 0,0,0,0, 0xff,0xff,0xff,0x88,
            3,0,0,0, 0,0,0,30, 0,0,0,0,
            0,0,0,0,0,0,3,0xe8, 0,0,0,0,0,0,3,0xe8, 0,0,0,7,
            0,0,0,0, 0,0,0,200, 0,0,1,44
        ])
        let batch = try KvmInputBatchCodec.decode(packet)
        try kvmExpectEqual(RustNativeKvmBatch.decode(packet), batch)
        try kvmExpectEqual(batch.timingTrailer?.relOffsetUs, [0, 200, 300])
        let source = CGEventSource(stateID: .privateState)
        let cursor = CGPoint(x: 165, y: 300)
        let expected: [(x: Int64, y: Int64)] = [(0, 30), (0, -30), (7, 0)]
        try kvmExpectEqual(batch.events.count, expected.count)
        var accumulator = KvmScrollWheelAccumulator()
        for (event, delta) in zip(batch.events, expected) {
            let scroll = KvmWheelFrame(
                event: event,
                accumulator: &accumulator, location: cursor, flags: .maskControl
            )
            guard let cg = scroll?.makeEvent(source: source) else {
                throw SoftKvmTestError(description: "missing remote wheel CGEvent")
            }
            try kvmExpectEqual(cg.type, .scrollWheel)
            try kvmExpectEqual(cg.location, cursor)
            try kvmExpect(cg.flags.contains(.maskControl))
            try kvmExpectEqual(cg.getIntegerValueField(.eventSourceUserData), SoftKvmWireConstants.selfInjectedMagicTag)
            try kvmExpectEqual(cg.getIntegerValueField(.scrollWheelEventPointDeltaAxis1), delta.y)
            try kvmExpectEqual(cg.getIntegerValueField(.scrollWheelEventPointDeltaAxis2), delta.x)
            try kvmExpectEqual(cg.getIntegerValueField(.scrollWheelEventIsContinuous), 1)
            // 与 Mos 4.4.1 的 ScrollEvent.isTrackpad 使用同一读取方式。
            try kvmExpectEqual(cg.getDoubleValueField(.scrollWheelEventScrollCount), 1.0)
            try kvmExpectEqual(cg.getIntegerValueField(.scrollWheelEventScrollPhase), 0)
            try kvmExpectEqual(cg.getIntegerValueField(.scrollWheelEventMomentumPhase), 0)
        }
        // 水平的剩余半像素保留到下一帧，同平台发送的水平增量不翻转。
        let tail = KvmWheelFrame(
            event: .mouseWheel(dx: 2, dy: 0, isContinuous: false),
            accumulator: &accumulator, location: cursor, flags: []
        )
        try kvmExpectEqual(tail?.deltaX, 1)
        accumulator.reset()
        let mac = KvmWheelFrame(
            event: .mouseWheel(dx: 120, dy: 0, isContinuous: true),
            accumulator: &accumulator, location: cursor, flags: []
        )
        try kvmExpectEqual(mac?.deltaX, 30)
    }

    test("Module W: SoftKvmScrollWheelLeasePolicy 区分远端回声/触控板惯性与真实本机物理滚轮，零误伤本机获锁") {
        let tInject: Int64 = 10_000_000 // 10s in µs

        // 1) 零增量帧归类为 zeroDeltaNonAction
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: false,
                sourceUnixPid: 0,
                scrollPhase: 0,
                momentumPhase: 0,
                nowMonoUs: tInject + 50_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .zeroDeltaNonAction
        )

        // 2) 本机物理 USB/BT 鼠标滚轮（sourceUnixPid == 0 && momentumPhase == 0）即便在 50ms 内也返回 .evaluateAsPhysicalAction
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 0,
                scrollPhase: 0,
                momentumPhase: 0,
                nowMonoUs: tInject + 50_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .evaluateAsPhysicalAction
        )

        // 结合 MotionLeaseArbiter：对端停手 >= 150ms 后，本机物理滚轮 0ms 正常获锁
        var lease = MotionLeaseArbiter()
        lease.inheritLease(
            holderHostId: "win-1",
            holderOs: "windows",
            leaseStartUnifiedTsUs: tInject,
            nowMonoUs: tInject,
            heldButtonsMask: 0
        )
        let localAcquireAfterIdle = lease.tryAcquireOrContinue(
            candidateHostId: "mac-1",
            candidateOs: "macos",
            otherHostId: "win-1",
            otherOs: "windows",
            eventUnifiedTsUs: tInject + 160_000,
            nowMonoUs: tInject + 160_000,
            buttonsMaskAfter: 0,
            isPhysicalAction: true,
            epsilonUs: 300,
            raceWindowUs: 150_000
        )
        if case .granted(let isNew, _, _) = localAcquireAfterIdle {
            try kvmExpect(isNew, "local physical wheel must acquire lease immediately after 150ms peer idle")
        } else {
            throw SoftKvmTestError(description: "expected local physical wheel to acquire lease")
        }

        // 3) 触控板主动双指手势（scrollPhase != 0）始终返回 .evaluateAsPhysicalAction（即便 momentumPhase != 0）
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 0,
                scrollPhase: 2,
                momentumPhase: 0,
                nowMonoUs: tInject + 20_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .evaluateAsPhysicalAction
        )
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 0,
                scrollPhase: 2,
                momentumPhase: 2,
                nowMonoUs: tInject + 20_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .evaluateAsPhysicalAction
        )

        // 4) 触控板脱手惯性尾帧（momentumPhase != 0 && scrollPhase == 0）归类为 .inertialMomentumCoasting
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 0,
                scrollPhase: 0,
                momentumPhase: 2,
                nowMonoUs: tInject + 200_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .inertialMomentumCoasting
        )
        // 验证控制器不拿 inertialMomentumCoasting 续期本机租约，也不抢夺对端租约
        var coastLease = MotionLeaseArbiter()
        coastLease.inheritLease(
            holderHostId: "mac-1",
            holderOs: "macos",
            leaseStartUnifiedTsUs: 1_000_000,
            nowMonoUs: 1_000_000,
            heldButtonsMask: 0
        )
        let savedLastActivity = coastLease.lastActivityMonoUs
        // 惯性尾帧放行但不调用 tryAcquireOrContinue -> lastActivityMonoUs 不刷新，150ms 后对端可正常接管
        try kvmExpectEqual(coastLease.lastActivityMonoUs, savedLastActivity)
        let peerTakeover = coastLease.tryAcquireOrContinue(
            candidateHostId: "win-1",
            candidateOs: "windows",
            otherHostId: "mac-1",
            otherOs: "macos",
            eventUnifiedTsUs: 1_160_000,
            nowMonoUs: 1_160_000,
            buttonsMaskAfter: 0,
            isPhysicalAction: true,
            epsilonUs: 300,
            raceWindowUs: 150_000
        )
        if case .granted = peerTakeover {
            try kvmExpectEqual(coastLease.holderHostId, "win-1")
        } else {
            throw SoftKvmTestError(description: "peer must take over once local lease expires without coasting renewal")
        }

        // 5) Mos 4.4.1 / 用户态平滑工具重投帧（sourceUnixPid != 0）：
        //    无论 mayBegin(0x80)/ended 零增量、scrollPhase=1/2/4/8、momentumPhase=3、超 450ms（如 2s / 4.35s 长滑行）
        //    或无远端滚轮注入记录，均必须无条件返回 .passthroughSyntheticEchoWithoutLease（不抢锁、不自杀）
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: false,
                sourceUnixPid: 1211,
                scrollPhase: 0x80, // NSEvent.Phase.mayBegin
                momentumPhase: 0,
                nowMonoUs: tInject + 10_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .passthroughSyntheticEchoWithoutLease
        )
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: false,
                sourceUnixPid: 1211,
                scrollPhase: 8, // ended (zero delta)
                momentumPhase: 0,
                nowMonoUs: tInject + 4_350_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .passthroughSyntheticEchoWithoutLease
        )
        for phase: Int64 in [0, 1, 2, 4, 8, 0x80] {
            try kvmExpectEqual(
                SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                    hasNonZeroDelta: true,
                    sourceUnixPid: 1211,
                    scrollPhase: phase,
                    momentumPhase: 0,
                    nowMonoUs: tInject + 2_000_000,
                    lastRemoteWheelInjectMonoUs: tInject
                ),
                .passthroughSyntheticEchoWithoutLease
            )
        }
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 1211,
                scrollPhase: 0,
                momentumPhase: 3,
                nowMonoUs: tInject + 2_000_000,
                lastRemoteWheelInjectMonoUs: tInject
            ),
            .passthroughSyntheticEchoWithoutLease
        )
        // 无远端滚轮注入记录（lastRemoteWheelInjectMonoUs == 0）时，sourceUnixPid != 0 仍为平滑工具回投帧，不抢租约
        try kvmExpectEqual(
            SoftKvmScrollWheelLeasePolicy.classifyInPooledLocalFocus(
                hasNonZeroDelta: true,
                sourceUnixPid: 1211,
                scrollPhase: 2,
                momentumPhase: 0,
                nowMonoUs: tInject,
                lastRemoteWheelInjectMonoUs: 0
            ),
            .passthroughSyntheticEchoWithoutLease
        )

        // 6) KvmScrollWheelAccumulator.decodeIncoming 对 Windows ±120 离散与亚格增量输出 .pixel 且精确符号
        var wheelAcc = KvmScrollWheelAccumulator()
        let down = wheelAcc.decodeIncoming(wireX: 0, wireY: -120, isContinuous: false)
        try kvmExpectEqual(down?.deltaX, 0)
        try kvmExpectEqual(down?.deltaY, -30)
        try kvmExpectEqual(down?.usePixelUnits, true)

        let up = wheelAcc.decodeIncoming(wireX: 0, wireY: 120, isContinuous: false)
        try kvmExpectEqual(up?.deltaX, 0)
        try kvmExpectEqual(up?.deltaY, 30)
        try kvmExpectEqual(up?.usePixelUnits, true)

        // 亚格增量累加：2 个 -2（共 -4 = -1px）不吞零
        try kvmExpect(wheelAcc.decodeIncoming(wireX: 0, wireY: -2, isContinuous: true) == nil)
        let subNotch = wheelAcc.decodeIncoming(wireX: 0, wireY: -2, isContinuous: true)
        try kvmExpectEqual(subNotch?.deltaY, -1)
        try kvmExpectEqual(subNotch?.usePixelUnits, true)
    }

    test("Module R: handleIncomingCrossEnter 消除双重 Warp（PooledRemoteFocus 仅发 releaseLocalInput，Locked/LocalFocus 仅发 warpLocalCursor）") {
        let macId = "mac-host"
        let winId = "win-host"
        let localDisp = makeDisplay(key: "mac-main", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let peerDisp = makeDisplay(key: "win-main", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [localDisp])
        let peerTopo = PeerHostTopology(hostId: winId, hostName: "WinPC", os: "windows", activeDisplayCount: 1, displays: [peerDisp])
        let layout = PeerLayoutEngine.defaultLayout(
            anchorHostId: macId,
            anchorDisplay: localDisp,
            peerHostId: winId,
            peerDisplay: peerDisp,
            updatedAtMs: 1
        )
        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macTopo,
            peerTopology: peerTopo,
            sharedLayout: layout,
            localOs: "macos",
            peerOs: "windows"
        )

        // 场景 A：.pooledRemoteFocus(sessionId: 1) 收到 0x30 -> 恰好 1 条 .releaseLocalInput 且不含 .warpLocalCursor
        var smRemote = SoftKvmStateMachine()
        _ = smRemote.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 2540, y: 720), nowMs: 1000)
        _ = smRemote.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 12, dy: 0),
            context: ctx,
            nowMs: 1010,
            unifiedTsUs: 1_010_000,
            leaseOwnerHostId: "mac-host"
        )
        try kvmExpect(smRemote.state.isPooledRemoteFocus)
        let enterFromRemote = KvmCrossEnterPayload(
            sessionId: 2,
            fromHostId: "win-host",
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 720,
            swapCmdCtrl: false,
            tsMs: 1200,
            unifiedTsUs: 1_200_000,
            leaseOwnerHostId: "win-host",
            heldButtonsMask: 0,
            prevSessionId: 1
        )
        let remoteFx = smRemote.handleIncomingCrossEnter(enterFromRemote, context: ctx, nowMs: 1200)
        let releaseCountA = remoteFx.filter { if case .releaseLocalInput = $0 { return true }; return false }.count
        let warpCountA = remoteFx.filter { if case .warpLocalCursor = $0 { return true }; return false }.count
        try kvmExpectEqual(releaseCountA, 1, "PooledRemoteFocus 0x30 must emit exactly one .releaseLocalInput")
        try kvmExpectEqual(warpCountA, 0, "PooledRemoteFocus 0x30 must not emit duplicate .warpLocalCursor")

        // 场景 B1：.locked 收到 0x30 -> 不含 .releaseLocalInput 且恰好 1 条 .warpLocalCursor
        var smLocked = SoftKvmStateMachine()
        let enterFromLocked = KvmCrossEnterPayload(
            sessionId: 3,
            fromHostId: "win-host",
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 500,
            swapCmdCtrl: false,
            tsMs: 2000,
            unifiedTsUs: 2_000_000,
            leaseOwnerHostId: "win-host",
            heldButtonsMask: 0
        )
        let lockedFx = smLocked.handleIncomingCrossEnter(enterFromLocked, context: ctx, nowMs: 2000)
        let releaseCountB1 = lockedFx.filter { if case .releaseLocalInput = $0 { return true }; return false }.count
        let warpCountB1 = lockedFx.filter { if case .warpLocalCursor = $0 { return true }; return false }.count
        try kvmExpectEqual(releaseCountB1, 0, "Locked 0x30 must not emit .releaseLocalInput")
        try kvmExpectEqual(warpCountB1, 1, "Locked 0x30 must emit exactly one .warpLocalCursor")

        // 场景 B2：.pooledLocalFocus 收到 0x30 -> 不含 .releaseLocalInput 且恰好 1 条 .warpLocalCursor
        var smLocalFocus = SoftKvmStateMachine()
        _ = smLocalFocus.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1200, y: 500), nowMs: 3000)
        try kvmExpectEqual(smLocalFocus.state, .pooledLocalFocus)
        let localFx = smLocalFocus.handleIncomingCrossEnter(enterFromLocked, context: ctx, nowMs: 3050)
        let releaseCountB2 = localFx.filter { if case .releaseLocalInput = $0 { return true }; return false }.count
        let warpCountB2 = localFx.filter { if case .warpLocalCursor = $0 { return true }; return false }.count
        try kvmExpectEqual(releaseCountB2, 0, "PooledLocalFocus 0x30 must not emit .releaseLocalInput")
        try kvmExpectEqual(warpCountB2, 1, "PooledLocalFocus 0x30 must emit exactly one .warpLocalCursor")
    }

    test("Module R: KvmPostWarpDeltaFilter 跨屏返回 restoreLocalCursorSafely 武装吸收旧残帧与 Warp 跳变且放行真实手移") {
        let origins = [
            CGPoint(x: 626, y: 1),
            CGPoint(x: 2559.5, y: 900),
        ]
        let clampedTarget = CGPoint(x: 2554, y: 320)
        let warpNs: UInt64 = 90_000_000_000

        for origin in origins {
            var filter = KvmPostWarpDeltaFilter()
            filter.arm(from: origin, to: clampedTarget, warpTimestampNs: warpNs)
            try kvmExpect(filter.isArmed)

            // 1) 早于 warpNs 的旧管线残帧被丢弃
            try kvmExpectEqual(
                filter.shouldDrop(dx: 3, dy: -2, eventTimestampNs: warpNs - 1_500_000),
                true,
                "stale pre-warp frame (< warpNs) must be dropped"
            )
            try kvmExpect(filter.isArmed)

            // 2) 等于 (clamped - origin) 的 Warp 污染首帧被单次吸收并立即撤防
            let pollutedDx = Int32((clampedTarget.x - origin.x).rounded())
            let pollutedDy = Int32((clampedTarget.y - origin.y).rounded())
            try kvmExpectEqual(
                filter.shouldDrop(dx: pollutedDx, dy: pollutedDy, eventTimestampNs: warpNs + 2_000_000),
                true,
                "post-warp polluted jump frame must be absorbed"
            )
            try kvmExpect(!filter.isArmed, "filter must immediately disarm after absorbing warp jump")

            // 3) 紧随其后的真实手移 (-6, 2) 100% 零延迟放行
            try kvmExpectEqual(
                filter.shouldDrop(dx: -6, dy: 2, eventTimestampNs: warpNs + 3_000_000),
                false,
                "normal local movement (-6, 2) immediately after warp absorption must pass"
            )
        }
    }

    test("Module D-A4: MotionLeaseArbiter.releaseHeldButtonsMask 与 clearHeldControlledMouseButton 释放跨屏投放/取消继承左键") {
        let tEnter: Int64 = 5_000_000
        var lease = MotionLeaseArbiter()
        lease.inheritLease(
            holderHostId: "win-1",
            holderOs: "windows",
            leaseStartUnifiedTsUs: tEnter,
            nowMonoUs: tEnter,
            heldButtonsMask: 0x01
        )

        // 未清理 heldButtonsMask 前，即便超过 150ms（+300ms）租约依然被 0x01 锁死
        try kvmExpectEqual(lease.activeHolder(atMonoUs: tEnter + 300_000), "win-1")
        let blockedLocal = lease.tryAcquireOrContinue(
            candidateHostId: "mac-1",
            candidateOs: "macos",
            otherHostId: "win-1",
            otherOs: "windows",
            eventUnifiedTsUs: tEnter + 300_000,
            nowMonoUs: tEnter + 300_000,
            buttonsMaskAfter: 0,
            isPhysicalAction: true,
            epsilonUs: 300,
            raceWindowUs: 150_000
        )
        if case .swallowIgnore(let holder, _) = blockedLocal {
            try kvmExpectEqual(holder, "win-1", "held left button 0x01 must keep peer lease active before release")
        } else {
            throw SoftKvmTestError(description: "expected local acquire to be blocked while peer left button mask is 0x01")
        }

        // 模拟 0x2C / 0x2B(cancel) 终结拖拽：释放租约 0x01 掩码并刷新活动时间戳
        let tDrop: Int64 = tEnter + 400_000
        lease.releaseHeldButtonsMask(0x01, nowMonoUs: tDrop)
        try kvmExpectEqual(lease.holderButtonsMask, 0)
        try kvmExpectEqual(lease.lastActivityMonoUs, tDrop)

        // tDrop + 100ms 处于 150ms 释放冷静窗，仍由 win-1 持有
        try kvmExpectEqual(lease.activeHolder(atMonoUs: tDrop + 100_000), "win-1")

        // tDrop + 150ms 租约正常空闲到期，本机 Mac 鼠标立即 0ms 获锁
        try kvmExpect(lease.activeHolder(atMonoUs: tDrop + 150_000) == nil)
        let acquiredLocal = lease.tryAcquireOrContinue(
            candidateHostId: "mac-1",
            candidateOs: "macos",
            otherHostId: "win-1",
            otherOs: "windows",
            eventUnifiedTsUs: tDrop + 150_000,
            nowMonoUs: tDrop + 150_000,
            buttonsMaskAfter: 0,
            isPhysicalAction: true,
            epsilonUs: 300,
            raceWindowUs: 150_000
        )
        if case .granted(let isNew, _, _) = acquiredLocal {
            try kvmExpect(isNew)
            try kvmExpectEqual(lease.holderHostId, "mac-1")
        } else {
            throw SoftKvmTestError(description: "local Mac mouse must acquire lease immediately at tDrop + 150ms")
        }

        // 状态机 clearHeldControlledMouseButton 清理受控左键记账，断连 Sweep 不产生幽灵 leftMouseUp
        let localDisp = makeDisplay(key: "mac-main", name: "Mac", boundsW: 1920, boundsH: 1080, widthMm: 527, heightMm: 296)
        let peerDisp = makeDisplay(key: "win-main", name: "Win", boundsW: 1920, boundsH: 1080, widthMm: 527, heightMm: 296)
        let macTopo = PeerHostTopology(hostId: "mac-1", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [localDisp])
        let winTopo = PeerHostTopology(hostId: "win-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [peerDisp])
        let layout = PeerLayoutEngine.defaultLayout(
            anchorHostId: "mac-1",
            anchorDisplay: localDisp,
            peerHostId: "win-1",
            peerDisplay: peerDisp,
            updatedAtMs: 1
        )
        let ctx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "mac-1",
            peerHostName: "Win",
            localTopology: macTopo,
            peerTopology: winTopo,
            sharedLayout: layout,
            localOs: "macos",
            peerOs: "windows"
        )
        var sm = SoftKvmStateMachine()
        _ = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(
                sessionId: 7,
                fromHostId: "win-1",
                targetDisplayKey: "mac-main",
                entryX: 1910,
                entryY: 540,
                swapCmdCtrl: false,
                tsMs: 5_000,
                unifiedTsUs: tEnter,
                leaseOwnerHostId: "win-1",
                heldButtonsMask: 0x01
            ),
            context: ctx,
            nowMs: 5_000
        )
        sm.restoreHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: 5_001)
        sm.clearHeldControlledMouseButton(KvmMouseButton.left.rawValue, atMs: 5_400)
        let disconnectFx = sm.handleDisconnectOrSystemInterrupt(reason: "peer_disconnected", nowMs: 5_500)
        let sweptButtons = disconnectFx.flatMap { fx -> [UInt16] in
            if case .executeLocalKeyUpSweep(_, let buttons) = fx { return buttons }
            return []
        }
        try kvmExpect(sweptButtons.isEmpty, "cleared controlled left button must not emit phantom leftMouseUp sweep")
    }

    test("Module D-B2a: safeMenuBarParkingPoint 刘海/热区/Apple菜单全规避与多屏选屏优先级（SeparateSpaces 开/关 + 全屏副屏）") {
        // 1) 多分辨率与刘海区/热区安全校验
        let mbAir1470 = CGRect(x: 0, y: 0, width: 1470, height: 956)
        let mbPro1512 = CGRect(x: 0, y: 0, width: 1512, height: 982)
        let mbPro1728 = CGRect(x: 0, y: 0, width: 1728, height: 1117)
        let qhd2560 = CGRect(x: 0, y: 0, width: 2560, height: 1440)
        let wxga1280 = CGRect(x: 0, y: 0, width: 1280, height: 800)
        let narrow400 = CGRect(x: 0, y: 0, width: 400, height: 300)

        // 显式 notchLeftMaxX（刘海左翼右界）
        let pNotch1470 = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: mbAir1470, notchLeftMaxX: 635)
        try kvmExpectEqual(pNotch1470, CGPoint(x: 611, y: 1))
        let pNotch1512 = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: mbPro1512, notchLeftMaxX: 650)
        try kvmExpectEqual(pNotch1512, CGPoint(x: 626, y: 1))
        let pNotch1728 = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: mbPro1728, notchLeftMaxX: 760)
        try kvmExpectEqual(pNotch1728, CGPoint(x: 736, y: 1))

        // 纯几何回退（无 notchLeftMaxX）
        for rect in [mbAir1470, mbPro1512, mbPro1728, qhd2560, wxga1280] {
            let p = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: rect)
            try kvmExpectEqual(p.y, rect.minY + 1.0)
            try kvmExpect(p.x >= rect.minX + 96.0 && p.x <= rect.maxX - 96.0, "must stay away from corners/menus for \(rect)")
            try kvmExpect(p.x <= rect.midX - 110.0 || p.x >= rect.midX + 110.0, "must avoid center notch band for \(rect)")
        }
        // 窄测试屏边界安全（不越界、y == minY + 1）
        let pNarrow = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: narrow400)
        try kvmExpectEqual(pNarrow.y, 1.0)
        try kvmExpect(pNarrow.x >= narrow400.minX + 16.0 && pNarrow.x <= narrow400.maxX - 16.0)

        // 2) 多屏选屏策略
        let primary = SafeMenuBarDisplayCandidate(
            cgBounds: CGRect(x: 0, y: 0, width: 1512, height: 982),
            isPrimary: true,
            hasVisibleMenuBar: true,
            notchLeftMaxX: 650
        )
        let secondary = SafeMenuBarDisplayCandidate(
            cgBounds: CGRect(x: 1512, y: 0, width: 2560, height: 1440),
            isPrimary: false,
            hasVisibleMenuBar: true,
            notchLeftMaxX: nil
        )
        let fullscreenSecondary = SafeMenuBarDisplayCandidate(
            cgBounds: CGRect(x: 1512, y: 0, width: 2560, height: 1440),
            isPrimary: false,
            hasVisibleMenuBar: false,
            notchLeftMaxX: nil
        )
        let expectedPrimaryPark = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: primary.cgBounds, notchLeftMaxX: 650)
        let expectedSecondaryPark = DeferredSourceDragStateMachine.safeMenuBarParkingPoint(for: secondary.cgBounds)

        // SeparateSpaces == false：即便从副屏起拖并经副屏跨出，也强制选主屏
        let parkNoSeparate = DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: CGPoint(x: 2200, y: 500),
            fallbackPoint: CGPoint(x: 4070, y: 500),
            screensHaveSeparateSpaces: false,
            candidates: [primary, secondary]
        )
        try kvmExpectEqual(parkNoSeparate, expectedPrimaryPark, "separateSpaces=false must always park on primary")

        // SeparateSpaces == true：主屏起拖经副屏跨出 -> 仍停在主屏（绝不误激活副屏应用）
        let parkOriginPrimary = DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: CGPoint(x: 400, y: 400),
            fallbackPoint: CGPoint(x: 4070, y: 400),
            screensHaveSeparateSpaces: true,
            candidates: [primary, secondary]
        )
        try kvmExpectEqual(parkOriginPrimary, expectedPrimaryPark, "drag originating on primary must park on primary")

        // SeparateSpaces == true：有菜单栏副屏起拖 -> 保持停在该副屏
        let parkOriginSecondary = DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: CGPoint(x: 2100, y: 600),
            fallbackPoint: CGPoint(x: 4070, y: 600),
            screensHaveSeparateSpaces: true,
            candidates: [primary, secondary]
        )
        try kvmExpectEqual(parkOriginSecondary, expectedSecondaryPark, "drag originating on secondary with menu bar must park on secondary")

        // SeparateSpaces == true：起拖屏全屏无菜单栏 -> 自动回退有菜单栏的主屏
        let parkFullscreenSecondary = DeferredSourceDragStateMachine.resolveSafeMenuBarParkingPoint(
            dragOriginPoint: CGPoint(x: 2100, y: 600),
            fallbackPoint: CGPoint(x: 4070, y: 600),
            screensHaveSeparateSpaces: true,
            candidates: [primary, fullscreenSecondary]
        )
        try kvmExpectEqual(parkFullscreenSecondary, expectedPrimaryPark, "fullscreen origin display without menu bar must fall back to primary")

        // 3) KvmCursorDriftGuard.reassertWarpTarget 在 deferredDragSM 或 suspendedReverseSourceDragSM 活跃时均返回安全菜单栏停泊点
        let driftPark = KvmCursorDriftGuard.reassertWarpTarget(
            lastParkingPoint: expectedPrimaryPark,
            hasActiveDeferredDrag: true
        )
        try kvmExpectEqual(driftPark, expectedPrimaryPark)
        let driftNoDrag = KvmCursorDriftGuard.reassertWarpTarget(
            lastParkingPoint: expectedPrimaryPark,
            hasActiveDeferredDrag: false
        )
        try kvmExpect(driftNoDrag == nil, "without active parked source drag, reassertWarpTarget must stay nil")
    }

    test("Module D-B2b: SourceDragEscapeCancelPolicy 前台非源进程与 Ghostty/终端/编辑器黑名单 100% 零 Esc 泄漏") {
        let finder = SourceDragAppIdentity(pid: 400, bundleId: "com.apple.finder")
        let ghostty = SourceDragAppIdentity(pid: 900, bundleId: "com.mitchellh.ghostty")
        let otherApp = SourceDragAppIdentity(pid: 901, bundleId: "com.apple.Safari")

        // 1) 前台与源同为 com.apple.finder -> 允许定向 postToPid(400)
        try kvmExpectEqual(
            SourceDragEscapeCancelPolicy.targetPidForCancelEscape(sourceOwner: finder, frontmostOwner: finder),
            400
        )

        // 2) 背景桌面访达起拖，前台为 Ghostty -> nil（零 Esc）
        try kvmExpect(
            SourceDragEscapeCancelPolicy.targetPidForCancelEscape(sourceOwner: finder, frontmostOwner: ghostty) == nil
        )

        // 3) 跨屏中途前台切为其他 PID -> nil
        try kvmExpect(
            SourceDragEscapeCancelPolicy.targetPidForCancelEscape(sourceOwner: finder, frontmostOwner: otherApp) == nil
        )

        // 4) 源与前台同为终端或模态编辑器（Ghostty / Terminal / iTerm2 / VSCode）-> nil
        let denylistedBundles = [
            "com.mitchellh.ghostty",
            "com.apple.Terminal",
            "com.googlecode.iterm2",
            "com.microsoft.VSCode",
            "dev.zed.zed",
            "com.apple.dt.Xcode",
        ]
        for (idx, bundle) in denylistedBundles.enumerated() {
            let identity = SourceDragAppIdentity(pid: Int32(1000 + idx), bundleId: bundle)
            try kvmExpect(
                SourceDragEscapeCancelPolicy.targetPidForCancelEscape(sourceOwner: identity, frontmostOwner: identity) == nil,
                "must never inject Esc into denylisted bundle \(bundle)"
            )
        }

        // 5) sourceOwner == nil（未知源窗口）-> 失败关闭返回 nil
        try kvmExpect(
            SourceDragEscapeCancelPolicy.targetPidForCancelEscape(sourceOwner: nil, frontmostOwner: finder) == nil
        )
    }

    // MARK: - Anti-Hijack: auto_pool 3ms 竞态、时钟偏移解耦、拓扑/接缝门禁、非静默 HUD、abort_safety 与 3xEsc 脱困

    test("Anti-Hijack 1: 双端并发 auto_pool + auto_pool_keep_focus 3ms 竞态、时钟偏移解耦与 0 乒乓收敛") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")
        let winCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "WIN-HOST", peerHostName: "Mac", localTopology: winTopo, peerTopology: macTopo, localOs: "windows", peerOs: "macos")

        // 1a) 3ms 并发竞态 + 对端墙钟更快：Mac 刚进入 .pooledLocalFocus (localIdleMs=200)，收到 Win auto_pool (senderIdleMs=3000, epoch 领先 3ms)
        var macSM = SoftKvmStateMachine()
        var winSM = SoftKvmStateMachine()
        macSM.recordLocalPhysicalInput(nowMs: 10_000) // mono uptime
        winSM.recordLocalPhysicalInput(nowMs: 7_200)  // win idle = 3000ms at t=10_200

        let macAutoFx = macSM.reconcileAutoPool(
            context: macCtx,
            cursor: CGPoint(x: 800, y: 500),
            nowMs: 10_200,
            epochNowMs: 1_767_000_000_000
        )
        let winAutoFx = winSM.reconcileAutoPool(
            context: winCtx,
            cursor: CGPoint(x: 400, y: 400),
            nowMs: 10_200,
            epochNowMs: 1_767_000_000_003 // 对端墙钟快 3ms
        )
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpectEqual(winSM.state, .pooledLocalFocus)
        guard let macAutoSync = macAutoFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first,
              let winAutoSync = winAutoFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected both hosts to emit auto_pool crossing_mode_sync")
        }
        try kvmExpectEqual(macAutoSync.senderIdleMs, 200)
        try kvmExpectEqual(winAutoSync.senderIdleMs, 3_000)
        try kvmExpectEqual(macAutoSync.epochMs, 1_767_000_000_000)
        try kvmExpectEqual(winAutoSync.epochMs, 1_767_000_000_003)

        // Win 先收到较旧 epoch 的 Mac auto_pool -> 被 LWW 忽略，暂保持 .pooledLocalFocus
        let winOnMacAuto = winSM.handleIncomingControlSync(macAutoSync, context: winCtx, nowMs: 10_203, epochNowMs: 1_767_000_000_006)
        try kvmExpect(winOnMacAuto.isEmpty && winSM.state == .pooledLocalFocus)

        // Mac 已在 .pooledLocalFocus 收到更高 epoch 的 Win auto_pool (senderIdleMs=3000 > localIdleMs=200) -> 保持 .pooledLocalFocus 并回发 auto_pool_keep_focus(senderIdleMs=200)
        let macReplyFx = macSM.handleIncomingControlSync(winAutoSync, context: macCtx, nowMs: 10_200, epochNowMs: 1_767_000_000_001)
        try kvmExpectEqual(macSM.state, .pooledLocalFocus)
        try kvmExpectEqual(macSM.ledger.activeFocusHostId, "MAC-HOST")
        try kvmExpect(!macReplyFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        }, "active Mac in .pooledLocalFocus must NOT be hijacked into .pooledRemoteFocus")
        guard let keepFocusReply = macReplyFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected Mac auto_pool_keep_focus reply")
        }
        try kvmExpectEqual(keepFocusReply.reason, "auto_pool_keep_focus")
        try kvmExpectEqual(keepFocusReply.senderIdleMs, 200)
        try kvmExpect((keepFocusReply.epochMs ?? 0) >= 1_767_000_000_004)

        // Win 收到 Mac 的 auto_pool_keep_focus(senderIdleMs=200) -> Win localIdle=3006 > 200 -> 收敛为 .pooledRemoteFocus 且 0 乒乓
        let winConvergeFx = winSM.handleIncomingControlSync(keepFocusReply, context: winCtx, nowMs: 10_206, epochNowMs: 1_767_000_000_009)
        try kvmExpect(winSM.state.isPooledRemoteFocus, "Windows must converge to .pooledRemoteFocus")
        try kvmExpect(!winConvergeFx.contains {
            if case .sendControlSync(let p) = $0 { return p.action == KvmControlSyncPayload.actionCrossingModeSync }
            return false
        }, "0 ping-pong after auto_pool_keep_focus convergence")

        // 1b) 反向用例：Mac 闲置 3000ms、Windows 刚活跃 50ms -> Mac 平滑让出焦点进入 .pooledRemoteFocus 且 0 乒乓
        var idleMacSM = SoftKvmStateMachine()
        idleMacSM.recordLocalPhysicalInput(nowMs: 20_000)
        _ = idleMacSM.reconcileAutoPool(context: macCtx, nowMs: 23_000, epochNowMs: 2_000_000)
        let activeWinAuto = KvmControlSyncPayload(
            sessionId: 88,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 2_000_005,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST",
            senderIdleMs: 50
        )
        let idleMacFx = idleMacSM.handleIncomingControlSync(activeWinAuto, context: macCtx, nowMs: 23_000, epochNowMs: 2_000_001)
        try kvmExpect(idleMacSM.state.isPooledRemoteFocus, "idle Mac (3000ms) must smoothly yield to active Windows (50ms)")
        try kvmExpect(!idleMacFx.contains {
            if case .sendControlSync(let p) = $0 { return p.action == KvmControlSyncPayload.actionCrossingModeSync }
            return false
        }, "yielding Mac must emit 0 ping-pong")

        // 1c) 双方相同 senderIdleMs 平局 -> 按 UnifiedEventPrecedence（Mac > Win）确定性收敛且 0 乒乓
        var tieMacSM = SoftKvmStateMachine()
        var tieWinSM = SoftKvmStateMachine()
        tieMacSM.recordLocalPhysicalInput(nowMs: 30_000)
        tieWinSM.recordLocalPhysicalInput(nowMs: 30_000)
        _ = tieMacSM.reconcileAutoPool(context: macCtx, nowMs: 30_100, epochNowMs: 3_000_000)
        let tieWinAutoFx = tieWinSM.reconcileAutoPool(context: winCtx, nowMs: 30_100, epochNowMs: 3_000_005)
        guard let tieWinSync = tieWinAutoFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected tieWinSync")
        }
        try kvmExpectEqual(tieWinSync.senderIdleMs, 100)
        // Mac (localIdle=100 == peerIdle=100) 靠 UnifiedEventPrecedence 胜出并回发 auto_pool_keep_focus(senderIdleMs=100)
        let tieMacReplyFx = tieMacSM.handleIncomingControlSync(tieWinSync, context: macCtx, nowMs: 30_100, epochNowMs: 3_000_001)
        try kvmExpectEqual(tieMacSM.state, .pooledLocalFocus)
        guard let tieKeepFocus = tieMacReplyFx.compactMap({ fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.reason == "auto_pool_keep_focus" { return p }
            return nil
        }).first else {
            throw SoftKvmTestError(description: "expected Mac to win equal-idle tie-break")
        }
        // Win (localIdle=100 == peerIdle=100) 收到 auto_pool_keep_focus 严格不反推 -> 收敛为 .pooledRemoteFocus 且 0 乒乓
        let tieWinEndFx = tieWinSM.handleIncomingControlSync(tieKeepFocus, context: winCtx, nowMs: 30_100, epochNowMs: 3_000_006)
        try kvmExpect(tieWinSM.state.isPooledRemoteFocus)
        try kvmExpect(!tieWinEndFx.contains {
            if case .sendControlSync(let p) = $0 { return p.action == KvmControlSyncPayload.actionCrossingModeSync }
            return false
        })

        // 1d) 3×Esc 暂停后收到对端 auto_pool / auto_pool_keep_focus -> 被 emergency_reclaim_paused 拒收、保持 .locked 且不污染 poolEpochMs
        var pausedSM = SoftKvmStateMachine()
        _ = pausedSM.reconcileAutoPool(context: macCtx, nowMs: 40_000, epochNowMs: 4_000_000)
        _ = pausedSM.performEmergencyReclaim(nowMs: 40_100, reason: "emergency_reclaim", initiatorHostId: "MAC-HOST", initiatorOs: "macos", epochNowMs: 4_000_100)
        try kvmExpectEqual(pausedSM.state, .locked)
        try kvmExpectEqual(pausedSM.emergencyReclaimPausedAutoPool, true)
        let watermarkBeforeReject = pausedSM.ledger.poolEpochMs

        for reason in ["auto_pool", "auto_pool_keep_focus"] {
            let incoming = KvmControlSyncPayload(
                sessionId: 99,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: false,
                reason: reason,
                epochMs: 9_999_999,
                kvmSymVer: 2,
                writerHostId: "WIN-HOST",
                initiatorHostId: "WIN-HOST",
                activeFocusHostId: "WIN-HOST",
                senderIdleMs: 10
            )
            let rejectFx = pausedSM.handleIncomingControlSync(incoming, context: macCtx, nowMs: 40_200, epochNowMs: 4_000_200)
            try kvmExpectEqual(pausedSM.state, .locked, "paused host must stay .locked on \(reason)")
            try kvmExpectEqual(pausedSM.emergencyReclaimPausedAutoPool, true, "emergencyReclaimPausedAutoPool must stay true on \(reason)")
            try kvmExpectEqual(pausedSM.ledger.poolEpochMs, watermarkBeforeReject, "rejected \(reason) must NOT pollute ledger.poolEpochMs")
            try kvmExpect(rejectFx.contains {
                if case .sendControlSync(let p) = $0 {
                    return p.action == KvmControlSyncPayload.actionCrossingModeReject
                        && p.reason == "emergency_reclaim_paused"
                }
                return false
            }, "must emit crossing_mode_reject(emergency_reclaim_paused) for \(reason)")
        }
    }

    test("Anti-Hijack 2: abort_safety 校准异常退出冷却后不自动重入也不被对端 auto_pool 劫持") {
        let abortPlan = SoftKvmCalibrationPolicy.resolveCalibrationExitPoolPlan(
            preserveRequested: false,
            isKvmEnabled: true
        )
        try kvmExpectEqual(abortPlan.shouldPreserveSession, false)
        try kvmExpectEqual(abortPlan.shouldEvaluateAutoPoolImmediately, false)
        try kvmExpectEqual(abortPlan.autoPoolBackoffMs, 2_000)
        try kvmExpectEqual(abortPlan.suppressIncomingPoolSyncMs, 2_000)
        try kvmExpectEqual(abortPlan.shouldAutoReevaluateAfterBackoff, false, "abort_safety must NOT auto-reevaluate after backoff")

        let commitPlan = SoftKvmCalibrationPolicy.resolveCalibrationExitPoolPlan(
            preserveRequested: true,
            isKvmEnabled: true
        )
        try kvmExpectEqual(commitPlan.shouldAutoReevaluateAfterBackoff, false)

        // 模拟 abort_safety 在 t=10_000 退出，武装 2000 + 5000 = 7000ms 本地焦点保护窗
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let macCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")

        var sm = SoftKvmStateMachine()
        let abortNowMs: Int64 = 10_000
        sm.armRecentLocalFocusGuard(untilMs: abortNowMs + abortPlan.autoPoolBackoffMs + SoftKvmWireConstants.autoPoolLocalFocusGuardMs)
        try kvmExpectEqual(sm.currentLocalInputIdleMs(nowMs: 12_050), 0)

        // 冷却期结束（t = 12_050 = abortNowMs + 2050ms）收到对端 auto_pool(focus=WIN, senderIdleMs=50) -> 本机因保护窗返回 idle=0 < 50，保持 .pooledLocalFocus
        let peerAutoAfterCooldown = KvmControlSyncPayload(
            sessionId: 77,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 5_000_000,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST",
            senderIdleMs: 50
        )
        let fx = sm.handleIncomingControlSync(peerAutoAfterCooldown, context: macCtx, nowMs: 12_050, epochNowMs: 5_000_000)
        try kvmExpectEqual(sm.state, .pooledLocalFocus, "guarded host after abort_safety cooldown must keep local focus")
        try kvmExpect(!fx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })
        try kvmExpect(fx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeSync
                    && p.reason == "auto_pool_keep_focus"
                    && p.senderIdleMs == 0
            }
            return false
        })
    }

    test("Anti-Hijack 3: SoftKvmHudPolicy 严禁进入 PooledRemoteFocus 时静默吞 HUD 且保持 PooledLocalFocus 自动入池静默") {
        // 1) auto_pool / auto_pool_keep_focus / toggle_on / cursor_unlock 进入 PooledRemoteFocus -> 绝不返回 nil
        for reason in ["auto_pool", "auto_pool_keep_focus", "toggle_on", "cursor_unlock", nil] as [String?] {
            let decision = SoftKvmHudPolicy.resolveCrossingModeHud(
                active: true,
                cursorLockedOnPeer: false,
                reason: reason,
                isLocalInRemoteFocus: true,
                peerDisplayName: "WinPC",
                activeFocusHostDisplayName: "WinPC"
            )
            guard let decision else {
                throw SoftKvmTestError(description: "HUD must NEVER be nil in PooledRemoteFocus for reason=\(reason ?? "nil")")
            }
            try kvmExpect(decision.title.contains("WinPC"), "title must include peer name")
            try kvmExpect(decision.subtitle.contains("3 次 Esc"), "subtitle must include 3xEsc escape hint")
            try kvmExpectEqual(decision.active, true)
            try kvmExpectEqual(decision.isWarning, true)
        }

        // 2) auto_pool / auto_pool_keep_focus 停留在 PooledLocalFocus -> 静默返回 nil
        for reason in ["auto_pool", "auto_pool_keep_focus"] {
            let decision = SoftKvmHudPolicy.resolveCrossingModeHud(
                active: true,
                cursorLockedOnPeer: false,
                reason: reason,
                isLocalInRemoteFocus: false,
                peerDisplayName: "WinPC",
                activeFocusHostDisplayName: "Mac"
            )
            try kvmExpect(decision == nil, "PooledLocalFocus \(reason) must stay silent")
        }

        // 3) PooledCursorLocked + PooledRemoteFocus -> 警告态且含对端名、解锁与 3 次 Esc 提示
        let lockedRemote = SoftKvmHudPolicy.resolveCrossingModeHud(
            active: true,
            cursorLockedOnPeer: true,
            reason: "cursor_lock",
            isLocalInRemoteFocus: true,
            peerDisplayName: "WinPC",
            activeFocusHostDisplayName: "WinPC"
        )
        try kvmExpectEqual(
            lockedRemote,
            SoftKvmHudDecision(
                title: "光标已锁定在 WinPC",
                subtitle: "再按快捷键解锁 / 连按 3 次 Esc 收回本机",
                active: true,
                isWarning: true
            )
        )

        // 4) PooledCursorLocked + PooledLocalFocus -> 非警告态锁定在本机提示
        let lockedLocal = SoftKvmHudPolicy.resolveCrossingModeHud(
            active: true,
            cursorLockedOnPeer: true,
            reason: "cursor_lock",
            isLocalInRemoteFocus: false,
            peerDisplayName: "WinPC",
            activeFocusHostDisplayName: "MacBook"
        )
        try kvmExpectEqual(
            lockedLocal,
            SoftKvmHudDecision(
                title: "共享光标已锁定",
                subtitle: "已固定在 MacBook · 再按快捷键解锁",
                active: true,
                isWarning: false
            )
        )

        // 5) cursor_unlock 在 PooledLocalFocus -> 解锁提示
        let unlockedLocal = SoftKvmHudPolicy.resolveCrossingModeHud(
            active: true,
            cursorLockedOnPeer: false,
            reason: "cursor_unlock",
            isLocalInRemoteFocus: false,
            peerDisplayName: "WinPC",
            activeFocusHostDisplayName: "MacBook"
        )
        try kvmExpectEqual(unlockedLocal?.title, "跨屏接缝已解锁")
        try kvmExpectEqual(unlockedLocal?.isWarning, false)

        // 6) 关闭态文案保持一致
        let deactivated = SoftKvmHudPolicy.resolveCrossingModeHud(
            active: false,
            cursorLockedOnPeer: false,
            reason: "no_overlapping_seam",
            isLocalInRemoteFocus: false,
            peerDisplayName: "WinPC",
            activeFocusHostDisplayName: "MacBook"
        )
        try kvmExpectEqual(deactivated?.title, "MiDisplay 跨屏已关闭")
        try kvmExpectEqual(deactivated?.subtitle, "未配置相邻重叠边")
    }

    test("Anti-Hijack 4: 入站 0x34 进入 PooledRemoteFocus 前的拓扑与接缝门禁（含合法无头模式豁免）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let headlessMacTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [])
        let winZeroTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [])
        let winActiveTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])

        let incomingToWin = KvmControlSyncPayload(
            sessionId: 51,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "toggle_on",
            epochMs: 8_000_000,
            kvmSymVer: 2,
            writerHostId: "WIN-HOST",
            initiatorHostId: "WIN-HOST",
            activeFocusHostId: "WIN-HOST"
        )

        // 4a) 对端 0 活跃屏 -> 拒收 no_active_peer_display，不进入 .pooledRemoteFocus，不发 .captureLocalInput，不污染 poolEpochMs
        let zeroPeerCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-HOST",
            peerHostName: "Win",
            localTopology: macTopo,
            peerTopology: winZeroTopo,
            localOs: "macos",
            peerOs: "windows"
        )
        var smZeroPeer = SoftKvmStateMachine()
        let zeroPeerFx = smZeroPeer.handleIncomingControlSync(incomingToWin, context: zeroPeerCtx, nowMs: 1_000, epochNowMs: 7_000_000)
        try kvmExpectEqual(smZeroPeer.state, .locked)
        try kvmExpectEqual(smZeroPeer.ledger.poolEpochMs, 0, "rejected sync must not pollute poolEpochMs")
        try kvmExpect(!zeroPeerFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })
        try kvmExpect(zeroPeerFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeReject
                    && p.reason == SoftKvmToggleRejectReason.noActivePeerDisplay.rawValue
            }
            return false
        })

        // 4b) 本机有活跃屏但双端 unifiedLayout 相距 500mm 无重叠接缝 -> 拒收 no_overlapping_seam，不进入 .pooledRemoteFocus
        let disjointUnified = UnifiedWorkspaceLayout(
            updatedAtMs: 1_000,
            updatedByHostId: "MAC-HOST",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "MAC-HOST",
                    hostOs: "macos",
                    hostName: "Mac",
                    displayKey: "mac-1",
                    name: "Mac",
                    isBuiltin: false,
                    isPrimary: true,
                    rotationDegrees: 0,
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 0,
                    yMm: 0
                ),
                UnifiedDisplayPlacement(
                    hostId: "WIN-HOST",
                    hostOs: "windows",
                    hostName: "Win",
                    displayKey: "win-1",
                    name: "Win",
                    isBuiltin: false,
                    isPrimary: true,
                    rotationDegrees: 0,
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 1_200, // gap = 603mm > 15mm，无任何有效接缝
                    yMm: 0
                ),
            ]
        )
        let noSeamCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-HOST",
            peerHostName: "Win",
            localTopology: macTopo,
            peerTopology: winActiveTopo,
            unifiedLayout: disjointUnified,
            localOs: "macos",
            peerOs: "windows"
        )
        var smNoSeam = SoftKvmStateMachine()
        let noSeamFx = smNoSeam.handleIncomingControlSync(incomingToWin, context: noSeamCtx, nowMs: 1_000, epochNowMs: 7_000_000)
        try kvmExpectEqual(smNoSeam.state, .locked)
        try kvmExpectEqual(smNoSeam.ledger.poolEpochMs, 0, "no_overlapping_seam reject must not pollute poolEpochMs")
        try kvmExpect(!noSeamFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })
        try kvmExpect(noSeamFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeReject
                    && p.reason == SoftKvmToggleRejectReason.noOverlappingSeam.rawValue
            }
            return false
        })

        // 4c) 本机 0 活跃屏（合法无头模式）+ 对端有活跃屏 -> 豁免接缝检查，正常进入 .pooledRemoteFocus
        let headlessCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: "MAC-HOST",
            peerHostName: "Win",
            localTopology: headlessMacTopo,
            peerTopology: winActiveTopo,
            unifiedLayout: disjointUnified,
            localOs: "macos",
            peerOs: "windows"
        )
        var smHeadless = SoftKvmStateMachine()
        let headlessFx = smHeadless.handleIncomingControlSync(incomingToWin, context: headlessCtx, nowMs: 1_000, epochNowMs: 7_000_000)
        try kvmExpect(smHeadless.state.isPooledRemoteFocus, "headless 0-display host with active peer must be allowed into .pooledRemoteFocus")
        try kvmExpect(headlessFx.contains {
            if case .captureLocalInput = $0 { return true }
            return false
        })
    }

    test("Anti-Hijack 5: PooledRemoteFocus + PooledCursorLocked 下 3×Esc 100% 穿透脱困") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let ctx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")

        var sm = SoftKvmStateMachine()
        // 进入 PooledRemoteFocus
        _ = sm.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 61,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: false,
                reason: "toggle_on",
                epochMs: 6_000_000,
                kvmSymVer: 2,
                writerHostId: "WIN-HOST",
                initiatorHostId: "WIN-HOST",
                activeFocusHostId: "WIN-HOST"
            ),
            context: ctx,
            nowMs: 1_000,
            epochNowMs: 6_000_000
        )
        try kvmExpect(sm.state.isPooledRemoteFocus)

        // 切换至 PooledCursorLocked
        _ = sm.toggleCursorLock(context: ctx, nowMs: 1_100, epochNowMs: 6_000_100)
        try kvmExpect(sm.state.isPooledRemoteFocus)
        try kvmExpectEqual(sm.ledger.poolMode, .pooledCursorLocked)
        try kvmExpectEqual(sm.isCursorLockedOnPeer, true)

        // 800ms 内连按 3 次非 repeat Esc（中间夹带一次 repeat Esc 不应计数）
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: false, nowMs: 1_200, initiatorHostId: "MAC-HOST", initiatorOs: "macos", epochNowMs: 6_000_200).isEmpty)
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: true, nowMs: 1_250, initiatorHostId: "MAC-HOST", initiatorOs: "macos", epochNowMs: 6_000_250).isEmpty)
        try kvmExpect(sm.handleLocalEscapePress(isRepeat: false, nowMs: 1_350, initiatorHostId: "MAC-HOST", initiatorOs: "macos", epochNowMs: 6_000_350).isEmpty)
        let esc3Fx = sm.handleLocalEscapePress(isRepeat: false, nowMs: 1_500, initiatorHostId: "MAC-HOST", initiatorOs: "macos", epochNowMs: 6_000_500)

        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.ledger.poolMode, .locked)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, true)
        try kvmExpect(esc3Fx.contains {
            if case .releaseLocalInput = $0 { return true }
            return false
        }, "3xEsc in PooledCursorLocked must emit .releaseLocalInput")
        try kvmExpect(esc3Fx.contains {
            if case .notifyEmergencyReclaim(let reason, _, _, let items) = $0 {
                return reason == "emergency_reclaim"
                    && (items?.contains(KvmControlSyncPayload.cancelledCrossing) == true)
                    && (items?.contains(KvmControlSyncPayload.cancelledCursorLock) == true)
            }
            return false
        }, "3xEsc notification must report cancelled crossing and cursor_lock")
    }

    test("Anti-Hijack 6: KvmControlSyncPayload.senderIdleMs JSON 编解码与旧版向后兼容") {
        let withIdle = KvmControlSyncPayload(
            sessionId: 12,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 1_767_000_123_456,
            kvmSymVer: 2,
            writerHostId: "MAC-HOST",
            initiatorHostId: "MAC-HOST",
            activeFocusHostId: "MAC-HOST",
            senderIdleMs: 245
        )
        let encodedWithIdle = try JSONEncoder().encode(withIdle)
        let jsonStrWithIdle = String(data: encodedWithIdle, encoding: .utf8) ?? ""
        try kvmExpect(jsonStrWithIdle.contains("\"senderIdleMs\":245"), "encoded JSON must contain senderIdleMs")
        let decodedWithIdle = try JSONDecoder().decode(KvmControlSyncPayload.self, from: encodedWithIdle)
        try kvmExpectEqual(decodedWithIdle.senderIdleMs, 245)
        try kvmExpectEqual(decodedWithIdle, withIdle)

        let withoutIdle = KvmControlSyncPayload(
            sessionId: 13,
            action: KvmControlSyncPayload.actionCrossingModeSync,
            targetDisplayKey: "",
            crossingActive: true,
            cursorLockedOnPeer: false,
            reason: "auto_pool",
            epochMs: 1_767_000_123_457,
            kvmSymVer: 2,
            writerHostId: "MAC-HOST"
        )
        let encodedWithoutIdle = try JSONEncoder().encode(withoutIdle)
        let jsonStrWithoutIdle = String(data: encodedWithoutIdle, encoding: .utf8) ?? ""
        try kvmExpect(!jsonStrWithoutIdle.contains("senderIdleMs"), "nil senderIdleMs must be omitted from JSON")
        let decodedWithoutIdle = try JSONDecoder().decode(KvmControlSyncPayload.self, from: encodedWithoutIdle)
        try kvmExpect(decodedWithoutIdle.senderIdleMs == nil)

        // 旧版对端发来的不含 senderIdleMs 字段的 JSON 100% 兼容解析
        let legacyJson = Data(#"{"sessionId":14,"action":"crossing_mode_sync","targetDisplayKey":"","crossingActive":true,"cursorLockedOnPeer":false,"reason":"auto_pool","epochMs":1767000123458,"kvmSymVer":2,"writerHostId":"WIN-OLD","activeFocusHostId":"WIN-OLD"}"#.utf8)
        let decodedLegacy = try JSONDecoder().decode(KvmControlSyncPayload.self, from: legacyJson)
        try kvmExpectEqual(decodedLegacy.action, KvmControlSyncPayload.actionCrossingModeSync)
        try kvmExpectEqual(decodedLegacy.writerHostId, "WIN-OLD")
        try kvmExpect(decodedLegacy.senderIdleMs == nil)
    }

    test("Anti-Hijack 7: 对称审计回归（emergency_reclaim_paused 拒收静默同步暂停 + 拓扑/接缝铁闸先于防抢焦点）") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-HOST", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let emptyWinTopo = PeerHostTopology(hostId: "WIN-HOST", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [])

        // 1) 收到对端 crossing_mode_reject(reason: "emergency_reclaim_paused")：退回 .locked、置位暂停且不误弹 .peerDisabled HUD
        let normalCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: winTopo, localOs: "macos", peerOs: "windows")
        var sm = SoftKvmStateMachine()
        _ = sm.reconcileAutoPool(context: normalCtx, nowMs: 1_000, epochNowMs: 7_000_000)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)
        let rejectFx = sm.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: sm.activeSessionId ?? 1,
                action: KvmControlSyncPayload.actionCrossingModeReject,
                targetDisplayKey: "",
                crossingActive: false,
                cursorLockedOnPeer: false,
                reason: "emergency_reclaim_paused",
                epochMs: 7_000_005,
                kvmSymVer: 2,
                writerHostId: "WIN-HOST"
            ),
            context: normalCtx,
            nowMs: 1_005,
            epochNowMs: 7_000_005
        )
        try kvmExpectEqual(sm.state, .locked)
        try kvmExpectEqual(sm.emergencyReclaimPausedAutoPool, true)
        try kvmExpect(!rejectFx.contains {
            if case .notifyToggleRejected = $0 { return true }
            return false
        }, "emergency_reclaim_paused reject must NOT emit spurious notifyToggleRejected HUD")

        // 2) 铁闸 3 先于铁闸 2：即使本机处于 5s 本地物理活跃保护窗内，对端 0 活跃屏发来 auto_pool 必须直接拒收而非发 auto_pool_keep_focus
        let deadPeerCtx = SoftKvmContext(isEnabled: true, isPeerConnected: true, localHostId: "MAC-HOST", peerHostName: "Win", localTopology: macTopo, peerTopology: emptyWinTopo, localOs: "macos", peerOs: "windows")
        var gateOrderSM = SoftKvmStateMachine()
        gateOrderSM.recordLocalPhysicalInput(nowMs: 2_000)
        let gateOrderFx = gateOrderSM.handleIncomingControlSync(
            KvmControlSyncPayload(
                sessionId: 88,
                action: KvmControlSyncPayload.actionCrossingModeSync,
                targetDisplayKey: "",
                crossingActive: true,
                cursorLockedOnPeer: false,
                reason: "auto_pool",
                epochMs: 7_001_000,
                kvmSymVer: 2,
                writerHostId: "WIN-HOST",
                initiatorHostId: "WIN-HOST",
                activeFocusHostId: "WIN-HOST",
                senderIdleMs: 3_000
            ),
            context: deadPeerCtx,
            nowMs: 2_050,
            epochNowMs: 7_001_000
        )
        try kvmExpectEqual(gateOrderSM.state, .locked, "invalid peer topology must reject before keep_focus")
        try kvmExpectEqual(gateOrderSM.ledger.poolEpochMs, 0, "rejected sync must not pollute epoch watermark")
        try kvmExpect(gateOrderFx.contains {
            if case .sendControlSync(let p) = $0 {
                return p.action == KvmControlSyncPayload.actionCrossingModeReject
                    && p.reason == SoftKvmToggleRejectReason.noActivePeerDisplay.rawValue
            }
            return false
        })
    }

    // MARK: - 校准期贴边防误跨阻尼墙、DPI 感知深落点与 180ms 防反弹驻留全套回归

    test("校准阻尼墙 1: 蓝轨 [1..32pt] 与滑块 [0..64pt] 悬停/微调/贴近至 1.0pt 均 100% 不误跨") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let calCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )

        var sm = SoftKvmStateMachine()
        _ = sm.setCalibrationFreeCrossActive(true, context: calCtx, cursor: CGPoint(x: 2480, y: 720), nowMs: 1000)
        try kvmExpectEqual(sm.state, .armedLocal)

        // 在中点滑块 [0..64pt] 与蓝轨 [1..32pt] 内反复悬停、微调并贴近至 1.0pt，即使单帧外推 50pt 也绝不跨屏
        let probeDistances: [Double] = [64.0, 48.0, 32.0, 16.0, 6.0, 3.0, 2.0, 1.0]
        var now: Int64 = 1010
        for dist in probeDistances {
            let x = 2560.0 - dist
            let fx = sm.handleLocalCursorMove(
                to: CGPoint(x: x, y: 720),
                delta: CGVector(dx: 50, dy: 0),
                context: calCtx,
                nowMs: now
            )
            try kvmExpect(fx.isEmpty, "calibration mode at dPerp=\(dist)pt (>0.5pt) must NOT cross")
            try kvmExpectEqual(sm.state, .armedLocal)
            try kvmExpect(sm.calibrationEdgeDamping.pushSamples.isEmpty, "dPerp=\(dist)pt must not accumulate push samples")
            now += 10
        }
    }

    test("校准阻尼墙 2: 顶边外推 <36pt 不跨、向内退回 >4pt 清零、超 250ms 过期失效、250ms 内满 36pt 顺利跨屏") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let calCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )

        var sm = SoftKvmStateMachine()
        _ = sm.setCalibrationFreeCrossActive(true, context: calCtx, cursor: CGPoint(x: 2550, y: 720), nowMs: 1000)

        // (a) 顶死物理边 (dPerp = 0.2 <= 0.5pt)，250ms 内累积外推 12 + 12 + 10 = 34pt (< 36pt) -> 不跨屏
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 12, dy: 0), context: calCtx, nowMs: 1010).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 12, dy: 0), context: calCtx, nowMs: 1050).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 10, dy: 0), context: calCtx, nowMs: 1100).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)
        try kvmExpectEqual(sm.calibrationEdgeDamping.pushSamples.count, 3)

        // (b) 轻微回退 2.0pt (<= 4.0pt) 保留累积，再向内退回 4.5pt (> 4.0pt) 立即清零
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2558.0, y: 720), delta: CGVector(dx: -1.8, dy: 0), context: calCtx, nowMs: 1110).isEmpty)
        try kvmExpectEqual(sm.calibrationEdgeDamping.pushSamples.count, 3, "retreat 2pt (<=4pt) must retain push samples")
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2555.5, y: 720), delta: CGVector(dx: -2.5, dy: 0), context: calCtx, nowMs: 1120).isEmpty)
        try kvmExpect(sm.calibrationEdgeDamping.pushSamples.isEmpty, "retreat 4.5pt (>4pt) must reset damping accumulator")
        try kvmExpect(sm.calibrationEdgeDamping.activeSeamKey == nil)

        // (c) 退回清零后重推 20pt (< 36pt) 不会继承旧累积
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 20, dy: 0), context: calCtx, nowMs: 1140).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)

        // (d) 超过 250ms 窗口后（t=1400 时 1140 < 1150）旧推力自动失效，再推 20pt 仍 < 36pt 不跨屏
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2559.8, y: 720), delta: CGVector(dx: 20, dy: 0), context: calCtx, nowMs: 1400).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)
        try kvmExpectEqual(sm.calibrationEdgeDamping.pushSamples.count, 1)

        // (e) 250ms 窗口内连续补推 16pt（20 + 16 = 36pt >= 36pt）-> 顺利跨屏并清零阻尼墙
        let crossFx = sm.handleLocalCursorMove(to: CGPoint(x: 2559.9, y: 720), delta: CGVector(dx: 16, dy: 0), context: calCtx, nowMs: 1500)
        try kvmExpect(sm.state.isCrossedToPeer, "accumulated 36pt push within 250ms must cross")
        try kvmExpect(sm.calibrationEdgeDamping.pushSamples.isEmpty, "crossing must reset calibrationEdgeDamping")
        try kvmExpect(crossFx.contains {
            if case .sendCrossEnter = $0 { return true }
            return false
        })
    }

    test("校准阻尼墙 3: 夹心内接缝轻微越界 <36pt 吸收不误跨、超时/退回清零、推满 >=36pt 顺利跨屏") {
        let macVert = makeDisplay(key: "mac-vert", name: "Mac Vertical", boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560, widthMm: 336, heightMm: 597)
        let macBuiltin = makeDisplay(key: "mac-builtin", name: "Built-in", boundsX: 0, boundsY: 800, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196)
        let winCenter = makeDisplay(key: "win-center", name: "Win Horizontal", boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC-1", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macVert, macBuiltin])
        let winTopo = PeerHostTopology(hostId: "WIN-1", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winCenter])
        let unified = UnifiedWorkspaceLayout(
            updatedAtMs: 7000,
            updatedByHostId: "MAC-1",
            displays: [
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-vert", name: "Mac Vertical", isBuiltin: false, isPrimary: false, rotationDegrees: 90, widthMm: 336, heightMm: 597, logicalW: 1440, logicalH: 2560, xMm: -336, yMm: 0),
                UnifiedDisplayPlacement(hostId: "WIN-1", hostOs: "windows", hostName: "Win", displayKey: "win-center", name: "Win Horizontal", isBuiltin: false, isPrimary: true, rotationDegrees: 0, widthMm: 597, heightMm: 336, logicalW: 2560, logicalH: 1440, xMm: 0, yMm: 130.5),
                UnifiedDisplayPlacement(hostId: "MAC-1", hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin", name: "Built-in", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302, heightMm: 196, logicalW: 1512, logicalH: 982, xMm: 597, yMm: 270.5),
            ]
        )
        let sandwichCalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC-1", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )

        var sm = SoftKvmStateMachine()
        _ = sm.setCalibrationFreeCrossActive(true, context: sandwichCalCtx, cursor: CGPoint(x: -5, y: 1280), nowMs: 2000)

        // (a) 轻微越界 +10pt (delta=+15 < 36pt) -> 吸收挂起不误跨
        let step1 = sm.handleLocalCursorMove(to: CGPoint(x: 10.0, y: 1280), delta: CGVector(dx: 15, dy: 0), context: sandwichCalCtx, nowMs: 2010)
        try kvmExpect(step1.isEmpty && sm.state == .armedLocal, "sandwich inner seam overshoot 10pt (<36pt) must be absorbed")
        try kvmExpectEqual(sm.calibrationEdgeDamping.pendingInnerSeamKey, "mac-vert|right|win-center")

        // (b) 超过 250ms 后挂起自动过期清零，继续在 mac-builtin 内右移绝不误跨
        let expiredMove = sm.handleLocalCursorMove(to: CGPoint(x: 60.0, y: 1280), delta: CGVector(dx: 50, dy: 0), context: sandwichCalCtx, nowMs: 2280)
        try kvmExpect(expiredMove.isEmpty && sm.state == .armedLocal, "expired inner seam (>250ms) must NOT cross when moving inside adjacent local display")
        try kvmExpect(sm.calibrationEdgeDamping.pendingInnerSeamKey == nil)
        try kvmExpect(sm.calibrationEdgeDamping.pushSamples.isEmpty)

        // (c) 同步回到 mac-vert 后轻微越界 +10pt (delta=+15)，再退回至 x=-5.0 (dPerp=5.0>4.0) 清零 mac-vert|right 累积
        sm.syncLocalCursorPosition(CGPoint(x: -5.0, y: 1280))
        let step2 = sm.handleLocalCursorMove(to: CGPoint(x: 10.0, y: 1280), delta: CGVector(dx: 15, dy: 0), context: sandwichCalCtx, nowMs: 2400)
        try kvmExpect(step2.isEmpty && sm.calibrationEdgeDamping.pendingInnerSeamKey == "mac-vert|right|win-center")
        let retreat = sm.handleLocalCursorMove(to: CGPoint(x: -5.0, y: 1280), delta: CGVector(dx: -15, dy: 0), context: sandwichCalCtx, nowMs: 2420)
        try kvmExpect(retreat.isEmpty && sm.state == .armedLocal)
        try kvmExpect(sm.calibrationEdgeDamping.pendingInnerSeamKey != "mac-vert|right|win-center", "retreating >4pt must clear mac-vert|right pending seam")

        // (d) 再次从 mac-vert 越界 +12pt (delta=+17)，在 250ms 内继续推至累计 >= 36pt -> 精准跨入 win-center
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 12.0, y: 1280), delta: CGVector(dx: 17, dy: 0), context: sandwichCalCtx, nowMs: 2450).isEmpty)
        try kvmExpectEqual(sm.calibrationEdgeDamping.pendingInnerSeamKey, "mac-vert|right|win-center")
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 24.0, y: 1280), delta: CGVector(dx: 12, dy: 0), context: sandwichCalCtx, nowMs: 2480).isEmpty)
        try kvmExpectEqual(sm.state, .armedLocal)
        let crossFx = sm.handleLocalCursorMove(to: CGPoint(x: 34.0, y: 1280), delta: CGVector(dx: 10, dy: 0), context: sandwichCalCtx, nowMs: 2510)
        try kvmExpect(sm.state.isCrossedToPeer, "sandwich inner seam cumulative push 39pt (>=36pt) must cross")
        try kvmExpect(crossFx.contains {
            if case .sendCrossEnter(let p) = $0 { return p.targetDisplayKey == "win-center" }
            return false
        })
    }

    test("校准深落点 4: DPI 感知计算（Mac Retina 40pt / Win 4K 150% 60px / 200% 80px / 极小屏 25% 钳位）") {
        let macRetina = PeerDisplayDescriptor(
            displayKey: "mac-retina", name: "MacBook Pro", pnpId: "APP0001", serialNumber: 1,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
            rotationDegrees: 0, orientedWidthMm: 302, orientedHeightMm: 196,
            isActive: true, isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let win4k150 = PeerDisplayDescriptor(
            displayKey: "win-4k-150", name: "Win 4K 150%", pnpId: "DEL4001", serialNumber: 2,
            boundsX: 0, boundsY: 0, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5,
            rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x0F
        )
        let win4k200 = PeerDisplayDescriptor(
            displayKey: "win-4k-200", name: "Win 4K 200%", pnpId: "DEL4002", serialNumber: 3,
            boundsX: 0, boundsY: 0, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 2.0,
            rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x0F
        )
        let tinyDisp = PeerDisplayDescriptor(
            displayKey: "tiny", name: "Tiny", pnpId: "TIN0001", serialNumber: 4,
            boundsX: 0, boundsY: 0, boundsW: 100, boundsH: 80,
            pixelWidth: 100, pixelHeight: 80, scaleFactor: 1.0,
            rotationDegrees: 0, orientedWidthMm: 50, orientedHeightMm: 40,
            isActive: true, isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )

        // 1) 有效 DPI 缩放因子与内缩深度公式精确验证
        try kvmExpectNear(SoftKvmResolvedSeam.effectiveBoundsDpiScale(macRetina), 1.0, tolerance: 1e-6)
        try kvmExpectNear(SoftKvmResolvedSeam.calibrationEntryInset(for: macRetina, enteringEdge: .left), 40.0, tolerance: 1e-6)

        try kvmExpectNear(SoftKvmResolvedSeam.effectiveBoundsDpiScale(win4k150), 1.5, tolerance: 1e-6)
        try kvmExpectNear(SoftKvmResolvedSeam.calibrationEntryInset(for: win4k150, enteringEdge: .left), 60.0, tolerance: 1e-6)

        try kvmExpectNear(SoftKvmResolvedSeam.effectiveBoundsDpiScale(win4k200), 2.0, tolerance: 1e-6)
        try kvmExpectNear(SoftKvmResolvedSeam.calibrationEntryInset(for: win4k200, enteringEdge: .right), 80.0, tolerance: 1e-6)

        try kvmExpectNear(SoftKvmResolvedSeam.calibrationEntryInset(for: tinyDisp, enteringEdge: .left), 25.0, tolerance: 1e-6)
        try kvmExpectNear(SoftKvmResolvedSeam.calibrationEntryInset(for: tinyDisp, enteringEdge: .top), 20.0, tolerance: 1e-6)

        // 2) 端到端出站映射验证：Mac Retina -> Win 4K 150% (entryX=60px) / Win 4K 200% (entryX=80px)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macRetina])
        for (peerDisp, expectedInset) in [(win4k150, 60.0), (win4k200, 80.0)] {
            let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [peerDisp])
            let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macRetina, peerHostId: "WIN", peerDisplay: peerDisp, updatedAtMs: 1000)
            let calCtx = SoftKvmContext(
                isEnabled: true, isPeerConnected: true, role: .controller,
                localHostId: "MAC", peerHostName: "Win",
                localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
                isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
            )
            var sm = SoftKvmStateMachine()
            _ = sm.setCalibrationFreeCrossActive(true, context: calCtx, cursor: CGPoint(x: 1500, y: 490), nowMs: 1000)
            let fx = sm.handleLocalCursorMove(to: CGPoint(x: 1511.8, y: 490), delta: CGVector(dx: 40, dy: 0), context: calCtx, nowMs: 1020)
            var enterPayload: KvmCrossEnterPayload?
            for e in fx { if case .sendCrossEnter(let p) = e { enterPayload = p } }
            try kvmExpect(enterPayload != nil, "expected sendCrossEnter for \(peerDisp.displayKey)")
            try kvmExpectNear(enterPayload!.entryX, expectedInset, tolerance: 1e-6, "entryX for \(peerDisp.displayKey)")
        }

        // 3) 端到端入站兜底钳位验证：旧版/浅落点 (entryX = 1506, 距右边 6pt) 跨入 Mac Retina 校准期时被兜底推深至 40pt (x = 1472)
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [win4k150])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macRetina, peerHostId: "WIN", peerDisplay: win4k150, updatedAtMs: 1000)
        let macCalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )
        var macReceiver = SoftKvmStateMachine()
        let enterFx = macReceiver.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 9, fromHostId: "WIN", targetDisplayKey: "mac-retina", entryX: 1506.0, entryY: 490.0, swapCmdCtrl: true, tsMs: 2000),
            context: macCalCtx,
            nowMs: 2000
        )
        var warpedPt: CGPoint?
        for e in enterFx { if case .warpLocalCursor(let pt) = e { warpedPt = pt } }
        try kvmExpect(warpedPt != nil)
        try kvmExpectNear(Double(warpedPt!.x), 1512.0 - 40.0, tolerance: 1e-6, "inbound calibration clamp on Mac Retina must be 40pt deep")
    }

    test("校准防反弹 5: 180ms 最小驻留窗口在 108ms/170ms 拦截推满回弹，>=180ms 推满 >=36pt 正常跨回") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)
        let macCalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )

        var macSM = SoftKvmStateMachine()
        _ = macSM.setCalibrationFreeCrossActive(true, context: macCalCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1000)
        _ = macSM.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 11, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 2520.0, entryY: 720.0, swapCmdCtrl: true, tsMs: 2000, unifiedTsUs: 2_000_000, leaseOwnerHostId: "WIN"),
            context: macCalCtx,
            nowMs: 2000
        )
        // 深落点 40pt >= 14pt，spatialCleared == true，但 180ms 硬驻留依然武装保护！
        try kvmExpect(macSM.entryBounceGuard != nil)
        try kvmExpectEqual(macSM.entryBounceGuard?.spatialCleared, true)

        // +108ms 顶边推满 50pt -> 严格拦截
        let bounce108 = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.9, y: 720), delta: CGVector(dx: 50, dy: 0), context: macCalCtx, nowMs: 2108)
        try kvmExpect(bounce108.isEmpty && macSM.state.isPooledLocalFocus, "108ms (<180ms) bounce push must be blocked")

        // +170ms 顶边推满 50pt -> 依然严格拦截
        let bounce170 = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.9, y: 720), delta: CGVector(dx: 50, dy: 0), context: macCalCtx, nowMs: 2170)
        try kvmExpect(bounce170.isEmpty && macSM.state.isPooledLocalFocus, "170ms (<180ms) bounce push must be blocked")

        // +180ms 后顶边推满 40pt (>=36pt) -> 正常跨回！
        let cross180 = macSM.handleLocalCursorMove(to: CGPoint(x: 2559.9, y: 720), delta: CGVector(dx: 40, dy: 0), context: macCalCtx, nowMs: 2180)
        try kvmExpect(macSM.state.isCrossedToPeer && !cross180.isEmpty, ">=180ms with >=36pt push must cross back cleanly")
    }

    test("校准非发起端 6: PooledOpen 非发起端 (isCalibrationSessionActive=true, freeCross=false) 同步启用阻尼墙/深落点/180ms 驻留") {
        let macRetina = PeerDisplayDescriptor(
            displayKey: "mac-retina", name: "Mac", pnpId: "APP0001", serialNumber: 1,
            boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
            rotationDegrees: 0, orientedWidthMm: 302, orientedHeightMm: 196,
            isActive: true, isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let win4k150 = PeerDisplayDescriptor(
            displayKey: "win-4k-150", name: "Win 4K", pnpId: "DEL4001", serialNumber: 2,
            boundsX: 0, boundsY: 0, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5,
            rotationDegrees: 0, orientedWidthMm: 597, orientedHeightMm: 336,
            isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x0F
        )
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macRetina])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [win4k150])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macRetina, peerHostId: "WIN", peerDisplay: win4k150, updatedAtMs: 1000)

        let nonDriverCalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: false, isCalibrationSessionActive: true
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: nonDriverCalCtx, cursor: CGPoint(x: 1400, y: 490), nowMs: 1000)
        try kvmExpectEqual(sm.ledger.poolMode, .pooledOpen)
        try kvmExpectEqual(sm.isCalibrationFreeCrossActive, false)
        try kvmExpectEqual(sm.isCalibrationDampingActive(context: nonDriverCalCtx), true)

        // 1) 入站 0x30 跨入：即使对端传来 6pt 浅落点，也兜底钳位至 40pt 深落点
        let enterFx = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 21, fromHostId: "WIN", targetDisplayKey: "mac-retina", entryX: 1506.0, entryY: 490.0, swapCmdCtrl: true, tsMs: 1500, unifiedTsUs: 1_500_000, leaseOwnerHostId: "WIN"),
            context: nonDriverCalCtx,
            nowMs: 1500
        )
        var warpedPt: CGPoint?
        for e in enterFx { if case .warpLocalCursor(let pt) = e { warpedPt = pt } }
        try kvmExpect(warpedPt != nil)
        try kvmExpectNear(Double(warpedPt!.x), 1512.0 - 40.0, tolerance: 1e-6)

        // 2) 180ms 驻留窗内 (+150ms) 顶边推满 50pt 仍被拦截
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 1511.9, y: 490), delta: CGVector(dx: 50, dy: 0), context: nonDriverCalCtx, nowMs: 1650).isEmpty)

        // 3) 过 180ms 后 (+200ms)，在 1.0pt 蓝轨或顶边推 20pt (<36pt) 仍被阻尼墙吸收
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 1511.0, y: 490), delta: CGVector(dx: 50, dy: 0), context: nonDriverCalCtx, nowMs: 1700).isEmpty)
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 1511.9, y: 490), delta: CGVector(dx: 20, dy: 0), context: nonDriverCalCtx, nowMs: 1720).isEmpty)
        try kvmExpectEqual(sm.state, .pooledLocalFocus)

        // 4) 补推 20pt (累计 40pt >= 36pt) 跨向 Win 4K 150%，且落点深度为 60.0px
        let outFx = sm.handleLocalCursorMove(to: CGPoint(x: 1511.9, y: 490), delta: CGVector(dx: 20, dy: 0), context: nonDriverCalCtx, nowMs: 1750)
        try kvmExpect(sm.state.isCrossedToPeer)
        var enterOut: KvmCrossEnterPayload?
        for e in outFx { if case .sendCrossEnter(let p) = e { enterOut = p } }
        try kvmExpect(enterOut != nil)
        try kvmExpectNear(enterOut!.entryX, 60.0, tolerance: 1e-6)
    }

    test("校准退出零回归 7: 退出校准立即 100% 恢复日常 3.0pt 轻触即跨、6.0pt 落点与 28ms 驻留") {
        let macDisp = makeDisplay(key: "mac-1", name: "Mac", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let winDisp = makeDisplay(key: "win-1", name: "Win", boundsW: 2560, boundsH: 1440, widthMm: 597, heightMm: 336)
        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])
        let layout = PeerLayoutEngine.defaultLayout(anchorHostId: "MAC", anchorDisplay: macDisp, peerHostId: "WIN", peerDisplay: winDisp, updatedAtMs: 1000)

        let calCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: true, isCalibrationSessionActive: true
        )
        let normalCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "Win",
            localTopology: macTopo, peerTopology: winTopo, sharedLayout: layout,
            isCalibrationFreeCrossActive: false, isCalibrationSessionActive: false
        )

        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1000)
        _ = sm.setCalibrationFreeCrossActive(true, context: calCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1010)
        // 校准期 2.5pt 轻触被阻尼墙拦截
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2557.5, y: 720), delta: CGVector(dx: 2, dy: 0), context: calCtx, nowMs: 1020).isEmpty)

        // 退出校准
        _ = sm.setCalibrationFreeCrossActive(false, context: normalCtx, cursor: CGPoint(x: 2500, y: 720), nowMs: 1050)
        try kvmExpectEqual(sm.isCalibrationDampingActive(context: normalCtx), false)

        // 1) 非校准态在距边 2.5pt (<= 3.0pt) 仅轻推 1.0pt 立即 0ms 秒跨，落点回落为 6.0pt！
        let fastCrossFx = sm.handleLocalCursorMove(to: CGPoint(x: 2557.5, y: 720), delta: CGVector(dx: 1, dy: 0), context: normalCtx, nowMs: 1060)
        try kvmExpect(sm.state.isCrossedToPeer, "normal mode must cross immediately at dPerp=2.5pt (<=3.0pt) with dx=1")
        var enterPayload: KvmCrossEnterPayload?
        for e in fastCrossFx { if case .sendCrossEnter(let p) = e { enterPayload = p } }
        try kvmExpect(enterPayload != nil)
        try kvmExpectNear(enterPayload!.entryX, SoftKvmWireConstants.edgeEntryInsetPt, tolerance: 1e-6)

        // 2) 非校准态跨回驻留窗恢复为 28ms：+20ms 拦截，脱离 >=14pt 后在 +30ms (<180ms!) 立即秒跨！
        _ = sm.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 33, fromHostId: "WIN", targetDisplayKey: "mac-1", entryX: 2554.0, entryY: 720.0, swapCmdCtrl: true, tsMs: 2000, unifiedTsUs: 2_000_000, leaseOwnerHostId: "WIN"),
            context: normalCtx,
            nowMs: 2000
        )
        // 先向内脱离 >= 14pt 使 spatialCleared = true
        _ = sm.handleLocalCursorMove(to: CGPoint(x: 2530.0, y: 720), delta: CGVector(dx: -24, dy: 0), context: normalCtx, nowMs: 2010)
        try kvmExpectEqual(sm.entryBounceGuard?.spatialCleared, true)
        // +20ms (<28ms) 拦截
        try kvmExpect(sm.handleLocalCursorMove(to: CGPoint(x: 2558.5, y: 720), delta: CGVector(dx: 5, dy: 0), context: normalCtx, nowMs: 2020).isEmpty)
        // +30ms (>=28ms, 远小于 180ms) 轻触即跨！
        let reCross30 = sm.handleLocalCursorMove(to: CGPoint(x: 2558.5, y: 720), delta: CGVector(dx: 2, dy: 0), context: normalCtx, nowMs: 2030)
        try kvmExpect(sm.state.isCrossedToPeer && !reCross30.isEmpty, "normal mode must restore 28ms dwell (not 180ms)")
    }

    // MARK: - 实机三屏夹心跨屏越过 Windows 屏幕 6 类现场回归测试（Scheme A 物理边框挡墙 + 内接缝免死区 + 共线零串扰 + 返回围栏）

    test("三屏夹心越屏修复: 漏洞①异构PPI溢出物理挡墙、漏洞②内缝免12pt死区、漏洞③共线零串扰与0x30空间收敛围栏") {
        // 1:1 复刻实机桌面布局: [左: Mac RedMi竖屏 (0,0,1440x2560, 340.2x599.3mm)] <-> [中: Win RedMi横屏 (3840x2160, 597x336mm)] <-> [右: Mac 内置 (1440,808,1512x982, 301.2x195.6mm)]
        let macLeft = PeerDisplayDescriptor(
            displayKey: "060B4AFF", name: "RedMi 竖屏", pnpId: "XMI27B3", serialNumber: 1,
            boundsX: 0, boundsY: 0, boundsW: 1440, boundsH: 2560,
            pixelWidth: 2880, pixelHeight: 5120, scaleFactor: 2.0,
            rotationDegrees: 90, orientedWidthMm: 340.2, orientedHeightMm: 599.3,
            isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x0F
        )
        let macRight = PeerDisplayDescriptor(
            displayKey: "37D8832A", name: "内置显示器", pnpId: "APP0001", serialNumber: 2,
            boundsX: 1440, boundsY: 808, boundsW: 1512, boundsH: 982,
            pixelWidth: 3024, pixelHeight: 1964, scaleFactor: 2.0,
            rotationDegrees: 0, orientedWidthMm: 301.2, orientedHeightMm: 195.6,
            isActive: true, isSmartMonitor: false, supportsDdcInput: false, anchoredVcp60: 0
        )
        let winMid = PeerDisplayDescriptor(
            displayKey: "WIN-MID", name: "RedMi 横屏", pnpId: "XMI27B3", serialNumber: 3,
            boundsX: 0, boundsY: 0, boundsW: 3840, boundsH: 2160,
            pixelWidth: 3840, pixelHeight: 2160, scaleFactor: 1.5,
            rotationDegrees: 0, orientedWidthMm: 597.0, orientedHeightMm: 336.0,
            isActive: true, isSmartMonitor: false, supportsDdcInput: true, anchoredVcp60: 0x0F
        )

        let macTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macLeft, macRight])
        let winTopo = PeerHostTopology(hostId: "WIN", hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winMid])
        let unified = UnifiedWorkspaceLayout(
            v: 2,
            updatedAtMs: 1_000,
            updatedByHostId: "MAC",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "060B4AFF",
                    name: "RedMi 竖屏", isBuiltin: false, isPrimary: true, rotationDegrees: 90,
                    widthMm: 340.2, heightMm: 599.3, logicalW: 1440, logicalH: 2560, xMm: 266.1, yMm: 547.7
                ),
                UnifiedDisplayPlacement(
                    hostId: "WIN", hostOs: "windows", hostName: "mpc", displayKey: "WIN-MID",
                    name: "RedMi 横屏", isBuiltin: false, isPrimary: true, rotationDegrees: 0,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160, xMm: 604.3, yMm: 618.5
                ),
                UnifiedDisplayPlacement(
                    hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "37D8832A",
                    name: "内置显示器", isBuiltin: true, isPrimary: false, rotationDegrees: 0,
                    widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982, xMm: 1202.4, yMm: 754.1
                ),
            ]
        )
        let ctx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "mpc",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified
        )

        let seams = SoftKvmStateMachine.resolveActiveSeams(context: ctx)
        try kvmExpectEqual(seams.count, 2)
        let leftSeam = seams.first { $0.localDisplay.displayKey == "060B4AFF" }!
        let rightSeam = seams.first { $0.localDisplay.displayKey == "37D8832A" }!
        try kvmExpect(leftSeam.isInternalLocalSeam && !leftSeam.startBackedByLocalDisplay && leftSeam.endBackedByLocalDisplay)
        try kvmExpect(rightSeam.isInternalLocalSeam && rightSeam.startBackedByLocalDisplay && rightSeam.endBackedByLocalDisplay)

        // (1) 漏洞 ① (#484 -> #485): 左屏底部 [1725.7, 1737.7] 正常跨入 Windows 左边；
        //     低于 Windows 物理底边的异构 PPI 溢出段 (1737.7, 1790.0] 按物理边框挡在左屏 x=1439，绝不飞跃到右屏！
        var sm1 = SoftKvmStateMachine()
        _ = sm1.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1420, y: 1732), nowMs: 1000)
        let hit1732 = sm1.handleLocalCursorMove(to: CGPoint(x: 1444, y: 1732), delta: CGVector(dx: 24, dy: 0), context: ctx, nowMs: 1010)
        try kvmExpect(sm1.state.isCrossedToPeer, "Y=1732 (within physical Windows overlap) must enter Windows instead of leaking")
        try kvmExpect(hit1732.contains {
            if case .sendCrossEnter(let p) = $0 { return p.targetDisplayKey == "WIN-MID" && p.entryX < 20.0 }
            return false
        })

        var smWall = SoftKvmStateMachine()
        _ = smWall.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1428, y: 1760), nowMs: 1100)
        let wallFx = smWall.handleLocalCursorMove(to: CGPoint(x: 1446, y: 1762), delta: CGVector(dx: 18, dy: 2), context: ctx, nowMs: 1110)
        try kvmExpectEqual(smWall.state, .armedLocal, "Y=1762 below physical Windows bottom must NOT cross to Windows")
        try kvmExpectEqual(wallFx, [.clampLocalCursorToBezel(to: CGPoint(x: 1439.0, y: 1762.0))], "Scheme A must clamp cursor at left screen right bezel x=1439")
        // 沿挡墙向上滑进 Y=1735（钳位在 (1439, 1735)）再向右推至 Y=1730（交点 crossY=1734.2 <= 1737.7）-> 立即正常跨入 Windows 左边缘！
        let slideWall1735 = smWall.handleLocalCursorMove(to: CGPoint(x: 1442, y: 1735), delta: CGVector(dx: 3, dy: -27), context: ctx, nowMs: 1118)
        try kvmExpectEqual(slideWall1735, [.clampLocalCursorToBezel(to: CGPoint(x: 1439.0, y: 1735.0))])
        let slideUpCross = smWall.handleLocalCursorMove(to: CGPoint(x: 1445, y: 1730), delta: CGVector(dx: 6, dy: -5), context: ctx, nowMs: 1125)
        try kvmExpect(smWall.state.isCrossedToPeer && !slideUpCross.isEmpty, "sliding up along bezel wall into Windows overlap must cross cleanly")

        // (2) 漏洞 ② (#488 -> #489, #536 -> #537): 右屏左上角 [808, 820) 与左下角 (1778, 1790] 0 死区，向左移 100% 跨入 Windows 右边缘！
        for cornerY in [808.5, 817.6, 1785.0, 1789.5] {
            var sm2 = SoftKvmStateMachine()
            _ = sm2.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1446, y: cornerY), nowMs: 2000)
            let fx = sm2.handleLocalCursorMove(to: CGPoint(x: 1438.5, y: cornerY), delta: CGVector(dx: -8, dy: 0), context: ctx, nowMs: 2040)
            try kvmExpect(sm2.state.isCrossedToPeer, "right screen corner Y=\(cornerY) must enter Windows right edge instead of leaking to left Mac screen")
            try kvmExpect(fx.contains {
                if case .sendCrossEnter(let p) = $0 { return p.targetDisplayKey == "WIN-MID" && p.entryX > 3800.0 }
                return false
            })
        }

        // (3) 漏洞 ③A (#500 -> #501): 返回右屏 (1446.0, 939.4) 后防反弹驻留/浅推期间向左越过 x=1440，被物理挡墙钳位在右屏 x=1441，绝不漏进左屏！
        var sm3 = SoftKvmStateMachine()
        _ = sm3.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1450, y: 939.4), nowMs: 3000)
        _ = sm3.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 500, fromHostId: "WIN", targetDisplayKey: "37D8832A", entryX: 1446.0, entryY: 939.4, swapCmdCtrl: true, tsMs: 3100, unifiedTsUs: 3_100_000, leaseOwnerHostId: "MAC"),
            context: ctx,
            nowMs: 3100
        )
        let shallowLeakFx = sm3.handleLocalCursorMove(to: CGPoint(x: 1439.2, y: 940.0), delta: CGVector(dx: -7, dy: 1), context: ctx, nowMs: 3115)
        try kvmExpectEqual(sm3.state, .pooledLocalFocus)
        try kvmExpectEqual(shallowLeakFx, [.clampLocalCursorToBezel(to: CGPoint(x: 1441.0, y: 940.0))], "bounce-guarded inner seam must clamp on right screen x=1441 instead of leaking to left screen")
        // 驻留满 28ms 后连续向左外推 >= 10pt -> 顺利原路跨回 Windows 右边缘！
        let pushBackFx = sm3.handleLocalCursorMove(to: CGPoint(x: 1431.0, y: 940.0), delta: CGVector(dx: -10, dy: 0), context: ctx, nowMs: 3135)
        try kvmExpect(sm3.state.isCrossedToPeer && pushBackFx.contains {
            if case .sendCrossEnter(let p) = $0 { return p.entryX > 3800.0 }
            return false
        }, "pushing >=10pt after 28ms dwell must cross back to Windows right edge")

        // (4) 漏洞 ③B (#556 -> #557): 光标在左竖屏 x=1438.6 向左回拉 d=(-5,-2)，绝不误触发右屏 Seam 2！
        var sm4 = SoftKvmStateMachine()
        _ = sm4.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1439.2, y: 1563.0), nowMs: 4000)
        let pullLeftOnLeftScreen = sm4.handleLocalCursorMove(to: CGPoint(x: 1438.6, y: 1562.2), delta: CGVector(dx: -5, dy: -2), context: ctx, nowMs: 4050)
        try kvmExpect(pullLeftOnLeftScreen.isEmpty && sm4.state == .armedLocal, "pulling left on left screen at x=1438.6 must NEVER trigger right screen Seam 2")

        // (5) 漏洞 ③C (#564 -> #565): 1000Hz 从 Windows 左边缘快速划回左竖屏 (1434.0, 1378.9)，
        //     8ms 内右屏旧停泊点 (1441.0, 1279.8) 在途帧被 KvmReturnWarpSpatialFence 拦截，且 28ms 共线驻留护盾双重保护绝不反弹回 Windows 右边！
        var fence = KvmReturnWarpSpatialFence()
        let warpNs: UInt64 = 10_000_000_000
        fence.arm(from: CGPoint(x: 1441.0, y: 1279.8), to: CGPoint(x: 1434.0, y: 1378.9), warpTimestampNs: warpNs)
        // +8ms 到达但坐标仍停在旧停泊点附近的在途未收敛帧 -> 必须拦截！
        try kvmExpectEqual(
            fence.shouldIgnoreStaleFrame(location: CGPoint(x: 1432.9, y: 1279.7), eventTimestampNs: warpNs + 8_000_000, nowNs: warpNs + 8_100_000),
            true,
            "in-flight frame still near right-screen pre-warp anchor must be ignored"
        )
        // +9ms WindowServer Warp 生效后落到左竖屏目标点附近的真实帧 -> 立即放行并自动撤防！
        try kvmExpectEqual(
            fence.shouldIgnoreStaleFrame(location: CGPoint(x: 1426.0, y: 1378.9), eventTimestampNs: warpNs + 9_000_000, nowNs: warpNs + 9_100_000),
            false,
            "converged frame near left-screen return target must pass and disarm fence"
        )
        try kvmExpectEqual(fence.isArmed, false)

        // 同时验证状态机层 28ms 共线反向接缝驻留护盾：刚跨入左屏 8ms 内即使喂入右屏越界帧也绝不触发右屏 Seam 2
        var sm5 = SoftKvmStateMachine()
        _ = sm5.toggleCrossingMode(context: ctx, cursor: CGPoint(x: 1400, y: 1378.9), nowMs: 5000)
        _ = sm5.handleIncomingCrossEnter(
            KvmCrossEnterPayload(sessionId: 564, fromHostId: "WIN", targetDisplayKey: "060B4AFF", entryX: 1434.0, entryY: 1378.9, swapCmdCtrl: true, tsMs: 5100, unifiedTsUs: 5_100_000, leaseOwnerHostId: "MAC"),
            context: ctx,
            nowMs: 5100
        )
        let race8ms = sm5.handleLocalCursorMove(
            to: CGPoint(x: 1432.9, y: 1279.7),
            from: CGPoint(x: 1441.0, y: 1279.8),
            delta: CGVector(dx: -13, dy: 0),
            context: ctx,
            nowMs: 5108
        )
        let hasUnexpectedCrossEnter = race8ms.contains {
            if case .sendCrossEnter = $0 { return true }
            return false
        }
        try kvmExpect(!hasUnexpectedCrossEnter && sm5.state == .pooledLocalFocus, "8ms co-linear opposite seam dwell shield must block bounce back to Windows right edge")

        // (6) 边界保护：物理上真正相邻的两块本机屏（MacLeft <-> MacRight <-> Win）绝不被挡墙拦截；对端断连时夹心屏自动恢复原生直通
        let adjacentUnified = UnifiedWorkspaceLayout(
            v: 2,
            updatedAtMs: 2_000,
            updatedByHostId: "MAC",
            displays: [
                UnifiedDisplayPlacement(
                    hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "060B4AFF",
                    name: "RedMi 竖屏", isBuiltin: false, isPrimary: true, rotationDegrees: 90,
                    widthMm: 340.2, heightMm: 599.3, logicalW: 1440, logicalH: 2560, xMm: 0.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "MAC", hostOs: "macos", hostName: "Mac", displayKey: "37D8832A",
                    name: "内置显示器", isBuiltin: true, isPrimary: false, rotationDegrees: 0,
                    widthMm: 301.2, heightMm: 195.6, logicalW: 1512, logicalH: 982, xMm: 340.2, yMm: 200.0
                ),
                UnifiedDisplayPlacement(
                    hostId: "WIN", hostOs: "windows", hostName: "mpc", displayKey: "WIN-MID",
                    name: "RedMi 横屏", isBuiltin: false, isPrimary: true, rotationDegrees: 0,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 3840, logicalH: 2160, xMm: 641.4, yMm: 130.0
                ),
            ]
        )
        let adjacentCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, role: .controller,
            localHostId: "MAC", peerHostName: "mpc",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: adjacentUnified
        )
        let adjSeams = SoftKvmStateMachine.resolveActiveSeams(context: adjacentCtx)
        try kvmExpect(SoftKvmStateMachine.resolveBlockedLocalBoundaries(context: adjacentCtx, activeSeams: adjSeams).isEmpty, "physically adjacent local displays must NEVER be blocked")

        let offlineCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: false, role: .controller,
            localHostId: "MAC", peerHostName: "mpc",
            localTopology: macTopo, peerTopology: winTopo, unifiedLayout: unified
        )
        try kvmExpect(SoftKvmStateMachine.resolveBlockedLocalBoundaries(context: offlineCtx, activeSeams: []).isEmpty, "offline peer must leave native local display traversal unobstructed")
    }

    if failed > 0 {
        fputs("❌ Soft KVM 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("  (\(passed) 项 Soft KVM 核心测试通过)")
}
