import Foundation

func runDisplayHandoffTests() {
    var passed = 0
    func check(_ condition: Bool, _ name: String) {
        precondition(condition, "DisplayHandoff: " + name)
        passed += 1
    }
    func incoming(_ text: String) -> HandoffFrame? {
        HandoffFrame.decodeIncoming(Data(text.utf8))
    }
    let id = String(repeating: "a", count: 32)
    var hello = PeerHostTopology(hostId: "mpc", hostName: "PC", os: "windows",
                                 activeDisplayCount: 0, displays: [])
    func roundTripHello() -> PeerHostTopology {
        try! JSONDecoder().decode(PeerHostTopology.self, from: JSONEncoder().encode(hello))
    }
    check(roundTripHello().supportsDisplayHandoff == nil, "legacy peers do not advertise handoff")
    hello.supportsDisplayHandoff = true
    hello.supportsDisplayIdentify = true
    hello.clipboardClock = 42
    check(roundTripHello() == hello, "capabilities coexist with clipboard clocks and display identification")
    let catalog = #"{"kind":"catalog","panels":[{"displayKey":"screen-2","inputs":[23,24,29],"key":123,"localSource":24,"name":"竖屏","online":true,"source":24}],"v":1}"#
    let offer = incoming(catalog)!
    let panel = offer.panels!.first!
    let request = HandoffFrame(kind: .request, id: id, key: 123, source: 29)
    let begin = HandoffFrame(kind: .begin, id: id, key: 123, source: 29)
    let cancel = HandoffFrame(kind: .cancel, id: id)
    let restored = HandoffFrame(kind: .restored, id: id)
    check(panel.target(kind: "hdmi", label: "HDMI", toWindows: true) == 24, "keep exact HDMI 2")
    check(panel.target(kind: "hdmi", label: "HDMI", toWindows: false) == 23,
          "generic Mac HDMI excludes Windows HDMI 2 and picks HDMI 1")
    let winDpPanel = HandoffPanel(key: 124, name: "横屏", source: 29, inputs: [23, 24, 29], online: true,
                                  displayKey: "screen-1", localSource: 29)
    check(winDpPanel.target(kind: "hdmi", label: "HDMI", toWindows: false) == 23,
          "generic Mac HDMI defaults to HDMI 1 when Windows uses DP")
    check(winDpPanel.target(kind: "hdmi", label: "HDMI 2", toWindows: false) == 24,
          "explicit HDMI 2 label resolves to 24")
    let macHdmi2Panel = HandoffPanel(key: 125, name: "横屏", source: 24, inputs: [23, 24, 29], online: true,
                                     displayKey: "screen-1", localSource: 29)
    check(macHdmi2Panel.target(kind: "hdmi", label: "HDMI", toWindows: false) == 24,
          "generic Mac HDMI preserves observed HDMI 2")
    check(panel.target(kind: "usbc", label: "USB-C", toWindows: false) == nil, "reject unsupported input")
    check(panel.target(kind: "dp", label: "DP", toWindows: false) == 29, "resolve DP")
    let endpoints = ["Mac|offline", "mpc|SCREEN-2"]
    check(HandoffPanel.matching(endpoints, hostId: "mpc", panels: [panel]) == panel, "retained peer endpoint")
    check(HandoffPanel.matching(endpoints, hostId: "mpc", panels: [panel, panel]) == nil, "reject duplicated identity")
    check(HandoffPanel.matching(["Mac|screen-2"], hostId: "mpc", panels: [panel]) == nil, "wrong host")
    for invalid in ["", "null", catalog.replacingOccurrences(of: "29", with: "123"),
                    catalog.replacingOccurrences(of: "24,29", with: "24,24"),
                    catalog.replacingOccurrences(of: #""v":1"#, with: #""v":2"#),
                    catalog + String(repeating: " ", count: 16384)] {
        check(incoming(invalid) == nil, "invalid frame rejected")
    }
    check(HandoffFrame.decodeIncoming(try! JSONEncoder().encode(request)) == nil, "no remote control of Mac")
    check(HandoffFrame.decodeIncoming(try! JSONEncoder().encode(begin)) == begin, "Windows begin")
    var session = HandoffSession()
    check(!session.accept(offer, generation: 0), "no legacy session")
    session.reset(to: 2)
    check(session.accept(offer, generation: 2), "catalog")
    check(session.accept(request, generation: 2), "request")
    check(!session.accept(HandoffFrame(kind: .begin, id: id, key: 111, source: 29), generation: 2), "wrong target")
    check(session.accept(begin, generation: 2), "begin")
    check(!session.accept(begin, generation: 2), "no duplicate begin")
    check(!session.accept(restored, generation: 1), "stale reply")
    check(!session.accept(HandoffFrame(kind: .done, id: "different"), generation: 2), "wrong transaction")
    let firstCancel = session.cancelId
    check(firstCancel != 0 && session.accept(cancel, generation: 2), "cancel")
    check(session.cancelId == 0 && session.transaction != nil, "wait for rollback confirmation")
    check(session.accept(restored, generation: 2) && session.transaction == nil, "rollback acknowledged")
    check(!session.accept(begin, generation: 2), "no replay")
    session.reset(to: 3)
    check(session.panels.isEmpty && !session.accept(begin, generation: 2), "replacement session")
    check(session.accept(begin, generation: 3) && firstCancel != session.cancelId, "Windows initiated")
    session.reset(to: 0)
    check(session.transaction == nil && session.status.contains("中断"), "no false local success after disconnect")
    session.reset(to: 4)
    check(session.accept(request, generation: 4) && session.accept(cancel, generation: 4)
          && !session.accept(begin, generation: 4), "a delayed begin cannot revive a cancelled request")
    check(session.accept(.init(kind: .uncertain, id: id), generation: 4)
          && session.status.contains("硬件切源") && session.cancelId == 0, "guide user if recovery is unverified")
    check(!session.accept(.init(kind: .done, id: id), generation: 4), "no late success after timeout")
    let observation = HandoffFrame.observation(id: id, active: [
        .init(key: "horizontal", transport: .hdmi), .init(key: "portrait", transport: .dp)
    ], builtin: true)
    check(observation.hdmiKey == "horizontal" && observation.dpKey == "portrait"
          && observation.external == 2 && observation.builtin == true, "both external links and internal panel")
    let unknown = HandoffFrame.observation(id: id, active: [
        .init(key: "first", transport: .dp), .init(key: "other", transport: .dp)
    ], builtin: false)
    check(unknown.dp == 2 && unknown.dpKey == "" && unknown.hdmi == 0, "no ambiguous proof")
    check(roundTripHello().supportsRebuildProxy == nil, "handoff alone does not enable proxy")
    var negotiated = HandoffSession()
    func block(_ peer: PeerHostTopology, generation: UInt64 = 1) -> RebuildProxyOffer? {
        RebuildProxyOffer.sessionBlock(hello: peer, generation: generation, windows: "mpc", session: negotiated)
    }
    check(block(roundTripHello())?.hint.contains("更新") == true, "handoff-only Windows needs a version update")
    var legacy = hello
    legacy.supportsDisplayHandoff = nil
    check(block(legacy)?.hint.contains("更新") == true, "a connected legacy peer is not a missing ADB profile")
    hello.supportsRebuildProxy = true
    check(roundTripHello() == hello, "rebuild negotiation survives Hello")
    negotiated.reset(to: 1)
    check(block(hello)?.hint.contains("列表") == true, "wait for catalogue after current Hello")
    check(negotiated.accept(.init(kind: .catalog, panels: []), generation: 1) && block(hello) == nil,
          "a received empty catalogue differs from the initial unknown state")
    check(block(hello, generation: 2) != nil, "a new connection never uses the previous catalogue")
    negotiated.reset(to: 2)
    check(!negotiated.receivedCatalog && !negotiated.accept(offer, generation: 1)
          && block(hello, generation: 2) != nil, "stale catalogue cannot unblock reconnect")
    check(negotiated.accept(offer, generation: 2) && block(hello, generation: 2) == nil,
          "only the new session can restore readiness")
    let holder = HandoffPanel(key: 9, name: "同型号", source: 23, inputs: [23, 29], online: true,
                              displayKey: "screen-1", localSource: 29)
    let holderGroup = PhysicalMergedGroup(groupId: "held", endpointKeys: ["Mac|horizontal", "mpc|screen-1"], ports: [
        .init(portId: "hdmi", kind: "hdmi", label: "HDMI", hostId: "Mac", endpointKey: "Mac|horizontal", confirmed: true),
        .init(portId: "dp", kind: "dp", label: "DP", hostId: "mpc", endpointKey: "mpc|screen-1", confirmed: true)
    ])
    let config = PhysicalTopologyConfig(mergedGroups: [holderGroup])
    let initial = HandoffFrame.observation(id: id, active: [.init(key: "HORIZONTAL", transport: .hdmi)], builtin: true)
    func evaluate(_ state: HandoffFrame, _ panels: [HandoffPanel], _ wiring: PhysicalTopologyConfig) -> RebuildProxyOffer {
        .evaluate(state: state, panels: panels, topology: wiring, mac: "Mac", windows: "mpc")
    }
    let proposal = evaluate(initial, [panel, holder], config)
    check(proposal.holder == holder && proposal.ports == [123: [29]], "only offer unmerged target's opposite family")
    check(evaluate(initial, [], config).hint.contains("配置"), "an empty catalogue requests configuration")
    // The v1 wire carries a single availability bit. Exercise the same
    // coordinator with synthetic Bluetooth, ADB, and mixed control routes.
    func routed(_ p: HandoffPanel, ble: Bool, adb: Bool) -> HandoffPanel {
        let route = TransportRouter.selectSticky(
            bluetooth: TransportHealth(configured: ble, online: ble),
            adb: TransportHealth(configured: adb, online: adb))
        return HandoffPanel(key: p.key, name: p.name, source: p.source, inputs: p.inputs,
                            online: route.isOnline, displayKey: p.displayKey, localSource: p.localSource)
    }
    let bluetoothHolder = routed(holder, ble: true, adb: false)
    let bluetoothTarget = routed(panel, ble: true, adb: false)
    let adbTarget = routed(panel, ble: false, adb: true)
    let offlineTarget = routed(panel, ble: false, adb: false)
    let offlineOffer = evaluate(initial, [bluetoothHolder, offlineTarget], config)
    check(offlineOffer.ports.isEmpty && offlineOffer.hint.contains(panel.name)
          && offlineOffer.hint.contains("蓝牙或无线 ADB"), "name the offline controller without requiring ADB")
    for (route, target) in [("Bluetooth only", bluetoothTarget), ("mixed Bluetooth and ADB", adbTarget)] {
        let wire = try! JSONEncoder().encode(HandoffFrame(kind: .catalog, panels: [bluetoothHolder, target]))
        let decoded = HandoffFrame.decodeIncoming(wire)!
        check(negotiated.accept(decoded, generation: 2)
              && evaluate(initial, negotiated.panels, config) == proposal, "\(route) restores the same safe DP route")
    }
    check(evaluate(initial, [holder, panel], config) == proposal, "never depend on panel order")
    check(evaluate(initial, [holder, panel], .empty).ports.isEmpty, "never infer holder wiring")
    check(evaluate(observation, [holder, panel], config).hint.contains("无需重建"), "already active")
    let noBuiltin = HandoffFrame.observation(id: id, active: [.init(key: "horizontal", transport: .hdmi)], builtin: false)
    check(evaluate(noBuiltin, [holder, panel], config) == proposal, "clamshell mode supports proxy rebuild")
    let darkAlreadyOnDp = HandoffPanel(key: 123, name: "小米竖屏", source: 29, inputs: [23, 24, 29], online: true,
                                       displayKey: "screen-2", localSource: 24)
    check(evaluate(initial, [holder, darkAlreadyOnDp], config) == proposal,
          "proxy rebuild stays available when dark DP target is already on DP (29)")
    let wrongIdentity = HandoffFrame.observation(id: id, active: [.init(key: "elsewhere", transport: .hdmi)], builtin: true)
    check(evaluate(wrongIdentity, [holder, panel], config).ports.isEmpty, "active output must be exact holder")
    let duplicate = HandoffPanel(key: 8, name: "同型号", source: 23, inputs: [23, 29], online: true, displayKey: "screen-1")
    check(evaluate(initial, [holder, panel, duplicate], config).ports.isEmpty, "duplicate hardware mapping")
    var pinned = panel
    pinned.localSource = 29
    check(evaluate(initial, [holder, pinned], config).ports.isEmpty, "never offer pinned Windows input")
    var denied = config
    denied.mergedGroups[0].ports[0].confirmed = false
    check(evaluate(initial, [holder, panel], denied).ports.isEmpty, "not a confirmed holder")
    denied = config
    denied.mergedGroups[0].ports[0].label = "HDMI 2"
    check(evaluate(initial, [holder, panel], denied).ports.isEmpty, "different HDMI index")
    denied = config
    denied.mergedGroups.append(.init(groupId: "other", endpointKeys: ["Mac|portrait", "mpc|screen-2"], ports: [
        .init(portId: "c", kind: "usbc", label: "USB-C", hostId: "Mac", endpointKey: "Mac|portrait", confirmed: true)
    ]))
    check(evaluate(initial, [holder, panel], denied).ports.isEmpty, "DP and USB-C connectors stay distinct")
    let starting = MacTopologySnapshot(externalDisplayIds: [9], activeHdmiCount: 1, activeDpCount: 0)
    let proxy = RebuildProxyPlan(id: id, offer: proposal, target: panel, source: 29, snapshot: starting)!
    check(proxy.plan == .hdmiAndDp(hdmiMonitorId: proxy.holderId, hdmiSource: 23,
                                    dpMonitorId: proxy.targetId, dpTargetSource: 29), "main HDMI→DP planner")
    check(proxy.request.holderSource == 23 && proxy.request.holderKey == 9 && proxy.request.source == 29
          && proxy.request.key == 123 && proxy.request.id == id, "wire command binds both handles and inputs")
    check(RebuildProxyPlan(id: id, offer: proposal, target: panel, source: 23, snapshot: starting) == nil,
          "explicit choice must be eligible")
    let reversed = MacTopologySnapshot(externalDisplayIds: [9], activeHdmiCount: 0, activeDpCount: 1)
    check(RebuildProxyPlan(id: id, offer: proposal, target: panel, source: 29, snapshot: reversed) == nil,
          "reject changed active family")
    var reverseConfig = config
    reverseConfig.mergedGroups[0].ports[0].kind = "usbc"
    reverseConfig.mergedGroups[0].ports[1].kind = "hdmi"
    let usb = HandoffPanel(key: 9, name: "同型号", source: 30, inputs: [23, 30], online: true, displayKey: "screen-1", localSource: 23)
    let other = HandoffPanel(key: 8, name: "同型号", source: 29, inputs: [23, 24, 29], online: true, displayKey: "screen-2", localSource: 29)
    let onlyDp = HandoffFrame.observation(id: id, active: [.init(key: "horizontal", transport: .dp)], builtin: true)
    let reverseOffer = evaluate(onlyDp, [usb, other], reverseConfig)
    let reverseProxy = RebuildProxyPlan(id: id, offer: reverseOffer, target: other, source: 24, snapshot: reversed)!
    check(reverseProxy.plan == .dpAndHdmi(dpMonitorId: reverseProxy.holderId, dpSource: 30,
                                         hdmiMonitorId: reverseProxy.targetId, hdmiTargetSource: 24), "USB-C→HDMI 2 planner")
    for k in ["held", "awake", "pulsed", "released", "done"] {
        let wire = #"{"v":1,"kind":"\#(k)","id":"\#(id)"}"#
        check(incoming(wire)?.kind.rawValue == k, "ack \(k)")
        check(incoming(String(wire.dropLast()) + #","source":29}"#) == nil, "ack cannot redirect \(k)")
    }
    check(HandoffFrame.decodeIncoming(try! JSONEncoder().encode(proxy.request)) == nil, "peer may never start local rebuild")
    func step(_ kind: HandoffFrame.Kind) -> HandoffFrame { .init(kind: kind, id: id) }
    for pulse in [false, true] {
        let gen: UInt64 = pulse ? 6 : 5
        session.reset(to: gen)
        check(session.accept(proxy.request, generation: gen), "reserve")
        check(!session.accept(step(.held), generation: gen), "no lease before begin")
        check(session.accept(begin, generation: gen), "telemetry")
        check(!session.accept(step(.held), generation: gen - 1), "stale session")
        check(!session.accept(step(.done), generation: gen), "no early completion")
        let sequence: [HandoffFrame.Kind] = [.held, .wake, .awake] + (pulse ? [.pulse, .pulsed] : []) + [.release, .released, .finish]
        for k in sequence {
            check(session.accept(step(k), generation: gen), "step \(k)")
            check(!session.accept(step(k), generation: gen), "no duplicate step \(k)")
        }
        if pulse { check(session.accept(cancel, generation: gen), "cancel during final verification") }
        check(session.accept(step(.done), generation: gen) && session.transaction == nil, "verified commit wins final race")
    }
    session.reset(to: 7)
    check(session.accept(proxy.request, generation: 7) && session.accept(begin, generation: 7)
          && session.accept(step(.held), generation: 7) && session.accept(cancel, generation: 7),
          "abort with holder leased")
    check(!session.accept(step(.wake), generation: 7) && !session.accept(step(.done), generation: 7)
          && session.accept(restored, generation: 7), "abort blocks writes and awaits rollback")
    // Verify PhysicalTopology marks peer-controlled smart panels as .smart even when Mac has 0 local pairings,
    // so incoming 0x11 with manualAttributionOnly=false cleanly allows OS soft-disconnect (no ghost displays).
    let macDisp = PeerDisplayDescriptor(
        displayKey: "mac-hdmi-1", name: "Redmi横屏", pnpId: "XMI27B3", serialNumber: 0,
        boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
        pixelWidth: 2560, pixelHeight: 1440, scaleFactor: 1.0, rotationDegrees: 0,
        orientedWidthMm: 599, orientedHeightMm: 340, isActive: true,
        isBuiltin: false, isPrimary: false, isSmartMonitor: true,
        supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
        transportFamily: "hdmi", refreshRateHz: 144
    )
    let winDisp = PeerDisplayDescriptor(
        displayKey: "screen-1", name: "Redmi横屏", pnpId: "XMI27B3", serialNumber: 0,
        boundsX: 0, boundsY: 0, boundsW: 2560, boundsH: 1440,
        pixelWidth: 2560, pixelHeight: 1440, scaleFactor: 1.0, rotationDegrees: 0,
        orientedWidthMm: 599, orientedHeightMm: 340, isActive: true,
        isBuiltin: false, isPrimary: false, isSmartMonitor: true,
        supportsDdcInput: false, anchoredVcp60: 0, smartMonitorId: nil,
        transportFamily: "dp", refreshRateHz: 144
    )
    let macTopo = PeerHostTopology(hostId: "Mac", hostName: "MacBook", os: "macos", activeDisplayCount: 1, displays: [macDisp])
    let winTopo = PeerHostTopology(hostId: "mpc", hostName: "PC", os: "windows", activeDisplayCount: 1, displays: [winDisp])
    let peerSmartCfg = PhysicalTopologyConfig(mergedGroups: [
        PhysicalMergedGroup(groupId: "g1", endpointKeys: ["Mac|mac-hdmi-1", "mpc|screen-1"], activePortId: "p-win", ports: [
            .init(portId: "p-mac", kind: "hdmi", label: "HDMI", hostId: "Mac", endpointKey: "Mac|mac-hdmi-1", confirmed: true),
            .init(portId: "p-win", kind: "dp", label: "DP", hostId: "mpc", endpointKey: "mpc|screen-1", confirmed: true),
        ])
    ])
    let resolvedPeerSmart = PhysicalTopologyEngine.resolve(
        localTopology: macTopo, peerTopology: winTopo, localHostId: "Mac", localHostName: "MacBook",
        peerHostId: "mpc", peerHostName: "PC", peerOs: "windows", peerOnline: true,
        config: peerSmartCfg, activeLocalPhysicalCount: 1,
        pairedSmartMonitorIds: [], pairedSmartLocalDisplayKeys: [],
        remoteSmartPeerDisplayKeys: ["screen-1"]
    )
    check(resolvedPeerSmart.monitors.first?.hardwareSwitchKind == HardwareSwitchKind.smart,
          "peer handoff panel resolves hardwareSwitchKind=.smart even without local Mac pairing")
    check(PhysicalTopologyEngine.shouldAllowOsSoftDisconnect(
        hardwareSwitched: false, isLocalInitiated: false, hardwareSwitchKind: HardwareSwitchKind.smart, manualMarkOnly: false),
          "incoming 0x11 from Windows with manualAttributionOnly=false allows Mac OS soft-disconnect")
    checkSyntheticRebuild(proxy)
    print("DisplayHandoff: \(passed) checks passed")
}

/// Exercise the exact production coordinator and proxy callbacks, with
/// synthetic scanouts and no access to displays, networking or saved wiring.
private func checkSyntheticRebuild(_ proxy: RebuildProxyPlan) {
    let done = DispatchSemaphore(value: 0)
    Task.detached {
        defer { done.signal() }
        actor Recorder {
            var trace: [String] = []
            func append(_ kind: HandoffFrame.Kind, _ ack: HandoffFrame.Kind) -> Bool {
                trace.append(kind.rawValue + "/" + ack.rawValue)
                return true
            }
        }
        let recorder = Recorder()
        let bridge = proxy.driver { await recorder.append($0, $1) }
        let driver = TopologyRebuildDriver(
            captureTopology: { .init(externalDisplayIds: [9, 10], activeHdmiCount: 1, activeDpCount: 1) },
            holdHpd: bridge.holdHpd, releaseHpd: bridge.releaseHpd, switchSource: bridge.switchSource,
            pulseHpd: bridge.pulseHpd, sleepMs: { _ in })
        let outcome = await TopologyRebuildCoordinator.run(
            plan: proxy.plan, driver: driver, timing: .init(hdmiLeaseMs: 15_000))
        let trace = await recorder.trace
        precondition(outcome == .succeeded && trace == ["rebuild/held", "wake/awake", "release/released"])
    }
    precondition(done.wait(timeout: .now() + 5) == .success)
}
