import CoreGraphics
import Foundation

private struct CustodyGuardTestError: Error, CustomStringConvertible {
    let description: String
}

private func custodyExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw CustodyGuardTestError(description: message)
    }
}

private func custodyExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw CustodyGuardTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func makeGuardSystemDisplay(
    id: CGDirectDisplayID,
    uuid: String,
    name: String,
    isBuiltin: Bool = false,
    isActive: Bool = true,
    isMain: Bool = false,
    bounds: CGRect,
    rotationDegrees: Int = 0,
    refreshRateHz: Int? = 60,
    widthMm: Double,
    heightMm: Double,
    nativePixelWidth: Int? = nil,
    nativePixelHeight: Int? = nil,
    panelMaxPixelWidth: Int? = nil,
    panelMaxPixelHeight: Int? = nil,
    vendorId: UInt32 = 0x61A9,
    modelId: UInt32 = 0x27B3,
    serialNumber: UInt32 = 0
) -> SystemDisplayInfo {
    let logicalW = max(1, Int(bounds.width.rounded()))
    let logicalH = max(1, Int(bounds.height.rounded()))
    return SystemDisplayInfo(
        id: id,
        name: name,
        isBuiltin: isBuiltin,
        isActive: isActive,
        isOnline: isActive,
        isMain: isMain,
        width: logicalW,
        height: logicalH,
        rotationDegrees: rotationDegrees,
        refreshRateHz: refreshRateHz,
        bounds: bounds,
        vendorId: vendorId,
        modelId: modelId,
        serialNumber: serialNumber,
        displayUUID: uuid,
        widthMm: widthMm,
        heightMm: heightMm,
        nativePixelWidth: nativePixelWidth ?? logicalW * 2,
        nativePixelHeight: nativePixelHeight ?? logicalH * 2,
        panelMaxPixelWidth: panelMaxPixelWidth ?? logicalW * 2,
        panelMaxPixelHeight: panelMaxPixelHeight ?? logicalH * 2
    )
}

private func makeGuardPeerDescriptor(from disp: SystemDisplayInfo) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: disp.stableSettingsKey,
        name: disp.name,
        pnpId: disp.pnpHardwareId,
        serialNumber: disp.serialNumber,
        boundsX: Double(disp.bounds.origin.x),
        boundsY: Double(disp.bounds.origin.y),
        boundsW: Double(disp.bounds.width),
        boundsH: Double(disp.bounds.height),
        pixelWidth: disp.nativePixelWidth,
        pixelHeight: disp.nativePixelHeight,
        scaleFactor: disp.width > 0 ? Double(disp.nativePixelWidth) / Double(disp.width) : 2.0,
        rotationDegrees: disp.normalizedRotation,
        orientedWidthMm: disp.orientedWidthMm,
        orientedHeightMm: disp.orientedHeightMm,
        isActive: disp.isActive,
        isBuiltin: disp.isBuiltin,
        isPrimary: disp.isMain,
        isSmartMonitor: false,
        supportsDdcInput: false,
        anchoredVcp60: 0,
        smartMonitorId: nil
    )
}

func runLayoutCustodyGuardTests() {
    print("Layout Custody Guard Tests (P0-2 & P0-3 Core):")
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
    let builtinKey = "MAC-BUILTIN-UUID"
    let landscapeKey = "MAC-LANDSCAPE-UUID"
    let portraitKey = "MAC-PORTRAIT-UUID"
    let winLandscapeKey = "WIN-LANDSCAPE-UUID"

    // Physical canonical desk layout (from real-machine P0-3 trace):
    // [Portrait(266.1mm, 336x597mm)] | [Landscape(603.2mm, 599x337mm)] | [Builtin(1202.4mm, 302x196mm)]
    func makeThreeScreenCanonical() -> [String: PeerRememberedOrigin] {
        [
            "\(macId)#\(portraitKey)": PeerRememberedOrigin(
                xMm: 266.1, yMm: 0.0, updatedAtMs: 1000,
                widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270,
                logicalWidth: 1440, logicalHeight: 2560,
                pixelWidth: 2880, pixelHeight: 5120,
                preferHiDPI: true, refreshRateHz: 144
            ),
            "\(macId)#\(landscapeKey)": PeerRememberedOrigin(
                xMm: 603.2, yMm: 130.0, updatedAtMs: 1000,
                widthMm: 599.2, heightMm: 337.0, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440,
                pixelWidth: 5120, pixelHeight: 2880,
                preferHiDPI: true, refreshRateHz: 144
            ),
            "\(winId)#\(winLandscapeKey)": PeerRememberedOrigin(
                xMm: 603.2, yMm: 130.0, updatedAtMs: 1000,
                widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0
            ),
            "\(macId)#\(builtinKey)": PeerRememberedOrigin(
                xMm: 1202.4, yMm: 401.0, updatedAtMs: 1000,
                widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0
            ),
        ]
    }

    func makeMergedLandscapeTopo(landscapeOnMac: Bool) -> PhysicalTopologyConfig {
        PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: macId,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-landscape",
                    endpointKeys: ["\(macId)|\(landscapeKey)", "\(winId)|\(winLandscapeKey)"],
                    activePortId: landscapeOnMac ? "p-mac" : "p-win",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|\(landscapeKey)", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|\(winLandscapeKey)", confirmed: true, detected: true),
                    ]
                ),
            ]
        )
    }

    test("P0-2a: 三屏物理在线但 id=2 属异机屏时，过滤口径统一识别跨机夹心并阻断局部子集 .permanently 写入") {
        let builtin = makeGuardSystemDisplay(
            id: 1, uuid: builtinKey, name: "MacBook", isBuiltin: true, isMain: true,
            bounds: CGRect(x: 0, y: 0, width: 1512, height: 982),
            rotationDegrees: 0, refreshRateHz: 120, widthMm: 302.0, heightMm: 196.0,
            vendorId: 0x0610, modelId: 0xA04E
        )
        // Landscape (id=2) is physically still active in WindowServer with drifted rotation/Hz,
        // while marked off-host because it is visibly displayed on the peer host.
        let landscape = makeGuardSystemDisplay(
            id: 2, uuid: landscapeKey, name: "RedMi Landscape", isBuiltin: false, isMain: false,
            bounds: CGRect(x: -2560, y: 0, width: 2560, height: 1440),
            rotationDegrees: 90, refreshRateHz: 60, widthMm: 599.2, heightMm: 337.0,
            serialNumber: 2
        )
        let portrait = makeGuardSystemDisplay(
            id: 3, uuid: portraitKey, name: "RedMi Portrait", isBuiltin: false, isMain: false,
            bounds: CGRect(x: -4000, y: -613, width: 1440, height: 2560),
            rotationDegrees: 0, refreshRateHz: 60, widthMm: 336.0, heightMm: 597.0,
            serialNumber: 3
        )
        let allDisplays = [builtin, landscape, portrait]
        let offHostIds: Set<CGDirectDisplayID> = [2]
        let canonical = makeThreeScreenCanonical()
        let topo = makeMergedLandscapeTopo(landscapeOnMac: false)
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: portraitKey, name: "Portrait", rotationDegrees: 270, widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560, xMm: 266.1, yMm: 0.0),
                UnifiedDisplayPlacement(hostId: winId, hostOs: "windows", hostName: "PC", displayKey: winLandscapeKey, name: "Landscape", isPrimary: true, rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440, xMm: 603.2, yMm: 130.0),
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: builtinKey, name: "MacBook", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302.0, heightMm: 196.0, logicalW: 1512, logicalH: 982, xMm: 1202.4, yMm: 401.0),
            ],
            physicalTopology: topo
        )

        // 1) effectiveActiveLocalDisplayKeys excludes off-host id=2 and ghost/inactive displays
        let ghost = makeGuardSystemDisplay(
            id: 99, uuid: "00000000-0000-0000-0000-000000000000", name: "Ghost", isActive: true,
            bounds: CGRect(x: 0, y: 0, width: 800, height: 600), widthMm: 200, heightMm: 150,
            vendorId: 0, modelId: 0, serialNumber: 0
        )
        let inactive = makeGuardSystemDisplay(
            id: 100, uuid: "INACTIVE-UUID", name: "Inactive", isActive: false,
            bounds: CGRect(x: 0, y: 0, width: 1920, height: 1080), widthMm: 500, heightMm: 280,
            serialNumber: 100
        )
        let effectiveKeys = DisplayConvergenceEvaluator.effectiveActiveLocalDisplayKeys(
            from: allDisplays + [ghost, inactive],
            offHostDisplayIds: offHostIds
        )
        try custodyExpectEqual(effectiveKeys, [builtinKey, portraitKey], "effectiveActiveLocalDisplayKeys 必须过滤 offHost id=2、非活跃屏与非法键")

        // 2) detectCrossHostSandwich on filtered {builtin, portrait} MUST report true (never false!)
        let sandwich = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: effectiveKeys,
            localHostId: macId,
            canonicalOrigins: canonical,
            currentLayout: layout,
            physicalTopology: topo
        )
        try custodyExpectEqual(sandwich.isSandwiched, true, "过滤异机 id=2 后必须准确判定为跨机夹心")
        try custodyExpectEqual(sandwich.xSandwiched, true)

        // 3) evaluateLocalOriginProjectionGuard forbids writing partial subset [builtin, portrait] vs [builtin, landscape, portrait]
        let allPhysicalKeys: Set<String> = [builtinKey, landscapeKey, portraitKey]
        let skipDecision = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: effectiveKeys,
            activeWorkspaceDisplayKeys: allPhysicalKeys,
            requestedPermanent: true,
            isSandwiched: false
        )
        try custodyExpectEqual(skipDecision, .skipPartialSubset(missingPhysicalKeys: [landscapeKey]))

        let fallbackDecision = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: effectiveKeys,
            activeWorkspaceDisplayKeys: allPhysicalKeys,
            requestedPermanent: true,
            isSandwiched: true,
            allowSessionFallbackOnPartialSubset: true
        )
        try custodyExpectEqual(
            fallbackDecision,
            .apply(usePermanentOption: false, downgradedReason: "partial_subset"),
            "即使允许局部子集回退会话态，也绝不允许 usePermanentOption == true"
        )

        // 4) planRotationAndModeRecovery skips excluded off-host id=2, while still recovering id=3
        let recovery = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId,
            activeDisplays: allDisplays,
            canonicalOrigins: canonical,
            excludedDisplayIds: offHostIds
        )
        try custodyExpectEqual(recovery.map(\.displayId), [3], "excludedDisplayIds 必须跳过异机屏 id=2")
        try custodyExpectEqual(recovery.first?.targetRotationDegrees, 270)
    }

    test("P0-2b: 全覆盖非夹心放行 .permanently；真断开二屏夹心降级为 .forSession") {
        let allThree: Set<String> = [builtinKey, landscapeKey, portraitKey]
        let fullNormal = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: allThree,
            activeWorkspaceDisplayKeys: allThree,
            requestedPermanent: true,
            isSandwiched: false
        )
        try custodyExpectEqual(fullNormal, .apply(usePermanentOption: true, downgradedReason: nil))

        let fullSessionRequested = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: allThree,
            activeWorkspaceDisplayKeys: allThree,
            requestedPermanent: false,
            isSandwiched: false
        )
        try custodyExpectEqual(fullSessionRequested, .apply(usePermanentOption: false, downgradedReason: nil))

        let twoSandwiched: Set<String> = [builtinKey, portraitKey]
        let downgraded = DisplayConvergenceEvaluator.evaluateLocalOriginProjectionGuard(
            projectedDisplayKeys: twoSandwiched,
            activeWorkspaceDisplayKeys: twoSandwiched,
            requestedPermanent: true,
            isSandwiched: true
        )
        try custodyExpectEqual(
            downgraded,
            .apply(usePermanentOption: false, downgradedReason: "cross_host_sandwich")
        )
    }

    test("P0-3a: 实机三屏写反冷启动场景检测原点偏差并触发主动投影") {
        // WindowServer currently reversed: [Landscape(-4000, 0), Portrait(-1440, -613), Builtin(0, 0)]
        let builtin = makeGuardSystemDisplay(
            id: 1, uuid: builtinKey, name: "MacBook", isBuiltin: true, isMain: true,
            bounds: CGRect(x: 0, y: 0, width: 1512, height: 982),
            rotationDegrees: 0, refreshRateHz: 120, widthMm: 302.0, heightMm: 196.0,
            vendorId: 0x0610, modelId: 0xA04E
        )
        let landscapeReversed = makeGuardSystemDisplay(
            id: 2, uuid: landscapeKey, name: "RedMi Landscape", isBuiltin: false, isMain: false,
            bounds: CGRect(x: -4000, y: 0, width: 2560, height: 1440),
            rotationDegrees: 0, refreshRateHz: 144, widthMm: 599.2, heightMm: 337.0,
            serialNumber: 2
        )
        let portraitReversed = makeGuardSystemDisplay(
            id: 3, uuid: portraitKey, name: "RedMi Portrait", isBuiltin: false, isMain: false,
            bounds: CGRect(x: -1440, y: -613, width: 1440, height: 2560),
            rotationDegrees: 270, refreshRateHz: 144, widthMm: 336.0, heightMm: 597.0,
            serialNumber: 3
        )
        let reversedDisplays = [builtin, landscapeReversed, portraitReversed]
        let canonical = makeThreeScreenCanonical()
        let topo = makeMergedLandscapeTopo(landscapeOnMac: true)
        let localTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos",
            activeDisplayCount: reversedDisplays.count,
            displays: reversedDisplays.map(makeGuardPeerDescriptor)
        )

        let decision = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: reversedDisplays,
            offHostDisplayIds: [],
            localTopology: localTopo,
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: nil,
            physicalTopology: topo
        )
        try custodyExpectEqual(
            decision,
            .project(isSandwiched: false, hasRotationOrModeDrift: false, hasOriginDrift: true),
            "三屏顺序写反必须触发主动接管投影"
        )

        // Compute exact projected aligned bounds and verify already-converged returns .skipAlreadyConverged (zero OS writes)
        let alignedLayout = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 0,
            rememberedOriginRecords: canonical,
            physicalTopology: topo
        )
        let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: alignedLayout,
            hostId: macId,
            localDisplaySizes: [
                builtinKey: CGSize(width: 1512, height: 982),
                landscapeKey: CGSize(width: 2560, height: 1440),
                portraitKey: CGSize(width: 1440, height: 2560),
            ],
            primaryDisplayKey: builtinKey
        )
        let byKey = Dictionary(uniqueKeysWithValues: projected.map { ($0.displayKey, $0) })
        let landscapeAligned = makeGuardSystemDisplay(
            id: 2, uuid: landscapeKey, name: "RedMi Landscape", isBuiltin: false, isMain: false,
            bounds: CGRect(x: byKey[landscapeKey]!.osX, y: byKey[landscapeKey]!.osY, width: 2560, height: 1440),
            rotationDegrees: 0, refreshRateHz: 144, widthMm: 599.2, heightMm: 337.0,
            serialNumber: 2
        )
        let portraitAligned = makeGuardSystemDisplay(
            id: 3, uuid: portraitKey, name: "RedMi Portrait", isBuiltin: false, isMain: false,
            bounds: CGRect(x: byKey[portraitKey]!.osX, y: byKey[portraitKey]!.osY, width: 1440, height: 2560),
            rotationDegrees: 270, refreshRateHz: 144, widthMm: 336.0, heightMm: 597.0,
            serialNumber: 3
        )
        let alignedDisplays = [builtin, landscapeAligned, portraitAligned]
        let alignedLocalTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos",
            activeDisplayCount: alignedDisplays.count,
            displays: alignedDisplays.map(makeGuardPeerDescriptor)
        )
        let converged = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: alignedDisplays,
            offHostDisplayIds: [],
            localTopology: alignedLocalTopo,
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: alignedLayout,
            physicalTopology: topo
        )
        try custodyExpectEqual(converged, .skipAlreadyConverged, "坐标、旋转与模式全部对齐时必须零 OS 写入")
    }

    test("P0-3b: 冷启动空权威记录、单屏旋转/Hz 偏差、忙态延后、跨机夹心与子集延后全覆盖") {
        let builtin = makeGuardSystemDisplay(
            id: 1, uuid: builtinKey, name: "MacBook", isBuiltin: true, isMain: true,
            bounds: CGRect(x: 0, y: 0, width: 1512, height: 982),
            rotationDegrees: 0, refreshRateHz: 120, widthMm: 302.0, heightMm: 196.0,
            vendorId: 0x0610, modelId: 0xA04E
        )
        let singleExtDrifted = makeGuardSystemDisplay(
            id: 2, uuid: landscapeKey, name: "RedMi Landscape", isBuiltin: false, isMain: true,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440),
            rotationDegrees: 0, refreshRateHz: 60, widthMm: 599.2, heightMm: 337.0,
            serialNumber: 2
        )
        let singleTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos",
            activeDisplayCount: 1,
            displays: [makeGuardPeerDescriptor(from: singleExtDrifted)]
        )
        let canonical = makeThreeScreenCanonical()

        // 1) Empty canonicalOrigins (fresh install) -> .skipNoCanonicalRecords
        let freshInstall = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: [singleExtDrifted],
            offHostDisplayIds: [],
            localTopology: singleTopo,
            peerTopology: nil,
            canonicalOrigins: [:],
            currentLayout: nil,
            physicalTopology: nil
        )
        try custodyExpectEqual(freshInstall, .skipNoCanonicalRecords)

        // 2) Only peer canonical records (no localHostId# entry) -> .skipNoCanonicalRecords
        let peerOnlyCanonical: [String: PeerRememberedOrigin] = [
            "\(winId)#\(winLandscapeKey)": PeerRememberedOrigin(xMm: 0, yMm: 0, updatedAtMs: 1000, widthMm: 597, heightMm: 336),
        ]
        let peerOnlyDecision = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: [singleExtDrifted],
            offHostDisplayIds: [],
            localTopology: singleTopo,
            peerTopology: nil,
            canonicalOrigins: peerOnlyCanonical,
            currentLayout: nil,
            physicalTopology: nil
        )
        try custodyExpectEqual(peerOnlyDecision, .skipNoCanonicalRecords)

        // 3) Single external display with 144Hz -> 60Hz drift -> hasRotationOrModeDrift == true, hasOriginDrift == false
        let hzDrift = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: [singleExtDrifted],
            offHostDisplayIds: [],
            localTopology: singleTopo,
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: nil,
            physicalTopology: nil
        )
        try custodyExpectEqual(
            hzDrift,
            .project(isSandwiched: false, hasRotationOrModeDrift: true, hasOriginDrift: false)
        )

        // 3b) Single external display with rotation drift (270° -> 0°)
        let portraitRotDrifted = makeGuardSystemDisplay(
            id: 3, uuid: portraitKey, name: "RedMi Portrait", isBuiltin: false, isMain: true,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440),
            rotationDegrees: 0, refreshRateHz: 144, widthMm: 597.0, heightMm: 336.0,
            serialNumber: 3
        )
        let rotDrift = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: [portraitRotDrifted],
            offHostDisplayIds: [],
            localTopology: PeerHostTopology(
                hostId: macId, hostName: "Mac", os: "macos",
                activeDisplayCount: 1,
                displays: [makeGuardPeerDescriptor(from: portraitRotDrifted)]
            ),
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: nil,
            physicalTopology: nil
        )
        try custodyExpectEqual(
            rotDrift,
            .project(isSandwiched: false, hasRotationOrModeDrift: true, hasOriginDrift: false)
        )

        // 4) Busy states defer cleanly
        try custodyExpectEqual(
            DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
                localHostId: macId,
                allActiveWorkspaceDisplays: [singleExtDrifted],
                offHostDisplayIds: [],
                localTopology: singleTopo,
                peerTopology: nil,
                canonicalOrigins: canonical,
                currentLayout: nil,
                physicalTopology: nil,
                isCalibrationActive: true
            ),
            .deferWhileBusy(reason: "calibration")
        )
        try custodyExpectEqual(
            DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
                localHostId: macId,
                allActiveWorkspaceDisplays: [singleExtDrifted],
                offHostDisplayIds: [],
                localTopology: singleTopo,
                peerTopology: nil,
                canonicalOrigins: canonical,
                currentLayout: nil,
                physicalTopology: nil,
                isWakeFrozen: true
            ),
            .deferWhileBusy(reason: "wake_freeze")
        )
        try custodyExpectEqual(
            DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
                localHostId: macId,
                allActiveWorkspaceDisplays: [singleExtDrifted],
                offHostDisplayIds: [],
                localTopology: singleTopo,
                peerTopology: nil,
                canonicalOrigins: canonical,
                currentLayout: nil,
                physicalTopology: nil,
                isHandoffInProgress: true
            ),
            .deferWhileBusy(reason: "handoff")
        )

        // 5) Cross-host sandwich with origin drift (middle landscape truly disconnected from macOS, on peer)
        let portraitDriftedPos = makeGuardSystemDisplay(
            id: 3, uuid: portraitKey, name: "RedMi Portrait", isBuiltin: false, isMain: false,
            bounds: CGRect(x: 1512, y: -613, width: 1440, height: 2560),
            rotationDegrees: 270, refreshRateHz: 144, widthMm: 336.0, heightMm: 597.0,
            serialNumber: 3
        )
        let sandwichDisplays = [builtin, portraitDriftedPos]
        let sandwichTopo = makeMergedLandscapeTopo(landscapeOnMac: false)
        let sandwichLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: portraitKey, name: "Portrait", rotationDegrees: 270, widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560, xMm: 266.1, yMm: 0.0),
                UnifiedDisplayPlacement(hostId: winId, hostOs: "windows", hostName: "PC", displayKey: winLandscapeKey, name: "Landscape", isPrimary: true, rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440, xMm: 603.2, yMm: 130.0),
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: builtinKey, name: "MacBook", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 302.0, heightMm: 196.0, logicalW: 1512, logicalH: 982, xMm: 1202.4, yMm: 401.0),
            ],
            physicalTopology: sandwichTopo
        )
        let sandwichDecision = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: sandwichDisplays,
            offHostDisplayIds: [],
            localTopology: PeerHostTopology(
                hostId: macId, hostName: "Mac", os: "macos",
                activeDisplayCount: sandwichDisplays.count,
                displays: sandwichDisplays.map(makeGuardPeerDescriptor)
            ),
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: sandwichLayout,
            physicalTopology: sandwichTopo
        )
        try custodyExpectEqual(
            sandwichDecision,
            .project(isSandwiched: true, hasRotationOrModeDrift: false, hasOriginDrift: true),
            "跨机夹心且坐标偏差必须返回 isSandwiched == true"
        )

        // 6) Partial subset (landscape id=2 still physically online in WindowServer but marked off-host) -> .deferPartialSubset
        let partialSubsetDecision = DisplayConvergenceEvaluator.shouldScheduleColdStartCustodyProjection(
            localHostId: macId,
            allActiveWorkspaceDisplays: [builtin, singleExtDrifted, portraitDriftedPos],
            offHostDisplayIds: [2],
            localTopology: PeerHostTopology(
                hostId: macId, hostName: "Mac", os: "macos",
                activeDisplayCount: 2,
                displays: [makeGuardPeerDescriptor(from: builtin), makeGuardPeerDescriptor(from: portraitDriftedPos)]
            ),
            peerTopology: nil,
            canonicalOrigins: canonical,
            currentLayout: sandwichLayout,
            physicalTopology: sandwichTopo
        )
        try custodyExpectEqual(
            partialSubsetDecision,
            .deferPartialSubset(missingPhysicalKeys: [landscapeKey]),
            "存在仍物理在线的异机屏时冷启动绝不能提前写子集"
        )
    }

    print("LayoutCustodyGuardTests summary: \(passed) passed, \(failed) failed")
    if failed > 0 {
        fputs("❌ LayoutCustodyGuardTests 单元测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
}
