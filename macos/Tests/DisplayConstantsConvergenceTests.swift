import CoreGraphics
import Foundation

private struct ConvergenceTestError: Error, CustomStringConvertible {
    let description: String
}

private func convExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw ConvergenceTestError(description: message)
    }
}

private func convExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ConvergenceTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func convExpectClose(
    _ actual: Double,
    _ expected: Double,
    tolerance: Double = 0.05,
    _ message: String = ""
) throws {
    if abs(actual - expected) > tolerance {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw ConvergenceTestError(
            description: "\(prefix)expected \(expected) ± \(tolerance), got \(actual)"
        )
    }
}

private func makeConvDisplay(
    key: String,
    name: String,
    pnpId: String = "XMI27B3",
    serial: UInt32 = 0,
    boundsX: Double,
    boundsY: Double,
    boundsW: Double,
    boundsH: Double,
    rotation: Int = 0,
    widthMm: Double,
    heightMm: Double,
    isActive: Bool = true,
    isBuiltin: Bool = false,
    isPrimary: Bool = false,
    smartMonitorId: String? = nil
) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: key,
        name: name,
        pnpId: pnpId,
        serialNumber: serial,
        boundsX: boundsX,
        boundsY: boundsY,
        boundsW: boundsW,
        boundsH: boundsH,
        pixelWidth: Int(boundsW * 2),
        pixelHeight: Int(boundsH * 2),
        scaleFactor: 2.0,
        rotationDegrees: rotation,
        orientedWidthMm: widthMm,
        orientedHeightMm: heightMm,
        isActive: isActive,
        isBuiltin: isBuiltin,
        isPrimary: isPrimary,
        isSmartMonitor: smartMonitorId != nil,
        supportsDdcInput: false,
        anchoredVcp60: 0,
        smartMonitorId: smartMonitorId
    )
}

func runDisplayConstantsConvergenceTests() {
    print("Display Constants vs. Variables Convergence (Modules A, B, D):")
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

    // 1. 3-Screen Full Permutation Zero-Drift Test (14 consecutive arbitrary switches + transient wrong rotation + cross-OS EDID diff)
    test("1. 三屏全排列零漂移（14 次连续任意切源 + Win 瞬态错误旋转 + 跨 OS EDID 尺寸差）") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-conv-perm-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let macId = "mac-host"
        let winId = "win-host"

        // Physical desk layout:
        // [Left: RedMi Portrait 336x597mm (-293.0, 0.0)]
        // [Mid:  RedMi Landscape Mac=599.3x337mm / Win=597x336mm (Mac: 43.0, 130.0)]
        // [Right: MacBook Builtin 302x196mm (642.3, 401.0)]
        func makeTopo(portraitOnMac: Bool, landscapeOnMac: Bool, rev: UInt64) -> PhysicalTopologyConfig {
            PhysicalTopologyConfig(
                revision: rev,
                updatedAtMs: Int64(1000 + rev),
                originHostId: macId,
                mergedGroups: [
                    PhysicalMergedGroup(
                        groupId: "grp-portrait",
                        endpointKeys: ["\(macId)|mac-portrait", "\(winId)|win-portrait"],
                        activePortId: portraitOnMac ? "p-port-mac" : "p-port-win",
                        ports: [
                            PhysicalPortEntry(portId: "p-port-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-portrait", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-port-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-portrait", confirmed: true, detected: true),
                        ]
                    ),
                    PhysicalMergedGroup(
                        groupId: "grp-landscape",
                        endpointKeys: ["\(macId)|mac-landscape", "\(winId)|win-landscape"],
                        activePortId: landscapeOnMac ? "p-land-mac" : "p-land-win",
                        ports: [
                            PhysicalPortEntry(portId: "p-land-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-landscape", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-land-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-landscape", confirmed: true, detected: true),
                        ]
                    ),
                ]
            )
        }

        let store = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace.json"))
        // Seed initial authoritative calibration (All-Mac + Windows known canonical sizes/rotations)
        store.saveRememberedDisplayOrigins([
            "\(macId)#mac-portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 1000, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270),
            "\(winId)#win-portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 1000, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 90),
            "\(macId)#mac-landscape": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 1000, widthMm: 599.3, heightMm: 337.0, rotationDegrees: 0),
            "\(winId)#win-landscape": PeerRememberedOrigin(xMm: 44.1, yMm: 130.5, updatedAtMs: 1000, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
            "\(macId)#mac-builtin": PeerRememberedOrigin(xMm: 642.3, yMm: 401.0, updatedAtMs: 1000, widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0),
        ])

        let initialAllMac = UnifiedWorkspaceLayout(
            updatedAtMs: 1000,
            updatedByHostId: macId,
            applyToSystem: true,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-portrait",
                    pnpId: "XMI27B3", serialNumber: 1, name: "RedMi Portrait",
                    isBuiltin: false, isPrimary: false, rotationDegrees: 270,
                    widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560,
                    xMm: -293.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-landscape",
                    pnpId: "XMI27B3", serialNumber: 2, name: "RedMi Landscape",
                    isBuiltin: false, isPrimary: false, rotationDegrees: 0,
                    widthMm: 599.3, heightMm: 337.0, logicalW: 2560, logicalH: 1440,
                    xMm: 43.0, yMm: 130.0
                ),
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin",
                    pnpId: "APPA04E", serialNumber: 3, name: "MacBook",
                    isBuiltin: true, isPrimary: true, rotationDegrees: 0,
                    widthMm: 302.0, heightMm: 196.0, logicalW: 1512, logicalH: 982,
                    xMm: 642.3, yMm: 401.0
                ),
            ],
            physicalTopology: makeTopo(portraitOnMac: true, landscapeOnMac: true, rev: 1)
        )
        store.saveAuthoritativeUserLayout(initialAllMac, canonicalStampMs: 1000)

        let baselineOrigins = store.rememberedDisplayOrigins
        try convExpectEqual(baselineOrigins.count, 5, "所有 5 个端点的权威常量必须完整保留")
        try convExpectEqual(baselineOrigins["\(winId)#win-portrait"]?.rotationDegrees, 270, "Strict Display Custody: 同组兄弟强制同步共享物理旋转角 270°")
        try convExpectEqual(baselineOrigins["\(macId)#mac-portrait"]?.rotationDegrees, 270)
        try convExpectClose(baselineOrigins["\(winId)#win-landscape"]?.xMm ?? 0, 44.1, tolerance: 0.1)

        struct SwitchStep {
            let label: String
            let portraitOnMac: Bool
            let landscapeOnMac: Bool
            let winPortraitTransientWrongRot: Bool
        }

        let steps: [SwitchStep] = [
            SwitchStep(label: "1: All-Mac", portraitOnMac: true, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "2: Landscape->Win", portraitOnMac: true, landscapeOnMac: false, winPortraitTransientWrongRot: false),
            SwitchStep(label: "3: Portrait->Win (Both Win)", portraitOnMac: false, landscapeOnMac: false, winPortraitTransientWrongRot: false),
            SwitchStep(label: "4: Both->Mac", portraitOnMac: true, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "5: Portrait->Win only", portraitOnMac: false, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "6: Landscape->Win + Portrait->Mac", portraitOnMac: true, landscapeOnMac: false, winPortraitTransientWrongRot: false),
            SwitchStep(label: "7: All-Mac", portraitOnMac: true, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "8: Both->Win w/ transient wrong Win portrait 0°", portraitOnMac: false, landscapeOnMac: false, winPortraitTransientWrongRot: true),
            SwitchStep(label: "9: Both->Win settled 90°", portraitOnMac: false, landscapeOnMac: false, winPortraitTransientWrongRot: false),
            SwitchStep(label: "10: Portrait->Mac (sandwiched)", portraitOnMac: true, landscapeOnMac: false, winPortraitTransientWrongRot: false),
            SwitchStep(label: "11: All-Mac", portraitOnMac: true, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "12: Portrait->Win transient 0° while Landscape on Mac", portraitOnMac: false, landscapeOnMac: true, winPortraitTransientWrongRot: true),
            SwitchStep(label: "13: Portrait->Win settled 90°", portraitOnMac: false, landscapeOnMac: true, winPortraitTransientWrongRot: false),
            SwitchStep(label: "14: Final All-Mac", portraitOnMac: true, landscapeOnMac: true, winPortraitTransientWrongRot: false),
        ]

        var projectedHistoryByCombo: [String: [ProjectedOsDisplayOrigin]] = [:]
        var currentLayout: UnifiedWorkspaceLayout? = initialAllMac

        for (idx, step) in steps.enumerated() {
            let topo = makeTopo(portraitOnMac: step.portraitOnMac, landscapeOnMac: step.landscapeOnMac, rev: UInt64(idx + 2))

            // Simulate messy OS-inferred bounds on Mac & Win during switch
            var macDescs: [PeerDisplayDescriptor] = [
                makeConvDisplay(
                    key: "mac-builtin", name: "MacBook", pnpId: "APPA04E", serial: 3,
                    boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982,
                    rotation: 0, widthMm: 302.0, heightMm: 196.0,
                    isActive: true, isBuiltin: true, isPrimary: true
                ),
            ]
            if step.landscapeOnMac {
                macDescs.append(makeConvDisplay(
                    key: "mac-landscape", name: "RedMi Landscape", pnpId: "XMI27B3", serial: 2,
                    boundsX: -2560, boundsY: -100, boundsW: 2560, boundsH: 1440,
                    rotation: 0, widthMm: 599.3, heightMm: 337.0, isActive: true
                ))
            }
            if step.portraitOnMac {
                macDescs.append(makeConvDisplay(
                    key: "mac-portrait", name: "RedMi Portrait", pnpId: "XMI27B3", serial: 1,
                    boundsX: step.landscapeOnMac ? -4000 : -1440, boundsY: -500, boundsW: 1440, boundsH: 2560,
                    rotation: 270, widthMm: 336.0, heightMm: 597.0, isActive: true
                ))
            }

            var winDescs: [PeerDisplayDescriptor] = []
            if !step.landscapeOnMac {
                winDescs.append(makeConvDisplay(
                    key: "win-landscape", name: "RedMi Landscape", pnpId: "XMI27B3", serial: 2,
                    boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
                    rotation: 0, widthMm: 597.0, heightMm: 336.0,
                    isActive: true, isPrimary: true
                ))
            }
            if !step.portraitOnMac {
                let wrongRot = step.winPortraitTransientWrongRot
                winDescs.append(makeConvDisplay(
                    key: "win-portrait", name: "RedMi Portrait", pnpId: "XMI27B3", serial: 1,
                    boundsX: wrongRot ? -2560 : -1440, boundsY: 0,
                    boundsW: wrongRot ? 2560 : 1440, boundsH: wrongRot ? 1440 : 2560,
                    rotation: wrongRot ? 0 : 90,
                    widthMm: wrongRot ? 597.0 : 336.0,
                    heightMm: wrongRot ? 336.0 : 597.0,
                    isActive: true, isPrimary: step.landscapeOnMac
                ))
            }

            let macHostTopo = PeerHostTopology(
                hostId: macId, hostName: "Mac", os: "macos",
                activeDisplayCount: macDescs.count, displays: macDescs
            )
            let winHostTopo = PeerHostTopology(
                hostId: winId, hostName: "PC", os: "windows",
                activeDisplayCount: winDescs.count, displays: winDescs
            )

            let reconciled = PeerLayoutEngine.reconcileUnifiedLayout(
                existingLayout: currentLayout,
                localTopology: macHostTopo,
                peerTopology: winHostTopo,
                updatedByHostId: macId,
                updatedAtMs: 1000,
                rememberedOriginRecords: store.rememberedDisplayOrigins,
                physicalTopology: topo
            )
            store.saveRuntimeProjectedLayout(reconciled)
            currentLayout = reconciled

            // Verify ZERO drift on canonical constants across ALL 5 endpoints!
            try convExpectEqual(
                store.rememberedDisplayOrigins,
                baselineOrigins,
                "Step \(step.label): 运行时切源绝不得修改任何权威常量"
            )

            // Verify ZERO kick-fly: every active display remains anchored at its exact canonical slot!
            // On transient orientation-mismatch frames (winPortraitTransientWrongRot), Loop 3 stateless center-alignment
            // around ownRem produces (-423.5, 130.5) and snaps back to exact (-293.0, 0.0) on settled 90°.
            for disp in reconciled.displays {
                let expected = baselineOrigins[disp.id]!
                if step.winPortraitTransientWrongRot && disp.id == "\(winId)#win-portrait" {
                    let expectedX = PeerLayoutEngine.round1(expected.xMm + ((expected.widthMm ?? 0) - disp.widthMm) * 0.5)
                    let expectedY = PeerLayoutEngine.round1(expected.yMm + ((expected.heightMm ?? 0) - disp.heightMm) * 0.5)
                    try convExpectClose(disp.xMm, expectedX, tolerance: 0.01, "Step \(step.label): 瞬态 0° 必须无状态居中对齐 ownRem X")
                    try convExpectClose(disp.yMm, expectedY, tolerance: 0.01, "Step \(step.label): 瞬态 0° 必须无状态居中对齐 ownRem Y")
                } else {
                    try convExpectClose(disp.xMm, expected.xMm, tolerance: 0.01, "Step \(step.label): \(disp.id) xMm 不得漂移或被踢飞")
                    try convExpectClose(disp.yMm, expected.yMm, tolerance: 0.01, "Step \(step.label): \(disp.id) yMm 不得漂移或被踢飞")
                }
            }

            // Verify deterministic Mac OS projection for every repeated host combination
            var localSizes: [String: CGSize] = [:]
            for d in macDescs {
                localSizes[d.displayKey] = CGSize(width: d.boundsW, height: d.boundsH)
            }
            let projected = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
                layout: reconciled,
                hostId: macId,
                localDisplaySizes: localSizes,
                primaryDisplayKey: "mac-builtin"
            )
            let comboKey = macDescs.map(\.displayKey).sorted().joined(separator: "+")
            if let prevProjected = projectedHistoryByCombo[comboKey] {
                try convExpectEqual(projected, prevProjected, "Step \(step.label): 相同组合 \(comboKey) 必须投影出 100% 相同的 OS 坐标")
            } else {
                projectedHistoryByCombo[comboKey] = projected
            }
        }
    }

    // 2. Structural Write Gate & Cross-Host Sandwich Protection Tests
    test("2a. 结构性写门控：6s 抑制过期后发生增删屏仍 100% 阻断常量写入，仅稳态放行") {
        var gate = DisplayWriteGateState()

        let d0 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-landscape", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-landscape": 0, "mac-portrait": 270],
            isSuppressed: false
        )
        try convExpectEqual(d0, .initialBaseline)

        // Monitor switched away via physical OSD button (isSuppressed == false, > 6s expired!)
        let d1 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 270],
            isSuppressed: false
        )
        try convExpectEqual(d1, .activeSetChanged(added: [], removed: ["mac-landscape"]))

        // Suppressed window with unchanged active set -> blocked
        let d2 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 270],
            isSuppressed: true
        )
        try convExpectEqual(d2, .suppressedWindow)

        // Stationary OS edit (active set unchanged, not suppressed) -> allowed
        let d3 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 270],
            isSuppressed: false
        )
        try convExpectEqual(d3, .allowStationaryOsEdit(rotationChangedKeys: []))

        // Stationary rotation edit (270° -> 0°) -> allowed & reports rotationChangedKeys
        let d4 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 0],
            isSuppressed: false
        )
        try convExpectEqual(d4, .allowStationaryOsEdit(rotationChangedKeys: ["mac-portrait"]))

        // Returning display after suppression expired -> activeSetChanged blocks constant write
        let d5 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-landscape", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-landscape": 0, "mac-portrait": 0],
            isSuppressed: false
        )
        try convExpectEqual(d5, .activeSetChanged(added: ["mac-landscape"], removed: []))
    }

    test("2b. 稳态 OS 设置拖动（无夹心）更新权威坐标并中心对齐非活跃合组兄弟，且支持旋转更新") {
        let macId = "mac-stat"
        let winId = "win-stat"
        let topo = PhysicalTopologyConfig(
            revision: 3,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-land",
                    endpointKeys: ["\(macId)|mac-land", "\(winId)|win-land"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-land", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-land", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let canonical: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-builtin": PeerRememberedOrigin(xMm: 600.0, yMm: 200.0, updatedAtMs: 100, widthMm: 300.0, heightMm: 200.0, rotationDegrees: 0),
            "\(macId)#mac-land": PeerRememberedOrigin(xMm: 0.0, yMm: 100.0, updatedAtMs: 100, widthMm: 600.0, heightMm: 340.0, rotationDegrees: 0),
            "\(winId)#win-land": PeerRememberedOrigin(xMm: 1.5, yMm: 102.0, updatedAtMs: 100, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
        ]

        // User drags mac-land vertically by +50mm in macOS Display Settings (boundsY shifts from -70 to +145)
        // MacBook: bounds=(0,0,1500,1000) -> 300x200mm (0.2mm/pt)
        // mac-land: bounds=(-2500, -100, 2500, 1400) -> 600x340mm
        // Let's align their centers cleanly: at boundsY = -200, mid of overlap maps cleanly; compute exact shift.
        let beforeTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                makeConvDisplay(key: "mac-builtin", name: "MacBook", pnpId: "APPA04E", serial: 1, boundsX: 0, boundsY: 0, boundsW: 1500, boundsH: 1000, rotation: 0, widthMm: 300.0, heightMm: 200.0, isBuiltin: true, isPrimary: true),
                makeConvDisplay(key: "mac-land", name: "Land", pnpId: "XMI", serial: 2, boundsX: -2500, boundsY: -100, boundsW: 2500, boundsH: 1400, rotation: 0, widthMm: 600.0, heightMm: 340.0),
            ]
        )
        let beforeRes = DisplayConvergenceEvaluator.applyStationaryOsChange(
            existingLayout: nil,
            localTopology: beforeTopo,
            peerTopology: nil,
            canonicalOrigins: canonical,
            physicalTopology: topo,
            updatedAtMs: 200
        )
        try convExpectEqual(beforeRes.sandwichAxes, .none)
        let yBefore = beforeRes.updatedCanonicalOrigins["\(macId)#mac-land"]!.yMm

        // Now user rotates mac-land from 0° -> 90° (340x600mm) in macOS Display Settings
        let rotatedTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                makeConvDisplay(key: "mac-builtin", name: "MacBook", pnpId: "APPA04E", serial: 1, boundsX: 0, boundsY: 0, boundsW: 1500, boundsH: 1000, rotation: 0, widthMm: 300.0, heightMm: 200.0, isBuiltin: true, isPrimary: true),
                makeConvDisplay(key: "mac-land", name: "Land", pnpId: "XMI", serial: 2, boundsX: -1400, boundsY: -500, boundsW: 1400, boundsH: 2500, rotation: 90, widthMm: 340.0, heightMm: 600.0),
            ]
        )
        let rotRes = DisplayConvergenceEvaluator.applyStationaryOsChange(
            existingLayout: beforeRes.layout,
            localTopology: rotatedTopo,
            peerTopology: nil,
            canonicalOrigins: beforeRes.updatedCanonicalOrigins,
            physicalTopology: topo,
            updatedAtMs: 300
        )
        let updatedMacLand = rotRes.updatedCanonicalOrigins["\(macId)#mac-land"]!
        try convExpectEqual(updatedMacLand.rotationDegrees, 90, "旋转更新必须写入权威 rotationDegrees")
        try convExpectClose(updatedMacLand.widthMm ?? 0, 340.0)
        try convExpectClose(updatedMacLand.heightMm ?? 0, 600.0)
        try convExpect(yBefore.isFinite)

        // Inactive sibling win#win-land MUST NOT be erased and MUST force-sync rotation 90° & transpose physical size 597x336 -> 336x597!
        let syncedWinLand = rotRes.updatedCanonicalOrigins["\(winId)#win-land"]
        try convExpect(syncedWinLand != nil, "非活跃同组兄弟绝不可被抹除")
        try convExpectEqual(syncedWinLand?.widthMm, 336.0)
        try convExpectEqual(syncedWinLand?.heightMm, 597.0)
        try convExpectEqual(syncedWinLand?.rotationDegrees, 90)
        try convExpectEqual(syncedWinLand?.updatedAtMs, 300)
    }

    test("2c. 跨机夹心保护（Horizontal & Vertical）：冻结被夹心轴权威坐标，仅应用非夹心轴 ΔY=+40mm") {
        let macId = "mac-sand"
        let winId = "win-sand"
        let topo = PhysicalTopologyConfig(
            revision: 4,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-portrait",
                    endpointKeys: ["\(macId)|mac-portrait", "\(winId)|win-portrait"],
                    activePortId: "p-port-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-port-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-portrait", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-port-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-portrait", confirmed: true, detected: true),
                    ]
                ),
                PhysicalMergedGroup(
                    groupId: "grp-landscape",
                    endpointKeys: ["\(macId)|mac-landscape", "\(winId)|win-landscape"],
                    activePortId: "p-land-win",
                    ports: [
                        PhysicalPortEntry(portId: "p-land-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-landscape", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-land-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-landscape", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        // [Portrait(-293, 0, 336x597)] - [Landscape(43, 130, 599x337, on Win)] - [MacBook(642, 401, 302x196)]
        let canonical: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 500, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270),
            "\(winId)#win-portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 500, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 90),
            "\(macId)#mac-landscape": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 500, widthMm: 599.0, heightMm: 337.0, rotationDegrees: 0),
            "\(winId)#win-landscape": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 500, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
            "\(macId)#mac-builtin": PeerRememberedOrigin(xMm: 642.0, yMm: 401.0, updatedAtMs: 500, widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0),
        ]

        let currentLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 500,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-portrait",
                    pnpId: "XMI", serialNumber: 1, name: "Portrait", isBuiltin: false, isPrimary: false,
                    rotationDegrees: 270, widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560,
                    xMm: -293.0, yMm: 0.0
                ),
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-builtin",
                    pnpId: "APP", serialNumber: 3, name: "MacBook", isBuiltin: true, isPrimary: true,
                    rotationDegrees: 0, widthMm: 302.0, heightMm: 196.0, logicalW: 1512, logicalH: 982,
                    xMm: 642.0, yMm: 401.0
                ),
                UnifiedDisplayPlacement(
                    hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-landscape",
                    pnpId: "XMI", serialNumber: 2, name: "Landscape", isBuiltin: false, isPrimary: true,
                    rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 43.0, yMm: 130.0
                ),
            ],
            physicalTopology: topo
        )

        let detected = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: ["mac-portrait", "mac-builtin"],
            localHostId: macId,
            canonicalOrigins: canonical,
            currentLayout: currentLayout,
            physicalTopology: topo
        )
        try convExpectEqual(detected, CrossHostSandwichAxes(xSandwiched: true, ySandwiched: false))

        // Project baseline OS bounds for {mac-portrait, mac-builtin} (snapped side-by-side in macOS)
        let projectedBaseline = PeerLayoutEngine.projectHostDisplaysToOsOrigins(
            layout: currentLayout,
            hostId: macId,
            localDisplaySizes: [
                "mac-builtin": CGSize(width: 1512, height: 982),
                "mac-portrait": CGSize(width: 1440, height: 2560),
            ],
            primaryDisplayKey: "mac-builtin"
        )
        let basePortraitOs = projectedBaseline.first(where: { $0.displayKey == "mac-portrait" })!

        // Calculate exact OS Y shift corresponding to ΔY = +40mm on Portrait (heightMm=597, boundsH=2560)
        // First measure baseline converted yMm, then apply ΔY_os so rawY changes by exactly +40mm
        func makeMacSandTopo(portraitBoundsY: Double) -> PeerHostTopology {
            PeerHostTopology(
                hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
                displays: [
                    makeConvDisplay(key: "mac-builtin", name: "MacBook", pnpId: "APP", serial: 3, boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982, rotation: 0, widthMm: 302.0, heightMm: 196.0, isBuiltin: true, isPrimary: true),
                    makeConvDisplay(key: "mac-portrait", name: "Portrait", pnpId: "XMI", serial: 1, boundsX: Double(basePortraitOs.osX), boundsY: portraitBoundsY, boundsW: 1440, boundsH: 2560, rotation: 270, widthMm: 336.0, heightMm: 597.0),
                ]
            )
        }
        let winTopo = PeerHostTopology(
            hostId: winId, hostName: "PC", os: "windows", activeDisplayCount: 1,
            displays: [
                makeConvDisplay(key: "win-landscape", name: "Landscape", pnpId: "XMI", serial: 2, boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440, rotation: 0, widthMm: 597.0, heightMm: 336.0, isPrimary: true),
            ]
        )

        // Start Portrait covering MacBook's full OS Y span [0..982] so overlap midpoint stays constant across the +40mm drag
        let initialPortraitOsY = -1100.0
        let baselineEdit = DisplayConvergenceEvaluator.applyStationaryOsChange(
            existingLayout: currentLayout,
            localTopology: makeMacSandTopo(portraitBoundsY: initialPortraitOsY),
            peerTopology: winTopo,
            canonicalOrigins: canonical,
            physicalTopology: topo,
            updatedAtMs: 600
        )
        let y0 = baselineEdit.updatedCanonicalOrigins["\(macId)#mac-portrait"]!.yMm
        // Portrait is 597mm tall across 2560 logical pts -> +40mm corresponds to +40 * (2560/597) pts
        let deltaOsY = 40.0 * (2560.0 / 597.0)
        let shiftedEdit = DisplayConvergenceEvaluator.applyStationaryOsChange(
            existingLayout: currentLayout,
            localTopology: makeMacSandTopo(portraitBoundsY: initialPortraitOsY + deltaOsY),
            peerTopology: winTopo,
            canonicalOrigins: canonical,
            physicalTopology: topo,
            updatedAtMs: 700
        )

        try convExpectEqual(shiftedEdit.sandwichAxes.xSandwiched, true)
        try convExpectClose(shiftedEdit.updatedCanonicalOrigins["\(macId)#mac-portrait"]!.xMm, -293.0, tolerance: 0.01, "夹心 X 轴必须冻结为 -293.0")
        try convExpectClose(shiftedEdit.updatedCanonicalOrigins["\(macId)#mac-portrait"]!.yMm, y0 + 40.0, tolerance: 0.2, "非夹心 Y 轴必须精确应用 +40mm 位移")
        try convExpectClose(shiftedEdit.updatedCanonicalOrigins["\(macId)#mac-landscape"]!.xMm, 43.0, tolerance: 0.01, "中间异机屏 Landscape 绝不可被塌缩或覆写")
        try convExpectClose(shiftedEdit.updatedCanonicalOrigins["\(winId)#win-landscape"]!.xMm, 43.0, tolerance: 0.01)
        try convExpectClose(shiftedEdit.updatedCanonicalOrigins["\(macId)#mac-builtin"]!.xMm, 642.0, tolerance: 0.01)
        // Verify peer Landscape in layout was NOT pushed!
        let layoutWinLand = shiftedEdit.layout.displays.first(where: { $0.id == "\(winId)#win-landscape" })!
        try convExpectClose(layoutWinLand.xMm, 43.0, tolerance: 0.01, "对端权威屏绝不可被推离")
        try convExpectClose(layoutWinLand.yMm, 130.0, tolerance: 0.01)

        // Vertical sandwich check: Top Mac (0, 0, 500x300) - Mid Win (0, 300, 500x300) - Bottom Mac (0, 600, 500x300)
        let vCanonical: [String: PeerRememberedOrigin] = [
            "\(macId)#top": PeerRememberedOrigin(xMm: 0.0, yMm: 0.0, updatedAtMs: 100, widthMm: 500.0, heightMm: 300.0, rotationDegrees: 0),
            "\(winId)#mid": PeerRememberedOrigin(xMm: 0.0, yMm: 300.0, updatedAtMs: 100, widthMm: 500.0, heightMm: 300.0, rotationDegrees: 0),
            "\(macId)#bot": PeerRememberedOrigin(xMm: 0.0, yMm: 600.0, updatedAtMs: 100, widthMm: 500.0, heightMm: 300.0, rotationDegrees: 0),
        ]
        let vLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 100, updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "top", name: "Top", isPrimary: true, widthMm: 500, heightMm: 300, logicalW: 1920, logicalH: 1080, xMm: 0, yMm: 0),
                UnifiedDisplayPlacement(hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "mid", name: "Mid", widthMm: 500, heightMm: 300, logicalW: 1920, logicalH: 1080, xMm: 0, yMm: 300),
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "bot", name: "Bot", widthMm: 500, heightMm: 300, logicalW: 1920, logicalH: 1080, xMm: 0, yMm: 600),
            ]
        )
        let vDetected = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: ["top", "bot"],
            localHostId: macId,
            canonicalOrigins: vCanonical,
            currentLayout: vLayout,
            physicalTopology: nil
        )
        try convExpectEqual(vDetected, CrossHostSandwichAxes(xSandwiched: false, ySandwiched: true))
    }

    // 3. Mid-Transition Readiness Deferral Test (03:19:33 Bug)
    test("3. 终态收敛就绪门控（03:19:33 Bug）：双屏回切缺一屏时 0..1799ms 暂缓，到齐即刻放行，>=1800ms 超时兜底") {
        let macId = "mac-ready"
        let winId = "win-ready"
        let topoAllMac = PhysicalTopologyConfig(
            revision: 10,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-portrait",
                    endpointKeys: ["\(macId)|mac-portrait", "\(winId)|win-portrait"],
                    activePortId: "p-port-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-port-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-portrait", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-port-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-portrait", confirmed: true, detected: true),
                    ]
                ),
                PhysicalMergedGroup(
                    groupId: "grp-landscape",
                    endpointKeys: ["\(macId)|mac-landscape", "\(winId)|win-landscape"],
                    activePortId: "p-land-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-land-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-landscape", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-land-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-landscape", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let canonical: [String: PeerRememberedOrigin] = [
            "\(macId)#mac-portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 100, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270),
            "\(macId)#mac-landscape": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 100, widthMm: 599.3, heightMm: 337.0, rotationDegrees: 0),
            "\(winId)#win-landscape": PeerRememberedOrigin(xMm: 44.2, yMm: 130.5, updatedAtMs: 100, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
            "\(macId)#mac-builtin": PeerRememberedOrigin(xMm: 642.3, yMm: 401.0, updatedAtMs: 100, widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0),
        ]

        let partialDescs = [
            makeConvDisplay(key: "mac-builtin", name: "MacBook", pnpId: "APP", serial: 3, boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982, widthMm: 302, heightMm: 196, isBuiltin: true, isPrimary: true),
            makeConvDisplay(key: "mac-portrait", name: "Portrait", pnpId: "XMI", serial: 1, boundsX: -1440, boundsY: 0, boundsW: 1440, boundsH: 2560, rotation: 270, widthMm: 336, heightMm: 597),
        ]

        // At t=0ms and t=1799ms while landscape is still waking -> MUST defer!
        let r0 = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: macId,
            physicalTopology: topoAllMac,
            observedLocalActiveKeys: ["mac-builtin", "mac-portrait"],
            localDescriptors: partialDescs,
            canonicalOrigins: canonical,
            currentLayout: nil,
            elapsedSinceFirstMissingMs: 0
        )
        try convExpectEqual(r0, .deferPendingMissing(missingKeys: ["mac-landscape"]))

        let r1799 = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: macId,
            physicalTopology: topoAllMac,
            observedLocalActiveKeys: ["mac-builtin", "mac-portrait"],
            localDescriptors: partialDescs,
            canonicalOrigins: canonical,
            currentLayout: nil,
            elapsedSinceFirstMissingMs: 1799
        )
        try convExpectEqual(r1799, .deferPendingMissing(missingKeys: ["mac-landscape"]))

        // As soon as landscape appears -> immediately ready (not sandwiched)!
        let fullDescs = partialDescs + [
            makeConvDisplay(key: "mac-landscape", name: "Landscape", pnpId: "XMI", serial: 2, boundsX: -2560, boundsY: 0, boundsW: 2560, boundsH: 1440, widthMm: 599.3, heightMm: 337),
        ]
        let rArrived = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: macId,
            physicalTopology: topoAllMac,
            observedLocalActiveKeys: ["mac-builtin", "mac-portrait", "mac-landscape"],
            localDescriptors: fullDescs,
            canonicalOrigins: canonical,
            currentLayout: nil,
            elapsedSinceFirstMissingMs: 350
        )
        try convExpectEqual(rArrived, .readyToProject(isSandwiched: false))

        // At timeout >= 1800ms -> falls back to readyToProject!
        let rTimeout = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: macId,
            physicalTopology: topoAllMac,
            observedLocalActiveKeys: ["mac-builtin", "mac-portrait"],
            localDescriptors: partialDescs,
            canonicalOrigins: canonical,
            currentLayout: nil,
            elapsedSinceFirstMissingMs: 1800
        )
        try convExpectEqual(rTimeout, .readyToProject(isSandwiched: false))

        // When landscape actually belongs to Win (sandwiched), observed {builtin, portrait} is immediately ready with isSandwiched == true!
        var topoSandwiched = topoAllMac
        topoSandwiched.mergedGroups[1].activePortId = "p-land-win"
        let rSand = DisplayConvergenceEvaluator.evaluateOsProjectionReadiness(
            localHostId: macId,
            physicalTopology: topoSandwiched,
            observedLocalActiveKeys: ["mac-builtin", "mac-portrait"],
            localDescriptors: partialDescs,
            canonicalOrigins: canonical,
            currentLayout: nil,
            elapsedSinceFirstMissingMs: 0
        )
        try convExpectEqual(rSand, .readyToProject(isSandwiched: true))
    }

    // 4. Wire JSON Round-Trip, Backward Compatibility & Store Authoritative vs Read-Only Isolation
    test("4a. Wire JSON 往返与向后兼容：PeerRememberedOrigin.rotationDegrees 与 0x11 UnifiedWorkspaceLayout.canonicalOrigins") {
        // Normalization edge cases
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(0), 0)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(90), 90)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(180), 180)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(270), 270)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(360), 0)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(-90), 270)
        try convExpectEqual(PeerRememberedOrigin.normalizeRotationDegrees(92), 90)

        // Omitted when nil
        let withoutRot = PeerRememberedOrigin(xMm: 10.0, yMm: 20.0, updatedAtMs: 50)
        let withoutRotJson = String(data: try JSONEncoder().encode(withoutRot), encoding: .utf8) ?? ""
        try convExpect(!withoutRotJson.contains("rotationDegrees"), "rotationDegrees 为 nil 时必须省略")

        // Present with exact key "rotationDegrees"
        let withRot = PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 1234, widthMm: 336.0, heightMm: 597.0, rotationDegrees: -90)
        let withRotData = try JSONEncoder().encode(withRot)
        let withRotJson = String(data: withRotData, encoding: .utf8) ?? ""
        try convExpect(withRotJson.contains("\"rotationDegrees\":270"))
        let decodedRot = try JSONDecoder().decode(PeerRememberedOrigin.self, from: withRotData)
        try convExpectEqual(decodedRot, withRot)
        try convExpectEqual(decodedRot.rotationDegrees, 270)

        // Legacy JSON without rotationDegrees decodes to nil
        let legacyOriginJson = #"{"xMm":43.0,"yMm":130.0,"updatedAtMs":999,"widthMm":597.0,"heightMm":336.0}"#
        let decodedLegacyOrigin = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(legacyOriginJson.utf8))
        try convExpectEqual(decodedLegacyOrigin.rotationDegrees, nil)
        try convExpectClose(decodedLegacyOrigin.xMm, 43.0)

        // UnifiedWorkspaceLayout (0x11) with canonicalOrigins
        let layoutWithOrigins = UnifiedWorkspaceLayout(
            updatedAtMs: 5000,
            updatedByHostId: "mac-1",
            applyToSystem: false,
            displays: [],
            canonicalOrigins: ["mac-1#portrait": withRot]
        )
        let wireData = try JSONEncoder().encode(layoutWithOrigins)
        let wireStr = String(data: wireData, encoding: .utf8) ?? ""
        try convExpect(wireStr.contains("\"canonicalOrigins\""), "0x11 JSON 必须使用精确键名 canonicalOrigins")
        let wireDecoded = try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: wireData)
        try convExpectEqual(wireDecoded, layoutWithOrigins)
        try convExpectEqual(wireDecoded.canonicalOrigins?["mac-1#portrait"]?.rotationDegrees, 270)

        // Empty canonicalOrigins normalized to nil and omitted on encode
        let layoutEmptyOrigins = UnifiedWorkspaceLayout(
            updatedAtMs: 5001,
            updatedByHostId: "mac-1",
            displays: [],
            canonicalOrigins: [:]
        )
        try convExpectEqual(layoutEmptyOrigins.canonicalOrigins, nil)
        let emptyWireStr = String(data: try JSONEncoder().encode(layoutEmptyOrigins), encoding: .utf8) ?? ""
        try convExpect(!emptyWireStr.contains("canonicalOrigins"), "空 canonicalOrigins 编码时必须省略")

        // Legacy 0x11 JSON without canonicalOrigins decodes cleanly to nil
        let legacyLayoutJson = #"{"v":2,"updatedAtMs":100,"updatedByHostId":"win-1","applyToSystem":false,"displays":[]}"#
        let decodedLegacyLayout = try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: Data(legacyLayoutJson.utf8))
        try convExpectEqual(decodedLegacyLayout.canonicalOrigins, nil)
    }

    test("4b. DisplayWorkspaceStore 权威写 vs 运行时只读隔离、per-entry LWW 合并与兄弟补种保护") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-conv-store-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let macId = "mac-iso"
        let winId = "win-iso"
        let topo = PhysicalTopologyConfig(
            revision: 2,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-1",
                    endpointKeys: ["\(macId)|mac-p", "\(winId)|win-p"],
                    activePortId: "p-mac",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-p", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-p", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let store = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace.json"))

        // 1) Authoritative save writes active key and seeds inactive sibling
        let macDisp = UnifiedDisplayPlacement(
            hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-p",
            pnpId: "XMI", serialNumber: 1, name: "Portrait", isPrimary: true,
            rotationDegrees: 270, widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560,
            xMm: -293.0, yMm: 0.0
        )
        store.saveAuthoritativeUserLayout(
            UnifiedWorkspaceLayout(updatedAtMs: 1000, updatedByHostId: macId, displays: [macDisp], physicalTopology: topo),
            canonicalStampMs: 1000
        )
        try convExpectClose(store.rememberedDisplayOrigins["\(macId)#mac-p"]?.xMm ?? 0, -293.0)
        try convExpectEqual(store.rememberedDisplayOrigins["\(macId)#mac-p"]?.rotationDegrees, 270)
        try convExpect(store.rememberedDisplayOrigins["\(winId)#win-p"] != nil, "权威保存应为缺失兄弟补种共享槽位")

        // 2) Runtime projected save with bogus/transient coordinates MUST NOT overwrite existing canonical record!
        var corruptedTransient = macDisp
        corruptedTransient.xMm = 9999.0
        corruptedTransient.yMm = -8888.0
        corruptedTransient.widthMm = 597.0
        corruptedTransient.heightMm = 336.0
        corruptedTransient.rotationDegrees = 0
        store.saveRuntimeProjectedLayout(
            UnifiedWorkspaceLayout(updatedAtMs: 2000, updatedByHostId: macId, displays: [corruptedTransient], physicalTopology: topo)
        )
        let afterRuntime = store.rememberedDisplayOrigins["\(macId)#mac-p"]!
        try convExpectClose(afterRuntime.xMm, -293.0, tolerance: 0.001, "运行时写对已有权威常量必须 100% 只读")
        try convExpectClose(afterRuntime.yMm, 0.0, tolerance: 0.001)
        try convExpectEqual(afterRuntime.widthMm, 336.0)
        try convExpectEqual(afterRuntime.heightMm, 597.0)
        try convExpectEqual(afterRuntime.rotationDegrees, 270)
        try convExpectEqual(afterRuntime.updatedAtMs, 1000)

        // 3) Runtime projected save for brand-new sibling key (absent from store) seeds from merged-group sibling's canonical slot!
        let storeSeed = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace_seed.json"))
        storeSeed.saveRememberedDisplayOrigins([
            "\(macId)#mac-p": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 1000, widthMm: 599.3, heightMm: 337.0, rotationDegrees: 0),
        ])
        let brandNewWin = UnifiedDisplayPlacement(
            hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "win-p",
            pnpId: "XMI", serialNumber: 1, name: "Landscape", isPrimary: true,
            rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
            xMm: 9999.0, yMm: 9999.0 // raw OS-inferred junk
        )
        storeSeed.saveRuntimeProjectedLayout(
            UnifiedWorkspaceLayout(updatedAtMs: 1100, updatedByHostId: winId, displays: [brandNewWin], physicalTopology: topo)
        )
        let seededWin = storeSeed.rememberedDisplayOrigins["\(winId)#win-p"]!
        try convExpectClose(seededWin.xMm, 44.1, tolerance: 0.1, "运行时补种新键应优先中心对齐同组兄弟槽位而非采纳原始 OS 垃圾坐标")
        try convExpectClose(seededWin.yMm, 130.5, tolerance: 0.1)
        try convExpectEqual(seededWin.rotationDegrees, 0)

        // 4) Per-entry LWW mergeCanonicalOrigins: newer wins, older rejected, equal timestamp backfills optional metadata only!
        let storeLww = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace_lww.json"))
        storeLww.saveRememberedDisplayOrigins([
            "h#k1": PeerRememberedOrigin(xMm: 100.0, yMm: 200.0, updatedAtMs: 500), // missing size & rot
            "h#k2": PeerRememberedOrigin(xMm: 300.0, yMm: 400.0, updatedAtMs: 900, widthMm: 500.0, heightMm: 300.0, rotationDegrees: 0),
        ])
        storeLww.mergeCanonicalOrigins([
            // Equal timestamp: must backfill widthMm/heightMm/rotationDegrees WITHOUT changing (100, 200)!
            "h#k1": PeerRememberedOrigin(xMm: 999.0, yMm: 888.0, updatedAtMs: 500, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 90),
            // Older timestamp: must be ignored
            "h#k2": PeerRememberedOrigin(xMm: -1.0, yMm: -1.0, updatedAtMs: 400, widthMm: 100.0, heightMm: 100.0, rotationDegrees: 180),
            // Brand-new key: must be accepted
            "h#k3": PeerRememberedOrigin(xMm: -50.0, yMm: 25.0, updatedAtMs: 600, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
        ])
        let k1 = storeLww.rememberedDisplayOrigins["h#k1"]!
        try convExpectClose(k1.xMm, 100.0, tolerance: 0.001, "相等时间戳补全元数据不得篡改本机坐标")
        try convExpectClose(k1.yMm, 200.0, tolerance: 0.001)
        try convExpectEqual(k1.widthMm, 336.0)
        try convExpectEqual(k1.heightMm, 597.0)
        try convExpectEqual(k1.rotationDegrees, 90)
        let k2 = storeLww.rememberedDisplayOrigins["h#k2"]!
        try convExpectClose(k2.xMm, 300.0, tolerance: 0.001, "更旧时间戳不得覆写本机记录")
        try convExpectEqual(k2.rotationDegrees, 0)
        let k3 = storeLww.rememberedDisplayOrigins["h#k3"]!
        try convExpectClose(k3.xMm, -50.0, tolerance: 0.001)
        try convExpectEqual(k3.rotationDegrees, 0)

        // Newer timestamp wins
        storeLww.mergeCanonicalOrigins([
            "h#k2": PeerRememberedOrigin(xMm: 350.0, yMm: 450.0, updatedAtMs: 1200, widthMm: 500.0, heightMm: 300.0, rotationDegrees: 180),
        ])
        try convExpectClose(storeLww.rememberedDisplayOrigins["h#k2"]!.xMm, 350.0, tolerance: 0.001)
        try convExpectEqual(storeLww.rememberedDisplayOrigins["h#k2"]!.rotationDegrees, 180)

        // 5) Cap-32 pruning protects active keys AND merged-group siblings of active keys
        let storeCap = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace_cap.json"))
        storeCap.saveAuthoritativeUserLayout(
            UnifiedWorkspaceLayout(updatedAtMs: 1, updatedByHostId: macId, displays: [macDisp], physicalTopology: topo),
            canonicalStampMs: 1
        )
        var many: [String: PeerRememberedOrigin] = [:]
        for i in 0..<35 {
            many["old#d\(i)"] = PeerRememberedOrigin(xMm: Double(i), yMm: 0.0, updatedAtMs: Int64(5000 + i))
        }
        storeCap.mergeCanonicalOrigins(many, physicalTopology: topo)
        try convExpectEqual(storeCap.rememberedDisplayOrigins.count, DisplayWorkspaceStore.maxRememberedOriginEntries)
        try convExpect(storeCap.rememberedDisplayOrigins["\(macId)#mac-p"] != nil, "活跃键必须受保护")
        try convExpect(storeCap.rememberedDisplayOrigins["\(winId)#win-p"] != nil, "活跃键的同组兄弟必须同样受保护")
    }

    // 5. Wave 4 Audit Closure Tests (P1-3, P1-5, P2-4, P2-8)
    test("5a. P1-5: mergeCanonicalOrigins 较新时间戳缺省 rotationDegrees / widthMm / heightMm 时沿用本机已有值") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-conv-p1-5-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let store = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace.json"))
        store.saveRememberedDisplayOrigins([
            "mac#portrait": PeerRememberedOrigin(
                xMm: -293.0, yMm: 0.0, updatedAtMs: 1000,
                widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270
            ),
            "win#landscape": PeerRememberedOrigin(
                xMm: 43.0, yMm: 130.0, updatedAtMs: 1000,
                widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0
            ),
        ])

        // Incoming has strictly newer timestamp (2000 > 1000) with updated coordinates,
        // but omits rotationDegrees and size (e.g. legacy peer or partial payload) -> MUST carry over local values!
        store.mergeCanonicalOrigins([
            "mac#portrait": PeerRememberedOrigin(
                xMm: -280.0, yMm: 12.0, updatedAtMs: 2000,
                widthMm: nil, heightMm: nil, rotationDegrees: nil
            ),
            // Partial single-sided size (only widthMm without heightMm) must also carry over valid local (widthMm, heightMm)
            "win#landscape": PeerRememberedOrigin(
                xMm: 50.0, yMm: 140.0, updatedAtMs: 2000,
                widthMm: 597.0, heightMm: nil, rotationDegrees: 180
            ),
        ])

        let p = store.rememberedDisplayOrigins["mac#portrait"]!
        try convExpectClose(p.xMm, -280.0, tolerance: 0.001, "较新时间戳坐标应采纳远端")
        try convExpectClose(p.yMm, 12.0, tolerance: 0.001)
        try convExpectEqual(p.updatedAtMs, 2000)
        try convExpectEqual(p.rotationDegrees, 270, "远端未携带 rotationDegrees 时必须沿用本机已有值")
        try convExpectEqual(p.widthMm, 336.0, "远端未携带 widthMm 时必须沿用本机已有值")
        try convExpectEqual(p.heightMm, 597.0, "远端未携带 heightMm 时必须沿用本机已有值")

        let l = store.rememberedDisplayOrigins["win#landscape"]!
        try convExpectClose(l.xMm, 50.0, tolerance: 0.001)
        try convExpectEqual(l.rotationDegrees, 180, "远端携带有效 rotationDegrees 时应采用远端值")
        try convExpectEqual(l.widthMm, 597.0, "单边缺失尺寸应沿用本机完整有效尺寸")
        try convExpectEqual(l.heightMm, 336.0)
    }

    test("5b. P2-8: 负值 rotationDegrees 解码为 nil，且单条损坏条目不丢弃其余 canonicalOrigins / rememberedDisplayOrigins") {
        // Negative rotationDegrees (-1, -90, -5) must decode as nil (matching C++ -1 = unset)
        let negRotJson = #"{"xMm":43.0,"yMm":130.0,"updatedAtMs":500,"widthMm":597.0,"heightMm":336.0,"rotationDegrees":-1}"#
        let decodedNeg1 = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(negRotJson.utf8))
        try convExpectEqual(decodedNeg1.rotationDegrees, nil, "rotationDegrees=-1 必须解码为 nil 而非 0")

        let negRot90Json = #"{"xMm":43.0,"yMm":130.0,"rotationDegrees":-90}"#
        let decodedNeg90 = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(negRot90Json.utf8))
        try convExpectEqual(decodedNeg90.rotationDegrees, nil, "任意负值 rotationDegrees 必须解码为 nil")

        let posRotJson = #"{"xMm":43.0,"yMm":130.0,"rotationDegrees":450}"#
        let decodedPos = try JSONDecoder().decode(PeerRememberedOrigin.self, from: Data(posRotJson.utf8))
        try convExpectEqual(decodedPos.rotationDegrees, 90, "非负 rotationDegrees 仍按 90° 步进归一化")

        // Corrupt single entry in UnifiedWorkspaceLayout.canonicalOrigins MUST NOT drop valid sibling entries!
        let mixedLayoutJson = """
        {
            "v": 2,
            "updatedAtMs": 1000,
            "updatedByHostId": "win-1",
            "applyToSystem": false,
            "displays": [],
            "canonicalOrigins": {
                "win-1#good1": {"xMm": -293.0, "yMm": 0.0, "updatedAtMs": 1000, "widthMm": 336.0, "heightMm": 597.0, "rotationDegrees": 90},
                "win-1#corruptType": {"xMm": "not-a-number", "yMm": 0.0},
                "win-1#corruptScalar": 12345,
                "mac-1#good2": {"xMm": 640.0, "yMm": 260.0, "updatedAtMs": 1001, "widthMm": 345.0, "heightMm": 223.0, "rotationDegrees": -1}
            }
        }
        """
        let decodedLayout = try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: Data(mixedLayoutJson.utf8))
        try convExpectEqual(decodedLayout.canonicalOrigins?.count, 2, "单条损坏不得导致整张 canonicalOrigins 被丢弃")
        try convExpectEqual(decodedLayout.canonicalOrigins?["win-1#good1"]?.rotationDegrees, 90)
        try convExpectClose(decodedLayout.canonicalOrigins?["mac-1#good2"]?.xMm ?? 0, 640.0)
        try convExpectEqual(decodedLayout.canonicalOrigins?["mac-1#good2"]?.rotationDegrees, nil)

        // Corrupt single entry in PersistedDisplayWorkspace.rememberedDisplayOrigins MUST NOT drop valid entries!
        let mixedWorkspaceJson = """
        {
            "version": 1,
            "rememberedDisplayOrigins": {
                "mac#ok": {"xMm": 10.0, "yMm": 20.0, "updatedAtMs": 500, "rotationDegrees": 270},
                "mac#bad": {"yMm": 20.0},
                "win#okUnsetRot": {"xMm": 30.0, "yMm": 40.0, "updatedAtMs": 501, "rotationDegrees": -1}
            }
        }
        """
        let decodedWorkspace = try JSONDecoder().decode(PersistedDisplayWorkspace.self, from: Data(mixedWorkspaceJson.utf8))
        try convExpectEqual(decodedWorkspace.rememberedDisplayOrigins.count, 2, "PersistedDisplayWorkspace 逐键容错解码不得丢弃有效条目")
        try convExpectEqual(decodedWorkspace.rememberedDisplayOrigins["mac#ok"]?.rotationDegrees, 270)
        try convExpectEqual(decodedWorkspace.rememberedDisplayOrigins["win#okUnsetRot"]?.rotationDegrees, nil)
    }

    test("5c. P2-4: .suppressedWindow 绝不篡改 lastStableRotations 基线") {
        var gate = DisplayWriteGateState()
        let d0 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 270],
            isSuppressed: false
        )
        try convExpectEqual(d0, .initialBaseline)
        try convExpectEqual(gate.lastStableRotations["mac-portrait"], 270)

        // Suppressed window observes transient rotation 0° -> MUST keep baseline at 270°!
        let d1 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 0],
            isSuppressed: true
        )
        try convExpectEqual(d1, .suppressedWindow)
        try convExpectEqual(gate.lastStableRotations["mac-portrait"], 270, "抑制窗口内不得覆盖 lastStableRotations")

        // Once suppression ends, if rotation is still 0° vs baseline 270°, stationary check MUST detect the diff!
        let d2 = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-builtin", "mac-portrait"],
            currentRotations: ["mac-builtin": 0, "mac-portrait": 0],
            isSuppressed: false
        )
        try convExpectEqual(d2, .allowStationaryOsEdit(rotationChangedKeys: ["mac-portrait"]))
        try convExpectEqual(gate.lastStableRotations["mac-portrait"], 0)
    }

    test("5d. P1-3: 跨机夹心检测与 Windows C++ 向量 1:1 对齐（含双视角与边界拒绝）") {
        try convExpectEqual(DisplayConvergenceEvaluator.kSandwichTouchGapMm, 15.0)
        try convExpectEqual(DisplayConvergenceEvaluator.kSandwichMinBandOverlapMm, 20.0)

        let macId = "mac-vec"
        let winId = "win-vec"

        // Exact C++ test vector:
        // Portrait(-293, 0, 336x597) - Landscape(43, 130, 597x336, off-host) - MacBook(640, 260, 345x223)
        let canonical: [String: PeerRememberedOrigin] = [
            "\(macId)#portrait": PeerRememberedOrigin(xMm: -293.0, yMm: 0.0, updatedAtMs: 100, widthMm: 336.0, heightMm: 597.0, rotationDegrees: 270),
            "\(winId)#landscape": PeerRememberedOrigin(xMm: 43.0, yMm: 130.0, updatedAtMs: 100, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
            "\(macId)#macbook": PeerRememberedOrigin(xMm: 640.0, yMm: 260.0, updatedAtMs: 100, widthMm: 345.0, heightMm: 223.0, rotationDegrees: 0),
        ]
        let layout = UnifiedWorkspaceLayout(
            updatedAtMs: 100,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "portrait", name: "Portrait", rotationDegrees: 270, widthMm: 336.0, heightMm: 597.0, logicalW: 1440, logicalH: 2560, xMm: -293.0, yMm: 0.0),
                UnifiedDisplayPlacement(hostId: winId, hostOs: "windows", hostName: "PC", displayKey: "landscape", name: "Landscape", isPrimary: true, rotationDegrees: 0, widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440, xMm: 43.0, yMm: 130.0),
                UnifiedDisplayPlacement(hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "macbook", name: "MacBook", isBuiltin: true, isPrimary: true, rotationDegrees: 0, widthMm: 345.0, heightMm: 223.0, logicalW: 1512, logicalH: 982, xMm: 640.0, yMm: 260.0),
            ]
        )

        // Mac perspective: 2 local displays (Portrait, MacBook) with off-host Landscape between them
        let macPerspective = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: ["portrait", "macbook"],
            localHostId: macId,
            canonicalOrigins: canonical,
            currentLayout: layout,
            physicalTopology: nil
        )
        try convExpectEqual(macPerspective, CrossHostSandwichAxes(xSandwiched: true, ySandwiched: false))

        // Windows symmetric perspective: 1 local display (Landscape) flanked by off-host Portrait & MacBook
        let winPerspective = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: ["landscape"],
            localHostId: winId,
            canonicalOrigins: canonical,
            currentLayout: layout,
            physicalTopology: nil
        )
        try convExpectEqual(winPerspective, CrossHostSandwichAxes(xSandwiched: true, ySandwiched: false))

        // Boundary check: vertical band overlap < 20mm with MacBook must NOT trigger X-sandwich
        // Landscape Y=[130, 466]; place MacBook at Y=450 (overlap = 466 - 450 = 16mm < 20mm)
        var narrowOverlapOrigins = canonical
        narrowOverlapOrigins["\(macId)#macbook"] = PeerRememberedOrigin(xMm: 640.0, yMm: 450.0, updatedAtMs: 100, widthMm: 345.0, heightMm: 223.0, rotationDegrees: 0)
        let narrowOverlapRes = DisplayConvergenceEvaluator.detectCrossHostSandwich(
            activeLocalKeys: ["portrait", "macbook"],
            localHostId: macId,
            canonicalOrigins: narrowOverlapOrigins,
            currentLayout: layout,
            physicalTopology: nil
        )
        try convExpectEqual(narrowOverlapRes, .none, "垂直带重叠 < 20mm 不得误报 X 夹心")
    }

    test("5e. 校准期 applyToSystem == false 权威落盘：同步更新 mergedGroup 非活跃兄弟槽位并抗切源回退") {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("midisplay-conv-calib-auth-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let macId = "mac-calib"
        let winId = "win-calib"
        let topo = PhysicalTopologyConfig(
            revision: 3,
            updatedAtMs: 2000,
            originHostId: macId,
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-mid",
                    endpointKeys: ["\(macId)|mac-mid", "\(winId)|win-mid"],
                    activePortId: "p-win",
                    ports: [
                        PhysicalPortEntry(portId: "p-mac", kind: "dp", label: "DP", hostId: macId, endpointKey: "\(macId)|mac-mid", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "p-win", kind: "hdmi", label: "HDMI", hostId: winId, endpointKey: "\(winId)|win-mid", confirmed: true, detected: true),
                    ]
                ),
            ]
        )

        let store = DisplayWorkspaceStore(storageURL: tmpDir.appendingPathComponent("display_workspace.json"))
        // 初始状态：Mac 端 mac-mid 尺寸与旋转角略异于 Win 端 win-mid，记录在旧坐标
        store.saveRememberedDisplayOrigins([
            "\(macId)#mac-mid": PeerRememberedOrigin(xMm: 0.0, yMm: 0.0, updatedAtMs: 1000, widthMm: 599.0, heightMm: 338.0, rotationDegrees: 270),
            "\(winId)#win-mid": PeerRememberedOrigin(xMm: 1.0, yMm: 1.0, updatedAtMs: 1000, widthMm: 597.0, heightMm: 336.0, rotationDegrees: 0),
            "\(macId)#mac-main": PeerRememberedOrigin(xMm: 600.0, yMm: 100.0, updatedAtMs: 1000, widthMm: 345.0, heightMm: 223.0, rotationDegrees: 0),
        ])

        // 校准期收到对端跨机缝松手帧（applyToSystem == false），权威落盘到 saveAuthoritativeUserLayout
        let calibFrame = UnifiedWorkspaceLayout(
            v: PeerWireConstants.protocolVersion,
            updatedAtMs: 2500,
            updatedByHostId: winId,
            applyToSystem: false,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: winId, hostOs: "windows", hostName: "Win", displayKey: "win-mid",
                    pnpId: "XMI27B3", serialNumber: 1, name: "Mid Win", isPrimary: true, rotationDegrees: 0,
                    widthMm: 597.0, heightMm: 336.0, logicalW: 2560, logicalH: 1440,
                    xMm: 3.0, yMm: 54.0
                ),
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "mac-main",
                    pnpId: "APPA04E", serialNumber: 2, name: "MacBook", isBuiltin: true, isPrimary: true, rotationDegrees: 0,
                    widthMm: 345.0, heightMm: 223.0, logicalW: 1512, logicalH: 982,
                    xMm: 600.0, yMm: 100.0
                ),
            ],
            physicalTopology: topo
        )
        let saved = store.saveAuthoritativeUserLayout(calibFrame, canonicalStampMs: calibFrame.updatedAtMs)
        try convExpect(saved, "saveAuthoritativeUserLayout 应成功落盘")

        let origins = store.rememberedDisplayOrigins
        // 活跃端点更新
        let winOrigin = origins["\(winId)#win-mid"]
        try convExpectClose(winOrigin?.xMm ?? 0, 3.0, tolerance: 0.1)
        try convExpectClose(winOrigin?.yMm ?? 0, 54.0, tolerance: 0.1)
        try convExpectEqual(winOrigin?.updatedAtMs, 2500)

        // mergedGroup 非活跃兄弟端点按中心对齐同步共享槽位，并强制同步旋转角 0°（599x338 保持横屏方向）
        // win-mid center = (3.0 + 298.5, 54.0 + 168.0) = (301.5, 222.0)
        // mac-mid (599x338) -> (301.5 - 299.5, 222.0 - 169.0) = (2.0, 53.0)
        let sibOrigin = origins["\(macId)#mac-mid"]
        try convExpectClose(sibOrigin?.xMm ?? 0, 2.0, tolerance: 0.1, "非活跃兄弟 X 应中心对齐同步")
        try convExpectClose(sibOrigin?.yMm ?? 0, 53.0, tolerance: 0.1, "非活跃兄弟 Y 应中心对齐同步")
        try convExpectClose(sibOrigin?.widthMm ?? 0, 599.0, tolerance: 0.1)
        try convExpectClose(sibOrigin?.heightMm ?? 0, 338.0, tolerance: 0.1)
        try convExpectEqual(sibOrigin?.rotationDegrees, 0)
        try convExpectEqual(sibOrigin?.updatedAtMs, 2500)

        // 模拟后续信号源切回 Mac（mac-mid 激活、win-mid 失活）：100% 保留校准后的毫米坐标
        var topoSwitched = topo
        topoSwitched.revision = 4
        topoSwitched.mergedGroups[0].activePortId = "p-mac"
        let switchedMacTopo = PeerHostTopology(
            hostId: macId, hostName: "Mac", os: "macos", activeDisplayCount: 2,
            displays: [
                makeConvDisplay(key: "mac-mid", name: "Mid Mac", boundsX: -2560, boundsY: 0, boundsW: 2560, boundsH: 1440, rotation: 0, widthMm: 599.0, heightMm: 338.0, isPrimary: false),
                makeConvDisplay(key: "mac-main", name: "MacBook", pnpId: "APPA04E", boundsX: 0, boundsY: 0, boundsW: 1512, boundsH: 982, rotation: 0, widthMm: 345.0, heightMm: 223.0, isBuiltin: true, isPrimary: true),
            ]
        )
        let afterSwitch = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: calibFrame,
            localTopology: switchedMacTopo,
            peerTopology: nil,
            updatedByHostId: macId,
            updatedAtMs: 3000,
            rememberedOriginRecords: store.rememberedDisplayOrigins,
            physicalTopology: topoSwitched
        )
        let restoredMacMid = afterSwitch.displays.first { $0.displayKey == "mac-mid" }!
        try convExpectClose(restoredMacMid.xMm, 2.0, tolerance: 0.2, "切源后应 100% 保留校准后的 X 坐标")
        try convExpectClose(restoredMacMid.yMm, 53.0, tolerance: 0.2, "切源后应 100% 保留校准后的 Y 坐标")
    }

    test("6. Loop 2B: DisplayConvergenceEvaluator.planRotationAndModeRecovery 检测三屏 1920x1080@0° 塌缩并忽略内置屏与幽灵屏") {
        let macId = "mac-recover"
        let canonical: [String: PeerRememberedOrigin] = [
            "\(macId)#REDMI-PORTRAIT": PeerRememberedOrigin(
                xMm: 5.0, yMm: 574.4, updatedAtMs: 1000,
                widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90,
                logicalWidth: 1440, logicalHeight: 2560
            ),
            "\(macId)#REDMI-LAND": PeerRememberedOrigin(
                xMm: 345.2, yMm: 700.0, updatedAtMs: 1000,
                widthMm: 598.4, heightMm: 340.7, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440
            ),
            "\(macId)#MAC-BUILTIN": PeerRememberedOrigin(
                xMm: 943.6, yMm: 840.0, updatedAtMs: 1000,
                widthMm: 302.0, heightMm: 196.0, rotationDegrees: 0,
                logicalWidth: 1512, logicalHeight: 982
            ),
            // Case 2: rotation remembered (90°), logicalWidth/Height absent yet
            "\(macId)#LEGACY-2K-PORTRAIT": PeerRememberedOrigin(
                xMm: -350.0, yMm: 0.0, updatedAtMs: 1000,
                widthMm: 340.2, heightMm: 599.3, rotationDegrees: 90
            ),
        ]

        let displays: [SystemDisplayInfo] = [
            // Builtin screen: MUST be ignored even if bounds differ from canonical
            SystemDisplayInfo(
                id: 1, name: "Built-in", isBuiltin: true, isActive: true, isOnline: true, isMain: true,
                width: 1440, height: 900, rotationDegrees: 0,
                bounds: CGRect(x: 0, y: 0, width: 1440, height: 900),
                displayUUID: "MAC-BUILTIN"
            ),
            // RedMi Portrait collapsed to 1920x1080 @ 0° -> needs BOTH rotation 90° and mode 1440x2560
            SystemDisplayInfo(
                id: 2, name: "RedMi竖屏", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1920, height: 1080, rotationDegrees: 0,
                bounds: CGRect(x: -1920, y: 0, width: 1920, height: 1080),
                vendorId: 0x61A9, modelId: 0x27B3,
                displayUUID: "REDMI-PORTRAIT",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
            // RedMi Landscape collapsed to 1920x1080 @ 0° -> rotation already 0° (nil), needs mode 2560x1440
            SystemDisplayInfo(
                id: 3, name: "RedMi横屏", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1920, height: 1080, rotationDegrees: 0,
                bounds: CGRect(x: 1512, y: 0, width: 1920, height: 1080),
                vendorId: 0x61A9, modelId: 0x27B3,
                displayUUID: "REDMI-LAND",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
            // Case 2: No remembered logicalWidth/Height, native 2560x1440 collapsed to 1920x1080 @ 0°, canon rot 90° -> 90° + 1440x2560
            SystemDisplayInfo(
                id: 4, name: "Legacy 2K Portrait", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1920, height: 1080, rotationDegrees: 0,
                bounds: CGRect(x: -3840, y: 0, width: 1920, height: 1080),
                vendorId: 0x61A9, modelId: 0x27B2,
                displayUUID: "LEGACY-2K-PORTRAIT",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
            // Case 2 Landscape: No canonical entry at all, native 2560x1440 collapsed to 1920x1080 @ 0° -> nil rot + 2560x1440
            SystemDisplayInfo(
                id: 5, name: "Unrecorded 2K Land", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1920, height: 1080, rotationDegrees: 0,
                bounds: CGRect(x: 3432, y: 0, width: 1920, height: 1080),
                vendorId: 0x61A9, modelId: 0x27B2,
                displayUUID: "UNRECORDED-2K-LAND",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
            // Ghost zero-UUID + zero-EDID display: MUST be ignored
            SystemDisplayInfo(
                id: 6, name: "Ghost", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 1920, height: 1080, rotationDegrees: 0,
                bounds: CGRect(x: 5352, y: 0, width: 1920, height: 1080),
                vendorId: 0, modelId: 0, serialNumber: 0,
                displayUUID: "00000000-0000-0000-0000-000000000000",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
            // Healthy display already at 2560x1440 @ 0°: MUST NOT emit action
            SystemDisplayInfo(
                id: 7, name: "Healthy 2K", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
                width: 2560, height: 1440, rotationDegrees: 0,
                bounds: CGRect(x: 7272, y: 0, width: 2560, height: 1440),
                vendorId: 0x61A9, modelId: 0x27B2,
                displayUUID: "HEALTHY-2K",
                nativePixelWidth: 2560, nativePixelHeight: 1440
            ),
        ]

        let actions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId,
            activeDisplays: displays,
            canonicalOrigins: canonical
        )

        try convExpectEqual(actions.count, 4, "应仅对 4 块发生塌缩/旋转丢失的外接实屏产出恢复动作")
        try convExpectEqual(
            actions[0],
            DisplayRotationModeRecoveryAction(
                displayId: 2, displayKey: "REDMI-PORTRAIT",
                targetRotationDegrees: 90, effectiveRotationDegrees: 90,
                targetLogicalWidth: 1440, targetLogicalHeight: 2560
            )
        )
        try convExpectEqual(
            actions[1],
            DisplayRotationModeRecoveryAction(
                displayId: 3, displayKey: "REDMI-LAND",
                targetRotationDegrees: nil, effectiveRotationDegrees: 0,
                targetLogicalWidth: 2560, targetLogicalHeight: 1440
            )
        )
        try convExpectEqual(
            actions[2],
            DisplayRotationModeRecoveryAction(
                displayId: 4, displayKey: "LEGACY-2K-PORTRAIT",
                targetRotationDegrees: 90, effectiveRotationDegrees: 90,
                targetLogicalWidth: 1440, targetLogicalHeight: 2560,
                preferHiDPI: true
            )
        )
        try convExpectEqual(
            actions[3],
            DisplayRotationModeRecoveryAction(
                displayId: 5, displayKey: "UNRECORDED-2K-LAND",
                targetRotationDegrees: nil, effectiveRotationDegrees: 0,
                targetLogicalWidth: 2560, targetLogicalHeight: 1440,
                preferHiDPI: true
            )
        )
    }

    test("7. Pillar B: planRotationAndModeRecovery 单屏覆盖、144Hz->60Hz/HiDPI 跌落、90°未转置自动转置与 4K/2K 防塌缩") {
        let macId = "mac-pillar-b"

        // 1) Single display (activeCount == 1) with refresh rate drop 144Hz -> 60Hz at matching 2560x1440 HiDPI
        let singleHzDropCanon: [String: PeerRememberedOrigin] = [
            "\(macId)#SINGLE-4K": PeerRememberedOrigin(
                xMm: 0, yMm: 0, updatedAtMs: 1000,
                widthMm: 599, heightMm: 337, rotationDegrees: 0,
                logicalWidth: 2560, logicalHeight: 1440,
                pixelWidth: 5120, pixelHeight: 2880,
                preferHiDPI: true, refreshRateHz: 144
            ),
        ]
        let singleHzDropDisp = SystemDisplayInfo(
            id: 101, name: "4K Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 60,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440),
            vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "SINGLE-4K",
            nativePixelWidth: 5120, nativePixelHeight: 2880,
            panelMaxPixelWidth: 3840, panelMaxPixelHeight: 2160
        )
        let hzActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId, activeDisplays: [singleHzDropDisp], canonicalOrigins: singleHzDropCanon
        )
        try convExpectEqual(hzActions.count, 1, "单屏 144Hz -> 60Hz 跌落必须触发 Stage 2 恢复")
        try convExpectEqual(hzActions[0].targetRotationDegrees, nil)
        try convExpectEqual(hzActions[0].effectiveRotationDegrees, 0)
        try convExpectEqual(hzActions[0].targetLogicalWidth, 2560)
        try convExpectEqual(hzActions[0].targetLogicalHeight, 1440)
        try convExpectEqual(hzActions[0].preferHiDPI, true)
        try convExpectEqual(hzActions[0].targetRefreshRateHz, 144)

        // 2) HiDPI drop (2560x1440 @ 144Hz 1x instead of HiDPI 2x) triggers recovery even when W/H & Hz match!
        let hidpiDropDisp = SystemDisplayInfo(
            id: 102, name: "4K Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 2560, height: 1440, rotationDegrees: 0, refreshRateHz: 144,
            bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440),
            vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "SINGLE-4K",
            nativePixelWidth: 2560, nativePixelHeight: 1440,
            panelMaxPixelWidth: 3840, panelMaxPixelHeight: 2160
        )
        let hidpiActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId, activeDisplays: [hidpiDropDisp], canonicalOrigins: singleHzDropCanon
        )
        try convExpectEqual(hidpiActions.count, 1, "HiDPI 丢失必须触发 Stage 2 恢复")
        try convExpectEqual(hidpiActions[0].preferHiDPI, true)

        // 3) Untransposed canonical dims (2560x1440) under 90°/270° rotation auto-transpose to 1440x2560!
        let untransposedCanon: [String: PeerRememberedOrigin] = [
            "\(macId)#PORTRAIT-UNTRANSPOSED": PeerRememberedOrigin(
                xMm: 0, yMm: 0, updatedAtMs: 1000,
                widthMm: 337, heightMm: 599, rotationDegrees: 270,
                logicalWidth: 2560, logicalHeight: 1440,
                pixelWidth: 5120, pixelHeight: 2880,
                preferHiDPI: true, refreshRateHz: 144
            ),
        ]
        let collapsedPortrait = SystemDisplayInfo(
            id: 103, name: "Portrait", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1920, height: 1080, rotationDegrees: 0, refreshRateHz: 60,
            bounds: CGRect(x: -1920, y: 0, width: 1920, height: 1080),
            vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "PORTRAIT-UNTRANSPOSED",
            nativePixelWidth: 1920, nativePixelHeight: 1080,
            panelMaxPixelWidth: 3840, panelMaxPixelHeight: 2160
        )
        let transposeActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId, activeDisplays: [collapsedPortrait], canonicalOrigins: untransposedCanon
        )
        try convExpectEqual(transposeActions.count, 1)
        try convExpectEqual(transposeActions[0].targetRotationDegrees, 270)
        try convExpectEqual(transposeActions[0].effectiveRotationDegrees, 270)
        try convExpectEqual(transposeActions[0].targetLogicalWidth, 1440, "270° 下未转置的 2560x1440 必须自动转置为 1440x2560")
        try convExpectEqual(transposeActions[0].targetLogicalHeight, 2560)
        try convExpectEqual(transposeActions[0].targetPixelWidth, 2880)
        try convExpectEqual(transposeActions[0].targetPixelHeight, 5120)

        // 4) 4K panel anti-collapse (no canonical record):
        // 4a. Collapsed 1920x1080 non-HiDPI (nativePixel=1920x1080, panelMax=3840x2160) -> recovers to 2560x1440 HiDPI!
        let collapsed4k = SystemDisplayInfo(
            id: 104, name: "4K Collapsed", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 1920, height: 1080, rotationDegrees: 0, refreshRateHz: 60,
            bounds: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "FOURK-COLLAPSED",
            nativePixelWidth: 1920, nativePixelHeight: 1080,
            panelMaxPixelWidth: 3840, panelMaxPixelHeight: 2160
        )
        let antiCollapseActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId, activeDisplays: [collapsed4k], canonicalOrigins: [:]
        )
        try convExpectEqual(antiCollapseActions.count, 1, "4K 面板 1920x1080 非 HiDPI 塌缩必须恢复至 2560x1440 HiDPI")
        try convExpectEqual(antiCollapseActions[0].targetLogicalWidth, 2560)
        try convExpectEqual(antiCollapseActions[0].targetLogicalHeight, 1440)
        try convExpectEqual(antiCollapseActions[0].preferHiDPI, true)

        // 4b. Intentional 1920x1080 2x HiDPI on 4K (nativePixel=3840x2160) -> NOT collapsed, no recovery!
        let intentional1080HiDPI = SystemDisplayInfo(
            id: 105, name: "4K 1080p HiDPI", isBuiltin: false, isActive: true, isOnline: true, isMain: true,
            width: 1920, height: 1080, rotationDegrees: 0, refreshRateHz: 144,
            bounds: CGRect(x: 0, y: 0, width: 1920, height: 1080),
            vendorId: 0x61A9, modelId: 0x27B3, displayUUID: "FOURK-1080-HIDPI",
            nativePixelWidth: 3840, nativePixelHeight: 2160,
            panelMaxPixelWidth: 3840, panelMaxPixelHeight: 2160
        )
        let intentionalActions = DisplayConvergenceEvaluator.planRotationAndModeRecovery(
            localHostId: macId, activeDisplays: [intentional1080HiDPI], canonicalOrigins: [:]
        )
        try convExpectEqual(intentionalActions.count, 0, "4K 面板 1920x1080 2x HiDPI 不属于塌缩，不得误覆写")

        // 5) seedMissingRememberedOrigins anti-collapse guard: never persists 1920x1080 non-HiDPI on 4K panel
        var seededStorage: [String: PeerRememberedOrigin] = [:]
        let collapsedLayout = UnifiedWorkspaceLayout(
            updatedAtMs: 500,
            updatedByHostId: macId,
            displays: [
                UnifiedDisplayPlacement(
                    hostId: macId, hostOs: "macos", hostName: "Mac", displayKey: "FOURK-NEW",
                    name: "4K", rotationDegrees: 90,
                    widthMm: 337, heightMm: 599,
                    logicalW: 1080, logicalH: 1920,
                    xMm: 0, yMm: 0
                ),
            ]
        )
        let collapsedHints: [String: DisplayModeCustody] = [
            "\(macId)#FOURK-NEW": DisplayModeCustody(
                logicalWidth: 1080, logicalHeight: 1920,
                pixelWidth: 1080, pixelHeight: 1920,
                preferHiDPI: false, refreshRateHz: 60,
                nativePixelWidth: 3840, nativePixelHeight: 2160,
                fallbackRefreshRateHz: 144
            ),
        ]
        DisplayWorkspaceStore.seedMissingRememberedOrigins(
            from: collapsedLayout,
            physicalTopology: nil,
            modeHints: collapsedHints,
            into: &seededStorage
        )
        let seededRec = seededStorage["\(macId)#FOURK-NEW"]!
        try convExpectEqual(seededRec.logicalWidth, 1440, "缺失端点初次补种遇 1080p 非 HiDPI 塌缩必须升格为 1440x2560 (90°)")
        try convExpectEqual(seededRec.logicalHeight, 2560)
        try convExpectEqual(seededRec.preferHiDPI, true)
        try convExpectEqual(seededRec.refreshRateHz, 144)
    }

    test("8. Pillar B: 稳态 OS 编辑检测 Hz / HiDPI / 分辨率变化（即使 bounds 未变）并持久化 Layer 2") {
        var gate = DisplayWriteGateState()
        let baseSig = DisplayModeSignature(
            logicalWidth: 2560, logicalHeight: 1440,
            pixelWidth: 5120, pixelHeight: 2880,
            isHiDPI: true, refreshRateHz: 60
        )
        _ = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-ext"],
            currentRotations: ["mac-ext": 0],
            currentModeSignatures: ["mac-ext": baseSig],
            isSuppressed: false
        )

        // Stationary refresh-rate change (60Hz -> 144Hz, identical bounds!) -> detected via lastModeChangedKeys!
        let hz144Sig = DisplayModeSignature(
            logicalWidth: 2560, logicalHeight: 1440,
            pixelWidth: 5120, pixelHeight: 2880,
            isHiDPI: true, refreshRateHz: 144
        )
        let dHz = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-ext"],
            currentRotations: ["mac-ext": 0],
            currentModeSignatures: ["mac-ext": hz144Sig],
            isSuppressed: false
        )
        try convExpectEqual(dHz, .allowStationaryOsEdit(rotationChangedKeys: []))
        try convExpectEqual(gate.lastModeChangedKeys, ["mac-ext"], "稳态 60Hz -> 144Hz 变更必须被 lastModeChangedKeys 捕获")

        // Suppressed window must NOT overwrite lastStableModeSignatures
        let suppressed1xSig = DisplayModeSignature(
            logicalWidth: 2560, logicalHeight: 1440,
            pixelWidth: 2560, pixelHeight: 1440,
            isHiDPI: false, refreshRateHz: 144
        )
        let dSup = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-ext"],
            currentRotations: ["mac-ext": 0],
            currentModeSignatures: ["mac-ext": suppressed1xSig],
            isSuppressed: true
        )
        try convExpectEqual(dSup, .suppressedWindow)
        try convExpectEqual(gate.lastStableModeSignatures["mac-ext"], hz144Sig)

        // After suppression ends, HiDPI toggle (2x -> 1x) is detected!
        let dHiDPI = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-ext"],
            currentRotations: ["mac-ext": 0],
            currentModeSignatures: ["mac-ext": suppressed1xSig],
            isSuppressed: false
        )
        try convExpectEqual(dHiDPI, .allowStationaryOsEdit(rotationChangedKeys: []))
        try convExpectEqual(gate.lastModeChangedKeys, ["mac-ext"], "稳态 HiDPI 切换必须被 lastModeChangedKeys 捕获")

        // Resolution change (2560x1440 -> 3008x1692) is detected!
        let resSig = DisplayModeSignature(
            logicalWidth: 3008, logicalHeight: 1692,
            pixelWidth: 6016, pixelHeight: 3384,
            isHiDPI: true, refreshRateHz: 144
        )
        let dRes = gate.evaluateOsDisplayChange(
            currentActiveDisplayKeys: ["mac-ext"],
            currentRotations: ["mac-ext": 0],
            currentModeSignatures: ["mac-ext": resSig],
            isSuppressed: false
        )
        try convExpectEqual(dRes, .allowStationaryOsEdit(rotationChangedKeys: []))
        try convExpectEqual(gate.lastModeChangedKeys, ["mac-ext"])

        // applyStationaryOsChange persists modeHints into updatedCanonicalOrigins
        let localTopo = PeerHostTopology(
            hostId: "mac-s", hostName: "Mac", os: "macos", activeDisplayCount: 1,
            displays: [
                makeConvDisplay(
                    key: "mac-ext", name: "4K", boundsX: 0, boundsY: 0, boundsW: 3008, boundsH: 1692,
                    rotation: 0, widthMm: 599, heightMm: 337, isPrimary: true
                ),
            ]
        )
        let editRes = DisplayConvergenceEvaluator.applyStationaryOsChange(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: nil,
            canonicalOrigins: [:],
            physicalTopology: nil,
            updatedAtMs: 9000,
            modeHints: [
                "mac-s#mac-ext": DisplayModeCustody(
                    logicalWidth: 3008, logicalHeight: 1692,
                    pixelWidth: 6016, pixelHeight: 3384,
                    preferHiDPI: true, refreshRateHz: 144
                ),
            ]
        )
        let updated = editRes.updatedCanonicalOrigins["mac-s#mac-ext"]!
        try convExpectEqual(updated.logicalWidth, 3008)
        try convExpectEqual(updated.logicalHeight, 1692)
        try convExpectEqual(updated.pixelWidth, 6016)
        try convExpectEqual(updated.pixelHeight, 3384)
        try convExpectEqual(updated.preferHiDPI, true)
        try convExpectEqual(updated.refreshRateHz, 144)
    }

    test("9. P0 显示模式/Custody/VRR 刷新率三层缓存：签名命中、维度变化立即穿透、nil 命中与陈旧 epoch 防污染") {
        let store = DisplayCapabilityCacheStore()
        func makeKey(
            epoch: UInt64? = nil,
            displayId: CGDirectDisplayID = 42,
            rotation: Int = 0,
            width: Int = 2560,
            height: Int = 1440,
            nativeW: Int = 5120,
            nativeH: Int = 2880,
            millihz: Int = 144_000
        ) -> DisplayModeCacheKey {
            DisplayModeCacheKey(
                topologyEpoch: epoch ?? store.currentTopologyEpoch,
                displayId: displayId,
                displayUUID: "61A9:27B3:00000042",
                vendorId: 0x61A9,
                modelId: 0x27B3,
                isActive: true,
                isOnline: true,
                normalizedRotation: rotation,
                width: width,
                height: height,
                nativePixelWidth: nativeW,
                nativePixelHeight: nativeH,
                refreshRateMillihz: millihz
            )
        }

        // 9a. curatedModesCache: miss -> store -> hit -> rotation/resolution/refresh/invalidate miss
        let modeA = [
            DisplayModeOptionSnapshot(
                id: DisplayModeOptionSnapshot.packId(width: 2560, height: 1440, hidpi: true),
                w: 2560,
                h: 1440,
                pxW: 5120,
                pxH: 2880,
                hidpi: true,
                rates: [144, 120, 60],
                active: true
            ),
        ]
        let key1 = makeKey()
        try convExpectEqual(store.lookupCuratedModes(for: key1), nil)
        store.storeCuratedModes(modeA, for: key1, hwDurationMs: 4.5)
        try convExpectEqual(store.lookupCuratedModes(for: key1), modeA)
        try convExpectEqual(store.lookupCuratedModes(for: key1), modeA)

        let s1 = store.perfTelemetrySnapshot()
        try convExpectEqual(s1.modeEnumCalls, 3)
        try convExpectEqual(s1.modeEnumCacheHits, 2)
        try convExpectEqual(s1.modeEnumHwCalls, 1)
        try convExpectEqual(s1.modeEnumCalls, s1.modeEnumCacheHits + s1.modeEnumHwCalls)

        // Rotation change -> miss
        try convExpectEqual(store.lookupCuratedModes(for: makeKey(rotation: 90)), nil)
        // Resolution change -> miss
        try convExpectEqual(store.lookupCuratedModes(for: makeKey(width: 3008, height: 1692)), nil)
        // Refresh rate change -> miss
        try convExpectEqual(store.lookupCuratedModes(for: makeKey(millihz: 160_000)), nil)

        // 9b. modeCustodyHintCache: miss -> store -> hit -> invalidate miss
        let custody = DisplayModeCustody(
            logicalWidth: 2560, logicalHeight: 1440,
            pixelWidth: 5120, pixelHeight: 2880,
            preferHiDPI: true, refreshRateHz: 144,
            nativePixelWidth: 3840, nativePixelHeight: 2160,
            fallbackRefreshRateHz: 144
        )
        try convExpectEqual(store.lookupModeCustodyHint(for: key1), nil)
        store.storeModeCustodyHint(custody, for: key1, hwDurationMs: 5.2)
        try convExpectEqual(store.lookupModeCustodyHint(for: key1), custody)

        // 9c. refreshRateCache: caches both non-nil AND nil values so nil also hits!
        let rrKey = makeKey(millihz: 0)
        try convExpectEqual(store.lookupRefreshRate(for: rrKey), .miss)
        store.storeRefreshRate(nil, for: rrKey, hwDurationMs: 3.1)
        try convExpectEqual(store.lookupRefreshRate(for: rrKey), .hit(nil), "缓存的 nil 刷新率同样必须命中")

        let rrKey120 = makeKey(displayId: 43, millihz: 0)
        try convExpectEqual(store.lookupRefreshRate(for: rrKey120), .miss)
        store.storeRefreshRate(120, for: rrKey120, hwDurationMs: 2.8)
        try convExpectEqual(store.lookupRefreshRate(for: rrKey120), .hit(120))

        // 9d. invalidate(for: displayId, bumpEpoch: true) immediately invalidates target & rejects stale store
        let staleEpochKey = makeKey(epoch: store.currentTopologyEpoch)
        store.invalidate(for: 42, bumpEpoch: true)
        try convExpectEqual(store.currentTopologyEpoch, 2)
        try convExpectEqual(store.lookupCuratedModes(for: makeKey()), nil)
        try convExpectEqual(store.lookupModeCustodyHint(for: makeKey()), nil)
        try convExpectEqual(store.lookupRefreshRate(for: makeKey(millihz: 0)), .miss)

        // Stale epoch store MUST NOT pollute cache
        store.storeCuratedModes(modeA, for: staleEpochKey, hwDurationMs: 6.0)
        try convExpectEqual(store.lookupCuratedModes(for: makeKey()), nil)
    }

    test("10. P0 DisplayPowerPerfSnapshot 与 delta(since:)：P50/P95/Max 环形缓冲、MPDisplayMgr 初始化统计与零增量归零") {
        let store = DisplayCapabilityCacheStore()
        let key = DisplayModeCacheKey(
            topologyEpoch: 1,
            displayId: 9,
            displayUUID: "UUID-9",
            vendorId: 0x61A9,
            modelId: 0x27B3,
            isActive: true,
            isOnline: true,
            normalizedRotation: 0,
            width: 2560,
            height: 1440,
            nativePixelWidth: 5120,
            nativePixelHeight: 2880,
            refreshRateMillihz: 144_000
        )

        // Record 10 hardware durations [1.0 .. 10.0] -> p50 = 5.0, p95 = 10.0, max = 10.0
        for sample in 1...10 {
            _ = store.lookupCuratedModes(for: key)
            store.invalidate(for: 9, bumpEpoch: false)
            store.storeCuratedModes([], for: key, hwDurationMs: Double(sample))
        }
        store.recordCanRotateMainThreadDuration(ms: 0.42)
        store.recordMpDisplayMgrInit(durationMs: 142.5)
        store.recordMpDisplayMgrInit(durationMs: 98.0)

        let baseline = store.perfTelemetrySnapshot()
        try convExpectEqual(baseline.modeEnumHwCalls, 10)
        try convExpectClose(baseline.modeEnumHwDurationP50Ms, 5.0, tolerance: 0.001)
        try convExpectClose(baseline.modeEnumHwDurationP95Ms, 10.0, tolerance: 0.001)
        try convExpectClose(baseline.modeEnumHwDurationMaxMs, 10.0, tolerance: 0.001)
        try convExpectClose(baseline.canRotateMainThreadMaxMs, 0.42, tolerance: 0.001)
        try convExpectEqual(baseline.mpDisplayMgrInitCount, 2)
        try convExpectClose(baseline.mpDisplayMgrInitLastMs, 98.0, tolerance: 0.001)
        try convExpectClose(baseline.mpDisplayMgrInitMaxMs, 142.5, tolerance: 0.001)

        // Zero-activity delta zeroes out counters AND latency stats
        let zeroDelta = baseline.delta(since: baseline)
        try convExpectEqual(zeroDelta.modeEnumCalls, 0)
        try convExpectEqual(zeroDelta.modeEnumHwCalls, 0)
        try convExpectEqual(zeroDelta.mpDisplayMgrInitCount, 0)
        try convExpectEqual(zeroDelta.topologyEpoch, 0)
        try convExpectClose(zeroDelta.modeEnumHwDurationP50Ms, 0.0, tolerance: 0.001)
        try convExpectClose(zeroDelta.modeEnumHwDurationP95Ms, 0.0, tolerance: 0.001)
        try convExpectClose(zeroDelta.modeEnumHwDurationMaxMs, 0.0, tolerance: 0.001)
        try convExpectClose(zeroDelta.mpDisplayMgrInitLastMs, 0.0, tolerance: 0.001)
        try convExpectClose(zeroDelta.mpDisplayMgrInitMaxMs, 0.0, tolerance: 0.001)

        // Add 2 cache hits + 1 invalidation bump -> delta shows 2 hits, 0 hw calls (so hw latency stats = 0.0), topologyEpoch delta = 1
        _ = store.lookupCuratedModes(for: key)
        _ = store.lookupCuratedModes(for: key)
        store.invalidate(for: 9, bumpEpoch: true)
        let afterHits = store.perfTelemetrySnapshot()
        let hitDelta = afterHits.delta(since: baseline)
        try convExpectEqual(hitDelta.modeEnumCalls, 2)
        try convExpectEqual(hitDelta.modeEnumCacheHits, 2)
        try convExpectEqual(hitDelta.modeEnumHwCalls, 0)
        try convExpectClose(hitDelta.modeEnumHwDurationP50Ms, 0.0, tolerance: 0.001)
        try convExpectEqual(hitDelta.topologyEpoch, 1)

        // Ring buffer wraparound (> 256 samples): push 300 samples of 2.0ms + 1 outlier 50.0ms -> stays bounded and accurate
        store.resetPerfTelemetry()
        try convExpectEqual(store.currentTopologyEpoch, 2, "resetPerfTelemetry 不得重置 topologyEpoch")
        let keyEpoch2 = DisplayModeCacheKey(
            topologyEpoch: 2, displayId: 9, displayUUID: "UUID-9",
            vendorId: 0x61A9, modelId: 0x27B3, isActive: true, isOnline: true,
            normalizedRotation: 0, width: 2560, height: 1440,
            nativePixelWidth: 5120, nativePixelHeight: 2880, refreshRateMillihz: 144_000
        )
        store.storeCuratedModes([], for: keyEpoch2, hwDurationMs: 50.0)
        for _ in 0..<260 {
            store.storeCuratedModes([], for: keyEpoch2, hwDurationMs: 2.0)
        }
        let wrapped = store.perfTelemetrySnapshot()
        try convExpectEqual(wrapped.modeEnumHwCalls, 261)
        try convExpectClose(wrapped.modeEnumHwDurationP50Ms, 2.0, tolerance: 0.001)
        try convExpectClose(wrapped.modeEnumHwDurationP95Ms, 2.0, tolerance: 0.001)
        try convExpectClose(wrapped.modeEnumHwDurationMaxMs, 50.0, tolerance: 0.001)
    }

    print("DisplayConstantsConvergence summary: \(passed) passed, \(failed) failed")
    if failed > 0 {
        fputs("❌ DisplayConstantsConvergence 单元测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
}
