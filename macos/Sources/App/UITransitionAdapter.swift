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
    @Published var externalUrlConfirm = UIP4DisplayLayout.ExternalUrlConfirmState() {
        didSet { syncConfirmDialogInteractionToken() }
    }
    @Published var externalUrlProvisionBusy: Bool = false {
        didSet { syncConfirmDialogInteractionToken() }
    }
    @Published var externalUrlProvisionMessage: String? = nil
    @Published var externalUrlProvisionIsError: Bool = false
    @Published var layoutDraftActive: Bool = false
    var onCancelLayoutDraft: (() -> Void)? = nil
    var onStopKvmHotkeyMonitor: (() -> Void)? = nil
    @Published private(set) var bleAuthTracker = UIP4DisplayLayout.BlePairingGuard.AuthFailureTracker()
    @Published var activeDragNotice: String? = nil
    @Published var transferActionGuard = UIP4LinkKvmTransfer.TransferActionGuard()
    @Published var transferGuardNotice: String? = nil
    @Published var kvmHotkeyRecorder = UIP4LinkKvmTransfer.KvmHotkeyRecorderMachine() {
        didSet { syncKvmHotkeyInteractionToken() }
    }
    @Published var pendingPeerConfirmation: UIP4LinkKvmTransfer.PeerConfirmationPrompt? = nil {
        didSet { syncConfirmDialogInteractionToken() }
    }
    @Published var pendingPeerSwitchPrompt: UIP4LinkKvmTransfer.PeerSwitchConfirmationPrompt? = nil {
        didSet { syncConfirmDialogInteractionToken() }
    }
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
    private var calibrationInteractionCancellable: AnyCancellable?
    private var pendingPeerSwitchSlot: AppState.TrustedPeerSlot? = nil
    private var transferHostBindingsById: [String: (peerHostId: String, hostGeneration: UInt64)] = [:]
    private var lastObservedCrossingActive: Bool = false
    private var didReclaimKvmInCurrentConnection: Bool = false
    private var lastConnectedPeerForReclaim: String? = nil
    private var kvmEmergencyReclaimGuard = UIP4LinkKvmTransfer.EmergencyReclaimGuard()

    private let adapterInstanceId = UUID()
    private static var activeOverlayOwnerId: UUID? = nil

    private var pendingFromQuickPanel: Bool = false
    private var pendingSourceReturnRoute: UITransition.Route? = nil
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

        calibrationInteractionCancellable = state.screenCalibration.$isActive
            .receive(on: DispatchQueue.main)
            .sink { [weak self] isActive in
                guard let self else { return }
                if isActive {
                    self.themeRuntime.beginInteraction(token: "calibration.session")
                } else {
                    self.themeRuntime.endInteraction(token: "calibration.session")
                }
            }
        if state.screenCalibration.isActive {
            themeRuntime.beginInteraction(token: "calibration.session")
        }

        subscription = Publishers.MergeMany([
            state.objectWillChange.eraseToAnyPublisher(),
            state.peerLink.objectWillChange.eraseToAnyPublisher(),
            state.softKvm.objectWillChange.eraseToAnyPublisher(),
            state.clipboardSync.objectWillChange.eraseToAnyPublisher(),
            state.audioMixer.objectWillChange.eraseToAnyPublisher(),
        ])
        .throttle(for: .milliseconds(16), scheduler: DispatchQueue.main, latest: true)
        .sink { [weak self] _ in
            Task { @MainActor [weak self] in self?.synchronize() }
        }

        kvmHotkeyRecorder = UIP4LinkKvmTransfer.KvmHotkeyRecorderMachine(
            current: Self.hotkeyDescriptor(from: state.softKvm.toggleHotkey)
        )

        synchronize()
    }

    deinit {
        calibrationInteractionCancellable?.cancel()
        calibrationInteractionCancellable = nil
        themeCancellable?.cancel()
        themeCancellable = nil
        subscription?.cancel()
        subscription = nil
        let ownerId = adapterInstanceId
        let stopMonitor = onStopKvmHotkeyMonitor
        let runtime = themeRuntime
        Task { @MainActor in
            stopMonitor?()
            runtime.clearAllInteractions()
            UITransitionAdapter.resetStaticOverlayBindings(ifOwnedBy: ownerId)
        }
    }

    private func syncKvmHotkeyInteractionToken() {
        if isKvmHotkeyRecording {
            themeRuntime.beginInteraction(token: "kvm.hotkey.recording")
        } else {
            themeRuntime.endInteraction(token: "kvm.hotkey.recording")
        }
    }

    private func syncConfirmDialogInteractionToken() {
        let hasActiveConfirm = pendingPeerConfirmation != nil
            || pendingPeerSwitchPrompt != nil
            || (externalUrlConfirm.pending != nil && !externalUrlProvisionBusy)
        if hasActiveConfirm {
            themeRuntime.beginInteraction(token: "confirm.dialog")
        } else {
            themeRuntime.endInteraction(token: "confirm.dialog")
        }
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

    var isPeerPageEnabled: Bool {
        policy.permits(.peer, installed: installedBatchMask)
    }

    var isKvmPageEnabled: Bool {
        policy.permits(.kvm, installed: installedBatchMask)
    }

    var isClipFilesEnabled: Bool {
        policy.permits(.clip, installed: installedBatchMask)
            && policy.permits(.files, installed: installedBatchMask)
    }

    var isAudioPagesEnabled: Bool {
        policy.permits(.audio, installed: installedBatchMask)
            && policy.permits(.io, installed: installedBatchMask)
    }

    var isSystemSettingsEnabled: Bool {
        policy.permits(.startup, installed: installedBatchMask)
            && policy.permits(.keys, installed: installedBatchMask)
            && policy.permits(.permissions, installed: installedBatchMask)
            && policy.permits(.updates, installed: installedBatchMask)
            && policy.permits(.logs, installed: installedBatchMask)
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
        // Batch 3 (M3): Device Link & Shared Display (.peer)
        registerBatch(3) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 4 (M4): KVM Input Sharing & Emergency Reclaim (.kvm)
        registerBatch(4) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 5 (M5): Clipboard Share & File Transfer (.clip, .files)
        registerBatch(5) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 6 (M6): Audio Routing & Input/Output (.audio, .io)
        registerBatch(6) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
        // Batch 7 (M7): General Settings, Permissions, Updates & Diagnostics (.startup, .keys, .permissions, .updates, .logs)
        registerBatch(7) { [weak self] route in
            guard let self else { return false }
            return self.presentInControlCenter(route)
        }
    }

    func syncOverlayThemes() {
        Self.activeOverlayOwnerId = adapterInstanceId
        let renderContext = themeRuntime.renderContext
        let palette = renderContext.palette

        // Pure read-only visual palette/context sync follows `isNewShellEnabled` so staged rollouts
        // (even M0-only) never leave overlays out of sync with the active theme.
        if isNewShellEnabled {
            DisplayIdentifierOverlay.shared.activeThemePalette = palette
            DisplayIdentifyOverlayController.shared.themePalette = palette
            ScreenCalibrationOverlayController.activeThemePalette = palette
            CursorPortalOverlayController.activeThemePalette = palette
            TransferCapsuleController.shared.activeThemeContext = renderContext
            VolumeHUDController.shared.themePalette = palette
        } else {
            DisplayIdentifierOverlay.shared.activeThemePalette = nil
            DisplayIdentifyOverlayController.shared.themePalette = nil
            ScreenCalibrationOverlayController.activeThemePalette = nil
            CursorPortalOverlayController.activeThemePalette = nil
            TransferCapsuleController.shared.activeThemeContext = nil
            VolumeHUDController.shared.themePalette = nil
        }

        // Business action routing callbacks for TransferCapsuleController stay strictly gated by M5.
        if isNewShellEnabled && isClipFilesEnabled {
            TransferCapsuleController.shared.onOpenFilesPageOverride = { [weak self] in
                guard let self, self.isNewShellEnabled, self.isClipFilesEnabled else {
                    return false
                }
                NSApp.activate(ignoringOtherApps: true)
                _ = self.navigate(to: UITransition.Route(page: .files), fromQuickPanel: false)
                return true
            }
            TransferCapsuleController.shared.onTransferActionOverride = { [weak self] action, transferId in
                guard let self, self.isNewShellEnabled, self.isClipFilesEnabled else {
                    return false
                }
                return self.handleCapsuleTransferAction(action, transferId: transferId)
            }
        } else {
            TransferCapsuleController.shared.onOpenFilesPageOverride = nil
            TransferCapsuleController.shared.onTransferActionOverride = nil
        }
    }

    /// 显式停用或销毁前清理全部浮层静态回调、主题上下文、交互安全点令牌与本地热键监听。
    func teardownOverlayBindings() {
        calibrationInteractionCancellable?.cancel()
        calibrationInteractionCancellable = nil
        stopKvmHotkeyMonitor()
        onStopKvmHotkeyMonitor = nil
        themeRuntime.clearAllInteractions()
        Self.resetStaticOverlayBindings(ifOwnedBy: adapterInstanceId)
    }

    private static func resetStaticOverlayBindings(ifOwnedBy ownerId: UUID?) {
        if let ownerId, activeOverlayOwnerId != ownerId {
            return
        }
        activeOverlayOwnerId = nil
        DisplayIdentifierOverlay.shared.activeThemePalette = nil
        DisplayIdentifyOverlayController.shared.themePalette = nil
        ScreenCalibrationOverlayController.activeThemePalette = nil
        CursorPortalOverlayController.activeThemePalette = nil
        TransferCapsuleController.shared.activeThemeContext = nil
        TransferCapsuleController.shared.onOpenFilesPageOverride = nil
        TransferCapsuleController.shared.onTransferActionOverride = nil
        VolumeHUDController.shared.themePalette = nil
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
        let explicitSourceReturn = pendingSourceReturnRoute
        let previous = currentRoute
        let routeForNotice = pendingRawRouteForDispatch ?? rawRoute
        let resolved = resolveRoutePreservingDirectoryTargets(routeForNotice)
        didResolveNoticeDuringDispatch = true
        if previous.page != resolved.page {
            if isKvmHotkeyRecording {
                cancelKvmHotkeyRecording()
            } else {
                stopKvmHotkeyMonitor()
            }
            if hasPendingPeerConfirm {
                cancelPendingPeerConfirmations()
            }
            if resolved.page != .display && !externalUrlProvisionBusy && externalUrlConfirm.pending != nil {
                cancelExternalUrlProvision()
            }
        }
        var nextNav = navState
        if fromQuickPanel {
            nextNav.recordCommittedRoute(
                resolved,
                fromQuickPanel: true,
                previousRoute: nil
            )
        } else if let explicitSourceReturn {
            nextNav.recordCommittedRoute(
                resolved,
                fromQuickPanel: false,
                previousRoute: explicitSourceReturn
            )
        } else {
            nextNav.recordCommittedRoute(
                resolved,
                fromQuickPanel: false,
                previousRoute: resolved
            )
            _ = nextNav.consumeSourceReturnRoute()
        }
        if nextNav != navState {
            navState = nextNav
        }
        if currentRoute != resolved {
            currentRoute = resolved
        }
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
        nextSummary.outputs = state.audioMixer.outputs.filter(\.isOnline).count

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

        var nextBrightnessFlow = brightnessFlow
        let dragInterrupt = nextBrightnessFlow.handleSummaryUpdate(store.summary, revision: store.revision)
        if nextBrightnessFlow != brightnessFlow {
            brightnessFlow = nextBrightnessFlow
        }
        if let dragInterrupt {
            handleDragInterruption(dragInterrupt)
        }

        reconcileBleAuthFailures()
        reconcilePeerKvmTransferState()
    }

    /// 在主机切换或代次推进之前，将尚未登记归属的存量传输任务锁定到切换前的 `(previousHostId, previousGeneration)`。
    private func pinExistingTransfersToCurrentHostBeforeChange() {
        let previousHost = transferActionGuard.currentPeerHostId
            ?? state.peerLink.pairedPeer?.peerHostId
            ?? ""
        let previousGen = transferActionGuard.hostGeneration
        for snap in state.clipboardSync.transfers where transferHostBindingsById[snap.transferId] == nil {
            transferHostBindingsById[snap.transferId] = (
                peerHostId: previousHost,
                hostGeneration: previousGen
            )
        }
    }

    private func reconcilePeerKvmTransferState() {
        let activeConnectedHostId: String? = state.peerLink.isConnected
            ? (state.peerLink.connectedPeerHostId ?? state.peerLink.pairedPeer?.peerHostId)
            : nil
        if activeConnectedHostId != transferActionGuard.currentPeerHostId {
            pinExistingTransfersToCurrentHostBeforeChange()
        }
        var nextGuard = transferActionGuard
        let previousGen = nextGuard.hostGeneration
        nextGuard.onActivePeerChanged(newHostId: activeConnectedHostId)
        if nextGuard != transferActionGuard {
            transferActionGuard = nextGuard
        }
        if nextGuard.hostGeneration != previousGen {
            // Host changed or disconnected; keep existing transfer bindings tagged to their original host/generation
            // so stale controls are deterministically rejected by TransferActionGuard.
            didReclaimKvmInCurrentConnection = false
            lastObservedCrossingActive = false
            lastConnectedPeerForReclaim = activeConnectedHostId
        }

        // Track emergency reclaim transitions within the active connection
        let currentCrossing = state.kvmCrossingActive
        if state.peerLink.isConnected {
            if lastConnectedPeerForReclaim != activeConnectedHostId {
                lastConnectedPeerForReclaim = activeConnectedHostId
                didReclaimKvmInCurrentConnection = false
            }
            if currentCrossing {
                didReclaimKvmInCurrentConnection = false
            } else if lastObservedCrossingActive && !currentCrossing {
                didReclaimKvmInCurrentConnection = true
            }
        } else {
            didReclaimKvmInCurrentConnection = false
            lastConnectedPeerForReclaim = nil
        }
        lastObservedCrossingActive = currentCrossing

        // Bind newly seen transfer IDs to current hostId + hostGeneration; prune removed transfer IDs
        let liveTransferIds = Set(state.clipboardSync.transfers.map(\.transferId))
        transferHostBindingsById = transferHostBindingsById.filter { liveTransferIds.contains($0.key) }
        let bindingHost = activeConnectedHostId ?? state.peerLink.pairedPeer?.peerHostId ?? ""
        for snap in state.clipboardSync.transfers where transferHostBindingsById[snap.transferId] == nil {
            transferHostBindingsById[snap.transferId] = (
                peerHostId: bindingHost,
                hostGeneration: transferActionGuard.hostGeneration
            )
        }

        // Keep idle hotkey recorder aligned with persisted SoftKvmController hotkey
        if !isKvmHotkeyRecording {
            let syncedDescriptor = Self.hotkeyDescriptor(from: state.softKvm.toggleHotkey)
            if kvmHotkeyRecorder.current != syncedDescriptor, case .idle = kvmHotkeyRecorder.state {
                kvmHotkeyRecorder = UIP4LinkKvmTransfer.KvmHotkeyRecorderMachine(current: syncedDescriptor)
            }
        }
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
        themeRuntime.endInteraction(token: "display.brightness.drag")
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
        var nextNav = navState
        let destination = nextNav.navigateToLayout(
            from: source,
            targetDisplayId: targetDisplayId,
            anchor: anchor
        )
        let savedSource = nextNav.sourceReturnRoute ?? source
        if nextNav != navState {
            navState = nextNav
        }
        pendingSourceReturnRoute = savedSource
        defer { pendingSourceReturnRoute = nil }
        return navigate(to: destination, fromQuickPanel: false)
    }

    func returnToSource() {
        if navState.openedFromQuickPanel {
            var nextNav = navState
            nextNav.recordCommittedRoute(currentRoute, fromQuickPanel: false, previousRoute: currentRoute)
            _ = nextNav.consumeSourceReturnRoute()
            if nextNav != navState {
                navState = nextNav
            }
            MenuBarController.shared?.openMainPanel()
            return
        }
        var nextNav = navState
        let source = nextNav.consumeSourceReturnRoute()
        if nextNav != navState {
            navState = nextNav
        }
        if let source {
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
                if currentRoute != store.router.current {
                    currentRoute = store.router.current
                }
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
        themeRuntime.beginInteraction(token: "display.brightness.drag")
        if let ext = uniqueExternalController(for: targetId) {
            ext.beginBrightnessDrag()
        }
        return true
    }

    func previewBrightness(_ value: Double) {
        guard let lockedId = brightnessFlow.dragLock?.targetId else { return }
        guard let clamped = brightnessFlow.preview(value: value, summary: store.summary) else {
            themeRuntime.endInteraction(token: "display.brightness.drag")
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
            themeRuntime.endInteraction(token: "display.brightness.drag")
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
        themeRuntime.endInteraction(token: "display.brightness.drag")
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
            themePalette: (isNewShellEnabled && (isLayoutPageEnabled || isDisplayDetailEnabled))
                ? themeRuntime.renderContext.palette
                : nil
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

    // MARK: - P4b M3 / M4 / M5 State, Security Guards & Projections

    var isKvmHotkeyRecording: Bool {
        switch kvmHotkeyRecorder.state {
        case .recording, .error:
            return true
        case .idle:
            return false
        }
    }

    var hasPendingPeerConfirm: Bool {
        pendingPeerConfirmation != nil || pendingPeerSwitchPrompt != nil
    }

    func stopKvmHotkeyMonitor() {
        onStopKvmHotkeyMonitor?()
        kvmEmergencyReclaimGuard.reset()
    }

    func resetKvmEmergencyReclaimGuard() {
        kvmEmergencyReclaimGuard.reset()
    }

    func beginKvmHotkeyRecording() {
        kvmEmergencyReclaimGuard.reset()
        let currentDesc = Self.hotkeyDescriptor(from: state.softKvm.toggleHotkey)
        kvmHotkeyRecorder.beginRecording(current: currentDesc)
        state.softKvm.isRecordingCustomTrigger = true
    }

    func cancelKvmHotkeyRecording() {
        stopKvmHotkeyMonitor()
        kvmHotkeyRecorder.cancelOnPageLeave()
        if state.softKvm.isRecordingCustomTrigger {
            state.softKvm.isRecordingCustomTrigger = false
        }
    }

    /// 处理录制态与 800ms 裸 Esc 尾窗态：800ms 内三次独立 Esc 必须触发紧急收回并放行；单次 Esc 取消录制保留旧值且不关窗。
    func handleKvmHotkeyEscape(
        timestampMs: Int64 = PeerLayoutEngine.currentEpochMs(),
        isAutoRepeat: Bool = false
    ) -> UIP4LinkKvmTransfer.KvmHotkeyRecorderMachine.EscapeOutcome {
        guard !isAutoRepeat else {
            return .notRecording
        }
        let isTriple = kvmEmergencyReclaimGuard.recordEscapeKeyDown(
            timestampMs: timestampMs,
            isAutoRepeat: false
        )
        let outcome = kvmHotkeyRecorder.handleEscape(isTripleEscReclaim: isTriple)
        if state.softKvm.isRecordingCustomTrigger {
            state.softKvm.isRecordingCustomTrigger = false
        }
        if isTriple {
            reclaimKvmFromUI()
            stopKvmHotkeyMonitor()
        }
        return outcome
    }

    @discardableResult
    func commitKvmHotkey(
        candidate: UIP4LinkKvmTransfer.KvmHotkeyDescriptor
    ) -> UIP4LinkKvmTransfer.KvmHotkeyValidation {
        let existingBindings = Self.existingInputHotkeyBindings()
        let result = kvmHotkeyRecorder.commit(
            candidate: candidate,
            existingBindings: existingBindings
        )
        if result == .valid {
            let cgFlags = UInt64(candidate.normalizedModifiers)
            state.softKvm.toggleHotkey = SoftKvmToggleHotkeyConfig(
                keyCode: candidate.keyCode,
                modifierFlagsRaw: cgFlags
            )
            state.softKvm.isRecordingCustomTrigger = false
            kvmEmergencyReclaimGuard.reset()
        }
        return result
    }

    func restoreDefaultKvmHotkey() {
        stopKvmHotkeyMonitor()
        kvmHotkeyRecorder.restoreDefault()
        state.softKvm.toggleHotkey = .defaultToggle
        if state.softKvm.isRecordingCustomTrigger {
            state.softKvm.isRecordingCustomTrigger = false
        }
    }

    func cancelPendingPeerConfirmations() {
        pendingPeerConfirmation = nil
        pendingPeerSwitchPrompt = nil
        pendingPeerSwitchSlot = nil
    }

    func dismissTransferGuardNotice() {
        transferGuardNotice = nil
    }

    // MARK: - M3 / M4 / M5 Read-Only Projections

    func peerDirectoryModel() -> UIP4LinkKvmTransfer.PeerDirectoryModel {
        let diag = state.peerLink.linkDiagnostics
        let activePeerSummary: UIP4LinkKvmTransfer.PeerSummary? = state.peerLink.pairedPeer.map { paired in
            let nodeState: UIP4LinkKvmTransfer.PeerNodeState = {
                switch state.peerLink.linkStatus {
                case .connected:
                    return .connected
                case .connecting:
                    return .connecting
                case .disconnected:
                    return state.peerLink.pairedDiscoveredHost != nil ? .reconnecting : .offline
                case .unpaired:
                    return .offline
                }
            }()
            let rttMs: Int? = {
                guard state.peerLink.isConnected else { return nil }
                if diag.rttStats.medianMs > 0 { return diag.rttStats.medianMs }
                if diag.rttStats.sampleCount > 0 { return diag.rttStats.latestMs }
                return nil
            }()
            let activeIp = diag.remoteIP
                ?? state.peerLink.connectedPeerIp
                ?? state.peerLink.pairedDiscoveredHost?.activeEndpoint.ip
                ?? ""
            let isWired = state.peerLink.isConnected
                ? (diag.transport == .wired)
                : (state.peerLink.pairedDiscoveredHost?.isWired == true)
            let isLinkLocal = state.peerLink.isConnected
                ? (diag.isLinkLocal || diag.peerLinkLocal)
                : (state.peerLink.pairedDiscoveredHost?.isDirectLinkLocal == true)
            let localLabel = diag.displayTransportLabel
            let remoteLabel = diag.peerTransport == .wired ? "有线" : (diag.peerTransport == .wifi ? "无线" : "")
            let pollingHz: Int? = state.peerLink.isConnected && state.kvmMousePollingHz > 0
                ? state.kvmMousePollingHz
                : nil
            return UIP4LinkKvmTransfer.PeerSummary(
                hostId: paired.peerHostId,
                hostName: paired.peerHostName.isEmpty ? paired.peerHostId : paired.peerHostName,
                os: paired.peerOs,
                state: nodeState,
                activeIp: activeIp,
                localTransportLabel: localLabel,
                remoteTransportLabel: remoteLabel,
                rttMs: rttMs,
                isWired: isWired,
                isLinkLocal: isLinkLocal,
                mousePollingRateHz: pollingHz,
                isHighLatencyWarning: diag.advisory.isWarning || UIP4LinkKvmTransfer.PeerSummary.isHighLatency(rttMs: rttMs),
                activeAgentSession: nil
            )
        }

        let activeId = activePeerSummary?.hostId.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let activeName = activePeerSummary?.hostName.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""

        let trustedHistory: [UIP4LinkKvmTransfer.PeerSummary] = state.trustedPeerSlots.compactMap { slot in
            if !activeId.isEmpty && slot.peerHostId == activeId { return nil }
            if activeId.isEmpty && !activeName.isEmpty && slot.peerHostName == activeName { return nil }
            let discovered = state.peerLink.discoveredHosts.first(where: { $0.hostId == slot.peerHostId })
            return UIP4LinkKvmTransfer.PeerSummary(
                hostId: slot.peerHostId,
                hostName: slot.peerHostName.isEmpty ? slot.peerHostId : slot.peerHostName,
                os: slot.peerOs,
                state: .trustedHistory,
                activeIp: discovered?.activeEndpoint.ip ?? slot.lastKnownIP ?? "",
                localTransportLabel: discovered.map { $0.isDirectLinkLocal ? "有线直连" : ($0.isWired ? "有线" : "无线") } ?? "",
                remoteTransportLabel: discovered != nil ? "附近在线" : "离线记录",
                rttMs: nil,
                isWired: discovered?.isWired ?? false,
                isLinkLocal: discovered?.isDirectLinkLocal ?? false,
                mousePollingRateHz: nil,
                isHighLatencyWarning: false,
                activeAgentSession: nil
            )
        }

        let trustedIds = Set(trustedHistory.map(\.hostId))
        let discovered: [UIP4LinkKvmTransfer.PeerSummary] = state.peerLink.discoveredHosts.compactMap { host in
            if !activeId.isEmpty && host.hostId == activeId { return nil }
            if trustedIds.contains(host.hostId) { return nil }
            return UIP4LinkKvmTransfer.PeerSummary(
                hostId: host.hostId,
                hostName: host.hostName,
                os: host.os,
                state: .discovered,
                activeIp: host.activeEndpoint.ip,
                localTransportLabel: host.isDirectLinkLocal ? "有线直连" : (host.isWired ? "有线" : "无线"),
                remoteTransportLabel: host.osDisplayLabel,
                rttMs: nil,
                isWired: host.isWired,
                isLinkLocal: host.isDirectLinkLocal,
                mousePollingRateHz: nil,
                isHighLatencyWarning: false,
                activeAgentSession: nil
            )
        }

        return UIP4LinkKvmTransfer.PeerDirectoryModel.singleActive(
            activePeerSummary,
            trustedHistory: trustedHistory,
            discovered: discovered
        )
    }

    func pendingTrustRequestModel() -> UIP4LinkKvmTransfer.PendingTrustRequestModel? {
        guard let req = state.peerLink.pendingTrustRequest else { return nil }
        let ttlMs = Int64(PeerConnectionEngine.pendingTrustHoldTimeoutSeconds * 1000.0)
        return UIP4LinkKvmTransfer.PendingTrustRequestModel(
            hostId: req.hostId,
            hostName: req.hostName,
            os: req.osDisplayLabel,
            ip: req.ip,
            receivedAtMs: req.receivedAtMs,
            expiresAtMs: req.receivedAtMs + ttlMs
        )
    }

    func sharedDisplayRelayItems() -> [UIP4LinkKvmTransfer.SharedDisplayRelayItem] {
        var items: [UIP4LinkKvmTransfer.SharedDisplayRelayItem] = []
        var seenIds = Set<String>()
        let peerConnected = state.peerLink.isConnected

        for match in state.peerLink.matchedDdcMonitors {
            seenIds.insert(match.local.displayKey)
            let ext = state.externalControllers.first(where: { $0.displayKey == match.local.displayKey })
            let sysDisplay = ext.map(\.display)
            let isManualSoftOff = sysDisplay.map { state.displayManager.isTrackedDisabled($0.id) } ?? false
            let isBrightnessZero = ext?.isScreenOff ?? false
            let ownership: UIP4LinkKvmTransfer.SharedDisplayOwnership
            let relayAvailable: Bool

            if match.canPullBackViaPeerRelay {
                ownership = .peerOccupied(peerName: match.peerHostName)
                relayAvailable = peerConnected
            } else if match.local.isCurrentlyActiveLocally {
                ownership = .local
                relayAvailable = peerConnected && match.peerAnchoredVcp60 != nil
            } else if match.peerDisplay.isActive && !match.peerDisplay.supportsDdcInput {
                ownership = .relayUnavailable(reason: "对端当前不支持 DDC 切源中继")
                relayAvailable = false
            } else if match.peerDisplay.isActive {
                ownership = .peerOccupied(peerName: match.peerHostName)
                relayAvailable = false
            } else {
                ownership = .relayUnavailable(reason: "未检测到对端活跃信号，请确认显示器供电或物理切源")
                relayAvailable = false
            }

            items.append(
                UIP4LinkKvmTransfer.SharedDisplayOwnershipModel.makeRelayItem(
                    id: match.id,
                    displayName: match.local.displayName,
                    ownership: ownership,
                    relayAvailable: relayAvailable,
                    isManualSoftDisconnected: isManualSoftOff,
                    isBrightnessZero: isBrightnessZero
                )
            )
        }

        // 智能显示器异机占用 / 软断开 / 亮度归零状态补充（严格区分三种原因）
        for smart in state.controllers {
            let smartKey = "smart:\(smart.id.uuidString)"
            guard !seenIds.contains(smartKey) else { continue }
            let sysDisplay = state.resolvedSystemDisplay(for: smart)
            let isManualSoftOff = sysDisplay.map { state.displayManager.isTrackedDisabled($0.id) } ?? false
            let isBrightnessZero = smart.isScreenOff
            let peerName = state.peerLink.pairedPeer?.peerHostName ?? "对端主机"
            let switchedToPeer = isSmartMonitorSwitchedToPeer(smart)
            guard switchedToPeer || isManualSoftOff || isBrightnessZero else { continue }

            let ownership: UIP4LinkKvmTransfer.SharedDisplayOwnership
            let relayAvailable: Bool
            if switchedToPeer {
                ownership = .peerOccupied(peerName: peerName)
                relayAvailable = smart.online && smart.effectiveLocalPort != nil
            } else {
                ownership = .local
                relayAvailable = false
            }
            items.append(
                UIP4LinkKvmTransfer.SharedDisplayOwnershipModel.makeRelayItem(
                    id: smartKey,
                    displayName: state.resolvedMonitorName(for: smart),
                    ownership: ownership,
                    relayAvailable: relayAvailable,
                    isManualSoftDisconnected: isManualSoftOff,
                    isBrightnessZero: isBrightnessZero
                )
            )
        }

        return items
    }

    func macLocalNetworkAccessState() -> UIP4LinkKvmTransfer.MacLocalNetworkAccessState {
        switch state.permissionSnapshot.localNetwork {
        case .granted: return .granted
        case .blocked: return .denied
        case .checking: return .unknown
        }
    }

    func kvmSessionMode() -> UIP4LinkKvmTransfer.KvmSessionMode {
        let peerConnected = state.peerLink.isConnected
        let kvmEnabled = state.softKvm.isEnabled
        let isCrossing = state.kvmCrossingActive
        let isLocked = state.kvmCursorLockedOnPeer
        let isReclaimed = peerConnected
            && kvmEnabled
            && !isCrossing
            && state.softKvm.isAccessibilityTrusted
            && state.softKvm.currentState == .locked
            && (didReclaimKvmInCurrentConnection
                || state.softKvm.lastStatusNotice?.contains("收回") == true
                || state.softKvm.lastStatusNotice?.contains("退出跨屏") == true)
        return UIP4LinkKvmTransfer.KvmSessionMode.resolve(
            peerConnected: peerConnected,
            kvmEnabled: kvmEnabled,
            isCrossingActive: isCrossing,
            isCursorLocked: isLocked,
            isEmergencyReclaimed: isReclaimed
        )
    }

    func kvmPeerTopologyKind() -> UIP4LinkKvmTransfer.KvmPeerTopologyKind {
        guard let rawOs = (state.peerLink.peerTopology?.os ?? state.peerLink.pairedPeer?.peerOs)?
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .lowercased(),
            !rawOs.isEmpty else {
            return .unknown
        }
        if rawOs == "macos" || rawOs == "mac" || rawOs == "darwin" {
            return .homogeneousMacToMac
        }
        if rawOs == "windows" || rawOs == "win" {
            return .crossOsMacToWindows
        }
        return .unknown
    }

    func macInputPermissionDiagnostic() -> UIP4LinkKvmTransfer.MacInputPermissionDiagnostic {
        let isTapExpected = state.peerLink.pairedPeer != nil || state.screenCalibration.isActive
        return UIP4LinkKvmTransfer.MacInputPermissionDiagnostic(
            isAccessibilityTrusted: state.softKvm.isAccessibilityTrusted,
            isEventTapActive: state.softKvm.isTapActive,
            isTapExpected: isTapExpected
        )
    }

    /// K06 重检权限：仅调用 `refreshAccessibilityStatus()`，绝不重复弹出系统授权弹窗。
    func recheckMacInputPermission() {
        state.softKvm.refreshAccessibilityStatus()
        synchronize()
    }

    func clipboardSharePolicy() -> UIP4LinkKvmTransfer.ClipboardSharePolicyState {
        UIP4LinkKvmTransfer.ClipboardSharePolicyState(
            isEnabled: state.clipboardSync.isEnabled,
            peerConnected: state.peerLink.isConnected,
            peerName: state.peerLink.pairedPeer?.peerHostName
        )
    }

    func armedFileIndexModel() -> UIP4LinkKvmTransfer.ArmedFileIndexModel? {
        guard let armed = state.clipboardSync.armedRemoteFileIndex,
              !armed.cleared,
              armed.itemCount > 0 else {
            return nil
        }
        let peerName = state.peerLink.pairedPeer?.peerHostName ?? "对端设备"
        return UIP4LinkKvmTransfer.ArmedFileIndexModel(
            itemCount: armed.itemCount,
            hasDirectories: armed.hasDirectories,
            knownBytes: armed.knownBytes,
            headlineName: armed.primaryDisplayTitle,
            peerHostId: armed.originHostId,
            peerName: peerName,
            isValid: !armed.token.isEmpty
        )
    }

    func pasteDirectoryModel() -> UIP4LinkKvmTransfer.PasteDirectoryModel {
        let path = state.clipboardSync.defaultPasteDirectoryPath
        let isWritable = FileManager.default.isWritableFile(atPath: path)
            || FileManager.default.isWritableFile(atPath: (path as NSString).deletingLastPathComponent)
        return UIP4LinkKvmTransfer.PasteDirectoryModel(
            fullPath: path,
            isWritable: isWritable,
            fallbackReason: isWritable ? nil : "当前目录可能不可写，建议重新选择可写的本地接收目录。"
        )
    }

    func transferTaskItems() -> [UIP4LinkKvmTransfer.TransferTaskItem] {
        let fallbackHost = transferActionGuard.currentPeerHostId
            ?? state.peerLink.pairedPeer?.peerHostId
            ?? ""
        let currentGen = transferActionGuard.hostGeneration
        return state.clipboardSync.transfers.map { snap in
            let binding = transferHostBindingsById[snap.transferId]
                ?? (peerHostId: fallbackHost, hostGeneration: currentGen)
            let direction: UIP4LinkKvmTransfer.TransferDirection =
                (snap.direction == .sending) ? .sending : .receiving
            let mappedPhase: UIP4LinkKvmTransfer.TransferPhase
            var failureKind: UIP4LinkKvmTransfer.TransferFailureKind? = nil
            var errorMessage: String? = nil

            switch snap.phase {
            case .preparing:
                mappedPhase = .preparing
            case .active:
                if snap.manifestFinal && snap.totalBytes > 0 && snap.bytesDone >= snap.totalBytes {
                    mappedPhase = .verifying
                } else {
                    mappedPhase = .running
                }
            case .paused:
                mappedPhase = .paused
            case .completed:
                mappedPhase = .completed
            case .failed(let msg):
                mappedPhase = .failed
                errorMessage = msg
                failureKind = Self.classifyTransferFailure(msg)
            case .cancelled:
                mappedPhase = .cancelled
                failureKind = .cancelled
            }

            let etaInt: Int? = snap.etaSeconds.flatMap { secs in
                guard secs.isFinite, secs >= 0 else { return nil }
                return Int(secs.rounded())
            }
            let firstCompleted = snap.finalizedURLs.first?.path
            let destPath = snap.destinationURL?.path ?? ""

            return UIP4LinkKvmTransfer.TransferTaskItem(
                transferId: snap.transferId,
                peerHostId: binding.peerHostId,
                hostGeneration: binding.hostGeneration,
                direction: direction,
                phase: mappedPhase,
                percent: snap.percentageInt,
                bytesDone: snap.bytesDone,
                totalBytes: snap.totalBytes,
                filesDone: snap.completedFiles,
                totalFiles: snap.totalFiles,
                bytesPerSecond: snap.speedBytesPerSec,
                etaSeconds: etaInt,
                headline: snap.displayTitleWithCount,
                destinationPath: destPath,
                firstCompletedPath: firstCompleted,
                isDropFallbackToDefault: snap.isDropFallbackToDefault,
                failureKind: failureKind,
                errorMessage: errorMessage
            )
        }
    }

    func transferQueueSummary() -> UIP4LinkKvmTransfer.TransferQueueSummary {
        UIP4LinkKvmTransfer.TransferQueueSummary(tasks: transferTaskItems())
    }

    static let macManualConnectControlPort: Int = Int(PeerWireConstants.controlPort)

    /// N01 手动连接提交：剥离 IPv6 `[...]` 方括号并校验端口；非 49528 端口返回行内清晰提示。
    @discardableResult
    func connectManualPeerTarget(_ normalized: String) -> String? {
        let parsed = UIP4LinkKvmTransfer.ManualConnectValidator.extractHostAndPort(from: normalized)
        if let port = parsed.port, port != Self.macManualConnectControlPort {
            return "macOS 对端控制端口固定为 49528，请直接使用主机地址或 49528 端口"
        }
        state.peerLink.connectToManualIP(parsed.host)
        return nil
    }

    // MARK: - M3 / M4 / M5 Safe Action Methods

    func requestDisconnectActivePeer() {
        cancelPendingPeerConfirmations()
        state.disconnectActivePeerKeepingSlot()
        synchronize()
    }

    func requestUnpairActivePeer() {
        guard let paired = state.peerLink.pairedPeer else { return }
        pendingPeerSwitchPrompt = nil
        pendingPeerSwitchSlot = nil
        pendingPeerConfirmation = UIP4LinkKvmTransfer.PeerDisconnectActionModel.confirmationPrompt(
            for: .unpairClearingActiveTrust,
            targetHostId: paired.peerHostId,
            targetHostName: paired.peerHostName
        )
    }

    func confirmRemoveTrustedPeer(hostId: String) {
        let name: String = {
            if let slot = state.trustedPeerSlots.first(where: { $0.peerHostId == hostId }) {
                return slot.peerHostName
            }
            if let paired = state.peerLink.pairedPeer, paired.peerHostId == hostId {
                return paired.peerHostName
            }
            return hostId
        }()
        pendingPeerSwitchPrompt = nil
        pendingPeerSwitchSlot = nil
        pendingPeerConfirmation = UIP4LinkKvmTransfer.PeerDisconnectActionModel.confirmationPrompt(
            for: .removeTrustedSlot,
            targetHostId: hostId,
            targetHostName: name
        )
    }

    func executeConfirmedPeerAction() {
        guard let prompt = pendingPeerConfirmation else { return }
        pendingPeerConfirmation = nil
        switch prompt.kind {
        case .softDisconnectKeepingTrustSlot:
            state.disconnectActivePeerKeepingSlot()
        case .unpairClearingActiveTrust:
            state.forgetPeer(hostId: prompt.targetHostId)
        case .removeTrustedSlot:
            if let slot = state.trustedPeerSlots.first(where: { $0.peerHostId == prompt.targetHostId }) {
                state.removeTrustedPeerSlot(slot)
            } else {
                state.forgetPeer(hostId: prompt.targetHostId)
            }
        }
        synchronize()
    }

    func switchToTrustedPeerSlot(_ slot: AppState.TrustedPeerSlot) {
        if let active = state.peerLink.pairedPeer, active.peerHostId != slot.peerHostId {
            let activeCount = state.clipboardSync.transfers.filter { $0.phase.isOngoing }.count
            pendingPeerConfirmation = nil
            pendingPeerSwitchSlot = slot
            pendingPeerSwitchPrompt = UIP4LinkKvmTransfer.PeerDisconnectActionModel.switchPeerPrompt(
                fromHostId: active.peerHostId,
                fromHostName: active.peerHostName,
                toHostId: slot.peerHostId,
                toHostName: slot.peerHostName,
                activeTransferCount: activeCount
            )
            return
        }
        executePeerSlotSwitch(slot)
    }

    func confirmPendingPeerSwitch() {
        guard let slot = pendingPeerSwitchSlot else {
            cancelPendingPeerConfirmations()
            return
        }
        cancelPendingPeerConfirmations()
        executePeerSlotSwitch(slot)
    }

    private func executePeerSlotSwitch(_ slot: AppState.TrustedPeerSlot) {
        // Pin any unrecorded in-flight transfers to pre-switch host/generation BEFORE advancing guard generation.
        pinExistingTransfersToCurrentHostBeforeChange()
        if transferActionGuard.currentPeerHostId != nil {
            var nextGuard = transferActionGuard
            nextGuard.onActivePeerChanged(newHostId: nil)
            if nextGuard != transferActionGuard {
                transferActionGuard = nextGuard
            }
        }
        state.connectToTrustedPeerSlot(slot)
        synchronize()
    }

    func pullBackSharedDisplay(itemId: String) {
        if let match = state.peerLink.matchedDdcMonitors.first(where: { $0.id == itemId }) {
            state.pullBackDdcMonitorFromPeer(match)
            return
        }
        if let smart = smartController(for: itemId),
           let localPort = smart.effectiveLocalPort {
            smart.switchSource(localPort)
        }
    }

    func reclaimKvmFromUI() {
        didReclaimKvmInCurrentConnection = true
        state.reclaimKvmCursor()
        synchronize()
    }

    func resumeOrToggleKvmCrossing() {
        didReclaimKvmInCurrentConnection = false
        state.toggleKvmCrossing()
        synchronize()
    }

    /// 供 `TransferCapsuleController` 接管微操按钮：统一走 `TransferActionGuard`，命中拦截或任务缺失时返回 `true` 彻底阻断旧直调。
    func handleCapsuleTransferAction(
        _ action: UIP4LinkKvmTransfer.TransferActionGuard.ActionKind,
        transferId: String
    ) -> Bool {
        reconcilePeerKvmTransferState()
        guard let item = transferTaskItems().first(where: { $0.transferId == transferId }) else {
            transferGuardNotice = "该传输任务已结束或不存在，已忽略重复操作。"
            return true
        }
        performTransferAction(action, item: item)
        return true
    }

    func performTransferAction(
        _ action: UIP4LinkKvmTransfer.TransferActionGuard.ActionKind,
        item: UIP4LinkKvmTransfer.TransferTaskItem
    ) {
        let validation = transferActionGuard.validate(
            action: action,
            taskId: item.transferId,
            expectedPeerHostId: item.peerHostId,
            expectedGeneration: item.hostGeneration,
            in: transferTaskItems()
        )
        switch validation {
        case .allowed(let taskId):
            transferGuardNotice = nil
            switch action {
            case .pause:
                state.clipboardSync.pauseTransfer(transferId: taskId)
            case .resume:
                state.clipboardSync.resumeTransfer(transferId: taskId)
            case .cancel:
                state.clipboardSync.cancelTransfer(transferId: taskId)
            case .dismiss:
                state.clipboardSync.dismissTransfer(transferId: taskId)
            case .reveal:
                state.clipboardSync.revealCompletedFilesInFinder(transferId: taskId)
            }
            synchronize()
        case .rejectedHostChanged:
            transferGuardNotice = "当前活动主机已切换，已拦截发往旧主机的传输控制指令，未对新主机执行操作。"
        case .rejectedTaskMissing:
            transferGuardNotice = "该传输任务已结束或不存在，已忽略重复操作。"
        case .rejectedPhaseNotAllowed:
            if action == .reveal && item.phase == .verifying {
                transferGuardNotice = "文件仍在校验落盘中，校验通过后即可定位结果。"
            }
        }
    }

    func clearArmedRemoteFilesIndex() {
        state.clipboardSync.clearArmedRemoteFiles()
        synchronize()
    }

    @discardableResult
    func openLayoutFromPeer(source: UITransition.Route? = nil) -> UITransition.Result {
        navigateToLayoutFromSource(source ?? currentRoute)
    }

    // MARK: - P4c Audio & System Settings Helpers (M6 / M7)

    func setAudioRouterViewMode(_ mode: AudioRouterViewMode) {
        let plan = UIP4AudioSettings.AudioRouteCommandIdentity.planViewModeSwitch(
            from: state.audioMixer.routerViewMode,
            to: mode
        )
        guard plan.nextMode != plan.previousMode else { return }
        // Command-free view switch: never rewrites routing, volume, mute, or theme.
        state.audioMixer.routerViewMode = plan.nextMode
    }

    func audioOutputDisambiguatedLabels() -> [String: String] {
        let descriptors = state.audioMixer.outputs.map { row -> UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor in
            let hostName = state.audioMixer.hosts.first(where: { $0.hostId == row.descriptor.hostId })?.name ?? row.hostShortName
            return UIP4AudioSettings.AudioRouteCommandIdentity.NamedEndpointDescriptor(
                id: row.globalId,
                hostId: row.descriptor.hostId,
                hostDisplayName: hostName,
                deviceDisplayName: row.displayName
            )
        }
        return UIP4AudioSettings.AudioRouteCommandIdentity.disambiguatedDisplayLabels(for: descriptors)
    }

    @discardableResult
    func navigateToPermissionsFromSource(_ source: UITransition.Route? = nil) -> UITransition.Result {
        let origin = source ?? currentRoute
        pendingSourceReturnRoute = origin
        defer { pendingSourceReturnRoute = nil }
        return navigate(to: UITransition.Route(page: .permissions), fromQuickPanel: false)
    }

    // MARK: - Private P4b Helpers

    static func hotkeyDescriptor(from config: SoftKvmToggleHotkeyConfig) -> UIP4LinkKvmTransfer.KvmHotkeyDescriptor {
        UIP4LinkKvmTransfer.KvmHotkeyDescriptor(
            keyCode: config.keyCode,
            modifiersRawValue: UInt(config.modifierFlagsRaw),
            displayLabel: config.displayString
        )
    }

    static func existingInputHotkeyBindings() -> [(name: String, keyCode: UInt16, modifiers: UInt)] {
        InputHotkeyStore().allBindings().map { source, binding in
            var mods: UInt = 0
            if (binding.carbonModifiers & HotkeyBinding.shiftMask) != 0 {
                mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.shiftMask
            }
            if (binding.carbonModifiers & HotkeyBinding.controlMask) != 0 {
                mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.controlMask
            }
            if (binding.carbonModifiers & HotkeyBinding.optionMask) != 0 {
                mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.optionMask
            }
            if (binding.carbonModifiers & HotkeyBinding.commandMask) != 0 {
                mods |= UIP4LinkKvmTransfer.KvmHotkeyDescriptor.commandMask
            }
            return (
                name: "切源快捷键（\(source.displayName)）",
                keyCode: UInt16(binding.keyCode),
                modifiers: mods
            )
        }
    }

    private static func classifyTransferFailure(_ message: String) -> UIP4LinkKvmTransfer.TransferFailureKind {
        let lower = message.lowercased()
        if lower.contains("空间") || lower.contains("space") || lower.contains("disk") {
            return .insufficientSpace
        }
        if lower.contains("断") || lower.contains("disconnect") || lower.contains("连接") {
            return .disconnected
        }
        if lower.contains("校验") || lower.contains("sha") || lower.contains("checksum") {
            return .checksumMismatch
        }
        if lower.contains("取消") || lower.contains("cancel") {
            return .cancelled
        }
        if lower.contains("冲突") || lower.contains("重名") || lower.contains("collision") {
            return .collisionProtected
        }
        return .unknown
    }
}
