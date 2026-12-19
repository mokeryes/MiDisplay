import Foundation

func runUITransitionTests() {
    typealias T = UITransition
    let all = ["MIDISPLAY_UI_P1":"1", "MIDISPLAY_UI_BATCHES":"255", "MIDISPLAY_UI_THEME":"1"]
    let policy = T.Policy(all)
    var rescue = all
    rescue["MIDISPLAY_LEGACY_UI"] = "1"
    let safe = T.Policy(rescue)
    precondition(!T.Policy([:]).enabled && !safe.enabled && !safe.candidate)
    precondition(T.Policy(["MIDISPLAY_UI_P1":"1", "MIDISPLAY_UI_BATCHES":"256"]).batches == 0)

    let routes = try! String(contentsOfFile: "tests/ui-transition/routes.tsv", encoding: .utf8)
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

    let name = "MiDisplayTests." + UUID().uuidString
    let defaults = UserDefaults(suiteName: name)!
    defer { defaults.removePersistentDomain(forName: name) }
    defaults.set(42, forKey: "legacy")
    let prefs = T.Preferences(defaults: defaults)
    precondition(prefs.read() == nil && defaults.data(forKey: T.Preferences.key) == nil)
    let data = try! Data(contentsOf: URL(fileURLWithPath: "tests/ui-transition/record.json"))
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
    precondition(defaults.integer(forKey: "legacy") == 42)
    print("UITransition Swift tests passed")
}
