import Foundation

private func fixtureURL(_ relativePath: String) -> URL {
    let fm = FileManager.default
    let cwdCandidate = URL(fileURLWithPath: fm.currentDirectoryPath)
        .appendingPathComponent("tests/ui-transition")
        .appendingPathComponent(relativePath)
    if fm.fileExists(atPath: cwdCandidate.path) {
        return cwdCandidate
    }
    let filePath = #filePath
    if filePath.hasPrefix("/") {
        let fileCandidate = URL(fileURLWithPath: filePath)
            .deletingLastPathComponent() // macos/Tests
            .deletingLastPathComponent() // macos
            .deletingLastPathComponent() // repo root
            .appendingPathComponent("tests/ui-transition")
            .appendingPathComponent(relativePath)
        if fm.fileExists(atPath: fileCandidate.path) {
            return fileCandidate
        }
    }
    if var dir = Bundle.main.executableURL?.resolvingSymlinksInPath().deletingLastPathComponent() {
        for _ in 0..<4 {
            let candidate = dir
                .appendingPathComponent("tests/ui-transition")
                .appendingPathComponent(relativePath)
            if fm.fileExists(atPath: candidate.path) {
                return candidate
            }
            let parent = dir.deletingLastPathComponent()
            if parent.path == dir.path { break }
            dir = parent
        }
    }
    return cwdCandidate
}

func runUITransitionTests() {
    typealias T = UITransition
    let all = ["MIDISPLAY_UI_P1":"1", "MIDISPLAY_UI_BATCHES":"255", "MIDISPLAY_UI_THEME":"1"]
    for env in [[:], ["MIDISPLAY_LEGACY_UI": "1", "MIDISPLAY_UI_NEW": "0", "MIDISPLAY_UI_BATCHES": "0"]] {
        let launch = T.Policy(applicationEnvironment: env)
        precondition(launch.enabled && launch.batches == 255 && !launch.candidate)
        for page in T.Page.allCases { precondition(launch.permits(page, installed: 255)) }
    }
    let policy = T.Policy(all)
    var rescue = all
    rescue["MIDISPLAY_LEGACY_UI"] = "1"
    let safe = T.Policy(rescue)
    precondition(!T.Policy([:]).enabled && !safe.enabled && !safe.candidate)
    precondition(T.Policy(["MIDISPLAY_UI_P1":"1", "MIDISPLAY_UI_BATCHES":"256"]).batches == 0)

    let routes = try! String(contentsOf: fixtureURL("routes.tsv"), encoding: .utf8)
        .split(whereSeparator: { $0.isNewline })
    precondition(routes.count == T.Page.allCases.count)
    for (line, page) in zip(routes, T.Page.allCases) {
        let fields = line.split(whereSeparator: { $0.isWhitespace })
        precondition(fields[0] == page.rawValue && fields[1] == page.legacy.rawValue)
        let required = UInt8(fields[2])!
        for mask in UInt8.min...UInt8.max {
            precondition(policy.permits(page, installed: mask) == (mask & required == required))
            precondition(!safe.permits(page, installed: mask))
        }
    }

    let registry = T.Presenters()
    var old = 0, new = 0
    let fallback: (T.Pane) -> Bool = { _ in old += 1; return true }
    registry.register(batch: 1) { _ in new += 1; return false }
    let route = T.Route(page: .display, object: "A", anchor: "brightness")
    precondition(registry.present(route, policy: policy, fallback: fallback))
    registry.register(batch: 0) { _ in true }
    precondition(!registry.present(route, policy: policy, fallback: fallback))
    precondition(registry.present(route, policy: safe, fallback: fallback))
    precondition(old == 2 && new == 1)

    let store = T.Store(session: 7)
    var notices = 0, writes = 0
    let first = T.Screen(id: "A", name: "Desk", online: true, brightness: 72)
    let second = T.Screen(id: "B", name: "Desk", online: true, brightness: 52)
    var state = T.Summary(screens: [first, second], selected: "A")
    store.observe("panel") { _ in preconditionFailure("replaced subscription") }
    store.observe("panel") { _ in notices += 1 }
    precondition(store.receive(state, session: 7, sequence: 1))
    precondition(store.receive(state, session: 7, sequence: 2))
    precondition(!store.receive(state, session: 6, sequence: 100))
    precondition(notices == 1 && writes == 0)
    let sink: (T.Action) -> Bool = { command in
        if case .brightness = command { writes += 1 }
        return true
    }
    let one = store.request(.brightness("A", 73))
    precondition(store.dispatch(one, to: sink) == .accepted)
    precondition(store.dispatch(one, to: sink) == .stale)
    precondition(store.summary.screens[0].brightness == 72)
    precondition(store.dispatch(store.request(.open(route)), to: sink) == .accepted)
    precondition(store.dispatch(store.request(.open(.init(page: .keys))), to: sink) == .accepted)
    precondition(store.dispatch(store.request(.back), to: sink) == .accepted && store.router.current == route)
    precondition(store.dispatch(store.request(.forward), to: sink) == .accepted && store.router.current.page == .keys)
    let late = store.request(.brightness("A", 75))
    state.screens = [second]
    state.selected = "B"
    store.observe("panel", nil)
    precondition(store.receive(state, session: 7, sequence: 3))
    precondition(!store.receive(T.Summary(), session: 7, sequence: 2))
    precondition(store.dispatch(late, to: sink) == .stale)
    precondition(store.dispatch(store.request(.back), to: sink) == .accepted)
    precondition(store.router.current == T.Route(page: .display))
    precondition(store.dispatch(store.request(.forward), to: sink) == .accepted)
    precondition(store.dispatch(store.request(.brightness("B", 101)), to: sink) == .unavailable)
    precondition(store.dispatch(store.request(.brightness("B", 0)), to: sink) == .unavailable)
    state.screens[0].sleeping = true
    store.receive(state, session: 7, sequence: 4)
    precondition(store.dispatch(store.request(.brightness("B", 40)), to: sink) == .unavailable)
    state.screens = [second, second]
    store.receive(state, session: 7, sequence: 5)
    precondition(store.dispatch(store.request(.brightness("B", 40)), to: sink) == .unavailable)
    precondition(writes == 1 && notices == 1 && store.router.current.page == .keys)

    // C01 / Q3: Identity, uniqueness, selection, and builtin brightness 0 vs nil boundaries
    do {
        let idStore = T.Store(session: 11)
        var idWrites = 0
        let idSink: (T.Action) -> Bool = { command in
            if case .brightness = command { idWrites += 1 }
            return true
        }
        let empty = T.Screen(id: "", name: "Empty", online: true, brightness: 50)
        let dup1 = T.Screen(id: "dup", name: "Dup1", online: true, brightness: 50)
        let dup2 = T.Screen(id: "dup", name: "Dup2", online: true, brightness: 60)
        let builtinZero = T.Screen(id: "builtin:LCD", name: "LCD", online: true, brightness: 0)
        let ext = T.Screen(id: "external:HDMI-1", name: "HDMI", online: true, brightness: 50)

        var s = T.Summary(screens: [empty, dup1, dup2, builtinZero, ext], selected: "builtin:LCD")
        precondition(idStore.receive(s, session: 11, sequence: 1))
        precondition(idStore.summary.target("") == nil, "empty id must not resolve")
        precondition(idStore.summary.target("dup") == nil, "duplicate id must not resolve")
        precondition(idStore.summary.target("builtin:LCD")?.brightness == 0, "builtin 0 must remain distinct from nil")
        precondition(idStore.summary.target("external:HDMI-1")?.brightness == 50)

        // Builtin allows 0 and 100, rejects -1 and 101
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", 0)), to: idSink) == .accepted)
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", 100)), to: idSink) == .accepted)
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", -1)), to: idSink) == .unavailable)
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", 101)), to: idSink) == .unavailable)
        // Selection mismatch rejected
        precondition(idStore.dispatch(idStore.request(.brightness("external:HDMI-1", 50)), to: idSink) == .unavailable)
        precondition(idWrites == 2)

        // Non-builtin rejects 0, allows 1 and 100
        s.selected = "external:HDMI-1"
        precondition(idStore.receive(s, session: 11, sequence: 2))
        precondition(idStore.dispatch(idStore.request(.brightness("external:HDMI-1", 0)), to: idSink) == .unavailable)
        precondition(idStore.dispatch(idStore.request(.brightness("external:HDMI-1", 1)), to: idSink) == .accepted)
        precondition(idStore.dispatch(idStore.request(.brightness("external:HDMI-1", 100)), to: idSink) == .accepted)
        precondition(idWrites == 4)

        // Missing brightness (nil) rejected even on builtin
        s.screens = [T.Screen(id: "builtin:LCD", name: "LCD", online: true, brightness: nil)]
        s.selected = "builtin:LCD"
        precondition(idStore.receive(s, session: 11, sequence: 3))
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", 0)), to: idSink) == .unavailable)
        precondition(idStore.dispatch(idStore.request(.brightness("builtin:LCD", 50)), to: idSink) == .unavailable)

        // Offline, sleeping, empty key, duplicate key, removed/invalid/nil selected all rejected with 0 writes
        s.screens = [
            empty, dup1, dup2,
            T.Screen(id: "external:OFF", name: "Off", online: false, brightness: 50),
            T.Screen(id: "external:SLP", name: "Slp", online: true, brightness: 50, sleeping: true),
            T.Screen(id: "builtin:NIL", name: "Nil", online: true, brightness: nil),
        ]
        var seq: UInt64 = 4
        for targetId in ["external:OFF", "external:SLP", "builtin:NIL", "", "dup", "removed"] {
            s.selected = targetId
            precondition(idStore.receive(s, session: 11, sequence: seq))
            seq += 1
            precondition(idStore.dispatch(idStore.request(.brightness(targetId, 50)), to: idSink) == .unavailable)
        }
        s.selected = nil
        precondition(idStore.receive(s, session: 11, sequence: seq))
        precondition(idStore.dispatch(idStore.request(.brightness("external:OFF", 50)), to: idSink) == .unavailable)
        precondition(idWrites == 4, "no write allowed on invalid identity or state")
    }

    // C03 / Q2: Observer replacement, unsubscription, and nested receive consistency
    do {
        let obsStore = T.Store(session: 12)
        var oldSecondCalls = 0
        var newSecondCalls = 0
        var firstCalls = 0
        let s1 = T.Summary(screens: [first], selected: "A")
        let s2 = T.Summary(screens: [second], selected: "B")

        obsStore.observe("first") { _ in
            firstCalls += 1
            if firstCalls == 1 {
                obsStore.observe("second") { _ in newSecondCalls += 1 }
            }
        }
        obsStore.observe("second") { _ in oldSecondCalls += 1 }
        precondition(obsStore.receive(s1, session: 12, sequence: 1))
        precondition(firstCalls == 1 && oldSecondCalls == 0 && newSecondCalls == 0,
                     "replaced observer must not run old or new closure in same round")
        precondition(obsStore.receive(s2, session: 12, sequence: 2))
        precondition(firstCalls == 2 && oldSecondCalls == 0 && newSecondCalls == 1,
                     "new observer must run exactly once on next round")

        // Unsubscribe during dispatch
        let unsubStore = T.Store(session: 13)
        var unsubSecondCalls = 0
        unsubStore.observe("first") { _ in
            unsubStore.observe("second", nil)
        }
        unsubStore.observe("second") { _ in unsubSecondCalls += 1 }
        precondition(unsubStore.receive(s1, session: 13, sequence: 1))
        precondition(unsubSecondCalls == 0, "unsubscribed observer must not run in same round")
        precondition(unsubStore.receive(s2, session: 13, sequence: 2))
        precondition(unsubSecondCalls == 0, "unsubscribed observer must remain removed")

        // Nested receive with higher sequence aborts stale outer dispatch
        let nestedStore = T.Store(session: 14)
        var events: [String] = []
        nestedStore.observe("first") { value in
            let label = value.selected ?? "nil"
            events.append("first:\(label)")
            if label == "A" {
                precondition(nestedStore.receive(s2, session: 14, sequence: 2))
            }
        }
        nestedStore.observe("second") { value in
            events.append("second:\(value.selected ?? "nil")")
        }
        precondition(nestedStore.receive(s1, session: 14, sequence: 1))
        precondition(events == ["first:A", "first:B", "second:B"],
                     "outer dispatch must abort immediately after nested receive: got \(events)")
    }

    // C05 / C06 / Q1 / N4: History degradation, no duplicate future, 64 cap, sink failure rollback
    do {
        let navStore = T.Store(session: 15)
        var navLog: [T.Action] = []
        var allowSink = true
        let navSink: (T.Action) -> Bool = { action in
            navLog.append(action)
            return allowSink
        }
        let home = T.Route(page: .home)
        let displayA = T.Route(page: .display, object: "A", anchor: "brightness")
        let displayNil = T.Route(page: .display)
        let layoutA = T.Route(page: .layout, object: "A", anchor: "arrange")
        let peerMissing = T.Route(page: .peer, object: "missing", anchor: "status")

        precondition(navStore.receive(T.Summary(screens: [first], selected: "A"), session: 15, sequence: 1))
        precondition(navStore.dispatch(navStore.request(.open(displayA)), to: navSink) == .accepted)
        precondition(navStore.dispatch(navStore.request(.open(displayNil)), to: navSink) == .accepted)

        // Unplug A
        precondition(navStore.receive(T.Summary(screens: [], selected: nil), session: 15, sequence: 2))
        navLog.removeAll()

        // First back skips degraded display(A) == display(nil) and goes straight to home
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .accepted)
        precondition(navStore.router.current == home)
        precondition(navLog == [.open(home)], "back must not emit duplicate open(display): got \(navLog)")

        // Second back is unavailable and leaves current/past/future intact
        navLog.removeAll()
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .unavailable)
        precondition(navStore.router.current == home && navLog.isEmpty)

        // Forward restores single display(nil), then forward is unavailable
        precondition(navStore.dispatch(navStore.request(.forward), to: navSink) == .accepted)
        precondition(navStore.router.current == displayNil)
        precondition(navLog == [.open(displayNil)])
        navLog.removeAll()
        precondition(navStore.dispatch(navStore.request(.forward), to: navSink) == .unavailable)
        precondition(navStore.router.current == displayNil && navLog.isEmpty)

        // open(display(missing)) degrades before comparing so it does not push duplicate display(nil)
        precondition(navStore.dispatch(navStore.request(.open(T.Route(page: .display, object: "missing", anchor: "x"))), to: navSink) == .accepted)
        precondition(navStore.router.current == displayNil)
        precondition(navLog == [.open(displayNil)])
        navLog.removeAll()
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .accepted)
        precondition(navStore.router.current == home, "open(display(missing)) on display(nil) must not push duplicate history")

        // open(display(missing)) on display(nil) also keeps future intact
        let keys = T.Route(page: .keys)
        precondition(navStore.dispatch(navStore.request(.open(displayNil)), to: navSink) == .accepted)
        precondition(navStore.dispatch(navStore.request(.open(keys)), to: navSink) == .accepted)
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .accepted)
        precondition(navStore.router.current == displayNil)
        precondition(navStore.dispatch(navStore.request(.open(T.Route(page: .display, object: "missing", anchor: "y"))), to: navSink) == .accepted)
        precondition(navStore.dispatch(navStore.request(.forward), to: navSink) == .accepted)
        precondition(navStore.router.current == keys)

        // layout degrades when object missing; non-display/layout pages do not degrade
        precondition(navStore.dispatch(navStore.request(.open(layoutA)), to: navSink) == .accepted)
        precondition(navStore.router.current == T.Route(page: .layout))
        precondition(navStore.dispatch(navStore.request(.open(peerMissing)), to: navSink) == .accepted)
        precondition(navStore.router.current == peerMissing)

        // sink returning false leaves current and history stacks unchanged for open / back / forward
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .accepted) // current = layout(nil), future = [peerMissing]
        let savedRoute = navStore.router.current
        allowSink = false
        precondition(navStore.dispatch(navStore.request(.open(home)), to: navSink) == .unavailable)
        precondition(navStore.router.current == savedRoute)
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .unavailable)
        precondition(navStore.router.current == savedRoute)
        precondition(navStore.dispatch(navStore.request(.forward), to: navSink) == .unavailable)
        precondition(navStore.router.current == savedRoute)
        allowSink = true
        precondition(navStore.dispatch(navStore.request(.forward), to: navSink) == .accepted)
        precondition(navStore.router.current == peerMissing)
        precondition(navStore.dispatch(navStore.request(.back), to: navSink) == .accepted)
        precondition(navStore.router.current == savedRoute)

        // Pure overlapping history protection: back must return .unavailable without wiping past
        let overlapStore = T.Store(session: 16)
        let screens64 = (0..<64).map { T.Screen(id: "S\($0)", name: "Screen \($0)", online: true, brightness: 50) }
        precondition(overlapStore.receive(T.Summary(screens: screens64, selected: nil), session: 16, sequence: 1))
        for i in 0..<64 {
            let r = T.Route(page: .display, object: "S\(i)", anchor: "brightness")
            precondition(overlapStore.dispatch(overlapStore.request(.open(r)), to: navSink) == .accepted)
        }
        // Evict home so past is exactly [display(S0), ..., display(S63)]
        precondition(overlapStore.dispatch(overlapStore.request(.open(displayNil)), to: navSink) == .accepted)
        // Unplug all screens so every past item degrades to display(nil) == current
        precondition(overlapStore.receive(T.Summary(screens: [], selected: nil), session: 16, sequence: 2))
        navLog.removeAll()
        precondition(overlapStore.dispatch(overlapStore.request(.back), to: navSink) == .unavailable)
        precondition(overlapStore.router.current == displayNil && navLog.isEmpty)
        // Plug S63 back in: past must still be intact so back restores display(S63)
        precondition(overlapStore.receive(T.Summary(screens: [screens64[63]], selected: nil), session: 16, sequence: 3))
        precondition(overlapStore.dispatch(overlapStore.request(.back), to: navSink) == .accepted)
        precondition(overlapStore.router.current == T.Route(page: .display, object: "S63", anchor: "brightness"))

        // Sink failure after skipping degraded items must also preserve original past
        let rollbackStore = T.Store(session: 17)
        precondition(rollbackStore.receive(T.Summary(screens: [first], selected: nil), session: 17, sequence: 1))
        precondition(rollbackStore.dispatch(rollbackStore.request(.open(displayA)), to: navSink) == .accepted)
        precondition(rollbackStore.dispatch(rollbackStore.request(.open(displayNil)), to: navSink) == .accepted)
        precondition(rollbackStore.receive(T.Summary(screens: [], selected: nil), session: 17, sequence: 2))
        allowSink = false
        precondition(rollbackStore.dispatch(rollbackStore.request(.back), to: navSink) == .unavailable)
        precondition(rollbackStore.router.current == displayNil)
        allowSink = true
        // Plug A back in: display(A) must still be in past!
        precondition(rollbackStore.receive(T.Summary(screens: [first], selected: nil), session: 17, sequence: 3))
        precondition(rollbackStore.dispatch(rollbackStore.request(.back), to: navSink) == .accepted)
        precondition(rollbackStore.router.current == displayA)

        // 64-item history cap for open (65 opens evict home) and forward round-trip boundary
        let capStore = T.Store(session: 18)
        let screens65 = (0..<65).map { T.Screen(id: "C\($0)", name: "Cap \($0)", online: true, brightness: 50) }
        precondition(capStore.receive(T.Summary(screens: screens65, selected: nil), session: 18, sequence: 1))
        for i in 0..<65 {
            let r = T.Route(page: .display, object: "C\(i)")
            precondition(capStore.dispatch(capStore.request(.open(r)), to: navSink) == .accepted)
        }
        // Back once -> past 63, future 1; forward -> past 64, future 0 (must not drop C0 or exceed 64)
        precondition(capStore.dispatch(capStore.request(.back), to: navSink) == .accepted)
        precondition(capStore.router.current == T.Route(page: .display, object: "C63"))
        precondition(capStore.dispatch(capStore.request(.forward), to: navSink) == .accepted)
        precondition(capStore.router.current == T.Route(page: .display, object: "C64"))
        for expectedIndex in stride(from: 63, through: 0, by: -1) {
            precondition(capStore.dispatch(capStore.request(.back), to: navSink) == .accepted)
            precondition(capStore.router.current == T.Route(page: .display, object: "C\(expectedIndex)"))
        }
        precondition(capStore.dispatch(capStore.request(.back), to: navSink) == .unavailable)
        precondition(capStore.router.current == T.Route(page: .display, object: "C0"))

        // Direct Router 64-item cap on forward push to past
        var directRouter = T.Router()
        for i in 0..<64 {
            directRouter.open(T.Route(page: .display, object: "R\(i)"))
        }
        precondition(directRouter.step(forward: false))
        precondition(directRouter.step(forward: true))
        var stepsBack = 0
        while directRouter.step(forward: false) { stepsBack += 1 }
        precondition(stepsBack == 64 && directRouter.current == home)

        // P1-4: Router.canGoBack(in:) / canGoForward(in:) / peekStep under D09 skip-duplicate degradation
        var queryRouter = T.Router()
        let emptySummary = T.Summary(screens: [], selected: nil)
        let withASummary = T.Summary(screens: [first], selected: "A")
        precondition(!queryRouter.canGoBack(in: emptySummary))
        precondition(!queryRouter.canGoForward(in: emptySummary))

        // Back skipping degraded duplicate to home; and back to degraded non-duplicate from keys
        queryRouter.open(displayA)
        queryRouter.open(keys)
        precondition(queryRouter.canGoBack(in: withASummary))
        precondition(queryRouter.peekStep(forward: false, resolve: { $0.resolving(in: withASummary) }) == displayA)
        // Unplug A while on keys: display(A) degrades to display(nil) != keys, so canGoBack is true and peekStep preserves raw display(A)
        precondition(queryRouter.canGoBack(in: emptySummary))
        precondition(queryRouter.peekStep(forward: false, resolve: { $0.resolving(in: emptySummary) }) == displayA)
        precondition(!queryRouter.canGoForward(in: emptySummary))

        // Forward with degraded duplicate only vs degraded duplicate + non-duplicate behind it
        var fwdRouter = T.Router()
        fwdRouter.open(displayNil)
        fwdRouter.open(displayA)
        precondition(fwdRouter.step(forward: false, resolve: { $0.resolving(in: withASummary) }))
        precondition(fwdRouter.current == displayNil)
        precondition(fwdRouter.canGoForward(in: withASummary))
        precondition(fwdRouter.peekStep(forward: true, resolve: { $0.resolving(in: withASummary) }) == displayA)
        // Unplug A: future=[display(A)] resolves to display(nil) == current -> canGoForward must be false (without mutating future)
        precondition(!fwdRouter.canGoForward(in: emptySummary))
        // Plug A back in: future is intact -> canGoForward becomes true again
        precondition(fwdRouter.canGoForward(in: withASummary))

        // Forward skips degraded display(A) and sees keys behind it
        precondition(fwdRouter.step(forward: true, resolve: { $0.resolving(in: withASummary) }))
        fwdRouter.open(keys)
        precondition(fwdRouter.step(forward: false, resolve: { $0.resolving(in: withASummary) })) // current = display(A), future = [keys]
        precondition(fwdRouter.step(forward: false, resolve: { $0.resolving(in: withASummary) })) // current = display(nil), future = [keys, display(A)]
        precondition(fwdRouter.current == displayNil)
        precondition(fwdRouter.canGoForward(in: emptySummary))
        precondition(fwdRouter.peekStep(forward: true, resolve: { $0.resolving(in: emptySummary) }) == keys)

        // All-degraded past (home evicted by 64 display(Si) entries): canGoBack flips false on unplug and true on replug
        var allDegradedRouter = T.Router()
        for i in 0..<64 {
            allDegradedRouter.open(T.Route(page: .display, object: "S\(i)", anchor: "brightness"))
        }
        allDegradedRouter.open(displayNil)
        let withS63Summary = T.Summary(screens: [screens64[63]], selected: nil)
        precondition(!allDegradedRouter.canGoBack(in: emptySummary), "all-degraded past matching current must report canGoBack == false")
        precondition(allDegradedRouter.canGoBack(in: withS63Summary), "replugging S63 must restore canGoBack == true without prior mutation")
        precondition(allDegradedRouter.peekStep(forward: false, resolve: { $0.resolving(in: withS63Summary) }) == T.Route(page: .display, object: "S63", anchor: "brightness"))
    }

    let name = "MiDisplayTests." + UUID().uuidString
    let defaults = UserDefaults(suiteName: name)!
    defer { defaults.removePersistentDomain(forName: name) }
    defaults.set(42, forKey: "legacy")
    let prefs = T.Preferences(defaults: defaults)
    precondition(prefs.read() == nil && defaults.data(forKey: T.Preferences.key) == nil)
    let data = try! Data(contentsOf: fixtureURL("record.json"))
    defaults.set(data, forKey: T.Preferences.key)
    var record = prefs.read()!
    precondition(record.active.themeId == "hybrid-neumorphism" && record.previous?.appearance == .system)
    record.previous = nil
    precondition(prefs.saveConfirmed(record) && prefs.read() == record)
    for invalid in ["{", String(decoding: data, as: UTF8.self).replacingOccurrences(of: "Version\":1", with: "Version\":2")] {
        let bytes = Data(invalid.utf8)
        defaults.set(bytes, forKey: T.Preferences.key)
        precondition(prefs.read() == nil && !prefs.saveConfirmed(record))
        precondition(defaults.data(forKey: T.Preferences.key) == bytes)
    }

    // C08 / Q5: Full preferences boundary matrix
    do {
        // Explicit "previous": null
        let explicitNull = Data(#"{"recordVersion":1,"active":{"themeId":"liquid-glass","version":"1.0.0","appearance":"light"},"previous":null}"#.utf8)
        defaults.set(explicitNull, forKey: T.Preferences.key)
        let nullRecord = prefs.read()
        precondition(nullRecord != nil && nullRecord?.previous == nil && nullRecord?.active.appearance == .light)

        // Omitted "previous"
        let omittedPrev = Data(#"{"recordVersion":1,"active":{"themeId":"liquid-glass","version":"1.0.0","appearance":"dark"}}"#.utf8)
        defaults.set(omittedPrev, forKey: T.Preferences.key)
        let omittedRecord = prefs.read()
        precondition(omittedRecord != nil && omittedRecord?.previous == nil && omittedRecord?.active.appearance == .dark)

        // Invalid field types and invalid appearance enum
        let invalidPayloads = [
            #"{"recordVersion":"1","active":{"themeId":"a","version":"1","appearance":"dark"}}"#,
            #"{"recordVersion":1,"active":"bad"}"#,
            #"{"recordVersion":1,"active":{"themeId":"a","version":"1","appearance":"dark"},"previous":123}"#,
            #"{"recordVersion":1,"active":{"themeId":42,"version":"1","appearance":"dark"}}"#,
            #"{"recordVersion":1,"active":{"themeId":"a","version":"1","appearance":"midnight"}}"#,
            #"{"recordVersion":1,"active":{"themeId":"","version":"1","appearance":"dark"}}"#,
            #"{"recordVersion":1,"active":{"themeId":"a","version":"1","appearance":"dark"},"previous":{"themeId":"","version":"1","appearance":"light"}}"#,
        ]
        for raw in invalidPayloads {
            let bytes = Data(raw.utf8)
            defaults.set(bytes, forKey: T.Preferences.key)
            precondition(prefs.read() == nil, "must reject invalid JSON: \(raw)")
            precondition(!prefs.saveConfirmed(record), "must refuse overwrite of invalid JSON: \(raw)")
            precondition(defaults.data(forKey: T.Preferences.key) == bytes, "must preserve invalid bytes")
        }

        // Exact 4096-byte valid JSON succeeds; 4097-byte JSON fails without mutating existing bytes
        let encoder = JSONEncoder()
        let template = T.Record(recordVersion: 1, active: .init(themeId: "a", version: "1.0.0", appearance: .dark), previous: nil)
        let templateData = try! encoder.encode(template)
        let extra = 4096 - templateData.count
        precondition(extra > 0)
        let exact4096 = T.Record(
            recordVersion: 1,
            active: .init(themeId: String(repeating: "a", count: 1 + extra), version: "1.0.0", appearance: .dark),
            previous: nil
        )
        let exact4096Bytes = try! encoder.encode(exact4096)
        precondition(exact4096Bytes.count == 4096)
        defaults.removeObject(forKey: T.Preferences.key)
        precondition(prefs.saveConfirmed(exact4096))
        precondition(defaults.data(forKey: T.Preferences.key)?.count == 4096)
        precondition(prefs.read() == exact4096)

        let over4097 = T.Record(
            recordVersion: 1,
            active: .init(themeId: String(repeating: "a", count: 2 + extra), version: "1.0.0", appearance: .dark),
            previous: nil
        )
        let over4097Bytes = try! encoder.encode(over4097)
        precondition(over4097Bytes.count == 4097)
        precondition(!prefs.saveConfirmed(over4097))
        precondition(prefs.read() == exact4096)
        defaults.set(over4097Bytes, forKey: T.Preferences.key)
        precondition(prefs.read() == nil)
        precondition(!prefs.saveConfirmed(record))
        precondition(defaults.data(forKey: T.Preferences.key) == over4097Bytes)

        // Non-Data values (String / Int) rejected and preserved untouched
        defaults.set("not-data", forKey: T.Preferences.key)
        precondition(prefs.read() == nil && !prefs.saveConfirmed(record))
        precondition(defaults.object(forKey: T.Preferences.key) as? String == "not-data")
        defaults.set(123, forKey: T.Preferences.key)
        precondition(prefs.read() == nil && !prefs.saveConfirmed(record))
        precondition(defaults.object(forKey: T.Preferences.key) as? Int == 123)
    }

    precondition(defaults.integer(forKey: "legacy") == 42)

    // P4c Policy: MIDISPLAY_UI_NEW=1 umbrella, default batches=255 (M0..M7), explicit mask override, legacy rescue, candidate isolation, previewOverride
    do {
        let newDefault = T.Policy(["MIDISPLAY_UI_NEW": "1"])
        precondition(newDefault.enabled)
        precondition(newDefault.batches == 255, "MIDISPLAY_UI_NEW=1 must default batches to 255 (M0..M7)")
        precondition(!newDefault.candidate, "candidate must remain strictly gated by MIDISPLAY_UI_THEME=1")
        precondition(newDefault.previewOverride == nil)
        for page in T.Page.allCases {
            precondition(newDefault.permits(page, installed: 255), "default batches=255 must permit \(page.rawValue)")
        }
        precondition(newDefault.permits(.home, installed: 63))
        precondition(newDefault.permits(.theme, installed: 63))
        precondition(newDefault.permits(.display, installed: 63))
        precondition(newDefault.permits(.layout, installed: 63))
        precondition(newDefault.permits(.peer, installed: 63))
        precondition(newDefault.permits(.kvm, installed: 63))
        precondition(newDefault.permits(.clip, installed: 63))
        precondition(newDefault.permits(.files, installed: 63))
        precondition(!newDefault.permits(.layout, installed: 3))
        precondition(!newDefault.permits(.display, installed: 1))
        precondition(!newDefault.permits(.peer, installed: 7))
        precondition(!newDefault.permits(.kvm, installed: 15))
        precondition(!newDefault.permits(.clip, installed: 31))
        precondition(!newDefault.permits(.files, installed: 31))
        precondition(!newDefault.permits(.audio, installed: 63))
        precondition(!newDefault.permits(.io, installed: 63))
        precondition(!newDefault.permits(.startup, installed: 127))
        precondition(!newDefault.permits(.keys, installed: 127))
        precondition(!newDefault.permits(.permissions, installed: 127))
        precondition(!newDefault.permits(.updates, installed: 127))
        precondition(!newDefault.permits(.logs, installed: 127))

        // Rollback to M0-M2 (batches=7)
        let newM0toM2 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "7"])
        precondition(newM0toM2.enabled && newM0toM2.batches == 7)
        precondition(newM0toM2.permits(.layout, installed: 255))
        precondition(!newM0toM2.permits(.peer, installed: 255))
        precondition(!newM0toM2.permits(.kvm, installed: 255))
        precondition(!newM0toM2.permits(.clip, installed: 255))
        precondition(!newM0toM2.permits(.files, installed: 255))

        // Batch 3 only: M0|M1|M3 = 11
        let newM3Only = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "11"])
        precondition(newM3Only.enabled && newM3Only.batches == 11)
        precondition(newM3Only.permits(.peer, installed: 255))
        precondition(!newM3Only.permits(.layout, installed: 255))
        precondition(!newM3Only.permits(.kvm, installed: 255))
        precondition(!newM3Only.permits(.clip, installed: 255))
        precondition(!newM3Only.permits(.files, installed: 255))

        // Through Batch 4: M0|M1|M2|M3|M4 = 31
        let newThroughM4 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "31"])
        precondition(newThroughM4.enabled && newThroughM4.batches == 31)
        precondition(newThroughM4.permits(.layout, installed: 255))
        precondition(newThroughM4.permits(.peer, installed: 255))
        precondition(newThroughM4.permits(.kvm, installed: 255))
        precondition(!newThroughM4.permits(.clip, installed: 255))
        precondition(!newThroughM4.permits(.files, installed: 255))

        // Batch 3 + Batch 5 without M2/M4: M0|M1|M3|M5 = 43
        let newM3M5 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "43"])
        precondition(newM3M5.enabled && newM3M5.batches == 43)
        precondition(newM3M5.permits(.peer, installed: 255))
        precondition(newM3M5.permits(.clip, installed: 255))
        precondition(newM3M5.permits(.files, installed: 255))
        precondition(!newM3M5.permits(.layout, installed: 255))
        precondition(!newM3M5.permits(.kvm, installed: 255))

        // Explicit 63 restricts to M0..M5 (disables Batch 6 & 7)
        let newExplicit63 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "63"])
        precondition(newExplicit63.enabled && newExplicit63.batches == 63)
        precondition(newExplicit63.permits(.files, installed: 63))
        precondition(!newExplicit63.permits(.audio, installed: 255))
        precondition(!newExplicit63.permits(.io, installed: 255))
        precondition(!newExplicit63.permits(.startup, installed: 255))
        precondition(!newExplicit63.permits(.logs, installed: 255))

        // Explicit 75 enables Batch 6 (M0|M1|M3|M6) and disables Batch 7 (plus M2/M4/M5)
        let newBatch6Only75 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "75"])
        precondition(newBatch6Only75.enabled && newBatch6Only75.batches == 75)
        precondition(newBatch6Only75.permits(.home, installed: 255))
        precondition(newBatch6Only75.permits(.display, installed: 255))
        precondition(newBatch6Only75.permits(.peer, installed: 255))
        precondition(newBatch6Only75.permits(.audio, installed: 255))
        precondition(newBatch6Only75.permits(.io, installed: 255))
        precondition(!newBatch6Only75.permits(.layout, installed: 255))
        precondition(!newBatch6Only75.permits(.kvm, installed: 255))
        precondition(!newBatch6Only75.permits(.clip, installed: 255))
        precondition(!newBatch6Only75.permits(.startup, installed: 255))
        precondition(!newBatch6Only75.permits(.updates, installed: 255))

        // Explicit 223 enables Batch 7 (M0..M4|M6|M7) and disables M5 (clip/files)
        let newBatch7NoM5 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "223"])
        precondition(newBatch7NoM5.enabled && newBatch7NoM5.batches == 223)
        precondition(newBatch7NoM5.permits(.audio, installed: 255))
        precondition(newBatch7NoM5.permits(.startup, installed: 255))
        precondition(newBatch7NoM5.permits(.keys, installed: 255))
        precondition(newBatch7NoM5.permits(.permissions, installed: 255))
        precondition(newBatch7NoM5.permits(.updates, installed: 255))
        precondition(newBatch7NoM5.permits(.logs, installed: 255))
        precondition(!newBatch7NoM5.permits(.clip, installed: 255))
        precondition(!newBatch7NoM5.permits(.files, installed: 255))

        // Explicit 127 enables M0..M6 and disables Batch 7
        let newThroughM6 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "127"])
        precondition(newThroughM6.enabled && newThroughM6.batches == 127)
        precondition(newThroughM6.permits(.audio, installed: 255))
        precondition(newThroughM6.permits(.io, installed: 255))
        precondition(!newThroughM6.permits(.startup, installed: 255))
        precondition(!newThroughM6.permits(.logs, installed: 255))

        let newDisableM2 = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "3"])
        precondition(newDisableM2.enabled && newDisableM2.batches == 3)
        precondition(newDisableM2.permits(.home, installed: 255))
        precondition(newDisableM2.permits(.display, installed: 255))
        precondition(!newDisableM2.permits(.layout, installed: 255))

        let newWithExplicitBatch = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "1"])
        precondition(newWithExplicitBatch.enabled && newWithExplicitBatch.batches == 1)
        precondition(newWithExplicitBatch.permits(.home, installed: 255))
        precondition(!newWithExplicitBatch.permits(.display, installed: 255))
        precondition(!newWithExplicitBatch.permits(.layout, installed: 255))

        let newWithInvalidBatch = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "256"])
        precondition(newWithInvalidBatch.enabled && newWithInvalidBatch.batches == 0)
        let newWithBadChars = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_BATCHES": "3a"])
        precondition(newWithBadChars.enabled && newWithBadChars.batches == 0)

        let newWithThemeFlag = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_UI_THEME": "1"])
        precondition(newWithThemeFlag.enabled && newWithThemeFlag.candidate)

        let newWithLegacyZero = T.Policy(["MIDISPLAY_UI_NEW": "1", "MIDISPLAY_LEGACY_UI": "0"])
        precondition(newWithLegacyZero.enabled && newWithLegacyZero.batches == 255)

        let newBlockedByLegacy = T.Policy([
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_P1": "1",
            "MIDISPLAY_UI_BATCHES": "255",
            "MIDISPLAY_UI_THEME": "1",
            "MIDISPLAY_UI_THEME_ID": "hybrid-neumorphism",
            "MIDISPLAY_UI_APPEARANCE": "dark",
            "MIDISPLAY_LEGACY_UI": "1"
        ])
        precondition(!newBlockedByLegacy.enabled)
        precondition(newBlockedByLegacy.batches == 0)
        precondition(!newBlockedByLegacy.candidate)
        precondition(newBlockedByLegacy.previewOverride == nil)

        let newWithPreview = T.Policy([
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME_ID": "hybrid-neumorphism",
            "MIDISPLAY_UI_APPEARANCE": "dark"
        ])
        precondition(newWithPreview.previewOverride?.themeId == "hybrid-neumorphism")
        precondition(newWithPreview.previewOverride?.appearance == .dark)

        let newWithUnknownTheme = T.Policy([
            "MIDISPLAY_UI_NEW": "1",
            "MIDISPLAY_UI_THEME_ID": "non-existent",
            "MIDISPLAY_UI_APPEARANCE": "midnight"
        ])
        precondition(newWithUnknownTheme.previewOverride == nil)

        // P1 without MIDISPLAY_UI_NEW retains exact batches=0 default
        let p1Only = T.Policy(["MIDISPLAY_UI_P1": "1"])
        precondition(p1Only.enabled && p1Only.batches == 0 && !p1Only.candidate)
    }

    // N3: minimumBrightness & normalizeScreenBrightness contract
    do {
        precondition(T.minimumBrightness(for: "builtin:LCD") == 0)
        precondition(T.minimumBrightness(for: "external:HDMI-1") == 1)
        precondition(T.minimumBrightness(for: "smart:1234") == 1)
        precondition(T.minimumBrightness(for: "") == 1)

        // Offline always returns nil (even when sleeping or raw value present)
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: false, sleeping: false, rawBrightness: 50, hasKnownReading: true) == nil)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: false, sleeping: true, rawBrightness: 0, hasKnownReading: true) == nil)

        // Online + sleeping returns 0 regardless of raw reading
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: true, rawBrightness: nil, hasKnownReading: false) == 0)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: true, rawBrightness: 45, hasKnownReading: true) == 0)
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: true, rawBrightness: 20, hasKnownReading: true) == 0)

        // Unknown reading never renders default 0 as 0%
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: false, rawBrightness: 0, hasKnownReading: false) == nil)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: 0, hasKnownReading: false) == nil)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: nil, hasKnownReading: true) == nil)

        // Builtin allows 0...100; rejects out-of-range
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: false, rawBrightness: 0, hasKnownReading: true) == 0)
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: false, rawBrightness: 100, hasKnownReading: true) == 100)
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: false, rawBrightness: -1, hasKnownReading: true) == nil)
        precondition(T.normalizeScreenBrightness(id: "builtin:LCD", online: true, sleeping: false, rawBrightness: 101, hasKnownReading: true) == nil)

        // Non-builtin rejects 0 while !sleeping; allows 1...100
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: 0, hasKnownReading: true) == nil)
        precondition(T.normalizeScreenBrightness(id: "smart:S1", online: true, sleeping: false, rawBrightness: 0, hasKnownReading: true) == nil)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: 1, hasKnownReading: true) == 1)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: 100, hasKnownReading: true) == 100)
        precondition(T.normalizeScreenBrightness(id: "external:A", online: true, sleeping: false, rawBrightness: 101, hasKnownReading: true) == nil)
    }

    // Store.dispatch(.selectScreen) validation (empty / duplicate / missing / sink failure / valid)
    do {
        let selStore = T.Store(session: 21)
        var selectedLog: [String] = []
        var allowSelectSink = true
        let selSink: (T.Action) -> Bool = { action in
            if case .selectScreen(let id) = action {
                selectedLog.append(id)
                return allowSelectSink
            }
            return false
        }
        let s = T.Summary(
            screens: [
                T.Screen(id: "", name: "Empty", online: true, brightness: 50),
                T.Screen(id: "dup", name: "Dup1", online: true, brightness: 50),
                T.Screen(id: "dup", name: "Dup2", online: true, brightness: 60),
                T.Screen(id: "external:A", name: "Desk", online: true, brightness: 55),
                T.Screen(id: "external:OFF", name: "Off", online: false, brightness: nil)
            ],
            selected: "external:A"
        )
        precondition(selStore.receive(s, session: 21, sequence: 1))
        precondition(selStore.dispatch(selStore.request(.selectScreen("")), to: selSink) == .unavailable)
        precondition(selStore.dispatch(selStore.request(.selectScreen("dup")), to: selSink) == .unavailable)
        precondition(selStore.dispatch(selStore.request(.selectScreen("missing")), to: selSink) == .unavailable)
        precondition(selectedLog.isEmpty)

        precondition(selStore.dispatch(selStore.request(.selectScreen("external:OFF")), to: selSink) == .accepted)
        precondition(selectedLog == ["external:OFF"])
        // Accepted command must not mutate summary directly before receive()
        precondition(selStore.summary.selected == "external:A")

        allowSelectSink = false
        precondition(selStore.dispatch(selStore.request(.selectScreen("external:A")), to: selSink) == .unavailable)
        precondition(selectedLog == ["external:OFF", "external:A"])
    }

    print("UITransition Swift tests passed")
}
