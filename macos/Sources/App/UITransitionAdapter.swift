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
    @Published var externalUrlConfirm = UIP4DisplayLayout.ExternalUrlConfirmState()
    @Published var externalUrlProvisionBusy: Bool = false
    @Published var externalUrlProvisionMessage: String? = nil
    @Published var externalUrlProvisionIsError: Bool = false
    @Published var layoutDraftActive: Bool = false
    var onCancelLayoutDraft: (() -> Void)? = nil
    @Published private(set) var bleAuthTracker = UIP4DisplayLayout.BlePairingGuard.AuthFailureTracker()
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

    private var pendingFromQuickPanel: Bool = false
    private var pendingRawRouteForDispatch: UITransition.Route? = nil
    private var didResolveNoticeDuringDispatch: Bool = false

    init(state: AppState, policy: UITransition.Policy) {
        self.state = state
        self.policy = policy
        let record = preferences.read()
        self.startupRecord = record
        self.themeRuntime = UIP3ThemeRuntime(policy: policy, startupRecord: record)

        registerMigratedPresenters()
        syncOverlayThemes()
        installExternalProvisionUrlHookIfNeeded()

        themeCancellable = themeRuntime.objectWillChange
            .receive(on: DispatchQueue.main)
            .sink { [weak self] _ in
                self?.syncOverlayThemes()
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

    var isLayoutPageEnabled: Bool {
        policy.permits(.layout, installed: installedBatchMask)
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
        // Batch 1 (M1): Full Display Control (.display)
        registerBatch(1) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 2 (M2): Layout & Real-Screen Calibration (.layout)
        registerBatch(2) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batches 3..7 remain unregistered so Presenters transparently falls back to legacy SettingsPanelController.
    }

    func syncOverlayThemes() {
        if isNewShellEnabled {
            let palette = themeRuntime.renderContext.palette
            DisplayIdentifierOverlay.shared.activeThemePalette = palette
            ScreenCalibrationOverlayController.activeThemePalette = palette
        } else {
            DisplayIdentifierOverlay.shared.activeThemePalette = nil
            ScreenCalibrationOverlayController.activeThemePalette = nil
        }
    }

    private func installExternalProvisionUrlHookIfNeeded() {
        guard isNewShellEnabled && isDisplayDetailEnabled else {
            state.onExternalProvisionURL = nil
            return
        }
        state.onExternalProvisionURL = { [weak self] url in
            guard let self, self.isNewShellEnabled, self.isDisplayDetailEnabled else {
                return false
            }
            return self.handleExternalProvisionURL(url)
        }
    }

    private func registerBatch(_ batch: Int, _ handler: @escaping UITransition.Presenters.Presenter) {
        guard (0...7).contains(batch) else { return }
        presenters.register(batch: batch, handler)
        installedBatchMask |= (1 << batch)
    }

    private func presentInControlCenter(_ rawRoute: UITransition.Route) -> Bool {
        let fromQuickPanel = pendingFromQuickPanel
        let previous = currentRoute
        let routeForNotice = pendingRawRouteForDispatch ?? rawRoute
        let resolved = resolveRoutePreservingDirectoryTargets(routeForNotice)
        didResolveNoticeDuringDispatch = true
        navState.recordCommittedRoute(
            resolved,
            fromQuickPanel: fromQuickPanel,
            previousRoute: fromQuickPanel ? nil : (previous == resolved ? nil : previous)
        )
        currentRoute = resolved
        if resolved.page == .display,
           let targetId = resolved.object,
           store.summary.target(targetId) != nil,
           store.summary.selected != targetId {
            _ = selectScreenInAppState(id: targetId)
            synchronize()
        }
        UIP3ControlCenterWindowController.shared.show(
            adapter: self,
            state: state,
            route: resolved,
            fromQuickPanel: fromQuickPanel
        )
        return true
    }

    static func builtinIdentifier(for display: SystemDisplayInfo) -> String {
        if let uuid = display.displayUUID, !uuid.isEmpty {
            return UIP4DisplayLayout.DisplayIdentityItem.builtinId(uuid)
        }
        return UIP4DisplayLayout.DisplayIdentityItem.builtinId(String(display.id))
    }

    static func normalizedSmartUUID(from id: String) -> UUID? {
        if id.hasPrefix("smart:") {
            return UUID(uuidString: String(id.dropFirst("smart:".count)))
        }
        if id.hasPrefix("offline:") {
            return UUID(uuidString: String(id.dropFirst("offline:".count)))
        }
        return nil
    }

    static func displayIdentityMatches(_ lhs: String, _ rhs: String) -> Bool {
        if lhs == rhs { return true }
        if let lUuid = normalizedSmartUUID(from: lhs),
           let rUuid = normalizedSmartUUID(from: rhs) {
            return lUuid == rUuid
        }
        return false
    }

    private func resolveRoutePreservingDirectoryTargets(_ route: UITransition.Route) -> UITransition.Route {
        if route.page == .display,
           let objectId = route.object,
           !objectId.isEmpty {
            if store.summary.target(objectId) != nil
                || allDisplayIdentityItems().contains(where: { Self.displayIdentityMatches($0.id, objectId) }) {
                navState.missingTargetNotice = nil
                return route
            }
        }
        return navState.resolveMissingTargetIfNeeded(route, in: store.summary)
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
            let id = Self.builtinIdentifier(for: screen)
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

        // Live unplug reconciliation: if currently viewing a deep-linked display/layout target that
        // disappeared from the summary (and, for .display, from the full directory model), populate
        // the degradation notice and drop the stale object ID so no writes fall through.
        if let objectId = currentRoute.object,
           !objectId.isEmpty,
           [.display, .layout].contains(currentRoute.page) {
            let existsInSummary = store.summary.target(objectId) != nil
            let existsInDirectory: Bool = {
                guard currentRoute.page == .display else { return false }
                return allDisplayIdentityItems().contains { Self.displayIdentityMatches($0.id, objectId) }
            }()
            if !existsInSummary && !existsInDirectory {
                _ = navState.resolveMissingTargetIfNeeded(currentRoute, in: store.summary)
                currentRoute = UITransition.Route(page: currentRoute.page)
            }
        }

        updateNavigationAvailability()

        if let interrupt = brightnessFlow.handleSummaryUpdate(store.summary, revision: store.revision) {
            handleDragInterruption(interrupt)
        }

        reconcileBleAuthFailures()
    }

    private func reconcileBleAuthFailures() {
        var nextTracker = UIP4DisplayLayout.BlePairingGuard.AuthFailureTracker()
        for monitor in state.controllers {
            let id = UIP4DisplayLayout.DisplayIdentityItem.smartId(monitor.id)
            if monitor.profile.hasBluetooth && monitor.bluetoothStatus == .authFailed {
                let rawMsg = monitor.bluetoothError ?? monitor.bluetoothStatus.label
                nextTracker.recordFailure(
                    displayId: id,
                    displayName: state.resolvedMonitorName(for: monitor),
                    rawMessage: rawMsg,
                    secretToken: monitor.profile.bluetooth.token
                )
            }
        }
        if bleAuthTracker != nextTracker {
            bleAuthTracker = nextTracker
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

    @discardableResult
    func navigateToLayoutFromSource(
        _ source: UITransition.Route,
        targetDisplayId: String? = nil,
        anchor: String? = nil
    ) -> UITransition.Result {
        let destination = navState.navigateToLayout(
            from: source,
            targetDisplayId: targetDisplayId,
            anchor: anchor
        )
        let savedSource = navState.sourceReturnRoute
        let result = navigate(to: destination, fromQuickPanel: false)
        if savedSource != nil && navState.sourceReturnRoute != savedSource {
            navState.recordCommittedRoute(
                destination,
                fromQuickPanel: false,
                isEphemeral: false,
                previousRoute: savedSource
            )
        }
        return result
    }

    func returnToSource() {
        if navState.openedFromQuickPanel {
            _ = navState.consumeSourceReturnRoute()
            MenuBarController.shared?.openMainPanel()
            return
        }
        if let source = navState.consumeSourceReturnRoute() {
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
        let rawCandidateRoute: UITransition.Route?
        switch action {
        case .open(let rawRoute):
            rawCandidateRoute = rawRoute
        case .back:
            rawCandidateRoute = store.router.peekStep(forward: false, resolve: { $0.resolving(in: store.summary) })
        case .forward:
            rawCandidateRoute = store.router.peekStep(forward: true, resolve: { $0.resolving(in: store.summary) })
        case .refresh, .selectScreen, .brightness:
            rawCandidateRoute = nil
        }

        pendingRawRouteForDispatch = rawCandidateRoute
        didResolveNoticeDuringDispatch = false
        defer {
            pendingRawRouteForDispatch = nil
            didResolveNoticeDuringDispatch = false
        }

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
            case .open, .back, .forward:
                if let rawCandidateRoute, !didResolveNoticeDuringDispatch {
                    _ = resolveRoutePreservingDirectoryTargets(rawCandidateRoute)
                }
                currentRoute = store.router.current
                updateNavigationAvailability()
            case .selectScreen, .brightness, .refresh:
                synchronize()
            }
        } else {
            updateNavigationAvailability()
        }
        return result
    }

    private func updateNavigationAvailability() {
        let nextBack = store.router.canGoBack(in: store.summary)
        let nextForward = store.router.canGoForward(in: store.summary)
        if canGoBack != nextBack {
            canGoBack = nextBack
        }
        if canGoForward != nextForward {
            canGoForward = nextForward
        }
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
        if lockedId != nil {
            themeRuntime.endInteraction()
        }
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

    func cancelLayoutDraft() {
        onCancelLayoutDraft?()
        if layoutDraftActive {
            layoutDraftActive = false
        }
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
        let key = String(id.dropFirst("builtin:".count))
        guard !key.isEmpty else { return nil }
        let matches = state.builtinNativeDisplays.filter { Self.builtinIdentifier(for: $0) == id }
        return matches.count == 1 ? matches.first : nil
    }

    // MARK: - P4a M1/M2 Helpers (Directory, External URL D22, Overlays, Calibration & Layout)

    func smartController(for id: String) -> MonitorController? {
        if let active = uniqueSmartController(for: id) {
            return active
        }
        guard id.hasPrefix("offline:") else { return nil }
        let raw = String(id.dropFirst("offline:".count))
        guard let uuid = UUID(uuidString: raw) else { return nil }
        return state.controllers.first(where: { $0.id == uuid })
    }

    func externalController(for id: String) -> ExternalDisplayController? {
        uniqueExternalController(for: id)
    }

    func systemDisplay(for id: String) -> SystemDisplayInfo? {
        if let monitor = smartController(for: id) {
            return state.resolvedSystemDisplay(for: monitor)
        }
        if let ext = uniqueExternalController(for: id) {
            return ext.display
        }
        if let builtin = uniqueBuiltinDisplay(for: id) {
            return builtin
        }
        if id.hasPrefix("virtual:") {
            let key = String(id.dropFirst("virtual:".count))
            return state.systemDisplays.first { !$0.isBuiltin && !$0.isPhysical && $0.stableSettingsKey == key }
        }
        if id.hasPrefix("smart-unconfigured:") {
            let key = String(id.dropFirst("smart-unconfigured:".count))
            return state.systemDisplays.first { !$0.isBuiltin && $0.isSmartMonitor && $0.stableSettingsKey == key }
        }
        return nil
    }

    /// 构造包含主屏、内置屏、虚拟/随航屏、外接 DDC/Gamma/Alpha、智能外接屏与离线历史配置的统一目录模型。
    func allDisplayIdentityItems() -> [UIP4DisplayLayout.DisplayIdentityItem] {
        var items: [UIP4DisplayLayout.DisplayIdentityItem] = []
        var emittedMonitorIds = Set<UUID>()

        for display in state.systemDisplays {
            if display.isBuiltin {
                let id = Self.builtinIdentifier(for: display)
                items.append(
                    UIP4DisplayLayout.DisplayIdentityItem(
                        id: id,
                        displayName: display.name,
                        subtitle: display.subtitle,
                        kind: .builtin,
                        isPrimary: display.isMain,
                        isOnline: display.isActive,
                        isSleeping: false,
                        isReadOnly: false,
                        activeTransportLabel: DisplayControlTier.builtinDisplayServices.badgeLabel,
                        latencyText: nil,
                        offlineReason: nil
                    )
                )
            } else if !display.isPhysical {
                let id = UIP4DisplayLayout.DisplayIdentityItem.virtualId(display.stableSettingsKey)
                items.append(
                    UIP4DisplayLayout.DisplayIdentityItem(
                        id: id,
                        displayName: display.name,
                        subtitle: display.subtitle,
                        kind: .virtual,
                        isPrimary: display.isMain,
                        isOnline: display.isActive,
                        isSleeping: false,
                        isReadOnly: true,
                        activeTransportLabel: display.isAirPlay ? "随航 / 无线扩展" : "虚拟扩展屏",
                        latencyText: nil,
                        offlineReason: nil
                    )
                )
            } else if display.isSmartMonitor {
                if let controller = state.controller(forDisplayId: display.id) {
                    emittedMonitorIds.insert(controller.id)
                    let id = UIP4DisplayLayout.DisplayIdentityItem.smartId(controller.id)
                    let latency = controller.activeTransport.map { controller.latencyText(for: $0) }
                    items.append(
                        UIP4DisplayLayout.DisplayIdentityItem(
                            id: id,
                            displayName: state.resolvedMonitorName(for: controller),
                            subtitle: display.subtitle,
                            kind: .smart,
                            isPrimary: display.isMain,
                            isOnline: controller.online,
                            isSleeping: controller.isScreenOff,
                            isReadOnly: false,
                            activeTransportLabel: controller.statusSummary,
                            latencyText: latency?.isEmpty == false ? latency : nil,
                            offlineReason: controller.online ? nil : .unknown
                        )
                    )
                } else {
                    let id = "smart-unconfigured:\(display.stableSettingsKey)"
                    items.append(
                        UIP4DisplayLayout.DisplayIdentityItem(
                            id: id,
                            displayName: display.name,
                            subtitle: display.subtitle,
                            kind: .smart,
                            isPrimary: display.isMain,
                            isOnline: display.isActive,
                            isSleeping: false,
                            isReadOnly: false,
                            activeTransportLabel: "待配置智能屏",
                            latencyText: nil,
                            offlineReason: nil
                        )
                    )
                }
            } else if let ext = state.externalController(forDisplayId: display.id) {
                let id = UIP4DisplayLayout.DisplayIdentityItem.externalId(ext.displayKey)
                let kind: UIP4DisplayLayout.DisplayChannelKind = {
                    switch ext.controlTier {
                    case .alphaOverlay: return .alphaOverlay
                    case .softwareGamma: return .softwareGamma
                    default: return .externalDdc
                    }
                }()
                items.append(
                    UIP4DisplayLayout.DisplayIdentityItem(
                        id: id,
                        displayName: ext.displayName,
                        subtitle: display.subtitle,
                        kind: kind,
                        isPrimary: display.isMain,
                        isOnline: ext.online,
                        isSleeping: ext.isScreenOff,
                        isReadOnly: false,
                        activeTransportLabel: ext.shortBadgeText,
                        latencyText: nil,
                        offlineReason: ext.online ? nil : .unknown
                    )
                )
            }
        }

        // 历史 / 未插视频线智能屏配置（始终可达，不自动删除）
        for controller in state.controllers where !emittedMonitorIds.contains(controller.id) {
            let id = UIP4DisplayLayout.DisplayIdentityItem.offlineId(controller.id)
            let latency = controller.activeTransport.map { controller.latencyText(for: $0) }
            items.append(
                UIP4DisplayLayout.DisplayIdentityItem(
                    id: id,
                    displayName: state.resolvedMonitorName(for: controller),
                    subtitle: controller.online ? "无线在线（未接视频线）" : "历史配置（离线）",
                    kind: .offline,
                    isPrimary: false,
                    isOnline: controller.online,
                    isSleeping: controller.isScreenOff,
                    isReadOnly: false,
                    activeTransportLabel: controller.online ? "无线在线" : "离线",
                    latencyText: latency?.isEmpty == false ? latency : nil,
                    offlineReason: controller.online ? nil : .unknown
                )
            )
        }

        return items
    }

    /// D22：拦截 `midisplay://` / `monitorswitch://` 外部配置链接并在新版控制中心内通过 `Base-12` 确认。
    @discardableResult
    func handleExternalProvisionURL(_ url: URL) -> Bool {
        // Reject new external requests while a previous request is pending or deploying.
        guard !externalUrlProvisionBusy, !externalUrlConfirm.isBusy else {
            return false
        }
        guard BleProvisioner.parseProvisionURL(url) != nil else {
            return false
        }
        guard externalUrlConfirm.receive(url: url) else {
            return false
        }
        externalUrlProvisionMessage = nil
        externalUrlProvisionIsError = false
        NSApp.activate(ignoringOtherApps: true)
        _ = navigate(
            to: UITransition.Route(page: .display, anchor: "external-url-confirm"),
            fromQuickPanel: false
        )
        return true
    }

    func cancelExternalUrlProvision(expected requestId: UUID? = nil) {
        guard !externalUrlProvisionBusy else { return }
        guard externalUrlConfirm.cancel(expected: requestId) else { return }
        externalUrlProvisionBusy = false
        externalUrlProvisionMessage = "已取消外部链接部署请求，未对任何设备执行变更。"
        externalUrlProvisionIsError = false
    }

    func confirmExternalUrlProvision(expected requestId: UUID? = nil) {
        guard !externalUrlProvisionBusy else { return }
        let targetId = requestId ?? externalUrlConfirm.pending?.requestId
        guard let targetId, let descriptor = externalUrlConfirm.confirm(expected: targetId) else { return }
        guard state.canProvisionBluetooth else {
            externalUrlProvisionMessage = BleProvisioner.Failure.apkMissing.message
            externalUrlProvisionIsError = true
            _ = externalUrlConfirm.cancel(expected: descriptor.requestId)
            return
        }

        externalUrlProvisionBusy = true
        externalUrlProvisionMessage = "正在通过 ADB 部署蓝牙服务至 \(descriptor.adbAddress)…"
        externalUrlProvisionIsError = false

        let activeRequestId = descriptor.requestId
        let existingToken = state.controllers
            .first(where: { $0.profile.adb.normalizedAddress == descriptor.adbAddress })
            .flatMap { $0.profile.bluetooth.enabled ? $0.profile.bluetooth.token : nil }

        state.provisionBluetooth(
            address: descriptor.adbAddress,
            existingToken: existingToken,
            progress: { [weak self] step in
                Task { @MainActor [weak self] in
                    guard let self,
                          self.externalUrlConfirm.pending?.requestId == activeRequestId else { return }
                    self.externalUrlProvisionMessage = step
                }
            }
        ) { [weak self] outcome in
            guard let self else { return }
            let isCurrentRequest = (self.externalUrlConfirm.pending?.requestId == activeRequestId)
            if isCurrentRequest {
                self.externalUrlProvisionBusy = false
            }
            switch outcome {
            case .success(let result):
                let nameArg = (descriptor.targetName == descriptor.adbAddress) ? nil : descriptor.targetName
                _ = self.state.applyProvisionedBluetooth(result, address: descriptor.adbAddress, name: nameArg)
                if isCurrentRequest {
                    _ = self.externalUrlConfirm.cancel(expected: activeRequestId)
                    self.externalUrlProvisionMessage = "蓝牙已配置完成（设备 ID \(Config.formatDeviceId(result.deviceId))），正在自动连接。"
                    self.externalUrlProvisionIsError = false
                }
                self.synchronize()
            case .failure(let failure):
                if isCurrentRequest {
                    _ = self.externalUrlConfirm.cancel(expected: activeRequestId)
                    self.externalUrlProvisionMessage = failure.message
                    self.externalUrlProvisionIsError = true
                }
            }
        }
    }

    func dismissExternalUrlProvisionMessage() {
        externalUrlProvisionMessage = nil
        externalUrlProvisionIsError = false
    }

    /// 统一多端实屏校准入口状态（Layout-04 / L06），与 `ScreenCalibrationController.canStartCalibration` 严格对齐
    func calibrationEntryState() -> UIP4DisplayLayout.CalibrationEntryState {
        let localActive = state.peerLink.localTopology?.displays.filter(\.isActive).count ?? 0
        let peerActive = state.peerLink.isConnected
            ? (state.peerLink.peerTopology?.displays.filter(\.isActive).count ?? 0)
            : 0
        let unifiedCount = state.peerLink.unifiedLayout?.displays.count ?? 0
        let canStartUnderlying = state.screenCalibration.canStartCalibration
        let adjustedLocal = (canStartUnderlying && localActive + peerActive < 2 && unifiedCount >= 2)
            ? max(localActive, unifiedCount - peerActive)
            : localActive
        let occupyingPeer: String? = {
            if state.screenCalibration.isActive && !state.screenCalibration.isInitiator {
                return state.peerLink.pairedPeer?.peerHostName ?? "对端设备"
            }
            return nil
        }()
        let entry = UIP4DisplayLayout.CalibrationEntryState.resolve(
            localActiveCount: adjustedLocal,
            connectedPeerActiveCount: peerActive,
            isLocalSessionActive: state.screenCalibration.isActive && state.screenCalibration.isInitiator,
            occupyingPeerName: occupyingPeer
        )
        if entry.canStart && !canStartUnderlying {
            return UIP4DisplayLayout.CalibrationEntryState.resolve(
                localActiveCount: min(localActive, 1),
                connectedPeerActiveCount: 0,
                isLocalSessionActive: false,
                occupyingPeerName: occupyingPeer
            )
        }
        return entry
    }

    /// L05：弹出全屏或单屏 P2 主题化识别浮层（点击穿透、不抢焦点、不修改当前选中项）
    func identifyAllScreens(pulsing controller: MonitorController? = nil) {
        syncOverlayThemes()
        state.identifyAllScreens(pulsing: controller)
    }

    func identifySingleScreen(displayId: CGDirectDisplayID, pulsing controller: MonitorController? = nil) {
        syncOverlayThemes()
        state.refreshSystemDisplays()
        DisplayIdentifierOverlay.shared.showSingleScreen(
            displayId: displayId,
            systemDisplays: state.systemDisplays,
            controllers: state.controllers,
            externalControllers: state.externalControllers,
            themePalette: isNewShellEnabled ? themeRuntime.renderContext.palette : nil
        )
        if let controller {
            _ = state.pulseMonitorBacklight(controller)
        }
    }

    /// L02：将交互式画布粗排/键盘微调结果提交回实屏校准会话或统一多屏布局引擎
    func commitCoarseArrangement(_ displays: [UnifiedDisplayPlacement]) {
        guard !displays.isEmpty else { return }
        if state.screenCalibration.isActive {
            state.screenCalibration.applyCoarseArrangementChange(displays)
        } else {
            state.peerLink.applyUnifiedLayout(displays)
        }
    }

    private func peerRelayMatch(for display: SystemDisplayInfo) -> PeerMatchedDdcMonitor? {
        guard state.peerLink.isConnected else { return nil }
        let key = state.externalController(forDisplayId: display.id)?.displayKey ?? display.stableSettingsKey
        guard let match = state.peerLink.peerMatch(forDisplayKey: key),
              match.canPullBackViaPeerRelay else {
            return nil
        }
        return match
    }

    private func isSmartMonitorSwitchedToPeer(_ smart: MonitorController) -> Bool {
        guard smart.online, let src = smart.currentSource else { return false }
        if let localPort = smart.effectiveLocalPort, localPort == src {
            return false
        }
        if smart.isPeerClaimedPort(src) {
            return true
        }
        if state.peerLink.isConnected,
           let peerOs = PeerWireConstants.normalizeOsTag(state.peerLink.peerTopology?.os),
           peerOs == "macos" {
            return smart.effectiveLocalPort != src && smart.portHosts[src] == .mac
        }
        return smart.portHosts[src] == .win
    }

    /// D10 / D12：区分软断开、0% 亮度与信号源切离三种黑屏场景，匹配精准恢复按钮
    func displayPowerOffReason(for display: SystemDisplayInfo) -> UIP4DisplayLayout.DisplayPowerRecoveryState.DisplayOffReason {
        let isTrackedSoftOff = state.displayManager.isTrackedDisabled(display.id)
        if !display.isActive {
            if !isTrackedSoftOff {
                if peerRelayMatch(for: display) != nil {
                    return .inputSwitched
                }
                if let smart = state.controller(forDisplayId: display.id),
                   isSmartMonitorSwitchedToPeer(smart) {
                    return .inputSwitched
                }
            }
            return .softDisconnected
        }
        if let smart = state.controller(forDisplayId: display.id) {
            if isSmartMonitorSwitchedToPeer(smart) {
                return .inputSwitched
            }
            if smart.isScreenOff {
                return .zeroBrightness
            }
        }
        if let ext = state.externalController(forDisplayId: display.id) {
            if ext.isScreenOff {
                return .zeroBrightness
            }
            if peerRelayMatch(for: display) != nil {
                return .inputSwitched
            }
        }
        return .none
    }

    func recoverDisplay(
        _ display: SystemDisplayInfo,
        reason: UIP4DisplayLayout.DisplayPowerRecoveryState.DisplayOffReason
    ) {
        switch reason {
        case .none:
            break
        case .softDisconnected:
            state.setSystemDisplayEnabled(display.id, enabled: true)
        case .zeroBrightness:
            if let smart = state.controller(forDisplayId: display.id) {
                smart.setBacklight(10)
            } else if let ext = state.externalController(forDisplayId: display.id) {
                ext.setBrightness(10)
            }
        case .inputSwitched:
            if let smart = state.controller(forDisplayId: display.id),
               let localPort = smart.effectiveLocalPort {
                smart.switchSource(localPort)
            } else if let match = peerRelayMatch(for: display) {
                state.pullBackDdcMonitorFromPeer(match)
            } else if !display.isActive {
                state.setSystemDisplayEnabled(display.id, enabled: true)
            }
        }
    }
}
