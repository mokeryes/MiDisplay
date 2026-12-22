import CoreGraphics
import Foundation

private struct PhysicalTopologyTestError: Error, CustomStringConvertible {
    let description: String
}

private func topoExpect(_ condition: Bool, _ message: String = "expectation failed") throws {
    if !condition {
        throw PhysicalTopologyTestError(description: message)
    }
}

private func topoExpectEqual<T: Equatable>(_ actual: T, _ expected: T, _ message: String = "") throws {
    if actual != expected {
        let prefix = message.isEmpty ? "" : "\(message): "
        throw PhysicalTopologyTestError(
            description: "\(prefix)expected \(String(describing: expected)), got \(String(describing: actual))"
        )
    }
}

private func makeTopoDisplay(
    key: String,
    name: String = "Mi Monitor",
    pnpId: String = "XMI27B3",
    serialNumber: UInt32 = 0,
    boundsW: Double = 2560,
    boundsH: Double = 1440,
    pixelWidth: Int = 3840,
    pixelHeight: Int = 2160,
    rotationDegrees: Int = 0,
    widthMm: Double = 597,
    heightMm: Double = 336,
    isActive: Bool = true,
    isBuiltin: Bool = false,
    isPrimary: Bool = false,
    smartMonitorId: String? = nil,
    manufactureWeek: Int? = nil,
    manufactureYear: Int? = nil,
    transportFamily: String? = nil
) -> PeerDisplayDescriptor {
    PeerDisplayDescriptor(
        displayKey: key,
        name: name,
        pnpId: pnpId,
        serialNumber: serialNumber,
        boundsX: 0,
        boundsY: 0,
        boundsW: boundsW,
        boundsH: boundsH,
        pixelWidth: pixelWidth,
        pixelHeight: pixelHeight,
        scaleFactor: 2.0,
        rotationDegrees: rotationDegrees,
        orientedWidthMm: widthMm,
        orientedHeightMm: heightMm,
        isActive: isActive,
        isBuiltin: isBuiltin,
        isPrimary: isPrimary,
        isSmartMonitor: smartMonitorId != nil,
        supportsDdcInput: true,
        anchoredVcp60: 0x0F,
        smartMonitorId: smartMonitorId,
        manufactureWeek: manufactureWeek,
        manufactureYear: manufactureYear,
        transportFamily: transportFamily
    )
}

func runPhysicalTopologyTests() {
    print("PhysicalTopology (EDID 0x10, Heuristic, LWW, Mutations & Layout Deduplication):")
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

    // 1. PeerDisplayDescriptor JSON round-trip with & without EDID week/year/transportFamily
    test("PeerDisplayDescriptor JSON 编解码兼容旧端省略字段与新端 manufactureWeek/Year/transportFamily") {
        let rich = makeTopoDisplay(
            key: "disp-1",
            name: "Redmi G Pro 27U",
            pnpId: "XMI27B3",
            manufactureWeek: 19,
            manufactureYear: 2025,
            transportFamily: "DP"
        )
        let data = try JSONEncoder().encode(rich)
        let decoded = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: data)
        try topoExpectEqual(decoded.manufactureWeek, 19)
        try topoExpectEqual(decoded.manufactureYear, 2025)
        try topoExpectEqual(decoded.transportFamily, "dp")
        try topoExpectEqual(decoded, rich)

        // Legacy peer JSON omitting all 3 new fields + Windows sending 0 / ""
        let legacyJson = """
        {"displayKey":"win-1","name":"OldPeer","pnpId":"DELA1B2","serialNumber":0,
         "boundsX":0,"boundsY":0,"boundsW":1920,"boundsH":1080,"pixelWidth":1920,"pixelHeight":1080,
         "scaleFactor":1,"rotationDegrees":0,"orientedWidthMm":597,"orientedHeightMm":336,
         "isActive":true,"isBuiltin":false,"isPrimary":true,"isSmartMonitor":false,
         "supportsDdcInput":false,"anchoredVcp60":0}
        """.data(using: .utf8)!
        let decodedLegacy = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: legacyJson)
        try topoExpectEqual(decodedLegacy.manufactureWeek, nil)
        try topoExpectEqual(decodedLegacy.manufactureYear, nil)
        try topoExpectEqual(decodedLegacy.transportFamily, nil)

        let zeroJson = """
        {"displayKey":"win-2","name":"ZeroFields","pnpId":"XMI27B3","serialNumber":0,
         "manufactureWeek":0,"manufactureYear":0,"transportFamily":""}
        """.data(using: .utf8)!
        let decodedZero = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: zeroJson)
        try topoExpectEqual(decodedZero.manufactureWeek, nil)
        try topoExpectEqual(decodedZero.manufactureYear, nil)
        try topoExpectEqual(decodedZero.transportFamily, nil)
    }

    // 2. Suspected-duplicate heuristic: exact match, non-matches, builtin exclusion, splitPairs, orientation + mm tie-breaker
    test("疑似同屏启发式：同型号 + 同生产周 + DP/HDMI 互补精确配对，同口/异周/内置/splitPairs 均不误配") {
        let macDisp = makeTopoDisplay(
            key: "mac-dp", name: "Mi Monitor", pnpId: "XMI27B3",
            pixelWidth: 2160, pixelHeight: 3840,
            rotationDegrees: 90, widthMm: 336, heightMm: 597,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let macBuiltin = makeTopoDisplay(
            key: "mac-builtin", name: "Built-in", pnpId: "XMI27B3",
            isBuiltin: true, manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winHdmi = makeTopoDisplay(
            key: "win-hdmi", name: "Mi Monitor", pnpId: "xmi27b3",
            pixelWidth: 2160, pixelHeight: 3840,
            rotationDegrees: 90, widthMm: 336, heightMm: 597,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let winSameTransport = makeTopoDisplay(
            key: "win-dp-same", name: "Mi Monitor DP", pnpId: "XMI27B3",
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDiffWeek = makeTopoDisplay(
            key: "win-hdmi-w20", name: "Mi Monitor W20", pnpId: "XMI27B3",
            manufactureWeek: 20, manufactureYear: 2025, transportFamily: "hdmi"
        )

        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "MacBook", os: "macos", activeDisplayCount: 2, displays: [macDisp, macBuiltin])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Desktop", os: "windows", activeDisplayCount: 3, displays: [winHdmi, winSameTransport, winDiffWeek])

        let resolved = PhysicalTopologyEngine.resolve(
            localTopology: localTopo,
            peerTopology: peerTopo,
            localHostId: "MAC",
            localHostName: "MacBook",
            peerHostId: "WIN",
            peerHostName: "Desktop",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 2
        )

        try topoExpectEqual(resolved.suspectCount, 1)
        let suspects = resolved.monitors.filter { $0.suspectGroup == 1 }
        try topoExpectEqual(suspects.count, 2)
        try topoExpectEqual(Set(suspects.flatMap(\.endpointKeys)), Set(["MAC|mac-dp", "WIN|win-hdmi"]))
        try topoExpectEqual(suspects[0].suspectHint, "同型号 · 2025W19 · DP/HDMI")
        // Builtin, same-transport, and diff-week must NOT be marked suspect
        for mon in resolved.monitors where mon.suspectGroup == 0 {
            try topoExpect(mon.suspectHint.isEmpty)
        }
        let builtinMon = resolved.monitors.first(where: \.builtin)
        try topoExpectEqual(builtinMon?.suspectGroup, 0)

        // splitPairs suppresses suspected match
        let splitCfg = PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: "MAC",
            splitPairs: [PhysicalTopologyConfig.canonicalSplitPairKey("MAC|mac-dp", "WIN|win-hdmi")]
        )
        let afterSplit = PhysicalTopologyEngine.resolve(
            localTopology: localTopo,
            peerTopology: peerTopo,
            localHostId: "MAC",
            localHostName: "MacBook",
            peerHostId: "WIN",
            peerHostName: "Desktop",
            peerOnline: true,
            config: splitCfg,
            activeLocalPhysicalCount: 2
        )
        try topoExpectEqual(afterSplit.suspectCount, 0)
    }

    // 3. Deterministic tie-breaker: same orientation first, then smallest mm diff, then lexicographical
    test("疑似同屏多候选 1 对 1 贪心决胜：同方向优先、其次最小毫米尺寸差") {
        let macPortrait = makeTopoDisplay(
            key: "mac-p", pnpId: "XMI27B3",
            pixelWidth: 2160, pixelHeight: 3840, rotationDegrees: 90,
            widthMm: 336, heightMm: 597,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winLandscape = makeTopoDisplay(
            key: "win-a-land", pnpId: "XMI27B3",
            pixelWidth: 3840, pixelHeight: 2160, rotationDegrees: 0,
            widthMm: 597, heightMm: 336,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let winPortrait = makeTopoDisplay(
            key: "win-z-port", pnpId: "XMI27B3",
            pixelWidth: 2160, pixelHeight: 3840, rotationDegrees: 90,
            widthMm: 336, heightMm: 597,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )

        let resolved = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macPortrait]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 2, displays: [winLandscape, winPortrait]),
            localHostId: "MAC",
            localHostName: "Mac",
            peerHostId: "WIN",
            peerHostName: "Win",
            peerOnline: true,
            config: .empty,
            activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(resolved.suspectCount, 1)
        let matched = Set(resolved.monitors.filter { $0.suspectGroup == 1 }.flatMap(\.endpointKeys))
        try topoExpectEqual(matched, Set(["MAC|mac-p", "WIN|win-z-port"]), "same orientation portrait must beat lexicographically earlier landscape")
    }

    // 4. LWW comparator & DisplayWorkspaceStore persistence round-trip
    test("PhysicalTopologyConfig LWW (revision, updatedAtMs, originHostId) 与持久化往返一致") {
        let c1 = PhysicalTopologyConfig(revision: 2, updatedAtMs: 1000, originHostId: "host-a")
        let c2HigherRev = PhysicalTopologyConfig(revision: 3, updatedAtMs: 500, originHostId: "host-0")
        let c2SameRevNewerTs = PhysicalTopologyConfig(revision: 2, updatedAtMs: 1001, originHostId: "host-0")
        let c2TieHigherHost = PhysicalTopologyConfig(revision: 2, updatedAtMs: 1000, originHostId: "host-b")
        let c2TieLowerHost = PhysicalTopologyConfig(revision: 2, updatedAtMs: 1000, originHostId: "host-0")

        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c2HigherRev, over: c1), true)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c1, over: c2HigherRev), false)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c2SameRevNewerTs, over: c1), true)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c2TieHigherHost, over: c1), true)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c2TieLowerHost, over: c1), false)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: c1, over: c1), false)

        // Persistence via DisplayWorkspaceStore
        let tmpDir = FileManager.default.temporaryDirectory.appendingPathComponent("MiDisplayTopoTest-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }
        let storeURL = tmpDir.appendingPathComponent("display_workspace.json")
        let store = DisplayWorkspaceStore(storageURL: storeURL)
        let savedCfg = PhysicalTopologyConfig(
            revision: 4,
            updatedAtMs: 1_730_000_000_000,
            originHostId: "MAC",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-1",
                    endpointKeys: ["MAC|d1", "WIN|d2"],
                    activePortId: "det:MAC|d1",
                    ports: [
                        PhysicalPortEntry(portId: "det:MAC|d1", kind: "dp", label: "DP 1", hostId: "MAC", endpointKey: "MAC|d1", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "det:WIN|d2", kind: "hdmi", label: "HDMI 1", hostId: "WIN", endpointKey: "WIN|d2", confirmed: true, detected: true),
                    ]
                )
            ],
            splitPairs: ["MAC|x+WIN|y"]
        )
        try topoExpectEqual(store.savePhysicalTopology(savedCfg), true)
        let reloaded = DisplayWorkspaceStore(storageURL: storeURL)
        try topoExpectEqual(reloaded.physicalTopology, savedCfg)
    }

    // 5. All state mutations: merge, split, wire, unwire, activate, portLabel, portAdd, portRemove
    test("拓扑状态机完整变更流：merge / wire / unwire / activate / portLabel / portAdd / portRemove / split") {
        let macDisp = makeTopoDisplay(
            key: "mac-1", pnpId: "XMI27B3", manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDisp = makeTopoDisplay(
            key: "win-1", pnpId: "XMI27B3", manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])

        func resolve(_ cfg: PhysicalTopologyConfig) -> ResolvedPhysicalTopology {
            PhysicalTopologyEngine.resolve(
                localTopology: localTopo, peerTopology: peerTopo,
                localHostId: "MAC", localHostName: "Mac",
                peerHostId: "WIN", peerHostName: "Win",
                peerOnline: true, config: cfg, activeLocalPhysicalCount: 1
            )
        }

        // 1) Merge suspect group 1
        var cfg = PhysicalTopologyConfig.empty
        var res = resolve(cfg)
        try topoExpectEqual(res.suspectCount, 1)
        cfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: cfg, resolved: res, localHostId: "MAC", nowMs: 100
        ))
        try topoExpectEqual(cfg.revision, 1)
        res = resolve(cfg)
        try topoExpectEqual(res.suspectCount, 0)
        try topoExpectEqual(res.monitors.count, 1)
        try topoExpectEqual(res.monitors[0].merged, true)
        try topoExpectEqual(res.monitors[0].ports.count, 2)
        let monKey = res.monitors[0].stableKey

        // 2) Add manual USB-C port (kindCode = 3)
        cfg = try topoUnwrap(PhysicalTopologyEngine.addManualPort(
            monitorKey: monKey, kindCode: 3, in: cfg, resolved: res, localHostId: "MAC", nowMs: 200
        ))
        try topoExpectEqual(cfg.revision, 2)
        res = resolve(cfg)
        try topoExpectEqual(res.monitors[0].ports.count, 3)
        let manualPort = try topoUnwrap(res.monitors[0].ports.first(where: { !$0.detected }))
        try topoExpectEqual(manualPort.kind, "usbc")
        try topoExpectEqual(manualPort.host, -1)

        // 3) Rename manual port
        cfg = try topoUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: monKey, portId: manualPort.portId, label: "雷电 USB-C", in: cfg, resolved: res, localHostId: "MAC", nowMs: 300
        ))
        res = resolve(cfg)
        try topoExpectEqual(res.monitors[0].ports.first(where: { $0.portId == manualPort.portId })?.label, "雷电 USB-C")

        // 4) Wire manual port to Windows (0), then unwire (0xFFFF)
        cfg = try topoUnwrap(PhysicalTopologyEngine.wirePort(
            monitorKey: monKey, portId: manualPort.portId, targetHostUiId: 0, in: cfg, resolved: res, localHostId: "MAC", nowMs: 400
        ))
        res = resolve(cfg)
        let wiredManual = try topoUnwrap(res.monitors[0].ports.first(where: { $0.portId == manualPort.portId }))
        try topoExpectEqual(wiredManual.host, 0)
        try topoExpectEqual(wiredManual.confirmed, true)

        cfg = try topoUnwrap(PhysicalTopologyEngine.wirePort(
            monitorKey: monKey, portId: manualPort.portId, targetHostUiId: 0xFFFF, in: cfg, resolved: res, localHostId: "MAC", nowMs: 500
        ))
        res = resolve(cfg)
        try topoExpectEqual(res.monitors[0].ports.first(where: { $0.portId == manualPort.portId })?.host, -1)

        // 5) Activate Windows detected HDMI port -> verify activePortId + OS disable action for local Mac port
        let winPort = try topoUnwrap(res.monitors[0].ports.first(where: { $0.endpointKey == "WIN|win-1" }))
        let actResult = try topoUnwrap(PhysicalTopologyEngine.activatePort(
            monitorKey: monKey, portId: winPort.portId, in: cfg, resolved: res, localHostId: "MAC", nowMs: 600
        ))
        let changedGroups = PhysicalTopologyEngine.changedActivePortGroups(from: cfg, to: actResult.config)
        try topoExpectEqual(changedGroups.count, 1)
        cfg = actResult.config
        let localMacSysDisp = SystemDisplayInfo(
            id: 42, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 3840, height: 2160, displayUUID: "mac-1"
        )
        let osActions = PhysicalTopologyEngine.computeActivePortOsActions(
            changedMergedGroups: changedGroups,
            localHostId: "MAC",
            localDisplays: [localMacSysDisp],
            isTrackedDisabled: { _ in false }
        )
        try topoExpectEqual(osActions, [.disable(displayId: 42, displayKey: "mac-1")])

        // 6) Removing a detected port MUST fail; removing manual port MUST succeed
        res = resolve(cfg)
        let detectedPort = try topoUnwrap(res.monitors[0].ports.first(where: \.detected))
        try topoExpectEqual(
            PhysicalTopologyEngine.removeManualPort(
                monitorKey: monKey, portId: detectedPort.portId, in: cfg, resolved: res, localHostId: "MAC", nowMs: 700
            ),
            nil
        )
        cfg = try topoUnwrap(PhysicalTopologyEngine.removeManualPort(
            monitorKey: monKey, portId: manualPort.portId, in: cfg, resolved: res, localHostId: "MAC", nowMs: 700
        ))
        res = resolve(cfg)
        try topoExpectEqual(res.monitors[0].ports.count, 2)

        // 7) Split merged group -> removes from mergedGroups and adds canonical pair to splitPairs
        cfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: monKey, in: cfg, resolved: res, localHostId: "MAC", nowMs: 800
        ))
        try topoExpectEqual(cfg.mergedGroups.isEmpty, true)
        try topoExpect(cfg.containsSplitPair("MAC|mac-1", "WIN|win-1"))
        res = resolve(cfg)
        try topoExpectEqual(res.monitors.count, 2)
        try topoExpectEqual(res.suspectCount, 0)
    }

    // 6. PeerLayoutEngine deduplication with authoritative mergedGroups & exclusion of soft-disconnected displays
    test("PeerLayoutEngine 尊重 mergedGroups activePortId 去重，并彻底过滤软断开 (isActive=false) 屏幕") {
        let macBuiltin = makeTopoDisplay(
            key: "mac-builtin", name: "Built-in", pnpId: "APP0001", isActive: true, isBuiltin: true, isPrimary: true
        )
        let macShared = makeTopoDisplay(
            key: "mac-ext", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 0, isActive: true
        )
        let macSoftOff = makeTopoDisplay(
            key: "mac-off", name: "SoftOff Monitor", pnpId: "DEL1234", isActive: false
        )
        let winShared = makeTopoDisplay(
            key: "win-ext", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 0, isActive: true
        )
        let winSoftOff = makeTopoDisplay(
            key: "win-off", name: "Win SoftOff", pnpId: "LG99999", isActive: false
        )

        let localTopo = PeerHostTopology(
            hostId: "MAC", hostName: "Mac", os: "macos",
            activeDisplayCount: 2, displays: [macBuiltin, macShared, macSoftOff]
        )
        let peerTopo = PeerHostTopology(
            hostId: "WIN", hostName: "Win", os: "windows",
            activeDisplayCount: 1, displays: [winShared, winSoftOff]
        )

        // Merged group with activePortId pointing to Windows endpoint -> keeps win-ext, drops mac-ext (even without serial/smartId!)
        let mergedWinActive = PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: "MAC",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-1",
                    endpointKeys: ["MAC|mac-ext", "WIN|win-ext"],
                    activePortId: "port-win",
                    ports: [
                        PhysicalPortEntry(portId: "port-mac", kind: "dp", label: "DP", hostId: "MAC", endpointKey: "MAC|mac-ext", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "port-win", kind: "hdmi", label: "HDMI", hostId: "WIN", endpointKey: "WIN|win-ext", confirmed: true, detected: true),
                    ]
                )
            ]
        )

        let layoutWinActive = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: peerTopo,
            updatedByHostId: "MAC",
            updatedAtMs: 1000,
            physicalTopology: mergedWinActive
        )
        let idsWinActive = Set(layoutWinActive.displays.map(\.id))
        try topoExpectEqual(idsWinActive, Set(["MAC#mac-builtin", "WIN#win-ext"]),
                            "soft-disconnected displays must be excluded and activePortId=port-win must deduplicate mac-ext")

        // Flip activePortId to Mac endpoint -> keeps mac-ext, drops win-ext
        var mergedMacActive = mergedWinActive
        mergedMacActive.mergedGroups[0].activePortId = "port-mac"
        let layoutMacActive = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: peerTopo,
            updatedByHostId: "MAC",
            updatedAtMs: 1001,
            physicalTopology: mergedMacActive
        )
        let idsMacActive = Set(layoutMacActive.displays.map(\.id))
        try topoExpectEqual(idsMacActive, Set(["MAC#mac-builtin", "MAC#mac-ext"]),
                            "activePortId=port-mac must keep mac-ext and drop win-ext")
    }

    // 7. Dual-active merge vs single-active merge & needsActiveChoice resolution
    test("双活合并保持 activePortId=nil 且 needsActiveChoice=true（双口均不伪标 active），单活合并精确预填唯一活跃口") {
        let macActive = makeTopoDisplay(
            key: "mac-dp", pnpId: "XMI27B3", isActive: true,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winActive = makeTopoDisplay(
            key: "win-hdmi", pnpId: "XMI27B3", isActive: true,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let winInactive = makeTopoDisplay(
            key: "win-hdmi", pnpId: "XMI27B3", isActive: false,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )

        // 7a) Dual-active merge (liveActiveCount == 2)
        let localDual = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macActive])
        let peerDual = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winActive])
        let initialDual = PhysicalTopologyEngine.resolve(
            localTopology: localDual, peerTopology: peerDual,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(initialDual.monitors.allSatisfy { !$0.needsActiveChoice }, true, "standalone monitors must have needsActiveChoice == false")

        let dualMergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: .empty, resolved: initialDual, localHostId: "MAC", nowMs: 100
        ))
        try topoExpectEqual(dualMergedCfg.mergedGroups.count, 1)
        try topoExpectEqual(dualMergedCfg.mergedGroups[0].activePortId, nil, "dual-active merge must NOT guess activePortId")

        let dualResolved = PhysicalTopologyEngine.resolve(
            localTopology: localDual, peerTopology: peerDual,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: dualMergedCfg, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(dualResolved.monitors.count, 1)
        let dualMon = dualResolved.monitors[0]
        try topoExpectEqual(dualMon.merged, true)
        try topoExpectEqual(dualMon.needsActiveChoice, true)
        try topoExpectEqual(dualMon.ports.count, 2)
        for p in dualMon.ports {
            try topoExpectEqual(p.active, false, "dual-active unconfirmed port must not fake active=true")
            try topoExpectEqual(p.canActivate, true, "both ports must remain activatable")
        }

        // 7b) Single-active merge (liveActiveCount == 1)
        let peerSingle = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winInactive])
        let initialSingle = PhysicalTopologyEngine.resolve(
            localTopology: localDual, peerTopology: peerSingle,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        let singleMergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: .empty, resolved: initialSingle, localHostId: "MAC", nowMs: 200
        ))
        try topoExpectEqual(singleMergedCfg.mergedGroups[0].activePortId, "det:MAC|mac-dp")

        let singleResolved = PhysicalTopologyEngine.resolve(
            localTopology: localDual, peerTopology: peerSingle,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: singleMergedCfg, activeLocalPhysicalCount: 1
        )
        let singleMon = singleResolved.monitors[0]
        try topoExpectEqual(singleMon.needsActiveChoice, false)
        let macPort = try topoUnwrap(singleMon.ports.first(where: { $0.endpointKey == "MAC|mac-dp" }))
        let winPort = try topoUnwrap(singleMon.ports.first(where: { $0.endpointKey == "WIN|win-hdmi" }))
        try topoExpectEqual(macPort.active, true)
        try topoExpectEqual(winPort.active, false)
    }

    // 8. mutateMonitorPorts materializing hard-matched dual-active vs single-active group
    test("mutateMonitorPorts 物化硬匹配合并组：双活保持 activePortId=nil，仅单活时预填唯一活跃口") {
        let macHardActive = makeTopoDisplay(
            key: "mac-hard", pnpId: "XMI27B3", serialNumber: 987654, isActive: true, transportFamily: "dp"
        )
        let winHardActive = makeTopoDisplay(
            key: "win-hard", pnpId: "XMI27B3", serialNumber: 987654, isActive: true, transportFamily: "hdmi"
        )
        let winHardInactive = makeTopoDisplay(
            key: "win-hard", pnpId: "XMI27B3", serialNumber: 987654, isActive: false, transportFamily: "hdmi"
        )

        // Dual-active hard match -> edit port label triggers mutateMonitorPorts materialization
        let dualRes = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macHardActive]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winHardActive]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(dualRes.monitors.count, 1)
        try topoExpectEqual(dualRes.monitors[0].merged, true)
        try topoExpectEqual(dualRes.monitors[0].needsActiveChoice, true)
        let dualMatCfg = try topoUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: dualRes.monitors[0].stableKey,
            portId: dualRes.monitors[0].ports[0].portId,
            label: "DP 1",
            in: .empty,
            resolved: dualRes,
            localHostId: "MAC",
            nowMs: 100
        ))
        try topoExpectEqual(dualMatCfg.mergedGroups.count, 1)
        try topoExpectEqual(dualMatCfg.mergedGroups[0].activePortId, nil, "materializing dual-active hard group must keep activePortId=nil")

        // Single-active hard match -> edit port label prefills the uniquely active port
        let singleRes = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macHardActive]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winHardInactive]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(singleRes.monitors[0].needsActiveChoice, false)
        let singleMatCfg = try topoUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: singleRes.monitors[0].stableKey,
            portId: singleRes.monitors[0].ports[0].portId,
            label: "DP 1",
            in: .empty,
            resolved: singleRes,
            localHostId: "MAC",
            nowMs: 200
        ))
        try topoExpectEqual(singleMatCfg.mergedGroups[0].activePortId, "det:MAC|mac-hard")
    }

    // 9. activatePort on needsActiveChoice monitor: nil -> portX, changedActivePortGroups, OS disable, re-resolve
    test("needsActiveChoice 状态下点击激活目标端口：activePortId nil->portX，触发 OS 软断开并解除待选择态") {
        let macDisp = makeTopoDisplay(
            key: "mac-1", pnpId: "XMI27B3", isActive: true,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDisp = makeTopoDisplay(
            key: "win-1", pnpId: "XMI27B3", isActive: true,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDisp])

        let initial = PhysicalTopologyEngine.resolve(
            localTopology: localTopo, peerTopology: peerTopo,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )
        let mergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: .empty, resolved: initial, localHostId: "MAC", nowMs: 100
        ))
        try topoExpectEqual(mergedCfg.mergedGroups[0].activePortId, nil)

        let beforeAct = PhysicalTopologyEngine.resolve(
            localTopology: localTopo, peerTopology: peerTopo,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: mergedCfg, activeLocalPhysicalCount: 1
        )
        let mon = beforeAct.monitors[0]
        try topoExpectEqual(mon.needsActiveChoice, true)
        let winPort = try topoUnwrap(mon.ports.first(where: { $0.endpointKey == "WIN|win-1" }))

        let actResult = try topoUnwrap(PhysicalTopologyEngine.activatePort(
            monitorKey: mon.stableKey,
            portId: winPort.portId,
            in: mergedCfg,
            resolved: beforeAct,
            localHostId: "MAC",
            nowMs: 200
        ))
        try topoExpectEqual(actResult.config.mergedGroups[0].activePortId, winPort.portId)

        let changed = PhysicalTopologyEngine.changedActivePortGroups(from: mergedCfg, to: actResult.config)
        try topoExpectEqual(changed.count, 1)
        try topoExpectEqual(changed[0].activePortId, winPort.portId)

        let localMacSys = SystemDisplayInfo(
            id: 77, name: "Mi Monitor", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 3840, height: 2160, displayUUID: "mac-1"
        )
        let osActions = PhysicalTopologyEngine.computeActivePortOsActions(
            changedMergedGroups: changed,
            localHostId: "MAC",
            localDisplays: [localMacSys],
            isTrackedDisabled: { _ in false }
        )
        try topoExpectEqual(osActions, [.disable(displayId: 77, displayKey: "mac-1")])

        // Re-resolve even while both OSes still report active -> needsActiveChoice becomes false and chosen port is active
        let afterAct = PhysicalTopologyEngine.resolve(
            localTopology: localTopo, peerTopology: peerTopo,
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: actResult.config, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(afterAct.monitors[0].needsActiveChoice, false)
        try topoExpectEqual(afterAct.monitors[0].ports.first(where: { $0.portId == winPort.portId })?.active, true)
        try topoExpectEqual(afterAct.monitors[0].ports.first(where: { $0.endpointKey == "MAC|mac-1" })?.active, false)
    }

    // 10. deduplicateSharedPeerDisplays keeps BOTH displays when mergedGroup.activePortId == nil
    test("deduplicateSharedPeerDisplays 在 mergedGroup.activePortId=nil 时双端均保留不误删，选定后才去重") {
        // Use identical pnpId + non-zero serialNumber so isSamePhysicalDisplay would match if wrongly fallen through!
        let macShared = makeTopoDisplay(
            key: "mac-ext", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 123456, isActive: true
        )
        let winShared = makeTopoDisplay(
            key: "win-ext", name: "Mi Monitor", pnpId: "XMI27B3", serialNumber: 123456, isActive: true
        )
        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macShared])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winShared])

        var topoCfg = PhysicalTopologyConfig(
            revision: 1,
            updatedAtMs: 1000,
            originHostId: "MAC",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-dual",
                    endpointKeys: ["MAC|mac-ext", "WIN|win-ext"],
                    activePortId: nil,
                    ports: [
                        PhysicalPortEntry(portId: "port-mac", kind: "dp", label: "DP", hostId: "MAC", endpointKey: "MAC|mac-ext", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "port-win", kind: "hdmi", label: "HDMI", hostId: "WIN", endpointKey: "WIN|win-ext", confirmed: true, detected: true),
                    ]
                )
            ]
        )

        let layoutUnconfirmed = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: peerTopo,
            updatedByHostId: "MAC",
            updatedAtMs: 1000,
            physicalTopology: topoCfg
        )
        try topoExpectEqual(
            Set(layoutUnconfirmed.displays.map(\.id)),
            Set(["MAC#mac-ext", "WIN#win-ext"]),
            "activePortId=nil must keep BOTH local and peer displays without falling through to isSamePhysicalDisplay"
        )

        // Once activePortId is set to port-win -> drops local, keeps peer
        topoCfg.mergedGroups[0].activePortId = "port-win"
        let layoutWin = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: peerTopo,
            updatedByHostId: "MAC",
            updatedAtMs: 1001,
            physicalTopology: topoCfg
        )
        try topoExpectEqual(Set(layoutWin.displays.map(\.id)), Set(["WIN#win-ext"]))

        // Once activePortId is set to port-mac -> drops peer, keeps local
        topoCfg.mergedGroups[0].activePortId = "port-mac"
        let layoutMac = PeerLayoutEngine.reconcileUnifiedLayout(
            existingLayout: nil,
            localTopology: localTopo,
            peerTopology: peerTopo,
            updatedByHostId: "MAC",
            updatedAtMs: 1002,
            physicalTopology: topoCfg
        )
        try topoExpectEqual(Set(layoutMac.displays.map(\.id)), Set(["MAC#mac-ext"]))
    }

    // 11. syncManualDisplayToggle covers enable, no-op enable, disable with 1 active peer, disable with 0 active peers
    test("syncManualDisplayToggle：手动开关本机屏幕精确同步合并组 activePortId 与 revision") {
        let macDisp = makeTopoDisplay(key: "mac-ext", pnpId: "XMI27B3", isActive: true, transportFamily: "dp")
        let winDispActive = makeTopoDisplay(key: "win-ext", pnpId: "XMI27B3", isActive: true, transportFamily: "hdmi")
        let winDispInactive = makeTopoDisplay(key: "win-ext", pnpId: "XMI27B3", isActive: false, transportFamily: "hdmi")

        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macDisp])
        let peerActiveTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winDispActive])
        let peerInactiveTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [winDispInactive])

        let baseNilCfg = PhysicalTopologyConfig(
            revision: 3,
            updatedAtMs: 1000,
            originHostId: "WIN",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-1",
                    endpointKeys: ["MAC|mac-ext", "WIN|win-ext"],
                    activePortId: nil,
                    ports: [
                        PhysicalPortEntry(portId: "port-mac", kind: "dp", label: "DP", hostId: "MAC", endpointKey: "MAC|mac-ext", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "port-win", kind: "hdmi", label: "HDMI", hostId: "WIN", endpointKey: "WIN|win-ext", confirmed: true, detected: true),
                    ]
                )
            ]
        )

        // 11a) enabled=true from nil -> sets activePortId to port-mac & bumps revision
        let enabledFromNil = try topoUnwrap(PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: true,
            in: baseNilCfg,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2000
        ))
        try topoExpectEqual(enabledFromNil.config.revision, 4)
        try topoExpectEqual(enabledFromNil.config.originHostId, "MAC")
        try topoExpectEqual(enabledFromNil.config.mergedGroups[0].activePortId, "port-mac")
        try topoExpectEqual(enabledFromNil.changedGroups.count, 1)

        // 11b) enabled=true when already active -> no-op (nil)
        let enabledNoOp = PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: true,
            in: enabledFromNil.config,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2100
        )
        try topoExpectEqual(enabledNoOp == nil, true, "enabling already-active local port must be a no-op")

        // 11c) enabled=true from peer active -> switches to port-mac
        var peerOwnedCfg = baseNilCfg
        peerOwnedCfg.mergedGroups[0].activePortId = "port-win"
        let enabledFromPeer = try topoUnwrap(PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "MAC-EXT", // case-insensitive displayKey match
            enabled: true,
            in: peerOwnedCfg,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2200
        ))
        try topoExpectEqual(enabledFromPeer.config.revision, 4)
        try topoExpectEqual(enabledFromPeer.config.mergedGroups[0].activePortId, "port-mac")

        // 11d) enabled=false from nil with 1 active peer alternative -> switches to port-win
        let disabledFromNilWithPeer = try topoUnwrap(PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: false,
            in: baseNilCfg,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2300
        ))
        try topoExpectEqual(disabledFromNilWithPeer.config.revision, 4)
        try topoExpectEqual(disabledFromNilWithPeer.config.mergedGroups[0].activePortId, "port-win")

        // 11e) enabled=false from localPort with 1 active peer alternative -> switches to port-win
        let disabledFromLocalWithPeer = try topoUnwrap(PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: false,
            in: enabledFromNil.config,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2400
        ))
        try topoExpectEqual(disabledFromLocalWithPeer.config.revision, 5)
        try topoExpectEqual(disabledFromLocalWithPeer.config.mergedGroups[0].activePortId, "port-win")

        // 11f) enabled=false from localPort with 0 active alternatives -> clears activePortId to nil
        let disabledFromLocalNoPeer = try topoUnwrap(PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: false,
            in: enabledFromNil.config,
            localTopology: localTopo,
            peerTopology: peerInactiveTopo,
            nowMs: 2500
        ))
        try topoExpectEqual(disabledFromLocalNoPeer.config.revision, 5)
        try topoExpectEqual(disabledFromLocalNoPeer.config.mergedGroups[0].activePortId, nil)

        // 11g) enabled=false when peer port is already active -> no-op (nil)
        let disabledPeerOwnedNoOp = PhysicalTopologyEngine.syncManualDisplayToggle(
            localHostId: "MAC",
            displayKey: "mac-ext",
            enabled: false,
            in: peerOwnedCfg,
            localTopology: localTopo,
            peerTopology: peerActiveTopo,
            nowMs: 2600
        )
        try topoExpectEqual(disabledPeerOwnedNoOp == nil, true, "disabling local port when peer port is already active must be a no-op")
    }

    if failed > 0 {
        fputs("❌ PhysicalTopology 测试失败: \(failed)/\(passed + failed)\n", stderr)
        exit(1)
    }
    print("  (\(passed) 项 PhysicalTopology 核心测试通过)")
}

private func topoUnwrap<T>(_ value: T?, _ message: String = "unexpected nil") throws -> T {
    guard let value else {
        throw PhysicalTopologyTestError(description: message)
    }
    return value
}
