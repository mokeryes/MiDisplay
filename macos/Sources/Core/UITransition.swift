import Foundation

// Value-only contract. The owner serializes events on the UI thread.
enum UITransition {
    enum Pane: String { case monitors, synergy, audio, general }
    enum Page: String, CaseIterable {
        case home, display, layout, peer, kvm, clip, files, audio, io, theme
        case startup, keys, permissions, updates, logs

        var batch: Int {
            switch self {
            case .home, .theme: return 0
            case .display: return 1
            case .layout: return 2
            case .peer: return 3
            case .kvm: return 4
            case .clip, .files: return 5
            case .audio, .io: return 6
            default: return 7
            }
        }
        var legacy: Pane {
            switch self {
            case .home, .display, .layout: return .monitors
            case .peer, .kvm, .clip, .files: return .synergy
            case .audio, .io: return .audio
            default: return .general
            }
        }
    }

    struct ThemePreviewOverride: Equatable {
        let themeId: String?
        let appearance: Selection.Appearance?

        static func parse(_ env: [String: String], enabled: Bool) -> ThemePreviewOverride? {
            guard enabled else { return nil }
            let rawThemeId = env["MIDISPLAY_UI_THEME_ID"]
            let themeId: String?
            if rawThemeId == "liquid-glass" || rawThemeId == "hybrid-neumorphism" {
                themeId = rawThemeId
            } else {
                themeId = nil
            }
            let appearance = env["MIDISPLAY_UI_APPEARANCE"].flatMap { Selection.Appearance(rawValue: $0) }
            guard themeId != nil || appearance != nil else { return nil }
            return ThemePreviewOverride(themeId: themeId, appearance: appearance)
        }
    }

    struct Policy {
        let enabled: Bool
        let batches: UInt8
        let candidate: Bool
        let previewOverride: ThemePreviewOverride?
        init(_ env: [String: String]) {
            let legacyAllowed = ["", "0"].contains(env["MIDISPLAY_LEGACY_UI"] ?? "")
            let p1Enabled = env["MIDISPLAY_UI_P1"] == "1"
            let newEnabled = env["MIDISPLAY_UI_NEW"] == "1"
            enabled = legacyAllowed && (p1Enabled || newEnabled)
            let mask = env["MIDISPLAY_UI_BATCHES", default: ""]
            if !enabled {
                batches = 0
            } else if !mask.isEmpty {
                batches = mask.utf8.allSatisfy({ (48...57).contains($0) }) ? UInt8(mask) ?? 0 : 0
            } else if newEnabled {
                batches = 255 // M0..M7 (bits 0..7): all 15 targets
            } else {
                batches = 0
            }
            candidate = enabled && env["MIDISPLAY_UI_THEME"] == "1"
            previewOverride = ThemePreviewOverride.parse(env, enabled: enabled)
        }
        // Transitive prerequisites M0..M7, including the requested module.
        func permits(_ page: Page, installed: UInt8) -> Bool {
            let required: UInt8 = [1, 3, 7, 11, 31, 43, 75, 223][page.batch]
            return enabled && (batches & installed & required) == required
        }

    }

    // N3 brightness floor and unknown-reading contract.
    static func minimumBrightness(for id: String) -> Int {
        id.hasPrefix("builtin:") ? 0 : 1
    }

    static func normalizeScreenBrightness(
        id: String,
        online: Bool,
        sleeping: Bool,
        rawBrightness: Int?,
        hasKnownReading: Bool
    ) -> Int? {
        guard online else { return nil }
        if sleeping { return 0 }
        guard hasKnownReading, let value = rawBrightness else { return nil }
        let minimum = minimumBrightness(for: id)
        return (minimum...100).contains(value) ? value : nil
    }

    struct Route: Equatable {
        let page: Page
        var object: String? = nil
        var anchor: String? = nil

        func resolving(in summary: Summary) -> Route {
            if let id = object, [.display, .layout].contains(page), summary.target(id) == nil {
                return Route(page: page)
            }
            return self
        }
    }
    struct Router {
        static let maxHistory = 64
        private(set) var current = Route(page: .home)
        private var past: [Route] = []
        private var future: [Route] = []
        mutating func clearMissingTarget() { current = Route(page: current.page) }
        mutating func open(_ destination: Route) {
            guard destination != current else { return }
            if past.count == Self.maxHistory { past.removeFirst() }
            past.append(current)
            current = destination
            future.removeAll()
        }
        func peekStep(forward: Bool, resolve: (Route) -> Route = { $0 }) -> Route? {
            let candidates = forward ? future : past
            for candidate in candidates.reversed() {
                if resolve(candidate) != current {
                    return candidate
                }
            }
            return nil
        }
        func canStep(forward: Bool, resolve: (Route) -> Route = { $0 }) -> Bool {
            peekStep(forward: forward, resolve: resolve) != nil
        }
        func canGoBack(in summary: Summary) -> Bool {
            canStep(forward: false, resolve: { $0.resolving(in: summary) })
        }
        func canGoForward(in summary: Summary) -> Bool {
            canStep(forward: true, resolve: { $0.resolving(in: summary) })
        }
        @discardableResult
        mutating func step(forward: Bool, resolve: (Route) -> Route = { $0 }) -> Bool {
            if forward {
                while let candidate = future.popLast() {
                    let resolved = resolve(candidate)
                    guard resolved != current else { continue }
                    if past.count == Self.maxHistory { past.removeFirst() }
                    past.append(current)
                    current = resolved
                    return true
                }
                return false
            } else {
                while let candidate = past.popLast() {
                    let resolved = resolve(candidate)
                    guard resolved != current else { continue }
                    future.append(current)
                    current = resolved
                    return true
                }
                return false
            }
        }
    }

    // Register complete batches only. A presenter owns the request once selected.
    // In particular, never retry through the old UI after a new presenter fails.
    final class Presenters {
        typealias Presenter = (Route) -> Bool
        private var handlers: [Int: Presenter] = [:]
        func register(batch: Int, _ handler: Presenter?) {
            guard (0...7).contains(batch) else { return }
            handlers[batch] = handler
        }
        func present(_ route: Route, policy: Policy, fallback: (Pane) -> Bool) -> Bool {
            let installed = handlers.keys.reduce(UInt8(0)) { $0 | (1 << $1) }
            if policy.permits(route.page, installed: installed), let handler = handlers[route.page.batch] {
                return handler(route)
            }
            return fallback(route.page.legacy)
        }
    }

    struct Screen: Equatable {
        let id: String
        let name: String
        let online: Bool
        let brightness: Int?
        var sleeping = false
    }
    struct Summary: Equatable {
        var screens: [Screen] = []
        var selected: String? = nil
        var connected = false
        var transfers = 0
        var outputs = 0

        func target(_ id: String) -> Screen? {
            guard !id.isEmpty else { return nil }
            let matches = screens.filter { $0.id == id }
            return matches.count == 1 ? matches.first : nil
        }
    }

    enum Action: Equatable {
        case open(Route), back, forward, refresh
        case selectScreen(String)
        case brightness(String, Int)
    }
    struct Request {
        let session: UInt64
        let sequence: UInt64
        let revision: UInt64
        let action: Action
    }
    enum Result { case accepted, stale, unavailable }

    final class Store {
        let session: UInt64
        private(set) var summary = Summary()
        private(set) var router = Router()
        private(set) var revision: UInt64 = 0
        private var received: UInt64 = 0
        private var issued: UInt64 = 0
        private var consumed: UInt64 = 0
        private var nextToken: UInt64 = 0
        private var listeners: [String: (token: UInt64, callback: (Summary) -> Void)] = [:]

        init(session: UInt64) { self.session = session }

        // One subscription per presentation, including across repeated openings.
        func observe(_ key: String, _ listener: ((Summary) -> Void)?) {
            if let listener {
                nextToken += 1
                listeners[key] = (token: nextToken, callback: listener)
            } else {
                listeners.removeValue(forKey: key)
            }
        }

        @discardableResult
        func receive(_ value: Summary, session: UInt64, sequence: UInt64) -> Bool {
            guard session == self.session, sequence > received else { return false }
            received = sequence
            guard revision == 0 || value != summary else { return true }
            summary = value
            revision += 1
            let version = revision
            let snapshot = listeners
                .map { (key: $0.key, token: $0.value.token) }
                .sorted { $0.token < $1.token }
            for item in snapshot {
                guard revision == version else { break }
                guard let entry = listeners[item.key], entry.token == item.token else { continue }
                entry.callback(value)
            }
            return true
        }

        func request(_ action: Action) -> Request {
            issued += 1
            return Request(session: session, sequence: issued, revision: revision, action: action)
        }

        // An accepted command is not a device acknowledgement. Only receive() updates state.
        func dispatch(_ request: Request, to sink: (Action) -> Bool) -> Result {
            guard request.session == session, request.sequence <= issued,
                  request.sequence > consumed else { return .stale }
            consumed = request.sequence
            var next = router
            switch request.action {
            case .open(let rawRoute):
                let target = rawRoute.resolving(in: summary)
                next.open(target)
                guard sink(.open(target)) else { return .unavailable }
                router = next
                return .accepted
            case .back:
                guard next.step(forward: false, resolve: { $0.resolving(in: summary) }),
                      sink(.open(next.current)) else { return .unavailable }
                router = next
                return .accepted
            case .forward:
                guard next.step(forward: true, resolve: { $0.resolving(in: summary) }),
                      sink(.open(next.current)) else { return .unavailable }
                router = next
                return .accepted
            case .refresh:
                return sink(.refresh) ? .accepted : .unavailable
            case .selectScreen(let id):
                guard summary.target(id) != nil else { return .unavailable }
                return sink(.selectScreen(id)) ? .accepted : .unavailable
            case .brightness(let id, let value):
                guard request.revision == revision else { return .stale }
                let minimum = UITransition.minimumBrightness(for: id)
                guard (minimum...100).contains(value), summary.selected == id,
                      let screen = summary.target(id), screen.online, !screen.sleeping,
                      screen.brightness != nil else { return .unavailable }
                return sink(request.action) ? .accepted : .unavailable
            }
        }
    }

    // Only the theme coordinator may persist a confirmed selection. No startup writes.
    struct Selection: Codable, Equatable {
        enum Appearance: String, Codable { case system, light, dark }
        let themeId: String
        let version: String
        let appearance: Appearance
        var valid: Bool { !themeId.isEmpty && !version.isEmpty }
    }
    struct Record: Codable, Equatable {
        let recordVersion: Int
        let active: Selection
        var previous: Selection? = nil
    }
    struct Preferences {
        static let key = "MiDisplay.UI.ThemeRecord"
        let defaults: UserDefaults

        enum RecordInspection: Equatable {
            case absent
            case valid(Record)
            case futureVersion(Int)
            case corrupted
        }

        func read() -> Record? {
            guard let data = defaults.data(forKey: Self.key), data.count <= 4096,
                  let record = try? JSONDecoder().decode(Record.self, from: data),
                  record.recordVersion == 1, record.active.valid, record.previous?.valid != false else { return nil }
            return record
        }

        /// Non-destructive startup inspection distinguishing absent, valid v1, future recordVersion (>1), and corrupted payloads.
        func inspect() -> RecordInspection {
            guard let rawObj = defaults.object(forKey: Self.key) else {
                return .absent
            }
            if let valid = read() {
                return .valid(valid)
            }
            if let data = rawObj as? Data,
               data.count <= 4096,
               let json = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
               let version = json["recordVersion"] as? Int,
               version > 1 {
                return .futureVersion(version)
            }
            return .corrupted
        }

        func saveConfirmed(_ value: Record) -> Bool {
            guard value.recordVersion == 1, value.active.valid, value.previous?.valid != false,
                  defaults.object(forKey: Self.key) == nil || read() != nil,
                  let data = try? JSONEncoder().encode(value), data.count <= 4096 else { return false }
            defaults.set(data, forKey: Self.key)
            return read() == value
        }
    }
}
