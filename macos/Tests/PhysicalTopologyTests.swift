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
