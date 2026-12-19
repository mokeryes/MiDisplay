import AppKit
import Combine
import Foundation

/// One adapter per running status item. Never constructs AppState or a window on init.
@MainActor
final class UITransitionAdapter: ObservableObject {
    let state: AppState
    let policy: UITransition.Policy
    let presenters = UITransition.Presenters()
    let store = UITransition.Store(session: UInt64.random(in: 1...UInt64.max))
    let preferences = UITransition.Preferences(defaults: .standard)
    let startupRecord: UITransition.Record?
    let themeRuntime: UIP3ThemeRuntime

    @Published var shellSession = UIP3Shell.QuickPanelSession()
    @Published var navState = UIP3Shell.ControlCenterNavState()
    @Published var brightnessFlow = UIP3Shell.BrightnessFlowController()
    @Published var activeDragNotice: String? = nil
    @Published private(set) var summary: UITransition.Summary = .init()
    @Published private(set) var currentRoute: UITransition.Route = .init(page: .home)
    @Published private(set) var canGoBack: Bool = false
    @Published private(set) var canGoForward: Bool = false

    private enum ControllerKey: Hashable {
        case smart(UUID)
        case external(UUID)
    }

    private struct DisplaySubscription {
        weak var controller: AnyObject?
        let cancellable: AnyCancellable
    }

    private var installedBatchMask: UInt8 = 0
    private var displaySubscriptions: [ControllerKey: DisplaySubscription] = [:]
    private var sequence: UInt64 = 0
    private var subscription: AnyCancellable?
    private var themeCancellable: AnyCancellable?

    // Mirror history depth synced strictly with store.router outcomes (past/future are private on UITransition.Router).
    private var historyPast: [UITransition.Route] = []
    private var historyFuture: [UITransition.Route] = []
    private var pendingFromQuickPanel: Bool = false

    init(state: AppState, policy: UITransition.Policy) {
        self.state = state
        self.policy = policy
        let record = preferences.read()
        self.startupRecord = record
        self.themeRuntime = UIP3ThemeRuntime(policy: policy, startupRecord: record)

        registerMigratedPresenters()

        themeCancellable = themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                self?.objectWillChange.send()
            }

        subscription = state.objectWillChange
            .throttle(for: .milliseconds(16), scheduler: DispatchQueue.main, latest: true)
            .sink { [weak self] _ in
                Task { @MainActor [weak self] in self?.synchronize() }
            }

        synchronize()
    }

    // MARK: - Feature Gate & Capabilities

    var isNewShellEnabled: Bool {
        policy.permits(.home, installed: installedBatchMask)
    }

    var isDisplayDetailEnabled: Bool {
        policy.permits(.display, installed: installedBatchMask)
    }

    func isPageMigratedInP3(_ page: UITransition.Page) -> Bool {
        UIP3Shell.ControlCenterNavState.isMigratedInP3(
            page,
            policy: policy,
            installed: installedBatchMask
        )
    }

    private func registerMigratedPresenters() {
        // Batch 0 (M0): Desktop Overview (.home) & Theme Center Skeleton (.theme)
        registerBatch(0) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 1 (M1): P3 Display Brightness Detail (.display)
        registerBatch(1) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batches 2..7 remain unregistered so Presenters transparently falls back to legacy SettingsPanelController.
    }

    private func registerBatch(_ batch: Int, _ handler: @escaping UITransition.Presenters.Presenter) {
        guard (0...7).contains(batch) else { return }
        presenters.register(batch: batch, handler)
        installedBatchMask |= (1 << batch)
    }

    private func presentInControlCenter(_ rawRoute: UITransition.Route) -> Bool {
        let fromQuickPanel = pendingFromQuickPanel
        let previous = currentRoute
        let resolved = navState.resolveMissingTargetIfNeeded(rawRoute, in: store.summary)
        navState.recordCommittedRoute(
            resolved,
            fromQuickPanel: fromQuickPanel,
            previousRoute: fromQuickPanel ? nil : (previous == resolved ? nil : previous)
        )
        if resolved.page == .display,
           let targetId = resolved.object,
           store.summary.target(targetId) != nil,
           store.summary.selected != targetId {
            _ = selectScreenInAppState(id: targetId)
            synchronize()
        }
        currentRoute = resolved
        UIP3ControlCenterWindowController.shared.show(
            adapter: self,
            state: state,
            route: resolved,
            fromQuickPanel: fromQuickPanel
        )
        return true
    }

    // MARK: - State Synchronization (N3 Normalized Brightness + §4.2 Hotplug Lock)

    func synchronize() {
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

        var nextSummary = UITransition.Summary()
        let selection = state.activePanelSelection

        for monitor in state.controllers {
            watch(key: .smart(monitor.id), controller: monitor, changes: monitor.objectWillChange)
            let id = "smart:" + monitor.id.uuidString
            let rawBrightness = monitor.hasKnownBacklight ? Int(monitor.backlight.rounded()) : nil
            let normalized = UITransition.normalizeScreenBrightness(
                id: id,
                online: monitor.online,
                sleeping: monitor.isScreenOff,
                rawBrightness: rawBrightness,
                hasKnownReading: monitor.hasKnownBacklight
            )
            nextSummary.screens.append(
                .init(
                    id: id,
                    name: state.resolvedMonitorName(for: monitor),
                    online: monitor.online,
                    brightness: normalized,
                    sleeping: monitor.isScreenOff
                )
            )
            if case .smart(let key)? = selection, key == monitor.id {
                nextSummary.selected = id
            }
        }

        for monitor in state.externalControllers {
            watch(key: .external(monitor.id), controller: monitor, changes: monitor.objectWillChange)
            let id = monitor.displayKey.isEmpty ? "" : "external:" + monitor.displayKey
            let hasKnown = monitor.hasProbedOnce
            let rawBrightness = hasKnown ? Int(monitor.brightness.rounded()) : nil
            let normalized = UITransition.normalizeScreenBrightness(
                id: id,
                online: monitor.online,
                sleeping: monitor.isScreenOff,
                rawBrightness: rawBrightness,
                hasKnownReading: hasKnown
            )
            nextSummary.screens.append(
                .init(
                    id: id,
                    name: monitor.displayName,
                    online: monitor.online,
                    brightness: normalized,
                    sleeping: monitor.isScreenOff
                )
            )
            if case .external(let key)? = selection, key == monitor.displayId {
                nextSummary.selected = id
            }
        }
        displaySubscriptions = active

        for screen in state.builtinNativeDisplays {
            let id = screen.displayUUID.map { $0.isEmpty ? "" : "builtin:" + $0 } ?? ""
            let cached = state.builtinBrightnessByDisplayId[screen.id]
            let normalized = UITransition.normalizeScreenBrightness(
                id: id,
                online: screen.isOnline,
                sleeping: false,
                rawBrightness: cached,
                hasKnownReading: cached != nil
            )
            nextSummary.screens.append(
                .init(
                    id: id,
                    name: screen.name,
                    online: screen.isOnline,
                    brightness: normalized,
                    sleeping: false
                )
            )
            if case .builtin(let key)? = selection, key == screen.id {
                nextSummary.selected = id
            }
        }

        if let id = nextSummary.selected, nextSummary.target(id) == nil {
            nextSummary.selected = nil
        }
        nextSummary.connected = state.peerLink.isConnected
        nextSummary.transfers = state.clipboardSync.transfers.count
        nextSummary.outputs = state.audioMixer.outputs.count

        sequence += 1
        store.receive(nextSummary, session: store.session, sequence: sequence)

        if summary != store.summary {
            summary = store.summary
        }

        if let interrupt = brightnessFlow.handleSummaryUpdate(store.summary, revision: store.revision) {
            handleDragInterruption(interrupt)
        }
    }

    private func handleDragInterruption(_ event: UIP3Shell.BrightnessFlowController.DragInterruptEvent) {
        themeRuntime.endInteraction()
        switch event {
        case .deviceUnavailable(let lockedId, let reason):
            // Stop active device drag preview without flushing a write to any replacement or sleeping display.
            if reason != .sleeping {
                cancelControllerDrag(for: lockedId)
            }
            switch reason {
            case .missingOrDuplicate:
                activeDragNotice = "目标显示器已断开或发生变化，已中止当前亮度调节，未写入其他屏幕。"
            case .offline:
                activeDragNotice = "目标显示器已离线，已中止当前亮度调节。"
            case .sleeping:
                activeDragNotice = "目标显示器已进入休眠，已中止当前亮度调节。"
            }
        }
    }

    private func cancelControllerDrag(for screenId: String) {
        if let monitor = uniqueSmartController(for: screenId) {
            if !monitor.online {
                monitor.cancelActiveDrags()
            }
        } else if let ext = uniqueExternalController(for: screenId) {
            ext.cancelActiveDrags()
        }
    }

    // MARK: - Quick Panel & Control Center Lifecycle Helpers

    func onQuickPanelOpened(explicitTab: UIP3Shell.QuickTab? = nil) {
        _ = shellSession.open(explicitTab: explicitTab)
        synchronize()
    }

    func onQuickPanelDismissed() {
        cancelActiveBrightnessDrag(reason: .cancelled)
        shellSession.dismiss()
    }

    func selectQuickTab(_ tab: UIP3Shell.QuickTab) {
        guard shellSession.activeTab != tab else { return }
        shellSession.selectTab(tab)
    }

    @discardableResult
    func openControlCenter(
        explicitRoute: UITransition.Route? = nil,
        fromQuickPanel: Bool = false
    ) -> UITransition.Result {
        let target = navState.resolveOpenRoute(explicit: explicitRoute)
        return navigate(to: target, fromQuickPanel: fromQuickPanel)
    }

    @discardableResult
    func navigate(
        to route: UITransition.Route,
        fromQuickPanel: Bool = false
    ) -> UITransition.Result {
        pendingFromQuickPanel = fromQuickPanel
        defer { pendingFromQuickPanel = false }
        return send(.open(route))
    }

    func returnToSource() {
        if navState.openedFromQuickPanel {
            MenuBarController.shared?.openMainPanel()
            return
        }
        if let source = navState.sourceReturnRoute {
            _ = send(.open(source))
        } else if canGoBack {
            _ = send(.back)
        }
    }

    func dismissActiveDragNotice() {
        activeDragNotice = nil
    }

    func dismissMissingTargetNotice() {
        navState.missingTargetNotice = nil
    }

    // MARK: - Command Dispatch

    @discardableResult
    func send(_ action: UITransition.Action) -> UITransition.Result {
        synchronize()
        let previousRoute = store.router.current
        let result = store.dispatch(store.request(action)) { command in
            switch command {
            case .refresh:
                state.refreshAll()
                return true

            case .selectScreen(let id):
                return selectScreenInAppState(id: id)

            case .brightness(let id, let value):
                return applyCommittedBrightness(value, to: id)

            case .open(let route):
                // D04: Presenters owns the route once a registered batch handler is invoked.
                return presenters.present(route, policy: policy) { pane in
                    MenuBarController.shared?.closePanel()
                    switch pane {
                    case .monitors: state.openSettings(pane: .monitors)
                    case .synergy: state.openSettings(pane: .synergy)
                    case .audio: state.openSettings(pane: .audio)
                    case .general: state.openSettings(pane: .general)
                    }
                    return true
                }

            case .back, .forward:
                return false
            }
        }

        if result == .accepted {
            switch action {
            case .open:
                let nextRoute = store.router.current
                if nextRoute != previousRoute {
                    if historyPast.count == UITransition.Router.maxHistory {
                        historyPast.removeFirst()
                    }
                    historyPast.append(previousRoute)
                    historyFuture.removeAll()
                }
                currentRoute = nextRoute
                updateNavigationAvailability()
            case .back:
                let nextRoute = store.router.current
                if !historyPast.isEmpty {
                    _ = historyPast.popLast()
                }
                if nextRoute != previousRoute {
                    historyFuture.append(previousRoute)
                }
                currentRoute = nextRoute
                updateNavigationAvailability()
            case .forward:
                let nextRoute = store.router.current
                if !historyFuture.isEmpty {
                    _ = historyFuture.popLast()
                }
                if nextRoute != previousRoute {
                    if historyPast.count == UITransition.Router.maxHistory {
                        historyPast.removeFirst()
                    }
                    historyPast.append(previousRoute)
                }
                currentRoute = nextRoute
                updateNavigationAvailability()
            case .selectScreen, .brightness, .refresh:
                synchronize()
            }
        }
        return result
    }

    private func updateNavigationAvailability() {
        canGoBack = !historyPast.isEmpty
        canGoForward = !historyFuture.isEmpty
    }

    // MARK: - Brightness Drag Lifecycle (Display-02 / Base-06 / §4.2 Hotplug Lock)

    @discardableResult
    func beginBrightnessDrag(targetId: String) -> Bool {
        synchronize()
        guard store.summary.target(targetId) != nil else { return false }
        if store.summary.selected != targetId {
            _ = selectScreenInAppState(id: targetId)
            synchronize()
        }
        guard brightnessFlow.beginDrag(
            targetId: targetId,
            summary: store.summary,
            revision: store.revision
        ) else {
            return false
        }
        activeDragNotice = nil
        themeRuntime.beginInteraction()
        if let ext = uniqueExternalController(for: targetId) {
            ext.beginBrightnessDrag()
        }
        return true
    }

    func previewBrightness(_ value: Double) {
        guard let lockedId = brightnessFlow.dragLock?.targetId else { return }
        guard let clamped = brightnessFlow.preview(value: value, summary: store.summary) else {
            themeRuntime.endInteraction()
            activeDragNotice = "目标显示器状态已变化，已中止当前亮度调节。"
            return
        }
        applyPreviewBrightness(clamped, to: lockedId)
    }

    func commitBrightness(
        _ value: Double,
        reason: UITheme.RangeEndReason,
        fallbackTargetId: String? = nil
    ) {
        // Step buttons (+/-) and keyboard arrow steps emit .keyboard directly without onBegin.
        if reason == .keyboard && brightnessFlow.dragLock == nil {
            guard let targetId = fallbackTargetId ?? store.summary.selected,
                  let screen = store.summary.target(targetId),
                  screen.online,
                  !screen.sleeping,
                  screen.brightness != nil,
                  value.isFinite else {
                return
            }
            let minimum = UITransition.minimumBrightness(for: targetId)
            let clamped = min(max(Int(value.rounded()), minimum), 100)
            if store.summary.selected != targetId {
                _ = selectScreenInAppState(id: targetId)
                synchronize()
            }
            _ = send(.brightness(targetId, clamped))
            return
        }

        let lockedId = brightnessFlow.dragLock?.targetId
        themeRuntime.endInteraction()
        let committed = brightnessFlow.commit(
            value: value,
            reason: reason,
            summary: store.summary
        )
        guard let lockedId, let committed else {
            // Cancelled, captureLost, or interrupted by hotplug -> emit ZERO device writes.
            return
        }
        if store.summary.selected != lockedId {
            _ = selectScreenInAppState(id: lockedId)
            synchronize()
        }
        _ = send(.brightness(lockedId, committed))
    }

    func cancelActiveBrightnessDrag(reason: UITheme.RangeEndReason = .cancelled) {
        guard let lockedId = brightnessFlow.dragLock?.targetId else { return }
        brightnessFlow.cancelDrag(reason: reason)
        themeRuntime.endInteraction()
        cancelControllerDrag(for: lockedId)
    }

    // MARK: - Screen Lookup & Strict Unique-ID Routing

    func screenTransportLabel(for screenId: String) -> String {
        if let monitor = uniqueSmartController(for: screenId) {
            return monitor.statusSummary
        }
        if let ext = uniqueExternalController(for: screenId) {
            return ext.shortBadgeText
        }
        if uniqueBuiltinDisplay(for: screenId) != nil {
            return DisplayControlTier.builtinDisplayServices.badgeLabel
        }
        return "显示器"
    }

    func canWakeSleepingScreen(_ screenId: String) -> Bool {
        if let monitor = uniqueSmartController(for: screenId) {
            return monitor.online && monitor.isScreenOff
        }
        if let ext = uniqueExternalController(for: screenId) {
            return ext.online && ext.isScreenOff
        }
        return false
    }

    func wakeSleepingScreen(_ screenId: String) {
        if let monitor = uniqueSmartController(for: screenId), monitor.online, monitor.isScreenOff {
            monitor.setBacklight(10)
            synchronize()
            return
        }
        if let ext = uniqueExternalController(for: screenId), ext.online, ext.isScreenOff {
            ext.setBrightness(10)
            synchronize()
        }
    }

    private func selectScreenInAppState(id: String) -> Bool {
        guard store.summary.target(id) != nil else { return false }
        if let monitor = uniqueSmartController(for: id) {
            let target = AppState.PanelMonitorSelection.smart(monitor.id)
            if state.activePanelSelection != target {
                state.selectPanelMonitor(target)
            }
            return true
        }
        if let ext = uniqueExternalController(for: id) {
            let target = AppState.PanelMonitorSelection.external(ext.displayId)
            if state.activePanelSelection != target {
                state.selectPanelMonitor(target)
            }
            return true
        }
        if let builtin = uniqueBuiltinDisplay(for: id) {
            let target = AppState.PanelMonitorSelection.builtin(builtin.id)
            if state.activePanelSelection != target {
                state.selectPanelMonitor(target)
            }
            return true
        }
        return false
    }

    private func applyPreviewBrightness(_ value: Int, to id: String) {
        if let monitor = uniqueSmartController(for: id) {
            guard monitor.online, !monitor.isScreenOff else { return }
            monitor.previewBacklight(value)
        } else if let ext = uniqueExternalController(for: id) {
            guard ext.online, !ext.isScreenOff else { return }
            ext.previewBrightness(value)
        } else if let builtin = uniqueBuiltinDisplay(for: id) {
            guard builtin.isOnline else { return }
            state.setBuiltinDisplayBrightness(value, for: builtin.id)
        }
    }

    private func applyCommittedBrightness(_ value: Int, to id: String) -> Bool {
        if let monitor = uniqueSmartController(for: id) {
            guard monitor.online, !monitor.isScreenOff else { return false }
            monitor.setBacklight(value)
            return true
        }
        if let ext = uniqueExternalController(for: id) {
            guard ext.online, !ext.isScreenOff else { return false }
            ext.setBrightness(value)
            return true
        }
        if let builtin = uniqueBuiltinDisplay(for: id) {
            guard builtin.isOnline else { return false }
            state.setBuiltinDisplayBrightness(value, for: builtin.id)
            return true
        }
        return false
    }

    private func uniqueSmartController(for id: String) -> MonitorController? {
        guard id.hasPrefix("smart:") else { return nil }
        let raw = String(id.dropFirst("smart:".count))
        guard let uuid = UUID(uuidString: raw) else { return nil }
        let matches = state.controllers.filter { $0.id == uuid }
        return matches.count == 1 ? matches.first : nil
    }

    private func uniqueExternalController(for id: String) -> ExternalDisplayController? {
        guard id.hasPrefix("external:") else { return nil }
        let key = String(id.dropFirst("external:".count))
        guard !key.isEmpty else { return nil }
        let matches = state.externalControllers.filter { $0.displayKey == key }
        return matches.count == 1 ? matches.first : nil
    }

    private func uniqueBuiltinDisplay(for id: String) -> SystemDisplayInfo? {
        guard id.hasPrefix("builtin:") else { return nil }
        let uuid = String(id.dropFirst("builtin:".count))
        guard !uuid.isEmpty else { return nil }
        let matches = state.builtinNativeDisplays.filter { $0.displayUUID == uuid }
        return matches.count == 1 ? matches.first : nil
    }
}
