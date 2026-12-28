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
    transportFamily: String? = nil,
    anchoredVcp60: UInt16 = 0x0F,
    refreshRateHz: Int? = nil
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
        anchoredVcp60: anchoredVcp60,
        smartMonitorId: smartMonitorId,
        manufactureWeek: manufactureWeek,
        manufactureYear: manufactureYear,
        transportFamily: transportFamily,
        refreshRateHz: refreshRateHz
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

    test("共享名称按 Unicode 标量校验，兼容旧端、错误类型和无效名称") {
        let valid = String(repeating: "🖥", count: 16)
        try topoExpectEqual(PhysicalMergedGroup.normalizedName(" \t\(valid)\r\n"), valid)
        try topoExpectEqual(PhysicalMergedGroup.normalizedName("开发👩‍💻"), "开发👩‍💻")
        try topoExpect(PeerDisplayIdentifyTarget.validText("开发👩‍💻", maxBytes: 256))
        for invalid in [valid + "字", "", " \r\n", "A\nB", "A\u{7F}B", "A\u{85}B",
                        "A\u{2028}B", "A\u{2029}B", "<", ">", "&", "\"", "'"] {
            try topoExpect(PhysicalMergedGroup.normalizedName(invalid) == nil)
        }
        for extra in ["", ",\"sharedName\":false", ",\"sharedName\":\"A&B\""] {
            let json = "{\"groupId\":\"g\",\"endpointKeys\":[\"Mac|1\",\"Win|1\"],\"sharedNameUpdatedAtMs\":55\(extra)}"
            let group = try JSONDecoder().decode(PhysicalMergedGroup.self, from: Data(json.utf8))
            try topoExpect(group.sharedName == nil)
            try topoExpectEqual(group.sharedNameUpdatedAtMs, 0)
            try topoExpectEqual(group.endpointKeys, ["Mac|1", "Win|1"])
            let encoded = try JSONEncoder().encode(group)
            try topoExpect(!String(decoding: encoded, as: UTF8.self).contains("sharedName"))
        }
        for stamp in ["null", "\"25\"", "false", "1.5", "-1", "9007199254740992"] {
            let json = "{\"groupId\":\"g\",\"sharedName\":\"屏幕\",\"sharedNameUpdatedAtMs\":\(stamp)}"
            let group = try JSONDecoder().decode(PhysicalMergedGroup.self, from: Data(json.utf8))
            try topoExpectEqual(group.sharedName, "屏幕")
            try topoExpectEqual(group.sharedNameUpdatedAtMs, 0)
            let output = try JSONEncoder().encode(group)
            try topoExpect(!String(decoding: output, as: UTF8.self).contains("sharedNameUpdatedAtMs"))
        }
    }

    test("已合并屏幕名称按唯一物理端点同步，改名不切源，断开本机画面后仍可改名") {
        let endpoints = ["Mac|land", "Win|land"]
        let group = PhysicalMergedGroup(groupId: "land", endpointKeys: endpoints, activePortId: "win",
            ports: [PhysicalPortEntry(portId: "win", kind: "hdmi", label: "HDMI", hostId: "Win",
                                      endpointKey: endpoints[1], confirmed: true, detected: true)])
        let original = PhysicalTopologyConfig(revision: 4, updatedAtMs: 99, originHostId: "Win",
            mergedGroups: [group], manualAttributionOnly: true)
        func resolve(_ config: PhysicalTopologyConfig, detached: Bool) -> ResolvedPhysicalTopology {
            let local = PeerHostTopology(hostId: "Mac", hostName: "Mac", os: "macos",
                activeDisplayCount: detached ? 0 : 1,
                displays: detached ? [] : [makeTopoDisplay(key: "land", name: "Mac 本地名")])
            let peer = PeerHostTopology(hostId: "Win", hostName: "mpc", os: "windows", activeDisplayCount: 2,
                displays: [makeTopoDisplay(key: "land", name: "Win 本地名"), makeTopoDisplay(key: "portrait")])
            return PhysicalTopologyEngine.resolve(localTopology: local, peerTopology: peer, localHostId: "Mac",
                localHostName: "Mac", peerHostId: "Win", peerHostName: "mpc", peerOnline: true,
                config: config, activeLocalPhysicalCount: local.activeDisplayCount)
        }
        guard let panel = resolve(original, detached: true).monitors.first(where: { $0.groupId == "land" }),
              let next = PhysicalTopologyEngine.renameSharedMonitor(
                panel, name: " 画布 (2) ", in: original, localHostId: "Mac", nowMs: 70)
        else { throw PhysicalTopologyTestError(description: "no detached target") }
        var expected = original
        expected.mergedGroups[0].sharedName = "画布 (2)"
        expected.mergedGroups[0].sharedNameUpdatedAtMs = 70
        try topoExpectEqual(next, expected)
        let again = PhysicalTopologyEngine.renameSharedMonitor(
            panel, name: "画布", in: next, localHostId: "Mac", nowMs: 5)
        try topoExpectEqual(again?.mergedGroups[0].sharedNameUpdatedAtMs, 71)
        let first = PhysicalTopologyEngine.renameSharedMonitor(
            panel, name: "画布", in: original, localHostId: "Mac", nowMs: 0)
        try topoExpectEqual(first?.mergedGroups[0].sharedNameUpdatedAtMs, 2)
        var exhausted = next
        exhausted.mergedGroups[0].sharedNameUpdatedAtMs = PhysicalMergedGroup.maxNameTimestamp
        try topoExpect(PhysicalTopologyEngine.renameSharedMonitor(
            panel, name: "画布", in: exhausted, localHostId: "Mac", nowMs: 71) == nil)
        try topoExpect(PhysicalTopologyEngine.changedActivePortGroups(from: original, to: next).isEmpty)
        try topoExpectEqual(next.sharedName(forEndpoint: endpoints[0]), "画布 (2)")
        try topoExpect(next.sharedName(forEndpoint: "Win|portrait") == nil)
        for detached in [true, false] {
            let rows = resolve(next, detached: detached).monitors
            try topoExpectEqual(rows.first { $0.groupId == "land" }?.name, "画布 (2)")
            try topoExpectEqual(rows.filter { $0.name == "画布 (2)" }.count, 1)
        }
        let wire = UnifiedWorkspaceLayout(updatedAtMs: 0, updatedByHostId: "Mac",
            displays: [], physicalTopology: next, sharedNamesOnly: true)
        let data = try JSONEncoder().encode(wire)
        try topoExpectEqual(try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: data), wire)
        let normal = UnifiedWorkspaceLayout(updatedAtMs: 77, updatedByHostId: "Mac",
            displays: [], physicalTopology: next)
        let normalData = try JSONEncoder().encode(normal)
        try topoExpect(!String(decoding: normalData, as: UTF8.self).contains("sharedNamesOnly"))
        try topoExpectEqual(try JSONDecoder().decode(UnifiedWorkspaceLayout.self, from: normalData), normal)
        var legacy = original
        legacy.revision = 6
        legacy.mergedGroups[0].endpointKeys.reverse()
        try topoExpectEqual(legacy.preservingSharedNames(from: next).mergedGroups[0].sharedName, "画布 (2)")
        legacy.mergedGroups[0].endpointKeys[0] = "Win|other"
        try topoExpect(legacy.preservingSharedNames(from: next).mergedGroups[0].sharedName == nil)
        var ambiguous = original
        ambiguous.mergedGroups.append(group)
        try topoExpect(!ambiguous.mergeSharedNames(from: next))
        for config in [ambiguous, legacy, .empty] {
            try topoExpect(PhysicalTopologyEngine.renameSharedMonitor(
                panel, name: "错误目标", in: config, localHostId: "Mac", nowMs: 100) == nil)
        }
    }

    test("断线后各自改名，同版接线双向合并，不覆盖较新端口") {
        let initial = PhysicalTopologyConfig(revision: 8, updatedAtMs: 700, originHostId: "Win",
            mergedGroups: [
                PhysicalMergedGroup(groupId: "a", endpointKeys: ["Mac|1", "Win|1"], activePortId: "win"),
                PhysicalMergedGroup(groupId: "b", endpointKeys: ["Mac|2", "Win|2"], activePortId: "mac")
            ])
        var mac = initial
        var win = initial
        mac.mergedGroups[0].sharedName = "横屏"
        mac.mergedGroups[0].sharedNameUpdatedAtMs = 40
        win.mergedGroups[1].sharedName = "竖屏"
        win.mergedGroups[1].sharedNameUpdatedAtMs = 50
        try topoExpect(!PhysicalTopologyConfig.shouldAccept(incoming: mac, over: win))
        try topoExpect(!PhysicalTopologyConfig.shouldAccept(incoming: win, over: mac))
        let merged = mac.preservingSharedNames(from: win)
        try topoExpectEqual(merged, win.preservingSharedNames(from: mac))
        try topoExpectEqual(merged.mergedGroups.compactMap(\.sharedName), ["横屏", "竖屏"])
        try topoExpectEqual(merged.mergedGroups.map(\.sharedNameUpdatedAtMs), [40, 50])
        var switched = win
        switched.revision += 1
        switched.mergedGroups[0].activePortId = "mac"
        try topoExpect(switched.mergeSharedNames(from: mac))
        try topoExpect(!switched.mergeSharedNames(from: mac))
        try topoExpectEqual(switched.revision, 9)
        try topoExpectEqual(switched.mergedGroups[0].activePortId, "mac")
        try topoExpectEqual(switched.mergedGroups[0].sharedName, "横屏")
    }

    test("组名同毫秒以 UTF-8 字节仲裁，缺时间及迁移旧名优先级低") {
        func config(_ name: String, _ stamp: Int64) -> PhysicalTopologyConfig {
            PhysicalTopologyConfig(mergedGroups: [PhysicalMergedGroup(
                groupId: "g", endpointKeys: ["Mac|1", "Win|1"], sharedName: name, sharedNameUpdatedAtMs: stamp)])
        }
        let older = config("高", 1)
        let newer = config("A", 2)
        try topoExpectEqual(older.preservingSharedNames(from: newer), newer)
        try topoExpectEqual(newer.preservingSharedNames(from: older), newer)
        try topoExpectEqual(newer.preservingSharedNames(from: config("另一个名字", 0)), newer)
        let winner = config("中", 2)
        try topoExpectEqual(newer.preservingSharedNames(from: winner), winner)
        try topoExpectEqual(winner.preservingSharedNames(from: newer), winner)
        var decomposed = config("e\u{301}", 3)
        let composed = config("é", 3)
        try topoExpect(decomposed.mergeSharedNames(from: composed))
        try topoExpect(decomposed.mergedGroups[0].sharedName?.utf8.elementsEqual("é".utf8) == true)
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

        // 7) Split merged suspected group -> removes from mergedGroups without adding to splitPairs, restoring suspect prompt
        cfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: monKey, in: cfg, resolved: res, localHostId: "MAC", nowMs: 800
        ))
        try topoExpectEqual(cfg.mergedGroups.isEmpty, true)
        try topoExpectEqual(cfg.containsSplitPair("MAC|mac-1", "WIN|win-1"), false)
        res = resolve(cfg)
        try topoExpectEqual(res.monitors.count, 2)
        try topoExpectEqual(res.suspectCount, 1)

        // 8) Separate suspect group -> adds canonical pair to splitPairs and clears suspect prompt
        cfg = try topoUnwrap(PhysicalTopologyEngine.separateSuspectGroup(
            suspectGroupId: res.monitors[0].suspectGroup, in: cfg, resolved: res, localHostId: "MAC", nowMs: 900
        ))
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

    // 12. splitGroup on merged suspected pair restores suspect prompt and allows re-merge or separate
    test("splitGroup 拆分疑似同屏合并组：立即恢复原始疑似同屏虚线分组，splitPairs 为空且可重新合并或选两块屏幕") {
        let macDisp = makeTopoDisplay(
            key: "mac-s1", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDisp = makeTopoDisplay(
            key: "win-s1", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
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

        let initial = resolve(.empty)
        try topoExpectEqual(initial.suspectCount, 1)

        // Merge suspect group
        let mergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: .empty, resolved: initial, localHostId: "MAC", nowMs: 100
        ))
        let mergedRes = resolve(mergedCfg)
        try topoExpectEqual(mergedRes.monitors.count, 1)
        try topoExpectEqual(mergedRes.monitors[0].merged, true)
        try topoExpectEqual(mergedRes.monitors[0].isHardMatch, false)
        try topoExpectEqual(mergedRes.suspectCount, 0)

        // Split merged suspect group -> restores 2 cards inside suspect group 1, splitPairs stays empty
        let splitCfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: mergedRes.monitors[0].stableKey,
            in: mergedCfg,
            resolved: mergedRes,
            localHostId: "MAC",
            nowMs: 200
        ))
        try topoExpectEqual(splitCfg.mergedGroups.isEmpty, true)
        try topoExpectEqual(splitCfg.splitPairs.isEmpty, true, "splitting a non-hard-match merge must keep splitPairs empty")

        let afterSplit = resolve(splitCfg)
        try topoExpectEqual(afterSplit.monitors.count, 2)
        try topoExpectEqual(afterSplit.suspectCount, 1)
        try topoExpect(afterSplit.monitors.allSatisfy { !$0.merged && $0.suspectGroup > 0 })

        // User can re-merge again
        let reMergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: afterSplit.monitors[0].suspectGroup,
            in: splitCfg,
            resolved: afterSplit,
            localHostId: "MAC",
            nowMs: 300
        ))
        let reMergedRes = resolve(reMergedCfg)
        try topoExpectEqual(reMergedRes.monitors.count, 1)
        try topoExpectEqual(reMergedRes.monitors[0].merged, true)

        // Split again, then choose "两块屏幕" (separateSuspectGroup)
        let splitAgainCfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: reMergedRes.monitors[0].stableKey,
            in: reMergedCfg,
            resolved: reMergedRes,
            localHostId: "MAC",
            nowMs: 400
        ))
        let splitAgainRes = resolve(splitAgainCfg)
        try topoExpectEqual(splitAgainRes.suspectCount, 1)

        let separatedCfg = try topoUnwrap(PhysicalTopologyEngine.separateSuspectGroup(
            suspectGroupId: splitAgainRes.monitors[0].suspectGroup,
            in: splitAgainCfg,
            resolved: splitAgainRes,
            localHostId: "MAC",
            nowMs: 500
        ))
        let separatedRes = resolve(separatedCfg)
        try topoExpectEqual(separatedRes.suspectCount, 0)
        try topoExpect(separatedRes.monitors.allSatisfy { !$0.merged && $0.suspectGroup == 0 })
    }

    // 13. separateSuspectGroup isolates one suspect group while leaving another suspect group untouched
    test("separateSuspectGroup 仅解除目标疑似分组并写入 splitPairs，不影响其他独立疑似分组") {
        let macA = makeTopoDisplay(
            key: "mac-a", name: "Monitor A", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winA = makeTopoDisplay(
            key: "win-a", name: "Monitor A", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let macB = makeTopoDisplay(
            key: "mac-b", name: "Monitor B", pnpId: "DELA1B2", serialNumber: 0,
            manufactureWeek: 42, manufactureYear: 2024, transportFamily: "dp"
        )
        let winB = makeTopoDisplay(
            key: "win-b", name: "Monitor B", pnpId: "DELA1B2", serialNumber: 0,
            manufactureWeek: 42, manufactureYear: 2024, transportFamily: "hdmi"
        )

        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 2, displays: [macA, macB])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 2, displays: [winA, winB])

        func resolve(_ cfg: PhysicalTopologyConfig) -> ResolvedPhysicalTopology {
            PhysicalTopologyEngine.resolve(
                localTopology: localTopo, peerTopology: peerTopo,
                localHostId: "MAC", localHostName: "Mac",
                peerHostId: "WIN", peerHostName: "Win",
                peerOnline: true, config: cfg, activeLocalPhysicalCount: 2
            )
        }

        let initial = resolve(.empty)
        try topoExpectEqual(initial.suspectCount, 2)
        let groupAId = try topoUnwrap(initial.monitors.first(where: { $0.endpointKeys == ["MAC|mac-a"] })?.suspectGroup)
        let groupBId = try topoUnwrap(initial.monitors.first(where: { $0.endpointKeys == ["MAC|mac-b"] })?.suspectGroup)
        try topoExpect(groupAId > 0 && groupBId > 0 && groupAId != groupBId)

        // Separate only group A
        let updatedCfg = try topoUnwrap(PhysicalTopologyEngine.separateSuspectGroup(
            suspectGroupId: groupAId,
            in: .empty,
            resolved: initial,
            localHostId: "MAC",
            nowMs: 100
        ))
        try topoExpect(updatedCfg.containsSplitPair("MAC|mac-a", "WIN|win-a"))
        try topoExpectEqual(updatedCfg.containsSplitPair("MAC|mac-b", "WIN|win-b"), false)

        let afterSeparate = resolve(updatedCfg)
        try topoExpectEqual(afterSeparate.suspectCount, 1)
        let monMacA = try topoUnwrap(afterSeparate.monitors.first(where: { $0.endpointKeys == ["MAC|mac-a"] }))
        let monWinA = try topoUnwrap(afterSeparate.monitors.first(where: { $0.endpointKeys == ["WIN|win-a"] }))
        try topoExpectEqual(monMacA.suspectGroup, 0)
        try topoExpectEqual(monWinA.suspectGroup, 0)

        let monMacB = try topoUnwrap(afterSeparate.monitors.first(where: { $0.endpointKeys == ["MAC|mac-b"] }))
        let monWinB = try topoUnwrap(afterSeparate.monitors.first(where: { $0.endpointKeys == ["WIN|win-b"] }))
        try topoExpect(monMacB.suspectGroup > 0 && monMacB.suspectGroup == monWinB.suspectGroup,
                       "second suspect group must remain completely untouched")

        // Separating invalid / 0 group id returns nil
        try topoExpectEqual(
            PhysicalTopologyEngine.separateSuspectGroup(
                suspectGroupId: 0, in: updatedCfg, resolved: afterSeparate, localHostId: "MAC", nowMs: 200
            ),
            nil
        )
    }

    // 14. splitGroup on hard-confirmed match (same pnp + non-zero serialNumber) DOES populate splitPairs
    test("splitGroup 拆分硬匹配（同 PnP + 非零序列号）写入 splitPairs 防止立刻自动重新合并") {
        let macHard = makeTopoDisplay(
            key: "mac-h1", name: "Hard Monitor", pnpId: "XMI27B3", serialNumber: 0x12345678,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winHard = makeTopoDisplay(
            key: "win-h1", name: "Hard Monitor", pnpId: "XMI27B3", serialNumber: 0x12345678,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
        )
        let localTopo = PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macHard])
        let peerTopo = PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winHard])

        func resolve(_ cfg: PhysicalTopologyConfig) -> ResolvedPhysicalTopology {
            PhysicalTopologyEngine.resolve(
                localTopology: localTopo, peerTopology: peerTopo,
                localHostId: "MAC", localHostName: "Mac",
                peerHostId: "WIN", peerHostName: "Win",
                peerOnline: true, config: cfg, activeLocalPhysicalCount: 1
            )
        }

        // 14a) Direct implicit hard match ("hard:...")
        let hardRes = resolve(.empty)
        try topoExpectEqual(hardRes.monitors.count, 1)
        try topoExpectEqual(hardRes.monitors[0].merged, true)
        try topoExpectEqual(hardRes.monitors[0].isHardMatch, true)

        let splitHardCfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: hardRes.monitors[0].stableKey,
            in: .empty,
            resolved: hardRes,
            localHostId: "MAC",
            nowMs: 100
        ))
        try topoExpect(splitHardCfg.containsSplitPair("MAC|mac-h1", "WIN|win-h1"))
        try topoExpect(splitHardCfg.pendingSplitGroups.isEmpty)
        let afterSplitHard = resolve(splitHardCfg)
        try topoExpectEqual(afterSplitHard.monitors.count, 2)
        try topoExpect(afterSplitHard.monitors.allSatisfy { !$0.merged && $0.suspectGroup == 0 })

        // 14b) Materialized hard match ("grp:...") after port label edit still retains isHardMatch == true
        let matCfg = try topoUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: hardRes.monitors[0].stableKey,
            portId: hardRes.monitors[0].ports[0].portId,
            label: "DP 1",
            in: .empty,
            resolved: hardRes,
            localHostId: "MAC",
            nowMs: 200
        ))
        let matRes = resolve(matCfg)
        try topoExpectEqual(matRes.monitors.count, 1)
        try topoExpect(matRes.monitors[0].stableKey.hasPrefix("grp:"))
        try topoExpectEqual(matRes.monitors[0].isHardMatch, true)

        let splitMatCfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: matRes.monitors[0].stableKey,
            in: matCfg,
            resolved: matRes,
            localHostId: "MAC",
            nowMs: 300
        ))
        try topoExpect(splitMatCfg.containsSplitPair("MAC|mac-h1", "WIN|win-h1"))
        try topoExpect(splitMatCfg.pendingSplitGroups.isEmpty)
        let afterSplitMat = resolve(splitMatCfg)
        try topoExpectEqual(afterSplitMat.monitors.count, 2)
        try topoExpect(afterSplitMat.monitors.allSatisfy { !$0.merged })
    }

    // 15. SystemDisplayInfo native Retina pixel resolution defaults & distinct native vs logical sizes
    test("SystemDisplayInfo 原生像素分辨率：支持独立 Retina 物理像素且省略时兼容默认回退至逻辑宽高") {
        let defaultDisplay = SystemDisplayInfo(
            id: 1, name: "Standard 4K", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 2560, height: 1440, bounds: CGRect(x: 0, y: 0, width: 2560, height: 1440)
        )
        try topoExpectEqual(defaultDisplay.width, 2560)
        try topoExpectEqual(defaultDisplay.height, 1440)
        try topoExpectEqual(defaultDisplay.nativePixelWidth, 2560)
        try topoExpectEqual(defaultDisplay.nativePixelHeight, 1440)

        let retinaBuiltin = SystemDisplayInfo(
            id: 2, name: "Built-in Retina", isBuiltin: true, isActive: true, isOnline: true, isMain: true,
            width: 1512, height: 982, bounds: CGRect(x: 0, y: 0, width: 1512, height: 982),
            widthMm: 302, heightMm: 196,
            nativePixelWidth: 3024, nativePixelHeight: 1964
        )
        try topoExpectEqual(retinaBuiltin.width, 1512)
        try topoExpectEqual(retinaBuiltin.height, 982)
        try topoExpectEqual(retinaBuiltin.nativePixelWidth, 3024)
        try topoExpectEqual(retinaBuiltin.nativePixelHeight, 1964)
        try topoExpectEqual(retinaBuiltin.bounds, CGRect(x: 0, y: 0, width: 1512, height: 982))

        // Portrait Retina display (rotation already applied in native pixels)
        let portraitRetina = SystemDisplayInfo(
            id: 3, name: "Portrait 5K", isBuiltin: false, isActive: true, isOnline: true, isMain: false,
            width: 1440, height: 2560, rotationDegrees: 90,
            bounds: CGRect(x: 1512, y: 0, width: 1440, height: 2560),
            widthMm: 336, heightMm: 597,
            nativePixelWidth: 2880, nativePixelHeight: 5120
        )
        try topoExpectEqual(portraitRetina.nativePixelWidth, 2880)
        try topoExpectEqual(portraitRetina.nativePixelHeight, 5120)
        try topoExpectEqual(portraitRetina.isPortrait, true)

        // Inactive soft-disabled display preserving cached native pixel size while logical width/height are 0
        let cachedInactive = SystemDisplayInfo(
            id: 4, name: "Soft-Disabled 5K", isBuiltin: false, isActive: false, isOnline: true, isMain: false,
            width: 0, height: 0,
            nativePixelWidth: 5120, nativePixelHeight: 2880
        )
        try topoExpectEqual(cachedInactive.width, 0)
        try topoExpectEqual(cachedInactive.height, 0)
        try topoExpectEqual(cachedInactive.nativePixelWidth, 5120)
        try topoExpectEqual(cachedInactive.nativePixelHeight, 2880)
    }

    // 16. Session-level undoMergeId / lastMergedGroupId resolution semantics
    test("会话级 undoMergeId / lastMergedGroupId 解析语义：合并后返回非零句柄，拆分或消失后归零") {
        let macDisp = makeTopoDisplay(
            key: "mac-u1", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "dp"
        )
        let winDisp = makeTopoDisplay(
            key: "win-u1", pnpId: "XMI27B3", serialNumber: 0,
            manufactureWeek: 19, manufactureYear: 2025, transportFamily: "hdmi"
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

        let initial = resolve(.empty)
        var lastMergedGroupId: String? = nil
        var handles = [String: UInt32]()
        var nextHandle: UInt32 = 100
        func handleFor(_ key: String) -> UInt32 {
            if let existing = handles[key] { return existing }
            let allocated = nextHandle
            nextHandle += 1
            handles[key] = allocated
            return allocated
        }

        // Before merge -> undoMergeId == 0
        try topoExpectEqual(
            PhysicalTopologyEngine.resolveUndoMergeMonitorId(
                lastMergedGroupId: lastMergedGroupId, in: initial, monitorIdForStableKey: handleFor
            ),
            0
        )

        // After merge -> lastMergedGroupId set, undoMergeId resolves to merged monitor's nonzero handle
        let mergedCfg = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: 1, in: .empty, resolved: initial, localHostId: "MAC", nowMs: 100
        ))
        lastMergedGroupId = PhysicalTopologyEngine.newlyMergedGroupId(before: .empty, after: mergedCfg)
        try topoExpect(lastMergedGroupId != nil)

        let mergedRes = resolve(mergedCfg)
        let expectedHandle = handleFor(mergedRes.monitors[0].stableKey)
        try topoExpect(expectedHandle > 0)
        try topoExpectEqual(
            PhysicalTopologyEngine.resolveUndoMergeGroupId(lastMergedGroupId: lastMergedGroupId, in: mergedRes),
            lastMergedGroupId
        )
        try topoExpectEqual(
            PhysicalTopologyEngine.resolveUndoMergeMonitorId(
                lastMergedGroupId: lastMergedGroupId, in: mergedRes, monitorIdForStableKey: handleFor
            ),
            expectedHandle
        )

        // After split -> resolved monitors no longer contain that groupId -> both helpers return nil / 0
        let splitCfg = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
            monitorKey: mergedRes.monitors[0].stableKey,
            in: mergedCfg,
            resolved: mergedRes,
            localHostId: "MAC",
            nowMs: 200
        ))
        let splitRes = resolve(splitCfg)
        try topoExpectEqual(
            PhysicalTopologyEngine.resolveUndoMergeGroupId(lastMergedGroupId: lastMergedGroupId, in: splitRes),
            nil
        )
        try topoExpectEqual(
            PhysicalTopologyEngine.resolveUndoMergeMonitorId(
                lastMergedGroupId: lastMergedGroupId, in: splitRes, monitorIdForStableKey: handleFor
            ),
            0
        )
    }

    // 17. PeerDisplayDescriptor.refreshRateHz JSON round-trip, omission backward compatibility, and <= 0 normalization
    test("PeerDisplayDescriptor.refreshRateHz JSON 往返、旧端省略兼容与 <=0 归一化") {
        let withHz = makeTopoDisplay(key: "disp-hz", refreshRateHz: 160)
        try topoExpectEqual(withHz.refreshRateHz, 160)
        let encodedWithHz = try JSONEncoder().encode(withHz)
        let jsonStrWithHz = String(data: encodedWithHz, encoding: .utf8) ?? ""
        try topoExpect(jsonStrWithHz.contains("\"refreshRateHz\":160"), "encoded JSON must contain refreshRateHz when > 0")
        let decodedWithHz = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: encodedWithHz)
        try topoExpectEqual(decodedWithHz.refreshRateHz, 160)
        try topoExpectEqual(decodedWithHz, withHz)

        // init normalization for 0 and negative values + omitted on encode
        let zeroInit = makeTopoDisplay(key: "disp-zero", refreshRateHz: 0)
        let negInit = makeTopoDisplay(key: "disp-neg", refreshRateHz: -144)
        let nilInit = makeTopoDisplay(key: "disp-nil", refreshRateHz: nil)
        try topoExpectEqual(zeroInit.refreshRateHz, nil)
        try topoExpectEqual(negInit.refreshRateHz, nil)
        try topoExpectEqual(nilInit.refreshRateHz, nil)
        let encodedNil = try JSONEncoder().encode(nilInit)
        let jsonStrNil = String(data: encodedNil, encoding: .utf8) ?? ""
        try topoExpect(!jsonStrNil.contains("refreshRateHz"), "encoded JSON must omit refreshRateHz when nil")

        // Legacy JSON without refreshRateHz key
        let legacyJson = """
        {"displayKey":"old-peer-1","name":"Legacy","pnpId":"DELA1B2","serialNumber":0,
         "boundsX":0,"boundsY":0,"boundsW":1920,"boundsH":1080,"pixelWidth":1920,"pixelHeight":1080,
         "scaleFactor":1,"rotationDegrees":0,"orientedWidthMm":597,"orientedHeightMm":336,
         "isActive":true,"isBuiltin":false,"isPrimary":true,"isSmartMonitor":false,
         "supportsDdcInput":false,"anchoredVcp60":0}
        """.data(using: .utf8)!
        let decodedLegacy = try JSONDecoder().decode(PeerDisplayDescriptor.self, from: legacyJson)
        try topoExpectEqual(decodedLegacy.refreshRateHz, nil)

        // JSON with 0 or negative refreshRateHz normalizes to nil
        let zeroJson = """
        {"displayKey":"zero-hz","name":"ZeroHz","refreshRateHz":0}
        """.data(using: .utf8)!
        let negJson = """
        {"displayKey":"neg-hz","name":"NegHz","refreshRateHz":-60}
        """.data(using: .utf8)!
        try topoExpectEqual(try JSONDecoder().decode(PeerDisplayDescriptor.self, from: zeroJson).refreshRateHz, nil)
        try topoExpectEqual(try JSONDecoder().decode(PeerDisplayDescriptor.self, from: negJson).refreshRateHz, nil)
    }

    // 18. ResolvedPhysicalMonitor panel control fields (hz, localDisplayKey, off, offline, activeOnLocal) across all 7+ states
    test("ResolvedPhysicalMonitor 面板状态字段：覆盖全部 7 种主机/软断开/离线/待选状态与 hz 回退") {
        // State 1 & 2: Local standalone active + Local standalone soft-off
        let macActive = makeTopoDisplay(
            key: "MAC-ACTIVE-UUID", name: "Studio Display", pnpId: "APP1111",
            isActive: true, refreshRateHz: 120
        )
        let macSoftOff = makeTopoDisplay(
            key: "MAC-OFF-UUID", name: "Side Monitor", pnpId: "DEL2222",
            isActive: false, refreshRateHz: 60
        )
        // State 6 & 7: Remote-only monitor (tested online & offline)
        let winRemoteOnly = makeTopoDisplay(
            key: "WIN-REMOTE-1", name: "Gaming Monitor", pnpId: "AUS3333",
            isActive: true, refreshRateHz: 240
        )
        let winRemoteInactive = makeTopoDisplay(
            key: "WIN-REMOTE-2", name: "Sleeping Remote", pnpId: "AUS4444",
            isActive: false, refreshRateHz: nil
        )

        let standaloneOnline = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macActive, macSoftOff]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winRemoteOnly, winRemoteInactive]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 1
        )

        let mMacActive = try topoUnwrap(standaloneOnline.monitors.first(where: { $0.endpointKeys == ["MAC|MAC-ACTIVE-UUID"] }))
        try topoExpectEqual(mMacActive.hz, 120)
        try topoExpectEqual(mMacActive.localDisplayKey, "MAC-ACTIVE-UUID")
        try topoExpectEqual(mMacActive.off, false)
        try topoExpectEqual(mMacActive.offline, false)
        try topoExpectEqual(mMacActive.activeOnLocal, true)

        let mMacSoftOff = try topoUnwrap(standaloneOnline.monitors.first(where: { $0.endpointKeys == ["MAC|MAC-OFF-UUID"] }))
        try topoExpectEqual(mMacSoftOff.hz, 60)
        try topoExpectEqual(mMacSoftOff.localDisplayKey, "MAC-OFF-UUID")
        try topoExpectEqual(mMacSoftOff.off, true)
        try topoExpectEqual(mMacSoftOff.offline, false)
        try topoExpectEqual(mMacSoftOff.activeOnLocal, false)

        let mWinRemoteOnline = try topoUnwrap(standaloneOnline.monitors.first(where: { $0.endpointKeys == ["WIN|WIN-REMOTE-1"] }))
        try topoExpectEqual(mWinRemoteOnline.hz, 240)
        try topoExpectEqual(mWinRemoteOnline.localDisplayKey, nil)
        try topoExpectEqual(mWinRemoteOnline.off, false)
        try topoExpectEqual(mWinRemoteOnline.offline, false)
        try topoExpectEqual(mWinRemoteOnline.activeOnLocal, false)

        let mWinRemoteInactive = try topoUnwrap(standaloneOnline.monitors.first(where: { $0.endpointKeys == ["WIN|WIN-REMOTE-2"] }))
        try topoExpectEqual(mWinRemoteInactive.hz, 0)
        try topoExpectEqual(mWinRemoteInactive.localDisplayKey, nil)
        try topoExpectEqual(mWinRemoteInactive.off, false, "remote-only inactive display must not report local off=true")
        try topoExpectEqual(mWinRemoteInactive.offline, false)
        try topoExpectEqual(mWinRemoteInactive.activeOnLocal, false)

        // Remote-only when peerOnline == false -> offline: true, local standalone remains offline: false
        let standaloneOffline = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macActive]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [winRemoteOnly]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: false, config: .empty, activeLocalPhysicalCount: 1
        )
        let mLocalWithOfflinePeer = try topoUnwrap(standaloneOffline.monitors.first(where: { $0.endpointKeys == ["MAC|MAC-ACTIVE-UUID"] }))
        try topoExpectEqual(mLocalWithOfflinePeer.offline, false)
        let mWinRemoteOffline = try topoUnwrap(standaloneOffline.monitors.first(where: { $0.endpointKeys == ["WIN|WIN-REMOTE-1"] }))
        try topoExpectEqual(mWinRemoteOffline.localDisplayKey, nil)
        try topoExpectEqual(mWinRemoteOffline.off, false)
        try topoExpectEqual(mWinRemoteOffline.offline, true)
        try topoExpectEqual(mWinRemoteOffline.activeOnLocal, false)

        // Merged monitor helper config
        func makeMergedCfg(activePortId: String?) -> PhysicalTopologyConfig {
            PhysicalTopologyConfig(
                revision: 1,
                updatedAtMs: 1000,
                originHostId: "MAC",
                mergedGroups: [
                    PhysicalMergedGroup(
                        groupId: "grp-shared",
                        endpointKeys: ["MAC|MAC-SHARED-UUID", "WIN|WIN-SHARED-KEY"],
                        activePortId: activePortId,
                        ports: [
                            PhysicalPortEntry(portId: "port-mac", kind: "dp", label: "DP", hostId: "MAC", endpointKey: "MAC|MAC-SHARED-UUID", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "port-win", kind: "hdmi", label: "HDMI", hostId: "WIN", endpointKey: "WIN|WIN-SHARED-KEY", confirmed: true, detected: true),
                        ]
                    )
                ]
            )
        }

        // State 3: Merged active on local (rep has hz=144, peer has hz=160 -> rep wins)
        let mergedOnLocal = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "MAC-SHARED-UUID", isActive: true, refreshRateHz: 144)
            ]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [
                makeTopoDisplay(key: "WIN-SHARED-KEY", isActive: false, refreshRateHz: 160)
            ]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: makeMergedCfg(activePortId: "port-mac"), activeLocalPhysicalCount: 1
        )
        let mMergedLocal = try topoUnwrap(mergedOnLocal.monitors.first)
        try topoExpectEqual(mMergedLocal.hz, 144)
        try topoExpectEqual(mMergedLocal.localDisplayKey, "MAC-SHARED-UUID")
        try topoExpectEqual(mMergedLocal.off, false)
        try topoExpectEqual(mMergedLocal.offline, false)
        try topoExpectEqual(mMergedLocal.activeOnLocal, true)

        // State 4: Merged active on peer (local soft-off) + hz fallback when rep (peer) has nil Hz -> falls back to local's 160Hz
        let mergedOnPeer = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [
                makeTopoDisplay(key: "MAC-SHARED-UUID", isActive: false, refreshRateHz: 160)
            ]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "WIN-SHARED-KEY", isActive: true, refreshRateHz: nil)
            ]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: makeMergedCfg(activePortId: "port-win"), activeLocalPhysicalCount: 0
        )
        let mMergedPeer = try topoUnwrap(mergedOnPeer.monitors.first)
        try topoExpectEqual(mMergedPeer.hz, 160, "when representative endpoint has nil refreshRateHz, must fall back to another group endpoint with refreshRateHz > 0")
        try topoExpectEqual(mMergedPeer.localDisplayKey, "MAC-SHARED-UUID")
        try topoExpectEqual(mMergedPeer.off, false, "merged monitor active on peer must NOT report off=true even when local endpoint is soft-disconnected")
        try topoExpectEqual(mMergedPeer.offline, false)
        try topoExpectEqual(mMergedPeer.activeOnLocal, false)

        // State 5: Merged soft-off on both hosts (even when peer is offline, merged local endpoint keeps offline=false)
        let mergedBothOff = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 0, displays: [
                makeTopoDisplay(key: "MAC-SHARED-UUID", isActive: false, refreshRateHz: nil)
            ]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 0, displays: [
                makeTopoDisplay(key: "WIN-SHARED-KEY", isActive: false, refreshRateHz: nil)
            ]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: false, config: makeMergedCfg(activePortId: nil), activeLocalPhysicalCount: 0
        )
        let mMergedBothOff = try topoUnwrap(mergedBothOff.monitors.first)
        try topoExpectEqual(mMergedBothOff.hz, 0)
        try topoExpectEqual(mMergedBothOff.localDisplayKey, "MAC-SHARED-UUID")
        try topoExpectEqual(mMergedBothOff.off, true)
        try topoExpectEqual(mMergedBothOff.offline, false)
        try topoExpectEqual(mMergedBothOff.activeOnLocal, false)

        // Dual-active with needsActiveChoice == true -> activeOnLocal == true (local endpoint is active)
        let mergedDualNeedsChoice = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "MAC-SHARED-UUID", isActive: true, refreshRateHz: 144)
            ]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "WIN-SHARED-KEY", isActive: true, refreshRateHz: 144)
            ]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: makeMergedCfg(activePortId: nil), activeLocalPhysicalCount: 1
        )
        let mDualChoice = try topoUnwrap(mergedDualNeedsChoice.monitors.first)
        try topoExpectEqual(mDualChoice.needsActiveChoice, true)
        try topoExpectEqual(mDualChoice.off, false)
        try topoExpectEqual(mDualChoice.offline, false)
        try topoExpectEqual(mDualChoice.activeOnLocal, true)

        // Dual-active with explicit activePortId == "port-win" -> activeOnLocal == false
        let mergedDualPeerChosen = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: "MAC", hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "MAC-SHARED-UUID", isActive: true, refreshRateHz: 144)
            ]),
            peerTopology: PeerHostTopology(hostId: "WIN", hostName: "Win", os: "windows", activeDisplayCount: 1, displays: [
                makeTopoDisplay(key: "WIN-SHARED-KEY", isActive: true, refreshRateHz: 144)
            ]),
            localHostId: "MAC", localHostName: "Mac",
            peerHostId: "WIN", peerHostName: "Win",
            peerOnline: true, config: makeMergedCfg(activePortId: "port-win"), activeLocalPhysicalCount: 1
        )
        let mDualPeer = try topoUnwrap(mergedDualPeerChosen.monitors.first)
        try topoExpectEqual(mDualPeer.needsActiveChoice, false)
        try topoExpectEqual(mDualPeer.off, false)
        try topoExpectEqual(mDualPeer.offline, false)
        try topoExpectEqual(mDualPeer.activeOnLocal, false)
    }

    // 19. Hardware switch port mapper (Tier 1 Smart Monitor + Tier 2 DDC VCP 0x60)
    test("PhysicalTopologyHardwareSwitchMapper：智能屏与 DDC 端口映射覆盖 HDMI1/HDMI2/DP/USB-C 与本机锚定优先") {
        // Tier 1 Smart Monitor
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(portKind: "dp", label: "DP"),
            .dp
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(portKind: "hdmi", label: "HDMI 1"),
            .hdmi1
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(portKind: "hdmi", label: "HDMI 2"),
            .hdmi2
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                portKind: "usbc",
                label: "USB-C",
                supportedSourceIds: Set([29, 23, 24, 30])
            ),
            .usbc
        )
        // Generic "HDMI" label uses learned localPortSourceId / peerPortSourceIds to disambiguate HDMI 1 vs HDMI 2
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                portKind: "hdmi",
                label: "HDMI",
                supportedSourceIds: Set([29, 23, 24]),
                localPortSourceId: InputSource.hdmi2.sourceId,
                targetIsLocal: true
            ),
            .hdmi2
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveSmartInputSource(
                portKind: "hdmi",
                label: "HDMI",
                supportedSourceIds: Set([29, 23, 24]),
                localPortSourceId: InputSource.hdmi1.sourceId,
                targetIsLocal: false
            ),
            .hdmi2
        )

        // Tier 2 DDC VCP 0x60 & custom options
        let options: [DdcInputSourceOption] = [
            DdcInputSourceOption(code: 0x0F, label: "DP 1", isAnchoredLocal: true, isCustom: false),
            DdcInputSourceOption(code: 0x11, label: "HDMI 1", isAnchoredLocal: false, isCustom: false),
            DdcInputSourceOption(code: 0x12, label: "HDMI 2", isAnchoredLocal: false, isCustom: false),
            DdcInputSourceOption(code: 0x1B, label: "USB-C", isAnchoredLocal: false, isCustom: false),
        ]
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveDdcInputSpec(
                portKind: "hdmi",
                label: "HDMI 2",
                availableOptions: options,
                targetIsLocal: false
            )?.value,
            0x12
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveDdcInputSpec(
                portKind: "dp",
                label: "DP",
                availableOptions: options,
                targetIsLocal: true,
                anchoredLocalCode: 0x0F
            )?.value,
            0x0F
        )
        try topoExpectEqual(
            PhysicalTopologyHardwareSwitchMapper.resolveDdcInputSpec(
                portKind: "usbc",
                label: "USB-C",
                availableOptions: [],
                targetIsLocal: false
            )?.value,
            0x1B
        )
    }

    // 20. Signal-switch no longer returns .protected on single-screen; atomic revision-bumped rollback still works for DDC relay failures
    test("PhysicalTopologyEngine 切源永不触发 .protected 拦截，且失败回滚保持递增 revision 防 0x11 乒乓") {
        // 1. Hardware switched (Tier 1 BLE/ADB or Tier 2 DDC/Relay) + single-screen anti-headless -> .applied (skip OS disable, do NOT rollback)
        try topoExpectEqual(
            PhysicalTopologyEngine.evaluateActivationOutcome(
                hardwareSwitched: true,
                blockedByAntiHeadless: true,
                isLocalInitiated: true
            ),
            .applied
        )
        // 2. Signal source switch NEVER returns .protected even if blockedByAntiHeadless is true (0-screen CGS disable silently skipped)
        try topoExpectEqual(
            PhysicalTopologyEngine.evaluateActivationOutcome(
                hardwareSwitched: false,
                blockedByAntiHeadless: true,
                isLocalInitiated: true
            ),
            .applied
        )
        // 3. Peer initiated + anti-headless -> .applied (skip without error)
        try topoExpectEqual(
            PhysicalTopologyEngine.evaluateActivationOutcome(
                hardwareSwitched: false,
                blockedByAntiHeadless: true,
                isLocalInitiated: false
            ),
            .applied
        )
        // 4. Atomic rollback config preserves previous activePortId, strictly beats failed revision in LWW, and prevents 0x11 ping-pong
        let prev = PhysicalTopologyConfig(
            revision: 4,
            updatedAtMs: 10_000,
            originHostId: "MAC",
            mergedGroups: [
                PhysicalMergedGroup(
                    groupId: "grp-1",
                    endpointKeys: ["MAC|MAC-1", "WIN|WIN-1"],
                    activePortId: "port-mac",
                    ports: [
                        PhysicalPortEntry(portId: "port-mac", kind: "dp", label: "DP", hostId: "MAC", endpointKey: "MAC|MAC-1", confirmed: true, detected: true),
                        PhysicalPortEntry(portId: "port-win", kind: "hdmi", label: "HDMI 1", hostId: "WIN", endpointKey: "WIN|WIN-1", confirmed: true, detected: true),
                    ]
                )
            ]
        )
        var failed = prev
        failed.revision = 5
        failed.updatedAtMs = 11_000
        failed.mergedGroups[0].activePortId = "port-win"

        let rolledBack = PhysicalTopologyEngine.rollbackFailedActivation(
            previous: prev,
            failed: failed,
            localHostId: "MAC",
            nowMs: 11_005
        )
        try topoExpectEqual(rolledBack.mergedGroups[0].activePortId, "port-mac")
        try topoExpectEqual(rolledBack.revision, 6)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: rolledBack, over: failed), true)
        try topoExpectEqual(PhysicalTopologyConfig.shouldAccept(incoming: failed, over: rolledBack), false)
        // Advancing lastReconciledTopologyRevision to rolledBack.revision prevents stale failed rev=5 from re-triggering reconcile
        let lastReconciledRev = rolledBack.revision
        try topoExpect(failed.revision < lastReconciledRev, "stale failed revision must stay below lastReconciledTopologyRevision")
    }

    // 21. stripOsDuplicateOrdinalSuffix boundary cases
    test("stripOsDuplicateOrdinalSuffix 边界用例：仅剥离有效 OS 重复序号，保留年份/接口/无效序号") {
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Mi Monitor (2)"), "Mi Monitor")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Mi Monitor (1)"), "Mi Monitor")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("  Mi Monitor (12)  "), "Mi Monitor")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("竖屏 (2)"), "竖屏")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Redmi (2025)"), "Redmi (2025)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Monitor (HDMI)"), "Monitor (HDMI)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix(" (2)"), "(2)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Mi Monitor (0)"), "Mi Monitor (0)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Mi Monitor (01)"), "Mi Monitor (01)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("Mi Monitor(2)"), "Mi Monitor(2)")
        try topoExpectEqual(PhysicalTopologyEngine.stripOsDuplicateOrdinalSuffix("主副屏"), "主副屏")
    }

    // 22. Dual-host real-world topology canonical naming & deterministic numbering invariance across hosts & port switches
    test("跨端规范命名与确定性编号：双同型号 grp-193027ed/grp-38886189 在 Mac/Win 视角与切源前后编号 (1)/(2) 绝对稳定") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-MPC"

        func makeScene(
            landscapeActiveOnMac: Bool,
            portraitActiveOnMac: Bool
        ) -> (macTopo: PeerHostTopology, winTopo: PeerHostTopology, cfg: PhysicalTopologyConfig) {
            let macLandscape = makeTopoDisplay(
                key: "MAC-UUID-LAND",
                name: "Mi Monitor (2)",
                pnpId: "XMI27B3",
                serialNumber: 0,
                boundsW: 2560, boundsH: 1440,
                pixelWidth: 3840, pixelHeight: 2160,
                rotationDegrees: 0,
                widthMm: 597, heightMm: 336,
                isActive: landscapeActiveOnMac,
                manufactureWeek: 45, manufactureYear: 2025,
                transportFamily: "hdmi"
            )
            let macPortrait = makeTopoDisplay(
                key: "MAC-UUID-PORT",
                name: "Mi Monitor (1)",
                pnpId: "XMI27B3",
                serialNumber: 0,
                boundsW: 1440, boundsH: 2560,
                pixelWidth: 2160, pixelHeight: 3840,
                rotationDegrees: 90,
                widthMm: 336, heightMm: 597,
                isActive: portraitActiveOnMac,
                manufactureWeek: 19, manufactureYear: 2025,
                transportFamily: "dp"
            )
            let winLandscape = makeTopoDisplay(
                key: "WIN-DISP-LAND",
                name: "Mi Monitor",
                pnpId: "XMI27B3",
                serialNumber: 0,
                boundsW: 2560, boundsH: 1440,
                pixelWidth: 3840, pixelHeight: 2160,
                rotationDegrees: 0,
                widthMm: 597, heightMm: 336,
                isActive: !landscapeActiveOnMac,
                manufactureWeek: 45, manufactureYear: 2025,
                transportFamily: "dp"
            )
            let winPortrait = makeTopoDisplay(
                key: "WIN-DISP-PORT",
                name: "Mi Monitor",
                pnpId: "XMI27B3",
                serialNumber: 0,
                boundsW: 1440, boundsH: 2560,
                pixelWidth: 2160, pixelHeight: 3840,
                rotationDegrees: 90,
                widthMm: 336, heightMm: 597,
                isActive: !portraitActiveOnMac,
                manufactureWeek: 19, manufactureYear: 2025,
                transportFamily: "hdmi"
            )
            let cfg = PhysicalTopologyConfig(
                revision: 5,
                updatedAtMs: 20_000,
                originHostId: macHost,
                mergedGroups: [
                    PhysicalMergedGroup(
                        groupId: "grp-193027ed",
                        endpointKeys: ["\(macHost)|MAC-UUID-LAND", "\(winHost)|WIN-DISP-LAND"],
                        activePortId: landscapeActiveOnMac ? "p-land-mac" : "p-land-win",
                        ports: [
                            PhysicalPortEntry(portId: "p-land-mac", kind: "hdmi", label: "HDMI 1", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-LAND", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-land-win", kind: "dp", label: "DP", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-LAND", confirmed: true, detected: true),
                        ]
                    ),
                    PhysicalMergedGroup(
                        groupId: "grp-38886189",
                        endpointKeys: ["\(macHost)|MAC-UUID-PORT", "\(winHost)|WIN-DISP-PORT"],
                        activePortId: portraitActiveOnMac ? "p-port-mac" : "p-port-win",
                        ports: [
                            PhysicalPortEntry(portId: "p-port-mac", kind: "dp", label: "DP", hostId: macHost, endpointKey: "\(macHost)|MAC-UUID-PORT", confirmed: true, detected: true),
                            PhysicalPortEntry(portId: "p-port-win", kind: "hdmi", label: "HDMI 1", hostId: winHost, endpointKey: "\(winHost)|WIN-DISP-PORT", confirmed: true, detected: true),
                        ]
                    ),
                ]
            )
            return (
                PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 1, displays: [macLandscape, macPortrait]),
                PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winLandscape, winPortrait]),
                cfg
            )
        }

        // Before switch: landscape on Mac, portrait on Win
        let before = makeScene(landscapeActiveOnMac: true, portraitActiveOnMac: false)
        let macViewBefore = PhysicalTopologyEngine.resolve(
            localTopology: before.macTopo, peerTopology: before.winTopo,
            localHostId: macHost, localHostName: "Mac",
            peerHostId: winHost, peerHostName: "mpc", peerOs: "windows",
            peerOnline: true, config: before.cfg, activeLocalPhysicalCount: 1
        )
        let winViewBefore = PhysicalTopologyEngine.resolve(
            localTopology: before.winTopo, peerTopology: before.macTopo,
            localHostId: winHost, localHostName: "mpc",
            peerHostId: macHost, peerHostName: "Mac", peerOs: "macos",
            peerOnline: true, config: before.cfg, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(macViewBefore.monitors.first(where: { $0.stableKey == "grp:grp-193027ed" })?.name, "Mi Monitor (1)")
        try topoExpectEqual(macViewBefore.monitors.first(where: { $0.stableKey == "grp:grp-38886189" })?.name, "Mi Monitor (2)")
        try topoExpectEqual(winViewBefore.monitors.first(where: { $0.stableKey == "grp:grp-193027ed" })?.name, "Mi Monitor (1)")
        try topoExpectEqual(winViewBefore.monitors.first(where: { $0.stableKey == "grp:grp-38886189" })?.name, "Mi Monitor (2)")

        // After switch: flip activePortId on both monitors -> zero drift on both hosts
        let after = makeScene(landscapeActiveOnMac: false, portraitActiveOnMac: true)
        let macViewAfter = PhysicalTopologyEngine.resolve(
            localTopology: after.macTopo, peerTopology: after.winTopo,
            localHostId: macHost, localHostName: "Mac",
            peerHostId: winHost, peerHostName: "mpc", peerOs: "windows",
            peerOnline: true, config: after.cfg, activeLocalPhysicalCount: 1
        )
        let winViewAfter = PhysicalTopologyEngine.resolve(
            localTopology: after.winTopo, peerTopology: after.macTopo,
            localHostId: winHost, localHostName: "mpc",
            peerHostId: macHost, peerHostName: "Mac", peerOs: "macos",
            peerOnline: true, config: after.cfg, activeLocalPhysicalCount: 1
        )
        try topoExpectEqual(macViewAfter.monitors.first(where: { $0.stableKey == "grp:grp-193027ed" })?.name, "Mi Monitor (1)")
        try topoExpectEqual(macViewAfter.monitors.first(where: { $0.stableKey == "grp:grp-38886189" })?.name, "Mi Monitor (2)")
        try topoExpectEqual(winViewAfter.monitors.first(where: { $0.stableKey == "grp:grp-193027ed" })?.name, "Mi Monitor (1)")
        try topoExpectEqual(winViewAfter.monitors.first(where: { $0.stableKey == "grp:grp-38886189" })?.name, "Mi Monitor (2)")
    }

    // 23. Single merged monitor strips OS ordinal suffix; standalone custom name stays untouched
    test("单台合并屏剥离孤立 OS 序号后缀，独立未合并用户自定义名保持原样") {
        let macHost = "MAC-HOST"
        let winHost = "WIN-MPC"
        let macSingleMerged = makeTopoDisplay(key: "mac-m1", name: "Mi Monitor (2)", pnpId: "XMI27B3", serialNumber: 1234, transportFamily: "dp")
        let winSingleMerged = makeTopoDisplay(key: "win-m1", name: "Mi Monitor (2)", pnpId: "XMI27B3", serialNumber: 1234, transportFamily: "hdmi")
        let macCustomStandalone = makeTopoDisplay(key: "mac-custom", name: "主副屏", pnpId: "DEL1234", serialNumber: 5678, transportFamily: "usbc")
        let macOrphanOrdinal = makeTopoDisplay(key: "mac-orphan", name: "Studio (2)", pnpId: "APP9999", serialNumber: 0, transportFamily: "usbc")

        let resolved = PhysicalTopologyEngine.resolve(
            localTopology: PeerHostTopology(hostId: macHost, hostName: "Mac", os: "macos", activeDisplayCount: 3, displays: [macSingleMerged, macCustomStandalone, macOrphanOrdinal]),
            peerTopology: PeerHostTopology(hostId: winHost, hostName: "mpc", os: "windows", activeDisplayCount: 1, displays: [winSingleMerged]),
            localHostId: macHost, localHostName: "Mac",
            peerHostId: winHost, peerHostName: "mpc",
            peerOnline: true, config: .empty, activeLocalPhysicalCount: 3
        )
        let mergedMon = try topoUnwrap(resolved.monitors.first(where: \.merged))
        try topoExpectEqual(mergedMon.name, "Mi Monitor", "single merged monitor must strip redundant (2) suffix")

        let customMon = try topoUnwrap(resolved.monitors.first(where: { $0.endpointKeys == ["\(macHost)|mac-custom"] }))
        try topoExpectEqual(customMon.name, "主副屏", "standalone custom monitor name must remain untouched")

        let orphanMon = try topoUnwrap(resolved.monitors.first(where: { $0.endpointKeys == ["\(macHost)|mac-orphan"] }))
        try topoExpectEqual(orphanMon.name, "Studio", "standalone orphan OS duplicate suffix must be cleaned")
    }

    func identifyHost(_ id: String, _ displays: [PeerDisplayDescriptor]) -> PeerHostTopology {
        var host = PeerHostTopology(
            hostId: id, hostName: id, os: id == "mac" ? "macos" : "windows",
            activeDisplayCount: displays.filter(\.isActive).count, displays: displays
        )
        host.supportsDisplayIdentify = true
        return host
    }
    func identifyTopology(
        _ local: PeerHostTopology, _ peer: PeerHostTopology, config: PhysicalTopologyConfig = .empty
    ) -> ResolvedPhysicalTopology {
        PhysicalTopologyEngine.resolve(
            localTopology: local, peerTopology: peer, localHostId: local.hostId, localHostName: local.hostName,
            peerHostId: peer.hostId, peerHostName: peer.hostName, peerOs: peer.os, peerOnline: true,
            config: config, activeLocalPhysicalCount: local.activeDisplayCount
        )
    }

    // Two identical panels. Each host drives one via HDMI and loses sight of its other DP endpoint.
    func panel(_ key: String, _ transport: String) -> PeerDisplayDescriptor {
        makeTopoDisplay(key: key, isActive: transport == "hdmi", manufactureWeek: 19, manufactureYear: 2025,
                        transportFamily: transport, anchoredVcp60: transport == "hdmi" ? 0x11 : 0x0F)
    }
    let macHDMI = identifyHost("mac", [panel("a", "hdmi")])
    let winHDMI = identifyHost("win", [panel("b", "hdmi")])
    let macBoth = identifyHost("mac", macHDMI.displays + [panel("b", "dp")])
    let winBoth = identifyHost("win", winHDMI.displays + [panel("a", "dp")])

    func splitPanels() throws -> PhysicalTopologyConfig {
        var config = PhysicalTopologyConfig.empty
        for key in ["a", "b"] {
            let full = identifyTopology(macBoth, winBoth, config: config)
            let id = try topoUnwrap(full.monitors.first { $0.endpointKeys == ["mac|\(key)"] }?.suspectGroup)
            config = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
                suspectGroupId: id, in: config, resolved: full, localHostId: "mac", nowMs: 10))
            let i = try topoUnwrap(config.mergedGroups.firstIndex { $0.endpointKeys.contains("mac|\(key)") })
            config.mergedGroups[i].groupId = "grp-\(key)"
            config.mergedGroups[i].sharedName = "RedMi \(key)"
            config.mergedGroups[i].sharedNameUpdatedAtMs = 20
            let oldInput = try topoUnwrap(config.mergedGroups[i].ports.first { $0.kind == "dp" })
            config.mergedGroups[i].activePortId = oldInput.portId
        }
        for key in ["a", "b"] {
            let partial = identifyTopology(macHDMI, winHDMI, config: config)
            let target = try topoUnwrap(partial.monitors.first { $0.endpointKeys.contains("mac|\(key)") })
            try topoExpectEqual(Set(target.endpointKeys), ["mac|\(key)", "win|\(key)"])
            let previous = config
            config = try topoUnwrap(PhysicalTopologyEngine.splitGroup(
                monitorKey: target.stableKey, in: config, resolved: partial, localHostId: "mac", nowMs: 30))
            try topoExpectEqual(config.mergedGroups, previous.mergedGroups.filter { $0.groupId != target.groupId })
            try topoExpect(PhysicalTopologyEngine.changedActivePortGroups(from: previous, to: config).isEmpty)
        }
        return config
    }

    test("双机同型号屏拆分后只上报 HDMI，重启仍可分别确认，不能重放历史 DP 切源") {
        let legacy = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: Data(#"{"revision":2}"#.utf8))
        try topoExpect(legacy.pendingSplitGroups.isEmpty)
        let split = try splitPanels()
        let wire = try JSONEncoder().encode(split)
        let config = try JSONDecoder().decode(PhysicalTopologyConfig.self, from: wire)
        try topoExpectEqual(config, split)
        try topoExpect(config.mergedGroups.isEmpty && config.splitPairs.isEmpty)
        try topoExpectEqual(config.pendingSplitGroups.count, 2)
        try topoExpect(config.pendingSplitGroups.allSatisfy { $0.activePortId == nil })
        try topoExpectEqual(config.standaloneOverrides.count, 4)
        for entry in config.standaloneOverrides {
            try topoExpectEqual(entry.ports.compactMap(\.endpointKey), [entry.endpointKey])
            try topoExpect(entry.ports.count == 1 && entry.ports[0].detected)
        }
        let rows = identifyTopology(macHDMI, winHDMI, config: config)
        try topoExpectEqual(rows.suspectCount, 2)
        try topoExpectEqual(rows.monitors.count, 2)
        for row in rows.monitors {
            try topoExpect(!row.merged && row.suspectGroup >= 0x40000000)
            try topoExpect(row.suspectHint.contains("DP") && row.suspectHint.contains("当前未上报"))
            try topoExpectEqual(row.ports.map(\.kind), ["hdmi"])
            try topoExpectEqual(row.ports.compactMap(\.endpointKey), row.endpointKeys)
        }
        let a = try topoUnwrap(rows.monitors.first { $0.endpointKeys == ["mac|a"] })
        let b = try topoUnwrap(rows.monitors.first { $0.endpointKeys == ["win|b"] })
        try topoExpect(a.suspectGroup != b.suspectGroup)
        try topoExpect(PhysicalTopologyEngine.mergeMonitors(
            monitorKeyA: a.stableKey, monitorKeyB: b.stableKey, in: config, resolved: rows,
            localHostId: "mac", nowMs: 35) == nil)
        try topoExpect(!DisplayIdentifyRouting.participates(b, hostId: "mac"))
        let old = try topoUnwrap(config.pendingSplitGroups.first { $0.endpointKeys.contains("mac|a") })
        let merged = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: a.suspectGroup, in: config, resolved: rows, localHostId: "mac", nowMs: 40))
        let group = try topoUnwrap(merged.mergedGroups.first)
        try topoExpect(group.groupId != old.groupId && group.activePortId == nil)
        try topoExpectEqual(Set(group.endpointKeys), ["mac|a", "win|a"])
        try topoExpectEqual(group.sharedName, "RedMi a")
        try topoExpectEqual(group.sharedNameUpdatedAtMs, 20)
        try topoExpectEqual(Set(group.ports.map(\.label)), ["HDMI 1", "DP 1"])
        try topoExpect(PhysicalTopologyEngine.changedActivePortGroups(from: config, to: merged).isEmpty)
        try topoExpectEqual(merged.pendingSplitGroups.count, 1)
        try topoExpectEqual(Set(merged.standaloneOverrides.map(\.endpointKey)), ["mac|b", "win|b"])
        try topoExpect(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: a.suspectGroup, in: merged, resolved: rows, localHostId: "mac", nowMs: 41) == nil)
        let reverse = identifyTopology(winHDMI, macHDMI, config: merged)
        try topoExpectEqual(reverse.suspectCount, 1)
        try topoExpectEqual(reverse.monitors.first { !$0.merged }?.suspectGroup, b.suspectGroup)
        let separate = try topoUnwrap(PhysicalTopologyEngine.separateSuspectGroup(
            suspectGroupId: b.suspectGroup, in: merged, resolved: reverse, localHostId: "win", nowMs: 50))
        try topoExpect(separate.pendingSplitGroups.isEmpty)
        try topoExpectEqual(separate.splitPairs, [PhysicalTopologyConfig.canonicalSplitPairKey("mac|b", "win|b")])
        try topoExpectEqual(separate.mergedGroups, [group])
        try topoExpectEqual(identifyTopology(macBoth, winBoth, config: separate).suspectCount, 0)
    }

    test("拆分候选依赖准确端点，缺席时不生成幽灵屏，端点恢复时不串组") {
        let config = try splitPanels()
        let none = identifyTopology(identifyHost("mac", []), identifyHost("win", []), config: config)
        try topoExpect(none.monitors.isEmpty && none.suspectCount == 0)
        let returned = identifyTopology(macBoth, winBoth, config: config)
        try topoExpectEqual(returned.suspectCount, 2)
        try topoExpectEqual(returned.monitors.count, 4)
        for key in ["a", "b"] {
            let local = try topoUnwrap(returned.monitors.first { $0.endpointKeys == ["mac|\(key)"] })
            let peer = try topoUnwrap(returned.monitors.first { $0.endpointKeys == ["win|\(key)"] })
            try topoExpect(local.suspectGroup >= 0x40000000 && local.suspectGroup == peer.suspectGroup)
            try topoExpect(!local.suspectHint.contains("当前未上报"))
            let restored = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
                suspectGroupId: local.suspectGroup, in: config, resolved: returned, localHostId: "mac", nowMs: 45))
            try topoExpect(PhysicalTopologyEngine.changedActivePortGroups(from: config, to: restored).isEmpty)
        }
        let other = identifyHost("other", [panel("b", "hdmi")])
        try topoExpectEqual(identifyTopology(macHDMI, other, config: config).suspectCount, 0)
        let newDP = identifyHost("win", [panel("new", "dp")])
        let unrelated = identifyTopology(macHDMI, newDP, config: config)
        try topoExpectEqual(unrelated.monitors.first { $0.endpointKeys == ["win|new"] }?.suspectGroup, 0)
        try topoExpectEqual(unrelated.suspectCount, 1)
        let changed = try topoUnwrap(PhysicalTopologyEngine.mergeMonitors(
            monitorKeyA: "ep:mac|a", monitorKeyB: "ep:win|new", in: config,
            resolved: unrelated, localHostId: "mac", nowMs: 60))
        try topoExpectEqual(changed.pendingSplitGroups.map(\.groupId), ["grp-b"])
        try topoExpect(changed.mergedGroups.first?.sharedName == nil)
        try topoExpectEqual(config.pendingSplitGroups.first?.ports.count, 2)
        var invalid = config
        invalid.pendingSplitGroups[0].ports[0].hostId = "other"
        try topoExpectEqual(identifyTopology(macHDMI, winHDMI, config: invalid).suspectCount, 1)
        var conflict = config
        var duplicate = config.pendingSplitGroups[0]
        duplicate.groupId += "-duplicate"
        conflict.pendingSplitGroups.append(duplicate)
        try topoExpectEqual(identifyTopology(macHDMI, winHDMI, config: conflict).suspectCount, 1)
    }

    test("拆分后接口改名可跨离线保留，改接或解绑仅取消对应的旧配对") {
        let cfg = try splitPanels()
        let full = identifyTopology(macBoth, winBoth, config: cfg)
        let dp = try topoUnwrap(full.monitors.first { $0.endpointKeys == ["win|a"] })
        let id = try topoUnwrap(dp.ports.first?.portId)
        let renamed = try topoUnwrap(PhysicalTopologyEngine.setPortLabel(
            monitorKey: dp.stableKey, portId: id, label: "DP-A", in: cfg, resolved: full,
            localHostId: "mac", nowMs: 60))
        let partial = identifyTopology(macHDMI, winHDMI, config: renamed)
        let row = try topoUnwrap(partial.monitors.first { $0.endpointKeys == ["mac|a"] })
        try topoExpect(row.suspectHint.contains("DP-A"))
        let merged = try topoUnwrap(PhysicalTopologyEngine.mergeSuspectGroup(
            suspectGroupId: row.suspectGroup, in: renamed, resolved: partial, localHostId: "mac", nowMs: 61))
        try topoExpect(merged.mergedGroups[0].ports.contains { $0.portId == id && $0.label == "DP-A" })
        for host in [UInt32(1), PhysicalTopologyEngine.unwireHostValue] {
            let edited = try topoUnwrap(PhysicalTopologyEngine.wirePort(
                monitorKey: dp.stableKey, portId: id, targetHostUiId: host, in: cfg,
                resolved: full, localHostId: "mac", nowMs: 62))
            try topoExpectEqual(edited.pendingSplitGroups.map(\.groupId), ["grp-b"])
            try topoExpectEqual(identifyTopology(macHDMI, winHDMI, config: edited).suspectCount, 1)
        }
    }

    test("拆分历史不生成新标识、不携带活跃输入、不把缺席内置屏当作外接屏") {
        let config = try splitPanels()
        let data = try JSONEncoder().encode(config)
        var obj = try topoUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
        var records = try topoUnwrap(obj["pendingSplitGroups"] as? [[String: Any]])
        records[0].removeValue(forKey: "groupId")
        records[1]["activePortId"] = "stale"
        obj["pendingSplitGroups"] = records
        let decoded = try JSONDecoder().decode(PhysicalTopologyConfig.self,
                                               from: JSONSerialization.data(withJSONObject: obj))
        try topoExpectEqual(decoded.pendingSplitGroups.map(\.groupId), ["grp-b"])
        try topoExpect(decoded.pendingSplitGroups[0].activePortId == nil)

        var invalid = config
        var group = invalid.pendingSplitGroups[0]
        let index = try topoUnwrap(group.endpointKeys.firstIndex(of: "win|a"))
        group.endpointKeys[index] = "win|builtin"
        group.ports[index].endpointKey = "win|builtin"
        invalid.pendingSplitGroups[0] = group
        try topoExpectEqual(identifyTopology(macHDMI, winHDMI, config: invalid).suspectCount, 1)
    }

    test("DisplayIdentify 0x18 与 TopologyHello 能力协商兼容旧端") {
        try topoExpectEqual(PeerMessageType.displayIdentify.rawValue, 0x18)
        let host = identifyHost("win", [makeTopoDisplay(key: "win-a", serialNumber: 42)])
        let encoded = try JSONEncoder().encode(host)
        try topoExpectEqual(try JSONDecoder().decode(PeerHostTopology.self, from: encoded), host)
        let source = identifyHost("mac", [makeTopoDisplay(key: "mac-a", serialNumber: 42)])
        let monitor = try topoUnwrap(identifyTopology(source, host).monitors.first)
        for value in [nil, false, 1, "true"] as [Any?] {
            var json = try topoUnwrap(try JSONSerialization.jsonObject(with: encoded) as? [String: Any])
            json["supportsDisplayIdentify"] = value
            let peer = try JSONDecoder().decode(PeerHostTopology.self, from: JSONSerialization.data(withJSONObject: json))
            try topoExpect(peer.supportsDisplayIdentify != true)
            try topoExpect(DisplayIdentifyRouting.outgoing([(monitor, 1, "外接")], senderHostId: "mac", receiver: peer) == nil)
        }
        let wire = Data(#"{"targets":[{"displayKey":"win-a","number":2,"name":"左侧外接屏"}]}"#.utf8)
        let request = try topoUnwrap(PeerDisplayIdentifyRequest.decode(wire))
        try topoExpectEqual(request.targets, [PeerDisplayIdentifyTarget(displayKey: "win-a", number: 2, name: "左侧外接屏")])
        try topoExpectEqual(PeerDisplayIdentifyRequest.decode(try JSONEncoder().encode(request)), request)
    }

    test("DisplayIdentify 严格校验 UTF-8 长度、数量、字段类型及唯一性") {
        let boundary = (1...32).map {
            PeerDisplayIdentifyTarget(
                displayKey: String(repeating: "a", count: 512 - String($0).count) + String($0),
                number: $0, name: String(repeating: "屏", count: 85) + "X"
            )
        }
        let valid = try topoUnwrap(PeerDisplayIdentifyRequest(targets: boundary))
        try topoExpectEqual(PeerDisplayIdentifyRequest.decode(try JSONEncoder().encode(valid)), valid)
        let first = boundary[0]
        for rows: [PeerDisplayIdentifyTarget] in [
            [], boundary + [first], [first, .init(displayKey: "other", number: 1, name: "B")],
            [first, .init(displayKey: first.displayKey, number: 2, name: "A")],
            [.init(displayKey: first.displayKey + "b", number: 1, name: "A")],
            [.init(displayKey: "a", number: 1, name: first.name + "b")],
            [.init(displayKey: "", number: 1, name: "A")], [.init(displayKey: "a", number: 1, name: "")],
            [.init(displayKey: "a\n", number: 1, name: "A")], [.init(displayKey: "a", number: 1, name: "A\u{85}")],
            [.init(displayKey: "a", number: 1, name: "A\u{2028}")]
        ] {
            try topoExpect(PeerDisplayIdentifyRequest.decode(try JSONEncoder().encode(["targets": rows])) == nil)
        }
        for value in ["0", "33", "true", "1.0", "1e0", "\"2\"", "null"] {
            let wire = #"{"targets":[{"displayKey":"d","number":\#(value),"name":"A"}]}"#
            try topoExpect(PeerDisplayIdentifyRequest.decode(Data(wire.utf8)) == nil, "accepted \(value)")
        }
        let extra = #"{"targets":[{"displayKey":"d","number":1,"name":"A","switch":true}]}"#
        try topoExpect(PeerDisplayIdentifyRequest.decode(Data(extra.utf8)) == nil)
        let escaped = #"{"targets":[{"displayKey":"d","number":1,"name":"A: \"B, C\""}]}"#
        try topoExpect(PeerDisplayIdentifyRequest.decode(Data(escaped.utf8)) != nil)
        try topoExpect(PeerDisplayIdentifyRequest.decode(try topoUnwrap(escaped.data(using: .utf16LittleEndian))) == nil)
        for malformed in [
            #"{"targets":[{"displayKey":"d","number":1,"number":2,"name":"A"}]}"#,
            #"{"targets":[{"displayKey":"d","number":1,"name":"A"},]}"#
        ] {
            try topoExpect(PeerDisplayIdentifyRequest.decode(Data(malformed.utf8)) == nil)
        }
        let oversized = String(repeating: " ", count: 65536) + #"{"targets":[{"displayKey":"d","number":1,"name":"A"}]}"#
        try topoExpect(PeerDisplayIdentifyRequest.decode(Data(oversized.utf8)) == nil)
    }

    test("DisplayIdentify 双端同为活动源仍按物理屏映射，不发送同型号、内置、已拆分或对端独有屏") {
        let mac = identifyHost("mac", [
            makeTopoDisplay(key: "left", serialNumber: 42), makeTopoDisplay(key: "similar", manufactureWeek: 12, manufactureYear: 2026, transportFamily: "dp"),
            makeTopoDisplay(key: "builtin", isBuiltin: true)
        ])
        let win = identifyHost("win", [
            makeTopoDisplay(key: "same|remote", serialNumber: 42), makeTopoDisplay(key: "other", serialNumber: 52),
            makeTopoDisplay(key: "similar", manufactureWeek: 12, manufactureYear: 2026, transportFamily: "hdmi")
        ])
        let resolved = identifyTopology(mac, win)
        let shared = try topoUnwrap(resolved.monitors.first(where: \.merged))
        try topoExpect(shared.needsActiveChoice)
        let selection = resolved.monitors.map { ($0, 2, "Mac 名称") }
        let sent = try topoUnwrap(DisplayIdentifyRouting.outgoing(selection, senderHostId: "mac", receiver: win))
        try topoExpectEqual(sent.targets, [.init(displayKey: "same|remote", number: 2, name: "Mac 名称")])
        let reverse = try topoUnwrap(DisplayIdentifyRouting.outgoing([(shared, 3, "Windows 名称")], senderHostId: "win", receiver: mac))
        try topoExpectEqual(reverse.targets, [.init(displayKey: "left", number: 3, name: "Windows 名称")])
        let request = try topoUnwrap(PeerDisplayIdentifyRequest(targets: reverse.targets + [
            .init(displayKey: "similar", number: 1, name: "名称相同"), .init(displayKey: "builtin", number: 2, name: "内置"),
            .init(displayKey: "missing", number: 4, name: "不存在")
        ]))
        try topoExpectEqual(DisplayIdentifyRouting.incoming(request, senderHostId: "win", receiver: mac, resolved: resolved), reverse.targets)
        let split = PhysicalTopologyConfig(splitPairs: [PhysicalTopologyConfig.canonicalSplitPairKey("mac|left", "win|same|remote")])
        let afterSplit = identifyTopology(mac, win, config: split)
        try topoExpect(DisplayIdentifyRouting.incoming(request, senderHostId: "win", receiver: mac, resolved: afterSplit).isEmpty)
    }

    test("DisplayIdentify 发起端无活动屏时接受保存的合并组或已确认接线，拒绝未确认、歧义和非活动目标") {
        let mac = identifyHost("mac", [])
        let win = identifyHost("win", [makeTopoDisplay(key: "w")])
        let merged = PhysicalTopologyConfig(mergedGroups: [.init(groupId: "g", endpointKeys: ["mac|m", "win|w"])])
        var manual = PhysicalTopologyConfig(standaloneOverrides: [
            .init(endpointKey: "win|w", ports: [.init(portId: "hdmi", kind: "hdmi", label: "HDMI", hostId: "mac", confirmed: true)])
        ])
        for config in [merged, manual] {
            let monitor = try topoUnwrap(identifyTopology(mac, win, config: config).monitors.first)
            try topoExpect(monitor.localDisplayKey == nil)
            let sent = try topoUnwrap(DisplayIdentifyRouting.outgoing([(monitor, 1, "左屏")], senderHostId: "mac", receiver: win))
            let resolved = identifyTopology(win, mac, config: config)
            try topoExpectEqual(DisplayIdentifyRouting.incoming(sent, senderHostId: "mac", receiver: win, resolved: resolved), sent.targets)
            for invalid in [
                identifyHost("win", [makeTopoDisplay(key: "w", isActive: false)]),
                identifyHost("win", [makeTopoDisplay(key: "w", isBuiltin: true)]),
                identifyHost("win", win.displays + win.displays)
            ] {
                try topoExpect(DisplayIdentifyRouting.incoming(sent, senderHostId: "mac", receiver: invalid, resolved: resolved).isEmpty)
            }
        }
        manual.standaloneOverrides[0].ports[0].confirmed = false
        let unconfirmed = try topoUnwrap(identifyTopology(mac, win, config: manual).monitors.first)
        try topoExpect(!DisplayIdentifyRouting.participates(unconfirmed, hostId: "mac"))
        try topoExpect(DisplayIdentifyRouting.destinationKey(for: unconfirmed, senderHostId: "mac", receiver: win) == nil)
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
