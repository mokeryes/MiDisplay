import Foundation
import Combine

/// One adapter per running status item. Never constructs AppState or a window.
@MainActor
final class UITransitionAdapter {
    private let state: AppState
    let policy: UITransition.Policy
    let presenters = UITransition.Presenters()
    let store = UITransition.Store(session: UInt64.random(in: 1...UInt64.max))
    let preferences = UITransition.Preferences(defaults: .standard)
    let startupRecord: UITransition.Record?
    private enum ControllerKey: Hashable {
        case smart(UUID)
        case external(UUID)
    }
    private struct DisplaySubscription {
        weak var controller: AnyObject?
        let cancellable: AnyCancellable
    }
    private var displaySubscriptions: [ControllerKey: DisplaySubscription] = [:]
    private var sequence: UInt64 = 0
    private var subscription: AnyCancellable?

    init(state: AppState, policy: UITransition.Policy) {
        self.state = state
        self.policy = policy
        startupRecord = preferences.read()
        subscription = state.objectWillChange
            .throttle(for: .milliseconds(16), scheduler: DispatchQueue.main, latest: true)
            .sink { [weak self] _ in
                Task { @MainActor [weak self] in self?.synchronize() }
            }
        synchronize()
    }

    func synchronize() {
        // Nested publications are not guaranteed to propagate through AppState.
        var active: [ControllerKey: DisplaySubscription] = [:]
        func watch(key: ControllerKey, controller: AnyObject, changes: ObservableObjectPublisher) {
            if let existing = displaySubscriptions[key], existing.controller === controller {
                active[key] = existing
                return
            }
            let cancellable = changes
                .throttle(for: .milliseconds(16), scheduler: DispatchQueue.main, latest: true)
                .sink { [weak self] _ in
                    Task { @MainActor [weak self] in self?.synchronize() }
                }
            active[key] = DisplaySubscription(controller: controller, cancellable: cancellable)
        }
        var summary = UITransition.Summary()
        let selection = state.activePanelSelection
        for monitor in state.controllers {
            watch(key: .smart(monitor.id), controller: monitor, changes: monitor.objectWillChange)
            let id = "smart:" + monitor.id.uuidString
            let value = monitor.backlight
            summary.screens.append(.init(id: id, name: monitor.profile.displayName,
                online: monitor.online, brightness: monitor.online && (0...100).contains(value) ? Int(value.rounded()) : nil,
                sleeping: monitor.isScreenOff))
            if case .smart(let key)? = selection, key == monitor.id { summary.selected = id }
        }
        for monitor in state.externalControllers {
            watch(key: .external(monitor.id), controller: monitor, changes: monitor.objectWillChange)
            let id = monitor.displayKey.isEmpty ? "" : "external:" + monitor.displayKey
            let value = monitor.brightness
            let online = monitor.online
            summary.screens.append(.init(id: id, name: monitor.displayName, online: online,
                brightness: online && (0...100).contains(value) ? Int(value.rounded()) : nil,
                sleeping: monitor.isScreenOff))
            if case .external(let key)? = selection, key == monitor.displayId { summary.selected = id }
        }
        displaySubscriptions = active
        for screen in state.builtinNativeDisplays {
            let id = screen.displayUUID.map { $0.isEmpty ? "" : "builtin:" + $0 } ?? ""
            summary.screens.append(.init(id: id, name: screen.name, online: screen.isOnline,
                brightness: state.builtinBrightnessByDisplayId[screen.id]))
            if case .builtin(let key)? = selection, key == screen.id { summary.selected = id }
        }
        if let id = summary.selected, summary.target(id) == nil { summary.selected = nil }
        summary.connected = state.peerLink.isConnected
        summary.transfers = state.clipboardSync.transfers.count
        summary.outputs = state.audioMixer.outputs.count
        sequence += 1
        store.receive(summary, session: store.session, sequence: sequence)
    }

    @discardableResult
    func send(_ action: UITransition.Action) -> UITransition.Result {
        synchronize()
        return store.dispatch(store.request(action)) { command in
            switch command {
            case .refresh: state.refreshAll()
            case .open(let route):
                return presenters.present(route, policy: policy) { pane in
                    switch pane {
                    case .monitors: state.openSettings(pane: .monitors)
                    case .synergy: state.openSettings(pane: .synergy)
                    case .audio: state.openSettings(pane: .audio)
                    case .general: state.openSettings(pane: .general)
                    }
                    return true
                }
            default: return false // Device writes remain exclusively on the existing path.
            }
            return true
        }
    }
}
