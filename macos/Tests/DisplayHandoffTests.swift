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
    check(panel.target(kind: "hdmi", label: "HDMI", toWindows: false) == nil, "never guess an ambiguous port")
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
    print("DisplayHandoff: \(passed) checks passed")
}
