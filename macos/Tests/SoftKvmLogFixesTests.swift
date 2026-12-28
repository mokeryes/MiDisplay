import CoreGraphics
import Foundation

private struct SoftKvmLogFixTestError: Error, CustomStringConvertible {
    let description: String
}

private func logFixExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw SoftKvmLogFixTestError(description: message)
    }
}

private func logFixExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SoftKvmLogFixTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func logFixExpectNear(_ actual: Double, _ expected: Double, tolerance: Double = 0.01, _ message: String = "") throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw SoftKvmLogFixTestError(
            description: "\(prefix)expected \(expected) ± \(tolerance), got \(actual)"
        )
    }
}

private func makeLogFixDisplay(
    key: String,
    name: String,
    boundsX: Double = 0,
    boundsY: Double = 0,
    boundsW: Double = 2560,
    boundsH: Double = 1440,
    widthMm: Double = 597,
    heightMm: Double = 336,
    isActive: Bool = true
) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: key,
        name: name,
        pnpId: "XMI2701",
        serialNumber: 10001,
        boundsX: boundsX,
        boundsY: boundsY,
        boundsW: boundsW,
        boundsH: boundsH,
        pixelWidth: Int(boundsW * 2),
        pixelHeight: Int(boundsH * 2),
        scaleFactor: 2.0,
        rotationDegrees: 0,
        orientedWidthMm: widthMm,
        orientedHeightMm: heightMm,
        isActive: isActive,
        isSmartMonitor: false,
        supportsDdcInput: true,
        anchoredVcp60: 0x0F
    )
}

func runSoftKvmLogFixesTests() {
    print("Soft KVM Log Fixes (Bug A extractReconcileReason, Bug B 0x30 Topology Gate, Telemetry queueDelayMs):")
    var passed = 0
    var failed = 0

    func test(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("  ✓ \(name)")
        } catch {
            failed += 1
            print("  ✗ \(name): \(error)")
        }
    }

    let macId = "mac-host"
    let winId = "win-host"
    let localDisp = makeLogFixDisplay(key: "mac-main", name: "Mac", isActive: true)
    let localInactiveDisp = makeLogFixDisplay(key: "mac-main", name: "Mac", isActive: false)
    let peerDisp = makeLogFixDisplay(key: "win-main", name: "Win", isActive: true)
    let peerInactiveDisp = makeLogFixDisplay(key: "win-main", name: "Win", isActive: false)

    let macActiveTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [localDisp])
    let macZeroTopo = PeerHostTopology(hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [localInactiveDisp])
    let peerActiveTopo = PeerHostTopology(hostId: winId, hostName: "WinPC", os: "windows", activeDisplayCount: 1, displays: [peerDisp])
    let peerZeroTopo = PeerHostTopology(hostId: winId, hostName: "WinPC", os: "windows", activeDisplayCount: 0, displays: [peerInactiveDisp])

    let validLayout = PeerLayoutEngine.defaultLayout(
        anchorHostId: macId,
        anchorDisplay: localDisp,
        peerHostId: winId,
        peerDisplay: peerDisp,
        updatedAtMs: 1
    )

    let normalCtx = SoftKvmContext(
        isEnabled: true,
        isPeerConnected: true,
        localHostId: macId,
        peerHostName: "WinPC",
        localTopology: macActiveTopo,
        peerTopology: peerActiveTopo,
        sharedLayout: validLayout,
        localOs: "macos",
        peerOs: "windows"
    )

    // MARK: - Bug A: extractReconcileReason

    test("Bug A: extractReconcileReason parses reconcileTopology effects accurately for all branches") {
        // 1. .pooledLocalFocus -> .locked due to no_active_peer_display
        var sm1 = SoftKvmStateMachine()
        _ = sm1.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1_000)
        try logFixExpectEqual(sm1.state, .pooledLocalFocus)
        let peerZeroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerZeroTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        let fxPeerZero = sm1.reconcileTopology(context: peerZeroCtx, nowMs: 1_100)
        try logFixExpectEqual(sm1.state, .locked)
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: fxPeerZero, oldState: .pooledLocalFocus, context: peerZeroCtx),
            "no_active_peer_display",
            "peer 0 display should not be misreported as local_no_active_display"
        )

        // 2. .pooledLocalFocus -> .locked due to peer_disconnected
        var sm2 = SoftKvmStateMachine()
        _ = sm2.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1_000)
        let disconnectedCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: false,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerActiveTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        let fxDisconnected = sm2.reconcileTopology(context: disconnectedCtx, nowMs: 1_100)
        try logFixExpectEqual(sm2.state, .locked)
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: fxDisconnected, oldState: .pooledLocalFocus, context: disconnectedCtx),
            "peer_disconnected"
        )

        // 3. .pooledLocalFocus -> .locked due to no_overlapping_seam
        var sm3 = SoftKvmStateMachine()
        _ = sm3.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1_000)
        let noSeamLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 2,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: macId,
                    hostOs: "macos",
                    hostName: "Mac",
                    displayKey: "mac-main",
                    name: "Mac",
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 0,
                    yMm: 0
                ),
                UnifiedDisplayPlacement(
                    hostId: winId,
                    hostOs: "windows",
                    hostName: "WinPC",
                    displayKey: "win-main",
                    name: "Win",
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 2000,
                    yMm: 2000
                ),
            ]
        )
        let noSeamCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerActiveTopo,
            sharedLayout: nil,
            unifiedLayout: noSeamLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        let fxNoSeam = sm3.reconcileTopology(context: noSeamCtx, nowMs: 1_100)
        try logFixExpectEqual(sm3.state, .locked)
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: fxNoSeam, oldState: .pooledLocalFocus, context: noSeamCtx),
            "no_overlapping_seam"
        )

        // 4. .pooledLocalFocus -> .locked due to local_no_active_display
        var sm4 = SoftKvmStateMachine()
        _ = sm4.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 1200, y: 720), nowMs: 1_000)
        let localZeroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macZeroTopo,
            peerTopology: peerActiveTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        let fxLocalZero = sm4.reconcileTopology(context: localZeroCtx, nowMs: 1_100)
        try logFixExpectEqual(sm4.state, .locked)
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: fxLocalZero, oldState: .pooledLocalFocus, context: localZeroCtx),
            "local_no_active_display"
        )

        // 5. .pooledRemoteFocus -> .locked due to peer_no_active_display
        var sm5 = SoftKvmStateMachine()
        _ = sm5.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 2540, y: 720), nowMs: 1_000)
        _ = sm5.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 12, dy: 0),
            context: normalCtx,
            nowMs: 1_010,
            unifiedTsUs: 1_010_000,
            leaseOwnerHostId: macId
        )
        try logFixExpect(sm5.state.isPooledRemoteFocus)
        let oldRemoteState = sm5.state
        let fxRemotePeerZero = sm5.reconcileTopology(context: peerZeroCtx, nowMs: 1_100)
        try logFixExpectEqual(sm5.state, .locked)
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: fxRemotePeerZero, oldState: oldRemoteState, context: peerZeroCtx),
            "peer_no_active_display"
        )
    }

    test("Bug A: extractReconcileReason handles calibration-free (!wasToggleActive) fallback & effect priority") {
        let hiddenOnly: [SoftKvmEffect] = [.updateOverlay(.hidden)]

        let localZeroCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: macId,
            localTopology: macZeroTopo, peerTopology: peerActiveTopo, sharedLayout: validLayout
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledLocalFocus, context: localZeroCtx),
            "local_no_active_display"
        )

        let disconnectedCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: false, localHostId: macId,
            localTopology: macActiveTopo, peerTopology: peerActiveTopo, sharedLayout: validLayout
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledLocalFocus, context: disconnectedCtx),
            "peer_disconnected"
        )

        let peerZeroCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: macId,
            localTopology: macActiveTopo, peerTopology: peerZeroTopo, sharedLayout: validLayout
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledLocalFocus, context: peerZeroCtx),
            "no_active_peer_display"
        )

        let noSeamLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 2,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: macId,
                    hostOs: "macos",
                    hostName: "Mac",
                    displayKey: "mac-main",
                    name: "Mac",
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 0,
                    yMm: 0
                ),
                UnifiedDisplayPlacement(
                    hostId: winId,
                    hostOs: "windows",
                    hostName: "WinPC",
                    displayKey: "win-main",
                    name: "Win",
                    widthMm: 597,
                    heightMm: 336,
                    logicalW: 2560,
                    logicalH: 1440,
                    xMm: 2000,
                    yMm: 2000
                ),
            ]
        )
        let noSeamCtx = SoftKvmContext(
            isEnabled: true, isPeerConnected: true, localHostId: macId,
            localTopology: macActiveTopo, peerTopology: peerActiveTopo, sharedLayout: nil, unifiedLayout: noSeamLayout
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledLocalFocus, context: noSeamCtx),
            "no_overlapping_seam"
        )

        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledLocalFocus, context: normalCtx),
            "topology_gate_blocked"
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .pooledRemoteFocus(sessionId: 7), context: normalCtx),
            "peer_no_active_display"
        )
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: hiddenOnly, oldState: .locked, context: normalCtx),
            "topology_gate_blocked"
        )

        // Priority: notifyEmergencyReclaim > notifyCrossingModeChanged > sendControlSync
        let multiEffects: [SoftKvmEffect] = [
            .sendControlSync(KvmControlSyncPayload(sessionId: 1, action: KvmControlSyncPayload.actionCrossingModeSync, targetDisplayKey: "", reason: "sync_reason")),
            .notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "mode_reason"),
            .notifyEmergencyReclaim(reason: "reclaim_reason"),
        ]
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: multiEffects, oldState: .pooledLocalFocus, context: normalCtx),
            "reclaim_reason"
        )
        let modeAndSyncEffects: [SoftKvmEffect] = [
            .sendControlSync(KvmControlSyncPayload(sessionId: 1, action: KvmControlSyncPayload.actionCrossingModeSync, targetDisplayKey: "", reason: "sync_reason")),
            .notifyCrossingModeChanged(active: false, cursorLockedOnPeer: false, reason: "mode_reason"),
        ]
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: modeAndSyncEffects, oldState: .pooledLocalFocus, context: normalCtx),
            "mode_reason"
        )
        let syncOnlyEffects: [SoftKvmEffect] = [
            .sendControlSync(KvmControlSyncPayload(sessionId: 1, action: KvmControlSyncPayload.actionEmergencyReclaim, targetDisplayKey: "", reason: "sync_reason")),
        ]
        try logFixExpectEqual(
            SoftKvmStateMachine.extractReconcileReason(from: syncOnlyEffects, oldState: .locked, context: normalCtx),
            "sync_reason"
        )
    }

    // MARK: - Bug B: handleIncomingCrossEnter Topology Gate

    test("Bug B: .locked + peer 0 active displays rejects v1 & v2 0x30 without entering pooledLocalFocus") {
        let peerZeroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerZeroTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )

        // v1 payload (no leaseOwnerHostId / unifiedTsUs)
        var smV1 = SoftKvmStateMachine()
        let v1Enter = KvmCrossEnterPayload(
            sessionId: 11,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 700,
            swapCmdCtrl: false,
            tsMs: 2_000
        )
        let fxV1 = smV1.handleIncomingCrossEnter(v1Enter, context: peerZeroCtx, nowMs: 2_000)
        try logFixExpectEqual(smV1.state, .locked, "v1 0x30 with peer 0 display must remain .locked")
        try logFixExpectEqual(smV1.ledger.poolMode, .locked, "v1 0x30 must keep poolMode .locked")
        try logFixExpect(!smV1.isCrossingToggleActive, "must not flip isCrossingToggleActive")
        try logFixExpect(!fxV1.contains { if case .warpLocalCursor = $0 { return true }; return false }, "must not emit .warpLocalCursor")
        let reclaimV1 = fxV1.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p }
            return nil
        }
        try logFixExpectEqual(reclaimV1.count, 1)
        try logFixExpectEqual(reclaimV1[0].action, KvmControlSyncPayload.actionEmergencyReclaim)
        try logFixExpectEqual(reclaimV1[0].reason, "no_active_peer_display")

        // v2 payload (with leaseOwnerHostId & unifiedTsUs)
        var smV2 = SoftKvmStateMachine()
        let v2Enter = KvmCrossEnterPayload(
            sessionId: 12,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 700,
            swapCmdCtrl: false,
            tsMs: 2_100,
            unifiedTsUs: 2_100_000,
            leaseOwnerHostId: winId,
            heldButtonsMask: 0
        )
        let fxV2 = smV2.handleIncomingCrossEnter(v2Enter, context: peerZeroCtx, nowMs: 2_100)
        try logFixExpectEqual(smV2.state, .locked, "v2 0x30 with peer 0 display must remain .locked")
        try logFixExpectEqual(smV2.ledger.poolMode, .locked, "v2 0x30 must not upgrade poolMode to .pooledOpen")
        try logFixExpect(!smV2.isCrossingToggleActive)
        try logFixExpect(!fxV2.contains { if case .warpLocalCursor = $0 { return true }; return false })
        let reclaimV2 = fxV2.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p }
            return nil
        }
        try logFixExpectEqual(reclaimV2.count, 1)
        try logFixExpectEqual(reclaimV2[0].action, KvmControlSyncPayload.actionEmergencyReclaim)
        try logFixExpectEqual(reclaimV2[0].reason, "no_active_peer_display")
    }

    test("Bug B: .locked + all shared displays owned by local rejects 0x30 with no_active_peer_display") {
        let sharedOwnedCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerActiveTopo,
            sharedLayout: validLayout,
            portHostAllSharedDisplaysOnLocal: true,
            peerIndependentActiveDisplayCount: 0,
            localOs: "macos",
            peerOs: "windows"
        )
        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(
            sessionId: 20,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 600,
            swapCmdCtrl: false,
            tsMs: 3_000,
            unifiedTsUs: 3_000_000,
            leaseOwnerHostId: winId,
            heldButtonsMask: 0
        )
        let fx = sm.handleIncomingCrossEnter(enter, context: sharedOwnedCtx, nowMs: 3_000)
        try logFixExpectEqual(sm.state, .locked)
        try logFixExpectEqual(sm.ledger.poolMode, .locked)
        try logFixExpect(!fx.contains { if case .warpLocalCursor = $0 { return true }; return false })
        let syncs = fx.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p }
            return nil
        }
        try logFixExpectEqual(syncs.count, 1)
        try logFixExpectEqual(syncs[0].action, KvmControlSyncPayload.actionEmergencyReclaim)
        try logFixExpectEqual(syncs[0].reason, "no_active_peer_display")
    }

    test("Bug B: .pooledRemoteFocus + peer 0 active displays converges directly to .locked on 0x30") {
        var sm = SoftKvmStateMachine()
        _ = sm.toggleCrossingMode(context: normalCtx, cursor: CGPoint(x: 2540, y: 720), nowMs: 1_000)
        _ = sm.handleLocalCursorMove(
            to: CGPoint(x: 2559.5, y: 720),
            delta: CGVector(dx: 12, dy: 0),
            context: normalCtx,
            nowMs: 1_010,
            unifiedTsUs: 1_010_000,
            leaseOwnerHostId: macId
        )
        try logFixExpect(sm.state.isPooledRemoteFocus)

        let peerZeroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: peerZeroTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        let returnEnter = KvmCrossEnterPayload(
            sessionId: 2,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 720,
            swapCmdCtrl: false,
            tsMs: 1_200,
            unifiedTsUs: 1_200_000,
            leaseOwnerHostId: winId,
            heldButtonsMask: 0,
            prevSessionId: 1
        )
        let fx = sm.handleIncomingCrossEnter(returnEnter, context: peerZeroCtx, nowMs: 1_200)
        try logFixExpectEqual(sm.state, .locked, "must converge directly to .locked without jittering into .pooledLocalFocus")
        try logFixExpectEqual(sm.ledger.poolMode, .locked)
        let releaseWarps = fx.compactMap { fx -> CGPoint? in
            if case .releaseLocalInput(let pt) = fx { return pt }
            return nil
        }
        try logFixExpectEqual(releaseWarps.count, 1, "must release local input and warp back to clamped entry point")
        try logFixExpect(fx.contains(.updateOverlay(.hidden)))
        let modeSyncs = fx.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx, p.action == KvmControlSyncPayload.actionCrossingModeSync { return p }
            return nil
        }
        try logFixExpectEqual(modeSyncs.count, 1)
        try logFixExpectEqual(modeSyncs[0].crossingActive, false)
        try logFixExpectEqual(modeSyncs[0].cursorLockedOnPeer, false)
        try logFixExpectEqual(modeSyncs[0].reason, "no_active_peer_display")
    }

    test("Bug B: .locked + local 0 active displays rejects 0x30 with local_no_active_display") {
        let localZeroCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macZeroTopo,
            peerTopology: peerActiveTopo,
            sharedLayout: validLayout,
            localOs: "macos",
            peerOs: "windows"
        )
        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(
            sessionId: 30,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 2558,
            entryY: 500,
            swapCmdCtrl: false,
            tsMs: 4_000,
            unifiedTsUs: 4_000_000,
            leaseOwnerHostId: winId,
            heldButtonsMask: 0
        )
        let fx = sm.handleIncomingCrossEnter(enter, context: localZeroCtx, nowMs: 4_000)
        try logFixExpectEqual(sm.state, .locked)
        try logFixExpectEqual(sm.ledger.poolMode, .locked)
        try logFixExpect(!fx.contains { if case .warpLocalCursor = $0 { return true }; return false })
        let syncs = fx.compactMap { fx -> KvmControlSyncPayload? in
            if case .sendControlSync(let p) = fx { return p }
            return nil
        }
        try logFixExpectEqual(syncs.count, 1)
        try logFixExpectEqual(syncs[0].action, KvmControlSyncPayload.actionEmergencyReclaim)
        try logFixExpectEqual(syncs[0].reason, "local_no_active_display")
    }

    test("Bug B: peerTopology == nil legacy compatibility still allows entering .pooledLocalFocus on 0x30") {
        let legacyNilPeerCtx = SoftKvmContext(
            isEnabled: true,
            isPeerConnected: true,
            localHostId: macId,
            peerHostName: "WinPC",
            localTopology: macActiveTopo,
            peerTopology: nil,
            sharedLayout: nil,
            localOs: "macos",
            peerOs: "windows"
        )
        var sm = SoftKvmStateMachine()
        let enter = KvmCrossEnterPayload(
            sessionId: 40,
            fromHostId: winId,
            targetDisplayKey: "mac-main",
            entryX: 1000,
            entryY: 500,
            swapCmdCtrl: false,
            tsMs: 5_000
        )
        let fx = sm.handleIncomingCrossEnter(enter, context: legacyNilPeerCtx, nowMs: 5_000)
        try logFixExpectEqual(sm.state, .pooledLocalFocus, "nil peerTopology compatibility path must still enter .pooledLocalFocus")
        try logFixExpect(fx.contains { if case .warpLocalCursor = $0 { return true }; return false })
    }

    // MARK: - Telemetry queueDelayMs return value

    test("Telemetry: KvmSessionTelemetryTracker.recordMouseMoveEvent returns accurate queueDelayMs") {
        var tracker = KvmSessionTelemetryTracker()

        // Normal sample: 4.5ms
        let normalDelay = tracker.recordMouseMoveEvent(
            eventTimestampNs: 1_000_000_000,
            nowNs: 1_004_500_000
        )
        try logFixExpect(normalDelay != nil, "normal sample must return queueDelayMs")
        try logFixExpectNear(normalDelay ?? -1, 4.5, tolerance: 0.001)

        // High-delay sample >= 30ms: 42.25ms
        let highDelay = tracker.recordMouseMoveEvent(
            eventTimestampNs: 1_010_000_000,
            nowNs: 1_052_250_000
        )
        try logFixExpect(highDelay != nil, "high-delay sample must return queueDelayMs")
        try logFixExpectNear(highDelay ?? -1, 42.25, tolerance: 0.001)
        try logFixExpect((highDelay ?? 0) >= 30.0)

        // Sub-1ms timestamp rounding skew clamped to 0.0ms
        let skewDelay = tracker.recordMouseMoveEvent(
            eventTimestampNs: 1_100_500_000,
            nowNs: 1_100_000_000
        )
        try logFixExpectEqual(skewDelay, 0.0)

        // Invalid samples return nil
        let zeroTs = tracker.recordMouseMoveEvent(eventTimestampNs: 0, nowNs: 2_000_000_000)
        try logFixExpectEqual(zeroTs, nil)

        let farFutureTs = tracker.recordMouseMoveEvent(eventTimestampNs: 2_005_000_000, nowNs: 2_000_000_000)
        try logFixExpectEqual(farFutureTs, nil)

        let implausibleDelay = tracker.recordMouseMoveEvent(
            eventTimestampNs: 2_000_000_000,
            nowNs: 15_000_000_000
        )
        try logFixExpectEqual(implausibleDelay, nil)
    }

    print("Soft KVM Log Fixes tests: \(passed) passed, \(failed) failed")
    if failed > 0 {
        exit(1)
    }
}
